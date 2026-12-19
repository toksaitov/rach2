/*
 * rdp-relay.c: a relay on the loopback that makes a slow link for the RDP
 * server's cases: each byte waits a fixed delay in each direction, and each
 * direction carries at most a fixed rate, which TCP and UDP share.
 *
 * Usage: rdp-relay PORT DELAY-MS KBIT/S [FIFO [HOLD]]
 *
 * It listens on 127.0.0.1 at a port the kernel chooses, for TCP and UDP,
 * prints `rdp-relay: listening on port N` to stderr, and relays each
 * connection it accepts, one at a time, and the datagrams beside it, to
 * 127.0.0.1 at PORT, until it is killed. SIGUSR1 makes the delay five times
 * as long, as a line that fills does, and SIGUSR2 makes it as it was.
 * Each direction holds up to 4 MiB of TCP; with HOLD, in bytes, it holds no
 * more than that and keeps both sockets' receive buffers to it, so that what
 * the line cannot carry waits in the sender's socket, as behind a line with
 * a small buffer.
 *
 * Lines written to FIFO, which it makes, change the link and the datagrams'
 * part of it while it runs:
 *
 *   delay N          make the delay N ms each way from now on, which SIGUSR1
 *                    then makes five times as long; what waits keeps its own
 *   udp off, udp on  drop every datagram, or carry them again
 *   loss N           lose N datagrams of a thousand in each direction, by a
 *                    fixed sequence
 *   port             send the client's datagrams on from another port, as an
 *                    address translator that forgot the client does
 *   mtu N            drop datagrams of more than N bytes
 *   count NAME       print what passed since the last count, in bytes
 *                    towards the server and back, and the largest datagram
 *                    of each way:
 *                    `rdp-relay: NAME: tcp N N udp N N largest N N`
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHUNK     16384
#define MAX_QUEUE (4u << 20)   /* bytes one direction holds before it stops reading */
#define SEGMENT   1460         /* bytes sent at once under the rate */
#define DATAGRAMS (256u << 10) /* bytes of datagrams a direction holds before it drops */

/** Bytes read at one moment, sent once their delay has passed. */
struct chunk {
    struct chunk *next;
    uint64_t due; /* ns of the monotonic clock */
    size_t len, off;
    char data[];
};

/** One direction of the link, which a TCP and a UDP flow share. */
struct line {
    uint64_t next_send; /* ns, when the rate lets the next segment go */
    uint64_t tcp, udp;  /* bytes passed since the last count */
    size_t largest;     /* the largest datagram among them */
};

/** One direction of one protocol. */
struct flow {
    int from, to;
    struct line *line;
    struct chunk *head, *tail;
    size_t queued;
    int eof; /* `from` ended; `to` is shut once the queue drains */
    int done;
};

static uint64_t delay_ns, ns_per_byte;
static volatile sig_atomic_t longer; /* the delay is five times as long */
static struct line lines[2];
static struct flow datagrams[2];      /* towards the server, and back */
static struct sockaddr_in udp_client; /* who sent the last datagram */
static int server_port, control = -1;
static int udp_off;
static unsigned loss, dice = 1;
static size_t mtu = 65536;
static size_t hold = MAX_QUEUE; /* bytes of TCP a direction holds */

/** Nanoseconds of the monotonic clock. */
static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/**
 * Read what `from` has into the queue, stamped with its due time, up to the
 * room left under `hold`, which the caller has seen is not none.
 */
static int flow_read(struct flow *f)
{
    struct chunk *c = malloc(sizeof(*c) + CHUNK);
    size_t room = hold - f->queued;
    ssize_t n;

    if (!c)
        return -1;
    n = read(f->from, c->data, room < CHUNK ? room : CHUNK);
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

    if (!c || c->due > now || f->line->next_send > now)
        return 0;
    len = c->len - c->off < SEGMENT ? c->len - c->off : SEGMENT;
    n = write(f->to, c->data + c->off, len);
    if (n < 0)
        return errno == EINTR || errno == EAGAIN ? 0 : -1;
    c->off += (size_t)n;
    f->queued -= (size_t)n;
    f->line->next_send = now + (uint64_t)n * ns_per_byte;
    f->line->tcp += (uint64_t)n;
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
    return f->head->due > f->line->next_send ? f->head->due : f->line->next_send;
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

/** A UDP socket on the loopback, bound to `port` or connected to it. */
static int udp_socket(int port, int bound)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);

    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd >= 0 && (bound ? bind(fd, (struct sockaddr *)&a, sizeof(a))
                          : connect(fd, (struct sockaddr *)&a, sizeof(a))) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/** Queue the datagrams that came for one direction, or lose them. */
static void datagrams_read(struct flow *f)
{
    char buf[65536];

    for (;;) {
        struct sockaddr_in a;
        socklen_t alen = sizeof(a);
        ssize_t n = recvfrom(f->from, buf, sizeof(buf), 0, (struct sockaddr *)&a, &alen);
        struct chunk *c;

        if (n < 0 && errno != EAGAIN && errno != EINTR)
            continue; /* the server's port refused an earlier one */
        if (n < 0)
            return;
        if (f == &datagrams[0])
            udp_client = a;
        dice = dice * 1103515245u + 12345u;
        if (udp_off || (dice >> 16) % 1000 < loss || (size_t)n > mtu ||
            f->queued + (size_t)n > DATAGRAMS || !(c = malloc(sizeof(*c) + (size_t)n)))
            continue;
        memcpy(c->data, buf, (size_t)n);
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
    }
}

/** Send one datagram, when its time and the rate allow. */
static void datagram_write(struct flow *f, uint64_t now)
{
    struct chunk *c = f->head;

    if (!c || flow_next(f) > now)
        return;
    sendto(f->to, c->data, c->len, 0, f == &datagrams[1] ? (struct sockaddr *)&udp_client : NULL,
           f == &datagrams[1] ? sizeof(udp_client) : 0);
    f->line->next_send = now + (uint64_t)c->len * ns_per_byte;
    f->line->udp += c->len;
    if (c->len > f->line->largest)
        f->line->largest = c->len;
    f->queued -= c->len;
    f->head = c->next;
    if (!f->head)
        f->tail = NULL;
    free(c);
}

/** Act on the lines written to the FIFO. */
static void commands(void)
{
    char buf[1024], *line, *rest = buf;
    ssize_t n = read(control, buf, sizeof(buf) - 1);

    if (n <= 0)
        return;
    buf[n] = '\0';
    while ((line = strsep(&rest, "\n"))) {
        if (strncmp(line, "delay ", 6) == 0) {
            delay_ns = (uint64_t)atoi(line + 6) * 1000000ULL;
        } else if (strcmp(line, "udp off") == 0) {
            udp_off = 1;
        } else if (strcmp(line, "udp on") == 0) {
            udp_off = 0;
        } else if (strncmp(line, "loss ", 5) == 0) {
            loss = (unsigned)atoi(line + 5);
        } else if (strncmp(line, "mtu ", 4) == 0) {
            mtu = (size_t)atoi(line + 4);
        } else if (strcmp(line, "port") == 0) {
            close(datagrams[0].to);
            datagrams[0].to = datagrams[1].from = udp_socket(server_port, 0);
        } else if (strncmp(line, "count ", 6) == 0) {
            fprintf(stderr, "rdp-relay: %s: tcp %llu %llu udp %llu %llu largest %zu %zu\n",
                    line + 6, (unsigned long long)lines[0].tcp, (unsigned long long)lines[1].tcp,
                    (unsigned long long)lines[0].udp, (unsigned long long)lines[1].udp,
                    lines[0].largest, lines[1].largest);
            lines[0].tcp = lines[1].tcp = lines[0].udp = lines[1].udp = 0;
            lines[0].largest = lines[1].largest = 0;
        }
    }
}

/** Name what the datagrams and the FIFO wait for, in three entries of poll's.
 * Returns the earlier of `next` and the time a datagram is to go. */
static uint64_t datagrams_wait(struct pollfd *p, uint64_t next)
{
    int i;

    for (i = 0; i < 2; i++) {
        p[i].fd = datagrams[i].from;
        p[i].events = POLLIN;
        if (flow_next(&datagrams[i]) < next)
            next = flow_next(&datagrams[i]);
    }
    p[2].fd = control;
    p[2].events = POLLIN;
    return next;
}

/** Act on the FIFO's lines, and take and send datagrams. */
static void datagrams_serve(const struct pollfd *p)
{
    int i;

    if (p[2].fd >= 0 && (p[2].revents & POLLIN))
        commands();
    for (i = 0; i < 2; i++) {
        if (p[i].revents)
            datagrams_read(&datagrams[i]);
        datagram_write(&datagrams[i], now_ns());
    }
}

/** Relay between the client and the server until both directions end. */
static void relay(int client, int server)
{
    struct flow flows[2] = {{.from = client, .to = server, .line = &lines[0]},
                            {.from = server, .to = client, .line = &lines[1]}};
    int i;

    while (!flows[0].done || !flows[1].done) {
        struct pollfd p[7];
        uint64_t now = now_ns(), next = UINT64_MAX;
        int timeout;

        for (i = 0; i < 2; i++) {
            struct flow *f = &flows[i];

            p[2 * i].fd = !f->eof && f->queued < hold ? f->from : -1;
            p[2 * i].events = POLLIN;
            p[2 * i + 1].fd = f->head && flow_next(f) <= now ? f->to : -1;
            p[2 * i + 1].events = POLLOUT;
            if (flow_next(f) < next)
                next = flow_next(f);
        }
        next = datagrams_wait(p + 4, next);
        timeout = next == UINT64_MAX ? -1 : next <= now ? 0 : (int)((next - now) / 1000000 + 1);
        if (poll(p, 7, timeout) < 0 && errno != EINTR)
            break;
        datagrams_serve(p + 4);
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

/**
 * A socket on 127.0.0.1, listening at a free port or connected to `port`.
 * When HOLD is given, it and each connection the listening one accepts
 * receive into no more than HOLD bytes, in segments of an Ethernet's size:
 * the loopback's of 64 KiB would leave the window shut, and the sender,
 * probing it, gives up.
 */
static int loopback(int port, int listening)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1, size = (int)hold;
    int mss = SEGMENT;

    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0)
        return -1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    if (hold < MAX_QUEUE) {
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
        setsockopt(fd, IPPROTO_TCP, TCP_MAXSEG, &mss, sizeof(mss));
    }
    if (listening ? bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 4) < 0
                  : connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/** SIGUSR1 and SIGUSR2: the longer delay, and the delay as it was. */
static void on_delay(int sig)
{
    longer = sig == SIGUSR1;
}

/** rdp-relay PORT DELAY-MS KBIT/S [FIFO [HOLD]] */
int main(int argc, char **argv)
{
    struct sockaddr_in a;
    socklen_t len = sizeof(a);
    int port, lfd;
    long kbits;

    if (argc < 4 || argc > 6 || (port = atoi(argv[1])) <= 0 || atoi(argv[2]) < 0 ||
        (kbits = atol(argv[3])) <= 0 ||
        (argc == 6 && (atol(argv[5]) <= 0 || (size_t)atol(argv[5]) > MAX_QUEUE))) {
        fprintf(stderr, "usage: rdp-relay PORT DELAY-MS KBIT/S [FIFO [HOLD]]\n");
        return 2;
    }
    server_port = port;
    if (argc == 6)
        hold = (size_t)atol(argv[5]);
    if (argc >= 5 && (mkfifo(argv[4], 0600) < 0 ||
                      (control = open(argv[4], O_RDWR | O_NONBLOCK | O_CLOEXEC)) < 0)) {
        perror("rdp-relay: fifo");
        return 1;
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
    datagrams[0].from = datagrams[1].to = udp_socket(ntohs(a.sin_port), 1);
    datagrams[0].to = datagrams[1].from = udp_socket(port, 0);
    datagrams[0].line = &lines[0];
    datagrams[1].line = &lines[1];
    if (datagrams[0].from < 0 || datagrams[0].to < 0) {
        perror("rdp-relay: udp");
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
