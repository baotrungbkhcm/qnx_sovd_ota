#include "ecu_peer.h"

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <sys/neutrino.h>
#include <sys/procfs.h>

int ecu_server_verify(int coid, int uid, pid_t *pid, int *euid) {
    struct _server_info si;
    procfs_info info;
    char path[32];
    int fd, rc;

    /* Returns the next valid coid if coid itself is not valid. */
    if (ConnectServerInfo(0, coid, &si) != coid) {
        return -EBADF;
    }
    (void)snprintf(path, sizeof(path), "/proc/%d/ctl", (int)si.pid);
    fd = open(path, O_RDONLY);
    if (fd == -1) {
        return -errno;
    }
    (void)memset(&info, 0, sizeof(info));
    rc = devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), NULL);
    (void)close(fd);
    if (rc != EOK) {
        return -rc;
    }
    if (info.pid != si.pid) {
        return -ESRCH;
    }
    if (pid != NULL) {
        *pid = si.pid;
    }
    if (euid != NULL) {
        *euid = (int)info.euid;
    }
    if ((int)info.uid != uid || (int)info.euid != uid ||
        (int)info.suid != uid) {
        return -EACCES;
    }
    return 0;
}
