/* Time the short calls of a thread in a container while three other threads
 * hold the kernel's big lock about half of the time, and count the holds and
 * the waits of that thread alone (debugfs's bkl/calls). The guest's init. The
 * container is laid out as bwrap lays it out: a user, a PID and a mount
 * namespace, and a tmpfs for a root with the ext2 volume bound below it. The
 * rows of a plain root are of a process without a container on the ext2
 * volume. A watch of a directory of the volume stands, as every desktop has
 * one, but for the first rows. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TURNS   5
#define TURN_NS 40000000LL
#define LOADS   3
#define DEEP    "/home/u/share/run/usr/lib"

static int calls_fd, dir_fd, fds[8], up[2], ready[2];
static char text[262144], buf[65536];

/** End the guest on a failed operation. */
static void fail(const char *what)
{
    printf("FAIL %s: %s\n", what, strerror(errno));
    if (getpid() == 1 && !up[1])
        reboot(RB_POWER_OFF);
    _exit(1);
}

static long long ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000000LL + t.tv_nsec;
}

/** Make every directory of `path`. */
static void dirs(const char *path)
{
    char b[512], *p;

    strcpy(b, path);
    for (p = b + 1;; p++) {
        char was = *p;

        if (was && was != '/')
            continue;
        *p = '\0';
        if (mkdir(b, 0755) && errno != EEXIST)
            fail(b);
        *p = was;
        if (!was)
            return;
    }
}

static void file(const char *path, int bytes)
{
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);

    if (fd < 0 || (bytes && write(fd, buf, bytes) != bytes) || close(fd))
        fail(path);
}

static void pin(int cpu)
{
    cpu_set_t s;

    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    if (sched_setaffinity(0, sizeof(s), &s))
        fail("affinity");
}

enum { F_EXT2, F_PROC, F_SOCK, F_NULL, F_PIPE, F_TMP, F_UNIX, F_EVENT };

enum op {
    GETTID,
    GETPID,
    GETUID,
    GETPPID,
    READ_EXT2,
    OPEN_EXT2,
    OPENAT_EXT2,
    OPENDIR_EXT2,
    FSTAT_EXT2,
    FSTAT_PROC,
    FSTAT_SOCK,
    FSTAT_NULL,
    FSTAT_PIPE,
    FSTAT_TMP,
    STATX_PATH,
    STATX_FD,
    READ_PROC,
    OPEN_PROC,
    OPEN_NULL,
    OPEN_TMP,
    LIST_PROC,
    LIST_SYS,
    CLOSE_SHARED,
    OPS
};
static const char *const name[OPS] = {"gettid",
                                      "getpid",
                                      "getuid",
                                      "getppid",
                                      "read, ext2",
                                      "open and close, ext2",
                                      "openat and close, ext2",
                                      "open and close, a directory",
                                      "fstat, ext2",
                                      "fstat, /proc",
                                      "fstat, a socket",
                                      "fstat, /dev/null",
                                      "fstat, a pipe",
                                      "fstat, tmpfs",
                                      "statx by path, ext2",
                                      "statx by descriptor, ext2",
                                      "read, /proc",
                                      "open, read and close, /proc",
                                      "open and close, /dev/null",
                                      "open and close, tmpfs",
                                      "list /proc/self",
                                      "list /sys/class",
                                      "duplicate and close, /dev/null"};

static int openclose(int at, const char *path, int flags)
{
    int fd = openat(at, path, flags | O_CLOEXEC);

    return fd < 0 ? -1 : close(fd);
}

static int list(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    long n;

    if (fd < 0)
        return -1;
    while ((n = syscall(SYS_getdents64, fd, buf, sizeof(buf))) > 0)
        ;
    return n < 0 ? -1 : close(fd);
}

static int one(enum op op)
{
    struct stat st;
    struct statx sx;
    char c;
    int fd;

    switch (op) {
    case GETTID:
        return syscall(SYS_gettid) > 0 ? 0 : -1;
    case GETPID:
        return syscall(SYS_getpid) > 0 ? 0 : -1;
    case GETUID:
        return syscall(SYS_getuid) == 0 ? 0 : -1;
    case GETPPID:
        return syscall(SYS_getppid) >= 0 ? 0 : -1;
    case READ_EXT2:
        if (read(fds[F_EXT2], &c, 1) == 1)
            return 0;
        return lseek(fds[F_EXT2], 0, SEEK_SET) == 0 ? 0 : -1;
    case OPEN_EXT2:
        return openclose(AT_FDCWD, DEEP "/f7", O_RDONLY);
    case OPENAT_EXT2:
        return openclose(dir_fd, "f7", O_RDONLY);
    case OPENDIR_EXT2:
        return openclose(AT_FDCWD, DEEP, O_RDONLY | O_DIRECTORY);
    case FSTAT_EXT2:
        return fstat(fds[F_EXT2], &st);
    case FSTAT_PROC:
        return fstat(fds[F_PROC], &st);
    case FSTAT_SOCK:
        return fstat(fds[F_SOCK], &st);
    case FSTAT_NULL:
        return fstat(fds[F_NULL], &st);
    case FSTAT_PIPE:
        return fstat(fds[F_PIPE], &st);
    case FSTAT_TMP:
        return fstat(fds[F_TMP], &st);
    case STATX_PATH:
        return statx(AT_FDCWD, DEEP "/f7", 0, STATX_BASIC_STATS, &sx);
    case STATX_FD:
        return statx(fds[F_EXT2], "", AT_EMPTY_PATH, STATX_BASIC_STATS, &sx);
    case READ_PROC:
        return read(fds[F_PROC], &c, 1) < 0 ? -1 : 0;
    case OPEN_PROC:
        fd = open("/proc/self/stat", O_RDONLY | O_CLOEXEC);
        if (fd < 0 || read(fd, buf, 1024) <= 0)
            return -1;
        return close(fd);
    case OPEN_NULL:
        return openclose(AT_FDCWD, "/dev/null", O_RDONLY);
    case OPEN_TMP:
        return openclose(AT_FDCWD, "/tmp/f", O_RDONLY);
    case CLOSE_SHARED:
        fd = fcntl(fds[F_NULL], F_DUPFD_CLOEXEC, 3);
        return fd < 0 ? -1 : close(fd);
    case LIST_PROC:
        return list("/proc/self");
    default:
        return list("/sys/class");
    }
}

/** The holds and the wait of the chosen thread, all its system calls
 * together, less those of the reads and writes of the counts themselves. */
static void account(double *holds, double *held, double *wait)
{
    char *l;
    ssize_t n = 0, r;

    while ((r = pread(calls_fd, text + n, sizeof(text) - 1 - n, n)) > 0)
        n += r;
    if (n <= 0)
        fail("bkl/calls");
    text[n] = '\0';
    *holds = *held = *wait = 0;
    for (l = strtok(text, "\n"); l; l = strtok(NULL, "\n")) {
        double c, w, h, d, t;
        long k;

        if (sscanf(l, "syscall %ld %lf %lf %lf %lf %lf", &k, &c, &w, &h, &d, &t) == 6 &&
            k != SYS_pread64 && k != SYS_write && k != SYS_clock_gettime) {
            *holds += h;
            *held += d;
            *wait += t;
        }
    }
}

static int cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return (x > y) - (x < y);
}

/** Enter the container's root: a tmpfs with the volume bound below it. */
static void enter(void)
{
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) ||
        mount("tmpfs", "/box", "tmpfs", 0, NULL))
        fail("tmpfs");
    dirs("/box/home");
    dirs("/box/old");
    dirs("/box/proc");
    dirs("/box/sys");
    dirs("/box/dev");
    dirs("/box/tmp");
    if (mount("/vol/home", "/box/home", NULL, MS_BIND | MS_REC, NULL) ||
        mount("/sys", "/box/sys", NULL, MS_BIND | MS_REC, NULL) ||
        mount("/dev", "/box/dev", NULL, MS_BIND | MS_REC, NULL) ||
        mount("proc", "/box/proc", "proc", 0, NULL))
        fail("binds");
    if (syscall(SYS_pivot_root, "/box", "/box/old") || chdir("/") || umount2("/old", MNT_DETACH))
        fail("pivot_root");
}

/** The measured process: a row for each operation, in a container unless
 * `how` begins with "plain", whose root is the ext2 volume. */
static int measured(void *arg)
{
    const char *how = arg;
    int plain = !strncmp(how, "plain", 5);
    char go;
    int op, t, p[2], sv[2];

    if (read(ready[0], &go, 1) != 1)
        fail("the parent's word");
    if (!plain)
        enter();
    else if (chroot("/vol") || chdir("/"))
        fail("chroot");
    file("/tmp/f", 100);
    prctl(PR_SET_NAME, "holder");
    pin(0);
    if (pipe(p) || socketpair(AF_UNIX, SOCK_STREAM, 0, sv))
        fail("pipe");
    fds[F_PIPE] = p[0];
    fds[F_UNIX] = sv[0];
    fds[F_EXT2] = open(DEEP "/big", O_RDONLY);
    fds[F_PROC] = open("/proc/self/maps", O_RDONLY);
    fds[F_SOCK] = socket(AF_INET, SOCK_STREAM, 0);
    fds[F_NULL] = open("/dev/null", O_RDONLY);
    fds[F_TMP] = open("/tmp/f", O_RDONLY);
    dir_fd = open(DEEP, O_RDONLY | O_DIRECTORY);
    for (t = 0; t <= F_TMP; t++)
        if (fds[t] < 0)
            fail("a descriptor");
    if (dir_fd < 0)
        fail(DEEP);
    for (op = 0; op < OPS; op++) {
        double each[TURNS], holds, held, wait;
        long long n = 0, all = 0;

        for (t = 0; t < 200; t++)
            if (one(op))
                fail(name[op]);
        if (write(calls_fd, "thread holder\n", 14) != 14)
            fail("thread");
        for (t = 0; t < TURNS; t++) {
            long long a = ns(), b;
            int i, k = 0;

            do {
                for (i = 0; i < 50; i++)
                    if (one(op))
                        fail(name[op]);
                k += 50;
                b = ns() - a;
            } while (b < TURN_NS);
            each[t] = (double)b / k;
            n += k;
            all += b;
        }
        account(&holds, &held, &wait);
        qsort(each, TURNS, sizeof(each[0]), cmp);
        printf("ROW %s|%s|%.0f|%.2f|%.0f|%.0f\n", how, name[op], each[TURNS / 2], holds / n,
               held * 1000 / n, wait * 1000 / n);
    }
    _exit(0);
}

/** A neighbour: a full walk under the big lock, a link of a tmpfs, then as
 * long in user mode as leaves the lock free about half of the time. */
static void load(int cpu)
{
    char l[128];

    pin(cpu);
    for (;;) {
        long long a = ns(), b;

        if (readlink("/mem/a/b/c/d/e/f/link", l, sizeof(l)) < 0)
            fail("load");
        for (b = ns(); ns() - b < 4 * (b - a);)
            ;
    }
}

static void put(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY);

    if (fd < 0 || write(fd, s, strlen(s)) != (ssize_t)strlen(s) || close(fd))
        fail(path);
}

int main(void)
{
    static char stack[262144] __attribute__((aligned(64)));
    char p[64];
    int i, watch, busy, plain, st, in;

    setvbuf(stdout, NULL, _IONBF, 0);
    dirs("/vol" DEEP);
    dirs("/vol/etc");
    dirs("/box");
    dirs("/mem");
    dirs("/vol/tmp");
    dirs("/vol/proc");
    dirs("/vol/sys");
    dirs("/vol/dev");
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    for (i = 0; i < 100; i++) {
        snprintf(p, sizeof(p), "/vol" DEEP "/f%d", i);
        file(p, 100);
    }
    file("/vol" DEEP "/big", 65536);
    if (mount("tmpfs", "/mem", "tmpfs", 0, NULL))
        fail("/mem");
    dirs("/mem/a/b/c/d/e/f");
    if (symlink("target", "/mem/a/b/c/d/e/f/link"))
        fail("link");
    if (mount("proc", "/vol/proc", "proc", 0, NULL) ||
        mount("/sys", "/vol/sys", NULL, MS_BIND | MS_REC, NULL) ||
        mount("/dev", "/vol/dev", NULL, MS_BIND | MS_REC, NULL) ||
        mount("tmpfs", "/vol/tmp", "tmpfs", 0, NULL))
        fail("the plain root's mounts");
    calls_fd = open("/sys/kernel/debug/bkl/calls", O_RDWR);
    in = inotify_init1(IN_CLOEXEC);
    if (calls_fd < 0 || in < 0)
        fail("bkl/calls");
    puts("COLUMNS case|call|ns a call|holds a call|held ns a call|waited ns a call");
    for (watch = 0; watch < 2; watch++) {
        if (watch && inotify_add_watch(in, "/vol/etc",
                                       IN_CREATE | IN_DELETE | IN_MOVE | IN_MODIFY |
                                           IN_CLOSE_WRITE | IN_ATTRIB) < 0)
            fail("watch");
        for (busy = 0, plain = 0; busy < 2; plain ? (plain = 0, busy++) : (plain = 1)) {
            pid_t loads[LOADS], c;
            char how[64];

            if (plain && !watch)
                continue;
            snprintf(how, sizeof(how), "%s, %s, %s", plain ? "plain root" : "container",
                     watch ? "watch" : "no watch", busy ? "busy" : "alone");
            for (i = 0; busy && i < LOADS; i++)
                if ((loads[i] = fork()) == 0)
                    load(1 + i);
            if (pipe(ready))
                fail("pipe");
            c = clone(measured, stack + sizeof(stack),
                      (plain ? 0 : CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNS) | SIGCHLD, how);
            if (c < 0)
                fail("clone");
            snprintf(p, sizeof(p), "/proc/%d/uid_map", c);
            if (!plain)
                put(p, "0 0 65536\n");
            snprintf(p, sizeof(p), "/proc/%d/gid_map", c);
            if (!plain)
                put(p, "0 0 65536\n");
            if (write(ready[1], "g", 1) != 1 || waitpid(c, &st, 0) != c || st)
                printf("FAIL the measured process: %d\n", st);
            close(ready[0]);
            close(ready[1]);
            for (i = 0; busy && i < LOADS; i++) {
                kill(loads[i], SIGKILL);
                waitpid(loads[i], NULL, 0);
            }
        }
    }
    puts("MEASURE DONE");
    sync();
    reboot(RB_POWER_OFF);
    return 1;
}
