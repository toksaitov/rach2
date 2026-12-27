/**
 * tcpgrowmusl: check that the buffers of a TCP connection grow as Linux's do,
 * within net/ipv4/tcp_wmem, tcp_rmem and tcp_mem.
 *
 * Every row runs over 127.0.0.1:
 *
 *   sizes    a new socket has the second values of tcp_wmem and tcp_rmem, and
 *            a connection a larger send buffer, within the third
 *   both     two processes that each write before they read get rid of as much
 *            as one send buffer may hold, 2 MiB at most, in each direction, and
 *            then read each other's bytes in order
 *   streams  four streams of 12 MiB at once, in writes and reads of many sizes,
 *            arrive in order, and the receive buffer of a fast reader grows
 *   kept     a size set by SO_SNDBUF or SO_RCVBUF stays, and bounds what the
 *            connection takes for a peer that reads nothing
 *   poll     a socket that poll says is writable takes 8 KiB, at each size its
 *            buffer grows to
 *   fixed    with tcp_moderate_rcvbuf at 0 no receive buffer grows
 *   bound    with tcp_mem at 3 MiB over what the machine's connections hold,
 *            sixteen more that nobody reads take no more than that and a few
 *            pages each, and all their bytes arrive once their peers read
 *   files    each file gives three numbers with tabs between, takes one, two
 *            or three, and refuses 0 and a minus
 *
 * The last three write files under /proc/sys and are not run without the
 * privilege; each file is put back on every way out. The program prints
 * "TCPGROWMUSL OK" and exits 0 when every row passes, else a line for each row
 * that fails, and exits 1. On Linux it passes as it stands:
 * `cc tests/musl/tcpgrowmusl.c`.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../probe_report.h"

#define WMEM     "/proc/sys/net/ipv4/tcp_wmem"
#define RMEM     "/proc/sys/net/ipv4/tcp_rmem"
#define MEM      "/proc/sys/net/ipv4/tcp_mem"
#define MODERATE "/proc/sys/net/ipv4/tcp_moderate_rcvbuf"
#define SOCKSTAT "/proc/net/sockstat"

#define CHUNK   65536u      /* the most of a write or a read */
#define STREAM  (12L << 20) /* the bytes of a stream */
#define STREAMS 4           /* the streams at once */
#define BOTH    (2L << 20)  /* the most of `both` that is asked for */
#define CROWD   16          /* the connections of `bound` */
#define TIGHT   256         /* its tcp_mem's first value in pages, and the steps to the others */

static unsigned char out[CHUNK], in[CHUNK];
static char kept[4][80]; /* what WMEM, RMEM, MEM and MODERATE said at first */
static const char *files[4] = {WMEM, RMEM, MEM, MODERATE};
static int failed;
static pid_t mother;

/** Report the row `what`, passed if `ok`, with what it saw, `got`. */
static void row(const char *what, int ok, long got)
{
    char line[160];

    snprintf(line, sizeof(line), "%s: %ld", what, got);
    if (!ok) {
        failed = 1;
        report_miss(line);
    }
    printf("tcpgrowmusl: %s: %s\n", ok ? "ok" : "FAIL", line);
    fflush(stdout);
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

/** Put every file of /proc/sys back as it was, on the way out. */
static void put_back(void)
{
    int i;

    for (i = 0; i < 4 && getpid() == mother; i++) {
        if (kept[i][0]) {
            (void)file_write(files[i], kept[i]);
        }
    }
}

/** End by the signal `sig` with the files put back. */
static void on_end(int sig)
{
    put_back();
    _exit(128 + sig);
}

/** The `i`th of the three numbers of `path`, or -1. */
static long number(const char *path, int i)
{
    char text[80];
    long v[3] = {-1, -1, -1};

    (void)file_read(path, text, sizeof(text));
    (void)sscanf(text, "%ld %ld %ld", &v[0], &v[1], &v[2]);
    return v[i];
}

/** The value of the int option `opt` of `fd`. */
static int option(int fd, int opt)
{
    int v = -1;
    socklen_t len = sizeof(v);

    (void)getsockopt(fd, SOL_SOCKET, opt, &v, &len);
    return v;
}

/** A connected pair over 127.0.0.1, the ends' SO_SNDBUF and SO_RCVBUF set to
 * `snd` and `rcv` before the handshake unless they are 0. */
static void connected(int fd[2], int snd, int rcv)
{
    struct sockaddr_in a;
    socklen_t len = sizeof(a);
    int l = socket(AF_INET, SOCK_STREAM, 0), i;

    fd[0] = socket(AF_INET, SOCK_STREAM, 0);
    for (i = 0; i < 2; i++) {
        int s = i ? l : fd[0];

        if ((snd && setsockopt(s, SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd)) != 0) ||
            (rcv && setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv)) != 0)) {
            perror("tcpgrowmusl: setsockopt");
            exit(1);
        }
    }
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (l < 0 || fd[0] < 0 || bind(l, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(l, 1) != 0 ||
        getsockname(l, (struct sockaddr *)&a, &len) != 0 ||
        connect(fd[0], (struct sockaddr *)&a, sizeof(a)) != 0 ||
        (fd[1] = accept(l, NULL, NULL)) < 0) {
        perror("tcpgrowmusl: connection");
        exit(1);
    }
    close(l);
}

/** The byte of the stream `key` at the offset `at`. */
static unsigned char byte_at(int key, long at)
{
    return (unsigned char)(at * 31 + (at >> 8) * 7 + (at >> 16) + key);
}

/** Put the `n` bytes at `at` of the stream `key` in `out`. */
static void bytes_make(int key, long at, long n)
{
    long i;

    for (i = 0; i < n; i++) {
        out[i] = byte_at(key, at + i);
    }
}

/** A size from 1 to CHUNK, the next of the row `*seed`. */
static long size_next(unsigned *seed)
{
    *seed = *seed * 1103515245u + 12345u;
    return *seed >> 29 ? (long)(*seed >> 8 & (CHUNK - 1u)) + 1 : (long)(*seed >> 8 & 1023u) + 1;
}

/** Send the bytes from `at` to `end` of the stream `key` on `s`. Returns the
 * bytes sent, fewer when a send fails or, on a socket that does not wait, when
 * it says there is no room and none comes in a second. */
static long stream_send(int s, int key, long at, long end, unsigned seed)
{
    struct pollfd p;
    long from = at, n;
    ssize_t r;

    p.fd = s;
    p.events = POLLOUT;
    while (at < end) {
        n = size_next(&seed);
        n = n < end - at ? n : end - at;
        bytes_make(key, at, n);
        r = write(s, out, (size_t)n);
        if (r < 0 && (errno != EAGAIN || poll(&p, 1, 1000) != 1)) {
            break;
        }
        at += r < 0 ? 0 : r;
    }
    return at - from;
}

/** Read the stream `key` from `s` to its end, or to `end`: the bytes that came
 * in order, or -1 when one was not the stream's. */
static long stream_take(int s, int key, long end, unsigned seed)
{
    long at = 0, n, i;
    ssize_t r;

    while (at < end) {
        n = size_next(&seed);
        r = read(s, in, (size_t)(n < end - at ? n : end - at));
        if (r <= 0) {
            break;
        }
        for (i = 0; i < r; i++) {
            if (in[i] != byte_at(key, at + i)) {
                return -1;
            }
        }
        at += r;
    }
    return at;
}

/** Wait for the child `pid`: whether it exited 0. */
static int ended_well(pid_t pid)
{
    int st = 0;

    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

/** Have `fd` answer EAGAIN where it would wait. */
static void no_wait(int fd)
{
    (void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

/** The rows `sizes`. */
static void sizes_rows(void)
{
    int s = socket(AF_INET, SOCK_STREAM, 0), fd[2];
    long first = number(WMEM, 1), most = number(WMEM, 2);

    row("a new socket's SO_SNDBUF is tcp_wmem's second value", option(s, SO_SNDBUF) == first,
        option(s, SO_SNDBUF));
    row("and its SO_RCVBUF tcp_rmem's", option(s, SO_RCVBUF) == number(RMEM, 1),
        option(s, SO_RCVBUF));
    close(s);
    connected(fd, 0, 0);
    row("a connection's send buffer is larger, within the third",
        option(fd[0], SO_SNDBUF) > first && option(fd[0], SO_SNDBUF) <= most,
        option(fd[0], SO_SNDBUF));
    row("on the side that accepted too",
        option(fd[1], SO_SNDBUF) > first && option(fd[1], SO_SNDBUF) <= most,
        option(fd[1], SO_SNDBUF));
    close(fd[0]);
    close(fd[1]);
}

/** The rows `both`. The other process says over a pipe how much it wrote. */
static void both_rows(void)
{
    long want = number(WMEM, 2), mine, theirs = -1, got;
    int fd[2], told[2], go[2], well;
    pid_t pid;

    want = want < 0 || want > BOTH ? BOTH : want;
    connected(fd, 0, 0);
    if (pipe(told) != 0 || pipe(go) != 0) {
        perror("tcpgrowmusl: pipe");
        exit(1);
    }
    pid = fork();
    no_wait(fd[pid == 0]);
    mine = stream_send(fd[pid == 0], pid == 0, 0, want, 1);
    if (pid == 0) {
        (void)!write(told[1], &mine, sizeof(mine));
        (void)!read(go[0], &theirs, sizeof(theirs));
        (void)fcntl(fd[1], F_SETFL, 0);
        _exit(stream_take(fd[1], 0, theirs, 2) == theirs ? 0 : 1);
    }
    (void)!read(told[0], &theirs, sizeof(theirs));
    (void)!write(go[1], &mine, sizeof(mine));
    row("both write before they read: this one's bytes", mine == want, mine);
    row("and the other's", theirs == want, theirs);
    (void)fcntl(fd[0], F_SETFL, 0);
    got = stream_take(fd[0], 1, theirs, 3);
    well = ended_well(pid);
    row("each then reads the other's in order", got == theirs && well, got);
    close(fd[0]);
    close(fd[1]);
    close(told[0]);
    close(told[1]);
    close(go[0]);
    close(go[1]);
}

/** Send STREAM bytes from a child to another process that reads them all: the
 * reader's process, which exits 0 when they came in order, with its SO_RCVBUF
 * at the end written to `told`. */
static pid_t stream_pair(int key, int told)
{
    int fd[2], size;
    long got;
    pid_t writer, reader;

    connected(fd, 0, 0);
    reader = fork();
    if (reader != 0) {
        close(fd[0]);
        close(fd[1]);
        return reader;
    }
    writer = fork();
    if (writer == 0) {
        close(fd[1]);
        _exit(stream_send(fd[0], key, 0, STREAM, (unsigned)key) == STREAM ? 0 : 1);
    }
    close(fd[0]);
    got = stream_take(fd[1], key, STREAM + 1, (unsigned)key + 77u);
    size = option(fd[1], SO_RCVBUF);
    (void)!write(told, &size, sizeof(size));
    _exit(got == STREAM && ended_well(writer) ? 0 : 1);
}

/** Run STREAMS streams at once: how many arrived whole, with the least and the
 * most SO_RCVBUF of their readers in `size`. */
static int streams_run(int size[2])
{
    pid_t pid[STREAMS];
    int told[2], i, one, well = 0;

    if (pipe(told) != 0) {
        perror("tcpgrowmusl: pipe");
        exit(1);
    }
    for (i = 0; i < STREAMS; i++) {
        pid[i] = stream_pair(i + 1, told[1]);
    }
    for (i = 0; i < STREAMS; i++) {
        well += ended_well(pid[i]);
    }
    close(told[1]);
    size[0] = 0x7FFFFFFF;
    size[1] = 0;
    while (read(told[0], &one, sizeof(one)) == (ssize_t)sizeof(one)) {
        size[0] = one < size[0] ? one : size[0];
        size[1] = one > size[1] ? one : size[1];
    }
    close(told[0]);
    return well;
}

/** The rows `streams`. */
static void streams_rows(void)
{
    int size[2], well = streams_run(size);
    long first = number(RMEM, 1), most = number(RMEM, 2);

    row("streams at once that arrive whole and in order", well == STREAMS, well);
    row("a fast reader's SO_RCVBUF has grown", size[1] > first, size[1]);
    row("and none past tcp_rmem's third value", size[1] <= most, size[1]);
}

/** The rows `kept`. */
static void kept_rows(void)
{
    int fd[2];
    long n;

    connected(fd, 30000, 25000);
    no_wait(fd[0]);
    row("SO_SNDBUF set to 30000 is 60000", option(fd[0], SO_SNDBUF) == 60000,
        option(fd[0], SO_SNDBUF));
    n = stream_send(fd[0], 5, 0, 4L << 20, 5);
    row("with nobody reading, both buffers take some and no more than their sizes",
        n > 10000 && n <= 60000 + 50000, n);
    (void)shutdown(fd[0], SHUT_WR);
    row("all of it arrives", stream_take(fd[1], 5, 4L << 20, 6) == n, n);
    row("and both sizes are as they were set",
        option(fd[0], SO_SNDBUF) == 60000 && option(fd[1], SO_RCVBUF) == 50000,
        option(fd[1], SO_RCVBUF));
    close(fd[0]);
    close(fd[1]);
}

/** The rows `poll`: the reader takes a part each time the socket is full. */
static void poll_rows(void)
{
    struct pollfd p;
    int fd[2], i, whole = 0, asked = 0;
    ssize_t n;
    long left;

    connected(fd, 0, 0);
    no_wait(fd[0]);
    no_wait(fd[1]);
    p.fd = fd[0];
    p.events = POLLOUT;
    memset(out, 9, sizeof(out));
    for (i = 0; i < 12; i++) {
        while (poll(&p, 1, 300) == 1) {
            asked++;
            whole += write(fd[0], out, 8192) == 8192;
        }
        for (left = 700000; left > 0; left -= n) {
            n = read(fd[1], in, sizeof(in));
            if (n <= 0) {
                break;
            }
        }
    }
    row("writes of 8 KiB after poll said there is room, all whole", asked > 0 && whole == asked,
        asked);
    close(fd[0]);
    close(fd[1]);
}

/** The rows `fixed`. */
static void fixed_rows(void)
{
    int size[2], error = file_write(MODERATE, "0\n"), well;

    row("tcp_moderate_rcvbuf takes a 0", error == 0, error);
    well = streams_run(size);
    row("the streams arrive without it", well == STREAMS, well);
    row("and no receive buffer has grown", size[1] == number(RMEM, 1), size[1]);
    (void)file_write(MODERATE, kept[3]);
}

/** The pages TCP's buffers take, by /proc/net/sockstat, or -1. */
static long pages_held(void)
{
    char text[512], *at;
    long pages = -1;

    (void)file_read(SOCKSTAT, text, sizeof(text));
    at = strstr(text, "TCP: ");
    at = at ? strstr(at, " mem ") : NULL;
    if (at) {
        (void)sscanf(at, " mem %ld", &pages);
    }
    return pages;
}

/** The rows `bound`. */
static void bound_rows(void)
{
    int fd[CROWD][2], i, whole = 0;
    long sent[CROWD], before = pages_held(), held, got, all = 0;
    char tight[80];
    pid_t reader;

    snprintf(tight, sizeof(tight), "%ld %ld %ld\n", before + TIGHT, before + 2 * TIGHT,
             before + 3 * TIGHT);
    i = file_write(MEM, tight);
    row("tcp_mem takes three numbers", i == 0 && number(MEM, 0) == before + TIGHT, number(MEM, 2));
    for (i = 0; i < CROWD; i++) {
        connected(fd[i], 0, 0);
        no_wait(fd[i][0]);
    }
    for (i = 0; i < CROWD; i++) {
        struct pollfd p;
        ssize_t n;

        p.fd = fd[i][0];
        p.events = POLLOUT;
        sent[i] = 0;
        while (poll(&p, 1, 100) == 1) {
            bytes_make(i, sent[i], 4096);
            n = write(fd[i][0], out, 4096);
            sent[i] += n > 0 ? n : 0;
        }
        all += sent[i];
    }
    held = pages_held() - before;
    row("the connections hold tcp_mem's third value and a few pages each at most",
        held > 0 && held <= 3 * TIGHT + CROWD * 2 * 8, held);
    row("and have all taken some bytes", all >= CROWD * 4096, all);
    for (i = 0; i < CROWD; i++) {
        (void)fcntl(fd[i][0], F_SETFL, 0);
        reader = fork();
        if (reader == 0) {
            close(fd[i][0]);
            got = stream_take(fd[i][1], i, 1L << 30, 9);
            _exit(got == sent[i] + 300000 ? 0 : 1);
        }
        close(fd[i][1]);
        got = stream_send(fd[i][0], i, sent[i], sent[i] + 300000, 8);
        close(fd[i][0]);
        whole += got == 300000 && ended_well(reader);
    }
    row("once each peer reads, every connection carries all its bytes and more", whole == CROWD,
        whole);
    (void)file_write(MEM, kept[2]);
}

/** The rows `files`. */
static void files_rows(void)
{
    char text[80], want[80];
    long a = number(RMEM, 0), b = number(RMEM, 1), c = number(RMEM, 2);
    int error;

    (void)file_read(RMEM, text, sizeof(text));
    snprintf(want, sizeof(want), "%ld\t%ld\t%ld\n", a, b, c);
    row("tcp_rmem is three numbers with tabs between", strcmp(text, want) == 0, a);
    error = file_write(RMEM, "5000\n");
    row("one number sets the first",
        error == 0 && number(RMEM, 0) == 5000 && number(RMEM, 1) == b && number(RMEM, 2) == c,
        number(RMEM, 0));
    error = file_write(RMEM, "4096 100000\t200000\n");
    row("three set them all",
        error == 0 && number(RMEM, 0) == 4096 && number(RMEM, 1) == 100000 &&
            number(RMEM, 2) == 200000,
        number(RMEM, 2));
    row("a 0 is refused", file_write(RMEM, "0\n") == EINVAL && number(RMEM, 0) == 4096,
        number(RMEM, 0));
    row("and a minus", file_write(WMEM, "-5\n") == EINVAL && file_write(MEM, "-5\n") == EINVAL,
        number(WMEM, 0));
    row("tcp_moderate_rcvbuf is at most 255", file_write(MODERATE, "256\n") == EINVAL,
        number(MODERATE, 0));
    put_back();
    row("each is put back", number(RMEM, 0) == a && number(RMEM, 1) == b && number(RMEM, 2) == c,
        number(RMEM, 2));
}

/** Run every row, those that write files only with the privilege. */
int main(void)
{
    int i, fd;

    mother = getpid();
    for (i = 0; i < 4; i++) {
        (void)file_read(files[i], kept[i], sizeof(kept[i]));
    }
    (void)atexit(put_back);
    (void)signal(SIGPIPE, SIG_IGN);
    (void)signal(SIGTERM, on_end);
    (void)signal(SIGINT, on_end);
    report_begin(report_case(environ, "guest.default.tcpgrowmusl"));
    report_part("sizes");
    sizes_rows();
    report_part("both");
    both_rows();
    report_part("streams");
    streams_rows();
    report_part("kept");
    kept_rows();
    report_part("poll");
    poll_rows();
    fd = open(MEM, O_WRONLY);
    if (fd >= 0) {
        close(fd);
        report_part("fixed");
        fixed_rows();
        report_part("bound");
        bound_rows();
        report_part("files");
        files_rows();
    } else {
        report_part_end();
        report_notrun("fixed", "the files of /proc/sys cannot be written");
        report_notrun("bound", "the files of /proc/sys cannot be written");
        report_notrun("files", "the files of /proc/sys cannot be written");
    }
    report_finish();
    printf("%s\n", failed ? "TCPGROWMUSL FAIL" : "TCPGROWMUSL OK");
    return failed;
}
