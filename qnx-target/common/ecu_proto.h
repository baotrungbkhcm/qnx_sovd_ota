/* Portable helpers: identifiers, text command parsing and JSON formatting. */
#ifndef ECU_PROTO_H
#define ECU_PROTO_H

#include "ecu_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* App ids end up in pathnames and shm names: allow only [a-z0-9_-], 1..15
 * chars. */
int ecu_app_id_valid(const char *id);

/* 'A' / 'B' <-> ECU_SLOT_A / ECU_SLOT_B. ecu_slot_from_char() returns -1 if
 * invalid. */
char ecu_slot_char(uint8_t slot);
int ecu_slot_from_char(char c);

const char *ecu_gear_name(double gear);
int ecu_gear_from_str(const char *s, double *out);

/*
 * Parse one "id=value" assignment (surrounding whitespace ignored).
 * value is a decimal number; for id "gear" the letters P/R/N/D are accepted.
 * Returns 0 or -EINVAL.
 */
int ecu_parse_assignment(const char *text, size_t len, ecu_signal_set_t *out);

typedef int (*ecu_assignment_cb)(const ecu_signal_set_t *set, void *user);

/*
 * Parse newline/semicolon separated assignments, skipping empty lines and
 * lines starting with '#'. Stops at the first error.
 * Returns the number of assignments delivered or a negative errno.
 */
int ecu_parse_assignments(const char *buf, size_t len, ecu_assignment_cb cb,
                          void *user);

/*
 * Format meta + data as one JSON object. meta may be NULL.
 * Returns the string length (excluding NUL) or -ENOSPC if buf is too small.
 */
int ecu_format_json(const ecu_meta_t *meta, const ecu_data_t *data, char *buf,
                    size_t len);

#ifdef __cplusplus
}
#endif

#endif /* ECU_PROTO_H */
