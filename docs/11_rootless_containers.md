# Rootless Containers

Everything so far needs root: `clone` with `CLONE_NEWNS` or `CLONE_NEWPID` needs `CAP_SYS_ADMIN`, and so do the mounts. That is a problem twice over. Users must be trusted with root to run containers, and if a program ever escapes its container, it is root on the host.

A *user namespace* solves both. `mc -U` creates one, and an ordinary user can start a container:

```text
$ mc run -U rootfs /bin/probe uid                 (run as user nobody, 65534)
uid 0
$ mc run -U rootfs /bin/probe cat /proc/self/uid_map
         0      65534          1
```

Inside, the command is user 0. Outside, it is still `nobody`.

## User namespaces

A user namespace has its own user and group IDs, related to its parent's by a *map*. The line `0 65534 1` in `uid_map` reads: IDs starting at 0 inside correspond to IDs starting at 65534 outside, for a range of 1. So root inside is `nobody` outside, and no other ID inside exists.

Three rules make this safe:

1. **The process that creates a user namespace has every capability in it**, so it is root there. But a capability in a user namespace counts only for resources *owned* by that namespace.
2. **Every other namespace is owned by the user namespace that was current when it was created.** `clone` with `CLONE_NEWUSER` and other flags creates the user namespace first, so it owns the new UTS, PID, mount, IPC, and network namespaces:

   ```c
    if (cfg->user_namespace) {
        flags |= CLONE_NEWUSER; /* created first, so it owns the others */
    }
   ```

   Root in the container may therefore set the host name of its UTS namespace, mount in its mount namespace, and configure its network namespace, which is everything `mc`'s child does.
3. **Things that belong to the whole machine are owned by the first user namespace**, which no container is in. Loading a kernel module, setting the clock, creating a device node with `mknod`, or mounting a disk filesystem such as ext4 needs a capability *there*, and root in the container does not have it.

Files are where the map shows. The kernel stores host IDs on disk. A file the container's root creates is owned by `nobody` on the host, and a host file owned by an ID with no mapping, such as the real root, shows up inside the container as owned by the *overflow ID*, 65534, whatever its real owner.

## Writing the map

A new user namespace starts with no map, and until it gets one the child's IDs are unmapped and it can do almost nothing. The map is written by a process outside, in the parent namespace: `mc`, while the child waits on the go pipe. This is the first thing the parent does after the `clone`:

```c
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
```

An unprivileged process may write a map with one line that maps a single ID to its own effective ID, which is exactly what `mc` writes. Each map can be written only once.

`setgroups` comes first because of a subtle hole, fixed in Linux 3.19. Root in a user namespace may call `setgroups()` to drop supplementary groups. Suppose a file is mode `0705` and owned by group `blocked`: its permissions deny that group what they allow others. A user in `blocked` could create a user namespace, drop the group, and read the file. So before an unprivileged process may write `gid_map`, it must write `deny` to `setgroups`, and the namespace can then never call it.

Podman maps a whole range of IDs, so a container can have many users: the setuid helpers `newuidmap` and `newgidmap` write maps for ranges that the administrator assigned in `/etc/subuid` and `/etc/subgid`. `mc` maps one ID, which is enough for a container whose processes all run as root.

When root runs `mc -U`, the map is `0 0 1`: root inside is root outside. The namespaces are still owned by the new user namespace, so the container still cannot do anything that needs the first one's capabilities.

## What changes for the child

Nothing in `child_main` checks whether it is in a user namespace; every step works there. Two of them depend on rules that exist only because of user namespaces:

- **Mounting `/proc`**: the kernel lets a user namespace mount a new proc filesystem only if the mount namespace already has a proc mount that is fully visible, with nothing mounted over its files. Otherwise a container could get around the masks of the previous chapters by mounting a fresh `/proc`. That is why `mc` mounts `/proc` before it unmounts the old root: the host's `/proc` is still there, under `/.old_root/proc`.
- **Device nodes**: `mknod` needs `CAP_MKNOD` in the first user namespace. Bind-mounting the host's nodes works instead, which is why `mount_proc_and_dev` uses bind mounts in all cases.

Overlay mounts (since Linux 5.11), tmpfs, and bind mounts are all allowed in a user namespace, so `-O` works too. It is also the easy way to give a rootless container a root filesystem it can write to, since the user usually does not own the files of an unpacked image.

## What does not work rootless

- **Cgroup limits.** The cgroup tree under `/sys/fs/cgroup` belongs to root. Root can *delegate* a subtree by giving a user ownership of it (systemd does this for each logged-in user, under `user@UID.service`), and Podman puts rootless containers there. `mc` does not look for a delegated cgroup, and refuses `-m`, `-p`, and `-c` with `-U` unless it runs as root:

  ```c
    bool use_cgroup = !cfg->user_namespace || geteuid() == 0;
    if (!use_cgroup && (cfg->memory_max || cfg->pids_max || cfg->cpu_percent)) {
  ```

- **`-i`.** Creating the veth pair and attaching it to the bridge happens in the host's network namespace and needs `CAP_NET_ADMIN` there. Rootless runtimes use a user-mode network stack instead (`slirp4netns`, or `pasta`): a program outside the container that turns the container's packets into ordinary sockets on the host.

## A cost

User namespaces let any user reach kernel code that was once only for root: the mount code, netfilter, many filesystems. Bugs there have become local privilege escalations. That is why some distributions restrict them. Ubuntu 24.04 lets an unprivileged process create a user namespace only under an AppArmor profile that allows it, unless the sysctl `kernel.apparmor_restrict_unprivileged_userns` is 0. The integration test sets it to 0 for its rootless tests and restores it afterwards.

## Not a guarantee

With every chapter of this part, `mc`'s container is close to a default Docker container: its own namespaces, a minimal `/dev`, masked `/proc` files, Docker's capabilities, and a seccomp filter (shorter than Docker's). With `-U`, an escape lands as an unprivileged user. It still shares the host's kernel, and a kernel bug reachable through an allowed system call is a way out. Stronger isolation means a smaller kernel surface (a strict allowlist of system calls, as in gVisor's design) or a separate kernel in a virtual machine (Kata Containers, Firecracker).
