#include "ratelimit.h"

#include <stdio.h>
#include <string.h>

void ratelimit_init(ratelimit_t *rl, double rate_per_s, double burst) {
    (void)memset(rl, 0, sizeof(*rl));
    rl->rate_per_s = rate_per_s;
    rl->burst = burst < 1.0 ? 1.0 : burst;
}

int ratelimit_allow(ratelimit_t *rl, const char *key, uint64_t now_ms) {
    ratelimit_entry_t *slot = NULL, *victim = NULL;

    if (rl->rate_per_s <= 0.0) {
        return 1;
    }
    for (int i = 0; i < RATELIMIT_CLIENTS && slot == NULL; i++) {
        ratelimit_entry_t *x = &rl->e[i];
        if (x->key[0] == '\0') {
            if (victim == NULL || victim->key[0] != '\0') {
                victim = x; /* prefer a free entry */
            }
        } else if (strncmp(x->key, key, sizeof(x->key) - 1u) == 0) {
            slot = x;
        } else if (victim == NULL ||
                   (victim->key[0] != '\0' && x->last_ms < victim->last_ms)) {
            victim = x; /* least recently used */
        } else {
            /* keep the current victim */
        }
    }
    if (slot == NULL) {
        slot = victim;
        (void)snprintf(slot->key, sizeof(slot->key), "%s", key);
        slot->tokens = rl->burst;
        slot->last_ms = now_ms;
    }
    if (now_ms > slot->last_ms) {
        uint64_t elapsed_ms = now_ms - slot->last_ms;

        slot->tokens += (double)elapsed_ms * rl->rate_per_s / 1000.0;
        if (slot->tokens > rl->burst) {
            slot->tokens = rl->burst;
        }
    }
    slot->last_ms = now_ms;
    if (slot->tokens < 1.0) {
        return 0;
    }
    slot->tokens -= 1.0;
    return 1;
}
