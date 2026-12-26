/*
 * rule: the routing policy rules of IPv4 and IPv6, Linux's fib rules, which
 * choose the tables a route lookup reads (route.c, ip6/route6.c).
 *
 * Each family has a list ordered by priority, the lowest first; a rule added
 * with the priority of others goes after them. A lookup walks its family's
 * list: a rule whose selectors the datagram matches either ends the lookup
 * with an error, goes on at another rule, does nothing, or names a table,
 * whose best route ends the lookup unless the table has none, the route is
 * a throw route, or its prefix is no longer than the rule's
 * `suppress_prefixlen`. A walk that ends with no route finds none. Every
 * namespace starts with Linux's rules: for IPv4, the local table at 0, the
 * main at 32766 and the default at 32767; for IPv6, the first two.
 *
 * Everything here runs under net_lock.
 */

#ifndef _RULE_H_
#define _RULE_H_

#include "../lib/kint.h"
#include "driver/netdev_max.h"

/* What a rule does, Linux's FR_ACT_ numbers. */
#define NET_RULE_TO_TBL      1 /* look the route up in `table` */
#define NET_RULE_GOTO        2 /* go on at the rule of priority `target` */
#define NET_RULE_NOP         3
#define NET_RULE_BLACKHOLE   6 /* fail with EINVAL */
#define NET_RULE_UNREACHABLE 7 /* fail with ENETUNREACH */
#define NET_RULE_PROHIBIT    8 /* fail with EACCES */

/* FIB_RULE_INVERT: the rule applies to the datagrams its selectors do not
 * match. */
#define NET_RULE_INVERT 0x2u

/* The families, AF_INET's and AF_INET6's numbers, which socket.h has with
 * much that the route tables need not include. */
#define NET_RULE_V4 2
#define NET_RULE_V6 10

/* Linux's table numbers: none, the one a table past 255 shows in an 8-bit
 * field, the default, the main and the local. */
#define NET_TABLE_UNSPEC  0u
#define NET_TABLE_COMPAT  252u
#define NET_TABLE_DEFAULT 253u
#define NET_TABLE_MAIN    254u
#define NET_TABLE_LOCAL   255u

struct netns;

/* A rule. Addresses are in network order, the first 4 bytes for IPv4. */
struct net_rule {
    const struct netns *ns; /* NULL for the first namespace */
    uint32_t priority;
    uint32_t table;  /* the table of NET_RULE_TO_TBL */
    uint32_t target; /* the priority NET_RULE_GOTO goes on at */
    /* The datagram's mark matches when (mark ^ `mark`) & `mask` is 0. */
    uint32_t mark, mask;
    int32_t suppress_prefixlen; /* -1 for none */
    uint8_t family;             /* NET_RULE_V4 or NET_RULE_V6 */
    uint8_t action;             /* NET_RULE_* */
    uint8_t flags;              /* NET_RULE_INVERT */
    uint8_t proto;              /* who made it, an RTPROT_ number */
    uint8_t src_len, dst_len;   /* 0 matches every address */
    uint8_t src[16], dst[16];
    char iif[NETDEV_NAME_SIZE]; /* "" for any interface */
    char oif[NETDEV_NAME_SIZE];
};

/* What a lookup matches the rules against. `iif` is the interface a
 * datagram came in by, `lo`'s 1 for one this machine sends; `oif` the one
 * the sender is bound to, or 0. `src` is NULL while the source is not
 * chosen, which only a rule with no source prefix matches. */
struct net_flow {
    const struct netns *ns;
    uint8_t family;
    const uint8_t *dst, *src;
    uint32_t mark;
    int iif, oif;
};

/* Where a walk of the rules stands. `pos` starts at 0. */
struct net_rule_walk {
    int pos;
    int32_t suppress_prefixlen; /* of the rule that named `table` */
    uint32_t table;
};

/**
 * The next table a lookup for `fl` reads, in `w->table`: 1, 0 when no rule
 * is left, or the negative errno of a rule that ends the lookup.
 */
int net_rule_next(const struct net_flow *fl, struct net_rule_walk *w);

/** Copy the `n`th rule of `ns` of `family`, or of both families for 0, into
 * `out`: 1, or 0 past the last. */
int net_rule_at(const struct netns *ns, uint8_t family, int n, struct net_rule *out);

/** The priority of a rule of `family` added with none: one less than that
 * of the family's second rule, as Linux's fib_default_rule_pref gives, or 0
 * when it has no second rule or that rule's is 0. */
uint32_t net_rule_default_priority(const struct netns *ns, uint8_t family);

/**
 * Add the rule `r` after those of its priority. With `excl`, a rule that
 * differs from it in nothing but who made it is EEXIST. Returns 0,
 * -EINVAL for a NET_RULE_GOTO whose target is not past its priority, or a
 * NET_RULE_TO_TBL of no table, or -ENOBUFS, noted by `call_refused_note`, when
 * the heap has no room for it.
 */
int net_rule_add(const struct net_rule *r, int excl);

/**
 * Remove the first rule of `want`'s namespace and family that `want`
 * selects, copying it to `*gone`: its action, table, mark, mask, prefix
 * lengths, protocol and interface names where they are not 0 or "", its
 * `suppress_prefixlen` where it is not -1, and its priority when
 * `has_priority`. Returns 0 or -ENOENT.
 */
int net_rule_del(const struct net_rule *want, int has_priority, struct net_rule *gone);

/** Remove every rule of the namespace `ns`, which has ended. */
void net_rule_ns_gone(const struct netns *ns);

/** Give the namespace `ns`, which starts, Linux's first rules. Returns 0 or
 * -ENOBUFS. */
int net_rule_ns_start(const struct netns *ns);

#endif /* _RULE_H_ */
