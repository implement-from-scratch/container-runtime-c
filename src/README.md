# Source

- `config.c`: the command line (`mc run [options] ROOTFS COMMAND...`) and size parsing.
- `cgroup.c`: cgroup v2 as files: create, write limits, read counters, remove.
- `container.c`: the parent and child sides of starting a container.
- `main.c`: the `mc` program: runs the container and reports how it ended.
