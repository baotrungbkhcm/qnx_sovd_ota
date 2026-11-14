#include "sovd_api.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ecu_proto.h"
#include "ecu_sort.h"
#include "jtok.h"

#define MAX_SEGS 8
#define LOG_LIMIT_DEF 50
#define LOG_LIMIT_MAX 200
#define STATIC_MAX (512u * 1024u)

typedef struct {
    const sovd_api_t *api;
    const http_request_t *req;
    http_response_t *resp;
    const char *seg[MAX_SEGS];
    int nseg;
    char pathbuf[HTTP_MAX_PATH];
} ctx_t;

static uint64_t mono_ms(void) {
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ------------------------------------------------------------------------ */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------ */

static void json_begin(ctx_t *c, int status) {
    c->resp->status = status;
    (void)snprintf(c->resp->content_type, sizeof(c->resp->content_type),
                   "application/json");
    sb_reset(&c->resp->body);
}

/* SOVD GenericError: error_code from the SOVD set, vendor_code when error_code
 * = vendor-specific. */
static void error_reply(ctx_t *c, int status, const char *error_code,
                        const char *vendor_code, const char *message) {
    sbuf_t *b = &c->resp->body;
    int first = 1;

    json_begin(c, status);
    sb_puts(b, "{");
    sb_json_key(b, &first, "error_code");
    sb_json_str(b, error_code, (size_t)-1);
    if (vendor_code != NULL) {
        sb_json_key(b, &first, "vendor_code");
        sb_json_str(b, vendor_code, (size_t)-1);
    }
    sb_json_key(b, &first, "message");
    sb_json_str(b, message, (size_t)-1);
    sb_puts(b, "}");
}

static void not_found(ctx_t *c) {
    error_reply(c, 404, "vendor-specific", "resource-not-found",
                "Resource not found");
}

static void method_not_allowed(ctx_t *c, const char *allow) {
    error_reply(c, 405, "vendor-specific", "method-not-allowed",
                "Method not allowed");
    (void)http_add_header(c->resp, "Allow", allow);
}

/* Map a backend error to an HTTP/SOVD error. */
static void backend_error(ctx_t *c, int rc) {
    switch (rc) {
        case -ENOENT:
            not_found(c);
            break;
        case -EAGAIN:
        case -ETIMEDOUT:
        case -ESRCH:
            error_reply(c, 503, "not-responding", NULL,
                        "Application did not respond");
            break;
        case -EACCES:
        case -EPERM:
            error_reply(c, 403, "insufficient-access-rights", NULL,
                        "Data item is read-only");
            break;
        case -ERANGE:
        case -EINVAL:
            error_reply(c, 400, "vendor-specific", "invalid-value",
                        "Value out of range or malformed");
            break;
        case -EBUSY:
            error_reply(c, 409, "precondition-not-fulfilled", NULL,
                        "Rejected in the current vehicle state");
            break;
        case -EINPROGRESS:
            error_reply(c, 409, "update-process-in-progress", NULL,
                        "Another update is being processed");
            break;
        case -ENOEXEC:
            error_reply(c, 409, "precondition-not-fulfilled", NULL,
                        "Update package is not prepared");
            break;
        default:
            error_reply(c, 500, "sovd-server-failure", NULL, strerror(-rc));
            break;
    }
}

static bool is_method(const ctx_t *c, const char *m) {
    return strcmp(c->req->method, m) == 0;
}

/* "key":"/sovd/v1/<coll>/<id><suffix>" */
static void href(sbuf_t *b, int *first, const char *key, const char *coll,
                 const char *id, const char *suffix) {
    char path[HTTP_MAX_PATH + 64u];

    (void)snprintf(path, sizeof(path), SOVD_BASE "/%s/%s%s", coll, id, suffix);
    sb_json_key(b, first, key);
    sb_json_str(b, path, (size_t)-1);
}

static int split_path(ctx_t *c, const char *path) {
    char *p, *save = NULL;

    (void)snprintf(c->pathbuf, sizeof(c->pathbuf), "%s", path);
    c->nseg = 0;
    if (strstr(c->pathbuf, "//") != NULL) {
        return -1;
    }
    p = strtok_r(c->pathbuf, "/", &save);
    while (p != NULL) {
        if (c->nseg >= MAX_SEGS) {
            return -1;
        }
        c->seg[c->nseg++] = p;
        p = strtok_r(NULL, "/", &save);
    }
    return 0;
}

/* Constant-time comparison of the Authorization header against "Bearer
 * <token>". */
static bool authorized(const ctx_t *c) {
    const char *tok = c->api->token;
    const char *h = c->req->authorization;
    size_t tl, hl;
    unsigned diff = 0;

    if (tok == NULL) {
        return true;
    }
    if (strncmp(h, "Bearer ", 7) != 0) {
        return false;
    }
    h += 7;
    tl = strlen(tok);
    hl = strlen(h);
    diff = (unsigned)(tl ^ hl);
    for (size_t i = 0; i < tl; i++) {
        unsigned tc = (unsigned char)tok[i];
        unsigned hc = 0u;

        if (i < hl) {
            hc = (unsigned char)h[i];
        }
        diff |= tc ^ hc;
    }
    return diff == 0u;
}

static bool app_exists(ctx_t *c, const char *app) {
    char ids[SOVD_MAX_APPS][ECU_APP_ID_MAX];
    int n;

    if (ecu_app_id_valid(app) == 0) {
        return false;
    }
    n = c->api->backend->list_apps(c->api->backend->ctx, ids, SOVD_MAX_APPS);
    for (int i = 0; i < n; i++) {
        if (strcmp(ids[i], app) == 0) {
            return true;
        }
    }
    return false;
}

static void entity_ref(sbuf_t *b, const char *id, const char *name,
                       const char *coll) {
    int first = 1;

    sb_puts(b, "{");
    sb_json_key(b, &first, "id");
    sb_json_str(b, id, (size_t)-1);
    sb_json_key(b, &first, "name");
    sb_json_str(b, name, (size_t)-1);
    href(b, &first, "href", coll, id, "");
    sb_puts(b, "}");
}

static void app_list(ctx_t *c) {
    char ids[SOVD_MAX_APPS][ECU_APP_ID_MAX];
    sbuf_t *b = &c->resp->body;
    int n =
        c->api->backend->list_apps(c->api->backend->ctx, ids, SOVD_MAX_APPS);

    if (n < 0) {
        backend_error(c, n);
        return;
    }
    json_begin(c, 200);
    sb_puts(b, "{\"items\":[");
    for (int i = 0; i < n; i++) {
        if (i != 0) {
            sb_puts(b, ",");
        }
        entity_ref(b, ids[i], ids[i], "apps");
    }
    sb_puts(b, "]}");
}

/* ------------------------------------------------------------------------ */
/* Server root and version                                                   */
/* ------------------------------------------------------------------------ */

static void get_version_info(ctx_t *c) {
    sbuf_t *b = &c->resp->body;

    json_begin(c, 200);
    sb_puts(b,
            "{\"sovd_info\":[{\"version\":\"1.0.0\",\"base_uri\":\"" SOVD_BASE
            "\",\"vendor_info\":{");
    sb_puts(b, "\"name\":\"qnx-sovd-ota\",\"version\":");
    sb_json_str(b, (c->api->version != NULL) ? c->api->version : "dev",
                (size_t)-1);
    sb_puts(b, ",\"backend\":");
    sb_json_str(
        b, (c->api->backend->name != NULL) ? c->api->backend->name : "unknown",
        (size_t)-1);
    sb_puts(b, "}}]}");
}

static void get_server(ctx_t *c) {
    json_begin(c, 200);
    sb_puts(&c->resp->body,
            "{\"id\":\"\",\"name\":\"\","
            "\"components\":\"" SOVD_BASE
            "/components\","
            "\"apps\":\"" SOVD_BASE
            "/apps\","
            "\"updates\":\"" SOVD_BASE "/updates\"}");
}

/* ------------------------------------------------------------------------ */
/* Component hpc                                                             */
/* ------------------------------------------------------------------------ */

static const struct {
    const char *id;
    const char *category;
} host_items[] = {
    {"os_name", "identData"}, {"os_release", "identData"},
    {"machine", "identData"}, {"hostname", "identData"},
    {"num_cpus", "sysInfo"},  {"uptime_s", "sysInfo"},
};

static int host_value(sbuf_t *b, const sovd_host_info_t *h, const char *id) {
    if (strcmp(id, "os_name") == 0) {
        sb_json_str(b, h->os_name, sizeof(h->os_name));
    } else if (strcmp(id, "os_release") == 0) {
        sb_json_str(b, h->os_release, sizeof(h->os_release));
    } else if (strcmp(id, "machine") == 0) {
        sb_json_str(b, h->machine, sizeof(h->machine));
    } else if (strcmp(id, "hostname") == 0) {
        sb_json_str(b, h->hostname, sizeof(h->hostname));
    } else if (strcmp(id, "num_cpus") == 0) {
        sb_json_num(b, h->num_cpus);
    } else if (strcmp(id, "uptime_s") == 0) {
        uint64_t uptime_s = h->uptime_ms / 1000u;
        sb_json_num(b, (double)uptime_s);
    } else {
        return -1;
    }
    return 0;
}

static void handle_component(ctx_t *c) {
    sbuf_t *b = &c->resp->body;
    const char *id;

    if (c->nseg == 1) { /* /components */
        if (!is_method(c, "GET")) {
            method_not_allowed(c, "GET");
            return;
        }
        json_begin(c, 200);
        sb_puts(b, "{\"items\":[");
        entity_ref(b, SOVD_COMPONENT_ID, "Vehicle HPC (QNX OS 8.0)",
                   "components");
        sb_puts(b, "]}");
        return;
    }
    id = c->seg[1];
    if (strcmp(id, SOVD_COMPONENT_ID) != 0) {
        error_reply(c, 404, "vendor-specific", "entity-not-found",
                    "Entity not found");
        return;
    }
    if (!is_method(c, "GET")) {
        method_not_allowed(c, "GET");
        return;
    }
    if (c->nseg == 2) { /* /components/hpc */
        int first = 1;
        json_begin(c, 200);
        sb_puts(b, "{");
        sb_json_key(b, &first, "id");
        sb_json_str(b, id, (size_t)-1);
        sb_json_key(b, &first, "name");
        sb_json_str(b, "Vehicle HPC (QNX OS 8.0)", (size_t)-1);
        href(b, &first, "data", "components", id, "/data");
        href(b, &first, "hosts", "components", id, "/hosts");
        sb_puts(b, "}");
        return;
    }
    if (c->nseg == 3 && strcmp(c->seg[2], "hosts") == 0) {
        app_list(c);
        return;
    }
    if (strcmp(c->seg[2], "data") == 0 && c->nseg <= 4) {
        sovd_host_info_t h;
        int rc = c->api->backend->host_info(c->api->backend->ctx, &h);

        if (rc != 0) {
            backend_error(c, rc);
            return;
        }
        json_begin(c, 200);
        if (c->nseg == 3) {
            sb_puts(b, "{\"items\":[");
            for (size_t i = 0; i < sizeof(host_items) / sizeof(host_items[0]);
                 i++) {
                sb_printf(
                    b, "%s{\"id\":\"%s\",\"name\":\"%s\",\"category\":\"%s\"}",
                    (i != 0u) ? "," : "", host_items[i].id, host_items[i].id,
                    host_items[i].category);
            }
            sb_puts(b, "]}");
            return;
        }
        sb_puts(b, "{\"id\":");
        sb_json_str(b, c->seg[3], (size_t)-1);
        sb_puts(b, ",\"data\":");
        if (host_value(b, &h, c->seg[3]) != 0) {
            not_found(c);
            return;
        }
        sb_puts(b, "}");
        return;
    }
    not_found(c);
}

/* ------------------------------------------------------------------------ */
/* Apps                                                                      */
/* ------------------------------------------------------------------------ */

static void get_app(ctx_t *c, const char *app) {
    sbuf_t *b = &c->resp->body;
    int first = 1;

    json_begin(c, 200);
    sb_puts(b, "{");
    sb_json_key(b, &first, "id");
    sb_json_str(b, app, (size_t)-1);
    sb_json_key(b, &first, "name");
    sb_json_str(b, app, (size_t)-1);
    href(b, &first, "data", "apps", app, "/data");
    href(b, &first, "faults", "apps", app, "/faults");
    href(b, &first, "logs", "apps", app, "/logs");
    href(b, &first, "is-located-on", "apps", app, "/is-located-on");
    href(b, &first, "depends-on", "apps", app, "/depends-on");
    href(b, &first, "x-qnx-snapshot", "apps", app, "/x-qnx-snapshot");
    sb_puts(b, "}");
}

static void get_depends_on(ctx_t *c, const char *app) {
    sbuf_t *b = &c->resp->body;
    ecu_meta_t m;
    int rc = c->api->backend->get_meta(c->api->backend->ctx, app, &m);

    if (rc != 0) {
        backend_error(c, rc);
        return;
    }
    json_begin(c, 200);
    sb_puts(b, "{\"items\":[");
    for (uint32_t i = 0; i < m.ndeps && i < (uint32_t)ECU_DEPS_MAX; i++) {
        char dep[ECU_APP_ID_MAX + 1];

        (void)snprintf(dep, sizeof(dep), "%.*s", ECU_APP_ID_MAX,
                       m.depends_on[i]);
        if (i != 0u) {
            sb_puts(b, ",");
        }
        entity_ref(b, dep, dep, "apps");
    }
    sb_puts(b, "]}");
}

/* Data items beyond the simulated signals, derived from the worker meta data.
 */
static const struct {
    const char *id;
    const char *category;
} meta_items[] = {
    {"sw_version", "identData"}, {"active_slot", "sysInfo"},
    {"role", "sysInfo"},         {"pid", "sysInfo"},
    {"criticality", "sysInfo"},  {"uptime_ms", "sysInfo"},
};

static int meta_value(sbuf_t *b, const ecu_meta_t *m, const char *id) {
    char tmp[2] = {ecu_slot_char(m->slot), '\0'};

    if (strcmp(id, "sw_version") == 0) {
        sb_json_str(b, m->version, sizeof(m->version));
    } else if (strcmp(id, "active_slot") == 0) {
        sb_json_str(b, tmp, 2);
    } else if (strcmp(id, "role") == 0) {
        sb_json_str(b,
                    (m->role == (uint8_t)ECU_ROLE_TRIAL) ? "trial" : "active",
                    (size_t)-1);
    } else if (strcmp(id, "pid") == 0) {
        sb_json_num(b, m->pid);
    } else if (strcmp(id, "criticality") == 0) {
        sb_json_str(
            b,
            (m->criticality == (uint8_t)ECU_CRIT_SAFETY) ? "safety" : "comfort",
            (size_t)-1);
    } else if (strcmp(id, "uptime_ms") == 0) {
        uint64_t uptime_ms = m->uptime_ns / 1000000u;
        sb_json_num(b, (double)uptime_ms);
    } else {
        return -1;
    }
    return 0;
}

static const ecu_signal_t *find_sig(const ecu_data_t *d, const char *id) {
    for (uint32_t i = 0; i < d->count && i < (uint32_t)ECU_SIGNALS_MAX; i++) {
        if (strncmp(d->sig[i].id, id, ECU_SIGNAL_ID_MAX) == 0) {
            return &d->sig[i];
        }
    }
    return NULL;
}

static void list_data(ctx_t *c, const char *app) {
    sbuf_t *b = &c->resp->body;
    ecu_data_t d;
    int rc = c->api->backend->get_data(c->api->backend->ctx, app, &d);

    if (rc != 0) {
        backend_error(c, rc);
        return;
    }
    json_begin(c, 200);
    sb_puts(b, "{\"items\":[");
    for (uint32_t i = 0; i < d.count && i < (uint32_t)ECU_SIGNALS_MAX; i++) {
        int first = 1;
        if (i != 0u) {
            sb_puts(b, ",");
        }
        sb_puts(b, "{");
        sb_json_key(b, &first, "id");
        sb_json_str(b, d.sig[i].id, ECU_SIGNAL_ID_MAX);
        sb_json_key(b, &first, "name");
        sb_json_str(b, d.sig[i].id, ECU_SIGNAL_ID_MAX);
        sb_json_key(b, &first, "category");
        sb_json_str(b, "currentData", (size_t)-1);
        sb_puts(b, "}");
    }
    for (size_t i = 0; i < sizeof(meta_items) / sizeof(meta_items[0]); i++) {
        sb_printf(b, "%s{\"id\":\"%s\",\"name\":\"%s\",\"category\":\"%s\"}",
                  (d.count != 0u || i != 0u) ? "," : "", meta_items[i].id,
                  meta_items[i].id, meta_items[i].category);
    }
    sb_puts(b, "]}");
}

static void read_data(ctx_t *c, const char *app, const char *id) {
    sbuf_t *b = &c->resp->body;
    const ecu_signal_t *s;
    ecu_data_t d;
    ecu_meta_t m;
    int rc;

    rc = c->api->backend->get_data(c->api->backend->ctx, app, &d);
    if (rc != 0) {
        backend_error(c, rc);
        return;
    }
    json_begin(c, 200);
    sb_puts(b, "{\"id\":");
    sb_json_str(b, id, (size_t)-1);
    sb_puts(b, ",\"data\":");
    s = find_sig(&d, id);
    if (s != NULL) {
        sb_json_num(b, s->value);
    } else {
        rc = c->api->backend->get_meta(c->api->backend->ctx, app, &m);
        if (rc != 0) {
            backend_error(c, rc);
            return;
        }
        if (meta_value(b, &m, id) != 0) {
            not_found(c);
            return;
        }
    }
    sb_puts(b, "}");
}

static void write_data(ctx_t *c, const char *app, const char *id) {
    const http_request_t *r = c->req;
    jtok_t t[16];
    const size_t ntok = sizeof(t) / sizeof(t[0]);
    ecu_signal_set_t set;
    int n, v, rc;

    if (strncmp(r->content_type, "application/json", 16) != 0) {
        error_reply(c, 415, "vendor-specific", "unsupported-media-type",
                    "Content-Type must be application/json");
        return;
    }
    if (strlen(id) >= sizeof(set.id)) {
        not_found(c);
        return;
    }
    n = jt_parse(r->body, r->body_len, t, (int)ntok);
    v = n > 0 ? jt_obj_get(r->body, t, 0, "data") : -1;
    if (v < 0) {
        error_reply(c, 400, "incomplete-request", NULL,
                    "Body must be a JSON object with member \"data\"");
        return;
    }
    (void)memset(&set, 0, sizeof(set));
    (void)snprintf(set.id, sizeof(set.id), "%s", id);
    if (jt_number(r->body, t, v, &set.value) != 0) {
        char text[8];
        bool gear_ok = false;
        /* Gear may be written as "P", "R", "N" or "D". */
        if (strcmp(id, "gear") == 0) {
            if (jt_string(r->body, t, v, text, sizeof(text)) == 0) {
                gear_ok = ecu_gear_from_str(text, &set.value) == 0;
            }
        }
        if (!gear_ok) {
            error_reply(c, 400, "vendor-specific", "invalid-value",
                        "\"data\" must be a number");
            return;
        }
    }
    rc = c->api->backend->set_signal(c->api->backend->ctx, app, &set);
    if (rc != 0) {
        backend_error(c, rc);
        return;
    }
    c->resp->status = 204;
}

static void fault_json(sbuf_t *b, const fs_fault_t *f) {
    int first = 1;

    sb_puts(b, "{");
    sb_json_key(b, &first, "code");
    sb_json_str(b, f->code, sizeof(f->code));
    sb_json_key(b, &first, "fault_name");
    sb_json_str(b, f->name, sizeof(f->name));
    sb_json_key(b, &first, "severity");
    sb_json_num(b, f->severity);
    sb_json_key(b, &first, "status");
    sb_printf(b,
              "{\"aggregatedStatus\":\"%s\",\"testFailed\":%s,\"pendingDTC\":%"
              "s,\"confirmedDTC\":%s}",
              (f->test_failed != 0u) ? "active" : "passive",
              (f->test_failed != 0u) ? "true" : "false",
              (f->test_failed != 0u && f->confirmed == 0u) ? "true" : "false",
              (f->confirmed != 0u) ? "true" : "false");
    sb_json_key(b, &first, "x-qnx-occurrences");
    sb_json_num(b, f->occurrences);
    sb_json_key(b, &first, "x-qnx-first-occurrence");
    sb_iso8601(b, f->first_ns);
    sb_json_key(b, &first, "x-qnx-last-occurrence");
    sb_iso8601(b, f->last_ns);
    sb_puts(b, "}");
}

static void handle_faults(ctx_t *c, const char *app) {
    fault_store_t *fs = c->api->faults;
    sbuf_t *b = &c->resp->body;

    if (c->nseg == 3) {
        if (is_method(c, "GET")) {
            int n = fs_count(fs, app);
            json_begin(c, 200);
            sb_puts(b, "{\"items\":[");
            for (int i = 0; i < n; i++) {
                if (i != 0) {
                    sb_puts(b, ",");
                }
                fault_json(b, fs_at(fs, app, i));
            }
            sb_puts(b, "]}");
        } else if (is_method(c, "DELETE")) {
            (void)fs_clear_all(fs, app);
            c->resp->status = 204;
        } else {
            method_not_allowed(c, "GET, DELETE");
        }
        return;
    }
    if (c->nseg == 4) {
        const fs_fault_t *f = fs_find(fs, app, c->seg[3]);

        if (is_method(c, "GET")) {
            if (f == NULL) {
                not_found(c);
                return;
            }
            json_begin(c, 200);
            sb_puts(b, "{\"item\":");
            fault_json(b, f);
            sb_puts(b, "}");
        } else if (is_method(c, "DELETE")) {
            if (fs_clear(fs, app, c->seg[3]) != 0) {
                not_found(c);
                return;
            }
            c->resp->status = 204;
        } else {
            method_not_allowed(c, "GET, DELETE");
        }
        return;
    }
    not_found(c);
}

static const char *const severity_names[] = {"fatal", "error", "warn", "info",
                                             "debug"};

typedef struct {
    sovd_log_entry_t *ring;
    int limit;
    int count;   /* total accepted */
    int min_sev; /* include entries with severity <= min_sev */
} log_collect_t;

static int log_collect(const sovd_log_entry_t *e, void *user) {
    log_collect_t *lc = user;

    if (e->severity <= lc->min_sev) {
        lc->ring[lc->count % lc->limit] = *e;
        lc->count++;
    }
    return 0;
}

/* Parses ?limit=&severity=; replies 400 and returns -1 on invalid values. */
static int parse_log_query(ctx_t *c, int *limit, int *min_sev) {
    char val[16];

    *limit = LOG_LIMIT_DEF;
    *min_sev = SOVD_LOG_DEBUG;
    if (http_query_param(c->req->query, "limit", val, sizeof(val)) == 0) {
        char *end;
        long l;

        errno = 0;
        l = strtol(val, &end, 10);
        if (errno != 0 || *end != '\0' || l < 1 || l > LOG_LIMIT_MAX) {
            error_reply(c, 400, "vendor-specific", "invalid-parameter",
                        "limit must be 1..200");
            return -1;
        }
        *limit = (int)l;
    }
    if (http_query_param(c->req->query, "severity", val, sizeof(val)) == 0) {
        *min_sev = -1;
        for (int i = 0; i < 5; i++) {
            if (strcmp(val, severity_names[i]) == 0) {
                *min_sev = i;
            }
        }
        if (*min_sev < 0) {
            error_reply(c, 400, "vendor-specific", "invalid-parameter",
                        "severity must be fatal|error|warn|info|debug");
            return -1;
        }
    }
    return 0;
}

/* Copies the last lc->limit collected entries, oldest first, to out; returns
 * the count. */
static int log_drain(const log_collect_t *lc, sovd_log_entry_t *out) {
    int n = lc->count < lc->limit ? lc->count : lc->limit;
    int start = lc->count < lc->limit ? 0 : lc->count % lc->limit;

    for (int i = 0; i < n; i++) {
        out[i] = lc->ring[(start + i) % lc->limit];
    }
    return n;
}

static void log_items_json(sbuf_t *b, const sovd_log_entry_t *items, int n) {
    sb_puts(b, "{\"items\":[");
    for (int i = 0; i < n; i++) {
        const sovd_log_entry_t *e = &items[i];
        int sev = (e->severity >= 0 && e->severity <= (int)SOVD_LOG_DEBUG)
                      ? e->severity
                      : (int)SOVD_LOG_INFO;
        int first = 1;

        if (i != 0) {
            sb_puts(b, ",");
        }
        sb_puts(b, "{");
        sb_json_key(b, &first, "timestamp");
        sb_iso8601(b, e->realtime_ns);
        sb_json_key(b, &first, "context");
        sb_puts(b, "{\"type\":\"slog2\",\"attributes\":{\"buffer_set\":");
        sb_json_str(b, e->context, sizeof(e->context));
        sb_puts(b, "}}");
        sb_json_key(b, &first, "severity");
        sb_json_str(b, severity_names[sev], (size_t)-1);
        sb_json_key(b, &first, "msg");
        sb_json_str(b, e->msg, sizeof(e->msg));
        sb_puts(b, "}");
    }
    sb_puts(b, "]}");
}

static void get_log_entries(ctx_t *c, const char *app) {
    log_collect_t lc;
    sovd_log_entry_t *items;
    int rc, n;

    (void)memset(&lc, 0, sizeof(lc));
    if (parse_log_query(c, &lc.limit, &lc.min_sev) != 0) {
        return;
    }
    lc.ring = calloc((size_t)lc.limit, sizeof(sovd_log_entry_t));
    items = calloc((size_t)lc.limit, sizeof(sovd_log_entry_t));
    if (lc.ring == NULL || items == NULL) {
        free(lc.ring);
        free(items);
        backend_error(c, -ENOMEM);
        return;
    }
    rc =
        c->api->backend->read_logs(c->api->backend->ctx, app, log_collect, &lc);
    if (rc != 0) {
        free(lc.ring);
        free(items);
        backend_error(c, rc);
        return;
    }
    n = log_drain(&lc, items);
    json_begin(c, 200);
    log_items_json(&c->resp->body, items, n);
    free(lc.ring);
    free(items);
}

static int log_newest_first(const void *a, const void *b) {
    uint64_t ta = ((const sovd_log_entry_t *)a)->realtime_ns;
    uint64_t tb = ((const sovd_log_entry_t *)b)->realtime_ns;

    return ta < tb ? 1 : ta > tb ? -1 : 0;
}

/*
 * GET /x-qnx-logs (vendor extension): ota-core log merged with the logs of
 * every app, newest first, like /x-qnx-audit.
 */
static void get_all_logs(ctx_t *c) {
    const sovd_backend_t *be = c->api->backend;
    char ids[SOVD_MAX_APPS][ECU_APP_ID_MAX];
    log_collect_t lc;
    sovd_log_entry_t *items;
    int napps, n = 0;

    if (!is_method(c, "GET")) {
        method_not_allowed(c, "GET");
        return;
    }
    (void)memset(&lc, 0, sizeof(lc));
    if (parse_log_query(c, &lc.limit, &lc.min_sev) != 0) {
        return;
    }
    napps = be->list_apps(be->ctx, ids, SOVD_MAX_APPS);
    if (napps < 0) {
        napps = 0;
    }
    lc.ring = calloc((size_t)lc.limit, sizeof(sovd_log_entry_t));
    items = calloc((size_t)lc.limit * ((size_t)napps + 1u),
                   sizeof(sovd_log_entry_t));
    if (lc.ring == NULL || items == NULL) {
        free(lc.ring);
        free(items);
        backend_error(c, -ENOMEM);
        return;
    }
    if (be->read_system_logs != NULL) {
        if (be->read_system_logs(be->ctx, log_collect, &lc) == 0) {
            n += log_drain(&lc, items + n);
        }
    }
    for (int i = 0; i < napps; i++) {
        lc.count = 0;
        if (be->read_logs(be->ctx, ids[i], log_collect, &lc) == 0) {
            n += log_drain(&lc, items + n);
        }
    }
    ecu_sort(items, (size_t)n, sizeof(*items), log_newest_first);
    json_begin(c, 200);
    log_items_json(&c->resp->body, items, n < lc.limit ? n : lc.limit);
    free(lc.ring);
    free(items);
}

static const char *const ota_state_names[] = {"idle", "prepared", "trial",
                                              "rolled_back"};

static void ota_status_json(sbuf_t *b, const ota_app_status_t *os) {
    int first = 1;
    char slot[2] = {ecu_slot_char(os->active_slot), '\0'};

    sb_puts(b, "{");
    sb_json_key(b, &first, "state");
    sb_json_str(b, (os->state < 4u) ? ota_state_names[os->state] : "unknown",
                (size_t)-1);
    sb_json_key(b, &first, "active_slot");
    sb_json_str(b, slot, 2);
    sb_json_key(b, &first, "active_version");
    sb_json_str(b, os->active_version, sizeof(os->active_version));
    sb_json_key(b, &first, "security_version");
    sb_json_num(b, os->security_version);
    sb_json_key(b, &first, "package_id");
    sb_json_str(b, os->package_id, sizeof(os->package_id));
    sb_json_key(b, &first, "commits");
    sb_json_num(b, os->commits);
    sb_json_key(b, &first, "rollbacks");
    sb_json_num(b, os->rollbacks);
    sb_json_key(b, &first, "last_rollback_us");
    sb_json_num(b, (double)os->last_rollback_us);
    sb_json_key(b, &first, "restarts");
    sb_json_num(b, os->restarts);
    sb_json_key(b, &first, "last_restart_us");
    sb_json_num(b, (double)os->last_restart_us);
    sb_json_key(b, &first, "last_event");
    if (os->event_seq == 0u) {
        sb_puts(b, "null");
    } else {
        int f2 = 1;
        sb_puts(b, "{");
        sb_json_key(b, &f2, "code");
        sb_json_str(b, os->event_code, sizeof(os->event_code));
        sb_json_key(b, &f2, "name");
        sb_json_str(b, os->event_name, sizeof(os->event_name));
        sb_json_key(b, &f2, "detail");
        sb_json_str(b, os->event_detail, sizeof(os->event_detail));
        sb_puts(b, "}");
    }
    sb_puts(b, "}");
}

static void get_snapshot(ctx_t *c, const char *app) {
    const sovd_backend_t *be = c->api->backend;
    sbuf_t *b = &c->resp->body;
    ecu_meta_t m;
    ecu_data_t d;
    ecu_proxy_status_t ps;
    uint64_t uptime_ms;
    int rc, first = 1;
    char slot[2];

    rc = be->get_meta(be->ctx, app, &m);
    if (rc == 0) {
        rc = be->get_data(be->ctx, app, &d);
    }
    if (rc != 0) {
        backend_error(c, rc);
        return;
    }
    json_begin(c, 200);
    sb_puts(b, "{");
    sb_json_key(b, &first, "id");
    sb_json_str(b, app, (size_t)-1);
    sb_json_key(b, &first, "version");
    sb_json_str(b, m.version, sizeof(m.version));
    slot[0] = ecu_slot_char(m.slot);
    slot[1] = '\0';
    sb_json_key(b, &first, "slot");
    sb_json_str(b, slot, 2);
    sb_json_key(b, &first, "role");
    sb_json_str(b, (m.role == (uint8_t)ECU_ROLE_TRIAL) ? "trial" : "active",
                (size_t)-1);
    sb_json_key(b, &first, "criticality");
    sb_json_str(
        b, (m.criticality == (uint8_t)ECU_CRIT_SAFETY) ? "safety" : "comfort",
        (size_t)-1);
    sb_json_key(b, &first, "frozen");
    sb_json_bool(b, m.frozen);
    sb_json_key(b, &first, "pid");
    sb_json_num(b, m.pid);
    sb_json_key(b, &first, "uptime_ms");
    uptime_ms = m.uptime_ns / 1000000u;
    sb_json_num(b, (double)uptime_ms);
    sb_json_key(b, &first, "period_us");
    sb_json_num(b, m.period_us);
    sb_json_key(b, &first, "seq");
    sb_json_num(b, (double)d.seq);
    sb_json_key(b, &first, "signals");
    sb_puts(b, "{");
    for (uint32_t i = 0; i < d.count && i < (uint32_t)ECU_SIGNALS_MAX; i++) {
        int f2 = 1;
        if (i != 0u) {
            sb_puts(b, ",");
        }
        sb_json_str(b, d.sig[i].id, ECU_SIGNAL_ID_MAX);
        sb_puts(b, ":{");
        sb_json_key(b, &f2, "value");
        sb_json_num(b, d.sig[i].value);
        sb_json_key(b, &f2, "unit");
        sb_json_str(b, d.sig[i].unit, ECU_UNIT_MAX);
        sb_json_key(b, &f2, "writable");
        sb_json_bool(b, d.sig[i].writable);
        sb_puts(b, "}");
    }
    sb_puts(b, "}");
    if (be->proxy_status(be->ctx, app, &ps) == 0) {
        slot[0] = ecu_slot_char(ps.active_slot);
        sb_json_key(b, &first, "proxy");
        sb_printf(
            b,
            "{\"active_slot\":\"%s\",\"connected\":%s,\"switch_count\":%u,"
            "\"forwards\":%llu,\"forward_errors\":%llu,\"last_switch_us\":",
            slot, (ps.connected != 0u) ? "true" : "false", ps.switch_count,
            (unsigned long long)ps.forwards,
            (unsigned long long)ps.forward_errors);
        sb_json_num(b, (double)ps.last_switch_ns / 1000.0);
        sb_puts(b, "}");
    }
    sb_json_key(b, &first, "faults");
    sb_printf(b, "{\"active\":%d,\"stored\":%d}",
              fs_active_count(c->api->faults, app),
              fs_count(c->api->faults, app));
    if (be->ota_app_status != NULL) {
        ota_app_status_t os;
        if (be->ota_app_status(be->ctx, app, &os) == 0) {
            sb_json_key(b, &first, "ota");
            ota_status_json(b, &os);
        }
    }
    sb_puts(b, "}");
}

static void handle_app(ctx_t *c) {
    const char *app, *res;

    if (c->nseg == 1) {
        if (!is_method(c, "GET")) {
            method_not_allowed(c, "GET");
            return;
        }
        app_list(c);
        return;
    }
    app = c->seg[1];
    if (!app_exists(c, app)) {
        error_reply(c, 404, "vendor-specific", "entity-not-found",
                    "Entity not found");
        return;
    }
    if (c->nseg == 2) {
        if (!is_method(c, "GET")) {
            method_not_allowed(c, "GET");
            return;
        }
        get_app(c, app);
        return;
    }
    res = c->seg[2];
    if (strcmp(res, "faults") == 0) {
        handle_faults(c, app);
        return;
    }
    if (strcmp(res, "data") == 0) {
        if (c->nseg == 3) {
            if (!is_method(c, "GET")) {
                method_not_allowed(c, "GET");
                return;
            }
            list_data(c, app);
        } else if (c->nseg == 4) {
            if (is_method(c, "GET")) {
                read_data(c, app, c->seg[3]);
            } else if (is_method(c, "PUT")) {
                write_data(c, app, c->seg[3]);
            } else {
                method_not_allowed(c, "GET, PUT");
            }
        } else {
            not_found(c);
        }
        return;
    }
    if (c->nseg == 3 && strcmp(res, "logs") == 0) {
        if (!is_method(c, "GET")) {
            method_not_allowed(c, "GET");
            return;
        }
        json_begin(c, 200);
        sb_printf(&c->resp->body,
                  "{\"entries\":\"" SOVD_BASE "/apps/%s/logs/entries\"}", app);
        return;
    }
    if (c->nseg == 4 && strcmp(res, "logs") == 0 &&
        strcmp(c->seg[3], "entries") == 0) {
        if (!is_method(c, "GET")) {
            method_not_allowed(c, "GET");
            return;
        }
        get_log_entries(c, app);
        return;
    }
    if (c->nseg == 3 && strcmp(res, "is-located-on") == 0) {
        if (!is_method(c, "GET")) {
            method_not_allowed(c, "GET");
            return;
        }
        json_begin(c, 200);
        sb_puts(&c->resp->body, "{\"items\":[");
        entity_ref(&c->resp->body, SOVD_COMPONENT_ID,
                   "Vehicle HPC (QNX OS 8.0)", "components");
        sb_puts(&c->resp->body, "]}");
        return;
    }
    if (c->nseg == 3 && strcmp(res, "depends-on") == 0) {
        if (!is_method(c, "GET")) {
            method_not_allowed(c, "GET");
            return;
        }
        get_depends_on(c, app);
        return;
    }
    if (c->nseg == 3 && strcmp(res, "x-qnx-snapshot") == 0) {
        if (!is_method(c, "GET")) {
            method_not_allowed(c, "GET");
            return;
        }
        get_snapshot(c, app);
        return;
    }
    not_found(c);
}

/* ------------------------------------------------------------------------ */
/* Software updates                                                          */
/* ------------------------------------------------------------------------ */

static const char *const phase_names[] = {"prepare", "prepare", "execute"};
static const char *const status_names[] = {"pending", "inProgress", "failed",
                                           "completed"};

static void update_detail(ctx_t *c, const ota_pkg_info_t *p) {
    sbuf_t *b = &c->resp->body;
    char name[128];
    int first = 1;

    json_begin(c, 200);
    sb_puts(b, "{");
    sb_json_key(b, &first, "id");
    sb_json_str(b, p->id, sizeof(p->id));
    (void)snprintf(name, sizeof(name), "%s %s",
                   (p->app[0] != '\0') ? p->app : "unknown",
                   (p->version[0] != '\0') ? p->version : "?");
    sb_json_key(b, &first, "update_name");
    sb_json_str(b, name, (size_t)-1);
    sb_json_key(b, &first, "automated");
    sb_json_bool(b, 1);
    sb_json_key(b, &first, "origin");
    sb_puts(b, "[\"remote\"]");
    sb_json_key(b, &first, "size");
    sb_json_num(b, (double)p->size);
    sb_json_key(b, &first, "duration");
    sb_json_num(b, p->health_window_s);
    sb_json_key(b, &first, "updated_components");
    sb_puts(b, "[");
    if (p->app[0] != '\0') {
        sb_json_str(b, p->app, sizeof(p->app));
    }
    sb_puts(b, "]");
    sb_json_key(b, &first, "affected_components");
    sb_puts(b, "[\"" SOVD_COMPONENT_ID "\"]");
    sb_json_key(b, &first, "preconditions");
    sb_json_str(
        b,
        "Valid Ed25519 signature, security version not lower than installed; "
        "safety functions: vehicle parked; bms: state of charge above "
        "threshold",
        (size_t)-1);
    sb_json_key(b, &first, "notes");
    sb_json_str(b,
                "Installed into the inactive A/B slot, supervised trial, "
                "automatic rollback",
                (size_t)-1);
    sb_json_key(b, &first, "x-qnx-version");
    sb_json_str(b, p->version, sizeof(p->version));
    sb_json_key(b, &first, "x-qnx-security-version");
    sb_json_num(b, p->security_version);
    sb_puts(b, "}");
}

static void update_status(ctx_t *c, const ota_pkg_info_t *p) {
    sbuf_t *b = &c->resp->body;
    int first = 1;

    json_begin(c, 200);
    sb_puts(b, "{");
    sb_json_key(b, &first, "phase");
    sb_json_str(
        b,
        phase_names[(p->phase <= (uint8_t)OTA_PHASE_EXECUTE) ? p->phase : 0u],
        (size_t)-1);
    sb_json_key(b, &first, "status");
    sb_json_str(
        b,
        status_names[(p->status <= (uint8_t)OTA_ST_COMPLETED) ? p->status : 0u],
        (size_t)-1);
    sb_json_key(b, &first, "progress");
    sb_json_num(b, p->progress);
    sb_json_key(b, &first, "step");
    sb_json_str(b, p->step, sizeof(p->step));
    if (p->status == (uint8_t)OTA_ST_FAILED) {
        int f2 = 1;
        sb_json_key(b, &first, "error");
        sb_puts(b, "{");
        sb_json_key(b, &f2, "error_code");
        sb_json_str(
            b, (p->error_code[0] != '\0') ? p->error_code : "vendor-specific",
            sizeof(p->error_code));
        if (p->vendor_code[0] != '\0') {
            sb_json_key(b, &f2, "vendor_code");
            sb_json_str(b, p->vendor_code, sizeof(p->vendor_code));
        }
        sb_json_key(b, &f2, "message");
        sb_json_str(b, p->message, sizeof(p->message));
        sb_puts(b, "}");
    }
    sb_puts(b, "}");
}

/* Audit identity of the caller, e.g. "peer=10.0.2.2 auth=token". */
static const char *client_identity(const ctx_t *c, char *buf, size_t max) {
    (void)snprintf(buf, max, "peer=%.40s auth=%s",
                   (c->req->peer[0] != '\0') ? c->req->peer : "local",
                   c->api->token != NULL ? "token" : "none");
    return buf;
}

/* GET /x-qnx-audit (vendor extension): ota-core audit trail, newest first. */
static void get_audit(ctx_t *c) {
    const sovd_backend_t *be = c->api->backend;
    static ota_audit_rec_t recs[OTA_AUDIT_MAX];
    sbuf_t *b = &c->resp->body;
    int n;

    if (be->ota_audit == NULL) {
        not_found(c);
        return;
    }
    if (!is_method(c, "GET")) {
        method_not_allowed(c, "GET");
        return;
    }
    n = be->ota_audit(be->ctx, recs, OTA_AUDIT_MAX);
    if (n < 0) {
        backend_error(c, n);
        return;
    }
    json_begin(c, 200);
    sb_puts(b, "{\"items\":[");
    for (int i = 0; i < n; i++) {
        const ota_audit_rec_t *r = &recs[i];
        int first = 1;

        sb_puts(b, (i != 0) ? ",{" : "{");
        sb_json_key(b, &first, "time");
        sb_iso8601(b, r->time_s * 1000000000ULL);
        sb_json_key(b, &first, "event");
        sb_json_str(b, r->event, sizeof(r->event));
        sb_json_key(b, &first, "update");
        sb_json_str(b, r->pkg, sizeof(r->pkg));
        sb_json_key(b, &first, "app");
        sb_json_str(b, r->app, sizeof(r->app));
        sb_json_key(b, &first, "result");
        sb_json_str(b, r->result, sizeof(r->result));
        sb_json_key(b, &first, "client");
        sb_json_str(b, r->client, sizeof(r->client));
        sb_json_key(b, &first, "detail");
        sb_json_str(b, r->detail, sizeof(r->detail));
        sb_puts(b, "}");
    }
    sb_puts(b, "]}");
}

static void handle_updates(ctx_t *c) {
    const sovd_backend_t *be = c->api->backend;
    sbuf_t *b = &c->resp->body;
    ota_pkg_info_t info;
    int rc;

    if (be->ota_list == NULL) {
        not_found(c);
        return;
    }
    if (c->nseg == 1) {
        char ids[OTA_MAX_PKGS][OTA_PKG_ID_MAX];
        int n;

        if (!is_method(c, "GET")) {
            method_not_allowed(c, "GET");
            return;
        }
        n = be->ota_list(be->ctx, ids, OTA_MAX_PKGS);
        if (n < 0) {
            backend_error(c, n);
            return;
        }
        json_begin(c, 200);
        sb_puts(b, "{\"items\":[");
        for (int i = 0; i < n; i++) {
            if (i != 0) {
                sb_puts(b, ",");
            }
            sb_json_str(b, ids[i], OTA_PKG_ID_MAX);
        }
        sb_puts(b, "]}");
        return;
    }
    if (c->nseg > 3 || strlen(c->seg[1]) >= (size_t)OTA_PKG_ID_MAX) {
        not_found(c);
        return;
    }
    rc = be->ota_get(be->ctx, c->seg[1], &info);
    if (rc == -ENOENT) {
        error_reply(c, 404, "vendor-specific", "update-not-found",
                    "Update package not found");
        return;
    }
    if (rc != 0) {
        backend_error(c, rc);
        return;
    }
    if (c->nseg == 2) {
        if (!is_method(c, "GET")) {
            method_not_allowed(c, "GET");
            return;
        }
        update_detail(c, &info);
        return;
    }
    if (strcmp(c->seg[2], "status") == 0) {
        if (!is_method(c, "GET")) {
            method_not_allowed(c, "GET");
            return;
        }
        update_status(c, &info);
        return;
    }
    {
        int op = 0;
        char location[HTTP_MAX_PATH + 64u];

        if (strcmp(c->seg[2], "prepare") == 0) {
            op = (int)OTA_OP_PREPARE;
        } else if (strcmp(c->seg[2], "execute") == 0) {
            op = (int)OTA_OP_EXECUTE;
        } else if (strcmp(c->seg[2], "automated") == 0) {
            op = (int)OTA_OP_AUTOMATED;
        } else {
            /* unknown operation: op stays 0 */
        }

        if (op == 0) {
            not_found(c);
            return;
        }
        if (!is_method(c, "PUT")) {
            method_not_allowed(c, "PUT");
            return;
        }
        rc = be->ota_action(be->ctx, c->seg[1], op,
                            client_identity(c, location, sizeof(location)));
        if (rc == -ETIMEDOUT) {
            error_reply(
                c, 504, "not-responding", NULL,
                "ota-core did not answer in time; check the update status");
            return;
        }
        if (rc == -EPERM) {
            error_reply(c, 403, "insufficient-access-rights", NULL,
                        "Gateway is not allowed to trigger updates");
            return;
        }
        if (rc != 0) {
            backend_error(c, rc);
            return;
        }
        (void)snprintf(location, sizeof(location),
                       SOVD_BASE "/updates/%s/status", c->seg[1]);
        (void)http_add_header(c->resp, "Location", location);
        c->resp->status = 202;
    }
}

/* ------------------------------------------------------------------------ */
/* Static files for the dashboard                                            */
/* ------------------------------------------------------------------------ */

static const char *mime_type(const char *name) {
    const char *dot = strrchr(name, '.');

    if (dot == NULL) {
        return NULL;
    }
    if (strcmp(dot, ".html") == 0) {
        return "text/html; charset=utf-8";
    }
    if (strcmp(dot, ".js") == 0) {
        return "text/javascript; charset=utf-8";
    }
    if (strcmp(dot, ".css") == 0) {
        return "text/css; charset=utf-8";
    }
    if (strcmp(dot, ".svg") == 0) {
        return "image/svg+xml";
    }
    if (strcmp(dot, ".json") == 0) {
        return "application/json";
    }
    return NULL;
}

/* Only "/" or "/<name>.<ext>" with [A-Za-z0-9_-] names: no directories, no
 * traversal. */
static void serve_static(ctx_t *c) {
    const char *name =
        (c->req->path[1] != '\0') ? (c->req->path + 1) : "index.html";
    const char *type = mime_type(name);
    char path[1024], buf[4096];
    struct stat st;
    int fd;
    ssize_t n;

    if (c->api->www_dir == NULL || type == NULL) {
        not_found(c);
        return;
    }
    for (const char *p = name; *p != '\0'; p++) {
        if (!((isalnum((unsigned char)*p) != 0) || *p == '_' || *p == '-' ||
              *p == '.')) {
            not_found(c);
            return;
        }
    }
    if (name[0] == '.' || strstr(name, "..") != NULL) {
        not_found(c);
        return;
    }
    if (!is_method(c, "GET")) {
        method_not_allowed(c, "GET");
        return;
    }
    (void)snprintf(path, sizeof(path), "%s/%s", c->api->www_dir, name);
    fd = open(path, O_RDONLY);
    if (fd == -1) {
        not_found(c);
        return;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        (size_t)st.st_size > STATIC_MAX) {
        (void)close(fd);
        not_found(c);
        return;
    }
    sb_reset(&c->resp->body);
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        sb_append(&c->resp->body, buf, (size_t)n);
    }
    (void)close(fd);
    c->resp->status = 200;
    (void)snprintf(c->resp->content_type, sizeof(c->resp->content_type), "%s",
                   type);
    (void)http_add_header(c->resp, "Cache-Control", "no-cache");
}

/* ------------------------------------------------------------------------ */
/* Entry point                                                               */
/* ------------------------------------------------------------------------ */

void sovd_api_handle(void *user, const http_request_t *req,
                     http_response_t *resp) {
    const sovd_api_t *api = user;
    ctx_t c;
    size_t blen = strlen(SOVD_BASE);

    (void)memset(&c, 0, sizeof(c));
    c.api = api;
    c.req = req;
    c.resp = resp;

    if (api->cors_origin != NULL) {
        (void)http_add_header(resp, "Access-Control-Allow-Origin",
                              api->cors_origin);
        (void)http_add_header(resp, "Access-Control-Expose-Headers",
                              "Location");
        (void)http_add_header(resp, "Vary", "Origin");
    }
    if (is_method(&c, "OPTIONS")) {
        (void)http_add_header(resp, "Access-Control-Allow-Methods",
                              "GET, PUT, DELETE, OPTIONS");
        (void)http_add_header(resp, "Access-Control-Allow-Headers",
                              "Authorization, Content-Type");
        resp->status = 204;
        return;
    }
    /* Rate limit before authentication: also slows down token guessing. */
    if ((is_method(&c, "PUT") || is_method(&c, "DELETE") ||
         is_method(&c, "POST")) &&
        api->write_limit != NULL) {
        if (ratelimit_allow(api->write_limit, req->peer, mono_ms()) == 0) {
            error_reply(&c, 429, "vendor-specific", "too-many-requests",
                        "Too many state-changing requests");
            (void)http_add_header(resp, "Retry-After", "1");
            return;
        }
    }
    if ((is_method(&c, "PUT") || is_method(&c, "DELETE") ||
         is_method(&c, "POST")) &&
        !authorized(&c)) {
        error_reply(&c, 401, "insufficient-access-rights", NULL,
                    "Missing or invalid bearer token");
        (void)http_add_header(resp, "WWW-Authenticate", "Bearer");
        return;
    }
    if (strcmp(req->path, SOVD_VERSION_INFO) == 0) {
        if (!is_method(&c, "GET")) {
            method_not_allowed(&c, "GET");
            return;
        }
        get_version_info(&c);
        return;
    }
    if (strncmp(req->path, SOVD_BASE, blen) != 0 ||
        (req->path[blen] != '\0' && req->path[blen] != '/')) {
        serve_static(&c);
        return;
    }
    if (split_path(&c, req->path + blen) != 0) {
        not_found(&c);
        return;
    }
    if (c.nseg == 0) {
        if (!is_method(&c, "GET")) {
            method_not_allowed(&c, "GET");
            return;
        }
        get_server(&c);
    } else if (strcmp(c.seg[0], "components") == 0) {
        handle_component(&c);
    } else if (strcmp(c.seg[0], "apps") == 0) {
        handle_app(&c);
    } else if (strcmp(c.seg[0], "updates") == 0) {
        handle_updates(&c);
    } else if (strcmp(c.seg[0], "x-qnx-audit") == 0 && c.nseg == 1) {
        get_audit(&c);
    } else if (strcmp(c.seg[0], "x-qnx-logs") == 0 && c.nseg == 1) {
        get_all_logs(&c);
    } else {
        not_found(&c);
    }
}
