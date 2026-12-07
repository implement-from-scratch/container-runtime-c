/* mc: runs a command in a container: its own namespaces, root filesystem,
 * and cgroup limits. Needs root. */
#include "container.h"

#include <signal.h>
#include <stdio.h>
#include <string.h>

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s run [-h HOSTNAME] [-m MEMORY] [-p PIDS] [-c CPU%%] [-n | -i ADDR] [-O] [-U] "
            "ROOTFS COMMAND "
            "[ARGS...]\n"
            "  -h  host name inside the container (default \"container\")\n"
            "  -m  memory limit, such as 64M (no swap)\n"
            "  -p  maximum number of processes\n"
            "  -c  CPU limit in percent of one CPU\n"
            "  -n  share the host's network instead of a private, empty one\n"
            "  -i  connect to the mc0 bridge with this address (10.88.x.y)\n"
            "  -O  treat ROOTFS as read-only layers (top:...:bottom); discard writes\n"
            "  -U  run in a user namespace: no root needed, no cgroup limits\n",
            prog);
}

int main(int argc, char *argv[])
{
    config_t cfg;
    char err[256];
    if (config_parse(&cfg, argc, argv, err, sizeof(err)) != 0) {
        fprintf(stderr, "mc: %s\n", err);
        usage(argv[0]);
        return 125;
    }
    container_result_t r;
    fflush(stdout);
    if (container_run(&cfg, &r) != 0) {
        fprintf(stderr, "mc: cannot start the container: %s\n", r.error);
        return 125;
    }
    if (r.exited) {
        fprintf(stderr, "mc: container exited with status %d", r.status);
    } else {
        fprintf(stderr, "mc: container killed by signal %d (%s)", r.status, strsignal(r.status));
    }
    if (r.oom_kills > 0) {
        fprintf(stderr, ", %lld out-of-memory kill%s", r.oom_kills, r.oom_kills == 1 ? "" : "s");
    }
    if (r.peak_bytes >= 0) {
        fprintf(stderr, ", peak memory %lld KiB", r.peak_bytes / 1024);
    }
    fputc('\n', stderr);
    /* Exit as the container did, like docker run: 128 + signal if killed. */
    return r.exited ? r.status : 128 + r.status;
}
