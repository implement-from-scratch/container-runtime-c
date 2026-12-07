#include "security.h"

#include <errno.h>
#include <linux/audit.h>
#include <linux/capability.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#if defined(__x86_64__)
    #define AUDIT_ARCH_NATIVE AUDIT_ARCH_X86_64
#elif defined(__aarch64__)
    #define AUDIT_ARCH_NATIVE AUDIT_ARCH_AARCH64
#else
    #error "mc's seccomp filter knows x86-64 and arm64 only"
#endif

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

uint64_t security_kept_capabilities(void)
{
    uint64_t mask = 0;
    for (size_t i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
        mask |= 1ull << kept[i];
    }
    return mask;
}

int security_drop_capabilities(void)
{
    uint64_t keep = security_kept_capabilities();
    /* The bounding set limits what any later exec can grant. Root gets
     * every capability in it on exec, so this is the set that matters. */
    for (int cap = 0; cap < 64; cap++) {
        if (!(keep & (1ull << cap)) && prctl(PR_CAPBSET_DROP, cap, 0, 0, 0) != 0 &&
            errno != EINVAL) { /* EINVAL: the kernel has no such capability */
            return -1;
        }
    }
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) != 0) {
        return -1;
    }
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
}

/* Not needed by ordinary programs, and each one a door to the kernel or
 * the host. Most also need a capability the container no longer has; the
 * filter is a second wall. */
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

const int *security_denied_syscalls(size_t *count)
{
    *count = sizeof(denied) / sizeof(denied[0]);
    return denied;
}

#define DENIED_COUNT (sizeof(denied) / sizeof(denied[0]))

int security_install_seccomp(void)
{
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
    struct sock_filter prog[8 + 2 * DENIED_COUNT];
    size_t n = 0;
    prog[n++] =
        (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch));
    prog[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_NATIVE, 1, 0);
    prog[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    prog[n++] =
        (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
#if defined(__x86_64__)
    prog[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000, 0, 1);
    prog[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM);
#endif
    for (size_t i = 0; i < DENIED_COUNT; i++) {
        prog[n++] =
            (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (unsigned)denied[i], 0, 1);
        prog[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM);
    }
    prog[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);

    struct sock_fprog fprog = {.len = (unsigned short)n, .filter = prog};
    /* Without CAP_SYS_ADMIN, a filter may only be installed by a process
     * that has promised never to gain privileges (no setuid on exec). */
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        return -1;
    }
    return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &fprog, 0, 0);
}
