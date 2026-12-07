# Control Groups

Namespaces limit what a process can see, but not how much it can use. A process in its own namespaces can still allocate all the host's memory, fork until the process table is full, or keep every CPU busy. Control groups (cgroups) limit that.

A cgroup is a set of processes with limits and counters attached. Children start in their parent's cgroup, so whatever a container's first process starts stays under the same limits.

## The interface is a filesystem

There are no system calls for cgroups. The kernel shows them as a filesystem, mounted on nearly every modern distribution at `/sys/fs/cgroup`. This guide uses version 2, the *unified hierarchy*, which is the default on current distributions (Ubuntu since 21.10, Fedora since 31, Debian since 11). Version 1 had a separate tree per controller and is not covered.

- A cgroup is a directory. `mkdir` creates one; `rmdir` removes one that has no processes and no child cgroups.
- The files in it are the kernel's interface. Reading one gives a counter or a setting; writing one changes a setting.
- Writing a PID to `cgroup.procs` moves that process into the cgroup.

The header describes the tree `mc` builds:

```c
/*
 * Control groups, version 2. A cgroup is a directory under the cgroup file
 * system (usually /sys/fs/cgroup). Writing a number to one of its files
 * sets a limit for every process in it, and writing a process ID to its
 * cgroup.procs file moves that process in.
 *
 *   /sys/fs/cgroup/
 *     cgroup.subtree_control      "+memory +pids +cpu": let children use them
 *     minicontainer/
 *       cgroup.subtree_control
 *       mc-1234/                  one per container
 *         cgroup.procs            the container's processes
 *         memory.max              bytes
 *         pids.max                processes
 *         cpu.max                 "quota period" in microseconds
 *         memory.events           "oom_kill N" and other counters
 */
```

Each container gets a cgroup named after the PID of the `mc` that started it, under a `minicontainer` cgroup shared by all of them.

## Reading and writing

So the cgroup code is mostly file I/O. Writing uses `open`, `write`, and `close` rather than stdio, because the error from the kernel arrives on the `write` (for example `EINVAL` for a bad value, or `EBUSY`), and stdio could hold the data in a buffer until `fclose`:

```c
static int write_file(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return -1;
    }
    size_t len = strlen(value);
    ssize_t n = write(fd, value, len);
    int saved = errno;
    close(fd);
    errno = saved;
    return n == (ssize_t)len ? 0 : -1;
}
```

`O_CREAT` does nothing on a real cgroup, where the files always exist and cannot be created. It is there for the unit tests, which run the same code against an ordinary temporary directory.

Some files hold several counters as `key value` lines. `memory.events` looks like this (the numbers here are only an illustration):

```text
low 0
high 0
max 3
oom 1
oom_kill 1
oom_group_kill 0
```

`cgroup_read_key` returns the number after a given key:

```c
    size_t klen = strlen(key);
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (strncmp(line, key, klen) == 0 && line[klen] == ' ') {
            long long v = -1;
            sscanf(line + klen + 1, "%lld", &v);
            return v;
        }
    }
    return -1;
```

The check for a space after the key keeps `oom` from matching the line `oom_kill 1`.

## Controllers

The limits come from *controllers*: `memory`, `pids`, `cpu`, `io`, and a few more. A controller is not active in a cgroup just because the kernel has it. Two files decide:

- `cgroup.controllers` lists the controllers a cgroup *may* use, which are the ones its parent has enabled for its children.
- `cgroup.subtree_control` lists the controllers it enables for *its* children. Writing `+memory` to it turns one on.

So for `mc-1234` to have a `memory.max` file, the memory controller has to be enabled in `/sys/fs/cgroup/cgroup.subtree_control` and then in `minicontainer/cgroup.subtree_control`. `cgroup_create` does both on its way down:

```c
int cgroup_create(cgroup_t *cg, const char *root, const char *name)
{
    char parent[512];
    if (snprintf(parent, sizeof(parent), "%s/minicontainer", root) >= (int)sizeof(parent) ||
        snprintf(cg->path, sizeof(cg->path), "%s/%s", parent, name) >= (int)sizeof(cg->path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    enable_controllers(root);
    if (make_dir(parent) != 0) {
        return -1;
    }
    enable_controllers(parent);
    return make_dir(cg->path);
}
```

`enable_controllers` asks only for controllers the cgroup has, and ignores errors. A controller that is already enabled is harmless to enable again, and a missing one shows up later, as an error when `mc` writes the limit that needs it:

```c
    const char *wanted[] = {"memory", "pids", "cpu"};
    for (size_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
        if (strstr(available, wanted[i]) != NULL) {
            char cmd[16];
            snprintf(cmd, sizeof(cmd), "+%s", wanted[i]);
            write_file(path, cmd);
        }
    }
```

## The no-internal-processes rule

Why the extra `minicontainer` level instead of putting `mc-1234` straight under the root? Because of a rule of cgroup v2: a cgroup other than the root may enable controllers for its children only if it has no processes of its own. Processes live in the leaves; the cgroups above them only divide resources.

The root cgroup is exempt, so on a normal host `mc` could do without `minicontainer`. Grouping the containers still keeps them in one place, and it keeps `mc` from depending on that exemption. It matters in one place, the test suite: inside a Docker container, `/sys/fs/cgroup` is the Docker container's own cgroup, which is not the real root and already holds processes. [Testing](./13_testing.md) shows how the tests handle that.

## Removing a cgroup

```c
    return rmdir(cg->path);
```

`rmdir` removes a cgroup even though it seems to contain files, since they are not real files. It fails with `EBUSY` while a process is still in the cgroup, which is why `mc` removes it only after the container's first process has exited (see [Starting and Reporting](./12_starting_and_reporting.md)). The integration test ends by checking that no `mc-*` cgroups were left behind.
