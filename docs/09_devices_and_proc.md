# Devices and /proc

The previous parts gave the container its own view of the system. This part makes it hard for the command to break out of that view or harm the host. It is still not a guarantee: see the end of [Rootless Containers](./11_rootless_containers.md).

The first doors to close are files. Before `mount_proc_and_dev`, a container started as root could see every file under `/proc`, and its `/dev` was whatever the root filesystem had.

## A minimal /dev

The host's `/dev` holds disks (`/dev/sda`), physical memory (`/dev/mem`), the kernel log, and every terminal. A root process that can open `/dev/sda` can read and write the host's disk directly, below any filesystem permissions. So a container gets a fresh, nearly empty `/dev`: a small tmpfs with six device nodes that programs expect and that give nothing away:

```c
/* Character devices a program may expect; everything else in the host's
 * /dev (disks, memory, the kernel log) stays out of reach. */
static const char *const devices[] = {"null", "zero", "full", "random", "urandom", "tty"};
```

```c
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
```

A bind mount can mount a single file onto another file, not only a directory onto a directory. Each empty file on the tmpfs becomes the host's device node. This runs between `pivot_root` and the unmount of the old root, while `/.old_root/dev` is still there.

From CI:

```text
$ mc run rootfs /bin/probe ls /dev
tty
urandom
random
full
zero
null
```

Docker adds `/dev/pts` (for terminals), `/dev/shm` (a tmpfs for POSIX shared memory), `/dev/mqueue`, and symlinks such as `/dev/fd -> /proc/self/fd`. A shell run interactively would want `/dev/pts`, which needs a pseudo-terminal from the host; `mc` does not attach a terminal and leaves them out.

## Masked and read-only /proc

The container's `/proc` shows only its own processes, but much of `/proc` is not about processes. It describes and controls the whole machine. Two kinds of files need attention:

```c
/* /proc files that reveal or control the host: covered with /dev/null. */
static const char *const masked[] = {"/proc/kcore",
                                     "/proc/keys",
                                     "/proc/timer_list",
                                     "/proc/sysrq-trigger"};

/* /proc directories that can change the kernel's settings: read-only. */
static const char *const read_only[] = {"/proc/sys", "/proc/bus", "/proc/fs", "/proc/irq"};
```

- `/proc/kcore` is the host's physical memory in ELF core format. `/proc/sysrq-trigger` performs SysRq actions: writing `b` to it reboots the machine at once. `/proc/keys` lists keys from the kernel keyring. `/proc/timer_list` exposes timers of every process on the host. Each is *masked*: `/dev/null` is bind-mounted over it, so it reads as empty and swallows writes.
- `/proc/sys` holds the kernel's tunable settings (`sysctl`), such as `/proc/sys/kernel/hostname` or `/proc/sys/vm/overcommit_memory`. Many are global: a container that changes them changes the host. These directories are made read-only.

```c
    for (size_t i = 0; i < sizeof(masked) / sizeof(masked[0]); i++) {
        if (mount("/dev/null", masked[i], NULL, MS_BIND, NULL) != 0 && errno != ENOENT) {
            child_fail(err_fd, "masking a /proc file");
        }
    }
    /* A bind mount's flags can be changed only by remounting it, so a
     * read-only view of a directory is a bind mount onto itself, then a
     * remount with MS_RDONLY. */
```

```c
        unsigned long flags = MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC;
        if (mount(NULL, read_only[i], NULL, flags, NULL) != 0) {
            child_fail(err_fd, "making a /proc directory read-only");
        }
```

`mount(..., MS_BIND | MS_RDONLY)` in one call would ignore `MS_RDONLY`: a bind mount always starts with the flags of what it binds. The remount changes them afterwards. It repeats `MS_NOSUID`, `MS_NODEV`, and `MS_NOEXEC` because a remount sets the complete list of flags, and leaving them out would clear them.

`ENOENT` is ignored for both lists: not every kernel has every file, and a missing file needs no hiding.

From CI:

```text
$ mc run rootfs /bin/probe write /proc/sys/kernel/hostname x
cannot write /proc/sys/kernel/hostname: Read-only file system
```

The integration test also checks that `/proc/kcore` reads as empty. Docker's lists are a little longer: it also masks `/proc/acpi`, `/proc/scsi`, `/proc/latency_stats`, and a few others, makes `/proc/sysrq-trigger` read-only rather than masking it, and mounts `/sys` read-only (`mc` does not mount `/sys` at all).

## Why this is not enough

Masking files does not take away the power to undo it. A process running as root with every capability can `umount /proc/kcore`, mount the host's disk anew from a device node it creates with `mknod`, or load a kernel module. The masks hold only because the next chapter takes those powers away.
