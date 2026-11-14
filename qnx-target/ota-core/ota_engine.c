#include "ota_engine.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ecu_proto.h"
#include "ecu_sort.h"

#define NS_PER_MS 1000000ULL
#define NS_PER_S 1000000000ULL
/* rwxr-xr-x */
#define OTA_DIR_MODE \
    ((unsigned)(S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH))
#define MODE_0755 0x1EDu /* rwxr-xr-x */

static void finish_job(ota_engine_t *e);

/* ------------------------------------------------------------------------ */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------ */

static void elog(ota_engine_t *e, int level, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void elog(ota_engine_t *e, int level, const char *fmt, ...) {
    char msg[256];
    va_list ap;

    if (e->p.log == NULL) {
        return;
    }
    va_start(ap, fmt);
    (void)vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    e->p.log(e->p.ctx, level, msg);
}

static uint64_t now(ota_engine_t *e) { return e->p.now_ns(e->p.ctx); }

static ota_app_t *find_app(ota_engine_t *e, const char *app) {
    for (int i = 0; i < e->napps; i++) {
        if (strcmp(e->apps[i].app, app) == 0) {
            return &e->apps[i];
        }
    }
    return NULL;
}

static int find_pkg(ota_engine_t *e, const char *id) {
    for (int i = 0; i < e->npkgs; i++) {
        if (strcmp(e->pkgs[i].id, id) == 0) {
            return i;
        }
    }
    return -1;
}

static ota_app_t *executing_app(ota_engine_t *e) {
    for (int i = 0; i < e->napps; i++) {
        if (e->apps[i].exec != EXEC_NONE) {
            return &e->apps[i];
        }
    }
    return NULL;
}

static int signal_value(const ecu_data_t *d, const char *id, double *v) {
    for (uint32_t i = 0;
         d != NULL && i < d->count && i < (uint32_t)ECU_SIGNALS_MAX; i++) {
        if (strncmp(d->sig[i].id, id, ECU_SIGNAL_ID_MAX) == 0) {
            *v = d->sig[i].value;
            return 0;
        }
    }
    return -1;
}

static void add_reap(ota_engine_t *e, int pid) {
    if (pid <= 0) {
        return;
    }
    for (size_t i = 0; i < sizeof(e->reap) / sizeof(e->reap[0]); i++) {
        if (e->reap[i] == 0) {
            e->reap[i] = pid;
            return;
        }
    }
}

static int index_of_app(const ota_engine_t *e, const ota_app_t *a) {
    ptrdiff_t k = a - e->apps;

    return (int)k;
}

static void reap_children(ota_engine_t *e) {
    for (size_t i = 0; i < sizeof(e->reap) / sizeof(e->reap[0]); i++) {
        int sig, code;
        if (e->reap[i] != 0 &&
            e->p.poll_exit(e->p.ctx, e->reap[i], &sig, &code) != 1) {
            e->reap[i] = 0;
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Package status and events                                                 */
/* ------------------------------------------------------------------------ */

static const struct {
    const char *code;
    const char *name;
    const char *sovd;
} fault_table[] = {
    {"OTA-0001", "Package signature invalid", "invalid-signature"},
    {"OTA-0002", "Package content mismatch", "vendor-specific"},
    {"OTA-0003", "Downgrade rejected", "vendor-specific"},
    {"OTA-0004", "Package malformed", "vendor-specific"},
    {"OTA-0005", "Package targets unknown application", "vendor-specific"},
    {"OTA-0006", "Package installation failed", "vendor-specific"},
    {"OTA-0010", "Update precondition not fulfilled",
     "precondition-not-fulfilled"},
    {"OTA-0011", "Vehicle state changed during update",
     "precondition-not-fulfilled"},
    {"OTA-0020", "Trial version crashed", "vendor-specific"},
    {"OTA-0021", "Trial version not responding", "vendor-specific"},
    {"OTA-0022", "Trial version health check failed", "vendor-specific"},
    {"OTA-0023", "Trial version logged errors", "vendor-specific"},
    {"OTA-0024", "Trial version failed to start", "vendor-specific"},
    {"OTA-0025", "Update interrupted during trial", "vendor-specific"},
    {"OTA-0026", "Committed version crashed, restarted", "vendor-specific"},
    {"OTA-0027", "Committed version hung, restarted", "vendor-specific"},
    {"OTA-0028", "Committed version restart limit reached", "vendor-specific"},
    {"SEC-0001", "Security violation by trial version",
     "insufficient-access-rights"},
};

static int fault_index(const char *code) {
    for (size_t i = 0; i < sizeof(fault_table) / sizeof(fault_table[0]); i++) {
        if (strcmp(fault_table[i].code, code) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static void pkg_set(ota_pkg_info_t *p, int phase, int status, int progress,
                    const char *step) {
    p->phase = (uint8_t)phase;
    p->status = (uint8_t)status;
    p->progress = (uint8_t)(progress > 100 ? 100 : progress);
    (void)snprintf(p->step, sizeof(p->step), "%.*s", (int)sizeof(p->step) - 1,
                   step);
    if (status != (int)OTA_ST_FAILED) {
        p->error_code[0] = p->vendor_code[0] = p->message[0] = '\0';
    }
}

static void raise_event(ota_engine_t *e, ota_app_t *a, const char *code,
                        const char *detail) {
    int fi = fault_index(code);

    a->event_seq++;
    (void)snprintf(a->event_code, sizeof(a->event_code), "%s", code);
    (void)snprintf(a->event_name, sizeof(a->event_name), "%.*s",
                   (int)sizeof(a->event_name) - 1,
                   fi >= 0 ? fault_table[fi].name : code);
    (void)snprintf(a->event_detail, sizeof(a->event_detail), "%.*s",
                   (int)sizeof(a->event_detail) - 1, detail);
    elog(e, OTA_LOG_WARN, "%s: %s %s: %s", a->app, code, a->event_name, detail);
}

/* ------------------------------------------------------------------------ */
/* Audit trail (S10)                                                         */
/* ------------------------------------------------------------------------ */

static void json_str(FILE *f, const char *s) {
    (void)fputc('"', f);
    for (; *s != '\0'; s++) {
        unsigned char ch = (unsigned char)*s;
        if ((*s == '"') || (*s == '\\')) {
            (void)fprintf(f, "\\%c", ch);
        } else if (ch < 0x20u) {
            (void)fprintf(f, "\\u%04x", ch);
        } else {
            (void)fputc(ch, f);
        }
    }
    (void)fputc('"', f);
}

static void audit_file(ota_engine_t *e, const ota_audit_rec_t *r) {
    char path[sizeof(e->cfg.state_dir) + 16u], old[sizeof(path) + 4u], ts[32];
    struct stat st;
    struct tm tm;
    time_t t = (time_t)r->time_s;
    FILE *f;

    (void)snprintf(path, sizeof(path), "%s/audit.log", e->cfg.state_dir);
    if (stat(path, &st) == 0 && st.st_size >= OTA_AUDIT_FILE_MAX) {
        (void)snprintf(old, sizeof(old), "%s.1", path);
        (void)rename(path, old);
    }
    if ((f = fopen(path, "a")) == NULL) {
        return;
    }
    (void)gmtime_r(&t, &tm);
    (void)strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tm);
    (void)fprintf(f, "{\"time\":\"%s\",\"event\":", ts);
    json_str(f, r->event);
    (void)fputs(",\"pkg\":", f);
    json_str(f, r->pkg);
    (void)fputs(",\"app\":", f);
    json_str(f, r->app);
    (void)fputs(",\"result\":", f);
    json_str(f, r->result);
    (void)fputs(",\"client\":", f);
    json_str(f, r->client);
    (void)fputs(",\"detail\":", f);
    json_str(f, r->detail);
    (void)fputs("}\n", f);
    (void)fclose(f);
}

void ota_engine_audit(ota_engine_t *e, const char *pkg, const char *app,
                      const char *event, const char *result, const char *client,
                      const char *detail) {
    ota_audit_rec_t *r = &e->audit[e->audit_next];

    (void)memset(r, 0, sizeof(*r));
    r->time_s = (uint64_t)time(NULL);
    (void)snprintf(r->pkg, sizeof(r->pkg), "%.*s", (int)sizeof(r->pkg) - 1,
                   (pkg != NULL) ? pkg : "");
    (void)snprintf(r->app, sizeof(r->app), "%.*s", (int)sizeof(r->app) - 1,
                   (app != NULL) ? app : "");
    (void)snprintf(r->event, sizeof(r->event), "%.*s",
                   (int)sizeof(r->event) - 1, event);
    (void)snprintf(r->result, sizeof(r->result), "%.*s",
                   (int)sizeof(r->result) - 1, (result != NULL) ? result : "");
    (void)snprintf(r->client, sizeof(r->client), "%.*s",
                   (int)sizeof(r->client) - 1, (client != NULL) ? client : "");
    (void)snprintf(r->detail, sizeof(r->detail), "%.*s",
                   (int)sizeof(r->detail) - 1, (detail != NULL) ? detail : "");
    e->audit_next = (e->audit_next + 1u) % (uint32_t)OTA_AUDIT_RING;
    if (e->audit_count < (uint32_t)OTA_AUDIT_RING) {
        e->audit_count++;
    }
    audit_file(e, r);
    elog(e, OTA_LOG_INFO, "audit: %s %s %s %s %s", r->event,
         (r->pkg[0] != '\0') ? r->pkg : "-", (r->app[0] != '\0') ? r->app : "-",
         r->result, r->client);
}

int ota_engine_audit_get(const ota_engine_t *e, ota_audit_rec_t *out, int max) {
    int n = 0;

    for (uint32_t i = 0; i < e->audit_count && n < max; i++) {
        out[n++] =
            e->audit[(e->audit_next + (uint32_t)OTA_AUDIT_RING - 1u - i) %
                     (uint32_t)OTA_AUDIT_RING];
    }
    return n;
}

/* Mark package failed; also records an app event when the app is known. */
static void pkg_fail(ota_engine_t *e, ota_pkg_info_t *p, ota_app_t *a,
                     const char *code, const char *detail) {
    int fi = fault_index(code);

    p->status = OTA_ST_FAILED;
    (void)snprintf(p->error_code, sizeof(p->error_code), "%s",
                   fi >= 0 ? fault_table[fi].sovd : "vendor-specific");
    (void)snprintf(p->vendor_code, sizeof(p->vendor_code), "%s", code);
    (void)snprintf(p->message, sizeof(p->message), "%s", detail);
    ota_engine_audit(e, p->id, (a != NULL) ? a->app : p->app, "failed", code,
                     NULL, detail);
    if (a != NULL) {
        raise_event(e, a, code, detail);
    } else {
        elog(e, OTA_LOG_WARN, "%s: %s: %s", p->id, code, detail);
    }
}

/* ------------------------------------------------------------------------ */
/* Package store                                                             */
/* ------------------------------------------------------------------------ */

/* A package whose entry must not change: being processed, verified, executed or
 * installed in a slot. */
static int pkg_busy(const ota_engine_t *e, int i) {
    if ((e->pkgs[i].status == (uint8_t)OTA_ST_IN_PROGRESS) ||
        ((e->job_active != 0) && (strcmp(e->pkgs[i].id, e->job.id) == 0))) {
        return 1;
    }
    for (int k = 0; k < e->napps; k++) {
        const ota_app_t *a = &e->apps[k];
        if ((a->exec != EXEC_NONE && a->pkg == i) ||
            ((a->rec.state == (uint8_t)OTA_APP_PREPARED) &&
             (strcmp(a->rec.package_id, e->pkgs[i].id) == 0))) {
            return 1;
        }
    }
    return 0;
}

static void scan_packages(ota_engine_t *e) {
    DIR *d;
    struct dirent *de;

    /* First drop packages whose file disappeared (unless executed or verified):
     * new ones need the room. */
    for (int i = e->npkgs - 1; i >= 0; i--) {
        char path[600];
        struct stat st;
        bool busy =
            (e->job_active != 0) && (strcmp(e->pkgs[i].id, e->job.id) == 0);

        for (int k = 0; k < e->napps; k++) {
            if ((e->apps[k].exec != EXEC_NONE) && (e->apps[k].pkg == i)) {
                busy = true;
            }
        }
        (void)snprintf(path, sizeof(path), "%s/%s%s", e->cfg.packages_dir,
                       e->pkgs[i].id, OTA_PKG_SUFFIX);
        if (!busy && (stat(path, &st) != 0)) {
            int tail = e->npkgs - i - 1;
            (void)memmove(&e->pkgs[i], &e->pkgs[i + 1],
                          (size_t)tail * sizeof(e->pkgs[0]));
            (void)memmove(&e->pkg_stamp[i], &e->pkg_stamp[i + 1],
                          (size_t)tail * sizeof(e->pkg_stamp[0]));
            e->npkgs--;
            for (int k = 0; k < e->napps; k++) {
                if (e->apps[k].pkg > i) {
                    e->apps[k].pkg--;
                }
            }
        }
    }

    if ((d = opendir(e->cfg.packages_dir)) == NULL) {
        return;
    }
    while ((de = readdir(d)) != NULL) {
        size_t n = strlen(de->d_name), sl = strlen(OTA_PKG_SUFFIX);
        char id[OTA_PKG_ID_MAX], path[600];
        ota_pkg_stamp_t stamp;
        ota_manifest_t m;
        struct stat st;
        uint8_t *buf;
        size_t len;
        size_t idlen;
        int i;

        if ((n <= sl) || ((n - sl) >= sizeof(id)) ||
            (strcmp(de->d_name + n - sl, OTA_PKG_SUFFIX) != 0)) {
            continue;
        }
        idlen = n - sl;
        (void)snprintf(id, sizeof(id), "%.*s", (int)idlen, de->d_name);
        if (ota_pkg_id_valid(id) == 0) {
            continue;
        }
        (void)snprintf(path, sizeof(path), "%s/%s", e->cfg.packages_dir,
                       de->d_name);
        if (stat(path, &st) != 0) {
            continue;
        }
        stamp.ino = (uint64_t)st.st_ino;
        stamp.size = (uint64_t)st.st_size;
        stamp.mtime = (int64_t)st.st_mtime;
        i = find_pkg(e, id);
        if (i >= 0) {
            const ota_pkg_stamp_t *known = &e->pkg_stamp[i];
            bool same = (known->ino == stamp.ino) &&
                        (known->size == stamp.size) &&
                        (known->mtime == stamp.mtime);
            if (same || (pkg_busy(e, i) != 0)) {
                continue;
            }
            /* Replaced under the same name: describe the new file. */
        } else {
            if (e->npkgs >= OTA_MAX_PKGS) {
                continue;
            }
            i = e->npkgs++;
        }
        (void)memset(&e->pkgs[i], 0, sizeof(e->pkgs[i]));
        e->pkg_stamp[i] = stamp;
        (void)snprintf(e->pkgs[i].id, sizeof(e->pkgs[i].id), "%s", id);
        pkg_set(&e->pkgs[i], OTA_PHASE_NONE, OTA_ST_PENDING, 0, "available");
        if (ota_read_file(path, &buf, &len, OTA_MAX_PACKAGE) == 0) {
            e->pkgs[i].size = len;
            /* Unverified metadata for listing only; prepare verifies the
             * signature. */
            if (ota_package_peek(buf, len, &m) == 0) {
                (void)snprintf(e->pkgs[i].app, sizeof(e->pkgs[i].app), "%s",
                               m.target_app);
                (void)snprintf(e->pkgs[i].version, sizeof(e->pkgs[i].version),
                               "%s", m.version);
                e->pkgs[i].security_version = m.security_version;
                e->pkgs[i].health_window_s = m.health_window_s;
            }
            free(buf);
        }
    }
    (void)closedir(d);
}

/* ------------------------------------------------------------------------ */
/* Policy                                                                    */
/* ------------------------------------------------------------------------ */

int ota_policy_check(const ecu_config_t *cfg, const ecu_data_t *vcu,
                     const ecu_data_t *bms, char *why, size_t n) {
    double v;

    if (cfg->criticality == (uint8_t)ECU_CRIT_SAFETY) {
        if (vcu == NULL || signal_value(vcu, "parked", &v) != 0) {
            (void)snprintf(why, n, "vehicle state unavailable (vcu)");
            return -EPERM;
        }
        if (v != 1.0) {
            (void)snprintf(
                why, n,
                "safety function: vehicle must be parked (gear P, standstill)");
            return -EPERM;
        }
    }
    if (cfg->ota_min_soc_pct > 0u) {
        if (bms == NULL || signal_value(bms, "soc_pct", &v) != 0) {
            (void)snprintf(why, n, "battery state unavailable (bms)");
            return -EPERM;
        }
        if (v < (double)cfg->ota_min_soc_pct) {
            (void)snprintf(why, n,
                           "battery state of charge %.1f%% below required %u%%",
                           v, cfg->ota_min_soc_pct);
            return -EPERM;
        }
    }
    return 0;
}

static int policy_now(ota_engine_t *e, const ota_app_t *a, char *why,
                      size_t n) {
    ecu_data_t vcu, bms;
    bool have_vcu = e->p.read_data(e->p.ctx, OTA_VEHICLE_APP, &vcu) == 0;
    bool have_bms = e->p.read_data(e->p.ctx, OTA_BATTERY_APP, &bms) == 0;

    return ota_policy_check(&a->cfg, have_vcu ? &vcu : NULL,
                            have_bms ? &bms : NULL, why, n);
}

/* ------------------------------------------------------------------------ */
/* Workers                                                                   */
/* ------------------------------------------------------------------------ */

static void worker_paths(ota_engine_t *e, const ota_app_t *a, uint8_t slot,
                         char *exe, size_t elen, char *conf, size_t clen) {
    struct stat st;

    ota_slot_path(a->dir, slot, OTA_WORKER_FILE, exe, elen);
    if (stat(exe, &st) != 0) {
        (void)snprintf(exe, elen, "%s", e->cfg.factory_exe);
    }
    ota_slot_path(a->dir, slot, OTA_CONFIG_FILE, conf, clen);
    if (stat(conf, &st) != 0) {
        (void)snprintf(conf, clen, "%s/%s.conf", e->cfg.config_dir, a->app);
    }
}

static int start_worker(ota_engine_t *e, ota_app_t *a, uint8_t slot, int trial,
                        int *pid) {
    char exe[600], conf[600];
    int rc;

    worker_paths(e, a, slot, exe, sizeof(exe), conf, sizeof(conf));
    rc = e->p.spawn(e->p.ctx, &a->cfg, slot, trial, exe, conf, pid);
    if (rc != 0) {
        elog(e, OTA_LOG_ERROR, "%s: cannot start slot %c (%s): %s", a->app,
             ecu_slot_char(slot), exe, strerror(-rc));
    } else {
        elog(e, OTA_LOG_INFO, "%s: started slot %c as %s, pid %d", a->app,
             ecu_slot_char(slot), (trial != 0) ? "trial" : "active", *pid);
    }
    return rc;
}

/* Kill a worker that serves a slot, if any (leftover from an earlier run). */
static void stop_slot(ota_engine_t *e, ota_app_t *a, uint8_t slot) {
    ecu_meta_t m;

    if ((e->p.ping(e->p.ctx, a->app, slot, &m) == 0) && (m.pid > 0u)) {
        (void)e->p.kill(e->p.ctx, (int)m.pid, 1);
        add_reap(e, (int)m.pid);
        elog(e, OTA_LOG_INFO, "%s: stopped leftover worker in slot %c (pid %u)",
             a->app, ecu_slot_char(slot), m.pid);
    }
}

static int save(ota_engine_t *e, ota_app_t *a) {
    int rc = ota_record_save(a->dir, &a->rec);

    if (rc != 0) {
        elog(e, OTA_LOG_ERROR, "%s: cannot persist state: %s", a->app,
             strerror(-rc));
    }
    return rc;
}

/* ------------------------------------------------------------------------ */
/* Commit / rollback                                                         */
/* ------------------------------------------------------------------------ */

/* Service restored by the committed slot: record how long it took. */
static void finish_recover(ota_engine_t *e, ota_app_t *a) {
    static const char *const what[] = {"started", "rollback complete",
                                       "restart complete"};
    ecu_data_t d;

    if (e->p.read_data(e->p.ctx, a->app, &d) == 0) {
        uint64_t us = (now(e) - a->detected_ns) / 1000u;
        if (a->recover_kind == RECOVER_ROLLBACK) {
            a->last_rollback_us = us;
        }
        if (a->recover_kind == RECOVER_HEAL) {
            a->last_restart_us = us;
        }
        elog(e, OTA_LOG_INFO, "%s: %s, slot %c serving after %llu us", a->app,
             what[a->recover_kind], ecu_slot_char(a->rec.active_slot),
             (unsigned long long)us);
    }
    a->exec = EXEC_NONE;
}

static void rollback(ota_engine_t *e, ota_app_t *a, const char *code,
                     const char *detail) {
    ota_pkg_info_t *p = &e->pkgs[a->pkg];
    int sig, ec;
    bool old_alive = (a->old_pid > 0) &&
                     (e->p.poll_exit(e->p.ctx, a->old_pid, &sig, &ec) == 1);

    a->detected_ns = now(e);
    a->recover_kind = RECOVER_ROLLBACK;
    /* Restore service first, then deal with the faulty version. */
    if (old_alive) {
        (void)e->p.proxy_switch(e->p.ctx, a->app, a->rec.active_slot);
        (void)e->p.control(e->p.ctx, a->app, a->rec.active_slot,
                           ECU_CTL_RESUME);
    }
    if (a->trial_pid > 0) {
        (void)e->p.kill(e->p.ctx, a->trial_pid, 1);
        add_reap(e, a->trial_pid);
        a->trial_pid = 0;
    }
    a->rec.state = OTA_APP_ROLLED_BACK;
    a->rec.rollbacks++;
    (void)save(e, a);
    pkg_fail(e, p, a, code, detail);
    (void)snprintf(p->step, sizeof(p->step), "rolled back to slot %c",
                   ecu_slot_char(a->rec.active_slot));
    if (old_alive) {
        finish_recover(e, a);
        return;
    }
    /* Previous version is gone too: restart it from the committed slot. */
    elog(e, OTA_LOG_WARN,
         "%s: previous version not running, restarting slot %c", a->app,
         ecu_slot_char(a->rec.active_slot));
    a->old_pid = 0;
    (void)start_worker(e, a, a->rec.active_slot, 0, &a->old_pid);
    a->active_pid = a->old_pid;
    a->exec = EXEC_RECOVER;
    a->deadline_ns = now(e) + (uint64_t)e->cfg.ready_timeout_ms * NS_PER_MS;
}

static void commit(ota_engine_t *e, ota_app_t *a) {
    ota_pkg_info_t *p = &e->pkgs[a->pkg];
    uint8_t old_slot = a->rec.active_slot;
    uint8_t new_slot = a->rec.trial_slot;
    int rc;

    rc = e->p.control(e->p.ctx, a->app, new_slot, ECU_CTL_SET_ROLE_ACTIVE);
    if (rc != 0) {
        rollback(e, a, "OTA-0022",
                 "trial version rejected the commit handshake");
        return;
    }
    /* The commit point: from here on the new slot boots by default. */
    rc = ota_active_save(a->dir, new_slot);
    if (rc != 0) {
        char d[OTA_MSG_TEXT_MAX];
        (void)snprintf(d, sizeof(d), "cannot persist active slot: %s",
                       strerror(-rc));
        (void)e->p.control(e->p.ctx, a->app, new_slot, ECU_CTL_SET_ROLE_TRIAL);
        rollback(e, a, "OTA-0022", d);
        return;
    }
    a->rec.active_slot = new_slot;
    a->rec.trial_slot = old_slot;
    a->rec.state = OTA_APP_IDLE;
    if (a->trial_secver > a->rec.security_version) {
        a->rec.security_version = a->trial_secver;
    }
    a->rec.commits++;
    (void)save(e, a);
    if (a->old_pid > 0) {
        (void)e->p.kill(e->p.ctx, a->old_pid, 0);
        add_reap(e, a->old_pid);
    }
    a->old_pid = 0;
    a->active_pid =
        a->trial_pid; /* now supervised (and reaped) by heal_app() */
    a->active_fail_since = 0;
    a->trial_pid = 0;
    a->exec = EXEC_NONE;
    pkg_set(p, OTA_PHASE_EXECUTE, OTA_ST_COMPLETED, 100, "committed");
    (void)snprintf(p->step, sizeof(p->step), "committed, slot %c active",
                   ecu_slot_char(new_slot));
    elog(e, OTA_LOG_INFO,
         "%s: %s committed (v%s, slot %c, security version %u)", a->app, p->id,
         a->trial_version, ecu_slot_char(new_slot), a->rec.security_version);
    {
        char d[OTA_MSG_TEXT_MAX];
        (void)snprintf(d, sizeof(d), "v%s in slot %c, security version %u",
                       a->trial_version, ecu_slot_char(new_slot),
                       a->rec.security_version);
        ota_engine_audit(e, p->id, a->app, "committed", "OK", NULL, d);
    }
}

/* ------------------------------------------------------------------------ */
/* Trial supervision                                                         */
/* ------------------------------------------------------------------------ */

static void tick_wait_ready(ota_engine_t *e, ota_app_t *a, uint64_t t) {
    char d[OTA_MSG_TEXT_MAX];
    ecu_meta_t m;
    int sig = 0, code = 0, rc;

    if (e->p.poll_exit(e->p.ctx, a->trial_pid, &sig, &code) == 0) {
        a->trial_pid = 0;
        (void)snprintf(d, sizeof(d),
                       "trial worker exited during start-up (%s %d)",
                       sig ? "signal" : "code", sig ? sig : code);
        rollback(e, a, "OTA-0024", d);
        return;
    }
    if (e->p.ping(e->p.ctx, a->app, a->rec.trial_slot, &m) == 0 &&
        m.slot == a->rec.trial_slot) {
        rc = e->p.proxy_switch(e->p.ctx, a->app, a->rec.trial_slot);
        if (rc != 0) {
            (void)snprintf(d, sizeof(d), "proxy switch to slot %c failed: %s",
                           ecu_slot_char(a->rec.trial_slot), strerror(-rc));
            rollback(e, a, "OTA-0024", d);
            return;
        }
        a->exec = EXEC_TRIAL;
        a->trial_start_ns = a->last_ok_ns = t;
        a->trial_end_ns = t + (uint64_t)a->window_s * NS_PER_S;
        /* Deadline-miss baseline: taken in tick_trial() once the start-up
         * transient is over. */
        a->have_miss_base = 0;
        a->have_mem_base = 0;
        a->log_scan_warned = 0;
        a->next_log_scan_ns = t;
        if (e->p.proc_mem != NULL) {
            rc = e->p.proc_mem(e->p.ctx, a->trial_pid, &a->mem_base);
            a->have_mem_base = rc == 0;
            if (rc != 0) {
                elog(e, OTA_LOG_WARN,
                     "%s: memory growth check of slot %c unavailable: %s",
                     a->app, ecu_slot_char(a->rec.trial_slot), strerror(-rc));
            }
        }
        if (e->p.supervise != NULL) {
            rc = e->p.supervise(e->p.ctx, index_of_app(e, a), a->app,
                                a->rec.trial_slot);
            if (rc != 0 && rc != -ENOSYS) {
                elog(e, OTA_LOG_WARN,
                     "%s: external supervision of slot %c unavailable: %s",
                     a->app, ecu_slot_char(a->rec.trial_slot), strerror(-rc));
            }
        }
        pkg_set(&e->pkgs[a->pkg], OTA_PHASE_EXECUTE, OTA_ST_IN_PROGRESS, 30,
                "trial: serving, supervising");
        elog(e, OTA_LOG_INFO,
             "%s: trial slot %c serving (pid %d), health window %u s, private "
             "memory %llu KiB",
             a->app, ecu_slot_char(a->rec.trial_slot), a->trial_pid,
             a->window_s,
             a->have_mem_base ? (unsigned long long)(a->mem_base / 1024u)
                              : 0ULL);
        return;
    }
    if (t > a->deadline_ns) {
        (void)snprintf(d, sizeof(d), "trial worker not ready within %u ms",
                       e->cfg.ready_timeout_ms);
        rollback(e, a, "OTA-0024", d);
    }
}

/* Reads the worker's deadline-miss counter; false if it is not available. */
static bool read_misses(const ota_engine_t *e, const ota_app_t *a,
                        ecu_data_t *data, double *misses) {
    int rc = e->p.read_data(e->p.ctx, a->app, data);

    if (rc == 0) {
        rc = signal_value(data, "deadline_misses", misses);
    }
    return rc == 0;
}

static void tick_trial(ota_engine_t *e, ota_app_t *a, uint64_t t) {
    char d[OTA_MSG_TEXT_MAX], why[OTA_MSG_TEXT_MAX];
    ecu_meta_t m;
    ecu_selftest_t st;
    ecu_data_t data;
    double misses;
    int sig = 0, code = 0;
    uint64_t elapsed, progress;

    if (e->p.poll_exit(e->p.ctx, a->trial_pid, &sig, &code) == 0) {
        a->trial_pid = 0;
        if (sig != 0) {
            (void)snprintf(d, sizeof(d), "trial worker terminated by signal %d",
                           sig);
        } else {
            (void)snprintf(d, sizeof(d), "trial worker exited with code %d",
                           code);
        }
        rollback(e, a, "OTA-0020", d);
        return;
    }
    if (e->p.ping(e->p.ctx, a->app, a->rec.trial_slot, &m) == 0) {
        a->last_ok_ns = t;
    } else if ((t - a->last_ok_ns) >= ((uint64_t)e->cfg.hang_ms * NS_PER_MS)) {
        (void)snprintf(d, sizeof(d), "no answer for %llu ms",
                       (unsigned long long)((t - a->last_ok_ns) / NS_PER_MS));
        rollback(e, a, "OTA-0021", d);
        return;
    } else {
        /* not answering, still within hang_ms */
    }
    if ((e->p.selftest(e->p.ctx, a->app, &st) == 0) && (st.result != 0)) {
        (void)snprintf(d, sizeof(d), "self test failed: %.60s", st.detail);
        rollback(e, a, "OTA-0022", d);
        return;
    }
    if (a->have_miss_base == 0) {
        if ((t - a->trial_start_ns) >=
            ((uint64_t)e->cfg.rt_warmup_ms * NS_PER_MS)) {
            int rc = e->p.read_data(e->p.ctx, a->app, &data);

            if (rc == 0) {
                rc = signal_value(&data, "deadline_misses", &a->miss_base);
            }
            if (rc == 0) {
                a->have_miss_base = 1;
                a->miss_last = a->miss_base;
                a->miss_episodes = 0;
                if (signal_value(&data, "cycles", &a->cycles_base) != 0) {
                    a->cycles_base = -1.0;
                }
            }
        }
    } else if (read_misses(e, a, &data, &misses)) {
        /*
         * A regression check: the new version may miss as many deadlines as the
         * previous one did on this hardware (x1.5) plus max_new_misses. On a
         * real-time target the previous rate is ~0, so this is the absolute
         * limit; on an overloaded or emulated target a healthy version is not
         * rolled back for the platform's own jitter. The misses must also be
         * seen in min_miss_episodes checks: a single burst is a stall of the
         * platform (VM descheduled), a regression keeps missing.
         */
        double cycles = 0.0, new_cycles = 0.0, allowed;
        if (a->cycles_base >= 0.0) {
            if ((signal_value(&data, "cycles", &cycles) == 0) &&
                (cycles > a->cycles_base)) {
                new_cycles = cycles - a->cycles_base;
            }
        }
        if (misses > a->miss_last) {
            a->miss_episodes++;
        }
        a->miss_last = misses;
        allowed = (double)e->cfg.max_new_misses +
                  (1.5 * a->miss_rate_prev * new_cycles);
        if (((misses - a->miss_base) > allowed) &&
            (a->miss_episodes >= e->cfg.min_miss_episodes)) {
            (void)snprintf(d, sizeof(d),
                           "%.0f real-time deadline misses in %.0f cycles "
                           "during trial (allowed %.0f)",
                           misses - a->miss_base, new_cycles, allowed);
            rollback(e, a, "OTA-0022", d);
            return;
        }
    } else {
        /* no deadline-miss sample this tick */
    }
    if (a->have_mem_base != 0) {
        uint64_t mem;
        if ((e->p.proc_mem(e->p.ctx, a->trial_pid, &mem) == 0) &&
            (mem > a->mem_base) &&
            (((mem - a->mem_base) / 1024u) > e->cfg.max_mem_growth_kb)) {
            (void)snprintf(
                d, sizeof(d),
                "memory grew by %llu KiB during trial (limit %u KiB)",
                (unsigned long long)((mem - a->mem_base) / 1024u),
                e->cfg.max_mem_growth_kb);
            rollback(e, a, "OTA-0022", d);
            return;
        }
    }
    /* Parsing slog2 is costly: every log_scan_period_ms, and always on the tick
     * that would commit. */
    if ((e->p.log_scan != NULL) &&
        ((t >= a->next_log_scan_ns) || (t >= a->trial_end_ns))) {
        ota_log_scan_t ls;
        int rc;
        a->next_log_scan_ns =
            t + (uint64_t)e->cfg.log_scan_period_ms * NS_PER_MS;
        (void)memset(&ls, 0, sizeof(ls));
        rc = e->p.log_scan(e->p.ctx, a->app, a->rec.trial_slot, a->trial_pid,
                           a->trial_start_ns, &ls);
        if ((rc != 0) && (rc != -ENOSYS) && (a->log_scan_warned == 0)) {
            a->log_scan_warned = 1;
            elog(e, OTA_LOG_WARN, "%s: log scan of slot %c unavailable: %s",
                 a->app, ecu_slot_char(a->rec.trial_slot), strerror(-rc));
        }
        if (rc == 0) {
            if (ls.security > 0) {
                rollback(e, a, "SEC-0001", ls.msg);
                return;
            }
            if (ls.errors > 0) {
                (void)snprintf(d, sizeof(d), "%d error(s): %.70s", ls.errors,
                               ls.msg);
                rollback(e, a, "OTA-0023", d);
                return;
            }
        }
    }
    /*
     * Re-checked for every app whose policy has a condition. Limitation: during
     * the trial of a policy source itself (vcu for "parked", bms for its SoC)
     * the value comes from the version under test, the only source there is;
     * the trusted gate is the check against the committed version at prepare
     * and execute (DESIGN.md §12).
     */
    if ((a->cfg.criticality == (uint8_t)ECU_CRIT_SAFETY) ||
        (a->cfg.ota_min_soc_pct > 0u)) {
        if (policy_now(e, a, why, sizeof(why)) != 0) {
            rollback(e, a, "OTA-0011", why);
            return;
        }
    }
    if (t >= a->trial_end_ns) {
        commit(e, a);
        return;
    }
    elapsed = t - a->trial_start_ns;
    (void)snprintf(d, sizeof(d), "trial: healthy for %llu of %u s",
                   (unsigned long long)(elapsed / NS_PER_S), a->window_s);
    progress = (65u * elapsed) / ((uint64_t)a->window_s * NS_PER_S);
    pkg_set(&e->pkgs[a->pkg], OTA_PHASE_EXECUTE, OTA_ST_IN_PROGRESS,
            30 + (int)progress, d);
}

static void tick_recover(ota_engine_t *e, ota_app_t *a, uint64_t t) {
    ecu_meta_t m;

    if (e->p.ping(e->p.ctx, a->app, a->rec.active_slot, &m) == 0) {
        (void)e->p.proxy_switch(e->p.ctx, a->app, a->rec.active_slot);
        if (e->p.supervise != NULL) {
            (void)e->p.supervise(e->p.ctx, index_of_app(e, a), a->app,
                                 a->rec.active_slot);
        }
        finish_recover(e, a);
    } else if (t > a->deadline_ns) {
        elog(e, OTA_LOG_ERROR,
             "%s: previous version did not come back; manual intervention "
             "needed",
             a->app);
        a->exec = EXEC_NONE;
    } else {
        /* keep waiting */
    }
}

/* ------------------------------------------------------------------------ */
/* Self-healing of committed versions                                        */
/* ------------------------------------------------------------------------ */

static void restart_active(ota_engine_t *e, ota_app_t *a, const char *code,
                           const char *detail) {
    uint64_t t = now(e);
    int pid = 0;

    if (a->active_pid > 0) {
        (void)e->p.kill(e->p.ctx, a->active_pid, 1);
        add_reap(e, a->active_pid);
    }
    if ((t - a->restart_window_ns) > (60u * NS_PER_S)) {
        a->restart_window_ns = t;
        a->restarts_in_window = 0;
    }
    if (a->restarts_in_window >= e->cfg.max_restarts) {
        char d[OTA_MSG_TEXT_MAX];
        (void)snprintf(d, sizeof(d),
                       "%u restarts within a minute; giving up (%.50s)",
                       a->restarts_in_window, detail);
        raise_event(e, a, "OTA-0028", d);
        ota_engine_audit(e, NULL, a->app, "healed", "OTA-0028", NULL, d);
        a->active_pid =
            -1; /* stop healing until the next update or restart of ota-core */
        return;
    }
    raise_event(e, a, code, detail);
    ota_engine_audit(e, NULL, a->app, "healed", code, NULL, detail);
    a->recover_kind = RECOVER_HEAL;
    a->restarts_in_window++;
    a->restarts++;
    a->detected_ns = t;
    a->active_fail_since = 0;
    if (start_worker(e, a, a->rec.active_slot, 0, &pid) == 0) {
        a->active_pid = pid;
        a->exec = EXEC_RECOVER;
        a->deadline_ns = t + (uint64_t)e->cfg.ready_timeout_ms * NS_PER_MS;
    } else {
        a->active_pid = 0;
    }
}

/* Recent deadline-miss rate of the committed version: the baseline a new
 * version is judged against. */
static void sample_rt(ota_engine_t *e, ota_app_t *a) {
    ecu_data_t data;
    double misses, cycles;

    if (e->p.read_data(e->p.ctx, a->app, &data) != 0) {
        return;
    }
    if (signal_value(&data, "deadline_misses", &misses) != 0) {
        return;
    }
    if (signal_value(&data, "cycles", &cycles) != 0) {
        return;
    }
    if ((a->rt_have_sample != 0) && (cycles > a->rt_cycles) &&
        (misses >= a->rt_misses)) {
        double rate = (misses - a->rt_misses) / (cycles - a->rt_cycles);
        a->rt_rate =
            (a->rt_have_rate != 0) ? ((0.7 * a->rt_rate) + (0.3 * rate)) : rate;
        a->rt_have_rate = 1;
    } else if (a->rt_have_sample != 0) {
        a->rt_have_rate = 0; /* counters restarted: new process */
    } else {
        /* first sample */
    }
    a->rt_misses = misses;
    a->rt_cycles = cycles;
    a->rt_have_sample = 1;
}

static void heal_app(ota_engine_t *e, ota_app_t *a, uint64_t t) {
    char d[OTA_MSG_TEXT_MAX];
    ecu_meta_t m;
    int sig = 0, code = 0;

    if ((a->exec != EXEC_NONE) || (a->active_pid < 0)) {
        return;
    }
    if (a->active_pid > 0) {
        if (e->p.poll_exit(e->p.ctx, a->active_pid, &sig, &code) == 0) {
            if (sig != 0) {
                (void)snprintf(d, sizeof(d), "slot %c terminated by signal %d",
                               ecu_slot_char(a->rec.active_slot), sig);
            } else {
                (void)snprintf(d, sizeof(d), "slot %c exited with code %d",
                               ecu_slot_char(a->rec.active_slot), code);
            }
            a->active_pid = 0;
            restart_active(e, a, "OTA-0026", d);
            return;
        }
    }
    if (e->p.ping(e->p.ctx, a->app, a->rec.active_slot, &m) == 0) {
        if (a->active_pid == 0) {
            a->active_pid =
                (int)m.pid; /* started before this ota-core instance */
        }
        if ((m.frozen != 0u) && (a->resume_pending != 0)) {
            /* Our freeze took effect although its reply was lost: the committed
             * version must serve. */
            elog(e, OTA_LOG_WARN, "%s: committed slot %c is frozen, resuming",
                 a->app, ecu_slot_char(a->rec.active_slot));
            if (e->p.control(e->p.ctx, a->app, a->rec.active_slot,
                             ECU_CTL_RESUME) == 0) {
                a->resume_pending = 0;
            }
        } else if (m.frozen == 0u) {
            a->resume_pending =
                0; /* a frozen worker by hand (ecuctl) is left alone */
        } else {
            /* frozen by hand (ecuctl): left alone */
        }
        a->active_fail_since = 0;
        sample_rt(e, a);
        return;
    }
    if (a->active_fail_since == 0u) {
        a->active_fail_since = t;
    } else if ((t - a->active_fail_since) >=
               ((uint64_t)e->cfg.hang_ms * NS_PER_MS)) {
        (void)snprintf(
            d, sizeof(d), "slot %c: no answer for %llu ms",
            ecu_slot_char(a->rec.active_slot),
            (unsigned long long)((t - a->active_fail_since) / NS_PER_MS));
        restart_active(e, a, "OTA-0027", d);
    } else {
        /* not answering, still within hang_ms */
    }
}

void ota_engine_notify(ota_engine_t *e, int app_index, uint8_t slot, int kind) {
    ota_app_t *a;

    if ((app_index < 0) || (app_index >= e->napps) || (slot > 1u)) {
        return;
    }
    a = &e->apps[app_index];
    if (((a->exec == EXEC_WAIT_READY) || (a->exec == EXEC_TRIAL)) &&
        (slot == a->rec.trial_slot)) {
        if (kind == OTA_HAM_DEATH) {
            rollback(e, a, "OTA-0020", "HAM: trial version died");
        } else if (kind == OTA_HAM_HEARTBEAT) {
            rollback(e, a, "OTA-0021",
                     "HAM: trial version missed its heartbeats");
        } else {
            /* other supervisor events are not acted upon */
        }
        return;
    }
    if ((a->exec == EXEC_NONE) && (slot == a->rec.active_slot) &&
        (a->active_pid >= 0)) {
        if (kind == OTA_HAM_DEATH) {
            heal_app(e, a, now(e)); /* confirms the death via poll_exit/ping */
        } else if (kind == OTA_HAM_HEARTBEAT) {
            restart_active(e, a, "OTA-0027",
                           "HAM: committed version missed its heartbeats");
        } else {
            /* other supervisor events are not acted upon */
        }
        return;
    }
    elog(e, OTA_LOG_INFO, "%s: ignoring supervisor event %d for slot %c",
         a->app, kind, ecu_slot_char(slot));
}

void ota_engine_tick(ota_engine_t *e) {
    uint64_t t = now(e);

    if ((e->job_active != 0) &&
        (__atomic_load_n(&e->job.done, __ATOMIC_ACQUIRE) != 0)) {
        finish_job(e);
    }
    if (t >= e->next_heal_ns) {
        e->next_heal_ns = t + (uint64_t)e->cfg.heal_period_ms * NS_PER_MS;
        for (int i = 0; i < e->napps; i++) {
            heal_app(e, &e->apps[i], t);
        }
    }

    for (int i = 0; i < e->napps; i++) {
        ota_app_t *a = &e->apps[i];
        switch (a->exec) {
            case EXEC_WAIT_READY:
                tick_wait_ready(e, a, t);
                break;
            case EXEC_TRIAL:
                tick_trial(e, a, t);
                break;
            case EXEC_RECOVER:
                tick_recover(e, a, t);
                break;
            default:
                break;
        }
    }
    reap_children(e);
}

/* ------------------------------------------------------------------------ */
/* Prepare / execute                                                         */
/* ------------------------------------------------------------------------ */

static const char *verify_code(ota_verify_t v) {
    const char *code;

    switch (v) {
        case OTA_E_SIGNATURE:
            code = "OTA-0001";
            break;
        case OTA_E_HASH:
            code = "OTA-0002";
            break;
        default:
            code = "OTA-0004";
            break;
    }
    return code;
}

static bool is_digit_char(char c) { return (c >= '0') && (c <= '9'); }

/* Leading decimal number of *s, which is advanced past it; saturates like
 * strtoul(). */
static unsigned long version_part(const char **s) {
    char *end;
    unsigned long v;

    errno = 0;
    v = strtoul(*s, &end, 10);
    if (errno != 0) {
        v = ULONG_MAX; /* out of range */
    }
    *s = end;
    return v;
}

/* Compares dotted numeric versions ("1.10.2" > "1.9"); a non-numeric suffix
 * ("-sim") is ignored. */
static int version_cmp(const char *x, const char *y) {
    while (is_digit_char(*x) || is_digit_char(*y)) {
        unsigned long a = 0, b = 0;
        if (is_digit_char(*x)) {
            a = version_part(&x);
        }
        if (is_digit_char(*y)) {
            b = version_part(&y);
        }
        if (a != b) {
            return (a < b) ? -1 : 1;
        }
        if (*x == '.') {
            x++;
        }
        if (*y == '.') {
            y++;
        }
    }
    return 0;
}

/* Version of the committed slot; the factory worker reports its own. NULL if
 * unknown. */
static const char *installed_version(ota_engine_t *e, ota_app_t *a,
                                     ecu_meta_t *meta) {
    const char *v = a->rec.slot_version[a->rec.active_slot];

    if ((v[0] != '\0') && (strcmp(v, "factory") != 0)) {
        return v;
    }
    if (e->p.ping(e->p.ctx, a->app, a->rec.active_slot, meta) != 0) {
        return NULL;
    }
    meta->version[sizeof(meta->version) - 1u] = '\0';
    return meta->version;
}

static int do_execute(ota_engine_t *e, int pi);

/* The expensive part of prepare/execute; runs off the engine thread if the
 * platform allows. */
static void verify_job(void *arg) {
    ota_job_t *j = arg;

    if (j->kind == OTA_JOB_PREPARE) {
        j->read_rc = ota_read_file(j->path, &j->buf, &j->len, OTA_MAX_PACKAGE);
        if (j->read_rc == 0) {
            j->vr =
                ota_package_verify(j->buf, j->len, j->pubkey, &j->m, j->files,
                                   &j->nfiles, j->err, sizeof(j->err));
        }
    } else {
        j->vr = ota_slot_verify(j->path, j->slot, j->pubkey, &j->m, j->err,
                                sizeof(j->err));
    }
    __atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
}

static void start_job(ota_engine_t *e) {
    e->job.done = 0;
    e->job_active = 1;
    if ((e->p.run_async != NULL) &&
        (e->p.run_async(e->p.ctx, verify_job, &e->job) == 0)) {
        return; /* collected by ota_engine_tick() */
    }
    verify_job(&e->job);
    /* cppcheck-suppress misra-c2012-17.2 ; Deviation D6: synchronous job path,
     * recurses at most once */
    finish_job(e);
}

/* Starts verifying the package; finish_prepare() continues with the result. */
static int do_prepare(ota_engine_t *e, int pi, int op) {
    ota_pkg_info_t *p = &e->pkgs[pi];
    ota_job_t *j = &e->job;

    pkg_set(p, OTA_PHASE_PREPARE, OTA_ST_IN_PROGRESS, 10, "verifying package");
    (void)memset(j, 0, sizeof(*j));
    j->kind = OTA_JOB_PREPARE;
    j->op = op;
    (void)snprintf(j->id, sizeof(j->id), "%s", p->id);
    (void)snprintf(j->path, sizeof(j->path), "%s/%s%s", e->cfg.packages_dir,
                   p->id, OTA_PKG_SUFFIX);
    (void)memcpy(j->pubkey, e->cfg.pubkey, sizeof(j->pubkey));
    start_job(e);
    return 0;
}

static void finish_prepare(ota_engine_t *e, int pi) {
    ota_job_t *j = &e->job;
    ota_pkg_info_t *p = &e->pkgs[pi];
    const ota_manifest_t *m = &j->m;
    ota_member_t members[OTA_MAX_MEMBERS];
    ota_app_t *a;
    char err[OTA_MSG_TEXT_MAX], why[OTA_MSG_TEXT_MAX];
    const ota_member_t *man = NULL, *sig = NULL;
    ecu_meta_t meta;
    uint8_t slot;
    int n, rc;

    if (j->read_rc != 0) {
        (void)snprintf(err, sizeof(err), "cannot read package: %s",
                       strerror(-j->read_rc));
        pkg_fail(e, p, find_app(e, p->app), "OTA-0004", err);
        goto out;
    }
    a = find_app(e, (j->vr == OTA_OK) ? m->target_app : p->app);
    if (j->vr != OTA_OK) {
        pkg_fail(e, p, a, verify_code(j->vr), j->err);
        goto out;
    }
    (void)snprintf(p->app, sizeof(p->app), "%s", m->target_app);
    (void)snprintf(p->version, sizeof(p->version), "%s", m->version);
    p->security_version = m->security_version;
    p->health_window_s = m->health_window_s;
    if (strcmp(m->package_id, p->id) != 0) {
        pkg_fail(e, p, a, "OTA-0004",
                 "package_id in manifest does not match the file name");
        goto out;
    }
    if (a == NULL) {
        (void)snprintf(err, sizeof(err),
                       "no application '%s' on this vehicle computer",
                       m->target_app);
        pkg_fail(e, p, NULL, "OTA-0005", err);
        goto out;
    }
    if (a->exec != EXEC_NONE) {
        pkg_fail(e, p, NULL, "OTA-0010",
                 "an update of this application is being executed");
        goto out;
    }
    if (m->security_version < a->rec.security_version) {
        (void)snprintf(err, sizeof(err),
                       "security version %u is lower than installed %u",
                       m->security_version, a->rec.security_version);
        pkg_fail(e, p, a, "OTA-0003", err);
        goto out;
    }
    {
        const char *cur = installed_version(e, a, &meta);
        int cmp = (cur != NULL) ? version_cmp(m->version, cur) : 1;
        if (cmp <= 0) {
            /* Reinstalling the running version would overwrite the fallback
             * slot. */
            if (cmp < 0) {
                (void)snprintf(err, sizeof(err),
                               "version %s is lower than installed %s",
                               m->version, cur);
            } else {
                (void)snprintf(err, sizeof(err),
                               "version %s is already installed", m->version);
            }
            pkg_fail(e, p, a, "OTA-0003", err);
            goto out;
        }
    }
    pkg_set(p, OTA_PHASE_PREPARE, OTA_ST_IN_PROGRESS, 40,
            "checking preconditions");
    if (policy_now(e, a, why, sizeof(why)) != 0) {
        pkg_fail(e, p, a, "OTA-0010", why);
        goto out;
    }

    pkg_set(p, OTA_PHASE_PREPARE, OTA_ST_IN_PROGRESS, 60,
            "installing into inactive slot");
    n = ota_tar_parse(j->buf, j->len, members, OTA_MAX_MEMBERS);
    for (int i = 0; i < n; i++) {
        if (strcmp(members[i].name, "manifest.json") == 0) {
            man = &members[i];
        }
        if (strcmp(members[i].name, "manifest.sig") == 0) {
            sig = &members[i];
        }
    }
    slot = (uint8_t)(a->rec.active_slot ^ 1u);
    stop_slot(e, a, slot);
    rc = ota_slot_install(a->dir, slot, j->files, j->nfiles, man->data,
                          man->size, sig->data, sig->size);
    if (rc != 0) {
        (void)snprintf(err, sizeof(err), "installing slot %c failed: %s",
                       ecu_slot_char(slot), strerror(-rc));
        pkg_fail(e, p, a, "OTA-0006", err);
        goto out;
    }
    /* A previously prepared package of this app is replaced. */
    for (int i = 0; i < e->npkgs; i++) {
        if ((i != pi) && (a->rec.state == (uint8_t)OTA_APP_PREPARED) &&
            (strcmp(e->pkgs[i].id, a->rec.package_id) == 0)) {
            pkg_set(&e->pkgs[i], OTA_PHASE_NONE, OTA_ST_PENDING, 0,
                    "superseded");
        }
    }
    a->rec.state = OTA_APP_PREPARED;
    a->rec.trial_slot = slot;
    (void)snprintf(a->rec.package_id, sizeof(a->rec.package_id), "%s", p->id);
    (void)snprintf(a->rec.slot_version[slot], ECU_VERSION_MAX, "%s",
                   m->version);
    (void)save(e, a);
    pkg_set(p, OTA_PHASE_PREPARE, OTA_ST_COMPLETED, 100, "prepared");
    ota_engine_audit(e, p->id, a->app, "prepared", "OK", NULL, p->version);
    (void)snprintf(p->step, sizeof(p->step), "prepared in slot %c",
                   ecu_slot_char(slot));
    elog(e, OTA_LOG_INFO, "%s: %s v%s verified and installed in slot %c",
         a->app, p->id, m->version, ecu_slot_char(slot));
out:
    free(j->buf);
    j->buf = NULL;
    /* The job is reused from here on. */
    if ((j->op == (int)OTA_OP_AUTOMATED) &&
        (p->status == (uint8_t)OTA_ST_COMPLETED)) {
        /* cppcheck-suppress misra-c2012-17.2 ; Deviation D6: synchronous job
         * path, recurses at most once */
        rc = do_execute(e, pi);
        if (rc != 0) {
            (void)snprintf(err, sizeof(err),
                           "execute after prepare rejected: %s", strerror(-rc));
            pkg_fail(e, p, find_app(e, p->app), "OTA-0010", err);
        }
    }
}

/* A worker busy in its control cycle answers EAGAIN (its request lock is
 * bounded): retry. */
static int freeze_active(ota_engine_t *e, ota_app_t *a) {
    int rc = -EAGAIN;

    for (int i = 0; i < 3 && rc == -EAGAIN; i++) {
        rc = e->p.control(e->p.ctx, a->app, a->rec.active_slot, ECU_CTL_FREEZE);
    }
    return rc;
}

/* Starts re-verifying the installed slot; finish_execute() continues with the
 * result. */
static int do_execute(ota_engine_t *e, int pi) {
    ota_pkg_info_t *p = &e->pkgs[pi];
    ota_app_t *a = find_app(e, p->app);
    ota_job_t *j = &e->job;

    if ((a == NULL) || (a->rec.state != (uint8_t)OTA_APP_PREPARED) ||
        (strcmp(a->rec.package_id, p->id) != 0)) {
        return -ENOEXEC;
    }
    if ((executing_app(e) != NULL) || (e->job_active != 0)) {
        return -EINPROGRESS;
    }
    pkg_set(p, OTA_PHASE_EXECUTE, OTA_ST_IN_PROGRESS, 0,
            "re-verifying installed slot");
    (void)memset(j, 0, sizeof(*j));
    j->kind = OTA_JOB_EXECUTE;
    j->op = OTA_OP_EXECUTE;
    (void)snprintf(j->id, sizeof(j->id), "%s", p->id);
    (void)snprintf(j->path, sizeof(j->path), "%s", a->dir);
    j->slot = a->rec.trial_slot;
    (void)memcpy(j->pubkey, e->cfg.pubkey, sizeof(j->pubkey));
    /* cppcheck-suppress misra-c2012-17.2 ; Deviation D6: synchronous job path,
     * recurses at most once */
    start_job(e);
    return 0;
}

static void finish_execute(ota_engine_t *e, int pi) {
    ota_job_t *j = &e->job;
    ota_pkg_info_t *p = &e->pkgs[pi];
    ota_app_t *a = find_app(e, p->app);
    const ota_manifest_t *m = &j->m;
    ecu_meta_t meta;
    char err[OTA_MSG_TEXT_MAX], dir[600];
    int rc;

    if ((a == NULL) || (a->rec.state != (uint8_t)OTA_APP_PREPARED) ||
        (strcmp(a->rec.package_id, p->id) != 0) ||
        (a->rec.trial_slot != j->slot)) {
        pkg_fail(e, p, a, "OTA-0010",
                 "application state changed during verification");
        return;
    }
    if (executing_app(e) != NULL) {
        /* A self-healing restart began meanwhile; stays PREPARED: may be
         * retried. */
        pkg_fail(e, p, a, "OTA-0010",
                 "another update or a recovery is in progress");
        return;
    }
    if (j->vr != OTA_OK || strcmp(m->package_id, p->id) != 0) {
        (void)snprintf(
            err, sizeof(err), "%s",
            j->vr == OTA_OK ? "slot contains another package" : j->err);
        pkg_fail(e, p, a, j->vr == OTA_E_SIGNATURE ? "OTA-0001" : "OTA-0002",
                 err);
        ota_slot_path(a->dir, a->rec.trial_slot, NULL, dir, sizeof(dir));
        (void)ota_remove_dir(dir);
        a->rec.state = OTA_APP_IDLE;
        (void)save(e, a);
        return;
    }
    pkg_set(p, OTA_PHASE_EXECUTE, OTA_ST_IN_PROGRESS, 5,
            "checking preconditions");
    if (policy_now(e, a, err, sizeof(err)) != 0) {
        pkg_fail(e, p, a, "OTA-0010", err); /* stays PREPARED: may be retried */
        return;
    }

    a->pkg = pi;
    a->window_s = m->health_window_s;
    a->trial_secver = m->security_version;
    (void)snprintf(a->trial_version, sizeof(a->trial_version), "%s",
                   m->version);
    /* Persist before touching anything: a power loss from here on rolls back
     * (§4.6). */
    a->rec.state = OTA_APP_TRIAL;
    a->rec.trial_security_version = m->security_version;
    if ((rc = save(e, a)) != 0) {
        a->rec.state = OTA_APP_PREPARED;
        (void)snprintf(err, sizeof(err), "cannot persist trial state: %s",
                       strerror(-rc));
        pkg_fail(e, p, a, "OTA-0024", err);
        return;
    }
    a->old_pid = e->p.ping(e->p.ctx, a->app, a->rec.active_slot, &meta) == 0
                     ? (int)meta.pid
                     : 0;
    {
        /* Real-time baseline of the running version on this hardware (judged
         * relative to it). */
        ecu_data_t data;
        double misses, cycles;
        a->miss_rate_prev = 0.0;
        if (read_misses(e, a, &data, &misses)) {
            if ((signal_value(&data, "cycles", &cycles) == 0) &&
                (cycles > 0.0)) {
                a->miss_rate_prev = misses / cycles;
            }
        }
        if ((a->rt_have_rate != 0) && (a->rt_rate > a->miss_rate_prev)) {
            a->miss_rate_prev =
                a->rt_rate; /* recent behaviour, not the lifetime average */
        }
    }
    if (a->old_pid > 0) {
        /* Freezing writes the state snapshot the trial version restores from.
         */
        a->resume_pending = 0;
        rc = freeze_active(e, a);
        if (rc != 0) {
            /*
             * Without a fresh snapshot the trial would start from stale state,
             * and writes the running version still accepts would be lost at the
             * commit. Resume in case only the reply was lost (if that fails
             * too, self-healing resumes it once seen frozen); the package stays
             * PREPARED and may be retried.
             */
            a->resume_pending =
                e->p.control(e->p.ctx, a->app, a->rec.active_slot,
                             ECU_CTL_RESUME) != 0;
            a->old_pid = 0;
            a->rec.state = OTA_APP_PREPARED;
            (void)save(e, a);
            (void)snprintf(err, sizeof(err),
                           "running version could not be frozen for the state "
                           "handover: %s",
                           strerror(-rc));
            pkg_fail(e, p, a, "OTA-0010", err);
            return;
        }
    }

    pkg_set(p, OTA_PHASE_EXECUTE, OTA_ST_IN_PROGRESS, 10,
            "starting trial worker");
    rc = start_worker(e, a, a->rec.trial_slot, 1, &a->trial_pid);
    a->exec = EXEC_WAIT_READY;
    a->deadline_ns = now(e) + (uint64_t)e->cfg.ready_timeout_ms * NS_PER_MS;
    if (rc != 0) {
        (void)snprintf(err, sizeof(err), "spawn failed: %s", strerror(-rc));
        a->trial_pid = 0;
        rollback(e, a, "OTA-0024", err);
    }
}

/* Continues a prepare/execute with the result of its verification (engine
 * thread). */
static void finish_job(ota_engine_t *e) {
    int pi = find_pkg(e, e->job.id);

    e->job_active = 0;
    if (pi < 0) {
        /* Cannot happen (scan_packages() keeps it); never leak the buffer. */
        free(e->job.buf);
        e->job.buf = NULL;
        return;
    }
    if (e->job.kind == OTA_JOB_PREPARE) {
        finish_prepare(e, pi);
    } else {
        finish_execute(e, pi);
    }
}

static const char *op_name(int op) {
    const char *name = "invalid";

    if (op == (int)OTA_OP_PREPARE) {
        name = "prepare";
    } else if (op == (int)OTA_OP_EXECUTE) {
        name = "execute";
    } else if (op == (int)OTA_OP_AUTOMATED) {
        name = "automated";
    } else {
        /* invalid */
    }
    return name;
}

static const char *err_name(int rc) {
    const char *name;

    switch (-rc) {
        case ENOENT:
            name = "ENOENT";
            break;
        case EINVAL:
            name = "EINVAL";
            break;
        case EINPROGRESS:
            name = "EINPROGRESS";
            break;
        case ENOEXEC:
            name = "ENOEXEC";
            break;
        case EPERM:
            name = "EPERM";
            break;
        default:
            name = "error";
            break;
    }
    return name;
}

static int action(ota_engine_t *e, const char *id, int op);

/* Audited as "request" (before anything happens), then "rejected" or the
 * outcomes. */
int ota_engine_action_by(ota_engine_t *e, const char *id, int op,
                         const char *client) {
    int pi, rc;

    scan_packages(e);
    pi = find_pkg(e, id);
    ota_engine_audit(e, id, pi >= 0 ? e->pkgs[pi].app : NULL, "request",
                     op_name(op), client, NULL);
    rc = action(e, id, op);
    if (rc != 0) {
        ota_engine_audit(e, id, pi >= 0 ? e->pkgs[pi].app : NULL, "rejected",
                         err_name(rc), client, strerror(-rc));
    }
    return rc;
}

int ota_engine_action(ota_engine_t *e, const char *id, int op) {
    return ota_engine_action_by(e, id, op, "local");
}

static int action(ota_engine_t *e, const char *id, int op) {
    int pi;

    pi = find_pkg(e, id); /* store scanned by ota_engine_action_by() */
    if (pi < 0) {
        return -ENOENT;
    }
    if ((op != (int)OTA_OP_PREPARE) && (op != (int)OTA_OP_EXECUTE) &&
        (op != (int)OTA_OP_AUTOMATED)) {
        return -EINVAL;
    }
    if (e->pkgs[pi].status == (uint8_t)OTA_ST_IN_PROGRESS) {
        return -EINPROGRESS;
    }
    if (e->job_active != 0) {
        return -EINPROGRESS; /* one verification at a time */
    }

    if (op == (int)OTA_OP_EXECUTE) {
        return do_execute(e, pi);
    }
    if (executing_app(e) != NULL) {
        return -EINPROGRESS;
    }
    /* AUTOMATED: finish_prepare() continues with execute. */
    return do_prepare(e, pi, op);
}

/* ------------------------------------------------------------------------ */
/* Queries                                                                   */
/* ------------------------------------------------------------------------ */

static int cmp_ids(const void *x, const void *y) {
    return strcmp((const char *)x, (const char *)y);
}

int ota_engine_list(ota_engine_t *e, char (*ids)[OTA_PKG_ID_MAX], int max) {
    int n = 0;

    scan_packages(e);
    for (int i = 0; i < e->npkgs && n < max; i++) {
        (void)memcpy(ids[n++], e->pkgs[i].id, OTA_PKG_ID_MAX);
    }
    ecu_sort(ids, (size_t)n, OTA_PKG_ID_MAX, cmp_ids);
    return n;
}

int ota_engine_get(ota_engine_t *e, const char *id, ota_pkg_info_t *out) {
    int i;

    scan_packages(e);
    i = find_pkg(e, id);
    if (i < 0) {
        return -ENOENT;
    }
    *out = e->pkgs[i];
    return 0;
}

int ota_engine_app_status(ota_engine_t *e, const char *app,
                          ota_app_status_t *out) {
    ota_app_t *a = find_app(e, app);

    if (a == NULL) {
        return -ENOENT;
    }
    (void)memset(out, 0, sizeof(*out));
    (void)snprintf(out->app, sizeof(out->app), "%s", a->app);
    out->state = a->rec.state;
    out->active_slot = a->rec.active_slot;
    out->trial_slot = a->rec.trial_slot;
    out->criticality = a->cfg.criticality;
    out->security_version = a->rec.security_version;
    (void)snprintf(out->active_version, sizeof(out->active_version), "%s",
                   a->rec.slot_version[a->rec.active_slot]);
    (void)snprintf(out->package_id, sizeof(out->package_id), "%s",
                   a->rec.package_id);
    out->event_seq = a->event_seq;
    (void)memcpy(out->event_code, a->event_code, sizeof(out->event_code));
    (void)memcpy(out->event_name, a->event_name, sizeof(out->event_name));
    (void)memcpy(out->event_detail, a->event_detail, sizeof(out->event_detail));
    out->last_rollback_us = a->last_rollback_us;
    out->commits = a->rec.commits;
    out->rollbacks = a->rec.rollbacks;
    out->restarts = a->restarts;
    out->last_restart_us = a->last_restart_us;
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Initialisation and recovery                                               */
/* ------------------------------------------------------------------------ */

void ota_engine_cfg_defaults(ota_engine_cfg_t *cfg) {
    (void)memset(cfg, 0, sizeof(*cfg));
    cfg->ready_timeout_ms = 3000;
    cfg->hang_ms = 600;
    cfg->max_new_misses = 3;
    cfg->min_miss_episodes = 3;
    cfg->max_mem_growth_kb = 2048;
    cfg->rt_warmup_ms = 500;
    cfg->heal_period_ms = 500;
    cfg->max_restarts = 3;
    cfg->log_scan_period_ms = 500;
}

static int cmp_apps(const void *x, const void *y) {
    return strcmp(((const ota_app_t *)x)->app, ((const ota_app_t *)y)->app);
}

static int load_apps(ota_engine_t *e) {
    DIR *d = opendir(e->cfg.config_dir);
    struct dirent *de;

    if (d == NULL) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * opendir() on failure */
        return -errno;
    }
    while (((de = readdir(d)) != NULL) && (e->napps < OTA_MAX_APPS)) {
        size_t n = strlen(de->d_name);
        ota_app_t *a = &e->apps[e->napps];
        char path[600];
        const char *why;
        int line = 0;
        int rc;

        if ((n < 6u) || (strcmp(&de->d_name[n - 5u], ".conf") != 0)) {
            continue;
        }
        (void)memset(a, 0, sizeof(*a));
        ecu_config_defaults(&a->cfg);
        (void)snprintf(path, sizeof(path), "%s/%s", e->cfg.config_dir,
                       de->d_name);
        rc = ecu_config_load_file(&a->cfg, path, &line);
        if (rc == 0) {
            rc = ecu_config_validate(&a->cfg, &why);
        }
        if ((rc != 0) || (strncmp(de->d_name, a->cfg.app, n - 5u) != 0) ||
            (strlen(a->cfg.app) != (n - 5u))) {
            elog(e, OTA_LOG_WARN, "ignoring invalid app config %s (line %d)",
                 path, line);
            continue;
        }
        (void)memcpy(a->app, a->cfg.app, sizeof(a->app));
        if (a->cfg.uid <= 0) {
            elog(e, OTA_LOG_WARN,
                 "%s: no uid configured: updated workers run with ota-core's "
                 "credentials",
                 a->app);
        }
        e->napps++;
    }
    (void)closedir(d);
    ecu_sort(e->apps, (size_t)e->napps, sizeof(e->apps[0]), cmp_apps);
    return 0;
}

static void recover_app(ota_engine_t *e, ota_app_t *a) {
    char dir[600];
    uint8_t active, recorded_active;
    int rc;

    (void)snprintf(a->dir, sizeof(a->dir), "%s/%s", e->cfg.state_dir, a->app);
    (void)ota_mkdirs(a->dir, OTA_DIR_MODE);
    rc = ota_record_load(a->dir, &a->rec);
    if (rc != 0 && rc != -ENOENT) {
        elog(e, OTA_LOG_WARN,
             "%s: state record unreadable (%s), starting clean", a->app,
             strerror(-rc));
    }
    recorded_active = a->rec.active_slot;
    /* The active pointer is authoritative: it is the only commit point. */
    if (ota_active_load(a->dir, &active) == 0) {
        a->rec.active_slot = active;
    } else {
        (void)ota_active_save(a->dir, a->rec.active_slot);
    }
    a->rec.trial_slot = (uint8_t)(a->rec.active_slot ^ 1u);

    switch (a->rec.state) {
        case OTA_APP_PREPARED:
            elog(e, OTA_LOG_INFO,
                 "%s: discarding package %s prepared before restart", a->app,
                 a->rec.package_id);
            ota_slot_path(a->dir, a->rec.trial_slot, NULL, dir, sizeof(dir));
            (void)ota_remove_dir(dir);
            (void)e->p.control(e->p.ctx, a->app, a->rec.active_slot,
                               ECU_CTL_RESUME); /* in case it was frozen */
            a->rec.state = OTA_APP_IDLE;
            break;
        case OTA_APP_TRIAL:
            if (a->rec.active_slot != recorded_active) {
                /* Restart between the commit point and the record update:
                 * finish the commit. */
                stop_slot(e, a, recorded_active);
                if (a->rec.trial_security_version > a->rec.security_version) {
                    a->rec.security_version = a->rec.trial_security_version;
                }
                a->rec.state = OTA_APP_IDLE;
                a->rec.commits++;
                elog(e, OTA_LOG_INFO,
                     "%s: completing commit of %s interrupted by a restart",
                     a->app, a->rec.package_id);
                ota_engine_audit(e, a->rec.package_id, a->app, "committed",
                                 "OK", NULL, "completed after restart");
            } else {
                stop_slot(e, a, a->rec.trial_slot);
                (void)e->p.proxy_switch(e->p.ctx, a->app, a->rec.active_slot);
                (void)e->p.control(e->p.ctx, a->app, a->rec.active_slot,
                                   ECU_CTL_RESUME);
                a->rec.state = OTA_APP_ROLLED_BACK;
                a->rec.rollbacks++;
                raise_event(e, a, "OTA-0025",
                            "restart during trial: previous version kept");
                ota_engine_audit(e, a->rec.package_id, a->app, "recovered",
                                 "OTA-0025", NULL,
                                 "restart during trial: previous version kept");
            }
            break;
        default:
            break;
    }
    if (a->rec.slot_version[a->rec.active_slot][0] == '\0') {
        (void)snprintf(a->rec.slot_version[a->rec.active_slot], ECU_VERSION_MAX,
                       "factory");
    }
    if (a->rec.security_version < OTA_FACTORY_SECURITY_VERSION) {
        a->rec.security_version = OTA_FACTORY_SECURITY_VERSION;
    }
    (void)save(e, a);
}

static void ensure_running(ota_engine_t *e, ota_app_t *a) {
    ecu_meta_t m;
    int pid;

    if (e->p.ping(e->p.ctx, a->app, a->rec.active_slot, &m) == 0) {
        a->active_pid = (int)m.pid;
    } else if (start_worker(e, a, a->rec.active_slot, 0, &pid) == 0) {
        a->active_pid = pid;
        a->exec =
            EXEC_RECOVER; /* switch the proxy and supervise once it answers */
        a->recover_kind = RECOVER_BOOT;
        a->detected_ns = now(e);
        a->deadline_ns =
            a->detected_ns + ((uint64_t)e->cfg.ready_timeout_ms * NS_PER_MS);
        return;
    } else {
        /* not running and not startable: supervised as is */
    }
    if (e->p.supervise != NULL) {
        (void)e->p.supervise(e->p.ctx, index_of_app(e, a), a->app,
                             a->rec.active_slot);
    }
}

int ota_engine_init(ota_engine_t *e, const ota_engine_cfg_t *cfg,
                    const ota_platform_t *p) {
    int rc;

    (void)memset(e, 0, sizeof(*e));
    e->cfg = *cfg;
    e->p = *p;
    rc = ota_mkdirs(cfg->state_dir, OTA_DIR_MODE);
    if (rc != 0) {
        return rc;
    }
    rc = ota_mkdirs(cfg->packages_dir, OTA_DIR_MODE);
    if (rc != 0) {
        return rc;
    }
    rc = load_apps(e);
    if (rc != 0) {
        return rc;
    }
    if (e->napps == 0) {
        return -ENOENT;
    }
    if (e->p.trust_app != NULL) {
        for (int i = 0; i < e->napps; i++) {
            rc = e->p.trust_app(e->p.ctx, &e->apps[i].cfg);
            if (rc != 0) {
                return rc;
            }
        }
    }
    for (int i = 0; i < e->napps; i++) {
        recover_app(e, &e->apps[i]);
    }
    for (int i = 0; i < e->napps; i++) {
        ensure_running(e, &e->apps[i]);
        elog(e, OTA_LOG_INFO,
             "%s: %s, active slot %c (%s), security version %u", e->apps[i].app,
             ota_app_state_name(e->apps[i].rec.state),
             ecu_slot_char(e->apps[i].rec.active_slot),
             e->apps[i].rec.slot_version[e->apps[i].rec.active_slot],
             e->apps[i].rec.security_version);
    }
    scan_packages(e);
    return 0;
}
