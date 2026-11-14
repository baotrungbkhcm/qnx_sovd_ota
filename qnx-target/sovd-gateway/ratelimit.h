/*
 * Per-client token bucket for state-changing SOVD requests (DESIGN.md S9).
 * Fixed table, least recently used entry is recycled. Not thread safe
 * (the gateway is single threaded).
 */
#ifndef RATELIMIT_H
#define RATELIMIT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RATELIMIT_CLIENTS 32
#define RATELIMIT_KEY_MAX 48

typedef struct {
    char key[RATELIMIT_KEY_MAX];
    double tokens;
    uint64_t last_ms;
} ratelimit_entry_t;

typedef struct {
    double rate_per_s; /* refill rate; <= 0 disables the limiter */
    double burst;      /* bucket size */
    ratelimit_entry_t e[RATELIMIT_CLIENTS];
} ratelimit_t;

void ratelimit_init(ratelimit_t *rl, double rate_per_s, double burst);
/* Returns 1 if the request of client `key` at now_ms may proceed (and consumes
 * a token). */
int ratelimit_allow(ratelimit_t *rl, const char *key, uint64_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* RATELIMIT_H */
