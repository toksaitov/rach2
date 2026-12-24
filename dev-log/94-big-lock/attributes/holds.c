/*
 * holds: how often each call that lists a directory, asks a file system
 * for its state or changes a file's attributes or size takes the big lock.
 *
 * Run as init of a guest whose second disk is an empty ext2. Makes each call
 * 100 times in several settings, on ext2 and on tmpfs, reads the thread's row
 * of debugfs's bkl/calls after each, prints calls and holds, and powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>

#define TIMES 100
#ifndef SYS_fchmodat2
#define SYS_fchmodat2 452
#endif
#ifdef __i386__
#define NR_CHOWN   SYS_chown32
#define NR_LCHOWN  SYS_lchown32
#define NR_FCHOWN  SYS_fchown32
#define NR_STATFS  SYS_statfs64
#define NR_FSTATFS SYS_fstatfs64
#define NR_TRUNC   SYS_truncate64
#define NR_FTRUNC  SYS_ftruncate64
#define NR_UTIME   412
#else
#define NR_CHOWN   SYS_chown
#define NR_LCHOWN  SYS_lchown
#define NR_FCHOWN  SYS_fchown
#define NR_STATFS  SYS_statfs
#define NR_FSTATFS SYS_fstatfs
#define NR_TRUNC   SYS_truncate
#define NR_FTRUNC  SYS_ftruncate
#define NR_UTIME   SYS_utimensat
#endif

static char text[1 << 18], dents[1 << 15];
static int calls = -1, dir = -1, fd = -1, list = -1, ipath = -1;
static const char *where;
static int bad;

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
    printf("holds: %-14s %-30s %4u calls %4u holds%s\n", where, name, seen, held,
           failed ? " FAILED" : "");
    bad += failed;
}

#define COUNT(name, nr, call)                    \
    do {                                         \
        int i_, f_ = 0;                          \
        choose();                                \
        for (i_ = 0; i_ < TIMES; i_++) {         \
            if ((long)(call) < 0) {              \
                f_ = errno;                      \
            }                                    \
        }                                        \
        row(name, nr, f_);                       \
        if (f_) {                                \
            printf("holds: %s\n", strerror(f_)); \
        }                                        \
    } while (0)

static long trunc_path(const char *p, long n)
{
#ifdef __i386__
    return syscall(NR_TRUNC, p, n, 0);
#else
    return syscall(NR_TRUNC, p, n);
#endif
}

static long trunc_fd(int f, long n)
{
#ifdef __i386__
    return syscall(NR_FTRUNC, f, n, 0);
#else
    return syscall(NR_FTRUNC, f, n);
#endif
}

static long falloc(int f, int mode, long at, long n)
{
#ifdef __i386__
    return syscall(SYS_fallocate, f, mode, at, 0, n, 0);
#else
    return syscall(SYS_fallocate, f, mode, at, n);
#endif
}

static long stat_fs(const char *p, int f)
{
    static char sf[256];
#ifdef __i386__
    return p ? syscall(NR_STATFS, p, 84, sf) : syscall(NR_FSTATFS, f, 84, sf);
#else
    return p ? syscall(NR_STATFS, p, sf) : syscall(NR_FSTATFS, f, sf);
#endif
}

static long relist(void)
{
    lseek(list, 0, SEEK_SET);
    while (syscall(SYS_getdents64, list, dents, sizeof(dents)) > 0) {
    }
    return 0;
}

static void changes(void)
{
    struct {
        long long v[4];
    } t = {{1, 2, 3, 4}};
    int i;

    COUNT("getdents64", SYS_getdents64, relist());
    COUNT("statfs", NR_STATFS, stat_fs("d/f", -1));
    COUNT("fstatfs", NR_FSTATFS, stat_fs(NULL, fd));
#ifdef SYS_chmod
    COUNT("chmod", SYS_chmod, syscall(SYS_chmod, "d/f", 0600 + (i_ & 7)));
#endif
    COUNT("fchmod", SYS_fchmod, syscall(SYS_fchmod, fd, 0600 + (i_ & 7)));
    COUNT("fchmodat", SYS_fchmodat, syscall(SYS_fchmodat, dir, "f", 0600 + (i_ & 7)));
    COUNT("fchmodat2 empty path", SYS_fchmodat2,
          syscall(SYS_fchmodat2, ipath, "", 0644, AT_EMPTY_PATH));
    COUNT("chmod of a directory", SYS_fchmodat, syscall(SYS_fchmodat, AT_FDCWD, "d", 0755));
    COUNT("chown", NR_CHOWN, syscall(NR_CHOWN, "d/f", i_ & 1, i_ & 3));
    COUNT("lchown of a link", NR_LCHOWN, syscall(NR_LCHOWN, "d/l", i_ & 1, i_ & 3));
    COUNT("fchown", NR_FCHOWN, syscall(NR_FCHOWN, fd, i_ & 1, i_ & 3));
    COUNT("fchownat through a link", SYS_fchownat, syscall(SYS_fchownat, dir, "l", i_ & 1, 0, 0));
    COUNT("utimensat", NR_UTIME, syscall(NR_UTIME, AT_FDCWD, "d/f", &t, 0));
    COUNT("utimensat of a link", NR_UTIME, syscall(NR_UTIME, dir, "l", &t, AT_SYMLINK_NOFOLLOW));
    COUNT("futimens now", NR_UTIME, syscall(NR_UTIME, fd, NULL, NULL, 0));
    COUNT("truncate", NR_TRUNC, trunc_path("d/f", i_ * 50));
    COUNT("ftruncate", NR_FTRUNC, trunc_fd(fd, i_ * 50));
    COUNT("fallocate", SYS_fallocate, falloc(fd, 0, 0, 4096 * (1 + (i_ & 3))));
    COUNT("fallocate punch", SYS_fallocate, falloc(fd, 3, 0, 4096));
    COUNT("readlinkat", SYS_readlinkat, syscall(SYS_readlinkat, dir, "l", dents, 100));
    COUNT("access", SYS_faccessat, syscall(SYS_faccessat, dir, "f", R_OK));
    for (i = 0; i < 3; i++) {
        fchmod(fd, 0644);
    }
}

/* The calls as the owner of the file, without privilege: a set-id bit to clear. */
static void as_user(void)
{
    chown("d", 1000, 1000);
    chown("d/f", 1000, 1000);
    if (setresuid(0, 1000, 0) != 0) {
        printf("holds: setresuid: %s\n", strerror(errno));
    }
    COUNT("truncate clears set-id", NR_TRUNC, (chmod("d/f", 04755), trunc_path("d/f", i_)));
    COUNT("ftruncate clears set-id", NR_FTRUNC, (chmod("d/f", 04755), trunc_fd(fd, i_)));
    if (seteuid(0) != 0) {
        printf("holds: seteuid: %s\n", strerror(errno));
    }
    chown("d/f", 0, 0);
    chown("d", 0, 0);
}

static void one_system(const char *name, const char *at)
{
    static char label[2][32];
    int in, i, n;
    char *m, f[32];

    if (chdir(at) != 0) {
        printf("holds: %s: %s\n", at, strerror(errno));
        return;
    }
    mkdir("d", 0755);
    fd = open("d/f", O_CREAT | O_RDWR, 0644);
    symlink("f", "d/l");
    for (i = 0; i < 100; i++) {
        snprintf(f, sizeof(f), "d/n%d", i);
        close(open(f, O_CREAT | O_WRONLY, 0644));
    }
    dir = open("d", O_PATH | O_DIRECTORY);
    list = open("d", O_RDONLY | O_DIRECTORY);
    ipath = open("d/f", O_PATH);
    where = name;
    changes();
    as_user();
    snprintf(label[0], sizeof(label[0]), "%s mapped", name);
    where = label[0];
    trunc_fd(fd, 65536);
    m = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m != MAP_FAILED) {
        m[0] = 1;
        COUNT("truncate", NR_TRUNC, trunc_path("d/f", 65536 - i_));
        COUNT("ftruncate", NR_FTRUNC, trunc_fd(fd, 65536 - i_));
        COUNT("fallocate", SYS_fallocate, falloc(fd, 0, 0, 4096 * (1 + (i_ & 3))));
        munmap(m, 65536);
    }
    snprintf(label[1], sizeof(label[1]), "%s watched", name);
    where = label[1];
    close(fd);
    close(list);
    in = inotify_init1(IN_NONBLOCK);
    inotify_add_watch(in, "d", IN_ALL_EVENTS);
    fd = open("d/f", O_RDWR);
    list = open("d", O_RDONLY | O_DIRECTORY);
    changes();
    as_user();
    for (n = 0; (i = read(in, dents, sizeof(dents))) > 0;) {
        n += i;
    }
    printf("holds: %-14s %d bytes of events\n", where, n);
    close(in);
    close(fd);
    close(list);
    close(dir);
    close(ipath);
}

int main(void)
{
    mkdir("/e", 0755);
    mkdir("/t", 0755);
    mkdir("/g", 0755);
    if (mount("/dev/vda", "/e", "ext2", 0, "") != 0 &&
        mount("/dev/disk0", "/e", "ext2", 0, "") != 0) {
        printf("holds: ext2: %s\n", strerror(errno));
    }
    if (mount("t", "/t", "tmpfs", 0, "") != 0) {
        printf("holds: tmpfs: %s\n", strerror(errno));
    }
    if (mount("g", "/g", "debugfs", 0, "") != 0) {
        printf("holds: debugfs: %s\n", strerror(errno));
    }
    calls = open("/g/bkl/calls", O_RDWR);
    if (calls < 0) {
        printf("holds: bkl/calls: %s\n", strerror(errno));
    }
    one_system("ext2", "/e");
    one_system("tmpfs", "/t");
    printf("holds: end, %d failed\n", bad);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
