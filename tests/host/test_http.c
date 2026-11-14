#include "test.h"
#include "http.h"

#include <errno.h>
#include <stdlib.h>

static int parse(const char *raw, http_request_t *req, size_t *consumed) {
    return http_parse_request(raw, strlen(raw), req, consumed);
}

static void test_request_ok(void) {
    const char *raw =
        "PUT /sovd/v1/apps/vcu/data/gear?limit=5&severity=warn HTTP/1.1\r\n"
        "Host: x\r\n"
        "content-type: application/json\r\n"
        "Authorization:   Bearer abc  \r\n"
        "Content-Length: 12\r\n"
        "\r\n"
        "{\"data\":\"D\"}EXTRA";
    http_request_t r;
    size_t used = 0;
    char v[16];

    CHECK_EQ_INT(parse(raw, &r, &used), 0);
    CHECK(strcmp(r.method, "PUT") == 0);
    CHECK(strcmp(r.path, "/sovd/v1/apps/vcu/data/gear") == 0);
    CHECK(strcmp(r.query, "limit=5&severity=warn") == 0);
    CHECK(strcmp(r.content_type, "application/json") == 0);
    CHECK(strcmp(r.authorization, "Bearer abc") == 0);
    CHECK_EQ_INT(r.body_len, 12);
    CHECK(memcmp(r.body, "{\"data\":\"D\"}", 12) == 0);
    CHECK_EQ_INT(used, strlen(raw) - 5);

    CHECK_EQ_INT(http_query_param(r.query, "severity", v, sizeof(v)), 0);
    CHECK(strcmp(v, "warn") == 0);
    CHECK_EQ_INT(http_query_param(r.query, "limit", v, sizeof(v)), 0);
    CHECK(strcmp(v, "5") == 0);
    CHECK_EQ_INT(http_query_param(r.query, "lim", v, sizeof(v)), -1);
    CHECK_EQ_INT(http_query_param("a=x%20y+z&flag", "a", v, sizeof(v)), 0);
    CHECK(strcmp(v, "x y z") == 0);
    CHECK_EQ_INT(http_query_param("a=x%20y+z&flag", "flag", v, sizeof(v)), 0);
    CHECK(strcmp(v, "") == 0);

    CHECK_EQ_INT(parse("GET /a%2Fb%20c HTTP/1.0\r\n\r\n", &r, &used), 0);
    CHECK(strcmp(r.path, "/a/b c") == 0);
    CHECK_EQ_INT(r.body_len, 0);
}

static void test_request_incomplete(void) {
    http_request_t r;
    size_t used;

    CHECK_EQ_INT(parse("", &r, &used), 1);
    CHECK_EQ_INT(parse("GET / HTTP/1.1\r\nHost: x\r\n", &r, &used), 1);
    CHECK_EQ_INT(
        parse("PUT / HTTP/1.1\r\nContent-Length: 5\r\n\r\nabc", &r, &used), 1);
}

static void test_request_errors(void) {
    static const struct {
        const char *raw;
        int status;
    } cases[] = {
        {"GET\r\n\r\n", 400},
        {"GET  / HTTP/1.1\r\n\r\n", 400},
        {"get / HTTP/1.1\r\n\r\n", 400},
        {"GET x HTTP/1.1\r\n\r\n", 400},
        {"GET / HTTP/2.0\r\n\r\n", 400},
        {"GET / HTTP/1.2\r\n\r\n", 505},
        {"GET / FTP/1.1\r\n\r\n", 400},
        {"GET /a%zz HTTP/1.1\r\n\r\n", 400},
        {"GET /a%00 HTTP/1.1\r\n\r\n", 400},
        {"GET /a%2 HTTP/1.1\r\n\r\n", 400},
        {"LONGMETHOD / HTTP/1.1\r\n\r\n", 501},
        {"GET / HTTP/1.1\r\nNoColon\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nBad Name: x\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nA: b\r\n folded\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nContent-Length: -1\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nx",
         400},
        {"GET / HTTP/1.1\r\nContent-Length: 99999999999999999999\r\n\r\n", 413},
        {"GET / HTTP/1.1\r\nContent-Length: 16385\r\n\r\n", 413},
        {"GET / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n", 501},
    };
    http_request_t r;
    size_t used;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int rc = parse(cases[i].raw, &r, &used);
        if (rc != cases[i].status) {
            fprintf(stderr, "    case %zu: got %d want %d\n", i, rc,
                    cases[i].status);
        }
        CHECK_EQ_INT(rc, cases[i].status);
    }

    {
        char big[HTTP_MAX_PATH + 32];
        memset(big, 'a', sizeof(big));
        memcpy(big, "GET /", 5);
        strcpy(big + HTTP_MAX_PATH + 5, " HTTP/1.1\r\n\r\n");
        CHECK_EQ_INT(parse(big, &r, &used), 414);
    }
    {
        char *hdr = malloc(HTTP_MAX_HEADER + 64);
        size_t n;
        strcpy(hdr, "GET / HTTP/1.1\r\nX: ");
        n = strlen(hdr);
        memset(hdr + n, 'x', HTTP_MAX_HEADER);
        hdr[n + HTTP_MAX_HEADER] = '\0';
        CHECK_EQ_INT(parse(hdr, &r, &used), 431); /* no end of headers yet */
        free(hdr);
    }
}

static void test_response(void) {
    http_response_t r;
    char head[512];
    int n;

    http_response_init(&r);
    strcpy(r.content_type, "application/json");
    sb_puts(&r.body, "{}");
    CHECK_EQ_INT(http_add_header(&r, "X-A", "1"), 0);
    CHECK_EQ_INT(http_add_header(&r, "X-Bad", "a\r\nInjected: 1"), -1);
    CHECK_EQ_INT(http_add_header(&r, "X:B", "1"), -1);
    n = http_format_head(&r, head, sizeof(head));
    CHECK(n > 0);
    CHECK(strncmp(head, "HTTP/1.1 200 OK\r\n", 17) == 0);
    CHECK(strstr(head, "Content-Type: application/json\r\n") != NULL);
    CHECK(strstr(head, "X-A: 1\r\n") != NULL);
    CHECK(strstr(head, "Injected") == NULL);
    CHECK(strstr(head, "Content-Length: 2\r\n") != NULL);
    CHECK(strcmp(head + n - 4, "\r\n\r\n") == 0);

    http_response_reset(&r);
    r.status = 204;
    n = http_format_head(&r, head, sizeof(head));
    CHECK(strstr(head, "204 No Content") != NULL);
    CHECK(strstr(head, "Content-Length") == NULL);
    CHECK_EQ_INT(http_format_head(&r, head, 10), -1);
    http_response_free(&r);
}

int main(void) {
    RUN(test_request_ok);
    RUN(test_request_incomplete);
    RUN(test_request_errors);
    RUN(test_response);
    return TEST_RESULT();
}
