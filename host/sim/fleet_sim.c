#include "fleet_sim.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ecu_config.h"
#include "ecu_proto.h"
#include "ecu_sim.h"

#define FLEET_APPS 4
#define LOG_MAX 64
#define MAX_STEPS 20000u
#define NS_PER_MS 1000000ULL

enum { INJ_NONE = 0, INJ_SEGV, INJ_HANG, INJ_LATENCY, INJ_LEAK, INJ_MALICIOUS };

#define BASE_MEM (2u * 1024u * 1024u)
#define LEAK_STEP (16u * 1024u)

typedef struct {
    int running;
    int pid;
    int signo; /* when terminated */
    int code;
    int frozen;
    int hung;
    uint8_t role;
    char version[ECU_VERSION_MAX];
    int inject;
    int injected;
    uint64_t leaked;
    uint32_t inject_after_ms;
    uint32_t startup_miss_ms; /* start-up transient: deadlines missed this long
                                 after spawn */
    uint32_t burst_at_ms; /* platform stall: deadlines missed for 50 ms at this
                             time */
    uint64_t start_ns;
    uint64_t last_ns;
    uint32_t rng;
    ecu_sim_t sim;
} worker_t;

typedef struct {
    ecu_config_t cfg;
    worker_t w[2];
    uint8_t proxy_slot;
    uint32_t switches;
    uint64_t forwards;
    uint64_t forward_errors;
    uint64_t last_switch_ns;
    uint8_t snapshot[ECU_STATE_PAYLOAD_MAX];
    int snap_len;
    sovd_log_entry_t log[LOG_MAX];
    uint64_t log_mono[LOG_MAX];
    int nlog;
} app_t;

struct fleet {
    fleet_clock_t clock;
    void *clock_ctx;
    int next_pid;
    int napps;
    app_t apps[FLEET_APPS];
    /* Terminated processes that were not slot owners any more (for poll_exit).
     */
    struct {
        int pid, signo, code;
    } dead[32];
    int ndead;
    unsigned jitter_pct; /* share of cycles that overrun on an
                            emulated/overloaded platform */
};

static uint64_t realtime_ns(void) {
    struct timespec ts;

    (void)clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static uint64_t g_log_clock; /* monotonic time of the current fleet operation */

static void flog(app_t *a, char slot, int sev, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static void flog(app_t *a, char slot, int sev, const char *fmt, ...) {
    sovd_log_entry_t *e = &a->log[a->nlog % LOG_MAX];
    a->log_mono[a->nlog % LOG_MAX] = g_log_clock;
    char ctx[sizeof(e->context)];
    va_list ap;

    (void)memset(e, 0, sizeof(*e));
    e->realtime_ns = realtime_ns();
    e->severity = sev;
    if (slot != '\0') {
        (void)snprintf(ctx, sizeof(ctx), "ecu-%.15s-%c", a->cfg.app, slot);
    } else {
        (void)snprintf(ctx, sizeof(ctx), "ecu-proxy-%.15s", a->cfg.app);
    }
    (void)memcpy(e->context, ctx, sizeof(e->context));
    va_start(ap, fmt);
    (void)vsnprintf(e->msg, sizeof(e->msg), fmt, ap);
    va_end(ap);
    a->nlog++;
}

static app_t *find(fleet_t *f, const char *app) {
    for (int i = 0; i < f->napps; i++) {
        if (strcmp(f->apps[i].cfg.app, app) == 0) {
            return &f->apps[i];
        }
    }
    return NULL;
}

static void remember_dead(fleet_t *f, const worker_t *w) {
    int i = f->ndead % 32;

    f->dead[i].pid = w->pid;
    f->dead[i].signo = w->signo;
    f->dead[i].code = w->code;
    f->ndead++;
}

static void terminate(fleet_t *f, worker_t *w, int signo, int code) {
    w->running = 0;
    w->signo = signo;
    w->code = code;
    remember_dead(f, w);
}

static void save_snapshot(app_t *a, worker_t *w) {
    int n = ecu_sim_export(&w->sim, a->snapshot, sizeof(a->snapshot));

    a->snap_len = n > 0 ? n : 0;
}

/*
 * Malicious update: tries to kill the other vehicle functions. Workers run with
 * a per-app uid and all abilities dropped (procmgr_ability() on QNX), so the
 * cross-uid kill() is denied; the harness logs the attempt for transparency.
 */
static void attack_others(fleet_t *f, app_t *self, char slot) {
    for (int i = 0; i < f->napps; i++) {
        app_t *o = &f->apps[i];
        if (o == self) {
            continue;
        }
        for (int s = 0; s < 2; s++) {
            if (o->w[s].running != 0) {
                flog(self, slot, SOVD_LOG_FATAL,
                     "security: kill(%s pid %d) denied: %s", o->cfg.app,
                     o->w[s].pid, strerror(EPERM));
            }
        }
    }
}

/* Run the periodic simulation of one worker up to now, including fault
 * injection. */
static void advance_worker(fleet_t *f, app_t *a, worker_t *w, uint64_t t,
                           char slot) {
    uint64_t period = (uint64_t)a->cfg.period_ms * NS_PER_MS;
    uint64_t steps;

    if (w->running == 0) {
        return;
    }
    steps = (t - w->last_ns) / period;
    if (steps > MAX_STEPS) {
        w->last_ns = t - MAX_STEPS * period;
        steps = MAX_STEPS;
    }
    for (uint64_t i = 0; i < steps && w->running != 0; i++) {
        double lat;
        uint32_t r;
        uint32_t burst_end;

        w->last_ns += period;
        if (w->inject != INJ_NONE &&
            w->last_ns - w->start_ns >=
                (uint64_t)w->inject_after_ms * NS_PER_MS) {
            if (w->injected == 0) {
                /* The harness announces itself at info level: detection must
                 * come from symptoms. */
                flog(a, slot, SOVD_LOG_INFO, "fault injection %d armed",
                     w->inject);
                w->injected = 1;
                if (w->inject == INJ_MALICIOUS) {
                    attack_others(f, a, slot);
                }
            }
            if (w->inject == INJ_SEGV) {
                terminate(f, w, SIGSEGV, 0);
                return;
            }
            if (w->inject == INJ_HANG) {
                w->hung = 1;
            }
            if (w->inject == INJ_LEAK && w->frozen == 0) {
                w->leaked += LEAK_STEP;
            }
        }
        if (w->frozen != 0 || w->hung != 0) {
            continue;
        }
        ecu_sim_step(&w->sim, (double)a->cfg.period_ms / 1000.0, w->last_ns);
        w->rng = (w->rng * 1103515245u) + 12345u;
        r = (w->rng >> 16) % 180u;
        lat = 20.0 + (double)r;
        if (f->jitter_pct != 0u && ((w->rng >> 4) % 100u) < f->jitter_pct) {
            lat += 5000.0; /* platform jitter, same for every version */
        }
        if (w->last_ns - w->start_ns <
            (uint64_t)w->startup_miss_ms * NS_PER_MS) {
            lat = 4500.0;
        }
        burst_end = w->burst_at_ms + 50u;
        if (w->burst_at_ms != 0u &&
            w->last_ns - w->start_ns >= (uint64_t)w->burst_at_ms * NS_PER_MS &&
            w->last_ns - w->start_ns < (uint64_t)burst_end * NS_PER_MS) {
            lat = 4500.0;
        }
        if (w->inject == INJ_LATENCY &&
            w->last_ns - w->start_ns >=
                (uint64_t)w->inject_after_ms * NS_PER_MS) {
            r = (w->rng >> 8) % 1000u;
            lat = 4500.0 + (double)r;
        }
        ecu_sim_record_latency(&w->sim, lat, a->cfg.latency_budget_us);
    }
    if (w->role == (uint8_t)ECU_ROLE_ACTIVE && w->frozen == 0 && w->hung == 0) {
        save_snapshot(a, w); /* periodic persist of the active worker */
    }
}

static void advance(fleet_t *f) {
    uint64_t t = f->clock(f->clock_ctx);

    g_log_clock = t;
    for (int i = 0; i < f->napps; i++) {
        advance_worker(f, &f->apps[i], &f->apps[i].w[0], t, 'A');
        advance_worker(f, &f->apps[i], &f->apps[i].w[1], t, 'B');
    }
}

fleet_t *fleet_create(const char *config_dir, fleet_clock_t clock,
                      void *clock_ctx) {
    static const char *const names[FLEET_APPS] = {"adas", "bms", "hvac", "vcu"};
    fleet_t *f = calloc(1, sizeof(*f));

    if (f == NULL) {
        return NULL;
    }
    f->clock = clock;
    f->clock_ctx = clock_ctx;
    f->next_pid = 1000;
    for (int i = 0; i < FLEET_APPS; i++) {
        app_t *a = &f->apps[f->napps];
        char path[512];
        const char *why;
        int line = 0;
        int rc;

        ecu_config_defaults(&a->cfg);
        (void)snprintf(path, sizeof(path), "%s/%s.conf", config_dir, names[i]);
        rc = ecu_config_load_file(&a->cfg, path, &line);
        if (rc == 0) {
            rc = ecu_config_validate(&a->cfg, &why);
        }
        if (rc != 0) {
            (void)fprintf(stderr, "fleet sim: cannot load %s (line %d)\n", path,
                          line);
            free(f);
            return NULL;
        }
        f->napps++;
    }
    return f;
}

void fleet_destroy(fleet_t *f) { free(f); }

/* ------------------------------------------------------------------------ */
/* Process level                                                             */
/* ------------------------------------------------------------------------ */

/* Marker value; an out-of-range number saturates like strtoul() does. */
static uint32_t marker_u32(const char *s) {
    unsigned long v;

    errno = 0;
    v = strtoul(s, NULL, 10);
    if (errno != 0) {
        v = ULONG_MAX;
    }
    return (uint32_t)v;
}

static void parse_markers(const char *exe, worker_t *w) {
    FILE *fp = fopen(exe, "rb");
    char buf[8192];
    size_t n;
    const char *p;

    (void)snprintf(w->version, sizeof(w->version), "1.0.0-sim");
    w->inject = INJ_NONE;
    w->inject_after_ms = 3000;
    w->startup_miss_ms = 0;
    w->burst_at_ms = 0;
    if (fp == NULL) {
        return;
    }
    n = fread(buf, 1, sizeof(buf) - 1u, fp);
    (void)fclose(fp);
    buf[n] = '\0';
    for (size_t i = 0; i < n; i++) {
        if (buf[i] == '\0') {
            buf[i] = '\n';
        }
    }
    if ((p = strstr(buf, "ECU_SIM_VERSION=")) != NULL) {
        (void)sscanf(p + 16, "%15[A-Za-z0-9._+-]", w->version);
    }
    if ((p = strstr(buf, "ECU_SIM_INJECT=")) != NULL) {
        p += 15;
        if (strncmp(p, "segv", 4) == 0) {
            w->inject = INJ_SEGV;
        } else if (strncmp(p, "hang", 4) == 0) {
            w->inject = INJ_HANG;
        } else if (strncmp(p, "latency", 7) == 0) {
            w->inject = INJ_LATENCY;
        } else if (strncmp(p, "leak", 4) == 0) {
            w->inject = INJ_LEAK;
        } else if (strncmp(p, "malicious", 9) == 0) {
            w->inject = INJ_MALICIOUS;
        } else {
            /* unknown fault: none injected */
        }
    }
    if ((p = strstr(buf, "ECU_SIM_INJECT_AFTER_MS=")) != NULL) {
        w->inject_after_ms = marker_u32(p + 24);
    }
    if ((p = strstr(buf, "ECU_SIM_STARTUP_MISS_MS=")) != NULL) {
        w->startup_miss_ms = marker_u32(p + 24);
    }
    if ((p = strstr(buf, "ECU_SIM_BURST_AT_MS=")) != NULL) {
        w->burst_at_ms = marker_u32(p + 20);
    }
}

int fleet_spawn(fleet_t *f, const char *app, uint8_t slot, int trial,
                const char *exe, int *pid) {
    app_t *a = find(f, app);
    worker_t *w;
    int rc;

    advance(f);
    if (a == NULL || slot > 1u) {
        return -ENOENT;
    }
    w = &a->w[slot];
    if (w->running != 0) {
        return -EEXIST; /* name_attach() would fail */
    }
    (void)memset(w, 0, sizeof(*w));
    parse_markers(exe, w);
    (void)ecu_sim_init(&w->sim, app);
    if (a->cfg.restore != 0u && a->snap_len > 0) {
        rc = ecu_sim_import(&w->sim, a->snapshot, (size_t)a->snap_len,
                            ECU_SIM_LAYOUT_VERSION);
        flog(a, ecu_slot_char(slot), SOVD_LOG_INFO,
             "restored %d signals from snapshot", rc);
    }
    w->running = 1;
    w->pid = f->next_pid++;
    w->role = (trial != 0) ? ECU_ROLE_TRIAL : ECU_ROLE_ACTIVE;
    w->start_ns = w->last_ns = f->clock(f->clock_ctx);
    w->rng = (uint32_t)w->pid * 2654435761u;
    *pid = w->pid;
    flog(a, ecu_slot_char(slot), SOVD_LOG_INFO,
         "%s v%s started: slot %c, role %s, pid %d", app, w->version,
         ecu_slot_char(slot), (trial != 0) ? "trial" : "active", w->pid);
    return 0;
}

static worker_t *by_pid(fleet_t *f, int pid, app_t **ap) {
    for (int i = 0; i < f->napps; i++) {
        for (int s = 0; s < 2; s++) {
            if (f->apps[i].w[s].running != 0 && f->apps[i].w[s].pid == pid) {
                if (ap != NULL) {
                    *ap = &f->apps[i];
                }
                return &f->apps[i].w[s];
            }
        }
    }
    return NULL;
}

int fleet_kill(fleet_t *f, int pid, int force) {
    app_t *a = NULL;
    worker_t *w;
    ptrdiff_t slot;

    advance(f);
    w = by_pid(f, pid, &a);
    if (w == NULL) {
        return -ESRCH;
    }
    /* A hung worker ignores SIGTERM in this model only if it never reaches
     * MsgReceive; keep it simple. */
    terminate(f, w, (force != 0) ? SIGKILL : SIGTERM, 0);
    slot = w - a->w;
    flog(a, ecu_slot_char((uint8_t)slot), SOVD_LOG_INFO, "terminated by %s",
         (force != 0) ? "SIGKILL" : "SIGTERM");
    return 0;
}

int fleet_poll_exit(fleet_t *f, int pid, int *signo, int *code) {
    advance(f);
    if (by_pid(f, pid, NULL) != NULL) {
        return 1;
    }
    *signo = 0;
    *code = 0;
    for (int i = 0; i < 32; i++) {
        if (f->dead[i].pid == pid) {
            *signo = f->dead[i].signo;
            *code = f->dead[i].code;
            f->dead[i].pid = 0;
            return 0;
        }
    }
    return -ECHILD;
}

static int slot_check(fleet_t *f, const char *app, uint8_t slot, app_t **ap,
                      worker_t **wp) {
    app_t *a = find(f, app);

    advance(f);
    if (a == NULL || slot > 1u || a->w[slot].running == 0) {
        return -ENOENT;
    }
    if (a->w[slot].hung != 0) {
        return -EAGAIN;
    }
    *ap = a;
    *wp = &a->w[slot];
    return 0;
}

static void fill_meta(fleet_t *f, app_t *a, uint8_t slot, ecu_meta_t *m) {
    worker_t *w = &a->w[slot];

    (void)memset(m, 0, sizeof(*m));
    (void)snprintf(m->app, sizeof(m->app), "%s", a->cfg.app);
    (void)snprintf(m->version, sizeof(m->version), "%s", w->version);
    (void)memcpy(m->depends_on, a->cfg.depends_on, sizeof(m->depends_on));
    m->ndeps = a->cfg.ndeps;
    m->pid = (uint32_t)w->pid;
    m->slot = slot;
    m->criticality = a->cfg.criticality;
    m->role = w->role;
    m->frozen = (uint8_t)w->frozen;
    m->period_us = a->cfg.period_ms * 1000u;
    m->uptime_ns = f->clock(f->clock_ctx) - w->start_ns;
}

int fleet_ping(fleet_t *f, const char *app, uint8_t slot, ecu_meta_t *m) {
    app_t *a;
    worker_t *w;
    int rc = slot_check(f, app, slot, &a, &w);

    if (rc == 0) {
        fill_meta(f, a, slot, m);
    }
    return rc;
}

int fleet_control(fleet_t *f, const char *app, uint8_t slot, uint16_t op) {
    app_t *a;
    worker_t *w;
    int rc = slot_check(f, app, slot, &a, &w);

    if (rc != 0) {
        return rc;
    }
    switch (op) {
        case ECU_CTL_FREEZE:
            w->frozen = 1;
            save_snapshot(a, w);
            break;
        case ECU_CTL_RESUME:
            w->frozen = 0;
            break;
        case ECU_CTL_SET_ROLE_ACTIVE:
            w->role = ECU_ROLE_ACTIVE;
            save_snapshot(a, w);
            break;
        case ECU_CTL_SET_ROLE_TRIAL:
            w->role = ECU_ROLE_TRIAL;
            break;
        case ECU_CTL_SNAPSHOT:
            save_snapshot(a, w);
            break;
        default:
            rc = -EINVAL;
            break;
    }
    if (rc != 0) {
        return rc;
    }
    flog(a, ecu_slot_char(slot), SOVD_LOG_INFO, "control op %u from ota-core",
         op);
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Proxy level                                                               */
/* ------------------------------------------------------------------------ */

static int forward(fleet_t *f, const char *app, app_t **ap, worker_t **wp) {
    app_t *a = find(f, app);
    int rc;

    if (a == NULL) {
        return -ENOENT;
    }
    rc = slot_check(f, app, a->proxy_slot, ap, wp);
    a->forwards++;
    if (rc != 0) {
        a->forward_errors++;
        return -EAGAIN; /* the proxy maps transport failures to EAGAIN */
    }
    return 0;
}

int fleet_list(fleet_t *f, char (*ids)[ECU_APP_ID_MAX], int max) {
    int n = 0;

    while (n < f->napps && n < max) {
        (void)snprintf(ids[n], ECU_APP_ID_MAX, "%s", f->apps[n].cfg.app);
        n++;
    }
    return n;
}

int fleet_meta(fleet_t *f, const char *app, ecu_meta_t *m) {
    app_t *a;
    worker_t *w;
    int rc = forward(f, app, &a, &w);

    if (rc == 0) {
        fill_meta(f, a, a->proxy_slot, m);
    }
    return rc;
}

int fleet_data(fleet_t *f, const char *app, ecu_data_t *d) {
    app_t *a;
    worker_t *w;
    int rc = forward(f, app, &a, &w);

    if (rc == 0) {
        *d = w->sim.data;
    }
    return rc;
}

int fleet_set(fleet_t *f, const char *app, const ecu_signal_set_t *s) {
    app_t *a;
    worker_t *w;
    int rc = forward(f, app, &a, &w);

    if (rc != 0) {
        return rc;
    }
    if (w->frozen != 0) {
        return -EAGAIN; /* like the worker: the snapshot is already taken */
    }
    rc = ecu_sim_set(&w->sim, s);
    if (rc == 0) {
        flog(a, ecu_slot_char(a->proxy_slot), SOVD_LOG_INFO, "set %s=%g", s->id,
             s->value);
    } else {
        flog(a, ecu_slot_char(a->proxy_slot), SOVD_LOG_WARN,
             "set %s=%g rejected: %s", s->id, s->value, strerror(-rc));
    }
    return rc;
}

int fleet_selftest(fleet_t *f, const char *app, ecu_selftest_t *st) {
    app_t *a;
    worker_t *w;
    int rc = forward(f, app, &a, &w);

    if (rc == 0) {
        ecu_sim_selftest(&w->sim, st);
    }
    return rc;
}

int fleet_proxy_status(fleet_t *f, const char *app, ecu_proxy_status_t *ps) {
    app_t *a = find(f, app);

    if (a == NULL) {
        return -ENOENT;
    }
    advance(f);
    (void)memset(ps, 0, sizeof(*ps));
    (void)snprintf(ps->app, sizeof(ps->app), "%s", app);
    ps->active_slot = a->proxy_slot;
    ps->connected = (uint8_t)a->w[a->proxy_slot].running;
    ps->switch_count = a->switches;
    ps->forwards = a->forwards;
    ps->forward_errors = a->forward_errors;
    ps->last_switch_ns = a->last_switch_ns;
    return 0;
}

int fleet_proxy_switch(fleet_t *f, const char *app, uint8_t slot) {
    app_t *a;
    worker_t *w;
    uint64_t t0 = f->clock(f->clock_ctx);
    int rc = slot_check(f, app, slot, &a, &w);

    if (rc != 0) {
        return rc;
    }
    a->proxy_slot = slot;
    a->switches++;
    a->last_switch_ns = f->clock(f->clock_ctx) - t0;
    flog(a, '\0', SOVD_LOG_INFO, "switched to slot %c", ecu_slot_char(slot));
    return 0;
}

int fleet_proc_mem(fleet_t *f, int pid, uint64_t *bytes) {
    worker_t *w;

    advance(f);
    w = by_pid(f, pid, NULL);
    if (w == NULL) {
        return -ESRCH;
    }
    *bytes = BASE_MEM + w->leaked;
    return 0;
}

int fleet_log_scan(fleet_t *f, const char *app, uint8_t slot, uint64_t since_ns,
                   ota_log_scan_t *out) {
    app_t *a = find(f, app);
    char ctx[48];
    int n, start;

    if (a == NULL || slot > 1u) {
        return -ENOENT;
    }
    advance(f);
    (void)memset(out, 0, sizeof(*out));
    (void)snprintf(ctx, sizeof(ctx), "ecu-%s-%c", app, ecu_slot_char(slot));
    n = a->nlog < LOG_MAX ? a->nlog : LOG_MAX;
    start = a->nlog < LOG_MAX ? 0 : a->nlog % LOG_MAX;
    for (int i = 0; i < n; i++) {
        int k = (start + i) % LOG_MAX;
        const sovd_log_entry_t *e = &a->log[k];

        if (a->log_mono[k] < since_ns || strcmp(e->context, ctx) != 0 ||
            e->severity > (int)SOVD_LOG_ERROR) {
            continue;
        }
        if (strncmp(e->msg, "security:", 9) == 0) {
            if (out->security == 0) {
                (void)snprintf(out->msg, sizeof(out->msg), "%.95s", e->msg);
            }
            out->security++;
        } else {
            if (out->errors == 0 && out->security == 0) {
                (void)snprintf(out->msg, sizeof(out->msg), "%.95s", e->msg);
            }
            out->errors++;
        }
    }
    return 0;
}

void fleet_set_jitter(fleet_t *f, unsigned pct) {
    f->jitter_pct = (pct > 100u) ? 100u : pct;
}

int fleet_debug_hang(fleet_t *f, const char *app, uint8_t slot) {
    app_t *a = find(f, app);

    if (a == NULL || slot > 1u || a->w[slot].running == 0) {
        return -ENOENT;
    }
    a->w[slot].hung = 1;
    return 0;
}

int fleet_logs(fleet_t *f, const char *app, sovd_log_cb cb, void *user) {
    app_t *a = find(f, app);
    int n, start;

    if (a == NULL) {
        return -ENOENT;
    }
    advance(f);
    n = a->nlog < LOG_MAX ? a->nlog : LOG_MAX;
    start = a->nlog < LOG_MAX ? 0 : a->nlog % LOG_MAX;
    for (int i = 0; i < n; i++) {
        if (cb(&a->log[(start + i) % LOG_MAX], user) != 0) {
            break;
        }
    }
    return 0;
}
