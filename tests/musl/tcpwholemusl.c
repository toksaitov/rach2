/**
 * tcpwholemusl: check every byte of loopback TCP streams that two processes
 * write and read at once, with mixed calls, sizes and waits, under load.
 *
 * The parent makes two listeners, one IPv4 on 127.0.0.1 and one IPv6 on ::
 * that takes IPv4 too, and forks the server, which accepts on both. The
 * parent then opens N connections, each of one kind: an IPv4 socket to
 * 127.0.0.1, an IPv6 socket to ::ffff:127.0.0.1 on the IPv4 listener, as
 * a Java client reaches a .NET server that listens on 127.0.0.1, or an IPv4
 * socket to the dual-stack listener. Each end of each connection has a
 * writer thread and a reader thread, so that both directions carry data at
 * once. A writer sends a stream whose every byte is a function of the
 * connection, the direction and the byte's offset, in writes of 1 byte to
 * MAX KiB made by write, send, sendto, sendmsg or writev, the last two with
 * the range cut into up to eight buffers. A reader reads it in reads of 1
 * byte to 256 KiB made by read, recv, recvfrom, recvmsg, readv, a recv
 * with MSG_PEEK and then without it, MSG_WAITALL, or FIONREAD and then a
 * recv of exactly the bytes it gave, as Java's BufferedInputStream asks
 * available() after a short read and .NET's Socket.Available asks, and
 * compares each byte with the one expected at its offset. Now and then a
 * writer reads SIOCOUTQ and then SIOCOUTQNSD, the second never more than
 * the first, and at the end of input FIONREAD must give 0. A connection
 * is blocking, or nonblocking and waits with poll or with an
 * edge-triggered epoll, as .NET's sockets do.
 *
 * At the end each writer shuts its side and each reader reads to the end
 * of input, which must come after exactly the bytes its writer sent. The
 * first wrong byte ends the run with the connection, the direction, the
 * call, the offset, the bytes expected and read, and where in the stream
 * near it the bytes read belong, if anywhere: a negative distance is bytes
 * repeated, a positive one bytes lost.
 *
 * Options:
 *
 *   -c N         connections at once (8)
 *   -t SECONDS   how long the writers write (20)
 *   -k KINDS     the kinds of connection, a string of 4 (IPv4), m (IPv6
 *                to a mapped IPv4 address) and d (IPv4 to the dual-stack
 *                listener), given to the connections in turn (4md)
 *   -n WAITS     the waits, a string of b (blocking), p (poll) and e
 *                (edge-triggered epoll), given in turn (bpe)
 *   -x KIB       the largest write, at most 4096 (1024)
 *   -b N         threads that only spin, beside the streams (0)
 *   -s SEED      the seed of every choice (1)
 *   -w SECONDS   give up when no stream has moved for this long; 0 waits
 *                for ever (0)
 *   -p PCT:MS    after a read, a reader sleeps up to MS ms with a chance
 *                of PCT in 100, so that its peer meets a full window (0:0)
 *   -r           give every other connection's ends a SO_RCVBUF and a
 *                SO_SNDBUF of 4 to 256 KiB, chosen at random
 *   -g USEC      each process signals one of its stream threads at random
 *                every USEC microseconds, SIGUSR1 with SA_RESTART and
 *                SIGUSR2 without it in turn, as .NET's collector signals
 *                every thread it stops; 0 sends none (0)
 *   -f MS        each process forks a child that exits at once every MS
 *                milliseconds, so that the readers' buffers turn
 *                copy-on-write while reads fill them; 0 forks none (0)
 *   -q N         set /proc/sys/net/core/netdev_max_backlog to N for the
 *                run and give the old value back at its end, root only, so
 *                that the loopback drops datagrams and TCP recovers them:
 *                its retransmissions, out-of-order data and SACK carry the
 *                stream; -1 leaves it (-1)
 *
 * It prints "TCPWHOLE OK" with the bytes moved and the calls made and
 * exits 0, "TCPWHOLE FAIL: WHAT" and exits 1, or exits 2 for a refused
 * option. It builds against musl for Rach2, which stages it as
 * /musl/tcpwholemusl, and against a Linux host's C library, `cc -O2
 * -pthread -o tcpwhole tests/musl/tcpwholemusl.c`.
 */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SIOCOUTQNSD
#define SIOCOUTQNSD 0x894B /* the bytes not yet sent, Linux's linux/sockios.h */
#endif

#define MAX_CONNS  64
#define READ_MAX   (256 * 1024)
#define NEAR_SPAN  (8u * 1024u * 1024u) /* how far a misplaced byte is sought */
#define DIR_UP     0                    /* client to server */
#define DIR_DOWN   1                    /* server to client */
#define CALL_KINDS 8

static const char *const write_names[] = {"write", "send", "sendto", "sendmsg", "writev"};
static const char *const read_names[] = {"read",  "recv", "recvfrom", "recvmsg",
                                         "readv", "peek", "waitall",  "fionread"};

/* What both processes share, in a mapping made before the fork. */
struct stream {
    volatile uint64_t written; /* bytes its writer has had accepted */
    volatile uint64_t read;    /* bytes its reader has checked */
    volatile int done;         /* 1 once the reader met the end of input */
};
struct shared {
    struct stream s[MAX_CONNS][2];
    volatile int failed;
    volatile uint64_t writes[5];
    volatile uint64_t reads[CALL_KINDS];
};

struct end {
    int conn;
    int fd;
    int wait; /* 'b', 'p' or 'e' */
    int wdir; /* the direction this end writes */
    int epw;  /* the writer's epoll, for 'e' */
    int epr;  /* the reader's epoll, for 'e' */
    uint64_t rng;
};

static struct shared *sh;
static int conns = 8, seconds = 20, spinners = 0, stall_secs = 0;
static const char *kinds = "4md", *waits = "bpe";
static uint32_t write_max = 1024u * 1024u;
static uint64_t seed = 1;
static int pause_pct, pause_ms, small_bufs, signal_us, fork_ms, backlog = -1;
#define BACKLOG_FILE "/proc/sys/net/core/netdev_max_backlog"
/* The stream threads of this process, which the signaller picks from. */
static pthread_t streams[2 * MAX_CONNS];
static volatile int nstreams;
static volatile uint64_t signals_sent, forks_made;
static volatile int stop_writing, stop_spinning;

/** splitmix64's step: a well-mixed 64-bit value of `x`. */
static uint64_t mix(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

/** Advance the generator `state` and return a value below `n`, or 0 for
 * an `n` of 0. */
static uint32_t rnd(uint64_t *state, uint32_t n)
{
    *state = mix(*state);
    return n ? (uint32_t)(*state % n) : 0;
}

/** The byte at offset `off` of direction `dir` of connection `conn`. */
static uint8_t stream_byte(int conn, int dir, uint64_t off)
{
    uint64_t v = mix(seed ^ ((uint64_t)conn << 40) ^ ((uint64_t)dir << 39) ^ (off >> 3));

    return (uint8_t)(v >> (8 * (off & 7)));
}

/** Fill `buf` with the `n` bytes of direction `dir` of connection `conn`
 * from offset `off`, eight bytes to a mix. */
static void stream_fill(uint8_t *buf, int conn, int dir, uint64_t off, uint32_t n)
{
    uint32_t i = 0;

    while (i < n) {
        uint64_t v = mix(seed ^ ((uint64_t)conn << 40) ^ ((uint64_t)dir << 39) ^ ((off + i) >> 3));
        uint32_t b = (uint32_t)((off + i) & 7);

        for (; b < 8 && i < n; b++, i++) {
            buf[i] = (uint8_t)(v >> (8 * b));
        }
    }
}

/** The index of the first byte of `buf` that is not the stream's, or -1. */
static long stream_diff(const uint8_t *buf, int conn, int dir, uint64_t off, uint32_t n)
{
    uint8_t want[4096];
    uint32_t at = 0;

    while (at < n) {
        uint32_t k = n - at < sizeof want ? n - at : (uint32_t)sizeof want;

        stream_fill(want, conn, dir, off + at, k);
        if (memcmp(want, buf + at, k) != 0) {
            uint32_t i;

            for (i = 0; i < k; i++) {
                if (want[i] != buf[at + i]) {
                    return (long)(at + i);
                }
            }
        }
        at += k;
    }
    return -1;
}

static void show_counts(void);
static void backlog_restore(void);
static pid_t parent_pid;

static void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));

/** Print the first failure of either process, with the stack's counts, and
 * end this one; the parent gives the backlog back first. */
static void fail(const char *fmt, ...)
{
    va_list ap;
    char line[1024];

    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (__sync_lock_test_and_set(&sh->failed, 1) == 0) {
        show_counts();
        printf("TCPWHOLE FAIL: %s\n", line);
        fflush(stdout);
    }
    if (getpid() == parent_pid) {
        backlog_restore();
    }
    _exit(1);
}

/* A read that returned bytes, as `report` describes it. */
struct readout {
    const char *call;   /* the call's name */
    uint32_t asked;     /* the bytes it asked for */
    uint64_t off;       /* the stream's offset of its first byte */
    const uint8_t *buf; /* the bytes it read */
    uint32_t n;         /* how many it read */
};

/**
 * Report the wrong byte at `bad` of the read `ro` on direction `dir` of
 * `e`, with where its run of 16 bytes lies in the stream near it, and fail.
 */
static void report(const struct end *e, int dir, const struct readout *ro, long bad)
{
    const uint8_t *buf = ro->buf;
    uint32_t n = ro->n;
    uint64_t off = ro->off;
    char got[3 * 16 + 1], want[3 * 16 + 1], near[96];
    uint64_t at = off + (uint64_t)bad, lo, hi, p;
    uint32_t k = n - (uint32_t)bad < 16 ? n - (uint32_t)bad : 16, i, zeros = 0;

    for (i = 0; i < 16; i++) {
        if (i < k) {
            sprintf(got + 3 * i, "%02x ", buf[bad + i]);
        } else {
            strcpy(got + 3 * i, "-- ");
        }
        sprintf(want + 3 * i, "%02x ", stream_byte(e->conn, dir, at + i));
    }
    for (i = (uint32_t)bad; i < n && buf[i] == 0; i++) {
        zeros++;
    }
    strcpy(near, "found nowhere within 8 MiB");
    lo = at > NEAR_SPAN ? at - NEAR_SPAN : 0;
    hi = at + NEAR_SPAN;
    for (p = lo; k >= 8 && p < hi; p++) {
        for (i = 0; i < k && stream_byte(e->conn, dir, p + i) == buf[bad + i]; i++) {
        }
        if (i == k) {
            snprintf(near, sizeof near, "belongs at offset %llu, distance %lld",
                     (unsigned long long)p, (long long)(p - at));
            break;
        }
    }
    fail("conn %d (%c, %c) dir %s: %s of %u read %u, byte %ld at offset %llu wrong; "
         "read %s; expected %s; %u zero bytes from there; %s",
         e->conn, kinds[e->conn % strlen(kinds)], e->wait, dir == DIR_UP ? "up" : "down", ro->call,
         ro->asked, n, bad, (unsigned long long)at, got, want, zeros, near);
}

/** Wait until `fd` can be read (`out` 0) or written (`out` 1). */
static void wait_ready(const struct end *e, int out)
{
    if (e->wait == 'e') {
        struct epoll_event ev;
        int r;

        do {
            r = epoll_wait(out ? e->epw : e->epr, &ev, 1, -1);
        } while (r < 0 && errno == EINTR);
        if (r < 0) {
            fail("conn %d: epoll_wait: %s", e->conn, strerror(errno));
        }
    } else {
        struct pollfd p;
        int r;

        p.fd = e->fd;
        p.events = out ? POLLOUT : POLLIN;
        p.revents = 0;
        do {
            r = poll(&p, 1, -1);
        } while (r < 0 && errno == EINTR);
        if (r < 0) {
            fail("conn %d: poll: %s", e->conn, strerror(errno));
        }
    }
}

/** Cut `n` bytes at `buf` into up to eight buffers at random. */
static int cut(struct iovec *iov, uint8_t *buf, uint32_t n, uint64_t *rng)
{
    int count = 1 + (int)rnd(rng, 8), i;
    uint32_t left = n;

    for (i = 0; i < count - 1 && left > 1; i++) {
        uint32_t len = 1 + rnd(rng, left - 1);

        iov[i].iov_base = buf;
        iov[i].iov_len = len;
        buf += len;
        left -= len;
    }
    iov[i].iov_base = buf;
    iov[i].iov_len = left;
    return i + 1;
}

/** Write `n` bytes at `buf` to the socket of `e` by the call `call`
 * names in write_names; returns what the call returned. */
static ssize_t write_call(struct end *e, int call, uint8_t *buf, uint32_t n)
{
    int flags = MSG_NOSIGNAL;
    struct iovec iov[8];
    struct msghdr m;

    switch (call) {
    case 0:
        return write(e->fd, buf, n);
    case 1:
        return send(e->fd, buf, n, flags);
    case 2:
        return sendto(e->fd, buf, n, flags, NULL, 0);
    case 3:
        memset(&m, 0, sizeof m);
        m.msg_iov = iov;
        m.msg_iovlen = (size_t)cut(iov, buf, n, &e->rng);
        return sendmsg(e->fd, &m, flags);
    default:
        return writev(e->fd, iov, cut(iov, buf, n, &e->rng));
    }
}

/** Check the send queue of `e`: SIOCOUTQ, then SIOCOUTQNSD, which, with no
 * other writer, can only have shrunk since and so is no more than it. */
static void check_outq(const struct end *e)
{
    int outq = -1, unsent = -1;

    if (ioctl(e->fd, TIOCOUTQ, &outq) != 0 || ioctl(e->fd, SIOCOUTQNSD, &unsent) != 0) {
        fail("conn %d: TIOCOUTQ or SIOCOUTQNSD: %s", e->conn, strerror(errno));
    }
    if (outq < 0 || unsent < 0 || unsent > outq) {
        fail("conn %d: SIOCOUTQ gave %d, then SIOCOUTQNSD %d", e->conn, outq, unsent);
    }
}

/** The size of the next write: mostly small, at times up to -x's KiB. */
static uint32_t write_size(uint64_t *rng)
{
    uint32_t p = rnd(rng, 100);

    if (p < 40) {
        return 1 + rnd(rng, 64);
    }
    if (p < 70) {
        return 65 + rnd(rng, 4096 - 64);
    }
    if (p < 90 || write_max <= 65536) {
        return 4097 + rnd(rng, 65536 - 4096);
    }
    return 65537 + rnd(rng, write_max - 65536);
}

/** The writer of one end: write the stream in writes of mixed calls and
 * sizes until the run's seconds end, then shut the sending side. */
static void *writer(void *arg)
{
    struct end *e = (struct end *)arg;
    struct stream *s = &sh->s[e->conn][e->wdir];
    uint8_t *buf = malloc(write_max);
    uint64_t off = 0;

    if (!buf) {
        fail("conn %d: no memory for the writer", e->conn);
    }
    while (!stop_writing) {
        uint32_t n = write_size(&e->rng), sent = 0;

        stream_fill(buf, e->conn, e->wdir, off, n);
        while (sent < n) {
            int call = (int)rnd(&e->rng, 5);
            ssize_t r = write_call(e, call, buf + sent, n - sent);

            if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && e->wait != 'b') {
                wait_ready(e, 1);
                continue;
            }
            if (r < 0 && errno == EINTR) {
                continue;
            }
            if (r <= 0) {
                fail("conn %d dir %s: %s of %u at offset %llu: %s", e->conn,
                     e->wdir == DIR_UP ? "up" : "down", write_names[call], n - sent,
                     (unsigned long long)off, r < 0 ? strerror(errno) : "returned 0");
            }
            if ((uint32_t)r > n - sent) {
                fail("conn %d: %s of %u returned %zd", e->conn, write_names[call], n - sent, r);
            }
            sent += (uint32_t)r;
            off += (uint64_t)r;
            s->written = off;
            __sync_fetch_and_add(&sh->writes[call], 1);
            if (rnd(&e->rng, 8) == 0) {
                check_outq(e);
            }
        }
    }
    if (shutdown(e->fd, SHUT_WR) != 0) {
        fail("conn %d: shutdown: %s", e->conn, strerror(errno));
    }
    free(buf);
    return NULL;
}

/** The size of the next read: mostly small, at times up to READ_MAX. */
static uint32_t read_size(uint64_t *rng)
{
    uint32_t p = rnd(rng, 100);

    if (p < 30) {
        return 1 + rnd(rng, 16);
    }
    if (p < 60) {
        return 17 + rnd(rng, 4096 - 16);
    }
    if (p < 90) {
        return 4097 + rnd(rng, 65536 - 4096);
    }
    return 65537 + rnd(rng, READ_MAX - 65536);
}

/**
 * Read up to `n` bytes into `buf` from the socket of `e` by the call `call`
 * names in read_names, failing the run when a peek or FIONREAD and the
 * read after it disagree; `spare` takes the peeked bytes. Returns what the
 * read returned.
 */
static ssize_t read_call(struct end *e, int call, uint8_t *buf, uint32_t n, uint8_t *spare)
{
    int flags = e->wait == 'b' ? 0 : MSG_DONTWAIT;
    struct iovec iov[8];
    struct msghdr m;
    ssize_t r, again;
    int avail;

    switch (call) {
    case 0:
        return read(e->fd, buf, n);
    case 1:
        return recv(e->fd, buf, n, flags);
    case 2:
        return recvfrom(e->fd, buf, n, flags, NULL, NULL);
    case 3:
        memset(&m, 0, sizeof m);
        m.msg_iov = iov;
        m.msg_iovlen = (size_t)cut(iov, buf, n, &e->rng);
        return recvmsg(e->fd, &m, flags);
    case 4:
        return readv(e->fd, iov, cut(iov, buf, n, &e->rng));
    case 7:
        /* FIONREAD's bytes are there: a read of them takes them all. */
        if (ioctl(e->fd, FIONREAD, &avail) != 0) {
            fail("conn %d: FIONREAD: %s", e->conn, strerror(errno));
        }
        if (avail < 0) {
            fail("conn %d: FIONREAD gave %d", e->conn, avail);
        }
        if (avail == 0) {
            return recv(e->fd, buf, n, flags);
        }
        r = recv(e->fd, buf, (uint32_t)avail < n ? (size_t)avail : n, flags);
        if (r != ((uint32_t)avail < n ? avail : (ssize_t)n)) {
            fail("conn %d: FIONREAD gave %d, then a read of %u took %zd (%s)", e->conn, avail,
                 (uint32_t)avail < n ? (uint32_t)avail : n, r, r < 0 ? strerror(errno) : "short");
        }
        return r;
    case 5:
        /* What a peek shows must be what the read after it takes. */
        r = recv(e->fd, spare, n, flags | MSG_PEEK);
        if (r <= 0) {
            return r;
        }
        again = recv(e->fd, buf, (size_t)r, flags);
        if (again != r) {
            fail("conn %d: peeked %zd, then read %zd (%s)", e->conn, r, again,
                 again < 0 ? strerror(errno) : "short");
        }
        if (memcmp(spare, buf, (size_t)r) != 0) {
            fail("conn %d: the %zd bytes peeked differ from those read after", e->conn, r);
        }
        return r;
    default:
        return recv(e->fd, buf, n, e->wait == 'b' ? MSG_WAITALL : flags);
    }
}

/** The reader of one end: read the peer's stream in reads of mixed calls
 * and sizes, check every byte, and at the end of input check that FIONREAD
 * gives 0. */
static void *reader(void *arg)
{
    struct end *e = (struct end *)arg;
    int dir = !e->wdir;
    struct stream *s = &sh->s[e->conn][dir];
    uint8_t *buf = malloc(READ_MAX), *spare = malloc(READ_MAX);
    uint64_t off = 0;

    if (!buf || !spare) {
        fail("conn %d: no memory for the reader", e->conn);
    }
    for (;;) {
        uint32_t n = read_size(&e->rng);
        int call = (int)rnd(&e->rng, CALL_KINDS);
        ssize_t r = read_call(e, call, buf, n, spare);
        long bad;

        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && e->wait != 'b') {
            wait_ready(e, 0);
            continue;
        }
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r < 0) {
            fail("conn %d dir %s: %s of %u at offset %llu: %s", e->conn,
                 dir == DIR_UP ? "up" : "down", read_names[call], n, (unsigned long long)off,
                 strerror(errno));
        }
        if ((uint32_t)r > n) {
            fail("conn %d: %s of %u returned %zd", e->conn, read_names[call], n, r);
        }
        __sync_fetch_and_add(&sh->reads[call], 1);
        if (r == 0) {
            int left = -1;

            if (ioctl(e->fd, FIONREAD, &left) != 0 || left != 0) {
                fail("conn %d: FIONREAD at the end of input gave %d (%s)", e->conn, left,
                     strerror(errno));
            }
            break;
        }
        bad = stream_diff(buf, e->conn, dir, off, (uint32_t)r);
        if (bad >= 0) {
            struct readout ro;

            ro.call = read_names[call];
            ro.asked = n;
            ro.off = off;
            ro.buf = buf;
            ro.n = (uint32_t)r;
            report(e, dir, &ro, bad);
        }
        off += (uint64_t)r;
        s->read = off;
        if (pause_pct > 0 && (int)rnd(&e->rng, 100) < pause_pct) {
            /* interval: a reader pauses so that its peer meets a full window */
            usleep(1000u * (1 + rnd(&e->rng, (uint32_t)pause_ms)));
        }
    }
    s->done = 1;
    free(buf);
    free(spare);
    return NULL;
}

/** The handler of -g's signals, which only interrupts a call. */
static void on_signal(int sig)
{
    (void)sig;
}

/** Signal a stream thread at random every `signal_us` microseconds while
 * the writers write, and fork a child that exits at once every `fork_ms`
 * milliseconds; one thread does both, each on its own clock. */
static void *disturber(void *arg)
{
    uint64_t rng = mix(seed ^ (uint64_t)(uintptr_t)arg), next_fork = 0, now = 0;
    uint32_t step = signal_us > 0 ? (uint32_t)signal_us : 1000u;
    int flip = 0;

    while (!stop_writing) {
        usleep(step); /* interval: the disturber signals and forks on its clock */
        now += step;
        if (signal_us > 0 && nstreams > 0) {
            pthread_kill(streams[rnd(&rng, (uint32_t)nstreams)], flip ? SIGUSR2 : SIGUSR1);
            flip = !flip;
            signals_sent++;
        }
        if (fork_ms > 0 && now >= next_fork) {
            pid_t pid = fork();

            if (pid == 0) {
                _exit(0);
            }
            if (pid > 0) {
                while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
                }
                forks_made++;
            }
            next_fork = now + 1000u * (uint64_t)fork_ms;
        }
    }
    return NULL;
}

/** Install the handlers -g's signals run and start the disturber when
 * -g or -f asks for one. */
static void start_disturber(pthread_t *t, int which)
{
    struct sigaction sa;

    if (signal_us <= 0 && fork_ms <= 0) {
        return;
    }
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);
    sa.sa_flags = 0;
    sigaction(SIGUSR2, &sa, NULL);
    if (pthread_create(t, NULL, disturber, (void *)(uintptr_t)(which + 1)) != 0) {
        fail("pthread_create of the disturber");
    }
}

/** A thread of -b's that only spins until the run ends. */
static void *spinner(void *arg)
{
    volatile uint64_t x = 0;

    (void)arg;
    while (!stop_spinning) {
        x++;
    }
    return NULL;
}

/** Make the socket of `e` what its wait asks and start its two threads. */
static void start_end(struct end *e, pthread_t *th)
{
    int one = 1, i;

    if (e->wait != 'b') {
        int fl = fcntl(e->fd, F_GETFL);

        if (fl < 0 || fcntl(e->fd, F_SETFL, fl | O_NONBLOCK) != 0) {
            fail("conn %d: O_NONBLOCK: %s", e->conn, strerror(errno));
        }
    }
    if (e->wait == 'e') {
        struct epoll_event ev;

        e->epw = epoll_create1(EPOLL_CLOEXEC);
        e->epr = epoll_create1(EPOLL_CLOEXEC);
        memset(&ev, 0, sizeof ev);
        ev.events = EPOLLOUT | EPOLLET;
        if (e->epw < 0 || e->epr < 0 || epoll_ctl(e->epw, EPOLL_CTL_ADD, e->fd, &ev) != 0) {
            fail("conn %d: epoll: %s", e->conn, strerror(errno));
        }
        ev.events = EPOLLIN | EPOLLRDHUP | EPOLLET;
        if (epoll_ctl(e->epr, EPOLL_CTL_ADD, e->fd, &ev) != 0) {
            fail("conn %d: epoll: %s", e->conn, strerror(errno));
        }
    }
    if (rnd(&e->rng, 2)) {
        (void)setsockopt(e->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    }
    if (small_bufs && e->conn % 2 == 1) {
        int rcv = (int)(4096 + rnd(&e->rng, 252 * 1024)),
            snd = (int)(4096 + rnd(&e->rng, 252 * 1024));

        if (setsockopt(e->fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv) != 0 ||
            setsockopt(e->fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd) != 0) {
            fail("conn %d: SO_RCVBUF or SO_SNDBUF: %s", e->conn, strerror(errno));
        }
    }
    for (i = 0; i < 2; i++) {
        struct end *copy = malloc(sizeof *copy);

        if (!copy) {
            fail("conn %d: no memory", e->conn);
        }
        *copy = *e;
        copy->rng = mix(e->rng ^ (uint64_t)(i + 1));
        if (pthread_create(&th[i], NULL, i ? reader : writer, copy) != 0) {
            fail("conn %d: pthread_create", e->conn);
        }
        streams[nstreams] = th[i];
        __sync_synchronize();
        nstreams++;
    }
}

/** Write (`out` 1) or read (`out` 0) all `n` bytes of the connection's id
 * at `buf`, or fail the run. */
static void full_io(int fd, void *buf, size_t n, int out)
{
    size_t done = 0;

    while (done < n) {
        ssize_t r =
            out ? write(fd, (char *)buf + done, n - done) : read(fd, (char *)buf + done, n - done);

        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            fail("the connection's id: %s", r < 0 ? strerror(errno) : "end of input");
        }
        done += (size_t)r;
    }
}

/** The server: accept every connection on either listener, read its id,
 * and run its end. */
static void serve(int l4, int l6)
{
    pthread_t th[MAX_CONNS][2], dist;
    struct end e;
    int got = 0, i;

    while (got < conns) {
        struct pollfd p[2];
        int k;

        p[0].fd = l4;
        p[1].fd = l6;
        p[0].events = p[1].events = POLLIN;
        if (poll(p, 2, -1) < 0) {
            if (errno == EINTR) {
                continue;
            }
            fail("server: poll: %s", strerror(errno));
        }
        for (k = 0; k < 2; k++) {
            uint32_t id;
            int fd;

            if (!(p[k].revents & POLLIN)) {
                continue;
            }
            fd = accept(p[k].fd, NULL, NULL);
            if (fd < 0) {
                fail("server: accept: %s", strerror(errno));
            }
            full_io(fd, &id, sizeof id, 0);
            if (id >= (uint32_t)conns) {
                fail("server: connection id %u", id);
            }
            memset(&e, 0, sizeof e);
            e.conn = (int)id;
            e.fd = fd;
            e.wait = waits[id % strlen(waits)];
            e.wdir = DIR_DOWN;
            e.rng = mix(seed ^ 0x5E7Eull ^ ((uint64_t)id << 20));
            start_end(&e, th[id]);
            got++;
        }
    }
    start_disturber(&dist, 1);
    sleep((unsigned)seconds); /* interval: the writers write for the run's seconds */
    stop_writing = 1;
    if (signal_us > 0 || fork_ms > 0) {
        pthread_join(dist, NULL);
    }
    for (i = 0; i < conns; i++) {
        pthread_join(th[i][0], NULL);
        pthread_join(th[i][1], NULL);
    }
    if (signal_us > 0 || fork_ms > 0) {
        printf("tcpwhole: server sent %llu signals and made %llu forks\n",
               (unsigned long long)signals_sent, (unsigned long long)forks_made);
    }
    _exit(0);
}

/** Connect connection `id` of the kind `kind`, 4, m or d, to the IPv4
 * listener at port `p4` or the dual-stack one at `p6`; returns its socket. */
static int connect_kind(int id, int kind, uint16_t p4, uint16_t p6)
{
    struct sockaddr_in a4;
    struct sockaddr_in6 a6;
    int fd;

    memset(&a4, 0, sizeof a4);
    a4.sin_family = AF_INET;
    a4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (kind == 'm') {
        memset(&a6, 0, sizeof a6);
        a6.sin6_family = AF_INET6;
        a6.sin6_port = htons(p4);
        a6.sin6_addr.s6_addr[10] = 0xff;
        a6.sin6_addr.s6_addr[11] = 0xff;
        memcpy(&a6.sin6_addr.s6_addr[12], &a4.sin_addr, 4);
        fd = socket(AF_INET6, SOCK_STREAM, 0);
        if (fd < 0 || connect(fd, (struct sockaddr *)&a6, sizeof a6) != 0) {
            fail("conn %d: connect to ::ffff:127.0.0.1: %s", id, strerror(errno));
        }
        return fd;
    }
    a4.sin_port = htons(kind == 'd' ? p6 : p4);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a4, sizeof a4) != 0) {
        fail("conn %d: connect to 127.0.0.1: %s", id, strerror(errno));
    }
    return fd;
}

/** Make a listener of `family` on the loopback, the IPv6 one on :: taking
 * IPv4 too, and store its port in `*port`; returns its socket. */
static int listener(int family, uint16_t *port)
{
    int fd = socket(family, SOCK_STREAM, 0), off = 0;
    struct sockaddr_storage ss;
    socklen_t len;

    if (fd < 0) {
        fail("socket: %s", strerror(errno));
    }
    memset(&ss, 0, sizeof ss);
    if (family == AF_INET) {
        struct sockaddr_in *a = (struct sockaddr_in *)&ss;

        a->sin_family = AF_INET;
        a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        len = sizeof *a;
    } else {
        struct sockaddr_in6 *a = (struct sockaddr_in6 *)&ss;

        a->sin6_family = AF_INET6;
        a->sin6_addr = in6addr_any;
        len = sizeof *a;
        if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off) != 0) {
            fail("IPV6_V6ONLY: %s", strerror(errno));
        }
    }
    if (bind(fd, (struct sockaddr *)&ss, len) != 0 || listen(fd, MAX_CONNS) != 0 ||
        getsockname(fd, (struct sockaddr *)&ss, &len) != 0) {
        fail("listener: %s", strerror(errno));
    }
    *port = ntohs(family == AF_INET ? ((struct sockaddr_in *)&ss)->sin_port
                                    : ((struct sockaddr_in6 *)&ss)->sin6_port);
    return fd;
}

/** Print the TCP lines of /proc/net/snmp and /proc/net/netstat, for the
 * record of what the stack did: segments sent again, timeouts, drops. */
static void show_counts(void)
{
    static const char *const files[] = {"/proc/net/snmp", "/proc/net/netstat"};
    char line[4096];
    unsigned i;

    for (i = 0; i < 2; i++) {
        FILE *f = fopen(files[i], "r");

        while (f && fgets(line, sizeof line, f)) {
            if (strncmp(line, "Tcp:", 4) == 0 || strncmp(line, "TcpExt:", 7) == 0) {
                printf("tcpwhole: %s", line);
            }
        }
        if (f) {
            fclose(f);
        }
    }
}

/** Print the usage and return the status for a refused option. */
static int usage(void)
{
    fprintf(stderr, "usage: tcpwholemusl [-c N] [-t SECONDS] [-k 4md] [-n bpe] [-x KIB] [-b N] "
                    "[-s SEED] [-w SECONDS] [-p PCT:MS] [-r] [-g USEC] [-f MS] [-q N]\n");
    return 2;
}

/* The value -q replaced, which the end of the run gives back; -1 for none. */
static int old_backlog = -1;

/** Write `v` to BACKLOG_FILE and return the value it held. */
static int sysctl_swap(int v)
{
    FILE *f = fopen(BACKLOG_FILE, "r+");
    int old;

    if (!f || fscanf(f, "%d", &old) != 1 || fseek(f, 0, SEEK_SET) != 0 ||
        fprintf(f, "%d\n", v) < 0 || fclose(f) != 0) {
        printf("TCPWHOLE FAIL: %s: %s\n", BACKLOG_FILE, strerror(errno));
        exit(1);
    }
    return old;
}

/** Give back the backlog -q replaced, at the end of the parent's run. */
static void backlog_restore(void)
{
    if (old_backlog >= 0) {
        (void)sysctl_swap(old_backlog);
        old_backlog = -1;
    }
}

/** The bytes every stream has moved, for the watch on stalls. */
static uint64_t progress(void)
{
    uint64_t sum = 0;
    int i;

    for (i = 0; i < conns; i++) {
        sum += sh->s[i][0].read + sh->s[i][1].read + sh->s[i][0].written + sh->s[i][1].written;
    }
    return sum;
}

/** Whether the options read are within their ranges. */
static int options_valid(void)
{
    return conns >= 1 && conns <= MAX_CONNS && seconds >= 1 && *kinds && *waits && signal_us >= 0 &&
           fork_ms >= 0 && write_max >= 65536 && write_max <= 4096u * 1024u && spinners >= 0 &&
           strspn(kinds, "4md") == strlen(kinds) && strspn(waits, "bpe") == strlen(waits);
}

/** Read the options into their globals; returns 0, or usage()'s 2 for an
 * option refused. */
static int parse_options(int argc, char **argv)
{
    int c;

    while ((c = getopt(argc, argv, "c:t:k:n:x:b:s:w:p:rg:f:q:")) != -1) {
        switch (c) {
        case 'c':
            conns = atoi(optarg);
            break;
        case 't':
            seconds = atoi(optarg);
            break;
        case 'k':
            kinds = optarg;
            break;
        case 'n':
            waits = optarg;
            break;
        case 'x':
            write_max = (uint32_t)atoi(optarg) * 1024u;
            break;
        case 'b':
            spinners = atoi(optarg);
            break;
        case 's':
            seed = strtoull(optarg, NULL, 0);
            break;
        case 'w':
            stall_secs = atoi(optarg);
            break;
        case 'p':
            if (sscanf(optarg, "%d:%d", &pause_pct, &pause_ms) != 2 || pause_pct < 0 ||
                pause_pct > 100 || pause_ms < 1) {
                return usage();
            }
            break;
        case 'r':
            small_bufs = 1;
            break;
        case 'g':
            signal_us = atoi(optarg);
            break;
        case 'f':
            fork_ms = atoi(optarg);
            break;
        case 'q':
            backlog = atoi(optarg);
            break;
        default:
            return usage();
        }
    }
    return options_valid() ? 0 : usage();
}

/** Open the client's end of every connection, send the server its id and
 * start its two threads, whose handles go to `th`. */
static void connect_all(pthread_t th[][2], uint16_t p4, uint16_t p6)
{
    int i;

    for (i = 0; i < conns; i++) {
        struct end e;
        uint32_t id = (uint32_t)i;

        memset(&e, 0, sizeof e);
        e.conn = i;
        e.fd = connect_kind(i, kinds[i % strlen(kinds)], p4, p6);
        e.wait = waits[i % strlen(waits)];
        e.wdir = DIR_UP;
        e.rng = mix(seed ^ 0xC11Eull ^ ((uint64_t)i << 20));
        full_io(e.fd, &id, sizeof id, 1);
        start_end(&e, th[i]);
    }
}

/** Print how far each stream got and fail the run, after -w's seconds
 * with no stream moving. */
static void fail_stalled(pid_t server)
{
    int k;

    for (k = 0; k < conns; k++) {
        printf("tcpwhole: conn %d up %llu of %llu%s, down %llu of %llu%s\n", k,
               (unsigned long long)sh->s[k][0].read, (unsigned long long)sh->s[k][0].written,
               sh->s[k][0].done ? " done" : "", (unsigned long long)sh->s[k][1].read,
               (unsigned long long)sh->s[k][1].written, sh->s[k][1].done ? " done" : "");
    }
    kill(server, SIGKILL);
    fail("no stream moved for %d s", stall_secs);
}

/**
 * Wait, once the writers have stopped, until every reader of either process
 * has reached the end of its input. Returns 0 then, or 1 after a failure in
 * either process, with the server killed and the backlog given back; with
 * -w, fails the run when no stream moves for its seconds.
 */
static int wait_streams(pid_t server)
{
    uint64_t last = progress();
    int idle = 0, status;

    for (;;) {
        int left = 0, k;

        for (k = 0; k < conns; k++) {
            left += !sh->s[k][0].done + !sh->s[k][1].done;
        }
        if (sh->failed) {
            kill(server, SIGKILL);
            waitpid(server, &status, 0);
            backlog_restore();
            return 1;
        }
        if (left == 0) {
            return 0;
        }
        sleep(1); /* interval: the streams' progress is looked at again every second */
        if (progress() != last) {
            last = progress();
            idle = 0;
        } else if (stall_secs > 0 && ++idle >= stall_secs) {
            fail_stalled(server);
        }
    }
}

/**
 * Reap the server, check that every stream's reader read all its writer
 * wrote, and print the calls made and the stack's counts. Returns the
 * exit status.
 */
static int finish(pid_t server)
{
    uint64_t moved = 0;
    int i, d, status;

    backlog_restore();
    if (waitpid(server, &status, 0) != server || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (!sh->failed) {
            printf("TCPWHOLE FAIL: the server ended with status %#x\n", status);
        }
        return 1;
    }
    for (i = 0; i < conns; i++) {
        for (d = 0; d < 2; d++) {
            if (sh->s[i][d].read != sh->s[i][d].written) {
                fail("conn %d dir %s: the end of input came after %llu bytes of %llu", i,
                     d == DIR_UP ? "up" : "down", (unsigned long long)sh->s[i][d].read,
                     (unsigned long long)sh->s[i][d].written);
            }
            moved += sh->s[i][d].read;
        }
    }
    printf("tcpwhole: writes");
    for (i = 0; i < 5; i++) {
        printf(" %s %llu", write_names[i], (unsigned long long)sh->writes[i]);
    }
    printf("; reads");
    for (i = 0; i < CALL_KINDS; i++) {
        printf(" %s %llu", read_names[i], (unsigned long long)sh->reads[i]);
    }
    printf("\n");
    if (signal_us > 0 || fork_ms > 0) {
        printf("tcpwhole: client sent %llu signals and made %llu forks\n",
               (unsigned long long)signals_sent, (unsigned long long)forks_made);
    }
    show_counts();
    printf("TCPWHOLE OK %llu bytes\n", (unsigned long long)moved);
    return 0;
}

/** Start the server and the client's connections, let the writers write
 * for -t's seconds, then wait for every stream's end and judge it. */
int main(int argc, char **argv)
{
    pthread_t th[MAX_CONNS][2], *spin = NULL, dist;
    uint16_t p4, p6;
    int l4, l6, i, rc;
    pid_t server;

    rc = parse_options(argc, argv);
    if (rc != 0) {
        return rc;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    sh = mmap(NULL, sizeof *sh, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (sh == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    memset(sh, 0, sizeof *sh);
    parent_pid = getpid();
    if (backlog >= 0) {
        old_backlog = sysctl_swap(backlog);
    }
    l4 = listener(AF_INET, &p4);
    l6 = listener(AF_INET6, &p6);
    printf("tcpwhole: %d connections of kinds %s and waits %s for %d s, writes up to %u KiB, "
           "%d spinners, seed %llu, pauses %d:%d%s, signals every %d us, forks every %d ms\n",
           conns, kinds, waits, seconds, write_max / 1024u, spinners, (unsigned long long)seed,
           pause_pct, pause_ms, small_bufs ? ", small buffers" : "", signal_us, fork_ms);
    server = fork();
    if (server < 0) {
        perror("fork");
        return 1;
    }
    if (server == 0) {
        serve(l4, l6);
    }
    close(l4);
    close(l6);
    if (spinners > 0) {
        spin = calloc((size_t)spinners, sizeof *spin);
        for (i = 0; spin && i < spinners; i++) {
            pthread_create(&spin[i], NULL, spinner, NULL);
        }
    }
    connect_all(th, p4, p6);
    start_disturber(&dist, 0);
    for (i = 0; i < seconds; i++) {
        sleep(1); /* interval: the writers write for the run's seconds */
    }
    stop_writing = 1;
    if (signal_us > 0 || fork_ms > 0) {
        pthread_join(dist, NULL);
    }
    if (wait_streams(server) != 0) {
        return 1;
    }
    for (i = 0; i < conns; i++) {
        pthread_join(th[i][0], NULL);
        pthread_join(th[i][1], NULL);
    }
    stop_spinning = 1;
    for (i = 0; spin && i < spinners; i++) {
        pthread_join(spin[i], NULL);
    }
    return finish(server);
}
