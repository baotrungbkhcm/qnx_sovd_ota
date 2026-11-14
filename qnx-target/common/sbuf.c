#include "sbuf.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Value of SBUF_DEFAULT_LIMIT: its definition shifts 1u, an essentially 8-bit
 * constant, by 20 (Rule 12.2). */
#if SBUF_DEFAULT_LIMIT != 1048576u
#error "SB_DEFAULT_LIMIT does not match SBUF_DEFAULT_LIMIT"
#endif
#define SB_DEFAULT_LIMIT ((size_t)1048576u)

void sb_init(sbuf_t *sb, size_t limit) {
    (void)memset(sb, 0, sizeof(*sb));
    sb->limit = (limit != 0u) ? limit : SB_DEFAULT_LIMIT;
}

void sb_free(sbuf_t *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = sb->cap = 0;
}

void sb_reset(sbuf_t *sb) {
    sb->len = 0;
    sb->failed = 0;
    if (sb->data != NULL) {
        sb->data[0] = '\0';
    }
}

static int reserve(sbuf_t *sb, size_t extra) {
    size_t need, cap;
    char *p;

    if (sb->failed != 0) {
        return -1;
    }
    need = sb->len + extra + 1u;
    if (need <= sb->cap) {
        return 0;
    }
    if (need > sb->limit || need < sb->len) {
        sb->failed = 1;
        return -1;
    }
    cap = (sb->cap != 0u) ? sb->cap : 256u;
    while (cap < need) {
        cap *= 2u;
    }
    if (cap > sb->limit) {
        cap = sb->limit;
    }
    p = realloc(sb->data, cap);
    if (p == NULL) {
        sb->failed = 1;
        return -1;
    }
    sb->data = p;
    sb->cap = cap;
    return 0;
}

void sb_append(sbuf_t *sb, const void *data, size_t len) {
    if (reserve(sb, len) != 0) {
        return;
    }
    if (len != 0u) {
        (void)memcpy(sb->data + sb->len, data, len);
    }
    sb->len += len;
    sb->data[sb->len] = '\0';
}

void sb_puts(sbuf_t *sb, const char *s) { sb_append(sb, s, strlen(s)); }

void sb_printf(sbuf_t *sb, const char *fmt, ...) {
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        sb->failed = 1;
        return;
    }
    if (reserve(sb, (size_t)n) != 0) {
        return;
    }
    va_start(ap, fmt);
    (void)vsnprintf(sb->data + sb->len, (size_t)n + 1u, fmt, ap);
    va_end(ap);
    sb->len += (size_t)n;
}

/* Length of the well-formed UTF-8 sequence at s (RFC 3629), 0 if invalid or
 * truncated. */
static size_t utf8_len(const char *s, size_t avail) {
    const unsigned char *u = (const unsigned char *)s;
    size_t n;
    uint32_t cp;

    if ((u[0] >= 0xc2u) && (u[0] <= 0xdfu)) {
        n = 2u;
        cp = u[0] & 0x1fu;
    } else if ((u[0] >= 0xe0u) && (u[0] <= 0xefu)) {
        n = 3u;
        cp = u[0] & 0x0fu;
    } else if ((u[0] >= 0xf0u) && (u[0] <= 0xf4u)) {
        n = 4u;
        cp = u[0] & 0x07u;
    } else {
        return 0;
    }
    if (n > avail) {
        return 0;
    }
    for (size_t k = 1; k < n; k++) {
        if ((u[k] & 0xc0u) != 0x80u) {
            return 0;
        }
        cp = (cp << 6) | (u[k] & 0x3fu);
    }
    if (((n == 3u) && (cp < 0x800u)) ||
        ((n == 4u) && ((cp < 0x10000u) || (cp > 0x10ffffu))) ||
        ((cp >= 0xd800u) && (cp <= 0xdfffu))) {
        return 0;
    }
    return n;
}

void sb_json_str(sbuf_t *sb, const char *s, size_t max) {
    static const char hex[] = "0123456789abcdef";
    size_t i = 0;

    sb_append(sb, "\"", 1);
    while ((i < max) && (s[i] != '\0')) {
        unsigned char c = (unsigned char)s[i];
        char esc[6];

        switch (c) {
            case '"':
                sb_append(sb, "\\\"", 2);
                break;
            case '\\':
                sb_append(sb, "\\\\", 2);
                break;
            case '\n':
                sb_append(sb, "\\n", 2);
                break;
            case '\r':
                sb_append(sb, "\\r", 2);
                break;
            case '\t':
                sb_append(sb, "\\t", 2);
                break;
            default:
                if ((c < 0x20u) || (c == 0x7fu)) {
                    esc[0] = '\\';
                    esc[1] = 'u';
                    esc[2] = '0';
                    esc[3] = '0';
                    esc[4] = hex[c >> 4];
                    esc[5] = hex[c & 15u];
                    sb_append(sb, esc, 6);
                } else if (c < 0x80u) {
                    sb_append(sb, &s[i], 1);
                } else {
                    /* Copy only well-formed UTF-8 (log text is untrusted), else
                     * U+FFFD. */
                    size_t n = utf8_len(s + i, max - i);
                    if (n == 0u) {
                        sb_append(sb, "\xef\xbf\xbd", 3);
                    } else {
                        sb_append(sb, &s[i], n);
                        i += n - 1u;
                    }
                }
                break;
        }
        i++;
    }
    sb_append(sb, "\"", 1);
}

void sb_json_num(sbuf_t *sb, double v) {
    if (isfinite(v) == 0) {
        sb_puts(sb, "null");
    } else if (v == floor(v) && fabs(v) < 9007199254740992.0) {
        sb_printf(sb, "%.0f", v);
    } else {
        sb_printf(sb, "%.6g", v);
    }
}

void sb_json_bool(sbuf_t *sb, int v) {
    sb_puts(sb, (v != 0) ? "true" : "false");
}

void sb_json_key(sbuf_t *sb, int *first, const char *key) {
    if (first != NULL) {
        if (*first == 0) {
            sb_append(sb, ",", 1);
        }
        *first = 0;
    }
    sb_json_str(sb, key, SIZE_MAX);
    sb_append(sb, ":", 1);
}

void sb_iso8601(sbuf_t *sb, uint64_t realtime_ns) {
    uint64_t whole_secs = realtime_ns / 1000000000u;
    time_t secs = (time_t)whole_secs;
    unsigned ms = (unsigned)((realtime_ns / 1000000u) % 1000u);
    struct tm tm;
    char buf[32];

    if (gmtime_r(&secs, &tm) == NULL) {
        sb_puts(sb, "\"1970-01-01T00:00:00.000Z\"");
        return;
    }
    (void)strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tm);
    sb_printf(sb, "\"%s.%03uZ\"", buf, ms);
}
