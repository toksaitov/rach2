/*
 * route6.c: the IPv6 route lookup, as ip6.h describes it, and the routing
 * table behind it, as route6.h does. The path MTU is in pmtu6.c.
 *
 * A route is its interface's network namespace's, one of a type with no
 * interface that namespace's `lo`'s; a listing gives one namespace's, and a
 * lookup reads those of `ip_ns`.
 */

#include "ip6.h"
#include "nd6.h"
#include "route6.h"
#include "../net.h"
#include "../driver/netdev.h"
#include "../ip/ip.h"
#include "../rule.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../timer.h"
#include "../../mm/kheap.h"
#include "../../proc/refusal.h"

/* A route of the table; `nd` is NULL in a free entry, and `lo` for a
 * route of a type that has no interface. `expires` is the whole tick count
 * the route ends at, and 0 for one that does not end. */
struct route6 {
    struct netdev *nd;
    uint8_t dst[IP6_ADDR_LEN];
    uint8_t plen;
    uint8_t proto, local, learned, type;
    uint32_t table;
    uint8_t gw[IP6_ADDR_LEN], prefsrc[IP6_ADDR_LEN];
    uint32_t metric;
    uint64_t expires;
};

/* The table: `initial_routes` until more are needed, then an array that
 * `free_slot` doubles, which `trim_table` gives back once the routes fit
 * the first again. */
#define ROUTE6_INITIAL 32

static struct route6 initial_routes[ROUTE6_INITIAL];
static struct route6 *table6 = initial_routes;
static int table_size = ROUTE6_INITIAL;

/** Clear the bits of `a` past its first `plen`. */
static void mask_prefix(uint8_t *a, int plen)
{
    int i;

    for (i = 0; i < IP6_ADDR_LEN; i++) {
        if (plen >= 8 * (i + 1)) {
            continue;
        }
        a[i] &= plen > 8 * i ? (uint8_t)(0xff << (8 - (plen - 8 * i))) : 0;
    }
}

/** Copy the local host route of a usable address that still has one. */
static int local_route(const struct netdev *nd, int slot, struct route6_row *r)
{
    const struct netdev_addr6 *a = &nd->addr6[slot];
    if (!nd->up || a->local_route_deleted ||
        (a->flags & (NETDEV_A6_TENTATIVE | NETDEV_A6_DADFAILED)))
        return 0;
    k_memset(r, 0, sizeof(*r));
    r->ifindex = nd->index;
    r->plen = 128;
    r->local = 1;
    r->type = NETDEV_RTN_LOCAL;
    r->table = NET_TABLE_LOCAL;
    r->proto = ROUTE6_PROTO_KERNEL;
    k_memcpy(r->dst, a->addr, IP6_ADDR_LEN);
    return 1;
}

/** Copy the table's route `r` into `out`, with the seconds left of one
 * that expires at `now`. */
static void row_of(const struct route6 *r, struct route6_row *out, uint64_t now)
{
    out->ifindex = r->nd->index;
    k_memcpy(out->dst, r->dst, IP6_ADDR_LEN);
    out->plen = r->plen;
    k_memcpy(out->gw, r->gw, IP6_ADDR_LEN);
    k_memcpy(out->prefsrc, r->prefsrc, IP6_ADDR_LEN);
    out->metric = r->metric;
    out->proto = r->proto;
    out->learned = r->learned;
    out->local = r->local;
    out->type = r->type;
    out->table = r->table;
    out->expires = 0;
    if (r->expires != 0) {
        out->expires = (uint32_t)tick_div(r->expires - now + TICK_HZ - 1, TICK_HZ, 0);
    }
}

/** Whether `type` is one of a route that has no interface. */
static int typed(uint8_t type)
{
    return type != NETDEV_RTN_UNICAST && type != NETDEV_RTN_LOCAL;
}

/** The routes of `ns`, as route6.h says. */
int route6_at_in(const struct netns *ns, int n, struct route6_row *out)
{
    int i, a;
    uint64_t now = tick_count();

    for (i = 0; i < netdev_count(); i++) {
        struct netdev *nd = netdev_at(i);
        for (a = 0; a < nd->naddr6 && nd->ns == ns; a++) {
            if (local_route(nd, a, out) && n-- == 0)
                return 1;
        }
    }
    for (i = 0; i < table_size; i++) {
        struct route6 *r = &table6[i];

        if (!r->nd || r->nd->ns != ns || (!r->nd->up && !typed(r->type)) ||
            (r->expires && r->expires <= now))
            continue;
        if (n-- != 0) {
            continue;
        }
        row_of(r, out, now);
        return 1;
    }
    return 0;
}

int route6_at(int n, struct route6_row *out)
{
    return route6_at_in(net_ns_here(), n, out);
}

/** The card of index `index` of the namespace `ns`, or NULL; `lo` has no
 * routes of its own. */
static struct netdev *card_of(const struct netns *ns, int index)
{
    int i;

    for (i = 0; i < netdev_count(); i++) {
        if (netdev_at(i)->index == index && netdev_at(i)->ns == ns) {
            return netdev_at(i);
        }
    }
    return 0;
}

/**
 * A route better than `best`: a longer prefix, then a lower metric, then a
 * gateway that may be reachable where `best`'s is not, since RFC 4861,
 * 6.3.6, has a host leave a router that stopped answering for another.
 */
static int better(const struct route6_row *r, int usable, const struct route6_row *best,
                  int best_usable)
{
    if (r->plen != best->plen) {
        return r->plen > best->plen;
    }
    if (r->metric != best->metric) {
        return r->metric < best->metric;
    }
    return usable && !best_usable;
}

/** The best route to `dst` in `table` of `ns` into `*best`, as route6.h
 * says: 1, or 0 when the table has none. The local table, whose addresses
 * `netdev_owner6` judges before a lookup, has none here. */
static int table_best(const struct netns *ns, uint32_t table, const uint8_t *dst, int ifindex,
                      struct route6_row *best)
{
    struct route6_row r;
    uint64_t now = tick_count();
    int i, usable, found = 0, best_usable = 0;

    for (i = 0; table != NET_TABLE_LOCAL && i < table_size; i++) {
        const struct route6 *e = &table6[i];
        struct netdev *nd = e->nd;

        if (!nd || nd->ns != ns || e->table != table || (e->expires && e->expires <= now) ||
            !ip6_prefix_match(dst, e->dst, e->plen)) {
            continue;
        }
        usable = 1;
        if (!typed(e->type)) {
            if (nd->loopback || !nd->up || nd6_disabled(nd) ||
                (ifindex != 0 && nd->index != ifindex))
                continue;
            usable = ip6_is_unspecified(e->gw) || nd6_router_usable(nd, e->gw);
        }
        row_of(e, &r, now);
        if (!found || better(&r, usable, best, best_usable)) {
            *best = r;
            best_usable = usable;
            found = 1;
        }
    }
    return found;
}

struct netdev *route6_resolve_mark(const uint8_t *dst, int ifindex, uint32_t mark,
                                   struct route6_row *best)
{
    const struct netns *ns = ip_ns;
    struct netdev *lo = netif_lo_of(ns);
    struct net_rule_walk walk;
    struct net_flow fl;
    struct route6_row r;

    k_memset(&fl, 0, sizeof(fl));
    fl.ns = ns;
    fl.family = NET_RULE_V6;
    fl.dst = dst;
    fl.mark = mark;
    fl.iif = lo ? lo->index : 0;
    fl.oif = ifindex;
    walk.pos = 0;
    while (net_rule_next(&fl, &walk) > 0) {
        if (!table_best(ns, walk.table, dst, ifindex, &r) || r.type == NETDEV_RTN_THROW ||
            (int32_t)r.plen <= walk.suppress_prefixlen) {
            continue;
        }
        if (r.type != NETDEV_RTN_UNICAST) {
            return 0;
        }
        *best = r;
        return card_of(ns, r.ifindex);
    }
    return 0;
}

struct netdev *route6_input(const uint8_t *dst, const uint8_t *src, int iif, uint32_t mark,
                            struct route6_row *best)
{
    const struct netns *ns = ip_ns;
    struct net_rule_walk walk;
    struct net_flow fl;
    struct route6_row r;
    int rc;

    k_memset(best, 0, sizeof(*best));
    k_memset(&fl, 0, sizeof(fl));
    fl.ns = ns;
    fl.family = NET_RULE_V6;
    fl.dst = dst;
    fl.src = src;
    fl.mark = mark;
    fl.iif = iif;
    walk.pos = 0;
    while ((rc = net_rule_next(&fl, &walk)) > 0) {
        if (!table_best(ns, walk.table, dst, 0, &r) || r.type == NETDEV_RTN_THROW ||
            (int32_t)r.plen <= walk.suppress_prefixlen) {
            continue;
        }
        if (r.type != NETDEV_RTN_UNICAST) {
            best->type = r.type;
            return 0;
        }
        *best = r;
        return card_of(ns, r.ifindex);
    }
    if (rc < 0) {
        best->type = rc == -ENETUNREACH ? NETDEV_RTN_UNREACHABLE
                     : rc == -EACCES    ? NETDEV_RTN_PROHIBIT
                                        : NETDEV_RTN_BLACKHOLE;
    }
    return 0;
}

struct netdev *route6_resolve(const uint8_t *dst, int ifindex, struct route6_row *best)
{
    return route6_resolve_mark(dst, ifindex, 0, best);
}

int route6_preferred_source(const struct netdev *nd, const uint8_t *dst, uint8_t *src)
{
    struct route6_row row;
    int i;
    for (i = 0; i < table_size; i++) {
        const struct route6 *r = &table6[i];
        if (r->nd == nd && !ip6_is_unspecified(r->prefsrc) &&
            ip6_prefix_match(dst, r->dst, r->plen)) {
            if (!route6_resolve_mark(dst, nd->index, ip_mark, &row) ||
                ip6_is_unspecified(row.prefsrc))
                break;
            k_memcpy(src, row.prefsrc, IP6_ADDR_LEN);
            return 1;
        }
    }
    return 0;
}

struct netdev *route6_lookup_mark(const uint8_t *dst, int ifindex, uint32_t mark, uint8_t *via)
{
    struct route6_row best;
    struct netdev *out;

    out = route6_resolve_mark(dst, ifindex, mark, &best);
    if (out)
        k_memcpy(via, ip6_is_unspecified(best.gw) ? dst : best.gw, IP6_ADDR_LEN);
    return out;
}

struct netdev *route6_lookup(const uint8_t *dst, int ifindex, uint8_t *via)
{
    return route6_lookup_mark(dst, ifindex, 0, via);
}

/** The route of `table` of `nd`, `dst`/`plen` (already masked) and `gw`,
 * of `metric`; any card for a NULL `nd` and any gateway for a NULL `gw`.
 * -1 for none. */
static int find(uint32_t table, const struct netdev *nd, const uint8_t *dst, int plen,
                const uint8_t *gw, uint32_t metric)
{
    int i;

    for (i = 0; i < table_size; i++) {
        struct route6 *r = &table6[i];

        if (r->nd && !r->local && r->table == table && (!nd || r->nd == nd) && r->plen == plen &&
            ip6_equal(r->dst, dst) && (!gw || ip6_equal(r->gw, gw)) && r->metric == metric) {
            return i;
        }
    }
    return -1;
}

/** Double the table's room for routes. Returns 0, or -1 with the table as it
 * was when the heap has no room. */
static int table_grow(void)
{
    int next;
    struct route6 *rows;
    if ((unsigned)table_size > 0x7fffffffu / sizeof(*rows) / 2)
        return -1;
    next = table_size * 2;
    rows = kzalloc((size_t)next * sizeof(*rows));
    if (!rows)
        return -1;
    k_memcpy(rows, table6, (size_t)table_size * sizeof(*rows));
    if (table6 != initial_routes)
        kfree(table6);
    table6 = rows;
    table_size = next;
    return 0;
}

/** A free entry of the table, made by doubling it when every entry is
 * taken; -1 when the heap has no room. */
static int free_slot(void)
{
    int i;
    for (i = 0; i < table_size; i++)
        if (!table6[i].nd)
            return i;
    return table_grow() == 0 ? i : -1;
}

int route6_room(int n)
{
    int i, unused = 0;
    for (i = 0; i < table_size; i++)
        unused += !table6[i].nd;
    while (unused < n) {
        i = table_size;
        if (table_grow() != 0)
            return call_refused_note(-ENOBUFS);
        unused += table_size - i;
    }
    return 0;
}

/** Set the end of `r`'s life, a tick count, or 0 for none, and tell the
 * timer. */
static void set_expires(struct route6 *r, uint64_t expires)
{
    r->expires = expires;
    if (expires != 0) {
        nd6_by_count(expires);
    }
}

/** Free the entry `r`. A table that has grown is looked at again by the
 * timer, which may give it back; not here, where a caller walks it. */
static void drop(struct route6 *r)
{
    r->nd = 0;
    if (table6 != initial_routes) {
        nd6_by_count(0);
    }
}

/** Give back the grown table once its routes fit the first entries. */
static void trim_table(void)
{
    int i;
    if (table6 == initial_routes)
        return;
    for (i = ROUTE6_INITIAL; i < table_size; i++)
        if (table6[i].nd)
            return;
    k_memcpy(initial_routes, table6, sizeof(initial_routes));
    kfree(table6);
    table6 = initial_routes;
    table_size = ROUTE6_INITIAL;
}

/** Match an IPv6 prefix and any selectors supplied for deletion. */
static int matches(const struct route6_row *r, const struct route6_row *want)
{
    return r->local == want->local && r->table == want->table &&
           (!want->type || r->type == want->type) && r->plen == want->plen &&
           ip6_equal(r->dst, want->dst) && (!want->proto || r->proto == want->proto) &&
           (!want->metric || r->metric == want->metric) &&
           (ip6_is_unspecified(want->gw) || ip6_equal(r->gw, want->gw));
}

/** Find an implied local route of `ns` and remove it when requested. */
static int generated_local(const struct netns *ns, const struct netdev *only,
                           const struct route6_row *want, int remove)
{
    struct route6_row r;
    int i, a;
    if (!want->local)
        return 0;
    for (i = 0; i < netdev_count(); i++) {
        struct netdev *nd = netdev_at(i);
        if (nd->ns != ns || (only && nd != only))
            continue;
        for (a = 0; a < nd->naddr6; a++) {
            if (local_route(nd, a, &r) && matches(&r, want)) {
                if (remove)
                    nd->addr6[a].local_route_deleted = 1;
                return 1;
            }
        }
    }
    return 0;
}

/** The first table slot matching the requested prefix and selectors. */
static int table_match(const struct netdev *nd, const struct route6_row *want)
{
    int i;
    for (i = 0; i < table_size; i++) {
        struct route6 *r = &table6[i];
        if (want->local == r->local && r->nd && r->table == want->table && (!nd || nd == r->nd) &&
            r->plen == want->plen && ip6_equal(want->dst, r->dst) &&
            (!want->proto || want->proto == r->proto) &&
            (!want->metric || want->metric == r->metric) &&
            (ip6_is_unspecified(want->gw) || ip6_equal(want->gw, r->gw)))
            return i;
    }
    return -1;
}

/** Select the lowest-metric route of `ns` matching the supplied FIB
 * selectors. */
static int select_row6(const struct netns *ns, const struct netdev *nd,
                       const struct route6_row *key, struct route6_row *selected)
{
    struct route6_row r;
    int n, found = 0;
    for (n = 0; route6_at_in(ns, n, &r); n++) {
        if ((!nd || r.ifindex == nd->index) && matches(&r, key) &&
            (!found || r.metric < selected->metric)) {
            *selected = r;
            found = 1;
        }
    }
    return found;
}

/** Find the stored copy of a selected row, including its exact gateway. */
static int selected_slot(const struct netdev *nd, const struct route6_row *r)
{
    int i;
    for (i = 0; i < table_size; i++) {
        const struct route6 *entry = &table6[i];
        if (entry->nd == nd && entry->plen == r->plen && entry->local == r->local &&
            entry->table == r->table && entry->type == r->type && entry->proto == r->proto &&
            entry->metric == r->metric && ip6_equal(entry->dst, r->dst) &&
            ip6_equal(entry->gw, r->gw))
            return i;
    }
    return -1;
}

/** Remove the selected FIB entry of `ns`, including its address
 * references. */
static void remove_row6(const struct netns *ns, const struct route6_row *r)
{
    struct netdev *nd = card_of(ns, r->ifindex);
    int i;
    if (!nd && typed(r->type))
        nd = netif_lo_of(ns);
    if (!generated_local(ns, nd, r, 1)) {
        i = selected_slot(nd, r);
        if (i >= 0)
            drop(&table6[i]);
    }
}

/** Check the gateway `gw` of a new route of `nd` before consuming or
 * replacing a table entry: neither a group, ::1, a mapped IPv4 address nor
 * an address of `nd`'s namespace, and reached on `nd`'s link by a route of
 * that namespace, whatever namespace the caller's context names. Called
 * under net_lock. */
static int valid_gateway(const struct netdev *nd, const uint8_t *gw)
{
    const struct netns *was = ip_ns;
    struct route6_row via;
    int rc = 0;

    if (ip6_is_unspecified(gw))
        return 0;
    ip_ns = nd->ns;
    if (ip6_is_multicast(gw) || ip6_is_loopback(gw) || ip6_is_v4mapped(gw) || netdev_owner6(gw))
        rc = -EINVAL;
    else if (!ip6_link_scoped(gw) &&
             (route6_resolve(gw, nd->index, &via) != nd || !ip6_is_unspecified(via.gw)))
        rc = -EHOSTUNREACH;
    ip_ns = was;
    return rc;
}

/** Whether src remains usable on this link, or any card for a global source.
 * Ignore the address being withdrawn while its slot is still present. */
static int has_source(const struct netdev *nd, const uint8_t *src, const struct netdev_addr6 *lost)
{
    int i, a;
    for (i = 0; i < netdev_listed(); i++) {
        struct netdev *at = netdev_at(i);
        if (at->ns != nd->ns || (at != nd && ip6_link_scoped(src)))
            continue;
        for (a = 0; a < at->naddr6; a++) {
            const struct netdev_addr6 *ip = &at->addr6[a];
            if (ip != lost && !(ip->flags & (NETDEV_A6_TENTATIVE | NETDEV_A6_DADFAILED)) &&
                ip6_equal(ip->addr, src))
                return 1;
        }
    }
    return 0;
}

/** Validate a proposed row before changing an existing route. */
static int route6_valid(const struct netdev *nd, const struct route6_row *r)
{
    if (typed(r->type))
        return ip6_is_unspecified(r->gw) && ip6_is_unspecified(r->prefsrc) ? 0 : -EINVAL;
    if (!nd->up)
        return -ENETDOWN;
    if (!ip6_is_unspecified(r->prefsrc) && !has_source(nd, r->prefsrc, 0))
        return -EINVAL;
    if (r->local && !ip6_is_unspecified(r->gw))
        return -EINVAL;
    return valid_gateway(nd, r->gw);
}

/** Give `r` the table its `local` says when it names none, and for an
 * addition the type of its table when it names none. */
static void row_defaults(struct route6_row *r, int del)
{
    if (!r->table)
        r->table = r->local ? NET_TABLE_LOCAL : NET_TABLE_MAIN;
    r->local = r->table == NET_TABLE_LOCAL;
    if (!del && !r->type)
        r->type = r->local ? NETDEV_RTN_LOCAL : NETDEV_RTN_UNICAST;
}

int route6_change_row(struct netdev *nd, const struct route6_row *input, int del, int replace)
{
    const struct netns *ns = nd ? nd->ns : net_ns_here();
    struct route6_row r = *input, selector;
    uint32_t lock;
    int i, generated, rc;
    if (r.plen > 128 || (!del && !nd))
        return -EINVAL;
    row_defaults(&r, del);
    if (nd && nd->loopback && !(r.type && typed(r.type)))
        return -EOPNOTSUPP;
    mask_prefix(r.dst, r.plen);
    lock = net_lock();
    if (del) {
        rc = select_row6(ns, nd, &r, &selector) ? 0 : -ESRCH;
        if (!rc)
            remove_row6(ns, &selector);
        net_unlock(lock);
        return rc;
    }
    rc = route6_valid(nd, &r);
    if (rc) {
        net_unlock(lock);
        return rc;
    }
    if (!r.metric)
        r.metric = 1024;
    selector = r;
    selector.proto = 0;
    if (replace)
        k_memset(selector.gw, 0, sizeof(selector.gw));
    generated = generated_local(ns, nd, &selector, 0);
    i = replace || r.local ? table_match(nd, &selector)
                           : find(r.table, nd, r.dst, r.plen, r.gw, r.metric);
    if ((generated || i >= 0) && !replace) {
        net_unlock(lock);
        return -EEXIST;
    }
    if (i < 0)
        i = free_slot();
    if (i < 0) {
        net_unlock(lock);
        return call_refused_note(-ENOBUFS);
    }
    if (generated)
        generated_local(ns, nd, &selector, 1);
    table6[i].nd = nd;
    table6[i].local = r.local;
    table6[i].type = r.type;
    table6[i].table = r.table;
    table6[i].learned = 0;
    k_memcpy(table6[i].dst, r.dst, IP6_ADDR_LEN);
    table6[i].plen = r.plen;
    k_memcpy(table6[i].gw, r.gw, IP6_ADDR_LEN);
    table6[i].metric = r.metric;
    k_memcpy(table6[i].prefsrc, r.prefsrc, IP6_ADDR_LEN);
    table6[i].proto = r.proto ? r.proto : ROUTE6_PROTO_BOOT;
    table6[i].expires = 0;
    net_unlock(lock);
    return 0;
}

/** Select the lowest-metric stored route for this device and exact prefix.
 * A direct selection excludes gateways. Return its slot, or -1. */
static int prefix_slot(const struct netdev *nd, const uint8_t *dst, int plen, int direct)
{
    int i, best = -1;
    for (i = 0; i < table_size; i++) {
        const struct route6 *r = &table6[i];
        if (r->nd == nd && r->table == NET_TABLE_MAIN && r->plen == plen &&
            ip6_prefix_match(dst, r->dst, plen) && (!direct || ip6_is_unspecified(r->gw)) &&
            (best < 0 || r->metric < table6[best].metric))
            best = i;
    }
    return best;
}

/** Insert an address route, refreshing a duplicate only when it expires.
 * expires is an absolute tick count, or zero for a permanent route. A
 * refreshed advertised prefix stays learned, so that a router's later
 * withdrawal still removes it, as Linux's fib6_add_rt2node keeps the
 * existing route's RTF_ADDRCONF. */
static void add_prefix(struct netdev *nd, const uint8_t *dst, int plen, uint32_t metric,
                       uint64_t expires)
{
    uint8_t prefix[IP6_ADDR_LEN];
    int i;
    k_memcpy(prefix, dst, sizeof(prefix));
    mask_prefix(prefix, plen);
    i = find(NET_TABLE_MAIN, nd, prefix, plen, ip6_any, metric);
    if (i >= 0) {
        if (table6[i].expires)
            set_expires(&table6[i], expires);
        return;
    }
    i = free_slot();
    if (i < 0)
        return;
    k_memset(&table6[i], 0, sizeof(table6[i]));
    table6[i].nd = nd;
    k_memcpy(table6[i].dst, prefix, sizeof(prefix));
    table6[i].plen = (uint8_t)plen;
    table6[i].type = NETDEV_RTN_UNICAST;
    table6[i].table = NET_TABLE_MAIN;
    table6[i].proto = ROUTE6_PROTO_KERNEL;
    table6[i].metric = metric;
    set_expires(&table6[i], expires);
}

/** Update the selected direct route for a former permanent address.
 * When the metric changes, install its new kernel route after deletion. */
static void update_prefix(struct netdev *nd, const struct netdev_addr6 *a, const uint8_t *dst,
                          int modify)
{
    uint32_t metric = a->metric ? a->metric : ROUTE6_METRIC_PREFIX;
    uint64_t expires =
        a->valid == NETDEV_LIFETIME_FOREVER ? 0 : a->since + (uint64_t)a->valid * TICK_HZ;
    int i = modify ? prefix_slot(nd, dst, a->prefix, 1) : -1;
    if (i >= 0) {
        if (table6[i].metric == metric) {
            set_expires(&table6[i], expires);
            return;
        }
        drop(&table6[i]);
    }
    add_prefix(nd, dst, a->prefix, metric, expires);
}

/** Delete a permanent address's prefix or let the remaining addresses
 * supply a deadline for a route that was permanent. */
static void cleanup_prefix(struct netdev *nd, const struct netdev_addr6 *a)
{
    uint64_t expires = 0;
    int i;
    for (i = 0; i < nd->naddr6; i++) {
        const struct netdev_addr6 *other = &nd->addr6[i];
        uint64_t end;
        if (other == a || other->prefix != a->prefix ||
            !ip6_prefix_match(other->addr, a->addr, a->prefix))
            continue;
        if (other->noprefix || (other->flags & NETDEV_A6_PERMANENT))
            return;
        end = other->since + (uint64_t)other->valid * TICK_HZ;
        if (end > expires)
            expires = end;
    }
    i = prefix_slot(nd, a->addr, a->prefix, 1);
    if (i < 0)
        return;
    if (!expires)
        drop(&table6[i]);
    else if (!table6[i].expires)
        set_expires(&table6[i], expires);
}

void route6_address_ready(struct netdev *nd, const struct netdev_addr6 *a)
{
    if (!ip6_is_unspecified(a->peer))
        add_prefix(nd, a->peer, 128, a->metric ? a->metric : ROUTE6_METRIC_PREFIX, 0);
}

void route6_address_update(struct netdev *nd, const struct netdev_addr6 *old,
                           const struct netdev_addr6 *a)
{
    int modify = old && (old->flags & NETDEV_A6_PERMANENT) && !old->noprefix;
    if (nd->loopback)
        return;
    if (old && !ip6_is_unspecified(old->peer) && !ip6_equal(old->peer, a->peer)) {
        int i = prefix_slot(nd, old->peer, old->prefix, 1);
        if (i >= 0)
            drop(&table6[i]);
    }
    if (!a->noprefix) {
        update_prefix(nd, a, a->addr, modify);
        if (old && !ip6_is_unspecified(a->peer))
            update_prefix(nd, a, a->peer, modify);
    } else if (modify)
        cleanup_prefix(nd, old);
    if (!old && !(a->flags & (NETDEV_A6_TENTATIVE | NETDEV_A6_DADFAILED)))
        route6_address_ready(nd, a);
}

void route6_address_removed(struct netdev *nd, int slot)
{
    struct netdev_addr6 *a = &nd->addr6[slot];
    int i;
    for (i = 0; i < table_size; i++)
        if (table6[i].nd && ip6_equal(table6[i].prefsrc, a->addr) &&
            !has_source(table6[i].nd, a->addr, a))
            k_memset(table6[i].prefsrc, 0, IP6_ADDR_LEN);
    if (!ip6_is_unspecified(a->peer)) {
        i = prefix_slot(nd, a->peer, 128, 0);
        if (i >= 0)
            drop(&table6[i]);
    }
    if ((a->flags & NETDEV_A6_PERMANENT) && !a->noprefix)
        cleanup_prefix(nd, a);
}

struct netdev *route6_added_local(const uint8_t *dst)
{
    const struct route6 *best = 0;
    int i;
    for (i = 0; i < table_size; i++) {
        const struct route6 *r = &table6[i];
        if (r->nd && r->nd->ns == ip_ns && r->local && ip6_prefix_match(dst, r->dst, r->plen) &&
            (!best || r->plen > best->plen || (r->plen == best->plen && r->metric < best->metric)))
            best = r;
    }
    return best ? best->nd : 0;
}

/** A table the heap has no room to grow refuses the route; the
 * advertisement that would refresh it comes again. */
void route6_learn(struct netdev *nd, const uint8_t *dst, int plen, const uint8_t *gw,
                  uint32_t metric, uint32_t lifetime)
{
    uint8_t d[IP6_ADDR_LEN], g[IP6_ADDR_LEN];
    int i;

    k_memcpy(d, dst, IP6_ADDR_LEN);
    mask_prefix(d, plen);
    k_memset(g, 0, sizeof(g));
    if (gw) {
        k_memcpy(g, gw, IP6_ADDR_LEN);
    }
    i = find(NET_TABLE_MAIN, nd, d, plen, g, metric);
    if (i >= 0 && !table6[i].learned) {
        if (gw || !lifetime || !table6[i].expires)
            return;
    }
    if (lifetime == 0) {
        if (i >= 0) {
            drop(&table6[i]);
        }
        return;
    }
    if (i < 0) {
        i = free_slot();
        if (i < 0) {
            return;
        }
        table6[i].nd = nd;
        table6[i].local = 0;
        table6[i].type = NETDEV_RTN_UNICAST;
        table6[i].table = NET_TABLE_MAIN;
        table6[i].learned = 1;
        k_memcpy(table6[i].dst, d, IP6_ADDR_LEN);
        table6[i].plen = (uint8_t)plen;
        k_memcpy(table6[i].gw, g, IP6_ADDR_LEN);
        table6[i].metric = metric;
        k_memset(table6[i].prefsrc, 0, IP6_ADDR_LEN);
        table6[i].proto = gw ? ROUTE6_PROTO_RA : ROUTE6_PROTO_KERNEL;
    }
    if (lifetime == NETDEV_LIFETIME_FOREVER) {
        table6[i].expires = 0;
    } else {
        set_expires(&table6[i], tick_count() + (uint64_t)lifetime * TICK_HZ);
    }
}

void route6_forget(struct netdev *nd, int proto)
{
    int i;

    for (i = 0; i < table_size; i++) {
        if (table6[i].nd == nd && (proto < 0 || table6[i].proto == proto)) {
            drop(&table6[i]);
        }
    }
}

void route6_ra_metric(struct netdev *nd, uint32_t metric)
{
    int i, j;

    for (i = 0; i < table_size; i++) {
        struct route6 *r = &table6[i];

        if (r->nd != nd || !r->learned || r->table != NET_TABLE_MAIN || r->plen != 0 ||
            r->metric == metric) {
            continue;
        }
        j = find(NET_TABLE_MAIN, nd, r->dst, 0, r->gw, metric);
        if (j < 0) {
            r->metric = metric;
            continue;
        }
        if (table6[j].learned && table6[j].expires != 0 &&
            (r->expires == 0 || r->expires > table6[j].expires)) {
            set_expires(&table6[j], r->expires);
        }
        drop(r);
    }
}

void route6_pass(void)
{
    int i;

    for (i = 0; i < table_size; i++) {
        struct route6 *r = &table6[i];

        if (!r->nd || r->expires == 0) {
            continue;
        }
        if (tick_count() >= r->expires) {
            r->nd = 0;
        } else {
            nd6_by_count(r->expires);
        }
    }
    trim_table();
}

void route6_ns_gone(const struct netns *ns)
{
    int i;

    for (i = 0; i < table_size; i++) {
        if (table6[i].nd && table6[i].nd->ns == ns)
            table6[i].nd = 0;
    }
    trim_table();
}

/** The interface of index `ifindex` of the network namespace `ip_ns`, or
 * NULL when that namespace has none. */
static struct netdev *by_index(int ifindex)
{
    struct netdev *nd = ip_ns && ifindex == 1 ? netif_lo_of(ip_ns) : netdev_by_index(ifindex);

    return nd && nd->ns == ip_ns ? nd : 0;
}

/** The cards of `ip_ns`, as route6.h says. */
int route6_cards_here(struct netdev **first)
{
    int i, n = 0;

    if (first) {
        *first = 0;
    }
    for (i = 0; i < netdev_count(); i++) {
        if (netdev_at(i)->ns == ip_ns && n++ == 0 && first) {
            *first = netdev_at(i);
        }
    }
    return n;
}

/**
 * ::1 and an address of `ip_ns`'s go by that namespace's `lo`. A group of
 * interface scope, ff01::/16, and the reserved scopes 0 and 15
 * have no route, since no datagram to one may leave the machine, and `lo`
 * carries no multicast. A link-scoped destination with no interface named
 * has one only in a namespace with one card, which is the link it means,
 * and a group with none goes by the namespace's first card. An interface
 * named is one of `ip_ns`'s. Any other unicast destination is the table's.
 * An interface that is down or has IPv6 disabled carries nothing, as
 * `netdev_route` judges IPv4's.
 */
struct netdev *ip6_route(const uint8_t *dst, int ifindex, uint8_t *via)
{
    struct netdev *nd = ip6_route_find(dst, ifindex, via);

    if (!nd) {
        net_mib6.ip6_out_no_routes++;
    }
    return nd;
}

/** Resolve the route and next hop inside the caller's bracket. */
static struct netdev *route_find(const uint8_t *dst, int ifindex, uint8_t *via)
{
    struct netdev *nd = 0, *first;

    if (ip6_is_loopback(dst) || (!ip6_is_multicast(dst) && netdev_owner6(dst))) {
        nd = netif_lo_of(ip_ns);
    } else if (ip6_link_scoped(dst)) {
        if (ifindex != 0) {
            nd = by_index(ifindex);
        } else if (route6_cards_here(&first) == 1) {
            nd = first;
        }
    } else if (ip6_is_multicast(dst)) {
        int scope = dst[1] & 0x0f;

        if (scope != 0 && scope != 1 && scope != 15) {
            if (ifindex != 0) {
                nd = by_index(ifindex);
            } else {
                (void)route6_cards_here(&nd);
            }
        }
    } else {
        nd = route6_lookup_mark(dst, ifindex, ip_mark, via);
        if (nd) {
            return nd;
        }
    }
    if (nd && (!nd->up || nd6_disabled(nd) ||
               (nd->loopback && !ip6_is_loopback(dst) && !netdev_owner6(dst)))) {
        nd = 0;
    }
    if (!nd) {
        return 0;
    }
    k_memcpy(via, dst, IP6_ADDR_LEN);
    return nd;
}

struct netdev *ip6_route_find(const uint8_t *dst, int ifindex, uint8_t *via)
{
    uint32_t flags = net_enter();
    struct netdev *nd = route_find(dst, ifindex, via);

    net_unlock(flags);
    return nd;
}
