/**
 * vethmusl: check veth pairs as a container's host makes them through
 * NETLINK_ROUTE: one end in the first network namespace and its peer in a
 * namespace of the probe's own, their names, MTUs and station addresses,
 * the carrier, datagrams across the pair, and the removal of a pair with
 * either end or with the namespace of one.
 *
 * The probe makes namespace B with unshare(2), keeps a descriptor of it
 * and of the first, and goes between them with setns(2), with a netlink
 * socket made in each. A frame one end sends reaches the other through the
 * loopback backlog, which the return of the sending call drains, so what a
 * send causes, ARP's exchange included, is done when it returns.
 *
 * Each part is one assertion of etude's report (probe_report.h), for the
 * case ETUDE_CASE names, and a failed part does not stop the next:
 *
 * `veth-make`: a RTM_NEWLINK of kind veth makes vh0 in the first namespace,
 * with the MTU 1400 and the address 02:91:00:00:00:01 it asks for, and its
 * peer vc0 in B by the peer's IFLA_NET_NS_FD, with the address it asks for
 * and the MTU 1500; each reports the kind veth and the other's index in
 * IFLA_LINK, and neither is seen in the other's namespace.
 *
 * `veth-names`: in B, a pair with no names given is veth0 and veth1, the
 * one asked for; a name B has is EEXIST and one with a slash EINVAL; an MTU
 * of 9000 is EINVAL and a group's address EADDRNOTAVAIL; and removing veth0
 * removes veth1.
 *
 * `veth-carrier`: with vh0 up and vc0 down, vh0 is up but not running;
 * with both up, both run.
 *
 * `veth-udp`: with 10.91.0.1/24 on vh0 and 10.91.0.2/24 on vc0, a UDP
 * datagram from the first namespace reaches a socket in B from 10.91.0.1,
 * and its answer comes back.
 *
 * `veth-mtu`: with vc0's MTU at 1280, a datagram of 1400 bytes from vh0 is
 * dropped and counted in vc0's receive drops; with vh0's at 1280 too, the
 * same datagram arrives in fragments, whole.
 *
 * `veth-address`: a RTM_SETLINK with IFLA_ADDRESS gives vc0 the address
 * 02:91:00:00:00:12, which SIOCGIFHWADDR reads, and a group's address is
 * EADDRNOTAVAIL.
 *
 * `veth-del`: a RTM_DELLINK of vh0 removes it and vc0 in B.
 *
 * `veth-ns`: the pair vh1 and vc1, vc1 in B, goes when B ends.
 *
 * It prints "VETHMUSL OK" and exits 0 when every part held, or prints
 * "VETHMUSL FAIL (part: detail: errno N)" for each failed part and exits
 * 1. It removes what it made on every path, and only that: a pair of the
 * first namespace whose making failed, as EEXIST fails for a name there
 * already, is not the probe's, and the parts that would use it are failed
 * untried.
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
#define NETLINK_ROUTE  0
#define NLM_F_REQUEST  0x001
#define NLM_F_ACK      0x004
#define NLM_F_EXCL     0x200
#define NLM_F_CREATE   0x400
#define NLMSG_ERROR    2
#define RTM_NEWLINK    16
#define RTM_DELLINK    17
#define RTM_GETLINK    18
#define RTM_SETLINK    19
#define RTM_NEWADDR    20
#define IFA_LOCAL      2
#define IFA_ADDRESS    1
#define IFLA_ADDRESS   1
#define IFLA_IFNAME    3
#define IFLA_MTU       4
#define IFLA_LINK      5
#define IFLA_LINKINFO  18
#define IFLA_NET_NS_FD 28
#define IFLA_INFO_KIND 1
#define IFLA_INFO_DATA 2
#define VETH_INFO_PEER 1
#define NLA_F_NESTED   0x8000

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

/* A request: its header, then up to 512 bytes of body and attributes. */
struct req {
    struct nlmsghdr h;
    unsigned char body[512];
};

/* What RTM_GETLINK reports of an interface. */
struct link {
    int index, link;
    unsigned flags, mtu;
    unsigned char mac[6];
    char kind[16];
};

static int first = -1, other = -1; /* the namespaces' descriptors */
static int nl_first = -1, nl_other = -1;
static unsigned seq = 1; /* the next request's sequence number */
static int failures;     /* the parts that failed */
static const char *part; /* the part under way */
static int part_failed;  /* whether the part under way has failed */

/* The pairs the probe made with an end in the first namespace and has not
 * removed, by these bits of their ends there. */
#define MADE_VH0 1u
#define MADE_VH1 2u
static unsigned made;

static const unsigned char mac_h[6] = {2, 0x91, 0, 0, 0, 1};
static const unsigned char mac_c[6] = {2, 0x91, 0, 0, 0, 2};
static const unsigned char mac_c2[6] = {2, 0x91, 0, 0, 0, 0x12};
static const unsigned char mac_group[6] = {3, 0x91, 0, 0, 0, 3};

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
    printf("VETHMUSL FAIL (%s: %s)\n", part, why);
    report_miss(why);
    if (!part_failed) {
        failures++;
    }
    part_failed = 1;
}

/** Go into the namespace of the descriptor `ns`: 0, or -1. */
static int enter(int ns)
{
    return ns >= 0 && setns(ns, CLONE_NEWNET) == 0 ? 0 : -1;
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

/** Append the attribute `type` of the `len` bytes at `v` to `r`: the offset
 * of its header, for `req_end`. */
static unsigned req_attr(struct req *r, int type, const void *v, unsigned len)
{
    unsigned off = r->h.nlmsg_len;
    unsigned char *at = (unsigned char *)r + off;
    struct rtattr a;

    a.rta_len = (unsigned short)(sizeof(a) + len);
    a.rta_type = (unsigned short)type;
    memcpy(at, &a, sizeof(a));
    if (len) {
        memcpy(at + sizeof(a), v, len);
    }
    r->h.nlmsg_len += (unsigned)((sizeof(a) + len + 3u) & ~3u);
    return off;
}

/** End the nested attribute whose header is at offset `off` of `r` where
 * the request now ends. */
static void req_end(struct req *r, unsigned off)
{
    unsigned short len = (unsigned short)(r->h.nlmsg_len - off);

    memcpy((unsigned char *)r + off, &len, sizeof(len));
}

/** Send `r` on `sock` and read one answer into `buf` of `size` bytes: its
 * length, or -1. */
static int req_send(int sock, struct req *r, void *buf, int size)
{
    if (send(sock, r, r->h.nlmsg_len, 0) != (ssize_t)r->h.nlmsg_len) {
        return -1;
    }
    return (int)recv(sock, buf, (size_t)size, 0);
}

/** Send the change `r` on `sock` with NLM_F_ACK and read its
 * acknowledgement: 0, the negative errno it gives, or -1000 for none. errno
 * is set to the error. */
static int req_ask(int sock, struct req *r)
{
    unsigned buf[512] = {0};
    struct nlmsghdr *h = (struct nlmsghdr *)buf;
    int n, error;

    r->h.nlmsg_flags |= NLM_F_ACK;
    n = req_send(sock, r, buf, sizeof(buf));
    if (n < (int)sizeof(*h) + 4 || h->nlmsg_type != NLMSG_ERROR) {
        return -1000;
    }
    memcpy(&error, buf + 4, sizeof(error));
    errno = -error;
    return error;
}

/** A RTM_NEWLINK or RTM_SETLINK `type` for the interface `name`, with the
 * flags and change mask `up` and `change`: the request, for more
 * attributes. */
static void link_req(struct req *r, int type, int flags, const char *name, unsigned up,
                     unsigned change)
{
    unsigned char ifi[16] = {0};

    memcpy(ifi + 8, &up, 4);
    memcpy(ifi + 12, &change, 4);
    req_start(r, type, flags, ifi, sizeof(ifi));
    if (name) {
        req_attr(r, IFLA_IFNAME, name, (unsigned)strlen(name) + 1);
    }
}

/* One end of a veth pair asked for: its name, NULL for the kernel's
 * choice, its MTU and address, 0 and NULL for the kernel's, and the
 * descriptor of its namespace, -1 for the asker's. */
struct end {
    const char *name;
    unsigned mtu;
    const unsigned char *mac;
    int ns;
};

/** Append to `r` the attributes of the end `e`. */
static void end_attrs(struct req *r, const struct end *e)
{
    if (e->name) {
        req_attr(r, IFLA_IFNAME, e->name, (unsigned)strlen(e->name) + 1);
    }
    if (e->mtu) {
        req_attr(r, IFLA_MTU, &e->mtu, 4);
    }
    if (e->mac) {
        req_attr(r, IFLA_ADDRESS, e->mac, 6);
    }
    if (e->ns >= 0) {
        req_attr(r, IFLA_NET_NS_FD, &e->ns, 4);
    }
}

/** Ask on `sock` for the veth pair of the ends `e` and `peer`: as
 * `req_ask`. */
static int veth_add(int sock, const struct end *e, const struct end *peer)
{
    unsigned char ifi[16] = {0};
    unsigned info, data, p;
    struct req r;

    link_req(&r, RTM_NEWLINK, NLM_F_CREATE | NLM_F_EXCL, 0, 0, 0);
    end_attrs(&r, e);
    info = req_attr(&r, IFLA_LINKINFO | NLA_F_NESTED, 0, 0);
    req_attr(&r, IFLA_INFO_KIND, "veth", 5);
    data = req_attr(&r, IFLA_INFO_DATA | NLA_F_NESTED, 0, 0);
    p = req_attr(&r, VETH_INFO_PEER | NLA_F_NESTED, ifi, sizeof(ifi));
    end_attrs(&r, peer);
    req_end(&r, p);
    req_end(&r, data);
    req_end(&r, info);
    return req_ask(sock, &r);
}

/** Ask on `sock` for the pair `name` and `peer`, the peer in the namespace
 * of the descriptor `ns`, -1 for the asker's: as `req_ask`. */
static int veth_pair(int sock, const char *name, const char *peer, int ns)
{
    const struct end e = {name, 0, 0, -1}, p = {peer, 0, 0, ns};

    return veth_add(sock, &e, &p);
}

/** Remove the interface `name` of `sock`'s namespace: as `req_ask`. */
static int link_del(int sock, const char *name)
{
    struct req r;

    link_req(&r, RTM_DELLINK, 0, name, 0, 0);
    return req_ask(sock, &r);
}

/** Read the attributes of the IFLA_LINKINFO at `a`, of `len` bytes, into
 * `out`. */
static void link_info(const unsigned char *a, int len, struct link *out)
{
    struct rtattr ra;
    int at = 0;

    while (at + 4 <= len) {
        memcpy(&ra, a + at, sizeof(ra));
        if (ra.rta_len < 4 || at + ra.rta_len > len) {
            return;
        }
        if ((ra.rta_type & 0x3fff) == IFLA_INFO_KIND && ra.rta_len - 4 < (int)sizeof(out->kind)) {
            memcpy(out->kind, a + at + 4, (size_t)(ra.rta_len - 4));
        }
        at += (ra.rta_len + 3) & ~3;
    }
}

/** Ask `sock` for the interface `name` into `out`: 0, or -1 when it is not
 * there. */
static int link_get(int sock, const char *name, struct link *out)
{
    unsigned buf[1024];
    unsigned char *m = (unsigned char *)buf;
    struct req r;
    struct rtattr ra;
    int n, at;

    memset(out, 0, sizeof(*out));
    link_req(&r, RTM_GETLINK, 0, name, 0, 0);
    n = req_send(sock, &r, buf, sizeof(buf));
    if (n < 32 || ((struct nlmsghdr *)buf)->nlmsg_type != RTM_NEWLINK) {
        return -1;
    }
    memcpy(&out->index, m + 20, 4);
    memcpy(&out->flags, m + 24, 4);
    for (at = 32; at + 4 <= n; at += (ra.rta_len + 3) & ~3) {
        memcpy(&ra, m + at, sizeof(ra));
        if (ra.rta_len < 4 || at + ra.rta_len > n) {
            break;
        }
        if (ra.rta_type == IFLA_MTU) {
            memcpy(&out->mtu, m + at + 4, 4);
        } else if (ra.rta_type == IFLA_LINK) {
            memcpy(&out->link, m + at + 4, 4);
        } else if (ra.rta_type == IFLA_ADDRESS && ra.rta_len == 10) {
            memcpy(out->mac, m + at + 4, 6);
        } else if ((ra.rta_type & 0x3fff) == IFLA_LINKINFO) {
            link_info(m + at + 4, ra.rta_len - 4, out);
        }
    }
    return 0;
}

/** Give the interface `index` of `sock`'s namespace the IPv4 address
 * `text`/24: as `req_ask`. */
static int addr_add(int sock, int index, const char *text)
{
    unsigned char ifa[8] = {AF_INET, 24};
    unsigned char a[4];
    struct req r;

    memcpy(ifa + 4, &index, sizeof(index));
    inet_pton(AF_INET, text, a);
    req_start(&r, RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, ifa, sizeof(ifa));
    req_attr(&r, IFA_LOCAL, a, 4);
    req_attr(&r, IFA_ADDRESS, a, 4);
    return req_ask(sock, &r);
}

/** Set the interface `name` of `sock`'s namespace up or down: as
 * `req_ask`. */
static int link_up(int sock, const char *name, int up)
{
    struct req r;

    link_req(&r, RTM_SETLINK, 0, name, up ? IFF_UP : 0, IFF_UP);
    return req_ask(sock, &r);
}

/** Give the interface `name` of `sock`'s namespace the address `mac`: as
 * `req_ask`. */
static int link_mac(int sock, const char *name, const unsigned char *mac)
{
    struct req r;

    link_req(&r, RTM_SETLINK, 0, name, 0, 0);
    req_attr(&r, IFLA_ADDRESS, mac, 6);
    return req_ask(sock, &r);
}

/* ------------------------------------------------------------------ */
/* Interfaces and datagrams.                                          */
/* ------------------------------------------------------------------ */

/** The ioctl `request` on the interface `name` of the current namespace,
 * with `ifr` given and filled: 0, or -1. */
static int if_ioctl(unsigned long request, const char *name, struct ifreq *ifr)
{
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), rc;

    strncpy(ifr->ifr_name, name, IFNAMSIZ - 1);
    rc = s >= 0 ? ioctl(s, request, ifr) : -1;
    if (s >= 0) {
        close(s);
    }
    return rc;
}

/** Set the MTU of `name` in the current namespace: 0, or -1. */
static int set_mtu(const char *name, int mtu)
{
    struct ifreq ifr;

    memset(&ifr, 0, sizeof(ifr));
    ifr.ifr_mtu = mtu;
    return if_ioctl(SIOCSIFMTU, name, &ifr);
}

/** The receive drops /proc/net/dev counts for `name` in the current
 * namespace, or -1. */
static long rx_drops(const char *name)
{
    static char text[8192];
    unsigned long v[4];
    char *at;
    int fd = open("/proc/net/dev", O_RDONLY | O_CLOEXEC), n;

    if (fd < 0) {
        return -1;
    }
    n = (int)read(fd, text, sizeof(text) - 1);
    close(fd);
    text[n > 0 ? n : 0] = 0;
    at = strstr(text, name);
    if (!at || !(at = strchr(at, ':')) ||
        sscanf(at + 1, "%lu %lu %lu %lu", &v[0], &v[1], &v[2], &v[3]) != 4) {
        return -1;
    }
    return (long)v[3];
}

/** A UDP socket of the current namespace bound to `ip`:`port`, its reads
 * not blocking: the descriptor, or -1. */
static int udp_bound(const char *ip, int port)
{
    struct sockaddr_in a;
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    inet_pton(AF_INET, ip, &a.sin_addr);
    if (s >= 0 && bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(s);
        s = -1;
    }
    return s;
}

/** Send `len` bytes of `fill` from `s` to `ip`:`port`: 0, or -1. */
static int udp_send(int s, const char *ip, int port, int len, int fill)
{
    static unsigned char d[2000];
    struct sockaddr_in a;

    memset(d, fill, (size_t)len);
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    inet_pton(AF_INET, ip, &a.sin_addr);
    return sendto(s, d, (size_t)len, 0, (struct sockaddr *)&a, sizeof(a)) == len ? 0 : -1;
}

/** Whether `s` holds a datagram of `len` bytes of `fill` from `ip`, which
 * it takes. */
static int udp_got(int s, const char *ip, int len, int fill)
{
    static unsigned char d[2000];
    struct sockaddr_in from;
    socklen_t flen = sizeof(from);
    char text[INET_ADDRSTRLEN];
    int n = (int)recvfrom(s, d, sizeof(d), 0, (struct sockaddr *)&from, &flen), i;

    if (n != len || !inet_ntop(AF_INET, &from.sin_addr, text, sizeof(text)) ||
        strcmp(text, ip) != 0) {
        return 0;
    }
    for (i = 0; i < n && d[i] == (unsigned char)fill; i++) {
    }
    return i == n;
}

/* ------------------------------------------------------------------ */
/* The parts.                                                         */
/* ------------------------------------------------------------------ */

/** Begin the part `name`, which uses the pair vh0 and vc0: 1, or 0 once
 * the part has failed untried, when the probe did not make the pair. */
static int begin_with_pair(const char *name)
{
    begin(name);
    if (!(made & MADE_VH0)) {
        errno = 0;
        miss("not tried, since the pair vh0 and vc0 was not made");
        return 0;
    }
    return 1;
}

/** The part `veth-make`, as the head of this file says. */
static void veth_make(void)
{
    struct link h, c;
    const struct end eh = {"vh0", 1400, mac_h, -1}, ec = {"vc0", 0, mac_c, other};

    begin("veth-make");
    if (veth_add(nl_first, &eh, &ec) != 0) {
        miss("the pair vh0 and vc0 was not made");
        return;
    }
    made |= MADE_VH0;
    if (link_get(nl_first, "vh0", &h) != 0 || h.mtu != 1400 || memcmp(h.mac, mac_h, 6) != 0 ||
        strcmp(h.kind, "veth") != 0) {
        miss("vh0 is not a veth of MTU 1400 with its address");
    }
    if (link_get(nl_other, "vc0", &c) != 0 || c.mtu != 1500 || memcmp(c.mac, mac_c, 6) != 0 ||
        strcmp(c.kind, "veth") != 0) {
        miss("vc0 is not a veth of MTU 1500 with its address in B");
    } else if (h.link != c.index || c.link != h.index) {
        miss("IFLA_LINK does not name each end's peer");
    }
    if (link_get(nl_first, "vc0", &c) == 0 || link_get(nl_other, "vh0", &h) == 0) {
        miss("an end is seen in the other's namespace");
    }
}

/** The part `veth-names`. */
static void veth_names(void)
{
    const struct end big = {"vx1", 9000, 0, -1}, group = {"vx1", 0, mac_group, -1};
    const struct end vx0 = {"vx0", 0, 0, -1};
    struct link l;

    begin("veth-names");
    if (veth_pair(nl_other, 0, 0, -1) != 0) {
        miss("a pair with no names was not made");
    } else if (link_get(nl_other, "veth0", &l) != 0 || link_get(nl_other, "veth1", &l) != 0) {
        miss("the pair is not veth0 and veth1");
    }
    if (veth_pair(nl_other, "veth1", "vx0", -1) != -EEXIST) {
        miss("a name B has was not EEXIST");
    }
    if (veth_pair(nl_other, "bad/name", "vx0", -1) != -EINVAL) {
        miss("a name with a slash was not EINVAL");
    }
    if (veth_add(nl_other, &big, &vx0) != -EINVAL) {
        miss("an MTU of 9000 was not EINVAL");
    }
    if (veth_add(nl_other, &group, &vx0) != -EADDRNOTAVAIL) {
        miss("a group's address was not EADDRNOTAVAIL");
    }
    if (link_get(nl_other, "vx0", &l) == 0) {
        miss("a refused pair left its peer");
    }
    if (link_del(nl_other, "veth0") != 0) {
        miss("veth0 was not removed");
    } else if (link_get(nl_other, "veth1", &l) == 0) {
        miss("veth1 stayed after veth0 went");
    }
}

/** The part `veth-carrier`. */
static void veth_carrier(void)
{
    struct link h, c;

    if (!begin_with_pair("veth-carrier")) {
        return;
    }
    if (link_up(nl_first, "vh0", 1) != 0 || link_get(nl_first, "vh0", &h) != 0) {
        miss("vh0 did not come up");
    } else if (!(h.flags & IFF_UP) || (h.flags & IFF_RUNNING)) {
        miss("vh0 runs while vc0 is down");
    }
    if (link_up(nl_other, "vc0", 1) != 0 || link_get(nl_first, "vh0", &h) != 0 ||
        link_get(nl_other, "vc0", &c) != 0) {
        miss("vc0 did not come up");
    } else if (!(h.flags & IFF_RUNNING) || !(c.flags & IFF_RUNNING)) {
        miss("the ends do not run with both up");
    }
}

/** The part `veth-udp`. */
static void veth_udp(void)
{
    struct link h, c;
    int a = -1, b = -1;

    if (!begin_with_pair("veth-udp")) {
        return;
    }
    if (link_get(nl_first, "vh0", &h) != 0 || addr_add(nl_first, h.index, "10.91.0.1") != 0 ||
        link_get(nl_other, "vc0", &c) != 0 || addr_add(nl_other, c.index, "10.91.0.2") != 0) {
        miss("the addresses were not given");
        return;
    }
    if (enter(other) == 0) {
        b = udp_bound("10.91.0.2", 9100);
    }
    if (enter(first) == 0) {
        a = udp_bound("10.91.0.1", 9101);
    }
    if (a < 0 || b < 0) {
        miss("the sockets were not made");
    } else if (udp_send(a, "10.91.0.2", 9100, 100, 0x5a) != 0 ||
               !udp_got(b, "10.91.0.1", 100, 0x5a)) {
        miss("a datagram from the first namespace did not reach B");
    } else if (udp_send(b, "10.91.0.1", 9101, 60, 0xa5) != 0 ||
               !udp_got(a, "10.91.0.2", 60, 0xa5)) {
        miss("the answer from B did not come back");
    }
    if (a >= 0) {
        close(a);
    }
    if (b >= 0) {
        close(b);
    }
}

/** The part `veth-mtu`. */
static void veth_mtu(void)
{
    int a = -1, b = -1;
    long drops = -1;

    if (!begin_with_pair("veth-mtu")) {
        return;
    }
    if (enter(other) == 0 && set_mtu("vc0", 1280) == 0) {
        b = udp_bound("10.91.0.2", 9102);
        drops = rx_drops("vc0");
    }
    if (enter(first) == 0) {
        a = udp_bound("10.91.0.1", 9103);
    }
    if (a < 0 || b < 0 || drops < 0) {
        miss("vc0's MTU, the sockets or its drops were not had");
    } else if (udp_send(a, "10.91.0.2", 9102, 1400, 0x33) != 0 ||
               udp_got(b, "10.91.0.1", 1400, 0x33)) {
        miss("a datagram past vc0's MTU arrived");
    } else if (enter(other) != 0 || rx_drops("vc0") <= drops || enter(first) != 0) {
        miss("vc0 did not count the drop");
    } else if (set_mtu("vh0", 1280) != 0 || udp_send(a, "10.91.0.2", 9102, 1400, 0x44) != 0 ||
               !udp_got(b, "10.91.0.1", 1400, 0x44)) {
        miss("the datagram in fragments did not arrive");
    }
    if (a >= 0) {
        close(a);
    }
    if (b >= 0) {
        close(b);
    }
    enter(first);
}

/** The part `veth-address`. */
static void veth_address(void)
{
    struct ifreq ifr;

    if (!begin_with_pair("veth-address")) {
        return;
    }
    memset(&ifr, 0, sizeof(ifr));
    if (link_mac(nl_other, "vc0", mac_c2) != 0) {
        miss("vc0's address was not changed");
    } else if (enter(other) != 0 || if_ioctl(SIOCGIFHWADDR, "vc0", &ifr) != 0 ||
               memcmp(ifr.ifr_hwaddr.sa_data, mac_c2, 6) != 0) {
        miss("SIOCGIFHWADDR does not read vc0's new address");
    }
    enter(first);
    if (link_mac(nl_other, "vc0", mac_group) != -EADDRNOTAVAIL) {
        miss("a group's address was not EADDRNOTAVAIL");
    }
}

/** The part `veth-del`. */
static void veth_del(void)
{
    struct link l;

    if (!begin_with_pair("veth-del")) {
        return;
    }
    if (link_del(nl_first, "vh0") != 0) {
        miss("vh0 was not removed");
        return;
    }
    made &= ~MADE_VH0;
    if (link_get(nl_first, "vh0", &l) == 0 || link_get(nl_other, "vc0", &l) == 0) {
        miss("an end of the pair stayed");
    }
}

/** The part `veth-ns`, which ends B. */
static void veth_ns(void)
{
    struct link l;

    begin("veth-ns");
    if (veth_pair(nl_first, "vh1", "vc1", other) != 0) {
        miss("the pair vh1 and vc1 was not made");
        return;
    }
    made |= MADE_VH1;
    close(nl_other);
    nl_other = -1;
    close(other);
    other = -1;
    if (link_get(nl_first, "vh1", &l) == 0) {
        miss("vh1 stayed after B ended");
    } else {
        made &= ~MADE_VH1;
    }
}

/** Remove the ends of the first namespace that the probe made and a failed
 * part left there, and no other. */
static void tidy(void)
{
    if (made & MADE_VH0) {
        link_del(nl_first, "vh0");
    }
    if (made & MADE_VH1) {
        link_del(nl_first, "vh1");
    }
    made = 0;
}

int main(int argc, char **argv, char **envp)
{
    probe_args(argc, argv);
    report_begin(report_case(envp, "guest.default.vethmusl"));
    first = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
    nl_first = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (first >= 0 && unshare(CLONE_NEWNET) == 0) {
        other = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
        nl_other = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
        enter(first);
    }
    if (first < 0 || other < 0 || nl_first < 0 || nl_other < 0) {
        begin("veth-make");
        miss("the namespaces or their netlink sockets were not had");
    } else {
        veth_make();
        veth_names();
        veth_carrier();
        veth_udp();
        veth_mtu();
        veth_address();
        veth_del();
        veth_ns();
    }
    tidy();
    report_finish();
    if (failures) {
        return 1;
    }
    printf("VETHMUSL OK\n");
    return 0;
}
