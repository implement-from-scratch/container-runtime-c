# Starting and Reporting

The earlier chapters each covered one piece. This one follows `container_run` from start to end, then `main`, which turns the result into a message and an exit status.

## Two pipes

The parent and the child need to talk twice:

1. The parent tells the child to go on, once the child is in its cgroup (the *go* pipe, [Namespaces and clone](./02_namespaces_and_clone.md)).
2. The child tells the parent whether the setup worked: the host name, the root filesystem, loopback, and finally the `exec`.

The second is harder than it looks. If the setup succeeds, the child has become the command, and the command knows nothing about `mc`; it cannot report success. The trick is a pipe whose write end is *close-on-exec*:

```c
    int go[2];
    int errp[2];
    if (pipe2(go, O_CLOEXEC) != 0 || pipe2(errp, O_CLOEXEC) != 0) {
```

- If a setup step fails, the child writes the reason into the pipe and exits.
- If the `exec` succeeds, the kernel closes the child's write end as part of the `exec`. The parent, which closed its own copy, reads end-of-file.

So one `read` tells the parent which happened, without timing or guessing:

```c
    /* Either the exec closes the error pipe (EOF: success), or the child
     * writes why it failed. */
    char msg[256];
    ssize_t n = read(errp[0], msg, sizeof(msg) - 1);
    close(errp[0]);
```

`child_fail` writes the message. The child's `errno` is in the child's memory, which the parent cannot see, so the message includes its description:

```c
/* Reports a setup failure to the parent and exits. The message includes
 * errno's description, since the parent cannot see the child's errno. */
static void child_fail(int fd, const char *what)
{
    char msg[256];
    int len = snprintf(msg, sizeof(msg), "%s: %s", what, strerror(errno));
    if (len > 0) {
        ssize_t n = write(fd, msg, (size_t)len < sizeof(msg) ? (size_t)len : sizeof(msg) - 1);
        (void)n;
    }
    _exit(127);
}
```

It ends with `_exit`, not `exit`. The child is a copy of `mc`, including its `atexit` handlers and any unwritten stdio buffers; `exit` would run and flush them a second time.

The same trick tells `mc` when the command cannot be run at all, because a failed `exec` is just the last setup step:

```c
    execvp(cfg->argv[0], cfg->argv);
    /* Only reached if exec failed; the error pipe tells the parent why.
     * On success, close-on-exec closes it and the parent reads nothing. */
    child_fail(a->error_fd, cfg->argv[0]);
```

```text
$ mc run rootfs /bin/nonexistent
mc: cannot start the container: /bin/nonexistent: No such file or directory
```

## The whole sequence

```text
mc (parent)                                child (new namespaces)
-----------                                ----------------------
cgroup_create, set_limits
pipe2 x 2, mmap the child's stack
clone  ----------------------------------> starts in child_main
close go[0], errp[1]                       close go[1]
cgroup_add_process(child)                  read(go)  ... blocked
write(go, "g")  -------------------------> read returns
read(errp)  ... blocked                    sethostname
                                           mount private, bind, pivot_root
                                           mount /proc, lo up
                                           execvp  (errp[1] closes)
read returns 0  <-------------------------
waitpid  ... blocked                       the command runs
                                           the command exits
waitpid returns
read memory.events, memory.peak
cgroup_destroy
```

If anything on the parent's side fails after the `clone`, the child is waiting on the go pipe, so the parent can simply kill it:

```c
    if (cgroup_add_process(&cg, pid) != 0) {
        snprintf(result->error,
                 sizeof(result->error),
                 "adding the container to its cgroup: %s",
                 strerror(errno));
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
```

## Waiting and cleaning up

```c
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
```

`waitpid` returns when the container's PID 1 has exited. When PID 1 of a PID namespace exits, the kernel kills every other process in the namespace and waits for them to go before PID 1's exit is complete. So by the time `waitpid` returns, the cgroup has no processes left, its counters are final, and it can be removed:

```c
    /* When PID 1 of a PID namespace exits, the kernel kills everything
     * else in it, so the cgroup is empty and can be removed. */
    cgroup_destroy(&cg);
```

The namespaces need no cleanup. A namespace exists as long as something uses it: a process in it, an open file under `/proc/PID/ns`, or a bind mount of one. When the last process in them exits, they are gone, and with the mount namespace go the bind mount and `/proc` mount made inside it.

## Reporting

`main` prints one line about how the container ended, with what the cgroup counted:

```c
    if (r.exited) {
        fprintf(stderr, "mc: container exited with status %d", r.status);
    } else {
        fprintf(stderr, "mc: container killed by signal %d (%s)", r.status, strsignal(r.status));
    }
    if (r.oom_kills > 0) {
        fprintf(stderr, ", %lld out-of-memory kill%s", r.oom_kills, r.oom_kills == 1 ? "" : "s");
    }
```

It goes to standard error, so the command's own output on standard output can be piped on unchanged. Then `mc` exits with the container's status, the way `docker run` does:

```c
    /* Exit as the container did, like docker run: 128 + signal if killed. */
    return r.exited ? r.status : 128 + r.status;
```

| Exit status | Meaning |
|-------------|---------|
| 125 | `mc` could not start the container (bad arguments, no root, missing root filesystem, command not found) |
| 128 + N | The command was killed by signal N; 137 is `SIGKILL`, as after an out-of-memory kill |
| Any other | The command exited with this status |

A command that exits with 125 itself, or above 128, cannot be told apart from those cases by the status alone; the message on standard error says which it was.
