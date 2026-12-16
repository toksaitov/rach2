/**
 * rawmusl: check the sockets below the transports, as a DHCP client such as
 * dhcpcd uses them: raw sockets of UDP and of other protocols, IPv6's
 * IPV6_CHECKSUM, packet sockets with the link header, and a vector written to
 * any of them.
 *
 * The raw sockets talk over the loopback, and the packet sockets over a TAP,
 * on which the probe plays the other machine: a frame it writes there reaches
 * the stack within the call, and a frame a packet socket sends waits on the
 * TAP when the send returns.
 *
 * Each part is one assertion of etude's report (probe_report.h), for the case
 * ETUDE_CASE names, and a failed part does not stop the next:
 *
 * `kinds`: SOCK_RAW takes protocols 1, 6, 17, 47, 253 and 255 in both
 * families and refuses 0 with EPROTONOSUPPORT. A packet socket reports the
 * type it was made as.
 *
 * `udp4`: a UDP header and payload given to sendmsg in two buffers on a raw
 * IPPROTO_UDP socket reach a UDP socket on 127.0.0.1 as one datagram, and the
 * raw socket reads the datagram back behind its IPv4 header.
 *
 * `udp6`: the same on ::1 with IPV6_CHECKSUM 6, which the kernel fills in, as
 * the UDP socket would take no datagram without it; the raw socket reads it
 * back without its IPv6 header.
 *
 * `checksum6`: an odd IPV6_CHECKSUM is EINVAL, any on an ICMPv6 socket is
 * EINVAL, on a UDP socket ENOPROTOOPT, one past the message makes the send
 * EINVAL, and a message whose sum is wrong reaches a socket that checks none
 * and not one that does.
 *
 * `other`: a message of protocol 253 reaches a raw socket of it, over IPv4 and
 * over IPv6.
 *
 * `frame-in`: a frame of EtherType 0x88b5 written into the TAP reaches an
 * ETH_P_ALL socket of SOCK_RAW whole, with its type in sll_protocol, and one of
 * SOCK_DGRAM bound to 0x88b5 without its header.
 *
 * `filter`: a filter that loads the EtherType from byte 12 passes a frame of
 * 0x88b5 to a SOCK_RAW socket and drops one of 0x88b6.
 *
 * `frame-out`: writev of an Ethernet header and a payload on a bound SOCK_RAW
 * socket leaves as one frame, the source address the caller's; one of 13 bytes
 * is EINVAL, and one past the MTU EMSGSIZE.
 *
 * `one-datagram`: writev of two buffers on a connected UDP socket sends one
 * datagram, and writev on a raw socket, which has no peer, is EDESTADDRREQ.
 *
 * It prints "RAWMUSL OK" and exits 0 when every part held, or prints
 * "RAWMUSL FAIL (part: detail: errno N)" for each failed part and exits 1.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

/* Linux's numbers, which musl's headers leave out. */
#define TUNSETIFF         0x400454caU
#define TUN_IFF_TAP       0x0002
#define TUN_IFF_NO_PI     0x1000
#define OPT_ATTACH        26 /* SO_ATTACH_FILTER */
#define OPT_IPV6_CHECKSUM 7
#define P_ALL             0x0003
#define P_TEST            0x88b5 /* IEEE's types for local experiments */
#define P_OTHER           0x88b6
#define PROTO_TEST        253 /* RFC 3692's, likewise */

struct filter_insn {
    unsigned short code;
    unsigned char jt, jf;
    unsigned k;
};
struct filter_prog {
    unsigned short len;
    const struct filter_insn *insn;
};

static const char body[] = "the message of a raw socket";
#define BODY ((int)sizeof(body))

static int failures;            /* the parts that failed */
static const char *part;        /* the part under way */
static int part_failed;         /* whether the part under way has failed */
static int tap = -1;            /* the TAP, its reads not blocking */
static int tap_index;           /* its interface */
static unsigned char got[2048]; /* what was last read */

/** Begin the part `name`. */
static void begin(const char *name)
{
    part = name;
    part_failed = 0;
    report_part(name);
}

/** Fail the part under way for `what`, with errno. */
static void miss(const char *what)
{
    char why[200];

    snprintf(why, sizeof(why), "%s: errno %d", what, errno);
    printf("RAWMUSL FAIL (%s: %s)\n", part, why);
    report_miss(why);
    if (!part_failed) {
        failures++;
    }
    part_failed = 1;
}

/** Close `fd` unless it is -1. */
static void shut(int fd)
{
    if (fd >= 0) {
        close(fd);
    }
}

/** Read what waits on the socket `fd` into `got`: its length, or -1 with
 * EAGAIN for nothing. What these parts send has arrived when the send
 * returns, but for the loopback, whose drain may follow it, so the read
 * waits for a message the caller `expects`. */
static int take(int fd, int expects)
{
    struct pollfd p;

    p.fd = fd;
    p.events = POLLIN;
    if (expects) {
        poll(&p, 1, -1);
    }
    memset(got, 0, sizeof(got));
    return (int)recv(fd, got, sizeof(got), MSG_DONTWAIT);
}

/** The loopback address of `family` with `port`, in `sa`: its length. */
static socklen_t loop(int family, int port, struct sockaddr_storage *sa)
{
    struct sockaddr_in *in = (struct sockaddr_in *)sa;
    struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)sa;

    memset(sa, 0, sizeof(*sa));
    if (family == AF_INET) {
        in->sin_family = AF_INET;
        in->sin_port = htons((unsigned short)port);
        in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return sizeof(*in);
    }
    in6->sin6_family = AF_INET6;
    in6->sin6_port = htons((unsigned short)port);
    in6->sin6_addr = in6addr_loopback;
    return sizeof(*in6);
}

/** A UDP socket of `family` bound to the loopback at a port of the kernel's
 * choice, which goes to `*port`; or -1. */
static int udp_bound(int family, int *port)
{
    struct sockaddr_storage sa;
    socklen_t len = loop(family, 0, &sa);
    int fd = socket(family, SOCK_DGRAM, 0);

    if (fd < 0 || bind(fd, (struct sockaddr *)&sa, len) != 0 ||
        getsockname(fd, (struct sockaddr *)&sa, &len) != 0) {
        shut(fd);
        return -1;
    }
    *port = ntohs(family == AF_INET ? ((struct sockaddr_in *)&sa)->sin_port
                                    : ((struct sockaddr_in6 *)&sa)->sin6_port);
    return fd;
}

/** Write a UDP header to `port` for `body` at `h`, its checksum 0. */
static void udp_header(unsigned char h[8], int port)
{
    memset(h, 0, 8);
    h[0] = 0x30; /* the source port, 12289 */
    h[1] = 0x01;
    h[2] = (unsigned char)(port >> 8);
    h[3] = (unsigned char)port;
    h[5] = 8 + BODY;
}

/** Send `n` bytes at `head` and then `body` from `fd` to the loopback of
 * `family` in one sendmsg of two buffers: what sendmsg returns. */
static int send_two(int fd, int family, const void *head, size_t n)
{
    struct sockaddr_storage sa;
    struct iovec iov[2];
    struct msghdr m;

    memset(&m, 0, sizeof(m));
    iov[0].iov_base = (void *)head;
    iov[0].iov_len = n;
    iov[1].iov_base = (void *)body;
    iov[1].iov_len = BODY;
    m.msg_name = &sa;
    m.msg_namelen = loop(family, 0, &sa);
    m.msg_iov = iov;
    m.msg_iovlen = 2;
    return (int)sendmsg(fd, &m, 0);
}

/** Set the int option `name` of `level` on `fd` to `v`: 0 or errno. */
static int seti(int fd, int level, int name, int v)
{
    return setsockopt(fd, level, name, &v, sizeof(v)) == 0 ? 0 : errno;
}

/** The type `fd` reports, or -1. */
static int type_of(int fd)
{
    int v = -1;
    socklen_t len = sizeof(v);

    return getsockopt(fd, SOL_SOCKET, SO_TYPE, &v, &len) == 0 ? v : -1;
}

/** `kinds`. */
static void kinds(void)
{
    static const int protos[] = {1, 6, 17, 47, PROTO_TEST, 255};
    int fd, type;
    unsigned i, f;

    begin("kinds");
    for (f = 0; f < 2; f++) {
        for (i = 0; i < sizeof(protos) / sizeof(protos[0]); i++) {
            fd = socket(f ? AF_INET6 : AF_INET, SOCK_RAW, protos[i]);
            if (fd < 0) {
                miss("a raw socket was refused");
            }
            shut(fd);
        }
        fd = socket(f ? AF_INET6 : AF_INET, SOCK_RAW, 0);
        if (fd >= 0 || errno != EPROTONOSUPPORT) {
            miss("a raw socket of protocol 0 was not EPROTONOSUPPORT");
        }
        shut(fd);
    }
    for (type = SOCK_DGRAM; type <= SOCK_RAW; type++) {
        fd = socket(AF_PACKET, type, htons(P_ALL));
        if (fd < 0 || type_of(fd) != type) {
            miss("a packet socket did not open, or reported another type");
        }
        shut(fd);
    }
}

/** `udp4`. */
static void udp4(void)
{
    unsigned char h[8];
    int port = 0, u = udp_bound(AF_INET, &port), r = socket(AF_INET, SOCK_RAW, IPPROTO_UDP), n;

    begin("udp4");
    udp_header(h, port);
    if (u < 0 || r < 0) {
        miss("a socket did not open");
    } else if (send_two(r, AF_INET, h, 8) != 8 + BODY) {
        miss("a UDP header and payload were not sent");
    } else {
        n = take(u, 1);
        if (n != BODY || memcmp(got, body, BODY) != 0) {
            miss("the UDP socket did not read the payload");
        }
        n = take(r, 1);
        if (n != 28 + BODY || got[0] != 0x45 || got[9] != 17 || memcmp(got + 20, h, 8) != 0 ||
            memcmp(got + 28, body, BODY) != 0) {
            miss("the raw socket did not read the datagram behind its header");
        }
    }
    shut(u);
    shut(r);
}

/** `udp6`. */
static void udp6(void)
{
    unsigned char h[8];
    int port = 0, u = udp_bound(AF_INET6, &port), r = socket(AF_INET6, SOCK_RAW, IPPROTO_UDP), n;

    begin("udp6");
    udp_header(h, port);
    if (u < 0 || r < 0) {
        miss("a socket did not open");
    } else if (seti(r, IPPROTO_IPV6, OPT_IPV6_CHECKSUM, 6) != 0) {
        miss("IPV6_CHECKSUM was refused");
    } else if (send_two(r, AF_INET6, h, 8) != 8 + BODY) {
        miss("a UDP header and payload were not sent");
    } else {
        n = take(u, 1);
        if (n != BODY || memcmp(got, body, BODY) != 0) {
            miss("the UDP socket did not read the payload");
        }
        n = take(r, 1);
        if (n != 8 + BODY || memcmp(got, h, 6) != 0 || (got[6] | got[7]) == 0 ||
            memcmp(got + 8, body, BODY) != 0) {
            miss("the raw socket did not read the message with its checksum");
        }
    }
    shut(u);
    shut(r);
}

/** `checksum6`. */
static void checksum6(void)
{
    static const unsigned char bad[4] = {0x12, 0x34, 0, 0};
    int in = socket(AF_INET6, SOCK_RAW, PROTO_TEST), all = socket(AF_INET6, SOCK_RAW, PROTO_TEST);
    int icmp = socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6), u = socket(AF_INET6, SOCK_DGRAM, 0);
    int v = 0;
    socklen_t len = sizeof(v);

    begin("checksum6");
    if (seti(in, IPPROTO_IPV6, OPT_IPV6_CHECKSUM, 3) != EINVAL ||
        seti(icmp, IPPROTO_IPV6, OPT_IPV6_CHECKSUM, 2) != EINVAL ||
        seti(u, IPPROTO_IPV6, OPT_IPV6_CHECKSUM, 6) != ENOPROTOOPT) {
        miss("a wrong IPV6_CHECKSUM was not refused");
    }
    if (getsockopt(in, IPPROTO_IPV6, OPT_IPV6_CHECKSUM, &v, &len) != 0 || v != -1) {
        miss("a new socket's IPV6_CHECKSUM is not -1");
    }
    if (seti(in, IPPROTO_IPV6, OPT_IPV6_CHECKSUM, 4 + BODY) != 0 ||
        send_two(in, AF_INET6, bad, 4) != -1 || errno != EINVAL) {
        miss("a message that ends before its checksum was sent");
    }
    if (seti(in, IPPROTO_IPV6, OPT_IPV6_CHECKSUM, 2) != 0 ||
        send_two(all, AF_INET6, bad, 4) != 4 + BODY || take(all, 1) != 4 + BODY) {
        miss("a socket that checks no sum did not read the message");
    } else if (take(in, 0) != -1 || errno != EAGAIN) {
        miss("a socket that checks the sum read a message whose sum is wrong");
    }
    shut(in);
    shut(all);
    shut(icmp);
    shut(u);
}

/** `other`. */
static void other(void)
{
    int f, fd, n, skip;

    begin("other");
    for (f = 0; f < 2; f++) {
        fd = socket(f ? AF_INET6 : AF_INET, SOCK_RAW, PROTO_TEST);
        skip = f ? 0 : 20;
        if (fd < 0 || send_two(fd, f ? AF_INET6 : AF_INET, "head", 4) != 4 + BODY) {
            miss("a message of protocol 253 was not sent");
        } else {
            n = take(fd, 1);
            if (n != skip + 4 + BODY || memcmp(got + skip, "head", 4) != 0 ||
                memcmp(got + skip + 4, body, BODY) != 0) {
                miss("a message of protocol 253 was not read");
            }
        }
        shut(fd);
    }
}

/** Make the TAP `rw0` and set it up: 0, or -1. */
static int tap_make(void)
{
    struct ifreq ifr;
    int s = socket(AF_INET, SOCK_DGRAM, 0), rc = -1;

    tap = open("/dev/net/tun", O_RDWR | O_NONBLOCK);
    memset(&ifr, 0, sizeof(ifr));
    strcpy(ifr.ifr_name, "rw0");
    ifr.ifr_flags = (short)(TUN_IFF_TAP | TUN_IFF_NO_PI);
    if (tap >= 0 && s >= 0 && ioctl(tap, TUNSETIFF, &ifr) == 0 &&
        ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
        ifr.ifr_flags = (short)(ifr.ifr_flags | IFF_UP);
        rc = ioctl(s, SIOCSIFFLAGS, &ifr);
        tap_index = (int)if_nametoindex("rw0");
    }
    shut(s);
    return rc;
}

/** A packet socket of `type` bound to the EtherType `proto` on the TAP, or
 * -1. */
static int packet_bound(int type, int proto)
{
    struct sockaddr_ll sll;
    int fd = socket(AF_PACKET, type, 0);

    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_protocol = htons((unsigned short)proto);
    sll.sll_ifindex = tap_index;
    if (fd >= 0 && bind(fd, (struct sockaddr *)&sll, sizeof(sll)) != 0) {
        shut(fd);
        return -1;
    }
    return fd;
}

/** Build the header of a broadcast frame of `type` from 02:00:00:00:00:99 at
 * `h`. */
static void eth_header(unsigned char h[14], int type)
{
    memset(h, 0xff, 6);
    memset(h + 6, 0, 8);
    h[6] = 0x02;
    h[11] = 0x99;
    h[12] = (unsigned char)(type >> 8);
    h[13] = (unsigned char)type;
}

/** Write the frame of `type` around `body` into the TAP: 0, or -1. */
static int frame_in(int type)
{
    unsigned char f[14 + BODY];

    eth_header(f, type);
    memcpy(f + 14, body, BODY);
    return write(tap, f, sizeof(f)) == (ssize_t)sizeof(f) ? 0 : -1;
}

/** `frame-in`. */
static void frame_in_part(void)
{
    struct sockaddr_ll from;
    socklen_t len = sizeof(from);
    unsigned char h[14];
    int raw = packet_bound(SOCK_RAW, P_ALL), cooked = packet_bound(SOCK_DGRAM, P_TEST), n;

    begin("frame-in");
    eth_header(h, P_TEST);
    memset(&from, 0, sizeof(from));
    if (raw < 0 || cooked < 0 || frame_in(P_TEST) != 0) {
        miss("the sockets were not bound or the TAP took no frame");
    } else {
        n = (int)recvfrom(raw, got, sizeof(got), MSG_DONTWAIT, (struct sockaddr *)&from, &len);
        if (n != 14 + BODY || memcmp(got, h, 14) != 0 || memcmp(got + 14, body, BODY) != 0) {
            miss("the SOCK_RAW socket did not read the whole frame");
        } else if (from.sll_protocol != htons(P_TEST) || from.sll_ifindex != tap_index ||
                   from.sll_addr[5] != 0x99) {
            miss("the frame's address is wrong");
        }
        n = take(cooked, 0);
        if (n != BODY || memcmp(got, body, BODY) != 0) {
            miss("the SOCK_DGRAM socket did not read the payload alone");
        }
    }
    shut(raw);
    shut(cooked);
}

/** `filter`. */
static void filter(void)
{
    static const struct filter_insn insn[] = {
        {0x28, 0, 0, 12},     /* ldh [12] */
        {0x15, 0, 1, P_TEST}, /* jeq #0x88b5 */
        {0x06, 0, 0, 0xffff}, /* ret #65535 */
        {0x06, 0, 0, 0},      /* ret #0 */
    };
    struct filter_prog prog;
    int fd = packet_bound(SOCK_RAW, P_ALL);

    begin("filter");
    prog.len = sizeof(insn) / sizeof(insn[0]);
    prog.insn = insn;
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, OPT_ATTACH, &prog, sizeof(prog)) != 0) {
        miss("the filter was not attached");
    } else if (frame_in(P_OTHER) != 0 || take(fd, 0) != -1 || errno != EAGAIN) {
        miss("a frame of another type passed the filter");
    } else if (frame_in(P_TEST) != 0 || take(fd, 0) != 14 + BODY) {
        miss("a frame of the filter's type did not pass it");
    }
    shut(fd);
}

/** `frame-out`. */
static void frame_out(void)
{
    static unsigned char big[14 + 1501];
    unsigned char h[14];
    struct iovec iov[2];
    int fd = packet_bound(SOCK_RAW, P_ALL), n;

    begin("frame-out");
    eth_header(h, P_TEST);
    iov[0].iov_base = h;
    iov[0].iov_len = sizeof(h);
    iov[1].iov_base = (void *)body;
    iov[1].iov_len = BODY;
    while (read(tap, got, sizeof(got)) > 0) { /* what the stack sent itself */
    }
    if (fd < 0 || writev(fd, iov, 2) != 14 + BODY) {
        miss("a frame in two buffers was not sent");
    }
    n = (int)read(tap, got, sizeof(got));
    if (n != 14 + BODY || memcmp(got, h, 14) != 0 || memcmp(got + 14, body, BODY) != 0) {
        miss("the TAP did not carry the frame as it was given");
    }
    if (write(fd, h, 13) != -1 || errno != EINVAL) {
        miss("a frame shorter than its header was not EINVAL");
    }
    eth_header(big, P_TEST);
    if (write(fd, big, sizeof(big)) != -1 || errno != EMSGSIZE) {
        miss("a frame past the MTU was not EMSGSIZE");
    }
    shut(fd);
}

/** `one-datagram`. */
static void one_datagram(void)
{
    struct sockaddr_storage sa;
    struct iovec iov[2];
    int port = 0, u = udp_bound(AF_INET, &port), c = socket(AF_INET, SOCK_DGRAM, 0);
    int r = socket(AF_INET, SOCK_RAW, PROTO_TEST);
    socklen_t len = loop(AF_INET, port, &sa);

    begin("one-datagram");
    iov[0].iov_base = (void *)"head";
    iov[0].iov_len = 4;
    iov[1].iov_base = (void *)body;
    iov[1].iov_len = BODY;
    if (u < 0 || connect(c, (struct sockaddr *)&sa, len) != 0 || writev(c, iov, 2) != 4 + BODY ||
        take(u, 1) != 4 + BODY || memcmp(got, "head", 4) != 0 || memcmp(got + 4, body, BODY) != 0) {
        miss("writev on a UDP socket did not send one datagram");
    }
    if (writev(r, iov, 2) != -1 || errno != EDESTADDRREQ) {
        miss("writev on a raw socket with no peer was not EDESTADDRREQ");
    }
    shut(u);
    shut(c);
    shut(r);
}

int main(int argc, char **argv, char **envp)
{
    probe_args(argc, argv);
    report_begin(report_case(envp, "guest.default.rawmusl"));
    kinds();
    udp4();
    udp6();
    checksum6();
    other();
    if (tap_make() != 0) {
        printf("RAWMUSL: the TAP was not made: errno %d\n", errno);
    }
    frame_in_part();
    filter();
    frame_out();
    one_datagram();
    shut(tap);
    report_finish();
    if (failures) {
        return 1;
    }
    printf("RAWMUSL OK\n");
    return 0;
}
