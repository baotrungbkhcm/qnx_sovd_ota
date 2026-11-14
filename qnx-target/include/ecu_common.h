/*
 * Shared definitions for all QNX SOVD platform processes:
 * service-proxy, ecu-worker, ota-core and sovd-gateway.
 *
 * All structures are fixed-size and contain no pointers so that they can be
 * sent as native QNX messages, devctl payloads or stored in shared memory.
 */
#ifndef ECU_COMMON_H
#define ECU_COMMON_H

#include <stdint.h>
#include <stddef.h>

#ifdef __QNXNTO__
#include <devctl.h>
#include <sys/iomsg.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------ */
/* Naming                                                                    */
/* ------------------------------------------------------------------------ */

#define ECU_DEV_DIR "/dev/ecu"   /* proxies: /dev/ecu/<app>                  */
#define ECU_NAME_FMT "ecu/%s/%c" /* workers: /dev/name/local/ecu/<app>/<slot> \
                                  */
#define ECU_SHM_FMT "/ecu_%s_%c" /* handover state per app and slot */

#define ECU_APP_ID_MAX 16
#define ECU_VERSION_MAX 16
#define ECU_SIGNAL_ID_MAX 24
#define ECU_UNIT_MAX 8
#define ECU_SIGNALS_MAX 16
#define ECU_DEPS_MAX 4
#define ECU_DETAIL_MAX 64
#define ECU_JSON_MAX 4096

#define ECU_SLOT_A 0
#define ECU_SLOT_B 1

typedef enum {
    ECU_CRIT_COMFORT = 0, /* may be updated while driving */
    ECU_CRIT_SAFETY = 1   /* vehicle must be parked       */
} ecu_criticality_t;

typedef enum {
    ECU_ROLE_ACTIVE = 0, /* committed version, owns snapshot buffer 0 */
    ECU_ROLE_TRIAL = 1   /* candidate version, writes buffer 1 only   */
} ecu_role_t;

typedef enum {
    ECU_GEAR_P = 0,
    ECU_GEAR_R = 1,
    ECU_GEAR_N = 2,
    ECU_GEAR_D = 3
} ecu_gear_t;

/* ------------------------------------------------------------------------ */
/* Data model                                                                */
/* ------------------------------------------------------------------------ */

typedef struct {
    char id[ECU_SIGNAL_ID_MAX];
    char unit[ECU_UNIT_MAX];
    double value;
    uint8_t writable;
    uint8_t reserved[7];
} ecu_signal_t;

typedef struct {
    uint64_t seq;          /* incremented on every simulation step */
    uint64_t timestamp_ns; /* CLOCK_MONOTONIC of last step         */
    uint32_t count;
    uint32_t reserved;
    ecu_signal_t sig[ECU_SIGNALS_MAX];
} ecu_data_t;

typedef struct {
    char id[ECU_SIGNAL_ID_MAX];
    double value;
} ecu_signal_set_t;

typedef struct {
    char app[ECU_APP_ID_MAX];
    char version[ECU_VERSION_MAX];
    char depends_on[ECU_DEPS_MAX][ECU_APP_ID_MAX];
    uint32_t ndeps;
    uint32_t pid;
    uint8_t slot;        /* ECU_SLOT_A / ECU_SLOT_B */
    uint8_t criticality; /* ecu_criticality_t       */
    uint8_t role;        /* ecu_role_t              */
    uint8_t frozen;
    uint32_t period_us;
    uint64_t uptime_ns;
} ecu_meta_t;

typedef struct {
    int32_t result; /* 0 = pass, otherwise errno-style code */
    uint32_t checked;
    char detail[ECU_DETAIL_MAX];
} ecu_selftest_t;

/* ------------------------------------------------------------------------ */
/* Native messages (proxy / ota-core -> worker)                              */
/* ------------------------------------------------------------------------ */

/* Must be above _IO_MAX so they never collide with resource manager messages.
 */
#define ECU_MSG_BASE 0x4000u

typedef enum {
    ECU_MSG_PING = ECU_MSG_BASE + 1u,       /* reply: ecu_meta_t     */
    ECU_MSG_GET_DATA = ECU_MSG_BASE + 2u,   /* reply: ecu_data_t     */
    ECU_MSG_SET_SIGNAL = ECU_MSG_BASE + 3u, /* ecu_msg_set_signal_t  */
    ECU_MSG_SELFTEST = ECU_MSG_BASE + 4u,   /* reply: ecu_selftest_t */
    ECU_MSG_CONTROL = ECU_MSG_BASE + 5u     /* hdr.op = ecu_ctl_op_t */
} ecu_msg_type_t;

typedef enum {
    ECU_CTL_FREEZE = 1, /* stop stepping and write snapshot */
    ECU_CTL_RESUME = 2,
    ECU_CTL_SET_ROLE_ACTIVE = 3,
    ECU_CTL_SET_ROLE_TRIAL = 4,
    ECU_CTL_SNAPSHOT = 5
} ecu_ctl_op_t;

typedef struct {
    uint16_t type;
    uint16_t op;
    uint32_t reserved;
} ecu_msg_hdr_t;

typedef struct {
    ecu_msg_hdr_t hdr;
    ecu_signal_set_t set;
} ecu_msg_set_signal_t;

#ifdef __QNXNTO__
_Static_assert(ECU_MSG_BASE > _IO_MAX,
               "ECU messages must not overlap _IO_* messages");
#endif

/* ------------------------------------------------------------------------ */
/* devctl() commands on /dev/ecu/<app>                                       */
/* ------------------------------------------------------------------------ */

typedef struct {
    uint8_t slot;
    uint8_t reserved[3];
    uint32_t timeout_ms; /* max time to wait for the new worker */
} ecu_switch_req_t;

typedef struct {
    char app[ECU_APP_ID_MAX];
    uint8_t active_slot;
    uint8_t connected;
    uint16_t reserved;
    uint32_t switch_count;
    uint64_t forwards;
    uint64_t forward_errors;
    uint64_t last_switch_ns; /* duration of the last slot switch */
} ecu_proxy_status_t;

#ifdef _DCMD_MISC
#define ECU_DCMD_MISC _DCMD_MISC
#define ECU_DIOF(class, cmd, data) __DIOF((class), (cmd), data)
#define ECU_DIOT(class, cmd, data) __DIOT((class), (cmd), data)
#else
/* Host builds (unit tests) only: same encoding as QNX <devctl.h>. */
#define ECU_DCMD_MISC 0x0500u
#define ECU_DIOF(class, cmd, data) \
    ((sizeof(data) << 16u) + ((class) << 8u) + (cmd) + 0x40000000u)
#define ECU_DIOT(class, cmd, data) \
    ((sizeof(data) << 16u) + ((class) << 8u) + (cmd) + 0x80000000u)
#endif

#define DCMD_ECU_GET_DATA ECU_DIOF(ECU_DCMD_MISC, 0x41u, ecu_data_t)
#define DCMD_ECU_SET_SIGNAL ECU_DIOT(ECU_DCMD_MISC, 0x42u, ecu_signal_set_t)
#define DCMD_ECU_GET_META ECU_DIOF(ECU_DCMD_MISC, 0x43u, ecu_meta_t)
#define DCMD_ECU_SELFTEST ECU_DIOF(ECU_DCMD_MISC, 0x44u, ecu_selftest_t)
#define DCMD_ECU_PROXY_SWITCH ECU_DIOT(ECU_DCMD_MISC, 0x48u, ecu_switch_req_t)
#define DCMD_ECU_PROXY_STATUS ECU_DIOF(ECU_DCMD_MISC, 0x49u, ecu_proxy_status_t)

/* ------------------------------------------------------------------------ */
/* Shared memory handover state (see DESIGN.md §3.5)                         */
/* ------------------------------------------------------------------------ */

#define ECU_STATE_MAGIC 0x53554345u /* "ECUS" */
#define ECU_STATE_PAYLOAD_MAX 2048

typedef struct {
    uint32_t magic;
    uint16_t layout_version;
    uint16_t slot;
    uint64_t seq;   /* seqlock counter: odd while a write is in progress */
    uint32_t crc32; /* CRC-32 (IEEE) over payload[0..payload_len)        */
    uint32_t payload_len;
} ecu_state_hdr_t;

/* One object per app and slot (ECU_SHM_FMT), written only by that slot's
 * worker. */
typedef struct {
    ecu_state_hdr_t hdr;
    uint8_t payload[ECU_STATE_PAYLOAD_MAX];
} ecu_state_region_t;

#ifdef __cplusplus
}
#endif

#endif /* ECU_COMMON_H */
