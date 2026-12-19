/*
 * stall_peer.c: the host's side of the stall suite's network load, which
 * the case runs as its service: sshd's identification timed on a new
 * connection every two seconds, and a stream through the guest's echo
 * service.
 *
 * Usage: stall_peer SSH_PORT ECHO_PORT
 *
 * Both are ports of 127.0.0.1 that QEMU forwards to the guest's ports 22
 * and 7. QEMU takes a connection on the host before the guest sees it, so
 * only the server's first bytes, its identification, say that the guest
 * answered; a probe is timed from its connect to them. On the echo
 * connection the peer sends 16 KiB every 50 ms while less than 256 KiB is
 * owed, reads back what returns, and times the longest wait for a return
 * while bytes are owed.
 *
 * It prints `stall_peer: ready` once the first identification and the first
 * echo have come, a line for each probe that took a second or more, and a
 * summary every ten seconds. SIGTERM stops new probes; once the probe in
 * flight has its answer or fails, it prints `stall_peer: result: probes N
 * answered A failed F longest L s mean M s; echo sent S KiB returned R KiB
 * longest wait W s failed E` and exits 0. The times are the host's, printed
 * for the record. The exit status is 1 for a failure of the host's own calls
 * and 2 for a usage error.
 */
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
#include <time.h>
#include <unistd.h>

#define CHUNK     16384u
#define MOST_OWED 262144u

/* The peer's state: the probe in flight, the echo stream and the counts. */
struct peer {
    unsigned short ssh_port, echo_port;
    int probe;         /* the probe's socket, or -1 */
    int connected;     /* the probe's connect has completed */
    double probe_at;   /* when the probe began */
    size_t got;        /* bytes of the identification read */
    char head[8];      /* its first bytes */
    double next_probe; /* when the next probe begins */
    unsigned long probes, answered, failed;
    double longest, total;
    int echo;          /* the echo connection, or -1 */
    double next_dial;  /* when the echo connection may be made again */
    double next_send;  /* when the next chunk may go */
    double waiting_at; /* when the wait for the next return began */
    unsigned long long sent, returned;
    unsigned long long owed; /* bytes sent on this connection not yet back */
    double longest_wait;
    unsigned long echo_failed;
    double next_report;
    int ready;
};

static volatile sig_atomic_t stopping;

/** Note SIGTERM, which ends the peer once its probe is done. */
static void on_term(int sig)
{
    (void)sig;
    stopping = 1;
}

/** Seconds on the host's monotonic clock. */
static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/** Stop with status 1 after a failure of the host's own call `what`. */
static void die(const char *what)
{
    fprintf(stderr, "stall_peer: %s: %s\n", what, strerror(errno));
    exit(1);
}

/** Begin a non-blocking connection to `port` of 127.0.0.1: the socket, or
 * -1 when the host refused it at once. */
static int dial(unsigned short port)
{
    struct sockaddr_in a;
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0) {
        die("socket");
    }
    if (fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) != 0) {
        die("fcntl");
    }
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    return fd;
}

/** End the probe in flight: answered when `ok`, failed otherwise. */
static void probe_end(struct peer *p, int ok)
{
    double took = now() - p->probe_at;

    close(p->probe);
    p->probe = -1;
    if (!ok) {
        p->failed++;
        printf("stall_peer: probe %lu failed after %.3f s\n", p->probes, took);
        return;
    }
    p->answered++;
    p->total += took;
    if (took > p->longest) {
        p->longest = took;
    }
    if (took >= 1.0) {
        printf("stall_peer: probe %lu took %.3f s\n", p->probes, took);
    }
}

/** Move the probe on by what poll said of it in `ev`. */
static void probe_step(struct peer *p, short ev)
{
    ssize_t n;

    if (!p->connected && (ev & (POLLOUT | POLLERR | POLLHUP))) {
        int err = 0;
        socklen_t len = sizeof(err);

        if (getsockopt(p->probe, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
            probe_end(p, 0);
            return;
        }
        p->connected = 1;
        return;
    }
    if (!(ev & (POLLIN | POLLERR | POLLHUP)) || p->got >= 4u) {
        return;
    }
    n = read(p->probe, p->head + p->got, 4u - p->got);
    if (n <= 0) {
        if (n < 0 && errno == EAGAIN) {
            return;
        }
        probe_end(p, 0);
        return;
    }
    p->got += (size_t)n;
    if (p->got == 4u) {
        probe_end(p, memcmp(p->head, "SSH-", 4) == 0);
    }
}

/** Begin a probe when one is due. */
static void probe_begin(struct peer *p, double t)
{
    if (p->probe >= 0 || stopping || t < p->next_probe) {
        return;
    }
    p->next_probe = t + 2.0;
    p->probes++;
    p->probe_at = t;
    p->connected = 0;
    p->got = 0;
    p->probe = dial(p->ssh_port);
    if (p->probe < 0) {
        p->failed++;
    }
}

/** Close the echo connection, which the guest closed or refused, and dial
 * again a tenth of a second from `t`. A loss before the peer is ready is
 * the service still starting, and is not counted. */
static void echo_lost(struct peer *p, double t)
{
    close(p->echo);
    p->echo = -1;
    p->next_dial = t + 0.1;
    p->owed = 0;
    if (p->ready) {
        p->echo_failed++;
    }
}

/** Send a chunk to the echo service when one is due and little is owed. */
static void echo_send(struct peer *p, double t)
{
    static char chunk[CHUNK];
    ssize_t n;

    if (p->echo < 0 || stopping || t < p->next_send || p->owed >= MOST_OWED) {
        return;
    }
    p->next_send = t + 0.05;
    n = write(p->echo, chunk, sizeof(chunk));
    if (n > 0) {
        if (p->owed == 0) {
            p->waiting_at = t;
        }
        p->sent += (unsigned long long)n;
        p->owed += (unsigned long long)n;
    } else if (n < 0 && errno != EAGAIN) {
        echo_lost(p, t);
    }
}

/** Read what the echo service returned, timing the wait for it. */
static void echo_read(struct peer *p, double t)
{
    static char buf[65536];
    ssize_t n = read(p->echo, buf, sizeof(buf));

    if (n > 0) {
        if (t - p->waiting_at > p->longest_wait) {
            p->longest_wait = t - p->waiting_at;
        }
        if (t - p->waiting_at >= 1.0) {
            printf("stall_peer: echo waited %.3f s\n", t - p->waiting_at);
        }
        p->waiting_at = t;
        p->returned += (unsigned long long)n;
        p->owed -= (unsigned long long)n < p->owed ? (unsigned long long)n : p->owed;
    } else if (n == 0 || errno != EAGAIN) {
        echo_lost(p, t);
    }
}

/** Print the summary, as `result` at the end and every ten seconds before. */
static void report(const struct peer *p, const char *what)
{
    printf("stall_peer: %s: probes %lu answered %lu failed %lu longest %.3f s mean %.3f s; "
           "echo sent %llu KiB returned %llu KiB longest wait %.3f s failed %lu\n",
           what, p->probes, p->answered, p->failed, p->longest,
           p->answered ? p->total / (double)p->answered : 0.0, p->sent / 1024u, p->returned / 1024u,
           p->longest_wait, p->echo_failed);
    fflush(stdout);
}

/** One turn: wait up to 10 ms on the sockets, move each on, and say ready
 * and the summary when they are due. */
static void turn(struct peer *p)
{
    struct pollfd fds[2];
    double t = now();

    probe_begin(p, t);
    echo_send(p, t);
    fds[0].fd = p->probe;
    fds[0].events = p->connected ? POLLIN : POLLOUT;
    fds[1].fd = p->echo;
    fds[1].events = POLLIN;
    if (poll(fds, 2, 10) < 0 && errno != EINTR) {
        die("poll");
    }
    t = now();
    if (p->probe >= 0 && fds[0].revents) {
        probe_step(p, fds[0].revents);
    }
    if (p->echo >= 0 && fds[1].revents) {
        echo_read(p, t);
    }
    if (!p->ready && p->answered > 0 && p->returned > 0) {
        p->ready = 1;
        printf("stall_peer: ready\n");
    }
    if (t >= p->next_report) {
        p->next_report = t + 10.0;
        report(p, "so far");
    }
    fflush(stdout);
}

/** Probe and stream until SIGTERM and the end of the probe in flight. */
int main(int argc, char **argv)
{
    struct peer p;
    struct sigaction sa;

    if (argc != 3 || atoi(argv[1]) <= 0 || atoi(argv[2]) <= 0) {
        fprintf(stderr, "usage: stall_peer SSH_PORT ECHO_PORT\n");
        return 2;
    }
    memset(&p, 0, sizeof(p));
    p.ssh_port = (unsigned short)atoi(argv[1]);
    p.echo_port = (unsigned short)atoi(argv[2]);
    p.probe = -1;
    p.next_report = now() + 10.0;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    p.echo = dial(p.echo_port);
    while (!stopping || p.probe >= 0) {
        if (p.echo < 0 && !stopping && now() >= p.next_dial) {
            p.echo = dial(p.echo_port);
        }
        turn(&p);
    }
    report(&p, "result");
    return 0;
}
