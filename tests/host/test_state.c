#include "test.h"
#include "ecu_state.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_app[ECU_APP_ID_MAX];

static void test_crc32(void) {
    /* Standard CRC-32/IEEE check value. */
    CHECK_EQ_INT(ecu_crc32("123456789", 9), 0xCBF43926u);
    CHECK_EQ_INT(ecu_crc32("", 0), 0);
}

static void test_roundtrip(void) {
    ecu_state_region_t *w, *r;
    char out[ECU_STATE_PAYLOAD_MAX];
    uint16_t layout = 0, slot = 9;

    ecu_state_unlink(g_app, ECU_SLOT_A);
    CHECK(ecu_state_map(g_app, ECU_SLOT_A, 0) == NULL); /* does not exist yet */
    CHECK_EQ_INT(errno, ENOENT);
    CHECK(ecu_state_map("Bad/App", ECU_SLOT_A, 1) == NULL);
    CHECK(ecu_state_map(g_app, 2, 1) == NULL);

    w = ecu_state_map(g_app, ECU_SLOT_A, 1);
    CHECK(w != NULL);
    if (w == NULL) {
        return;
    }
    CHECK_EQ_INT(ecu_state_read(w, out, sizeof(out), NULL, NULL), -ENOENT);
    CHECK_EQ_INT(ecu_state_write(w, ECU_SLOT_A, 3, "hello", 5), 0);

    /* A second, read-only mapping (another process in practice) sees the same
     * data. */
    r = ecu_state_map(g_app, ECU_SLOT_A, 0);
    CHECK(r != NULL);
    if (r != NULL) {
        CHECK_EQ_INT(ecu_state_read(r, out, sizeof(out), &layout, &slot), 5);
        CHECK(memcmp(out, "hello", 5) == 0);
        CHECK_EQ_INT(layout, 3);
        CHECK_EQ_INT(slot, ECU_SLOT_A);
        CHECK_EQ_INT(ecu_state_read(r, out, 4, NULL, NULL), -E2BIG);
        ecu_state_unmap(r);
    }

    CHECK_EQ_INT(ecu_state_write(w, 0, 1, out, ECU_STATE_PAYLOAD_MAX + 1),
                 -E2BIG);
    CHECK_EQ_INT(ecu_state_write(w, 0, 1, NULL, 1), -EINVAL);
    CHECK_EQ_INT(ecu_state_write(w, 0, 1, NULL, 0), 0);
    CHECK_EQ_INT(ecu_state_read(w, out, sizeof(out), NULL, NULL), 0);
    ecu_state_unmap(w);
}

static void test_corruption(void) {
    ecu_state_region_t *w = ecu_state_map(g_app, ECU_SLOT_B, 1);
    char out[64];

    CHECK(w != NULL);
    if (w == NULL) {
        return;
    }
    CHECK_EQ_INT(ecu_state_write(w, ECU_SLOT_B, 1, "trial", 5), 0);
    w->payload[0] ^= 0xFF;
    CHECK_EQ_INT(ecu_state_read(w, out, sizeof(out), NULL, NULL), -EBADMSG);

    /* Bogus length is rejected without reading past the buffer. */
    w->hdr.payload_len = ECU_STATE_PAYLOAD_MAX + 100;
    CHECK_EQ_INT(ecu_state_read(w, out, sizeof(out), NULL, NULL), -EBADMSG);

    /* Writer died mid-write: seq stays odd, readers give up; the next write
     * recovers. */
    w->hdr.seq |= 1u;
    CHECK_EQ_INT(ecu_state_read(w, out, sizeof(out), NULL, NULL), -EAGAIN);
    CHECK_EQ_INT(ecu_state_write(w, ECU_SLOT_B, 1, "again", 5), 0);
    CHECK_EQ_INT(w->hdr.seq & 1u, 0);
    CHECK_EQ_INT(ecu_state_read(w, out, sizeof(out), NULL, NULL), 5);
    ecu_state_unmap(w);
}

/* A trial maps its predecessor's snapshot from a read-only descriptor: the
 * kernel refuses writes. */
static void test_snapshot_read_only(void) {
    ecu_state_region_t *a = ecu_state_map(g_app, ECU_SLOT_A, 1),
                       *b = ecu_state_map(g_app, ECU_SLOT_B, 1), *r;
    int fd = ecu_state_open(g_app, ECU_SLOT_A, 0);
    char out[64];

    CHECK(a != NULL && b != NULL && fd >= 0);
    if (a == NULL || b == NULL || fd < 0) {
        return;
    }
    CHECK_EQ_INT(ecu_state_write(a, ECU_SLOT_A, 1, "snapshot", 8), 0);
    CHECK(ecu_state_map_fd(fd, 1) == NULL); /* no writable mapping */
    r = ecu_state_map_fd(fd, 0);
    close(fd);
    CHECK(r != NULL);
    if (r != NULL) {
        CHECK_EQ_INT(mprotect(r, sizeof(*r), PROT_READ | PROT_WRITE), -1);
        CHECK_EQ_INT(ecu_state_read(r, out, sizeof(out), NULL, NULL), 8);
        ecu_state_unmap(r);
    }
    /* Whatever the trial does to its own slot, the snapshot stays intact. */
    CHECK_EQ_INT(ecu_state_write(b, ECU_SLOT_B, 1, "trial", 5), 0);
    memset(b, 0xA5, sizeof(*b));
    CHECK_EQ_INT(ecu_state_read(a, out, sizeof(out), NULL, NULL), 8);
    CHECK(memcmp(out, "snapshot", 8) == 0);
    ecu_state_unmap(a);
    ecu_state_unmap(b);
}

/* An object planted by someone else (here: open to everyone) is replaced, never
 * trusted. */
static void test_planted_object_replaced(void) {
    char name[64], out[64];
    ecu_state_region_t *r;
    struct stat st;
    int fd;

    snprintf(name, sizeof(name), "/ecu_%s_A", g_app);
    ecu_state_unlink(g_app, ECU_SLOT_A);
    fd = shm_open(name, O_RDWR | O_CREAT, 0666);
    CHECK(fd >= 0);
    if (fd < 0) {
        return;
    }
    CHECK_EQ_INT(fchmod(fd, 0666), 0);
    CHECK_EQ_INT(ftruncate(fd, sizeof(ecu_state_region_t)), 0);
    r = ecu_state_map_fd(fd, 1);
    close(fd);
    CHECK(r != NULL);
    if (r != NULL) {
        CHECK_EQ_INT(ecu_state_write(r, ECU_SLOT_A, 1, "forged", 6), 0);
        ecu_state_unmap(r);
    }

    fd = ecu_state_open(g_app, ECU_SLOT_A, 1);
    CHECK(fd >= 0);
    if (fd < 0) {
        return;
    }
    CHECK_EQ_INT(fstat(fd, &st), 0);
    CHECK_EQ_INT(st.st_mode & 077, 0);
    r = ecu_state_map_fd(fd, 0);
    close(fd);
    CHECK(r != NULL);
    if (r != NULL) {
        CHECK_EQ_INT(ecu_state_read(r, out, sizeof(out), NULL, NULL),
                     -ENOENT); /* forged state gone */
        ecu_state_unmap(r);
    }
}

typedef struct {
    ecu_state_region_t *r;
    volatile int stop;
    long reads;
    long retries;
    long bad;
} race_t;

static void make_payload(uint8_t *p, size_t n, uint32_t v) {
    for (size_t i = 0; i < n; i++) {
        p[i] = (uint8_t)(v + i);
    }
}

static void *reader(void *arg) {
    race_t *rc = arg;
    uint8_t out[ECU_STATE_PAYLOAD_MAX];

    while (!rc->stop) {
        int n = ecu_state_read(rc->r, out, sizeof(out), NULL, NULL);

        if (n == -EAGAIN) {
            rc->retries++;
            continue;
        }
        if (n != ECU_STATE_PAYLOAD_MAX) {
            rc->bad++;
            continue;
        }
        /* Payload must be internally consistent (never a mix of two writes). */
        for (size_t i = 1; i < (size_t)n; i++) {
            if ((uint8_t)(out[i] - out[i - 1]) != 1) {
                rc->bad++;
                break;
            }
        }
        rc->reads++;
    }
    return NULL;
}

static void test_concurrent(void) {
    race_t rc = {0};
    pthread_t tid;
    uint8_t buf[ECU_STATE_PAYLOAD_MAX];

    rc.r = ecu_state_map(g_app, ECU_SLOT_A, 1);
    CHECK(rc.r != NULL);
    if (rc.r == NULL) {
        return;
    }
    make_payload(buf, sizeof(buf), 0);
    ecu_state_write(rc.r, 0, 1, buf, sizeof(buf));
    CHECK_EQ_INT(pthread_create(&tid, NULL, reader, &rc), 0);
    for (uint32_t v = 1; v < 20000; v++) {
        make_payload(buf, sizeof(buf), v);
        ecu_state_write(rc.r, 0, 1, buf, sizeof(buf));
    }
    rc.stop = 1;
    pthread_join(tid, NULL);
    fprintf(stderr, "    reads=%ld retries=%ld bad=%ld\n", rc.reads, rc.retries,
            rc.bad);
    CHECK(rc.reads > 0);
    CHECK_EQ_INT(rc.bad, 0);
    ecu_state_unmap(rc.r);
}

int main(void) {
    snprintf(g_app, sizeof(g_app), "t%d", (int)(getpid() % 100000000));
    RUN(test_crc32);
    RUN(test_roundtrip);
    RUN(test_corruption);
    RUN(test_snapshot_read_only);
    RUN(test_planted_object_replaced);
    RUN(test_concurrent);
    ecu_state_unlink(g_app, ECU_SLOT_A);
    ecu_state_unlink(g_app, ECU_SLOT_B);
    return TEST_RESULT();
}
