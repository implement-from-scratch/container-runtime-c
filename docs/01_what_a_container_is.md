# What a Container Is

A container is not a thing the Linux kernel knows about. There is no `container` system call and no container object in the kernel. A container is an ordinary process that has been given three things:

1. **Namespaces**: its own view of some global resource. In a new PID namespace the process is PID 1 and sees no other processes; in a new mount namespace it has its own mount table; in a new UTS namespace it has its own host name.
2. **A root filesystem**: a directory that the process sees as `/`, with the host's files out of reach.
3. **Control groups (cgroups)**: limits on what the process and its children may use: memory, number of processes, CPU time.

Namespaces decide what a process can *see*. Cgroups decide how much it can *use*. The root filesystem decides which *programs and files* it has. Docker, Podman, and containerd add images, layered filesystems, networking, and a daemon on top, but each of them ends up making the same few system calls this guide makes.

## The program

This guide builds `mc` (mini container), which runs one command in a container and waits for it:

```text
mc run [-h HOSTNAME] [-m MEMORY] [-p PIDS] [-c CPU%] [-n | -i ADDR] [-O] [-U] ROOTFS COMMAND [ARGS...]
```

Here it is in the test suite, running a small program called `probe` that prints facts about the world it can see. These lines are from a CI run on an Ubuntu runner:

```text
$ mc run -h box rootfs /bin/probe hostname
box
mc: container exited with status 0, peak memory 256 KiB
$ mc run rootfs /bin/probe pid
pid 1 ppid 0
mc: container exited with status 0, peak memory 276 KiB
$ mc run rootfs /bin/probe ls /
tmp
bin
proc
dev
etc
mc: container exited with status 0, peak memory 256 KiB
$ mc run rootfs /bin/probe try mount
mount: Operation not permitted
mc: container exited with status 0, peak memory 256 KiB
$ mc run -m 32M rootfs /bin/probe alloc 200
allocated 16 MiB
mc: container killed by signal 9 (Killed), 1 out-of-memory kill, peak memory 32768 KiB
```

The command has its own host name, believes it is the first process on the machine, sees only the five directories of its root filesystem, may not mount anything even though it runs as root, and is killed when it tries to use more than 32 MiB.

## What it takes

`mc` is about 1,400 lines of C in six files:

| File | What it does |
|------|--------------|
| `src/config.c` | Parses the command line |
| `src/cgroup.c` | Creates a cgroup, writes its limits, reads its counters, removes it |
| `src/container.c` | Clones the child into new namespaces, sets up its root filesystem, `/dev`, and network, runs the command |
| `src/netlink.c` | Creates a bridge and veth pairs and sets addresses and routes, as `ip` does |
| `src/security.c` | Drops capabilities and installs a seccomp filter |
| `src/main.c` | Prints how the container ended and exits with a matching status |

By default it needs root: creating namespaces other than user namespaces needs `CAP_SYS_ADMIN`, and so does writing to the cgroup tree. With `-U` it first creates a user namespace, in which an unprivileged user is root, and everything else from inside it ([Rootless Containers](./11_rootless_containers.md)).

## The command line

`config_parse` fills a `config_t`:

```c
typedef struct {
    const char *rootfs;      /* directory that becomes the container's / */
    char **argv;             /* command to run inside, argv[0] first */
    const char *hostname;    /* the container's own host name */
    uint64_t memory_max;     /* bytes; 0 = no limit */
    uint64_t pids_max;       /* processes and threads; 0 = no limit */
    unsigned cpu_percent;    /* share of one CPU, 1-100 per CPU; 0 = no limit */
    bool share_network;      /* keep the host's network instead of a private one */
    const char *address;     /* -i: the container's IPv4 address on the mc0 bridge */
    bool overlay;            /* -O: rootfs is read-only layers; writes go to a tmpfs */
    bool user_namespace;     /* -U: root in the container is the caller on the host */
    const char *cgroup_root; /* where cgroup v2 is mounted (tests point it elsewhere) */
} config_t;
```

The only detail worth a note is the `+` at the start of the `getopt` option string:

```c
    /* "+" stops option parsing at the first non-option, so the container's
     * own command line ("ls -l") is left alone. */
    optind = 2;
    int opt;
    while ((opt = getopt(argc, argv, "+h:m:p:c:ni:OU")) != -1) {
```

GNU `getopt` normally permutes `argv`, moving every option to the front, so in `mc run rootfs ls -l` it would take `-l` as an option of `mc`. The `+` makes it stop at the first argument that is not an option, the root filesystem; everything after that belongs to the container. `cgroup_root` is not settable from the command line. It exists so the unit tests can point the cgroup code at a temporary directory.

## The order of things

`container_run` in `src/container.c` does five steps. The next chapters take them one at a time:

1. Create a cgroup and write the limits into it ([Control Groups](./07_control_groups.md), [Memory, Processes, and CPU](./08_memory_processes_and_cpu.md)).
2. `clone()` a child into new namespaces ([Namespaces and clone](./02_namespaces_and_clone.md)).
3. From outside, while the child waits: map its user IDs ([Rootless Containers](./11_rootless_containers.md)), move it into the cgroup, connect it to the bridge ([A Bridge and a veth Pair](./06_a_bridge_and_a_veth_pair.md)), then tell it to go on ([Starting and Reporting](./12_starting_and_reporting.md)).
4. In the child: set the host name; switch to the new root filesystem ([The Root Filesystem](./03_the_root_filesystem.md), [Layers and overlayfs](./04_layers_and_overlayfs.md)); mount `/proc` and `/dev` ([Devices and /proc](./09_devices_and_proc.md)); configure the network ([The Network Namespace](./05_the_network_namespace.md)); give up privileges ([Capabilities and seccomp](./10_capabilities_and_seccomp.md)); exec the command.
5. Wait for the child, read the cgroup's counters, remove the cgroup.
