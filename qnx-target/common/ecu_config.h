/* Portable configuration for ecu-worker and service-proxy ("key=value" file +
 * --key=value args). */
#ifndef ECU_CONFIG_H
#define ECU_CONFIG_H

#include "ecu_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ECU_SCHED_OTHER = 0,
    ECU_SCHED_FIFO = 1,
    ECU_SCHED_RR = 2
} ecu_sched_policy_t;

typedef struct {
    char app[ECU_APP_ID_MAX];
    uint8_t slot;
    uint8_t role;
    uint8_t criticality;
    uint8_t restore; /* 1: restore state from snapshot buffer at start */
    char depends_on[ECU_DEPS_MAX][ECU_APP_ID_MAX];
    uint32_t ndeps;
    uint32_t period_ms;       /* simulation period                 */
    int priority;             /* 0 = keep inherited priority       */
    int policy;               /* ecu_sched_policy_t                */
    int cpu;                  /* -1 = no runmask                   */
    uint32_t persist_ms;      /* interval for writing handover state */
    uint32_t timeout_ms;      /* proxy: max time for one forward   */
    int ota_uid;              /* uid allowed to switch / control   */
    uint32_t inject_after_ms; /* fault injection delay (test builds) */
    double latency_budget_us; /* adas: loop latency budget         */
    uint32_t ota_min_soc_pct; /* ota-core: battery SoC needed to update this app
                                 (0 = none) */
    int uid; /* worker runs as this uid after start-up (0 = keep)           */
    uint8_t
        drop_privileges; /* worker drops all procmgr abilities after start-up */
    uint32_t heartbeat_ms; /* HAM heartbeat interval, 0 = no HAM supervision */
    int state_fd; /* handover state of this slot, writable (-1: open by name) */
    int restore_fd; /* snapshot restored at start, read-only (-1: open by name)
                     */
} ecu_config_t;

void ecu_config_defaults(ecu_config_t *cfg);

/* Apply one "key=value" pair. Returns 0, -ENOENT (unknown key) or -EINVAL. */
int ecu_config_set(ecu_config_t *cfg, const char *key, const char *value);

/*
 * Load a config file. Lines: "key = value", '#' comments.
 * On error returns a negative errno and stores the failing line number in *line
 * (if not NULL).
 */
int ecu_config_load_file(ecu_config_t *cfg, const char *path, int *line);

/*
 * Apply command line options "--key=value". "--config=<file>" is loaded first,
 * so explicit options override file values regardless of their order.
 * On error returns a negative errno and stores the failing argument index in
 * *bad_arg.
 */
int ecu_config_apply_args(ecu_config_t *cfg, int argc, char **argv,
                          int *bad_arg);

/* Final consistency checks (app id present and valid, ranges). */
int ecu_config_validate(const ecu_config_t *cfg, const char **why);

#define ECU_TRUSTED_ARGS 9
#define ECU_ARG_MAX 40

/*
 * "--key=value" options that pin a worker's identity, privileges, scheduling
 * and supervision to the trusted configuration (ota-core's etc/ecu/<app>.conf).
 * Passed on the command line they override an app.conf shipped in an update
 * package. Returns the number of options written to args.
 */
int ecu_config_trusted_args(const ecu_config_t *cfg,
                            char args[ECU_TRUSTED_ARGS][ECU_ARG_MAX]);

#ifdef __cplusplus
}
#endif

#endif /* ECU_CONFIG_H */
