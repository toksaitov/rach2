/*
 * rule.c: the routing policy rules of IPv4 and IPv6, as rule.h describes
 * them.
 */

#include "rule.h"
#include "driver/netdev.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../proc/refusal.h"

/* RTPROT_KERNEL, which Linux gives the rules a namespace starts with. */
#define RULE_PROTO_KERNEL 2

/* The rules of every namespace and family, in one array ordered by
 * priority: `initial_rules` until more are needed, then an array from the
 * heap that `rule_room` doubles and `rule_trim` gives back once the rules
 * fit the first again. */
#define NET_RULES_INITIAL 16

#define DEFAULT_RULE(fam, pref, tab)                                                 \
    {0, (pref), (tab), 0,   0,  0, -1, (fam), NET_RULE_TO_TBL, 0, RULE_PROTO_KERNEL, \
     0, 0,      {0},   {0}, "", ""}

static struct net_rule initial_rules[NET_RULES_INITIAL] = {
    DEFAULT_RULE(NET_RULE_V4, 0, NET_TABLE_LOCAL),
    DEFAULT_RULE(NET_RULE_V6, 0, NET_TABLE_LOCAL),
    DEFAULT_RULE(NET_RULE_V4, 32766, NET_TABLE_MAIN),
    DEFAULT_RULE(NET_RULE_V6, 32766, NET_TABLE_MAIN),
    DEFAULT_RULE(NET_RULE_V4, 32767, NET_TABLE_DEFAULT),
};
static struct net_rule *rules = initial_rules;
static int nrules = 5, rules_size = NET_RULES_INITIAL;

/** Whether the first `len` bits of `a` and `p` agree. */
static int prefix_match(const uint8_t *a, const uint8_t *p, int len)
{
    int i;

    for (i = 0; len > 0; i++, len -= 8) {
        uint8_t m = len >= 8 ? 0xff : (uint8_t)(0xff << (8 - len));

        if ((a[i] ^ p[i]) & m) {
            return 0;
        }
    }
    return 1;
}

/** Whether the interface of index `index` in the network namespace `ns` is
 * named `name`; any is, for "". Index 1 is the namespace's own `lo` in a
 * namespace but the first. */
static int named(const struct netns *ns, int index, const char *name)
{
    const struct netdev *nd;
    int i;

    if (!name[0]) {
        return 1;
    }
    nd = !index ? 0 : ns && index == 1 ? netif_lo_of(ns) : netdev_by_index(index);
    if (!nd) {
        return 0;
    }
    for (i = 0; i < NETDEV_NAME_SIZE && nd->name[i] == name[i]; i++) {
        if (!name[i]) {
            return 1;
        }
    }
    return i == NETDEV_NAME_SIZE;
}

/** Whether the rule `r` applies to the flow `fl`, its selectors inverted
 * by NET_RULE_INVERT. A flow with no source yet has the zero address. */
static int applies(const struct net_rule *r, const struct net_flow *fl)
{
    static const uint8_t none[16];
    int m = named(fl->ns, fl->iif, r->iif) && named(fl->ns, fl->oif, r->oif) &&
            !((r->mark ^ fl->mark) & r->mask) &&
            prefix_match(fl->src ? fl->src : none, r->src, r->src_len) &&
            prefix_match(fl->dst, r->dst, r->dst_len);

    return (r->flags & NET_RULE_INVERT) ? !m : m;
}

int net_rule_next(const struct net_flow *fl, struct net_rule_walk *w)
{
    while (w->pos < nrules) {
        const struct net_rule *r = &rules[w->pos++];
        int i;

        if (r->ns != fl->ns || r->family != fl->family || !applies(r, fl)) {
            continue;
        }
        switch (r->action) {
        case NET_RULE_TO_TBL:
            w->table = r->table;
            w->suppress_prefixlen = r->suppress_prefixlen;
            return 1;
        case NET_RULE_GOTO:
            /* A target no rule has leaves the walk where it is, as
             * Linux's unresolved goto does. */
            for (i = w->pos; i < nrules; i++) {
                if (rules[i].ns == r->ns && rules[i].family == r->family &&
                    rules[i].priority == r->target) {
                    w->pos = i;
                    break;
                }
            }
            continue;
        case NET_RULE_NOP:
            continue;
        case NET_RULE_UNREACHABLE:
            return -ENETUNREACH;
        case NET_RULE_PROHIBIT:
            return -EACCES;
        default:
            /* NET_RULE_BLACKHOLE, and the actions Linux reserves, which
             * its lookup treats as one. */
            return -EINVAL;
        }
    }
    return 0;
}

int net_rule_at(const struct netns *ns, uint8_t family, int n, struct net_rule *out)
{
    int i;

    for (i = 0; i < nrules; i++) {
        if (rules[i].ns == ns && (!family || rules[i].family == family) && n-- == 0) {
            *out = rules[i];
            return 1;
        }
    }
    return 0;
}

uint32_t net_rule_default_priority(const struct netns *ns, uint8_t family)
{
    int i, seen = 0;

    for (i = 0; i < nrules; i++) {
        if (rules[i].ns == ns && rules[i].family == family && ++seen == 2) {
            return rules[i].priority ? rules[i].priority - 1 : 0;
        }
    }
    return 0;
}

/** Whether the `n` bytes at `a` and `b` are the same. */
static int same_bytes(const char *a, const char *b, int n)
{
    while (n-- > 0) {
        if (*a++ != *b++) {
            return 0;
        }
    }
    return 1;
}

/** Whether `a` and `b` are the same rule but for who made it. */
static int same_rule(const struct net_rule *a, const struct net_rule *b)
{
    return a->ns == b->ns && a->family == b->family && a->priority == b->priority &&
           a->action == b->action && a->table == b->table && a->target == b->target &&
           a->mark == b->mark && a->mask == b->mask &&
           a->suppress_prefixlen == b->suppress_prefixlen && a->flags == b->flags &&
           a->src_len == b->src_len && a->dst_len == b->dst_len &&
           prefix_match(a->src, b->src, a->src_len) && prefix_match(a->dst, b->dst, a->dst_len) &&
           same_bytes(a->iif, b->iif, sizeof(a->iif)) && same_bytes(a->oif, b->oif, sizeof(a->oif));
}

/** Make room for one more rule, moving the rules to the heap or to a
 * larger array there. Returns 0 or -ENOBUFS. */
static int rule_room(void)
{
    struct net_rule *more;
    int size;

    if (nrules < rules_size) {
        return 0;
    }
    if (rules_size > 0x7fffffff / 2 / (int)sizeof(*more)) {
        return -ENOBUFS;
    }
    size = rules_size * 2;
    more = kzalloc((size_t)size * sizeof(*more));
    if (!more) {
        return call_refused_note(-ENOBUFS);
    }
    k_memcpy(more, rules, (size_t)nrules * sizeof(*more));
    if (rules != initial_rules) {
        kfree(rules);
    }
    rules = more;
    rules_size = size;
    return 0;
}

/** Give back the heap's array once the rules fit `initial_rules`. */
static void rule_trim(void)
{
    if (rules == initial_rules || nrules > NET_RULES_INITIAL) {
        return;
    }
    k_memcpy(initial_rules, rules, (size_t)nrules * sizeof(*rules));
    kfree(rules);
    rules = initial_rules;
    rules_size = NET_RULES_INITIAL;
}

/** Put `r` after the rules of its priority, with room already made. */
static void rule_insert(const struct net_rule *r)
{
    int i = nrules;

    while (i > 0 && rules[i - 1].priority > r->priority) {
        rules[i] = rules[i - 1];
        i--;
    }
    rules[i] = *r;
    nrules++;
}

int net_rule_add(const struct net_rule *r, int excl)
{
    int i, rc;

    if (r->action > NET_RULE_PROHIBIT || (r->action == NET_RULE_TO_TBL && !r->table) ||
        (r->action == NET_RULE_GOTO && r->target <= r->priority) ||
        (r->action != NET_RULE_GOTO && r->target)) {
        return -EINVAL;
    }
    for (i = 0; excl && i < nrules; i++) {
        if (same_rule(&rules[i], r)) {
            return -EEXIST;
        }
    }
    rc = rule_room();
    if (rc) {
        return rc;
    }
    rule_insert(r);
    return 0;
}

/** Whether the interfaces and prefixes `want` names, those not "" or 0,
 * are the rule `r`'s. */
static int selects_where(const struct net_rule *want, const struct net_rule *r)
{
    return (!want->iif[0] || same_bytes(r->iif, want->iif, sizeof(r->iif))) &&
           (!want->oif[0] || same_bytes(r->oif, want->oif, sizeof(r->oif))) &&
           (!want->src_len ||
            (r->src_len == want->src_len && prefix_match(r->src, want->src, r->src_len))) &&
           (!want->dst_len ||
            (r->dst_len == want->dst_len && prefix_match(r->dst, want->dst, r->dst_len)));
}

/** Whether `want` selects the rule `r`, as `net_rule_del` says. */
static int selects(const struct net_rule *want, int has_priority, const struct net_rule *r)
{
    return r->ns == want->ns && r->family == want->family &&
           (!want->action || r->action == want->action) &&
           (!want->table || r->table == want->table) &&
           (!has_priority || r->priority == want->priority) &&
           (!want->mark || r->mark == want->mark) && (!want->mask || r->mask == want->mask) &&
           (want->suppress_prefixlen == -1 || r->suppress_prefixlen == want->suppress_prefixlen) &&
           (!want->proto || r->proto == want->proto) && selects_where(want, r);
}

/** Remove the rule at `i`. */
static void rule_remove(int i)
{
    for (; i + 1 < nrules; i++) {
        rules[i] = rules[i + 1];
    }
    nrules--;
}

int net_rule_del(const struct net_rule *want, int has_priority, struct net_rule *gone)
{
    int i;

    for (i = 0; i < nrules; i++) {
        if (selects(want, has_priority, &rules[i])) {
            *gone = rules[i];
            rule_remove(i);
            rule_trim();
            return 0;
        }
    }
    return -ENOENT;
}

void net_rule_ns_gone(const struct netns *ns)
{
    int i = 0;

    while (i < nrules) {
        if (rules[i].ns == ns) {
            rule_remove(i);
        } else {
            i++;
        }
    }
    rule_trim();
}

int net_rule_ns_start(const struct netns *ns)
{
    static const struct net_rule first[5] = {
        DEFAULT_RULE(NET_RULE_V4, 0, NET_TABLE_LOCAL),
        DEFAULT_RULE(NET_RULE_V6, 0, NET_TABLE_LOCAL),
        DEFAULT_RULE(NET_RULE_V4, 32766, NET_TABLE_MAIN),
        DEFAULT_RULE(NET_RULE_V6, 32766, NET_TABLE_MAIN),
        DEFAULT_RULE(NET_RULE_V4, 32767, NET_TABLE_DEFAULT),
    };
    struct net_rule r;
    int i, rc;

    for (i = 0; i < 5; i++) {
        rc = rule_room();
        if (rc) {
            net_rule_ns_gone(ns);
            return rc;
        }
        r = first[i];
        r.ns = ns;
        rule_insert(&r);
    }
    return 0;
}
