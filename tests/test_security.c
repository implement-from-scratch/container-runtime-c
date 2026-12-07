/* Unit tests for src/security.c. The seccomp filter can be installed
 * without privileges (thanks to no_new_privs), so it is tested for real,
 * in a child process. Dropping capabilities needs root: see integration.py. */
#include "check.h"
#include "security.h"

#include <errno.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    /* Docker's default set; the integration test sees this as CapEff. */
    CHECK(security_kept_capabilities() == 0xa80425fbull);

    size_t count;
    const int *denied = security_denied_syscalls(&count);
    CHECK(count > 10);
    int has_mount = 0;
    for (size_t i = 0; i < count; i++) {
        has_mount |= denied[i] == SYS_mount;
    }
    CHECK(has_mount);

    fflush(stdout);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        if (security_install_seccomp() != 0) {
            _exit(10);
        }
        /* Denied calls fail with EPERM; the process lives on. */
        errno = 0;
        if (syscall(SYS_keyctl, 0, -3, 0) != -1 || errno != EPERM) {
            _exit(11);
        }
        if (syscall(SYS_umount2, "/nonexistent", 0) != -1 || errno != EPERM) {
            _exit(12);
        }
        /* Everything else still works. */
        if (getpid() <= 0 || write(STDOUT_FILENO, "", 0) != 0) {
            _exit(13);
        }
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "seccomp child: status %d\n", status);
    }
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    printf("security tests passed\n");
    return 0;
}
