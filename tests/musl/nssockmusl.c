/**
 * nssockmusl: check that a raw, ICMP datagram or packet socket sends and
 * receives by the interfaces of the network namespace it was made in, and
 * that the kernel's own echo goes by its caller's, as `ping` and a DHCP
 * client in a container need, and that none of them reaches another
 * namespace's interfaces.
 *
 * The probe makes a network namespace beside the first and goes from one to
 * the other with setns(2), so that it can use a socket of either from
 * either. Each has a TUN with the same addresses, 10.77.0.1/24 and
 * fd77::1/64, nsa0 in the first and nsb0 in the other, so that a datagram
 * sent in the wrong one has a route there and is seen on that TUN. The first
 * has 10.75.0.1/24 and fd75::1/64 too, which the other has not, and the other
 * a TAP, nsb1, with 10.76.0.1/24 and fd76::1/64, whose neighbours must be
 * asked for. The probe plays the hosts on them all. A write to a TUN reaches
 * the stack within the call, and what a call sends is queued on the TUN when
 * it returns.
 *
 * Each part is one assertion of etude's report (probe_report.h), for the
 * case ETUDE_CASE names, and a failed part does not stop the next:
 *
 * `nss-send`: a raw and an ICMP datagram socket of each family, of the other
 * namespace, sends an echo request by sendto, by sendmsg and once bound, and
 * an ICMP datagram socket by write, writev and send once connected. Each
 * leaves by nsb0 once, and none by nsa0.
 *
 * `nss-held`: the same with the process in the first namespace, and the first
 * namespace's sockets used from the other, whose requests leave by nsa0
 * alone.
 *
 * `nss-name`: what the first namespace alone has, the other's sockets cannot
 * name: a bind to 10.75.0.1 or fd75::1 is EADDRNOTAVAIL, a connect to a host
 * there ENETUNREACH, SO_BINDTODEVICE of nsa0 and IP_PKTINFO with its index,
 * a UDP socket's too, ENODEV, and a send by a socket bound to that index
 * fails and leaves by no TUN.
 *
 * `nss-recv`: an echo reply of each family written into one namespace's TUN
 * reaches that namespace's raw and ICMP datagram sockets once each and none
 * of the other's, though the ICMP datagram sockets of both hold the same
 * identifiers.
 *
 * `nss-near`: an echo request to 10.76.0.2 and to fd76::2 asks for the
 * neighbour on nsb1, by ARP and by a neighbour solicitation, and leaves by
 * nsb1 once the neighbour has answered.
 *
 * `nss-packet`: a packet socket of the other namespace binds to nsb1 and
 * sends by it in every way a descriptor is written, from either namespace,
 * and cannot bind to nsa0 nor send by it; one that names no interface sends
 * by nsb0, its namespace's first. A frame that comes in by one namespace's
 * interface reaches only that one's sockets, and /proc/net/packet lists only
 * the reader's.
 *
 * `nss-ping`: the operations of ping(2) are answered over the other
 * namespace's `lo`. In each namespace one of each family leaves by that one's
 * TUN alone, a reply with its identifier and sequence number written into the
 * other's TUN does not end it, and one written into its own does.
 *
 * `nss-rights`: a user with no capability opens an ICMP datagram socket, and
 * a raw or a packet one is EPERM, also in a user namespace of its own while
 * the network namespace is another's. In a network namespace its own user
 * namespace owns it opens each, and pings over that namespace's `lo`.
 *
 * It prints "NSSOCKMUSL OK" and exits 0 when every part held, or prints
 * "NSSOCKMUSL FAIL (part: detail: errno N)" for each failed part and exits
 * 1.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../pingcall.h"
#include "../probe_args.h"
#include "../probe_report.h"

/* Linux's numbers, which musl's headers leave out. */
#define TUNSETIFF     0x400454caU
#define TUN_IFF_TUN   0x0001
#define TUN_IFF_TAP   0x0002
#define TUN_IFF_NO_PI 0x1000
#define NETLINK_ROUTE 0
#define RTM_NEWADDR   20
#define NLM_F_NEW     0x605 /* REQUEST, ACK, EXCL and CREATE */
#define NLMSG_ERROR   2
#define IFA_ADDRESS   1
#define IFA_LOCAL     2
#define IFA_F_NODAD   0x02
#define ETH_P_IP      0x0800
#define ETH_P_ARP     0x0806
#define ETH_P_IPV6    0x86dd
#define ETH_P_ALL     0x0003
#define ETH_P_TEST    0x88b5 /* IEEE 802's type for local experiments */

#define FIRST 0      /* the first network namespace */
#define OTHER 1      /* the one the probe makes */
#define KINDS 4      /* the kinds of socket, below */
#define ECHO  16     /* the bytes of an echo message here, its data the tag */
#define ID    0x4e53 /* the identifier the sockets of both namespaces bind */
#define ID6   0x4e54 /* and those of IPv6, since a namespace has one set of them */

/* The data of every echo message and frame the probe makes, by which it
 * knows its own among what else an interface carries. */
static const char tag[] = "nssockms";

/* A kind of socket that sends an echo request. */
struct kind {
    const char *name;
    int family;
    int type;
    int proto;
};

static const struct kind kinds[KINDS] = {
    {"a raw IPv4 socket", AF_INET, SOCK_RAW, IPPROTO_ICMP},
    {"an ICMP datagram socket", AF_INET, SOCK_DGRAM, IPPROTO_ICMP},
    {"a raw IPv6 socket", AF_INET6, SOCK_RAW, IPPROTO_ICMPV6},
    {"an ICMPv6 datagram socket", AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6}};

/* The ways to send. Those from WAY_WRITE on need a peer, which a raw socket
 * cannot be given here. */
enum way { WAY_SENDTO, WAY_SENDMSG, WAY_BIND, WAY_WRITE, WAY_WRITEV, WAY_SEND, WAYS };

static const char *const way_names[WAYS] = {"sendto", "sendmsg", "a bind and sendto",
                                            "write",  "writev",  "send"};

/* struct sockaddr_ll, which musl keeps in a header of the kernel's. */
struct link_addr {
    unsigned short family;
    unsigned short protocol; /* in network order */
    int ifindex;
    unsigned short hatype;
    unsigned char pkttype;
    unsigned char halen;
    unsigned char addr[8];
};

static int ns_fd[2];     /* the two namespaces' files */
static int tun[2];       /* nsa0 and nsb0 */
static int tap;          /* nsb1 */
static int failures;     /* the parts that failed */
static const char *part; /* the part under way */
static int next_seq;     /* the last echo request's sequence number */

/** Fail the part under way for `what`, of `whose`, with errno. */
static void miss(const char *whose, const char *what)
{
    char why[200];

    snprintf(why, sizeof(why), "%s: %s: errno %d", whose, what, errno);
    printf("NSSOCKMUSL FAIL (%s: %s)\n", part, why);
    report_miss(why);
    failures++;
}

/** Begin the part `id`. */
static void begin(const char *id)
{
    part = id;
    report_part(id);
}

/** Go to the namespace `ns`, FIRST or OTHER. Nothing can be tested once this
 * fails, so the probe ends. */
static void enter(int ns)
{
    if (setns(ns_fd[ns], CLONE_NEWNET) != 0) {
        miss("setns", "the namespace could not be entered");
        report_finish();
        exit(1);
    }
}

/* ------------------------------------------------------------------ */
/* Interfaces.                                                        */
/* ------------------------------------------------------------------ */

/** Make the TUN or, for TUN_IFF_TAP in `mode`, the TAP `name` with
 * IFF_NO_PI, its reads not blocking, and set it up: the descriptor, or -1. */
static int tun_open(const char *name, int mode)
{
    struct ifreq ifr;
    int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    int s = socket(AF_INET, SOCK_DGRAM, 0), ok;

    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
    ifr.ifr_flags = (short)(mode | TUN_IFF_NO_PI);
    ok = fd >= 0 && s >= 0 && ioctl(fd, TUNSETIFF, &ifr) == 0;
    ifr.ifr_flags = IFF_UP;
    ok = ok && ioctl(s, SIOCSIFFLAGS, &ifr) == 0;
    if (s >= 0) {
        close(s);
    }
    if (!ok && fd >= 0) {
        close(fd);
    }
    return ok ? fd : -1;
}

/** Set `lo` of the namespace the process is in up: 0, or -1. */
static int lo_up(void)
{
    struct ifreq ifr;
    int s = socket(AF_INET, SOCK_DGRAM, 0), rc;

    memset(&ifr, 0, sizeof(ifr));
    strcpy(ifr.ifr_name, "lo");
    ifr.ifr_flags = IFF_UP;
    rc = s < 0 ? -1 : ioctl(s, SIOCSIFFLAGS, &ifr);
    if (s >= 0) {
        close(s);
    }
    return rc;
}

/** Give the interface `name` the address `text`, with a prefix of 24 bits for
 * IPv4 and 64 for IPv6, usable at once: 0, or -1. */
static int addr_add(const char *name, const char *text)
{
    struct {
        unsigned len;
        unsigned short type, flags;
        unsigned seq, pid;
        unsigned char family, plen, ifa_flags, scope;
        unsigned index;
        unsigned char attrs[40];
    } r;
    int family = strchr(text, ':') ? AF_INET6 : AF_INET, size = family == AF_INET ? 4 : 16;
    int nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE), n, i, error = -1;
    unsigned char ack[512];
    unsigned short attr[2];

    memset(&r, 0, sizeof(r));
    r.len = 24u + 2u * (4u + (unsigned)size);
    r.type = RTM_NEWADDR;
    r.flags = NLM_F_NEW;
    r.family = (unsigned char)family;
    r.plen = family == AF_INET ? 24 : 64;
    r.ifa_flags = family == AF_INET ? 0 : IFA_F_NODAD;
    r.index = if_nametoindex(name);
    for (i = 0; i < 2; i++) {
        attr[0] = (unsigned short)(4 + size);
        attr[1] = i ? IFA_ADDRESS : IFA_LOCAL;
        memcpy(r.attrs + i * (4 + size), attr, 4);
        inet_pton(family, text, r.attrs + i * (4 + size) + 4);
    }
    if (nl >= 0 && send(nl, &r, r.len, 0) == (ssize_t)r.len) {
        n = (int)recv(nl, ack, sizeof(ack), 0);
        if (n >= 20) {
            memcpy(attr, ack + 4, 2);
            memcpy(&error, ack + 16, 4);
            error = attr[0] == NLMSG_ERROR ? error : -1;
        }
    }
    if (nl >= 0) {
        close(nl);
    }
    errno = -error;
    return error == 0 ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* Packets.                                                           */
/* ------------------------------------------------------------------ */

/** The ones' complement sum of the `n` bytes at `p`, folded, added to
 * `sum`. */
static unsigned fold(const unsigned char *p, int n, unsigned sum)
{
    int i;

    for (i = 0; i < n; i++) {
        sum += (i & 1) ? p[i] : (unsigned)p[i] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xffffu) + (sum >> 16);
    }
    return sum;
}

/** Build in `m` the echo message of `type`, `id` and `seq` with the tag for
 * its data, summed as ICMP is; the sender of an ICMPv6 one sums it again. */
static void echo_make(unsigned char *m, int type, int id, int seq)
{
    unsigned sum;

    memset(m, 0, ECHO);
    m[0] = (unsigned char)type;
    m[4] = (unsigned char)(id >> 8);
    m[5] = (unsigned char)id;
    m[6] = (unsigned char)(seq >> 8);
    m[7] = (unsigned char)seq;
    memcpy(m + 8, tag, 8);
    sum = fold(m, ECHO, 0);
    m[2] = (unsigned char)(~sum >> 8);
    m[3] = (unsigned char)~sum;
}

/** Build in `d` the datagram of `family` that carries the `len` bytes at `m`,
 * ICMP or ICMPv6, from `src` to `dst`, its checksums right: its length. */
static int dgram_make(unsigned char *d, int family, const char *src, const char *dst,
                      const unsigned char *m, int len)
{
    unsigned sum;

    if (family == AF_INET) {
        memset(d, 0, 20);
        d[0] = 0x45;
        d[3] = (unsigned char)(20 + len);
        d[8] = 64;
        d[9] = IPPROTO_ICMP;
        inet_pton(AF_INET, src, d + 12);
        inet_pton(AF_INET, dst, d + 16);
        sum = fold(d, 20, 0);
        d[10] = (unsigned char)(~sum >> 8);
        d[11] = (unsigned char)~sum;
        memcpy(d + 20, m, (size_t)len);
        return 20 + len;
    }
    memset(d, 0, 40);
    d[0] = 0x60;
    d[5] = (unsigned char)len;
    d[6] = IPPROTO_ICMPV6;
    d[7] = 255;
    inet_pton(AF_INET6, src, d + 8);
    inet_pton(AF_INET6, dst, d + 24);
    memcpy(d + 40, m, (size_t)len);
    d[42] = d[43] = 0;
    sum = fold(d + 8, 32 + len, (unsigned)(len + IPPROTO_ICMPV6));
    d[42] = (unsigned char)(~sum >> 8);
    d[43] = (unsigned char)~sum;
    return 40 + len;
}

/** The echo request in the datagram of `n` bytes at `d`, from the address
 * `src` of either family unless it is NULL, or NULL for anything else. */
static const unsigned char *request_in(const unsigned char *d, int n, const char *src4,
                                       const char *src6)
{
    unsigned char a[16];

    if (n >= 28 && (d[0] >> 4) == 4 && d[9] == IPPROTO_ICMP && d[20] == 8) {
        inet_pton(AF_INET, src4, a);
        return memcmp(d + 12, a, 4) == 0 ? d + 20 : NULL;
    }
    if (n >= 48 && (d[0] >> 4) == 6 && d[6] == IPPROTO_ICMPV6 && d[40] == 128) {
        inet_pton(AF_INET6, src6, a);
        return memcmp(d + 8, a, 16) == 0 ? d + 40 : NULL;
    }
    return NULL;
}

/** Read all that is queued on the TUN `fd`: how many echo requests of the
 * probe's with the sequence number `seq` were there, or -1 when one had
 * another. */
static int requests(int fd, int seq)
{
    unsigned char d[2048];
    const unsigned char *m;
    int n, count = 0, others = 0;

    while ((n = (int)read(fd, d, sizeof(d))) > 0) {
        m = request_in(d, n, "10.77.0.1", "fd77::1");
        if (m && m + ECHO <= d + n && memcmp(m + 8, tag, 8) == 0) {
            if ((m[6] << 8 | m[7]) == seq) {
                count++;
            } else {
                others++;
            }
        }
    }
    return others ? -1 : count;
}

/** The address of `text` and `port` in `sa`: its length. */
static socklen_t addr_of(struct sockaddr_storage *sa, const char *text, int port)
{
    struct sockaddr_in *in = (struct sockaddr_in *)sa;
    struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)sa;

    memset(sa, 0, sizeof(*sa));
    if (strchr(text, ':')) {
        in6->sin6_family = AF_INET6;
        in6->sin6_port = htons((unsigned short)port);
        inet_pton(AF_INET6, text, &in6->sin6_addr);
        return sizeof(*in6);
    }
    in->sin_family = AF_INET;
    in->sin_port = htons((unsigned short)port);
    inet_pton(AF_INET, text, &in->sin_addr);
    return sizeof(*in);
}

/** A socket of `k` made in the namespace `ns`, in which the process is
 * left; its reads do not block. -1 with the part failed when there is none. */
static int open_in(const struct kind *k, int ns)
{
    int s;

    enter(ns);
    s = socket(k->family, k->type | SOCK_NONBLOCK, k->proto);
    if (s < 0) {
        miss(k->name, "it could not be made");
    }
    return s;
}

/** The `v4` text for a kind of IPv4, else `v6`. */
static const char *of(const struct kind *k, const char *v4, const char *v6)
{
    return k->family == AF_INET ? v4 : v6;
}

/* ------------------------------------------------------------------ */
/* Sends.                                                             */
/* ------------------------------------------------------------------ */

/** Send the `len` bytes at `m` on `s` to `sa` of `salen` bytes, or with none
 * to its peer, by `way`: what the call returned. */
static int send_by(int s, enum way way, const void *m, int len, struct sockaddr *sa,
                   socklen_t salen)
{
    struct iovec iov[2];
    struct msghdr msg;

    iov[0].iov_base = (void *)(size_t)m;
    iov[0].iov_len = 8;
    iov[1].iov_base = (char *)(size_t)m + 8;
    iov[1].iov_len = (size_t)len - 8;
    switch (way) {
    case WAY_SENDMSG:
        memset(&msg, 0, sizeof(msg));
        msg.msg_name = sa;
        msg.msg_namelen = salen;
        msg.msg_iov = iov;
        msg.msg_iovlen = 2;
        return (int)sendmsg(s, &msg, 0);
    case WAY_WRITE:
        return (int)write(s, m, (size_t)len);
    case WAY_WRITEV:
        return (int)writev(s, iov, 2);
    case WAY_SEND:
        return (int)send(s, m, (size_t)len, 0);
    case WAY_SENDTO:
    case WAY_BIND:
    case WAYS:
    default:
        return (int)sendto(s, m, (size_t)len, 0, sa, salen);
    }
}

/** Send an echo request on a new socket of `k`, made in the namespace `ns`,
 * from the namespace `from` and by `way`, and check that it left by the TUN
 * of `ns` once and not by the other's. */
static void send_check(const struct kind *k, enum way way, int ns, int from)
{
    struct sockaddr_storage to, me;
    socklen_t len = addr_of(&to, of(k, "10.77.0.2", "fd77::2"), 0);
    unsigned char m[ECHO];
    char what[80];
    int s = open_in(k, ns), ok = 1;

    if (s < 0) {
        return;
    }
    enter(from);
    echo_make(m, k->family == AF_INET ? 8 : 128, ID, ++next_seq);
    if (way == WAY_BIND) {
        socklen_t mine = addr_of(&me, of(k, "10.77.0.1", "fd77::1"), 0);

        ok = bind(s, (struct sockaddr *)&me, mine) == 0;
    } else if (way >= WAY_WRITE) {
        ok = connect(s, (struct sockaddr *)&to, len) == 0;
    }
    if (!ok) {
        snprintf(what, sizeof(what), "its %s failed", way == WAY_BIND ? "bind" : "connect");
        miss(k->name, what);
    } else if (send_by(s, way, m, ECHO, (struct sockaddr *)&to, len) != ECHO) {
        snprintf(what, sizeof(what), "%s failed", way_names[way]);
        miss(k->name, what);
    } else if (requests(tun[ns], next_seq) != 1) {
        snprintf(what, sizeof(what), "%s did not leave by its namespace's TUN once",
                 way_names[way]);
        miss(k->name, what);
    }
    if (requests(tun[!ns], next_seq) != 0) {
        snprintf(what, sizeof(what), "%s left by the other namespace's TUN", way_names[way]);
        miss(k->name, what);
    }
    close(s);
}

/** `send_check` for every kind of socket and every way it can send. */
static void send_all(int ns, int from)
{
    int k, way;

    for (k = 0; k < KINDS; k++) {
        for (way = 0; way < (kinds[k].type == SOCK_RAW ? WAY_WRITE : WAYS); way++) {
            send_check(&kinds[k], (enum way)way, ns, from);
        }
    }
}

/** Bind `s` to the interface named `name`, or for NULL to none, by
 * SO_BINDTODEVICE: 0, or -1. */
static int bind_device(int s, const char *name)
{
    return setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, name ? name : "",
                      name ? (socklen_t)strlen(name) + 1 : 1);
}

/** Send the ECHO bytes at `m` on the IPv4 socket `s` to 10.77.0.2, port 9 for
 * a UDP one, with IP_PKTINFO naming the interface `index`: what sendmsg
 * returned. */
static int send_by_index(int s, const unsigned char *m, int index)
{
    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(sizeof(struct in_pktinfo))];
    } control;
    struct sockaddr_storage to;
    struct in_pktinfo info;
    struct msghdr msg;
    struct iovec iov;
    struct cmsghdr *c;

    memset(&msg, 0, sizeof(msg));
    memset(&control, 0, sizeof(control));
    memset(&info, 0, sizeof(info));
    info.ipi_ifindex = index;
    iov.iov_base = (void *)(size_t)m;
    iov.iov_len = ECHO;
    msg.msg_namelen = addr_of(&to, "10.77.0.2", 9);
    msg.msg_name = &to;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = &control;
    msg.msg_controllen = sizeof(control.bytes);
    c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = IPPROTO_IP;
    c->cmsg_type = IP_PKTINFO;
    c->cmsg_len = CMSG_LEN(sizeof(info));
    memcpy(CMSG_DATA(c), &info, sizeof(info));
    return (int)sendmsg(s, &msg, 0);
}

/** `nss-name` for the IP_PKTINFO of a UDP socket of the other namespace, with
 * the indexes `names` takes. */
static void udp_names(int theirs, int ours)
{
    static const struct kind udp = {"a UDP socket", AF_INET, SOCK_DGRAM, IPPROTO_UDP};
    static const unsigned char m[ECHO];
    int s = open_in(&udp, OTHER);

    if (s < 0) {
        return;
    }
    if (send_by_index(s, m, theirs) != -1 || errno != ENODEV || send_by_index(s, m, ours) != ECHO) {
        miss(udp.name, "IP_PKTINFO was not ENODEV for nsa0 or did not send by nsb0");
    }
    close(s);
}

/** `nss-name`: a socket of the other namespace names nothing of the first's,
 * whose TUN nsa0 has the index `theirs` and nsb0 `ours`. */
static void names(int theirs, int ours)
{
    unsigned char m[ECHO];
    struct sockaddr_storage a;
    socklen_t len;
    int k, s;

    udp_names(theirs, ours);
    for (k = 0; k < KINDS; k++) {
        const struct kind *kind = &kinds[k];

        s = open_in(kind, OTHER);
        if (s < 0) {
            continue;
        }
        len = addr_of(&a, of(kind, "10.75.0.1", "fd75::1"), 0);
        if (bind(s, (struct sockaddr *)&a, len) != -1 || errno != EADDRNOTAVAIL) {
            miss(kind->name, "a bind to the first namespace's address was not EADDRNOTAVAIL");
        }
        len = addr_of(&a, of(kind, "10.75.0.2", "fd75::2"), 0);
        if (kind->type == SOCK_DGRAM &&
            (connect(s, (struct sockaddr *)&a, len) != -1 || errno != ENETUNREACH)) {
            miss(kind->name, "a connect by the first namespace's route was not ENETUNREACH");
        }
        if (bind_device(s, "nsa0") != -1 || errno != ENODEV) {
            miss(kind->name, "SO_BINDTODEVICE of the first namespace's nsa0 was not ENODEV");
        }
        enter(FIRST);
        if (bind_device(s, "nsb0") != 0 || bind_device(s, NULL) != 0) {
            miss(kind->name, "SO_BINDTODEVICE of its own nsb0 failed in the first namespace");
        }
        enter(OTHER);
        echo_make(m, kind->family == AF_INET ? 8 : 128, ID, ++next_seq);
        if (kind->family == AF_INET &&
            (send_by_index(s, m, theirs) != -1 || errno != ENODEV ||
             send_by_index(s, m, ours) != ECHO || requests(tun[OTHER], next_seq) != 1)) {
            miss(kind->name, "IP_PKTINFO was not ENODEV for nsa0 or did not send by nsb0");
        }
        len = addr_of(&a, of(kind, "10.77.0.2", "fd77::2"), 0);
        if (setsockopt(s, SOL_SOCKET, SO_BINDTOIFINDEX, &theirs, sizeof(theirs)) == 0 &&
            sendto(s, m, ECHO, 0, (struct sockaddr *)&a, len) != -1) {
            miss(kind->name, "a send by nsa0's index did not fail");
        }
        if (requests(tun[FIRST], next_seq) != 0 || requests(tun[OTHER], next_seq) != 0) {
            miss(kind->name, "a send by nsa0's index left by a TUN");
        }
        close(s);
    }
}

/* ------------------------------------------------------------------ */
/* Receives.                                                          */
/* ------------------------------------------------------------------ */

/** Read all that is queued on `s`: how many messages ended with the tag. */
static int tagged(int s)
{
    char got[2048];
    int n, count = 0;

    while ((n = (int)recv(s, got, sizeof(got), MSG_DONTWAIT)) > 0) {
        count += n >= 8 && memcmp(got + n - 8, tag, 8) == 0;
    }
    return count;
}

/** Write into the TUN `fd` an echo reply of `family` from its host .2 to its
 * address .1, of `id` and `seq`: 0, or -1. */
static int reply_write(int fd, int family, int id, int seq)
{
    unsigned char m[ECHO], d[80];
    int v4 = family == AF_INET, n;

    echo_make(m, v4 ? 0 : 129, id, seq);
    n = dgram_make(d, family, v4 ? "10.77.0.2" : "fd77::2", v4 ? "10.77.0.1" : "fd77::1", m, ECHO);
    return write(fd, d, (size_t)n) == n ? 0 : -1;
}

/** `nss-recv`. */
static void receives(void)
{
    struct sockaddr_storage me;
    int s[2][KINDS], ns, k, at, got;

    for (ns = 0; ns < 2; ns++) {
        for (k = 0; k < KINDS; k++) {
            socklen_t len =
                addr_of(&me, of(&kinds[k], "0.0.0.0", "::"), kinds[k].family == AF_INET ? ID : ID6);

            s[ns][k] = open_in(&kinds[k], ns);
            if (s[ns][k] >= 0 && kinds[k].type == SOCK_DGRAM &&
                bind(s[ns][k], (struct sockaddr *)&me, len) != 0) {
                miss(kinds[k].name, "it could not bind the identifier in both namespaces");
            }
        }
    }
    for (at = 0; at < 2; at++) {
        if (reply_write(tun[at], AF_INET, ID, 1) != 0 ||
            reply_write(tun[at], AF_INET6, ID6, 1) != 0) {
            miss("a TUN", "the replies could not be written into it");
        }
        for (ns = 0; ns < 2; ns++) {
            for (k = 0; k < KINDS; k++) {
                got = s[ns][k] >= 0 ? tagged(s[ns][k]) : 0;
                if (ns == at && got != 1) {
                    miss(kinds[k].name, "it did not take its namespace's reply once");
                } else if (ns != at && got != 0) {
                    miss(kinds[k].name, "it took the other namespace's reply");
                }
            }
        }
    }
    for (ns = 0; ns < 2; ns++) {
        for (k = 0; k < KINDS; k++) {
            if (s[ns][k] >= 0) {
                close(s[ns][k]);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Neighbours and frames, on the TAP.                                 */
/* ------------------------------------------------------------------ */

/* The station address of the host the probe plays on the TAP. */
static const unsigned char station[6] = {0x02, 0, 0, 0, 0x76, 0x02};

/** Send the TAP's machine the frame of `type` with the `len` bytes at `d`,
 * from `station` to `to`: 0, or -1. */
static int frame_write(const unsigned char *to, int type, const unsigned char *d, int len)
{
    unsigned char f[160];

    memcpy(f, to, 6);
    memcpy(f + 6, station, 6);
    f[12] = (unsigned char)(type >> 8);
    f[13] = (unsigned char)type;
    memcpy(f + 14, d, (size_t)len);
    return write(tap, f, (size_t)len + 14) == len + 14 ? 0 : -1;
}

/** Answer the frame `f` of `n` bytes as 10.76.0.2 and fd76::2 when it asks
 * for their station address, by ARP or a neighbour solicitation: 1, or 0
 * for another frame. */
static int neighbour(const unsigned char *f, int n)
{
    unsigned char a[16], d[80], m[32];

    inet_pton(AF_INET, "10.76.0.2", a);
    if (n >= 42 && f[12] == 8 && f[13] == 6 && f[21] == 1 && memcmp(f + 38, a, 4) == 0) {
        memcpy(d, f + 14, 8);
        d[7] = 2; /* a reply */
        memcpy(d + 8, station, 6);
        memcpy(d + 14, a, 4);
        memcpy(d + 18, f + 22, 10);
        return frame_write(f + 6, ETH_P_ARP, d, 28) == 0;
    }
    inet_pton(AF_INET6, "fd76::2", a);
    if (n >= 78 && f[12] == 0x86 && f[13] == 0xdd && f[20] == IPPROTO_ICMPV6 && f[54] == 135 &&
        memcmp(f + 62, a, 16) == 0) {
        memset(m, 0, sizeof(m));
        m[0] = 136;
        m[4] = 0x60; /* solicited, and an override */
        memcpy(m + 8, a, 16);
        m[24] = 2; /* the target's link-layer address, of one unit of 8 bytes */
        m[25] = 1;
        memcpy(m + 26, station, 6);
        n = dgram_make(d, AF_INET6, "fd76::2", "fd76::1", m, 32);
        return frame_write(f + 6, ETH_P_IPV6, d, n) == 0;
    }
    return 0;
}

/** `nss-near`, for the kind `k`. */
static void near_check(const struct kind *k)
{
    struct sockaddr_storage to;
    socklen_t len = addr_of(&to, of(k, "10.76.0.2", "fd76::2"), 0);
    unsigned char m[ECHO], f[2048];
    const unsigned char *r;
    int s = open_in(k, OTHER), n, asked = 0, sent = 0;

    if (s < 0) {
        return;
    }
    echo_make(m, k->family == AF_INET ? 8 : 128, ID, ++next_seq);
    if (sendto(s, m, ECHO, 0, (struct sockaddr *)&to, len) != ECHO) {
        miss(k->name, "its send to a neighbour of nsb1 failed");
    }
    while ((n = (int)read(tap, f, sizeof(f))) > 0) {
        asked += neighbour(f, n);
        r = n > 14 ? request_in(f + 14, n - 14, "10.76.0.1", "fd76::1") : NULL;
        sent += r && memcmp(f, station, 6) == 0 && memcmp(r + 8, tag, 8) == 0 &&
                (r[6] << 8 | r[7]) == next_seq;
    }
    if (asked != 1 || sent != 1) {
        miss(k->name, "nsb1 did not carry the neighbour's question and then the request");
    }
    close(s);
}

/** Read all that is queued on the TAP: how many frames were the `len` bytes
 * at `want`. */
static int frames(const unsigned char *want, int len)
{
    unsigned char f[2048];
    int n, count = 0;

    while ((n = (int)read(tap, f, sizeof(f))) > 0) {
        count += n == len && memcmp(f, want, (size_t)len) == 0;
    }
    return count;
}

/** A packet socket of `type` for the frames of `proto`, made in `ns`, in
 * which the process is left, or -1 with the part failed. */
static int packet_in(int ns, int type, int proto)
{
    int s;

    enter(ns);
    s = socket(AF_PACKET, type | SOCK_NONBLOCK, htons((unsigned short)proto));
    if (s < 0) {
        miss("a packet socket", "it could not be made");
    }
    return s;
}

/** Whether /proc/net/packet of the namespace the process is in lists the
 * socket `s`. */
static int listed(int s)
{
    char line[256], want[32];
    struct stat st;
    FILE *f = fopen("/proc/net/packet", "r");
    int found = 0;

    if (fstat(s, &st) != 0 || !f) {
        found = -1;
    }
    snprintf(want, sizeof(want), " %lu", (unsigned long)st.st_ino);
    while (found == 0 && fgets(line, sizeof(line), f)) {
        char *at = strstr(line, want);

        found = at && (at[strlen(want)] < '0' || at[strlen(want)] > '9');
    }
    if (f) {
        fclose(f);
    }
    return found;
}

/** The sends of `nss-packet`, by a socket bound to nsb1 of index `near`,
 * which cannot name nsa0 of index `theirs`. */
static void packet_sends(int near, int theirs)
{
    unsigned char f[14 + 8 + 38];
    struct link_addr at;
    socklen_t len = sizeof(at);
    int s = packet_in(OTHER, SOCK_RAW, ETH_P_TEST), way;

    if (s < 0) {
        return;
    }
    memset(&at, 0, sizeof(at));
    at.family = AF_PACKET;
    at.protocol = htons(ETH_P_TEST);
    at.ifindex = theirs;
    memset(f, 0, sizeof(f));
    memcpy(f, station, 6);
    f[12] = ETH_P_TEST >> 8;
    f[13] = ETH_P_TEST & 0xff;
    memcpy(f + 14, tag, 8);
    if (bind(s, (struct sockaddr *)&at, sizeof(at)) != -1 || errno != ENODEV) {
        miss("a packet socket", "a bind to the first namespace's nsa0 was not ENODEV");
    }
    if (sendto(s, f, sizeof(f), 0, (struct sockaddr *)&at, sizeof(at)) != -1 || errno != ENODEV) {
        miss("a packet socket", "a send by the first namespace's nsa0 was not ENODEV");
    }
    at.ifindex = near;
    if (bind(s, (struct sockaddr *)&at, sizeof(at)) != 0) {
        miss("a packet socket", "its bind to nsb1 failed");
    }
    memset(&at, 0, sizeof(at));
    if (getsockname(s, (struct sockaddr *)&at, &len) != 0 || at.ifindex != near || at.halen != 6) {
        miss("a packet socket", "getsockname did not give nsb1 and its address");
    }
    at.family = AF_PACKET;
    for (way = 0; way < 2 * WAYS; way++) {
        f[30] = (unsigned char)way;
        enter(way < WAYS ? OTHER : FIRST);
        if (way % WAYS == WAY_BIND) {
            continue;
        }
        if (send_by(s, (enum way)(way % WAYS), f, sizeof(f), (struct sockaddr *)&at, sizeof(at)) !=
                (int)sizeof(f) ||
            frames(f, sizeof(f)) != 1) {
            miss(way_names[way % WAYS], "a packet socket's frame did not leave by nsb1 once");
        }
    }
    close(s);
}

/** The rest of `nss-packet`: the send of a socket that names no interface,
 * and what the sockets of each namespace are given, nsb1's index being
 * `near`. */
static void packet_rest(int near)
{
    unsigned char m[ECHO], d[80], got[256];
    struct link_addr at;
    socklen_t len = sizeof(at);
    int s = packet_in(OTHER, SOCK_DGRAM, ETH_P_IP), all[2], ns, n;

    memset(&at, 0, sizeof(at));
    at.family = AF_PACKET;
    at.protocol = htons(ETH_P_IP);
    at.halen = 6;
    echo_make(m, 8, ID, ++next_seq);
    n = dgram_make(d, AF_INET, "10.77.0.1", "10.77.0.2", m, ECHO);
    if (s >= 0 && (sendto(s, d, (size_t)n, 0, (struct sockaddr *)&at, sizeof(at)) != n ||
                   requests(tun[OTHER], next_seq) != 1 || requests(tun[FIRST], next_seq) != 0)) {
        miss("a packet socket", "with no interface named it did not send by nsb0 alone");
    }
    at.protocol = htons(ETH_P_ALL);
    for (ns = 0; ns < 2; ns++) {
        all[ns] = packet_in(ns, SOCK_DGRAM, ETH_P_ALL);
        if (all[ns] < 0 || bind(all[ns], (struct sockaddr *)&at, sizeof(at)) != 0) {
            miss("a packet socket", "it did not bind to every interface");
        }
    }
    if (reply_write(tun[FIRST], AF_INET, ID, 1) != 0 || tagged(all[FIRST]) != 1 ||
        tagged(all[OTHER]) != 0) {
        miss("a frame by nsa0", "it did not reach the first namespace's packet socket alone");
    }
    memset(d, 0, sizeof(d));
    memcpy(d, tag, 8);
    if (frame_write((const unsigned char *)"\xff\xff\xff\xff\xff\xff", ETH_P_TEST, d, 46) != 0 ||
        recvfrom(all[OTHER], got, sizeof(got), 0, (struct sockaddr *)&at, &len) != 46 ||
        memcmp(got, tag, 8) != 0 || at.ifindex != near || memcmp(at.addr, station, 6) != 0) {
        miss("a frame by nsb1", "it did not reach the other namespace's packet socket");
    }
    if (recv(all[FIRST], got, sizeof(got), 0) > 0 && memcmp(got, tag, 8) == 0) {
        miss("a frame by nsb1", "it reached the first namespace's packet socket");
    }
    for (ns = 0; ns < 2; ns++) {
        enter(ns);
        if (listed(all[ns]) != 1 || listed(all[!ns]) != 0) {
            miss("/proc/net/packet", "it did not list the reader's namespace's sockets alone");
        }
    }
    for (ns = 0; ns < 2; ns++) {
        if (all[ns] >= 0) {
            close(all[ns]);
        }
    }
    if (s >= 0) {
        close(s);
    }
}

/* ------------------------------------------------------------------ */
/* The kernel's own echo.                                             */
/* ------------------------------------------------------------------ */

/** The operation `op` of ping(2) to the host .2 of the TUNs, or with `own` to
 * the machine itself: what it returned. */
static long ping(int op, int own)
{
    static struct in6_addr to6;
    unsigned long args[4] = {0, 8, 64, 64};

    if (op == SC_PING6) {
        inet_pton(AF_INET6, own ? "::1" : "fd77::2", &to6);
        args[0] = (unsigned long)&to6;
        args[1] = 0;
        args[2] = 8;
    } else {
        args[0] = own ? 0x7f000001ul : 0x0a4d0002ul;
    }
    return syscall(SYS_PINGCALL, op, args);
}

/** Wait for an echo request on the TUN of `ns` whose sequence number is
 * `seq`, or for the end of the ping, which `end` tells: the request's
 * identifier, or -1 when the ping ended first. */
static int ping_request(int ns, int end, int seq)
{
    unsigned char d[2048];
    const unsigned char *m;
    struct pollfd p[2];
    int n;

    p[0].fd = tun[ns];
    p[1].fd = end;
    p[0].events = p[1].events = POLLIN;
    while (poll(p, 2, -1) > 0) {
        while ((n = (int)read(tun[ns], d, sizeof(d))) > 0) {
            m = request_in(d, n, "10.77.0.1", "fd77::1");
            if (m && (m[6] << 8 | m[7]) == seq) {
                return m[4] << 8 | m[5];
            }
        }
        if (p[1].revents) {
            break;
        }
    }
    return -1;
}

/** Read all that is queued on the TUN `fd`: how many echo requests with the
 * identifier `id` were there. The data of a ping's is the kernel's, so that
 * `requests` passes over them. */
static int pinged(int fd, int id)
{
    unsigned char d[2048];
    const unsigned char *m;
    int n, count = 0;

    while ((n = (int)read(fd, d, sizeof(d))) > 0) {
        m = request_in(d, n, "10.77.0.1", "fd77::1");
        count += m && (m[4] << 8 | m[5]) == id;
    }
    return count;
}

/** Ping by `op` from the namespace `ns` in a child, answer its first request
 * in the other namespace, which ends nothing, and its second in its own. */
static void ping_check(int op, int ns)
{
    const char *whose = ns == FIRST ? "a ping of the first namespace" : "a ping of the other";
    int family = op == SC_PING6 ? AF_INET6 : AF_INET, end[2], pid, id;
    long rc = -1;

    enter(ns);
    if (pipe(end) != 0 || (pid = fork()) < 0) {
        miss(whose, "no child to make it");
        return;
    }
    if (pid == 0) {
        rc = ping(op, 0);
        rc = rc < 0 ? -(long)errno : rc;
        _exit(write(end[1], &rc, sizeof(rc)) != (ssize_t)sizeof(rc));
    }
    close(end[1]);
    id = ping_request(ns, end[0], 0);
    if (id < 0) {
        miss(whose, "its request did not leave by its namespace's TUN");
    } else {
        reply_write(tun[!ns], family, id, 0);
        if (ping_request(ns, end[0], 1) != id) {
            miss(whose, "a reply in the other namespace ended it");
        } else {
            reply_write(tun[ns], family, id, 1);
        }
    }
    if (read(end[0], &rc, sizeof(rc)) != (ssize_t)sizeof(rc) || rc < 0) {
        errno = (int)-rc;
        miss(whose, "it was not answered");
    }
    close(end[0]);
    waitpid(pid, NULL, 0);
    if (id >= 0 && pinged(tun[!ns], id) != 0) {
        miss(whose, "a request left by the other namespace's TUN");
    }
}

/** `nss-ping`. */
static void pings(void)
{
    static const int ops[] = {SC_PING, SC_PING_DATA, SC_PING6};
    unsigned i;
    int ns;

    enter(OTHER);
    for (i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        if (ping(ops[i], 1) < 0) {
            miss("ping(2)", "an operation was not answered over the other namespace's lo");
        }
    }
    for (ns = 0; ns < 2; ns++) {
        ping_check(ns == FIRST ? SC_PING_DATA : SC_PING, ns);
        ping_check(SC_PING6, ns);
    }
}

/* ------------------------------------------------------------------ */
/* Rights.                                                            */
/* ------------------------------------------------------------------ */

/** Open a socket of each kind and a packet one: whether each opens that a
 * process may open, with `raw` all of them and without it the ICMP datagram
 * ones alone, the others being EPERM. */
static int opens(int raw)
{
    int k, s, may, ok = 1;

    for (k = 0; k <= KINDS; k++) {
        s = k < KINDS ? socket(kinds[k].family, kinds[k].type, kinds[k].proto)
                      : socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_IP));
        may = raw || (k < KINDS && kinds[k].type == SOCK_DGRAM);
        ok &= may ? s >= 0 : s < 0 && errno == EPERM;
        if (s >= 0) {
            close(s);
        }
    }
    return ok;
}

/** Whether a user, who owns the namespace the process is in, brings its `lo`
 * up, pings over it, and binds a raw socket to it and lets it go. */
static int own_lo(void)
{
    int s, ok = lo_up() == 0 && ping(SC_PING, 1) >= 0 && ping(SC_PING6, 1) >= 0;

    s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    ok = ok && s >= 0 && bind_device(s, "lo") == 0 && bind_device(s, NULL) == 0;
    if (s >= 0) {
        close(s);
    }
    return ok;
}

/** `nss-rights`, by children that are an ordinary user in the other
 * namespace, whose exit status tells what did not hold. */
static void rights(void)
{
    static const char *const what[] = {
        "a child could not be made, or not made a user",
        "with no capability it opened a raw or packet socket, or no ICMP datagram one",
        "a user namespace of its own let it open them in another's network namespace",
        "it had no network namespace of its own, or could not open them there",
        "it could not ping over, or bind to, its own namespace's lo"};
    int step, status, pid;

    enter(OTHER);
    for (step = 0; step < 3; step++) {
        pid = fork();
        if (pid == 0) {
            if (setgid(1000) != 0 || setuid(1000) != 0) {
                _exit(1);
            }
            if (step == 0) {
                _exit(opens(0) ? 0 : 2);
            }
            if (step == 1) {
                _exit(unshare(CLONE_NEWUSER) == 0 && opens(0) ? 0 : 3);
            }
            if (unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0 || !opens(1)) {
                _exit(4);
            }
            _exit(own_lo() ? 0 : 5);
        }
        status = 1 << 8;
        if (pid > 0) {
            waitpid(pid, &status, 0);
        }
        errno = 0;
        if (status != 0) {
            miss("a user", WIFEXITED(status) && WEXITSTATUS(status) <= 5
                               ? what[WEXITSTATUS(status) - 1]
                               : "its process did not end well");
        }
    }
}

/** Make the other namespace and the interfaces of both: 0, or -1. */
static int set_up(void)
{
    ns_fd[FIRST] = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
    tun[FIRST] = tun_open("nsa0", TUN_IFF_TUN);
    if (ns_fd[FIRST] < 0 || tun[FIRST] < 0 || addr_add("nsa0", "10.77.0.1") != 0 ||
        addr_add("nsa0", "fd77::1") != 0 || addr_add("nsa0", "10.75.0.1") != 0 ||
        addr_add("nsa0", "fd75::1") != 0 || unshare(CLONE_NEWNET) != 0) {
        return -1;
    }
    ns_fd[OTHER] = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
    tun[OTHER] = tun_open("nsb0", TUN_IFF_TUN);
    tap = tun_open("nsb1", TUN_IFF_TAP);
    return ns_fd[OTHER] < 0 || tun[OTHER] < 0 || tap < 0 || lo_up() != 0 ||
                   addr_add("nsb0", "10.77.0.1") != 0 || addr_add("nsb0", "fd77::1") != 0 ||
                   addr_add("nsb1", "10.76.0.1") != 0 || addr_add("nsb1", "fd76::1") != 0
               ? -1
               : 0;
}

int main(int argc, char **argv, char **envp)
{
    int theirs, ours, near, k;

    probe_args(argc, argv);
    report_begin(report_case(envp, "guest.default.nssockmusl"));
    begin("nss-send");
    if (set_up() != 0) {
        miss("setup", "a namespace, a TUN, the TAP or an address could not be made");
        report_finish();
        return 1;
    }
    ours = (int)if_nametoindex("nsb0");
    near = (int)if_nametoindex("nsb1");
    enter(FIRST);
    theirs = (int)if_nametoindex("nsa0");
    send_all(OTHER, OTHER);
    begin("nss-held");
    send_all(OTHER, FIRST);
    send_all(FIRST, OTHER);
    begin("nss-name");
    names(theirs, ours);
    begin("nss-recv");
    receives();
    begin("nss-near");
    for (k = 0; k < KINDS; k += 3) {
        near_check(&kinds[k]);
    }
    begin("nss-packet");
    packet_sends(near, theirs);
    packet_rest(near);
    begin("nss-ping");
    pings();
    begin("nss-rights");
    rights();
    report_finish();
    if (failures) {
        return 1;
    }
    printf("NSSOCKMUSL OK\n");
    return 0;
}
