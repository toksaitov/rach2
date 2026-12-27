/**
 * listenfullmusl: check what a TCP listener does with the connections it has no
 * room for, as Linux's does, and that its queue is as long as listen said.
 *
 * Every row runs over 127.0.0.1:
 *
 *   length   a listener with a backlog of 40 queues 41 connections at once
 *   again    a second listen gives a listener's queue another backlog
 *   full     with the queue full a connect is not refused: it waits, and is
 *            made once accept has taken a connection
 *   last     a handshake whose last ACK finds the queue full, which the client
 *            takes for made, ends once there is room, with the bytes the client
 *            sent meanwhile
 *   counts   ListenOverflows and ListenDrops of /proc/net/netstat count both
 *   bound    net/core/somaxconn bounds what listen asks for
 *   abort    with net/ipv4/tcp_abort_on_overflow at 1 such a last ACK is
 *            answered with a reset
 *   files    the two files take their ends and refuse what is past them
 *
 * `last` keeps a handshake half open with a socket filter that drops what the
 * client receives, fills the queue by a smaller backlog, and lets the filter
 * go. The last three write files under /proc/sys and are not run without the
 * privilege; each file is put back on every way out. Each row is the assertion
 * of its name in the report of guest.default.listenfullmusl (probe_report.h).
 * The program prints "LISTENFULLMUSL OK" and exits 0 when every row passes,
 * else a line for each check that fails, and exits 1. On Linux it passes as it
 * stands: `cc tests/musl/listenfullmusl.c`.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../probe_report.h"

#define SOMAXCONN_FILE "/proc/sys/net/core/somaxconn"
#define ABORT_FILE     "/proc/sys/net/ipv4/tcp_abort_on_overflow"
#define NETSTAT        "/proc/net/netstat"

#define LONG_QUEUE 40    /* the backlog of `length` */
#define SHORT_MS   300   /* a connect that is refused is so by then */
#define LONG_MS    20000 /* the SYN and the SYN-ACK are sent again well before */

static const char *files[2] = {SOMAXCONN_FILE, ABORT_FILE};
static char kept[2][32]; /* what each said at first */
static int failed;

/** Print the check `what` of the row that runs, passed if `ok`, with what it
 * saw, `got`; a failure is the row's in the report. */
static void row(const char *what, int ok, long got)
{
    char line[160];

    snprintf(line, sizeof(line), "%s: %ld", what, got);
    if (!ok) {
        failed = 1;
        report_miss(line);
    }
    printf("listenfullmusl: %s: %s\n", ok ? "ok" : "FAIL", line);
    fflush(stdout);
}

/** End the report and the program for the call `what`, which no row is about,
 * as a failure of the row that runs. */
static void broken(const char *what)
{
    row(what, 0, errno);
    report_finish();
    exit(1);
}

/** Read the file `path` into `text` of `size` bytes, a string. Returns its
 * length, or -1. */
static int file_read(const char *path, char *text, size_t size)
{
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, text, size - 1);

    if (fd >= 0) {
        close(fd);
    }
    text[n < 0 ? 0 : n] = '\0';
    return (int)n;
}

/** Write `text` to the file `path` in one call: 0 or the errno. */
static int file_write(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY), error = 0;

    if (fd < 0) {
        return errno;
    }
    if (write(fd, text, strlen(text)) < 0) {
        error = errno;
    }
    close(fd);
    return error;
}

/** Put both files of /proc/sys back as they were, on the way out. */
static void put_back(void)
{
    int i;

    for (i = 0; i < 2; i++) {
        if (kept[i][0]) {
            (void)file_write(files[i], kept[i]);
        }
    }
}

/** The TcpExt counter `name`, or -1 when the file has none. */
static long counter(const char *name)
{
    static char text[16384];
    char *names, *values, *n, *v, *ns, *vs;

    if (file_read(NETSTAT, text, sizeof(text)) <= 0) {
        return -1;
    }
    names = text;
    values = strchr(text, '\n');
    if (!values) {
        return -1;
    }
    *values++ = '\0';
    v = strchr(values, '\n');
    if (v) {
        *v = '\0';
    }
    n = strtok_r(names, " ", &ns);
    v = strtok_r(values, " ", &vs);
    while (n && v) {
        if (strcmp(n, name) == 0) {
            return atol(v);
        }
        n = strtok_r(NULL, " ", &ns);
        v = strtok_r(NULL, " ", &vs);
    }
    return -1;
}

/** A listener of 127.0.0.1 with the backlog `backlog`, its address in `*at`. */
static int listener(int backlog, struct sockaddr_in *at)
{
    socklen_t len = sizeof(*at);
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    memset(at, 0, sizeof(*at));
    at->sin_family = AF_INET;
    at->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || bind(fd, (struct sockaddr *)at, sizeof(*at)) != 0 || listen(fd, backlog) != 0 ||
        getsockname(fd, (struct sockaddr *)at, &len) != 0) {
        broken("a listener");
    }
    return fd;
}

/** A nonblocking stream socket on its way to `at`; with `deaf` it takes nothing
 * it is sent until `hear`. */
static int client(const struct sockaddr_in *at, int deaf)
{
    struct sock_filter drop = BPF_STMT(BPF_RET | BPF_K, 0);
    struct sock_fprog program = {1, &drop};
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);

    if (fd < 0 ||
        (deaf && setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &program, sizeof(program)) != 0) ||
        (connect(fd, (const struct sockaddr *)at, sizeof(*at)) != 0 && errno != EINPROGRESS)) {
        broken("a client");
    }
    return fd;
}

/** Let the client `fd` of `client` take what it is sent. */
static void hear(int fd)
{
    int none = 0;

    if (setsockopt(fd, SOL_SOCKET, SO_DETACH_FILTER, &none, sizeof(none)) != 0) {
        broken("SO_DETACH_FILTER");
    }
}

/** How the connect of `fd` stands after at most `ms`: 0 once made, the errno
 * that failed it, or EINPROGRESS. */
static int made(int fd, int ms)
{
    struct pollfd p = {fd, POLLOUT, 0};
    socklen_t len = sizeof(int);
    int error = 0;

    if (poll(&p, 1, ms) == 0) {
        return EINPROGRESS;
    }
    return getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) != 0 ? errno : error;
}

/** Take a connection off the listener `fd`, waiting `ms` at most, or -1. */
static int taken(int fd, int ms)
{
    struct pollfd p = {fd, POLLIN, 0};

    return poll(&p, 1, ms) == 1 ? accept(fd, NULL, NULL) : -1;
}

/** The connections the listener `fd` has queued, and its backlog in `*most`. */
static int queued(int fd, int *most)
{
    struct tcp_info info;
    socklen_t len = sizeof(info);

    memset(&info, 0, sizeof(info));
    if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &len) != 0) {
        broken("TCP_INFO");
    }
    *most = (int)info.tcpi_sacked;
    return (int)info.tcpi_unacked;
}

/** `length`: one connection more than the backlog is made with no accept. */
static void row_length(void)
{
    struct sockaddr_in at;
    int fd = listener(LONG_QUEUE, &at), conn[LONG_QUEUE + 1];
    int i, n = 0, most, has;

    for (i = 0; i <= LONG_QUEUE; i++) {
        conn[i] = client(&at, 0);
        n += made(conn[i], SHORT_MS) == 0;
    }
    row("a backlog of 40 lets 41 connections be made with no accept", n == LONG_QUEUE + 1, n);
    has = queued(fd, &most);
    row("TCP_INFO gives the connections queued", has == LONG_QUEUE + 1, has);
    row("TCP_INFO gives the backlog", most == LONG_QUEUE, most);
    for (i = 0; i <= LONG_QUEUE; i++) {
        close(conn[i]);
    }
    close(fd);
}

/** `again`: listen on a listener sets its backlog and nothing else. */
static void row_again(void)
{
    struct sockaddr_in at;
    int fd = listener(1, &at), conn[4], i, n = 0, most, rc = listen(fd, 3);

    row("a second listen is taken", rc == 0, rc == 0 ? 0 : errno);
    (void)queued(fd, &most);
    row("a second listen sets the backlog", most == 3, most);
    for (i = 0; i < 4; i++) {
        conn[i] = client(&at, 0);
        n += made(conn[i], SHORT_MS) == 0;
    }
    row("four connections are made at the backlog of 3 it set", n == 4, n);
    for (i = 0; i < 4; i++) {
        close(conn[i]);
    }
    close(fd);
}

/** `full`: a connect to a full queue waits and is made after an accept. */
static void row_full(void)
{
    struct sockaddr_in at;
    int fd = listener(1, &at), conn[2], late, server, error;

    conn[0] = client(&at, 0);
    conn[1] = client(&at, 0);
    row("a backlog of 1 lets two connections be made",
        made(conn[0], SHORT_MS) == 0 && made(conn[1], SHORT_MS) == 0, 2);
    late = client(&at, 0);
    error = made(late, SHORT_MS);
    row("a connect to a full queue waits", error == EINPROGRESS, error);
    server = taken(fd, 0);
    error = made(late, LONG_MS);
    row("it is made once accept has taken one", server >= 0 && error == 0, error);
    close(server);
    close(late);
    close(conn[0]);
    close(conn[1]);
    close(fd);
}

/**
 * A handshake whose last ACK finds the queue full: a listener in `*fd` with one
 * connection queued and a backlog of 0, and a client the filter kept from the
 * SYN-ACK until then. Returns the client, whose connect has had its SYN-ACK.
 */
static int overflow(int *fd, int *first)
{
    struct sockaddr_in at;
    int late;

    *fd = listener(1, &at);
    late = client(&at, 1);
    *first = client(&at, 0);
    if (made(*first, SHORT_MS) != 0 || listen(*fd, 0) != 0) {
        broken("the first connection");
    }
    hear(late);
    return late;
}

/** `last`: the dropped last ACK leaves the handshake, which ends once there is
 * room, and the client's bytes arrive. */
static void row_last(void)
{
    static const char said[] = "said before there was room";
    char got[sizeof(said)];
    int fd, first, late = overflow(&fd, &first), error, a, b, most, has;
    ssize_t n = -1;

    error = made(late, LONG_MS);
    row("the client takes the connection for made", error == 0, error);
    error = send(late, said, sizeof(said), MSG_NOSIGNAL) == (ssize_t)sizeof(said) ? 0 : errno;
    row("the client's bytes are taken", error == 0, error);
    has = queued(fd, &most);
    row("the full queue did not take it", has == 1, has);
    a = taken(fd, 0);
    b = taken(fd, LONG_MS);
    row("it is queued once there is room", a >= 0 && b >= 0, b);
    if (b >= 0) {
        fcntl(b, F_SETFL, 0);
        n = recv(b, got, sizeof(got), MSG_WAITALL);
    }
    row("its bytes arrive", n == (ssize_t)sizeof(said) && memcmp(got, said, sizeof(said)) == 0,
        (long)n);
    close(a);
    close(b);
    close(late);
    close(first);
    close(fd);
}

/** `bound`: net/core/somaxconn is the largest backlog, for -1 as well. */
static void row_bound(void)
{
    struct sockaddr_in at;
    int fd, most, error = file_write(SOMAXCONN_FILE, "2\n");

    row("somaxconn takes a 2", error == 0, error);
    fd = listener(100, &at);
    (void)queued(fd, &most);
    row("a backlog of 100 is 2 then", most == 2, most);
    (void)listen(fd, -1);
    (void)queued(fd, &most);
    row("a backlog of -1 is 2 as well", most == 2, most);
    close(fd);
    (void)file_write(SOMAXCONN_FILE, kept[0]);
    fd = listener(-1, &at);
    (void)queued(fd, &most);
    row("a backlog of -1 is somaxconn", most == atoi(kept[0]), most);
    close(fd);
}

/** `abort`: the last ACK at a full queue is answered with a reset. */
static void row_abort(void)
{
    int fd, first, late, error = file_write(ABORT_FILE, "1\n");
    struct pollfd p;

    row("tcp_abort_on_overflow takes a 1", error == 0, error);
    late = overflow(&fd, &first);
    p.fd = late;
    p.events = POLLIN;
    p.revents = 0;
    (void)poll(&p, 1, LONG_MS);
    error = recv(late, &p, 1, MSG_DONTWAIT) < 0 ? errno : 0;
    row("the client's connection is reset", error == ECONNRESET, error);
    close(late);
    close(first);
    close(fd);
    (void)file_write(ABORT_FILE, kept[1]);
}

/** `files`: what each file takes and refuses. */
static void row_files(void)
{
    int a = file_write(ABORT_FILE, "255\n"), b = file_write(ABORT_FILE, "256\n");

    row("tcp_abort_on_overflow is at most 255", a == 0 && b == EINVAL, b);
    a = file_write(SOMAXCONN_FILE, "0\n");
    b = file_write(SOMAXCONN_FILE, "-1\n");
    row("somaxconn is at least 0", a == 0 && b == EINVAL, b);
}

int main(void)
{
    long over = counter("ListenOverflows"), drops = counter("ListenDrops");
    int i;

    signal(SIGPIPE, SIG_IGN);
    report_begin(report_case(environ, "guest.default.listenfullmusl"));
    report_part("length");
    row_length();
    report_part("again");
    row_again();
    report_part("full");
    row_full();
    report_part("last");
    row_last();
    report_part("counts");
    row("ListenOverflows counts the SYN and the last ACK",
        over >= 0 && counter("ListenOverflows") >= over + 2, counter("ListenOverflows") - over);
    row("ListenDrops counts them too", drops >= 0 && counter("ListenDrops") >= drops + 2,
        counter("ListenDrops") - drops);
    for (i = 0; i < 2; i++) {
        if (file_read(files[i], kept[i], sizeof(kept[i])) <= 0) {
            broken(files[i]);
        }
    }
    atexit(put_back);
    if (file_write(ABORT_FILE, kept[1]) == 0 && file_write(SOMAXCONN_FILE, kept[0]) == 0) {
        report_part("bound");
        row_bound();
        report_part("abort");
        row_abort();
        report_part("files");
        row_files();
    } else {
        report_part_end();
        report_notrun("bound", "the files of /proc/sys cannot be written");
        report_notrun("abort", "the files of /proc/sys cannot be written");
        report_notrun("files", "the files of /proc/sys cannot be written");
    }
    report_finish();
    if (!failed) {
        printf("LISTENFULLMUSL OK\n");
    }
    return failed;
}
