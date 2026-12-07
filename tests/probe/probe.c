/* probe: the program the tests run inside a container. It is linked
 * statically, so the root filesystem needs nothing but this file. Each
 * command prints one fact about the world it can see. */
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int cmd_ls(const char *dir)
{
    DIR *d = opendir(dir);
    if (d == NULL) {
        printf("cannot open %s\n", dir);
        return 1;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] != '.') {
            printf("%s\n", e->d_name);
        }
    }
    closedir(d);
    return 0;
}

/* Interface names from /proc/net/dev, and whether each is up. */
static int cmd_net(void)
{
    FILE *f = fopen("/proc/net/dev", "r");
    if (f == NULL) {
        printf("no /proc/net/dev\n");
        return 1;
    }
    char line[512];
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    while (fgets(line, sizeof(line), f)) {
        char *colon = strchr(line, ':');
        if (colon == NULL) {
            continue;
        }
        *colon = '\0';
        char *name = line;
        while (*name == ' ') {
            name++;
        }
        struct ifreq ifr;
        memset(&ifr, 0, sizeof(ifr));
        snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%.15s", name); /* IFNAMSIZ - 1 */
        int up = s >= 0 && ioctl(s, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP);
        printf("%s %s\n", name, up ? "up" : "down");
    }
    fclose(f);
    return 0;
}

/* Allocates and touches MiB by MiB, printing progress, until it has n.
 * The blocks are kept in a global array and written through a volatile
 * pointer: otherwise an optimizing compiler (clang does) may see that the
 * memory is never read and remove the allocation altogether. */
#define MAX_BLOCKS 4096
static char *g_blocks[MAX_BLOCKS];

static int cmd_alloc(int n)
{
    for (int i = 1; i <= n && i <= MAX_BLOCKS; i++) {
        char *p = malloc(1 << 20);
        if (p == NULL) {
            printf("malloc failed at %d MiB\n", i);
            return 1;
        }
        g_blocks[i - 1] = p;
        volatile char *v = p;
        for (int off = 0; off < (1 << 20); off += 4096) {
            v[off] = 1; /* one write per page puts the page in memory */
        }
        if (i % 16 == 0) {
            printf("allocated %d MiB\n", i);
            fflush(stdout);
        }
    }
    printf("allocated all %d MiB\n", n);
    return 0;
}

/* Starts up to n children that wait; reports how many fork() allowed. */
static int cmd_forks(int n)
{
    int fds[2];
    if (pipe(fds) != 0) {
        return 1;
    }
    int started = 0;
    int err = 0;
    for (; started < n; started++) {
        pid_t pid = fork();
        if (pid < 0) {
            err = errno;
            break;
        }
        if (pid == 0) {
            char c;
            close(fds[1]);
            ssize_t r = read(fds[0], &c, 1); /* block until the parent is done */
            (void)r;
            _exit(0);
        }
    }
    close(fds[1]); /* release the children */
    while (wait(NULL) > 0) {
    }
    printf(
        "started %d of %d children%s%s\n", started, n, err ? ": " : "", err ? strerror(err) : "");
    return 0;
}

/* Spins for the given wall-clock seconds and prints the CPU time it got:
 * under a CPU limit, much less than the wall time. */
static int cmd_spin(int seconds)
{
    struct timespec start;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    volatile unsigned long n = 0;
    do {
        for (int i = 0; i < 100000; i++) {
            n++;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (now.tv_sec - start.tv_sec < seconds);
    printf("cpu %.2f wall %d\n", (double)clock() / CLOCKS_PER_SEC, seconds);
    return 0;
}

/* Prints the line of /proc/self/status that starts with key. */
static int cmd_status(const char *key)
{
    FILE *f = fopen("/proc/self/status", "r");
    if (f == NULL) {
        printf("no /proc/self/status\n");
        return 1;
    }
    char line[256];
    size_t klen = strlen(key);
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, klen) == 0 && line[klen] == ':') {
            char *v = line + klen + 1;
            while (*v == ' ' || *v == '\t') {
                v++;
            }
            printf("%s %s", key, v);
        }
    }
    fclose(f);
    return 0;
}

/* Prints a file, or why it could not be read. */
static int cmd_cat(const char *path)
{
    FILE *f = fopen(path, "r");
    if (f == NULL) {
        printf("cannot open %s: %s\n", path, strerror(errno));
        return 1;
    }
    char buf[512];
    size_t n;
    size_t total = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        fwrite(buf, 1, n, stdout);
        total += n;
    }
    fclose(f);
    if (total == 0) {
        printf("(empty)\n");
    }
    return 0;
}

/* Writes text to a file and reports whether it could. */
static int cmd_write(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (f == NULL) {
        printf("cannot write %s: %s\n", path, strerror(errno));
        return 1;
    }
    fprintf(f, "%s\n", text);
    fclose(f);
    printf("wrote %s\n", path);
    return 0;
}

/* Tries things a hardened container must not be able to do. */
static int cmd_try(const char *what)
{
    long r;
    if (strcmp(what, "mount") == 0) {
        r = mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    } else if (strcmp(what, "keyctl") == 0) {
        /* KEYCTL_GET_KEYRING_ID of the session keyring: harmless, and
         * allowed without any capability, so only seccomp stops it. */
        r = syscall(SYS_keyctl, 0, -3, 0);
    } else if (strcmp(what, "sethostname") == 0) {
        r = sethostname("other", 5);
    } else {
        printf("unknown\n");
        return 2;
    }
    printf("%s: %s\n", what, r < 0 ? strerror(errno) : "allowed");
    return 0;
}

/* Connects to a TCP server and sends one line. */
static int cmd_connect(const char *ip, int port)
{
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((unsigned short)port)};
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        printf("bad address\n");
        return 1;
    }
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0 || connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        printf("connect: %s\n", strerror(errno));
        return 1;
    }
    const char msg[] = "hello from the container\n";
    ssize_t n = write(s, msg, sizeof(msg) - 1);
    close(s);
    printf(n == (ssize_t)sizeof(msg) - 1 ? "sent\n" : "short write\n");
    return 0;
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr,
                "probe hostname|pid|uid|ls DIR|net|alloc MIB|forks N|spin SECONDS|sleep "
                "SECONDS|exit N|status KEY|cat FILE|write FILE TEXT|try mount|keyctl|sethostname|"
                "connect IP PORT\n");
        return 2;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "hostname") == 0) {
        char name[256];
        gethostname(name, sizeof(name));
        printf("%s\n", name);
    } else if (strcmp(cmd, "pid") == 0) {
        printf("pid %d ppid %d\n", (int)getpid(), (int)getppid());
    } else if (strcmp(cmd, "uid") == 0) {
        printf("uid %d\n", (int)getuid());
    } else if (strcmp(cmd, "ls") == 0 && argc > 2) {
        return cmd_ls(argv[2]);
    } else if (strcmp(cmd, "net") == 0) {
        return cmd_net();
    } else if (strcmp(cmd, "alloc") == 0 && argc > 2) {
        return cmd_alloc(atoi(argv[2]));
    } else if (strcmp(cmd, "forks") == 0 && argc > 2) {
        return cmd_forks(atoi(argv[2]));
    } else if (strcmp(cmd, "sleep") == 0 && argc > 2) {
        sleep((unsigned)atoi(argv[2]));
    } else if (strcmp(cmd, "spin") == 0 && argc > 2) {
        return cmd_spin(atoi(argv[2]));
    } else if (strcmp(cmd, "status") == 0 && argc > 2) {
        return cmd_status(argv[2]);
    } else if (strcmp(cmd, "cat") == 0 && argc > 2) {
        return cmd_cat(argv[2]);
    } else if (strcmp(cmd, "write") == 0 && argc > 3) {
        return cmd_write(argv[2], argv[3]);
    } else if (strcmp(cmd, "try") == 0 && argc > 2) {
        return cmd_try(argv[2]);
    } else if (strcmp(cmd, "connect") == 0 && argc > 3) {
        return cmd_connect(argv[2], atoi(argv[3]));
    } else if (strcmp(cmd, "exit") == 0 && argc > 2) {
        return atoi(argv[2]);
    } else {
        fprintf(stderr, "probe: unknown command\n");
        return 2;
    }
    return 0;
}
