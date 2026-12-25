/*
 * aftercut.c: as process 1 of a guest, a load on an ext4 volume that the host
 * ends by a cut of the power, or the time of the mount that follows it.
 *
 * run.py starts it and names on the kernel's line what it does: `ac.do=load`
 * mounts the volume and has four processes change files all over its tree until
 * the guest is gone; `ac.do=mount` times a mount, reads a sample of the files,
 * unmounts and times the mount of the volume that is now clean.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define PROCESSES 4
#define DIRS 2000  /* the directories run.py makes, d0 and on */
#define FILES 100  /* the files in each, f0 and on */
#define SAMPLE 997 /* every so many files one is read after the mount */
#define MODULES 32 /* at most so many modules of Linux in /m */

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/** Numbers of no order, the same in each run. */
static unsigned roll(unsigned *state)
{
    *state = *state * 1103515245u + 12345u;
    return *state >> 8;
}

static void old_name(char *path, size_t size, unsigned n)
{
    n %= DIRS * FILES;
    snprintf(path, size, "d%u/f%u", n / FILES, n % FILES);
}

/** The load of process `me`: most calls change an inode somewhere in the
 * tables, so that the log fills, and the others make, fill, move and remove
 * files, so that it holds names, maps and bitmaps too. */
static void load(int me)
{
    static char bytes[3000];
    char path[64], other[64];
    unsigned state = me + 1, i;
    int fd;

    for (i = 0;; i++) {
        unsigned n = roll(&state);

        old_name(path, sizeof(path), n);
        chmod(path, 0600 + (n >> 12) % 64);
        if (i % 8 != 0) {
            continue;
        }
        snprintf(path, sizeof(path), "d%u/new-%d-%u", n % DIRS, me, i);
        fd = open(path, O_CREAT | O_WRONLY, 0644);
        if (fd < 0 || write(fd, bytes, sizeof(bytes)) != (ssize_t)sizeof(bytes)) {
            printf("aftercut: %s: %s\n", path, strerror(errno));
            _exit(1);
        }
        close(fd);
        snprintf(other, sizeof(other), "d%u/moved-%d-%u", roll(&state) % DIRS, me, i);
        rename(path, other);
        if (i % 16 == 0) {
            unlink(other);
        }
    }
}

/** Read one of SAMPLE files: how many could not be read. */
static int sample(void)
{
    char path[64], byte;
    unsigned n;
    int fd, bad = 0;

    for (n = 0; n < DIRS * FILES; n += SAMPLE) {
        old_name(path, sizeof(path), n);
        fd = open(path, O_RDONLY);
        bad += fd < 0 || read(fd, &byte, 1) != 1;
        close(fd);
    }
    return bad;
}

/** Load Linux's modules /m/0.ko, /m/1.ko and so on; whether there is a /m. */
static int modules(void)
{
    char path[32];
    int i, fd;

    for (i = 0; i < MODULES; i++) {
        snprintf(path, sizeof(path), "/m/%d.ko", i);
        fd = open(path, O_RDONLY);
        if (fd >= 0) {
            syscall(SYS_finit_module, fd, "", 0);
            close(fd);
        }
    }
    return access("/m", F_OK) == 0;
}

static int volume_mount(const char *dev, const char *what)
{
    double start = now();
    int rc = mount(dev, "/mnt", "ext4", 0, NULL);
    double took = now() - start;

    if (rc != 0) {
        printf("aftercut: %s: mount: %s\n", what, strerror(errno));
        return -1;
    }
    printf("aftercut: %s: %.1f ms\n", what, took);
    return chdir("/mnt");
}

int main(void)
{
    char line[1024] = "";
    const char *dev;
    int fd, i;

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
    if (fd >= 0) {
        read(fd, line, sizeof(line) - 1);
    }
    dev = modules() ? "/dev/vda" : "/dev/disk0";
    if (strstr(line, "ac.do=load")) {
        if (volume_mount(dev, "the mount before the load") == 0) {
            for (i = 0; i < PROCESSES; i++) {
                if (fork() == 0) {
                    load(i);
                }
            }
            printf("aftercut: loading\n");
            for (;;) {
                pause();
            }
        }
    } else if (volume_mount(dev, "the mount after the cut") == 0) {
        printf("aftercut: %d files could not be read\n", sample());
        chdir("/");
        if (umount("/mnt") != 0) {
            printf("aftercut: umount: %s\n", strerror(errno));
        }
        volume_mount(dev, "the mount of the clean volume");
        chdir("/");
        umount("/mnt");
    }
    printf("aftercut: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
