/*
 * poll-wakes.c: a poll or select asleep on each kind of descriptor must be
 * woken by the event it waits for: input, room, urgent data, a hangup or a
 * change. As process 1 of a guest it powers off at the end; on Linux it runs as
 * any program and gives the same rows.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static char big[65536];
static int failures;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static void nap(int ms)
{
    struct timespec t;

    t.tv_sec = 0;
    t.tv_nsec = ms * 1000000L;
    nanosleep(&t, NULL);
}

/* What the other thread does 30 ms after a poll began, with its descriptor. */
enum act { PUT, TAKE, CLOSE, SHUT, URGENT, KILL, TOUCH, CONNECT, NUMBER, UNNUMBER, MOUNTED };
struct job {
    enum act act;
    int fd;
};

static void *doer(void *arg)
{
    struct job *j = arg;
    uint64_t n = 1;
    int i;

    nap(30);
    switch (j->act) {
    case PUT: (void)!write(j->fd, "x\n", 2); break;
    case TAKE:
        for (i = 0; i < 400 && read(j->fd, big, sizeof(big)) > 0; i++) {
        }
        break;
    case CLOSE: close(j->fd); break;
    case SHUT: shutdown(j->fd, SHUT_WR); break;
    case URGENT: send(j->fd, "u", 1, MSG_OOB); break;
    case KILL: kill(j->fd, SIGKILL); break;
    case TOUCH: close(open("/tmp/poll-wakes.touch", O_CREAT | O_RDWR, 0600)); break;
    case CONNECT: {
        struct sockaddr_in a;
        socklen_t len = sizeof(a);
        int s = socket(AF_INET, SOCK_STREAM, 0);

        getsockname(j->fd, (struct sockaddr *)&a, &len);
        connect(s, (struct sockaddr *)&a, sizeof(a));
        break;
    }
    case NUMBER: (void)!write(j->fd, &n, 8); break;
    case UNNUMBER: (void)!read(j->fd, &n, 8); break;
    case MOUNTED: mount("none", "/tmp", "tmpfs", 0, NULL); break;
    }
    return NULL;
}

/* A poll of `fd` for `events` must sleep until `act` on `other`, then answer
 * with some of `want`. */
static void row(const char *name, int fd, short events, short want, enum act act, int other)
{
    struct pollfd p;
    struct job j;
    pthread_t t;
    double begun = now(), ms;
    int n;

    j.act = act;
    j.fd = other;
    p.fd = fd;
    p.events = events;
    p.revents = 0;
    pthread_create(&t, NULL, doer, &j);
    n = poll(&p, 1, 1000);
    ms = now() - begun;
    pthread_join(t, NULL);
    if (n == 1 && (p.revents & want) && ms >= 25 && ms < 500) {
        printf("wake: %-46s ok: %#x\n", name, p.revents);
    } else {
        failures++;
        printf("wake: %-46s FAIL: %d, %#x after %.0f ms\n", name, n, p.revents, ms);
    }
}

/* The same by select, with `fd` in its set of number `set`. */
static void select_row(const char *name, int fd, int set, enum act act, int other)
{
    struct timeval tv = {1, 0};
    struct job j;
    pthread_t t;
    double begun = now(), ms;
    fd_set s;
    int n;

    FD_ZERO(&s);
    FD_SET(fd, &s);
    j.act = act;
    j.fd = other;
    pthread_create(&t, NULL, doer, &j);
    n = select(fd + 1, set == 0 ? &s : NULL, set == 1 ? &s : NULL, set == 2 ? &s : NULL, &tv);
    ms = now() - begun;
    pthread_join(t, NULL);
    if (n == 1 && ms >= 25 && ms < 500) {
        printf("wake: %-46s ok\n", name);
    } else {
        failures++;
        printf("wake: %-46s FAIL: %d after %.0f ms\n", name, n, ms);
    }
}

static void fill(int fd)
{
    int f = fcntl(fd, F_GETFL);

    fcntl(fd, F_SETFL, f | O_NONBLOCK);
    while (write(fd, big, sizeof(big)) > 0) {
    }
    while (write(fd, big, 1) > 0) {
    }
}

static void slow_read(int fd)
{
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

static void tcp(int *a, int *b)
{
    struct sockaddr_in sa;
    socklen_t len = sizeof(sa);
    int l = socket(AF_INET, SOCK_STREAM, 0);

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(l, (struct sockaddr *)&sa, sizeof(sa));
    listen(l, 4);
    getsockname(l, (struct sockaddr *)&sa, &len);
    *a = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(*a, (struct sockaddr *)&sa, sizeof(sa))) {
        printf("wake: tcp: %s\n", strerror(errno));
    }
    *b = accept(l, NULL, NULL);
    close(l);
}

int main(void)
{
    int guest = getpid() == 1, p[2], s[2], fd, l, i, pid;
    struct sockaddr_in sa;
    struct itimerspec it;
    struct epoll_event ev;
    sigset_t set;
    uint64_t n;

    if (guest) {
        struct ifreq r;

        mount("dev", "/dev", "devtmpfs", 0, NULL);
        mount("proc", "/proc", "proc", 0, NULL);
        mkdir("/dev/pts", 0755);
        mount("devpts", "/dev/pts", "devpts", 0, NULL);
        fd = open("/dev/console", O_RDWR);
        dup2(fd, 1);
        fd = socket(AF_INET, SOCK_DGRAM, 0);
        memset(&r, 0, sizeof(r));
        strcpy(r.ifr_name, "lo");
        ioctl(fd, SIOCGIFFLAGS, &r);
        r.ifr_flags |= IFF_UP | IFF_RUNNING;
        ioctl(fd, SIOCSIFFLAGS, &r);
        close(fd);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);

    pipe(p);
    row("pipe: input", p[0], POLLIN, POLLIN, PUT, p[1]);
    (void)!read(p[0], big, 2);
    select_row("pipe: input, select", p[0], 0, PUT, p[1]);
    (void)!read(p[0], big, 2);
    row("pipe: the writer's end, asking for input", p[0], POLLIN, POLLHUP, CLOSE, p[1]);
    pipe(p);
    row("pipe: the writer's end, asking for nothing", p[0], 0, POLLHUP, CLOSE, p[1]);
    pipe(p);
    fill(p[1]);
    slow_read(p[0]);
    row("pipe: room", p[1], POLLOUT, POLLOUT, TAKE, p[0]);
    fill(p[1]);
    select_row("pipe: room, select", p[1], 1, TAKE, p[0]);
    fill(p[1]);
    row("pipe: the reader's end", p[1], POLLOUT, POLLERR, CLOSE, p[0]);

    for (i = 0; i < 2; i++) {
        const char *k = i ? "tcp" : "unix stream";
        char name[80];

#define PAIR() (i ? tcp(&s[0], &s[1]) : (void)socketpair(AF_UNIX, SOCK_STREAM, 0, s))
#define NAME(t) (snprintf(name, sizeof(name), "%s: %s", k, t), name)
        PAIR();
        row(NAME("input"), s[0], POLLIN, POLLIN, PUT, s[1]);
        (void)!read(s[0], big, 2);
        row(NAME("the other's shutdown, for input"), s[0], POLLIN, POLLIN, SHUT, s[1]);
        PAIR();
        row(NAME("the other's shutdown, for RDHUP"), s[0], POLLRDHUP, POLLRDHUP, SHUT, s[1]);
        PAIR();
        row(NAME("the other's end"), s[0], POLLIN, POLLIN, CLOSE, s[1]);
        PAIR();
        row(NAME("the other's end, for RDHUP"), s[0], POLLRDHUP, POLLRDHUP, CLOSE, s[1]);
        PAIR();
        fill(s[0]);
        slow_read(s[1]);
        row(NAME("room"), s[0], POLLOUT, POLLOUT, TAKE, s[1]);
        fill(s[0]);
        select_row(NAME("room, select"), s[0], 1, TAKE, s[1]);
        fill(s[0]);
        row(NAME("the other's end, for room"), s[0], POLLOUT, POLLOUT | POLLHUP | POLLERR, CLOSE, s[1]);
    }
    tcp(&s[0], &s[1]);
    row("tcp: urgent data", s[0], POLLPRI, POLLPRI, URGENT, s[1]);
    tcp(&s[0], &s[1]);
    select_row("tcp: urgent data, select", s[0], 2, URGENT, s[1]);
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    l = socket(AF_INET, SOCK_STREAM, 0);
    bind(l, (struct sockaddr *)&sa, sizeof(sa));
    listen(l, 4);
    row("tcp: a connection to accept", l, POLLIN, POLLIN, CONNECT, l);
    socketpair(AF_UNIX, SOCK_DGRAM, 0, s);
    row("unix datagram: input", s[0], POLLIN, POLLIN, PUT, s[1]);
    fill(s[1]);
    slow_read(s[0]);
    row("unix datagram: room", s[1], POLLOUT, POLLOUT, TAKE, s[0]);

    fd = eventfd(0, EFD_NONBLOCK);
    row("eventfd: input", fd, POLLIN, POLLIN, NUMBER, fd);
    n = 0xfffffffffffffffdull;
    (void)!write(fd, &n, 8);
    row("eventfd: room", fd, POLLOUT, POLLOUT, UNNUMBER, fd);
    fd = timerfd_create(CLOCK_MONOTONIC, 0);
    memset(&it, 0, sizeof(it));
    it.it_value.tv_nsec = 40000000;
    timerfd_settime(fd, 0, &it, NULL);
    row("timerfd: its end", fd, POLLIN, POLLIN, TOUCH, -1);
    fd = inotify_init();
    inotify_add_watch(fd, "/tmp", IN_CREATE | IN_OPEN);
    row("inotify: an event", fd, POLLIN, POLLIN, TOUCH, -1);
    fd = epoll_create1(0);
    pipe(p);
    ev.events = EPOLLIN;
    epoll_ctl(fd, EPOLL_CTL_ADD, p[0], &ev);
    row("epoll: input in its set", fd, POLLIN, POLLIN, PUT, p[1]);
    pid = fork();
    if (!pid) {
        pause();
        _exit(0);
    }
    fd = (int)syscall(434, pid, 0);
    row("pidfd: the end of the process", fd, POLLIN, POLLIN, KILL, pid);
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_BLOCK, &set, NULL);
    waitpid(pid, NULL, 0);
    pid = fork();
    if (!pid) {
        pause();
        _exit(0);
    }
    fd = signalfd(-1, &set, SFD_NONBLOCK);
    while (read(fd, big, 128) > 0) {
    }
    row("signalfd: a signal", fd, POLLIN, POLLIN, KILL, pid);

    fd = posix_openpt(O_RDWR | O_NOCTTY);
    if (fd >= 0 && !grantpt(fd) && !unlockpt(fd) && (l = open(ptsname(fd), O_RDWR | O_NOCTTY)) >= 0) {
        struct termios t;

        tcgetattr(l, &t);
        cfmakeraw(&t);
        tcsetattr(l, TCSANOW, &t);
        row("pty: input at the master", fd, POLLIN, POLLIN, PUT, l);
        (void)!read(fd, big, 8);
        row("pty: input at the slave", l, POLLIN, POLLIN, PUT, fd);
        (void)!read(l, big, 8);
        fill(l);
        slow_read(fd);
        row("pty: room at the slave", l, POLLOUT, POLLOUT, TAKE, fd);
        row("pty: the slave's end", fd, POLLIN, POLLHUP, CLOSE, l);
    } else {
        failures++;
        printf("wake: pty: %s\n", strerror(errno));
    }
    if (guest) {
        fd = open("/proc/self/mounts", O_RDONLY);
        while (read(fd, big, sizeof(big)) > 0) {
        }
        row("mounts: a change", fd, POLLPRI, POLLPRI | POLLERR, MOUNTED, -1);
    }
    unlink("/tmp/poll-wakes.touch");
    printf("poll-wakes: %s: %d failures\n", failures ? "FAIL" : "OK", failures);
    if (guest) {
        sync();
        reboot(RB_POWER_OFF);
    }
    return failures != 0;
}
