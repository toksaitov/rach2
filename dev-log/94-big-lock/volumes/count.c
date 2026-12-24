/*
 * count: the holds of the big lock by the mounts of volumes, their unmounts and
 * remounts, and by the calls on the nodes of the disks and the loop devices.
 *
 * Run as init by guest.py. Makes each call TIMES times, reads the thread's rows
 * of debugfs's bkl/calls after each, prints holds, their time and the call's
 * own, and powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define TIMES       50
#define LOOP_SET_FD 0x4C00
#define LOOP_CLR_FD 0x4C01
#define FSOPEN      430
#define FSCONFIG    431
#define FSPICK      433

static char text[1 << 18], buf[65536];
static int calls = -1, bad;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e6 + (double)t.tv_nsec / 1e3;
}

static void choose(int tid)
{
    char line[64];

    snprintf(line, sizeof(line), "thread %d", tid);
    if (write(calls, line, strlen(line)) < 0) {
        printf("count: bkl/calls: %s\n", strerror(errno));
    }
}

static void row(const char *name, double took, int failed)
{
    unsigned n, count, wall, holds, us, held = 0, time = 0;
    ssize_t got = pread(calls, text, sizeof(text) - 1, 0);
    char kind[16], *at;

    text[got > 0 ? got : 0] = 0;
    for (at = strtok(text, "\n"); at; at = strtok(NULL, "\n")) {
        if (sscanf(at, "%15s %u %u %u %u %u", kind, &n, &count, &wall, &holds, &us) == 6) {
            held += holds;
            time += us;
        }
    }
    printf("count: %-34s %7.2f holds %8.2f us held %8.2f us a call%s%s\n", name,
           (double)held / TIMES, (double)time / TIMES, took / TIMES, failed ? " FAILED " : "",
           failed ? strerror(failed) : "");
    bad += failed != 0;
}

#define COUNT(name, call)                 \
    do {                                  \
        int i_, f_ = 0;                   \
        double t_;                        \
        choose((int)syscall(SYS_gettid)); \
        t_ = now();                       \
        for (i_ = 0; i_ < TIMES; i_++) {  \
            if ((long)(call) < 0) {       \
                f_ = errno;               \
            }                             \
        }                                 \
        t_ = now() - t_;                  \
        row(name, t_, f_);                \
    } while (0)

static int cycle(const char *dev, const char *type)
{
    return mount(dev, "/e", type, 0, "") | umount("/e");
}

static int change(unsigned long flags)
{
    return mount(NULL, "/e", NULL, MS_REMOUNT | flags, "");
}

static int reconfigure(void)
{
    int fd = (int)syscall(FSPICK, AT_FDCWD, "/e", 0);
    int rc = (int)syscall(FSCONFIG, fd, 7, NULL, NULL, 0);

    return close(fd) | rc;
}

static int swaps(const char *path)
{
    return swapon(path, 0) | swapoff(path);
}

int main(void)
{
    int fd, loop, file, krffs;

    mkdir("/t", 0755);
    mkdir("/g", 0755);
    mkdir("/e", 0755);
    mount("proc", "/proc", "proc", 0, "");
    mount("sys", "/sys", "sysfs", 0, "");
    mount("t", "/t", "tmpfs", 0, "");
    mount("g", "/g", "debugfs", 0, "");
    calls = open("/g/bkl/calls", O_RDWR);
    if (calls < 0) {
        printf("count: bkl/calls: %s\n", strerror(errno));
    }
    file = open("/t/a", O_CREAT | O_RDWR, 0600);
    (void)!ftruncate(file, 4 << 20);
    loop = open("/dev/loop0", O_RDWR);
    krffs = open("/dev/loop1", O_RDWR);
    if (krffs < 0 || ioctl(krffs, LOOP_SET_FD, open("/krffs.img", O_RDWR)) != 0) {
        printf("count: loop1: %s\n", strerror(errno));
    }
    /* The first mount of the FAT volume checks it. */
    cycle("/dev/disk3", "vfat");
    cycle("/dev/disk5", "exfat");
    COUNT("mount and unmount, ext2", cycle("/dev/disk2", "ext2"));
    COUNT("mount and unmount, vfat", cycle("/dev/disk3", "vfat"));
    COUNT("mount and unmount, exfat", cycle("/dev/disk5", "exfat"));
    COUNT("mount and unmount, krffs", cycle("/dev/loop1", "krffs"));
    COUNT("mount and unmount, tmpfs", cycle("x", "tmpfs"));
    mount("/dev/disk2", "/e", "ext2", 0, "");
    COUNT("remount ext2 read-only and back", change(MS_RDONLY) | change(0));
    COUNT("remount ext2 sync and back", change(MS_SYNCHRONOUS) | change(0));
    COUNT("reconfigure of ext2", reconfigure());
    COUNT("syncfs of ext2", syncfs(open("/e", O_RDONLY)));
    for (fd = 8; fd < 8 + TIMES + 8; fd++) {
        close(fd);
    }
    umount("/e");
    COUNT("LOOP_SET_FD and LOOP_CLR_FD", ioctl(loop, LOOP_SET_FD, file) | ioctl(loop, LOOP_CLR_FD, 0));
    fd = open("/dev/disk4", O_RDONLY);
    COUNT("BLKRRPART", ioctl(fd, BLKRRPART, 0));
    COUNT("BLKGETSIZE64", ioctl(fd, BLKGETSIZE64, buf));
    COUNT("lseek of a disk", (int)lseek(fd, 0, SEEK_SET));
    COUNT("read of 4 KiB of a disk", pread(fd, buf, 4096, 0));
    COUNT("read of 64 KiB of a disk", pread(fd, buf, 65536, 0));
    close(fd);
    COUNT("open and close of /dev/disk4", close(open("/dev/disk4", O_RDONLY)));
    COUNT("open and close of /dev/disk0p2", close(open("/dev/disk0p2", O_RDONLY)));
    COUNT("open and close of /dev/loop0", close(open("/dev/loop0", O_RDONLY)));
    COUNT("swapon and swapoff", swaps("/dev/disk0p3"));
    printf("count: end, %d failed\n", bad);
    reboot(RB_POWER_OFF);
    return 0;
}
