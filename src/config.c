#include "config.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int parse_size(const char *text, uint64_t *out)
{
    char *end;
    errno = 0;
    unsigned long long v = strtoull(text, &end, 10);
    if (errno != 0 || end == text || text[0] == '-') {
        return -1;
    }
    unsigned shift = 0;
    switch (*end) {
        case '\0':
            break;
        case 'k':
        case 'K':
            shift = 10;
            break;
        case 'm':
        case 'M':
            shift = 20;
            break;
        case 'g':
        case 'G':
            shift = 30;
            break;
        default:
            return -1;
    }
    if (shift && end[1] != '\0') {
        return -1;
    }
    if (v > (UINT64_MAX >> shift)) {
        return -1;
    }
    *out = (uint64_t)v << shift;
    return 0;
}

int bridge_address_ok(uint32_t addr)
{
    uint32_t host = addr & 0xffff;
    return (addr & 0xffff0000) == BRIDGE_NETWORK && host != 0 && host != 1 && host != 0xffff;
}

int config_parse(config_t *cfg, int argc, char *argv[], char *err, size_t errlen)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->hostname = "container";
    cfg->cgroup_root = "/sys/fs/cgroup";
    if (argc < 2 || strcmp(argv[1], "run") != 0) {
        snprintf(err, errlen, "the only command is 'run'");
        return -1;
    }
    /* "+" stops option parsing at the first non-option, so the container's
     * own command line ("ls -l") is left alone. */
    optind = 2;
    int opt;
    while ((opt = getopt(argc, argv, "+h:m:p:c:ni:OU")) != -1) {
        switch (opt) {
            case 'h':
                cfg->hostname = optarg;
                break;
            case 'm':
                if (parse_size(optarg, &cfg->memory_max) != 0 || cfg->memory_max == 0) {
                    snprintf(err, errlen, "bad memory size '%s'", optarg);
                    return -1;
                }
                break;
            case 'p':
                if (parse_size(optarg, &cfg->pids_max) != 0 || cfg->pids_max == 0) {
                    snprintf(err, errlen, "bad process limit '%s'", optarg);
                    return -1;
                }
                break;
            case 'c': {
                char *end;
                long v = strtol(optarg, &end, 10);
                if (*end != '\0' || v < 1 || v > 10000) {
                    snprintf(err, errlen, "bad CPU percentage '%s'", optarg);
                    return -1;
                }
                cfg->cpu_percent = (unsigned)v;
                break;
            }
            case 'n':
                cfg->share_network = true;
                break;
            case 'i': {
                struct in_addr in;
                if (inet_pton(AF_INET, optarg, &in) != 1 || !bridge_address_ok(ntohl(in.s_addr))) {
                    snprintf(
                        err, errlen, "bad address '%s': use 10.88.0.2 to 10.88.255.254", optarg);
                    return -1;
                }
                cfg->address = optarg;
                break;
            }
            case 'O':
                cfg->overlay = true;
                break;
            case 'U':
                cfg->user_namespace = true;
                break;
            default:
                snprintf(err, errlen, "unknown option");
                return -1;
        }
    }
    if (cfg->address && cfg->share_network) {
        snprintf(err, errlen, "-i and -n cannot be used together");
        return -1;
    }
    if (argc - optind < 2) {
        snprintf(err, errlen, "expected ROOTFS and COMMAND");
        return -1;
    }
    cfg->rootfs = argv[optind];
    cfg->argv = &argv[optind + 1];
    return 0;
}
