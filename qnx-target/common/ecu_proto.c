#include "ecu_proto.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int ecu_app_id_valid(const char *id) {
    size_t n = 0;

    if (id == NULL) {
        return 0;
    }
    for (; id[n] != '\0'; n++) {
        unsigned char c = (unsigned char)id[n];
        if (n >= ((size_t)ECU_APP_ID_MAX - 1u)) {
            return 0;
        }
        if (islower((int)c) == 0 && isdigit((int)c) == 0 && id[n] != '_' &&
            id[n] != '-') {
            return 0;
        }
    }
    return (n > 0u) ? 1 : 0;
}

char ecu_slot_char(uint8_t slot) {
    return (slot == (uint8_t)ECU_SLOT_B) ? 'B' : 'A';
}

int ecu_slot_from_char(char c) {
    int slot;

    switch (c) {
        case 'A':
        case 'a':
            slot = ECU_SLOT_A;
            break;
        case 'B':
        case 'b':
            slot = ECU_SLOT_B;
            break;
        default:
            slot = -1;
            break;
    }
    return slot;
}

const char *ecu_gear_name(double gear) {
    const char *name;

    switch ((int)gear) {
        case ECU_GEAR_P:
            name = "P";
            break;
        case ECU_GEAR_R:
            name = "R";
            break;
        case ECU_GEAR_N:
            name = "N";
            break;
        case ECU_GEAR_D:
            name = "D";
            break;
        default:
            name = "?";
            break;
    }
    return name;
}

int ecu_gear_from_str(const char *s, double *out) {
    static const char names[] = "PRND";
    const char *p;

    if (s == NULL || s[0] == '\0' || s[1] != '\0') {
        return -EINVAL;
    }
    p = strchr(names, toupper((unsigned char)s[0]));
    if (p == NULL) {
        return -EINVAL;
    }
    *out = (double)(p - names);
    return 0;
}

static void trim(const char **b, const char **e) {
    while (*b < *e && isspace((unsigned char)**b)) {
        (*b)++;
    }
    while (*e > *b && isspace((unsigned char)(*e)[-1])) {
        (*e)--;
    }
}

int ecu_parse_assignment(const char *text, size_t len, ecu_signal_set_t *out) {
    const char *b = text, *e = text + len, *eq;
    const char *kb, *ke, *vb, *ve;
    char value[32];
    char *end;
    ptrdiff_t kdiff, vdiff;
    size_t klen, vlen;

    if (text == NULL || out == NULL) {
        return -EINVAL;
    }
    eq = memchr(b, '=', len);
    if (eq == NULL) {
        return -EINVAL;
    }
    kb = b;
    ke = eq;
    vb = eq + 1;
    ve = e;
    trim(&kb, &ke);
    trim(&vb, &ve);
    kdiff = ke - kb;
    vdiff = ve - vb;
    klen = (size_t)kdiff;
    vlen = (size_t)vdiff;
    if (klen == 0u || klen >= sizeof(out->id) || vlen == 0u ||
        vlen >= sizeof(value)) {
        return -EINVAL;
    }
    for (size_t i = 0; i < klen; i++) {
        unsigned char c = (unsigned char)kb[i];
        if (isalnum((int)c) == 0 && kb[i] != '_') {
            return -EINVAL;
        }
    }
    (void)memset(out, 0, sizeof(*out));
    (void)memcpy(out->id, kb, klen);
    (void)memcpy(value, vb, vlen);
    value[vlen] = '\0';

    if (strcmp(out->id, "gear") == 0) {
        if (ecu_gear_from_str(value, &out->value) == 0) {
            return 0;
        }
    }
    errno = 0;
    out->value = strtod(value, &end);
    if (errno != 0 || end == value || *end != '\0' ||
        isfinite(out->value) == 0) {
        return -EINVAL;
    }
    return 0;
}

int ecu_parse_assignments(const char *buf, size_t len, ecu_assignment_cb cb,
                          void *user) {
    size_t pos = 0;
    int count = 0;

    if (buf == NULL || cb == NULL) {
        return -EINVAL;
    }
    while (pos < len) {
        size_t start = pos;
        const char *lb, *le;
        ptrdiff_t llen;
        ecu_signal_set_t set;
        int rc;

        while (pos < len && buf[pos] != '\n' && buf[pos] != ';' &&
               buf[pos] != '\0') {
            pos++;
        }
        lb = buf + start;
        le = buf + pos;
        pos++;
        trim(&lb, &le);
        if (lb == le || *lb == '#') {
            continue;
        }
        llen = le - lb;
        rc = ecu_parse_assignment(lb, (size_t)llen, &set);
        if (rc != 0) {
            return rc;
        }
        rc = cb(&set, user);
        if (rc != 0) {
            return rc < 0 ? rc : -rc;
        }
        count++;
    }
    return count;
}

typedef struct {
    char *buf;
    size_t len;
    size_t pos;
    int overflow;
} jbuf_t;

static void jprintf(jbuf_t *j, const char *fmt, ...) {
    va_list ap;
    int n;
    size_t room = (j->pos < j->len) ? (j->len - j->pos) : 0u;

    va_start(ap, fmt);
    n = vsnprintf(j->buf + ((room != 0u) ? j->pos : 0u), room, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= room) {
        j->overflow = 1;
        j->pos = j->len;
        return;
    }
    j->pos += (size_t)n;
}

static void jstring(jbuf_t *j, const char *s, size_t max) {
    jprintf(j, "\"");
    for (size_t i = 0; i < max && s[i] != '\0'; i++) {
        unsigned char c = (unsigned char)s[i];
        if (s[i] == '"' || s[i] == '\\') {
            jprintf(j, "\\%c", c);
        } else if (c < 0x20u) {
            jprintf(j, "\\u%04x", c);
        } else {
            jprintf(j, "%c", c);
        }
    }
    jprintf(j, "\"");
}

static void jnumber(jbuf_t *j, double v) {
    if (isfinite(v) != 0) {
        jprintf(j, "%.6g", v);
    } else {
        jprintf(j, "null");
    }
}

int ecu_format_json(const ecu_meta_t *meta, const ecu_data_t *data, char *buf,
                    size_t len) {
    jbuf_t j = {buf, len, 0, 0};
    uint32_t count;

    if (buf == NULL || len == 0u || data == NULL) {
        return -EINVAL;
    }
    buf[0] = '\0';
    jprintf(&j, "{");
    if (meta != NULL) {
        jprintf(&j, "\"app\":");
        jstring(&j, meta->app, sizeof(meta->app));
        jprintf(&j, ",\"version\":");
        jstring(&j, meta->version, sizeof(meta->version));
        jprintf(&j,
                ",\"slot\":\"%c\",\"role\":\"%s\",\"frozen\":%s,\"pid\":%u,",
                ecu_slot_char(meta->slot),
                (meta->role == (uint8_t)ECU_ROLE_TRIAL) ? "trial" : "active",
                (meta->frozen != 0u) ? "true" : "false", (unsigned)meta->pid);
    }
    jprintf(&j, "\"seq\":%llu,\"timestamp_ns\":%llu,\"signals\":{",
            (unsigned long long)data->seq,
            (unsigned long long)data->timestamp_ns);
    count = (data->count > (uint32_t)ECU_SIGNALS_MAX)
                ? (uint32_t)ECU_SIGNALS_MAX
                : data->count;
    for (uint32_t i = 0; i < count; i++) {
        const ecu_signal_t *s = &data->sig[i];
        jprintf(&j, "%s", (i != 0u) ? "," : "");
        jstring(&j, s->id, sizeof(s->id));
        jprintf(&j, ":{\"value\":");
        jnumber(&j, s->value);
        jprintf(&j, ",\"unit\":");
        jstring(&j, s->unit, sizeof(s->unit));
        if (strcmp(s->id, "gear") == 0) {
            jprintf(&j, ",\"text\":\"%s\"", ecu_gear_name(s->value));
        }
        jprintf(&j, ",\"writable\":%s}",
                (s->writable != 0u) ? "true" : "false");
    }
    jprintf(&j, "}}\n");
    if (j.overflow != 0) {
        buf[len - 1u] = '\0';
        return -ENOSPC;
    }
    return (int)j.pos;
}
