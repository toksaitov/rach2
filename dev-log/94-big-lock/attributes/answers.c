/*
 * answers: what the calls that change attributes and sizes, and statfs, answer
 * over many paths, flags and callers, and what each leaves in the file and in
 * an inotify queue. Two kernels must print the same lines. Run as init with an
 * empty ext2 as second disk; powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_fchmodat2
#define SYS_fchmodat2 452
#endif
#ifndef AT_EMPTY_PATH
#define AT_EMPTY_PATH 0x1000
#endif

static int in, dfd, line, who;
static char ev[65536], longname[5000];

/* The state of the file `p` itself, times left out when they are now's. */
static void state(char *out, int size, const char *p, int at)
{
    struct stat st;

    if (!p || (long)p < 4096 || fstatat(at, p, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        snprintf(out, size, "-");
        return;
    }
    snprintf(out, size, "%o %d:%d %lld %lld %lld", (unsigned)st.st_mode, (int)st.st_uid,
             (int)st.st_gid, (long long)st.st_size,
             st.st_atime < 1000000 ? (long long)st.st_atime : -1,
             st.st_mtime < 1000000 ? (long long)st.st_mtime : -1);
}

static void said(const char *call, const char *p, int at, long rc, int err)
{
    char now[128], what[512];
    int n, got, used = 0;

    what[0] = 0;
    while ((got = read(in, ev, sizeof(ev))) > 0) {
        for (n = 0; n < got;) {
            struct inotify_event *e = (struct inotify_event *)(ev + n);

            if (used < 400) {
                used += snprintf(what + used, sizeof(what) - used, " %d/%x/%s", e->wd, e->mask,
                                 e->len ? e->name : "");
            }
            n += sizeof(*e) + e->len;
        }
    }
    state(now, sizeof(now), p, at);
    while ((got = read(in, ev, sizeof(ev))) > 0) {
    }
    printf("answers: %d %d %s %.40s: %ld %d [%s]%s\n", who, ++line, call,
           !p               ? "NULL"
           : (long)p < 4096 ? "bad"
                            : p,
           rc, rc < 0 ? err : 0, now, what);
}

#define SAY(call, p, at, x)            \
    do {                               \
        long rc_;                      \
        errno = 0;                     \
        rc_ = (x);                     \
        said(call, p, at, rc_, errno); \
    } while (0)

static void restore(void)
{
    /* As root, put the tree back to the same start. */
    static const char *files[] = {"d/f", "d/set", "d/own", "d/none", "d/sub/deep"};
    struct timespec t[2] = {{11, 0}, {22, 0}};
    unsigned i;

    for (i = 0; i < 5; i++) {
        chown(files[i], i == 2 ? 1000 : 0, i == 2 ? 1000 : 0);
        chmod(files[i], i == 1 ? 06755 : i == 3 ? 0 : 0644);
        truncate(files[i], 5000);
        if (i == 1) {
            chmod(files[i], 06755);
        }
        utimensat(AT_FDCWD, files[i], t, 0);
    }
    chown("d", 0, 0);
    chmod("d", 0755);
    utimensat(AT_FDCWD, "d", t, 0);
    utimensat(AT_FDCWD, "d/l", t, AT_SYMLINK_NOFOLLOW);
    lchown("d/l", 0, 0);
    while (read(in, ev, sizeof(ev)) > 0) {
    }
}

static void one_path(int at, const char *p)
{
    struct timespec both[2] = {{100, 5}, {200, 6}}, a[2] = {{300, 7}, {0, UTIME_OMIT}},
                    m[2] = {{0, UTIME_OMIT}, {400, 8}}, now[2] = {{0, UTIME_NOW}, {0, UTIME_NOW}},
                    bad[2] = {{0, 1000000000}, {0, 0}};
    struct statfs sf;
    long rc;
    int flags, fl[3] = {0, AT_SYMLINK_NOFOLLOW, 0x40000};
    int i;

    for (i = 0; i < 3; i++) {
        flags = fl[i];
        SAY("fchmodat2", p, at, syscall(SYS_fchmodat2, at, p, 04711, flags));
        SAY("fchownat", p, at, syscall(SYS_fchownat, at, p, 1000, 1001, flags));
        SAY("fchownat-1", p, at, syscall(SYS_fchownat, at, p, -1, -1, flags));
        SAY("fchownat-g", p, at, syscall(SYS_fchownat, at, p, -1, 1000, flags));
        SAY("utimensat", p, at, utimensat(at, p, both, flags));
        SAY("utimensat-a", p, at, utimensat(at, p, a, flags));
        SAY("utimensat-m", p, at, utimensat(at, p, m, flags));
        SAY("utimensat-now", p, at, utimensat(at, p, now, flags));
        SAY("utimensat-null", p, at, utimensat(at, p, NULL, flags));
        SAY("utimensat-bad", p, at, utimensat(at, p, bad, flags));
    }
    SAY("fchmodat", p, at, syscall(SYS_fchmodat, at, p, 02640));
    if (at == AT_FDCWD) {
        SAY("chmod", p, at, syscall(SYS_chmod, p, 06777));
        SAY("lchown", p, at, lchown(p, 1000, 1000));
        SAY("chown", p, at, chown(p, 0, 0));
        SAY("truncate", p, at, truncate(p, 100));
        SAY("truncate-up", p, at, truncate(p, 9000));
        SAY("truncate-neg", p, at, truncate(p, -1));
        errno = 0;
        rc = statfs(p, &sf);
        said("statfs", p, at, rc == 0 ? (long)sf.f_type ^ sf.f_bsize ^ sf.f_flags : rc, errno);
        SAY("statfs-bad", p, at, syscall(SYS_statfs, p, 8));
    }
}

static void one_fd(const char *p, int oflags)
{
    struct timespec both[2] = {{100, 5}, {200, 6}};
    struct statfs sf;
    char name[64], link[64];
    int fd = open(p, oflags);
    long rc;

    snprintf(name, sizeof(name), "%s", p);
    if (fd < 0) {
        printf("answers: %d %d open %s: %d\n", who, ++line, p, errno);
        return;
    }
    while (read(in, ev, sizeof(ev)) > 0) {
    }
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    SAY("fchmod", name, AT_FDCWD, fchmod(fd, 04711));
    SAY("fchown", name, AT_FDCWD, fchown(fd, 1000, 1001));
    SAY("futimens", name, AT_FDCWD, syscall(SYS_utimensat, fd, NULL, NULL, 0));
    SAY("futimens-both", name, AT_FDCWD, futimens(fd, both));
    SAY("ftruncate", name, AT_FDCWD, ftruncate(fd, 77));
    SAY("ftruncate-up", name, AT_FDCWD, ftruncate(fd, 7777));
    SAY("empty chmod", name, AT_FDCWD, syscall(SYS_fchmodat2, fd, "", 0640, AT_EMPTY_PATH));
    SAY("empty chown", name, AT_FDCWD, fchownat(fd, "", 0, 0, AT_EMPTY_PATH));
    SAY("empty utimes", name, AT_FDCWD, utimensat(fd, "", both, AT_EMPTY_PATH));
    SAY("link chmod", name, AT_FDCWD, chmod(link, 0604));
    SAY("link chown", name, AT_FDCWD, chown(link, 5, 6));
    SAY("link utimes", name, AT_FDCWD, utimensat(AT_FDCWD, link, both, 0));
    SAY("link truncate", name, AT_FDCWD, truncate(link, 10));
    errno = 0;
    rc = fstatfs(fd, &sf);
    said("fstatfs", name, AT_FDCWD, rc == 0 ? (long)sf.f_type ^ sf.f_bsize ^ sf.f_flags : rc,
         errno);
    close(fd);
    while (read(in, ev, sizeof(ev)) > 0) {
    }
}

#ifdef __i386__
/* The calls only i386's table has, by number: libc uses the newer ones. */
static void old_calls(const char *p)
{
    int times[4] = {100, 5, 200, 6}, pair[2] = {300, 400};
    static char out[4096];
    long rc;
    int fd, i, sum = 0;

    SAY("chown16", p, AT_FDCWD, syscall(182, p, 1000, 1001));
    SAY("chown16-1", p, AT_FDCWD, syscall(182, p, 0xffff, 0xffff));
    SAY("lchown16", p, AT_FDCWD, syscall(16, p, 1001, 1000));
    SAY("utime", p, AT_FDCWD, syscall(30, p, pair));
    SAY("utime-null", p, AT_FDCWD, syscall(30, p, 0));
    SAY("utimes", p, AT_FDCWD, syscall(271, p, times));
    SAY("futimesat", p, AT_FDCWD, syscall(299, AT_FDCWD, p, times));
    SAY("utimensat32", p, AT_FDCWD, syscall(320, AT_FDCWD, p, times, 0));
    SAY("utimensat32-link", p, AT_FDCWD, syscall(320, AT_FDCWD, p, times, AT_SYMLINK_NOFOLLOW));
    SAY("truncate64", p, AT_FDCWD, syscall(193, p, 300, 0));
    SAY("truncate64-big", p, AT_FDCWD, syscall(193, p, 0, 0x7fffffff));
    for (i = 0; i < 2; i++) {
        memset(out, 0, sizeof(out));
        rc = i ? syscall(268, p, 84, out) : syscall(99, p, out);
        said(i ? "statfs64" : "statfs32", p, AT_FDCWD, rc, errno);
        printf("answers: magic %x size %x flags %x\n", ((int *)out)[0], ((int *)out)[1],
               ((int *)out)[i ? 16 : 11]);
    }
    fd = open(p, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        return;
    }
    while (read(in, ev, sizeof(ev)) > 0) {
    }
    SAY("fchown16", p, AT_FDCWD, syscall(95, fd, 7, 8));
    SAY("fstatfs32", p, AT_FDCWD, syscall(100, fd, out));
    SAY("fstatfs64", p, AT_FDCWD, syscall(269, fd, 84, out));
    if (strncmp(p, "/proc", 5) != 0) {
        memset(out, 0, sizeof(out));
        rc = syscall(141, fd, out, sizeof(out));
        for (i = 0; i < rc; i++) {
            sum = sum * 31 + out[i];
        }
        said("getdents", p, AT_FDCWD, rc, errno);
        lseek(fd, 0, SEEK_SET);
        memset(out, 0, sizeof(out));
        rc = syscall(89, fd, out, 1);
        for (i = 0; i < 300; i++) {
            sum = sum * 31 + out[i];
        }
        said("readdir", p, AT_FDCWD, rc, errno);
        printf("answers: list %x\n", sum);
    }
    close(fd);
}
#endif

static void round_of(void)
{
    static const char *paths[] = {"d/f",
                                  "d/set",
                                  "d/own",
                                  "d/none",
                                  "d/sub/deep",
                                  "d",
                                  "d/",
                                  "d/.",
                                  "d/..",
                                  ".",
                                  "..",
                                  "/",
                                  "",
                                  "d/l",
                                  "d/l/",
                                  "d/ld",
                                  "d/ld/",
                                  "d/ld/deep",
                                  "d/dangling",
                                  "d/loop",
                                  "d/missing",
                                  "d/f/",
                                  "d/f/x",
                                  "d/fifo",
                                  "d/dev",
                                  "//e//d//f",
                                  "/e/./d/../d/f",
                                  "/dev/null",
                                  "/dev/",
                                  "/proc/self/status",
                                  "/proc/self/fd/0",
                                  "/proc/self",
                                  "/sys",
                                  "/sbin/init",
                                  "/krffile",
                                  "/t/f",
                                  "/t",
                                  "/ro/d/f",
                                  "/ro/d/l",
                                  "/ro/d",
                                  "/immut",
                                  "/e/imm",
                                  "/e/app",
                                  "/e/mnt",
                                  "/e/mnt/x",
                                  "/o/f",
                                  "/ot/f",
                                  "/o/new",
                                  "/ot",
                                  "../e/d/f"};
    unsigned i;

    for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        one_path(AT_FDCWD, paths[i]);
#ifdef __i386__
        old_calls(paths[i]);
#endif
    }
    one_path(AT_FDCWD, NULL);
    one_path(AT_FDCWD, (char *)8);
    one_path(AT_FDCWD, longname);
    one_path(dfd, "f");
    one_path(dfd, ".");
    one_path(dfd, "l");
    one_path(dfd, "../d/f");
    one_path(dfd, "/e/d/f");
    one_path(999, "f");
    one_path(0, "f");
    one_fd("d/f", O_RDWR);
    one_fd("d/f", O_RDONLY);
    one_fd("d/f", O_PATH);
    one_fd("d/l", O_PATH | O_NOFOLLOW);
    one_fd("d", O_RDONLY);
    one_fd("d/fifo", O_RDWR);
    one_fd("d/dev", O_RDWR);
    one_fd("/dev/null", O_RDWR);
    one_fd("/dev", O_RDONLY);
    one_fd("/proc/self/status", O_RDONLY);
    one_fd("/krffile", O_RDWR);
    one_fd("/t/f", O_RDWR);
    one_fd("/ro/d/f", O_RDONLY);
    one_fd("/sbin/init", O_RDONLY);
}

static void put(const char *p, const char *text)
{
    int fd = open(p, O_CREAT | O_RDWR, 0644);

    if (fd < 0 || write(fd, text, strlen(text)) < 0) {
        printf("answers: %s: %s\n", p, strerror(errno));
    }
    close(fd);
}

static void as(int uid, int gid, int limit)
{
    int st;

    restore();
    fflush(stdout);
    if (fork() == 0) {
        struct rlimit rl = {4000, 4000};

        if (limit) {
            setrlimit(RLIMIT_FSIZE, &rl);
            signal(SIGXFSZ, SIG_IGN);
        }
        if (uid) {
            setgid(gid);
            setuid(uid);
        }
        round_of();
        fflush(stdout);
        _exit(0);
    }
    wait(&st);
    printf("answers: child %d ended %x\n", who, st);
    who++;
}

int main(void)
{
    int fd, flags;

    memset(longname, 'a', sizeof(longname) - 1);
    mkdir("/e", 0755), mkdir("/t", 0755), mkdir("/ro", 0755), mkdir("/o", 0755);
    mkdir("/proc", 0755), mkdir("/dev", 0755), mkdir("/sys", 0755);
    if (mount("/dev/disk0", "/e", "ext2", 0, "") != 0) {
        printf("answers: ext2: %s\n", strerror(errno));
    }
    mount("t", "/t", "tmpfs", 0, "");
    mount("p", "/proc", "proc", 0, "");
    put("/krffile", "krffs");
    put("/t/f", "tmpfs");
    chdir("/e");
    mkdir("d", 0755), mkdir("d/sub", 0755), mkdir("mnt", 0755);
    mkdir("low", 0755), mkdir("up", 0755), mkdir("work", 0755);
    put("low/f", "lower");
    put("d/f", "f"), put("d/set", "set"), put("d/own", "own"), put("d/none", "none");
    put("d/sub/deep", "deep"), put("imm", "imm"), put("app", "app");
    symlink("f", "d/l"), symlink("sub", "d/ld"), symlink("nowhere", "d/dangling");
    symlink("loop", "d/loop");
    mkfifo("d/fifo", 0644);
    mknod("d/dev", S_IFCHR | 0666, makedev(1, 3));
    mount("t2", "/e/mnt", "tmpfs", 0, "");
    put("/e/mnt/x", "x");
    mount("/e", "/ro", NULL, MS_BIND, NULL);
    mount(NULL, "/ro", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL);
    if (mount("o", "/o", "overlay", 0, "lowerdir=/e/low,upperdir=/e/up,workdir=/e/work") != 0) {
        printf("answers: overlay: %s\n", strerror(errno));
    }
    mkdir("/ot", 0755), mkdir("/t/low", 0755), mkdir("/t/up", 0755), mkdir("/t/work", 0755);
    put("/t/low/f", "lower");
    if (mount("o", "/ot", "overlay", 0, "lowerdir=/t/low,upperdir=/t/up,workdir=/t/work") != 0) {
        printf("answers: overlay: %s\n", strerror(errno));
    }
    put("/o/new", "new");
    fd = open("imm", O_RDONLY);
    flags = 0x10;
    ioctl(fd, _IOW('f', 2, long), &flags);
    close(fd);
    fd = open("app", O_RDONLY);
    flags = 0x20;
    ioctl(fd, _IOW('f', 2, long), &flags);
    close(fd);
    in = inotify_init1(IN_NONBLOCK);
    inotify_add_watch(in, "d", IN_ATTRIB | IN_MODIFY | IN_ACCESS);
    inotify_add_watch(in, "d/f", IN_ATTRIB | IN_MODIFY | IN_ACCESS);
    inotify_add_watch(in, "d/sub", IN_ATTRIB | IN_MODIFY | IN_ACCESS);
    inotify_add_watch(in, ".", IN_ATTRIB | IN_MODIFY | IN_ACCESS);
    inotify_add_watch(in, "/t", IN_ATTRIB | IN_MODIFY | IN_ACCESS);
    inotify_add_watch(in, "/", IN_ATTRIB | IN_MODIFY | IN_ACCESS);
    dfd = open("d", O_PATH | O_DIRECTORY);
    as(0, 0, 0);
    as(1000, 1000, 0);
    as(2000, 1000, 0);
    as(0, 0, 1);
    printf("answers: end\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
