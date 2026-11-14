#include "fault_store.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

void fs_init(fault_store_t *fs, uint32_t confirm_ticks) {
    (void)memset(fs, 0, sizeof(*fs));
    fs->confirm_ticks = (confirm_ticks != 0u) ? confirm_ticks : 1u;
}

static int app_index(const fault_store_t *fs, const char *app) {
    for (int i = 0; i < fs->napps; i++) {
        if (strncmp(fs->apps[i].app, app, ECU_APP_ID_MAX) == 0) {
            return i;
        }
    }
    return -1;
}

static const fs_app_t *find_app(const fault_store_t *fs, const char *app) {
    int i = app_index(fs, app);

    return (i >= 0) ? &fs->apps[i] : NULL;
}

static fs_app_t *find_app_mut(fault_store_t *fs, const char *app) {
    int i = app_index(fs, app);

    return (i >= 0) ? &fs->apps[i] : NULL;
}

static int find_fault(const fs_app_t *a, const char *code) {
    for (int i = 0; i < a->count; i++) {
        if (strncmp(a->fault[i].code, code, FS_CODE_MAX) == 0) {
            return i;
        }
    }
    return -1;
}

int fs_report(fault_store_t *fs, const char *app, const char *code,
              const char *name, int severity, int present, uint64_t now_ns) {
    fs_app_t *a;
    fs_fault_t *f;
    int i;

    if (app == NULL || code == NULL || name == NULL ||
        strlen(app) >= (size_t)ECU_APP_ID_MAX ||
        strlen(code) >= (size_t)FS_CODE_MAX || code[0] == '\0') {
        return -EINVAL;
    }
    a = find_app_mut(fs, app);
    i = (a != NULL) ? find_fault(a, code) : -1;

    if (present == 0) {
        if (i >= 0) {
            a->fault[i].test_failed = 0;
            a->fault[i].active_ticks = 0;
        }
        return 0;
    }
    if (a == NULL) {
        if (fs->napps >= FS_MAX_APPS) {
            return -ENOSPC;
        }
        a = &fs->apps[fs->napps++];
        (void)memset(a, 0, sizeof(*a));
        (void)snprintf(a->app, sizeof(a->app), "%s", app);
    }
    if (i < 0) {
        if (a->count >= FS_MAX_FAULTS) {
            return -ENOSPC;
        }
        f = &a->fault[a->count++];
        (void)memset(f, 0, sizeof(*f));
        (void)snprintf(f->code, sizeof(f->code), "%s", code);
        (void)snprintf(f->name, sizeof(f->name), "%s", name);
        f->severity = severity;
        f->first_ns = now_ns;
    } else {
        f = &a->fault[i];
    }
    if (f->test_failed == 0u) {
        f->occurrences++;
        f->test_failed = 1;
        f->active_ticks = 0;
    }
    f->active_ticks++;
    f->last_ns = now_ns;
    if (f->active_ticks >= fs->confirm_ticks) {
        f->confirmed = 1;
    }
    return 0;
}

int fs_record_event(fault_store_t *fs, const char *app, const char *code,
                    const char *name, int severity, uint64_t now_ns) {
    fs_app_t *a;
    int i;
    int rc = fs_report(fs, app, code, name, severity, 1, now_ns);

    if (rc != 0) {
        return rc;
    }
    a = find_app_mut(fs, app);
    i = (a != NULL) ? find_fault(a, code) : -1;
    if (i >= 0) {
        a->fault[i].confirmed = 1;
        a->fault[i].test_failed = 0;
        a->fault[i].active_ticks = 0;
    }
    return 0;
}

int fs_count(const fault_store_t *fs, const char *app) {
    const fs_app_t *a = find_app(fs, app);

    return (a != NULL) ? a->count : 0;
}

const fs_fault_t *fs_at(const fault_store_t *fs, const char *app, int index) {
    const fs_app_t *a = find_app(fs, app);

    return (a != NULL && index >= 0 && index < a->count) ? &a->fault[index]
                                                         : NULL;
}

const fs_fault_t *fs_find(const fault_store_t *fs, const char *app,
                          const char *code) {
    const fs_app_t *a = find_app(fs, app);
    int i = (a != NULL) ? find_fault(a, code) : -1;

    return i >= 0 ? &a->fault[i] : NULL;
}

int fs_active_count(const fault_store_t *fs, const char *app) {
    const fs_app_t *a = find_app(fs, app);
    int n = 0;

    for (int i = 0; a != NULL && i < a->count; i++) {
        n += (int)a->fault[i].test_failed;
    }
    return n;
}

int fs_clear(fault_store_t *fs, const char *app, const char *code) {
    fs_app_t *a = find_app_mut(fs, app);
    int i = (a != NULL) ? find_fault(a, code) : -1;
    int tail;

    if (i < 0) {
        return -ENOENT;
    }
    tail = a->count - i - 1;
    (void)memmove(&a->fault[i], &a->fault[i + 1],
                  (size_t)tail * sizeof(fs_fault_t));
    a->count--;
    return 0;
}

int fs_clear_all(fault_store_t *fs, const char *app) {
    fs_app_t *a = find_app_mut(fs, app);
    int n;

    if (a == NULL) {
        return 0;
    }
    n = a->count;
    a->count = 0;
    return n;
}
