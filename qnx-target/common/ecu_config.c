#include "ecu_config.h"
#include "ecu_proto.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void ecu_config_defaults(ecu_config_t *cfg) {
    (void)memset(cfg, 0, sizeof(*cfg));
    cfg->slot = ECU_SLOT_A;
    cfg->role = ECU_ROLE_ACTIVE;
    cfg->criticality = ECU_CRIT_SAFETY;
    cfg->restore = 1;
    cfg->period_ms = 10;
    cfg->priority = 0;
    cfg->policy = ECU_SCHED_OTHER;
    cfg->cpu = -1;
    cfg->persist_ms = 500;
    cfg->timeout_ms = 50;
    cfg->ota_uid = 0;
    cfg->inject_after_ms = 3000;
    cfg->latency_budget_us = 500.0;
    cfg->uid = 0;
    cfg->drop_privileges = 1;
    cfg->heartbeat_ms = 100;
    cfg->state_fd = -1;
    cfg->restore_fd = -1;
}

static int parse_long(const char *s, long min, long max, long *out) {
    char *end;
    long v;

    errno = 0;
    v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < min || v > max) {
        return -EINVAL;
    }
    *out = v;
    return 0;
}

static int parse_bool(const char *s, uint8_t *out) {
    if ((strcmp(s, "1") == 0) || (strcmp(s, "yes") == 0) ||
        (strcmp(s, "true") == 0)) {
        *out = 1;
    } else if ((strcmp(s, "0") == 0) || (strcmp(s, "no") == 0) ||
               (strcmp(s, "false") == 0)) {
        *out = 0;
    } else {
        return -EINVAL;
    }
    return 0;
}

static int parse_deps(ecu_config_t *cfg, const char *s) {
    char tmp[ECU_DEPS_MAX * ECU_APP_ID_MAX + ECU_DEPS_MAX];
    char deps[ECU_DEPS_MAX][ECU_APP_ID_MAX];
    char *save = NULL, *tok;
    uint32_t n = 0;

    if (strlen(s) >= sizeof(tmp)) {
        return -EINVAL;
    }
    (void)strcpy(tmp, s);
    (void)memset(deps, 0, sizeof(deps));
    for (tok = strtok_r(tmp, ", ", &save); tok != NULL;
         tok = strtok_r(NULL, ", ", &save)) {
        if ((n >= (uint32_t)ECU_DEPS_MAX) || (ecu_app_id_valid(tok) == 0)) {
            return -EINVAL;
        }
        (void)strcpy(deps[n], tok);
        n++;
    }
    (void)memcpy(cfg->depends_on, deps, sizeof(deps));
    cfg->ndeps = n;
    return 0;
}

int ecu_config_set(ecu_config_t *cfg, const char *key, const char *value) {
    long v;

    if (strcmp(key, "app") == 0) {
        if (ecu_app_id_valid(value) == 0) {
            return -EINVAL;
        }
        (void)strcpy(cfg->app, value);
    } else if (strcmp(key, "slot") == 0) {
        int s = ((value[0] != '\0') && (value[1] == '\0'))
                    ? ecu_slot_from_char(value[0])
                    : -1;
        if (s < 0) {
            return -EINVAL;
        }
        cfg->slot = (uint8_t)s;
    } else if (strcmp(key, "role") == 0) {
        if (strcmp(value, "active") == 0) {
            cfg->role = ECU_ROLE_ACTIVE;
        } else if (strcmp(value, "trial") == 0) {
            cfg->role = ECU_ROLE_TRIAL;
        } else {
            return -EINVAL;
        }
    } else if (strcmp(key, "criticality") == 0) {
        if (strcmp(value, "safety") == 0) {
            cfg->criticality = ECU_CRIT_SAFETY;
        } else if (strcmp(value, "comfort") == 0) {
            cfg->criticality = ECU_CRIT_COMFORT;
        } else {
            return -EINVAL;
        }
    } else if (strcmp(key, "restore") == 0) {
        return parse_bool(value, &cfg->restore);
    } else if (strcmp(key, "depends_on") == 0) {
        return parse_deps(cfg, value);
    } else if (strcmp(key, "period_ms") == 0) {
        if (parse_long(value, 1, 10000, &v) != 0) {
            return -EINVAL;
        }
        cfg->period_ms = (uint32_t)v;
    } else if (strcmp(key, "priority") == 0) {
        if (parse_long(value, 0, 253, &v) != 0) {
            return -EINVAL;
        }
        cfg->priority = (int)v;
    } else if (strcmp(key, "policy") == 0) {
        if (strcmp(value, "other") == 0) {
            cfg->policy = ECU_SCHED_OTHER;
        } else if (strcmp(value, "fifo") == 0) {
            cfg->policy = ECU_SCHED_FIFO;
        } else if (strcmp(value, "rr") == 0) {
            cfg->policy = ECU_SCHED_RR;
        } else {
            return -EINVAL;
        }
    } else if (strcmp(key, "cpu") == 0) {
        if (parse_long(value, -1, 31, &v) != 0) {
            return -EINVAL;
        }
        cfg->cpu = (int)v;
    } else if (strcmp(key, "persist_ms") == 0) {
        if (parse_long(value, 10, 60000, &v) != 0) {
            return -EINVAL;
        }
        cfg->persist_ms = (uint32_t)v;
    } else if (strcmp(key, "timeout_ms") == 0) {
        if (parse_long(value, 1, 10000, &v) != 0) {
            return -EINVAL;
        }
        cfg->timeout_ms = (uint32_t)v;
    } else if (strcmp(key, "ota_uid") == 0) {
        if (parse_long(value, 0, INT_MAX, &v) != 0) {
            return -EINVAL;
        }
        cfg->ota_uid = (int)v;
    } else if (strcmp(key, "inject_after_ms") == 0) {
        if (parse_long(value, 0, 3600000, &v) != 0) {
            return -EINVAL;
        }
        cfg->inject_after_ms = (uint32_t)v;
    } else if (strcmp(key, "uid") == 0) {
        if (parse_long(value, 0, 65535, &v) != 0) {
            return -EINVAL;
        }
        cfg->uid = (int)v;
    } else if (strcmp(key, "drop_privileges") == 0) {
        return parse_bool(value, &cfg->drop_privileges);
    } else if (strcmp(key, "heartbeat_ms") == 0) {
        if (parse_long(value, 0, 10000, &v) != 0) {
            return -EINVAL;
        }
        if ((v != 0) && (v < 10)) {
            return -EINVAL;
        }
        cfg->heartbeat_ms = (uint32_t)v;
    } else if (strcmp(key, "ota_min_soc_pct") == 0) {
        if (parse_long(value, 0, 100, &v) != 0) {
            return -EINVAL;
        }
        cfg->ota_min_soc_pct = (uint32_t)v;
    } else if (strcmp(key, "latency_budget_us") == 0) {
        if (parse_long(value, 1, 1000000, &v) != 0) {
            return -EINVAL;
        }
        cfg->latency_budget_us = (double)v;
    } else if (strcmp(key, "state_fd") == 0) {
        if (parse_long(value, -1, INT_MAX, &v) != 0) {
            return -EINVAL;
        }
        cfg->state_fd = (int)v;
    } else if (strcmp(key, "restore_fd") == 0) {
        if (parse_long(value, -1, INT_MAX, &v) != 0) {
            return -EINVAL;
        }
        cfg->restore_fd = (int)v;
    } else {
        return -ENOENT;
    }
    return 0;
}

static char *strip(char *s) {
    char *e;

    while (isspace((unsigned char)*s) != 0) {
        s++;
    }
    e = s + strlen(s);
    while ((e > s) && (isspace((unsigned char)e[-1]) != 0)) {
        *--e = '\0';
    }
    return s;
}

int ecu_config_load_file(ecu_config_t *cfg, const char *path, int *line) {
    char buf[256];
    FILE *f;
    int n = 0, rc = 0;

    f = fopen(path, "r");
    if (f == NULL) {
        if (line != NULL) {
            *line = 0;
        }
        return -errno;
    }
    while (fgets(buf, sizeof(buf), f) != NULL) {
        char *s, *eq;

        n++;
        if ((strchr(buf, '\n') == NULL) && (feof(f) == 0)) {
            rc = -E2BIG;
            break;
        }
        s = strip(buf);
        if (*s == '\0' || *s == '#') {
            continue;
        }
        eq = strchr(s, '=');
        if (eq == NULL) {
            rc = -EINVAL;
            break;
        }
        *eq = '\0';
        rc = ecu_config_set(cfg, strip(s), strip(eq + 1));
        if (rc != 0) {
            break;
        }
    }
    (void)fclose(f);
    if ((rc != 0) && (line != NULL)) {
        *line = n;
    }
    return rc;
}

int ecu_config_apply_args(ecu_config_t *cfg, int argc, char **argv,
                          int *bad_arg) {
    int rc;

    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--config=", 9) == 0) {
            rc = ecu_config_load_file(cfg, argv[i] + 9, NULL);
            if (rc != 0) {
                if (bad_arg != NULL) {
                    *bad_arg = i;
                }
                return rc;
            }
        }
    }
    for (int i = 1; i < argc; i++) {
        char key[32];
        const char *eq;
        char *p;
        size_t klen;

        if (strncmp(argv[i], "--config=", 9) == 0) {
            continue;
        }
        eq = strchr(argv[i], '=');
        if ((strncmp(argv[i], "--", 2) != 0) || (eq == NULL)) {
            if (bad_arg != NULL) {
                *bad_arg = i;
            }
            return -EINVAL;
        }
        klen = strcspn(argv[i] + 2, "=");
        if ((klen == 0u) || (klen >= sizeof(key))) {
            if (bad_arg != NULL) {
                *bad_arg = i;
            }
            return -EINVAL;
        }
        (void)memcpy(key, argv[i] + 2, klen);
        key[klen] = '\0';
        p = key;
        while (*p != '\0') {
            if (*p == '-') {
                *p = '_';
            }
            p++;
        }
        rc = ecu_config_set(cfg, key, eq + 1);
        if (rc != 0) {
            if (bad_arg != NULL) {
                *bad_arg = i;
            }
            return rc;
        }
    }
    return 0;
}

int ecu_config_trusted_args(const ecu_config_t *cfg,
                            char args[ECU_TRUSTED_ARGS][ECU_ARG_MAX]) {
    static const char *const policies[] = {"other", "fifo", "rr"};
    int n = 0;

    (void)snprintf(args[n++], ECU_ARG_MAX, "--app=%s", cfg->app);
    (void)snprintf(args[n++], ECU_ARG_MAX, "--uid=%d", cfg->uid);
    (void)snprintf(args[n++], ECU_ARG_MAX, "--ota_uid=%d", cfg->ota_uid);
    (void)snprintf(args[n++], ECU_ARG_MAX, "--drop_privileges=%d",
                   (cfg->drop_privileges != 0u) ? 1 : 0);
    (void)snprintf(args[n++], ECU_ARG_MAX, "--policy=%s",
                   ((cfg->policy >= (int)ECU_SCHED_OTHER) &&
                    (cfg->policy <= (int)ECU_SCHED_RR))
                       ? policies[cfg->policy]
                       : "other");
    (void)snprintf(args[n++], ECU_ARG_MAX, "--priority=%d", cfg->priority);
    (void)snprintf(args[n++], ECU_ARG_MAX, "--cpu=%d", cfg->cpu);
    (void)snprintf(
        args[n++], ECU_ARG_MAX, "--criticality=%s",
        (cfg->criticality == (uint8_t)ECU_CRIT_COMFORT) ? "comfort" : "safety");
    (void)snprintf(args[n++], ECU_ARG_MAX, "--heartbeat_ms=%u",
                   cfg->heartbeat_ms);
    return n;
}

int ecu_config_validate(const ecu_config_t *cfg, const char **why) {
    const char *msg = NULL;

    if (ecu_app_id_valid(cfg->app) == 0) {
        msg = "missing or invalid app id";
    } else if ((cfg->policy != (int)ECU_SCHED_OTHER) && (cfg->priority == 0)) {
        msg = "fifo/rr policy requires priority > 0";
    } else {
        for (uint32_t i = 0u; i < cfg->ndeps; i++) {
            if (strcmp(cfg->depends_on[i], cfg->app) == 0) {
                msg = "app cannot depend on itself";
                break;
            }
        }
    }
    if (why != NULL) {
        *why = msg;
    }
    return (msg != NULL) ? -EINVAL : 0;
}
