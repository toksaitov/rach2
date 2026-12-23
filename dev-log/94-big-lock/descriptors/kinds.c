/* kinds: how often each kind of descriptor takes the big lock. For each kind,
 * CALLS calls of one operation on the calling thread alone, and the holds that
 * /sys/kernel/debug/bkl/calls charges to that call, in hundredths of a hold for
 * a call. "-" is an operation the kind does not have here. As process 1; the
 * table goes to the console. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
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
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <termios.h>
#include <unistd.h>

#define CALLS 100

static char text[1 << 18];
static int counts = -1;

/** Zero the counters and count this thread's calls and holds alone. */
static void zero(void)
{
    char word[32];
    int n = snprintf(word, sizeof(word), "thread %d", (int)syscall(SYS_gettid));

    (void)!pwrite(counts, word, n, 0);
}

/** The holds charged to system call `nr` since `zero`. */
static long holds(long nr)
{
    long got = 0, n, call, h;
    unsigned long long calls, wall;
    char *line;
    int fd = open("/sys/kernel/debug/bkl/calls", O_RDONLY);

    while ((n = read(fd, text + got, sizeof(text) - 1 - got)) > 0) {
        got += n;
    }
    close(fd);
    text[got] = 0;
    for (line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        if (sscanf(line, "syscall %ld %llu %llu %ld", &call, &calls, &wall, &h) == 4 && call == nr) {
            return h;
        }
    }
    return 0;
}

static int spare[2]; /* the other end of the last pair made */

static int mk_signalfd(void) { sigset_t s; sigemptyset(&s); sigaddset(&s, SIGUSR1); return signalfd(-1, &s, SFD_NONBLOCK); }
static int mk_inotify(void) { return inotify_init1(IN_NONBLOCK); }
static int mk_pidfd(void) { return syscall(SYS_pidfd_open, getpid(), 0); }
static int mk_memfd(void) { return memfd_create("m", 0); }
/** A dma-buf of a memfd's page, by /dev/udmabuf (linux/udmabuf.h). */
static int mk_dmabuf(void)
{
    struct {
        uint32_t memfd, flags;
        uint64_t offset, size;
    } u = {memfd_create("b", MFD_ALLOW_SEALING), 0, 0, 4096};
    int fd, dev = open("/dev/udmabuf", O_RDWR);

    ftruncate(u.memfd, 4096);
    fcntl(u.memfd, F_ADD_SEALS, F_SEAL_SHRINK);
    fd = ioctl(dev, _IOW('u', 0x42, u), &u);
    close(dev);
    close(u.memfd);
    return fd;
}
/** A sync file of what a reader of a dma-buf waits for (linux/dma-buf.h). */
static int mk_syncfile(void)
{
    static int buf = -1;
    struct {
        uint32_t flags;
        int32_t fd;
    } x = {1, -1};

    buf = buf < 0 ? mk_dmabuf() : buf;
    return ioctl(buf, _IOWR('b', 2, x), &x) ? -1 : x.fd;
}
static int mk_timerfd(void) { return timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK); }
static int mk_eventfd(void) { return eventfd(0, EFD_NONBLOCK); }
static int mk_epoll(void) { return epoll_create1(0); }
static int mk_pipe(void) { int p[2]; if (pipe2(p, O_NONBLOCK)) return -1; spare[0] = p[1]; return p[0]; }
static int mk_unix(void) { int p[2]; if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, p)) return -1; spare[0] = p[1]; return p[0]; }
static int mk_tcp(void) { return socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0); }
static int mk_udp(void) { return socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0); }
static int mk_netlink(void) { return socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, 0); }
#define PATH(name, path, how) static int mk_##name(void) { return open(path, how); }
PATH(proc, "/proc/meminfo", O_RDONLY)
PATH(procself, "/proc/self/maps", O_RDONLY)
PATH(procdir, "/proc/self", O_RDONLY | O_DIRECTORY)
PATH(sysfs, "/sys/kernel/debug/bkl/tick", O_RDONLY)
PATH(null, "/dev/null", O_RDWR)
PATH(urandom, "/dev/urandom", O_RDONLY)
PATH(ptmx, "/dev/ptmx", O_RDWR | O_NONBLOCK | O_NOCTTY)
PATH(console, "/dev/console", O_RDWR | O_NONBLOCK | O_NOCTTY)
PATH(event, "/dev/input/event0", O_RDONLY | O_NONBLOCK)
PATH(kmsg, "/dev/kmsg", O_RDONLY | O_NONBLOCK)
PATH(tmpfs, "/tmp/f", O_RDWR | O_CREAT)
PATH(ext2, "/mnt/f", O_RDWR | O_CREAT)
PATH(ext2dir, "/mnt", O_RDONLY | O_DIRECTORY)
PATH(krffs, "/sbin/init", O_RDONLY)

static struct {
    const char *name;
    int (*make)(void);
    long nr; /* the call that makes one */
    int writes; /* whether a write of 8 bytes is one the kind takes */
} kinds[] = {
    {"signalfd", mk_signalfd, SYS_signalfd4, 0}, {"inotify", mk_inotify, SYS_inotify_init1, 0},
    {"pidfd", mk_pidfd, SYS_pidfd_open, 1},      {"memfd", mk_memfd, SYS_memfd_create, 1},
    {"dma-buf", mk_dmabuf, SYS_ioctl, 0},        {"sync file", mk_syncfile, SYS_ioctl, 0},
    {"timerfd", mk_timerfd, SYS_timerfd_create, 0}, {"eventfd", mk_eventfd, SYS_eventfd2, 1},
    {"epoll", mk_epoll, SYS_epoll_create1, 0},   {"pipe", mk_pipe, SYS_pipe2, 0},
    {"unix", mk_unix, SYS_socketpair, 1},        {"tcp", mk_tcp, SYS_socket, 1},
    {"udp", mk_udp, SYS_socket, 1},              {"netlink", mk_netlink, SYS_socket, 0},
    {"/dev/null", mk_null, SYS_open, 1},         {"/dev/urandom", mk_urandom, SYS_open, 0},
    {"/dev/ptmx", mk_ptmx, SYS_open, 1},         {"/dev/console", mk_console, SYS_open, 0},
    {"event0", mk_event, SYS_open, 0},           {"/dev/kmsg", mk_kmsg, SYS_open, 0},
    {"/proc file", mk_proc, SYS_open, 0},        {"/proc/self file", mk_procself, SYS_open, 0},
    {"/proc/self dir", mk_procdir, SYS_open, 0}, {"debugfs file", mk_sysfs, SYS_open, 0},
    {"tmpfs file", mk_tmpfs, SYS_open, 1},       {"ext2 file", mk_ext2, SYS_open, 1},
    {"ext2 dir", mk_ext2dir, SYS_open, 0},       {"krffs file", mk_krffs, SYS_open, 0},
};

/** Print the holds of `nr` for each of CALLS calls, in hundredths. */
static void cell(long nr)
{
    printf(" %7ld", holds(nr) * 100 / CALLS);
}

/** The calls that wait on descriptors or copy one, which belong to no kind:
 * each beside its holds, on one eventfd. */
static void calls(void)
{
    static const char *const names[] = {"select", "pselect6", "pselect6, a mask", "ppoll, a mask",
                                        "epoll_pwait, a mask", "dup", "dup2", "lseek to the end, memfd"};
    static const long nrs[] = {SYS_select, SYS_pselect6, SYS_pselect6, SYS_ppoll,
                               SYS_epoll_pwait, SYS_dup, SYS_dup2, SYS_lseek};
    int fd = eventfd(0, 0), set = epoll_create1(0), mem = syscall(SYS_memfd_create, "m", 0), i, k;
    struct epoll_event ev = {EPOLLIN, {0}};
    static int copies[CALLS];
    uint64_t none = 0;

    struct {
        void *mask;
        unsigned long size;
    } arg = {&none, 8};

    epoll_ctl(set, EPOLL_CTL_ADD, fd, &ev);
    for (k = 0; k < 8; k++) {
        zero();
        for (i = 0; i < CALLS; i++) {
            struct pollfd p = {fd, POLLIN, 0};
            struct timespec ts = {0, 0};
            struct timeval tv = {0, 0};
            fd_set in;

            FD_ZERO(&in);
            FD_SET(fd, &in);
            switch (k) {
            case 0: syscall(SYS_select, fd + 1, &in, NULL, NULL, &tv); break;
            case 1: syscall(SYS_pselect6, fd + 1, &in, NULL, NULL, &ts, NULL); break;
            case 2: syscall(SYS_pselect6, fd + 1, &in, NULL, NULL, &ts, &arg); break;
            case 3: syscall(SYS_ppoll, &p, 1, &ts, &none, 8); break;
            case 4: syscall(SYS_epoll_pwait, set, &ev, 1, 0, &none, 8); break;
            case 5: copies[i] = dup(fd); break;
            case 6: dup2(fd, copies[i]); break;
            default: lseek(mem, 0, SEEK_END); break;
            }
        }
        printf("%-24s", names[k]);
        cell(nrs[k]);
        printf("\n");
    }
    for (i = 0; i < CALLS; i++) {
        close(copies[i]);
    }
    close(mem);
    close(set);
    close(fd);
}

int main(void)
{
    static int fds[CALLS], others[CALLS];
    struct epoll_event ev = {EPOLLIN, {0}}, got;
    struct termios tio;
    struct stat st;
    struct pollfd p;
    char buf[256];
    sigset_t all;
    unsigned k;
    int i, set, fd;

    mount("none", "/dev", "devtmpfs", 0, NULL);
    fd = open("/dev/console", O_RDWR);
    for (i = 0; i < 3; i++) {
        dup2(fd, i);
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("none", "/proc", "proc", 0, NULL);
    mount("none", "/sys", "sysfs", 0, NULL);
    mount("none", "/sys/kernel/debug", "debugfs", 0, NULL);
    mount("none", "/tmp", "tmpfs", 0, NULL);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) && mount("/dev/vda", "/mnt", "ext2", 0, NULL)) {
        printf("mount: %s\n", strerror(errno));
    }
    counts = open("/sys/kernel/debug/bkl/calls", O_WRONLY);
    printf("counts %d %s\n", counts, counts < 0 ? strerror(errno) : "");
    sigfillset(&all);
    sigprocmask(SIG_BLOCK, &all, NULL);
    printf("%-16s %7s %7s %7s %7s %7s %7s %7s %7s %7s %7s\n", "kind", "make", "read", "write", "poll",
           "ep_add", "ep_wait", "fstat", "lseek", "ioctl", "close");
    for (k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
        spare[0] = -1;
        fd = kinds[k].make();
        if (fd < 0) {
            printf("%-16s %s\n", kinds[k].name, strerror(errno));
            continue;
        }
        printf("%-16s", kinds[k].name);
        close(fd);
        close(spare[0]);
        zero();
        for (i = 0; i < CALLS; i++) {
            spare[0] = -1;
            fds[i] = kinds[k].make();
            others[i] = spare[0];
        }
        cell(kinds[k].nr);
        fd = fds[0];
        zero();
        for (i = 0; i < CALLS; i++) {
            (void)!read(fd, buf, 128);
        }
        cell(SYS_read);
        if (kinds[k].writes) {
            memset(buf, 0, 8);
            zero();
            for (i = 0; i < CALLS; i++) {
                (void)!write(fd, buf, 8);
            }
            cell(SYS_write);
        } else {
            printf(" %7s", "-");
        }
        p.fd = fd;
        p.events = POLLIN;
        zero();
        for (i = 0; i < CALLS; i++) {
            poll(&p, 1, 0);
        }
        cell(SYS_poll);
        set = epoll_create1(0);
        zero();
        for (i = 0; i < CALLS; i++) {
            epoll_ctl(set, EPOLL_CTL_ADD, fd, &ev);
            if (i + 1 < CALLS) {
                epoll_ctl(set, EPOLL_CTL_DEL, fd, &ev);
            }
        }
        cell(SYS_epoll_ctl);
        zero();
        for (i = 0; i < CALLS; i++) {
            epoll_wait(set, &got, 1, 0);
        }
        cell(SYS_epoll_wait);
        close(set);
        zero();
        for (i = 0; i < CALLS; i++) {
            syscall(SYS_fstat, fd, &st);
        }
        cell(SYS_fstat);
        zero();
        for (i = 0; i < CALLS; i++) {
            lseek(fd, 0, SEEK_SET);
        }
        cell(SYS_lseek);
        zero();
        for (i = 0; i < CALLS; i++) {
            ioctl(fd, TCGETS, &tio);
        }
        cell(SYS_ioctl);
        zero();
        for (i = 0; i < CALLS; i++) {
            close(fds[i]);
        }
        cell(SYS_close);
        printf("\n");
        for (i = 0; i < CALLS; i++) {
            if (others[i] >= 0) {
                close(others[i]);
            }
        }
    }
    calls();
    printf("kinds: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
