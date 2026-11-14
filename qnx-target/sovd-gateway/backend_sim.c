/*
 * Host simulation backend: the fleet simulator stands in for workers, proxies
 * and shared memory, and the real ota-core engine runs in-process on top of it.
 * This lets the gateway, the SOVD API (including /updates) and the dashboard be
 * developed and tested without a QNX target.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include "fleet_sim.h"
#include "ota_engine.h"
#include "sovd_backend.h"

#ifndef SOVD_SIM_CONFIG_DIR
#define SOVD_SIM_CONFIG_DIR "qnx-target/config"
#endif

#define SYS_LOG_MAX 200

typedef struct {
    fleet_t *fleet;
    ota_engine_t engine;
    uint64_t start_ns;
    sovd_log_entry_t sys_log[SYS_LOG_MAX]; /* ota-core log ring */
    int nsys_log;
} sim_t;

static sim_t g_sim;

#define FLEET(ctx) (((sim_t *)(ctx))->fleet)
#define ENGINE(ctx) (&((sim_t *)(ctx))->engine)

static uint64_t mono_ns(void *ctx) {
    struct timespec ts;

    (void)ctx;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* --- gateway backend ---------------------------------------------------- */

static int list_apps(void *ctx, char (*ids)[ECU_APP_ID_MAX], int max) {
    return fleet_list(FLEET(ctx), ids, max);
}
static int get_meta(void *ctx, const char *app, ecu_meta_t *m) {
    return fleet_meta(FLEET(ctx), app, m);
}
static int get_data(void *ctx, const char *app, ecu_data_t *d) {
    return fleet_data(FLEET(ctx), app, d);
}
static int set_signal(void *ctx, const char *app, const ecu_signal_set_t *s) {
    return fleet_set(FLEET(ctx), app, s);
}
static int selftest(void *ctx, const char *app, ecu_selftest_t *st) {
    return fleet_selftest(FLEET(ctx), app, st);
}
static int proxy_status(void *ctx, const char *app, ecu_proxy_status_t *ps) {
    return fleet_proxy_status(FLEET(ctx), app, ps);
}
static int read_logs(void *ctx, const char *app, sovd_log_cb cb, void *user) {
    return fleet_logs(FLEET(ctx), app, cb, user);
}

static int host_info(void *ctx, sovd_host_info_t *h) {
    struct utsname u;
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);

    (void)memset(h, 0, sizeof(*h));
    if (uname(&u) == 0) {
        (void)snprintf(h->os_name, sizeof(h->os_name), "%.18s (simulation)",
                       u.sysname);
        (void)snprintf(h->os_release, sizeof(h->os_release), "%.31s",
                       u.release);
        (void)snprintf(h->machine, sizeof(h->machine), "%.31s", u.machine);
        (void)snprintf(h->hostname, sizeof(h->hostname), "%.63s", u.nodename);
    }
    h->num_cpus = (cpus > 0) ? (uint32_t)cpus : 1u;
    h->uptime_ms = (mono_ns(NULL) - ((sim_t *)ctx)->start_ns) / 1000000u;
    return 0;
}

static int ota_list(void *ctx, char (*ids)[OTA_PKG_ID_MAX], int max) {
    return ota_engine_list(ENGINE(ctx), ids, max);
}
static int ota_get(void *ctx, const char *id, ota_pkg_info_t *out) {
    return ota_engine_get(ENGINE(ctx), id, out);
}
static int ota_action(void *ctx, const char *id, int op, const char *client) {
    return ota_engine_action_by(ENGINE(ctx), id, op, client);
}
static int ota_audit(void *ctx, ota_audit_rec_t *out, int max) {
    return ota_engine_audit_get(ENGINE(ctx), out, max);
}
static int ota_app_status(void *ctx, const char *app, ota_app_status_t *out) {
    return ota_engine_app_status(ENGINE(ctx), app, out);
}
static void tick(void *ctx) { ota_engine_tick(ENGINE(ctx)); }

/* --- engine platform ------------------------------------------------------ */

static int p_spawn(void *ctx, const ecu_config_t *app, uint8_t slot, int trial,
                   const char *exe, const char *conf, int *pid) {
    (void)conf;
    return fleet_spawn(FLEET(ctx), app->app, slot, trial, exe, pid);
}
static int p_kill(void *ctx, int pid, int force) {
    return fleet_kill(FLEET(ctx), pid, force);
}
static int p_poll(void *ctx, int pid, int *sig, int *code) {
    return fleet_poll_exit(FLEET(ctx), pid, sig, code);
}
static int p_ping(void *ctx, const char *app, uint8_t slot, ecu_meta_t *m) {
    return fleet_ping(FLEET(ctx), app, slot, m);
}
static int p_control(void *ctx, const char *app, uint8_t slot, uint16_t op) {
    return fleet_control(FLEET(ctx), app, slot, op);
}
static int p_switch(void *ctx, const char *app, uint8_t slot) {
    return fleet_proxy_switch(FLEET(ctx), app, slot);
}
static int p_mem(void *ctx, int pid, uint64_t *bytes) {
    return fleet_proc_mem(FLEET(ctx), pid, bytes);
}
static int p_logscan(void *ctx, const char *app, uint8_t slot, int pid,
                     uint64_t since, ota_log_scan_t *out) {
    (void)pid;
    return fleet_log_scan(FLEET(ctx), app, slot, since, out);
}

static void p_log(void *ctx, int level, const char *msg) {
    static const char *const lv[] = {"error", "warn", "info"};
    static const int sev[] = {SOVD_LOG_ERROR, SOVD_LOG_WARN, SOVD_LOG_INFO};
    sim_t *s = ctx;
    sovd_log_entry_t *e = &s->sys_log[s->nsys_log % SYS_LOG_MAX];
    struct timespec ts;

    if (level < 0 || level > 2) {
        level = 2;
    }
    (void)clock_gettime(CLOCK_REALTIME, &ts);
    (void)memset(e, 0, sizeof(*e));
    e->realtime_ns = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
    e->severity = sev[level];
    (void)snprintf(e->context, sizeof(e->context), "ota-core");
    (void)snprintf(e->msg, sizeof(e->msg), "%s", msg);
    s->nsys_log++;
    (void)fprintf(stderr, "ota-core[%s]: %s\n", lv[level], msg);
}

static int read_system_logs(void *ctx, sovd_log_cb cb, void *user) {
    const sim_t *s = ctx;
    int n = s->nsys_log < SYS_LOG_MAX ? s->nsys_log : SYS_LOG_MAX;

    for (int i = s->nsys_log - n; i < s->nsys_log; i++) {
        if (cb(&s->sys_log[i % SYS_LOG_MAX], user) != 0) {
            break;
        }
    }
    return 0;
}

static int load_pubkey(const char *path, uint8_t key[32]) {
    char hex[200];
    FILE *f = fopen(path, "r");
    size_t n;

    if (f == NULL) {
        return -errno;
    }
    n = fread(hex, 1u, sizeof(hex) - 1u, f);
    (void)fclose(f);
    hex[n] = '\0';
    return ota_hex_decode(hex, n, key, 32);
}

int sovd_backend_init(sovd_backend_t *b, const sovd_backend_opts_t *opts) {
    /* cppcheck-suppress misra-c2012-21.8 ; Deviation D8: host simulator
     * configuration override */
    const char *dir = getenv("SOVD_SIM_CONFIG_DIR");
    const char *root = (opts != NULL && opts->ota_root != NULL)
                           ? opts->ota_root
                           : "/tmp/sovd-sim";
    ota_engine_cfg_t cfg;
    ota_platform_t p = {
        .ctx = &g_sim,
        .now_ns = mono_ns,
        .spawn = p_spawn,
        .kill = p_kill,
        .poll_exit = p_poll,
        .ping = p_ping,
        .control = p_control,
        .proxy_switch = p_switch,
        .read_data = get_data,
        .selftest = selftest,
        .log = p_log,
        .proc_mem = p_mem,
        .log_scan = p_logscan,
    };
    int rc;

    if (dir == NULL) {
        dir = SOVD_SIM_CONFIG_DIR;
    }
    (void)memset(&g_sim, 0, sizeof(g_sim));
    g_sim.start_ns = mono_ns(NULL);
    g_sim.fleet = fleet_create(dir, mono_ns, NULL);
    if (g_sim.fleet == NULL) {
        return -EINVAL;
    }

    ota_engine_cfg_defaults(&cfg);
    (void)snprintf(cfg.packages_dir, sizeof(cfg.packages_dir), "%s/packages",
                   root);
    (void)snprintf(cfg.state_dir, sizeof(cfg.state_dir), "%s/ota", root);
    (void)snprintf(cfg.config_dir, sizeof(cfg.config_dir), "%s", dir);
    (void)snprintf(cfg.factory_exe, sizeof(cfg.factory_exe),
                   "%s/bin/ecu-worker", root);
    if (opts != NULL && opts->ota_pubkey != NULL) {
        rc = load_pubkey(opts->ota_pubkey, cfg.pubkey);
        if (rc != 0) {
            (void)fprintf(stderr,
                          "sim backend: cannot load public key %s: %s\n",
                          opts->ota_pubkey, strerror(-rc));
            return rc;
        }
    } else {
        (void)fprintf(stderr,
                      "sim backend: no --ota-pubkey given, every package will "
                      "fail signature verification\n");
    }
    rc = ota_engine_init(&g_sim.engine, &cfg, &p);
    if (rc != 0) {
        (void)fprintf(stderr, "sim backend: ota engine init failed: %s\n",
                      strerror(-rc));
        return rc;
    }

    (void)memset(b, 0, sizeof(*b));
    b->list_apps = list_apps;
    b->get_meta = get_meta;
    b->get_data = get_data;
    b->set_signal = set_signal;
    b->selftest = selftest;
    b->proxy_status = proxy_status;
    b->read_logs = read_logs;
    b->host_info = host_info;
    b->read_system_logs = read_system_logs;
    b->ota_list = ota_list;
    b->ota_get = ota_get;
    b->ota_action = ota_action;
    b->ota_audit = ota_audit;
    b->ota_app_status = ota_app_status;
    b->tick = tick;
    b->ctx = &g_sim;
    b->name = "simulation";
    return 0;
}
