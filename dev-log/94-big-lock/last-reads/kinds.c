/*
 * kinds.c: counts, for each kind of file, the holds of the big lock in the
 * calls that read it: open, read, pread64, readv, preadv, preadv2, lseek,
 * getdents64, fstat, stat, statx, statfs, access, readlink, a terminal's ioctl
 * and close. The init of a guest of guest.sh. Each call is made TIMES times
 * between a zeroing and a reading of debugfs's bkl/calls, which counts this
 * thread alone. Prints `kinds KIND CALL calls holds us` for a call with a hold,
 * then `kinds: N files, M calls with a hold`.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <mqueue.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <termios.h>
#include <unistd.h>

#define TIMES 4
#ifdef SYS_fstatat64
#define NR_FSTATAT SYS_fstatat64
#define NR_STATFS  SYS_statfs64
#define NR_SEEK    SYS__llseek
#define NR_FSTAT   SYS_fstat64
#else
#define NR_FSTATAT SYS_newfstatat
#define NR_STATFS  SYS_statfs
#define NR_SEEK    SYS_lseek
#define NR_FSTAT   SYS_fstat
#endif

static const struct {
    int nr;
    const char *name;
} calls[] = {{SYS_openat, "openat"},   {SYS_read, "read"},
             {SYS_pread64, "pread64"}, {SYS_readv, "readv"},
             {SYS_preadv, "preadv"},   {SYS_preadv2, "preadv2"},
             {NR_SEEK, "lseek"},       {SYS_getdents64, "getdents64"},
             {NR_FSTAT, "fstat"},      {NR_FSTATAT, "fstatat"},
             {SYS_statx, "statx"},     {NR_STATFS, "statfs"},
             {SYS_faccessat, "access"}, {SYS_readlinkat, "readlink"},
             {SYS_ioctl, "ioctl"},     {SYS_close, "close"}};
#define CALLS (sizeof(calls) / sizeof(calls[0]))

static char text[65536], page[4096] __attribute__((aligned(4096)));
static int control = -1;
static long own[CALLS]; /* the holds the counting itself makes */
static unsigned files, held;

/* Start the counts of this thread afresh. */
static void zero(void)
{
    char line[32];
    int n = snprintf(line, sizeof(line), "thread %d", (int)gettid());

    if (write(control, line, n) != n) {
        printf("kinds: bkl/calls: %s\n", strerror(errno));
    }
}

/* Print the calls of the round that held the lock, named after `kind`. */
static void report(const char *kind)
{
    int fd = open("/sys/kernel/debug/bkl/calls", O_RDONLY), got = 0, n;
    char *line;
    unsigned i;

    while ((n = read(fd, text + got, sizeof(text) - 1 - got)) > 0) {
        got += n;
    }
    close(fd);
    text[got] = 0;
    for (line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        long nr, count, wall, holds, us;

        if (sscanf(line, "syscall %ld %ld %ld %ld %ld", &nr, &count, &wall, &holds, &us) != 5) {
            continue;
        }
        for (i = 0; i < CALLS; i++) {
            if (calls[i].nr != nr) {
                continue;
            }
            if (!kind) {
                own[i] = holds;
            } else if (holds > own[i]) {
                printf("kinds %s %s %ld %ld %ld\n", kind, calls[i].name, count, holds - own[i], us);
                held++;
            }
        }
    }
}

/* The calls on a descriptor. */
static void on_fd(int fd, int dir)
{
    struct iovec v[2] = {{page, 16}, {page + 100, 512}};
    struct termios t;
    int i;

    for (i = 0; i < TIMES; i++) {
        struct stat st;

        fstat(fd, &st);
        ioctl(fd, TCGETS, &t);
        if (dir) {
            syscall(SYS_getdents64, fd, page, sizeof(page));
            lseek(fd, 0, SEEK_SET);
            continue;
        }
        read(fd, page, i & 1 ? 1 : 1000);
        readv(fd, v, 2);
        syscall(SYS_pread64, fd, page, 100, 0L, 0L);
        syscall(SYS_preadv, fd, v, 2, 0L, 0L);
        syscall(SYS_preadv2, fd, v, 2, 0L, 0L, 0);
        syscall(SYS_preadv2, fd, v, 2, -1L, -1L, 0);
        lseek(fd, 0, SEEK_SET);
    }
}

/* The calls on the file at `path`, whose kind the lines name. */
static void on_path(const char *path, const char *kind)
{
    struct stat st;
    struct statx sx;
    struct statfs fs;
    int i, fd, dir;

    if (lstat(path, &st) != 0) {
        return;
    }
    dir = S_ISDIR(st.st_mode);
    files++;
    zero();
    for (i = 0; i < TIMES; i++) {
        syscall(NR_FSTATAT, AT_FDCWD, path, &st, AT_SYMLINK_NOFOLLOW);
        syscall(SYS_statx, AT_FDCWD, path, 0, STATX_BASIC_STATS, &sx);
        syscall(SYS_statx, AT_FDCWD, path, AT_SYMLINK_NOFOLLOW, STATX_ALL, &sx);
        faccessat(AT_FDCWD, path, R_OK, 0);
        readlinkat(AT_FDCWD, path, page, sizeof(page));
        statfs(path, &fs);
    }
    if (!S_ISLNK(st.st_mode) && !S_ISSOCK(st.st_mode) && !S_ISFIFO(st.st_mode)) {
        fd = open(path, O_RDONLY | O_NONBLOCK | O_NOCTTY);
        if (fd >= 0) {
            on_fd(fd, dir);
            syscall(NR_FSTATAT, fd, "", &st, AT_EMPTY_PATH);
            syscall(SYS_statx, fd, "", AT_EMPTY_PATH, STATX_ALL, &sx);
            if (dir) {
                syscall(NR_FSTATAT, fd, ".", &st, 0);
            }
            close(fd);
        }
    }
    report(kind);
}

/* Every file below `at`, to `depth` directories. */
static void tree(const char *at, int depth)
{
    struct dirent *e;
    DIR *d;
    char *path;

    on_path(at, at);
    d = opendir(at);
    if (!d) {
        return;
    }
    while ((e = readdir(d)) != NULL) {
        struct stat st;

        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0 ||
            strncmp(e->d_name, "watchdog", 8) == 0 || strcmp(e->d_name, "bkl") == 0 ||
            asprintf(&path, "%s/%s", at, e->d_name) < 0) {
            continue;
        }
        if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && depth > 0) {
            tree(path, depth - 1);
        } else {
            on_path(path, path);
        }
        free(path);
    }
    closedir(d);
}

/* The calls on the object that `fd` is open on. */
static void object(const char *kind, int fd)
{
    struct stat st;
    struct statx sx;

    if (fd < 0) {
        printf("kinds: %s: %s\n", kind, strerror(errno));
        return;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    files++;
    zero();
    on_fd(fd, 0);
    syscall(NR_FSTATAT, fd, "", &st, AT_EMPTY_PATH);
    syscall(SYS_statx, fd, "", AT_EMPTY_PATH, STATX_ALL, &sx);
    close(fd);
    report(kind);
}

/* A file at `path` with some bytes. */
static void fill(const char *path)
{
    int fd = open(path, O_CREAT | O_RDWR, 0644), i;

    memset(page, 'k', sizeof(page));
    for (i = 0; i < 5; i++) {
        write(fd, page, sizeof(page));
    }
    close(fd);
}

int main(void)
{
    struct mq_attr attr = {0, 4, 16, 0};
    sigset_t none;
    int p[2], fd;
    char params[256];

    sigemptyset(&none);
    mkdir("/proc", 0755), mkdir("/sys", 0755), mkdir("/tmp", 01777), mkdir("/dev", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    open("/dev/console", O_RDWR), dup(0), dup(0);
    mkdir("/dev/shm", 01777), mkdir("/dev/pts", 0755), mkdir("/dev/mqueue", 0755);
    mount("tmpfs", "/dev/shm", "tmpfs", 0, NULL);
    mount("devpts", "/dev/pts", "devpts", 0, NULL);
    mount("mqueue", "/dev/mqueue", "mqueue", 0, NULL);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL);
    mkdir("/tmp/low", 0755), mkdir("/tmp/up", 0755), mkdir("/tmp/work", 0755), mkdir("/tmp/ovl", 0755);
    fill("/tmp/low/file");
    mount("overlay", "/tmp/ovl", "overlay", 0, "lowerdir=/tmp/low,upperdir=/tmp/up,workdir=/tmp/work");
    mkdir("/mnt", 0755);
    mount("/dev/disk0", "/mnt", "ext2", 0, NULL);
    mkdir("/mnt/dir", 0755), fill("/mnt/file"), symlink("file", "/mnt/link");
    fill("/tmp/file"), fill("/dev/shm/file"), fill("/file");
    symlink("/tmp/file", "/tmp/link");
    mkfifo("/tmp/fifo", 0644);
    control = open("/sys/kernel/debug/bkl/calls", O_WRONLY);
    setvbuf(stdout, NULL, _IOFBF, 65536);

    zero();
    report(NULL);
    object("pipe", pipe(p) ? -1 : (write(p[1], page, 4000), p[0]));
    object("unix", socketpair(AF_UNIX, SOCK_STREAM, 0, p) ? -1 : (write(p[1], page, 4000), p[0]));
    object("dgram", socketpair(AF_UNIX, SOCK_DGRAM, 0, p) ? -1 : (write(p[1], page, 400), p[0]));
    object("tcp", socket(AF_INET, SOCK_STREAM, 0));
    object("udp", socket(AF_INET, SOCK_DGRAM, 0));
    object("netlink", socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE));
    object("uevent", socket(AF_NETLINK, SOCK_RAW, NETLINK_KOBJECT_UEVENT));
    object("eventfd", eventfd(3, 0));
    object("timerfd", timerfd_create(CLOCK_MONOTONIC, 0));
    object("signalfd", signalfd(-1, &none, 0));
    object("inotify", inotify_init());
    object("epoll", epoll_create(1));
    object("memfd", (fd = memfd_create("kind", 0), write(fd, page, 4096), fd));
    object("pidfd", syscall(SYS_pidfd_open, getpid(), 0));
    object("userfaultfd", syscall(SYS_userfaultfd, 0));
    memset(params, 0, sizeof(params));
    object("io_uring", syscall(SYS_io_uring_setup, 4, params));
    fd = mq_open("/kind", O_CREAT | O_RDWR, 0600, &attr);
    object("mqueue", fd);
    fflush(stdout);
    on_path("/file", "root-file"), on_path("/", "root-dir"), on_path("/sbin", "root-subdir");
    tree("/tmp", 3), tree("/mnt", 1), tree("/dev", 4);
    fflush(stdout);
    tree("/proc/self", 1), tree("/proc/sys", 5), tree("/proc", 0);
    fflush(stdout);
    tree("/sys/fs", 3), tree("/sys/kernel", 1), tree("/sys/module", 0), tree("/sys/class", 1), tree("/sys/bus", 2);
    tree("/sys/devices", 6), tree("/sys/firmware", 3), tree("/sys/power", 1), tree("/sys/block", 1), tree("/sys/dev", 2);
    printf("kinds: %u files, %u calls with a hold\n", files, held);
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
