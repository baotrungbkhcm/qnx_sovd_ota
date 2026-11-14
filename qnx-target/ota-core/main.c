/*
 * ota-core: atomic A/B software update manager for the vehicle functions.
 *
 * Serves native messages on /dev/name/local/ota-core (from sovd-gateway) and
 * drives the update state machine from a periodic timer pulse.
 *
 * Usage: ota-core [--root=/data/sovd] [--pubkey=<root>/etc/ota/pubkey.hex]
 *                 [--tick-ms=100] [--client-uid=0] [--ready-ms=3000]
 * [--hang-ms=600]
 *
 *   <root>/packages/<id>.vpkg    incoming update packages
 *   <root>/ota/<app>/...         slots, active pointer and state (see
 * ota_store.h) <root>/etc/ecu/<app>.conf    applications managed by ota-core
 *   <root>/bin/ecu-worker        factory worker for slots without an installed
 * package
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>

#include "ota_common.h"
#include "ota_engine.h"
#include "ota_platform_qnx.h"

#define TICK_PULSE_CODE (_PULSE_CODE_MINAVAIL + 1)

typedef union {
    uint16_t type;
    struct _pulse pulse;
    ecu_msg_hdr_t hdr;
    ota_msg_id_t id;
    ota_msg_action_t action;
} ota_msg_t;

static ota_engine_t g_engine;
static int g_client_uid;

static int parse_long(const char *s, long min, long max, long *out) {
    char *end;
    long v;

    errno = 0;
    v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < min || v > max) {
        return -1;
    }
    *out = v;
    return 0;
}

static int load_pubkey(const char *path, uint8_t key[32]) {
    char hex[200];
    FILE *f = fopen(path, "r");
    size_t n;

    if (f == NULL) {
        return -errno;
    }
    n = fread(hex, 1, sizeof(hex) - 1u, f);
    (void)fclose(f);
    hex[n] = '\0';
    return ota_hex_decode(hex, n, key, 32);
}

static int start_tick_timer(int chid, long tick_ms) {
    struct sigevent ev;
    struct itimerspec it;
    timer_t timer;
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);

    if (coid == -1) {
        return -1;
    }
    SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, TICK_PULSE_CODE, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &timer) == -1) {
        return -1;
    }
    (void)memset(&it, 0, sizeof(it));
    it.it_value.tv_nsec = tick_ms * 1000000L;
    it.it_interval.tv_nsec = tick_ms * 1000000L;
    return timer_settime(timer, 0, &it, NULL);
}

static void handle(rcvid_t rcvid, const ota_msg_t *msg,
                   const struct _msg_info *info) {
    char id[OTA_PKG_ID_MAX];
    int rc;

    if (msg->type != (uint16_t)OTA_MSG_LIST &&
        msg->type != (uint16_t)OTA_MSG_AUDIT &&
        (size_t)info->msglen < sizeof(ota_msg_id_t)) {
        (void)MsgError(rcvid, EBADMSG);
        return;
    }
    if (msg->type != (uint16_t)OTA_MSG_LIST &&
        msg->type != (uint16_t)OTA_MSG_AUDIT) {
        (void)memcpy(id, msg->id.id, sizeof(id));
        id[sizeof(id) - 1u] = '\0';
    }
    switch (msg->type) {
        case OTA_MSG_LIST: {
            ota_list_reply_t rep;
            (void)memset(&rep, 0, sizeof(rep));
            rc = ota_engine_list(&g_engine, rep.ids, OTA_MAX_PKGS);
            rep.count = rc > 0 ? (uint32_t)rc : 0u;
            (void)MsgReply(rcvid, EOK, &rep, sizeof(rep));
            break;
        }
        case OTA_MSG_GET: {
            ota_pkg_info_t p;
            rc = ota_engine_get(&g_engine, id, &p);
            if (rc != 0) {
                (void)MsgError(rcvid, -rc);
            } else {
                (void)MsgReply(rcvid, EOK, &p, sizeof(p));
            }
            break;
        }
        case OTA_MSG_APP_STATUS: {
            ota_app_status_t st;
            rc = ota_engine_app_status(&g_engine, id, &st);
            if (rc != 0) {
                (void)MsgError(rcvid, -rc);
            } else {
                (void)MsgReply(rcvid, EOK, &st, sizeof(st));
            }
            break;
        }
        case OTA_MSG_AUDIT: {
            static ota_audit_reply_t rep;
            (void)memset(&rep, 0, sizeof(rep));
            rep.count = (uint32_t)ota_engine_audit_get(&g_engine, rep.recs,
                                                       OTA_AUDIT_MAX);
            (void)MsgReply(rcvid, EOK, &rep, sizeof(rep));
            break;
        }
        case OTA_MSG_ACTION: {
            /* Audit identity: what the caller says (gateway: peer, auth) + what
             * the kernel says. */
            struct _client_info ci;
            char client[OTA_CLIENT_MAX], said[OTA_CLIENT_MAX] = {0};
            int uid = ConnectClientInfo(info->scoid, &ci, 0) != -1
                          ? (int)ci.cred.euid
                          : -1;

            if ((size_t)info->msglen >= sizeof(ota_msg_action_t)) {
                (void)memcpy(said, msg->action.client, sizeof(said));
                said[sizeof(said) - 1u] = '\0';
            }
            (void)snprintf(client, sizeof(client), "%.40s%suid=%d pid=%d", said,
                           (said[0] != '\0') ? " " : "", uid, (int)info->pid);
            if (uid != g_client_uid) {
                ota_engine_audit(&g_engine, id, NULL, "rejected", "EPERM",
                                 client, "caller uid not allowed");
                (void)MsgError(rcvid, EPERM);
                break;
            }
            rc = ota_engine_action_by(&g_engine, id, msg->hdr.op, client);
            if (rc != 0) {
                (void)MsgError(rcvid, -rc);
            } else {
                (void)MsgReply(rcvid, EOK, NULL, 0);
            }
            break;
        }
        default:
            (void)MsgError(rcvid, ENOSYS);
            break;
    }
}

int main(int argc, char **argv) {
    const char *root = "/data/sovd", *pubkey = NULL;
    long tick_ms = 100, uid = 0, ready = 3000, hang = 600;
    ota_engine_cfg_t cfg;
    ota_platform_t p;
    name_attach_t *attach;
    char keypath[300];
    int rc;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int bad = 0;

        if (strncmp(a, "--root=", 7) == 0) {
            root = a + 7;
        } else if (strncmp(a, "--pubkey=", 9) == 0) {
            pubkey = a + 9;
        } else if (strncmp(a, "--tick-ms=", 10) == 0) {
            bad = parse_long(a + 10, 10, 999, &tick_ms);
        } else if (strncmp(a, "--client-uid=", 13) == 0) {
            bad = parse_long(a + 13, 0, 1000000, &uid);
        } else if (strncmp(a, "--ready-ms=", 11) == 0) {
            bad = parse_long(a + 11, 100, 60000, &ready);
        } else if (strncmp(a, "--hang-ms=", 10) == 0) {
            bad = parse_long(a + 10, 100, 60000, &hang);
        } else {
            bad = 1;
        }
        if (bad != 0) {
            (void)fprintf(stderr,
                          "usage: %s [--root=DIR] [--pubkey=FILE] "
                          "[--tick-ms=N] [--client-uid=N]"
                          " [--ready-ms=N] [--hang-ms=N]\n",
                          argv[0]);
            return EXIT_FAILURE;
        }
    }
    g_client_uid = (int)uid;
    ota_qnx_log_init();

    ota_engine_cfg_defaults(&cfg);
    cfg.ready_timeout_ms = (uint32_t)ready;
    cfg.hang_ms = (uint32_t)hang;
    (void)snprintf(cfg.packages_dir, sizeof(cfg.packages_dir), "%s/packages",
                   root);
    (void)snprintf(cfg.state_dir, sizeof(cfg.state_dir), "%s/ota", root);
    (void)snprintf(cfg.config_dir, sizeof(cfg.config_dir), "%s/etc/ecu", root);
    (void)snprintf(cfg.factory_exe, sizeof(cfg.factory_exe),
                   "%s/bin/ecu-worker", root);
    if (pubkey == NULL) {
        (void)snprintf(keypath, sizeof(keypath), "%s/etc/ota/pubkey.hex", root);
        pubkey = keypath;
    }
    if ((rc = load_pubkey(pubkey, cfg.pubkey)) != 0) {
        (void)fprintf(stderr, "%s: cannot load package signing key %s: %s\n",
                      argv[0], pubkey, strerror(-rc));
        return EXIT_FAILURE;
    }

    /* Attach first: a second ota-core instance fails here with EEXIST. */
    attach = name_attach(NULL, OTA_SERVICE_NAME, 0);
    if (attach == NULL) {
        (void)fprintf(stderr, "%s: name_attach(%s) failed: %s\n", argv[0],
                      OTA_SERVICE_NAME, strerror(errno));
        return EXIT_FAILURE;
    }
    if (ota_qnx_platform(&p, attach->chid) != 0) {
        (void)printf("ota-core: HAM supervision enabled\n");
    } else {
        (void)printf(
            "ota-core: HAM not available, supervising with waitpid() and "
            "pings\n");
    }
    if ((rc = ota_engine_init(&g_engine, &cfg, &p)) != 0) {
        (void)fprintf(stderr, "%s: initialisation failed: %s\n", argv[0],
                      strerror(-rc));
        return EXIT_FAILURE;
    }
    if (start_tick_timer(attach->chid, tick_ms) != 0) {
        (void)fprintf(stderr, "%s: tick timer failed: %s\n", argv[0],
                      strerror(errno));
        return EXIT_FAILURE;
    }
    (void)printf("ota-core: %d apps, packages in %s\n", g_engine.napps,
                 cfg.packages_dir);
    (void)fflush(stdout);

    for (;;) {
        ota_msg_t msg;
        struct _msg_info info;
        rcvid_t rcvid = MsgReceive(attach->chid, &msg, sizeof(msg), &info);

        if (rcvid == -1) {
            /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
             * MsgReceive() on failure */
            if (errno == EINTR) {
                continue;
            }
            (void)fprintf(stderr, "ota-core: MsgReceive failed: %s\n",
                          strerror(errno));
            return EXIT_FAILURE;
        }
        if (rcvid == 0) {
            if (msg.pulse.code == TICK_PULSE_CODE) {
                ota_engine_tick(&g_engine);
            } else if (msg.pulse.code == OTA_HAM_PULSE_CODE) {
                uint32_t v = (uint32_t)msg.pulse.value.sival_int;
                uint32_t app_index = (v >> 8u) & 0xffu;
                uint32_t slot = (v >> 4u) & 0xfu;
                uint32_t kind = v & 0xfu;

                if (ota_qnx_pulse_from_ham(msg.pulse.scoid) != 0) {
                    ota_engine_notify(&g_engine, (int)app_index, (uint8_t)slot,
                                      (int)kind);
                } else {
                    (void)fprintf(stderr,
                                  "ota-core: ignoring supervisor pulse not "
                                  "sent by HAM\n");
                }
            } else if (msg.pulse.code == _PULSE_CODE_DISCONNECT) {
                (void)ConnectDetach(msg.pulse.scoid);
            } else {
                /* other pulses: ignored */
            }
            continue;
        }
        if (msg.type == _IO_CONNECT) {
            (void)MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }
        if (msg.type <= _IO_MAX) {
            (void)MsgError(rcvid, ENOSYS);
            continue;
        }
        handle(rcvid, &msg, &info);
    }
}
