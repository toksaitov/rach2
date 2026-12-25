/*
 * urgmusl: check TCP's urgent data on a loopback connection, as a program sees
 * it on Linux 6.18: MSG_OOB, the mark, POLLPRI and SIGURG.
 *
 * The rows:
 *
 *   byte      a send of "abc" with MSG_OOB makes 'c' urgent: poll answers
 *             POLLIN and POLLPRI, FIONREAD counts the two bytes before it,
 *             MSG_OOB gives it, twice with MSG_PEEK and once without, and
 *             then EINVAL, and POLLPRI ends
 *   mark      a receive ends before the urgent byte, with MSG_WAITALL too;
 *             there SIOCATMARK is 1 and nothing is input; the next receive
 *             passes over the byte, and with MSG_PEEK leaves the mark
 *   inline    under SO_OOBINLINE a receive ends before the byte and the next
 *             begins with it, and MSG_OOB is EINVAL
 *   two       a second urgent byte takes the first one's place, which is then
 *             data as any other
 *   flags     recvmsg tells of the byte with MSG_OOB in msg_flags, and of one
 *             it had no room for with MSG_TRUNC as well; a send of several
 *             buffers makes the last byte of the last urgent
 *   end       the byte before a FIN is read, and then the end of input
 *   select    select's exception set and an edge-triggered EPOLLPRI answer for
 *             the byte, once
 *   owner     F_SETOWN, F_SETOWN_EX, FIOSETOWN and SIOCSPGRP name a process, a
 *             group and a thread, which F_GETOWN, F_GETOWN_EX, FIOGETOWN and
 *             SIOCGPGRP read back; no owner reads 0, a number that names
 *             nothing is ESRCH, and one that is no type EINVAL
 *   signal    urgent data sends SIGURG to a process, to a group and to the
 *             thread that is the owner, and to nobody once it has none
 *   closed    urgent data behind a closed window is announced: SIGURG comes
 *             and MSG_OOB is EAGAIN; the bytes before it are all read before
 *             the mark, and then it
 *   stop      a receive that waits is stopped by SIGURG at the mark, in each of
 *             STOP_ROUNDS rounds, though the sender runs on another processor
 *
 * Prints "URGMUSL OK" and exits 0, or "URGMUSL FAIL: " with the row and the
 * check that failed and exits 1.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../probe_report.h"

#define STOP_ROUNDS 4000

/* Linux's asm/sockios.h, for a C library whose sys/ioctl.h leaves them out. */
#ifndef FIOSETOWN
#define FIOSETOWN 0x8901
#endif
#ifndef SIOCSPGRP
#define SIOCSPGRP 0x8902
#endif
#ifndef FIOGETOWN
#define FIOGETOWN 0x8903
#endif
#ifndef SIOCGPGRP
#define SIOCGPGRP 0x8904
#endif
#ifndef SIOCATMARK
#define SIOCATMARK 0x8905
#endif
#ifndef SIOCOUTQNSD
#define SIOCOUTQNSD 0x894B
#endif

/* The connection of the row: the end that sends, and the one that reads. */
static int out, in;

static const char *row; /* the row under way */

/* SIGURG's handler: the signals it had, the thread that had the last, and,
 * while `stop_fd` is a socket, how often the reader stood at the mark. */
static atomic_int urgs, urg_tid, at_mark;
static int stop_fd = -1;

/** End the program with the check `what` failed, on line `line`. */
static void fail(const char *what, int line)
{
    int e = errno;

    printf("URGMUSL FAIL: %s: line %d: %s (errno %d)\n", row, line, what, e);
    report_stop(what);
    exit(1);
}

#define CHECK(cond)                \
    do {                           \
        if (!(cond)) {             \
            fail(#cond, __LINE__); \
        }                          \
    } while (0)

/** Count a SIGURG, and look at the mark first, as a reader's handler does. */
static void on_urg(int signo)
{
    int e = errno, here = 0;

    (void)signo;
    if (stop_fd >= 0 && ioctl(stop_fd, SIOCATMARK, &here) == 0 && here == 1) {
        atomic_fetch_add(&at_mark, 1);
    }
    atomic_store(&urg_tid, gettid());
    atomic_fetch_add(&urgs, 1);
    errno = e;
}

/** Open the row `name`'s connection, with a receive buffer of `room` bytes, or
 * the kernel's own for 0. */
static void begin(const char *name, int room)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(a);
    int l = socket(AF_INET, SOCK_STREAM, 0);

    row = name;
    CHECK(l >= 0);
    CHECK(room == 0 || setsockopt(l, SOL_SOCKET, SO_RCVBUF, &room, sizeof(room)) == 0);
    CHECK(bind(l, (struct sockaddr *)&a, len) == 0 && listen(l, 1) == 0);
    CHECK(getsockname(l, (struct sockaddr *)&a, &len) == 0);
    out = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(out >= 0 && connect(out, (struct sockaddr *)&a, len) == 0);
    in = accept(l, NULL, NULL);
    CHECK(in >= 0);
    close(l);
}

/** Close the row's connection and report the row held. */
static void end(void)
{
    close(out);
    close(in);
    printf("urgmusl: %s: ok\n", row);
    report_held();
}

/** Wait until poll answers `event` for the reader: all it answers of the
 * input, the urgent byte and the end. */
static int wait_for(short event)
{
    struct pollfd p = {.fd = in, .events = event};

    while (poll(&p, 1, -1) < 0) {
        CHECK(errno == EINTR);
    }
    p.events = POLLIN | POLLPRI | POLLRDHUP;
    CHECK(poll(&p, 1, 0) >= 0);
    return p.revents;
}

/** What poll answers for the reader now. */
static int ready(void)
{
    struct pollfd p = {.fd = in, .events = POLLIN | POLLPRI};

    CHECK(poll(&p, 1, 0) >= 0);
    return p.revents;
}

/** The int the ioctl `request` stores for `fd`. */
static int asked(int fd, unsigned long request)
{
    int n = -1;

    CHECK(ioctl(fd, request, &n) == 0);
    return n;
}

/** Whether a receive with `flags` that does not wait gives the string `s`. */
static int gives(const char *s, int flags)
{
    char buf[16];
    ssize_t n = recv(in, buf, sizeof(buf), flags | MSG_DONTWAIT);

    return n == (ssize_t)strlen(s) && memcmp(buf, s, (size_t)n) == 0;
}

/** Whether a receive with `flags` that does not wait fails with `e`. */
static int refused(int flags, int e)
{
    char c;

    return recv(in, &c, 1, flags | MSG_DONTWAIT) == -1 && errno == e;
}

/** Send the string `s` with `flags`. */
static void put(const char *s, int flags)
{
    CHECK(send(out, s, strlen(s), flags) == (ssize_t)strlen(s));
}

/** `byte`: an urgent byte is announced, counted, read twice and gone. */
static void byte_row(void)
{
    begin("byte", 0);
    CHECK(ready() == 0 && asked(in, SIOCATMARK) == 0 && refused(MSG_OOB, EINVAL));
    put("abc", MSG_OOB);
    CHECK(wait_for(POLLPRI) == (POLLIN | POLLPRI));
    CHECK(asked(in, FIONREAD) == 2 && asked(in, SIOCATMARK) == 0);
    CHECK(gives("c", MSG_OOB | MSG_PEEK) && gives("c", MSG_OOB));
    CHECK(refused(MSG_OOB, EINVAL) && ready() == POLLIN);
    CHECK(gives("ab", 0));
    end();
}

/** `mark`: receives end at the mark and go on past it. */
static void mark_row(void)
{
    char buf[8];

    begin("mark", 0);
    put("abc", MSG_OOB);
    wait_for(POLLPRI);
    CHECK(recv(in, buf, sizeof(buf), MSG_WAITALL) == 2);
    CHECK(asked(in, SIOCATMARK) == 1 && asked(in, FIONREAD) == 0 && ready() == POLLPRI);
    put("de", 0);
    CHECK(wait_for(POLLIN) == (POLLIN | POLLPRI));
    CHECK(gives("de", MSG_PEEK) && asked(in, SIOCATMARK) == 1);
    CHECK(gives("de", 0) && asked(in, SIOCATMARK) == 0);
    CHECK(ready() == 0 && refused(MSG_OOB, EINVAL) && refused(0, EAGAIN));
    end();
}

/** `inline`: SO_OOBINLINE leaves the byte in the stream. */
static void inline_row(void)
{
    int on = 1, off = 0;

    begin("inline", 0);
    CHECK(setsockopt(in, SOL_SOCKET, SO_OOBINLINE, &on, sizeof(on)) == 0);
    put("abc", MSG_OOB);
    CHECK(wait_for(POLLPRI) == (POLLIN | POLLPRI) && asked(in, FIONREAD) == 3);
    CHECK(refused(MSG_OOB, EINVAL) && gives("ab", 0));
    CHECK(asked(in, SIOCATMARK) == 1 && ready() == (POLLIN | POLLPRI));
    CHECK(setsockopt(in, SOL_SOCKET, SO_OOBINLINE, &off, sizeof(off)) == 0);
    CHECK(ready() == POLLPRI);
    CHECK(setsockopt(in, SOL_SOCKET, SO_OOBINLINE, &on, sizeof(on)) == 0);
    put("d", 0);
    while (asked(in, FIONREAD) != 2) {
        sched_yield();
    }
    CHECK(gives("cd", 0) && asked(in, SIOCATMARK) == 0 && ready() == 0);
    end();
}

/** `two`: a second urgent byte takes the first one's place. */
static void two_row(void)
{
    begin("two", 0);
    put("a!", MSG_OOB);
    wait_for(POLLPRI);
    CHECK(gives("a", 0) && asked(in, SIOCATMARK) == 1);
    CHECK(gives("!", MSG_OOB));
    put("b?", MSG_OOB);
    wait_for(POLLPRI);
    CHECK(gives("?", MSG_OOB) && asked(in, SIOCATMARK) == 0);
    CHECK(gives("b", 0) && asked(in, SIOCATMARK) == 1);
    put("c!", MSG_OOB);
    wait_for(POLLPRI);
    CHECK(gives("c", 0) && asked(in, SIOCATMARK) == 1 && gives("!", MSG_OOB));

    put("d!", MSG_OOB);
    wait_for(POLLPRI);
    put("e?", MSG_OOB);
    while (!gives("?", MSG_OOB | MSG_PEEK)) {
        sched_yield();
    }
    CHECK(gives("d!e", 0) && asked(in, SIOCATMARK) == 1);
    end();
}

/** `flags`: what recvmsg and sendmsg do with several buffers or none. */
static void flags_row(void)
{
    char c = 0;
    struct iovec to = {&c, 1}, from[3] = {{(void *)"ab", 2}, {(void *)"cd", 2}, {NULL, 0}};
    struct msghdr m = {.msg_iov = &to, .msg_iovlen = 1};

    begin("flags", 0);
    CHECK(sendmsg(out, &(struct msghdr){.msg_iov = from, .msg_iovlen = 3}, MSG_OOB) == 4);
    wait_for(POLLPRI);
    CHECK(recvmsg(in, &m, MSG_OOB | MSG_PEEK) == 1 && c == 'd' && m.msg_flags == MSG_OOB);
    m.msg_iovlen = 0;
    CHECK(recvmsg(in, &m, MSG_OOB) == 0 && m.msg_flags == (MSG_OOB | MSG_TRUNC));
    CHECK(refused(MSG_OOB, EINVAL));
    m.msg_iovlen = 1;
    CHECK(recvmsg(in, &m, 0) == 1 && c == 'a' && m.msg_flags == 0);
    CHECK(gives("bc", 0) && asked(in, SIOCATMARK) == 1);
    end();
}

/** `end`: an urgent byte before the end of input. */
static void end_row(void)
{
    begin("end", 0);
    put("x", MSG_OOB);
    CHECK(shutdown(out, SHUT_WR) == 0);
    wait_for(POLLRDHUP);
    CHECK(gives("x", MSG_OOB | MSG_PEEK) && asked(in, SIOCATMARK) == 1);
    CHECK(gives("", 0) && asked(in, SIOCATMARK) == 0 && refused(MSG_OOB, EINVAL));
    end();
}

/** `select`: select and an edge-triggered epoll set. */
static void select_row(void)
{
    struct epoll_event e = {.events = EPOLLPRI | EPOLLET};
    struct timeval now = {0, 0};
    int ep = epoll_create1(0);
    fd_set set;

    begin("select", 0);
    CHECK(ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, in, &e) == 0);
    put("u", MSG_OOB);
    FD_ZERO(&set);
    FD_SET(in, &set);
    CHECK(select(in + 1, NULL, NULL, &set, NULL) == 1 && FD_ISSET(in, &set));
    CHECK(epoll_wait(ep, &e, 1, -1) == 1 && e.events == EPOLLPRI);
    CHECK(gives("u", MSG_OOB));
    CHECK(select(in + 1, NULL, NULL, &set, &now) == 0);
    CHECK(epoll_wait(ep, &e, 1, 0) == 0);
    close(ep);
    end();
}

/** `owner`: the owners that can be set, and those that cannot. */
static void owner_row(void)
{
    struct f_owner_ex o = {-1, -1};
    int me = getpid(), group = getpgrp(), n;

    begin("owner", 0);
    CHECK(fcntl(in, F_GETOWN) == 0 && asked(in, FIOGETOWN) == 0);
    CHECK(fcntl(in, F_GETOWN_EX, &o) == 0 && o.type == F_OWNER_TID && o.pid == 0);
    CHECK(fcntl(in, F_SETOWN, me) == 0 && fcntl(in, F_GETOWN) == me);
    CHECK(fcntl(in, F_GETOWN_EX, &o) == 0 && o.type == F_OWNER_PID && o.pid == me);
    n = -group;
    CHECK(ioctl(in, FIOSETOWN, &n) == 0 && asked(in, SIOCGPGRP) == -group);
    CHECK(fcntl(in, F_GETOWN_EX, &o) == 0 && o.type == F_OWNER_PGRP && o.pid == group);
    n = me;
    CHECK(ioctl(in, SIOCSPGRP, &n) == 0 && asked(in, FIOGETOWN) == me);
    o.type = F_OWNER_TID;
    o.pid = gettid();
    CHECK(fcntl(in, F_SETOWN_EX, &o) == 0 && fcntl(in, F_GETOWN) == o.pid);
    CHECK(fcntl(in, F_SETOWN, 0x3FFFFFFF) == -1 && errno == ESRCH);
    CHECK(fcntl(in, F_SETOWN, INT_MIN) == -1 && errno == EINVAL);
    CHECK(fcntl(in, F_GETOWN) == me);
    o.type = 3;
    CHECK(fcntl(in, F_SETOWN_EX, &o) == -1 && errno == EINVAL);
    CHECK(fcntl(in, F_SETOWN, 0) == 0 && fcntl(in, F_GETOWN) == 0);
    end();
}

/** Send an urgent byte, wait until it has come, and read it. */
static void one_urgent(void)
{
    put("u", MSG_OOB);
    wait_for(POLLPRI);
    CHECK(gives("u", MSG_OOB));
}

/** Wait for the signals to reach `n`: the main thread's comes as it returns
 * from a call, another thread's when that runs. */
static void had_signals(int n)
{
    while (atomic_load(&urgs) < n) {
        sched_yield();
    }
    CHECK(atomic_load(&urgs) == n);
}

static atomic_int thread_tid, thread_end;

/** Be a thread for F_OWNER_TID to name. */
static void *stand(void *arg)
{
    (void)arg;
    atomic_store(&thread_tid, gettid());
    while (!atomic_load(&thread_end)) {
        sched_yield();
    }
    return NULL;
}

/** `signal`: whom SIGURG goes to. */
static void signal_row(void)
{
    struct f_owner_ex o = {F_OWNER_TID, 0};
    pthread_t t;

    begin("signal", 0);
    atomic_store(&urgs, 0);
    one_urgent();
    CHECK(atomic_load(&urgs) == 0);
    CHECK(fcntl(in, F_SETOWN, getpid()) == 0);
    one_urgent();
    had_signals(1);
    CHECK(fcntl(in, F_SETOWN, -getpgrp()) == 0);
    one_urgent();
    had_signals(2);
    CHECK(pthread_create(&t, NULL, stand, NULL) == 0);
    while ((o.pid = atomic_load(&thread_tid)) == 0) {
        sched_yield();
    }
    CHECK(fcntl(in, F_SETOWN_EX, &o) == 0);
    one_urgent();
    had_signals(3);
    CHECK(atomic_load(&urg_tid) == o.pid);
    CHECK(fcntl(in, F_SETOWN, 0) == 0);
    one_urgent();
    atomic_store(&thread_end, 1);
    CHECK(pthread_join(t, NULL) == 0 && atomic_load(&urgs) == 3);
    end();
}

/** Send blocks until the reader's window is closed, with bytes unsent and none
 * on their way: the bytes sent. */
static size_t close_window(void)
{
    static const char block[1024];
    size_t sent = 0;
    int unsent = 0;

    while (unsent == 0) {
        CHECK(send(out, block, sizeof(block), MSG_DONTWAIT) == (ssize_t)sizeof(block));
        sent += sizeof(block);
        while ((unsent = asked(out, SIOCOUTQNSD)) != asked(out, TIOCOUTQ)) {
            sched_yield();
        }
    }
    return sent;
}

/** `closed`: urgent data behind a closed window. */
static void closed_row(void)
{
    static char buf[65536];
    size_t sent, had = 0;
    ssize_t n = 0;

    begin("closed", 4096);
    atomic_store(&urgs, 0);
    CHECK(fcntl(in, F_SETOWN, getpid()) == 0);
    sent = close_window();
    CHECK(send(out, "xu", 2, MSG_OOB | MSG_DONTWAIT) == 2);
    had_signals(1);
    CHECK(refused(MSG_OOB, EAGAIN) && ready() == POLLIN);
    while (asked(in, SIOCATMARK) == 0) {
        CHECK((n = recv(in, buf, sizeof(buf), 0)) > 0);
        had += (size_t)n;
    }
    CHECK(had == sent + 1 && buf[n - 1] == 'x');
    wait_for(POLLPRI);
    CHECK(gives("u", MSG_OOB) && atomic_load(&urgs) == 1);
    end();
}

/** Send an urgent byte in each round once the reader has had the signal of the
 * one before, and a plain byte at the end. SIGURG is blocked here, since the
 * reader blocks it in its handler and in pthread_create, and a signal sent
 * then would go to this thread, on Linux too, while the reader passed the
 * mark. */
static void *send_rounds(void *arg)
{
    sigset_t urg;
    int i;

    (void)arg;
    sigemptyset(&urg);
    sigaddset(&urg, SIGURG);
    CHECK(pthread_sigmask(SIG_BLOCK, &urg, NULL) == 0);
    for (i = 0; i < STOP_ROUNDS; i++) {
        while (atomic_load(&urgs) < i) {
        }
        put("u", MSG_OOB);
    }
    put(".", 0);
    return NULL;
}

/** `stop`: a receive that SIGURG stops at the mark. A signal that comes just
 * before a receive stops none, so the receives stopped may be fewer. */
static void stop_row(void)
{
    int stopped = 0;
    ssize_t n;
    pthread_t t;
    char c;

    begin("stop", 0);
    atomic_store(&urgs, 0);
    CHECK(fcntl(in, F_SETOWN, getpid()) == 0);
    stop_fd = in;
    CHECK(pthread_create(&t, NULL, send_rounds, NULL) == 0);
    while ((n = recv(in, &c, 1, 0)) == -1 && errno == EINTR) {
        stopped++;
    }
    CHECK(n == 1 && c == '.' && pthread_join(t, NULL) == 0);
    stop_fd = -1;
    printf("urgmusl: stop: %d signals, %d receives stopped, %d at the mark\n", atomic_load(&urgs),
           stopped, atomic_load(&at_mark));
    CHECK(atomic_load(&urgs) == STOP_ROUNDS && atomic_load(&at_mark) == STOP_ROUNDS);
    end();
}

int main(void)
{
    static const char *const path[] = {"byte",   "mark",  "inline", "two",    "flags", "end",
                                       "select", "owner", "signal", "closed", "stop"};
    struct sigaction sa = {.sa_handler = on_urg};

    unsigned i;

    setvbuf(stdout, NULL, _IONBF, 0);
    row = "start";
    report_begin(report_case(environ, "guest.default.urgmusl"));
    for (i = 0; i < sizeof(path) / sizeof(path[0]); i++) {
        report_plan(path[i]);
    }
    CHECK(sigaction(SIGURG, &sa, NULL) == 0);
    byte_row();
    mark_row();
    inline_row();
    two_row();
    flags_row();
    end_row();
    select_row();
    owner_row();
    signal_row();
    closed_row();
    stop_row();
    report_end();
    printf("URGMUSL OK\n");
    return 0;
}
