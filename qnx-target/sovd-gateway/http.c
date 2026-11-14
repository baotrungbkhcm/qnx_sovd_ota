#include "http.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------------ */
/* Parsing                                                                   */
/* ------------------------------------------------------------------------ */

static int hexval(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return (c - 'a') + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return (c - 'A') + 10;
    }
    return -1;
}

/* Number of bytes in [lo, hi), hi >= lo. */
static size_t ptr_span(const char *lo, const char *hi) {
    ptrdiff_t d = hi - lo;

    return (size_t)d;
}

/* Percent-decode src[0..len) into out. Rejects %00 and malformed escapes. */
static int pct_decode(const char *src, size_t len, char *out, size_t max,
                      int plus_is_space) {
    size_t n = 0;
    size_t i = 0;

    while (i < len) {
        char c = src[i];

        if (c == '%') {
            int h, l, v;
            if (i + 2u >= len) {
                return -1;
            }
            h = hexval(src[i + 1u]);
            l = hexval(src[i + 2u]);
            if (h < 0 || l < 0) {
                return -1;
            }
            v = (h * 16) + l;
            if (v == 0) {
                return -1;
            }
            c = (char)v;
            i += 2u;
        } else if (c == '+' && plus_is_space != 0) {
            c = ' ';
        } else {
            /* literal character */
        }
        if (n + 1u >= max) {
            return -1;
        }
        out[n++] = c;
        i++;
    }
    out[n] = '\0';
    return 0;
}

static const char *find_crlfcrlf(const char *buf, size_t len) {
    for (size_t i = 0; i + 3u < len; i++) {
        if (buf[i] == '\r' && buf[i + 1u] == '\n' && buf[i + 2u] == '\r' &&
            buf[i + 3u] == '\n') {
            return buf + i;
        }
    }
    return NULL;
}

static bool is_tchar(int c) {
    return (isalnum(c) != 0) || (strchr("!#$%&'*+-.^_`|~", c) != NULL);
}

static bool header_is(const char *p, size_t nlen, const char *name) {
    return nlen == strlen(name) && strncasecmp(p, name, nlen) == 0;
}

static void copy_value(char *dst, size_t max, const char *v, size_t vlen) {
    if (vlen >= max) {
        vlen = max - 1u;
    }
    (void)memcpy(dst, v, vlen);
    dst[vlen] = '\0';
}

int http_parse_request(const char *buf, size_t len, http_request_t *req,
                       size_t *consumed) {
    const char *end, *p, *line_end, *sp1, *sp2, *q;
    size_t head_len, content_length = 0;
    int have_cl = 0;

    end = find_crlfcrlf(buf, len);
    if (end == NULL) {
        return len >= HTTP_MAX_HEADER ? 431 : 1;
    }
    head_len = ptr_span(buf, end) + 4u;
    if (head_len > HTTP_MAX_HEADER) {
        return 431;
    }
    (void)memset(req, 0, sizeof(*req));

    /* Request line: METHOD SP target SP HTTP/1.x */
    line_end = memchr(buf, '\r', head_len);
    sp1 = memchr(buf, ' ', ptr_span(buf, line_end));
    if (sp1 == NULL || sp1 == buf ||
        ptr_span(buf, sp1) >= sizeof(req->method)) {
        return (sp1 != NULL && ptr_span(buf, sp1) >= sizeof(req->method)) ? 501
                                                                          : 400;
    }
    for (p = buf; p < sp1; p++) {
        if (isupper((unsigned char)*p) == 0) {
            return 400;
        }
    }
    (void)memcpy(req->method, buf, ptr_span(buf, sp1));
    sp2 = memchr(sp1 + 1, ' ', ptr_span(sp1 + 1, line_end));
    if (sp2 == NULL || sp2 == sp1 + 1 || sp1[1] != '/') {
        return 400;
    }
    if (ptr_span(sp2 + 1, line_end) != 8u ||
        strncmp(sp2 + 1, "HTTP/1.", 7u) != 0) {
        return 400;
    }
    if (sp2[8] != '0' && sp2[8] != '1') {
        return 505;
    }
    if (ptr_span(sp1 + 1, sp2) >= HTTP_MAX_PATH) {
        return 414;
    }
    for (p = sp1 + 1; p < sp2; p++) {
        if ((unsigned char)*p <= 0x20u || (unsigned char)*p >= 0x7fu ||
            *p == '#') {
            return 400;
        }
    }
    q = memchr(sp1 + 1, '?', ptr_span(sp1 + 1, sp2));
    if (pct_decode(sp1 + 1, ptr_span(sp1 + 1, (q != NULL) ? q : sp2), req->path,
                   sizeof(req->path), 0) != 0) {
        return 400;
    }
    if (q != NULL) {
        copy_value(req->query, sizeof(req->query), q + 1, ptr_span(q + 1, sp2));
    }

    /* Header fields */
    p = line_end + 2;
    while (p < end + 2) {
        const char *colon, *v, *ve;
        size_t nlen;

        line_end = memchr(p, '\r', ptr_span(p, end + 2));
        if (line_end == NULL || line_end[1] != '\n') {
            return 400;
        }
        if (line_end == p) {
            break;
        }
        if (*p == ' ' || *p == '\t') {
            return 400; /* obsolete line folding */
        }
        colon = memchr(p, ':', ptr_span(p, line_end));
        if (colon == NULL || colon == p) {
            return 400;
        }
        for (const char *k = p; k < colon; k++) {
            if (!is_tchar((unsigned char)*k)) {
                return 400;
            }
        }
        nlen = ptr_span(p, colon);
        v = colon + 1;
        ve = line_end;
        while (v < ve && (*v == ' ' || *v == '\t')) {
            v++;
        }
        while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) {
            ve--;
        }
        for (const char *k = v; k < ve; k++) {
            if ((unsigned char)*k < 0x20u && *k != '\t') {
                return 400;
            }
        }

        if (header_is(p, nlen, "Content-Length")) {
            size_t clen = 0;
            if (v == ve || have_cl != 0) {
                return 400;
            }
            for (const char *k = v; k < ve; k++) {
                int d;
                if (isdigit((unsigned char)*k) == 0) {
                    return 400;
                }
                d = *k - '0';
                clen = (clen * 10u) + (size_t)d;
                if (clen > HTTP_MAX_BODY) {
                    return 413;
                }
            }
            content_length = clen;
            have_cl = 1;
        } else if (header_is(p, nlen, "Transfer-Encoding")) {
            return 501;
        } else if (header_is(p, nlen, "Authorization")) {
            if (ptr_span(v, ve) >= sizeof(req->authorization)) {
                return 431;
            }
            copy_value(req->authorization, sizeof(req->authorization), v,
                       ptr_span(v, ve));
        } else if (header_is(p, nlen, "Content-Type")) {
            copy_value(req->content_type, sizeof(req->content_type), v,
                       ptr_span(v, ve));
        } else if (header_is(p, nlen, "Origin")) {
            copy_value(req->origin, sizeof(req->origin), v, ptr_span(v, ve));
        } else {
            /* other headers are ignored */
        }
        p = line_end + 2;
    }

    if (len - head_len < content_length) {
        return 1;
    }
    req->body = buf + head_len;
    req->body_len = content_length;
    *consumed = head_len + content_length;
    return 0;
}

int http_query_param(const char *query, const char *name, char *out,
                     size_t max) {
    size_t nlen = strlen(name);
    const char *p = query;

    while (p != NULL && *p != '\0') {
        const char *amp = strchr(p, '&');
        const char *end = (amp != NULL) ? amp : (p + strlen(p));
        const char *eq = memchr(p, '=', ptr_span(p, end));

        if (eq != NULL && ptr_span(p, eq) == nlen &&
            strncmp(p, name, nlen) == 0) {
            return pct_decode(eq + 1, ptr_span(eq + 1, end), out, max, 1);
        }
        if (eq == NULL && ptr_span(p, end) == nlen &&
            strncmp(p, name, nlen) == 0) {
            if (max == 0u) {
                return -1;
            }
            out[0] = '\0';
            return 0;
        }
        p = (amp != NULL) ? (amp + 1) : NULL;
    }
    return -1;
}

/* ------------------------------------------------------------------------ */
/* Responses                                                                 */
/* ------------------------------------------------------------------------ */

const char *http_reason(int status) {
    static const struct {
        int code;
        const char *text;
    } reasons[] = {
        {200, "OK"},
        {201, "Created"},
        {202, "Accepted"},
        {204, "No Content"},
        {400, "Bad Request"},
        {401, "Unauthorized"},
        {403, "Forbidden"},
        {404, "Not Found"},
        {405, "Method Not Allowed"},
        {408, "Request Timeout"},
        {409, "Conflict"},
        {413, "Content Too Large"},
        {414, "URI Too Long"},
        {415, "Unsupported Media Type"},
        {429, "Too Many Requests"},
        {431, "Request Header Fields Too Large"},
        {500, "Internal Server Error"},
        {501, "Not Implemented"},
        {503, "Service Unavailable"},
        {504, "Gateway Timeout"},
        {505, "HTTP Version Not Supported"},
    };
    const char *reason = "Unknown";

    for (size_t i = 0; i < (sizeof(reasons) / sizeof(reasons[0])); i++) {
        if (reasons[i].code == status) {
            reason = reasons[i].text;
            break;
        }
    }
    return reason;
}

void http_response_init(http_response_t *r) {
    (void)memset(r, 0, sizeof(*r));
    r->status = 200;
    sb_init(&r->body, HTTP_MAX_RESPONSE);
}

void http_response_free(http_response_t *r) { sb_free(&r->body); }

void http_response_reset(http_response_t *r) {
    r->status = 200;
    r->content_type[0] = '\0';
    r->headers[0] = '\0';
    sb_reset(&r->body);
}

int http_add_header(http_response_t *r, const char *name, const char *value) {
    size_t used = strlen(r->headers);
    int n;

    if (strpbrk(name, "\r\n:") != NULL || strpbrk(value, "\r\n") != NULL) {
        return -1;
    }
    n = snprintf(r->headers + used, sizeof(r->headers) - used, "%s: %s\r\n",
                 name, value);
    if (n < 0 || (size_t)n >= sizeof(r->headers) - used) {
        r->headers[used] = '\0';
        return -1;
    }
    return 0;
}

int http_format_head(const http_response_t *r, char *out, size_t max) {
    int n;
    size_t body_len = (r->body.failed != 0) ? 0u : r->body.len;

    if (r->status == 204 || r->status == 304) {
        body_len = 0;
        n = snprintf(out, max, "HTTP/1.1 %d %s\r\n%sConnection: close\r\n\r\n",
                     r->status, http_reason(r->status), r->headers);
    } else {
        n = snprintf(out, max,
                     "HTTP/1.1 %d %s\r\n%s%s%s%sContent-Length: "
                     "%zu\r\nConnection: close\r\n\r\n",
                     r->status, http_reason(r->status),
                     (r->content_type[0] != '\0') ? "Content-Type: " : "",
                     r->content_type,
                     (r->content_type[0] != '\0') ? "\r\n" : "", r->headers,
                     body_len);
    }
    return (n < 0 || (size_t)n >= max) ? -1 : n;
}

/* ------------------------------------------------------------------------ */
/* Server                                                                    */
/* ------------------------------------------------------------------------ */

enum { C_FREE = 0, C_READ, C_WRITE };

typedef struct {
    int state;
    int fd;
    uint64_t deadline_ms;
    size_t in_len;
    char in[HTTP_MAX_HEADER + HTTP_MAX_BODY];
    char head[1024];
    size_t head_len;
    sbuf_t out;
    size_t out_pos; /* over head + body */
    char peer[48];
} client_t;

struct http_server {
    int lfd;
    int port;
    int max_clients;
    int timeout_ms;
    client_t *clients;
    struct pollfd *pfds;
    int *map; /* pfds index -> client index */
    http_response_t resp;
};

static uint64_t mono_ms(void) {
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL);

    return flags == -1 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

http_server_t *http_server_open(const char *bind_addr, int port,
                                int max_clients, int timeout_ms) {
    struct sockaddr_in sa;
    socklen_t slen = sizeof(sa);
    http_server_t *srv;
    int one = 1, err;

    if (max_clients <= 0 || port < 0 || port > 65535) {
        errno = EINVAL;
        return NULL;
    }
    srv = calloc(1, sizeof(*srv));
    if (srv == NULL) {
        return NULL;
    }
    srv->max_clients = max_clients;
    srv->timeout_ms = timeout_ms > 0 ? timeout_ms : 5000;
    srv->clients = calloc((size_t)max_clients, sizeof(client_t));
    srv->pfds = calloc((size_t)max_clients + 1u, sizeof(struct pollfd));
    srv->map = calloc((size_t)max_clients + 1u, sizeof(int));
    srv->lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (srv->clients == NULL || srv->pfds == NULL || srv->map == NULL ||
        srv->lfd == -1) {
        goto fail;
    }
    (void)setsockopt(srv->lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    (void)memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind_addr != NULL) {
        if (inet_pton(AF_INET, bind_addr, &sa.sin_addr) != 1) {
            errno = EINVAL;
            goto fail;
        }
    }
    if (bind(srv->lfd, (struct sockaddr *)&sa, sizeof(sa)) == -1) {
        goto fail;
    }
    if (listen(srv->lfd, 16) == -1) {
        goto fail;
    }
    if (set_nonblock(srv->lfd) == -1) {
        goto fail;
    }
    if (getsockname(srv->lfd, (struct sockaddr *)&sa, &slen) == -1) {
        goto fail;
    }
    srv->port = ntohs(sa.sin_port);
    http_response_init(&srv->resp);
    for (int i = 0; i < max_clients; i++) {
        sb_init(&srv->clients[i].out, HTTP_MAX_RESPONSE);
    }
    return srv;

fail:
    err = errno;
    if (srv->lfd != -1) {
        (void)close(srv->lfd);
    }
    free(srv->clients);
    free(srv->pfds);
    free(srv->map);
    free(srv);
    errno = err;
    return NULL;
}

int http_server_port(const http_server_t *srv) { return srv->port; }

static void client_close(client_t *c) {
    (void)close(c->fd);
    c->state = C_FREE;
    c->fd = -1;
    c->in_len = 0;
    c->head_len = 0;
    c->out_pos = 0;
    sb_reset(&c->out);
}

static void error_body(http_response_t *r, int status) {
    http_response_reset(r);
    r->status = status;
    (void)snprintf(r->content_type, sizeof(r->content_type),
                   "application/json");
    sb_printf(&r->body,
              "{\"error_code\":\"vendor-specific\",\"vendor_code\":\"http-%d\","
              "\"message\":\"%s\"}",
              status, http_reason(status));
}

static void client_respond(http_server_t *srv, client_t *c,
                           const http_response_t *r) {
    int n = http_format_head(r, c->head, sizeof(c->head));

    if (n < 0) {
        client_close(c);
        return;
    }
    c->head_len = (size_t)n;
    sb_reset(&c->out);
    if (r->body.failed == 0 && r->status != 204 && r->body.len != 0u) {
        sb_append(&c->out, r->body.data, r->body.len);
    }
    c->out_pos = 0;
    c->state = C_WRITE;
    (void)srv;
}

static void handle_read(http_server_t *srv, client_t *c, http_handler_t handler,
                        void *user) {
    http_request_t req;
    size_t consumed = 0;
    ssize_t n;
    int rc;

    n = recv(c->fd, c->in + c->in_len, sizeof(c->in) - c->in_len, 0);
    /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by recv()
     * on failure */
    if (n == 0 || (n == -1 && errno != EAGAIN && errno != EWOULDBLOCK &&
                   errno != EINTR)) {
        client_close(c);
        return;
    }
    if (n < 0) {
        return;
    }
    c->in_len += (size_t)n;
    rc = http_parse_request(c->in, c->in_len, &req, &consumed);
    if (rc == 1) {
        if (c->in_len == sizeof(c->in)) {
            error_body(&srv->resp, 413);
            client_respond(srv, c, &srv->resp);
        }
        return;
    }
    if (rc != 0) {
        error_body(&srv->resp, rc);
    } else {
        http_response_reset(&srv->resp);
        (void)snprintf(req.peer, sizeof(req.peer), "%s", c->peer);
        handler(user, &req, &srv->resp);
        if (srv->resp.body.failed != 0) {
            error_body(&srv->resp, 500);
        }
    }
    client_respond(srv, c, &srv->resp);
}

static void handle_write(client_t *c) {
    for (;;) {
        const char *p;
        size_t left;
        ssize_t n;

        if (c->out_pos < c->head_len) {
            p = c->head + c->out_pos;
            left = c->head_len - c->out_pos;
        } else if (c->out_pos - c->head_len < c->out.len) {
            p = c->out.data + (c->out_pos - c->head_len);
            left = c->out.len - (c->out_pos - c->head_len);
        } else {
            (void)shutdown(c->fd, SHUT_WR);
            client_close(c);
            return;
        }
        n = send(c->fd, p, left, 0);
        if (n == -1) {
            /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
             * send() on failure */
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                client_close(c);
            }
            return;
        }
        c->out_pos += (size_t)n;
    }
}

static client_t *free_slot(http_server_t *srv) {
    for (int i = 0; i < srv->max_clients; i++) {
        if (srv->clients[i].state == C_FREE) {
            return &srv->clients[i];
        }
    }
    return NULL;
}

/* Accepts only while a slot is free: further clients wait in the kernel
 * backlog. */
static void accept_clients(http_server_t *srv) {
    client_t *slot;

    while ((slot = free_slot(srv)) != NULL) {
        struct sockaddr_in sa;
        socklen_t slen = sizeof(sa);
        int fd = accept(srv->lfd, (struct sockaddr *)&sa, &slen), same = 0;
        const char *peer = NULL;

        if (fd == -1) {
            return;
        }
        if (sa.sin_family == AF_INET) {
            peer = inet_ntop(AF_INET, &sa.sin_addr, slot->peer,
                             sizeof(slot->peer));
        }
        if (peer == NULL) {
            (void)snprintf(slot->peer, sizeof(slot->peer), "unknown");
        }
        for (int i = 0; i < srv->max_clients; i++) {
            const client_t *o = &srv->clients[i];
            if (o != slot && o->state != C_FREE &&
                strcmp(o->peer, slot->peer) == 0) {
                same++;
            }
        }
        /* One peer cannot occupy every slot. */
        if (same >= HTTP_MAX_PER_PEER) {
            (void)close(fd);
            continue;
        }
        if (set_nonblock(fd) == -1) {
            (void)close(fd);
            continue;
        }
        slot->fd = fd;
        slot->state = C_READ;
        slot->in_len = 0;
        slot->deadline_ms = mono_ms() + (uint64_t)srv->timeout_ms;
    }
}

int http_server_poll(http_server_t *srv, int timeout_ms, http_handler_t handler,
                     void *user) {
    int *map = srv->map;
    int nfds = 0, rc;
    uint64_t now;

    srv->pfds[nfds].fd = srv->lfd;
    srv->pfds[nfds].events = free_slot(srv) != NULL ? POLLIN : 0;
    map[nfds++] = -1;
    for (int i = 0; i < srv->max_clients; i++) {
        client_t *c = &srv->clients[i];
        if (c->state == C_FREE) {
            continue;
        }
        srv->pfds[nfds].fd = c->fd;
        srv->pfds[nfds].events = c->state == C_READ ? POLLIN : POLLOUT;
        map[nfds++] = i;
    }
    rc = poll(srv->pfds, (nfds_t)nfds, timeout_ms);
    if (rc == -1) {
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * poll() on failure */
        return errno == EINTR ? 0 : -1;
    }
    for (int k = 1; k < nfds; k++) {
        client_t *c = &srv->clients[map[k]];
        short re = srv->pfds[k].revents;

        if ((re & (POLLERR | POLLNVAL)) != 0) {
            client_close(c);
        } else if (c->state == C_READ && (re & (POLLIN | POLLHUP)) != 0) {
            handle_read(srv, c, handler, user);
            if (c->state == C_WRITE) {
                handle_write(c);
            }
        } else if (c->state == C_WRITE && (re & (POLLOUT | POLLHUP)) != 0) {
            handle_write(c);
        } else {
            /* no event for this client */
        }
    }
    if ((srv->pfds[0].revents & POLLIN) != 0) {
        accept_clients(srv);
    }
    now = mono_ms();
    for (int i = 0; i < srv->max_clients; i++) {
        client_t *c = &srv->clients[i];
        if (c->state != C_FREE && now > c->deadline_ms) {
            client_close(c);
        }
    }
    return 0;
}

void http_server_close(http_server_t *srv) {
    if (srv == NULL) {
        return;
    }
    for (int i = 0; i < srv->max_clients; i++) {
        if (srv->clients[i].state != C_FREE) {
            client_close(&srv->clients[i]);
        }
        sb_free(&srv->clients[i].out);
    }
    http_response_free(&srv->resp);
    (void)close(srv->lfd);
    free(srv->clients);
    free(srv->pfds);
    free(srv->map);
    free(srv);
}
