/*
 * syncs.c: as process 1 of a guest, the times of what writes many blocks at
 * once to the ext4 volume of the first disk, on Rach2 or on Linux.
 *
 * run.py starts it on the volume of 200,000 files of ../mount-after-cut/run.py
 * and names on the kernel's line what it does, `sw.do=` with some of these
 * letters, in this order: `b`, a file of 256 MiB and the sync behind it; `f`,
 * 20,000 files of 3,000 bytes and the sync; `c`, a change of 8,000 files'
 * modes, an fsync, which puts their inodes' blocks in the log, and the unmount,
 * which puts them in their places; `l`, 60,000 such changes after a look at each
 * file, some three times what the log holds, so that it is emptied meanwhile, and
 * an fsync; `s`, a write of 100 bytes with its fsync,
 * again and again beside a copy of 2 GiB. Each line of the result is
 * `syncs: CASE: ...` with milliseconds and the disk's writes and MiB meanwhile.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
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

#define DIRS 2000 /* the directories run.py makes, d0 and on */
#define FILES 100 /* the files in each, f0 and on */
#define MOST 20000

static char block[1 << 20];
static double times[MOST];
static const char *dev;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void need(int ok, const char *what)
{
    if (!ok) {
        printf("syncs: %s: %s\n", what, strerror(errno));
        reboot(RB_POWER_OFF);
    }
}

/** The writes the disk has ended and their sectors. */
static void disk_counts(long out[2])
{
    char text[8192], *p;
    int fd = open("/proc/diskstats", O_RDONLY);
    ssize_t n = fd >= 0 ? read(fd, text, sizeof(text) - 1) : -1;

    need(n > 0, "/proc/diskstats");
    close(fd);
    text[n] = 0;
    p = strstr(text, " vda ");
    p = p ? p : strstr(text, " disk0 ");
    need(p && sscanf(p, " %*s %*s %*s %*s %*s %ld %*s %ld", &out[0], &out[1]) == 2, "the disk's line");
}

/** End the case `name`, whose calls took `made` ms and whose writes to the disk,
 * counted from `from` on, `wrote` ms. */
static void told(const char *name, double made, double wrote, const long from[2])
{
    long to[2];

    disk_counts(to);
    printf("syncs: %s: made in %.1f ms, on the disk in %.1f ms, %ld writes, %.1f MiB\n", name, made,
           wrote, to[0] - from[0], (to[1] - from[1]) / 2048.0);
}

static void volume_mount(void)
{
    need(mount(dev, "/mnt", "ext4", MS_NOATIME, "") == 0, "mount");
}

static void big(void)
{
    int fd = open("/mnt/big", O_CREAT | O_WRONLY, 0644), i;
    double at = now(), then;
    long from[2];

    disk_counts(from);
    for (i = 0; i < 256; i++)
        need(write(fd, block, sizeof(block)) == (ssize_t)sizeof(block), "big");
    then = now();
    sync();
    told("256 MiB", then - at, now() - then, from);
    close(fd);
}

static void small(void)
{
    char path[64];
    double at = now(), then;
    long from[2];
    int i, fd;

    disk_counts(from);
    for (i = 0; i < 20000; i++) {
        if (i % 200 == 0) {
            snprintf(path, sizeof(path), "/mnt/small%d", i / 200);
            need(mkdir(path, 0755) == 0, path);
        }
        snprintf(path, sizeof(path), "/mnt/small%d/f%d", i / 200, i);
        fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
        need(fd >= 0 && write(fd, block, 3000) == 3000, path);
        close(fd);
    }
    then = now();
    sync();
    told("small files", then - at, now() - then, from);
}

/** Change the modes of `count` files of no order, or only look at them, and sync
 * the last. */
static void change(int count, int look)
{
    char path[64];
    unsigned dice = 7, n;
    struct stat st;
    int i, fd;

    for (i = 0; i < count; i++) {
        dice = dice * 1103515245u + 12345u;
        n = (dice >> 8) % (DIRS * FILES);
        snprintf(path, sizeof(path), "/mnt/d%u/f%u", n / FILES, n % FILES);
        need((look ? stat(path, &st) : chmod(path, 0600 + i % 64)) == 0, path);
    }
    fd = open(path, O_RDONLY);
    need(fd >= 0 && fsync(fd) == 0, "fsync");
    close(fd);
}

static void full(void)
{
    double at;
    long from[2];

    change(60000, 1);
    disk_counts(from);
    at = now();
    change(60000, 0);
    told("a full log", now() - at, 0, from);
}

static void checkpoint(void)
{
    double at = now(), then;
    long from[2];

    change(8000, 0);
    disk_counts(from);
    then = now();
    need(umount("/mnt") == 0, "umount");
    told("checkpoint", then - at, now() - then, from);
    volume_mount();
}

static int order(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return x < y ? -1 : x > y;
}

static void beside(void)
{
    int fd = open("/mnt/beside", O_CREAT | O_WRONLY, 0644), n = 0, status = 0, i, copy;
    double at = now(), end, one;
    pid_t pid = fork();

    need(pid >= 0, "fork");
    if (pid == 0) {
        copy = open("/mnt/copy", O_CREAT | O_WRONLY, 0644);
        for (i = 0; i < 2048; i++)
            need(write(copy, block, sizeof(block)) == (ssize_t)sizeof(block), "copy");
        _exit(0);
    }
    do {
        one = now();
        need(write(fd, block, 100) == 100 && fsync(fd) == 0, "a synced write");
        times[n++] = now() - one;
        usleep(5000);
    } while (n < MOST && waitpid(pid, &status, WNOHANG) == 0);
    end = now();
    need(status == 0, "the copy");
    qsort(times, n, sizeof(times[0]), order);
    printf("syncs: fsync beside a copy: median %.2f ms, nine of ten within %.2f, the longest %.2f, "
           "%d of them, the copy %.0f ms\n",
           times[n / 2], times[n * 9 / 10], times[n - 1], n, end - at);
    close(fd);
}

int main(void)
{
    char line[1024] = "";
    char what[8] = "bfcls";
    int fd;

    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mkdir("/proc", 0755);
    mount("none", "/dev", "devtmpfs", 0, NULL);
    mount("none", "/proc", "proc", 0, NULL);
    fd = open("/dev/console", O_RDWR);
    dup2(fd, 1);
    dup2(fd, 2);
    setvbuf(stdout, NULL, _IONBF, 0);
    fd = open("/proc/cmdline", O_RDONLY);
    need(fd >= 0 && read(fd, line, sizeof(line) - 1) > 0, "the words");
    fd = open("/m/0.ko", O_RDONLY);
    if (fd >= 0)
        need(syscall(SYS_finit_module, fd, "", 0) == 0, "the disk's module");
    dev = fd >= 0 ? "/dev/vda" : "/dev/disk0";
    if (strstr(line, "sw.do="))
        sscanf(strstr(line, "sw.do="), "sw.do=%7s", what);
    memset(block, 'w', sizeof(block));
    volume_mount();
    if (strchr(what, 'b'))
        big();
    if (strchr(what, 'f'))
        small();
    if (strchr(what, 'c'))
        checkpoint();
    if (strchr(what, 'l'))
        full();
    if (strchr(what, 's'))
        beside();
    need(umount("/mnt") == 0, "umount");
    printf("syncs: done\n");
    reboot(RB_POWER_OFF);
    return 0;
}
