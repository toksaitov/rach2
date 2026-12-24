/*
 * crowd: for SECONDS, mounts, writes, remounts and unmounts of an ext2, two
 * FAT32 and an exFAT volume and of a stick's partition, each by a process of its
 * own, beside a loop device that comes and goes under a mount, scans of tables,
 * opens and reads of disks, an area of swap and sync(2). Every file is read back
 * after the next mount. Then all volumes are mounted, eight processes write to
 * them, and the machine is powered off under them, for guest.py's checkers.
 * Run as init.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SECONDS     15
#define LOOP_SET_FD 0x4C00
#define LOOP_CLR_FD 0x4C01

struct seen { long rounds, wrong; char text[200]; };
static struct seen *seen;
static volatile int *stop;
static int me;

static void wrong(const char *what, long rc)
{
    if (rc < 0 && seen[me].wrong++ == 0) {
        snprintf(seen[me].text, sizeof(seen[me].text), "round %ld: %s: %s", seen[me].rounds, what,
                 strerror(errno));
    }
}

static void fill(int *at, int n, int seed)
{
    int i;

    for (i = 0; i < n; i++) {
        at[i] = seed * 100003 + i;
    }
}

/* Write the file of `round` below `top`, and read back the one before it. Every
 * second file is written full of zeros and then changed through a mapping, on a
 * volume that takes one, `maps`, whose pages are left for the remount or the
 * unmount to write. */
static void files(const char *top, int round, int maps)
{
    static int data[8192], back[8192];
    char p[64];
    int *map, fd;

    if (round > 0) {
        fill(data, 8192, round - 1);
        snprintf(p, sizeof(p), "%s/f%d", top, (round - 1) % 5);
        fd = open(p, O_RDONLY);
        wrong("open of the last round's file", fd);
        if (read(fd, back, sizeof(back)) != sizeof(back) || memcmp(data, back, sizeof(back)) != 0) {
            errno = EILSEQ;
            wrong("the last round's file", -1);
        }
        close(fd);
    }
    fill(data, 8192, round);
    if (maps && round % 2) {
        memset(data, 0, sizeof(data));
    }
    snprintf(p, sizeof(p), "%s/f%d", top, round % 5);
    unlink(p);
    fd = open(p, O_CREAT | O_RDWR, 0644);
    wrong("open for writing", fd);
    wrong("write", write(fd, data, sizeof(data)) == sizeof(data) ? 0 : -1);
    if (round % 3 == 0) {
        wrong("fsync", fsync(fd));
    }
    if (maps && round % 2) {
        map = mmap(NULL, sizeof(data), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        wrong("mmap", map == MAP_FAILED ? -1 : 0);
        if (map != MAP_FAILED) {
            fill(map, 8192, round);
            munmap(map, sizeof(data));
        }
    }
    close(fd);
}

static void volume(const char *dev, const char *at, const char *type)
{
    int round;

    for (round = 0; !*stop; round++) {
        wrong("mount", mount(dev, at, type, 0, ""));
        files(at, round, strcmp(type, "ext2") == 0);
        if (strcmp(type, "ext2") == 0 && round % 4 != 3) {
            wrong("remount ro", mount(NULL, at, NULL, MS_REMOUNT | MS_RDONLY, ""));
            wrong("remount rw", mount(NULL, at, NULL, MS_REMOUNT, ""));
        }
        while (umount(at) != 0) {
            if (errno != EBUSY) {
                wrong("umount", -1);
                break;
            }
        }
        seen[me].rounds++;
    }
}

static void loops(void)
{
    int file = open("/t/img", O_RDWR), fd = open("/dev/loop0", O_RDWR), round;

    for (round = 0; !*stop; round++) {
        wrong("LOOP_SET_FD", ioctl(fd, LOOP_SET_FD, file));
        wrong("mount", mount("/dev/loop0", "/l", "ext2", 0, ""));
        files("/l", round, 1);
        if (round & 1) { /* the last to go detaches it */
            wrong("LOOP_CLR_FD", ioctl(fd, LOOP_CLR_FD, 0));
            close(fd);
            wrong("umount", umount("/l"));
            fd = open("/dev/loop0", O_RDWR);
        } else {
            wrong("umount", umount("/l"));
            wrong("LOOP_CLR_FD", ioctl(fd, LOOP_CLR_FD, 0));
        }
        seen[me].rounds++;
    }
}

static void scans(void)
{
    int fd;

    while (!*stop) {
        fd = open("/dev/disk1", O_RDONLY);
        if (ioctl(fd, BLKRRPART, 0) != 0 && errno != EBUSY) {
            wrong("BLKRRPART", -1);
        }
        close(fd);
        seen[me].rounds++;
    }
}

static void reads(void)
{
    static char b[8192];
    int fd;

    while (!*stop) {
        fd = open("/dev/disk0", O_RDONLY);
        if (pread(fd, b, sizeof(b), 512) != sizeof(b) || memcmp(b, "EFI PART", 8) != 0) {
            errno = EILSEQ;
            wrong("disk0", -1);
        }
        close(fd);
        fd = open("/dev/disk1", O_RDONLY);
        if (pread(fd, b, 1024, 1048576 + 1024) != 1024 || memcmp(b + 56, "\x53\xef", 2) != 0) {
            errno = EILSEQ;
            wrong("disk1", -1);
        }
        close(fd);
        seen[me].rounds++;
    }
}

static void swaps(void)
{
    while (!*stop) {
        wrong("swapon", swapon("/dev/disk0p3", 0));
        wrong("swapoff", swapoff("/dev/disk0p3"));
        seen[me].rounds++;
    }
}

static void syncs(void)
{
    char b[4096];
    int fd;

    while (!*stop) {
        sync();
        fd = open("/proc/mounts", O_RDONLY);
        while (read(fd, b, sizeof(b)) > 0) {
        }
        close(fd);
        seen[me].rounds++;
    }
}

static void work(int k)
{
    me = k;
    switch (k) {
    case 0: volume("/dev/disk2", "/a", "ext2"); break;
    case 1: volume("/dev/disk3", "/b", "vfat"); break;
    case 2: volume("/dev/disk4", "/c", "vfat"); break;
    case 3: volume("/dev/disk5", "/d", "exfat"); break;
    case 4: volume("/dev/disk6p1", "/s", "ext2"); break;
    case 5: loops(); break;
    case 6: scans(); break;
    case 7: reads(); break;
    case 8: swaps(); break;
    case 9: syncs(); break;
    default: volume("/dev/loop1", "/k", "krffs"); break;
    }
    _exit(0);
}

static const char *const kinds[] = {"ext2",  "FAT32", "FAT32, a second", "exFAT", "a stick's ext2",
                                    "ext2 on a loop device", "scans", "reads of disks", "swap",
                                    "sync", "KRFFS on a loop device"};
#define KINDS 11

static void copy(const char *from, const char *to)
{
    static char b[65536];
    int in = open(from, O_RDONLY), out = open(to, O_CREAT | O_RDWR | O_TRUNC, 0600);
    long n;

    while ((n = read(in, b, sizeof(b))) > 0) {
        (void)!write(out, b, (size_t)n);
    }
    close(in);
    close(out);
}

int main(void)
{
    static const char *const at[] = {"/a", "/b", "/c", "/d"};
    static const char *const dev[] = {"/dev/disk2", "/dev/disk3", "/dev/disk4", "/dev/disk5"};
    static const char *const type[] = {"ext2", "vfat", "vfat", "exfat"};
    struct timespec tenth = {0, 300000000};
    pid_t p[KINDS];
    int k, st, bad = 0;

    signal(SIGCHLD, SIG_DFL);
    for (k = 0; k < 4; k++) {
        mkdir(at[k], 0755);
    }
    mkdir("/s", 0755);
    mkdir("/l", 0755);
    mkdir("/t", 0755);
    mkdir("/k", 0755);
    mount("proc", "/proc", "proc", 0, "");
    mount("sys", "/sys", "sysfs", 0, "");
    mount("t", "/t", "tmpfs", 0, "");
    copy("/dev/disk2", "/t/img");
    copy("/krffs.img", "/t/krffs");
    k = open("/dev/loop1", O_RDWR);
    if (ioctl(k, LOOP_SET_FD, open("/t/krffs", O_RDWR)) != 0) {
        printf("crowd: loop1: %s\n", strerror(errno));
    }
    for (k = 0; k < 100 && access("/sys/block/disk6/disk6p1", F_OK) != 0; k++) {
        nanosleep(&tenth, NULL);
    }
    seen = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    stop = (volatile int *)(seen + KINDS);
    fflush(stdout);
    for (k = 0; k < KINDS; k++) {
        p[k] = fork();
        if (p[k] == 0) {
            work(k);
        }
    }
    sleep(SECONDS);
    *stop = 1;
    for (k = 0; k < KINDS; k++) {
        waitpid(p[k], &st, 0);
        printf("crowd: %-22s %7ld rounds, %ld wrong %s%s\n", kinds[k], seen[k].rounds,
               seen[k].wrong, seen[k].text, WIFEXITED(st) ? "" : " KILLED");
        bad += seen[k].wrong != 0 || !WIFEXITED(st);
    }
    for (k = 0; k < 4; k++) {
        if (mount(dev[k], at[k], type[k], 0, "") != 0) {
            printf("crowd: %s: %s\n", dev[k], strerror(errno));
            bad++;
        }
    }
    *stop = 0;
    for (k = 0; k < 8; k++) {
        if (fork() == 0) {
            char top[64];
            int round;

            me = KINDS + 1;
            snprintf(top, sizeof(top), "%s/w%d", at[k % 4], k);
            mkdir(top, 0755);
            for (round = 0;; round++) {
                files(top, round, k % 4 == 0);
            }
        }
    }
    nanosleep(&tenth, NULL);
    printf("crowd: end, %d of %d wrong; powered off under eight writers\n", bad, KINDS);
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
