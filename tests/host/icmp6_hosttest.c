/*
 * icmp6_hosttest.c: the ICMPv6 errors about a TCP segment, which icmp6.c
 * hands to TCP with Linux's errno, and those it keeps from TCP.
 *
 * host-deps: rach2/sys/network/ip6/icmp6.c rach2/sys/network/ip6/addr6.c
 * host-deps: rach2/sys/network/socket/address.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/ip_tx_none.c
 *
 * A router that cannot deliver a SYN answers it with an ICMPv6 error that
 * quotes the segment. Linux's icmpv6_err_convert gives the error its errno
 * and tcp_v6_err ends a connect still in SYN_SENT with it, so that
 * connect(2) fails at once; measured on Linux 6.18, a route of type
 * unreachable gives ENETUNREACH, one of type prohibit EACCES, and a loop
 * between two routers EHOSTUNREACH. Here icmp6_rx is given each error with
 * a valid checksum, and TCP, UDP and the raw sockets are recorders.
 * `tcp_icmp_hosttest.c` tests what TCP does with an error.
 */
#include "network/ip6/icmp6.h"
#include "network/ip6/ip6.h"
#include "network/ip6/mld6.h"
#include "network/ip6/nd6.h"
#include "network/ip6/route6.h"
#include "network/ip/icmp.h"
#include "network/core/byteorder.h"
#include "network/driver/netdev.h"
#include "network/socket/raw.h"
#include "network/socket/socket.h"
#include "network/tcp/tcp.h"
#include "network/udp/udp.h"
#include "lib/kerrno.h"
#include "lib/kstring.h"
#include "timer.h"

extern int printf(const char *format, ...);

volatile uint64_t kernel_ticks;
union net_mib6_cpu net_mib6_cpus[1]; /* the one processor's */

static int failures;

#define CHECK(condition, detail)                            \
    do {                                                    \
        if (!(condition)) {                                 \
            printf("icmp6_hosttest: failed: %s\n", detail); \
            failures++;                                     \
        }                                                   \
    } while (0)

/** Read a network-order halfword without alignment requirements. */
uint16_t read16be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

/** Read a network-order word without alignment requirements. */
uint32_t read32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/** Store a network-order halfword. */
void write16be(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

/** Store a network-order word. */
void write32be(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

/* This machine's addresses, its peer's and a router's on the way: global
 * ones of 2001:db8::/32 and link-local ones of the model's card, which is
 * interface CARD. */
static const uint8_t self6[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
static const uint8_t peer6[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2};
static const uint8_t other6[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3};
static const uint8_t router6[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfe};
static const uint8_t self_ll[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
static const uint8_t peer_ll[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2};

#define CARD      3
#define SELF_PORT 40000u
#define PEER_PORT 443u
#define SEQ       0x12345678u

static struct netdev card;

/** Only self6 and self_ll are this machine's, on the model's card. */
struct netdev *netdev_owner6(const uint8_t *addr)
{
    return ip6_equal(addr, self6) || ip6_equal(addr, self_ll) ? &card : 0;
}

static uint32_t pmtu; /* the MTU the last Packet Too Big set, 0 for none */

/** Record the path MTU a Packet Too Big sets. */
void ip6_pmtu_lower(const uint8_t *dst, int ifindex, uint32_t mtu)
{
    (void)dst;
    (void)ifindex;
    pmtu = mtu;
}

/** Every sequence is in flight, so that a Packet Too Big about TCP is
 * taken for the path MTU. */
int tcp_in_flight(net_addr_t local_ip, uint16_t local_port, net_addr_t remote_ip,
                  uint16_t remote_port, uint32_t seq)
{
    (void)local_ip;
    (void)local_port;
    (void)remote_ip;
    (void)remote_port;
    (void)seq;
    return 1;
}

/* What the last error TCP took named, and how many it took. */
static struct {
    net_addr_t local, remote;
    uint16_t local_port, remote_port;
    uint32_t seq, error;
} told;
static unsigned tcp_errors;

/** Record an error TCP takes. */
void tcp_icmp_error(net_addr_t local_ip, uint16_t local_port, net_addr_t remote_ip,
                    uint16_t remote_port, uint32_t seq, uint32_t error)
{
    told.local = local_ip;
    told.local_port = local_port;
    told.remote = remote_ip;
    told.remote_port = remote_port;
    told.seq = seq;
    told.error = error;
    tcp_errors++;
}

/** No row quotes UDP. */
void udp_error(net_addr_t local, net_addr_t remote, net_addr_t offender, const uint8_t *data,
               uint16_t len, const struct net_rxerror *error)
{
    (void)local;
    (void)remote;
    (void)offender;
    (void)data;
    (void)len;
    (void)error;
    CHECK(0, "no error reaches UDP");
}

/** No row quotes ICMPv6. */
void raw_icmp_error(net_addr_t local, const struct sock_dgram *quote, const uint8_t *msg,
                    uint16_t len)
{
    (void)local;
    (void)quote;
    (void)msg;
    (void)len;
    CHECK(0, "no error reaches a raw socket");
}

/** The model's errors come by its card. */
uint32_t socket_rx_ifindex(void)
{
    return CARD;
}

/** No row sends: no echo request, no error. */
int ip6_tx_opts(const uint8_t *src, const uint8_t *dst, int ifindex, uint8_t nh,
                const uint8_t *data, uint16_t len, uint8_t hlim, int opts)
{
    (void)src;
    (void)dst;
    (void)ifindex;
    (void)nh;
    (void)data;
    (void)len;
    (void)hlim;
    (void)opts;
    CHECK(0, "nothing is sent");
    return -ENETUNREACH;
}

/** No row sends, so no route is sought. */
struct netdev *ip6_route(const uint8_t *dst, int ifindex, uint8_t *via)
{
    (void)dst;
    (void)ifindex;
    (void)via;
    return 0;
}

/** No row sends, so no source is chosen. */
int ip6_source(const struct netdev *out, const uint8_t *dst, uint8_t *src)
{
    (void)out;
    (void)dst;
    (void)src;
    return -EADDRNOTAVAIL;
}

/** The model has its one card. */
int route6_cards_here(struct netdev **first)
{
    if (first) {
        *first = &card;
    }
    return 1;
}

/** No row sends an echo request. */
void icmp_ping_reply6(const uint8_t *src, uint16_t id, uint16_t seq, uint16_t len, uint8_t hlim)
{
    (void)src;
    (void)id;
    (void)seq;
    (void)len;
    (void)hlim;
}

/** No row sends neighbour discovery. */
void nd6_rx(struct netdev *nd, const uint8_t *src, const uint8_t *dst, uint8_t hlim,
            const uint8_t *data, uint16_t len)
{
    (void)nd;
    (void)src;
    (void)dst;
    (void)hlim;
    (void)data;
    (void)len;
}

/** No row sends MLD. */
void mld6_rx(struct netdev *nd, const uint8_t *src, const uint8_t *dst, uint8_t hlim,
             const uint8_t *data, uint16_t len)
{
    (void)nd;
    (void)src;
    (void)dst;
    (void)hlim;
    (void)data;
    (void)len;
}

/* The addresses of an error, from `src` to `dst`, and of the segment it
 * quotes, from `qsrc` to `qdst`, and the scope TCP is told them in. */
struct path {
    const uint8_t *src, *dst, *qsrc, *qdst;
    uint32_t scope;
};

/* From a router about a segment between the global addresses; from the
 * peer about one between the link-local ones; and from a router about a
 * segment from an address that is not the one the error came to. */
static const struct path global = {router6, self6, self6, peer6, 0};
static const struct path on_link = {peer_ll, self_ll, self_ll, peer_ll, CARD};
static const struct path foreign = {router6, self6, other6, peer6, 0};

#define NO_FRAG   (-1) /* no fragment header before the quoted segment */
#define TCP_BYTES 20   /* a whole TCP header, the most a row quotes */
#define MSG_MAX   (8 + IP6_HDR_SIZE + IP6_FRAG_HDR_SIZE + TCP_BYTES)

/**
 * Build in `m`, of MSG_MAX bytes, the error of `type` and `code` on `p`,
 * quoting a SYN from SELF_PORT to PEER_PORT at SEQ, behind a fragment
 * header at the offset `frag`, in 8-byte units, unless `frag` is NO_FRAG,
 * and kept to its first `tcp` bytes; checksum it, and return its length.
 */
static uint16_t build(uint8_t *m, const struct path *p, uint8_t type, uint8_t code, int frag,
                      uint16_t tcp)
{
    uint8_t *q = m + 8, *t = q + IP6_HDR_SIZE;
    uint16_t len;

    k_memset(m, 0, MSG_MAX);
    m[0] = type;
    m[1] = code;
    q[0] = 0x60;
    write16be(q + 4, TCP_BYTES);
    q[6] = IP6_NH_TCP;
    q[7] = 64;
    k_memcpy(q + 8, p->qsrc, 16);
    k_memcpy(q + 24, p->qdst, 16);
    if (frag != NO_FRAG) {
        q[6] = IP6_NH_FRAGMENT;
        t[0] = IP6_NH_TCP;
        write16be(t + 2, (uint16_t)((frag << 3) | IP6_FRAG_MORE));
        write32be(t + 4, 7);
        t += IP6_FRAG_HDR_SIZE;
    }
    write16be(t, SELF_PORT);
    write16be(t + 2, PEER_PORT);
    write32be(t + 4, SEQ);
    t[12] = 0x50;
    t[13] = 0x02; /* SYN */
    len = (uint16_t)(t + tcp - m);
    write16be(m + 2, ip6_checksum(p->src, p->dst, IP6_NH_ICMP6, m, len));
    return len;
}

/** Give icmp6_rx, by the model's card, the error `build` makes from the
 * same arguments, and return how many errors TCP took of it. */
static unsigned deliver(const struct path *p, uint8_t type, uint8_t code, int frag, uint16_t tcp)
{
    uint8_t m[MSG_MAX];
    uint16_t len = build(m, p, type, code, frag, tcp);

    tcp_errors = 0;
    icmp6_rx(&card, p->src, p->dst, 64, m, len);
    return tcp_errors;
}

/** Whether TCP's last error named the quoted segment on `p`, from
 * SELF_PORT to PEER_PORT at SEQ, and `error`. */
static int told_of(const struct path *p, uint32_t error)
{
    return told.local.family == AF_INET6 && ip6_equal(told.local.v6, p->qsrc) &&
           told.local.scope == p->scope && told.remote.family == AF_INET6 &&
           ip6_equal(told.remote.v6, p->qdst) && told.remote.scope == p->scope &&
           told.local_port == SELF_PORT && told.remote_port == PEER_PORT && told.seq == SEQ &&
           told.error == error;
}

/** Whether TCP took one error of the error of `type` and `code` from a
 * router about a whole segment between the global addresses, with `error`. */
static int told_global(uint8_t type, uint8_t code, uint32_t error)
{
    return deliver(&global, type, code, NO_FRAG, TCP_BYTES) == 1 && told_of(&global, error);
}

/**
 * Each code of a destination unreachable, a time exceeded and a parameter
 * problem reaches TCP with the errno of Linux's icmpv6_err_convert, the
 * quoted addresses, ports and sequence, and no scope for a global address,
 * though the error came by a card; a segment between link-local addresses
 * is named in the scope of that card, as its connection holds them.
 */
static void test_errnos(void)
{
    static const uint32_t unreach[] = {ENETUNREACH,  EACCES, EHOSTUNREACH, EHOSTUNREACH,
                                       ECONNREFUSED, EACCES, EACCES,       EPROTO};
    static const char *const names[] = {
        "no route gives ENETUNREACH",          "prohibited gives EACCES",
        "beyond scope gives EHOSTUNREACH",     "address unreachable gives EHOSTUNREACH",
        "port unreachable gives ECONNREFUSED", "policy failure gives EACCES",
        "reject route gives EACCES",           "a code past 6 gives EPROTO"};
    unsigned code;

    for (code = 0; code < sizeof(unreach) / sizeof(unreach[0]); code++) {
        CHECK(told_global(ICMP6_DST_UNREACH, (uint8_t)code, unreach[code]), names[code]);
    }
    CHECK(told_global(ICMP6_TIME_EXCEEDED, ICMP6_TIME_HOPLIMIT, EHOSTUNREACH),
          "a hop limit exceeded, as a loop gives, gives EHOSTUNREACH");
    CHECK(told_global(ICMP6_TIME_EXCEEDED, ICMP6_TIME_REASM, EHOSTUNREACH),
          "a reassembly time exceeded gives EHOSTUNREACH");
    CHECK(told_global(ICMP6_PARAM_PROB, ICMP6_PARAM_HEADER, EPROTO),
          "a parameter problem gives EPROTO");
    CHECK(told_global(ICMP6_PARAM_PROB, ICMP6_PARAM_NEXTHEADER, EPROTO),
          "an unknown next header gives EPROTO");
    CHECK(deliver(&on_link, ICMP6_DST_UNREACH, ICMP6_DST_ADDR, NO_FRAG, TCP_BYTES) == 1 &&
              told_of(&on_link, EHOSTUNREACH),
          "a link-local segment is named in the card's scope");
}

/**
 * A quote behind the fragment header of a first fragment reaches TCP with
 * the ports and the sequence after that header; one behind a later
 * fragment's does not, since its first bytes are not TCP's header, and nor
 * does one too short for the sequence after the header.
 */
static void test_fragments(void)
{
    CHECK(deliver(&global, ICMP6_DST_UNREACH, ICMP6_DST_NOROUTE, 0, TCP_BYTES) == 1 &&
              told_of(&global, ENETUNREACH),
          "a quote behind a first fragment's header reaches TCP");
    CHECK(deliver(&global, ICMP6_DST_UNREACH, ICMP6_DST_NOROUTE, 1, TCP_BYTES) == 0,
          "a quote behind a later fragment's header does not");
    CHECK(deliver(&global, ICMP6_DST_UNREACH, ICMP6_DST_NOROUTE, 0, 4) == 0,
          "nor one behind a first fragment's too short for the sequence");
}

/**
 * What must not reach TCP: a Packet Too Big, which lowers the path MTU
 * instead; a quote too short for the sequence, though one of the ports and
 * the sequence alone does reach it; a quote whose source is not the address
 * the error came to, which no connection of this machine sent; and an error
 * whose checksum fails, counted in the errors.
 */
static void test_refused(void)
{
    uint8_t m[MSG_MAX];
    uint16_t len;
    uint32_t in_errors;

    len = build(m, &global, ICMP6_PACKET_TOO_BIG, 0, NO_FRAG, TCP_BYTES);
    write32be(m + 4, 1280);
    write16be(m + 2, 0);
    write16be(m + 2, ip6_checksum(router6, self6, IP6_NH_ICMP6, m, len));
    tcp_errors = 0;
    icmp6_rx(&card, router6, self6, 64, m, len);
    CHECK(tcp_errors == 0 && pmtu == 1280,
          "a Packet Too Big lowers the path MTU and tells TCP nothing");

    CHECK(deliver(&global, ICMP6_DST_UNREACH, ICMP6_DST_NOROUTE, NO_FRAG, 4) == 0,
          "a quote too short for the sequence is not told");
    CHECK(deliver(&global, ICMP6_DST_UNREACH, ICMP6_DST_NOROUTE, NO_FRAG, 8) == 1 &&
              told_of(&global, ENETUNREACH),
          "a quote of the ports and the sequence alone is told");
    CHECK(deliver(&foreign, ICMP6_DST_UNREACH, ICMP6_DST_NOROUTE, NO_FRAG, TCP_BYTES) == 0,
          "a quote from another source than the error's address is not told");

    len = build(m, &global, ICMP6_DST_UNREACH, ICMP6_DST_NOROUTE, NO_FRAG, TCP_BYTES);
    m[len - 1] ^= 1;
    in_errors = net_mib6.icmp6_in_errors;
    tcp_errors = 0;
    icmp6_rx(&card, router6, self6, 64, m, len);
    CHECK(tcp_errors == 0 && net_mib6.icmp6_in_errors == in_errors + 1,
          "an error with a bad checksum is not told and is counted");
}

/** Run the rows; return 0 when every check passed and 1 otherwise. */
int main(void)
{
    card.index = CARD;
    test_errnos();
    test_fragments();
    test_refused();
    if (failures == 0) {
        printf("icmp6_hosttest: PASS\n");
    }
    return failures != 0;
}
