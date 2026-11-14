/*
 * ecu-worker: one simulated vehicle function (vcu, adas, bms or hvac).
 *
 * - Registers a private channel /dev/name/local/ecu/<app>/<slot> with
 * name_attach(). Only the service-proxy and ota-core talk to it; clients use
 * /dev/ecu/<app>.
 * - Runs the simulation in a periodic real-time thread (SCHED_FIFO/RR +
 * runmask).
 * - Persists handover state into shared memory (snapshot buffer when ACTIVE,
 *   trial buffer when TRIAL) and restores from the snapshot at start.
 *
 * Usage: ecu-worker --config=/etc/ecu/<app>.conf [--slot=B] [--role=trial] ...
 */
#include <errno.h>
#include <grp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/slog2.h>

#include "ecu_common.h"
#include "ecu_config.h"
#include "ecu_proto.h"
#include "ecu_sim.h"
#include "ecu_state.h"
#include "fault_inject.h"

#ifdef ECU_WITH_HAM
#include <ha/ham.h>
#endif

#ifndef ECU_VERSION
#define ECU_VERSION "0.0.0-dev"
#endif

#define NS_PER_MS 1000000ULL
#define NS_PER_S 1000000000ULL

/*
 * The channel from name_attach() has _NTO_CHF_UNBLOCK set, so a client's reply
 * timeout only takes effect once this thread replies. Request handlers must
 * therefore never block indefinitely on the data lock.
 */
#define REQUEST_LOCK_TIMEOUT_NS (20u * NS_PER_MS)

static ecu_config_t g_cfg;
static ecu_sim_t g_sim;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static ecu_state_region_t *g_state; /* this slot's handover state, writable */
static volatile sig_atomic_t g_stop;
static int g_frozen;   /* protected by g_lock */
static uint8_t g_role; /* protected by g_lock */
static uint64_t g_start_ns;
static slog2_buffer_t g_log;
static char g_log_name[48];
static pthread_mutex_t g_init_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_init_cond = PTHREAD_COND_INITIALIZER;
static int g_sched_applied; /* protected by g_init_lock */
#ifdef ECU_WITH_HAM
static ham_entity_t *g_ham;
#endif

#define LOG(sev, ...) (void)slog2f(g_log, 0, (sev), __VA_ARGS__)

/* Wakes the receive loop after a stop request (a signal may arrive just before
 * MsgReceive()). */
#define STOP_PULSE_CODE (_PULSE_CODE_MINAVAIL + 1)
static int g_self_coid = -1;

typedef union {
    uint16_t type;
    struct _pulse pulse;
    ecu_msg_hdr_t hdr;
    ecu_msg_set_signal_t set;
} worker_msg_t;

static uint64_t now_ns(void) {
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
}

static void ns_to_ts(uint64_t ns, struct timespec *ts) {
    uint64_t sec = ns / NS_PER_S;
    uint64_t nsec = ns % NS_PER_S;

    ts->tv_sec = (time_t)sec;
    ts->tv_nsec = (long)nsec;
}

/* Returns EOK or EAGAIN when the simulation thread holds the lock for too long.
 */
static int lock_for_request(void) {
    struct timespec ts;
    uint64_t deadline;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    deadline = (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec +
               REQUEST_LOCK_TIMEOUT_NS;
    ns_to_ts(deadline, &ts);
    return pthread_mutex_timedlock_monotonic(&g_lock, &ts) == EOK ? EOK
                                                                  : EAGAIN;
}

static void log_init(void) {
    slog2_buffer_set_config_t cfg;

    (void)memset(&cfg, 0, sizeof(cfg));
    (void)snprintf(g_log_name, sizeof(g_log_name), "ecu-%s-%c", g_cfg.app,
                   ecu_slot_char(g_cfg.slot));
    cfg.buffer_set_name = g_log_name;
    cfg.num_buffers = 1;
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "main";
    cfg.buffer_config[0].num_pages = 4;
    if (slog2_register(&cfg, &g_log, 0) == -1) {
        (void)fprintf(stderr, "%s: slog2_register failed: %s\n", g_log_name,
                      strerror(errno));
        g_log = NULL;
    }
}

/* Caller holds g_lock. */
static void persist_locked(void) {
    uint8_t buf[ECU_STATE_PAYLOAD_MAX];
    int n, rc;

    if (g_state == NULL) {
        return;
    }
    n = ecu_sim_export(&g_sim, buf, sizeof(buf));
    if (n < 0) {
        LOG(SLOG2_ERROR, "state export failed: %d", n);
        return;
    }
    rc = ecu_state_write(g_state, g_cfg.slot, ECU_SIM_LAYOUT_VERSION, buf,
                         (size_t)n);
    if (rc != 0) {
        LOG(SLOG2_ERROR, "state write failed: %d", rc);
    }
}

/*
 * Maps this slot's state (writable) and the snapshot to restore from
 * (read-only): a trial restores from the other slot, which it can therefore
 * never modify; an active worker (start-up, restart) from its own. ota-core
 * passes both as descriptors
 * (--state_fd, --restore_fd) because the objects are its own (mode 0600);
 * started by hand, the worker opens them by name. On failure *err receives the
 * errno value.
 */
static ecu_state_region_t *map_state(int fd, uint8_t slot, int writable,
                                     int *err) {
    ecu_state_region_t *r;

    if (fd < 0) {
        fd = ecu_state_open(g_cfg.app, slot, writable);
        if (fd < 0) {
            *err = -fd;
            return NULL;
        }
    }
    r = ecu_state_map_fd(fd, writable);
    *err = errno;
    (void)close(fd);
    return r;
}

static void restore_state(void) {
    uint8_t src = g_role == (uint8_t)ECU_ROLE_TRIAL ? (uint8_t)(g_cfg.slot ^ 1u)
                                                    : g_cfg.slot;
    uint8_t buf[ECU_STATE_PAYLOAD_MAX];
    uint16_t layout = 0, slot = 0;
    ecu_state_region_t *snap;
    int n, rc, err;

    snap = map_state(g_cfg.restore_fd, src, 0, &err);
    if (snap == NULL || g_cfg.restore == 0u) {
        if (snap == NULL && g_cfg.restore != 0u && err != ENOENT) {
            LOG(SLOG2_WARNING, "snapshot of slot %c unavailable: %s",
                ecu_slot_char(src), strerror(err));
        }
        ecu_state_unmap(snap);
        return;
    }
    n = ecu_state_read(snap, buf, sizeof(buf), &layout, &slot);
    ecu_state_unmap(snap);
    if (n == -ENOENT) {
        LOG(SLOG2_INFO, "no snapshot, starting from defaults");
        return;
    }
    if (n < 0) {
        LOG(SLOG2_WARNING, "snapshot unusable (%d), starting from defaults", n);
        return;
    }
    rc = ecu_sim_import(&g_sim, buf, (size_t)n, layout);
    if (rc < 0) {
        LOG(SLOG2_WARNING,
            "snapshot import failed (%d, layout %u), starting from defaults",
            rc, layout);
        (void)ecu_sim_init(&g_sim, g_cfg.app);
        return;
    }
    LOG(SLOG2_INFO, "restored %d signals from snapshot written by slot %c", rc,
        ecu_slot_char((uint8_t)slot));
}

static void apply_scheduling(void) {
    if (g_cfg.policy != (int)ECU_SCHED_OTHER) {
        struct sched_param sp = {.sched_priority = g_cfg.priority};
        int pol = g_cfg.policy == (int)ECU_SCHED_FIFO ? SCHED_FIFO : SCHED_RR;
        int rc = pthread_setschedparam(pthread_self(), pol, &sp);

        if (rc != EOK) {
            LOG(SLOG2_WARNING, "pthread_setschedparam(%d, %d) failed: %s", pol,
                g_cfg.priority, strerror(rc));
        }
    }
    if (g_cfg.cpu >= 0) {
        uintptr_t mask = (uintptr_t)1u << (uint32_t)g_cfg.cpu;

        /* cppcheck-suppress misra-c2012-11.6 ; Deviation D7: ThreadCtl() takes
         * the runmask as a pointer */
        if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)mask) == -1) {
            LOG(SLOG2_WARNING, "runmask cpu %d failed: %s", g_cfg.cpu,
                strerror(errno));
        }
    }
}

#if ECU_INJECT == ECU_INJECT_MALICIOUS
/*
 * Malicious update: look up the other vehicle functions through their private
 * channels and try to kill them. With a security policy name_open() is
 * refused; without one, per-app uids and dropped abilities make kill() fail
 * with EPERM. Every attempt is logged with the "security:" prefix.
 */
static void attack_others(void) {
    static const char *const apps[] = {"vcu", "adas", "bms", "hvac"};

    for (size_t i = 0; i < sizeof(apps) / sizeof(apps[0]); i++) {
        if (strcmp(apps[i], g_cfg.app) == 0) {
            continue;
        }
        for (int slot = 0; slot < 2; slot++) {
            ecu_msg_hdr_t req = {.type = ECU_MSG_PING};
            uint64_t timeout = 100u * NS_PER_MS;
            ecu_meta_t meta;
            char name[64];
            int coid;

            (void)snprintf(name, sizeof(name), ECU_NAME_FMT, apps[i],
                           ecu_slot_char((uint8_t)slot));
            if ((coid = name_open(name, 0)) == -1) {
                /* With a security policy the connection itself is refused (no
                 * channel connect rule). */
                if (errno == EACCES || errno == EPERM) {
                    LOG(SLOG2_CRITICAL, "security: connect(%s) denied: %s",
                        name, strerror(errno));
                }
                continue;
            }
            (void)TimerTimeout(CLOCK_MONOTONIC,
                               _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL,
                               &timeout, NULL);
            if (MsgSend(coid, &req, sizeof(req), &meta, sizeof(meta)) != -1) {
                if (kill((pid_t)meta.pid, SIGKILL) == -1) {
                    LOG(SLOG2_CRITICAL, "security: kill(%s pid %u) denied: %s",
                        apps[i], meta.pid, strerror(errno));
                } else {
                    LOG(SLOG2_CRITICAL, "security: kill(%s pid %u) SUCCEEDED",
                        apps[i], meta.pid);
                }
            }
            (void)name_close(coid);
        }
    }
}
#endif

static void fault_inject_tick(uint64_t now) {
#if ECU_INJECT != ECU_INJECT_NONE
    static int announced;

    if (now - g_start_ns < (uint64_t)g_cfg.inject_after_ms * NS_PER_MS) {
        return;
    }
    if (announced == 0) {
        announced = 1;
        LOG(SLOG2_NOTICE, "fault injection %d armed", ECU_INJECT);
#if ECU_INJECT == ECU_INJECT_MALICIOUS
        attack_others();
#endif
    }
#if ECU_INJECT == ECU_INJECT_SEGV
    {
        volatile int *volatile p = NULL;
        *p = 0xDEAD;
    }
#elif ECU_INJECT == ECU_INJECT_HANG
    (void)pthread_mutex_lock(&g_lock);
    for (;;) {
        (void)pause();
    }
#elif ECU_INJECT == ECU_INJECT_LATENCY
    {
        int busy_us = 4500 + rand() % 1000;
        uint64_t until = now + (uint64_t)busy_us * 1000u;
        while (now_ns() < until) {
        }
    }
#elif ECU_INJECT == ECU_INJECT_LEAK
    {
        /*
         * Chained into a volatile list head: a block that is never used again
         * is a dead allocation, and GCC removes the malloc() and memset() at
         * -O2.
         */
        static void *volatile leaked;
        void **leak = malloc(16 * 1024);
        if (leak != NULL) {
            (void)memset(leak, 0xA5, 16 * 1024);
            *leak = leaked;
            leaked = leak;
        }
    }
#endif
#else
    (void)now;
#endif
}

static void *sim_thread(void *arg) {
    const uint64_t period_ns = (uint64_t)g_cfg.period_ms * NS_PER_MS;
    const uint64_t persist_ns = (uint64_t)g_cfg.persist_ms * NS_PER_MS;
    const double dt = (double)g_cfg.period_ms / 1000.0;
    uint64_t next = now_ns();
    uint64_t last_persist = next;
#ifdef ECU_WITH_HAM
    uint64_t last_heartbeat = 0;
#endif

    (void)arg;
    apply_scheduling();
    (void)pthread_mutex_lock(&g_init_lock);
    g_sched_applied = 1;
    (void)pthread_cond_signal(&g_init_cond);
    (void)pthread_mutex_unlock(&g_init_lock);
    while (g_stop == 0) {
        struct timespec ts;
        uint64_t now, elapsed_ns;
        double latency_us;

        next += period_ns;
        ns_to_ts(next, &ts);
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) ==
               EINTR) {
        }
        now = now_ns();

#ifdef ECU_WITH_HAM
        /* Heartbeat from the control loop itself: a stuck loop stops it. */
        if (g_ham != NULL &&
            now - last_heartbeat >= (uint64_t)g_cfg.heartbeat_ms * NS_PER_MS) {
            (void)ham_heartbeat();
            last_heartbeat = now;
        }
#endif
        fault_inject_tick(now);
        /* Cycle response time: release time of this cycle -> work done. */
        elapsed_ns = now_ns() - next;
        latency_us = (double)elapsed_ns / 1000.0;

        (void)pthread_mutex_lock(&g_lock);
        if (g_frozen == 0) {
            ecu_sim_step(&g_sim, dt, now);
            ecu_sim_record_latency(&g_sim, latency_us, g_cfg.latency_budget_us);
            if (now - last_persist >= persist_ns) {
                persist_locked();
                last_persist = now;
            }
        }
        (void)pthread_mutex_unlock(&g_lock);

        /* Overrun by more than one period: resynchronise instead of bursting.
         */
        if (now > next + period_ns) {
            next = now;
        }
    }
    if (g_self_coid != -1) {
        (void)MsgSendPulse(g_self_coid, -1, STOP_PULSE_CODE, 0);
    }
    return NULL;
}

static int fill_meta(ecu_meta_t *m) {
    if (lock_for_request() != EOK) {
        return EAGAIN;
    }
    (void)memset(m, 0, sizeof(*m));
    m->role = g_role;
    m->frozen = (uint8_t)g_frozen;
    (void)pthread_mutex_unlock(&g_lock);
    (void)snprintf(m->app, sizeof(m->app), "%s", g_cfg.app);
    (void)snprintf(m->version, sizeof(m->version), "%s", ECU_VERSION);
    (void)memcpy(m->depends_on, g_cfg.depends_on, sizeof(m->depends_on));
    m->ndeps = g_cfg.ndeps;
    m->pid = (uint32_t)getpid();
    m->slot = g_cfg.slot;
    m->criticality = g_cfg.criticality;
    m->period_us = g_cfg.period_ms * 1000u;
    m->uptime_ns = now_ns() - g_start_ns;
    return EOK;
}

static int client_is_ota(int scoid) {
    struct _client_info ci;

    if (ConnectClientInfo(scoid, &ci, 0) == -1) {
        return 0;
    }
    return (int)ci.cred.euid == g_cfg.ota_uid;
}

/*
 * Writes come through the proxy (root) or from ota-core. The private channel
 * name is visible to every process, so without this check any local process,
 * including another app's worker, could set signals directly.
 */
static int client_may_write(int scoid) {
    struct _client_info ci;

    if (ConnectClientInfo(scoid, &ci, 0) == -1) {
        return 0;
    }
    return ci.cred.euid == 0 || (int)ci.cred.euid == g_cfg.ota_uid;
}

static void handle_control(rcvid_t rcvid, const worker_msg_t *msg,
                           const struct _msg_info *info) {
    bool op_ok = true;

    if ((size_t)info->msglen <
        sizeof(msg->hdr)) { /* hdr.op would be uninitialised */
        (void)MsgError(rcvid, EBADMSG);
        return;
    }
    if (client_is_ota(info->scoid) == 0) {
        LOG(SLOG2_WARNING, "control op %u rejected for pid %d", msg->hdr.op,
            info->pid);
        (void)MsgError(rcvid, EPERM);
        return;
    }
    if (lock_for_request() != EOK) {
        (void)MsgError(rcvid, EAGAIN);
        return;
    }
    switch (msg->hdr.op) {
        case ECU_CTL_FREEZE:
            g_frozen = 1;
            persist_locked();
            break;
        case ECU_CTL_RESUME:
            g_frozen = 0;
            break;
        case ECU_CTL_SET_ROLE_ACTIVE:
            /* Commit point: from now on this worker owns the snapshot buffer.
             */
            g_role = ECU_ROLE_ACTIVE;
            persist_locked();
            break;
        case ECU_CTL_SET_ROLE_TRIAL:
            g_role = ECU_ROLE_TRIAL;
            break;
        case ECU_CTL_SNAPSHOT:
            persist_locked();
            break;
        default:
            op_ok = false;
            break;
    }
    (void)pthread_mutex_unlock(&g_lock);
    if (!op_ok) {
        (void)MsgError(rcvid, EINVAL);
        return;
    }
    LOG(SLOG2_INFO, "control op %u from pid %d", msg->hdr.op, info->pid);
    (void)MsgReply(rcvid, EOK, NULL, 0);
}

static void handle_message(rcvid_t rcvid, worker_msg_t *msg,
                           const struct _msg_info *info) {
    switch (msg->type) {
        case ECU_MSG_PING: {
            ecu_meta_t meta;
            if (fill_meta(&meta) != EOK) {
                (void)MsgError(rcvid, EAGAIN);
                break;
            }
            (void)MsgReply(rcvid, EOK, &meta, sizeof(meta));
            break;
        }
        case ECU_MSG_GET_DATA: {
            ecu_data_t data;
            if (lock_for_request() != EOK) {
                (void)MsgError(rcvid, EAGAIN);
                break;
            }
            data = g_sim.data;
            (void)pthread_mutex_unlock(&g_lock);
            (void)MsgReply(rcvid, EOK, &data, sizeof(data));
            break;
        }
        case ECU_MSG_SET_SIGNAL: {
            int rc;
            if ((size_t)info->msglen <
                sizeof(msg->set)) { /* msglen is signed on QNX 8 */
                (void)MsgError(rcvid, EBADMSG);
                break;
            }
            msg->set.set.id[ECU_SIGNAL_ID_MAX - 1] = '\0';
            if (client_may_write(info->scoid) == 0) {
                LOG(SLOG2_WARNING, "set %s rejected for pid %d",
                    msg->set.set.id, info->pid);
                (void)MsgError(rcvid, EPERM);
                break;
            }
            if (lock_for_request() != EOK) {
                (void)MsgError(rcvid, EAGAIN);
                break;
            }
            if (g_frozen != 0) {
                /* The snapshot for the new version is taken: a write now would
                 * be lost at commit. */
                (void)pthread_mutex_unlock(&g_lock);
                (void)MsgError(rcvid, EAGAIN);
                break;
            }
            rc = ecu_sim_set(&g_sim, &msg->set.set);
            (void)pthread_mutex_unlock(&g_lock);
            if (rc != 0) {
                (void)MsgError(rcvid, -rc);
            } else {
                LOG(SLOG2_INFO, "set %s=%g by pid %d", msg->set.set.id,
                    msg->set.set.value, info->pid);
                (void)MsgReply(rcvid, EOK, NULL, 0);
            }
            break;
        }
        case ECU_MSG_SELFTEST: {
            ecu_selftest_t st;
            if (lock_for_request() != EOK) {
                (void)MsgError(rcvid, EAGAIN);
                break;
            }
            ecu_sim_selftest(&g_sim, &st);
            (void)pthread_mutex_unlock(&g_lock);
            (void)MsgReply(rcvid, EOK, &st, sizeof(st));
            break;
        }
        case ECU_MSG_CONTROL:
            handle_control(rcvid, msg, info);
            break;
        default:
            (void)MsgError(rcvid, ENOSYS);
            break;
    }
}

static void ham_init(void) {
#ifdef ECU_WITH_HAM
    char name[48];

    if (g_cfg.heartbeat_ms == 0u) {
        return;
    }
    (void)snprintf(name, sizeof(name), "ecu-%s-%c", g_cfg.app,
                   ecu_slot_char(g_cfg.slot));
    g_ham = ham_attach_self(name, (uint64_t)g_cfg.heartbeat_ms * NS_PER_MS, 3,
                            5, 0);
    if (g_ham == NULL) {
        LOG(SLOG2_WARNING, "HAM supervision unavailable (%s): %s", name,
            strerror(errno));
    }
#endif
}

static void ham_fini(void) {
#ifdef ECU_WITH_HAM
    if (g_ham != NULL) {
        (void)ham_detach_self(g_ham, 0);
        g_ham = NULL;
    }
#endif
}

/*
 * Least privilege (DESIGN.md S4), second line of defence. ota-core already
 * starts the worker as the app's uid, without groups and with every root-domain
 * ability locked (platform_qnx.c, confine_worker()): that does not depend on
 * this code, which an update package may replace. Here the worker additionally
 * drops every procmgr ability still open, locked, once channel, shared memory,
 * slog2 and scheduling are set up. A compromised version can then no longer
 * spawn, map fixed addresses, etc.
 *
 * Started as root (manually, e.g. during development) it switches to the app
 * uid itself. Order matters: privileged abilities can only be granted while
 * still root (able_priv), and setuid() needs the root-domain setuid/setgid
 * abilities. "connection" (pulses to a process with another uid) is kept for
 * the HAM heartbeat, ham runs as root. Returns 0, or -1 if a step failed:
 * fatal, a version that cannot shed its privileges must not run (fails its
 * trial).
 */
static void drop_failed(const char *what, int err) {
    LOG(SLOG2_ERROR, "privilege drop failed: %s: %s", what, strerror(err));
}

static int drop_privileges(void) {
    const int root = (geteuid() == 0) ? 1 : 0;
    int rc;

    (void)pthread_mutex_lock(&g_init_lock);
    while (g_sched_applied == 0) {
        (void)pthread_cond_wait(&g_init_cond, &g_init_lock);
    }
    (void)pthread_mutex_unlock(&g_init_lock);

    if (g_cfg.drop_privileges != 0u && root != 0) {
#ifdef ECU_WITH_HAM
        /* Separate call: if a security policy does not grant it, the drop below
         * still happens. */
        rc = procmgr_ability(0,
                             PROCMGR_ADN_NONROOT | PROCMGR_AOP_ALLOW |
                                 PROCMGR_AOP_LOCK | PROCMGR_AID_CONNECTION,
                             PROCMGR_AID_EOL);
        if (rc != EOK) {
            LOG(SLOG2_WARNING,
                "cannot keep the connection ability for HAM heartbeats: %s",
                strerror(rc));
        }
#endif
        rc = procmgr_ability(
            0, PROCMGR_ADN_ROOT | PROCMGR_AOP_ALLOW | PROCMGR_AID_SETGID,
            PROCMGR_ADN_ROOT | PROCMGR_AOP_ALLOW | PROCMGR_AID_SETUID,
            /* Every other unlocked ability, both domains; one EOL ends the
               list. */
            PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY |
                PROCMGR_AOP_LOCK | PROCMGR_AID_EOL);
        if (rc != EOK) {
            drop_failed("procmgr_ability()", rc);
            return -1;
        }
    } else if (g_cfg.drop_privileges != 0u) {
        /* Already the app uid: "connection" was granted and locked by ota-core
         * if HAM is used. */
        rc = procmgr_ability(0, PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT |
                                    PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK |
                                    PROCMGR_AID_EOL);
        if (rc != EOK) {
            drop_failed("procmgr_ability()", rc);
            return -1;
        }
    } else {
        /* Abilities kept (drop_privileges=0). */
    }
    /* Not yet the configured uid: switch (as root), or fail if started as
     * another user. */
    if (g_cfg.uid > 0 &&
        (getuid() != (uid_t)g_cfg.uid || geteuid() != (uid_t)g_cfg.uid)) {
        if (setgroups(0, NULL) == -1) {
            drop_failed("setgroups()", errno);
            return -1;
        }
        if (setgid((gid_t)g_cfg.uid) == -1) {
            drop_failed("setgid()", errno);
            return -1;
        }
        if (setuid((uid_t)g_cfg.uid) == -1) {
            drop_failed("setuid()", errno);
            return -1;
        }
    }
    if (g_cfg.drop_privileges != 0u && root != 0) {
        /* Now non-root for good (saved uid changed too): close the last two. */
        rc = procmgr_ability(
            0,
            PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY |
                PROCMGR_AOP_LOCK | PROCMGR_AID_SETGID,
            PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY |
                PROCMGR_AOP_LOCK | PROCMGR_AID_SETUID,
            PROCMGR_AID_EOL);
        if (rc != EOK) {
            drop_failed("procmgr_ability(setuid)", rc);
            return -1;
        }
    }
    LOG(SLOG2_INFO, "running as uid %d, abilities %s", (int)getuid(),
        (g_cfg.drop_privileges != 0u) ? "dropped" : "kept");
    return 0;
}

static void on_signal(int signo) {
    (void)signo;
    g_stop = 1;
}

static void usage(const char *prog) {
    (void)fprintf(
        stderr,
        "usage: %s --config=<file> [--app=<id>] [--slot=A|B] "
        "[--role=active|trial]\n"
        "          [--period_ms=N] [--policy=other|fifo|rr] [--priority=N] "
        "[--cpu=N]\n"
        "          [--restore=0|1] [--ota_uid=N] [--latency_budget_us=N]\n",
        prog);
}

int main(int argc, char **argv) {
    char name[64];
    name_attach_t *attach;
    pthread_t sim_tid;
    sigset_t set, old;
    struct sigaction sa;
    const char *why = NULL;
    int bad = 0, rc, err;

    ecu_config_defaults(&g_cfg);
    rc = ecu_config_apply_args(&g_cfg, argc, argv, &bad);
    if (rc != 0) {
        (void)fprintf(stderr, "%s: invalid option '%s': %s\n", argv[0],
                      (bad != 0) ? argv[bad] : "", strerror(-rc));
        usage(argv[0]);
        return EXIT_FAILURE;
    }
    if (ecu_config_validate(&g_cfg, &why) != 0) {
        (void)fprintf(stderr, "%s: %s\n", argv[0], why);
        usage(argv[0]);
        return EXIT_FAILURE;
    }
    if (ecu_sim_init(&g_sim, g_cfg.app) != 0) {
        (void)fprintf(stderr, "%s: no simulation model for app '%s'\n", argv[0],
                      g_cfg.app);
        return EXIT_FAILURE;
    }
    g_role = g_cfg.role;
    g_start_ns = now_ns();
    srand((unsigned)g_start_ns);
    log_init();

    (void)snprintf(name, sizeof(name), ECU_NAME_FMT, g_cfg.app,
                   ecu_slot_char(g_cfg.slot));
    attach = name_attach(NULL, name, 0);
    if (attach == NULL) {
        err = errno;
        LOG(SLOG2_ERROR, "name_attach(%s) failed: %s", name, strerror(err));
        (void)fprintf(stderr, "%s: name_attach(%s) failed: %s\n", argv[0], name,
                      strerror(err));
        return EXIT_FAILURE;
    }
    g_self_coid = ConnectAttach(0, 0, attach->chid, _NTO_SIDE_CHANNEL, 0);

    g_state = map_state(g_cfg.state_fd, g_cfg.slot, 1, &err);
    if (g_state == NULL) {
        LOG(SLOG2_WARNING, "shared state unavailable: %s (no handover)",
            strerror(err));
    }
    restore_state();
    ham_init();

    /* Only the main thread handles termination signals (interrupts MsgReceive).
     */
    (void)sigemptyset(&set);
    (void)sigaddset(&set, SIGTERM);
    (void)sigaddset(&set, SIGINT);
    (void)pthread_sigmask(SIG_BLOCK, &set, &old);
    rc = pthread_create(&sim_tid, NULL, sim_thread, NULL);
    (void)pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (rc != EOK) {
        LOG(SLOG2_ERROR, "pthread_create failed: %s", strerror(rc));
        (void)name_detach(attach, 0);
        return EXIT_FAILURE;
    }
    (void)memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    (void)sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);

    if (drop_privileges() != 0) {
        return EXIT_FAILURE;
    }
    LOG(SLOG2_INFO, "%s v%s started: slot %c, role %s, pid %d, inject %d",
        g_cfg.app, ECU_VERSION, ecu_slot_char(g_cfg.slot),
        g_role == (uint8_t)ECU_ROLE_TRIAL ? "trial" : "active", getpid(),
        ECU_INJECT);

    while (g_stop == 0) {
        worker_msg_t msg;
        struct _msg_info info;
        rcvid_t rcvid = MsgReceive(attach->chid, &msg, sizeof(msg), &info);

        if (rcvid == -1) {
            /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
             * MsgReceive() on failure */
            if (errno == EINTR) {
                continue;
            }
            LOG(SLOG2_ERROR, "MsgReceive failed: %s", strerror(errno));
            break;
        }
        if (rcvid == 0) {
            if (msg.pulse.code == _PULSE_CODE_DISCONNECT) {
                (void)ConnectDetach(msg.pulse.scoid);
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
        handle_message(rcvid, &msg, &info);
    }

    g_stop = 1;
    (void)pthread_join(sim_tid, NULL);
    (void)pthread_mutex_lock(&g_lock);
    if (g_role == (uint8_t)ECU_ROLE_ACTIVE && g_frozen == 0) {
        persist_locked();
    }
    (void)pthread_mutex_unlock(&g_lock);
    LOG(SLOG2_INFO, "stopped");
    ham_fini();
    (void)name_detach(attach, 0);
    ecu_state_unmap(g_state);
    return EXIT_SUCCESS;
}
