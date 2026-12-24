/*
 * count: the holds of the big lock by the calls on FAT, exFAT, an overlay and
 * FUSE, and the longest wait of another program beside a slow disk and a slow
 * server.
 *
 * Run as init by run.sh. The disks are, in order, a FAT, an exFAT and an ext2
 * volume, and then a FAT and an exFAT one on a USB stick that takes 200 ms for a
 * request. Makes each call TIMES times, reads the thread's rows of debugfs's
 * bkl/calls after each, prints calls, holds and their time, and powers off.
 */
#define _GNU_SOURCE
#include "fuse.h"

#include <dirent.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define TIMES 100

static char text[1 << 18], buf[65536];
static int calls = -1, bad;
static struct fctl *ctl;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static void choose(int tid)
{
    char line[64];

    snprintf(line, sizeof(line), "thread %d", tid);
    if (write(calls, line, strlen(line)) < 0) {
        printf("count: bkl/calls: %s\n", strerror(errno));
    }
}

static void row(const char *where, const char *name, int times, int failed)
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
    printf("count: %-7s %-22s %7.2f holds %8.2f us%s%s\n", where, name, (double)held / times,
           (double)time / times, failed ? " FAILED " : "", failed ? strerror(failed) : "");
    bad += failed != 0;
}

#define COUNT(where, name, times, call)                 \
    do {                                                \
        int i_, f_ = 0;                                 \
        choose((int)syscall(SYS_gettid));               \
        for (i_ = 0; i_ < (times); i_++) {              \
            if ((long)(call) < 0) {                     \
                f_ = errno;                             \
            }                                           \
        }                                               \
        row(where, name, times, f_);                    \
    } while (0)

static long listed(int fd)
{
    long n, all = 0;

    lseek(fd, 0, SEEK_SET);
    while ((n = syscall(SYS_getdents64, fd, buf, sizeof(buf))) > 0) {
        all += n;
    }
    return n < 0 ? n : all;
}

/* Each kind of call on the file system `where` at `at`; `names` for one that
 * can change names here. */
static void one(const char *where, const char *at, int names, int server)
{
    struct stat st;
    struct statvfs vs;
    char f[64], d[64], g[64];
    int fd, dir;

    snprintf(f, sizeof(f), "%s/f", at);
    snprintf(g, sizeof(g), "%s/g", at);
    snprintf(d, sizeof(d), "%s/d", at);
    fd = open(f, O_RDWR | O_CREAT, 0644);
    if (fd < 0) {
        printf("count: %s: %s\n", f, strerror(errno));
        bad++;
        return;
    }
    (void)!write(fd, buf, 65536);
    COUNT(where, "walk (stat)", TIMES, stat(f, &st));
    COUNT(where, "open and close", TIMES, close(open(f, O_RDONLY)));
    COUNT(where, "open to write", TIMES, close(open(f, O_RDWR)));
    COUNT(where, "read 4 KiB", TIMES, pread(fd, buf, 4096, 0));
    COUNT(where, "write 4 KiB", TIMES, pwrite(fd, buf, 4096, 0));
    COUNT(where, "fstat", TIMES, fstat(fd, &st));
    dir = open(at, O_RDONLY | O_DIRECTORY);
    COUNT(where, "listing", TIMES, listed(dir));
    close(dir);
    COUNT(where, "fsync", TIMES, fsync(fd));
    COUNT(where, "ftruncate", TIMES, ftruncate(fd, i_ & 1 ? 65536 : 60000));
    COUNT(where, "statvfs", TIMES, statvfs(f, &vs));
    if (names) {
        COUNT(where, "create and unlink", TIMES, (close(open(g, O_CREAT | O_RDWR, 0644)), unlink(g)));
        COUNT(where, "mkdir and rmdir", TIMES, (mkdir(d, 0755), rmdir(d)));
        COUNT(where, "rename", TIMES, rename(i_ & 1 ? g : f, i_ & 1 ? f : g));
    }
    close(fd);
    if (server) {
        choose(server);
        for (fd = 0; fd < TIMES; fd++) {
            stat(f, &st);
        }
        row(where, "the server, a stat", TIMES, 0);
    }
}

static void mounts(const char *where, const char *dev, const char *type, const char *at,
                   const char *opt)
{
    int i, f = 0;

    for (i = 0; i < 10; i++) {
        choose((int)syscall(SYS_gettid));
        if (mount(dev, at, type, 0, opt) != 0) {
            f = errno;
        }
        if (i == 9) {
            row(where, "mount", 1, f);
        }
        choose((int)syscall(SYS_gettid));
        if (umount(at) != 0) {
            f = errno;
        }
        if (i == 9) {
            row(where, "umount", 1, f);
        }
    }
}

static void must(const char *what, long rc)
{
    if (rc < 0) {
        printf("count: %s: %s\n", what, strerror(errno));
        bad++;
    }
}

/* Programs beside: each loops one call for `ms` and gives its longest. */
struct beside { double worst; long times; };
static struct beside *seen;
static volatile int *stop;

static long probe(int kind, int krffs)
{
    struct stat st;
    char b[512];
    int fd;
    long rc = 0;

    switch (kind) {
    case 0:
        return stat("/sbin/init", &st);
    case 1:
        rc = pread(krffs, b, 512, 0);
        return rc;
    case 2:
        fd = open("/proc/self/maps", O_RDONLY);
        rc = read(fd, b, sizeof(b));
        close(fd);
        return rc;
    case 3:
        fd = open("/t/b", O_CREAT | O_RDWR, 0600);
        close(fd);
        return unlink("/t/b");
    default:
        rc = fork();
        if (rc == 0) {
            _exit(0);
        }
        return waitpid((pid_t)rc, NULL, 0);
    }
}

static const char *const kinds[] = {"stat on the first root", "read on the first root",
                                    "/proc/self/maps", "create and unlink, tmpfs", "fork and wait"};
#define KINDS 5

/* What the load does: the calls of one program on the slow volume. */
static long load(const char *at, int k)
{
    char f[64], g[64];
    struct stat st;
    int fd, dir;
    long n = 0;
    double until = now() + 6000;

    snprintf(f, sizeof(f), "%s/s%d", at, k);
    snprintf(g, sizeof(g), "%s/r%d", at, k);
    while (now() < until) {
        fd = open(f, O_CREAT | O_RDWR | O_TRUNC, 0644);
        n += write(fd, buf, 65536) > 0;
        n += fsync(fd) == 0;
        n += pread(fd, buf, 65536, 0) > 0;
        close(fd);
        n += stat(f, &st) == 0;
        dir = open(at, O_RDONLY | O_DIRECTORY);
        n += listed(dir) > 0;
        close(dir);
        n += rename(f, g) == 0;
        n += unlink(g) == 0;
    }
    return n;
}

static void waits(const char *where, const char *at, int loads)
{
    int k, krffs = open("/sbin/init", O_RDONLY);
    pid_t p[KINDS], l[4];

    *stop = 0;
    memset(seen, 0, sizeof(*seen) * KINDS);
    for (k = 0; k < loads; k++) {
        l[k] = fork();
        if (l[k] == 0) {
            _exit(load(at, k) > 0 ? 0 : 1);
        }
    }
    for (k = 0; k < KINDS; k++) {
        p[k] = fork();
        if (p[k] == 0) {
            while (!*stop) {
                double t = now();

                probe(k, krffs);
                t = now() - t;
                if (t > seen[k].worst) {
                    seen[k].worst = t;
                }
                seen[k].times++;
                usleep(500);
            }
            _exit(0);
        }
    }
    if (!loads) {
        sleep(3);
    }
    for (k = 0; k < loads; k++) {
        waitpid(l[k], NULL, 0);
    }
    *stop = 1;
    for (k = 0; k < KINDS; k++) {
        waitpid(p[k], NULL, 0);
        printf("count: beside %-12s %-26s longest %8.3f ms of %ld\n", where, kinds[k],
               seen[k].worst, seen[k].times);
    }
    close(krffs);
}

/** The path of disk N, in a buffer that the next call writes again. */
static const char *disk_name(int n)
{
    static char name[32];

    snprintf(name, sizeof(name), "/dev/disk%d", n);
    return name;
}

int main(void)
{
    int slow[2] = {3, 4};
    static const char ovl[] = "lowerdir=/e/low,upperdir=/e/up,workdir=/e/work";
    pid_t server;
    char *m;
    int fd;

    mkdir("/t", 0755);
    mkdir("/g", 0755);
    mkdir("/fat", 0755);
    mkdir("/ex", 0755);
    mkdir("/e", 0755);
    mkdir("/o", 0755);
    mkdir("/sfat", 0755);
    mkdir("/sex", 0755);
    mount("proc", "/proc", "proc", 0, "");
    must("tmpfs", mount("t", "/t", "tmpfs", 0, ""));
    must("debugfs", mount("g", "/g", "debugfs", 0, ""));
    calls = open("/g/bkl/calls", O_RDWR);
    must("bkl/calls", calls);
    m = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    ctl = (void *)m;
    seen = (void *)(m + 8192);
    stop = (void *)(m + 16384);
    must("FAT", mount("/dev/disk0", "/fat", "vfat", 0, ""));
    must("exFAT", mount("/dev/disk1", "/ex", "exfat", 0, ""));
    must("ext2", mount("/dev/disk2", "/e", "ext2", 0, ""));
    mkdir("/e/low", 0755);
    mkdir("/e/up", 0755);
    mkdir("/e/work", 0755);
    close(open("/e/low/f", O_CREAT | O_RDWR, 0644));
    must("overlay", mount("o", "/o", "overlay", 0, ovl));
    one("fat", "/fat", 1, 0);
    one("exfat", "/ex", 1, 0);
    one("overlay", "/o", 1, 0);
    server = fstart("/u", ctl);
    must("fuse", server);
    one("fuse", "/u", 0, server);
    must("umount fat", umount("/fat"));
    must("umount exfat", umount("/ex"));
    must("umount overlay", umount("/o"));
    mounts("fat", "/dev/disk0", "vfat", "/fat", "");
    mounts("exfat", "/dev/disk1", "exfat", "/ex", "");
    mounts("overlay", "o", "overlay", "/o", ovl);
    choose((int)syscall(SYS_gettid));
    fd = umount("/u");
    row("fuse", "umount", 1, fd ? errno : 0);
    waits("nothing", "", 0);
    /* A guest that starts from an ext2 disk has it before the sticks. */
    if (access("/dev/disk3p1", F_OK) == 0) {
        slow[0]++;
        slow[1]++;
    }
    for (fd = 0; fd < 100 && access(disk_name(slow[1]), F_OK) != 0; fd++) {
        usleep(100000);
    }
    must("slow FAT", mount(disk_name(slow[0]), "/sfat", "vfat", 0, ""));
    must("slow exFAT", mount(disk_name(slow[1]), "/sex", "exfat", 0, ""));
    waits("slow FAT", "/sfat", 2);
    waits("slow exFAT", "/sex", 2);
    memset(ctl, 0, sizeof(*ctl));
    server = fstart("/u", ctl);
    ctl->delay = 200;
    waits("slow FUSE", "/u", 2);
    printf("count: end, %d failed\n", bad);
    reboot(RB_POWER_OFF);
    return 0;
}
