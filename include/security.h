#ifndef SECURITY_H
#define SECURITY_H

#include <stddef.h>
#include <stdint.h>

/* The capabilities a container keeps: Docker's default set, as a bit mask
 * (bit N is capability N). Every other capability is dropped. */
uint64_t security_kept_capabilities(void);

/* Drops every capability not in the kept set from the bounding,
 * inheritable, permitted, effective, and ambient sets, so that the command
 * exec'd next starts with only the kept ones, even as root. Returns 0 or -1. */
int security_drop_capabilities(void);

/* The system calls the seccomp filter refuses with EPERM. */
const int *security_denied_syscalls(size_t *count);

/* Sets no_new_privs and installs the seccomp filter on the calling thread.
 * It is inherited across fork and exec and cannot be removed. Returns 0 or -1. */
int security_install_seccomp(void);

#endif /* SECURITY_H */
