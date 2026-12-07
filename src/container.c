#include "container.h"

#include "cgroup.h"
#include "netlink.h"
#include "security.h"

#include <arpa/inet.h>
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
    int go_fd;           /* read end: the parent writes one byte when ready */
    int go_write_fd;     /* the parent's end, which the child must close */
    int error_fd;        /* write end: a message if setup fails (close-on-exec) */
    const char *scratch; /* -O: an empty directory for the upper layer */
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
 * -O: the root filesystem is an overlay. rootfs is a list of read-only
 * layers ("top:...:bottom"); writes go to an upper layer on a tmpfs that is
 * mounted in this mount namespace only, so they vanish with the container.
 * Stores the overlay's mount point in root.
 */
static void
mount_overlay(const char *lower, const char *scratch, char *root, size_t len, int err_fd)
{
    if (mount("tmpfs", scratch, "tmpfs", 0, "mode=0755") != 0) {
        child_fail(err_fd, "mounting a tmpfs for the upper layer");
    }
    char upper[128];
    char work[128];
    snprintf(upper, sizeof(upper), "%s/upper", scratch);
    snprintf(work, sizeof(work), "%s/work", scratch);
    snprintf(root, len, "%s/merged", scratch);
    if (mkdir(upper, 0755) != 0 || mkdir(work, 0755) != 0 || mkdir(root, 0755) != 0) {
        child_fail(err_fd, "creating the overlay's directories");
    }
    char options[8192];
    int n = snprintf(
        options, sizeof(options), "lowerdir=%s,upperdir=%s,workdir=%s", lower, upper, work);
    if (n < 0 || (size_t)n >= sizeof(options)) {
        errno = ENAMETOOLONG;
        child_fail(err_fd, "overlay options");
    }
    if (mount("overlay", root, "overlay", 0, options) != 0) {
        child_fail(err_fd, "mounting the overlay");
    }
}

/* Character devices a program may expect; everything else in the host's
 * /dev (disks, memory, the kernel log) stays out of reach. */
static const char *const devices[] = {"null", "zero", "full", "random", "urandom", "tty"};

/* /proc files that reveal or control the host: covered with /dev/null. */
static const char *const masked[] = {"/proc/kcore",
                                     "/proc/keys",
                                     "/proc/timer_list",
                                     "/proc/sysrq-trigger"};

/* /proc directories that can change the kernel's settings: read-only. */
static const char *const read_only[] = {"/proc/sys", "/proc/bus", "/proc/fs", "/proc/irq"};

/*
 * Mounts /proc and a minimal /dev. Runs after pivot_root but before the old
 * root is unmounted, since the device nodes are bind-mounted from it.
 */
static void mount_proc_and_dev(int err_fd)
{
    /* A fresh /proc shows this PID namespace's processes only. */
    mkdir("/proc", 0555);
    if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0) {
        child_fail(err_fd, "mounting /proc");
    }
    mkdir("/dev", 0755);
    if (mount("tmpfs", "/dev", "tmpfs", MS_NOSUID | MS_STRICTATIME, "mode=0755,size=64k") != 0) {
        child_fail(err_fd, "mounting /dev");
    }
    /* Bind-mount each device node from the host's /dev onto an empty file.
     * Creating the nodes with mknod would also work as root, but not in a
     * user namespace. */
    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++) {
        char from[64];
        char to[64];
        snprintf(from, sizeof(from), "/.old_root/dev/%s", devices[i]);
        snprintf(to, sizeof(to), "/dev/%s", devices[i]);
        int fd = open(to, O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
        if (fd < 0) {
            child_fail(err_fd, "creating a device file");
        }
        close(fd);
        if (mount(from, to, NULL, MS_BIND, NULL) != 0) {
            if (errno != ENOENT) {
                child_fail(err_fd, "bind-mounting a device");
            }
            unlink(to); /* the host has no such device */
        }
    }
    for (size_t i = 0; i < sizeof(masked) / sizeof(masked[0]); i++) {
        if (mount("/dev/null", masked[i], NULL, MS_BIND, NULL) != 0 && errno != ENOENT) {
            child_fail(err_fd, "masking a /proc file");
        }
    }
    /* A bind mount's flags can be changed only by remounting it, so a
     * read-only view of a directory is a bind mount onto itself, then a
     * remount with MS_RDONLY. */
    for (size_t i = 0; i < sizeof(read_only) / sizeof(read_only[0]); i++) {
        if (mount(read_only[i], read_only[i], NULL, MS_BIND | MS_REC, NULL) != 0) {
            if (errno == ENOENT) {
                continue;
            }
            child_fail(err_fd, "bind-mounting a /proc directory");
        }
        unsigned long flags = MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC;
        if (mount(NULL, read_only[i], NULL, flags, NULL) != 0) {
            child_fail(err_fd, "making a /proc directory read-only");
        }
    }
}

/*
 * Makes rootfs the root of this mount namespace:
 *
 *   1. Mark every mount private, so nothing below propagates back to the
 *      host (systemd makes / shared by default).
 *   2. Bind-mount rootfs onto itself: pivot_root needs a mount point.
 *      (With -O, the overlay is already one.)
 *   3. pivot_root: rootfs becomes /, the old root moves to /.old_root.
 *   4. Mount /proc and /dev, taking device nodes from the old root.
 *   5. Unmount the old root and remove its mount point: from now on the
 *      host's files are unreachable.
 */
static void enter_rootfs(const config_t *cfg, const char *scratch, int err_fd)
{
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
        child_fail(err_fd, "making mounts private");
    }
    char root[4096];
    if (cfg->overlay) {
        mount_overlay(cfg->rootfs, scratch, root, sizeof(root), err_fd);
    } else {
        snprintf(root, sizeof(root), "%s", cfg->rootfs);
        if (mount(root, root, NULL, MS_BIND | MS_REC, NULL) != 0) {
            child_fail(err_fd, "bind-mounting the root filesystem");
        }
    }
    char old_root[4200];
    snprintf(old_root, sizeof(old_root), "%s/.old_root", root);
    if (mkdir(old_root, 0700) != 0 && errno != EEXIST) {
        child_fail(err_fd, "creating .old_root");
    }
    if (pivot_root(root, old_root) != 0) {
        child_fail(err_fd, "pivot_root");
    }
    if (chdir("/") != 0) {
        child_fail(err_fd, "chdir to the new root");
    }
    mount_proc_and_dev(err_fd);
    if (umount2("/.old_root", MNT_DETACH) != 0) {
        child_fail(err_fd, "unmounting the old root");
    }
    rmdir("/.old_root");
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

/* -i: the parent has created eth0 in this namespace; give it an address
 * and a default route through the bridge. */
static void configure_eth0(const char *address, int err_fd)
{
    struct in_addr in;
    inet_pton(AF_INET, address, &in); /* checked by config_parse */
    if (net_add_address("eth0", ntohl(in.s_addr), BRIDGE_PREFIX) != 0) {
        child_fail(err_fd, "adding eth0's address");
    }
    if (net_link_up("eth0") != 0) {
        child_fail(err_fd, "bringing eth0 up");
    }
    if (net_add_default_route(BRIDGE_ADDRESS) != 0) {
        child_fail(err_fd, "adding the default route");
    }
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
    enter_rootfs(cfg, a->scratch, a->error_fd);
    if (!cfg->share_network) {
        bring_up_loopback(a->error_fd);
        if (cfg->address) {
            configure_eth0(cfg->address, a->error_fd);
        }
    }
    /* Last, since the steps above need the privileges these take away. */
    if (security_drop_capabilities() != 0) {
        child_fail(a->error_fd, "dropping capabilities");
    }
    if (security_install_seccomp() != 0) {
        child_fail(a->error_fd, "installing the seccomp filter");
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

/* Writes text to /proc/PID/file. */
static int write_proc(pid_t pid, const char *file, const char *text)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/%s", (int)pid, file);
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    ssize_t n = write(fd, text, strlen(text));
    int saved = errno;
    close(fd);
    errno = saved;
    return n == (ssize_t)strlen(text) ? 0 : -1;
}

/*
 * -U: map root (0) in the child's user namespace to the caller's user and
 * group. An unprivileged process may map only its own IDs, one each, and
 * must first give up setgroups(), or it could drop a group that was
 * keeping it out of a file.
 */
static int map_ids(pid_t pid, char *err, size_t errlen)
{
    char map[64];
    if (write_proc(pid, "setgroups", "deny") != 0) {
        snprintf(err, errlen, "writing setgroups: %s", strerror(errno));
        return -1;
    }
    snprintf(map, sizeof(map), "0 %d 1\n", (int)geteuid());
    if (write_proc(pid, "uid_map", map) != 0) {
        snprintf(err, errlen, "writing uid_map: %s", strerror(errno));
        return -1;
    }
    snprintf(map, sizeof(map), "0 %d 1\n", (int)getegid());
    if (write_proc(pid, "gid_map", map) != 0) {
        snprintf(err, errlen, "writing gid_map: %s", strerror(errno));
        return -1;
    }
    return 0;
}

/*
 * -i: connect the child's network namespace to the mc0 bridge:
 *
 *   host:  mc0 (bridge, 10.88.0.1/16) <-- mcvPID ==veth== eth0  :container
 *
 * The bridge is created by the first container and then shared. The
 * container's end is created directly in its namespace; the child gives it
 * an address. When the namespace goes, the kernel deletes both ends.
 */
static int connect_to_bridge(pid_t pid, char *err, size_t errlen)
{
    char host_end[IFNAMSIZ];
    snprintf(host_end, sizeof(host_end), "mcv%d", (int)pid);
    const char *step = "creating the bridge";
    if (net_create_bridge(BRIDGE_NAME) != 0 && errno != EEXIST) {
        goto fail;
    }
    step = "adding the bridge's address";
    if (net_add_address(BRIDGE_NAME, BRIDGE_ADDRESS, BRIDGE_PREFIX) != 0 && errno != EEXIST) {
        goto fail;
    }
    step = "bringing the bridge up";
    if (net_link_up(BRIDGE_NAME) != 0) {
        goto fail;
    }
    step = "creating the veth pair";
    if (net_create_veth(host_end, "eth0", pid) != 0) {
        goto fail;
    }
    step = "attaching the veth to the bridge";
    if (net_set_master(host_end, BRIDGE_NAME) != 0) {
        goto fail;
    }
    step = "bringing the veth up";
    if (net_link_up(host_end) == 0) {
        return 0;
    }
fail:
    snprintf(err, errlen, "%s: %s", step, strerror(errno));
    return -1;
}

int container_run(const config_t *cfg, container_result_t *result)
{
    memset(result, 0, sizeof(*result));
    result->peak_bytes = -1;
    result->oom_kills = -1;

    /* Only root can create cgroups (unless a cgroup has been delegated to
     * the user, which mc does not look for). */
    bool use_cgroup = !cfg->user_namespace || geteuid() == 0;
    if (!use_cgroup && (cfg->memory_max || cfg->pids_max || cfg->cpu_percent)) {
        snprintf(result->error,
                 sizeof(result->error),
                 "memory, process, and CPU limits need root: they are set through cgroups");
        return -1;
    }
    cgroup_t cg = {.path = ""};
    if (use_cgroup) {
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
    }
    char scratch[] = "/tmp/mc-XXXXXX";
    if (cfg->overlay && mkdtemp(scratch) == NULL) {
        snprintf(result->error, sizeof(result->error), "mkdtemp: %s", strerror(errno));
        goto cleanup_cgroup;
    }

    int go[2];
    int errp[2];
    if (pipe2(go, O_CLOEXEC) != 0 || pipe2(errp, O_CLOEXEC) != 0) {
        snprintf(result->error, sizeof(result->error), "pipe: %s", strerror(errno));
        goto cleanup_scratch;
    }
    child_args_t args = {
        .cfg = cfg, .go_fd = go[0], .go_write_fd = go[1], .error_fd = errp[1], .scratch = scratch};

    /* The child runs on its own stack; clone() takes the top of it, since
     * stacks grow down on x86-64 and arm64. */
    char *stack = mmap(
        NULL, CHILD_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (stack == MAP_FAILED) {
        snprintf(result->error, sizeof(result->error), "mmap: %s", strerror(errno));
        goto cleanup_scratch;
    }
    int flags = CLONE_NEWUTS | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWIPC | SIGCHLD;
    if (!cfg->share_network) {
        flags |= CLONE_NEWNET;
    }
    if (cfg->user_namespace) {
        flags |= CLONE_NEWUSER; /* created first, so it owns the others */
    }
    pid_t pid = clone(child_main, stack + CHILD_STACK, flags, &args);
    if (pid < 0) {
        snprintf(
            result->error, sizeof(result->error), "clone: %s (are you root?)", strerror(errno));
        munmap(stack, CHILD_STACK);
        goto cleanup_scratch;
    }
    close(go[0]);
    close(errp[1]);

    /* Set the child up from outside while it waits, then let it go on. */
    int status = 0;
    int setup = 0;
    if (cfg->user_namespace) {
        setup = map_ids(pid, result->error, sizeof(result->error));
    }
    if (setup == 0 && use_cgroup && cgroup_add_process(&cg, pid) != 0) {
        snprintf(result->error,
                 sizeof(result->error),
                 "adding the container to its cgroup: %s",
                 strerror(errno));
        setup = -1;
    }
    if (setup == 0 && cfg->address) {
        setup = connect_to_bridge(pid, result->error, sizeof(result->error));
    }
    if (setup != 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        close(go[1]);
        close(errp[0]);
        munmap(stack, CHILD_STACK);
        goto cleanup_scratch;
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
        if (use_cgroup) {
            result->oom_kills = cgroup_read_key(&cg, "memory.events", "oom_kill");
            char peak[64];
            if (cgroup_read(&cg, "memory.peak", peak, sizeof(peak)) == 0) {
                result->peak_bytes = atoll(peak);
            }
        }
    }
    /* When PID 1 of a PID namespace exits, the kernel kills everything
     * else in it, so the cgroup is empty and can be removed. The tmpfs of
     * -O was mounted in the container's mount namespace, which is gone, so
     * the scratch directory is empty again. */
    if (cfg->overlay) {
        rmdir(scratch);
    }
    if (use_cgroup) {
        cgroup_destroy(&cg);
    }
    return rc;

cleanup_scratch:
    if (cfg->overlay) {
        rmdir(scratch);
    }
cleanup_cgroup:
    if (use_cgroup) {
        cgroup_destroy(&cg);
    }
    return -1;
}
