/*
 * count: the holds of the big lock by what /sys, /proc and the loop devices'
 * ioctls ask of the table of the disks, and the texts themselves, so that two
 * kernels can be compared.
 *
 * Run as init by guest.py. The disks are a GPT disk of three partitions, an
 * empty one, an ext2 volume and a USB stick with an MBR. Makes each call TIMES
 * times, reads the thread's rows of debugfs's bkl/calls after each, prints
 * holds, their time and the call's own, then the texts, and powers off.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define TIMES       200
#define LOOP_SET_FD 0x4C00
#define LOOP_CLR_FD 0x4C01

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

#define COUNT(name, call)                         \
    do {                                          \
        int i_, f_ = 0;                           \
        double t_;                                \
        choose((int)syscall(SYS_gettid));         \
        t_ = now();                               \
        for (i_ = 0; i_ < TIMES; i_++) {          \
            if ((long)(call) < 0) {               \
                f_ = errno;                       \
            }                                     \
        }                                         \
        t_ = now() - t_;                          \
        row(name, t_, f_);                        \
    } while (0)

/* The whole of the file at `path` into `buf`: its length. */
static long whole(const char *path)
{
    int fd = open(path, O_RDONLY);
    long n = 0, got = 0;

    if (fd < 0) {
        return -1;
    }
    while (n < (long)sizeof(buf) - 1 && (got = read(fd, buf + n, sizeof(buf) - 1 - (size_t)n)) > 0) {
        n += got;
    }
    close(fd);
    buf[n] = 0;
    return got < 0 ? got : n;
}

static long listed(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    long n, all = 0;

    while ((n = syscall(SYS_getdents64, fd, buf, sizeof(buf))) > 0) {
        all += n;
    }
    close(fd);
    return n < 0 || all == 0 ? -1 : all;
}

/* Print what is below `path`: names, links and texts, but for the counts. */
static void tree(const char *path, int depth)
{
    char at[512], to[512];
    struct dirent *e;
    struct stat st;
    DIR *d = opendir(path);
    long n;

    if (!d) {
        printf("text: %s: %s\n", path, strerror(errno));
        return;
    }
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') {
            continue;
        }
        snprintf(at, sizeof(at), "%s/%s", path, e->d_name);
        if (lstat(at, &st) != 0) {
            printf("text: %s: %s\n", at, strerror(errno));
        } else if (S_ISLNK(st.st_mode)) {
            n = readlink(at, to, sizeof(to) - 1);
            to[n > 0 ? n : 0] = 0;
            printf("text: %s -> %s mode %o type %d ino %d\n", at, to, st.st_mode, e->d_type,
                   st.st_ino == e->d_ino);
        } else if (S_ISDIR(st.st_mode)) {
            printf("text: %s/ mode %o links %d type %d ino %d\n", at, st.st_mode, (int)st.st_nlink,
                   e->d_type, st.st_ino == e->d_ino);
            if (depth) {
                tree(at, depth - 1);
            }
        } else {
            n = strcmp(e->d_name, "stat") == 0 ? 0 : whole(at);
            for (char *p = buf; n > 0 && *p; p++) {
                *p = *p == '\n' ? '|' : *p;
            }
            printf("text: %s = %s mode %o\n", at, n > 0 ? buf : n < 0 ? strerror(errno) : "",
                   st.st_mode);
        }
    }
    closedir(d);
}

static void show(const char *path)
{
    char *at;

    if (whole(path) < 0) {
        printf("text: %s: %s\n", path, strerror(errno));
        return;
    }
    for (at = strtok(buf, "\n"); at; at = strtok(NULL, "\n")) {
        printf("text: %s: %s\n", path, at);
    }
}

int main(void)
{
    static const char size[] = "/sys/block/disk0/size";
    struct stat st;
    char to[256];
    int fd, loop, file, ue;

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
    for (fd = 0; fd < 100 && access("/sys/block/disk3/disk3p1", F_OK) != 0; fd++) {
        usleep(100000);
    }
    file = open("/t/a", O_CREAT | O_RDWR, 0600);
    (void)!ftruncate(file, 4 << 20);
    loop = open("/dev/loop0", O_RDWR);
    COUNT("LOOP_SET_FD and LOOP_CLR_FD", (ioctl(loop, LOOP_SET_FD, file), ioctl(loop, LOOP_CLR_FD, 0)));
    if (ioctl(loop, LOOP_SET_FD, file) != 0) {
        printf("count: LOOP_SET_FD: %s\n", strerror(errno));
        bad++;
    }
    sleep(1);
    fd = open(size, O_RDONLY);
    ue = open("/sys/block/disk0/uevent", O_WRONLY);
    COUNT("stat of /sys/block/disk0/size", stat(size, &st));
    COUNT("open and close of it", close(open(size, O_RDONLY)));
    COUNT("read of it", pread(fd, buf, 64, 0));
    COUNT("fstat of it", fstat(fd, &st));
    COUNT("a name that is not there", stat("/sys/block/diskx", &st) == 0 ? -1 : 0);
    COUNT("stat of a partition's start", stat("/sys/block/disk0/disk0p2/start", &st));
    COUNT("link in /sys/class/block", readlink("/sys/class/block/disk0p2", to, sizeof(to)));
    COUNT("link in /sys/dev/block", readlink("/sys/dev/block/7:0", to, sizeof(to)));
    COUNT("stat through it", stat("/sys/dev/block/7:0/size", &st));
    COUNT("read of loop/backing_file", whole("/sys/block/loop0/loop/backing_file"));
    COUNT("read of disk0/uevent", whole("/sys/block/disk0/uevent"));
    COUNT("change written to it", write(ue, "change", 6));
    COUNT("listing of /sys/block", listed("/sys/block"));
    COUNT("listing of /sys/block/disk0", listed("/sys/block/disk0"));
    COUNT("listing of /sys/class/block", listed("/sys/class/block"));
    COUNT("listing of /sys/dev/block", listed("/sys/dev/block"));
    COUNT("/proc/diskstats", whole("/proc/diskstats"));
    COUNT("/proc/partitions", whole("/proc/partitions"));
    COUNT("/proc/disk", whole("/proc/disk"));
    COUNT("/proc/loop", whole("/proc/loop"));
    COUNT("/proc/usb", whole("/proc/usb"));
    COUNT("/proc/vmstat", whole("/proc/vmstat"));
    COUNT("/proc/devices", whole("/proc/devices"));
    COUNT("mount and unmount of an ext2 volume",
          (mount("/dev/disk2", "/e", "ext2", 0, "") | umount("/e")));
    COUNT("stat of /dev/disk0p2, another task's", stat("/dev/disk0p2", &st));
    COUNT("open of /dev/disk0p2, another task's", close(open("/dev/disk0p2", O_RDONLY)));
    show("/proc/partitions");
    show("/proc/disk");
    show("/proc/loop");
    show("/proc/usb");
    show("/proc/devices");
    tree("/sys/block", 2);
    tree("/sys/class/block", 0);
    tree("/sys/dev/block", 0);
    show("/proc/diskstats");
    printf("count: end, %d failed\n", bad);
    reboot(RB_POWER_OFF);
    return 0;
}
