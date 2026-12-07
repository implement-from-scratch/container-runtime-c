# Capabilities and seccomp

The command in the container runs as user 0, root. On Linux, root's power is not one thing: it is a set of about forty *capabilities*, each covering some privileged operations. `CAP_SYS_ADMIN` allows `mount` and much else, `CAP_NET_ADMIN` network configuration, `CAP_SYS_MODULE` loading kernel modules, `CAP_SYS_TIME` setting the clock, `CAP_SYS_BOOT` rebooting. A process can give capabilities up, and then it is root without those powers.

The last thing the child does before the `exec` is give up most of them, and then install a filter on the system calls it may make:

```c
    /* Last, since the steps above need the privileges these take away. */
    if (security_drop_capabilities() != 0) {
        child_fail(a->error_fd, "dropping capabilities");
    }
    if (security_install_seccomp() != 0) {
        child_fail(a->error_fd, "installing the seccomp filter");
    }
    execvp(cfg->argv[0], cfg->argv);
```

## The capabilities a container keeps

`mc` keeps the same fourteen that Docker does by default. They let a program act as root over its own files and processes (change owners, bypass file permissions, switch user IDs, send signals, bind ports below 1024), and nothing that reaches beyond the container:

```c
/* What Docker keeps by default. Notably absent: CAP_SYS_ADMIN (mount,
 * namespaces, and much else), CAP_NET_ADMIN, CAP_SYS_MODULE, CAP_SYS_TIME,
 * CAP_SYS_PTRACE, CAP_SYS_BOOT. */
static const int kept[] = {
    CAP_CHOWN,
    CAP_DAC_OVERRIDE,
    CAP_FOWNER,
    CAP_FSETID,
    CAP_KILL,
    CAP_SETGID,
    CAP_SETUID,
    CAP_SETPCAP,
    CAP_NET_BIND_SERVICE,
    CAP_NET_RAW,
    CAP_SYS_CHROOT,
    CAP_MKNOD,
    CAP_AUDIT_WRITE,
    CAP_SETFCAP,
};
```

As a bit mask, with bit N for capability N, that is `0xa80425fb`. The kernel shows a process's effective set in `/proc/PID/status`, and in CI:

```text
$ mc run rootfs /bin/probe status CapEff
CapEff 00000000a80425fb
```

## The five sets

Dropping capabilities is less simple than it sounds, because a process has five sets of them, and `exec` recomputes them:

| Set | Meaning |
|-----|---------|
| Effective | What the kernel checks now |
| Permitted | What the process may make effective |
| Inheritable | What may pass through an `exec` to a program marked to receive it |
| Bounding | The upper limit for any capability gained at `exec` |
| Ambient | What passes through an `exec` to an ordinary program |

The catch is in how `exec` treats root. A program run by user 0 is treated as if its file granted every capability, so after the `exec` its permitted set is everything in the bounding set (plus the inheritable set). Clearing the effective set and then exec'ing as root would hand every capability straight back. The bounding set is what has to shrink:

```c
    uint64_t keep = security_kept_capabilities();
    /* The bounding set limits what any later exec can grant. Root gets
     * every capability in it on exec, so this is the set that matters. */
    for (int cap = 0; cap < 64; cap++) {
        if (!(keep & (1ull << cap)) && prctl(PR_CAPBSET_DROP, cap, 0, 0, 0) != 0 &&
            errno != EINVAL) { /* EINVAL: the kernel has no such capability */
            return -1;
        }
    }
```

Then the ambient set is cleared, and `capset` sets the other three to the kept capabilities:

```c
    /* Version 3 of the interface takes two 32-bit halves of each set. */
    struct __user_cap_header_struct header = {.version = _LINUX_CAPABILITY_VERSION_3, .pid = 0};
    struct __user_cap_data_struct data[2];
    for (int i = 0; i < 2; i++) {
        uint32_t half = (uint32_t)(keep >> (32 * i));
        data[i].effective = half;
        data[i].permitted = half;
        data[i].inheritable = half;
    }
    return (int)syscall(SYS_capset, &header, data);
```

Dropping from the bounding set needs `CAP_SETPCAP`, which the process still has at that point, and cannot be undone: no process can add a capability back to its bounding set.

Without `CAP_SYS_ADMIN`, the container's root can no longer mount, unmount, or change its host name, even inside its own namespaces:

```text
$ mc run rootfs /bin/probe try mount
mount: Operation not permitted
```

## seccomp

Capabilities divide what root may do into about forty pieces. The kernel offers several hundred system calls, and some are dangerous with no capability at all, because a bug in them is a way into the kernel. *seccomp* (secure computing) filters system calls before they run.

A seccomp filter is a small program in classic BPF, the language of `tcpdump` filters, that the kernel runs on every system call the process makes. Its input is a `struct seccomp_data`: the system call number, the architecture, and the arguments. Its output is a verdict: allow, fail with an errno, or kill. `mc`'s filter refuses eighteen calls with `EPERM`:

```c
static const int denied[] = {
    __NR_mount,
    __NR_umount2,
    __NR_pivot_root,
    __NR_unshare,
    __NR_setns,
    __NR_reboot,
    __NR_kexec_load,
    __NR_init_module,
    __NR_finit_module,
    __NR_delete_module,
    __NR_swapon,
    __NR_swapoff,
    __NR_keyctl,
    __NR_add_key,
    __NR_request_key,
    __NR_bpf,
    __NR_perf_event_open,
    __NR_open_by_handle_at,
};
```

Most of these also need a capability the container no longer has; the filter is a second wall, in case of a kernel bug in the capability checks. Others need none. `keyctl` manages the kernel's key store and is open to every process; the keyring was not namespaced for a long time, and Docker blocks it. `open_by_handle_at` was used in 2014 for the first well-known Docker escape (it needs `CAP_DAC_READ_SEARCH`, which Docker then kept and now drops). The probe's `keyctl` call shows the filter at work, since no capability would stop it:

```text
$ mc run rootfs /bin/probe try keyctl
keyctl: Operation not permitted
```

### The filter program

```c
    /*
     * A classic BPF program run on every system call. It sees a struct
     * seccomp_data (number, architecture, arguments) and returns a verdict:
     *
     *   load arch;  if arch != native: kill the process
     *   load nr;    (x86-64) if nr >= x32 base: EPERM
     *   for each denied call:  if nr == call: EPERM
     *   allow
     *
     * The architecture check matters: on x86-64 a process can make 32-bit
     * system calls, whose numbers mean different calls.
     */
```

The architecture check is the classic seccomp mistake to avoid. An x86-64 process can also make system calls through the 32-bit `int 0x80` interface, where the numbers are different: 32-bit call 21 is `mount`, but 64-bit call 21 is `access`. A filter that checks only numbers can be bypassed by switching interfaces. The x32 check is the same idea: x32 system calls are x86-64 calls with bit 30 set, and would otherwise slip past the comparisons.

Each comparison is a `BPF_JUMP` whose two offsets say how many instructions to skip if the comparison is true or false. "Equal: skip 0, so run the next instruction, which returns EPERM; not equal: skip 1, past it":

```c
    for (size_t i = 0; i < DENIED_COUNT; i++) {
        prog[n++] =
            (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (unsigned)denied[i], 0, 1);
        prog[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM);
    }
```

This is a *denylist*: everything not named is allowed. Docker's default profile is an *allowlist* of over 300 calls, which is safer (a new, unknown system call is refused) but long. A denylist keeps the idea visible in thirty lines.

### Installing it

```c
    struct sock_fprog fprog = {.len = (unsigned short)n, .filter = prog};
    /* Without CAP_SYS_ADMIN, a filter may only be installed by a process
     * that has promised never to gain privileges (no setuid on exec). */
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        return -1;
    }
    return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &fprog, 0, 0);
```

A filter, once installed, stays for the life of the process and its children, across `fork` and `exec`, and can never be removed, only made stricter by adding more filters. The kernel shows it as `Seccomp: 2` in `/proc/PID/status`, which the integration test checks.

`no_new_privs` is required because a filter could otherwise be used against a setuid program: make a call it depends on fail, then run it, and it might behave badly with root's powers. With `no_new_privs` set, setuid and file capabilities stop working on `exec`, so there is nothing to attack. (`mc`'s child has dropped `CAP_SYS_ADMIN` by now, so it needs this.) A side effect: inside the container, `sudo` and other setuid programs no longer gain anything. Docker sets it only when asked (`--security-opt no-new-privileges`), because it installs its filter before dropping capabilities.

Because installing a filter needs no privilege, the unit test `tests/test_security.c` tests it for real, without root: it forks, installs the filter in the child, and checks that `keyctl` and `umount2` fail with `EPERM` while `getpid` and `write` still work.
