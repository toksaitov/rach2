/* wakes.c: what an edge-triggered epoll on one descriptor says after one
 * event, for each kind of descriptor, and whether a poll that slept before
 * the event ends. The lines are the same on Linux and Rach2 where no wake is
 * missing: diff them. */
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
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define WAIT_MS 120
/* linux/netlink.h and linux/rtnetlink.h, which musl does not have. */
#define NETLINK_ROUTE 0
#define NLM_F_REQUEST 1
#define RTM_GETLINK   18
struct nlmsghdr {
    uint32_t nlmsg_len;
    uint16_t nlmsg_type, nlmsg_flags;
    uint32_t nlmsg_seq, nlmsg_pid;
};
struct ifinfomsg {
    unsigned char ifi_family, ifi_pad;
    unsigned short ifi_type;
    int ifi_index;
    unsigned ifi_flags, ifi_change;
};

static int ep;
static char big[70000];

static void nonblock(int fd)
{
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

/** The events waiting now or within `ms`, without those of no interest. */
static unsigned edge(int ms)
{
    struct epoll_event ev;
    int n = epoll_wait(ep, &ev, 1, ms);

    return n > 0 ? ev.events : 0;
}

/** Watch `fd` alone, edge-triggered, and take the edges of its present
 * state. */
static void watch(int fd)
{
    struct epoll_event ev;

    if (ep > 0) {
        close(ep);
    }
    ep = epoll_create1(0);
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLPRI | EPOLLET;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) != 0) {
        printf("A cannot watch: %s\n", strerror(errno));
    }
    while (edge(5)) {
    }
}

static void say(const char *what)
{
    unsigned e = edge(WAIT_MS);

    printf("A %-52s %s%s%s%s%s%s%s\n", what, e ? "" : "no edge", e & EPOLLIN ? "IN " : "",
           e & EPOLLOUT ? "OUT " : "", e & EPOLLPRI ? "PRI " : "", e & EPOLLERR ? "ERR " : "",
           e & EPOLLHUP ? "HUP " : "", e & EPOLLRDHUP ? "RDHUP" : "");
    fflush(stdout);
}

struct sleeper {
    struct pollfd p;
    int rc;
    pthread_t t;
};

static void *sleeper_run(void *arg)
{
    struct sleeper *s = arg;

    s->rc = poll(&s->p, 1, 700);
    return NULL;
}

static void sleep_on(struct sleeper *s, int fd, int events)
{
    s->p.fd = fd;
    s->p.events = (short)events;
    s->p.revents = 0;
    pthread_create(&s->t, NULL, sleeper_run, s);
    usleep(30000);
}

static void woke(struct sleeper *s, const char *what)
{
    pthread_join(s->t, NULL);
    printf("A %-52s poll %s\n", what, s->rc > 0 ? "woke" : "SLEPT ON");
    fflush(stdout);
}

static void pipes(void)
{
    struct sleeper s;
    int p[2];

    pipe2(p, O_NONBLOCK);
    watch(p[0]);
    sleep_on(&s, p[0], POLLIN);
    write(p[1], "a", 1);
    say("pipe: a write into the empty pipe");
    woke(&s, "pipe: the same, asleep");
    write(p[1], "a", 1);
    say("pipe: a write behind unread bytes");
    watch(p[1]);
    read(p[0], big, 1);
    say("pipe: a read, never full (Linux: none)");
    while (write(p[1], big, 4096) > 0) {
    }
    watch(p[1]);
    sleep_on(&s, p[1], POLLOUT);
    read(p[0], big, sizeof(big));
    say("pipe: a read of the full pipe");
    woke(&s, "pipe: the same, asleep");
    close(p[0]);
    say("pipe: the reader closes");
    close(p[1]);
    pipe2(p, O_NONBLOCK);
    watch(p[0]);
    sleep_on(&s, p[0], 0);
    close(p[1]);
    say("pipe: the writer closes");
    woke(&s, "pipe: the same, asleep for no event");
    close(p[0]);
}

static void eventfds(void)
{
    struct sleeper s;
    uint64_t v = 1;
    int fd = eventfd(0, EFD_NONBLOCK);

    watch(fd);
    sleep_on(&s, fd, POLLIN);
    write(fd, &v, 8);
    say("eventfd: a write");
    woke(&s, "eventfd: the same, asleep");
    write(fd, &v, 8);
    say("eventfd: a second write");
    read(fd, &v, 8);
    say("eventfd: a read");
    v = 0xfffffffffffffffeull;
    write(fd, &v, 8);
    watch(fd);
    sleep_on(&s, fd, POLLOUT);
    read(fd, &v, 8);
    say("eventfd: a read of the full counter");
    woke(&s, "eventfd: the same, asleep");
    close(fd);
}

static void epolls(void)
{
    struct epoll_event ev;
    struct sleeper s;
    uint64_t v = 1;
    int in = epoll_create1(0), fd = eventfd(0, EFD_NONBLOCK);

    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLET;
    epoll_ctl(in, EPOLL_CTL_ADD, fd, &ev);
    watch(in);
    sleep_on(&s, in, POLLIN);
    write(fd, &v, 8);
    say("epoll: an event in the set");
    woke(&s, "epoll: the same, asleep");
    epoll_wait(in, &ev, 1, 0);
    write(fd, &v, 8);
    say("epoll: another, the first taken");
    epoll_wait(in, &ev, 1, 0);
    ev.events = EPOLLIN | EPOLLET;
    epoll_ctl(in, EPOLL_CTL_MOD, fd, &ev);
    say("epoll: EPOLL_CTL_MOD of a ready descriptor");
    close(in);
    close(fd);
}

static void timers(void)
{
    struct itimerspec it;
    struct sleeper s;
    uint64_t v;
    int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);

    memset(&it, 0, sizeof(it));
    it.it_value.tv_nsec = 60000000;
    watch(fd);
    sleep_on(&s, fd, POLLIN);
    timerfd_settime(fd, 0, &it, NULL);
    say("timerfd: an expiry");
    woke(&s, "timerfd: the same, asleep");
    it.it_value.tv_nsec = 20000000;
    timerfd_settime(fd, 0, &it, NULL);
    say("timerfd: another, the first unread");
    it.it_value.tv_nsec = 1;
    timerfd_settime(fd, TFD_TIMER_ABSTIME, &it, NULL);
    say("timerfd: a time already past");
    it.it_value.tv_nsec = it.it_interval.tv_nsec = 20000000;
    timerfd_settime(fd, 0, &it, NULL);
    say("timerfd: the first of an interval");
    say("timerfd: the second, the first unread");
    read(fd, &v, 8);
    say("timerfd: the next after a read");
    close(fd);
}

static void signals(void)
{
    struct sleeper s;
    struct signalfd_siginfo si;
    sigset_t m;
    int fd;

    sigemptyset(&m);
    sigaddset(&m, SIGUSR1);
    sigaddset(&m, SIGUSR2);
    sigprocmask(SIG_BLOCK, &m, NULL);
    fd = signalfd(-1, &m, SFD_NONBLOCK);
    watch(fd);
    sleep_on(&s, fd, POLLIN);
    kill(getpid(), SIGUSR1);
    say("signalfd: a signal");
    woke(&s, "signalfd: the same, asleep");
    kill(getpid(), SIGUSR1);
    say("signalfd: the same signal, pending");
    kill(getpid(), SIGUSR2);
    say("signalfd: another signal");
    raise(SIGUSR2);
    say("signalfd: one to the thread");
    while (read(fd, &si, sizeof(si)) > 0) {
    }
    raise(SIGUSR1);
    say("signalfd: one after the reads");
    while (read(fd, &si, sizeof(si)) > 0) {
    }
    sigdelset(&m, SIGUSR2);
    signalfd(fd, &m, 0);
    kill(getpid(), SIGUSR2);
    edge(20);
    sigaddset(&m, SIGUSR2);
    signalfd(fd, &m, 0);
    say("signalfd: the mask takes in a pending signal");
    while (read(fd, &si, sizeof(si)) > 0) {
    }
    close(fd);
}

static void inotifies(void)
{
    struct sleeper s;
    int fd = inotify_init1(IN_NONBLOCK), f;

    mkdir("/tmp/wakes.d", 0755);
    inotify_add_watch(fd, "/tmp/wakes.d", IN_CREATE | IN_DELETE);
    watch(fd);
    sleep_on(&s, fd, POLLIN);
    f = open("/tmp/wakes.d/a", O_CREAT | O_WRONLY, 0644);
    close(f);
    say("inotify: a file made");
    woke(&s, "inotify: the same, asleep");
    unlink("/tmp/wakes.d/a");
    say("inotify: a second event, the first unread");
    rmdir("/tmp/wakes.d");
    say("inotify: the directory removed");
    close(fd);
}

static void ptys(void)
{
    struct termios t;
    struct sleeper s;
    int m = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK), sl, i;

    if (m < 0 || grantpt(m) != 0 || unlockpt(m) != 0 ||
        (sl = open(ptsname(m), O_RDWR | O_NOCTTY | O_NONBLOCK)) < 0) {
        printf("A pty: %s\n", strerror(errno));
        return;
    }
    tcgetattr(sl, &t);
    cfmakeraw(&t);
    tcsetattr(sl, TCSANOW, &t);
    watch(m);
    sleep_on(&s, m, POLLIN);
    write(sl, "a", 1);
    say("pty: the slave writes");
    woke(&s, "pty: the same, asleep");
    write(sl, "a", 1);
    say("pty: it writes behind unread bytes");
    while (write(sl, big, 4096) > 0) {
    }
    watch(sl);
    sleep_on(&s, sl, POLLOUT);
    for (i = 0; i < 64 && read(m, big, 4096) > 0; i++) {
    }
    printf("A %-52s %s\n", "pty: the master empties the full slave's output",
           edge(WAIT_MS) & EPOLLOUT ? "OUT" : "no edge");
    woke(&s, "pty: the same, asleep");
    watch(sl);
    sleep_on(&s, sl, POLLIN);
    write(m, "b", 1);
    say("pty: the master writes");
    woke(&s, "pty: the same, asleep");
    write(m, "b", 1);
    say("pty: it writes behind unread bytes");
    for (i = 0; i < 4096 && write(m, big, 256) > 0; i++) {
    }
    usleep(20000);
    watch(m);
    for (i = 0; i < 4096 && read(sl, big, 4096) > 0; i++) {
        usleep(100);
    }
    printf("A %-52s %s\n", "pty: the slave reads the full input",
           edge(WAIT_MS) & EPOLLOUT ? "OUT" : "no edge");
    watch(m);
    close(sl);
    say("pty: the slave closes");
    close(m);
}

/** A datagram pair of names: `a` sends to `b`. */
static void dgrams(void)
{
    struct sockaddr_un n;
    struct sleeper s;
    int sv[2], a, b, i;

    socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, sv);
    watch(sv[1]);
    sleep_on(&s, sv[1], POLLIN);
    send(sv[0], "a", 1, 0);
    say("unix datagram: one arrives");
    woke(&s, "unix datagram: the same, asleep");
    watch(sv[0]);
    recv(sv[1], big, 100, 0);
    say("unix datagram: it is received, never full");
    while (send(sv[0], "a", 1, 0) == 1) {
    }
    while (edge(5)) {
    }
    sleep_on(&s, sv[0], POLLOUT);
    while (recv(sv[1], big, 100, 0) > 0) {
    }
    say("unix datagram: all received after EAGAIN");
    woke(&s, "unix datagram: the same, asleep");
    while (send(sv[0], "a", 1, 0) == 1) {
    }
    while (edge(5)) {
    }
    close(sv[1]);
    say("unix datagram: the full receiver closes");
    close(sv[0]);

    a = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    b = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    memset(&n, 0, sizeof(n));
    n.sun_family = AF_UNIX;
    strcpy(n.sun_path + 1, "wakes");
    bind(b, (struct sockaddr *)&n, sizeof(n));
    watch(a);
    for (i = 0; sendto(a, "a", 1, 0, (struct sockaddr *)&n, sizeof(n)) == 1; i++) {
    }
    fprintf(stderr, "by name %d sent, then %s\n", i, strerror(errno));
    while (edge(5)) {
    }
    sleep_on(&s, a, POLLOUT);
    while (recv(b, big, 100, 0) > 0) {
    }
    say("unix datagram: by name, all received after EAGAIN");
    woke(&s, "unix datagram: the same, asleep");
    close(a);
    close(b);
}

static void inet(void)
{
    struct sockaddr_in in;
    socklen_t len = sizeof(in);
    struct sleeper s;
    struct ifreq ifr;
    int l, c, a, u, one = 1, i;

    u = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    memset(&ifr, 0, sizeof(ifr));
    strcpy(ifr.ifr_name, "lo");
    ifr.ifr_flags = IFF_UP | IFF_RUNNING;
    if (getpid() == 1) {
        ioctl(u, SIOCSIFFLAGS, &ifr);
    }
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(u, (struct sockaddr *)&in, sizeof(in));
    getsockname(u, (struct sockaddr *)&in, &len);
    watch(u);
    sleep_on(&s, u, POLLIN);
    sendto(u, "a", 1, 0, (struct sockaddr *)&in, sizeof(in));
    printf("A %-52s %s\n", "udp: one arrives", edge(WAIT_MS) & EPOLLIN ? "IN" : "no edge");
    woke(&s, "udp: the same, asleep");
    while (edge(5)) {
    }
    sendto(u, "a", 1, 0, (struct sockaddr *)&in, sizeof(in));
    printf("A %-52s %s\n", "udp: one behind it", edge(WAIT_MS) & EPOLLIN ? "IN" : "no edge");
    close(u);

    in.sin_port = 0;
    l = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    bind(l, (struct sockaddr *)&in, sizeof(in));
    listen(l, 4);
    len = sizeof(in);
    getsockname(l, (struct sockaddr *)&in, &len);
    watch(l);
    sleep_on(&s, l, POLLIN);
    c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    connect(c, (struct sockaddr *)&in, sizeof(in));
    say("tcp: a connection");
    woke(&s, "tcp: the same, asleep");
    a = accept4(l, NULL, NULL, SOCK_NONBLOCK);
    setsockopt(c, IPPROTO_TCP, 1, &one, sizeof(one));
    watch(a);
    sleep_on(&s, a, POLLIN);
    send(c, "a", 1, 0);
    printf("A %-52s %s\n", "tcp: bytes arrive", edge(WAIT_MS) & EPOLLIN ? "IN" : "no edge");
    woke(&s, "tcp: the same, asleep");
    send(c, "a", 1, 0);
    printf("A %-52s %s\n", "tcp: more behind them", edge(WAIT_MS) & EPOLLIN ? "IN" : "no edge");
    for (i = 0; i < 5; i++) {
        while (send(c, big, sizeof(big), MSG_NOSIGNAL) > 0) {
        }
        usleep(20000);
    }
    watch(c);
    send(c, big, sizeof(big), MSG_NOSIGNAL);
    sleep_on(&s, c, POLLOUT);
    for (i = 0; i < 100; i++) {
        while (recv(a, big, sizeof(big), 0) > 0) {
        }
        usleep(1000);
    }
    printf("A %-52s %s\n", "tcp: room after EAGAIN", edge(WAIT_MS) & EPOLLOUT ? "OUT" : "no edge");
    woke(&s, "tcp: the same, asleep");
    watch(a);
    sleep_on(&s, a, POLLRDHUP);
    shutdown(c, SHUT_WR);
    say("tcp: the peer's end of data");
    woke(&s, "tcp: the same, asleep for POLLRDHUP");
    watch(a);
    shutdown(a, SHUT_RDWR);
    printf("A %-52s %s\n", "tcp: its own shutdown", edge(WAIT_MS) & EPOLLHUP ? "HUP" : "no edge");
    close(a);
    close(c);
    close(l);
}

static void netlinks(void)
{
    struct {
        struct nlmsghdr h;
        struct ifinfomsg i;
    } r;
    struct sleeper s;
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_ROUTE);

    memset(&r, 0, sizeof(r));
    r.h.nlmsg_len = sizeof(r);
    r.h.nlmsg_type = RTM_GETLINK;
    r.h.nlmsg_flags = NLM_F_REQUEST;
    r.i.ifi_index = 1;
    watch(fd);
    sleep_on(&s, fd, POLLIN);
    send(fd, &r, sizeof(r), 0);
    printf("A %-52s %s\n", "netlink: an answer", edge(WAIT_MS) & EPOLLIN ? "IN" : "no edge");
    woke(&s, "netlink: the same, asleep");
    while (edge(5)) {
    }
    send(fd, &r, sizeof(r), 0);
    printf("A %-52s %s\n", "netlink: one behind it", edge(WAIT_MS) & EPOLLIN ? "IN" : "no edge");
    close(fd);
}

static void pidfds(void)
{
    struct sleeper s;
    int p[2], fd;
    pid_t pid;

    pipe(p);
    pid = fork();
    if (pid == 0) {
        close(p[1]);
        read(p[0], big, 1);
        _exit(0);
    }
    fd = (int)syscall(434, pid, 0);
    watch(fd);
    sleep_on(&s, fd, POLLIN);
    close(p[1]);
    say("pidfd: the process ends");
    woke(&s, "pidfd: the same, asleep");
    waitpid(pid, NULL, 0);
    say("pidfd: it is reaped");
    close(fd);
    close(p[0]);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    if (getpid() == 1) {
        mount("proc", "/proc", "proc", 0, NULL);
        mount("dev", "/dev", "devtmpfs", 0, NULL);
        mkdir("/dev/pts", 0755);
        mount("devpts", "/dev/pts", "devpts", 0, "ptmxmode=0666,mode=0620");
        mount("tmp", "/tmp", "tmpfs", 0, NULL);
    }
    pipes();
    eventfds();
    epolls();
    timers();
    signals();
    inotifies();
    ptys();
    dgrams();
    inet();
    netlinks();
    pidfds();
    printf("WAKES DONE\n");
    fflush(stdout);
    if (getpid() == 1) {
        sync();
        reboot(RB_POWER_OFF);
    }
    return 0;
}
