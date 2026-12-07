#include "container.h"

#include "cgroup.h"

#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHILD_STACK (1024 * 1024)

/* Everything the child needs; clone() copies the parent's memory, so the
 * child sees this as it was at the moment of the clone. */
typedef struct {
    const config_t *cfg;
    int go_fd;       /* read end: the parent writes one byte when ready */
    int go_write_fd; /* the parent's end, which the child must close */
    int error_fd;    /* write end: a message if setup fails (close-on-exec) */
} child_args_t;

/* Reports a setup failure to the parent and exits. The message includes
 * errno's description, since the parent cannot see the child's errno. */
static void child_fail(int fd, const char *what)
{
    char msg[256];
    int len = snprintf(msg, sizeof(msg), "%s: %s", what, strerror(errno));
    if (len > 0) {
        ssize_t n = write(fd, msg, (size_t)len < sizeof(msg) ? (size_t)len : sizeof(msg) - 1);
        (void)n;
    }
    _exit(127);
}

/* glibc has no wrapper for pivot_root. */
static int pivot_root(const char *new_root, const char *put_old)
{
    return (int)syscall(SYS_pivot_root, new_root, put_old);
}

/*
 * Makes rootfs the root of this mount namespace:
 *
 *   1. Mark every mount private, so nothing below propagates back to the
 *      host (systemd makes / shared by default).
 *   2. Bind-mount rootfs onto itself: pivot_root needs a mount point.
 *   3. pivot_root: rootfs becomes /, the old root moves to /.old_root.
 *   4. Unmount the old root and remove its mount point: from now on the
 *      host's files are unreachable.
 */
static void enter_rootfs(const char *rootfs, int err_fd)
{
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
        child_fail(err_fd, "making mounts private");
    }
    if (mount(rootfs, rootfs, NULL, MS_BIND | MS_REC, NULL) != 0) {
        child_fail(err_fd, "bind-mounting the root filesystem");
    }
    char old_root[4096];
    snprintf(old_root, sizeof(old_root), "%s/.old_root", rootfs);
    if (mkdir(old_root, 0700) != 0 && errno != EEXIST) {
        child_fail(err_fd, "creating .old_root");
    }
    if (pivot_root(rootfs, old_root) != 0) {
        child_fail(err_fd, "pivot_root");
    }
    if (chdir("/") != 0) {
        child_fail(err_fd, "chdir to the new root");
    }
    if (umount2("/.old_root", MNT_DETACH) != 0) {
        child_fail(err_fd, "unmounting the old root");
    }
    rmdir("/.old_root");
    /* A fresh /proc shows this PID namespace's processes only. */
    mkdir("/proc", 0555);
    if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0) {
        child_fail(err_fd, "mounting /proc");
    }
}

/* A new network namespace has one interface, lo, and it is down. */
static void bring_up_loopback(int err_fd)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        child_fail(err_fd, "socket for loopback");
    }
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "lo");
    if (ioctl(s, SIOCGIFFLAGS, &ifr) != 0) {
        child_fail(err_fd, "reading lo's flags");
    }
    ifr.ifr_flags |= IFF_UP;
    if (ioctl(s, SIOCSIFFLAGS, &ifr) != 0) {
        child_fail(err_fd, "bringing lo up");
    }
    close(s);
}

/* Runs in the new namespaces, as PID 1 of the new PID namespace. */
static int child_main(void *arg)
{
    const child_args_t *a = arg;
    const config_t *cfg = a->cfg;

    /* Wait until the parent has put us in the cgroup: the limits must
     * apply before the command starts, not some time after. */
    char go;
    close(a->go_write_fd); /* else the read below could never see EOF */
    if (read(a->go_fd, &go, 1) != 1) {
        child_fail(a->error_fd, "waiting for the parent");
    }
    close(a->go_fd);

    if (sethostname(cfg->hostname, strlen(cfg->hostname)) != 0) {
        child_fail(a->error_fd, "sethostname");
    }
    enter_rootfs(cfg->rootfs, a->error_fd);
    if (!cfg->share_network) {
        bring_up_loopback(a->error_fd);
    }
    execvp(cfg->argv[0], cfg->argv);
    /* Only reached if exec failed; the error pipe tells the parent why.
     * On success, close-on-exec closes it and the parent reads nothing. */
    child_fail(a->error_fd, cfg->argv[0]);
    return 127;
}

static int set_limits(const cgroup_t *cg, const config_t *cfg, char *err, size_t errlen)
{
    char value[64];
    if (cfg->memory_max) {
        snprintf(value, sizeof(value), "%llu", (unsigned long long)cfg->memory_max);
        if (cgroup_write(cg, "memory.max", value) != 0) {
            snprintf(err, errlen, "setting memory.max: %s", strerror(errno));
            return -1;
        }
        /* No swap: otherwise a process over memory.max is pushed to swap
         * instead of being stopped. The file exists only when the kernel
         * accounts swap, so this one is best effort. */
        cgroup_write(cg, "memory.swap.max", "0");
    }
    if (cfg->pids_max) {
        snprintf(value, sizeof(value), "%llu", (unsigned long long)cfg->pids_max);
        if (cgroup_write(cg, "pids.max", value) != 0) {
            snprintf(err, errlen, "setting pids.max: %s", strerror(errno));
            return -1;
        }
    }
    if (cfg->cpu_percent) {
        /* cpu.max is "quota period": run at most quota microseconds out of
         * every period. 50% of one CPU is "50000 100000". */
        snprintf(value, sizeof(value), "%u 100000", cfg->cpu_percent * 1000);
        if (cgroup_write(cg, "cpu.max", value) != 0) {
            snprintf(err, errlen, "setting cpu.max: %s", strerror(errno));
            return -1;
        }
    }
    return 0;
}

int container_run(const config_t *cfg, container_result_t *result)
{
    memset(result, 0, sizeof(*result));
    result->peak_bytes = -1;

    cgroup_t cg;
    char name[32];
    snprintf(name, sizeof(name), "mc-%d", (int)getpid());
    if (cgroup_create(&cg, cfg->cgroup_root, name) != 0) {
        snprintf(result->error,
                 sizeof(result->error),
                 "creating cgroup %s: %s",
                 cg.path,
                 strerror(errno));
        return -1;
    }
    if (set_limits(&cg, cfg, result->error, sizeof(result->error)) != 0) {
        cgroup_destroy(&cg);
        return -1;
    }

    int go[2];
    int errp[2];
    if (pipe2(go, O_CLOEXEC) != 0 || pipe2(errp, O_CLOEXEC) != 0) {
        snprintf(result->error, sizeof(result->error), "pipe: %s", strerror(errno));
        cgroup_destroy(&cg);
        return -1;
    }
    child_args_t args = {.cfg = cfg, .go_fd = go[0], .go_write_fd = go[1], .error_fd = errp[1]};

    /* The child runs on its own stack; clone() takes the top of it, since
     * stacks grow down on x86-64 and arm64. */
    char *stack = mmap(
        NULL, CHILD_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (stack == MAP_FAILED) {
        snprintf(result->error, sizeof(result->error), "mmap: %s", strerror(errno));
        cgroup_destroy(&cg);
        return -1;
    }
    int flags = CLONE_NEWUTS | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWIPC | SIGCHLD;
    if (!cfg->share_network) {
        flags |= CLONE_NEWNET;
    }
    pid_t pid = clone(child_main, stack + CHILD_STACK, flags, &args);
    if (pid < 0) {
        snprintf(
            result->error, sizeof(result->error), "clone: %s (are you root?)", strerror(errno));
        munmap(stack, CHILD_STACK);
        cgroup_destroy(&cg);
        return -1;
    }
    close(go[0]);
    close(errp[1]);

    /* Into the cgroup, then let the child go on. */
    int status = 0;
    if (cgroup_add_process(&cg, pid) != 0) {
        snprintf(result->error,
                 sizeof(result->error),
                 "adding the container to its cgroup: %s",
                 strerror(errno));
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        close(go[1]);
        close(errp[0]);
        munmap(stack, CHILD_STACK);
        cgroup_destroy(&cg);
        return -1;
    }
    ssize_t w = write(go[1], "g", 1);
    (void)w;
    close(go[1]);

    /* Either the exec closes the error pipe (EOF: success), or the child
     * writes why it failed. */
    char msg[256];
    ssize_t n = read(errp[0], msg, sizeof(msg) - 1);
    close(errp[0]);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    munmap(stack, CHILD_STACK);

    int rc = 0;
    if (n > 0) {
        msg[n] = '\0';
        snprintf(result->error, sizeof(result->error), "%s", msg);
        rc = -1;
    } else {
        result->exited = WIFEXITED(status);
        result->status = WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status);
        result->oom_kills = cgroup_read_key(&cg, "memory.events", "oom_kill");
        char peak[64];
        if (cgroup_read(&cg, "memory.peak", peak, sizeof(peak)) == 0) {
            result->peak_bytes = atoll(peak);
        }
    }
    /* When PID 1 of a PID namespace exits, the kernel kills everything
     * else in it, so the cgroup is empty and can be removed. */
    cgroup_destroy(&cg);
    return rc;
}
