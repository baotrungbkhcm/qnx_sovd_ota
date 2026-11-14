/*
 * Host simulation of the QNX runtime around the vehicle functions: per app two
 * worker slots (A/B), a service proxy pointing at one of them, the
 * shared-memory state snapshot and the worker messages (ping, control). Used by
 * sovd-gateway-sim and by the ota-core engine tests.
 *
 * "Executables" are plain files. A file may contain markers that select the
 * behaviour of the simulated worker (a missing file means a regular worker):
 *   ECU_SIM_VERSION=1.1.0
 *   ECU_SIM_INJECT=segv|hang|latency|leak|malicious
 *   ECU_SIM_INJECT_AFTER_MS=1000
 */
#ifndef FLEET_SIM_H
#define FLEET_SIM_H

#include "ecu_common.h"
#include "ota_engine.h"
#include "sovd_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct fleet fleet_t;
typedef uint64_t (*fleet_clock_t)(void *ctx);

/* Loads <config_dir>/<app>.conf for vcu, adas, bms, hvac. No worker runs
 * initially. */
fleet_t *fleet_create(const char *config_dir, fleet_clock_t clock,
                      void *clock_ctx);
void fleet_destroy(fleet_t *f);

/* Through the proxy of an app (same semantics as /dev/ecu/<app>). */
int fleet_list(fleet_t *f, char (*ids)[ECU_APP_ID_MAX], int max);
int fleet_meta(fleet_t *f, const char *app, ecu_meta_t *m);
int fleet_data(fleet_t *f, const char *app, ecu_data_t *d);
int fleet_set(fleet_t *f, const char *app, const ecu_signal_set_t *s);
int fleet_selftest(fleet_t *f, const char *app, ecu_selftest_t *st);
int fleet_proxy_status(fleet_t *f, const char *app, ecu_proxy_status_t *ps);
int fleet_proxy_switch(fleet_t *f, const char *app, uint8_t slot);
int fleet_logs(fleet_t *f, const char *app, sovd_log_cb cb, void *user);

/* Process level (what ota-core does on QNX). */
int fleet_spawn(fleet_t *f, const char *app, uint8_t slot, int trial,
                const char *exe, int *pid);
int fleet_kill(fleet_t *f, int pid, int force);
int fleet_poll_exit(fleet_t *f, int pid, int *signo, int *code);
int fleet_ping(fleet_t *f, const char *app, uint8_t slot, ecu_meta_t *m);
int fleet_control(fleet_t *f, const char *app, uint8_t slot, uint16_t op);

/* Supervision data (procfs / slog2 on QNX). */
int fleet_proc_mem(fleet_t *f, int pid, uint64_t *bytes);
int fleet_log_scan(fleet_t *f, const char *app, uint8_t slot, uint64_t since_ns,
                   ota_log_scan_t *out);

/* Test hook: make a running worker stop answering (as if it deadlocked). */
int fleet_debug_hang(fleet_t *f, const char *app, uint8_t slot);
/* Platform jitter: pct % of all control cycles overrun their deadline (e.g.
 * emulation without KVM). */
void fleet_set_jitter(fleet_t *f, unsigned pct);

#ifdef __cplusplus
}
#endif

#endif /* FLEET_SIM_H */
