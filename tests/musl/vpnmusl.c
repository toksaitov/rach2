/**
 * vpnmusl: check what a VPN daemon such as Tailscale asks of the network
 * stack: interfaces of Linux's names, as many as it makes, renamed while
 * down; a TUN with the virtio header, whose writes the kernel completes and
 * cuts into segments, as wireguard-go writes them; and routing rules that
 * send unmarked traffic through table 52 and the daemon's own marked
 * traffic past it.
 *
 * Each part is one assertion of etude's report (probe_report.h), for the
 * case ETUDE_CASE names, and a failed part does not stop the next:
 *
 * `name-long`: TUNSETIFF makes vpnmusl-abcdefg, of 15 bytes, which
 * if_nametoindex, SIOCGIFNAME, the link dump, /proc/net/dev and
 * /sys/class/net give back whole.
 *
 * `rename-ioctl`: SIOCSIFNAME renames it while it is down, and is EBUSY
 * while it is up. `rename-netlink`: RTM_NEWLINK with IFLA_IFNAME renames it
 * back, and its close removes it.
 *
 * `many-interfaces`: twenty TUNs at once, each with its own index, all gone
 * at their close.
 *
 * `vnet-iff`: TUNSETIFF makes tailscale0 with IFF_VNET_HDR, which TUNGETIFF
 * gives back, with a header of 10 bytes. `vnet-offload`: TUNSETOFFLOAD
 * takes TUN_F_CSUM, TUN_F_TSO4 and TUN_F_TSO6 and refuses TUN_F_USO4 and
 * TUN_F_USO6, after which wireguard-go sends UDP whole. `vnet-read`: a UDP
 * datagram routed to the TUN's peer is read behind a header of zeros.
 * `vnet-csum`: a UDP datagram written with NEEDS_CSUM and its pseudo-header's
 * sum reaches a socket, and one with a wrong checksum and no NEEDS_CSUM
 * does not. `vnet-gso`: a TCP connection made through the TUN takes 3000
 * bytes written as one TCPV4 GSO packet of segments of 1000, by a writev of
 * the header and the packet, as wireguard-go writes them, and a raw socket
 * sees them come as three segments of 1000 bytes, each with its own length,
 * sequence number and checksums, and PSH on the last alone.
 *
 * `rule-add`: Tailscale's IPv4 rules, 5210, 5230 and 5250 for its mark
 * 0x80000 under the mask 0xff0000 and 5270 to table 52, are added with
 * NLM_F_EXCL, as vishvananda/netlink sends them. `rule-excl`: 5270 added
 * again with NLM_F_EXCL is EEXIST.
 * `rule-dump`: `ip rule` lists them between Linux's three, with their
 * marks, masks, tables and actions. `table-route`: a route to 192.0.2.0/24
 * through the TUN and a throw route to 192.0.2.128/25 go in table 52, where
 * the route dump shows them. `lookup-unmarked`: `ip route get` of
 * 192.0.2.77 takes the TUN in table 52. `lookup-marked`: with the mark
 * 0x80000, or 0x80042 under the mask, it takes the main table's default
 * route, and with 0x40000 the TUN. `lookup-throw`: 192.0.2.200 falls
 * through table 52's throw route to the main table. `lookup-unreachable`: a
 * rule that makes the mark 0x1234 unreachable answers ENETUNREACH for it
 * alone. `rule-notify`: a socket of RTMGRP_IPV4_RULE hears a rule's
 * deletion, as Tailscale's monitor listens. `rule-del`: the rules and
 * routes go, so that the route dump shows none in table 52, a second
 * deletion is ENOENT, and `ip rule` lists Linux's three again. `rule6`: with
 * the IPv6 rules, unmarked fd7a:115c:a1e0::1 takes the TUN in table 52, and
 * marked takes what the main table gave before the rules, or the
 * unreachable rule when it has nothing; then the route goes the same way.
 *
 * The rule parts take the main table's default route, which QEMU's user
 * network gives, as the physical route. A part that an earlier failure
 * keeps from running fails with the reason.
 *
 * It prints "VPNMUSL OK" and exits 0 when every part held, or prints
 * "VPNMUSL FAIL (part: detail: errno N)" for each failed part and exits 1.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

/* Linux's ABI, which the musl build has no uapi headers for:
 * <linux/if_tun.h>, <linux/virtio_net.h>, <linux/netlink.h>,
 * <linux/rtnetlink.h> and <linux/fib_rules.h>, the parts used here. */
#define TUNSETIFF          0x400454caU
#define TUNSETOFFLOAD      0x400454d0U
#define TUNGETIFF          0x800454d2U
#define TUNGETVNETHDRSZ    0x800454d7U
#define TUN_IFF_TUN        0x0001
#define TUN_IFF_NO_PI      0x1000
#define TUN_IFF_VNET_HDR   0x4000
#define TUN_F_CSUM         0x01
#define TUN_F_TSO4         0x02
#define TUN_F_TSO6         0x04
#define TUN_F_USO4         0x20
#define TUN_F_USO6         0x40
#define VNET_F_NEEDS_CSUM  1
#define VNET_GSO_TCPV4     1
#define NETLINK_ROUTE      0
#define NLM_F_REQUEST      0x001
#define NLM_F_ACK          0x004
#define NLM_F_REPLACE      0x100
#define NLM_F_EXCL         0x200
#define NLM_F_CREATE       0x400
#define NLM_F_DUMP         0x300
#define NLMSG_ERROR        2
#define NLMSG_DONE         3
#define RTM_NEWLINK        16
#define RTM_GETLINK        18
#define RTM_NEWADDR        20
#define RTM_NEWROUTE       24
#define RTM_DELROUTE       25
#define RTM_GETROUTE       26
#define RTM_NEWRULE        32
#define RTM_DELRULE        33
#define RTM_GETRULE        34
#define RTMGRP_IPV4_RULE   0x80
#define IFLA_IFNAME        3
#define IFA_ADDRESS        1
#define IFA_LOCAL          2
#define RTA_DST            1
#define RTA_OIF            4
#define RTA_TABLE          15
#define RTA_MARK           16
#define FRA_PRIORITY       6
#define FRA_FWMARK         10
#define FRA_TABLE          15
#define FRA_FWMASK         16
#define FR_ACT_TO_TBL      1
#define FR_ACT_UNREACHABLE 7
#define RTN_UNICAST        1
#define RTN_THROW          9
#define RTPROT_BOOT        3
#define TABLE_TS           52
#define TABLE_DEFAULT      253
#define TABLE_MAIN         254
#define TABLE_LOCAL        255
#define TS_MARK            0x80000u
#define TS_MASK            0xff0000u

struct sockaddr_nl {
    unsigned short nl_family;
    unsigned short nl_pad;
    unsigned int nl_pid;
    unsigned int nl_groups;
};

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

/* A rule as the dump gives it, the parts this probe reads. */
struct rule {
    unsigned priority, table, mark, mask;
    int action;
};

/* A route as `ip route get` or the dump gives it, the parts this probe
 * reads. */
struct route {
    int type, oif, dst_len;
    unsigned table;
    unsigned char dst[16];
};

static int nl;           /* the NETLINK_ROUTE socket */
static unsigned seq = 1; /* the next request's sequence number */
static int failures;     /* the parts that failed */
static const char *part; /* the part under way */
static int tun = -1;     /* tailscale0's descriptor, from vnet-iff on */
static int tun_index;    /* and its index */
static int phys_index;   /* the interface of the main table's default route */

/** Fail the part under way for `what`, with errno, once. */
static void miss(const char *what)
{
    char why[200];

    snprintf(why, sizeof(why), "%s: errno %d", what, errno);
    printf("VPNMUSL FAIL (%s: %s)\n", part, why);
    report_miss(why);
    failures++;
}

/** Begin the part `id`. */
static void begin(const char *id)
{
    part = id;
    report_part(id);
}

/* The parts after `vnet-iff`, which need its TUN, and the rule parts, which
 * also need the main table's default route. */
static const char *const vnet_parts[] = {"vnet-offload", "vnet-read", "vnet-csum", "vnet-gso"};
static const char *const rule_parts[] = {
    "rule-add",        "rule-excl",     "rule-dump",    "table-route",
    "lookup-unmarked", "lookup-marked", "lookup-throw", "lookup-unreachable",
    "rule-notify",     "rule-del",      "rule6"};

/** Fail each of the `n` parts `ids`, which `why` keeps from running. */
static void not_reached(const char *const *ids, int n, const char *why)
{
    int i;

    for (i = 0; i < n; i++) {
        begin(ids[i]);
        report_miss(why);
    }
}

#define NOT_REACHED(ids, why) not_reached(ids, (int)(sizeof(ids) / sizeof(ids[0])), why)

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

/** Append the attribute `type` of the `len` bytes at `data` to `r`. */
static void req_attr(struct req *r, int type, const void *data, unsigned len)
{
    unsigned char *at = (unsigned char *)r + r->h.nlmsg_len;
    struct rtattr a;

    a.rta_len = (unsigned short)(sizeof(a) + len);
    a.rta_type = (unsigned short)type;
    memcpy(at, &a, sizeof(a));
    memcpy(at + sizeof(a), data, len);
    r->h.nlmsg_len += (unsigned)((sizeof(a) + len + 3u) & ~3u);
}

/** Append the 32-bit attribute `type` of `v` to `r`. */
static void req_u32(struct req *r, int type, unsigned v)
{
    req_attr(r, type, &v, 4);
}

/** Send `r` and read its one answer into `buf` of `size` bytes: the answer's
 * length, or -1. */
static int req_answer(struct req *r, void *buf, int size)
{
    if (send(nl, r, r->h.nlmsg_len, 0) != (ssize_t)r->h.nlmsg_len) {
        return -1;
    }
    return (int)recv(nl, buf, (size_t)size, 0);
}

/** Send the change `r` with NLM_F_ACK and read its acknowledgement: 0, the
 * negative errno it gives, or -1000 for none. errno is set to the error. */
static int req_ask(struct req *r)
{
    unsigned buf[1024] = {0};
    struct nlmsghdr *h = (struct nlmsghdr *)buf;
    int n, error;

    r->h.nlmsg_flags |= NLM_F_ACK;
    n = req_answer(r, buf, sizeof(buf));
    if (n < (int)sizeof(*h) + 4 || h->nlmsg_type != NLMSG_ERROR) {
        return -1000;
    }
    memcpy(&error, buf + 4, sizeof(error));
    errno = -error;
    return error;
}

/** The attribute `type` of the message `h`, whose fixed part is `fixed`
 * bytes, with its length in `*len`; NULL when it has none. */
static const unsigned char *msg_attr(const struct nlmsghdr *h, unsigned fixed, int type,
                                     unsigned *len)
{
    const unsigned char *p = (const unsigned char *)h + sizeof(*h) + fixed;
    const unsigned char *end = (const unsigned char *)h + h->nlmsg_len;
    struct rtattr a;

    while (p + sizeof(a) <= end) {
        memcpy(&a, p, sizeof(a));
        if (a.rta_len < sizeof(a) || p + a.rta_len > end) {
            break;
        }
        if (a.rta_type == type) {
            *len = a.rta_len - (unsigned)sizeof(a);
            return p + sizeof(a);
        }
        p += (a.rta_len + 3u) & ~3u;
    }
    return 0;
}

/** The 32-bit attribute `type` of `h`, or `none`. */
static unsigned msg_u32(const struct nlmsghdr *h, unsigned fixed, int type, unsigned none)
{
    unsigned len, v;
    const unsigned char *at = msg_attr(h, fixed, type, &len);

    if (!at || len != 4) {
        return none;
    }
    memcpy(&v, at, 4);
    return v;
}

/** Dump `type` of `family`, calling `each` with each message and `arg`:
 * the messages, or -1 for an error or no NLMSG_DONE. */
static int dump(int type, int family, void (*each)(const struct nlmsghdr *, void *), void *arg)
{
    static unsigned buf[8192];
    unsigned char fam[16] = {0}; /* an ifinfomsg, or 12 bytes of it */
    struct req r;
    int count = 0;

    fam[0] = (unsigned char)family;
    req_start(&r, type, NLM_F_DUMP, fam, type == RTM_GETLINK ? 16 : 12);
    if (send(nl, &r, r.h.nlmsg_len, 0) != (ssize_t)r.h.nlmsg_len) {
        return -1;
    }
    for (;;) {
        int n = (int)recv(nl, buf, sizeof(buf), 0);
        unsigned char *p = (unsigned char *)buf;

        while (n >= (int)sizeof(struct nlmsghdr)) {
            const struct nlmsghdr *h = (const struct nlmsghdr *)p;

            if (h->nlmsg_len < sizeof(*h) || (int)h->nlmsg_len > n) {
                return -1;
            }
            if (h->nlmsg_type == NLMSG_DONE) {
                return count;
            }
            if (h->nlmsg_type == NLMSG_ERROR) {
                return -1;
            }
            each(h, arg);
            count++;
            n -= (int)((h->nlmsg_len + 3u) & ~3u);
            p += (h->nlmsg_len + 3u) & ~3u;
        }
        if (n != 0) {
            return -1;
        }
    }
}

/** Read the route of the RTM_NEWROUTE `h` into `*out`. */
static void route_read(const struct nlmsghdr *h, struct route *out)
{
    const unsigned char *rtm = (const unsigned char *)h + sizeof(*h);
    unsigned len;
    const unsigned char *dst = msg_attr(h, 12, RTA_DST, &len);

    memset(out, 0, sizeof(*out));
    out->dst_len = rtm[1];
    out->type = rtm[7];
    out->table = msg_u32(h, 12, RTA_TABLE, rtm[4]);
    out->oif = (int)msg_u32(h, 12, RTA_OIF, 0);
    if (dst && len <= sizeof(out->dst)) {
        memcpy(out->dst, dst, len);
    }
}

/**
 * Ask `ip route get` of the address `dst` of `family` with the mark `mark`,
 * 0 for none, as iproute2 asks it: 0 with the route in `*out`, the negative
 * errno it answers, or -1000 for no answer.
 */
static int route_get(int family, const void *dst, unsigned mark, struct route *out)
{
    unsigned char rtm[12] = {0};
    unsigned buf[1024] = {0};
    struct nlmsghdr *h = (struct nlmsghdr *)buf;
    unsigned alen = family == AF_INET6 ? 16u : 4u;
    struct req r;
    int n, error;

    rtm[0] = (unsigned char)family;
    rtm[1] = (unsigned char)(alen * 8);
    req_start(&r, RTM_GETROUTE, 0, rtm, sizeof(rtm));
    req_attr(&r, RTA_DST, dst, alen);
    if (mark) {
        req_u32(&r, RTA_MARK, mark);
    }
    n = req_answer(&r, buf, sizeof(buf));
    if (n >= (int)sizeof(*h) + 4 && h->nlmsg_type == NLMSG_ERROR) {
        memcpy(&error, buf + 4, sizeof(error));
        errno = -error;
        return error;
    }
    if (n < (int)sizeof(*h) + 12 || h->nlmsg_type != RTM_NEWROUTE) {
        return -1000;
    }
    route_read(h, out);
    return 0;
}

/** `ip route get` of the IPv4 address `dst` with `mark`: the interface of
 * its route, or the negative errno it answers. */
static int route_oif(const char *dst, unsigned mark)
{
    struct in_addr a;
    struct route rt;
    int rc;

    inet_pton(AF_INET, dst, &a);
    rc = route_get(AF_INET, &a, mark, &rt);
    return rc ? rc : rt.oif;
}

/**
 * Add or delete, as `type` says, the rule `*r` of `family`: at its
 * priority, for its mark under its mask, none for a mark of 0, to its table
 * with its action, as vishvananda/netlink sends Tailscale's: the table in
 * the header when it fits and in FRA_TABLE always, the protocol byte
 * RTPROT_BOOT. The answer, as `req_ask`.
 */
static int rule_req(int type, int flags, int family, const struct rule *rl)
{
    unsigned char frh[12] = {0};
    struct req r;

    frh[0] = (unsigned char)family;
    frh[4] = (unsigned char)(rl->table < 256 ? rl->table : 0);
    frh[5] = RTPROT_BOOT;
    frh[7] = (unsigned char)rl->action;
    req_start(&r, type, flags, frh, sizeof(frh));
    req_u32(&r, FRA_PRIORITY, rl->priority);
    if (rl->mark) {
        req_u32(&r, FRA_FWMARK, rl->mark);
        req_u32(&r, FRA_FWMASK, rl->mask);
    }
    req_u32(&r, FRA_TABLE, rl->table);
    return req_ask(&r);
}

/* Tailscale's rules, and the probe's rule for an unreachable mark. */
static const struct rule ts_main = {5210, TABLE_MAIN, TS_MARK, TS_MASK, FR_ACT_TO_TBL};
static const struct rule ts_default = {5230, TABLE_DEFAULT, TS_MARK, TS_MASK, FR_ACT_TO_TBL};
static const struct rule ts_unreachable = {5250, 0, TS_MARK, TS_MASK, FR_ACT_UNREACHABLE};
static const struct rule ts_table = {5270, TABLE_TS, 0, 0, FR_ACT_TO_TBL};
static const struct rule odd_mark = {100, 0, 0x1234u, 0xffffffffu, FR_ACT_UNREACHABLE};

/** Add or delete, as `type` says, Tailscale's four rules of `family`: 0,
 * or the first error. */
static int ts_rules(int type, int family)
{
    int flags = type == RTM_NEWRULE ? NLM_F_CREATE | NLM_F_EXCL : 0;
    int rc = rule_req(type, flags, family, &ts_main);

    if (!rc) {
        rc = rule_req(type, flags, family, &ts_default);
    }
    if (!rc) {
        rc = rule_req(type, flags, family, &ts_unreachable);
    }
    if (!rc) {
        rc = rule_req(type, flags, family, &ts_table);
    }
    return rc;
}

/**
 * Add or delete, as `type` says, the route `*rt` of `family`: to its
 * destination and prefix in table 52, of its route type, through its
 * interface, none for 0, as Tailscale's RouteReplace and throw routes send
 * it. The answer, as `req_ask`.
 */
static int route_req(int type, int family, const struct route *rt)
{
    unsigned char rtm[12] = {0};
    struct req r;

    rtm[0] = (unsigned char)family;
    rtm[1] = (unsigned char)rt->dst_len;
    rtm[4] = TABLE_TS;
    rtm[5] = RTPROT_BOOT;
    rtm[7] = (unsigned char)rt->type;
    req_start(&r, type, type == RTM_NEWROUTE ? NLM_F_CREATE | NLM_F_REPLACE : 0, rtm, sizeof(rtm));
    req_attr(&r, RTA_DST, rt->dst, family == AF_INET6 ? 16u : 4u);
    if (rt->oif) {
        req_u32(&r, RTA_OIF, (unsigned)rt->oif);
    }
    req_u32(&r, RTA_TABLE, TABLE_TS);
    return req_ask(&r);
}

/** `route_req` of the IPv4 prefix `dst`/`plen` through `oif` of route type
 * `rtype`. */
static int route4_req(int type, const char *dst, int plen, int oif, int rtype)
{
    struct route rt;

    memset(&rt, 0, sizeof(rt));
    inet_pton(AF_INET, dst, rt.dst);
    rt.dst_len = plen;
    rt.oif = oif;
    rt.type = rtype;
    return route_req(type, AF_INET, &rt);
}

/* ------------------------------------------------------------------ */
/* Interfaces and their names.                                         */
/* ------------------------------------------------------------------ */

/** Open /dev/net/tun and make the TUN `name` with `flags` beside IFF_TUN:
 * the descriptor, or -1. The name the call gave is left in `got`. */
static int tun_open(const char *name, int flags, char *got)
{
    struct ifreq ifr;
    int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK);

    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
    ifr.ifr_flags = (short)(TUN_IFF_TUN | flags);
    if (fd < 0 || ioctl(fd, TUNSETIFF, &ifr) != 0) {
        if (fd >= 0) {
            close(fd);
        }
        return -1;
    }
    if (got) {
        memcpy(got, ifr.ifr_name, IFNAMSIZ);
    }
    return fd;
}

/** Set the interface `name` up or down with SIOCSIFFLAGS: 0, or -1. */
static int set_up(const char *name, int up)
{
    struct ifreq ifr;
    int s = socket(AF_INET, SOCK_DGRAM, 0), rc = -1;

    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
    if (s >= 0 && ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
        ifr.ifr_flags = (short)(up ? ifr.ifr_flags | IFF_UP : ifr.ifr_flags & ~IFF_UP);
        rc = ioctl(s, SIOCSIFFLAGS, &ifr);
    }
    if (s >= 0) {
        close(s);
    }
    return rc;
}

/* What `link_seen` looks for in the link dump. */
struct link_want {
    int index;
    const char *name;
    int found;
};

/** Note whether the link message `h` is the index and name wanted. */
static void link_seen(const struct nlmsghdr *h, void *arg)
{
    struct link_want *w = (struct link_want *)arg;
    int index;
    unsigned len;
    const unsigned char *name = msg_attr(h, 16, IFLA_IFNAME, &len);

    memcpy(&index, (const unsigned char *)h + sizeof(*h) + 4, sizeof(index));
    if (index == w->index && name && len == strlen(w->name) + 1 &&
        memcmp(name, w->name, len) == 0) {
        w->found = 1;
    }
}

/** Whether the file `path` holds `needle`. */
static int file_has(const char *path, const char *needle)
{
    static char text[16384];
    int fd = open(path, O_RDONLY), n = 0, got;

    if (fd < 0) {
        return 0;
    }
    while (n < (int)sizeof(text) - 1 && (got = (int)read(fd, text + n, sizeof(text) - 1 - n)) > 0) {
        n += got;
    }
    close(fd);
    text[n] = 0;
    return strstr(text, needle) != 0;
}

/** Whether the interface `index` is named `name` in every place a program
 * reads names: if_nametoindex, SIOCGIFNAME, the link dump, /proc/net/dev and
 * /sys/class/net. */
static const char *name_everywhere(int index, const char *name)
{
    struct link_want w = {index, name, 0};
    struct ifreq ifr;
    char path[64], line[32], want[32];
    int s = socket(AF_INET, SOCK_DGRAM, 0), named;

    memset(&ifr, 0, sizeof(ifr));
    ifr.ifr_ifindex = index;
    named = s >= 0 && ioctl(s, SIOCGIFNAME, &ifr) == 0 && strcmp(ifr.ifr_name, name) == 0;
    if (s >= 0) {
        close(s);
    }
    if ((int)if_nametoindex(name) != index || !named) {
        return "if_nametoindex or SIOCGIFNAME did not give the name back";
    }
    if (dump(RTM_GETLINK, AF_UNSPEC, link_seen, &w) < 0 || !w.found) {
        return "the link dump did not give the name";
    }
    snprintf(line, sizeof(line), "%s:", name);
    snprintf(path, sizeof(path), "/sys/class/net/%s/ifindex", name);
    snprintf(want, sizeof(want), "%d\n", index);
    if (!file_has("/proc/net/dev", line) || !file_has(path, want)) {
        return "/proc/net/dev or /sys/class/net did not give the name";
    }
    return 0;
}

/** Rename the interface `from` to `to` with SIOCSIFNAME: 0, or -1. */
static int rename_ioctl(const char *from, const char *to)
{
    struct ifreq ifr;
    int s = socket(AF_INET, SOCK_DGRAM, 0), rc;

    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, from, IFNAMSIZ - 1);
    strncpy(ifr.ifr_newname, to, IFNAMSIZ - 1);
    rc = s >= 0 ? ioctl(s, SIOCSIFNAME, &ifr) : -1;
    if (s >= 0) {
        int saved = errno;

        close(s);
        errno = saved;
    }
    return rc;
}

/** The parts `name-long`, `rename-ioctl` and `rename-netlink`. */
static void names(void)
{
    static const char longname[] = "vpnmusl-abcdefg", renamed[] = "vpnmusl-renamed";
    unsigned char ifi[16] = {0};
    char got[IFNAMSIZ];
    const char *why;
    struct req r;
    int fd, index;

    begin("name-long");
    fd = tun_open(longname, TUN_IFF_NO_PI, got);
    index = (int)if_nametoindex(longname);
    if (fd < 0 || strcmp(got, longname) != 0 || index <= 0) {
        static const char *const rest[] = {"rename-ioctl", "rename-netlink"};

        miss("TUNSETIFF did not make vpnmusl-abcdefg");
        NOT_REACHED(rest, "no interface of a long name");
        return;
    }
    why = name_everywhere(index, longname);
    if (why) {
        miss(why);
    }
    begin("rename-ioctl");
    if (rename_ioctl(longname, renamed) != 0 || name_everywhere(index, renamed) ||
        if_nametoindex(longname) != 0) {
        miss("SIOCSIFNAME did not rename the interface while it was down");
    } else if (set_up(renamed, 1) != 0 || rename_ioctl(renamed, "vpnmusl-up") != -1 ||
               errno != EBUSY || set_up(renamed, 0) != 0) {
        miss("SIOCSIFNAME of an interface that is up was not EBUSY");
    }
    begin("rename-netlink");
    memcpy(ifi + 4, &index, sizeof(index));
    req_start(&r, RTM_NEWLINK, 0, ifi, sizeof(ifi));
    req_attr(&r, IFLA_IFNAME, longname, sizeof(longname));
    if (req_ask(&r) != 0 || name_everywhere(index, longname)) {
        miss("RTM_NEWLINK with IFLA_IFNAME did not rename the interface back");
    }
    close(fd);
    if (if_nametoindex(longname) != 0) {
        miss("the interface was not removed at its close");
    }
}

/** The part `many-interfaces`: twenty TUNs at once, past the four a
 * kernel of fewer slots would have taken. */
static void many(void)
{
    enum { N = 20 };
    int fds[N], index[N], i, j, ok = 1;
    char name[IFNAMSIZ];

    begin("many-interfaces");
    for (i = 0; i < N; i++) {
        snprintf(name, sizeof(name), "vpnmany%02d", i);
        fds[i] = tun_open(name, TUN_IFF_NO_PI, 0);
        index[i] = (int)if_nametoindex(name);
        ok &= fds[i] >= 0 && index[i] > 0;
        for (j = 0; j < i; j++) {
            ok &= index[j] != index[i];
        }
    }
    if (!ok) {
        miss("twenty TUNs were not made, each with its own index");
    }
    for (i = 0; i < N; i++) {
        if (fds[i] >= 0) {
            close(fds[i]);
        }
    }
    for (i = 0, ok = 1; i < N; i++) {
        snprintf(name, sizeof(name), "vpnmany%02d", i);
        ok &= if_nametoindex(name) == 0;
    }
    if (!ok) {
        miss("the TUNs were not all removed at their close");
    }
}

/* ------------------------------------------------------------------ */
/* The virtio header.                                                 */
/* ------------------------------------------------------------------ */

/** The one's complement sum of the `n` bytes at `p`, as big-endian words,
 * added to `sum` and folded to 16 bits. */
static unsigned ones(const unsigned char *p, int n, unsigned sum)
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

/** Store `v` big-endian at `p`. */
static void put16(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
}

/** The big-endian 32-bit word at `p`. */
static unsigned get32be(const unsigned char *p)
{
    return (unsigned)p[0] << 24 | (unsigned)p[1] << 16 | (unsigned)p[2] << 8 | p[3];
}

/**
 * Build at `p` an IPv4 header of the protocol `proto` from the TUN's peer,
 * 100.64.7.2, to its address, 100.64.7.1, for a datagram of `total`
 * bytes, with its checksum, and leave in the transport header's checksum
 * field, at `csum` past the IP header, the folded sum of the pseudo-header,
 * as a sender that leaves the checksum to the kernel writes it.
 */
static void ip4_build(unsigned char *p, int total, int proto, int csum)
{
    static unsigned id = 0x4000;

    memset(p, 0, 20);
    p[0] = 0x45;
    put16(p + 2, (unsigned)total);
    put16(p + 4, id++);
    p[8] = 64;
    p[9] = (unsigned char)proto;
    inet_pton(AF_INET, "100.64.7.2", p + 12);
    inet_pton(AF_INET, "100.64.7.1", p + 16);
    put16(p + 10, ~ones(p, 20, 0) & 0xffffu);
    put16(p + 20 + csum, ones(p + 12, 8, (unsigned)proto + (unsigned)total - 20u));
}

/** Write a packet of `n` bytes at `pkt` to the TUN behind a virtio header
 * of `flags` and `gso` with the GSO size `size` and a checksum at `off` past
 * the IP header, header and packet given as two elements of a writev, as
 * wireguard-go writes them: what the writev returns. */
static ssize_t vnet_write(const unsigned char *pkt, int n, int flags, int gso, int size, int off)
{
    unsigned char h[10] = {0};
    struct iovec v[2];

    h[0] = (unsigned char)flags;
    h[1] = (unsigned char)gso;
    h[2] = (unsigned char)(gso ? 40 : 0); /* hdr_len, little-endian */
    h[4] = (unsigned char)size;
    h[5] = (unsigned char)(size >> 8);
    h[6] = flags ? 20 : 0;
    h[8] = (unsigned char)off;
    v[0].iov_base = h;
    v[0].iov_len = sizeof(h);
    v[1].iov_base = (void *)pkt;
    v[1].iov_len = (size_t)n;
    return writev(tun, v, 2);
}

/** The parts `vnet-iff` and `vnet-offload`: tailscale0 with the header,
 * up, with the address 100.64.7.1 and the peer 100.64.7.2. 0, or -1 when
 * there is no TUN for the parts after them. */
static int vnet_make(void)
{
    struct ifreq ifr;
    unsigned char ifa[8] = {AF_INET, 32, 0, 0};
    struct in_addr local, peer;
    int size = 0;
    struct req r;

    begin("vnet-iff");
    tun = tun_open("tailscale0", TUN_IFF_NO_PI | TUN_IFF_VNET_HDR, 0);
    tun_index = (int)if_nametoindex("tailscale0");
    memset(&ifr, 0, sizeof(ifr));
    if (tun < 0 || tun_index <= 0 || ioctl(tun, TUNGETIFF, &ifr) != 0 ||
        ifr.ifr_flags != (TUN_IFF_TUN | TUN_IFF_NO_PI | TUN_IFF_VNET_HDR) ||
        ioctl(tun, TUNGETVNETHDRSZ, &size) != 0 || size != 10) {
        miss("TUNSETIFF with IFF_VNET_HDR did not make tailscale0 with a header of 10 bytes");
        NOT_REACHED(vnet_parts, "no TUN with the virtio header");
        return -1;
    }
    memcpy(ifa + 4, &tun_index, sizeof(tun_index));
    inet_pton(AF_INET, "100.64.7.1", &local);
    inet_pton(AF_INET, "100.64.7.2", &peer);
    req_start(&r, RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, ifa, sizeof(ifa));
    req_attr(&r, IFA_LOCAL, &local, 4);
    req_attr(&r, IFA_ADDRESS, &peer, 4);
    if (set_up("tailscale0", 1) != 0 || req_ask(&r) != 0) {
        miss("tailscale0 was not set up with its address and peer");
        NOT_REACHED(vnet_parts, "no TUN with the virtio header");
        return -1;
    }
    begin("vnet-offload");
    if (ioctl(tun, TUNSETOFFLOAD,
              (unsigned long)(TUN_F_CSUM | TUN_F_TSO4 | TUN_F_TSO6 | TUN_F_USO4 | TUN_F_USO6)) !=
            -1 ||
        errno != EINVAL) {
        miss("TUNSETOFFLOAD took UDP segmentation");
    }
    if (ioctl(tun, TUNSETOFFLOAD, (unsigned long)(TUN_F_CSUM | TUN_F_TSO4 | TUN_F_TSO6)) != 0) {
        miss("TUNSETOFFLOAD did not take the checksum and TCP segmentation");
    }
    return 0;
}

/** Read the TUN until a packet of `proto` from port `from` comes, skipping
 * others, into `buf` of `size` bytes: its length, or -1 when none waits. */
static int tun_read(unsigned char *buf, int size, int proto, int from)
{
    int n;

    while ((n = (int)read(tun, buf, (size_t)size)) > 0) {
        if (n >= 10 + 28 && buf[10] == 0x45 && buf[10 + 9] == proto &&
            (buf[30] << 8 | buf[31]) == from) {
            return n;
        }
    }
    return -1;
}

/** The part `vnet-read`: a datagram to the peer, read behind a header of
 * zeros. */
static void vnet_read(void)
{
    static const unsigned char zeros[10];
    unsigned char buf[2048];
    struct sockaddr_in to;
    int u = socket(AF_INET, SOCK_DGRAM, 0), n, found = 0;

    begin("vnet-read");
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(4000);
    inet_pton(AF_INET, "100.64.7.2", &to.sin_addr);
    while (read(tun, buf, sizeof(buf)) > 0) {
    }
    if (u < 0 || sendto(u, "hello", 5, 0, (struct sockaddr *)&to, sizeof(to)) != 5) {
        miss("a datagram to the peer was not sent");
    } else {
        while (!found && (n = (int)read(tun, buf, sizeof(buf))) > 0) {
            found = n == 10 + 28 + 5 && memcmp(buf, zeros, 10) == 0 && buf[10] == 0x45 &&
                    memcmp(buf + 38, "hello", 5) == 0;
        }
        if (!found) {
            miss("the TUN did not give the datagram behind a header of zeros");
        }
    }
    if (u >= 0) {
        close(u);
    }
}

/** A UDP socket bound to 100.64.7.1 at `port`, that does not block, or -1. */
static int udp_bound(int port)
{
    struct sockaddr_in me;
    int u = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);

    memset(&me, 0, sizeof(me));
    me.sin_family = AF_INET;
    me.sin_port = htons((unsigned short)port);
    inet_pton(AF_INET, "100.64.7.1", &me.sin_addr);
    if (u >= 0 && bind(u, (struct sockaddr *)&me, sizeof(me)) != 0) {
        close(u);
        u = -1;
    }
    return u;
}

/** Build at `p` a UDP datagram from the peer's port 5555 to `port` with
 * the `n` bytes of `text`: its length. With `good` 0 its checksum is
 * wrong and whole; else the field holds the pseudo-header's sum. */
static int udp_build(unsigned char *p, int port, const char *text, int n, int good)
{
    unsigned sum;

    ip4_build(p, 28 + n, IPPROTO_UDP, 6);
    put16(p + 20, 5555);
    put16(p + 22, (unsigned)port);
    put16(p + 24, 8u + (unsigned)n);
    memcpy(p + 28, text, (size_t)n);
    if (!good) {
        sum = ones(p + 20, 8 + n, 0);
        put16(p + 26, (~sum & 0xffffu) ^ 0x0101u);
    }
    return 28 + n;
}

/** The part `vnet-csum`: a datagram written with NEEDS_CSUM reaches its
 * socket, and one written whole with a wrong checksum does not. */
static void vnet_csum(void)
{
    unsigned char pkt[128], got[64];
    int u = udp_bound(4001), n;

    begin("vnet-csum");
    n = udp_build(pkt, 4001, "csumok", 6, 1);
    if (u < 0 || vnet_write(pkt, n, VNET_F_NEEDS_CSUM, 0, 0, 6) != 10 + n) {
        miss("the write with NEEDS_CSUM was not taken whole");
    } else if (recv(u, got, sizeof(got), MSG_DONTWAIT) != 6 || memcmp(got, "csumok", 6) != 0) {
        miss("the datagram whose checksum the kernel fills in did not reach its socket");
    }
    n = udp_build(pkt, 4001, "csumbad", 7, 0);
    if (u >= 0 && (vnet_write(pkt, n, 0, 0, 0, 0) != 10 + n ||
                   recv(u, got, sizeof(got), MSG_DONTWAIT) != -1 || errno != EAGAIN)) {
        miss("a datagram with a wrong checksum reached its socket");
    }
    if (u >= 0) {
        close(u);
    }
}

/** Build at `p` a TCP segment from the peer's port 40000 to 100.64.7.1's
 * 4002 with `seq`, `ack`, `flags` and the `n` bytes of `data` after a
 * header of 20 bytes: its length. */
static int tcp_build(unsigned char *p, unsigned seq, unsigned ack, int flags,
                     const unsigned char *data, int n)
{
    unsigned char *t = p + 20;

    ip4_build(p, 40 + n, IPPROTO_TCP, 16);
    put16(t, 40000);
    put16(t + 2, 4002);
    put16(t + 4, seq >> 16);
    put16(t + 6, seq);
    put16(t + 8, ack >> 16);
    put16(t + 10, ack);
    t[12] = 0x50;
    t[13] = (unsigned char)flags;
    put16(t + 14, 65535);
    if (n) {
        memcpy(p + 40, data, (size_t)n);
    }
    return 40 + n;
}

/** Read from the accepted socket `c` what the GSO write gave: whether it
 * is the `n` bytes of `want`. */
static int gso_received(int c, const unsigned char *want, int n)
{
    static unsigned char got[4096];
    int at = 0, k;

    while (at < n && (k = (int)recv(c, got + at, sizeof(got) - (size_t)at, MSG_DONTWAIT)) > 0) {
        at += k;
    }
    return at == n && memcmp(got, want, (size_t)n) == 0;
}

/** Read from the raw TCP socket `raw` the segments the GSO write of the 3000
 * bytes of `data` from sequence number 1001 was cut into: NULL when they are
 * three of 1000 bytes, whole and in order, or what was wrong. */
static const char *gso_segments(int raw, const unsigned char *data)
{
    unsigned char seg[2048];
    int i;

    for (i = 0; i < 3; i++) {
        if (recv(raw, seg, sizeof(seg), MSG_DONTWAIT) != 1040 || seg[0] != 0x45 ||
            (seg[2] << 8 | seg[3]) != 1040 || ones(seg, 20, 0) != 0xffffu) {
            return "a segment was not 1000 bytes behind a good IPv4 header";
        }
        if (get32be(seg + 24) != 1001u + (unsigned)i * 1000u ||
            memcmp(seg + 40, data + i * 1000, 1000) != 0 || (seg[33] & 0x08) != (i == 2 ? 8 : 0)) {
            return "a segment had another's sequence number, bytes or PSH";
        }
        if (ones(seg + 20, 1020, ones(seg + 12, 8, IPPROTO_TCP + 1020u)) != 0xffffu) {
            return "a segment's TCP checksum was wrong";
        }
    }
    return recv(raw, seg, sizeof(seg), MSG_DONTWAIT) == -1 ? 0 : "there were more than 3 segments";
}

/** The part `vnet-gso`, once the listener `l` on 100.64.7.1:4002 is made:
 * a handshake through the TUN, then 3000 bytes in one GSO write. */
static void vnet_gso_on(int l)
{
    static unsigned char pkt[4096], data[3000], buf[2048];
    const char *why;
    unsigned server;
    int n, c, i, raw;

    for (i = 0; i < (int)sizeof(data); i++) {
        data[i] = (unsigned char)(i * 13 + 5);
    }
    n = tcp_build(pkt, 1000, 0, 0x02, 0, 0); /* SYN */
    if (vnet_write(pkt, n, VNET_F_NEEDS_CSUM, 0, 0, 16) != 10 + n ||
        tun_read(buf, sizeof(buf), IPPROTO_TCP, 4002) < 0 || (buf[10 + 33] & 0x12) != 0x12) {
        miss("the SYN through the TUN was not answered with SYN and ACK");
        return;
    }
    server = get32be(buf + 10 + 24);
    n = tcp_build(pkt, 1001, server + 1, 0x10, 0, 0); /* ACK */
    if (vnet_write(pkt, n, VNET_F_NEEDS_CSUM, 0, 0, 16) != 10 + n || (c = accept(l, 0, 0)) < 0) {
        miss("the handshake through the TUN did not give a connection");
        return;
    }
    raw = socket(AF_INET, SOCK_RAW, IPPROTO_TCP);
    n = tcp_build(pkt, 1001, server + 1, 0x18, data, sizeof(data)); /* PSH, ACK */
    if (vnet_write(pkt, n, VNET_F_NEEDS_CSUM, VNET_GSO_TCPV4, 1000, 16) != 10 + n) {
        miss("the GSO write of 3000 bytes was not taken whole");
    } else if (!gso_received(c, data, sizeof(data))) {
        miss("the connection did not receive the 3000 bytes of the GSO write");
    } else if (raw < 0 || (why = gso_segments(raw, data)) != 0) {
        miss(raw < 0 ? "no raw socket to see the segments with" : why);
    }
    if (raw >= 0) {
        close(raw);
    }
    close(c);
}

/** The part `vnet-gso`. */
static void vnet_gso(void)
{
    struct sockaddr_in me;
    int l = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);

    begin("vnet-gso");
    memset(&me, 0, sizeof(me));
    me.sin_family = AF_INET;
    me.sin_port = htons(4002);
    inet_pton(AF_INET, "100.64.7.1", &me.sin_addr);
    if (l < 0 || bind(l, (struct sockaddr *)&me, sizeof(me)) != 0 || listen(l, 1) != 0) {
        miss("no listener on 100.64.7.1:4002");
    } else {
        vnet_gso_on(l);
    }
    if (l >= 0) {
        close(l);
    }
}

/* ------------------------------------------------------------------ */
/* Rules and tables.                                                   */
/* ------------------------------------------------------------------ */

/* The rules a dump gave, in its order. */
struct rules {
    struct rule r[16];
    int n;
};

/** Keep the rule of the RTM_NEWRULE `h` in the `struct rules` `arg`. */
static void rule_seen(const struct nlmsghdr *h, void *arg)
{
    struct rules *all = (struct rules *)arg;
    const unsigned char *frh = (const unsigned char *)h + sizeof(*h);
    struct rule *r;

    if (all->n == 16 || h->nlmsg_type != RTM_NEWRULE) {
        return;
    }
    r = &all->r[all->n++];
    r->priority = msg_u32(h, 12, FRA_PRIORITY, 0);
    r->table = msg_u32(h, 12, FRA_TABLE, frh[4]);
    r->mark = msg_u32(h, 12, FRA_FWMARK, 0);
    r->mask = msg_u32(h, 12, FRA_FWMASK, 0);
    r->action = frh[7];
}

/** Whether `got` is the rule of `priority`, `table`, `mark` and `action`,
 * the mask TS_MASK with a mark. */
static int rule_is(const struct rule *got, unsigned priority, unsigned table, unsigned mark,
                   int action)
{
    return got->priority == priority && got->table == table && got->mark == mark &&
           got->mask == (mark ? TS_MASK : 0) && got->action == action;
}

/** The parts `rule-add`, `rule-excl` and `rule-dump`. */
static void rules_added(void)
{
    struct rules all;
    const struct rule *r = all.r;

    begin("rule-add");
    if (ts_rules(RTM_NEWRULE, AF_INET) != 0) {
        miss("Tailscale's IPv4 rules were not added");
    }
    begin("rule-excl");
    if (rule_req(RTM_NEWRULE, NLM_F_CREATE | NLM_F_EXCL, AF_INET, &ts_table) != -EEXIST) {
        miss("the rule 5270 added again with NLM_F_EXCL was not EEXIST");
    }
    begin("rule-dump");
    all.n = 0;
    if (dump(RTM_GETRULE, AF_INET, rule_seen, &all) != 7 || all.n != 7 ||
        !rule_is(&r[0], 0, TABLE_LOCAL, 0, FR_ACT_TO_TBL) ||
        !rule_is(&r[1], 5210, TABLE_MAIN, TS_MARK, FR_ACT_TO_TBL) ||
        !rule_is(&r[2], 5230, TABLE_DEFAULT, TS_MARK, FR_ACT_TO_TBL) ||
        !rule_is(&r[3], 5250, 0, TS_MARK, FR_ACT_UNREACHABLE) ||
        !rule_is(&r[4], 5270, TABLE_TS, 0, FR_ACT_TO_TBL) ||
        !rule_is(&r[5], 32766, TABLE_MAIN, 0, FR_ACT_TO_TBL) ||
        !rule_is(&r[6], 32767, TABLE_DEFAULT, 0, FR_ACT_TO_TBL)) {
        miss("ip rule did not list Tailscale's rules between Linux's");
    }
}

/* What `route_seen` found in table 52 of the route dump: its routes, and
 * whether the probe's IPv4 two are among them. */
struct table_want {
    int routes, unicast, thrown;
};

/** Note the routes of table 52, and which of them the probe added. */
static void route_seen(const struct nlmsghdr *h, void *arg)
{
    struct table_want *w = (struct table_want *)arg;
    struct route rt;

    route_read(h, &rt);
    if (rt.table != TABLE_TS) {
        return;
    }
    w->routes++;
    w->unicast |= rt.type == RTN_UNICAST && rt.dst_len == 24 && rt.oif == tun_index;
    w->thrown |= rt.type == RTN_THROW && rt.dst_len == 25 && rt.oif == 0;
}

/** The routes the dump of `family` shows in table 52, or -1. */
static int table_routes(int family)
{
    struct table_want w = {0, 0, 0};

    return dump(RTM_GETROUTE, family, route_seen, &w) < 0 ? -1 : w.routes;
}

/** The parts `table-route` to `lookup-unreachable`. */
static void lookups(void)
{
    struct table_want w = {0, 0, 0};

    begin("table-route");
    if (route4_req(RTM_NEWROUTE, "192.0.2.0", 24, tun_index, RTN_UNICAST) != 0 ||
        route4_req(RTM_NEWROUTE, "192.0.2.128", 25, 0, RTN_THROW) != 0) {
        miss("the routes of table 52 were not added");
    } else if (dump(RTM_GETROUTE, AF_INET, route_seen, &w) < 0 || !w.unicast || !w.thrown) {
        miss("the route dump did not show the routes of table 52");
    }
    begin("lookup-unmarked");
    if (route_oif("192.0.2.77", 0) != tun_index) {
        miss("unmarked 192.0.2.77 did not take the TUN");
    }
    begin("lookup-marked");
    if (route_oif("192.0.2.77", TS_MARK) != phys_index ||
        route_oif("192.0.2.77", TS_MARK | 0x42u) != phys_index ||
        route_oif("192.0.2.77", 0x40000u) != tun_index) {
        miss("the mark under its mask did not choose the main table's route");
    }
    begin("lookup-throw");
    if (route_oif("192.0.2.200", 0) != phys_index) {
        miss("192.0.2.200 did not fall through the throw route to the main table");
    }
    begin("lookup-unreachable");
    if (rule_req(RTM_NEWRULE, NLM_F_CREATE | NLM_F_EXCL, AF_INET, &odd_mark) != 0) {
        miss("the unreachable rule was not added");
        return;
    }
    if (route_oif("192.0.2.77", 0x1234u) != -ENETUNREACH ||
        route_oif("192.0.2.77", 0x1235u) != tun_index) {
        miss("the unreachable rule did not answer ENETUNREACH for its mark alone");
    }
    if (rule_req(RTM_DELRULE, 0, AF_INET, &odd_mark) != 0) {
        miss("the unreachable rule was not deleted");
    }
}

/** Whether the socket `s` of RTMGRP_IPV4_RULE heard the deletion of the
 * rule at `priority`. */
static int heard_deletion(int s, unsigned priority)
{
    unsigned buf[1024] = {0};
    const struct nlmsghdr *h = (const struct nlmsghdr *)buf;
    int n = (int)recv(s, buf, sizeof(buf), MSG_DONTWAIT);

    return n >= (int)sizeof(*h) + 12 && h->nlmsg_type == RTM_DELRULE &&
           msg_u32(h, 12, FRA_PRIORITY, 0) == priority;
}

/** The parts `rule-notify` and `rule-del`. */
static void rules_deleted(void)
{
    struct sockaddr_nl me;
    struct rules all;
    int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);

    begin("rule-notify");
    me.nl_family = AF_NETLINK;
    me.nl_pad = 0;
    me.nl_pid = 0; /* a port id of the kernel's choosing */
    me.nl_groups = RTMGRP_IPV4_RULE;
    if (s < 0 || bind(s, (struct sockaddr *)&me, sizeof(me)) != 0 ||
        rule_req(RTM_DELRULE, 0, AF_INET, &ts_default) != 0 || !heard_deletion(s, 5230)) {
        miss("RTMGRP_IPV4_RULE did not hear the deletion of the rule 5230");
    }
    if (s >= 0) {
        close(s);
    }
    begin("rule-del");
    if (rule_req(RTM_DELRULE, 0, AF_INET, &ts_main) ||
        rule_req(RTM_DELRULE, 0, AF_INET, &ts_unreachable) ||
        rule_req(RTM_DELRULE, 0, AF_INET, &ts_table) ||
        route4_req(RTM_DELROUTE, "192.0.2.0", 24, tun_index, RTN_UNICAST) ||
        route4_req(RTM_DELROUTE, "192.0.2.128", 25, 0, RTN_THROW)) {
        miss("the rules and routes were not deleted");
    }
    if (table_routes(AF_INET) != 0) {
        miss("the route dump still showed a route of table 52");
    }
    if (rule_req(RTM_DELRULE, 0, AF_INET, &ts_default) != -ENOENT) {
        miss("a second deletion of the rule 5230 was not ENOENT");
    }
    all.n = 0;
    if (dump(RTM_GETRULE, AF_INET, rule_seen, &all) != 3 ||
        route_oif("192.0.2.77", 0) != phys_index) {
        miss("ip rule did not list Linux's three rules again");
    }
}

/** The part `rule6`. */
static void rules6(void)
{
    unsigned char dst[16];
    struct route before, after, ts;
    struct rules all;
    int was, rc;

    begin("rule6");
    inet_pton(AF_INET6, "fd7a:115c:a1e0::1", dst);
    memset(&ts, 0, sizeof(ts));
    memcpy(ts.dst, dst, sizeof(dst));
    ts.dst_len = 48;
    ts.oif = tun_index;
    ts.type = RTN_UNICAST;
    was = route_get(AF_INET6, dst, 0, &before);
    if (ts_rules(RTM_NEWRULE, AF_INET6) != 0 || route_req(RTM_NEWROUTE, AF_INET6, &ts) != 0) {
        miss("the IPv6 rules and the route of table 52 were not added");
        return;
    }
    if (table_routes(AF_INET6) != 1) {
        miss("the route dump did not show the one IPv6 route of table 52");
    }
    if (route_get(AF_INET6, dst, 0, &after) != 0 || after.oif != tun_index ||
        after.table != TABLE_TS) {
        miss("unmarked fd7a:115c:a1e0::1 did not take the TUN in table 52");
    }
    rc = route_get(AF_INET6, dst, TS_MARK, &after);
    if (rc != (was ? -ENETUNREACH : 0) || (rc == 0 && after.oif != before.oif)) {
        miss("marked fd7a:115c:a1e0::1 did not take what the main table gives");
    }
    if (ts_rules(RTM_DELRULE, AF_INET6) != 0 || route_req(RTM_DELROUTE, AF_INET6, &ts) != 0) {
        miss("the IPv6 rules and the route of table 52 were not deleted");
    }
    if (table_routes(AF_INET6) != 0) {
        miss("the route dump still showed an IPv6 route of table 52");
    }
    all.n = 0;
    if (dump(RTM_GETRULE, AF_INET6, rule_seen, &all) != 2) {
        miss("ip -6 rule did not list Linux's two rules again");
    }
}

/** The rule parts, on the main table's default route. */
static void rules(void)
{
    int oif = route_oif("192.0.2.77", 0);

    phys_index = oif > 0 && oif != tun_index ? oif : 0;
    if (!phys_index) {
        printf("VPNMUSL FAIL (rules: the main table has no default route)\n");
        failures++;
        NOT_REACHED(rule_parts, "the main table has no default route to take as the physical one");
        return;
    }
    rules_added();
    lookups();
    rules_deleted();
    rules6();
}

int main(int argc, char **argv, char **envp)
{
    probe_args(argc, argv);
    report_begin(report_case(envp, "guest.default.vpnmusl"));
    nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (nl < 0) {
        static const char *const all[] = {"name-long", "rename-ioctl", "rename-netlink",
                                          "many-interfaces", "vnet-iff"};

        printf("VPNMUSL FAIL (no NETLINK_ROUTE socket: errno %d)\n", errno);
        failures++;
        NOT_REACHED(all, "no NETLINK_ROUTE socket");
        NOT_REACHED(vnet_parts, "no NETLINK_ROUTE socket");
        NOT_REACHED(rule_parts, "no NETLINK_ROUTE socket");
    } else {
        names();
        many();
        if (vnet_make() == 0) {
            vnet_read();
            vnet_csum();
            vnet_gso();
            rules();
        } else {
            NOT_REACHED(rule_parts, "no TUN with the virtio header");
        }
    }
    report_finish();
    if (tun >= 0) {
        close(tun);
    }
    if (failures) {
        return 1;
    }
    printf("VPNMUSL OK\n");
    return 0;
}
