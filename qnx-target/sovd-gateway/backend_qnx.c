/*
 * QNX backend: reaches every vehicle function through its service-proxy
 * (/dev/ecu/<app>, devctl) and reads its logs from slogger2 (libslog2parse).
 * The gateway never talks to workers directly, so it is unaffected by updates.
 */
#include <devctl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/slog2.h>
#include <sys/syspage.h>
#include <sys/utsname.h>
#include <slog2_parse.h>
#include <time.h>
#include <unistd.h>

#include "ecu_proto.h"
#include "ecu_sort.h"
#include "sovd_backend.h"

#define SLOG2_DIR "/dev/shmem/slogger2"
#define OTA_TIMEOUT_NS (2000ULL * 1000000ULL)
/*
 * ota-core answers an action once it is validated; verification runs in its
 * background thread, so a request waits only while ota-core finishes a tick
 * (e.g. installing a slot). The gateway is single-threaded: these bounds are
 * what it can block for. They hold because ota-core replies promptly; the
 * timeout itself cannot end a REPLY-blocked send.
 */
#define OTA_ACTION_TIMEOUT_NS (5000ULL * 1000000ULL)

static int g_ota_coid = -1;

static int open_app(const char *app, int flags) {
    char path[64];
    int fd;

    if (ecu_app_id_valid(app) == 0) {
        return -ENOENT;
    }
    (void)snprintf(path, sizeof(path), ECU_DEV_DIR "/%s", app);
    fd = open(path, flags);
    return fd == -1 ? -errno : fd;
}

/* devctl() returns an errno value (EOK on success), it does not set errno. */
static int app_devctl(const char *app, int flags, int dcmd, void *data,
                      size_t len) {
    int fd = open_app(app, flags);
    int rc;

    if (fd < 0) {
        return fd;
    }
    rc = devctl(fd, dcmd, data, len, NULL);
    (void)close(fd);
    return rc == EOK ? 0 : -rc;
}

static int cmp_ids(const void *a, const void *b) {
    return strcmp((const char *)a, (const char *)b);
}

static int list_apps(void *ctx, char (*ids)[ECU_APP_ID_MAX], int max) {
    DIR *d = opendir(ECU_DEV_DIR);
    struct dirent *e;
    int n = 0;

    (void)ctx;
    if (d == NULL) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * opendir() on failure */
        return errno == ENOENT ? 0 : -errno; /* no proxy running yet */
    }
    while (n < max) {
        e = readdir(d);
        if (e == NULL) {
            break;
        }
        if (ecu_app_id_valid(e->d_name) != 0) {
            (void)snprintf(ids[n++], ECU_APP_ID_MAX, "%s", e->d_name);
        }
    }
    (void)closedir(d);
    ecu_sort(ids, (size_t)n, ECU_APP_ID_MAX, cmp_ids);
    return n;
}

static int get_meta(void *ctx, const char *app, ecu_meta_t *out) {
    (void)ctx;
    return app_devctl(app, O_RDONLY, DCMD_ECU_GET_META, out, sizeof(*out));
}

static int get_data(void *ctx, const char *app, ecu_data_t *out) {
    (void)ctx;
    return app_devctl(app, O_RDONLY, DCMD_ECU_GET_DATA, out, sizeof(*out));
}

static int set_signal(void *ctx, const char *app, const ecu_signal_set_t *set) {
    ecu_signal_set_t copy;

    (void)ctx;
    copy = *set;
    return app_devctl(app, O_RDWR, DCMD_ECU_SET_SIGNAL, &copy, sizeof(copy));
}

static int selftest(void *ctx, const char *app, ecu_selftest_t *out) {
    (void)ctx;
    return app_devctl(app, O_RDONLY, DCMD_ECU_SELFTEST, out, sizeof(*out));
}

static int proxy_status(void *ctx, const char *app, ecu_proxy_status_t *out) {
    (void)ctx;
    return app_devctl(app, O_RDONLY, DCMD_ECU_PROXY_STATUS, out, sizeof(*out));
}

typedef struct {
    sovd_log_cb cb;
    void *user;
    uint64_t now_rt_ns;
    uint64_t now_cycles;
    uint64_t cycles_per_sec;
    int stopped;
} parse_ctx_t;

static int map_severity(uint8_t s) {
    int lvl;

    switch (s) {
        case SLOG2_SHUTDOWN:
        case SLOG2_CRITICAL:
            lvl = SOVD_LOG_FATAL;
            break;
        case SLOG2_ERROR:
            lvl = SOVD_LOG_ERROR;
            break;
        case SLOG2_WARNING:
            lvl = SOVD_LOG_WARN;
            break;
        case SLOG2_NOTICE:
        case SLOG2_INFO:
            lvl = SOVD_LOG_INFO;
            break;
        default:
            lvl = SOVD_LOG_DEBUG;
            break;
    }
    return lvl;
}

static int on_packet(slog2_packet_info_t *info, void *payload, void *param) {
    parse_ctx_t *pc = param;
    sovd_log_entry_t e;
    size_t n;

    if (pc->stopped != 0 || info->data_type != SLOG2_TYPE_ASCII_STRING) {
        return 0;
    }
    (void)memset(&e, 0, sizeof(e));
    /* slog2 timestamps are ClockCycles() values: convert relative to now. */
    if (pc->cycles_per_sec != 0u && info->timestamp <= pc->now_cycles) {
        uint64_t age_cycles = pc->now_cycles - info->timestamp;
        double age = (double)age_cycles * 1e9 / (double)pc->cycles_per_sec;
        uint64_t age_ns = (uint64_t)age;
        e.realtime_ns = age_ns < pc->now_rt_ns ? pc->now_rt_ns - age_ns : 0u;
    } else {
        e.realtime_ns = pc->now_rt_ns;
    }
    e.severity = map_severity(info->severity);
    (void)snprintf(e.context, sizeof(e.context), "%.*s",
                   (int)sizeof(e.context) - 1, info->file_name);
    n = info->data_size < sizeof(e.msg) - 1u ? info->data_size
                                             : sizeof(e.msg) - 1u;
    (void)memcpy(e.msg, payload, n);
    e.msg[n] = '\0';
    if (pc->cb(&e, pc->user) != 0) {
        pc->stopped = 1;
    }
    return 0;
}

/* match: comma-separated slog2 buffer set names. */
static int parse_logs(char *match, sovd_log_cb cb, void *user) {
    char dir[sizeof(SLOG2_DIR)];
    slog2_packet_info_t info = SLOG2_PACKET_INFO_INIT;
    parse_ctx_t pc;
    struct timespec ts;

    (void)snprintf(dir, sizeof(dir), "%s", SLOG2_DIR);
    (void)memset(&pc, 0, sizeof(pc));
    pc.cb = cb;
    pc.user = user;
    (void)clock_gettime(CLOCK_REALTIME, &ts);
    pc.now_rt_ns = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
    pc.now_cycles = ClockCycles();
    pc.cycles_per_sec = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (slog2_parse_all(0, dir, match, &info, on_packet, &pc) == -1) {
        return (errno != 0) ? -errno : -EIO;
    }
    return 0;
}

static int read_logs(void *ctx, const char *app, sovd_log_cb cb, void *user) {
    char match[3 * 32];

    (void)ctx;
    if (ecu_app_id_valid(app) == 0) {
        return -ENOENT;
    }
    /* Buffer sets registered by ecu-worker (both slots) and service-proxy. */
    (void)snprintf(match, sizeof(match), "ecu-%s-A,ecu-%s-B,ecu-proxy-%s", app,
                   app, app);
    return parse_logs(match, cb, user);
}

static int read_system_logs(void *ctx, sovd_log_cb cb, void *user) {
    char match[sizeof("ota-core")];

    (void)ctx;
    (void)snprintf(match, sizeof(match), "%s", "ota-core");
    return parse_logs(match, cb, user);
}

static int host_info(void *ctx, sovd_host_info_t *h) {
    struct utsname u;
    struct timespec ts;

    (void)ctx;
    (void)memset(h, 0, sizeof(*h));
    if (uname(&u) == 0) {
        (void)snprintf(h->os_name, sizeof(h->os_name), "%.31s", u.sysname);
        (void)snprintf(h->os_release, sizeof(h->os_release), "%.31s",
                       u.release);
        (void)snprintf(h->machine, sizeof(h->machine), "%.31s", u.machine);
        (void)snprintf(h->hostname, sizeof(h->hostname), "%.63s", u.nodename);
    }
    h->num_cpus = _syspage_ptr->num_cpu;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    h->uptime_ms =
        (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
    return 0;
}

/* ---- ota-core: native messages to /dev/name/local/ota-core ---- */

static int ota_send_t(const void *smsg, size_t slen, void *rmsg, size_t rlen,
                      uint64_t timeout) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (g_ota_coid == -1) {
            g_ota_coid = name_open(OTA_SERVICE_NAME, 0);
            if (g_ota_coid == -1) {
                return -EAGAIN; /* ota-core not running */
            }
        }
        int err;

        (void)TimerTimeout(CLOCK_MONOTONIC,
                           _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL,
                           &timeout, NULL);
        if (MsgSend(g_ota_coid, smsg, slen, rmsg, rlen) != -1) {
            return 0;
        }
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * MsgSend() on failure */
        err = errno;
        if (err != EBADF && err != ESRCH) {
            return -err;
        }
        (void)name_close(g_ota_coid); /* ota-core restarted: reconnect once */
        g_ota_coid = -1;
    }
    return -EAGAIN;
}

static int ota_send(const void *smsg, size_t slen, void *rmsg, size_t rlen) {
    int rc = ota_send_t(smsg, slen, rmsg, rlen, OTA_TIMEOUT_NS);
    return rc == -ETIMEDOUT ? -EAGAIN : rc;
}

static int ota_list(void *ctx, char (*ids)[OTA_PKG_ID_MAX], int max) {
    ecu_msg_hdr_t req = {.type = OTA_MSG_LIST};
    ota_list_reply_t rep;
    int rc, n;

    (void)ctx;
    if ((rc = ota_send(&req, sizeof(req), &rep, sizeof(rep))) != 0) {
        return rc;
    }
    n = rep.count < (uint32_t)max ? (int)rep.count : max;
    for (int i = 0; i < n; i++) {
        (void)snprintf(ids[i], OTA_PKG_ID_MAX, "%.*s", OTA_PKG_ID_MAX - 1,
                       rep.ids[i]);
    }
    return n;
}

static int ota_req(uint16_t type, uint16_t op, const char *id, void *reply,
                   size_t rlen) {
    ota_msg_id_t req;

    (void)memset(&req, 0, sizeof(req));
    req.hdr.type = type;
    req.hdr.op = op;
    (void)snprintf(req.id, sizeof(req.id), "%s", id);
    return ota_send(&req, sizeof(req), reply, rlen);
}

static int ota_get(void *ctx, const char *id, ota_pkg_info_t *out) {
    (void)ctx;
    return ota_req(OTA_MSG_GET, 0, id, out, sizeof(*out));
}

static int ota_action(void *ctx, const char *id, int op, const char *client) {
    ota_msg_action_t req;

    (void)ctx;
    (void)memset(&req, 0, sizeof(req));
    req.hdr.type = OTA_MSG_ACTION;
    req.hdr.op = (uint16_t)op;
    (void)snprintf(req.id, sizeof(req.id), "%s", id);
    (void)snprintf(req.client, sizeof(req.client), "%s",
                   (client != NULL) ? client : "");
    /* -ETIMEDOUT: ota-core may still be working on it (reported as 504, see
     * /status). */
    return ota_send_t(&req, sizeof(req), NULL, 0, OTA_ACTION_TIMEOUT_NS);
}

static int ota_audit(void *ctx, ota_audit_rec_t *out, int max) {
    static ota_audit_reply_t rep;
    ecu_msg_hdr_t req = {.type = OTA_MSG_AUDIT};
    int rc, n;

    (void)ctx;
    if ((rc = ota_send(&req, sizeof(req), &rep, sizeof(rep))) != 0) {
        return rc;
    }
    n = rep.count < (uint32_t)max ? (int)rep.count : max;
    if (n > OTA_AUDIT_MAX) {
        n = OTA_AUDIT_MAX;
    }
    (void)memcpy(out, rep.recs, (size_t)n * sizeof(*out));
    return n;
}

static int ota_app_status(void *ctx, const char *app, ota_app_status_t *out) {
    (void)ctx;
    return ota_req(OTA_MSG_APP_STATUS, 0, app, out, sizeof(*out));
}

int sovd_backend_init(sovd_backend_t *b, const sovd_backend_opts_t *opts) {
    (void)opts;
    (void)memset(b, 0, sizeof(*b));
    b->list_apps = list_apps;
    b->get_meta = get_meta;
    b->get_data = get_data;
    b->set_signal = set_signal;
    b->selftest = selftest;
    b->proxy_status = proxy_status;
    b->read_logs = read_logs;
    b->read_system_logs = read_system_logs;
    b->host_info = host_info;
    b->ota_list = ota_list;
    b->ota_get = ota_get;
    b->ota_action = ota_action;
    b->ota_audit = ota_audit;
    b->ota_app_status = ota_app_status;
    b->name = "qnx";
    return 0;
}
