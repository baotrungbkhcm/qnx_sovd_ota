#include "ota_store.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ecu_proto.h"
#include "jtok.h"
#include "monocypher-ed25519.h"
#include "sbuf.h"

#define MODE_0644 0x1A4u /* rw-r--r-- */
#define MODE_0755 0x1EDu /* rwxr-xr-x */
#define MODE_0777 0x1FFu /* rwxrwxrwx */

static void seterr(char *err, size_t n, const char *fmt, ...) {
    va_list ap;

    if ((err == NULL) || (n == 0u)) {
        return;
    }
    va_start(ap, fmt);
    (void)vsnprintf(err, n, fmt, ap);
    va_end(ap);
}

const char *ota_app_state_name(int state) {
    const char *name;

    switch (state) {
        case OTA_APP_IDLE:
            name = "idle";
            break;
        case OTA_APP_PREPARED:
            name = "prepared";
            break;
        case OTA_APP_TRIAL:
            name = "trial";
            break;
        case OTA_APP_ROLLED_BACK:
            name = "rolled_back";
            break;
        default:
            name = "unknown";
            break;
    }
    return name;
}

static int state_from_name(const char *s) {
    for (int i = (int)OTA_APP_IDLE; i <= (int)OTA_APP_ROLLED_BACK; i++) {
        if (strcmp(ota_app_state_name(i), s) == 0) {
            return i;
        }
    }
    return -1;
}

int ota_mkdirs(const char *path, unsigned mode) {
    char tmp[512];
    size_t n = strlen(path);
    size_t i = 1u;

    if ((n == 0u) || (n >= sizeof(tmp))) {
        return -EINVAL;
    }
    (void)memcpy(tmp, path, n + 1u);
    while (tmp[i] != '\0') {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, mode) != 0) {
                /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set
                 * by mkdir() on failure */
                if (errno != EEXIST) {
                    return -errno;
                }
            }
            tmp[i] = '/';
        }
        i++;
    }
    if (mkdir(tmp, mode) != 0) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * mkdir() on failure */
        if (errno != EEXIST) {
            return -errno;
        }
    }
    return 0;
}

static int fsync_dir_of(const char *path) {
    char dir[512];
    const char *slash = strrchr(path, '/');
    int fd;
    int rc = 0;

    if (slash == NULL) {
        (void)snprintf(dir, sizeof(dir), ".");
    } else {
        ptrdiff_t dlen = slash - path;

        (void)snprintf(dir, sizeof(dir), "%.*s", (int)dlen, path);
        if (dir[0] == '\0') {
            (void)snprintf(dir, sizeof(dir), "/");
        }
    }
    fd = open(dir, O_RDONLY);
    if (fd == -1) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * open() on failure */
        return -errno;
    }
    if (fsync(fd) != 0) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * fsync() on failure */
        if (errno != EINVAL) { /* some FS do not support dir fsync */
            rc = -errno;
        }
    }
    (void)close(fd);
    return rc;
}

static int write_all(int fd, const void *data, size_t len) {
    const uint8_t *p = data;
    size_t off = 0;

    while (off < len) {
        ssize_t n = write(fd, &p[off], len - off);
        if (n < 0) {
            /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
             * write() on failure */
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        off += (size_t)n;
    }
    return 0;
}

static int write_file_synced(const char *path, const void *data, size_t len,
                             unsigned mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    int rc;

    if (fd == -1) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * open() on failure */
        return -errno;
    }
    rc = write_all(fd, data, len);
    if ((rc == 0) && (fchmod(fd, mode) != 0)) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * fchmod() on failure */
        rc = -errno;
    }
    if ((rc == 0) && (fsync(fd) != 0)) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * fsync() on failure */
        rc = -errno;
    }
    if ((close(fd) != 0) && (rc == 0)) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * close() on failure */
        rc = -errno;
    }
    return rc;
}

int ota_atomic_write(const char *path, const void *data, size_t len,
                     unsigned mode) {
    char tmp[512];
    int rc;

    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) {
        return -ENAMETOOLONG;
    }
    rc = write_file_synced(tmp, data, len, mode);
    if ((rc == 0) && (rename(tmp, path) != 0)) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * rename() on failure */
        rc = -errno;
    }
    if (rc != 0) {
        (void)unlink(tmp);
        return rc;
    }
    return fsync_dir_of(path);
}

int ota_read_file(const char *path, uint8_t **buf, size_t *len, size_t max) {
    struct stat st;
    uint8_t *p;
    size_t got = 0;
    size_t size;
    /* O_NONBLOCK: a FIFO named like a package must not block the caller in
     * open(). */
    int fd = open(path, O_RDONLY | O_NONBLOCK);

    *buf = NULL;
    *len = 0;
    if (fd == -1) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * open() on failure */
        return -errno;
    }
    if ((fstat(fd, &st) != 0) || !S_ISREG(st.st_mode)) {
        (void)close(fd);
        return -EINVAL;
    }
    if ((uint64_t)st.st_size > max) {
        (void)close(fd);
        return -EFBIG;
    }
    size = (size_t)st.st_size;
    p = malloc(size + 1u);
    if (p == NULL) {
        (void)close(fd);
        return -ENOMEM;
    }
    while (got < size) {
        ssize_t n = read(fd, &p[got], size - got);
        if (n < 0) {
            /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
             * read() on failure */
            if (errno == EINTR) {
                continue;
            }
        }
        if (n <= 0) {
            break;
        }
        got += (size_t)n;
    }
    (void)close(fd);
    if (got != size) {
        free(p);
        return -EIO;
    }
    p[got] = 0u;
    *buf = p;
    *len = got;
    return 0;
}

int ota_remove_dir(const char *path) {
    DIR *d = opendir(path);
    struct dirent *e;
    char file[600];

    if (d == NULL) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * opendir() on failure */
        return (errno == ENOENT) ? 0 : -errno;
    }
    while ((e = readdir(d)) != NULL) {
        if ((strcmp(e->d_name, ".") == 0) || (strcmp(e->d_name, "..") == 0)) {
            continue;
        }
        (void)snprintf(file, sizeof(file), "%s/%s", path, e->d_name);
        if (unlink(file) != 0) {
            /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
             * unlink() on failure */
            int rc = -errno;
            (void)closedir(d);
            return rc;
        }
    }
    (void)closedir(d);
    if (rmdir(path) != 0) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * rmdir() on failure */
        return -errno;
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Records                                                                   */
/* ------------------------------------------------------------------------ */

void ota_record_init(ota_record_t *r) {
    (void)memset(r, 0, sizeof(*r));
    r->state = OTA_APP_IDLE;
    r->active_slot = ECU_SLOT_A;
    r->trial_slot = ECU_SLOT_B;
}

int ota_record_save(const char *app_dir, const ota_record_t *r) {
    char path[512];
    sbuf_t b;
    int rc;

    (void)snprintf(path, sizeof(path), "%s/state.json", app_dir);
    sb_init(&b, 4096);
    sb_printf(&b,
              "{\"state\":\"%s\",\"active_slot\":\"%c\",\"trial_slot\":\"%c\","
              "\"security_version\":%u,",
              ota_app_state_name(r->state), ecu_slot_char(r->active_slot),
              ecu_slot_char(r->trial_slot), r->security_version);
    sb_puts(&b, "\"package_id\":");
    sb_json_str(&b, r->package_id, sizeof(r->package_id));
    sb_puts(&b, ",\"version_A\":");
    sb_json_str(&b, r->slot_version[0], ECU_VERSION_MAX);
    sb_puts(&b, ",\"version_B\":");
    sb_json_str(&b, r->slot_version[1], ECU_VERSION_MAX);
    sb_printf(
        &b, ",\"commits\":%u,\"rollbacks\":%u,\"trial_security_version\":%u}\n",
        r->commits, r->rollbacks, r->trial_security_version);
    rc = (b.failed != 0) ? -ENOMEM
                         : ota_atomic_write(path, b.data, b.len, MODE_0644);
    sb_free(&b);
    return rc;
}

static int rec_slot(const char *js, const jtok_t *t, const char *key,
                    uint8_t *out) {
    char s[4];
    int v;

    if (jt_string(js, t, jt_obj_get(js, t, 0, key), s, sizeof(s)) != 0) {
        return -1;
    }
    v = ((s[0] != '\0') && (s[1] == '\0')) ? ecu_slot_from_char(s[0]) : -1;
    if (v < 0) {
        return -1;
    }
    *out = (uint8_t)v;
    return 0;
}

static int rec_uint(const char *js, const jtok_t *t, const char *key,
                    uint32_t *out) {
    double d;

    if ((jt_number(js, t, jt_obj_get(js, t, 0, key), &d) != 0) || (d < 0.0) ||
        (d > 4294967295.0)) {
        return -1;
    }
    *out = (uint32_t)d;
    return 0;
}

int ota_record_load(const char *app_dir, ota_record_t *r) {
    char path[512], st[16];
    uint8_t *buf;
    const char *js;
    size_t len;
    jtok_t t[64];
    int rc;
    int state = -1;
    bool ok;

    ota_record_init(r);
    (void)snprintf(path, sizeof(path), "%s/state.json", app_dir);
    rc = ota_read_file(path, &buf, &len, 4096);
    if (rc != 0) {
        return rc;
    }
    js = (const char *)buf;
    rc = -EBADMSG;
    ok = (jt_parse(js, len, t, 64) > 0) && (t[0].type == JT_OBJECT);
    if (ok) {
        ok = jt_string(js, t, jt_obj_get(js, t, 0, "state"), st, sizeof(st)) ==
             0;
    }
    if (ok) {
        state = state_from_name(st);
        ok = state >= 0;
    }
    if (ok) {
        ok = rec_slot(js, t, "active_slot", &r->active_slot) == 0;
    }
    if (ok) {
        ok = rec_slot(js, t, "trial_slot", &r->trial_slot) == 0;
    }
    if (ok) {
        ok = rec_uint(js, t, "security_version", &r->security_version) == 0;
    }
    if (ok) {
        ok = jt_string(js, t, jt_obj_get(js, t, 0, "package_id"), r->package_id,
                       sizeof(r->package_id)) == 0;
    }
    if (ok) {
        ok = jt_string(js, t, jt_obj_get(js, t, 0, "version_A"),
                       r->slot_version[0], ECU_VERSION_MAX) == 0;
    }
    if (ok) {
        ok = jt_string(js, t, jt_obj_get(js, t, 0, "version_B"),
                       r->slot_version[1], ECU_VERSION_MAX) == 0;
    }
    if (ok) {
        r->state = (uint8_t)state;
        (void)rec_uint(js, t, "commits", &r->commits);
        (void)rec_uint(js, t, "rollbacks", &r->rollbacks);
        (void)rec_uint(js, t, "trial_security_version",
                       &r->trial_security_version);
        rc = 0;
    } else {
        ota_record_init(r);
    }
    free(buf);
    return rc;
}

int ota_active_load(const char *app_dir, uint8_t *slot) {
    char path[512];
    uint8_t *buf;
    size_t len;
    int rc, s;

    (void)snprintf(path, sizeof(path), "%s/active", app_dir);
    rc = ota_read_file(path, &buf, &len, 16);
    if (rc != 0) {
        return rc;
    }
    s = ((len >= 1u) && ((len == 1u) || ((char)buf[1] == '\n')))
            ? ecu_slot_from_char((char)buf[0])
            : -1;
    free(buf);
    if (s < 0) {
        return -EBADMSG;
    }
    *slot = (uint8_t)s;
    return 0;
}

int ota_active_save(const char *app_dir, uint8_t slot) {
    char path[512], v[2] = {ecu_slot_char(slot), '\n'};

    (void)snprintf(path, sizeof(path), "%s/active", app_dir);
    return ota_atomic_write(path, v, 2, MODE_0644);
}

/* ------------------------------------------------------------------------ */
/* Slots                                                                     */
/* ------------------------------------------------------------------------ */

void ota_slot_path(const char *app_dir, uint8_t slot, const char *file,
                   char *out, size_t len) {
    if (file != NULL) {
        (void)snprintf(out, len, "%s/%c/%s", app_dir, ecu_slot_char(slot),
                       file);
    } else {
        (void)snprintf(out, len, "%s/%c", app_dir, ecu_slot_char(slot));
    }
}

int ota_slot_install(const char *app_dir, uint8_t slot,
                     const ota_member_t *files, int nfiles,
                     const uint8_t *manifest, size_t manifest_len,
                     const uint8_t *sig, size_t sig_len) {
    char dir[512], tmp[540], path[700];
    int rc;

    ota_slot_path(app_dir, slot, NULL, dir, sizeof(dir));
    (void)snprintf(tmp, sizeof(tmp), "%s.new", dir);
    rc = ota_remove_dir(tmp);
    if (rc != 0) {
        return rc;
    }
    if (mkdir(tmp, MODE_0755) != 0) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * mkdir() on failure */
        return -errno;
    }
    for (int i = 0; i < nfiles; i++) {
        if (ota_file_name_valid(files[i].name) == 0) {
            return -EINVAL;
        }
        (void)snprintf(path, sizeof(path), "%s/%s", tmp, files[i].name);
        rc = write_file_synced(path, files[i].data, files[i].size,
                               files[i].mode & MODE_0755);
        if (rc != 0) {
            return rc;
        }
    }
    (void)snprintf(path, sizeof(path), "%s/manifest.json", tmp);
    rc = write_file_synced(path, manifest, manifest_len, MODE_0644);
    if (rc != 0) {
        return rc;
    }
    (void)snprintf(path, sizeof(path), "%s/manifest.sig", tmp);
    rc = write_file_synced(path, sig, sig_len, MODE_0644);
    if (rc != 0) {
        return rc;
    }
    rc = fsync_dir_of(path);
    if (rc != 0) {
        return rc;
    }
    rc = ota_remove_dir(dir);
    if (rc != 0) {
        return rc;
    }
    if (rename(tmp, dir) != 0) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * rename() on failure */
        return -errno;
    }
    return fsync_dir_of(dir);
}

ota_verify_t ota_slot_verify(const char *app_dir, uint8_t slot,
                             const uint8_t pubkey[32], ota_manifest_t *m,
                             char *err, size_t errlen) {
    char path[600];
    uint8_t *man = NULL, *sig = NULL, *data = NULL;
    size_t man_len, sig_len, len;
    ota_verify_t vr = OTA_E_FORMAT;

    ota_slot_path(app_dir, slot, "manifest.json", path, sizeof(path));
    if (ota_read_file(path, &man, &man_len, OTA_MANIFEST_MAX) != 0) {
        seterr(err, errlen, "slot %c: manifest.json missing",
               ecu_slot_char(slot));
        goto out;
    }
    ota_slot_path(app_dir, slot, "manifest.sig", path, sizeof(path));
    if ((ota_read_file(path, &sig, &sig_len, 256) != 0) ||
        (ota_signature_check(man, man_len, (const char *)sig, sig_len,
                             pubkey) != 0)) {
        seterr(err, errlen, "slot %c: manifest signature invalid",
               ecu_slot_char(slot));
        vr = OTA_E_SIGNATURE;
        goto out;
    }
    if (ota_manifest_parse((const char *)man, man_len, m, err, errlen) != 0) {
        goto out;
    }
    for (int i = 0; i < m->nfiles; i++) {
        uint8_t h[64];
        struct stat st;
        int rc;

        ota_slot_path(app_dir, slot, m->files[i].name, path, sizeof(path));
        rc = ota_read_file(path, &data, &len, OTA_MAX_PACKAGE);
        if (rc == 0) {
            rc = stat(path, &st);
        }
        if (rc != 0) {
            seterr(err, errlen, "slot %c: %s missing", ecu_slot_char(slot),
                   m->files[i].name);
            vr = OTA_E_HASH;
            goto out;
        }
        crypto_sha512(h, data, len);
        free(data);
        data = NULL;
        if ((crypto_verify64(h, m->files[i].sha512) != 0) ||
            ((st.st_mode & MODE_0777) != (m->files[i].mode & MODE_0755))) {
            seterr(err, errlen, "slot %c: %s modified after installation",
                   ecu_slot_char(slot), m->files[i].name);
            vr = OTA_E_HASH;
            goto out;
        }
    }
    vr = OTA_OK;
out:
    free(man);
    free(sig);
    free(data);
    return vr;
}
