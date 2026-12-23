/*
 * syncs.c: a root's init that counts what a kernel writes to an ext2 disk for
 * the calls that Steam's start makes, on Rach2 or on Linux.
 *
 * It mounts the first disk at /mnt with the ext2 driver, on Linux after the
 * modules /m/0.ko, /m/1.ko and on. Each case below prepares its files, syncs,
 * and prints for each step the disk's write requests, their sectors, the
 * flushes and the milliseconds, counted in /proc/diskstats and, for the
 * flushes on Rach2, /proc/disk. The last case, `later`, writes files and makes
 * names that nobody syncs, and then prints each half second in which the disk
 * was written, for LATER seconds. The machine powers off at the end.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define LATER 40
#define NAMES 1000

struct counts {
    unsigned long writes, sectors, flushes;
    double ms;
};
static struct counts was;
static char block[1 << 20];

/** The monotonic clock in milliseconds. */
static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/** Print what failed, and power off. */
static void die(const char *what)
{
    printf("syncs: %s: %s\n", what, strerror(errno));
    fflush(stdout);
    sleep(1);
    reboot(RB_POWER_OFF);
}

/** The first disk's counts so far. */
static struct counts counts(void)
{
    struct counts c = {0, 0, 0, now()};
    unsigned long f[17];
    char line[512], name[32];
    FILE *in = fopen("/proc/diskstats", "r");

    while (in && fgets(line, sizeof(line), in)) {
        memset(f, 0, sizeof(f));
        if (sscanf(line, "%*u %*u %31s %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu", name, &f[0],
                   &f[1], &f[2], &f[3], &f[4], &f[5], &f[6], &f[7], &f[8], &f[9], &f[10], &f[11], &f[12], &f[13],
                   &f[14], &f[15]) >= 8 &&
            (!strcmp(name, "vda") || !strcmp(name, "disk0"))) {
            c.writes = f[4];
            c.sectors = f[6];
            c.flushes = f[15];
            break;
        }
    }
    if (in) {
        fclose(in);
    }
    in = fopen("/proc/disk", "r");
    while (in && fgets(line, sizeof(line), in)) {
        sscanf(line, "disk-flushes %lu", &c.flushes);
    }
    if (in) {
        fclose(in);
    }
    return c;
}

/** Begin a step. */
static void begin(void)
{
    was = counts();
}

/** Print what the disk was asked since `begin`, for `n` calls of `what`. */
static void end(const char *what, int n)
{
    struct counts c = counts();

    printf("R %-52s %5d %6lu %8lu %6lu %9.2f\n", what, n, c.writes - was.writes, c.sectors - was.sectors,
           c.flushes - was.flushes, c.ms - was.ms);
    fflush(stdout);
}

/** Write `len` bytes to `path` with `flags` and return its descriptor. */
static int put(const char *path, int flags, size_t len)
{
    int fd = open(path, O_RDWR | flags, 0644);

    if (fd < 0) {
        die(path);
    }
    while (len > 0) {
        size_t n = len < sizeof(block) ? len : sizeof(block);

        if (write(fd, block, n) != (ssize_t)n) {
            die(path);
        }
        len -= n;
    }
    return fd;
}

/** `n` files of `len` bytes below `dir`, written, closed and not synced. */
static void files(const char *dir, int n, size_t len)
{
    char path[128];
    int i;

    mkdir(dir, 0755);
    for (i = 0; i < n; i++) {
        snprintf(path, sizeof(path), "%s/f%04d", dir, i);
        close(put(path, O_CREAT, len));
    }
}

/** The single syncs, each after a sync of everything. */
static void singles(void)
{
    int fd, i;

    fd = put("/mnt/old", O_CREAT, 1 << 20);
    sync();
    begin();
    pwrite(fd, block, 4096, 8192);
    fdatasync(fd);
    end("4 KiB over old bytes, fdatasync", 1);
    sync();
    begin();
    pwrite(fd, block, 4096, 8192);
    fsync(fd);
    end("4 KiB over old bytes, fsync", 1);
    sync();
    begin();
    for (i = 0; i < 10; i++) {
        pwrite(fd, block, 4096, (1 << 20) + i * 4096);
        fdatasync(fd);
    }
    end("4 KiB more at the end, fdatasync", 10);
    close(fd);
    sync();
    begin();
    fd = put("/mnt/new1", O_CREAT, 4096);
    fdatasync(fd);
    end("a new file of 4 KiB, fdatasync", 1);
    close(fd);
    sync();
    begin();
    fd = put("/mnt/new2", O_CREAT, 4096);
    fsync(fd);
    end("a new file of 4 KiB, fsync", 1);
    close(fd);
    sync();
    begin();
    fd = put("/mnt/new3", O_CREAT, 4096);
    fsync(fd);
    close(fd);
    rename("/mnt/new3", "/mnt/new2");
    end("a new file, fsync, rename over the old one", 1);
    sync();
}

/** A sync of one small file beside what others left unsynced. */
static void beside(void)
{
    int fd, i;
    char path[128];

    files("/mnt/d1", 200, 65536);
    begin();
    fd = put("/mnt/one", O_CREAT, 4096);
    fdatasync(fd);
    end("a new file, fdatasync, beside 200 closed files, 12.5 MiB", 1);
    begin();
    pwrite(fd, block, 4096, 0);
    fdatasync(fd);
    end("  the same file again", 1);
    begin();
    sync();
    end("  sync", 1);
    files("/mnt/d2", 200, 65536);
    begin();
    pwrite(fd, block, 4096, 0);
    fdatasync(fd);
    end("4 KiB over old bytes, fdatasync, beside the same", 1);
    i = open("/mnt/d2/f0100", O_RDWR);
    begin();
    fsync(i);
    end("one of them opened again, fsync", 1);
    close(i);
    mkdir("/mnt/n1", 0755);
    mkdir("/mnt/n1/n2", 0755);
    mkdir("/mnt/n1/n2/n3", 0755);
    begin();
    i = put("/mnt/n1/n2/n3/new", O_CREAT, 4096);
    fdatasync(i);
    end("a new file in three new directories, fdatasync", 1);
    close(i);
    begin();
    pwrite(fd, block, 4096, 0);
    fdatasync(fd);
    end("4 KiB over old bytes, fdatasync, after both", 1);
    mkdir("/mnt/own", 0755);
    sync();
    files("/mnt/d3", 200, 65536);
    close(put("/mnt/own/new", O_CREAT, 4096));
    i = open("/mnt/own", O_RDONLY | O_DIRECTORY);
    begin();
    fsync(i);
    end("a directory with a new file, fsync, beside 200 closed files", 1);
    unlink("/mnt/own/new");
    begin();
    fsync(i);
    end("  again after the file's removal", 1);
    close(i);
    mkdir("/mnt/own2", 0755);
    begin();
    i = put("/mnt/own2/new", O_CREAT, 4096);
    fdatasync(i);
    end("a new file in a new directory named beside the new one of the 200", 1);
    close(i);
    sync();
    i = put("/mnt/log", O_CREAT, 8 << 20);
    begin();
    pwrite(fd, block, 4096, 4096);
    fdatasync(fd);
    end("4 KiB more, fdatasync, beside 8 MiB in an open file", 1);
    close(i);
    sync();
    mkdir("/mnt/l", 0755);
    for (i = 0; i < 1000; i++) {
        snprintf(path, sizeof(path), "/mnt/l/n%04d", i);
        link("/mnt/old", path);
    }
    begin();
    pwrite(fd, block, 4096, 8192);
    fdatasync(fd);
    end("4 KiB more, fdatasync, beside 1000 new links", 1);
    close(fd);
    sync();
}

/** Names removed, whose files keep another name, and what makes them. */
static void names(void)
{
    char path[128], old[128];
    int i;

    files("/mnt/src", NAMES, 100);
    sync();
    mkdir("/mnt/copy", 0755);
    begin();
    for (i = 0; i < NAMES; i++) {
        snprintf(old, sizeof(old), "/mnt/src/f%04d", i);
        snprintf(path, sizeof(path), "/mnt/copy/f%04d", i);
        link(old, path);
    }
    end("link", NAMES);
    sync();
    begin();
    for (i = 0; i < NAMES; i++) {
        snprintf(path, sizeof(path), "/mnt/copy/f%04d", i);
        unlink(path);
    }
    end("unlink of a name on the disk, the file has another", NAMES);
    sync();
    begin();
    for (i = 0; i < NAMES; i++) {
        snprintf(path, sizeof(path), "/mnt/copy/d%04d", i);
        mkdir(path, 0755);
    }
    end("mkdir", NAMES);
    sync();
    begin();
    for (i = 0; i < NAMES; i++) {
        snprintf(path, sizeof(path), "/mnt/copy/d%04d", i);
        rmdir(path);
    }
    end("rmdir of a directory on the disk", NAMES);
    begin();
    for (i = 0; i < 100; i++) {
        snprintf(path, sizeof(path), "/mnt/copy/d%04d", i);
        mkdir(path, 0755);
    }
    end("mkdir right after the rmdir", 100);
    sync();
}

/** What is written when nobody asks: 67 MiB in 5 s as Steam's start leaves
 * them, then nothing. */
static void later(void)
{
    struct counts c, last;
    double t0 = now();
    int i;

    sync();
    last = counts();
    printf("L seconds, written so far MiB | requests, sectors, flushes in the half second\n");
    for (i = 0; now() - t0 < LATER * 1e3; i++) {
        double next = t0 + 500.0 * (i + 1);

        if (i < 10) {
            char dir[32];

            snprintf(dir, sizeof(dir), "/mnt/w%d", i);
            files(dir, 100, 68000);
        }
        while (now() < next) {
            usleep(1000);
        }
        c = counts();
        if (c.writes != last.writes || c.flushes != last.flushes || i == 9) {
            printf("L %5.1f %6.1f | %6lu %8lu %4lu\n", (c.ms - t0) / 1e3, (i < 10 ? i + 1 : 10) * 6.5,
                   c.writes - last.writes, c.sectors - last.sectors, c.flushes - last.flushes);
            fflush(stdout);
        }
        last = c;
    }
}

int main(void)
{
    char path[32];
    int i, fd;

    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, 0);
    for (i = 0;; i++) {
        snprintf(path, sizeof(path), "/m/%d.ko", i);
        fd = open(path, O_RDONLY);
        if (fd < 0) {
            break;
        }
        if (syscall(SYS_finit_module, fd, "", 0) != 0) {
            printf("syncs: %s: %s\n", path, strerror(errno));
        }
        close(fd);
    }
    mkdir("/dev", 0755);
    mount("dev", "/dev", "devtmpfs", 0, 0);
    mkdir("/mnt", 0755);
    for (i = 0; i < 100; i++) {
        if (mount("/dev/vda", "/mnt", "ext2", 0, 0) == 0 || mount("/dev/disk0", "/mnt", "ext2", 0, 0) == 0) {
            break;
        }
        usleep(50000);
    }
    if (i == 100) {
        die("mount");
    }
    memset(block, 'x', sizeof(block));
    printf("R %-52s %5s %6s %8s %6s %9s\n", "step", "calls", "writes", "sectors", "flush", "ms");
    singles();
    beside();
    names();
    later();
    umount("/mnt");
    printf("syncs: done\n");
    fflush(stdout);
    sleep(1);
    reboot(RB_POWER_OFF);
    return 0;
}
