/* unixedge.c: whether an edge-triggered epoll on one end of a socket pair
 * says EPOLLOUT when the other end has received a message that did not fill
 * the queue, which dbus-broker waits for after each message with a
 * descriptor. A datagram pair is shown and not judged: Linux says it there
 * too, and Rach2 never has. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <unistd.h>
#ifndef SIOCOUTQ
#define SIOCOUTQ 0x5411
#endif

/** Send `len` bytes on `s`, with a copy of `fd` unless it is negative. */
static int send_fd(int s, int fd, int len)
{
    char data[4096], cbuf[CMSG_SPACE(sizeof(int))];
    struct iovec iov;
    struct msghdr m;
    struct cmsghdr *c;

    memset(data, 'x', sizeof(data));
    memset(&m, 0, sizeof(m));
    memset(cbuf, 0, sizeof(cbuf));
    iov.iov_base = data;
    iov.iov_len = (size_t)len;
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    if (fd >= 0) {
        m.msg_control = cbuf;
        m.msg_controllen = sizeof(cbuf);
        c = CMSG_FIRSTHDR(&m);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &fd, sizeof(int));
    }
    return (int)sendmsg(s, &m, MSG_DONTWAIT | MSG_NOSIGNAL);
}

/** The events `ep` reports within 200 ms, or 0. */
static int edge(int ep)
{
    struct epoll_event ev;
    int n = epoll_wait(ep, &ev, 1, 200);

    return n > 0 ? (int)ev.events : n;
}

/** Try one pair of `type`, whose message carries a descriptor when `with_fd`.
 * 0 when the receive gives the sender's end its edge. */
static int one(int type, const char *name, int with_fd)
{
    char buf[4096];
    struct epoll_event ev;
    int sv[2], ep, first, idle, half, got, left = -1;

    if (socketpair(AF_UNIX, type, 0, sv) != 0 || (ep = epoll_create1(0)) < 0) {
        perror("unixedge: setup");
        return 1;
    }
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLOUT | EPOLLET;
    epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &ev);
    first = edge(ep);
    if (send_fd(sv[0], with_fd ? 1 : -1, 100) != 100) {
        perror("unixedge: send");
        return 1;
    }
    idle = edge(ep);
    half = 0;
    if (type == SOCK_STREAM) {
        (void)!read(sv[1], buf, 40);
        half = edge(ep);
    }
    (void)!read(sv[1], buf, sizeof(buf));
    ioctl(sv[0], SIOCOUTQ, &left);
    got = edge(ep);
    printf("unixedge: %s fd=%d: at add %x, after send %x, after a part %x, "
           "after the whole %x, outq %d: %s\n",
           name, with_fd, first, idle, half, got, left, (got & EPOLLOUT) ? "edge" : "NO EDGE");
    close(sv[0]);
    close(sv[1]);
    close(ep);
    return (got & EPOLLOUT) ? 0 : 1;
}

int main(void)
{
    int bad = 0;

    bad += one(SOCK_STREAM, "stream", 0);
    bad += one(SOCK_STREAM, "stream", 1);
    bad += one(SOCK_SEQPACKET, "seqpacket", 0);
    bad += one(SOCK_SEQPACKET, "seqpacket", 1);
    (void)one(SOCK_DGRAM, "dgram", 0);
    (void)one(SOCK_DGRAM, "dgram", 1);
    printf("UNIXEDGE %s\n", bad ? "FAIL" : "OK");
    if (getpid() == 1) {
        fflush(stdout);
        sync();
        reboot(RB_POWER_OFF);
    }
    return bad != 0;
}
