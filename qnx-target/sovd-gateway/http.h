/*
 * Minimal HTTP/1.1 server for the SOVD gateway (portable POSIX).
 *
 * Single-threaded poll() loop, one request per connection ("Connection:
 * close"), bounded request size and per-connection deadline. Chunked request
 * bodies are not supported (501). TLS is terminated elsewhere (see DESIGN.md
 * S1).
 */
#ifndef HTTP_H
#define HTTP_H

#include <stddef.h>

#include "sbuf.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HTTP_MAX_HEADER 8192u
#define HTTP_MAX_BODY 16384u
#define HTTP_MAX_PATH 512u
#define HTTP_MAX_RESPONSE (1024u * 1024u)
#define HTTP_MAX_PER_PEER 16 /* concurrent connections per client address */

typedef struct {
    char method[8];
    char path[HTTP_MAX_PATH];  /* percent-decoded, without query */
    char query[HTTP_MAX_PATH]; /* raw query string, without '?'  */
    char authorization[256];
    char content_type[64];
    char origin[128];
    char peer[48];    /* client address, set by the server */
    const char *body; /* points into the receive buffer */
    size_t body_len;
} http_request_t;

typedef struct {
    int status;
    char content_type[48];
    char headers[512]; /* extra "Name: value\r\n" lines */
    sbuf_t body;
} http_response_t;

/*
 * Parse a request from buf[0..len).
 * Returns 0 when complete (*consumed = bytes used), 1 when more data is needed,
 * otherwise the HTTP status to answer with (400, 413, 414, 431, 501, 505).
 */
int http_parse_request(const char *buf, size_t len, http_request_t *req,
                       size_t *consumed);

/* Look up a query parameter (percent-decoded). Returns 0 if found. */
int http_query_param(const char *query, const char *name, char *out,
                     size_t max);

const char *http_reason(int status);

void http_response_init(http_response_t *r);
void http_response_free(http_response_t *r);
void http_response_reset(http_response_t *r);
/* Returns 0 or -1 if the header does not fit or contains CR/LF. */
int http_add_header(http_response_t *r, const char *name, const char *value);

/* Status line + headers + blank line. Returns length or -1 if out is too small.
 */
int http_format_head(const http_response_t *r, char *out, size_t max);

typedef void (*http_handler_t)(void *user, const http_request_t *req,
                               http_response_t *resp);

typedef struct http_server http_server_t;

/* port 0 = ephemeral; bind_addr NULL = any. Returns NULL with errno set. */
http_server_t *http_server_open(const char *bind_addr, int port,
                                int max_clients, int timeout_ms);
int http_server_port(const http_server_t *srv);
/* Wait up to timeout_ms for activity and process it. Returns 0 or -1 (fatal).
 */
int http_server_poll(http_server_t *srv, int timeout_ms, http_handler_t handler,
                     void *user);
void http_server_close(http_server_t *srv);

#ifdef __cplusplus
}
#endif

#endif /* HTTP_H */
