/*
 * holds: how often each call that copies, steers the page cache or closes a
 * range takes the big lock. Run as init of a guest whose second disk is an
 * empty ext2. Makes each call 100 times on ext2, tmpfs, an overlay and the
 * KRFFS root, reads the thread's row of debugfs's bkl/calls after each, prints
 * calls and holds, and powers off.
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
#include <sys/uio.h>
#include <unistd.h>

#define TIMES 100
#ifdef __i386__
#define NR_STAT   106
#define NR_LSTAT  107
#define NR_ADVISE 272
#define ADVISE(fd, a) syscall(NR_ADVISE, fd, 0, 0, 40000, 0, a)
#define AHEAD(fd)     syscall(SYS_readahead, fd, 0, 0, 40000)
#else
#define NR_STAT   4
#define NR_LSTAT  6
#define NR_ADVISE 221
#define ADVISE(fd, a) syscall(NR_ADVISE, fd, 0l, 40000l, a)
#define AHEAD(fd)     syscall(SYS_readahead, fd, 0l, 40000l)
#endif

static char text[1 << 18], data[40000];
static int calls = -1, bad;
static const char *where;

static void choose(void)
{
    char line[64];

    snprintf(line, sizeof(line), "thread %d", (int)syscall(SYS_gettid));
    if (write(calls, line, strlen(line)) < 0) {
        printf("holds: bkl/calls: %s\n", strerror(errno));
    }
}

/* The calls and holds of syscall `nr` since the last choice. */
static void row(const char *name, int nr, int failed)
{
    unsigned n, count, wall, holds, us, seen = 0, held = 0;
    ssize_t got = pread(calls, text, sizeof(text) - 1, 0);
    char kind[16], *at;

    text[got > 0 ? got : 0] = 0;
    for (at = strtok(text, "\n"); at; at = strtok(NULL, "\n")) {
        if (sscanf(at, "%15s %u %u %u %u %u", kind, &n, &count, &wall, &holds, &us) == 6 &&
            strcmp(kind, "syscall") == 0 && (int)n == nr) {
            seen = count;
            held = holds;
        }
    }
    printf("holds: %-8s %-30s %4u calls %4u holds%s%s\n", where, name, seen, held,
           failed ? " failed: " : "", failed ? strerror(failed) : "");
    bad += failed != 0;
}

#define COUNT(name, nr, call)            \
    do {                                 \
        int i_, f_ = 0;                  \
        choose();                        \
        for (i_ = 0; i_ < TIMES; i_++) { \
            if ((long)(call) < 0) {      \
                f_ = errno;              \
            }                            \
        }                                \
        row(name, nr, f_);               \
    } while (0)

static void one(const char *name, const char *at)
{
    unsigned long long range[2] = {0, 0}, cs[5];
    long long a, b;
    int fd, ro, to, p[2];
    struct iovec v = {data, 100};
    char st[256];
    const char *link_;

    where = name;
    if (chdir(at) != 0) {
        printf("holds: %s: %s\n", at, strerror(errno));
        return;
    }
    fd = open("f", O_CREAT | O_RDWR, 0644);
    write(fd, data, sizeof(data));
    link_ = symlink("f", "l") == 0 ? "l" : "f"; /* KRFFS has no links */
    to = open("g", O_CREAT | O_RDWR, 0644);
    ro = open("f", O_RDONLY);
    pipe(p);
    COUNT("copy_file_range", SYS_copy_file_range,
          (a = 0, b = i_, syscall(SYS_copy_file_range, fd, &a, to, &b, 9000l, 0)));
    COUNT("cachestat, open for writing", 451, syscall(451, fd, range, cs, 0));
    seteuid(1000);
    COUNT("cachestat, another's file", 451,
          syscall(451, ro, range, cs, 0) < 0 && errno == EPERM ? 0 : -1);
    seteuid(0);
    COUNT("fadvise64 WILLNEED", NR_ADVISE, ADVISE(fd, 3));
    COUNT("fadvise64 DONTNEED", NR_ADVISE, ADVISE(fd, 4));
    COUNT("fadvise64 SEQUENTIAL", NR_ADVISE, ADVISE(fd, 2));
    COUNT("readahead", SYS_readahead, AHEAD(fd));
    COUNT("vmsplice in and out of a pipe", SYS_vmsplice,
          (syscall(SYS_vmsplice, p[1], &v, 1l, 0), syscall(SYS_vmsplice, p[0], &v, 1l, 0)));
    COUNT("close_range", 436, (dup2(fd, 50), dup2(p[0], 51), syscall(436, 50, 60, 0)));
    COUNT("close_range CLOEXEC", 436, syscall(436, 3, ~0u, 4));
    COUNT("creat", SYS_creat, close(syscall(SYS_creat, "h", 0644)));
    COUNT("stat", NR_STAT, syscall(NR_STAT, "f", st));
    COUNT("lstat", NR_LSTAT, syscall(NR_LSTAT, link_, st));
    close(fd), close(to), close(ro), close(p[0]), close(p[1]);
}

int main(void)
{
    mkdir("/e", 0755), mkdir("/t", 0755), mkdir("/g", 0755), mkdir("/o", 0755), mkdir("/k", 0755);
    if (mount("/dev/disk0", "/e", "ext2", 0, "") != 0 || mount("t", "/t", "tmpfs", 0, "") != 0 ||
        mount("g", "/g", "debugfs", 0, "") != 0) {
        printf("holds: mount: %s\n", strerror(errno));
    }
    mkdir("/t/lo", 0755), mkdir("/t/up", 0755), mkdir("/t/wk", 0755);
    if (mount("o", "/o", "overlay", 0, "lowerdir=/t/lo,upperdir=/t/up,workdir=/t/wk") != 0) {
        printf("holds: overlay: %s\n", strerror(errno));
    }
    calls = open("/g/bkl/calls", O_RDWR);
    one("ext2", "/e");
    one("tmpfs", "/t");
    one("overlay", "/o");
    one("krffs", "/k");
    printf("holds: end, %d failed\n", bad);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
