/*
 * sigiomusl: check O_ASYNC as a program sees it on Linux 6.18: the signal that
 * the owner of a descriptor is sent when it can be read or written.
 *
 * The rows:
 *
 *   flag      F_SETFL and FIOASYNC turn O_ASYNC on and off for a pipe, and
 *             F_GETFL shows it to every descriptor of the description; an
 *             eventfd, a regular file and a message queue take no O_ASYNC,
 *             which F_SETFL passes over and FIOASYNC answers with ENOTTY;
 *             F_SETSIG refuses 65
 *   pipe      each write to a pipe sends the reader's owner a SIGIO from the
 *             kernel, and each read the writer's; with no owner, and with the
 *             flag off, nobody is sent any
 *   chosen    the signal F_SETSIG chose tells why it came: POLL_IN or POLL_OUT,
 *             the events and the descriptor; SIGCHLD, whose codes mean other
 *             things, has SI_SIGIO
 *   close     the last writer's close sends one, and a reader that has closed
 *             is sent none
 *   owner     a thread, a process and a group that own a description get the
 *             signal, a child in the group among them
 *   unix      a Unix stream's data sends POLL_IN; its room sends POLL_OUT after
 *             a send that found none, and not else
 *   inet      a connection to a listening socket, data on a stream and a
 *             datagram send one each
 *   pty       a master's O_ASYNC makes the caller its owner and tells of the
 *             slave's output; a slave's makes the foreground group its owner
 *             and tells of a line, but not of the terminal's own writes
 *
 * A signal that should not have come is looked for once a later one, of a pipe
 * that always tells (`settle`), has come on the same processor.
 *
 * Prints "SIGIOMUSL OK" and exits 0, or "SIGIOMUSL FAIL: " with the row and the
 * check that failed and exits 1.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include "../probe_report.h"

#define CHOSEN (SIGRTMIN + 1) /* the rows' signal by F_SETSIG */
#define LATER  (SIGRTMIN + 2) /* `settle`'s */

static const char *row;
static int later[2]; /* the pipe of `settle` */

/** Print the failed check of the row and leave. */
static void fail(const char *what, int line)
{
    int e = errno;

    printf("SIGIOMUSL FAIL: %s: line %d: %s (errno %d)\n", row, line, what, e);
    report_stop(what);
    exit(1);
}

#define CHECK(cond)                \
    do {                           \
        if (!(cond)) {             \
            fail(#cond, __LINE__); \
        }                          \
    } while (0)

/** End the row, whose checks all held. */
static void held(void)
{
    printf("sigiomusl: %s: ok\n", row);
    report_held();
}

/** Turn O_ASYNC of `fd` on, with this process as the owner and `signo` as the
 * signal, 0 for SIGIO. */
static void ask(int fd, int signo)
{
    CHECK(fcntl(fd, F_SETOWN, getpid()) == 0 && fcntl(fd, F_SETSIG, signo) == 0);
    CHECK(fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_ASYNC) == 0);
    CHECK((fcntl(fd, F_GETFL) & O_ASYNC) != 0 && fcntl(fd, F_GETSIG) == signo);
}

/** Wait for the blocked `signo`, take it, and give what it says. */
static siginfo_t come(int signo)
{
    siginfo_t si;
    sigset_t set;

    sigemptyset(&set);
    sigaddset(&set, signo);
    memset(&si, 0, sizeof(si));
    CHECK(sigwaitinfo(&set, &si) == signo);
    return si;
}

/** Have `later` send its signal and wait for it, after which every signal owed
 * before it on this processor has been sent. */
static void settle(void)
{
    char c;

    CHECK(write(later[1], "x", 1) == 1);
    (void)come(LATER);
    CHECK(read(later[0], &c, 1) == 1);
}

/** Whether `signo` is pending once every signal owed has been sent. */
static int owed(int signo)
{
    sigset_t set;

    settle();
    CHECK(sigpending(&set) == 0);
    return sigismember(&set, signo);
}

/** Take every chosen signal owed: Linux queues one for each change, and Rach2
 * keeps the first. */
static void drain(void)
{
    while (owed(CHOSEN)) {
        (void)come(CHOSEN);
    }
}

/** Take the chosen signal, which gives `code` and has `band` among its events
 * and `fd` as its descriptor. */
static void told(int fd, int code, long band)
{
    siginfo_t si = come(CHOSEN);

    if (si.si_code != code || (si.si_band & band) != band || si.si_fd != fd) {
        printf("sigiomusl: %s: code %d, band %#lx, fd %d\n", row, si.si_code, (long)si.si_band,
               si.si_fd);
    }
    CHECK(si.si_code == code);
    CHECK((si.si_band & band) == band);
    CHECK(si.si_fd == fd);
}

/** The row `flag`. */
static void flag_row(void)
{
    int p[2], none[3], q, i, on = 1, off = 0;

    row = "flag";
    CHECK(pipe(p) == 0 && fcntl(p[0], F_SETFL, O_ASYNC | O_NONBLOCK) == 0);
    q = dup(p[0]);
    CHECK(fcntl(q, F_GETFL) == (O_RDONLY | O_ASYNC | O_NONBLOCK));
    CHECK(fcntl(p[1], F_GETFL) == O_WRONLY);
    CHECK(ioctl(q, FIOASYNC, &off) == 0 && fcntl(p[0], F_GETFL) == (O_RDONLY | O_NONBLOCK));
    CHECK(ioctl(q, FIOASYNC, &on) == 0 && ioctl(p[0], FIOASYNC, &on) == 0);
    CHECK((fcntl(p[0], F_GETFL) & O_ASYNC) != 0);
    CHECK(fcntl(p[0], F_SETFL, 0) == 0 && fcntl(q, F_GETFL) == O_RDONLY);
    CHECK(fcntl(q, F_GETSIG) == 0 && fcntl(q, F_SETSIG, 65) == -1 && errno == EINVAL);
    CHECK(ioctl(q, FIOASYNC, (int *)(uintptr_t)8) == -1 && errno == EFAULT);
    close(p[0]);
    close(p[1]);
    close(q);

    none[0] = eventfd(0, 0);
    none[1] = open("/proc/self/exe", O_RDONLY);
    none[2] = mq_open("/sigiomusl", O_CREAT | O_RDWR, 0600, NULL);
    (void)mq_unlink("/sigiomusl");
    for (i = 0; i < 3; i++) {
        CHECK(none[i] >= 0 && fcntl(none[i], F_SETFL, O_ASYNC) == 0);
        CHECK((fcntl(none[i], F_GETFL) & O_ASYNC) == 0 && ioctl(none[i], FIOASYNC, &off) == 0);
        CHECK(ioctl(none[i], FIOASYNC, &on) == -1 && errno == ENOTTY);
        close(none[i]);
    }
    held();
}

/** The row `pipe`. */
static void pipe_row(void)
{
    siginfo_t si;
    int p[2];
    char c;

    row = "pipe";
    CHECK(pipe(p) == 0 && fcntl(p[0], F_SETFL, O_ASYNC) == 0);
    CHECK(write(p[1], "a", 1) == 1 && !owed(SIGIO));
    ask(p[0], 0);
    CHECK(write(p[1], "b", 1) == 1);
    si = come(SIGIO);
    CHECK(si.si_code == SI_KERNEL);
    CHECK(write(p[1], "c", 1) == 1);
    (void)come(SIGIO);
    CHECK(read(p[0], &c, 1) == 1 && !owed(SIGIO));
    CHECK(fcntl(p[0], F_SETFL, 0) == 0);
    CHECK(write(p[1], "d", 1) == 1 && !owed(SIGIO));
    ask(p[1], 0);
    CHECK(write(p[1], "e", 1) == 1 && !owed(SIGIO));
    CHECK(read(p[0], &c, 1) == 1);
    (void)come(SIGIO);
    close(p[0]);
    (void)come(SIGIO);
    close(p[1]);
    held();
}

/** The row `chosen`. */
static void chosen_row(void)
{
    siginfo_t si;
    int p[2];
    char c;

    row = "chosen";
    CHECK(pipe(p) == 0);
    ask(p[0], CHOSEN);
    CHECK(write(p[1], "a", 1) == 1);
    told(p[0], POLL_IN, POLLIN | POLLRDNORM);
    CHECK(!owed(SIGIO));
    ask(p[1], CHOSEN);
    CHECK(read(p[0], &c, 1) == 1);
    told(p[1], POLL_OUT, POLLOUT | POLLWRNORM);
    CHECK(fcntl(p[1], F_SETFL, 0) == 0 && fcntl(p[0], F_SETSIG, SIGCHLD) == 0);
    CHECK(write(p[1], "b", 1) == 1);
    si = come(SIGCHLD);
    CHECK(si.si_code == SI_SIGIO);
    close(p[0]);
    close(p[1]);
    held();
}

/** The row `close`. */
static void close_row(void)
{
    int p[2], w;
    char c;

    row = "close";
    CHECK(pipe(p) == 0);
    w = dup(p[1]);
    ask(p[0], CHOSEN);
    close(p[1]);
    CHECK(!owed(CHOSEN));
    close(w);
    told(p[0], POLL_IN, POLLIN);
    CHECK(read(p[0], &c, 1) == 0);
    close(p[0]);

    CHECK(pipe(p) == 0);
    w = dup(p[0]);
    ask(p[0], CHOSEN);
    CHECK(fcntl(w, F_SETFL, O_NONBLOCK | O_ASYNC) == 0);
    close(p[0]);
    CHECK(write(p[1], "a", 1) == 1);
    (void)come(CHOSEN);
    close(w);
    signal(SIGPIPE, SIG_IGN);
    CHECK(write(p[1], "b", 1) == -1 && errno == EPIPE && !owed(CHOSEN));
    close(p[1]);
    held();
}

/** The row `owner`. */
static void owner_row(void)
{
    struct f_owner_ex ex = {.type = F_OWNER_TID, .pid = gettid()};
    int p[2], ready[2], status;
    pid_t child;
    char c;

    row = "owner";
    CHECK(pipe(p) == 0 && pipe(ready) == 0);
    ask(p[0], CHOSEN);
    CHECK(fcntl(p[0], F_SETOWN_EX, &ex) == 0 && write(p[1], "a", 1) == 1);
    told(p[0], POLL_IN, POLLIN);

    CHECK(setpgid(0, 0) == 0 || getpgrp() == getpid());
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        siginfo_t si;

        (void)!write(ready[1], "r", 1);
        si = come(CHOSEN);
        _exit(si.si_code == POLL_IN && si.si_fd == p[0] ? 0 : 1);
    }
    CHECK(read(ready[0], &c, 1) == 1);
    CHECK(fcntl(p[0], F_SETOWN, -getpgrp()) == 0 && write(p[1], "b", 1) == 1);
    told(p[0], POLL_IN, POLLIN);
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    (void)come(SIGCHLD);
    CHECK(fcntl(p[0], F_SETOWN, 0) == 0 && write(p[1], "c", 1) == 1 && !owed(CHOSEN));
    close(p[0]);
    close(p[1]);
    close(ready[0]);
    close(ready[1]);
    held();
}

/** The row `unix`. */
static void unix_row(void)
{
    static char buf[4096];
    int s[2];

    row = "unix";
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, s) == 0);
    ask(s[0], CHOSEN);
    CHECK(write(s[1], "a", 1) == 1);
    told(s[0], POLL_IN, POLLIN);
    CHECK(write(s[0], "b", 1) == 1 && read(s[1], buf, 1) == 1 && !owed(CHOSEN));
    while (send(s[0], buf, sizeof(buf), 0) > 0) {
    }
    CHECK(errno == EAGAIN && !owed(CHOSEN));
    while (read(s[1], buf, sizeof(buf)) > 0) {
    }
    told(s[0], POLL_OUT, POLLOUT);
    CHECK(write(s[0], "c", 1) == 1 && read(s[1], buf, 1) == 1 && !owed(CHOSEN));
    close(s[1]);
    (void)come(CHOSEN);
    close(s[0]);
    drain();
    held();
}

/** Bind `fd` to a port of the loopback, whose address goes to `*a`. */
static void at_loopback(int fd, struct sockaddr_in *a)
{
    socklen_t len = sizeof(*a);

    memset(a, 0, sizeof(*a));
    a->sin_family = AF_INET;
    a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(fd >= 0 && bind(fd, (struct sockaddr *)a, len) == 0);
    CHECK(getsockname(fd, (struct sockaddr *)a, &len) == 0);
}

/** The row `inet`. */
static void inet_row(void)
{
    struct sockaddr_in a;
    int l = socket(AF_INET, SOCK_STREAM, 0), u = socket(AF_INET, SOCK_DGRAM, 0), c, d;
    char b;

    row = "inet";
    at_loopback(l, &a);
    CHECK(listen(l, 4) == 0);
    ask(l, CHOSEN);
    c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(c, (struct sockaddr *)&a, sizeof(a)) == 0);
    (void)come(CHOSEN);
    d = accept(l, NULL, NULL);
    CHECK(d >= 0 && (fcntl(d, F_GETFL) & O_ASYNC) == 0);
    close(l);
    drain();
    ask(d, CHOSEN);
    CHECK(write(c, "a", 1) == 1);
    told(d, POLL_IN, POLLIN);
    CHECK(read(d, &b, 1) == 1 && write(d, "b", 1) == 1 && read(c, &b, 1) == 1);
    CHECK(!owed(CHOSEN));
    close(c);
    (void)come(CHOSEN);
    close(d);
    drain();

    at_loopback(u, &a);
    ask(u, CHOSEN);
    c = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(sendto(c, "d", 1, 0, (struct sockaddr *)&a, sizeof(a)) == 1);
    told(u, POLL_IN, POLLIN);
    close(c);
    close(u);
    held();
}

/** The part of the row `pty` that is the slave's, in a process that leads a
 * session of its own: 0, or the number of the check that failed. */
static int slave_part(const char *name, int go, int said)
{
    struct termios tio;
    int s, i;
    char buf[8];

    if (setsid() < 0 || (s = open(name, O_RDWR)) < 0 || ioctl(s, TIOCSCTTY, 0) < 0) {
        return 1;
    }
    if (tcgetattr(s, &tio) != 0 || (tio.c_lflag &= ~(tcflag_t)ECHO, tcsetattr(s, 0, &tio)) != 0) {
        return 2;
    }
    if (fcntl(s, F_GETOWN) != 0 || fcntl(s, F_SETFL, O_ASYNC | O_RDWR) != 0 ||
        fcntl(s, F_GETOWN) != -getpgrp()) {
        return 3;
    }
    for (i = 0; i < 3; i++) {
        if (write(s, "w", 1) != 1) {
            return 4;
        }
    }
    if (owed(SIGIO)) {
        return 5;
    }
    if (write(said, "s", 1) != 1 || read(go, buf, 1) != 1) {
        return 6;
    }
    (void)come(SIGIO);
    return read(s, buf, sizeof(buf)) == 3 ? 0 : 7;
}

/** The row `pty`. */
static void pty_row(void)
{
    int m = posix_openpt(O_RDWR | O_NOCTTY), go[2], said[2], status = -1;
    char *name, c, buf[8];
    pid_t child;

    row = "pty";
    CHECK(m >= 0 && grantpt(m) == 0 && unlockpt(m) == 0 && (name = ptsname(m)) != NULL);
    CHECK(pipe(go) == 0 && pipe(said) == 0);
    CHECK(fcntl(m, F_GETOWN) == 0 && fcntl(m, F_SETFL, O_ASYNC) == 0);
    CHECK(fcntl(m, F_GETOWN) == getpid());
    CHECK(fcntl(m, F_SETSIG, CHOSEN) == 0);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        int own[2];

        /* The parent has the pipe of `settle`, so the child makes its own. */
        CHECK(pipe(own) == 0);
        later[0] = own[0];
        later[1] = own[1];
        ask(later[0], LATER);
        _exit(slave_part(name, go[0], said[1]));
    }
    close(said[1]);
    if (read(said[0], &c, 1) != 1) {
        CHECK(waitpid(child, &status, 0) == child);
        printf("sigiomusl: pty: the slave's part ends with %#x\n", status);
        CHECK(status == 0);
    }
    told(m, POLL_IN, POLLIN);
    CHECK(read(m, buf, sizeof(buf)) == 3);
    CHECK(write(m, "ab\n", 3) == 3 && write(go[1], "g", 1) == 1);
    CHECK(waitpid(child, &status, 0) == child);
    if (status != 0) {
        printf("sigiomusl: pty: the slave's part ends with %#x\n", status);
    }
    CHECK(status == 0);
    close(m);
    held();
}

int main(void)
{
    static const char *const path[] = {"flag",  "pipe", "chosen", "close",
                                       "owner", "unix", "inet",   "pty"};
    static const int blocked[] = {SIGIO, SIGCHLD};
    cpu_set_t one;
    sigset_t set;
    unsigned i;

    setvbuf(stdout, NULL, _IONBF, 0);
    row = "start";
    report_begin(report_case(environ, "guest.default.sigiomusl"));
    for (i = 0; i < sizeof(path) / sizeof(path[0]); i++) {
        report_plan(path[i]);
    }
    CPU_ZERO(&one);
    CPU_SET(sched_getcpu(), &one);
    CHECK(sched_setaffinity(0, sizeof(one), &one) == 0);
    sigemptyset(&set);
    for (i = 0; i < sizeof(blocked) / sizeof(blocked[0]); i++) {
        sigaddset(&set, blocked[i]);
    }
    sigaddset(&set, CHOSEN);
    sigaddset(&set, LATER);
    CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
    flag_row();
    CHECK(pipe(later) == 0);
    ask(later[0], LATER);
    pipe_row();
    chosen_row();
    close_row();
    owner_row();
    unix_row();
    inet_row();
    pty_row();
    report_end();
    printf("SIGIOMUSL OK\n");
    return 0;
}
