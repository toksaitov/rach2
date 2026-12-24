/*
 * icmp6_hop_hosttest.c: the ICMPv6 errors this machine makes about its own
 * datagrams and forwarded ones, and what its sockets hear of an error.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: rach2/sys/network/socket/address.c rach2/sys/network/ip6/addr6.c
 * host-deps: rach2/sys/network/socket/dgq.c
 * host-deps: rach2/sys/network/socket/sockfilter.c
 * host-deps: rach2/sys/network/net_hook.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/net_beside_none.c
 *
 * When the search for a datagram's next hop fails, neighbour discovery has
 * the datagram answered with an address unreachable (`icmp6_unreach_hop`).
 * About one this machine sent, the error goes to its own address round the
 * loopback backlog, and the connection, the UDP socket or the ICMP socket
 * that sent it must hear of it as it hears of a router's. A link-local
 * address names no card by itself, so on a machine with two the error can
 * neither leave nor find its socket unless the card goes with it: the
 * source's, or for a global source the one the datagram was to leave by,
 * which the backlog carries (IP6_TXF_LINK). About a datagram forwarded, the
 * error goes to its source under the machine's limit.
 * `icmp6_hosttest.c` tests the errors other machines send about TCP.
 *
 * `icmp6.c` and `udp.c` are included, with the layer under them replaced by
 * one that records a message sent and gives one to this machine back to
 * `icmp6_rx`, as the backlog's drain does, and TCP, raw.c and the cards by
 * recorders.
 */

extern int printf(const char *fmt, ...);

#include "../../rach2/sys/lib/kerrno.h"
#include "../../rach2/sys/network/ip6/icmp6.c"
#include "../../rach2/sys/network/udp/udp.c"

volatile uint64_t kernel_ticks = 1000;
uint32_t net_port_range;

static int failures;

#define CHECK(condition, detail)                                \
    do {                                                        \
        if (!(condition)) {                                     \
            printf("icmp6_hop_hosttest: failed: %s\n", detail); \
            failures++;                                         \
        }                                                       \
    } while (0)

/* This machine's addresses: a global and a link-local one, both of its
 * first card, whose index is 3, beside a second, whose index is 4; and a
 * peer and a router's client. */
static const uint8_t self[16] = {0xfd, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
static const uint8_t self_ll[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
static const uint8_t peer[16] = {0xfd, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x63};
static const uint8_t peer_ll[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x63};
static const uint8_t client[16] = {0xfd, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2};

static struct netdev card = {.name = "eth1", .index = 3, .up = 1};
static struct netdev card2 = {.name = "eth2", .index = 4, .up = 1};
static struct netdev lo = {.name = "lo", .index = 1, .up = 1, .loopback = 1};

uint16_t read16be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

uint32_t read32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

void write16be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

void write32be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/** The card, when it holds `addr`, as netdev.c finds it. */
struct netdev *netdev_owner6(const uint8_t *addr)
{
    return ip6_equal(addr, self) || ip6_equal(addr, self_ll) ? &card : 0;
}

/** The two cards of the namespace, so that a link-local destination with no
 * interface named is ambiguous. */
int route6_cards_here(struct netdev **first)
{
    if (first) {
        *first = &card;
    }
    return 2;
}

/** The route to `dst`, as route6.c chooses it: `lo` for this machine, and
 * for a link-local destination only the card named. */
struct netdev *ip6_route(const uint8_t *dst, int ifindex, uint8_t *via)
{
    k_memcpy(via, dst, IP6_ADDR_LEN);
    if (netdev_owner6(dst)) {
        return &lo;
    }
    return ip6_link_scoped(dst) && ifindex == 0 ? 0 : &card;
}

/** The source for `dst`: the address itself when it is this machine's. */
int ip6_source(const struct netdev *out, const uint8_t *dst, uint8_t *src)
{
    (void)out;
    k_memcpy(src, netdev_owner6(dst) ? dst : self, IP6_ADDR_LEN);
    return 0;
}

/* The messages sent to other machines, and the last one's destination and
 * first two bytes. */
static unsigned sent;
static uint8_t sent_to[16], sent_type, sent_code;

/** Give a message for this machine to `icmp6_rx` off the loopback backlog,
 * about the link of `ifindex` with IP6_TXF_LINK, as `ip6_loop_rx` gives it,
 * and record any other. */
int ip6_tx_opts(const uint8_t *src, const uint8_t *dst, int ifindex, uint8_t nh,
                const uint8_t *payload, uint16_t plen, uint8_t hlim, int opts)
{
    static uint8_t copy[2048];

    CHECK(nh == IP6_NH_ICMP6 && plen <= sizeof(copy), "an ICMPv6 message is sent");
    if (netdev_owner6(dst)) {
        k_memcpy(copy, payload, plen);
        ip6_rx_link = (opts & IP6_TXF_LINK) ? ifindex : 0;
        icmp6_rx(0, src, dst, hlim, copy, plen);
        ip6_rx_link = 0;
        return 0;
    }
    sent++;
    sent_type = payload[0];
    sent_code = payload[1];
    k_memcpy(sent_to, dst, 16);
    return 0;
}

/* What TCP is told: the errors, and the last one's addresses, ports,
 * sequence and errno. */
static unsigned tcp_errors;
static net_addr_t tcp_local, tcp_remote;
static uint16_t tcp_port, tcp_rport;
static uint32_t tcp_seq, tcp_errno;

/** Record an error TCP is given. */
void tcp_icmp_error(net_addr_t local_ip, uint16_t local_port, net_addr_t remote_ip,
                    uint16_t remote_port, uint32_t seq, uint32_t error)
{
    tcp_errors++;
    tcp_local = local_ip;
    tcp_remote = remote_ip;
    tcp_port = local_port;
    tcp_rport = remote_port;
    tcp_seq = seq;
    tcp_errno = error;
}

/* The errors about an ICMP message, and the last one's errno. */
static unsigned raw_errors;
static uint32_t raw_errno;

/** Record an error raw.c is given. */
void raw_icmp_error(net_addr_t local, const struct sock_dgram *quote, const uint8_t *msg,
                    uint16_t len)
{
    (void)local;
    (void)msg;
    (void)len;
    raw_errors++;
    raw_errno = quote->error.error;
}

/* What follows answers the calls of the parts no row reaches. */

void icmp_ping_reply6(const uint8_t *src, uint16_t id, uint16_t seq, uint16_t len, uint8_t hlim)
{
    (void)src;
    (void)id;
    (void)seq;
    (void)len;
    (void)hlim;
}

void ip6_pmtu_lower(const uint8_t *dst, int ifindex, uint32_t mtu)
{
    (void)dst;
    (void)ifindex;
    (void)mtu;
}

void mld6_rx(struct netdev *nd, const uint8_t *src, const uint8_t *dst, uint8_t hlim,
             const uint8_t *msg, uint16_t len)
{
    (void)nd;
    (void)src;
    (void)dst;
    (void)hlim;
    (void)msg;
    (void)len;
}

void nd6_rx(struct netdev *nd, const uint8_t *src, const uint8_t *dst, uint8_t hlim,
            const uint8_t *msg, uint16_t len)
{
    (void)nd;
    (void)src;
    (void)dst;
    (void)hlim;
    (void)msg;
    (void)len;
}

int tcp_in_flight(net_addr_t local_ip, uint16_t local_port, net_addr_t remote_ip,
                  uint16_t remote_port, uint32_t seq)
{
    (void)local_ip;
    (void)local_port;
    (void)remote_ip;
    (void)remote_port;
    (void)seq;
    return 0;
}

uint16_t ip_checksum(const uint8_t *buf, uint16_t len)
{
    (void)buf;
    (void)len;
    return 0;
}

int ip_is_local(uint32_t ip)
{
    (void)ip;
    return 0;
}

struct ip_tx_context *ip_tx_here(void)
{
    static struct ip_tx_context here;

    return &here;
}

int ip_tx_opts(uint32_t src, uint32_t dst_ip, uint8_t proto, const uint8_t *payload, uint16_t plen,
               uint8_t ttl, int pmtudisc, int ifindex)
{
    (void)src;
    (void)dst_ip;
    (void)proto;
    (void)payload;
    (void)plen;
    (void)ttl;
    (void)pmtudisc;
    (void)ifindex;
    return 0;
}

void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
}

uint32_t krandom_u32(void)
{
    return 0;
}

int net_addr_local(net_addr_t a)
{
    (void)a;
    return 1;
}

int net_addr_source(net_addr_t bound, net_addr_t dst, int ifindex, net_addr_t *src)
{
    (void)bound;
    (void)dst;
    (void)ifindex;
    (void)src;
    return 0;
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
    return n == 0 ? &card : n == 1 ? &card2 : 0;
}

/** The cards alone, since every socket here is of the first namespace. */
struct netdev *socket_iface6(const struct socket *s, int ifindex)
{
    (void)s;
    return netdev_by_index(ifindex);
}

void rtc_realtime(int64_t *seconds, int64_t *nanoseconds)
{
    *seconds = *nanoseconds = 0;
}

int socket_bind_conflict(const struct socket *a, const struct socket *b)
{
    (void)a;
    (void)b;
    return 0;
}

uint8_t socket_hops6(const struct socket *sock, const uint8_t *dst, int ifindex)
{
    (void)sock;
    (void)dst;
    (void)ifindex;
    return 64;
}

uint32_t socket_rx_ifindex(void)
{
    return 1;
}

uint32_t socket_rx_reply4(uint32_t dst)
{
    return dst;
}

void socket_udp_deliver_info(struct socket *sock, net_addr_t src_ip, uint16_t src_port,
                             const uint8_t *data, uint16_t len, const struct net_rxinfo *info)
{
    (void)sock;
    (void)src_ip;
    (void)src_port;
    (void)data;
    (void)len;
    (void)info;
}

/** Whether `dst` is the address the socket is bound to, with its scope, as
 * socket.c compares them. */
int socket_address_matches(const struct socket *sock, net_addr_t dst)
{
    return net_addr_equal(sock->local_ip, dst);
}

static unsigned wakes; /* the sockets woken */

void wq_wake(wait_queue_t *wq, uint32_t kinds)
{
    (void)wq;
    (void)kinds;
    wakes++;
}

/* ---- the rows ---- */

#define PORT  0x1234u
#define RPORT 443u
#define SEQ   0x01020304u

/** Build at `dg` a datagram from `src` to `dst` whose protocol `nh` has 20
 * bytes: the ports and, for TCP, the sequence SEQ, for UDP, the length.
 * Returns its length. */
static uint16_t build(uint8_t *dg, const uint8_t *src, const uint8_t *dst, uint8_t nh)
{
    k_memset(dg, 0, 60);
    dg[0] = 0x60;
    write16be(dg + 4, 20);
    dg[6] = nh;
    dg[7] = 64;
    k_memcpy(dg + 8, src, 16);
    k_memcpy(dg + 24, dst, 16);
    write16be(dg + 40, PORT);
    write16be(dg + 42, RPORT);
    if (nh == IP6_NH_TCP) {
        write32be(dg + 44, SEQ);
    } else if (nh == IP6_NH_UDP) {
        write16be(dg + 44, 20);
    } else {
        dg[40] = ICMP6_ECHO_REQUEST;
    }
    return 60;
}

/** Receive on `nd` an error of `type` and `code` from `from` to `self`, which
 * quotes the datagram of `len` bytes at `dg`. */
static void report(struct netdev *nd, const uint8_t *from, uint8_t type, uint8_t code,
                   const uint8_t *dg, uint16_t len)
{
    uint8_t msg[8 + 60];

    k_memset(msg, 0, 8);
    msg[0] = type;
    msg[1] = code;
    k_memcpy(msg + 8, dg, len);
    write16be(msg + 2, ip6_checksum(from, self, IP6_NH_ICMP6, msg, (uint16_t)(8 + len)));
    ip_rx_ifindex = nd ? nd->index : 0;
    icmp6_rx(nd, from, self, 64, msg, (uint16_t)(8 + len));
    ip_rx_ifindex = 0;
}

/**
 * A SYN whose next hop did not answer: TCP hears EHOSTUNREACH with the
 * segment's addresses, ports and sequence. From a link-local address, the
 * two addresses are in the scope of the card that holds it, though the
 * machine has two cards; from a global address, a link-local peer is in
 * the scope of the card the SYN was to leave by, not of the one that holds
 * the source.
 */
static void tcp_rows(void)
{
    uint8_t dg[60];
    uint16_t len = build(dg, self, peer, IP6_NH_TCP);

    tcp_errors = 0;
    icmp6_unreach_hop(&card, dg, len);
    CHECK(tcp_errors == 1 && tcp_errno == EHOSTUNREACH, "a failed search tells TCP EHOSTUNREACH");
    CHECK(tcp_port == PORT && tcp_rport == RPORT && tcp_seq == SEQ &&
              net_addr_equal(tcp_local, net_addr6(self, 0)) &&
              net_addr_equal(tcp_remote, net_addr6(peer, 0)),
          "about the connection and the sequence quoted");

    len = build(dg, self_ll, peer_ll, IP6_NH_TCP);
    tcp_errors = 0;
    icmp6_unreach_hop(&card, dg, len);
    CHECK(tcp_errors == 1 && tcp_errno == EHOSTUNREACH,
          "a failed search from a link-local address tells TCP on a machine of two cards");
    CHECK(tcp_local.scope == (uint32_t)card.index && tcp_remote.scope == (uint32_t)card.index &&
              ip6_equal(tcp_remote.v6, peer_ll),
          "in the scope of the card that holds it");

    len = build(dg, self, peer_ll, IP6_NH_TCP);
    tcp_errors = 0;
    icmp6_unreach_hop(&card2, dg, len);
    CHECK(tcp_errors == 1 && tcp_errno == EHOSTUNREACH &&
              net_addr_equal(tcp_local, net_addr6(self, 0)) &&
              tcp_remote.scope == (uint32_t)card2.index && ip6_equal(tcp_remote.v6, peer_ll),
          "from a global address, to a link-local peer on the card it was to leave by");
}

/**
 * A UDP socket whose datagram's next hop did not answer: with IPV6_RECVERR
 * the error is queued with the payload and is the pending error, as Linux's
 * __udp6_lib_err gives it, whether the socket is connected or not; without
 * it even a connected socket hears nothing, since the host may answer yet,
 * but hears of a prohibition, a port nobody has and a Packet Too Big, which
 * Linux calls fatal, the last whatever IP_MTU_DISCOVER, an IPv4 option, says.
 * An unconnected one without it hears of none. One connected from a global
 * address to a link-local peer hears of the peer on the card the datagram
 * was to leave by.
 */
static void udp_rows(void)
{
    static struct socket sock;
    uint8_t dg[60];
    uint16_t len = build(dg, self_ll, peer_ll, IP6_NH_UDP);
    struct sock_dgram *d;

    sock.family = AF_INET6;
    sock.rcvbuf = SOCK_RCVBUF_MIN;
    sock.local_ip = net_addr6(self_ll, (uint32_t)card.index);
    CHECK(udp_bind(PORT, &sock) == 0, "a UDP socket is bound to a link-local address");
    sock.recverr = SOCK_ERR_V6;
    icmp6_unreach_hop(&card, dg, len);
    CHECK(sock.so_error == EHOSTUNREACH && sock.errq.count == 1 && wakes == 1,
          "a failed search is queued on a socket that asked for errors, and wakes it");
    d = sock.errq.head;
    CHECK(d && d->error.error == EHOSTUNREACH && d->error.origin == NET_ERR_ICMP6 &&
              d->error.type == ICMP6_DST_UNREACH && d->error.code == ICMP6_DST_ADDR &&
              d->port == RPORT && d->len == 12 && ip6_equal(d->src.v6, peer_ll),
          "with the address unreachable, the destination and the payload");
    kfree(sock_dgq_pop(&sock.errq));
    udp_unbind(&sock);

    sock.recverr = 0;
    sock.so_error = 0;
    sock.local_ip = net_addr6(self, 0);
    sock.remote_ip = net_addr6(peer, 0);
    sock.remote_port = RPORT;
    sock.connected = 1;
    CHECK(udp_bind(PORT, &sock) == 0, "and one is connected from a global address");
    len = build(dg, self, peer, IP6_NH_UDP);
    icmp6_unreach_hop(&card, dg, len);
    report(&card, client, ICMP6_DST_UNREACH, ICMP6_DST_NOROUTE, dg, len);
    report(&card, client, ICMP6_TIME_EXCEEDED, ICMP6_TIME_HOPLIMIT, dg, len);
    CHECK(sock.so_error == 0 && sock.errq.count == 0,
          "a connected socket that did not ask hears of no error that may pass");
    report(&card, client, ICMP6_DST_UNREACH, ICMP6_DST_ADMIN, dg, len);
    CHECK(sock.so_error == EACCES && sock.errq.count == 0, "but hears of a prohibition");
    report(&card, peer, ICMP6_DST_UNREACH, ICMP6_DST_PORT, dg, len);
    CHECK(sock.so_error == ECONNREFUSED, "and of a port nobody has");
    sock.so_error = 0;
    sock.pmtudisc = IP_PMTUDISC_DONT;
    report(&card, client, ICMP6_PACKET_TOO_BIG, 0, dg, len);
    CHECK(sock.so_error == EMSGSIZE, "and of a Packet Too Big, whatever IP_MTU_DISCOVER says");
    sock.pmtudisc = IP_PMTUDISC_WANT;
    sock.so_error = 0;
    sock.connected = 0;
    report(&card, client, ICMP6_DST_UNREACH, ICMP6_DST_ADMIN, dg, len);
    CHECK(sock.so_error == 0, "an unconnected one that did not ask hears of none");
    udp_unbind(&sock);

    sock.recverr = SOCK_ERR_V6;
    sock.remote_ip = net_addr6(peer_ll, (uint32_t)card2.index);
    sock.connected = 1;
    CHECK(udp_bind(PORT, &sock) == 0,
          "one is connected from a global address to a link-local peer");
    len = build(dg, self, peer_ll, IP6_NH_UDP);
    icmp6_unreach_hop(&card2, dg, len);
    d = sock.errq.head;
    CHECK(sock.so_error == EHOSTUNREACH && d && d->src.scope == (uint32_t)card2.index,
          "and hears of a failed search on the second card");
    kfree(sock_dgq_pop(&sock.errq));
    udp_unbind(&sock);
}

/**
 * An echo request whose next hop did not answer reaches raw.c with
 * EHOSTUNREACH, and an ICMPv6 error in the same place is answered with
 * nothing. A datagram forwarded is answered to its source, at most six at
 * once and then one a second, while this machine's own are never limited.
 */
static void other_rows(void)
{
    uint8_t dg[60];
    uint16_t len = build(dg, self, peer, IP6_NH_ICMP6);
    unsigned i;

    icmp6_unreach_hop(&card, dg, len);
    CHECK(raw_errors == 1 && raw_errno == EHOSTUNREACH,
          "an echo request's failed search reaches its socket");
    dg[40] = ICMP6_DST_UNREACH;
    icmp6_unreach_hop(&card, dg, len);
    CHECK(raw_errors == 1, "an ICMPv6 error's does not");

    len = build(dg, client, peer, IP6_NH_TCP);
    kernel_ticks += 60 * TICK_HZ;
    tcp_errors = sent = 0;
    for (i = 0; i < 10; i++) {
        icmp6_unreach_hop(&card, dg, len);
    }
    CHECK(sent == 6 && sent_type == ICMP6_DST_UNREACH && sent_code == ICMP6_DST_ADDR &&
              ip6_equal(sent_to, client) && tcp_errors == 0,
          "a datagram forwarded is answered to its source, under the limit");
    len = build(dg, self, peer, IP6_NH_TCP);
    for (i = 0; i < 10; i++) {
        icmp6_unreach_hop(&card, dg, len);
    }
    CHECK(tcp_errors == 10 && sent == 6, "this machine's own are not limited");
}

int main(void)
{
    tcp_rows();
    udp_rows();
    other_rows();
    if (failures == 0) {
        printf("icmp6_hop_hosttest: PASS\n");
    }
    return failures != 0;
}
