/*
 * OTA engine: package handling, per-app OTA state machine and trial supervision
 * (DESIGN.md §4). Portable: all OS interaction goes through ota_platform_t, so
 * the same engine runs in ota-core on QNX, in sovd-gateway-sim and in host
 * tests.
 *
 *   prepare:  verify package -> check policy -> install into inactive slot ->
 * PREPARED execute:  re-verify slot -> check policy -> freeze active worker ->
 * spawn trial
 *             -> wait ready -> switch proxy -> supervise health window
 *             -> commit (active pointer = trial slot) | rollback (proxy back,
 * resume old)
 */
#ifndef OTA_ENGINE_H
#define OTA_ENGINE_H

#include "ecu_config.h"
#include "ota_common.h"
#include "ota_pkg.h"
#include "ota_store.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OTA_MAX_APPS 8
#define OTA_AUDIT_RING 64
#define OTA_AUDIT_FILE_MAX (256 * 1024)
#define OTA_VEHICLE_APP "vcu"
#define OTA_BATTERY_APP "bms"
/* Anti-rollback counter of the factory image: packages below it are rejected
 * even before the first update (OTA-0003). */
#define OTA_FACTORY_SECURITY_VERSION 1u

enum { OTA_LOG_ERROR = 0, OTA_LOG_WARN, OTA_LOG_INFO };

/* Result of scanning a worker's log for errors (slog2 on QNX). */
typedef struct {
    int errors;   /* entries with severity error or worse     */
    int security; /* entries reporting a denied operation     */
    char msg[OTA_MSG_TEXT_MAX];
} ota_log_scan_t;

typedef struct {
    void *ctx;
    uint64_t (*now_ns)(void *ctx); /* monotonic */
    /*
     * Start a worker. trial != 0 starts it with --role=trial. app is the
     * trusted configuration (config_dir): the worker's uid and privileges come
     * from it, never from the package being installed.
     */
    int (*spawn)(void *ctx, const ecu_config_t *app, uint8_t slot, int trial,
                 const char *exe, const char *conf, int *pid);
    int (*kill)(void *ctx, int pid, int force);
    /* 1 = running, 0 = exited (signo != 0 if killed by a signal, else exit
     * code), <0 = error. */
    int (*poll_exit)(void *ctx, int pid, int *signo, int *code);
    /* Direct messages to a worker slot (bypassing the proxy). */
    int (*ping)(void *ctx, const char *app, uint8_t slot, ecu_meta_t *meta);
    int (*control)(void *ctx, const char *app, uint8_t slot, uint16_t op);
    /* Through the service proxy (/dev/ecu/<app>). */
    int (*proxy_switch)(void *ctx, const char *app, uint8_t slot);
    int (*read_data)(void *ctx, const char *app, ecu_data_t *d);
    int (*selftest)(void *ctx, const char *app, ecu_selftest_t *st);
    void (*log)(void *ctx, int level, const char *msg);

    /* Optional (NULL or -ENOSYS: check skipped). */
    /* Private writable memory of a process (procfs on QNX). */
    int (*proc_mem)(void *ctx, int pid, uint64_t *bytes);
    /* Errors logged by the worker process pid in a slot since a monotonic time.
     */
    int (*log_scan)(void *ctx, const char *app, uint8_t slot, int pid,
                    uint64_t since_ns, ota_log_scan_t *out);
    /* Register a worker with an external supervisor (HAM on QNX); events come
     * back via ota_engine_notify(). */
    int (*supervise)(void *ctx, int app_index, const char *app, uint8_t slot);
    /*
     * Trusted configuration of every app, before any message to its workers.
     * The platform may check with it who serves a worker name (on QNX: the
     * kernel's uid of the server).
     */
    int (*trust_app)(void *ctx, const ecu_config_t *app);
    /*
     * Run fn(arg) in the background, below the engine's priority, and return 0.
     * NULL or an error: the engine runs it synchronously. fn touches nothing
     * but arg; the engine collects the result in ota_engine_tick().
     */
    int (*run_async)(void *ctx, void (*fn)(void *arg), void *arg);
} ota_platform_t;

typedef struct {
    char packages_dir[256];     /* incoming <id>.vpkg files              */
    char state_dir[256];        /* <app>/{A,B,active,state.json}         */
    char config_dir[256];       /* <app>.conf: apps known to ota-core     */
    char factory_exe[256];      /* worker used when a slot is not installed */
    uint8_t pubkey[32];         /* Ed25519 package signing key           */
    uint32_t ready_timeout_ms;  /* trial worker must answer within        */
    uint32_t hang_ms;           /* trial unresponsive this long = hang    */
    uint32_t max_new_misses;    /* deadline misses tolerated during trial */
    uint32_t min_miss_episodes; /* checks with new misses before judging (one
                                   burst = platform stall) */
    uint32_t max_mem_growth_kb; /* trial memory growth tolerated          */
    uint32_t rt_warmup_ms;   /* trial start-up not judged for deadline misses */
    uint32_t heal_period_ms; /* liveness check of committed versions   */
    uint32_t max_restarts;   /* self-healing restarts per minute       */
    uint32_t log_scan_period_ms; /* trial log scan (parses slog2); always once
                                    before commit */
} ota_engine_cfg_t;

enum { EXEC_NONE = 0, EXEC_WAIT_READY, EXEC_TRIAL, EXEC_RECOVER };
enum { RECOVER_BOOT = 0, RECOVER_ROLLBACK, RECOVER_HEAL };

typedef struct {
    char app[ECU_APP_ID_MAX];
    char dir[300];
    ecu_config_t cfg;
    ota_record_t rec;

    uint32_t event_seq;
    char event_code[OTA_CODE_MAX];
    char event_name[OTA_EVENT_NAME_MAX];
    char event_detail[OTA_MSG_TEXT_MAX];
    uint64_t last_rollback_us;
    uint64_t last_restart_us;

    int exec;         /* EXEC_* */
    int recover_kind; /* RECOVER_*: why EXEC_RECOVER was entered */
    int pkg;          /* index in ota_engine_t.pkgs */
    int trial_pid;
    int old_pid;
    uint32_t window_s;
    uint32_t trial_secver;
    char trial_version[ECU_VERSION_MAX];
    uint64_t deadline_ns;
    uint64_t trial_start_ns;
    uint64_t trial_end_ns;
    uint64_t last_ok_ns;
    uint64_t detected_ns;
    double miss_base;
    double cycles_base;
    double
        miss_rate_prev; /* deadline misses per cycle of the previous version */
    /* recent deadline-miss rate of the committed version (sampled every heal
     * period) */
    double rt_misses, rt_cycles, rt_rate;
    int rt_have_sample, rt_have_rate;
    int have_miss_base;
    double miss_last;
    uint32_t miss_episodes;
    uint64_t mem_base;
    int have_mem_base;
    int log_scan_warned;
    uint64_t next_log_scan_ns;
    int resume_pending; /* our FREEZE may have taken effect unseen: resume when
                           seen frozen */

    /* self-healing of the committed version */
    int active_pid;
    uint64_t active_fail_since; /* first failed ping, 0 = answering */
    uint64_t restart_window_ns;
    uint32_t restarts_in_window;
    uint32_t restarts;
} ota_app_t;

/*
 * The expensive part of prepare (read the package, signature, SHA-512 of up to
 * 16 MiB) and of execute (re-verify the installed slot): file I/O and hashing
 * only, no engine state, so it can run off the engine's thread
 * (ota_platform_t.run_async). One at a time.
 */
typedef struct {
    int kind; /* OTA_JOB_PREPARE / OTA_JOB_EXECUTE */
    int op;   /* requested OTA_OP_*: AUTOMATED continues with execute */
    char id[OTA_PKG_ID_MAX];
    char path[600]; /* package file (prepare) or app directory (execute) */
    uint8_t slot;   /* execute: slot to verify */
    uint8_t pubkey[32];
    int read_rc; /* results */
    uint8_t *buf;
    size_t len;
    ota_verify_t vr;
    ota_manifest_t m;
    ota_member_t files[OTA_MAX_MEMBERS];
    int nfiles;
    char err[OTA_MSG_TEXT_MAX];
    int done; /* set last by the job (atomic, release) */
} ota_job_t;

enum { OTA_JOB_PREPARE = 1, OTA_JOB_EXECUTE };

/* Identity of a package file: a file replaced under the same name is described
 * anew. */
typedef struct {
    uint64_t ino;
    uint64_t size;
    int64_t mtime;
} ota_pkg_stamp_t;

typedef struct {
    ota_engine_cfg_t cfg;
    ota_platform_t p;
    int napps;
    ota_app_t apps[OTA_MAX_APPS];
    int npkgs;
    ota_pkg_info_t pkgs[OTA_MAX_PKGS];
    ota_pkg_stamp_t
        pkg_stamp[OTA_MAX_PKGS]; /* file identity per pkgs[] entry */
    int reap[OTA_MAX_APPS * 4];  /* workers to reap when they terminate */
    uint64_t next_heal_ns;
    ota_audit_rec_t audit[OTA_AUDIT_RING]; /* ring, audit_next = next slot */
    uint32_t audit_next;
    uint32_t audit_count;
    ota_job_t job;
    int job_active; /* job started, result not yet collected */
} ota_engine_t;

void ota_engine_cfg_defaults(ota_engine_cfg_t *cfg);

/* Loads app configs and records, recovers interrupted updates, starts missing
 * workers. */
int ota_engine_init(ota_engine_t *e, const ota_engine_cfg_t *cfg,
                    const ota_platform_t *p);
/* Advance running updates and collect a finished verification; call every ~100
 * ms. */
void ota_engine_tick(ota_engine_t *e);

int ota_engine_list(ota_engine_t *e, char (*ids)[OTA_PKG_ID_MAX], int max);
int ota_engine_get(ota_engine_t *e, const char *id, ota_pkg_info_t *out);
/*
 * Returns 0 (accepted, see status) or -ENOENT / -EINPROGRESS / -ENOEXEC /
 * -EINVAL. With run_async the request is only validated and started:
 * verification continues in the background (status inProgress) and the outcome
 * follows in ota_engine_tick().
 */
int ota_engine_action(ota_engine_t *e, const char *id, int op);
/* Same, recording the client identity in the audit trail. */
int ota_engine_action_by(ota_engine_t *e, const char *id, int op,
                         const char *client);
/*
 * Audit trail: appended to <state_dir>/audit.log (JSON lines, rotated to
 * audit.log.1 at OTA_AUDIT_FILE_MAX) and kept in memory for
 * ota_engine_audit_get().
 */
void ota_engine_audit(ota_engine_t *e, const char *pkg, const char *app,
                      const char *event, const char *result, const char *client,
                      const char *detail);
/* Newest first; returns the number of records copied. */
int ota_engine_audit_get(const ota_engine_t *e, ota_audit_rec_t *out, int max);
int ota_engine_app_status(ota_engine_t *e, const char *app,
                          ota_app_status_t *out);

/*
 * External supervisor event (HAM pulse) for a worker slot: kind OTA_HAM_DEATH
 * or OTA_HAM_HEARTBEAT. Trial slot -> rollback; committed slot -> self-healing.
 * Events for slots that are neither (e.g. a version just replaced) are ignored.
 */
void ota_engine_notify(ota_engine_t *e, int app_index, uint8_t slot, int kind);

/*
 * Vehicle policy (DESIGN.md §4.4). vcu/bms may be NULL when unavailable.
 * Returns 0 if the update of an app with this config is allowed, else -EPERM
 * with a reason.
 */
int ota_policy_check(const ecu_config_t *cfg, const ecu_data_t *vcu,
                     const ecu_data_t *bms, char *why, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* OTA_ENGINE_H */
