/*
 * relay.c: rdp-udp, which owns the RDP server's UDP port. rdpd starts it as
 * the connections' unprivileged account and names each client it may expect;
 * it passes that client's datagrams to the client's connection, and the
 * connection's to the client, and drops every other.
 *
 * Usage: rdp-udp NSOCKETS, with rdpd's control socket on descriptor 3 and the
 * bound UDP sockets from 4 up.
 *
 * A client is known by the cookie hash in its first datagram, which only the
 * client and its connection were told over TLS, and by the address its TCP
 * connection came from. From then on its datagrams are known by their source
 * alone. They prove nothing yet: the tunnel's own TLS does, in the connection.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/prctl.h>
#include <sys/socket.h>

#include "proto.h"
#include "syn.h"
#include "tcp.h"

#define CTL_FD    3
#define FIRST_UDP 4
/* Routes at once, as many as rdpd has connections. */
#define MAX_ROUTES 64
/* Datagrams read from one socket before the others have their turn. */
#define BATCH 64

/** One client's route. */
struct route {
    int fd; /* this end of the connection's pair, or -1 for a free place */
    struct rdp_msg_udp_expect e;
    int sock; /* the UDP socket its SYN came on, -1 until then */
    struct sockaddr_storage peer;
    socklen_t peer_len;
    /* The address the client sent to, which answers must come from. */
    char local[CMSG_SPACE(sizeof(struct in6_pktinfo))];
    size_t local_len;
    /* For the log. */
    unsigned long in, out, dropped;
    size_t in_max, out_max;
};

static struct route routes[MAX_ROUTES];
static int socks[RDP_TCP_MAX_LISTEN], nsocks;

/** An address as 16 bytes, an IPv4 one mapped into IPv6. */
static void address_bytes(const struct sockaddr_storage *ss, uint8_t out[16])
{
    if (ss->ss_family == AF_INET6) {
        memcpy(out, &((const struct sockaddr_in6 *)ss)->sin6_addr, 16);
        return;
    }
    memset(out, 0, 10);
    out[10] = out[11] = 0xff;
    memcpy(out + 12, &((const struct sockaddr_in *)ss)->sin_addr, 4);
}

/** Whether two sources are the same address and port. */
static int same_source(const struct sockaddr_storage *a, const struct sockaddr_storage *b)
{
    if (a->ss_family != b->ss_family)
        return 0;
    if (a->ss_family == AF_INET6) {
        const struct sockaddr_in6 *x = (const void *)a, *y = (const void *)b;

        return x->sin6_port == y->sin6_port && x->sin6_scope_id == y->sin6_scope_id &&
               memcmp(&x->sin6_addr, &y->sin6_addr, 16) == 0;
    } else {
        const struct sockaddr_in *x = (const void *)a, *y = (const void *)b;

        return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
    }
}

/** End a route, saying what it carried. */
static void drop_route(struct route *r)
{
    if (r->sock >= 0)
        fprintf(stderr,
                "rdp-udp: connection %u: %lu datagrams in, the largest %zu bytes, %lu out, "
                "the largest %zu, %lu dropped\n",
                r->e.pid, r->in, r->in_max, r->out, r->out_max, r->dropped);
    close(r->fd);
    memset(r, 0, sizeof(*r));
    r->fd = r->sock = -1;
}

/** Take rdpd's messages: the clients to expect. Returns 0 when rdpd is gone. */
static int read_control(void)
{
    static struct rdp_msg m;
    int i, err;

    while ((err = rdp_msg_recv(CTL_FD, &m)) > 0) {
        for (i = 0; i < MAX_ROUTES && routes[i].fd >= 0; i++)
            ;
        if (m.hdr.type == RDP_MSG_UDP_EXPECT && m.hdr.nfds == 1 && i < MAX_ROUTES &&
            rdp_msg_fits(&m, sizeof(routes[i].e))) {
            memcpy(&routes[i].e, m.body, sizeof(routes[i].e));
            routes[i].fd = m.fds[0];
            fcntl(routes[i].fd, F_SETFL, O_NONBLOCK);
        } else {
            rdp_msg_close_fds(&m);
        }
    }
    return err == -EAGAIN;
}

/** The route a datagram belongs to, binding one that its SYN names, or NULL. */
static struct route *find_route(int sock, const struct sockaddr_storage *peer, const uint8_t *data,
                                size_t len, const struct msghdr *mh)
{
    uint8_t hash[32], addr[16];
    struct route *r = NULL;
    struct cmsghdr *cm;
    int i, waiting = 0;

    for (i = 0; i < MAX_ROUTES; i++) {
        if (routes[i].fd < 0)
            continue;
        if (routes[i].sock < 0)
            waiting = 1;
        else if (routes[i].sock == sock && same_source(&routes[i].peer, peer))
            r = &routes[i];
    }
    /* A SYN is looked at first, since a client's next connection may come
     * from the port of the one before. */
    if (!waiting || !rdp_udp_syn_hash(data, len, hash))
        return r;
    address_bytes(peer, addr);
    for (i = 0; i < MAX_ROUTES; i++)
        if (routes[i].fd >= 0 && routes[i].sock < 0 && memcmp(routes[i].e.hash, hash, 32) == 0)
            break;
    if (i == MAX_ROUTES)
        return r;
    if (memcmp(routes[i].e.addr, addr, 16) != 0) {
        fprintf(stderr, "rdp-udp: connection %u: its first datagram came from another address\n",
                routes[i].e.pid);
        return r;
    }
    if (r)
        drop_route(r);
    r = &routes[i];
    r->sock = sock;
    r->peer = *peer;
    r->peer_len = mh->msg_namelen;
    for (cm = CMSG_FIRSTHDR(mh); cm; cm = CMSG_NXTHDR((struct msghdr *)mh, cm)) {
        struct cmsghdr *out = (struct cmsghdr *)(void *)r->local;

        if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_PKTINFO) {
            struct in_pktinfo pi;

            memcpy(&pi, CMSG_DATA(cm), sizeof(pi));
            pi.ipi_ifindex = 0;
            pi.ipi_spec_dst = pi.ipi_addr;
            out->cmsg_level = IPPROTO_IP;
            out->cmsg_type = IP_PKTINFO;
            out->cmsg_len = CMSG_LEN(sizeof(pi));
            memcpy(CMSG_DATA(out), &pi, sizeof(pi));
            r->local_len = CMSG_SPACE(sizeof(pi));
        } else if (cm->cmsg_level == IPPROTO_IPV6 && cm->cmsg_type == IPV6_PKTINFO) {
            struct in6_pktinfo pi;

            memcpy(&pi, CMSG_DATA(cm), sizeof(pi));
            /* A link-local address needs its interface; the others are
             * routed, and the route may change. */
            if (!IN6_IS_ADDR_LINKLOCAL(&pi.ipi6_addr))
                pi.ipi6_ifindex = 0;
            out->cmsg_level = IPPROTO_IPV6;
            out->cmsg_type = IPV6_PKTINFO;
            out->cmsg_len = CMSG_LEN(sizeof(pi));
            memcpy(CMSG_DATA(out), &pi, sizeof(pi));
            r->local_len = CMSG_SPACE(sizeof(pi));
        }
    }
    return r;
}

/** Pass on what came to a UDP socket. */
static void from_clients(int sock)
{
    uint8_t data[RDP_UDP_MAX_DATAGRAM];
    char control[256];
    int n;

    for (n = 0; n < BATCH; n++) {
        struct sockaddr_storage peer;
        struct iovec iov = {data, sizeof(data)};
        struct msghdr mh = {.msg_name = &peer,
                            .msg_namelen = sizeof(peer),
                            .msg_iov = &iov,
                            .msg_iovlen = 1,
                            .msg_control = control,
                            .msg_controllen = sizeof(control)};
        ssize_t len = recvmsg(sock, &mh, MSG_DONTWAIT);
        struct route *r;

        if (len < 0) {
            /* The error of an earlier send, which loses that datagram alone. */
            if (errno == EAGAIN || errno == EINTR)
                return;
            continue;
        }
        r = find_route(sock, &peer, data, (size_t)len, &mh);
        if (!r)
            continue;
        r->in++;
        if ((size_t)len > r->in_max)
            r->in_max = (size_t)len;
        /* A datagram the pair has no room for is lost, as on the way. */
        if (len == 0 || (mh.msg_flags & MSG_TRUNC) ||
            send(r->fd, data, (size_t)len, MSG_DONTWAIT | MSG_NOSIGNAL) < 0)
            r->dropped++;
    }
}

/** Pass on what a connection sends to its client. */
static void from_connection(struct route *r)
{
    uint8_t data[RDP_UDP_MAX_DATAGRAM];
    int n;

    for (n = 0; n < BATCH; n++) {
        struct iovec iov = {data, sizeof(data)};
        struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1};
        ssize_t len = recv(r->fd, data, sizeof(data), MSG_DONTWAIT);

        if (len < 0 && (errno == EAGAIN || errno == EINTR))
            return;
        if (len <= 0) {
            drop_route(r);
            return;
        }
        if (r->sock < 0)
            continue;
        mh.msg_name = &r->peer;
        mh.msg_namelen = r->peer_len;
        if (r->local_len) {
            mh.msg_control = r->local;
            mh.msg_controllen = r->local_len;
        }
        iov.iov_len = (size_t)len;
        r->out++;
        if ((size_t)len > r->out_max)
            r->out_max = (size_t)len;
        if (sendmsg(r->sock, &mh, MSG_DONTWAIT | MSG_NOSIGNAL) < 0)
            r->dropped++;
    }
}

/** rdp-udp NSOCKETS */
int main(int argc, char **argv)
{
    struct pollfd p[1 + RDP_TCP_MAX_LISTEN + MAX_ROUTES];
    int i;

    nsocks = argc == 2 ? atoi(argv[1]) : 0;
    if (nsocks < 1 || nsocks > RDP_TCP_MAX_LISTEN || fcntl(CTL_FD, F_GETFD) < 0) {
        fprintf(stderr, "rdp-udp: rdpd starts this program\n");
        return 2;
    }
    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stderr, NULL, _IOLBF, 0);
    fcntl(CTL_FD, F_SETFL, O_NONBLOCK);
    for (i = 0; i < nsocks; i++)
        socks[i] = FIRST_UDP + i;
    for (i = 0; i < MAX_ROUTES; i++)
        routes[i].fd = routes[i].sock = -1;
    for (;;) {
        int n = 0;

        p[n].fd = CTL_FD;
        p[n++].events = POLLIN;
        for (i = 0; i < nsocks; i++) {
            p[n].fd = socks[i];
            p[n++].events = POLLIN;
        }
        for (i = 0; i < MAX_ROUTES; i++) {
            p[n].fd = routes[i].fd;
            p[n++].events = POLLIN;
        }
        if (poll(p, (nfds_t)n, -1) < 0 && errno != EINTR)
            return 1;
        /* The connections' ends first: none of these routes is new. */
        for (i = 0; i < MAX_ROUTES; i++)
            if (p[1 + nsocks + i].fd >= 0 && p[1 + nsocks + i].revents)
                from_connection(&routes[i]);
        /* Then rdpd, always: a client hears of its cookie only after rdpd has
         * named it here, so its SYN finds the route. */
        if (!read_control())
            return 0;
        for (i = 0; i < nsocks; i++)
            if (p[1 + i].revents)
                from_clients(socks[i]);
    }
}
