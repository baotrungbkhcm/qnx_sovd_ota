#include "test.h"
#include "fault_store.h"
#include "jtok.h"
#include "sovd_api.h"
#include "sovd_monitor.h"

#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

/* ------------------------------------------------------------------------ */
/* Controllable mock backend                                                 */
/* ------------------------------------------------------------------------ */

typedef struct {
    int meta_rc; /* error returned by every call for app "bms" */
    int selftest_result;
    double misses;
    double cycles; /* > 0: data item "cycles" is reported too */
    int set_rc;
    ecu_signal_set_t last_set;
    int nlogs;
    ota_pkg_info_t pkg;
    ota_app_status_t app_status;
    int ota_rc;
    int last_op;
    char last_client[OTA_CLIENT_MAX];
    int naudit;
} mock_t;

static mock_t g_mock;

static int m_list(void *ctx, char (*ids)[ECU_APP_ID_MAX], int max) {
    (void)ctx;
    if (max < 2) return 0;
    strcpy(ids[0], "adas");
    strcpy(ids[1], "bms");
    return 2;
}

static int known(const char *app) {
    return !strcmp(app, "adas") || !strcmp(app, "bms");
}

static int m_meta(void *ctx, const char *app, ecu_meta_t *m) {
    (void)ctx;
    if (!known(app)) return -ENOENT;
    if (!strcmp(app, "bms") && g_mock.meta_rc) return g_mock.meta_rc;
    memset(m, 0, sizeof(*m));
    strcpy(m->app, app);
    strcpy(m->version, "1.2.3");
    m->slot = ECU_SLOT_B;
    m->pid = 77;
    if (!strcmp(app, "adas")) {
        strcpy(m->depends_on[0], "vcu");
        m->ndeps = 1;
    }
    return 0;
}

static int m_data(void *ctx, const char *app, ecu_data_t *d) {
    (void)ctx;
    if (!known(app)) return -ENOENT;
    if (!strcmp(app, "bms") && g_mock.meta_rc) return g_mock.meta_rc;
    memset(d, 0, sizeof(*d));
    d->count = 2;
    strcpy(d->sig[0].id, "deadline_misses");
    d->sig[0].value = g_mock.misses;
    strcpy(d->sig[1].id, "gear");
    d->sig[1].value = 3;
    d->sig[1].writable = 1;
    if (g_mock.cycles > 0) {
        d->count = 3;
        strcpy(d->sig[2].id, "cycles");
        d->sig[2].value = g_mock.cycles;
    }
    return 0;
}

static int m_set(void *ctx, const char *app, const ecu_signal_set_t *s) {
    (void)ctx;
    if (!known(app)) return -ENOENT;
    g_mock.last_set = *s;
    return g_mock.set_rc;
}

static int m_selftest(void *ctx, const char *app, ecu_selftest_t *st) {
    (void)ctx;
    if (!known(app)) return -ENOENT;
    memset(st, 0, sizeof(*st));
    st->result = g_mock.selftest_result;
    return 0;
}

static int m_proxy(void *ctx, const char *app, ecu_proxy_status_t *ps) {
    (void)ctx;
    if (!known(app)) return -ENOENT;
    memset(ps, 0, sizeof(*ps));
    ps->active_slot = ECU_SLOT_B;
    ps->connected = 1;
    ps->switch_count = 2;
    ps->last_switch_ns = 1500;
    return 0;
}

static int m_logs(void *ctx, const char *app, sovd_log_cb cb, void *user) {
    (void)ctx;
    if (!known(app)) return -ENOENT;
    for (int i = 0; i < g_mock.nlogs; i++) {
        sovd_log_entry_t e;
        memset(&e, 0, sizeof(e));
        e.realtime_ns = 1700000000000000000ull + (uint64_t)i * 1000000u;
        e.severity = i % 2 ? SOVD_LOG_WARN : SOVD_LOG_INFO;
        snprintf(e.context, sizeof(e.context), "ecu-%s-A", app);
        snprintf(e.msg, sizeof(e.msg), "msg %d \"q\"", i);
        if (cb(&e, user)) break;
    }
    return 0;
}

static int m_sys_logs(void *ctx, sovd_log_cb cb, void *user) {
    sovd_log_entry_t e;

    (void)ctx;
    memset(&e, 0, sizeof(e));
    e.realtime_ns = 1700000000000000000ull + 500000000u;
    e.severity = SOVD_LOG_ERROR;
    strcpy(e.context, "ota-core");
    strcpy(e.msg, "adas: rolled back");
    cb(&e, user);
    return 0;
}

static int m_host(void *ctx, sovd_host_info_t *h) {
    (void)ctx;
    memset(h, 0, sizeof(*h));
    strcpy(h->os_name, "QNX");
    h->num_cpus = 4;
    return 0;
}

/* OTA: one package "pkg1"; actions record the op and return g_mock.ota_rc. */
static int m_ota_list(void *ctx, char (*ids)[OTA_PKG_ID_MAX], int max) {
    (void)ctx;
    if (max < 1) return 0;
    strcpy(ids[0], "pkg1");
    return 1;
}

static int m_ota_get(void *ctx, const char *id, ota_pkg_info_t *p) {
    (void)ctx;
    if (strcmp(id, "pkg1") != 0) return -ENOENT;
    *p = g_mock.pkg;
    return 0;
}

static int m_ota_action(void *ctx, const char *id, int op, const char *client) {
    (void)ctx;
    if (strcmp(id, "pkg1") != 0) return -ENOENT;
    g_mock.last_op = op;
    snprintf(g_mock.last_client, sizeof(g_mock.last_client), "%s", client);
    return g_mock.ota_rc;
}

static int m_ota_app(void *ctx, const char *app, ota_app_status_t *st) {
    (void)ctx;
    if (!known(app)) return -ENOENT;
    *st = g_mock.app_status;
    snprintf(st->app, sizeof(st->app), "%s", app);
    return 0;
}

static int m_ota_audit(void *ctx, ota_audit_rec_t *out, int max) {
    (void)ctx;
    for (int i = 0; i < g_mock.naudit && i < max; i++) {
        memset(&out[i], 0, sizeof(out[i]));
        out[i].time_s = 1795000000u + (uint64_t)i;
        strcpy(out[i].event, i ? "request" : "committed");
        strcpy(out[i].pkg, "pkg1");
        strcpy(out[i].app, "bms");
        strcpy(out[i].result, i ? "automated" : "OK");
        strcpy(out[i].client, i ? "peer=10.0.0.9 auth=token uid=0" : "");
        strcpy(out[i].detail, "say \"hi\"");
    }
    return g_mock.naudit < max ? g_mock.naudit : max;
}

static sovd_backend_t mock_backend(void) {
    sovd_backend_t b = {
        .list_apps = m_list,
        .get_meta = m_meta,
        .get_data = m_data,
        .set_signal = m_set,
        .selftest = m_selftest,
        .proxy_status = m_proxy,
        .read_logs = m_logs,
        .host_info = m_host,
        .read_system_logs = m_sys_logs,
        .ota_list = m_ota_list,
        .ota_get = m_ota_get,
        .ota_action = m_ota_action,
        .ota_app_status = m_ota_app,
        .ota_audit = m_ota_audit,
        .name = "mock",
    };
    return b;
}

/* ------------------------------------------------------------------------ */
/* Fault store and monitor                                                   */
/* ------------------------------------------------------------------------ */

static void test_fault_store(void) {
    fault_store_t fs;
    const fs_fault_t *f;

    fs_init(&fs, 2);
    CHECK_EQ_INT(fs_report(&fs, "bms", "X-1", "n", 1, 0, 10),
                 0); /* absent: nothing stored */
    CHECK_EQ_INT(fs_count(&fs, "bms"), 0);

    fs_report(&fs, "bms", "X-1", "n", 1, 1, 100);
    f = fs_find(&fs, "bms", "X-1");
    CHECK(f != NULL && f->test_failed && !f->confirmed && f->occurrences == 1);
    fs_report(&fs, "bms", "X-1", "n", 1, 1, 200);
    CHECK(f->confirmed); /* 2 consecutive checks */
    fs_report(&fs, "bms", "X-1", "n", 1, 0, 300);
    CHECK(!f->test_failed && f->confirmed); /* stored after healing */
    CHECK_EQ_INT(fs_active_count(&fs, "bms"), 0);
    fs_report(&fs, "bms", "X-1", "n", 1, 1, 400);
    CHECK_EQ_INT(f->occurrences, 2);
    CHECK_EQ_INT(f->first_ns, 100);
    CHECK_EQ_INT(f->last_ns, 400);

    /* Not confirmed when the condition flickers. */
    fs_report(&fs, "bms", "X-2", "n", 2, 1, 1);
    fs_report(&fs, "bms", "X-2", "n", 2, 0, 2);
    fs_report(&fs, "bms", "X-2", "n", 2, 1, 3);
    CHECK(!fs_find(&fs, "bms", "X-2")->confirmed);

    CHECK_EQ_INT(fs_count(&fs, "bms"), 2);
    CHECK_EQ_INT(fs_clear(&fs, "bms", "X-1"), 0);
    CHECK_EQ_INT(fs_clear(&fs, "bms", "X-1"), -ENOENT);
    CHECK(strcmp(fs_at(&fs, "bms", 0)->code, "X-2") == 0);
    CHECK_EQ_INT(fs_clear_all(&fs, "bms"), 1);
    CHECK_EQ_INT(fs_clear_all(&fs, "nope"), 0);

    CHECK_EQ_INT(fs_report(&fs, "bms", "", "n", 1, 1, 0), -EINVAL);
    CHECK_EQ_INT(fs_report(&fs, "bms", "CODE-TOO-LONG-123", "n", 1, 1, 0),
                 -EINVAL);
    for (int i = 0; i < FS_MAX_FAULTS; i++) {
        char code[8];
        snprintf(code, sizeof(code), "C%d", i);
        CHECK_EQ_INT(fs_report(&fs, "adas", code, "n", 1, 1, 0), 0);
    }
    CHECK_EQ_INT(fs_report(&fs, "adas", "ONE-MORE", "n", 1, 1, 0), -ENOSPC);
}

static void test_monitor(void) {
    sovd_backend_t b = mock_backend();
    sovd_monitor_t m;
    fault_store_t fs;
    const fs_fault_t *f;

    memset(&g_mock, 0, sizeof(g_mock));
    sovd_monitor_init(&m);
    fs_init(&fs, 2);

    sovd_monitor_tick(&m, &b, &fs, 1);
    CHECK_EQ_INT(fs_count(&fs, "bms"), 0);
    CHECK_EQ_INT(fs_count(&fs, "adas"), 0);

    /* bms stops responding: pending, then confirmed. adas is unaffected
     * (isolation). */
    g_mock.meta_rc = -EAGAIN;
    sovd_monitor_tick(&m, &b, &fs, 2);
    f = fs_find(&fs, "bms", FAULT_NOT_RESPONDING);
    CHECK(f != NULL && f->test_failed && !f->confirmed);
    sovd_monitor_tick(&m, &b, &fs, 3);
    CHECK(f->confirmed);
    CHECK_EQ_INT(fs_count(&fs, "adas"), 0);
    g_mock.meta_rc = 0;
    sovd_monitor_tick(&m, &b, &fs, 4);
    CHECK(!f->test_failed && f->confirmed);

    /* Deadline misses (no cycle counter): only increases count, kept for the
     * window. */
    g_mock.misses = 5;
    sovd_monitor_tick(&m, &b, &fs, 5);
    CHECK(fs_find(&fs, "adas", FAULT_DEADLINE_MISSED) != NULL); /* 0 -> 5 */
    sovd_monitor_tick(&m, &b, &fs, 6);
    CHECK(fs_find(&fs, "adas", FAULT_DEADLINE_MISSED)->test_failed);
    g_mock.misses = 0; /* worker restarted */
    sovd_monitor_tick(&m, &b, &fs, 7);
    CHECK(!fs_find(&fs, "adas", FAULT_DEADLINE_MISSED)->test_failed);

    g_mock.selftest_result = ERANGE;
    sovd_monitor_tick(&m, &b, &fs, 8);
    CHECK(fs_find(&fs, "adas", FAULT_SELFTEST_FAILED)->test_failed);
    CHECK(fs_find(&fs, "bms", FAULT_SELFTEST_FAILED)->test_failed);
}

/* ECU-0003 is debounced: platform stalls (a few misses) are not a fault,
 * sustained misses are. */
static void test_monitor_deadline_debounce(void) {
    sovd_backend_t b = mock_backend();
    sovd_monitor_t m;
    fault_store_t fs;
    const fs_fault_t *f;
    uint64_t t = 1;

    memset(&g_mock, 0, sizeof(g_mock));
    sovd_monitor_init(&m);
    fs_init(&fs, 2);
    g_mock.cycles = 1000; /* adas: 5 ms period -> 100 cycles per 500 ms tick */
    sovd_monitor_tick(&m, &b, &fs, t++);

    /* VM stalls (as measured on the x86_64 VM target): 2, then 2 more misses
     * within 5 s. */
    g_mock.cycles += 100;
    g_mock.misses += 2;
    sovd_monitor_tick(&m, &b, &fs, t++);
    for (int i = 0; i < 4; i++) {
        g_mock.cycles += 100;
        sovd_monitor_tick(&m, &b, &fs, t++);
    }
    g_mock.cycles += 100;
    g_mock.misses += 2;
    sovd_monitor_tick(&m, &b, &fs, t++);
    CHECK(fs_find(&fs, "adas", FAULT_DEADLINE_MISSED) == NULL);

    /* Many cycles in the window: 6 misses in 1000 cycles stay below 1 %. */
    for (int i = 0; i < 10; i++) {
        g_mock.cycles += 100;
        sovd_monitor_tick(&m, &b, &fs, t++);
    }
    for (int i = 0; i < 6; i++) {
        g_mock.cycles += 100;
        g_mock.misses += 1;
        sovd_monitor_tick(&m, &b, &fs, t++);
    }
    CHECK(fs_find(&fs, "adas", FAULT_DEADLINE_MISSED) == NULL);

    /* A function that keeps missing (latency regression: ~10 % of its cycles).
     */
    for (int i = 0; i < 10; i++) {
        g_mock.cycles += 100;
        sovd_monitor_tick(&m, &b, &fs, t++);
    }
    for (int i = 0; i < 3; i++) {
        g_mock.cycles += 100;
        g_mock.misses += 10;
        sovd_monitor_tick(&m, &b, &fs, t++);
    }
    f = fs_find(&fs, "adas", FAULT_DEADLINE_MISSED);
    CHECK(f != NULL && f->test_failed && f->confirmed);
    CHECK_EQ_INT(f->occurrences, 1); /* one episode, not one per tick */

    /* Recovered: passive once the misses have left the window. */
    for (int i = 0; i < DEADLINE_WINDOW; i++) {
        g_mock.cycles += 100;
        sovd_monitor_tick(&m, &b, &fs, t++);
    }
    CHECK(!f->test_failed && f->confirmed);
    CHECK_EQ_INT(f->occurrences, 1);
}

/* ------------------------------------------------------------------------ */
/* SOVD API                                                                  */
/* ------------------------------------------------------------------------ */

static sovd_backend_t g_backend;
static fault_store_t g_faults;
static sovd_api_t g_api;
static http_response_t g_resp;
static jtok_t g_tok[512];
static int g_ntok;

static const char *g_peer = "10.1.2.3";

static int call(const char *method, const char *path, const char *body,
                const char *auth) {
    http_request_t req;
    const char *q = strchr(path, '?');

    memset(&req, 0, sizeof(req));
    snprintf(req.method, sizeof(req.method), "%s", method);
    snprintf(req.path, sizeof(req.path), "%.*s",
             q ? (int)(q - path) : (int)strlen(path), path);
    if (q) snprintf(req.query, sizeof(req.query), "%s", q + 1);
    if (body) {
        req.body = body;
        req.body_len = strlen(body);
        strcpy(req.content_type, "application/json");
    }
    if (auth)
        snprintf(req.authorization, sizeof(req.authorization), "%s", auth);
    snprintf(req.peer, sizeof(req.peer), "%s", g_peer);
    http_response_reset(&g_resp);
    sovd_api_handle(&g_api, &req, &g_resp);
    g_ntok = -1;
    if (g_resp.body.len &&
        strncmp(g_resp.content_type, "application/json", 16) == 0) {
        g_ntok = jt_parse(g_resp.body.data, g_resp.body.len, g_tok, 512);
        if (g_ntok < 0) {
            fprintf(stderr, "    invalid JSON from %s %s: %s\n", method, path,
                    g_resp.body.data);
        }
        CHECK(g_ntok > 0);
    }
    return g_resp.status;
}

static const char *J(void) { return g_resp.body.data; }

/* Value token of a member path like "a.b" (objects only). */
static int get(const char *dotted) {
    char buf[128], *save = NULL, *k;
    int t = 0;

    if (g_ntok <= 0) return -1;
    snprintf(buf, sizeof(buf), "%s", dotted);
    for (k = strtok_r(buf, ".", &save); k && t >= 0;
         k = strtok_r(NULL, ".", &save)) {
        t = jt_obj_get(J(), g_tok, t, k);
    }
    return t;
}

static int str_is(const char *dotted, const char *want) {
    return jt_streq(J(), g_tok, get(dotted), want);
}

static double num(const char *dotted) {
    double d = NAN;
    jt_number(J(), g_tok, get(dotted), &d);
    return d;
}

static void api_setup(void) {
    memset(&g_mock, 0, sizeof(g_mock));
    g_backend = mock_backend();
    fs_init(&g_faults, 1);
    memset(&g_api, 0, sizeof(g_api));
    g_api.backend = &g_backend;
    g_api.faults = &g_faults;
    g_api.version = "9.9";
}

static void test_api_discovery(void) {
    api_setup();
    CHECK_EQ_INT(call("GET", "/sovd/version-info", NULL, NULL), 200);
    CHECK(
        jt_streq(J(), g_tok,
                 jt_obj_get(J(), g_tok, jt_arr_get(g_tok, get("sovd_info"), 0),
                            "base_uri"),
                 "/sovd/v1"));

    CHECK_EQ_INT(call("GET", "/sovd/v1", NULL, NULL), 200);
    CHECK(str_is("apps", "/sovd/v1/apps"));

    CHECK_EQ_INT(call("GET", "/sovd/v1/apps", NULL, NULL), 200);
    CHECK_EQ_INT(g_tok[get("items")].size, 2);
    CHECK(jt_streq(
        J(), g_tok,
        jt_obj_get(J(), g_tok, jt_arr_get(g_tok, get("items"), 1), "href"),
        "/sovd/v1/apps/bms"));

    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/adas", NULL, NULL), 200);
    CHECK(str_is("is-located-on", "/sovd/v1/apps/adas/is-located-on"));
    CHECK(str_is("faults", "/sovd/v1/apps/adas/faults"));

    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/adas/depends-on", NULL, NULL), 200);
    CHECK(jt_streq(
        J(), g_tok,
        jt_obj_get(J(), g_tok, jt_arr_get(g_tok, get("items"), 0), "id"),
        "vcu"));

    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/adas/is-located-on", NULL, NULL),
                 200);
    CHECK(jt_streq(
        J(), g_tok,
        jt_obj_get(J(), g_tok, jt_arr_get(g_tok, get("items"), 0), "id"),
        "hpc"));

    CHECK_EQ_INT(call("GET", "/sovd/v1/components", NULL, NULL), 200);
    CHECK_EQ_INT(call("GET", "/sovd/v1/components/hpc", NULL, NULL), 200);
    CHECK(str_is("hosts", "/sovd/v1/components/hpc/hosts"));
    CHECK_EQ_INT(call("GET", "/sovd/v1/components/hpc/hosts", NULL, NULL), 200);
    CHECK_EQ_INT(g_tok[get("items")].size, 2);
    CHECK_EQ_INT(call("GET", "/sovd/v1/components/hpc/data", NULL, NULL), 200);
    CHECK_EQ_INT(
        call("GET", "/sovd/v1/components/hpc/data/num_cpus", NULL, NULL), 200);
    CHECK_NEAR(num("data"), 4, 0);
    CHECK_EQ_INT(call("GET", "/sovd/v1/components/hpc/data/nope", NULL, NULL),
                 404);
    CHECK_EQ_INT(call("GET", "/sovd/v1/components/ecu9", NULL, NULL), 404);
    CHECK(str_is("vendor_code", "entity-not-found"));
}

static void test_api_errors(void) {
    api_setup();
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/vcu", NULL, NULL),
                 404); /* not listed */
    CHECK(str_is("vendor_code", "entity-not-found"));
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/BMS", NULL, NULL), 404);
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/bms/unknown", NULL, NULL), 404);
    CHECK(str_is("vendor_code", "resource-not-found"));
    CHECK_EQ_INT(call("GET", "/sovd/v1/nothing", NULL, NULL), 404);
    CHECK_EQ_INT(call("GET", "/sovd/v1//apps", NULL, NULL), 404);
    CHECK_EQ_INT(call("GET", "/sovd/v1x", NULL, NULL), 404);
    CHECK_EQ_INT(call("POST", "/sovd/v1/apps", NULL, NULL), 405);
    CHECK(strstr(g_resp.headers, "Allow: GET\r\n") != NULL);
    CHECK_EQ_INT(call("DELETE", "/sovd/v1/apps/bms/data/gear", NULL, NULL),
                 405);

    g_mock.meta_rc = -EAGAIN;
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/bms/data/gear", NULL, NULL), 503);
    CHECK(str_is("error_code", "not-responding"));
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/bms/x-qnx-snapshot", NULL, NULL),
                 503);
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/adas/x-qnx-snapshot", NULL, NULL),
                 200); /* isolated */
}

static void test_api_data(void) {
    api_setup();
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/adas/data", NULL, NULL), 200);
    CHECK_EQ_INT(g_tok[get("items")].size, 2 + 6);
    CHECK(jt_streq(
        J(), g_tok,
        jt_obj_get(J(), g_tok, jt_arr_get(g_tok, get("items"), 0), "category"),
        "currentData"));
    CHECK(jt_streq(
        J(), g_tok,
        jt_obj_get(J(), g_tok, jt_arr_get(g_tok, get("items"), 2), "id"),
        "sw_version"));

    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/adas/data/gear", NULL, NULL), 200);
    CHECK(str_is("id", "gear"));
    CHECK_NEAR(num("data"), 3, 0);
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/adas/data/sw_version", NULL, NULL),
                 200);
    CHECK(str_is("data", "1.2.3"));
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/adas/data/active_slot", NULL, NULL),
                 200);
    CHECK(str_is("data", "B"));
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/adas/data/missing", NULL, NULL),
                 404);

    CHECK_EQ_INT(
        call("PUT", "/sovd/v1/apps/adas/data/gear", "{\"data\": 2}", NULL),
        204);
    CHECK(strcmp(g_mock.last_set.id, "gear") == 0);
    CHECK_NEAR(g_mock.last_set.value, 2, 0);
    CHECK_EQ_INT(
        call("PUT", "/sovd/v1/apps/adas/data/gear", "{\"data\":\"D\"}", NULL),
        204);
    CHECK_NEAR(g_mock.last_set.value, ECU_GEAR_D, 0);
    CHECK_EQ_INT(
        call("PUT", "/sovd/v1/apps/adas/data/speed", "{\"data\":\"D\"}", NULL),
        400);
    CHECK_EQ_INT(
        call("PUT", "/sovd/v1/apps/adas/data/gear", "{\"value\":1}", NULL),
        400);
    CHECK(str_is("error_code", "incomplete-request"));
    CHECK_EQ_INT(call("PUT", "/sovd/v1/apps/adas/data/gear", "not json", NULL),
                 400);
    CHECK_EQ_INT(call("PUT", "/sovd/v1/apps/adas/data/gear", NULL, NULL), 415);

    g_mock.set_rc = -EBUSY;
    CHECK_EQ_INT(
        call("PUT", "/sovd/v1/apps/adas/data/gear", "{\"data\":0}", NULL), 409);
    CHECK(str_is("error_code", "precondition-not-fulfilled"));
    g_mock.set_rc = -EACCES;
    CHECK_EQ_INT(
        call("PUT", "/sovd/v1/apps/adas/data/gear", "{\"data\":0}", NULL), 403);
    g_mock.set_rc = -ERANGE;
    CHECK_EQ_INT(
        call("PUT", "/sovd/v1/apps/adas/data/gear", "{\"data\":9}", NULL), 400);
}

static void test_api_faults(void) {
    api_setup();
    fs_report(&g_faults, "bms", FAULT_NOT_RESPONDING,
              "Application not responding", 1, 1, 1700000000000000000ull);
    fs_report(&g_faults, "bms", "ECU-0002", "Self test failed", 2, 1,
              1700000000000000000ull);
    fs_report(&g_faults, "bms", "ECU-0002", "Self test failed", 2, 0,
              1700000000000000000ull);

    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/bms/faults", NULL, NULL), 200);
    CHECK_EQ_INT(g_tok[get("items")].size, 2);
    {
        int f0 = jt_arr_get(g_tok, get("items"), 0);
        int st = jt_obj_get(J(), g_tok, f0, "status");
        CHECK(jt_streq(J(), g_tok, jt_obj_get(J(), g_tok, f0, "code"),
                       FAULT_NOT_RESPONDING));
        CHECK(jt_streq(J(), g_tok,
                       jt_obj_get(J(), g_tok, st, "aggregatedStatus"),
                       "active"));
        CHECK_EQ_INT(g_tok[jt_obj_get(J(), g_tok, st, "confirmedDTC")].type,
                     JT_TRUE);
    }
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/bms/faults/ECU-0002", NULL, NULL),
                 200);
    CHECK(str_is("item.status.aggregatedStatus", "passive"));
    CHECK(str_is("item.x-qnx-first-occurrence", "2023-11-14T22:13:20.000Z"));
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/bms/faults/ECU-9999", NULL, NULL),
                 404);

    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/bms/x-qnx-snapshot", NULL, NULL),
                 200);
    CHECK_NEAR(num("faults.active"), 1, 0);
    CHECK_NEAR(num("faults.stored"), 2, 0);
    CHECK(str_is("proxy.active_slot", "B"));
    CHECK_NEAR(num("proxy.last_switch_us"), 1.5, 1e-9);
    CHECK_EQ_INT(g_tok[get("signals.gear.writable")].type, JT_TRUE);

    CHECK_EQ_INT(
        call("DELETE", "/sovd/v1/apps/bms/faults/ECU-0002", NULL, NULL), 204);
    CHECK_EQ_INT(
        call("DELETE", "/sovd/v1/apps/bms/faults/ECU-0002", NULL, NULL), 404);
    CHECK_EQ_INT(call("DELETE", "/sovd/v1/apps/bms/faults", NULL, NULL), 204);
    CHECK_EQ_INT(fs_count(&g_faults, "bms"), 0);
    CHECK_EQ_INT(call("PUT", "/sovd/v1/apps/bms/faults", "{}", NULL), 405);
}

static void test_api_logs(void) {
    api_setup();
    g_mock.nlogs = 10;
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/adas/logs", NULL, NULL), 200);
    CHECK(str_is("entries", "/sovd/v1/apps/adas/logs/entries"));

    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/adas/logs/entries", NULL, NULL),
                 200);
    CHECK_EQ_INT(g_tok[get("items")].size, 10);

    /* Newest 3, oldest first. */
    CHECK_EQ_INT(
        call("GET", "/sovd/v1/apps/adas/logs/entries?limit=3", NULL, NULL),
        200);
    CHECK_EQ_INT(g_tok[get("items")].size, 3);
    CHECK(jt_streq(
        J(), g_tok,
        jt_obj_get(J(), g_tok, jt_arr_get(g_tok, get("items"), 0), "msg"),
        "msg 7 \"q\""));
    CHECK(jt_streq(
        J(), g_tok,
        jt_obj_get(J(), g_tok, jt_arr_get(g_tok, get("items"), 2), "msg"),
        "msg 9 \"q\""));

    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/adas/logs/entries?severity=warn",
                      NULL, NULL),
                 200);
    CHECK_EQ_INT(g_tok[get("items")].size, 5);
    CHECK(jt_streq(
        J(), g_tok,
        jt_obj_get(J(), g_tok, jt_arr_get(g_tok, get("items"), 0), "severity"),
        "warn"));

    CHECK_EQ_INT(
        call("GET", "/sovd/v1/apps/adas/logs/entries?limit=0", NULL, NULL),
        400);
    CHECK_EQ_INT(
        call("GET", "/sovd/v1/apps/adas/logs/entries?limit=201", NULL, NULL),
        400);
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/adas/logs/entries?severity=loud",
                      NULL, NULL),
                 400);

    /* ota-core log merged with every app's log, newest first. */
    CHECK_EQ_INT(call("GET", "/sovd/v1/x-qnx-logs?limit=3", NULL, NULL), 200);
    CHECK_EQ_INT(g_tok[get("items")].size, 3);
    CHECK(jt_streq(
        J(), g_tok,
        jt_obj_get(J(), g_tok, jt_arr_get(g_tok, get("items"), 0), "msg"),
        "adas: rolled back"));
    CHECK(jt_streq(
        J(), g_tok,
        jt_obj_get(J(), g_tok, jt_arr_get(g_tok, get("items"), 1), "msg"),
        "msg 9 \"q\""));
    CHECK(jt_streq(
        J(), g_tok,
        jt_obj_get(J(), g_tok, jt_arr_get(g_tok, get("items"), 2), "msg"),
        "msg 9 \"q\""));
    CHECK_EQ_INT(call("GET", "/sovd/v1/x-qnx-logs?severity=error", NULL, NULL),
                 200);
    CHECK_EQ_INT(g_tok[get("items")].size, 1);
    CHECK_EQ_INT(call("GET", "/sovd/v1/x-qnx-logs?limit=0", NULL, NULL), 400);
}

static void test_api_auth_cors(void) {
    api_setup();
    g_api.token = "0123456789abcdef";
    g_api.cors_origin = "*";
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps", NULL, NULL),
                 200); /* reads stay open */
    CHECK(strstr(g_resp.headers, "Access-Control-Allow-Origin: *\r\n") != NULL);
    CHECK_EQ_INT(
        call("PUT", "/sovd/v1/apps/adas/data/gear", "{\"data\":1}", NULL), 401);
    CHECK(strstr(g_resp.headers, "WWW-Authenticate: Bearer") != NULL);
    CHECK_EQ_INT(call("PUT", "/sovd/v1/apps/adas/data/gear", "{\"data\":1}",
                      "Bearer 0123456789abcdeX"),
                 401);
    CHECK_EQ_INT(call("PUT", "/sovd/v1/apps/adas/data/gear", "{\"data\":1}",
                      "Bearer 0123456789abcde"),
                 401);
    CHECK_EQ_INT(call("PUT", "/sovd/v1/apps/adas/data/gear", "{\"data\":1}",
                      "Bearer 0123456789abcdef0"),
                 401);
    CHECK_EQ_INT(call("PUT", "/sovd/v1/apps/adas/data/gear", "{\"data\":1}",
                      "Basic 0123456789abcdef"),
                 401);
    CHECK_EQ_INT(call("DELETE", "/sovd/v1/apps/bms/faults", NULL, NULL), 401);
    CHECK_EQ_INT(call("PUT", "/sovd/v1/apps/adas/data/gear", "{\"data\":1}",
                      "Bearer 0123456789abcdef"),
                 204);
    CHECK_EQ_INT(call("OPTIONS", "/sovd/v1/apps/adas/data/gear", NULL, NULL),
                 204);
    CHECK(strstr(g_resp.headers,
                 "Access-Control-Allow-Headers: Authorization, Content-Type") !=
          NULL);
}

static void test_api_updates(void) {
    api_setup();
    CHECK_EQ_INT(call("GET", "/sovd/v1", NULL, NULL), 200);
    CHECK(str_is("updates", "/sovd/v1/updates"));
    CHECK_EQ_INT(call("GET", "/sovd/v1/updates", NULL, NULL), 200);
    CHECK(jt_streq(J(), g_tok, jt_arr_get(g_tok, get("items"), 0), "pkg1"));

    strcpy(g_mock.pkg.id, "pkg1");
    strcpy(g_mock.pkg.app, "bms");
    strcpy(g_mock.pkg.version, "2.0");
    g_mock.pkg.size = 4096;
    g_mock.pkg.health_window_s = 10;
    CHECK_EQ_INT(call("GET", "/sovd/v1/updates/pkg1", NULL, NULL), 200);
    CHECK(str_is("update_name", "bms 2.0"));
    CHECK_NEAR(num("size"), 4096, 0);
    CHECK(jt_streq(J(), g_tok, jt_arr_get(g_tok, get("updated_components"), 0),
                   "bms"));
    CHECK_EQ_INT(call("GET", "/sovd/v1/updates/pkg2", NULL, NULL), 404);
    CHECK(str_is("vendor_code", "update-not-found"));

    g_mock.pkg.phase = OTA_PHASE_EXECUTE;
    g_mock.pkg.status = OTA_ST_IN_PROGRESS;
    g_mock.pkg.progress = 42;
    strcpy(g_mock.pkg.step, "trial");
    CHECK_EQ_INT(call("GET", "/sovd/v1/updates/pkg1/status", NULL, NULL), 200);
    CHECK(str_is("phase", "execute") && str_is("status", "inProgress"));
    CHECK_NEAR(num("progress"), 42, 0);
    CHECK_EQ_INT(get("error"), -1);
    g_mock.pkg.status = OTA_ST_FAILED;
    strcpy(g_mock.pkg.error_code, "vendor-specific");
    strcpy(g_mock.pkg.vendor_code, "OTA-0020");
    strcpy(g_mock.pkg.message, "crashed");
    CHECK_EQ_INT(call("GET", "/sovd/v1/updates/pkg1/status", NULL, NULL), 200);
    CHECK(str_is("status", "failed") &&
          str_is("error.vendor_code", "OTA-0020"));

    CHECK_EQ_INT(call("PUT", "/sovd/v1/updates/pkg1/prepare", NULL, NULL), 202);
    CHECK(strstr(g_resp.headers,
                 "Location: /sovd/v1/updates/pkg1/status\r\n") != NULL);
    CHECK_EQ_INT(g_mock.last_op, OTA_OP_PREPARE);
    CHECK(strcmp(g_mock.last_client, "peer=10.1.2.3 auth=none") == 0);
    CHECK_EQ_INT(call("PUT", "/sovd/v1/updates/pkg1/automated", NULL, NULL),
                 202);
    CHECK_EQ_INT(g_mock.last_op, OTA_OP_AUTOMATED);
    g_mock.ota_rc = -ENOEXEC;
    CHECK_EQ_INT(call("PUT", "/sovd/v1/updates/pkg1/execute", NULL, NULL), 409);
    CHECK(str_is("error_code", "precondition-not-fulfilled"));
    g_mock.ota_rc = -EINPROGRESS;
    CHECK_EQ_INT(call("PUT", "/sovd/v1/updates/pkg1/execute", NULL, NULL), 409);
    CHECK(str_is("error_code", "update-process-in-progress"));
    g_mock.ota_rc = -EAGAIN;
    CHECK_EQ_INT(call("PUT", "/sovd/v1/updates/pkg1/execute", NULL, NULL), 503);
    CHECK_EQ_INT(call("GET", "/sovd/v1/updates/pkg1/execute", NULL, NULL), 405);
    CHECK_EQ_INT(call("PUT", "/sovd/v1/updates/pkg1/install", NULL, NULL), 404);
    CHECK_EQ_INT(call("PUT", "/sovd/v1/updates/pkg1/status", NULL, NULL), 405);

    g_mock.app_status.state = OTA_APP_ROLLED_BACK;
    g_mock.app_status.event_seq = 1;
    strcpy(g_mock.app_status.event_code, "OTA-0020");
    g_mock.app_status.last_rollback_us = 1234;
    CHECK_EQ_INT(call("GET", "/sovd/v1/apps/adas/x-qnx-snapshot", NULL, NULL),
                 200);
    CHECK(str_is("ota.state", "rolled_back") &&
          str_is("ota.last_event.code", "OTA-0020"));
    CHECK_NEAR(num("ota.last_rollback_us"), 1234, 0);
}

static void test_monitor_ota_events(void) {
    sovd_backend_t b = mock_backend();
    sovd_monitor_t m;
    fault_store_t fs;
    const fs_fault_t *f;

    memset(&g_mock, 0, sizeof(g_mock));
    sovd_monitor_init(&m);
    fs_init(&fs, 2);
    sovd_monitor_tick(&m, &b, &fs, 1);
    CHECK(fs_find(&fs, "adas", "OTA-0020") == NULL);
    g_mock.app_status.event_seq = 1;
    strcpy(g_mock.app_status.event_code, "OTA-0020");
    strcpy(g_mock.app_status.event_name, "Trial version crashed");
    sovd_monitor_tick(&m, &b, &fs, 2);
    f = fs_find(&fs, "adas", "OTA-0020");
    CHECK(f != NULL && f->confirmed && !f->test_failed && f->occurrences == 1);
    sovd_monitor_tick(&m, &b, &fs, 3); /* same event: no new occurrence */
    CHECK_EQ_INT(f->occurrences, 1);
    g_mock.app_status.event_seq = 2;
    sovd_monitor_tick(&m, &b, &fs, 4);
    CHECK_EQ_INT(f->occurrences, 2);
}

static void test_api_static(void) {
    char dir[64], path[128];
    FILE *f;

    api_setup();
    CHECK_EQ_INT(call("GET", "/", NULL, NULL), 404); /* www disabled */

    snprintf(dir, sizeof(dir), "/tmp/sovd_www_%d", (int)getpid());
    mkdir(dir, 0700);
    snprintf(path, sizeof(path), "%s/index.html", dir);
    f = fopen(path, "w");
    fputs("<h1>hi</h1>", f);
    fclose(f);
    g_api.www_dir = dir;

    CHECK_EQ_INT(call("GET", "/", NULL, NULL), 200);
    CHECK(strcmp(g_resp.content_type, "text/html; charset=utf-8") == 0);
    CHECK(strcmp(J(), "<h1>hi</h1>") == 0);
    CHECK_EQ_INT(call("GET", "/index.html", NULL, NULL), 200);
    CHECK_EQ_INT(call("GET", "/missing.js", NULL, NULL), 404);
    CHECK_EQ_INT(call("GET", "/../etc/passwd", NULL, NULL), 404);
    CHECK_EQ_INT(call("GET", "/..html", NULL, NULL), 404);
    CHECK_EQ_INT(call("GET", "/sub/index.html", NULL, NULL), 404);
    CHECK_EQ_INT(call("GET", "/.hidden.html", NULL, NULL), 404);
    CHECK_EQ_INT(call("GET", "/index.exe", NULL, NULL), 404);
    CHECK_EQ_INT(call("PUT", "/index.html", "{}", NULL), 405);

    unlink(path);
    rmdir(dir);
}

static void test_ratelimit(void) {
    ratelimit_t rl;

    ratelimit_init(&rl, 2.0, 3.0); /* 2/s, burst 3 */
    for (int i = 0; i < 3; i++) CHECK(ratelimit_allow(&rl, "a", 1000));
    CHECK(!ratelimit_allow(&rl, "a", 1000));
    CHECK(ratelimit_allow(&rl, "b", 1000));  /* other client unaffected */
    CHECK(!ratelimit_allow(&rl, "a", 1400)); /* 0.8 token */
    CHECK(ratelimit_allow(&rl, "a", 1500));  /* 1 token after 500 ms */
    CHECK(!ratelimit_allow(&rl, "a", 1500));
    CHECK(ratelimit_allow(&rl, "a", 60000)); /* refill capped at burst */
    CHECK(ratelimit_allow(&rl, "a", 60000));
    CHECK(ratelimit_allow(&rl, "a", 60000));
    CHECK(!ratelimit_allow(&rl, "a", 60000));

    /* Table full: least recently used client is recycled, active one keeps its
     * state. */
    for (int i = 0; i < 3; i++) CHECK(ratelimit_allow(&rl, "a", 70000));
    for (int i = 0; i < RATELIMIT_CLIENTS + 4; i++) {
        char k[16];
        snprintf(k, sizeof(k), "c%d", i);
        CHECK(ratelimit_allow(&rl, k, 70001 + (uint64_t)i));
        CHECK(!ratelimit_allow(
            &rl, "a", 70001 + (uint64_t)i)); /* still drained, not recycled */
    }
    ratelimit_init(&rl, 0, 1); /* disabled */
    for (int i = 0; i < 100; i++) CHECK(ratelimit_allow(&rl, "a", 0));
}

static void test_api_ratelimit_audit(void) {
    ratelimit_t rl;

    api_setup();
    g_api.token = "0123456789abcdef";
    ratelimit_init(&rl, 0.001, 2.0);
    g_api.write_limit = &rl;
    /* Limited before authentication: guessing tokens is slowed down too. */
    CHECK_EQ_INT(
        call("PUT", "/sovd/v1/updates/pkg1/prepare", NULL, "Bearer wrong"),
        401);
    CHECK_EQ_INT(call("PUT", "/sovd/v1/updates/pkg1/prepare", NULL,
                      "Bearer 0123456789abcdef"),
                 202);
    CHECK(strcmp(g_mock.last_client, "peer=10.1.2.3 auth=token") == 0);
    CHECK_EQ_INT(call("PUT", "/sovd/v1/updates/pkg1/prepare", NULL,
                      "Bearer 0123456789abcdef"),
                 429);
    CHECK(str_is("vendor_code", "too-many-requests"));
    CHECK(strstr(g_resp.headers, "Retry-After: 1\r\n") != NULL);
    CHECK_EQ_INT(call("GET", "/sovd/v1/updates/pkg1/status", NULL, NULL),
                 200); /* reads not limited */
    g_peer = "10.9.9.9";
    CHECK_EQ_INT(call("PUT", "/sovd/v1/updates/pkg1/prepare", NULL,
                      "Bearer 0123456789abcdef"),
                 202);
    g_peer = "10.1.2.3";

    g_mock.naudit = 2;
    CHECK_EQ_INT(call("GET", "/sovd/v1/x-qnx-audit", NULL, NULL), 200);
    CHECK(jt_streq(
        J(), g_tok,
        jt_obj_get(J(), g_tok, jt_arr_get(g_tok, get("items"), 0), "event"),
        "committed"));
    CHECK(jt_streq(
        J(), g_tok,
        jt_obj_get(J(), g_tok, jt_arr_get(g_tok, get("items"), 1), "client"),
        "peer=10.0.0.9 auth=token uid=0"));
    CHECK(jt_streq(
        J(), g_tok,
        jt_obj_get(J(), g_tok, jt_arr_get(g_tok, get("items"), 1), "detail"),
        "say \"hi\""));
    CHECK(strstr(J(), "\"time\":\"2026-11-18T") != NULL);
    CHECK_EQ_INT(
        call("PUT", "/sovd/v1/x-qnx-audit", NULL, "Bearer 0123456789abcdef"),
        429);
    g_api.write_limit = NULL;
    CHECK_EQ_INT(
        call("PUT", "/sovd/v1/x-qnx-audit", NULL, "Bearer 0123456789abcdef"),
        405);
}

int main(void) {
    http_response_init(&g_resp);
    RUN(test_fault_store);
    RUN(test_monitor);
    RUN(test_monitor_deadline_debounce);
    RUN(test_api_discovery);
    RUN(test_api_errors);
    RUN(test_api_data);
    RUN(test_api_faults);
    RUN(test_api_logs);
    RUN(test_api_auth_cors);
    RUN(test_api_updates);
    RUN(test_ratelimit);
    RUN(test_api_ratelimit_audit);
    RUN(test_monitor_ota_events);
    RUN(test_api_static);
    http_response_free(&g_resp);
    return TEST_RESULT();
}
