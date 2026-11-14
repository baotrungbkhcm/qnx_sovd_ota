/*
 * Kernel-verified identity of an IPC server (QNX only). A worker's replies
 * (app, slot, pid) are self-reported: any process may name_attach() a free
 * worker name, so its identity is taken from the kernel instead (DESIGN.md S5).
 */
#ifndef ECU_PEER_H
#define ECU_PEER_H

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 0 if the process serving coid runs with real, effective and saved uid == uid,
 * -EACCES if it does not, another -errno if its identity cannot be read.
 * *pid and *euid (both optional) receive the server's pid and effective uid.
 */
int ecu_server_verify(int coid, int uid, pid_t *pid, int *euid);

#ifdef __cplusplus
}
#endif

#endif /* ECU_PEER_H */
