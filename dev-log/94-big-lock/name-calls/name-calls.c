/*
 * name-calls.c: as process 1 of a guest, the time of the calls on names of
 * /proc, /sys and /dev that a start of Steam makes, one kind after another,
 * for one process and for four at once.
 *
 * The number before each kind is how often a start makes it, so that the
 * last line, the sum of number times time, is what the kinds cost a start.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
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

#define PROCESSES 4
#define SPAN 12000000.0 /* the nanoseconds a kind is repeated for */

enum { OPEN, OPENPATH, READ, LINK, STAT, LSTAT, ACCESS, LIST };

/* One kind of call: how often a start of Steam makes it, what it is, and its
 * path, in which %C is a character device's numbers in /sys/dev/char and %P a
 * PCI device's name. */
struct kind {
    int often;
    int op;
    const char *path;
};
static const struct kind kinds[] = {
    {1200, OPEN, "/sys/devices/pci0000:00/%P/vendor"},
    {250, READ, "/sys/devices/pci0000:00/%P/uevent"},
    {300, OPEN, "/sys/bus/pci/devices/%P/class"},
    {1198, OPEN, "/sys/dev/char/%C/uevent"},
    {730, LINK, "/sys/dev/char/%C"},
    {744, LINK, "/sys/dev/char/%C/subsystem"},
    {4380, LINK, "/sys/devices/pci0000:00"},
    {2920, LINK, "/sys/devices/pci0000:00/%P"},
    {433, STAT, "/sys/dev/char/%C/drm"},
    {137, STAT, "/sys/devices/pci0000:00/%P"},
    {211, ACCESS, "/sys/bus/pci"},
    {40, LIST, "/sys/bus/pci/devices"},
    {1000, OPEN, "/proc/self/stat"},
    {600, READ, "/proc/1/status"},
    {300, OPEN, "/proc/self/task/%T/status"},
    {900, OPEN, "/proc/self/fdinfo/3"},
    {250, OPEN, "/proc/self/fd"},
    {260, OPENPATH, "/proc/self/fd/4/sub/file"},
    {3734, LINK, "/proc/self/fd/3"},
    {300, LINK, "/proc/self/exe"},
    {2448, STAT, "/proc/self/fd/3"},
    {214, ACCESS, "/proc/self"},
    {200, LIST, "/proc/self/fd"},
    {600, OPEN, "/dev/null"},
    {505, STAT, "/dev/null"},
    {137, ACCESS, "/dev/null"},
    {67500, OPEN, "/a/sub/deep/tree/of/names/file"},
    {80000, LINK, "/a/sub/deep/tree/of/names/link"},
    {31000, STAT, "/a/sub/deep/tree/of/names/file"},
    {33000, ACCESS, "/a/sub/deep/tree/of/names/none"},
};
#define KINDS (int)(sizeof(kinds) / sizeof(kinds[0]))

/* What the processes share: how many have come to a kind, and the least
 * nanoseconds a call took each of them, with the answer of the first call. */
static struct shared {
    int met;
    double took[PROCESSES][KINDS];
    long said[KINDS];
} *shared;

static char paths[KINDS][256];

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}

/** One call of the kind `op` on `path`: what it answered, or -errno. */
static long call(int op, const char *path)
{
    static char buf[32768];
    struct stat st;
    long rc;
    int fd;

    switch (op) {
    case LINK:
        rc = readlink(path, buf, sizeof(buf));
        break;
    case STAT:
        rc = stat(path, &st);
        break;
    case LSTAT:
        rc = lstat(path, &st);
        break;
    case ACCESS:
        rc = access(path, R_OK);
        break;
    default:
        fd = open(path, (op == OPENPATH ? O_PATH : O_RDONLY) | O_CLOEXEC);
        if (fd < 0) {
            return -errno;
        }
        rc = 0;
        if (op == READ) {
            rc = read(fd, buf, sizeof(buf));
        } else if (op == LIST) {
            long n;

            while ((n = syscall(SYS_getdents64, fd, buf, sizeof(buf))) > 0) {
                rc += n;
            }
        }
        close(fd);
        return rc;
    }
    return rc < 0 ? -errno : rc;
}

/** Every kind once in process `me` of `all`, each begun by all at once: the
 * least of eight spans, so that another load of the host counts little. */
static void run(int me, int all)
{
    int k, s;

    for (k = 0; k < KINDS; k++) {
        double best = 1e18;
        long n = 16, i;

        __atomic_add_fetch(&shared->met, 1, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&shared->met, __ATOMIC_SEQ_CST) < all * (k + 1)) {
            sched_yield();
        }
        shared->said[k] = call(kinds[k].op, paths[k]);
        for (s = 0; s < 8; s++) {
            double t = now(), d;

            for (i = 0; i < n; i++) {
                call(kinds[k].op, paths[k]);
            }
            d = now() - t;
            if (d / n < best) {
                best = d / n;
            }
            if (d < SPAN / 8) {
                n = n * 2 < 100000 ? n * 2 : n;
                s -= d < SPAN / 32 ? 1 : 0;
            }
        }
        shared->took[me][k] = best;
    }
}

/** The first name in `dir` that `want` begins, or any but the dots for NULL,
 * into `out`; "none" when there is none. */
static void first(const char *dir, const char *want, char *out)
{
    DIR *d = opendir(dir);
    struct dirent *e;

    strcpy(out, "none");
    while (d && (e = readdir(d)) != NULL) {
        if (e->d_name[0] != '.' && (!want || strncmp(e->d_name, want, strlen(want)) == 0)) {
            snprintf(out, 64, "%s", e->d_name);
            break;
        }
    }
    if (d) {
        closedir(d);
    }
}

int main(void)
{
    static const char *const verb[] = {"open", "O_PATH", "read", "readlink",
                                       "stat", "lstat", "access", "list"};
    char dev[64], pci[64];
    double sum1 = 0, sum4 = 0;
    int k, i, all;

    mkdir("/proc", 0755);
    mkdir("/sys", 0755);
    mkdir("/dev", 0755);
    mkdir("/a", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    if (open("/dev/console", O_RDWR) == 0) {
        dup2(0, 1);
        dup2(0, 2);
    }
    mount("tmpfs", "/a", "tmpfs", 0, NULL);
    mkdir("/a/sub", 0755);
    mkdir("/a/sub/deep", 0755);
    mkdir("/a/sub/deep/tree", 0755);
    mkdir("/a/sub/deep/tree/of", 0755);
    mkdir("/a/sub/deep/tree/of/names", 0755);
    close(open("/a/sub/deep/tree/of/names/file", O_CREAT | O_WRONLY, 0644));
    close(open("/a/sub/file", O_CREAT | O_WRONLY, 0644));
    symlink("file", "/a/sub/deep/tree/of/names/link");
    dup2(open("/a/sub/file", O_RDONLY), 3);
    dup2(open("/a", O_RDONLY | O_DIRECTORY), 4);
    first("/sys/dev/char", NULL, dev);
    first("/sys/devices/pci0000:00", "0000:", pci);
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    printf("name-calls: device %s, pci %s\n", dev, pci);
    for (all = 1; all <= PROCESSES; all += PROCESSES - 1) {
        shared->met = 0;
        for (i = 0; i < all; i++) {
            if (fork() == 0) {
                for (k = 0; k < KINDS; k++) {
                    const char *from = kinds[k].path;
                    char *to = paths[k];

                    for (; *from; from++) {
                        if (*from == '%') {
                            from++;
                            to += *from == 'T' ? sprintf(to, "%d", (int)getpid())
                                               : sprintf(to, "%s", *from == 'C' ? dev : pci);
                        } else {
                            *to++ = *from;
                        }
                    }
                }
                run(i, all);
                _exit(0);
            }
        }
        while (wait(NULL) > 0) {
        }
        for (k = 0; k < KINDS; k++) {
            double t = 0;

            for (i = 0; i < all; i++) {
                t += shared->took[i][k] / all;
            }
            if (all == 1) {
                sum1 += k < KINDS - 4 ? t * kinds[k].often / 1e6 : 0;
            } else {
                sum4 += k < KINDS - 4 ? t * kinds[k].often / 1e6 : 0;
            }
            printf("name-calls: %d %8.0f ns %6d %-8s %s = %ld\n", all, t, kinds[k].often,
                   verb[kinds[k].op], kinds[k].path, shared->said[k]);
        }
    }
    printf("name-calls: a start's calls on synthetic names: %.1f ms for one, %.1f for four at once\n",
           sum1, sum4);
    printf("name-calls: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
