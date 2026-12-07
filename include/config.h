#ifndef CONFIG_H
#define CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* What to run, and the limits to run it under. */
typedef struct {
    const char *rootfs;      /* directory that becomes the container's / */
    char **argv;             /* command to run inside, argv[0] first */
    const char *hostname;    /* the container's own host name */
    uint64_t memory_max;     /* bytes; 0 = no limit */
    uint64_t pids_max;       /* processes and threads; 0 = no limit */
    unsigned cpu_percent;    /* share of one CPU, 1-100 per CPU; 0 = no limit */
    bool share_network;      /* keep the host's network instead of a private one */
    const char *cgroup_root; /* where cgroup v2 is mounted (tests point it elsewhere) */
} config_t;

/* Parses "64M", "1G", "4096" (bytes; K, M, G are powers of 1024). Returns 0
 * or -1. */
int parse_size(const char *text, uint64_t *out);

/* Fills cfg from "mc run [options] ROOTFS COMMAND [ARGS...]" (argv[0] is
 * "mc", argv[1] "run"). Returns 0, or -1 with a message in err. */
int config_parse(config_t *cfg, int argc, char *argv[], char *err, size_t errlen);

#endif /* CONFIG_H */
