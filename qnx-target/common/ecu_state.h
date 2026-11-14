/*
 * Handover state in POSIX shared memory (shm_open + mmap), one object per app
 * and slot, protected by a seqlock and CRC-32. Works on QNX and on POSIX hosts
 * (tests).
 *
 * Only the worker of a slot writes that slot's object. ota-core creates the
 * objects (mode 0600, its own) and hands each worker a writable descriptor for
 * its own slot and a read-only one for the snapshot it restores from, so a
 * trial version cannot modify the state its predecessor falls back to
 * (DESIGN.md §3.5).
 */
#ifndef ECU_STATE_H
#define ECU_STATE_H

#include "ecu_common.h"

#ifdef __cplusplus
extern "C" {
#endif

uint32_t ecu_crc32(const void *data, size_t len);

/*
 * Open /ecu_<app>_<slot>. writable: create it (mode 0600) and size it; an
 * existing object that belongs to another user or is accessible to others is
 * replaced. Returns a descriptor or a negative errno.
 */
int ecu_state_open(const char *app, uint8_t slot, int writable);
/* Map an object opened with ecu_state_open() (the descriptor may be closed
 * afterwards). */
ecu_state_region_t *ecu_state_map_fd(int fd, int writable);
/* ecu_state_open() + ecu_state_map_fd(). Returns NULL with errno set. */
ecu_state_region_t *ecu_state_map(const char *app, uint8_t slot, int writable);
void ecu_state_unmap(ecu_state_region_t *r);
int ecu_state_unlink(const char *app, uint8_t slot);

/* Single writer. Returns 0 or -EINVAL / -E2BIG. */
int ecu_state_write(ecu_state_region_t *r, uint16_t slot,
                    uint16_t layout_version, const void *payload, size_t len);

/*
 * Copy a consistent state (works on a read-only mapping). Returns payload
 * length or: -ENOENT  never written (no magic) -EAGAIN  writer active or died
 * mid-write -EBADMSG CRC mismatch -E2BIG   out buffer too small
 */
int ecu_state_read(const ecu_state_region_t *r, void *out, size_t max,
                   uint16_t *layout_version, uint16_t *slot);

#ifdef __cplusplus
}
#endif

#endif /* ECU_STATE_H */
