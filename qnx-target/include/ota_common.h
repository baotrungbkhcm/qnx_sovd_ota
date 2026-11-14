/*
 * Shared definitions between ota-core and the SOVD gateway: package status,
 * per-app OTA status and the native message interface of ota-core
 * (/dev/name/local/ota-core). Fixed-size structures only.
 */
#ifndef OTA_COMMON_H
#define OTA_COMMON_H

#include <stdint.h>

#include "ecu_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OTA_SERVICE_NAME "ota-core"
#define OTA_PKG_ID_MAX 48
#define OTA_PKG_SUFFIX ".vpkg"
#define OTA_MAX_PKGS 16
#define OTA_STEP_MAX 48
#define OTA_MSG_TEXT_MAX 96
#define OTA_ERRCODE_MAX 32
#define OTA_CODE_MAX 16
#define OTA_EVENT_NAME_MAX 48
#define OTA_CLIENT_MAX 64
#define OTA_AUDIT_MAX 16 /* records per OTA_MSG_AUDIT reply */

typedef enum {
    OTA_APP_IDLE = 0,
    OTA_APP_PREPARED, /* package verified and installed in the inactive slot */
    OTA_APP_TRIAL, /* trial worker serving through the proxy, being supervised
                    */
    OTA_APP_ROLLED_BACK, /* last trial failed, previous version restored */
} ota_app_state_t;

typedef enum { OTA_OP_PREPARE = 1, OTA_OP_EXECUTE, OTA_OP_AUTOMATED } ota_op_t;

typedef enum {
    OTA_PHASE_NONE = 0,
    OTA_PHASE_PREPARE,
    OTA_PHASE_EXECUTE
} ota_phase_t;

/* Values follow the SOVD update status: pending, inProgress, failed, completed.
 */
typedef enum {
    OTA_ST_PENDING = 0,
    OTA_ST_IN_PROGRESS,
    OTA_ST_FAILED,
    OTA_ST_COMPLETED
} ota_status_t;

typedef struct {
    char id[OTA_PKG_ID_MAX];
    char app[ECU_APP_ID_MAX]; /* empty if the manifest is unreadable */
    char version[ECU_VERSION_MAX];
    uint32_t security_version;
    uint32_t health_window_s;
    uint64_t size;
    uint8_t phase;    /* ota_phase_t  */
    uint8_t status;   /* ota_status_t */
    uint8_t progress; /* 0..100       */
    uint8_t reserved;
    char step[OTA_STEP_MAX];
    char error_code[OTA_ERRCODE_MAX]; /* SOVD error_code, empty if none     */
    char vendor_code[OTA_CODE_MAX];   /* OTA-xxxx when error_code is set    */
    char message[OTA_MSG_TEXT_MAX];
} ota_pkg_info_t;

typedef struct {
    char app[ECU_APP_ID_MAX];
    uint8_t state; /* ota_app_state_t */
    uint8_t active_slot;
    uint8_t trial_slot;
    uint8_t criticality;
    uint32_t security_version; /* anti-rollback counter */
    char active_version[ECU_VERSION_MAX];
    char package_id[OTA_PKG_ID_MAX]; /* prepared / in trial / last processed */
    uint32_t event_seq;              /* incremented for every OTA fault event */
    char event_code[OTA_CODE_MAX];
    char event_name[OTA_EVENT_NAME_MAX];
    char event_detail[OTA_MSG_TEXT_MAX];
    uint64_t last_rollback_us; /* detection -> previous version serving */
    uint32_t commits;
    uint32_t rollbacks;
    uint32_t restarts; /* self-healing restarts of the committed version */
    uint32_t reserved;
    uint64_t
        last_restart_us; /* failure detected -> restarted version serving */
} ota_app_status_t;

/*
 * Audit record (DESIGN.md S10): who asked for what, and every outcome.
 * event: request, rejected, prepared, committed, failed, healed, recovered
 */
typedef struct {
    uint64_t time_s;          /* wall clock, seconds since the epoch */
    char pkg[OTA_PKG_ID_MAX]; /* empty for app events without package */
    char app[ECU_APP_ID_MAX];
    char event[16];
    char result[OTA_CODE_MAX];   /* request: operation; OK, errno name or
                                    OTA-/SEC- code */
    char client[OTA_CLIENT_MAX]; /* request: client identity; otherwise empty */
    char detail[OTA_MSG_TEXT_MAX];
} ota_audit_rec_t;

/* ------------------------------------------------------------------------ */
/* Native messages to ota-core                                               */
/* ------------------------------------------------------------------------ */

#define OTA_MSG_BASE 0x4100u

/*
 * HAM notification pulses to ota-core (ham_action_notify_pulse()):
 * value = (app index << 8) | (slot << 4) | kind
 */
#define OTA_HAM_DEATH 1
#define OTA_HAM_HEARTBEAT 2
#define OTA_HAM_VALUE(app, slot, kind) (((app) << 8) | ((slot) << 4) | (kind))

typedef enum {
    OTA_MSG_LIST = OTA_MSG_BASE + 1u, /* reply: ota_list_reply_t  */
    OTA_MSG_GET = OTA_MSG_BASE + 2u,  /* ota_msg_id_t, reply: ota_pkg_info_t */
    OTA_MSG_ACTION =
        OTA_MSG_BASE + 3u, /* ota_msg_id_t with hdr.op = ota_op_t */
    OTA_MSG_APP_STATUS =
        OTA_MSG_BASE +
        4u, /* ota_msg_id_t (id = app), reply: ota_app_status_t */
    OTA_MSG_AUDIT =
        OTA_MSG_BASE +
        5u /* ecu_msg_hdr_t, reply: ota_audit_reply_t (newest first) */
} ota_msg_type_t;

typedef struct {
    ecu_msg_hdr_t hdr;
    char id[OTA_PKG_ID_MAX];
} ota_msg_id_t;

/* OTA_MSG_ACTION: ota_msg_id_t followed by the client identity (gateway: peer
 * address, auth). */
typedef struct {
    ecu_msg_hdr_t hdr;
    char id[OTA_PKG_ID_MAX];
    char client[OTA_CLIENT_MAX];
} ota_msg_action_t;

typedef struct {
    uint32_t count;
    uint32_t reserved;
    char ids[OTA_MAX_PKGS][OTA_PKG_ID_MAX];
} ota_list_reply_t;

typedef struct {
    uint32_t count;
    uint32_t reserved;
    ota_audit_rec_t recs[OTA_AUDIT_MAX];
} ota_audit_reply_t;

/*
 * Error codes returned by ota-core (negative in the C API, MsgError() over
 * IPC): ENOENT      unknown package / app EINPROGRESS another update is being
 * executed ENOEXEC     package is not prepared (execute without prepare) EPERM
 * caller is not allowed to trigger updates
 */

#ifdef __cplusplus
}
#endif

#endif /* OTA_COMMON_H */
