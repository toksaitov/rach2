/*
 * tty-load.c: how often the calls of a pseudo-terminal take the big lock, and
 * what they cost with one pair and with four side by side. As process 1 of a
 * guest of ours (guest.sh) it counts by debugfs's bkl/calls and powers off; on
 * Linux, where that file is not, it prints the times alone.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define CALLS "/sys/kernel/debug/bkl/calls"
#define N     1000

static int m, s; /* the pair at hand, both ends raw */
static int set2; /* an epoll set of both */
static char name[64];

/* A pair with a raw slave; the program ends without one. */
static void pair(void)
{
    struct termios t;
    int zero = 0, n = -1;

    m = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    if (m < 0 || ioctl(m, TIOCSPTLCK, &zero) != 0 || ioctl(m, TIOCGPTN, &n) != 0) {
        printf("tty-load: no master: %s\n", strerror(errno));
        exit(1);
    }
    snprintf(name, sizeof(name), "/dev/pts/%d", n);
    s = open(name, O_RDWR | O_NOCTTY);
    if (s < 0 || tcgetattr(s, &t) != 0) {
        printf("tty-load: no slave: %s\n", strerror(errno));
        exit(1);
    }
    cfmakeraw(&t);
    tcsetattr(s, TCSANOW, &t);
    set2 = epoll_create1(0);
    for (n = 0; n < 2; n++) {
        struct epoll_event e = {EPOLLIN, {0}};

        epoll_ctl(set2, EPOLL_CTL_ADD, n ? s : m, &e);
    }
}

/* The takes of the big lock begun in system call `nr` so far, or -1. */
static long takes(long nr)
{
    static char b[65536];
    char *p;
    long got = 0, r, sum = -1;
    int fd = open(CALLS, O_RDONLY);

    if (fd < 0) {
        return -1;
    }
    while (got < (long)sizeof(b) - 1 && (r = read(fd, b + got, sizeof(b) - 1 - got)) > 0) {
        got += r;
    }
    close(fd);
    b[got] = 0;
    for (p = strtok(b, "\n"); p; p = strtok(NULL, "\n")) {
        long k, calls, wall, holds;

        if (sscanf(p, "syscall %ld %ld %ld %ld", &k, &calls, &wall, &holds) == 4 && k == nr) {
            sum = holds;
        }
    }
    return sum < 0 ? 0 : sum;
}

static char buf[4096];
static struct iovec two[2] = {{buf, 32}, {buf + 32, 32}};

static void out(void) { (void)!write(s, buf, 64); (void)!read(m, buf, 64); }
static void in(void) { (void)!write(m, buf, 64); (void)!read(s, buf, 64); }
static void outv(void) { (void)!writev(s, two, 2); (void)!readv(m, two, 2); }
static void inv(void) { (void)!writev(m, two, 2); (void)!readv(s, two, 2); }
static void polls(void)
{
    struct pollfd p[2] = {{m, POLLIN, 0}, {s, POLLIN, 0}};

    poll(p, 2, 0);
}
static void epolls(void) { struct epoll_event e[2]; epoll_wait(set2, e, 2, 0); }
static void get(void) { struct termios t; ioctl(s, TCGETS, &t); }
static void set(void)
{
    static struct termios t;

    if (t.c_cflag == 0) {
        ioctl(s, TCGETS, &t);
    }
    ioctl(s, TCSETS, &t);
}
static void size(void) { struct winsize w; ioctl(s, TIOCGWINSZ, &w); }
static void inq(void) { int n; ioctl(m, FIONREAD, &n); }
static void outq(void) { int n; ioctl(s, TIOCOUTQ, &n); }
static void group(void) { int n; ioctl(m, TIOCGPGRP, &n); }
static void flush(void) { ioctl(s, TCFLSH, 0); }
static void slave(void) { close(open(name, O_RDWR | O_NOCTTY)); }
static void master(void) { close(open("/dev/ptmx", O_RDWR | O_NOCTTY)); }

static const struct {
    const char *what;
    void (*run)(void);
    long nr[2];
} loads[] = {
    {"output: write to the slave, read from the master", out, {SYS_write, SYS_read}},
    {"input: write to the master, read from the slave", in, {SYS_write, SYS_read}},
    {"output by vectors", outv, {SYS_writev, SYS_readv}},
    {"input by vectors", inv, {SYS_writev, SYS_readv}},
    {"poll of both ends", polls, {SYS_poll, -1}},
    {"epoll_wait on both ends", epolls, {SYS_epoll_wait, -1}},
    {"TCGETS", get, {SYS_ioctl, -1}},
    {"TCSETS", set, {SYS_ioctl, -1}},
    {"TIOCGWINSZ", size, {SYS_ioctl, -1}},
    {"FIONREAD of the master", inq, {SYS_ioctl, -1}},
    {"TIOCOUTQ", outq, {SYS_ioctl, -1}},
    {"TIOCGPGRP of the master", group, {SYS_ioctl, -1}},
    {"TCFLSH", flush, {SYS_ioctl, -1}},
    {"open and close of the slave", slave, {SYS_open, SYS_close}},
    {"open and close of a master", master, {SYS_open, SYS_close}},
};

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* `pairs` processes at once, each with a pair of its own, half a second:
 * microseconds for one round in each. A round is a keystroke and its answer,
 * 16 bytes in and 64 out, each end polled first, or 4 KiB of output. */
static void rounds(int pairs, int big)
{
    struct shared {
        volatile int ready, go, stop;
        volatile long n[8];
    } *sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    double t;
    long sum = 0;
    int i;

    for (i = 0; i < pairs; i++) {
        if (fork() == 0) {
            long n = 0;

            pair();
            __sync_fetch_and_add(&sh->ready, 1);
            while (!sh->go) {
            }
            while (!sh->stop) {
                struct pollfd p = {s, POLLIN, 0}, q = {m, POLLIN, 0};

                if (big) {
                    long put = write(s, buf, 4000), got = 0, r;

                    while (got < put && (r = read(m, buf, 4096)) > 0) {
                        got += r;
                    }
                } else {
                    (void)!write(m, buf, 16);
                    poll(&p, 1, -1);
                    (void)!read(s, buf, 64);
                    (void)!write(s, buf, 64);
                    poll(&q, 1, -1);
                    (void)!read(m, buf, 64);
                }
                n++;
            }
            sh->n[i] = n;
            _exit(0);
        }
    }
    while (sh->ready < pairs) {
        usleep(1000);
    }
    t = now();
    sh->go = 1;
    usleep(500000);
    sh->stop = 1;
    t = now() - t;
    while (wait(NULL) > 0) {
    }
    for (i = 0; i < pairs; i++) {
        sum += sh->n[i];
    }
    printf("tty-load: %s, %d pair%s: %.2f us a round in each\n",
           big ? "4000 bytes of output" : "a key and its answer", pairs, pairs > 1 ? "s" : "",
           t * 1e6 * pairs / (sum ? sum : 1));
}

int main(void)
{
    unsigned i, k, r;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (getpid() == 1) {
        mount("dev", "/dev", "devtmpfs", 0, NULL);
        mount("proc", "/proc", "proc", 0, NULL);
        mount("sys", "/sys", "sysfs", 0, NULL);
        mount("debug", "/sys/kernel/debug", "debugfs", 0, NULL);
        mkdir("/dev/pts", 0755);
        mount("devpts", "/dev/pts", "devpts", 0, "ptmxmode=0666");
    }
    pair();
    for (i = 0; i < sizeof(loads) / sizeof(loads[0]) && takes(0) >= 0; i++) {
        for (k = 0; k < 2 && loads[i].nr[k] >= 0; k++) {
            long before = takes(loads[i].nr[k]);

            for (r = 0; r < N; r++) {
                loads[i].run();
            }
            printf("tty-load: %s: call %ld: %.2f takes\n", loads[i].what, loads[i].nr[k],
                   (takes(loads[i].nr[k]) - before) / (double)N);
        }
    }
    for (k = 0; k < 2; k++) {
        rounds(1, k);
        rounds(4, k);
    }
    printf("tty-load: done\n");
    if (getpid() == 1) {
        int fd = open("/proc/lockdep_stats", O_RDONLY);
        long n = fd < 0 ? 0 : read(fd, buf, sizeof(buf));

        (void)!write(1, buf, n > 0 ? n : 0);
        sync();
        reboot(RB_POWER_OFF);
    }
    return 0;
}
