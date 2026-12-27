/*
 * tcp_icmp_hosttest.c: the ICMP errors a TCP connection takes.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: rach2/sys/network/tcp/rcvwnd.c rach2/sys/network/tcp/tcpbuf.c
 * host-deps: rach2/sys/network/tcp/tcpjoin.c
 * host-deps: rach2/sys/network/socket/address.c rach2/sys/network/ip6/addr6.c
 * host-deps: tests/host/compat/kheap_host.c
 * host-deps: tests/host/compat/pressure_host.c
 * host-deps: rach2/sys/tick.c
 * host-deps: rach2/sys/lib/rbtree.c tests/host/compat/svctimer_host.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/atomic_host.c
 * host-deps: rach2/sys/network/net_hook.c tests/host/compat/net_beside_none.c
 * host-deps: tests/host/compat/current_none.c
 *
 * A router or the peer's host answers a segment it cannot deliver with an
 * ICMP or ICMPv6 error that quotes the segment's ports and sequence.
 * Linux's tcp_v4_err and tcp_v6_err end a connect still in SYN_SENT with
 * the error at once, so that connect(2) fails with ENETUNREACH or
 * EHOSTUNREACH instead of sending its SYN again for two minutes; a program
 * that tries a host's addresses in turn, IPv6 first, then reaches the next
 * at once. An established connection keeps going and only records the
 * error for a later timeout to report. An error whose sequence is not
 * between the oldest unacknowledged and the next is ignored, since any host
 * can forge one. The same error ends a connect when this machine's own
 * search for the peer's station address fails (`ip_hold_step`), some three
 * seconds after the SYN, which has been sent again meanwhile.
 *
 * `tcp.c` is included, as in `tcp_reset_hosttest.c`, with the layer under it
 * replaced by a recorder of every segment `ip_tx` would have sent and the
 * layer above by one that records every callback.
 */

extern int printf(const char *fmt, ...);

#include "../../rach2/sys/lib/kerrno.h"
#include "../../rach2/sys/lib/kstring.h"
#include "../../rach2/sys/network/tcp/tcp.h"
#include "../../rach2/sys/network/driver/netdev.h"
#include "../../rach2/sys/network/ip/ip.h"
#include "../../rach2/sys/network/socket/socket.h"

/* ---- the clock, the key, and the layers above and below ---- */

volatile uint64_t kernel_ticks;

/** Return the microsecond clock TCP times its round trips by, for `ss -i`:
 * TICK_US to a tick. */
uint32_t timer_now_us(void)
{
    return (uint32_t)(kernel_ticks * TICK_US);
}

/* This machine and its peer, as little-endian words of the bytes 00 to 07. */
#define SELF      0x03020100u
#define PEER      0x07060504u
/* The two ports, as little-endian halves of the bytes 08 to 0b. */
#define SELF_PORT 0x0908u
#define PEER_PORT 0x0b0au

uint32_t net_ip_addr = SELF;

static unsigned key_draws; /* the words krandom_u32 has given */

/** Return the next key word, in the order `tcp_isn_key` stores them, so that
 * each draw of four makes the key 00 to 0f. */
uint32_t krandom_u32(void)
{
    return 0x03020100u + 0x04040404u * (key_draws++ % 4);
}

#define MAX_SEGS 16

static struct {
    uint32_t seq, ack;
    uint8_t flags;
    uint8_t hlen;       /* the header's length in bytes, its options included */
    uint8_t opt;        /* the first option's kind, or 0 for none */
} segs[MAX_SEGS];       /* the first MAX_SEGS segments ip_tx sent */
static unsigned n_segs; /* the segments sent, MAX_SEGS and past it */
static unsigned cb_connected, cb_fin, cb_error, cb_closed, cb_accept, unrefs; /* calls of each */

uint32_t read32be(const uint8_t *p);

/** Record the sequence and acknowledgement numbers, the flags, the header
 * length and the first option of a segment sent, and return 0. */
int ip_tx(uint32_t dst, uint8_t proto, const uint8_t *payload, uint16_t len, uint8_t ttl)
{
    (void)dst;
    (void)proto;
    (void)ttl;
    if (n_segs < MAX_SEGS) {
        segs[n_segs].seq = read32be(payload + 4);
        segs[n_segs].ack = read32be(payload + 8);
        segs[n_segs].flags = payload[13];
        segs[n_segs].hlen = (uint8_t)((payload[12] >> 4) * 4);
        segs[n_segs].opt = segs[n_segs].hlen > 20 && len > 20 ? payload[20] : 0;
    }
    n_segs++;
    return 0;
}

/** Count a connection that completed or ended. */
void socket_tcp_connected(struct socket *sock)
{
    (void)sock;
    cb_connected++;
}

/** Publish a socket's answer to a poll: a no-op, since no row polls. */
void socket_publish(struct socket *sock)
{
    (void)sock;
}

/** Count the peer's FIN or the connection's end. */
void socket_tcp_fin(struct socket *sock)
{
    (void)sock;
    cb_fin++;
}

/** Count a connection's end with an error, or a disconnection. */
void socket_tcp_error(struct socket *sock)
{
    (void)sock;
    cb_error++;
}

/** Count a connection's end after both FINs. */
void socket_tcp_closed(struct socket *sock)
{
    (void)sock;
    cb_closed++;
}

/** Note freed send-ring space: a no-op. */
void socket_tcp_writable(struct socket *sock)
{
    (void)sock;
}

/** Take all `len` bytes delivered in order. */
uint16_t socket_tcp_deliver(struct socket *sock, const uint8_t *data, uint16_t len)
{
    (void)sock;
    (void)data;
    return len;
}

/** Take all `len` bytes that arrived past a hole. */
uint16_t socket_tcp_hold(struct socket *sock, uint32_t offset, const uint8_t *data, uint16_t len)
{
    (void)sock;
    (void)offset;
    (void)data;
    return len;
}

/** Make held bytes readable: a no-op. */
void socket_tcp_release(struct socket *sock, uint32_t n)
{
    (void)sock;
    (void)n;
}

/** Count a connection queued on a listener for accept. */
void socket_tcp_accept(struct socket *listen_sock, struct socket *conn_sock)
{
    (void)listen_sock;
    (void)conn_sock;
    cb_accept++;
}

static int forget_queues; /* the accept queues emptied */

/** Stop a listener as socket.c does, and count its accept queue emptied. */
void socket_unlisten(struct socket *sock)
{
    sock->listening = 0;
    tcp_close(sock);
    forget_queues++;
}

/* The sockets a passive open asks for, from a pool the cases reuse, so that
 * nothing here is left for the leak checker. */
static struct socket pool[2];
static unsigned pooled;

/** Return the next socket of `pool`, cleared, of type `type` and with one
 * reference, or NULL when the pool is used up. */
struct socket *socket_alloc(int type)
{
    struct socket *s;

    if (pooled >= sizeof(pool) / sizeof(pool[0])) {
        return 0;
    }
    s = &pool[pooled++];
    k_memset(s, 0, sizeof(*s));
    s->rcvbuf = tcp_rmem[1];
    s->sndbuf = tcp_wmem[1];
    s->type = type;
    s->refcount = 1;
    return s;
}

/** Count a socket released. */
void socket_unref(struct socket *sock)
{
    (void)sock;
    unrefs++;
}

/** Read the big-endian 16-bit field at `p`. */
uint16_t read16be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

/** Read the big-endian 32-bit field at `p`. */
uint32_t read32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/** Store `v` at `p` in network byte order. */
void write16be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFF);
}

/** Store `v` at `p` in network byte order. */
void write32be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/** Return the Internet checksum of `len` bytes at `buf`: the IP header
 * checksum, which `tcp_checksum` reuses for the pseudo-header. */
uint16_t ip_checksum(const uint8_t *buf, uint16_t len)
{
    uint32_t sum = 0;
    uint16_t i;

    for (i = 0; i + 1 < len; i += 2) {
        sum += (uint32_t)(((uint32_t)buf[i] << 8) | buf[i + 1]);
    }
    if (i < len) {
        sum += (uint32_t)((uint32_t)buf[i] << 8);
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

/** Take the network lock: a no-op, since no interrupt runs in this model. */
uint32_t net_lock(void)
{
    return 0;
}

/** Release the network lock: a no-op. */
void net_unlock(uint32_t flags)
{
    (void)flags;
}

/** Discard a kernel log record. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
}

/** Report whether `ip` is this machine's: the one interface's address, or an
 * address of 127/8. */
int ip_is_local(uint32_t ip)
{
    return ip != 0 && (ip == net_ip_addr || (ip & 0xFF000000u) == 0x7F000000u);
}

/** Return the source address for `dst`: 127.0.0.1 for 127/8, else the
 * interface's address. */
uint32_t ip_source(uint32_t dst)
{
    return (dst & 0xFF000000u) == 0x7F000000u ? 0x7F000001u : net_ip_addr;
}

/** The send context of the model's one processor (ip.h): the first
 * namespace, the model's only one, and no mark. */
struct ip_tx_context *ip_tx_here(void)
{
    static struct ip_tx_context here;

    return &here;
}

/** Record a segment sent from `src`, as ip_tx does. */
int ip_tx_from(uint32_t src, uint32_t dst, uint8_t proto, const uint8_t *payload, uint16_t len,
               uint8_t ttl)
{
    (void)src;
    return ip_tx(dst, proto, payload, len, ttl);
}

#include "compat/svctimer_host.h"
#include "compat/tcp_net.h"

#include "../../rach2/sys/network/tcp/tcp.c"

/* The ephemeral range, which net_core.c defines. */
uint32_t net_port_range = NET_PORT_RANGE_DEFAULT;

/* ---- the cases ---- */

static int fails;

#define CHECK(what, cond)                 \
    do {                                  \
        if (!(cond)) {                    \
            printf("  FAIL: %s\n", what); \
            fails++;                      \
        }                                 \
    } while (0)

#define F_FIN 0x01
#define F_SYN 0x02
#define F_RST 0x04
#define F_ACK 0x10

/* The peer's IPv6 address, 2001:db8::2, beside the model's `model_self6`. */
static const uint8_t peer6[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2};

/* The addresses the rows' connections run between: SELF and PEER, or for
 * the IPv6 row `model_self6` and `peer6`. */
static net_addr_t self_ip, peer_ip;

/** Free every block, forget every segment and callback, set the clock, have
 * every segment acknowledged at once, as the rows expect, and run the
 * connections over IPv4. */
static void reset_all(void)
{
    self_ip = net_addr4(SELF);
    peer_ip = net_addr4(PEER);
    tcp_delack = 0;
    while (tcbs) {
        tcb_free(tcbs);
    }
    n_segs = 0;
    cb_connected = cb_fin = cb_error = cb_closed = cb_accept = unrefs = forget_queues = 0;
    pooled = 0;
    kernel_ticks = 1000;
}

/** One segment from the peer's port to `dport` with `plen` bytes of data,
 * at most 16, offering the window `wnd`, checksummed as it is sent, from
 * `peer_ip` to `self_ip`. */
static void rx_win(uint16_t dport, uint32_t seq, uint32_t ack, uint8_t flags, uint16_t plen,
                   uint16_t wnd)
{
    uint8_t seg[36];

    k_memset(seg, 'x', sizeof(seg));
    write16be(seg + 0, PEER_PORT);
    write16be(seg + 2, dport);
    write32be(seg + 4, seq);
    write32be(seg + 8, ack);
    seg[12] = 0x50;
    seg[13] = flags;
    write16be(seg + 14, wnd);
    write16be(seg + 16, 0);
    write16be(seg + 18, 0);
    write16be(seg + 16, tcp_checksum(peer_ip, self_ip, seg, (uint16_t)(20 + plen)));
    if (peer_ip.family == AF_INET6) {
        tcp6_rx(0, peer_ip.v6, self_ip.v6, seg, (uint16_t)(20 + plen));
    } else {
        tcp_rx(peer_ip.v4, self_ip.v4, seg, (uint16_t)(20 + plen));
    }
}

/** One segment from the peer's port to `dport` with `plen` bytes of data,
 * at most 16, offering a window of 65535. */
static void rx_data(uint16_t dport, uint32_t seq, uint32_t ack, uint8_t flags, uint16_t plen)
{
    rx_win(dport, seq, ack, flags, plen, 65535);
}

/** One segment from the peer's port to `dport`, with no data. */
static void rx(uint16_t dport, uint32_t seq, uint32_t ack, uint8_t flags)
{
    rx_data(dport, seq, ack, flags, 0);
}

/** Open a connection from SELF_PORT to the peer and take its SYN-ACK. */
static struct tcb *open_conn(struct socket *sock, uint32_t peer_seq)
{
    sock_clear(sock);
    sock->type = SOCK_STREAM;
    sock->local_port = SELF_PORT;
    n_segs = 0;
    CHECK("a connection can be opened", tcp_connect(sock, peer_ip, PEER_PORT) == 0);
    rx(SELF_PORT, peer_seq, segs[0].seq + 1, (uint8_t)(F_SYN | F_ACK));
    n_segs = 0;
    return sock->tcb;
}

/** Start an open from SELF_PORT to the peer and return its block in
 * SYN_SENT, with the SYN's sequence in `iss`. */
static struct tcb *start_open(struct socket *sock, uint32_t *iss)
{
    sock_clear(sock);
    sock->type = SOCK_STREAM;
    sock->local_port = SELF_PORT;
    n_segs = 0;
    CHECK("an open can be started", tcp_connect(sock, peer_ip, PEER_PORT) == 0);
    *iss = segs[0].seq;
    n_segs = 0;
    return sock->tcb;
}

/**
 * In SYN_SENT an error about the SYN ends the open with the error, counted
 * in AttemptFails, wakes the socket and sends nothing more, though the
 * retransmission timer's time passes; one about another sequence or another
 * connection's port changes nothing. The time exceeded and the parameter
 * problem a router sends end it too, with EHOSTUNREACH and EPROTO, as
 * Linux's icmp_err_convert maps them.
 */
static void test_syn_sent(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t iss, fails0 = net_mib.tcp_attempt_fails;
    unsigned i;

    reset_all();
    conn = start_open(&sock, &iss);
    tcp_icmp_error(net_addr4(SELF), SELF_PORT, net_addr4(PEER), PEER_PORT, iss + 1000,
                   EHOSTUNREACH);
    tcp_icmp_error(net_addr4(SELF), SELF_PORT + 1, net_addr4(PEER), PEER_PORT, iss, EHOSTUNREACH);
    tcp_icmp_error(net_addr4(SELF), SELF_PORT, net_addr4(PEER), PEER_PORT + 1, iss, EHOSTUNREACH);
    CHECK("an error about another sequence or another connection leaves the open",
          conn->state == TCP_SYN_SENT && conn->so_error == 0 && cb_error == 0);

    tcp_icmp_error(net_addr4(SELF), SELF_PORT, net_addr4(PEER), PEER_PORT, iss, EHOSTUNREACH);
    CHECK("an error about the SYN ends the open with it",
          conn->state == TCP_CLOSED && conn->so_error == EHOSTUNREACH);
    CHECK("and wakes the socket", cb_error == 1 && cb_connected == 0 && cb_fin == 0);
    CHECK("counted in AttemptFails", net_mib.tcp_attempt_fails == fails0 + 1);
    for (i = 0; i < 4 * TICK_HZ; i++) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("and the SYN is not sent again", n_segs == 0);
    tcp_close(&sock);

    reset_all();
    conn = start_open(&sock, &iss);
    tcp_icmp_error(net_addr4(SELF), SELF_PORT, net_addr4(PEER), PEER_PORT, iss, EPROTO);
    CHECK("a parameter problem ends the open with EPROTO",
          conn->state == TCP_CLOSED && conn->so_error == EPROTO);
    tcp_close(&sock);
    reset_all();
}

/**
 * A SYN whose peer's station address is not found: it is sent again after a
 * second, counted in RetransSegs and TCPSynRetrans, and the host unreachable
 * this machine makes at the third second ends the open, so that no SYN
 * follows. A FIN sent again counts in RetransSegs alone.
 */
static void test_no_neighbour(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t iss, syns = net_mib.tcp_syn_retrans, all = net_mib.tcp_retrans_segs;
    unsigned i;

    reset_all();
    conn = start_open(&sock, &iss);
    for (i = 0; i < 2 * TICK_HZ; i++) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("an unanswered SYN is sent again",
          n_segs == 1 && segs[0].flags == F_SYN && segs[0].seq == iss);
    CHECK("counted in TCPSynRetrans and RetransSegs",
          net_mib.tcp_syn_retrans == syns + 1 && net_mib.tcp_retrans_segs == all + 1);
    tcp_icmp_error(net_addr4(SELF), SELF_PORT, net_addr4(PEER), PEER_PORT, iss, EHOSTUNREACH);
    CHECK("the failed search ends the open with EHOSTUNREACH",
          conn->state == TCP_CLOSED && conn->so_error == EHOSTUNREACH);
    tcp_close(&sock);

    reset_all();
    conn = open_conn(&sock, 5000);
    CHECK("the connection is established", conn && conn->state == TCP_ESTABLISHED);
    syns = net_mib.tcp_syn_retrans;
    all = net_mib.tcp_retrans_segs;
    (void)tcp_shutdown(&sock, 0, 1);
    for (i = 0; i < 2 * TICK_HZ; i++) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("a FIN sent again counts in RetransSegs alone",
          net_mib.tcp_retrans_segs > all && net_mib.tcp_syn_retrans == syns);
    tcp_close(&sock);
    reset_all();
}

/**
 * An established connection keeps going after an error about a segment in
 * flight and records it as its soft error, which a timeout reports in place
 * of ETIMEDOUT; an acknowledgement of new data clears it. An error about a
 * sequence already acknowledged records nothing.
 */
static void test_established(void)
{
    static const uint8_t bytes[] = "datadata";
    struct socket sock;
    struct tcb *conn;
    uint32_t una;

    reset_all();
    conn = open_conn(&sock, 5000);
    CHECK("the connection is established", conn && conn->state == TCP_ESTABLISHED);
    CHECK("eight bytes are sent", tcp_send(&sock, bytes, 8, TCP_SEND_PLAIN) == 8);
    una = conn->snd_una;
    CHECK("and are in flight", conn->snd_nxt == una + 8);

    tcp_icmp_error(net_addr4(SELF), SELF_PORT, net_addr4(PEER), PEER_PORT, una - 1, ENETUNREACH);
    CHECK("an error about an acknowledged sequence records nothing", conn->soft_error == 0);
    tcp_icmp_error(net_addr4(SELF), SELF_PORT, net_addr4(PEER), PEER_PORT, una, ENETUNREACH);
    CHECK("an error about data in flight leaves the connection established",
          conn->state == TCP_ESTABLISHED && conn->so_error == 0 && cb_error == 0);
    CHECK("and records the error for a timeout to report", conn->soft_error == ENETUNREACH);
    rx(SELF_PORT, conn->rcv_nxt, una + 8, F_ACK);
    CHECK("an acknowledgement of the data clears it", conn->soft_error == 0);
    tcp_close(&sock);
    reset_all();
}

/**
 * Over IPv6 the same: an error about the SYN ends the open with it, from the
 * address the model chose, and an established connection keeps going after
 * one about data in flight and records it. ICMPv6's errors give TCP the
 * addresses as `net_addr6` makes them, which is how the block holds them.
 */
static void test_ipv6(void)
{
    static const uint8_t bytes[] = "datadata";
    struct socket sock;
    struct tcb *conn;
    uint32_t iss, una;

    reset_all();
    self_ip = net_addr6(model_self6, 0);
    peer_ip = net_addr6(peer6, 0);
    conn = start_open(&sock, &iss);
    CHECK("an IPv6 open sends its SYN",
          conn && conn->state == TCP_SYN_SENT && conn->segs_out == 1 && conn->soft_error == 0);
    tcp_icmp_error(self_ip, SELF_PORT, peer_ip, PEER_PORT, iss + 1000, ENETUNREACH);
    CHECK("an ICMPv6 error about another sequence leaves the open",
          conn->state == TCP_SYN_SENT && conn->so_error == 0);
    tcp_icmp_error(self_ip, SELF_PORT, peer_ip, PEER_PORT, iss, ENETUNREACH);
    CHECK("an ICMPv6 error about the SYN ends the open with it",
          conn->state == TCP_CLOSED && conn->so_error == ENETUNREACH && cb_error == 1);
    tcp_close(&sock);

    reset_all();
    self_ip = net_addr6(model_self6, 0);
    peer_ip = net_addr6(peer6, 0);
    conn = open_conn(&sock, 5000);
    CHECK("an IPv6 connection is established", conn && conn->state == TCP_ESTABLISHED);
    CHECK("and sends eight bytes", tcp_send(&sock, bytes, 8, TCP_SEND_PLAIN) == 8 && n_segs == 1);
    una = conn->snd_una;
    tcp_icmp_error(self_ip, SELF_PORT, peer_ip, PEER_PORT, una, EHOSTUNREACH);
    CHECK("an ICMPv6 error about data in flight leaves it established",
          conn->state == TCP_ESTABLISHED && conn->so_error == 0 && cb_error == 0);
    CHECK("and records the error for a timeout to report", conn->soft_error == EHOSTUNREACH);
    tcp_close(&sock);
    reset_all();
}

/** Run the cases; return 0 when every check passes and 1 otherwise. */
int main(void)
{
    test_syn_sent();
    test_no_neighbour();
    test_established();
    test_ipv6();
    if (fails == 0) {
        printf("tcp_icmp_hosttest: PASS\n");
    }
    return fails != 0;
}
