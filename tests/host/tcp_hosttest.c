/*
 * tcp_hosttest.c: the TCP state machine, driven segment by segment.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: rach2/sys/network/tcp/rcvwnd.c rach2/sys/network/tcp/tcpbuf.c
 * host-deps: rach2/sys/network/tcp/tcpjoin.c
 * host-deps: rach2/sys/network/socket/address.c rach2/sys/network/ip6/addr6.c
 * host-deps: tests/host/compat/kheap_host.c
 * host-deps: tests/host/compat/pressure_host.c
 *
 * A guest can make this stack open a connection and carry bytes, and the
 * network suites do. What it cannot make happen on demand is the rest: a
 * segment that arrives twice, a segment that arrives out of order, a hole in
 * the sequence space, a peer that stops acknowledging until the retransmission
 * gives up, a window that closes and reopens, a segment for a port nobody
 * listens on, and a driver that fails to send. Those are the cases
 * here, driven directly against `tcp.c` with the layer under it replaced by a
 * recorder that keeps every segment `ip_tx` would have sent, and the layer
 * above it by one that records every callback.
 *
 * The clock is a variable, so retransmission timeouts that take a minute on a
 * real machine take no time here.
 *
 * The file is included, not linked, so each case can put the table back to its
 * initial state; the kernel has one boot per run and needs no such thing.
 * host-deps: rach2/sys/tick.c
 * host-deps: rach2/sys/lib/rbtree.c tests/host/compat/svctimer_host.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/atomic_host.c
 * host-deps: rach2/sys/network/net_hook.c tests/host/compat/net_beside_none.c
 * host-deps: tests/host/compat/current_none.c
 */

extern int printf(const char *fmt, ...);
extern void *malloc(unsigned long n);
extern unsigned long kheap_host_largest; /* kheap_host.c: the largest kmalloc granted */
extern long kheap_host_pages_left;       /* and the page requests granted, or -1 */
extern long kheap_host_fail_in;          /* and the kmalloc that fails, counted down, or 0 */

/* The kernel headers define the fixed-width types themselves. */
#include "../../rach2/sys/lib/kerrno.h"
#include "../../rach2/sys/lib/kstring.h"
#include "../../rach2/sys/network/tcp/tcp.h"
#include "../../rach2/sys/network/driver/netdev.h"
#include "../../rach2/sys/network/ip/ip.h"
#include "../../rach2/sys/network/socket/socket.h"

/* ---- the clock, and the layers above and below ---- */

volatile uint64_t kernel_ticks;

/* Microseconds the clock below is ahead of the tick, for a row that needs
 * two moments within one tick; such a row sets it back to 0. */
static uint32_t clock_us_ahead;

/**
 * Return the microsecond clock TCP times its round trips by, for `ss -i`:
 * TICK_US to a tick, and `clock_us_ahead` more.
 */
uint32_t timer_now_us(void)
{
    return (uint32_t)(kernel_ticks * TICK_US) + clock_us_ahead;
}

#define MAX_SEGS 64

static struct {
    uint32_t dst;
    uint8_t proto;
    uint16_t len;
    uint8_t data[128];
} segs[MAX_SEGS];                  /* the first MAX_SEGS segments ip_tx sent */
static unsigned n_segs;            /* the segments sent, MAX_SEGS and past it */
static const struct netns *seg_ns; /* the namespace the last was sent in */

static unsigned cb_connected, cb_fin, cb_error, cb_closed, cb_writable, cb_deliver, cb_accept;
static unsigned delivered_bytes; /* delivered in order or released */
static unsigned held_bytes;      /* kept past a hole */

/* How many transmits go through before the driver refuses, how many it
 * refuses then, and with which error: a full ring's -ENOBUFS, or a
 * permanent one. */
static int ip_tx_accept;
static int ip_tx_refuse;
static int ip_tx_refuse_err = -ENOBUFS;

/* The stream as sent, put back together by sequence number from every
 * segment's whole payload, so a byte copied from the wrong place in the
 * ring shows wherever it lies in a segment. */
#define STREAM_MAX 80000
static uint8_t stream_got[STREAM_MAX];
static uint32_t stream_base; /* the sequence number of stream_got[0] */
static int stream_on;        /* nonzero while ip_tx fills stream_got */
uint32_t read32be(const uint8_t *p);

/**
 * Record a segment sent, unless the driver model fails it: after
 * `ip_tx_accept` transmits, the next `ip_tx_refuse` fail with
 * `ip_tx_refuse_err`. While `stream_on` is set, a TCP segment's payload is also
 * put in `stream_got` at its offset from `stream_base`. Returns 0 for a segment
 * sent.
 */
int ip_tx(uint32_t dst, uint8_t proto, const uint8_t *payload, uint16_t len, uint8_t ttl)
{
    unsigned i;

    (void)ttl;

    if (ip_tx_accept > 0) {
        ip_tx_accept--;
    } else if (ip_tx_refuse > 0) {
        ip_tx_refuse--;
        return ip_tx_refuse_err;
    }
    if (stream_on && proto == 6) {
        uint32_t off = read32be(payload + 4) - stream_base;
        uint32_t hdr = (uint32_t)(payload[12] >> 4) * 4u, n = (uint32_t)len - hdr;

        if (off + n <= STREAM_MAX) {
            for (i = 0; i < n; i++) {
                stream_got[off + i] = payload[hdr + i];
            }
        }
    }
    if (n_segs < MAX_SEGS) {
        segs[n_segs].dst = dst;
        segs[n_segs].proto = proto;
        segs[n_segs].len = len;
        for (i = 0; i < len && i < sizeof(segs[0].data); i++) {
            segs[n_segs].data[i] = payload[i];
        }
    }
    n_segs++;
    seg_ns = ip_ns;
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

/** Count a report of freed send-ring space. */
void socket_tcp_writable(struct socket *sock)
{
    (void)sock;
    cb_writable++;
}

/** Take and count all `len` bytes delivered in order. */
uint16_t socket_tcp_deliver(struct socket *sock, const uint8_t *data, uint16_t len)
{
    (void)sock;
    (void)data;
    cb_deliver++;
    delivered_bytes += len;
    return len;
}

/** Take and count all `len` bytes that arrived past a hole. */
uint16_t socket_tcp_hold(struct socket *sock, uint32_t offset, const uint8_t *data, uint16_t len)
{
    (void)sock;
    (void)offset;
    (void)data;
    held_bytes += len;
    return len;
}

/** Count `n` held bytes made readable as delivered. */
void socket_tcp_release(struct socket *sock, uint32_t n)
{
    (void)sock;
    delivered_bytes += n;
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

/** Release a socket: a no-op. */
void socket_unref(struct socket *sock)
{
    (void)sock;
}

/* A passive open's socket, from a pool of four, which the listener rows
   need no more of. */
static struct socket sock_pool[4];
static unsigned sock_pooled; /* the sockets of the pool given out */

/**
 * Return the next socket of the pool, cleared, of type `type` and with one
 * reference, or NULL when the pool is used up.
 */
struct socket *socket_alloc(int type)
{
    struct socket *s;

    if (sock_pooled >= sizeof(sock_pool) / sizeof(sock_pool[0])) {
        return (struct socket *)0;
    }
    s = &sock_pool[sock_pooled++];
    k_memset(s, 0, sizeof(*s));
    s->rcvbuf = tcp_rmem[1];
    s->sndbuf = tcp_wmem[1];
    s->type = type;
    s->refcount = 1;
    return s;
}

uint32_t net_ip_addr = 0x0A00020Fu; /* 10.0.2.15 */

/**
 * Read the big-endian 16-bit field at `p`.
 *
 * This and the three functions after it are the byte-order helpers of
 * net_core.c, written out here rather than bringing in the stack's bring-up,
 * which shares their file.
 */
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

/**
 * Return the Internet checksum of `len` bytes at `buf`: the IP header checksum,
 * which `tcp_checksum` reuses for the pseudo-header. Its own file, ip.c, would
 * bring the whole IP layer with it.
 */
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

/* The interrupt flag net_lock saves and clears. */
static uint32_t irq_enabled = 1;

/** Take the network lock: clear `irq_enabled` and return what it was. */
uint32_t net_lock(void)
{
    uint32_t flags = irq_enabled;

    irq_enabled = 0;
    return flags;
}

/** Release the network lock: put back the interrupt flag `flags`. */
void net_unlock(uint32_t flags)
{
    irq_enabled = flags;
}

/** Discard a kernel log record. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
}

/**
 * Report whether `ip` is the machine's: the one interface's address, which
 * every case here is written against, or an address of 127/8.
 */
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

/** Send a segment from `src`, as ip_tx does. */
int ip_tx_from(uint32_t src, uint32_t dst, uint8_t proto, const uint8_t *payload, uint16_t len,
               uint8_t ttl)
{
    (void)src;
    return ip_tx(dst, proto, payload, len, ttl);
}

/**
 * Return a constant in place of the kernel's random words, from which `tcp.c`
 * draws the key of its initial sequence numbers. Every case reads a
 * connection's number from the segment that has it, so any key serves;
 * tcp_reset_hosttest.c checks the numbers themselves.
 */
uint32_t krandom_u32(void)
{
    return 0x52414348u;
}

#include "compat/svctimer_host.h"
#include "compat/tcp_net.h"

static unsigned loop_drains; /* the drains of the loopback after a timer's work */

/** Count a drain: the test's segments reach no loopback. */
static void count_drain(void)
{
    loop_drains++;
}

#include "../../rach2/sys/network/tcp/tcp.c"

/* The ephemeral range, which net_core.c defines and a row moves. */
uint32_t net_port_range = NET_PORT_RANGE_DEFAULT;

/* Linux's default range, 32768 to 60999, which the rows assume unless they
 * move it. */
#define RANGE_LOW  32768u
#define RANGE_HIGH 60999u

/* ---- the cases ---- */

static int fails;

#define CHECK(what, cond)                 \
    do {                                  \
        if (!(cond)) {                    \
            printf("  FAIL: %s\n", what); \
            fails++;                      \
        }                                 \
    } while (0)

#define PEER      0x0A000202u /* 10.0.2.2 */
#define TCP_PROTO 6

/* The flags in a segment this test builds or reads. */
#define F_FIN 0x01
#define F_SYN 0x02
#define F_RST 0x04
#define F_PSH 0x08
#define F_ACK 0x10
#define F_URG 0x20

/* Whether the peer sends timestamps, which reset_all ends, and those of its
   next segment: its own clock, and the last value of this side's it echoes. */
static int peer_ts;
static uint32_t peer_tsval;
static uint32_t peer_tsecr;

/** Free every control block, forget every segment and callback, set the
 * clock to tick 1000, and have every segment acknowledged at once, which
 * the rows count on; the delayed acknowledgement's rows turn it on. */
static void reset_all(void)
{
    peer_ts = 0;
    tcp_timestamps = 1;
    tcp_delack = 0;
    tcp_ack_batch = 0;
    n_segs = 0;
    cb_connected = cb_fin = cb_error = cb_closed = cb_writable = cb_deliver = cb_accept = 0;
    delivered_bytes = 0;
    kernel_ticks = 1000;
    net_port_range = NET_PORT_RANGE_DEFAULT;
    while (tcbs) {
        tcb_free(tcbs);
    }
}

/* The MSS option a peer's SYN has, as a real peer's does; a row sets it
   lower to see the stack keep to it. */
static uint16_t peer_mss = TCP_MSS;
/* The window scale option a peer's SYN has, or -1 for none, as every row but
   window_scale_rows has it. */
static int peer_wscale = -1;
/* Whether a peer's SYN permits selective acknowledgements. */
static int peer_sack = 0;
/* The words of NOP options a segment without SYN carries, as a peer's SACK
   blocks come and go. */
static int peer_nops = 0;
/* The SACK blocks, pairs of start and end, a segment without SYN carries,
   at most three, as a peer that holds data past a hole reports it. */
static uint32_t peer_sacks[6];
static unsigned peer_sack_n = 0;
/* The urgent pointer of a segment with F_URG. */
static uint16_t peer_urg = 0;
/* Whether the next segment's last byte is changed on the way, after its
   checksum was computed. */
static int peer_spoiled = 0;

/**
 * Give this stack a segment from the peer's port `sport` to `dport`, with the
 * numbers `seq` and `ack`, `flags`, `window` and the `plen` bytes of `payload`.
 * A SYN has the MSS option of `peer_mss`, the window scale of `peer_wscale`
 * unless it is -1, and the SACK-permitted option when `peer_sack` is set;
 * any other segment has `peer_nops` words of NOP options, then the
 * `peer_sack_n` SACK blocks of `peer_sacks` behind two NOPs. Every segment has
 * the timestamps `peer_tsval` and `peer_tsecr` last when `peer_ts` is set.
 * F_URG gives it the urgent pointer `peer_urg`. `peer_spoiled` changes its last
 * byte on the way, for this segment alone.
 *
 * The checksum is computed as the sender computes it: the receiver verifies it
 * and drops a segment with a wrong one, and every case would then be checking
 * that.
 */
static void rx(uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack, uint8_t flags,
               uint16_t window, const char *payload, uint16_t plen)
{
    uint8_t seg[60 + TCP_MSS];
    uint16_t hdr = 20;
    unsigned i;

    write16be(seg + 0, sport);
    write16be(seg + 2, dport);
    write32be(seg + 4, seq);
    write32be(seg + 8, ack);
    seg[12] = 0x50; /* five words of header */
    seg[13] = flags;
    write16be(seg + 14, window);
    write16be(seg + 16, 0);
    write16be(seg + 18, (flags & F_URG) ? peer_urg : 0);
    if (flags & F_SYN) {
        seg[12] = 0x60;
        seg[20] = 2;
        seg[21] = 4;
        write16be(seg + 22, peer_mss);
        hdr = 24;
    }
    if ((flags & F_SYN) && peer_wscale >= 0) {
        seg[12] = 0x70;
        seg[24] = 1;
        seg[25] = 3;
        seg[26] = 3;
        seg[27] = (uint8_t)peer_wscale;
        hdr = 28;
    }
    if ((flags & F_SYN) && peer_sack) {
        seg[hdr] = 1;
        seg[hdr + 1] = 1;
        seg[hdr + 2] = 4;
        seg[hdr + 3] = 2;
        hdr = (uint16_t)(hdr + 4);
        seg[12] = (uint8_t)((hdr / 4) << 4);
    }
    if (!(flags & F_SYN) && peer_nops > 0) {
        for (i = 0; i < 4u * (unsigned)peer_nops; i++) {
            seg[hdr + i] = 1;
        }
        hdr = (uint16_t)(hdr + 4 * peer_nops);
        seg[12] = (uint8_t)((hdr / 4) << 4);
    }
    if (!(flags & F_SYN) && peer_sack_n > 0) {
        seg[hdr] = 1;
        seg[hdr + 1] = 1;
        seg[hdr + 2] = 5;
        seg[hdr + 3] = (uint8_t)(2 + 8 * peer_sack_n);
        for (i = 0; i < 2 * peer_sack_n; i++) {
            write32be(seg + hdr + 4 + 4 * i, peer_sacks[i]);
        }
        hdr = (uint16_t)(hdr + 4 + 8 * peer_sack_n);
        seg[12] = (uint8_t)((hdr / 4) << 4);
    }
    if (peer_ts) {
        seg[hdr] = 1;
        seg[hdr + 1] = 1;
        seg[hdr + 2] = 8;
        seg[hdr + 3] = 10;
        write32be(seg + hdr + 4, peer_tsval);
        write32be(seg + hdr + 8, peer_tsecr);
        hdr = (uint16_t)(hdr + 12);
        seg[12] = (uint8_t)((hdr / 4) << 4);
    }
    for (i = 0; i < plen; i++) {
        seg[hdr + i] = (uint8_t)payload[i];
    }
    write16be(seg + 16,
              tcp_checksum(net_addr4(PEER), net_addr4(net_ip_addr), seg, (uint16_t)(hdr + plen)));
    seg[hdr + plen - 1] ^= (uint8_t)peer_spoiled;
    peer_spoiled = 0;
    tcp_rx(PEER, net_ip_addr, seg, (uint16_t)(hdr + plen));
}

/**
 * Return the flags of the segment this stack sent last, or 0 when none is
 * recorded.
 */
static uint8_t last_flags(void)
{
    if (n_segs == 0 || n_segs > MAX_SEGS) {
        return 0;
    }
    return segs[n_segs - 1].data[13];
}

/**
 * Open a connection to the peer's `port` and complete the handshake with a
 * 65535 window. `*peer_seq` is the peer's initial sequence number and is set
 * past its SYN; `*lport` gets the local port. Returns the control block.
 */
static struct tcb *open_conn(struct socket *sock, uint16_t port, uint32_t *peer_seq,
                             uint16_t *lport)
{
    struct tcb *conn;
    uint32_t iss;

    sock_clear(sock);
    n_segs = 0;
    CHECK("a connection can be opened", tcp_connect(sock, net_addr4(PEER), port) == 0);
    conn = sock->tcb;
    iss = read32be(segs[0].data + 4);
    *lport = read16be(segs[0].data + 0);
    rx(port, *lport, *peer_seq, iss + 1, (uint8_t)(F_SYN | F_ACK), 65535, (const char *)0, 0);
    (*peer_seq)++;
    n_segs = 0;
    return conn;
}

/**
 * Grow a connection's congestion window to `want` bytes: 40000 bytes are
 * offered and every segment is acknowledged on its own, each acknowledgement
 * adding a segment to the window, and what remains is acknowledged whole at the
 * end, so the ring is empty and nothing is in flight.
 */
static void grow_window(struct socket *sock, struct tcb *conn, uint16_t port, uint16_t lport,
                        uint32_t peer_seq, uint32_t want)
{
    static uint8_t bytes[40000];
    unsigned k = 0;

    n_segs = 0;
    CHECK("the ring takes 40000 bytes to grow the window",
          tcp_send(sock, bytes, (int)sizeof(bytes), TCP_SEND_PLAIN) == (int)sizeof(bytes));
    while (conn->cwnd < want && k < n_segs && k < MAX_SEGS) {
        uint32_t end = read32be(segs[k].data + 4) + (segs[k].len - TCP_HDR_SIZE);

        rx(port, lport, peer_seq, end, F_ACK, 65535, (const char *)0, 0);
        k++;
    }
    while (conn->send_head != conn->send_tail || conn->snd_una != conn->snd_nxt) {
        rx(port, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    }
    CHECK("the window grew as asked", conn->cwnd >= want);
    n_segs = 0;
}

/**
 * Check that tcp_send rejects a missing socket or connection, a negative length
 * and a closed connection; takes zero bytes, nothing into a full ring, and data
 * in ESTABLISHED and CLOSE_WAIT; and puts the interrupt flag back each time,
 * enabled or not.
 */
static void test_send_checks(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 5000;
    uint16_t lport;
    uint32_t enabled;
    const uint8_t byte = 'x';

    reset_all();
    conn = open_conn(&sock, 80, &peer_seq, &lport);
    for (enabled = 0; enabled <= 1; enabled++) {
        struct socket empty;

        irq_enabled = enabled;
        sock_clear(&empty);
        CHECK("send rejects a missing socket", tcp_send(NULL, &byte, 1, TCP_SEND_PLAIN) == -1);
        CHECK("missing socket restores interrupt state", irq_enabled == enabled);
        CHECK("send rejects a missing connection",
              tcp_send(&empty, &byte, 1, TCP_SEND_PLAIN) == -1);
        CHECK("missing connection restores interrupt state", irq_enabled == enabled);
        CHECK("send rejects a negative length", tcp_send(&sock, &byte, -1, TCP_SEND_PLAIN) == -1);
        CHECK("negative length restores interrupt state", irq_enabled == enabled);
        conn->state = TCP_CLOSED;
        CHECK("send rejects a closed connection", tcp_send(&sock, &byte, 1, TCP_SEND_PLAIN) == -1);
        CHECK("closed connection restores interrupt state", irq_enabled == enabled);
        conn->state = TCP_ESTABLISHED;
        CHECK("send accepts zero bytes", tcp_send(&sock, &byte, 0, TCP_SEND_PLAIN) == 0);
        CHECK("zero length restores interrupt state", irq_enabled == enabled);
        conn->send_tail = conn->send_ack + (uint32_t)sock.sndbuf;
        CHECK("send returns zero for a full ring", tcp_send(&sock, &byte, 1, TCP_SEND_PLAIN) == 0);
        CHECK("full ring restores interrupt state", irq_enabled == enabled);
        conn->send_tail = conn->send_ack;
        CHECK("send accepts established data", tcp_send(&sock, &byte, 1, TCP_SEND_PLAIN) == 1);
        CHECK("established send restores interrupt state", irq_enabled == enabled);
        rx(80, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, NULL, 0);
        conn->state = TCP_CLOSE_WAIT;
        CHECK("send accepts close-wait data", tcp_send(&sock, &byte, 1, TCP_SEND_PLAIN) == 1);
        CHECK("close-wait send restores interrupt state", irq_enabled == enabled);
        rx(80, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, NULL, 0);
        conn->state = TCP_ESTABLISHED;
    }
    reset_all();
}

/**
 * What arrives while a call has the socket waits for the call's end: data and a
 * reset change nothing, are neither delivered nor answered, and leave the
 * call's own send as it was; the end then delivers the data and closes the
 * connection, in the order they came.
 */
static void test_send_owned(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 5000;
    uint16_t lport;
    const uint8_t byte = 'x', data[3] = {'a', 'b', 'c'};

    reset_all();
    conn = open_conn(&sock, 80, &peer_seq, &lport);
    model_owned = 1;
    rx(80, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, data, sizeof(data));
    rx(80, lport, peer_seq + sizeof(data), conn->snd_nxt, F_RST, 65535, NULL, 0);
    CHECK("what comes for a socket a call has waits",
          conn->state == TCP_ESTABLISHED && conn->rcv_nxt == peer_seq && n_segs == 0);
    CHECK("the call's own send goes out",
          tcp_send(&sock, &byte, 1, TCP_SEND_PLAIN) == 1 && n_segs == 1);
    model_release(&sock);
    CHECK("the call's end takes the data and then the reset",
          conn->rcv_nxt == peer_seq + sizeof(data) && sock.tcb == conn &&
              conn->state == TCP_CLOSED && conn->so_error == ECONNRESET);
    reset_all();
}

/**
 * A network namespace that ends between a socket's close and what was left for
 * the socket is named by nothing after it. A segment left for a connection the
 * close has freed, as one with data unread is, ends there, with no answer, as
 * Linux drops what waited for a socket in TCP_CLOSE; one left for a connection
 * that finishes its close is taken in the namespace the block was moved to.
 */
static void test_late_ns_gone(void)
{
    static const char gone; /* stands for the namespace sockets are moved to */
    const struct netns *to = (const struct netns *)&gone;
    int unread;

    for (unread = 0; unread <= 1; unread++) {
        struct socket sock;
        struct netns *ns = kmalloc(64);
        struct tcb *conn;
        uint32_t peer_seq = 5000;
        uint16_t lport;

        reset_all();
        conn = open_conn(&sock, 80, &peer_seq, &lport);
        tcb_hold(conn);
        conn->ns = ns;
        conn->recv_tail = conn->recv_head + 4u * (uint32_t)unread;
        ip_ns = ns;
        model_owned = 1;
        rx(80, lport, peer_seq, conn->snd_nxt, (uint8_t)(F_FIN | F_ACK), 65535, NULL, 0);
        ip_ns = NULL;
        CHECK("the peer's FIN waits for the close", conn->state == TCP_ESTABLISHED && n_segs == 0);
        tcp_close(&sock);
        CHECK("which frees the block when data is unread and else keeps it",
              conn->in_use == !unread && n_segs == 1 && seg_ns == ns);
        tcp_ns_gone(ns, to);
        n_segs = 0;
        seg_ns = NULL;
        model_release(&sock);
        if (unread) {
            CHECK("a segment left for a freed block draws nothing", n_segs == 0 && !seg_ns);
        } else {
            CHECK("one left for a block that stays is answered in the block's new namespace",
                  conn->state == TCP_CLOSING && n_segs == 1 && seg_ns == to);
        }
        kfree(ns);
        tcb_put(conn);
    }
    reset_all();
}

/**
 * On the open connection `conn` from local port `lport` to the peer's port 80,
 * whose next byte is `peer_seq`, with this side's initial sequence number
 * `iss`: a segment past a hole is kept but not delivered, and the
 * acknowledgement still names the byte the receiver is waiting for; the segment
 * that fills the hole is delivered with the one kept after it, and the
 * acknowledgement covers both; and a resend that starts before the byte awaited
 * and runs past it delivers only the new bytes. Returns the peer's next byte
 * after them.
 */
static uint32_t hole_rows(struct tcb *conn, uint16_t lport, uint32_t peer_seq, uint32_t iss)
{
    cb_deliver = 0;
    delivered_bytes = 0;
    held_bytes = 0;
    n_segs = 0;
    rx((uint16_t)80, lport, peer_seq + 4, iss + 1, (uint8_t)(F_ACK | F_PSH), 4096, "ijkl", 4);
    CHECK("a segment past a hole is kept and not delivered",
          delivered_bytes == 0 && held_bytes == 4);
    CHECK("and the acknowledgement still asks for the hole",
          n_segs >= 1 && read32be(segs[n_segs - 1].data + 8) == peer_seq);

    cb_deliver = 0;
    delivered_bytes = 0;
    n_segs = 0;
    rx((uint16_t)80, lport, peer_seq, iss + 1, (uint8_t)(F_ACK | F_PSH), 4096, "efgh", 4);
    CHECK("the segment that fills the hole is delivered with the one kept after it",
          delivered_bytes == 8);
    CHECK("and the acknowledgement covers both",
          n_segs >= 1 && read32be(segs[n_segs - 1].data + 8) == peer_seq + 8);
    peer_seq += 8;

    delivered_bytes = 0;
    rx((uint16_t)80, lport, peer_seq - 2, iss + 1, (uint8_t)(F_ACK | F_PSH), 4096, "klmn", 4);
    CHECK("a segment that overlaps the data taken delivers only what is new",
          delivered_bytes == 2 && conn->rcv_nxt == peer_seq + 2);
    return peer_seq + 2;
}

/**
 * Check that a peer whose SYN asks for smaller segments, as one behind a PPPoE
 * line's router does, gets no segment larger than it asked for, and that the
 * first burst is four of them.
 */
static void peer_mss_row(void)
{
    struct socket sock;
    uint32_t iss, peer_seq = 8000;
    uint16_t lport;
    static uint8_t bytes[8000];
    unsigned j, oversize = 0;

    reset_all();
    sock_clear(&sock);
    CHECK("a connection to a peer of a smaller MSS can be opened",
          tcp_connect(&sock, net_addr4(PEER), 87) == 0);
    iss = read32be(segs[0].data + 4);
    lport = read16be(segs[0].data + 0);
    peer_mss = 1400;
    rx((uint16_t)87, lport, peer_seq, iss + 1, (uint8_t)(F_SYN | F_ACK), 65535, (const char *)0, 0);
    peer_mss = TCP_MSS;
    n_segs = 0;
    CHECK("the ring takes 8000 bytes",
          tcp_send(&sock, bytes, (int)sizeof(bytes), TCP_SEND_PLAIN) == 8000);
    for (j = 0; j < n_segs && j < MAX_SEGS; j++) {
        if (segs[j].len - TCP_HDR_SIZE > 1400) {
            oversize++;
        }
    }
    CHECK("the first burst is four segments of the peer's size",
          n_segs == 4 && oversize == 0 && segs[0].len - TCP_HDR_SIZE == 1400);
}

/**
 * Check that a router's report that a segment in flight was too big for a link
 * of 1480 bytes shrinks the connection's segments to 1440 and sends the oldest
 * again at that size, and that a report for a sequence number not in flight, or
 * one that would make them larger, changes nothing. `tcp_in_flight`, which ICMP
 * asks before it lowers the shared path MTU, gives the same answers.
 */
static void path_mtu_row(void)
{
    struct socket sock;
    uint32_t iss;
    uint16_t lport;
    static uint8_t bytes[4000];

    reset_all();
    sock_clear(&sock);
    CHECK("a connection for the path MTU can be opened",
          tcp_connect(&sock, net_addr4(PEER), 89) == 0);
    iss = read32be(segs[0].data + 4);
    lport = read16be(segs[0].data + 0);
    rx((uint16_t)89, lport, 5000, iss + 1, (uint8_t)(F_SYN | F_ACK), 65535, (const char *)0, 0);
    n_segs = 0;
    CHECK("it sends 4000 bytes",
          tcp_send(&sock, bytes, (int)sizeof(bytes), TCP_SEND_PLAIN) == 4000);
    CHECK("in segments of 1460", n_segs >= 1 && segs[0].len - TCP_HDR_SIZE == TCP_MSS);
    CHECK("a sequence past what was sent is not in flight",
          !tcp_in_flight(net_addr4(net_ip_addr), lport, net_addr4(PEER), 89, iss + 1 + 8000u));
    CHECK("the SYN's sequence, acknowledged, is not in flight",
          !tcp_in_flight(net_addr4(net_ip_addr), lport, net_addr4(PEER), 89, iss));
    CHECK("another port's sequence is not in flight",
          !tcp_in_flight(net_addr4(net_ip_addr), (uint16_t)(lport + 1), net_addr4(PEER), 89,
                         iss + 1));
    CHECK("the oldest unacknowledged byte is in flight",
          tcp_in_flight(net_addr4(net_ip_addr), lport, net_addr4(PEER), 89, iss + 1));
    tcp_path_mtu(net_ip_addr, PEER, lport, 89, iss + 1 + 8000u, 1480);
    CHECK("a report for a sequence number not in flight changes nothing",
          sock.tcb->snd_mss == TCP_MSS);
    tcp_path_mtu(net_ip_addr, PEER, lport, 89, iss + 1, 1600);
    CHECK("a report of a larger MTU changes nothing", sock.tcb->snd_mss == TCP_MSS);
    n_segs = 0;
    tcp_path_mtu(net_ip_addr, PEER, lport, 89, iss + 1, 1480);
    CHECK("a report for a segment in flight shrinks the segments to the link",
          sock.tcb->snd_mss == 1440);
    CHECK("and sends the oldest again at that size", n_segs >= 1 &&
                                                         read32be(segs[0].data + 4) == iss + 1 &&
                                                         segs[0].len - TCP_HDR_SIZE == 1440);
}

/**
 * Check a connection whose SYN offers a window scale: a peer that answers with
 * a scale of its own gets windows scaled both ways, and one that answers
 * without gets neither, and never more than 65535 offered.
 */
static void window_scale_rows(void)
{
    struct socket sock;
    uint32_t iss;
    uint16_t lport;
    int scale;

    for (scale = 7; scale >= -1; scale -= 8) {
        reset_all();
        sock_clear(&sock);
        CHECK("a connection that scales its window can be opened",
              tcp_connect(&sock, net_addr4(PEER), 88) == 0);
        CHECK("and its SYN offers the scale of the 32 MiB its receive buffer may grow to",
              segs[0].len == 44 && segs[0].data[25] == 3 && segs[0].data[27] == 10 &&
                  read16be(segs[0].data + 14) == 65535);
        iss = read32be(segs[0].data + 4);
        lport = read16be(segs[0].data + 0);
        peer_wscale = scale;
        rx((uint16_t)88, lport, 3000, iss + 1, (uint8_t)(F_SYN | F_ACK), 1000, (const char *)0, 0);
        peer_wscale = -1;
        CHECK("the SYN's window is not scaled", sock.tcb->snd_wnd == 1000);
        n_segs = 0;
        rx((uint16_t)88, lport, 3001, iss + 1, F_ACK, 1000, (const char *)0, 0);
        if (scale > 0) {
            CHECK("a scaling peer's window is its field times its scale",
                  sock.tcb->snd_wnd == 1000u << scale);
        } else {
            CHECK("a peer that does not scale gives its field as it is",
                  sock.tcb->snd_wnd == 1000u);
        }
        rx((uint16_t)88, lport, 3001, iss + 1, (uint8_t)(F_ACK | F_PSH), 1000, "data", 4);
        CHECK("and the acknowledgement offers the ring, which the stub delivery leaves empty, at "
              "this side's scale, or 65535",
              n_segs >= 1 &&
                  read16be(segs[n_segs - 1].data + 14) == (scale > 0 ? 65536u >> 10 : 65535u));
    }
}

/**
 * Return the option of kind `kind` in the segment this stack sent, `seg` of
 * `len` bytes, or NULL when it has none.
 */
static const uint8_t *sent_option(const uint8_t *seg, uint16_t len, uint8_t kind)
{
    uint16_t hdr = (uint16_t)((seg[12] >> 4) * 4), i = 20;

    while (i < hdr && i < len && seg[i] != 0) {
        if (seg[i] == 1) {
            i++;
            continue;
        }
        if (seg[i] == kind) {
            return seg + i;
        }
        if (i + 1u >= hdr || seg[i + 1] < 2) {
            break;
        }
        i = (uint16_t)(i + seg[i + 1]);
    }
    return 0;
}

/**
 * Return 1 when the acknowledgement sent last names the SACK blocks `want`, `n`
 * pairs of start and end, in that order, and nothing else; else 0.
 */
static int sacks_are(const uint32_t *want, unsigned n)
{
    const uint8_t *o;
    unsigned k;

    if (n_segs == 0) {
        return 0;
    }
    o = sent_option(segs[n_segs - 1].data, segs[n_segs - 1].len, 5);
    if (n == 0) {
        return o == 0;
    }
    if (!o || o[1] != 2 + 8 * n) {
        return 0;
    }
    for (k = 0; k < 2 * n; k++) {
        if (read32be(o + 2 + 4 * k) != want[k]) {
            return 0;
        }
    }
    return 1;
}

/** Return the control block of a socket a row opened. */
static struct tcb *conn_of(struct socket *sock)
{
    return sock->tcb;
}

/**
 * Check selective acknowledgements: this side's SYN permits them, and with a
 * peer whose SYN did too, an acknowledgement sent while data past a hole is
 * held names that data, the blocks of the segments that came last first,
 * newest first, until the holes are filled; a hundred holes at a time have a
 * range each, and a segment past a table already full is not named; a peer
 * that did not permit them gets none, and a listener's answer permits them
 * only to a SYN that did.
 */
static void sack_rows(void)
{
    struct socket sock, lsock;
    uint32_t iss, p = 4000, want[8];
    uint16_t lport;
    int sacking, k;

    for (sacking = 1; sacking >= 0; sacking--) {
        reset_all();
        sock_clear(&sock);
        CHECK("a connection to try selective acknowledgements can be opened",
              tcp_connect(&sock, net_addr4(PEER), 89) == 0);
        CHECK("and its SYN permits them", sent_option(segs[0].data, segs[0].len, 4) != 0);
        iss = read32be(segs[0].data + 4);
        lport = read16be(segs[0].data + 0);
        peer_sack = sacking;
        rx((uint16_t)89, lport, p, iss + 1, (uint8_t)(F_SYN | F_ACK), 65535, (const char *)0, 0);
        peer_sack = 0;
        n_segs = 0;
        rx((uint16_t)89, lport, p + 11, iss + 1, F_ACK, 65535, "late1", 5);
        want[0] = p + 11;
        want[1] = p + 16;
        CHECK(sacking ? "a segment past a hole is named in the acknowledgement"
                      : "a peer that did not permit them is sent none",
              sacks_are(want, sacking ? 1 : 0));
        if (!sacking) {
            break;
        }
        rx((uint16_t)89, lport, p + 31, iss + 1, F_ACK, 65535, "late2", 5);
        want[0] = p + 31;
        want[1] = p + 36;
        want[2] = p + 11;
        want[3] = p + 16;
        CHECK("the block of the segment that came last is named first", sacks_are(want, 2));
        rx((uint16_t)89, lport, p + 1, iss + 1, F_ACK, 65535, "0123456789", 10);
        want[0] = p + 31;
        want[1] = p + 36;
        CHECK("a filled hole is no longer named",
              read32be(segs[n_segs - 1].data + 8) == p + 16 && sacks_are(want, 1));
        rx((uint16_t)89, lport, p + 16, iss + 1, F_ACK, 65535, "abcdefghijklmno", 15);
        CHECK("and with every hole filled the acknowledgement names nothing",
              read32be(segs[n_segs - 1].data + 8) == p + 36 && sacks_are(want, 0));
        for (k = 0; k < 5; k++) {
            rx((uint16_t)89, lport, p + 46 + 10 * k, iss + 1, F_ACK, 65535, "abcde", 5);
        }
        for (k = 0; k < 4; k++) {
            want[2 * k] = p + 86 - 10 * k;
            want[2 * k + 1] = p + 91 - 10 * k;
        }
        CHECK("the blocks of the last four segments kept are named, the newest first",
              sacks_are(want, 4));
        for (k = 5; k < TCP_OOO_RANGES + 1; k++) {
            n_segs = 0;
            rx((uint16_t)89, lport, p + 46 + 10 * k, iss + 1, F_ACK, 65535, "abcde", 5);
        }
        for (k = 0; k < 4; k++) {
            want[2 * k] = p + 46 + 10 * (uint32_t)(TCP_OOO_RANGES - 1 - k);
            want[2 * k + 1] = want[2 * k] + 5;
        }
        CHECK("a hundred holes at a time have a range each", conn_of(&sock)->ooo_count >= 100);
        CHECK("a segment past a full table is not named, the last one kept is",
              conn_of(&sock)->ooo_count == TCP_OOO_RANGES && sacks_are(want, 4));
    }

    for (sacking = 1; sacking >= 0; sacking--) {
        reset_all();
        sock_clear(&lsock);
        CHECK("a listener for selective acknowledgements", tcp_listen(&lsock, 90) == 0);
        peer_sack = sacking;
        rx(5555, 90, 7000, 0, F_SYN, 65535, (const char *)0, 0);
        peer_sack = 0;
        CHECK(sacking ? "a listener's answer permits them to a SYN that did"
                      : "and not to a SYN that did not",
              n_segs == 1 && (last_flags() & F_SYN) != 0 &&
                  (sent_option(segs[0].data, segs[0].len, 4) != 0) == sacking);
    }
    reset_all();
}

/** Forget the round trips `conn` has timed, which `grow_window` made in no
 * time at all, so that the next one is its least and its smoothed one. */
static void forget_rtt(struct tcb *conn)
{
    conn->min_rtt_us = 0;
    conn->srtt_us = 0;
}

/** Give the connection on the peer's `port` and `lport` an acknowledgement
 * of `ack` with the `n` SACK blocks `blocks`. */
static void rx_sacks(uint16_t port, uint16_t lport, uint32_t peer_seq, uint32_t ack,
                     const uint32_t *blocks, unsigned n)
{
    unsigned k;

    for (k = 0; k < 2 * n; k++) {
        peer_sacks[k] = blocks[k];
    }
    peer_sack_n = n;
    rx(port, lport, peer_seq, ack, F_ACK, 65535, (const char *)0, 0);
    peer_sack_n = 0;
}

/**
 * Check the sender's use of the peer's SACK blocks (RFC 6675): of a burst
 * of ten segments the peer acknowledges the first, a round trip of 20 ms
 * after it went, and reports holding the third and fourth, which begins no
 * recovery, two segments being no more than the duplicates' three less
 * one, so that the hole may come late by a quarter of the round trip; then
 * also the sixth to the tenth,
 * which begins a SACK recovery at once, on the second duplicate, counted in
 * TCPSackRecovery and not in TCPRenoRecovery, with the window the
 * threshold. It sends the two holes again, the second segment and the
 * fifth, each once, in order, counted in TCPFastRetrans, and nothing the
 * peer holds; and the acknowledgement of everything ends it at the
 * threshold.
 */
static void sack_recovery_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 12000, s0, b[4], sack_was, reno_was, fast_was;
    uint16_t lport;
    static uint8_t bytes[10 * TCP_MSS];

    reset_all();
    peer_sack = 1;
    conn = open_conn(&sock, 96, &peer_seq, &lport);
    peer_sack = 0;
    CHECK("a connection whose peer permits SACK", conn->sack_ok);
    grow_window(&sock, conn, 96, lport, peer_seq, 12 * TCP_MSS);
    forget_rtt(conn);
    s0 = conn->snd_una;
    CHECK("a burst of ten segments goes out whole",
          tcp_send(&sock, bytes, (int)sizeof(bytes), TCP_SEND_PLAIN) == (int)sizeof(bytes) &&
              n_segs == 10);
    kernel_ticks += TCP_MS(20);
    rx(96, lport, peer_seq, s0 + TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    sack_was = net_mib.tcp_sack_recovery;
    reno_was = net_mib.tcp_reno_recovery;
    fast_was = net_mib.tcp_fast_retrans;
    n_segs = 0;
    b[0] = s0 + 2 * TCP_MSS;
    b[1] = s0 + 4 * TCP_MSS;
    rx_sacks(96, lport, peer_seq, s0 + TCP_MSS, b, 1);
    CHECK("two segments held past the hole begin no recovery",
          conn->recovering == 0 && n_segs == 0 && conn->sack_count == 1);
    b[2] = s0 + 5 * TCP_MSS;
    b[3] = s0 + 10 * TCP_MSS;
    rx_sacks(96, lport, peer_seq, s0 + TCP_MSS, b, 2);
    CHECK("seven begin a SACK recovery on the second duplicate",
          conn->recovering == TCP_RECOVER_FAST && conn->sack_recovery &&
              net_mib.tcp_sack_recovery == sack_was + 1 && net_mib.tcp_reno_recovery == reno_was);
    CHECK("which sends the two holes again, the second segment and the fifth, in order",
          n_segs == 2 && read32be(segs[0].data + 4) == s0 + TCP_MSS &&
              segs[0].len == TCP_HDR_SIZE + TCP_MSS &&
              read32be(segs[1].data + 4) == s0 + 4 * TCP_MSS &&
              segs[1].len == TCP_HDR_SIZE + TCP_MSS);
    CHECK("each counted in TCPFastRetrans, with the window the threshold",
          net_mib.tcp_fast_retrans == fast_was + 2 && conn->cwnd == conn->ssthresh &&
              conn->ssthresh == 9 * TCP_MSS / 2);
    n_segs = 0;
    rx_sacks(96, lport, peer_seq, s0 + TCP_MSS, b, 2);
    CHECK("a further duplicate sends nothing the peer holds", n_segs == 0);
    rx(96, lport, peer_seq, s0 + 10 * TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    CHECK("the acknowledgement of everything ends the recovery at the threshold",
          conn->recovering == 0 && conn->sack_count == 0 && conn->cwnd == conn->ssthresh);
    reset_all();
}

/** A SYN for a port nobody listens on is reset, and a reset is not answered. */
static void closed_port_rows(void)
{
    reset_all();
    rx(4000, 9999, 100, 0, F_SYN, 4096, (const char *)0, 0);
    CHECK("a SYN for a closed port is answered", n_segs == 1);
    CHECK("and the answer is a reset", (last_flags() & F_RST) != 0);

    reset_all();
    rx(4000, 9999, 100, 0, F_RST, 0, (const char *)0, 0);
    CHECK("a reset for a closed port is not answered", n_segs == 0);
}

/**
 * In a SACK recovery whose window lets no second hole go, a segment with data
 * that acknowledges nothing new and reports more ranges has the next hole sent
 * at once, before the acknowledgement of its data; one with data and no news
 * sends that acknowledgement alone.
 */
static void sack_data_row(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 14000, s0;
    uint16_t lport;
    static uint8_t bytes[10 * TCP_MSS];

    reset_all();
    peer_sack = 1;
    conn = open_conn(&sock, 98, &peer_seq, &lport);
    peer_sack = 0;
    grow_window(&sock, conn, 98, lport, peer_seq, 12 * TCP_MSS);
    s0 = conn->snd_una;
    CHECK("ten segments go out before a loss",
          conn->sack_ok &&
              tcp_send(&sock, bytes, (int)sizeof(bytes), TCP_SEND_PLAIN) == (int)sizeof(bytes) &&
              n_segs == 10);
    rx(98, lport, peer_seq, s0 + TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    n_segs = 0;
    peer_sacks[0] = s0 + 2 * TCP_MSS;
    peer_sacks[1] = s0 + 5 * TCP_MSS;
    peer_sacks[2] = s0 + 6 * TCP_MSS;
    peer_sacks[3] = s0 + 6 * TCP_MSS + 100;
    peer_sack_n = 2;
    rx(98, lport, peer_seq, s0 + TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    CHECK("a recovery sends the first hole and has no room for the second",
          conn->sack_recovery && n_segs == 1 && read32be(segs[0].data + 4) == s0 + TCP_MSS);
    n_segs = 0;
    peer_sacks[3] = s0 + 10 * TCP_MSS;
    rx(98, lport, peer_seq, s0 + TCP_MSS, F_ACK, 65535, "x", 1);
    CHECK("ranges that come with data send the second hole at once",
          n_segs == 2 && read32be(segs[0].data + 4) == s0 + 5 * TCP_MSS &&
              segs[0].len == TCP_HDR_SIZE + TCP_MSS && read32be(segs[1].data + 8) == peer_seq + 1);
    n_segs = 0;
    rx(98, lport, peer_seq + 1, s0 + TCP_MSS, F_ACK, 65535, "y", 1);
    CHECK("and with no news send no data",
          n_segs <= 1 && (n_segs == 0 || segs[0].len == TCP_HDR_SIZE));
    peer_sack_n = 0;
    reset_all();
}

/**
 * A SACK recovery whose first resend the driver refuses owes that hole
 * alone: the refusal ends the attempt, and the next tick sends the hole
 * once, as long as it is, then the next hole, each counted once in
 * TCPFastRetrans, and a tick after it nothing more.
 */
static void sack_refused_row(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 13000, s0, b[4], fast_was, refused_was;
    uint16_t lport;
    static uint8_t bytes[10 * TCP_MSS];

    reset_all();
    peer_sack = 1;
    conn = open_conn(&sock, 97, &peer_seq, &lport);
    peer_sack = 0;
    grow_window(&sock, conn, 97, lport, peer_seq, 12 * TCP_MSS);
    s0 = conn->snd_una;
    CHECK("ten segments go out to a peer that permits SACK",
          conn->sack_ok &&
              tcp_send(&sock, bytes, (int)sizeof(bytes), TCP_SEND_PLAIN) == (int)sizeof(bytes) &&
              n_segs == 10);
    rx(97, lport, peer_seq, s0 + TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    fast_was = net_mib.tcp_fast_retrans;
    refused_was = conn->tx_refused;
    n_segs = 0;
    b[0] = s0 + TCP_MSS + 600;
    b[1] = s0 + 4 * TCP_MSS;
    b[2] = s0 + 5 * TCP_MSS;
    b[3] = s0 + 10 * TCP_MSS;
    ip_tx_refuse = 1;
    rx_sacks(97, lport, peer_seq, s0 + TCP_MSS, b, 2);
    CHECK("the refused first resend of a SACK recovery is owed, and tried once",
          n_segs == 0 && ip_tx_refuse == 0 && conn->tx_refused == refused_was + 1 &&
              conn->sack_recovery && conn->fast_pending == 1 && conn->retx_nxt == s0 + TCP_MSS);
    kernel_ticks++;
    svc_timers_pass();
    CHECK("the tick sends the first hole once, its 600 bytes alone, and then the second",
          n_segs == 2 && read32be(segs[0].data + 4) == s0 + TCP_MSS &&
              segs[0].len == TCP_HDR_SIZE + 600 && read32be(segs[1].data + 4) == s0 + 4 * TCP_MSS &&
              segs[1].len == TCP_HDR_SIZE + TCP_MSS);
    CHECK("each counted once", conn->fast_pending == 0 && net_mib.tcp_fast_retrans == fast_was + 2);
    kernel_ticks++;
    svc_timers_pass();
    CHECK("and the next tick sends neither again", n_segs == 2);
    reset_all();
}

/**
 * The end of `rack_rows`, on its connection `conn` of `sock`, the peer's
 * port 99 and `lport`, whose path was seen to reorder: a hole that stays is
 * lost once the reordering window has passed, and no sooner.
 */
static void rack_lost_rows(struct socket *sock, struct tcb *conn, uint16_t lport, uint32_t peer_seq)
{
    uint32_t s0, b[2], sack_was;
    unsigned k;
    static uint8_t bytes[10 * TCP_MSS];

    s0 = conn->snd_una;
    n_segs = 0;
    CHECK("ten more go out",
          tcp_send(sock, bytes, (int)sizeof(bytes), TCP_SEND_PLAIN) == (int)sizeof(bytes) &&
              n_segs == 10);
    kernel_ticks += TCP_MS(20);
    rx(99, lport, peer_seq, s0 + TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    sack_was = net_mib.tcp_sack_recovery;
    n_segs = 0;
    b[0] = s0 + 2 * TCP_MSS;
    b[1] = s0 + 10 * TCP_MSS;
    rx_sacks(99, lport, peer_seq, s0 + TCP_MSS, b, 1);
    CHECK("a hole below eight segments held waits out the window too",
          conn->recovering == 0 && n_segs == 0 && conn->reo_due != 0);
    kernel_ticks++;
    svc_timers_pass();
    CHECK("4 ms on it is not lost yet, the window being 5",
          conn->recovering == 0 && n_segs == 0 && conn->reo_due != 0);
    for (k = 0; k < 4 && conn->recovering == 0; k++) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("and once the window has passed the timer takes it for lost and sends it again",
          k <= 2 && conn->recovering == TCP_RECOVER_FAST && conn->sack_recovery && n_segs == 1 &&
              read32be(segs[0].data + 4) == s0 + TCP_MSS && conn->reo_due == 0 &&
              net_mib.tcp_sack_recovery == sack_was + 1);
    rx(99, lport, peer_seq, s0 + 10 * TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    CHECK("whose acknowledgement ends the recovery, and tells no reordering",
          conn->recovering == 0 && conn->reord_seen == 2);
}

/**
 * Check how the sender tells a late segment from a lost one (RFC 8985), on a
 * path of 20 ms. One segment held past a hole begins no recovery, and when
 * the hole is acknowledged without having been sent again the connection
 * has seen its path reorder, counted in TCPSACKReorder. From then on seven
 * segments held past a hole, which the duplicates' rule takes for a loss
 * at once, begin none either while the reordering window lasts, a quarter
 * of the round trip, and the hole's late arrival makes the distance it
 * came the connection's `reordering`, which TCP_INFO reports. A hole that
 * stays is lost once the window has passed: the reordering timer begins
 * the recovery and sends it again, and no sooner.
 */
static void rack_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 15000, s0, b[2], seen_was;
    uint16_t lport;
    static uint8_t bytes[10 * TCP_MSS];
    uint8_t info[TCP_INFO_SIZE];

    reset_all();
    peer_sack = 1;
    conn = open_conn(&sock, 99, &peer_seq, &lport);
    peer_sack = 0;
    grow_window(&sock, conn, 99, lport, peer_seq, 12 * TCP_MSS);
    forget_rtt(conn);
    seen_was = net_mib.tcp_sack_reorder;
    s0 = conn->snd_una;
    CHECK("ten segments go out on a path of 20 ms",
          conn->sack_ok && conn->reordering == TCP_REORDERING &&
              tcp_send(&sock, bytes, (int)sizeof(bytes), TCP_SEND_PLAIN) == (int)sizeof(bytes) &&
              n_segs == 10);
    kernel_ticks += TCP_MS(20);
    rx(99, lport, peer_seq, s0 + TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    n_segs = 0;
    b[0] = s0 + 2 * TCP_MSS;
    b[1] = s0 + 3 * TCP_MSS;
    rx_sacks(99, lport, peer_seq, s0 + TCP_MSS, b, 1);
    CHECK("one segment held past a hole begins no recovery, and a timer waits for the hole",
          conn->recovering == 0 && n_segs == 0 && conn->reo_due != 0 && conn->reord_seen == 0);
    rx(99, lport, peer_seq, s0 + 3 * TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    CHECK("the hole acknowledged, never sent again, says that the path reorders",
          conn->recovering == 0 && conn->reord_seen == 1 &&
              net_mib.tcp_sack_reorder == seen_was + 1 && conn->reo_due == 0 &&
              conn->reordering == TCP_REORDERING);
    n_segs = 0;
    b[0] = s0 + 4 * TCP_MSS;
    b[1] = s0 + 10 * TCP_MSS;
    rx_sacks(99, lport, peer_seq, s0 + 3 * TCP_MSS, b, 1);
    CHECK("after which six segments held past a hole begin none while the window lasts",
          conn->recovering == 0 && n_segs == 0 && conn->reo_due != 0 && conn->cwnd >= 12 * TCP_MSS);
    rx(99, lport, peer_seq, s0 + 10 * TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    tcp_info_get(&sock, info);
    CHECK("and the hole's late arrival makes its distance the connection's reordering",
          conn->recovering == 0 && conn->reord_seen == 2 && conn->reordering == 7 &&
              info[88] == 7 && info[220] == 2 && net_mib.tcp_sack_reorder == seen_was + 2);
    rack_lost_rows(&sock, conn, lport, peer_seq);
    reset_all();
}

static int sent_ts(unsigned i, uint32_t *val, uint32_t *ecr);
static unsigned tick_until_sent(unsigned before, unsigned most);
static struct tcb *open_ts_conn(struct socket *sock, uint16_t port, uint32_t *peer_seq,
                                uint16_t *lport);

/**
 * Check that an acknowledgement in a recovery tells a late segment by the
 * timestamp it echoes: three segments held past a hole begin a recovery
 * that sends the hole again, and an acknowledgement short of the recovery's
 * end that echoes the timestamp of the first send, older than the
 * retransmission's, says that the path reorders, counted in TCPTSReorder,
 * with the distance as the connection's `reordering`, and, nothing sent
 * again being still out, ends the recovery with the window as it was before
 * it, counted in TCPPartialUndo; one that echoes the retransmission's says
 * nothing and takes nothing back.
 */
static void rack_ts_rows(void)
{
    int late;

    for (late = 1; late >= 0; late--) {
        struct socket sock;
        struct tcb *conn;
        uint32_t peer_seq = 16000, s0, b[2], seen_was, first, again, ecr, cwnd_was, undo_was;
        uint16_t lport;
        static uint8_t bytes[10 * (TCP_MSS - 12)];
        const uint32_t mss = TCP_MSS - 12;

        reset_all();
        peer_sack = 1;
        conn = open_ts_conn(&sock, 100, &peer_seq, &lport);
        peer_sack = 0;
        grow_window(&sock, conn, 100, lport, peer_seq, 12 * mss);
        forget_rtt(conn);
        seen_was = net_mib.tcp_ts_reorder;
        undo_was = net_mib.tcp_partial_undo;
        cwnd_was = conn->cwnd;
        s0 = conn->snd_una;
        kernel_ticks += TCP_MS(40);
        CHECK("ten segments with timestamps go out",
              conn->sack_ok && conn->ts_ok &&
                  tcp_send(&sock, bytes, (int)sizeof(bytes), TCP_SEND_PLAIN) ==
                      (int)sizeof(bytes) &&
                  n_segs == 10 && sent_ts(1, &first, &ecr));
        kernel_ticks += TCP_MS(20);
        peer_tsecr = first;
        rx(100, lport, peer_seq, s0 + mss, F_ACK, 65535, (const char *)0, 0);
        n_segs = 0;
        b[0] = s0 + 2 * mss;
        b[1] = s0 + 5 * mss;
        rx_sacks(100, lport, peer_seq, s0 + mss, b, 1);
        CHECK("three segments held past a hole begin a recovery that sends it again",
              conn->recovering == TCP_RECOVER_FAST && conn->sack_recovery && n_segs == 1 &&
                  read32be(segs[0].data + 4) == s0 + mss && sent_ts(0, &again, &ecr) &&
                  (int32_t)(again - first) > 0 && conn->cwnd < cwnd_was);
        kernel_ticks++;
        peer_tsecr = late ? first : again;
        rx(100, lport, peer_seq, s0 + 5 * mss, F_ACK, 65535, (const char *)0, 0);
        if (late) {
            CHECK("an acknowledgement that echoes the first send says the path reorders",
                  conn->reord_seen == 1 && net_mib.tcp_ts_reorder == seen_was + 1 &&
                      conn->reordering == 4);
            CHECK("and ends the recovery with the window as it was before",
                  conn->recovering == 0 && conn->cwnd >= cwnd_was &&
                      net_mib.tcp_partial_undo == undo_was + 1);
        } else {
            CHECK("one that echoes the retransmission says nothing",
                  conn->reord_seen == 0 && net_mib.tcp_ts_reorder == seen_was &&
                      conn->reordering == TCP_REORDERING);
            CHECK("and takes nothing back", conn->recovering == TCP_RECOVER_FAST &&
                                                conn->cwnd < cwnd_was &&
                                                net_mib.tcp_partial_undo == undo_was);
        }
        peer_ts = 0;
    }
    reset_all();
}

/**
 * Check that a cut of the window is taken back when the peer reports having
 * received twice every segment the recovery sent again (D-SACK, RFC 2883).
 * Three segments held past a hole begin a recovery that sends the hole
 * again and ends with the window cut; the peer's report of that segment,
 * below what it acknowledges, then puts the window back, counted in
 * TCPDSACKRecv and TCPDSACKUndo, and is no duplicate acknowledgement. With
 * `seen`, the path was seen to reorder before, the hole is lost only by the
 * timer, and the report also adds a step to the reordering window at the
 * next acknowledgement of new data. A report of more segments than were
 * ever sent again counts for nothing.
 */
static void undo_dsack_rows(int seen)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 17000, s0, b[2], cwnd_was, undo_was, recv_was;
    uint16_t lport;
    static uint8_t bytes[10 * TCP_MSS];
    uint8_t info[TCP_INFO_SIZE];

    reset_all();
    peer_sack = 1;
    conn = open_conn(&sock, 101, &peer_seq, &lport);
    peer_sack = 0;
    grow_window(&sock, conn, 101, lport, peer_seq, 12 * TCP_MSS);
    forget_rtt(conn);
    conn->reord_seen = (uint32_t)seen;
    undo_was = net_mib.tcp_dsack_undo;
    recv_was = net_mib.tcp_dsack_recv;
    cwnd_was = conn->cwnd;
    s0 = conn->snd_una;
    (void)tcp_send(&sock, bytes, (int)sizeof(bytes), TCP_SEND_PLAIN);
    kernel_ticks += TCP_MS(20);
    rx(101, lport, peer_seq, s0 + TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    n_segs = 0;
    b[0] = s0 + 2 * TCP_MSS;
    b[1] = s0 + 5 * TCP_MSS;
    rx_sacks(101, lport, peer_seq, s0 + TCP_MSS, b, 1);
    if (seen) {
        (void)tick_until_sent(0, 8);
    }
    CHECK("a hole below three segments held is sent again",
          conn->recovering == TCP_RECOVER_FAST && n_segs == 1 &&
              read32be(segs[0].data + 4) == s0 + TCP_MSS && conn->undo_retrans == 1);
    rx(101, lport, peer_seq, s0 + 10 * TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    CHECK("and the recovery ends with the window cut",
          conn->recovering == 0 && conn->cwnd < cwnd_was && conn->undo_on);
    b[0] = s0 + TCP_MSS;
    b[1] = s0 + 2 * TCP_MSS;
    rx_sacks(101, lport, peer_seq, s0 + 10 * TCP_MSS, b, 1);
    tcp_info_get(&sock, info);
    CHECK("the peer's report that it had the segment twice puts the window back",
          conn->cwnd >= cwnd_was && net_mib.tcp_dsack_undo == undo_was + 1 &&
              net_mib.tcp_dsack_recv == recv_was + 1 && info[216] == 1 && conn->dup_acks == 0 &&
              conn->sack_count == 0);
    CHECK("and asks for a step of the reordering window only on a path seen to reorder",
          conn->dsack_seen == seen && conn->reo_steps == 1);
    (void)tcp_send(&sock, bytes, TCP_MSS, TCP_SEND_PLAIN);
    rx(101, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("which the next acknowledgement of new data gives it, for sixteen recoveries",
          conn->reo_steps == 1 + seen && conn->dsack_seen == 0 &&
              conn->reo_persist == (seen ? TCP_RACK_RECOVERY_THRESH : 1));
    rx_sacks(101, lport, peer_seq, conn->snd_nxt, b, 1);
    CHECK("a report of more segments than were ever sent again is counted and takes no part",
          net_mib.tcp_dsack_recv == recv_was + 2 && conn->dsack_seen == 0);
    reset_all();
}

/**
 * Check that a timeout's cut is taken back when the data was only late: the
 * timeout sets the window to a segment and sends the oldest again, and an
 * acknowledgement that echoes the timestamp of the first send, older than
 * the retransmission's, ends the recovery with the windows as they were,
 * counted in TCPLossUndo; with `late` 0 it echoes the retransmission's and
 * the recovery goes on.
 */
static void undo_loss_rows(int late)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 18000, s0, first, again, ecr, cwnd_was, undo_was;
    uint16_t lport;
    static uint8_t bytes[10 * (TCP_MSS - 12)];
    const uint32_t mss = TCP_MSS - 12;

    reset_all();
    peer_sack = 1;
    conn = open_ts_conn(&sock, 102, &peer_seq, &lport);
    peer_sack = 0;
    grow_window(&sock, conn, 102, lport, peer_seq, 12 * mss);
    undo_was = net_mib.tcp_loss_undo;
    cwnd_was = conn->cwnd;
    s0 = conn->snd_una;
    kernel_ticks += TCP_MS(40);
    (void)tcp_send(&sock, bytes, (int)sizeof(bytes), TCP_SEND_PLAIN);
    CHECK("ten segments go out and are not acknowledged", n_segs == 10 && sent_ts(0, &first, &ecr));
    n_segs = 0;
    (void)tick_until_sent(0, 2 * TCP_RTO_INIT);
    CHECK("the timeout sets the window to a segment and sends the oldest again",
          conn->recovering == TCP_RECOVER_RTO && conn->cwnd == mss && n_segs == 1 &&
              read32be(segs[0].data + 4) == s0 && sent_ts(0, &again, &ecr) &&
              (int32_t)(again - first) > 0);
    peer_tsecr = late ? first : again;
    rx(102, lport, peer_seq, s0 + 3 * mss, F_ACK, 65535, (const char *)0, 0);
    if (late) {
        CHECK("an acknowledgement that echoes the first send takes the timeout's cut back",
              conn->recovering == 0 && conn->cwnd >= cwnd_was &&
                  net_mib.tcp_loss_undo == undo_was + 1);
    } else {
        CHECK("one that echoes the retransmission leaves the recovery to go on",
              conn->recovering == TCP_RECOVER_RTO && conn->cwnd < cwnd_was &&
                  net_mib.tcp_loss_undo == undo_was);
    }
    peer_ts = 0;
    reset_all();
}

static unsigned tick_until_sent(unsigned before, unsigned most);

/** The bytes of payload of segment `k` this stack sent. */
static unsigned sent_payload(unsigned k)
{
    return segs[k].len - (unsigned)((segs[k].data[12] >> 4) * 4);
}

/**
 * Check Nagle's algorithm and the cork: a short write with nothing in
 * flight goes at once, and a second one waits while the first is
 * unacknowledged, until its acknowledgement sends it; with TCP_NODELAY the
 * second goes at once. Under TCP_CORK short writes wait even with nothing
 * in flight, `tcp_push` once the cork is taken off sends them as one
 * segment, a full segment goes at once, and the timer sends what the cork
 * holds once the larger of the timeout and 200 ms has passed.
 */
static void nagle_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 13000;
    uint16_t lport;
    unsigned waited;
    static uint8_t full[TCP_MSS];

    reset_all();
    conn = open_conn(&sock, 97, &peer_seq, &lport);
    CHECK("a short write with nothing in flight goes at once",
          tcp_send(&sock, (const uint8_t *)"a", 1, TCP_SEND_PLAIN) == 1 && n_segs == 1);
    CHECK("a second waits while the first is unacknowledged",
          tcp_send(&sock, (const uint8_t *)"b", 1, TCP_SEND_PLAIN) == 1 && n_segs == 1);
    rx(97, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("and the acknowledgement sends it", n_segs >= 2 && sent_payload(n_segs - 1) == 1 &&
                                                  segs[n_segs - 1].data[TCP_HDR_SIZE] == 'b');
    rx(97, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    n_segs = 0;
    sock.sockflags |= SOCK_F_NODELAY;
    CHECK("with TCP_NODELAY two short writes go at once",
          tcp_send(&sock, (const uint8_t *)"c", 1, TCP_SEND_PLAIN) == 1 &&
              tcp_send(&sock, (const uint8_t *)"d", 1, TCP_SEND_PLAIN) == 1 && n_segs == 2);
    rx(97, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    n_segs = 0;
    sock.sockflags = SOCK_F_CORK;
    CHECK("under TCP_CORK short writes wait with nothing in flight",
          tcp_send(&sock, (const uint8_t *)"e", 1, TCP_SEND_PLAIN) == 1 &&
              tcp_send(&sock, (const uint8_t *)"f", 1, TCP_SEND_PLAIN) == 1 && n_segs == 0);
    sock.sockflags = 0;
    tcp_push(&sock, 0);
    CHECK("and the push once the cork is off sends them as one segment",
          n_segs == 1 && sent_payload(0) == 2);
    rx(97, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    n_segs = 0;
    sock.sockflags = SOCK_F_CORK;
    CHECK("a full segment goes at once under the cork",
          tcp_send(&sock, full, TCP_MSS, TCP_SEND_PLAIN) == TCP_MSS && n_segs == 1);
    rx(97, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    n_segs = 0;
    CHECK("a short write under the cork waits",
          tcp_send(&sock, (const uint8_t *)"g", 1, TCP_SEND_PLAIN) == 1 && n_segs == 0);
    waited = tick_until_sent(0, 10 * TCP_RTO_MIN);
    CHECK("until the tick sends it once the cork's ceiling has passed",
          n_segs == 1 && waited >= TCP_RTO_MIN && waited >= conn->rto && waited <= conn->rto + 1);
    reset_all();
}

/**
 * Check that shutdown(SHUT_WR) through `tcp_shutdown`, the path shutdown(2)
 * takes, sends the FIN and marks the socket, and that a window reopened by a
 * reader that shut down its writing half is announced in FIN_WAIT_1 and
 * FIN_WAIT_2, as in ESTABLISHED: such a reader goes
 * on reading, and without the announcement the peer waits for its persist
 * timer.
 */
static void half_close_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 6000, fin_seq;
    uint16_t lport;

    reset_all();
    conn = open_conn(&sock, 91, &peer_seq, &lport);
    CHECK("shutting down the writing half sends the FIN",
          tcp_shutdown(&sock, 0, 1) == 0 && sock.shutdown == SOCK_SEND_SHUTDOWN && n_segs == 1 &&
              (last_flags() & F_FIN) != 0 && conn->state == TCP_FIN_WAIT_1);
    fin_seq = read32be(segs[0].data + 4);
    conn->rcv_wnd = 0;
    n_segs = 0;
    tcp_window_update(&sock);
    CHECK("a window reopened in FIN_WAIT_1 is announced",
          n_segs == 1 && read16be(segs[0].data + 14) != 0);
    rx(91, lport, peer_seq, fin_seq + 1, F_ACK, 65535, (const char *)0, 0);
    CHECK("the peer's acknowledgement of the FIN leads to FIN_WAIT_2",
          conn->state == TCP_FIN_WAIT_2);
    conn->rcv_wnd = 0;
    n_segs = 0;
    tcp_window_update(&sock);
    CHECK("and a window reopened there is announced",
          n_segs == 1 && read16be(segs[0].data + 14) != 0);
    reset_all();
}

/**
 * Hold or give back, as a bound stream socket does, every port of the
 * ephemeral range from `first` to `last` whose parity is `parity`'s, or of
 * either parity when `parity` is 2.
 */
static void hold_ports(uint32_t first, uint32_t last, unsigned parity, int hold)
{
    uint32_t p;

    for (p = first; p <= last; p++) {
        if (parity == 2 || (p & 1u) == parity) {
            if (hold) {
                tcp_port_hold((uint16_t)p);
            } else {
                tcp_port_unhold((uint16_t)p);
            }
        }
    }
}

/**
 * Make the next connection from `from` to PEER:`dport` start its search for
 * a port at `port`, one of the range an even offset from its low end, by
 * setting the place of `port_perturb` its hash picks.
 */
static void aim_connect(net_addr_t from, uint16_t dport, uint16_t port)
{
    net_addr_t to = net_addr4(PEER);
    uint32_t h = tcp_tuple_hash(&from, &to, 0, dport);
    uint32_t range = net_port_range, low = NET_PORT_LOW(range), span = tcp_port_span(range);

    port_perturb[h & (TCP_PERTURB_SIZE - 1u)] = ((port - low) + span - (h >> 8) % span) % span;
}

/**
 * Open a connection to PEER:`port` from the peer's `*peer_seq`, close it,
 * and have the peer acknowledge the FIN and send its own, which leaves the
 * block detached in TIME_WAIT; returns the block, with its port in `*lport`.
 */
static struct tcb *time_wait_conn(struct socket *sock, uint16_t port, uint32_t *peer_seq,
                                  uint16_t *lport)
{
    struct tcb *conn = open_conn(sock, port, peer_seq, lport);

    tcp_close(sock);
    rx(port, *lport, *peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    rx(port, *lport, *peer_seq, conn->snd_nxt, (uint8_t)(F_FIN | F_ACK), 65535, (const char *)0, 0);
    (*peer_seq)++;
    return conn;
}

/**
 * Check the ephemeral ports against Linux's: the range 32768 to 60999 of
 * ip_local_port_range; a bind's port odd and a connection's even while both
 * halves have room, each search then taking the other half; a port a bound
 * socket holds passed over by both; a connection's search that wraps from
 * the top of the range to its bottom; and none at all, EADDRNOTAVAIL for a
 * connection and 0 for a bind, when every port is held.
 */
static void ephemeral_rows(void)
{
    struct socket sock, other;
    struct tcb *conn;
    net_addr_t from;
    uint16_t port;
    unsigned i, ok = 1;

    reset_all();
    for (i = 0; i < 64; i++) {
        port = tcp_free_port();
        ok &= port >= 32768u && port <= 60999u && (port & 1u) == 1u;
    }
    CHECK("a bind's ephemeral port is an odd one from 32768 to 60999", ok);
    hold_ports(RANGE_LOW, RANGE_HIGH, 1, 1);
    hold_ports(40001, 40001, 1, 0);
    CHECK("a bind passes over every port a bound socket holds", tcp_free_port() == 40001);
    hold_ports(40001, 40001, 1, 1);
    port = tcp_free_port();
    CHECK("and with every odd port held takes an even one",
          port >= 32768u && port <= 60999u && (port & 1u) == 0u);

    sock_clear(&sock);
    CHECK("a connection can still be opened", tcp_connect(&sock, net_addr4(PEER), 80) == 0);
    conn = sock.tcb;
    CHECK("from an even port of the range",
          conn && conn->local_port >= 32768u && conn->local_port <= 60999u &&
              (conn->local_port & 1u) == 0u && conn->port_held == TCP_PORT_AUTO);
    from = conn ? conn->local_ip : net_addr4(0);
    tcp_close(&sock);
    hold_ports(RANGE_LOW, RANGE_HIGH, 1, 0);

    hold_ports(60996, 60998, 0, 1);
    aim_connect(from, 80, 60996);
    sock_clear(&sock);
    CHECK("a connection whose search starts at 60996 with 60996 and 60998 held wraps to 32768",
          tcp_connect(&sock, net_addr4(PEER), 80) == 0 && sock.tcb &&
              sock.tcb->local_port == 32768u);
    tcp_close(&sock);
    hold_ports(60996, 60998, 0, 0);

    hold_ports(RANGE_LOW, RANGE_HIGH, 2, 1);
    hold_ports(32771, 32771, 2, 0);
    sock_clear(&sock);
    CHECK("with every even port held a connection takes the one odd port free",
          tcp_connect(&sock, net_addr4(PEER), 80) == 0 && sock.tcb &&
              sock.tcb->local_port == 32771u);
    tcp_close(&sock);
    hold_ports(32771, 32771, 2, 1);
    sock_clear(&other);
    CHECK("with every port held a connection is EADDRNOTAVAIL and a bind gets none",
          tcp_connect(&other, net_addr4(PEER), 80) == -EADDRNOTAVAIL && other.tcb == 0 &&
              tcp_free_port() == 0);
    hold_ports(RANGE_LOW, RANGE_HIGH, 2, 0);
    for (i = 0, ok = 1; i < 65536u; i++) {
        ok &= port_fixed[i] == 0 && port_auto[i] == 0;
    }
    reset_all();
    for (i = 0; i < 65536u; i++) {
        ok &= port_fixed[i] == 0 && port_auto[i] == 0;
    }
    CHECK("and every count is back to 0 once the holds and the blocks are gone", ok);
}

/**
 * Check the ports chosen in a range that a write of ip_local_port_range
 * moved, as Linux 6.12's searches choose them: a bind's port an odd offset
 * from the low end and a connection's an even one; a port bound before the
 * range moved over it passed over; a range of one port, given to a bind
 * once; a listen on a port nothing holds, which searches no socket for a
 * conflict, as Linux's bind table answers without one; and an odd-sized
 * range whose last port both searches can reach before wrapping.
 */
static void range_rows(void)
{
    struct socket sock;
    net_addr_t none = net_addr4(0), from = net_addr4(net_ip_addr);
    uint16_t port;
    unsigned i, ok = 1;

    reset_all();
    net_port_range = (40003UL << 16) | 40000UL;
    for (i = 0; i < 16; i++) {
        port = tcp_free_port();
        ok &= port == 40001u || port == 40003u;
    }
    CHECK("in the range 40000 to 40003 a bind takes 40001 or 40003", ok);
    sock_clear(&sock);
    CHECK("and a connection 40000 or 40002",
          tcp_connect(&sock, net_addr4(PEER), 80) == 0 && sock.tcb &&
              (sock.tcb->local_port == 40000u || sock.tcb->local_port == 40002u));
    tcp_close(&sock);

    net_port_range = NET_PORT_RANGE_DEFAULT;
    hold_ports(20001, 20001, 1, 1);
    net_port_range = (20001UL << 16) | 20000UL;
    CHECK("a port bound outside the range is passed over once the range covers it",
          tcp_free_port() == 20000u);
    hold_ports(20000, 20000, 0, 1);
    CHECK("and with both of its ports held a bind gets none", tcp_free_port() == 0);
    hold_ports(20000, 20001, 2, 0);

    net_port_range = (45000UL << 16) | 45000UL;
    CHECK("a range of one port gives a bind that port", tcp_free_port() == 45000u);
    hold_ports(45000, 45000, 2, 1);
    CHECK("and none once it is held", tcp_free_port() == 0);
    hold_ports(45000, 45000, 2, 0);

    net_port_range = NET_PORT_RANGE_DEFAULT;
    stream_conflict_calls = 0;
    sock_clear(&sock);
    CHECK("a listen on an ephemeral port searches no socket for a conflict",
          tcp_listen(&sock, 0) == 0 && stream_conflict_calls == 0);
    tcp_close(&sock);
    hold_ports(8080, 8080, 2, 1);
    sock_clear(&sock);
    CHECK("one on a port a bound socket holds does",
          tcp_listen(&sock, 8080) == 0 && stream_conflict_calls == 1);
    tcp_close(&sock);
    hold_ports(8080, 8080, 2, 0);

    net_port_range = (40004UL << 16) | 40000UL;
    hold_ports(40000, 40003, 2, 1);
    for (i = 0; i < 32; i++) {
        net_addr_t count = net_addr4(bind_searches);

        if ((tcp_tuple_hash(&none, &count, 0, 0) % 4u) >= 2u) {
            break; /* start the bind at 40003 and its second pass at 40002 */
        }
        bind_searches++;
    }
    CHECK("a bind starting at 40003 can reach the only free port, 40004",
          i < 32 && tcp_free_port() == 40004u);
    aim_connect(from, 80, 40002);
    sock_clear(&sock);
    CHECK("a connection starting at 40002 can also take 40004",
          tcp_connect(&sock, net_addr4(PEER), 80) == 0 && sock.tcb &&
              sock.tcb->local_port == 40004u);
    tcp_close(&sock);
    hold_ports(40000, 40003, 2, 0);
    reset_all();
}

/**
 * Check TIME_WAIT against Linux's: a block there for 60 s, in the run at
 * the list's end that the tick reads only the head of, keeps its port from
 * the next connection to its peer and from a bind, while a connection to
 * another peer shares the port, as __inet_hash_connect shares it; and the
 * port comes back when the TIME_WAIT ends.
 */
static void time_wait_rows(void)
{
    struct socket sock, next, shared;
    struct tcb *tw;
    uint32_t peer_seq = 41000, start;
    uint16_t lport;

    reset_all();
    tw = time_wait_conn(&sock, 82, &peer_seq, &lport);
    CHECK("an active close the peer answers leaves the block in TIME_WAIT, in the run",
          tw->state == TCP_TIME_WAIT && tw->sock == 0 && tw->tw_listed && tw_first == tw &&
              tw_count == 1 && tw->send.blocks == 0 && tw->recv.blocks == 0 &&
              tw->timewait_until == (uint32_t)kernel_ticks + TCP_MS(60000));
    start = (uint32_t)kernel_ticks;

    aim_connect(tw->local_ip, 82, lport);
    sock_clear(&next);
    CHECK("the next connection to the peer passes over the TIME_WAIT block's port",
          tcp_connect(&next, net_addr4(PEER), 82) == 0 && next.tcb &&
              next.tcb->local_port == lport + 2u && tcbs == next.tcb && tcb_last == tw);
    aim_connect(tw->local_ip, 83, lport);
    sock_clear(&shared);
    CHECK("a connection to another port of the peer shares it, as on Linux",
          tcp_connect(&shared, net_addr4(PEER), 83) == 0 && shared.tcb &&
              shared.tcb->local_port == lport && port_auto[lport] == 2);
    tcp_close(&shared);
    tcp_close(&next);

    hold_ports(RANGE_LOW, RANGE_HIGH, 2, 1);
    hold_ports(lport, lport, 2, 0);
    CHECK("a bind does not get a port only a TIME_WAIT block holds", tcp_free_port() == 0);

    while ((uint32_t)kernel_ticks - start < TCP_MS(60000) - 1u) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("the block is still in TIME_WAIT a tick before 60 s", tw_first == tw && tw_count == 1);
    kernel_ticks++;
    svc_timers_pass();
    CHECK("and is freed at 60 s", tw_first == 0 && tw_count == 0 && tcbs == 0);
    CHECK("which gives its port back to a bind", tcp_free_port() == lport);
    hold_ports(RANGE_LOW, RANGE_HIGH, 2, 0);
    reset_all();
}

/**
 * Check that a FIN the peer sends again restarts TIME_WAIT's 60 s and keeps
 * the block last in the run, and that a full table of TIME_WAIT blocks
 * makes a connection skip TIME_WAIT, counted in TCPTimeWaitOverflow, as
 * Linux's tcp_time_wait does.
 */
static void time_wait_more_rows(void)
{
    struct socket sock, third;
    struct tcb *tw, *conn;
    uint32_t peer_seq = 43000, overflows, fin;
    uint16_t lport, lport2;
    unsigned ok;

    reset_all();
    tw = time_wait_conn(&sock, 84, &peer_seq, &lport);
    fin = peer_seq - 1u;
    conn = open_conn(&third, 85, &peer_seq, &lport2);
    kernel_ticks += 100;
    rx(84, lport, fin, tw->snd_nxt, (uint8_t)(F_FIN | F_ACK), 65535, (const char *)0, 0);
    CHECK("a FIN sent again restarts the 60 s and keeps the block last in the run",
          tw->timewait_until == (uint32_t)kernel_ticks + TCP_MS(60000) && tcb_last == tw &&
              tw_first == tw && tcbs == conn);
    tcp_close(&third);

    reset_all();
    tw_max = 1;
    overflows = net_mib.tcp_time_wait_overflow;
    tw = time_wait_conn(&sock, 86, &peer_seq, &lport);
    conn = time_wait_conn(&third, 87, &peer_seq, &lport2);
    ok = tw->tw_listed && tw_count == 1 && conn->state == TCP_TIME_WAIT && !conn->tw_listed &&
         net_mib.tcp_time_wait_overflow == overflows + 1;
    CHECK("with the table full the next connection skips TIME_WAIT, counted", ok);
    kernel_ticks++;
    svc_timers_pass();
    CHECK("and is freed at the next tick", tcbs == tw && tw->next == 0 && tw_count == 1);
    tw_max = 0;
    reset_all();
}

/**
 * Check TIME_WAIT's answers to a peer's segments against Linux 6.12's
 * tcp_timewait_state_process without timestamps: a SYN past `rcv_nxt` to
 * a port with a listener ends the TIME_WAIT and opens the pair again with
 * an initial sequence number 65537 past the old connection's last; one at
 * or before `rcv_nxt`, an old duplicate, is acknowledged once in 500 ms,
 * the next counted in TCPACKSkippedTimeWait, and one past it with no
 * listener acknowledged; a reset at `rcv_nxt` ends the TIME_WAIT and one
 * elsewhere does not; a bare acknowledgement at `rcv_nxt` restarts the
 * 60 s.
 */
static void time_wait_reuse_rows(void)
{
    struct socket sock, lsock;
    struct tcb *tw, *conn;
    uint32_t peer_seq = 44000, old_nxt, skipped;
    uint16_t lport;

    reset_all();
    sock_pooled = 0;
    tw = time_wait_conn(&sock, 88, &peer_seq, &lport);
    old_nxt = tw->snd_nxt;
    sock_clear(&lsock);
    CHECK("a listener can be opened on the TIME_WAIT block's port", tcp_listen(&lsock, lport) == 0);
    n_segs = 0;
    rx(88, lport, peer_seq + 100000u, 0, F_SYN, 65535, (const char *)0, 0);
    conn = tcp_find(net_addr4(net_ip_addr), lport, net_addr4(PEER), 88);
    CHECK("a SYN past rcv_nxt ends the TIME_WAIT and the listener answers it",
          tw_count == 0 && conn && conn->state == TCP_SYN_RCVD && n_segs == 1 &&
              last_flags() == (F_SYN | F_ACK));
    CHECK("from 65537 past the old connection's last sequence number",
          read32be(segs[0].data + 4) == old_nxt + 65537u &&
              read32be(segs[0].data + 8) == peer_seq + 100001u);
    tcb_put(conn);

    reset_all();
    sock_pooled = 0;
    tw = time_wait_conn(&sock, 88, &peer_seq, &lport);
    sock_clear(&lsock);
    (void)tcp_listen(&lsock, lport);
    n_segs = 0;
    skipped = net_mib.tcp_ack_skipped_time_wait;
    rx(88, lport, peer_seq - 10u, 0, F_SYN, 65535, (const char *)0, 0);
    CHECK("an old SYN, before rcv_nxt, is acknowledged and opens nothing",
          tw_count == 1 && tw->state == TCP_TIME_WAIT && n_segs == 1 && last_flags() == F_ACK &&
              read32be(segs[0].data + 8) == peer_seq);
    rx(88, lport, peer_seq - 10u, 0, F_SYN, 65535, (const char *)0, 0);
    CHECK("a second at once is not, counted in TCPACKSkippedTimeWait",
          n_segs == 1 && net_mib.tcp_ack_skipped_time_wait == skipped + 1u);
    tcp_close(&lsock);
    kernel_ticks += 100;
    n_segs = 0;
    rx(88, lport, peer_seq + 5u, 0, F_SYN, 65535, (const char *)0, 0);
    CHECK("a SYN past rcv_nxt with no listener is acknowledged and ends nothing",
          tw_count == 1 && n_segs == 1 && last_flags() == F_ACK);

    rx(88, lport, peer_seq, tw->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("a bare acknowledgement at rcv_nxt restarts the 60 s",
          tw->timewait_until == (uint32_t)kernel_ticks + TCP_MS(60000));
    rx(88, lport, peer_seq + 1u, 0, F_RST, 65535, (const char *)0, 0);
    CHECK("a reset past rcv_nxt leaves the TIME_WAIT", tw_count == 1 && tw_first == tw);
    rx(88, lport, peer_seq, 0, F_RST, 65535, (const char *)0, 0);
    CHECK("and one at rcv_nxt ends it", tw_count == 0 && tcbs == 0);
}

/**
 * Check a TIME_WAIT block that its socket still holds. The first reply
 * can follow a challenge ACK in the same tick. A reset leaves the block
 * CLOSED and unhashes it, for the socket's close to free.
 */
static void time_wait_attached_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 44000, skipped, challenges;
    uint16_t lport;

    reset_all();
    conn = open_conn(&sock, 89, &peer_seq, &lport);
    n_segs = 0;
    challenges = net_mib.tcp_challenge_ack;
    rx(89, lport, peer_seq, conn->snd_nxt, F_SYN, 65535, (const char *)0, 0);
    CHECK("a SYN before the close draws a challenge ACK",
          n_segs == 1 && last_flags() == F_ACK && net_mib.tcp_challenge_ack == challenges + 1u);
    (void)tcp_shutdown(&sock, 0, 1);
    rx(89, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    n_segs = 0;
    skipped = net_mib.tcp_ack_skipped_seq;
    rx(89, lport, peer_seq - 10u, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("attached FIN_WAIT_2 still limits an old ACK in the same tick",
          n_segs == 0 && net_mib.tcp_ack_skipped_seq == skipped + 1u);
    rx(89, lport, peer_seq, conn->snd_nxt, (uint8_t)(F_FIN | F_ACK), 65535, (const char *)0, 0);
    peer_seq++;
    CHECK("a socket that shut its sending half holds its block in TIME_WAIT",
          conn->state == TCP_TIME_WAIT && conn->sock == &sock && !conn->tw_listed);
    n_segs = 0;
    skipped = net_mib.tcp_ack_skipped_time_wait;
    rx(89, lport, peer_seq - 10u, 0, F_SYN, 65535, (const char *)0, 0);
    CHECK("TIME_WAIT answers the first old SYN even at the challenge ACK's tick",
          n_segs == 1 && last_flags() == F_ACK && net_mib.tcp_ack_skipped_time_wait == skipped);
    rx(89, lport, peer_seq, 0, F_RST, 65535, (const char *)0, 0);
    CHECK("a reset at rcv_nxt leaves it CLOSED, out of the table, with no error",
          tcbs == conn && conn->state == TCP_CLOSED && conn->sock == &sock && !conn->hashed &&
              conn->so_error == 0 &&
              tcp_find(net_addr4(net_ip_addr), lport, net_addr4(PEER), 89) == 0);
    tcp_close(&sock);
    CHECK("for the socket's close to free", tcbs == 0);
    reset_all();
}

/**
 * Check the ACK rate limit when the socket closes before its FIN is
 * acknowledged (`close_first`), or after. Detached FIN_WAIT_2 starts
 * a fresh limit that carries into TIME_WAIT, as in Linux's time-wait
 * socket.
 */
static void time_wait_detached_rows(int close_first)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 44000, before, skipped;
    uint16_t lport;

    reset_all();
    conn = open_conn(&sock, 89, &peer_seq, &lport);
    before = net_mib.tcp_challenge_ack;
    rx(89, lport, peer_seq, conn->snd_nxt, F_SYN, 65535, (const char *)0, 0);
    CHECK("a SYN before the close draws a challenge ACK", net_mib.tcp_challenge_ack == before + 1u);
    (void)tcp_shutdown(&sock, 0, 1);
    if (close_first) {
        tcp_close(&sock);
    }
    rx(89, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    if (!close_first) {
        tcp_close(&sock);
    }
    CHECK("the block is detached in FIN_WAIT_2", conn->state == TCP_FIN_WAIT_2 && !conn->sock);
    n_segs = 0;
    rx(89, lport, peer_seq - 10u, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("detached FIN_WAIT_2 answers the first old ACK in the same tick",
          n_segs == 1 && last_flags() == F_ACK);

    rx(89, lport, peer_seq, conn->snd_nxt, (uint8_t)(F_FIN | F_ACK), 65535, (const char *)0, 0);
    CHECK("the peer's FIN moves the detached block to TIME_WAIT", conn->state == TCP_TIME_WAIT);
    n_segs = 0;
    skipped = net_mib.tcp_ack_skipped_time_wait;
    rx(89, lport, peer_seq - 10u, 0, F_SYN, 65535, (const char *)0, 0);
    CHECK("TIME_WAIT keeps the limit from detached FIN_WAIT_2",
          n_segs == 0 && net_mib.tcp_ack_skipped_time_wait == skipped + 1u);
    reset_all();
}

/** Run the TIME_WAIT rows for port use, expiry and segment handling. */
static void time_wait_cases(void)
{
    time_wait_rows();
    time_wait_reuse_rows();
    time_wait_attached_rows();
    time_wait_detached_rows(0);
    time_wait_detached_rows(1);
    time_wait_more_rows();
}

/**
 * Tick the clock until the stack has sent a segment more than `before` or
 * `most` ticks have passed; returns the ticks taken.
 */
static unsigned tick_until_sent(unsigned before, unsigned most)
{
    unsigned j;

    for (j = 0; j < most && n_segs == before; j++) {
        kernel_ticks++;
        svc_timers_pass();
    }
    return j;
}

/** Set SO_KEEPALIVE on `sock` with TCP_KEEPIDLE 2, TCP_KEEPINTVL 1 and
 * TCP_KEEPCNT 3. */
static void keep_alive(struct socket *sock)
{
    sock->keepidle = 2;
    sock->keepintvl = 1;
    sock->keepcnt = 3;
    tcp_keepalive_set(sock, 1);
}

/** Let `ticks` ticks pass and return the runs of the timer they took. */
static int passes_for(unsigned ticks)
{
    int n = 0;

    while (ticks-- > 0) {
        kernel_ticks++;
        n += svc_timers_pass();
    }
    return n;
}

/**
 * Check that the one timer runs only for what a connection waits for: two
 * idle connections leave it off; each of two sends again at its own timeout,
 * in one run each; and acknowledged data, a tick after each send, brings no
 * more than one run a timeout. Each run ends with the loopback's drain.
 */
static void timer_rows(void)
{
    struct socket sa, sb;
    struct tcb *a, *b;
    uint32_t seq_a = 51000, seq_b = 52000;
    uint16_t port_a, port_b;
    static uint8_t bytes[100];
    int i, runs = 0;
    unsigned drains;

    reset_all();
    a = open_conn(&sa, 140, &seq_a, &port_a);
    b = open_conn(&sb, 141, &seq_b, &port_b);
    CHECK("two connections cost a run each of the timer after their handshakes at most",
          passes_for(60 * TICK_HZ) <= 2);
    CHECK("and with nothing to wait for it is off",
          svc_timer_left(&tcp_timer) < 0 && !tcp_first_wait && !a->timed && !b->timed);

    a->rto = 2 * TCP_RTO_MIN;
    b->rto = TCP_RTO_MIN;
    CHECK("each sends", tcp_send(&sa, bytes, 100, TCP_SEND_PLAIN) == 100 &&
                            tcp_send(&sb, bytes, 100, TCP_SEND_PLAIN) == 100);
    n_segs = 0;
    CHECK("the one with the shorter timeout sends again first, in one run",
          passes_for(TCP_RTO_MIN) == 1 && n_segs == 1 && read16be(segs[0].data + 2) == 141);
    rx(141, port_b, seq_b, b->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("then the other, in one more",
          passes_for(TCP_RTO_MIN) <= 2 && n_segs == 2 && read16be(segs[1].data + 2) == 140);
    rx(140, port_a, seq_a, a->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    (void)passes_for(4 * TCP_RTO_MIN);

    a->rto = TCP_RTO_MIN;
    drains = loop_drains;
    svc_host_net_drain = count_drain;
    for (i = 0; i < (int)(4 * TCP_RTO_MIN); i++) {
        (void)tcp_send(&sa, bytes, 100, TCP_SEND_PLAIN);
        runs += passes_for(1);
        rx(140, port_a, seq_a, a->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    }
    CHECK("data acknowledged in time brings one run a timeout", runs <= 5 && a->retransmits == 1);
    CHECK("each run delivers what it sent over the loopback",
          loop_drains - drains == (unsigned)runs);
    svc_host_net_drain = NULL;
    reset_all();
    CHECK("a block freed while it waits is gone from the timer",
          !tcp_first_wait && !tcp_waits.rb_node && passes_for(TICK_HZ) <= 1);
}

/**
 * Check what the timer must not forget: an acknowledgement the driver
 * refused, whose block then goes to the TIME_WAIT run at its socket's close,
 * goes at the next tick, and so does one of an idle connection; the data a
 * cork held on a connection that a reset ended never goes; bytes refused on
 * a block that is freed are gone with it; and of six connections refused
 * once, a tick sends for four and the next for two.
 */
static void timer_owed_rows(void)
{
    struct socket sock, six[6];
    struct tcb *conn;
    uint32_t peer_seq = 53000;
    uint16_t lport;
    static uint8_t bytes[100];
    int i;

    reset_all();
    conn = open_conn(&sock, 142, &peer_seq, &lport);
    (void)tcp_shutdown(&sock, 0, 1);
    rx(142, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    n_segs = 0;
    ip_tx_refuse = 1;
    rx(142, lport, peer_seq, conn->snd_nxt, (uint8_t)(F_FIN | F_ACK), 65535, (const char *)0, 0);
    CHECK("the acknowledgement of the FIN is refused",
          conn->state == TCP_TIME_WAIT && conn->ack_owed && n_segs == 0);
    tcp_close(&sock);
    CHECK("and the block joins the TIME_WAIT run", tw_first == conn && conn->tw_listed);
    CHECK("and waits for the next tick too", conn->timed);
    (void)passes_for(1);
    CHECK("which sends it", n_segs == 1 && last_flags() == F_ACK && !conn->ack_owed &&
                                !conn->timed && tw_first == conn);

    reset_all();
    conn = open_conn(&sock, 146, &peer_seq, &lport);
    (void)passes_for(5 * TICK_HZ);
    ip_tx_refuse = 1;
    rx(146, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, "x", 1);
    CHECK("an idle connection's acknowledgement is refused", conn->ack_owed && n_segs == 0);
    (void)passes_for(1);
    CHECK("and goes at the next tick", n_segs == 1 && last_flags() == F_ACK && !conn->ack_owed);

    reset_all();
    conn = open_conn(&sock, 143, &peer_seq, &lport);
    sock.sockflags = SOCK_F_CORK;
    CHECK("a cork holds 100 bytes",
          tcp_send(&sock, bytes, 100, TCP_SEND_PLAIN) == 100 && n_segs == 0 && conn->cork_due != 0);
    rx(143, lport, peer_seq, conn->snd_nxt, F_RST, 65535, (const char *)0, 0);
    (void)passes_for(2 * TICK_HZ);
    CHECK("a reset connection never sends them", conn->state == TCP_CLOSED && n_segs == 0);

    reset_all();
    conn = open_conn(&sock, 144, &peer_seq, &lport);
    ip_tx_refuse = 1;
    CHECK("the driver refuses 100 bytes", tcp_send(&sock, bytes, 100, TCP_SEND_PLAIN) == 100 &&
                                              n_segs == 0 && tcp_owed_first == conn);
    reset_all();
    (void)passes_for(1);
    CHECK("which go with their block", n_segs == 0 && !tcp_owed_first && tcp_owed_count == 0);

    for (i = 0; i < 6; i++) {
        (void)open_conn(&six[i], (uint16_t)(150 + i), &peer_seq, &lport);
    }
    ip_tx_refuse = 6;
    for (i = 0; i < 6; i++) {
        (void)tcp_send(&six[i], bytes, 100, TCP_SEND_PLAIN);
    }
    CHECK("the driver refuses the data of six connections", n_segs == 0 && tcp_owed_count == 6);
    (void)passes_for(1);
    CHECK("a tick sends for four", n_segs == TCP_TICK_PUMPS && tcp_owed_count == 2);
    (void)passes_for(1);
    CHECK("and the next for the two others", n_segs == 6 && tcp_owed_count == 0);
    reset_all();
}

/**
 * Check that a detached block goes at its limit and not at a later deadline
 * of its own: one whose data no one acknowledges after TCP_ORPHAN_TICKS, one
 * in FIN_WAIT_2 after TCP_FIN_WAIT2_TICKS, and one whose socket held it in
 * TIME_WAIT for five quiet seconds 60 s after the peer's FIN.
 */
static void timer_limit_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 55000;
    uint16_t lport;
    static uint8_t bytes[100];

    reset_all();
    (void)open_conn(&sock, 147, &peer_seq, &lport);
    (void)tcp_send(&sock, bytes, 100, TCP_SEND_PLAIN);
    tcp_close(&sock);
    (void)passes_for(TCP_ORPHAN_TICKS - 1);
    CHECK("a detached block nobody answers stays until its limit", tcbs != 0);
    (void)passes_for(1);
    CHECK("and goes then", tcbs == 0);

    reset_all();
    conn = open_conn(&sock, 148, &peer_seq, &lport);
    tcp_close(&sock);
    rx(148, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    (void)passes_for(TCP_FIN_WAIT2_TICKS - 1);
    CHECK("one in FIN_WAIT_2 stays until its limit", tcbs == conn);
    (void)passes_for(1);
    CHECK("and goes then too", tcbs == 0);

    reset_all();
    conn = open_conn(&sock, 149, &peer_seq, &lport);
    (void)tcp_shutdown(&sock, 0, 1);
    rx(149, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    (void)passes_for(TCP_FIN_WAIT2_TICKS);
    rx(149, lport, peer_seq, conn->snd_nxt, (uint8_t)(F_FIN | F_ACK), 65535, (const char *)0, 0);
    (void)passes_for(5 * TICK_HZ);
    CHECK("a socket holds a block in TIME_WAIT with the timer off",
          conn->state == TCP_TIME_WAIT && svc_timer_left(&tcp_timer) < 0);
    tcp_close(&sock);
    (void)passes_for(TCP_2MSL_TICKS - 5 * TICK_HZ - 1);
    CHECK("its TIME_WAIT lasts 60 s from the FIN", tcbs == conn);
    (void)passes_for(1);
    CHECK("and ends then", tcbs == 0);
}

/**
 * Check when the keepalive looks: an option set before `connect` counts from
 * the handshake; data in flight puts the probe off until the idle time after
 * its acknowledgement; a shorter TCP_KEEPIDLE applies at once; and an option
 * cleared and set again starts the idle time anew.
 */
static void keepalive_timer_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 54000;
    uint16_t lport;
    static uint8_t bytes[100];

    reset_all();
    sock_clear(&sock);
    keep_alive(&sock);
    CHECK("a socket with SO_KEEPALIVE connects", tcp_connect(&sock, net_addr4(PEER), 145) == 0);
    conn = sock.tcb;
    lport = read16be(segs[0].data + 0);
    rx(145, lport, peer_seq, conn->snd_nxt, (uint8_t)(F_SYN | F_ACK), 65535, (const char *)0, 0);
    peer_seq++;
    n_segs = 0;
    CHECK("its first probe goes TCP_KEEPIDLE after the handshake",
          tick_until_sent(0, 3 * TICK_HZ) == 2 * TICK_HZ + 1 && conn->ka_probes == 1);
    rx(145, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);

    CHECK("100 bytes go", tcp_send(&sock, bytes, 100, TCP_SEND_PLAIN) == 100);
    (void)passes_for(5 * TICK_HZ);
    CHECK("no probe goes while they are in flight", conn->ka_probes == 0 && conn->retransmits > 0);
    rx(145, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    n_segs = 0;
    CHECK("and one TCP_KEEPIDLE after their acknowledgement",
          tick_until_sent(0, 3 * TICK_HZ) == 2 * TICK_HZ && conn->ka_probes == 1);
    rx(145, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);

    sock.keepidle = 100;
    tcp_keepalive_changed(&sock);
    n_segs = 0;
    (void)passes_for(10 * TICK_HZ);
    CHECK("a longer TCP_KEEPIDLE holds the probe back", n_segs == 0);
    sock.keepidle = 12;
    tcp_keepalive_changed(&sock);
    CHECK("a shorter one applies at once", tick_until_sent(0, 3 * TICK_HZ) == 2 * TICK_HZ);
    rx(145, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);

    sock.keepidle = 2;
    (void)passes_for(TICK_HZ);
    tcp_keepalive_set(&sock, 0);
    tcp_keepalive_set(&sock, 1);
    n_segs = 0;
    CHECK("cleared and set again after an idle second, it waits TCP_KEEPIDLE from then",
          tick_until_sent(0, 3 * TICK_HZ) == 2 * TICK_HZ + 1);
    CHECK("and between two probes the timer runs once",
          passes_for(TICK_HZ) == 1 && conn->ka_probes == 2);
    rx(145, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);

    tcp_keepalive_set(&sock, 0);
    n_segs = 0;
    (void)passes_for(20 * TICK_HZ);
    CHECK("without the option no probe goes, and the timer is off",
          n_segs == 0 && svc_timer_left(&tcp_timer) < 0);
    reset_all();
}

/**
 * Check keepalive: an idle connection without SO_KEEPALIVE sends nothing;
 * with it and TCP_KEEPIDLE 2, TCP_KEEPINTVL 1 and TCP_KEEPCNT 3, the first
 * probe goes two seconds after the option is seen, one byte at snd_una less
 * one; an answer starts the wait again; three unanswered probes a second
 * apart are followed a second later by a reset and the connection's end
 * with ETIMEDOUT, each probe counted in TCPKeepAlive. A peer's own probe, a
 * bare acknowledgement below rcv_nxt, is answered.
 */
static void keepalive_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 21000, probes = net_mib.tcp_keepalive;
    uint16_t lport;
    unsigned waits[4], i;

    reset_all();
    conn = open_conn(&sock, 97, &peer_seq, &lport);
    rx(97, lport, peer_seq - 1, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("a peer's keepalive probe is answered",
          n_segs == 1 && last_flags() == F_ACK && read32be(segs[0].data + 8) == peer_seq);
    n_segs = 0;
    CHECK("an idle connection without SO_KEEPALIVE sends nothing",
          tick_until_sent(0, 3 * TICK_HZ) == 3 * TICK_HZ);
    keep_alive(&sock);
    kernel_ticks++;
    svc_timers_pass();
    CHECK("the first probe goes after TCP_KEEPIDLE",
          tick_until_sent(0, 3 * TICK_HZ) == 2 * TICK_HZ && n_segs == 1);
    CHECK("an acknowledgement at snd_una less one",
          segs[0].len == TCP_HDR_SIZE && read32be(segs[0].data + 4) == conn->snd_una - 1 &&
              segs[0].data[13] == F_ACK);
    rx(97, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("an answer clears the count", conn->ka_probes == 0);
    n_segs = 0;
    for (i = 0; i < 4; i++) {
        waits[i] = tick_until_sent(i, 3 * TICK_HZ);
    }
    CHECK("unanswered, the probes go a second apart after the idle time",
          waits[0] == 2 * TICK_HZ && waits[1] == TICK_HZ && waits[2] == TICK_HZ);
    CHECK("and a second after the third the peer is reset",
          waits[3] == TICK_HZ && n_segs == 4 && last_flags() == (F_RST | F_ACK));
    CHECK("and the connection ends with ETIMEDOUT",
          conn->state == TCP_CLOSED && conn->so_error == ETIMEDOUT);
    CHECK("each probe counted", net_mib.tcp_keepalive == probes + 4);
}

/**
 * Check that the retransmission timer keeps the tick count when one call of
 * the timer follows several ticks, as the boot processor's does after ticks
 * that came with interrupts off: with a call every fourth tick, the segment
 * goes again a timeout after it was sent, and not after a timeout's calls.
 */
static void skipped_tick_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 24000, sent, rto;
    uint16_t lport;
    static uint8_t bytes[100];
    unsigned calls = 0;

    reset_all();
    conn = open_conn(&sock, 99, &peer_seq, &lport);
    n_segs = 0;
    CHECK("skipped ticks: data goes out",
          tcp_send(&sock, bytes, 100, TCP_SEND_PLAIN) == 100 && n_segs == 1);
    sent = (uint32_t)kernel_ticks;
    rto = conn->rto;
    n_segs = 0;
    while (n_segs == 0 && calls < 2 * TCP_RTO_MAX) {
        kernel_ticks += 4;
        svc_timers_pass();
        calls++;
    }
    CHECK("calls four ticks apart send it again within four ticks after the timeout",
          n_segs == 1 && kernel_ticks - sent >= rto && kernel_ticks - sent < rto + 4);
}

/**
 * Open a connection to `port`, close the peer's window and queue 100 bytes
 * behind it, so that nothing is in flight and the zero-window probe timer
 * runs. Returns the control block.
 */
static struct tcb *zero_window_conn(struct socket *sock, uint16_t port, uint32_t *peer_seq,
                                    uint16_t *lport)
{
    static uint8_t bytes[100];
    struct tcb *conn;

    reset_all();
    conn = open_conn(sock, port, peer_seq, lport);
    rx(port, *lport, *peer_seq, conn->snd_nxt, F_ACK, 0, (const char *)0, 0);
    CHECK("zero window: 100 bytes are queued behind it",
          tcp_send(sock, bytes, 100, TCP_SEND_PLAIN) == 100 && n_segs == 0 && conn->zwp_due != 0);
    return conn;
}

/** The wait Linux's tcp_probe0_when gives after `k` probes from `base`:
 * `base` doubled `k` times, up to its TCP_RTO_MAX of 120 s. */
static uint32_t probe_wait(uint32_t base, unsigned k)
{
    uint32_t most = TCP_MS(120000);

    while (k-- > 0 && base < most) {
        base <<= 1;
    }
    return base < most ? base : most;
}

/**
 * Tick the clock, one call of the timer a tick, for at most `most` ticks
 * or until `conn` leaves ESTABLISHED; each segment the stack sends is
 * answered with an acknowledgement of snd_una and a closed window when
 * `answer` is set. Returns the ticks taken.
 */
static unsigned tick_until_closed(struct tcb *conn, uint16_t port, uint16_t lport,
                                  uint32_t peer_seq, int answer, unsigned most)
{
    unsigned j, before;

    for (j = 0; j < most && conn->state == TCP_ESTABLISHED; j++) {
        before = n_segs;
        kernel_ticks++;
        svc_timers_pass();
        if (answer && n_segs != before && conn->state == TCP_ESTABLISHED) {
            rx(port, lport, peer_seq, conn->snd_una, F_ACK, 0, (const char *)0, 0);
        }
    }
    return j;
}

/**
 * Check zero-window probing against Linux's tcp_probe_timer: to a silent
 * peer the first probe, an acknowledgement of no data at snd_una less one,
 * goes a timeout after the window closed and each later one after twice the
 * wait before it, up to 120 s; once
 * tcp_retries2, 15, probes have gone unanswered, the next expiry gives the
 * connection up with ETIMEDOUT, counted in TCPAbortOnTimeout, and sends no
 * reset. A peer that answers each probe with the window still closed keeps
 * the connection past that many, the waits still doubling, and its opened
 * window sends the data and ends the back-off. With TCP_USER_TIMEOUT 5000,
 * an answering peer's connection is given up five seconds after the first
 * probe. With a call of the timer every fourth tick, the first probe goes
 * within four ticks of its deadline.
 */
static void zero_window_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 26000, base, first, aborts = net_mib.tcp_abort_on_timeout;
    uint16_t lport;
    unsigned k, wait, doubling = 1, calls = 0;

    conn = zero_window_conn(&sock, 101, &peer_seq, &lport);
    base = conn->rto > TCP_RTO_MIN ? conn->rto : TCP_RTO_MIN;
    for (k = 0; k < 15; k++) {
        wait = tick_until_sent(k, 2 * TCP_PROBE_MAX);
        doubling &= wait == (k == 0 ? conn->rto : probe_wait(base, k));
    }
    CHECK("silent peer: each probe is an acknowledgement of no data at snd_una less one",
          segs[14].len == TCP_HDR_SIZE && read32be(segs[14].data + 4) == conn->snd_una - 1u);
    CHECK("the first a timeout after the window closed, each later one twice the wait before it",
          doubling);
    CHECK("up to 120 s", wait == TCP_MS(120000));
    CHECK("fifteen probes go unanswered",
          n_segs == 15 && conn->state == TCP_ESTABLISHED && conn->zwp_probes == 15);
    wait = tick_until_closed(conn, 101, lport, peer_seq, 0, 2 * TCP_PROBE_MAX);
    CHECK("the next expiry gives the connection up with ETIMEDOUT",
          wait == probe_wait(base, 15) && conn->state == TCP_CLOSED && conn->so_error == ETIMEDOUT);
    CHECK("counted as an abort on timeout, with no reset sent",
          net_mib.tcp_abort_on_timeout == aborts + 1 && n_segs == 15);

    conn = zero_window_conn(&sock, 102, &peer_seq, &lport);
    doubling = 1;
    for (k = 0; k < 20; k++) {
        wait = tick_until_sent(k, 2 * TCP_PROBE_MAX);
        doubling &= wait == (k == 0 ? conn->rto : probe_wait(base, k));
        rx(102, lport, peer_seq, conn->snd_una, F_ACK, 0, (const char *)0, 0);
    }
    CHECK("answering peer: twenty probes, each answered, keep the connection",
          n_segs == 20 && conn->state == TCP_ESTABLISHED && conn->zwp_probes == 0);
    CHECK("while the waits double as to a silent peer", doubling);
    n_segs = 0;
    rx(102, lport, peer_seq, conn->snd_una, F_ACK, 65535, (const char *)0, 0);
    CHECK("the opened window sends the data and ends the back-off",
          n_segs == 1 && segs[0].len == TCP_HDR_SIZE + 100 && conn->zwp_backoff == 0 &&
              conn->zwp_stamp == 0 && conn->zwp_due == 0);

    conn = zero_window_conn(&sock, 103, &peer_seq, &lport);
    sock.user_timeout = 5000;
    (void)tick_until_sent(0, 2 * TCP_PROBE_MAX);
    first = (uint32_t)kernel_ticks;
    rx(103, lport, peer_seq, conn->snd_una, F_ACK, 0, (const char *)0, 0);
    (void)tick_until_closed(conn, 103, lport, peer_seq, 1, 60u * TICK_HZ);
    CHECK("TCP_USER_TIMEOUT ends an answered probing five seconds after its first probe",
          conn->state == TCP_CLOSED && conn->so_error == ETIMEDOUT &&
              kernel_ticks - first == TCP_MS(5000));

    conn = zero_window_conn(&sock, 104, &peer_seq, &lport);
    first = (uint32_t)kernel_ticks;
    while (n_segs == 0 && calls < 2 * TCP_RTO_MAX) {
        kernel_ticks += 4;
        svc_timers_pass();
        calls++;
    }
    CHECK("calls four ticks apart send the first probe within four ticks of its deadline",
          n_segs == 1 && kernel_ticks - first >= conn->rto && kernel_ticks - first < conn->rto + 4);
}

/**
 * Open a connection to `port`, send 100 bytes into the peer's open window,
 * and take the peer's acknowledgement of 50 of them with its window closed,
 * so that 50 bytes are in flight behind a closed window. Returns the
 * control block.
 */
static struct tcb *zero_window_flight(struct socket *sock, uint16_t port, uint32_t *peer_seq,
                                      uint16_t *lport)
{
    static uint8_t bytes[100];
    struct tcb *conn;

    reset_all();
    conn = open_conn(sock, port, peer_seq, lport);
    CHECK("closed over data in flight: 100 bytes go",
          tcp_send(sock, bytes, 100, TCP_SEND_PLAIN) == 100);
    rx(port, *lport, *peer_seq, conn->snd_una + 50u, F_ACK, 0, (const char *)0, 0);
    CHECK("and 50 of them are acknowledged with the window closed",
          conn->snd_wnd == 0 && conn->snd_nxt - conn->snd_una == 50u);
    n_segs = 0;
    return conn;
}

/**
 * Check a window closed over data in flight against Linux's
 * tcp_retransmit_timer and tcp_rtx_probe0_timed_out: each timeout sends the
 * oldest data unacknowledged again past the closed window, counted in
 * TCPRetransSegs and in no TCPTimeouts, and a peer that answers each one
 * with its window still closed keeps the connection past the 924.6 s the
 * retransmissions of unanswered data give up after. A peer that then goes
 * silent ends it once no acknowledgement has been received for 240 s before
 * a timeout's deadline, at the first timeout after that. With
 * TCP_USER_TIMEOUT 5000, an answering peer's connection is given up just
 * past five seconds after the first probe. An acknowledgement of snd_una in
 * a segment that starts past the window offered, or ends before the data
 * this side has acknowledged, renews no `rcv_stamp`, as Linux's
 * tcp_sequence drops it before tcp_ack; one in a segment at rcv_nxt does.
 */
static void zero_window_flight_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 26500, timeouts, retrans, last, first;
    uint16_t lport;

    conn = zero_window_flight(&sock, 106, &peer_seq, &lport);
    timeouts = net_mib.tcp_timeouts;
    retrans = net_mib.tcp_retrans_segs;
    (void)tick_until_sent(0, 2 * TCP_RTO_MAX);
    CHECK("the timeout probes with the 50 bytes in flight from snd_una",
          n_segs == 1 && segs[0].len == TCP_HDR_SIZE + 50u &&
              read32be(segs[0].data + 4) == conn->snd_una);
    CHECK("counted in TCPRetransSegs", net_mib.tcp_retrans_segs == retrans + 1);
    rx(106, lport, peer_seq, conn->snd_una, F_ACK, 0, (const char *)0, 0);
    (void)tick_until_closed(conn, 106, lport, peer_seq, 1, 1200u * TICK_HZ);
    CHECK("a peer that answers every probe keeps the connection for 1200 s",
          conn->state == TCP_ESTABLISHED && conn->snd_nxt - conn->snd_una == 50u);
    CHECK("and the probes count in no TCPTimeouts", net_mib.tcp_timeouts == timeouts);
    last = conn->rcv_stamp;
    (void)tick_until_closed(conn, 106, lport, peer_seq, 0, 2 * TCP_PROBE_MAX + 2 * TCP_RTO_MAX);
    CHECK("a peer gone silent ends it at the first timeout 240 s after its last answer",
          conn->state == TCP_CLOSED && conn->so_error == ETIMEDOUT &&
              kernel_ticks - last > 2 * TCP_PROBE_MAX &&
              kernel_ticks - last <= 2 * TCP_PROBE_MAX + TCP_RTO_MAX);

    conn = zero_window_flight(&sock, 107, &peer_seq, &lport);
    sock.user_timeout = 5000;
    (void)tick_until_sent(0, 2 * TCP_RTO_MAX);
    first = (uint32_t)kernel_ticks;
    rx(107, lport, peer_seq, conn->snd_una, F_ACK, 0, (const char *)0, 0);
    (void)tick_until_closed(conn, 107, lport, peer_seq, 1, 60u * TICK_HZ);
    CHECK("TCP_USER_TIMEOUT ends an answered probing just past five seconds from the first probe",
          conn->state == TCP_CLOSED && conn->so_error == ETIMEDOUT &&
              kernel_ticks - first > TCP_MS(5000) && kernel_ticks - first <= TCP_MS(5000) + 2u);

    conn = zero_window_flight(&sock, 111, &peer_seq, &lport);
    last = conn->rcv_stamp;
    kernel_ticks += 100;
    rx(111, lport, conn->rcv_adv + 1u, conn->snd_una, F_ACK, 0, (const char *)0, 0);
    CHECK("an acknowledgement in a segment past the window offered renews no stamp",
          conn->rcv_stamp == last);
    rx(111, lport, peer_seq - 1u, conn->snd_una, F_ACK, 0, (const char *)0, 0);
    CHECK("nor one in a segment that ends before the data acknowledged", conn->rcv_stamp == last);
    rx(111, lport, peer_seq, conn->snd_una, F_ACK, 0, "x", 1);
    CHECK("one in a segment at rcv_nxt renews it",
          conn->rcv_stamp == (uint32_t)kernel_ticks && conn->state == TCP_ESTABLISHED);
}

/**
 * Check the first probe of a window closed over data in flight against
 * Linux's tcp_retransmit_timer, which counts its give-up from the oldest
 * data's send when no retransmission came first: with TCP_USER_TIMEOUT
 * 5000, data sent at 0 and a partial acknowledgement at 4.9 s that closes
 * the window, the first probe, at 5.9 s, gives the connection up. When the
 * data the acknowledgement leaves was sent at 4 s, the same probe goes and
 * the connection stays.
 */
static void first_probe_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 27500, first;
    uint16_t lport;
    static uint8_t bytes[100];

    reset_all();
    conn = open_conn(&sock, 113, &peer_seq, &lport);
    sock.user_timeout = 5000;
    sock.sockflags |= SOCK_F_NODELAY;
    conn->rto = TCP_MS(6000);
    first = (uint32_t)kernel_ticks;
    CHECK("first probe: 100 bytes go at 0",
          tcp_send(&sock, bytes, 100, TCP_SEND_PLAIN) == 100 && n_segs == 1);
    while (kernel_ticks - first < TCP_MS(4900)) {
        kernel_ticks++;
        svc_timers_pass();
    }
    conn->rto = TCP_MS(1000);
    rx(113, lport, peer_seq, conn->snd_una + 50u, F_ACK, 0, (const char *)0, 0);
    CHECK("a partial acknowledgement at 4.9 s closes the window over the other 50",
          conn->snd_wnd == 0 && conn->snd_nxt - conn->snd_una == 50u && conn->retx_stamp == 0);
    n_segs = 0;
    while (conn->state == TCP_ESTABLISHED && n_segs == 0 && kernel_ticks - first < TCP_MS(7000)) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("the first probe, at 5.9 s, gives the connection up, counting from the send at 0",
          conn->state == TCP_CLOSED && conn->so_error == ETIMEDOUT && n_segs <= 1 &&
              kernel_ticks - first == TCP_MS(5900));

    reset_all();
    conn = open_conn(&sock, 114, &peer_seq, &lport);
    sock.user_timeout = 5000;
    sock.sockflags |= SOCK_F_NODELAY;
    conn->rto = TCP_MS(6000);
    first = (uint32_t)kernel_ticks;
    CHECK("first probe: 50 bytes go at 0",
          tcp_send(&sock, bytes, 50, TCP_SEND_PLAIN) == 50 && n_segs == 1);
    while (kernel_ticks - first < TCP_MS(4000)) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("and 50 more at 4 s", tcp_send(&sock, bytes, 50, TCP_SEND_PLAIN) == 50 && n_segs == 2);
    while (kernel_ticks - first < TCP_MS(4900)) {
        kernel_ticks++;
        svc_timers_pass();
    }
    conn->rto = TCP_MS(1000);
    conn->rtt_start = 0; /* no round-trip sample, so the timeout stays 1 s */
    rx(114, lport, peer_seq, conn->snd_una + 50u, F_ACK, 0, (const char *)0, 0);
    n_segs = 0;
    while (conn->state == TCP_ESTABLISHED && n_segs == 0 && kernel_ticks - first < TCP_MS(7000)) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK(
        "when the data left was sent at 4 s the first probe goes at 5.9 s and the connection stays",
        conn->state == TCP_ESTABLISHED && n_segs == 1 && kernel_ticks - first == TCP_MS(5900) &&
            read32be(segs[0].data + 4) == conn->snd_una);
}

/**
 * Check segments outside the receive window, against Linux's
 * tcp_validate_incoming. An old acknowledgement in a segment
 * below the receive window moves neither snd_una nor the window, and three
 * duplicates of snd_una there count no duplicate; such a segment is
 * answered with an acknowledgement of rcv_nxt once per 500 ms, the answers
 * held back counted in TCPACKSkippedSeq, while data outside the window is
 * answered each time, a resend of data taken counted in DelayedACKLost.
 */
static void out_of_window_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 28000, una, wnd, skipped, lost;
    uint16_t lport;
    static uint8_t bytes[4 * TCP_MSS];
    unsigned j, got;

    reset_all();
    conn = open_conn(&sock, 112, &peer_seq, &lport);
    CHECK("out of window: four segments go",
          tcp_send(&sock, bytes, (int)sizeof(bytes), TCP_SEND_PLAIN) == (int)sizeof(bytes) &&
              n_segs == 4);
    una = conn->snd_una;
    wnd = conn->snd_wnd;
    skipped = net_mib.tcp_ack_skipped_seq;
    n_segs = 0;
    rx(112, lport, peer_seq - 1u, conn->snd_nxt, F_ACK, 1000, (const char *)0, 0);
    CHECK("an old ACK below the window moves neither snd_una nor the window",
          conn->snd_una == una && conn->snd_wnd == wnd);
    CHECK("and is answered with an acknowledgement of rcv_nxt",
          n_segs == 1 && last_flags() == F_ACK && read32be(segs[0].data + 8) == peer_seq);
    n_segs = 0;
    for (j = 0; j < 3; j++) {
        rx(112, lport, peer_seq - 1u, una, F_ACK, (uint16_t)wnd, (const char *)0, 0);
    }
    CHECK("three duplicates of snd_una below the window count none and send nothing",
          conn->dup_acks == 0 && conn->recovering == 0 && n_segs == 0);
    CHECK("their answers held back, counted in TCPACKSkippedSeq",
          net_mib.tcp_ack_skipped_seq == skipped + 3);
    kernel_ticks += TCP_INVALID_RATELIMIT - 1;
    rx(112, lport, peer_seq - 1u, una, F_ACK, (uint16_t)wnd, (const char *)0, 0);
    CHECK("one 499 ms after the answer is not answered", n_segs == 0);
    kernel_ticks++;
    rx(112, lport, peer_seq - 1u, una, F_ACK, (uint16_t)wnd, (const char *)0, 0);
    CHECK("and one 500 ms after it is", n_segs == 1 && last_flags() == F_ACK);

    n_segs = 0;
    lost = net_mib.tcp_delayed_ack_lost;
    got = delivered_bytes;
    rx(112, lport, peer_seq - 8u, una, F_ACK, (uint16_t)wnd, "abcd", 4);
    rx(112, lport, conn->rcv_adv + 1u, una, F_ACK, (uint16_t)wnd, "efgh", 4);
    CHECK("data outside the window is answered each time, within the 500 ms",
          n_segs == 2 && conn->rcv_nxt == peer_seq && delivered_bytes == got);
    CHECK("and a resend of data taken counts in DelayedACKLost",
          net_mib.tcp_delayed_ack_lost == lost + 1);
}

/**
 * Check segments whose flags or acknowledgement a connection refuses,
 * against Linux's tcp_validate_incoming and tcp_ack: a SYN draws a
 * challenge acknowledgement, counted in TCPSYNChallenge, TCPChallengeACK and
 * InErrs; a segment that acknowledges data never sent is dropped
 * unanswered in ESTABLISHED and answered with a challenge in CLOSE_WAIT;
 * one without ACK is dropped; and one whose acknowledgement is further
 * below snd_una than the peer has acknowledged draws a challenge, while an
 * old one nearer is taken without its window.
 */
static void refused_ack_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 28500, una, wnd, syns, challenges, inerrs;
    uint16_t lport;
    static uint8_t bytes[4 * TCP_MSS];
    unsigned got;

    reset_all();
    conn = open_conn(&sock, 115, &peer_seq, &lport);
    got = delivered_bytes;
    CHECK("refused acknowledgements: four segments go",
          tcp_send(&sock, bytes, (int)sizeof(bytes), TCP_SEND_PLAIN) == (int)sizeof(bytes) &&
              n_segs == 4);
    una = conn->snd_una;
    wnd = conn->snd_wnd;
    n_segs = 0;
    syns = net_mib.tcp_syn_challenge;
    challenges = net_mib.tcp_challenge_ack;
    inerrs = net_mib.tcp_in_errs;
    rx(115, lport, peer_seq, una, F_SYN, 1000, (const char *)0, 0);
    CHECK("a SYN in ESTABLISHED draws a challenge acknowledgement and changes nothing",
          n_segs == 1 && last_flags() == F_ACK && conn->state == TCP_ESTABLISHED &&
              conn->snd_wnd == wnd);
    CHECK("counted in TCPSYNChallenge, TCPChallengeACK and InErrs",
          net_mib.tcp_syn_challenge == syns + 1 && net_mib.tcp_challenge_ack == challenges + 1 &&
              net_mib.tcp_in_errs == inerrs + 1);

    kernel_ticks += TCP_INVALID_RATELIMIT;
    n_segs = 0;
    rx(115, lport, peer_seq, conn->snd_nxt + 1u, F_ACK, (uint16_t)wnd, "ijkl", 4);
    CHECK("a segment that acknowledges data never sent is dropped unanswered in ESTABLISHED",
          n_segs == 0 && conn->rcv_nxt == peer_seq && delivered_bytes == got &&
              conn->snd_una == una);
    rx(115, lport, peer_seq, 0, 0, (uint16_t)wnd, "ijkl", 4);
    CHECK("and so is one without ACK", n_segs == 0 && conn->rcv_nxt == peer_seq);

    rx(115, lport, peer_seq, conn->snd_nxt, F_ACK, (uint16_t)wnd, (const char *)0, 0);
    n_segs = 0;
    challenges = net_mib.tcp_challenge_ack;
    rx(115, lport, peer_seq, conn->iss - 1u, F_ACK, 1000, "ijkl", 4);
    CHECK("an acknowledgement below snd_una by more than the peer acknowledged draws a challenge",
          n_segs == 1 && net_mib.tcp_challenge_ack == challenges + 1 && conn->rcv_nxt == peer_seq &&
              conn->snd_wnd == wnd);
    rx(115, lport, peer_seq, conn->iss + 1u, F_ACK, 1000, "ijkl", 4);
    CHECK("an old one nearer is taken with its data and without its window",
          conn->rcv_nxt == peer_seq + 4u && conn->snd_wnd == wnd);
    peer_seq += 4u;

    rx(115, lport, peer_seq, conn->snd_nxt, (uint8_t)(F_ACK | F_FIN), (uint16_t)wnd,
       (const char *)0, 0);
    peer_seq++;
    CHECK("the peer's FIN leads to CLOSE_WAIT", conn->state == TCP_CLOSE_WAIT);
    kernel_ticks += TCP_INVALID_RATELIMIT;
    n_segs = 0;
    challenges = net_mib.tcp_challenge_ack;
    rx(115, lport, peer_seq, conn->snd_nxt + 1u, F_ACK, (uint16_t)wnd, (const char *)0, 0);
    CHECK("there an acknowledgement of data never sent draws a challenge",
          n_segs == 1 && last_flags() == F_ACK && net_mib.tcp_challenge_ack == challenges + 1);
}

/**
 * Check that only an acceptable acknowledgement answers keepalive probes,
 * as Linux's tcp_ack clears icsk_probes_out only past its checks of the
 * acknowledgement. With TCP_KEEPIDLE 2, TCP_KEEPINTVL 1 and TCP_KEEPCNT 3,
 * in-order data with an old acknowledgement after a probe moves the idle
 * clock, as Linux's lrcvtime, so the next probe goes two seconds later, and
 * keeps the count; an acknowledgement of snd_una clears it. A peer that
 * sends, every 250 ms after a first probe, a segment outside the receive
 * window, one without ACK, one that acknowledges data never sent, one
 * whose acknowledgement is further below snd_una than the peer has
 * acknowledged, and an old pure acknowledgement, is reset three seconds
 * after that probe, as a silent one is.
 */
static void keepalive_refused_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 29500, una, first;
    uint16_t lport;
    static uint8_t bytes[100];
    unsigned j;

    reset_all();
    conn = open_conn(&sock, 116, &peer_seq, &lport);
    CHECK("keepalive refusals: 100 bytes go", tcp_send(&sock, bytes, 100, TCP_SEND_PLAIN) == 100);
    rx(116, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    una = conn->snd_una;
    keep_alive(&sock);
    kernel_ticks++;
    svc_timers_pass();
    n_segs = 0;
    (void)tick_until_sent(0, 3 * TICK_HZ);
    CHECK("the first probe goes", n_segs == 1 && conn->ka_probes == 1);
    rx(116, lport, peer_seq, una - 1u, F_ACK, 65535, "ab", 2);
    peer_seq += 2u;
    CHECK("in-order data with an old acknowledgement moves the idle clock and keeps the count",
          conn->rcv_nxt == peer_seq && conn->ka_since == (uint32_t)kernel_ticks &&
              conn->ka_probes == 1);
    n_segs = 0;
    CHECK("so the next probe goes the idle time after it",
          tick_until_sent(0, 3 * TICK_HZ) == 2 * TICK_HZ && conn->ka_probes == 2);
    rx(116, lport, peer_seq, una, F_ACK, 65535, (const char *)0, 0);
    CHECK("an acknowledgement of snd_una clears the count", conn->ka_probes == 0);

    n_segs = 0;
    (void)tick_until_sent(0, 3 * TICK_HZ);
    first = (uint32_t)kernel_ticks;
    for (j = 0; j < 5 * TICK_HZ && conn->state == TCP_ESTABLISHED; j++) {
        kernel_ticks++;
        if (j % 250 == 0) {
            rx(116, lport, peer_seq - 1u, una, F_ACK, 65535, (const char *)0, 0);
            rx(116, lport, peer_seq, 0, 0, 65535, (const char *)0, 0);
            rx(116, lport, peer_seq, conn->snd_nxt + 1u, F_ACK, 65535, (const char *)0, 0);
            rx(116, lport, peer_seq, conn->iss - 1u, F_ACK, 65535, (const char *)0, 0);
            rx(116, lport, peer_seq, una - 1u, F_ACK, 65535, (const char *)0, 0);
        }
        svc_timers_pass();
    }
    CHECK("segments with no acceptable acknowledgement answer no probe: reset 3 s after the first",
          conn->state == TCP_CLOSED && conn->so_error == ETIMEDOUT &&
              kernel_ticks - first == 3u * TICK_HZ);
}

/**
 * Check segments the peer sent again because this side's acknowledgement
 * was lost, as Linux's tcp_data_queue takes them: a resend of a whole
 * segment inside the receive window is acknowledged, delivers nothing and
 * counts in DelayedACKLost; after the peer's FIN, in CLOSE_WAIT, so is the
 * FIN sent again, alone or with the data before it.
 */
static void resent_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 30500, lost;
    uint16_t lport;
    unsigned got;

    reset_all();
    conn = open_conn(&sock, 117, &peer_seq, &lport);
    rx(117, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, "abcd", 4);
    peer_seq += 4u;
    n_segs = 0;
    lost = net_mib.tcp_delayed_ack_lost;
    got = delivered_bytes;
    rx(117, lport, peer_seq - 4u, conn->snd_nxt, F_ACK, 65535, "abcd", 4);
    CHECK("a whole segment sent again inside the window is acknowledged, counted in DelayedACKLost",
          n_segs == 1 && last_flags() == F_ACK && net_mib.tcp_delayed_ack_lost == lost + 1 &&
              delivered_bytes == got && conn->rcv_nxt == peer_seq);

    rx(117, lport, peer_seq, conn->snd_nxt, (uint8_t)(F_ACK | F_FIN), 65535, "efgh", 4);
    peer_seq += 5u;
    CHECK("data and the peer's FIN lead to CLOSE_WAIT",
          conn->state == TCP_CLOSE_WAIT && conn->rcv_nxt == peer_seq);
    n_segs = 0;
    lost = net_mib.tcp_delayed_ack_lost;
    rx(117, lport, peer_seq - 1u, conn->snd_nxt, (uint8_t)(F_ACK | F_FIN), 65535, (const char *)0,
       0);
    CHECK("there the FIN sent again is acknowledged and counted",
          n_segs == 1 && last_flags() == F_ACK && read32be(segs[0].data + 8) == peer_seq &&
              net_mib.tcp_delayed_ack_lost == lost + 1);
    rx(117, lport, peer_seq - 5u, conn->snd_nxt, (uint8_t)(F_ACK | F_FIN), 65535, "efgh", 4);
    CHECK("and so is the FIN sent again with its data",
          n_segs == 2 && net_mib.tcp_delayed_ack_lost == lost + 2 && delivered_bytes == got + 4u &&
              conn->state == TCP_CLOSE_WAIT);
}

/**
 * Check the send history of a window closed over data in flight past its
 * TCP_SENT_RUNS runs kept in the control block: with TCP_USER_TIMEOUT
 * 5000, sixteen sends 50 ms apart from 0 and a seventeenth at 2 s keep
 * seventeen runs; a partial acknowledgement at 4.9 s of the first fifteen
 * closes the window over the last two, and the first probe, at 5.9 s,
 * gives the connection up, counting from the sixteenth send, at 0.75 s, as
 * Linux counts from the head segment's own stamp. A history that merged
 * the seventeenth send into the sixteenth would count from 2 s and keep it.
 */
static void sent_history_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 31500, first;
    uint16_t lport;
    static uint8_t bytes[5];
    unsigned k;
    int ok = 1;

    reset_all();
    conn = open_conn(&sock, 118, &peer_seq, &lport);
    sock.sockflags |= SOCK_F_NODELAY;
    sock.user_timeout = 5000;
    conn->rto = TCP_MS(6000);
    first = (uint32_t)kernel_ticks;
    for (k = 0; k < 17; k++) {
        uint32_t at = k < 16 ? TCP_MS(50) * k : TCP_MS(2000);

        while (kernel_ticks - first < at) {
            kernel_ticks++;
            svc_timers_pass();
        }
        ok &= tcp_send(&sock, bytes, 5, TCP_SEND_PLAIN) == 5;
    }
    CHECK("send history: seventeen sends keep seventeen runs, past the block's sixteen",
          ok && n_segs == 17 && conn->sent_runs == 17 && conn->sent_more != 0);
    while (kernel_ticks - first < TCP_MS(4900)) {
        kernel_ticks++;
        svc_timers_pass();
    }
    conn->rto = TCP_MS(1000);
    conn->rtt_start = 0; /* no round-trip sample, so the timeout stays 1 s */
    rx(118, lport, peer_seq, conn->snd_una + 75u, F_ACK, 0, (const char *)0, 0);
    CHECK("an acknowledgement of the first fifteen at 4.9 s closes the window over two runs",
          conn->snd_wnd == 0 && conn->snd_nxt - conn->snd_una == 10u && conn->sent_runs == 2 &&
              conn->retx_stamp == 0);
    n_segs = 0;
    while (conn->state == TCP_ESTABLISHED && n_segs == 0 && kernel_ticks - first < TCP_MS(7000)) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("the first probe, at 5.9 s, gives the connection up, counting from the send at 0.75 s",
          conn->state == TCP_CLOSED && conn->so_error == ETIMEDOUT &&
              kernel_ticks - first == TCP_MS(5900));
}

/**
 * Check the bound on an old acknowledgement, the lesser of the peer's
 * largest window and the bytes it has acknowledged, as Linux's tcp_ack
 * takes min(max_window, bytes_acked): with the peer's window never above
 * 1000 and 2001 bytes acknowledged, one 1001 below snd_una draws a
 * challenge and one 1000 below is taken with its data. The count of bytes
 * stops at 0xFFFFFFFF, so after a stream that went round the sequence
 * space, with snd_una 16 past iss, one 32 below snd_una is taken. On a
 * passive connection the SYN is not counted, and an acknowledgement of
 * iss in the first data draws a challenge. The bound is judged only below
 * snd_una, as Linux's tcp_ack judges it inside before(ack, snd_una): after
 * an active handshake, with one byte acknowledged, an acknowledgement
 * 0x7fffffff past snd_una is past snd_nxt and dropped unanswered in
 * ESTABLISHED, its data with it, and spends no answer of the rate limit.
 */
static void old_ack_bound_rows(void)
{
    struct socket sock, lsock;
    struct tcb *conn;
    uint32_t peer_seq = 32500, iss, challenges, stamp;
    uint16_t lport;
    static uint8_t bytes[1000];

    reset_all();
    sock_clear(&sock);
    CHECK("old acknowledgements: a connection can be opened",
          tcp_connect(&sock, net_addr4(PEER), 119) == 0);
    conn = sock.tcb;
    iss = read32be(segs[0].data + 4);
    lport = read16be(segs[0].data + 0);
    rx(119, lport, peer_seq, iss + 1u, (uint8_t)(F_SYN | F_ACK), 1000, (const char *)0, 0);
    peer_seq++;
    n_segs = 0;
    challenges = net_mib.tcp_challenge_ack;
    stamp = conn->oow_stamp;
    rx(119, lport, peer_seq, conn->snd_una + 0x7fffffffu, F_ACK, 1000, "ijkl", 4);
    CHECK("an acknowledgement 0x7fffffff past snd_una is dropped unanswered, as one past snd_nxt",
          conn->snd_acked == 1u && conn->snd_una == conn->snd_nxt && n_segs == 0 &&
              net_mib.tcp_challenge_ack == challenges && conn->oow_stamp == stamp &&
              conn->rcv_nxt == peer_seq);
    CHECK("1000 bytes go into a window of 1000",
          tcp_send(&sock, bytes, 1000, TCP_SEND_PLAIN) == 1000);
    rx(119, lport, peer_seq, conn->snd_nxt, F_ACK, 1000, (const char *)0, 0);
    CHECK("and 1000 more", tcp_send(&sock, bytes, 1000, TCP_SEND_PLAIN) == 1000);
    rx(119, lport, peer_seq, conn->snd_nxt, F_ACK, 1000, (const char *)0, 0);
    CHECK("the peer acknowledged 2001 with a largest window of 1000",
          conn->snd_acked == 2001u && conn->snd_wnd_max == 1000u && conn->snd_una == iss + 2001u);
    n_segs = 0;
    challenges = net_mib.tcp_challenge_ack;
    rx(119, lport, peer_seq, conn->snd_una - 1001u, F_ACK, 1000, "ijkl", 4);
    CHECK("an acknowledgement further below snd_una than that window draws a challenge",
          n_segs == 1 && net_mib.tcp_challenge_ack == challenges + 1 && conn->rcv_nxt == peer_seq);
    rx(119, lport, peer_seq, conn->snd_una - 1000u, F_ACK, 1000, "ijkl", 4);
    CHECK("one at the window's distance is taken with its data", conn->rcv_nxt == peer_seq + 4u);

    reset_all();
    peer_seq = 33500;
    conn = open_conn(&sock, 120, &peer_seq, &lport);
    CHECK("a wrapped stream: 100 bytes go", tcp_send(&sock, bytes, 100, TCP_SEND_PLAIN) == 100);
    conn->snd_acked = 0xFFFFFFF0u;
    rx(120, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("the count of bytes acknowledged stops at 0xFFFFFFFF", conn->snd_acked == 0xFFFFFFFFu);
    conn->iss = conn->snd_una - 16u;
    rx(120, lport, peer_seq, conn->snd_una - 32u, F_ACK, 65535, "ijkl", 4);
    CHECK("with snd_una 16 past iss an acknowledgement 32 below it is taken with its data",
          conn->rcv_nxt == peer_seq + 4u);

    reset_all();
    sock_clear(&lsock);
    CHECK("a listener for a passive connection", tcp_listen(&lsock, 121) == 0);
    rx(6000, 121, 7000, 0, F_SYN, 65535, (const char *)0, 0);
    conn = tcbs;
    iss = read32be(segs[0].data + 4);
    rx(6000, 121, 7001, iss + 1u, F_ACK, 65535, (const char *)0, 0);
    CHECK("a passive connection counts no byte acknowledged for its SYN",
          conn->state == TCP_ESTABLISHED && conn->passive && conn->snd_acked == 0);
    n_segs = 0;
    challenges = net_mib.tcp_challenge_ack;
    rx(6000, 121, 7001, iss, F_ACK, 65535, "ijkl", 4);
    CHECK("and an acknowledgement of iss with its first data draws a challenge",
          n_segs == 1 && net_mib.tcp_challenge_ack == challenges + 1 && conn->rcv_nxt == 7001u);
    reset_all();
}

/**
 * Check that new data waits in the send ring while the heap refuses the
 * send history a larger array, so that each byte keeps its own send's
 * tick: with TCP_USER_TIMEOUT 5000, fifteen sends 50 ms apart from 0 take
 * fifteen of the block's sixteen runs, the last kept for the FIN; a
 * sixteenth at 0.75 s, with the heap refusing, sends nothing until the
 * heap gives the array at 2 s, and goes then as a run of its own. An
 * acknowledgement at 4.9 s of the first fourteen closes the window over
 * the last two runs, and the first probe, at 5.9 s, gives the connection
 * up, counting from the fifteenth send, at 0.7 s, as Linux counts from the
 * head segment's own stamp. A history that took the sixteenth send into
 * the fifteenth's run, at its tick, would count from 0.75 s or later and
 * keep a connection the oldest bytes' age has ended.
 */
static void sent_refused_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 33800, first;
    uint16_t lport;
    static uint8_t bytes[5];
    unsigned k;
    int ok = 1;

    reset_all();
    conn = open_conn(&sock, 123, &peer_seq, &lport);
    sock.sockflags |= SOCK_F_NODELAY;
    sock.user_timeout = 5000;
    conn->rto = TCP_MS(6000);
    first = (uint32_t)kernel_ticks;
    for (k = 0; k < 15; k++) {
        while (kernel_ticks - first < TCP_MS(50) * k) {
            kernel_ticks++;
            svc_timers_pass();
        }
        ok &= tcp_send(&sock, bytes, 5, TCP_SEND_PLAIN) == 5;
    }
    CHECK("refused history: fifteen sends keep fifteen runs in the block",
          ok && n_segs == 15 && conn->sent_runs == 15 && conn->sent_more == 0);
    while (kernel_ticks - first < TCP_MS(750)) {
        kernel_ticks++;
        svc_timers_pass();
    }
    kheap_host_largest = 1;
    CHECK("a sixteenth send, with the heap refusing the history, is queued and not sent",
          tcp_send(&sock, bytes, 5, TCP_SEND_PLAIN) == 5 && n_segs == 15 && conn->sent_runs == 15);
    while (kernel_ticks - first < TCP_MS(2000)) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("and waits while the heap refuses", n_segs == 15 && conn->snd_nxt - conn->snd_una == 75u);
    kheap_host_largest = 0;
    kernel_ticks++;
    svc_timers_pass();
    CHECK("it goes at the next tick once the heap gives the array, as a run of its own",
          n_segs == 16 && conn->sent_runs == 16 && conn->sent_more != 0 &&
              conn->snd_nxt - conn->snd_una == 80u);
    while (kernel_ticks - first < TCP_MS(4900)) {
        kernel_ticks++;
        svc_timers_pass();
    }
    conn->rto = TCP_MS(1000);
    conn->rtt_start = 0; /* no round-trip sample, so the timeout stays 1 s */
    rx(123, lport, peer_seq, conn->snd_una + 70u, F_ACK, 0, (const char *)0, 0);
    CHECK("an acknowledgement of the first fourteen at 4.9 s closes the window over two runs",
          conn->snd_wnd == 0 && conn->snd_nxt - conn->snd_una == 10u && conn->sent_runs == 2);
    n_segs = 0;
    while (conn->state == TCP_ESTABLISHED && n_segs == 0 && kernel_ticks - first < TCP_MS(7000)) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("the first probe, at 5.9 s, gives the connection up, counting from the send at 0.7 s",
          conn->state == TCP_CLOSED && conn->so_error == ETIMEDOUT &&
              kernel_ticks - first == TCP_MS(5900));
}

/**
 * Check the data clock of a segment whose data was taken before and whose
 * FIN is new, as Linux's tcp_data_queue queues it and tcp_event_data_recv
 * stamps lrcvtime: after a keepalive probe, a byte with an old
 * acknowledgement and, 500 ms later, the same byte again with the peer's
 * FIN each move the idle clock and keep the probes' count, and the FIN
 * leads to CLOSE_WAIT.
 */
static void overlap_fin_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 34500, una;
    uint16_t lport;
    static uint8_t bytes[100];

    reset_all();
    conn = open_conn(&sock, 124, &peer_seq, &lport);
    CHECK("overlap and FIN: 100 bytes go", tcp_send(&sock, bytes, 100, TCP_SEND_PLAIN) == 100);
    rx(124, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    una = conn->snd_una;
    keep_alive(&sock);
    kernel_ticks++;
    svc_timers_pass();
    n_segs = 0;
    (void)tick_until_sent(0, 3 * TICK_HZ);
    CHECK("the first probe goes", n_segs == 1 && conn->ka_probes == 1);
    rx(124, lport, peer_seq, una - 1u, F_ACK, 65535, "a", 1);
    CHECK("a byte with an old acknowledgement moves the idle clock and keeps the count",
          conn->rcv_nxt == peer_seq + 1u && conn->ka_since == (uint32_t)kernel_ticks &&
              conn->ka_probes == 1);
    kernel_ticks += TCP_MS(500);
    rx(124, lport, peer_seq, una - 1u, (uint8_t)(F_ACK | F_FIN), 65535, "a", 1);
    CHECK("the byte again with the peer's FIN moves it too and leads to CLOSE_WAIT",
          conn->state == TCP_CLOSE_WAIT && conn->rcv_nxt == peer_seq + 2u &&
              conn->ka_since == (uint32_t)kernel_ticks && conn->ka_probes == 1);
    reset_all();
}

/**
 * Check a SYN to a listener with no memory for the connection: it has no
 * answer and leaves nothing behind, and the same SYN sent again, with memory,
 * is answered.
 */
static void short_syn_rows(void)
{
    struct socket lsock;

    reset_all();
    sock_clear(&lsock);
    CHECK("a listener for a SYN with no memory", tcp_listen(&lsock, 91) == 0);
    n_segs = 0;
    kheap_host_pages_left = 1;
    rx(5556, 91, 7000, 0, F_SYN, 65535, (const char *)0, 0);
    CHECK("a SYN with memory for one of its two rings has no answer",
          n_segs == 0 && tcp_mem_pages() == 0 &&
              !tcp_find_conn(net_addr4(net_ip_addr), 91, net_addr4(PEER), 5556));
    kheap_host_pages_left = -1;
    rx(5556, 91, 7000, 0, F_SYN, 65535, (const char *)0, 0);
    CHECK("and one with a SYN and ACK when it comes again",
          n_segs == 1 && last_flags() == (F_SYN | F_ACK));
    reset_all();
}

/**
 * Check what an open sizes a send buffer by, the segments the peer's SYN lets
 * it send, and a send that is refused memory: it queues what the block it has
 * takes, then nothing, and its buffer is made smaller, so that there is no room
 * at the tick `mem_due`, which wakes the sender, before an acknowledgement.
 */
static void short_memory_rows(void)
{
    static uint8_t bytes[40000];
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 35500, first, asked;
    uint16_t lport;

    reset_all();
    peer_mss = 536;
    conn = open_conn(&sock, 125, &peer_seq, &lport);
    peer_mss = TCP_MSS;
    CHECK("segments of 536 bytes start a send buffer at 46080", sock.sndbuf == 46080);
    conn = open_conn(&sock, 126, &peer_seq, &lport);
    CHECK("and those of 1460 at 87040", sock.sndbuf == 87040 && tcp_send_room(conn) == 87040u);

    first = TCP_BLOCK - (conn->send_tail & (TCP_BLOCK - 1u));
    kheap_host_pages_left = 0;
    CHECK("short memory: a send queues what its block takes",
          (uint32_t)tcp_send(&sock, bytes, 40000, TCP_SEND_PLAIN) == first);
    CHECK("and there is no room for more", conn->mem_due != 0 && tcp_send_room(conn) == 0 &&
                                               tcp_send(&sock, bytes, 40000, TCP_SEND_PLAIN) == 0);
    kheap_host_pages_left = -1;
    asked = (uint32_t)kernel_ticks;
    cb_writable = 0;
    while (cb_writable == 0 && kernel_ticks - asked < TICK_HZ) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("until a fiftieth of a second later, when the sender is woken",
          cb_writable == 1 && kernel_ticks - asked == TCP_MEM_TICKS && conn->mem_due == 0);
    CHECK("with a buffer of half of what it holds, and so no room",
          (uint32_t)sock.sndbuf == first / 2u && tcp_send_room(conn) == 0);
    while (conn->send_ack != conn->send_tail) {
        rx(126, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    }
    CHECK("the acknowledgements of it all end the shortage and grow the buffer back",
          !tcp_mem_tight() && sock.sndbuf >= 87040 && tcp_send_room(conn) == (uint32_t)sock.sndbuf);
    CHECK("and the rest is queued", tcp_send(&sock, bytes, 40000, TCP_SEND_PLAIN) == 40000);

    kheap_host_pages_left = 0;
    CHECK("refused again it waits", tcp_send(&sock, bytes, 40000, TCP_SEND_PLAIN) < 40000 &&
                                        conn->mem_due != 0 && tcp_send_room(conn) == 0);
    cb_writable = 0;
    rx(126, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("and an acknowledgement wakes the sender before the tick",
          cb_writable == 1 && conn->mem_due == 0);
    kheap_host_pages_left = -1;
    reset_all();
    CHECK("the blocks of both are given back", tcp_mem_pages() == 0);
}

/**
 * Run the rows of what a connection refuses and what it takes from a
 * segment it lets on: refused_ack_rows, keepalive_refused_rows,
 * resent_rows, sent_history_rows, sent_refused_rows, old_ack_bound_rows,
 * overlap_fin_rows, short_syn_rows and short_memory_rows.
 */
static void judged_segment_rows(void)
{
    refused_ack_rows();
    keepalive_refused_rows();
    resent_rows();
    sent_history_rows();
    sent_refused_rows();
    old_ack_bound_rows();
    overlap_fin_rows();
    short_syn_rows();
    short_memory_rows();
}

/**
 * Check the receiving side of a closed window: once the peer has filled the
 * window offered and the free space left is less than one unit of the
 * window's scale, so that the window offered is 0, a byte sent at rcv_nxt,
 * as a stack that probes with data sends it, is dropped, as Linux drops
 * it, and acknowledged with the window still closed. The right edge counts
 * from the peer's SYN, not from the SYN this side sent before it: a peer
 * whose first number is 2^31, and one whose window wraps past 0, has its
 * first data taken.
 */
static void closed_window_rx_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 27000, nxt;
    uint16_t lport;
    unsigned got;

    reset_all();
    peer_wscale = 7;
    conn = open_conn(&sock, 108, &peer_seq, &lport);
    peer_wscale = -1;
    conn->recv_tail = conn->recv_head + tcp_rcv_space(conn);
    conn->rcv_adv = conn->rcv_nxt; /* the window offered is full */
    nxt = conn->rcv_nxt;
    got = delivered_bytes;
    rx(108, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, "x", 1);
    CHECK("closed receive window: a byte at rcv_nxt is dropped",
          delivered_bytes == got && conn->rcv_nxt == nxt);
    CHECK("and acknowledged with the window still closed",
          n_segs == 1 && read32be(segs[0].data + 8) == nxt && read16be(segs[0].data + 14) == 0);
    conn->recv_tail = conn->recv_head;

    reset_all();
    peer_seq = 0x80000000u;
    conn = open_conn(&sock, 109, &peer_seq, &lport);
    got = delivered_bytes;
    rx(109, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, "x", 1);
    CHECK("a peer whose first number is 2^31 has its first byte taken",
          delivered_bytes == got + 1 && conn->rcv_nxt == peer_seq + 1u);

    reset_all();
    peer_seq = 0xfffffff0u;
    conn = open_conn(&sock, 110, &peer_seq, &lport);
    got = delivered_bytes;
    rx(110, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, "0123456789abcdefghijklmnopqrstuv", 32);
    CHECK("and one whose window wraps past 0 its first 32 bytes, across the wrap",
          delivered_bytes == got + 32 && conn->rcv_nxt == peer_seq + 32u);
}

/**
 * Check the give-up: a peer that answers nothing ends an established
 * connection when Linux's tcp_retries2 of 15 would, 924.6 s after the first
 * timeout and not before, at the first timeout after that, counted in
 * TCPAbortOnTimeout; TCP_USER_TIMEOUT 5000 ends one five seconds after the
 * first timeout, or, when three duplicate acknowledgements sent a segment
 * again before it, five seconds after that fast retransmission, as Linux
 * counts from its retrans_stamp. While the card reports its link down, a
 * driver that refuses every frame for a minute ends nothing, and the data
 * goes when the link comes back.
 */
static void giveup_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 23000, first, hole, aborts = net_mib.tcp_abort_on_timeout;
    uint16_t lport;
    static uint8_t bytes[100];
    static uint8_t burst[4 * TCP_MSS];
    unsigned j;

    reset_all();
    conn = open_conn(&sock, 98, &peer_seq, &lport);
    CHECK("data goes to a peer that will answer nothing",
          tcp_send(&sock, bytes, 100, TCP_SEND_PLAIN) == 100);
    n_segs = 0;
    (void)tick_until_sent(0, 2 * TCP_RTO_MAX);
    first = (uint32_t)kernel_ticks;
    CHECK("the first timeout gives nothing up", n_segs == 1 && conn->state == TCP_ESTABLISHED);
    while (conn->state == TCP_ESTABLISHED && kernel_ticks - first < 2000u * TICK_HZ) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("the connection lasts Linux's 924.6 s from the first timeout",
          kernel_ticks - first >= TCP_MS(924600) &&
              kernel_ticks - first < TCP_MS(924600) + TCP_RTO_MAX);
    CHECK("and then ends with ETIMEDOUT", conn->state == TCP_CLOSED && conn->so_error == ETIMEDOUT);
    CHECK("counted as an abort on timeout", net_mib.tcp_abort_on_timeout == aborts + 1);

    reset_all();
    conn = open_conn(&sock, 99, &peer_seq, &lport);
    sock.user_timeout = 5000;
    CHECK("data goes under a user timeout", tcp_send(&sock, bytes, 100, TCP_SEND_PLAIN) == 100);
    n_segs = 0;
    (void)tick_until_sent(0, 2 * TCP_RTO_MAX);
    first = (uint32_t)kernel_ticks;
    while (conn->state == TCP_ESTABLISHED && kernel_ticks - first < 60u * TICK_HZ) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("TCP_USER_TIMEOUT ends it five seconds after the first timeout",
          conn->state == TCP_CLOSED && kernel_ticks - first >= TCP_MS(5000) &&
              kernel_ticks - first <= TCP_MS(5000) + 1);

    reset_all();
    conn = open_conn(&sock, 105, &peer_seq, &lport);
    sock.user_timeout = 5000;
    CHECK("four segments go under a user timeout",
          tcp_send(&sock, burst, (int)sizeof(burst), TCP_SEND_PLAIN) == (int)sizeof(burst) &&
              n_segs == 4);
    hole = read32be(segs[1].data + 4);
    rx(105, lport, peer_seq, hole, F_ACK, 65535, (const char *)0, 0);
    n_segs = 0;
    for (j = 0; j < 3; j++) {
        rx(105, lport, peer_seq, hole, F_ACK, 65535, (const char *)0, 0);
    }
    first = (uint32_t)kernel_ticks;
    CHECK("three duplicates send the hole again before any timeout",
          n_segs == 1 && read32be(segs[0].data + 4) == hole &&
              conn->recovering == TCP_RECOVER_FAST && conn->rto_backoff == 0);
    while (conn->state == TCP_ESTABLISHED && kernel_ticks - first < 60u * TICK_HZ) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("a peer gone silent after them is given up five seconds after the fast retransmission",
          conn->state == TCP_CLOSED && conn->so_error == ETIMEDOUT &&
              kernel_ticks - first >= TCP_MS(5000) && kernel_ticks - first <= TCP_MS(5000) + 1);

    reset_all();
    conn = open_conn(&sock, 100, &peer_seq, &lport);
    link_down = 1;
    ip_tx_refuse = 1000000;
    CHECK("data is taken with the link down",
          tcp_send(&sock, bytes, 100, TCP_SEND_PLAIN) == 100 && n_segs == 0);
    for (j = 0; j < 60u * TICK_HZ; j++) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("a minute of refusals with the link down ends nothing",
          conn->state == TCP_ESTABLISHED && conn->send_head == conn->send_ack);
    link_down = 0;
    ip_tx_refuse = 0;
    kernel_ticks++;
    svc_timers_pass();
    CHECK("and the data goes when the link is back",
          n_segs == 1 && conn->send_head == conn->send_tail);
}

/**
 * Check black-hole detection, `tcp_mtu_probing` 1: with mode 0, timeouts
 * leave the segment size alone; with mode 1, the third timeout in a row of
 * full-size segments lowers it to 1024 and the fourth to IPv4's floor, 536,
 * the resends going at the new size. TCP_PROBE_INTERVAL later a probe of
 * 998 bytes, halfway to 1460, goes ahead of new data, and its
 * acknowledgement makes it the size, counted in TCPMTUPSuccess; the next
 * probe, of 1229, goes at once, and its timeout lowers the top of the
 * search below it, counted in TCPMTUPFail.
 */
static void blackhole_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 25000, won = net_mib.tcp_mtup_success, lost = net_mib.tcp_mtup_fail;
    uint16_t lport;
    static uint8_t bytes[8000];
    unsigned k;

    reset_all();
    CHECK("no detection by default", TCP_MTU_PROBING_DEFAULT == 0);
    tcp_mtu_probing = 0;
    conn = open_conn(&sock, 101, &peer_seq, &lport);
    CHECK("4000 bytes go", tcp_send(&sock, bytes, 4000, TCP_SEND_PLAIN) == 4000);
    for (k = 0; k < 5; k++) {
        (void)tick_until_sent(n_segs, 70u * TICK_HZ);
    }
    CHECK("with mode 0 five timeouts leave the size", conn->snd_mss == TCP_MSS);
    tcp_mtu_probing = 1;

    reset_all();
    conn = open_conn(&sock, 102, &peer_seq, &lport);
    CHECK("4000 bytes go into a black hole", tcp_send(&sock, bytes, 4000, TCP_SEND_PLAIN) == 4000);
    (void)tick_until_sent(n_segs, 70u * TICK_HZ);
    (void)tick_until_sent(n_segs, 70u * TICK_HZ);
    CHECK("two timeouts leave the size", conn->snd_mss == TCP_MSS);
    n_segs = 0;
    (void)tick_until_sent(0, 70u * TICK_HZ);
    CHECK("the third lowers it to 1024",
          conn->snd_mss == 1024 && segs[0].len == TCP_HDR_SIZE + 1024);
    n_segs = 0;
    (void)tick_until_sent(0, 70u * TICK_HZ);
    CHECK("the fourth to the floor",
          conn->snd_mss == TCP_MSS_DEFAULT && segs[0].len == TCP_HDR_SIZE + TCP_MSS_DEFAULT);
    while (conn->snd_una != conn->snd_nxt) {
        rx(102, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    }

    kernel_ticks += TCP_PROBE_INTERVAL;
    conn->cwnd = 20 * TCP_MSS;
    conn->ssthresh = 65535;
    n_segs = 0;
    CHECK("8000 bytes go after the interval", tcp_send(&sock, bytes, 8000, TCP_SEND_PLAIN) == 8000);
    CHECK("the first a probe halfway to 1460",
          n_segs >= 1 && segs[0].len == TCP_HDR_SIZE + 998 && conn->probe_size == 998);
    CHECK("the rest at the floor", n_segs >= 2 && segs[1].len == TCP_HDR_SIZE + TCP_MSS_DEFAULT);
    while (conn->snd_una != conn->snd_nxt || conn->send_head != conn->send_tail) {
        rx(102, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    }
    CHECK("its acknowledgement makes it the size",
          conn->snd_mss == 998 && conn->probe_size == 0 && net_mib.tcp_mtup_success == won + 1);

    conn->cwnd = 20 * TCP_MSS;
    n_segs = 0;
    CHECK("8000 bytes more go", tcp_send(&sock, bytes, 8000, TCP_SEND_PLAIN) == 8000);
    CHECK("led by the next probe, of 1229",
          n_segs >= 1 && segs[0].len == TCP_HDR_SIZE + 1229 && conn->probe_size == 1229);
    (void)tick_until_sent(n_segs, 70u * TICK_HZ);
    CHECK("whose timeout lowers the top below it", conn->probe_size == 0 && conn->mss_hi == 1228 &&
                                                       conn->snd_mss == 998 &&
                                                       net_mib.tcp_mtup_fail == lost + 1);
}

/**
 * Run the cases, each against a table put back to its initial state:
 *
 *   * the rows of test_send_checks, then forty control blocks at once, one
 *     freed from the middle of the list and the rest kept;
 *   * a segment for a port nobody listens on is answered with a reset, which
 *     tells the peer to stop retransmitting, and a reset for such a port is not
 *     answered, or two machines would reset each other for ever;
 *   * a connection opened and carried, measured against the sequence numbers
 *     its handshake settles: data in order is delivered once, and the same
 *     segment again is acknowledged again, so that a peer that lost the first
 *     acknowledgement stops asking; the rows of hole_rows; a zero window keeps
 *     data offered from going out until the window reopens, which a check of
 *     the stored window alone would pass in a stack that ignored it; and the
 *     peer's FIN closes the reading half and is acknowledged;
 *   * a ring's worth of data: the ring takes it in one call, the bursts are
 *     bounded by the windows, every byte leaves in segments of at most one MSS,
 *     and a second transfer takes the ring's indexes past 65536 with every byte
 *     where the stream has it, so a wrap that copied from the wrong place would
 *     show. A transmit the driver refuses for a full ring stays in the ring for
 *     the next pump, the tick's or an acknowledgement's, rather than being
 *     counted as sent; a permanent error counts the segment as sent and leaves
 *     it to the retransmission timer; and a connection whose driver refuses
 *     every transmit is given up after the bound rather than kept for ever;
 *   * the rows of peer_mss_row, window_scale_rows, sack_rows,
 *     sack_recovery_rows, sack_refused_row, nagle_rows, half_close_rows,
 *     ephemeral_rows, time_wait_rows, time_wait_more_rows, path_mtu_row,
 *     keepalive_rows, giveup_rows and blackhole_rows;
 *   * a zero window that closes over a refused segment is flow control, not a
 *     continuing refusal: the connection is kept past the bound and the segment
 *     goes when the window reopens. A connection last in the list behind four
 *     that a zero window holds is still pumped, since the tick's pumps rotate;
 *     the list is newest first, so the first opened is the last pumped;
 *   * a burst lost whole: the timer fires once, and from then on the
 *     acknowledgements drive the resend, one segment at the timeout, two when
 *     it is acknowledged, then a segment more per acknowledgement, until
 *     everything sent before the loss is on the wire again, with no further
 *     wait on the timer and every segment sent again once, in order. The
 *     timeout the loss doubled is measured again once new data is acknowledged;
 *   * one segment lost from the middle of a burst: the two duplicate
 *     acknowledgements before the third send nothing; the third sends the
 *     segment again at once, without a tick, in a recovery with the window
 *     halved plus the three segments the duplicates say have left; a further
 *     duplicate adds a segment; and the acknowledgement of everything ends the
 *     recovery at the threshold;
 *   * two segments lost from one burst: the third duplicate sends the first
 *     again, the acknowledgement that then stops at the second hole sends the
 *     second again at once, in the same recovery, and the acknowledgement of
 *     everything ends it;
 *   * a close with a lost burst in flight: the FIN waits behind the data, the
 *     recovery goes on from the acknowledgements in FIN_WAIT_1, and a segment
 *     the driver refuses there is sent by the tick;
 *   * a peer whose window closes during a timeout's recovery: the resend stops
 *     at the window, the zero-window probe timer runs, a probe goes out, and
 *     the window's reopening resumes the recovery. A reset in the middle of a
 *     recovery ends it with the connection;
 *   * a fast resend the driver refuses is owed, and the tick's pump sends it
 *     before anything else. Outside a recovery the mark that keeps a finished
 *     recovery's duplicates from beginning another moves up with each
 *     acknowledgement;
 *   * a close from the peer with data still going out: the recovery after a
 *     timeout runs through the acknowledgements in CLOSE_WAIT with the window
 *     growing, as it does in ESTABLISHED;
 *   * a round-trip sample ends at the acknowledgement that covers the sampled
 *     segment, not at the first acknowledgement after it;
 *   * a peer that stops answering a SYN: the stack retransmits with a doubling
 *     timer and gives up, rather than holding the connection for ever. The
 *     timer counts ticks and the timer is one tick, so this is the timer
 *     running rather than the clock jumping: the TCP_SYN_RETRIES backoffs
 *     together are 183 seconds of ticks. The gaps between the attempts are
 *     checked, since a stack that retried every tick would also give up in
 *     the end. The control block stays until the socket lets go of it, as a
 *     program still holding the descriptor expects; the socket is told that
 *     the connection ended.
 *
 * Returns the number of failed checks, at most 255.
 */

/* The payload of a full segment from the peer. */
static char full_seg[TCP_MSS];

/**
 * Give the connection `conn`, from the peer's `port` to `lport`, a segment of
 * `plen` bytes from `full_seg` at `*peer_seq` with `flags`, acknowledging all
 * this side sent, and move `*peer_seq` past it.
 */
static void rx_data(struct tcb *conn, uint16_t port, uint16_t lport, uint32_t *peer_seq,
                    uint8_t flags, uint16_t plen)
{
    rx(port, lport, *peer_seq, conn->snd_nxt, flags, 65535, full_seg, plen);
    *peer_seq += plen;
}

/** The acknowledgement number of the segment this stack sent last. */
static uint32_t last_ack(void)
{
    if (n_segs == 0 || n_segs > MAX_SEGS) {
        return 0;
    }
    return read32be(segs[n_segs - 1].data + 8);
}

/**
 * Call the tick once a tick until this stack sends a segment, for at most
 * `most` ticks: the ticks it took, or `most` when nothing was sent.
 */
static unsigned ticks_until_sent(unsigned most)
{
    unsigned k = 0, before = n_segs;

    while (n_segs == before && k < most) {
        kernel_ticks++;
        svc_timers_pass();
        k++;
    }
    return k;
}

/**
 * Give the connection `conn` one-byte segments until the quick
 * acknowledgements its first data granted are used up, each acknowledged at
 * once, and forget what was sent, so that a row sees the delayed
 * acknowledgement alone.
 */
static void spend_quick(struct tcb *conn, uint16_t port, uint16_t lport, uint32_t *peer_seq)
{
    unsigned i;

    rx_data(conn, port, lport, peer_seq, F_ACK, 1);
    for (i = 0; i < 2u * TCP_DELACK_QUICK && conn->ack_quick != 0; i++) {
        rx_data(conn, port, lport, peer_seq, F_ACK, 1);
    }
    n_segs = 0;
}

/**
 * Check Linux's quick acknowledgements (tcp_incr_quickack): the first data
 * grants 16, each acknowledged at once, after which the delayed
 * acknowledgement holds; a quiet time longer than the retransmission timeout
 * grants them again, counted from the window last offered; a segment wholly
 * old, within the window or before it and in FIN_WAIT_2 too, grants them,
 * its acknowledgement using one, and ends ping-pong mode, which otherwise
 * holds them back; a retransmission that fills the whole hole is
 * acknowledged at once.
 */
static void quick_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 40000;
    uint16_t lport;
    unsigned i;

    reset_all();
    tcp_delack = 1;
    conn = open_conn(&sock, 119, &peer_seq, &lport);
    for (i = 0; i < TCP_DELACK_QUICK; i++) {
        rx_data(conn, 119, lport, &peer_seq, F_ACK, TCP_MSS);
    }
    CHECK("quick: each of the first 16 data segments is acknowledged at once",
          n_segs == TCP_DELACK_QUICK && last_ack() == peer_seq && conn->ack_quick == 0);
    rx_data(conn, 119, lport, &peer_seq, F_ACK, TCP_MSS);
    CHECK("and the 17th is held", n_segs == TCP_DELACK_QUICK && conn->delack_due != 0);
    (void)ticks_until_sent(10u * TCP_DELACK_TICKS);

    n_segs = 0;
    kernel_ticks += conn->rto + 1u;
    CHECK("the window last offered is the one the last acknowledgement carried",
          conn->rcv_offered == read16be(segs[TCP_DELACK_QUICK].data + 14) && conn->rcv_offered > 0);
    conn->rcv_offered = 4000;
    rx_data(conn, 119, lport, &peer_seq, F_ACK, TCP_MSS);
    CHECK("data after a quiet time longer than the timeout is acknowledged at once",
          n_segs == 1 && last_ack() == peer_seq);
    rx_data(conn, 119, lport, &peer_seq, F_ACK, TCP_MSS);
    CHECK("with the one grant a 4000-byte window offered, as Linux counts it",
          n_segs == 1 && conn->delack_due != 0 && conn->ack_quick == 0);
    (void)ticks_until_sent(10u * TCP_DELACK_TICKS);

    n_segs = 0;
    conn->pingpong = 1;
    rx(119, lport, peer_seq - TCP_MSS, conn->snd_nxt, F_ACK, 65535, full_seg, TCP_MSS);
    CHECK("a segment wholly old is acknowledged at once and enters quick mode",
          n_segs == 1 && conn->ack_quick == TCP_DELACK_QUICK - 1u && conn->pingpong == 0);
    rx_data(conn, 119, lport, &peer_seq, F_ACK, TCP_MSS);
    CHECK("so the next segment is acknowledged at once", n_segs == 2 && last_ack() == peer_seq);
    conn->ack_quick = 0;
    conn->pingpong = 1;
    n_segs = 0;
    rx(119, lport, peer_seq - 3u * TCP_MSS, conn->snd_nxt, F_ACK, 65535, full_seg, TCP_MSS);
    CHECK("a resend that ends before the window is answered and enters quick mode too",
          n_segs == 1 && conn->ack_quick == TCP_DELACK_QUICK && conn->pingpong == 0);
    conn->pingpong = 1;
    n_segs = 0;
    rx_data(conn, 119, lport, &peer_seq, F_ACK, TCP_MSS);
    CHECK("ping-pong mode holds an acknowledgement quick mode would send",
          n_segs == 0 && conn->delack_due != 0);
    (void)ticks_until_sent(10u * TCP_DELACK_TICKS);
    conn->ack_quick = 0;

    n_segs = 0;
    rx(119, lport, peer_seq + 100u, conn->snd_nxt, F_ACK, 65535, full_seg, 100);
    rx(119, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, full_seg, 200);
    peer_seq += 200u;
    CHECK("a retransmission that fills the whole hole is acknowledged at once",
          n_segs == 2 && last_ack() == peer_seq && conn->delack_due == 0);

    n_segs = 0;
    CHECK("in FIN_WAIT_2 too", tcp_shutdown(&sock, 0, 1) == 0 && n_segs == 1);
    rx(119, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    tcp_quickack_set(&sock, 0);
    n_segs = 0;
    rx(119, lport, peer_seq - 100u, conn->snd_nxt, F_ACK, 65535, full_seg, 100);
    CHECK("a resend there ends ping-pong mode, which TCP_QUICKACK reads back",
          conn->state == TCP_FIN_WAIT_2 && n_segs == 1 && tcp_quickack_get(&sock) == 1 &&
              conn->ack_quick == TCP_DELACK_QUICK - 1u);
    rx_data(conn, 119, lport, &peer_seq, F_ACK, 100);
    CHECK("and new data there is acknowledged with one grant spent",
          n_segs == 2 && last_ack() == peer_seq && conn->ack_quick == TCP_DELACK_QUICK - 2u);
    reset_all();
}

/**
 * Check Linux's delayed acknowledgement in the receive path: an in-order
 * segment's acknowledgement is held, the second full segment's goes at
 * once and covers both, a lone one's goes TCP_DELACK_TICKS, 40 ms, later,
 * and the idle tick's query reports that deadline; data sent carries a held
 * one; a segment past a hole, the one that fills it, and a FIN are
 * acknowledged at once; and with `tcp_delack` off every segment is.
 */
static void delack_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 41000;
    uint16_t lport;

    reset_all();
    tcp_delack = 1;
    conn = open_conn(&sock, 120, &peer_seq, &lport);
    spend_quick(conn, 120, lport, &peer_seq);
    rx_data(conn, 120, lport, &peer_seq, F_ACK, TCP_MSS);
    CHECK("delayed ACK: a full segment's acknowledgement is held for 40 ms",
          n_segs == 0 && conn->delack_due == (uint32_t)kernel_ticks + TCP_DELACK_TICKS &&
              TCP_DELACK_TICKS * 1000u / TICK_HZ == 40u);
    rx_data(conn, 120, lport, &peer_seq, F_ACK, TCP_MSS);
    CHECK("the second full segment is acknowledged at once, with the first",
          n_segs == 1 && last_flags() == F_ACK && last_ack() == peer_seq && conn->delack_due == 0);

    n_segs = 0;
    rx_data(conn, 120, lport, &peer_seq, F_ACK, TCP_MSS);
    CHECK("the timer waits for a held acknowledgement's deadline at the latest",
          svc_timer_left(&tcp_timer) >= 0 && svc_timer_left(&tcp_timer) <= TCP_DELACK_TICKS);
    CHECK("a lone segment's acknowledgement goes out at its deadline",
          ticks_until_sent(10u * TCP_DELACK_TICKS) == TCP_DELACK_TICKS && n_segs == 1 &&
              last_ack() == peer_seq && conn->delack_due == 0);

    n_segs = 0;
    rx_data(conn, 120, lport, &peer_seq, F_ACK, TCP_MSS);
    CHECK("data sent carries a held acknowledgement, with no segment of its own",
          tcp_send(&sock, (const uint8_t *)"reply", 5, TCP_SEND_PLAIN) == 5 && n_segs == 1 &&
              segs[0].len == TCP_HDR_SIZE + 5 && last_ack() == peer_seq && conn->delack_due == 0);
    rx(120, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);

    n_segs = 0;
    rx(120, lport, peer_seq + TCP_MSS, conn->snd_nxt, F_ACK, 65535, full_seg, TCP_MSS);
    CHECK("a segment past a hole is acknowledged at once, at the hole",
          n_segs == 1 && last_ack() == peer_seq);
    rx(120, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, full_seg, TCP_MSS);
    peer_seq += 2u * TCP_MSS;
    CHECK("and so is the segment that fills the hole", n_segs == 2 && last_ack() == peer_seq);

    n_segs = 0;
    rx(120, lport, peer_seq + 100u, conn->snd_nxt, (uint8_t)(F_ACK | F_FIN), 65535, (const char *)0,
       0);
    CHECK("a bare FIN past a hole is acknowledged at once, at the hole",
          n_segs == 1 && last_ack() == peer_seq && conn->state == TCP_ESTABLISHED &&
              conn->ack_sched == 0);

    n_segs = 0;
    rx_data(conn, 120, lport, &peer_seq, (uint8_t)(F_ACK | F_FIN), 10);
    CHECK("a FIN is acknowledged at once",
          n_segs == 1 && last_ack() == peer_seq + 1u && conn->state == TCP_CLOSE_WAIT);

    reset_all();
    peer_seq = 42000;
    conn = open_conn(&sock, 121, &peer_seq, &lport);
    rx_data(conn, 121, lport, &peer_seq, F_ACK, TCP_MSS);
    CHECK("with tcp_delack off a lone segment is acknowledged at once",
          n_segs == 1 && last_ack() == peer_seq && conn->delack_due == 0);
    reset_all();
}

/**
 * Give the connection `conn` a segment as `rx_data` does, and leave its `plen`
 * bytes in the ring for a read, as the socket's delivery would, which this
 * file's stub does not.
 */
static void rx_queued(struct tcb *conn, uint16_t port, uint16_t lport, uint32_t *peer_seq,
                      uint8_t flags, uint16_t plen)
{
    conn->recv_tail += plen;
    rx_data(conn, port, lport, peer_seq, flags, plen);
}

/** Read `n` bytes from the ring of `sock`'s connection `conn`, as recv does. */
static void read_bytes(struct socket *sock, struct tcb *conn, uint32_t n)
{
    conn->recv_head += n;
    tcp_window_update(sock);
}

static void pingpong_rows(struct socket *sock, struct tcb *conn, uint16_t lport, uint32_t peer_seq);

/**
 * Check the read's half of Linux's delayed acknowledgement, tcp_cleanup_rbuf,
 * and the receive MSS it judges by (tcp_measure_rcv_mss): a read that
 * empties the ring after a segment that ended a write of the peer's sends
 * the held acknowledgement, and a read that leaves bytes does not; a full
 * segment ends a write only with PSH, and a shorter one unless it repeats
 * the length before it, which then becomes the receive MSS. Then the
 * ping-pong rows go on with the connection (`pingpong_rows`).
 */
static void delack_read_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 43000;
    uint16_t lport;

    reset_all();
    tcp_delack = 1;
    conn = open_conn(&sock, 122, &peer_seq, &lport);
    spend_quick(conn, 122, lport, &peer_seq);
    rx_queued(conn, 122, lport, &peer_seq, F_ACK, TCP_MSS);
    CHECK("pushed: a full segment without PSH ends no write of the peer's",
          n_segs == 0 && conn->delack_due != 0 && conn->ack_pushed == 0 &&
              conn->rcv_mss == TCP_MSS);
    read_bytes(&sock, conn, TCP_MSS);
    CHECK("and the read that empties the ring leaves its acknowledgement held",
          n_segs == 0 && conn->delack_due != 0);
    (void)ticks_until_sent(10u * TCP_DELACK_TICKS);

    n_segs = 0;
    rx_queued(conn, 122, lport, &peer_seq, (uint8_t)(F_ACK | F_PSH), TCP_MSS);
    CHECK("a full segment with PSH is held, and ends a write of the peer's",
          n_segs == 0 && conn->delack_due != 0 && conn->ack_pushed == 1);
    read_bytes(&sock, conn, 1000);
    CHECK("a read that leaves bytes in the ring sends nothing", n_segs == 0);
    read_bytes(&sock, conn, TCP_MSS - 1000);
    CHECK("and the read that empties it sends the acknowledgement",
          n_segs == 1 && last_ack() == peer_seq && conn->delack_due == 0 && conn->ack_pushed == 0);

    n_segs = 0;
    rx_queued(conn, 122, lport, &peer_seq, F_ACK, 600);
    CHECK("a shorter segment of a new length without PSH ends a write",
          n_segs == 0 && conn->ack_pushed == 1 && conn->rcv_mss == TCP_MSS);
    read_bytes(&sock, conn, 600);
    n_segs = 0;
    rx_queued(conn, 122, lport, &peer_seq, F_ACK, 600);
    CHECK("the second of that length becomes the receive MSS and ends none",
          n_segs == 0 && conn->ack_pushed == 0 && conn->rcv_mss == 600u);
    rx_queued(conn, 122, lport, &peer_seq, (uint8_t)(F_ACK | F_PSH), 300);
    CHECK("and with 900 bytes unacknowledged past it the next is acknowledged at once",
          n_segs == 1 && last_ack() == peer_seq);
    read_bytes(&sock, conn, 900);
    pingpong_rows(&sock, conn, lport, peer_seq);
}

/**
 * Check ping-pong mode on the connection `conn` of `sock`, from the peer's
 * port 122 to `lport`, whose peer sends next at `peer_seq`: once this side
 * answers within 40 ms it is in the mode, where a read after a segment that
 * ended a write of the peer's waits for the answer unless two such segments
 * came; a deadline that passes in the mode ends it; and TCP_QUICKACK sets
 * the mode, on a socket with no connection too, its 1 doing what a read
 * does with the held acknowledgement.
 */
static void pingpong_rows(struct socket *sock, struct tcb *conn, uint16_t lport, uint32_t peer_seq)
{
    struct socket fresh;

    n_segs = 0;
    rx_queued(conn, 122, lport, &peer_seq, (uint8_t)(F_ACK | F_PSH), 1);
    CHECK("an answer sent within 40 ms of the data carries the acknowledgement",
          tcp_send(sock, (const uint8_t *)"a", 1, TCP_SEND_PLAIN) == 1 && n_segs == 1 &&
              last_ack() == peer_seq);
    CHECK("and puts the connection in ping-pong mode", conn->pingpong == 1);
    read_bytes(sock, conn, 1);
    n_segs = 0;
    rx(122, lport, peer_seq, conn->snd_nxt, (uint8_t)(F_ACK | F_PSH), 65535, full_seg, 1);
    conn->recv_tail++;
    peer_seq++;
    read_bytes(sock, conn, 1);
    CHECK("ping-pong: a read after one pushed segment leaves the acknowledgement held",
          n_segs == 0 && conn->delack_due != 0);
    rx_queued(conn, 122, lport, &peer_seq, (uint8_t)(F_ACK | F_PSH), 1);
    CHECK("a second is held too", n_segs == 0 && conn->ack_pushed == 2);
    read_bytes(sock, conn, 1);
    CHECK("and the read after two sends it", n_segs == 1 && last_ack() == peer_seq);

    n_segs = 0;
    rx_data(conn, 122, lport, &peer_seq, (uint8_t)(F_ACK | F_PSH), 1);
    CHECK("a deadline that passes in ping-pong mode sends the acknowledgement",
          ticks_until_sent(10u * TCP_DELACK_TICKS) == TCP_DELACK_TICKS && n_segs == 1 &&
              last_ack() == peer_seq);
    CHECK("and ends the mode", conn->pingpong == 0);

    rx_data(conn, 122, lport, &peer_seq, (uint8_t)(F_ACK | F_PSH), 1);
    kernel_ticks += 2u * TCP_DELACK_TICKS;
    n_segs = 0;
    CHECK("data sent 40 ms or more after data came is no answer",
          tcp_send(sock, (const uint8_t *)"b", 1, TCP_SEND_PLAIN) == 1 && conn->pingpong == 0);

    tcp_quickack_set(sock, 0);
    CHECK("TCP_QUICKACK 0 puts the connection in ping-pong mode",
          conn->pingpong == 1 && tcp_quickack_get(sock) == 0);
    rx_queued(conn, 122, lport, &peer_seq, F_ACK, 600);
    n_segs = 0;
    tcp_quickack_set(sock, 1);
    CHECK("and 1 ends it, leaving a held acknowledgement while the ring holds bytes",
          conn->pingpong == 0 && tcp_quickack_get(sock) == 1 && n_segs == 0 &&
              conn->delack_due != 0);
    conn->recv_head += 600;
    tcp_quickack_set(sock, 2);
    CHECK("an even value sends it once the ring is empty, and puts the mode back",
          n_segs == 1 && last_ack() == peer_seq && conn->pingpong == 1);

    memset(&fresh, 0, sizeof(fresh));
    tcp_quickack_set(&fresh, 0);
    CHECK("TCP_QUICKACK 0 on a socket with no connection reads back 0",
          tcp_quickack_get(&fresh) == 0 && fresh.quickack_off == 1);
    tcp_quickack_set(&fresh, 1);
    CHECK("and 1 reads back 1", tcp_quickack_get(&fresh) == 1);
    reset_all();
}

/**
 * Give the connection `conn` `n` full segments that its reader leaves in the
 * ring (`rx_queued`).
 */
static void rx_unread(struct tcb *conn, uint16_t port, uint16_t lport, uint32_t *peer_seq,
                      unsigned n)
{
    unsigned i;

    for (i = 0; i < n; i++) {
        rx_queued(conn, port, lport, peer_seq, F_ACK, TCP_MSS);
    }
}

/**
 * Check Linux's window-update rule, from tcp_cleanup_rbuf, on a ring of 64
 * KiB: a read that reopens the window announces it only while the peer has
 * at most half the ring left, and only when the window as it stands is at
 * least twice what the peer has, judged with a segment held too, and no
 * window less than a sixteenth of the ring opens a closed one, to a probe
 * either, which ends ping-pong mode; data sent offers the window as it
 * stands; with `tcp_delack` off the earlier rule, a growth of one segment,
 * holds alone.
 */
static void window_update_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 44000;
    uint16_t lport;
    int off;

    for (off = 0; off <= 1; off++) {
        reset_all();
        tcp_delack = !off;
        conn = open_conn(&sock, (uint16_t)(123 + off), &peer_seq, &lport);
        CHECK("window update: the connection has a ring of 64 KiB", tcp_rcv_space(conn) == 65536u);
        rx_unread(conn, (uint16_t)(123 + off), lport, &peer_seq, 10);
        n_segs = 0;
        read_bytes(&sock, conn, 10u * TCP_MSS);
        if (off) {
            CHECK("without delayed ACK a read that reopens a segment's worth announces it",
                  n_segs == 1);
        } else {
            CHECK("a read is quiet while the peer has more than half the ring left",
                  n_segs == 0 && conn->rcv_adv - conn->rcv_nxt > 65535u / 2u);
        }
    }

    reset_all();
    tcp_delack = 1;
    conn = open_conn(&sock, 125, &peer_seq, &lport);
    rx_unread(conn, 125, lport, &peer_seq, 30);
    CHECK("with 30 segments unread the peer has less than half the ring",
          conn->delack_due == 0 && conn->rcv_adv - conn->rcv_nxt == 65536u - 30u * TCP_MSS &&
              conn->rcv_adv - conn->rcv_nxt <= 65535u / 2u);
    rx_unread(conn, 125, lport, &peer_seq, 1);
    n_segs = 0;
    read_bytes(&sock, conn, 3u * TCP_MSS);
    CHECK("with a segment held, a read that leaves less than twice what the peer has is quiet",
          n_segs == 0 && conn->delack_due != 0);
    read_bytes(&sock, conn, 11u * TCP_MSS);
    CHECK("and one that doubles it announces the window as it stands",
          n_segs == 1 && read16be(segs[0].data + 14) == 65536u - 17u * TCP_MSS &&
              last_ack() == peer_seq && conn->delack_due == 0);

    rx_unread(conn, 125, lport, &peer_seq, 27);
    rx_queued(conn, 125, lport, &peer_seq, F_ACK, (uint16_t)(65536u - 44u * TCP_MSS));
    CHECK("a ring filled to the window offered offers zero",
          conn->recv_tail - conn->recv_head == 65536u && conn->rcv_adv == conn->rcv_nxt);
    n_segs = 0;
    read_bytes(&sock, conn, 2048);
    tcp_quickack_set(&sock, 0);
    rx(125, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, full_seg, 1);
    CHECK("a read of less than a sixteenth of it leaves the window closed, to a probe too",
          n_segs == 1 && read16be(segs[0].data + 14) == 0 && last_ack() == peer_seq);
    CHECK("and the probe ends ping-pong mode", tcp_quickack_get(&sock) == 1);
    read_bytes(&sock, conn, 2048);
    CHECK("and the read that frees a sixteenth announces it",
          n_segs == 2 && read16be(segs[1].data + 14) == 4096u);
    read_bytes(&sock, conn, 3000);
    CHECK("a read that does not double it is quiet", n_segs == 2);
    CHECK("but data sent offers the window as it stands",
          tcp_send(&sock, (const uint8_t *)"x", 1, TCP_SEND_PLAIN) == 1 && n_segs == 3 &&
              segs[2].len == TCP_HDR_SIZE + 1 && read16be(segs[2].data + 14) == 7096u);
    reset_all();
}

/**
 * Check the batch's 64 KiB cap on the connection `conn`, from the peer's
 * port 126 to `lport`, whose peer sends next at `*peer_seq`: 50 full
 * segments are acknowledged at 44 and at the end, with no acknowledgement
 * covering more; with a shorter segment among them, and with a segment
 * that repeats some data and crosses with the rest, what is held before it
 * is acknowledged first.
 */
static void batch_cap_rows(struct tcb *conn, uint16_t lport, uint32_t *peer_seq)
{
    uint32_t start, ack, most = 0;
    unsigned i;

    n_segs = 0;
    tcp_batch_begin();
    start = ack = *peer_seq;
    for (i = 0; i < 50; i++) {
        rx_data(conn, 126, lport, peer_seq, F_ACK, TCP_MSS);
    }
    tcp_batch_end();
    for (i = 0; i < n_segs && i < MAX_SEGS; i++) {
        if (read32be(segs[i].data + 8) - ack > most) {
            most = read32be(segs[i].data + 8) - ack;
        }
        ack = read32be(segs[i].data + 8);
    }
    CHECK("one acknowledgement covers at most 64 KiB, as Linux's GRO merges",
          n_segs == 2 && read32be(segs[0].data + 8) - start == 44u * TCP_MSS && most <= 65536u &&
              last_ack() == *peer_seq);

    n_segs = 0;
    tcp_batch_begin();
    start = *peer_seq;
    for (i = 0; i < 50; i++) {
        rx_data(conn, 126, lport, peer_seq, F_ACK, (uint16_t)(i == 43 ? 1360 : TCP_MSS));
    }
    tcp_batch_end();
    CHECK("with a shorter segment among them the data before the crossing one is acknowledged",
          n_segs == 2 && read32be(segs[0].data + 8) - start == 43u * TCP_MSS + 1360u &&
              last_ack() == *peer_seq);

    n_segs = 0;
    tcp_batch_begin();
    start = *peer_seq;
    for (i = 0; i < 44; i++) {
        rx_data(conn, 126, lport, peer_seq, F_ACK, TCP_MSS);
    }
    *peer_seq -= 100u;
    rx_data(conn, 126, lport, peer_seq, F_ACK, TCP_MSS);
    tcp_batch_end();
    CHECK("and so is the data before a segment that repeats some and crosses with the rest",
          n_segs == 2 && read32be(segs[0].data + 8) - start == 44u * TCP_MSS &&
              last_ack() == *peer_seq);
}

/**
 * Check the batch of frames (`tcp_batch_begin`): inside one, in-order data
 * waits for the batch's end, which acknowledges it once, and no
 * acknowledgement covers more than 64 KiB; a batch that ends with no more
 * than a segment's worth unacknowledged holds that as the delayed
 * acknowledgement would, to the deadline its first segment set; batches
 * nest; a block freed inside a batch leaves its list.
 */
static void batch_rows(void)
{
    struct socket sock, sock2;
    struct tcb *conn, *conn2;
    uint32_t peer_seq = 45000, peer2 = 46000;
    uint16_t lport, lport2;
    unsigned i;

    reset_all();
    tcp_delack = 1;
    tcp_ack_batch = 1;
    peer_wscale = 7;
    conn = open_conn(&sock, 126, &peer_seq, &lport);
    peer_wscale = -1;
    sock.rcvbuf = 1 << 20;
    tcp_rcv_extend(conn);
    CHECK("batch: the connection scales a window larger than 64 KiB",
          conn->rcv_wscale != 0 && tcp_rcv_window(conn) > 2u * TCP_BATCH_ACK_MAX);
    spend_quick(conn, 126, lport, &peer_seq);
    tcp_batch_begin();
    for (i = 0; i < 8; i++) {
        rx_data(conn, 126, lport, &peer_seq, F_ACK, TCP_MSS);
    }
    CHECK("batch: eight full segments in a batch are not acknowledged in it",
          n_segs == 0 && conn->batch_owed == 1);
    tcp_batch_begin();
    tcp_batch_end();
    CHECK("the end of a nested batch sends nothing", n_segs == 0);
    tcp_batch_end();
    CHECK("the batch's end acknowledges all eight at once",
          n_segs == 1 && last_ack() == peer_seq && conn->batch_owed == 0);

    batch_cap_rows(conn, lport, &peer_seq);

    n_segs = 0;
    tcp_batch_begin();
    rx_data(conn, 126, lport, &peer_seq, F_ACK, TCP_MSS);
    CHECK("a batch's first segment sets the deadline when it comes",
          conn->delack_due == (uint32_t)kernel_ticks + TCP_DELACK_TICKS);
    kernel_ticks += 3;
    tcp_batch_end();
    CHECK("a batch of one segment leaves its acknowledgement held to that deadline",
          n_segs == 0 && ticks_until_sent(10u * TCP_DELACK_TICKS) == TCP_DELACK_TICKS - 3u);

    conn2 = open_conn(&sock2, 127, &peer2, &lport2);
    spend_quick(conn2, 127, lport2, &peer2);
    tcp_batch_begin();
    rx_data(conn2, 127, lport2, &peer2, F_ACK, TCP_MSS);
    rx_data(conn, 126, lport, &peer_seq, F_ACK, TCP_MSS);
    rx_data(conn, 126, lport, &peer_seq, F_ACK, TCP_MSS);
    tcb_free(conn2);
    sock2.tcb = NULL;
    tcp_batch_end();
    CHECK("a block freed in a batch leaves its list, and the others are acknowledged",
          n_segs == 1 && read16be(segs[0].data + 0) == lport && last_ack() == peer_seq);

    peer2 = 47000;
    conn2 = open_conn(&sock2, 128, &peer2, &lport2);
    tcp_batch_begin();
    for (i = 0; i < 8; i++) {
        rx_data(conn2, 128, lport2, &peer2, F_ACK, TCP_MSS);
    }
    tcp_batch_end();
    CHECK("a connection's first batch, in quick mode, is acknowledged once and uses one grant",
          n_segs == 1 && last_ack() == peer2 && conn2->ack_quick == TCP_DELACK_QUICK - 1u);
    reset_all();
}

/**
 * Check what a segment of the joining (`tcp_join_begin`) is to a connection:
 * ten segments of one pass are delivered in one call and acknowledged once, at
 * the pass's end, count as ten in TCP_INFO and leave the receive MSS the length
 * of one; one whose checksum is wrong is not joined to the good ones beside
 * it, and what comes after it is past a hole.
 */
static void joined_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 48000, segs_in, bad;
    uint16_t lport;
    unsigned i;

    reset_all();
    tcp_delack = 1;
    conn = open_conn(&sock, 129, &peer_seq, &lport);
    spend_quick(conn, 129, lport, &peer_seq);
    segs_in = conn->segs_in;
    cb_deliver = delivered_bytes = 0;
    tcp_join_begin();
    for (i = 0; i < 10; i++) {
        rx_data(conn, 129, lport, &peer_seq, F_ACK, 1200);
    }
    CHECK("joined: nothing is acknowledged in the pass", n_segs == 0 && cb_deliver == 0);
    tcp_join_end();
    CHECK("its end delivers ten segments at once", cb_deliver == 1 && delivered_bytes == 12000u);
    CHECK("and acknowledges them once", n_segs == 1 && last_ack() == peer_seq);
    CHECK("they count as ten", conn->segs_in == segs_in + 10u);
    CHECK("and the receive MSS is a segment's", conn->rcv_mss == 1200);

    n_segs = 0;
    cb_deliver = delivered_bytes = 0;
    tcp_join_begin();
    for (i = 0; i < 44; i++) {
        rx_data(conn, 129, lport, &peer_seq, F_ACK, TCP_MSS);
    }
    tcp_join_end();
    CHECK("44 full segments, the most below 64 KiB, are delivered and acknowledged once",
          cb_deliver == 1 && delivered_bytes == 44u * TCP_MSS && n_segs == 1 &&
              last_ack() == peer_seq);

    n_segs = 0;
    held_bytes = delivered_bytes = 0;
    tcp_join_begin();
    for (i = 0; i < 6; i++) {
        peer_spoiled = i == 2;
        rx_data(conn, 129, lport, &peer_seq, F_ACK, TCP_MSS);
    }
    tcp_join_end();
    bad = peer_seq - 4u * TCP_MSS;
    CHECK("a wrong checksum is judged before the joining",
          delivered_bytes == 2u * TCP_MSS && last_ack() == bad);
    CHECK("and the segments after it are kept past the hole", held_bytes == 3u * TCP_MSS);
    rx(129, lport, bad, conn->snd_nxt, F_ACK, 65535, full_seg, TCP_MSS);
    CHECK("which the segment sent again fills", last_ack() == peer_seq);
    reset_all();
}

/**
 * Check a joined segment left to the call that has the socket: whole when the
 * heap has a run for it, and otherwise as the segments it came in, of which
 * those that find no room are dropped, counted once.
 */
static void joined_late_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 49000, next, segs_in;
    uint64_t drops = net_mib.tcp_backlog_drop;
    uint16_t lport;
    int row;

    reset_all();
    conn = open_conn(&sock, 130, &peer_seq, &lport);
    for (row = 0; row < 3; row++) {
        unsigned i, records = 0;
        const struct sock_late *late;

        n_segs = 0;
        delivered_bytes = 0;
        next = peer_seq;
        segs_in = conn->segs_in;
        tcp_join_begin();
        for (i = 0; i < 5; i++) {
            uint8_t flags = i == 4 ? F_ACK | F_PSH : F_ACK;

            model_owned = 1;
            kheap_host_largest = row > 0 ? 4096 : 0;
            kheap_host_fail_in = row == 2 && i == 4 ? 4 : 0; /* the whole, and the third part */
            rx_data(conn, 130, lport, &peer_seq, flags, (uint16_t)(i == 4 ? 700 : TCP_MSS));
        }
        tcp_join_end();
        kheap_host_largest = 0;
        kheap_host_fail_in = 0;
        for (late = model_late; late; late = late->next) {
            const struct tcp_seg *seg = &((const struct tcp_late_seg *)(const void *)late)->seg;

            CHECK("late: the parts follow each other", read32be(seg->data + 4) == next);
            next += (uint32_t)(seg->len - seg->hdr_len);
            CHECK("and only the last is pushed", !(seg->data[13] & F_PSH) == (next != peer_seq));
            records++;
        }
        CHECK("nothing is taken while a call has the socket", delivered_bytes == 0 && n_segs == 0);
        model_release(&sock);
        if (row == 2) {
            CHECK("the parts before the one without room are kept",
                  records == 2 && delivered_bytes == 2u * TCP_MSS && last_ack() == next &&
                      conn->segs_in == segs_in + 2u);
            CHECK("and the drop is counted once", net_mib.tcp_backlog_drop == drops + 1u);
            break;
        }
        CHECK("one record holds five segments, or each its own", records == (row == 0 ? 1u : 5u));
        CHECK("all of it is taken after the call",
              delivered_bytes == 4u * TCP_MSS + 700u && last_ack() == peer_seq);
        CHECK("as five segments, with none dropped",
              conn->segs_in == segs_in + 5u && net_mib.tcp_backlog_drop == drops);
    }
    reset_all();
}

/**
 * Check that the congestion window grows by what is acknowledged, so that a
 * peer that acknowledges ten segments at once opens it as one that acknowledges
 * each: by the bytes in slow start, up to the threshold, by a segment for a
 * window of them after it, and by a segment at most while a timeout's recovery
 * lasts. A window that the sender does not fill grows in slow start only
 * while it is less than twice what was in flight, and after the threshold
 * not at all, as Linux's tcp_is_cwnd_limited says, and a new connection has
 * no threshold.
 */
static void window_growth_rows(void)
{
    static uint8_t bytes[40000];
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 50000;
    uint16_t lport;

    reset_all();
    conn = open_conn(&sock, 131, &peer_seq, &lport);
    CHECK("a new connection has no slow-start threshold", conn->ssthresh == TCP_SSTHRESH_NONE);
    conn->cwnd = 10u * TCP_MSS;
    (void)tcp_send(&sock, bytes, 3 * TCP_MSS, TCP_SEND_PLAIN);
    rx(131, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("a window of ten segments does not grow for three sent", conn->cwnd == 10u * TCP_MSS);
    (void)tcp_send(&sock, bytes, 6 * TCP_MSS, TCP_SEND_PLAIN);
    rx(131, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("and grows for six, being less than twice as many", conn->cwnd == 16u * TCP_MSS);
    conn->cwnd = 10u * TCP_MSS;
    CHECK("growth: ten segments go out",
          tcp_send(&sock, bytes, 10 * TCP_MSS, TCP_SEND_PLAIN) == 10 * TCP_MSS &&
              conn->snd_nxt - conn->snd_una == 10u * TCP_MSS);
    rx(131, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("slow start grows by the bytes one acknowledgement covers", conn->cwnd == 20u * TCP_MSS);

    conn->ssthresh = 22u * TCP_MSS;
    (void)tcp_send(&sock, bytes, 20 * TCP_MSS, TCP_SEND_PLAIN);
    rx(131, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("up to the threshold", conn->cwnd == 22u * TCP_MSS);
    (void)tcp_send(&sock, bytes, 11 * TCP_MSS, TCP_SEND_PLAIN);
    rx(131, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("past which half a window sent grows it no more", conn->cwnd == 22u * TCP_MSS);
    (void)tcp_send(&sock, bytes, 22 * TCP_MSS, TCP_SEND_PLAIN);
    rx(131, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("and a whole one by a segment", conn->cwnd == 23u * TCP_MSS);

    (void)tcp_send(&sock, bytes, 10 * TCP_MSS, TCP_SEND_PLAIN);
    (void)ticks_until_sent(2 * TCP_RTO_MAX);
    CHECK("a timeout takes the window to a segment",
          conn->cwnd == TCP_MSS && conn->recovering == TCP_RECOVER_RTO);
    rx(131, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("which one acknowledgement of all that was sent grows by one",
          conn->cwnd == 2u * TCP_MSS);
    reset_all();
}

/**
 * Check that a slow start ends when the round trip grows, before anything is
 * lost: a round of twenty segments acknowledged 20 ms after it went ends
 * nothing, and a second round acknowledged `grown` ms later than that ends
 * the slow start at its ninth acknowledgement, with the window as the
 * threshold, when `grown` is 8, more than the 4 ms a round trip may grow
 * by, and not when it is 4.
 */
static void hystart_rows(unsigned grown)
{
    static uint8_t bytes[40000];
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 51000, s0;
    uint16_t lport;
    unsigned k;

    reset_all();
    conn = open_conn(&sock, 133, &peer_seq, &lport);
    conn->cwnd = 20u * TCP_MSS;
    s0 = conn->snd_una;
    (void)tcp_send(&sock, bytes, 20 * TCP_MSS, TCP_SEND_PLAIN);
    kernel_ticks += TCP_MS(20);
    for (k = 1; k <= 20; k++) {
        rx(133, lport, peer_seq, s0 + k * TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    }
    CHECK("a round at the least round trip doubles the window and ends no slow start",
          conn->cwnd == 40u * TCP_MSS && conn->ssthresh == TCP_SSTHRESH_NONE &&
              conn->hs_min_us == 20000);
    s0 = conn->snd_una;
    (void)tcp_send(&sock, bytes, 27 * TCP_MSS, TCP_SEND_PLAIN);
    kernel_ticks += TCP_MS(20 + grown);
    for (k = 1; k <= 8; k++) {
        rx(133, lport, peer_seq, s0 + k * TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    }
    CHECK("eight acknowledgements of a slower round end none either",
          conn->ssthresh == TCP_SSTHRESH_NONE && conn->cwnd == 48u * TCP_MSS);
    rx(133, lport, peer_seq, s0 + 9 * TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    if (grown > 4) {
        CHECK("the ninth ends the slow start, the round trip having grown by more than 4 ms",
              conn->hs_found && conn->ssthresh == 48u * TCP_MSS && conn->cwnd < 49u * TCP_MSS);
    } else {
        CHECK("and the ninth does not, the round trip having grown by 4 ms and no more",
              !conn->hs_found && conn->ssthresh == TCP_SSTHRESH_NONE &&
                  conn->cwnd == 49u * TCP_MSS);
    }
    reset_all();
}

/**
 * Check that a slow start ends by the length of a round's acknowledgements:
 * after a round of twenty segments at a round trip of 20 ms, the
 * acknowledgements of the next come `gap` microseconds apart. At 2000 they
 * are one train, and the seventh, more than half the round trip after the
 * first, ends the slow start with the window as the threshold; at 7000,
 * more than 2 ms and a tick, no two belong together, and none does.
 */
static void hystart_train_rows(uint32_t gap)
{
    static uint8_t bytes[40000];
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 52000, s0;
    uint16_t lport;
    unsigned k;

    reset_all();
    conn = open_conn(&sock, 134, &peer_seq, &lport);
    conn->cwnd = 20u * TCP_MSS;
    s0 = conn->snd_una;
    (void)tcp_send(&sock, bytes, 20 * TCP_MSS, TCP_SEND_PLAIN);
    kernel_ticks += TCP_MS(20);
    for (k = 1; k <= 20; k++) {
        rx(134, lport, peer_seq, s0 + k * TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    }
    s0 = conn->snd_una;
    (void)tcp_send(&sock, bytes, 27 * TCP_MSS, TCP_SEND_PLAIN);
    kernel_ticks += TCP_MS(20);
    for (k = 1; k <= 6; k++) {
        rx(134, lport, peer_seq, s0 + k * TCP_MSS, F_ACK, 65535, (const char *)0, 0);
        clock_us_ahead += gap;
    }
    CHECK("acknowledgements that came for half the round trip end no slow start",
          conn->ssthresh == TCP_SSTHRESH_NONE && conn->cwnd == 46u * TCP_MSS);
    rx(134, lport, peer_seq, s0 + 7 * TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    if (gap <= TCP_HYSTART_ACK_DELTA) {
        CHECK("a train of them longer than half the round trip ends it",
              conn->hs_found && conn->ssthresh == 46u * TCP_MSS && conn->cwnd < 47u * TCP_MSS);
    } else {
        CHECK("and those too far apart to be a train end none, however long they come",
              !conn->hs_found && conn->ssthresh == TCP_SSTHRESH_NONE &&
                  conn->cwnd == 47u * TCP_MSS);
    }
    clock_us_ahead = 0;
    reset_all();
}

/**
 * Check that a connection keeps every range of a loss that leaves a hole
 * between each two segments: of forty segments the peer reports every
 * second one, twenty ranges where the control block has room for eight.
 * The recovery sends the twenty holes again and nothing the peer holds,
 * and the ranges' heap array is freed with the last of them.
 */
static void sack_many_rows(void)
{
    static uint8_t bytes[40 * TCP_MSS];
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 53000, s0, b[2];
    uint16_t lport;
    unsigned k, holes = 0;

    reset_all();
    peer_sack = 1;
    conn = open_conn(&sock, 135, &peer_seq, &lport);
    peer_sack = 0;
    conn->cwnd = 44u * TCP_MSS;
    forget_rtt(conn);
    s0 = conn->snd_una;
    CHECK("forty segments go out whole",
          tcp_send(&sock, bytes, (int)sizeof(bytes), TCP_SEND_PLAIN) == (int)sizeof(bytes) &&
              n_segs == 40);
    kernel_ticks += TCP_MS(20);
    n_segs = 0;
    for (k = 0; k < 20; k++) {
        b[0] = s0 + (2 * k + 1) * TCP_MSS;
        b[1] = b[0] + TCP_MSS;
        rx_sacks(135, lport, peer_seq, s0, b, 1);
    }
    CHECK("every second one reported makes twenty ranges, past the eight of the block",
          conn->sack_count == 20 && conn->sack_more != 0 && !conn->sack_stale &&
              conn->recovering == TCP_RECOVER_FAST && conn->sack_recovery);
    for (k = 0; k < n_segs && k < MAX_SEGS; k++) {
        uint32_t at = read32be(segs[k].data + 4) - s0;

        holes += at % (2 * TCP_MSS) == 0 && segs[k].len == TCP_HDR_SIZE + TCP_MSS;
    }
    CHECK("the recovery sends the twenty holes again and nothing the peer holds",
          n_segs == 20 && holes == 20);
    rx(135, lport, peer_seq, s0 + 40 * TCP_MSS, F_ACK, 65535, (const char *)0, 0);
    CHECK("and the ranges' array is freed with the last of them",
          conn->sack_count == 0 && conn->sack_more == 0 && conn->recovering == 0);
    reset_all();
}

/**
 * Check that the threshold is cut once for a window of data: a timeout
 * inside a fast recovery, which cut it for the same loss, leaves it, and
 * so does a second timeout in a row.
 */
static void timeout_in_recovery_rows(void)
{
    static uint8_t bytes[10 * TCP_MSS];
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 55000, s0, b[2], ss;
    uint16_t lport;
    unsigned j, backoff;

    reset_all();
    peer_sack = 1;
    conn = open_conn(&sock, 137, &peer_seq, &lport);
    peer_sack = 0;
    conn->cwnd = 12u * TCP_MSS;
    forget_rtt(conn);
    s0 = conn->snd_una;
    (void)tcp_send(&sock, bytes, (int)sizeof(bytes), TCP_SEND_PLAIN);
    kernel_ticks += TCP_MS(20);
    b[0] = s0 + 2 * TCP_MSS;
    b[1] = s0 + 10 * TCP_MSS;
    rx_sacks(137, lport, peer_seq, s0, b, 1);
    ss = conn->ssthresh;
    CHECK("a loss begins a fast recovery, which halves the threshold",
          conn->recovering == TCP_RECOVER_FAST && ss == 5u * TCP_MSS);
    for (j = 0; j < 5000 && conn->recovering != TCP_RECOVER_RTO; j++) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("a timeout inside that recovery leaves the threshold it set",
          conn->recovering == TCP_RECOVER_RTO && conn->cwnd == TCP_MSS && conn->ssthresh == ss);
    backoff = conn->rto_backoff;
    for (j = 0; j < 20000 && conn->rto_backoff == backoff; j++) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("and so does a second timeout in a row",
          conn->rto_backoff == backoff + 1 && conn->ssthresh == ss);
    reset_all();
}

/**
 * Check that the receive MSS is learned from two shorter segments of one
 * length with their headers counted, as Linux's tcp_measure_rcv_mss counts
 * them, when the options vary between them: the second, 12 bytes of NOPs
 * shorter in data, ends no write of the peer's.
 */
static void options_mss_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 48000;
    uint16_t lport;

    reset_all();
    tcp_delack = 1;
    conn = open_conn(&sock, 129, &peer_seq, &lport);
    spend_quick(conn, 129, lport, &peer_seq);
    rx_queued(conn, 129, lport, &peer_seq, F_ACK, 500);
    read_bytes(&sock, conn, 500);
    CHECK("options: a shorter segment of a new length is acknowledged at the read",
          n_segs == 1 && conn->rcv_last_seg == 500u);
    peer_nops = 3;
    rx_queued(conn, 129, lport, &peer_seq, F_ACK, 488);
    peer_nops = 0;
    CHECK("one of the same length with 12 bytes of options becomes the receive MSS",
          conn->rcv_mss == 500u && conn->ack_pushed == 0 && conn->delack_due != 0);
    read_bytes(&sock, conn, 488);
    CHECK("and the read leaves its acknowledgement held", n_segs == 1);
    reset_all();
}

/**
 * Check that quick acknowledgements end while less than half the ring is
 * free, as Linux's __tcp_select_window ends them: on a 64 KiB ring with 30
 * segments unread, data after a quiet time is acknowledged at once, and the
 * grant ends there, so the next segment's acknowledgement is held.
 */
static void quick_space_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 49000;
    uint16_t lport;

    reset_all();
    tcp_delack = 1;
    conn = open_conn(&sock, 130, &peer_seq, &lport);
    rx_unread(conn, 130, lport, &peer_seq, 30);
    kernel_ticks += conn->rto + 1u;
    n_segs = 0;
    rx_unread(conn, 130, lport, &peer_seq, 1);
    CHECK("quick: below half the ring free, data after a quiet time is acknowledged at once",
          n_segs == 1 && last_ack() == peer_seq);
    CHECK("and the grant ends with it", conn->ack_quick == 0);
    rx_unread(conn, 130, lport, &peer_seq, 1);
    CHECK("so the next segment's acknowledgement is held", n_segs == 1 && conn->delack_due != 0);
    reset_all();
}

/** Run the rows of the acknowledgement rules, `quick_rows` to `batch_rows`. */
static void ack_rows(void)
{
    quick_rows();
    delack_rows();
    delack_read_rows();
    options_mss_rows();
    quick_space_rows();
    window_update_rows();
    batch_rows();
    joined_rows();
    joined_late_rows();
    window_growth_rows();
    hystart_rows(8);
    hystart_rows(4);
    hystart_train_rows(2000);
    hystart_train_rows(7000);
    sack_many_rows();
    timeout_in_recovery_rows();
}

/** The urgent pointer of the segment this stack sent last, or -1. */
static int last_urgent(void)
{
    return last_flags() & F_URG ? (int)read16be(segs[n_segs - 1].data + 18) : -1;
}

/**
 * Check the sender's half of urgent data, by Linux's __tcp_transmit_skb: the
 * segments that start before the byte after the urgent one point at it, the
 * one a timeout sends again among them, and no later one does; nothing is held
 * for Nagle's algorithm until the byte is acknowledged; and while the peer's
 * window is closed the probe that points at the byte goes first.
 */
static void urgent_send_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 45000, first;
    uint16_t lport;
    unsigned ticks = 0;

    reset_all();
    conn = open_conn(&sock, 125, &peer_seq, &lport);
    first = conn->snd_nxt;
    CHECK("urgent: three bytes sent with MSG_OOB point past the third",
          tcp_send(&sock, (const uint8_t *)"abc", 3, TCP_SEND_URGENT) == 3 && n_segs == 1 &&
              last_urgent() == 3);
    CHECK("a byte sent after them goes at once and has no pointer",
          tcp_send(&sock, (const uint8_t *)"d", 1, TCP_SEND_PLAIN) == 1 && n_segs == 2 &&
              last_urgent() == -1);
    n_segs = 0;
    while (n_segs == 0 && ticks++ < 2 * TCP_RTO_MAX) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("the segment a timeout sends again points at the byte still",
          n_segs == 1 && read32be(segs[0].data + 4) == first && last_urgent() == 3);
    rx(125, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    n_segs = 0;
    CHECK("with the urgent byte acknowledged Nagle's algorithm holds a second short segment",
          tcp_send(&sock, (const uint8_t *)"e", 1, TCP_SEND_PLAIN) == 1 &&
              tcp_send(&sock, (const uint8_t *)"f", 1, TCP_SEND_PLAIN) == 1 && n_segs == 1 &&
              last_urgent() == -1);
    rx(125, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    rx(125, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("a part of a message that goes whole is not marked",
          tcp_send(&sock, (const uint8_t *)"g", 1, TCP_SEND_URGENT_SHORT) == 1 &&
              last_urgent() == -1 && conn->snd_up == conn->snd_una);
    rx(125, lport, peer_seq, conn->snd_nxt, F_ACK, 0, (const char *)0, 0);

    n_segs = 0;
    first = conn->snd_nxt;
    CHECK("into a closed window an urgent byte is queued and not sent",
          tcp_send(&sock, (const uint8_t *)"h", 1, TCP_SEND_URGENT) == 1 && n_segs == 0);
    for (ticks = 0; n_segs == 0 && ticks < 2 * TCP_RTO_MAX; ticks++) {
        kernel_ticks++;
        svc_timers_pass();
    }
    CHECK("the probe of the window at the oldest byte goes first and points at the urgent one",
          n_segs == 2 && read32be(segs[0].data + 4) == first && (segs[0].data[13] & F_URG) &&
              read16be(segs[0].data + 18) == 1 && segs[0].len == TCP_HDR_SIZE);
    CHECK("and the one before it as well",
          read32be(segs[1].data + 4) == first - 1u && last_urgent() == 2);
    n_segs = 0;
    rx(125, lport, peer_seq, first, F_ACK, 65535, (const char *)0, 0);
    CHECK("the window open, the byte goes with its pointer", n_segs == 1 && last_urgent() == 1);
    rx(125, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("and its acknowledgement ends urgent mode", conn->snd_up == conn->snd_una);
}

/**
 * Check the receiver's half, by Linux's tcp_check_urg and tcp_urg: a pointer
 * signals the owner once, before its byte or with it; the byte is kept as it
 * comes; a pointer to a byte already here says nothing; and one to a further
 * byte moves the mark, a reader who stands at the last passing that byte.
 */
static void urgent_receive_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 46000, base;
    uint16_t lport;

    reset_all();
    conn = open_conn(&sock, 126, &peer_seq, &lport);
    sock.owner = (struct fown *)&sock;
    urgent_owed = urgent_woken = 0;
    base = conn->recv_tail;
    peer_urg = 3;
    rx(126, lport, peer_seq, conn->snd_nxt, (uint8_t)(F_ACK | F_URG), 65535, "abc", 3);
    CHECK("urgent: a pointer past the third byte gives it and one signal",
          conn->urg_state == TCP_URG_HERE && conn->urg_byte == 'c' && conn->urg_at == base + 2 &&
              urgent_owed == 1 && urgent_woken == 1);
    conn->recv_tail += 3;
    peer_seq += 3;
    CHECK("the mark is two bytes from the reader", tcp_mark_from(conn, conn->recv_head) == 2);

    conn->urg_state = TCP_URG_TAKEN;
    peer_urg = 1;
    rx(126, lport, peer_seq - 1u, conn->snd_nxt, (uint8_t)(F_ACK | F_URG), 65535, "c", 1);
    CHECK("the byte sent again is not urgent again",
          conn->urg_state == TCP_URG_TAKEN && urgent_owed == 1 && urgent_woken == 1);

    conn->recv_head = conn->urg_at;
    peer_urg = 2;
    rx(126, lport, peer_seq, conn->snd_nxt, (uint8_t)(F_ACK | F_URG), 65535, (const char *)0, 0);
    CHECK("a pointer with no data names a byte still to come, and signals",
          conn->urg_state == TCP_URG_AHEAD && conn->urg_at == conn->recv_tail + 1 &&
              urgent_owed == 2 && urgent_woken == 1);
    CHECK("the reader at the old mark is past its byte", conn->recv_head == conn->recv_tail);
    rx(126, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, "xyz", 3);
    CHECK("the byte comes with a segment that has no pointer",
          conn->urg_state == TCP_URG_HERE && conn->urg_byte == 'y' && urgent_owed == 2 &&
              urgent_woken == 2);
    conn->recv_tail += 3;
    peer_seq += 3;

    conn->recv_head = conn->recv_tail;
    conn->urg_state = TCP_URG_NONE;
    peer_urg = 0;
    rx(126, lport, peer_seq, conn->snd_nxt, (uint8_t)(F_ACK | F_URG), 65535, "q", 1);
    CHECK("a pointer of 0 names the segment's first byte",
          conn->urg_state == TCP_URG_HERE && conn->urg_byte == 'q' && urgent_owed == 3);
    sock.owner = NULL;
    reset_all();
}

/**
 * Find the timestamps of the `i`th segment sent: 1 with this side's value in
 * `*val` and its echo of the peer's in `*ecr`, or 0 when it has none.
 */
static int sent_ts(unsigned i, uint32_t *val, uint32_t *ecr)
{
    const uint8_t *opt;

    if (i >= n_segs || i >= MAX_SEGS) {
        return 0;
    }
    opt = sent_option(segs[i].data, segs[i].len, 8);
    if (!opt || opt[1] != 10) {
        return 0;
    }
    *val = read32be(opt + 2);
    *ecr = read32be(opt + 6);
    return 1;
}

/** Whether the last segment sent is an acknowledgement alone of `ack` that
 * echoes `ecr`. */
static int last_echoes(uint32_t ack, uint32_t ecr)
{
    uint32_t val, got;

    return n_segs > 0 && last_flags() == F_ACK && last_ack() == ack &&
           sent_ts(n_segs - 1, &val, &got) && got == ecr;
}

/**
 * Open a connection to the peer's `port` as `open_conn` does, for a peer that
 * sends timestamps, 5000 on its clock, when this side's SYN offered them, as a
 * true peer does.
 */
static struct tcb *open_ts_conn(struct socket *sock, uint16_t port, uint32_t *peer_seq,
                                uint16_t *lport)
{
    struct tcb *conn;
    uint32_t none;

    sock_clear(sock);
    n_segs = 0;
    CHECK("a connection can be opened", tcp_connect(sock, net_addr4(PEER), port) == 0);
    conn = sock->tcb;
    *lport = read16be(segs[0].data + 0);
    peer_ts = sent_ts(0, &peer_tsecr, &none);
    peer_tsval = 5000;
    rx(port, *lport, *peer_seq, read32be(segs[0].data + 4) + 1, (uint8_t)(F_SYN | F_ACK), 65535,
       (const char *)0, 0);
    (*peer_seq)++;
    n_segs = 0;
    return conn;
}

/**
 * Check who sends timestamps and what a segment with them holds: a SYN offers
 * them with nothing to echo, and once the peer's has them every segment has,
 * the peer's last echoed and this side's in milliseconds, twelve bytes less
 * data in each and the data whole behind them, one sent again too, whether the
 * peer, the path or a report that comes later bounds the segment. A peer whose
 * SYN has none is sent none, and with `tcp_timestamps` at 0 neither end is
 * offered them. Its 1 adds an offset to this side's, and its 2 none.
 */
static void timestamp_offer_rows(void)
{
    static uint8_t bytes[4000];
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 5000, val, ecr, was;
    uint16_t lport;
    unsigned i;

    for (i = 0; i < sizeof(bytes); i++) {
        bytes[i] = (uint8_t)(i * 7u + i / 256u);
    }
    reset_all();
    sock_clear(&sock);
    (void)tcp_connect(&sock, net_addr4(PEER), 80);
    CHECK("a SYN offers timestamps and echoes none", sent_ts(0, &val, &ecr) && ecr == 0);
    CHECK("which do not tell the time since the boot", val != (uint32_t)tick_msecs(kernel_ticks));

    reset_all();
    conn = open_ts_conn(&sock, 80, &peer_seq, &lport);
    was = peer_tsecr;
    CHECK("both have them, for twelve bytes of each segment",
          peer_ts && conn->ts_ok && conn->snd_mss == TCP_MSS - 12);
    kernel_ticks += 10;
    stream_base = conn->snd_nxt;
    stream_on = 1;
    CHECK("two full segments go", tcp_send(&sock, bytes, 2896, TCP_SEND_PLAIN) == 2896 &&
                                      n_segs == 2 && segs[0].len == 32 + TCP_MSS - 12);
    CHECK("each with the peer's timestamp and the milliseconds since the SYN's",
          sent_ts(0, &val, &ecr) && ecr == 5000 && val - was == 10u * 1000u / TICK_HZ &&
              sent_ts(1, &val, &ecr) && ecr == 5000);
    n_segs = 0;
    (void)ticks_until_sent(2 * TCP_RTO_INIT);
    CHECK("the first sent again has the time it is sent at",
          n_segs == 1 && segs[0].len == 32 + TCP_MSS - 12 && sent_ts(0, &was, &ecr) && was != val);
    stream_on = 0;
    for (i = 0; i < 2896 && stream_got[i] == bytes[i]; i++) {
    }
    CHECK("and the bytes are whole behind them", i == 2896);
    n_segs = 0;
    tcp_path_mtu(net_ip_addr, PEER, lport, 80, conn->snd_una, 1480);
    CHECK("a path of 1480 bytes leaves 1428", conn->snd_mss == 1428 && segs[0].len == 32 + 1428);

    reset_all();
    peer_mss = 1000;
    conn = open_ts_conn(&sock, 80, &peer_seq, &lport);
    CHECK("a peer that takes 1000 bytes is sent 988", conn->snd_mss == 988);
    reset_all();
    peer_mss = TCP_MSS;
    model_path_mtu = 1400;
    conn = open_ts_conn(&sock, 80, &peer_seq, &lport);
    CHECK("and a path known to take 1400 is sent 1348", conn->snd_mss == 1348);
    model_path_mtu = 0;

    reset_all();
    conn = open_conn(&sock, 80, &peer_seq, &lport);
    CHECK("a peer with none in its SYN is sent none",
          tcp_send(&sock, bytes, 10, TCP_SEND_PLAIN) == 10 && !sent_ts(0, &val, &ecr) &&
              conn->snd_mss == TCP_MSS && segs[0].len == 30);

    reset_all();
    tcp_timestamps = 2;
    sock_clear(&sock);
    (void)tcp_connect(&sock, net_addr4(PEER), 80);
    CHECK("a tcp_timestamps of 2 adds no offset",
          sent_ts(0, &val, &ecr) && val == (uint32_t)tick_msecs(kernel_ticks));
    reset_all();
    tcp_timestamps = 0;
    sock_clear(&sock);
    (void)tcp_connect(&sock, net_addr4(PEER), 80);
    CHECK("and with 0 a SYN offers none", n_segs == 1 && !sent_ts(0, &val, &ecr));
    reset_all();
}

/**
 * Check the timestamps of a passive handshake: the SYN-ACK answers a SYN that
 * has them with the peer's, unless `tcp_timestamps` is 0, and one that has none
 * with none. An ACK that echoes a timestamp no SYN-ACK had, counted in
 * TSEcrRejected, or that is older than the SYN, in PAWSEstab, is acknowledged
 * and ends no handshake, and a reset with either is ignored; the true ACK ends
 * it.
 */
static void timestamp_passive_rows(void)
{
    struct socket lsock;
    struct tcb *conn;
    uint32_t val, ecr, iss, strays, old;
    int on;

    for (on = 2; on >= 0; on--) {
        reset_all();
        sock_pooled = 0;
        tcp_timestamps = on != 0;
        peer_ts = on != 1;
        peer_tsval = 7000;
        peer_tsecr = 0;
        sock_clear(&lsock);
        CHECK("a listener can be opened", tcp_listen(&lsock, 22) == 0);
        rx(4000, 22, 900, 0, F_SYN, 65535, (const char *)0, 0);
        CHECK("a SYN is answered", n_segs == 1 && last_flags() == (F_SYN | F_ACK));
        CHECK("with timestamps when both ends have them",
              on == 2 ? sent_ts(0, &val, &ecr) && ecr == 7000 : !sent_ts(0, &val, &ecr));
    }

    reset_all();
    sock_pooled = 0;
    peer_ts = 1;
    peer_tsval = 7000;
    peer_tsecr = 0;
    sock_clear(&lsock);
    (void)tcp_listen(&lsock, 22);
    rx(4000, 22, 900, 0, F_SYN, 65535, (const char *)0, 0);
    iss = read32be(segs[0].data + 4);
    (void)sent_ts(0, &val, &ecr);
    conn = tcp_find(net_addr4(net_ip_addr), 22, net_addr4(PEER), 4000);
    strays = net_mib.tcp_tsecr_rejected;
    old = net_mib.tcp_paws_estab;
    peer_tsecr = val + 1u;
    n_segs = 0;
    rx(4000, 22, 901, iss + 1, F_ACK, 65535, (const char *)0, 0);
    CHECK("an ACK that echoes no SYN-ACK is acknowledged and ends nothing",
          conn->state == TCP_SYN_RCVD && last_echoes(901, 7000) &&
              net_mib.tcp_tsecr_rejected == strays + 1);
    rx(4000, 22, 901, 0, F_RST, 65535, (const char *)0, 0);
    CHECK("nor does such a reset", conn->state == TCP_SYN_RCVD && conn->in_use);
    kernel_ticks += TCP_INVALID_RATELIMIT;
    peer_tsecr = val;
    peer_tsval = 6999;
    n_segs = 0;
    rx(4000, 22, 901, iss + 1, F_ACK, 65535, (const char *)0, 0);
    CHECK("an ACK older than the SYN is acknowledged and ends nothing",
          conn->state == TCP_SYN_RCVD && last_echoes(901, 7000) &&
              net_mib.tcp_paws_estab == old + 1);
    rx(4000, 22, 901, 0, F_RST, 65535, (const char *)0, 0);
    CHECK("nor does an old reset", conn->state == TCP_SYN_RCVD && conn->in_use);
    peer_tsval = 7003;
    rx(4000, 22, 901, iss + 1, F_ACK, 65535, (const char *)0, 0);
    CHECK("the true ACK ends the handshake, and its timestamp is the next to echo",
          conn->state == TCP_ESTABLISHED && conn->ts_recent == 7003);
    tcb_put(conn);
    reset_all();
}

/**
 * Check a SYN-ACK's echo in SYN_SENT: of a timestamp no SYN had, it is of
 * another connection, answered with a reset and counted in PAWSActive, and a
 * reset with it is ignored; of the first of two SYNs, or of the second when
 * `second` is set, it is the answer.
 */
static void timestamp_active_rows(int second)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t iss, first, last, ecr, strays;
    uint16_t lport;

    reset_all();
    sock_clear(&sock);
    (void)tcp_connect(&sock, net_addr4(PEER), 80);
    conn = sock.tcb;
    iss = read32be(segs[0].data + 4);
    lport = read16be(segs[0].data + 0);
    (void)sent_ts(0, &first, &ecr);
    (void)ticks_until_sent(2 * TCP_RTO_INIT);
    CHECK("the SYN sent again has a later timestamp",
          n_segs == 2 && sent_ts(1, &last, &ecr) && last - first >= 1000u);
    strays = net_mib.tcp_paws_active;
    peer_ts = 1;
    peer_tsval = 5000;
    peer_tsecr = first - 1u;
    n_segs = 0;
    rx(80, lport, 300, iss + 1, (uint8_t)(F_SYN | F_ACK), 65535, (const char *)0, 0);
    CHECK("a SYN-ACK that echoes neither is answered with a reset",
          conn->state == TCP_SYN_SENT && n_segs == 1 && last_flags() == F_RST &&
              net_mib.tcp_paws_active == strays + 1);
    rx(80, lport, 0, iss + 1, (uint8_t)(F_RST | F_ACK), 0, (const char *)0, 0);
    CHECK("and such a reset is ignored", conn->state == TCP_SYN_SENT);
    peer_tsecr = second ? last : first;
    rx(80, lport, 300, iss + 1, (uint8_t)(F_SYN | F_ACK), 65535, (const char *)0, 0);
    CHECK("one that echoes the first or the second is the answer",
          conn->state == TCP_ESTABLISHED && last_echoes(301, 5000));
    reset_all();
}

/**
 * Check what an acknowledgement echoes: the timestamp of the first segment it
 * covers when it was held for a second, so that the peer's round trip counts
 * the hold, and none of a segment past a hole (RFC 7323, section 4.3). A held
 * acknowledgement goes at the second segment of 1000 bytes in a row, which with
 * the timestamps' header is a full one.
 */
static void timestamp_echo_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 5000;
    uint16_t lport;

    reset_all();
    tcp_delack = 1;
    conn = open_ts_conn(&sock, 80, &peer_seq, &lport);
    rx_data(conn, 80, lport, &peer_seq, F_ACK, TCP_MSS - 12);
    rx_data(conn, 80, lport, &peer_seq, F_ACK, 1000);
    rx_data(conn, 80, lport, &peer_seq, F_ACK, 1000);
    CHECK("two segments of 1000 bytes in a row make that the size of a full one",
          conn->rcv_mss == 1000);
    spend_quick(conn, 80, lport, &peer_seq);
    peer_tsval = 6000;
    rx_data(conn, 80, lport, &peer_seq, F_ACK, 1000);
    CHECK("the acknowledgement of one is held", n_segs == 0);
    peer_tsval = 6030;
    rx_data(conn, 80, lport, &peer_seq, F_ACK, 1000);
    CHECK("that of two echoes the first's timestamp", n_segs == 1 && last_echoes(peer_seq, 6000));
    peer_tsval = 6060;
    rx(80, lport, peer_seq + 500u, conn->snd_nxt, F_ACK, 65535, full_seg, 100);
    CHECK("that of a segment past a hole echoes the last before it",
          n_segs == 2 && last_ack() == peer_seq && conn->ts_recent == 6000);
    peer_tsval = 6090;
    rx_data(conn, 80, lport, &peer_seq, F_ACK, 500);
    CHECK("and the one that fills it is echoed",
          n_segs == 3 && conn->ts_recent == 6090 && conn->rcv_nxt == peer_seq + 100u);
    reset_all();
}

/**
 * Have the connection `conn` stand where it stands once the peer has sent the
 * rest of 4 GiB after its last `n` bytes, 34 s later on a line of 1 Gbit: its
 * next byte has the number those began at.
 */
static void wrap_sequence(struct tcb *conn, uint32_t n)
{
    conn->rcv_nxt -= n;
    conn->rcv_wup -= n;
    conn->rcv_adv -= n;
    conn->rcv_acked -= n;
    kernel_ticks += 34u * TICK_HZ;
}

/**
 * A segment the network kept while the sequence numbers went round comes when
 * its number is the next expected again. Its timestamp tells it from the data
 * sent now (RFC 7323, section 5): it is acknowledged, counted in PAWSEstab and
 * not taken, and the true data is.
 */
static void timestamp_wrap_row(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 5000, first, old;
    uint16_t lport;

    reset_all();
    conn = open_ts_conn(&sock, 80, &peer_seq, &lport);
    first = peer_seq;
    rx(80, lport, first, conn->snd_nxt, F_ACK | F_PSH, 65535, "old data", 8);
    CHECK("a segment is taken", conn->rcv_nxt == first + 8u);
    peer_tsval += 34000;
    wrap_sequence(conn, 16);
    rx(80, lport, first - 8u, conn->snd_nxt, F_ACK | F_PSH, 65535, "8 before", 8);
    CHECK("4 GiB later its number is the next", conn->rcv_nxt == first);

    old = net_mib.tcp_paws_estab;
    delivered_bytes = 0;
    peer_tsval -= 34000;
    n_segs = 0;
    rx(80, lport, first, conn->snd_nxt, F_ACK | F_PSH, 65535, "old data", 8);
    CHECK("the segment that comes a second time is not taken",
          conn->rcv_nxt == first && delivered_bytes == 0);
    CHECK("but acknowledged and counted",
          last_echoes(first, 39000) && net_mib.tcp_paws_estab == old + 1);
    peer_tsval += 34001;
    rx(80, lport, first, conn->snd_nxt, F_ACK | F_PSH, 65535, "new data", 8);
    CHECK("and the data now sent at its number is",
          conn->rcv_nxt == first + 8u && delivered_bytes == 8);
    reset_all();
}

/**
 * Check the segments with an old timestamp that are not such data. An
 * acknowledgement alone from before rcv_nxt is counted in PAWSOldAck and draws
 * none; duplicates that a later one overtook are counted as duplicates, and the
 * third sends the lost segment again, unless they are older than 1.2 times the
 * timeout, when the first is acknowledged and the others held back in
 * TCPACKSkippedPAWS. A SYN draws its challenge, a segment one millisecond older
 * is taken, and so is any once the last is 24 days old, and a reset ends the
 * connection.
 */
static void timestamp_old_rows(void)
{
    static uint8_t bytes[4 * TCP_MSS];
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 5000, una, old, alone, skipped, syns;
    uint16_t lport;
    int i;

    reset_all();
    conn = open_ts_conn(&sock, 80, &peer_seq, &lport);
    peer_tsval = 90000;
    rx_data(conn, 80, lport, &peer_seq, F_ACK, 100);
    CHECK("four segments go",
          tcp_send(&sock, bytes, 4 * (TCP_MSS - 12), TCP_SEND_PLAIN) == 4 * (TCP_MSS - 12) &&
              n_segs == 5);
    una = conn->snd_una;
    old = net_mib.tcp_paws_estab;
    alone = net_mib.tcp_paws_old_ack;
    skipped = net_mib.tcp_ack_skipped_paws;
    n_segs = 0;
    peer_tsval = 89990;
    rx(80, lport, peer_seq - 100u, una, F_ACK, 65535, (const char *)0, 0);
    CHECK("an old acknowledgement alone is counted and draws none",
          n_segs == 0 && net_mib.tcp_paws_old_ack == alone + 1 && net_mib.tcp_paws_estab == old);
    peer_tsval = 90000u - (conn->rto * 1200u / TICK_HZ + 1u);
    for (i = 0; i < 3; i++) {
        rx(80, lport, peer_seq, una, F_ACK, 65535, (const char *)0, 0);
    }
    CHECK("duplicates older than the timeout are acknowledged once and count for nothing",
          n_segs == 1 && last_echoes(peer_seq, 90000) && net_mib.tcp_paws_estab == old + 3 &&
              net_mib.tcp_ack_skipped_paws == skipped + 2 && conn->dup_acks == 0);
    peer_tsval = 89990;
    n_segs = 0;
    for (i = 0; i < 3; i++) {
        rx(80, lport, peer_seq, una, F_ACK, 65535, (const char *)0, 0);
    }
    CHECK("three that a later one overtook send the lost segment again",
          n_segs == 1 && read32be(segs[0].data + 4) == una &&
              conn->recovering == TCP_RECOVER_FAST && conn->ts_recent == 90000);

    syns = net_mib.tcp_syn_challenge;
    rx(80, lport, peer_seq, una, F_SYN, 65535, (const char *)0, 0);
    CHECK("an old SYN draws the challenge of any other",
          net_mib.tcp_syn_challenge == syns + 1 && net_mib.tcp_paws_estab == old + 3);
    peer_tsval = 89999;
    rx_data(conn, 80, lport, &peer_seq, F_ACK, 10);
    CHECK("a segment a millisecond older is taken and leaves the timestamp",
          conn->rcv_nxt == peer_seq && conn->ts_recent == 90000);
    peer_tsval = 50000;
    kernel_ticks += 24u * 86400u * TICK_HZ - 1u;
    rx(80, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, full_seg, 10);
    CHECK("an old one is not a tick before 24 days", conn->rcv_nxt == peer_seq);
    kernel_ticks++;
    rx_data(conn, 80, lport, &peer_seq, F_ACK, 10);
    CHECK("and is then, with the clock it tells",
          conn->rcv_nxt == peer_seq && conn->ts_recent == 50000);
    peer_tsval = 40000;
    rx(80, lport, peer_seq, 0, F_RST, 0, (const char *)0, 0);
    CHECK("an old reset ends the connection", conn->state == TCP_CLOSED);
    reset_all();
}

/**
 * Check TIME_WAIT with timestamps, as Linux's tcp_timewait_state_process: a
 * SYN before `rcv_nxt` with a newer one opens the pair again and one with an
 * older does not, though past `rcv_nxt`, but is acknowledged, counted in
 * PAWSTimewait, and starts the 60 s again; a reset with an older one is ignored
 * for a minute after the last and ends the TIME_WAIT after it, and with a newer
 * one at once.
 */
static void timestamp_time_wait_rows(void)
{
    struct socket sock, lsock;
    struct tcb *tw, *conn;
    uint32_t peer_seq = 44000, old;
    uint16_t lport;
    int newer;

    for (newer = 1; newer >= 0; newer--) {
        reset_all();
        sock_pooled = 0;
        conn = open_ts_conn(&sock, 88, &peer_seq, &lport);
        tcp_close(&sock);
        rx(88, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
        rx(88, lport, peer_seq, conn->snd_nxt, (uint8_t)(F_FIN | F_ACK), 65535, (const char *)0, 0);
        peer_seq++;
        sock_clear(&lsock);
        (void)tcp_listen(&lsock, lport);
        n_segs = 0;
        old = net_mib.tcp_paws_time_wait;
        kernel_ticks += 100;
        peer_tsval = newer ? 5001 : 4999;
        rx(88, lport, newer ? peer_seq - 1000u : peer_seq + 1000u, 0, F_SYN, 65535, (const char *)0,
           0);
        if (newer) {
            conn = tcp_find(net_addr4(net_ip_addr), lport, net_addr4(PEER), 88);
            CHECK("a SYN before rcv_nxt with a newer timestamp opens the pair again",
                  tw_count == 0 && conn && conn->state == TCP_SYN_RCVD && n_segs == 1 &&
                      last_flags() == (F_SYN | F_ACK) && last_ack() == peer_seq - 999u);
            tcb_put(conn);
        } else {
            tw = tw_first;
            CHECK("one past it with an older is acknowledged and counted",
                  tw_count == 1 && last_echoes(peer_seq, 5000) &&
                      net_mib.tcp_paws_time_wait == old + 1 &&
                      tw->timewait_until == (uint32_t)kernel_ticks + TCP_MS(60000));
            tcp_close(&lsock);
            rx(88, lport, peer_seq, 0, F_RST, 0, (const char *)0, 0);
            CHECK("an old reset is ignored",
                  tw_count == 1 && net_mib.tcp_paws_time_wait == old + 2);
            kernel_ticks = tw->ts_recent_at + 60u * TICK_HZ;
            rx(88, lport, peer_seq, 0, F_RST, 0, (const char *)0, 0);
            CHECK("until a minute after the last timestamp", tw_count == 0);
        }
    }
    reset_all();
}

/**
 * Check that three SACK blocks go beside the timestamps, which with a fourth
 * would pass the header's 60 bytes, and that an acknowledgement after a timeout
 * sets the timeout by the round trip its echo gives, where the one without
 * timestamps leaves it doubled.
 */
static void timestamp_room_rows(void)
{
    static uint8_t bytes[100];
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 5000, val, ecr, doubled;
    uint16_t lport;
    const uint8_t *sack;
    int stamped;
    unsigned i;

    reset_all();
    peer_sack = 1;
    conn = open_ts_conn(&sock, 80, &peer_seq, &lport);
    peer_sack = 0;
    for (i = 1; i <= 5; i++) {
        rx(80, lport, peer_seq + 200u * i, conn->snd_nxt, F_ACK, 65535, full_seg, 100);
    }
    sack = sent_option(segs[n_segs - 1].data, segs[n_segs - 1].len, 5);
    CHECK("an acknowledgement names three of five ranges beside the timestamps",
          n_segs == 5 && sent_ts(4, &val, &ecr) && sack && sack[1] == 26 && segs[4].len == 60 &&
              read32be(sack + 2) == peer_seq + 1000u);

    for (stamped = 1; stamped >= 0; stamped--) {
        reset_all();
        conn = stamped ? open_ts_conn(&sock, 80, &peer_seq, &lport)
                       : open_conn(&sock, 80, &peer_seq, &lport);
        (void)tcp_send(&sock, bytes, 100, TCP_SEND_PLAIN);
        (void)ticks_until_sent(2 * TCP_RTO_INIT);
        doubled = conn->rto;
        CHECK("a timeout doubles the timeout", n_segs == 2 && doubled == 2 * TCP_RTO_INIT);
        (void)sent_ts(1, &peer_tsecr, &ecr);
        kernel_ticks += TCP_MS(20);
        rx(80, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
        CHECK("the echo of the data sent again sets it by the round trip, 20 ms",
              stamped ? conn->rto == TCP_RTO_MIN && conn->srtt == TCP_MS(20) << 3
                      : conn->rto == doubled);
    }
    reset_all();
}

/** Whether the peer's last segment drew one acknowledgement, of `ack`, whose
 * SACK option names the `n` blocks `want` and no other. */
static int dsack_got(uint32_t ack, const uint32_t *want, unsigned n)
{
    return n_segs == 1 && last_ack() == ack && sacks_are(want, n);
}

/** Set the two blocks of `want`. */
static void dsack_want(uint32_t *want, uint32_t s0, uint32_t e0, uint32_t s1, uint32_t e1)
{
    want[0] = s0;
    want[1] = e0;
    want[2] = s1;
    want[3] = e1;
}

/** Send `conn` the `len` bytes `text` from the peer's port 89 at `seq`, after
 * forgetting the segments sent so far. */
static void dsack_rx(const struct tcb *conn, uint16_t lport, uint32_t seq, const char *text)
{
    unsigned len = 0;

    while (text[len]) {
        len++;
    }
    n_segs = 0;
    rx(89, lport, seq, conn->snd_nxt, F_ACK, 65535, text, (uint16_t)len);
}

/** The reports of data below rcv_nxt, on a connection whose peer's next byte
 * is `p`: a segment that comes whole a second time, reported once, and the
 * head of a segment that was taken, before a kept range. Leaves rcv_nxt at
 * p + 15 and [p + 20, p + 25) kept. */
static void dsack_old_rows(const struct tcb *conn, uint16_t lport, uint32_t p)
{
    uint32_t want[4], old = net_mib.tcp_dsack_old_sent;

    dsack_rx(conn, lport, p, "0123456789");
    dsack_rx(conn, lport, p, "0123456789");
    dsack_want(want, p, p + 10, 0, 0);
    CHECK("a segment that comes whole a second time is reported in its acknowledgement",
          dsack_got(p + 10, want, 1) && net_mib.tcp_dsack_old_sent == old + 1);
    dsack_rx(conn, lport, p + 20, "late1");
    dsack_want(want, p + 20, p + 25, 0, 0);
    CHECK("and in none after it", dsack_got(p + 10, want, 1) && !conn->dsack);
    dsack_rx(conn, lport, p + 5, "56789abcde");
    dsack_want(want, p + 5, p + 10, p + 20, p + 25);
    CHECK("the head of a segment that was taken before is reported, before the kept range",
          dsack_got(p + 15, want, 2) && net_mib.tcp_dsack_old_sent == old + 2);
}

/** The reports of data kept past a hole, after `dsack_old_rows`: a segment
 * that comes again, the part of one that a kept range holds, and of one that
 * joins two ranges its part in the first. Leaves [p + 18, p + 35) kept. */
static void dsack_kept_rows(const struct tcb *conn, uint16_t lport, uint32_t p)
{
    uint32_t want[4], ofo = net_mib.tcp_dsack_ofo_sent;

    dsack_rx(conn, lport, p + 20, "late1");
    dsack_want(want, p + 20, p + 25, p + 20, p + 25);
    CHECK("a segment kept past a hole that comes again is reported, and then its range",
          dsack_got(p + 15, want, 2) && net_mib.tcp_dsack_ofo_sent == ofo + 1);
    dsack_rx(conn, lport, p + 18, "xxlat");
    dsack_want(want, p + 20, p + 23, p + 18, p + 25);
    CHECK("of a segment that runs into a kept range, the part that was kept",
          dsack_got(p + 15, want, 2) && net_mib.tcp_dsack_ofo_sent == ofo + 2);
    dsack_rx(conn, lport, p + 30, "late2");
    dsack_rx(conn, lport, p + 23, "e1yyyyylat");
    dsack_want(want, p + 23, p + 25, p + 18, p + 35);
    CHECK("of one that joins two kept ranges, its part in the first",
          dsack_got(p + 15, want, 2) && net_mib.tcp_dsack_ofo_sent == ofo + 3);
}

/**
 * Check what an acknowledgement reports of data that came a second time
 * (D-SACK, RFC 2883), in the first block of its SACK option and once: a
 * segment taken whole before, in the window and before it; the head of a
 * segment that was taken; a segment kept past a hole, and the part of one
 * that a kept range holds, of the first range when it joins two; and the head
 * of a kept range that data in order ran into. The kept range the data lies
 * in follows it. Each report counts in TCPDSACKOldSent or TCPDSACKOfoSent. A
 * peer that did not permit selective acknowledgements gets none, and beside
 * the timestamps the report is one of the option's three blocks.
 */
static void dsack_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t p = 4000, want[4], old, ofo;
    uint16_t lport;
    const uint8_t *sack;
    unsigned i;

    reset_all();
    peer_sack = 1;
    conn = open_conn(&sock, 89, &p, &lport);
    peer_sack = 0;
    old = net_mib.tcp_dsack_old_sent;
    ofo = net_mib.tcp_dsack_ofo_sent;
    dsack_old_rows(conn, lport, p);
    dsack_kept_rows(conn, lport, p);
    dsack_rx(conn, lport, p + 15, "fghxx");
    dsack_want(want, p + 18, p + 20, 0, 0);
    CHECK("data in order that runs into a kept range reports the range's head",
          dsack_got(p + 35, want, 1) && net_mib.tcp_dsack_old_sent == old + 3);
    dsack_rx(conn, lport, p, "0123456789");
    dsack_want(want, p, p + 10, 0, 0);
    CHECK("a segment from before the window is answered with a report of it",
          dsack_got(p + 35, want, 1) && net_mib.tcp_dsack_old_sent == old + 4 &&
              net_mib.tcp_dsack_ofo_sent == ofo + 3);

    reset_all();
    p = 4000;
    conn = open_conn(&sock, 89, &p, &lport);
    dsack_rx(conn, lport, p, "0123456789");
    dsack_rx(conn, lport, p, "0123456789");
    CHECK("a peer that did not permit selective acknowledgements is sent no report",
          dsack_got(p + 10, want, 0) && !conn->dsack && net_mib.tcp_dsack_old_sent == old + 4);

    reset_all();
    p = 5000;
    peer_sack = 1;
    conn = open_ts_conn(&sock, 80, &p, &lport);
    peer_sack = 0;
    for (i = 1; i <= 3; i++) {
        rx(80, lport, p + 200u * i, conn->snd_nxt, F_ACK, 65535, full_seg, 100);
    }
    n_segs = 0;
    rx(80, lport, p + 400u, conn->snd_nxt, F_ACK, 65535, full_seg, 100);
    sack = n_segs == 1 ? sent_option(segs[0].data, segs[0].len, 5) : (const uint8_t *)0;
    CHECK("beside the timestamps the report is the first of the option's three blocks",
          sack && sack[1] == 26 && segs[0].len == 60 && read32be(sack + 2) == p + 400u &&
              read32be(sack + 6) == p + 500u && read32be(sack + 10) == p + 400u &&
              read32be(sack + 18) == p + 600u);
    reset_all();
}

/** Run the rows of timestamps (RFC 7323). */
static void timestamp_rows(void)
{
    timestamp_offer_rows();
    timestamp_passive_rows();
    timestamp_active_rows(0);
    timestamp_active_rows(1);
    timestamp_echo_rows();
    timestamp_wrap_row();
    timestamp_old_rows();
    timestamp_time_wait_rows();
    timestamp_room_rows();
    dsack_rows();
}

/** Check that a round trip is measured on one segment at a time, whose own
 * acknowledgement ends the sample and an earlier one does not. */
static void rtt_sample_rows(void)
{
    struct socket sock;
    struct tcb *conn;
    uint32_t peer_seq = 15000, a_end, b_end;
    uint16_t lport;
    static uint8_t bytes[2920];

    reset_all();
    conn = open_conn(&sock, 87, &peer_seq, &lport);
    CHECK("two segments go out",
          tcp_send(&sock, bytes, 2920, TCP_SEND_PLAIN) == 2920 && n_segs == 2);
    a_end = read32be(segs[0].data + 4) + TCP_MSS;
    b_end = a_end + TCP_MSS;
    CHECK("the sample is on the first", conn->rtt_start != 0 && conn->rtt_seq == a_end);
    kernel_ticks++;
    rx(87, lport, peer_seq, a_end, F_ACK, 65535, (const char *)0, 0);
    CHECK("and its acknowledgement ends the sample", conn->rtt_start == 0);
    n_segs = 0;
    CHECK("a third segment goes out",
          tcp_send(&sock, bytes, 1460, TCP_SEND_PLAIN) == 1460 && n_segs == 1);
    CHECK("with a sample on it", conn->rtt_start != 0 && conn->rtt_seq == b_end + TCP_MSS);
    kernel_ticks++;
    rx(87, lport, peer_seq, b_end, F_ACK, 65535, (const char *)0, 0);
    CHECK("the acknowledgement of the second does not end it", conn->rtt_start != 0);
    kernel_ticks += 9;
    rx(87, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
    CHECK("the acknowledgement of the third does", conn->rtt_start == 0);
}

int main(void)
{
    struct tcb *t;
    unsigned i;

    tcp_init();
    test_send_checks();
    test_send_owned();
    test_late_ns_gone();
    reset_all();
    t = 0;
    for (i = 0; i < 40; i++) {
        struct tcb *b = tcb_alloc();

        CHECK("every block asked for can be had", b != 0);
        tcb_link(b);
        t = i == 20 ? b : t;
    }
    tcb_free(t);
    for (i = 0, t = tcbs; t; t = t->next) {
        i++;
    }
    CHECK("thirty-nine remain after one is freed", i == 39);

    closed_port_rows();

    {
        struct socket sock;
        struct tcb *conn;
        uint32_t iss, peer_seq = 5000;
        uint16_t lport;

        reset_all();
        sock_clear(&sock);
        CHECK("a connection can be opened", tcp_connect(&sock, net_addr4(PEER), 80) == 0);
        conn = sock.tcb;
        CHECK("and it took a control block", conn != 0);
        CHECK("which sent a SYN", n_segs == 1 && (last_flags() & F_SYN) != 0);
        iss = read32be(segs[0].data + 4);
        lport = read16be(segs[0].data + 0);

        rx((uint16_t)80, lport, peer_seq, iss + 1, (uint8_t)(F_SYN | F_ACK), 4096, (const char *)0,
           0);
        CHECK("the handshake completes", cb_connected == 1);
        CHECK("and the connection is established", conn->state == TCP_ESTABLISHED);
        CHECK("and is acknowledged", (last_flags() & F_ACK) != 0);
        peer_seq++;

        n_segs = 0;
        rx((uint16_t)80, lport, peer_seq, iss + 1, (uint8_t)(F_ACK | F_PSH), 4096, "abcd", 4);
        CHECK("data in order is delivered", cb_deliver == 1 && delivered_bytes == 4);
        CHECK("and acknowledged", n_segs >= 1 && (last_flags() & F_ACK) != 0);
        CHECK("offering the ring clamped to the field, not zero",
              n_segs >= 1 && read16be(segs[n_segs - 1].data + 14) == 65535);

        cb_deliver = 0;
        delivered_bytes = 0;
        n_segs = 0;
        rx((uint16_t)80, lport, peer_seq, iss + 1, (uint8_t)(F_ACK | F_PSH), 4096, "abcd", 4);
        CHECK("the same data again is not delivered twice", delivered_bytes == 0);
        CHECK("and is acknowledged again", n_segs >= 1);
        peer_seq += 4;

        peer_seq = hole_rows(conn, lport, peer_seq, iss);

        rx((uint16_t)80, lport, peer_seq, iss + 1, F_ACK, 0, (const char *)0, 0);
        CHECK("a zero window is taken", conn->snd_wnd == 0);
        n_segs = 0;
        CHECK("data can be offered while the window is closed",
              tcp_send(&sock, (const uint8_t *)"payload!", 8, TCP_SEND_PLAIN) == 8);
        CHECK("and none of it goes out", n_segs == 0);
        rx((uint16_t)80, lport, peer_seq, iss + 1, F_ACK, 2048, (const char *)0, 0);
        CHECK("a reopened window is taken", conn->snd_wnd == 2048);
        CHECK("and the waiting data goes out", n_segs > 0);
        CHECK("carrying what was offered",
              n_segs > 0 && segs[n_segs - 1].len > 20 && segs[n_segs - 1].data[20] == 'p');

        n_segs = 0;
        rx((uint16_t)80, lport, peer_seq, iss + 1, (uint8_t)(F_ACK | F_FIN), 4096, (const char *)0,
           0);
        CHECK("a FIN is reported to the socket", cb_fin == 1);
        CHECK("and acknowledged", n_segs >= 1 && (last_flags() & F_ACK) != 0);
    }

    {
        struct socket sock;
        struct tcb *conn;
        uint32_t iss, peer_seq = 7000;
        uint16_t lport;
        static uint8_t big[60000];
        unsigned rounds = 0, sent_bytes = 0, j, oversize = 0;

        reset_all();
        sock_clear(&sock);
        for (j = 0; j < sizeof(big); j++) {
            big[j] = (uint8_t)j;
        }
        CHECK("a connection for a large transfer can be opened",
              tcp_connect(&sock, net_addr4(PEER), 82) == 0);
        conn = sock.tcb;
        iss = read32be(segs[0].data + 4);
        lport = read16be(segs[0].data + 0);
        rx((uint16_t)82, lport, peer_seq, iss + 1, (uint8_t)(F_SYN | F_ACK), 65535, (const char *)0,
           0);
        peer_seq++;
        n_segs = 0;
        stream_base = iss + 1;
        stream_on = 1;
        CHECK("the ring takes 60000 bytes in one call",
              tcp_send(&sock, big, (int)sizeof(big), TCP_SEND_PLAIN) == (int)sizeof(big));
        CHECK("and the first burst is the initial congestion window",
              n_segs == TCP_INIT_CWND / TCP_MSS);
        while (conn->send_head != conn->send_tail && rounds < 40) {
            for (j = 0; j < n_segs && j < MAX_SEGS; j++) {
                sent_bytes += segs[j].len - TCP_HDR_SIZE;
                if (segs[j].len - TCP_HDR_SIZE > TCP_MSS) {
                    oversize++;
                }
            }
            n_segs = 0;
            rx((uint16_t)82, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
            rounds++;
        }
        for (j = 0; j < n_segs && j < MAX_SEGS; j++) {
            sent_bytes += segs[j].len - TCP_HDR_SIZE;
        }
        CHECK("every byte left in a bounded number of rounds",
              sent_bytes == sizeof(big) && conn->send_head == conn->send_tail && rounds < 40);
        CHECK("and no segment was larger than an MSS", oversize == 0);
        rx((uint16_t)82, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);

        n_segs = 0;
        {
            unsigned wrong = 0, seen = 0;

            CHECK("the ring takes 20000 more bytes",
                  tcp_send(&sock, big, 20000, TCP_SEND_PLAIN) == 20000);
            rounds = 0;
            for (;;) {
                for (j = 0; j < n_segs && j < MAX_SEGS; j++) {
                    uint32_t off = read32be(segs[j].data + 4) - iss - 1;
                    uint8_t want = (uint8_t)(off < sizeof(big) ? off : off - sizeof(big));

                    seen++;
                    if (segs[j].len > TCP_HDR_SIZE && segs[j].data[TCP_HDR_SIZE] != want) {
                        wrong++;
                    }
                }
                if (conn->send_head == conn->send_tail || rounds >= 40) {
                    break;
                }
                n_segs = 0;
                rx((uint16_t)82, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
                rounds++;
            }
            CHECK("the stream's bytes cross the ring's end in order",
                  seen > 0 && wrong == 0 && conn->send_head == conn->send_tail);
            CHECK("and the ring's indexes are past its size", conn->send_tail > 4u * TCP_BLOCK);
            for (j = 0; j < STREAM_MAX; j++) {
                uint8_t want = big[j < sizeof(big) ? j : j - sizeof(big)];

                if (stream_got[j] != want) {
                    wrong++;
                }
            }
            CHECK(
                "every byte of the 80000 arrived where the stream has it, the ring's end included",
                wrong == 0);
            stream_on = 0;
            rx((uint16_t)82, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
        }

        n_segs = 0;
        ip_tx_refuse = 1;
        CHECK("data is taken while the driver refuses",
              tcp_send(&sock, big, 3000, TCP_SEND_PLAIN) == 3000);
        CHECK("and nothing is counted as sent", n_segs == 0 && conn->send_head == conn->send_ack);
        CHECK("and the refusal is counted", conn->tx_refused == 1);
        kernel_ticks++;
        svc_timers_pass();
        CHECK("the tick sends what the driver refused",
              n_segs == 3 && conn->send_head == conn->send_ack + 3000);
        rx((uint16_t)82, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);

        n_segs = 0;
        ip_tx_accept = 1;
        ip_tx_refuse = 1;
        CHECK("data is taken when the driver refuses the second segment",
              tcp_send(&sock, big, 4000, TCP_SEND_PLAIN) == 4000);
        CHECK("the first segment went and the rest waits",
              n_segs == 1 && conn->send_head == conn->send_ack + TCP_MSS);
        n_segs = 0;
        rx((uint16_t)82, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
        CHECK("the acknowledgement pumps the rest",
              n_segs == 2 && conn->send_head == conn->send_tail);
        rx((uint16_t)82, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);

        n_segs = 0;
        ip_tx_refuse = 1;
        ip_tx_refuse_err = -ENETUNREACH;
        CHECK("data is taken under a permanent error",
              tcp_send(&sock, big, 100, TCP_SEND_PLAIN) == 100);
        CHECK("and counted as sent, for the retransmission timer",
              conn->send_head == conn->send_tail && conn->rto_due != 0);
        ip_tx_refuse_err = -ENOBUFS;
        rx((uint16_t)82, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);

        n_segs = 0;
        cb_error = 0;
        ip_tx_refuse = 1000000;
        CHECK("data is taken while the driver refuses for good",
              tcp_send(&sock, big, 100, TCP_SEND_PLAIN) == 100);
        for (j = 0; j < TCP_REFUSE_GIVEUP_TICKS + 2 && conn->state == TCP_ESTABLISHED; j++) {
            kernel_ticks++;
            svc_timers_pass();
        }
        CHECK("the connection is given up after the bound",
              conn->state == TCP_CLOSED && cb_error == 1 && j > TCP_REFUSE_GIVEUP_TICKS);
        ip_tx_refuse = 0;
    }

    peer_mss_row();
    window_scale_rows();
    sack_rows();
    sack_recovery_rows();
    sack_data_row();
    sack_refused_row();
    rack_rows();
    rack_ts_rows();
    undo_dsack_rows(0);
    undo_dsack_rows(1);
    undo_loss_rows(1);
    undo_loss_rows(0);
    nagle_rows();
    half_close_rows();
    ephemeral_rows();
    range_rows();
    time_wait_cases();
    path_mtu_row();
    keepalive_rows();
    keepalive_timer_rows();
    timer_rows();
    timer_owed_rows();
    timer_limit_rows();
    skipped_tick_rows();
    zero_window_rows();
    zero_window_flight_rows();
    first_probe_rows();
    out_of_window_rows();
    judged_segment_rows();
    closed_window_rx_rows();
    giveup_rows();
    blackhole_rows();
    ack_rows();
    urgent_send_rows();
    urgent_receive_rows();

    {
        struct socket socks[6];
        struct tcb *conns[6];
        uint16_t lports[6];
        uint32_t iss6[6], peer_seq = 9000;
        unsigned c, j;
        static uint8_t bytes[2000];

        reset_all();
        for (c = 0; c < 6; c++) {
            k_memset(&socks[c], 0, sizeof(socks[c]));
            n_segs = 0;
            CHECK("a connection of six can be opened",
                  tcp_connect(&socks[c], net_addr4(PEER), (uint16_t)(90 + c)) == 0);
            conns[c] = socks[c].tcb;
            iss6[c] = read32be(segs[0].data + 4);
            lports[c] = read16be(segs[0].data + 0);
            rx((uint16_t)(90 + c), lports[c], peer_seq, iss6[c] + 1, (uint8_t)(F_SYN | F_ACK),
               65535, (const char *)0, 0);
        }
        peer_seq++;
        n_segs = 0;
        ip_tx_refuse = 1;
        CHECK("the newest connection's data is refused once",
              tcp_send(&socks[5], bytes, 100, TCP_SEND_PLAIN) == 100 && n_segs == 0);
        rx((uint16_t)95, lports[5], peer_seq, conns[5]->snd_nxt, F_ACK, 0, (const char *)0, 0);
        CHECK("then the peer closes its window over the refused segment", conns[5]->snd_wnd == 0);
        for (j = 0; j < TCP_REFUSE_GIVEUP_TICKS + 10; j++) {
            kernel_ticks++;
            svc_timers_pass();
        }
        CHECK("a zero window is not a refusal: the connection is kept",
              conns[5]->state == TCP_ESTABLISHED);
        n_segs = 0;
        rx((uint16_t)95, lports[5], peer_seq, conns[5]->snd_nxt, F_ACK, 65535, (const char *)0, 0);
        CHECK("and the segment goes when the window reopens",
              n_segs >= 1 && conns[5]->send_head == conns[5]->send_tail);
        rx((uint16_t)95, lports[5], peer_seq, conns[5]->snd_nxt, F_ACK, 65535, (const char *)0, 0);
        for (c = 1; c < 5; c++) {
            rx((uint16_t)(90 + c), lports[c], peer_seq, conns[c]->snd_nxt, F_ACK, 0,
               (const char *)0, 0);
            CHECK("a held connection takes data",
                  tcp_send(&socks[c], bytes, 100, TCP_SEND_PLAIN) == 100);
        }
        rx((uint16_t)95, lports[5], peer_seq, conns[5]->snd_nxt, F_ACK, 0, (const char *)0, 0);
        CHECK("and the newest takes data behind a closed window too",
              conns[5]->snd_wnd == 0 && tcp_send(&socks[5], bytes, 100, TCP_SEND_PLAIN) == 100);
        n_segs = 0;
        ip_tx_refuse = 1;
        CHECK("the oldest connection's data is refused once",
              tcp_send(&socks[0], bytes, 100, TCP_SEND_PLAIN) == 100 && n_segs == 0);
        kernel_ticks++;
        svc_timers_pass();
        kernel_ticks++;
        svc_timers_pass();
        CHECK("and the rotation pumps it past the five held ones",
              n_segs == 1 && conns[0]->send_head == conns[0]->send_tail);
    }

    {
        struct socket sock;
        struct tcb *conn;
        uint32_t peer_seq = 11000, lost_from, lost_to, want, rto_before;
        uint16_t lport;
        static uint8_t bytes[24000];
        unsigned j, ticks = 0, rounds = 0, resent = 0, misplaced = 0;
        unsigned batches[8];

        reset_all();
        conn = open_conn(&sock, 83, &peer_seq, &lport);
        grow_window(&sock, conn, 83, lport, peer_seq, 20 * TCP_MSS);
        for (j = 0; j < sizeof(bytes); j++) {
            bytes[j] = (uint8_t)(j * 7 + 1);
        }
        rto_before = conn->rto;
        CHECK("a burst of 24000 bytes is taken",
              tcp_send(&sock, bytes, 24000, TCP_SEND_PLAIN) == 24000);
        CHECK("and goes out whole, seventeen segments",
              n_segs == 17 && conn->send_head == conn->send_tail);
        lost_from = conn->snd_una;
        lost_to = conn->snd_nxt;
        n_segs = 0;
        while (n_segs == 0 && ticks < 2 * TCP_RTO_MAX) {
            kernel_ticks++;
            svc_timers_pass();
            ticks++;
        }
        CHECK("the timer fired after the timeout", ticks == rto_before);
        CHECK("and sent one segment again", n_segs == 1);
        CHECK("the oldest unacknowledged one",
              n_segs == 1 && read32be(segs[0].data + 4) == lost_from);
        CHECK("with the window down to one segment", conn->cwnd == TCP_MSS);
        CHECK("and the timeout doubled", conn->rto == 2 * rto_before);
        CHECK("in the recovery that a timeout begins", conn->recovering == TCP_RECOVER_RTO);
        want = lost_from;
        while (conn->snd_una != lost_to && rounds < 8) {
            uint32_t acked_to = want;

            for (j = 0; j < n_segs && j < MAX_SEGS; j++) {
                uint32_t seq = read32be(segs[j].data + 4);
                unsigned b, plen = segs[j].len - TCP_HDR_SIZE;

                if (seq != want) {
                    misplaced++;
                }
                for (b = 0; b < plen && b + TCP_HDR_SIZE < sizeof(segs[j].data); b++) {
                    if (segs[j].data[TCP_HDR_SIZE + b] != bytes[seq - lost_from + b]) {
                        misplaced++;
                    }
                }
                want = seq + plen;
                acked_to = want;
                resent++;
            }
            batches[rounds] = n_segs;
            n_segs = 0;
            rx(83, lport, peer_seq, acked_to, F_ACK, 65535, (const char *)0, 0);
            rounds++;
        }
        CHECK("every acknowledgement sent the next segments at once, one more each time",
              rounds == 6 && batches[0] == 1 && batches[1] == 2 && batches[2] == 3 &&
                  batches[3] == 4 && batches[4] == 5 && batches[5] == 2);
        CHECK("the segments sent again were in order and carried the ring's bytes", misplaced == 0);
        CHECK("and every one was sent again once", resent == 17 && conn->retransmits == 17);
        CHECK("with no tick between the first and the last", ticks == rto_before);
        CHECK("the burst is acknowledged and the recovery is over",
              conn->snd_una == lost_to && conn->recovering == 0);
        CHECK("with the window grown a segment per acknowledgement, under the threshold",
              conn->cwnd == 7 * TCP_MSS && conn->cwnd <= conn->ssthresh);
        n_segs = 0;
        CHECK("new data is taken after the recovery",
              tcp_send(&sock, bytes, 100, TCP_SEND_PLAIN) == 100);
        CHECK("and goes out at once", n_segs == 1);
        kernel_ticks += 2;
        rx(83, lport, peer_seq, conn->snd_nxt, F_ACK, 65535, (const char *)0, 0);
        CHECK("and its acknowledgement measures the timeout again", conn->rto == rto_before);
    }

    {
        struct socket sock;
        struct tcb *conn;
        uint32_t peer_seq = 12000, hole, hole_len, sent_end, ss;
        uint16_t lport;
        static uint8_t bytes[14600];

        reset_all();
        conn = open_conn(&sock, 84, &peer_seq, &lport);
        grow_window(&sock, conn, 84, lport, peer_seq, 12 * TCP_MSS);
        {
            unsigned b;

            for (b = 0; b < sizeof(bytes); b++) {
                bytes[b] = (uint8_t)(b * 5 + 3);
            }
        }
        CHECK("a burst of ten segments is taken",
              tcp_send(&sock, bytes, 14600, TCP_SEND_PLAIN) == 14600 && n_segs == 10);
        hole = read32be(segs[1].data + 4);
        hole_len = segs[1].len - TCP_HDR_SIZE;
        sent_end = conn->snd_nxt;
        rx(84, lport, peer_seq, hole, F_ACK, 65535, (const char *)0, 0);
        n_segs = 0;
        rx(84, lport, peer_seq, hole, F_ACK, 65535, (const char *)0, 0);
        rx(84, lport, peer_seq, hole, F_ACK, 65535, (const char *)0, 0);
        CHECK("two duplicates send nothing",
              n_segs == 0 && conn->recovering == 0 && conn->dup_acks == 2);
        rx(84, lport, peer_seq, hole, F_ACK, 65535, (const char *)0, 0);
        CHECK("the third sends the hole again at once",
              n_segs == 1 && read32be(segs[0].data + 4) == hole);
        CHECK("whole", n_segs == 1 && segs[0].len == TCP_HDR_SIZE + hole_len);
        {
            unsigned b, wrong = 0;

            for (b = 0; n_segs == 1 && b + TCP_HDR_SIZE < sizeof(segs[0].data); b++) {
                if (segs[0].data[TCP_HDR_SIZE + b] != bytes[TCP_MSS + b]) {
                    wrong++;
                }
            }
            CHECK("with the hole's own bytes", wrong == 0);
        }
        CHECK("beginning the recovery duplicates begin", conn->recovering == TCP_RECOVER_FAST);
        ss = (sent_end - hole) / 2u;
        CHECK("with the threshold at half the flight", conn->ssthresh == ss);
        CHECK("and the window at the threshold plus three segments",
              conn->cwnd == ss + 3 * TCP_MSS);
        rx(84, lport, peer_seq, hole, F_ACK, 65535, (const char *)0, 0);
        CHECK("a further duplicate adds a segment", conn->cwnd == ss + 4 * TCP_MSS);
        rx(84, lport, peer_seq, sent_end, F_ACK, 65535, (const char *)0, 0);
        CHECK("the acknowledgement of everything ends the recovery",
              conn->recovering == 0 && conn->snd_una == sent_end && conn->rto_due == 0);
        CHECK("at the threshold", conn->cwnd == ss);
        CHECK("one segment was sent again", conn->retransmits == 1);
        n_segs = 0;
        rx(84, lport, peer_seq, sent_end, F_ACK, 65535, (const char *)0, 0);
        rx(84, lport, peer_seq, sent_end, F_ACK, 65535, (const char *)0, 0);
        rx(84, lport, peer_seq, sent_end, F_ACK, 65535, (const char *)0, 0);
        CHECK("duplicates of the acknowledgement that ended it begin no recovery",
              n_segs == 0 && conn->recovering == 0);
    }

    {
        struct socket sock;
        struct tcb *conn;
        uint32_t peer_seq = 13000, hole1, hole2, sent_end;
        uint16_t lport;
        static uint8_t bytes[14600];

        reset_all();
        conn = open_conn(&sock, 85, &peer_seq, &lport);
        grow_window(&sock, conn, 85, lport, peer_seq, 12 * TCP_MSS);
        CHECK("a burst of ten segments is taken",
              tcp_send(&sock, bytes, 14600, TCP_SEND_PLAIN) == 14600 && n_segs == 10);
        hole1 = read32be(segs[1].data + 4);
        hole2 = read32be(segs[4].data + 4);
        sent_end = conn->snd_nxt;
        rx(85, lport, peer_seq, hole1, F_ACK, 65535, (const char *)0, 0);
        n_segs = 0;
        rx(85, lport, peer_seq, hole1, F_ACK, 65535, (const char *)0, 0);
        rx(85, lport, peer_seq, hole1, F_ACK, 65535, (const char *)0, 0);
        rx(85, lport, peer_seq, hole1, F_ACK, 65535, (const char *)0, 0);
        CHECK("the third duplicate sends the first hole again",
              n_segs == 1 && read32be(segs[0].data + 4) == hole1);
        n_segs = 0;
        rx(85, lport, peer_seq, hole2, F_ACK, 65535, (const char *)0, 0);
        CHECK("the partial acknowledgement sends the second hole again at once",
              n_segs == 1 && read32be(segs[0].data + 4) == hole2);
        CHECK("in the same recovery",
              conn->recovering == TCP_RECOVER_FAST && conn->snd_una == hole2);
        rx(85, lport, peer_seq, sent_end, F_ACK, 65535, (const char *)0, 0);
        CHECK("and the acknowledgement of everything ends it",
              conn->recovering == 0 && conn->snd_una == sent_end && conn->retransmits == 2);
    }

    {
        struct socket sock;
        struct tcb *conn;
        uint32_t peer_seq = 14000, lost_from, lost_to;
        uint16_t lport;
        static uint8_t bytes[8760];
        unsigned ticks = 0;

        reset_all();
        conn = open_conn(&sock, 86, &peer_seq, &lport);
        grow_window(&sock, conn, 86, lport, peer_seq, 12 * TCP_MSS);
        CHECK("a burst of six segments is taken",
              tcp_send(&sock, bytes, 8760, TCP_SEND_PLAIN) == 8760 && n_segs == 6);
        lost_from = conn->snd_una;
        lost_to = conn->snd_nxt;
        n_segs = 0;
        tcp_close(&sock);
        CHECK("the close sends the FIN behind the burst",
              n_segs == 1 && (last_flags() & F_FIN) != 0 && conn->state == TCP_FIN_WAIT_1);
        n_segs = 0;
        while (n_segs == 0 && ticks < 2 * TCP_RTO_MAX) {
            kernel_ticks++;
            svc_timers_pass();
            ticks++;
        }
        CHECK("the timeout sends the oldest segment again, not the FIN",
              n_segs == 1 && read32be(segs[0].data + 4) == lost_from &&
                  (last_flags() & F_FIN) == 0);
        n_segs = 0;
        ip_tx_refuse = 1;
        rx(86, lport, peer_seq, lost_from + TCP_MSS, F_ACK, 65535, (const char *)0, 0);
        CHECK("its acknowledgement in FIN_WAIT_1 sends the next, which the driver refuses",
              n_segs == 0 && conn->tx_refused == 1 && conn->recovering == TCP_RECOVER_RTO);
        n_segs = 0;
        kernel_ticks++;
        svc_timers_pass();
        CHECK("and the tick sends the two the grown window allows",
              n_segs == 2 && read32be(segs[0].data + 4) == lost_from + TCP_MSS &&
                  read32be(segs[1].data + 4) == lost_from + 2 * TCP_MSS);
        n_segs = 0;
        rx(86, lport, peer_seq, lost_from + 3 * TCP_MSS, F_ACK, 65535, (const char *)0, 0);
        CHECK("their acknowledgement sends the three left, the window grown again",
              n_segs == 3 && read32be(segs[0].data + 4) == lost_from + 3 * TCP_MSS &&
                  read32be(segs[2].data + 4) == lost_from + 5 * TCP_MSS);
        rx(86, lport, peer_seq, lost_to, F_ACK, 65535, (const char *)0, 0);
        CHECK("the burst acknowledged ends the recovery, every segment sent again once",
              conn->recovering == 0 && conn->snd_una == lost_to && conn->retransmits == 6);
    }

    {
        struct socket sock;
        struct tcb *conn;
        uint32_t peer_seq = 16000, lost_from, lost_to;
        uint16_t lport;
        static uint8_t bytes[8760];
        unsigned ticks = 0;

        reset_all();
        conn = open_conn(&sock, 88, &peer_seq, &lport);
        grow_window(&sock, conn, 88, lport, peer_seq, 12 * TCP_MSS);
        CHECK("a burst of six segments is taken",
              tcp_send(&sock, bytes, 8760, TCP_SEND_PLAIN) == 8760 && n_segs == 6);
        lost_from = conn->snd_una;
        lost_to = conn->snd_nxt;
        n_segs = 0;
        while (n_segs == 0 && ticks < 2 * TCP_RTO_MAX) {
            kernel_ticks++;
            svc_timers_pass();
            ticks++;
        }
        CHECK("the timeout sends the oldest segment again", n_segs == 1);
        n_segs = 0;
        rx(88, lport, peer_seq, lost_from + TCP_MSS, F_ACK, 0, (const char *)0, 0);
        CHECK("its acknowledgement with a zero window sends nothing more",
              n_segs == 0 && conn->recovering == TCP_RECOVER_RTO);
        CHECK("and starts the probe timer", conn->zwp_due != 0);
        while (n_segs == 0 && ticks < 4 * TCP_RTO_MAX) {
            kernel_ticks++;
            svc_timers_pass();
            ticks++;
        }
        CHECK("the timeout probes with the oldest segment unacknowledged",
              n_segs == 1 && segs[0].len == TCP_HDR_SIZE + TCP_MSS &&
                  read32be(segs[0].data + 4) == lost_from + TCP_MSS);
        n_segs = 0;
        rx(88, lport, peer_seq, lost_from + 2 * TCP_MSS, F_ACK, 65535, (const char *)0, 0);
        CHECK("its acknowledgement with the window open resumes the recovery",
              n_segs >= 1 && conn->recovering == TCP_RECOVER_RTO &&
                  read32be(segs[0].data + 4) == lost_from + 2 * TCP_MSS);
        rx(88, lport, peer_seq, lost_from + 2 * TCP_MSS, F_RST, 0, (const char *)0, 0);
        CHECK("a reset ends the connection and its recovery",
              conn->state == TCP_CLOSED && conn->recovering == 0);
        n_segs = 0;
        kernel_ticks++;
        svc_timers_pass();
        kernel_ticks++;
        svc_timers_pass();
        CHECK("and the tick sends nothing for it", n_segs == 0);
        (void)lost_to;
    }

    {
        struct socket sock;
        struct tcb *conn;
        uint32_t peer_seq = 17000, hole, sent_end;
        uint16_t lport;
        static uint8_t bytes[14600];

        reset_all();
        conn = open_conn(&sock, 89, &peer_seq, &lport);
        grow_window(&sock, conn, 89, lport, peer_seq, 12 * TCP_MSS);
        CHECK("a burst of ten segments is taken",
              tcp_send(&sock, bytes, 14600, TCP_SEND_PLAIN) == 14600 && n_segs == 10);
        hole = read32be(segs[1].data + 4);
        sent_end = conn->snd_nxt;
        rx(89, lport, peer_seq, hole, F_ACK, 65535, (const char *)0, 0);
        CHECK("the mark follows the acknowledgement", conn->recover == hole - 1);
        n_segs = 0;
        ip_tx_refuse = 1;
        rx(89, lport, peer_seq, hole, F_ACK, 65535, (const char *)0, 0);
        rx(89, lport, peer_seq, hole, F_ACK, 65535, (const char *)0, 0);
        rx(89, lport, peer_seq, hole, F_ACK, 65535, (const char *)0, 0);
        CHECK("the third duplicate's resend is refused and owed",
              n_segs == 0 && conn->fast_pending == 1 && conn->recovering == TCP_RECOVER_FAST);
        kernel_ticks++;
        svc_timers_pass();
        CHECK("the tick sends the hole",
              n_segs == 1 && read32be(segs[0].data + 4) == hole && conn->fast_pending == 0);
        rx(89, lport, peer_seq, sent_end, F_ACK, 65535, (const char *)0, 0);
        CHECK("and the acknowledgement of everything ends the recovery",
              conn->recovering == 0 && conn->snd_una == sent_end);
    }

    {
        struct socket sock;
        struct tcb *conn;
        uint32_t peer_seq = 18000, lost_from, lost_to;
        uint16_t lport;
        static uint8_t bytes[8760];
        unsigned ticks = 0;

        reset_all();
        conn = open_conn(&sock, 90, &peer_seq, &lport);
        grow_window(&sock, conn, 90, lport, peer_seq, 12 * TCP_MSS);
        CHECK("a burst of six segments is taken",
              tcp_send(&sock, bytes, 8760, TCP_SEND_PLAIN) == 8760 && n_segs == 6);
        lost_from = conn->snd_una;
        lost_to = conn->snd_nxt;
        rx(90, lport, peer_seq, lost_from, (uint8_t)(F_ACK | F_FIN), 65535, (const char *)0, 0);
        CHECK("the peer's FIN puts the connection in CLOSE_WAIT", conn->state == TCP_CLOSE_WAIT);
        peer_seq++;
        n_segs = 0;
        while (n_segs == 0 && ticks < 2 * TCP_RTO_MAX) {
            kernel_ticks++;
            svc_timers_pass();
            ticks++;
        }
        CHECK("the timeout sends the oldest segment again", n_segs == 1);
        n_segs = 0;
        rx(90, lport, peer_seq, lost_from + TCP_MSS, F_ACK, 65535, (const char *)0, 0);
        CHECK("its acknowledgement in CLOSE_WAIT sends two, the window grown",
              n_segs == 2 && conn->cwnd == 2 * TCP_MSS);
        rx(90, lport, peer_seq, lost_to, F_ACK, 65535, (const char *)0, 0);
        CHECK("and the burst acknowledged ends the recovery",
              conn->recovering == 0 && conn->snd_una == lost_to);
    }

    rtt_sample_rows();
    timestamp_rows();

    {
        struct socket sock;
        struct tcb *conn;
        unsigned tries;

        reset_all();
        sock_clear(&sock);
        CHECK("a second connection can be opened", tcp_connect(&sock, net_addr4(PEER), 81) == 0);
        conn = sock.tcb;
        n_segs = 0;
        {
            unsigned last_at = 0, gaps[8], n_gaps = 0, before = 0;

            for (tries = 0; tries < 400u * TICK_HZ && conn->state != TCP_CLOSED; tries++) {
                kernel_ticks++;
                svc_timers_pass();
                if (n_segs != before) {
                    if (last_at != 0 && n_gaps < 8) {
                        gaps[n_gaps++] = tries - last_at;
                    }
                    last_at = tries;
                    before = n_segs;
                }
            }
            CHECK("the connection was retransmitted more than once", n_gaps >= 2);
            CHECK("and each wait was longer than the one before",
                  n_gaps < 2 || (gaps[1] > gaps[0] && gaps[n_gaps - 1] > gaps[0]));
        }
        CHECK("and given up on", conn->state == TCP_CLOSED);
        CHECK("with each SYN sent again counted", conn->retransmits >= 2);
        CHECK("and the socket was told once that the attempt failed",
              cb_error == 1 && cb_connected == 0 && cb_fin == 0 && cb_closed == 0);
        CHECK("with the error a caller reads back", conn->so_error != 0);
    }

    if (fails == 0) {
        printf("tcp_hosttest: PASS\n");
    }
    return fails > 255 ? 255 : fails;
}
