#include "ecu_state.h"
#include "ecu_proto.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define READ_RETRIES 1000

uint32_t ecu_crc32(const void *data, size_t len) {
    const uint8_t *p = data;
    uint32_t crc = 0xFFFFFFFFu;

    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

static int shm_name(const char *app, uint8_t slot, char *out, size_t len) {
    if (ecu_app_id_valid(app) == 0 || slot > (uint8_t)ECU_SLOT_B) {
        return -EINVAL;
    }
    (void)snprintf(out, len, ECU_SHM_FMT, app, ecu_slot_char(slot));
    return 0;
}

int ecu_state_open(const char *app, uint8_t slot, int writable) {
    char name[64];
    struct stat st;
    int fd, err;

    if (shm_name(app, slot, name, sizeof(name)) != 0) {
        return -EINVAL;
    }
    if (writable == 0) {
        fd = shm_open(name, O_RDONLY, 0);
        return fd == -1 ? -errno : fd;
    }
    fd = shm_open(name, O_RDWR | O_CREAT, S_IRUSR | S_IWUSR);
    if (fd == -1) {
        return -errno;
    }
    if (fstat(fd, &st) == -1) {
        goto fail;
    }
    if (st.st_uid != geteuid() || (st.st_mode & (S_IRWXG | S_IRWXO)) != 0u) {
        /* Planted by someone else or open to others: whoever can write it could
         * forge state. */
        (void)close(fd);
        /* cppcheck-suppress misra-c2012-22.10 ; Deviation D9: errno set by
         * shm_unlink() on failure */
        if (shm_unlink(name) == -1 && errno != ENOENT) {
            return -errno;
        }
        fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR);
        if (fd == -1) {
            return -errno;
        }
        st.st_size = 0;
    }
    /* New object: ftruncate() zero-fills, so magic is 0 and it reads as
     * -ENOENT. */
    if ((size_t)st.st_size < sizeof(ecu_state_region_t) &&
        ftruncate(fd, sizeof(ecu_state_region_t)) == -1) {
        goto fail;
    }
    return fd;

fail:
    err = errno;
    (void)close(fd);
    return -err;
}

ecu_state_region_t *ecu_state_map_fd(int fd, int writable) {
    struct stat st;
    void *p;

    if (fstat(fd, &st) == -1) {
        return NULL;
    }
    if ((size_t)st.st_size < sizeof(ecu_state_region_t)) {
        errno = EBADMSG;
        return NULL;
    }
    p = mmap(NULL, sizeof(ecu_state_region_t),
             (writable != 0) ? (PROT_READ | PROT_WRITE) : PROT_READ, MAP_SHARED,
             fd, 0);
    return p == MAP_FAILED ? NULL : p;
}

ecu_state_region_t *ecu_state_map(const char *app, uint8_t slot, int writable) {
    ecu_state_region_t *r;
    int fd = ecu_state_open(app, slot, writable), err;

    if (fd < 0) {
        errno = -fd;
        return NULL;
    }
    r = ecu_state_map_fd(fd, writable);
    err = errno;
    (void)close(fd);
    errno = err;
    return r;
}

void ecu_state_unmap(ecu_state_region_t *r) {
    if (r != NULL) {
        (void)munmap(r, sizeof(*r));
    }
}

int ecu_state_unlink(const char *app, uint8_t slot) {
    char name[64];

    if (shm_name(app, slot, name, sizeof(name)) != 0) {
        return -EINVAL;
    }
    return shm_unlink(name) == 0 ? 0 : -errno;
}

int ecu_state_write(ecu_state_region_t *r, uint16_t slot,
                    uint16_t layout_version, const void *payload, size_t len) {
    ecu_state_hdr_t *h;
    uint64_t s;

    if (r == NULL || (payload == NULL && len != 0u)) {
        return -EINVAL;
    }
    if (len > (size_t)ECU_STATE_PAYLOAD_MAX) {
        return -E2BIG;
    }
    h = &r->hdr;
    s = __atomic_load_n(&h->seq, __ATOMIC_RELAXED);
    if ((s & 1u) != 0u) {
        s++; /* previous writer died mid-write */
    }
    __atomic_store_n(&h->seq, s + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);

    h->magic = ECU_STATE_MAGIC;
    h->layout_version = layout_version;
    h->slot = slot;
    h->payload_len = (uint32_t)len;
    h->crc32 = ecu_crc32(payload, len);
    if (len != 0u) {
        (void)memcpy(r->payload, payload, len);
    }

    __atomic_store_n(&h->seq, s + 2u, __ATOMIC_RELEASE);
    return 0;
}

int ecu_state_read(const ecu_state_region_t *r, void *out, size_t max,
                   uint16_t *layout_version, uint16_t *slot) {
    const ecu_state_hdr_t *h;

    if (r == NULL || out == NULL) {
        return -EINVAL;
    }
    h = &r->hdr;
    for (int i = 0; i < READ_RETRIES; i++) {
        ecu_state_hdr_t copy;
        uint64_t s1, s2;
        size_t n;

        s1 = __atomic_load_n(&h->seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u) {
            (void)sched_yield();
            continue;
        }
        (void)memcpy(&copy, h, sizeof(copy));
        n = copy.payload_len;
        if (copy.magic == ECU_STATE_MAGIC &&
            n <= (size_t)ECU_STATE_PAYLOAD_MAX && n <= max) {
            (void)memcpy(out, r->payload, n);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        s2 = __atomic_load_n(&h->seq, __ATOMIC_RELAXED);
        if (s1 != s2) {
            continue;
        }

        if (copy.magic != ECU_STATE_MAGIC) {
            return -ENOENT;
        }
        if (n > (size_t)ECU_STATE_PAYLOAD_MAX) {
            return -EBADMSG;
        }
        if (n > max) {
            return -E2BIG;
        }
        if (ecu_crc32(out, n) != copy.crc32) {
            return -EBADMSG;
        }
        if (layout_version != NULL) {
            *layout_version = copy.layout_version;
        }
        if (slot != NULL) {
            *slot = copy.slot;
        }
        return (int)n;
    }
    return -EAGAIN;
}
