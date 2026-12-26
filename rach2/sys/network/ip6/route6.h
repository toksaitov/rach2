#ifndef _ROUTE6_H_
#define _ROUTE6_H_

#include "../../lib/kint.h"

/*
 * route6: the IPv6 routing tables behind `ip6_route`.
 *
 * Direct routes installed by addresses keep their own metric and deadline
 * in the main table. An expiring duplicate takes the last insertion's
 * lifetime. They share one array, which grows as it fills, with the routes
 * learned from advertisements and those set explicitly, in the main, the
 * local or a numbered table. Only local host routes are read from the
 * address list. A SLAAC address leaves its prefix to its router.
 *
 * A lookup reads the tables the rules choose (../rule.h). In each it
 * prefers the longest prefix, the lowest metric and then a gateway that may
 * be reachable, among matching routes on enabled cards. A route of a type
 * that has no interface, NETDEV_RTN_BLACKHOLE to NETDEV_RTN_THROW
 * (driver/netdev.h), is kept on `lo`, as Linux keeps it, and matches
 * whatever interface a lookup names.
 */

/* Who made a route, in Linux's RTPROT_ numbers: the kernel, from an
 * address; the boot line or start-up; a program; a router advertisement. */
#define ROUTE6_PROTO_KERNEL 2
#define ROUTE6_PROTO_BOOT   3
#define ROUTE6_PROTO_STATIC 4
#define ROUTE6_PROTO_RA     9

/* The metrics Linux gives a prefix route and a router's default route. */
#define ROUTE6_METRIC_PREFIX  256
#define ROUTE6_METRIC_DEFAULT 1024

struct netdev;
struct netdev_addr6;

/** One route, copied out for a reader. */
struct route6_row {
    int ifindex;
    uint8_t dst[16];
    uint8_t plen;
    uint8_t prefsrc[16]; /* :: leaves source selection to the interface */
    uint8_t gw[16];      /* :: for a route on the link */
    uint32_t metric;
    uint8_t proto;    /* ROUTE6_PROTO_* */
    uint8_t learned;  /* currently managed by router advertisements */
    uint8_t local;    /* a host route in the local table */
    uint8_t type;     /* NETDEV_RTN_*; 0 asks for any in a deletion */
    uint32_t table;   /* NET_TABLE_* or a numbered table; set from `local` when 0 */
    uint32_t expires; /* seconds left, or 0 for a route that does not expire */
};

struct netns;

/**
 * The `n`th route of the network namespace `ns`, counting the implied
 * routes of each card first, then the table's, into `out`: 1, or 0 past
 * the last; `route6_at` reads the caller's namespace's (`net_ns_here`).
 * A route of an interface that is down is left out, but for one of a type
 * with no interface, which lookups take whatever its `lo` is. Call with
 * interrupts off.
 */
int route6_at_in(const struct netns *ns, int n, struct route6_row *out);
int route6_at(int n, struct route6_row *out);

/** Remove the routes of the network namespace `ns`, which has ended. Call
 * with interrupts off. */
void route6_ns_gone(const struct netns *ns);

/**
 * The card a datagram to the unicast `dst` leaves by, of the routes above
 * of the namespace `ip_ns` (ip.h),
 * only `ifindex`'s when it is not 0, with the next hop, the gateway or
 * `dst` itself, in `via`; NULL with no route. Call with interrupts off.
 */
struct netdev *route6_lookup(const uint8_t *dst, int ifindex, uint8_t *via);

/**
 * `route6_lookup` for a datagram that carries the packet mark `mark`, which
 * the rules match, as `netdev_route_lookup_mark` says; `route6_lookup`
 * passes 0. Call with interrupts off.
 */
struct netdev *route6_lookup_mark(const uint8_t *dst, int ifindex, uint32_t mark, uint8_t *via);

/** Make room for `n` more routes in the table. Returns 0, or -ENOBUFS, noted by
 * `call_refused_note`, when the heap has none. Called under net_lock. */
int route6_room(int n);

/** Apply the new address's prefix and peer routes under net_lock.
 * old is the current address record for a replacement, NULL for creation. */
void route6_address_update(struct netdev *nd, const struct netdev_addr6 *old,
                           const struct netdev_addr6 *a);

/** Insert the peer host route when duplicate address detection completes. */
void route6_address_ready(struct netdev *nd, const struct netdev_addr6 *a);

/** Preserve a prefix with an independent lifetime before removing slot.
 * The caller holds net_lock and slot is still present. */
void route6_address_removed(struct netdev *nd, int slot);

/** The device of an explicit local route covering dst, or NULL. */
struct netdev *route6_added_local(const uint8_t *dst);

/** Copy the route's specified source and return one, or return zero
 * when ordinary source selection applies. Call inside a bracket. */
int route6_preferred_source(const struct netdev *nd, const uint8_t *dst, uint8_t *src);

/** Select a route through the rules for a datagram of no mark, including
 * its gateway and preferred source. An interface index of zero searches
 * every card. Call inside a bracket. */
struct netdev *route6_resolve(const uint8_t *dst, int ifindex, struct route6_row *row);

/**
 * The card a datagram received on the card of index `iif` from `src` to the
 * unicast `dst`, with the packet mark `mark`, is forwarded by, of the rules
 * and routes of the namespace `ip_ns`, as Linux's ip6_route_input chooses
 * it; its route in `best`. NULL when there is none, with `best->type` 0, or
 * when the route or a rule is of another type, which `best->type` gives:
 * NETDEV_RTN_UNREACHABLE, _PROHIBIT or _BLACKHOLE. Call with interrupts off.
 */
struct netdev *route6_input(const uint8_t *dst, const uint8_t *src, int iif, uint32_t mark,
                            struct route6_row *best);

/** The number of interfaces of the network namespace `ip_ns` but its
 * `lo`, with the first of them in `*first` unless `first` is NULL: a
 * link-scoped destination with no interface named is on the link of the
 * only one, and ambiguous with more. Called with interrupts off. */
int route6_cards_here(struct netdev **first);

/** `route6_resolve` for a datagram that carries the packet mark `mark`. */
struct netdev *route6_resolve_mark(const uint8_t *dst, int ifindex, uint32_t mark,
                                   struct route6_row *row);

/** Apply a netlink or ioctl route under net_lock. A zero metric, protocol
 * or type in a deletion omits that selector. Replacement validates the new
 * route before removing the old one. A route of a type with no interface
 * takes `lo` as `nd`. With no room for the route it is -ENOBUFS, noted by
 * `call_refused_note`, with nothing changed. */
int route6_change_row(struct netdev *nd, const struct route6_row *r, int del, int replace);

/**
 * Put in the table, or refresh, the route a router advertised: to
 * `dst`/`plen` by `nd`, through `gw` or on the link for NULL, at `metric`,
 * for `lifetime` seconds, NETDEV_LIFETIME_FOREVER for no end; a lifetime of
 * 0 removes it. A route a program added is left alone. Interrupts off.
 */
void route6_learn(struct netdev *nd, const uint8_t *dst, int plen, const uint8_t *gw,
                  uint32_t metric, uint32_t lifetime);

/** Remove the table's routes by `nd` that `proto` made, or all of them for
 * -1. Interrupts off. */
void route6_forget(struct netdev *nd, int proto);

/**
 * Move the default routes routers advertised by `nd` to `metric`, each
 * keeping its time left; one whose router already has a route at `metric`
 * is merged into it, which keeps the later end. Interrupts off.
 */
void route6_ra_metric(struct netdev *nd, uint32_t metric);

/** Remove the routes whose time has run out and name the next end. Called from
 * the timer's pass in nd6.c. */
void route6_pass(void);

#endif /* _ROUTE6_H_ */
