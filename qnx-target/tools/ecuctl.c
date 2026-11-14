/*
 * ecuctl: command line client for proxies and workers (manual tests, demo
 * scripts).
 *
 *   ecuctl data     <app>                 devctl DCMD_ECU_GET_DATA (JSON)
 *   ecuctl watch    <app> [ms] [count]    poll through one fd, report
 * errors/slot changes ecuctl meta     <app>                 devctl
 * DCMD_ECU_GET_META ecuctl selftest <app>                 devctl
 * DCMD_ECU_SELFTEST ecuctl set      <app> <id>=<value>    devctl
 * DCMD_ECU_SET_SIGNAL ecuctl status   <app>                 devctl
 * DCMD_ECU_PROXY_STATUS ecuctl switch   <app> <A|B>           devctl
 * DCMD_ECU_PROXY_SWITCH (ota uid only) ecuctl control  <app> <A|B>
 * <freeze|resume|active|trial|snapshot> ECU_MSG_CONTROL sent directly to a
 * worker slot
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "ecu_common.h"
#include "ecu_proto.h"

static int open_proxy(const char *app, int flags) {
    char path[64];
    int fd;

    if (ecu_app_id_valid(app) == 0) {
        (void)fprintf(stderr, "invalid app id '%s'\n", app);
        return -1;
    }
    (void)snprintf(path, sizeof(path), ECU_DEV_DIR "/%s", app);
    fd = open(path, flags);
    if (fd == -1) {
        (void)fprintf(stderr, "open(%s): %s\n", path, strerror(errno));
    }
    return fd;
}

static int do_devctl(int fd, int dcmd, void *data, size_t len,
                     const char *what) {
    int rc = devctl(fd, dcmd, data, len, NULL);

    if (rc != EOK) {
        (void)fprintf(stderr, "%s: %s\n", what, strerror(rc));
        return -1;
    }
    return 0;
}

static int cmd_control(const char *app, const char *slot_s, const char *op_s) {
    static const struct {
        const char *name;
        uint16_t op;
    } ops[] = {
        {"freeze", ECU_CTL_FREEZE},          {"resume", ECU_CTL_RESUME},
        {"active", ECU_CTL_SET_ROLE_ACTIVE}, {"trial", ECU_CTL_SET_ROLE_TRIAL},
        {"snapshot", ECU_CTL_SNAPSHOT},
    };
    ecu_msg_hdr_t msg = {.type = ECU_MSG_CONTROL};
    char name[64];
    int slot = (slot_s[0] != '\0' && slot_s[1] == '\0')
                   ? ecu_slot_from_char(slot_s[0])
                   : -1;
    int coid;

    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        if (strcmp(op_s, ops[i].name) == 0) {
            msg.op = ops[i].op;
        }
    }
    if (ecu_app_id_valid(app) == 0 || slot < 0 || msg.op == 0u) {
        (void)fprintf(stderr,
                      "usage: ecuctl control <app> <A|B> "
                      "<freeze|resume|active|trial|snapshot>\n");
        return 2;
    }
    (void)snprintf(name, sizeof(name), ECU_NAME_FMT, app,
                   ecu_slot_char((uint8_t)slot));
    coid = name_open(name, 0);
    if (coid == -1) {
        (void)fprintf(stderr, "name_open(%s): %s\n", name, strerror(errno));
        return 1;
    }
    if (MsgSend(coid, &msg, sizeof(msg), NULL, 0) == -1) {
        (void)fprintf(stderr, "control %s: %s\n", op_s, strerror(errno));
        (void)name_close(coid);
        return 1;
    }
    (void)name_close(coid);
    (void)printf("%s/%c: %s ok\n", app, ecu_slot_char((uint8_t)slot), op_s);
    return 0;
}

static void usage(void) {
    (void)fprintf(stderr,
                  "usage: ecuctl data|meta|selftest|status <app>\n"
                  "       ecuctl watch <app> [period_ms=50] [count=100]\n"
                  "       ecuctl set <app> <id>=<value>\n"
                  "       ecuctl switch <app> <A|B>\n"
                  "       ecuctl control <app> <A|B> "
                  "<freeze|resume|active|trial|snapshot>\n");
}

static int cmd_meta_or_data(int fd, int want_data) {
    ecu_meta_t meta;
    ecu_data_t data;
    char json[ECU_JSON_MAX];

    if (do_devctl(fd, DCMD_ECU_GET_META, &meta, sizeof(meta), "GET_META") !=
        0) {
        return 1;
    }
    if (want_data != 0) {
        if (do_devctl(fd, DCMD_ECU_GET_DATA, &data, sizeof(data), "GET_DATA") !=
            0) {
            return 1;
        }
        if (ecu_format_json(&meta, &data, json, sizeof(json)) < 0) {
            return 1;
        }
        (void)fputs(json, stdout);
        return 0;
    }
    (void)printf(
        "app=%s version=%s slot=%c role=%s frozen=%u pid=%u criticality=%s "
        "period_us=%u uptime_ms=%llu deps=",
        meta.app, meta.version, ecu_slot_char(meta.slot),
        meta.role == (uint8_t)ECU_ROLE_TRIAL ? "trial" : "active", meta.frozen,
        meta.pid,
        meta.criticality == (uint8_t)ECU_CRIT_SAFETY ? "safety" : "comfort",
        meta.period_us, (unsigned long long)(meta.uptime_ns / 1000000u));
    for (uint32_t i = 0; i < meta.ndeps && i < (uint32_t)ECU_DEPS_MAX; i++) {
        (void)printf("%s%s", (i != 0u) ? "," : "", meta.depends_on[i]);
    }
    (void)printf("\n");
    return 0;
}

static int parse_positive(const char *s, int *out) {
    char *end;
    long v;

    errno = 0;
    v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v <= 0 || v > INT_MAX) {
        return -1;
    }
    *out = (int)v;
    return 0;
}

static int cmd_watch(int fd, const char *app, int period_ms, int count) {
    unsigned errors = 0, slot_changes = 0;
    int last_slot = -1;

    /* One file descriptor for the whole run: proves clients survive worker
     * swaps. */
    for (int i = 0; i < count; i++) {
        ecu_meta_t meta;
        ecu_data_t data;
        int rc = devctl(fd, DCMD_ECU_GET_META, &meta, sizeof(meta), NULL);

        if (rc == EOK) {
            rc = devctl(fd, DCMD_ECU_GET_DATA, &data, sizeof(data), NULL);
        }
        if (rc != EOK) {
            errors++;
            (void)printf("%s #%d error: %s\n", app, i, strerror(rc));
        } else {
            if (last_slot != -1 && last_slot != (int)meta.slot) {
                slot_changes++;
                (void)printf("%s #%d slot %c -> %c (pid %u, v%s)\n", app, i,
                             ecu_slot_char((uint8_t)last_slot),
                             ecu_slot_char(meta.slot), meta.pid, meta.version);
            }
            last_slot = (int)meta.slot;
        }
        (void)fflush(stdout);
        (void)usleep((useconds_t)period_ms * 1000u);
    }
    (void)printf("%s watch done: samples=%d errors=%u slot_changes=%u\n", app,
                 count, errors, slot_changes);
    return errors == 0u ? 0 : 1;
}

int main(int argc, char **argv) {
    const char *cmd, *app;
    int fd, rc = 1;

    if (argc < 3) {
        usage();
        return 2;
    }
    cmd = argv[1];
    app = argv[2];

    if (strcmp(cmd, "control") == 0) {
        if (argc != 5) {
            usage();
            return 2;
        }
        return cmd_control(app, argv[3], argv[4]);
    }

    fd = open_proxy(app, strcmp(cmd, "set") == 0 ? O_RDWR : O_RDONLY);
    if (fd == -1) {
        return 1;
    }

    if (strcmp(cmd, "data") == 0 || strcmp(cmd, "meta") == 0) {
        rc = cmd_meta_or_data(fd, strcmp(cmd, "data") == 0);
    } else if (strcmp(cmd, "watch") == 0) {
        int period = 50, count = 100, bad = 0;

        if (argc > 3) {
            bad = parse_positive(argv[3], &period);
        }
        if (argc > 4 && bad == 0) {
            bad = parse_positive(argv[4], &count);
        }
        rc = (bad == 0) ? cmd_watch(fd, app, period, count) : 2;
    } else if (strcmp(cmd, "selftest") == 0) {
        ecu_selftest_t st;

        if (do_devctl(fd, DCMD_ECU_SELFTEST, &st, sizeof(st), "SELFTEST") ==
            0) {
            (void)printf("result=%d checked=%u detail=%s\n", st.result,
                         st.checked, st.detail);
            rc = st.result == 0 ? 0 : 1;
        }
    } else if (strcmp(cmd, "status") == 0) {
        ecu_proxy_status_t s;

        if (do_devctl(fd, DCMD_ECU_PROXY_STATUS, &s, sizeof(s),
                      "PROXY_STATUS") == 0) {
            (void)printf(
                "app=%s active_slot=%c connected=%u switches=%u forwards=%llu "
                "errors=%llu last_switch_us=%.1f\n",
                s.app, ecu_slot_char(s.active_slot), s.connected,
                s.switch_count, (unsigned long long)s.forwards,
                (unsigned long long)s.forward_errors,
                (double)s.last_switch_ns / 1000.0);
            rc = 0;
        }
    } else if (strcmp(cmd, "set") == 0 && argc == 4) {
        ecu_signal_set_t set;

        if (ecu_parse_assignment(argv[3], strlen(argv[3]), &set) != 0) {
            (void)fprintf(stderr, "invalid assignment '%s'\n", argv[3]);
            rc = 2;
        } else if (do_devctl(fd, DCMD_ECU_SET_SIGNAL, &set, sizeof(set),
                             "SET_SIGNAL") == 0) {
            rc = 0;
        } else {
            /* error reported by do_devctl(), rc stays 1 */
        }
    } else if (strcmp(cmd, "switch") == 0 && argc == 4) {
        ecu_switch_req_t req;
        int slot = (argv[3][0] != '\0' && argv[3][1] == '\0')
                       ? ecu_slot_from_char(argv[3][0])
                       : -1;

        if (slot < 0) {
            usage();
            rc = 2;
        } else {
            (void)memset(&req, 0, sizeof(req));
            req.slot = (uint8_t)slot;
            req.timeout_ms = 100;
            if (do_devctl(fd, DCMD_ECU_PROXY_SWITCH, &req, sizeof(req),
                          "PROXY_SWITCH") == 0) {
                (void)printf("%s: switched to slot %c\n", app,
                             ecu_slot_char(req.slot));
                rc = 0;
            }
        }
    } else {
        usage();
        rc = 2;
    }
    (void)close(fd);
    return rc;
}
