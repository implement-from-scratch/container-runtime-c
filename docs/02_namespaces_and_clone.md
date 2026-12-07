# Namespaces and clone

A namespace wraps one kind of global resource so that the processes inside it get their own instance. Linux has eight kinds. `mc` uses five, and a sixth with `-U`:

| Flag | Namespace | What the container gets |
|------|-----------|-------------------------|
| `CLONE_NEWUTS` | UTS | Its own host name and NIS domain name |
| `CLONE_NEWPID` | PID | Its own process IDs, starting at 1 |
| `CLONE_NEWNS` | Mount | Its own mount table |
| `CLONE_NEWIPC` | IPC | Its own System V IPC objects and POSIX message queues |
| `CLONE_NEWNET` | Network | Its own interfaces, routes, firewall rules, and ports |
| `CLONE_NEWUSER` | User | Its own user and group IDs: root inside, an ordinary user outside (`-U`) |

The other two are cgroup namespaces (what the process sees of the cgroup tree), and time namespaces (the boot and monotonic clocks). `CLONE_NEWNS` has an odd name because the mount namespace was the first one, added in 2002, when nobody expected more.

Every process belongs to one namespace of each kind; `ls -l /proc/self/ns` shows which. There are three ways to get new ones: `clone()` creates a child in new namespaces, `unshare()` moves the calling process into new ones, and `setns()` joins an existing one. `mc` uses `clone()`.

## clone

`fork()` is a special case of `clone()`. The glibc wrapper takes a function to run in the child, a stack for it, flags, and an argument for the function:

```c
    int flags = CLONE_NEWUTS | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWIPC | SIGCHLD;
    if (!cfg->share_network) {
        flags |= CLONE_NEWNET;
    }
    if (cfg->user_namespace) {
        flags |= CLONE_NEWUSER; /* created first, so it owns the others */
    }
    pid_t pid = clone(child_main, stack + CHILD_STACK, flags, &args);
```

The low byte of the flags is the signal the kernel sends the parent when the child ends. With `SIGCHLD` there, the child behaves like a forked child, and `waitpid` works on it as usual.

Without `CLONE_VM` the child gets a copy of the parent's memory, as with `fork()`. Even so, `clone()` needs a stack to run the child function on, and it wants the top of it, because stacks grow down on x86-64 and arm64:

```c
    /* The child runs on its own stack; clone() takes the top of it, since
     * stacks grow down on x86-64 and arm64. */
    char *stack = mmap(
        NULL, CHILD_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
```

The stack lives only until the child execs the command, which replaces its whole address space. 1 MiB is plenty for `child_main`.

The child's argument is a pointer to a struct on the parent's stack. That is safe for the same reason: the child has its own copy of the parent's memory, taken at the moment of the clone, so the pointer is valid in the child and nothing the parent does later can change what it points to.

```c
/* Everything the child needs; clone() copies the parent's memory, so the
 * child sees this as it was at the moment of the clone. */
typedef struct {
    const config_t *cfg;
    int go_fd;           /* read end: the parent writes one byte when ready */
    int go_write_fd;     /* the parent's end, which the child must close */
    int error_fd;        /* write end: a message if setup fails (close-on-exec) */
    const char *scratch; /* -O: an empty directory for the upper layer */
} child_args_t;
```

## PID 1

In a new PID namespace the first process is PID 1, the init process of that namespace. The probe confirms it:

```text
$ mc run rootfs /bin/probe pid
pid 1 ppid 0
```

`getppid()` returns 0 because the parent, `mc`, is outside the namespace: from inside, it has no PID at all. From outside, the child is an ordinary process with an ordinary PID, which is the one `clone()` returned to `mc`. A process in a nested PID namespace has a PID in each namespace up to the root.

Being PID 1 comes with three duties and privileges that matter to containers:

- **Orphans come to it.** When a process in the namespace dies, its children are reparented to PID 1, which must reap them with `wait()` or they stay as zombies. A shell or a real init does this; the probe does not need to, since it starts no grandchildren. Docker's `--init` flag exists because many programs are not written to be PID 1.
- **Signals it has no handler for are ignored**, if they are sent from inside the namespace. A `kill -TERM 1` inside the container does nothing unless the program installed a handler. `SIGKILL` and `SIGSTOP` from the parent namespace are always delivered.
- **When it exits, the namespace ends.** The kernel sends `SIGKILL` to every other process in it. `mc` relies on this: once `waitpid` returns for PID 1, the container's cgroup is empty and can be removed.

## The host name

With its own UTS namespace, the child can call `sethostname` without changing the host's name:

```c
    if (sethostname(cfg->hostname, strlen(cfg->hostname)) != 0) {
        child_fail(a->error_fd, "sethostname");
    }
```

The integration test checks both sides: the probe prints `box`, and the host's own name is the same before and after.

## Waiting for the go signal

The child must not run the command until it is in the cgroup, or the command could allocate memory or fork before the limits apply. But the parent can only put it in the cgroup once it has a PID, which is after `clone()` returns. So the child starts by waiting for the parent to say go, by reading one byte from a pipe:

```c
    /* Wait until the parent has put us in the cgroup: the limits must
     * apply before the command starts, not some time after. */
    char go;
    close(a->go_write_fd); /* else the read below could never see EOF */
    if (read(a->go_fd, &go, 1) != 1) {
        child_fail(a->error_fd, "waiting for the parent");
    }
    close(a->go_fd);
```

The `close` before the `read` matters. `clone()` copies the parent's file descriptors along with its memory, so the child holds both ends of the pipe. A read from a pipe returns end-of-file only when every write end is closed, so if the child kept its copy of the write end and `mc` died before writing, the child would wait forever. With its own copy closed, the child sees end-of-file and gives up.

The pipe is also created with `O_CLOEXEC`, so neither end survives the `exec`. Without that, the command in the container would start with an extra, meaningless file descriptor. The integration test lists `/proc/self/fd` inside the container to check that only 0, 1, and 2 are open (plus the probe's own directory handle).

Since Linux 5.7 there is a shorter way: `clone3()` with `CLONE_INTO_CGROUP` creates the child directly inside a cgroup. glibc has no wrapper for `clone3`, and the pipe works on every kernel with cgroup v2, so `mc` uses the pipe.
