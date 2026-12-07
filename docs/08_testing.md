# Testing

Most of `mc` can only be tested for real: as root, on a Linux kernel with cgroup v2, by starting containers and looking at what the command inside can see and do. The tests are in two layers.

## Unit tests, without root

`tests/test_config.c` checks the command line and size parsing, including the cases that should fail (`12X`, `5MB`, `-1`, and a size that overflows 64 bits) and that options after the command belong to the command.

`tests/test_cgroup.c` runs the cgroup code against an ordinary temporary directory standing in for `/sys/fs/cgroup`. It writes a fake `cgroup.controllers`, then checks that `cgroup_create` made the directories, that the controllers were requested, that limits land in the right files, that `cgroup_read_key` tells `oom` from `oom_kill`, and that `cgroup_destroy` removes the directory. This is why `write_file` opens with `O_CREAT` and `cgroup_destroy` unlinks the files it knows: on a real cgroup both do nothing, and in a test directory they make the same code work.

## The probe

The integration tests need a root filesystem and a program to run in it. The Makefile builds both. The program is `tests/probe/probe.c`, linked statically so the root filesystem needs no libraries or dynamic loader:

```text
$(ROOTFS)/bin/probe: tests/probe/probe.c
	@mkdir -p $(ROOTFS)/bin $(ROOTFS)/proc $(ROOTFS)/tmp $(ROOTFS)/etc
	echo "minicontainer test root filesystem" > $(ROOTFS)/etc/release
	$(CC) -static -O2 -Wall -Wextra -Werror -o $@ $<
```

Each probe command prints one fact: `hostname`, `pid`, `ls DIR`, `net` (interfaces and whether they are up), `alloc MIB`, `forks N`, `spin SECONDS`, `exit N`. The tests compare that with what the container should allow.

### A test that tested nothing

`alloc` first looked like this:

```c example
for (int i = 1; i <= n; i++) {
    char *p = malloc(1 << 20);
    if (p == NULL) { ... }
    memset(p, 1, 1 << 20); /* touch it, so it is really in memory */
}
```

With gcc the memory test passed. With clang it failed: the probe ran under a 32 MiB limit, "allocated" 200 MiB, and exited normally with a peak of 256 KiB. The cgroup was set up correctly. clang had seen that the memory was written but never read and never escaped the loop, and removed the `malloc` and the `memset` altogether, which the C standard allows. The fix keeps every block reachable from a global array and writes through a `volatile` pointer, which the compiler must perform:

```c
#define MAX_BLOCKS 4096
static char *g_blocks[MAX_BLOCKS];
...
        g_blocks[i - 1] = p;
        volatile char *v = p;
        for (int off = 0; off < (1 << 20); off += 4096) {
            v[off] = 1; /* one write per page puts the page in memory */
        }
```

One write per 4 KiB page is enough: the kernel gives a process a physical page on its first write to it, and that is what the memory controller charges.

## Integration tests, as root

`tests/integration.py` runs `mc` with the probe and checks:

| Test | Expects |
|------|---------|
| own host name | `-h box` prints `box`; the host's name is unchanged |
| PID namespace | `pid 1 ppid 0` |
| root filesystem | `ls /` is exactly `bin etc proc tmp` |
| /proc | its only numeric entry is `1` |
| file descriptors | only 0, 1, and 2 are inherited |
| network | only `lo`, and it is up; with `-n`, more than one interface |
| exit status | `exit 7` gives status 7 |
| memory limit | `alloc 200` under `-m 32M` is killed: status 137, an OOM kill reported |
| under the limit | `alloc 16` under `-m 64M` succeeds; the peak is between 16 and 64 MiB |
| process limit | `forks 50` under `-p 10` starts 9 children, then `EAGAIN` |
| CPU limit | `spin 2` under `-c 20` gets less than 60% of the CPU time an unlimited run gets |
| errors | a missing command and a missing root filesystem give status 125 and a message |
| no root | as user `nobody`, `mc` fails with 125 |
| cleanup | no `mc-*` cgroups are left |

The CPU test compares with an unlimited run rather than with the wall clock. CI runners are shared machines, and a spinning process there does not always get a whole CPU, so "less than 30% of 2 seconds" would be the wrong question.

At the end the script prints a sample session. The output quoted in these chapters comes from it, in CI.

## Where the tests run

The integration tests need root. `make integration-test` runs them with `sudo` unless it is already root:

```text
SUDO := $(if $(filter 0,$(shell id -u)),,sudo)

integration-test: $(TARGET) $(ROOTFS)/bin/probe
	$(SUDO) ./tests/integration.sh ./$(TARGET)
```

GitHub's Ubuntu runners allow passwordless `sudo` and use cgroup v2, so the gcc, clang, sanitizer, and valgrind jobs all run real containers.

`make docker-check` runs everything inside the repository's Dockerfile image, with `--privileged` so that the container may create namespaces and write to its cgroup tree. That has one complication. Inside a Docker container, `/sys/fs/cgroup` is the Docker container's own cgroup, which already holds its processes. By the no-internal-processes rule ([Control Groups](./05_control_groups.md)) it may not then enable controllers for children, so `mc` cannot create a cgroup with limits under it. The test script does what Docker-in-Docker setups do: it moves every process into a child cgroup first, leaving the top one empty:

```text
if os.path.exists("/.dockerenv"):
    procs = open("/sys/fs/cgroup/cgroup.procs").read().split()
    if procs:
        os.makedirs("/sys/fs/cgroup/init", exist_ok=True)
        for pid in procs:
            ...
                with open("/sys/fs/cgroup/init/cgroup.procs", "w") as f:
                    f.write(pid)
```

## Sanitizers and valgrind

`make sanitize` builds `mc` with AddressSanitizer and UndefinedBehaviorSanitizer and runs both test layers. `make valgrind` passes `valgrind` as a wrapper to `integration.sh`, so every `mc` in the integration tests runs under it.
