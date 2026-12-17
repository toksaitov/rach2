/*
 * ip6link_hosttest.c: the card that an IPv6 datagram of this machine's to
 * itself is about (IP6_TXF_LINK), carried round the loopback backlog from
 * ip6_tx_opts to the protocol ip6_loop_rx gives the datagram to.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: rach2/sys/network/socket/address.c rach2/sys/network/ip6/addr6.c
 * host-deps: tests/host/compat/kheap_host.c
 *
 * When the search for a next hop fails, the address unreachable about a
 * datagram this machine sent goes from its own address to itself round the
 * loopback backlog (icmp6_unreach_hop). A global source names no card, and
 * the card the datagram was to leave by may be another than the one that
 * holds the source, so the error names that card: ip6_tx_opts puts it on
 * the backlog with the card's index, and ip6_loop_rx sets ip6_rx_link to
 * it while the error is delivered, so that icmp6.c gives a link-local peer
 * the error quotes that card's scope. icmp6_hop_hosttest.c tests icmp6.c's
 * part with this layer replaced.
 *
 * ip6.c is included, with the layers round it replaced by recorders: the
 * backlog, the routes, the cards and the protocols.
 */

extern int printf(const char *fmt, ...);

#include "../../rach2/sys/network/ip6/ip6.c"

int ip_rx_ifindex;
int ip_rx_to_host;

static int failures;

#define CHECK(condition, detail)                              \
    do {                                                      \
        if (!(condition)) {                                   \
            printf("ip6link_hosttest: failed: %s\n", detail); \
            failures++;                                       \
        }                                                     \
    } while (0)

/* This machine's global address, which its first card holds, and a second
 * card, by which a datagram from that address may leave. */
static const uint8_t self[16] = {0xfd, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};

static struct netdev card = {.name = "eth1", .index = 3, .up = 1};
static struct netdev card2 = {.name = "eth2", .index = 4, .up = 1};
static struct netdev lo = {.name = "lo", .index = 1, .up = 1, .loopback = 1};

/* The backlog's record: the datagrams put on it, and the card the last one
 * was put on with, -1 for none. */
static int loop_puts, loop_index = -1;

/* icmp6_rx's record: its calls, and the card and ip6_rx_link of the last. */
static int icmp_calls, icmp_link = -1;
static struct netdev *icmp_nd;

uint16_t read16be(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

void write16be(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

struct ip_tx_context *ip_tx_here(void)
{
    static struct ip_tx_context here;

    return &here;
}

uint32_t net_lock(void)
{
    return 0;
}

void net_unlock(uint32_t flags)
{
    (void)flags;
}

struct netdev *netdev_at(int n)
{
    return n == 0 ? &card : n == 1 ? &card2 : n == 2 ? &lo : 0;
}

struct netdev *netdev_loopback(void)
{
    return &lo;
}

/** The first card holds this machine's one address. */
struct netdev *netdev_owner6(const uint8_t *addr)
{
    return ip6_equal(addr, self) ? &card : 0;
}

int netdev_member6(const struct netdev *nd, const uint8_t *group)
{
    (void)nd;
    (void)group;
    return 0;
}

/** Every route to this machine's address is `lo`'s, as Linux's local
 * table has it, whatever card the sender names. */
struct netdev *ip6_route(const uint8_t *dst, int ifindex, uint8_t *via)
{
    (void)ifindex;
    k_memcpy(via, dst, IP6_ADDR_LEN);
    return ip6_equal(dst, self) ? &lo : 0;
}

uint32_t ip6_path_mtu(const struct netdev *out, const uint8_t *dst)
{
    (void)dst;
    return out->loopback ? 65536u : 1500u;
}

int route6_cards_here(struct netdev **first)
{
    if (first) {
        *first = &card;
    }
    return 2;
}

struct netdev *route6_input(const uint8_t *dst, const uint8_t *src, int iif, uint32_t mark,
                            struct route6_row *best)
{
    (void)dst;
    (void)src;
    (void)iif;
    (void)mark;
    (void)best;
    return 0;
}

int route6_preferred_source(const struct netdev *nd, const uint8_t *dst, uint8_t *src)
{
    (void)nd;
    (void)dst;
    (void)src;
    return -1;
}

int ip_loop_put(const uint8_t *dgram, uint32_t total_len)
{
    (void)dgram;
    (void)total_len;
    loop_puts++;
    loop_index = 0;
    return 0;
}

int ip_loop_put_on(const uint8_t *dgram, uint32_t total_len, int ifindex)
{
    (void)dgram;
    (void)total_len;
    loop_puts++;
    loop_index = ifindex;
    return 0;
}

int ip_loop_put_parts(const uint8_t *hdr, uint32_t hlen, const uint8_t *payload, uint32_t plen,
                      int ifindex)
{
    (void)hdr;
    (void)hlen;
    (void)payload;
    (void)plen;
    loop_puts++;
    loop_index = ifindex;
    return 0;
}

int ethernet_tx(struct netdev *out, const uint8_t *dst_mac, uint16_t ethertype,
                const uint8_t *payload, uint16_t plen)
{
    (void)out;
    (void)dst_mac;
    (void)ethertype;
    (void)payload;
    (void)plen;
    CHECK(0, "nothing leaves by a card");
    return NETDEV_TX_OK;
}

int nd6_output(struct netdev *out, const uint8_t *hop, const uint8_t *dgram, uint16_t len,
               uint32_t mtu)
{
    (void)out;
    (void)hop;
    (void)dgram;
    (void)len;
    (void)mtu;
    CHECK(0, "nothing is sent to a neighbour");
    return 0;
}

int nd6_disabled(const struct netdev *nd)
{
    (void)nd;
    return 0;
}

int nd6_forwarding(const struct netdev *nd)
{
    (void)nd;
    return 0;
}

uint32_t nd6_link_mtu(const struct netdev *nd)
{
    (void)nd;
    return 1500;
}

int nd6_prefer_temp(const struct netdev *nd)
{
    (void)nd;
    return 0;
}

void nd6_tick(void)
{}

int frag6_output(struct netdev *out, const uint8_t *via, const uint8_t *src, const uint8_t *dst,
                 uint8_t nh, const uint8_t *payload, uint16_t plen, uint8_t hlim, uint8_t tclass,
                 uint32_t mtu)
{
    (void)out;
    (void)via;
    (void)src;
    (void)dst;
    (void)nh;
    (void)payload;
    (void)plen;
    (void)hlim;
    (void)tclass;
    (void)mtu;
    CHECK(0, "nothing is cut into fragments");
    return 0;
}

void frag6_input(struct netdev *nd, const uint8_t *dg, uint32_t len, uint32_t off, uint32_t nhoff)
{
    (void)nd;
    (void)dg;
    (void)len;
    (void)off;
    (void)nhoff;
}

void frag6_forget(const struct netdev *nd)
{
    (void)nd;
}

void frag6_tick(void)
{}

int net_hook_any(int family, int point)
{
    (void)family;
    (void)point;
    return 0;
}

int net_hook_run(int family, int point, struct net_pkt *pkt)
{
    (void)family;
    (void)point;
    (void)pkt;
    return NET_ACCEPT;
}

int net_group_refuses_tx(struct cgroup *group, net_addr_t src, net_addr_t dst, uint8_t proto,
                         const uint8_t *data, uint32_t len)
{
    (void)group;
    (void)src;
    (void)dst;
    (void)proto;
    (void)data;
    (void)len;
    return 0;
}

int raw6_rx(int ifindex, const uint8_t *ip6h, uint8_t nh, const uint8_t *msg, uint16_t len)
{
    (void)ifindex;
    (void)ip6h;
    (void)nh;
    (void)msg;
    (void)len;
    return 0;
}

void tcp6_rx(int ifindex, const uint8_t *src, const uint8_t *dst, const uint8_t *data, uint16_t len)
{
    (void)ifindex;
    (void)src;
    (void)dst;
    (void)data;
    (void)len;
}

int udp6_rx(int ifindex, const uint8_t *ip6h, const uint8_t *data, uint16_t len)
{
    (void)ifindex;
    (void)ip6h;
    (void)data;
    (void)len;
    return 0;
}

/** Record the card a message came by and the link ip6_rx_link names. */
void icmp6_rx(struct netdev *nd, const uint8_t *src, const uint8_t *dst, uint8_t hlim,
              const uint8_t *data, uint16_t len)
{
    (void)src;
    (void)dst;
    (void)hlim;
    (void)data;
    (void)len;
    icmp_calls++;
    icmp_nd = nd;
    icmp_link = ip6_rx_link;
}

void icmp6_error(struct netdev *nd, const uint8_t *dgram, uint16_t len, uint8_t type, uint8_t code,
                 uint32_t param)
{
    (void)nd;
    (void)dgram;
    (void)len;
    (void)type;
    (void)code;
    (void)param;
    CHECK(0, "no error answers the datagram");
}

/* An address unreachable: its type, code and unused word, and a quote. */
static const uint8_t unreach[48] = {ICMP6_DST_UNREACH, ICMP6_DST_ADDR};

/**
 * Sent from this machine's address to itself, with IP6_TXF_LINK and the
 * second card named, the error goes onto the backlog with that card;
 * without the flag, with none, though the sender names a card.
 */
static void tx_rows(void)
{
    loop_puts = 0;
    loop_index = -1;
    CHECK(ip6_tx_opts(self, self, card2.index, IP6_NH_ICMP6, unreach, sizeof(unreach), 64,
                      IP6_TXF_LINK) == 0 &&
              loop_puts == 1 && loop_index == card2.index,
          "an error about the second card's link goes onto the backlog with that card");

    loop_puts = 0;
    loop_index = -1;
    CHECK(ip6_tx_opts(self, self, card2.index, IP6_NH_ICMP6, unreach, sizeof(unreach), 64, 0) ==
                  0 &&
              loop_puts == 1 && loop_index == 0,
          "one without IP6_TXF_LINK goes onto it with no card");
}

/**
 * Off the backlog with the second card, a datagram to this machine's own
 * address is `lo`'s, and icmp6_rx sees ip6_rx_link name that card while it
 * runs, and 0 once it has returned; with no card, it sees 0.
 */
static void rx_rows(void)
{
    uint8_t dg[IP6_HDR_SIZE + sizeof(unreach)];

    ip6_header(dg, self, self, IP6_NH_ICMP6, sizeof(unreach), 64);
    k_memcpy(dg + IP6_HDR_SIZE, unreach, sizeof(unreach));

    icmp_calls = 0;
    icmp_link = -1;
    icmp_nd = &card;
    ip6_loop_rx(card2.index, dg, sizeof(dg));
    CHECK(icmp_calls == 1 && icmp_nd == 0 && icmp_link == card2.index,
          "the backlog delivers the error as lo's, about the second card's link");
    CHECK(ip6_rx_link == 0, "and forgets the link once it is delivered");

    icmp_calls = 0;
    icmp_link = -1;
    ip6_loop_rx(0, dg, sizeof(dg));
    CHECK(icmp_calls == 1 && icmp_nd == 0 && icmp_link == 0,
          "one put on with no card is about no link");
}

int main(void)
{
    tx_rows();
    rx_rows();
    if (failures == 0) {
        printf("ip6link_hosttest: PASS\n");
    }
    return failures != 0;
}
