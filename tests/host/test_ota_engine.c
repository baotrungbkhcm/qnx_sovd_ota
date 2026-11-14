#include "test.h"
#include "ecu_proto.h"
#include "fleet_sim.h"
#include "monocypher-ed25519.h"
#include "ota_engine.h"

#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define MS 1000000ull

static uint64_t g_now = 1000 * MS;
static fleet_t *g_fleet;
static ota_engine_t g_e;
static ota_platform_t g_p;
static ota_engine_cfg_t g_cfg;
static uint8_t g_sk[64];
static char g_root[64];
static int g_logs_verbose;

static uint64_t clk(void *ctx) {
    (void)ctx;
    return g_now;
}
static int g_spawn_uid[4]; /* uid handed to the platform per app (vcu, adas,
                              bms, hvac) */
static int p_spawn(void *c, const ecu_config_t *app, uint8_t s, int t,
                   const char *exe, const char *conf, int *pid) {
    static const char *const apps[] = {"vcu", "adas", "bms", "hvac"};

    (void)c;
    (void)conf;
    for (int i = 0; i < 4; i++) {
        if (strcmp(app->app, apps[i]) == 0) g_spawn_uid[i] = app->uid;
    }
    return fleet_spawn(g_fleet, app->app, s, t, exe, pid);
}
static int p_kill(void *c, int pid, int f) {
    (void)c;
    return fleet_kill(g_fleet, pid, f);
}
static int p_poll(void *c, int pid, int *s, int *code) {
    (void)c;
    return fleet_poll_exit(g_fleet, pid, s, code);
}
static int g_trusted_uid[4] = {
    -1, -1, -1, -1}; /* trust_app per app (vcu, adas, bms, hvac) */
static int app_index(const char *a) {
    static const char *const apps[] = {"vcu", "adas", "bms", "hvac"};

    for (int i = 0; i < 4; i++) {
        if (strcmp(a, apps[i]) == 0) return i;
    }
    return -1;
}
static int p_trust(void *c, const ecu_config_t *a) {
    (void)c;
    if (app_index(a->app) >= 0) g_trusted_uid[app_index(a->app)] = a->uid;
    return 0;
}
static int p_ping(void *c, const char *a, uint8_t s, ecu_meta_t *m) {
    (void)c;
    CHECK(app_index(a) >= 0 &&
          g_trusted_uid[app_index(a)] > 0); /* registered before any message */
    return fleet_ping(g_fleet, a, s, m);
}
/* FREEZE fault injection: busy worker (EAGAIN, not delivered) or reply lost
 * (applied, ETIMEDOUT). */
static int g_freeze_busy, g_freeze_reply_lost, g_resume_lost;
static int p_control(void *c, const char *a, uint8_t s, uint16_t op) {
    (void)c;
    if (op == ECU_CTL_FREEZE && g_freeze_busy > 0) {
        g_freeze_busy--;
        return -EAGAIN;
    }
    if (op == ECU_CTL_FREEZE && g_freeze_reply_lost > 0) {
        g_freeze_reply_lost--;
        fleet_control(g_fleet, a, s, op);
        return -ETIMEDOUT;
    }
    if (op == ECU_CTL_RESUME && g_resume_lost > 0) {
        g_resume_lost--;
        return -ETIMEDOUT; /* e.g. the timed-out FREEZE still blocks this
                              worker's connection */
    }
    return fleet_control(g_fleet, a, s, op);
}
static int p_switch(void *c, const char *a, uint8_t s) {
    (void)c;
    return fleet_proxy_switch(g_fleet, a, s);
}
static int p_data(void *c, const char *a, ecu_data_t *d) {
    (void)c;
    return fleet_data(g_fleet, a, d);
}
static int p_self(void *c, const char *a, ecu_selftest_t *st) {
    (void)c;
    return fleet_selftest(g_fleet, a, st);
}
static int p_mem(void *c, int pid, uint64_t *b) {
    (void)c;
    return fleet_proc_mem(g_fleet, pid, b);
}
static int g_log_scans;
static int p_logscan(void *c, const char *a, uint8_t s, int pid, uint64_t since,
                     ota_log_scan_t *o) {
    (void)c;
    (void)pid;
    g_log_scans++;
    return fleet_log_scan(g_fleet, a, s, since, o);
}
static int g_supervised;
static int p_supervise(void *c, int idx, const char *a, uint8_t s) {
    (void)c;
    (void)idx;
    (void)a;
    (void)s;
    g_supervised++;
    return 0;
}
static void p_log(void *c, int lvl, const char *msg) {
    (void)c;
    if (g_logs_verbose) fprintf(stderr, "      [%d] %s\n", lvl, msg);
}

static void boot(void) { CHECK_EQ_INT(ota_engine_init(&g_e, &g_cfg, &g_p), 0); }

static void run_ms(uint64_t ms) {
    for (uint64_t t = 0; t < ms; t += 100) {
        g_now += 100 * MS;
        ota_engine_tick(&g_e);
    }
}

/* Signed package <id>.vpkg in the package store; key 0 = trusted key, 1 =
 * foreign key. */
static void make_pkg(const char *id, const char *app, const char *version,
                     uint32_t secver, const char *worker, uint32_t window,
                     int foreign_key) {
    ota_manifest_t m;
    ota_member_t mem[3];
    sbuf_t man, tar;
    uint8_t sig[64], sk[64], pk[32], seed[32];
    char sighex[130], path[512];

    memset(&m, 0, sizeof(m));
    snprintf(m.package_id, sizeof(m.package_id), "%s", id);
    snprintf(m.target_app, sizeof(m.target_app), "%s", app);
    snprintf(m.version, sizeof(m.version), "%s", version);
    m.security_version = secver;
    m.health_window_s = window;
    m.nfiles = 1;
    strcpy(m.files[0].name, "ecu-worker");
    m.files[0].mode = 0755;
    crypto_sha512(m.files[0].sha512, (const uint8_t *)worker, strlen(worker));
    sb_init(&man, 0);
    ota_manifest_write(&m, &man);
    if (foreign_key) {
        memset(seed, 99, sizeof(seed));
        crypto_ed25519_key_pair(sk, pk, seed);
        crypto_ed25519_sign(sig, sk, (const uint8_t *)man.data, man.len);
    } else {
        crypto_ed25519_sign(sig, g_sk, (const uint8_t *)man.data, man.len);
    }
    ota_hex_encode(sig, 64, sighex);
    memset(mem, 0, sizeof(mem));
    strcpy(mem[0].name, "manifest.json");
    mem[0].data = (const uint8_t *)man.data;
    mem[0].size = man.len;
    mem[0].mode = 0644;
    strcpy(mem[1].name, "manifest.sig");
    mem[1].data = (const uint8_t *)sighex;
    mem[1].size = 128;
    mem[1].mode = 0644;
    strcpy(mem[2].name, "payload/ecu-worker");
    mem[2].data = (const uint8_t *)worker;
    mem[2].size = strlen(worker);
    mem[2].mode = 0755;
    sb_init(&tar, 0);
    ota_tar_write(&tar, mem, 3);
    snprintf(path, sizeof(path), "%s/%s.vpkg", g_cfg.packages_dir, id);
    CHECK_EQ_INT(ota_atomic_write(path, tar.data, tar.len, 0644), 0);
    sb_free(&tar);
    sb_free(&man);
}

static ota_pkg_info_t pkg(const char *id) {
    ota_pkg_info_t p;

    memset(&p, 0, sizeof(p));
    CHECK_EQ_INT(ota_engine_get(&g_e, id, &p), 0);
    return p;
}

static ota_app_status_t app(const char *name) {
    ota_app_status_t s;

    memset(&s, 0, sizeof(s));
    CHECK_EQ_INT(ota_engine_app_status(&g_e, name, &s), 0);
    return s;
}

static double sig(const char *a, const char *id) {
    ecu_data_t d;

    if (fleet_data(g_fleet, a, &d) != 0) return NAN;
    for (uint32_t i = 0; i < d.count; i++) {
        if (!strcmp(d.sig[i].id, id)) return d.sig[i].value;
    }
    return NAN;
}

static int set(const char *a, const char *id, double v) {
    ecu_signal_set_t s;

    memset(&s, 0, sizeof(s));
    snprintf(s.id, sizeof(s.id), "%s", id);
    s.value = v;
    return fleet_set(g_fleet, a, &s);
}

static void drive(void) {
    CHECK_EQ_INT(set("vcu", "target_speed_kph", 50), 0);
    CHECK_EQ_INT(set("vcu", "gear", ECU_GEAR_D), 0);
    run_ms(2000);
    CHECK(sig("vcu", "speed_kph") > 10);
}

static void park(void) {
    set("vcu", "gear", ECU_GEAR_N);
    run_ms(6000);
    CHECK_EQ_INT(set("vcu", "gear", ECU_GEAR_P), 0);
    run_ms(100);
    CHECK_NEAR(sig("vcu", "parked"), 1, 0);
}

static int proxy_slot(const char *a) {
    ecu_proxy_status_t ps;

    fleet_proxy_status(g_fleet, a, &ps);
    return ps.active_slot;
}

/* Wait until the package leaves inProgress (or timeout). */
static ota_pkg_info_t wait_done(const char *id, uint64_t max_ms) {
    for (uint64_t t = 0; t < max_ms; t += 100) {
        if (pkg(id).status != OTA_ST_IN_PROGRESS) break;
        run_ms(100);
    }
    return pkg(id);
}

/* ------------------------------------------------------------------------ */

static void test_boot_starts_workers(void) {
    ecu_meta_t m;

    boot();
    CHECK_EQ_INT(g_e.napps, 4);
    CHECK_EQ_INT(g_trusted_uid[app_index("bms")],
                 1103); /* trusted config handed to the platform */
    CHECK_EQ_INT(fleet_ping(g_fleet, "bms", ECU_SLOT_A, &m), 0);
    CHECK_EQ_INT(fleet_ping(g_fleet, "bms", ECU_SLOT_B, &m), -ENOENT);
    CHECK_EQ_INT(app("bms").state, OTA_APP_IDLE);
    CHECK(strcmp(app("bms").active_version, "factory") == 0);
    run_ms(500);
    CHECK(sig("bms", "energy_used_wh") > 0);
}

static void test_comfort_update_while_driving(void) {
    double cabin;
    ota_pkg_info_t p;
    char ids[OTA_MAX_PKGS][OTA_PKG_ID_MAX];

    drive();
    make_pkg("hvac-1.1.0", "hvac", "1.1.0", 1, "ECU_SIM_VERSION=1.1.0\n", 2, 0);
    CHECK_EQ_INT(ota_engine_list(&g_e, ids, OTA_MAX_PKGS), 1);
    CHECK(strcmp(pkg("hvac-1.1.0").app, "hvac") ==
          0); /* metadata from manifest */
    CHECK_EQ_INT(pkg("hvac-1.1.0").status, OTA_ST_PENDING);

    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.1.0", OTA_OP_EXECUTE),
                 -ENOEXEC); /* not prepared */
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.1.0", OTA_OP_PREPARE), 0);
    p = pkg("hvac-1.1.0");
    CHECK(p.phase == OTA_PHASE_PREPARE && p.status == OTA_ST_COMPLETED);
    CHECK_EQ_INT(app("hvac").state, OTA_APP_PREPARED);
    CHECK_EQ_INT(app("hvac").trial_slot, ECU_SLOT_B);

    cabin = sig("hvac", "cabin_temp_c");
    g_spawn_uid[3] = -1;
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.1.0", OTA_OP_EXECUTE), 0);
    CHECK_EQ_INT(g_spawn_uid[3],
                 1104); /* trial gets the uid of the trusted config */
    CHECK_EQ_INT(app("hvac").state, OTA_APP_TRIAL);
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.1.0", OTA_OP_EXECUTE),
                 -EINPROGRESS);
    run_ms(300);
    CHECK_EQ_INT(proxy_slot("hvac"), ECU_SLOT_B); /* trial serving */
    CHECK_EQ_INT(pkg("hvac-1.1.0").status, OTA_ST_IN_PROGRESS);
    /* State handed over: cabin temperature continues from the old value. */
    CHECK_NEAR(sig("hvac", "cabin_temp_c"), cabin, 1.0);

    p = wait_done("hvac-1.1.0", 5000);
    CHECK_EQ_INT(p.status, OTA_ST_COMPLETED);
    CHECK_EQ_INT(p.phase, OTA_PHASE_EXECUTE);
    CHECK_EQ_INT(app("hvac").state, OTA_APP_IDLE);
    CHECK_EQ_INT(app("hvac").active_slot, ECU_SLOT_B);
    CHECK(strcmp(app("hvac").active_version, "1.1.0") == 0);
    CHECK_EQ_INT(app("hvac").security_version, 1);
    CHECK_EQ_INT(app("hvac").commits, 1);
    {
        ecu_meta_t m;
        CHECK_EQ_INT(fleet_ping(g_fleet, "hvac", ECU_SLOT_A, &m),
                     -ENOENT); /* old version stopped */
        CHECK_EQ_INT(fleet_ping(g_fleet, "hvac", ECU_SLOT_B, &m), 0);
        CHECK(m.role == ECU_ROLE_ACTIVE && strcmp(m.version, "1.1.0") == 0);
    }
    {
        /* Audit trail, newest first: committed <- request(execute) <- rejected
         * <- request(execute) ... */
        static const char *const want[][2] = {
            {"committed", "OK"},     {"rejected", "EINPROGRESS"},
            {"request", "execute"},  {"request", "execute"},
            {"prepared", "OK"},      {"request", "prepare"},
            {"rejected", "ENOEXEC"}, {"request", "execute"},
        };
        ota_audit_rec_t r[OTA_AUDIT_MAX];
        char path[128], line[512];
        int n = ota_engine_audit_get(&g_e, r, OTA_AUDIT_MAX), lines = 0;
        FILE *f;

        CHECK_EQ_INT(n, 8);
        for (int i = 0; i < n && i < 8; i++) {
            CHECK(strcmp(r[i].event, want[i][0]) == 0 &&
                  strcmp(r[i].result, want[i][1]) == 0);
            CHECK(strcmp(r[i].pkg, "hvac-1.1.0") == 0 &&
                  strcmp(r[i].app, "hvac") == 0);
        }
        CHECK(strcmp(r[2].client, "local") == 0);
        snprintf(path, sizeof(path), "%s/ota/audit.log", g_root);
        f = fopen(path, "r");
        CHECK(f != NULL);
        while (f && fgets(line, sizeof(line), f)) {
            lines++;
            CHECK(strncmp(line, "{\"time\":\"20", 11) == 0 &&
                  strstr(line, "\"pkg\":\"hvac-1.1.0\"") != NULL);
        }
        if (f) fclose(f);
        CHECK_EQ_INT(lines, 8);
    }
}

static void test_safety_update_needs_parking(void) {
    double energy;

    CHECK(sig("vcu", "speed_kph") > 10);
    make_pkg("bms-2.0.0", "bms", "2.0.0", 1, "ECU_SIM_VERSION=2.0.0\n", 2, 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "bms-2.0.0", OTA_OP_PREPARE), 0);
    CHECK_EQ_INT(pkg("bms-2.0.0").status, OTA_ST_FAILED);
    CHECK(strcmp(pkg("bms-2.0.0").vendor_code, "OTA-0010") == 0);
    CHECK(strcmp(pkg("bms-2.0.0").error_code, "precondition-not-fulfilled") ==
          0);
    CHECK(strcmp(app("bms").event_code, "OTA-0010") == 0);
    CHECK_EQ_INT(app("bms").state, OTA_APP_IDLE);

    park();
    CHECK_EQ_INT(ota_engine_action(&g_e, "bms-2.0.0", OTA_OP_AUTOMATED), 0);
    CHECK_EQ_INT(app("bms").state, OTA_APP_TRIAL);
    run_ms(300);
    energy = sig("bms", "energy_used_wh");
    CHECK(energy > 1000); /* continued from the frozen v1 state, not from 0 */
    CHECK_EQ_INT(wait_done("bms-2.0.0", 5000).status, OTA_ST_COMPLETED);
    CHECK_EQ_INT(app("bms").active_slot, ECU_SLOT_B);
    CHECK(sig("bms", "energy_used_wh") >= energy);
}

static void test_low_soc_blocks_bms(void) {
    make_pkg("bms-2.0.1", "bms", "2.0.1", 1, "ECU_SIM_VERSION=2.0.1\n", 2, 0);
    CHECK_EQ_INT(set("bms", "soc_pct", 15), 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "bms-2.0.1", OTA_OP_PREPARE), 0);
    CHECK_EQ_INT(pkg("bms-2.0.1").status, OTA_ST_FAILED);
    CHECK(strstr(pkg("bms-2.0.1").message, "state of charge") != NULL);
    CHECK_EQ_INT(set("bms", "soc_pct", 80), 0);
}

static void rollback_case(const char *id, const char *inject,
                          const char *code) {
    char worker[128];
    ota_pkg_info_t p;
    ota_app_status_t s;
    uint32_t rollbacks = app("adas").rollbacks;
    uint8_t slot = app("adas").active_slot;
    double bms_seq;
    ecu_meta_t m;

    snprintf(worker, sizeof(worker),
             "ECU_SIM_VERSION=9.%s\nECU_SIM_INJECT=%s\nECU_SIM_INJECT_AFTER_MS="
             "800\n",
             inject, inject);
    make_pkg(id, "adas", "9.9", 1, worker, 5, 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, id, OTA_OP_AUTOMATED), 0);
    bms_seq = sig("bms", "energy_used_wh");
    p = wait_done(id, 8000);
    s = app("adas");
    if (p.status != OTA_ST_FAILED)
        fprintf(stderr, "    %s: status %d step %s\n", id, p.status, p.step);
    CHECK_EQ_INT(p.status, OTA_ST_FAILED);
    CHECK(strcmp(p.vendor_code, code) == 0);
    CHECK(strcmp(s.event_code, code) == 0);
    CHECK_EQ_INT(s.state, OTA_APP_ROLLED_BACK);
    CHECK_EQ_INT(s.active_slot, slot);
    CHECK_EQ_INT(s.rollbacks, rollbacks + 1);
    CHECK_EQ_INT(proxy_slot("adas"), slot);
    CHECK_EQ_INT(fleet_ping(g_fleet, "adas", slot, &m), 0);
    CHECK(!m.frozen && m.role == ECU_ROLE_ACTIVE); /* old version resumed */
    CHECK(fleet_ping(g_fleet, "adas", (uint8_t)(slot ^ 1u), &m) !=
          0); /* faulty version gone */
    /* Fault isolation: the battery manager kept running throughout. */
    CHECK(sig("bms", "energy_used_wh") > bms_seq);
    /* Service is back: data through the proxy works. */
    CHECK(!isnan(sig("adas", "cycles")));
}

static void test_rollbacks(void) {
    rollback_case("adas-segv", "segv", "OTA-0020");
    CHECK(app("adas").last_rollback_us < 1000000);
    rollback_case("adas-hang", "hang", "OTA-0021");
    rollback_case("adas-latency", "latency", "OTA-0022");
    CHECK(strstr(pkg("adas-latency").message, "deadline") != NULL);
}

/* Emulated target (no KVM): even the old version misses deadlines; judged
 * relative to it. */
static void test_platform_jitter(void) {
    fleet_set_jitter(g_fleet, 40);
    run_ms(2000); /* the running version builds its baseline */
    make_pkg("adas-9.5", "adas", "9.5", 1, "ECU_SIM_VERSION=9.5\n", 2, 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "adas-9.5", OTA_OP_AUTOMATED), 0);
    CHECK_EQ_INT(wait_done("adas-9.5", 8000).status, OTA_ST_COMPLETED);
    rollback_case("adas-latency-j", "latency", "OTA-0022");
    fleet_set_jitter(g_fleet, 0);
    {
        char cmd[256];
        snprintf(
            cmd, sizeof(cmd),
            "rm -f %s/packages/adas-9.5.vpkg %s/packages/adas-latency-j.vpkg",
            g_root, g_root);
        CHECK_EQ_INT(system(cmd), 0); /* the package store holds 16 packages */
    }
}

/* A new process misses deadlines while it starts up (page faults, ...): not a
 * regression. */
static void test_startup_transient(void) {
    run_ms(1000); /* recovery after the power loss above */
    make_pkg("adas-9.7.1", "adas", "9.7.1", 1,
             "ECU_SIM_VERSION=9.7.1\nECU_SIM_STARTUP_MISS_MS=300\n", 2, 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "adas-9.7.1", OTA_OP_AUTOMATED), 0);
    CHECK_EQ_INT(wait_done("adas-9.7.1", 8000).status, OTA_ST_COMPLETED);
    {
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "rm -f %s/packages/adas-9.7.1.vpkg", g_root);
        CHECK_EQ_INT(system(cmd), 0); /* the package store holds 16 packages */
    }
}

/* One burst of misses (the VM was descheduled for a moment): not a regression.
 */
static void test_platform_stall(void) {
    run_ms(1000); /* recovery after the power loss above */
    make_pkg("adas-9.7", "adas", "9.7", 1,
             "ECU_SIM_VERSION=9.7\nECU_SIM_BURST_AT_MS=1500\n", 2, 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "adas-9.7", OTA_OP_AUTOMATED), 0);
    CHECK_EQ_INT(wait_done("adas-9.7", 8000).status, OTA_ST_COMPLETED);
    {
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "rm -f %s/packages/adas-9.7.vpkg", g_root);
        CHECK_EQ_INT(system(cmd), 0); /* the package store holds 16 packages */
    }
}

static void test_vehicle_moves_during_trial(void) {
    make_pkg("vcu-1.1", "vcu", "1.1", 1, "ECU_SIM_VERSION=1.1\n", 5, 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "vcu-1.1", OTA_OP_AUTOMATED), 0);
    run_ms(1000);
    CHECK_EQ_INT(pkg("vcu-1.1").status, OTA_ST_IN_PROGRESS);
    CHECK_EQ_INT(set("vcu", "gear", ECU_GEAR_D),
                 0); /* driver engages D during trial */
    CHECK_EQ_INT(set("vcu", "target_speed_kph", 30), 0);
    CHECK_EQ_INT(wait_done("vcu-1.1", 5000).status, OTA_ST_FAILED);
    CHECK(strcmp(pkg("vcu-1.1").vendor_code, "OTA-0011") == 0);
    CHECK_EQ_INT(app("vcu").active_slot, ECU_SLOT_A);
    park();
}

static void test_security_rejections(void) {
    char path[512];
    FILE *f;

    /* Foreign signing key. */
    make_pkg("hvac-evil", "hvac", "6.6.6", 9, "ECU_SIM_VERSION=6.6.6\n", 2, 1);
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-evil", OTA_OP_PREPARE), 0);
    CHECK(strcmp(pkg("hvac-evil").vendor_code, "OTA-0001") == 0);
    CHECK(strcmp(pkg("hvac-evil").error_code, "invalid-signature") == 0);

    /* Downgrade: hvac is at security version 1 after the first test. */
    make_pkg("hvac-old", "hvac", "0.9", 0, "ECU_SIM_VERSION=0.9\n", 2, 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-old", OTA_OP_PREPARE), 0);
    CHECK(strcmp(pkg("hvac-old").vendor_code, "OTA-0003") == 0);

    /* Newer security version but older than the committed 1.1.0. */
    make_pkg("hvac-1.0.10", "hvac", "1.0.10", 5, "ECU_SIM_VERSION=1.0.10\n", 2,
             0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.0.10", OTA_OP_PREPARE), 0);
    CHECK(strcmp(pkg("hvac-1.0.10").vendor_code, "OTA-0003") == 0);
    CHECK(strstr(pkg("hvac-1.0.10").message,
                 "version 1.0.10 is lower than installed 1.1.0") != NULL);

    /* Same version as the committed one: would only overwrite the fallback
     * slot. */
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.1.0", OTA_OP_AUTOMATED), 0);
    CHECK(strcmp(pkg("hvac-1.1.0").vendor_code, "OTA-0003") == 0);
    CHECK(strstr(pkg("hvac-1.1.0").message,
                 "version 1.1.0 is already installed") != NULL);
    CHECK_EQ_INT(app("hvac").state, OTA_APP_IDLE);

    /* Never updated: the factory image already has a security baseline. */
    CHECK_EQ_INT(app("vcu").security_version, OTA_FACTORY_SECURITY_VERSION);
    make_pkg("vcu-2.0-old", "vcu", "2.0", 0, "ECU_SIM_VERSION=2.0\n", 2, 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "vcu-2.0-old", OTA_OP_PREPARE), 0);
    CHECK(strcmp(pkg("vcu-2.0-old").vendor_code, "OTA-0003") == 0);
    /* Older than the factory worker's own version (1.0.0-sim). */
    make_pkg("vcu-0.5", "vcu", "0.5", 1, "ECU_SIM_VERSION=0.5\n", 2, 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "vcu-0.5", OTA_OP_PREPARE), 0);
    CHECK(strcmp(pkg("vcu-0.5").vendor_code, "OTA-0003") == 0);
    {
        char cmd[320];
        snprintf(cmd, sizeof(cmd),
                 "rm -f %s/packages/hvac-1.0.10.vpkg "
                 "%s/packages/vcu-2.0-old.vpkg %s/packages/vcu-0.5.vpkg",
                 g_root, g_root, g_root);
        CHECK_EQ_INT(system(cmd), 0); /* the package store holds 16 packages */
    }

    /* Payload tampered in the store after signing. */
    make_pkg("hvac-tamper", "hvac", "1.2", 1, "ECU_SIM_VERSION=1.2\n", 2, 0);
    snprintf(path, sizeof(path), "%s/hvac-tamper.vpkg", g_cfg.packages_dir);
    {
        uint8_t *buf;
        size_t len;
        CHECK_EQ_INT(ota_read_file(path, &buf, &len, 1 << 20), 0);
        char *p = memmem(buf, len, "VERSION=1.2", 11);
        CHECK(p != NULL);
        if (p) p[8] = '7';
        ota_atomic_write(path, buf, len, 0644);
        free(buf);
    }
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-tamper", OTA_OP_PREPARE), 0);
    CHECK(strcmp(pkg("hvac-tamper").vendor_code, "OTA-0002") == 0);

    /* Package for an app that does not exist. */
    make_pkg("radio-1", "radio", "1", 1, "x", 2, 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "radio-1", OTA_OP_PREPARE), 0);
    CHECK(strcmp(pkg("radio-1").vendor_code, "OTA-0005") == 0);

    /* Installed slot tampered between prepare and execute. */
    make_pkg("hvac-1.3", "hvac", "1.3", 1, "ECU_SIM_VERSION=1.3\n", 2, 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.3", OTA_OP_PREPARE), 0);
    CHECK_EQ_INT(pkg("hvac-1.3").status, OTA_ST_COMPLETED);
    snprintf(path, sizeof(path), "%s/hvac/A/ecu-worker",
             g_cfg.state_dir); /* B is active now */
    f = fopen(path, "a");
    CHECK(f != NULL);
    if (f) {
        fputs("ECU_SIM_INJECT=segv\n", f);
        fclose(f);
    }
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.3", OTA_OP_EXECUTE), 0);
    CHECK(strcmp(pkg("hvac-1.3").vendor_code, "OTA-0002") == 0);
    CHECK_EQ_INT(app("hvac").state, OTA_APP_IDLE);
    CHECK_EQ_INT(app("hvac").active_slot, ECU_SLOT_B);

    CHECK_EQ_INT(ota_engine_action(&g_e, "nope", OTA_OP_PREPARE), -ENOENT);
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.3", 99), -EINVAL);
}

static void test_memory_leak_and_malicious(void) {
    ecu_meta_t m;
    int bms_pid;

    rollback_case("adas-leak", "leak", "OTA-0022");
    CHECK(strstr(pkg("adas-leak").message, "memory grew") != NULL);

    CHECK_EQ_INT(fleet_ping(g_fleet, "bms", app("bms").active_slot, &m), 0);
    bms_pid = (int)m.pid;
    rollback_case("adas-evil", "malicious", "SEC-0001");
    CHECK(strstr(pkg("adas-evil").message, "denied") != NULL);
    CHECK(strcmp(pkg("adas-evil").error_code, "insufficient-access-rights") ==
          0);
    /* The attack did not reach the battery manager. */
    CHECK_EQ_INT(fleet_ping(g_fleet, "bms", app("bms").active_slot, &m), 0);
    CHECK_EQ_INT((int)m.pid, bms_pid);
}

static void test_ham_notifications(void) {
    int supervised = g_supervised;
    int adas = 0; /* apps are sorted: adas, bms, hvac, vcu */

    make_pkg("adas-9.8", "adas", "9.8", 1, "ECU_SIM_VERSION=9.8\n", 5, 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "adas-9.8", OTA_OP_AUTOMATED), 0);
    run_ms(300);
    CHECK_EQ_INT(pkg("adas-9.8").status, OTA_ST_IN_PROGRESS);
    CHECK(g_supervised > supervised); /* trial registered with HAM */
    ota_engine_notify(&g_e, adas, app("adas").active_slot,
                      OTA_HAM_HEARTBEAT); /* frozen standby: ignored */
    CHECK_EQ_INT(pkg("adas-9.8").status, OTA_ST_IN_PROGRESS);
    ota_engine_notify(&g_e, adas, app("adas").trial_slot, OTA_HAM_HEARTBEAT);
    CHECK_EQ_INT(pkg("adas-9.8").status, OTA_ST_FAILED);
    CHECK(strcmp(pkg("adas-9.8").vendor_code, "OTA-0021") == 0);
    CHECK(strstr(pkg("adas-9.8").message, "HAM") != NULL);
    ota_engine_notify(&g_e, 99, 0, OTA_HAM_DEATH); /* invalid index ignored */
}

static void test_self_healing(void) {
    ota_app_status_t s;
    ecu_meta_t m;
    int pid;

    /* Committed hvac version crashes: restarted from its committed slot. */
    s = app("hvac");
    CHECK_EQ_INT(fleet_ping(g_fleet, "hvac", s.active_slot, &m), 0);
    pid = (int)m.pid;
    CHECK_EQ_INT(fleet_kill(g_fleet, pid, 1), 0);
    CHECK(isnan(sig("hvac", "cabin_temp_c"))); /* service down */
    run_ms(1000);
    s = app("hvac");
    CHECK(strcmp(s.event_code, "OTA-0026") == 0);
    CHECK_EQ_INT(s.restarts, 1);
    CHECK_EQ_INT(fleet_ping(g_fleet, "hvac", s.active_slot, &m), 0);
    CHECK((int)m.pid != pid && strcmp(m.version, "1.1.0") == 0);
    CHECK(!isnan(
        sig("hvac", "cabin_temp_c"))); /* service back through the proxy */

    /* Committed version deadlocks: killed and restarted. */
    pid = (int)m.pid;
    CHECK_EQ_INT(fleet_debug_hang(g_fleet, "hvac", s.active_slot), 0);
    run_ms(2000);
    s = app("hvac");
    CHECK(strcmp(s.event_code, "OTA-0027") == 0);
    CHECK_EQ_INT(s.restarts, 2);
    CHECK_EQ_INT(fleet_ping(g_fleet, "hvac", s.active_slot, &m), 0);
    CHECK((int)m.pid != pid);

    /* Crash loop: third restart allowed, then give up. */
    fleet_kill(g_fleet, (int)m.pid, 1);
    run_ms(1000);
    CHECK_EQ_INT(app("hvac").restarts, 3);
    CHECK_EQ_INT(fleet_ping(g_fleet, "hvac", s.active_slot, &m), 0);
    fleet_kill(g_fleet, (int)m.pid, 1);
    run_ms(1000);
    s = app("hvac");
    CHECK(strcmp(s.event_code, "OTA-0028") == 0);
    CHECK_EQ_INT(s.restarts, 3);
    CHECK(fleet_ping(g_fleet, "hvac", s.active_slot, &m) != 0);
    /* Other apps unaffected. */
    CHECK(!isnan(sig("bms", "soc_pct")));
}

static void test_restart_recovery(void) {
    fleet_t *old = g_fleet;
    ecu_meta_t m;

    /* Restart of ota-core in the middle of a trial (workers keep running). */
    make_pkg("bms-3.0", "bms", "3.0", 2, "ECU_SIM_VERSION=3.0\n", 30, 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "bms-3.0", OTA_OP_AUTOMATED), 0);
    run_ms(500);
    CHECK_EQ_INT(proxy_slot("bms"),
                 ECU_SLOT_A); /* trial in slot A (B active) */
    boot();
    CHECK_EQ_INT(app("bms").state, OTA_APP_ROLLED_BACK);
    CHECK(strcmp(app("bms").event_code, "OTA-0025") == 0);
    CHECK_EQ_INT(app("bms").active_slot, ECU_SLOT_B);
    CHECK_EQ_INT(proxy_slot("bms"), ECU_SLOT_B);
    CHECK_EQ_INT(fleet_ping(g_fleet, "bms", ECU_SLOT_A, &m), -ENOENT);
    CHECK_EQ_INT(fleet_ping(g_fleet, "bms", ECU_SLOT_B, &m), 0);
    CHECK(!m.frozen);

    /* Restart between the commit point (active pointer) and the record update.
     */
    {
        char dir[128];

        snprintf(dir, sizeof(dir), "rm -f %s/packages/*.vpkg",
                 g_root); /* store holds 16 packages */
        CHECK_EQ_INT(system(dir), 0);
        run_ms(500); /* recovery after the boot above */
        make_pkg("bms-3.1", "bms", "3.1", 3, "ECU_SIM_VERSION=3.1\n", 30, 0);
        CHECK_EQ_INT(ota_engine_action(&g_e, "bms-3.1", OTA_OP_AUTOMATED), 0);
        run_ms(500);
        CHECK_EQ_INT(app("bms").state, OTA_APP_TRIAL);
        CHECK_EQ_INT(proxy_slot("bms"), ECU_SLOT_A);
        snprintf(dir, sizeof(dir), "%s/ota/bms", g_root);
        CHECK_EQ_INT(ota_active_save(dir, ECU_SLOT_A), 0);
        boot();
        CHECK_EQ_INT(app("bms").state,
                     OTA_APP_IDLE); /* completed, not rolled back */
        CHECK_EQ_INT(app("bms").active_slot, ECU_SLOT_A);
        CHECK_EQ_INT(app("bms").security_version,
                     3); /* anti-rollback counter not lost */
        CHECK_EQ_INT(fleet_ping(g_fleet, "bms", ECU_SLOT_A, &m), 0);
        CHECK(strcmp(m.version, "3.1") == 0);
        CHECK_EQ_INT(fleet_ping(g_fleet, "bms", ECU_SLOT_B, &m), -ENOENT);
        CHECK_EQ_INT(proxy_slot("bms"), ECU_SLOT_A);
    }

    /* Power loss: new fleet (nothing running), committed slots survive. */
    g_fleet = fleet_create(ECU_CONFIG_DIR, clk, NULL);
    boot();
    CHECK_EQ_INT(app("hvac").active_slot, ECU_SLOT_B);
    CHECK(strcmp(app("hvac").active_version, "1.1.0") == 0);
    CHECK_EQ_INT(app("hvac").security_version, 1);
    CHECK_EQ_INT(fleet_ping(g_fleet, "hvac", ECU_SLOT_B, &m), 0);
    CHECK(strcmp(m.version, "1.1.0") ==
          0); /* started from the committed slot */
    CHECK_EQ_INT(fleet_ping(g_fleet, "adas", ECU_SLOT_B, &m), 0);
    CHECK(strcmp(m.version, "9.5") == 0); /* committed under platform jitter */
    CHECK_EQ_INT(fleet_ping(g_fleet, "vcu", ECU_SLOT_A, &m), 0);
    CHECK(strcmp(m.version, "1.0.0-sim") ==
          0); /* never updated: factory worker */
    fleet_destroy(old);
}

static void test_freeze_failure(void) {
    uint8_t active = app("hvac").active_slot;
    ota_pkg_info_t p;
    ecu_meta_t m;

    make_pkg("hvac-1.2.0", "hvac", "1.2.0", 1, "ECU_SIM_VERSION=1.2.0\n", 1, 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.2.0", OTA_OP_PREPARE), 0);
    CHECK_EQ_INT(app("hvac").state, OTA_APP_PREPARED);

    /* Running version stays busy: no snapshot, so no trial; the package may be
     * retried. */
    g_freeze_busy = 10;
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.2.0", OTA_OP_EXECUTE), 0);
    CHECK_EQ_INT(g_freeze_busy, 7); /* three attempts */
    p = pkg("hvac-1.2.0");
    CHECK_EQ_INT(p.status, OTA_ST_FAILED);
    CHECK(strcmp(p.vendor_code, "OTA-0010") == 0);
    CHECK_EQ_INT(app("hvac").state, OTA_APP_PREPARED);
    CHECK_EQ_INT(fleet_ping(g_fleet, "hvac", active ^ 1, &m), -ENOENT);
    g_freeze_busy = 0;

    /* Freeze applied but its reply lost: execution stops and the running
     * version serves again. */
    g_freeze_reply_lost = 1;
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.2.0", OTA_OP_EXECUTE), 0);
    CHECK_EQ_INT(pkg("hvac-1.2.0").status, OTA_ST_FAILED);
    CHECK_EQ_INT(fleet_ping(g_fleet, "hvac", active, &m), 0);
    CHECK(!m.frozen);
    CHECK_EQ_INT(fleet_ping(g_fleet, "hvac", active ^ 1, &m), -ENOENT);

    /* ... and if the immediate resume is lost too, self-healing resumes it once
     * seen frozen. */
    g_freeze_reply_lost = 1;
    g_resume_lost = 1;
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.2.0", OTA_OP_EXECUTE), 0);
    CHECK_EQ_INT(fleet_ping(g_fleet, "hvac", active, &m), 0);
    CHECK(m.frozen);
    run_ms(1000);
    CHECK_EQ_INT(fleet_ping(g_fleet, "hvac", active, &m), 0);
    CHECK(!m.frozen);

    /* Frozen by hand (ecuctl, manual hot swap): not ota-core's freeze, left
     * alone. */
    CHECK_EQ_INT(fleet_control(g_fleet, "hvac", active, ECU_CTL_FREEZE), 0);
    run_ms(1000);
    CHECK_EQ_INT(fleet_ping(g_fleet, "hvac", active, &m), 0);
    CHECK(m.frozen);
    CHECK_EQ_INT(fleet_control(g_fleet, "hvac", active, ECU_CTL_RESUME), 0);

    /* One busy answer is retried: the update goes through. */
    g_freeze_busy = 1;
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.2.0", OTA_OP_EXECUTE), 0);
    CHECK_EQ_INT(g_freeze_busy, 0);
    p = wait_done("hvac-1.2.0", 5000);
    CHECK_EQ_INT(p.status, OTA_ST_COMPLETED);
    CHECK(strcmp(app("hvac").active_version, "1.2.0") == 0);
}

/* run_async that holds the job until the test runs it: verification "in the
 * background". */
static void (*g_deferred_fn)(void *);
static void *g_deferred_arg;
static int p_defer(void *c, void (*fn)(void *), void *arg) {
    (void)c;
    g_deferred_fn = fn;
    g_deferred_arg = arg;
    return 0;
}
static void run_deferred(void) {
    void (*fn)(void *) = g_deferred_fn;

    g_deferred_fn = NULL;
    CHECK(fn != NULL);
    if (fn != NULL) fn(g_deferred_arg);
}

static void test_background_verification(void) {
    uint8_t active = app("hvac").active_slot;
    ota_pkg_info_t p;
    ecu_meta_t m;
    uint32_t restarts;

    g_e.p.run_async = p_defer;
    make_pkg("hvac-1.3.0", "hvac", "1.3.0", 1, "ECU_SIM_VERSION=1.3.0\n", 1, 0);
    make_pkg("bms-9.0", "bms", "9.0", 9, "ECU_SIM_VERSION=9.0\n", 1, 0);

    /* Accepted at once; the package is verified off the engine thread. */
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.3.0", OTA_OP_AUTOMATED), 0);
    p = pkg("hvac-1.3.0");
    CHECK(p.status == OTA_ST_IN_PROGRESS &&
          strcmp(p.step, "verifying package") == 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "bms-9.0", OTA_OP_PREPARE),
                 -EINPROGRESS); /* one at a time */

    /* Meanwhile the engine keeps supervising: a crashed worker is restarted. */
    restarts = app("bms").restarts;
    CHECK_EQ_INT(fleet_ping(g_fleet, "bms", app("bms").active_slot, &m), 0);
    CHECK_EQ_INT(fleet_kill(g_fleet, (int)m.pid, 1), 0);
    run_ms(1000);
    CHECK_EQ_INT(app("bms").restarts, restarts + 1);
    CHECK_EQ_INT(pkg("hvac-1.3.0").status, OTA_ST_IN_PROGRESS);

    /* Verified: installed on the next tick, then the slot is re-verified in the
     * background. */
    run_deferred();
    run_ms(100);
    CHECK_EQ_INT(app("hvac").state, OTA_APP_PREPARED);
    p = pkg("hvac-1.3.0");
    CHECK(p.phase == OTA_PHASE_EXECUTE && p.status == OTA_ST_IN_PROGRESS);
    CHECK(strcmp(p.step, "re-verifying installed slot") == 0);
    CHECK_EQ_INT(fleet_ping(g_fleet, "hvac", active ^ 1, &m),
                 -ENOENT); /* trial not started yet */

    run_deferred();
    p = wait_done("hvac-1.3.0", 5000);
    CHECK_EQ_INT(p.status, OTA_ST_COMPLETED);
    CHECK_EQ_INT(app("hvac").active_slot, active ^ 1);
    CHECK(strcmp(app("hvac").active_version, "1.3.0") == 0);
    g_e.p.run_async = NULL;
}

static void test_trial_checks(void) {
    ota_app_t *hvac = NULL;
    ota_pkg_info_t p;

    for (int i = 0; i < g_e.napps; i++) {
        if (strcmp(g_e.apps[i].app, "hvac") == 0) hvac = &g_e.apps[i];
    }
    CHECK(hvac != NULL);
    if (hvac == NULL) return;

    /* The trial log is parsed every log_scan_period_ms, not on every 100 ms
     * tick. */
    make_pkg("hvac-1.4.0", "hvac", "1.4.0", 1, "ECU_SIM_VERSION=1.4.0\n", 2, 0);
    g_log_scans = 0;
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.4.0", OTA_OP_AUTOMATED), 0);
    p = wait_done("hvac-1.4.0", 5000);
    CHECK_EQ_INT(p.status, OTA_ST_COMPLETED);
    CHECK(g_log_scans >= 2 && g_log_scans <= 2000 / 500 + 2);

    /* A comfort app with a state-of-charge condition: re-checked during the
     * trial too. */
    make_pkg("hvac-1.5.0", "hvac", "1.5.0", 1, "ECU_SIM_VERSION=1.5.0\n", 5, 0);
    CHECK_EQ_INT(ota_engine_action(&g_e, "hvac-1.5.0", OTA_OP_AUTOMATED), 0);
    run_ms(500);
    CHECK_EQ_INT(pkg("hvac-1.5.0").status, OTA_ST_IN_PROGRESS);
    hvac->cfg.ota_min_soc_pct = 101; /* battery below the condition */
    run_ms(300);
    hvac->cfg.ota_min_soc_pct = 0;
    p = pkg("hvac-1.5.0");
    CHECK_EQ_INT(p.status, OTA_ST_FAILED);
    CHECK(strcmp(p.vendor_code, "OTA-0011") == 0);
    CHECK(strcmp(app("hvac").active_version, "1.4.0") == 0);
}

/* A package file replaced under the same name is described anew. */
static void test_package_replaced(void) {
    make_pkg("vcu-7.0", "vcu", "7.0", 1, "ECU_SIM_VERSION=7.0\n", 1, 0);
    CHECK(strcmp(pkg("vcu-7.0").version, "7.0") == 0);
    make_pkg("vcu-7.0", "vcu", "7.1", 1, "ECU_SIM_VERSION=7.1\n", 1, 0);
    CHECK(strcmp(pkg("vcu-7.0").version, "7.1") == 0);
    CHECK_EQ_INT(pkg("vcu-7.0").status, OTA_ST_PENDING);
}

int main(void) {
    uint8_t seed[32], pk[32];
    char cmd[128];

    g_logs_verbose = getenv("OTA_TEST_VERBOSE") != NULL;
    memset(seed, 1, sizeof(seed));
    crypto_ed25519_key_pair(g_sk, pk, seed);
    snprintf(g_root, sizeof(g_root), "/tmp/ota_engine_%d", (int)getpid());
    ota_engine_cfg_defaults(&g_cfg);
    snprintf(g_cfg.packages_dir, sizeof(g_cfg.packages_dir), "%s/packages",
             g_root);
    snprintf(g_cfg.state_dir, sizeof(g_cfg.state_dir), "%s/ota", g_root);
    snprintf(g_cfg.config_dir, sizeof(g_cfg.config_dir), "%s", ECU_CONFIG_DIR);
    snprintf(g_cfg.factory_exe, sizeof(g_cfg.factory_exe), "%s/bin/ecu-worker",
             g_root);
    memcpy(g_cfg.pubkey, pk, 32);
    g_p = (ota_platform_t){.now_ns = clk,
                           .spawn = p_spawn,
                           .kill = p_kill,
                           .poll_exit = p_poll,
                           .ping = p_ping,
                           .control = p_control,
                           .proxy_switch = p_switch,
                           .read_data = p_data,
                           .selftest = p_self,
                           .log = p_log,
                           .proc_mem = p_mem,
                           .log_scan = p_logscan,
                           .supervise = p_supervise,
                           .trust_app = p_trust};
    g_fleet = fleet_create(ECU_CONFIG_DIR, clk, NULL);
    CHECK(g_fleet != NULL);

    RUN(test_boot_starts_workers);
    RUN(test_comfort_update_while_driving);
    RUN(test_safety_update_needs_parking);
    RUN(test_low_soc_blocks_bms);
    RUN(test_rollbacks);
    RUN(test_platform_jitter);
    RUN(test_vehicle_moves_during_trial);
    RUN(test_security_rejections);
    RUN(test_memory_leak_and_malicious);
    RUN(test_ham_notifications);
    RUN(test_self_healing);
    RUN(test_restart_recovery);
    RUN(test_platform_stall);
    RUN(test_startup_transient);
    RUN(test_freeze_failure);
    RUN(test_background_verification);
    RUN(test_trial_checks);
    RUN(test_package_replaced);

    fleet_destroy(g_fleet);
    snprintf(cmd, sizeof(cmd), "rm -rf %s", g_root);
    CHECK_EQ_INT(system(cmd), 0);
    return TEST_RESULT();
}
