/*
 * Periodic health monitor of the gateway: turns observations made through the
 * backend into entries of the fault store, and records OTA events reported by
 * ota-core (OTA-xxxx, DESIGN.md §5.3) as stored faults of the affected app.
 */
#ifndef SOVD_MONITOR_H
#define SOVD_MONITOR_H

#include "fault_store.h"
#include "sovd_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FAULT_NOT_RESPONDING "ECU-0001"
#define FAULT_SELFTEST_FAILED "ECU-0002"
#define FAULT_DEADLINE_MISSED "ECU-0003"

/*
 * ECU-0003 is debounced over a sliding window of monitor ticks: present only if
 * the window holds at least DEADLINE_MIN_MISSES new misses and they are at
 * least DEADLINE_MIN_PERMILLE of the cycles run in it. A single stall of the
 * platform (a VM whose vCPU the host deschedules for 10..20 ms) costs a few
 * cycles and is not a fault of the function; a function that keeps missing is.
 * The raw counter stays visible as the data item deadline_misses.
 */
#define DEADLINE_WINDOW 10 /* monitor ticks: 5 s at the default 500 ms */
#define DEADLINE_MIN_MISSES 5
#define DEADLINE_MIN_PERMILLE 10 /* 1 % of the cycles in the window */

typedef struct {
    char app[ECU_APP_ID_MAX];
    int have_misses;
    double last_misses;
    double last_cycles; /* < 0: the app reports no cycle counter */
    double win_misses[DEADLINE_WINDOW];
    double win_cycles[DEADLINE_WINDOW];
    int win_pos;
    uint32_t ota_event_seq; /* last OTA event recorded as fault */
} sovd_mon_app_t;

typedef struct {
    int napps;
    sovd_mon_app_t apps[SOVD_MAX_APPS];
} sovd_monitor_t;

void sovd_monitor_init(sovd_monitor_t *m);
void sovd_monitor_tick(sovd_monitor_t *m, const sovd_backend_t *b,
                       fault_store_t *fs, uint64_t now_ns);

#ifdef __cplusplus
}
#endif

#endif /* SOVD_MONITOR_H */
