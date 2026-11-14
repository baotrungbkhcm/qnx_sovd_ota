/* Minimal test helpers for host unit tests. */
#ifndef ECU_TEST_H
#define ECU_TEST_H

#include <math.h>
#include <stdio.h>
#include <string.h>

static int t_failures;
static int t_checks;

#define CHECK(cond)                                                          \
    do {                                                                     \
        t_checks++;                                                          \
        if (!(cond)) {                                                       \
            t_failures++;                                                    \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                                  \
        }                                                                    \
    } while (0)

#define CHECK_EQ_INT(a, b)                                            \
    do {                                                              \
        long long _a = (long long)(a), _b = (long long)(b);           \
        t_checks++;                                                   \
        if (_a != _b) {                                               \
            t_failures++;                                             \
            fprintf(stderr, "%s:%d: %s == %s failed: %lld != %lld\n", \
                    __FILE__, __LINE__, #a, #b, _a, _b);              \
        }                                                             \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                               \
    do {                                                                    \
        double _a = (a), _b = (b);                                          \
        t_checks++;                                                         \
        if (!(fabs(_a - _b) <= (eps))) {                                    \
            t_failures++;                                                   \
            fprintf(stderr, "%s:%d: %s ~= %s failed: %g vs %g\n", __FILE__, \
                    __LINE__, #a, #b, _a, _b);                              \
        }                                                                   \
    } while (0)

#define RUN(fn)                         \
    do {                                \
        fprintf(stderr, "  %s\n", #fn); \
        fn();                           \
    } while (0)

#define TEST_RESULT()                                                   \
    (fprintf(stderr, "%d checks, %d failures\n", t_checks, t_failures), \
     t_failures ? 1 : 0)

#endif /* ECU_TEST_H */
