/* sync.c: the init of a guest that times syncfs(2) and msync(2) beside programs
 * that write without a pause, on Rach2 and on Linux, and counts what the disk
 * took during each call. The kernel's line says what to run:
 *
 *   s.fs=TYPE     the type of both volumes, ext4 unless given
 *   s.time=N      tenths of a second for each load, 40 unless given
 *   s.loads=A,B   the loads, all unless given
 *
 * A call owes the OWED bytes its own process wrote before it. A line of the
 * table has the calls made, the median and the longest in milliseconds, and the
 * KiB the volume's disk took in a call, at the median and at most. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define OWED  (2u << 20)  /* what the caller has written before each call */
#define LARGE (64u << 20) /* the large mapped file */
#define CALLS 4096

static char line[1024];
static volatile uint32_t *steps; /* of the writers, shared */
static const char *disk_a;       /* the first volume's disk, as /proc/diskstats names it */

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void bad(const char *what)
{
    printf("SYNC BAD %s: %s\n", what, strerror(errno));
}

/* The KiB written to the first volume's disk since the start. */
static uint32_t written(void)
{
    static char text[16384];
    unsigned long long sectors = 0;
    char name[32];
    int fd = open("/proc/diskstats", O_RDONLY);
    ssize_t n = read(fd, text, sizeof(text) - 1);
    char *p;

    close(fd);
    text[n > 0 ? n : 0] = 0;
    snprintf(name, sizeof(name), " %s ", disk_a);
    p = strstr(text, name);
    if (!p || sscanf(p + strlen(name), "%*u %*u %*u %*u %*u %*u %llu", &sectors) != 1) {
        bad("/proc/diskstats");
    }
    return (uint32_t)(sectors / 2);
}

static int opened(const char *path, uint32_t bytes)
{
    static char block[1 << 18];
    int fd = open(path, O_RDWR | O_CREAT, 0644);
    uint32_t at;

    for (at = 0; at < bytes; at += sizeof(block)) {
        if (pwrite(fd, block, sizeof(block), at) != sizeof(block)) {
            bad(path);
        }
    }
    return fd;
}

/* Rewrite one file of 32 MiB. */
static void stream(const char *dir, int me)
{
    static char data[1 << 18];
    char path[80];
    uint32_t i;
    int fd;

    snprintf(path, sizeof(path), "%s/stream-%d", dir, me);
    fd = opened(path, 0);
    for (i = 0;; i++) {
        data[i % sizeof(data)]++;
        if (pwrite(fd, data, sizeof(data), (off_t)(i % 128) << 18) != sizeof(data)) {
            bad(path);
        }
        steps[me]++;
    }
}

/* Make small files, rename them and remove them. */
static void files(const char *dir, int me)
{
    static char data[1 << 16];
    char a[80], b[80];
    uint32_t i;

    for (i = 0;; i++) {
        int fd;

        snprintf(a, sizeof(a), "%s/new-%d", dir, me);
        snprintf(b, sizeof(b), "%s/file-%d-%u", dir, me, i % 50);
        fd = open(a, O_RDWR | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || write(fd, data, sizeof(data)) != sizeof(data) || close(fd) != 0 ||
            rename(a, b) != 0 || (i % 5 == 0 && unlink(b) != 0)) {
            bad(b);
        }
        steps[me]++;
    }
}

/* Store in every page of the large file but the first OWED bytes. */
static void stores(const char *dir, int me)
{
    char path[80];
    uint32_t i;
    char *p;
    int fd;

    snprintf(path, sizeof(path), "%s/large", dir);
    fd = open(path, O_RDWR);
    p = mmap(NULL, LARGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        bad(path);
        _exit(1);
    }
    for (i = OWED / 4096;; i++) {
        i = i < LARGE / 4096 ? i : OWED / 4096;
        p[(size_t)i * 4096 + (size_t)me]++;
        steps[me]++;
    }
}

static const struct load {
    const char *name;
    void (*writer)(const char *dir, int me); /* two of them run */
    const char *dir;
    const char *mapped; /* the file the caller stores in and syncs by msync, or
                           NULL for one it writes and syncs by syncfs */
} loads[] = {
    { "syncfs-alone", NULL, NULL, NULL },
    { "syncfs-stream", stream, "/a", NULL },
    { "syncfs-files", files, "/a", NULL },
    { "syncfs-stores", stores, "/a", NULL },
    { "syncfs-other-volume", stream, "/b", NULL },
    { "msync-alone", NULL, NULL, "/a/large" },
    { "msync-stream", stream, "/a", "/a/large" },
    { "msync-files", files, "/a", "/a/large" },
    { "msync-stores", stores, "/a", "/a/large" },
};

static int by_value(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

    return x < y ? -1 : x > y;
}

static void run(const struct load *l, double seconds)
{
    static uint32_t ms[CALLS], kib[CALLS];
    pid_t pid[2] = { 0, 0 };
    uint32_t n = 0, i, before;
    double end, t;
    char *p = NULL;
    int fd, dir = open("/a", O_RDONLY | O_DIRECTORY);

    fd = l->mapped ? open(l->mapped, O_RDWR) : opened("/a/mine", OWED);
    if (l->mapped) {
        p = mmap(NULL, LARGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    sync();
    steps[0] = steps[1] = 0;
    for (i = 0; l->writer && i < 2; i++) {
        pid[i] = fork();
        if (pid[i] == 0) {
            l->writer(l->dir, (int)i);
        }
    }
    usleep(l->writer ? 1000000 : 0);
    for (end = now() + seconds; now() < end && n < CALLS; n++) {
        for (i = 0; p && i < OWED / 4096; i++) {
            p[i * 4096]++;
        }
        if (!p) {
            close(opened("/a/mine", OWED));
        }
        before = written();
        t = now();
        if (p ? msync(p, LARGE, MS_SYNC) != 0 : syncfs(dir) != 0) {
            bad(l->name);
        }
        ms[n] = (uint32_t)((now() - t) * 1000);
        kib[n] = written() - before;
    }
    for (i = 0; i < 2; i++) {
        if (pid[i]) {
            kill(pid[i], SIGKILL);
            waitpid(pid[i], NULL, 0);
        }
    }
    qsort(ms, n, sizeof(ms[0]), by_value);
    qsort(kib, n, sizeof(kib[0]), by_value);
    printf("SYNC %-20s %4u calls %6u ms %6u at most, %6u KiB %6u at most, %u steps beside\n",
           l->name, n, ms[n / 2], ms[n - 1], kib[n / 2], kib[n - 1], steps[0] + steps[1]);
    if (p) {
        munmap(p, LARGE);
    }
    close(fd);
    close(dir);
}

static void linux_first(void)
{
    int i, fd = open("/virtio_blk.ko", O_RDONLY);

    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    for (i = 0; i < 3; i++) {
        dup2(open("/dev/console", O_RDWR), i);
    }
    if (syscall(SYS_finit_module, fd, "", 0) != 0) {
        bad("virtio_blk.ko");
    }
    for (i = 0; i < 100 && access("/dev/vdb", F_OK) != 0; i++) {
        usleep(50000);
    }
}

int main(void)
{
    int linux_ = access("/virtio_blk.ko", F_OK) == 0, fd;
    char type[16] = "ext4", *p, *only;
    double seconds = 4;
    unsigned i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755);
    mkdir("/a", 0755);
    mkdir("/b", 0755);
    if (linux_) {
        mkdir("/dev", 0755);
        linux_first();
    }
    mount("proc", "/proc", "proc", 0, NULL);
    fd = open("/proc/cmdline", O_RDONLY);
    read(fd, line, sizeof(line) - 1);
    close(fd);
    p = strstr(line, "s.fs=");
    sscanf(p ? p + 5 : "ext4", "%15s", type);
    p = strstr(line, "s.time=");
    seconds = p ? atoi(p + 7) / 10.0 : seconds;
    only = strstr(line, "s.loads=");
    disk_a = linux_ ? "vda" : "disk0";
    if (mount(linux_ ? "/dev/vda" : "/dev/disk0", "/a", type, 0, NULL) != 0 ||
        mount(linux_ ? "/dev/vdb" : "/dev/disk1", "/b", type, 0, NULL) != 0) {
        bad("mount");
    }
    steps = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    close(opened("/a/large", LARGE));
    for (i = 0; i < sizeof(loads) / sizeof(loads[0]); i++) {
        if (!only || strstr(only, loads[i].name)) {
            run(&loads[i], seconds);
        }
    }
    if (umount("/a") != 0 || umount("/b") != 0) {
        bad("umount");
    }
    printf("SYNC end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
