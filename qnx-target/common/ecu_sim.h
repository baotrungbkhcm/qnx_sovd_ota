/* Portable simulation models of the vehicle functions hosted on the HPC. */
#ifndef ECU_SIM_H
#define ECU_SIM_H

#include "ecu_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ECU_SIM_LAYOUT_VERSION 1

typedef struct {
    double min;
    double max;
} ecu_range_t;

/* The self test judges the loop latency of the last ECU_SIM_LAT_WINDOW_S
 * seconds only, so one old stall does not fail it forever; latency_max_us
 * itself stays the lifetime maximum. */
#define ECU_SIM_LAT_WINDOW_S 10

typedef struct {
    char app[ECU_APP_ID_MAX];
    int model;
    double t; /* simulated time, seconds */
    ecu_data_t data;
    ecu_range_t range[ECU_SIGNALS_MAX];
    uint64_t now_ns; /* monotonic time of the last step */
    uint64_t lat_sec[ECU_SIM_LAT_WINDOW_S]; /* second + 1 of each bucket, 0 =
                                               empty */
    double lat_max[ECU_SIM_LAT_WINDOW_S];
} ecu_sim_t;

/* Returns 0 or -ENOENT if no model exists for app. */
int ecu_sim_init(ecu_sim_t *sim, const char *app);
void ecu_sim_step(ecu_sim_t *sim, double dt_s, uint64_t now_ns);

/* Returns 0, -ENOENT (unknown id), -EACCES (read-only), -ERANGE, -EBUSY
 * (rejected in current state). */
int ecu_sim_set(ecu_sim_t *sim, const ecu_signal_set_t *set);
int ecu_sim_get(const ecu_sim_t *sim, const char *id, double *value);

/* adas: feed one measured loop latency (taken at the time of the last
 * ecu_sim_step()); counts a deadline miss above budget_us. */
void ecu_sim_record_latency(ecu_sim_t *sim, double latency_us,
                            double budget_us);

/* Persistent state for handover: values matched by signal id, so layouts can
 * evolve. */
int ecu_sim_export(const ecu_sim_t *sim, void *buf, size_t max);
int ecu_sim_import(ecu_sim_t *sim, const void *buf, size_t len,
                   uint16_t layout_version);

void ecu_sim_selftest(const ecu_sim_t *sim, ecu_selftest_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ECU_SIM_H */
