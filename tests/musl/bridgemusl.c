/**
 * bridgemusl: check an Ethernet bridge as a host of containers makes one
 * through NETLINK_ROUTE: the bridge bm0 in the first network namespace,
 * with the host ends of veth pairs as its ports and their peers in two
 * namespaces of the probe's own, its MTU and address, which follow its
 * ports', datagrams between the containers and to the bridge, the
 * addresses it learns, its forwarding database, and its removal.
 *
 * The probe makes namespaces C1 and C2 with unshare(2), keeps a descriptor
 * of each and of the first, and goes between them with setns(2), with a
 * netlink socket made in each. A frame crosses a pair through the loopback
 * backlog, which the return of the sending call drains, so what a send
 * causes, ARP's exchange and the bridge's forwarding included, is done
 * when it returns.
 *
 * Each part is one assertion of etude's report (probe_report.h), for the
 * case ETUDE_CASE names, and a failed part does not stop the next:
 *
 * `bridge-make`: a RTM_NEWLINK of kind bridge makes bm0, which reports the
 * kind, the MTU 1500 and a unicast address of its own with the locally
 * administered bit; a second bm0 is EEXIST, a bridge with a spanning tree
 * EOPNOTSUPP, and moving bm0 to C1 EINVAL. Up with no ports, it is not
 * running.
 *
 * `bridge-ports`: with the pairs bh1 and bc1 (bc1 in C1, bh1 of MTU
 * 1400), bh2 and bc2 (bc2 in C2) and bh3 and bc3, all made with addresses
 * of their own, IFLA_MASTER makes bh1, bh2 and bh3 ports of bm0, which
 * report bm0's index in IFLA_MASTER and the kind bridge in
 * IFLA_INFO_SLAVE_KIND; bm0 takes the least MTU, 1400, and the lowest
 * address, bh2's, and runs once its ports do. `lo` as a port is EINVAL and
 * bm0 as its own ELOOP.
 *
 * `bridge-udp`: with 10.92.0.1/24 on bm0, 10.92.0.2/24 on bc1 and
 * 10.92.0.3/24 on bc2, a UDP datagram from C1 reaches C2 and its answer
 * comes back, and one from C1 reaches the first namespace by the bridge.
 *
 * `bridge-learn`: a datagram from C1 to C2 does not leave by bh3, whose
 * peer bc3 sees no frame sent to another station, while the ARP broadcast
 * C1 sends for an address no one has does.
 *
 * `bridge-fdb`: a RTM_GETNEIGH dump of family AF_BRIDGE lists bc1's and
 * bc2's addresses as learned behind bh1 and bh2 and the ports' own as
 * permanent, each with bm0's index in NDA_MASTER; an `ifinfomsg` that names
 * bh1 lists bh1's rows alone.
 *
 * `bridge-leave`: a RTM_SETLINK with IFLA_MASTER 0 takes bh2 out: it
 * reports no bridge, bm0's rows of bh2 go, and bm0 takes the lowest address
 * left, bh1's; given an address by RTM_SETLINK, bm0 keeps it when bh2
 * joins again; and with bh1's MTU raised to 1500, bm0's follows.
 *
 * `bridge-del`: when C1 ends, bh1 goes with its pair and bm0 has no row of
 * it; a RTM_DELLINK of bm0 removes it, and bh2 stays with no bridge.
 *
 * It prints "BRIDGEMUSL OK" and exits 0 when every part held, or prints
 * "BRIDGEMUSL FAIL (part: detail: errno N)" for each failed part and exits
 * 1. It removes what it made on every path, and only that: an interface of
 * the first namespace whose making failed, as EEXIST fails for one there
 * already, is not the probe's, and the parts that would use it are failed
 * untried.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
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
#define NETLINK_ROUTE        0
#define NLM_F_REQUEST        0x001
#define NLM_F_MULTI          0x002
#define NLM_F_ACK            0x004
#define NLM_F_ROOT           0x100
#define NLM_F_MATCH          0x200
#define NLM_F_EXCL           0x200
#define NLM_F_CREATE         0x400
#define NLMSG_ERROR          2
#define NLMSG_DONE           3
#define RTM_NEWLINK          16
#define RTM_DELLINK          17
#define RTM_GETLINK          18
#define RTM_SETLINK          19
#define RTM_NEWADDR          20
#define RTM_NEWNEIGH         28
#define RTM_GETNEIGH         30
#define IFA_LOCAL            2
#define IFA_ADDRESS          1
#define IFLA_ADDRESS         1
#define IFLA_IFNAME          3
#define IFLA_MTU             4
#define IFLA_MASTER          10
#define IFLA_LINKINFO        18
#define IFLA_NET_NS_FD       28
#define IFLA_INFO_KIND       1
#define IFLA_INFO_DATA       2
#define IFLA_INFO_SLAVE_KIND 4
#define IFLA_BR_STP_STATE    5
#define VETH_INFO_PEER       1
#define NDA_LLADDR           2
#define NDA_MASTER           9
#define NUD_REACHABLE        0x02
#define NUD_PERMANENT        0x80
#define NLA_F_NESTED         0x8000
#define ETH_P_IP             0x0800
#define ETH_P_ARP            0x0806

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
    int index, master;
    unsigned flags, mtu;
    unsigned char mac[6];
    char kind[16], slave_kind[16];
};

/* A row of a bridge's forwarding database. */
struct fdb {
    int index, master;
    unsigned state;
    unsigned char mac[6];
};

/* The rows a dump reads at most. */
#define FDB_MAX 64

static int first = -1, c1 = -1, c2 = -1; /* the namespaces' descriptors */
static int nl_first = -1, nl_c1 = -1, nl_c2 = -1;
static unsigned seq = 1; /* the next request's sequence number */
static int failures;     /* the parts that failed */
static const char *part; /* the part under way */
static int part_failed;  /* whether the part under way has failed */

/* The interfaces of the first namespace the probe made and has not removed,
 * by these bits: the pairs by their host ends. */
#define MADE_BM0   1u
#define MADE_BM9   2u
#define MADE_BH1   4u
#define MADE_BH2   8u
#define MADE_BH3   16u
#define MADE_PORTS (MADE_BH1 | MADE_BH2 | MADE_BH3)
static unsigned made;

static const unsigned char mac_c1[6] = {2, 0x92, 0, 0, 0, 2};
static const unsigned char mac_c2[6] = {2, 0x92, 0, 0, 0, 3};
static const unsigned char mac_c3[6] = {2, 0x92, 0, 0, 0, 4};
static const unsigned char mac_h1[6] = {2, 0x92, 0, 0, 0, 0x21};
static const unsigned char mac_h2[6] = {2, 0x92, 0, 0, 0, 0x11};
static const unsigned char mac_h3[6] = {2, 0x92, 0, 0, 0, 0x31};
static const unsigned char mac_br[6] = {2, 0x92, 0, 0, 0, 0xfe};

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
    printf("BRIDGEMUSL FAIL (%s: %s)\n", part, why);
    report_miss(why);
    if (!part_failed) {
        failures++;
    }
    part_failed = 1;
}

/** Begin the part `name`, which uses the interfaces of the bits `need`: 1,
 * or 0 once the part has failed untried, when the probe did not make them. */
static int begin_with(const char *name, unsigned need)
{
    begin(name);
    if ((made & need) != need) {
        errno = 0;
        miss("not tried, since the interfaces it uses were not made");
        return 0;
    }
    return 1;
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

/** Ask on `sock` for the bridge `name`, with a spanning tree when `stp`:
 * as `req_ask`. */
static int bridge_add(int sock, const char *name, int stp)
{
    unsigned info, data, on = 1;
    struct req r;

    link_req(&r, RTM_NEWLINK, NLM_F_CREATE | NLM_F_EXCL, name, 0, 0);
    info = req_attr(&r, IFLA_LINKINFO | NLA_F_NESTED, 0, 0);
    req_attr(&r, IFLA_INFO_KIND, "bridge", 7);
    if (stp) {
        data = req_attr(&r, IFLA_INFO_DATA | NLA_F_NESTED, 0, 0);
        req_attr(&r, IFLA_BR_STP_STATE, &on, 4);
        req_end(&r, data);
    }
    req_end(&r, info);
    return req_ask(sock, &r);
}

/* One end of a veth pair asked for: its name, MTU and address, 0 for the
 * kernel's MTU, and the descriptor of its namespace, -1 for the asker's. */
struct end {
    const char *name;
    unsigned mtu;
    const unsigned char *mac;
    int ns;
};

/** Append to `r` the attributes of the end `e`. */
static void end_attrs(struct req *r, const struct end *e)
{
    req_attr(r, IFLA_IFNAME, e->name, (unsigned)strlen(e->name) + 1);
    if (e->mtu) {
        req_attr(r, IFLA_MTU, &e->mtu, 4);
    }
    req_attr(r, IFLA_ADDRESS, e->mac, 6);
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
    int at = 0, n;

    while (at + 4 <= len) {
        memcpy(&ra, a + at, sizeof(ra));
        if (ra.rta_len < 4 || at + ra.rta_len > len) {
            return;
        }
        n = ra.rta_len - 4;
        if ((ra.rta_type & 0x3fff) == IFLA_INFO_KIND && n < (int)sizeof(out->kind)) {
            memcpy(out->kind, a + at + 4, (size_t)n);
        } else if ((ra.rta_type & 0x3fff) == IFLA_INFO_SLAVE_KIND &&
                   n < (int)sizeof(out->slave_kind)) {
            memcpy(out->slave_kind, a + at + 4, (size_t)n);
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
        } else if (ra.rta_type == IFLA_MASTER) {
            memcpy(&out->master, m + at + 4, 4);
        } else if (ra.rta_type == IFLA_ADDRESS && ra.rta_len == 10) {
            memcpy(out->mac, m + at + 4, 6);
        } else if ((ra.rta_type & 0x3fff) == IFLA_LINKINFO) {
            link_info(m + at + 4, ra.rta_len - 4, out);
        }
    }
    return 0;
}

/** The index of the interface `name` of `sock`'s namespace, or 0. */
static int link_index(int sock, const char *name)
{
    struct link l;

    return link_get(sock, name, &l) == 0 ? l.index : 0;
}

/** Make the interface `name` of `sock`'s namespace a port of the bridge
 * of index `master`, or with 0 of none: as `req_ask`. */
static int link_master(int sock, const char *name, int master)
{
    struct req r;

    link_req(&r, RTM_SETLINK, 0, name, 0, 0);
    req_attr(&r, IFLA_MASTER, &master, 4);
    return req_ask(sock, &r);
}

/** Move the interface `name` of `sock`'s namespace to that of the
 * descriptor `ns`: as `req_ask`. */
static int link_move(int sock, const char *name, int ns)
{
    struct req r;

    link_req(&r, RTM_SETLINK, 0, name, 0, 0);
    req_attr(&r, IFLA_NET_NS_FD, &ns, 4);
    return req_ask(sock, &r);
}

/** Give the interface `name` of `sock`'s namespace the IPv4 address
 * `text`/24: as `req_ask`. */
static int addr_add(int sock, const char *name, const char *text)
{
    unsigned char ifa[8] = {AF_INET, 24};
    unsigned char a[4];
    int index = link_index(sock, name);
    struct req r;

    memcpy(ifa + 4, &index, sizeof(index));
    inet_pton(AF_INET, text, a);
    req_start(&r, RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, ifa, sizeof(ifa));
    req_attr(&r, IFA_LOCAL, a, 4);
    req_attr(&r, IFA_ADDRESS, a, 4);
    return req_ask(sock, &r);
}

/** Set the interface `name` of `sock`'s namespace up: as `req_ask`. */
static int link_up(int sock, const char *name)
{
    struct req r;

    link_req(&r, RTM_SETLINK, 0, name, IFF_UP, IFF_UP);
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

/** Read the row of the RTM_NEWNEIGH `m` of `len` bytes into `out`: 1, or 0
 * for a row of another family. */
static int fdb_row(const unsigned char *m, int len, struct fdb *out)
{
    struct rtattr ra;
    int at;

    memset(out, 0, sizeof(*out));
    if (len < 28 || m[16] != AF_BRIDGE) {
        return 0;
    }
    memcpy(&out->index, m + 20, 4);
    out->state = (unsigned)(m[24] | m[25] << 8);
    for (at = 28; at + 4 <= len; at += (ra.rta_len + 3) & ~3) {
        memcpy(&ra, m + at, sizeof(ra));
        if (ra.rta_len < 4 || at + ra.rta_len > len) {
            break;
        }
        if (ra.rta_type == NDA_LLADDR && ra.rta_len == 10) {
            memcpy(out->mac, m + at + 4, 6);
        } else if (ra.rta_type == NDA_MASTER && ra.rta_len == 8) {
            memcpy(&out->master, m + at + 4, 4);
        }
    }
    return 1;
}

/** Dump the forwarding databases on `nl_first` into `rows`, at most
 * FDB_MAX: with `port` 0 by an `ndmsg` alone, else by an `ifinfomsg` that
 * names the port of index `port`. Returns the rows read, or -1. */
static int fdb_dump(int port, struct fdb *rows)
{
    static unsigned buf[4096];
    unsigned char *m = (unsigned char *)buf;
    unsigned char ifi[16] = {AF_BRIDGE};
    struct nlmsghdr h;
    struct req r;
    int n = 0, len, at;

    memcpy(ifi + 4, &port, 4);
    req_start(&r, RTM_GETNEIGH, NLM_F_ROOT | NLM_F_MATCH, ifi, port ? 16 : 12);
    if (send(nl_first, &r, r.h.nlmsg_len, 0) != (ssize_t)r.h.nlmsg_len) {
        return -1;
    }
    for (;;) {
        len = (int)recv(nl_first, buf, sizeof(buf), 0);
        for (at = 0; at + 16 <= len; at += (int)((h.nlmsg_len + 3) & ~3u)) {
            memcpy(&h, m + at, sizeof(h));
            if (h.nlmsg_len < 16 || at + (int)h.nlmsg_len > len) {
                return -1;
            }
            if (h.nlmsg_type == NLMSG_DONE) {
                return n;
            }
            if (h.nlmsg_type == NLMSG_ERROR) {
                return -1;
            }
            if (h.nlmsg_type == RTM_NEWNEIGH && n < FDB_MAX &&
                fdb_row(m + at, (int)h.nlmsg_len, &rows[n])) {
                n++;
            }
        }
        if (len <= 0) {
            return -1;
        }
    }
}

/** Whether the `n` rows at `rows` hold `mac` behind the interface of index
 * `index`, of the bridge of index `master`, in the state `state`. */
static int fdb_has(const struct fdb *rows, int n, const unsigned char *mac, int index, int master,
                   unsigned state)
{
    int i;

    for (i = 0; i < n; i++) {
        if (memcmp(rows[i].mac, mac, 6) == 0 && rows[i].index == index &&
            rows[i].master == master && rows[i].state == state) {
            return 1;
        }
    }
    return 0;
}

/** Whether any of the `n` rows at `rows` is behind the interface of index
 * `index`. */
static int fdb_any(const struct fdb *rows, int n, int index)
{
    int i;

    for (i = 0; i < n && rows[i].index != index; i++) {
    }
    return i < n;
}

/* ------------------------------------------------------------------ */
/* Interfaces, datagrams and frames.                                  */
/* ------------------------------------------------------------------ */

/** Set the MTU of `name` in the current namespace: 0, or -1. */
static int set_mtu(const char *name, int mtu)
{
    struct ifreq ifr;
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), rc;

    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
    ifr.ifr_mtu = mtu;
    rc = s >= 0 ? ioctl(s, SIOCSIFMTU, &ifr) : -1;
    if (s >= 0) {
        close(s);
    }
    return rc;
}

/** A UDP socket of the namespace of the descriptor `ns` bound to
 * `ip`:`port`, its reads not blocking: the descriptor, or -1. The caller
 * is back in the first namespace. */
static int udp_bound(int ns, const char *ip, int port)
{
    struct sockaddr_in a;
    int s = -1;

    if (enter(ns) == 0) {
        s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    }
    enter(first);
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

/** Send 100 bytes of `fill` from `s` to `ip`:`port`: 0, or -1. */
static int udp_send(int s, const char *ip, int port, int fill)
{
    unsigned char d[100];
    struct sockaddr_in a;

    memset(d, fill, sizeof(d));
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    inet_pton(AF_INET, ip, &a.sin_addr);
    return sendto(s, d, sizeof(d), 0, (struct sockaddr *)&a, sizeof(a)) == (ssize_t)sizeof(d) ? 0
                                                                                              : -1;
}

/** Whether `s` holds a datagram of 100 bytes of `fill` from `ip`, which it
 * takes. */
static int udp_got(int s, const char *ip, int fill)
{
    unsigned char d[200];
    struct sockaddr_in from;
    socklen_t flen = sizeof(from);
    char text[INET_ADDRSTRLEN];
    int n = (int)recvfrom(s, d, sizeof(d), 0, (struct sockaddr *)&from, &flen), i;

    if (n != 100 || !inet_ntop(AF_INET, &from.sin_addr, text, sizeof(text)) ||
        strcmp(text, ip) != 0) {
        return 0;
    }
    for (i = 0; i < n && d[i] == (unsigned char)fill; i++) {
    }
    return i == n;
}

/** Close the descriptor `*fd` if open and mark it closed. */
static void shut(int *fd)
{
    if (*fd >= 0) {
        close(*fd);
    }
    *fd = -1;
}

/** A packet socket of the current namespace for the EtherType `type` on
 * the interface `name`, its reads not blocking: the descriptor, or -1. */
static int tap(const char *name, int type)
{
    struct sockaddr_ll a;
    int s = socket(AF_PACKET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, htons(type));

    memset(&a, 0, sizeof(a));
    a.sll_family = AF_PACKET;
    a.sll_protocol = htons((unsigned short)type);
    a.sll_ifindex = (int)if_nametoindex(name);
    if (s >= 0 && (a.sll_ifindex == 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) != 0)) {
        close(s);
        s = -1;
    }
    return s;
}

/** The frames waiting on the packet socket `s` whose type is `pkttype`,
 * all of them taken. */
static int tapped(int s, int pkttype)
{
    unsigned char d[2000];
    struct sockaddr_ll from;
    socklen_t flen = sizeof(from);
    int n = 0;

    while (recvfrom(s, d, sizeof(d), 0, (struct sockaddr *)&from, &flen) >= 0) {
        n += from.sll_pkttype == pkttype;
        flen = sizeof(from);
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* The parts.                                                         */
/* ------------------------------------------------------------------ */

/** The part `bridge-make`, as the head of this file says. */
static void bridge_make(void)
{
    struct link b;
    int rc;

    begin("bridge-make");
    if (bridge_add(nl_first, "bm0", 0) != 0) {
        miss("bm0 was not made");
        return;
    }
    made |= MADE_BM0;
    if (link_get(nl_first, "bm0", &b) != 0) {
        miss("bm0 was made but cannot be read");
        return;
    }
    if (strcmp(b.kind, "bridge") != 0 || b.mtu != 1500 || (b.mac[0] & 3) != 2) {
        miss("bm0 is not a bridge of MTU 1500 with a local unicast address");
    }
    if (bridge_add(nl_first, "bm0", 0) != -EEXIST) {
        miss("a second bm0 was not EEXIST");
    }
    if ((rc = bridge_add(nl_first, "bm9", 1)) == 0) {
        made |= MADE_BM9;
    }
    if (rc != -EOPNOTSUPP || link_index(nl_first, "bm9")) {
        miss("a bridge with a spanning tree was not EOPNOTSUPP");
    }
    if (link_move(nl_first, "bm0", c1) != -EINVAL) {
        miss("moving bm0 to C1 was not EINVAL");
    }
    if (link_up(nl_first, "bm0") != 0 || link_get(nl_first, "bm0", &b) != 0 ||
        !(b.flags & IFF_UP) || (b.flags & IFF_RUNNING)) {
        miss("bm0 with no ports is not up and stopped");
    }
}

/** Make the pair of the ends `host` and `peer`, whose namespace's netlink
 * socket is `nl`, as the bit `bit` of `made`, join `host` to bm0 and bring
 * both up. Returns 0, or -1 with the part missed. */
static int port_make(const struct end *host, const struct end *peer, int nl, unsigned bit)
{
    int br = link_index(nl_first, "bm0");

    if (veth_add(nl_first, host, peer) != 0) {
        miss("a pair was not made");
        return -1;
    }
    made |= bit;
    if (link_master(nl_first, host->name, br) != 0) {
        miss("a port did not join bm0");
    } else if (link_up(nl_first, host->name) != 0 || link_up(nl, peer->name) != 0) {
        miss("a pair did not come up");
    } else {
        return 0;
    }
    return -1;
}

/** The part `bridge-ports`. */
static void bridge_ports(void)
{
    const struct end h1 = {"bh1", 1400, mac_h1, -1}, p1 = {"bc1", 0, mac_c1, c1};
    const struct end h2 = {"bh2", 0, mac_h2, -1}, p2 = {"bc2", 0, mac_c2, c2};
    const struct end h3 = {"bh3", 0, mac_h3, -1}, p3 = {"bc3", 0, mac_c3, -1};
    struct link b, p;
    int br = link_index(nl_first, "bm0");

    if (!begin_with("bridge-ports", MADE_BM0)) {
        return;
    }
    if (!br || port_make(&h1, &p1, nl_c1, MADE_BH1) != 0 ||
        port_make(&h2, &p2, nl_c2, MADE_BH2) != 0 || port_make(&h3, &p3, nl_first, MADE_BH3) != 0) {
        return;
    }
    if (link_get(nl_first, "bh1", &p) != 0 || p.master != br ||
        strcmp(p.slave_kind, "bridge") != 0) {
        miss("bh1 does not report bm0 as its bridge");
    }
    if (link_get(nl_first, "bm0", &b) != 0 || b.mtu != 1400 || memcmp(b.mac, mac_h2, 6) != 0) {
        miss("bm0 did not take the least MTU and the lowest address");
    } else if (!(b.flags & IFF_RUNNING)) {
        miss("bm0 does not run with its ports running");
    }
    if (link_master(nl_first, "lo", br) != -EINVAL) {
        miss("lo as a port was not EINVAL");
    }
    if (link_master(nl_first, "bm0", br) != -ELOOP) {
        miss("bm0 as its own port was not ELOOP");
    }
}

/** The part `bridge-udp`. */
static void bridge_udp(void)
{
    int a, b, h;

    if (!begin_with("bridge-udp", MADE_BM0 | MADE_PORTS)) {
        return;
    }
    if (addr_add(nl_first, "bm0", "10.92.0.1") != 0 || addr_add(nl_c1, "bc1", "10.92.0.2") != 0 ||
        addr_add(nl_c2, "bc2", "10.92.0.3") != 0) {
        miss("the addresses were not given");
        return;
    }
    a = udp_bound(c1, "10.92.0.2", 9200);
    b = udp_bound(c2, "10.92.0.3", 9201);
    h = udp_bound(first, "10.92.0.1", 9202);
    if (a < 0 || b < 0 || h < 0) {
        miss("the sockets were not made");
    } else if (udp_send(a, "10.92.0.3", 9201, 0x5a) != 0 || !udp_got(b, "10.92.0.2", 0x5a)) {
        miss("a datagram from C1 did not reach C2");
    } else if (udp_send(b, "10.92.0.2", 9200, 0xa5) != 0 || !udp_got(a, "10.92.0.3", 0xa5)) {
        miss("the answer from C2 did not come back");
    } else if (udp_send(a, "10.92.0.1", 9202, 0x3c) != 0 || !udp_got(h, "10.92.0.2", 0x3c)) {
        miss("a datagram from C1 did not reach the bridge's address");
    }
    shut(&a);
    shut(&b);
    shut(&h);
}

/** The part `bridge-learn`. */
static void bridge_learn(void)
{
    int a, b, ip, arp;

    if (!begin_with("bridge-learn", MADE_BM0 | MADE_PORTS)) {
        return;
    }
    a = udp_bound(c1, "10.92.0.2", 9203);
    b = udp_bound(c2, "10.92.0.3", 9204);
    ip = tap("bc3", ETH_P_IP);
    arp = tap("bc3", ETH_P_ARP);
    if (a < 0 || b < 0 || ip < 0 || arp < 0) {
        miss("the sockets were not made");
    } else {
        tapped(ip, PACKET_OTHERHOST);
        tapped(arp, PACKET_BROADCAST);
        if (udp_send(a, "10.92.0.3", 9204, 0x11) != 0 || !udp_got(b, "10.92.0.2", 0x11)) {
            miss("a datagram from C1 did not reach C2");
        } else if (tapped(ip, PACKET_OTHERHOST) != 0) {
            miss("a datagram to a learned address left by bh3");
        }
        (void)udp_send(a, "10.92.0.9", 9204, 0x22);
        if (tapped(arp, PACKET_BROADCAST) < 1) {
            miss("C1's ARP broadcast did not leave by bh3");
        }
    }
    shut(&a);
    shut(&b);
    shut(&ip);
    shut(&arp);
}

/** The part `bridge-fdb`. */
static void bridge_fdb(void)
{
    static struct fdb rows[FDB_MAX];
    int br = link_index(nl_first, "bm0"), h1 = link_index(nl_first, "bh1");
    int h2 = link_index(nl_first, "bh2"), n, i;

    if (!begin_with("bridge-fdb", MADE_BM0 | MADE_PORTS)) {
        return;
    }
    n = fdb_dump(0, rows);
    if (n < 0) {
        miss("the dump failed");
        return;
    }
    if (!fdb_has(rows, n, mac_c1, h1, br, NUD_REACHABLE) ||
        !fdb_has(rows, n, mac_c2, h2, br, NUD_REACHABLE)) {
        miss("bc1's and bc2's addresses are not learned behind bh1 and bh2");
    }
    if (!fdb_has(rows, n, mac_h1, h1, br, NUD_PERMANENT) ||
        !fdb_has(rows, n, mac_h2, h2, br, NUD_PERMANENT)) {
        miss("the ports' own addresses are not permanent");
    }
    n = fdb_dump(h1, rows);
    for (i = 0; i < n && rows[i].index == h1; i++) {
    }
    if (n < 2 || i < n) {
        miss("a dump for bh1 did not list bh1's rows alone");
    }
}

/** The part `bridge-leave`. */
static void bridge_leave(void)
{
    static struct fdb rows[FDB_MAX];
    int br = link_index(nl_first, "bm0"), h2 = link_index(nl_first, "bh2"), n;
    struct link b, p;

    if (!begin_with("bridge-leave", MADE_BM0 | MADE_PORTS)) {
        return;
    }
    if (link_master(nl_first, "bh2", 0) != 0 || link_get(nl_first, "bh2", &p) != 0 || p.master) {
        miss("bh2 did not leave bm0");
    }
    n = fdb_dump(0, rows);
    if (n < 0 || fdb_any(rows, n, h2)) {
        miss("bm0 kept rows of bh2");
    }
    if (link_get(nl_first, "bm0", &b) != 0 || memcmp(b.mac, mac_h1, 6) != 0) {
        miss("bm0 did not take the lowest address left");
    }
    if (link_mac(nl_first, "bm0", mac_br) != 0 || link_master(nl_first, "bh2", br) != 0 ||
        link_get(nl_first, "bm0", &b) != 0 || memcmp(b.mac, mac_br, 6) != 0) {
        miss("bm0 did not keep the address given it");
    }
    if (set_mtu("bh1", 1500) != 0 || link_get(nl_first, "bm0", &b) != 0 || b.mtu != 1500) {
        miss("bm0's MTU did not follow bh1's");
    }
}

/** The part `bridge-del`, which ends C1. */
static void bridge_del(void)
{
    static struct fdb rows[FDB_MAX];
    int h1 = link_index(nl_first, "bh1"), n;
    struct link p;

    if (!begin_with("bridge-del", MADE_BM0 | MADE_PORTS)) {
        return;
    }
    shut(&nl_c1);
    shut(&c1);
    n = fdb_dump(0, rows);
    if (link_index(nl_first, "bh1") || n < 0 || fdb_any(rows, n, h1)) {
        miss("bh1 or its rows stayed after C1 ended");
    } else {
        made &= ~MADE_BH1;
    }
    if (link_del(nl_first, "bm0") != 0) {
        miss("bm0 was not removed");
        return;
    }
    made &= ~MADE_BM0;
    if (link_index(nl_first, "bm0")) {
        miss("bm0 was not removed");
    } else if (link_get(nl_first, "bh2", &p) != 0 || p.master) {
        miss("bh2 did not stay with no bridge");
    }
}

/** Remove the interfaces of the first namespace that the probe made and a
 * failed part left there, and no other. */
static void tidy(void)
{
    static const char *const names[] = {"bm0", "bm9", "bh1", "bh2", "bh3"};
    unsigned i;

    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (made & (1u << i)) {
            link_del(nl_first, names[i]);
        }
    }
    made = 0;
}

/** Make a namespace of the probe's own and come back to the first: its
 * descriptor in `*ns` and a netlink socket of it in `*nl`. */
static void make_ns(int *ns, int *nl)
{
    if (unshare(CLONE_NEWNET) == 0) {
        *ns = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
        *nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
        enter(first);
    }
}

/** Check bridge operation across network namespaces. Takes the common
 * probe arguments and returns 0 on success or 1 when a check fails. */
int main(int argc, char **argv, char **envp)
{
    probe_args(argc, argv);
    report_begin(report_case(envp, "guest.default.bridgemusl"));
    first = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
    nl_first = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (first >= 0) {
        make_ns(&c1, &nl_c1);
        make_ns(&c2, &nl_c2);
    }
    if (first < 0 || c1 < 0 || c2 < 0 || nl_first < 0 || nl_c1 < 0 || nl_c2 < 0) {
        begin("bridge-make");
        miss("the namespaces or their netlink sockets were not had");
    } else {
        bridge_make();
        bridge_ports();
        bridge_udp();
        bridge_learn();
        bridge_fdb();
        bridge_leave();
        bridge_del();
    }
    tidy();
    report_finish();
    if (failures) {
        return 1;
    }
    printf("BRIDGEMUSL OK\n");
    return 0;
}
