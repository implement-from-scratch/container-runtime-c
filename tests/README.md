# Tests

- `test_config.c`, `test_cgroup.c`, `test_netlink.c`, `test_security.c`: unit tests, no root needed. The cgroup test runs against a temporary directory standing in for `/sys/fs/cgroup`; the security test installs the seccomp filter in a forked child.
- `probe/probe.c`: the program run inside the test containers. It is linked statically into `build/rootfs/bin/probe`; each command prints one fact it can observe.
- `integration.sh`, `integration.py`: real containers, as root. They check namespaces, the root filesystem and overlay layers, `/proc` and `/dev`, capabilities and seccomp, the network and the bridge, the memory, process, and CPU limits, rootless containers (run as `nobody`), error reports, and cleanup, and print a sample session.

```bash
make test                 # unit tests
make test-one T=cgroup    # only tests/test_cgroup.c
make integration-test     # uses sudo unless already root
```
