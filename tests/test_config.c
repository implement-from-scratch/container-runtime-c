/* Unit tests for src/config.c. */
#include "check.h"
#include "config.h"

#include <stdio.h>
#include <string.h>

static int parse(config_t *cfg, char **argv)
{
    int argc = 0;
    while (argv[argc]) {
        argc++;
    }
    char err[256];
    return config_parse(cfg, argc, argv, err, sizeof(err));
}

int main(void)
{
    uint64_t v;
    CHECK(parse_size("4096", &v) == 0 && v == 4096);
    CHECK(parse_size("64M", &v) == 0 && v == 64ull << 20);
    CHECK(parse_size("2g", &v) == 0 && v == 2ull << 30);
    CHECK(parse_size("8K", &v) == 0 && v == 8192);
    CHECK(parse_size("12X", &v) == -1 && parse_size("", &v) == -1 && parse_size("-1", &v) == -1);
    CHECK(parse_size("5MB", &v) == -1);
    CHECK(parse_size("99999999999999G", &v) == -1); /* overflows 64 bits */

    config_t cfg;
    char *full[] = {"mc",
                    "run",
                    "-h",
                    "box",
                    "-m",
                    "32M",
                    "-p",
                    "10",
                    "-c",
                    "50",
                    "-n",
                    "/srv/root",
                    "/bin/sh",
                    "-c",
                    "echo hi",
                    NULL};
    CHECK(parse(&cfg, full) == 0);
    CHECK(strcmp(cfg.hostname, "box") == 0 && cfg.memory_max == 32ull << 20);
    CHECK(cfg.pids_max == 10 && cfg.cpu_percent == 50 && cfg.share_network);
    CHECK(strcmp(cfg.rootfs, "/srv/root") == 0);
    /* Options after the command belong to the command. */
    CHECK(strcmp(cfg.argv[0], "/bin/sh") == 0 && strcmp(cfg.argv[1], "-c") == 0);
    CHECK(strcmp(cfg.argv[2], "echo hi") == 0 && cfg.argv[3] == NULL);

    char *defaults[] = {"mc", "run", "/root", "/bin/probe", NULL};
    CHECK(parse(&cfg, defaults) == 0);
    CHECK(strcmp(cfg.hostname, "container") == 0 && cfg.memory_max == 0 && !cfg.share_network);
    CHECK(strcmp(cfg.cgroup_root, "/sys/fs/cgroup") == 0);

    char *no_command[] = {"mc", "run", "/root", NULL};
    char *not_run[] = {"mc", "exec", "/root", "/bin/sh", NULL};
    char *bad_mem[] = {"mc", "run", "-m", "lots", "/root", "/bin/sh", NULL};
    char *bad_cpu[] = {"mc", "run", "-c", "0", "/root", "/bin/sh", NULL};
    CHECK(parse(&cfg, no_command) == -1 && parse(&cfg, not_run) == -1);
    CHECK(parse(&cfg, bad_mem) == -1 && parse(&cfg, bad_cpu) == -1);

    char *isolation[] = {"mc", "run", "-i", "10.88.3.7", "-O", "-U", "/a:/b", "/bin/sh", NULL};
    CHECK(parse(&cfg, isolation) == 0);
    CHECK(strcmp(cfg.address, "10.88.3.7") == 0 && cfg.overlay && cfg.user_namespace);
    CHECK(strcmp(cfg.rootfs, "/a:/b") == 0);

    /* Addresses: inside 10.88.0.0/16, not the network, bridge, or broadcast. */
    CHECK(bridge_address_ok(0x0a580002) && bridge_address_ok(0x0a58fffe));
    CHECK(!bridge_address_ok(0x0a580000) && !bridge_address_ok(0x0a580001));
    CHECK(!bridge_address_ok(0x0a58ffff) && !bridge_address_ok(0x0a590002));
    char *bridge[] = {"mc", "run", "-i", "10.88.0.1", "/root", "/bin/sh", NULL};
    char *outside[] = {"mc", "run", "-i", "192.168.1.2", "/root", "/bin/sh", NULL};
    char *garbage[] = {"mc", "run", "-i", "10.88.0", "/root", "/bin/sh", NULL};
    char *both[] = {"mc", "run", "-n", "-i", "10.88.0.2", "/root", "/bin/sh", NULL};
    CHECK(parse(&cfg, bridge) == -1 && parse(&cfg, outside) == -1);
    CHECK(parse(&cfg, garbage) == -1 && parse(&cfg, both) == -1);

    printf("config tests passed\n");
    return 0;
}
