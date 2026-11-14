#include "ota_pkg.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ecu_proto.h"
#include "jtok.h"
#include "monocypher-ed25519.h"

#define TAR_BLOCK 512u
#define TAR_MODE_MASK 0xFFFu /* 07777 */
#define MODE_0755 0x1EDu     /* rwxr-xr-x */
#define MANIFEST_TOKENS 128
#define PAYLOAD_PREFIX "payload/"

/* ------------------------------------------------------------------------ */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------ */

static void seterr(char *err, size_t n, const char *fmt, ...) {
    va_list ap;

    if ((err == NULL) || (n == 0u)) {
        return;
    }
    va_start(ap, fmt);
    (void)vsnprintf(err, n, fmt, ap);
    va_end(ap);
}

void ota_hex_encode(const uint8_t *in, size_t len, char *out) {
    static const char hex[] = "0123456789abcdef";

    for (size_t i = 0; i < len; i++) {
        out[2u * i] = hex[in[i] >> 4u];
        out[(2u * i) + 1u] = hex[in[i] & 15u];
    }
    out[2u * len] = '\0';
}

static int hexval(char c) {
    if ((c >= '0') && (c <= '9')) {
        return c - '0';
    }
    if ((c >= 'a') && (c <= 'f')) {
        return (c - 'a') + 10;
    }
    if ((c >= 'A') && (c <= 'F')) {
        return (c - 'A') + 10;
    }
    return -1;
}

int ota_hex_decode(const char *hex, size_t hexlen, uint8_t *out, size_t len) {
    while ((hexlen > 0u) && (isspace((unsigned char)*hex) != 0)) {
        hex++;
        hexlen--;
    }
    while ((hexlen > 0u) && (isspace((unsigned char)hex[hexlen - 1u]) != 0)) {
        hexlen--;
    }
    if (hexlen != (2u * len)) {
        return -EINVAL;
    }
    for (size_t i = 0; i < len; i++) {
        int h = hexval(hex[2u * i]);
        int l = hexval(hex[(2u * i) + 1u]);
        if ((h < 0) || (l < 0)) {
            return -EINVAL;
        }
        out[i] = (uint8_t)(((unsigned)h << 4u) | (unsigned)l);
    }
    return 0;
}

static int name_valid(const char *s, size_t max) {
    size_t n = 0;

    if ((s == NULL) || (s[0] == '\0') || (s[0] == '.')) {
        return 0;
    }
    while (s[n] != '\0') {
        char c = s[n];
        if ((n >= (max - 1u)) || !((isalnum((unsigned char)c) != 0) ||
                                   (c == '.') || (c == '_') || (c == '-'))) {
            return 0;
        }
        n++;
    }
    return 1;
}

int ota_pkg_id_valid(const char *id) { return name_valid(id, OTA_PKG_ID_MAX); }

int ota_file_name_valid(const char *name) {
    return name_valid(name, OTA_FILE_NAME_MAX);
}

/* ------------------------------------------------------------------------ */
/* ustar                                                                     */
/* ------------------------------------------------------------------------ */

static int parse_octal(const uint8_t *f, size_t n, uint64_t *out) {
    const char *s = (const char *)f;
    uint64_t v = 0;
    size_t i = 0;
    int digits = 0;

    while ((i < n) && (s[i] == ' ')) {
        i++;
    }
    while ((i < n) && (s[i] >= '0') && (s[i] <= '7')) {
        int d = s[i] - '0';
        if (v > (UINT64_MAX >> 3u)) {
            return -1;
        }
        v = (v * 8u) + (uint64_t)d;
        digits++;
        i++;
    }
    while (i < n) {
        if ((s[i] != ' ') && (s[i] != '\0')) {
            return -1;
        }
        i++;
    }
    if (digits == 0) {
        return -1;
    }
    *out = v;
    return 0;
}

static bool all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] != 0u) {
            return false;
        }
    }
    return true;
}

static bool tar_name_ok(const char *name) {
    if ((name[0] == '\0') || (name[0] == '/') || (strstr(name, "..") != NULL) ||
        (strstr(name, "//") != NULL)) {
        return false;
    }
    for (const char *p = name; *p != '\0'; p++) {
        if (((unsigned char)*p < 0x21u) || ((unsigned char)*p > 0x7eu)) {
            return false;
        }
    }
    return true;
}

int ota_tar_parse(const uint8_t *buf, size_t len, ota_member_t *m, int max) {
    size_t pos = 0;
    int n = 0;

    if ((buf == NULL) || ((len % TAR_BLOCK) != 0u)) {
        return -EINVAL;
    }
    while (pos + TAR_BLOCK <= len) {
        const uint8_t *h = &buf[pos];
        const char *hs = (const char *)h;
        uint64_t size, mode, chk;
        unsigned sum = 0;

        if (all_zero(h, TAR_BLOCK)) {
            /* End of archive: everything that follows must be zero padding. */
            return all_zero(&buf[pos], len - pos) ? n : -EINVAL;
        }
        for (size_t i = 0; i < TAR_BLOCK; i++) {
            sum += ((i >= 148u) && (i < 156u)) ? (unsigned)' ' : (unsigned)h[i];
        }
        if ((parse_octal(&h[148], 8, &chk) != 0) || (chk != sum)) {
            return -EINVAL;
        }
        if (strncmp(&hs[257], "ustar", 5u) != 0) {
            return -EINVAL;
        }
        if ((hs[156] != '0') && (hs[156] != '\0')) {
            return -EINVAL; /* regular files only */
        }
        if (h[345] != 0u) {
            return -EINVAL; /* no prefix field */
        }
        if ((h[99] != 0u) && (memchr(h, 0, 100u) == NULL)) {
            return -EINVAL;
        }
        if (parse_octal(&h[124], 12, &size) != 0) {
            return -EINVAL;
        }
        if (parse_octal(&h[100], 8, &mode) != 0) {
            return -EINVAL;
        }
        if (size > (len - pos - TAR_BLOCK)) {
            return -EINVAL;
        }
        if (n >= max) {
            return -EINVAL;
        }

        (void)memset(&m[n], 0, sizeof(m[n]));
        (void)memcpy(m[n].name, h, 99u);
        if (!tar_name_ok(m[n].name)) {
            return -EINVAL;
        }
        m[n].data = &h[TAR_BLOCK];
        m[n].size = (size_t)size;
        m[n].mode = (uint32_t)(mode & TAR_MODE_MASK);
        n++;
        pos += TAR_BLOCK +
               (((((size_t)size + TAR_BLOCK) - 1u) / TAR_BLOCK) * TAR_BLOCK);
    }
    return -EINVAL; /* no end-of-archive marker */
}

int ota_tar_write(sbuf_t *out, const ota_member_t *m, int n) {
    static const uint8_t zero[TAR_BLOCK];

    for (int i = 0; i < n; i++) {
        uint8_t h[TAR_BLOCK];
        unsigned sum = 0;
        size_t pad;

        if ((strlen(m[i].name) > 99u) || !tar_name_ok(m[i].name)) {
            return -EINVAL;
        }
        (void)memset(h, 0, sizeof(h));
        (void)memcpy(h, m[i].name, strlen(m[i].name));
        (void)snprintf((char *)&h[100], 8, "%07o",
                       (unsigned)(m[i].mode & TAR_MODE_MASK));
        (void)snprintf((char *)&h[108], 8, "%07o", 0u);
        (void)snprintf((char *)&h[116], 8, "%07o", 0u);
        (void)snprintf((char *)&h[124], 12, "%011llo",
                       (unsigned long long)m[i].size);
        (void)snprintf((char *)&h[136], 12, "%011o", 0u);
        h[156] = (uint8_t)'0';
        (void)memcpy(&h[257], "ustar", 6u);
        (void)memcpy(&h[263], "00", 2u);
        (void)memcpy(&h[148], "        ", 8u);
        for (size_t k = 0; k < TAR_BLOCK; k++) {
            sum += h[k];
        }
        (void)snprintf((char *)&h[148], 8, "%06o", sum);
        h[155] = (uint8_t)' ';
        sb_append(out, h, TAR_BLOCK);
        sb_append(out, m[i].data, m[i].size);
        pad = (TAR_BLOCK - (m[i].size % TAR_BLOCK)) % TAR_BLOCK;
        sb_append(out, zero, pad);
    }
    sb_append(out, zero, TAR_BLOCK);
    sb_append(out, zero, TAR_BLOCK);
    return (out->failed != 0) ? -ENOMEM : 0;
}

/* ------------------------------------------------------------------------ */
/* Manifest                                                                  */
/* ------------------------------------------------------------------------ */

static int get_str(const char *js, const jtok_t *t, int obj, const char *key,
                   char *out, size_t max) {
    int v = jt_obj_get(js, t, obj, key);

    return v >= 0 ? jt_string(js, t, v, out, max) : -ENOENT;
}

static int get_uint(const char *js, const jtok_t *t, int obj, const char *key,
                    uint32_t max, uint32_t *out) {
    int v = jt_obj_get(js, t, obj, key);
    double d;

    if (v < 0) {
        return -ENOENT;
    }
    if ((jt_number(js, t, v, &d) != 0) || (d < 0.0) || (d > (double)max) ||
        (d != (double)(uint32_t)d)) {
        return -EINVAL;
    }
    *out = (uint32_t)d;
    return 0;
}

static bool version_valid(const char *v) {
    if (v[0] == '\0') {
        return false;
    }
    for (const char *p = v; *p != '\0'; p++) {
        if (!((isalnum((unsigned char)*p) != 0) || (*p == '.') || (*p == '-') ||
              (*p == '+') || (*p == '_'))) {
            return false;
        }
    }
    return true;
}

int ota_manifest_parse(const char *js, size_t len, ota_manifest_t *m, char *err,
                       size_t errlen) {
    jtok_t t[MANIFEST_TOKENS];
    int n, files, rc;

    (void)memset(m, 0, sizeof(*m));
    n = jt_parse(js, len, t, MANIFEST_TOKENS);
    if ((n < 0) || (t[0].type != JT_OBJECT)) {
        seterr(err, errlen, "manifest is not a JSON object");
        return -EINVAL;
    }
    if ((get_str(js, t, 0, "package_id", m->package_id,
                 sizeof(m->package_id)) != 0) ||
        (ota_pkg_id_valid(m->package_id) == 0)) {
        seterr(err, errlen, "invalid package_id");
        return -EINVAL;
    }
    if ((get_str(js, t, 0, "target_app", m->target_app,
                 sizeof(m->target_app)) != 0) ||
        (ecu_app_id_valid(m->target_app) == 0)) {
        seterr(err, errlen, "invalid target_app");
        return -EINVAL;
    }
    if ((get_str(js, t, 0, "version", m->version, sizeof(m->version)) != 0) ||
        !version_valid(m->version)) {
        seterr(err, errlen, "invalid version");
        return -EINVAL;
    }
    if (get_uint(js, t, 0, "security_version", 0x7fffffffu,
                 &m->security_version) != 0) {
        seterr(err, errlen, "invalid security_version");
        return -EINVAL;
    }
    m->health_window_s = OTA_HEALTH_DEFAULT;
    rc = get_uint(js, t, 0, "health_window_s", OTA_HEALTH_MAX,
                  &m->health_window_s);
    if ((rc == -EINVAL) || (m->health_window_s == 0u)) {
        seterr(err, errlen, "invalid health_window_s (1..%d)", OTA_HEALTH_MAX);
        return -EINVAL;
    }
    files = jt_obj_get(js, t, 0, "files");
    if ((files < 0) || (t[files].type != JT_ARRAY) || (t[files].size < 1) ||
        (t[files].size > OTA_MAX_FILES)) {
        seterr(err, errlen, "files must be an array of 1..%d entries",
               OTA_MAX_FILES);
        return -EINVAL;
    }
    for (int i = 0; i < t[files].size; i++) {
        int f = jt_arr_get(t, files, i);
        ota_file_t *of = &m->files[i];
        char path[64], hex[160], mode[8];
        char *end;
        long mv;

        if ((t[f].type != JT_OBJECT) ||
            (get_str(js, t, f, "path", path, sizeof(path)) != 0) ||
            (strncmp(path, PAYLOAD_PREFIX, strlen(PAYLOAD_PREFIX)) != 0) ||
            (ota_file_name_valid(&path[strlen(PAYLOAD_PREFIX)]) == 0)) {
            seterr(err, errlen, "files[%d]: invalid path", i);
            return -EINVAL;
        }
        /* length already checked by ota_file_name_valid() */
        (void)memcpy(of->name, &path[strlen(PAYLOAD_PREFIX)],
                     strlen(&path[strlen(PAYLOAD_PREFIX)]) + 1u);
        if ((get_str(js, t, f, "sha512", hex, sizeof(hex)) != 0) ||
            (ota_hex_decode(hex, strlen(hex), of->sha512, sizeof(of->sha512)) !=
             0)) {
            seterr(err, errlen, "files[%d]: invalid sha512", i);
            return -EINVAL;
        }
        if (get_str(js, t, f, "mode", mode, sizeof(mode)) != 0) {
            seterr(err, errlen, "files[%d]: invalid mode", i);
            return -EINVAL;
        }
        errno = 0;
        mv = strtol(mode, &end, 8);
        /* Permission bits within rwxr-xr-x: a numeric "<= 0755" would let 0677
         * (world-writable) through. */
        if ((errno != 0) || (*end != '\0') || (end == mode) || (mv < 0) ||
            (((unsigned long)mv & ~(unsigned long)MODE_0755) != 0u)) {
            seterr(err, errlen, "files[%d]: invalid mode", i);
            return -EINVAL;
        }
        of->mode = (uint32_t)mv;
        for (int k = 0; k < i; k++) {
            if (strcmp(m->files[k].name, of->name) == 0) {
                seterr(err, errlen, "duplicate file %s", of->name);
                return -EINVAL;
            }
        }
        m->nfiles++;
    }
    if (ota_manifest_file(m, OTA_WORKER_FILE) == NULL) {
        seterr(err, errlen,
               "payload/" OTA_WORKER_FILE " missing from manifest");
        return -EINVAL;
    }
    return 0;
}

void ota_manifest_write(const ota_manifest_t *m, sbuf_t *out) {
    char hex[129];

    sb_puts(out, "{\n  \"package_id\": ");
    sb_json_str(out, m->package_id, sizeof(m->package_id));
    sb_puts(out, ",\n  \"target_app\": ");
    sb_json_str(out, m->target_app, sizeof(m->target_app));
    sb_puts(out, ",\n  \"version\": ");
    sb_json_str(out, m->version, sizeof(m->version));
    sb_printf(out,
              ",\n  \"security_version\": %u,\n  \"health_window_s\": %u,\n  "
              "\"files\": [",
              m->security_version, m->health_window_s);
    for (int i = 0; i < m->nfiles; i++) {
        ota_hex_encode(m->files[i].sha512, 64, hex);
        sb_printf(out,
                  "%s\n    {\"path\": \"" PAYLOAD_PREFIX
                  "%s\", \"mode\": \"%04o\", \"sha512\": \"%s\"}",
                  (i != 0) ? "," : "", m->files[i].name, m->files[i].mode, hex);
    }
    sb_puts(out, "\n  ]\n}\n");
}

const ota_file_t *ota_manifest_file(const ota_manifest_t *m, const char *name) {
    for (int i = 0; i < m->nfiles; i++) {
        if (strcmp(m->files[i].name, name) == 0) {
            return &m->files[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------------ */
/* Verification                                                              */
/* ------------------------------------------------------------------------ */

int ota_signature_check(const uint8_t *msg, size_t len, const char *sig_hex,
                        size_t sig_len, const uint8_t pubkey[32]) {
    uint8_t sig[64];

    if (ota_hex_decode(sig_hex, sig_len, sig, sizeof(sig)) != 0) {
        return -1;
    }
    return crypto_ed25519_check(sig, pubkey, msg, len) == 0 ? 0 : -1;
}

/* Find the manifest and signature members; reject unknown or duplicate members.
 */
static ota_verify_t split_members(ota_member_t *mem, int n,
                                  const ota_member_t **man,
                                  const ota_member_t **sig, char *err,
                                  size_t errlen) {
    *man = *sig = NULL;
    for (int i = 0; i < n; i++) {
        const char *name = mem[i].name;

        for (int k = 0; k < i; k++) {
            if (strcmp(mem[k].name, name) == 0) {
                seterr(err, errlen, "duplicate archive member %s", name);
                return OTA_E_FORMAT;
            }
        }
        if (strcmp(name, "manifest.json") == 0) {
            *man = &mem[i];
        } else if (strcmp(name, "manifest.sig") == 0) {
            *sig = &mem[i];
        } else if ((strncmp(name, PAYLOAD_PREFIX, strlen(PAYLOAD_PREFIX)) !=
                    0) ||
                   (ota_file_name_valid(&name[strlen(PAYLOAD_PREFIX)]) == 0)) {
            seterr(err, errlen, "unexpected archive member %s", name);
            return OTA_E_FORMAT;
        } else {
            /* valid payload member */
        }
    }
    if ((*man == NULL) || ((*man)->size > (size_t)OTA_MANIFEST_MAX)) {
        seterr(err, errlen, "manifest.json missing or too large");
        return OTA_E_FORMAT;
    }
    if (*sig == NULL) {
        seterr(err, errlen, "manifest.sig missing");
        return OTA_E_SIGNATURE;
    }
    return OTA_OK;
}

ota_verify_t ota_package_verify(const uint8_t *buf, size_t len,
                                const uint8_t pubkey[32], ota_manifest_t *m,
                                ota_member_t *payload, int *npayload, char *err,
                                size_t errlen) {
    ota_member_t mem[OTA_MAX_MEMBERS];
    const ota_member_t *man, *sig;
    ota_verify_t vr;
    int n;

    *npayload = 0;
    if (len > OTA_MAX_PACKAGE) {
        seterr(err, errlen, "package larger than %u bytes", OTA_MAX_PACKAGE);
        return OTA_E_FORMAT;
    }
    n = ota_tar_parse(buf, len, mem, OTA_MAX_MEMBERS);
    if (n < 0) {
        seterr(err, errlen, "not a valid ustar archive");
        return OTA_E_FORMAT;
    }
    if ((vr = split_members(mem, n, &man, &sig, err, errlen)) != OTA_OK) {
        return vr;
    }
    if (ota_signature_check(man->data, man->size, (const char *)sig->data,
                            sig->size, pubkey) != 0) {
        seterr(err, errlen, "Ed25519 signature of manifest.json is invalid");
        return OTA_E_SIGNATURE;
    }
    if (ota_manifest_parse((const char *)man->data, man->size, m, err,
                           errlen) != 0) {
        return OTA_E_FORMAT;
    }
    if (n - 2 != m->nfiles) {
        seterr(err, errlen, "archive has %d payload files, manifest lists %d",
               n - 2, m->nfiles);
        return OTA_E_HASH;
    }
    for (int i = 0; i < m->nfiles; i++) {
        const ota_file_t *f = &m->files[i];
        const ota_member_t *pm = NULL;
        uint8_t h[64];

        for (int k = 0; k < n; k++) {
            if ((strncmp(mem[k].name, PAYLOAD_PREFIX, strlen(PAYLOAD_PREFIX)) ==
                 0) &&
                (strcmp(&mem[k].name[strlen(PAYLOAD_PREFIX)], f->name) == 0)) {
                pm = &mem[k];
            }
        }
        if (pm == NULL) {
            seterr(err, errlen, "payload/%s listed in manifest but missing",
                   f->name);
            return OTA_E_HASH;
        }
        crypto_sha512(h, pm->data, pm->size);
        if (crypto_verify64(h, f->sha512) != 0) {
            seterr(err, errlen, "SHA-512 mismatch for payload/%s", f->name);
            return OTA_E_HASH;
        }
        payload[*npayload] = *pm;
        (void)snprintf(payload[*npayload].name, sizeof(payload[*npayload].name),
                       "%s", f->name);
        payload[*npayload].mode = f->mode;
        (*npayload)++;
    }
    return OTA_OK;
}

int ota_package_peek(const uint8_t *buf, size_t len, ota_manifest_t *m) {
    ota_member_t mem[OTA_MAX_MEMBERS];
    const ota_member_t *man, *sig;
    int n = ota_tar_parse(buf, len, mem, OTA_MAX_MEMBERS);

    if (n < 0) {
        return -EINVAL;
    }
    if (split_members(mem, n, &man, &sig, NULL, 0) != OTA_OK) {
        return -EINVAL;
    }
    return ota_manifest_parse((const char *)man->data, man->size, m, NULL, 0);
}
