/*
 * net_hook.h: the points on an IPv4 or IPv6 datagram's path where the parts
 * that filter, track, translate and forward datagrams register hooks, as
 * Linux's netfilter hooks are; and the policy of the cgroup of a socket,
 * which judges what the socket sends and is given.
 */
#ifndef _NET_HOOK_H_
#define _NET_HOOK_H_

#include "../lib/kint.h"
#include "socket/address.h"

struct cgroup;
struct netns;
struct ct_path;

/* The address families a hook is registered for. */
#define NET_HOOK_IPV4     0
#define NET_HOOK_IPV6     1
#define NET_HOOK_FAMILIES 2

/*
 * The points, with Linux's NF_INET_ numbers. Where each runs now:
 *
 *   PRE_ROUTING: a datagram received whole and valid, from a card or off
 *     the loopback backlog, before the test of whether it is this
 *     machine's (`ip_rx`, `ip6_rx`).
 *   LOCAL_IN: a datagram for this machine before its protocol has it: in
 *     IPv4 a reassembled one whole (`ip_deliver`), in IPv6 each fragment,
 *     before the walk of its headers (`ip6_input`).
 *   FORWARD: a datagram for another machine that this one forwards, once
 *     routed and its TTL or hop limit lowered (`ip_forward`, `ip6_forward`),
 *     with `in` and `out` both set.
 *   LOCAL_OUT, then POST_ROUTING: a datagram this machine sends, once
 *     routed and built whole, before it leaves and before it is cut into
 *     fragments (`ip_tx_opts`, `ip6_tx_opts`), `out` being `lo`'s index for
 *     one to this machine; POST_ROUTING also for a forwarded datagram,
 *     after FORWARD. A sent datagram whose destination LOCAL_OUT changed is
 *     routed again before POST_ROUTING, as Linux's ip_route_me_harder
 *     routes it.
 */
#define NET_HOOK_PRE_ROUTING  0
#define NET_HOOK_LOCAL_IN     1
#define NET_HOOK_FORWARD      2
#define NET_HOOK_LOCAL_OUT    3
#define NET_HOOK_POST_ROUTING 4
#define NET_HOOK_POINTS       5

/* A hook's verdict, Linux's NF_DROP, NF_ACCEPT and NF_STOLEN: the datagram
 * is dropped, goes on, or was taken by the hook, which keeps what it needs
 * of it. The path stops on any verdict but NET_ACCEPT. */
#define NET_DROP   0
#define NET_ACCEPT 1
#define NET_STOLEN 2

/*
 * A datagram as the hooks see it. A hook that changes it writes a copy in a
 * buffer of its own, which must stay as it is until the call that ran the
 * hooks returns, and points `data` and `len` at the copy, a valid
 * datagram with its checksums right; the path goes on with the copy.
 */
struct net_pkt {
    const uint8_t *data;    /* the datagram, from its IP header */
    uint32_t len;           /* its bytes */
    uint32_t room;          /* the most bytes a changed datagram may have */
    int in;                 /* the card it came by, 0 for a sent one or one
                               off the loopback backlog */
    int out;                /* the card it leaves by, 0 on the receive path */
    uint32_t mark;          /* its packet mark: a sender's socket's
                               (`ip_mark`), or on the receive path 0 or what
                               a hook set at an earlier point; a hook may
                               change it, and the route a received
                               datagram takes reads it */
    struct ct_path *ct;     /* connection state for the life of this datagram */
    const struct netns *ns; /* its namespace (`ip_ns`), NULL for the first */
};

/* A hook: its verdict on `pkt` at `point`, NET_HOOK_PRE_ROUTING to
 * NET_HOOK_POST_ROUTING. It runs inside a bracket (net.h), of either kind,
 * so beside the hooks of other processors, and may not sleep. */
typedef int (*net_hook_fn)(void *priv, struct net_pkt *pkt, int point);

/* One registered hook, which its part owns and keeps for the life of the
 * kernel. */
struct net_hook_ops {
    net_hook_fn fn;
    void *priv;                /* given back to `fn` */
    int family;                /* NET_HOOK_IPV4 or NET_HOOK_IPV6 */
    int point;                 /* NET_HOOK_PRE_ROUTING to NET_HOOK_POST_ROUTING */
    int priority;              /* the lower runs first, as Linux's NF_IP_PRI_ order the
                                  tracking, translation and filtering of one point */
    struct net_hook_ops *next; /* the list's link, which the registration
                                  sets */
};

/**
 * Add `ops` to the hooks of its family and point, after those of the same
 * or a lower priority. A part's start calls this at boot (component.h),
 * before any datagram moves, so the lists take no lock; a part that keeps
 * rules for each namespace registers once and reads the namespace from
 * each datagram. Returns 0, or -EINVAL for a NULL `ops` or `fn`, a family
 * or point out of range, or an `ops` already registered.
 */
int net_hook_register(struct net_hook_ops *ops);

/** Whether any hook is registered for `family` and `point`, so that a path
 * that must gather a datagram into one buffer for the hooks does so only
 * when one will read it. */
int net_hook_any(int family, int point);

/**
 * Run the hooks of `family` and `point` on `pkt` in priority order, until
 * one gives a verdict other than NET_ACCEPT. Returns that verdict, or
 * NET_ACCEPT, at once when there are none. The caller is in a bracket.
 */
int net_hook_run(int family, int point, struct net_pkt *pkt);

/* A datagram or segment as the policy of a socket's cgroup sees it, in two
 * parts: an IP header with no options, whose version, length, protocol and
 * addresses are the packet's and whose other fields are 0, and what follows
 * it. */
struct net_group_pkt {
    uint8_t hdr[40];
    uint32_t hdr_len; /* 20 for IPv4, 40 for IPv6 */
    const uint8_t *data;
    uint32_t len;      /* the bytes at `data` */
    uint16_t protocol; /* the EtherType, in host order */
};

/* The policy: whether the cgroup `group` lets a socket of its send `pkt`,
 * or for `egress` 0 be given it. It runs with interrupts off and may not
 * sleep. */
typedef int (*net_group_fn)(struct cgroup *group, int egress, const struct net_group_pkt *pkt);

/** Set the policy, or with NULL clear it. The caller has interrupts off. */
void net_group_set(net_group_fn fn);

/**
 * Whether the policy refuses a socket of `group` to send the packet of
 * protocol `proto` from `src` to `dst` with the `len` bytes at `data` after
 * its IP header. 0 with no policy, and for a NULL `group`, that of what no
 * process's socket sends. Linux asks the same of BPF_CGROUP_INET_EGRESS.
 * The caller has interrupts off.
 */
int net_group_refuses_tx(struct cgroup *group, net_addr_t src, net_addr_t dst, uint8_t proto,
                         const uint8_t *data, uint32_t len);

/** As `net_group_refuses_tx`, for a packet a socket of `group` would be
 * given, Linux's BPF_CGROUP_INET_INGRESS. */
int net_group_refuses_rx(struct cgroup *group, net_addr_t src, net_addr_t dst, uint8_t proto,
                         const uint8_t *data, uint32_t len);

#endif
