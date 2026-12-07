#ifndef CGROUP_H
#define CGROUP_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/*
 * Control groups, version 2. A cgroup is a directory under the cgroup file
 * system (usually /sys/fs/cgroup). Writing a number to one of its files
 * sets a limit for every process in it, and writing a process ID to its
 * cgroup.procs file moves that process in.
 *
 *   /sys/fs/cgroup/
 *     cgroup.subtree_control      "+memory +pids +cpu": let children use them
 *     minicontainer/
 *       cgroup.subtree_control
 *       mc-1234/                  one per container
 *         cgroup.procs            the container's processes
 *         memory.max              bytes
 *         pids.max                processes
 *         cpu.max                 "quota period" in microseconds
 *         memory.events           "oom_kill N" and other counters
 */

typedef struct {
    char path[512];
} cgroup_t;

/* Creates root/minicontainer/NAME, enabling the memory, pids, and cpu
 * controllers on the way down. Returns 0 or -1 (errno set). */
int cgroup_create(cgroup_t *cg, const char *root, const char *name);

/* Writes value to one of the cgroup's files. */
int cgroup_write(const cgroup_t *cg, const char *file, const char *value);

/* Reads a file into buf (NUL-terminated). Returns 0 or -1. */
int cgroup_read(const cgroup_t *cg, const char *file, char *buf, size_t len);

/* The number after "key " in a flat keyed file such as memory.events, or
 * -1 if absent. */
long long cgroup_read_key(const cgroup_t *cg, const char *file, const char *key);

int cgroup_add_process(const cgroup_t *cg, pid_t pid);

/* Removes the cgroup directory. It must hold no processes. */
int cgroup_destroy(const cgroup_t *cg);

#endif /* CGROUP_H */
