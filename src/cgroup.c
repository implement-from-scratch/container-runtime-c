#include "cgroup.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int write_file(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return -1;
    }
    size_t len = strlen(value);
    ssize_t n = write(fd, value, len);
    int saved = errno;
    close(fd);
    errno = saved;
    return n == (ssize_t)len ? 0 : -1;
}

static int read_file(const char *path, char *buf, size_t len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    ssize_t n = read(fd, buf, len - 1);
    close(fd);
    if (n < 0) {
        return -1;
    }
    buf[n] = '\0';
    return 0;
}

/*
 * A controller can be used in a cgroup only if its parent lists it in
 * cgroup.subtree_control. Enable each controller the parent offers (in
 * cgroup.controllers) that is not yet enabled; asking for one that is
 * already on is harmless, and one the kernel lacks is skipped.
 */
static void enable_controllers(const char *dir)
{
    char path[600];
    char available[256] = "";
    snprintf(path, sizeof(path), "%s/cgroup.controllers", dir);
    read_file(path, available, sizeof(available));
    snprintf(path, sizeof(path), "%s/cgroup.subtree_control", dir);
    const char *wanted[] = {"memory", "pids", "cpu"};
    for (size_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
        if (strstr(available, wanted[i]) != NULL) {
            char cmd[16];
            snprintf(cmd, sizeof(cmd), "+%s", wanted[i]);
            write_file(path, cmd);
        }
    }
}

static int make_dir(const char *path)
{
    if (mkdir(path, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

int cgroup_create(cgroup_t *cg, const char *root, const char *name)
{
    char parent[512];
    if (snprintf(parent, sizeof(parent), "%s/minicontainer", root) >= (int)sizeof(parent) ||
        snprintf(cg->path, sizeof(cg->path), "%s/%s", parent, name) >= (int)sizeof(cg->path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    enable_controllers(root);
    if (make_dir(parent) != 0) {
        return -1;
    }
    enable_controllers(parent);
    return make_dir(cg->path);
}

int cgroup_write(const cgroup_t *cg, const char *file, const char *value)
{
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", cg->path, file);
    return write_file(path, value);
}

int cgroup_read(const cgroup_t *cg, const char *file, char *buf, size_t len)
{
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", cg->path, file);
    return read_file(path, buf, len);
}

long long cgroup_read_key(const cgroup_t *cg, const char *file, const char *key)
{
    char buf[1024];
    if (cgroup_read(cg, file, buf, sizeof(buf)) != 0) {
        return -1;
    }
    size_t klen = strlen(key);
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (strncmp(line, key, klen) == 0 && line[klen] == ' ') {
            long long v = -1;
            sscanf(line + klen + 1, "%lld", &v);
            return v;
        }
    }
    return -1;
}

int cgroup_add_process(const cgroup_t *cg, pid_t pid)
{
    char value[32];
    snprintf(value, sizeof(value), "%d", (int)pid);
    return cgroup_write(cg, "cgroup.procs", value);
}

int cgroup_destroy(const cgroup_t *cg)
{
    /* A cgroup directory is removed with rmdir even though it appears to
     * contain files: they are the kernel's interface, not real files. In a
     * test directory they are real, so remove them first. */
    const char *files[] = {"cgroup.procs", "memory.max", "pids.max", "cpu.max", "memory.events"};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        char path[600];
        snprintf(path, sizeof(path), "%s/%s", cg->path, files[i]);
        unlink(path); /* fails harmlessly on a real cgroup */
    }
    return rmdir(cg->path);
}
