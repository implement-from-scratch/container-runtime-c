# Memory, Processes, and CPU

With the controllers enabled, each limit is one write to one file. `set_limits` writes only the ones given on the command line.

## Memory

```c
    if (cfg->memory_max) {
        snprintf(value, sizeof(value), "%llu", (unsigned long long)cfg->memory_max);
        if (cgroup_write(cg, "memory.max", value) != 0) {
            snprintf(err, errlen, "setting memory.max: %s", strerror(errno));
            return -1;
        }
        /* No swap: otherwise a process over memory.max is pushed to swap
         * instead of being stopped. The file exists only when the kernel
         * accounts swap, so this one is best effort. */
        cgroup_write(cg, "memory.swap.max", "0");
    }
```

`memory.max` is a hard limit in bytes on the memory the cgroup's processes use: their anonymous memory (heap, stacks), the page cache of files they read and write, and kernel memory charged to them. When an allocation would take the cgroup over the limit, the kernel first tries to reclaim memory from the cgroup itself, by dropping clean page cache or writing pages to swap. If that is not enough, the cgroup's out-of-memory killer picks a process in the cgroup and kills it with `SIGKILL`. Other cgroups, and the host, are not touched.

`mc -m` parses sizes with `parse_size`, where `K`, `M`, and `G` are powers of 1024:

```c
    if (shift && end[1] != '\0') {
        return -1;
    }
    if (v > (UINT64_MAX >> shift)) {
        return -1;
    }
    *out = (uint64_t)v << shift;
```

Here is the probe trying to allocate 200 MiB under a 32 MiB limit, from CI. It touches every page it allocates, since memory that is allocated but never written is not really in use yet:

```text
$ mc run -m 32M rootfs /bin/probe alloc 200
allocated 16 MiB
mc: container killed by signal 9 (Killed), 1 out-of-memory kill, peak memory 32768 KiB
(exit status 137)
```

The peak is exactly 32 MiB, the limit. With the same program under a limit it stays below, nothing happens:

```text
$ mc run -m 64M rootfs /bin/probe alloc 16
allocated 16 MiB
allocated all 16 MiB
mc: container exited with status 0, peak memory 16636 KiB
```

A softer limit exists as well: `memory.high`. Above it, the kernel slows the cgroup's processes down and reclaims hard, but kills nothing. Container runtimes generally set only `memory.max`, as `docker run -m` does.

### Counting what happened

After the container exits, `mc` reads two files:

```c
        result->oom_kills = cgroup_read_key(&cg, "memory.events", "oom_kill");
        char peak[64];
        if (cgroup_read(&cg, "memory.peak", peak, sizeof(peak)) == 0) {
            result->peak_bytes = atoll(peak);
        }
```

`memory.events` counts events over the cgroup's life; `oom_kill` is the number of processes the OOM killer killed. Without it, `mc` would only know that the command died of `SIGKILL`, which anybody could have sent. `memory.peak`, the highest usage seen, is newer (Linux 5.19), so `mc` reports it only when the file exists.

## Processes

```c
    if (cfg->pids_max) {
        snprintf(value, sizeof(value), "%llu", (unsigned long long)cfg->pids_max);
        if (cgroup_write(cg, "pids.max", value) != 0) {
            snprintf(err, errlen, "setting pids.max: %s", strerror(errno));
            return -1;
        }
    }
```

`pids.max` limits the number of tasks in the cgroup, and a task is a process or a thread. Once the cgroup is at the limit, `fork()`, `clone()`, and `pthread_create()` fail with `EAGAIN`. This stops a fork bomb inside the container from filling the host's process table:

```text
$ mc run -p 10 rootfs /bin/probe forks 50
started 9 of 50 children: Resource temporarily unavailable
```

The probe itself is the tenth process.

## CPU

```c
    if (cfg->cpu_percent) {
        /* cpu.max is "quota period": run at most quota microseconds out of
         * every period. 50% of one CPU is "50000 100000". */
        snprintf(value, sizeof(value), "%u 100000", cfg->cpu_percent * 1000);
        if (cgroup_write(cg, "cpu.max", value) != 0) {
            snprintf(err, errlen, "setting cpu.max: %s", strerror(errno));
            return -1;
        }
    }
```

`cpu.max` is a bandwidth limit: in every period (here 100 ms), the cgroup's processes together may run for at most *quota* microseconds of CPU time. When they have used it up, they are not scheduled again until the next period begins. The quota may be larger than the period: `-c 200` writes `200000 100000`, two CPUs' worth.

The probe's `spin` command keeps a CPU busy for some wall-clock seconds and prints the CPU time it got. From CI, without and with a 20% limit:

```text
$ mc run rootfs /bin/probe spin 2
cpu 1.92 wall 2
$ mc run -c 20 rootfs /bin/probe spin 2
cpu 0.42 wall 2
```

The limited run got 0.42 seconds in 2, about 21%. Note what this limit is: the process runs at full speed for 20 ms and is then stopped for 80 ms. For a server that wants to answer quickly, that pause can matter more than the average.

`cpu.weight` is the other CPU control. It sets a relative share that matters only when CPUs are contended: a cgroup with weight 200 gets twice the CPU of one with 100 when both want more than there is, and any amount when the others are idle. `docker run --cpus` uses `cpu.max`; `--cpu-shares` uses `cpu.weight`.
