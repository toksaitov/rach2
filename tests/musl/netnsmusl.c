/**
 * netnsmusl: check that a network namespace has interfaces, addresses,
 * routes and rules of its own, as a container's daemon such as Tailscale
 * makes and moves them: a TUN made inside a child namespace, an interface
 * moved between namespaces with `ip link set DEV netns`, and the
 * namespace's interfaces gone with it.
 *
 * A child process unshares its network namespace and does its half of each
 * part there, telling the parent through a pipe how it went; the parent
 * does the other half in the first namespace. Each part is one assertion of
 * etude's report (probe_report.h), for the case ETUDE_CASE names, and a
 * failed part does not stop the next:
 *
 * `ns-tun`: TUNSETIFF in the child makes vpn0, which the child finds by
 * if_nametoindex, its link dump, /proc/net/dev and /sys/class/net, beside
 * its `lo` and without the first namespace's eth0. The first namespace does
 * not see it, and makes a vpn0 of its own.
 *
 * `ns-addr`: the child gives vpn0 10.77.0.1/24 and sets it up; its address
 * dump has the address and the first namespace's does not.
 *
 * `ns-route`: the child adds 10.78.0.0/16 by vpn0 to its main table, a rule
 * of priority 100 to table 52, and 10.79.0.0/16 by vpn0 to table 52. `ip
 * route get` there takes vpn0 for both, and `ip rule` lists the rule
 * between Linux's three. The first namespace has neither route nor rule.
 *
 * `ns-deliver`: a UDP datagram to 10.77.0.1 written into vpn0 reaches the
 * child's socket bound to any address at its port, and not the first
 * namespace's socket bound to the same.
 *
 * `ns-ping`: the kernel's own echo, the three operations of ping(2), is
 * ENETUNREACH in the child, to 127.0.0.1 and to ::1 alike, and is answered
 * in the first namespace.
 *
 * `ns-move`: RTM_NEWLINK with IFLA_NET_NS_PID moves the first namespace's
 * TUN mv0 into the child, where it is found by name and its index, and with
 * IFLA_NET_NS_FD of the first namespace's /proc/PID/ns/net the child moves
 * it back. Moving `lo` is EINVAL.
 *
 * `ns-gone`: the child's namespace ends with the child: mv1, moved into it
 * while the first namespace holds its descriptor, and gone0, made there
 * with TUNSETPERSIST, are removed. The descriptor reads EBADFD, and the
 * first namespace makes an mv1 again.
 *
 * It prints "NETNSMUSL OK" and exits 0 when every part held, or prints
 * "NETNSMUSL FAIL (part: detail: errno N)" for each failed part and exits
 * 1.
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
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../pingcall.h"
#include "../probe_args.h"
#include "../probe_report.h"

/* Linux's numbers, which musl's headers leave out. */
#define TUNSETIFF       0x400454caU
#define TUNSETPERSIST   0x400454cbU
#define TUN_IFF_TUN     0x0001
#define TUN_IFF_NO_PI   0x1000
#define NETLINK_ROUTE   0
#define NLM_F_REQUEST   0x001
#define NLM_F_ACK       0x004
#define NLM_F_EXCL      0x200
#define NLM_F_CREATE    0x400
#define NLM_F_DUMP      0x300
#define NLMSG_ERROR     2
#define NLMSG_DONE      3
#define RTM_NEWLINK     16
#define RTM_GETLINK     18
#define RTM_NEWADDR     20
#define RTM_GETADDR     22
#define RTM_NEWROUTE    24
#define RTM_GETROUTE    26
#define RTM_NEWRULE     32
#define RTM_GETRULE     34
#define IFLA_IFNAME     3
#define IFLA_NET_NS_PID 19
#define IFLA_NET_NS_FD  28
#define IFA_LOCAL       2
#define RTA_DST         1
#define RTA_OIF         4
#define RTA_TABLE       15
#define FRA_PRIORITY    6
#define FRA_TABLE       15
#define FR_ACT_TO_TBL   1
#define RTN_UNICAST     1
#define RTPROT_BOOT     3
#define RT_SCOPE_LINK   253
#define TABLE_VPN       52
#define TABLE_DEFAULT   253
#define TABLE_MAIN      254
#define TABLE_LOCAL     255
#define PORT            4100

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

/* What the child tells the parent of its half of a part. */
struct result {
    int ok;
    int index; /* vpn0's index, for the parent's checks */
    char why[120];
};

static int nl;           /* the NETLINK_ROUTE socket */
static unsigned seq = 1; /* the next request's sequence number */
static int failures;     /* the parts that failed */
static const char *part; /* the part under way */
static int up_fd[2];     /* the child's results to the parent */
static int down_fd[2];   /* the parent's go to the child */

static const char *const parts[] = {"ns-tun",  "ns-addr", "ns-route", "ns-deliver",
                                    "ns-ping", "ns-move", "ns-gone"};

/** Fail the part under way for `what`, with errno, once. */
static void miss(const char *what)
{
    char why[200];

    snprintf(why, sizeof(why), "%s: errno %d", what, errno);
    printf("NETNSMUSL FAIL (%s: %s)\n", part, why);
    report_miss(why);
    failures++;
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

/** Append the 32-bit attribute `type` of `v` to `r`. */
static void req_u32(struct req *r, int type, unsigned v)
{
    unsigned char *at = (unsigned char *)r + r->h.nlmsg_len;
    struct rtattr a;

    a.rta_len = (unsigned short)(sizeof(a) + 4);
    a.rta_type = (unsigned short)type;
    memcpy(at, &a, sizeof(a));
    memcpy(at + sizeof(a), &v, 4);
    r->h.nlmsg_len += (unsigned)(sizeof(a) + 4);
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

/** The 32-bit attribute `type` of the message `h`, whose fixed part is
 * `fixed` bytes, or `none`. */
static unsigned msg_u32(const struct nlmsghdr *h, unsigned fixed, int type, unsigned none)
{
    const unsigned char *p = (const unsigned char *)h + sizeof(*h) + fixed;
    const unsigned char *end = (const unsigned char *)h + h->nlmsg_len;
    struct rtattr a;
    unsigned v;

    while (p + sizeof(a) <= end) {
        memcpy(&a, p, sizeof(a));
        if (a.rta_len < sizeof(a) || p + a.rta_len > end) {
            break;
        }
        if (a.rta_type == type && a.rta_len == sizeof(a) + 4) {
            memcpy(&v, p + sizeof(a), 4);
            return v;
        }
        p += (a.rta_len + 3u) & ~3u;
    }
    return none;
}

/** Dump `type` of AF_UNSPEC. Pass each message, `want` and the count so far
 * to `match`, which returns 1 to count it, 0 to skip it or -1 to reject
 * the dump. A NULL callback counts every message. Returns the count, or
 * -1 for a rejected message, an error or no NLMSG_DONE. */
static int dump_count(int type, int (*match)(const struct nlmsghdr *, unsigned, unsigned),
                      unsigned want)
{
    static unsigned buf[8192];
    const unsigned char fam[16] = {0};
    struct req r;
    int count = 0, rejected = 0, n;

    req_start(&r, type, NLM_F_DUMP, fam, type == RTM_GETLINK ? 16 : 12);
    if (send(nl, &r, r.h.nlmsg_len, 0) != (ssize_t)r.h.nlmsg_len) {
        return -1;
    }
    while ((n = (int)recv(nl, buf, sizeof(buf), 0)) > 0) {
        unsigned char *p = (unsigned char *)buf;

        while (n >= (int)sizeof(struct nlmsghdr)) {
            const struct nlmsghdr *h = (const struct nlmsghdr *)p;
            int result;

            if (h->nlmsg_len < sizeof(*h) || (int)h->nlmsg_len > n ||
                h->nlmsg_type == NLMSG_ERROR) {
                return -1;
            }
            if (h->nlmsg_type == NLMSG_DONE) {
                return rejected ? -1 : count;
            }
            result = match ? match(h, want, (unsigned)count) : 1;
            count += result > 0;
            rejected |= result < 0;
            n -= (int)((h->nlmsg_len + 3u) & ~3u);
            p += (h->nlmsg_len + 3u) & ~3u;
        }
    }
    return -1;
}

/** Whether the address message `h` is of the IPv4 address `want`. */
static int addr_is(const struct nlmsghdr *h, unsigned want, unsigned count)
{
    const unsigned char *ifa = (const unsigned char *)h + sizeof(*h);

    (void)count;
    return ifa[0] == AF_INET && msg_u32(h, 8, IFA_LOCAL, 0) == want;
}

/** Whether the route message `h` is to the prefix `want`, of length 16. */
static int route_is(const struct nlmsghdr *h, unsigned want, unsigned count)
{
    const unsigned char *rtm = (const unsigned char *)h + sizeof(*h);

    (void)count;
    return rtm[0] == AF_INET && rtm[1] == 16 && msg_u32(h, 12, RTA_DST, 0) == want;
}

/** Whether the rule message `h` is of priority `want`. */
static int rule_is(const struct nlmsghdr *h, unsigned want, unsigned count)
{
    (void)count;
    return h->nlmsg_type == RTM_NEWRULE && h->nlmsg_len >= sizeof(*h) + 12 &&
           msg_u32(h, 12, FRA_PRIORITY, 0) == want;
}

/** Check the family `want`'s rule at position `count`. Count a rule with
 * the expected priority, action and table, skip the other family, and
 * reject a malformed or unexpected rule. */
static int rule_at(const struct nlmsghdr *h, unsigned want, unsigned count)
{
    static const unsigned priorities[] = {0, 100, 32766, 32767};
    static const unsigned tables[] = {TABLE_LOCAL, TABLE_VPN, TABLE_MAIN, TABLE_DEFAULT};
    const unsigned char *frh = (const unsigned char *)h + sizeof(*h);

    if (h->nlmsg_type != RTM_NEWRULE || h->nlmsg_len < sizeof(*h) + 12) {
        return -1;
    }
    if (frh[0] != want) {
        return 0;
    }
    return count < sizeof(tables) / sizeof(tables[0]) && frh[7] == FR_ACT_TO_TBL &&
                   frh[4] == tables[count] && msg_u32(h, 12, FRA_TABLE, 0) == tables[count] &&
                   msg_u32(h, 12, FRA_PRIORITY, 0) == priorities[count]
               ? 1
               : -1;
}

/** The IPv4 address `text` in network order, as netlink carries it. */
static unsigned ip4(const char *text)
{
    struct in_addr a;

    inet_pton(AF_INET, text, &a);
    return a.s_addr;
}

/** Give the interface `index` the address `text`/24: as `req_ask`. */
static int addr_add(int index, const char *text)
{
    unsigned char ifa[8] = {AF_INET, 24};
    struct req r;

    memcpy(ifa + 4, &index, sizeof(index));
    req_start(&r, RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, ifa, sizeof(ifa));
    req_u32(&r, IFA_LOCAL, ip4(text));
    return req_ask(&r);
}

/** Add the route to `dst`/16 by the interface `oif` to `table`: as
 * `req_ask`. */
static int route_add(unsigned table, const char *dst, int oif)
{
    unsigned char rtm[12] = {AF_INET, 16, 0, 0, 0, RTPROT_BOOT, RT_SCOPE_LINK, RTN_UNICAST};
    struct req r;

    rtm[4] = (unsigned char)table;
    req_start(&r, RTM_NEWROUTE, NLM_F_CREATE | NLM_F_EXCL, rtm, sizeof(rtm));
    req_u32(&r, RTA_DST, ip4(dst));
    req_u32(&r, RTA_OIF, (unsigned)oif);
    req_u32(&r, RTA_TABLE, table);
    return req_ask(&r);
}

/** Add the rule of priority 100 that looks in table 52: as `req_ask`. */
static int rule_add(void)
{
    unsigned char frh[12] = {AF_INET, 0, 0, 0, TABLE_VPN, RTPROT_BOOT, 0, FR_ACT_TO_TBL};
    struct req r;

    req_start(&r, RTM_NEWRULE, NLM_F_CREATE | NLM_F_EXCL, frh, sizeof(frh));
    req_u32(&r, FRA_PRIORITY, 100);
    req_u32(&r, FRA_TABLE, TABLE_VPN);
    return req_ask(&r);
}

/** `ip route get` of `dst`: the interface of its route and in `*table` its
 * table, or -1 for none. */
static int route_oif(const char *dst, unsigned *table)
{
    unsigned char rtm[12] = {AF_INET, 32};
    unsigned buf[512] = {0};
    struct nlmsghdr *h = (struct nlmsghdr *)buf;
    struct req r;
    int n;

    req_start(&r, RTM_GETROUTE, 0, rtm, sizeof(rtm));
    req_u32(&r, RTA_DST, ip4(dst));
    if (send(nl, &r, r.h.nlmsg_len, 0) != (ssize_t)r.h.nlmsg_len) {
        return -1;
    }
    n = (int)recv(nl, buf, sizeof(buf), 0);
    if (n < (int)sizeof(*h) + 12 || h->nlmsg_type != RTM_NEWROUTE) {
        return -1;
    }
    *table = msg_u32(h, 12, RTA_TABLE, 0);
    return (int)msg_u32(h, 12, RTA_OIF, 0);
}

/** Move the interface `index` to the network namespace of the process
 * `pid` when `how` is IFLA_NET_NS_PID, or of the descriptor `pid` for
 * IFLA_NET_NS_FD: as `req_ask`. */
static int move(int index, int how, int pid)
{
    unsigned char ifi[16] = {AF_UNSPEC};
    struct req r;

    memcpy(ifi + 4, &index, sizeof(index));
    req_start(&r, RTM_NEWLINK, 0, ifi, sizeof(ifi));
    req_u32(&r, how, (unsigned)pid);
    return req_ask(&r);
}

/* ------------------------------------------------------------------ */
/* Interfaces.                                                        */
/* ------------------------------------------------------------------ */

/** Make the TUN `name` with IFF_NO_PI, kept with TUNSETPERSIST for
 * `persist`: the descriptor, or -1. */
static int tun_open(const char *name, int persist)
{
    struct ifreq ifr;
    int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK);

    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
    ifr.ifr_flags = (short)(TUN_IFF_TUN | TUN_IFF_NO_PI);
    if (fd < 0 || ioctl(fd, TUNSETIFF, &ifr) != 0 ||
        (persist && ioctl(fd, TUNSETPERSIST, 1UL) != 0)) {
        if (fd >= 0) {
            close(fd);
        }
        return -1;
    }
    return fd;
}

/** Set the interface `name` up with SIOCSIFFLAGS: 0, or -1. */
static int set_up(const char *name)
{
    struct ifreq ifr;
    int s = socket(AF_INET, SOCK_DGRAM, 0), rc = -1;

    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
    if (s >= 0 && ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
        ifr.ifr_flags = (short)(ifr.ifr_flags | IFF_UP);
        rc = ioctl(s, SIOCSIFFLAGS, &ifr);
    }
    if (s >= 0) {
        close(s);
    }
    return rc;
}

/** Whether the file `path` holds `needle`. */
static int file_has(const char *path, const char *needle)
{
    static char text[8192];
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

/** A UDP socket bound to any address at PORT, that does not block, or
 * -1. */
static int udp_any(void)
{
    struct sockaddr_in me;
    int u = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);

    memset(&me, 0, sizeof(me));
    me.sin_family = AF_INET;
    me.sin_port = htons(PORT);
    if (u >= 0 && bind(u, (struct sockaddr *)&me, sizeof(me)) != 0) {
        close(u);
        u = -1;
    }
    return u;
}

/** Write into the TUN `fd` a UDP datagram from 10.77.0.2 to 10.77.0.1 at
 * PORT carrying "nsok", with no UDP checksum: 0, or -1. */
static int udp_inject(int fd)
{
    unsigned char p[32] = {0x45, 0, 0, 32, 0, 1, 0, 0, 64, IPPROTO_UDP};
    unsigned sum = 0, i;

    inet_pton(AF_INET, "10.77.0.2", p + 12);
    inet_pton(AF_INET, "10.77.0.1", p + 16);
    for (i = 0; i < 20; i += 2) {
        sum += (unsigned)(p[i] << 8 | p[i + 1]);
    }
    while (sum >> 16) {
        sum = (sum & 0xffffu) + (sum >> 16);
    }
    p[10] = (unsigned char)(~sum >> 8);
    p[11] = (unsigned char)~sum;
    p[20] = 5555 >> 8;
    p[21] = 5555 & 0xff;
    p[22] = PORT >> 8;
    p[23] = PORT & 0xff;
    p[25] = 12;
    memcpy(p + 28, "nsok", 4);
    return write(fd, p, sizeof(p)) == (ssize_t)sizeof(p) ? 0 : -1;
}

/** Make the three operations of ping(2) to this machine, by 127.0.0.1 and
 * ::1: how many were answered, or -1 when one failed otherwise than with
 * ENETUNREACH, whose errno is left. */
static int pings(void)
{
    static const int ops[] = {SC_PING, SC_PING_DATA, SC_PING6};
    unsigned long args[3][4] = {{0x7f000001ul}, {0x7f000001ul, 56, 64}, {0, 0, 56, 64}};
    unsigned i;
    int n = 0;

    args[2][0] = (unsigned long)&in6addr_loopback;
    for (i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        if (syscall(SYS_PINGCALL, ops[i], args[i]) >= 0) {
            n++;
        } else if (errno != ENETUNREACH) {
            return -1;
        }
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* The two halves.                                                    */
/* ------------------------------------------------------------------ */

/** Tell the parent the result of a part: held when `why` is NULL, else
 * failed for `why` with errno. */
static void tell(const char *why, int index)
{
    struct result res;

    memset(&res, 0, sizeof(res));
    res.ok = why == 0;
    res.index = index;
    if (why) {
        snprintf(res.why, sizeof(res.why), "%s: errno %d", why, errno);
    }
    if (write(up_fd[1], &res, sizeof(res)) != (ssize_t)sizeof(res)) {
        _exit(2);
    }
}

/** Wait for the parent's go, a number it passes: the number, and the end
 * of the child when the parent has gone. */
static int wait_go(void)
{
    int v;

    if (read(down_fd[0], &v, sizeof(v)) != (ssize_t)sizeof(v)) {
        _exit(2);
    }
    return v;
}

/** The child's half of `ns-tun`: vpn0, in its namespace alone. */
static const char *child_tun(int *fd, int *index)
{
    *fd = tun_open("vpn0", 0);
    *index = (int)if_nametoindex("vpn0");
    if (*fd < 0 || *index <= 0) {
        return "TUNSETIFF made no vpn0 in the child's namespace";
    }
    if (dump_count(RTM_GETLINK, 0, 0) != 2) {
        return "the child's link dump did not list lo and vpn0 alone";
    }
    if (!file_has("/proc/net/dev", "vpn0:") || file_has("/proc/net/dev", "eth0:")) {
        return "the child's /proc/net/dev did not list vpn0 without eth0";
    }
    if (!file_has("/proc/net/dev", "lo:") || access("/sys/class/net/vpn0", F_OK) != 0 ||
        access("/sys/class/net/lo", F_OK) != 0 || access("/sys/class/net/eth0", F_OK) == 0) {
        return "the child's lo was not in /proc/net/dev and /sys/class/net beside vpn0";
    }
    return 0;
}

/** The child's halves of `ns-addr` and `ns-route`, told in turn. */
static void child_routes(int index)
{
    unsigned table = 0;

    if (addr_add(index, "10.77.0.1") != 0 || set_up("vpn0") != 0) {
        tell("vpn0 did not take 10.77.0.1/24 and go up", index);
    } else {
        tell(dump_count(RTM_GETADDR, addr_is, ip4("10.77.0.1")) == 1
                 ? 0
                 : "the child's address dump did not have 10.77.0.1",
             index);
    }
    wait_go();
    if (route_add(TABLE_MAIN, "10.78.0.0", index) != 0 || rule_add() != 0 ||
        route_add(TABLE_VPN, "10.79.0.0", index) != 0) {
        tell("the child's routes and rule were not added", index);
    } else if (route_oif("10.78.1.1", &table) != index || table != TABLE_MAIN ||
               route_oif("10.79.1.1", &table) != index || table != TABLE_VPN) {
        tell("ip route get in the child did not take vpn0 by its tables", index);
    } else {
        tell(dump_count(RTM_GETRULE, rule_at, AF_INET) == 4
                 ? 0
                 : "ip rule in the child did not list its rule between Linux's three",
             index);
    }
    wait_go();
}

/** The child's halves of `ns-move` and `ns-gone`. */
static void child_moves(void)
{
    char path[64];
    int index = wait_go(), ns, gone;

    snprintf(path, sizeof(path), "/proc/%d/ns/net", (int)getppid());
    ns = open(path, O_RDONLY);
    if ((int)if_nametoindex("mv0") != index) {
        tell("mv0 was not in the child's namespace by its index", index);
    } else if (ns < 0 || move(index, IFLA_NET_NS_FD, ns) != 0 || if_nametoindex("mv0") != 0) {
        tell("IFLA_NET_NS_FD did not move mv0 back", index);
    } else {
        tell(0, index);
    }
    wait_go();
    gone = tun_open("gone0", 1);
    if (gone >= 0) {
        close(gone);
    }
    tell(gone < 0 || if_nametoindex("gone0") == 0 || if_nametoindex("mv1") == 0
             ? "gone0 or mv1 was not in the child's namespace"
             : 0,
         0);
}

/** The child: its namespace and its half of each part. */
static void child(void)
{
    const char *why;
    int fd, index, u;

    close(up_fd[0]);
    close(down_fd[1]);
    if (unshare(CLONE_NEWNET) != 0 ||
        (nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE)) < 0) {
        tell("no network namespace of the child's own", 0);
        _exit(2);
    }
    why = child_tun(&fd, &index);
    tell(why, index);
    wait_go();
    if (why) {
        _exit(2);
    }
    child_routes(index);
    u = udp_any();
    if (u < 0 || udp_inject(fd) != 0) {
        tell("the datagram was not written into vpn0", index);
    } else {
        char got[8];

        tell(recv(u, got, sizeof(got), MSG_DONTWAIT) == 4 && memcmp(got, "nsok", 4) == 0
                 ? 0
                 : "the datagram written into vpn0 did not reach the child's socket",
             index);
    }
    wait_go();
    tell(pings() == 0 ? 0 : "an operation of ping(2) was not ENETUNREACH in the child", index);
    wait_go();
    child_moves();
    _exit(0);
}

/** Begin the part `id` and take the child's result of it: 1 when the child
 * told one, 0 when it has gone. */
static int hear(const char *id, struct result *res)
{
    part = id;
    report_part(id);
    if (read(up_fd[0], res, sizeof(*res)) != (ssize_t)sizeof(*res)) {
        errno = 0;
        miss("the child told nothing");
        return 0;
    }
    res->why[sizeof(res->why) - 1] = 0;
    if (!res->ok) {
        printf("NETNSMUSL FAIL (%s: %s)\n", id, res->why);
        report_miss(res->why);
        failures++;
    }
    return 1;
}

/** Let the child go on, passing `v`. */
static void go(int v)
{
    if (write(down_fd[1], &v, sizeof(v)) != (ssize_t)sizeof(v)) {
        miss("the child could not be told to go on");
    }
}

/** The parent's halves of `ns-tun`, `ns-addr` and `ns-route`: 0, or -1
 * when the child has gone. */
static int parent_routes(int *u)
{
    struct result res;
    unsigned table = 0;
    int fd;

    if (!hear("ns-tun", &res)) {
        return -1;
    }
    fd = tun_open("vpn0", 0);
    if (if_nametoindex("vpn0") == (unsigned)res.index || fd < 0) {
        miss("the first namespace saw the child's vpn0 or could not make its own");
    }
    if (fd >= 0) {
        close(fd);
    }
    go(0);
    if (!res.ok || !hear("ns-addr", &res)) {
        return -1;
    }
    if (dump_count(RTM_GETADDR, addr_is, ip4("10.77.0.1")) != 0) {
        miss("the first namespace's address dump had the child's address");
    }
    go(0);
    if (!hear("ns-route", &res)) {
        return -1;
    }
    if (dump_count(RTM_GETROUTE, route_is, ip4("10.78.0.0")) != 0 ||
        dump_count(RTM_GETROUTE, route_is, ip4("10.79.0.0")) != 0 ||
        dump_count(RTM_GETRULE, rule_is, 100) != 0 || route_oif("10.79.1.1", &table) == res.index) {
        miss("the first namespace had the child's routes or rule");
    }
    *u = udp_any();
    go(0);
    return 0;
}

/** The parent's halves of `ns-deliver`, `ns-ping` and `ns-move`: the
 * child's pid passed on. 0, or -1 when the child has gone. */
static int parent_moves(int pid, int u)
{
    struct result res;
    char got[8];
    int fd, index;

    if (!hear("ns-deliver", &res)) {
        return -1;
    }
    if (u < 0 || recv(u, got, sizeof(got), MSG_DONTWAIT) != -1 || errno != EAGAIN) {
        miss("the first namespace's socket took the child's datagram");
    }
    go(0);
    if (!hear("ns-ping", &res)) {
        return -1;
    }
    if (pings() != 3) {
        miss("an operation of ping(2) was not answered in the first namespace");
    }
    fd = tun_open("mv0", 0);
    index = (int)if_nametoindex("mv0");
    if (fd < 0 || move(index, IFLA_NET_NS_PID, pid) != 0 || if_nametoindex("mv0") != 0) {
        miss("IFLA_NET_NS_PID did not move mv0 into the child's namespace");
    }
    if (move((int)if_nametoindex("lo"), IFLA_NET_NS_PID, pid) != -EINVAL) {
        miss("moving lo was not EINVAL");
    }
    go(0);
    go(index);
    if (!hear("ns-move", &res)) {
        return -1;
    }
    if ((int)if_nametoindex("mv0") != index) {
        miss("mv0 was not back in the first namespace by its index");
    }
    if (fd >= 0) {
        close(fd);
    }
    return 0;
}

/** The parent's half of `ns-gone`: the child's pid passed on. */
static void parent_gone(int pid)
{
    struct result res;
    char buf[64];
    int fd = tun_open("mv1", 0), status = 0, again;

    if (fd < 0 || move((int)if_nametoindex("mv1"), IFLA_NET_NS_PID, pid) != 0) {
        miss("mv1 was not moved into the child's namespace");
    }
    go(0);
    if (!hear("ns-gone", &res)) {
        return;
    }
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        miss("the child did not end well");
    }
    if (fd >= 0 && (read(fd, buf, sizeof(buf)) != -1 || errno != EBADFD)) {
        miss("the descriptor of mv1 did not read EBADFD once its namespace ended");
    }
    if (if_nametoindex("mv1") != 0 || if_nametoindex("gone0") != 0 || if_nametoindex("vpn0") != 0) {
        miss("an interface of the ended namespace was in the first");
    }
    again = tun_open("mv1", 0);
    if (again < 0) {
        miss("mv1 could not be made again");
    }
    if (again >= 0) {
        close(again);
    }
    if (fd >= 0) {
        close(fd);
    }
}

/** Fail each part from `from` on, which the child's end kept from
 * running. */
static void not_reached(const char *from)
{
    unsigned i;
    int on = 0;

    for (i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        on |= strcmp(parts[i], from) == 0;
        if (on && (!part || strcmp(parts[i], part) != 0)) {
            part = parts[i];
            report_part(parts[i]);
            report_miss("the child ended before this part");
            failures++;
        }
    }
}

int main(int argc, char **argv, char **envp)
{
    int pid, u = -1;

    probe_args(argc, argv);
    report_begin(report_case(envp, "guest.default.netnsmusl"));
    nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (nl < 0 || pipe(up_fd) != 0 || pipe(down_fd) != 0 || (pid = fork()) < 0) {
        printf("NETNSMUSL FAIL (setup: errno %d)\n", errno);
        not_reached("ns-tun");
        report_finish();
        return 1;
    }
    if (pid == 0) {
        child();
    }
    close(up_fd[1]);
    close(down_fd[0]);
    if (parent_routes(&u) != 0) {
        not_reached(part);
    } else if (parent_moves(pid, u) != 0) {
        not_reached(part);
    } else {
        parent_gone(pid);
    }
    report_finish();
    close(down_fd[1]);
    waitpid(pid, 0, WNOHANG);
    if (u >= 0) {
        close(u);
    }
    if (failures) {
        return 1;
    }
    printf("NETNSMUSL OK\n");
    return 0;
}
