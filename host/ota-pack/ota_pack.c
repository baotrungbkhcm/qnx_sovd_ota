/*
 * ota-pack: host tool to create signing keys and signed update packages.
 *
 *   ota-pack keygen <secret.key> <public.hex>
 *   ota-pack build --key=<secret.key> --id=<package-id> --app=<app>
 * --version=<v>
 *                  --security-version=<n> [--health-window=<s>]
 *                  --file=<path>[:<name>[:<octal-mode>]] ... -o <out.vpkg>
 *   ota-pack verify --pubkey=<public.hex> <pkg.vpkg>
 *   ota-pack show <pkg.vpkg>
 *
 * The payload must contain "ecu-worker". Keys are hex text files; the secret
 * key (64 bytes, Monocypher/Ed25519 format) is written with mode 0600; keygen
 * never overwrites an existing key file.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "monocypher-ed25519.h"
#include "monocypher.h"
#include "ota_pkg.h"
#include "ota_store.h"
#include "sbuf.h"

#define MODE_SECRET 0x180u /* 0600 */
#define MODE_FILE 0x1A4u   /* 0644 */
#define MODE_EXEC 0x1EDu   /* 0755 */

static int usage(void) {
    (void)fprintf(stderr,
                  "usage: ota-pack keygen <secret.key> <public.hex>\n"
                  "       ota-pack build --key=FILE --id=ID --app=APP "
                  "--version=V --security-version=N\n"
                  "                      [--health-window=S] "
                  "--file=PATH[:NAME[:MODE]]... -o OUT.vpkg\n"
                  "       ota-pack verify --pubkey=FILE PKG.vpkg\n"
                  "       ota-pack show PKG.vpkg\n");
    return 2;
}

/* Never replaces an existing file (O_EXCL): an overwritten signing key would be
 * lost for good. */
static int write_text(const char *path, const char *text, unsigned mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, mode);
    size_t n = strlen(text);

    if (fd == -1 || write(fd, text, n) != (ssize_t)n || fchmod(fd, mode) != 0) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by the
         * failed open/write/fchmod */
        (void)fprintf(stderr, "ota-pack: cannot write %s: %s\n", path,
                      strerror(errno));
        if (fd != -1) {
            (void)close(fd);
        }
        return -1;
    }
    return close(fd);
}

static int read_hex_file(const char *path, uint8_t *out, size_t len) {
    uint8_t *buf;
    size_t n;
    int rc = ota_read_file(path, &buf, &n, 1024);

    if (rc != 0) {
        (void)fprintf(stderr, "ota-pack: cannot read %s: %s\n", path,
                      strerror(-rc));
        return -1;
    }
    rc = ota_hex_decode((char *)buf, n, out, len);
    crypto_wipe(buf, n);
    free(buf);
    if (rc != 0) {
        (void)fprintf(stderr,
                      "ota-pack: %s does not contain %zu hex-encoded bytes\n",
                      path, len);
        return -1;
    }
    return 0;
}

static int cmd_keygen(int argc, char **argv) {
    uint8_t seed[32], sk[64], pk[32];
    char hex[2 * 64 + 2]; /* hex digits + newline + NUL */
    int fd, rc;

    if (argc != 4) {
        return usage();
    }
    for (int i = 2; i < 4; i++) {
        if (access(argv[i], F_OK) == 0) {
            (void)fprintf(stderr,
                          "ota-pack: %s exists; refusing to overwrite a key "
                          "(delete it first)\n",
                          argv[i]);
            return 1;
        }
    }
    fd = open("/dev/urandom", O_RDONLY);
    if (fd == -1 || read(fd, seed, sizeof(seed)) != (ssize_t)sizeof(seed)) {
        (void)fprintf(stderr, "ota-pack: cannot read /dev/urandom\n");
        return 1;
    }
    (void)close(fd);
    crypto_ed25519_key_pair(sk, pk, seed); /* wipes seed */
    ota_hex_encode(sk, sizeof(sk), hex);
    (void)strcat(hex, "\n");
    rc = write_text(argv[2], hex, MODE_SECRET);
    crypto_wipe(sk, sizeof(sk));
    crypto_wipe(hex, sizeof(hex));
    if (rc != 0) {
        return 1;
    }
    ota_hex_encode(pk, sizeof(pk), hex);
    (void)strcat(hex, "\n");
    if (write_text(argv[3], hex, MODE_FILE) != 0) {
        return 1;
    }
    (void)printf("public key: %s", hex);
    return 0;
}

typedef struct {
    char *path;
    char name[OTA_FILE_NAME_MAX];
    unsigned mode;
    uint8_t *data;
    size_t size;
} input_t;

static int parse_file_arg(const char *arg, input_t *in) {
    char tmp[600], *name, *mode, *base;

    (void)snprintf(tmp, sizeof(tmp), "%s", arg);
    name = strchr(tmp, ':');
    mode = NULL;
    if (name != NULL) {
        *name = '\0';
        name++;
        mode = strchr(name, ':');
        if (mode != NULL) {
            *mode = '\0';
            mode++;
        }
    }
    base = strrchr(tmp, '/');
    base = (base != NULL) ? (base + 1) : tmp;
    in->path = strdup(tmp);
    if (name == NULL || *name == '\0') {
        name = base;
    }
    if (strlen(name) >= sizeof(in->name)) {
        (void)fprintf(stderr, "ota-pack: payload file name '%s' too long\n",
                      name);
        return -1;
    }
    (void)memcpy(in->name, name, strlen(name) + 1u);
    if (ota_file_name_valid(in->name) == 0) {
        (void)fprintf(stderr, "ota-pack: invalid payload file name '%s'\n",
                      in->name);
        return -1;
    }
    in->mode = (strcmp(in->name, OTA_WORKER_FILE) == 0) ? MODE_EXEC : MODE_FILE;
    if (mode != NULL) {
        char *end;
        unsigned long m;

        errno = 0;
        m = strtoul(mode, &end, 8);
        if (errno != 0 || *end != '\0' || m > MODE_EXEC) {
            (void)fprintf(stderr, "ota-pack: invalid mode '%s'\n", mode);
            return -1;
        }
        in->mode = (unsigned)m;
    }
    return 0;
}

/* Decimal option value; out of range of long gives -1, which every caller
 * rejects. */
static long parse_long(const char *s) {
    long v;

    errno = 0;
    v = strtol(s, NULL, 10);
    if (errno != 0) {
        v = -1;
    }
    return v;
}

static int cmd_build(int argc, char **argv) {
    ota_manifest_t m;
    input_t in[OTA_MAX_FILES];
    ota_member_t mem[OTA_MAX_MEMBERS];
    uint8_t sk[64], sig[64];
    char sighex[130], err[128];
    const char *key = NULL, *out = NULL;
    sbuf_t man, tar;
    ota_manifest_t check;
    int man_rc;
    int nin = 0, rc = 1;
    long secver = -1, window = OTA_HEALTH_DEFAULT;
    int ai = 2;

    (void)memset(&m, 0, sizeof(m));
    while (ai < argc) {
        const char *a = argv[ai];
        if (strncmp(a, "--key=", 6) == 0) {
            key = a + 6;
        } else if (strncmp(a, "--id=", 5) == 0) {
            (void)snprintf(m.package_id, sizeof(m.package_id), "%s", a + 5);
        } else if (strncmp(a, "--app=", 6) == 0) {
            (void)snprintf(m.target_app, sizeof(m.target_app), "%s", a + 6);
        } else if (strncmp(a, "--version=", 10) == 0) {
            (void)snprintf(m.version, sizeof(m.version), "%s", a + 10);
        } else if (strncmp(a, "--security-version=", 19) == 0) {
            secver = parse_long(a + 19);
        } else if (strncmp(a, "--health-window=", 16) == 0) {
            window = parse_long(a + 16);
        } else if (strncmp(a, "--file=", 7) == 0) {
            if (nin >= OTA_MAX_FILES) {
                return 1;
            }
            if (parse_file_arg(a + 7, &in[nin]) != 0) {
                return 1;
            }
            nin++;
        } else if (strcmp(a, "-o") == 0 && ai + 1 < argc) {
            out = argv[ai + 1];
            ai++;
        } else {
            return usage();
        }
        ai++;
    }
    if (key == NULL || out == NULL || nin == 0 || secver < 0 || window < 1 ||
        window > OTA_HEALTH_MAX) {
        return usage();
    }
    m.security_version = (uint32_t)secver;
    m.health_window_s = (uint32_t)window;
    for (int i = 0; i < nin; i++) {
        if ((rc = ota_read_file(in[i].path, &in[i].data, &in[i].size,
                                OTA_MAX_PACKAGE)) != 0) {
            (void)fprintf(stderr, "ota-pack: cannot read %s: %s\n", in[i].path,
                          strerror(-rc));
            return 1;
        }
        (void)snprintf(m.files[i].name, sizeof(m.files[i].name), "%s",
                       in[i].name);
        m.files[i].mode = in[i].mode;
        crypto_sha512(m.files[i].sha512, in[i].data, in[i].size);
        m.nfiles++;
    }

    sb_init(&man, OTA_MANIFEST_MAX);
    ota_manifest_write(&m, &man);
    /* Validate with the same parser the target uses. */
    man_rc = (man.failed != 0) ? -1 : 0;
    if (man_rc == 0) {
        man_rc =
            ota_manifest_parse(man.data, man.len, &check, err, sizeof(err));
    }
    if (man_rc != 0) {
        (void)fprintf(stderr, "ota-pack: invalid package: %s\n",
                      (man.failed != 0) ? "manifest too large" : err);
        return 1;
    }
    if (read_hex_file(key, sk, sizeof(sk)) != 0) {
        return 1;
    }
    crypto_ed25519_sign(sig, sk, (const uint8_t *)man.data, man.len);
    crypto_wipe(sk, sizeof(sk));
    ota_hex_encode(sig, sizeof(sig), sighex);
    (void)strcat(sighex, "\n");

    (void)memset(mem, 0, sizeof(mem));
    (void)snprintf(mem[0].name, sizeof(mem[0].name), "manifest.json");
    mem[0].data = (const uint8_t *)man.data;
    mem[0].size = man.len;
    mem[0].mode = MODE_FILE;
    (void)snprintf(mem[1].name, sizeof(mem[1].name), "manifest.sig");
    mem[1].data = (const uint8_t *)sighex;
    mem[1].size = strlen(sighex);
    mem[1].mode = MODE_FILE;
    for (int i = 0; i < nin; i++) {
        (void)snprintf(mem[2 + i].name, sizeof(mem[2 + i].name), "payload/%s",
                       in[i].name);
        mem[2 + i].data = in[i].data;
        mem[2 + i].size = in[i].size;
        mem[2 + i].mode = in[i].mode;
    }
    sb_init(&tar, OTA_MAX_PACKAGE + (64u * 1024u));
    if (ota_tar_write(&tar, mem, 2 + nin) != 0 ||
        ota_atomic_write(out, tar.data, tar.len, MODE_FILE) != 0) {
        (void)fprintf(stderr, "ota-pack: cannot write %s\n", out);
        rc = 1;
    } else {
        (void)printf(
            "%s: %s %s v%s (security version %u), %d file(s), %zu bytes\n", out,
            m.package_id, m.target_app, m.version, m.security_version, nin,
            tar.len);
        rc = 0;
    }
    sb_free(&tar);
    sb_free(&man);
    for (int i = 0; i < nin; i++) {
        free(in[i].data);
        free(in[i].path);
    }
    return rc;
}

static void print_manifest(const ota_manifest_t *m) {
    char hex[129];

    (void)printf(
        "package_id:       %s\ntarget_app:       %s\nversion:          %s\n"
        "security_version: %u\nhealth_window_s:  %u\n",
        m->package_id, m->target_app, m->version, m->security_version,
        m->health_window_s);
    for (int i = 0; i < m->nfiles; i++) {
        ota_hex_encode(m->files[i].sha512, 16, hex);
        (void)printf("file:             %-12s %04o sha512 %s...\n",
                     m->files[i].name, m->files[i].mode, hex);
    }
}

static int cmd_verify(int argc, char **argv, int check_sig) {
    const char *pubfile = NULL, *pkg = NULL;
    uint8_t pk[32], *buf;
    size_t len;
    ota_manifest_t m;
    ota_member_t files[OTA_MAX_MEMBERS];
    char err[128];
    int n, rc;
    ota_verify_t vr;

    for (int i = 2; i < argc; i++) {
        if (strncmp(argv[i], "--pubkey=", 9) == 0) {
            pubfile = argv[i] + 9;
        } else if (pkg == NULL) {
            pkg = argv[i];
        } else {
            return usage();
        }
    }
    if (pkg == NULL || (check_sig != 0 && pubfile == NULL)) {
        return usage();
    }
    if ((rc = ota_read_file(pkg, &buf, &len, OTA_MAX_PACKAGE)) != 0) {
        (void)fprintf(stderr, "ota-pack: cannot read %s: %s\n", pkg,
                      strerror(-rc));
        return 1;
    }
    if (check_sig == 0) {
        rc = ota_package_peek(buf, len, &m);
        if (rc == 0) {
            print_manifest(&m);
        } else {
            (void)fprintf(stderr, "ota-pack: %s is not a valid package\n", pkg);
        }
        free(buf);
        return (rc == 0) ? 0 : 1;
    }
    if (read_hex_file(pubfile, pk, sizeof(pk)) != 0) {
        free(buf);
        return 1;
    }
    vr = ota_package_verify(buf, len, pk, &m, files, &n, err, sizeof(err));
    free(buf);
    if (vr != OTA_OK) {
        (void)fprintf(stderr, "%s: INVALID: %s\n", pkg, err);
        return 1;
    }
    print_manifest(&m);
    (void)printf("%s: OK (signature and %d file hash(es) verified)\n", pkg, n);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        return usage();
    }
    if (strcmp(argv[1], "keygen") == 0) {
        return cmd_keygen(argc, argv);
    }
    if (strcmp(argv[1], "build") == 0) {
        return cmd_build(argc, argv);
    }
    if (strcmp(argv[1], "verify") == 0) {
        return cmd_verify(argc, argv, 1);
    }
    if (strcmp(argv[1], "show") == 0) {
        return cmd_verify(argc, argv, 0);
    }
    return usage();
}
