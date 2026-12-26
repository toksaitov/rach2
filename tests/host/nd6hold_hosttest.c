/*
 * nd6hold_hosttest.c: a datagram past the path MTU sent to a neighbour whose
 * station address is not yet known, held by nd6.c and fragmented by frag6.c.
 *
 * host-deps: rach2/sys/network/ip6/frag6.c rach2/sys/network/ip6/addr6.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: rach2/sys/lib/ksha256.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/svctimer_host.c
 * host-deps: tests/host/compat/ip_tx_none.c tests/host/compat/net_beside_none.c
 * host-deps: tests/host/compat/net_config_none.c
 * host-deps: tests/host/compat/current_none.c
 *
 * The neighbour cache holds the datagrams to a hop while it solicits the
 * hop's address. A datagram of 6000 bytes leaves a card of MTU 1500 as five
 * fragments; held one fragment to a slot, a few such datagrams would put
 * the fragments of the first out of the queue, and it would never be put
 * back together at the far end, while the sender was told it was sent. A
 * program that opens many connections to a host that is not there must hear
 * of each, so each has its own slot too. A guest cannot show
 * this: QEMU's user network answers a solicitation before a second fragment
 * is sent. Nor can it lower a card's MTU while a datagram is held, as a
 * virtio device bound again with a smaller limit does. So nd6.c is
 * compiled whole with the layers around it replaced by recorders, the hop's
 * answer is given by hand, and the frames the card is handed are put back
 * together here.
 */
#include "network/ip6/nd6.c"
#include "network/ip6/frag6.h"
#include "compat/svctimer_host.h"

extern int printf(const char *format, ...);
extern int memcmp(const void *a, const void *b, unsigned long n);

volatile uint64_t kernel_ticks;

static int failures;

#define CHECK(condition, detail)                              \
    do {                                                      \
        if (!(condition)) {                                   \
            printf("nd6hold_hosttest: failed: %s\n", detail); \
            failures++;                                       \
        }                                                     \
    } while (0)

/* The one card, of MTU 1500 and index 1. */
static struct netdev card;

/* The frames the card was handed, the longest of them and the
 * solicitations sent; the payload of the datagram the fragments make up,
 * put back together by offset, the bytes they carried, whether every
 * fragment had the first's identification and whether one came without M;
 * and the address-unreachable errors, with the last byte of each datagram
 * they answer, summed. */
static unsigned frames, longest, solicits, unreachables;
static uint8_t whole[65536];
static uint32_t whole_bytes, whole_id;
static int ids_agree, saw_last;
static uint32_t unreach_sum;

/** Read the big-endian 16-bit field at `p`. */
uint16_t read16be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

/** Read the big-endian 32-bit field at `p`. */
uint32_t read32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/** Store `v` big-endian at `p`. */
void write16be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/** Store `v` big-endian at `p`. */
void write32be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/** Record an IPv6 frame: a fragment's payload goes into `whole` at its
 * offset. */
int ethernet_tx(struct netdev *out, const uint8_t *dst_mac, uint16_t ethertype,
                const uint8_t *payload, uint16_t plen)
{
    (void)out;
    (void)dst_mac;
    frames++;
    if (plen > longest) {
        longest = plen;
    }
    if (ethertype == ETH_TYPE_IPV6 && plen > IP6_HDR_SIZE + IP6_FRAG_HDR_SIZE &&
        payload[6] == IP6_NH_FRAGMENT) {
        const uint8_t *fh = payload + IP6_HDR_SIZE;
        uint32_t off = read16be(fh + 2) & ~7u;
        uint32_t n = plen - IP6_HDR_SIZE - IP6_FRAG_HDR_SIZE;

        if (whole_bytes == 0) {
            whole_id = read32be(fh + 4);
            ids_agree = 1;
        }
        ids_agree &= read32be(fh + 4) == whole_id;
        saw_last |= !(read16be(fh + 2) & IP6_FRAG_MORE);
        if (off + n <= sizeof(whole)) {
            k_memcpy(whole + off, fh + IP6_FRAG_HDR_SIZE, n);
        }
        whole_bytes += n;
    }
    return NETDEV_TX_OK;
}

/** Give a unicast datagram to the neighbour cache, as ip6.c does. */
int ip6_emit(struct netdev *out, const uint8_t *via, const uint8_t *buf, uint32_t len, uint32_t mtu)
{
    return nd6_output(out, via, buf, (uint16_t)len, mtu);
}

/** Write the fixed header, as ip6.c does. */
void ip6_header(uint8_t *buf, const uint8_t *src, const uint8_t *dst, uint8_t nh, uint16_t plen,
                uint8_t hlim)
{
    buf[0] = 0x60;
    buf[1] = buf[2] = buf[3] = 0;
    write16be(buf + 4, plen);
    buf[6] = nh;
    buf[7] = hlim;
    k_memcpy(buf + 8, src, IP6_ADDR_LEN);
    k_memcpy(buf + 24, dst, IP6_ADDR_LEN);
}

/** Set the traffic class, as ip6.c does. */
void ip6_set_class(uint8_t *buf, uint8_t tclass)
{
    buf[0] = (uint8_t)(0x60 | (tclass >> 4));
    buf[1] = (uint8_t)(((tclass & 0x0f) << 4) | (buf[1] & 0x0f));
}

/** Count a solicitation, the only message the rows send. */
int icmp6_send_opts(const uint8_t *src, const uint8_t *dst, int ifindex, uint8_t *msg, uint16_t len,
                    uint8_t hlim, int opts)
{
    (void)src;
    (void)dst;
    (void)ifindex;
    (void)len;
    (void)hlim;
    (void)opts;
    solicits += msg[0] == ND6_NEIGHBOR_SOLICIT;
    return 0;
}

/* The hop by which the error about a datagram whose last byte is 1 leaves,
 * as one about a datagram forwarded goes to its source; none when NULL. */
static const uint8_t *answer_via;

/** Count an address unreachable for a held datagram, and send the error
 * about the one `answer_via` names to that hop. */
void icmp6_unreach_hop(const struct netdev *out, const uint8_t *dgram, uint16_t len)
{
    uint8_t error[48];

    CHECK(out == &card, "the error names the card the datagram was to leave by");
    unreachables++;
    unreach_sum += dgram[len - 1];
    if (answer_via && dgram[len - 1] == 1) {
        k_memset(error, 0, sizeof(error));
        ip6_header(error, dgram + 24, answer_via, IP6_NH_ICMP6, 8, 64);
        error[IP6_HDR_SIZE] = ICMP6_DST_UNREACH;
        ip6_emit(&card, answer_via, error, sizeof(error), 1500);
    }
}

/** No row receives a fragment, which alone sends an error. */
void icmp6_error(struct netdev *nd, const uint8_t *dgram, uint16_t len, uint8_t type, uint8_t code,
                 uint32_t param)
{
    (void)nd;
    (void)dgram;
    (void)len;
    (void)type;
    (void)code;
    (void)param;
}

/** No row reassembles. */
void ip6_walk(struct netdev *nd, const uint8_t *dg, uint32_t len, uint32_t off, uint8_t nh,
              uint32_t nhoff, int reassembled)
{
    (void)nd;
    (void)dg;
    (void)len;
    (void)off;
    (void)nh;
    (void)nhoff;
    (void)reassembled;
}

/** The card holds every source a datagram names. */
int netdev_holds6(struct netdev *nd, const uint8_t *addr)
{
    (void)nd;
    (void)addr;
    return 1;
}

/** Any source serves a solicitation sent again; the first uses the held
 * datagram's. */
int ip6_source(const struct netdev *out, const uint8_t *dst, uint8_t *src)
{
    (void)out;
    k_memcpy(src, dst, IP6_ADDR_LEN);
    return 0;
}

/* What follows answers the calls of the parts of nd6.c no row reaches. */

void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
}

void krandom_bytes(void *buf, uint32_t n)
{
    k_memset(buf, 0x5a, n);
}

uint32_t krandom_u32(void)
{
    return 0x12345678u;
}

void mld6_pass(void)
{}

uint32_t net_lock(void)
{
    return 0;
}

void net_unlock(uint32_t flags)
{
    (void)flags;
}

int netconf_add_address6(struct netdev *nd, const uint8_t *addr, int prefix, int flags,
                         uint32_t valid, uint32_t preferred)
{
    (void)nd;
    (void)addr;
    (void)prefix;
    (void)flags;
    (void)valid;
    (void)preferred;
    return -1;
}

/** Model insertion of a SLAAC address with the same fixture as a manual one. */
int netconf_insert_address6(struct netdev *nd, const uint8_t *addr, int prefix, int flags,
                            uint32_t valid, uint32_t preferred)
{
    return netconf_add_address6(nd, addr, prefix, flags, valid, preferred);
}

int netconf_del_address6(struct netdev *nd, const uint8_t *addr)
{
    (void)nd;
    (void)addr;
    return -1;
}

/** An interface has room for any address. */
int netconf_room6(struct netdev *nd)
{
    (void)nd;
    return 0;
}

int netconf_set_up(struct netdev *nd, int up)
{
    (void)nd;
    (void)up;
    return 0;
}

struct netdev_addr6 *netdev_addr6_of(struct netdev *nd, const uint8_t *addr)
{
    (void)nd;
    (void)addr;
    return 0;
}

struct netdev *netdev_at(int n)
{
    return n == 0 ? &card : 0;
}

/** The model's interface of index `index`, of its only namespace. */
struct netdev *netdev_seen_by_index(int index)
{
    return netdev_by_index(index);
}

/** The model has only the first network namespace, NULL. */
const struct netns *net_ns_here(void)
{
    return 0;
}

/** The model has no `lo`. */
struct netdev *netif_lo_of(const struct netns *ns)
{
    (void)ns;
    return 0;
}

int netdev_count(void)
{
    return 1;
}

int netdev_join6(struct netdev *nd, const uint8_t *group)
{
    (void)nd;
    (void)group;
    return 0;
}

void netdev_leave6(struct netdev *nd, const uint8_t *group)
{
    (void)nd;
    (void)group;
}

int netdev_listed(void)
{
    return 1;
}

int netdev_member6(const struct netdev *nd, const uint8_t *group)
{
    (void)nd;
    (void)group;
    return 0;
}

int netdev_running(const struct netdev *nd)
{
    (void)nd;
    return 1;
}

void netlink_nd_useropt(const struct netdev *nd, const uint8_t *src, const uint8_t *opt,
                        uint32_t len)
{
    (void)nd;
    (void)src;
    (void)opt;
    (void)len;
}

int route6_at(int n, struct route6_row *out)
{
    (void)n;
    (void)out;
    return -1;
}

/** `route6_at`: the model has only the first namespace. */
int route6_at_in(const struct netns *ns, int n, struct route6_row *out)
{
    (void)ns;
    return route6_at(n, out);
}

/** No peer address completes duplicate detection in this fixture. */
void route6_address_ready(struct netdev *nd, const struct netdev_addr6 *a)
{
    (void)nd;
    (void)a;
}

/** This fixture never restores an address on a link coming up. */
void route6_address_update(struct netdev *nd, const struct netdev_addr6 *old,
                           const struct netdev_addr6 *a)
{
    (void)nd;
    (void)old;
    (void)a;
}

void route6_forget(struct netdev *nd, int proto)
{
    (void)nd;
    (void)proto;
}

void route6_learn(struct netdev *nd, const uint8_t *dst, int plen, const uint8_t *gw,
                  uint32_t metric, uint32_t lifetime)
{
    (void)nd;
    (void)dst;
    (void)plen;
    (void)gw;
    (void)metric;
    (void)lifetime;
}

void route6_ra_metric(struct netdev *nd, uint32_t metric)
{
    (void)nd;
    (void)metric;
}

void route6_pass(void)
{}

uint64_t tick_count(void)
{
    return kernel_ticks;
}

uint64_t tick_div(uint64_t n, uint32_t d, uint32_t *rem)
{
    if (rem) {
        *rem = (uint32_t)(n % d);
    }
    return n / d;
}

/** Forget what the last row recorded. */
static void reset_record(void)
{
    frames = longest = solicits = unreachables = 0;
    unreach_sum = 0;
    k_memset(whole, 0, sizeof(whole));
    whole_bytes = whole_id = 0;
    ids_agree = saw_last = 0;
}

/**
 * Send 6000 bytes of UDP from `src` to the cold neighbour `hop` and check
 * that nothing leaves but one solicitation; answer it, and check that the
 * five fragments then leave and make up the whole payload, once.
 */
static void cold_send_row(void)
{
    static const uint8_t src[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0f};
    static const uint8_t hop[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02};
    static const uint8_t mac[6] = {0x52, 0x55, 0x0a, 0x00, 0x02, 0x02};
    static uint8_t payload[6000];
    uint32_t i;
    int r;

    for (i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)(i * 13u + i / 253u);
    }
    reset_record();
    r = frag6_output(&card, hop, src, hop, IP6_NH_UDP, payload, (uint16_t)sizeof(payload), 64, 0,
                     card.mtu);
    CHECK(r == 0, "a send of 6000 bytes to a cold neighbour is taken");
    CHECK(frames == 0 && solicits == 1, "and only a solicitation leaves");
    learn(&card, hop, mac, -1);
    CHECK(frames == 5, "the answer sends it in five fragments");
    CHECK(whole_bytes == sizeof(payload) && ids_agree && saw_last &&
              memcmp(whole, payload, sizeof(payload)) == 0,
          "which carry the whole datagram under one identification, the last without M");
    learn(&card, hop, mac, -1);
    CHECK(frames == 5, "and only once");

    reset_record();
    r = frag6_output(&card, hop, src, hop, IP6_NH_UDP, payload, (uint16_t)sizeof(payload), 64, 0,
                     card.mtu);
    CHECK(r == 0 && frames == 5 && whole_bytes == sizeof(payload) && solicits == 0,
          "a send to the neighbour now known fragments at once");
}

/**
 * Send 6000 bytes to a second cold neighbour that never answers, and check
 * that after three solicitations the one held datagram is answered with one
 * address unreachable, and its memory freed.
 */
static void failed_row(void)
{
    static const uint8_t src[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0f};
    static const uint8_t hop[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x03};
    static uint8_t payload[6000];
    int i;

    reset_record();
    frag6_output(&card, hop, src, hop, IP6_NH_UDP, payload, (uint16_t)sizeof(payload), 64, 0,
                 card.mtu);
    for (i = 0; i < 8; i++) {
        kernel_ticks += TICK_HZ;
        (void)svc_timers_pass();
    }
    CHECK(frames == 0 && unreachables == 1,
          "a neighbour that never answers gets the held datagram one address unreachable");
}

/**
 * Send 40 datagrams to a third cold neighbour that never answers, as a
 * browser that opens its connections to a dead address does: one
 * solicitation at a time goes for all of them, three in all, and each
 * datagram is answered with an address unreachable of its own. The next
 * datagram asks again, and leaves at the answer.
 */
static void failed_many_row(void)
{
    static const uint8_t src[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0f};
    static const uint8_t hop[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x13};
    static const uint8_t mac[6] = {0x52, 0x55, 0x0a, 0x00, 0x02, 0x13};
    uint8_t dgram[60];
    unsigned i;

    reset_record();
    k_memset(dgram, 0, sizeof(dgram));
    ip6_header(dgram, src, hop, IP6_NH_TCP, 20, 64);
    for (i = 1; i <= 40; i++) {
        dgram[59] = (uint8_t)i;
        ip6_emit(&card, hop, dgram, sizeof(dgram), 1500);
    }
    CHECK(solicits == 1 && frames == 0, "40 datagrams to one cold neighbour ask once");
    for (i = 0; i < 8; i++) {
        kernel_ticks += TICK_HZ;
        (void)svc_timers_pass();
    }
    CHECK(solicits == 3 && unreachables == 40 && unreach_sum == 40 * 41 / 2,
          "and when it never answers each gets its own address unreachable");
    ip6_emit(&card, hop, dgram, sizeof(dgram), 1500);
    CHECK(solicits == 4 && frames == 0, "the next datagram asks again");
    learn(&card, hop, mac, -1);
    CHECK(frames == 1 && unreachables == 40, "and leaves at the answer");
}

/**
 * Hold datagrams for cold neighbours while the card's MTU falls from 1500
 * to 1300, as a virtio device bound again with a smaller limit lowers it:
 * one of 1400 bytes that `ip6_tx` would send whole, and one of 6000 bytes
 * held whole to be cut at 1500, each leave in fragments of 1300 bytes at
 * most when the answer comes, as Linux's ip6_finish_output cuts to the MTU
 * as it is then, and carry the whole payload; one that may not be cut, as a
 * raw datagram with its own header may not, is dropped and counted in
 * FragFails, and no frame past the MTU reaches the card.
 */
static void mtu_falls_row(void)
{
    static const uint8_t src[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0f};
    static const uint8_t mac[6] = {0x52, 0x55, 0x0a, 0x00, 0x02, 0x04};
    static uint8_t payload[6000], dgram[1400];
    uint8_t hop[16];
    uint32_t i, fails;

    for (i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)(i * 11u + i / 241u);
    }
    k_memcpy(hop, src, sizeof(hop));
    ip6_header(dgram, src, hop, IP6_NH_UDP, (uint16_t)(sizeof(dgram) - IP6_HDR_SIZE), 64);
    k_memcpy(dgram + IP6_HDR_SIZE, payload, sizeof(dgram) - IP6_HDR_SIZE);

    hop[15] = 0x04;
    k_memcpy(dgram + 24, hop, sizeof(hop));
    reset_record();
    CHECK(ip6_emit(&card, hop, dgram, sizeof(dgram), 1500) == 0 && frames == 0 && solicits == 1,
          "a datagram of 1400 bytes to a cold neighbour is held");
    card.mtu = 1300;
    learn(&card, hop, mac, -1);
    CHECK(frames == 2 && longest <= 1300, "after the MTU falls to 1300 it leaves in two fragments");
    CHECK(whole_bytes == sizeof(dgram) - IP6_HDR_SIZE && ids_agree && saw_last &&
              memcmp(whole, payload, sizeof(dgram) - IP6_HDR_SIZE) == 0,
          "which carry the whole payload under one identification, the last without M");

    card.mtu = 1500;
    hop[15] = 0x05;
    reset_record();
    CHECK(frag6_output(&card, hop, src, hop, IP6_NH_UDP, payload, (uint16_t)sizeof(payload), 64, 0,
                       card.mtu) == 0 &&
              frames == 0,
          "a datagram of 6000 bytes to a cold neighbour is held whole");
    card.mtu = 1300;
    learn(&card, hop, mac, -1);
    CHECK(frames == 5 && longest <= 1300,
          "after the MTU falls to 1300 it leaves in five fragments of 1300 bytes at most");
    CHECK(whole_bytes == sizeof(payload) && ids_agree && saw_last &&
              memcmp(whole, payload, sizeof(payload)) == 0,
          "which carry the whole payload");

    card.mtu = 1500;
    hop[15] = 0x06;
    k_memcpy(dgram + 24, hop, sizeof(hop));
    reset_record();
    fails = net_mib6.ip6_frag_fails;
    CHECK(ip6_emit(&card, hop, dgram, sizeof(dgram), 0) == 0 && frames == 0,
          "a datagram of 1400 bytes that may not be cut is held");
    card.mtu = 1300;
    learn(&card, hop, mac, -1);
    CHECK(frames == 0 && net_mib6.ip6_frag_fails == fails + 1,
          "after the MTU falls to 1300 it is dropped and counted in FragFails");
    card.mtu = 1500;
}

/**
 * Two datagrams whose last fragments never come, five seconds apart: each is
 * given up 60 seconds after its first fragment, as RFC 8200, 4.5 says, by the
 * timer the first of them starts, which runs no more after the second.
 */
static void reassembly_row(void)
{
    static uint8_t dg[IP6_HDR_SIZE + IP6_FRAG_HDR_SIZE + 64];
    uint32_t was = net_mib6.ip6_reasm_timeout;

    (void)svc_timers_pass();
    ip6_header(dg, dg + 8, dg + 24, IP6_NH_FRAGMENT, IP6_FRAG_HDR_SIZE + 64, 64);
    dg[IP6_HDR_SIZE] = IP6_NH_UDP;
    write16be(dg + IP6_HDR_SIZE + 2, IP6_FRAG_MORE);
    write32be(dg + IP6_HDR_SIZE + 4, 1);
    frag6_input(&card, dg, sizeof(dg), IP6_HDR_SIZE, 6);
    kernel_ticks += 5 * TICK_HZ;
    write32be(dg + IP6_HDR_SIZE + 4, 2);
    frag6_input(&card, dg, sizeof(dg), IP6_HDR_SIZE, 6);
    kernel_ticks += 55 * TICK_HZ - 1;
    CHECK(svc_timers_pass() == 0 && net_mib6.ip6_reasm_timeout == was, "no reassembly ends early");
    kernel_ticks++;
    CHECK(svc_timers_pass() == 1 && net_mib6.ip6_reasm_timeout == was + 1,
          "the first is given up after 60 seconds");
    kernel_ticks += 5 * TICK_HZ;
    CHECK(svc_timers_pass() == 1 && net_mib6.ip6_reasm_timeout == was + 2, "then the second");
    kernel_ticks += 120 * TICK_HZ;
    CHECK(svc_timers_pass() == 0, "and no timer is left");
}

/**
 * With 31 of the 32 entries permanent, hold a datagram forwarded and then
 * one of this machine's, a SYN, for the hop of the last entry, which never
 * answers. The error about the first needs a neighbour of its own, which
 * finds no entry it may take: the failed one is not given up while its
 * datagrams are answered, as Linux keeps a neighbour that neigh_invalidate
 * reports through, so the SYN gets its address unreachable too.
 */
static void failed_full_row(void)
{
    static const uint8_t src[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0f};
    static const uint8_t hop[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x21};
    static const uint8_t other[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x22};
    static const uint8_t mac[6] = {0x52, 0x55, 0x0a, 0x00, 0x02, 0x30};
    uint8_t dgram[60], perm[16];
    struct nd6_entry *e;
    unsigned i;

    k_memcpy(perm, src, sizeof(perm));
    perm[14] = 1;
    for (i = 0; i < ND6_CACHE_SIZE - 1; i++) {
        perm[15] = (uint8_t)i;
        CHECK(nd6_set(&card, perm, mac, 1) == 0, "a permanent neighbour is set");
    }
    reset_record();
    k_memset(dgram, 0, sizeof(dgram));
    ip6_header(dgram, src, hop, IP6_NH_TCP, 20, 64);
    for (i = 1; i <= 2; i++) {
        dgram[59] = (uint8_t)i;
        CHECK(ip6_emit(&card, hop, dgram, sizeof(dgram), 1500) == 0,
              "a datagram to the last entry's cold hop is held");
    }
    answer_via = other;
    for (i = 0; i < 8; i++) {
        kernel_ticks += TICK_HZ;
        (void)svc_timers_pass();
    }
    answer_via = 0;
    e = find(&card, hop);
    CHECK(unreachables == 2 && unreach_sum == 3 && e && e->state == ND6_FAILED,
          "both get an address unreachable, though the first one's error needed a neighbour");
    perm[14] = 1;
    for (i = 0; i < ND6_CACHE_SIZE - 1; i++) {
        perm[15] = (uint8_t)i;
        nd6_forget(&card, perm);
    }
}

int main(void)
{
    card.index = 1;
    card.mtu = 1500;
    card.up = 1;
    kernel_ticks = 1000;
    cold_send_row();
    failed_row();
    failed_many_row();
    mtu_falls_row();
    failed_full_row();
    reassembly_row();
    if (failures == 0) {
        printf("nd6hold_hosttest: PASS\n");
    }
    return failures != 0;
}
