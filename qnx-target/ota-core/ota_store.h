/*
 * Persistent OTA state on the target file system (portable POSIX).
 *
 *   <state_dir>/<app>/A/, B/        installed slots: payload files +
 * manifest.json + manifest.sig <state_dir>/<app>/active        "A" or "B": the
 * committed slot, replaced atomically <state_dir>/<app>/state.json
 * ota_record_t, replaced atomically
 *
 * Atomic replace = write temp file, fsync, rename(), fsync directory.
 */
#ifndef OTA_STORE_H
#define OTA_STORE_H

#include <stddef.h>
#include <stdint.h>

#include "ota_common.h"
#include "ota_pkg.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t state; /* ota_app_state_t */
    uint8_t active_slot;
    uint8_t trial_slot;
    uint32_t security_version;
    char package_id[OTA_PKG_ID_MAX];
    char slot_version[2][ECU_VERSION_MAX];
    uint32_t commits;
    uint32_t rollbacks;
    uint32_t trial_security_version; /* of the package in trial: completes an
                                        interrupted commit */
} ota_record_t;

const char *ota_app_state_name(int state);

int ota_mkdirs(const char *path, unsigned mode);
int ota_atomic_write(const char *path, const void *data, size_t len,
                     unsigned mode);
/* Reads a whole file (max bytes). *buf is malloc()ed and NUL-terminated. */
int ota_read_file(const char *path, uint8_t **buf, size_t *len, size_t max);
/* Removes a directory and the regular files it contains (no subdirectories). */
int ota_remove_dir(const char *path);

void ota_record_init(ota_record_t *r);
int ota_record_load(const char *app_dir,
                    ota_record_t *r); /* -ENOENT if absent */
int ota_record_save(const char *app_dir, const ota_record_t *r);

int ota_active_load(const char *app_dir, uint8_t *slot); /* -ENOENT if absent */
int ota_active_save(const char *app_dir, uint8_t slot);

/*
 * Install verified payload files + manifest into <app_dir>/<slot>:
 * written into <slot>.new, fsynced, then renamed over the slot directory.
 */
int ota_slot_install(const char *app_dir, uint8_t slot,
                     const ota_member_t *files, int nfiles,
                     const uint8_t *manifest, size_t manifest_len,
                     const uint8_t *sig, size_t sig_len);

/*
 * Re-verify an installed slot against its signed manifest (detects tampering
 * between prepare and execute). Returns OTA_OK / OTA_E_* and fills *m.
 */
ota_verify_t ota_slot_verify(const char *app_dir, uint8_t slot,
                             const uint8_t pubkey[32], ota_manifest_t *m,
                             char *err, size_t errlen);

void ota_slot_path(const char *app_dir, uint8_t slot, const char *file,
                   char *out, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* OTA_STORE_H */
