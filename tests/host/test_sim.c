#include "test.h"
#include "ecu_sim.h"

#include <errno.h>

static double get(const ecu_sim_t *s, const char *id) {
    double v = NAN;

    CHECK_EQ_INT(ecu_sim_get(s, id, &v), 0);
    return v;
}

static int set(ecu_sim_t *s, const char *id, double v) {
    ecu_signal_set_t x;

    memset(&x, 0, sizeof(x));
    snprintf(x.id, sizeof(x.id), "%s", id);
    x.value = v;
    return ecu_sim_set(s, &x);
}

static void run(ecu_sim_t *s, double seconds, double dt) {
    for (double t = 0; t < seconds; t += dt) {
        ecu_sim_step(s, dt, 0);
    }
}

static void test_init(void) {
    ecu_sim_t s;

    CHECK_EQ_INT(ecu_sim_init(&s, "unknown"), -ENOENT);
    CHECK_EQ_INT(ecu_sim_init(&s, NULL), -ENOENT);
    CHECK_EQ_INT(ecu_sim_init(&s, "bms"), 0);
    CHECK_EQ_INT(s.data.count, 5);
    CHECK(strcmp(s.data.sig[0].id, "soc_pct") == 0);
    CHECK_EQ_INT(ecu_sim_get(&s, "nope", &(double){0}), -ENOENT);
}

static void test_vcu(void) {
    ecu_sim_t s;

    ecu_sim_init(&s, "vcu");
    CHECK_NEAR(get(&s, "parked"), 1, 0);
    CHECK_EQ_INT(set(&s, "speed_kph", 10), -EACCES);
    CHECK_EQ_INT(set(&s, "gear", 4), -ERANGE);
    CHECK_EQ_INT(set(&s, "gear", 1.5), -ERANGE);
    CHECK_EQ_INT(set(&s, "target_speed_kph", 500), -ERANGE);
    CHECK_EQ_INT(set(&s, "target_speed_kph", 50), 0);
    CHECK_EQ_INT(set(&s, "gear", ECU_GEAR_D), 0);

    run(&s, 10, 0.01);
    CHECK_NEAR(get(&s, "speed_kph"), 50, 1e-6);
    CHECK_NEAR(get(&s, "parked"), 0, 0);

    /* Safety interlocks while moving. */
    CHECK_EQ_INT(set(&s, "gear", ECU_GEAR_P), -EBUSY);
    CHECK_EQ_INT(set(&s, "gear", ECU_GEAR_R), -EBUSY);
    CHECK_EQ_INT(set(&s, "gear", ECU_GEAR_N), 0);

    run(&s, 5, 0.01);
    CHECK_NEAR(get(&s, "speed_kph"), 0, 1e-6);
    CHECK_NEAR(get(&s, "parked"), 0, 0); /* stopped but in N */
    CHECK_EQ_INT(set(&s, "gear", ECU_GEAR_P), 0);
    ecu_sim_step(&s, 0.01, 0);
    CHECK_NEAR(get(&s, "parked"), 1, 0);

    /* Reverse is limited to 10 km/h. */
    CHECK_EQ_INT(set(&s, "gear", ECU_GEAR_R), 0);
    run(&s, 5, 0.01);
    CHECK_NEAR(get(&s, "speed_kph"), 10, 1e-6);
}

static void test_adas(void) {
    ecu_sim_t s;
    double min_d = 1e9, max_d = 0;
    int braked = 0;

    ecu_sim_init(&s, "adas");
    for (int i = 0; i < 4000; i++) {
        double d;
        ecu_sim_step(&s, 0.005, (uint64_t)i);
        d = get(&s, "obstacle_distance_m");
        min_d = fmin(min_d, d);
        max_d = fmax(max_d, d);
        braked |= get(&s, "brake_request") == 1.0;
        CHECK_EQ_INT(get(&s, "brake_request") == 1.0, d < 10.0);
    }
    CHECK(min_d < 10.0 && max_d > 40.0);
    CHECK(braked);
    CHECK_NEAR(get(&s, "cycles"), 4000, 0);

    ecu_sim_record_latency(&s, 200, 1500);
    ecu_sim_record_latency(&s, 2500, 1500);
    ecu_sim_record_latency(&s, 300, 1500);
    CHECK_NEAR(get(&s, "loop_latency_us"), 300, 0);
    CHECK_NEAR(get(&s, "latency_max_us"), 2500, 0);
    CHECK_NEAR(get(&s, "deadline_misses"), 1, 0);

    /* Other models ignore latency samples. */
    ecu_sim_init(&s, "bms");
    ecu_sim_record_latency(&s, 99999, 1);
}

static void test_bms(void) {
    ecu_sim_t s;
    double soc0, e1;

    ecu_sim_init(&s, "bms");
    soc0 = get(&s, "soc_pct");
    run(&s, 60, 0.01);
    e1 = get(&s, "energy_used_wh");
    CHECK(e1 > 0);
    CHECK(get(&s, "soc_pct") < soc0);
    CHECK(get(&s, "pack_voltage_v") > 300 && get(&s, "pack_voltage_v") < 420);
    CHECK_EQ_INT(set(&s, "soc_pct", 15), 0);
    ecu_sim_step(&s, 0.01, 0);
    CHECK_NEAR(get(&s, "pack_voltage_v"), 330 + 0.8 * get(&s, "soc_pct"), 1e-9);
}

static void test_hvac(void) {
    ecu_sim_t s;

    ecu_sim_init(&s, "hvac");
    CHECK_EQ_INT(set(&s, "target_temp_c", 40), -ERANGE);
    CHECK_EQ_INT(set(&s, "target_temp_c", 20), 0);
    ecu_sim_step(&s, 0.05, 0);
    CHECK(get(&s, "fan_level") >= 5);
    CHECK_NEAR(get(&s, "ac_on"), 1, 0);
    run(&s, 300, 0.05);
    CHECK_NEAR(get(&s, "cabin_temp_c"), 20, 0.5);
    CHECK_NEAR(get(&s, "ac_on"), 0, 0);
}

static void test_handover(void) {
    ecu_sim_t v1, v2;
    uint8_t buf[ECU_STATE_PAYLOAD_MAX];
    int n;

    ecu_sim_init(&v1, "bms");
    run(&v1, 30, 0.01);
    n = ecu_sim_export(&v1, buf, sizeof(buf));
    CHECK(n > 0 && n <= ECU_STATE_PAYLOAD_MAX);

    /* v2 continues exactly where v1 stopped. */
    ecu_sim_init(&v2, "bms");
    CHECK_EQ_INT(ecu_sim_import(&v2, buf, (size_t)n, ECU_SIM_LAYOUT_VERSION),
                 5);
    CHECK_NEAR(get(&v2, "soc_pct"), get(&v1, "soc_pct"), 0);
    CHECK_NEAR(get(&v2, "energy_used_wh"), get(&v1, "energy_used_wh"), 0);
    CHECK_NEAR(v2.t, v1.t, 0);
    CHECK_EQ_INT(v2.data.seq, v1.data.seq);
    ecu_sim_step(&v1, 0.01, 0);
    ecu_sim_step(&v2, 0.01, 0);
    CHECK_NEAR(get(&v2, "energy_used_wh"), get(&v1, "energy_used_wh"), 1e-9);

    CHECK_EQ_INT(ecu_sim_export(&v1, buf, 16), -E2BIG);
    n = ecu_sim_export(&v1, buf, sizeof(buf));
    CHECK_EQ_INT(
        ecu_sim_import(&v2, buf, (size_t)n, ECU_SIM_LAYOUT_VERSION + 1),
        -EPROTO);
    CHECK_EQ_INT(
        ecu_sim_import(&v2, buf, (size_t)n - 1, ECU_SIM_LAYOUT_VERSION),
        -EBADMSG);

    /* State of another app is matched by id: nothing restored, no failure. */
    ecu_sim_init(&v2, "hvac");
    CHECK_EQ_INT(ecu_sim_import(&v2, buf, (size_t)n, ECU_SIM_LAYOUT_VERSION),
                 0);
}

static void test_selftest(void) {
    ecu_sim_t s;
    ecu_selftest_t st;

    ecu_sim_init(&s, "hvac");
    ecu_sim_selftest(&s, &st);
    CHECK_EQ_INT(st.result, 0);
    CHECK_EQ_INT(st.checked, 4);

    s.data.sig[1].value = NAN;
    ecu_sim_selftest(&s, &st);
    CHECK_EQ_INT(st.result, ERANGE);
    CHECK(strstr(st.detail, "cabin_temp_c") != NULL);

    /* adas: a stall fails the self test while it is recent, not forever. */
    ecu_sim_init(&s, "adas");
    ecu_sim_step(&s, 0.005, 1000000000ull);
    ecu_sim_record_latency(&s, 2e6, 1500);
    ecu_sim_selftest(&s, &st);
    CHECK_EQ_INT(st.result, ERANGE);
    CHECK(strstr(st.detail, "latency") != NULL);
    ecu_sim_step(&s, 0.005, 10000000000ull);
    ecu_sim_record_latency(&s, 300, 1500);
    ecu_sim_selftest(&s, &st);
    CHECK_EQ_INT(st.result, ERANGE); /* 9 s later: still inside the window */
    ecu_sim_step(&s, 0.005, 11000000000ull);
    ecu_sim_record_latency(&s, 300, 1500);
    ecu_sim_selftest(&s, &st);
    CHECK_EQ_INT(st.result, 0);
    CHECK_NEAR(get(&s, "latency_max_us"), 2e6, 0);
}

int main(void) {
    RUN(test_init);
    RUN(test_vcu);
    RUN(test_adas);
    RUN(test_bms);
    RUN(test_hvac);
    RUN(test_handover);
    RUN(test_selftest);
    return TEST_RESULT();
}
