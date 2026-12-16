/*
 * listen.c: the UDP sockets that stand beside the RDP server's TCP ones.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <unistd.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "listen.h"

/* What a socket holds while its reader has not come round yet. */
#define ROOM (2 << 20)

/** Set a socket's buffers, past the system's limit when run as root. */
static void set_buffers(int fd, int size)
{
    if (setsockopt(fd, SOL_SOCKET, SO_SNDBUFFORCE, &size, sizeof(size)) < 0)
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
    if (setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &size, sizeof(size)) < 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
}

void rdp_udp_room(int fd)
{
    set_buffers(fd, ROOM);
}

/** Bind one socket on the address and port of `tcp`. */
static int bind_beside(int tcp)
{
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    int fd, one = 1, v6, df, err;

    if (getsockname(tcp, (struct sockaddr *)&ss, &len) < 0)
        return -errno;
    fd = socket(ss.ss_family, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return -errno;
    v6 = ss.ss_family == AF_INET6;
    /* Answers leave from the address the client sent to, and none of them is
     * fragmented: both first datagrams are as long as any later one, so a
     * path that cannot carry them whole is refused before anything uses it. */
    if (v6) {
        df = IPV6_PMTUDISC_DO;
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
        setsockopt(fd, IPPROTO_IPV6, IPV6_RECVPKTINFO, &one, sizeof(one));
        setsockopt(fd, IPPROTO_IPV6, IPV6_MTU_DISCOVER, &df, sizeof(df));
    } else {
        df = IP_PMTUDISC_DO;
        setsockopt(fd, IPPROTO_IP, IP_PKTINFO, &one, sizeof(one));
        setsockopt(fd, IPPROTO_IP, IP_MTU_DISCOVER, &df, sizeof(df));
    }
    set_buffers(fd, ROOM);
    if (bind(fd, (struct sockaddr *)&ss, len) < 0) {
        err = -errno;
        close(fd);
        return err;
    }
    return fd;
}

int rdp_udp_listen(const int *tcp, int n, int fds[RDP_TCP_MAX_LISTEN])
{
    int i;

    for (i = 0; i < n; i++) {
        fds[i] = bind_beside(tcp[i]);
        if (fds[i] < 0) {
            int err = fds[i];

            while (i-- > 0)
                close(fds[i]);
            return err;
        }
    }
    return n;
}
