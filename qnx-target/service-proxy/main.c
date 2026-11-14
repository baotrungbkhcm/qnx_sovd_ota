/*
 * service-proxy: owns /dev/ecu/<app> and forwards client requests to the
 * active worker slot (/dev/name/local/ecu/<app>/<A|B>) with native messages.
 *
 * Clients keep their file descriptors across worker updates: ota-core sends
 * DCMD_ECU_PROXY_SWITCH and the proxy swaps its connection id. The proxy is
 * single-threaded, so no client request is in flight while the switch happens.
 *
 * Client interface:
 *   cat /dev/ecu/bms                  -> JSON snapshot (meta + signals)
 *   echo "gear=D; target_speed_kph=50" > /dev/ecu/vcu
 *   devctl(DCMD_ECU_GET_DATA | SET_SIGNAL | GET_META | SELFTEST | PROXY_STATUS)
 *   devctl(DCMD_ECU_PROXY_SWITCH)     -> ota-core only (euid == ota_uid)
 *
 * Workers are accepted only if they run as the app's uid (--uid or "uid" in the
 * app config).
 *
 * Usage: service-proxy --config=<app config> | --app=<id> [--uid=N]
 *                      [--slot=A|B] [--timeout_ms=N] [--ota_uid=N]
 */
struct proxy_ocb;
#define IOFUNC_OCB_T struct proxy_ocb
#define RESMGR_OCB_T struct proxy_ocb

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#include <sys/slog2.h>
#include <sys/stat.h>

#include "ecu_common.h"
#include "ecu_config.h"
#include "ecu_peer.h"
#include "ecu_proto.h"

#define NS_PER_MS 1000000ULL
#define NS_PER_S 1000000000ULL
#define WRITE_MAX 1024
#define MSG_MAX_SIZE 8192

typedef struct proxy_ocb {
    iofunc_ocb_t hdr; /* must be first */
    int snap_len;
    char snap[ECU_JSON_MAX];
} proxy_ocb_t;

/* iofunc_* helpers take the base OCB; the extended OCB starts with it. */
#define BASE_OCB(o) ((void *)(o))

static ecu_config_t g_cfg;
static int g_coid = -1;
static ecu_proxy_status_t g_status;
static slog2_buffer_t g_log;
static char g_log_name[48];

#define LOG(sev, ...) (void)slog2f(g_log, 0, (sev), __VA_ARGS__)

static uint64_t now_ns(void) {
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
}

static long send_with_timeout(int coid, const void *smsg, size_t slen,
                              void *rmsg, size_t rlen, uint32_t timeout_ms) {
    uint64_t timeout = (uint64_t)timeout_ms * NS_PER_MS;

    (void)TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                       NULL, &timeout, NULL);
    return MsgSend(coid, smsg, slen, rmsg, rlen);
}

/*
 * Open and verify a worker slot. Returns a coid or a negative errno. The worker
 * name is free for anyone to attach, so besides its reply (app, slot) the
 * kernel's view counts: the server must run as the app's uid (g_cfg.uid, from
 * the app config). Checked after the ping: a worker answers only once it has
 * reached its final uid.
 */
static int connect_slot(uint8_t slot, uint32_t timeout_ms) {
    char name[64];
    ecu_msg_hdr_t ping = {.type = ECU_MSG_PING};
    ecu_meta_t meta;
    pid_t pid = -1;
    int coid, err, euid = -1;

    (void)snprintf(name, sizeof(name), ECU_NAME_FMT, g_cfg.app,
                   ecu_slot_char(slot));
    coid = name_open(name, 0);
    if (coid == -1) {
        return -errno;
    }
    if (send_with_timeout(coid, &ping, sizeof(ping), &meta, sizeof(meta),
                          timeout_ms) == -1) {
        err = errno;
        (void)name_close(coid);
        return -err;
    }
    if (strncmp(meta.app, g_cfg.app, sizeof(meta.app)) != 0 ||
        meta.slot != slot) {
        LOG(SLOG2_ERROR, "worker at %s reports app '%.*s' slot %c", name,
            (int)sizeof(meta.app), meta.app, ecu_slot_char(meta.slot));
        (void)name_close(coid);
        return -EPROTO;
    }
    err = ecu_server_verify(coid, g_cfg.uid, &pid, &euid);
    if (err != 0) {
        LOG(SLOG2_ERROR,
            "security: worker at %s (pid %d, uid %d) refused, expected uid %d: "
            "%s",
            name, (int)pid, euid, g_cfg.uid, strerror(-err));
        (void)name_close(coid);
        return err;
    }
    return coid;
}

static void set_connected(int connected) {
    if (g_status.connected != (uint8_t)connected) {
        g_status.connected = (uint8_t)connected;
        LOG((connected != 0) ? SLOG2_INFO : SLOG2_WARNING, "worker slot %c %s",
            ecu_slot_char(g_status.active_slot),
            (connected != 0) ? "connected" : "lost");
    }
}

/*
 * Forward one request to the active worker. Returns 0 or a negative errno.
 * Errors set by the worker with MsgError() are passed through unchanged;
 * transport failures are reported to the client as EAGAIN.
 */
static int forward(const void *smsg, size_t slen, void *rmsg, size_t rlen) {
    int err, rc;

    if (g_coid == -1) {
        int coid = connect_slot(g_status.active_slot, g_cfg.timeout_ms);
        if (coid < 0) {
            g_status.forward_errors++;
            set_connected(0);
            return -EAGAIN;
        }
        g_coid = coid;
        set_connected(1);
    }
    g_status.forwards++;
    if (send_with_timeout(g_coid, smsg, slen, rmsg, rlen, g_cfg.timeout_ms) !=
        -1) {
        return 0;
    }
    err = errno;
    switch (err) {
        case ESRCH:
        case EBADF:
            /* Worker gone: reconnect lazily, e.g. after HAM restarted it. */
            (void)name_close(g_coid);
            g_coid = -1;
            set_connected(0);
            g_status.forward_errors++;
            rc = -EAGAIN;
            break;
        case ETIMEDOUT:
        case EINTR:
            g_status.forward_errors++;
            rc = -EAGAIN;
            break;
        default:
            rc = -err;
            break;
    }
    return rc;
}

static int client_is_ota(resmgr_context_t *ctp) {
    struct _client_info ci;

    if (ConnectClientInfo(ctp->info.scoid, &ci, 0) == -1) {
        return 0;
    }
    return (int)ci.cred.euid == g_cfg.ota_uid;
}

static int do_switch(resmgr_context_t *ctp, const ecu_switch_req_t *req) {
    uint64_t t0 = now_ns();
    int coid;

    if (client_is_ota(ctp) == 0) {
        LOG(SLOG2_WARNING, "switch request from pid %d rejected",
            ctp->info.pid);
        return EPERM;
    }
    if (req->slot != (uint8_t)ECU_SLOT_A && req->slot != (uint8_t)ECU_SLOT_B) {
        return EINVAL;
    }
    coid = connect_slot(req->slot, (req->timeout_ms != 0u) ? req->timeout_ms
                                                           : g_cfg.timeout_ms);
    if (coid < 0) {
        LOG(SLOG2_ERROR, "switch to slot %c failed: %s",
            ecu_slot_char(req->slot), strerror(-coid));
        return -coid;
    }
    if (g_coid != -1) {
        (void)name_close(g_coid);
    }
    g_coid = coid;
    g_status.active_slot = req->slot;
    g_status.switch_count++;
    g_status.last_switch_ns = now_ns() - t0;
    g_status.connected = 1;
    LOG(SLOG2_INFO, "switched to slot %c in %llu ns", ecu_slot_char(req->slot),
        (unsigned long long)g_status.last_switch_ns);
    return EOK;
}

static int refresh_snapshot(proxy_ocb_t *ocb) {
    ecu_msg_hdr_t req;
    ecu_meta_t meta;
    ecu_data_t data;
    int rc, n;

    (void)memset(&req, 0, sizeof(req));
    req.type = ECU_MSG_PING;
    if ((rc = forward(&req, sizeof(req), &meta, sizeof(meta))) != 0) {
        return -rc;
    }
    req.type = ECU_MSG_GET_DATA;
    if ((rc = forward(&req, sizeof(req), &data, sizeof(data))) != 0) {
        return -rc;
    }
    n = ecu_format_json(&meta, &data, ocb->snap, sizeof(ocb->snap));
    if (n < 0) {
        return EOVERFLOW;
    }
    ocb->snap_len = n;
    return EOK;
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, proxy_ocb_t *ocb) {
    size_t nbytes;
    off_t off;
    int status;

    if ((status = iofunc_read_verify(ctp, msg, BASE_OCB(ocb), NULL)) != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    /* Each read from offset 0 takes a fresh, consistent snapshot. */
    if (ocb->hdr.offset == 0) {
        status = refresh_snapshot(ocb);
        if (status != EOK) {
            return status;
        }
    }
    off = ocb->hdr.offset;
    if (off < ocb->snap_len) {
        off_t left = (off_t)ocb->snap_len - off;

        nbytes = (size_t)left;
    } else {
        nbytes = 0u;
    }
    if (nbytes > msg->i.nbytes) {
        nbytes = msg->i.nbytes;
    }
    _IO_SET_READ_NBYTES(ctp, nbytes);
    if (nbytes == 0u) {
        return _RESMGR_NPARTS(0);
    }
    ocb->hdr.offset += (off_t)nbytes;
    ocb->hdr.attr->flags |= IOFUNC_ATTR_ATIME;
    return _RESMGR_PTR(ctp, ocb->snap + off, nbytes);
}

static int set_signal_cb(const ecu_signal_set_t *set, void *user) {
    ecu_msg_set_signal_t m;

    (void)user;
    (void)memset(&m, 0, sizeof(m));
    m.hdr.type = ECU_MSG_SET_SIGNAL;
    m.set = *set;
    return forward(&m, sizeof(m), NULL, 0);
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, proxy_ocb_t *ocb) {
    char buf[WRITE_MAX];
    size_t nbytes;
    int status;

    if ((status = iofunc_write_verify(ctp, msg, BASE_OCB(ocb), NULL)) != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    nbytes = _IO_WRITE_GET_NBYTES(msg);
    if (nbytes > sizeof(buf)) {
        return EFBIG;
    }
    if (resmgr_msgget(ctp, buf, nbytes, sizeof(msg->i)) != (ssize_t)nbytes) {
        return EFAULT;
    }
    /* Assignments are applied in order; on error the earlier ones stay applied.
     */
    status = ecu_parse_assignments(buf, nbytes, set_signal_cb, NULL);
    if (status < 0) {
        return -status;
    }
    _IO_SET_WRITE_NBYTES(ctp, nbytes);
    ocb->hdr.attr->flags |= IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME;
    return _RESMGR_NPARTS(0);
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg,
                     proxy_ocb_t *ocb) {
    void *data = _DEVCTL_DATA(msg->i);
    size_t msglen = ctp->info.msglen > 0 ? (size_t)ctp->info.msglen
                                         : 0u; /* signed on QNX 8 */
    size_t in_len = msglen > sizeof(msg->i) ? msglen - sizeof(msg->i) : 0u;
    ecu_msg_hdr_t req;
    size_t out_len = 0;
    int status;

    status = iofunc_devctl_default(ctp, msg, BASE_OCB(ocb));
    if (status != _RESMGR_DEFAULT) {
        return status;
    }
    (void)memset(&req, 0, sizeof(req));

#define NEED_OUT(type)                      \
    do {                                    \
        if (msg->i.nbytes < sizeof(type)) { \
            return EINVAL;                  \
        }                                   \
    } while (0)
#define NEED_IN(type)                \
    do {                             \
        if (in_len < sizeof(type)) { \
            return EINVAL;           \
        }                            \
    } while (0)

    switch (msg->i.dcmd) {
        case DCMD_ECU_GET_DATA:
            NEED_OUT(ecu_data_t);
            req.type = ECU_MSG_GET_DATA;
            status = -forward(&req, sizeof(req), data, sizeof(ecu_data_t));
            out_len = sizeof(ecu_data_t);
            break;
        case DCMD_ECU_GET_META:
            NEED_OUT(ecu_meta_t);
            req.type = ECU_MSG_PING;
            status = -forward(&req, sizeof(req), data, sizeof(ecu_meta_t));
            out_len = sizeof(ecu_meta_t);
            break;
        case DCMD_ECU_SELFTEST:
            NEED_OUT(ecu_selftest_t);
            req.type = ECU_MSG_SELFTEST;
            status = -forward(&req, sizeof(req), data, sizeof(ecu_selftest_t));
            out_len = sizeof(ecu_selftest_t);
            break;
        case DCMD_ECU_SET_SIGNAL: {
            ecu_signal_set_t set;
            NEED_IN(ecu_signal_set_t);
            if (((uint32_t)ocb->hdr.ioflag & (uint32_t)_IO_FLAG_WR) == 0u) {
                return EBADF;
            }
            (void)memcpy(&set, data, sizeof(set));
            set.id[ECU_SIGNAL_ID_MAX - 1] = '\0';
            status = -set_signal_cb(&set, NULL);
            break;
        }
        case DCMD_ECU_PROXY_SWITCH: {
            ecu_switch_req_t sw;
            NEED_IN(ecu_switch_req_t);
            (void)memcpy(&sw, data, sizeof(sw));
            status = do_switch(ctp, &sw);
            break;
        }
        case DCMD_ECU_PROXY_STATUS:
            NEED_OUT(ecu_proxy_status_t);
            (void)memcpy(data, &g_status, sizeof(g_status));
            out_len = sizeof(g_status);
            status = EOK;
            break;
        default:
            status = ENOTTY;
            break;
    }
#undef NEED_OUT
#undef NEED_IN

    if (status != EOK) {
        return status;
    }
    (void)memset(&msg->o, 0, sizeof(msg->o));
    msg->o.nbytes = (uint32_t)out_len;
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + out_len);
}

static proxy_ocb_t *ocb_calloc(resmgr_context_t *ctp, iofunc_attr_t *attr) {
    (void)ctp;
    (void)attr;
    return calloc(1, sizeof(proxy_ocb_t));
}

static void ocb_free(proxy_ocb_t *ocb) { free(ocb); }

static void log_init(void) {
    slog2_buffer_set_config_t cfg;

    (void)memset(&cfg, 0, sizeof(cfg));
    (void)snprintf(g_log_name, sizeof(g_log_name), "ecu-proxy-%s", g_cfg.app);
    cfg.buffer_set_name = g_log_name;
    cfg.num_buffers = 1;
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "main";
    cfg.buffer_config[0].num_pages = 2;
    if (slog2_register(&cfg, &g_log, 0) == -1) {
        (void)fprintf(stderr, "%s: slog2_register failed: %s\n", g_log_name,
                      strerror(errno));
        g_log = NULL;
    }
}

int main(int argc, char **argv) {
    static resmgr_connect_funcs_t connect_funcs;
    static resmgr_io_funcs_t io_funcs;
    static iofunc_attr_t attr;
    static iofunc_funcs_t ocb_funcs = {
        .nfuncs = _IOFUNC_NFUNCS,
        .ocb_calloc = ocb_calloc,
        .ocb_free = ocb_free,
    };
    static iofunc_mount_t mountpoint = {.funcs = &ocb_funcs};
    resmgr_attr_t rattr;
    dispatch_t *dpp;
    resmgr_context_t *ctp;
    char path[64];
    const char *why = NULL;
    int bad = 0, invalid = 0, rc, coid;

    ecu_config_defaults(&g_cfg);
    rc = ecu_config_apply_args(&g_cfg, argc, argv, &bad);
    if (rc == 0) {
        invalid = ecu_config_validate(&g_cfg, &why);
    }
    if (rc != 0 || invalid != 0) {
        (void)fprintf(stderr,
                      "%s: %s\nusage: %s --config=<app config> | --app=<id> "
                      "[--uid=N] [--slot=A|B]"
                      " [--timeout_ms=N] [--ota_uid=N]\n",
                      argv[0], (rc != 0) ? strerror(-rc) : why, argv[0]);
        return EXIT_FAILURE;
    }
    if (g_cfg.uid == 0) {
        (void)fprintf(stderr,
                      "%s: no worker uid configured: only workers running as "
                      "root are accepted\n",
                      argv[0]);
    }
    log_init();
    (void)snprintf(g_status.app, sizeof(g_status.app), "%s", g_cfg.app);
    g_status.active_slot = g_cfg.slot;

    coid = connect_slot(g_cfg.slot, g_cfg.timeout_ms);
    if (coid >= 0) {
        g_coid = coid;
        set_connected(1);
    } else {
        LOG(SLOG2_WARNING, "worker slot %c not available yet: %s",
            ecu_slot_char(g_cfg.slot), strerror(-coid));
    }

    if ((dpp = dispatch_create()) == NULL) {
        (void)fprintf(stderr, "%s: dispatch_create failed: %s\n", argv[0],
                      strerror(errno));
        return EXIT_FAILURE;
    }
    (void)memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 1;
    rattr.msg_max_size = MSG_MAX_SIZE;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS,
                     &io_funcs);
    io_funcs.read = io_read;
    io_funcs.write = io_write;
    io_funcs.devctl = io_devctl;

    /* Everyone may read; only owner (root) may write commands. Narrowed further
     * by secpol. */
    iofunc_attr_init(&attr, S_IFCHR | S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH,
                     NULL, NULL);
    attr.mount = &mountpoint;

    (void)snprintf(path, sizeof(path), ECU_DEV_DIR "/%s", g_cfg.app);
    if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &connect_funcs,
                      &io_funcs, &attr) == -1) {
        (void)fprintf(stderr, "%s: resmgr_attach(%s) failed: %s\n", argv[0],
                      path, strerror(errno));
        return EXIT_FAILURE;
    }
    LOG(SLOG2_INFO, "serving %s -> slot %c (timeout %u ms)", path,
        ecu_slot_char(g_cfg.slot), g_cfg.timeout_ms);

    ctp = resmgr_context_alloc(dpp);
    for (;;) {
        if ((ctp = resmgr_block(ctp)) == NULL) {
            LOG(SLOG2_CRITICAL, "resmgr_block failed: %s", strerror(errno));
            return EXIT_FAILURE;
        }
        (void)resmgr_handler(ctp);
    }
}
