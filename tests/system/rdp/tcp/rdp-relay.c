/*
 * rdp-relay.c: a TCP relay on the loopback that makes a slow link for the
 * RDP server's cases: each byte waits a fixed delay in each direction, and
 * each direction carries at most a fixed rate.
 *
 * Usage: rdp-relay PORT DELAY-MS KBIT/S
 *
 * It listens on 127.0.0.1 at a port the kernel chooses, prints
 * `rdp-relay: listening on port N` to stderr, and relays each connection it
 * accepts, one at a time, to 127.0.0.1 at PORT, until it is killed. SIGUSR1
 * makes the delay five times as long, as a line that fills does, and SIGUSR2
 * makes it DELAY-MS again.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHUNK     16384
#define MAX_QUEUE (4u << 20) /* bytes one direction holds before it stops reading */
#define SEGMENT   1460       /* bytes sent at once under the rate */

/** Bytes read at one moment, sent once their delay has passed. */
struct chunk {
    struct chunk *next;
    uint64_t due; /* ns of the monotonic clock */
    size_t len, off;
    char data[];
};

/** One direction of the link. */
struct flow {
    int from, to;
    struct chunk *head, *tail;
    size_t queued;
    uint64_t next_send; /* ns, when the rate lets the next segment go */
    int eof;            /* `from` ended; `to` is shut once the queue drains */
    int done;
};

static uint64_t delay_ns, ns_per_byte;
static volatile sig_atomic_t longer; /* the delay is five times as long */

/** Nanoseconds of the monotonic clock. */
static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/** Read what `from` has into the queue, stamped with its due time. */
static int flow_read(struct flow *f)
{
    struct chunk *c = malloc(sizeof(*c) + CHUNK);
    ssize_t n;

    if (!c)
        return -1;
    n = read(f->from, c->data, CHUNK);
    if (n <= 0) {
        free(c);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            return 0;
        f->eof = 1;
        return 0;
    }
    c->next = NULL;
    c->due = now_ns() + (longer ? 5 * delay_ns : delay_ns);
    c->len = (size_t)n;
    c->off = 0;
    if (f->tail)
        f->tail->next = c;
    else
        f->head = c;
    f->tail = c;
    f->queued += (size_t)n;
    return 0;
}

/** Send one segment of the head, when its time and the rate allow. */
static int flow_write(struct flow *f, uint64_t now)
{
    struct chunk *c = f->head;
    size_t len;
    ssize_t n;

    if (!c || c->due > now || f->next_send > now)
        return 0;
    len = c->len - c->off < SEGMENT ? c->len - c->off : SEGMENT;
    n = write(f->to, c->data + c->off, len);
    if (n < 0)
        return errno == EINTR || errno == EAGAIN ? 0 : -1;
    c->off += (size_t)n;
    f->queued -= (size_t)n;
    f->next_send = (f->next_send > now ? f->next_send : now) + (uint64_t)n * ns_per_byte;
    if (c->off == c->len) {
        f->head = c->next;
        if (!f->head)
            f->tail = NULL;
        free(c);
    }
    return 0;
}

/** The time the flow next has something to do, or UINT64_MAX. */
static uint64_t flow_next(const struct flow *f)
{
    if (!f->head)
        return UINT64_MAX;
    return f->head->due > f->next_send ? f->head->due : f->next_send;
}

/** Free a flow's queue. */
static void flow_free(struct flow *f)
{
    while (f->head) {
        struct chunk *c = f->head;

        f->head = c->next;
        free(c);
    }
    f->tail = NULL;
}

/** Relay between the client and the server until both directions end. */
static void relay(int client, int server)
{
    struct flow flows[2] = {{.from = client, .to = server}, {.from = server, .to = client}};
    int i;

    while (!flows[0].done || !flows[1].done) {
        struct pollfd p[4];
        uint64_t now = now_ns(), next = UINT64_MAX;
        int timeout;

        for (i = 0; i < 2; i++) {
            struct flow *f = &flows[i];

            p[2 * i].fd = !f->eof && f->queued < MAX_QUEUE ? f->from : -1;
            p[2 * i].events = POLLIN;
            p[2 * i + 1].fd = f->head && flow_next(f) <= now ? f->to : -1;
            p[2 * i + 1].events = POLLOUT;
            if (flow_next(f) < next)
                next = flow_next(f);
        }
        timeout = next == UINT64_MAX ? -1 : next <= now ? 0 : (int)((next - now) / 1000000 + 1);
        if (poll(p, 4, timeout) < 0 && errno != EINTR)
            break;
        now = now_ns();
        for (i = 0; i < 2; i++) {
            struct flow *f = &flows[i];

            if (p[2 * i].fd >= 0 && (p[2 * i].revents & (POLLIN | POLLHUP | POLLERR)) &&
                flow_read(f) < 0)
                goto out;
            if (p[2 * i + 1].fd >= 0 && (p[2 * i + 1].revents & (POLLOUT | POLLERR)) &&
                flow_write(f, now) < 0)
                goto out;
            if (f->eof && !f->head && !f->done) {
                shutdown(f->to, SHUT_WR);
                f->done = 1;
            }
        }
    }
out:
    flow_free(&flows[0]);
    flow_free(&flows[1]);
}

/** A socket on 127.0.0.1, listening at a free port or connected to `port`. */
static int loopback(int port, int listening)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1;

    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0)
        return -1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    if (listening ? bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 4) < 0
                  : connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/** SIGUSR1 and SIGUSR2: the longer delay, and the first one again. */
static void on_delay(int sig)
{
    longer = sig == SIGUSR1;
}

/** rdp-relay PORT DELAY-MS KBIT/S */
int main(int argc, char **argv)
{
    struct sockaddr_in a;
    socklen_t len = sizeof(a);
    int port, lfd;
    long kbits;

    if (argc != 4 || (port = atoi(argv[1])) <= 0 || atoi(argv[2]) < 0 ||
        (kbits = atol(argv[3])) <= 0) {
        fprintf(stderr, "usage: rdp-relay PORT DELAY-MS KBIT/S\n");
        return 2;
    }
    delay_ns = (uint64_t)atoi(argv[2]) * 1000000ULL;
    ns_per_byte = 8000000ULL / (uint64_t)kbits;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGUSR1, on_delay);
    signal(SIGUSR2, on_delay);
    lfd = loopback(0, 1);
    if (lfd < 0 || getsockname(lfd, (struct sockaddr *)&a, &len) < 0) {
        perror("rdp-relay: listen");
        return 1;
    }
    fprintf(stderr, "rdp-relay: listening on port %d\n", ntohs(a.sin_port));
    for (;;) {
        int client = accept4(lfd, NULL, NULL, SOCK_CLOEXEC), server, one = 1;

        if (client < 0) {
            if (errno == EINTR)
                continue;
            perror("rdp-relay: accept");
            return 1;
        }
        setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        server = loopback(port, 0);
        if (server >= 0) {
            relay(client, server);
            close(server);
        } else {
            perror("rdp-relay: connect");
        }
        close(client);
    }
}
