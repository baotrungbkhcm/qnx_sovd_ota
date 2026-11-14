/* Growable string buffer with JSON output helpers. */
#ifndef SBUF_H
#define SBUF_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    size_t limit; /* hard upper bound for cap, 0 = SBUF_DEFAULT_LIMIT */
    int failed;   /* sticky: allocation failure or limit reached */
} sbuf_t;

#define SBUF_DEFAULT_LIMIT (1u << 20)

void sb_init(sbuf_t *sb, size_t limit);
void sb_free(sbuf_t *sb);
void sb_reset(sbuf_t *sb);

void sb_append(sbuf_t *sb, const void *data, size_t len);
void sb_puts(sbuf_t *sb, const char *s);
#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
void sb_printf(sbuf_t *sb, const char *fmt, ...);

/* JSON values. sb_json_str() escapes; max limits the input length ((size_t)-1 =
 * until NUL). */
void sb_json_str(sbuf_t *sb, const char *s, size_t max);
void sb_json_num(sbuf_t *sb, double v); /* non-finite -> null */
void sb_json_bool(sbuf_t *sb, int v);
/* "key": with a leading comma unless *first is set; *first is cleared. */
void sb_json_key(sbuf_t *sb, int *first, const char *key);

/* ISO 8601 UTC with milliseconds, quoted: "2026-11-14T10:20:30.123Z" */
void sb_iso8601(sbuf_t *sb, uint64_t realtime_ns);

#ifdef __cplusplus
}
#endif

#endif /* SBUF_H */
