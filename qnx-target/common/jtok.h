/*
 * Small strict JSON reader (RFC 8259) producing a flat token array.
 * No allocation: the caller provides the token storage.
 */
#ifndef JTOK_H
#define JTOK_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    JT_OBJECT = 1,
    JT_ARRAY,
    JT_STRING,
    JT_NUMBER,
    JT_TRUE,
    JT_FALSE,
    JT_NULL
} jt_type_t;

typedef struct {
    jt_type_t type;
    int start; /* strings: first char after the quote */
    int end;   /* strings: index of the closing quote  */
    int size;  /* objects: member count, arrays: item count */
    int next;  /* index of the token following this subtree */
} jtok_t;

#define JT_MAX_DEPTH 32

/*
 * Parse one JSON value (surrounding whitespace allowed, nothing else).
 * Returns the token count, -EINVAL (syntax), -ENOMEM (too many tokens) or
 * -E2BIG (input > INT_MAX). Object members are stored as key token followed by
 * the value subtree.
 */
int jt_parse(const char *js, size_t len, jtok_t *t, int max);

/* Value of member key in object token obj, or -1. */
int jt_obj_get(const char *js, const jtok_t *t, int obj, const char *key);
/* Item i of array token arr, or -1. */
int jt_arr_get(const jtok_t *t, int arr, int i);

/* Accessors return 0 or -EINVAL (wrong type / does not fit). */
int jt_number(const char *js, const jtok_t *t, int i, double *out);
int jt_bool(const jtok_t *t, int i, int *out);
/* Unescaped UTF-8 string; rejects embedded NUL (\u0000). */
int jt_string(const char *js, const jtok_t *t, int i, char *out, size_t max);
/* 1 if string token i equals s exactly (after unescaping). */
int jt_streq(const char *js, const jtok_t *t, int i, const char *s);

#ifdef __cplusplus
}
#endif

#endif /* JTOK_H */
