/* Track confirmed IPv4 and IPv6 flows, with both directions indexed. */

#include "conntrack.h"
#include "../net_hook.h"
#include "../net.h"
#include "../nat/nat.h"
#include "../core/byteorder.h"
#include "../ip/ip.h"
#include "../ip6/ip6.h"
#include "../tcp/tcp.h"
#include "../../bkltimer.h"
#include "../../lib/krandom.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../proc/smp.h"
#include "../../timer.h"

#define CT_BUCKETS     2048u
#define CT_SWEEP       512u /* buckets looked at once a second */
#define CT_SWEEP_ALL   64u  /* ticks between two sweeps of a full table */
#define CT_MAX         8192u
#define CT_NS_MAX      2048u
#define IPS_SEEN_REPLY 2u
#define IPS_ASSURED    4u
#define IPS_CONFIRMED  8u
#define IPS_SRC_NAT    16u
#define IPS_DST_NAT    32u

struct ct_flow;

struct ct_domain {
    const struct netns *ns;
    unsigned count;
    struct ct_flow *flows;
    struct ct_domain *next;
    struct ct_domain **prev;
};

struct ct_key {
    struct ct_tuple tuple;
    struct ct_flow *flow;
    struct ct_key *next;
    struct ct_key **prev;
};

struct ct_flow {
    struct ct_key dir[2]; /* original, then reply */
    struct ct_domain *domain;
    struct ct_flow *next;
    struct ct_flow **prev;
    uint64_t expires; /* timer tick at which the entry stops matching */
    uint32_t id;
    uint32_t mark;
    uint32_t syn_end[2]; /* first sequence after each direction's SYN */
    uint32_t fin_end[2]; /* first sequence after each direction's FIN */
    unsigned syn;        /* directions whose SYN has passed */
    unsigned ack;        /* directions whose SYN has been acknowledged */
    unsigned fin;        /* directions whose FIN has passed */
    unsigned fin_ack;    /* directions whose FIN has been acknowledged */
    unsigned nat;        /* address or port bindings made in each direction */
    int seen_reply;
    int reset;
};

static struct ct_key *buckets[CT_BUCKETS];
static struct ct_domain *domains;
static unsigned count;
static unsigned translated;
static unsigned sweep;
static uint64_t swept_all; /* the tick of the last sweep of a full table */

/* The timer of the sweeps, which runs while there is a flow. */
static void ct_sweep(void);
static struct bkl_timer sweeper = NET_TIMER_INIT(ct_sweep, BKL_TICK_NETLINK);
static uint32_t salt;
static uint32_t last_id;

/** Add one byte to a Jenkins one-at-a-time hash. */
static uint32_t ct_hash_byte(uint32_t h, uint8_t b)
{
    h += b;
    h += h << 10;
    return h ^ (h >> 6);
}

/** Index the tuple and its namespace, mixing every field but the padding. */
static unsigned ct_bucket(const struct netns *ns, const struct ct_tuple *t)
{
    uint32_t h = salt;
    uintptr_t n = (uintptr_t)ns;
    unsigned i, size = t->family == NET_HOOK_IPV4 ? 4 : 16;

    for (i = 0; i < sizeof(n); i++) {
        h = ct_hash_byte(h, (uint8_t)n);
        n >>= 8;
    }
    for (i = 0; i < size; i++) {
        h = ct_hash_byte(h, t->src[i]);
        h = ct_hash_byte(h, t->dst[i]);
    }
    h = ct_hash_byte(h, (uint8_t)t->sport);
    h = ct_hash_byte(h, (uint8_t)(t->sport >> 8));
    h = ct_hash_byte(h, (uint8_t)t->dport);
    h = ct_hash_byte(h, (uint8_t)(t->dport >> 8));
    h = ct_hash_byte(h, t->family);
    h = ct_hash_byte(h, t->proto);
    h = ct_hash_byte(h, t->icmp_type);
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h & (CT_BUCKETS - 1);
}

/** Compare keys, ignoring any padding of the structure. */
static int ct_same(const struct ct_tuple *a, const struct ct_tuple *b)
{
    return a->family == b->family && a->proto == b->proto && a->icmp_type == b->icmp_type &&
           a->sport == b->sport && a->dport == b->dport && ip6_equal(a->src, b->src) &&
           ip6_equal(a->dst, b->dst);
}

/** Unlink a key if it was indexed. A tuple identical to its own reverse
 * uses only its original key. */
static void ct_unlink(struct ct_key *key)
{
    if (key->prev) {
        *key->prev = key->next;
        if (key->next) {
            key->next->prev = key->prev;
        }
    }
}

/** Free a confirmed flow and, when it was the last, its empty domain. */
static void ct_remove(struct ct_flow *f)
{
    struct ct_domain *d = f->domain;

    ct_unlink(&f->dir[0]);
    ct_unlink(&f->dir[1]);
    *f->prev = f->next;
    if (f->next) {
        f->next->prev = f->prev;
    }
    translated -= f->nat != 0;
    kfree(f);
    count--;
    if (--d->count == 0) {
        *d->prev = d->next;
        if (d->next) {
            d->next->prev = d->prev;
        }
        kfree(d);
    }
}

/** Look up a live key under net_lock. The returned key stays in the table
 * until the next removal. */
static struct ct_key *ct_find(const struct netns *ns, const struct ct_tuple *tuple, uint64_t now)
{
    struct ct_key *key;

    for (key = buckets[ct_bucket(ns, tuple)]; key; key = key->next) {
        if (key->flow->expires > now && key->flow->domain->ns == ns &&
            ct_same(tuple, &key->tuple)) {
            return key;
        }
    }
    return NULL;
}

/** Find an occupied namespace's connection table. */
static struct ct_domain *ct_domain_find(const struct netns *ns)
{
    struct ct_domain *d;

    for (d = domains; d; d = d->next) {
        if (d->ns == ns) {
            return d;
        }
    }
    return NULL;
}

/** Find a namespace's record or allocate an empty one. Its caller adds
 * the first flow before releasing the lock. */
static struct ct_domain *ct_domain_get(const struct netns *ns)
{
    struct ct_domain *d = ct_domain_find(ns);

    if (d) {
        return d;
    }
    d = kzalloc(sizeof(*d));
    if (d) {
        d->ns = ns;
        d->next = domains;
        d->prev = &domains;
        if (domains) {
            domains->prev = &d->next;
        }
        domains = d;
    }
    return d;
}

/** Index a directional key. */
static void ct_link(struct ct_flow *f, unsigned dir)
{
    struct ct_key *key = &f->dir[dir];
    struct ct_key **head = &buckets[ct_bucket(f->domain->ns, &key->tuple)];

    key->flow = f;
    key->prev = head;
    key->next = *head;
    if (*head) {
        (*head)->prev = &key->next;
    }
    *head = key;
}

/** Free the flows of the next `n` buckets that ended by the tick `now`. */
static void ct_reap(unsigned n, uint64_t now)
{
    while (n-- != 0) {
        struct ct_key *key = buckets[sweep];

        while (key) {
            struct ct_key *next = key->next;

            if (key->flow->expires <= now) {
                if (next && next->flow == key->flow) {
                    next = next->next;
                }
                ct_remove(key->flow);
            }
            key = next;
        }
        sweep = (sweep + 1) & (CT_BUCKETS - 1);
    }
}

/** Look at a quarter of the table, and again in a second while a flow is
 * left. A lookup passes over a flow that has ended, so only its memory and
 * its place in the counts wait for this. */
static void ct_sweep(void)
{
    ct_reap(CT_SWEEP, tick_count());
    if (count) {
        bkl_timer_in(&sweeper, TICK_HZ);
    }
}

/** Return whether `ns` may have one more flow. A full table is first rid of
 * the flows that have ended, at most once in CT_SWEEP_ALL ticks, since a
 * sender of many flows could ask for it with each. */
static int ct_room(const struct netns *ns)
{
    const struct ct_domain *d = ct_domain_find(ns);
    uint64_t now = tick_count();

    if (count < CT_MAX && (!d || d->count < CT_NS_MAX)) {
        return 1;
    }
    if (now - swept_all < CT_SWEEP_ALL) {
        return 0;
    }
    swept_all = now;
    ct_reap(CT_BUCKETS, now);
    d = ct_domain_find(ns);
    return count < CT_MAX && (!d || d->count < CT_NS_MAX);
}

/** Add an original and reply key, bounded per namespace and for the whole
 * machine. No key found before may be used after it, since it may free flows
 * that have ended. The caller supplies a live deadline before dropping the
 * lock. */
static struct ct_flow *ct_insert(const struct netns *ns, const struct ct_tuple *original,
                                 const struct ct_tuple *reply, unsigned nat)
{
    struct ct_flow *f;
    struct ct_domain *d;

    if (!ct_room(ns)) {
        return NULL;
    }
    f = kzalloc(sizeof(*f));
    if (!f) {
        return NULL;
    }
    d = ct_domain_get(ns);
    if (!d) {
        kfree(f);
        return NULL;
    }
    f->domain = d;
    if (last_id == (uint32_t)-1) {
        last_id = 0;
    }
    f->id = ++last_id;
    f->nat = nat;
    translated += nat != 0;
    f->dir[0].tuple = *original;
    f->dir[1].tuple = *reply;
    ct_link(f, 0);
    if (!ct_same(&f->dir[0].tuple, &f->dir[1].tuple)) {
        ct_link(f, 1);
    }
    f->next = d->flows;
    f->prev = &d->flows;
    if (f->next) {
        f->next->prev = &f->next;
    }
    d->flows = f;
    d->count++;
    if (count++ == 0) {
        bkl_timer_in(&sweeper, TICK_HZ);
    }
    return f;
}

/** Whether this ICMP message may report an error from another flow. */
static int ct_is_error(const struct ct_packet *p, const uint8_t *seg)
{
    if (p->len < 8) {
        return 0;
    }
    if (p->tuple.family == NET_HOOK_IPV4 && p->tuple.proto == IP_PROTO_ICMP) {
        return seg[0] == 3 || seg[0] == 11 || seg[0] == 12;
    }
    return p->tuple.family == NET_HOOK_IPV6 && p->tuple.proto == IP6_NH_ICMP6 && seg[0] >= 1 &&
           seg[0] <= 4;
}

/** Return the key for the other direction of a connection. */
static struct ct_key *ct_other(struct ct_key *key)
{
    return &key->flow->dir[key == &key->flow->dir[0]];
}

/** Resolve an ICMP quote and return the key of the error's direction. */
static struct ct_key *ct_related(const struct net_pkt *pkt, const struct ct_packet *p, uint64_t now)
{
    const uint8_t *quote = pkt->data + p->offset + 8;
    struct ct_packet inner;
    struct ct_tuple reverse;
    struct ct_key *key;

    if (!ct_packet_valid(p, pkt->data) || ct_packet_header(&inner, quote, p->len - 8, 1) != 1 ||
        inner.tuple.family != p->tuple.family || !ip6_equal(inner.tuple.src, p->tuple.dst) ||
        ct_packet_tuple(&inner, quote, 1) != 1) {
        return NULL;
    }
    if (pkt->ct && pkt->ct->keyed) {
        return ct_find(pkt->ns, &pkt->ct->tuple, now);
    }
    ct_tuple_reverse(&reverse, &inner.tuple);
    key = ct_find(pkt->ns, &reverse, now);
    if (key) {
        return key;
    }
    key = ct_find(pkt->ns, &inner.tuple, now);
    return key ? ct_other(key) : NULL;
}

/** Find the directional key on the wire or saved before translation. A
 * looped receive has already crossed both output hooks, so try its reverse. */
static struct ct_key *ct_packet_key(const struct net_pkt *pkt, const struct ct_tuple *tuple,
                                    uint64_t now)
{
    struct ct_key *key;
    struct ct_tuple reverse;

    if (pkt->ct && pkt->ct->keyed) {
        return ct_find(pkt->ns, &pkt->ct->tuple, now);
    }
    if (pkt->ct && pkt->ct->nat) {
        return NULL;
    }
    ct_tuple_reverse(&reverse, tuple);
    if (pkt->ct && pkt->ct->looped) {
        key = ct_find(pkt->ns, &reverse, now);
        if (key) {
            return ct_same(&reverse, tuple) ? key : ct_other(key);
        }
    }
    return ct_find(pkt->ns, tuple, now);
}

/** Check the flags and the initial acknowledgement before classifying
 * a TCP packet. An unsolicited ACK or RST cannot create a flow. */
static int ct_tcp_valid(const struct ct_flow *f, unsigned dir, const uint8_t *seg)
{
    unsigned flags = seg[13] & (TCP_SYN | TCP_ACK | TCP_FIN | TCP_RST);
    unsigned peer = 1u << (1 - dir);

    if ((flags & TCP_SYN) && (flags & (TCP_FIN | TCP_RST))) {
        return 0;
    }
    if (!f) {
        return flags == TCP_SYN;
    }
    if (f->ack == 3 && !(flags & TCP_SYN)) {
        return (flags & (TCP_ACK | TCP_RST)) != 0;
    }
    if (flags & TCP_ACK) {
        return (f->syn & peer) && read32be(seg + 8) == f->syn_end[1 - dir];
    }
    return flags == TCP_SYN;
}

/** Whether the segment at `seg` opens a connection anew on the tuple of `f`,
 * whose own was reset or closed and acknowledged in both directions, as
 * Linux reopens one from CLOSE or TIME_WAIT: a SYN alone, and after a close
 * not the last one of `dir` sent again. After a reset no end sends its SYN
 * again, and a new one has the same sequence number when it follows within
 * the clock tick that numbered the last. */
static int ct_tcp_reopens(const struct ct_flow *f, unsigned dir, const uint8_t *seg)
{
    if ((seg[13] & (TCP_SYN | TCP_ACK | TCP_FIN | TCP_RST)) != TCP_SYN) {
        return 0;
    }
    if (f->reset || f->fin_ack != 3) {
        return f->reset;
    }
    return !(f->syn & (1u << dir)) || read32be(seg + 4) + 1 != f->syn_end[dir];
}

/** Read and classify a packet. When it belongs to a live connection, return
 * its directional key through `key`. A SYN that opens a connection anew on
 * the tuple of a closed one removes the closed one and is new, so that the
 * packet's mark, translation and sequence numbers owe it nothing; any other
 * packet leaves the table unchanged.
 * `p` contains the transport header for packets eligible for confirmation. */
static unsigned ct_classify(const struct net_pkt *pkt, struct ct_packet *p, struct ct_key **key,
                            uint64_t now)
{
    const uint8_t *seg;
    struct ct_flow *f;
    int rc;
    unsigned dir;

    *key = NULL;
    rc = ct_packet_header(p, pkt->data, pkt->len, 0);
    if (rc != 1) {
        return CT_INVALID;
    }
    seg = pkt->data + p->offset;
    if (ct_is_error(p, seg)) {
        *key = ct_related(pkt, p, now);
        return *key ? CT_RELATED : CT_INVALID;
    }
    rc = ct_packet_tuple(p, pkt->data, 0);
    if (rc == 0) {
        return CT_UNTRACKED;
    }
    if (rc < 0 || !ct_packet_valid(p, pkt->data)) {
        return CT_INVALID;
    }
    *key = ct_packet_key(pkt, &p->tuple, now);
    f = *key ? (*key)->flow : NULL;
    dir = f && *key == &f->dir[1];
    if (f && p->tuple.proto == IP_PROTO_TCP && ct_tcp_reopens(f, dir, seg)) {
        ct_remove(f);
        f = NULL;
        *key = NULL;
        dir = 0;
    }
    if ((p->tuple.proto == IP_PROTO_TCP && !ct_tcp_valid(f, dir, seg)) ||
        (!f && ((p->tuple.proto == IP_PROTO_ICMP && p->tuple.icmp_type == 0) ||
                (p->tuple.proto == IP6_NH_ICMP6 && p->tuple.icmp_type == 129)))) {
        *key = NULL;
        return CT_INVALID;
    }
    return f && (dir || f->seen_reply) ? CT_ESTABLISHED : CT_NEW;
}

unsigned ct_state(const struct net_pkt *pkt, uint32_t *mark)
{
    struct ct_key *key;
    struct ct_packet p;
    unsigned state = ct_classify(pkt, &p, &key, tick_count());

    if (mark) {
        *mark = key ? key->flow->mark : pkt->ct && pkt->ct->marked ? pkt->ct->mark : 0;
    }
    return state;
}

void ct_set_mark(const struct net_pkt *pkt, uint32_t mark)
{
    struct ct_key *key;
    struct ct_packet p;

    unsigned state = ct_classify(pkt, &p, &key, tick_count());

    if (key) {
        key->flow->mark = mark;
    } else if (state == CT_NEW && pkt->ct) {
        pkt->ct->mark = mark;
        pkt->ct->marked = 1;
    }
}

int ct_nat_active(void)
{
    return translated != 0;
}

int ct_nat_replay(struct net_pkt *pkt, int source)
{
    struct ct_path *ct = pkt->ct;
    struct ct_key *key, *other;
    struct ct_packet p;
    struct ct_tuple to, mapped;
    unsigned state;
    int rc;

    if (!ct || ct->looped || (ct->nat & (source ? CT_NAT_SRC : CT_NAT_DST))) {
        return 1;
    }
    state = ct_classify(pkt, &p, &key, tick_count());
    if (!key) {
        return state == CT_NEW ? 0 : 1;
    }
    other = ct_other(key);
    if (!(key->flow->nat & (source == (key == &key->flow->dir[0]) ? CT_NAT_SRC : CT_NAT_DST))) {
        return 1;
    }
    ct->tuple = key->tuple;
    ct->keyed = 1;
    if (state == CT_RELATED) {
        rc = nat_error(pkt, &p, &other->tuple, source);
        return rc ? rc : 1;
    }
    ct_tuple_reverse(&mapped, &other->tuple);
    to = p.tuple;
    if (source) {
        k_memcpy(to.src, mapped.src, 16);
        to.sport = mapped.sport;
    } else {
        k_memcpy(to.dst, mapped.dst, 16);
        to.dport = mapped.dport;
    }
    if (to.proto == IP_PROTO_ICMP || to.proto == IP6_NH_ICMP6) {
        to.sport = mapped.sport;
    }
    rc = nat_rewrite(pkt, &p, &to);
    return rc ? rc : 1;
}

/** Test whether an endpoint choice would collide with an existing reply. */
static int ct_nat_collision(const struct netns *ns, const struct ct_tuple *tuple, uint64_t now)
{
    struct ct_tuple reply;

    ct_tuple_reverse(&reply, tuple);
    return ct_find(ns, &reply, now) != NULL;
}

/** Choose a free TCP or UDP port or echo identifier for the new reply. */
static int ct_nat_port(const struct netns *ns, struct ct_tuple *tuple, int source,
                       const struct ct_nat_range *range, uint64_t now)
{
    int ports = tuple->proto == IP_PROTO_TCP || tuple->proto == IP_PROTO_UDP;
    uint16_t *port = source || !ports ? &tuple->sport : &tuple->dport;
    unsigned candidate, first, span, attempt;

    if (range->ports && (!ports || range->last < range->first)) {
        return -EINVAL;
    }
    if ((!range->ports || (*port >= range->first && *port <= range->last)) &&
        !ct_nat_collision(ns, tuple, now)) {
        return 0;
    }
    if (!range->ports && !source) {
        return -EADDRINUSE;
    }
    first = range->ports ? range->first : ports ? 1024u : 0;
    span = (range->ports ? range->last : 65535u) - first + 1;
    candidate = first;
    for (attempt = 0; attempt < span && attempt <= CT_MAX; attempt++, candidate++) {
        *port = (uint16_t)candidate;
        if (!ct_nat_collision(ns, tuple, now)) {
            return 0;
        }
    }
    return -EADDRINUSE;
}

int ct_nat_bind(struct net_pkt *pkt, int source, const struct ct_nat_range *range)
{
    struct ct_path *ct = pkt->ct;
    struct ct_packet p;
    struct ct_tuple to;
    struct ct_key *key;
    uint64_t now = tick_count();
    unsigned flag = source ? CT_NAT_SRC : CT_NAT_DST;
    int rc;

    if (!ct || ct->looped || (ct->nat & flag) || ct_classify(pkt, &p, &key, now) != CT_NEW || key) {
        return 0;
    }
    to = p.tuple;
    if (range->address) {
        k_memcpy(source ? to.src : to.dst, range->address, to.family == NET_HOOK_IPV4 ? 4 : 16);
    }
    rc = ct_nat_port(pkt->ns, &to, source, range, now);
    if (rc) {
        return rc;
    }
    rc = nat_rewrite(pkt, &p, &to);
    if (rc) {
        return rc;
    }
    if (!ct->nat) {
        ct->tuple = p.tuple;
    }
    ct->nat |= flag;
    return 1;
}

/** Advance the TCP opening and closing state after an accepted segment of
 * `len` bytes at `seg`. Returns the number of seconds to keep the refreshed
 * entry. */
static unsigned ct_tcp_refresh(struct ct_flow *f, unsigned dir, const uint8_t *seg, uint32_t len)
{
    unsigned flags = seg[13];
    unsigned bit = 1u << dir, peer = 1u << (1 - dir);

    if (flags & TCP_SYN) {
        if (!(f->syn & bit)) {
            f->syn |= bit;
            f->syn_end[dir] = read32be(seg + 4) + 1;
        }
    }
    if (flags & TCP_ACK) {
        f->ack |= peer;
        if ((f->fin & peer) && (int32_t)(read32be(seg + 8) - f->fin_end[1 - dir]) >= 0) {
            f->fin_ack |= peer;
        }
    }
    if ((flags & TCP_FIN) && !(f->fin & bit)) {
        f->fin |= bit;
        f->fin_end[dir] = read32be(seg + 4) + (len - (uint32_t)(seg[12] >> 4) * 4u) + 1;
    }
    f->reset |= (flags & TCP_RST) != 0;
    if (f->reset) {
        return 10;
    }
    if (f->fin) {
        return 120;
    }
    if (f->ack == 3) {
        return 432000u;
    }
    return f->seen_reply ? 60 : 120;
}

/** Index a new connection with the original tuple and the wire reply.
 * A translated packet must have a binding before being sent or delivered. */
static struct ct_flow *ct_confirm_new(const struct net_pkt *pkt, const struct ct_tuple *tuple,
                                      uint64_t now)
{
    const struct ct_path *ct = pkt->ct;
    const struct ct_tuple *original = ct && ct->nat ? &ct->tuple : tuple;
    struct ct_tuple reply;

    ct_tuple_reverse(&reply, tuple);
    if (ct && ct->nat && (ct_find(pkt->ns, original, now) || ct_find(pkt->ns, &reply, now))) {
        return NULL;
    }
    return ct_insert(pkt->ns, original, &reply, ct ? ct->nat : 0);
}

/** Confirm an accepted datagram at the end of LOCAL_IN or POST_ROUTING.
 * With no space the packet goes on and no entry is made. */
static int ct_confirm(void *priv, struct net_pkt *pkt, int point)
{
    struct ct_key *key;
    struct ct_packet p;
    struct ct_flow *f;
    unsigned state, dir, seconds;
    uint64_t now = tick_count();

    (void)priv;
    (void)point;
    state = ct_classify(pkt, &p, &key, now);
    if (state != CT_NEW && state != CT_ESTABLISHED) {
        return NET_ACCEPT;
    }
    f = key ? key->flow : ct_confirm_new(pkt, &p.tuple, now);
    if (!f) {
        return pkt->ct && pkt->ct->nat ? NET_DROP : NET_ACCEPT;
    }
    if (pkt->ct && pkt->ct->marked) {
        f->mark = pkt->ct->mark;
    }
    dir = key == &f->dir[1];
    f->seen_reply |= dir;
    seconds = 30;
    if (p.tuple.proto == IP_PROTO_TCP) {
        seconds = ct_tcp_refresh(f, dir, pkt->data + p.offset, p.len);
    } else if (p.tuple.proto == IP_PROTO_UDP && f->seen_reply) {
        seconds = 120;
    }
    f->expires = now + (uint64_t)seconds * TICK_HZ;
    return NET_ACCEPT;
}

void ct_ns_gone(const struct netns *ns)
{
    struct ct_domain *d = ct_domain_find(ns);
    struct ct_flow *f = d ? d->flows : NULL;

    while (f) {
        struct ct_flow *next = f->next;

        ct_remove(f);
        f = next;
    }
}

int ct_snapshot(const struct netns *ns, int family, struct ct_row **rows)
{
    struct ct_domain *d;
    struct ct_flow *f;
    struct ct_row *out;
    unsigned n = 0, cap;
    uint64_t now;
    uint32_t lock = net_lock();

    *rows = NULL;
    d = ct_domain_find(ns);
    cap = d ? d->count : 0;
    if (!cap) {
        net_unlock(lock);
        return 0;
    }
    out = kmalloc(cap * sizeof(*out));
    if (!out) {
        net_unlock(lock);
        return -ENOMEM;
    }
    now = tick_count();
    for (f = d->flows; f; f = f->next) {
        if (f->expires <= now || (family != -1 && f->dir[0].tuple.family != family)) {
            continue;
        }
        out[n].tuple[0] = f->dir[0].tuple;
        out[n].tuple[1] = f->dir[1].tuple;
        out[n].id = f->id;
        out[n].mark = f->mark;
        out[n].status = IPS_CONFIRMED | (f->seen_reply ? IPS_SEEN_REPLY : 0) |
                        (f->nat & CT_NAT_SRC ? IPS_SRC_NAT : 0) |
                        (f->nat & CT_NAT_DST ? IPS_DST_NAT : 0);
        if (f->ack == 3 || (f->dir[0].tuple.proto == IP_PROTO_UDP && f->seen_reply)) {
            out[n].status |= IPS_ASSURED;
        }
        out[n].seconds = (uint32_t)tick_div(f->expires - now + TICK_HZ - 1, TICK_HZ, 0);
        n++;
    }
    net_unlock(lock);
    *rows = out;
    return (int)n;
}

int ct_delete(const struct netns *ns, const struct ct_tuple *tuple, const uint32_t *id)
{
    struct ct_key *key = ct_find(ns, tuple, tick_count());

    if (!key || (id && *id != key->flow->id)) {
        return -ENOENT;
    }
    ct_remove(key->flow);
    return 0;
}

void ct_start(void)
{
    static struct net_hook_ops ops[] = {
        {ct_confirm, NULL, NET_HOOK_IPV4, NET_HOOK_LOCAL_IN, 0x7fffffff, NULL},
        {ct_confirm, NULL, NET_HOOK_IPV4, NET_HOOK_POST_ROUTING, 0x7fffffff, NULL},
        {ct_confirm, NULL, NET_HOOK_IPV6, NET_HOOK_LOCAL_IN, 0x7fffffff, NULL},
        {ct_confirm, NULL, NET_HOOK_IPV6, NET_HOOK_POST_ROUTING, 0x7fffffff, NULL}};
    unsigned i;

    salt = krandom_u32();
    for (i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        (void)net_hook_register(&ops[i]);
    }
}
