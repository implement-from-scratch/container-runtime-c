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
    const char *address;     /* -i: the container's IPv4 address on the mc0 bridge */
    bool overlay;            /* -O: rootfs is read-only layers; writes go to a tmpfs */
    bool user_namespace;     /* -U: root in the container is the caller on the host */
    const char *cgroup_root; /* where cgroup v2 is mounted (tests point it elsewhere) */
} config_t;

/* Containers started with -i share one bridge, mc0, on 10.88.0.0/16. The
 * bridge (the host's side) is 10.88.0.1. */
#define BRIDGE_NAME "mc0"
#define BRIDGE_NETWORK 0x0a580000u /* 10.88.0.0 */
#define BRIDGE_ADDRESS 0x0a580001u /* 10.88.0.1 */
#define BRIDGE_PREFIX 16

/* Whether a host-order address may be given to a container: inside
 * 10.88.0.0/16, and not the network, the bridge, or the broadcast address. */
int bridge_address_ok(uint32_t addr);

/* Parses "64M", "1G", "4096" (bytes; K, M, G are powers of 1024). Returns 0
 * or -1. */
int parse_size(const char *text, uint64_t *out);

/* Fills cfg from "mc run [options] ROOTFS COMMAND [ARGS...]" (argv[0] is
 * "mc", argv[1] "run"). Returns 0, or -1 with a message in err. */
int config_parse(config_t *cfg, int argc, char *argv[], char *err, size_t errlen);

#endif /* CONFIG_H */
