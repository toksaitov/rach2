/* Measure one thread's cached pathname and descriptor calls as guest init. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOOPS 12000
#define REPEATS 5
#define BATCH 64

/** End the disposable guest on a failed operation. */
static void fail(const char *what)
{
    perror(what);
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

/** Make a directory when it does not already exist. */
static void dir(const char *path)
{
    if (mkdir(path, 0755) && errno != EEXIST)
        fail(path);
}

/** Make a regular file and symbolic link at each depth. */
static void tree(const char *root)
{
    char path[256], file[280], link[280];
    int i, fd;
    strcpy(path, root);
    dir(path);
    for (i = 2; i <= 10; i++) {
        snprintf(file, sizeof(file), "%s/file", path);
        snprintf(link, sizeof(link), "%s/link", path);
        fd = open(file, O_CREAT | O_RDWR, 0644);
        if (fd < 0 || close(fd)) fail(file);
        if (symlink("file", link) && errno != EEXIST) fail(link);
        if (i < 10) {
            strcat(path, "/d");
            dir(path);
        }
    }
}

/** Read the monotonic clock in nanoseconds. */
static long long ns(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) fail("clock");
    return (long long)t.tv_sec * 1000000000LL + t.tv_nsec;
}

/** Compare two durations for the median. */
static int cmp(const void *a, const void *b)
{
    long long x = *(const long long *)a, y = *(const long long *)b;
    return (x > y) - (x < y);
}

static const char *ops[] = {"open+close", "openat+close", "stat", "lstat", "access", "readlink", "fstat", "close", "gettid"};

/** Warm a path, then measure batches of one operation and report their median. */
static void row(const char *fs, int depth, const char *path, int op, int missing)
{
    char parent[256], buf[4096];
    const char *name = path;
    int dfd = AT_FDCWD, file = -1, fd, i, j, k, rc, fds[BATCH];
    long long times[REPEATS], a, sum;
    struct stat st;
    if (op == 1) {
        strcpy(parent, path);
        char *slash = strrchr(parent, '/');
        *slash = 0;
        name = strrchr(path, '/') + 1;
        dfd = open(parent, O_RDONLY | O_DIRECTORY);
        if (dfd < 0) { printf("SKIP %s %d %s %s\n", fs, depth, ops[op], path); return; }
    }
    if (op == 6) {
        file = open(path, O_RDONLY);
        if (file < 0) fail(path);
    }
    for (j = -1; j < REPEATS; j++) {
        sum = 0;
        for (i = 0; i < LOOPS / BATCH; i++) {
            if (op == 7) for (k = 0; k < BATCH; k++) {
                fds[k] = open(path, O_RDONLY);
                if (fds[k] < 0) fail(path);
            }
            a = ns();
            for (k = 0; k < BATCH; k++) {
                switch (op) {
                case 0: case 1:
                    fd = openat(dfd, name, O_RDONLY);
                    rc = fd < 0 ? fd : close(fd); break;
                case 2: rc = stat(path, &st); break;
                case 3: rc = lstat(path, &st); break;
                case 4: rc = access(path, R_OK); break;
                case 5: rc = readlink(path, buf, sizeof(buf)); break;
                case 6: rc = fstat(file, &st); break;
                case 7: rc = close(fds[k]); break;
                default: rc = syscall(SYS_gettid); break;
                }
                if (missing ? (rc != -1 || errno != ENOENT) : rc < 0) fail(path);
            }
            sum += ns() - a;
        }
        if (j >= 0) times[j] = sum;
    }
    qsort(times, REPEATS, sizeof(times[0]), cmp);
    printf("ROW %s %d %s %s %.3f\n", fs, depth, missing ? "miss" : "hit", ops[op], (double)times[REPEATS/2] / (LOOPS/BATCH*BATCH) / 1000.0);
    if (file >= 0) close(file);
    if (dfd != AT_FDCWD) close(dfd);
}

/** Measure the three depths of a file system. */
static void volume(const char *fs, const char *root)
{
    char dirpath[256], path[280];
    int d, op;
    strcpy(dirpath, root);
    for (d = 2; d <= 10; d++) {
        if (d == 2 || d == 5 || d == 10) {
#ifdef PROFILE_STEPS
            for (op = 0; op <= 4; op += 2) {
#else
            for (op = 0; op < 8; op++) {
#endif
                snprintf(path, sizeof(path), "%s/%s", dirpath, op == 5 ? "link" : "file");
                row(fs, d, path, op, 0);
                if (op < 6) {
                    snprintf(path, sizeof(path), "%s/miss", dirpath);
                    row(fs, d, path, op, 1);
                }
            }
        }
        strcat(dirpath, "/d");
    }
}

/** Measure an existing synthetic path and an absent sibling. */
static void synthetic(const char *fs, int depth, const char *parent, const char *file, int link)
{
    char path[256];
    struct stat st;
    int op;
    snprintf(path, sizeof(path), "%s/%s", parent, file);
    if (lstat(path, &st)) { printf("SKIP %s %s\n", fs, path); return; }
    for (op = 0; op < 8; op++) {
        if (op == 5 && !link) continue;
        snprintf(path, sizeof(path), "%s/%s", parent, file);
        row(fs, depth, path, op, 0);
        if (op < 6) {
            snprintf(path, sizeof(path), "%s/miss6879", parent);
            row(fs, depth, path, op, 1);
        }
    }
}

/** Mount the disposable volumes, measure the calls, and shut down. */
int main(int argc, char **argv)
{
    (void)argv;
    (void)argc;
    setvbuf(stdout, NULL, _IONBF, 0);
#ifdef BWRAP_PATH
    if (argc == 1) {
        int status;
        pid_t child;
        dir("/proc");
        dir("/tmp");
        if (mount("proc", "/proc", "proc", 0, NULL)) fail("proc");
        tree("/ext");
        child = fork();
        if (child < 0) fail("fork");
        if (child == 0) {
            execl(BWRAP_PATH, "bwrap", "--unshare-pid", "--tmpfs", "/",
                  "--bind", "/ext", "/ext", "--ro-bind", "/nix", "/nix",
                  "--dev", "/dev", "--proc", "/proc", "--dir", "/mem",
                  "--ro-bind", "/sbin/init", "/measure", "--", "/measure", "child",
                  (char *)NULL);
            perror("bwrap");
            _exit(1);
        }
        if (waitpid(child, &status, 0) != child) fail("wait bwrap");
        if (status != 0) {
            fprintf(stderr, "bwrap child: status %d\n", status);
            sync(); reboot(RB_POWER_OFF); return 1;
        }
        puts("MEASURE DONE");
        sync(); reboot(RB_POWER_OFF); return 1;
    }
    tree("/mem");
    puts("BWRAP ROOT");
#elif defined(CONTAINER_ROOT)
    dir("/ext");
    tree("/ext");
    if (unshare(CLONE_NEWNS)) fail("unshare mount namespace");
    dir("/box");
    if (mount("tmpfs", "/box", "tmpfs", 0, NULL)) fail("tmpfs root");
    dir("/box/ext");
    if (mount("/ext", "/box/ext", NULL, MS_BIND, NULL)) fail("ext2 bind");
    tree("/box/mem");
    if (chroot("/box") || chdir("/")) fail("chroot");
    puts("TMPFS ROOT");
#else
    dir("/proc"); dir("/sys"); dir("/mem"); dir("/ext"); dir("/ovl");
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    if (mount("tmpfs", "/mem", "tmpfs", 0, NULL)) fail("tmpfs");
    tree("/ext"); tree("/mem");
    dir("/mem/upper"); dir("/mem/work");
    if (mount("overlay", "/ovl", "overlay", 0, "lowerdir=/ext,upperdir=/mem/upper,workdir=/mem/work")) fail("overlay");
#endif
#ifdef PROFILE_RELATIVE
    row("ext2", 10, "/ext/d/d/d/d/d/d/d/d/file", 1, 0);
    row("ext2", 10, "/ext/d/d/d/d/d/d/d/d/miss", 1, 1);
#elif defined(PROFILE_ABSOLUTE)
    row("ext2", 10, "/ext/d/d/d/d/d/d/d/d/file", 0, 0);
    row("tmpfs", 10, "/mem/d/d/d/d/d/d/d/d/file", 0, 0);
#elif defined(PROFILE_STEPS)
    volume("ext2", "/ext");
    volume("tmpfs", "/mem");
#else
    row("entry", 0, "/ext/file", 8, 0);
    volume("ext2", "/ext"); volume("tmpfs", "/mem"); volume("overlay", "/ovl");
    synthetic("proc", 2, "/proc", "version", 0);
    synthetic("proc", 5, "/proc/self/task/1", "status", 0);
    synthetic("proc", 3, "/proc/self", "exe", 1);
    synthetic("sys", 2, "/sys", "kernel", 0);
    synthetic("sys", 5, "/sys/devices/system/cpu", "online", 0);
    synthetic("sys", 8, "/sys/devices/system/cpu/cpu0/cache/index0", "size", 0);
#endif
#ifdef BWRAP_PATH
    puts("BWRAP MEASURE DONE");
    return 0;
#else
    puts("MEASURE DONE");
    sync(); reboot(RB_POWER_OFF); return 1;
#endif
}
