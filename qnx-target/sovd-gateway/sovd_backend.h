/*
 * Backend used by the SOVD gateway to reach the vehicle functions.
 *  - backend_qnx.c: /dev/ecu/<app> proxies (devctl) + slog2 (QNX target)
 *  - backend_sim.c: in-process simulation of the same apps (host development)
 * All functions return 0 or a negative errno:
 *   -ENOENT unknown app/signal, -EAGAIN app not responding, -EACCES read-only,
 *   -ERANGE value out of range, -EBUSY rejected in the current vehicle state.
 * OTA operations additionally return -EINPROGRESS (another update running) and
 * -ENOEXEC (execute without prepare), see ota_common.h.
 */
#ifndef SOVD_BACKEND_H
#define SOVD_BACKEND_H

#include "ecu_common.h"
#include "ota_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SOVD_MAX_APPS 16

typedef enum {
    SOVD_LOG_FATAL = 0,
    SOVD_LOG_ERROR,
    SOVD_LOG_WARN,
    SOVD_LOG_INFO,
    SOVD_LOG_DEBUG
} sovd_log_severity_t;

typedef struct {
    uint64_t realtime_ns;
    int severity;     /* sovd_log_severity_t */
    char context[48]; /* log source, e.g. slog2 buffer set */
    char msg[256];
} sovd_log_entry_t;

/* Return non-zero to stop the iteration. Entries are delivered oldest first. */
typedef int (*sovd_log_cb)(const sovd_log_entry_t *e, void *user);

typedef struct {
    char os_name[32];
    char os_release[32];
    char machine[32];
    char hostname[64];
    uint32_t num_cpus;
    uint64_t uptime_ms;
} sovd_host_info_t;

typedef struct {
    /* Fills ids sorted by name; returns the count. */
    int (*list_apps)(void *ctx, char (*ids)[ECU_APP_ID_MAX], int max);
    int (*get_meta)(void *ctx, const char *app, ecu_meta_t *out);
    int (*get_data)(void *ctx, const char *app, ecu_data_t *out);
    int (*set_signal)(void *ctx, const char *app, const ecu_signal_set_t *set);
    int (*selftest)(void *ctx, const char *app, ecu_selftest_t *out);
    int (*proxy_status)(void *ctx, const char *app, ecu_proxy_status_t *out);
    int (*read_logs)(void *ctx, const char *app, sovd_log_cb cb, void *user);
    int (*host_info)(void *ctx, sovd_host_info_t *out);
    /* Log of ota-core (update and self-healing decisions). May be NULL. */
    int (*read_system_logs)(void *ctx, sovd_log_cb cb, void *user);

    /* Software update (ota-core). */
    int (*ota_list)(void *ctx, char (*ids)[OTA_PKG_ID_MAX], int max);
    int (*ota_get)(void *ctx, const char *id, ota_pkg_info_t *out);
    /* client: identity for the audit trail ("peer=<addr> auth=token|none"). */
    int (*ota_action)(void *ctx, const char *id, int op, const char *client);
    int (*ota_app_status)(void *ctx, const char *app, ota_app_status_t *out);
    /* Newest first; returns the number of records or a negative errno. May be
     * NULL. */
    int (*ota_audit)(void *ctx, ota_audit_rec_t *out, int max);

    /* Called from the gateway loop about every 100 ms; may be NULL. */
    void (*tick)(void *ctx);
    void *ctx;
    const char *name;
} sovd_backend_t;

typedef struct {
    const char *ota_root; /* sim backend: packages/ and ota/ state live here */
    const char *ota_pubkey; /* sim backend: hex Ed25519 public key file */
} sovd_backend_opts_t;

/* Implemented by exactly one backend per executable. */
int sovd_backend_init(sovd_backend_t *b, const sovd_backend_opts_t *opts);

#ifdef __cplusplus
}
#endif

#endif /* SOVD_BACKEND_H */
