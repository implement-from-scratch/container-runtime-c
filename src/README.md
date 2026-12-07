# Source

- `config.c`: the command line (`mc run [options] ROOTFS COMMAND...`), sizes, and bridge addresses.
- `cgroup.c`: cgroup v2 as files: create, write limits, read counters, remove.
- `container.c`: the parent and child sides of starting a container: namespaces, ID maps, the root filesystem and overlay, `/proc` and `/dev`, the network.
- `netlink.c`: rtnetlink requests for the bridge, veth pairs, addresses, and routes.
- `security.c`: dropping capabilities and the seccomp filter.
- `main.c`: the `mc` program: runs the container and reports how it ended.
