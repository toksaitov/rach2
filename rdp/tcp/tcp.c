/*
 * tcp.c: the RDP server's listening sockets, and the options it sets on each
 * client's connection.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <linux/sockios.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include "tcp.h"

/* The keepalive schedule: idle seconds, then probes this far apart, this
 * many unanswered before the connection is closed. */
#define TCP_IDLE            20
#define TCP_INTERVAL        10
#define TCP_PROBES          3
/* How long written data may go unacknowledged before the connection is
 * closed, in milliseconds. */
#define TCP_USER_TIMEOUT_MS 60000

/** Open, bind and listen on one address. Returns the socket or -errno. */
static int listen_one(const struct addrinfo *ai)
{
    int fd, one = 1, err;

    fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
    if (fd < 0)
        return -errno;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (ai->ai_family == AF_INET6)
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
    if (bind(fd, ai->ai_addr, ai->ai_addrlen) < 0 || listen(fd, 64) < 0) {
        err = -errno;
        close(fd);
        return err;
    }
    return fd;
}

/** Listen on every address `addr` and `port` give. */
int rdp_tcp_listen(const char *addr, const char *port, int fds[RDP_TCP_MAX_LISTEN])
{
    struct addrinfo hints, *res, *ai;
    int n = 0, rc, err = -EADDRNOTAVAIL;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICHOST | AI_NUMERICSERV;
    rc = getaddrinfo(addr, port, &hints, &res);
    if (rc != 0) {
        fprintf(stderr, "rdp: listen: %s port %s: %s\n", addr ? addr : "*", port, gai_strerror(rc));
        return -EINVAL;
    }
    for (ai = res; ai && n < RDP_TCP_MAX_LISTEN; ai = ai->ai_next) {
        int fd = listen_one(ai);

        if (fd < 0) {
            /* A host without IPv6 still listens on IPv4. */
            if (fd != -EAFNOSUPPORT && fd != -EADDRNOTAVAIL)
                err = fd;
            continue;
        }
        fds[n++] = fd;
    }
    freeaddrinfo(res);
    if (n == 0) {
        fprintf(stderr, "rdp: listen: %s port %s: %s\n", addr ? addr : "*", port, strerror(-err));
        return err;
    }
    return n;
}

/** Turn off Nagle and bound how long a dead peer keeps the connection. */
void rdp_tcp_tune(int fd)
{
    int one = 1, idle = TCP_IDLE, intvl = TCP_INTERVAL, cnt = TCP_PROBES;
    unsigned int timeout = TCP_USER_TIMEOUT_MS;

    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
    setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &timeout, sizeof(timeout));
}

/** The peer as "ADDR:PORT", or "?" when it cannot be read. */
void rdp_tcp_peer(int fd, char *buf, size_t size)
{
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    char host[INET6_ADDRSTRLEN], port[8];

    if (getpeername(fd, (struct sockaddr *)&ss, &len) < 0 ||
        getnameinfo((struct sockaddr *)&ss, len, host, sizeof(host), port, sizeof(port),
                    NI_NUMERICHOST | NI_NUMERICSERV) != 0) {
        snprintf(buf, size, "?");
        return;
    }
    snprintf(buf, size, ss.ss_family == AF_INET6 ? "[%s]:%s" : "%s:%s", host, port);
}

/** The peer's address alone, an IPv4 one mapped into IPv6; zero if unknown. */
void rdp_tcp_address(int fd, uint8_t addr[16])
{
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);

    memset(addr, 0, 16);
    if (getpeername(fd, (struct sockaddr *)&ss, &len) < 0)
        return;
    if (ss.ss_family == AF_INET6) {
        memcpy(addr, &((struct sockaddr_in6 *)&ss)->sin6_addr, 16);
    } else if (ss.ss_family == AF_INET) {
        addr[10] = addr[11] = 0xff;
        memcpy(addr + 12, &((struct sockaddr_in *)&ss)->sin_addr, 4);
    }
}

/** The local port of a socket, or -1. */
int rdp_tcp_port(int fd)
{
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);

    if (getsockname(fd, (struct sockaddr *)&ss, &len) < 0)
        return -1;
    if (ss.ss_family == AF_INET6)
        return ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
    return ntohs(((struct sockaddr_in *)&ss)->sin_port);
}

/** The bytes the kernel still holds to send or to see acknowledged. */
long rdp_tcp_unsent(int fd)
{
    int n;

    if (ioctl(fd, SIOCOUTQ, &n) < 0)
        return -1;
    return n;
}
