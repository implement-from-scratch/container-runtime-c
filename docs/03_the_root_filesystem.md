# The Root Filesystem

A container's files come from a directory on the host: the *root filesystem*. Docker builds it by unpacking image layers and stacking them with overlayfs; `mc` takes any directory. The test suite's is four directories and one static binary:

```text
build/rootfs/
  bin/probe        statically linked, so no libraries are needed
  etc/release
  proc/            empty: /proc is mounted here
  tmp/
```

The goal of this chapter is that the command in the container sees that directory as `/` and cannot reach any other file on the host.

## Why not chroot

`chroot(dir)` changes the directory that `/` resolves to for the calling process. It is the old way to do this and it is not enough:

- It changes one process's root, nothing else. The host's filesystem is still mounted in the same place, so anything that holds a file descriptor or working directory outside the new root can walk out of it.
- A root process can escape a chroot on purpose: chroot again into a subdirectory without changing into it, and its working directory is now outside its root, where `..` leads up to the real one.

`pivot_root(new_root, put_old)` works on mounts instead. In the calling process's mount namespace, it makes `new_root` the root mount and moves the old root mount to `put_old`. After that the old root can be unmounted, and then the host's files are not mounted anywhere in the namespace. There is nothing left to escape to.

## The steps

```c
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
```

### 1. Make every mount private

```c
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
        child_fail(err_fd, "making mounts private");
    }
```

A new mount namespace starts with a copy of its parent's mount table. Mounts have a *propagation type*, and on systemd systems `/` and everything under it is *shared*: a mount or unmount under a shared mount is repeated in every mount that is its peer, including the copies in other namespaces. Without this step, the bind mount and unmount below would show up on the host.

`MS_PRIVATE` with `MS_REC` turns propagation off for every mount in the new namespace. It is also a requirement of `pivot_root`, which fails with `EINVAL` if the parent mount of the new root, or of the current root, is shared.

### 2. Bind-mount the root filesystem onto itself

```c
    if (mount(rootfs, rootfs, NULL, MS_BIND | MS_REC, NULL) != 0) {
        child_fail(err_fd, "bind-mounting the root filesystem");
    }
```

`pivot_root` requires `new_root` to be a mount point, and `build/rootfs` is just a directory on the same filesystem as everything else. A bind mount of a directory onto itself makes it a mount point without changing what is in it. This is also the first step to fail when the root filesystem does not exist, so the integration test checks that `mc run /nonexistent-rootfs ...` reports "bind-mounting".

### 3. pivot_root

```c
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
```

`put_old` must be a directory at or below `new_root`, so `mc` creates `.old_root` inside the root filesystem. glibc has no wrapper for `pivot_root`, so `mc` calls it through `syscall`:

```c
/* glibc has no wrapper for pivot_root. */
static int pivot_root(const char *new_root, const char *put_old)
{
    return (int)syscall(SYS_pivot_root, new_root, put_old);
}
```

The child's working directory is still the one `mc` was started in, somewhere inside the old root. `pivot_root` moves a process's root and working directory only if they were exactly the old root directory, so the `chdir("/")` that follows is needed.

The mount table of the namespace, before and after:

```text
before                                 after pivot_root
/            (host's root)             /            build/rootfs (bind mount)
...                                    /.old_root   (host's root)
/home/.../build/rootfs  (bind mount)   /.old_root/...
```

### 4. Unmount the old root

```c
    if (umount2("/.old_root", MNT_DETACH) != 0) {
        child_fail(err_fd, "unmounting the old root");
    }
    rmdir("/.old_root");
```

`MNT_DETACH` (a lazy unmount) removes the mount from the namespace at once even though it is busy: the host's root has other mounts below it, and this process may still have open files from it. The mount is really released once nothing uses it. Since the mounts are private, this unmount does not touch the host.

## /proc

```c
    /* A fresh /proc shows this PID namespace's processes only. */
    mkdir("/proc", 0555);
    if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0) {
        child_fail(err_fd, "mounting /proc");
    }
```

A proc filesystem shows the processes of the PID namespace of whoever mounted it. Tools such as `ps` read `/proc`, so a container needs its own, mounted from inside its PID namespace. In CI, the numeric entries of the container's `/proc` are exactly one:

```text
$ mc run rootfs /bin/probe ls /proc
...
kcore
...
sysrq-trigger
...
self
thread-self
1
```

## What a real runtime does as well

The same listing shows why `mc` is not a security boundary. `/proc/kcore` (the host's physical memory) and `/proc/sysrq-trigger` (which can reboot the host) are right there, and the command runs as the host's real root with every capability. Runtimes such as runc also:

- mount a small tmpfs on `/dev` with only harmless devices (`null`, `zero`, `random`, `urandom`, `tty`), and mount `/sys` read-only;
- hide dangerous `/proc` files by bind-mounting `/dev/null` over them, and make `/proc/sys` read-only;
- drop most capabilities, so root in the container cannot load kernel modules or change the clock;
- install a seccomp filter that blocks rarely needed system calls;
- often run in a user namespace, so root in the container is an unprivileged user on the host.

Each is a few more system calls in the child before the `exec`, and none changes the structure built here.
