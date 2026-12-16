/*
 * route.c: the IPv4 routing tables, as driver/netdev.h declares them.
 *
 * The routes the cards imply are found from them when they are asked for:
 * each address's subnet or peer prefix, reached on the link, and a card's
 * gateway as its default route, in the main table, and the addresses
 * themselves and their broadcasts in the local table; `lo` has none. The
 * routes a program adds, through SIOCADDRT or RTM_NEWROUTE, to the main, the
 * local or a numbered table, are kept in one array that grows. A lookup
 * reads the tables the rules choose (rule.h); in each it takes, of the
 * routes of interfaces that are up and have that destination, the one of
 * the longest prefix, then of the lowest metric, then the first found, which
 * puts an implied route before an added one of the same prefix and metric,
 * as Linux's kernel routes come first.
 *
 * Each network namespace has tables of its own: a route is its interface's
 * namespace's, and one of a type with no interface is on that namespace's
 * `lo`. A listing gives the routes of the namespace it is asked for, and a
 * lookup reads those of `ip_ns`, the namespace the stack sends or delivers
 * for.
 */

#include "driver/netdev.h"
#include "ip/ip.h"
#include "ip6/route6.h"
#include "net.h"
#include "netconf.h"
#include "rule.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"

/* An added route: datagrams for `dst`/`mask` leave by `nd`, to `gw`, or on
 * the link when it is 0, at `metric`; `lo` for a route of a type that has
 * no interface. `nd` is NULL in a free entry. */
struct added_rt {
    struct netdev *nd;
    struct netdev_rt row;
};

/* The added routes, in an array of `added_room` that `added_free` doubles
 * when every entry is taken. */
#define ROUTE4_INITIAL 32

static struct added_rt *added;
static int added_room, added_used;

/* The lookups the stack made and those that found no route, which
 * /proc/net/stat/rt_cache reports. */
uint32_t netdev_route_lookups;
uint32_t netdev_route_misses;

/** A free entry of the added routes, made by doubling the array when every
 * entry is taken; -1 when the heap has no room. Call under net_lock. */
static int added_free(void)
{
    struct added_rt *more;
    int i, room;

    for (i = 0; i < added_room; i++) {
        if (!added[i].nd)
            return i;
    }
    if (added_room > 0x7fffffff / 2 / (int)sizeof(*more))
        return -1;
    room = added_room ? added_room * 2 : ROUTE4_INITIAL;
    more = kzalloc((size_t)room * sizeof(*more));
    if (!more)
        return -1;
    if (added_room)
        k_memcpy(more, added, (size_t)added_room * sizeof(*more));
    kfree(added);
    added = more;
    i = added_room;
    added_room = room;
    return i;
}

/** Return an empty table to the heap, or compact a quarter-full table to
 * half its capacity. Keep its previous order and storage on a failed
 * allocation. The caller holds net_lock. */
static void added_trim(void)
{
    struct added_rt *less = 0;
    int i, n = 0, room = 0;

    if (added_used) {
        if (added_room <= ROUTE4_INITIAL || added_used > added_room / 4)
            return;
        room = added_room / 2;
        while (room > ROUTE4_INITIAL && added_used <= room / 4)
            room /= 2;
        less = kzalloc((size_t)room * sizeof(*less));
        if (!less)
            return;
        for (i = 0; i < added_room; i++) {
            if (added[i].nd)
                less[n++] = added[i];
        }
    }
    kfree(added);
    added = less;
    added_room = room;
}

/** Remove an occupied slot under net_lock. The caller trims after the walk. */
static void added_remove(int i)
{
    added[i].nd = 0;
    added_used--;
}

/** Add or replace a route in its chosen slot under net_lock. */
static void added_store(int i, struct netdev *nd, const struct netdev_rt *r)
{
    if (!added[i].nd)
        added_used++;
    added[i].nd = nd;
    added[i].row = *r;
    added[i].row.ifindex = nd->index;
    if (!added[i].row.table)
        added[i].row.table = NET_TABLE_MAIN;
}

/* The tables `added_at` enumerates: the main, the local, and the others. */
#define TABLES_MAIN  0
#define TABLES_LOCAL 1
#define TABLES_OTHER 2

/** Which of TABLES_* the table of the stored route `r` is. */
static int tables_of(const struct netdev_rt *r)
{
    return r->table == NET_TABLE_MAIN    ? TABLES_MAIN
           : r->table == NET_TABLE_LOCAL ? TABLES_LOCAL
                                         : TABLES_OTHER;
}

/** Whether `r` is of a type that has no interface. */
static int typed(const struct netdev_rt *r)
{
    return r->type != NETDEV_RTN_UNICAST && r->type != NETDEV_RTN_LOCAL &&
           r->type != NETDEV_RTN_BROADCAST;
}

/** The number of ones `mask` begins with. */
static int32_t prefix_len(uint32_t mask)
{
    int32_t n = 0;

    for (; mask & 0x80000000u; mask <<= 1) {
        n++;
    }
    return n;
}

/** Whether `mask` is contiguous: ones from the top, then zeros. */
static int mask_contiguous(uint32_t mask)
{
    return (~mask & (~mask + 1u)) == 0;
}

/** The `n`th route `nd` implies, its subnets then its gateway, into `out`;
 * the count of them when `n` is past them, as a negative number. */
static int implied_at(const struct netdev *nd, int n, struct netdev_rt *out)
{
    int a, count = 0;

    if (!nd->up) {
        return 0;
    }
    for (a = -1; a < nd->naddr2; a++) {
        uint32_t ip = a < 0 ? nd->ip : nd->ip2[a];
        uint32_t mask = a < 0 ? nd->mask : nd->mask2[a];
        uint32_t dst = netdev_addr_dst(nd, a);

        if (!netdev_addr_has_route(ip, dst, mask) || netdev_secondary(nd, a) ||
            NETDEV_ADDR4(nd, a + 1).noprefix || (NETDEV_ADDR4(nd, a + 1).deleted & ADDR4_PREFIX)) {
            continue;
        }
        if (count++ == n) {
            out->dst = dst & mask;
            out->mask = mask;
            out->gw = 0;
            out->src = ip;
            out->kind = NETDEV_RT_LINK;
            out->type = NETDEV_RTN_UNICAST;
            out->table = NET_TABLE_MAIN;
            out->proto = 2;
            out->scope = 253;
            out->prefsrc = ip;
            out->metric = NETDEV_ADDR4(nd, a + 1).metric;
            return 1;
        }
    }
    if (nd->gateway != 0 && count++ == n) {
        out->dst = out->mask = 0;
        out->gw = nd->gateway;
        out->src = netdev_source(nd, nd->gateway, 0);
        out->kind = NETDEV_RT_DEFAULT;
        out->type = NETDEV_RTN_UNICAST;
        out->table = NET_TABLE_MAIN;
        out->proto = 3;
        out->scope = 0;
        out->prefsrc = out->metric = 0;
        return 1;
    }
    return -count;
}

/** Whether this local-table route already appeared on the device. */
static int local_seen(const struct netdev *nd, int a, int bit, uint32_t dst)
{
    int i, k;
    for (i = -1; i <= a; i++) {
        for (k = bit == ADDR4_LOCAL ? ADDR4_LOCAL : ADDR4_BROADCAST;
             k <= (bit == ADDR4_LOCAL ? ADDR4_LOCAL : ADDR4_SUBNET_BROADCAST); k *= 2) {
            if (i == a && k == bit)
                return 0;
            if (netdev_addr_local(nd, i, k) == dst)
                return 1;
        }
    }
    return 0;
}

/** Find an added route of the namespace `ns` by its position among those of
 * `tables`, one of TABLES_*. */
static int added_at(const struct netns *ns, int n, int tables, struct netdev_rt *out)
{
    int i;
    for (i = 0; i < added_room; i++) {
        const struct added_rt *entry = &added[i];
        if (entry->nd && entry->nd->ns == ns && tables_of(&entry->row) == tables && n-- == 0) {
            *out = entry->row;
            out->src = out->prefsrc ? out->prefsrc
                       : typed(out) ? 0
                                    : netdev_source(entry->nd, out->gw, out->scope);
            return 1;
        }
    }
    return 0;
}

/** Enumerate the local routes of `ns` under the caller's net_lock. */
static int local_route_at(const struct netns *ns, int n, struct netdev_rt *out)
{
    int i, a, bit;
    for (i = 0; i < netdev_count(); i++) {
        struct netdev *nd = netdev_at(i);
        for (a = -1; a < nd->naddr2 && nd->ns == ns; a++) {
            for (bit = ADDR4_LOCAL; bit <= ADDR4_SUBNET_BROADCAST; bit *= 2) {
                uint32_t dst = netdev_addr_local(nd, a, bit);
                if (!dst || local_seen(nd, a, bit, dst) || n-- != 0)
                    continue;
                out->dst = dst;
                out->mask = 0xffffffffu;
                out->gw = out->metric = 0;
                {
                    int primary = netdev_primary_slot(nd, a);
                    out->src = out->prefsrc = primary < 0 ? nd->ip : nd->ip2[primary];
                }
                out->kind = bit == ADDR4_LOCAL ? NETDEV_RT_LOCAL : NETDEV_RT_BROADCAST;
                out->type = bit == ADDR4_LOCAL ? NETDEV_RTN_LOCAL : NETDEV_RTN_BROADCAST;
                out->table = NET_TABLE_LOCAL;
                out->scope = bit == ADDR4_LOCAL ? 254 : 253;
                out->proto = 2;
                out->ifindex = nd->index;
                return 1;
            }
        }
    }
    return added_at(ns, n, TABLES_LOCAL, out);
}

int netdev_local_route_at_in(const struct netns *ns, int n, struct netdev_rt *out)
{
    uint32_t flags = net_lock();
    int found = local_route_at(ns, n, out);

    net_unlock(flags);
    return found;
}

int netdev_local_route_at(int n, struct netdev_rt *out)
{
    return netdev_local_route_at_in(net_ns_here(), n, out);
}

int netdev_has_link_route(const struct netdev *nd, uint32_t dst, uint32_t mask)
{
    struct netdev_rt r;
    int n;

    for (n = 0; implied_at(nd, n, &r) > 0 && r.kind == NETDEV_RT_LINK; n++) {
        if (r.dst == dst && r.mask == mask) {
            return 1;
        }
    }
    return 0;
}

/** Enumerate the main-table routes of `ns` under the caller's net_lock. */
static int route_at(const struct netns *ns, int n, struct netdev_rt *out)
{
    int i, got;

    for (i = 0; i < netdev_count(); i++) {
        struct netdev *nd = netdev_at(i);

        if (nd->ns != ns) {
            continue;
        }
        got = implied_at(nd, n, out);
        if (got > 0) {
            out->ifindex = nd->index;
            return 1;
        }
        n += got;
    }
    return added_at(ns, n, TABLES_MAIN, out);
}

int netdev_route_at_in(const struct netns *ns, int n, struct netdev_rt *out)
{
    uint32_t flags = net_lock();
    int found = route_at(ns, n, out);

    net_unlock(flags);
    return found;
}

int netdev_route_at(int n, struct netdev_rt *out)
{
    return netdev_route_at_in(net_ns_here(), n, out);
}

int netdev_route_other_at_in(const struct netns *ns, int n, struct netdev_rt *out)
{
    uint32_t flags = net_lock();
    int found = added_at(ns, n, TABLES_OTHER, out);

    net_unlock(flags);
    return found;
}

int netdev_route_other_at(int n, struct netdev_rt *out)
{
    return netdev_route_other_at_in(net_ns_here(), n, out);
}

/** The interface of index `index` of the namespace `ns`, `lo` but for a
 * namespace's own, or NULL. */
static struct netdev *dev_of(const struct netns *ns, int index)
{
    int i;

    for (i = 0; i < netdev_count(); i++) {
        if (netdev_at(i)->index == index && netdev_at(i)->ns == ns) {
            return netdev_at(i);
        }
    }
    return ns && index == 1 ? netif_lo_of(ns) : 0;
}

struct netdev *netdev_route(uint32_t dst, uint32_t *via)
{
    return netdev_route_on(dst, 0, via);
}

struct netdev *netdev_route_on(uint32_t dst, int ifindex, uint32_t *via)
{
    struct netdev_rt row = {0};
    struct netdev *nd = netdev_route_lookup(dst, ifindex, &row);
    if (nd)
        *via = row.gw ? row.gw : dst;
    return nd;
}

/** Whether `r` covers `dst` and may carry it: a route of a type with no
 * interface, or one of an interface that is up, `ifindex`'s when it is not
 * 0. Takes it into `*best` when it is better than the `*found` there. */
static void table_take(const struct netns *ns, const struct netdev_rt *r, uint32_t dst, int ifindex,
                       struct netdev_rt *best, int *found)
{
    struct netdev *nd;

    if ((dst & r->mask) != r->dst) {
        return;
    }
    if (!typed(r)) {
        nd = dev_of(ns, r->ifindex);
        if (!nd || !nd->up || (ifindex && r->ifindex != ifindex)) {
            return;
        }
    }
    if (!*found || r->mask > best->mask || (r->mask == best->mask && r->metric < best->metric)) {
        *best = *r;
        *found = 1;
    }
}

/** The best route to `dst` in `table` of `ns`, as
 * `netdev_route_lookup_mark` says, into `*best`: 1, or 0 when the table has
 * none. The local table, whose addresses `ip_is_local` judges before a
 * lookup, has none here. The caller holds net_lock. */
static int table_best(const struct netns *ns, uint32_t table, uint32_t dst, int ifindex,
                      struct netdev_rt *best)
{
    struct netdev_rt r;
    int i, found = 0;

    if (table == NET_TABLE_MAIN) {
        for (i = 0; route_at(ns, i, &r); i++) {
            table_take(ns, &r, dst, ifindex, best, &found);
        }
    } else if (table != NET_TABLE_LOCAL) {
        for (i = 0; i < added_room; i++) {
            if (added[i].nd && added[i].nd->ns == ns && added[i].row.table == table) {
                table_take(ns, &added[i].row, dst, ifindex, best, &found);
            }
        }
    }
    return found;
}

/** Select a route of `ns` and its interface through the rules, under the
 * caller's net_lock. */
static struct netdev *route_lookup(const struct netns *ns, uint32_t dst, int ifindex, uint32_t mark,
                                   struct netdev_rt *best)
{
    struct netdev *lo = netif_lo_of(ns);
    struct net_rule_walk walk;
    struct net_flow fl;
    struct netdev_rt r;
    struct netdev *out = 0;
    uint8_t to[4];

    netdev_route_lookups++;
    to[0] = (uint8_t)(dst >> 24);
    to[1] = (uint8_t)(dst >> 16);
    to[2] = (uint8_t)(dst >> 8);
    to[3] = (uint8_t)dst;
    k_memset(&fl, 0, sizeof(fl));
    fl.ns = ns;
    fl.family = NET_RULE_V4;
    fl.dst = to;
    fl.mark = mark;
    fl.iif = lo ? lo->index : 0;
    fl.oif = ifindex;
    walk.pos = 0;
    while (net_rule_next(&fl, &walk) > 0) {
        if (!table_best(ns, walk.table, dst, ifindex, &r) || r.type == NETDEV_RTN_THROW ||
            prefix_len(r.mask) <= walk.suppress_prefixlen) {
            continue;
        }
        if (r.type == NETDEV_RTN_UNICAST) {
            *best = r;
            out = dev_of(ns, r.ifindex);
        }
        break;
    }
    if (!out && ifindex) {
        /* Linux's rule for a socket bound to a card: with no route of the
         * card's, the destination is taken to be on its link. */
        out = dev_of(ns, ifindex);
        if (out && out->up) {
            struct netdev_rt direct = {0};
            direct.dst = dst;
            direct.mask = 0xffffffffu;
            direct.ifindex = ifindex;
            direct.type = NETDEV_RTN_UNICAST;
            direct.table = NET_TABLE_MAIN;
            direct.src = netdev_source(out, 0, NETDEV_SCOPE_LINK);
            *best = direct;
            return out;
        }
        out = 0;
    }
    if (!out) {
        netdev_route_misses++;
        return 0;
    }
    best->src = best->prefsrc ? best->prefsrc : netdev_source(out, best->gw, best->scope);
    return out;
}

struct netdev *netdev_route_input(uint32_t dst, uint32_t src, int iif, uint32_t mark,
                                  struct netdev_rt *best)
{
    uint32_t flags = net_lock();
    struct net_rule_walk walk;
    struct net_flow fl;
    struct netdev_rt r;
    struct netdev *out = 0;
    uint8_t to[4], from[4];
    int rc;

    netdev_route_lookups++;
    k_memset(best, 0, sizeof(*best));
    to[0] = (uint8_t)(dst >> 24);
    to[1] = (uint8_t)(dst >> 16);
    to[2] = (uint8_t)(dst >> 8);
    to[3] = (uint8_t)dst;
    from[0] = (uint8_t)(src >> 24);
    from[1] = (uint8_t)(src >> 16);
    from[2] = (uint8_t)(src >> 8);
    from[3] = (uint8_t)src;
    k_memset(&fl, 0, sizeof(fl));
    fl.ns = ip_ns;
    fl.family = NET_RULE_V4;
    fl.dst = to;
    fl.src = from;
    fl.mark = mark;
    fl.iif = iif;
    walk.pos = 0;
    while ((rc = net_rule_next(&fl, &walk)) > 0) {
        if (!table_best(ip_ns, walk.table, dst, 0, &r) || r.type == NETDEV_RTN_THROW ||
            prefix_len(r.mask) <= walk.suppress_prefixlen) {
            continue;
        }
        if (r.type == NETDEV_RTN_UNICAST) {
            *best = r;
            out = dev_of(ip_ns, r.ifindex);
        } else {
            best->type = r.type;
        }
        break;
    }
    if (rc < 0) {
        best->type = rc == -ENETUNREACH ? NETDEV_RTN_UNREACHABLE
                     : rc == -EACCES    ? NETDEV_RTN_PROHIBIT
                                        : NETDEV_RTN_BLACKHOLE;
    }
    if (!out) {
        netdev_route_misses++;
    }
    net_unlock(flags);
    return out;
}

struct netdev *netdev_route_lookup_mark(uint32_t dst, int ifindex, uint32_t mark,
                                        struct netdev_rt *best)
{
    uint32_t flags = net_lock();
    struct netdev *nd;

    nd = route_lookup(ip_ns, dst, ifindex, mark, best);
    net_unlock(flags);
    return nd;
}

struct netdev *netdev_route_lookup(uint32_t dst, int ifindex, struct netdev_rt *best)
{
    return netdev_route_lookup_mark(dst, ifindex, 0, best);
}

/** Check whether a gateway can be reached under the caller's net_lock. */
static int gateway_reachable(const struct netdev *nd, uint32_t gw)
{
    struct netdev_rt r;
    int i;
    if (!nd->up || !gw)
        return 0;
    for (i = 0; implied_at(nd, i, &r) > 0; i++) {
        if (r.kind == NETDEV_RT_LINK && (gw & r.mask) == r.dst)
            return 1;
    }
    for (i = 0; i < added_room; i++) {
        r = added[i].row;
        if (added[i].nd == nd && r.kind == NETDEV_RT_ADDED && !r.gw && r.scope >= 253 &&
            (gw & r.mask) == r.dst)
            return 1;
    }
    return 0;
}

int netdev_gateway_reachable(const struct netdev *nd, uint32_t gw)
{
    uint32_t flags = net_lock();
    int found = gateway_reachable(nd, gw);

    net_unlock(flags);
    return found;
}

/** Match the prefix and the optional delete selectors. */
static int route_matches(const struct netdev_rt *old, const struct netdev_rt *r)
{
    return old->dst == r->dst && old->mask == r->mask && (!r->gw || old->gw == r->gw) &&
           (!r->metric || old->metric == r->metric) && (!r->proto || old->proto == r->proto) &&
           (r->scope == 255 || old->scope == r->scope) &&
           (!r->prefsrc || r->prefsrc == old->prefsrc) && (!r->type || old->type == r->type);
}

/** Find the lowest-metric explicit copy of the kernel prefix matching key.
 * With exact set, zero also selects that metric alone. */
static int stored_prefix4(const struct netdev *nd, const struct netdev_rt *key, int exact)
{
    int i, best = -1;
    for (i = 0; i < added_room; i++) {
        const struct netdev_rt *r = &added[i].row;
        if (added[i].nd == nd && r->kind == NETDEV_RT_ADDED && r->table == NET_TABLE_MAIN &&
            route_matches(r, key) && (!exact || r->metric == key->metric) &&
            (best < 0 || r->metric < added[best].row.metric))
            best = i;
    }
    return best;
}

void netdev_prefix_metric(struct netdev *nd, int a, uint32_t metric, int fresh)
{
    struct addr4_routes *opts = &NETDEV_ADDR4(nd, a + 1);
    uint32_t dst = netdev_addr_dst(nd, a), prior = opts->metric;
    uint32_t local = a < 0 ? nd->ip : nd->ip2[a];
    struct netdev_rt key = {0};
    int old, hidden;
    opts->metric = metric;
    key.mask = a < 0 ? nd->mask : nd->mask2[a];
    if ((!fresh && prior == metric) || !nd->up || opts->noprefix || netdev_secondary(nd, a) ||
        !netdev_addr_has_route(local, dst, key.mask))
        return;
    key.dst = dst & key.mask;
    key.scope = 253;
    key.proto = 2;
    key.prefsrc = local;
    key.metric = metric;
    hidden = stored_prefix4(nd, &key, 1) >= 0;
    if (!fresh && (opts->deleted & ADDR4_PREFIX)) {
        key.metric = prior;
        old = stored_prefix4(nd, &key, 0);
        /* Linux inserts first, then deletes with zero as a metric wildcard. */
        if (old >= 0 && (prior || added[old].row.metric <= metric)) {
            added_remove(old);
            added_trim();
        } else if (!prior)
            hidden = 1;
    }
    if (hidden)
        opts->deleted |= ADDR4_PREFIX;
    else
        opts->deleted &= ~ADDR4_PREFIX;
}

/** Suppress every address reference to the generated local-table route. */
static void remove_local(struct netdev *nd, const struct netdev_rt *old)
{
    int a, bit;
    for (a = -1; a < nd->naddr2; a++) {
        for (bit = ADDR4_LOCAL; bit <= ADDR4_SUBNET_BROADCAST; bit *= 2) {
            if ((bit == ADDR4_LOCAL) == (old->kind == NETDEV_RT_LOCAL) &&
                netdev_addr_local(nd, a, bit) == old->dst)
                NETDEV_ADDR4(nd, a + 1).deleted |= bit;
        }
    }
}

struct netdev *netdev_added_local(uint32_t dst, int kind)
{
    const struct added_rt *best = 0;
    int i;
    for (i = 0; i < added_room; i++) {
        const struct added_rt *e = &added[i];
        if (e->nd && e->nd->ns == ip_ns && e->row.kind == kind &&
            (dst & e->row.mask) == e->row.dst &&
            (!best || e->row.mask > best->row.mask ||
             (e->row.mask == best->row.mask && e->row.metric < best->row.metric)))
            best = e;
    }
    return best ? best->nd : 0;
}

/** Remove the generated route named by a successful table lookup. */
static void remove_generated(struct netdev *nd, const struct netdev_rt *r)
{
    int a;
    if (r->kind == NETDEV_RT_DEFAULT) {
        nd->gateway = 0;
        if (nd == netdev_first())
            net_ip_gateway = 0;
        return;
    }
    for (a = -1; a < nd->naddr2; a++) {
        uint32_t mask = a < 0 ? nd->mask : nd->mask2[a];
        if (mask == r->mask && (netdev_addr_dst(nd, a) & mask) == r->dst) {
            NETDEV_ADDR4(nd, a + 1).deleted |= ADDR4_PREFIX;
        }
    }
}

/** Find a generated route of `ns` to delete or replace. */
static struct netdev *generated_match(const struct netns *ns, struct netdev *nd,
                                      const struct netdev_rt *r, int del, struct netdev_rt *old)
{
    int i, n;
    for (i = 0; i < netdev_count(); i++) {
        struct netdev *at = netdev_at(i);
        if (at->ns != ns || (del && nd && nd != at))
            continue;
        for (n = 0; implied_at(at, n, old) > 0; n++) {
            if (old->dst == r->dst && old->mask == r->mask &&
                (del ? route_matches(old, r) : old->metric == r->metric))
                return at;
        }
    }
    return 0;
}

/** Whether an interface of `ns` has the address `ip`, under net_lock. */
static int owned(const struct netns *ns, uint32_t ip)
{
    const struct netns *was = ip_ns;
    int has;

    ip_ns = ns;
    has = netdev_owns(ip);
    ip_ns = was;
    return has;
}

/** Check the prefix, device, preferred source and gateway before insertion. */
static int route_valid(struct netdev *nd, const struct netdev_rt *r)
{
    if (!nd || !mask_contiguous(r->mask) || (r->dst & ~r->mask) != 0 ||
        (r->prefsrc && !owned(nd->ns, r->prefsrc)))
        return -EINVAL;
    if (r->type && typed(r))
        return r->gw ? -EINVAL : 0;
    if (!nd->up && r->scope != 254)
        return -ENETDOWN;
    if (r->gw && (r->scope >= 253 || !gateway_reachable(nd, r->gw)))
        return -ENETUNREACH;
    return 0;
}

/** Store the local-table route `r` of `nd` in the entry `slot`. */
static void local_store(int slot, struct netdev *nd, const struct netdev_rt *r)
{
    added_store(slot, nd, r);
    added[slot].row.table = NET_TABLE_LOCAL;
    added[slot].row.type = r->kind == NETDEV_RT_LOCAL ? NETDEV_RTN_LOCAL : NETDEV_RTN_BROADCAST;
}

/** Find an explicit slot of `ns` to replace or delete, or the first free
 * slot. */
static int local_slot(const struct netns *ns, const struct netdev *nd, const struct netdev_rt *r,
                      int del)
{
    int i, slot = -1;
    for (i = 0; i < added_room; i++) {
        const struct added_rt *e = &added[i];
        if (!e->nd) {
            if (!del && slot < 0)
                slot = i;
        } else if (e->nd->ns == ns && e->row.kind >= NETDEV_RT_LOCAL &&
                   (!r->kind || r->kind == e->row.kind) &&
                   (del ? ((!nd || nd == e->nd) && route_matches(&e->row, r))
                        : (r->dst == e->row.dst && r->mask == e->row.mask &&
                           r->metric == e->row.metric)))
            return i;
    }
    return slot;
}

/** Whether `ns`'s local table has a generated route that a change of `r` on
 * `nd`, NULL for any, finds, as `local_slot` finds an added one; the route
 * is put in `*row`. */
static int local_find(const struct netns *ns, const struct netdev *nd, const struct netdev_rt *r,
                      int del, struct netdev_rt *row)
{
    int n;

    for (n = 0; local_route_at(ns, n, row); n++) {
        if ((!nd || nd->index == row->ifindex) && (!r->kind || r->kind == row->kind) &&
            (del ? route_matches(row, r)
                 : (r->dst == row->dst && r->mask == row->mask && r->metric == row->metric)))
            return 1;
    }
    return 0;
}

int netdev_local_route_change(struct netdev *nd, const struct netdev_rt *r, int del, int replace)
{
    const struct netns *ns = nd ? nd->ns : net_ns_here();
    struct netdev_rt row;
    int found, slot = local_slot(ns, nd, r, del);
    if (!del) {
        int rc = route_valid(nd, r);
        if (rc)
            return rc;
        if (r->kind < NETDEV_RT_LOCAL || r->gw)
            return -EINVAL;
    }
    if (slot >= 0 && added[slot].nd) {
        if (del) {
            added_remove(slot);
            added_trim();
            return 0;
        }
        if (!replace)
            return -EEXIST;
    } else {
        found = local_find(ns, nd, r, del, &row);
        if (del) {
            if (!found)
                return -ESRCH;
            remove_local(dev_of(ns, row.ifindex), &row);
            return 0;
        }
        if (found && !replace)
            return -EEXIST;
        if (slot < 0 && (slot = added_free()) < 0)
            return -ENOBUFS;
        if (found)
            remove_local(dev_of(ns, row.ifindex), &row);
    }
    local_store(slot, nd, r);
    return 0;
}

/** The added route of `ns` and the table of `r` that a change of `r`
 * finds: for `del`, the first `route_matches` selects, of `nd` unless it is
 * NULL; otherwise the one of the same prefix and metric. -1 for none. The
 * first free entry is put in `*free_slot`, -1 for none. */
static int added_find(const struct netns *ns, const struct netdev *nd, const struct netdev_rt *r,
                      int del, int *free_slot)
{
    int i;

    *free_slot = -1;
    for (i = 0; i < added_room; i++) {
        const struct netdev_rt *at = &added[i].row;

        if (!added[i].nd) {
            if (*free_slot < 0)
                *free_slot = i;
        } else if (added[i].nd->ns == ns && at->kind < NETDEV_RT_LOCAL && at->table == r->table &&
                   (del ? (!nd || nd == added[i].nd) && route_matches(at, r)
                        : at->dst == r->dst && at->mask == r->mask && at->metric == r->metric)) {
            return i;
        }
    }
    return -1;
}

int netdev_route_change(struct netdev *nd, const struct netdev_rt *r, int del, int replace)
{
    const struct netns *ns = nd ? nd->ns : net_ns_here();
    struct netdev_rt old, row = *r;
    struct netdev *generated = 0;
    int i, slot, rc;

    if (!row.table)
        row.table = NET_TABLE_MAIN;
    if (!del && !row.type)
        row.type = NETDEV_RTN_UNICAST;
    if (!del && (rc = route_valid(nd, &row)) != 0)
        return rc;
    if (row.table == NET_TABLE_MAIN && (!row.type || row.type == NETDEV_RTN_UNICAST))
        generated = generated_match(ns, nd, &row, del, &old);
    if (generated && del) {
        remove_generated(generated, &old);
        return 0;
    }
    if (generated && !replace)
        return -EEXIST;
    i = added_find(ns, nd, &row, del, &slot);
    if (del) {
        if (i < 0)
            return -ESRCH;
        added_remove(i);
        added_trim();
        return 0;
    }
    if (i >= 0) {
        if (!replace)
            return -EEXIST;
        slot = i;
    }
    if (slot < 0 && (slot = added_free()) < 0)
        return -ENOBUFS;
    if (generated)
        remove_generated(generated, &old);
    added_store(slot, nd, &row);
    added[slot].row.kind = NETDEV_RT_ADDED;
    return 0;
}

int netdev_route_add(struct netdev *nd, uint32_t dst, uint32_t mask, uint32_t gw, uint32_t metric,
                     int replace)
{
    struct netdev_rt r = {0};
    r.dst = dst;
    r.mask = mask;
    r.gw = gw;
    r.metric = metric;
    r.scope = gw ? 0 : 253;
    r.proto = 3;
    return netdev_route_change(nd, &r, 0, replace);
}

uint32_t netdev_default_gateway(const struct netdev *nd)
{
    uint32_t gw = nd->gateway, metric = 0;
    int i;

    if (gw != 0) {
        return gw;
    }
    for (i = 0; i < added_room; i++) {
        if (added[i].nd == nd && added[i].row.table == NET_TABLE_MAIN && added[i].row.mask == 0 &&
            added[i].row.gw != 0 && (gw == 0 || added[i].row.metric < metric)) {
            gw = added[i].row.gw;
            metric = added[i].row.metric;
        }
    }
    return gw;
}

int netdev_route_del(struct netdev *nd, uint32_t dst, uint32_t mask, uint32_t gw)
{
    struct netdev_rt r = {0};
    r.dst = dst;
    r.mask = mask;
    r.gw = gw;
    r.scope = 255;
    return netdev_route_change(nd, &r, 1, 0);
}

void netdev_route_flush(struct netdev *nd, int all)
{
    int i;
    for (i = 0; i < added_room; i++) {
        if (added[i].nd == nd && (all || added[i].row.scope != 254))
            added_remove(i);
    }
    added_trim();
    nd->gateway = 0;
    if (nd == netdev_first())
        net_ip_gateway = 0;
}

void netdev_route_ns_gone(const struct netns *ns)
{
    int i;

    for (i = 0; i < added_room; i++) {
        if (added[i].nd && added[i].nd->ns == ns)
            added_remove(i);
    }
    added_trim();
    route6_ns_gone(ns);
}

void netdev_route_lost_source(const struct netns *ns, uint32_t ip)
{
    int i;
    if (!ip || owned(ns, ip))
        return;
    for (i = 0; i < added_room; i++) {
        if (added[i].nd && added[i].nd->ns == ns && added[i].row.prefsrc == ip)
            added_remove(i);
    }
    added_trim();
}
