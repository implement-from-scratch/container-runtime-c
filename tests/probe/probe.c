/* probe: the program the tests run inside a container. It is linked
 * statically, so the root filesystem needs nothing but this file. Each
 * command prints one fact about the world it can see. */
#include <dirent.h>
#include <errno.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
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

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr,
                "probe hostname|pid|uid|ls DIR|net|alloc MIB|forks N|spin SECONDS|sleep "
                "SECONDS|exit N\n");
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
    } else if (strcmp(cmd, "exit") == 0 && argc > 2) {
        return atoi(argv[2]);
    } else {
        fprintf(stderr, "probe: unknown command\n");
        return 2;
    }
    return 0;
}
