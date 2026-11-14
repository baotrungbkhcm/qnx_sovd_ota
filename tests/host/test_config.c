#include "test.h"
#include "ecu_config.h"

#include <errno.h>
#include <stdlib.h>
#include <unistd.h>

static void test_defaults(void) {
    ecu_config_t c;
    const char *why = NULL;

    ecu_config_defaults(&c);
    CHECK_EQ_INT(c.slot, ECU_SLOT_A);
    CHECK_EQ_INT(c.role, ECU_ROLE_ACTIVE);
    CHECK_EQ_INT(c.cpu, -1);
    CHECK_EQ_INT(c.restore, 1);
    CHECK_EQ_INT(ecu_config_validate(&c, &why), -EINVAL); /* app is required */
    CHECK(why != NULL);
}

static void test_set(void) {
    ecu_config_t c;
    const char *why = NULL;

    ecu_config_defaults(&c);
    CHECK_EQ_INT(ecu_config_set(&c, "app", "bms"), 0);
    CHECK_EQ_INT(ecu_config_set(&c, "slot", "B"), 0);
    CHECK_EQ_INT(c.slot, ECU_SLOT_B);
    CHECK_EQ_INT(ecu_config_set(&c, "role", "trial"), 0);
    CHECK_EQ_INT(c.role, ECU_ROLE_TRIAL);
    CHECK_EQ_INT(ecu_config_set(&c, "criticality", "comfort"), 0);
    CHECK_EQ_INT(c.criticality, ECU_CRIT_COMFORT);
    CHECK_EQ_INT(ecu_config_set(&c, "policy", "fifo"), 0);
    CHECK_EQ_INT(ecu_config_set(&c, "priority", "30"), 0);
    CHECK_EQ_INT(ecu_config_set(&c, "cpu", "2"), 0);
    CHECK_EQ_INT(ecu_config_set(&c, "restore", "no"), 0);
    CHECK_EQ_INT(c.restore, 0);
    CHECK_EQ_INT(ecu_config_set(&c, "depends_on", "vcu, adas"), 0);
    CHECK_EQ_INT(c.ndeps, 2);
    CHECK(strcmp(c.depends_on[1], "adas") == 0);
    CHECK_EQ_INT(ecu_config_validate(&c, &why), 0);

    CHECK_EQ_INT(ecu_config_set(&c, "app", "Bad/Id"), -EINVAL);
    CHECK_EQ_INT(ecu_config_set(&c, "slot", "C"), -EINVAL);
    CHECK_EQ_INT(ecu_config_set(&c, "slot", "AB"), -EINVAL);
    CHECK_EQ_INT(ecu_config_set(&c, "priority", "254"), -EINVAL);
    CHECK_EQ_INT(ecu_config_set(&c, "period_ms", "0"), -EINVAL);
    CHECK_EQ_INT(ecu_config_set(&c, "period_ms", "10ms"), -EINVAL);
    CHECK_EQ_INT(ecu_config_set(&c, "cpu", "32"), -EINVAL);
    CHECK_EQ_INT(ecu_config_set(&c, "depends_on", "a,b,c,d,e"), -EINVAL);
    CHECK_EQ_INT(ecu_config_set(&c, "nope", "1"), -ENOENT);
    /* Rejected values leave the previous value untouched. */
    CHECK(strcmp(c.app, "bms") == 0);
    CHECK_EQ_INT(c.slot, ECU_SLOT_B);
    CHECK_EQ_INT(c.ndeps, 2);
    CHECK(strcmp(c.depends_on[0], "vcu") == 0);

    CHECK_EQ_INT(ecu_config_set(&c, "depends_on", "bms"), 0);
    CHECK_EQ_INT(ecu_config_validate(&c, &why), -EINVAL); /* self dependency */

    ecu_config_defaults(&c);
    ecu_config_set(&c, "app", "x");
    ecu_config_set(&c, "policy", "rr");
    CHECK_EQ_INT(ecu_config_validate(&c, &why),
                 -EINVAL); /* rr without priority */
}

static void write_file(const char *path, const char *text) {
    FILE *f = fopen(path, "w");

    CHECK(f != NULL);
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static void test_file_and_args(void) {
    char path[64];
    char cfg_arg[80];
    ecu_config_t c;
    int line = -1, bad = -1;

    snprintf(path, sizeof(path), "/tmp/ecu_test_%d.conf", (int)getpid());
    write_file(
        path,
        "# comment\napp = hvac\n\nperiod_ms=50\n  policy = rr \npriority=10\n");

    ecu_config_defaults(&c);
    CHECK_EQ_INT(ecu_config_load_file(&c, path, &line), 0);
    CHECK(strcmp(c.app, "hvac") == 0);
    CHECK_EQ_INT(c.period_ms, 50);
    CHECK_EQ_INT(c.policy, ECU_SCHED_RR);

    /* Explicit options win even when placed before --config. */
    snprintf(cfg_arg, sizeof(cfg_arg), "--config=%s", path);
    {
        char *argv[] = {"prog", "--period-ms=20", cfg_arg, "--slot=B", NULL};
        ecu_config_defaults(&c);
        CHECK_EQ_INT(ecu_config_apply_args(&c, 4, argv, &bad), 0);
        CHECK_EQ_INT(c.period_ms, 20);
        CHECK_EQ_INT(c.slot, ECU_SLOT_B);
        CHECK(strcmp(c.app, "hvac") == 0);
    }
    {
        char *argv[] = {"prog", "--slot=B", "positional", NULL};
        ecu_config_defaults(&c);
        CHECK_EQ_INT(ecu_config_apply_args(&c, 3, argv, &bad), -EINVAL);
        CHECK_EQ_INT(bad, 2);
    }
    {
        char *argv[] = {"prog", "--unknown=1", NULL};
        CHECK_EQ_INT(ecu_config_apply_args(&c, 2, argv, &bad), -ENOENT);
        CHECK_EQ_INT(bad, 1);
    }

    write_file(path, "app=bms\nperiod_ms=abc\n");
    ecu_config_defaults(&c);
    CHECK_EQ_INT(ecu_config_load_file(&c, path, &line), -EINVAL);
    CHECK_EQ_INT(line, 2);

    write_file(path, "app=bms\njust text\n");
    CHECK_EQ_INT(ecu_config_load_file(&c, path, &line), -EINVAL);
    CHECK_EQ_INT(line, 2);

    unlink(path);
    CHECK_EQ_INT(ecu_config_load_file(&c, path, &line), -ENOENT);
}

static void test_trusted_args_override_package_conf(void) {
    char path[64], cfg_arg[80];
    char trusted[ECU_TRUSTED_ARGS][ECU_ARG_MAX];
    char *argv[2 + ECU_TRUSTED_ARGS + 1];
    ecu_config_t t, c;
    const char *why = NULL;
    int argc = 0, n, bad = -1;

    ecu_config_defaults(&t);
    ecu_config_set(&t, "app", "bms");
    ecu_config_set(&t, "uid", "1103");
    ecu_config_set(&t, "policy", "fifo");
    ecu_config_set(&t, "priority", "30");
    ecu_config_set(&t, "cpu", "2");
    ecu_config_set(&t, "heartbeat_ms", "100");

    /* app.conf of a signed but malicious package: other app, root, no drop, top
     * priority. */
    snprintf(path, sizeof(path), "/tmp/ecu_pkg_%d.conf", (int)getpid());
    write_file(
        path,
        "app = vcu\nuid = 0\nota_uid = 4242\ndrop_privileges = 0\npolicy = rr\n"
        "priority = 253\ncpu = 0\ncriticality = comfort\nheartbeat_ms = "
        "0\nperiod_ms = 20\n");
    snprintf(cfg_arg, sizeof(cfg_arg), "--config=%s", path);

    n = ecu_config_trusted_args(&t, trusted);
    CHECK_EQ_INT(n, ECU_TRUSTED_ARGS);
    argv[argc++] = "ecu-worker";
    argv[argc++] = cfg_arg;
    for (int i = 0; i < n; i++) argv[argc++] = trusted[i];
    argv[argc] = NULL;

    ecu_config_defaults(&c);
    CHECK_EQ_INT(ecu_config_apply_args(&c, argc, argv, &bad), 0);
    CHECK_EQ_INT(ecu_config_validate(&c, &why), 0);
    CHECK(strcmp(c.app, "bms") == 0);
    CHECK_EQ_INT(c.uid, 1103);
    CHECK_EQ_INT(c.ota_uid, 0);
    CHECK_EQ_INT(c.drop_privileges, 1);
    CHECK_EQ_INT(c.policy, ECU_SCHED_FIFO);
    CHECK_EQ_INT(c.priority, 30);
    CHECK_EQ_INT(c.cpu, 2);
    CHECK_EQ_INT(c.criticality, ECU_CRIT_SAFETY);
    CHECK_EQ_INT(c.heartbeat_ms, 100);
    CHECK_EQ_INT(c.period_ms,
                 20); /* functional settings stay with the package */
    unlink(path);

    /* "No runmask" survives the round trip. */
    ecu_config_set(&t, "cpu", "-1");
    n = ecu_config_trusted_args(&t, trusted);
    for (int i = 0; i < n; i++) argv[1 + i] = trusted[i];
    argv[1 + n] = NULL;
    ecu_config_defaults(&c);
    CHECK_EQ_INT(ecu_config_apply_args(&c, 1 + n, argv, &bad), 0);
    CHECK_EQ_INT(c.cpu, -1);
}

static void test_repo_configs(void) {
    static const char *apps[] = {"vcu", "adas", "bms", "hvac"};

    for (unsigned i = 0; i < 4; i++) {
        char path[512];
        ecu_config_t c;
        const char *why = NULL;
        int line = 0;

        snprintf(path, sizeof(path), "%s/%s.conf", ECU_CONFIG_DIR, apps[i]);
        ecu_config_defaults(&c);
        CHECK_EQ_INT(ecu_config_load_file(&c, path, &line), 0);
        CHECK_EQ_INT(ecu_config_validate(&c, &why), 0);
        CHECK(strcmp(c.app, apps[i]) == 0);
    }
}

int main(void) {
    RUN(test_defaults);
    RUN(test_set);
    RUN(test_file_and_args);
    RUN(test_trusted_args_override_package_conf);
    RUN(test_repo_configs);
    return TEST_RESULT();
}
