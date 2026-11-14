#include "test.h"
#include "ecu_proto.h"

#include <errno.h>
#include <stdlib.h>

static void test_app_id(void) {
    CHECK(ecu_app_id_valid("bms"));
    CHECK(ecu_app_id_valid("front_cam-2"));
    CHECK(ecu_app_id_valid("abcdefghijklmno"));   /* 15 chars */
    CHECK(!ecu_app_id_valid("abcdefghijklmnop")); /* 16 chars */
    CHECK(!ecu_app_id_valid(""));
    CHECK(!ecu_app_id_valid(NULL));
    CHECK(!ecu_app_id_valid("BMS"));
    CHECK(!ecu_app_id_valid("../etc"));
    CHECK(!ecu_app_id_valid("a/b"));
}

static void test_slot_and_gear(void) {
    double g = -1;

    CHECK_EQ_INT(ecu_slot_char(ECU_SLOT_A), 'A');
    CHECK_EQ_INT(ecu_slot_char(ECU_SLOT_B), 'B');
    CHECK_EQ_INT(ecu_slot_from_char('b'), ECU_SLOT_B);
    CHECK_EQ_INT(ecu_slot_from_char('C'), -1);
    CHECK_EQ_INT(ecu_gear_from_str("d", &g), 0);
    CHECK_NEAR(g, ECU_GEAR_D, 0);
    CHECK_EQ_INT(ecu_gear_from_str("X", &g), -EINVAL);
    CHECK_EQ_INT(ecu_gear_from_str("PP", &g), -EINVAL);
    CHECK(strcmp(ecu_gear_name(ECU_GEAR_P), "P") == 0);
    CHECK(strcmp(ecu_gear_name(7), "?") == 0);
}

static void test_parse_assignment(void) {
    ecu_signal_set_t s;

    CHECK_EQ_INT(ecu_parse_assignment("speed=5", 7, &s), 0);
    CHECK(strcmp(s.id, "speed") == 0);
    CHECK_NEAR(s.value, 5, 0);

    CHECK_EQ_INT(ecu_parse_assignment("  target_temp_c =  21.5 ", 24, &s), 0);
    CHECK(strcmp(s.id, "target_temp_c") == 0);
    CHECK_NEAR(s.value, 21.5, 1e-12);

    CHECK_EQ_INT(ecu_parse_assignment("gear = D", 8, &s), 0);
    CHECK_NEAR(s.value, ECU_GEAR_D, 0);
    CHECK_EQ_INT(ecu_parse_assignment("gear=2", 6, &s), 0);
    CHECK_NEAR(s.value, 2, 0);

    CHECK_EQ_INT(ecu_parse_assignment("speed", 5, &s), -EINVAL);
    CHECK_EQ_INT(ecu_parse_assignment("=5", 2, &s), -EINVAL);
    CHECK_EQ_INT(ecu_parse_assignment("x=", 2, &s), -EINVAL);
    CHECK_EQ_INT(ecu_parse_assignment("a b=1", 5, &s), -EINVAL);
    CHECK_EQ_INT(ecu_parse_assignment("x=1abc", 6, &s), -EINVAL);
    CHECK_EQ_INT(ecu_parse_assignment("x=1e400", 7, &s), -EINVAL);
    CHECK_EQ_INT(ecu_parse_assignment("x=nan", 5, &s), -EINVAL);
    CHECK_EQ_INT(ecu_parse_assignment("other=D", 7, &s), -EINVAL);
    CHECK_EQ_INT(ecu_parse_assignment("abcdefghijklmnopqrstuvwxyz=1", 28, &s),
                 -EINVAL);
    /* Length is honoured: text after len is ignored. */
    CHECK_EQ_INT(ecu_parse_assignment("a=12345", 4, &s), 0);
    CHECK_NEAR(s.value, 12, 0);
}

typedef struct {
    ecu_signal_set_t got[8];
    int n;
    int fail_at;
} collect_t;

static int collect(const ecu_signal_set_t *set, void *user) {
    collect_t *c = user;

    if (c->n == c->fail_at) {
        return -EBUSY;
    }
    c->got[c->n++] = *set;
    return 0;
}

static void test_parse_assignments(void) {
    const char *text = "# demo\ngear=D; target_speed_kph = 50\n\n  ;hvac=1\n";
    collect_t c = {.fail_at = -1};

    CHECK_EQ_INT(ecu_parse_assignments(text, strlen(text), collect, &c), 3);
    CHECK_EQ_INT(c.n, 3);
    CHECK(strcmp(c.got[0].id, "gear") == 0);
    CHECK(strcmp(c.got[1].id, "target_speed_kph") == 0);
    CHECK_NEAR(c.got[1].value, 50, 0);
    CHECK(strcmp(c.got[2].id, "hvac") == 0);

    memset(&c, 0, sizeof(c));
    c.fail_at = 1;
    CHECK_EQ_INT(ecu_parse_assignments("a=1;b=2;c=3", 11, collect, &c), -EBUSY);
    CHECK_EQ_INT(c.n, 1);

    memset(&c, 0, sizeof(c));
    c.fail_at = -1;
    CHECK_EQ_INT(ecu_parse_assignments("a=1\nbroken\nc=3", 14, collect, &c),
                 -EINVAL);
    CHECK_EQ_INT(ecu_parse_assignments("", 0, collect, &c), 0);
}

static void fill_sample(ecu_meta_t *m, ecu_data_t *d) {
    memset(m, 0, sizeof(*m));
    memset(d, 0, sizeof(*d));
    strcpy(m->app, "vcu");
    strcpy(m->version, "1.0.0");
    m->slot = ECU_SLOT_B;
    m->role = ECU_ROLE_TRIAL;
    m->pid = 42;
    d->seq = 7;
    d->timestamp_ns = 123456789;
    d->count = 3;
    strcpy(d->sig[0].id, "gear");
    d->sig[0].value = ECU_GEAR_D;
    d->sig[0].writable = 1;
    strcpy(d->sig[1].id, "speed_kph");
    strcpy(d->sig[1].unit, "km/h");
    d->sig[1].value = 42.5;
    strcpy(d->sig[2].id, "we\"ird");
    d->sig[2].value = NAN;
}

static void test_format_json(void) {
    ecu_meta_t m;
    ecu_data_t d;
    char buf[ECU_JSON_MAX];
    char tiny[32];
    int n;

    fill_sample(&m, &d);
    n = ecu_format_json(&m, &d, buf, sizeof(buf));
    CHECK(n > 0);
    CHECK_EQ_INT(n, (int)strlen(buf));
    CHECK(strstr(buf, "\"app\":\"vcu\"") != NULL);
    CHECK(strstr(buf, "\"slot\":\"B\"") != NULL);
    CHECK(strstr(buf, "\"role\":\"trial\"") != NULL);
    CHECK(strstr(buf,
                 "\"gear\":{\"value\":3,\"unit\":\"\",\"text\":\"D\","
                 "\"writable\":true}") != NULL);
    CHECK(strstr(buf, "\"speed_kph\":{\"value\":42.5,\"unit\":\"km/h\"") !=
          NULL);
    CHECK(strstr(buf, "\"we\\\"ird\":{\"value\":null") != NULL);

    n = ecu_format_json(NULL, &d, buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(strstr(buf, "\"app\"") == NULL);

    CHECK_EQ_INT(ecu_format_json(&m, &d, tiny, sizeof(tiny)), -ENOSPC);
    CHECK_EQ_INT(tiny[sizeof(tiny) - 1], '\0');
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--dump-json") == 0) {
        ecu_meta_t m;
        ecu_data_t d;
        char buf[ECU_JSON_MAX];

        fill_sample(&m, &d);
        if (ecu_format_json(&m, &d, buf, sizeof(buf)) < 0) {
            return 1;
        }
        fputs(buf, stdout);
        return 0;
    }
    RUN(test_app_id);
    RUN(test_slot_and_gear);
    RUN(test_parse_assignment);
    RUN(test_parse_assignments);
    RUN(test_format_json);
    return TEST_RESULT();
}
