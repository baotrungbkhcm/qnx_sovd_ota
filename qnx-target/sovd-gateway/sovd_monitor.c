#include "sovd_monitor.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

void sovd_monitor_init(sovd_monitor_t *m) { (void)memset(m, 0, sizeof(*m)); }

static sovd_mon_app_t *mon_app(sovd_monitor_t *m, const char *app) {
    for (int i = 0; i < m->napps; i++) {
        if (strcmp(m->apps[i].app, app) == 0) {
            return &m->apps[i];
        }
    }
    if (m->napps >= SOVD_MAX_APPS) {
        return NULL;
    }
    (void)memset(&m->apps[m->napps], 0, sizeof(m->apps[0]));
    (void)snprintf(m->apps[m->napps].app, ECU_APP_ID_MAX, "%.*s",
                   ECU_APP_ID_MAX - 1, app);
    return &m->apps[m->napps++];
}

static int find_signal(const ecu_data_t *d, const char *id, double *v) {
    for (uint32_t i = 0; i < d->count && i < (uint32_t)ECU_SIGNALS_MAX; i++) {
        if (strncmp(d->sig[i].id, id, ECU_SIGNAL_ID_MAX) == 0) {
            *v = d->sig[i].value;
            return 0;
        }
    }
    return -1;
}

static void check_ota(sovd_mon_app_t *ma, const sovd_backend_t *b,
                      fault_store_t *fs, const char *app, uint64_t now) {
    ota_app_status_t st;

    if (ma == NULL || b->ota_app_status == NULL ||
        b->ota_app_status(b->ctx, app, &st) != 0) {
        return;
    }
    if (st.event_seq != ma->ota_event_seq && st.event_code[0] != '\0') {
        char code[OTA_CODE_MAX + 1], name[OTA_EVENT_NAME_MAX + 1];

        (void)snprintf(code, sizeof(code), "%.*s", OTA_CODE_MAX - 1,
                       st.event_code);
        (void)snprintf(name, sizeof(name), "%.*s", OTA_EVENT_NAME_MAX - 1,
                       st.event_name);
        (void)fs_record_event(fs, app, code, name, 1, now);
    }
    ma->ota_event_seq = st.event_seq;
}

/* Debounced ECU-0003 (see sovd_monitor.h): 1 if the misses in the window are
 * sustained. */
static int deadline_fault(sovd_mon_app_t *ma, const ecu_data_t *data,
                          double misses) {
    double cycles = -1.0, sum_m = 0.0, sum_c = 0.0;
    bool have_cycles = find_signal(data, "cycles", &cycles) == 0;

    if (ma->have_misses == 0 || misses < ma->last_misses ||
        (have_cycles && cycles < ma->last_cycles)) {
        /* First sample, or a restarted worker (counters reset): start a new
         * window. */
        (void)memset(ma->win_misses, 0, sizeof(ma->win_misses));
        (void)memset(ma->win_cycles, 0, sizeof(ma->win_cycles));
    } else {
        ma->win_pos = (ma->win_pos + 1) % DEADLINE_WINDOW;
        ma->win_misses[ma->win_pos] = misses - ma->last_misses;
        ma->win_cycles[ma->win_pos] = (have_cycles && ma->last_cycles >= 0.0)
                                          ? cycles - ma->last_cycles
                                          : 0.0;
    }
    ma->last_misses = misses;
    ma->last_cycles = have_cycles ? cycles : -1.0;
    ma->have_misses = 1;
    for (int i = 0; i < DEADLINE_WINDOW; i++) {
        sum_m += ma->win_misses[i];
        sum_c += ma->win_cycles[i];
    }
    if (sum_m < (double)DEADLINE_MIN_MISSES) {
        return 0;
    }
    /* Without a cycle counter the absolute count decides. */
    return (!have_cycles ||
            sum_m * 1000.0 >= sum_c * (double)DEADLINE_MIN_PERMILLE)
               ? 1
               : 0;
}

static void check_app(sovd_monitor_t *m, const sovd_backend_t *b,
                      fault_store_t *fs, const char *app, uint64_t now) {
    ecu_meta_t meta;
    ecu_selftest_t st;
    ecu_data_t data;
    sovd_mon_app_t *ma = mon_app(m, app);
    int rc;
    double misses;

    check_ota(ma, b, fs, app, now);
    rc = b->get_meta(b->ctx, app, &meta);
    if (rc == -ENOENT) {
        return; /* proxy disappeared between listing and check */
    }
    (void)fs_report(fs, app, FAULT_NOT_RESPONDING, "Application not responding",
                    1, (rc != 0) ? 1 : 0, now);
    if (rc != 0) {
        return;
    }

    if (b->selftest(b->ctx, app, &st) == 0) {
        (void)fs_report(fs, app, FAULT_SELFTEST_FAILED, "Self test failed", 2,
                        (st.result != 0) ? 1 : 0, now);
    }

    if (ma != NULL && b->get_data(b->ctx, app, &data) == 0 &&
        find_signal(&data, "deadline_misses", &misses) == 0) {
        (void)fs_report(fs, app, FAULT_DEADLINE_MISSED,
                        "Real-time deadline missed", 2,
                        deadline_fault(ma, &data, misses), now);
    }
}

void sovd_monitor_tick(sovd_monitor_t *m, const sovd_backend_t *b,
                       fault_store_t *fs, uint64_t now_ns) {
    char ids[SOVD_MAX_APPS][ECU_APP_ID_MAX];
    int n = b->list_apps(b->ctx, ids, SOVD_MAX_APPS);

    for (int i = 0; i < n; i++) {
        check_app(m, b, fs, ids[i], now_ns);
    }
}
