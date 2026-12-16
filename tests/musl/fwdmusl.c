/**
 * fwdmusl: check that the stack forwards IPv4 and IPv6 datagrams between
 * interfaces, as a host of containers forwards between their links and its
 * own: the forwarding sysctls, the hop limit, the route a forwarded datagram
 * takes and the ICMP errors of one that cannot go on.
 *
 * Two TUNs stand for two links, and the probe plays the hosts on them: it
 * writes a datagram into one TUN, from a host on its link to a host on the
 * other's, and reads what the stack sends out of either. A write reaches
 * the stack within the call, so what it forwards or answers is queued on
 * the TUNs when the write returns. IPv6 runs first in the first network
 * namespace, where a host of containers forwards: it changes nothing there
 * until it has read forwarding 0, and at its end deletes the two routes it
 * added and puts forwarding back to 0. It runs again in a namespace of the
 * probe's own, as a container that routes forwards, 4 s later, since each
 * run draws four ICMPv6 errors and the machine's leave in a burst of six
 * and then one a second (icmp6.c). IPv4 runs in that namespace too, and
 * then the probe goes back to the first. A family's later parts are failed
 * untried when its first part did not set it up, since what they would
 * change is then not the probe's own.
 *
 * Each part is one assertion of etude's report (probe_report.h), for the
 * case ETUDE_CASE names, and a failed part does not stop the next:
 *
 * `fwd6-off`: with net.ipv6.conf.all.forwarding 0, a datagram from
 * 2001:db8:a::2 on f6a to 2001:db8:b::2 on f6b does not leave by f6b, and
 * counts in Ip6InAddrErrors.
 *
 * `fwd6-pass`: with it 1, the datagram leaves by f6b whole with its hop
 * limit one lower, and Ip6OutForwDatagrams rises by one.
 *
 * `fwd6-hoplimit`: one of hop limit 1 does not leave, and f6a carries a
 * time exceeded of code 0 from 2001:db8:a::1 that quotes it; Ip6InHdrErrors
 * rises.
 *
 * `fwd6-unreach`: one to an unreachable route's prefix hears destination
 * unreachable of code 0, no route, and one to a prohibit route's of code 1;
 * Ip6InNoRoutes rises by two.
 *
 * `fwd6-toobig`: with f6b's MTU at 1280, one of 1400 bytes hears Packet Too
 * Big with the MTU 1280, Ip6InTooBigErrors and Icmp6OutPktTooBigs rise, and
 * nothing leaves by f6b.
 *
 * `fwd6-scope`: one from fe80::2 hears destination unreachable of code 2,
 * beyond scope, and does not leave by f6b; the routes are then deleted and
 * forwarding goes back to 0.
 *
 * `fwd6-ns-off`, `fwd6-ns-pass`, `fwd6-ns-hoplimit`, `fwd6-ns-unreach`,
 * `fwd6-ns-toobig` and `fwd6-ns-scope`: the same in a network namespace of
 * the probe's own, which `fwd6-ns-off` enters, by the TUNs n6a and n6b, with
 * the namespace's own forwarding sysctl, typed routes and ICMPv6 errors. Its
 * forwarding stays 1.
 *
 * `fwd6-ns-send`: there, a UDP datagram a socket sends to 2001:db8:b::2
 * leaves by n6b from 2001:db8:b::1, and once the namespace's `lo` is up, one
 * to ::1 reaches a socket bound to ::1.
 *
 * `fwd4-off`: in the same namespace, which reads ip_forward 0, a datagram
 * from 10.81.0.2 on f4a to 10.82.0.2 on f4b does not leave by f4b, and
 * counts in InAddrErrors.
 *
 * `fwd4-sysctl`: a write of 1 to ip_forward makes conf/all, conf/default,
 * conf/f4a and conf/f4b forwarding 1 and /proc/net/snmp's Forwarding 1.
 *
 * `fwd4-pass`: the datagram leaves by f4b with its TTL one lower, its
 * header checksum made again and the rest unchanged; ForwDatagrams rises by
 * one.
 *
 * `fwd4-ttl`: one of TTL 1 does not leave, and f4a carries a time exceeded
 * of code 0 from 10.81.0.1; InHdrErrors rises.
 *
 * `fwd4-unreach`: one to 10.86.0.2, with no route, hears net unreachable
 * and counts in IpExt's InNoRoutes; one to an unreachable route's prefix
 * hears host unreachable, one to a prohibit route's communication
 * administratively prohibited, and one to a blackhole route's nothing.
 *
 * `fwd4-frag`: with f4b's MTU at 576, one of 1000 bytes with DF hears
 * fragmentation needed with the MTU 576, and the same without DF leaves by
 * f4b in two fragments of 572 and 448 bytes.
 *
 * `fwd4-iif`: a rule of `iif f4a` to table 60, whose route to 10.87.0.0/16
 * is by f4b, forwards a datagram to 10.87.0.2 from f4a by f4b.
 *
 * `fwd4-ns`: back in the first namespace, ip_forward and IPv6's
 * conf/all/forwarding still read 0 and /proc/net/snmp's Forwarding 2.
 *
 * It prints "FWDMUSL OK" and exits 0 when every part held, or prints
 * "FWDMUSL FAIL (part: detail: errno N)" for each failed part and exits 1.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

/* Linux's numbers, which musl's headers leave out. */
#define TUNSETIFF       0x400454caU
#define TUN_IFF_TUN     0x0001
#define TUN_IFF_NO_PI   0x1000
#define NETLINK_ROUTE   0
#define NLM_F_REQUEST   0x001
#define NLM_F_ACK       0x004
#define NLM_F_EXCL      0x200
#define NLM_F_CREATE    0x400
#define NLMSG_ERROR     2
#define RTM_NEWADDR     20
#define RTM_NEWROUTE    24
#define RTM_DELROUTE    25
#define RTM_NEWRULE     32
#define IFA_LOCAL       2
#define IFA_ADDRESS     1
#define RTA_DST         1
#define RTA_OIF         4
#define RTA_TABLE       15
#define FRA_IIFNAME     3
#define FRA_PRIORITY    6
#define FRA_TABLE       15
#define FR_ACT_TO_TBL   1
#define RTN_UNICAST     1
#define RTN_BLACKHOLE   6
#define RTN_UNREACHABLE 7
#define RTN_PROHIBIT    8
#define RTPROT_BOOT     3
#define RT_SCOPE_LINK   253
#define TABLE_MAIN      254
#define TABLE_IIF       60

struct nlmsghdr {
    unsigned int nlmsg_len;
    unsigned short nlmsg_type;
    unsigned short nlmsg_flags;
    unsigned int nlmsg_seq;
    unsigned int nlmsg_pid;
};

struct rtattr {
    unsigned short rta_len;
    unsigned short rta_type;
};

/* A request: its header, then up to 256 bytes of body and attributes. */
struct req {
    struct nlmsghdr h;
    unsigned char body[256];
};

static int nl;           /* the NETLINK_ROUTE socket of the namespace */
static unsigned seq = 1; /* the next request's sequence number */
static int failures;     /* the parts that failed */
static const char *part; /* the part under way */
static int part_failed;  /* whether the part under way has failed */
static int ready;        /* whether the family under way was set up */
static unsigned routes6; /* the first namespace's IPv6 routes: 1 for c, 2 for d */
static int first = -1;   /* the first network namespace's file */
static int in_own;       /* whether the probe is in a namespace of its own */
static int own6;         /* whether the IPv6 run is the one in it */

/* The name of the IPv6 part `name` of the run under way. */
#define PART6(name) (own6 ? "fwd6-ns-" name : "fwd6-" name)

/* The TUNs of the IPv6 run under way. */
#define TUN6A (own6 ? "n6a" : "f6a")
#define TUN6B (own6 ? "n6b" : "f6b")

/* A packet read from a TUN, at most this long. */
static unsigned char pkt[2048];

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
    printf("FWDMUSL FAIL (%s: %s)\n", part, why);
    report_miss(why);
    if (!part_failed) {
        failures++;
    }
    part_failed = 1;
}

/* ------------------------------------------------------------------ */
/* Netlink.                                                           */
/* ------------------------------------------------------------------ */

/** Start the request `r` of `type` with `flags` and NLM_F_REQUEST, its body
 * the `len` bytes at `fixed`. */
static void req_start(struct req *r, int type, int flags, const void *fixed, unsigned len)
{
    memset(r, 0, sizeof(*r));
    r->h.nlmsg_len = (unsigned)sizeof(r->h) + ((len + 3u) & ~3u);
    r->h.nlmsg_type = (unsigned short)type;
    r->h.nlmsg_flags = (unsigned short)(NLM_F_REQUEST | flags);
    r->h.nlmsg_seq = seq++;
    memcpy(r->body, fixed, len);
}

/** Append the attribute `type` of the `len` bytes at `v` to `r`. */
static void req_attr(struct req *r, int type, const void *v, unsigned len)
{
    unsigned char *at = (unsigned char *)r + r->h.nlmsg_len;
    struct rtattr a;

    a.rta_len = (unsigned short)(sizeof(a) + len);
    a.rta_type = (unsigned short)type;
    memcpy(at, &a, sizeof(a));
    memcpy(at + sizeof(a), v, len);
    r->h.nlmsg_len += (unsigned)((sizeof(a) + len + 3u) & ~3u);
}

/** Append the 32-bit attribute `type` of `v` to `r`. */
static void req_u32(struct req *r, int type, unsigned v)
{
    req_attr(r, type, &v, 4);
}

/** Send the change `r` with NLM_F_ACK and read its acknowledgement: 0, the
 * negative errno it gives, or -1000 for none. errno is set to the error. */
static int req_ask(struct req *r)
{
    unsigned buf[512] = {0};
    struct nlmsghdr *h = (struct nlmsghdr *)buf;
    int n, error;

    r->h.nlmsg_flags |= NLM_F_ACK;
    if (send(nl, r, r->h.nlmsg_len, 0) != (ssize_t)r->h.nlmsg_len) {
        return -1000;
    }
    n = (int)recv(nl, buf, sizeof(buf), 0);
    if (n < (int)sizeof(*h) + 4 || h->nlmsg_type != NLMSG_ERROR) {
        return -1000;
    }
    memcpy(&error, buf + 4, sizeof(error));
    errno = -error;
    return error;
}

/** Give the interface `index` of `family` the address `text`/`plen`: as
 * `req_ask`. */
static int addr_add(int family, int index, const char *text, int plen)
{
    unsigned char ifa[8] = {0};
    unsigned char a[16];
    struct req r;

    ifa[0] = (unsigned char)family;
    ifa[1] = (unsigned char)plen;
    memcpy(ifa + 4, &index, sizeof(index));
    inet_pton(family, text, a);
    req_start(&r, RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, ifa, sizeof(ifa));
    req_attr(&r, IFA_LOCAL, a, family == AF_INET6 ? 16u : 4u);
    req_attr(&r, IFA_ADDRESS, a, family == AF_INET6 ? 16u : 4u);
    return req_ask(&r);
}

/** Add, with `message` RTM_NEWROUTE, or delete, with RTM_DELROUTE, the
 * route of `type` to `dst`/`plen` in `table`, by the interface `oif` for a
 * unicast route; `dst`, in text, gives the family: as `req_ask`. */
static int route_ask(int message, int type, const char *dst, int plen, int oif, unsigned table)
{
    int family = strchr(dst, ':') != NULL ? AF_INET6 : AF_INET;
    unsigned char rtm[12] = {0};
    unsigned char a[16];
    struct req r;

    rtm[0] = (unsigned char)family;
    rtm[1] = (unsigned char)plen;
    rtm[4] = (unsigned char)table;
    rtm[5] = RTPROT_BOOT;
    rtm[6] = type == RTN_UNICAST ? RT_SCOPE_LINK : 0;
    rtm[7] = (unsigned char)type;
    inet_pton(family, dst, a);
    req_start(&r, message, message == RTM_NEWROUTE ? NLM_F_CREATE | NLM_F_EXCL : 0, rtm,
              sizeof(rtm));
    req_attr(&r, RTA_DST, a, family == AF_INET6 ? 16u : 4u);
    if (oif > 0) {
        req_u32(&r, RTA_OIF, (unsigned)oif);
    }
    req_u32(&r, RTA_TABLE, table);
    return req_ask(&r);
}

/** Add a route: `route_ask` with RTM_NEWROUTE. */
static int route_add(int type, const char *dst, int plen, int oif, unsigned table)
{
    return route_ask(RTM_NEWROUTE, type, dst, plen, oif, table);
}

/** Delete the typed route of `type` to `dst`/`plen` in the main table: as
 * `req_ask`. */
static int route_del(int type, const char *dst, int plen)
{
    return route_ask(RTM_DELROUTE, type, dst, plen, 0, TABLE_MAIN);
}

/** Add the IPv4 rule of priority 100 that sends what came in by `iif` to
 * table 60: as `req_ask`. */
static int rule_iif(const char *iif)
{
    unsigned char frh[12] = {AF_INET, 0, 0, 0, TABLE_IIF, RTPROT_BOOT, 0, FR_ACT_TO_TBL};
    struct req r;

    req_start(&r, RTM_NEWRULE, NLM_F_CREATE | NLM_F_EXCL, frh, sizeof(frh));
    req_attr(&r, FRA_IIFNAME, iif, (unsigned)strlen(iif) + 1);
    req_u32(&r, FRA_PRIORITY, 100);
    req_u32(&r, FRA_TABLE, TABLE_IIF);
    return req_ask(&r);
}

/* ------------------------------------------------------------------ */
/* Interfaces and files.                                              */
/* ------------------------------------------------------------------ */

/** Make the TUN `name` with IFF_NO_PI, its reads not blocking: the
 * descriptor, or -1. */
static int tun_open(const char *name)
{
    struct ifreq ifr;
    int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK);

    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
    ifr.ifr_flags = (short)(TUN_IFF_TUN | TUN_IFF_NO_PI);
    if (fd < 0 || ioctl(fd, TUNSETIFF, &ifr) != 0) {
        if (fd >= 0) {
            close(fd);
        }
        return -1;
    }
    return fd;
}

/** Set the interface `name` up, and its MTU to `mtu` when it is not 0: 0,
 * or -1. */
static int set_link(const char *name, int mtu)
{
    struct ifreq ifr;
    int s = socket(AF_INET, SOCK_DGRAM, 0), rc = -1;

    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
    if (s >= 0 && mtu != 0) {
        ifr.ifr_mtu = mtu;
        rc = ioctl(s, SIOCSIFMTU, &ifr);
    } else if (s >= 0 && ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
        ifr.ifr_flags = (short)(ifr.ifr_flags | IFF_UP);
        rc = ioctl(s, SIOCSIFFLAGS, &ifr);
    }
    if (s >= 0) {
        close(s);
    }
    return rc;
}

/** Read the file `path` into `text`, of `size` bytes, ended by a NUL: its
 * length, or -1. */
static int file_read(const char *path, char *text, int size)
{
    int fd = open(path, O_RDONLY), n = 0, got;

    if (fd < 0) {
        return -1;
    }
    while (n < size - 1 && (got = (int)read(fd, text + n, (size_t)(size - 1 - n))) > 0) {
        n += got;
    }
    close(fd);
    text[n] = 0;
    return n;
}

/** The number at the start of the file `path`, or -1000. */
static long file_long(const char *path)
{
    char text[64];

    return file_read(path, text, sizeof(text)) > 0 ? strtol(text, 0, 10) : -1000;
}

/** Write `text` to the file `path`: 0, or -1. */
static int file_write(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY), rc;

    if (fd < 0) {
        return -1;
    }
    rc = write(fd, text, strlen(text)) == (ssize_t)strlen(text) ? 0 : -1;
    close(fd);
    return rc;
}

/** The counter `name` of the line pair of `/proc/net/snmp` or netstat
 * `path` whose lines begin with `group`, such as "Ip:", or of snmp6, whose
 * lines are a name and a value, when `group` is NULL: its value, or
 * 0xFFFFFFFF when the file or the name is missing. */
static unsigned long counter(const char *path, const char *group, const char *name)
{
    static char text[16384];
    char *line, *values, *save, *nsave, *vsave, *n, *v;
    size_t glen = group ? strlen(group) : 0;

    if (file_read(path, text, sizeof(text)) <= 0) {
        return 0xFFFFFFFFul;
    }
    for (line = strtok_r(text, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
        if (!group) {
            n = strtok_r(line, " \t", &nsave);
            v = n ? strtok_r(0, " \t", &nsave) : 0;
            if (n && v && strcmp(n, name) == 0) {
                return strtoul(v, 0, 10);
            }
            continue;
        }
        if (strncmp(line, group, glen) != 0) {
            continue;
        }
        values = strtok_r(0, "\n", &save);
        if (!values || strncmp(values, group, glen) != 0) {
            return 0xFFFFFFFFul;
        }
        n = strtok_r(line + glen, " ", &nsave);
        v = strtok_r(values + glen, " ", &vsave);
        while (n && v) {
            if (strcmp(n, name) == 0) {
                return strtoul(v, 0, 10);
            }
            n = strtok_r(0, " ", &nsave);
            v = strtok_r(0, " ", &vsave);
        }
    }
    return 0xFFFFFFFFul;
}

/** IPv4's counter `name` of /proc/net/snmp's Ip line. */
static unsigned long snmp4(const char *name)
{
    return counter("/proc/net/snmp", "Ip:", name);
}

/** IPv6's counter `name` of /proc/net/snmp6. */
static unsigned long snmp6(const char *name)
{
    return counter("/proc/net/snmp6", 0, name);
}

/* ------------------------------------------------------------------ */
/* Datagrams.                                                         */
/* ------------------------------------------------------------------ */

/** Take every packet queued on the TUN `fd`. */
static void drain(int fd)
{
    while (read(fd, pkt, sizeof(pkt)) > 0) {
    }
}

/** Read the packets queued on the TUN `fd` until one for which `want`
 * holds with `arg`, which is then in `pkt`: its length, or -1 when none
 * is. */
static int grab(int fd, int (*want)(int, const void *), const void *arg)
{
    int n;

    while ((n = (int)read(fd, pkt, sizeof(pkt))) > 0) {
        if (want(n, arg)) {
            return n;
        }
    }
    return -1;
}

/** The ones' complement sum of the `n` bytes at `p`, folded, added to
 * `sum`. */
static unsigned fold(const unsigned char *p, int n, unsigned sum)
{
    int i;

    for (i = 0; i + 1 < n; i += 2) {
        sum += (unsigned)(p[i] << 8 | p[i + 1]);
    }
    if (n & 1) {
        sum += (unsigned)(p[n - 1] << 8);
    }
    while (sum >> 16) {
        sum = (sum & 0xffffu) + (sum >> 16);
    }
    return sum;
}

/** Build in `d` an IPv4 datagram of `len` bytes, a header and UDP with no
 * checksum, from `src` to `dst` with TTL `ttl`, DF when `df`, and the
 * identification 0x4242: its length. */
static int dgram4(unsigned char *d, int len, const char *src, const char *dst, int ttl, int df)
{
    unsigned sum;
    int i;

    memset(d, 0, (size_t)len);
    d[0] = 0x45;
    d[2] = (unsigned char)(len >> 8);
    d[3] = (unsigned char)len;
    d[4] = 0x42;
    d[5] = 0x42;
    d[6] = df ? 0x40 : 0;
    d[8] = (unsigned char)ttl;
    d[9] = IPPROTO_UDP;
    inet_pton(AF_INET, src, d + 12);
    inet_pton(AF_INET, dst, d + 16);
    sum = fold(d, 20, 0);
    d[10] = (unsigned char)(~sum >> 8);
    d[11] = (unsigned char)~sum;
    d[20] = 0x13;
    d[21] = 0x88;
    d[22] = 0x13;
    d[23] = 0x89;
    d[24] = (unsigned char)((len - 20) >> 8);
    d[25] = (unsigned char)(len - 20);
    for (i = 28; i < len; i++) {
        d[i] = (unsigned char)i;
    }
    return len;
}

/** Build in `d` an IPv6 datagram of `len` bytes, a header and UDP with no
 * checksum, from `src` to `dst` with hop limit `hlim`: its length. */
static int dgram6(unsigned char *d, int len, const char *src, const char *dst, int hlim)
{
    int i;

    memset(d, 0, (size_t)len);
    d[0] = 0x60;
    d[4] = (unsigned char)((len - 40) >> 8);
    d[5] = (unsigned char)(len - 40);
    d[6] = IPPROTO_UDP;
    d[7] = (unsigned char)hlim;
    inet_pton(AF_INET6, src, d + 8);
    inet_pton(AF_INET6, dst, d + 24);
    d[40] = 0x13;
    d[41] = 0x88;
    d[42] = 0x13;
    d[43] = 0x89;
    d[44] = (unsigned char)((len - 40) >> 8);
    d[45] = (unsigned char)(len - 40);
    for (i = 48; i < len; i++) {
        d[i] = (unsigned char)i;
    }
    return len;
}

/* What a packet read is to match: the version, the destination, and the
 * ICMP message's type and code; the type -1 asks for a datagram that is no
 * ICMP message, and -2 for any ICMP message. */
struct match {
    int version;
    unsigned char dst[16];
    int type, code;
};

/** Whether the packet of `n` bytes in `pkt` is what the struct match at
 * `arg` asks for. */
static int is(int n, const void *arg)
{
    const struct match *m = arg;

    if (m->version == 4) {
        if (n < 20 || (pkt[0] >> 4) != 4 || memcmp(pkt + 16, m->dst, 4) != 0) {
            return 0;
        }
        if (m->type == -1) {
            return pkt[9] != IPPROTO_ICMP;
        }
        return n >= 28 && pkt[9] == IPPROTO_ICMP &&
               (m->type == -2 || (pkt[20] == m->type && pkt[21] == m->code));
    }
    if (n < 40 || (pkt[0] >> 4) != 6 || memcmp(pkt + 24, m->dst, 16) != 0) {
        return 0;
    }
    if (m->type == -1) {
        return pkt[6] != IPPROTO_ICMPV6;
    }
    return n >= 48 && pkt[6] == IPPROTO_ICMPV6 &&
           (m->type == -2 || (pkt[40] == m->type && pkt[41] == m->code));
}

/** A struct match of `version` for `dst`, of the ICMP `type` and `code`,
 * of a datagram that is no ICMP message for `type` -1, or of any ICMP
 * message for -2. */
static struct match to(int version, const char *dst, int type, int code)
{
    struct match m;

    memset(&m, 0, sizeof(m));
    m.version = version;
    inet_pton(version == 4 ? AF_INET : AF_INET6, dst, m.dst);
    m.type = type;
    m.code = code;
    return m;
}

/* The TUNs of the family under way: a datagram goes in by `tun_a`, from a
 * host on its link, for a host on `tun_b`'s. */
static int tun_a = -1, tun_b = -1;

/* The datagram of the trial under way. */
static unsigned char sent[1500];

/* A trial: a datagram written into `tun_a`, and the ICMP error expected
 * back on it. */
struct trial {
    const char *src, *dst; /* the datagram's addresses */
    int len;               /* its length */
    int hops;              /* its TTL or hop limit */
    int df;                /* IPv4's DF */
    int type, code;        /* the error's; type -1 for no ICMP message at all */
    unsigned field;        /* the error's MTU: IPv6's bytes 4 to 7, IPv4's 6 and 7 */
};

/** Write the datagram of `len` bytes at `d` into `tun_a`, both TUNs
 * drained first: 0, or -1. */
static int send_in(const unsigned char *d, int len)
{
    drain(tun_a);
    drain(tun_b);
    return write(tun_a, d, (size_t)len) == (ssize_t)len ? 0 : -1;
}

/**
 * Run the trial `t` in IP `version`: write its datagram into `tun_a`, and
 * check that nothing of it leaves by `tun_b` and that `tun_a` carries the
 * ICMP error it names, with its MTU field, quoting the datagram's header,
 * or no ICMP message at all for type -1. Returns 0, the error in `pkt`, or
 * -1 after `miss`.
 */
static int trial(int version, const struct trial *t)
{
    struct match err = to(version, t->src, t->type < 0 ? -2 : t->type, t->code);
    struct match fwd = to(version, t->dst, -1, 0);
    int n = version == 4 ? dgram4(sent, t->len, t->src, t->dst, t->hops, t->df)
                         : dgram6(sent, t->len, t->src, t->dst, t->hops);
    int at = version == 4 ? 28 : 48;
    unsigned got;

    if (send_in(sent, n) != 0) {
        miss("a datagram could not be written into the first TUN");
        return -1;
    }
    if (grab(tun_b, is, &fwd) >= 0) {
        miss("a datagram that should not go on left by the second TUN");
        return -1;
    }
    if (t->type < 0) {
        if (grab(tun_a, is, &err) >= 0) {
            miss("an ICMP message came back for a datagram that should get none");
            return -1;
        }
        return 0;
    }
    if (grab(tun_a, is, &err) < at + (version == 4 ? 20 : 40)) {
        miss("no ICMP error of the type and code expected came back");
        return -1;
    }
    got = version == 4 ? (unsigned)pkt[26] << 8 | pkt[27]
                       : (unsigned)pkt[44] << 24 | (unsigned)pkt[45] << 16 |
                             (unsigned)pkt[46] << 8 | pkt[47];
    if (got != t->field || memcmp(pkt + at, sent, version == 4 ? 20u : 40u) != 0) {
        miss("the ICMP error did not carry the MTU expected or quote the datagram");
        return -1;
    }
    return 0;
}

/** Close the TUNs of the family under way. */
static void tuns_close(void)
{
    if (tun_a >= 0) {
        close(tun_a);
    }
    if (tun_b >= 0) {
        close(tun_b);
    }
    tun_a = tun_b = -1;
}

/** Make the TUNs `a` and `b`, up, with the addresses `addr_a` and `addr_b`
 * of `family` and the prefix length `plen`: 0, or -1. */
static int tuns_make(int family, const char *a, const char *b, const char *addr_a,
                     const char *addr_b, int plen)
{
    int ia, ib;

    tun_a = tun_open(a);
    tun_b = tun_open(b);
    ia = (int)if_nametoindex(a);
    ib = (int)if_nametoindex(b);
    if (tun_a < 0 || tun_b < 0 || ia <= 0 || ib <= 0 || set_link(a, 0) != 0 ||
        set_link(b, 0) != 0) {
        return -1;
    }
    return addr_add(family, ia, addr_a, plen) != 0 || addr_add(family, ib, addr_b, plen) != 0 ? -1
                                                                                              : 0;
}

/* ------------------------------------------------------------------ */
/* IPv6, in the first namespace and in one of the probe's own.        */
/* ------------------------------------------------------------------ */

#define CONF6 "/proc/sys/net/ipv6/conf/all/forwarding"

/** Begin the part `name` of the family under way: 1, or 0 once the part has
 * failed untried, when the family's first part did not set it up. */
static int begin_set(const char *name)
{
    begin(name);
    if (!ready) {
        errno = 0;
        miss("not tried, since the family's first part did not set it up");
    }
    return ready;
}

/** Enter a network namespace of the probe's own, with a NETLINK_ROUTE
 * socket of its own: 0, or -1. */
static int enter_own(void)
{
    if (unshare(CLONE_NEWNET) != 0) {
        return -1;
    }
    in_own = 1;
    nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    return nl >= 0 ? 0 : -1;
}

/** `fwd6-off`, which reads forwarding 0 and then makes the TUNs and the
 * typed routes, and so sets IPv6 up; `fwd6-ns-off` enters a namespace of
 * the probe's own first. */
static void fwd6_off(void)
{
    static const struct trial t = {"2001:db8:a::2", "2001:db8:b::2", 64, 64, 0, -1, 0, 0};
    unsigned long addr, forw;

    begin(PART6("off"));
    ready = 0;
    if (own6 && enter_own() != 0) {
        miss("the probe could not enter a network namespace of its own");
        return;
    }
    if (file_long(CONF6) != 0) {
        miss("net.ipv6.conf.all.forwarding did not start at 0");
        return;
    }
    if (tuns_make(AF_INET6, TUN6A, TUN6B, "2001:db8:a::1", "2001:db8:b::1", 64) != 0) {
        miss("the TUNs were not made with their addresses");
        return;
    }
    if (route_add(RTN_UNREACHABLE, "2001:db8:c::", 48, 0, TABLE_MAIN) != 0) {
        miss("the unreachable route to 2001:db8:c::/48 was not made");
        return;
    }
    routes6 |= own6 ? 0u : 1u;
    if (route_add(RTN_PROHIBIT, "2001:db8:d::", 48, 0, TABLE_MAIN) != 0) {
        miss("the prohibit route to 2001:db8:d::/48 was not made");
        return;
    }
    routes6 |= own6 ? 0u : 2u;
    ready = 1;
    addr = snmp6("Ip6InAddrErrors");
    forw = snmp6("Ip6OutForwDatagrams");
    if (trial(6, &t) == 0 &&
        (snmp6("Ip6InAddrErrors") <= addr || snmp6("Ip6OutForwDatagrams") != forw)) {
        miss("Ip6InAddrErrors did not count the datagram, or it was counted as forwarded");
    }
}

/** `fwd6-pass`, which turns IPv6 forwarding on. */
static void fwd6_pass(void)
{
    struct match fwd = to(6, "2001:db8:b::2", -1, 0);
    unsigned long before = snmp6("Ip6OutForwDatagrams");
    int n = dgram6(sent, 64, "2001:db8:a::2", "2001:db8:b::2", 64);

    if (!begin_set(PART6("pass"))) {
        return;
    }
    if (file_write(CONF6, "1\n") != 0 || file_long(CONF6) != 1) {
        miss("net.ipv6.conf.all.forwarding did not take 1");
    } else if (send_in(sent, n) != 0 || grab(tun_b, is, &fwd) != n) {
        miss("the datagram did not leave by the second TUN whole");
    } else if (pkt[7] != 63 || memcmp(pkt, sent, 7) != 0 ||
               memcmp(pkt + 8, sent + 8, (size_t)n - 8) != 0) {
        miss("the datagram left changed but for its hop limit, one lower");
    } else if (snmp6("Ip6OutForwDatagrams") != before + 1) {
        miss("Ip6OutForwDatagrams did not rise by one");
    }
}

/** `fwd6-hoplimit`. */
static void fwd6_hoplimit(void)
{
    static const struct trial t = {"2001:db8:a::2", "2001:db8:b::2", 64, 1, 0, 3, 0, 0};
    unsigned long before = snmp6("Ip6InHdrErrors");
    unsigned char me[16];

    if (!begin_set(PART6("hoplimit"))) {
        return;
    }
    inet_pton(AF_INET6, "2001:db8:a::1", me);
    if (trial(6, &t) != 0) {
        return;
    }
    if (memcmp(pkt + 8, me, 16) != 0) {
        miss("the time exceeded did not come from 2001:db8:a::1");
    } else if (snmp6("Ip6InHdrErrors") <= before) {
        miss("Ip6InHdrErrors did not count the datagram");
    }
}

/** `fwd6-unreach`. */
static void fwd6_unreach(void)
{
    static const struct trial c = {"2001:db8:a::2", "2001:db8:c::2", 64, 64, 0, 1, 0, 0};
    static const struct trial d = {"2001:db8:a::2", "2001:db8:d::2", 64, 64, 0, 1, 1, 0};
    unsigned long before = snmp6("Ip6InNoRoutes");

    if (!begin_set(PART6("unreach"))) {
        return;
    }
    if (trial(6, &c) == 0 && trial(6, &d) == 0 && snmp6("Ip6InNoRoutes") != before + 2) {
        miss("Ip6InNoRoutes did not rise by two");
    }
}

/** `fwd6-toobig`, which leaves the second TUN's MTU at 1280. */
static void fwd6_toobig(void)
{
    static const struct trial t = {"2001:db8:a::2", "2001:db8:b::2", 1400, 64, 0, 2, 0, 1280};
    unsigned long big = snmp6("Ip6InTooBigErrors"), told = snmp6("Icmp6OutPktTooBigs");

    if (!begin_set(PART6("toobig"))) {
        return;
    }
    if (set_link(TUN6B, 1280) != 0) {
        miss("the second TUN's MTU could not be set to 1280");
    } else if (trial(6, &t) == 0 &&
               (snmp6("Ip6InTooBigErrors") != big + 1 || snmp6("Icmp6OutPktTooBigs") != told + 1)) {
        miss("Ip6InTooBigErrors or Icmp6OutPktTooBigs did not rise by one");
    }
}

/** `fwd6-scope`. */
static void fwd6_scope(void)
{
    static const struct trial t = {"fe80::2", "2001:db8:b::2", 64, 64, 0, 1, 2, 0};

    if (begin_set(PART6("scope"))) {
        (void)trial(6, &t);
    }
}

/** Undo what IPv6's parts changed in the first namespace, as a failure of
 * the part under way: forwarding back to the 0 that `fwd6_off` read, once
 * it was set up, and each route it added deleted. */
static void fwd6_end(void)
{
    if (ready && file_write(CONF6, "0\n") != 0) {
        miss("net.ipv6.conf.all.forwarding did not go back to 0");
    }
    if ((routes6 & 1) && route_del(RTN_UNREACHABLE, "2001:db8:c::", 48) != 0) {
        miss("the unreachable route to 2001:db8:c::/48 was not deleted");
    }
    if ((routes6 & 2) && route_del(RTN_PROHIBIT, "2001:db8:d::", 48) != 0) {
        miss("the prohibit route to 2001:db8:d::/48 was not deleted");
    }
    routes6 = 0;
    ready = 0;
}

/** Check that a datagram the UDP socket `tx` sends to 2001:db8:b::2 leaves
 * by n6b from 2001:db8:b::1, and that one to ::1 reaches the UDP socket `rx`
 * bound there once the namespace's `lo` is up. */
static void send6(int tx, int rx)
{
    struct match out = to(6, "2001:db8:b::2", -1, 0);
    struct sockaddr_in6 sa;
    unsigned char me[16];
    char got[8];

    memset(&sa, 0, sizeof(sa));
    sa.sin6_family = AF_INET6;
    sa.sin6_port = htons(5001);
    inet_pton(AF_INET6, "2001:db8:b::2", &sa.sin6_addr);
    inet_pton(AF_INET6, "2001:db8:b::1", me);
    drain(tun_b);
    if (sendto(tx, "fwd6", 4, 0, (struct sockaddr *)&sa, sizeof(sa)) != 4 ||
        grab(tun_b, is, &out) != 52 || memcmp(pkt + 8, me, 16) != 0) {
        miss("a UDP datagram to 2001:db8:b::2 did not leave by n6b from 2001:db8:b::1");
        return;
    }
    sa.sin6_addr = in6addr_loopback;
    if (set_link("lo", 0) != 0 || bind(rx, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
        sendto(tx, "fwd6", 4, 0, (struct sockaddr *)&sa, sizeof(sa)) != 4 ||
        recv(rx, got, sizeof(got), MSG_DONTWAIT) != 4) {
        miss("a UDP datagram to ::1 did not reach a socket bound there once lo was up");
    }
}

/** `fwd6-ns-send`, which brings the namespace's `lo` up. */
static void fwd6_send(void)
{
    int tx, rx;

    if (!begin_set("fwd6-ns-send")) {
        return;
    }
    tx = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    rx = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (tx < 0 || rx < 0) {
        miss("the UDP sockets were not made");
    } else {
        send6(tx, rx);
    }
    if (tx >= 0) {
        close(tx);
    }
    if (rx >= 0) {
        close(rx);
    }
}

/** Run the IPv6 parts, in the first namespace for `own` 0, which they leave
 * as they found it, else in one of the probe's own, which it stays in; and
 * close their TUNs. */
static void run6(int own)
{
    own6 = own;
    fwd6_off();
    fwd6_pass();
    fwd6_hoplimit();
    fwd6_unreach();
    fwd6_toobig();
    fwd6_scope();
    if (own) {
        fwd6_send();
    } else {
        fwd6_end();
    }
    tuns_close();
}

/* ------------------------------------------------------------------ */
/* IPv4, in a namespace of its own.                                   */
/* ------------------------------------------------------------------ */

/** `fwd4-off`, which makes f4a, f4b and the typed routes first, in the
 * namespace of the probe's own that `fwd6-ns-off` entered, or in one it
 * enters itself when that could not, and so sets IPv4 up. */
static void fwd4_off(void)
{
    static const struct trial t = {"10.81.0.2", "10.82.0.2", 64, 64, 1, -1, 0, 0};
    unsigned long before;

    begin("fwd4-off");
    ready = 0;
    if (!in_own && enter_own() != 0) {
        miss("the probe could not enter a network namespace of its own");
        return;
    }
    if (tuns_make(AF_INET, "f4a", "f4b", "10.81.0.1", "10.82.0.1", 24) != 0 ||
        route_add(RTN_UNREACHABLE, "10.83.0.0", 16, 0, TABLE_MAIN) != 0 ||
        route_add(RTN_PROHIBIT, "10.84.0.0", 16, 0, TABLE_MAIN) != 0 ||
        route_add(RTN_BLACKHOLE, "10.85.0.0", 16, 0, TABLE_MAIN) != 0) {
        miss("f4a and f4b were not made with their addresses and routes");
        return;
    }
    ready = 1;
    if (file_long("/proc/sys/net/ipv4/ip_forward") != 0) {
        miss("ip_forward of a new namespace did not read 0, the first namespace's");
        return;
    }
    before = snmp4("InAddrErrors");
    if (trial(4, &t) == 0 && snmp4("InAddrErrors") <= before) {
        miss("InAddrErrors did not count the datagram");
    }
}

/** `fwd4-sysctl`, which turns IPv4 forwarding on. */
static void fwd4_sysctl(void)
{
    static const char *const files[] = {
        "/proc/sys/net/ipv4/ip_forward", "/proc/sys/net/ipv4/conf/all/forwarding",
        "/proc/sys/net/ipv4/conf/default/forwarding", "/proc/sys/net/ipv4/conf/f4a/forwarding",
        "/proc/sys/net/ipv4/conf/f4b/forwarding"};
    unsigned i;

    if (!begin_set("fwd4-sysctl")) {
        return;
    }
    if (file_write(files[0], "1\n") != 0) {
        miss("ip_forward did not take 1");
        return;
    }
    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        if (file_long(files[i]) != 1) {
            miss("ip_forward's 1 did not reach all, default, f4a and f4b");
            return;
        }
    }
    if (snmp4("Forwarding") != 1) {
        miss("/proc/net/snmp's Forwarding did not read 1");
    }
}

/** Whether the IPv4 header at `p` has a good checksum. */
static int sum_ok(const unsigned char *p)
{
    return fold(p, (p[0] & 0x0f) * 4, 0) == 0xffffu;
}

/** `fwd4-pass`. */
static void fwd4_pass(void)
{
    struct match fwd = to(4, "10.82.0.2", -1, 0);
    unsigned long before = snmp4("ForwDatagrams");
    int n = dgram4(sent, 64, "10.81.0.2", "10.82.0.2", 64, 1);

    if (!begin_set("fwd4-pass")) {
        return;
    }
    if (send_in(sent, n) != 0 || grab(tun_b, is, &fwd) != n) {
        miss("the datagram did not leave by f4b whole");
    } else if (!sum_ok(pkt) || pkt[8] != 63 || memcmp(pkt, sent, 8) != 0 || pkt[9] != sent[9] ||
               memcmp(pkt + 12, sent + 12, (size_t)n - 12) != 0) {
        miss("the datagram left changed but for its TTL, one lower, and its checksum");
    } else if (snmp4("ForwDatagrams") != before + 1) {
        miss("ForwDatagrams did not rise by one");
    }
}

/** `fwd4-ttl`. */
static void fwd4_ttl(void)
{
    static const struct trial t = {"10.81.0.2", "10.82.0.2", 64, 1, 1, 11, 0, 0};
    unsigned long before = snmp4("InHdrErrors");

    if (!begin_set("fwd4-ttl")) {
        return;
    }
    if (trial(4, &t) != 0) {
        return;
    }
    if (memcmp(pkt + 12, "\x0a\x51\x00\x01", 4) != 0) {
        miss("the time exceeded did not come from 10.81.0.1");
    } else if (snmp4("InHdrErrors") <= before) {
        miss("InHdrErrors did not count the datagram");
    }
}

/** `fwd4-unreach`. */
static void fwd4_unreach(void)
{
    static const struct trial none = {"10.81.0.2", "10.86.0.2", 64, 64, 1, 3, 0, 0};
    static const struct trial unreach = {"10.81.0.2", "10.83.0.2", 64, 64, 1, 3, 1, 0};
    static const struct trial prohibit = {"10.81.0.2", "10.84.0.2", 64, 64, 1, 3, 13, 0};
    static const struct trial blackhole = {"10.81.0.2", "10.85.0.2", 64, 64, 1, -1, 0, 0};
    unsigned long before = counter("/proc/net/netstat", "IpExt:", "InNoRoutes");

    if (!begin_set("fwd4-unreach")) {
        return;
    }
    if (trial(4, &none) == 0 &&
        counter("/proc/net/netstat", "IpExt:", "InNoRoutes") != before + 1) {
        miss("IpExt's InNoRoutes did not rise by one");
    }
    (void)trial(4, &unreach);
    (void)trial(4, &prohibit);
    (void)trial(4, &blackhole);
}

/** Write into f4a a datagram of 1000 bytes to 10.82.0.2 without DF, and
 * check that it leaves by f4b, of MTU 576, in fragments of 572 and 448
 * bytes. */
static void fwd4_fragments(void)
{
    struct match fwd = to(4, "10.82.0.2", -1, 0);
    int n = dgram4(sent, 1000, "10.81.0.2", "10.82.0.2", 64, 0);

    if (send_in(sent, n) != 0 || grab(tun_b, is, &fwd) != 572 || pkt[6] != 0x20 || pkt[7] != 0 ||
        pkt[8] != 63 || memcmp(pkt + 4, sent + 4, 2) != 0 || !sum_ok(pkt) ||
        memcmp(pkt + 20, sent + 20, 552) != 0) {
        miss("the first fragment did not leave by f4b as 572 bytes at offset 0 with MF");
    } else if (grab(tun_b, is, &fwd) != 448 || pkt[6] != 0 || pkt[7] != 69 || pkt[8] != 63 ||
               memcmp(pkt + 4, sent + 4, 2) != 0 || !sum_ok(pkt) ||
               memcmp(pkt + 20, sent + 572, 428) != 0) {
        miss("the second fragment did not leave by f4b as 448 bytes at offset 552");
    }
}

/** `fwd4-frag`, which leaves f4b's MTU at 576. */
static void fwd4_frag(void)
{
    static const struct trial t = {"10.81.0.2", "10.82.0.2", 1000, 64, 1, 3, 4, 576};
    unsigned long before = snmp4("FragFails");

    if (!begin_set("fwd4-frag")) {
        return;
    }
    if (set_link("f4b", 576) != 0) {
        miss("f4b's MTU could not be set to 576");
    } else if (trial(4, &t) == 0) {
        if (snmp4("FragFails") <= before) {
            miss("FragFails did not count the datagram");
        }
        fwd4_fragments();
    }
}

/** `fwd4-iif`. */
static void fwd4_iif(void)
{
    struct match fwd = to(4, "10.87.0.2", -1, 0);
    int n = dgram4(sent, 64, "10.81.0.2", "10.87.0.2", 64, 1);

    if (!begin_set("fwd4-iif")) {
        return;
    }
    if (route_add(RTN_UNICAST, "10.87.0.0", 16, (int)if_nametoindex("f4b"), TABLE_IIF) != 0 ||
        rule_iif("f4a") != 0) {
        miss("the rule of iif f4a and its table were not made");
    } else if (send_in(sent, n) != 0 || grab(tun_b, is, &fwd) != n || pkt[8] != 63) {
        miss("a datagram from f4a to 10.87.0.2 did not leave by f4b");
    }
}

/** `fwd4-ns`, which goes back to the first namespace. */
static void fwd4_ns(void)
{
    begin("fwd4-ns");
    if (first < 0 || setns(first, CLONE_NEWNET) != 0) {
        miss("the probe could not go back to the first namespace");
        return;
    }
    in_own = 0;
    if (file_long("/proc/sys/net/ipv4/ip_forward") != 0 || file_long(CONF6) != 0 ||
        snmp4("Forwarding") != 2) {
        miss("the first namespace's forwarding sysctls or Forwarding changed with the other's");
    }
}

int main(int argc, char **argv, char **envp)
{
    probe_args(argc, argv);
    report_begin(report_case(envp, "guest.default.fwdmusl"));
    nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    first = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
    run6(0);
    if (nl >= 0) {
        close(nl);
    }
    nl = -1;
    /* interval: the machine's ICMPv6 errors come back at one a second */
    sleep(4);
    run6(1);
    fwd4_off();
    fwd4_sysctl();
    fwd4_pass();
    fwd4_ttl();
    fwd4_unreach();
    fwd4_frag();
    fwd4_iif();
    tuns_close();
    if (nl >= 0) {
        close(nl);
    }
    fwd4_ns();
    report_finish();
    if (failures) {
        return 1;
    }
    printf("FWDMUSL OK\n");
    return 0;
}
