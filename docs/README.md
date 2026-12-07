# container-runtime-c Documentation

This guide builds `mc`, a container runtime in about 1,400 lines of C. It runs a command in new namespaces, behind `pivot_root`, on a plain directory or overlay layers, with a private network or a veth pair to a bridge. It applies cgroup v2 limits on memory, processes, and CPU, drops capabilities, filters system calls with seccomp, and can run without root in a user namespace. Read the chapters in order; each one explains one part of the code and names the file it lives in.

## Part 1: Isolation

1. [What a Container Is](./01_what_a_container_is.md): namespaces, a root filesystem, and cgroups, and the command line (`src/config.c`).
2. [Namespaces and clone](./02_namespaces_and_clone.md): the six namespaces, the child's stack, PID 1, and the go pipe (`src/container.c`).
3. [The Root Filesystem](./03_the_root_filesystem.md): mount propagation, bind mounts, `pivot_root`, and `/proc` (`src/container.c`).
4. [Layers and overlayfs](./04_layers_and_overlayfs.md): image layers, copy-up and whiteouts, and an upper layer on a tmpfs (`src/container.c`).
5. [The Network Namespace](./05_the_network_namespace.md): bringing up loopback, and sharing the host's network (`src/container.c`).
6. [A Bridge and a veth Pair](./06_a_bridge_and_a_veth_pair.md): rtnetlink messages, nested attributes, and connecting a container to the host (`src/netlink.c`).

## Part 2: Limits

7. [Control Groups](./07_control_groups.md): the cgroup v2 filesystem, controllers, and the no-internal-processes rule (`src/cgroup.c`).
8. [Memory, Processes, and CPU](./08_memory_processes_and_cpu.md): `memory.max`, the OOM killer, `pids.max`, and `cpu.max` (`src/container.c`).

## Part 3: Security

9. [Devices and /proc](./09_devices_and_proc.md): a minimal `/dev`, masked files, and read-only directories (`src/container.c`).
10. [Capabilities and seccomp](./10_capabilities_and_seccomp.md): the bounding set, Docker's default capabilities, and a BPF system call filter (`src/security.c`).
11. [Rootless Containers](./11_rootless_containers.md): user namespaces, ID maps, and what root inside one can and cannot do (`src/container.c`).

## Part 4: Putting It Together

12. [Starting and Reporting](./12_starting_and_reporting.md): the close-on-exec error pipe, the order of setup, cleanup, and exit statuses (`src/container.c`, `src/main.c`).
13. [Testing](./13_testing.md): a static probe in a tiny root filesystem, tests as root and as nobody, and running them inside Docker (`tests/`).
