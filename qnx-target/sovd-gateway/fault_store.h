/*
 * Per-app fault memory with debouncing, in the spirit of UDS DTC status:
 *  - testFailed:  the condition is present right now
 *  - pending:     present, but not yet for confirm_ticks consecutive checks
 *  - confirmed:   was present for confirm_ticks consecutive checks (sticky
 * until cleared) Faults stay stored after the condition disappears until a
 * client clears them.
 */
#ifndef FAULT_STORE_H
#define FAULT_STORE_H

#include "ecu_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FS_MAX_APPS 16
#define FS_MAX_FAULTS 16
#define FS_CODE_MAX 16
#define FS_NAME_MAX 48

typedef struct {
    char code[FS_CODE_MAX];
    char name[FS_NAME_MAX];
    int severity; /* 1 = error, 2 = warning, 3 = info */
    uint8_t test_failed;
    uint8_t confirmed;
    uint32_t active_ticks; /* consecutive checks with the condition present */
    uint32_t occurrences;  /* rising edges of the condition */
    uint64_t first_ns;     /* CLOCK_REALTIME of first occurrence */
    uint64_t last_ns;      /* CLOCK_REALTIME of last check with the condition */
} fs_fault_t;

typedef struct {
    char app[ECU_APP_ID_MAX];
    int count;
    fs_fault_t fault[FS_MAX_FAULTS];
} fs_app_t;

typedef struct {
    uint32_t confirm_ticks;
    int napps;
    fs_app_t apps[FS_MAX_APPS];
} fault_store_t;

void fs_init(fault_store_t *fs, uint32_t confirm_ticks);

/* Record the result of one check. Returns 0 or -ENOSPC / -EINVAL. */
int fs_report(fault_store_t *fs, const char *app, const char *code,
              const char *name, int severity, int present, uint64_t now_ns);

/*
 * Record a one-shot event (e.g. an OTA rollback): stored as confirmed but not
 * active, occurrence counter incremented. Returns 0 or -ENOSPC / -EINVAL.
 */
int fs_record_event(fault_store_t *fs, const char *app, const char *code,
                    const char *name, int severity, uint64_t now_ns);

int fs_count(const fault_store_t *fs, const char *app);
const fs_fault_t *fs_at(const fault_store_t *fs, const char *app, int index);
const fs_fault_t *fs_find(const fault_store_t *fs, const char *app,
                          const char *code);
int fs_active_count(const fault_store_t *fs, const char *app);

/* Remove one fault (0 / -ENOENT) or all faults of an app (returns the number
 * removed). */
int fs_clear(fault_store_t *fs, const char *app, const char *code);
int fs_clear_all(fault_store_t *fs, const char *app);

#ifdef __cplusplus
}
#endif

#endif /* FAULT_STORE_H */
