/*
 * QNX implementation of the ota-core platform interface:
 *   workers     posix_spawn(), kill(), waitpid()
 *   worker IPC  name_open("ecu/<app>/<slot>") + MsgSend(), each in a bounded
 * helper thread proxy       devctl() on /dev/ecu/<app>, in a bounded helper
 * thread logging     slog2 health      procfs (DCMD_PROC_MAPINFO), slog2
 * parsing of the worker's buffer set supervision HAM conditions CONDDEATH /
 * CONDHBEATMISSEDHIGH -> notify pulse (OTA_WITH_HAM) security    workers
 * spawned with the security policy type derived as "<app>_worker"
 *               (secpol_posix_spawnattr_settypeid(), OTA_WITH_SECPOL; no-op
 * without a policy), as the app uid from the trusted config and confined while
 * held (confine_worker())
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/dispatch.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <sys/procmgr.h>
#include <sys/slog2.h>
#include <sys/wait.h>
#include <slog2_parse.h>
#include <time.h>
#include <unistd.h>

#include "ecu_peer.h"
#include "ecu_proto.h"
#include "ecu_state.h"
#include "ota_platform_qnx.h"

#ifdef OTA_WITH_HAM
#include <ha/ham.h>
#endif
#ifdef OTA_WITH_SECPOL
#include <secpol/secpol.h>
#endif

#define WORKER_TIMEOUT_NS (200ULL * 1000000ULL)

extern char **environ;

static slog2_buffer_t g_log;
static int g_chid = -1;
static int g_ham_ok;
static pid_t g_ham_pid = -1;

void ota_qnx_log_init(void) {
    slog2_buffer_set_config_t cfg;

    (void)memset(&cfg, 0, sizeof(cfg));
    cfg.buffer_set_name = "ota-core";
    cfg.num_buffers = 1;
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "main";
    cfg.buffer_config[0].num_pages = 8;
    if (slog2_register(&cfg, &g_log, 0) == -1) {
        g_log = NULL;
    }
}

static uint64_t q_now(void *ctx) {
    struct timespec ts;

    (void)ctx;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/*
 * Confines a worker held by POSIX_SPAWN_HOLD, before its first instruction
 * (DESIGN.md S4). The binary comes from an update package, so its privileges
 * must not depend on its own cooperation; it runs as the app uid
 * (POSIX_SPAWN_SETCRED) and additionally:
 *   - has no supplementary groups (it would inherit ota-core's);
 *   - has every root-domain ability denied and locked, also across exec():
 * running a setuid-root program does not give it root's abilities back;
 *   - may send pulses to other uids (HAM heartbeat) only if HAM runs and the
 * trusted config uses it.
 */
static int confine_worker(pid_t pid, const ecu_config_t *app) {
    int rc;

    if (setgroupspid(0, NULL, pid) == -1) {
        return -errno;
    }
    if (g_ham_ok != 0 && app->heartbeat_ms > 0u) {
        rc = procmgr_ability(pid,
                             PROCMGR_ADN_NONROOT | PROCMGR_AOP_ALLOW |
                                 PROCMGR_AOP_LOCK | PROCMGR_AID_CONNECTION,
                             PROCMGR_AID_EOL);
        if (rc != EOK) {
            /* Not fatal: only the HAM heartbeat is lost; ota-core still
             * supervises by ping. */
            (void)slog2f(
                g_log, 0, SLOG2_WARNING,
                "%s: cannot grant the connection ability (HAM heartbeat): %s",
                app->app, strerror(rc));
        }
    }
    rc = procmgr_ability(pid, PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY |
                                  PROCMGR_AOP_LOCK | PROCMGR_AOP_INHERIT_YES |
                                  PROCMGR_AID_EOL);
    return rc == EOK ? 0 : -rc;
}

/*
 * Handover state (DESIGN.md §3.5): the objects are ota-core's own (mode 0600),
 * so a worker can only use what it is handed: its own slot writable, the
 * snapshot it restores from read-only. A trial restores from the other slot and
 * can therefore never modify the state its predecessor falls back to.
 * Descriptors are -1 on failure (no handover, the worker starts from defaults).
 */
static void open_state(const ecu_config_t *app, uint8_t slot, int trial,
                       int *state_fd, int *restore_fd) {
    uint8_t src = slot;
    int fd;

    if (trial != 0) {
        src = (uint8_t)(slot ^ 1u);
    }
    *restore_fd = -1;
    *state_fd = ecu_state_open(app->app, slot, 1);
    if (src != slot) {
        fd = ecu_state_open(app->app, src, 1);
        if (fd >= 0) {
            (void)close(fd); /* creates it, or replaces one that is not ours */
        }
    }
    if (*state_fd >= 0) {
        *restore_fd = ecu_state_open(app->app, src, 0);
    }
    if (*state_fd < 0 || *restore_fd < 0) {
        (void)slog2f(g_log, 0, SLOG2_WARNING,
                     "%s: handover state of slot %c unavailable: %s", app->app,
                     ecu_slot_char(slot),
                     strerror(-(*state_fd < 0 ? *state_fd : *restore_fd)));
        if (*state_fd >= 0) {
            (void)close(*state_fd);
        }
        if (*restore_fd >= 0) {
            (void)close(*restore_fd);
        }
        *state_fd = *restore_fd = -1;
        return;
    }
    /* shm_open() sets FD_CLOEXEC: let exactly these two through to the worker.
     */
    (void)fcntl(*state_fd, F_SETFD, 0);
    (void)fcntl(*restore_fd, F_SETFD, 0);
}

static int spawn_worker(const ecu_config_t *app, const char *exe, char **argv,
                        pid_t *pid);

static int q_spawn(void *ctx, const ecu_config_t *app, uint8_t slot, int trial,
                   const char *exe, const char *conf, int *pid) {
    char a_exe[600], a_conf[600], a_slot[16], a_role[16], a_state[32],
        a_restore[32];
    char trusted[ECU_TRUSTED_ARGS][ECU_ARG_MAX];
    char *argv[6 + ECU_TRUSTED_ARGS + 1];
    int argc = 0, n, rc, state_fd, restore_fd;
    pid_t p = -1;

    (void)ctx;
    open_state(app, slot, trial, &state_fd, &restore_fd);
    (void)snprintf(a_exe, sizeof(a_exe), "%s", exe);
    (void)snprintf(a_conf, sizeof(a_conf), "--config=%s", conf);
    (void)snprintf(a_slot, sizeof(a_slot), "--slot=%c", ecu_slot_char(slot));
    (void)snprintf(a_role, sizeof(a_role), "--role=%s",
                   (trial != 0) ? "trial" : "active");
    (void)snprintf(a_state, sizeof(a_state), "--state_fd=%d", state_fd);
    (void)snprintf(a_restore, sizeof(a_restore), "--restore_fd=%d", restore_fd);
    /* Options override the slot's app.conf, which may come from the package. */
    n = ecu_config_trusted_args(app, trusted);
    argv[argc++] = a_exe;
    argv[argc++] = a_conf;
    for (int i = 0; i < n; i++) {
        argv[argc++] = trusted[i];
    }
    argv[argc++] = a_slot;
    argv[argc++] = a_role;
    argv[argc++] = a_state;
    argv[argc++] = a_restore;
    argv[argc] = NULL;

    rc = spawn_worker(app, exe, argv, &p);
    if (state_fd >= 0) {
        (void)close(state_fd);
    }
    if (restore_fd >= 0) {
        (void)close(restore_fd);
    }
    if (rc == 0) {
        *pid = (int)p;
    }
    return rc;
}

static int spawn_worker(const ecu_config_t *app, const char *exe, char **argv,
                        pid_t *pid) {
    posix_spawnattr_t attr;
    uint32_t xflags = 0;
    int rc;
    pid_t p;

    if ((rc = posix_spawnattr_init(&attr)) != EOK) {
        return -rc;
    }
#ifdef OTA_WITH_SECPOL
    {
        /* Policy rule "derive_type ota_core_t <app>_worker ecu_<app>_t;"
         * selects the type. */
        char derived[48];

        (void)snprintf(derived, sizeof(derived), "%s_worker", app->app);
        if (secpol_posix_spawnattr_settypeid(NULL, &attr, derived, 0) == -1) {
            /* Fail closed: never run a worker with ota-core's own privileges.
             */
            (void)slog2f(g_log, 0, SLOG2_ERROR,
                         "%s: no security type for %s: %s", app->app, derived,
                         strerror(errno));
            (void)posix_spawnattr_destroy(&attr);
            return -EACCES;
        }
    }
#endif
    if (app->uid > 0) {
        /* The app's uid from its first instruction; held until confine_worker()
         * is done. */
        rc = posix_spawnattr_getxflags(&attr, &xflags);
        if (rc == EOK) {
            rc = posix_spawnattr_setcred(&attr, (uid_t)app->uid,
                                         (gid_t)app->uid);
        }
        if (rc == EOK) {
            rc = posix_spawnattr_setxflags(
                &attr, xflags | POSIX_SPAWN_SETCRED | POSIX_SPAWN_HOLD);
        }
        if (rc != EOK) {
            (void)posix_spawnattr_destroy(&attr);
            return -rc;
        }
    }
    rc = posix_spawn(&p, exe, NULL, &attr, argv, environ);
    (void)posix_spawnattr_destroy(&attr);
    if (rc != EOK) {
        return -rc;
    }
    if (app->uid > 0) {
        rc = confine_worker(p, app);
        if (rc != 0) {
            /* Fail closed: the held worker never runs unconfined. */
            (void)slog2f(g_log, 0, SLOG2_ERROR,
                         "%s: cannot confine worker pid %d: %s", app->app,
                         (int)p, strerror(-rc));
            (void)kill(p, SIGKILL);
            (void)waitpid(p, NULL, 0);
            return rc;
        }
        if (kill(p, SIGCONT) == -1) {
            rc = -errno;
            (void)kill(p, SIGKILL);
            (void)waitpid(p, NULL, 0);
            return rc;
        }
    }
    *pid = p;
    return 0;
}

static int q_kill(void *ctx, int pid, int force) {
    (void)ctx;
    return kill(pid, (force != 0) ? SIGKILL : SIGTERM) == 0 ? 0 : -errno;
}

static int q_poll_exit(void *ctx, int pid, int *signo, int *code) {
    int st = 0;
    pid_t r;

    (void)ctx;
    *signo = *code = 0;
    r = waitpid(pid, &st, WNOHANG);
    if (r == pid) {
        if (WIFSIGNALED(st) != 0) {
            *signo = WTERMSIG(st);
        } else if (WIFEXITED(st) != 0) {
            *code = WEXITSTATUS(st);
        } else {
            /* neither signalled nor exited: nothing to report */
        }
        return 0;
    }
    if (r == 0) {
        return 1;
    }
    /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
     * waitpid() on failure */
    if (errno == ECHILD) {
        /* Not our child (started before ota-core): fall back to existence
         * check. */
        return kill(pid, 0) == 0 ? 1 : 0;
    }
    return -errno;
}

/*
 * Every call into a worker or a service-proxy is bounded. A bounded
 * TimerTimeout() is not enough: the channels created by name_attach() and
 * resmgr_attach() have _NTO_CHF_UNBLOCK set, so once the server has received a
 * message the reply timeout only delivers an unblock pulse and the client stays
 * REPLY-blocked until the server replies. A worker that is stopped (SIGSTOP),
 * hung or malicious would block ota-core forever, and with it the SOVD gateway
 * and self-healing.
 *
 * Each call therefore runs in a detached helper thread and the caller waits at
 * most WORKER_TIMEOUT_NS. Messages live in job-owned memory, because the kernel
 * may copy them after the caller gave up. An abandoned job stays registered
 * under its key (worker name or proxy path) until the helper returns, which
 * happens once the hung worker is killed; meanwhile calls for that key fail
 * fast with ETIMEDOUT and the engine treats the worker as not answering.
 */
#define WORKER_CONN_MAX 16
#define JOB_PENDING_MAX 32

typedef struct bjob bjob_t;
struct bjob {
    char key[64];
    int (*fn)(bjob_t *); /* runs in the helper thread; returns >= 0 or -errno */
    void (*cleanup)(
        bjob_t *); /* abandoned job finished: release what fn acquired  */
    int rc;
    int done;
    int abandoned;
    int coid;
    int dcmd;
    pid_t server_pid;
    size_t slen, rlen;
    char *sbuf, *rbuf; /* point into the same allocation as the job */
};

static struct {
    char name[48];
    int coid;
} g_conn[WORKER_CONN_MAX];

static pthread_mutex_t g_job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_job_cond;
static pthread_once_t g_job_once = PTHREAD_ONCE_INIT;
static bjob_t *g_job_pending[JOB_PENDING_MAX];

static void job_init(void) {
    pthread_condattr_t ca;

    (void)pthread_condattr_init(&ca);
    (void)pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    (void)pthread_cond_init(&g_job_cond, &ca);
    (void)pthread_condattr_destroy(&ca);
}

static bjob_t *job_new(const char *key, size_t slen, size_t rlen) {
    bjob_t *j = calloc(1, sizeof(*j) + slen + rlen);

    if (j == NULL) {
        return NULL;
    }
    (void)snprintf(j->key, sizeof(j->key), "%s", key);
    j->coid = -1;
    j->server_pid = -1;
    j->slen = slen;
    j->rlen = rlen;
    j->sbuf = (char *)(j + 1);
    j->rbuf = j->sbuf + slen;
    return j;
}

/* Caller holds g_job_lock. */
static int job_pending(const char *key) {
    for (int i = 0; i < JOB_PENDING_MAX; i++) {
        if (g_job_pending[i] != NULL &&
            strcmp(g_job_pending[i]->key, key) == 0) {
            return 1;
        }
    }
    return 0;
}

static void *job_thread(void *arg) {
    bjob_t *j = arg;
    int rc = j->fn(j);

    (void)pthread_mutex_lock(&g_job_lock);
    j->rc = rc;
    if (j->abandoned != 0) {
        for (int i = 0; i < JOB_PENDING_MAX; i++) {
            if (g_job_pending[i] == j) {
                g_job_pending[i] = NULL;
            }
        }
        (void)pthread_cond_broadcast(&g_job_cond);
        (void)pthread_mutex_unlock(&g_job_lock);
        if (j->cleanup != NULL) {
            j->cleanup(j);
        }
        free(j);
        return NULL;
    }
    j->done = 1;
    (void)pthread_cond_broadcast(&g_job_cond);
    (void)pthread_mutex_unlock(&g_job_lock);
    return NULL;
}

/*
 * Runs j->fn in a helper thread for at most WORKER_TIMEOUT_NS (including the
 * time spent waiting for an earlier, still blocked job with the same key).
 * Returns 1 when the job completed: the result is in j->rc and the caller frees
 * j. Otherwise j has been taken over and the result is -ETIMEDOUT (abandoned;
 * the helper frees j and calls j->cleanup when fn returns), -EBUSY (an earlier
 * job with the same key is still blocked; fn did not run) or another -errno (fn
 * did not run).
 */
static int job_run(bjob_t *j) {
    pthread_attr_t attr;
    pthread_t tid;
    struct timespec ts;
    const uint64_t timeout_frac_ns = WORKER_TIMEOUT_NS % 1000000000ULL;
    const uint64_t timeout_s = WORKER_TIMEOUT_NS / 1000000000ULL;
    int err = EOK;

    (void)pthread_once(&g_job_once, job_init);
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_nsec += (long)timeout_frac_ns;
    ts.tv_sec += (time_t)timeout_s + ts.tv_nsec / 1000000000L;
    ts.tv_nsec %= 1000000000L;

    (void)pthread_mutex_lock(&g_job_lock);
    while (job_pending(j->key) != 0 && err != ETIMEDOUT) {
        err = pthread_cond_timedwait(&g_job_cond, &g_job_lock, &ts);
    }
    if (job_pending(j->key) != 0) {
        (void)pthread_mutex_unlock(&g_job_lock);
        free(j);
        return -EBUSY; /* an earlier call to this server is still blocked */
    }
    (void)pthread_mutex_unlock(&g_job_lock);

    (void)pthread_attr_init(&attr);
    (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    err = pthread_create(&tid, &attr, job_thread, j);
    (void)pthread_attr_destroy(&attr);
    if (err != EOK) {
        free(j);
        return -err;
    }

    err = EOK;
    (void)pthread_mutex_lock(&g_job_lock);
    while (j->done == 0 && err != ETIMEDOUT) {
        err = pthread_cond_timedwait(&g_job_cond, &g_job_lock, &ts);
    }
    if (j->done != 0) {
        (void)pthread_mutex_unlock(&g_job_lock);
        return 1;
    }
    j->abandoned = 1;
    for (int i = 0; i < JOB_PENDING_MAX; i++) {
        if (g_job_pending[i] == NULL) {
            g_job_pending[i] = j;
            break;
        }
    }
    (void)pthread_mutex_unlock(&g_job_lock);
    return -ETIMEDOUT;
}

/* name_open() sends _IO_CONNECT to the worker and makes several kernel calls.
 */
static int open_fn(bjob_t *j) {
    int coid = name_open(j->key, 0);

    return coid == -1 ? -errno : coid;
}

static void open_cleanup(bjob_t *j) {
    if (j->rc >= 0) {
        (void)name_close(j->rc);
    }
}

static int name_open_bounded(const char *name) {
    bjob_t *j = job_new(name, 0, 0);
    int rc;

    if (j == NULL) {
        errno = ENOMEM;
        return -1;
    }
    j->fn = open_fn;
    j->cleanup = open_cleanup;
    rc = job_run(j);
    if (rc == 1) {
        rc = j->rc;
        free(j);
    } else if (rc == -EBUSY) {
        rc = -ETIMEDOUT;
    } else {
        /* -ETIMEDOUT or another -errno: returned as is */
    }
    if (rc < 0) {
        errno = -rc;
        return -1;
    }
    return rc;
}

/* Trusted uid per app (ota_engine trust_app), checked against every new worker
 * connection. */
static struct {
    char app[ECU_APP_ID_MAX];
    int uid;
} g_trusted[OTA_MAX_APPS];

static int q_trust_app(void *ctx, const ecu_config_t *app) {
    int free_i = -1;

    (void)ctx;
    for (int i = 0; i < OTA_MAX_APPS; i++) {
        if (strcmp(g_trusted[i].app, app->app) == 0) {
            g_trusted[i].uid = app->uid;
            return 0;
        }
        if (free_i < 0 && g_trusted[i].app[0] == '\0') {
            free_i = i;
        }
    }
    if (free_i < 0) {
        return -ENOSPC;
    }
    (void)snprintf(g_trusted[free_i].app, sizeof(g_trusted[free_i].app), "%s",
                   app->app);
    g_trusted[free_i].uid = app->uid;
    return 0;
}

/*
 * Anyone may name_attach() a free worker name, and ota-core kills by the pid
 * behind it: the server must run as the app's trusted uid. A worker answers
 * _IO_CONNECT only once it has reached its final uid, so checking right after
 * the open is enough.
 */
static int verify_worker(const char *app, const char *name, int coid) {
    pid_t pid = -1;
    int euid = -1, rc = -EACCES;

    for (int i = 0; i < OTA_MAX_APPS; i++) {
        if (g_trusted[i].app[0] != '\0' && strcmp(g_trusted[i].app, app) == 0) {
            rc = ecu_server_verify(coid, g_trusted[i].uid, &pid, &euid);
            if (rc == -EACCES) {
                (void)slog2f(g_log, 0, SLOG2_ERROR,
                             "security: %s served by pid %d running as uid %d, "
                             "expected %d: refused",
                             name, (int)pid, euid, g_trusted[i].uid);
            }
            return rc;
        }
    }
    (void)slog2f(g_log, 0, SLOG2_ERROR,
                 "security: %s: no trusted config for app %s", name, app);
    return rc;
}

static int worker_coid(const char *app, const char *name, int fresh) {
    int free_i = -1, rc;

    for (int i = 0; i < WORKER_CONN_MAX; i++) {
        if (g_conn[i].name[0] == '\0') {
            if (free_i < 0) {
                free_i = i;
            }
        } else if (strcmp(g_conn[i].name, name) == 0) {
            if (fresh == 0) {
                return g_conn[i].coid;
            }
            (void)name_close(g_conn[i].coid);
            g_conn[i].name[0] = '\0';
            if (free_i < 0) {
                free_i = i;
            }
        } else {
            /* another worker's connection */
        }
    }
    if (free_i < 0) {
        free_i = 0; /* table full: recycle the first entry */
        (void)name_close(g_conn[0].coid);
        g_conn[0].name[0] = '\0';
    }
    g_conn[free_i].coid = name_open_bounded(name);
    if (g_conn[free_i].coid == -1) {
        g_conn[free_i].name[0] = '\0';
        return -1;
    }
    if ((rc = verify_worker(app, name, g_conn[free_i].coid)) != 0) {
        (void)name_close(g_conn[free_i].coid);
        g_conn[free_i].name[0] = '\0';
        errno = -rc;
        return -1;
    }
    (void)snprintf(g_conn[free_i].name, sizeof(g_conn[free_i].name), "%s",
                   name);
    return g_conn[free_i].coid;
}

/* Drops a cached connection without closing it: an abandoned helper still uses
 * it. */
static void worker_forget(const char *name) {
    for (int i = 0; i < WORKER_CONN_MAX; i++) {
        if (g_conn[i].name[0] != '\0' && strcmp(g_conn[i].name, name) == 0) {
            g_conn[i].name[0] = '\0';
        }
    }
}

static int send_fn(bjob_t *j) {
    uint64_t timeout = WORKER_TIMEOUT_NS;

    (void)TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                       NULL, &timeout, NULL);
    if (MsgSend(j->coid, j->sbuf, j->slen, j->rbuf, j->rlen) == -1) {
        return -errno;
    }
    {
        struct _server_info si;
        j->server_pid =
            ConnectServerInfo(0, j->coid, &si) == j->coid ? si.pid : -1;
    }
    return 0;
}

static void send_cleanup(bjob_t *j) { (void)name_close(j->coid); }

/* *server_pid (optional): pid of the process that actually answered, from the
 * kernel. */
static int worker_send(const char *app, uint8_t slot, const void *smsg,
                       size_t slen, void *rmsg, size_t rlen,
                       pid_t *server_pid) {
    char name[48];
    int rc = -EIO;

    (void)snprintf(name, sizeof(name), ECU_NAME_FMT, app, ecu_slot_char(slot));
    for (int attempt = 0; attempt < 2; attempt++) {
        int coid = worker_coid(app, name, attempt > 0);
        bjob_t *j;

        if (coid == -1) {
            return -errno;
        }
        if ((j = job_new(name, slen, rlen)) == NULL) {
            return -ENOMEM;
        }
        (void)memcpy(j->sbuf, smsg, slen);
        j->coid = coid;
        j->fn = send_fn;
        j->cleanup = send_cleanup;
        rc = job_run(j);
        if (rc != 1) {
            if (rc == -ETIMEDOUT) {
                worker_forget(
                    name); /* the helper owns and closes the connection */
            }
            return rc == -EBUSY ? -ETIMEDOUT : rc;
        }
        rc = j->rc;
        if (rc == 0) {
            if (rlen > 0u) {
                (void)memcpy(rmsg, j->rbuf, rlen);
            }
            if (server_pid != NULL) {
                *server_pid = j->server_pid;
            }
        }
        free(j);
        if (rc == 0) {
            return 0;
        }
        /* Server gone (worker restarted under the same name): reconnect once.
         */
        if (rc != -ESRCH && rc != -EBADF && rc != -ENOTCONN) {
            return rc;
        }
    }
    return rc;
}

static int q_ping(void *ctx, const char *app, uint8_t slot, ecu_meta_t *meta) {
    ecu_msg_hdr_t req = {.type = ECU_MSG_PING};
    pid_t pid = -1;
    int rc;

    (void)ctx;
    rc = worker_send(app, slot, &req, sizeof(req), meta, sizeof(*meta), &pid);
    /* Never trust the pid a worker reports about itself: ota-core kills by pid.
     */
    if (rc == 0) {
        if (pid <= 0) {
            return -EIO;
        }
        meta->pid = (uint32_t)pid;
    }
    return rc;
}

static int q_control(void *ctx, const char *app, uint8_t slot, uint16_t op) {
    ecu_msg_hdr_t req = {.type = ECU_MSG_CONTROL, .op = op};

    (void)ctx;
    return worker_send(app, slot, &req, sizeof(req), NULL, 0, NULL);
}

/* The proxy is single-threaded and blocks while its worker does not answer. */
static int devctl_fn(bjob_t *j) {
    int fd, rc;

    fd = open(j->key, O_RDONLY);
    if (fd == -1) {
        return -errno;
    }
    rc = devctl(fd, j->dcmd, j->rbuf, j->rlen, NULL);
    (void)close(fd);
    return rc == EOK ? 0 : -rc;
}

static int proxy_devctl(const char *app, int dcmd, void *data, size_t len) {
    char path[64];
    bjob_t *j;
    int rc;

    (void)snprintf(path, sizeof(path), ECU_DEV_DIR "/%s", app);
    if ((j = job_new(path, 0, len)) == NULL) {
        return -ENOMEM;
    }
    (void)memcpy(j->rbuf, data, len);
    j->dcmd = dcmd;
    j->fn = devctl_fn;
    rc = job_run(j);
    if (rc != 1) {
        return rc == -EBUSY ? -ETIMEDOUT : rc;
    }
    rc = j->rc;
    if (rc == 0) {
        (void)memcpy(data, j->rbuf, len);
    }
    free(j);
    return rc;
}

static int q_proxy_switch(void *ctx, const char *app, uint8_t slot) {
    ecu_switch_req_t req;

    (void)ctx;
    (void)memset(&req, 0, sizeof(req));
    req.slot = slot;
    req.timeout_ms = 200;
    return proxy_devctl(app, DCMD_ECU_PROXY_SWITCH, &req, sizeof(req));
}

static int q_read_data(void *ctx, const char *app, ecu_data_t *d) {
    (void)ctx;
    return proxy_devctl(app, DCMD_ECU_GET_DATA, d, sizeof(*d));
}

static int q_selftest(void *ctx, const char *app, ecu_selftest_t *st) {
    (void)ctx;
    return proxy_devctl(app, DCMD_ECU_SELFTEST, st, sizeof(*st));
}

static void q_log(void *ctx, int level, const char *msg) {
    static const uint8_t sev[] = {SLOG2_ERROR, SLOG2_WARNING, SLOG2_INFO};

    (void)ctx;
    (void)slog2c(g_log, 0, sev[level < 0 || level > 2 ? 2 : level], msg);
    if (level <= OTA_LOG_WARN) {
        (void)fprintf(stderr, "ota-core: %s\n", msg);
    }
}

/*
 * Private (non-shared) mappings: heap, stacks, code and data. Only growth
 * during the trial is judged, and code/data do not grow. Counting only MAP_ANON
 * mappings missed the heap growth of a leaking worker on QNX 8.0.
 */
static int q_proc_mem(void *ctx, int pid, uint64_t *bytes) {
    procfs_mapinfo *maps = NULL;
    char path[64];
    int fd, n = 0, got = 0, rc;

    (void)ctx;
    (void)snprintf(path, sizeof(path), "/proc/%d/ctl", pid);
    fd = open(path, O_RDONLY);
    if (fd == -1) {
        return -errno;
    }
    rc = devctl(fd, DCMD_PROC_MAPINFO, NULL, 0, &n);
    if (rc == EOK && n > 0) {
        n += 16; /* the map may grow between the two calls */
        maps = calloc((size_t)n, sizeof(*maps));
        rc = (maps != NULL) ? devctl(fd, DCMD_PROC_MAPINFO, maps,
                                     (size_t)n * sizeof(*maps), &got)
                            : ENOMEM;
    }
    (void)close(fd);
    if (rc != EOK) {
        free(maps);
        return -rc;
    }
    *bytes = 0;
    for (int i = 0; i < got && i < n; i++) {
        if ((maps[i].flags & MAP_SHARED) == 0u) {
            *bytes += maps[i].size;
        }
    }
    free(maps);
    return 0;
}

typedef struct {
    char suffix[16]; /* ".<pid>" of the slog2 file name */
    size_t suffix_len;
    int pid;
    int seen;
    ota_log_scan_t *out;
} scan_ctx_t;

/*
 * A trial worker is a fresh process, so every entry it logged is judged:
 * matching by pid avoids depending on the unit of the slog2 timestamps. The
 * file name is
 * "<buffer set>.<pid>" (or "<buffer set>.<pid>..<n>").
 */
static int from_trial(const slog2_packet_info_t *info, const scan_ctx_t *sc) {
    const char *p;

    if (info->owner_pid != 0u && (int)info->owner_pid == sc->pid) {
        return 1;
    }
    for (p = strstr(info->file_name, sc->suffix); p != NULL;
         p = strstr(p + 1, sc->suffix)) {
        if (p[sc->suffix_len] == '\0' || p[sc->suffix_len] == '.') {
            return 1;
        }
    }
    return 0;
}

static int on_packet(slog2_packet_info_t *info, void *payload, void *param) {
    scan_ctx_t *sc = param;
    char msg[OTA_MSG_TEXT_MAX];
    size_t n;

    if (from_trial(info, sc) == 0) {
        return 0;
    }
    sc->seen++;
    if (info->data_type != SLOG2_TYPE_ASCII_STRING ||
        info->severity > SLOG2_ERROR) {
        return 0;
    }
    n = info->data_size < sizeof(msg) - 1u ? info->data_size : sizeof(msg) - 1u;
    (void)memcpy(msg, payload, n);
    msg[n] = '\0';
    if (strncmp(msg, "security:", 9) == 0) {
        if (sc->out->security++ == 0) {
            (void)memcpy(sc->out->msg, msg, n + 1u);
        }
    } else if (sc->out->errors++ == 0 && sc->out->security == 0) {
        (void)memcpy(sc->out->msg, msg, n + 1u);
    } else {
        /* only the first message is kept */
    }
    return 0;
}

static int q_log_scan(void *ctx, const char *app, uint8_t slot, int pid,
                      uint64_t since_ns, ota_log_scan_t *out) {
    slog2_packet_info_t info = SLOG2_PACKET_INFO_INIT,
                        all_info = SLOG2_PACKET_INFO_INIT;
    char match[96];
    char *c;
    scan_ctx_t sc;

    (void)ctx;
    (void)since_ns;
    (void)memset(out, 0, sizeof(*out));
    if (pid <= 0) {
        return -EINVAL;
    }
    /* The worker registers "ecu-<app>-<slot>"; slogger2 names its file
     * "ecu_<app>_<slot>.<pid>". */
    (void)snprintf(match, sizeof(match), "ecu-%s-%c,ecu_%s_%c", app,
                   ecu_slot_char(slot), app, ecu_slot_char(slot));
    c = strchr(match, ',') + 1;
    while (*c != '\0') {
        if (*c == '-') {
            *c = '_';
        }
        c++;
    }
    (void)memset(&sc, 0, sizeof(sc));
    (void)snprintf(sc.suffix, sizeof(sc.suffix), ".%d", pid);
    sc.suffix_len = strlen(sc.suffix);
    sc.pid = pid;
    sc.out = out;
    if (slog2_parse_all(0, NULL, match, &info, on_packet, &sc) == -1) {
        return (errno != 0) ? -errno : -EIO;
    }
    if (sc.seen == 0) {
        /* The worker logs at start-up: nothing seen means the match list did
         * not select its file. */
        (void)memset(out, 0, sizeof(*out));
        if (slog2_parse_all(0, NULL, NULL, &all_info, on_packet, &sc) == -1) {
            return (errno != 0) ? -errno : -EIO;
        }
    }
    return 0;
}

static int q_supervise(void *ctx, int app_index, const char *app,
                       uint8_t slot) {
#ifdef OTA_WITH_HAM
    static const struct {
        int type;
        int kind;
        const char *name;
    } conds[] = {
        {CONDDEATH, OTA_HAM_DEATH, "ota-death"},
        {CONDHBEATMISSEDHIGH, OTA_HAM_HEARTBEAT, "ota-heartbeat"},
    };
    char name[48];
    ham_entity_t *eh;
    int rc = 0;

    (void)ctx;
    if (g_ham_ok == 0) {
        return -ENOSYS;
    }
    /* The worker attached itself with ham_attach_self() under this name. */
    (void)snprintf(name, sizeof(name), "ecu-%s-%c", app, ecu_slot_char(slot));
    eh = ham_entity_handle(0, name, 0);
    if (eh == NULL) {
        return -errno;
    }
    for (size_t i = 0; i < sizeof(conds) / sizeof(conds[0]); i++) {
        ham_condition_t *ch =
            ham_condition(eh, conds[i].type, conds[i].name, 0);
        ham_action_t *ah;
        uint32_t value;

        if (ch == NULL) {
            /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
             * ham_condition() on failure */
            if (errno != EEXIST) {
                rc = -errno;
            }
            continue;
        }
        value = OTA_HAM_VALUE((uint32_t)app_index, (uint32_t)slot,
                              (uint32_t)conds[i].kind);
        ah = ham_action_notify_pulse(ch, "ota-notify", 0, getpid(), g_chid,
                                     OTA_HAM_PULSE_CODE, (int)value, 0);
        if (ah == NULL) {
            rc = -errno;
        } else {
            (void)ham_action_handle_free(ah);
        }
        (void)ham_condition_handle_free(ch);
    }
    (void)ham_entity_handle_free(eh);
    return rc;
#else
    (void)ctx;
    (void)app_index;
    (void)app;
    (void)slot;
    return -ENOSYS;
#endif
}

typedef struct {
    void (*fn)(void *);
    void *arg;
} async_job_t;

static void *async_thread(void *x) {
    async_job_t job = *(async_job_t *)x;

    free(x);
    job.fn(job.arg);
    return NULL;
}

/*
 * Package and slot verification (up to 16 MiB of I/O and SHA-512) in a detached
 * thread, one priority below ota-core's: the message loop keeps answering the
 * gateway within its timeouts and trial supervision and self-healing keep
 * running.
 */
static int q_run_async(void *ctx, void (*fn)(void *), void *arg) {
    async_job_t *job = malloc(sizeof(*job));
    struct sched_param sp;
    pthread_attr_t attr;
    pthread_t tid;
    int policy, rc;

    (void)ctx;
    if (job == NULL) {
        return -ENOMEM;
    }
    job->fn = fn;
    job->arg = arg;
    (void)pthread_attr_init(&attr);
    (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_getschedparam(pthread_self(), &policy, &sp) == EOK &&
        sp.sched_priority > 1) {
        sp.sched_priority--;
        (void)pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
        (void)pthread_attr_setschedpolicy(&attr, policy);
        (void)pthread_attr_setschedparam(&attr, &sp);
    }
    rc = pthread_create(&tid, &attr, async_thread, job);
    (void)pthread_attr_destroy(&attr);
    if (rc != EOK) {
        free(job);
        return -rc;
    }
    return 0;
}

int ota_qnx_pulse_from_ham(int scoid) {
    struct _client_info ci;

    if (g_ham_pid > 0) {
        if (ConnectClientInfo(scoid, &ci, 0) != -1 && ci.pid == g_ham_pid) {
            return 1;
        }
    }
    return 0;
}

int ota_qnx_platform(ota_platform_t *p, int chid) {
    g_chid = chid;
#ifdef OTA_WITH_HAM
    g_ham_ok = (ham_connect(0) == 0) ? 1 : 0;
    if (g_ham_ok != 0) {
        /* HAM's pid, to authenticate its notify pulses: the server behind
         * /proc/ham. */
        struct _server_info si;
        int fd = open("/proc/ham", O_RDONLY);
        if (fd != -1) {
            if (ConnectServerInfo(0, fd, &si) == fd) {
                g_ham_pid = si.pid;
            }
            (void)close(fd);
        }
    }
#endif
    (void)memset(p, 0, sizeof(*p));
    p->now_ns = q_now;
    p->spawn = q_spawn;
    p->kill = q_kill;
    p->poll_exit = q_poll_exit;
    p->ping = q_ping;
    p->control = q_control;
    p->proxy_switch = q_proxy_switch;
    p->read_data = q_read_data;
    p->selftest = q_selftest;
    p->log = q_log;
    p->proc_mem = q_proc_mem;
    p->log_scan = q_log_scan;
    p->supervise = q_supervise;
    p->trust_app = q_trust_app;
    p->run_async = q_run_async;
    return g_ham_ok;
}
