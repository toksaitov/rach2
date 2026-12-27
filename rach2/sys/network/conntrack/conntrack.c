/*
 * Track confirmed IPv4 and IPv6 flows, with both directions indexed.
 *
 * Packets run here beside each other (net.h), as in Linux's nf_conntrack. A
 * packet finds its flow in the table under RCU and takes no lock; `ct_lock`
 * guards every change of the table and of what counts it, and a flow's own
 * lock what its packets change of it. A flow leaves the table once, and its
 * memory after a grace period, so whoever found it may go on with it in the
 * same bracket. `ct_lock` comes before a flow's, and nobody takes both.
 */

#include "conntrack.h"
#include "../net_hook.h"
#include "../net.h"
#include "../nat/nat.h"
#include "../core/byteorder.h"
#include "../ip/ip.h"
#include "../ip6/ip6.h"
#include "../tcp/tcp.h"
#include "../../svctimer.h"
#include "../../lib/krandom.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../lib/rcu.h"
#include "../../lib/spinlock.h"
#include "../../mm/kheap.h"
#include "../../timer.h"

#define CT_BUCKETS     2048u
#define CT_SWEEP       512u /* buckets looked at once a second */
#define CT_SWEEP_ALL   64u  /* ticks between two sweeps of a full table */
#define CT_MAX         8192u
#define CT_NEW_TICKS   (30u * TICK_HZ) /* until the flow's first packet sets its own */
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
    struct ct_key *next; /* read under RCU, and kept when the key leaves */
    struct ct_key **prev;
};

struct ct_flow {
    struct ct_key dir[2]; /* original, then reply */
    const struct netns *ns;
    struct ct_domain *domain;
    struct ct_flow *next;
    struct ct_flow **prev;
    struct rcu_head rcu;
    int gone; /* out of the table, under `ct_lock` */
    uint32_t id;
    unsigned nat; /* address or port bindings made in each direction */
    /* The tick at which the entry stops matching, and the mark: a word each,
     * which a packet writes and reads whole. */
    uint32_t expires;
    uint32_t mark;
    /* What `lock` guards, changed by the flow's packets. */
    struct spinlock lock;
    uint32_t syn_end[2]; /* first sequence after each direction's SYN */
    uint32_t fin_end[2]; /* first sequence after each direction's FIN */
    unsigned syn;        /* directions whose SYN has passed */
    unsigned ack;        /* directions whose SYN has been acknowledged */
    unsigned fin;        /* directions whose FIN has passed */
    unsigned fin_ack;    /* directions whose FIN has been acknowledged */
    int seen_reply;
    int reset;
};

static struct ct_key *buckets[CT_BUCKETS];
static uint32_t salt;

/* What guards the chains of `buckets`, the domains and their lists, a flow's
 * `gone`, and all of the counts below. A packet of a flow that is there takes
 * it never, so one is enough for the whole table. */
static struct spinlock ct_lock = SPINLOCK_INIT_NAMED("conntrack");
static struct ct_domain *domains;
static unsigned count;
static unsigned translated; /* also read without the lock (`ct_nat_active`) */
static unsigned sweep;
static uint64_t swept_all; /* the tick of the last sweep of a full table */
static uint32_t last_id;

/* Who has asked for the tracking of a namespace, by family, as Linux's
 * nf_conntrack_net counts users4 and users6. A record is there while either
 * count is not 0; a packet reads the list under RCU, and `ct_lock` guards its
 * changes. `tracking` is the number of counts that are not 0, read without
 * the lock so that a packet costs one load while nobody tracks. */
struct ct_users {
    const struct netns *ns;
    unsigned users[NET_HOOK_FAMILIES];
    struct ct_users *next; /* read under RCU, and kept when the record leaves */
    struct rcu_head rcu;
};

static struct ct_users *users;
static unsigned tracking;

/* The timer of the sweeps, which runs while there is a flow. */
static void ct_sweep(void);
static struct svc_timer sweeper = NET_TIMER_BESIDE_INIT(ct_sweep);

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

/** Whether `f` has ended by the tick `now`. The longest flow is far shorter
 * than the 2^31 ticks in which the difference keeps its sign, and one that has
 * ended is swept out in seconds. */
static int ct_ended(const struct ct_flow *f, uint64_t now)
{
    return (int32_t)(f->expires - (uint32_t)now) <= 0;
}

/** Unlink a key if it was indexed. A tuple identical to its own reverse
 * uses only its original key. The key keeps its `next`, along which a packet
 * that is at it goes on. */
static void ct_unlink(struct ct_key *key)
{
    if (key->prev) {
        *key->prev = key->next;
        if (key->next) {
            key->next->prev = key->prev;
        }
    }
}

/** Free the flow that left the table a grace period ago. */
static void ct_free(struct rcu_head *head)
{
    kfree((char *)head - offsetof(struct ct_flow, rcu));
}

/** Take a confirmed flow out of the table and, when it was the last, free its
 * empty domain; nothing when another processor took it out first. The caller
 * holds `ct_lock`, and may use the flow until its bracket ends. */
static void ct_remove(struct ct_flow *f)
{
    struct ct_domain *d = f->domain;

    if (f->gone) {
        return;
    }
    f->gone = 1;
    ct_unlink(&f->dir[0]);
    ct_unlink(&f->dir[1]);
    *f->prev = f->next;
    if (f->next) {
        f->next->prev = f->prev;
    }
    translated -= f->nat != 0;
    call_rcu(&f->rcu, ct_free);
    count--;
    if (--d->count == 0) {
        *d->prev = d->next;
        if (d->next) {
            d->next->prev = d->prev;
        }
        kfree(d);
    }
}

/** Look up a live key in a bracket, whose read section keeps the key returned
 * and its flow until it ends, though another processor may take them out of
 * the table meanwhile. */
static struct ct_key *ct_find(const struct netns *ns, const struct ct_tuple *tuple, uint64_t now)
{
    struct ct_key *key;

    for (key = rcu_dereference(struct ct_key, buckets[ct_bucket(ns, tuple)]); key;
         key = rcu_dereference(struct ct_key, key->next)) {
        if (!ct_ended(key->flow, now) && key->flow->ns == ns && ct_same(tuple, &key->tuple)) {
            return key;
        }
    }
    return NULL;
}

/** Find an occupied namespace's connection table. The caller holds `ct_lock`,
 * or the stack to itself. */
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

/** Find a namespace's record or allocate an empty one. The caller holds
 * `ct_lock`, and adds the first flow before it lets go. */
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

/** Index a directional key of a flow whose members a packet reads are all
 * set, since another processor may find it at once. */
static void ct_link(struct ct_flow *f, unsigned dir)
{
    struct ct_key *key = &f->dir[dir];
    struct ct_key **head = &buckets[ct_bucket(f->ns, &key->tuple)];

    key->flow = f;
    key->prev = head;
    key->next = *head;
    if (*head) {
        (*head)->prev = &key->next;
    }
    rcu_assign_pointer(*head, key);
}

/** Take out the flows of the next `n` buckets that ended by the tick `now`.
 * The caller holds `ct_lock`. */
static void ct_reap(unsigned n, uint64_t now)
{
    while (n-- != 0) {
        struct ct_key *key = buckets[sweep];

        while (key) {
            struct ct_key *next = key->next;

            if (ct_ended(key->flow, now)) {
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
    spin_lock(&ct_lock);
    ct_reap(CT_SWEEP, tick_count());
    if (count) {
        svc_timer_in(&sweeper, TICK_HZ);
    }
    spin_unlock(&ct_lock);
}

/** Return whether `ns` may have one more flow. A full table is first rid of
 * the flows that have ended, at most once in CT_SWEEP_ALL ticks, since a
 * sender of many flows could ask for it with each. The caller holds
 * `ct_lock`. */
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

/** Add the new flow `f`, whose tuples, namespace and deadline are set, bounded
 * per namespace and for the whole machine. Returns 1, or 0 with no room or no
 * memory. The caller holds `ct_lock`. */
static int ct_insert(struct ct_flow *f)
{
    struct ct_domain *d = ct_room(f->ns) ? ct_domain_get(f->ns) : NULL;

    if (!d) {
        return 0;
    }
    f->domain = d;
    if (last_id == (uint32_t)-1) {
        last_id = 0;
    }
    f->id = ++last_id;
    translated += f->nat != 0;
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
        svc_timer_in(&sweeper, TICK_HZ);
    }
    return 1;
}

/** The record of the users of `ns`, or NULL. The caller holds `ct_lock`. */
static struct ct_users **ct_users_slot(const struct netns *ns)
{
    struct ct_users **link;

    for (link = &users; *link && (*link)->ns != ns; link = &(*link)->next) {
    }
    return link;
}

/** Free the record that left the list a grace period ago. */
static void ct_users_free(struct rcu_head *head)
{
    kfree((char *)head - offsetof(struct ct_users, rcu));
}

/** Take the TCP flows of `ns` and `family` as open in both directions,
 * as Linux's nf_ct_tcp_fixup makes those it finds liberal when the tracking
 * of a namespace begins again: their handshakes and closes went on while no
 * packet was read. The caller holds `ct_lock`. */
static void ct_tcp_fixup(const struct netns *ns, int family)
{
    const struct ct_domain *d = ct_domain_find(ns);
    struct ct_flow *f;

    for (f = d ? d->flows : NULL; f; f = f->next) {
        if (f->dir[0].tuple.proto == IP_PROTO_TCP && f->dir[0].tuple.family == family) {
            spin_lock(&f->lock);
            f->ack = 3;
            spin_unlock(&f->lock);
        }
    }
}

int ct_netns_get(const struct netns *ns, int family)
{
    struct ct_users *fresh = kzalloc(sizeof(*fresh)), **link;

    if (!fresh) {
        return -ENOMEM;
    }
    fresh->ns = ns;
    spin_lock(&ct_lock);
    link = ct_users_slot(ns);
    if (!*link) {
        rcu_assign_pointer(*link, fresh);
        fresh = NULL;
    }
    if ((*link)->users[family]++ == 0) {
        ct_tcp_fixup(ns, family);
        tracking++;
    }
    spin_unlock(&ct_lock);
    kfree(fresh);
    return 0;
}

void ct_netns_put(const struct netns *ns, int family)
{
    struct ct_users **link, *u;

    spin_lock(&ct_lock);
    link = ct_users_slot(ns);
    u = *link;
    if (u && u->users[family] != 0 && --u->users[family] == 0) {
        tracking--;
        if (u->users[NET_HOOK_IPV4] == 0 && u->users[NET_HOOK_IPV6] == 0) {
            *link = u->next;
            call_rcu(&u->rcu, ct_users_free);
        }
    }
    spin_unlock(&ct_lock);
}

/** Whether the packets of `family` in `ns` are tracked: while a user has
 * asked for it (`ct_netns_get`), and while a translated flow lives anywhere,
 * whose packets are translated after the chain that bound it is gone. The
 * caller is in a bracket. */
static int ct_tracks(const struct netns *ns, int family)
{
    const struct ct_users *u;

    if (translated) {
        return 1;
    }
    if (!tracking) {
        return 0;
    }
    for (u = rcu_dereference(struct ct_users, users); u;
         u = rcu_dereference(struct ct_users, u->next)) {
        if (u->ns == ns) {
            return u->users[family] != 0;
        }
    }
    return 0;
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
 * a TCP packet. With no flow a SYN alone opens one, and so does an
 * acknowledgement with none of SYN, FIN and RST: a connection that was open
 * before its namespace was tracked is picked up from its next such segment,
 * as Linux's tcp_new does while nf_conntrack_tcp_loose is 1, its default. A
 * FIN, a reset or a SYN-ACK without a flow makes none. */
static int ct_tcp_valid(const struct ct_flow *f, unsigned dir, const uint8_t *seg)
{
    unsigned flags = seg[13] & (TCP_SYN | TCP_ACK | TCP_FIN | TCP_RST);
    unsigned peer = 1u << (1 - dir);

    if ((flags & TCP_SYN) && (flags & (TCP_FIN | TCP_RST))) {
        return 0;
    }
    if (!f) {
        return flags == TCP_SYN || flags == TCP_ACK;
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
    int rc, reopens = 0, valid = 1;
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
    if (f && p->tuple.proto == IP_PROTO_TCP) {
        spin_lock(&f->lock);
        reopens = ct_tcp_reopens(f, dir, seg);
        valid = ct_tcp_valid(f, dir, seg);
        spin_unlock(&f->lock);
    }
    if (reopens) {
        spin_lock(&ct_lock);
        ct_remove(f);
        spin_unlock(&ct_lock);
        f = NULL;
        *key = NULL;
        dir = 0;
    }
    if (!f && p->tuple.proto == IP_PROTO_TCP) {
        valid = ct_tcp_valid(NULL, 0, seg);
    }
    if (!valid || (!f && ((p->tuple.proto == IP_PROTO_ICMP && p->tuple.icmp_type == 0) ||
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

/** Choose a free TCP or UDP port or echo identifier for the new reply. The
 * search for a source's begins at a random one of the range, as Linux's
 * nf_nat_l4proto_unique_tuple does: two processors that search at once from the
 * same one would take the same, and `ct_confirm` drops the second's packet. */
static int ct_nat_port(const struct netns *ns, struct ct_tuple *tuple, int source,
                       const struct ct_nat_range *range, uint64_t now)
{
    int ports = tuple->proto == IP_PROTO_TCP || tuple->proto == IP_PROTO_UDP;
    uint16_t *port = source || !ports ? &tuple->sport : &tuple->dport;
    unsigned first, span, start, attempt;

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
    start = source || !ports ? krandom_u32() % span : 0;
    for (attempt = 0; attempt < span && attempt <= CT_MAX; attempt++) {
        *port = (uint16_t)(first + (start + attempt) % span);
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
 * entry: five days for an open connection, and five minutes for one picked
 * up in mid-stream until the other end has answered, as Linux keeps an
 * established flow without a reply for nf_conntrack_tcp_timeout_unacknowledged.
 * The caller holds the flow's lock. */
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
        return f->seen_reply ? 432000u : 300u; /* picked up, no answer yet */
    }
    return f->seen_reply ? 60 : 120;
}

/** Index a new connection with the original tuple and the wire reply, and
 * return its original key, or NULL with no room. With `open` it is a TCP
 * connection picked up in mid-stream, whose handshake is taken as done in
 * both directions. A translated packet must have
 * a binding before being sent or delivered. Another processor may have indexed
 * the connection since the packet was classified, from its first packet in
 * either direction: the packet is then one of that flow, and its key is
 * returned, but for a translated one, whose binding the other has taken. */
static struct ct_key *ct_confirm_new(const struct net_pkt *pkt, const struct ct_tuple *tuple,
                                     uint64_t now, int open)
{
    const struct ct_path *ct = pkt->ct;
    unsigned nat = ct ? ct->nat : 0;
    struct ct_flow *f = kzalloc(sizeof(*f));
    struct ct_key *key;
    int added = 0;

    if (!f) {
        return NULL;
    }
    spin_lock_init(&f->lock, "ct_flow");
    f->ns = pkt->ns;
    f->nat = nat;
    f->ack = open ? 3 : 0;
    f->dir[0].tuple = nat ? ct->tuple : *tuple;
    ct_tuple_reverse(&f->dir[1].tuple, tuple);
    f->expires = (uint32_t)now + CT_NEW_TICKS;
    spin_lock(&ct_lock);
    key = ct_find(f->ns, &f->dir[0].tuple, now);
    if (!key && nat) {
        key = ct_find(f->ns, &f->dir[1].tuple, now);
    }
    if (!key) {
        added = ct_insert(f);
        key = added ? &f->dir[0] : NULL;
    } else if (nat) {
        key = NULL;
    }
    spin_unlock(&ct_lock);
    if (!added) {
        kfree(f);
    }
    return key;
}

/** Confirm an accepted datagram at the end of LOCAL_IN or POST_ROUTING, of
 * the family `priv` points at, while its namespace is tracked (`ct_tracks`):
 * with no user the datagram is not read, as Linux registers these hooks with
 * their first user (nf_ct_netns_do_get). With no space the packet goes on and
 * no entry is made. */
static int ct_confirm(void *priv, struct net_pkt *pkt, int point)
{
    struct ct_key *key;
    struct ct_packet p;
    struct ct_flow *f;
    unsigned state, dir, seconds = 30;
    uint64_t now;

    (void)point;
    if (!ct_tracks(pkt->ns, *(const int *)priv)) {
        return NET_ACCEPT;
    }
    now = tick_count();
    state = ct_classify(pkt, &p, &key, now);
    if (state != CT_NEW && state != CT_ESTABLISHED) {
        return NET_ACCEPT;
    }
    if (!key) {
        key =
            ct_confirm_new(pkt, &p.tuple, now,
                           p.tuple.proto == IP_PROTO_TCP && !(pkt->data[p.offset + 13] & TCP_SYN));
    }
    if (!key) {
        return pkt->ct && pkt->ct->nat ? NET_DROP : NET_ACCEPT;
    }
    f = key->flow;
    if (pkt->ct && pkt->ct->marked) {
        f->mark = pkt->ct->mark;
    }
    dir = key == &f->dir[1];
    spin_lock(&f->lock);
    f->seen_reply |= dir;
    if (p.tuple.proto == IP_PROTO_TCP) {
        seconds = ct_tcp_refresh(f, dir, pkt->data + p.offset, p.len);
    } else if (p.tuple.proto == IP_PROTO_UDP && f->seen_reply) {
        seconds = 120;
    }
    f->expires = (uint32_t)now + seconds * TICK_HZ;
    spin_unlock(&f->lock);
    return NET_ACCEPT;
}

void ct_ns_gone(const struct netns *ns)
{
    struct ct_domain *d;
    struct ct_flow *f, *next;

    spin_lock(&ct_lock);
    d = ct_domain_find(ns);
    for (f = d ? d->flows : NULL; f; f = next) {
        next = f->next;
        ct_remove(f);
    }
    spin_unlock(&ct_lock);
}

void ct_rows_free(struct ct_rows *rows)
{
    while (rows) {
        struct ct_rows *next = rows->next;

        kfree(rows);
        rows = next;
    }
}

/** Copy the flow `f` into `*out` at the tick `now`. */
static void ct_row_fill(struct ct_row *out, const struct ct_flow *f, uint64_t now)
{
    out->tuple[0] = f->dir[0].tuple;
    out->tuple[1] = f->dir[1].tuple;
    out->id = f->id;
    out->mark = f->mark;
    out->status = IPS_CONFIRMED | (f->seen_reply ? IPS_SEEN_REPLY : 0) |
                  (f->nat & CT_NAT_SRC ? IPS_SRC_NAT : 0) | (f->nat & CT_NAT_DST ? IPS_DST_NAT : 0);
    if (f->seen_reply && (f->ack == 3 || f->dir[0].tuple.proto == IP_PROTO_UDP)) {
        out->status |= IPS_ASSURED;
    }
    out->seconds = (f->expires - (uint32_t)now + TICK_HZ - 1) / TICK_HZ;
}

int ct_snapshot(const struct netns *ns, int family, struct ct_rows **rows)
{
    struct ct_rows **link = rows, *part = NULL;
    struct ct_domain *d;
    struct ct_flow *f;
    uint32_t lock = net_lock();
    uint64_t now = tick_count();
    int rc = 0;

    *rows = NULL;
    d = ct_domain_find(ns);
    for (f = d ? d->flows : NULL; f; f = f->next) {
        if (ct_ended(f, now) || (family != -1 && f->dir[0].tuple.family != family)) {
            continue;
        }
        if (!part || part->count == CT_ROWS) {
            part = kmalloc(sizeof(*part));
            if (!part) {
                rc = -ENOMEM;
                break;
            }
            part->next = NULL;
            part->count = 0;
            *link = part;
            link = &part->next;
        }
        ct_row_fill(&part->row[part->count++], f, now);
    }
    net_unlock(lock);
    if (rc) {
        ct_rows_free(*rows);
        *rows = NULL;
    }
    return rc;
}

int ct_delete(const struct netns *ns, const struct ct_tuple *tuple, const uint32_t *id)
{
    struct ct_key *key = ct_find(ns, tuple, tick_count());

    if (!key || (id && *id != key->flow->id)) {
        return -ENOENT;
    }
    spin_lock(&ct_lock);
    ct_remove(key->flow);
    spin_unlock(&ct_lock);
    return 0;
}

void ct_start(void)
{
    static int ipv4 = NET_HOOK_IPV4, ipv6 = NET_HOOK_IPV6;
    static struct net_hook_ops ops[] = {
        {ct_confirm, &ipv4, NET_HOOK_IPV4, NET_HOOK_LOCAL_IN, 0x7fffffff, NULL},
        {ct_confirm, &ipv4, NET_HOOK_IPV4, NET_HOOK_POST_ROUTING, 0x7fffffff, NULL},
        {ct_confirm, &ipv6, NET_HOOK_IPV6, NET_HOOK_LOCAL_IN, 0x7fffffff, NULL},
        {ct_confirm, &ipv6, NET_HOOK_IPV6, NET_HOOK_POST_ROUTING, 0x7fffffff, NULL}};
    unsigned i;

    salt = krandom_u32();
    for (i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        (void)net_hook_register(&ops[i]);
    }
}
