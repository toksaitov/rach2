/* What the name cache's size costs and saves, as a guest's init: the names of
 * as many files as Steam has, asked for one by one as realpath asks, twice,
 * with a copy of the tree made and walked between as pressure-vessel makes its
 * container's; then an fsync and a sync beside the names that are kept, and
 * the unmount that forgets them. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DIRS 137
#define FILES 100

static void fail(const char *what)
{
    printf("FAIL %s: %s\n", what, strerror(errno));
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/** The value of `name` in /proc/stat. */
static long counter(const char *name)
{
    char line[4096];
    long v = -1;
    FILE *f = fopen("/proc/stat", "r");

    while (f && fgets(line, sizeof(line), f))
        if (!strncmp(line, name, strlen(name)) && line[strlen(name)] == ' ')
            v = atol(line + strlen(name));
    if (f)
        fclose(f);
    return v;
}

static void tree(const char *top)
{
    char p[300];
    int i, j, fd;

    snprintf(p, sizeof(p), "/mnt/%s", top);
    if (mkdir(p, 0755))
        fail(p);
    for (i = 0; i < DIRS; i++) {
        snprintf(p, sizeof(p), "/mnt/%s/directory%d", top, i);
        if (mkdir(p, 0755))
            fail(p);
        for (j = 0; j < FILES; j++) {
            snprintf(p, sizeof(p), "/mnt/%s/directory%d/libexample%d.so.%d", top, i, j, i);
            fd = open(p, O_CREAT | O_RDWR, 0644);
            if (fd < 0 || close(fd))
                fail(p);
        }
    }
}

/** Ask for each file of `top` as realpath does. */
static void ask(const char *what, const char *top)
{
    char p[300], buf[300];
    long misses = counter("namecache_misses");
    double t = now();
    int i, j;

    for (i = 0; i < DIRS; i++)
        for (j = 0; j < FILES; j++) {
            if (!getcwd(buf, sizeof(buf)))
                fail("getcwd");
            snprintf(p, sizeof(p), "/mnt/%s/directory%d", top, i);
            if (readlink(p, buf, sizeof(buf)) >= 0 || errno != EINVAL)
                fail(p);
            snprintf(p, sizeof(p), "/mnt/%s/directory%d/libexample%d.so.%d", top, i, j, i);
            if (readlink(p, buf, sizeof(buf)) >= 0 || errno != EINVAL)
                fail(p);
        }
    t = now() - t;
    printf("ROW %s: %.1f ms, %.2f us a file, %ld misses, %ld names kept\n", what, t,
           t * 1000 / DIRS / FILES, counter("namecache_misses") - misses, counter("namecache_entries"));
}

/** Link every file of `from` below `to`, by descriptors, and ask for it. */
static void copy(const char *from, const char *to)
{
    char p[300];
    struct stat st;
    double t = now();
    int i, j, a, b;

    snprintf(p, sizeof(p), "/mnt/%s", to);
    if (mkdir(p, 0755))
        fail(p);
    for (i = 0; i < DIRS; i++) {
        snprintf(p, sizeof(p), "/mnt/%s/directory%d", to, i);
        if (mkdir(p, 0755) || (b = open(p, O_PATH | O_DIRECTORY)) < 0)
            fail(p);
        snprintf(p, sizeof(p), "/mnt/%s/directory%d", from, i);
        if ((a = open(p, O_PATH | O_DIRECTORY)) < 0)
            fail(p);
        for (j = 0; j < FILES; j++) {
            snprintf(p, sizeof(p), "libexample%d.so.%d", j, i);
            if (linkat(a, p, b, p, 0) || fstatat(b, p, &st, 0) || st.st_nlink != 2)
                fail(p);
        }
        close(a), close(b);
    }
    printf("ROW a copy by links: %.1f ms, %ld names kept\n", now() - t, counter("namecache_entries"));
}

static int cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return (x > y) - (x < y);
}

/** The middle time of an fsync of one small write, and of a sync. */
static void saves(const char *what)
{
    double f[101], s[21], t;
    int fd = open("/mnt/saved", O_CREAT | O_RDWR | O_APPEND, 0644), i;

    if (fd < 0)
        fail("saved");
    for (i = 0; i < 101; i++) {
        if (write(fd, "x", 1) != 1)
            fail("write");
        t = now();
        if (fsync(fd))
            fail("fsync");
        f[i] = now() - t;
    }
    for (i = 0; i < 21; i++) {
        if (write(fd, "x", 1) != 1)
            fail("write");
        t = now();
        sync();
        s[i] = now() - t;
    }
    qsort(f, 101, sizeof(f[0]), cmp), qsort(s, 21, sizeof(s[0]), cmp);
    printf("ROW %s: fsync %.3f ms, sync %.3f ms, %ld names kept\n", what, f[50], s[10],
           counter("namecache_entries"));
    close(fd);
}

int main(void)
{
    double t;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (mount("proc", "/proc", "proc", 0, NULL) || mount("/dev/disk1", "/mnt", "ext2", 0, NULL))
        fail("mount");
    tree("steam"), tree("runtime"), tree("other");
    sync();
    if (umount("/mnt") || mount("/dev/disk1", "/mnt", "ext2", 0, NULL))
        fail("mount again");
    saves("few names");
    ask("first, from the disk", "steam");
    ask("at once again", "steam");
    copy("runtime", "copy");
    ask("after the copy", "steam");
    ask("the copy", "copy");
    ask("after both", "steam");
    ask("another tree", "other");
    ask("last", "steam");
    saves("many names");
    t = now();
    if (umount("/mnt"))
        fail("umount");
    printf("ROW unmount: %.1f ms, %ld names kept\n", now() - t, counter("namecache_entries"));
    if (mount("/dev/disk1", "/mnt", "ext2", 0, NULL))
        fail("mount a third time");
    ask("after the unmount", "copy");
    if (umount("/mnt"))
        fail("umount");
    puts("NAMES DONE");
    sync();
    reboot(RB_POWER_OFF);
    return 1;
}
