/**
 * tcpfullmusl: check that a blocking send on a stream socket sends all it was
 * given, and which ends of it may cut its count short.
 *
 * Every row runs on a TCP connection over 127.0.0.1 and again on a pair of
 * local sockets, with a peer that is a process of its own:
 *
 *   whole    write, writev, send, sendto, sendmsg, sendfile and splice of 1 MiB
 *            to a peer that reads 16 KiB at a time with a pause after each
 *            64 KiB answer 1 MiB, and the peer reads those bytes in order
 *   signal   a signal in the middle of a write to a peer that reads nothing
 *            ends it with the bytes queued; with nothing queued it is EINTR
 *   limit    SO_SNDTIMEO does the same, with EAGAIN
 *   ended    the peer's end in the middle, a reset on TCP: the bytes queued,
 *            and the error only from the next write
 *   shut     a shutdown for sending by another thread: the bytes queued, with
 *            no SIGPIPE, and EPIPE from the next write
 *   nowait   O_NONBLOCK and MSG_DONTWAIT answer what fits, and then EAGAIN
 *   room     once poll, select or an edge-triggered epoll says that a slow
 *            reader's socket is writable, a write of 8 KiB without a wait is
 *            taken whole, and a sender that fills the socket and sleeps for
 *            the next room each time gets its 1 MiB across
 *   killed   SIGKILL ends a write to a peer that reads nothing
 *   second   two threads write 1 MiB each at once: both answer 1 MiB and the
 *            peer reads 2 MiB; the row says how often the two streams mixed,
 *            which they may do wherever a write waits for room
 *
 * It gives etude an assertion for each row, over both kinds of socket.
 *
 * With `-s SECONDS` it measures instead the speed of one TCP stream, written 16
 * KiB and 1 MiB at a time. It prints "TCPFULLMUSL OK" and exits 0 when every
 * row passes, else a line for each row that fails, and exits 1. On Linux it
 * passes as it stands: `cc -pthread tests/musl/tcpfullmusl.c`.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../probe_report.h"

#define WHOLE (1u << 20)  /* the bytes of a send */
#define MANY  (16u << 20) /* a send no kernel holds for a peer that reads nothing */
#define PIECE 16384u      /* the bytes of a read of the slow peer */
#define SMALL 8192u       /* a write of a relay after its poll, as socat's */
#define FILL  3000u       /* a write that fills the socket, so that one read frees less */

static unsigned char *data; /* WHOLE bytes, each a function of its offset */
static char *many;          /* MANY zeros */
static int failed;
static volatile sig_atomic_t pipes, alarms;

/** Count a SIGPIPE. */
static void on_pipe(int sig)
{
    (void)sig;
    pipes++;
}

/** Count a SIGALRM, which is caught without SA_RESTART. */
static void on_alarm(int sig)
{
    (void)sig;
    alarms++;
}

/** Report the row `what` on the kind of socket `kind`, passed if `ok`, with
 * what it saw: `got` and the errno `error`. */
static void row(const char *kind, const char *what, int ok, long got, int error)
{
    char line[160];

    snprintf(line, sizeof(line), "%s: %s: %ld, %s", kind, what, got,
             error ? strerror(error) : "no error");
    if (!ok) {
        failed = 1;
        report_miss(line);
    }
    printf("tcpfullmusl: %s: %s\n", ok ? "ok" : "FAIL", line);
    fflush(stdout);
}

/** The byte of a stream at the offset `at`. */
static unsigned char byte_at(size_t at)
{
    return (unsigned char)(at * 31u + (at >> 8) * 7u + (at >> 16));
}

/** Pause a reader for `ms` milliseconds, less than a second. */
static void rest(long ms)
{
    struct timespec t;

    t.tv_sec = 0;
    t.tv_nsec = ms * 1000000;
    nanosleep(&t, NULL); /* interval: a slow reader pauses so that a send to it waits for room */
}

/** Wait until bytes have come to `fd`: a write of more than the kernel holds
 * for this end is then under way and has sent some. */
static void begun(int fd)
{
    struct pollfd p;

    p.fd = fd;
    p.events = POLLIN;
    while (poll(&p, 1, -1) < 0 && errno == EINTR) {
    }
}

/** A connected pair in `fd`: over 127.0.0.1 with `tcp`, else local. */
static void connected(int tcp, int fd[2])
{
    struct sockaddr_in a;
    socklen_t len = sizeof(a);
    int l;

    if (!tcp) {
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd) != 0) {
            perror("tcpfullmusl: socketpair");
            exit(1);
        }
        return;
    }
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    l = socket(AF_INET, SOCK_STREAM, 0);
    fd[0] = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0 || fd[0] < 0 || bind(l, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(l, 1) != 0 ||
        getsockname(l, (struct sockaddr *)&a, &len) != 0 ||
        connect(fd[0], (struct sockaddr *)&a, sizeof(a)) != 0 ||
        (fd[1] = accept(l, NULL, NULL)) < 0) {
        perror("tcpfullmusl: connection");
        exit(1);
    }
    close(l);
}

/** Have a process read `fd[1]` to its end, slowly, and exit 0 when it read
 * `want` bytes, each the one `byte_at` gives; close that end here. */
static pid_t slow_reader(int fd[2], size_t want)
{
    static unsigned char buf[PIECE];
    pid_t pid = fork();
    size_t at = 0;
    ssize_t n, i;

    if (pid != 0) {
        close(fd[1]);
        return pid;
    }
    close(fd[0]);
    while ((n = read(fd[1], buf, sizeof(buf))) > 0) {
        for (i = 0; i < n; i++) {
            if (buf[i] != byte_at(at + (size_t)i)) {
                _exit(2);
            }
        }
        if ((at ^ (at + (size_t)n)) >> 16) {
            rest(2);
        }
        at += (size_t)n;
    }
    _exit(at == want ? 0 : 3);
}

/** The exit status of `pid`, or 1000 and the signal that ended it. */
static int ended(pid_t pid)
{
    int st = 0;

    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1000 + WTERMSIG(st);
}

enum { WRITE, WRITEV, SEND, SENDTO, SENDMSG, SENDFILE, SPLICE, CALLS };
static const char *calls[CALLS] = {"write",   "writev",   "send",  "sendto",
                                   "sendmsg", "sendfile", "splice"};

/** Send the WHOLE bytes of `data` on `s` by one `call`, whose answer it
 * returns. A splice moves what a pipe of 1 MiB holds. */
static ssize_t send_whole(int call, int s)
{
    struct iovec v[3];
    struct msghdr m;
    off_t at = 0;
    ssize_t n;
    int fd, p[2], error;

    v[0].iov_base = data;
    v[0].iov_len = 100000;
    v[1].iov_base = data + 100000;
    v[1].iov_len = 1;
    v[2].iov_base = data + 100001;
    v[2].iov_len = WHOLE - 100001;
    memset(&m, 0, sizeof(m));
    m.msg_iov = v;
    m.msg_iovlen = 3;
    switch (call) {
    case WRITE:
        return write(s, data, WHOLE);
    case WRITEV:
        return writev(s, v, 3);
    case SEND:
        return send(s, data, WHOLE, 0);
    case SENDTO:
        return sendto(s, data, WHOLE, MSG_NOSIGNAL, NULL, 0);
    case SENDMSG:
        return sendmsg(s, &m, 0);
    case SENDFILE:
        fd = memfd_create("tcpfullmusl", 0);
        if (fd < 0 || write(fd, data, WHOLE) != (ssize_t)WHOLE) {
            return -1;
        }
        n = sendfile(s, fd, &at, WHOLE);
        error = errno;
        close(fd);
        errno = error;
        return n;
    default:
        if (pipe(p) != 0 || fcntl(p[1], F_SETPIPE_SZ, (int)WHOLE) < 0 ||
            write(p[1], data, WHOLE) != (ssize_t)WHOLE) {
            return -1;
        }
        n = splice(p[0], NULL, s, NULL, WHOLE, 0);
        error = errno;
        close(p[0]);
        close(p[1]);
        errno = error;
        return n;
    }
}

/** The rows of `whole`. */
static void whole_rows(int tcp, const char *kind)
{
    int call, fd[2], error, st;
    pid_t pid;
    ssize_t n;

    for (call = 0; call < CALLS; call++) {
        connected(tcp, fd);
        pid = slow_reader(fd, WHOLE);
        errno = 0;
        n = send_whole(call, fd[0]);
        error = n < 0 ? errno : 0;
        close(fd[0]);
        st = ended(pid);
        row(kind, calls[call], n == (ssize_t)WHOLE && st == 0, (long)n, error);
    }
}

/** Set a timer that sends SIGALRM every `ms`, so that one that comes before the
 * call it should end is followed by another, or with 0 stop it. */
static void alarm_in(long ms)
{
    struct itimerval t;

    memset(&t, 0, sizeof(t));
    t.it_value.tv_sec = ms / 1000;
    t.it_value.tv_usec = ms % 1000 * 1000;
    t.it_interval = t.it_value;
    setitimer(ITIMER_REAL, &t, NULL);
}

/** Write MANY bytes at a time to `s` until a write answers an error, which it
 * returns with the first answer in `*first`. The peer reads nothing. */
static int write_out(int s, long alarm_ms, ssize_t *first)
{
    ssize_t n;
    int i, error;

    for (i = 0; i < 64; i++) {
        alarm_in(alarm_ms);
        n = write(s, many, MANY);
        error = errno;
        alarm_in(0);
        if (i == 0) {
            *first = n;
        }
        if (n < 0) {
            return error;
        }
    }
    return 0;
}

/** The rows `signal`. */
static void signal_rows(int tcp, const char *kind)
{
    int fd[2], error;
    ssize_t n = -1;

    connected(tcp, fd);
    alarms = 0;
    error = write_out(fd[0], 200, &n);
    row(kind, "signal, the first write", n > 0 && n < (ssize_t)MANY, (long)n, n < 0 ? error : 0);
    row(kind, "signal, with nothing queued", error == EINTR && alarms > 0, -1, error);
    close(fd[0]);
    close(fd[1]);
}

/** The rows `limit`. */
static void limit_rows(int tcp, const char *kind)
{
    struct timeval limit;
    struct timespec a, b;
    int fd[2], error;
    long ms;
    ssize_t n = -1;

    connected(tcp, fd);
    limit.tv_sec = 0;
    limit.tv_usec = 200000;
    setsockopt(fd[0], SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
    error = write_out(fd[0], 0, &n);
    row(kind, "limit, the first write", n > 0 && n < (ssize_t)MANY, (long)n, n < 0 ? error : 0);
    clock_gettime(CLOCK_MONOTONIC, &a);
    n = write(fd[0], data, WHOLE);
    error = n < 0 ? errno : 0;
    clock_gettime(CLOCK_MONOTONIC, &b);
    ms = (long)(b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
    row(kind, "limit, with nothing queued", n == -1 && error == EAGAIN && ms >= 190, ms, error);
    close(fd[0]);
    close(fd[1]);
}

/* What the thread `later` acts on: the peer's end, the end to act on, and
 * whether to reset it. */
static int later_peer, later_fd, later_reset;

/** Once the write is under way, reset the connection from the peer's end, or
 * shut it for sending from the writer's. */
static void *later(void *unused)
{
    struct linger hard;

    (void)unused;
    begun(later_peer);
    if (later_reset) {
        hard.l_onoff = 1;
        hard.l_linger = 0;
        setsockopt(later_fd, SOL_SOCKET, SO_LINGER, &hard, sizeof(hard));
        close(later_fd);
    } else {
        shutdown(later_fd, SHUT_WR);
    }
    return NULL;
}

/** The rows `ended`, with `reset`, or `shut`: a write of MANY bytes to a peer
 * that reads nothing, whose connection ends in the middle. */
static void cut_rows(int tcp, const char *kind, int reset)
{
    pthread_t t;
    int fd[2], error, want = reset && tcp ? ECONNRESET : EPIPE;
    ssize_t n;

    connected(tcp, fd);
    later_reset = reset;
    later_fd = fd[reset];
    later_peer = fd[1];
    pipes = 0;
    pthread_create(&t, NULL, later, NULL);
    n = write(fd[0], many, MANY);
    error = n < 0 ? errno : 0;
    pthread_join(t, NULL);
    row(kind, reset ? "ended, the write" : "shut, the write",
        n > 0 && n < (ssize_t)MANY && pipes == 0, (long)n, error);
    n = write(fd[0], many, 1);
    error = n < 0 ? errno : 0;
    row(kind, reset ? "ended, the next" : "shut, the next",
        n == -1 && error == want && pipes == (want == EPIPE), (long)n, error);
    close(fd[0]);
    if (!reset) {
        close(fd[1]);
    }
}

/** The rows `ended`. */
static void ended_rows(int tcp, const char *kind)
{
    cut_rows(tcp, kind, 1);
}

/** The rows `shut`. */
static void shut_rows(int tcp, const char *kind)
{
    cut_rows(tcp, kind, 0);
}

/** The rows `nowait`. */
static void nowait_rows(int tcp, const char *kind)
{
    int fd[2], i, error;
    ssize_t n, first;

    for (i = 0; i < 2; i++) {
        connected(tcp, fd);
        if (i == 0) {
            fcntl(fd[0], F_SETFL, O_NONBLOCK);
        }
        first = send(fd[0], many, MANY, i == 0 ? 0 : MSG_DONTWAIT);
        error = first < 0 ? errno : 0;
        row(kind, i == 0 ? "nowait, O_NONBLOCK" : "nowait, MSG_DONTWAIT",
            first > 0 && first < (ssize_t)MANY, (long)first, error);
        do {
            n = send(fd[0], many, MANY, i == 0 ? 0 : MSG_DONTWAIT);
        } while (n > 0);
        row(kind, "nowait, once full", n == -1 && errno == EAGAIN, (long)n, errno);
        close(fd[0]);
        close(fd[1]);
    }
}

/** Sleep until `s` is writable by `poll`, `select` or the edge-triggered set
 * `ep` that watches it, as `way` is 0, 1 or 2; 0, or -1 on an error. */
static int await_room(int way, int s, int ep)
{
    struct epoll_event got;
    struct pollfd p;
    fd_set out;

    if (way == 0) {
        p.fd = s;
        p.events = POLLOUT;
        return poll(&p, 1, -1) == 1 ? 0 : -1;
    }
    if (way == 1) {
        FD_ZERO(&out);
        FD_SET(s, &out);
        return select(s + 1, NULL, &out, NULL, NULL) == 1 ? 0 : -1;
    }
    return epoll_wait(ep, &got, 1, -1) == 1 ? 0 : -1;
}

/** The rows `room`. */
static void room_rows(int tcp, const char *kind)
{
    static const char *ways[] = {"room, poll", "room, select", "room, epoll"};
    int way;

    for (way = 0; way < 3; way++) {
        struct epoll_event ev;
        size_t at = 0;
        long cut = 0;
        int fd[2], ep = epoll_create1(0), st;
        pid_t pid;

        connected(tcp, fd);
        fcntl(fd[0], F_SETFL, O_NONBLOCK);
        pid = slow_reader(fd, WHOLE);
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLOUT | EPOLLET;
        epoll_ctl(ep, EPOLL_CTL_ADD, fd[0], &ev);
        while (at < WHOLE && await_room(way, fd[0], ep) == 0) {
            size_t want = WHOLE - at < SMALL ? WHOLE - at : SMALL;
            ssize_t n = send(fd[0], data + at, want, MSG_NOSIGNAL);

            cut += n != (ssize_t)want;
            while (n > 0) {
                at += (size_t)n;
                n = send(fd[0], data + at, WHOLE - at < FILL ? WHOLE - at : FILL, MSG_NOSIGNAL);
            }
            if (n < 0 && errno != EAGAIN) {
                break;
            }
        }
        close(ep);
        close(fd[0]);
        st = ended(pid);
        row(kind, ways[way], at == WHOLE && cut == 0 && st == 0, cut, 0);
    }
}

/** The row `killed`. */
static void killed_row(int tcp, const char *kind)
{
    int fd[2], st;
    pid_t pid;

    connected(tcp, fd);
    pid = fork();
    if (pid == 0) {
        for (;;) {
            if (write(fd[0], many, MANY) < 0) {
                _exit(1);
            }
        }
    }
    begun(fd[1]);
    kill(pid, SIGKILL);
    st = ended(pid);
    row(kind, "killed", st == 1000 + SIGKILL, st, 0);
    close(fd[0]);
    close(fd[1]);
}

/* A writer of `second_row`: its socket, its byte and what its write
 * answered. */
struct writer {
    int fd;
    int byte;
    ssize_t got;
};

/** Write WHOLE bytes of the writer's value in one call; without the memory for
 * them, -1. */
static void *write_same(void *arg)
{
    struct writer *w = arg;
    char *mine = malloc(WHOLE);

    if (!mine) {
        w->got = -1;
        return NULL;
    }
    memset(mine, w->byte, WHOLE);
    w->got = write(w->fd, mine, WHOLE);
    free(mine);
    return NULL;
}

/** The row `second`: the reader exits with the changes from one writer's bytes
 * to the other's, at most 200, or 255 when it did not read all of both. */
static void second_row(int tcp, const char *kind)
{
    static unsigned char buf[PIECE];
    struct writer w[2];
    pthread_t t[2];
    int fd[2], i, st, turns = 0, last = -1;
    size_t count[2] = {0, 0};
    ssize_t n, k;
    pid_t pid;

    connected(tcp, fd);
    pid = fork();
    if (pid == 0) {
        close(fd[0]);
        while ((n = read(fd[1], buf, sizeof(buf))) > 0) {
            for (k = 0; k < n; k++) {
                turns += last >= 0 && buf[k] != last;
                last = buf[k];
                count[last & 1]++;
            }
            rest(1);
        }
        _exit(count[0] != WHOLE || count[1] != WHOLE ? 255 : turns > 200 ? 200 : turns);
    }
    close(fd[1]);
    for (i = 0; i < 2; i++) {
        w[i].fd = fd[0];
        w[i].byte = i;
        pthread_create(&t[i], NULL, write_same, &w[i]);
    }
    for (i = 0; i < 2; i++) {
        pthread_join(t[i], NULL);
    }
    close(fd[0]);
    st = ended(pid);
    row(kind, "second, the turns of the two",
        w[0].got == (ssize_t)WHOLE && w[1].got == (ssize_t)WHOLE && st < 255, st, 0);
}

/** The speed of one TCP stream for `seconds`, `size` bytes a write, in MB/s. */
static void speed(int seconds, size_t size)
{
    static char buf[1 << 18];
    struct timespec a, b;
    double sent = 0, took;
    int fd[2];
    pid_t pid;
    ssize_t n;

    connected(1, fd);
    pid = fork();
    if (pid == 0) {
        close(fd[0]);
        while (read(fd[1], buf, sizeof(buf)) > 0) {
        }
        _exit(0);
    }
    close(fd[1]);
    clock_gettime(CLOCK_MONOTONIC, &a);
    do {
        n = write(fd[0], data, size);
        sent += n > 0 ? (double)n : 0;
        clock_gettime(CLOCK_MONOTONIC, &b);
        took = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
    } while (n > 0 && took < seconds);
    close(fd[0]);
    ended(pid);
    printf("tcpfullmusl: speed: %lu KiB a write: %.1f MB/s\n", (unsigned long)(size >> 10),
           sent / took / 1e6);
    fflush(stdout);
}

/* The rows, each with its assertion. */
static const struct {
    const char *id;
    void (*run)(int tcp, const char *kind);
} parts[] = {{"whole", whole_rows}, {"signal", signal_rows}, {"limit", limit_rows},
             {"ended", ended_rows}, {"shut", shut_rows},     {"nowait", nowait_rows},
             {"room", room_rows},   {"killed", killed_row},  {"second", second_row}};

int main(int argc, char **argv)
{
    struct sigaction s;
    size_t i;

    many = mmap(NULL, MANY, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    data = malloc(WHOLE);
    if (many == MAP_FAILED || !data) {
        printf("TCPFULLMUSL FAIL: no memory\n");
        return 1;
    }
    for (i = 0; i < WHOLE; i++) {
        data[i] = byte_at(i);
    }
    if (argc == 3 && strcmp(argv[1], "-s") == 0) {
        for (i = 0; i < 3; i++) {
            speed(atoi(argv[2]), 16384);
            speed(atoi(argv[2]), WHOLE);
        }
        return 0;
    }
    memset(&s, 0, sizeof(s));
    s.sa_handler = on_pipe;
    sigaction(SIGPIPE, &s, NULL);
    s.sa_handler = on_alarm;
    sigaction(SIGALRM, &s, NULL);
    report_begin(report_case(environ, "guest.default.tcpfullmusl"));
    for (i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        report_part(parts[i].id);
        parts[i].run(1, "TCP");
        parts[i].run(0, "local");
    }
    report_finish();
    printf("TCPFULLMUSL %s\n", failed ? "FAIL" : "OK");
    return failed;
}
