/*
 * tcpreadymusl: race a wait that finds a TCP socket not ready with the
 * segment that makes it ready, and lose no wake.
 *
 * A pair of threads, a waiter and a sender, shares a loopback connection
 * and plays rounds. In each the waiter asks and the sender makes one change
 * the waiter's question is about, and neither begins the next round before
 * the other has ended this one, so nothing else can wake the waiter: a wake
 * lost is a round that never ends, and the run stops there with the row's
 * name as its last line. Two pairs play at once, each thread on a processor
 * of its own where the machine has four, so that each pair also finds the
 * network stack's locks taken by the other.
 *
 * The two threads set off together, and a delay that differs from round to
 * round holds back the waiter or the sender, by up to twice the time the
 * first rounds, which have none, took, and at most DELAY_NS. The change
 * therefore comes before the wait's first look at the socket, between that
 * and its last look, and after the thread sleeps. A row that waits counts
 * the rounds that slept, by the thread's voluntary switches, and fails when
 * none or all did, since then the delays never crossed the wait. On one
 * processor the sender runs only once the waiter sleeps or a tick takes the
 * waiter off, so there every round may sleep.
 *
 * `room` goes by no clock. How long a step takes there depends on the
 * machine and on how much of the send buffer must be free, and a limit on
 * the delay that is shorter than the step has every round sleep. Its waiter
 * alone is held back, by a share of `hold`, between none of it and twice as
 * much, that differs from round to round; `hold` grows after a round that
 * slept and shrinks after one that did not, so that about half sleep.
 *
 * The rows:
 *
 *   poll, select   a byte comes; the wait has no time limit
 *   level, edge    the same with epoll_wait; the edge-triggered set is told
 *                  of a byte that comes after the read that found nothing
 *   recv, read     the waiter does not sleep: it receives without waiting
 *                  until the byte is there
 *   room           the waiter fills the connection until a send would wait
 *                  and polls for output, and the sender reads; one read
 *                  brings several acknowledgements, each with a wake, so
 *                  this row shows that room is reported, and a wake lost
 *                  before another does not stop it
 *   conn           the waiter polls a listener until a connection comes,
 *                  accepts it, and polls that for its end, a FIN and a reset
 *                  in turn
 *   swap           the waiter polls, receives and asks an epoll set without
 *                  waiting, over and over, while the sender puts one new
 *                  connection after another in the descriptor's place, which
 *                  ends the one before, perhaps under the waiter's call
 *
 * The last has no steps in turn, and none of its calls sleeps. In the rows
 * that carry a byte a round, the byte is read without waiting after the
 * wait, and the read after it is EAGAIN: a wait that says ready is followed
 * by data, and a read that took the last byte leaves the socket empty.
 *
 * An argument is how many times the usual rounds are played, 1 without it.
 *
 * Prints "TCPREADYMUSL OK" and exits 0, or "TCPREADYMUSL FAIL: " and the
 * reason and exits 1.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "../probe_report.h"

#define PAIRS       2
#define BYTE_ROUNDS 4000
#define ROOM_ROUNDS 200
#define CONN_ROUNDS 400
#define SWAP_ROUNDS 1000
/* The looks at the other thread between two yields. */
#define SPINS       256
/* The steps of each kind that are timed, with no delay. */
#define TIMED       8
/* The turns of `delay` timed at once. */
#define TURNS       10000
/* The longest delay, since a busy host's first steps may take milliseconds. */
#define DELAY_NS    200000
/* `room`: the least and the greatest `hold`, in turns of `delay`, and the
 * parts it is shared out in. The greatest is some tenths of a second, far
 * above a step's time: on a host that gives the guest a small share of its
 * processors a step takes tens of milliseconds, and a `hold` that cannot
 * grow past the step has every round sleep. Twice it fits a long of 32
 * bits. */
#define HOLD_LEAST  1024
#define HOLD_MOST   (1L << 28)
#define HOLD_PARTS  64

enum {
    ROW_POLL,
    ROW_SELECT,
    ROW_LEVEL,
    ROW_EDGE,
    ROW_RECV,
    ROW_READ,
    ROW_ROOM,
    ROW_CONN,
    ROW_SWAP,
    ROWS
};

static const char *const row_names[ROWS] = {"poll", "select", "level", "edge", "recv",
                                            "read", "room",   "conn",  "swap"};

struct pair {
    int index;
    int row;
    long rounds;
    int waits;    /* the waiter's end of the connection */
    int sends;    /* the sender's */
    int listener; /* `conn`: what the sender connects to */
    int set;      /* `level`, `edge` and `swap`: the waiter's epoll set */
    struct sockaddr_in addr;
    /* For the odd and the even steps, which in `conn` are of two kinds: the
     * quickest of those timed, in nanoseconds, and the longest delay, in
     * turns of `delay`. The waiter sets them before it begins a step. */
    long long quick[2];
    long span[2];
    long long began; /* when the waiter began a timed step */
    /* The step the waiter is about to ask in, and the last one it ended. */
    atomic_long asked, ended;
    /* `room`: the last step the sender stopped reading in; `swap`: the
     * connections it has put in place. */
    atomic_long left;
    long slept; /* the waiter's voluntary switches in its waits */
    long empty; /* the receives that found nothing */
};

/* The nanoseconds TURNS turns of `delay` take, the least of eight tries. */
static long long turns_ns;

/* The first thing found wrong by any thread. */
static atomic_int failed;
static char reason[160];

/** Record what went wrong in the row of `p`, with errno, once, and end the
 * run: the other threads wait for steps that will not come. */
static void fail(const struct pair *p, const char *what)
{
    int err = errno;

    if (atomic_exchange(&failed, 1) == 0) {
        snprintf(reason, sizeof(reason), "%s: %s (step %ld, errno %d)", row_names[p->row], what,
                 (long)p->asked, err);
        report_fail(row_names[p->row], reason);
        report_end();
        printf("TCPREADYMUSL FAIL: %s\n", reason);
        fflush(stdout);
        _exit(1);
    }
    for (;;) {
        pause();
    }
}

/** Run the caller on processor `cpu`, counted round the machine's own. */
static void pin(int cpu)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET((size_t)(n > 0 ? cpu % n : 0), &set);
    (void)sched_setaffinity(0, sizeof(set), &set);
}

/** Spin for `turns` turns. */
static void delay(long turns)
{
    volatile long i;

    for (i = 0; i < turns; i++) {
    }
}

/** Wait until `*step` is `value`, without a system call for as long as the
 * other thread is quick. */
static void await(atomic_long *step, long value)
{
    long i = 0;

    while (atomic_load(step) != value) {
        if (++i % SPINS == 0) {
            sched_yield();
        }
    }
}

/** The caller's voluntary context switches so far. */
static long switches(void)
{
    struct rusage u;

    return getrusage(RUSAGE_THREAD, &u) == 0 ? u.ru_nvcsw : -1;
}

/** Nanoseconds on the monotonic clock. */
static long long now_ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000000 + t.tv_nsec;
}

/** The delay of step `step`: the waiter's when positive and the sender's
 * when negative, in turns, every value from -span to span in an order that
 * jumps about; 0 while the steps are timed. */
static long offset(const struct pair *p, long step)
{
    long span = p->span[step & 1];

    return (step * 7919) % (2 * span + 1) - span;
}

/** Begin step `step` of the waiter: let the sender go and hold back. */
static void set_off(struct pair *p, long step)
{
    long d = offset(p, step);

    if (step <= 2 * TIMED) {
        p->began = now_ns();
    }
    atomic_store(&p->asked, step);
    if (d > 0) {
        delay(d);
    }
}

/** End step `step` of the waiter: time it, one of the first, and let the
 * sender go on. */
static void finish(struct pair *p, long step)
{
    int kind = (int)(step & 1);

    if (step <= 2 * TIMED) {
        long long t = now_ns() - p->began;

        if (step <= 2 || t < p->quick[kind]) {
            p->quick[kind] = t;
        }
        if (step > 2 * TIMED - 2) {
            long long most = 2 * p->quick[kind];

            p->span[kind] = (long)((most < DELAY_NS ? most : DELAY_NS) * TURNS / turns_ns) + 1;
        }
    }
    atomic_store(&p->ended, step);
}

/** Begin step `step` of the sender: wait for the waiter and hold back. */
static void follow(struct pair *p, long step)
{
    long d;

    await(&p->asked, step);
    d = offset(p, step);
    if (d < 0) {
        delay(-d);
    }
}

/** Poll `fd` for `events` with no time limit and return what it reports,
 * counting a sleep. */
static int ask(struct pair *p, int fd, int events)
{
    struct pollfd one;
    long before = switches();

    one.fd = fd;
    one.events = (short)events;
    one.revents = 0;
    if (poll(&one, 1, -1) != 1) {
        fail(p, "poll did not return one descriptor");
    }
    p->slept += switches() != before;
    return one.revents;
}

/** Wait for a byte on the connection as the row says. */
static void wait_for_byte(struct pair *p)
{
    struct epoll_event ev;
    long before;
    fd_set in;

    if (p->row == ROW_POLL) {
        if (ask(p, p->waits, POLLIN) != POLLIN) {
            fail(p, "poll reported more than input");
        }
        return;
    }
    before = switches();
    if (p->row == ROW_SELECT) {
        FD_ZERO(&in);
        FD_SET(p->waits, &in);
        if (select(p->waits + 1, &in, NULL, NULL, NULL) != 1 || !FD_ISSET(p->waits, &in)) {
            fail(p, "select did not return the descriptor");
        }
    } else {
        if (epoll_wait(p->set, &ev, 1, -1) != 1 || ev.events != EPOLLIN) {
            fail(p, "epoll_wait did not report input alone");
        }
    }
    p->slept += switches() != before;
}

/** One receive that does not wait, by recv or, in the row that names it, by
 * read: the bytes taken into `buf`, or -1 with errno. */
static ssize_t take(const struct pair *p, char *buf, size_t cap)
{
    return p->row == ROW_READ ? read(p->waits, buf, cap) : recv(p->waits, buf, cap, MSG_DONTWAIT);
}

/** The waiter of the rows that carry a byte a round. */
static void byte_waiter(struct pair *p)
{
    char buf[4];
    long r;
    ssize_t n;

    for (r = 1; r <= p->rounds; r++) {
        set_off(p, r);
        if (p->row != ROW_RECV && p->row != ROW_READ) {
            wait_for_byte(p);
            n = take(p, buf, sizeof(buf));
        } else {
            while ((n = take(p, buf, sizeof(buf))) < 0 && errno == EAGAIN) {
                p->empty++;
            }
        }
        if (n != 1 || buf[0] != (char)r) {
            fail(p, "the byte was not there once the wait had ended");
        }
        if (take(p, buf, sizeof(buf)) != -1 || errno != EAGAIN) {
            fail(p, "the read after the last byte was not EAGAIN");
        }
        finish(p, r);
    }
}

/** Their sender. */
static void byte_sender(struct pair *p)
{
    long r;

    for (r = 1; r <= p->rounds; r++) {
        char byte = (char)r;

        follow(p, r);
        if (send(p->sends, &byte, 1, 0) != 1) {
            fail(p, "send");
        }
        await(&p->ended, r);
    }
}

/** The `hold` of `room`'s next round, after one with `hold` that slept or did
 * not: half as much again or two thirds, so that one of each cancel out. */
static long next_hold(long hold, int slept)
{
    hold = slept ? hold + hold / 2 : hold - hold / 3;
    return hold < HOLD_LEAST ? HOLD_LEAST : hold > HOLD_MOST ? HOLD_MOST : hold;
}

/** The waiter of `room`: fill the connection, and wait until a send has
 * room again. */
static void room_waiter(struct pair *p)
{
    static const char block[65536];
    long r, before, hold = HOLD_LEAST;

    for (r = 1; r <= p->rounds; r++) {
        while (send(p->waits, block, sizeof(block), MSG_DONTWAIT) > 0) {
        }
        if (errno != EAGAIN) {
            fail(p, "a full connection's send was not EAGAIN");
        }
        before = p->slept;
        atomic_store(&p->asked, r);
        delay(hold / HOLD_PARTS * (r * 37 % (2 * HOLD_PARTS)));
        if (ask(p, p->waits, POLLOUT) != POLLOUT) {
            fail(p, "poll reported more than output");
        }
        hold = next_hold(hold, p->slept != before);
        if (send(p->waits, block, 1, MSG_DONTWAIT) != 1) {
            fail(p, "no room once poll had reported it");
        }
        atomic_store(&p->ended, r);
        await(&p->left, r);
    }
}

/** Its sender, which reads until the waiter has room: what the waiter's end
 * still holds comes only as the reads open the window. */
static void room_sender(struct pair *p)
{
    static char sink[PAIRS][65536];
    long r;

    for (r = 1; r <= p->rounds; r++) {
        await(&p->asked, r);
        while (atomic_load(&p->ended) != r) {
            if (recv(p->sends, sink[p->index], sizeof(sink[0]), MSG_DONTWAIT) <= 0) {
                sched_yield();
            }
        }
        atomic_store(&p->left, r);
    }
}

/** The waiter of `conn`: two steps a round, a connection that comes and its
 * end, a FIN in the odd rounds and a reset in the even ones. */
static void conn_waiter(struct pair *p)
{
    long r;
    char byte;

    for (r = 1; r <= p->rounds; r++) {
        int fd, got;
        ssize_t n;

        set_off(p, 2 * r - 1);
        if (ask(p, p->listener, POLLIN) != POLLIN) {
            fail(p, "a listener reported more than input");
        }
        fd = accept4(p->listener, NULL, NULL, SOCK_NONBLOCK);
        if (fd < 0) {
            fail(p, "no connection once poll had reported it");
        }
        if (accept4(p->listener, NULL, NULL, SOCK_NONBLOCK) != -1 || errno != EAGAIN) {
            fail(p, "the accept after the last connection was not EAGAIN");
        }
        finish(p, 2 * r - 1);
        set_off(p, 2 * r);
        got = ask(p, fd, POLLRDHUP);
        /* Linux reports a reset's error before its hangup. */
        if (r % 2 != 0 ? got != POLLRDHUP : (got & (POLLERR | POLLHUP)) == 0) {
            fail(p, "poll did not report the connection's end");
        }
        n = recv(fd, &byte, 1, MSG_DONTWAIT);
        if (r % 2 != 0 ? n != 0 : n != -1 || errno != ECONNRESET) {
            fail(p, "a receive did not give the connection's end");
        }
        close(fd);
        finish(p, 2 * r);
    }
}

/** Its sender. The reset is a close with a linger of 0. */
static void conn_sender(struct pair *p)
{
    static const struct linger now = {1, 0};
    long r;

    for (r = 1; r <= p->rounds; r++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);

        if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_LINGER, &now, sizeof(now)) != 0) {
            fail(p, "socket");
        }
        follow(p, 2 * r - 1);
        if (connect(fd, (struct sockaddr *)&p->addr, sizeof(p->addr)) != 0) {
            fail(p, "connect");
        }
        await(&p->ended, 2 * r - 1);
        follow(p, 2 * r);
        if (r % 2 != 0) {
            if (shutdown(fd, SHUT_WR) != 0) {
                fail(p, "shutdown");
            }
            await(&p->ended, 2 * r);
            close(fd);
        } else {
            close(fd);
            await(&p->ended, 2 * r);
        }
    }
}

/** The waiter of `swap`: a call finds the old connection or the new one,
 * each with a byte or empty, and the old one perhaps with its peer's FIN,
 * which reads as input and as 0 bytes. */
static void swap_waiter(struct pair *p)
{
    struct epoll_event ev;
    struct pollfd one;
    ssize_t n;
    char byte;

    while (atomic_load(&p->left) != p->rounds) {
        one.fd = p->waits;
        one.events = POLLIN;
        one.revents = 0;
        if (poll(&one, 1, 0) < 0 || (one.revents & ~POLLIN) != 0) {
            fail(p, "poll reported what neither connection has");
        }
        n = recv(p->waits, &byte, 1, MSG_DONTWAIT | MSG_PEEK);
        if (n < 0 && errno != EAGAIN) {
            fail(p, "a receive failed otherwise than by EAGAIN");
        }
        p->empty += n < 0;
        n = epoll_wait(p->set, &ev, 1, 0);
        if (n < 0 || (n == 1 && ev.events != EPOLLIN)) {
            fail(p, "epoll_wait reported what neither connection has");
        }
    }
}

/** Its sender, which gives every other connection a byte. */
static void swap_sender(struct pair *p)
{
    struct epoll_event ev;
    int peer = -1;
    long r;

    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    for (r = 1; r <= p->rounds; r++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0), last = peer;

        if (fd < 0 || connect(fd, (struct sockaddr *)&p->addr, sizeof(p->addr)) != 0) {
            fail(p, "connect");
        }
        (void)ask(p, p->listener, POLLIN);
        peer = accept(p->listener, NULL, NULL);
        if (peer < 0 || (r % 2 != 0 && send(peer, "x", 1, 0) != 1)) {
            fail(p, "accept or send");
        }
        if (dup2(fd, p->waits) != p->waits ||
            epoll_ctl(p->set, EPOLL_CTL_ADD, p->waits, &ev) != 0) {
            fail(p, "a connection could not take the other's place");
        }
        close(fd);
        if (last >= 0) {
            close(last);
        }
        atomic_store(&p->left, r);
    }
    close(peer);
}

/** The thread of the waiter of the pair `arg`. */
static void *waiter(void *arg)
{
    struct pair *p = arg;

    pin(2 * p->index);
    if (p->row == ROW_ROOM) {
        room_waiter(p);
    } else if (p->row == ROW_CONN) {
        conn_waiter(p);
    } else if (p->row == ROW_SWAP) {
        swap_waiter(p);
    } else {
        byte_waiter(p);
    }
    return NULL;
}

/** The thread of its sender. */
static void *sender(void *arg)
{
    struct pair *p = arg;

    pin(2 * p->index + 1);
    if (p->row == ROW_ROOM) {
        room_sender(p);
    } else if (p->row == ROW_CONN) {
        conn_sender(p);
    } else if (p->row == ROW_SWAP) {
        swap_sender(p);
    } else {
        byte_sender(p);
    }
    return NULL;
}

/** Make the listener, the connection and the epoll set of `p`. */
static void open_pair(struct pair *p)
{
    socklen_t len = sizeof(p->addr);
    int one = 1;

    p->addr.sin_family = AF_INET;
    p->addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    p->listener = socket(AF_INET, SOCK_STREAM, 0);
    p->sends = socket(AF_INET, SOCK_STREAM, 0);
    if (p->listener < 0 || p->sends < 0 ||
        bind(p->listener, (struct sockaddr *)&p->addr, sizeof(p->addr)) != 0 ||
        listen(p->listener, 4) != 0 ||
        getsockname(p->listener, (struct sockaddr *)&p->addr, &len) != 0 ||
        connect(p->sends, (struct sockaddr *)&p->addr, sizeof(p->addr)) != 0 ||
        (p->waits = accept4(p->listener, NULL, NULL, SOCK_NONBLOCK)) < 0 ||
        fcntl(p->listener, F_SETFL, O_NONBLOCK) != 0 ||
        setsockopt(p->sends, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0) {
        fail(p, "a connection could not be made");
    }
    if (p->row == ROW_LEVEL || p->row == ROW_EDGE || p->row == ROW_SWAP) {
        struct epoll_event ev;

        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN | (p->row == ROW_EDGE ? (uint32_t)EPOLLET : 0u);
        p->set = epoll_create1(0);
        if (p->set < 0 || epoll_ctl(p->set, EPOLL_CTL_ADD, p->waits, &ev) != 0) {
            fail(p, "an epoll set could not be made");
        }
    }
}

/** Set `turns_ns`. */
static void time_turns(void)
{
    long long t;
    int i;

    for (i = 0; i < 8; i++) {
        t = now_ns();
        delay(TURNS);
        t = now_ns() - t;
        if (i == 0 || t < turns_ns) {
            turns_ns = t;
        }
    }
    if (turns_ns < 1) {
        turns_ns = 1;
    }
}

/** Play the rounds of `row`, `times` times over, by every pair at once. */
static void play(int row, long times)
{
    static struct pair pairs[PAIRS];
    pthread_t threads[PAIRS][2];
    long steps = 0, slept = 0, empty = 0;
    int i;

    printf("tcpready: %s: start\n", row_names[row]);
    fflush(stdout);
    memset(pairs, 0, sizeof(pairs));
    for (i = 0; i < PAIRS; i++) {
        pairs[i].index = i;
        pairs[i].row = row;
        pairs[i].set = -1;
        pairs[i].rounds = times * (row == ROW_ROOM   ? ROOM_ROUNDS
                                   : row == ROW_CONN ? CONN_ROUNDS
                                   : row == ROW_SWAP ? SWAP_ROUNDS
                                                     : BYTE_ROUNDS);
        open_pair(&pairs[i]);
    }
    for (i = 0; i < PAIRS; i++) {
        if (pthread_create(&threads[i][0], NULL, waiter, &pairs[i]) != 0 ||
            pthread_create(&threads[i][1], NULL, sender, &pairs[i]) != 0) {
            fail(&pairs[i], "a thread could not be made");
        }
    }
    for (i = 0; i < PAIRS; i++) {
        pthread_join(threads[i][0], NULL);
        pthread_join(threads[i][1], NULL);
        steps += row == ROW_SWAP ? pairs[i].left : pairs[i].ended;
        slept += pairs[i].slept;
        empty += pairs[i].empty;
        close(pairs[i].waits);
        close(pairs[i].sends);
        close(pairs[i].listener);
        if (pairs[i].set >= 0) {
            close(pairs[i].set);
        }
    }
    if (row == ROW_RECV || row == ROW_READ || row == ROW_SWAP) {
        printf("tcpready: %s: result: %ld steps, %ld receives of nothing\n", row_names[row], steps,
               empty);
        if (empty == 0) {
            fail(&pairs[0], "no receive found the socket empty");
        }
    } else {
        printf("tcpready: %s: result: %ld steps, %ld slept\n", row_names[row], steps, slept);
        if (slept == 0 || (slept == steps && sysconf(_SC_NPROCESSORS_ONLN) > 1)) {
            fail(&pairs[0], "the delays did not cross the wait");
        }
    }
    fflush(stdout);
    report_pass(row_names[row]);
}

/** Play every row. */
int main(int argc, char **argv)
{
    long times = argc > 1 ? strtol(argv[1], NULL, 10) : 1;
    int row;

    report_begin(report_case(environ, "guest.default.tcpreadymusl"));
    time_turns();
    for (row = 0; row < ROWS; row++) {
        play(row, times > 0 ? times : 1);
    }
    report_end();
    puts("TCPREADYMUSL OK");
    return 0;
}
