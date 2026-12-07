# Layers and overlayfs

A container image is not one directory. It is a stack of *layers*, each a tar archive of the files that one build step added, changed, or deleted: a base system, then the packages installed on top, then the application. Many images share the same lower layers, and a runtime stores each layer once. When a container starts, the layers are stacked into one root filesystem, and the container may write to it without changing any layer, so the next container from the same image starts clean.

The kernel does the stacking with *overlayfs*. `mc -O` uses it.

## How overlayfs works

An overlay mount combines directories:

```text
          merged view (the container's /)
 +-----------------------------------------------+
 | /etc/release   /etc/extra   /bin/probe  ...   |
 +-----------------------------------------------+
        ^              ^              ^
 upper  |  (writable, starts empty)   |     writes and deletions go here
 -------+--------------+--------------+---
 lower 1               etc/extra      |     read-only, searched top first
 lower 2  etc/release                bin/probe
```

- **Lookup**: a name is looked up in the upper directory, then in each lower directory from the top. The first one that has it wins.
- **Reading** a file reads it from whichever layer it was found in, with no copying.
- **Writing** a file from a lower layer first *copies it up*: the whole file is copied to the upper directory, and the write goes to the copy. Lower layers are never modified.
- **Deleting** a file that exists in a lower layer creates a *whiteout* in the upper directory, a character device with number 0/0, which hides the name. A directory that is deleted and created again is marked *opaque*, so that nothing below it shows through.
- The **work directory** is scratch space that overlayfs uses to prepare a copy-up before moving it into place atomically. It must be empty and on the same filesystem as the upper directory.

The lower directories are given as one option, `lowerdir=top:...:bottom`. That is also how `mc -O` takes them: `ROOTFS` may be a colon-separated list, top first.

## The mount

```c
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
```

`scratch` is an empty directory the parent made with `mkdtemp`, such as `/tmp/mc-3fA9xQ`. The child mounts a tmpfs on it, and the upper and work directories go on that tmpfs. Three things follow from where that tmpfs is mounted:

- It is mounted inside the container's mount namespace, so the host never sees it. When the container's last process exits, the namespace goes away, the tmpfs with it, and everything the container wrote is discarded. The parent only has to remove the empty directory.
- The files the container writes live in memory, and tmpfs pages are charged to the memory cgroup of the process that wrote them. A container cannot use `-O` to get around `-m`.
- The upper directory may not itself be on an overlayfs. Inside Docker, `/tmp` is on Docker's own overlay, so an upper directory there would be refused. A tmpfs works everywhere.

Docker keeps the upper directory on disk instead, under `/var/lib/docker`, because a stopped container can be started again or committed as a new layer. `mc`'s containers are always thrown away, which keeps it simpler.

## Seeing it work

From CI: a container with `-O` writes to a file of the root filesystem, and the next container sees the original:

```text
$ mc run -O rootfs /bin/probe write /etc/release changed
wrote /etc/release
mc: container exited with status 0, peak memory 512 KiB
$ mc run rootfs /bin/probe cat /etc/release
minicontainer test root filesystem
```

The integration test also stacks two layers: a directory holding only `etc/extra` on top of the test root filesystem. `ls /etc` in the container shows both `extra` and `release`.

The overlay is a mount point, so in [the steps of the previous chapter](./03_the_root_filesystem.md) it replaces the bind mount, and `pivot_root` makes `scratch/merged` the root. Everything after that is the same for both kinds of root filesystem. Even the `.old_root` directory that `pivot_root` needs is created in the upper layer, so `-O` works with a root filesystem the user cannot write to, which matters for [rootless containers](./11_rootless_containers.md).
