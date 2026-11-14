/*
 * sovd-gateway: ASAM SOVD REST API for the QNX vehicle computer.
 *
 * Usage: sovd-gateway [--port=8080] [--bind=0.0.0.0] [--www=<dir>]
 * [--token-file=<file>]
 *                     [--cors=<origin>] [--tick-ms=500] [--confirm-ticks=2]
 *                     [--write-rate=10] [--write-burst=30]
 *                     [--ota-root=<dir>] [--ota-pubkey=<file>]   (simulation
 * backend only)
 *
 * --port=0 picks a free port; the chosen port is printed on stdout.
 */
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fault_store.h"
#include "http.h"
#include "sovd_api.h"
#include "sovd_backend.h"
#include "sovd_monitor.h"

#ifndef SOVD_GATEWAY_VERSION
#define SOVD_GATEWAY_VERSION "0.2.0"
#endif

#define TOKEN_MIN_LEN 16
#define BACKEND_TICK_MS 100

static volatile sig_atomic_t g_stop;

static void on_signal(int signo) {
    (void)signo;
    g_stop = 1;
}

static uint64_t clock_ns(clockid_t id) {
    struct timespec ts;

    (void)clock_gettime(id, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static int parse_int(const char *s, long min, long max, long *out) {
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

static char *read_token(const char *path) {
    static char token[256];
    FILE *f = fopen(path, "r");
    size_t n;

    if (f == NULL) {
        return NULL;
    }
    n = fread(token, 1, sizeof(token) - 1u, f);
    (void)fclose(f);
    token[n] = '\0';
    while (n > 0u && (token[n - 1u] == '\n' || token[n - 1u] == '\r' ||
                      token[n - 1u] == ' ')) {
        token[--n] = '\0';
    }
    for (size_t i = 0; i < n; i++) {
        if ((unsigned char)token[i] <= 0x20u ||
            (unsigned char)token[i] >= 0x7fu) {
            return NULL;
        }
    }
    return n >= (size_t)TOKEN_MIN_LEN ? token : NULL;
}

static void usage(const char *prog) {
    (void)fprintf(
        stderr,
        "usage: %s [--port=8080] [--bind=ADDR] [--www=DIR] "
        "[--token-file=FILE]\n"
        "          [--cors=ORIGIN] [--tick-ms=500] [--confirm-ticks=2]\n"
        "          [--write-rate=10] [--write-burst=30]   (per client, 0 = no "
        "limit)\n"
        "          [--ota-root=DIR] [--ota-pubkey=FILE]\n",
        prog);
}

int main(int argc, char **argv) {
    static fault_store_t faults;
    static sovd_monitor_t monitor;
    static ratelimit_t write_limit;
    sovd_backend_t backend;
    sovd_backend_opts_t opts;
    sovd_api_t api;
    http_server_t *srv;
    const char *bind_addr = NULL;
    long port = 8080, tick_ms = 500, confirm = 2, write_rate = 10,
         write_burst = 30;
    uint64_t next_tick, next_backend_tick;
    struct sigaction sa;

    (void)memset(&api, 0, sizeof(api));
    (void)memset(&opts, 0, sizeof(opts));
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];

        if (strncmp(a, "--port=", 7) == 0) {
            if (parse_int(a + 7, 0, 65535, &port) != 0) {
                goto bad;
            }
        } else if (strncmp(a, "--bind=", 7) == 0) {
            bind_addr = a + 7;
        } else if (strncmp(a, "--www=", 6) == 0) {
            api.www_dir = a + 6;
        } else if (strncmp(a, "--token-file=", 13) == 0) {
            api.token = read_token(a + 13);
            if (api.token == NULL) {
                (void)fprintf(stderr,
                              "%s: token file %s missing or invalid "
                              "(printable, >= %d chars)\n",
                              argv[0], a + 13, TOKEN_MIN_LEN);
                return EXIT_FAILURE;
            }
        } else if (strncmp(a, "--cors=", 7) == 0) {
            api.cors_origin = a + 7;
        } else if (strncmp(a, "--tick-ms=", 10) == 0) {
            if (parse_int(a + 10, 50, 60000, &tick_ms) != 0) {
                goto bad;
            }
        } else if (strncmp(a, "--confirm-ticks=", 16) == 0) {
            if (parse_int(a + 16, 1, 1000, &confirm) != 0) {
                goto bad;
            }
        } else if (strncmp(a, "--write-rate=", 13) == 0) {
            if (parse_int(a + 13, 0, 10000, &write_rate) != 0) {
                goto bad;
            }
        } else if (strncmp(a, "--write-burst=", 14) == 0) {
            if (parse_int(a + 14, 1, 10000, &write_burst) != 0) {
                goto bad;
            }
        } else if (strncmp(a, "--ota-root=", 11) == 0) {
            opts.ota_root = a + 11;
        } else if (strncmp(a, "--ota-pubkey=", 13) == 0) {
            opts.ota_pubkey = a + 13;
        } else {
            goto bad;
        }
        continue;
    bad:
        (void)fprintf(stderr, "%s: invalid option '%s'\n", argv[0], a);
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    if (sovd_backend_init(&backend, &opts) != 0) {
        (void)fprintf(stderr, "%s: backend initialisation failed\n", argv[0]);
        return EXIT_FAILURE;
    }
    fs_init(&faults, (uint32_t)confirm);
    sovd_monitor_init(&monitor);
    api.backend = &backend;
    api.faults = &faults;
    api.version = SOVD_GATEWAY_VERSION;
    if (write_rate > 0) {
        ratelimit_init(&write_limit, (double)write_rate, (double)write_burst);
        api.write_limit = &write_limit;
    }

    srv = http_server_open(bind_addr, (int)port, 32, 5000);
    if (srv == NULL) {
        (void)fprintf(stderr, "%s: cannot listen on %s:%ld: %s\n", argv[0],
                      (bind_addr != NULL) ? bind_addr : "0.0.0.0", port,
                      strerror(errno));
        return EXIT_FAILURE;
    }

    (void)memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    (void)sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);
    (void)signal(SIGPIPE, SIG_IGN);

    (void)printf(
        "sovd-gateway %s (%s backend) listening on port %d, writes %s\n",
        SOVD_GATEWAY_VERSION, backend.name, http_server_port(srv),
        (api.token != NULL) ? "require a bearer token"
                            : "are NOT authenticated");
    (void)fflush(stdout);

    next_tick = next_backend_tick = clock_ns(CLOCK_MONOTONIC);
    while (g_stop == 0) {
        uint64_t now = clock_ns(CLOCK_MONOTONIC);
        uint64_t wake;
        int wait_ms;

        if (backend.tick != NULL && now >= next_backend_tick) {
            backend.tick(backend.ctx);
            next_backend_tick = now + (uint64_t)BACKEND_TICK_MS * 1000000u;
        }
        if (now >= next_tick) {
            sovd_monitor_tick(&monitor, &backend, &faults,
                              clock_ns(CLOCK_REALTIME));
            next_tick = now + (uint64_t)tick_ms * 1000000u;
        }
        wake = backend.tick != NULL && next_backend_tick < next_tick
                   ? next_backend_tick
                   : next_tick;
        if (wake > now) {
            uint64_t wait_ms64 = (wake - now) / 1000000u;

            wait_ms = (int)wait_ms64;
        } else {
            wait_ms = 0;
        }
        if (wait_ms < 1) {
            wait_ms = 1;
        }
        if (http_server_poll(srv, wait_ms, sovd_api_handle, &api) != 0) {
            (void)fprintf(stderr, "%s: poll failed: %s\n", argv[0],
                          strerror(errno));
            break;
        }
    }
    http_server_close(srv);
    return EXIT_SUCCESS;
}
