/* Unit tests for src/cgroup.c, against an ordinary directory standing in
 * for /sys/fs/cgroup (so they need no root). */
#include "cgroup.h"
#include "check.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_root[] = "/tmp/mc-cgroup-test-XXXXXX";

static void write_root_file(const char *name, const char *text)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", g_root, name);
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    fputs(text, f);
    fclose(f);
}

int main(void)
{
    CHECK(mkdtemp(g_root) != NULL);
    write_root_file("cgroup.controllers", "cpuset cpu io memory pids\n");

    cgroup_t cg;
    CHECK(cgroup_create(&cg, g_root, "mc-42") == 0);
    char expect[256];
    snprintf(expect, sizeof(expect), "%s/minicontainer/mc-42", g_root);
    CHECK(strcmp(cg.path, expect) == 0);
    struct stat st;
    CHECK(stat(cg.path, &st) == 0 && S_ISDIR(st.st_mode));

    /* Controllers were requested in the root's subtree_control (here the
     * last write wins, since it is a plain file). */
    char buf[256];
    cgroup_t root = {.path = ""};
    snprintf(root.path, sizeof(root.path), "%s", g_root);
    CHECK(cgroup_read(&root, "cgroup.subtree_control", buf, sizeof(buf)) == 0);
    CHECK(strcmp(buf, "+cpu") == 0);

    CHECK(cgroup_write(&cg, "memory.max", "33554432") == 0);
    CHECK(cgroup_read(&cg, "memory.max", buf, sizeof(buf)) == 0 && strcmp(buf, "33554432") == 0);
    CHECK(cgroup_add_process(&cg, 1234) == 0);
    CHECK(cgroup_read(&cg, "cgroup.procs", buf, sizeof(buf)) == 0 && strcmp(buf, "1234") == 0);

    /* Flat keyed files, like memory.events. */
    CHECK(cgroup_write(&cg, "memory.events", "low 0\nhigh 0\nmax 12\noom 2\noom_kill 1\n") == 0);
    CHECK(cgroup_read_key(&cg, "memory.events", "oom_kill") == 1);
    CHECK(cgroup_read_key(&cg, "memory.events", "max") == 12);
    CHECK(cgroup_read_key(&cg, "memory.events", "oom") == 2); /* not confused with oom_kill */
    CHECK(cgroup_read_key(&cg, "memory.events", "missing") == -1);
    CHECK(cgroup_read_key(&cg, "nonexistent", "x") == -1);

    CHECK(cgroup_destroy(&cg) == 0);
    CHECK(stat(cg.path, &st) != 0);

    /* Clean up the stand-in hierarchy. */
    char path[300];
    snprintf(path, sizeof(path), "%s/minicontainer/cgroup.subtree_control", g_root);
    unlink(path);
    snprintf(path, sizeof(path), "%s/minicontainer", g_root);
    CHECK(rmdir(path) == 0);
    snprintf(path, sizeof(path), "%s/cgroup.subtree_control", g_root);
    unlink(path);
    snprintf(path, sizeof(path), "%s/cgroup.controllers", g_root);
    unlink(path);
    CHECK(rmdir(g_root) == 0);
    printf("cgroup tests passed\n");
    return 0;
}
