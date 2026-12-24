/*
 * conntrack_hosttest.c: when the table of connections gives back the flows
 * that have ended: by its timer, which runs while there is a flow, and at
 * once, but not at every packet, when the table is full; and what two packets
 * that meet in it get.
 *
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/svctimer_host.c
 * host-deps: tests/host/compat/net_beside_none.c tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/kirq_none.c
 * host-deps: rach2/sys/tick.c rach2/sys/network/ip6/addr6.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 */
#include "../../rach2/sys/network/conntrack/conntrack.c"
#include "compat/svctimer_host.h"

extern int printf(const char *format, ...);

volatile uint64_t kernel_ticks = 1000;
static int failures;

#define CHECK(x, what)                                        \
    do {                                                      \
        if (!(x)) {                                           \
            printf("conntrack_hosttest: FAILED: %s\n", what); \
            failures++;                                       \
        }                                                     \
    } while (0)

/** The model's lock is not taken: the test is one thread. */
uint32_t net_lock(void)
{
    return 0;
}

/** The other half of net_lock. */
void net_unlock(uint32_t flags)
{
    (void)flags;
}

/** The count the test moves. */
uint64_t tick_count(void)
{
    return kernel_ticks;
}

/** A fixed salt, so that every run fills the same buckets. */
uint32_t krandom_u32(void)
{
    return 0x9e3779b9u;
}

/** Read a 32-bit number in network order. */
uint32_t read32be(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/** No datagram is read here: the flows are entered by their tuples. */
int ct_packet_header(struct ct_packet *out, const uint8_t *data, uint32_t len, int quote)
{
    (void)out;
    (void)data;
    (void)len;
    (void)quote;
    return -EINVAL;
}

/** As ct_packet_header. */
int ct_packet_tuple(struct ct_packet *p, const uint8_t *data, int quote)
{
    (void)p;
    (void)data;
    (void)quote;
    return -EINVAL;
}

/** As ct_packet_header. */
int ct_packet_valid(const struct ct_packet *p, const uint8_t *data)
{
    (void)p;
    (void)data;
    return 0;
}

/** Swap the two ends, all that a UDP flow's reply differs in. */
void ct_tuple_reverse(struct ct_tuple *reply, const struct ct_tuple *tuple)
{
    struct ct_tuple t = *tuple;

    k_memcpy(t.src, tuple->dst, 16);
    k_memcpy(t.dst, tuple->src, 16);
    t.sport = tuple->dport;
    t.dport = tuple->sport;
    *reply = t;
}

/** No translation is made here. */
int nat_rewrite(struct net_pkt *pkt, const struct ct_packet *from, const struct ct_tuple *to)
{
    (void)pkt;
    (void)from;
    (void)to;
    return -EINVAL;
}

/** As nat_rewrite. */
int nat_error(struct net_pkt *pkt, const struct ct_packet *outer, const struct ct_tuple *tuple,
              int source)
{
    (void)pkt;
    (void)outer;
    (void)tuple;
    (void)source;
    return -EINVAL;
}

/** The hooks are not run here. */
int net_hook_register(struct net_hook_ops *ops)
{
    (void)ops;
    return 0;
}

/* Two namespaces, of which the table reads only the addresses. */
static char spaces[2];
#define SPACE(n) ((const struct netns *)(const void *)&spaces[n])

/** Make `t` the tuple of UDP flow `n`, from port `n` to 53. */
static void flow_tuple(struct ct_tuple *t, unsigned n)
{
    k_memset(t, 0, sizeof(*t));
    t->family = NET_HOOK_IPV4;
    t->proto = IP_PROTO_UDP;
    t->src[0] = 10;
    t->dst[0] = 11;
    t->sport = (uint16_t)n;
    t->dport = 53;
}

/** Enter UDP flow `n` of namespace `space`, which ends at the tick `end`, or
 * return 0 when the table has no room. */
static int enter(int space, unsigned n, uint64_t end)
{
    struct ct_flow *f = kzalloc(sizeof(*f));
    int added;

    flow_tuple(&f->dir[0].tuple, n);
    ct_tuple_reverse(&f->dir[1].tuple, &f->dir[0].tuple);
    f->ns = SPACE(space);
    f->expires = (uint32_t)end;
    spin_lock(&ct_lock);
    added = ct_insert(f);
    spin_unlock(&ct_lock);
    if (!added) {
        kfree(f);
    }
    return added;
}

/** Run the timers for `ticks` ticks, and return how many ran. */
static int run_for(unsigned ticks)
{
    int n = 0;

    while (ticks-- != 0) {
        kernel_ticks++;
        n += svc_timers_pass();
    }
    return n;
}

/** The timer starts with the first flow, looks at the whole table in four
 * seconds, keeps the flows that live and stops with the last. */
static void swept(void)
{
    unsigned i;

    CHECK(svc_timer_left(&sweeper) == -1, "no timer runs for an empty table");
    for (i = 0; i < 500; i++) {
        (void)enter(0, i, i % 2 != 0 ? kernel_ticks + 10 : kernel_ticks + 20 * TICK_HZ);
    }
    CHECK(count == 500 && svc_timer_left(&sweeper) == TICK_HZ, "the first flow starts the timer");
    CHECK(run_for(4 * TICK_HZ) == 4, "the timer runs once a second");
    CHECK(count == 250, "the ended flows are gone after four seconds, and no other");
    (void)run_for(21 * TICK_HZ);
    CHECK(count == 0 && domains == NULL, "the rest goes when it has ended");
    CHECK(svc_timer_left(&sweeper) == -1 && run_for(4 * TICK_HZ) == 0,
          "the timer stops with the last flow");
    (void)enter(0, 1, kernel_ticks + 10);
    CHECK(svc_timer_left(&sweeper) == TICK_HZ, "the next flow starts it again");
    ct_ns_gone(SPACE(0));
    CHECK(count == 0 && run_for(TICK_HZ) == 1 && svc_timer_left(&sweeper) == -1,
          "a namespace that goes takes its flows, and the timer finds none");
}

/** A full namespace has room as soon as its flows have ended, but the table is
 * swept for it at most once in CT_SWEEP_ALL ticks. */
static void full(void)
{
    uint64_t end = kernel_ticks + 100;
    unsigned i;

    for (i = 0; i < CT_NS_MAX; i++) {
        (void)enter(0, i, end + (i == 0 ? 10 : 0));
    }
    CHECK(count == CT_NS_MAX && !enter(0, i, end), "a full namespace takes no flow");
    CHECK(enter(1, 0, end + 1000), "another namespace still does");
    kernel_ticks = end;
    CHECK(enter(0, i, end + 1000) && count == 3, "the ended flows make room at once");
    ct_ns_gone(SPACE(0));
    for (i = 0; i < CT_NS_MAX; i++) {
        (void)enter(0, i, end + 1);
    }
    kernel_ticks = end + CT_SWEEP_ALL - 1;
    CHECK(!enter(0, i, end + 1000), "a second sweep waits");
    kernel_ticks++;
    CHECK(enter(0, i, end + 1000) && count == 2, "and is made when its time has come");
    ct_ns_gone(SPACE(0));
    ct_ns_gone(SPACE(1));
    CHECK(count == 0 && domains == NULL, "nothing is left");
}

/** Packets on two processors classify one new connection before either has
 * entered it. The second to enter it finds the flow of the first, and so does
 * an answer; a translated one, whose binding the first has taken, gets none. */
static void met(void)
{
    struct net_pkt pkt;
    struct ct_path path;
    struct ct_tuple there, back;
    struct ct_key *key;

    k_memset(&pkt, 0, sizeof(pkt));
    k_memset(&path, 0, sizeof(path));
    pkt.ns = SPACE(0);
    flow_tuple(&there, 1);
    ct_tuple_reverse(&back, &there);
    key = ct_confirm_new(&pkt, &there, kernel_ticks);
    CHECK(key && count == 1 && key == &key->flow->dir[0], "the first packet enters its flow");
    CHECK(ct_confirm_new(&pkt, &there, kernel_ticks) == key && count == 1,
          "the second, classified before that, finds it");
    CHECK(key && ct_confirm_new(&pkt, &back, kernel_ticks) == &key->flow->dir[1] && count == 1,
          "and an answer finds its other direction");
    path.tuple = there;
    path.nat = CT_NAT_SRC;
    pkt.ct = &path;
    CHECK(!ct_confirm_new(&pkt, &there, kernel_ticks) && count == 1 && translated == 0,
          "a translated packet that chose what another took is refused");
    ct_ns_gone(SPACE(0));
    CHECK(count == 0 && domains == NULL, "and leaves nothing");
}

/** The search for a translated source port begins at a random one of the range,
 * the last with this test's random number, and goes on from the range's first
 * past a port that is taken. */
static void port_chosen(void)
{
    struct ct_nat_range range = {NULL, 2000, 2009, 1};
    struct net_pkt pkt;
    struct ct_tuple t;

    k_memset(&pkt, 0, sizeof(pkt));
    pkt.ns = SPACE(0);
    flow_tuple(&t, 1);
    CHECK(ct_nat_port(pkt.ns, &t, 1, &range, kernel_ticks) == 0 && t.sport == 2009,
          "the search begins at a random port");
    (void)ct_confirm_new(&pkt, &t, kernel_ticks);
    flow_tuple(&t, 1);
    CHECK(ct_nat_port(pkt.ns, &t, 1, &range, kernel_ticks) == 0 && t.sport == 2000,
          "and passes one that is taken");
    ct_ns_gone(SPACE(0));
}

/** Run the rows. */
int main(void)
{
    ct_start();
    swept();
    full();
    met();
    port_chosen();
    printf("conntrack_hosttest: %s\n", failures ? "FAILED" : "PASS");
    return failures != 0;
}
