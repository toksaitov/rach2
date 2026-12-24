/*
 * large.c: as process 1 of a guest, Rach2 or Linux, the time of the calls on
 * one directory of 100,000 names. For each disk: make the names, mount the
 * volume again so that nothing of it is in memory, find 2,000 of them by
 * chance, find them once more, look for 2,000 that are not there, list them
 * all, and remove 2,000. one.sh starts it.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define NAMES 100000u
#define CALLS 2000u

static double started;

/** The microseconds for each of `n` calls since the last time it was asked. */
static double each(uint32_t n)
{
    struct timespec t;
    double now, took;

    clock_gettime(CLOCK_MONOTONIC, &t);
    now = t.tv_sec * 1e6 + t.tv_nsec / 1e3;
    took = (now - started) / n;
    started = now;
    return took;
}

/** The path of name `i`, or with `gone` of one that nobody made. */
static const char *path(uint32_t i, int gone)
{
    static char s[80];

    snprintf(s, sizeof(s), "/mnt/d/%s-%u-name-of-a-file.txt", gone ? "none" : "some", i);
    return s;
}

static void measure(const char *dev, const char *type)
{
    static char entries[32768];
    double make, cold, warm, absent, list, gone;
    uint32_t i, bad = 0, listed = 0;
    struct stat st;
    long got, at;
    int fd;

    if (mount(dev, "/mnt", type, 0, NULL) != 0) {
        printf("%s: %s\n", type, strerror(errno));
        return;
    }
    mkdir("/mnt/d", 0755);
    close(open("/mnt/f", O_CREAT | O_WRONLY, 0644));
    for (i = 0; i < 4; i++) {
        snprintf(entries, sizeof(entries), "/mnt/f%u", i);
        close(open(entries, O_CREAT | O_WRONLY, 0644));
    }
    (void)each(1);
    for (i = 0; i < NAMES; i++) {
        snprintf(entries, sizeof(entries), "/mnt/f%u", i / 30000);
        bad += link(entries, path(i, 0)) != 0;
    }
    make = each(NAMES);
    bad += umount("/mnt") != 0 || mount(dev, "/mnt", type, 0, NULL) != 0;
    (void)each(1);
    for (i = 0; i < CALLS; i++) {
        bad += lstat(path(i * 48271u % NAMES, 0), &st) != 0;
    }
    cold = each(CALLS);
    for (i = 0; i < CALLS; i++) {
        bad += lstat(path(i * 48271u % NAMES, 0), &st) != 0;
    }
    warm = each(CALLS);
    for (i = 0; i < CALLS; i++) {
        bad += lstat(path(i, 1), &st) == 0;
    }
    absent = each(CALLS);
    fd = open("/mnt/d", O_RDONLY | O_DIRECTORY);
    while ((got = syscall(SYS_getdents64, fd, entries, sizeof(entries))) > 0) {
        for (at = 0; at < got; at += *(uint16_t *)(entries + at + 16)) {
            listed++;
        }
    }
    close(fd);
    list = each(NAMES);
    bad += listed != NAMES + 2;
    (void)each(1);
    for (i = 0; i < CALLS; i++) {
        bad += unlink(path(i * 48271u % NAMES, 0)) != 0;
    }
    gone = each(CALLS);
    printf("%-5s make %.2f, find %.2f, again %.2f, absent %.2f, list %.3f, unlink %.2f, %u wrong\n",
           type, make, cold, warm, absent, list, gone, bad);
    bad = umount("/mnt") != 0;
}

int main(void)
{
    int console, fd;

    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mount("none", "/dev", "devtmpfs", 0, NULL);
    console = open("/dev/console", O_RDWR);
    if (console >= 0) {
        dup2(console, 1);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    fd = open("/virtio_blk.ko", O_RDONLY);
    if (fd >= 0) {
        syscall(SYS_finit_module, fd, "", 0);
    }
    measure(fd >= 0 ? "/dev/vda" : "/dev/disk0", "ext2");
    measure(fd >= 0 ? "/dev/vdb" : "/dev/disk1", "ext3");
    printf("large: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
