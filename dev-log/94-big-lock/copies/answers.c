/*
 * answers: what copy_file_range, cachestat, fadvise64, readahead, vmsplice,
 * close_range, creat, stat and lstat answer over every kind of descriptor,
 * range, flag and caller, and what each leaves behind. Two kernels must print
 * the same lines. Run as init with an empty ext2 as second disk; powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_close_range
#define SYS_close_range 436
#endif
#ifndef SYS_cachestat
#define SYS_cachestat 451
#endif
#define SIZE 20000

static unsigned char data[1 << 17], back[1 << 17];
static int line;

static unsigned sum(const void *p, long n)
{
    const unsigned char *b = p;
    unsigned h = 2166136261u;

    while (n-- > 0) {
        h = (h ^ *b++) * 16777619u;
    }
    return h;
}

/* A descriptor of each kind: a path and flags, or a maker. */
struct kind {
    const char *name, *path;
    int flags, make;
};

static const struct kind kinds[] = {
    {"ext2", "/e/f", O_RDWR, 0},
    {"ext2-r", "/e/f", O_RDONLY, 0},
    {"ext2-w", "/e/f", O_WRONLY, 0},
    {"ext2-a", "/e/f", O_RDWR | O_APPEND, 0},
    {"ext2-direct", "/e/f", O_RDWR | O_DIRECT, 0},
    {"ext2-path", "/e/f", O_PATH, 0},
    {"ext2-dir", "/e", O_RDONLY, 0},
    {"ext2-bind", "/b/f", O_RDWR, 0},
    {"ext2-ro", "/ro/f", O_RDONLY, 0},
    {"ext2-empty", "/e/z", O_RDWR, 0},
    {"ext2-hole", "/e/h", O_RDWR, 0},
    {"ext2-root", "/e/root", O_RDONLY, 0},
    {"ext2-any", "/e/any", O_RDONLY, 0},
    {"tmpfs", "/t/f", O_RDWR, 0},
    {"tmpfs-r", "/t/f", O_RDONLY, 0},
    {"tmpfs-dir", "/t", O_RDONLY, 0},
    {"overlay", "/o/f", O_RDWR, 0},
    {"overlay-low", "/o/low", O_RDONLY, 0},
    {"krffs", "/k/f", O_RDWR, 0},
    {"krffs-r", "/k/f", O_RDONLY, 0},
    {"krffs-w", "/k/f", O_WRONLY, 0},
    {"krffs-dir", "/k", O_RDONLY, 0},
    {"krffs-root", "/", O_RDONLY, 0},
    {"proc", "/proc/self/status", O_RDONLY, 0},
    {"proc-dir", "/proc/self", O_RDONLY, 0},
    {"proc-sys", "/proc/sys/kernel/ostype", O_RDONLY, 0},
    {"sys", "/sys/kernel/uevent_seqnum", O_RDONLY, 0},
    {"debugfs", "/g/bkl/calls", O_RDONLY, 0},
    {"null", "/dev/null", O_RDWR, 0},
    {"zero", "/dev/zero", O_RDWR, 0},
    {"null-ext2", "/e/null", O_RDWR, 0},
    {"disk", "/dev/disk0", O_RDONLY, 0},
    {"fifo", "/e/p", O_RDWR | O_NONBLOCK, 0},
    {"pipe-r", NULL, 0, 1},
    {"pipe-w", NULL, 0, 2},
    {"socket", NULL, 0, 3},
    {"eventfd", NULL, 0, 4},
    {"epoll", NULL, 0, 5},
    {"memfd", NULL, 0, 6},
    {"none", NULL, 0, 7},
    {"minus", NULL, 0, 8},
};
#define KINDS (int)(sizeof(kinds) / sizeof(kinds[0]))

static int other[2]; /* the other end of a made pair, kept open */

static int get(const struct kind *k)
{
    int p[2] = {-1, -1}, fd;

    other[0] = other[1] = -1;
    if (k->path) {
        return open(k->path, k->flags);
    }
    switch (k->make) {
    case 1:
        pipe2(p, O_NONBLOCK);
        write(p[1], data, 5000);
        other[0] = p[1];
        return p[0];
    case 2:
        pipe2(p, O_NONBLOCK);
        other[0] = p[0];
        return p[1];
    case 3:
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, p);
        other[0] = p[1];
        return p[0];
    case 4:
        return eventfd(3, EFD_NONBLOCK);
    case 5:
        return epoll_create1(0);
    case 6:
        fd = memfd_create("m", 0);
        write(fd, data, SIZE);
        lseek(fd, 0, SEEK_SET);
        return fd;
    case 7:
        return 900;
    default:
        return -1;
    }
}

static void drop(int fd)
{
    if (fd >= 0 && fd != 900) {
        close(fd);
    }
    if (other[0] >= 0) {
        close(other[0]);
    }
}

static void put(const char *p, const void *what, long n, int mode, int uid)
{
    int fd = open(p, O_CREAT | O_RDWR | O_TRUNC, 0644);

    if (fd < 0 || write(fd, what, n) != n) {
        printf("answers: %s: %s\n", p, strerror(errno));
    }
    fchown(fd, uid, uid);
    fchmod(fd, mode);
    close(fd);
}

static void restore(void)
{
    static const char *files[] = {"/e/f", "/t/f", "/o/f", "/k/f"};
    int i, fd;

    for (i = 0; i < 4; i++) {
        fd = open(files[i], O_RDWR);
        ftruncate(fd, SIZE);
        pwrite(fd, data, SIZE, 0);
        close(fd);
    }
    truncate("/e/z", 0);
    truncate("/e/h", 0);
    truncate("/e/h", 50000);
}

/* The contents of what `k` names, by a digest. */
static unsigned left(const struct kind *k, long long *size)
{
    struct stat st;
    long n;
    int fd = k->path && stat(k->path, &st) == 0 && S_ISREG(st.st_mode) &&
                     strncmp(k->path, "/proc", 5) != 0 && strncmp(k->path, "/sys", 4) != 0 &&
                     strncmp(k->path, "/g", 2) != 0
                 ? open(k->path, O_RDONLY)
                 : -1;

    *size = -1;
    if (fd < 0) {
        return 0;
    }
    *size = st.st_size;
    n = pread(fd, back, sizeof(back), 0);
    close(fd);
    return sum(back, n);
}

/* ---- copy_file_range ---- */

static void copy_one(const struct kind *a, const struct kind *b, int how)
{
    long long at[2] = {100, 3000}, was[2], size;
    long long *in = NULL, *out = NULL;
    int fi, fo, keep[2], flags = 0, err;
    unsigned long len = 9000;
    unsigned h;
    long rc;

    fi = get(a);
    keep[0] = other[0];
    fo = get(b);
    keep[1] = other[0];
    switch (how) {
    case 1:
        in = &at[0], out = &at[1];
        break;
    case 2:
        in = &at[0], at[0] = SIZE - 10;
        break;
    case 3:
        in = &at[0], at[0] = -1;
        break;
    case 4:
        out = &at[1], at[1] = 0x7ffffffffffffff0ll;
        break;
    case 5:
        flags = 1;
        break;
    case 6:
        in = (long long *)16;
        break;
    case 7:
        len = (unsigned long)-1;
        break;
    case 8:
        len = 0;
        break;
    }
    errno = 0;
    rc = syscall(SYS_copy_file_range, fi, in, fo, out, len, flags);
    err = rc < 0 ? errno : 0;
    was[0] = lseek(fi, 0, SEEK_CUR);
    was[1] = lseek(fo, 0, SEEK_CUR);
    other[0] = keep[0];
    drop(fi);
    other[0] = keep[1];
    drop(fo);
    h = left(b, &size);
    printf("answers: %d copy %d %s %s: %ld %d at %lld %lld pos %lld %lld left %lld %x\n", ++line,
           how, a->name, b->name, rc, err, at[0], at[1], was[0], was[1], size,
           a->path && strncmp(a->path, "/proc", 5) == 0 ? 0 : h);
    if (rc > 0) {
        restore();
    }
}

static void copies(void)
{
    int a, b, how;

    for (a = 0; a < KINDS; a++) {
        for (b = 0; b < KINDS; b++) {
            copy_one(&kinds[a], &kinds[b], 0);
            if (a < 23 && b < 23 && a % 3 == b % 3) {
                for (how = 1; how < 9; how++) {
                    copy_one(&kinds[a], &kinds[b], how);
                }
            }
        }
    }
}

/* ---- cachestat, fadvise64 and readahead ---- */

static void cachestats(int who)
{
    static const unsigned long long ranges[][2] = {
        {0, 0}, {0, 100}, {4096, 8192}, {5000, ~0ull}, {1ull << 40, 5}, {~0ull, 2}, {100, 0}};
    unsigned long long cs[5];
    int k, r, fd, err;
    long rc;

    for (k = 0; k < KINDS; k++) {
        fd = get(&kinds[k]);
        for (r = 0; r < 10; r++) {
            memset(cs, 0, sizeof(cs));
            errno = 0;
            rc = r < 7    ? syscall(SYS_cachestat, fd, ranges[r], cs, 0)
                 : r == 7 ? syscall(SYS_cachestat, fd, ranges[0], cs, 1)
                 : r == 8 ? syscall(SYS_cachestat, fd, 16, cs, 0)
                          : syscall(SYS_cachestat, fd, ranges[0], 16, 0);
            err = rc < 0 ? errno : 0;
            printf("answers: %d cachestat %d %s %d: %ld %d %llu %llu %llu %llu\n", ++line, who,
                   kinds[k].name, r, rc, err, cs[0], cs[1], cs[2], cs[3]);
        }
        drop(fd);
    }
}

static long advise(int fd, long long at, long long len, int advice, int form)
{
#ifdef __i386__
    if (form == 0) {
        return syscall(SYS_fadvise64_64, fd, (int)at, (int)(at >> 32), (int)len, (int)(len >> 32),
                       advice);
    }
    return syscall(SYS_fadvise64, fd, (int)at, (int)(at >> 32), (int)len, advice);
#else
    (void)form;
    return syscall(SYS_fadvise64, fd, at, len, advice);
#endif
}

static long ahead(int fd, long long at, long len)
{
#ifdef __i386__
    return syscall(SYS_readahead, fd, (int)at, (int)(at >> 32), len);
#else
    return syscall(SYS_readahead, fd, at, len);
#endif
}

static void advices(void)
{
    static const long long ranges[][2] = {{0, 0}, {4096, 8192}, {-1, 10}, {5, -1}, {1ll << 40, 0}};
    int k, r, a, fd, form;
    unsigned h;
    long rc[2], n;

    for (k = 0; k < KINDS; k++) {
        for (form = 0; form < 2; form++) {
            fd = get(&kinds[k]);
            for (r = 0; r < 5; r++) {
                printf("answers: %d advise %d %s %d:", ++line, form, kinds[k].name, r);
                for (a = -1; a < 8; a++) {
                    errno = 0;
                    rc[0] = advise(fd, ranges[r][0], ranges[r][1], a, form);
                    printf(" %ld/%d", rc[0], errno);
                    if (k < 23 && a >= 0) {
                        /* A read under the advice must give the file. */
                        n = pread(fd, back, 8192, 4096);
                        h = n > 0 ? sum(back, n) : 0;
                        printf("/%ld/%x", n, h);
                    }
                }
                errno = 0;
                rc[1] = ahead(fd, ranges[r][0], (long)ranges[r][1]);
                printf(" ahead %ld/%d\n", rc[1], errno);
            }
            drop(fd);
        }
    }
}

/* ---- vmsplice ---- */

static void vmsplices(void)
{
    static char big[1 << 17];
    char *none = mmap(NULL, 8192, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *wr = mmap(NULL, 8192, PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *ro = mmap(NULL, 8192, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct iovec v[1100];
    int k, how, fd, err, i;
    long rc, n;

    for (k = 0; k < KINDS; k++) {
        for (how = 0; how < 16; how++) {
            unsigned long count = 1;
            int flags = SPLICE_F_NONBLOCK;

            memset(big, 0, sizeof(big));
            memcpy(big, "some bytes", 10);
            for (i = 0; i < 1100; i++) {
                v[i].iov_base = big + i * 16;
                v[i].iov_len = 5;
            }
            switch (how) {
            case 1:
                count = 0;
                break;
            case 2:
                count = 1100;
                break;
            case 3:
                count = 1024;
                break;
            case 4:
                flags = 0x10;
                break;
            case 5:
                v[0].iov_len = (size_t)-5;
                break;
            case 6:
                v[0].iov_base = (void *)16;
                break;
            case 7:
                v[0].iov_base = none;
                break;
            case 8:
                v[0].iov_base = wr;
                break;
            case 9:
                v[0].iov_base = ro;
                break;
            case 10:
                v[0].iov_len = 0, count = 2;
                break;
            case 11:
                count = 3, v[1].iov_base = none;
                break;
            case 12:
                v[0].iov_len = sizeof(big);
                break;
            case 13:
                flags = SPLICE_F_NONBLOCK | SPLICE_F_GIFT | SPLICE_F_MORE | SPLICE_F_MOVE;
                break;
            case 14:
                count = 2, v[0].iov_base = big + 4090, v[0].iov_len = 5000;
                break;
            case 15:
                count = 1ul << 31;
                break;
            }
            fd = get(&kinds[k]);
            errno = 0;
            rc = syscall(SYS_vmsplice, fd, v, count, flags);
            err = rc < 0 ? errno : 0;
            n = 0;
            if (kinds[k].make == 2) {
                n = read(other[0], back, sizeof(back));
            } else if (kinds[k].make == 1) {
                n = read(fd, back, sizeof(back));
            } else if (kinds[k].path && strcmp(kinds[k].name, "fifo") == 0) {
                n = read(fd, back, sizeof(back));
            }
            printf("answers: %d vmsplice %s %d: %ld %d left %ld %x mem %x\n", ++line, kinds[k].name,
                   how, rc, err, n, sum(back, n > 0 ? n : 0), sum(big, sizeof(big)));
            drop(fd);
        }
    }
    fd = get(&kinds[34]);
    v[0].iov_base = big;
    v[0].iov_len = sizeof(big);
    errno = 0;
    rc = syscall(SYS_vmsplice, fd, v, 1, 0);
    printf("answers: %d vmsplice waits: %ld %d\n", ++line, rc, errno);
    drop(fd);
    fd = get(&kinds[34]);
    close(other[0]);
    signal(SIGPIPE, SIG_IGN);
    errno = 0;
    rc = syscall(SYS_vmsplice, fd, v, 1, 0);
    printf("answers: %d vmsplice no reader: %ld %d\n", ++line, rc, errno);
    other[0] = -1;
    drop(fd);
}

/* ---- close_range ---- */

static void fds(const char *who)
{
    int i, f;

    printf("answers: %d %s:", ++line, who);
    for (i = 0; i < 80; i++) {
        f = fcntl(i, F_GETFD);
        if (f >= 0) {
            printf(" %d%s", i, f & FD_CLOEXEC ? "c" : "");
        }
    }
    printf("\n");
}

static void ranges_of(int share)
{
    static const unsigned asks[][3] = {
        {40, 50, 0},   {40, 50, 4},   {40, 50, 2},  {40, 50, 6}, {41, 41, 0}, {60, 40, 0},
        {40, 50, 1},   {40, 50, 8},   {45, ~0u, 0}, {3, ~0u, 4}, {3, ~0u, 0}, {500, 600, 0},
        {~0u, ~0u, 0}, {3, ~0u, 2},   {0, 0, 4}};
    unsigned a;
    int i, st, p[2];
    char c;

    for (a = 0; a < sizeof(asks) / sizeof(asks[0]); a++) {
        fflush(stdout);
        if (fork() == 0) {
            pid_t kid;
            long rc;

            for (i = 40; i < 52; i++) {
                const struct kind *k = &kinds[(i - 40) * 3];

                st = get(k);
                if (st >= 0 && st != i && st != 900) {
                    dup2(st, i);
                    close(st);
                }
            }
            pipe(p);
            dup2(p[1], 49);
            close(p[1]);
            dup2(1, 60);
            fflush(stdout);
            kid = share ? syscall(SYS_clone, CLONE_FILES | SIGCHLD, 0, 0, 0, 0) : fork();
            if (kid == 0) {
                errno = 0;
                rc = syscall(SYS_close_range, asks[a][0], asks[a][1], asks[a][2]);
                printf("answers: %d close_range %d %u %u %u: %ld %d\n", ++line, share, asks[a][0],
                       asks[a][1], asks[a][2], rc, errno);
                fds("caller has");
                fflush(stdout);
                _exit(0);
            }
            waitpid(kid, &st, 0);
            line += 100;
            fds("maker has");
            fcntl(p[0], F_SETFL, O_NONBLOCK);
            errno = 0;
            rc = read(p[0], &c, 1);
            printf("answers: %d the pipe: %ld %d\n", ++line, rc, errno);
            fflush(stdout);
            _exit(0);
        }
        wait(&st);
        line += 1000;
    }
}

/* ---- creat, stat and lstat ---- */

#ifdef __i386__
struct old {
    unsigned dev, ino;
    unsigned short mode, nlink, uid, gid;
    unsigned rdev, size, blksize, blocks, t[6], pad[2];
};
#define NR_STAT  106
#define NR_LSTAT 107
#else
struct old {
    unsigned long dev, ino, nlink;
    unsigned mode, uid, gid, pad;
    unsigned long rdev, size, blksize, blocks, t[6], rest[3];
};
#define NR_STAT  4
#define NR_LSTAT 6
#endif

static const char longname[300] = {[0 ... 298] = 'n'};

static const char *const paths[] = {
    "/", "/e", "/e/", "/e/f", "/e/f/", "/e/l", "/e/l/", "/e/ld", "/e/ld/", "/e/dangling",
    "/e/loop", "/e/none", "/e/none/x", "/e/f/x", "/e/p", "/e/null", "/e/h", "/e/secret/x",
    "/e/secret", "/t", "/t/f", "/t/l", "/o", "/o/f", "/o/low", "/k", "/k/f", "/k/l", "/k/l/..",
    "/k/f/", "/k/../k/f", "/sbin/init", "/ro/f", "/b/f", "/dev", "/dev/null", "/dev/disk0",
    "/dev/pts", "/dev/zero", "/dev/full", "/proc", "/proc/self", "/proc/self/", "/proc/self/exe", "/proc/self/fd",
    "/proc/1", "/proc/sys/kernel/ostype", "/proc/version", "/proc/self/fd/0", "/proc/self/cwd",
    "/sys", "/sys/block", "/sys/kernel", "/g", "/g/bkl", "", "e/f", "./e/../t/f", "..", ".",
    longname, NULL, (const char *)16};

static void stats(int who)
{
    unsigned i, how;

    for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        const char *p = paths[i];

        for (how = 0; how < 2; how++) {
            struct old o;
            struct statx x;
            long rc;
            int err;

            memset(&o, 0x55, sizeof(o));
            errno = 0;
            rc = syscall(how ? NR_LSTAT : NR_STAT, p, &o);
            err = rc < 0 ? errno : 0;
            printf("answers: %d %s %d %.40s: %ld %d", ++line, how ? "lstat" : "stat", who,
                   !p ? "NULL" : (long)p < 4096 ? "bad" : p, rc, err);
            if (rc == 0) {
                memset(&x, 0, sizeof(x));
                statx(AT_FDCWD, p, how ? AT_SYMLINK_NOFOLLOW : 0, STATX_ALL, &x);
                printf(" %o %d %d:%d %ld %ld %ld %lx", o.mode, (int)o.nlink, o.uid, o.gid,
                       (long)o.size, (long)o.blksize, (long)o.blocks, (long)o.rdev);
                printf(" %s%s%s%s%s%s%s%s", (unsigned)o.ino == (unsigned)x.stx_ino ? "" : " ino",
                       o.dev == makedev(x.stx_dev_major, x.stx_dev_minor) ? "" : " dev",
                       o.mode == x.stx_mode && o.nlink == x.stx_nlink ? "" : " mode",
                       o.uid == x.stx_uid && o.gid == x.stx_gid ? "" : " owner",
                       o.size == x.stx_size ? "" : " size",
                       o.blocks == x.stx_blocks && o.blksize == x.stx_blksize ? "" : " blocks",
                       (unsigned)o.t[2] == (unsigned)x.stx_mtime.tv_sec &&
                               o.t[3] == x.stx_mtime.tv_nsec
                           ? ""
                           : " mtime",
                       (unsigned)o.t[4] == (unsigned)x.stx_ctime.tv_sec ? "" : " ctime");
            }
            printf("\n");
        }
    }
    errno = 0;
    i = syscall(NR_STAT, "/e/f", NULL);
    printf("answers: %d stat into NULL: %d %d\n", ++line, (int)i, errno);
    i = syscall(NR_STAT, "/e/f", 16);
    printf("answers: %d stat into 16: %d %d\n", ++line, (int)i, errno);
}

static void creats(int who)
{
    static const char *const names[] = {"/e/c", "/e/c", "/e/f2", "/e/secret/c", "/e/none/c", "/e",
                                        "/t/c", "/k/c", "/o/c", "/o/low2", "/e/l2", "/e/dangling2",
                                        "/dev/null", "/ro/c", "/proc/c", "/sys/c", "/e/c/", "",
                                        "/e/root", longname, NULL};
    struct stat st;
    unsigned i;
    int fd, err;

    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        errno = 0;
        fd = syscall(SYS_creat, names[i], 0640);
        err = fd < 0 ? errno : 0;
        memset(&st, 0, sizeof(st));
        if (names[i]) {
            lstat(names[i], &st);
        }
        printf("answers: %d creat %d %.40s: %s %d %o %d %lld fl %x\n", ++line, who,
               names[i] ? names[i] : "NULL", fd < 0 ? "no" : "made", err, st.st_mode, st.st_uid,
               S_ISREG(st.st_mode) ? (long long)st.st_size : -1, fd < 0 ? 0 : fcntl(fd, F_GETFL));
        if (fd >= 0) {
            close(fd);
        }
    }
}

static void as(int uid, void (*what)(int))
{
    int st;

    fflush(stdout);
    if (fork() == 0) {
        if (uid) {
            syscall(SYS_setgroups, 0, NULL);
            setresgid(uid, uid, uid);
            setresuid(uid, uid, uid);
        }
        umask(022);
        what(uid);
        fflush(stdout);
        _exit(0);
    }
    wait(&st);
    if (st) {
        printf("answers: a child ended %x\n", st);
    }
    line += 10000;
}

int main(void)
{
    unsigned i;

    for (i = 0; i < sizeof(data); i++) {
        data[i] = (unsigned char)(i * 31 + (i >> 8) * 7 + 1);
    }
    mkdir("/e", 0755), mkdir("/t", 0755), mkdir("/ro", 0755), mkdir("/o", 0755), mkdir("/b", 0755);
    mkdir("/proc", 0755), mkdir("/dev", 0755), mkdir("/sys", 0755), mkdir("/g", 0755);
    mkdir("/k", 0777);
    if (mount("/dev/disk0", "/e", "ext2", 0, "") != 0) {
        printf("answers: ext2: %s\n", strerror(errno));
    }
    mount("t", "/t", "tmpfs", 0, "");
    mount("p", "/proc", "proc", 0, "");
    mount("s", "/sys", "sysfs", 0, "");
    mount("g", "/g", "debugfs", 0, "");
    chmod("/e", 0777), chmod("/t", 0777), chmod("/k", 0777);
    mkdir("/t/lo", 0755), mkdir("/t/up", 0755), mkdir("/t/wk", 0755);
    put("/t/lo/low", data, SIZE, 0644, 0);
    put("/t/lo/low2", data, SIZE, 0666, 0);
    if (mount("o", "/o", "overlay", 0, "lowerdir=/t/lo,upperdir=/t/up,workdir=/t/wk") != 0) {
        printf("answers: overlay: %s\n", strerror(errno));
    }
    put("/e/f", data, SIZE, 0644, 0), put("/t/f", data, SIZE, 0644, 0);
    put("/o/f", data, SIZE, 0644, 0), put("/k/f", data, SIZE, 0644, 0);
    put("/e/z", "", 0, 0644, 1000), put("/e/h", "", 0, 0644, 1000);
    put("/e/root", data, SIZE, 0644, 0), put("/e/any", data, SIZE, 0666, 0);
    put("/e/f2", data, SIZE, 0666, 0), put("/e/dangling-not", "", 0, 0644, 0);
    mkdir("/e/secret", 0700);
    put("/e/secret/x", data, 10, 0644, 0);
    symlink("f", "/e/l"), symlink("secret", "/e/ld"), symlink("nowhere", "/e/dangling");
    symlink("loop", "/e/loop"), symlink("f2", "/e/l2"), symlink("made", "/e/dangling2");
    symlink("f", "/t/l"), symlink("f", "/k/l");
    mkfifo("/e/p", 0666);
    mknod("/e/null", S_IFCHR | 0666, makedev(1, 3));
    chown("/dev/zero", 1000, 1001);
    chown("/dev/full", 70000, 0);
    mount("/e", "/b", NULL, MS_BIND, NULL);
    mount("/e", "/ro", NULL, MS_BIND, NULL);
    mount(NULL, "/ro", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL);
    restore();
    chdir("/");
    copies();
    line = 100000;
    advices();
    line = 200000;
    vmsplices();
    line = 300000;
    ranges_of(0);
    ranges_of(1);
    line = 400000;
    as(0, stats), as(1000, stats);
    line = 500000;
    as(1000, creats), as(0, creats);
    line = 600000;
    for (i = 0; i < 13; i++) {
        int fd = open(kinds[i].path, O_RDONLY);

        while (read(fd, back, sizeof(back)) > 0) {
        }
        close(fd);
    }
    sync();
    as(0, cachestats), as(1000, cachestats);
    printf("answers: end\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
