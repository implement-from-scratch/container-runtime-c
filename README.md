# Container Runtime in C

`mc`, a minimal container runtime built from scratch: it runs a command in new UTS, PID, mount, IPC, and network namespaces, makes a directory its root filesystem with `pivot_root`, mounts a private `/proc`, and limits memory, processes, and CPU with cgroup v2. It is an educational implementation, not meant for production use, and not a security boundary (see Limitations).

```text
$ sudo ./mc run -m 32M build/rootfs /bin/probe alloc 200      (from a CI run)
allocated 16 MiB
mc: container killed by signal 9 (Killed), 1 out-of-memory kill, peak memory 32768 KiB
```

## Architecture Overview

```text
+------------+     +-------------------------------+     +-------------+
| main.c     | --> | container.c                   | --> | cgroup.c    |
| report,    |     | parent: cgroup, clone, wait   |     | mkdir, write|
| exit status|     | child: hostname, pivot_root,  |     | limits, read|
+------------+     |   /proc, loopback, exec       |     | counters    |
      |            +-------------------------------+     +-------------+
      v
+------------+
| config.c   |  mc run [-h H] [-m MEM] [-p PIDS] [-c CPU%] [-n] ROOTFS CMD...
+------------+
```

- **`src/config.c`**: parses the command line and sizes such as `64M`.
- **`src/cgroup.c`**: creates `/sys/fs/cgroup/minicontainer/mc-PID`, enabling the memory, pids, and cpu controllers on the way, writes limits, reads `memory.events` and `memory.peak`, and removes the cgroup.
- **`src/container.c`**: the parent creates the cgroup, clones the child into new namespaces, moves it into the cgroup, and waits; the child sets the host name, switches to the root filesystem, mounts `/proc`, brings up loopback, and execs the command.
- **`src/main.c`**: prints how the container ended and exits with its status (125 if it could not start, 128 + N if killed by signal N).

## Memory Layout

`clone()` without `CLONE_VM` gives the child a copy of the parent's memory, so the child's argument can live on the parent's stack. The child runs on a stack `mc` maps for it, until the `exec` replaces its whole address space:

```text
mc (parent)                              child, after clone (a copy)
+-------------------------------+        +-------------------------------+
| stack                         |        | stack (copy, unused)          |
|   config_t cfg  <-----------+ |        |   config_t cfg  <-----------+ |
|   child_args_t args         | |        |   child_args_t args         | |
|     cfg ---------------------+ |        |     cfg ---------------------+ |
|     go_fd, go_write_fd,       |        |     the same fd numbers       |
|     error_fd                  |        |                               |
+-------------------------------+        +-------------------------------+
| mmap, 1 MiB, MAP_STACK        |        | mmap (copy)                   |
|   low addresses               |        |   ...                         |
|   ...                         |        |   child_main's frames  ^      |
|   top = stack + CHILD_STACK   |        |   top  <- the child's sp      |
+-------------------------------+        +-------------------------------+
                                           replaced by the command at exec

file descriptors across the clone:
  go pipe     (O_CLOEXEC)  parent writes "g"    child reads; closes its write end
  error pipe  (O_CLOEXEC)  parent reads         child writes on failure;
                                                exec closes it on success (EOF)
```

The cgroup tree, and the mount table seen inside the container:

```text
/sys/fs/cgroup/                        container's mount namespace
  cgroup.subtree_control  +memory..    /          bind mount of ROOTFS
  minicontainer/          no processes /proc      proc, this PID namespace
    cgroup.subtree_control             (the host's root was pivoted to
    mc-1234/              the container    /.old_root and unmounted)
      cgroup.procs, memory.max,
      pids.max, cpu.max,
      memory.events, memory.peak
```

## How it Works

1. **Cgroup**: create `minicontainer/mc-PID` and write `memory.max` (and `memory.swap.max` 0), `pids.max`, and `cpu.max`.
2. **Clone** a child with `CLONE_NEWUTS | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWIPC` and, unless `-n`, `CLONE_NEWNET`. It becomes PID 1 of the new PID namespace and waits on the go pipe.
3. **Move** the child into the cgroup, then write the go byte, so the limits apply before the command starts.
4. **Set up** in the child: host name; mounts made private; root filesystem bind-mounted, `pivot_root`, old root unmounted; fresh `/proc`; loopback up.
5. **Exec** the command. Success closes the close-on-exec error pipe; a failure at any step writes the reason to it.
6. **Wait** for PID 1. Its exit kills everything else in the namespace, so the cgroup is then empty: read `oom_kill` and `memory.peak`, remove the cgroup, report.

## Building and Testing

Linux with cgroup v2 (Ubuntu 21.10 or later, Fedora 31 or later, Debian 11 or later). Running containers needs root. Requires a C11 compiler, `make`, a static C library (`libc6-dev` on Debian and Ubuntu) for the test root filesystem, and Python 3 for the integration tests.

```bash
make build                         # ./mc
make build/rootfs/bin/probe        # a root filesystem with one static program
sudo ./mc run -h box build/rootfs /bin/probe hostname
sudo ./mc run -m 32M build/rootfs /bin/probe alloc 200
make test                          # unit tests (no root)
make integration-test              # real containers; uses sudo unless root
make check                         # format-check, cppcheck, docs-check, unit and integration tests
make sanitize                      # everything under ASan and UBSan
make valgrind                      # everything under valgrind
make docker-check                  # check and sanitize in the Dockerfile's image (--privileged)
```

Any directory with programs in it can be a root filesystem, for example an unpacked Alpine minirootfs or `docker export` of a container: `sudo ./mc run ./alpine /bin/sh`.

Formatting uses clang-format 18.1.8 (`pipx install clang-format==18.1.8`), the version CI pins.

## Documentation

The guide in [docs/](docs/README.md) explains the code chapter by chapter:

1. [What a Container Is](docs/01_what_a_container_is.md)
2. [Namespaces and clone](docs/02_namespaces_and_clone.md)
3. [The Root Filesystem](docs/03_the_root_filesystem.md)
4. [The Network Namespace](docs/04_the_network_namespace.md)
5. [Control Groups](docs/05_control_groups.md)
6. [Memory, Processes, and CPU](docs/06_memory_processes_and_cpu.md)
7. [Starting and Reporting](docs/07_starting_and_reporting.md)
8. [Testing](docs/08_testing.md)

## Limitations

Not a security boundary: the command runs as the host's root with every capability, without seccomp or a user namespace, and sees all of `/proc` (including `/proc/kcore` and `/proc/sysrq-trigger`). No `/dev` or `/sys`, no images or overlayfs, no network beyond loopback (or the host's with `-n`), no cgroup v1, and the first process is not an init that reaps orphans.

## License

MIT. See [LICENSE](LICENSE).
