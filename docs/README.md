# container-runtime-c Documentation

This guide builds `mc`, a container runtime in about 600 lines of C: it runs a command in new namespaces, behind `pivot_root`, under cgroup v2 limits on memory, processes, and CPU. Read the chapters in order; each one explains one part of the code and names the file it lives in.

## Part 1: Isolation

1. [What a Container Is](./01_what_a_container_is.md): namespaces, a root filesystem, and cgroups, and the command line (`src/config.c`).
2. [Namespaces and clone](./02_namespaces_and_clone.md): the five namespaces, the child's stack, PID 1, and the go pipe (`src/container.c`).
3. [The Root Filesystem](./03_the_root_filesystem.md): mount propagation, bind mounts, `pivot_root`, and `/proc` (`src/container.c`).
4. [The Network Namespace](./04_the_network_namespace.md): bringing up loopback, and sharing the host's network (`src/container.c`).

## Part 2: Limits

5. [Control Groups](./05_control_groups.md): the cgroup v2 filesystem, controllers, and the no-internal-processes rule (`src/cgroup.c`).
6. [Memory, Processes, and CPU](./06_memory_processes_and_cpu.md): `memory.max`, the OOM killer, `pids.max`, and `cpu.max` (`src/container.c`).

## Part 3: Putting It Together

7. [Starting and Reporting](./07_starting_and_reporting.md): the close-on-exec error pipe, waiting, cleanup, and exit statuses (`src/container.c`, `src/main.c`).
8. [Testing](./08_testing.md): a static probe in a tiny root filesystem, tests as root, and running them inside Docker (`tests/`).
