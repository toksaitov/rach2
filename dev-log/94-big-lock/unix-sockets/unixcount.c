/*
 * unixcount.c: process 1 of a guest: each call of a Unix socket N times, with
 * the big lock's counts zeroed before and read after, then a client and a
 * server together; prints a row for every call made often, and powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define N 1000
#define CALLS "/sys/kernel/debug/bkl/calls"

static int listener = -1, given = -1;
static int sv[2];
static int kind;

static void die(const char *what)
{
    printf("unixcount: FAIL: %s: %s\n", what, strerror(errno));
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

static void zero(void)
{
    int fd = open(CALLS, O_WRONLY);

    if (fd < 0 || write(fd, "0", 1) != 1) die("zero the counts");
    close(fd);
}

static void rows(const char *phase, int least)
{
    static char text[262144];
    char what[16], *line, *end;
    unsigned long long number, calls, wall, holds, held, waited;
    size_t len = 0;
    ssize_t got;
    int fd = open(CALLS, O_RDONLY);

    if (fd < 0) die("open the counts");
    while ((got = read(fd, text + len, sizeof(text) - 1 - len)) > 0) len += (size_t)got;
    close(fd);
    text[len] = '\0';
    for (line = text; line && *line; line = end ? end + 1 : NULL) {
        end = strchr(line, '\n');
        if (end) *end = '\0';
        if (sscanf(line, "%15s %llu %llu %llu %llu %llu %llu", what, &number, &calls, &wall, &holds,
                   &held, &waited) != 7 || strcmp(what, "syscall") != 0 ||
            (calls < (unsigned)least && holds < (unsigned)least)) {
            continue;
        }
        printf("count: %-22s nr %3llu calls %6llu holds %6llu held_ns %5llu wall_ns %6llu\n", phase, number,
               calls, holds, calls ? held * 1000 / calls : 0, calls ? wall * 1000 / calls : 0);
    }
}

static socklen_t address(struct sockaddr_un *a, const char *name, int hidden)
{
    memset(a, 0, sizeof(*a));
    a->sun_family = AF_UNIX;
    strcpy(a->sun_path + hidden, name);
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(name) + 1);
}

static void give(int to, int fd)
{
    char room[CMSG_SPACE(sizeof(int))] = "", byte = 'x';
    struct iovec io = {&byte, 1};
    struct msghdr m = {0};
    struct cmsghdr *c;

    m.msg_iov = &io;
    m.msg_iovlen = 1;
    if (fd >= 0) {
        m.msg_control = room;
        m.msg_controllen = sizeof(room);
        c = CMSG_FIRSTHDR(&m);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &fd, sizeof(int));
    }
    if (sendmsg(to, &m, 0) != 1) die("sendmsg");
}

/* The descriptor that came, or -1; `room` 0 leaves none for it. */
static int take(int from, int room)
{
    char space[CMSG_SPACE(sizeof(int))], byte;
    struct iovec io = {&byte, 1};
    struct msghdr m = {0};
    struct cmsghdr *c;
    int fd = -1;

    m.msg_iov = &io;
    m.msg_iovlen = 1;
    if (room) {
        m.msg_control = space;
        m.msg_controllen = sizeof(space);
    }
    if (recvmsg(from, &m, 0) != 1) die("recvmsg");
    c = room ? CMSG_FIRSTHDR(&m) : NULL;
    if (c && c->cmsg_type == SCM_RIGHTS) memcpy(&fd, CMSG_DATA(c), sizeof(int));
    return fd;
}

static void do_socket(void)
{
    int s = socket(AF_UNIX, SOCK_STREAM, 0);

    if (s < 0) die("socket");
    close(s);
}

static void do_pair(void)
{
    int p[2];

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, p)) die("socketpair");
    close(p[0]);
    close(p[1]);
}

static void do_bind(void)
{
    struct sockaddr_un a;
    socklen_t len = address(&a, "/tmp/bound", kind);
    int s = socket(AF_UNIX, SOCK_STREAM, 0);

    if (s < 0 || bind(s, (struct sockaddr *)&a, len)) die("bind");
    close(s);
    if (!kind) unlink("/tmp/bound");
}

static void do_connect(void)
{
    struct sockaddr_un a;
    socklen_t len = address(&a, "/tmp/server", kind);
    int c = socket(AF_UNIX, SOCK_STREAM, 0), s;

    if (c < 0 || connect(c, (struct sockaddr *)&a, len)) die("connect");
    s = accept(listener, NULL, NULL);
    if (s < 0) die("accept");
    close(s);
    close(c);
}

static void do_plain(void)
{
    give(sv[0], -1);
    take(sv[1], 1);
}

static void do_rights(void)
{
    int fd;

    give(sv[0], given);
    fd = take(sv[1], 1);
    if (fd < 0) die("no descriptor came");
    close(fd);
}

static void do_noroom(void)
{
    give(sv[0], given);
    take(sv[1], 0);
}

static void do_poll(void)
{
    struct pollfd p = {0};

    p.fd = sv[1];
    p.events = POLLIN | POLLOUT;
    if (poll(&p, 1, 0) != 1) die("poll");
}

static void do_queued(void)
{
    int p[2];

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, p)) die("socketpair");
    give(p[0], given);
    close(p[0]);
    close(p[1]);
}

static void do_pipe(void)
{
    if (send(sv[0], "x", 1, 0) != -1 || errno != EPIPE) die("a send to nobody");
}

static void do_cred(void)
{
    struct ucred u;
    socklen_t len = sizeof(u);

    if (getsockopt(sv[0], SOL_SOCKET, SO_PEERCRED, &u, &len)) die("SO_PEERCRED");
}

static void rung(int sig)
{
    (void)sig;
}

static void do_signal(void)
{
    struct itimerval t = {{0, 0}, {0, 300}};
    char byte;

    setitimer(ITIMER_REAL, &t, NULL);
    if (recv(sv[1], &byte, 1, 0) != -1 || errno != EINTR) die("a receive with no message");
}

static void phase(const char *name, void (*fn)(void), int times)
{
    int i;

    zero();
    for (i = 0; i < times; i++) fn();
    rows(name, times / 2);
}

static void pair(int type)
{
    if (sv[0] > 0) close(sv[0]);
    if (sv[1] > 0) close(sv[1]);
    if (socketpair(AF_UNIX, type, 0, sv)) die("socketpair");
}

static int listen_at(const char *name, int hidden)
{
    struct sockaddr_un a;
    socklen_t len = address(&a, name, hidden);
    int s = socket(AF_UNIX, SOCK_STREAM, 0);

    if (s < 0 || bind(s, (struct sockaddr *)&a, len) || listen(s, 16)) die("listen");
    return s;
}

/* A server and a client in two processes, as a desktop's programs speak: a
 * connection, ten requests of which one brings a memfd, a reply to each, and
 * a poll before each receive. */
static void talk(void)
{
    struct sockaddr_un a;
    socklen_t len = address(&a, "/tmp/server", 0);
    struct pollfd p = {0};
    int i, j, s, status, fd = memfd_create("shared", 0);
    pid_t client;

    zero();
    client = fork();
    if (client == 0) {
        for (i = 0; i < N; i++) {
            s = socket(AF_UNIX, SOCK_STREAM, 0);
            if (s < 0 || connect(s, (struct sockaddr *)&a, len)) die("the client's connect");
            for (j = 0; j < 10; j++) {
                give(s, j == 0 ? fd : -1);
                p.fd = s;
                p.events = POLLIN;
                if (poll(&p, 1, 10000) != 1) die("the client's poll");
                take(s, 1);
            }
            close(s);
        }
        _exit(0);
    }
    for (i = 0; i < N; i++) {
        s = accept(listener, NULL, NULL);
        if (s < 0) die("the server's accept");
        for (j = 0; j < 10; j++) {
            int came;

            p.fd = s;
            p.events = POLLIN;
            if (poll(&p, 1, 10000) != 1) die("the server's poll");
            came = take(s, 1);
            if (came >= 0) close(came);
            give(s, -1);
        }
        close(s);
    }
    waitpid(client, &status, 0);
    rows("client and server", N / 2);
    close(fd);
}

/* On the lock checker's kernel, what it has to say. */
static void checker(void)
{
    static char b[8192];
    int fd = open("/proc/lockdep_stats", O_RDONLY);
    ssize_t n = fd < 0 ? 0 : read(fd, b, sizeof(b) - 1);

    if (n > 0) {
        b[n] = '\0';
        printf("checker:\n%s", b);
    }
    if (fd >= 0) close(fd);
}

int main(void)
{
    struct sigaction sa;
    int p[2], i;
    static const struct {
        const char *sent, *queued, *noroom;
    } name[] = {{"sent: file", "queued: file", "no room: file"},
                {"sent: memfd", "queued: memfd", "no room: memfd"},
                {"sent: pipe", "queued: pipe", "no room: pipe"},
                {"sent: unix socket", "queued: unix socket", "no room: unix socket"},
                {"sent: eventfd", "queued: eventfd", "no room: eventfd"},
                {"sent: tcp socket", "queued: tcp socket", "no room: tcp socket"},
                {"sent: /dev/null", "queued: /dev/null", "no room: /dev/null"}};

    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sys", "/sys", "sysfs", 0, NULL);
    mount("debug", "/sys/kernel/debug", "debugfs", 0, NULL);
    signal(SIGPIPE, SIG_IGN);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = rung;
    sigaction(SIGALRM, &sa, NULL);

    phase("socket, close", do_socket, N);
    phase("socketpair, closes", do_pair, N);
    kind = 0;
    phase("bind: path", do_bind, N);
    kind = 1;
    phase("bind: abstract", do_bind, N);
    kind = 0;
    listener = listen_at("/tmp/server", 0);
    phase("connect: path", do_connect, N);
    close(listener);
    kind = 1;
    listener = listen_at("/tmp/server", 1);
    phase("connect: abstract", do_connect, N);
    close(listener);
    pair(SOCK_STREAM);
    phase("plain: stream", do_plain, N);
    phase("poll", do_poll, N);
    phase("peercred", do_cred, N);
    phase("signal ends a wait", do_signal, N / 10);
    pair(SOCK_DGRAM);
    phase("plain: datagram", do_plain, N);
    pair(SOCK_SEQPACKET);
    phase("plain: seqpacket", do_plain, N);
    pair(SOCK_STREAM);
    for (i = 0; i < 7; i++) {
        int other = -1;

        if (i == 0) given = open("/tmp/file", O_RDWR | O_CREAT, 0600);
        if (i == 1) given = memfd_create("m", 0);
        if (i == 2) { if (pipe(p)) die("pipe"); given = p[0]; other = p[1]; }
        if (i == 3) given = socket(AF_UNIX, SOCK_STREAM, 0);
        if (i == 4) given = eventfd(0, 0);
        if (i == 5) given = socket(AF_INET, SOCK_STREAM, 0);
        if (i == 6) given = open("/dev/null", O_RDWR);
        if (given < 0) { printf("count: %s: not made: %s\n", name[i].sent, strerror(errno)); continue; }
        phase(name[i].sent, do_rights, N);
        phase(name[i].noroom, do_noroom, N);
        phase(name[i].queued, do_queued, N);
        close(given);
        if (other >= 0) close(other);
    }
    close(sv[1]);
    sv[1] = -1;
    phase("send to nobody", do_pipe, N);
    unlink("/tmp/server");
    listener = listen_at("/tmp/server", 0);
    talk();
    checker();
    puts("unixcount: done");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
