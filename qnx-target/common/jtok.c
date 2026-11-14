#include "jtok.h"

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *js;
    int len;
    int pos;
    jtok_t *t;
    int max;
    int n;
} parser_t;

static void skip_ws(parser_t *p) {
    while (p->pos < p->len) {
        char c = p->js[p->pos];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
            break;
        }
        p->pos++;
    }
}

static int alloc_tok(parser_t *p, jt_type_t type, int start) {
    if (p->n >= p->max) {
        return -ENOMEM;
    }
    p->t[p->n].type = type;
    p->t[p->n].start = start;
    p->t[p->n].end = start;
    p->t[p->n].size = 0;
    p->t[p->n].next = p->n + 1;
    return p->n++;
}

static int hexval(char c) {
    if ((c >= '0') && (c <= '9')) {
        return c - '0';
    }
    if ((c >= 'a') && (c <= 'f')) {
        return (c - 'a') + 10;
    }
    if ((c >= 'A') && (c <= 'F')) {
        return (c - 'A') + 10;
    }
    return -1;
}

static int parse_string(parser_t *p) {
    int i, start = ++p->pos; /* skip opening quote */

    if ((i = alloc_tok(p, JT_STRING, start)) < 0) {
        return i;
    }
    while (p->pos < p->len) {
        char c = p->js[p->pos];

        if (c == '"') {
            p->t[i].end = p->pos++;
            return i;
        }
        if ((unsigned char)c < 0x20u) {
            return -EINVAL;
        }
        if (c == '\\') {
            bool esc_ok = true;

            if (++p->pos >= p->len) {
                return -EINVAL;
            }
            switch (p->js[p->pos]) {
                case '"':
                case '\\':
                case '/':
                case 'b':
                case 'f':
                case 'n':
                case 'r':
                case 't':
                    break;
                case 'u':
                    if (p->pos + 4 >= p->len) {
                        return -EINVAL;
                    }
                    for (int k = 1; k <= 4; k++) {
                        if (hexval(p->js[p->pos + k]) < 0) {
                            return -EINVAL;
                        }
                    }
                    p->pos += 4;
                    break;
                default:
                    esc_ok = false;
                    break;
            }
            if (!esc_ok) {
                return -EINVAL;
            }
        }
        p->pos++;
    }
    return -EINVAL;
}

static bool is_digit(char c) { return (c >= '0') && (c <= '9'); }

static int parse_number(parser_t *p) {
    int i, start = p->pos;
    const char *s = p->js;

    if ((p->pos < p->len) && (s[p->pos] == '-')) {
        p->pos++;
    }
    if (p->pos >= p->len) {
        return -EINVAL;
    }
    if (s[p->pos] == '0') {
        p->pos++;
    } else if (is_digit(s[p->pos])) {
        while ((p->pos < p->len) && is_digit(s[p->pos])) {
            p->pos++;
        }
    } else {
        return -EINVAL;
    }
    if ((p->pos < p->len) && (s[p->pos] == '.')) {
        p->pos++;
        if ((p->pos >= p->len) || !is_digit(s[p->pos])) {
            return -EINVAL;
        }
        while ((p->pos < p->len) && is_digit(s[p->pos])) {
            p->pos++;
        }
    }
    if ((p->pos < p->len) && ((s[p->pos] == 'e') || (s[p->pos] == 'E'))) {
        p->pos++;
        if ((p->pos < p->len) && ((s[p->pos] == '+') || (s[p->pos] == '-'))) {
            p->pos++;
        }
        if ((p->pos >= p->len) || !is_digit(s[p->pos])) {
            return -EINVAL;
        }
        while ((p->pos < p->len) && is_digit(s[p->pos])) {
            p->pos++;
        }
    }
    if ((i = alloc_tok(p, JT_NUMBER, start)) < 0) {
        return i;
    }
    p->t[i].end = p->pos;
    return i;
}

static int parse_literal(parser_t *p, const char *lit, jt_type_t type) {
    size_t n = strlen(lit);
    int rest = p->len - p->pos;
    int i;

    if (((size_t)rest < n) || (strncmp(p->js + p->pos, lit, n) != 0)) {
        return -EINVAL;
    }
    if ((i = alloc_tok(p, type, p->pos)) < 0) {
        return i;
    }
    p->pos += (int)n;
    p->t[i].end = p->pos;
    return i;
}

static int parse_value(parser_t *p, int depth);

static int parse_container(parser_t *p, int depth, bool is_obj) {
    char close = is_obj ? '}' : ']';
    int i, rc;

    if (depth >= JT_MAX_DEPTH) {
        return -EINVAL;
    }
    if ((i = alloc_tok(p, is_obj ? JT_OBJECT : JT_ARRAY, p->pos)) < 0) {
        return i;
    }
    p->pos++;
    skip_ws(p);
    if (p->pos < p->len && p->js[p->pos] == close) {
        p->pos++;
        p->t[i].end = p->pos;
        p->t[i].next = p->n;
        return i;
    }
    for (;;) {
        skip_ws(p);
        if (is_obj) {
            if (p->pos >= p->len || p->js[p->pos] != '"') {
                return -EINVAL;
            }
            if ((rc = parse_string(p)) < 0) {
                return rc;
            }
            skip_ws(p);
            if (p->pos >= p->len || p->js[p->pos] != ':') {
                return -EINVAL;
            }
            p->pos++;
        }
        /* cppcheck-suppress misra-c2012-17.2 ; Deviation D6: nesting bounded by
         * JT_MAX_DEPTH */
        if ((rc = parse_value(p, depth + 1)) < 0) {
            return rc;
        }
        p->t[i].size++;
        skip_ws(p);
        if (p->pos >= p->len) {
            return -EINVAL;
        }
        if (p->js[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->js[p->pos] == close) {
            p->pos++;
            p->t[i].end = p->pos;
            p->t[i].next = p->n;
            return i;
        }
        return -EINVAL;
    }
}

static int parse_value(parser_t *p, int depth) {
    int rc;

    skip_ws(p);
    if (p->pos >= p->len) {
        return -EINVAL;
    }
    switch (p->js[p->pos]) {
        case '{':
            /* cppcheck-suppress misra-c2012-17.2 ; Deviation D6: nesting
             * bounded by JT_MAX_DEPTH */
            rc = parse_container(p, depth, true);
            break;
        case '[':
            /* cppcheck-suppress misra-c2012-17.2 ; Deviation D6: nesting
             * bounded by JT_MAX_DEPTH */
            rc = parse_container(p, depth, false);
            break;
        case '"':
            rc = parse_string(p);
            break;
        case 't':
            rc = parse_literal(p, "true", JT_TRUE);
            break;
        case 'f':
            rc = parse_literal(p, "false", JT_FALSE);
            break;
        case 'n':
            rc = parse_literal(p, "null", JT_NULL);
            break;
        default:
            rc = parse_number(p);
            break;
    }
    return rc;
}

int jt_parse(const char *js, size_t len, jtok_t *t, int max) {
    parser_t p;
    int rc;

    if (js == NULL || t == NULL || max <= 0) {
        return -EINVAL;
    }
    if (len > (size_t)INT_MAX) {
        return -E2BIG;
    }
    (void)memset(&p, 0, sizeof(p));
    p.js = js;
    p.len = (int)len;
    p.t = t;
    p.max = max;
    rc = parse_value(&p, 0);
    if (rc < 0) {
        return rc;
    }
    skip_ws(&p);
    if (p.pos != p.len) {
        return -EINVAL;
    }
    return p.n;
}

int jt_obj_get(const char *js, const jtok_t *t, int obj, const char *key) {
    int k;

    if (obj < 0 || t[obj].type != JT_OBJECT) {
        return -1;
    }
    k = obj + 1;
    for (int m = 0; m < t[obj].size; m++) {
        int v = k + 1;
        if (jt_streq(js, t, k, key) != 0) {
            return v;
        }
        k = t[v].next;
    }
    return -1;
}

int jt_arr_get(const jtok_t *t, int arr, int i) {
    int k;

    if (arr < 0 || t[arr].type != JT_ARRAY || i < 0 || i >= t[arr].size) {
        return -1;
    }
    k = arr + 1;
    while (i-- > 0) {
        k = t[k].next;
    }
    return k;
}

int jt_number(const char *js, const jtok_t *t, int i, double *out) {
    char buf[64];
    int n;

    if (i < 0 || t[i].type != JT_NUMBER) {
        return -EINVAL;
    }
    n = t[i].end - t[i].start;
    if (n <= 0 || n >= (int)sizeof(buf)) {
        return -EINVAL;
    }
    (void)memcpy(buf, js + t[i].start, (size_t)n);
    buf[n] = '\0';
    errno = 0;
    *out = strtod(buf, NULL);
    /* ERANGE is accepted: overflow gives +-HUGE_VAL, underflow a value near 0.
     */
    if ((errno != 0) && (errno != ERANGE)) {
        return -EINVAL;
    }
    return 0;
}

int jt_bool(const jtok_t *t, int i, int *out) {
    if (i < 0 || (t[i].type != JT_TRUE && t[i].type != JT_FALSE)) {
        return -EINVAL;
    }
    *out = (t[i].type == JT_TRUE) ? 1 : 0;
    return 0;
}

static int put_utf8(char *out, size_t max, size_t *n, unsigned cp) {
    unsigned char b[4];
    size_t k;

    if (cp < 0x80u) {
        b[0] = (unsigned char)cp;
        k = 1u;
    } else if (cp < 0x800u) {
        b[0] = (unsigned char)(0xC0u | (cp >> 6));
        b[1] = (unsigned char)(0x80u | (cp & 0x3Fu));
        k = 2u;
    } else if (cp < 0x10000u) {
        b[0] = (unsigned char)(0xE0u | (cp >> 12));
        b[1] = (unsigned char)(0x80u | ((cp >> 6) & 0x3Fu));
        b[2] = (unsigned char)(0x80u | (cp & 0x3Fu));
        k = 3u;
    } else {
        b[0] = (unsigned char)(0xF0u | (cp >> 18));
        b[1] = (unsigned char)(0x80u | ((cp >> 12) & 0x3Fu));
        b[2] = (unsigned char)(0x80u | ((cp >> 6) & 0x3Fu));
        b[3] = (unsigned char)(0x80u | (cp & 0x3Fu));
        k = 4u;
    }
    if ((*n + k) >= max) {
        return -EINVAL;
    }
    (void)memcpy(out + *n, b, k);
    *n += k;
    return 0;
}

static unsigned hex4(const char *s) {
    unsigned v = 0u;

    for (int k = 0; k < 4; k++) {
        v = (v << 4) | (unsigned)hexval(s[k]);
    }
    return v;
}

int jt_string(const char *js, const jtok_t *t, int i, char *out, size_t max) {
    size_t n = 0;
    int p;

    if ((i < 0) || (t[i].type != JT_STRING) || (out == NULL) || (max == 0u)) {
        return -EINVAL;
    }
    p = t[i].start;
    while (p < t[i].end) {
        char c = js[p];
        unsigned cp;

        if (c != '\\') {
            if ((n + 1u) >= max) {
                return -EINVAL;
            }
            out[n++] = c;
            p++;
            continue;
        }
        p++;
        c = js[p];
        switch (c) {
            case 'b':
                cp = (unsigned)'\b';
                break;
            case 'f':
                cp = (unsigned)'\f';
                break;
            case 'n':
                cp = (unsigned)'\n';
                break;
            case 'r':
                cp = (unsigned)'\r';
                break;
            case 't':
                cp = (unsigned)'\t';
                break;
            case 'u':
                cp = hex4(js + p + 1);
                p += 4;
                if ((cp >= 0xD800u) && (cp <= 0xDBFFu)) {
                    unsigned lo;
                    if (((p + 6) >= t[i].end) || (js[p + 1] != '\\') ||
                        (js[p + 2] != 'u')) {
                        return -EINVAL;
                    }
                    lo = hex4(js + p + 3);
                    if ((lo < 0xDC00u) || (lo > 0xDFFFu)) {
                        return -EINVAL;
                    }
                    cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                    p += 6;
                } else if ((cp >= 0xDC00u) && (cp <= 0xDFFFu)) {
                    return -EINVAL;
                } else {
                    /* BMP code point */
                }
                if (cp == 0u) {
                    return -EINVAL;
                }
                break;
            default:
                cp = (unsigned char)c;
                break; /* " \ / */
        }
        if (put_utf8(out, max, &n, cp) != 0) {
            return -EINVAL;
        }
        p++;
    }
    out[n] = '\0';
    return 0;
}

int jt_streq(const char *js, const jtok_t *t, int i, const char *s) {
    char buf[256];
    int span;
    size_t len;

    if (i < 0 || t[i].type != JT_STRING) {
        return 0;
    }
    span = t[i].end - t[i].start;
    len = (size_t)span;
    /* Fast path: no escapes (and no NUL, the tokenizer rejects control
     * characters). */
    if (memchr(js + t[i].start, '\\', len) == NULL) {
        return ((strlen(s) == len) && (strncmp(js + t[i].start, s, len) == 0))
                   ? 1
                   : 0;
    }
    return ((jt_string(js, t, i, buf, sizeof(buf)) == 0) &&
            (strcmp(buf, s) == 0))
               ? 1
               : 0;
}
