#ifndef CONTAINER_H
#define CONTAINER_H

#include "config.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool exited;          /* exited normally (else killed by a signal) */
    int status;           /* exit code, or the killing signal */
    long long oom_kills;  /* processes the kernel killed for exceeding memory.max */
    long long peak_bytes; /* highest memory use (memory.peak), -1 if unknown */
    char error[768];      /* why the container could not start (room for a cgroup path) */
} container_result_t;

/*
 * Runs cfg->argv inside a new container and waits for it:
 *
 *  1. Create a cgroup with the configured limits.
 *  2. clone() a child into new UTS, PID, mount, IPC, and (unless
 *     share_network) network namespaces.
 *  3. Put the child in the cgroup, then let it continue.
 *  4. The child sets its host name, makes rootfs its root with pivot_root,
 *     mounts a fresh /proc, brings up loopback, and execs the command.
 *  5. Wait for it, read the cgroup's counters, remove the cgroup.
 *
 * Returns 0 when the container ran (see result), or -1 with result->error
 * set when it could not be started. Needs root.
 */
int container_run(const config_t *cfg, container_result_t *result);

#endif /* CONTAINER_H */
