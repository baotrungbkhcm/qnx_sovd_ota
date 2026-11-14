/*
 * Update package format (portable, host-tested).
 *
 *   <package-id>.vpkg   POSIX ustar archive with exactly these regular files:
 *     manifest.json       package metadata + SHA-512 of every payload file
 *     manifest.sig        Ed25519 signature (RFC 8032) over manifest.json, 128
 * hex chars payload/<name>      payload files listed in the manifest;
 * payload/ecu-worker is required
 *
 * Verification order: archive structure -> signature -> manifest -> file
 * hashes.
 */
#ifndef OTA_PKG_H
#define OTA_PKG_H

#include <stddef.h>
#include <stdint.h>

#include "ecu_common.h"
#include "ota_common.h"
#include "sbuf.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OTA_MAX_FILES 6
#define OTA_MAX_MEMBERS (OTA_MAX_FILES + 2)
#define OTA_FILE_NAME_MAX 32 /* payload file name, without "payload/" */
#define OTA_MAX_PACKAGE (16u * 1024u * 1024u)
#define OTA_MANIFEST_MAX 4096
#define OTA_WORKER_FILE "ecu-worker"
#define OTA_CONFIG_FILE "app.conf"
#define OTA_HEALTH_DEFAULT 10
#define OTA_HEALTH_MAX 300

typedef enum {
    OTA_OK = 0,
    OTA_E_FORMAT,    /* OTA-0004: archive or manifest malformed       */
    OTA_E_SIGNATURE, /* OTA-0001: signature missing or invalid        */
    OTA_E_HASH,      /* OTA-0002: payload does not match the manifest */
} ota_verify_t;

typedef struct {
    char name[OTA_FILE_NAME_MAX];
    uint8_t sha512[64];
    uint32_t mode;
} ota_file_t;

typedef struct {
    char package_id[OTA_PKG_ID_MAX];
    char target_app[ECU_APP_ID_MAX];
    char version[ECU_VERSION_MAX];
    uint32_t security_version;
    uint32_t health_window_s;
    int nfiles;
    ota_file_t files[OTA_MAX_FILES];
} ota_manifest_t;

typedef struct {
    char name[100];
    const uint8_t *data;
    size_t size;
    uint32_t mode;
} ota_member_t;

/* Hex helpers. ota_hex_decode() needs exactly 2*len hex digits (surrounding
 * whitespace ignored). */
void ota_hex_encode(const uint8_t *in, size_t len, char *out);
int ota_hex_decode(const char *hex, size_t hexlen, uint8_t *out, size_t len);

/* [A-Za-z0-9._-]{1,47}, not starting with '.' */
int ota_pkg_id_valid(const char *id);
/* [A-Za-z0-9._-]{1,31}, not starting with '.' */
int ota_file_name_valid(const char *name);

/* ustar: regular files only, no prefix field. Members point into buf. Returns
 * count or -EINVAL. */
int ota_tar_parse(const uint8_t *buf, size_t len, ota_member_t *m, int max);
int ota_tar_write(sbuf_t *out, const ota_member_t *m, int n);

/* Returns 0 or -EINVAL with a reason in err. */
int ota_manifest_parse(const char *js, size_t len, ota_manifest_t *m, char *err,
                       size_t errlen);
void ota_manifest_write(const ota_manifest_t *m, sbuf_t *out);
const ota_file_t *ota_manifest_file(const ota_manifest_t *m, const char *name);

/* 0 if sig_hex (128 hex digits) is a valid Ed25519 signature of msg, else -1.
 */
int ota_signature_check(const uint8_t *msg, size_t len, const char *sig_hex,
                        size_t sig_len, const uint8_t pubkey[32]);

/*
 * Verify a complete package. On success fills *m and members[0..*nmembers) with
 * the payload files in manifest order and returns OTA_OK. err receives a
 * reason.
 */
ota_verify_t ota_package_verify(const uint8_t *buf, size_t len,
                                const uint8_t pubkey[32], ota_manifest_t *m,
                                ota_member_t *payload, int *npayload, char *err,
                                size_t errlen);

/* Manifest without signature check (for listing only). */
int ota_package_peek(const uint8_t *buf, size_t len, ota_manifest_t *m);

#ifdef __cplusplus
}
#endif

#endif /* OTA_PKG_H */
