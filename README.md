# Container Runtime in C

`mc`, a minimal container runtime built from scratch. It runs a command in new UTS, PID, mount, IPC, and network namespaces (and a user namespace with `-U`, so no root is needed). It makes a directory, or a stack of read-only overlay layers, its root filesystem with `pivot_root`, and gives it a private `/proc` and a minimal `/dev`. It can connect the container to a bridge through a veth pair, limits memory, processes, and CPU with cgroup v2, keeps only Docker's default capabilities, and filters system calls with seccomp. It is an educational implementation, not meant for production use (see Limitations).

```text
$ sudo ./mc run -m 32M build/rootfs /bin/probe alloc 200      (from a CI run)
allocated 16 MiB
mc: container killed by signal 9 (Killed), 1 out-of-memory kill, peak memory 32768 KiB
```

## Architecture Overview

```text
+------------+     +-------------------------------+     +-------------+
| main.c     | --> | container.c                   | --> | cgroup.c    |
| report,    |     | parent: cgroup, clone, ID map,|     | mkdir, write|
| exit status|     |   bridge, wait                |     | limits, read|
+------------+     | child: hostname, overlay,     |     | counters    |
      |            |   pivot_root, /proc, /dev,    |     +-------------+
      v            |   network, privileges, exec   | --> | netlink.c   |
+------------+     +-------------------------------+     | bridge, veth|
| config.c   |                  |                        | addr, route |
+------------+                  v                        +-------------+
                        +---------------+
                        | security.c    |  capabilities, seccomp filter
                        +---------------+
```

- **`src/config.c`**: parses `mc run [-h H] [-m MEM] [-p PIDS] [-c CPU%] [-n | -i ADDR] [-O] [-U] ROOTFS CMD...` and sizes such as `64M`.
- **`src/cgroup.c`**: creates `/sys/fs/cgroup/minicontainer/mc-PID`, enabling the memory, pids, and cpu controllers on the way, writes limits, reads `memory.events` and `memory.peak`, and removes the cgroup.
- **`src/container.c`**: the parent creates the cgroup, clones the child into new namespaces, writes its ID map, moves it into the cgroup, connects it to the bridge, and waits. The child sets the host name, mounts the overlay or bind-mounts the root filesystem, pivots into it, mounts `/proc` and `/dev` with masks, configures the network, drops privileges, and execs the command.
- **`src/netlink.c`**: rtnetlink requests: create a bridge and a veth pair, attach, bring up, add addresses and a default route.
- **`src/security.c`**: drops every capability outside Docker's default set and installs a seccomp filter.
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
|     error_fd, scratch         |        |                               |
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
  cgroup.subtree_control  +memory..    /           bind mount of ROOTFS, or with -O
  minicontainer/          no processes             overlay: lower = ROOTFS layers,
    cgroup.subtree_control                         upper = tmpfs on /tmp/mc-XXXXXX
    mc-1234/              the container /proc      proc, this PID namespace
      cgroup.procs, memory.max,         /proc/kcore, keys, ...  <- /dev/null
      pids.max, cpu.max,                /proc/sys, bus, fs, irq    read-only
      memory.events, memory.peak        /dev       tmpfs + 6 bind-mounted devices
                                        (the host's root was pivoted to
                                         /.old_root and unmounted)
```

A netlink request, as `net_create_veth` builds it in `nl_req_t.buf` (every attribute 4-byte aligned; nested lengths filled in by `nl_nest_end`):

```text
+----------+-----------+-------------+---------------------------------------------+
| nlmsghdr | ifinfomsg | IFLA_IFNAME | IFLA_LINKINFO                               |
| len,type |           | "mcv1234"   | +----------------+------------------------+ |
| flags    |           |             | | INFO_KIND      | INFO_DATA              | |
+----------+-----------+-------------+ | "veth"         | +--------------------+ | |
                                     | |                | | VETH_INFO_PEER     | | |
                                     | |                | | ifinfomsg, "eth0", | | |
                                     | |                | | IFLA_NET_NS_PID    | | |
                                     | +----------------+-+--------------------+-+ |
                                     +---------------------------------------------+
```

## How it Works

1. **Cgroup** (unless rootless): create `minicontainer/mc-PID` and write `memory.max` (and `memory.swap.max` 0), `pids.max`, and `cpu.max`.
2. **Clone** a child with `CLONE_NEWUTS | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWIPC`, `CLONE_NEWNET` unless `-n`, and `CLONE_NEWUSER` with `-U`. It becomes PID 1 of the new PID namespace and waits on the go pipe.
3. **From outside**: write the user ID map (`-U`), move the child into the cgroup, create the bridge and a veth pair into the child's namespace (`-i`), then write the go byte.
4. **Root filesystem**: mounts made private; overlay on a tmpfs upper layer (`-O`) or a bind mount; `pivot_root`; fresh `/proc`; a tmpfs `/dev` with six devices; masked and read-only `/proc` paths; old root unmounted.
5. **Network**: loopback up; with `-i`, `eth0`'s address and a default route through `10.88.0.1`.
6. **Privileges**: drop to Docker's 14 capabilities (bounding set first), set `no_new_privs`, install the seccomp filter.
7. **Exec** the command. Success closes the close-on-exec error pipe; a failure at any step writes the reason to it.
8. **Wait** for PID 1. Its exit kills everything else in the namespace, so the cgroup is then empty: read `oom_kill` and `memory.peak`, remove the cgroup and the scratch directory, report.

## Building and Testing

Linux with cgroup v2 (Ubuntu 21.10 or later, Fedora 31 or later, Debian 11 or later). Running containers needs root. Requires a C11 compiler, `make`, a static C library (`libc6-dev` on Debian and Ubuntu) for the test root filesystem, and Python 3 for the integration tests.

```bash
make build                         # ./mc
make build/rootfs/bin/probe        # a root filesystem with one static program
sudo ./mc run -h box build/rootfs /bin/probe hostname
sudo ./mc run -m 32M build/rootfs /bin/probe alloc 200
sudo ./mc run -i 10.88.0.2 build/rootfs /bin/probe net
./mc run -U -O build/rootfs /bin/probe uid       # no root needed (see docs/11)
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
4. [Layers and overlayfs](docs/04_layers_and_overlayfs.md)
5. [The Network Namespace](docs/05_the_network_namespace.md)
6. [A Bridge and a veth Pair](docs/06_a_bridge_and_a_veth_pair.md)
7. [Control Groups](docs/07_control_groups.md)
8. [Memory, Processes, and CPU](docs/08_memory_processes_and_cpu.md)
9. [Devices and /proc](docs/09_devices_and_proc.md)
10. [Capabilities and seccomp](docs/10_capabilities_and_seccomp.md)
11. [Rootless Containers](docs/11_rootless_containers.md)
12. [Starting and Reporting](docs/12_starting_and_reporting.md)
13. [Testing](docs/13_testing.md)

## Limitations

It shares the host's kernel, and its seccomp filter is a short denylist, not Docker's allowlist: treat it as a teaching tool, not a security boundary. No images (layers must already be unpacked directories), no `/sys`, `/dev/pts`, or `/dev/shm`, no NAT or port forwarding (containers on the bridge reach the host and each other only), no address management for `-i`, no cgroup limits in rootless mode, one mapped ID in a user namespace, no cgroup v1, and the first process is not an init that reaps orphans.

## License

MIT. See [LICENSE](LICENSE).
