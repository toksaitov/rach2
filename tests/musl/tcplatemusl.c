/**
 * tcplatemusl: drive one loopback TCP connection after another with a
 * remote desktop's traffic and count the kernel's retransmission timeouts.
 *
 * Two processes share each connection. The client, this process, writes a
 * key of 16 bytes every 100 to 200 ms and times the answer to it, and
 * acknowledges each picture with 16 bytes, as a remote desktop's client
 * acknowledges each frame; the server, a child, answers each key at once
 * and meanwhile sends pictures, frames of 10 to 60 KiB 30 times a second
 * for two seconds, then pauses for one. Each connection lasts 60 s; then
 * the client shuts its side, the server sends what it holds and closes,
 * and the next connection opens.
 *
 * It prints each answer later than 150 ms with its time since the connect,
 * each connection's answer times and both ends' TCP_INFO, and the change of
 * every count of /proc/net/snmp and /proc/net/netstat, of the loopback's
 * line of /proc/net/dev and of the drops of /proc/net/softnet_stat, over
 * each connection and over the run. The loopback loses nothing that these
 * do not count, so a retransmission timeout on it comes from the kernel or
 * from a guest that stood still, which the clocks of -g tell apart. A
 * segment sent again is printed and not judged, since Linux sends a tail
 * loss probe on a loopback that lost nothing.
 *
 * Options, each changing one thing:
 *
 *   -c N         connections, one after the other (3)
 *   -t SECONDS   the length of each (60)
 *   -p 0|1       pictures off or on (1)
 *   -n 0|1       TCP_NODELAY off or on, at both ends (1)
 *   -b MIN:MAX   the size of a picture in KiB, at most 64 (10:60)
 *   -f N         pictures a second (30)
 *   -w ON:OFF    milliseconds of pictures, then of pause (2000:1000)
 *   -k MIN:MAX   milliseconds between keys (100:200)
 *   -a BYTES     the size of an answer's payload, at most 64 KiB (64)
 *   -A 0|1       the client acknowledges each picture with 16 bytes (1)
 *   -d MS        the client reads a picture no sooner than this after the
 *                one before, as a decoder that falls behind would (0)
 *   -m MODE      /proc/sys/net/ipv4/tcp_mtu_probing for the run, given
 *                back at its end; root only (left as it is)
 *   -l MS        an answer later than this is printed (150)
 *   -s SEED      the seed of the sizes and the intervals (1)
 *   -g MS        keep a clock on each processor, a process bound to it
 *                that sleeps 20 ms at a time, and print each wake later
 *                than this; 0 keeps none (0)
 *
 * Each end reads its TCP_INFO at most every 10 ms while it runs and prints
 * each timeout and each segment sent again as it is counted, with the
 * window of the run's time in which it was. A clock that prints a late wake
 * in that window says the guest, or the processor, stood still then, as a
 * host that stops its guests makes it stand: a timeout with no such wake
 * beside it is the kernel's own.
 *
 * It builds against musl for Rach2, which stages it as /musl/tcplatemusl,
 * and against the C library of a Linux host, `cc -O2 -o tcplate
 * tests/musl/tcplatemusl.c`, so that the same load runs on both;
 * dev-log/92-apps/loopback-timeouts.md compares the two. The counts it
 * judges are each connection's own, from TCP_INFO, so that other traffic
 * on the machine does not move them. With ETUDE_CASE in its environment it
 * also writes etude's report records (tests/probe_report.h): `answers`,
 * every key answered; `lost-nothing`, no drop on the loopback; and
 * `no-timeout`, no retransmission timeout at either end of any connection.
 * It prints "TCPLATE OK" and exits 0 when all three hold, or "TCPLATE
 * FAIL: WHAT" and exits 1; 2 is a refused option.
 */

#define _GNU_SOURCE /* sched_setaffinity */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../probe_report.h"

extern char **environ;

#define RECORD_BYTES 16
#define OUT_MAX      4096
#define FRAME_HEADER 16
#define PICTURE_MAX  (64 * 1024)
#define ANSWER_MAX   (64 * 1024)
#define COUNT_MAX    512
#define COUNT_NAME   48
#define TEXT_MAX     65536
#define CLOCK_MAX    64

/* A frame's type, the first word of its header, from the server; and a
 * record's, its second word, from the client. */
#define FRAME_PICTURE 1
#define FRAME_ANSWER  2
#define RECORD_KEY    1
#define RECORD_ACK    2

/* The settings, from the options. */
static int conns = 3, seconds = 60, pictures = 1, nodelay = 1;
static int pic_min = 10, pic_max = 60, fps = 30, on_ms = 2000, off_ms = 1000;
static int key_min = 100, key_max = 200, answer_bytes = 64, mtu_mode = -1;
static int late_ms = 150, frame_acks = 1, decode_ms = 0, stall_ms = 0;
static unsigned int seed = 1;

/* The monotonic time in microseconds at which the run began, from which
 * every process of the run counts the times it prints. */
static long long run_t0;

/* Set by SIGTERM in a clock's process. */
static volatile sig_atomic_t clock_stop;

/* What an end last read of its TCP_INFO: when, its timeouts and its
 * segments sent again. */
struct watch {
    long long checked;
    uint32_t rto, retrans;
};

/* One reading of the kernel's counts: `name` is FILE.FIELD, such as
 * TcpExt.TCPTimeouts. */
struct counts {
    int n;
    char name[COUNT_MAX][COUNT_NAME];
    long long value[COUNT_MAX];
};

static struct counts run_before, run_after, conn_before, conn_after;
static char text[TEXT_MAX];

/** Write one line, formatted as printf's `fmt`, with one write(2). */
static void say(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if (n > (int)sizeof(line) - 2)
        n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    (void)write(1, line, (size_t)n);
}

/** The monotonic clock in microseconds. */
static long long now_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/** The next of the xorshift sequence in `*state`, which is never 0. */
static unsigned int next_random(unsigned int *state)
{
    unsigned int x = *state;

    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

/** A number from `lo` to `hi`, both included, from `*state`. */
static int pick(unsigned int *state, int lo, int hi)
{
    return hi <= lo ? lo : lo + (int)(next_random(state) % (unsigned int)(hi - lo + 1));
}

/** Read the file `path` whole into `text`. Returns its length, or -1. */
static int read_text(const char *path)
{
    int fd = open(path, O_RDONLY), n = 0, r;

    if (fd < 0)
        return -1;
    while (n < TEXT_MAX - 1 && (r = (int)read(fd, text + n, (size_t)(TEXT_MAX - 1 - n))) > 0)
        n += r;
    close(fd);
    text[n] = '\0';
    return n;
}

/** Add the count `name` of `value` to `c`, if there is room. */
static void count_add(struct counts *c, const char *name, long long value)
{
    if (c->n >= COUNT_MAX)
        return;
    snprintf(c->name[c->n], COUNT_NAME, "%s", name);
    c->value[c->n++] = value;
}

/**
 * Add the counts of a file in the form of /proc/net/snmp and netstat to
 * `c`: pairs of lines, the names and then the values, each beginning with
 * the same "Prefix:".
 */
static void read_pairs(struct counts *c, const char *path)
{
    char *line, *next, *names, *values, *np, *vp, *nt, *vt;
    char full[COUNT_NAME];
    size_t plen;

    if (read_text(path) < 0)
        return;
    for (line = text; line && *line; line = next) {
        next = strchr(line, '\n');
        if (!next)
            break;
        *next++ = '\0';
        names = line;
        values = next;
        next = strchr(values, '\n');
        if (next)
            *next++ = '\0';
        np = strchr(names, ':');
        if (!np || strncmp(names, values, (size_t)(np - names + 1)) != 0)
            continue;
        plen = (size_t)(np - names);
        vp = values + plen + 1;
        np++;
        for (;;) {
            nt = strtok_r(np, " ", &np);
            vt = strtok_r(vp, " ", &vp);
            if (!nt || !vt)
                break;
            snprintf(full, sizeof(full), "%.*s.%s", (int)plen, names, nt);
            count_add(c, full, strtoll(vt, 0, 10));
        }
    }
}

/** Add the loopback's line of /proc/net/dev to `c`: its packets and drops. */
static void read_dev(struct counts *c)
{
    long long f[16];
    char *p;
    int i;

    if (read_text("/proc/net/dev") < 0)
        return;
    for (p = text; (p = strstr(p, "lo:")) != 0; p += 3) {
        if (p == text || p[-1] == ' ' || p[-1] == '\n')
            break;
    }
    if (!p)
        return;
    p += 3;
    for (i = 0; i < 16; i++)
        f[i] = strtoll(p, &p, 10);
    count_add(c, "lo.rx_packets", f[1]);
    count_add(c, "lo.rx_drop", f[3]);
    count_add(c, "lo.tx_packets", f[9]);
    count_add(c, "lo.tx_drop", f[11]);
}

/** Add the sums of /proc/net/softnet_stat's drops and squeezes to `c`. */
static void read_softnet(struct counts *c)
{
    long long dropped = 0, squeezed = 0;
    char *p = text, *end;

    if (read_text("/proc/net/softnet_stat") < 0)
        return;
    while (*p) {
        strtoull(p, &end, 16);
        dropped += (long long)strtoull(end, &end, 16);
        squeezed += (long long)strtoull(end, &end, 16);
        p = strchr(end, '\n');
        if (!p)
            break;
        p++;
    }
    count_add(c, "softnet.dropped", dropped);
    count_add(c, "softnet.time_squeeze", squeezed);
}

/** Read every count the run follows into `c`. */
static void read_counts(struct counts *c)
{
    c->n = 0;
    read_pairs(c, "/proc/net/snmp");
    read_pairs(c, "/proc/net/netstat");
    read_dev(c);
    read_softnet(c);
}

/** The change of the count `name` from `a` to `b`, 0 when either lacks it. */
static long long count_delta(const struct counts *a, const struct counts *b, const char *name)
{
    long long va = 0, vb = 0;
    int i, fa = 0, fb = 0;

    for (i = 0; i < a->n; i++) {
        if (strcmp(a->name[i], name) == 0) {
            va = a->value[i];
            fa = 1;
            break;
        }
    }
    for (i = 0; i < b->n; i++) {
        if (strcmp(b->name[i], name) == 0) {
            vb = b->value[i];
            fb = 1;
            break;
        }
    }
    return fa && fb ? vb - va : 0;
}

/** Print every count that changed from `a` to `b`, eight to a line, each
 * line headed by `who`; a gauge, such as CurrEstab, is left out. */
static void print_deltas(const char *who, const struct counts *a, const struct counts *b)
{
    char line[900];
    int i, n = 0, len = 0;
    long long d;

    for (i = 0; i < b->n; i++) {
        if (strstr(b->name[i], "CurrEstab") || strstr(b->name[i], "RtoM") ||
            strstr(b->name[i], "MaxConn") || strstr(b->name[i], "Forwarding") ||
            strstr(b->name[i], "DefaultTTL"))
            continue;
        d = count_delta(a, b, b->name[i]);
        if (d == 0)
            continue;
        len += snprintf(line + len, sizeof(line) - (size_t)len, " %s %+lld", b->name[i], d);
        if (++n == 8 || len > (int)sizeof(line) - 80) {
            say("tcplate: %s: counts:%s", who, line);
            n = len = 0;
        }
    }
    if (n > 0)
        say("tcplate: %s: counts:%s", who, line);
}

/* The offsets in Linux 6.12's struct tcp_info of the fields printed, read
 * by offset since a C library's copy of the structure may stop short of
 * tcpi_total_rto. */
#define INFO_SIZE          280
#define INFO_RTO           8
#define INFO_ATO           12
#define INFO_SND_MSS       16
#define INFO_RCV_MSS       20
#define INFO_RTT           68
#define INFO_SND_CWND      80
#define INFO_TOTAL_RETRANS 100
#define INFO_TOTAL_RTO     240

/** The 32-bit field of `info` at `off`. */
static uint32_t info32(const unsigned char *info, int off)
{
    uint32_t v;

    memcpy(&v, info + off, sizeof(v));
    return v;
}

/**
 * Read the TCP_INFO of `fd` into `info`, whose size is INFO_SIZE, and its
 * timeouts into `*rto_count`, 0 from a kernel whose structure ends before
 * tcpi_total_rto. Returns 0, or -1 with errno set.
 */
static int read_info(int fd, unsigned char *info, uint16_t *rto_count)
{
    socklen_t len = INFO_SIZE;

    memset(info, 0, INFO_SIZE);
    *rto_count = 0;
    if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, info, &len) != 0)
        return -1;
    if (len >= INFO_TOTAL_RTO + 2)
        memcpy(rto_count, info + INFO_TOTAL_RTO, sizeof(*rto_count));
    return 0;
}

/** Print `us` microseconds of the run's time into `buf` as seconds with
 * three decimals. Returns `buf`. */
static const char *run_time(char *buf, size_t size, long long us)
{
    us -= run_t0;
    snprintf(buf, size, "%lld.%03lld", us / 1000000, us / 1000 % 1000);
    return buf;
}

/**
 * Read the TCP_INFO of `fd`, the end `who`, when 10 ms have passed since
 * `w` last did, and print each timeout and each segment sent again it
 * counted since, with the window of the run's time they fell in.
 */
static void watch_info(int fd, const char *who, struct watch *w)
{
    unsigned char info[INFO_SIZE];
    uint16_t rto_count;
    uint32_t retrans;
    long long now = now_us();
    char a[32], b[32];

    if (now - w->checked < 10000 || read_info(fd, info, &rto_count) != 0)
        return;
    retrans = info32(info, INFO_TOTAL_RETRANS);
    if (rto_count != w->rto || retrans != w->retrans)
        say("tcplate: %s: timeouts %u, segments sent again %u, counted between %s and %s s of "
            "the run",
            who, (unsigned int)rto_count, retrans, run_time(a, sizeof(a), w->checked),
            run_time(b, sizeof(b), now));
    w->rto = rto_count;
    w->retrans = retrans;
    w->checked = now;
}

/**
 * Print the TCP_INFO of `fd`, the end `who` of a connection, and add its
 * segments sent again to `own[0]` and its retransmission timeouts to
 * `own[1]`. A kernel whose structure ends before tcpi_total_rto adds no
 * timeouts.
 */
static void print_info(const char *who, int fd, uint32_t *own)
{
    unsigned char info[INFO_SIZE];
    uint16_t rto_count;

    if (read_info(fd, info, &rto_count) != 0) {
        say("tcplate: %s: TCP_INFO: %s", who, strerror(errno));
        return;
    }
    own[0] += info32(info, INFO_TOTAL_RETRANS);
    own[1] += rto_count;
    say("tcplate: %s: rto %u us, ato %u us, rtt %u us, mss %u sent %u received, cwnd %u, "
        "segments sent again %u, timeouts %u",
        who, info32(info, INFO_RTO), info32(info, INFO_ATO), info32(info, INFO_RTT),
        info32(info, INFO_SND_MSS), info32(info, INFO_RCV_MSS), info32(info, INFO_SND_CWND),
        info32(info, INFO_TOTAL_RETRANS), (unsigned int)rto_count);
}

/** Set the options every end of the run's connections takes on `fd`. */
static void set_options(int fd)
{
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
}

/** Write as much of `buf`'s `*off` to `len` as `fd` takes now. Returns 0,
 * or -1 on an error other than EAGAIN. */
static int flush_out(int fd, const unsigned char *buf, int len, int *off)
{
    ssize_t r;

    while (*off < len) {
        r = write(fd, buf + *off, (size_t)(len - *off));
        if (r < 0)
            return errno == EAGAIN || errno == EINTR ? 0 : -1;
        *off += (int)r;
    }
    return 0;
}

/** Fill the frame header at `p`: its type, payload length and key. */
static void frame_header(unsigned char *p, uint32_t type, uint32_t len, uint32_t seq)
{
    uint32_t w[4];

    w[0] = type;
    w[1] = len;
    w[2] = seq;
    w[3] = 0;
    memcpy(p, w, FRAME_HEADER);
}

/* The server's end of one connection: the frame being written, the keys
 * waiting for their answers and the pictures' cycle. Times are in us. */
struct server {
    int fd, conn;
    unsigned int *rnd;
    int olen, ooff; /* the frame in server_out, and how much of it is written */
    int npend;      /* keys in server_keys waiting for their answers */
    size_t inlen;   /* bytes of a record not yet whole in `in`, fewer than 16 */
    int eof;        /* the client's end of input was read */
    int due;        /* a picture's time has come */
    int on;         /* in the pictures' part of the cycle, not the pause */
    long long next_pic, phase_end, period;
    unsigned char in[4096];
};

static unsigned char server_out[FRAME_HEADER + PICTURE_MAX + ANSWER_MAX];
static uint32_t server_keys[8192];

/** Advance the pictures' cycle of `s` to `now`, and mark a picture due
 * when its time has come. */
static void server_schedule(struct server *s, long long now)
{
    if (s->eof || !pictures)
        return;
    while (now >= s->phase_end) {
        s->on = !s->on;
        s->phase_end += (long long)(s->on ? on_ms : off_ms) * 1000;
        if (s->on)
            s->next_pic = s->phase_end - (long long)on_ms * 1000;
    }
    if (s->on && now >= s->next_pic) {
        s->due = 1;
        s->next_pic += s->period;
        if (s->next_pic < now)
            s->next_pic = now + s->period;
    }
}

/**
 * Put the next frame of `s` in server_out once the one before is written:
 * the oldest key's answer first, then a picture that is due. Returns 1 when
 * the client's input has ended and nothing is left to send, else 0.
 */
static int server_next(struct server *s)
{
    int n;

    if (s->ooff != s->olen)
        return 0;
    s->olen = s->ooff = 0;
    if (s->npend > 0) {
        frame_header(server_out, FRAME_ANSWER, (uint32_t)answer_bytes, server_keys[0]);
        memset(server_out + FRAME_HEADER, 'a', (size_t)answer_bytes);
        s->olen = FRAME_HEADER + answer_bytes;
        memmove(server_keys, server_keys + 1, (size_t)(--s->npend) * sizeof(server_keys[0]));
    } else if (s->due && !s->eof) {
        n = pick(s->rnd, pic_min, pic_max) * 1024;
        frame_header(server_out, FRAME_PICTURE, (uint32_t)n, 0);
        memset(server_out + FRAME_HEADER, (int)(next_random(s->rnd) & 0xff), (size_t)n);
        s->olen = FRAME_HEADER + n;
        s->due = 0;
    } else if (s->eof) {
        return 1;
    }
    return 0;
}

/** Read what the client sent to `s`, queue each key's number for its
 * answer and note the end of the client's input. Returns 0, or -1 with
 * errno set. */
static int server_read(struct server *s)
{
    uint32_t rec[2];
    size_t i, held = s->inlen % RECORD_BYTES;
    ssize_t r = read(s->fd, s->in + held, sizeof(s->in) - held);

    if (r == 0) {
        s->eof = 1;
        return 0;
    }
    if (r < 0)
        return errno == EAGAIN || errno == EINTR ? 0 : -1;
    s->inlen = held + (size_t)r;
    for (i = 0; i + RECORD_BYTES <= s->inlen; i += RECORD_BYTES) {
        memcpy(rec, s->in + i, sizeof(rec));
        if (rec[1] == RECORD_KEY && s->npend < (int)(sizeof(server_keys) / sizeof(server_keys[0])))
            server_keys[s->npend++] = rec[0];
    }
    memmove(s->in, s->in + i, s->inlen - i);
    s->inlen -= i;
    return 0;
}

/** The milliseconds `s` may wait in poll: until the next picture or the
 * next change of the cycle, or -1 with no pictures to send. */
static int server_timeout(const struct server *s)
{
    long long wait;

    if (s->eof || !pictures)
        return -1;
    wait = s->on && s->next_pic < s->phase_end ? s->next_pic : s->phase_end;
    wait -= now_us();
    return wait <= 0 ? 0 : (int)((wait + 999) / 1000);
}

/**
 * Serve the connection `fd`, the server's end: answer each key as soon as
 * the frame being written ends, and send pictures as the settings say,
 * until the client's end of input; then send what is left, and add the
 * end's segments sent again and timeouts to `own`. Returns 0, or -1 on an
 * error.
 */
static int serve(int fd, int conn, unsigned int *rnd, uint32_t *own)
{
    struct server s;
    struct pollfd pfd;
    struct watch w;
    char who[32];
    int timeout;

    memset(&s, 0, sizeof(s));
    s.fd = fd;
    s.conn = conn;
    s.rnd = rnd;
    s.on = 1;
    s.next_pic = now_us();
    s.phase_end = s.next_pic + (long long)on_ms * 1000;
    s.period = 1000000 / (fps > 0 ? fps : 1);
    snprintf(who, sizeof(who), "conn %d: server", conn);
    memset(&w, 0, sizeof(w));
    w.checked = s.next_pic;
    set_options(fd);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    for (;;) {
        watch_info(fd, who, &w);
        server_schedule(&s, now_us());
        if (server_next(&s))
            break;
        if (flush_out(fd, server_out, s.olen, &s.ooff) != 0) {
            say("tcplate: conn %d: server: write: %s", conn, strerror(errno));
            return -1;
        }
        if (s.ooff == s.olen && (s.npend > 0 || (s.due && !s.eof)))
            continue;
        timeout = server_timeout(&s);
        pfd.fd = fd;
        pfd.events = (short)((s.eof ? 0 : POLLIN) | (s.ooff < s.olen ? POLLOUT : 0));
        pfd.revents = 0;
        if (pfd.events == 0 && timeout < 0)
            break;
        if (poll(&pfd, 1, timeout) < 0 && errno != EINTR) {
            say("tcplate: conn %d: server: poll: %s", conn, strerror(errno));
            return -1;
        }
        if ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) && server_read(&s) != 0) {
            say("tcplate: conn %d: server: read: %s", conn, strerror(errno));
            return -1;
        }
    }
    print_info(who, fd, own);
    return 0;
}

/** Compare two answer times for qsort. */
static int cmp_long(const void *a, const void *b)
{
    long long x = *(const long long *)a, y = *(const long long *)b;

    return x < y ? -1 : x > y;
}

/** Append the record of `type` and number `num` to the client's output
 * `out`, which holds `*len` bytes, if there is room. */
static void put_record(unsigned char *out, int *len, uint32_t type, uint32_t num)
{
    uint32_t w[4];

    if (*len + RECORD_BYTES > OUT_MAX)
        return;
    w[0] = num;
    w[1] = type;
    w[2] = w[3] = 0x6b6b6b6bu;
    memcpy(out + *len, w, RECORD_BYTES);
    *len += RECORD_BYTES;
}

/* The client's end of one connection. Times are in us. */
struct client {
    int fd, conn, nkeys;
    unsigned int *rnd;
    long long *sent, *took; /* each key's write, and the time to its answer
                             * plus 1 us, 0 while unanswered */
    long long t0, end;      /* the connect, and the end of the keys */
    long long next_key;     /* when the next key is written */
    long long read_after;   /* no picture is read before this */
    uint32_t seq, answered, late;
    uint32_t hdr[4]; /* the header of the frame being read, once whole */
    unsigned char hbuf[FRAME_HEADER];
    int hlen;       /* bytes of a header in hbuf */
    long long body; /* bytes of the frame's payload still to come */
    long long pictures_in, bytes_in;
    unsigned char out[OUT_MAX];
    int olen, ooff; /* records in `out`, and how much of them is written */
    int shut;       /* the writing side is shut */
};

/** Record the answer to key `k` of `c`, read at `now`, and print it when
 * it came later than the settings' limit. */
static void client_answer(struct client *c, uint32_t k, long long now)
{
    c->took[k] = now - c->sent[k] + 1;
    c->answered++;
    if (c->took[k] > (long long)late_ms * 1000) {
        c->late++;
        say("tcplate: conn %d: late: answer %u took %lld.%lld ms, its key sent %lld.%03lld s "
            "after the connect",
            c->conn, k, c->took[k] / 1000, c->took[k] % 1000 / 100, (c->sent[k] - c->t0) / 1000000,
            (c->sent[k] - c->t0) / 1000 % 1000);
    }
}

/**
 * Take the frames in the `r` bytes of `in` into `c`, read at `now`: count
 * each picture whole, acknowledging it when the settings ask, and time
 * each answer. Returns the pictures that ended here.
 */
static int client_frames(struct client *c, const unsigned char *in, int r, long long now)
{
    int i, n, done = 0;

    for (i = 0; i < r;) {
        if (c->body > 0) {
            n = (long long)(r - i) < c->body ? r - i : (int)c->body;
            c->body -= n;
            i += n;
        } else {
            n = FRAME_HEADER - c->hlen < r - i ? FRAME_HEADER - c->hlen : r - i;
            memcpy(c->hbuf + c->hlen, in + i, (size_t)n);
            c->hlen += n;
            i += n;
            if (c->hlen < FRAME_HEADER)
                continue;
            c->hlen = 0;
            memcpy(c->hdr, c->hbuf, sizeof(c->hdr));
            c->body = c->hdr[1];
        }
        if (c->body != 0 || c->hlen != 0)
            continue;
        if (c->hdr[0] == FRAME_PICTURE) {
            c->pictures_in++;
            done++;
            if (frame_acks && !c->shut)
                put_record(c->out, &c->olen, RECORD_ACK, (uint32_t)c->pictures_in);
        } else if (c->hdr[0] == FRAME_ANSWER && c->hdr[2] < c->seq && c->took[c->hdr[2]] == 0) {
            client_answer(c, c->hdr[2], now);
        }
        memset(c->hdr, 0, sizeof(c->hdr));
    }
    return done;
}

/** Write the key of `c` whose time has come at `now`, and what `out`
 * holds, and shut the writing side once the keys' time has ended and all
 * is written. Returns 0, or -1 on an error. */
static int client_write(struct client *c, long long now)
{
    if (!c->shut && now >= c->next_key && (int)c->seq < c->nkeys && now < c->end) {
        c->sent[c->seq] = now;
        put_record(c->out, &c->olen, RECORD_KEY, c->seq++);
        c->next_key += (long long)pick(c->rnd, key_min, key_max) * 1000;
    }
    if (flush_out(c->fd, c->out, c->olen, &c->ooff) != 0)
        return -1;
    if (c->ooff == c->olen)
        c->olen = c->ooff = 0;
    if (!c->shut && c->olen == 0 && now >= c->end) {
        shutdown(c->fd, SHUT_WR);
        c->shut = 1;
    }
    return 0;
}

/** The milliseconds `c` may wait in poll at `now`: until the next key, the
 * end of the keys or the next read of a picture, or -1 with none of them
 * left. */
static int client_timeout(const struct client *c, long long now)
{
    long long wait = -1;

    if (!c->shut)
        wait = (c->next_key < c->end ? c->next_key : c->end) - now;
    if (c->read_after > now && (wait < 0 || c->read_after - now < wait))
        wait = c->read_after - now;
    return wait < 0 && c->shut ? -1 : wait <= 0 ? 0 : (int)((wait + 999) / 1000);
}

/** Print the answers of `c`: how many, how many late, and the median,
 * 95th percentile and longest of their times. */
static void client_report(struct client *c)
{
    int i, n = 0;

    if (c->answered == 0) {
        say("tcplate: conn %d: keys %u, none answered", c->conn, c->seq);
        return;
    }
    for (i = 0; i < (int)c->seq; i++) {
        if (c->took[i] > 0)
            c->took[n++] = c->took[i];
    }
    qsort(c->took, (size_t)n, sizeof(c->took[0]), cmp_long);
    say("tcplate: conn %d: keys %u, answered %u, late %u; answer median %lld us, 95th %lld us, "
        "most %lld us; %lld pictures, %lld bytes received",
        c->conn, c->seq, c->answered, c->late, c->took[n / 2], c->took[n * 95 / 100],
        c->took[n - 1], c->pictures_in, c->bytes_in);
}

/**
 * Run the connection `fd`, the client's end: write a key at each interval
 * until the connection's time ends, and an acknowledgement of each picture
 * read when the settings ask for them; read the server's frames, taking a
 * picture no sooner than `decode_ms` after the one before; time each
 * answer from its key's write to the read of its last byte; then shut the
 * writing side and read to the end, and add the end's segments sent again
 * and timeouts to `own`. Returns the keys left unanswered, or -1 on an
 * error.
 */
static int drive(int fd, int conn, unsigned int *rnd, uint32_t *own)
{
    static unsigned char in[16 * 1024];
    static struct client c;
    long long now;
    struct pollfd pfd;
    struct watch w;
    char who[32];
    int done;
    ssize_t r;

    memset(&c, 0, sizeof(c));
    c.fd = fd;
    c.conn = conn;
    c.rnd = rnd;
    c.nkeys = seconds * 1000 / (key_min > 0 ? key_min : 1) + 16;
    c.sent = calloc((size_t)c.nkeys, sizeof(long long));
    c.took = calloc((size_t)c.nkeys, sizeof(long long));
    if (!c.sent || !c.took) {
        say("tcplate: conn %d: out of memory", conn);
        free(c.sent);
        free(c.took);
        return -1;
    }
    c.t0 = now_us();
    c.end = c.t0 + (long long)seconds * 1000000;
    snprintf(who, sizeof(who), "conn %d: client", conn);
    memset(&w, 0, sizeof(w));
    w.checked = c.t0;
    set_options(fd);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    c.next_key = c.t0 + (long long)pick(rnd, key_min, key_max) * 1000;
    for (;;) {
        watch_info(fd, who, &w);
        now = now_us();
        if (client_write(&c, now) != 0) {
            say("tcplate: conn %d: client: write: %s", conn, strerror(errno));
            break;
        }
        pfd.fd = fd;
        pfd.events = (short)((c.read_after <= now ? POLLIN : 0) | (c.olen > c.ooff ? POLLOUT : 0));
        pfd.revents = 0;
        if (poll(&pfd, 1, client_timeout(&c, now)) < 0 && errno != EINTR) {
            say("tcplate: conn %d: client: poll: %s", conn, strerror(errno));
            break;
        }
        if (c.read_after > now_us() || !(pfd.revents & (POLLIN | POLLHUP | POLLERR)))
            continue;
        r = read(fd, in, sizeof(in));
        if (r == 0)
            break;
        if (r < 0 && (errno == EAGAIN || errno == EINTR))
            continue;
        if (r < 0) {
            say("tcplate: conn %d: client: read: %s", conn, strerror(errno));
            break;
        }
        now = now_us();
        c.bytes_in += r;
        done = client_frames(&c, in, (int)r, now);
        if (done > 0 && decode_ms > 0)
            c.read_after = now + (long long)done * decode_ms * 1000;
    }
    print_info(who, fd, own);
    client_report(&c);
    free(c.sent);
    free(c.took);
    return (int)(c.seq - c.answered);
}

/** Note SIGTERM in a clock's process. */
static void on_term(int sig)
{
    (void)sig;
    clock_stop = 1;
}

/**
 * Keep a clock on processor `cpu`, in a process bound to it: sleep 20 ms at
 * a time until SIGTERM, print each wake later than `stall_ms` past its time
 * with the run's time the sleep began, and at the end the wakes, the late
 * ones and the latest. Does not return.
 */
static void keep_clock(int cpu)
{
    struct timespec ts;
    struct sigaction sa;
    cpu_set_t set;
    long long t, late, worst = 0, wakes = 0, stalls = 0;
    char a[32];

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, 0);
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) {
        say("tcplate: clock %d: sched_setaffinity: %s", cpu, strerror(errno));
        _exit(1);
    }
    while (!clock_stop) {
        t = now_us();
        ts.tv_sec = 0;
        ts.tv_nsec = 20000000;
        /* interval: the clock's sleep, whose lateness is measured */
        if (nanosleep(&ts, 0) != 0)
            continue;
        late = now_us() - t - 20000;
        wakes++;
        if (late > worst)
            worst = late;
        if (late > (long long)stall_ms * 1000) {
            stalls++;
            say("tcplate: clock %d: woke %lld ms late from a sleep begun at %s s of the run", cpu,
                late / 1000, run_time(a, sizeof(a), t));
        }
    }
    say("tcplate: clock %d: %lld wakes, %lld later than %d ms, the latest %lld ms late", cpu, wakes,
        stalls, stall_ms, worst / 1000);
    _exit(0);
}

/**
 * Write `mode` to /proc/sys/net/ipv4/tcp_mtu_probing, keeping what it held
 * in `*old` when `old` is not NULL. Returns 0, or -1.
 */
static int set_mtu_probing(int mode, int *old)
{
    char buf[16];
    int fd, n;

    if (old) {
        if (read_text("/proc/sys/net/ipv4/tcp_mtu_probing") < 0)
            return -1;
        *old = atoi(text);
    }
    fd = open("/proc/sys/net/ipv4/tcp_mtu_probing", O_WRONLY);
    if (fd < 0)
        return -1;
    n = snprintf(buf, sizeof(buf), "%d\n", mode);
    n = (int)write(fd, buf, (size_t)n) == n ? 0 : -1;
    close(fd);
    return n;
}

/** Read the range MIN:MAX of `arg` into `*lo` and `*hi`. Returns 0, or -1. */
static int parse_range(const char *arg, int *lo, int *hi)
{
    char *end;

    *lo = (int)strtol(arg, &end, 10);
    if (*end != ':')
        return -1;
    *hi = (int)strtol(end + 1, &end, 10);
    return *end == '\0' && *lo >= 0 && *hi >= *lo ? 0 : -1;
}

/** Say how to run the program, and exit 2. */
static void usage(void)
{
    fprintf(stderr, "usage: tcplatemusl [-c N] [-t SECONDS] [-p 0|1] [-n 0|1] [-b MIN:MAX] "
                    "[-f N] [-w ON:OFF] [-k MIN:MAX] [-a BYTES] [-A 0|1] [-d MS] [-m MODE] [-l MS] "
                    "[-s SEED] [-g MS]\n");
    exit(2);
}

/** Read the options of `argv` into the settings, or exit 2. */
static void parse_options(int argc, char **argv)
{
    int c;

    while ((c = getopt(argc, argv, "c:t:p:n:b:f:w:k:a:A:d:m:l:s:g:")) != -1) {
        switch (c) {
        case 'c':
            conns = atoi(optarg);
            break;
        case 't':
            seconds = atoi(optarg);
            break;
        case 'p':
            pictures = atoi(optarg) != 0;
            break;
        case 'n':
            nodelay = atoi(optarg) != 0;
            break;
        case 'b':
            if (parse_range(optarg, &pic_min, &pic_max) != 0 || pic_max > PICTURE_MAX / 1024)
                usage();
            break;
        case 'f':
            fps = atoi(optarg);
            break;
        case 'w':
            if (sscanf(optarg, "%d:%d", &on_ms, &off_ms) != 2)
                usage();
            break;
        case 'k':
            if (parse_range(optarg, &key_min, &key_max) != 0)
                usage();
            break;
        case 'a':
            answer_bytes = atoi(optarg);
            break;
        case 'A':
            frame_acks = atoi(optarg) != 0;
            break;
        case 'd':
            decode_ms = atoi(optarg);
            break;
        case 'm':
            mtu_mode = atoi(optarg);
            break;
        case 'l':
            late_ms = atoi(optarg);
            break;
        case 's':
            seed = (unsigned int)strtoul(optarg, 0, 10);
            break;
        case 'g':
            stall_ms = atoi(optarg);
            break;
        default:
            usage();
        }
    }
    if (optind != argc || conns < 1 || seconds < 1 || fps < 1 || on_ms < 1 || off_ms < 0 ||
        key_min < 1 || decode_ms < 0 || answer_bytes < 0 || answer_bytes > ANSWER_MAX ||
        seed == 0 || stall_ms < 0)
        usage();
}

/** Report the assertion `id` as held when `ok`, else as failed with
 * `detail`, when `case_id` names a case. Returns `ok`. */
static int judge(const char *case_id, const char *id, int ok, const char *detail)
{
    if (case_id) {
        if (ok)
            report_pass(id);
        else
            report_fail(id, detail);
    }
    return ok;
}

/* The clocks' processes, which stop_clocks ends. */
static pid_t clocks[CLOCK_MAX];
static int nclocks;

/** Start a clock on each processor online when -g asks for them, each
 * closing the listener `lfd` and the pipe `link`, which it does not use. */
static void start_clocks(int lfd, const int *link)
{
    int c, ncpu = stall_ms > 0 ? (int)sysconf(_SC_NPROCESSORS_ONLN) : 0;

    for (c = 0; c < ncpu && nclocks < CLOCK_MAX; c++) {
        clocks[nclocks] = fork();
        if (clocks[nclocks] == 0) {
            close(lfd);
            close(link[0]);
            close(link[1]);
            keep_clock(c);
        }
        if (clocks[nclocks] > 0)
            nclocks++;
    }
}

/** Stop the clocks, and wait for each to print its last line. */
static void stop_clocks(void)
{
    int c;

    for (c = 0; c < nclocks; c++) {
        kill(clocks[c], SIGTERM);
        waitpid(clocks[c], 0, 0);
    }
    nclocks = 0;
}

/** Serve each connection the listener `lfd` accepts, as the server's
 * process, and write each end's segments sent again and timeouts to the
 * pipe `out`. Exits 0, or 1 on an error. */
static void run_server(int lfd, int out)
{
    uint32_t theirs[2];
    unsigned int rnd = seed * 2654435761u + 1u;
    int c, fd;

    for (c = 1; c <= conns; c++) {
        theirs[0] = theirs[1] = 0;
        fd = accept(lfd, 0, 0);
        if (fd < 0 || serve(fd, c, &rnd, theirs) != 0)
            _exit(1);
        if (write(out, theirs, sizeof(theirs)) != (ssize_t)sizeof(theirs))
            _exit(1);
        close(fd);
    }
    _exit(0);
}

/**
 * Open the connections to `sa` one after the other, as the client's
 * process, and print the change of the counts over each. Adds both ends'
 * segments sent again and timeouts to `own`, the server's end's read from
 * the pipe `in`, and the keys left unanswered to `*unanswered`. Returns 0,
 * or -1 when a connection failed.
 */
static int run_client(const struct sockaddr_in *sa, int in, uint32_t *own, int *unanswered)
{
    uint32_t theirs[2];
    unsigned int rnd = seed;
    char who[32];
    int c, fd, status;

    for (c = 1; c <= conns; c++) {
        read_counts(&conn_before);
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0 || connect(fd, (const struct sockaddr *)sa, sizeof(*sa)) != 0) {
            say("tcplate: conn %d: connect: %s", c, strerror(errno));
            if (fd >= 0)
                close(fd);
            return -1;
        }
        status = drive(fd, c, &rnd, own);
        close(fd);
        if (status < 0)
            return -1;
        *unanswered += status;
        if (read(in, theirs, sizeof(theirs)) != (ssize_t)sizeof(theirs)) {
            say("tcplate: conn %d: the server ended", c);
            return -1;
        }
        own[0] += theirs[0];
        own[1] += theirs[1];
        read_counts(&conn_after);
        snprintf(who, sizeof(who), "conn %d", c);
        print_deltas(who, &conn_before, &conn_after);
    }
    return 0;
}

/**
 * Print the run's counts and judge them, reporting each assertion when
 * `case_id` names a case: every connection ran, `failed` is 0, and no key
 * was left unanswered; the loopback dropped nothing; and no end counted a
 * timeout in `own`. Returns the exit status, 0 when all three hold, else 1.
 */
static int judge_run(const char *case_id, int failed, int unanswered, const uint32_t *own)
{
    long long timeouts, retrans, drops;
    char detail[160];
    int ok = 1;

    timeouts = count_delta(&run_before, &run_after, "TcpExt.TCPTimeouts");
    retrans = count_delta(&run_before, &run_after, "Tcp.RetransSegs");
    drops = count_delta(&run_before, &run_after, "softnet.dropped") +
            count_delta(&run_before, &run_after, "lo.rx_drop") +
            count_delta(&run_before, &run_after, "lo.tx_drop");
    say("tcplate: run: the connections' own counts: segments sent again %u, timeouts %u; the "
        "machine's: RetransSegs %+lld, TCPTimeouts %+lld, loopback drops %+lld",
        own[0], own[1], retrans, timeouts, drops);
    snprintf(detail, sizeof(detail), "%s, %d keys unanswered",
             failed ? "a connection failed" : "every connection ran", unanswered);
    ok &= judge(case_id, "answers", !failed && unanswered == 0, detail);
    snprintf(detail, sizeof(detail), "the loopback dropped %lld", drops);
    ok &= judge(case_id, "lost-nothing", drops == 0, detail);
    snprintf(detail, sizeof(detail), "the connections counted %u timeouts, TCPTimeouts %+lld",
             own[1], timeouts);
    ok &= judge(case_id, "no-timeout", own[1] == 0, detail);
    if (case_id)
        report_end();
    if (ok) {
        say("TCPLATE OK");
        return 0;
    }
    say("TCPLATE FAIL: %d keys unanswered, %lld dropped, %u timeouts", unanswered, drops, own[1]);
    return 1;
}

/** Print the settings of the run. */
static void print_settings(void)
{
    int mode = read_text("/proc/sys/net/ipv4/tcp_mtu_probing") < 0 ? -1 : atoi(text);

    say("tcplate: %d connections of %d s, pictures %s of %d to %d KiB at %d a second for %d ms "
        "then a pause of %d ms, keys every %d to %d ms, answers of %d bytes, pictures "
        "acknowledged %s, %d ms to read a picture, TCP_NODELAY %s, tcp_mtu_probing %d, a clock's "
        "wake late by %d ms printed",
        conns, seconds, pictures ? "on" : "off", pic_min, pic_max, fps, on_ms, off_ms, key_min,
        key_max, answer_bytes, frame_acks ? "yes" : "no", decode_ms, nodelay ? "on" : "off", mode,
        stall_ms);
}

int main(int argc, char **argv)
{
    const char *case_id = report_case(environ, 0);
    int lfd, unanswered = 0, failed, status = 0, old_mtu = -1;
    int link[2];
    uint32_t own[2] = {0, 0};
    struct sockaddr_in sa;
    socklen_t slen = sizeof(sa);
    pid_t child;

    parse_options(argc, argv);
    run_t0 = now_us();
    if (case_id)
        report_begin(case_id);
    if (mtu_mode >= 0 && set_mtu_probing(mtu_mode, &old_mtu) != 0) {
        say("tcplate: tcp_mtu_probing: cannot set %d: %s", mtu_mode, strerror(errno));
        return 2;
    }
    print_settings();
    lfd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (lfd < 0 || bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(lfd, 4) != 0 ||
        getsockname(lfd, (struct sockaddr *)&sa, &slen) != 0 || pipe(link) != 0) {
        say("tcplate: listen: %s", strerror(errno));
        return 1;
    }
    start_clocks(lfd, link);
    read_counts(&run_before);
    child = fork();
    if (child < 0) {
        say("tcplate: fork: %s", strerror(errno));
        stop_clocks();
        return 1;
    }
    if (child == 0) {
        close(link[0]);
        run_server(lfd, link[1]);
    }
    close(lfd);
    close(link[1]);
    failed = run_client(&sa, link[0], own, &unanswered) != 0;
    if (failed)
        kill(child, SIGTERM);
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        failed = 1;
    stop_clocks();
    close(link[0]);
    read_counts(&run_after);
    print_deltas("run", &run_before, &run_after);
    if (mtu_mode >= 0 && set_mtu_probing(old_mtu, 0) != 0)
        say("tcplate: tcp_mtu_probing: cannot give back %d: %s", old_mtu, strerror(errno));
    return judge_run(case_id, failed, unanswered, own);
}
