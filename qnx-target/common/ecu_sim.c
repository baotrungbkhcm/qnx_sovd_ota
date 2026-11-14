#include "ecu_sim.h"
#include "ecu_proto.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum { MODEL_VCU, MODEL_ADAS, MODEL_BMS, MODEL_HVAC };

/* Battery drain is accelerated so that changes are visible during a 3 minute
 * demo. */
#define BMS_CAPACITY_WH 60000.0
#define BMS_DEMO_SPEEDUP 20.0

typedef struct {
    const char *id;
    const char *unit;
    double init;
    double min;
    double max;
    int writable;
} sig_def_t;

typedef struct {
    const char *app;
    int model;
    const sig_def_t *sigs;
    unsigned count;
} model_def_t;

/* Signal order is fixed per model; the S_* indices below rely on it. */
static const sig_def_t vcu_sigs[] = {
    {"gear", "", ECU_GEAR_P, 0, 3, 1},
    {"target_speed_kph", "km/h", 0, 0, 130, 1},
    {"speed_kph", "km/h", 0, 0, 200, 0},
    {"parked", "", 1, 0, 1, 0},
};
enum { V_GEAR, V_TARGET, V_SPEED, V_PARKED };

static const sig_def_t adas_sigs[] = {
    {"obstacle_distance_m", "m", 50, 0, 200, 0},
    {"brake_request", "", 0, 0, 1, 0},
    {"loop_latency_us", "us", 0, 0, 1e6, 0},
    {"latency_max_us", "us", 0, 0, 1e6, 0},
    {"deadline_misses", "", 0, 0, 1e15, 0},
    {"cycles", "", 0, 0, 1e15, 0},
};
enum { A_DIST, A_BRAKE, A_LAT, A_LATMAX, A_MISSES, A_CYCLES };

static const sig_def_t bms_sigs[] = {
    {"soc_pct", "%", 80, 0, 100, 1},
    {"pack_voltage_v", "V", 394, 300, 420, 0},
    {"current_a", "A", 0, -200, 400, 0},
    {"cell_temp_c", "C", 25, -40, 80, 0},
    {"energy_used_wh", "Wh", 0, 0, 1e9, 0},
};
enum { B_SOC, B_VOLT, B_CURR, B_TEMP, B_ENERGY };

static const sig_def_t hvac_sigs[] = {
    {"target_temp_c", "C", 22, 16, 30, 1},
    {"cabin_temp_c", "C", 30, -20, 60, 0},
    {"fan_level", "", 0, 0, 5, 0},
    {"ac_on", "", 0, 0, 1, 0},
};
enum { H_TARGET, H_CABIN, H_FAN, H_AC };

#define N(a) (unsigned)(sizeof(a) / sizeof((a)[0]))

static const model_def_t models[] = {
    {"vcu", MODEL_VCU, vcu_sigs, N(vcu_sigs)},
    {"adas", MODEL_ADAS, adas_sigs, N(adas_sigs)},
    {"bms", MODEL_BMS, bms_sigs, N(bms_sigs)},
    {"hvac", MODEL_HVAC, hvac_sigs, N(hvac_sigs)},
};

#define V(i) (sim->data.sig[(i)].value)

static double clamp(double v, double lo, double hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static double approach(double cur, double target, double up_rate,
                       double down_rate, double dt) {
    if (cur < target) {
        cur += up_rate * dt;
        return cur > target ? target : cur;
    }
    cur -= down_rate * dt;
    return cur < target ? target : cur;
}

static int find_signal(const ecu_sim_t *sim, const char *id) {
    for (uint32_t i = 0; i < sim->data.count; i++) {
        if (strncmp(sim->data.sig[i].id, id, ECU_SIGNAL_ID_MAX) == 0) {
            return (int)i;
        }
    }
    return -1;
}

int ecu_sim_init(ecu_sim_t *sim, const char *app) {
    const model_def_t *m = NULL;

    for (unsigned i = 0; i < N(models); i++) {
        if (app != NULL && strcmp(models[i].app, app) == 0) {
            m = &models[i];
        }
    }
    if (m == NULL) {
        return -ENOENT;
    }
    (void)memset(sim, 0, sizeof(*sim));
    (void)snprintf(sim->app, sizeof(sim->app), "%s", app);
    sim->model = m->model;
    sim->data.count = m->count;
    for (unsigned i = 0; i < m->count; i++) {
        ecu_signal_t *s = &sim->data.sig[i];
        (void)snprintf(s->id, sizeof(s->id), "%s", m->sigs[i].id);
        (void)snprintf(s->unit, sizeof(s->unit), "%s", m->sigs[i].unit);
        s->value = m->sigs[i].init;
        s->writable = (uint8_t)m->sigs[i].writable;
        sim->range[i].min = m->sigs[i].min;
        sim->range[i].max = m->sigs[i].max;
    }
    return 0;
}

static void step_vcu(ecu_sim_t *sim, double dt) {
    double target;

    switch ((int)V(V_GEAR)) {
        case ECU_GEAR_D:
            target = V(V_TARGET);
            break;
        case ECU_GEAR_R:
            target = fmin(V(V_TARGET), 10.0);
            break;
        default:
            target = 0.0;
            break;
    }
    V(V_SPEED) = approach(V(V_SPEED), target, 10.0, 15.0, dt);
    V(V_PARKED) =
        ((int)V(V_GEAR) == (int)ECU_GEAR_P && V(V_SPEED) < 0.1) ? 1.0 : 0.0;
}

static void step_adas(ecu_sim_t *sim, double dt) {
    (void)dt;
    V(A_DIST) = 5.0 + 45.0 * (0.5 + 0.5 * sin(0.4 * sim->t));
    V(A_BRAKE) = V(A_DIST) < 10.0 ? 1.0 : 0.0;
    V(A_CYCLES) += 1.0;
}

static void step_bms(ecu_sim_t *sim, double dt) {
    double wh;

    V(B_CURR) = 40.0 + 25.0 * sin(0.2 * sim->t);
    wh = V(B_CURR) * V(B_VOLT) * dt / 3600.0 * BMS_DEMO_SPEEDUP;
    V(B_ENERGY) += wh;
    V(B_SOC) = clamp(V(B_SOC) - wh / BMS_CAPACITY_WH * 100.0, 0.0, 100.0);
    V(B_VOLT) = 330.0 + 0.8 * V(B_SOC);
    V(B_TEMP) += ((25.0 + 0.1 * V(B_CURR)) - V(B_TEMP)) * dt / 30.0;
}

static void step_hvac(ecu_sim_t *sim, double dt) {
    double diff = V(H_TARGET) - V(H_CABIN);

    V(H_FAN) = clamp(round(fabs(diff)), 0.0, 5.0);
    V(H_CABIN) += diff * dt * (0.02 + 0.02 * V(H_FAN));
    V(H_AC) = V(H_CABIN) > V(H_TARGET) + 0.5 ? 1.0 : 0.0;
}

void ecu_sim_step(ecu_sim_t *sim, double dt_s, uint64_t now_ns) {
    if (dt_s <= 0.0) {
        return;
    }
    sim->now_ns = now_ns;
    sim->t += dt_s;
    switch (sim->model) {
        case MODEL_VCU:
            step_vcu(sim, dt_s);
            break;
        case MODEL_ADAS:
            step_adas(sim, dt_s);
            break;
        case MODEL_BMS:
            step_bms(sim, dt_s);
            break;
        case MODEL_HVAC:
            step_hvac(sim, dt_s);
            break;
        default:
            break;
    }
    sim->data.seq++;
    sim->data.timestamp_ns = now_ns;
}

static int vcu_gear_change_allowed(const ecu_sim_t *sim, int to) {
    int from = (int)V(V_GEAR);

    if (to == from || V(V_SPEED) < 1.0) {
        return 1;
    }
    /* While moving: no Park, and no direct D <-> R reversal. */
    if (to == (int)ECU_GEAR_P) {
        return 0;
    }
    if ((from == (int)ECU_GEAR_D && to == (int)ECU_GEAR_R) ||
        (from == (int)ECU_GEAR_R && to == (int)ECU_GEAR_D)) {
        return 0;
    }
    return 1;
}

int ecu_sim_set(ecu_sim_t *sim, const ecu_signal_set_t *set) {
    int i = find_signal(sim, set->id);

    if (i < 0) {
        return -ENOENT;
    }
    if (sim->data.sig[i].writable == 0u) {
        return -EACCES;
    }
    if (isfinite(set->value) == 0 || set->value < sim->range[i].min ||
        set->value > sim->range[i].max) {
        return -ERANGE;
    }
    if (sim->model == MODEL_VCU && i == V_GEAR) {
        if (set->value != floor(set->value)) {
            return -ERANGE;
        }
        if (vcu_gear_change_allowed(sim, (int)set->value) == 0) {
            return -EBUSY;
        }
    }
    sim->data.sig[i].value = set->value;
    return 0;
}

int ecu_sim_get(const ecu_sim_t *sim, const char *id, double *value) {
    int i = find_signal(sim, id);

    if (i < 0) {
        return -ENOENT;
    }
    *value = sim->data.sig[i].value;
    return 0;
}

void ecu_sim_record_latency(ecu_sim_t *sim, double latency_us,
                            double budget_us) {
    if (sim->model != MODEL_ADAS) {
        return;
    }
    V(A_LAT) = latency_us;
    if (latency_us > V(A_LATMAX)) {
        V(A_LATMAX) = latency_us;
    }
    {
        uint64_t sec = (sim->now_ns / 1000000000ULL) + 1u;
        unsigned b = (unsigned)(sec % (uint64_t)ECU_SIM_LAT_WINDOW_S);

        if (sim->lat_sec[b] != sec) {
            sim->lat_sec[b] = sec;
            sim->lat_max[b] = 0.0;
        }
        if (latency_us > sim->lat_max[b]) {
            sim->lat_max[b] = latency_us;
        }
    }
    if (latency_us > budget_us) {
        V(A_MISSES) += 1.0;
    }
}

typedef struct {
    char id[ECU_SIGNAL_ID_MAX];
    double value;
} persist_item_t;

typedef struct {
    uint32_t count;
    uint32_t reserved;
    double t;
    uint64_t seq;
    persist_item_t item[ECU_SIGNALS_MAX];
} persist_v1_t;

int ecu_sim_export(const ecu_sim_t *sim, void *buf, size_t max) {
    persist_v1_t p;

    if (max < sizeof(p)) {
        return -E2BIG;
    }
    (void)memset(&p, 0, sizeof(p));
    p.count = sim->data.count;
    p.t = sim->t;
    p.seq = sim->data.seq;
    for (uint32_t i = 0; i < sim->data.count; i++) {
        (void)memcpy(p.item[i].id, sim->data.sig[i].id, ECU_SIGNAL_ID_MAX);
        p.item[i].value = sim->data.sig[i].value;
    }
    (void)memcpy(buf, &p, sizeof(p));
    return (int)sizeof(p);
}

int ecu_sim_import(ecu_sim_t *sim, const void *buf, size_t len,
                   uint16_t layout_version) {
    persist_v1_t p;
    int restored = 0;

    if (layout_version != (uint16_t)ECU_SIM_LAYOUT_VERSION) {
        return -EPROTO;
    }
    if (len != sizeof(p)) {
        return -EBADMSG;
    }
    (void)memcpy(&p, buf, sizeof(p));
    if (p.count > (uint32_t)ECU_SIGNALS_MAX || isfinite(p.t) == 0 ||
        p.t < 0.0) {
        return -EBADMSG;
    }
    for (uint32_t k = 0; k < p.count; k++) {
        char id[ECU_SIGNAL_ID_MAX + 1];
        int i;

        (void)memcpy(id, p.item[k].id, ECU_SIGNAL_ID_MAX);
        id[ECU_SIGNAL_ID_MAX] = '\0';
        i = find_signal(sim, id);
        if (i < 0) {
            continue; /* signal dropped in this version */
        }
        if (isfinite(p.item[k].value) == 0) {
            return -EBADMSG;
        }
        sim->data.sig[i].value =
            clamp(p.item[k].value, sim->range[i].min, sim->range[i].max);
        restored++;
    }
    sim->t = p.t;
    sim->data.seq = p.seq;
    return restored;
}

static double recent_latency_max(const ecu_sim_t *sim) {
    uint64_t sec = (sim->now_ns / 1000000000ULL) + 1u;
    double m = 0.0;

    for (unsigned b = 0; b < (unsigned)ECU_SIM_LAT_WINDOW_S; b++) {
        if (sim->lat_sec[b] != 0u &&
            (sim->lat_sec[b] + (uint64_t)ECU_SIM_LAT_WINDOW_S) > sec &&
            sim->lat_max[b] > m) {
            m = sim->lat_max[b];
        }
    }
    return m;
}

void ecu_sim_selftest(const ecu_sim_t *sim, ecu_selftest_t *out) {
    (void)memset(out, 0, sizeof(*out));
    for (uint32_t i = 0; i < sim->data.count; i++) {
        const ecu_signal_t *s = &sim->data.sig[i];
        double v = s->value;

        if (sim->model == MODEL_ADAS && i == A_LATMAX) {
            v = recent_latency_max(sim);
        }
        out->checked++;
        if (isfinite(v) == 0 || v < sim->range[i].min ||
            v > sim->range[i].max) {
            out->result = ERANGE;
            (void)snprintf(out->detail, sizeof(out->detail),
                           "%s out of range: %g", s->id, v);
            return;
        }
    }
    (void)snprintf(out->detail, sizeof(out->detail), "ok");
}
