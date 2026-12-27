/**
 * sockoptmusl: check the socket options a remote desktop, Tailscale and
 * JCEF's Thrift server ask of the network stack, through musl: each is
 * carried out or refused, and TCP_DEFER_ACCEPT is kept and read back.
 *
 * The rows, each judged by what the kernel reports:
 *
 * `defaults`: a new UDP socket reads SO_SNDBUF and SO_RCVBUF 212992,
 * SO_MARK, SO_PRIORITY, IP_TOS, IP_PKTINFO, SO_RXQ_OVFL and SO_REUSEPORT 0
 * and IP_TTL 64; a new TCP socket reads TCP_NODELAY and TCP_CORK 0,
 * TCP_MAXSEG 536 and SO_SNDBUF 16384.
 *
 * `refusals`: UDP_SEGMENT and UDP_GRO, set and get, IP_FREEBIND,
 * IP_ADD_MEMBERSHIP, SO_DONTROUTE, TCP_NODELAY on a UDP socket, a set of
 * TCP_MAXSEG and a get of SO_RCVBUFFORCE are ENOPROTOOPT; a sendmsg with a
 * UDP_SEGMENT control message is EINVAL, a time limit of 1000000
 * microseconds EDOM, and IP_TTL 0 EINVAL.
 *
 * `readback`: SO_SNDBUF 1000 reads 4608 and SO_RCVBUF 100000 reads 200000;
 * IP_TOS 0x10 reads back, in one byte when asked for one, and sets
 * SO_PRIORITY 6; IP_TTL 7 reads back and -1 gives back 64; IP_MULTICAST_TTL
 * reads 1, 5 reads back, -1 gives back 1 and 256 and a TCP socket's are
 * EINVAL; IP_MULTICAST_LOOP reads 1 and 0 reads back; IP_MULTICAST_IF reads
 * 0.0.0.0, 127.0.0.1 reads back as the struct in_addr and as the struct
 * sockaddr_in BusyBox's ping passes, a send to 239.1.2.3 by it, on lo,
 * succeeds, an address no interface has is EADDRNOTAVAIL, an ip_mreqn of
 * neither index nor address undoes it, and a TCP socket's is EINVAL;
 * SO_RCVTIMEO, SO_LINGER, SO_REUSEPORT, TCP_NODELAY and TCP_CORK read back
 * as set.
 *
 * `rcvtimeo`: a receive on an empty UDP socket with SO_RCVTIMEO of 0.2 s is
 * EAGAIN.
 *
 * `sendmsg-buffers`: a sendmsg of 64 buffers and one of 1024 each arrive as
 * one datagram of their bytes in order, and one of 1025 is EMSGSIZE.
 *
 * `reuseport`: two UDP sockets with SO_REUSEPORT bind one port, a third
 * without it is EADDRINUSE, each of eight datagrams from eight ports comes
 * to exactly one of the two, and four from one port come to one.
 *
 * `reuseport-tcp`: two TCP listeners with SO_REUSEPORT, which reads back 1,
 * bind and listen on one port; a socket without it is EADDRINUSE at bind,
 * and so is one with it in a child that gave up root; of 32 connections,
 * each is accepted once and each listener accepts some; with one listener
 * closed, the other accepts the next eight.
 *
 * `rxq-ovfl`: a UDP socket of the smallest SO_RCVBUF with SO_RXQ_OVFL sent
 * ten datagrams of 1000 bytes queues some and drops the rest; the first
 * datagram queued after the queue is read gives the count it dropped.
 *
 * `pktinfo-lo`: a socket bound to the wildcard address with IP_PKTINFO,
 * IP_RECVTTL and IP_RECVTOS takes a datagram sent to 127.0.0.1 with TTL 9
 * and TOS 0x10 with IP_PKTINFO (lo's index, 127.0.0.1, 127.0.0.1), IP_TTL 9
 * and IP_TOS 0x10, in that order. `pktinfo-card`: one sent to eth0's
 * address A gives (lo's index, A, A), as on Linux, and so does one sent to
 * a socket bound to A alone. `reply-source`: a sendmsg from the wildcard
 * socket with IP_PKTINFO's source A comes from A, and one without from
 * 127.0.0.1.
 *
 * `tun-setup`: a TUN, sockopt0, comes up with the tailnet address
 * 100.101.102.103, whose peer is 100.64.0.2, and fd7a:115c:a1e0::1/64.
 * `pktinfo-tun`: a datagram written to it from 100.64.0.2 with TTL 33 and
 * TOS 0x20 comes to the wildcard socket with IP_PKTINFO (sockopt0's index,
 * 100.101.102.103, 100.101.102.103), IP_TTL 33 and IP_TOS 0x20, and one to
 * a socket bound to the tailnet address alone with the same. `reply-tun`:
 * the wildcard socket's answer with IP_PKTINFO, IP_TTL 5 and IP_TOS 0x28
 * leaves by the TUN from 100.101.102.103 with TTL 5 and TOS 0x28; and a
 * datagram to the group 239.1.2.3 from a socket whose IP_MULTICAST_IF names
 * the TUN by its address leaves by it from 100.101.102.103 with TTL 1, and
 * one whose IP_MULTICAST_IF names it by its index with IP_MULTICAST_TTL 4
 * from the same with TTL 4; with IP_MULTICAST_TTL 0 a send of one byte and
 * one of 3000 bytes each succeed, and the first datagram or fragment to the
 * group the TUN gives after them is one of TTL 1 sent next; connected to the
 * group, the socket's getsockname gives 100.101.102.103, not eth0's address
 * by the default route, and its send leaves by the TUN from it.
 *
 * `mark-readback`: as root, SO_MARK 0x80000 reads back on a UDP, a TCP and
 * an IPv6 UDP socket. `mark-lookup`: under a rule that makes the mark
 * 0x1234 unreachable for both families, a datagram to the TUN's peer is
 * sent unmarked and ENETUNREACH with SO_MARK 0x1234 or a control message of
 * it, on IPv4 and IPv6, and a control message of 0x80000 sends; a connect
 * of a UDP or TCP socket of mark 0x1234 is ENETUNREACH, and one of a TCP
 * socket of mark 0x80000 sends its SYN.
 * `mark-privilege`: a child that gave up root by setuid is EPERM for
 * SO_MARK, its control message, SO_PRIORITY 7 and SO_RCVBUFFORCE and
 * EACCES for SO_DEBUG, but reads the mark and sets SO_PRIORITY 6; its exit
 * status numbers the check that failed.
 *
 * `nodelay`: over a loopback TCP connection with TCP_NODELAY, ten writes of
 * a byte leave in ten data segments, by TCP_INFO's tcpi_data_segs_out.
 * `cork`: with TCP_CORK, ten more leave in at most one, sent when the
 * cork's timer of 200 ms ends, and taking the cork off sends what it held:
 * the peer reads all twenty. `maxseg`: TCP_MAXSEG
 * of the connection is TCP_INFO's tcpi_snd_mss. `linger`: SO_LINGER of 0
 * seconds has the close reset the connection: the peer's read is
 * ECONNRESET. `timestamps`: TCP_INFO says that a connection has timestamps,
 * and still does after a 0 written to net/ipv4/tcp_timestamps, but that one
 * opened then has none and twelve bytes more in a segment; the file takes 255
 * and refuses 256, EINVAL, and has its first value again at the end.
 *
 * `defer-accept`: TCP_DEFER_ACCEPT, which Apache Thrift's servers set before
 * they listen and without which they give up, reads back as Linux rounds it
 * to retransmissions: 1 reads 1, -1 reads 0 and 5 reads 7. A listener with 5
 * accepts a connection whose client sent a byte, which reads 0 and gives
 * the byte.
 *
 * Absences are judged by what the kernel counts or what arrives in their
 * place, never by a wait; the only time limit is the 0.2 s of `rcvtimeo`,
 * whose end is the thing tested.
 *
 * It prints "SOCKOPTMUSL OK" and exits 0 on success, or prints "SOCKOPTMUSL
 * FAIL (detail)" and exits 1 at the first failure. etude's report
 * (probe_report.h), for the case ETUDE_CASE names, has an assertion for
 * each row in order, and the first failure leaves the rest not run. The
 * probe removes at exit the rules it added, and no other, and its TUN goes
 * with its descriptor.
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../probe_report.h"

/* Linux's numbers, where musl's headers may lack them. */
#ifndef SOL_UDP
#define SOL_UDP 17
#endif
#define UDP_SEGMENT_OPT 103
#define STAMPS_FILE     "/proc/sys/net/ipv4/tcp_timestamps"
#define UDP_GRO_OPT     104
#ifndef SO_RXQ_OVFL
#define SO_RXQ_OVFL 40
#endif
#ifndef SO_MARK
#define SO_MARK 36
#endif
#ifndef SO_RCVBUFFORCE
#define SO_RCVBUFFORCE 33
#endif
#define TUNSETIFF          0x400454caU
#define TUN_IFF_TUN        0x0001
#define TUN_IFF_NO_PI      0x1000
#define NETLINK_ROUTE      0
#define NLM_F_REQUEST      0x001
#define NLM_F_ACK          0x004
#define NLM_F_EXCL         0x200
#define NLM_F_CREATE       0x400
#define NLMSG_ERROR        2
#define RTM_NEWADDR        20
#define RTM_NEWRULE        32
#define RTM_DELRULE        33
#define IFA_ADDRESS        1
#define IFA_LOCAL          2
#define IFA_F_NODAD        0x02
#define FRA_PRIORITY       6
#define FRA_FWMARK         10
#define FRA_TABLE          15
#define FRA_FWMASK         16
#define FR_ACT_UNREACHABLE 7
#define RTPROT_BOOT        3

/* The probe's ports: the wildcard socket's, the bound ones', the sender's,
 * the reused one, the overflowing one, the TCP listener's, the one TCP
 * listeners share, the deferring listener's and the TUN peer's. */
#define PORT_WILD  47101
#define PORT_BOUND 47102
#define PORT_SRC   47103
#define PORT_REUSE 47104
#define PORT_OVFL  47105
#define PORT_TCP   47106
#define PORT_SHARE 47107
#define PORT_DEFER 47108
#define PORT_PEER  5555

/* The tailnet's addresses: the TUN's and its peer's. */
#define TUN_ADDR  "100.101.102.103"
#define TUN_PEER  "100.64.0.2"
#define TUN_MASK  "255.192.0.0"
#define TUN6_ADDR "fd7a:115c:a1e0::1"
#define TUN6_PEER "fd7a:115c:a1e0::2"

/* Tailscale's mark, and the mark the probe's rules make unreachable. */
#define TS_MARK   0x80000
#define ODD_MARK  0x1234
#define RULE_PRIO 100
#define RULE4     1 /* rules_added: the rule of IPv4 */
#define RULE6     2 /* and of IPv6 */

/* The control buffers, of longs, which have the alignment of a struct
 * cmsghdr, and a datagram's bytes. */
static unsigned long control[64];
static unsigned char data[2048];

static int tun = -1;        /* sockopt0's descriptor, from tun-setup on */
static int tun_index;       /* and its index */
static int lo_index;        /* lo's index */
static struct in_addr card; /* eth0's address */
static int rules_added;     /* RULE4 and RULE6: the unreachable rules it added */
static unsigned nl_seq = 1; /* the next netlink request's number */

/** Report one failed check and return 1, the probe's failure status. */
static int fail(const char *what)
{
    printf("SOCKOPTMUSL FAIL (%s: errno %d)\n", what, errno);
    report_stop(what);
    return 1;
}

/** The int of option `name` at `level` on `fd`, or -1000 when the read
 * fails or gives another length. */
static int geti(int fd, int level, int name)
{
    int v = 0;
    socklen_t len = sizeof(v);

    return getsockopt(fd, level, name, &v, &len) == 0 && len == sizeof(v) ? v : -1000;
}

/** Set option `name` at `level` on `fd` to the int `v`: 0, or the errno. */
static int seti(int fd, int level, int name, int v)
{
    return setsockopt(fd, level, name, &v, sizeof(v)) == 0 ? 0 : errno;
}

/** Whether getsockopt of `name` at `level` on `fd` fails with ENOPROTOOPT. */
static int get_refused(int fd, int level, int name)
{
    int v = 0;
    socklen_t len = sizeof(v);

    return getsockopt(fd, level, name, &v, &len) != 0 && errno == ENOPROTOOPT;
}

/** Fill `sa` with the IPv4 address `ip`, in network order, and `port`. */
static void address(struct sockaddr_in *sa, in_addr_t ip, int port)
{
    memset(sa, 0, sizeof(*sa));
    sa->sin_family = AF_INET;
    sa->sin_port = htons((unsigned short)port);
    sa->sin_addr.s_addr = ip;
}

/** A UDP socket bound to `ip`, in network order, and `port`, or -1. */
static int udp_bound(in_addr_t ip, int port)
{
    struct sockaddr_in sa;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);

    address(&sa, ip, port);
    if (fd >= 0 && bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/** Send the `n` bytes of `text` from `fd` to `ip`, in network order, and
 * `port`: 0, or the errno. */
static int send_to(int fd, in_addr_t ip, int port, const void *text, size_t n)
{
    struct sockaddr_in sa;

    address(&sa, ip, port);
    return sendto(fd, text, n, 0, (struct sockaddr *)&sa, sizeof(sa)) == (ssize_t)n ? 0 : errno;
}

/** Receive one datagram on `fd` into `data` with its control messages in
 * `control`, as `msg` describes them after: its length, or -1. The sender
 * goes to `from` when it is not NULL. */
static ssize_t take(int fd, struct msghdr *msg, struct sockaddr_in *from)
{
    static struct iovec iov;
    static struct sockaddr_in any;

    iov.iov_base = data;
    iov.iov_len = sizeof(data);
    memset(msg, 0, sizeof(*msg));
    msg->msg_name = from ? from : &any;
    msg->msg_namelen = sizeof(any);
    msg->msg_iov = &iov;
    msg->msg_iovlen = 1;
    msg->msg_control = control;
    msg->msg_controllen = sizeof(control);
    return recvmsg(fd, msg, 0);
}

/* ------------------------------------------------------------------ */
/* Options.                                                           */
/* ------------------------------------------------------------------ */

/** The row `defaults`. */
static int defaults(void)
{
    int u = socket(AF_INET, SOCK_DGRAM, 0), t = socket(AF_INET, SOCK_STREAM, 0);

    if (u < 0 || t < 0) {
        return fail("defaults: socket");
    }
    if (geti(u, SOL_SOCKET, SO_SNDBUF) != 212992 || geti(u, SOL_SOCKET, SO_RCVBUF) != 212992) {
        return fail("defaults: a UDP socket's buffers");
    }
    if (geti(u, SOL_SOCKET, SO_MARK) != 0 || geti(u, SOL_SOCKET, SO_PRIORITY) != 0 ||
        geti(u, IPPROTO_IP, IP_TOS) != 0 || geti(u, IPPROTO_IP, IP_PKTINFO) != 0 ||
        geti(u, SOL_SOCKET, SO_RXQ_OVFL) != 0 || geti(u, SOL_SOCKET, SO_REUSEPORT) != 0 ||
        geti(u, IPPROTO_IP, IP_TTL) != 64) {
        return fail("defaults: a UDP socket's options");
    }
    if (geti(t, IPPROTO_TCP, TCP_NODELAY) != 0 || geti(t, IPPROTO_TCP, TCP_CORK) != 0 ||
        geti(t, IPPROTO_TCP, TCP_MAXSEG) != 536 || geti(t, SOL_SOCKET, SO_SNDBUF) != 16384) {
        return fail("defaults: a TCP socket's options");
    }
    report_held();
    close(u);
    close(t);
    return 0;
}

/** Send one byte from the socket `fd` to the `tolen` bytes of address at
 * `to` with a control message of `level`, `type` and the int `v`: 0, or the
 * errno. */
static int send_cmsg(int fd, const void *to, socklen_t tolen, int level, int type, int v)
{
    unsigned long buf[(CMSG_SPACE(sizeof(int)) + sizeof(long) - 1) / sizeof(long)];
    struct iovec iov;
    struct msghdr msg;
    struct cmsghdr *c;

    iov.iov_base = "x";
    iov.iov_len = 1;
    memset(&msg, 0, sizeof(msg));
    memset(buf, 0, sizeof(buf));
    msg.msg_name = (void *)to;
    msg.msg_namelen = tolen;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = buf;
    msg.msg_controllen = CMSG_SPACE(sizeof(int));
    c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = level;
    c->cmsg_type = type;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &v, sizeof(v));
    return sendmsg(fd, &msg, 0) == 1 ? 0 : errno;
}

/** The row `refusals`. */
static int refusals(void)
{
    int u = socket(AF_INET, SOCK_DGRAM, 0), t = socket(AF_INET, SOCK_STREAM, 0);
    struct timeval tv = {0, 1000000};
    struct ip_mreqn mreq;
    struct sockaddr_in to;

    memset(&mreq, 0, sizeof(mreq));
    mreq.imr_multiaddr.s_addr = htonl(0xef010203);

    if (u < 0 || t < 0) {
        return fail("refusals: socket");
    }
    if (seti(u, SOL_UDP, UDP_SEGMENT_OPT, 1400) != ENOPROTOOPT ||
        seti(u, SOL_UDP, UDP_GRO_OPT, 1) != ENOPROTOOPT ||
        !get_refused(u, SOL_UDP, UDP_SEGMENT_OPT) || !get_refused(u, SOL_UDP, UDP_GRO_OPT)) {
        return fail("refusals: UDP_SEGMENT or UDP_GRO");
    }
    if (seti(u, IPPROTO_IP, IP_FREEBIND, 1) != ENOPROTOOPT ||
        setsockopt(u, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) == 0 ||
        errno != ENOPROTOOPT || seti(u, SOL_SOCKET, SO_DONTROUTE, 1) != ENOPROTOOPT ||
        seti(u, IPPROTO_TCP, TCP_NODELAY, 1) != ENOPROTOOPT ||
        !get_refused(u, SOL_SOCKET, SO_RCVBUFFORCE)) {
        return fail("refusals: an option not carried out was taken");
    }
    if (seti(t, IPPROTO_TCP, TCP_MAXSEG, 1000) != ENOPROTOOPT) {
        return fail("refusals: a TCP option not carried out was taken");
    }
    address(&to, htonl(INADDR_LOOPBACK), PORT_SRC);
    if (send_cmsg(u, &to, sizeof(to), SOL_UDP, UDP_SEGMENT_OPT, 1400) != EINVAL) {
        return fail("refusals: a UDP_SEGMENT control message was taken");
    }
    if (setsockopt(u, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0 || errno != EDOM ||
        seti(u, IPPROTO_IP, IP_TTL, 0) != EINVAL) {
        return fail("refusals: a value out of range was taken");
    }
    report_held();
    close(u);
    close(t);
    return 0;
}

/** The source IP_MULTICAST_IF of `fd` reads back, in network order, or
 * INADDR_NONE when the read fails or gives another length. */
static in_addr_t group_source(int fd)
{
    struct in_addr a;
    socklen_t len = sizeof(a);

    return getsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &a, &len) == 0 && len == sizeof(a)
               ? a.s_addr
               : INADDR_NONE;
}

/** The checks of `readback` of the options of sends to a group on the UDP
 * socket `u`. 0, or 1 after `fail`. */
static int readback_group(int u)
{
    int t = socket(AF_INET, SOCK_STREAM, 0);
    in_addr_t loop = htonl(INADDR_LOOPBACK);
    struct ip_mreqn none;
    struct sockaddr_in sa;

    if (t < 0) {
        return fail("readback: socket");
    }
    if (geti(u, IPPROTO_IP, IP_MULTICAST_TTL) != 1 ||
        seti(u, IPPROTO_IP, IP_MULTICAST_TTL, 5) != 0 ||
        geti(u, IPPROTO_IP, IP_MULTICAST_TTL) != 5 ||
        seti(u, IPPROTO_IP, IP_MULTICAST_TTL, -1) != 0 ||
        geti(u, IPPROTO_IP, IP_MULTICAST_TTL) != 1 ||
        seti(u, IPPROTO_IP, IP_MULTICAST_TTL, 256) != EINVAL ||
        seti(t, IPPROTO_IP, IP_MULTICAST_TTL, 2) != EINVAL) {
        return fail("readback: IP_MULTICAST_TTL");
    }
    if (geti(u, IPPROTO_IP, IP_MULTICAST_LOOP) != 1 ||
        seti(u, IPPROTO_IP, IP_MULTICAST_LOOP, 0) != 0 ||
        geti(u, IPPROTO_IP, IP_MULTICAST_LOOP) != 0) {
        return fail("readback: IP_MULTICAST_LOOP");
    }
    address(&sa, htonl(0xc0000201), 0);
    memset(&none, 0, sizeof(none));
    if (group_source(u) != 0 ||
        setsockopt(u, IPPROTO_IP, IP_MULTICAST_IF, &loop, sizeof(loop)) != 0 ||
        group_source(u) != loop) {
        return fail("readback: IP_MULTICAST_IF by a struct in_addr");
    }
    if (send_to(u, htonl(0xef010203), PORT_PEER, "l", 1) != 0) {
        return fail("readback: a send to a group by IP_MULTICAST_IF's lo failed");
    }
    if (setsockopt(u, IPPROTO_IP, IP_MULTICAST_IF, &none, sizeof(none)) != 0 ||
        group_source(u) != 0) {
        return fail("readback: IP_MULTICAST_IF of neither index nor address");
    }
    if (setsockopt(u, IPPROTO_IP, IP_MULTICAST_IF, &sa, sizeof(sa)) == 0 ||
        errno != EADDRNOTAVAIL ||
        setsockopt(t, IPPROTO_IP, IP_MULTICAST_IF, &loop, sizeof(loop)) == 0 || errno != EINVAL) {
        return fail("readback: IP_MULTICAST_IF of no interface or on TCP was taken");
    }
    sa.sin_addr.s_addr = loop;
    if (setsockopt(u, IPPROTO_IP, IP_MULTICAST_IF, &sa, sizeof(sa)) != 0 ||
        group_source(u) != loop) {
        return fail("readback: IP_MULTICAST_IF by a struct sockaddr_in");
    }
    close(t);
    return 0;
}

/** The checks of `readback` on the UDP socket `u`: the buffers, IP_TOS,
 * IP_TTL and the options of sends to a group. 0, or 1 after `fail`. */
static int readback_ip(int u)
{
    socklen_t len = 1;
    unsigned char byte = 0;

    if (seti(u, SOL_SOCKET, SO_SNDBUF, 1000) != 0 || geti(u, SOL_SOCKET, SO_SNDBUF) != 4608 ||
        seti(u, SOL_SOCKET, SO_RCVBUF, 100000) != 0 || geti(u, SOL_SOCKET, SO_RCVBUF) != 200000) {
        return fail("readback: the buffers");
    }
    if (seti(u, IPPROTO_IP, IP_TOS, 0x10) != 0 || geti(u, IPPROTO_IP, IP_TOS) != 0x10 ||
        getsockopt(u, IPPROTO_IP, IP_TOS, &byte, &len) != 0 || len != 1 || byte != 0x10 ||
        geti(u, SOL_SOCKET, SO_PRIORITY) != 6) {
        return fail("readback: IP_TOS");
    }
    if (seti(u, IPPROTO_IP, IP_TTL, 7) != 0 || geti(u, IPPROTO_IP, IP_TTL) != 7 ||
        seti(u, IPPROTO_IP, IP_TTL, -1) != 0 || geti(u, IPPROTO_IP, IP_TTL) != 64) {
        return fail("readback: IP_TTL");
    }
    return readback_group(u);
}

/** The row `readback`. */
static int readback(void)
{
    int u = socket(AF_INET, SOCK_DGRAM, 0), t = socket(AF_INET, SOCK_STREAM, 0);
    struct timeval tv = {1, 500000}, got;
    struct linger lg = {1, 5}, lgot;
    socklen_t len = sizeof(got), llen = sizeof(lgot);

    if (u < 0 || t < 0) {
        return fail("readback: socket");
    }
    if (readback_ip(u) != 0) {
        return 1;
    }
    if (setsockopt(u, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
        getsockopt(u, SOL_SOCKET, SO_RCVTIMEO, &got, &len) != 0 || got.tv_sec != 1 ||
        got.tv_usec != 500000) {
        return fail("readback: SO_RCVTIMEO");
    }
    if (setsockopt(t, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)) != 0 ||
        getsockopt(t, SOL_SOCKET, SO_LINGER, &lgot, &llen) != 0 || lgot.l_onoff != 1 ||
        lgot.l_linger != 5) {
        return fail("readback: SO_LINGER");
    }
    if (seti(u, SOL_SOCKET, SO_REUSEPORT, 1) != 0 || geti(u, SOL_SOCKET, SO_REUSEPORT) != 1 ||
        seti(t, IPPROTO_TCP, TCP_NODELAY, 1) != 0 || geti(t, IPPROTO_TCP, TCP_NODELAY) != 1 ||
        seti(t, IPPROTO_TCP, TCP_CORK, 1) != 0 || geti(t, IPPROTO_TCP, TCP_CORK) != 1) {
        return fail("readback: a flag");
    }
    report_held();
    close(u);
    close(t);
    return 0;
}

/** The row `rcvtimeo`. */
static int rcvtimeo(void)
{
    struct timeval tv = {0, 200000};
    int fd = udp_bound(htonl(INADDR_LOOPBACK), PORT_BOUND);

    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
        return fail("rcvtimeo: setup");
    }
    if (recv(fd, data, sizeof(data), 0) != -1 || errno != EAGAIN) {
        return fail("rcvtimeo: the receive did not end with EAGAIN");
    }
    report_held();
    close(fd);
    return 0;
}

/** Send `count` buffers of `each` bytes, numbered, from `tx` to `rx`'s port
 * on 127.0.0.1 in one sendmsg: 0, or the errno. */
static int send_buffers(int tx, unsigned count, unsigned each)
{
    static struct iovec iov[1025];
    static unsigned char bytes[1025 * 4];
    struct sockaddr_in sa;
    struct msghdr msg;
    unsigned i;

    for (i = 0; i < count * each; i++) {
        bytes[i] = (unsigned char)(i * 7u + 3u);
    }
    for (i = 0; i < count; i++) {
        iov[i].iov_base = bytes + i * each;
        iov[i].iov_len = each;
    }
    address(&sa, htonl(INADDR_LOOPBACK), PORT_BOUND);
    memset(&msg, 0, sizeof(msg));
    msg.msg_name = &sa;
    msg.msg_namelen = sizeof(sa);
    msg.msg_iov = iov;
    msg.msg_iovlen = (int)count;
    return sendmsg(tx, &msg, 0) == (ssize_t)(count * each) ? 0 : errno;
}

/** Whether the next datagram on `rx` is the `n` bytes `send_buffers`
 * numbered. */
static int got_buffers(int rx, unsigned n)
{
    unsigned i;

    if (recv(rx, data, sizeof(data), 0) != (ssize_t)n) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        if (data[i] != (unsigned char)(i * 7u + 3u)) {
            return 0;
        }
    }
    return 1;
}

/** The row `sendmsg-buffers`. */
static int buffers(void)
{
    int rx = udp_bound(htonl(INADDR_LOOPBACK), PORT_BOUND), tx = socket(AF_INET, SOCK_DGRAM, 0);

    if (rx < 0 || tx < 0) {
        return fail("sendmsg-buffers: setup");
    }
    if (send_buffers(tx, 64, 4) != 0 || !got_buffers(rx, 256)) {
        return fail("sendmsg-buffers: 64 buffers");
    }
    if (send_buffers(tx, 1024, 1) != 0 || !got_buffers(rx, 1024)) {
        return fail("sendmsg-buffers: 1024 buffers");
    }
    if (send_buffers(tx, 1025, 1) != EMSGSIZE) {
        return fail("sendmsg-buffers: 1025 buffers were not EMSGSIZE");
    }
    report_held();
    close(rx);
    close(tx);
    return 0;
}

/** A UDP socket with SO_REUSEPORT bound to 127.0.0.1:PORT_REUSE, or -1. */
static int reuse_bound(void)
{
    struct sockaddr_in sa;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);

    address(&sa, htonl(INADDR_LOOPBACK), PORT_REUSE);
    if (fd >= 0 && (seti(fd, SOL_SOCKET, SO_REUSEPORT, 1) != 0 ||
                    bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0)) {
        close(fd);
        return -1;
    }
    return fd;
}

/** Read queued one-byte datagrams from `fd`. Return their count or -1
 * for a receive error or wrong payload. If `seen` is given, accept an
 * identity from '0' through '7', each once across both sockets. Otherwise
 * require 's' in every datagram. */
static int drain(int fd, unsigned *seen)
{
    ssize_t got;
    int n = 0;

    while ((got = recv(fd, data, sizeof(data), MSG_DONTWAIT)) >= 0) {
        unsigned bit;

        if (got != 1 || (!seen && data[0] != 's')) {
            return -1;
        }
        if (seen) {
            if (data[0] < '0' || data[0] > '7') {
                return -1;
            }
            bit = 1u << (data[0] - '0');
            if (*seen & bit) {
                return -1;
            }
            *seen |= bit;
        }
        n++;
    }
    return errno == EAGAIN || errno == EWOULDBLOCK ? n : -1;
}

/** The row `reuseport`. */
static int reuseport(void)
{
    int a = reuse_bound(), b = reuse_bound(), c = udp_bound(htonl(INADDR_LOOPBACK), PORT_REUSE);
    int i, tx, na, nb;
    unsigned seen = 0;

    if (a < 0 || b < 0) {
        return fail("reuseport: two sockets with SO_REUSEPORT did not share the port");
    }
    if (c >= 0 || errno != EADDRINUSE) {
        return fail("reuseport: a socket without it was let in");
    }
    for (i = 0; i < 8; i++) {
        char id = (char)('0' + i);

        tx = udp_bound(htonl(INADDR_LOOPBACK), PORT_SRC + 10 + i);
        if (tx < 0 || send_to(tx, htonl(INADDR_LOOPBACK), PORT_REUSE, &id, 1) != 0) {
            return fail("reuseport: send");
        }
        close(tx);
    }
    if (drain(a, &seen) < 0 || drain(b, &seen) < 0 || seen != 0xffu) {
        return fail("reuseport: eight datagrams did not come once each");
    }
    tx = udp_bound(htonl(INADDR_LOOPBACK), PORT_SRC);
    for (i = 0; i < 4; i++) {
        if (tx < 0 || send_to(tx, htonl(INADDR_LOOPBACK), PORT_REUSE, "s", 1) != 0) {
            return fail("reuseport: send from one port");
        }
    }
    na = drain(a, NULL);
    nb = drain(b, NULL);
    if (!((na == 4 && nb == 0) || (na == 0 && nb == 4))) {
        return fail("reuseport: one sender's datagrams went to both sockets");
    }
    report_held();
    close(tx);
    close(a);
    close(b);
    return 0;
}

/** A TCP socket with SO_REUSEPORT, or -1; the option reads back 1. */
static int share_socket(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd >= 0 &&
        (seti(fd, SOL_SOCKET, SO_REUSEPORT, 1) != 0 || geti(fd, SOL_SOCKET, SO_REUSEPORT) != 1)) {
        close(fd);
        return -1;
    }
    return fd;
}

/** A TCP socket with SO_REUSEPORT listening at 127.0.0.1:PORT_SHARE, or
 * -1. */
static int share_listener(void)
{
    struct sockaddr_in sa;
    int fd = share_socket();

    address(&sa, htonl(INADDR_LOOPBACK), PORT_SHARE);
    if (fd >= 0 && (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(fd, 8) != 0)) {
        close(fd);
        return -1;
    }
    return fd;
}

/** Connect to 127.0.0.1:PORT_SHARE and accept the connection on whichever
 * of `a` and `b` it reaches, or on `a` alone when `b` is -1: the index of
 * that listener, 0 or 1, or -1 for a failure or a connection both had. */
static int share_connect(int a, int b)
{
    struct sockaddr_in sa;
    struct pollfd pf[2];
    int c = socket(AF_INET, SOCK_STREAM, 0), s, which;

    address(&sa, htonl(INADDR_LOOPBACK), PORT_SHARE);
    if (c < 0 || connect(c, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        return -1;
    }
    pf[0].fd = a;
    pf[1].fd = b;
    pf[0].events = pf[1].events = POLLIN;
    if (poll(pf, b < 0 ? 1 : 2, -1) != 1) {
        close(c);
        return -1;
    }
    which = (pf[0].revents & POLLIN) ? 0 : 1;
    s = accept(which ? b : a, NULL, NULL);
    close(c);
    if (s < 0) {
        return -1;
    }
    close(s);
    return which;
}

/** In a child that gave up root: a socket with SO_REUSEPORT binds the
 * port of root's listeners. 0 when the bind is EADDRINUSE, or the number
 * of the check that failed. */
static int share_stranger(void)
{
    struct sockaddr_in sa;
    int fd = share_socket();

    address(&sa, htonl(INADDR_LOOPBACK), PORT_SHARE);
    if (fd < 0) {
        return 2;
    }
    return bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0 ? 3 : errno == EADDRINUSE ? 0 : 4;
}

/** The row `reuseport-tcp`. */
static int reuseport_tcp(void)
{
    int a = share_listener(), b = share_listener(), c = socket(AF_INET, SOCK_STREAM, 0);
    int i, which, got[2] = {0, 0}, status = 0;
    struct sockaddr_in sa;
    pid_t pid;

    if (a < 0 || b < 0) {
        return fail("reuseport-tcp: two listeners with SO_REUSEPORT did not share the port");
    }
    address(&sa, htonl(INADDR_LOOPBACK), PORT_SHARE);
    if (c < 0 || bind(c, (struct sockaddr *)&sa, sizeof(sa)) == 0 || errno != EADDRINUSE) {
        return fail("reuseport-tcp: a socket without it was let in");
    }
    close(c);
    pid = fork();
    if (pid == 0) {
        _exit(setuid(65534) != 0 ? 9 : share_stranger());
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        errno = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        return fail("reuseport-tcp: another user's socket, by check number in errno's place");
    }
    for (i = 0; i < 32; i++) {
        if ((which = share_connect(a, b)) < 0) {
            return fail("reuseport-tcp: a connection was not accepted once");
        }
        got[which]++;
    }
    if (got[0] == 0 || got[1] == 0) {
        return fail("reuseport-tcp: 32 connections all went to one listener");
    }
    close(a);
    for (i = 0; i < 8; i++) {
        if (share_connect(b, -1) != 0) {
            return fail("reuseport-tcp: the listener left did not take a connection");
        }
    }
    report_held();
    close(b);
    return 0;
}

/** The SO_RXQ_OVFL count of the datagram `msg` describes, or -1 for none. */
static long ovfl_count(struct msghdr *msg)
{
    struct cmsghdr *c;
    unsigned v;

    for (c = CMSG_FIRSTHDR(msg); c; c = CMSG_NXTHDR(msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_RXQ_OVFL) {
            memcpy(&v, CMSG_DATA(c), sizeof(v));
            return (long)v;
        }
    }
    return -1;
}

/** The row `rxq-ovfl`. */
static int rxq_ovfl(void)
{
    int rx = udp_bound(htonl(INADDR_LOOPBACK), PORT_OVFL), tx = socket(AF_INET, SOCK_DGRAM, 0);
    static unsigned char big[1000];
    struct msghdr msg;
    int i, queued = 0;

    if (rx < 0 || tx < 0 || seti(rx, SOL_SOCKET, SO_RCVBUF, 0) != 0 ||
        seti(rx, SOL_SOCKET, SO_RXQ_OVFL, 1) != 0) {
        return fail("rxq-ovfl: setup");
    }
    for (i = 0; i < 10; i++) {
        if (send_to(tx, htonl(INADDR_LOOPBACK), PORT_OVFL, big, sizeof(big)) != 0) {
            return fail("rxq-ovfl: send");
        }
    }
    while (recv(rx, data, sizeof(data), MSG_DONTWAIT) == (ssize_t)sizeof(big)) {
        queued++;
    }
    if (queued == 0 || queued == 10) {
        return fail("rxq-ovfl: the queue did not overflow");
    }
    if (send_to(tx, htonl(INADDR_LOOPBACK), PORT_OVFL, "o", 1) != 0 || take(rx, &msg, NULL) != 1 ||
        ovfl_count(&msg) != 10 - queued) {
        return fail("rxq-ovfl: the count of the drops");
    }
    report_held();
    close(rx);
    close(tx);
    return 0;
}

/* ------------------------------------------------------------------ */
/* IP_PKTINFO.                                                        */
/* ------------------------------------------------------------------ */

/**
 * Whether the datagram `msg` describes came with IP_PKTINFO of the
 * interface `ifindex`, the local address `spec` and the destination `dst`,
 * both in network order, then, unless `ttl` is -1, IP_TTL `ttl` and IP_TOS
 * `tos`, in that order and alone.
 */
static int pktinfo_is(struct msghdr *msg, int ifindex, in_addr_t spec, in_addr_t dst, int ttl,
                      int tos)
{
    struct cmsghdr *c = CMSG_FIRSTHDR(msg);
    struct in_pktinfo pi;
    int v;

    if (!c || c->cmsg_level != IPPROTO_IP || c->cmsg_type != IP_PKTINFO ||
        c->cmsg_len != CMSG_LEN(sizeof(pi))) {
        return 0;
    }
    memcpy(&pi, CMSG_DATA(c), sizeof(pi));
    if (pi.ipi_ifindex != ifindex || pi.ipi_spec_dst.s_addr != spec || pi.ipi_addr.s_addr != dst) {
        return 0;
    }
    c = CMSG_NXTHDR(msg, c);
    if (ttl < 0) {
        return 1;
    }
    if (!c || c->cmsg_level != IPPROTO_IP || c->cmsg_type != IP_TTL) {
        return 0;
    }
    memcpy(&v, CMSG_DATA(c), sizeof(v));
    if (v != ttl) {
        return 0;
    }
    c = CMSG_NXTHDR(msg, c);
    return c && c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TOS &&
           c->cmsg_len == CMSG_LEN(1) && *CMSG_DATA(c) == (unsigned char)tos &&
           !CMSG_NXTHDR(msg, c);
}

/** A UDP socket bound to `ip` and `port` that asked for IP_PKTINFO,
 * IP_RECVTTL and IP_RECVTOS, or -1. */
static int pktinfo_socket(in_addr_t ip, int port)
{
    int fd = udp_bound(ip, port);

    if (fd >= 0 &&
        (seti(fd, IPPROTO_IP, IP_PKTINFO, 1) != 0 || seti(fd, IPPROTO_IP, IP_RECVTTL, 1) != 0 ||
         seti(fd, IPPROTO_IP, IP_RECVTOS, 1) != 0)) {
        close(fd);
        return -1;
    }
    return fd;
}

/** Send `text` from the wildcard socket `fd` to `to` with IP_PKTINFO's
 * source `src`, or none for 0, and with IP_TTL and IP_TOS unless `ttl` is
 * -1: 0, or the errno. */
static int reply(int fd, const struct sockaddr_in *to, in_addr_t src, int ttl, int tos)
{
    unsigned long buf[64];
    struct iovec iov;
    struct msghdr msg;
    struct cmsghdr *c;
    struct in_pktinfo pi;
    size_t used = 0;

    iov.iov_base = "answer";
    iov.iov_len = 6;
    memset(&msg, 0, sizeof(msg));
    memset(buf, 0, sizeof(buf));
    msg.msg_name = (void *)to;
    msg.msg_namelen = sizeof(*to);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = buf;
    msg.msg_controllen = sizeof(buf);
    c = CMSG_FIRSTHDR(&msg);
    if (src != 0) {
        memset(&pi, 0, sizeof(pi));
        pi.ipi_spec_dst.s_addr = src;
        c->cmsg_level = IPPROTO_IP;
        c->cmsg_type = IP_PKTINFO;
        c->cmsg_len = CMSG_LEN(sizeof(pi));
        memcpy(CMSG_DATA(c), &pi, sizeof(pi));
        used += CMSG_SPACE(sizeof(pi));
        c = (struct cmsghdr *)((char *)buf + used);
    }
    if (ttl >= 0) {
        c->cmsg_level = IPPROTO_IP;
        c->cmsg_type = IP_TTL;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &ttl, sizeof(ttl));
        used += CMSG_SPACE(sizeof(int));
        c = (struct cmsghdr *)((char *)buf + used);
        c->cmsg_level = IPPROTO_IP;
        c->cmsg_type = IP_TOS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &tos, sizeof(tos));
        used += CMSG_SPACE(sizeof(int));
    }
    msg.msg_controllen = used;
    if (used == 0) {
        msg.msg_control = NULL;
    }
    return sendmsg(fd, &msg, 0) == 6 ? 0 : errno;
}

/** The rows `pktinfo-lo` and `pktinfo-card`, from the sender `tx`, bound to
 * 127.0.0.1, to the wildcard socket `wild`. The sender's address is left in
 * `*from`. */
static int pktinfo_local(int wild, int tx, struct sockaddr_in *from)
{
    in_addr_t loop = htonl(INADDR_LOOPBACK);
    int bound = pktinfo_socket(card.s_addr, PORT_BOUND);
    struct msghdr msg;

    if (bound < 0 || seti(tx, IPPROTO_IP, IP_TTL, 9) != 0 ||
        seti(tx, IPPROTO_IP, IP_TOS, 0x10) != 0) {
        return fail("pktinfo-lo: setup");
    }
    if (send_to(tx, loop, PORT_WILD, "l", 1) != 0 || take(wild, &msg, from) != 1 ||
        !pktinfo_is(&msg, lo_index, loop, loop, 9, 0x10)) {
        return fail("pktinfo-lo: a datagram to 127.0.0.1");
    }
    report_held();
    if (send_to(tx, card.s_addr, PORT_WILD, "c", 1) != 0 || take(wild, &msg, from) != 1 ||
        !pktinfo_is(&msg, lo_index, card.s_addr, card.s_addr, 9, 0x10)) {
        return fail("pktinfo-card: a datagram to eth0's address");
    }
    if (send_to(tx, card.s_addr, PORT_BOUND, "b", 1) != 0 || take(bound, &msg, NULL) != 1 ||
        !pktinfo_is(&msg, lo_index, card.s_addr, card.s_addr, 9, 0x10)) {
        return fail("pktinfo-card: a datagram to the socket bound to eth0's address");
    }
    report_held();
    close(bound);
    return 0;
}

/** The source of the next datagram on `fd`, in network order, or 0 when
 * none of 6 bytes comes. */
static in_addr_t source_of(int fd)
{
    struct sockaddr_in sa;
    socklen_t len = sizeof(sa);

    memset(&sa, 0, sizeof(sa));
    if (recvfrom(fd, data, sizeof(data), 0, (struct sockaddr *)&sa, &len) != 6) {
        return 0;
    }
    return sa.sin_addr.s_addr;
}

/** The rows `pktinfo-lo`, `pktinfo-card` and `reply-source`, on the
 * wildcard socket `wild`. */
static int pktinfo_rows(int wild)
{
    int tx = udp_bound(htonl(INADDR_LOOPBACK), PORT_SRC);
    struct sockaddr_in from;

    if (tx < 0) {
        return fail("pktinfo-lo: the sender");
    }
    if (pktinfo_local(wild, tx, &from) != 0) {
        return 1;
    }
    if (from.sin_addr.s_addr != htonl(INADDR_LOOPBACK) ||
        reply(wild, &from, card.s_addr, -1, 0) != 0 || source_of(tx) != card.s_addr) {
        return fail("reply-source: an answer with IP_PKTINFO did not come from eth0's address");
    }
    if (reply(wild, &from, 0, -1, 0) != 0 || source_of(tx) != htonl(INADDR_LOOPBACK)) {
        return fail("reply-source: an answer without it did not come from 127.0.0.1");
    }
    report_held();
    close(tx);
    return 0;
}

/* ------------------------------------------------------------------ */
/* The tailnet.                                                       */
/* ------------------------------------------------------------------ */

static int nl = -1; /* the NETLINK_ROUTE socket */

/* A request of netlink: its header, then up to 256 bytes of body. */
struct req {
    unsigned int len;
    unsigned short type, flags;
    unsigned int seq, pid;
    unsigned char body[256];
};

/** Start the request `r` of `type` with `flags` and NLM_F_REQUEST, its body
 * the `len` bytes at `fixed`. */
static void req_start(struct req *r, int type, int flags, const void *fixed, unsigned len)
{
    memset(r, 0, sizeof(*r));
    r->len = 16u + ((len + 3u) & ~3u);
    r->type = (unsigned short)type;
    r->flags = (unsigned short)(NLM_F_REQUEST | NLM_F_ACK | flags);
    r->seq = nl_seq++;
    r->pid = 0; /* the kernel's port */
    memcpy(r->body, fixed, len);
}

/** Append the attribute `type` of the `len` bytes at `value` to `r`. */
static void req_attr(struct req *r, int type, const void *value, unsigned len)
{
    unsigned char *at = (unsigned char *)r + r->len;
    unsigned short head[2];

    head[0] = (unsigned short)(4u + len);
    head[1] = (unsigned short)type;
    memcpy(at, head, 4);
    memcpy(at + 4, value, len);
    r->len += (4u + len + 3u) & ~3u;
}

/** Send `r` and read its acknowledgement: 0, or the negative errno it
 * gives, -1000 for none. */
static int req_ask(struct req *r)
{
    unsigned buf[256];
    int n, error;

    if (send(nl, r, r->len, 0) != (ssize_t)r->len) {
        return -1000;
    }
    n = (int)recv(nl, buf, sizeof(buf), 0);
    if (n < 20 || (buf[1] & 0xffffu) != NLMSG_ERROR) {
        return -1000;
    }
    memcpy(&error, buf + 4, sizeof(error));
    return error;
}

/** Add or delete, as `type` says, the rule of `family` that makes the mark
 * ODD_MARK unreachable, as `ip rule add fwmark 0x1234 unreachable` asks:
 * as `req_ask`. */
static int odd_rule(int type, int family)
{
    unsigned char frh[12] = {0};
    struct req r;
    unsigned v;

    frh[0] = (unsigned char)family;
    frh[5] = RTPROT_BOOT;
    frh[7] = FR_ACT_UNREACHABLE;
    req_start(&r, type, type == RTM_NEWRULE ? NLM_F_CREATE | NLM_F_EXCL : 0, frh, sizeof(frh));
    v = RULE_PRIO;
    req_attr(&r, FRA_PRIORITY, &v, 4);
    v = ODD_MARK;
    req_attr(&r, FRA_FWMARK, &v, 4);
    v = 0xffffffffu;
    req_attr(&r, FRA_FWMASK, &v, 4);
    v = 0;
    req_attr(&r, FRA_TABLE, &v, 4);
    return req_ask(&r);
}

/** Remove the unreachable rules this process added, and no other, at exit
 * or at the end of `mark-lookup`: 0, or the first deletion's negative errno,
 * as `req_ask`. */
static int rules_remove(void)
{
    int error = 0, e;

    if (rules_added & RULE4) {
        rules_added &= ~RULE4;
        error = odd_rule(RTM_DELRULE, AF_INET);
    }
    if (rules_added & RULE6) {
        rules_added &= ~RULE6;
        e = odd_rule(RTM_DELRULE, AF_INET6);
        error = error != 0 ? error : e;
    }
    return error;
}

static char stamps_kept[16]; /* what the row `timestamps` found, to put back */

/** Write `text` to net/ipv4/tcp_timestamps: 0, or errno. */
static int stamps_write(const char *text)
{
    int fd = open(STAMPS_FILE, O_WRONLY), error;

    if (fd < 0) {
        return errno;
    }
    error = write(fd, text, strlen(text)) == (ssize_t)strlen(text) ? 0 : errno;
    close(fd);
    return error;
}

/** Remove the rules at exit, as `rules_remove` without its result, and put
 * tcp_timestamps back. */
static void rules_at_exit(void)
{
    (void)rules_remove();
    if (stamps_kept[0] != '\0') {
        (void)stamps_write(stamps_kept);
    }
}

/** Give sockopt0 the address `local` of `family` with `prefix` bits, the
 * peer `peer` for IPv4, without duplicate address detection for IPv6: as
 * `req_ask`. */
static int tun_address(int family, const char *local, const char *peer, int prefix)
{
    unsigned char ifa[8] = {0}, a[16], b[16];
    unsigned len = family == AF_INET6 ? 16u : 4u;
    struct req r;

    ifa[0] = (unsigned char)family;
    ifa[1] = (unsigned char)prefix;
    ifa[2] = family == AF_INET6 ? IFA_F_NODAD : 0;
    memcpy(ifa + 4, &tun_index, sizeof(tun_index));
    inet_pton(family, local, a);
    inet_pton(family, peer, b);
    req_start(&r, RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, ifa, sizeof(ifa));
    req_attr(&r, IFA_LOCAL, a, len);
    req_attr(&r, IFA_ADDRESS, family == AF_INET6 ? a : b, len);
    return req_ask(&r);
}

/** The row `tun-setup`: sockopt0, up, with its addresses. */
static int tun_setup(void)
{
    struct ifreq ifr;
    int s = socket(AF_INET, SOCK_DGRAM, 0);

    nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    tun = open("/dev/net/tun", O_RDWR | O_NONBLOCK);
    memset(&ifr, 0, sizeof(ifr));
    strcpy(ifr.ifr_name, "sockopt0");
    ifr.ifr_flags = TUN_IFF_TUN | TUN_IFF_NO_PI;
    if (s < 0 || nl < 0 || tun < 0 || ioctl(tun, TUNSETIFF, &ifr) != 0) {
        return fail("tun-setup: TUNSETIFF");
    }
    tun_index = (int)if_nametoindex("sockopt0");
    if (ioctl(s, SIOCGIFFLAGS, &ifr) != 0) {
        return fail("tun-setup: SIOCGIFFLAGS");
    }
    ifr.ifr_flags |= IFF_UP;
    if (tun_index <= 0 || ioctl(s, SIOCSIFFLAGS, &ifr) != 0) {
        return fail("tun-setup: up");
    }
    if (tun_address(AF_INET, TUN_ADDR, TUN_PEER, 32) != 0 ||
        tun_address(AF_INET6, TUN6_ADDR, TUN6_ADDR, 64) != 0) {
        return fail("tun-setup: the tailnet's addresses");
    }
    report_held();
    close(s);
    return 0;
}

/** The ones' complement sum of the `n` bytes at `p`, folded. */
static unsigned short ip_sum(const unsigned char *p, int n)
{
    unsigned long sum = 0;
    int i;

    for (i = 0; i + 1 < n; i += 2) {
        sum += (unsigned long)(p[i] << 8 | p[i + 1]);
    }
    while (sum >> 16) {
        sum = (sum & 0xffffu) + (sum >> 16);
    }
    return (unsigned short)~sum;
}

/** Write to the TUN a UDP datagram of one byte from TUN_PEER:PORT_PEER to
 * TUN_ADDR:`port`, with TTL 33 and TOS 0x20 and no UDP checksum: 0, or -1. */
static int tun_inject(int port)
{
    unsigned char pkt[29] = {0x45, 0x20, 0, 29, 0, 1, 0, 0, 33, IPPROTO_UDP};
    unsigned short sum;

    inet_pton(AF_INET, TUN_PEER, pkt + 12);
    inet_pton(AF_INET, TUN_ADDR, pkt + 16);
    sum = ip_sum(pkt, 20);
    pkt[10] = (unsigned char)(sum >> 8);
    pkt[11] = (unsigned char)sum;
    pkt[20] = PORT_PEER >> 8;
    pkt[21] = PORT_PEER & 0xff;
    pkt[22] = (unsigned char)(port >> 8);
    pkt[23] = (unsigned char)port;
    pkt[25] = 9;
    pkt[28] = 't';
    return write(tun, pkt, sizeof(pkt)) == (ssize_t)sizeof(pkt) ? 0 : -1;
}

/** Read the TUN until an IPv4 UDP datagram to port `port` comes, skipping
 * others, into `buf` of `size` bytes: its length, or -1 when none waits. */
static int tun_read(unsigned char *buf, int size, int port)
{
    int n;

    while ((n = (int)read(tun, buf, (size_t)size)) > 0) {
        if (n >= 28 && buf[0] == 0x45 && buf[9] == IPPROTO_UDP &&
            (buf[22] << 8 | buf[23]) == port) {
            return n;
        }
    }
    return -1;
}

/** Read the TUN until an IPv4 datagram or fragment to `group` comes,
 * skipping others, into `buf` of `size` bytes: its length, or -1 when none
 * waits. */
static int tun_read_to(unsigned char *buf, int size, in_addr_t group)
{
    int n;

    while ((n = (int)read(tun, buf, (size_t)size)) > 0) {
        if (n >= 20 && (buf[0] >> 4) == 4 && memcmp(buf + 16, &group, 4) == 0) {
            return n;
        }
    }
    return -1;
}

/** The checks of `reply-tun` of the UDP socket `u`, whose IP_MULTICAST_IF
 * names the TUN of address `me`, connected to `group`: getsockname gives
 * `me`, the address its send leaves the TUN from. 0, or 1 after `fail`. */
static int tun_group_connected(int u, struct in_addr me, in_addr_t group)
{
    unsigned char pkt[2048];
    struct sockaddr_in sa, name;
    socklen_t namelen = sizeof(name);

    address(&sa, group, PORT_PEER);
    if (connect(u, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
        getsockname(u, (struct sockaddr *)&name, &namelen) != 0 ||
        name.sin_addr.s_addr != me.s_addr) {
        return fail("reply-tun: a socket connected to a group did not take IP_MULTICAST_IF's "
                    "address");
    }
    if (send(u, "c", 1, 0) != 1 || tun_read_to(pkt, sizeof(pkt), group) != 29 ||
        memcmp(pkt + 12, &me, 4) != 0 || pkt[28] != 'c') {
        return fail("reply-tun: the connected socket's datagram did not leave by the TUN from its "
                    "address");
    }
    return 0;
}

/** The checks of `reply-tun` of a send to a group by the TUN, whose
 * address is `me`: by IP_MULTICAST_IF's address, as BusyBox's ping -I gives
 * it, by its index with IP_MULTICAST_TTL, with IP_MULTICAST_TTL 0, whole
 * and in fragments, which RFC 1112 keeps on this machine, and connected to
 * the group (`tun_group_connected`). 0, or 1 after `fail`. */
static int tun_group(struct in_addr me)
{
    static char big[3000]; /* past the TUN's MTU of 1500 */
    unsigned char pkt[2048];
    in_addr_t group = htonl(0xef010203);
    struct sockaddr_in sa;
    struct ip_mreqn byindex;
    int u = socket(AF_INET, SOCK_DGRAM, 0);

    address(&sa, me.s_addr, 0);
    if (u < 0 || setsockopt(u, IPPROTO_IP, IP_MULTICAST_IF, &sa, sizeof(sa)) != 0 ||
        send_to(u, group, PORT_PEER, "g", 1) != 0 || tun_read(pkt, sizeof(pkt), PORT_PEER) < 0) {
        return fail("reply-tun: a datagram to a group did not leave by IP_MULTICAST_IF's address");
    }
    if (memcmp(pkt + 12, &me, 4) != 0 || memcmp(pkt + 16, &group, 4) != 0 || pkt[8] != 1) {
        return fail("reply-tun: the group datagram's source, destination or TTL");
    }
    memset(&byindex, 0, sizeof(byindex));
    byindex.imr_ifindex = tun_index;
    if (setsockopt(u, IPPROTO_IP, IP_MULTICAST_IF, &byindex, sizeof(byindex)) != 0 ||
        seti(u, IPPROTO_IP, IP_MULTICAST_TTL, 4) != 0 ||
        send_to(u, group, PORT_PEER, "g", 1) != 0 || tun_read(pkt, sizeof(pkt), PORT_PEER) < 0) {
        return fail("reply-tun: a datagram to a group did not leave by IP_MULTICAST_IF's index");
    }
    if (memcmp(pkt + 12, &me, 4) != 0 || pkt[8] != 4) {
        return fail("reply-tun: the group datagram's source or IP_MULTICAST_TTL");
    }
    if (seti(u, IPPROTO_IP, IP_MULTICAST_TTL, 0) != 0 ||
        send_to(u, group, PORT_PEER, "z", 1) != 0 ||
        send_to(u, group, PORT_PEER, big, sizeof(big)) != 0) {
        return fail("reply-tun: a send to a group with IP_MULTICAST_TTL 0 failed");
    }
    if (seti(u, IPPROTO_IP, IP_MULTICAST_TTL, 1) != 0 ||
        send_to(u, group, PORT_PEER, "g", 1) != 0 || tun_read_to(pkt, sizeof(pkt), group) != 29 ||
        pkt[8] != 1 || pkt[28] != 'g') {
        return fail("reply-tun: a datagram to a group with IP_MULTICAST_TTL 0 left by the TUN, "
                    "or the one of TTL 1 after it did not");
    }
    if (tun_group_connected(u, me, group) != 0) {
        return 1;
    }
    close(u);
    return 0;
}

/** The rows `pktinfo-tun` and `reply-tun`, on the wildcard socket `wild`. */
static int tun_rows(int wild)
{
    struct in_addr me;
    struct sockaddr_in from;
    struct msghdr msg;
    unsigned char pkt[2048];
    int bound;

    inet_pton(AF_INET, TUN_ADDR, &me);
    bound = pktinfo_socket(me.s_addr, PORT_BOUND);
    if (bound < 0 || tun_inject(PORT_WILD) != 0 || take(wild, &msg, &from) != 1 ||
        !pktinfo_is(&msg, tun_index, me.s_addr, me.s_addr, 33, 0x20)) {
        return fail("pktinfo-tun: a datagram from the tailnet to the wildcard socket");
    }
    if (tun_inject(PORT_BOUND) != 0 || take(bound, &msg, NULL) != 1 ||
        !pktinfo_is(&msg, tun_index, me.s_addr, me.s_addr, 33, 0x20)) {
        return fail("pktinfo-tun: a datagram from the tailnet to the bound socket");
    }
    report_held();
    while (read(tun, pkt, sizeof(pkt)) > 0) {
    }
    if (reply(wild, &from, me.s_addr, 5, 0x28) != 0 || tun_read(pkt, sizeof(pkt), PORT_PEER) < 0) {
        return fail("reply-tun: the answer did not leave by the TUN");
    }
    if (memcmp(pkt + 12, &me, 4) != 0 || pkt[8] != 5 || pkt[1] != 0x28) {
        return fail("reply-tun: the answer's source, TTL or TOS");
    }
    if (tun_group(me) != 0) {
        return 1;
    }
    report_held();
    close(bound);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Marks.                                                             */
/* ------------------------------------------------------------------ */

/** The row `mark-readback`. */
static int mark_readback(void)
{
    int u = socket(AF_INET, SOCK_DGRAM, 0), t = socket(AF_INET, SOCK_STREAM, 0);
    int u6 = socket(AF_INET6, SOCK_DGRAM, 0);

    if (u < 0 || t < 0 || u6 < 0) {
        return fail("mark-readback: socket");
    }
    if (seti(u, SOL_SOCKET, SO_MARK, TS_MARK) != 0 || geti(u, SOL_SOCKET, SO_MARK) != TS_MARK ||
        seti(t, SOL_SOCKET, SO_MARK, TS_MARK) != 0 || geti(t, SOL_SOCKET, SO_MARK) != TS_MARK ||
        seti(u6, SOL_SOCKET, SO_MARK, TS_MARK) != 0 || geti(u6, SOL_SOCKET, SO_MARK) != TS_MARK) {
        return fail("mark-readback: SO_MARK 0x80000");
    }
    report_held();
    close(u);
    close(t);
    close(u6);
    return 0;
}

/** Send one byte from `fd` to the `tolen` bytes at `to`: 0, or the errno. */
static int send_one(int fd, const void *to, socklen_t tolen)
{
    return sendto(fd, "m", 1, 0, (const struct sockaddr *)to, tolen) == 1 ? 0 : errno;
}

/** The peers of the tailnet, `*to4` and `*to6`, at port PORT_PEER + 1. */
static void peers(struct sockaddr_in *to4, struct sockaddr_in6 *to6)
{
    address(to4, 0, PORT_PEER + 1);
    inet_pton(AF_INET, TUN_PEER, &to4->sin_addr);
    memset(to6, 0, sizeof(*to6));
    to6->sin6_family = AF_INET6;
    to6->sin6_port = htons(PORT_PEER + 1);
    inet_pton(AF_INET6, TUN6_PEER, &to6->sin6_addr);
}

/** Begin to connect a nonblocking TCP socket with the mark `mark` to the
 * peer `to`: the errno, EINPROGRESS once the SYN has left. */
static int connect_marked(int mark, const struct sockaddr_in *to)
{
    int t = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0), err;

    if (t < 0 || seti(t, SOL_SOCKET, SO_MARK, mark) != 0) {
        return -1;
    }
    err = connect(t, (const struct sockaddr *)to, sizeof(*to)) == 0 ? 0 : errno;
    close(t);
    return err;
}

/** The row `mark-lookup`. */
static int mark_lookup(void)
{
    int u = socket(AF_INET, SOCK_DGRAM, 0), u6 = socket(AF_INET6, SOCK_DGRAM, 0), error;
    struct sockaddr_in to4;
    struct sockaddr_in6 to6;

    peers(&to4, &to6);
    if (u < 0 || u6 < 0 || odd_rule(RTM_NEWRULE, AF_INET) != 0) {
        return fail("mark-lookup: the rule of IPv4");
    }
    rules_added |= RULE4;
    if (odd_rule(RTM_NEWRULE, AF_INET6) != 0) {
        return fail("mark-lookup: the rule of IPv6");
    }
    rules_added |= RULE6;
    if (send_one(u, &to4, sizeof(to4)) != 0 || send_one(u6, &to6, sizeof(to6)) != 0) {
        return fail("mark-lookup: an unmarked datagram was not sent");
    }
    if (send_cmsg(u, &to4, sizeof(to4), SOL_SOCKET, SO_MARK, ODD_MARK) != ENETUNREACH ||
        send_cmsg(u6, &to6, sizeof(to6), SOL_SOCKET, SO_MARK, ODD_MARK) != ENETUNREACH ||
        send_cmsg(u, &to4, sizeof(to4), SOL_SOCKET, SO_MARK, TS_MARK) != 0) {
        return fail("mark-lookup: a control message's mark was not routed by it");
    }
    if (seti(u, SOL_SOCKET, SO_MARK, ODD_MARK) != 0 ||
        seti(u6, SOL_SOCKET, SO_MARK, ODD_MARK) != 0 ||
        send_one(u, &to4, sizeof(to4)) != ENETUNREACH ||
        send_one(u6, &to6, sizeof(to6)) != ENETUNREACH) {
        return fail("mark-lookup: SO_MARK was not routed by");
    }
    if (connect(u, (const struct sockaddr *)&to4, sizeof(to4)) == 0 || errno != ENETUNREACH ||
        connect_marked(ODD_MARK, &to4) != ENETUNREACH ||
        connect_marked(TS_MARK, &to4) != EINPROGRESS) {
        return fail("mark-lookup: a connect was not routed by its socket's mark");
    }
    error = rules_remove();
    if (error != 0) {
        errno = -error;
        return fail("mark-lookup: a rule was not deleted");
    }
    if (send_one(u, &to4, sizeof(to4)) != 0) {
        return fail("mark-lookup: the rule was not removed");
    }
    report_held();
    close(u);
    close(u6);
    return 0;
}

/** The checks of `mark-privilege` in a process without privilege: 0, or
 * the number of the first that failed. */
static int unprivileged(void)
{
    int u = socket(AF_INET, SOCK_DGRAM, 0), u6 = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in to4;
    struct sockaddr_in6 to6;

    peers(&to4, &to6);
    if (u < 0 || u6 < 0) {
        return 1;
    }
    if (seti(u, SOL_SOCKET, SO_MARK, TS_MARK) != EPERM ||
        seti(u6, SOL_SOCKET, SO_MARK, TS_MARK) != EPERM || geti(u, SOL_SOCKET, SO_MARK) != 0) {
        return 2;
    }
    if (send_cmsg(u, &to4, sizeof(to4), SOL_SOCKET, SO_MARK, TS_MARK) != EPERM) {
        return 3;
    }
    if (seti(u, SOL_SOCKET, SO_PRIORITY, 7) != EPERM || seti(u, SOL_SOCKET, SO_PRIORITY, 6) != 0) {
        return 4;
    }
    if (seti(u, SOL_SOCKET, SO_RCVBUFFORCE, 65536) != EPERM ||
        seti(u, SOL_SOCKET, SO_DEBUG, 1) != EACCES) {
        return 5;
    }
    return 0;
}

/** The row `mark-privilege`: `unprivileged` in a child that gave up root. */
static int mark_privilege(void)
{
    int status = 0;
    pid_t pid = fork();

    if (pid == 0) {
        _exit(setuid(65534) != 0 ? 9 : unprivileged());
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid) {
        return fail("mark-privilege: fork");
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        errno = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        return fail("mark-privilege: a check without privilege, by number in errno's place");
    }
    report_held();
    return 0;
}

/* ------------------------------------------------------------------ */
/* TCP.                                                               */
/* ------------------------------------------------------------------ */

/** TCP_INFO of `fd` into `*ti`: 0, or -1. */
static int tcp_info_of(int fd, struct tcp_info *ti)
{
    socklen_t len = sizeof(*ti);

    memset(ti, 0, sizeof(*ti));
    return getsockopt(fd, IPPROTO_TCP, TCP_INFO, ti, &len) == 0 ? 0 : -1;
}

/** Connect over 127.0.0.1 at PORT_TCP: the client in `*client` and the
 * accepted server in `*server`. 0, or -1. */
static int tcp_pair(int *client, int *server)
{
    struct sockaddr_in sa;
    int l = socket(AF_INET, SOCK_STREAM, 0);

    address(&sa, htonl(INADDR_LOOPBACK), PORT_TCP);
    *client = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0 || *client < 0 || bind(l, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
        listen(l, 1) != 0 || connect(*client, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        return -1;
    }
    *server = accept(l, NULL, NULL);
    close(l);
    return *server < 0 ? -1 : 0;
}

/** Write ten bytes from `fd`, one at a time, from `from` on: 0, or -1. */
static int ten_writes(int fd, char from)
{
    char c;
    int i;

    for (i = 0; i < 10; i++) {
        c = (char)(from + i);
        if (write(fd, &c, 1) != 1) {
            return -1;
        }
    }
    return 0;
}

/** The rows `nodelay` and `cork`, from `client` to `server`. */
static int nagle_rows(int client, int server)
{
    struct tcp_info before, after;
    char got[20];

    if (seti(client, IPPROTO_TCP, TCP_NODELAY, 1) != 0 || tcp_info_of(client, &before) != 0 ||
        ten_writes(client, 'a') != 0 || tcp_info_of(client, &after) != 0 ||
        after.tcpi_data_segs_out - before.tcpi_data_segs_out != 10) {
        return fail("nodelay: ten writes did not leave in ten segments");
    }
    report_held();
    if (seti(client, IPPROTO_TCP, TCP_CORK, 1) != 0 || tcp_info_of(client, &before) != 0 ||
        ten_writes(client, 'k') != 0 || tcp_info_of(client, &after) != 0 ||
        after.tcpi_data_segs_out - before.tcpi_data_segs_out > 1) {
        return fail("cork: ten writes under the cork left in more than one segment");
    }
    if (seti(client, IPPROTO_TCP, TCP_CORK, 0) != 0 ||
        recv(server, got, sizeof(got), MSG_WAITALL) != (ssize_t)sizeof(got) ||
        memcmp(got, "abcdefghijklmnopqrst", sizeof(got)) != 0) {
        return fail("cork: the peer did not read the twenty bytes");
    }
    report_held();
    return 0;
}

/** The rows `nodelay`, `cork`, `maxseg` and `linger`. */
static int tcp_rows(void)
{
    struct linger lg = {1, 0};
    struct tcp_info ti;
    int client, server;
    char c;

    if (tcp_pair(&client, &server) != 0) {
        return fail("nodelay: the connection");
    }
    if (nagle_rows(client, server) != 0) {
        return 1;
    }
    if (tcp_info_of(client, &ti) != 0 || ti.tcpi_snd_mss == 536 ||
        geti(client, IPPROTO_TCP, TCP_MAXSEG) != (int)ti.tcpi_snd_mss) {
        return fail("maxseg: TCP_MAXSEG is not the connection's");
    }
    report_held();
    if (setsockopt(client, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)) != 0 || close(client) != 0 ||
        recv(server, &c, 1, 0) != -1 || errno != ECONNRESET) {
        return fail("linger: the close did not reset the connection");
    }
    report_held();
    close(server);
    return 0;
}

/** End the pair `client` and `server` with a reset, which leaves its port free:
 * 0, or -1. */
static int pair_reset(int client, int server)
{
    struct linger lg = {1, 0};

    return setsockopt(client, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)) != 0 || close(client) != 0 ||
                   close(server) != 0
               ? -1
               : 0;
}

/** The row `timestamps`: a connection has them, and one opened while
 * tcp_timestamps is 0 has not. */
static int timestamps(void)
{
    struct tcp_info with, still, without;
    int client, server, fd = open(STAMPS_FILE, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, stamps_kept, sizeof(stamps_kept) - 1);

    close(fd);
    if (n <= 0) {
        stamps_kept[0] = '\0';
        return fail("timestamps: tcp_timestamps cannot be read");
    }
    if (stamps_write("1\n") != 0 || tcp_pair(&client, &server) != 0 ||
        tcp_info_of(client, &with) != 0 || stamps_write("0\n") != 0 ||
        tcp_info_of(client, &still) != 0 || pair_reset(client, server) != 0 ||
        tcp_pair(&client, &server) != 0 || tcp_info_of(client, &without) != 0 ||
        pair_reset(client, server) != 0) {
        return fail("timestamps: the two connections");
    }
    if (!(with.tcpi_options & TCPI_OPT_TIMESTAMPS) || !(still.tcpi_options & TCPI_OPT_TIMESTAMPS)) {
        return fail("timestamps: a connection opened with them has none");
    }
    if ((without.tcpi_options & TCPI_OPT_TIMESTAMPS) ||
        without.tcpi_snd_mss != with.tcpi_snd_mss + 12) {
        return fail("timestamps: a connection opened without has them or their room");
    }
    if (stamps_write("256\n") != EINVAL || stamps_write("255\n") != 0 ||
        stamps_write(stamps_kept) != 0) {
        return fail("timestamps: tcp_timestamps is not from 0 to 255");
    }
    report_held();
    return 0;
}

/** The row `defer-accept`: TCP_DEFER_ACCEPT set and read back on a
 * listener, as Apache Thrift's server sets it, and a connection it
 * accepts. */
static int defer_accept(void)
{
    struct sockaddr_in sa;
    int l = socket(AF_INET, SOCK_STREAM, 0), client = socket(AF_INET, SOCK_STREAM, 0), server;
    char c = 0;

    if (l < 0 || client < 0) {
        return fail("defer-accept: socket");
    }
    if (seti(l, IPPROTO_TCP, TCP_DEFER_ACCEPT, 1) != 0 ||
        geti(l, IPPROTO_TCP, TCP_DEFER_ACCEPT) != 1 ||
        seti(l, IPPROTO_TCP, TCP_DEFER_ACCEPT, -1) != 0 ||
        geti(l, IPPROTO_TCP, TCP_DEFER_ACCEPT) != 0 ||
        seti(l, IPPROTO_TCP, TCP_DEFER_ACCEPT, 5) != 0 ||
        geti(l, IPPROTO_TCP, TCP_DEFER_ACCEPT) != 7) {
        return fail("defer-accept: the value read back");
    }
    address(&sa, htonl(INADDR_LOOPBACK), PORT_DEFER);
    if (bind(l, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(l, 1) != 0 ||
        connect(client, (struct sockaddr *)&sa, sizeof(sa)) != 0 || send(client, "d", 1, 0) != 1) {
        return fail("defer-accept: the connection");
    }
    server = accept(l, NULL, NULL);
    if (server < 0 || geti(server, IPPROTO_TCP, TCP_DEFER_ACCEPT) != 0 ||
        recv(server, &c, 1, 0) != 1 || c != 'd') {
        return fail("defer-accept: the accepted connection");
    }
    report_held();
    close(server);
    close(client);
    close(l);
    return 0;
}

/* ------------------------------------------------------------------ */
/* The probe.                                                         */
/* ------------------------------------------------------------------ */

/** lo's index and eth0's address: 0, or -1. */
static int interfaces(void)
{
    struct ifreq ifr;
    int s = socket(AF_INET, SOCK_DGRAM, 0), rc = -1;

    lo_index = (int)if_nametoindex("lo");
    memset(&ifr, 0, sizeof(ifr));
    strcpy(ifr.ifr_name, "eth0");
    if (s >= 0 && lo_index > 0 && ioctl(s, SIOCGIFADDR, &ifr) == 0) {
        card = ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr;
        rc = card.s_addr != 0 ? 0 : -1;
    }
    if (s >= 0) {
        close(s);
    }
    return rc;
}

/** The rows on the wildcard socket: those of IP_PKTINFO and the
 * tailnet. */
static int wildcard_rows(void)
{
    int wild = pktinfo_socket(htonl(INADDR_ANY), PORT_WILD);

    if (wild < 0) {
        return fail("pktinfo-lo: the wildcard socket");
    }
    if (interfaces() != 0) {
        return fail("pktinfo-lo: lo's index or eth0's address");
    }
    if (pktinfo_rows(wild) != 0 || tun_setup() != 0 || tun_rows(wild) != 0) {
        return 1;
    }
    close(wild);
    return 0;
}

/** Begin the report and plan its assertions, in the order they are
 * checked. */
static void plan(void)
{
    static const char *const ids[] = {
        "defaults",     "refusals",       "readback",    "rcvtimeo",   "sendmsg-buffers",
        "reuseport",    "reuseport-tcp",  "rxq-ovfl",    "pktinfo-lo", "pktinfo-card",
        "reply-source", "tun-setup",      "pktinfo-tun", "reply-tun",  "mark-readback",
        "mark-lookup",  "mark-privilege", "nodelay",     "cork",       "maxseg",
        "linger",       "timestamps",     "defer-accept"};
    unsigned i;

    report_begin(report_case(environ, "guest.default.sockoptmusl"));
    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        report_plan(ids[i]);
    }
}

int main(void)
{
    plan();
    atexit(rules_at_exit);
    if (defaults() != 0 || refusals() != 0 || readback() != 0 || rcvtimeo() != 0 ||
        buffers() != 0 || reuseport() != 0 || reuseport_tcp() != 0 || rxq_ovfl() != 0 ||
        wildcard_rows() != 0 || mark_readback() != 0 || mark_lookup() != 0 ||
        mark_privilege() != 0 || tcp_rows() != 0 || timestamps() != 0 || defer_accept() != 0) {
        return 1;
    }
    report_end();
    printf("SOCKOPTMUSL OK\n");
    return 0;
}
