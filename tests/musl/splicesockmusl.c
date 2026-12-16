/**
 * splicesockmusl: check splice(2) from a socket into a pipe, and from a pipe
 * into a socket.
 *
 * A stream socket, of AF_UNIX and of TCP on the loopback, gives what it has
 * queued, no more than was asked for and no more than the pipe has room
 * for, and what did not fit stays in the socket: 300000 bytes sent in pieces
 * of odd sizes arrive once each and in order through a pipe of 64 KiB. A
 * message socket gives one message, cut to the length. The end of input is
 * 0. A full pipe is EAGAIN with SPLICE_F_NONBLOCK and takes nothing from the
 * socket; an empty socket is EAGAIN with O_NONBLOCK, and with
 * SPLICE_F_NONBLOCK on an AF_UNIX stream. A signal ends the wait for a
 * socket's bytes, and the wait for a pipe's room, with EINTR, and neither
 * takes a byte. An offset for the socket is EINVAL, as are a socket at each
 * end. From a pipe, a socket that is full takes part, the rest stays in the
 * pipe, and a peer that has closed is EPIPE. A descriptor closed and opened
 * again on another file while a splice waits on it changes nothing for that
 * splice.
 *
 * The program prints `SPLICESOCKMUSL OK` and exits 0 on success, and prints
 * `SPLICESOCKMUSL FAIL (detail)` and exits 1 otherwise. It writes etude's
 * report records (probe_report.h) for the case ETUDE_CASE names, an
 * assertion for each check, as `assertion_id` lists them; a failed check
 * fails its assertion and leaves those after it not run.
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

/* The assertions, in the order the checks report them. */
static const char *const assertion_id[] = {
    "stream-partial", "message",     "end",        "nonblock",       "interrupted",
    "refusals",       "unix-stream", "tcp-stream", "pipe-to-socket", "descriptor-reuse"};

static unsigned int reported;

/** Report that the next assertion held. */
static void held(void)
{
    report_pass(assertion_id[reported++]);
}

/** Report one failed check with errno, leave the rest not run, and return
 * 1, the failure status. */
static int fail(const char *what)
{
    char why[160];

    snprintf(why, sizeof(why), "%s: errno %d", what, errno);
    printf("SPLICESOCKMUSL FAIL (%s)\n", why);
    report_fail(assertion_id[reported++], why);
    while (reported < sizeof(assertion_id) / sizeof(assertion_id[0])) {
        report_notrun(assertion_id[reported++], "an earlier check failed");
    }
    report_end();
    return 1;
}

/** Whether `rc` is a call that failed with `want`. */
static int refused(ssize_t rc, int want)
{
    return rc == -1 && errno == want;
}

/** Read `n` bytes of `fd` and compare them with `want`: 1 when they are
 * those and one read gave them. */
static int reads(int fd, const char *want, size_t n)
{
    char got[64];

    return read(fd, got, sizeof(got)) == (ssize_t)n && memcmp(got, want, n) == 0;
}

/** A connected pair of TCP sockets on the loopback in `sv`: 0 or -1. */
static int tcp_pair(int sv[2])
{
    struct sockaddr_in at;
    socklen_t len = sizeof(at);
    int l = socket(AF_INET, SOCK_STREAM, 0);

    memset(&at, 0, sizeof(at));
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sv[0] = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0 || sv[0] < 0 || bind(l, (struct sockaddr *)&at, sizeof(at)) != 0 ||
        listen(l, 1) != 0 || getsockname(l, (struct sockaddr *)&at, &len) != 0 ||
        connect(sv[0], (struct sockaddr *)&at, sizeof(at)) != 0) {
        return -1;
    }
    sv[1] = accept(l, NULL, NULL);
    close(l);
    return sv[1] < 0 ? -1 : 0;
}

/** The byte at `i` of the streams of `stream`. */
static char pattern(size_t i)
{
    return (char)(i * 31 + i / 251);
}

/* The bytes of `stream`, and its pieces' sizes. */
#define STREAM_BYTES 300000
static const size_t pieces[] = {1, 4096, 777, 9001, 65000, 33};

/** Send STREAM_BYTES bytes of the pattern to `fd` in pieces and close it. */
static void send_stream(int fd)
{
    static char out[65000];
    size_t at = 0, k = 0, i;

    while (at < STREAM_BYTES) {
        size_t n = pieces[k++ % (sizeof(pieces) / sizeof(pieces[0]))];

        if (n > STREAM_BYTES - at) {
            n = STREAM_BYTES - at;
        }
        for (i = 0; i < n; i++) {
            out[i] = pattern(at + i);
        }
        for (i = 0; i < n;) {
            ssize_t w = write(fd, out + i, n - i);

            if (w <= 0) {
                _exit(1);
            }
            i += (size_t)w;
        }
        at += n;
    }
    _exit(0);
}

/** Splice a stream from a child through a pipe, the socket pair being `sv`:
 * 0 when every byte came once and in order and then the end of input. */
static int stream(int sv[2])
{
    static char got[16384];
    size_t at = 0;
    int p[2], status;
    pid_t pid;

    if (pipe(p) != 0) {
        return -1;
    }
    pid = fork();
    if (pid == 0) {
        close(sv[1]);
        send_stream(sv[0]);
    }
    close(sv[0]);
    for (;;) {
        ssize_t n = splice(sv[1], NULL, p[1], NULL, 1 << 20, at % 2 ? SPLICE_F_MOVE : 0);

        if (n == 0) {
            break;
        }
        if (n < 0 || n > 65536) {
            return -1;
        }
        while (n > 0) {
            ssize_t r = read(p[0], got, sizeof(got)), i;

            if (r <= 0 || r > n) {
                return -1;
            }
            for (i = 0; i < r; i++) {
                if (got[i] != pattern(at + (size_t)i)) {
                    printf("splicesockmusl: byte %lu differs\n", (unsigned long)(at + (size_t)i));
                    return -1;
                }
            }
            at += (size_t)r;
            n -= r;
        }
    }
    close(p[0]);
    close(p[1]);
    close(sv[1]);
    if (waitpid(pid, &status, 0) != pid || status != 0) {
        return -1;
    }
    return at == STREAM_BYTES ? 0 : -1;
}

/** The handler of the signal that ends a wait. */
static void on_alarm(int sig)
{
    (void)sig;
}

/** Send SIGALRM every 50 ms, from now, or with `on` 0 no more: every time,
 * so that one that comes before the wait begins is followed by another. */
static void alarms(int on)
{
    struct itimerval it;

    memset(&it, 0, sizeof(it));
    it.it_value.tv_usec = it.it_interval.tv_usec = on ? 50000 : 0;
    setitimer(ITIMER_REAL, &it, NULL);
}

/** Fill the pipe of the write end `fd`: the bytes it took. */
static size_t fill(int fd)
{
    static char full[4096];
    size_t n = 0;

    fcntl(fd, F_SETFL, O_NONBLOCK);
    while (write(fd, full, sizeof(full)) == sizeof(full)) {
        n += sizeof(full);
    }
    fcntl(fd, F_SETFL, 0);
    return n;
}

/* The descriptors of `calls`: a stream's and a datagram pair of sockets, a
 * pipe and one that `no_wait` fills. */
static int stream_fd[2], message_fd[2], pipe_fd[2], full_fd[2];

/** The checks on what one call moves. */
static int moves(void)
{
    if (write(stream_fd[0], "0123456789", 10) != 10 ||
        splice(stream_fd[1], NULL, pipe_fd[1], NULL, 4, 0) != 4 || !reads(pipe_fd[0], "0123", 4) ||
        write(stream_fd[0], "ab", 2) != 2 ||
        splice(stream_fd[1], NULL, pipe_fd[1], NULL, 4096, 0) != 8 ||
        !reads(pipe_fd[0], "456789ab", 8)) {
        return fail("part of a stream");
    }
    held();
    if (write(message_fd[0], "first-long", 10) != 10 || write(message_fd[0], "second", 6) != 6 ||
        splice(message_fd[1], NULL, pipe_fd[1], NULL, 5, 0) != 5 ||
        !reads(pipe_fd[0], "first", 5) ||
        splice(message_fd[1], NULL, pipe_fd[1], NULL, 4096, 0) != 6 ||
        !reads(pipe_fd[0], "second", 6)) {
        return fail("one message a call");
    }
    held();
    if (write(stream_fd[0], "z", 1) != 1 || shutdown(stream_fd[0], SHUT_WR) != 0 ||
        splice(stream_fd[1], NULL, pipe_fd[1], NULL, 16, 0) != 1 || !reads(pipe_fd[0], "z", 1) ||
        splice(stream_fd[1], NULL, pipe_fd[1], NULL, 16, 0) != 0) {
        return fail("the end of input");
    }
    held();
    return 0;
}

/** The checks on a call that does not wait, with a new stream pair. */
static int no_wait(void)
{
    char got[64];

    close(stream_fd[0]);
    close(stream_fd[1]);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, stream_fd) != 0 ||
        !refused(splice(stream_fd[1], NULL, pipe_fd[1], NULL, 16, SPLICE_F_NONBLOCK), EAGAIN) ||
        fcntl(stream_fd[1], F_SETFL, O_NONBLOCK) != 0 ||
        fcntl(message_fd[1], F_SETFL, O_NONBLOCK) != 0 ||
        !refused(splice(stream_fd[1], NULL, pipe_fd[1], NULL, 16, 0), EAGAIN) ||
        !refused(splice(message_fd[1], NULL, pipe_fd[1], NULL, 16, 0), EAGAIN) ||
        fcntl(stream_fd[1], F_SETFL, 0) != 0) {
        return fail("an empty socket that is not waited on");
    }
    if (fill(full_fd[1]) != 65536 || write(stream_fd[0], "kept", 4) != 4 ||
        !refused(splice(stream_fd[1], NULL, full_fd[1], NULL, 16, SPLICE_F_NONBLOCK), EAGAIN) ||
        recv(stream_fd[1], got, sizeof(got), MSG_PEEK) != 4) {
        return fail("a full pipe that is not waited on");
    }
    held();
    return 0;
}

/** The checks on a wait that a signal ends, with the stream of `no_wait`,
 * which holds four bytes, and its full pipe. */
static int interrupted(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm;
    sigaction(SIGALRM, &sa, NULL);
    alarms(1);
    if (!refused(splice(stream_fd[1], NULL, full_fd[1], NULL, 16, 0), EINTR)) {
        return fail("a signal in the wait for room");
    }
    alarms(0);
    if (!reads(stream_fd[1], "kept", 4)) {
        return fail("the bytes of a splice a signal ended");
    }
    alarms(1);
    if (!refused(splice(stream_fd[1], NULL, pipe_fd[1], NULL, 16, 0), EINTR)) {
        return fail("a signal in the wait for bytes");
    }
    alarms(0);
    held();
    return 0;
}

/** The refusals, and the end of the descriptors. */
static int refusals(void)
{
    off_t at = 0;

    if (write(stream_fd[0], "x", 1) != 1 ||
        !refused(splice(stream_fd[1], &at, pipe_fd[1], NULL, 1, 0), EINVAL) ||
        !refused(splice(stream_fd[1], (off_t *)(uintptr_t)8, pipe_fd[1], NULL, 1, 0), EFAULT) ||
        !refused(splice(stream_fd[1], NULL, message_fd[0], NULL, 1, 0), EINVAL) ||
        !reads(stream_fd[1], "x", 1)) {
        return fail("the refusals");
    }
    held();
    close(stream_fd[0]);
    close(stream_fd[1]);
    close(message_fd[0]);
    close(message_fd[1]);
    close(pipe_fd[0]);
    close(pipe_fd[1]);
    close(full_fd[0]);
    close(full_fd[1]);
    return 0;
}

/** The checks on what one call moves, when it waits and what ends it. */
static int calls(void)
{
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, stream_fd) != 0 ||
        socketpair(AF_UNIX, SOCK_DGRAM, 0, message_fd) || pipe(pipe_fd) != 0 ||
        pipe(full_fd) != 0) {
        return fail("the descriptors");
    }
    return moves() || no_wait() || interrupted() || refusals();
}

/** Verify all `total` pattern bytes delivered to `fd`, followed by EOF. */
static int received_pattern(int fd, size_t total)
{
    char buf[4096];
    size_t at = 0, i;
    ssize_t n;

    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        if ((size_t)n > total - at) {
            return 0;
        }
        for (i = 0; i < (size_t)n; i++) {
            if (buf[i] != pattern(at + i)) {
                return 0;
            }
        }
        at += (size_t)n;
    }
    return n == 0 && at == total;
}

/** The checks of a splice from a pipe into a socket. */
static int into_socket(void)
{
    char sent[4096], buf[4096];
    int sv[2], p[2];
    ssize_t n, moved, left;
    size_t taken = 0, i;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 || pipe(p) != 0 ||
        fcntl(sv[0], F_SETFL, O_NONBLOCK) != 0) {
        return fail("the descriptors");
    }
    do {
        for (i = 0; i < sizeof(sent); i++) {
            sent[i] = pattern(taken + i);
        }
        if (write(p[1], sent, sizeof(sent)) != (ssize_t)sizeof(sent)) {
            return fail("the write of the pipe");
        }
        n = splice(p[0], NULL, sv[0], NULL, sizeof(sent), 0);
        if (n > 0) {
            taken += (size_t)n;
        }
    } while (n == (ssize_t)sizeof(sent));
    if (!refused(n, EAGAIN) && (n <= 0 || n >= (ssize_t)sizeof(sent))) {
        return fail("what a full socket returned");
    }
    moved = n > 0 ? n : 0;
    left = (ssize_t)sizeof(sent) - moved;
    if (taken == 0 || fcntl(p[0], F_SETFL, O_NONBLOCK) != 0 ||
        read(p[0], buf, sizeof(buf)) != left || memcmp(buf, sent + moved, (size_t)left) != 0 ||
        shutdown(sv[0], SHUT_WR) != 0 || !received_pattern(sv[1], taken)) {
        return fail("what a full socket took and left in the pipe");
    }
    close(sv[0]);
    close(sv[1]);
    signal(SIGPIPE, SIG_IGN);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 || close(sv[1]) != 0 ||
        write(p[1], "gone", 4) != 4 || !refused(splice(p[0], NULL, sv[0], NULL, 4, 0), EPIPE) ||
        !reads(p[0], "gone", 4)) {
        return fail("a socket whose peer closed");
    }
    close(sv[0]);
    close(p[0]);
    close(p[1]);
    held();
    return 0;
}

/* The descriptors of `reuse` and what its thread's splice returned. */
struct reuse {
    int from;
    int to;
    volatile pid_t tid;
    ssize_t moved;
};

/** The thread of `reuse`: one splice that waits for the socket's bytes. */
static void *reuse_splice(void *arg)
{
    struct reuse *r = arg;

    r->tid = (pid_t)syscall(SYS_gettid);
    r->moved = splice(r->from, NULL, r->to, NULL, 16, 0);
    return NULL;
}

/** Wait until the thread `r` is asleep in its splice, as its file `syscall`
 * shows: 0, or -1 when that cannot be read. */
static int reuse_waits(const struct reuse *r)
{
    char path[64], text[64];
    ssize_t n;
    int fd;

    do {
        sched_yield();
        if (r->tid == 0) {
            text[0] = 'r';
            continue;
        }
        snprintf(path, sizeof(path), "/proc/self/task/%d/syscall", (int)r->tid);
        fd = open(path, O_RDONLY);
        n = read(fd, text, sizeof(text) - 1);
        close(fd);
        if (n <= 0) {
            return -1;
        }
        text[n] = '\0';
    } while (text[0] == 'r' || atol(text) != SYS_splice);
    return 0;
}

/** Close the descriptors a splice waits with and open others on their
 * numbers; the splice goes on with the ones it was given. */
static int reuse(void)
{
    int sv[2], other[2], p[2], q[2], keep;
    struct reuse r;
    pthread_t t;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 || pipe(p) != 0 || pipe(q) != 0 ||
        socketpair(AF_UNIX, SOCK_STREAM, 0, other) != 0) {
        return fail("the descriptors");
    }
    keep = dup(p[1]);
    r.from = sv[1];
    r.to = p[1];
    r.tid = 0;
    r.moved = -1;
    if (pthread_create(&t, NULL, reuse_splice, &r) != 0) {
        return fail("the thread");
    }
    if (reuse_waits(&r) != 0) {
        return fail("the thread's wait");
    }
    if (dup2(other[1], sv[1]) != sv[1] || dup2(q[1], p[1]) != p[1] ||
        write(other[0], "wrong", 5) != 5 || write(sv[0], "right", 5) != 5 ||
        pthread_join(t, NULL) != 0 || r.moved != 5 || !reads(p[0], "right", 5)) {
        return fail("a splice whose descriptors were replaced");
    }
    if (splice(sv[1], NULL, p[1], NULL, 16, 0) != 5 || !reads(q[0], "wrong", 5)) {
        return fail("a splice of the replacements");
    }
    close(keep);
    held();
    return 0;
}

int main(int argc, char **argv)
{
    unsigned int i;
    int sv[2];

    probe_args(argc, argv);
    report_begin(report_case(environ, "guest.default.splicesockmusl"));
    for (i = 0; i < sizeof(assertion_id) / sizeof(assertion_id[0]); i++) {
        report_plan(assertion_id[i]);
    }
    if (calls()) {
        return 1;
    }
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 || stream(sv) != 0) {
        return fail("an AF_UNIX stream through a pipe");
    }
    held();
    if (tcp_pair(sv) != 0 || stream(sv) != 0) {
        return fail("a TCP stream through a pipe");
    }
    held();
    if (into_socket() || reuse()) {
        return 1;
    }
    report_end();
    printf("SPLICESOCKMUSL OK\n");
    return 0;
}
