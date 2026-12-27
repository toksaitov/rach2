/*
 * netlink.c: AF_NETLINK sockets, as netlink.h describes them: the reading of
 * requests, the changes they ask for, and the answers, built from the
 * interface records, the IPv4 and IPv6 route tables, the ARP and neighbour
 * caches and the sockets.
 */

#include "../../svctimer.h"
#include "netlink.h"
#include "sockfilter.h"
#include "genetlink.h"
#include "socket.h"
#include "../net.h"
#include "../netif.h"
#include "../netconf.h"
#include "../driver/netdev.h"
#include "../arp/arp.h"
#include "../ip/ip.h"
#include "../ip6/ip6.h"
#include "../ip6/nd6.h"
#include "../ip6/route6.h"
#include "../rule.h"
#include "../tcp/tcp.h"
#include "../../ipc/unix.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../proc/ns.h"
#include "../../proc/process.h"
#include "../../proc/refusal.h"
#include "../../proc/wait_queue.h"
#include "../../timer.h"

/* The message header, and the types and flags of Linux's uapi netlink.h and
 * rtnetlink.h that the answers use. */
#define NLMSG_HDRLEN  16
#define NLMSG_NOOP    1
#define NLMSG_ERROR   2
#define NLMSG_DONE    3
#define NLM_F_REQUEST 0x001u
#define NLM_F_MULTI   0x002u
#define NLM_F_ACK     0x004u
#define NLM_F_REPLACE 0x100u
#define NLM_F_EXCL    0x200u
#define NLM_F_DUMP    0x300u
#define NLM_F_CREATE  0x400u
#define RTM_NEWLINK   16
#define RTM_DELLINK   17
#define RTM_GETLINK   18
#define RTM_SETLINK   19
#define RTM_NEWADDR   20
#define RTM_DELADDR   21
#define RTM_GETADDR   22
#define RTM_NEWROUTE  24
#define RTM_DELROUTE  25
#define RTM_GETROUTE  26
#define RTM_NEWNEIGH  28
#define RTM_DELNEIGH  29
#define RTM_GETNEIGH  30
#define RTM_NEWRULE   32
#define RTM_DELRULE   33
#define RTM_GETRULE   34
#define RTM_NEWQDISC  36
#define RTM_GETQDISC  38

/* The configuration of an interface, which `ip netconf` asks for. */
#define RTM_NEWNETCONF 80
#define RTM_GETNETCONF 82

/* A neighbour discovery option the kernel leaves to a program (RFC 8106's
 * RDNSS and DNSSL), the `struct nduseroptmsg` before it, and the attribute
 * that gives the router's address after it. */
#define RTM_NEWNDUSEROPT  68
#define NDUSEROPT_MSG_LEN 16
#define NDUSEROPT_SRCADDR 1
#define ND_ROUTER_ADVERT  134

/* The multicast groups of NETLINK_ROUTE that notifications go to, Linux's
 * RTNLGRP_ numbers; a socket is in group N when bit N - 1 of its groups is
 * set, by bind or by NETLINK_ADD_MEMBERSHIP. */
#define RTNLGRP_LINK           1
#define RTNLGRP_IPV4_IFADDR    5
#define RTNLGRP_IPV4_ROUTE     7
#define RTNLGRP_IPV4_RULE      8
#define RTNLGRP_IPV6_IFADDR    9
#define RTNLGRP_IPV6_ROUTE     11
#define RTNLGRP_IPV6_RULE      19
#define RTNLGRP_ND_USEROPT     20
#define GROUP_BIT(g)           (1u << ((g) - 1))
/* The group of NETLINK_KOBJECT_UEVENT the kernel's uevents go to; udev
 * sends its own, after its rules, to group 2. */
#define NL_UEVENT_GROUP_KERNEL 1u
#define WATCH_GROUPS                                                                            \
    (GROUP_BIT(RTNLGRP_LINK) | GROUP_BIT(RTNLGRP_IPV4_IFADDR) | GROUP_BIT(RTNLGRP_IPV4_ROUTE) | \
     GROUP_BIT(RTNLGRP_IPV6_IFADDR) | GROUP_BIT(RTNLGRP_IPV6_ROUTE))

/* The options of SOL_NETLINK that change something here. */
#define NETLINK_ADD_MEMBERSHIP  1
#define NETLINK_DROP_MEMBERSHIP 2
#define NETLINK_NO_ENOBUFS      5
#define NETLINK_CAP_ACK         10
#define NETLINK_EXT_ACK         11

/* Attributes of a link, an address and a route. */
#define IFLA_ADDRESS         1
#define IFLA_BROADCAST       2
#define IFLA_IFNAME          3
#define IFLA_MTU             4
#define IFLA_LINK            5
#define IFLA_MASTER          10
#define IFLA_STATS           7
#define IFLA_OPERSTATE       16
#define IFLA_LINKMODE        17
#define IFLA_STATS64         23
#define IFLA_LINKINFO        18
#define IFLA_NET_NS_PID      19
#define IFLA_NET_NS_FD       28
#define IFLA_INFO_KIND       1
#define IFLA_INFO_DATA       2
#define IFLA_INFO_SLAVE_KIND 4
#define IFA_ADDRESS          1
#define IFA_LOCAL            2
#define IFA_LABEL            3
#define IFA_BROADCAST        4
#define IFA_CACHEINFO        6
#define IFA_FLAGS            8
#define IFA_RT_PRIORITY      9
#define IFA_F_NOPREFIXROUTE  0x200u
#define IFA_PROTO            11
#define RTA_DST              1
#define RTA_OIF              4
#define RTA_GATEWAY          5
#define RTA_PREFSRC          7
#define RTA_PRIORITY         6
#define RTA_CACHEINFO        12
#define RTA_TABLE            15
#define RTA_MARK             16
#define RTA_PREF             20
#define NDA_DST              1
#define NDA_LLADDR           2
#define NDA_IFINDEX          8
#define NDA_MASTER           9
#define NTF_PROXY            0x08u
#define NTF_ROUTER           0x80u

/* Attributes of an interface's configuration, and the indexes Linux gives
 * the configuration of all interfaces and the default for new ones. */
#define NETCONFA_IFINDEX                     1
#define NETCONFA_FORWARDING                  2
#define NETCONFA_RP_FILTER                   3
#define NETCONFA_IGNORE_ROUTES_WITH_LINKDOWN 6
#define NETCONFA_IFINDEX_ALL                 0xFFFFFFFFu
#define NETCONFA_IFINDEX_DEFAULT             0xFFFFFFFEu

#define IFF_LOWER_UP      0x10000u
#define IF_OPER_UP        6
#define IF_OPER_DORMANT   5
#define IF_OPER_DOWN      2
#define IF_OPER_UNKNOWN   0
#define IFA_F_PERMANENT   0x80u
#define IFA_F_SECONDARY   0x01u
#define RT_SCOPE_UNIVERSE 0
#define RT_SCOPE_LINK     253
#define RT_TABLE_MAIN     254
#define RT_TABLE_DEFAULT  253
#define RT_TABLE_LOCAL    255
#define RT_SCOPE_HOST     254
#define RTN_LOCAL         2
#define RTN_BROADCAST     3
#define RTM_F_CLONED      0x200u
#define RT_TABLE_COMPAT   252

/* The attributes of a rule, Linux's fib_rules.h; the header of a rule is
 * the 12 bytes of an rtmsg, its action in the place of the type. */
#define FRA_DST                1
#define FRA_SRC                2
#define FRA_IIFNAME            3
#define FRA_GOTO               4
#define FRA_PRIORITY           6
#define FRA_FWMARK             10
#define FRA_FLOW               11
#define FRA_TUN_ID             12
#define FRA_SUPPRESS_IFGROUP   13
#define FRA_SUPPRESS_PREFIXLEN 14
#define FRA_TABLE              15
#define FRA_FWMASK             16
#define FRA_OIFNAME            17
#define FRA_L3MDEV             19
#define FRA_UID_RANGE          20
#define FRA_PROTOCOL           21
#define FRA_IP_PROTO           22
#define FRA_SPORT_RANGE        23
#define FRA_DPORT_RANGE        24
#define FRA_DSCP               25
#define FRA_FLOWLABEL          26
#define FRA_FLOWLABEL_MASK     27
#define FRA_SPORT_MASK         28
#define FRA_DPORT_MASK         29
#define FRA_DSCP_MASK          30
#define TCA_KIND               1
#define TC_H_ROOT              0xFFFFFFFFu
#define RTPROT_KERNEL          2
#define RTPROT_BOOT            3
#define RTN_UNICAST            1
#define NUD_REACHABLE          0x02u
#define NUD_PERMANENT          0x80u

/* The family of a bridge's forwarding database, Linux's AF_BRIDGE. */
#define AF_BRIDGE     7
#define RTPROT_STATIC 4

/* Linux's uapi sock_diag.h, inet_diag.h and unix_diag.h: the request type,
 * the sizes of the requests and the messages, the attributes, and the
 * states, which are TCP's numbers for every kind of socket. */
#define SOCK_DIAG_BY_FAMILY    20
#define AF_INET6               10
#define IPPROTO_RAW            255
#define DIAG_INET_REQ_LEN      56
#define DIAG_INET_MSG_LEN      72
#define DIAG_UNIX_REQ_LEN      24
#define DIAG_UNIX_MSG_LEN      16
#define INET_DIAG_REQ_PROTOCOL 3
#define INET_DIAG_INFO         2
#define INET_DIAG_CONG         4
#define INET_DIAG_PROTOCOL     10
#define TCP_INFO_LEN           104
#define TCPI_OPT_SACK          2
#define TCPI_OPT_WSCALE        4
#define DIAG_TIMER_RETRANS     1
#define DIAG_TIMER_TIMEWAIT    3
#define DIAG_TIMER_PROBE       4
#define DIAG_TICK_US           TICK_US
#define UNIX_DIAG_NAME         0
#define UNIX_DIAG_PEER         2
#define UNIX_DIAG_RQLEN        4
#define UNIX_DIAG_UID          7
#define UDIAG_SHOW_NAME        0x01u
#define UDIAG_SHOW_PEER        0x04u
#define UDIAG_SHOW_RQLEN       0x10u
#define UDIAG_SHOW_UID         0x40u
#define DIAG_ESTABLISHED       1
#define DIAG_CLOSE             7
#define DIAG_LISTEN            10

/* An answer datagram packs messages as Linux's dump does: up to
 * NL_DGRAM_GOOD bytes, Linux's NLMSG_GOODSIZE of a page less its buffer's
 * overhead, or, once the socket has read with a larger buffer, up to that
 * read's size and at most NL_DGRAM_MAX, Linux's 32 KB less the same
 * overhead. So a reader is never handed a datagram longer than its buffers
 * after the first: Chromium reads with 4096 bytes, BusyBox with 8192 and
 * iproute2 with 32768. A message is at most 512 bytes, a link's with its two
 * sets of counters among them, so a datagram holds seven at least. */
#define NL_DGRAM_GOOD 3776u
#define NL_DGRAM_MAX  (32768u - 320u)
#define NL_MSG_MAX    512u

/* Policy: the bytes of notifications a socket may have queued, unless it
 * set SO_RCVBUF, whose value then bounds them, as Linux's receive buffer,
 * 208 KiB by default, bounds them (`nl_queue_max`). One that would pass it
 * is dropped and the socket's next receive fails with ENOBUFS; one for which
 * there is no memory is late (`late_run`). An answer to a request is queued
 * whatever is there. */
#define NL_NOTIFY_QUEUE_MAX 65536u

/* A user option of a router advertisement as a message: the header, the
 * `nduseroptmsg`, the option, at most 255 units of 8 bytes, and the
 * router's address as an attribute. */
#define NL_USEROPT_MAX (NLMSG_HDRLEN + NDUSEROPT_MSG_LEN + 255u * 8u + 4u + 16u)

/* One queued datagram; its bytes follow the record. `group` is the
 * multicast group a notification went to, which the receiver's sockaddr_nl
 * gives as Linux does, and 0 for an answer. */
struct nl_dgram {
    struct nl_dgram *next;
    struct netlink_state *to; /* while `uevent_pass` makes the copies of one */
    uint32_t len;
    uint32_t group;
    uint32_t portid; /* the sender's port, 0 for the kernel */
    int32_t cred[3]; /* the sender's process, user and group ids */
};

struct nl_group {
    struct nl_group *next;
    uint32_t id;
};

/* The answer of a request while the thread `by` makes it (`netlink_answer`):
 * the datagrams it has so far, which the queue gets together. */
struct nl_answer {
    struct nl_answer *next;
    const process_t *by;
    struct nl_dgram *made, **end; /* oldest first, and the link after the last */
};

/* The part of a socket that is netlink's. The members set at its making,
 * `sock`, `protocol`, `seen` and `ns`, do not change; the others change under
 * net_lock, and are read in a bracket, or alone as one word. */
struct netlink_state {
    struct netlink_state *next; /* every netlink socket's, for the port ids */
    struct socket *sock;
    int protocol;
    /* The port id, and the multicast groups 1 to 32 as bits 0 to 31, which
     * the bind set and NETLINK_ADD_MEMBERSHIP adds to; `bound` is 1 once
     * there has been a bind. */
    uint32_t pid;
    uint32_t groups;
    int bound;
    uint32_t max_recv; /* the largest read so far, in bytes */
    /* Whether the socket was made in the first network namespace, whose
     * sockets alone are sent notifications, of its own interfaces. */
    int seen;
    /* The network namespace the socket was made in, with a reference that
     * its close drops, as Linux's socket keeps its net: each request
     * written on it is answered there (`net_ns_lend`). */
    struct netns *ns;
    /* Whether a notification dropped for room is kept from failing the next
     * receive, NETLINK_NO_ENOBUFS. */
    int no_enobufs;
    int cap_ack, ext_ack;
    struct nl_group *extra_groups; /* memberships numbered above 32 */
    /* The datagrams queued, oldest first, answers and notifications, and
     * their bytes. The queue changes under net_lock, since the timer tick
     * and the receive path queue notifications. Their count is the socket's
     * `rq.count`, which a wait and a poll read. */
    struct nl_dgram *head, *tail;
    uint32_t queued;
    struct nl_answer *open; /* the answers being made, one a thread at most */
    uint32_t late;          /* the place, plus one, of the first late notice it is owed */
    /* The `group`, the sender's port and its ids of the datagram read last,
     * for the receive that read it, which has the socket. */
    uint32_t last_group;
    uint32_t last_portid;
    int32_t last_cred[3];
};

static struct netlink_state *states;

/** The bytes of notifications `st` may have queued: SO_RCVBUF's value when
 * the socket set it, else NL_NOTIFY_QUEUE_MAX. */
static uint32_t nl_queue_max(const struct netlink_state *st)
{
    return (st->sock->sockflags & SOCK_F_RCVBUF) ? (uint32_t)st->sock->rcvbuf : NL_NOTIFY_QUEUE_MAX;
}

/** Whether a notification of `len` bytes would take the queue of `st` past its
 * bound. */
static int queue_full(const struct netlink_state *st, uint32_t len)
{
    return st->queued > nl_queue_max(st) || len > nl_queue_max(st) - st->queued;
}

/** Give `st`, which misses a message, the error that its next receive returns,
 * unless it asked for NETLINK_NO_ENOBUFS, and wake its waiters, as Linux's
 * netlink_overrun does. The caller is in a `net_lock` bracket. */
static void queue_overrun(struct netlink_state *st)
{
    if (!st->no_enobufs) {
        st->sock->so_error = ENOBUFS;
        wq_wake(&st->sock->waiters, WQ_DATA | WQ_HANGUP | WQ_TELL(WQ_ERROR));
    }
}

/* What an answer lacks for want of memory (`failed`): nothing, a datagram for
 * the bytes in `buf`, or a message that was left out after that. */
enum { NL_WHOLE, NL_UNSENT, NL_CUT };

/* An answer being built: its finished datagrams, which the socket's queue
 * gets together once it is whole, the datagram so far, the request's sequence
 * number and the socket's port id, which every message of the answer
 * repeats, and whether the message that ends it is in it (`end_msg`). A
 * notification is built the same way, with `group` the group it goes to,
 * sequence number and port id 0, and no socket or datagram: each message goes
 * to the group's sockets as it is made, as a deletion when `del` is set. */
struct nl_build {
    struct socket *sock;
    uint8_t buf[NL_DGRAM_MAX];
    uint32_t cap; /* the most bytes a datagram of this answer holds */
    uint32_t len;
    uint32_t seq;
    uint32_t pid;
    int failed;
    int refused; /* it says that memory was short, and the request changed nothing */
    int ended;
    uint32_t group;
    int del;
    struct nl_dgram *made, **made_end; /* oldest first, and the link after the last */
};

/* The port ids handed to sockets bound with 0 after their process's first:
 * above 2^31, where no process id is. */
static uint32_t next_port = 0x80000000u;

/** Netlink's integers are in the host's order, which is little-endian on
 * x86; these store and load them at any alignment. */
static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, (uint16_t)v);
    put16(p + 2, (uint16_t)(v >> 16));
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)get16(p) | ((uint32_t)get16(p + 2) << 16);
}

/** The netlink state of `sock`, NULL once it is closed. */
static struct netlink_state *state_of(struct socket *sock)
{
    return (struct netlink_state *)sock->netlink;
}

/* The protocols other parts answer (`netlink_register_proto`), written
 * only at boot. */
static const struct netlink_proto *protos[NETLINK_PROTOS_MAX];
static int nprotos;

/** The registered protocol `protocol`, or NULL. */
static const struct netlink_proto *proto_of(int protocol)
{
    int i;

    for (i = 0; i < nprotos; i++) {
        if (protos[i]->protocol == protocol) {
            return protos[i];
        }
    }
    return 0;
}

int netlink_register_proto(const struct netlink_proto *proto)
{
    if (!proto || !proto->request || proto->protocol < 0 ||
        proto->protocol >= NETLINK_PROTO_LIMIT) {
        return -EINVAL;
    }
    if (proto->protocol == NETLINK_ROUTE || proto->protocol == NETLINK_SOCK_DIAG ||
        proto->protocol == NETLINK_KOBJECT_UEVENT || proto->protocol == NETLINK_GENERIC ||
        proto_of(proto->protocol)) {
        return -EEXIST;
    }
    if (nprotos == NETLINK_PROTOS_MAX) {
        return -ENOSPC;
    }
    protos[nprotos++] = proto;
    return 0;
}

int netlink_open(struct socket *sock, int protocol)
{
    struct netlink_state *st;
    uint32_t flags;

    if (protocol != NETLINK_ROUTE && protocol != NETLINK_SOCK_DIAG &&
        protocol != NETLINK_KOBJECT_UEVENT && protocol != NETLINK_GENERIC && !proto_of(protocol)) {
        return -EPROTONOSUPPORT;
    }
    st = kzalloc(sizeof(*st));
    if (!st) {
        return -ENOMEM;
    }
    st->protocol = protocol;
    st->sock = sock;
    st->seen = net_ns_seen();
    st->ns = current_proc ? (struct netns *)ns_of(current_proc, NS_NET) : &init_netns;
    if (protocol == NETLINK_NETFILTER && st->ns != &init_netns) {
        sock->ns = st->ns;
    }
    flags = net_lock();
    st->next = states;
    states = st;
    sock->netlink = st;
    net_unlock(flags);
    return 0;
}

void netlink_close(struct socket *sock)
{
    struct netlink_state *st = state_of(sock);
    struct netlink_state **link = &states;
    uint32_t flags;

    if (!st) {
        return;
    }
    /* Before the port is free, so that no request of a socket that is given the
     * port next comes before the release of this one. */
    if (st->protocol == NETLINK_GENERIC && st->pid) {
        genl_release(st->pid);
    } else if (st->pid && proto_of(st->protocol) && proto_of(st->protocol)->release) {
        proto_of(st->protocol)->release(st->pid);
    }
    flags = net_lock();
    while (*link && *link != st) {
        link = &(*link)->next;
    }
    if (*link) {
        *link = st->next;
    }
    sock->netlink = 0;
    sock->rq.count = 0;
    net_unlock(flags);
    ns_put(&st->ns->c);
    while (st->head) {
        struct nl_dgram *d = st->head;

        st->head = d->next;
        kfree(d);
    }
    while (st->extra_groups) {
        struct nl_group *g = st->extra_groups;

        st->extra_groups = g->next;
        kfree(g);
    }
    kfree(st);
}

static void watch_start(void);

/** Whether a netlink socket other than `self` is bound to port id `pid`.
 * The caller holds `net_lock`. */
static int port_taken(const struct netlink_state *self, uint32_t pid)
{
    const struct netlink_state *o;

    for (o = states; o; o = o->next) {
        if (o != self && o->protocol == self->protocol && o->bound && o->pid == pid) {
            return 1;
        }
    }
    return 0;
}

int netlink_bind(struct socket *sock, uint32_t pid, uint32_t groups)
{
    struct netlink_state *st = state_of(sock);
    uint32_t flags = net_lock();

    if (st->protocol == NETLINK_GENERIC) {
        unsigned i;

        for (i = 1; i <= 32; ++i) {
            if ((groups & GROUP_BIT(i)) && !genl_group_exists(i)) {
                net_unlock(flags);
                return -EINVAL;
            }
        }
    }
    if (st->bound && pid && st->pid != pid) {
        net_unlock(flags);
        return -EINVAL;
    }
    if (pid == 0 && st->bound) {
        pid = st->pid;
    }
    if (pid == 0) {
        pid = current_proc ? current_proc->tgid : 0;
        while (pid == 0 || port_taken(st, pid)) {
            pid = next_port++;
        }
    } else if (port_taken(st, pid)) {
        net_unlock(flags);
        return -EADDRINUSE;
    }
    st->pid = pid;
    st->groups = groups;
    st->bound = 1;
    watch_start();
    net_unlock(flags);
    return 0;
}

/** Bind `sock` as by `netlink_bind` with 0, keeping its groups, when it has
 * had no bind, in one bracket, so that no group joined meanwhile is lost. */
static void bind_unbound(struct socket *sock)
{
    const struct netlink_state *st = state_of(sock);
    uint32_t flags = net_lock();

    if (!st->bound) {
        (void)netlink_bind(sock, 0, st->groups);
    }
    net_unlock(flags);
}

uint32_t netlink_memberships(struct socket *sock, uint32_t *words, uint32_t max)
{
    const struct netlink_state *st = state_of(sock);
    const struct nl_group *g;
    uint32_t i, n, flags;

    for (i = 0; i < max; i++) {
        words[i] = 0;
    }
    flags = net_lock();
    n = st->groups != 0;
    if (max > 0) {
        words[0] = st->groups;
    }
    for (g = st->extra_groups; g; g = g->next) {
        i = (g->id - 1) / 32;
        if (i + 1 > n) {
            n = i + 1;
        }
        if (i < max) {
            words[i] |= 1u << ((g->id - 1) % 32);
        }
    }
    net_unlock(flags);
    return n;
}

int32_t netlink_setsockopt(struct socket *sock, int optname, int val, int optlen)
{
    struct netlink_state *st = state_of(sock);
    uint32_t flags;

    struct nl_group **link, *g;

    if (optname != NETLINK_ADD_MEMBERSHIP && optname != NETLINK_DROP_MEMBERSHIP &&
        optname != NETLINK_NO_ENOBUFS && optname != NETLINK_CAP_ACK && optname != NETLINK_EXT_ACK) {
        return 0;
    }
    if (optlen < 4 ||
        ((optname == NETLINK_ADD_MEMBERSHIP || optname == NETLINK_DROP_MEMBERSHIP) && val <= 0)) {
        return -EINVAL;
    }
    flags = net_lock();
    if (optname == NETLINK_NO_ENOBUFS) {
        st->no_enobufs = val != 0;
    } else if (optname == NETLINK_CAP_ACK) {
        st->cap_ack = val != 0;
    } else if (optname == NETLINK_EXT_ACK) {
        st->ext_ack = val != 0;
    } else if (st->protocol == NETLINK_GENERIC && !genl_group_exists((uint32_t)val)) {
        net_unlock(flags);
        return -EINVAL;
    } else if (val <= 32) {
        if (optname == NETLINK_ADD_MEMBERSHIP) {
            st->groups |= GROUP_BIT((uint32_t)val);
            watch_start();
        } else {
            st->groups &= ~GROUP_BIT((uint32_t)val);
        }
    } else {
        for (link = &st->extra_groups; *link && (*link)->id != (uint32_t)val;
             link = &(*link)->next) {
        }
        if (optname == NETLINK_DROP_MEMBERSHIP && *link) {
            g = *link;
            *link = g->next;
            kfree(g);
        } else if (optname == NETLINK_ADD_MEMBERSHIP && !*link) {
            g = kmalloc(sizeof(*g));
            if (!g) {
                net_unlock(flags);
                return -ENOMEM;
            }
            g->id = (uint32_t)val;
            g->next = 0;
            *link = g;
        }
    }
    net_unlock(flags);
    return 0;
}

void netlink_name(struct socket *sock, uint8_t *sa)
{
    const struct netlink_state *st = state_of(sock);
    uint32_t flags;

    bind_unbound(sock);
    k_memset(sa, 0, SOCKADDR_NL_LEN);
    put16(sa, AF_NETLINK);
    flags = net_enter();
    put32(sa + 4, st->pid);
    put32(sa + 8, st->groups);
    net_unlock(flags);
}

/** Make a copy of the `len` bytes at `data`, for `st`, as one datagram sent
 * to the multicast `group`, 0 for an answer, in `*made`; 0, or -ENOMEM. The
 * socket's filter (sockfilter.h) may drop the datagram, `*made` then NULL, or
 * keep only its first bytes, as Linux's sk_filter judges each answer and
 * notification. The caller holds net_lock. */
static int dgram_make(const struct netlink_state *st, const uint8_t *data, uint32_t len,
                      uint32_t group, struct nl_dgram **made)
{
    struct nl_dgram *d;

    *made = 0;
    if (st->sock->filter) {
        struct sock_filter_pkt pkt;
        uint32_t keep;

        k_memset(&pkt, 0, sizeof(pkt));
        pkt.data = data;
        pkt.len = len;
        keep = sock_filter_run(st->sock->filter, &pkt);
        if (keep == 0) {
            return 0;
        }
        len = keep < len ? keep : len;
    }
    d = kmalloc(sizeof(*d) + len);
    if (!d) {
        return -ENOMEM;
    }
    d->next = 0;
    d->len = len;
    d->group = group;
    d->portid = 0;
    d->cred[0] = d->cred[1] = d->cred[2] = 0;
    k_memcpy(d + 1, data, len);
    *made = d;
    return 0;
}

/** Queue the datagram `d`, on no list, on `st` and wake a reader. The caller
 * holds net_lock. */
static void dgram_queue(struct netlink_state *st, struct nl_dgram *d)
{
    if (st->tail) {
        st->tail->next = d;
    } else {
        st->head = d;
    }
    st->tail = d;
    st->queued += d->len;
    st->sock->rq.count++;
    wq_wake(&st->sock->waiters, WQ_DATA);
}

/** Make a datagram of the `len` bytes at `data`, as `dgram_make` does, and
 * queue it on `st`: 0, one its filter dropped counting as given, or -ENOMEM.
 * The caller holds net_lock. */
static int enqueue_group(struct netlink_state *st, const uint8_t *data, uint32_t len,
                         uint32_t group)
{
    struct nl_dgram *d;
    int rc = dgram_make(st, data, len, group, &d);

    if (d) {
        dgram_queue(st, d);
    }
    return rc;
}

/** Free the datagrams of the list `*made`, which no queue has. */
static void dgrams_free(struct nl_dgram **made)
{
    struct nl_dgram *d;

    while ((d = *made) != 0) {
        *made = d->next;
        kfree(d);
    }
}

/** Queue the datagrams of the list `*made` on `st`. The caller holds
 * net_lock. */
static void dgrams_queue(struct netlink_state *st, struct nl_dgram **made)
{
    struct nl_dgram *d;

    while ((d = *made) != 0) {
        *made = d->next;
        d->next = 0;
        dgram_queue(st, d);
    }
}

/** Add the datagram `d`, on no list, to the answer that the current thread
 * makes on `st`, or queue it when there is none. The caller holds net_lock. */
static void answer_add(struct netlink_state *st, struct nl_dgram *d)
{
    struct nl_answer *a;

    for (a = st->open; a && a->by != current_proc; a = a->next) {
    }
    if (a) {
        *a->end = d;
        a->end = &d->next;
    } else {
        dgram_queue(st, d);
    }
}

/** Queue a generic reply for the same socket and port that sent the request.
 * Copy data under net_lock; return 0 or a negative errno. */
int netlink_genl_reply(struct socket *sock, uint32_t portid, const uint8_t *data, unsigned len)
{
    return netlink_proto_reply(sock, portid, data, len);
}

/** Write `portid` into the header of each whole message of `d`, which a filter
 * may have cut. */
static void dgram_address(struct nl_dgram *d, uint32_t portid)
{
    uint8_t *copy = (uint8_t *)(d + 1);
    uint32_t at = 0;

    while (at + NLMSG_HDRLEN <= d->len) {
        uint32_t size = get32(copy + at);

        if (size < NLMSG_HDRLEN || size > d->len - at) {
            break;
        }
        put32(copy + at + 12, portid);
        at += (size + 3u) & ~3u;
    }
}

int netlink_proto_reply(struct socket *sock, uint32_t portid, const uint8_t *data, unsigned len)
{
    struct netlink_state *st = state_of(sock);
    struct nl_dgram *d = 0;
    uint32_t flags = net_lock();
    int rc = -ENOENT;

    if (st && (st->protocol == NETLINK_GENERIC || proto_of(st->protocol)) && st->pid == portid) {
        rc = len <= NL_DGRAM_MAX ? dgram_make(st, data, len, 0, &d) : -EMSGSIZE;
    }
    if (d) {
        dgram_address(d, portid);
        answer_add(st, d);
    }
    net_unlock(flags);
    return rc;
}

/*
 * Late notices: those that a listener has not got for want of memory. A notice
 * tells of a change that is made, often from a timer or a driver's worker, so
 * that nobody can wait for the memory. It is kept here instead, a record and
 * its bytes in the kernel's own room, in the order sent, and a timer gives it
 * once there is memory (`late_run`). A listener that is owed one gets those
 * after it from here too. The room holds about as many as a socket's own queue
 * may, so that a listener misses one only where it would with memory. All of it
 * is under net_lock.
 */
#define LATE_BYTES NL_NOTIFY_QUEUE_MAX

struct late_notice {
    uint32_t len;
    uint32_t group;
    uint32_t portid; /* of the one socket it is for, or 0 for the group's */
    int protocol;
};

static uint32_t late_room[LATE_BYTES / 4];
static uint32_t late_used; /* bytes */
static void late_run(void);
static struct svc_timer late_timer = NET_TIMER_INIT(late_run);

/** The bytes a late notice of `len` bytes takes, its record among them. */
static uint32_t late_size(uint32_t len)
{
    return (uint32_t)sizeof(struct late_notice) + ((len + 3u) & ~3u);
}

/** Keep the notice `n`, whose bytes are at `data`, for those who are owed it:
 * its place plus one, or 0 when there is no room. */
static uint32_t late_keep(const struct late_notice *n, const uint8_t *data)
{
    struct late_notice *kept = (struct late_notice *)(void *)(late_room + late_used / 4);
    uint32_t place = late_used + 1;

    if (late_size(n->len) > LATE_BYTES - late_used) {
        return 0;
    }
    if (late_used == 0) {
        svc_timer_in(&late_timer, MS_TO_TICKS(20));
    }
    *kept = *n;
    k_memcpy(kept + 1, data, n->len);
    late_used += late_size(n->len);
    return place;
}

/** Whether `st` is in the multicast group `group`. */
static int in_group(const struct netlink_state *st, uint32_t group)
{
    const struct nl_group *g = st->extra_groups;

    if (group <= 32) {
        return (st->groups & GROUP_BIT(group)) != 0;
    }
    while (g && g->id != group) {
        g = g->next;
    }
    return g != 0;
}

/** Give `st` the late notices it is owed until there is no memory for one. One
 * for which its queue is full it misses. */
static void late_give(struct netlink_state *st)
{
    uint32_t at = st->late - 1;

    while (at < late_used) {
        const struct late_notice *n = (const struct late_notice *)(void *)(late_room + at / 4);

        if (n->protocol == st->protocol &&
            (n->portid ? n->portid == st->pid : in_group(st, n->group))) {
            if (queue_full(st, n->len)) {
                queue_overrun(st);
            } else if (enqueue_group(st, (const uint8_t *)(n + 1), n->len, n->group) != 0) {
                break;
            }
        }
        at += late_size(n->len);
    }
    st->late = at < late_used ? at + 1 : 0;
}

/** The timer of the late notices: give what there is memory for, and try again
 * for as long as something is owed. */
static void late_run(void)
{
    struct netlink_state *st;
    int owed = 0;

    for (st = states; st; st = st->next) {
        if (st->late) {
            late_give(st);
        }
        owed |= st->late != 0;
    }
    if (owed) {
        svc_timer_in(&late_timer, MS_TO_TICKS(20));
    } else {
        late_used = 0;
    }
}

/** Queue the notice `n`, whose bytes are at `data`, on `st`, or keep it for the
 * socket when there is no memory: `*place` is its place once it is kept, 0
 * before. Returns 0, or -ENOBUFS when the socket misses it, its queue or the
 * room of the late notices being full. The caller holds net_lock. */
static int notice_give(struct netlink_state *st, const struct late_notice *n, const uint8_t *data,
                       uint32_t *place)
{
    if (!st->late) {
        if (queue_full(st, n->len)) {
            queue_overrun(st);
            return -ENOBUFS;
        }
        if (enqueue_group(st, data, n->len, n->group) == 0) {
            return 0;
        }
    }
    if (!*place) {
        *place = late_keep(n, data);
    }
    if (!*place) {
        queue_overrun(st);
        return -ENOBUFS;
    }
    if (!st->late) {
        st->late = *place;
    }
    return 0;
}

/** `group_send`, with net_lock held. */
static int group_give(int protocol, uint32_t group, const uint8_t *data, uint32_t len)
{
    struct netlink_state *st;
    struct late_notice n;
    uint32_t place = 0;
    int rc = 0;

    n.len = len;
    n.group = group;
    n.portid = 0;
    n.protocol = protocol;
    for (st = states; st; st = st->next) {
        if (st->protocol == protocol && st->seen && in_group(st, group) &&
            notice_give(st, &n, data, &place) != 0) {
            rc = -ENOBUFS;
        }
    }
    return rc;
}

/**
 * Send a copy of the `len` bytes at `data` to every socket of `protocol` of the
 * first network namespace that is in `group`. One whose queue is full misses
 * it and has its error set to ENOBUFS (`queue_overrun`); one for which no
 * memory is free gets it late (`late_run`). Returns 0, or -ENOBUFS when one
 * missed it. Takes net_lock; may run in an interrupt.
 */
static int group_send(int protocol, uint32_t group, const uint8_t *data, uint32_t len)
{
    uint32_t flags = net_lock();
    int rc = group_give(protocol, group, data, len);

    net_unlock(flags);
    return rc;
}

/** Deliver one generic datagram to all members, recording each overrun.
 * Membership and queue walks run under net_lock; return 0 or -ENOBUFS. */
int netlink_genl_multicast(uint32_t group, const uint8_t *data, unsigned len)
{
    return netlink_proto_multicast(NETLINK_GENERIC, group, data, len);
}

int netlink_proto_multicast(int protocol, uint32_t group, const uint8_t *data, unsigned len)
{
    return !group || len > NL_DGRAM_MAX ? -EMSGSIZE : group_send(protocol, group, data, len);
}

/** Queue one generic datagram for the socket bound to `portid`, as a family
 * sends an event to the one listener that asked for it. Return 0,
 * -ECONNREFUSED when no generic socket has that port, -EMSGSIZE, or -ENOBUFS
 * when its queue is full, which is also recorded on the socket. One for which
 * no memory is free gets it late, as a member of a group does. */
int netlink_genl_unicast(uint32_t portid, const uint8_t *data, unsigned len)
{
    return netlink_proto_unicast(NETLINK_GENERIC, portid, data, len);
}

int netlink_proto_unicast(int protocol, uint32_t portid, const uint8_t *data, unsigned len)
{
    struct netlink_state *st;
    struct late_notice n;
    uint32_t flags, place = 0;
    int rc = -ECONNREFUSED;

    if (len > NL_DGRAM_MAX) {
        return -EMSGSIZE;
    }
    n.len = len;
    n.group = 0;
    n.portid = portid;
    n.protocol = protocol;
    flags = net_lock();
    for (st = states; st && portid; st = st->next) {
        if (st->protocol == protocol && st->pid == portid) {
            rc = notice_give(st, &n, data, &place);
            break;
        }
    }
    net_unlock(flags);
    return rc;
}

/** Build Linux's error envelope, with optional echo and extended attributes.
 * req contains its complete bounded nlmsg_len bytes. Return delivery status. */
int netlink_ack(struct socket *sock, const uint8_t *req, int error, const char *detail,
                unsigned bad_offset)
{
    struct netlink_state *st = state_of(sock);
    struct nl_dgram *d = 0;
    struct genl_msg msg;
    unsigned echo, base, cap;
    uint8_t *buf;
    int rc;

    if (!st) {
        return -ENOENT;
    }
    echo = error && !st->cap_ack ? get32(req) : NLMSG_HDRLEN;
    base = (20u + echo + 3u) & ~3u;
    cap = base + 512u;
    buf = kzalloc(cap);
    if (!buf) {
        return -ENOMEM;
    }
    genl_msg_init(&msg, buf, cap);
    msg.len = base;
    put16(buf + 4, NLMSG_ERROR);
    put16(buf + 6, echo == NLMSG_HDRLEN ? 0x100u : 0);
    put32(buf + 8, get32(req + 8));
    put32(buf + 12, st->pid);
    put32(buf + 16, (uint32_t)error);
    k_memcpy(buf + 20, req, echo);
    if (st->ext_ack) {
        if (detail) {
            nla_put_string(&msg, 1, detail);
        }
        if (bad_offset) {
            nla_put_u32(&msg, 2, bad_offset);
        }
        if (msg.len > base) {
            put16(buf + 6, (uint16_t)(get16(buf + 6) | 0x200u));
        }
    }
    put32(buf, msg.len);
    {
        uint32_t flags = net_lock();

        rc = msg.error ? msg.error : dgram_make(st, buf, msg.len, 0, &d);
        if (d) {
            answer_add(st, d);
        }
        net_unlock(flags);
    }
    kfree(buf);
    return rc;
}

/** Begin the answer `a` that the current thread makes on `st`. */
static void answer_begin(struct netlink_state *st, struct nl_answer *a)
{
    uint32_t flags = net_lock();

    a->by = current_proc;
    a->made = 0;
    a->end = &a->made;
    a->next = st->open;
    st->open = a;
    net_unlock(flags);
}

/** Free what there is of the answer `a`, for one that starts afresh. */
static void answer_drop(struct nl_answer *a)
{
    dgrams_free(&a->made);
    a->end = &a->made;
}

/** End the answer `a` and queue on `st` what it has. */
static void answer_end(struct netlink_state *st, struct nl_answer *a)
{
    struct nl_answer **link;
    uint32_t flags = net_lock();

    for (link = &st->open; *link != a; link = &(*link)->next) {
    }
    *link = a->next;
    dgrams_queue(st, &a->made);
    net_unlock(flags);
}

/*
 * A request refused memory runs again by itself, once the thread has waited
 * for some (`refusal_wait`), for four seconds at most with the wait for its
 * acknowledgement's memory. The send does not, since the requests before it in
 * the send are done.
 */
int netlink_answer(struct netlink_request *r, int (*run)(struct netlink_request *r))
{
    struct netlink_state *st = state_of(r->sock);
    struct nl_answer a;
    uint64_t since = 0;
    int rc, sent = 0;

    if (!st) {
        return -ENOENT;
    }
    answer_begin(st, &a);
    do {
        call_refused_forget();
        answer_drop(&a);
        r->failed = r->req;
        r->detail = 0;
        r->bad = 0;
        rc = run(r);
    } while (rc == -ENOMEM && refusal_wait(&since));
    if (rc < 0) {
        answer_drop(&a);
    }
    if (rc) {
        do {
            call_refused_forget();
            sent = netlink_ack(r->sock, r->failed, rc < 0 ? rc : 0, r->detail, r->bad);
        } while (sent == -ENOMEM && refusal_wait(&since));
    }
    if (sent) {
        answer_drop(&a);
    }
    answer_end(st, &a);
    call_refused_forget();
    return sent;
}

/** Finish the datagram built so far, if it has anything, and start the next.
 * One that cannot be allocated leaves the answer NL_UNSENT with its bytes where
 * they are, so that this may be asked again. */
static void nl_flush(struct nl_build *b)
{
    struct nl_dgram *d;
    uint32_t flags;
    int rc;

    if (b->len == 0 || b->failed == NL_CUT) {
        return;
    }
    flags = net_lock();
    rc = dgram_make(state_of(b->sock), b->buf, b->len, 0, &d);
    net_unlock(flags);
    b->failed = rc ? NL_UNSENT : NL_WHOLE;
    if (rc) {
        return;
    }
    b->len = 0;
    if (d) {
        *b->made_end = d;
        b->made_end = &d->next;
    }
}

/** Free what there is of the answer, for one that starts afresh. */
static void nl_drop(struct nl_build *b)
{
    dgrams_free(&b->made);
    b->made_end = &b->made;
    b->len = 0;
    b->failed = NL_WHOLE;
    b->refused = 0;
}

/** Queue the finished datagrams on the socket, in one hold of net_lock. */
static void nl_give(struct nl_build *b)
{
    uint32_t flags = net_lock();

    dgrams_queue(state_of(b->sock), &b->made);
    b->made_end = &b->made;
    net_unlock(flags);
}

/** Send the message `msg` to the NETLINK_ROUTE sockets in group `group`
 * (`group_send`), each in a datagram of its own, as a notification: with no
 * flags and, for `del`, the type of the deletion, which is one past the type of
 * the addition for links, addresses, routes and neighbours. */
static void notify(uint32_t group, int del, uint8_t *msg)
{
    put16(msg + 6, 0);
    if (del) {
        put16(msg + 4, (uint16_t)(get16(msg + 4) + 1u));
    }
    (void)group_send(NETLINK_ROUTE, group, msg, get32(msg));
}

/** Start a message of `type` and `flags` in `msg`, NL_MSG_MAX bytes that
 * this zeroes, with the answer's sequence number and port id and `body`
 * bytes of body; returns where the body starts. */
static uint8_t *msg_start(const struct nl_build *b, uint8_t *msg, uint16_t type, uint16_t flags,
                          uint32_t body)
{
    k_memset(msg, 0, NL_MSG_MAX);
    put32(msg, NLMSG_HDRLEN + body);
    put16(msg + 4, type);
    put16(msg + 6, flags);
    put32(msg + 8, b->seq);
    put32(msg + 12, b->pid);
    return msg + NLMSG_HDRLEN;
}

/** Append attribute `type` of `len` bytes to the message `msg`, padded to
 * four, and add it to the message's length. */
static void msg_attr(uint8_t *msg, uint16_t type, const void *data, uint16_t len)
{
    uint32_t at = get32(msg);

    put16(msg + at, (uint16_t)(4 + len));
    put16(msg + at + 2, type);
    k_memcpy(msg + at + 4, data, len);
    put32(msg, at + ((4u + len + 3u) & ~3u));
}

/** A 32-bit attribute, in the host's order. */
static void msg_attr32(uint8_t *msg, uint16_t type, uint32_t v)
{
    uint8_t le[4];

    put32(le, v);
    msg_attr(msg, type, le, 4);
}

/** An IPv4 address attribute: the address in network order, as it goes on
 * the wire. */
static void msg_attr_ip(uint8_t *msg, uint16_t type, uint32_t ip)
{
    uint8_t be[4];

    be[0] = (uint8_t)(ip >> 24);
    be[1] = (uint8_t)(ip >> 16);
    be[2] = (uint8_t)(ip >> 8);
    be[3] = (uint8_t)ip;
    msg_attr(msg, type, be, 4);
}

/** Add the finished message `msg` to the answer, in a new datagram when the
 * current one has no room. An answer whose datagram could not be made takes
 * nothing more, and is NL_CUT. */
static void nl_append(struct nl_build *b, uint8_t *msg)
{
    uint32_t len = get32(msg);

    if (b->group != 0) {
        notify(b->group, b->del, msg);
        return;
    }
    if (b->len + len > b->cap) {
        nl_flush(b);
    }
    if (b->failed) {
        b->failed = NL_CUT;
        return;
    }
    k_memcpy(b->buf + b->len, msg, len);
    b->len += len;
}

/** The prefix length of the netmask `mask`: its leading one bits. */
static uint32_t prefix_of(uint32_t mask)
{
    uint32_t n = 0;

    while (n < 32 && (mask & (0x80000000u >> n))) {
        n++;
    }
    return n;
}

/* Userspace's link policy is separate from the driver's carrier state. */
struct link_policy {
    const struct netdev *dev;
    int index; /* distinguish a newly registered interface at a reused address */
    uint8_t mode, authorized;
};
static struct link_policy link_policies[NETDEV_MAX + 1];

/** Find the link policy of `nd`, allocating a slot only on change. The
 * caller holds net_lock. */
static struct link_policy *policy_of(const struct netdev *nd, int create)
{
    unsigned i;
    struct link_policy *empty = 0;

    for (i = 0; i < NETDEV_MAX + 1; ++i) {
        if (link_policies[i].dev == nd && link_policies[i].index == nd->index) {
            return &link_policies[i];
        }
        if (!link_policies[i].dev || !netdev_by_index(link_policies[i].index)) {
            empty = &link_policies[i];
        }
    }
    if (create && empty) {
        empty->dev = nd;
        empty->index = nd->index;
        empty->mode = 0;
        empty->authorized = 1;
        return empty;
    }
    return 0;
}

/** Derive operstate from administrative state, carrier and userspace policy.
 * A loss of carrier revokes an authorization in userspace link mode. */
static uint8_t operstate(const struct netdev *nd)
{
    uint32_t flags = net_lock();
    struct link_policy *p = policy_of(nd, 0);
    int running = nd->up && netdev_running(nd);
    uint8_t oper;

    if (p && !running) {
        p->authorized = (uint8_t)!p->mode;
    }
    oper = nd->loopback          ? IF_OPER_UNKNOWN
           : !running            ? IF_OPER_DOWN
           : p && !p->authorized ? IF_OPER_DORMANT
                                 : IF_OPER_UP;
    net_unlock(flags);
    return oper;
}

/** Read the userspace link mode under network exclusion. */
static uint8_t linkmode(const struct netdev *nd)
{
    uint32_t flags = net_lock();
    struct link_policy *p = policy_of(nd, 0);
    uint8_t mode = p ? p->mode : 0;

    net_unlock(flags);
    return mode;
}

/**
 * Append to `msg` what `nd`'s kind of link makes of it, as Linux's
 * rtnl_fill_ifinfo does: IFLA_LINK, the index of a veth's peer; IFLA_MASTER,
 * that of the bridge it is a port of; and IFLA_LINKINFO with the kind's name
 * in IFLA_INFO_KIND and its bridge's in IFLA_INFO_SLAVE_KIND, each a string
 * with its NUL. Nothing for an interface no kind made and no bridge holds.
 */
static void link_kind_attrs(uint8_t *msg, const struct netdev *nd)
{
    const struct netdev *peer = nd->link_kind && nd->link_kind->peer ? nd->link_kind->peer(nd) : 0;
    uint8_t info[4 + 2 * (4 + NETDEV_NAME_SIZE)];

    if (peer) {
        msg_attr32(msg, IFLA_LINK, (uint32_t)peer->index);
    }
    if (nd->master) {
        msg_attr32(msg, IFLA_MASTER, (uint32_t)nd->master->index);
    }
    if (!nd->link_kind && !nd->master) {
        return;
    }
    put32(info, 4);
    if (nd->link_kind) {
        msg_attr(info, IFLA_INFO_KIND, nd->link_kind->kind,
                 (uint16_t)(k_strlen(nd->link_kind->kind) + 1));
    }
    if (nd->master) {
        msg_attr(info, IFLA_INFO_SLAVE_KIND, nd->master->link_kind->kind,
                 (uint16_t)(k_strlen(nd->master->link_kind->kind) + 1));
    }
    msg_attr(msg, IFLA_LINKINFO, info + 4, (uint16_t)(get32(info) - 4));
}

/**
 * Append the message of the link `nd`, with `flags`. IFF_UP is `nd`'s own
 * state, as an administrator left it; IFF_RUNNING, IFF_LOWER_UP and the
 * operational state up also need its card to report its link up
 * (`netdev_running`), as on Linux, where a link that is down has neither
 * flag. `lo` reports the operational state unknown. Its counters, copied
 * inside `net_lock` (netdev.h), go whole in Linux's `struct
 * rtnl_link_stats64`, 25 eight-byte words, seven of which this interface
 * keeps: the packets, bytes and drops each way, and the receive errors.
 * iproute2 reads it first; without it iproute2 prints a counter that only
 * that set has, the drops for other hosts, from memory it never set. They
 * go again in `struct rtnl_link_stats`, 24 words of 32 bits, truncated to
 * their low halves as Linux truncates them.
 */
static void link_msg(struct nl_build *b, const struct netdev *nd, uint16_t flags)
{
    uint8_t msg[NL_MSG_MAX];
    uint8_t *ifi = msg_start(b, msg, RTM_NEWLINK, flags, 16);
    static const uint8_t broadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    int running = nd->up && netdev_running(nd);
    uint8_t oper = operstate(nd);
    uint8_t mode = linkmode(nd);
    uint32_t up = (nd->up ? IFF_UP : 0) | (running ? IFF_LOWER_UP : 0) |
                  (running && oper != IF_OPER_DORMANT ? IFF_RUNNING : 0);
    uint8_t stats[96];
    uint8_t stats64[200];
    /* rx_packets, tx_packets, rx_bytes, tx_bytes, rx_errors, tx_errors,
     * rx_dropped, tx_dropped: the first eight words of both sets. */
    uint64_t v[8];
    struct netdev_stats n;
    int i;

    put16(ifi + 2, (uint16_t)NETDEV_TYPE(nd));
    put32(ifi + 4, (uint32_t)nd->index);
    put32(ifi + 8, up | NETIF_KIND_FLAGS(nd));
    msg_attr(msg, IFLA_IFNAME, nd->name, (uint16_t)(k_strlen(nd->name) + 1));
    if (NETDEV_ADDR_LEN(nd)) {
        msg_attr(msg, IFLA_ADDRESS, nd->mac, 6);
        msg_attr(msg, IFLA_BROADCAST, nd->loopback ? nd->mac : broadcast, 6);
    }
    msg_attr32(msg, IFLA_MTU, nd->mtu);
    msg_attr(msg, IFLA_OPERSTATE, &oper, 1);
    msg_attr(msg, IFLA_LINKMODE, &mode, 1);
    link_kind_attrs(msg, nd);
    netdev_stats_read(nd, &n);
    v[0] = n.rx_packets;
    v[1] = n.tx_packets;
    v[2] = n.rx_bytes;
    v[3] = n.tx_bytes;
    v[4] = n.rx_errors;
    v[5] = 0;
    v[6] = n.rx_dropped;
    v[7] = n.tx_dropped;
    k_memset(stats, 0, sizeof(stats));
    k_memset(stats64, 0, sizeof(stats64));
    for (i = 0; i < 8; i++) {
        put32(stats + 4 * i, (uint32_t)v[i]);
        put32(stats64 + 8 * i, (uint32_t)v[i]);
        put32(stats64 + 8 * i + 4, (uint32_t)(v[i] >> 32));
    }
    msg_attr(msg, IFLA_STATS, stats, sizeof(stats));
    msg_attr(msg, IFLA_STATS64, stats64, sizeof(stats64));
    nl_append(b, msg);
}

/** Append a neighbour, the ARP cache's mapping `row`, on the interface of
 * index `index`. The cache keeps no age, so every mapping is reachable, but
 * for one set by hand as permanent. */
static void neigh_msg(struct nl_build *b, const struct arp_row *row, int index)
{
    uint8_t msg[NL_MSG_MAX];
    uint8_t *ndm = msg_start(b, msg, RTM_NEWNEIGH, NLM_F_MULTI, 12);

    ndm[0] = AF_INET;
    put32(ndm + 4, (uint32_t)index);
    put16(ndm + 8, row->permanent ? NUD_PERMANENT : NUD_REACHABLE);
    ndm[11] = RTN_UNICAST;
    msg_attr_ip(msg, NDA_DST, row->ip);
    msg_attr(msg, NDA_LLADDR, row->mac, 6);
    nl_append(b, msg);
}

/** Whether the interface name `name`, in an array of `cap` bytes, is the
 * `len` bytes at `text`, which may end at the name's NUL, run on past it, or
 * stop at its last letter, since a netlink string needs no terminator. */
static int same_name(const char *name, uint32_t cap, const char *text, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++) {
        if (i == cap || name[i] != text[i]) {
            return 0;
        }
        if (name[i] == '\0') {
            return 1;
        }
    }
    return len == cap || name[len] == '\0';
}

/** Whether `nd` is the interface of index `index`, or with that 0 of the
 * name of `name_len` bytes at `name`. */
static int link_is(const struct netdev *nd, uint32_t index, const char *name, uint32_t name_len)
{
    return nd && (index != 0 ? (uint32_t)nd->index == index
                             : name && same_name(nd->name, sizeof(nd->name), name, name_len));
}

/**
 * The interface a request for one link names, or NULL: by the index of its
 * `ifinfomsg`, or with that 0, by its IFLA_IFNAME attribute, which is how
 * `ip link show eth0` asks. `body` is the request's length past its header.
 * Only the interfaces of the caller's network namespace are found.
 */
static struct netdev *link_asked(const uint8_t *req, uint32_t body)
{
    const uint8_t *attr = req + NLMSG_HDRLEN + 16;
    const uint8_t *end = req + NLMSG_HDRLEN + body;
    uint32_t index = get32(req + NLMSG_HDRLEN + 4);
    const char *name = 0;
    uint32_t name_len = 0;
    int i, n = netdev_seen_count();

    while (index == 0 && attr + 4 <= end) {
        uint16_t len = get16(attr);

        if (len < 4 || attr + len > end) {
            break;
        }
        if (get16(attr + 2) == IFLA_IFNAME) {
            name = (const char *)attr + 4;
            name_len = len - 4u;
        }
        attr += (len + 3u) & ~3u;
    }
    for (i = 0; i < n; i++) {
        struct netdev *nd = netdev_seen_at(i);

        if (link_is(nd, index, name, name_len)) {
            return nd;
        }
    }
    return 0;
}

/** Append an IPv6 neighbour, the neighbour cache's `row`, in its state
 * of RFC 4861, which the cache keeps in Linux's NUD_ bits, with NTF_ROUTER
 * for one that said it is a router; one still asked for, or that failed,
 * has no station address to report. */
static void neigh6_msg(struct nl_build *b, const struct nd6_row *row)
{
    uint8_t msg[NL_MSG_MAX];
    uint8_t *ndm = msg_start(b, msg, RTM_NEWNEIGH, NLM_F_MULTI, 12);

    ndm[0] = AF_INET6;
    put32(ndm + 4, (uint32_t)row->ifindex);
    put16(ndm + 8, row->state);
    ndm[10] = row->router ? NTF_ROUTER : 0;
    ndm[11] = RTN_UNICAST;
    msg_attr(msg, NDA_DST, row->addr, IP6_ADDR_LEN);
    if (!(row->state & (ND6_INCOMPLETE | ND6_FAILED))) {
        msg_attr(msg, NDA_LLADDR, row->mac, 6);
    }
    nl_append(b, msg);
}

/** Append the row `row` of the forwarding database of the bridge of index
 * `master`, as Linux's fdb_fill_info: a local address is permanent, a
 * learned one reachable. */
static void fdb_msg(struct nl_build *b, const struct netdev_fdb_row *row, int master)
{
    uint8_t msg[NL_MSG_MAX];
    uint8_t *ndm = msg_start(b, msg, RTM_NEWNEIGH, NLM_F_MULTI, 12);

    ndm[0] = AF_BRIDGE;
    put32(ndm + 4, (uint32_t)row->index);
    put16(ndm + 8, row->local ? NUD_PERMANENT : NUD_REACHABLE);
    msg_attr(msg, NDA_LLADDR, row->mac, 6);
    msg_attr32(msg, NDA_MASTER, (uint32_t)master);
    nl_append(b, msg);
}

/**
 * Append the forwarding database of each bridge of the caller's namespace,
 * which a dump of family AF_BRIDGE asks for, as Linux's rtnl_fdb_dump: a
 * row's index is that of the port its address is behind, or the bridge's
 * own. A request of an `ndmsg` alone or with one attribute, `body` 12 or 20
 * bytes, keeps the rows of one port to its ndm_ifindex or NDA_IFINDEX and
 * those of one bridge to NDA_MASTER; a longer one, the `ifinfomsg` of older
 * iproute2, to its ifi_index and IFLA_MASTER.
 */
static void fdb_dump(struct nl_build *b, const uint8_t *req, uint32_t body)
{
    struct netdev_fdb_row rows[NETDEV_FDB_ROWS];
    const uint8_t *msg = req + NLMSG_HDRLEN;
    int ndm = body == 12 || body == 20;
    uint32_t hdr = ndm ? 12u : 16u, port = body >= 8 ? get32(msg + 4) : 0, br = 0;
    const uint8_t *at;
    uint16_t len = 0;
    int i, k, m, n = netdev_seen_count();

    at = body > hdr ? netlink_attr(msg + hdr, body - hdr, ndm ? NDA_MASTER : IFLA_MASTER, &len) : 0;
    if (at && len >= 4) {
        br = get32(at);
    }
    at = ndm && body > hdr ? netlink_attr(msg + hdr, body - hdr, NDA_IFINDEX, &len) : 0;
    if (at && len >= 4) {
        port = get32(at);
    }
    for (i = 0; i < n; i++) {
        struct netdev *nd = netdev_seen_at(i);

        if (!nd || !nd->link_kind || !nd->link_kind->fdb || (br && (uint32_t)nd->index != br)) {
            continue;
        }
        m = nd->link_kind->fdb(nd, rows, NETDEV_FDB_ROWS);
        for (k = 0; k < m; k++) {
            if (!port || (uint32_t)rows[k].index == port) {
                fdb_msg(b, &rows[k], nd->index);
            }
        }
    }
}

/**
 * Append the neighbours a dump request `req` of `body` bytes asks for: of
 * IPv4 from a snapshot of the ARP cache, and of IPv6 from one of the
 * neighbour cache, by the family of its `ndmsg`, both for 0; none for
 * another family, or for the proxy table, which this kernel has none of;
 * and only those of one interface when its `ndmsg` or an NDA_IFINDEX
 * attribute names one.
 */
static void neigh_dump(struct nl_build *b, const uint8_t *req, uint32_t body)
{
    struct arp_row rows[ARP_CACHE_SIZE];
    struct nd6_row rows6[ND6_CACHE_SIZE];
    const uint8_t *ndm = req + NLMSG_HDRLEN;
    const uint8_t *attr = ndm + 12;
    const uint8_t *end = ndm + body;
    uint32_t want = body >= 8 ? get32(ndm + 4) : 0;
    uint8_t family = body >= 1 ? ndm[0] : 0;
    int k, m;

    if ((family != 0 && family != AF_INET && family != AF_INET6) ||
        (body >= 11 && (ndm[10] & NTF_PROXY))) {
        return;
    }
    while (body >= 12 && attr + 4 <= end) {
        uint16_t len = get16(attr);

        if (len < 4 || attr + len > end) {
            break;
        }
        if (get16(attr + 2) == NDA_IFINDEX && len >= 8) {
            want = get32(attr + 4);
        }
        attr += (len + 3u) & ~3u;
    }
    m = family == AF_INET6 ? 0 : arp_snapshot(rows, ARP_CACHE_SIZE);
    for (k = 0; k < m; k++) {
        if ((want == 0 || (uint32_t)rows[k].ifindex == want) &&
            netdev_seen_by_index(rows[k].ifindex)) {
            neigh_msg(b, &rows[k], rows[k].ifindex);
        }
    }
    m = family == AF_INET ? 0 : nd6_snapshot(rows6, ND6_CACHE_SIZE);
    for (k = 0; k < m; k++) {
        if ((want == 0 || (uint32_t)rows6[k].ifindex == want) &&
            netdev_seen_by_index(rows6[k].ifindex)) {
            neigh6_msg(b, &rows6[k]);
        }
    }
}

/** Append what a RTM_GETNEIGH dump `req` of `body` bytes asks for: the
 * bridges' forwarding databases for the family AF_BRIDGE (`fdb_dump`),
 * else the neighbours (`neigh_dump`). */
static void getneigh_dump(struct nl_build *b, const uint8_t *req, uint32_t body)
{
    if (body >= 1 && req[NLMSG_HDRLEN] == AF_BRIDGE) {
        fdb_dump(b, req, body);
    } else {
        neigh_dump(b, req, body);
    }
}

struct watch_addr4 {
    int index;
    uint32_t ip, dst, mask;
    uint32_t brd, flags, metric;
    struct addr4_routes opts;
};

/** Copy the IPv4 address at slot i under the caller's net_lock. */
static void read_addr4(const struct netdev *nd, int i, struct watch_addr4 *a)
{
    a->index = nd->index;
    a->ip = i < 0 ? nd->ip : nd->ip2[i];
    a->mask = i < 0 ? nd->mask : nd->mask2[i];
    a->dst = netdev_addr_dst(nd, i);
    a->brd = netdev_addr_brd(nd, i);
    a->metric = NETDEV_ADDR4(nd, i + 1).metric;
    a->opts = NETDEV_ADDR4(nd, i + 1);
    a->flags = (a->opts.valid_until ? 0 : IFA_F_PERMANENT) |
               (a->opts.deprecated ? NETDEV_A6_DEPRECATED : 0) |
               (netdev_secondary(nd, i) ? IFA_F_SECONDARY : 0) |
               (NETDEV_ADDR4(nd, i + 1).noprefix ? IFA_F_NOPREFIXROUTE : 0);
}

/** Seconds remaining to an IPv4 address deadline, rounded up. */
static uint32_t addr4_left(uint64_t until)
{
    uint64_t now = tick_count();
    return !until        ? NETDEV_LIFETIME_FOREVER
           : until > now ? (uint32_t)tick_div(until - now + TICK_HZ - 1, TICK_HZ, 0)
                         : 0;
}

/** Append an IPv4 address as captured before or after a change. */
static void addr_msg(struct nl_build *b, const struct netdev *nd, const struct watch_addr4 *a)
{
    uint8_t msg[NL_MSG_MAX];
    uint8_t *ifa = msg_start(b, msg, RTM_NEWADDR, NLM_F_MULTI, 8);
    uint8_t ci[16];
    ifa[0] = AF_INET;
    ifa[1] = (uint8_t)prefix_of(a->mask);
    ifa[2] = (uint8_t)a->flags;
    ifa[3] = nd->loopback ? RT_SCOPE_HOST : a->opts.scope;
    put32(ifa + 4, (uint32_t)a->index);
    msg_attr_ip(msg, IFA_ADDRESS, a->dst);
    msg_attr_ip(msg, IFA_LOCAL, a->ip);
    if (a->brd)
        msg_attr_ip(msg, IFA_BROADCAST, a->brd);
    put32(ci, a->opts.deprecated ? 0 : addr4_left(a->opts.preferred_until));
    put32(ci + 4, addr4_left(a->opts.valid_until));
    put32(ci + 8, a->opts.created);
    put32(ci + 12, a->opts.updated);
    msg_attr(msg, IFA_CACHEINFO, ci, sizeof(ci));
    if (a->opts.proto)
        msg_attr(msg, IFA_PROTO, &a->opts.proto, 1);
    msg_attr32(msg, IFA_FLAGS, a->flags);
    if (a->metric)
        msg_attr32(msg, IFA_RT_PRIORITY, a->metric);
    msg_attr(msg, IFA_LABEL, nd->name, (uint16_t)(k_strlen(nd->name) + 1));
    nl_append(b, msg);
}

/** The seconds left of the lifetime `life` of an address given or renewed
 * `age` seconds ago, NETDEV_LIFETIME_FOREVER for none. */
static uint32_t life_left(uint32_t life, uint32_t age)
{
    return life == NETDEV_LIFETIME_FOREVER ? life : life > age ? life - age : 0;
}

/**
 * Append the IPv6 address `a` of `nd`: its prefix, its state in Linux's
 * IFA_F_ bits, its scope and who made it; and in IFA_CACHEINFO the seconds
 * left of its preferred and valid lifetimes, 2^32 - 1 for forever, with the
 * time it was given or renewed in hundredths of a second since boot as both
 * stamps, which `ip -6 addr` prints as `valid_lft` and `preferred_lft`.
 */
static void addr6_msg(struct nl_build *b, const struct netdev *nd, const struct netdev_addr6 *a)
{
    uint8_t msg[NL_MSG_MAX];
    uint8_t *ifa = msg_start(b, msg, RTM_NEWADDR, NLM_F_MULTI, 8);
    uint8_t ci[16];
    uint64_t secs = tick_div(tick_count() - a->since, TICK_HZ, 0);
    uint32_t age = secs < 0xFFFFFFFEu ? (uint32_t)secs : 0xFFFFFFFEu;
    uint32_t stamp = (uint32_t)TICKS_TO_CLOCK(a->since);

    ifa[0] = AF_INET6;
    ifa[1] = a->prefix;
    ifa[2] = a->flags;
    ifa[3] = a->scope;
    put32(ifa + 4, (uint32_t)nd->index);
    if (ip6_is_unspecified(a->peer)) {
        msg_attr(msg, IFA_ADDRESS, a->addr, IP6_ADDR_LEN);
    } else {
        msg_attr(msg, IFA_LOCAL, a->addr, IP6_ADDR_LEN);
        msg_attr(msg, IFA_ADDRESS, a->peer, IP6_ADDR_LEN);
    }
    put32(ci, life_left(a->preferred, age));
    put32(ci + 4, life_left(a->valid, age));
    put32(ci + 8, stamp);
    put32(ci + 12, stamp);
    msg_attr(msg, IFA_CACHEINFO, ci, sizeof(ci));
    msg_attr32(msg, IFA_FLAGS, a->flags | (a->noprefix ? IFA_F_NOPREFIXROUTE : 0));
    if (a->metric)
        msg_attr32(msg, IFA_RT_PRIORITY, a->metric);
    if (a->proto != NETDEV_PROTO_UNSPEC) {
        msg_attr(msg, IFA_PROTO, &a->proto, 1);
    }
    nl_append(b, msg);
}

/** Append every IPv6 address of `nd`, each from a copy taken under
 * net_lock, since a removal moves the ones after it. */
static void addr6_msgs(struct nl_build *b, const struct netdev *nd)
{
    struct netdev_addr6 a;
    uint32_t flags;
    int i, more;

    for (i = 0;; i++) {
        flags = net_lock();
        more = i < nd->naddr6;
        if (more)
            a = nd->addr6[i];
        net_unlock(flags);
        if (!more)
            break;
        addr6_msg(b, nd, &a);
    }
}

/** Append each IPv4 address from a copy taken under net_lock. */
static void addr_msgs(struct nl_build *b, const struct netdev *nd)
{
    struct watch_addr4 a;
    uint32_t flags;
    int i, more;

    for (i = -1;; i++) {
        flags = net_lock();
        more = i < nd->naddr2;
        if (more)
            read_addr4(nd, i, &a);
        net_unlock(flags);
        if (!more)
            break;
        if (a.ip)
            addr_msg(b, nd, &a);
    }
}

/** The linkdown flag of a route whose next hop follows physical carrier. */
static uint32_t route_link_flag(int ifindex, int watches_carrier)
{
    const struct netdev *nd = netdev_seen_by_index(ifindex);
    return watches_carrier && nd && !netdev_running(nd) ? 16u : 0;
}

/** Append the route `r` of the table: a subnet an address implies, reached
 * on the link, an interface's gateway, or a route a program added. */
static void route_msg(struct nl_build *b, const struct netdev_rt *r)
{
    uint8_t msg[NL_MSG_MAX];
    uint8_t *rtm = msg_start(b, msg, RTM_NEWROUTE, NLM_F_MULTI, 12);

    int typed = r->type != RTN_UNICAST && r->type != RTN_LOCAL && r->type != RTN_BROADCAST;

    rtm[0] = AF_INET;
    rtm[1] = (uint8_t)prefix_of(r->mask);
    rtm[4] = (uint8_t)(r->table < 256 ? r->table : RT_TABLE_COMPAT);
    rtm[5] = r->proto;
    rtm[6] = r->scope;
    rtm[7] = r->type;
    put32(rtm + 8, typed ? 0 : route_link_flag(r->ifindex, r->scope != RT_SCOPE_HOST));
    msg_attr32(msg, RTA_TABLE, r->table);
    if (r->mask != 0) {
        msg_attr_ip(msg, RTA_DST, r->dst);
    }
    if (r->gw) {
        msg_attr_ip(msg, RTA_GATEWAY, r->gw);
    }
    if (r->prefsrc) {
        msg_attr_ip(msg, RTA_PREFSRC, r->prefsrc);
    }
    if (r->metric != 0) {
        msg_attr32(msg, RTA_PRIORITY, r->metric);
    }
    if (!typed) {
        msg_attr32(msg, RTA_OIF, (uint32_t)r->ifindex);
    }
    nl_append(b, msg);
}

/** The payload of attribute `type` in the request `req` of `body` bytes past
 * its header, whose fixed part is `fixed` bytes, with its length in `*len`;
 * NULL when it has none. */
static const uint8_t *req_attr(const uint8_t *req, uint32_t body, uint32_t fixed, uint16_t type,
                               uint16_t *len)
{
    const uint8_t *attr = req + NLMSG_HDRLEN + fixed;
    const uint8_t *end = req + NLMSG_HDRLEN + body;

    while (body >= fixed && attr + 4 <= end) {
        uint16_t alen = get16(attr);

        if (alen < 4 || attr + alen > end) {
            break;
        }
        if (get16(attr + 2) == type) {
            *len = (uint16_t)(alen - 4u);
            return attr + 4;
        }
        attr += (alen + 3u) & ~3u;
    }
    return 0;
}

/** Get the table selector from the extended attribute or the rtmsg. */
static uint32_t route_table(const uint8_t *req, uint32_t body)
{
    uint16_t len;
    const uint8_t *attr = req_attr(req, body, 12, RTA_TABLE, &len);
    if (attr && len == 4)
        return get32(attr);
    return body >= 12 ? req[NLMSG_HDRLEN + 4] : 0;
}

/** Append the IPv4 tables selected by a route dump: the one it names, or
 * every table for none. */
static void route4_dump(struct nl_build *b, const uint8_t *req, uint32_t body)
{
    uint32_t table = route_table(req, body);
    struct netdev_rt r;
    int i;

    if (!table || table == RT_TABLE_MAIN)
        for (i = 0; netdev_route_at(i, &r); i++)
            route_msg(b, &r);
    for (i = 0; table != RT_TABLE_MAIN && table != RT_TABLE_LOCAL && netdev_route_other_at(i, &r);
         i++)
        if (!table || table == r.table)
            route_msg(b, &r);
    if (!table || table == RT_TABLE_LOCAL)
        for (i = 0; netdev_local_route_at(i, &r); i++)
            route_msg(b, &r);
}

/**
 * Append the IPv6 route `r` with `flags`: a prefix a card's address
 * implies, one a router advertised or the router itself, or one a program
 * added, by who made it, in its table. Every IPv6 route has the universe's
 * scope and, as on Linux, a router preference, medium; one that expires has
 * the time left in RTA_CACHEINFO, in hundredths of a second, which `ip -6
 * route` prints as `expires`. A route of a type with no interface names
 * `lo`, as Linux's does.
 */
static void route6_msg(struct nl_build *b, const struct route6_row *r, uint16_t flags)
{
    uint8_t msg[NL_MSG_MAX];
    uint8_t *rtm = msg_start(b, msg, RTM_NEWROUTE, flags, 12);
    uint8_t ci[32];
    uint8_t pref = 0;

    rtm[0] = AF_INET6;
    rtm[1] = r->plen;
    rtm[4] = (uint8_t)(r->table < 256 ? r->table : RT_TABLE_COMPAT);
    rtm[5] = r->proto;
    rtm[6] = RT_SCOPE_UNIVERSE;
    rtm[7] = r->type;
    put32(rtm + 8, route_link_flag(r->ifindex, r->type == RTN_UNICAST));
    msg_attr32(msg, RTA_TABLE, r->table);
    if (r->plen != 0) {
        msg_attr(msg, RTA_DST, r->dst, IP6_ADDR_LEN);
    }
    msg_attr32(msg, RTA_PRIORITY, r->metric);
    if (!ip6_is_unspecified(r->prefsrc))
        msg_attr(msg, RTA_PREFSRC, r->prefsrc, IP6_ADDR_LEN);
    if (!ip6_is_unspecified(r->gw)) {
        msg_attr(msg, RTA_GATEWAY, r->gw, IP6_ADDR_LEN);
    }
    msg_attr32(msg, RTA_OIF, (uint32_t)r->ifindex);
    if (r->expires != 0) {
        k_memset(ci, 0, sizeof(ci));
        put32(ci + 8, r->expires < 0x7FFFFFFFu / USER_HZ ? r->expires * USER_HZ : 0x7FFFFFFFu);
        msg_attr(msg, RTA_CACHEINFO, ci, sizeof(ci));
    }
    msg_attr(msg, RTA_PREF, &pref, 1);
    nl_append(b, msg);
}

/** Append every IPv6 route, each copied out of the table under net_lock
 * (`route6_at`). */
static void route6_dump(struct nl_build *b, uint32_t table)
{
    struct route6_row r;
    uint32_t flags;
    int i, more;

    for (i = 0;; i++) {
        flags = net_lock();
        more = route6_at(i, &r);
        net_unlock(flags);
        if (!more) {
            break;
        }
        if (!table || table == r.table)
            route6_msg(b, &r, NLM_F_MULTI);
    }
}

/*
 * The notifications of links, addresses and routes. The state they are made
 * from, each interface's flags and link, its IPv4 and IPv6 addresses and the
 * two route tables, is compared with what it was at the last comparison,
 * ten times a second (`watch_run`) and after each change a request makes,
 * and each difference goes to its group: a link whose flags, link state or
 * MTU changed, an address or route that went or came, and an IPv6 address whose
 * state or lifetimes changed, as Linux announces one when its duplicate
 * detection ends, it is deprecated or a router renews it. Comparing the
 * state, rather than calling out from each place that changes it, catches
 * every change, the timers' and the receive path's among them. A change
 * undone before the next comparison is not seen. The comparison runs only
 * while a socket is in one of these groups; the first that joins takes the
 * state the next comparison starts from. Everything here runs with
 * interrupts off.
 */

/* The interfaces the watch keeps. */
#define WATCH_IFS (NETDEV_MAX + 1)

/* What a link's deletion is told with, kept since the interface is gone by
 * then: `type` is its ARPHRD_ type, `kind` its NETIF_KIND_FLAGS and `mac`
 * its address when `has_mac`. */
struct watch_link {
    int index;
    uint8_t up, running, oper, mode;
    uint32_t mtu;
    char name[NETDEV_NAME_SIZE];
    uint16_t type;
    uint32_t kind;
    uint8_t mac[6], has_mac;
};

struct watch_addr6 {
    int index;
    struct netdev_addr6 a;
};

/* The addresses and routes are kept in arrays that `watch_grow` makes
 * larger as the tables grow and `watch_run` frees when nobody listens;
 * `cap4`, `cap6`, `capr4` and `capr6` are their sizes. */
struct watch_state {
    int nlink, naddr4, naddr6, nroute4, nroute6;
    int cap4, cap6, capr4, capr6;
    struct watch_link link[WATCH_IFS];
    struct watch_addr4 *addr4;
    struct watch_addr6 *addr6;
    struct netdev_rt *route4;
    struct route6_row *route6;
};

/* The state at the last comparison is `watch_buf[watch_cur]`; the other
 * takes the state now. `watching` is 0 while no socket listens. */
static struct watch_state watch_buf[2];
static int watch_cur;
static int watching;

/* The time of the next comparison, ten a second while a socket listens. */
static void watch_run(void);
static struct svc_timer watch_timer = NET_TIMER_INIT(watch_run);
static int watch_timed; /* whether it is started; under net_lock */
static struct nl_build watch_b;

/** The interface of index `index`, of any namespace's caller, since the
 * comparison runs in the timer tick; NULL for none. */
static struct netdev *watch_dev(int index)
{
    return netdev_by_index(index);
}

/** Whether a NETLINK_ROUTE socket of the first namespace is in a group the
 * comparison sends to. */
static int listening(void)
{
    const struct netlink_state *st;

    for (st = states; st; st = st->next) {
        if (st->protocol == NETLINK_ROUTE && st->seen && (st->groups & WATCH_GROUPS)) {
            return 1;
        }
    }
    return 0;
}

/**
 * Make room in the array `*rows` of `*cap` entries of `size` bytes, of which
 * `used` are taken, for one more: 0, or -1 when the heap has none, which
 * leaves the array as it was. The caller holds net_lock.
 */
static int watch_grow(void **rows, int *cap, int used, size_t size)
{
    void *more;
    int next;
    if (used < *cap)
        return 0;
    if ((unsigned)*cap > 0x7fffffffu / size / 2)
        return -1;
    next = *cap ? *cap * 2 : 16;
    more = kmalloc((size_t)next * size);
    if (!more)
        return -1;
    if (used)
        k_memcpy(more, *rows, (size_t)used * size);
    kfree(*rows);
    *rows = more;
    *cap = next;
    return 0;
}

/** Free the arrays of `w`. */
static void watch_free(struct watch_state *w)
{
    kfree(w->addr4);
    kfree(w->addr6);
    kfree(w->route4);
    kfree(w->route6);
    k_memset(w, 0, sizeof(*w));
}

/** Take the state now into `w`: 1, or 0 when the heap has no room for it,
 * so that a partial state sends no deletions. */
static int watch_take(struct watch_state *w)
{
    struct watch_addr4 a4;
    struct netdev_rt r4;
    struct route6_row r6;
    int i, j, n = netdev_listed();

    w->nlink = w->naddr4 = w->naddr6 = w->nroute4 = w->nroute6 = 0;
    for (i = 0; i < n && w->nlink < WATCH_IFS; i++) {
        const struct netdev *nd = netdev_at(i);
        struct watch_link *l;

        if (nd->ns) {
            continue;
        }
        l = &w->link[w->nlink++];

        l->index = nd->index;
        k_memcpy(l->name, nd->name, sizeof(l->name));
        l->type = (uint16_t)NETDEV_TYPE(nd);
        l->kind = NETIF_KIND_FLAGS(nd);
        l->has_mac = (uint8_t)(NETDEV_ADDR_LEN(nd) != 0);
        k_memcpy(l->mac, nd->mac, sizeof(l->mac));
        l->up = (uint8_t)(nd->up != 0);
        l->running = (uint8_t)(nd->up && netdev_running(nd));
        l->mtu = nd->mtu;
        l->oper = operstate(nd);
        l->mode = linkmode(nd);
        for (j = -1; j < nd->naddr2; j++) {
            read_addr4(nd, j, &a4);
            if (!a4.ip)
                continue;
            if (watch_grow((void **)&w->addr4, &w->cap4, w->naddr4, sizeof(a4)))
                return 0;
            w->addr4[w->naddr4++] = a4;
        }
        for (j = 0; j < nd->naddr6; j++) {
            if (watch_grow((void **)&w->addr6, &w->cap6, w->naddr6, sizeof(*w->addr6)))
                return 0;
            w->addr6[w->naddr6].index = nd->index;
            w->addr6[w->naddr6++].a = nd->addr6[j];
        }
    }
    for (i = 0; netdev_route_at_in(0, i, &r4); i++) {
        if (watch_grow((void **)&w->route4, &w->capr4, w->nroute4, sizeof(r4)))
            return 0;
        w->route4[w->nroute4++] = r4;
    }
    for (i = 0; netdev_route_other_at_in(0, i, &r4); i++) {
        if (watch_grow((void **)&w->route4, &w->capr4, w->nroute4, sizeof(r4)))
            return 0;
        w->route4[w->nroute4++] = r4;
    }
    for (i = 0; netdev_local_route_at_in(0, i, &r4); i++) {
        if (watch_grow((void **)&w->route4, &w->capr4, w->nroute4, sizeof(r4)))
            return 0;
        w->route4[w->nroute4++] = r4;
    }
    for (i = 0; route6_at_in(0, i, &r6); i++) {
        if (watch_grow((void **)&w->route6, &w->capr6, w->nroute6, sizeof(r6)))
            return 0;
        w->route6[w->nroute6++] = r6;
    }
    return 1;
}

static int same_link(const struct watch_link *a, const struct watch_link *b)
{
    int i;

    for (i = 0; i < NETDEV_NAME_SIZE && a->name[i] == b->name[i]; i++) {
    }
    return a->index == b->index && a->up == b->up && a->running == b->running && a->mtu == b->mtu &&
           a->oper == b->oper && a->mode == b->mode && i == NETDEV_NAME_SIZE;
}

/** Whether two IPv4 addresses are one, and with `whole`, with the same
 * flags, scope and lifetimes; a changed address, a promoted secondary
 * among them, is announced only as new, as Linux's rtmsg_ifa does. */
static int same_addr4(const struct watch_addr4 *a, const struct watch_addr4 *b, int whole)
{
    if (a->index != b->index || a->ip != b->ip || a->dst != b->dst || a->mask != b->mask) {
        return 0;
    }
    return !whole ||
           (a->metric == b->metric && a->brd == b->brd && a->flags == b->flags &&
            a->opts.scope == b->opts.scope && a->opts.valid_until == b->opts.valid_until &&
            a->opts.preferred_until == b->opts.preferred_until && a->opts.proto == b->opts.proto);
}

/** Whether two IPv6 addresses are one, and with `whole`, in the same
 * state, with the same lifetimes. */
static int same_addr6(const struct watch_addr6 *a, const struct watch_addr6 *b, int whole)
{
    if (a->index != b->index || !ip6_equal(a->a.addr, b->a.addr)) {
        return 0;
    }
    return !whole || (ip6_equal(a->a.peer, b->a.peer) && a->a.noprefix == b->a.noprefix &&
                      a->a.metric == b->a.metric && a->a.prefix == b->a.prefix &&
                      a->a.flags == b->a.flags && a->a.valid == b->a.valid &&
                      a->a.preferred == b->a.preferred && a->a.since == b->a.since);
}

static int same_route4(const struct netdev_rt *a, const struct netdev_rt *b)
{
    return a->dst == b->dst && a->mask == b->mask && a->gw == b->gw && a->metric == b->metric &&
           a->ifindex == b->ifindex && a->kind == b->kind && a->proto == b->proto &&
           a->scope == b->scope && a->prefsrc == b->prefsrc && a->type == b->type &&
           a->table == b->table;
}

static int same_route6(const struct route6_row *a, const struct route6_row *b)
{
    return a->ifindex == b->ifindex && a->plen == b->plen && a->metric == b->metric &&
           a->proto == b->proto && a->local == b->local && a->type == b->type &&
           a->table == b->table && ip6_equal(a->prefsrc, b->prefsrc) && ip6_equal(a->dst, b->dst) &&
           ip6_equal(a->gw, b->gw);
}

/**
 * Send RTM_DELLINK for the link `l`, which is gone, as Linux tells of an
 * interface it unregisters or moves to another namespace: its index, type,
 * name, address and MTU as last seen, closed, with no IFF_UP, IFF_RUNNING or
 * IFF_LOWER_UP, and its operational state down.
 */
static void link_gone_msg(struct nl_build *b, const struct watch_link *l)
{
    static const uint8_t broadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t msg[NL_MSG_MAX];
    uint8_t *ifi = msg_start(b, msg, RTM_NEWLINK, 0, 16);
    uint8_t oper = IF_OPER_DOWN;

    put16(ifi + 2, l->type);
    put32(ifi + 4, (uint32_t)l->index);
    put32(ifi + 8, l->kind);
    msg_attr(msg, IFLA_IFNAME, l->name, (uint16_t)(k_strlen(l->name) + 1));
    if (l->has_mac) {
        msg_attr(msg, IFLA_ADDRESS, l->mac, 6);
        msg_attr(msg, IFLA_BROADCAST, broadcast, 6);
    }
    msg_attr32(msg, IFLA_MTU, l->mtu);
    msg_attr(msg, IFLA_OPERSTATE, &oper, 1);
    msg_attr(msg, IFLA_LINKMODE, &l->mode, 1);
    nl_append(b, msg);
}

/** Send RTM_DELLINK for each link of `was` that `now` has not. */
static void links_gone(struct nl_build *b, const struct watch_state *was,
                       const struct watch_state *now)
{
    int i, j;

    b->del = 1;
    b->group = RTNLGRP_LINK;
    for (i = 0; i < was->nlink; i++) {
        for (j = 0; j < now->nlink && now->link[j].index != was->link[i].index; j++) {
        }
        if (j == now->nlink) {
            link_gone_msg(b, &was->link[i]);
        }
    }
}

/**
 * Send what differs between the state `was` and the state `now`: the links
 * that changed; then, as deletions, the addresses and routes `now` has not;
 * then, as additions, those `was` had not, and the IPv6 addresses whose
 * state or lifetimes changed; last, as deletions, the links `now` has not.
 */
static void watch_compare(const struct watch_state *was, const struct watch_state *now)
{
    struct nl_build *b = &watch_b;
    struct netdev *nd;
    int i, j, pass;

    b->sock = 0;
    b->seq = b->pid = 0;
    b->del = 0;
    b->group = RTNLGRP_LINK;
    for (i = 0; i < now->nlink; i++) {
        for (j = 0; j < was->nlink && !same_link(&was->link[j], &now->link[i]); j++) {
        }
        if (j == was->nlink && (nd = watch_dev(now->link[i].index)) != 0) {
            link_msg(b, nd, 0);
        }
    }
    for (pass = 0; pass < 2; pass++) {
        const struct watch_state *from = pass == 0 ? was : now;
        const struct watch_state *in = pass == 0 ? now : was;

        b->del = pass == 0;
        b->group = RTNLGRP_IPV4_IFADDR;
        for (i = 0; i < from->naddr4; i++) {
            const struct watch_addr4 *a = &from->addr4[i];

            for (j = 0; j < in->naddr4 && !same_addr4(&in->addr4[j], a, pass); j++) {
            }
            if (j == in->naddr4 && (nd = watch_dev(a->index)) != 0) {
                addr_msg(b, nd, a);
            }
        }
        b->group = RTNLGRP_IPV6_IFADDR;
        for (i = 0; i < from->naddr6; i++) {
            const struct watch_addr6 *a = &from->addr6[i];

            for (j = 0; j < in->naddr6 && !same_addr6(&in->addr6[j], a, pass); j++) {
            }
            if (j == in->naddr6 && (nd = watch_dev(a->index)) != 0) {
                addr6_msg(b, nd, &a->a);
            }
        }
        b->group = RTNLGRP_IPV4_ROUTE;
        for (i = 0; i < from->nroute4; i++) {
            for (j = 0; j < in->nroute4 && !same_route4(&in->route4[j], &from->route4[i]); j++) {
            }
            if (j == in->nroute4) {
                route_msg(b, &from->route4[i]);
            }
        }
        b->group = RTNLGRP_IPV6_ROUTE;
        for (i = 0; i < from->nroute6; i++) {
            for (j = 0; j < in->nroute6 && !same_route6(&in->route6[j], &from->route6[i]); j++) {
            }
            if (j == in->nroute6) {
                route6_msg(b, &from->route6[i], 0);
            }
        }
    }
    links_gone(b, was, now);
}

/** Start the watch, with the state now, when a socket listens and it has
 * not started. The caller holds net_lock. */
static void watch_start(void)
{
    if (!listening()) {
        return;
    }
    if (!watching) {
        watching = watch_take(&watch_buf[watch_cur]);
    }
    if (!watch_timed) {
        watch_timed = 1;
        svc_timer_in(&watch_timer, MS_TO_TICKS(100));
    }
}

/** Compare the state now with the last, send the differences and wait for
 * the next time; stop the watch while nobody listens, until `watch_start`.
 * The timer runs it, and a request that changed something. The caller holds
 * net_lock. */
static void watch_run(void)
{
    int was;

    watch_timed = 0;
    if (!listening()) {
        watch_free(&watch_buf[0]);
        watch_free(&watch_buf[1]);
        watching = 0;
        return;
    }
    was = watching;
    watch_start();
    if (!was || !watch_take(&watch_buf[!watch_cur])) {
        return;
    }
    watch_compare(&watch_buf[watch_cur], &watch_buf[!watch_cur]);
    watch_cur = !watch_cur;
}

void netlink_nd_useropt(const struct netdev *nd, const uint8_t *src, const uint8_t *opt,
                        uint32_t len)
{
    static uint8_t msg[NL_USEROPT_MAX];
    uint8_t *m = msg + NLMSG_HDRLEN;

    if (len == 0 || len > 255u * 8u) {
        return;
    }
    k_memset(msg, 0, NLMSG_HDRLEN + NDUSEROPT_MSG_LEN);
    put32(msg, NLMSG_HDRLEN + NDUSEROPT_MSG_LEN + len);
    put16(msg + 4, RTM_NEWNDUSEROPT);
    m[0] = AF_INET6;
    put16(m + 2, (uint16_t)len);
    put32(m + 4, (uint32_t)nd->index);
    m[8] = ND_ROUTER_ADVERT;
    k_memcpy(m + NDUSEROPT_MSG_LEN, opt, len);
    msg_attr(msg, NDUSEROPT_SRCADDR, src, IP6_ADDR_LEN);
    notify(RTNLGRP_ND_USEROPT, 0, msg);
}

/** The destination of an RTM_GETROUTE request, its RTA_DST, or 0 when it
 * names none. */
static uint32_t route_asked(const uint8_t *req, uint32_t body)
{
    const uint8_t *attr = req + NLMSG_HDRLEN + 12;
    const uint8_t *end = req + NLMSG_HDRLEN + body;

    while (body >= 12 && attr + 4 <= end) {
        uint16_t len = get16(attr);

        if (len < 4 || attr + len > end) {
            break;
        }
        if (get16(attr + 2) == RTA_DST && len >= 8) {
            return ((uint32_t)attr[4] << 24) | ((uint32_t)attr[5] << 16) |
                   ((uint32_t)attr[6] << 8) | attr[7];
        }
        attr += (len + 3u) & ~3u;
    }
    return 0;
}

/** The 32-bit attribute `type` of the route request `req`, or 0. */
static uint32_t req_u32(const uint8_t *req, uint32_t body, uint16_t type)
{
    uint16_t len;
    const uint8_t *at = req_attr(req, body, 12, type, &len);

    return at && len == 4 ? get32(at) : 0;
}

/** Append the answer to `ip route get`: the route RTA_DST takes, as Linux
 * reports a route it looked up (RTM_F_CLONED), through the interface and
 * next hop `netdev_route_lookup_mark` chooses for the mark of RTA_MARK and
 * the interface of RTA_OIF, or for an address of this machine or of 127/8 a
 * local route on `lo`, from 127.0.0.1 for 127/8 and from the destination
 * itself otherwise. Returns 0, or -ENETUNREACH when nothing reaches it. */
static int route_get_msg(struct nl_build *b, const uint8_t *req, uint32_t body)
{
    uint8_t msg[NL_MSG_MAX];
    uint8_t *rtm;
    const struct netdev *nd;
    struct netdev_rt selected = {0}, r;
    uint32_t dst = route_asked(req, body), mark = req_u32(req, body, RTA_MARK), lock;
    const struct netns *was, *ns = net_ns_here();
    int i, local = 0, broadcast = 0;

    lock = net_lock();
    was = ip_ns;
    ip_ns = ns;
    nd = netdev_route_lookup_mark(dst, (int)req_u32(req, body, RTA_OIF), mark, &selected);
    ip_ns = was;
    net_unlock(lock);
    for (i = 0; netdev_local_route_at(i, &r); i++) {
        if ((dst & r.mask) == r.dst &&
            (!broadcast || r.kind == NETDEV_RT_LOCAL || r.mask > selected.mask)) {
            nd = netdev_seen_by_index(r.ifindex);
            local = r.kind == NETDEV_RT_LOCAL;
            broadcast = !local;
            selected = r;
            if (local)
                break;
        }
    }
    if ((local || IP_IS_LOOPBACK(dst)) && netif_lo_of(ns)) {
        nd = netif_lo_of(ns);
        local = 1;
    }
    if (!nd) {
        return -ENETUNREACH;
    }
    if (local || broadcast) {
        selected.table = RT_TABLE_LOCAL;
    }
    rtm = msg_start(b, msg, RTM_NEWROUTE, 0, 12);
    rtm[0] = AF_INET;
    rtm[1] = 32;
    rtm[4] = (uint8_t)(selected.table < 256 ? selected.table : RT_TABLE_COMPAT);
    rtm[6] = local ? RT_SCOPE_HOST : RT_SCOPE_UNIVERSE;
    rtm[7] = local ? RTN_LOCAL : broadcast ? RTN_BROADCAST : RTN_UNICAST;
    put32(rtm + 8, RTM_F_CLONED);
    msg_attr32(msg, RTA_TABLE, selected.table);
    msg_attr_ip(msg, RTA_DST, dst);
    if (mark) {
        msg_attr32(msg, RTA_MARK, mark);
    }
    msg_attr32(msg, RTA_OIF, (uint32_t)nd->index);
    msg_attr_ip(msg, RTA_PREFSRC,
                local ? (IP_IS_LOOPBACK(dst) ? IP_LOOPBACK_ADDR : dst) : selected.src);
    if (!local && selected.gw) {
        msg_attr_ip(msg, RTA_GATEWAY, selected.gw);
    }
    nl_append(b, msg);
    return 0;
}

/** Append the rule `r` as an RTM_NEWRULE with `flags`, with the attributes
 * Linux's fib_nl_fill_rule gives it. */
static void rule_msg(struct nl_build *b, const struct net_rule *r, uint16_t flags)
{
    uint8_t msg[NL_MSG_MAX];
    uint8_t *frh = msg_start(b, msg, RTM_NEWRULE, flags, 12);
    uint16_t alen = r->family == AF_INET6 ? IP6_ADDR_LEN : 4;

    frh[0] = r->family;
    frh[1] = r->dst_len;
    frh[2] = r->src_len;
    frh[4] = (uint8_t)(r->table < 256 ? r->table : RT_TABLE_COMPAT);
    frh[7] = r->action;
    put32(frh + 8, r->flags);
    msg_attr32(msg, FRA_TABLE, r->table);
    if (r->suppress_prefixlen != -1) {
        msg_attr32(msg, FRA_SUPPRESS_PREFIXLEN, (uint32_t)r->suppress_prefixlen);
    }
    if (r->priority) {
        msg_attr32(msg, FRA_PRIORITY, r->priority);
    }
    if (r->mark) {
        msg_attr32(msg, FRA_FWMARK, r->mark);
    }
    if (r->mark || r->mask) {
        msg_attr32(msg, FRA_FWMASK, r->mask);
    }
    if (r->target) {
        msg_attr32(msg, FRA_GOTO, r->target);
    }
    if (r->iif[0]) {
        msg_attr(msg, FRA_IIFNAME, r->iif, (uint16_t)(k_strlen(r->iif) + 1));
    }
    if (r->oif[0]) {
        msg_attr(msg, FRA_OIFNAME, r->oif, (uint16_t)(k_strlen(r->oif) + 1));
    }
    if (r->dst_len) {
        msg_attr(msg, FRA_DST, r->dst, alen);
    }
    if (r->src_len) {
        msg_attr(msg, FRA_SRC, r->src, alen);
    }
    msg_attr(msg, FRA_PROTOCOL, &r->proto, 1);
    nl_append(b, msg);
}

/** Append the rules of `family`, AF_INET's then AF_INET6's for 0, as
 * Linux dumps each family's in turn. */
static void rule_dump(struct nl_build *b, uint8_t family)
{
    struct net_rule r;
    uint32_t flags;
    int pass, i, more;

    for (pass = 0; pass < 2; pass++) {
        uint8_t f = pass == 0 ? AF_INET : AF_INET6;

        if (family != 0 && family != f) {
            continue;
        }
        for (i = 0;; i++) {
            flags = net_lock();
            more = net_rule_at(net_ns_here(), f, i, &r);
            net_unlock(flags);
            if (!more) {
                break;
            }
            rule_msg(b, &r, NLM_F_MULTI);
        }
    }
}

/** Announce that the rule `r` came, or for `del` went, to its family's
 * group, as `notify` sends. Takes net_lock. */
static void rule_notify(const struct net_rule *r, int del)
{
    uint32_t lock = net_lock();

    watch_b.sock = 0;
    watch_b.seq = watch_b.pid = 0;
    watch_b.del = del;
    watch_b.group = r->family == AF_INET6 ? RTNLGRP_IPV6_RULE : RTNLGRP_IPV4_RULE;
    rule_msg(&watch_b, r, 0);
    net_unlock(lock);
}

/** Copy the name of the attribute `type` of `req`, cut to the room of
 * `name`, into `name`; "" for none. */
static void rule_name(const uint8_t *req, uint32_t body, uint16_t type, char *name)
{
    uint16_t len, i;
    const uint8_t *at = req_attr(req, body, 12, type, &len);

    for (i = 0; at && i < len && i < NETDEV_NAME_SIZE - 1 && at[i]; i++) {
        name[i] = (char)at[i];
    }
    name[at ? i : 0] = 0;
}

/** Whether the rule request `req` has a selector this stack does not
 * match, as `rule_asked` lists them: -EOPNOTSUPP, or 0. */
static int32_t rule_unmatched(const uint8_t *req, uint32_t body)
{
    static const uint16_t unmatched[] = {FRA_TUN_ID,     FRA_L3MDEV,      FRA_UID_RANGE,
                                         FRA_IP_PROTO,   FRA_SPORT_RANGE, FRA_DPORT_RANGE,
                                         FRA_DSCP,       FRA_FLOWLABEL,   FRA_FLOWLABEL_MASK,
                                         FRA_SPORT_MASK, FRA_DPORT_MASK,  FRA_DSCP_MASK};
    const uint8_t *at;
    uint16_t len;
    unsigned i;

    if (req[NLMSG_HDRLEN + 3]) {
        return -EOPNOTSUPP;
    }
    for (i = 0; i < sizeof(unmatched) / sizeof(unmatched[0]); i++) {
        if (req_attr(req, body, 12, unmatched[i], &len)) {
            return -EOPNOTSUPP;
        }
    }
    at = req_attr(req, body, 12, FRA_FLOW, &len);
    if (at && (len != 4 || get32(at) != 0)) {
        return -EOPNOTSUPP;
    }
    at = req_attr(req, body, 12, FRA_SUPPRESS_IFGROUP, &len);
    return at && (len != 4 || get32(at) != 0xFFFFFFFFu) ? -EOPNOTSUPP : 0;
}

/** Copy the address of the attribute `type` of `req`, `alen` bytes, into
 * `out` when the prefix length `plen` is not 0: 0, or -EINVAL when it is
 * missing or of another length. */
static int32_t rule_prefix(const uint8_t *req, uint32_t body, uint16_t type, uint8_t plen,
                           uint16_t alen, uint8_t *out)
{
    uint16_t len;
    const uint8_t *at = req_attr(req, body, 12, type, &len);

    if (!plen) {
        return 0;
    }
    if (!at || len != alen) {
        return -EINVAL;
    }
    k_memcpy(out, at, alen);
    return 0;
}

/**
 * Read the rule an RTM_NEWRULE or RTM_DELRULE asks for into `*r`, with
 * `*has_priority` set when it names a priority. A nonzero FRA_FWMARK with
 * no FRA_FWMASK compares every bit, as on Linux. Returns 0, -EAFNOSUPPORT
 * for a family but IPv4's and IPv6's, -EINVAL for a prefix longer than its
 * family's addresses or an address of the wrong length, or -EOPNOTSUPP for
 * a selector this stack does not match: a TOS, a nonzero realm, a tunnel id, an
 * interface group, an L3 master device, a range of users or ports, an IP
 * protocol, DSCP or a flow label.
 */
static int32_t rule_asked(const uint8_t *req, uint32_t body, struct net_rule *r, int *has_priority)
{
    const uint8_t *frh = req + NLMSG_HDRLEN, *at;
    uint16_t len, alen;
    int32_t rc;

    if (body < 12) {
        return -EINVAL;
    }
    k_memset(r, 0, sizeof(*r));
    r->ns = net_ns_here();
    r->family = frh[0];
    if (r->family != AF_INET && r->family != AF_INET6) {
        return -EAFNOSUPPORT;
    }
    alen = r->family == AF_INET6 ? IP6_ADDR_LEN : 4;
    r->dst_len = frh[1];
    r->src_len = frh[2];
    r->table = frh[4];
    r->action = frh[7];
    r->flags = (uint8_t)(get32(frh + 8) & NET_RULE_INVERT);
    r->suppress_prefixlen = -1;
    if (r->dst_len > alen * 8 || r->src_len > alen * 8) {
        return -EINVAL;
    }
    rc = rule_unmatched(req, body);
    if (!rc) {
        rc = rule_prefix(req, body, FRA_DST, r->dst_len, alen, r->dst);
    }
    if (!rc) {
        rc = rule_prefix(req, body, FRA_SRC, r->src_len, alen, r->src);
    }
    if (rc) {
        return rc;
    }
    if (req_attr(req, body, 12, FRA_TABLE, &len) && len == 4) {
        r->table = req_u32(req, body, FRA_TABLE);
    }
    *has_priority = req_attr(req, body, 12, FRA_PRIORITY, &len) && len == 4;
    r->priority = req_u32(req, body, FRA_PRIORITY);
    r->mark = req_u32(req, body, FRA_FWMARK);
    r->mask = r->mark ? 0xFFFFFFFFu : 0;
    if (req_attr(req, body, 12, FRA_FWMASK, &len) && len == 4) {
        r->mask = req_u32(req, body, FRA_FWMASK);
    }
    r->target = req_u32(req, body, FRA_GOTO);
    if (req_attr(req, body, 12, FRA_SUPPRESS_PREFIXLEN, &len) && len == 4) {
        r->suppress_prefixlen = (int32_t)req_u32(req, body, FRA_SUPPRESS_PREFIXLEN);
    }
    at = req_attr(req, body, 12, FRA_PROTOCOL, &len);
    r->proto = at && len == 1 ? at[0] : 0;
    rule_name(req, body, FRA_IIFNAME, r->iif);
    rule_name(req, body, FRA_OIFNAME, r->oif);
    return 0;
}

/** RTM_NEWRULE and RTM_DELRULE: add the rule asked for, at the default
 * priority (`net_rule_default_priority`) when it names none, or remove the
 * first it selects, and announce the change to the family's group. Returns
 * 0, the error of `rule_asked`, or that of `net_rule_add` or
 * `net_rule_del`. */
static int32_t rule_change(const uint8_t *req, uint16_t type, uint16_t flags, uint32_t body)
{
    struct net_rule r, gone;
    int has_priority;
    int32_t rc = rule_asked(req, body, &r, &has_priority);
    uint32_t lock;

    if (rc) {
        return rc;
    }
    lock = net_lock();
    if (type == RTM_NEWRULE) {
        if (!has_priority) {
            r.priority = net_rule_default_priority(r.ns, r.family);
        }
        rc = net_rule_add(&r, (flags & NLM_F_EXCL) != 0);
        gone = r;
    } else {
        rc = net_rule_del(&r, has_priority, &gone);
    }
    net_unlock(lock);
    if (!rc && !gone.ns) {
        rule_notify(&gone, type == RTM_DELRULE);
    }
    return rc;
}

/** Append a queueing discipline for each interface: `noqueue`, since a
 * frame here goes to the card when it is sent, with no queue in front of
 * it. */
static void qdisc_dump(struct nl_build *b)
{
    int i;

    for (i = 0; i < netdev_seen_count(); i++) {
        const struct netdev *nd = netdev_seen_at(i);
        uint8_t msg[NL_MSG_MAX];
        uint8_t *tcm;

        if (!nd) {
            continue;
        }
        tcm = msg_start(b, msg, RTM_NEWQDISC, NLM_F_MULTI, 20);
        put32(tcm + 4, (uint32_t)nd->index);
        put32(tcm + 12, TC_H_ROOT);
        put32(tcm + 16, 2);
        msg_attr(msg, TCA_KIND, "noqueue", 8);
        nl_append(b, msg);
    }
}

/*
 * The changes a privileged caller asks for, which `ip` sends, made through
 * the operations the interface ioctls use (netif.c, netconf.c, arp.c,
 * route.c, rule.c): each answers 0 or a negative errno, which
 * `change_answer` acknowledges. What this stack cannot hold is refused with
 * EOPNOTSUPP rather than accepted and dropped: on `lo` being taken down, a
 * rename, an MTU but its own and any change of its addresses, routes or
 * neighbours; a route type it does not keep; and a rule selector it does
 * not match.
 */

/** An IPv4 attribute's address in the host's order, or 0 for none or for an
 * attribute that is not four bytes. */
static uint32_t req_ip(const uint8_t *req, uint32_t body, uint32_t fixed, uint16_t type)
{
    uint16_t len;
    const uint8_t *a = req_attr(req, body, fixed, type, &len);

    return a && len == 4
               ? ((uint32_t)a[0] << 24) | ((uint32_t)a[1] << 16) | ((uint32_t)a[2] << 8) | a[3]
               : 0;
}

/** The interface of index `index` of the caller's network namespace
 * (`netdev_seen_by_index`), or NULL. */
static struct netdev *dev_of_index(uint32_t index)
{
    return index > 0x7fffffffu ? 0 : netdev_seen_by_index((int)index);
}

/** Whether `nd` is the own `lo` of a network namespace other than the
 * first, which has the one address 127.0.0.1/8 (`ns_addr_change`). */
static int ns_lo(const struct netdev *nd)
{
    return nd->loopback && nd != netdev_loopback();
}

/** The caller's first interface but `lo`, as `netdev_first` gives the first
 * namespace's, or NULL. */
static struct netdev *first_seen(void)
{
    struct netdev *nd = netdev_seen_at(0);

    return nd && !nd->loopback ? nd : 0;
}

/**
 * Read a link change's IFLA_LINKMODE and IFLA_OPERSTATE into *mode and
 * *oper, each 0 when absent, and when either is there find in *policy the
 * link policy of nd, made on first use. Returns 0; -EINVAL for a mode other
 * than 0 or 1 or an operstate other than IF_OPER_UP or IF_OPER_DORMANT, or
 * either not one byte long; -EOPNOTSUPP for a loopback interface; or
 * -ENOSPC when no policy slot is free.
 */
static int32_t link_policy_asked(const uint8_t *req, uint32_t body, const struct netdev *nd,
                                 const uint8_t **mode, const uint8_t **oper,
                                 struct link_policy **policy)
{
    uint16_t len;
    uint32_t lock;

    *policy = 0;
    *mode = req_attr(req, body, 16, IFLA_LINKMODE, &len);
    if (*mode && (len != 1 || (*mode)[0] > 1)) {
        return -EINVAL;
    }
    *oper = req_attr(req, body, 16, IFLA_OPERSTATE, &len);
    if (*oper && (len != 1 || ((*oper)[0] != IF_OPER_UP && (*oper)[0] != IF_OPER_DORMANT))) {
        return -EINVAL;
    }
    if (!*mode && !*oper) {
        return 0;
    }
    if (nd->loopback) {
        return -EOPNOTSUPP;
    }
    lock = net_lock();
    *policy = policy_of(nd, 1);
    net_unlock(lock);
    return *policy ? 0 : -ENOSPC;
}

/** Apply a link change's mode and operstate, either 0 when absent, to nd's
 * policy: a new mode sets it, dormant mode leaving the link unauthorized
 * until an operstate of IF_OPER_UP authorizes it, and IF_OPER_DORMANT takes
 * the authorization back. Takes net_lock. */
static void link_policy_set(const struct netdev *nd, struct link_policy *policy,
                            const uint8_t *mode, const uint8_t *oper)
{
    uint32_t lock = net_lock();

    if (mode && policy->mode != mode[0]) {
        policy->mode = mode[0];
        policy->authorized = (uint8_t)!mode[0];
    }
    if (oper) {
        policy->authorized = oper[0] == IF_OPER_UP;
    }
    (void)operstate(nd);
    net_unlock(lock);
}

/**
 * The network namespace a link change moves its interface to, as `ip link
 * set DEV netns` names it: by IFLA_NET_NS_PID, a process's, or by
 * IFLA_NET_NS_FD, a descriptor open on one (`net_ns_named`). Returns 1 with
 * `*to` set, NULL for the first; 0 for a request with neither; -EINVAL for
 * an attribute not four bytes long, or `net_ns_named`'s error.
 */
static int32_t link_ns_asked(const uint8_t *req, uint32_t body, const struct netns **to)
{
    uint16_t len;
    const uint8_t *pid = req_attr(req, body, 16, IFLA_NET_NS_PID, &len);
    const uint8_t *fd = pid ? 0 : req_attr(req, body, 16, IFLA_NET_NS_FD, &len);
    int32_t rc;

    if (!pid && !fd) {
        return 0;
    }
    if (len != 4) {
        return -EINVAL;
    }
    rc = net_ns_named(fd != 0, get32(pid ? pid : fd), to);
    return rc ? rc : 1;
}

/** Whether the six bytes at `mac` are a unicast station address, neither a
 * group's nor all zeros, as Linux's is_valid_ether_addr has it. */
static int mac_unicast(const uint8_t *mac)
{
    return !(mac[0] & 1u) && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0;
}

/**
 * The station address a link change's IFLA_ADDRESS gives `nd`, in `*mac`,
 * NULL when it has none or `nd` is no kind's, a card's or a TUN's or TAP's,
 * whose address stays. Returns 0, -EINVAL for an attribute not six bytes
 * long, or -EADDRNOTAVAIL for a group's address or all zeros, as Linux's
 * eth_prepare_mac_addr_change refuses them.
 */
static int32_t link_mac_asked(const uint8_t *req, uint32_t body, const struct netdev *nd,
                              const uint8_t **mac)
{
    uint16_t len = 0;

    *mac = nd->link_kind ? req_attr(req, body, 16, IFLA_ADDRESS, &len) : 0;
    if (*mac && len != 6) {
        return -EINVAL;
    }
    return *mac && !mac_unicast(*mac) ? -EADDRNOTAVAIL : 0;
}

/* What a link change sets after its move and its name, each NULL when the
 * request does not ask: the station address, the MTU, and IFLA_MASTER with
 * the bridge it names, NULL for 0. */
struct link_set {
    const uint8_t *mac, *mtu, *master_attr;
    struct netdev *master;
};

/** Read and check a link change's IFLA_ADDRESS, IFLA_MTU and IFLA_MASTER for
 * `nd` into `*s`. Returns 0, -EINVAL for an MTU out of `nd`'s range, one
 * not four bytes long or an IFLA_MASTER that names no interface of the
 * caller's, or `link_mac_asked`'s error. */
static int32_t link_set_asked(const uint8_t *req, uint32_t body, const struct netdev *nd,
                              struct link_set *s)
{
    uint16_t len;
    int32_t rc;
    const uint8_t *m;

    s->master = 0;
    s->mtu = req_attr(req, body, 16, IFLA_MTU, &len);
    if (s->mtu && (len != 4 || !netdev_mtu_ok(nd, get32(s->mtu)))) {
        return -EINVAL;
    }
    rc = link_mac_asked(req, body, nd, &s->mac);
    if (rc) {
        return rc;
    }
    m = req_attr(req, body, 16, IFLA_MASTER, &len);
    s->master_attr = m;
    if (m && (len != 4 || (get32(m) && !(s->master = netdev_seen_by_index((int)get32(m)))))) {
        return -EINVAL;
    }
    return 0;
}

/** Give `nd` what `s` and the request `req` ask, in Linux's order: the
 * station address, the MTU, up or down by IFF_UP in the change mask, and
 * the bridge. Returns 0, or the error of `netconf_set_up` or
 * `netdev_set_master`. */
static int32_t link_set_apply(const uint8_t *req, struct netdev *nd, const struct link_set *s)
{
    int32_t rc = 0;

    if (s->mac) {
        uint32_t flags = net_lock();

        k_memcpy(nd->mac, s->mac, 6);
        nd->mac_set = 1;
        netdev_port_changed(nd);
        net_unlock(flags);
    }
    if (s->mtu) {
        netdev_set_mtu(nd, get32(s->mtu));
    }
    if (get32(req + NLMSG_HDRLEN + 12) & IFF_UP) {
        int up = (get32(req + NLMSG_HDRLEN + 8) & IFF_UP) != 0;

        if (ns_lo(nd)) {
            rc = netif_ns_lo_set_up(nd, up);
        } else {
            rc = netconf_set_up(nd, up);
        }
    }
    if (!rc && s->master_attr) {
        rc = netdev_set_master(nd, s->master);
    }
    return rc;
}

/** Check a link change's IFF_UP for `nd`, and make the room for the address of
 * an interface that comes up (`netconf_room6`) before anything changes. Returns
 * 0, -EOPNOTSUPP for the machine's `lo` taken down, or -ENOBUFS. */
static int32_t link_up_asked(const uint8_t *req, struct netdev *nd)
{
    if (!(get32(req + NLMSG_HDRLEN + 12) & IFF_UP)) {
        return 0;
    }
    if (!(get32(req + NLMSG_HDRLEN + 8) & IFF_UP)) {
        return nd == netdev_loopback() ? -EOPNOTSUPP : 0;
    }
    return nd == netdev_loopback() || nd6_disabled(nd) ? 0 : netconf_room6(nd);
}

/** RTM_NEWLINK and RTM_SETLINK: first a move to the network namespace of
 * IFLA_NET_NS_PID or IFLA_NET_NS_FD (`link_ns_asked`, `netdev_move`), then
 * a new name by IFLA_IFNAME when the request finds the interface by its
 * index (`netdev_rename`), as Linux's do_setlink moves and renames before
 * the rest; a station address by IFLA_ADDRESS on a kind's interface
 * (`link_mac_asked`), an MTU by IFLA_MTU (`netdev_set_mtu`), up or down by
 * IFF_UP in the change mask, a bridge to join, or none for 0, by IFLA_MASTER
 * (`netdev_set_master`), a link mode by IFLA_LINKMODE and an operstate by
 * IFLA_OPERSTATE (`link_policy_asked`), in Linux's order. The request is
 * checked whole before anything changes, the new name and the bridge in the
 * namespace the move puts the interface in (`netdev_move_ok`,
 * `netdev_rename_ok`, `netdev_master_ok`), and the room for an interface's
 * address made (`link_up_asked`), so that a refused name or bridge leaves the
 * interface where it was, with its configuration. Returns 0,
 * -ENODEV for no such interface, -EINVAL for an
 * MTU out of the interface's range or an IFLA_MTU not four bytes long,
 * -EOPNOTSUPP for the machine's `lo` taken down, since it is always up, and
 * an IFLA_MASTER that names no interface, and the errors of
 * `link_ns_asked`, `netdev_move`, `link_mac_asked`, `link_policy_asked`,
 * `netdev_rename` and `netdev_set_master`. A namespace's `lo` goes up and down
 * (`netif_ns_lo_set_up`). */
static int32_t link_change(const uint8_t *req, uint32_t body)
{
    struct netdev *nd = body >= 16 ? link_asked(req, body) : 0;
    const struct netns *to = 0;
    uint16_t len;
    const uint8_t *a, *mode, *oper;
    struct link_policy *policy;
    struct link_set set;
    int32_t rc, move;

    if (!nd) {
        return -ENODEV;
    }
    move = link_ns_asked(req, body, &to);
    if (move < 0) {
        return move;
    }
    rc = link_set_asked(req, body, nd, &set);
    if (rc) {
        return rc;
    }
    a = req_attr(req, body, 16, IFLA_IFNAME, &len);
    if (a && (get32(req + NLMSG_HDRLEN + 4) == 0 ||
              same_name(nd->name, sizeof(nd->name), (const char *)a, len))) {
        a = 0; /* the name only finds the interface */
    }
    rc = link_up_asked(req, nd);
    if (rc) {
        return rc;
    }
    rc = link_policy_asked(req, body, nd, &mode, &oper, &policy);
    if (rc) {
        return rc;
    }
    if (!move) {
        to = nd->ns;
    }
    if ((move && (rc = netdev_move_ok(nd, to)) != 0) ||
        (a && (rc = netdev_rename_ok(nd, to, (const char *)a, len)) != 0) ||
        (set.master_attr && (rc = netdev_master_ok(nd, set.master, to)) != 0)) {
        return rc;
    }
    if (move && (rc = netdev_move(nd, to)) != 0) {
        return rc;
    }
    if (a && (rc = netdev_rename(nd, (const char *)a, len)) != 0) {
        return rc;
    }
    rc = link_set_apply(req, nd, &set);
    if (rc) {
        call_refused_forget(); /* the changes before it are made */
        return rc;
    }
    if (policy) {
        link_policy_set(nd, policy, mode, oper);
    }
    return 0;
}

/** The 16-byte attribute `type` of a request, or NULL when it has none or
 * one of another length. */
static const uint8_t *req_ip6(const uint8_t *req, uint32_t body, uint32_t fixed, uint16_t type)
{
    uint16_t len;
    const uint8_t *a = req_attr(req, body, fixed, type, &len);

    return a && len == IP6_ADDR_LEN ? a : 0;
}

/**
 * Append the answer to `ip -6 route get`: the route the destination of the
 * request `req`, its RTA_DST, takes, in the scope of its RTA_OIF, as
 * `ip6_route` and `ip6_source` choose the card, the next hop and the
 * source, reported as a route looked up (RTM_F_CLONED); or for ::1 or an
 * address of this machine a local route on `lo`, from that address.
 * Returns 0, -EINVAL for a request with no IPv6 destination, -ENETUNREACH
 * when nothing reaches it, or the error of `ip6_source`.
 */
static int route6_get_msg(struct nl_build *b, const uint8_t *req, uint32_t body)
{
    uint8_t msg[NL_MSG_MAX];
    uint8_t via[IP6_ADDR_LEN], src[IP6_ADDR_LEN];
    struct route6_row route = {0};
    const uint8_t *dst = req_ip6(req, body, 12, RTA_DST);
    uint16_t len;
    const uint8_t *oif = req_attr(req, body, 12, RTA_OIF, &len);
    uint8_t *rtm;
    struct netdev *nd;
    uint32_t lock, mark = req_u32(req, body, RTA_MARK), was_mark;
    const struct netns *was_ns;
    int local, rc = 0;

    if (!dst) {
        return -EINVAL;
    }
    lock = net_lock();
    was_mark = ip_mark;
    was_ns = ip_ns;
    ip_mark = mark;
    ip_ns = net_ns_here();
    route.table = RT_TABLE_MAIN;
    local = ip6_is_loopback(dst) || (!ip6_is_multicast(dst) && netdev_owner6(dst) != 0);
    if (local)
        nd = netif_lo_of(ip_ns);
    else if (ip6_link_scoped(dst) || ip6_is_multicast(dst))
        nd = ip6_route(dst, oif && len == 4 ? (int)get32(oif) : 0, via);
    else
        nd = route6_resolve_mark(dst, oif && len == 4 ? (int)get32(oif) : 0, mark, &route);
    if (nd && local) {
        k_memcpy(src, dst, IP6_ADDR_LEN);
    } else if (nd) {
        rc = ip6_source(nd, dst, src);
    }
    ip_mark = was_mark;
    ip_ns = was_ns;
    net_unlock(lock);
    if (!nd) {
        return -ENETUNREACH;
    }
    if (rc != 0) {
        return rc;
    }
    if (local) {
        route.table = RT_TABLE_LOCAL;
    }
    rtm = msg_start(b, msg, RTM_NEWROUTE, 0, 12);
    rtm[0] = AF_INET6;
    rtm[1] = 128;
    rtm[4] = (uint8_t)(route.table < 256 ? route.table : RT_TABLE_COMPAT);
    rtm[6] = RT_SCOPE_UNIVERSE;
    rtm[7] = local ? RTN_LOCAL : RTN_UNICAST;
    put32(rtm + 8, RTM_F_CLONED);
    msg_attr32(msg, RTA_TABLE, route.table);
    msg_attr(msg, RTA_DST, dst, IP6_ADDR_LEN);
    if (mark) {
        msg_attr32(msg, RTA_MARK, mark);
    }
    msg_attr32(msg, RTA_OIF, (uint32_t)nd->index);
    msg_attr(msg, RTA_PREFSRC, src, IP6_ADDR_LEN);
    if (!ip6_is_unspecified(route.gw)) {
        msg_attr(msg, RTA_GATEWAY, route.gw, IP6_ADDR_LEN);
    }
    nl_append(b, msg);
    return 0;
}

/* Attributes of an IPv6 address request after decoding the netlink message. */
struct addr6_options {
    const uint8_t *peer;
    uint32_t flags, valid, preferred, metric;
};

/** Read the optional lifetime, prefix metric and full flag word. */
static void read_addr6_options(const uint8_t *req, uint32_t body, struct addr6_options *opts)
{
    uint16_t len;
    const uint8_t *a = req_attr(req, body, 8, IFA_FLAGS, &len);
    opts->flags = a && len == 4 ? get32(a) : req[NLMSG_HDRLEN + 2];
    a = req_attr(req, body, 8, IFA_CACHEINFO, &len);
    opts->preferred = a && len >= 8 ? get32(a) : NETDEV_LIFETIME_FOREVER;
    opts->valid = a && len >= 8 ? get32(a + 4) : NETDEV_LIFETIME_FOREVER;
    a = req_attr(req, body, 8, IFA_RT_PRIORITY, &len);
    opts->metric = a && len == 4 ? get32(a) : 0;
    opts->peer = req_ip6(req, body, 8, IFA_ADDRESS);
}

/** Apply an accepted address change while its table slot is locked. */
static void update_addr6(struct netdev *nd, struct netdev_addr6 *held,
                         const struct addr6_options *opts, int replace)
{
    struct netdev_addr6 next = *held;
    next.noprefix = (opts->flags & IFA_F_NOPREFIXROUTE) != 0;
    if (opts->peer && !ip6_equal(held->addr, opts->peer))
        k_memcpy(next.peer, opts->peer, IP6_ADDR_LEN);
    next.since = tick_count();
    next.preferred = opts->preferred;
    next.valid = opts->valid;
    next.flags &= ~(NETDEV_A6_DEPRECATED | NETDEV_A6_PERMANENT | NETDEV_A6_NODAD);
    next.flags |= (opts->flags & NETDEV_A6_NODAD) | (!opts->preferred ? NETDEV_A6_DEPRECATED : 0) |
                  (opts->valid == NETDEV_LIFETIME_FOREVER ? NETDEV_A6_PERMANENT : 0);
    if (opts->metric)
        next.metric = opts->metric;
    route6_address_update(nd, replace ? held : 0, &next);
    *held = next;
    nd6_by_count(0);
}

/** Change the IPv6 address selected by its local address and, on deletion,
 * its prefix length. A distinct IFA_ADDRESS supplies its peer. */
static int32_t addr6_change(const uint8_t *req, uint16_t type, uint16_t flags, uint32_t body)
{
    struct netdev *nd = dev_of_index(get32(req + NLMSG_HDRLEN + 4));
    const uint8_t *addr = req_ip6(req, body, 8, IFA_LOCAL);
    struct addr6_options opts;
    struct netdev_addr6 *held;
    uint32_t lock;
    int rc = 0, prefix = req[NLMSG_HDRLEN + 1];
    read_addr6_options(req, body, &opts);
    if (!addr)
        addr = opts.peer;
    if (!nd)
        return -ENODEV;
    if (!addr || prefix > 128)
        return -EINVAL;
    lock = net_lock();
    held = netdev_addr6_of(nd, addr);
    if (type == RTM_DELADDR) {
        rc = held && prefix == held->prefix ? netconf_del_address6(nd, addr) : -EADDRNOTAVAIL;
    } else if (!opts.valid || opts.preferred > opts.valid) {
        rc = -EINVAL;
    } else if (held) {
        if ((flags & NLM_F_EXCL) || !(flags & NLM_F_REPLACE))
            rc = -EEXIST;
        else
            update_addr6(nd, held, &opts, 1);
    } else {
        rc = netconf_insert_address6(nd, addr, prefix, (int)(opts.flags & NETDEV_A6_NODAD),
                                     opts.valid, opts.preferred);
        if (!rc)
            update_addr6(nd, netdev_addr6_of(nd, addr), &opts, 0);
    }
    net_unlock(lock);
    return rc;
}

/** RTM_NEWADDR and RTM_DELADDR on a network namespace's `lo` `nd`, whose one
 * address is 127.0.0.1/8: added, with NLM_F_EXCL -EEXIST when it is there,
 * or removed, -EADDRNOTAVAIL when it is not. Any other is -EOPNOTSUPP. */
static int32_t ns_addr_change(struct netdev *nd, uint32_t ip, uint32_t prefix, uint16_t type,
                              uint16_t flags)
{
    uint32_t lock;

    if (ip != 0x7F000001u || (type == RTM_NEWADDR && prefix != 8)) {
        return -EOPNOTSUPP;
    }
    if (type == RTM_DELADDR && nd->ip != ip) {
        return -EADDRNOTAVAIL;
    }
    if (type != RTM_DELADDR && nd->ip == ip) {
        return (flags & NLM_F_EXCL) ? -EEXIST : 0;
    }
    lock = net_lock();
    nd->ip = type == RTM_DELADDR ? 0 : ip;
    nd->mask = type == RTM_DELADDR ? 0 : 0xFF000000u;
    net_unlock(lock);
    return 0;
}

/** Set creation attributes on insertion, renew the address's lifetimes and
 * have the timer of the lifetimes look at them. */
static void set_addr4_options(struct netdev *nd, int slot, const uint8_t *req, uint32_t body,
                              const uint8_t *ci, int fresh)
{
    uint16_t len;
    const uint8_t *at = req_attr(req, body, 8, IFA_FLAGS, &len);
    struct addr4_routes *opts = &NETDEV_ADDR4(nd, slot + 1);
    uint32_t preferred = ci ? get32(ci) : NETDEV_LIFETIME_FOREVER;
    uint32_t valid = ci ? get32(ci + 4) : NETDEV_LIFETIME_FOREVER;
    uint64_t now = tick_count();
    uint32_t metric;
    opts->updated = (uint32_t)TICKS_TO_CLOCK(now);
    if (fresh) {
        opts->given_broadcast = 1;
        opts->broadcast = req_ip(req, body, 8, IFA_BROADCAST);
        opts->noprefix = at && len == 4 && (get32(at) & IFA_F_NOPREFIXROUTE);
        opts->created = opts->updated;
    }
    opts->valid_until = valid == NETDEV_LIFETIME_FOREVER ? 0 : now + (uint64_t)valid * TICK_HZ;
    opts->preferred_until =
        preferred == NETDEV_LIFETIME_FOREVER ? 0 : now + (uint64_t)preferred * TICK_HZ;
    opts->deprecated = !preferred;
    if (opts->valid_until || opts->preferred_until) {
        netconf_lifetimes_start();
    }
    at = req_attr(req, body, 8, IFA_PROTO, &len);
    opts->proto = at && len == 1 ? *at : 0;
    at = req_attr(req, body, 8, IFA_RT_PRIORITY, &len);
    metric = at && len == 4 ? get32(at) : 0;
    netdev_prefix_metric(nd, slot, metric, fresh);
}

/** Set the prefix metric and broadcast attributes of a netlink address. */
static int addr4_add(const uint8_t *req, uint32_t body, struct netdev *nd, uint32_t ip,
                     uint32_t mask, const uint32_t *peer)
{
    uint16_t flags = get16(req + 6), len;
    const uint8_t *ci = req_attr(req, body, 8, IFA_CACHEINFO, &len);
    uint32_t lock;
    int r;
    if (ci && (len != 16 || !get32(ci + 4) || get32(ci) > get32(ci + 4)))
        return -EINVAL;
    if (!ip)
        return 0;
    lock = net_lock();
    r = netconf_add_address(nd, ip, mask, peer, req[NLMSG_HDRLEN + 3]);
    if (!r || (r == -EEXIST && (flags & NLM_F_REPLACE) && !(flags & NLM_F_EXCL))) {
        int slot = netconf_addr_find(nd, ip, mask, peer ? peer : &ip);
        if (slot < nd->naddr2)
            set_addr4_options(nd, slot, req, body, ci, !r);
        r = 0;
    }
    net_unlock(lock);
    return r;
}

/** RTM_NEWADDR and RTM_DELADDR: an address of an interface and its prefix,
 * its first or another. Returns the result of `netconf_add_address` or
 * `netconf_del_address`; -ENODEV for no such interface; -EINVAL for a
 * missing local address on add; and to add one the interface has, 0, or -EEXIST
 * with NLM_F_EXCL. On `lo` only that last is answered, and the rest is
 * EOPNOTSUPP. A request of AF_INET6 is `addr6_change`'s, and EOPNOTSUPP for
 * the `lo` of a network namespace other than the first. */
static int32_t addr_change(const uint8_t *req, uint16_t type, uint16_t flags, uint32_t body)
{
    struct netdev *nd;
    uint32_t prefix, ip, peer, mask;
    const uint32_t *dst;
    const uint8_t *local, *destination;
    uint16_t len;

    if (body < 8) {
        return -ENODEV;
    }
    nd = dev_of_index(get32(req + NLMSG_HDRLEN + 4));
    if (req[NLMSG_HDRLEN] == AF_INET6) {
        return nd && ns_lo(nd) ? -EOPNOTSUPP : addr6_change(req, type, flags, body);
    }
    if (!nd) {
        return -ENODEV;
    }
    prefix = req[NLMSG_HDRLEN + 1];
    ip = req_ip(req, body, 8, IFA_LOCAL);
    peer = req_ip(req, body, 8, IFA_ADDRESS);
    local = req_attr(req, body, 8, IFA_LOCAL, &len);
    if ((local && len != 4) || (!local && type != RTM_DELADDR))
        return -EINVAL;
    destination = req_attr(req, body, 8, IFA_ADDRESS, &len);
    if (destination && len != 4)
        return -EINVAL;
    dst = destination ? &peer : 0;
    if (type == RTM_DELADDR && local && !ip)
        return -EADDRNOTAVAIL;
    if (ns_lo(nd)) {
        return ns_addr_change(nd, ip, prefix, type, flags);
    }
    if (nd->loopback) {
        return type == RTM_NEWADDR && netdev_holds(nd, ip) ? ((flags & NLM_F_EXCL) ? -EEXIST : 0)
                                                           : -EOPNOTSUPP;
    }
    if (prefix > 32) {
        return -EINVAL;
    }
    mask = prefix ? 0xFFFFFFFFu << (32 - prefix) : 0;
    if (type == RTM_DELADDR) {
        return netconf_del_address(nd, ip, mask, dst);
    }
    return addr4_add(req, body, nd, ip, mask, dst);
}

/** The interface a route request is for: the one RTA_OIF names, NULL when
 * that is no interface, or, with no RTA_OIF, the one whose subnet has the
 * gateway `gw`, or the first. */
static struct netdev *route_dev(const uint8_t *req, uint32_t body, uint32_t gw)
{
    uint16_t len;
    const uint8_t *oif = req_attr(req, body, 12, RTA_OIF, &len);
    int i;

    if (oif) {
        return len == 4 ? dev_of_index(get32(oif)) : 0;
    }
    for (i = 0; i < netdev_seen_count(); i++) {
        struct netdev *at = netdev_seen_at(i);

        if (at && netdev_gateway_reachable(at, gw)) {
            return at;
        }
    }
    return first_seen();
}

/** Whether the route type `type` is one that has no interface. */
static int typed_route(uint8_t type)
{
    return type >= NETDEV_RTN_BLACKHOLE && type <= NETDEV_RTN_THROW;
}

/** Apply an IPv6 route to the named interface, or resolve its gateway; a
 * route of a type with no interface goes on `lo`, whatever RTA_OIF says, as
 * Linux puts it there, and its deletion with RTA_OIF finds it only by `lo`.
 * Unspecified delete selectors match any route in the selected table. */
static int32_t route6_change(const uint8_t *req, uint16_t type, uint16_t flags, uint32_t body)
{
    struct route6_row row = {0};
    uint8_t via[IP6_ADDR_LEN];
    const uint8_t *dst = req_ip6(req, body, 12, RTA_DST);
    const uint8_t *gw = req_ip6(req, body, 12, RTA_GATEWAY);
    const uint8_t *src = req_ip6(req, body, 12, RTA_PREFSRC);
    struct netdev *nd = 0;
    uint16_t len;
    const uint8_t *at = req_attr(req, body, 12, RTA_PRIORITY, &len);
    int del = type == RTM_DELROUTE;
    row.metric = at && len == 4 ? get32(at) : 0;
    row.proto = req[NLMSG_HDRLEN + 5];
    row.plen = req[NLMSG_HDRLEN + 1];
    row.type = req[NLMSG_HDRLEN + 7];
    row.table = route_table(req, body);
    row.local = row.table == RT_TABLE_LOCAL;
    if (src)
        k_memcpy(row.prefsrc, src, IP6_ADDR_LEN);
    if (dst)
        k_memcpy(row.dst, dst, IP6_ADDR_LEN);
    if (gw)
        k_memcpy(row.gw, gw, IP6_ADDR_LEN);
    at = req_attr(req, body, 12, RTA_OIF, &len);
    if (typed_route(row.type)) {
        if (gw)
            return -EINVAL;
        if (del && at && !(nd = len == 4 ? dev_of_index(get32(at)) : 0))
            return -ENODEV;
        if (!del)
            nd = netif_lo_of(net_ns_here());
    } else if (at) {
        nd = len == 4 ? dev_of_index(get32(at)) : 0;
        if (!nd)
            return -ENODEV;
    } else if (!del) {
        uint32_t lock = net_lock();
        const struct netns *was = ip_ns;

        ip_ns = net_ns_here();
        nd = gw ? ip6_route(gw, 0, via) : first_seen();
        ip_ns = was;
        net_unlock(lock);
    }
    if (!del && !nd)
        return -ENODEV;
    return route6_change_row(nd, &row, del, (flags & NLM_F_REPLACE) != 0);
}

/** Whether the request names a route this stack keeps: of the local
 * table, a local route, or for IPv4 a broadcast one; of any other table, a
 * unicast route or one of a type with no interface; a type of 0 for any. */
static int supported_route(const uint8_t *req, uint32_t body)
{
    uint32_t table = route_table(req, body);
    uint8_t kind = req[NLMSG_HDRLEN + 7];
    if (table == RT_TABLE_LOCAL)
        return !kind || kind == RTN_LOCAL ||
               (kind == RTN_BROADCAST && req[NLMSG_HDRLEN] == AF_INET);
    return !kind || kind == RTN_UNICAST || typed_route(kind);
}

/** The interface `*nd` an IPv4 route request `req` for `r` is for, as
 * `route_change` says: the namespace's `lo` for an addition of a type with
 * no interface, NULL for a deletion that names none, else `route_dev`'s.
 * Returns 0 or the request's error. */
static int32_t route4_dev(const uint8_t *req, uint32_t body, const struct netdev_rt *r, int del,
                          struct netdev **nd)
{
    uint16_t len;
    const uint8_t *oif = req_attr(req, body, 12, RTA_OIF, &len);

    *nd = 0;
    if (typed_route(r->type)) {
        if (!del && (r->gw || oif))
            return -EINVAL;
        if (del && oif)
            return -ESRCH;
        if (!del && !(*nd = netif_lo_of(net_ns_here())))
            return -ENODEV;
        return 0;
    }
    if (del && !oif) {
        return 0;
    }
    *nd = route_dev(req, body, r->gw);
    if (!*nd) {
        return -ENODEV;
    }
    return (*nd)->loopback ? -EOPNOTSUPP : 0;
}

/** RTM_NEWROUTE and RTM_DELROUTE: the default route of an interface, which
 * is its gateway, the route a subnet implies, which is there while its
 * address is, and any other route, which goes in its table: the main for
 * none, the local, or a numbered one. A route of a type with no interface
 * names neither an interface nor a gateway, so that a deletion of one that
 * names an interface finds none, as Linux's fib_nh_match. Returns 0 or a
 * negative errno: -ENODEV for no interface, -EOPNOTSUPP on `lo` or for a
 * type this stack does not keep, -EINVAL for a prefix past 32 or an
 * interface or gateway of a route that can have none, -ESRCH for no such
 * route, or that of the change. A request of AF_INET6 is `route6_change`'s.
 */
static int32_t route_change(const uint8_t *req, uint16_t type, uint16_t flags, uint32_t body)
{
    struct netdev_rt r = {0};
    int rc, del = type == RTM_DELROUTE;
    uint32_t lock;
    struct netdev *nd;
    uint32_t dst_len = body >= 12 ? req[NLMSG_HDRLEN + 1] : 0;
    uint16_t len;
    const uint8_t *prio = req_attr(req, body, 12, RTA_PRIORITY, &len);

    if (body < 12) {
        return -EINVAL;
    }
    if (!supported_route(req, body))
        return -EOPNOTSUPP;
    if (req[NLMSG_HDRLEN] == AF_INET6) {
        return route6_change(req, type, flags, body);
    }
    r.gw = req_ip(req, body, 12, RTA_GATEWAY);
    r.dst = req_ip(req, body, 12, RTA_DST);
    r.metric = prio && len == 4 ? get32(prio) : 0;
    r.mask = dst_len == 0 || dst_len > 32 ? 0 : 0xFFFFFFFFu << (32 - dst_len);
    r.type = req[NLMSG_HDRLEN + 7];
    r.table = route_table(req, body);
    rc = route4_dev(req, body, &r, del, &nd);
    if (rc) {
        return rc;
    }
    if (dst_len > 32) {
        return -EINVAL;
    }
    r.proto = req[NLMSG_HDRLEN + 5];
    r.scope = req[NLMSG_HDRLEN + 6];
    r.prefsrc = req_ip(req, body, 12, RTA_PREFSRC);
    lock = net_lock();
    if (r.table == RT_TABLE_LOCAL) {
        r.kind = r.type == RTN_LOCAL       ? NETDEV_RT_LOCAL
                 : r.type == RTN_BROADCAST ? NETDEV_RT_BROADCAST
                                           : 0;
        rc = netdev_local_route_change(nd, &r, del, (flags & NLM_F_REPLACE) != 0);
    } else {
        rc = netdev_route_change(nd, &r, del, (flags & NLM_F_REPLACE) != 0);
    }
    net_unlock(lock);
    return rc;
}

/** RTM_DELNEIGH: forget a mapping, which `ip neigh flush` asks for each;
 * RTM_NEWNEIGH: store one by hand, permanent when its state says so, which
 * `ip neigh add ... nud permanent` asks; of the ARP cache, or of the IPv6
 * neighbour cache for AF_INET6. Returns the result of `arp_forget` or
 * `arp_set`, or of `nd6_forget` or `nd6_set`; -EINVAL for a request
 * without an address of its family, with an index no interface has, or, to
 * store, without an interface or a six-byte MAC; or -EOPNOTSUPP on `lo`. */
static int32_t neigh_change(const uint8_t *req, uint16_t type, uint32_t body)
{
    int v6 = body >= 12 && req[NLMSG_HDRLEN] == AF_INET6;
    uint32_t ip = v6 ? 0 : req_ip(req, body, 12, NDA_DST);
    const uint8_t *ip6 = v6 ? req_ip6(req, body, 12, NDA_DST) : 0;
    uint32_t index = body >= 12 ? get32(req + NLMSG_HDRLEN + 4) : 0;
    struct netdev *nd = index != 0 ? dev_of_index(index) : 0;
    uint16_t len;
    const uint8_t *mac = req_attr(req, body, 12, NDA_LLADDR, &len);
    int permanent = (get16(req + NLMSG_HDRLEN + 8) & NUD_PERMANENT) != 0;

    if ((v6 ? !ip6 : ip == 0) || (index != 0 && !nd)) {
        return -EINVAL;
    }
    if (nd && nd->loopback) {
        return -EOPNOTSUPP;
    }
    if (type == RTM_DELNEIGH) {
        return v6 ? nd6_forget(nd, ip6) : arp_forget(nd, ip);
    }
    if (!nd || !mac || len != 6) {
        return -EINVAL;
    }
    return v6 ? nd6_set(nd, ip6, mac, permanent) : arp_set(nd, ip, mac, permanent);
}

const uint8_t *netlink_attr(const uint8_t *at, uint32_t len, uint16_t type, uint16_t *alen)
{
    const uint8_t *end = at + len;

    while (at + 4 <= end) {
        uint16_t l = get16(at);

        if (l < 4 || at + l > end) {
            break;
        }
        if ((get16(at + 2) & NLA_TYPE_MASK) == type) {
            *alen = (uint16_t)(l - 4u);
            return at + 4;
        }
        at += (l + 3u) & ~3u;
    }
    return 0;
}

/** The four-byte attribute `type` among the `len` bytes at `at` into `*v`:
 * 1, 0 when there is none, or -EINVAL for one of another length. */
static int attr_u32(const uint8_t *at, uint32_t len, uint16_t type, uint32_t *v)
{
    uint16_t alen;
    const uint8_t *a = netlink_attr(at, len, type, &alen);

    if (!a) {
        return 0;
    }
    if (alen != 4) {
        return -EINVAL;
    }
    *v = get32(a);
    return 1;
}

int netlink_link_args(const uint8_t *ifi, uint32_t len, struct netdev_link_args *a)
{
    const uint8_t *at = ifi + 16;
    uint32_t n, v = 0;
    uint16_t alen;
    int32_t rc, by_fd;

    k_memset(a, 0, sizeof(*a));
    a->ns = net_ns_here();
    if (len < 16) {
        return -EINVAL;
    }
    n = len - 16;
    a->flags = get32(ifi + 8);
    a->change = get32(ifi + 12);
    a->name = (const char *)netlink_attr(at, n, IFLA_IFNAME, &alen);
    a->name_len = a->name ? alen : 0;
    a->mac = netlink_attr(at, n, IFLA_ADDRESS, &alen);
    if (a->mac && alen != 6) {
        return -EINVAL;
    }
    if (a->mac && !mac_unicast(a->mac)) {
        return -EADDRNOTAVAIL;
    }
    if ((rc = attr_u32(at, n, IFLA_MTU, &a->mtu)) < 0 ||
        (rc && (a->mtu < NETDEV_ETH_MTU_MIN || a->mtu > NETDEV_ETH_MTU_MAX))) {
        return -EINVAL;
    }
    if ((rc = attr_u32(at, n, IFLA_MASTER, &v)) < 0) {
        return rc;
    }
    a->master = (int)v;
    by_fd = 0;
    rc = attr_u32(at, n, IFLA_NET_NS_PID, &v);
    if (rc == 0) {
        rc = attr_u32(at, n, IFLA_NET_NS_FD, &v);
        by_fd = 1;
    }
    if (rc < 0) {
        return rc;
    }
    return rc ? net_ns_named(by_fd, v, &a->ns) : 0;
}

/** The error `rc` of an interface that was not made, or was removed again,
 * noted by `call_refused_note` when it is want of memory. */
static int32_t link_refused(int32_t rc)
{
    return rc == -ENOMEM || rc == -ENOBUFS ? call_refused_note(rc) : rc;
}

/**
 * RTM_NEWLINK with NLM_F_CREATE for an interface there is not: make it by
 * the kind its IFLA_LINKINFO names in IFLA_INFO_KIND, through the kind's
 * registration (`netdev_link_kind_find`), as the request's attributes ask
 * (`netlink_link_args`), with its IFLA_INFO_DATA; then join it to the
 * bridge of IFLA_MASTER, in its own namespace, and bring it up when the
 * flags ask, as Linux's rtnl_newlink, removing it again when either fails.
 * Returns 0, -EOPNOTSUPP for no kind or one not registered, as Linux
 * answers an unknown device type, -EINVAL for an IFLA_MASTER that names no
 * interface, or the error of `netlink_link_args`, the kind,
 * `netdev_set_master` or `netconf_set_up`.
 */
static int32_t link_create(const uint8_t *req, uint32_t body)
{
    const uint8_t *attrs = req + NLMSG_HDRLEN + 16;
    const uint8_t *info, *kind_name, *data;
    uint16_t info_len = 0, kind_len = 0, data_len = 0;
    const struct netdev_link_kind *kind = 0;
    struct netdev_link_args a;
    struct netdev *nd = 0, *master = 0;
    int32_t rc;

    if (body < 16) {
        return -EINVAL;
    }
    info = netlink_attr(attrs, body - 16, IFLA_LINKINFO, &info_len);
    kind_name = info ? netlink_attr(info, info_len, IFLA_INFO_KIND, &kind_len) : 0;
    if (kind_name) {
        kind = netdev_link_kind_find((const char *)kind_name, kind_len);
    }
    if (!kind) {
        return -EOPNOTSUPP;
    }
    rc = netlink_link_args(req + NLMSG_HDRLEN, body, &a);
    if (rc) {
        return rc;
    }
    if (a.master) {
        master = netdev_by_index(a.master);
        if (!master || master->ns != a.ns) {
            return -EINVAL;
        }
    }
    data = netlink_attr(info, info_len, IFLA_INFO_DATA, &data_len);
    rc = kind->newlink(&a, data, data ? data_len : 0, &nd);
    if (rc) {
        return link_refused(rc);
    }
    if (master) {
        rc = netdev_set_master(nd, master);
    }
    if (!rc && netdev_link_args_up(&a)) {
        rc = netconf_set_up(nd, 1);
    }
    if (rc && kind->dellink) {
        (void)kind->dellink(nd);
        rc = link_refused(rc);
    }
    return rc;
}

/** RTM_DELLINK: remove the interface the request names by its kind's
 * `dellink`. Returns its result, -ENODEV for no such interface, or
 * -EOPNOTSUPP for one no kind of link made or whose kind keeps it, as Linux
 * answers for a device without rtnl_link_ops. */
static int32_t link_delete(const uint8_t *req, uint32_t body)
{
    struct netdev *nd = body >= 16 ? link_asked(req, body) : 0;

    if (!nd) {
        return -ENODEV;
    }
    if (!nd->link_kind || !nd->link_kind->dellink) {
        return -EOPNOTSUPP;
    }
    return nd->link_kind->dellink(nd);
}

/** Whether `type` asks for a change rather than a reading. */
static int is_change(uint16_t type)
{
    return type == RTM_NEWLINK || type == RTM_DELLINK || type == RTM_SETLINK ||
           type == RTM_NEWADDR || type == RTM_DELADDR || type == RTM_NEWROUTE ||
           type == RTM_DELROUTE || type == RTM_NEWNEIGH || type == RTM_DELNEIGH ||
           type == RTM_NEWRULE || type == RTM_DELRULE;
}

/** Make the change `req` asks for in the caller's network namespace:
 * -EPERM for a caller without privilege over it, -EEXIST for a RTM_NEWLINK
 * with NLM_F_CREATE and NLM_F_EXCL that names an interface there is, else
 * its handler's result. */
static int32_t change(const uint8_t *req, uint16_t type, uint16_t flags, uint32_t body)
{
    if (!net_admin()) {
        return -EPERM;
    }
    if (type == RTM_NEWLINK && (flags & NLM_F_CREATE)) {
        if (!(body >= 16 && link_asked(req, body))) {
            return link_create(req, body);
        }
        if (flags & NLM_F_EXCL) {
            return -EEXIST;
        }
    }
    if (type == RTM_NEWLINK || type == RTM_SETLINK) {
        return link_change(req, body);
    }
    if (type == RTM_DELLINK) {
        return link_delete(req, body);
    }
    if (type == RTM_NEWADDR || type == RTM_DELADDR) {
        return addr_change(req, type, flags, body);
    }
    if (type == RTM_NEWROUTE || type == RTM_DELROUTE) {
        return route_change(req, type, flags, body);
    }
    if (type == RTM_NEWNEIGH || type == RTM_DELNEIGH) {
        return neigh_change(req, type, body);
    }
    if (type == RTM_NEWRULE || type == RTM_DELRULE) {
        return rule_change(req, type, flags, body);
    }
    return -EOPNOTSUPP;
}

/** Append the message that ends a dump, with `req` NULL, or an NLMSG_ERROR
 * of `error` answering the request whose header is `req`, 0 being an
 * acknowledgement. */
static void end_msg(struct nl_build *b, const uint8_t *req, int32_t error)
{
    uint8_t msg[NL_MSG_MAX];
    uint8_t *body;

    if (!req) {
        body = msg_start(b, msg, NLMSG_DONE, NLM_F_MULTI, 4);
        put32(body, 0);
    } else {
        body = msg_start(b, msg, NLMSG_ERROR, 0, 4 + NLMSG_HDRLEN);
        put32(body, (uint32_t)error);
        k_memcpy(body + 4, req, NLMSG_HDRLEN);
    }
    nl_append(b, msg);
    b->ended = 1;
}

/** Make the change `req` asks for and acknowledge it: with its error, or
 * with 0 when NLM_F_ACK asks for an acknowledgement. One refused memory before
 * anything changed keeps its error in the mark (`call_refused_note`). */
static void change_answer(struct nl_build *b, const uint8_t *req, uint16_t type, uint16_t flags,
                          uint32_t body)
{
    int32_t rc = change(req, type, flags, body);
    uint32_t lock = net_lock();

    b->refused = call_refused_is(rc);
    watch_run();
    net_unlock(lock);
    if (rc != 0 || (flags & NLM_F_ACK)) {
        end_msg(b, req, rc);
    }
}

/**
 * Append the configuration of `family` of the interface of index `index`,
 * or of all and of the default with Linux's -1 and -2, as `ip netconf`
 * reads it: forwarding, the reverse-path filter, which IPv6 has not,
 * multicast forwarding, proxy ARP or neighbour discovery, and the routes
 * through a link that is down. Each is 0, since this stack does none of
 * them, but forwarding, which is `net.ipv4.conf.*.forwarding`
 * (`netconf4_conf_get`) or `net.ipv6.conf.*.forwarding` (`nd6_conf_get`)
 * of the caller's network namespace.
 */
static void netconf_msg(struct nl_build *b, uint8_t family, uint32_t index, uint16_t flags)
{
    uint8_t msg[NL_MSG_MAX];
    uint8_t *ncm = msg_start(b, msg, RTM_NEWNETCONF, flags, 4);
    int32_t forwarding = 0;
    uint16_t a;

    if (family == AF_INET6) {
        (void)nd6_conf_get(index == NETCONFA_IFINDEX_ALL       ? ND6_CONF_ALL
                           : index == NETCONFA_IFINDEX_DEFAULT ? ND6_CONF_DEFAULT
                                                               : (int)index,
                           ND6_FORWARDING, &forwarding);
    } else {
        (void)netconf4_conf_get(index == NETCONFA_IFINDEX_ALL       ? NETCONF4_CONF_ALL
                                : index == NETCONFA_IFINDEX_DEFAULT ? NETCONF4_CONF_DEFAULT
                                                                    : (int)index,
                                NETCONF4_FORWARDING, &forwarding);
    }
    ncm[0] = family;
    msg_attr32(msg, NETCONFA_IFINDEX, index);
    for (a = NETCONFA_FORWARDING; a <= NETCONFA_IGNORE_ROUTES_WITH_LINKDOWN; a++) {
        if (family != AF_INET6 || a != NETCONFA_RP_FILTER) {
            msg_attr32(msg, a, a == NETCONFA_FORWARDING ? (uint32_t)forwarding : 0);
        }
    }
    nl_append(b, msg);
}

/** RTM_GETNETCONF: with NLM_F_DUMP, a message for each interface, then all
 * and the default, for IPv4, for IPv6, or for both with any family;
 * otherwise the one its NETCONFA_IFINDEX names, of IPv6 for AF_INET6 and
 * of IPv4 for any other, EINVAL with none and ENODEV for an index no
 * interface has. */
static void netconf_answer(struct nl_build *b, const uint8_t *req, uint16_t flags, uint32_t body)
{
    uint16_t len;
    const uint8_t *at;
    uint32_t index;
    uint8_t family = body >= 1 ? req[NLMSG_HDRLEN] : 0, f;
    int i;

    if ((flags & NLM_F_DUMP) == NLM_F_DUMP) {
        for (f = AF_INET; f <= AF_INET6; f = (uint8_t)(f == AF_INET ? AF_INET6 : 255)) {
            if (family != 0 && family != f) {
                continue;
            }
            for (i = 0; i < netdev_seen_count(); i++) {
                const struct netdev *nd = netdev_seen_at(i);

                if (nd) {
                    netconf_msg(b, f, (uint32_t)nd->index, NLM_F_MULTI);
                }
            }
            netconf_msg(b, f, NETCONFA_IFINDEX_ALL, NLM_F_MULTI);
            netconf_msg(b, f, NETCONFA_IFINDEX_DEFAULT, NLM_F_MULTI);
        }
        end_msg(b, 0, 0);
        return;
    }
    at = req_attr(req, body, 4, NETCONFA_IFINDEX, &len);
    if (!at || len != 4) {
        end_msg(b, req, -EINVAL);
        return;
    }
    index = get32(at);
    if (index != NETCONFA_IFINDEX_ALL && index != NETCONFA_IFINDEX_DEFAULT &&
        !dev_of_index(index)) {
        end_msg(b, req, -ENODEV);
        return;
    }
    netconf_msg(b, family == AF_INET6 ? AF_INET6 : AF_INET, index, 0);
}

/** Answer the NETLINK_ROUTE reading of `type` that is no dump, whose header is
 * `req` and whose body of `body` bytes follows it: the interface, the route or
 * the configuration it asks about. */
static void read_one(struct nl_build *b, const uint8_t *req, uint16_t type, uint16_t flags,
                     uint32_t body)
{
    int rc = 0;

    if (type == RTM_GETLINK && body >= 16) {
        const struct netdev *nd = link_asked(req, body);

        if (nd) {
            link_msg(b, nd, 0);
        } else {
            rc = -ENODEV;
        }
    } else if (type == RTM_GETROUTE) {
        rc = body >= 12 && req[NLMSG_HDRLEN] == AF_INET6 ? route6_get_msg(b, req, body)
                                                         : route_get_msg(b, req, body);
    } else if (type == RTM_GETNETCONF) {
        netconf_answer(b, req, flags, body);
    } else {
        rc = -EOPNOTSUPP;
    }
    if (rc != 0) {
        end_msg(b, req, rc);
    }
}

/** Write the addresses of the caller's network namespace that are of `family`,
 * AF_INET or AF_INET6, or of both for another, IPv4 first. */
static void addr_dump(struct nl_build *b, uint8_t family)
{
    int i, n = netdev_seen_count();

    for (i = 0; family != AF_INET6 && i < n; i++) {
        if (netdev_seen_at(i)) {
            addr_msgs(b, netdev_seen_at(i));
        }
    }
    for (i = 0; family != AF_INET && i < n; i++) {
        if (netdev_seen_at(i)) {
            addr6_msgs(b, netdev_seen_at(i));
        }
    }
}

/** Answer the NETLINK_ROUTE dump of `type`, whose header is `req` and whose
 * body of `body` bytes follows it, about the caller's network namespace: its
 * interfaces, addresses, routes, neighbours, rules, queueing disciplines or
 * configurations. A namespace's own `lo` is listed after its other interfaces,
 * and asked about and changed as `link_change` and `ns_addr_change` say. A dump
 * of addresses, routes, neighbours, rules or configurations is of the family
 * the first byte of the request's body names, AF_INET or AF_INET6, or of both
 * for 0, IPv4 first. */
static void read_dump(struct nl_build *b, const uint8_t *req, uint16_t type, uint16_t flags,
                      uint32_t body)
{
    int i, n = netdev_seen_count();
    uint8_t family = body >= 1 ? req[NLMSG_HDRLEN] : 0;

    switch (type) {
    case RTM_GETNETCONF:
        netconf_answer(b, req, flags, body);
        return;
    case RTM_GETRULE:
        rule_dump(b, family);
        break;
    case RTM_GETQDISC:
        qdisc_dump(b);
        break;
    case RTM_GETNEIGH:
        getneigh_dump(b, req, body);
        break;
    case RTM_GETROUTE:
        if (family != AF_INET6) {
            route4_dump(b, req, body);
        }
        if (family != AF_INET) {
            route6_dump(b, route_table(req, body));
        }
        break;
    case RTM_GETLINK:
        for (i = 0; i < n; i++) {
            if (netdev_seen_at(i)) {
                link_msg(b, netdev_seen_at(i), NLM_F_MULTI);
            }
        }
        break;
    case RTM_GETADDR:
        addr_dump(b, family);
        break;
    default:
        end_msg(b, req, -EOPNOTSUPP);
        return;
    }
    end_msg(b, 0, 0);
}

/** Answer the NETLINK_ROUTE request of `type` and `flags`, whose header is
 * `req` and whose body of `body` bytes follows it: a change or a reading. A
 * reading with either bit of NLM_F_DUMP is a dump, as Linux's
 * rtnetlink_rcv_msg tests them, and one that is no dump is acknowledged
 * after its answer when NLM_F_ACK asks, which dhcpcd waits for. */
static void answer(struct nl_build *b, const uint8_t *req, uint16_t type, uint16_t flags,
                   uint32_t body)
{
    if (is_change(type)) {
        change_answer(b, req, type, flags, body);
        return;
    }
    if (flags & NLM_F_DUMP) {
        read_dump(b, req, type, flags | NLM_F_DUMP, body);
        return;
    }
    b->ended = 0;
    read_one(b, req, type, flags, body);
    if ((flags & NLM_F_ACK) && !b->ended) {
        end_msg(b, req, 0);
    }
}

/* An AF_INET or AF_INET6 socket as `inet_diag_msg_of` writes it, in the
 * host's order: with a timer, its kind and the milliseconds left. An
 * AF_INET6 socket's IPv4 addresses are written mapped. */
struct diag_inet {
    uint8_t family;
    uint8_t state;
    uint8_t retrans;
    uint8_t timer;
    uint16_t sport, dport;
    net_addr_t src, dst;
    uint32_t expires;
    uint32_t rqueue, wqueue, uid, inode, cookie;
};

/** Store a 16-bit or 32-bit value in network order, as the ports and
 * addresses of the diagnostic messages are. */
static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put_be32(uint8_t *p, uint32_t v)
{
    put_be16(p, (uint16_t)(v >> 16));
    put_be16(p + 2, (uint16_t)v);
}

/** Write `d` into `msg` as an inet_diag_msg, the ports and addresses in
 * network order, the interface a link-local address is scoped to, and the
 * cookie the socket's number, which a closed connection keeps when its inode
 * is 0; with `protocol` not -1, a raw socket's, the
 * INET_DIAG_PROTOCOL attribute too. Returns `msg`, for the caller to add
 * attributes to and append. */
static uint8_t *inet_diag_msg_of(const struct nl_build *b, uint8_t *msg, const struct diag_inet *d,
                                 int protocol)
{
    uint8_t *body = msg_start(b, msg, SOCK_DIAG_BY_FAMILY, NLM_F_MULTI, DIAG_INET_MSG_LEN);
    uint8_t proto = (uint8_t)protocol;

    body[0] = d->family;
    body[1] = d->state;
    body[2] = d->timer;
    body[3] = d->retrans;
    put_be16(body + 4, d->sport);
    put_be16(body + 6, d->dport);
    if (d->family == AF_INET6) {
        net_addr_to6(d->src, body + 8);
        net_addr_to6(d->dst, body + 24);
        put32(body + 40, d->src.family == AF_INET6 ? d->src.scope : 0);
    } else {
        put_be32(body + 8, d->src.v4);
        put_be32(body + 24, d->dst.v4);
    }
    put32(body + 44, d->cookie);
    put32(body + 52, d->expires);
    put32(body + 56, d->rqueue);
    put32(body + 60, d->wqueue);
    put32(body + 64, d->uid);
    put32(body + 68, d->inode);
    if (protocol >= 0) {
        msg_attr(msg, INET_DIAG_PROTOCOL, &proto, 1);
    }
    return msg;
}

/**
 * The first TCP_INFO_LEN bytes of Linux's `struct tcp_info` for `r`, which
 * `ss -i` prints: the state, the loss recovery, the timeouts in a row, the
 * options and window shifts, the retransmission timeout and the round trip
 * in microseconds, the segment size, the segments in flight, the window and
 * threshold in segments, and the segments sent again. The timeout counts in
 * ticks of TICK_HZ; the round trip and its variance are TCP's own samples
 * timed to the microsecond (`tcp_rtt_us`).
 */
static void tcp_info_of(const struct tcp_row *r, uint8_t *info)
{
    uint32_t mss = r->snd_mss ? r->snd_mss : TCP_MSS;

    k_memset(info, 0, TCP_INFO_LEN);
    info[0] = (uint8_t)tcp_state_to_linux(r->state);
    info[1] = r->recovering == TCP_RECOVER_FAST ? 3 : r->recovering == TCP_RECOVER_RTO ? 4 : 0;
    info[2] = r->rto_backoff;
    info[4] = r->rto_backoff;
    info[5] = (uint8_t)((r->sack_ok ? TCPI_OPT_SACK : 0) |
                        (r->snd_wscale || r->rcv_wscale ? TCPI_OPT_WSCALE : 0));
    info[6] = (uint8_t)((r->snd_wscale & 15u) | (r->rcv_wscale & 15u) << 4);
    put32(info + 8, r->rto * DIAG_TICK_US);
    put32(info + 16, mss);
    put32(info + 24, (r->in_flight + mss - 1) / mss);
    put32(info + 60, mss + 40);
    put32(info + 68, r->srtt_us >> 3);
    put32(info + 72, r->rttvar_us >> 2);
    put32(info + 76, r->ssthresh >= 0x7FFFFFFFu ? 0x7FFFFFFFu : r->ssthresh / mss);
    put32(info + 80, r->cwnd / mss);
    put32(info + 84, TCP_MSS);
    put32(info + 100, r->retransmits);
}

/** The timer of `r` that `ss -o` shows, into `d`: TIME_WAIT's end, a
 * retransmission or a zero-window probe, with the milliseconds left. */
static void tcp_timer_of(const struct tcp_row *r, struct diag_inet *d)
{
    d->timer = 0;
    d->expires = 0;
    if (r->state == TCP_TIME_WAIT && r->timewait_left) {
        d->timer = DIAG_TIMER_TIMEWAIT;
        d->expires = r->timewait_left * (DIAG_TICK_US / 1000);
    } else if (r->rto_timer) {
        d->timer = DIAG_TIMER_RETRANS;
        d->expires = r->rto_timer * (DIAG_TICK_US / 1000);
    } else if (r->zwp_timer) {
        d->timer = DIAG_TIMER_PROBE;
        d->expires = r->zwp_timer * (DIAG_TICK_US / 1000);
    }
}

/** Append the TCP connections of sockets of `family` whose states are in
 * the mask `wanted`, with the TCP information and the congestion control's
 * name when the mask `ext` of extensions asks for them; 0, or -ENOMEM when
 * they could not be copied. */
static int diag_tcp(struct nl_build *b, int family, uint32_t wanted, uint8_t ext)
{
    struct tcp_row *rows;
    struct diag_inet d;
    uint8_t msg[NL_MSG_MAX];
    uint8_t info[TCP_INFO_LEN];
    int i, n = tcp_snapshot(&rows);

    k_memset(&d, 0, sizeof(d));
    d.family = (uint8_t)family;
    for (i = 0; i < n; i++) {
        d.state = (uint8_t)tcp_state_to_linux(rows[i].state);
        if (!(wanted & (1u << d.state)) || (rows[i].family == AF_INET6) != (family == AF_INET6)) {
            continue;
        }
        d.retrans = (uint8_t)(rows[i].retransmits > 255 ? 255 : rows[i].retransmits);
        d.sport = rows[i].local_port;
        d.dport = rows[i].remote_port;
        d.src = rows[i].local_ip;
        d.dst = rows[i].remote_ip;
        d.rqueue = rows[i].rxq;
        d.wqueue = d.state == DIAG_LISTEN ? rows[i].backlog : rows[i].txq;
        d.uid = rows[i].uid;
        d.inode = rows[i].inode;
        d.cookie = rows[i].cookie;
        tcp_timer_of(&rows[i], &d);
        inet_diag_msg_of(b, msg, &d, -1);
        if (ext & (1u << (INET_DIAG_INFO - 1))) {
            tcp_info_of(&rows[i], info);
            msg_attr(msg, INET_DIAG_INFO, info, TCP_INFO_LEN);
        }
        if (ext & (1u << (INET_DIAG_CONG - 1))) {
            msg_attr(msg, INET_DIAG_CONG, "reno", 5);
        }
        nl_append(b, msg);
    }
    if (n < 0) {
        return -ENOMEM;
    }
    kfree(rows);
    return 0;
}

/** Append the UDP sockets of `family`, or with `type` SOCK_RAW the raw ones,
 * whose states are in the mask `wanted`: 1 for a connected socket and 7 for
 * the rest. A raw socket's port is its protocol, IPPROTO_RAW for the ioctl
 * descriptor, which is opened with it. Returns 0, or -ENOMEM. */
static int diag_dgram(struct nl_build *b, int family, int type, uint32_t wanted)
{
    struct socket_row *rows;
    struct diag_inet d;
    uint8_t msg[NL_MSG_MAX];
    int i, n = socket_snapshot(family, type, &rows);

    k_memset(&d, 0, sizeof(d));
    d.family = (uint8_t)family;
    for (i = 0; i < n; i++) {
        d.state = rows[i].connected ? DIAG_ESTABLISHED : DIAG_CLOSE;
        if (!(wanted & (1u << d.state))) {
            continue;
        }
        d.sport = rows[i].local_port;
        if (type == SOCK_RAW && d.sport == 0) {
            d.sport = IPPROTO_RAW;
        }
        d.src = rows[i].local_ip;
        d.dport = rows[i].connected ? rows[i].remote_port : 0;
        d.dst = rows[i].connected ? rows[i].remote_ip : net_addr4(0);
        d.rqueue = rows[i].rxq;
        d.uid = rows[i].uid;
        d.inode = d.cookie = rows[i].inode;
        nl_append(b, inet_diag_msg_of(b, msg, &d, type == SOCK_RAW ? d.sport : -1));
    }
    if (n < 0) {
        return -ENOMEM;
    }
    kfree(rows);
    return 0;
}

/** The state `ss` shows for the AF_UNIX socket `r`. */
static uint8_t unix_diag_state(const struct unix_row *r)
{
    return r->listening ? DIAG_LISTEN : r->connected ? DIAG_ESTABLISHED : DIAG_CLOSE;
}

/** Append the message on the AF_UNIX socket `r`, with the attributes the
 * mask `show` asks for and the header's `flags`. A path is given with its
 * NUL, as Linux keeps it; an abstract name has none. */
static void diag_unix_row(struct nl_build *b, const struct unix_row *r, uint32_t show,
                          uint16_t flags)
{
    uint8_t msg[NL_MSG_MAX];
    uint8_t queues[8];
    uint8_t *body = msg_start(b, msg, SOCK_DIAG_BY_FAMILY, flags, DIAG_UNIX_MSG_LEN);

    body[0] = AF_UNIX;
    body[1] = (uint8_t)r->type;
    body[2] = unix_diag_state(r);
    put32(body + 4, r->inode);
    put32(body + 8, r->inode);
    if ((show & UDIAG_SHOW_NAME) && r->name_len > 0) {
        msg_attr(msg, UNIX_DIAG_NAME, r->path,
                 (uint16_t)(r->path[0] ? r->name_len + 1 : r->name_len));
    }
    if ((show & UDIAG_SHOW_PEER) && r->peer != 0) {
        msg_attr32(msg, UNIX_DIAG_PEER, r->peer);
    }
    if (show & UDIAG_SHOW_RQLEN) {
        put32(queues, r->rqueue);
        put32(queues + 4, r->wqueue);
        msg_attr(msg, UNIX_DIAG_RQLEN, queues, 8);
    }
    if (show & UDIAG_SHOW_UID) {
        msg_attr32(msg, UNIX_DIAG_UID, r->uid);
    }
    nl_append(b, msg);
}

/** Append the AF_UNIX sockets whose states are in the mask of the request
 * `r`, a struct unix_diag_req; 0, or -ENOMEM. */
static int diag_unix(struct nl_build *b, const uint8_t *r)
{
    struct unix_row *rows;
    int i, n = unix_snapshot(&rows);

    for (i = 0; i < n; i++) {
        if (get32(r + 4) & (1u << unix_diag_state(&rows[i]))) {
            diag_unix_row(b, &rows[i], get32(r + 12), NLM_F_MULTI);
        }
    }
    if (n < 0) {
        return -ENOMEM;
    }
    kfree(rows);
    return 0;
}

/** Append the one AF_UNIX socket the request `r` names by its inode number,
 * as Linux's unix_diag_get_exact: 0, -EINVAL for inode 0, -ENOENT for no
 * such socket, -ESTALE for a cookie (SO_COOKIE) of another, where all ones
 * is any, or -ENOMEM. */
static int diag_unix_one(struct nl_build *b, const uint8_t *r)
{
    uint32_t inode = get32(r + 8), low = get32(r + 16), high = get32(r + 20);
    struct unix_row *rows;
    int i, n, rc = -ENOENT;

    if (inode == 0) {
        return -EINVAL;
    }
    n = unix_snapshot(&rows);
    if (n < 0) {
        return -ENOMEM;
    }
    for (i = 0; i < n && rc == -ENOENT; i++) {
        if (rows[i].inode != inode) {
            continue;
        }
        rc = (low & high) == 0xFFFFFFFFu || (low == inode && high == 0) ? 0 : -ESTALE;
        if (rc == 0) {
            diag_unix_row(b, &rows[i], get32(r + 12), 0);
        }
    }
    kfree(rows);
    return rc;
}

/** The protocol of an inet request `r` of `body` bytes: the byte in the
 * request, or the INET_DIAG_REQ_PROTOCOL attribute after it, which a
 * protocol numbered past 255 is asked by. */
static uint32_t diag_protocol(const uint8_t *r, uint32_t body)
{
    uint32_t at = DIAG_INET_REQ_LEN;

    while (at + 4 <= body) {
        uint16_t alen = get16(r + at);

        if (alen < 4 || at + alen > body) {
            break;
        }
        if (get16(r + at + 2) == INET_DIAG_REQ_PROTOCOL && alen >= 8) {
            return get32(r + at + 4);
        }
        at += (alen + 3u) & ~3u;
    }
    return r[1];
}

/** Answer a NETLINK_SOCK_DIAG request of `type` and `flags`, whose header
 * is `req` and whose body of `body` bytes follows it: the dump and its end,
 * or ENOENT for a family or protocol with no sockets here, as Linux answers
 * one no module handles, or ENOMEM when the sockets could not be copied. A
 * type other than SOCK_DIAG_BY_FAMILY is EINVAL. A request that is not a
 * dump is for one socket, and is answered for AF_UNIX alone
 * (`diag_unix_one`), with an acknowledgement when it asks for one; for
 * another family it is EOPNOTSUPP. A dump of the inet families gives the
 * sockets of the network namespace of the socket asked, as Linux's goes by
 * sock_net(skb->sk). One of AF_UNIX asked in a namespace other than the
 * first is empty, since a local socket keeps no namespace here. */
static void diag_answer(struct nl_build *b, const uint8_t *req, uint16_t type, uint16_t flags,
                        uint32_t body)
{
    const uint8_t *r = req + NLMSG_HDRLEN;
    uint32_t protocol;
    int rc = -ENOENT;

    if (type != SOCK_DIAG_BY_FAMILY || body < 1) {
        end_msg(b, req, -EINVAL);
        return;
    }
    if (!(flags & NLM_F_DUMP)) {
        rc = r[0] == AF_UNIX && body >= DIAG_UNIX_REQ_LEN ? diag_unix_one(b, r) : -EOPNOTSUPP;
        b->refused = rc == -ENOMEM;
        if (rc != 0 || (flags & NLM_F_ACK)) {
            end_msg(b, req, rc);
        }
        return;
    }
    if (r[0] == AF_UNIX && !net_ns_seen()) {
        end_msg(b, 0, 0);
        return;
    }
    if ((r[0] == AF_INET || r[0] == AF_INET6) && body >= DIAG_INET_REQ_LEN) {
        protocol = diag_protocol(r, body);
        if (protocol == IP_PROTO_TCP) {
            rc = diag_tcp(b, r[0], get32(r + 4), r[2]);
        } else if (protocol == IP_PROTO_UDP) {
            rc = diag_dgram(b, r[0], SOCK_DGRAM, get32(r + 4));
        } else if (protocol == IPPROTO_RAW) {
            rc = diag_dgram(b, r[0], SOCK_RAW, get32(r + 4));
        }
    } else if (r[0] == AF_UNIX && body >= DIAG_UNIX_REQ_LEN) {
        rc = diag_unix(b, r);
    }
    b->refused = rc == -ENOMEM;
    end_msg(b, rc != 0 ? req : 0, rc);
}

/**
 * Pass the datagram of `len` bytes at `buf` from the uevent socket `from`
 * to `dst`'s group or port, as `netlink_send_to` says; a socket whose
 * queue would pass its bound (`nl_queue_max`) misses it and is told ENOBUFS.
 * Every copy is made before one is queued, so that a send for which there is no
 * memory, -ENOMEM, has given nothing and can run again.
 */
static int32_t uevent_pass(struct netlink_state *from, const uint8_t *buf, uint32_t len,
                           const struct nl_dest *dst)
{
    struct nl_dgram *made = 0, **end = &made, *d;
    struct netlink_state *st;
    uint32_t flags;
    int found = 0, rc = 0;

    if (!dst->privileged) {
        return -EPERM;
    }
    if (len > NL_DGRAM_MAX) {
        return -EMSGSIZE;
    }
    flags = net_lock();
    for (st = states; st && !rc; st = st->next) {
        int unicast = dst->pid != 0 && st->pid == dst->pid;

        if (st->protocol != NETLINK_KOBJECT_UEVENT || st->ns != from->ns ||
            (!unicast &&
             !(dst->group && dst->group <= 32 && (st->groups & GROUP_BIT(dst->group))))) {
            continue;
        }
        found |= unicast;
        if (queue_full(st, len)) {
            queue_overrun(st);
            continue;
        }
        rc = dgram_make(st, buf, len, unicast ? 0 : dst->group, &d);
        if (d) { /* else there is no memory, or its filter dropped the datagram */
            d->to = st;
            d->portid = from->pid;
            k_memcpy(d->cred, dst->cred, sizeof(d->cred));
            *end = d;
            end = &d->next;
        }
    }
    while ((d = made) != 0) {
        made = d->next;
        d->next = 0;
        if (rc) {
            kfree(d);
        } else {
            dgram_queue(d->to, d);
        }
    }
    net_unlock(flags);
    if (rc) {
        return rc;
    }
    return dst->pid != 0 && !found ? -ECONNREFUSED : (int32_t)len;
}

/** Give each request message of the `len` bytes at `buf`, sent on `sock`
 * bound to `portid`, to `fn`, as NETLINK_GENERIC and the registered
 * protocols take them. Returns `len`, or the first error `fn` returns. */
static int32_t dispatch_each(struct socket *sock, uint32_t portid, const uint8_t *buf, uint32_t len,
                             int (*fn)(struct socket *, uint32_t, const uint8_t *, unsigned))
{
    uint32_t at = 0;

    while (at + NLMSG_HDRLEN <= len) {
        uint32_t mlen = get32(buf + at);
        int rc;

        if (mlen < NLMSG_HDRLEN || mlen > len - at) {
            break;
        }
        if (get16(buf + at + 6) & NLM_F_REQUEST) {
            rc = fn(sock, portid, buf + at, mlen);
            if (rc < 0) {
                return rc;
            }
        }
        at += (mlen + 3u) & ~3u;
    }
    return (int32_t)len;
}

int32_t netlink_send(struct socket *sock, const uint8_t *buf, uint32_t len)
{
    return netlink_send_to(sock, buf, len, 0);
}

/**
 * Answer on `b` the request at `req`, whose body is `body` bytes, and queue the
 * answer when it is whole: 0, or -ENOMEM with nothing queued.
 *
 * A send may hold many requests, and one that was carried out is not carried
 * out again, so the call does not run again from its start for one that was
 * refused memory: that request alone does, once the thread has waited for the
 * memory (`mem_call_wait`), for four seconds at most, and then its answer has
 * the error. It does when it changed nothing, a reading among them; of one that
 * made its change only the datagram of the answer is asked for again. The wait
 * is with the configuration's lock let go, and the socket's queue has nothing
 * of the answer before it is whole.
 */
static int request_answer(struct nl_build *b, const uint8_t *req, uint32_t body)
{
    uint16_t type = get16(req + 4), flags = get16(req + 6);
    uint64_t since = 0;
    int waited;

    b->seq = get32(req + 8);
    b->refused = 1;
    do {
        call_refused_forget();
        if (b->refused || b->failed == NL_CUT) {
            nl_drop(b);
            if (state_of(b->sock)->protocol == NETLINK_SOCK_DIAG) {
                diag_answer(b, req, type, flags, body);
            } else {
                net_config_lock();
                answer(b, req, type, flags, body);
                net_config_unlock();
            }
        }
        nl_flush(b);
        waited = (b->refused || b->failed) && current_proc && current_proc->call_refused &&
                 mem_call_wait(&since);
    } while (waited);
    if (b->failed) {
        nl_drop(b);
        call_refused_forget();
        return -ENOMEM;
    }
    nl_give(b);
    return 0;
}

/** Answer the requests in the `len` bytes at `buf`, sent on `sock`, whose state
 * is `st`, bound, in the namespace the caller acts in, as `netlink_send` says.
 * Each of NETLINK_ROUTE's is answered under the configuration's lock, as Linux
 * answers most under its RTNL: one changes the configuration, or lists a table
 * of it a bracket at a time, and must find it unchanged in the next. The other
 * protocols' have locks of their own: a generic family's (`genl_family`),
 * netfilter's (`nfnl_lock`), and those of the sockets' tables. */
static int32_t send_in(struct socket *sock, struct netlink_state *st, const uint8_t *buf,
                       uint32_t len)
{
    struct nl_build *b;
    uint32_t at = 0;
    int rc = 0;

    if (st->protocol == NETLINK_GENERIC) {
        return dispatch_each(sock, st->pid, buf, len, genl_dispatch);
    }
    if (proto_of(st->protocol)) {
        const struct netlink_proto *proto = proto_of(st->protocol);

        if (proto->datagrams) {
            rc = proto->request(sock, st->pid, buf, len);
            return rc ? rc : (int32_t)len;
        }
        return dispatch_each(sock, st->pid, buf, len, proto->request);
    }
    b = kmalloc(sizeof(*b));
    if (!b) {
        return -ENOMEM;
    }
    b->sock = sock;
    b->made = 0;
    nl_drop(b);
    b->pid = st->pid;
    b->cap = st->max_recv > NL_DGRAM_GOOD ? st->max_recv : NL_DGRAM_GOOD;
    if (b->cap > NL_DGRAM_MAX) {
        b->cap = NL_DGRAM_MAX;
    }
    b->group = 0;
    b->del = 0;
    while (!rc && at + NLMSG_HDRLEN <= len) {
        uint32_t mlen = get32(buf + at);

        if (mlen < NLMSG_HDRLEN || mlen > len - at) {
            break;
        }
        if (get16(buf + at + 6) & NLM_F_REQUEST) {
            rc = request_answer(b, buf + at, mlen - NLMSG_HDRLEN);
        }
        at += (mlen + 3u) & ~3u;
    }
    kfree(b);
    return rc ? rc : (int32_t)len;
}

int32_t netlink_send_to(struct socket *sock, const uint8_t *buf, uint32_t len,
                        const struct nl_dest *dst)
{
    struct netlink_state *st = state_of(sock);
    int lent;
    int32_t rc;

    bind_unbound(sock);
    if (st->protocol == NETLINK_KOBJECT_UEVENT) {
        return !dst || (dst->pid == 0 && dst->group == 0) ? (int32_t)len
                                                          : uevent_pass(st, buf, len, dst);
    }
    lent = net_ns_lend(st->ns);
    rc = send_in(sock, st, buf, len);
    if (lent) {
        net_ns_return();
    }
    return rc;
}

int netlink_pending(struct socket *sock)
{
    struct netlink_state *st = state_of(sock);
    uint32_t flags = net_lock();
    int n = st && st->head ? (int)st->head->len : -1;

    net_unlock(flags);
    return n;
}

int netlink_peek(struct socket *sock, uint32_t offset, uint8_t *buf, int len)
{
    struct netlink_state *st = state_of(sock);
    uint32_t n, flags = net_lock();

    if (!st || !st->head) {
        net_unlock(flags);
        return -1;
    }
    if (offset >= st->head->len || len <= 0) {
        net_unlock(flags);
        return 0;
    }
    n = st->head->len - offset;
    if (n > (uint32_t)len) {
        n = (uint32_t)len;
    }
    k_memcpy(buf, (const uint8_t *)(st->head + 1) + offset, n);
    st->last_group = st->head->group;
    st->last_portid = st->head->portid;
    k_memcpy(st->last_cred, st->head->cred, sizeof(st->last_cred));
    net_unlock(flags);
    return (int)n;
}

uint32_t netlink_last_sender(struct socket *sock, int32_t cred[3])
{
    struct netlink_state *st = state_of(sock);

    if (!st) {
        cred[0] = cred[1] = cred[2] = 0;
        return 0;
    }
    k_memcpy(cred, st->last_cred, sizeof(st->last_cred));
    return st->last_portid;
}

int netlink_protocol(struct socket *sock)
{
    struct netlink_state *st = state_of(sock);

    return st ? st->protocol : 0;
}

uint32_t netlink_last_group(struct socket *sock)
{
    struct netlink_state *st = state_of(sock);
    uint32_t group = st ? st->last_group : 0;

    return group >= 1 && group <= 32 ? GROUP_BIT(group) : 0;
}

int netlink_uevent(const uint8_t *msg, uint32_t len, int waits)
{
    uint32_t flags;
    int rc = 0;

    if (len > NL_DGRAM_MAX) {
        return 0;
    }
    flags = net_lock();
    if (waits && late_size(len) > LATE_BYTES - late_used) {
        rc = -EAGAIN;
    } else {
        (void)group_give(NETLINK_KOBJECT_UEVENT, NL_UEVENT_GROUP_KERNEL, msg, len);
    }
    net_unlock(flags);
    return rc;
}

void netlink_consume(struct socket *sock)
{
    struct netlink_state *st = state_of(sock);
    struct nl_dgram *d;
    uint32_t flags = net_lock();

    if (!st || !st->head) {
        net_unlock(flags);
        return;
    }
    d = st->head;
    st->head = d->next;
    if (!st->head) {
        st->tail = 0;
    }
    st->queued -= d->len;
    sock->rq.count--;
    net_unlock(flags);
    kfree(d);
}

void netlink_note_recv(struct socket *sock, uint32_t len)
{
    struct netlink_state *st = state_of(sock);

    if (st && len > st->max_recv) {
        st->max_recv = len;
    }
}
