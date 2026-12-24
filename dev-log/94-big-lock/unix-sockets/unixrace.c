/*
 * unixrace.c: process 1 of a guest: the races of a Unix socket's end, each
 * made once. On a kernel with the test's holds (holds.py) a thread named for a
 * hold stops there for 60 ms, and the other end closes meanwhile.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int at, other;
static long result;
static int error;

static void nap(int ms)
{
    struct timespec t;

    t.tv_sec = ms / 1000;
    t.tv_nsec = (long)(ms % 1000) * 1000000;
    nanosleep(&t, NULL);
}

static socklen_t hidden(struct sockaddr_un *a, const char *name)
{
    memset(a, 0, sizeof(*a));
    a->sun_family = AF_UNIX;
    strcpy(a->sun_path + 1, name);
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(name));
}

static int bound(const char *name, int type)
{
    struct sockaddr_un a;
    socklen_t len = hidden(&a, name);
    int s = socket(AF_UNIX, type, 0);

    if (s < 0 || bind(s, (struct sockaddr *)&a, len) || (type != SOCK_DGRAM && listen(s, 8))) {
        printf("unixrace: FAIL: bind %s: %s\n", name, strerror(errno));
    }
    return s;
}

/* The sockets /proc/net/unix shows. */
static int sockets(void)
{
    static char b[65536];
    int fd = open("/proc/net/unix", O_RDONLY), n = 0;
    ssize_t got;
    char *p;

    while ((got = read(fd, b, sizeof(b) - 1)) > 0) {
        b[got] = '\0';
        for (p = b; (p = strchr(p, '\n')) != NULL; p++) n++;
    }
    close(fd);
    return n - 1;
}

static long give(int to, const int *fds, int n)
{
    char room[CMSG_SPACE(4 * sizeof(int))] = "", byte = 'x';
    struct iovec io = {&byte, 1};
    struct msghdr m = {0};
    struct cmsghdr *c;

    m.msg_iov = &io;
    m.msg_iovlen = 1;
    if (n) {
        m.msg_control = room;
        m.msg_controllen = CMSG_SPACE(n * sizeof(int));
        c = CMSG_FIRSTHDR(&m);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(n * sizeof(int));
        memcpy(CMSG_DATA(c), fds, n * sizeof(int));
    }
    return sendmsg(to, &m, MSG_NOSIGNAL);
}

static int take_flags; /* MSG_PEEK for `take`, or 0 */
static int take(int from, long *rc)
{
    char space[CMSG_SPACE(4 * sizeof(int))], byte;
    struct iovec io = {&byte, 1};
    struct msghdr m = {0};
    struct cmsghdr *c;
    int fd = -1;

    m.msg_iov = &io;
    m.msg_iovlen = 1;
    m.msg_control = space;
    m.msg_controllen = sizeof(space);
    *rc = recvmsg(from, &m, take_flags);
    c = *rc >= 0 ? CMSG_FIRSTHDR(&m) : NULL;
    if (c && c->cmsg_type == SCM_RIGHTS) memcpy(&fd, CMSG_DATA(c), sizeof(int));
    return fd;
}

/* Receive once and close every descriptor that came. */
static void drain(int from)
{
    char space[CMSG_SPACE(4 * sizeof(int))], byte;
    struct iovec io = {&byte, 1};
    struct msghdr m = {0};
    struct cmsghdr *c;
    int fd[4], i, n;

    m.msg_iov = &io;
    m.msg_iovlen = 1;
    m.msg_control = space;
    m.msg_controllen = sizeof(space);
    if (recvmsg(from, &m, MSG_DONTWAIT) < 0) return;
    c = CMSG_FIRSTHDR(&m);
    if (!c || c->cmsg_type != SCM_RIGHTS) return;
    n = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
    memcpy(fd, CMSG_DATA(c), n * sizeof(int));
    for (i = 0; i < n; i++) close(fd[i]);
}

static void *connector(void *arg)
{
    struct sockaddr_un a;
    socklen_t len = hidden(&a, "server");

    (void)arg;
    prctl(PR_SET_NAME, "hconnect");
    result = connect(at, (struct sockaddr *)&a, len);
    error = errno;
    return NULL;
}

static void *dgram_sender(void *arg)
{
    struct sockaddr_un a;
    socklen_t len = hidden(&a, "log");

    (void)arg;
    prctl(PR_SET_NAME, "hdatagram");
    result = sendto(at, "y", 1, MSG_NOSIGNAL, (struct sockaddr *)&a, len);
    error = errno;
    return NULL;
}

static void *sender(void *arg)
{
    prctl(PR_SET_NAME, (char *)arg);
    result = give(at, &other, other >= 0);
    error = errno;
    return NULL;
}

static void *receiver(void *arg)
{
    prctl(PR_SET_NAME, (char *)arg);
    other = take(at, &result);
    error = errno;
    return NULL;
}

static void *acceptor(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "haccept");
    result = other = accept(at, NULL, NULL);
    error = errno;
    return NULL;
}

static void *closer(void *arg)
{
    prctl(PR_SET_NAME, (char *)arg);
    close(at);
    return NULL;
}

static void row(const char *name, int good, const char *want)
{
    printf("race: %-52s %s: result %ld errno %s, sockets left %d; right is %s\n", name, good ? "ok  " : "WRONG",
           result, result < 0 ? strerror(error) : "none", sockets(), want);
}

/* Whether the pipe's reader `r` finds every write end closed. */
static int ended(int r)
{
    struct pollfd p = {0};
    char b;

    p.fd = r;
    p.events = POLLIN;
    poll(&p, 1, 200);
    return (p.revents & POLLHUP) && read(r, &b, 1) == 0;
}

/* The circles: sockets that only messages on each other's queues hold. */
static void circles(void)
{
    int p[2], q[2], pi[2], before = sockets(), i, now;

    result = 0;
    socketpair(AF_UNIX, SOCK_STREAM, 0, p);
    pipe(pi);
    give(p[0], (int[]){p[0], pi[1]}, 2); /* p[0] waits on the queue of p[1] */
    give(p[1], (int[]){p[1]}, 1);        /* and p[1] on that of p[0] */
    close(p[0]); close(p[1]); close(pi[1]);
    close(socket(AF_UNIX, SOCK_STREAM, 0)); /* an end of any socket looks for circles */
    nap(20);
    now = sockets() - before;
    row("two sockets that send each other themselves", now == 0 && ended(pi[0]), "no socket left and the pipe ended");
    close(pi[0]);

    before = sockets();
    socketpair(AF_UNIX, SOCK_STREAM, 0, p);
    give(p[0], (int[]){p[1]}, 1); /* on its own queue */
    close(p[0]); close(p[1]);
    close(socket(AF_UNIX, SOCK_STREAM, 0));
    nap(20);
    row("a socket on its own queue", sockets() - before == 0, "no socket left");

    /* A circle that a third socket's queue still reaches must stay whole. */
    before = sockets();
    socketpair(AF_UNIX, SOCK_STREAM, 0, p);
    socketpair(AF_UNIX, SOCK_STREAM, 0, q);
    give(p[0], (int[]){p[0]}, 1);
    give(p[1], (int[]){p[1]}, 1);
    give(q[0], (int[]){p[0]}, 1);
    close(p[0]); close(p[1]);
    close(socket(AF_UNIX, SOCK_STREAM, 0));
    nap(20);
    i = take(q[1], &result); /* p[0] again, from outside */
    now = i >= 0 && write(i, "k", 1) == 1;
    p[1] = i >= 0 ? take(i, &result) : -1; /* its queue had p[1] */
    now = now && p[1] >= 0;
    row("a circle that a live queue reaches", now, "both sockets come back and speak");
    close(i); close(p[1]); close(q[0]); close(q[1]);
    close(socket(AF_UNIX, SOCK_STREAM, 0));
    nap(20);
    row("the same circle once nothing reaches it", sockets() - before == 0, "no socket left");

    /* A connection that waits for accept, whose listener travels too. */
    before = sockets();
    {
        struct sockaddr_un a;
        socklen_t len = hidden(&a, "loop");
        int l = bound("loop", SOCK_STREAM), c = socket(AF_UNIX, SOCK_STREAM, 0);

        connect(c, (struct sockaddr *)&a, len);
        give(c, (int[]){l, c}, 2); /* the listener and the client on the embryo's queue */
        close(l); close(c);
    }
    close(socket(AF_UNIX, SOCK_STREAM, 0));
    nap(20);
    row("a listener on the queue of its own connection", sockets() - before == 0, "no socket left");

    /* Circles made without the last close of any socket. */
    before = sockets();
    result = 0;
    for (i = 0; i < 20000; i++) {
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, p)) break;
        if (give(p[0], (int[]){p[0]}, 1) != 1 || give(p[1], (int[]){p[1]}, 1) != 1) break;
        close(p[0]); close(p[1]);
    }
    now = sockets() - before;
    row("20000 circles and no end of a socket", i == 20000 && now <= 16002, "at most 16002 sockets left at a time");
    close(socket(AF_UNIX, SOCK_STREAM, 0));
    row("the same circles at the next end of one", sockets() - before == 0, "no socket left");

    /* A search beside a peek at a socket on its own queue: the peek's copy
     * is the one way left to it. */
    before = sockets();
    {
        pthread_t t;

        socketpair(AF_UNIX, SOCK_STREAM, 0, p);
        give(p[0], (int[]){p[1]}, 1);
        at = p[1];
        take_flags = MSG_PEEK;
        pthread_create(&t, NULL, receiver, "hpeek");
        nap(20);
        close(p[1]); close(p[0]);
        close(socket(AF_UNIX, SOCK_STREAM, 0));
        pthread_join(t, NULL);
        take_flags = 0;
        p[1] = other;
        i = p[1] >= 0 ? take(p[1], &result) : -1;
        row("a search beside a peek", i >= 0, "the copy leads to the message it was copied from");
        close(p[1]); close(i);
    }
    close(socket(AF_UNIX, SOCK_STREAM, 0));
    nap(20);
    row("the same socket once it is closed", sockets() - before == 0, "no socket left");

    /* A search beside the accept of the connection that has its listener. */
    before = sockets();
    {
        struct sockaddr_un a;
        socklen_t len = hidden(&a, "loop");
        int l = bound("loop", SOCK_STREAM), c = socket(AF_UNIX, SOCK_STREAM, 0);
        pthread_t t;

        connect(c, (struct sockaddr *)&a, len);
        give(c, (int[]){l, c}, 2);
        at = l;
        pthread_create(&t, NULL, acceptor, NULL);
        nap(20);
        close(l); close(c);
        close(socket(AF_UNIX, SOCK_STREAM, 0));
        pthread_join(t, NULL);
        i = other >= 0 ? take(other, &result) : -1;
        row("a search beside an accept", i >= 0 && listen(i, 3) == 0, "the connection gives the listener back");
        close(i); close(i + 1); close(other);
    }
    close(socket(AF_UNIX, SOCK_STREAM, 0));
    nap(20);
    row("the same listener once it is closed", sockets() - before == 0, "no socket left");

    /* A search beside the end of the circle that another search found, with
     * a live socket on whose queue one travels. */
    before = sockets();
    {
        pthread_t t;

        at = socket(AF_UNIX, SOCK_STREAM, 0);
        socketpair(AF_UNIX, SOCK_STREAM, 0, p);
        give(p[0], (int[]){p[0]}, 1);
        give(p[1], (int[]){p[1]}, 1);
        close(p[0]); close(p[1]);
        socketpair(AF_UNIX, SOCK_STREAM, 0, q);
        give(q[0], (int[]){q[0]}, 1);
        pthread_create(&t, NULL, closer, "hcircle");
        nap(20);
        close(socket(AF_UNIX, SOCK_STREAM, 0));
        pthread_join(t, NULL);
        take_flags = MSG_DONTWAIT;
        i = take(q[1], &result);
        error = errno;
        take_flags = 0;
        row("a search beside the end of a circle", i >= 0, "the live socket still has its message");
        close(i); close(q[0]); close(q[1]);
    }
    close(socket(AF_UNIX, SOCK_STREAM, 0));
    nap(20);
    row("the same sockets once they are closed", sockets() - before == 0, "no socket left");
}

/* Every end beside every call, on all processors for `ms`. */
static volatile int stop;
static int leaky; /* whether sockets travel in the load, in circles too */
static volatile int step[8], ended_threads;

/* Where each thread is, when one does not end. */
static void where(void)
{
    char path[64], b[256];
    int i, k, fd;
    long n;
    static const char *const files[] = {"wchan", "syscall", "stat"};

    for (i = 0; i < 8; i++) printf("where: thread %d at step %d\n", i, step[i]);
    for (i = getpid(); i < getpid() + 12; i++) {
        for (k = 0; k < 3; k++) {
            snprintf(path, sizeof(path), "/proc/self/task/%d/%s", i, files[k]);
            fd = open(path, O_RDONLY);
            if (fd < 0) continue;
            n = read(fd, b, sizeof(b) - 1);
            close(fd);
            b[n > 0 ? n : 0] = '\0';
            printf("where: %d %s: %s\n", i, files[k], b);
        }
    }
}

static void *churn(void *arg)
{
    volatile int *at_step = &step[(size_t)arg - 1];
    unsigned seed = (unsigned)(size_t)arg;
    long rounds = 0;
    char name[16];

    while (!stop) {
        int p[2], pi[2], l, c, a = -1;
        struct sockaddr_un sa;
        socklen_t len;

        *at_step = 1;
        if (pipe(pi)) continue;
        snprintf(name, sizeof(name), "churn%u", rand_r(&seed) % 3);
        len = hidden(&sa, name);
        l = socket(AF_UNIX, SOCK_STREAM, 0);
        if (bind(l, (struct sockaddr *)&sa, len) == 0) listen(l, 2);
        c = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
        *at_step = 2;
        if (connect(c, (struct sockaddr *)&sa, len) == 0) {
            give(c, leaky ? (int[]){c, l} : pi, rand_r(&seed) % 3);
            *at_step = 3;
            fcntl(l, F_SETFL, O_NONBLOCK);
            a = accept(l, NULL, NULL);
        }
        if (a >= 0) {
            *at_step = 4;
            fcntl(a, F_SETFL, O_NONBLOCK);
            drain(a);
            close(a);
        }
        *at_step = 5;
        close(c);
        close(l);
        *at_step = 6;
        socketpair(AF_UNIX, SOCK_DGRAM, 0, p);
        give(p[0], leaky ? p : pi, rand_r(&seed) % 3);
        *at_step = 7;
        if (rand_r(&seed) % 2) {
            drain(p[1]);
        }
        *at_step = 8;
        close(p[0]);
        close(p[1]);
        close(pi[0]);
        close(pi[1]);
        rounds++;
    }
    *at_step = 9;
    __sync_fetch_and_add(&ended_threads, 1);
    return (void *)rounds;
}

int main(void)
{
    pthread_t t[8];
    int p[2], pi[2], l, l2, a, i, before;
    long rounds = 0;
    void *r;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sys", "/sys", "sysfs", 0, NULL);
    signal(SIGPIPE, SIG_IGN);

    /* The listener ends once a connect has found it, and another takes its name. */
    l = bound("server", SOCK_STREAM);
    at = socket(AF_UNIX, SOCK_STREAM, 0);
    pthread_create(&t[0], NULL, connector, NULL);
    nap(20);
    close(l);
    l2 = bound("server", SOCK_STREAM);
    pthread_join(t[0], NULL);
    a = result == 0 ? accept(l2, NULL, NULL) : -1;
    row("a listener that ends beside a connect", result == 0 && a >= 0, "0, to the socket that took its name");
    close(a); close(l2); close(at);

    /* The same of a datagram's receiver. */
    l = bound("log", SOCK_DGRAM);
    at = socket(AF_UNIX, SOCK_DGRAM, 0);
    pthread_create(&t[0], NULL, dgram_sender, NULL);
    nap(20);
    close(l);
    l2 = bound("log", SOCK_DGRAM);
    pthread_join(t[0], NULL);
    row("a receiver that ends beside a datagram", result == 1, "1, to the socket that took its name");
    close(l2); close(at);

    /* The peer ends once a send has it. */
    socketpair(AF_UNIX, SOCK_STREAM, 0, p);
    at = p[0];
    other = -1;
    pthread_create(&t[0], NULL, sender, "hsend");
    nap(20);
    close(p[1]);
    pthread_join(t[0], NULL);
    row("a peer that ends beside a send", result < 0 && error == EPIPE, "EPIPE");
    close(p[0]);

    /* The peer ends once a receive has its message. */
    socketpair(AF_UNIX, SOCK_STREAM, 0, p);
    give(p[1], NULL, 0);
    at = p[0];
    pthread_create(&t[0], NULL, receiver, "hreceive");
    nap(20);
    close(p[1]);
    pthread_join(t[0], NULL);
    row("a peer that ends beside a receive", result == 1, "1, the byte sent before");
    close(p[0]);

    /* The sender ends while its descriptor travels, on either side. */
    for (i = 0; i < 2; i++) {
        socketpair(AF_UNIX, SOCK_STREAM, 0, p);
        pipe(pi);
        if (i == 0) { /* the receive has taken it and has not installed it */
            give(p[1], &pi[1], 1);
            at = p[0];
            other = -1;
            pthread_create(&t[0], NULL, receiver, "htravel");
            nap(20);
            close(p[1]);
            close(pi[1]);
            pthread_join(t[0], NULL);
            a = other >= 0 && write(other, "k", 1) == 1 && read(pi[0], &(char){0}, 1) == 1;
            close(other);
            row("a sender that ends while a receive has its descriptor", a && ended(pi[0]),
                "the descriptor works, and its close ends the pipe");
        } else { /* the send has taken it, and the peer ends */
            at = p[0];
            other = pi[1];
            pthread_create(&t[0], NULL, sender, "hrights");
            nap(20);
            close(p[1]);
            close(pi[1]);
            pthread_join(t[0], NULL);
            row("a peer that ends while a send has a descriptor", result < 0 && error == EPIPE && ended(pi[0]),
                "EPIPE, and the pipe ended");
        }
        close(p[0]);
        close(pi[0]);
    }

    /* One thread is at the close of a descriptor on a queue while another
     * ends a socket with a pipe on its own. */
    {
        struct pollfd now = {0};
        int q[2], pj[2];

        socketpair(AF_UNIX, SOCK_STREAM, 0, p);
        socketpair(AF_UNIX, SOCK_STREAM, 0, q);
        pipe(pi);
        pipe(pj);
        give(p[0], &pi[1], 1);
        give(q[0], &pj[1], 1);
        close(pi[1]); close(pj[1]);
        at = p[1];
        pthread_create(&t[0], NULL, closer, "hclose");
        nap(20);
        close(q[1]);
        now.fd = pj[0];
        now.events = POLLIN;
        result = poll(&now, 1, 0);
        row("a close beside another thread's slow one", result == 1 && (now.revents & POLLHUP), "the pipe ended once the close returned");
        pthread_join(t[0], NULL);
        close(p[0]); close(q[0]); close(pi[0]); close(pj[0]);
    }

    {
        char line[512] = "";
        int fd = open("/proc/cmdline", O_RDONLY);

        (void)!read(fd, line, sizeof(line) - 1);
        close(fd);
        leaky = strstr(line, "+circles") != NULL;
    }
    if (leaky) circles();

    before = sockets();
    for (i = 0; i < 8; i++) pthread_create(&t[i], NULL, churn, (void *)(size_t)(i + 1));
    nap(1500);
    stop = 1;
    for (i = 0; i < 100 && ended_threads < 8; i++) nap(20);
    if (ended_threads < 8) where();
    for (i = 0; i < 8; i++) { pthread_join(t[i], &r); rounds += (long)r; }
    close(socket(AF_UNIX, SOCK_STREAM, 0));
    nap(50);
    result = rounds;
    row("eight threads that end sockets beside every call", sockets() - before == 0, "no socket left");
    {
        char b[8192];
        int fd = open("/proc/lockdep_stats", O_RDONLY);
        long n = fd < 0 ? 0 : read(fd, b, sizeof(b));

        if (n > 0) (void)!write(1, b, (size_t)n);
    }
    puts("unixrace: done");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
