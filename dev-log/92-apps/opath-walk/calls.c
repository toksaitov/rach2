/* Count and time the calls of a component-by-component library lookup. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 3000
#define PFLAGS (O_PATH | O_NOFOLLOW | O_CLOEXEC)

struct row {
    const char *call;
    int flags;
    int relative;
    unsigned count;
    unsigned long long elapsed;
};

static struct row rows[] = {
    {"openat", PFLAGS | O_DIRECTORY, 0, 0, 0},
    {"openat", PFLAGS | O_DIRECTORY, 1, 0, 0},
    {"openat", PFLAGS, 1, 0, 0},
    {"readlinkat", 0, 1, 0, 0},
    {"fstatat", AT_EMPTY_PATH, 1, 0, 0},
    {"openat", O_RDONLY | O_CLOEXEC, 1, 0, 0},
    {"read", 0, -1, 0, 0},
    {"close", 0, -1, 0, 0},
};

/** Print the failed operation and stop the disposable guest. */
static void fail(const char *what)
{
    printf("FAIL %s: %s\n", what, strerror(errno));
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

/** Read the monotonic guest clock in nanoseconds. */
static unsigned long long ns(void)
{
    struct timespec t;

    if (clock_gettime(CLOCK_MONOTONIC, &t))
        fail("clock");
    return (unsigned long long)t.tv_sec * 1000000000 + t.tv_nsec;
}

#define CALL(i, result, expr) do { \
    unsigned long long begin = ns(); \
    (result) = (expr); \
    rows[i].elapsed += ns() - begin; \
    rows[i].count++; \
} while (0)

/** Make the synthetic library tree with a link to a regular file. */
static void fixture(const char *base)
{
    char p[256];
    int fd;

    snprintf(p, sizeof(p), "%s/usr", base);
    if (mkdir(p, 0755))
        fail(p);
    snprintf(p, sizeof(p), "%s/usr/lib", base);
    if (mkdir(p, 0755))
        fail(p);
    snprintf(p, sizeof(p), "%s/usr/lib/libfoo.so.1", base);
    fd = open(p, O_WRONLY | O_CREAT, 0644);
    if (fd < 0 || write(fd, "ELF", 3) != 3 || close(fd))
        fail(p);
    snprintf(p, sizeof(p), "%s/usr/lib/libfoo.so", base);
    if (symlink("libfoo.so.1", p))
        fail(p);
}

/** Walk directory components and inspect the symbolic link and its target. */
static void lookup(const char *base)
{
    struct stat st;
    char link[32], header[3];
    int fd[5], rc, i;

    CALL(0, fd[0], openat(AT_FDCWD, base, PFLAGS | O_DIRECTORY));
    if (fd[0] < 0)
        fail(base);
    CALL(1, fd[1], openat(fd[0], "usr", PFLAGS | O_DIRECTORY));
    if (fd[1] < 0)
        fail("usr");
    CALL(1, fd[2], openat(fd[1], "lib", PFLAGS | O_DIRECTORY));
    if (fd[2] < 0)
        fail("lib");
    CALL(2, fd[3], openat(fd[2], "libfoo.so", PFLAGS));
    if (fd[3] < 0)
        fail("libfoo.so");
    CALL(3, rc, readlinkat(fd[3], "", link, sizeof(link) - 1));
    if (rc < 0)
        fail("readlinkat");
    link[rc] = 0;
    CALL(4, rc, fstatat(fd[3], "", &st, AT_EMPTY_PATH));
    if (rc || !S_ISLNK(st.st_mode))
        fail("link stat");
    CALL(2, fd[4], openat(fd[2], link, PFLAGS));
    if (fd[4] < 0)
        fail(link);
    CALL(4, rc, fstatat(fd[4], "", &st, AT_EMPTY_PATH));
    if (rc || !S_ISREG(st.st_mode))
        fail("file stat");
    CALL(7, rc, close(fd[4]));
    if (rc)
        fail("path close");
    CALL(5, fd[4], openat(fd[2], link, O_RDONLY | O_CLOEXEC));
    if (fd[4] < 0)
        fail("file open");
    CALL(6, rc, read(fd[4], header, sizeof(header)));
    if (rc != sizeof(header) || memcmp(header, "ELF", 3))
        fail("file read");
    for (i = 4; i >= 0; i--) {
        CALL(7, rc, close(fd[i]));
        if (rc)
            fail("close");
    }
}

/** Warm the names, count the calls and report their elapsed time. */
static void measure(const char *base)
{
    unsigned i;

    for (i = 0; i < 100; i++)
        lookup(base);
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        rows[i].count = 0;
        rows[i].elapsed = 0;
    }
    for (i = 0; i < ROUNDS; i++)
        lookup(base);
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++)
        printf("ROW %s %s %#x %d %u %.3f\n", base, rows[i].call, rows[i].flags,
               rows[i].relative, rows[i].count,
               (double)rows[i].elapsed / rows[i].count / 1000);
}

static atomic_int running, ready;

/** Do other file calls in the container while the measured thread runs. */
static void *pressure(void *unused)
{
    int fd;
    char c;

    (void)unused;
    atomic_fetch_add(&ready, 1);
    while (atomic_load(&running)) {
        fd = open("/mem/usr/lib/libfoo.so", O_RDONLY);
        if (fd < 0 || read(fd, &c, 1) != 1 || close(fd))
            fail("pressure");
    }
    return NULL;
}

/** Measure both volumes beside three threads making file calls. */
static void with_pressure(void)
{
    pthread_t threads[3];
    unsigned i;

    atomic_store(&running, 1);
    atomic_store(&ready, 0);
    for (i = 0; i < 3; i++) {
        if (pthread_create(&threads[i], NULL, pressure, NULL))
            fail("pressure start");
    }
    while (atomic_load(&ready) != 3)
        sched_yield();
    measure("/vol");
    measure("/mem");
    atomic_store(&running, 0);
    for (i = 0; i < 3; i++) {
        if (pthread_join(threads[i], NULL))
            fail("pressure join");
    }
}

/** Check that a naming descriptor follows the requested final link only. */
static void name_checks(const char *base)
{
    char path[256], link[32];
    struct stat st;
    int fd;

    snprintf(path, sizeof(path), "%s/usr/lib/libfoo.so", base);
    fd = open(path, PFLAGS);
    if (fd < 0 || fstat(fd, &st) || !S_ISLNK(st.st_mode) ||
        readlinkat(fd, "", link, sizeof(link)) != 11 || close(fd))
        fail("nofollow link");
    fd = open(path, O_PATH | O_TRUNC | O_WRONLY);
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size != 3 || close(fd))
        fail("follow link");
    fd = open(path, PFLAGS | O_DIRECTORY);
    if (fd >= 0 || errno != ENOTDIR)
        fail("directory flag on link");
}

int main(void)
{
    int watch;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (mkdir("/vol", 0755) || mkdir("/box", 0755))
        fail("mkdir");
    fixture("/vol");
    puts("EXT2 ROOT");
    measure("/vol");
    name_checks("/vol");
    if (unshare(CLONE_NEWNS) ||
        mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) ||
        mount("tmpfs", "/box", "tmpfs", 0, NULL) ||
        mkdir("/box/vol", 0755) || mkdir("/box/mem", 0755) ||
        mount("/vol", "/box/vol", NULL, MS_BIND, NULL) ||
        chroot("/box") || chdir("/"))
        fail("container setup");
    fixture("/mem");
    puts("TMPFS ROOT");
    name_checks("/vol");
    name_checks("/mem");
    printf("COLUMNS volume call flags descriptor-relative count us/call\n");
    measure("/vol");
    measure("/mem");
    puts("PRESSURE");
    with_pressure();
    watch = inotify_init1(IN_CLOEXEC);
    if (watch < 0 || inotify_add_watch(watch, "/vol/usr", IN_ATTRIB) < 0 ||
        inotify_add_watch(watch, "/mem/usr", IN_ATTRIB) < 0)
        fail("watch");
    puts("WATCHED");
    measure("/vol");
    measure("/mem");
    puts("WATCHED PRESSURE");
    with_pressure();
    if (close(watch))
        fail("watch close");
    puts("OPATH COUNTS DONE");
    sync();
    reboot(RB_POWER_OFF);
    return 1;
}
