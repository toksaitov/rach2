/*
 * sock-calls.c: as process 1 of a guest, the time of the calls on Unix
 * sockets, pipes, eventfds and cached files that a start of Steam makes, and
 * the voluntary switches of a client and a server that ask and answer.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SPAN 20000000.0 /* the nanoseconds a row is repeated for */
#define ROUNDS 4000     /* of a client and its server */

static int sv[2], pp[2], ev, file, epfd;
static char buf[1 << 18];

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}

static void die(const char *what)
{
    printf("SOCK FAILED %s: %s\n", what, strerror(errno));
}

static long recv_msg(int fd, int len, int flags)
{
    char control[512];
    struct iovec v = {buf, len};
    struct msghdr m;

    memset(&m, 0, sizeof(m));
    m.msg_iov = &v;
    m.msg_iovlen = 1;
    m.msg_control = control;
    m.msg_controllen = sizeof(control);
    return recvmsg(fd, &m, flags);
}

static long send_v(int fd)
{
    static char a[8], b[24], c[4];
    struct iovec v[3] = {{a, 8}, {b, 24}, {c, 0}};

    return writev(fd, v, 3);
}

static void recv_none(void)
{
    if (recv_msg(sv[0], 4096, MSG_DONTWAIT) != -1) {
        die("recv_none");
    }
}
static void recvfrom_none(void)
{
    recvfrom(sv[0], buf, 4096, MSG_DONTWAIT, 0, 0);
}
static void send_recv(void)
{
    if (sendto(sv[1], buf, 32, MSG_NOSIGNAL, 0, 0) != 32 || recvfrom(sv[0], buf, 4096, 0, 0, 0) != 32) {
        die("send_recv");
    }
}
static void writev_recvmsg(void)
{
    if (send_v(sv[1]) != 32 || recv_msg(sv[0], 4096, 0) != 32) {
        die("writev_recvmsg");
    }
}
static void send_recv_4k(void)
{
    if (sendto(sv[1], buf, 4096, 0, 0, 0) != 4096 || recvfrom(sv[0], buf, 4096, 0, 0, 0) != 4096) {
        die("send_recv_4k");
    }
}
static void pipe_1(void)
{
    if (write(pp[1], buf, 1) != 1 || read(pp[0], buf, 1) != 1) {
        die("pipe");
    }
}
static void event(void)
{
    uint64_t one = 1;

    if (write(ev, &one, 8) != 8 || read(ev, &one, 8) != 8) {
        die("eventfd");
    }
}
static void read_256(void)
{
    if (pread(file, buf, 256, 4096) != 256) {
        die("pread 256");
    }
}
static void read_4k(void)
{
    if (pread(file, buf, 4096, 4096) != 4096) {
        die("pread 4096");
    }
}
static void read_64k(void)
{
    if (pread(file, buf, 65536, 0) != 65536) {
        die("pread 65536");
    }
}
static void read_seq(void)
{
    if (read(file, buf, 4096) != 4096) {
        lseek(file, 0, SEEK_SET);
    }
}
static void poll_none(void)
{
    struct pollfd p = {sv[0], POLLIN, 0};

    poll(&p, 1, 0);
}
static void getppid_(void)
{
    getppid();
}

static void row(const char *name, void (*fn)(void))
{
    double best = 1e18;
    int k;

    fn();
    for (k = 0; k < 5; k++) {
        double t0 = now(), t;
        long n = 0;
        int i;

        do {
            for (i = 0; i < 32; i++) {
                fn();
            }
            n += 32;
            t = now();
        } while (t - t0 < SPAN / 5);
        t = (t - t0) / n;
        best = t < best ? t : best;
    }
    printf("SOCK %-34s %8.0f ns\n", name, best);
}

enum { BLOCK, POLL, EPOLL };

static void wait_in(int fd, int how, int ep)
{
    struct pollfd p = {fd, POLLIN, 0};
    struct epoll_event e;

    if (how == POLL) {
        poll(&p, 1, -1);
    } else if (how == EPOLL) {
        epoll_wait(ep, &e, 1, -1);
    }
}

static int ep_of(int fd)
{
    struct epoll_event e;
    int ep = epoll_create1(0);

    memset(&e, 0, sizeof(e));
    e.events = EPOLLIN;
    e.data.fd = fd;
    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e);
    return ep;
}

static void pin(int cpu)
{
    cpu_set_t s;

    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    sched_setaffinity(0, sizeof(s), &s);
}

static long switches(void)
{
    struct rusage r;

    getrusage(RUSAGE_SELF, &r);
    return r.ru_nvcsw;
}

/* ROUNDS questions and answers; the server works for `work` ns between its
 * receive and its answer. */
static void ask(const char *name, int how, double work, int apart)
{
    static long *far;
    int s[2], i;
    double t0, t;
    long sw;
    pid_t pid;

    if (!far) {
        far = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    }
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s)) {
        die("socketpair");
        return;
    }
    pid = fork();
    if (pid == 0) {
        int ep = ep_of(s[1]);

        if (apart) {
            pin(1);
        }
        sw = switches();
        for (i = 0; i < ROUNDS; i++) {
            wait_in(s[1], how, ep);
            recv_msg(s[1], 4096, 0);
            for (t0 = now(); work && now() - t0 < work;) {
            }
            send_v(s[1]);
        }
        *far = switches() - sw;
        _exit(0);
    }
    {
        int ep = ep_of(s[0]);

        if (apart) {
            pin(2);
        }
        sw = switches();
        t0 = now();
        for (i = 0; i < ROUNDS; i++) {
            send_v(s[0]);
            wait_in(s[0], how, ep);
            recv_msg(s[0], 4096, 0);
        }
        t = now() - t0;
        sw = switches() - sw;
        waitpid(pid, 0, 0);
        close(ep);
    }
    close(s[0]);
    close(s[1]);
    printf("ASK %-34s %8.0f ns a round, client %.2f switches, server %.2f\n", name, t / ROUNDS,
           (double)sw / ROUNDS, (double)*far / ROUNDS);
}

int main(void)
{
    int i;

    setvbuf(stdout, 0, _IOLBF, 0);
    mount("tmpfs", "/tmp", "tmpfs", 0, 0);
    if (open("/dev/console", O_RDWR) >= 0) {
        dup2(3, 0), dup2(3, 1), dup2(3, 2);
    }
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    if (pipe(pp)) {
        die("pipe");
    }
    ev = eventfd(0, 0);
    epfd = ep_of(sv[0]);
    file = open("/data.bin", O_RDWR | O_CREAT | O_TRUNC, 0600);
    memset(buf, 1, sizeof(buf));
    for (i = 0; i < 4; i++) {
        if (write(file, buf, sizeof(buf)) != sizeof(buf)) {
            die("write");
        }
    }
    row("getppid", getppid_);
    row("recvmsg, nothing there", recv_none);
    row("recvfrom, nothing there", recvfrom_none);
    row("poll of one, nothing there", poll_none);
    row("sendto and recvfrom, 32", send_recv);
    row("writev of 3 and recvmsg, 32", writev_recvmsg);
    row("sendto and recvfrom, 4096", send_recv_4k);
    row("pipe, write and read of 1", pipe_1);
    row("eventfd, write and read", event);
    row("pread 256", read_256);
    row("pread 4096", read_4k);
    row("pread 65536", read_64k);
    lseek(file, 0, SEEK_SET);
    row("read 4096", read_seq);
    ask("poll, 0 us of work, apart", POLL, 0, 1);
    ask("poll, 20 us of work, apart", POLL, 20000, 1);
    ask("epoll, 20 us of work, apart", EPOLL, 20000, 1);
    ask("a receive that waits, 20 us", BLOCK, 20000, 1);
    printf("SOCK OK\n");
    sync();
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
