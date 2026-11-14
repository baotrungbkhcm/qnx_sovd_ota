#include "test.h"
#include "ecu_sort.h"
#include "jtok.h"
#include "sbuf.h"

#include <errno.h>
#include <stdlib.h>

#define PARSE(s, t) \
    jt_parse((s), strlen(s), (t), (int)(sizeof(t) / sizeof((t)[0])))

static void test_valid(void) {
    const char *js =
        " {\"a\":1,\"b\":[true,false,null,\"x\"],\"c\":{\"d\":-2.5e3},\"e\":"
        "\"\"} ";
    jtok_t t[32];
    double d;
    int b;
    char s[8];

    CHECK_EQ_INT(PARSE(js, t), 15);
    CHECK_EQ_INT(t[0].type, JT_OBJECT);
    CHECK_EQ_INT(t[0].size, 4);
    CHECK_EQ_INT(jt_number(js, t, jt_obj_get(js, t, 0, "a"), &d), 0);
    CHECK_NEAR(d, 1, 0);
    CHECK_EQ_INT(jt_arr_get(t, jt_obj_get(js, t, 0, "b"), 3) > 0, 1);
    CHECK(jt_streq(js, t, jt_arr_get(t, jt_obj_get(js, t, 0, "b"), 3), "x"));
    CHECK_EQ_INT(jt_bool(t, jt_arr_get(t, jt_obj_get(js, t, 0, "b"), 1), &b),
                 0);
    CHECK_EQ_INT(b, 0);
    CHECK_EQ_INT(t[jt_arr_get(t, jt_obj_get(js, t, 0, "b"), 2)].type, JT_NULL);
    CHECK_EQ_INT(jt_arr_get(t, jt_obj_get(js, t, 0, "b"), 4), -1);
    CHECK_EQ_INT(
        jt_number(js, t, jt_obj_get(js, t, jt_obj_get(js, t, 0, "c"), "d"), &d),
        0);
    CHECK_NEAR(d, -2500, 0);
    /* Member after a nested object/array is still found (subtree skipping). */
    CHECK_EQ_INT(jt_string(js, t, jt_obj_get(js, t, 0, "e"), s, sizeof(s)), 0);
    CHECK(strcmp(s, "") == 0);
    CHECK_EQ_INT(jt_obj_get(js, t, 0, "zz"), -1);
    CHECK_EQ_INT(jt_obj_get(js, t, 1, "a"), -1); /* not an object */
    CHECK_EQ_INT(jt_number(js, t, jt_obj_get(js, t, 0, "e"), &d), -EINVAL);

    CHECK_EQ_INT(PARSE("[]", t), 1);
    CHECK_EQ_INT(PARSE("{}", t), 1);
    CHECK_EQ_INT(PARSE("0", t), 1);
    CHECK_EQ_INT(PARSE("\"only\"", t), 1);
}

static void test_invalid(void) {
    static const char *bad[] = {
        "",
        "{",
        "}",
        "[1,]",
        "{\"a\":1,}",
        "{\"a\" 1}",
        "{a:1}",
        "01",
        "1.",
        ".5",
        "-",
        "1e",
        "+1",
        "tru",
        "nul",
        "\"abc",
        "\"a\\x\"",
        "\"\\u12G4\"",
        "[1 2]",
        "{\"a\":1} x",
        "\"tab\there\"",
        "NaN",
        "[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]",
    };
    jtok_t t[64];

    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        int rc = PARSE(bad[i], t);
        if (rc >= 0) {
            fprintf(stderr, "    accepted invalid JSON #%zu: %s\n", i, bad[i]);
        }
        CHECK(rc < 0);
    }
    {
        jtok_t small[2];
        CHECK_EQ_INT(jt_parse("[1,2,3]", 7, small, 2), -ENOMEM);
    }
}

static void test_strings(void) {
    const char *js =
        "[\"a\\\"b\\\\c\\/\\n\", \"\\u00e9\\u20ac\", \"\\ud83d\\ude00\", "
        "\"\\u0000\", \"\\udc00\", \"long string\"]";
    jtok_t t[16];
    char s[32];

    CHECK_EQ_INT(PARSE(js, t), 7);
    CHECK_EQ_INT(jt_string(js, t, 1, s, sizeof(s)), 0);
    CHECK(strcmp(s, "a\"b\\c/\n") == 0);
    CHECK(jt_streq(js, t, 1, "a\"b\\c/\n"));
    CHECK_EQ_INT(jt_string(js, t, 2, s, sizeof(s)), 0);
    CHECK(strcmp(s, "\xc3\xa9\xe2\x82\xac") == 0); /* é€ */
    CHECK_EQ_INT(jt_string(js, t, 3, s, sizeof(s)), 0);
    CHECK(strcmp(s, "\xf0\x9f\x98\x80") == 0); /* surrogate pair */
    CHECK_EQ_INT(jt_string(js, t, 4, s, sizeof(s)), -EINVAL); /* embedded NUL */
    CHECK_EQ_INT(jt_string(js, t, 5, s, sizeof(s)),
                 -EINVAL);                            /* lone low surrogate */
    CHECK_EQ_INT(jt_string(js, t, 6, s, 5), -EINVAL); /* does not fit */
}

static void test_sbuf_utf8(void) {
    static const struct {
        const char *in;
        size_t max;
        const char *out;
    } cases[] = {
        {"\xc3\xa9\xe2\x82\xac\xf0\x9f\x9a\x97", (size_t)-1,
         "\"\xc3\xa9\xe2\x82\xac\xf0\x9f\x9a\x97\""},
        {"a\xff"
         "b",
         (size_t)-1,
         "\"a\xef\xbf\xbd"
         "b\""}, /* invalid byte */
        {"\xc0\xaf", (size_t)-1, "\"\xef\xbf\xbd\xef\xbf\xbd\""}, /* overlong */
        {"\xed\xa0\x80", (size_t)-1,
         "\"\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\""}, /* surrogate */
        {"x\xe2\x82", (size_t)-1,
         "\"x\xef\xbf\xbd\xef\xbf\xbd\""},   /* truncated by NUL */
        {"\xc3\xa9", 1, "\"\xef\xbf\xbd\""}, /* truncated by max */
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        sbuf_t b;
        sb_init(&b, 0);
        sb_json_str(&b, cases[i].in, cases[i].max);
        CHECK(!b.failed && b.len == strlen(cases[i].out) &&
              memcmp(b.data, cases[i].out, b.len) == 0);
        sb_free(&b);
    }
}

static void test_sbuf_roundtrip(void) {
    sbuf_t b;
    jtok_t t[16];
    char s[64];
    double d;
    const char weird[] = "q\"uo\\te\n\x01 \xc3\xa9";

    sb_init(&b, 0);
    sb_puts(&b, "{");
    sb_json_key(&b, NULL, "s");
    sb_json_str(&b, weird, (size_t)-1);
    sb_puts(&b, ",\"n\":");
    sb_json_num(&b, 0.1);
    sb_puts(&b, ",\"i\":");
    sb_json_num(&b, 1e15);
    sb_puts(&b, ",\"x\":");
    sb_json_num(&b, NAN);
    sb_puts(&b, ",\"t\":");
    sb_iso8601(&b, 1700000000123456789ull);
    sb_puts(&b, "}");
    CHECK(!b.failed);
    CHECK_EQ_INT(jt_parse(b.data, b.len, t, 16), 11);
    CHECK_EQ_INT(
        jt_string(b.data, t, jt_obj_get(b.data, t, 0, "s"), s, sizeof(s)), 0);
    CHECK(strcmp(s, weird) == 0);
    CHECK_EQ_INT(jt_number(b.data, t, jt_obj_get(b.data, t, 0, "n"), &d), 0);
    CHECK_NEAR(d, 0.1, 1e-12);
    CHECK(strstr(b.data, "\"i\":1000000000000000") != NULL);
    CHECK(strstr(b.data, "\"x\":null") != NULL);
    CHECK(strstr(b.data, "\"2023-11-14T22:13:20.123Z\"") != NULL);
    sb_free(&b);

    /* Limit is enforced and sticky. */
    sb_init(&b, 16);
    sb_puts(&b, "0123456789");
    sb_puts(&b, "0123456789");
    CHECK(b.failed);
    sb_reset(&b);
    CHECK(!b.failed);
    CHECK_EQ_INT(b.len, 0);
    sb_free(&b);
}

static int cmp_int(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;

    return x < y ? -1 : x > y ? 1 : 0;
}

static int cmp_str(const void *a, const void *b) {
    return strcmp((const char *)a, (const char *)b);
}

static void test_sort(void) {
    int v[257];
    char ids[4][8] = {"vcu", "adas", "hvac", "bms"};
    int one = 7;

    for (int i = 0; i < 257; i++) {
        v[i] = (i * 7919) % 101 - 50; /* duplicates and negatives */
    }
    ecu_sort(v, 257, sizeof(v[0]), cmp_int);
    for (int i = 1; i < 257; i++) {
        CHECK(v[i - 1] <= v[i]);
    }
    ecu_sort(ids, 4, sizeof(ids[0]), cmp_str);
    CHECK(strcmp(ids[0], "adas") == 0 && strcmp(ids[1], "bms") == 0);
    CHECK(strcmp(ids[2], "hvac") == 0 && strcmp(ids[3], "vcu") == 0);
    ecu_sort(&one, 1, sizeof(one), cmp_int);
    ecu_sort(NULL, 0, sizeof(one), cmp_int);
    CHECK_EQ_INT(one, 7);
}

int main(void) {
    RUN(test_valid);
    RUN(test_invalid);
    RUN(test_strings);
    RUN(test_sbuf_roundtrip);
    RUN(test_sbuf_utf8);
    RUN(test_sort);
    return TEST_RESULT();
}
