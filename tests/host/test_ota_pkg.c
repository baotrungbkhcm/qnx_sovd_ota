#include "test.h"
#include "monocypher-ed25519.h"
#include "ota_pkg.h"
#include "ota_store.h"

#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

/* RFC 8032, section 7.1, TEST 1 (empty message). */
static const char *RFC_SK =
    "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60";
static const char *RFC_PK =
    "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a";
static const char *RFC_SIG =
    "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065"
    "224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b";

static uint8_t g_sk[64], g_pk[32];

static void test_ed25519_rfc8032(void) {
    uint8_t seed[32], sk[64], pk[32], sig[64];
    char hex[129];

    CHECK_EQ_INT(ota_hex_decode(RFC_SK, strlen(RFC_SK), seed, 32), 0);
    crypto_ed25519_key_pair(sk, pk, seed);
    ota_hex_encode(pk, 32, hex);
    CHECK(strcmp(hex, RFC_PK) == 0);
    crypto_ed25519_sign(sig, sk, (const uint8_t *)"", 0);
    ota_hex_encode(sig, 64, hex);
    CHECK(strcmp(hex, RFC_SIG) == 0);
    CHECK_EQ_INT(ota_signature_check((const uint8_t *)"", 0, RFC_SIG,
                                     strlen(RFC_SIG), pk),
                 0);
    CHECK_EQ_INT(ota_signature_check((const uint8_t *)"x", 1, RFC_SIG,
                                     strlen(RFC_SIG), pk),
                 -1);
    CHECK_EQ_INT(ota_signature_check((const uint8_t *)"", 0, "abcd", 4, pk),
                 -1);
}

static void test_hex_and_names(void) {
    uint8_t b[2];

    CHECK_EQ_INT(ota_hex_decode(" 0aFf\n", 6, b, 2), 0);
    CHECK_EQ_INT(b[0], 0x0a);
    CHECK_EQ_INT(b[1], 0xff);
    CHECK_EQ_INT(ota_hex_decode("0aF", 3, b, 2), -EINVAL);
    CHECK_EQ_INT(ota_hex_decode("0aFg", 4, b, 2), -EINVAL);
    CHECK(ota_pkg_id_valid("bms-1.3.0"));
    CHECK(!ota_pkg_id_valid(".hidden"));
    CHECK(!ota_pkg_id_valid("a/b"));
    CHECK(!ota_pkg_id_valid(""));
    CHECK(ota_file_name_valid("ecu-worker"));
    CHECK(!ota_file_name_valid("../x"));
    CHECK(!ota_file_name_valid(
        "abcdefghijabcdefghijabcdefghijab")); /* 32 chars */
}

/* Build a signed package in memory. mutate: 0 none, 1 flip payload byte after
 * signing, ... */
typedef struct {
    const char *id;
    const char *app;
    const char *version;
    uint32_t secver;
    const char *worker;
    int extra_member; /* add an unlisted payload file */
    int drop_sig;
    int wrong_key;
} spec_t;

static void build(const spec_t *sp, sbuf_t *out) {
    ota_manifest_t m;
    ota_member_t mem[4];
    sbuf_t man;
    uint8_t sig[64], sk2[64], pk2[32], seed[32];
    char sighex[130];
    int n = 0;

    memset(&m, 0, sizeof(m));
    snprintf(m.package_id, sizeof(m.package_id), "%s", sp->id);
    snprintf(m.target_app, sizeof(m.target_app), "%s", sp->app);
    snprintf(m.version, sizeof(m.version), "%s", sp->version);
    m.security_version = sp->secver;
    m.health_window_s = 2;
    m.nfiles = 1;
    snprintf(m.files[0].name, sizeof(m.files[0].name), "ecu-worker");
    m.files[0].mode = 0755;
    crypto_sha512(m.files[0].sha512, (const uint8_t *)sp->worker,
                  strlen(sp->worker));
    sb_init(&man, 0);
    ota_manifest_write(&m, &man);
    if (sp->wrong_key) {
        memset(seed, 7, sizeof(seed));
        crypto_ed25519_key_pair(sk2, pk2, seed);
        crypto_ed25519_sign(sig, sk2, (const uint8_t *)man.data, man.len);
    } else {
        crypto_ed25519_sign(sig, g_sk, (const uint8_t *)man.data, man.len);
    }
    ota_hex_encode(sig, 64, sighex);

    memset(mem, 0, sizeof(mem));
    strcpy(mem[n].name, "manifest.json");
    mem[n].data = (const uint8_t *)man.data;
    mem[n].size = man.len;
    mem[n++].mode = 0644;
    if (!sp->drop_sig) {
        strcpy(mem[n].name, "manifest.sig");
        mem[n].data = (const uint8_t *)sighex;
        mem[n].size = 128;
        mem[n++].mode = 0644;
    }
    strcpy(mem[n].name, "payload/ecu-worker");
    mem[n].data = (const uint8_t *)sp->worker;
    mem[n].size = strlen(sp->worker);
    mem[n++].mode = 0755;
    if (sp->extra_member) {
        strcpy(mem[n].name, "payload/evil");
        mem[n].data = (const uint8_t *)"x";
        mem[n].size = 1;
        mem[n++].mode = 0755;
    }
    sb_init(out, 0);
    CHECK_EQ_INT(ota_tar_write(out, mem, n), 0);
    sb_free(&man);
}

static ota_verify_t verify(const sbuf_t *b, char *err, size_t n) {
    ota_manifest_t m;
    ota_member_t files[8];
    int nf;

    return ota_package_verify((const uint8_t *)b->data, b->len, g_pk, &m, files,
                              &nf, err, n);
}

static void test_package_verify(void) {
    spec_t ok = {
        "hvac-1.1.0", "hvac", "1.1.0", 2, "ECU_SIM_VERSION=1.1.0\n", 0, 0, 0};
    sbuf_t b;
    char err[128];
    ota_manifest_t m;
    ota_member_t files[8];
    int nf;

    build(&ok, &b);
    CHECK_EQ_INT(b.len % 512, 0);
    CHECK_EQ_INT(ota_package_verify((const uint8_t *)b.data, b.len, g_pk, &m,
                                    files, &nf, err, sizeof(err)),
                 OTA_OK);
    CHECK(strcmp(m.target_app, "hvac") == 0 && m.security_version == 2 &&
          m.health_window_s == 2);
    CHECK_EQ_INT(nf, 1);
    CHECK(strcmp(files[0].name, "ecu-worker") == 0 && files[0].mode == 0755);
    CHECK(memcmp(files[0].data, ok.worker, files[0].size) == 0);
    CHECK_EQ_INT(ota_package_peek((const uint8_t *)b.data, b.len, &m), 0);

    /* Payload modified after signing -> hash mismatch. */
    {
        char *p = memmem(b.data, b.len, "1.1.0\n", 6);
        CHECK(p != NULL);
        if (p) p[0] = '9';
        /* the tar header checksum does not cover file data */
        CHECK_EQ_INT(verify(&b, err, sizeof(err)), OTA_E_HASH);
        CHECK(strstr(err, "SHA-512") != NULL);
    }
    sb_free(&b);

    /* Manifest modified after signing -> signature invalid. */
    build(&ok, &b);
    {
        char *p = memmem(b.data, b.len, "\"security_version\": 2", 21);
        CHECK(p != NULL);
        if (p) p[20] = '9';
        CHECK_EQ_INT(verify(&b, err, sizeof(err)), OTA_E_SIGNATURE);
    }
    sb_free(&b);

    {
        spec_t s = ok;
        s.wrong_key = 1;
        build(&s, &b);
        CHECK_EQ_INT(verify(&b, err, sizeof(err)), OTA_E_SIGNATURE);
        sb_free(&b);
        s = ok;
        s.drop_sig = 1;
        build(&s, &b);
        CHECK_EQ_INT(verify(&b, err, sizeof(err)), OTA_E_SIGNATURE);
        sb_free(&b);
        s = ok;
        s.extra_member = 1;
        build(&s, &b);
        CHECK_EQ_INT(verify(&b, err, sizeof(err)), OTA_E_HASH);
        sb_free(&b);
    }

    /* Truncated / garbage archives. */
    build(&ok, &b);
    CHECK_EQ_INT(ota_package_verify((const uint8_t *)b.data, 512, g_pk, &m,
                                    files, &nf, err, sizeof(err)),
                 OTA_E_FORMAT);
    CHECK_EQ_INT(ota_package_verify((const uint8_t *)b.data, b.len - 1, g_pk,
                                    &m, files, &nf, err, sizeof(err)),
                 OTA_E_FORMAT);
    b.data[148] ^= 1; /* header checksum */
    CHECK_EQ_INT(verify(&b, err, sizeof(err)), OTA_E_FORMAT);
    sb_free(&b);
}

static void test_tar_rules(void) {
    ota_member_t in[2], out[4];
    sbuf_t b;

    memset(in, 0, sizeof(in));
    strcpy(in[0].name, "a.txt");
    in[0].data = (const uint8_t *)"hello";
    in[0].size = 5;
    in[0].mode = 0644;
    strcpy(in[1].name, "dir/empty");
    in[1].mode = 0600;
    sb_init(&b, 0);
    CHECK_EQ_INT(ota_tar_write(&b, in, 2), 0);
    CHECK_EQ_INT(ota_tar_parse((const uint8_t *)b.data, b.len, out, 4), 2);
    CHECK(strcmp(out[0].name, "a.txt") == 0 && out[0].size == 5 &&
          out[0].mode == 0644);
    CHECK(out[1].size == 0 && out[1].mode == 0600);
    CHECK_EQ_INT(ota_tar_parse((const uint8_t *)b.data, b.len, out, 1),
                 -EINVAL); /* too many */

    b.data[156] = '5'; /* directory entry type */
    CHECK_EQ_INT(ota_tar_parse((const uint8_t *)b.data, b.len, out, 4),
                 -EINVAL);
    sb_free(&b);

    strcpy(in[0].name, "../etc/passwd");
    sb_init(&b, 0);
    CHECK_EQ_INT(ota_tar_write(&b, in, 1), -EINVAL);
    strcpy(in[0].name, "/abs");
    CHECK_EQ_INT(ota_tar_write(&b, in, 1), -EINVAL);
    sb_free(&b);
}

static void test_manifest_rules(void) {
    ota_manifest_t m;
    char err[128];
    char good[512];
    const char *hash =
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000";

    snprintf(good, sizeof(good),
             "{\"package_id\":\"p1\",\"target_app\":\"bms\",\"version\":\"1."
             "0\",\"security_version\":1,"
             "\"files\":[{\"path\":\"payload/"
             "ecu-worker\",\"mode\":\"0755\",\"sha512\":\"%s\"}]}",
             hash);
    CHECK_EQ_INT(ota_manifest_parse(good, strlen(good), &m, err, sizeof(err)),
                 0);
    CHECK_EQ_INT(m.health_window_s, OTA_HEALTH_DEFAULT);

    static const char *bad[] = {
        "[]",
        "{\"package_id\":\"../"
        "x\",\"target_app\":\"bms\",\"version\":\"1\",\"security_version\":1,"
        "\"files\":[]}",
        "{\"package_id\":\"p\",\"target_app\":\"BMS\",\"version\":\"1\","
        "\"security_version\":1,\"files\":[]}",
        "{\"package_id\":\"p\",\"target_app\":\"bms\",\"version\":\"1 "
        "0\",\"security_version\":1,\"files\":[]}",
        "{\"package_id\":\"p\",\"target_app\":\"bms\",\"version\":\"1\","
        "\"security_version\":-1,\"files\":[]}",
        "{\"package_id\":\"p\",\"target_app\":\"bms\",\"version\":\"1\","
        "\"security_version\":1.5,\"files\":[]}",
        "{\"package_id\":\"p\",\"target_app\":\"bms\",\"version\":\"1\","
        "\"security_version\":1,\"files\":[]}",
        "{\"package_id\":\"p\",\"target_app\":\"bms\",\"version\":\"1\","
        "\"security_version\":1,\"health_window_s\":0,\"files\":[]}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK_EQ_INT(
            ota_manifest_parse(bad[i], strlen(bad[i]), &m, err, sizeof(err)),
            -EINVAL);
    }
    {
        char s[1024];
        /* traversal in path, suid mode, group/world-writable modes below 0755,
         * missing ecu-worker, duplicate */
        const char *files[] = {
            "{\"path\":\"payload/../x\",\"mode\":\"0755\",\"sha512\":\"",
            "{\"path\":\"payload/ecu-worker\",\"mode\":\"4755\",\"sha512\":\"",
            "{\"path\":\"payload/ecu-worker\",\"mode\":\"0677\",\"sha512\":\"",
            "{\"path\":\"payload/ecu-worker\",\"mode\":\"0737\",\"sha512\":\"",
            "{\"path\":\"payload/other\",\"mode\":\"0644\",\"sha512\":\"",
            "{\"path\":\"bin/ecu-worker\",\"mode\":\"0755\",\"sha512\":\"",
        };
        for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
            char f[400];
            snprintf(f, sizeof(f), "%s%s\"}", files[i], hash);
            snprintf(s, sizeof(s),
                     "{\"package_id\":\"p\",\"target_app\":\"bms\",\"version\":"
                     "\"1\","
                     "\"security_version\":1,\"files\":[%s]}",
                     f);
            CHECK_EQ_INT(ota_manifest_parse(s, strlen(s), &m, err, sizeof(err)),
                         -EINVAL);
        }
        snprintf(s, sizeof(s),
                 "{\"package_id\":\"p\",\"target_app\":\"bms\",\"version\":"
                 "\"1\",\"security_version\":1,"
                 "\"files\":[{\"path\":\"payload/"
                 "ecu-worker\",\"mode\":\"0755\",\"sha512\":\"%s\"},"
                 "{\"path\":\"payload/"
                 "ecu-worker\",\"mode\":\"0755\",\"sha512\":\"%s\"}]}",
                 hash, hash);
        CHECK_EQ_INT(ota_manifest_parse(s, strlen(s), &m, err, sizeof(err)),
                     -EINVAL);
        CHECK(strstr(err, "duplicate") != NULL);
    }
}

static void test_store(void) {
    char dir[64], path[128];
    ota_record_t r, r2;
    uint8_t slot = 9;
    sbuf_t b;
    ota_manifest_t m;
    ota_member_t mem[4], files[4];
    spec_t ok = {"bms-2.0", "bms", "2.0", 3, "worker-binary", 0, 0, 0};
    char err[128];
    int nf;
    FILE *f;

    snprintf(dir, sizeof(dir), "/tmp/ota_store_%d/app", (int)getpid());
    CHECK_EQ_INT(ota_mkdirs(dir, 0755), 0);
    CHECK_EQ_INT(ota_record_load(dir, &r), -ENOENT);
    CHECK_EQ_INT(ota_active_load(dir, &slot), -ENOENT);

    ota_record_init(&r);
    r.state = OTA_APP_TRIAL;
    r.active_slot = ECU_SLOT_B;
    r.trial_slot = ECU_SLOT_A;
    r.security_version = 7;
    r.commits = 3;
    strcpy(r.package_id, "pkg\"q");
    strcpy(r.slot_version[1], "1.2.3");
    CHECK_EQ_INT(ota_record_save(dir, &r), 0);
    CHECK_EQ_INT(ota_record_load(dir, &r2), 0);
    CHECK(r2.state == OTA_APP_TRIAL && r2.active_slot == ECU_SLOT_B &&
          r2.trial_slot == ECU_SLOT_A);
    CHECK(r2.security_version == 7 && r2.commits == 3 &&
          strcmp(r2.package_id, "pkg\"q") == 0);
    CHECK(strcmp(r2.slot_version[1], "1.2.3") == 0);

    CHECK_EQ_INT(ota_active_save(dir, ECU_SLOT_B), 0);
    CHECK_EQ_INT(ota_active_load(dir, &slot), 0);
    CHECK_EQ_INT(slot, ECU_SLOT_B);

    /* Corrupted record is reported and replaced by defaults. */
    snprintf(path, sizeof(path), "%s/state.json", dir);
    f = fopen(path, "w");
    fputs("{\"state\":\"bogus\"}", f);
    fclose(f);
    CHECK_EQ_INT(ota_record_load(dir, &r2), -EBADMSG);
    CHECK_EQ_INT(r2.state, OTA_APP_IDLE);

    /* Install + re-verify a slot, then tamper with it. */
    build(&ok, &b);
    CHECK_EQ_INT(ota_package_verify((const uint8_t *)b.data, b.len, g_pk, &m,
                                    files, &nf, err, sizeof(err)),
                 OTA_OK);
    CHECK_EQ_INT(ota_tar_parse((const uint8_t *)b.data, b.len, mem, 4), 3);
    CHECK_EQ_INT(ota_slot_install(dir, ECU_SLOT_A, files, nf, mem[0].data,
                                  mem[0].size, mem[1].data, mem[1].size),
                 0);
    CHECK_EQ_INT(ota_slot_verify(dir, ECU_SLOT_A, g_pk, &m, err, sizeof(err)),
                 OTA_OK);
    ota_slot_path(dir, ECU_SLOT_A, "ecu-worker", path, sizeof(path));
    {
        struct stat st;
        CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0755);
    }
    chmod(path, 0777);
    CHECK_EQ_INT(ota_slot_verify(dir, ECU_SLOT_A, g_pk, &m, err, sizeof(err)),
                 OTA_E_HASH);
    chmod(path, 0755);
    f = fopen(path, "a");
    fputs("!", f);
    fclose(f);
    CHECK_EQ_INT(ota_slot_verify(dir, ECU_SLOT_A, g_pk, &m, err, sizeof(err)),
                 OTA_E_HASH);
    /* Re-install replaces the slot completely. */
    CHECK_EQ_INT(ota_slot_install(dir, ECU_SLOT_A, files, nf, mem[0].data,
                                  mem[0].size, mem[1].data, mem[1].size),
                 0);
    CHECK_EQ_INT(ota_slot_verify(dir, ECU_SLOT_A, g_pk, &m, err, sizeof(err)),
                 OTA_OK);
    sb_free(&b);

    ota_slot_path(dir, ECU_SLOT_A, NULL, path, sizeof(path));
    CHECK_EQ_INT(ota_remove_dir(path), 0);
    snprintf(path, sizeof(path), "rm -rf /tmp/ota_store_%d", (int)getpid());
    CHECK_EQ_INT(system(path), 0);
}

int main(void) {
    uint8_t seed[32];

    memset(seed, 42, sizeof(seed));
    crypto_ed25519_key_pair(g_sk, g_pk, seed);
    RUN(test_ed25519_rfc8032);
    RUN(test_hex_and_names);
    RUN(test_tar_rules);
    RUN(test_manifest_rules);
    RUN(test_package_verify);
    RUN(test_store);
    return TEST_RESULT();
}
