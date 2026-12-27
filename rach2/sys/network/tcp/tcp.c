/*
 * tcp.c: TCP, as tcp.h describes it: the control blocks, the state machine,
 * and the segments sent and received.
 *
 * A passive open: `tcp_listen` makes a LISTEN block; a SYN to it makes a
 * block and a socket for the connection and is answered with a SYN-ACK; the
 * ACK completes the handshake and queues the socket for `accept`. An active
 * open: `tcp_connect` sends a SYN and enters SYN_SENT, and the SYN-ACK
 * completes the handshake.
 *
 * Reliability: RFC 6298's round-trip estimate and timeout, with Karn's
 * algorithm; after a timeout, go-back-N retransmission paced by the congestion
 * window; fast retransmit from the third duplicate acknowledgement, with
 * recovery by the peer's SACK ranges when it reports them (RFC 6675) and
 * NewReno's when it does not (RFC 5681, RFC 6582); RFC 5681's slow start and
 * congestion avoidance; zero-window probes; path MTU black-hole detection
 * (RFC 4821); and TIME_WAIT. A SYN, SYN-ACK or FIN is sent again too, and a
 * connection that runs out of retransmissions, or whose keepalive probes go
 * unanswered, is closed with ETIMEDOUT, so that a blocked `connect`, `send` or
 * `recv` returns an error. Short segments wait under Nagle's algorithm and
 * TCP_CORK (`tcp_nagle_holds`).
 *
 * A segment received has its checksum, over the pseudo-header and the
 * segment, checked. A reset closes a connection only at the next expected
 * sequence number, and one elsewhere in the receive window is answered with
 * an acknowledgement (RFC 5961). An initial sequence number is a clock plus
 * a keyed hash of the connection's addresses and ports (RFC 6528).
 */

#include "../../klog.h"
#include "../../lib/lockdep.h"
#include "../../lib/kerrno.h"
#include "tcp.h"
#include "tcpjoin.h"
#include "rcvwnd.h"
#include "../socket/socket.h"
#include "../socket/sockfilter.h"
#include "../ip/ip.h"
#include "../ip6/ip6.h"
#include "../ip6/nd6.h"
#include "../core/byteorder.h"
#include "../net.h"
#include "../net_hook.h"
#include "../netconf.h"
#include "../driver/netdev.h"
#include "../../svctimer.h"
#include "../../serial.h"
#include "../../lib/holds.h"
#include "../../lib/kstring.h"
#include "../../lib/kerrno.h"
#include "../../lib/krandom.h"
#include "../../mm/kheap.h"
#include "../../mm/pressure.h"
#include "../../mm/paging.h"
#include "../../mm/usercopy.h"
#include "../../panic.h"
#include "../../proc/percpu.h"
#include "../../proc/refusal.h"
#include "../../fs/fowner.h"
#include "../../timer.h"

/*
 * The control blocks, listeners included, each allocated from the heap by
 * `listen`, by an active open, or for an incoming SYN on the interrupt side,
 * and freed when it is done; its rings are allocations of their own. The
 * list holds the other blocks first, and then, from `tw_first` to
 * `tcb_last`, the detached blocks in TIME_WAIT, `tw_count` of them, in the
 * order their TIME_WAIT ends. A burst of short connections leaves thousands
 * there for TCP_2MSL_TICKS, and the listener's search stops at `tw_first`,
 * so that it passes over none.
 *
 * `tcp_table_lock` guards this list and every table below it: the timer's
 * order, the owed blocks, the table of connections, the ports and the batch;
 * and the members of a block that place it there. It is held for a search or a
 * change and nothing else, after the lock of a socket when both are held.
 * What a block says of its connection is its socket's (`struct tcb`), so
 * whoever finds a block takes a hold on it (`tcb_hold`) before the lock goes.
 * The table of connections has locks of its own besides, for the segments
 * (`tcp_hash_locks`).
 */
static struct spinlock tcp_table_lock = SPINLOCK_INIT_NAMED("tcp_table");
static struct tcb *tcbs, *tcb_last, *tw_first;
static uint32_t tw_count;

static void tcp_timers_run(void);

/* The timer of every connection. It runs at the first deadline any of them
 * waits for and at the first TIME_WAIT's end, so with nothing to wait for it
 * is off. Linux gives each socket timers of its own, each of which holds the
 * socket until it has run; one timer over the blocks in the order of their
 * deadlines holds a block only while it serves it. `tcp_timer_tick` is the
 * tick count it is started for, 0 for none, and `tcp_timer_runs` is set while
 * its work runs, which starts it once at its end (`tcp_timer_by`). */
static struct svc_timer tcp_timer = NET_TIMER_BESIDE_INIT(tcp_timers_run);
static uint64_t tcp_timer_tick;
static int tcp_timer_runs;

/* The blocks that wait for a deadline, in the order of `timer_due`, those of
 * one tick in the order they asked, and the first of them. */
static struct rb_root tcp_waits;
static struct tcb *tcp_first_wait;

/* The blocks with bytes the driver refused, or the send history had no room
 * for, `tcp_owed_count` of them, in the order of the refusals: each tick
 * sends for the first TCP_TICK_PUMPS, and one refused again goes to the end,
 * so that none waits behind the others for ever. */
static struct tcb *tcp_owed_first, *tcp_owed_last;
static uint32_t tcp_owed_count;

/* The most blocks the TIME_WAIT run holds, as Linux's tcp_max_tw_buckets:
 * half the buckets of its table of connections, a power of two near one for
 * each 128 KiB of memory; 0 until `tcp_tw_max` first computes it. */
static uint32_t tw_max;

/* The table of connections `tcp_find` reads: every block but a listener,
 * chained by `hash_next` in the bucket of its local port and remote address
 * and port (`tcp_hash_index`), as Linux's established hash. Whoever changes a
 * bucket has both `tcp_table_lock` and the bucket's lock, so that whoever reads
 * it needs either: a segment takes the bucket's, which it shares with none but
 * the segments of the TCP_HASH_SIZE / TCP_HASH_LOCKS buckets that have one
 * lock, as Linux's ehash_locks. */
#define TCP_HASH_SIZE  4096
#define TCP_HASH_LOCKS 256
static struct tcb *tcp_hash[TCP_HASH_SIZE];
static union {
    struct spinlock lock;
    char pad[64];
} tcp_hash_locks[TCP_HASH_LOCKS] __attribute__((aligned(64)));
#define TCP_BUCKET_LOCK(i) (&tcp_hash_locks[(i) & (TCP_HASH_LOCKS - 1)].lock)

/* The ports in use, indexed by port, as Linux's table of bound ports: the
 * blocks and bound stream sockets that hold a port no other connection may
 * share (`port_fixed`), and the connections whose port `tcp_connect` chose,
 * which one to another peer may share (`port_auto`). Every port is
 * counted, since a write of ip_local_port_range may move the ephemeral
 * range over ports bound before it. */
static uint32_t port_fixed[65536];
static uint32_t port_auto[65536];

/* Where the next connection to a destination begins its search for a port,
 * by a keyed hash of the destination, as Linux's table_perturb (RFC 6056,
 * algorithm 4), and the searches of `tcp_free_port` begun, which key
 * where each starts. */
#define TCP_PERTURB_SIZE 256
static uint32_t port_perturb[TCP_PERTURB_SIZE];
static uint32_t bind_searches;

int tcp_keepalive_time = TCP_KEEPIDLE_DEFAULT;
int tcp_keepalive_intvl = TCP_KEEPINTVL_DEFAULT;
int tcp_keepalive_probes = TCP_KEEPCNT_DEFAULT;
int tcp_retries2 = TCP_RETRIES2_DEFAULT;
int tcp_mtu_probing = TCP_MTU_PROBING_DEFAULT;
int tcp_abort_on_overflow;
int tcp_timestamps = 1;
int tcp_delack = 1;
int tcp_ack_batch = 1;

/* Linux's TCP_DELACK_MIN, HZ / 25, 40 ms: the longest an acknowledgement
 * is held, and the time within which data sent after data received counts
 * as an answer (`pingpong`). */
#define TCP_DELACK_TICKS  (TICK_HZ / 25u)
/* Linux's TCP_MIN_MSS: a segment shorter than this, header included less
 * 20, ends a write of the peer's even without PSH (tcp_measure_rcv_mss). */
#define TCP_DELACK_TINY   88u
/* Linux's TCP_MAX_QUICKACKS: the most acknowledgements a grant sends at
 * once (`tcp_delack_quick`). */
#define TCP_DELACK_QUICK  16u
/* The most data one batched acknowledgement covers, as Linux's GRO merges
 * at most 64 KiB into the one segment TCP acknowledges. */
#define TCP_BATCH_ACK_MAX 65536u

/* The batches open (`tcp_batch_begin`), and the blocks that owe an
 * acknowledgement at the outermost one's end. */
static int tcp_batch_depth;
static struct tcb *tcp_batch_list;

static void tcp_delack_quick(struct tcb *tcb);
static void tcp_enter_quickack(struct tcb *tcb);

/** Whether the handshake of `tcb`, which its own side began, is under way. */
static int tcp_opening(const struct tcb *tcb)
{
    return tcb->state == TCP_SYN_SENT || (tcb->state == TCP_SYN_RCVD && !tcb->passive);
}

/** Stop all that `tcb`, which a reset, a give-up or the last
 * acknowledgement closed, waits for: the retransmission and its flags, the
 * probe, the data a cork holds, and the acknowledgement held or refused. */
static void tcp_quiet(struct tcb *tcb)
{
    tcb->retx_flags = 0;
    tcb->rto_due = 0;
    tcb->zwp_due = 0;
    tcb->cork_due = 0;
    tcb->delack_due = 0;
    tcb->ack_pushed = 0;
    tcb->ack_owed = 0;
}

/* The largest segment sent or taken in: a header with one word of options and
 * TCP_MSS bytes of data, one with timestamps and as many bytes less, or a
 * header alone with more options. */
#define TCP_SEG_MAX (TCP_HDR_SIZE + 4 + TCP_MSS)

/* The segment being sent, a buffer for each processor. */
static uint8_t tcp_tx_bufs[NR_CPUS][TCP_SEG_MAX];
#define tcp_tx_buf (tcp_tx_bufs[arch_cpu_id()])

/* The option kinds a SYN's options are read for (RFC 9293). */
#define TCP_OPT_END     0
#define TCP_OPT_NOP     1
#define TCP_OPT_MSS     2
#define TCP_OPT_WS      3
#define TCP_OPT_SACK_OK 4
#define TCP_OPT_SACK    5
#define TCP_OPT_TS      8

static uint16_t tcp_checksum(net_addr_t src_ip, net_addr_t dst_ip, const uint8_t *seg,
                             uint16_t seg_len);
static int tcp_emit_flags(struct tcb *tcb, uint8_t flags, uint32_t seq);
static void tcp_send_flags(struct tcb *tcb, uint8_t flags);
static int tcp_output(struct tcb *tcb);
static int tcp_resend(struct tcb *tcb, uint32_t seq, uint32_t most);
static int tcp_recover_send(struct tcb *tcb);
static int tcp_rack_detect(struct tcb *tcb, int timer);
static void tcp_ack_grow(struct tcb *tcb, uint32_t acked);
static void tcp_pump(struct tcb *tcb);
static void tcp_giveup(struct tcb *tcb);
static void tcp_close_error(struct tcb *tcb, uint32_t error);
static struct tcb *tcp_find(net_addr_t local_ip, uint16_t local_port, net_addr_t remote_ip,
                            uint16_t remote_port);
static void tcp_free_half_opens(const struct socket *listener);
static void tcp_reset(struct tcb *tcb);
static int tcp_oow_limited(struct tcb *tcb, uint32_t *skipped);
static void tcp_batch_ack(struct tcb *t);
static void tcp_put_off(struct tcb *tcb, unsigned int work);

/* The work on one block that comes from elsewhere than its segments and its
 * calls: what is due for it (`tcp_serve`), a send of what an earlier tick could
 * not send (`tcp_tick_pump`), the acknowledgement a batch held
 * (`tcp_batch_ack`), and a router's report (`tcp_take_mtu`). */
#define TCP_WORK_SERVE 1u
#define TCP_WORK_PUMP  2u
#define TCP_WORK_BATCH 4u
#define TCP_WORK_MTU   8u

/* The key the initial sequence numbers are hashed under, and whether it has
 * been drawn; `tcp_isn_key` draws it. */
static uint32_t isn_key[4];
static int isn_keyed;

/* RFC 6528's timer counts 4-microsecond units, 250000 a second. */
#define TCP_ISN_HZ 250000u

/* The low word of the tick count, which TCP's 32-bit stamps and deadlines
 * are differences against, each shorter than the word's cycle. */
#define TCP_NOW() ((uint32_t)kernel_ticks)

/** Keep the record of `tcb`, which the caller found in a table under the
 * table's lock or holds already, until `tcb_put`. */
static void tcb_hold(struct tcb *tcb)
{
    holds_get(&tcb->holds);
}

/** Let go of `tcb`. The last hold frees the record and the block's hold on
 * its socket's record; `tcb_free` has taken the block out of the tables by
 * then. Any context, with the lock of the block's socket held only by one who
 * holds the socket's record too, since the lock may go with it. */
static void tcb_put(struct tcb *tcb)
{
    struct socket *sk = tcb->sk;

    if (holds_put(&tcb->holds)) {
        kfree(tcb);
        if (sk) {
            socket_put(sk);
        }
    }
}

/**
 * Have `tcp_timer` run once the low half of the tick count is `due`, the next
 * tick at the earliest, unless it runs sooner already, as `svc_timer_by` does
 * for the timers whose times one lock guards. Nothing in a panic, which
 * runs no timer. The caller holds `tcp_table_lock`.
 */
static void tcp_timer_by(uint32_t due)
{
    uint64_t now = tick_count();
    int32_t left = (int32_t)(due - (uint32_t)now);
    uint64_t tick = now + (left > 0 ? (uint32_t)left : 1u);

    if ((tcp_timer_tick != 0 && tcp_timer_tick <= tick) || k_panicking()) {
        return;
    }
    tcp_timer_tick = tick;
    if (!tcp_timer_runs) {
        svc_timer_at(&tcp_timer, timer_tick_at(tick));
    }
}

/** Take `tcb` out of the blocks that wait for a deadline, if it is there. The
 * caller holds `tcp_table_lock`. */
static void tcp_unwait(struct tcb *tcb)
{
    struct rb_node *next;

    if (!tcb->timed) {
        return;
    }
    if (tcp_first_wait == tcb) {
        next = rb_next(&tcb->timer_node);
        tcp_first_wait = next ? rb_entry(next, struct tcb, timer_node) : NULL;
    }
    rb_erase(&tcb->timer_node, &tcp_waits);
    tcb->timed = 0;
}

/** `tcp_by` for a caller that holds `tcp_table_lock`. */
static void tcp_by_locked(struct tcb *tcb, uint32_t due)
{
    struct rb_node **link = &tcp_waits.rb_node, *parent = NULL;
    int first = 1;

    if ((int32_t)(due - TCP_NOW()) < 1) {
        due = TCP_NOW() + 1;
    }
    if (!tcb->in_use || (tcb->timed && (int32_t)(due - tcb->timer_due) >= 0)) {
        return;
    }
    tcp_unwait(tcb);
    while (*link) {
        parent = *link;
        if ((int32_t)(due - rb_entry(parent, struct tcb, timer_node)->timer_due) < 0) {
            link = &parent->rb_left;
        } else {
            link = &parent->rb_right;
            first = 0;
        }
    }
    rb_link_node(&tcb->timer_node, parent, link);
    rb_insert_color(&tcb->timer_node, &tcp_waits);
    tcb->timer_due = due;
    tcb->timed = 1;
    if (first) {
        tcp_first_wait = tcb;
        tcp_timer_by(due);
    }
}

/**
 * Have the timer look at `tcb` once the tick count is `due`, the next tick at
 * the earliest, unless it looks sooner already, as Linux's timer_reduce. A
 * deadline that is put off or cleared leaves the look where it was: it finds
 * nothing due and waits for what is left (`tcp_next`), so that a stream of
 * acknowledgements moves no timer, and takes no lock of the tables: the timer
 * takes a block out before it serves it, and then asks for what is left, so a
 * caller that has the block's socket and reads a sooner look here has it. The
 * caller has the socket, or holds the only pointer to a new block.
 */
static void tcp_by(struct tcb *tcb, uint32_t due)
{
    uint32_t flags;

    if (tcb->timed && (int32_t)(due - tcb->timer_due) >= 0 && (int32_t)(due - TCP_NOW()) >= 1) {
        return;
    }
    flags = spin_lock_irqsave(&tcp_table_lock);
    tcp_by_locked(tcb, due);
    spin_unlock_irqrestore(&tcp_table_lock, flags);
}

/**
 * The deadline `ticks` from now of a timer of `tcb`, as Linux's timers keep
 * `jiffies + when`, at which the timer looks at it (`tcp_by`): whoever sets a
 * deadline so starts its timer too. It is never 0, which means off; one that
 * falls on tick 0 is kept as tick 1.
 */
static uint32_t tcp_due(struct tcb *tcb, uint32_t ticks)
{
    uint32_t due = TCP_NOW() + ticks;

    if (due == 0) {
        due = 1;
    }
    tcp_by(tcb, due);
    return due;
}

/** The stamp of an event at this tick, the tick after it and never 0, which
 * means none. */
static uint32_t tcp_stamp(void)
{
    uint32_t stamp = TCP_NOW() + 1u;

    return stamp != 0 ? stamp : 1u;
}

/** Take `tcb` out of the blocks whose bytes wait for the next ticks, if it
 * is there. The caller holds `tcp_table_lock`. */
static void tcp_unowe(struct tcb *tcb)
{
    if (!tcb->owed) {
        return;
    }
    if (tcb->owed_prev) {
        tcb->owed_prev->owed_next = tcb->owed_next;
    } else {
        tcp_owed_first = tcb->owed_next;
    }
    if (tcb->owed_next) {
        tcb->owed_next->owed_prev = tcb->owed_prev;
    } else {
        tcp_owed_last = tcb->owed_prev;
    }
    tcb->owed_next = tcb->owed_prev = NULL;
    tcb->owed = 0;
    tcp_owed_count--;
}

/** Have the next ticks send what `tcb` could not send now, since the driver
 * refused a segment or the send history had no room: nothing the peer sends
 * may bring it about. The caller has the block's socket. */
static void tcp_owe(struct tcb *tcb)
{
    uint32_t flags = spin_lock_irqsave(&tcp_table_lock);

    if (!tcb->owed && tcb->in_use) {
        tcb->owed = 1;
        tcb->owed_prev = tcp_owed_last;
        if (tcp_owed_last) {
            tcp_owed_last->owed_next = tcb;
        } else {
            tcp_owed_first = tcb;
        }
        tcp_owed_last = tcb;
        tcp_owed_count++;
    }
    tcp_timer_by(TCP_NOW() + 1);
    spin_unlock_irqrestore(&tcp_table_lock, flags);
}

/** Whether the deadline `due` of a running timer has come. */
static int tcp_expired(uint32_t due)
{
    return (int32_t)(TCP_NOW() - due) >= 0;
}

/** The ticks left until the deadline `due` of a running timer, at least 1,
 * or 0 when `due` is 0 and the timer is off. */
static uint32_t tcp_left(uint32_t due)
{
    int32_t left = (int32_t)(due - TCP_NOW());

    return due == 0 ? 0u : left > 0 ? (uint32_t)left : 1u;
}

#define TCP_U64(hi, lo)  (((uint64_t)(hi) << 32) | (uint64_t)(lo))
#define TCP_ROTL64(x, b) (((x) << (b)) | ((x) >> (64 - (b))))

/* One SipHash round over its four state words. */
#define TCP_SIPROUND(v0, v1, v2, v3) \
    do {                             \
        (v0) += (v1);                \
        (v1) = TCP_ROTL64((v1), 13); \
        (v1) ^= (v0);                \
        (v0) = TCP_ROTL64((v0), 32); \
        (v2) += (v3);                \
        (v3) = TCP_ROTL64((v3), 16); \
        (v3) ^= (v2);                \
        (v0) += (v3);                \
        (v3) = TCP_ROTL64((v3), 21); \
        (v3) ^= (v0);                \
        (v2) += (v1);                \
        (v1) = TCP_ROTL64((v1), 17); \
        (v1) ^= (v2);                \
        (v2) = TCP_ROTL64((v2), 32); \
    } while (0)

/**
 * Draw the key for the initial sequence numbers from `krandom`, once.
 *
 * Called by `tcp_listen` and `tcp_connect`: a passive open, which chooses
 * its number in an interrupt, needs a listener, so the key is drawn before
 * its SYN can arrive. The caller holds `tcp_table_lock`.
 */
static void tcp_isn_key(void)
{
    int i;

    if (isn_keyed) {
        return;
    }
    for (i = 0; i < 4; i++) {
        isn_key[i] = krandom_u32();
    }
    isn_keyed = 1;
}

/**
 * SipHash-2-4 under `isn_key` of the local and remote addresses and ports,
 * `local`'s family deciding the form; IPv6 includes both scopes. Returns the
 * low 32 bits.
 */
static uint32_t tcp_tuple_hash(const net_addr_t *local, const net_addr_t *remote,
                               uint16_t local_port, uint16_t remote_port)
{
    uint64_t k0 = TCP_U64(isn_key[1], isn_key[0]);
    uint64_t k1 = TCP_U64(isn_key[3], isn_key[2]);
    uint64_t v0 = k0 ^ TCP_U64(0x736f6d65u, 0x70736575u);
    uint64_t v1 = k1 ^ TCP_U64(0x646f7261u, 0x6e646f6du);
    uint64_t v2 = k0 ^ TCP_U64(0x6c796765u, 0x6e657261u);
    uint64_t v3 = k1 ^ TCP_U64(0x74656462u, 0x79746573u);
    uint64_t m = TCP_U64(remote->v4, local->v4);
    uint64_t last = TCP_U64(12u << 24, ((uint32_t)remote_port << 16) | local_port);
    int i;

    if (local->family == AF_INET6) {
        uint8_t tuple[40];
        k_memcpy(tuple, local->v6, 16);
        k_memcpy(tuple + 16, remote->v6, 16);
        write32be(tuple + 32, local->scope);
        write32be(tuple + 36, remote->scope);
        for (i = 0; i < 40; i += 8) {
            m = TCP_U64(read32be(tuple + i), read32be(tuple + i + 4));
            v3 ^= m;
            TCP_SIPROUND(v0, v1, v2, v3);
            TCP_SIPROUND(v0, v1, v2, v3);
            v0 ^= m;
        }
        m = TCP_U64(44u << 24, ((uint32_t)remote_port << 16) | local_port);
        last = m;
    }

    if (local->family != AF_INET6) {
        v3 ^= m;
        TCP_SIPROUND(v0, v1, v2, v3);
        TCP_SIPROUND(v0, v1, v2, v3);
        v0 ^= m;
    }
    v3 ^= last;
    TCP_SIPROUND(v0, v1, v2, v3);
    TCP_SIPROUND(v0, v1, v2, v3);
    v0 ^= last;
    v2 ^= 0xffu;
    TCP_SIPROUND(v0, v1, v2, v3);
    TCP_SIPROUND(v0, v1, v2, v3);
    TCP_SIPROUND(v0, v1, v2, v3);
    TCP_SIPROUND(v0, v1, v2, v3);
    return (uint32_t)(v0 ^ v1 ^ v2 ^ v3);
}

/**
 * The initial sequence number for `tcb`, whose addresses and ports are set,
 * in the form RFC 6528 gives: a 4-microsecond timer plus a keyed hash of the
 * connection's two addresses and two ports.
 *
 * The timer is the tick count in 4-microsecond units, so a connection opened
 * again on the same addresses and ports starts above where the last one
 * began. The hash is what a host off the path cannot compute, so that the
 * time and the ports do not give the number away.
 */
static uint32_t tcp_isn(const struct tcb *tcb)
{
    return (uint32_t)tick_div64((uint64_t)TCP_NOW() * TCP_ISN_HZ, TICK_HZ, NULL) +
           tcp_tuple_hash(&tcb->local_ip, &tcb->remote_ip, tcb->local_port, tcb->remote_port);
}

/** The timestamp a segment of `tcb` sent now has: the milliseconds since the
 * boot, read to the tick, and the connection's offset. */
static uint32_t tcp_ts_now(const struct tcb *tcb)
{
    return (uint32_t)tick_msecs(tick_count()) + tcb->ts_offset;
}

/**
 * Begin the timestamps of `tcb`, whose addresses are set and which sends its
 * first SYN next. The offset is a keyed hash of the two addresses and of no
 * port, as Linux's secure_tcp_ts_off, so that a peer cannot tell how long the
 * machine has run and yet sees one clock from it, by which it tells a new
 * connection's SYN from an old one's in its TIME_WAIT.
 */
static void tcp_ts_begin(struct tcb *tcb)
{
    tcb->ts_offset =
        tcp_timestamps == 1 ? tcp_tuple_hash(&tcb->local_ip, &tcb->remote_ip, 0, 0) : 0;
    tcb->ts_syn = tcp_ts_now(tcb);
    tcb->ts_syn_last = tcb->ts_syn;
}

/** The bytes the timestamps take in each segment `tcb` sends. */
static uint32_t tcp_ts_space(const struct tcb *tcb)
{
    return tcb->ts_ok ? TCP_TS_SPACE : 0;
}

/** Write at `opt` the timestamps of a segment of `tcb` with `flags`, behind two
 * NOPs that align them, TCP_TS_SPACE bytes. */
static void tcp_ts_put(struct tcb *tcb, uint8_t flags, uint8_t *opt)
{
    uint32_t now = tcp_ts_now(tcb);

    opt[0] = TCP_OPT_NOP;
    opt[1] = TCP_OPT_NOP;
    opt[2] = TCP_OPT_TS;
    opt[3] = 10;
    write32be(opt + 4, now);
    write32be(opt + 8, tcb->ts_recent);
    if (flags & TCP_SYN) {
        tcb->ts_syn_last = now;
    }
}

/** Take `val` as the peer's last timestamp on `tcb`. */
static void tcp_ts_store(struct tcb *tcb, uint32_t val)
{
    tcb->ts_recent = val;
    tcb->ts_recent_at = tick_count();
}

/** Find the timestamps of `seg` among its options: 1 when it has them, which
 * are then in `ts_val` and `ts_ecr`. */
static int tcp_ts_find(struct tcp_seg *seg)
{
    const uint8_t *data = seg->data;
    uint16_t i = TCP_HDR_SIZE;

    while (i < seg->hdr_len && data[i] != TCP_OPT_END) {
        if (data[i] == TCP_OPT_NOP) {
            i++;
            continue;
        }
        if (i + 1u >= seg->hdr_len || data[i + 1] < 2 || i + data[i + 1] > seg->hdr_len) {
            return 0;
        }
        if (data[i] == TCP_OPT_TS && data[i + 1] == 10) {
            seg->ts_val = read32be(data + i + 2);
            seg->ts_ecr = read32be(data + i + 6);
            return 1;
        }
        i = (uint16_t)(i + data[i + 1]);
    }
    return 0;
}

/**
 * Whether the timestamp of `seg` is more than `slack` milliseconds older than
 * the last taken on `tcb`, so that the segment is one the network kept, whose
 * sequence number may have come round (RFC 7323, section 5.3), as Linux's
 * tcp_paws_check says. None is after TCP_PAWS_WRAP_TICKS without one, nor
 * while the last is 0, which some peers send with their SYN and no clock.
 */
static int tcp_ts_old(const struct tcb *tcb, const struct tcp_seg *seg, int32_t slack)
{
    return seg->has_ts && (int32_t)(tcb->ts_recent - seg->ts_val) > slack && tcb->ts_recent != 0 &&
           tick_count() - tcb->ts_recent_at < TCP_PAWS_WRAP_TICKS;
}

/** Whether `seg` echoes a timestamp that no SYN of `tcb` had, and so answers
 * none of them. An echo of 0 is none. */
static int tcp_ts_stray(const struct tcb *tcb, const struct tcp_seg *seg)
{
    return seg->has_ts && seg->ts_ecr != 0 &&
           seg->ts_ecr - tcb->ts_syn > tcb->ts_syn_last - tcb->ts_syn;
}

/**
 * Keep the timestamp of `seg`, taken on `tcb`, to echo, unless it is older than
 * the last. Only a segment that starts no later than the last acknowledgement
 * sent named gives it (RFC 7323, section 4.3), so that a held acknowledgement
 * echoes the first segment it covers and the peer's round trip counts the hold.
 */
static void tcp_ts_take(struct tcb *tcb, const struct tcp_seg *seg)
{
    if (seg->has_ts && (int32_t)(read32be(seg->data + 4) - tcb->rcv_wup) <= 0 &&
        !tcp_ts_old(tcb, seg, 0)) {
        tcp_ts_store(tcb, seg->ts_val);
    }
}

void tcp_init(void)
{
    int i;

    for (i = 0; i < TCP_HASH_LOCKS; i++) {
        spin_lock_init(&tcp_hash_locks[i].lock, "tcp_hash");
    }
    tcbs = tcb_last = tw_first = NULL;
    tw_count = 0;
    tcp_timer_tick = 0;
    tcp_waits.rb_node = NULL;
    tcp_first_wait = NULL;
    tcp_owed_first = tcp_owed_last = NULL;
    tcp_owed_count = 0;
    k_memset(tcp_hash, 0, sizeof(tcp_hash));
    k_memset(port_fixed, 0, sizeof(port_fixed));
    k_memset(port_auto, 0, sizeof(port_auto));
    k_memset(port_perturb, 0, sizeof(port_perturb));
    isn_keyed = 0;
}

/**
 * The window `wnd` of `tcb` as a segment can carry it, in whole units of the
 * window scale: the next unit up, as Linux's __tcp_select_window rounds, so
 * that a small receive buffer does not offer 0, unless the receive ring, which
 * holds `held` bytes, has no places for it.
 */
static uint32_t tcp_window_whole(const struct tcb *tcb, uint32_t wnd, uint32_t held)
{
    uint32_t unit = 1u << tcb->rcv_wscale, up = (wnd + unit - 1u) & ~(unit - 1u);

    return held + up <= tcp_buf_reach(&tcb->recv) ? up : wnd & ~(unit - 1u);
}

/**
 * The window to offer, in bytes: what the receive buffer has free
 * (`tcp_rcv_space`), clamped to what the 16-bit field carries at the
 * connection's scale. An unscaled buffer of 64 KiB is one larger than the
 * field, so a cast alone would offer zero for an empty one.
 *
 * Under `tcp_delack` it is Linux's __tcp_select_window and tcp_select_window
 * besides: while less than half the largest window is free, less than a
 * sixteenth of it or than `rcv_mss` is offered as zero; while the connections
 * hold much memory at most four segments are, as Linux's
 * tcp_adjust_rcv_ssthresh has it; and never less is than what the peer was
 * offered already (`rcv_adv`).
 */
static uint32_t tcp_rcv_window(const struct tcb *tcb)
{
    uint32_t size = tcp_rcv_space(tcb), held = tcb->recv_tail - tcb->recv_head;
    uint32_t free_space = size > held ? size - held : 0;
    uint32_t most = (uint32_t)TCP_WINDOW_SIZE << tcb->rcv_wscale;
    uint32_t wnd = free_space > most ? most : free_space;
    uint32_t clamp = most > size ? size : most, left;

    if (!tcp_delack || !tcb->rcv_adv_set) {
        return wnd;
    }
    if (wnd < clamp / 2u && (wnd < clamp / 16u || wnd < tcb->rcv_mss)) {
        wnd = 0;
    }
    if (tcp_mem_tight() && wnd > 4u * TCP_MSS) {
        wnd = 4u * TCP_MSS;
    }
    wnd = tcp_window_whole(tcb, wnd, held);
    left = tcb->rcv_adv - tcb->rcv_nxt;
    if ((int32_t)left > 0 && wnd < left) {
        wnd = left;
    }
    return wnd;
}

/**
 * The window field of a segment of `flags` about to be sent: the window
 * shifted by the connection's scale, except in a SYN, whose field is never
 * scaled (RFC 7323). The right edge the field offers moves `rcv_adv`
 * forward, never back, and `rcv_wup` to `rcv_nxt`, in a segment that
 * carries an ACK, since only those follow the peer's SYN, which `rcv_nxt`
 * is taken from: the SYN of an active open records nothing, as Linux takes
 * rcv_wup from the peer's SYN.
 *
 * Under `tcp_delack` a segment with ACK and without SYN before TIME_WAIT
 * offers the window selected now (`tcp_rcv_window`), data and probes
 * included, as Linux's tcp_transmit_skb selects it for each, and ends
 * quick mode while less than half the largest window is free, as Linux's
 * __tcp_select_window does. A SYN-ACK offers the stored `rcv_wnd`. In
 * TIME_WAIT, which takes no more data and may have freed its ring, a
 * segment offers the saved
 * `rcv_wnd`, selected on entry or before it, even after a read and when
 * the first acknowledgement of the FIN was refused, as Linux's tw_rcv_wnd
 * keeps it.
 */
static uint16_t tcp_wnd_field(struct tcb *tcb, uint8_t flags)
{
    int syn = (flags & TCP_SYN) != 0;
    uint32_t field, edge, most = (uint32_t)TCP_WINDOW_SIZE << tcb->rcv_wscale;

    if (tcp_delack && !syn && (flags & TCP_ACK) && tcb->state != TCP_TIME_WAIT) {
        uint32_t size = tcp_rcv_space(tcb), held = tcb->recv_tail - tcb->recv_head;

        tcb->rcv_wnd = tcp_rcv_window(tcb);
        if ((size > held ? size - held : 0) < (most > size ? size : most) / 2u) {
            tcb->ack_quick = 0;
        }
    }
    field = syn ? tcb->rcv_wnd : tcb->rcv_wnd >> tcb->rcv_wscale;

    if (field > TCP_WINDOW_SIZE) {
        field = TCP_WINDOW_SIZE;
    }
    edge = tcb->rcv_nxt + (syn ? field : field << tcb->rcv_wscale);
    if ((flags & TCP_ACK) && (!tcb->rcv_adv_set || (int32_t)(edge - tcb->rcv_adv) > 0)) {
        tcb->rcv_adv = edge;
        tcb->rcv_adv_set = 1;
    }
    if (flags & TCP_ACK) {
        tcb->rcv_wup = tcb->rcv_nxt;
    }
    return (uint16_t)field;
}

/**
 * Give a connection of a socket with the options of `s` its rings before its
 * first SYN, a block each, and the window that SYN offers, and the scale of
 * the later ones (`tcp_wscale_for`). Returns 0, or -1 when the heap has no room
 * for the two; `tcb_free` gives back what was had.
 */
static int tcp_ring_alloc(struct tcb *tcb, const struct socket *s)
{
    uint32_t space = TCP_WIN_OF((uint32_t)s->rcvbuf);

    if (tcp_buf_open(&tcb->send, tcp_wmem) != 0 || tcp_buf_open(&tcb->recv, tcp_rmem) != 0) {
        return -1;
    }
    tcb->rcv_wscale = tcp_wscale_for(s);
    tcb->ws_offer = tcb->rcv_wscale != 0;
    tcb->rcv_wnd = space < TCP_WINDOW_SIZE ? space : TCP_WINDOW_SIZE;
    return 0;
}

/** Give a new, zeroed block the starting values of a connection: CLOSED,
 * the first window, threshold, congestion window, segment size and timeout,
 * and the offers of SACK and, with `tcp_timestamps`, of timestamps. */
static void tcb_init(struct tcb *tcb)
{
    tcb->in_use = 1;
    tcb->holds = 1;
    tcb->state = TCP_CLOSED;
    tcb->rcv_wnd = TCP_WINDOW_SIZE;
    tcb->ssthresh = TCP_SSTHRESH_NONE;
    tcb->cwnd = TCP_INIT_CWND;
    tcb->snd_mss = TCP_MSS_DEFAULT;
    tcb->rcv_mss = TCP_MSS_DEFAULT;
    tcb->rto = TCP_RTO_INIT;
    tcb->sack_offer = 1;
    tcb->ts_offer = tcp_timestamps != 0;
    tcb->reordering = TCP_REORDERING;
    tcb->reo_steps = 1;
}

/**
 * `tcp_mtus` in the connection's network namespace and under its mark,
 * `ip_ns` and `ip_mark`, which that sets: the route is the one
 * `tcp_ip_tx`'s segments take.
 */
static uint32_t tcp_route_mtus(const struct tcb *tcb, uint32_t *link)
{
    uint32_t dst = tcb->remote_ip.v4;
    struct netdev_rt row;
    uint8_t via6[16];
    struct netdev *nd;

    if (tcb->remote_ip.family == AF_INET6) {
        nd = ip6_route_find(tcb->remote_ip.v6,
                            tcb->ifindex ? tcb->ifindex : (int)tcb->remote_ip.scope, via6);
        if (!nd) {
            *link = IP6_MTU_MIN;
            return IP6_MTU_MIN;
        }
        *link = nd->loopback ? (uint32_t)NETDEV_LOOPBACK_MTU : nd6_link_mtu(nd);
        return ip6_path_mtu(nd, tcb->remote_ip.v6);
    }
    if (IP_IS_LOOPBACK(dst) || netdev_owns(dst)) {
        *link = NETDEV_LOOPBACK_MTU;
        return NETDEV_LOOPBACK_MTU;
    }
    nd = netdev_route_lookup_mark(dst, tcb->ifindex, ip_mark, &row);
    if (!nd) {
        *link = NETDEV_ETH_MTU_MAX;
        return NETDEV_ETH_MTU_MAX;
    }
    *link = nd->mtu;
    return ip_path_mtu(nd, dst);
}

/**
 * The MTUs of the path `tcb` takes, IP header included: the path's, which a
 * fragmentation-needed report or a Packet Too Big may have lowered below
 * the interface's (`ip_path_mtu`, `ip6_path_mtu`), and in `*link` the
 * interface's, for IPv6 the link's (`nd6_link_mtu`). A datagram to this
 * machine goes round the loopback backlog, whose MTU is `lo`'s. With no route
 * an IPv6 path counts as the least MTU, which keeps a retransmission small
 * enough for any path, and an IPv4 path as a card's largest, 1500.
 */
static uint32_t tcp_mtus(const struct tcb *tcb, uint32_t *link)
{
    uint32_t flags = net_enter(), mtu;
    const struct netns *was = ip_ns;
    uint32_t was_mark = ip_mark;

    ip_ns = tcb->ns;
    ip_mark = tcb->mark;
    mtu = tcp_route_mtus(tcb, link);
    ip_ns = was;
    ip_mark = was_mark;
    net_unlock(flags);
    return mtu;
}

/** The segment size an MTU of `mtu` bytes leaves room for on `tcb`'s
 * family, past 40 bytes of IPv4 and TCP headers or 60 of IPv6 and TCP: at
 * most TCP_MSS, which this file's buffers hold, and at least TCP_MSS_MIN. */
static uint16_t tcp_mtu_to_mss(const struct tcb *tcb, uint32_t mtu)
{
    uint32_t hdrs = (tcb->remote_ip.family == AF_INET6 ? IP6_HDR_SIZE : IP_HDR_SIZE) + TCP_HDR_SIZE;

    if (mtu > (uint32_t)TCP_MSS + hdrs) {
        return TCP_MSS;
    }
    if (mtu < (uint32_t)TCP_MSS_MIN + hdrs) {
        return TCP_MSS_MIN;
    }
    return (uint16_t)(mtu - hdrs);
}

/** The most data `tcb` may put in a segment on its path now, as `tcp_mtus`
 * gives the path's MTU, beside the timestamps. */
static uint16_t tcp_payload_limit(const struct tcb *tcb)
{
    uint32_t link;

    return (uint16_t)(tcp_mtu_to_mss(tcb, tcp_mtus(tcb, &link)) - tcp_ts_space(tcb));
}

/** The MSS a SYN of `tcb` offers: the interface's MTU less the headers, as
 * Linux offers it, whatever a report has lowered the path to, since the
 * offer says what this end of the path receives. It counts no options, for
 * which the sender of a segment leaves room (RFC 6691). */
static uint16_t tcp_offer_mss(const struct tcb *tcb)
{
    uint32_t link;

    tcp_mtus(tcb, &link);
    return tcp_mtu_to_mss(tcb, link);
}

/** The least segment size black-hole detection lowers a connection's to:
 * TCP_MSS_DEFAULT on IPv4, TCP_MSS_FLOOR6, IPv6's least MTU less its
 * headers, on IPv6, less the timestamps. */
static uint16_t tcp_mss_floor(const struct tcb *tcb)
{
    return (uint16_t)((tcb->remote_ip.family == AF_INET6 ? TCP_MSS_FLOOR6 : TCP_MSS_DEFAULT) -
                      tcp_ts_space(tcb));
}

/** Keep the segment size and the bounds of the search for a larger one
 * within what the path carries now (`tcp_payload_limit`). */
static void tcp_mss_clamp(struct tcb *tcb)
{
    uint16_t most = tcp_payload_limit(tcb);

    if (tcb->snd_mss > most)
        tcb->snd_mss = most;
    if (tcb->mss_max > most)
        tcb->mss_max = most;
    if (tcb->mss_hi > most)
        tcb->mss_hi = most;
}

/** `ms` milliseconds in ticks, rounded up as TCP_MS rounds, for a count of
 * milliseconds too large for TCP_MS's product. */
static uint32_t tcp_ms_ticks(uint32_t ms)
{
    return MS_TO_TICKS(ms);
}

/**
 * Start the segment sizes of `tcb` and its congestion window from `mss`, the
 * most data the peer's options leave a segment, bounded by what this side's
 * card and socket allow (`tcp_payload_limit`).
 *
 * That size is also the largest the search for a larger one may return to
 * (`mss_max`); with `tcp_mtu_probing` 2 or more, as Linux's `tcp_mtup_init`
 * reads it, the connection starts at TCP_BASE_MSS, or the floor when that is
 * larger, and probes upward.
 */
static void tcp_mss_begin(struct tcb *tcb, uint16_t mss)
{
    if (mss > tcp_payload_limit(tcb))
        mss = tcp_payload_limit(tcb);
    tcb->snd_mss = mss;
    tcb->mss_max = mss;
    tcb->mss_hi = mss;
    if (tcp_mtu_probing >= 2) {
        uint16_t base = TCP_BASE_MSS < tcp_mss_floor(tcb) ? tcp_mss_floor(tcb) : TCP_BASE_MSS;

        tcb->mtup_on = 1;
        tcb->probe_after = TCP_NOW();
        if (mss > base)
            tcb->snd_mss = base;
    }
    tcb->cwnd = (uint32_t)TCP_INIT_SEGS * tcb->snd_mss;
}

/**
 * Take the peer's options from its SYN, `data` with a header of `hdr_len`
 * bytes.
 *
 * The segment size is the value of its MSS option, at most TCP_MSS and at
 * least TCP_MSS_MIN, or TCP_MSS_DEFAULT when it has none; every segment
 * this side sends is at most that size, and the congestion window starts
 * at TCP_INIT_SEGS of them. The peer's value is what its end of the path
 * carries, and a router on the way may have lowered it to fit a smaller
 * link, as a PPPoE line's router does. The segments are sent with DF set,
 * so one larger than the path carries is dropped each time it is sent.
 *
 * Windows are scaled when both SYNs have the window scale option: the
 * peer's shift, at most 14, applies to the window fields it sends, and
 * this side's, which its SYN offered, to the fields it sends. When either
 * SYN lacks the option neither side scales, and this side offers at most
 * 65535 bytes whatever its ring holds.
 *
 * Selective acknowledgements are sent when both SYNs permit them; this
 * side's SYN offers them always, and its answer to a SYN only when that
 * SYN did.
 *
 * Timestamps are sent when both SYNs have them; this side's SYN does unless
 * `tcp_timestamps` was 0 when the block was made, and its answer to a SYN
 * only when that SYN did too. They come out of the segment size, since the
 * peer's MSS counts no options.
 */
static void tcp_take_options(struct tcb *tcb, const uint8_t *data, uint16_t hdr_len)
{
    uint16_t i = TCP_HDR_SIZE;
    uint16_t mss = tcb->remote_ip.family == AF_INET6 ? 1220 : TCP_MSS_DEFAULT;
    int scaled = 0;
    int sack = 0;
    int stamped = 0;
    uint32_t stamp = 0;
    uint8_t shift = 0;

    while (i < hdr_len && data[i] != TCP_OPT_END) {
        if (data[i] == TCP_OPT_NOP) {
            i++;
            continue;
        }
        if (i + 1u >= hdr_len || data[i + 1] < 2 || i + data[i + 1] > hdr_len)
            break;
        if (data[i] == TCP_OPT_MSS && data[i + 1] == 4) {
            mss = read16be(data + i + 2);
            if (mss > TCP_MSS)
                mss = TCP_MSS;
            if (mss < TCP_MSS_MIN)
                mss = TCP_MSS_MIN;
        } else if (data[i] == TCP_OPT_WS && data[i + 1] == 3) {
            scaled = 1;
            shift = data[i + 2] > 14 ? 14 : data[i + 2];
        } else if (data[i] == TCP_OPT_SACK_OK && data[i + 1] == 2) {
            sack = 1;
        } else if (data[i] == TCP_OPT_TS && data[i + 1] == 10) {
            stamped = 1;
            stamp = read32be(data + i + 2);
        }
        i = (uint16_t)(i + data[i + 1]);
    }
    tcb->sack_ok = (uint8_t)(sack && tcb->sack_offer);
    tcb->sack_offer = tcb->sack_ok;
    tcb->ts_ok = (uint8_t)(stamped && tcb->ts_offer);
    tcb->ts_offer = tcb->ts_ok;
    if (tcb->ts_ok) {
        tcp_ts_store(tcb, stamp);
        mss = (uint16_t)(mss - TCP_TS_SPACE);
    }
    tcp_mss_begin(tcb, mss);
    if (scaled && tcb->ws_offer) {
        tcb->snd_wscale = shift;
    } else {
        tcb->snd_wscale = 0;
        tcb->rcv_wscale = 0;
        tcb->ws_offer = 0;
    }
    tcb->rcv_wnd = tcp_rcv_window(tcb);
}

/**
 * The bucket of `tcp_hash` for a connection with this local port and remote
 * address and port. The local address is left out, so that a port's
 * connections to one peer share a bucket whatever address each is from; the
 * key keeps a peer from choosing ports that fill one bucket.
 * An IPv6 address's scope is left out too, since a connection bound to a
 * card is matched by its addresses without their scopes (`tcp_addr_is`).
 */
static uint32_t tcp_hash_index(uint16_t local_port, const net_addr_t *remote, uint16_t remote_port)
{
    uint32_t h = isn_key[0] ^ (((uint32_t)local_port << 16) | remote_port);
    uint32_t a = remote->v4;

    if (remote->family == AF_INET6) {
        a = read32be(remote->v6) ^ read32be(remote->v6 + 4) ^ read32be(remote->v6 + 8) ^
            read32be(remote->v6 + 12);
    }
    h ^= a * 0x9E3779B1u;
    h ^= h >> 15;
    h *= 0x85EBCA77u;
    h ^= isn_key[1];
    h ^= h >> 13;
    h *= 0xC2B2AE3Du;
    h ^= h >> 16;
    return h & (TCP_HASH_SIZE - 1);
}

/** Put `tcb`, a connection whose ports and addresses are set, in its bucket
 * of `tcp_hash`. The caller holds `tcp_table_lock`. */
static void tcb_hash_add(struct tcb *tcb)
{
    uint32_t i = tcp_hash_index(tcb->local_port, &tcb->remote_ip, tcb->remote_port);

    spin_lock(TCP_BUCKET_LOCK(i));
    tcb->hash_next = tcp_hash[i];
    tcp_hash[i] = tcb;
    tcb->hashed = 1;
    spin_unlock(TCP_BUCKET_LOCK(i));
}

void tcp_bind_device(struct socket *sock, int ifindex)
{
    uint32_t flags = spin_lock_irqsave(&tcp_table_lock);

    sock->bound_device = ifindex;
    if (sock->tcb) {
        sock->tcb->ifindex = ifindex;
    }
    spin_unlock_irqrestore(&tcp_table_lock, flags);
}

/** Take `tcb` out of `tcp_hash`, if it is there. The caller holds
 * `tcp_table_lock`. */
static void tcb_hash_del(struct tcb *tcb)
{
    struct tcb **link;
    uint32_t i;

    if (!tcb->hashed) {
        return;
    }
    i = tcp_hash_index(tcb->local_port, &tcb->remote_ip, tcb->remote_port);
    spin_lock(TCP_BUCKET_LOCK(i));
    link = &tcp_hash[i];
    while (*link && *link != tcb) {
        link = &(*link)->hash_next;
    }
    if (*link) {
        *link = tcb->hash_next;
    }
    tcb->hash_next = NULL;
    tcb->hashed = 0;
    spin_unlock(TCP_BUCKET_LOCK(i));
}

/**
 * Give `tcb` the local port `port`, counted in the table of ports in use as
 * `kind`, TCP_PORT_FIXED or TCP_PORT_AUTO, until `tcb_free`. The caller holds
 * `tcp_table_lock`.
 */
static void tcb_take_port(struct tcb *tcb, uint16_t port, int kind)
{
    tcb->local_port = port;
    if (port == 0) {
        return;
    }
    tcb->port_held = (uint8_t)kind;
    if (kind == TCP_PORT_AUTO) {
        port_auto[port]++;
    } else {
        port_fixed[port]++;
    }
}

/** Whether a block or a bound stream socket holds `port`, as the table of
 * ports in use counts them: when not, no listener, connection or bound
 * socket has it, and a bind need search for none. The caller holds
 * `tcp_table_lock`. */
static int tcp_port_in_use(uint16_t port)
{
    return port_fixed[port] != 0 || port_auto[port] != 0;
}

/** Count `port` as bound by a stream socket in the table of ports in use,
 * which every later choice of an ephemeral port passes over, until
 * `tcp_port_unhold`. Port 0 is not counted. The caller holds
 * `tcp_table_lock`. */
static void tcp_port_hold(uint16_t port)
{
    if (port != 0) {
        port_fixed[port]++;
    }
}

void tcp_port_unhold(uint16_t port)
{
    uint32_t flags = spin_lock_irqsave(&tcp_table_lock);

    if (port != 0 && port_fixed[port] > 0) {
        port_fixed[port]--;
    }
    spin_unlock_irqrestore(&tcp_table_lock, flags);
}

/** Put the new block `tcb`, whose members are set, first on the list of
 * control blocks. The caller holds `tcp_table_lock`. */
static void tcb_link(struct tcb *tcb)
{
    tcb->next = tcbs;
    if (tcbs) {
        tcbs->prev = tcb;
    } else {
        tcb_last = tcb;
    }
    tcbs = tcb;
}

/** Take `tcb` off the list of control blocks, if it is there. The caller
 * holds `tcp_table_lock`. */
static void tcb_unlink(struct tcb *tcb)
{
    if (tcb == tw_first) {
        tw_first = tcb->next;
    }
    if (tcb->prev) {
        tcb->prev->next = tcb->next;
    } else if (tcbs == tcb) {
        tcbs = tcb->next;
    }
    if (tcb->next) {
        tcb->next->prev = tcb->prev;
    } else if (tcb_last == tcb) {
        tcb_last = tcb->prev;
    }
    tcb->next = tcb->prev = NULL;
    if (tcb->tw_listed) {
        tcb->tw_listed = 0;
        tw_count--;
    }
}

struct tcb *tcb_alloc(void)
{
    struct tcb *tcb = kzalloc(sizeof(*tcb));

    if (!tcb) {
        klog(KLOG_WARN, "tcp", "open: no memory for a control block");
        return NULL;
    }
    tcb_init(tcb);
    return tcb;
}

/** Give the new block `tcb` to the stream socket `sock`, whose record it
 * holds for its whole life. */
static void tcb_own(struct tcb *tcb, struct socket *sock)
{
    socket_hold(sock);
    tcb->sk = sock;
    tcb->sock = sock;
    tcb->uid = sock->uid;
    tcb->inode = sock->inode;
}

/** End the passive block `tcb`'s hold on its listener's socket, if it has
 * one. */
static void tcb_forget_listener(struct tcb *tcb)
{
    struct socket *listener = tcb->listener;

    tcb->listener = NULL;
    if (listener) {
        socket_put(listener);
    }
}

/** Take `tcb` off the blocks that owe the batch an acknowledgement, if it is
 * there. The caller holds `tcp_table_lock`. */
static void tcb_unbatch(struct tcb *tcb)
{
    struct tcb **link = &tcp_batch_list;

    if (!tcb->batch_owed) {
        return;
    }
    while (*link && *link != tcb) {
        link = &(*link)->batch_next;
    }
    if (*link) {
        *link = tcb->batch_next;
    }
    tcb->batch_next = NULL;
    tcb->batch_owed = 0;
}

/** Have `tcb` acknowledge what it holds at the batch's end: 1, or 0 when the
 * batch, which may be another processor's, has just ended. */
static int tcb_batch(struct tcb *tcb)
{
    uint32_t flags = spin_lock_irqsave(&tcp_table_lock);
    int open = tcp_batch_depth > 0;

    if (open && !tcb->batch_owed && tcb->in_use) {
        tcb->batch_owed = 1;
        tcb->batch_next = tcp_batch_list;
        tcp_batch_list = tcb;
    }
    spin_unlock_irqrestore(&tcp_table_lock, flags);
    return open;
}

void tcb_free(struct tcb *tcb)
{
    uint32_t flags;

    if (!tcb) {
        return;
    }
    flags = spin_lock_irqsave(&tcp_table_lock);
    tcp_unwait(tcb);
    tcp_unowe(tcb);
    tcb_unlink(tcb);
    tcb_hash_del(tcb);
    tcb_unbatch(tcb);
    if (tcb->port_held == TCP_PORT_AUTO) {
        port_auto[tcb->local_port]--;
    } else if (tcb->port_held == TCP_PORT_FIXED) {
        port_fixed[tcb->local_port]--;
    }
    tcb->port_held = 0;
    tcb->in_use = 0;
    spin_unlock_irqrestore(&tcp_table_lock, flags);
    tcb->state = TCP_CLOSED;
    tcp_buf_close(&tcb->send);
    tcp_buf_close(&tcb->recv);
    if (tcb->recv_seg_heap) {
        kfree(tcb->recv_seg_heap);
        tcb->recv_seg_heap = NULL;
    }
    if (tcb->sent_more) {
        kfree(tcb->sent_more);
        tcb->sent_more = NULL;
    }
    if (tcb->sack_more) {
        kfree(tcb->sack_more);
        tcb->sack_more = NULL;
    }
    tcb_forget_listener(tcb);
    tcb_put(tcb);
}

/**
 * The checksum of the segment of `seg_len` bytes at `seg`, computed over a
 * 12-byte IPv4 or 40-byte IPv6 pseudo-header, the two addresses, the protocol
 * and the length, and the segment where it lies; 0 for a segment received whose
 * checksum is right.
 */
static uint16_t tcp_checksum(net_addr_t src_ip, net_addr_t dst_ip, const uint8_t *seg,
                             uint16_t seg_len)
{
    uint32_t sum;

    if (src_ip.family == AF_INET6) {
        return ip6_checksum(src_ip.v6, dst_ip.v6, IP6_NH_TCP, seg, seg_len);
    }
    sum = (uint16_t)~ip_checksum(seg, seg_len);
    sum += (src_ip.v4 >> 16) + (src_ip.v4 & 0xFFFFu) + (dst_ip.v4 >> 16) + (dst_ip.v4 & 0xFFFFu) +
           IP_PROTO_TCP + seg_len;
    while (sum >> 16) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return (uint16_t)(sum ^ 0xFFFFu);
}

/** The index of the kept range that has sequence number `seq`, or -1. */
static int tcp_ooo_range_of(const struct tcb *tcb, uint32_t seq)
{
    int i;

    for (i = 0; i < tcb->ooo_count; i++) {
        if ((int32_t)(seq - tcb->ooo_start[i]) >= 0 && (int32_t)(seq - tcb->ooo_end[i]) < 0) {
            return i;
        }
    }
    return -1;
}

/** Whether the kept range of index `r` is among the first `n` of `pick`. */
static int tcp_sack_picked(const uint8_t *pick, uint8_t n, int r)
{
    uint8_t i;

    for (i = 0; i < n; i++) {
        if (pick[i] == r) {
            return 1;
        }
    }
    return 0;
}

/** The blocks a SACK option of `tcb` has room for: TCP_SACK_BLOCKS, or one
 * less beside the timestamps. */
static uint8_t tcp_sack_room(const struct tcb *tcb)
{
    return (uint8_t)(TCP_SACK_BLOCKS - (tcb->ts_ok != 0));
}

/**
 * Choose the kept ranges an acknowledgement from `tcb` names in its SACK
 * option, as indexes into `ooo_start` and `ooo_end` in `pick`: the ranges
 * of the last segments kept, the newest first, as RFC 2018 asks, and then
 * the other ranges in order, at most `most` of them. Returns how many.
 */
static uint8_t tcp_sack_pick(const struct tcb *tcb, uint8_t *pick, uint8_t most)
{
    uint8_t n = 0, i;
    int r;

    for (i = 0; i < tcb->sack_recent_count && n < most; i++) {
        r = tcp_ooo_range_of(tcb, tcb->sack_recent[i]);
        if (r >= 0 && !tcp_sack_picked(pick, n, r)) {
            pick[n++] = (uint8_t)r;
        }
    }
    for (i = 0; i < tcb->ooo_count && n < most; i++) {
        if (!tcp_sack_picked(pick, n, i)) {
            pick[n++] = i;
        }
    }
    return n;
}

/**
 * Write at `opt` the SACK option of an acknowledgement from `tcb`, which
 * holds data past a hole or has noted data that came a second time: that
 * data first (`dsack`), as RFC 2883 asks and Linux's tcp_options_write puts
 * duplicate_sack before selective_acks, in one of the option's blocks, and
 * then the ranges `tcp_sack_pick` chooses, in its order, of which the first
 * is the kept range such data lies in, since its segment was noted last.
 * The data that came again is reported once and forgotten here. Returns the
 * bytes written, two NOPs with the option, a multiple of four.
 */
static uint8_t tcp_sack_option(struct tcb *tcb, uint8_t *opt)
{
    uint8_t pick[TCP_SACK_BLOCKS];
    uint8_t again = tcb->dsack != 0, i;
    uint8_t n = tcp_sack_pick(tcb, pick, (uint8_t)(tcp_sack_room(tcb) - again));

    if (again) {
        write32be(opt + 4, tcb->dsack_start);
        write32be(opt + 8, tcb->dsack_end);
        tcb->dsack = 0;
    }
    for (i = 0; i < n; i++) {
        write32be(opt + 4 + 8 * (i + again), tcb->ooo_start[pick[i]]);
        write32be(opt + 8 + 8 * (i + again), tcb->ooo_end[pick[i]]);
    }
    n = (uint8_t)(n + again);
    opt[0] = TCP_OPT_NOP;
    opt[1] = TCP_OPT_NOP;
    opt[2] = TCP_OPT_SACK;
    opt[3] = (uint8_t)(2 + 8 * n);
    return (uint8_t)(4 + 8 * n);
}

/**
 * Send the segment of `seg_len` bytes in `tcp_tx_buf` from `local_ip` to
 * `remote_ip` by the card of index `ifindex` or, for 0, the card the route
 * chooses, counting it in `net_mib` when IP takes it, and a reset among the
 * resets. The connection `tcb` gives the network namespace and the mark
 * (`ip_ns`, `ip_mark`), which a reset with no connection, NULL, takes from the
 * segment it answers; and its socket gives the cgroup that judges the
 * segment (`ip_group`), the hop limit, IP_TTL or IPV6_UNICAST_HOPS, the
 * IP_MTU_DISCOVER of IPv4, and the type of service or traffic class without
 * its two ECN bits, as Linux's TCP keeps those for itself, a block with no
 * socket the defaults. Returns what `ip_tx_opts` or `ip6_tx_opts` returned,
 * or -ENETUNREACH, counted in OutNoRoutes, when the connection's
 * namespace no longer has `local_ip`; a segment a process sends comes with
 * `ip_ns` the first namespace's, so the address is judged in the
 * connection's.
 *
 * A connection keeps its address when the address goes, as on Linux, whose
 * route lookup for a source the machine lacks fails with ENETUNREACH: its
 * segments are refused here until the address returns, and IPv4's output
 * is never reached, since it would put the machine's current source in
 * place of the one the checksum covers.
 */
static int tcp_ip_tx(const struct tcb *tcb, net_addr_t local_ip, net_addr_t remote_ip, int ifindex,
                     uint16_t seg_len)
{
    const struct socket *s = tcb ? tcb->sock : NULL;
    const struct netns *was = ip_ns;
    uint32_t was_mark = ip_mark;
    uint8_t was_tos = ip_tos;
    int rc;

    ip_ns = tcb ? tcb->ns : was;
    if (!net_addr_local(local_ip)) {
        ip_ns = was;
        if (local_ip.family == AF_INET6) {
            net_mib6.ip6_out_no_routes++;
        } else {
            net_mib.ip_out_no_routes++;
        }
        return -ENETUNREACH;
    }
    ip_mark = tcb ? tcb->mark : was_mark;
    ip_group = s ? s->group : NULL;
    if (remote_ip.family == AF_INET6) {
        int scope = ifindex ? ifindex : (int)remote_ip.scope;

        rc = ip6_tx_opts(local_ip.v6, remote_ip.v6, scope, IP6_NH_TCP, tcp_tx_buf, seg_len,
                         s ? socket_hops6(s, remote_ip.v6, scope) : IP6_HOP_LIMIT_DEFAULT,
                         IP6_TXF_TCLASS(s ? s->tclass6 & ~3 : 0));
    } else {
        ip_tos = (uint8_t)(s ? s->tos & ~3 : 0); /* the ECN bits are TCP's own */
        rc =
            ip_tx_opts(local_ip.v4, remote_ip.v4, IP_PROTO_TCP, tcp_tx_buf, seg_len,
                       s ? s->ip_ttl : IP_TTL_DEFAULT, s ? s->pmtudisc : IP_PMTUDISC_WANT, ifindex);
        ip_tos = was_tos;
    }
    ip_ns = was;
    ip_mark = was_mark;
    ip_group = NULL;

    if (rc == 0) {
        net_mib.tcp_out_segs++;
        if (tcp_tx_buf[13] & TCP_RST) {
            net_mib.tcp_out_rsts++;
        }
    }
    return rc;
}

/**
 * Send the segment of `seg_len` bytes in `tcp_tx_buf` on `tcb`'s addresses
 * (`tcp_ip_tx`), and keep a refusal for want of a route as the soft error
 * the connection's give-up reports. A segment IP took that acknowledges
 * moves `rcv_acked` and `rcv_offered`, ends a held acknowledgement and,
 * when data or a FIN came since the last, uses one of the quick ones, as
 * Linux's tcp_event_ack_sent does; one that carries data within
 * TCP_DELACK_TICKS of data received is an answer, and puts the connection
 * in ping-pong mode, as Linux's tcp_event_data_sent does. Returns what
 * `tcp_ip_tx` returned.
 */
static int tcp_tcb_tx(struct tcb *tcb, uint16_t seg_len)
{
    uint16_t hdr = (uint16_t)((tcp_tx_buf[12] >> 4) * 4u);
    int rc = tcp_ip_tx(tcb, tcb->local_ip, tcb->remote_ip, tcb->ifindex, seg_len);

    if (rc == 0) {
        tcb->segs_out++;
        if (seg_len > hdr) {
            tcb->data_segs_out++;
            tcb->bytes_sent += (uint32_t)(seg_len - hdr);
            tcb->data_sent_at = TCP_NOW();
        }
    }

    if (rc == -ENETUNREACH || rc == -EHOSTUNREACH) {
        tcb->soft_error = (uint32_t)-rc;
    }
    if (rc == 0 && (tcp_tx_buf[13] & TCP_ACK) && !(tcp_tx_buf[13] & TCP_RST)) {
        uint32_t field = read16be(tcp_tx_buf + 14);

        if (tcb->ack_sched && tcb->ack_quick) {
            tcb->ack_quick--;
        }
        tcb->ack_sched = 0;
        tcb->rcv_acked = read32be(tcp_tx_buf + 8);
        tcb->rcv_offered = (tcp_tx_buf[13] & TCP_SYN) ? field : field << tcb->rcv_wscale;
        tcb->delack_due = 0;
        tcb->ack_pushed = 0;
        if (seg_len > (uint16_t)((tcp_tx_buf[12] >> 4) * 4u) && tcb->rcv_data_seen &&
            TCP_NOW() - tcb->rcv_data_at < TCP_DELACK_TICKS) {
            tcb->pingpong = 1;
        }
    }
    return rc;
}

/**
 * Count a connection a reset or a timeout ends in `state`, as Linux counts
 * one: a handshake as a failed attempt, an open connection as a reset.
 */
static void tcp_count_end(int state)
{
    if (state == TCP_SYN_SENT || state == TCP_SYN_RCVD) {
        net_mib.tcp_attempt_fails++;
    } else if (state == TCP_ESTABLISHED || state == TCP_CLOSE_WAIT) {
        net_mib.tcp_estab_resets++;
    }
}

/** Whether `tcb` is in urgent mode: an urgent byte is queued or sent and not
 * acknowledged, Linux's tcp_urg_mode. */
static int tcp_urgent_mode(const struct tcb *tcb)
{
    return tcb->snd_una != tcb->snd_up;
}

/**
 * Write the urgent pointer of the segment of `tcb` in `tcp_tx_buf` that starts
 * at `seq`, once its flags are there, and set URG when it has one: in urgent
 * mode, on every segment that starts before `snd_up`, one with no data among
 * them, so that the peer hears of the byte though a closed window holds it
 * back. The pointer is the distance to `snd_up`, the byte after the urgent one,
 * as BSD and Linux count it and RFC 6093 has it, or, past the field's 16 bits,
 * 0xFFFF while the segment is that near `snd_nxt`, as Linux's
 * __tcp_transmit_skb.
 */
static void tcp_put_urgent(const struct tcb *tcb, uint32_t seq)
{
    uint32_t ahead = tcb->snd_up - seq, ptr = 0;

    if (tcp_urgent_mode(tcb) && (int32_t)ahead > 0) {
        if (ahead <= 0xFFFFu) {
            ptr = ahead;
        } else if ((int32_t)(seq + 0xFFFFu - tcb->snd_nxt) > 0) {
            ptr = 0xFFFFu;
        }
    }
    write16be(tcp_tx_buf + 18, (uint16_t)ptr);
    if (ptr != 0) {
        tcp_tx_buf[13] |= TCP_URG;
    }
}

/**
 * Build and send a segment of `tcb` with no data, with the control `flags`
 * at sequence `seq`, without moving `snd_nxt` or arming a retransmission.
 * A SYN has the options this side offers, any other segment the timestamps
 * once both SYNs had them, and an acknowledgement sent while data past a hole
 * is kept, or after data came a second time, names that data in a SACK option
 * (`tcp_sack_option`). Returns what `tcp_ip_tx` returned;
 * an acknowledgement IP took clears `ack_owed`.
 */
static int tcp_emit_flags(struct tcb *tcb, uint8_t flags, uint32_t seq)
{
    uint8_t hdr_len;
    uint16_t seg_len;
    int rc;

    hdr_len = TCP_HDR_SIZE;
    if (flags & TCP_SYN) {
        hdr_len = (uint8_t)(24 + (tcb->ws_offer ? 4 : 0) + (tcb->sack_offer ? 4 : 0));
    }
    if ((flags & TCP_SYN) ? tcb->ts_offer : tcb->ts_ok) {
        tcp_ts_put(tcb, flags, tcp_tx_buf + hdr_len);
        hdr_len = (uint8_t)(hdr_len + TCP_TS_SPACE);
    }
    if ((flags & TCP_ACK) && !(flags & (TCP_SYN | TCP_RST)) && tcb->sack_ok &&
        (tcb->ooo_count > 0 || tcb->dsack)) {
        hdr_len = (uint8_t)(hdr_len + tcp_sack_option(tcb, tcp_tx_buf + hdr_len));
    }

    write16be(tcp_tx_buf + 0, tcb->local_port);
    write16be(tcp_tx_buf + 2, tcb->remote_port);
    write32be(tcp_tx_buf + 4, seq);
    write32be(tcp_tx_buf + 8, (flags & TCP_ACK) ? tcb->rcv_nxt : 0);
    tcp_tx_buf[12] = (uint8_t)((hdr_len >> 2) << 4);
    tcp_tx_buf[13] = flags;
    write16be(tcp_tx_buf + 14, tcp_wnd_field(tcb, flags));
    write16be(tcp_tx_buf + 16, 0);
    tcp_put_urgent(tcb, seq);

    if (flags & TCP_SYN) {
        tcp_tx_buf[20] = TCP_OPT_MSS;
        tcp_tx_buf[21] = 4;
        write16be(tcp_tx_buf + 22, tcp_offer_mss(tcb));
    }
    if ((flags & TCP_SYN) && tcb->ws_offer) {
        tcp_tx_buf[24] = TCP_OPT_NOP;
        tcp_tx_buf[25] = TCP_OPT_WS;
        tcp_tx_buf[26] = 3;
        tcp_tx_buf[27] = tcb->rcv_wscale;
    }
    if ((flags & TCP_SYN) && tcb->sack_offer) {
        uint8_t at = tcb->ws_offer ? 28 : 24;

        tcp_tx_buf[at] = TCP_OPT_NOP;
        tcp_tx_buf[at + 1] = TCP_OPT_NOP;
        tcp_tx_buf[at + 2] = TCP_OPT_SACK_OK;
        tcp_tx_buf[at + 3] = 2;
    }

    seg_len = hdr_len;
    write16be(tcp_tx_buf + 16, tcp_checksum(tcb->local_ip, tcb->remote_ip, tcp_tx_buf, seg_len));
    rc = tcp_tcb_tx(tcb, seg_len);
    if (rc == 0 && (flags & TCP_ACK)) {
        tcb->ack_owed = 0;
    }
    return rc;
}

/** The runs of `tcb`'s send history, in `sent_more` when it has one. */
static struct tcp_sent_run *tcp_sent(struct tcb *tcb)
{
    return tcb->sent_more ? tcb->sent_more : tcb->sent_first;
}

/**
 * Move the send history of `tcb`, which has one run free, to a heap array
 * twice as large (`tcp_sent_room`): 1 when it was moved, 0 when the heap
 * refused, which leaves it as it was. The runs in flight are at most
 * the send ring's bytes and the FIN, so the array stays below twice that.
 */
static int tcp_sent_grow(struct tcb *tcb)
{
    uint32_t cap = (tcb->sent_more ? tcb->sent_cap : TCP_SENT_RUNS) * 2u;
    struct tcp_sent_run *more = kmalloc(cap * sizeof(*more));

    if (!more) {
        return 0;
    }
    k_memcpy(more, tcp_sent(tcb), tcb->sent_runs * sizeof(*more));
    if (tcb->sent_more) {
        kfree(tcb->sent_more);
    }
    tcb->sent_more = more;
    tcb->sent_cap = cap;
    return 1;
}

/**
 * Whether bytes `tcb` sends now, at `us` on the microsecond clock, for the
 * first time can be noted in its send history at this tick, with a run
 * left free after them for the FIN: when
 * they join the newest run, sent this tick, or a run of their own leaves
 * one free, the history growing for it when it would not
 * (`tcp_sent_grow`). Linux stamps each segment it sends, so no byte's
 * stamp may be another's: `tcp_output` sends no new data when this says
 * no, and the next tick sends it (`tcp_owe`). The FIN, the last byte a
 * connection sends, always finds its run.
 */
static int tcp_sent_room(struct tcb *tcb, uint32_t us)
{
    uint32_t n = tcb->sent_runs;
    uint32_t cap = tcb->sent_more ? tcb->sent_cap : TCP_SENT_RUNS;

    if (n > 0 && tcp_sent(tcb)[n - 1].tick == tcp_stamp() &&
        us - tcp_sent(tcb)[n - 1].us < TCP_SENT_RUN_US) {
        return 1;
    }
    return n + 1 < cap || tcp_sent_grow(tcb);
}

/**
 * Note that the bytes of `tcb` before `end` went out this tick, at `us` on
 * the microsecond clock, for the first time, in its send history: they
 * join the newest run when it was sent this tick and no more than
 * TCP_SENT_RUN_US before, and otherwise start a run of their own, which
 * `tcp_sent_room` has kept free; the FIN, for which it was not asked,
 * joins the newest run of the tick when no other is free. One output
 * reads the clock once for all it sends, so that a segment costs no
 * reading of its own.
 */
static void tcp_sent_note(struct tcb *tcb, uint32_t end, uint32_t us)
{
    uint32_t stamp = tcp_stamp();
    uint32_t n = tcb->sent_runs;
    uint32_t cap = tcb->sent_more ? tcb->sent_cap : TCP_SENT_RUNS;
    struct tcp_sent_run *run = tcp_sent(tcb);

    if (n > 0 &&
        ((run[n - 1].tick == stamp && (us - run[n - 1].us < TCP_SENT_RUN_US || n + 1 >= cap)) ||
         n == cap)) {
        if (run[n - 1].tick != stamp) {
            run[n - 1].us = us; /* n == cap: never, kept so as not to overrun */
        }
        run[n - 1].end = end;
        run[n - 1].tick = stamp;
        return;
    }
    run[n].end = end;
    run[n].tick = stamp;
    run[n].us = us;
    tcb->sent_runs = n + 1;
}

/** Drop the runs of `tcb`'s send history that `snd_una` has passed, which
 * an acknowledgement has covered whole, and free `sent_more` once none is
 * left. */
static void tcp_sent_acked(struct tcb *tcb)
{
    struct tcp_sent_run *run = tcp_sent(tcb);
    uint32_t gone = 0, i;

    while (gone < tcb->sent_runs && (int32_t)(run[gone].end - tcb->snd_una) <= 0) {
        gone++;
    }
    for (i = gone; gone > 0 && i < tcb->sent_runs; i++) {
        run[i - gone] = run[i];
    }
    tcb->sent_runs -= gone;
    if (tcb->sent_runs == 0 && tcb->sent_more) {
        kfree(tcb->sent_more);
        tcb->sent_more = NULL;
        tcb->sent_cap = 0;
    }
}

/** Take `window` as the peer's window, and as the largest it has offered
 * when it is (`snd_wnd_max`). */
static void tcp_take_wnd(struct tcb *tcb, uint32_t window)
{
    tcb->snd_wnd = window;
    if (window > tcb->snd_wnd_max) {
        tcb->snd_wnd_max = window;
    }
}

/**
 * Send a control segment at snd_nxt. SYN and FIN consume a sequence number and
 * are marked for retransmission until acknowledged.
 *
 * Retry a bare ACK at the next tick only when transmission returns `-ENOBUFS`.
 * Each retry uses the current receive state. Other errors clear `ack_owed`;
 * they neither start a retransmission timer nor close the connection.
 */
static void tcp_send_flags(struct tcb *tcb, uint8_t flags)
{
    uint32_t seq = tcb->snd_nxt;
    int rc = tcp_emit_flags(tcb, flags, seq);

    if (!(flags & (TCP_SYN | TCP_FIN))) {
        tcb->ack_owed = (rc == -ENOBUFS) ? 1 : 0;
        if (tcb->ack_owed) {
            tcp_by(tcb, TCP_NOW() + 1);
        }
    }

    if (flags & (TCP_SYN | TCP_FIN)) {
        tcb->retx_flags = flags;
        tcb->retx_seq = seq;
        if (tcb->rto_due == 0) {
            tcb->rto_due = tcp_due(tcb, tcb->rto);
        }
    }
    if (flags & TCP_SYN)
        tcb->snd_nxt++;
    if (flags & TCP_FIN) {
        tcb->snd_nxt++;
        tcp_sent_note(tcb, tcb->snd_nxt, timer_now_us());
    }
}

/**
 * Start the zero-window probe timer when the peer's window is closed over
 * bytes this side still has to send or has sent unacknowledged, and the
 * timer is not running. A window update lost on the way is then found by
 * the probe rather than waited for. An open window stops the timer and
 * ends the probing's back-off and its run, as Linux's tcp_ack_probe does;
 * the caller calls this after each change of the window.
 */
static void tcp_arm_zwp(struct tcb *tcb)
{
    if (tcb->snd_wnd != 0) {
        tcb->zwp_due = 0;
        tcb->zwp_backoff = 0;
        tcb->zwp_stamp = 0;
    } else if (tcb->zwp_due == 0 && tcb->send_tail != tcb->send_ack) {
        tcb->zwp_due = tcp_due(tcb, tcb->rto);
    }
}

/**
 * The size of the probe `tcp_output` may send now with `avail` bytes queued
 * and `usable` bytes of the windows free, or 0 (TCP_MTU_PROBING_DEFAULT):
 * halfway from the segment size to the top of the search, once the search
 * has started, in ESTABLISHED outside a loss recovery, with no probe in
 * flight, from the tick `probe_after` on, and with the probe and
 * TCP_DUP_ACKS segments after it both queued and inside the windows, since
 * those segments' acknowledgements tell the probe's loss without a
 * timeout. A search closed to within TCP_MTU_PROBE_THRESH bytes below the
 * top starts again from `mss_max` after TCP_PROBE_INTERVAL.
 */
static uint32_t tcp_probe_due(struct tcb *tcb, uint32_t avail, uint32_t usable)
{
    uint32_t size, need;

    if (!tcb->mtup_on || tcp_mtu_probing == 0 || tcb->probe_size != 0 || tcb->recovering ||
        tcb->state != TCP_ESTABLISHED || tcb->snd_mss >= tcb->mss_max ||
        (int32_t)(TCP_NOW() - tcb->probe_after) < 0) {
        return 0;
    }
    if ((uint32_t)tcb->mss_hi < (uint32_t)tcb->snd_mss + TCP_MTU_PROBE_THRESH) {
        tcb->mss_hi = tcb->mss_max;
        tcb->probe_after = TCP_NOW() + TCP_PROBE_INTERVAL;
        return 0;
    }
    size = ((uint32_t)tcb->snd_mss + tcb->mss_hi + 1u) / 2u;
    need = size + TCP_DUP_ACKS * (uint32_t)tcb->snd_mss;
    return avail >= need && usable >= need ? size : 0;
}

/**
 * End the probe in flight when a loss recovery begins: when the loss is the
 * probe's own, at the oldest byte unacknowledged, the path did not carry
 * it, and the top of the search falls below it; a loss before it says
 * nothing of its size, and the probe is only forgotten, since the resends
 * that follow would cover it with smaller segments. The next probe may go
 * at once.
 */
static void tcp_probe_end_lost(struct tcb *tcb)
{
    if (tcb->probe_size == 0) {
        return;
    }
    if (tcb->snd_una == tcb->probe_seq) {
        tcb->mss_hi = (uint16_t)(tcb->probe_size - 1u);
        net_mib.tcp_mtup_fail++;
    }
    tcb->probe_size = 0;
    tcb->probe_after = TCP_NOW();
}

/**
 * Lower the segment size at a retransmission timeout that may be a path
 * MTU black hole (TCP_MTU_PROBING_DEFAULT): the TCP_RETRIES1th timeout in
 * a row or a later one, after the handshake, with more than the floor
 * unacknowledged, of a segment the card took on a link that is up, since a
 * refused frame says nothing of the path. The first starts the search and
 * lowers the size to TCP_BASE_MSS, each later one halves it, never below
 * `tcp_mss_floor`, and the next probe waits TCP_PROBE_INTERVAL.
 */
static void tcp_blackhole(struct tcb *tcb)
{
    uint32_t sent_end = tcb->snd_una + (tcb->send_head - tcb->send_ack);
    uint32_t floor = tcp_mss_floor(tcb);
    uint32_t mss;

    if (tcp_mtu_probing == 0 || tcb->rto_backoff < TCP_RETRIES1 || tcb->refused_since != 0 ||
        tcb->state < TCP_ESTABLISHED || tcb->snd_mss <= floor || sent_end - tcb->snd_una <= floor ||
        net_addr_link_down(tcb->ns, tcb->mark, tcb->remote_ip, tcb->ifindex)) {
        return;
    }
    mss = tcb->mtup_on ? tcb->snd_mss / 2u : TCP_BASE_MSS;
    if (mss > tcb->snd_mss)
        mss = tcb->snd_mss;
    if (mss < floor)
        mss = floor;
    tcb->mtup_on = 1;
    tcb->mss_hi = tcb->mss_max;
    tcb->probe_after = TCP_NOW() + TCP_PROBE_INTERVAL;
    if (mss < tcb->snd_mss) {
        klog(KLOG_INFO, "tcp", "black hole: to port %d: segments of %d bytes",
             (int)tcb->remote_port, (int)mss);
        tcb->snd_mss = (uint16_t)mss;
    }
}

/** The SACK ranges of `tcb`, in `sack_more` when it has one. */
static struct tcp_range *tcp_sack(struct tcb *tcb)
{
    return tcb->sack_more ? tcb->sack_more : tcb->sack_first;
}

/** The SACK ranges of `tcb` for a reader (`tcp_sack`). */
static const struct tcp_range *tcp_sack_of(const struct tcb *tcb)
{
    return tcb->sack_more ? tcb->sack_more : tcb->sack_first;
}

/**
 * The index of the first SACK range of `tcb` that ends past `seq`, or
 * `sack_count` when none does: the range that holds `seq`, or the one past
 * the hole `seq` is in. The ranges are in order, so it is found by halves.
 */
static uint32_t tcp_sack_find(const struct tcb *tcb, uint32_t seq)
{
    const struct tcp_range *r = tcp_sack_of(tcb);
    uint32_t lo = 0, hi = tcb->sack_count;

    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;

        if ((int32_t)(r[mid].end - seq) > 0) {
            hi = mid;
        } else {
            lo = mid + 1u;
        }
    }
    return lo;
}

/** Whether a SACK range of `tcb` holds all of [a, b), which is not empty. */
static int tcp_sack_holds(const struct tcb *tcb, uint32_t a, uint32_t b)
{
    const struct tcp_range *r = tcp_sack_of(tcb);
    uint32_t i = tcp_sack_find(tcb, a);

    return i < tcb->sack_count && (int32_t)(a - r[i].start) >= 0 && (int32_t)(b - r[i].end) <= 0;
}

/** Forget every SACK range of `tcb` and free `sack_more`. */
static void tcp_sack_forget(struct tcb *tcb)
{
    tcb->sack_count = 0;
    if (tcb->sack_more) {
        kfree(tcb->sack_more);
        tcb->sack_more = NULL;
        tcb->sack_cap = 0;
    }
}

/**
 * Move the SACK ranges of `tcb`, which are full, to a heap array four
 * times as large: 1 when they were moved, 0 when that would pass
 * TCP_SACK_SCORE_MAX or the heap refused, which leaves them as they were.
 */
static int tcp_sack_grow(struct tcb *tcb)
{
    uint32_t cap = (tcb->sack_more ? tcb->sack_cap : TCP_SACK_SCORE) * 4u;
    struct tcp_range *more;

    if (cap > TCP_SACK_SCORE_MAX) {
        return 0;
    }
    more = kmalloc(cap * sizeof(*more));
    if (!more) {
        return 0;
    }
    k_memcpy(more, tcp_sack(tcb), tcb->sack_count * sizeof(*more));
    if (tcb->sack_more) {
        kfree(tcb->sack_more);
    }
    tcb->sack_more = more;
    tcb->sack_cap = cap;
    return 1;
}

/**
 * Forget the SACK ranges of `tcb` below `snd_una`, and cut one that
 * straddles it, as each acknowledgement of new data does. The heap array
 * is freed with the last range.
 */
static void tcp_sack_trim(struct tcb *tcb)
{
    struct tcp_range *r = tcp_sack(tcb);
    uint32_t gone = tcp_sack_find(tcb, tcb->snd_una);

    if (gone != 0) {
        tcb->sack_count -= gone;
        k_memmove(r, r + gone, tcb->sack_count * sizeof(*r));
    }
    if (tcb->sack_count == 0) {
        tcp_sack_forget(tcb);
    } else if ((int32_t)(r[0].start - tcb->snd_una) < 0) {
        r[0].start = tcb->snd_una;
    }
}

/** What the parts an acknowledgement delivered say of the order they came
 * in (`tcp_rack_part`): `fack`, the start of the highest segment the peer
 * held before it, and whether a part below that was delivered (`late`),
 * the lowest from `low`. */
struct tcp_late {
    uint32_t fack;
    uint32_t low;
    int late;
};

/** One acknowledgement while what it delivered is told (`tcp_deliv_begin`):
 * `una` is `snd_una` before it, `now` the microsecond clock once `timed`,
 * which the first part reads, `order` what the parts say of their order,
 * and `on` whether the connection judges parts at all. */
struct tcp_deliv {
    struct tcp_late order;
    uint32_t una;
    uint32_t now;
    uint8_t timed;
    uint8_t on;
};

static void tcp_deliv_part(struct tcb *tcb, struct tcp_deliv *d, uint32_t a, uint32_t b);

/**
 * Add the range [start, end) the peer reported holding to the ranges of
 * `tcb`, joining those it touches, and tell `d` each part of it that no
 * range held before as delivered now (`tcp_deliv_part`). The ranges grow
 * on the heap as a loss needs them (`tcp_sack_grow`); when they cannot,
 * the highest is forgotten, which can only make the sender send again what
 * the peer has (`sack_stale`). Returns 1 when the range was news, else 0.
 */
static int tcp_sack_add(struct tcb *tcb, uint32_t start, uint32_t end, struct tcp_deliv *d)
{
    struct tcp_range *r = tcp_sack(tcb);
    uint32_t n = tcb->sack_count, i = tcp_sack_find(tcb, start - 1u), j, at = start;

    if (i < n && (int32_t)(start - r[i].start) >= 0 && (int32_t)(end - r[i].end) <= 0) {
        return 0;
    }
    for (j = i; j < n && (int32_t)(r[j].start - end) <= 0; j++) {
        if ((int32_t)(r[j].start - at) > 0) {
            tcp_deliv_part(tcb, d, at, r[j].start);
        }
        if ((int32_t)(r[j].end - at) > 0) {
            at = r[j].end;
        }
    }
    if ((int32_t)(end - at) > 0) {
        tcp_deliv_part(tcb, d, at, end);
    }
    if (j != i) {
        if ((int32_t)(start - r[i].start) < 0) {
            r[i].start = start;
        }
        r[i].end = (int32_t)(end - r[j - 1].end) > 0 ? end : r[j - 1].end;
        k_memmove(r + i + 1, r + j, (n - j) * sizeof(*r));
        tcb->sack_count = n - (j - i - 1u);
        return 1;
    }
    if (n == (tcb->sack_more ? tcb->sack_cap : TCP_SACK_SCORE) && !tcp_sack_grow(tcb)) {
        tcb->sack_stale = 1;
        tcb->sack_stale_end = tcb->snd_nxt;
        if (i == n) {
            return 1;
        }
        n--;
    }
    r = tcp_sack(tcb);
    k_memmove(r + i + 1, r + i, (n - i) * sizeof(*r));
    r[i].start = start;
    r[i].end = end;
    tcb->sack_count = n + 1u;
    return 1;
}

/**
 * Take the SACK blocks of the acknowledgement `data`, whose header is
 * `hdr_len` bytes, on `tcb`, which permits them, into its ranges. A block
 * counts only inside (`floor`, snd_nxt], `floor` being what the segment
 * acknowledges or `snd_una`, as Linux's tcp_is_sackblock_valid judges, so
 * that a D-SACK of data acknowledged already and a block a peer gets wrong
 * are passed over, and `d` is told what each block delivered
 * (`tcp_sack_add`). Returns 1 when a block was news.
 */
static int tcp_sack_take(struct tcb *tcb, const uint8_t *data, uint16_t hdr_len, uint32_t floor,
                         struct tcp_deliv *d)
{
    uint16_t i = TCP_HDR_SIZE;
    int news = 0;

    if (!tcb->sack_ok) {
        return 0;
    }
    while (i < hdr_len && data[i] != TCP_OPT_END) {
        if (data[i] == TCP_OPT_NOP) {
            i++;
            continue;
        }
        if (i + 1u >= hdr_len || data[i + 1] < 2 || i + data[i + 1] > hdr_len) {
            break;
        }
        if (data[i] == TCP_OPT_SACK && data[i + 1] >= 10 && (data[i + 1] - 2) % 8 == 0) {
            uint16_t b;

            for (b = (uint16_t)(i + 2); b + 8u <= (uint16_t)(i + data[i + 1]);
                 b = (uint16_t)(b + 8)) {
                uint32_t start = read32be(data + b), end = read32be(data + b + 4);

                if ((int32_t)(end - start) > 0 && (int32_t)(start - floor) >= 0 &&
                    (int32_t)(end - tcb->snd_nxt) <= 0) {
                    news |= tcp_sack_add(tcb, start, end, d);
                }
            }
        }
        i = (uint16_t)(i + data[i + 1]);
    }
    return news;
}

/** The bytes of the SACK ranges of `tcb` below `upto`. */
static uint32_t tcp_sacked_below(const struct tcb *tcb, uint32_t upto)
{
    const struct tcp_range *r = tcp_sack_of(tcb);
    uint32_t n = 0, i;

    for (i = 0; i < tcb->sack_count && (int32_t)(r[i].start - upto) < 0; i++) {
        n += ((int32_t)(r[i].end - upto) < 0 ? r[i].end : upto) - r[i].start;
    }
    return n;
}

/**
 * Where the data of `tcb` judged lost in a SACK recovery ends: `lost_high`,
 * no lower than `snd_una` and no higher than the highest range the peer
 * reported, past which nothing is known to have arrived.
 */
static uint32_t tcp_lost_end(const struct tcb *tcb)
{
    uint32_t high = tcp_sack_of(tcb)[tcb->sack_count - 1].end, lost = tcb->lost_high;

    if ((int32_t)(lost - tcb->snd_una) < 0) {
        lost = tcb->snd_una;
    }
    return (int32_t)(lost - high) > 0 ? high : lost;
}

/**
 * The bytes of `tcb` in the network, as Linux's tcp_packets_in_flight
 * counts them in a SACK recovery: what was sent, less what the peer
 * reported holding and less the holes judged lost (`tcp_lost_end`) and not
 * yet sent again (`retx_nxt`); everything sent but unacknowledged
 * otherwise.
 */
static uint32_t tcp_pipe(const struct tcb *tcb)
{
    uint32_t lost, again;

    if (!tcb->sack_recovery || tcb->sack_count == 0) {
        return tcb->snd_nxt - tcb->snd_una;
    }
    lost = tcp_lost_end(tcb);
    again = tcb->retx_nxt;
    if ((int32_t)(again - tcb->snd_una) < 0) {
        again = tcb->snd_una;
    }
    if ((int32_t)(again - lost) > 0) {
        again = lost;
    }
    return (tcb->snd_nxt - tcb->snd_una) - tcp_sacked_below(tcb, tcb->snd_nxt) -
           ((lost - again) - (tcp_sacked_below(tcb, lost) - tcp_sacked_below(tcb, again)));
}

/**
 * Whether the `avail` bytes the send ring of `tcb` has not yet sent, less
 * than a full segment, wait for more, as Linux's tcp_nagle_test judges: a
 * cork (TCP_CORK) holds them, and Nagle's algorithm, unless TCP_NODELAY
 * turns it off, holds them while a short segment sent before is
 * unacknowledged, Minshall's form of the rule, which Linux's
 * tcp_minshall_check keeps (RFC 896; RFC 1122, 4.2.3.4). Nothing holds a
 * full segment, the data before a FIN, any data in urgent mode, the data of a
 * block with no socket, or an output `push_once` allows. A cork with nothing in
 * flight holds the data for at most the larger of the retransmission timeout
 * and 200 ms, after which the timer sends it (`cork_due`), as Linux's
 * zero-window probe timer sends a corked segment, which tcp(7) calls the cork's
 * ceiling.
 */
static int tcp_nagle_holds(struct tcb *tcb, uint32_t avail)
{
    const struct socket *s = tcb->sock;
    uint32_t in_flight = tcb->snd_nxt - tcb->snd_una;

    if (!s || avail >= tcb->snd_mss || tcb->fin_pending || tcb->push_once || tcp_urgent_mode(tcb)) {
        return 0;
    }
    if (s->sockflags & SOCK_F_CORK) {
        if (in_flight == 0 && tcb->cork_due == 0) {
            tcb->cork_due = tcp_due(tcb, tcb->rto > TCP_RTO_MIN ? tcb->rto : TCP_RTO_MIN);
        }
        return 1;
    }
    return !(s->sockflags & SOCK_F_NODELAY) && in_flight != 0 &&
           (int32_t)(tcb->snd_sml - tcb->snd_una) > 0 &&
           (int32_t)(tcb->snd_sml - tcb->snd_nxt) <= 0;
}

/** Write in `tcp_tx_buf` the header of a segment of `tcb` with data that starts
 * at `seq`, its checksum 0 as yet, and return its length. */
static uint16_t tcp_data_header(struct tcb *tcb, uint32_t seq)
{
    uint16_t hdr_len = (uint16_t)(TCP_HDR_SIZE + tcp_ts_space(tcb));

    write16be(tcp_tx_buf + 0, tcb->local_port);
    write16be(tcp_tx_buf + 2, tcb->remote_port);
    write32be(tcp_tx_buf + 4, seq);
    write32be(tcp_tx_buf + 8, tcb->rcv_nxt);
    tcp_tx_buf[12] = (uint8_t)((hdr_len >> 2) << 4);
    tcp_tx_buf[13] = TCP_ACK | TCP_PSH;
    write16be(tcp_tx_buf + 14, tcp_wnd_field(tcb, TCP_ACK));
    write16be(tcp_tx_buf + 16, 0);
    tcp_put_urgent(tcb, seq);
    if (tcb->ts_ok) {
        tcp_ts_put(tcb, TCP_ACK, tcp_tx_buf + TCP_HDR_SIZE);
    }
    return hdr_len;
}

/**
 * Send new data from the send ring: as many segments as the peer's and the
 * congestion windows allow, less the bytes already in flight, so that a
 * response of several segments leaves in one burst and not one segment a
 * round trip. A window that allows none starts the zero-window probe.
 *
 * A segment the driver would not take (`tcp_ip_tx` returns -ENOBUFS) stays in
 * the ring unsent, for the next pump: an acknowledgement, or the next tick
 * (`tcp_owe`), which gives up on a connection whose bytes have been refused
 * since TCP_REFUSE_GIVEUP_TICKS ago with nothing sent between. Counted as sent
 * it would wait for a retransmission a second away. Any other refusal is
 * permanent, and the segment is counted as sent so that the retransmission
 * timer and its give-up take the connection down. A segment sent also
 * acknowledges, which clears `ack_owed`. Data whose send the history
 * cannot note at its own tick, since the heap refused it a larger array
 * (`tcp_sent_room`), stays in the ring for the next tick too.
 *
 * One round-trip sample runs at a time, on data sent for the first time
 * outside a loss recovery (Karn's algorithm); the acknowledgement that covers
 * the segment ends it. A segment may be a probe of a larger size
 * (`tcp_probe_due`), whose place is kept until it is acknowledged or lost.
 *
 * Less than a full segment may wait for more (`tcp_nagle_holds`); a short
 * segment sent is noted in `snd_sml`.
 *
 * One call sends TCP_OUTPUT_MAX bytes, and has no more than TCP_LOOP_FLIGHT in
 * flight to a peer on this machine; the acknowledgements of what is in flight
 * then send the rest.
 *
 * Returns 1 when it stopped on a refusal, 0 when it stopped for any other
 * reason: nothing queued, a window that allows no more, the bounds above, data
 * Nagle's algorithm or a cork holds, or a send history with no run free.
 */
static int tcp_output_segs(struct tcb *tcb)
{
    uint32_t avail, in_flight, window, usable, send_len, probe, most, from = tcb->send_head;
    uint32_t us = 0;
    uint16_t seg_len;
    int timed = 0;

    tcp_mss_clamp(tcb);
    for (;;) {
        avail = tcb->send_tail - tcb->send_head;
        if (avail == 0) {
            tcb->cork_due = 0;
            return 0;
        }
        if (tcp_nagle_holds(tcb, avail)) {
            return 0;
        }

        in_flight = tcb->snd_nxt - tcb->snd_una;
        if (tcb->send_head - from >= TCP_OUTPUT_MAX ||
            (tcb->loop && in_flight >= TCP_LOOP_FLIGHT)) {
            return 0;
        }

        window = tcb->snd_wnd;
        usable = (window > in_flight) ? (window - in_flight) : 0;
        window = tcp_pipe(tcb);
        window = tcb->cwnd > window ? tcb->cwnd - window : 0;
        if (window < usable) {
            usable = window;
        }

        probe = tcp_probe_due(tcb, avail, usable);
        most = probe ? probe : tcb->snd_mss;
        send_len = avail;
        if (send_len > most)
            send_len = most;
        if (send_len > usable)
            send_len = usable;

        if (send_len == 0) {
            tcp_arm_zwp(tcb);
            return 0;
        }
        if (!timed) {
            us = timer_now_us();
            timed = 1;
        }
        if (!tcp_sent_room(tcb, us)) {
            tcp_owe(tcb);
            return 0;
        }

        seg_len = tcp_data_header(tcb, tcb->snd_nxt);
        tcp_buf_get(&tcb->send, tcb->send_head, tcp_tx_buf + seg_len, send_len);
        seg_len = (uint16_t)(seg_len + send_len);
        write16be(tcp_tx_buf + 16,
                  tcp_checksum(tcb->local_ip, tcb->remote_ip, tcp_tx_buf, seg_len));
        if (tcp_tcb_tx(tcb, seg_len) == -ENOBUFS) {
            tcb->tx_refused++;
            if (tcb->refused_since == 0) {
                tcb->refused_since = TCP_NOW() + 1;
            }
            tcp_owe(tcb);
            return 1;
        }
        tcb->refused_since = 0;
        tcb->ack_owed = 0;
        if (probe) {
            tcb->probe_size = (uint16_t)probe;
            tcb->probe_seq = tcb->snd_nxt;
        }

        tcb->send_head += send_len;
        tcb->snd_nxt += send_len;
        tcp_sent_note(tcb, tcb->snd_nxt, us);
        tcb->cork_due = 0;
        if (send_len < tcb->snd_mss) {
            tcb->snd_sml = tcb->snd_nxt; /* tcp_minshall_update */
        }

        if (tcb->rto_due == 0) {
            tcb->rto_due = tcp_due(tcb, tcb->rto);
        }
        if (tcb->rtt_start == 0 && !tcb->recovering) {
            tcb->rtt_start = TCP_NOW() + 1;
            tcb->rtt_start_us = us;
            tcb->rtt_seq = tcb->snd_nxt;
        }
    }
}

/**
 * Note, after an output of `tcb` that sent data, how far the congestion
 * window is used, as Linux's tcp_cwnd_validate does: whether the output
 * filled it, and otherwise the most bytes in flight, for the round that
 * ends when what is in flight now is acknowledged. A round that was
 * filled once stays so.
 */
static void tcp_cwnd_validate(struct tcb *tcb)
{
    uint32_t out = tcb->snd_nxt - tcb->snd_una;
    int limited = tcp_pipe(tcb) >= tcb->cwnd;

    if ((int32_t)(tcb->snd_una - tcb->cwnd_usage_seq) >= 0 || limited ||
        (!tcb->cwnd_limited && out > tcb->flight_max)) {
        tcb->cwnd_limited = (uint8_t)limited;
        tcb->flight_max = out;
        tcb->cwnd_usage_seq = tcb->snd_nxt;
    }
}

/** Send new data from the send ring of `tcb` (`tcp_output_segs`), and note
 * how far that used the congestion window when any went. */
static int tcp_output(struct tcb *tcb)
{
    uint32_t nxt = tcb->snd_nxt;
    int rc = tcp_output_segs(tcb);

    if (tcb->snd_nxt != nxt) {
        tcp_cwnd_validate(tcb);
    }
    return rc;
}

/**
 * Send one segment of already-sent data again: up to an MSS from `seq`,
 * bounded by the data sent and by `most`. Unlike tcp_output this reads the
 * ring at the acknowledged position plus the distance from snd_una, and
 * leaves snd_nxt and send_head untouched, so snd_nxt stays the true
 * high-water mark of transmitted data: an ACK for anything already sent
 * therefore still satisfies the (ack_num <= snd_nxt) window test and
 * advances the connection instead of being rejected.
 *
 * The first attempt since the last recovery ended, a fast retransmission's,
 * a timeout's or a probe's, sent or refused, stamps `retx_stamp`, as
 * Linux's tcp_retransmit_skb stamps retrans_stamp; an acknowledgement that
 * ends the recovery clears it (`tcp_take_ack`).
 *
 * A SYN still unacknowledged at snd_una (`syn_unacked`) is sent again as
 * the SYN-ACK, alone, which counts as one byte sent, as Linux's
 * tcp_retransmit_skb sends the head of its queue, and in TCPSynRetrans
 * besides RetransSegs, as tcp_resend_flags counts a SYN.
 *
 * Returns the bytes sent; 0 when `seq` is at or past the data sent or `most`
 * is 0; -1 when the driver refused the segment, counted as tcp_output counts
 * a refusal so that the next tick sends it (`tcp_owe`).
 */
static int tcp_resend(struct tcb *tcb, uint32_t seq, uint32_t most)
{
    uint32_t sent_end = tcb->snd_una + (tcb->send_head - tcb->send_ack);
    uint32_t from = tcb->send_ack + (seq - tcb->snd_una);
    uint32_t send_len;
    uint16_t seg_len;
    int syn = tcb->syn_unacked && seq == tcb->snd_una;
    int rc;

    if ((int32_t)(sent_end - seq) <= 0 || most == 0) {
        return 0;
    }
    if (tcb->retx_stamp == 0) {
        tcb->retx_stamp = tcp_stamp();
    }
    if (!tcb->retx_ts_on) {
        tcb->retx_ts = tcp_ts_now(tcb);
        tcb->retx_ts_on = 1;
    }
    if (syn) {
        rc = tcp_emit_flags(tcb, TCP_SYN | TCP_ACK, seq);
        send_len = 1;
    } else {
        tcp_mss_clamp(tcb);
        send_len = sent_end - seq;
        if (send_len > tcb->snd_mss)
            send_len = tcb->snd_mss;
        if (send_len > most)
            send_len = most;

        seg_len = tcp_data_header(tcb, seq);
        tcp_buf_get(&tcb->send, from, tcp_tx_buf + seg_len, send_len);
        seg_len = (uint16_t)(seg_len + send_len);
        write16be(tcp_tx_buf + 16,
                  tcp_checksum(tcb->local_ip, tcb->remote_ip, tcp_tx_buf, seg_len));
        rc = tcp_tcb_tx(tcb, seg_len);
    }
    if (rc == -ENOBUFS) {
        tcb->tx_refused++;
        if (tcb->refused_since == 0) {
            tcb->refused_since = TCP_NOW() + 1;
        }
        tcp_owe(tcb);
        return -1;
    }
    tcb->refused_since = 0;
    tcb->ack_owed = 0;
    tcb->retransmits++;
    tcb->undo_retrans = tcb->undo_retrans < 0 ? 1 : tcb->undo_retrans + 1;
    tcb->bytes_retrans += send_len;
    net_mib.tcp_retrans_segs++;
    net_mib.tcp_syn_retrans += syn;
    return (int)send_len;
}

/**
 * Note the windows of `tcb` as a recovery begins, for the undo, as
 * Linux's tcp_init_undo and tcp_current_ssthresh note them: the congestion
 * window, and the threshold or three quarters of the window when that is
 * more. No segment of the recovery was sent again yet.
 */
static void tcp_undo_begin(struct tcb *tcb)
{
    uint32_t most = tcb->cwnd - (tcb->cwnd >> 2);

    tcb->undo_on = 1;
    tcb->undo_marker = tcb->snd_una;
    tcb->undo_retrans = -1;
    tcb->undo_cwnd = tcb->cwnd;
    tcb->undo_ssthresh = tcb->ssthresh > most ? tcb->ssthresh : most;
}

/**
 * Take back the cut of the windows the last recovery of `tcb` made, as
 * Linux's tcp_undo_cwnd_reduction does for Reno: each is again what it was
 * before, unless it is more by now. The losses are judged again by what
 * was delivered since.
 */
static void tcp_undo(struct tcb *tcb)
{
    if (tcb->cwnd < tcb->undo_cwnd) {
        tcb->cwnd = tcb->undo_cwnd;
    }
    if (tcb->ssthresh < tcb->undo_ssthresh) {
        tcb->ssthresh = tcb->undo_ssthresh;
    }
    tcb->undo_on = 0;
    tcb->rack_advanced = 1;
}

/** The bytes of `tcb` sent again in the recovery under way that the peer
 * has neither acknowledged nor reported: the holes below `retx_nxt`. */
static uint32_t tcp_resent_out(const struct tcb *tcb)
{
    if (!tcb->recovering || (int32_t)(tcb->retx_nxt - tcb->snd_una) <= 0) {
        return 0;
    }
    return (tcb->retx_nxt - tcb->snd_una) - tcp_sacked_below(tcb, tcb->retx_nxt);
}

/**
 * After an acknowledgement of new data was taken on `tcb`, which was in the
 * recovery `was` before it (0 for none), take back the recovery's cut when
 * it proves needless: every segment sent again was reported received twice
 * (`undo_retrans` 0), or the acknowledgement answers a first send
 * (`ack_original`). One that ends the recovery takes it back as Linux's
 * tcp_try_undo_recovery does, counted in TCPFullUndo, or TCPLossUndo after
 * a timeout. One short of the end of a SACK recovery, when it answers a
 * first send and nothing sent again is still out, ends the recovery with
 * no loss left judged, as tcp_try_undo_partial does, in TCPPartialUndo;
 * and one after a timeout ends that recovery, or without SACK its sending
 * again, as tcp_try_undo_loss does, in TCPLossUndo. A recovery that ends
 * with nothing taken back uses up one of those the reordering window's
 * steps last (`reo_persist`).
 */
static void tcp_undo_ack(struct tcb *tcb, int was)
{
    int may = tcb->undo_on && (tcb->undo_retrans == 0 || tcb->ack_original);

    if (!was) {
        return;
    }
    if (!tcb->recovering) {
        if (may) {
            tcp_undo(tcb);
            if (was == TCP_RECOVER_RTO) {
                net_mib.tcp_loss_undo++;
            } else {
                net_mib.tcp_full_undo++;
            }
        } else if (tcb->reo_persist) {
            tcb->reo_persist--;
        }
    } else if (tcb->sack_recovery) {
        if (tcb->undo_on && tcb->ack_original && tcp_resent_out(tcb) == 0) {
            tcp_undo(tcb);
            tcb->recovering = 0;
            tcb->sack_recovery = 0;
            tcb->lost_high = tcb->snd_una;
            net_mib.tcp_partial_undo++;
        }
    } else if (tcb->recovering == TCP_RECOVER_RTO && may) {
        tcp_undo(tcb);
        net_mib.tcp_loss_undo++;
        if (tcb->sack_ok) {
            tcb->recovering = 0;
        } else {
            tcb->retx_nxt = tcb->recover; /* nothing more goes again */
        }
    }
}

/**
 * Find the report of data received twice in the acknowledgement `data`,
 * whose header is `hdr_len` bytes and which acknowledges `ack`: the first
 * SACK block when it lies below `ack`, for which this returns 1, or inside
 * the second, 2, with the block in `*start` and `*end`; 0 when it has none.
 */
static int tcp_dsack_find(const uint8_t *data, uint16_t hdr_len, uint32_t ack, uint32_t *start,
                          uint32_t *end)
{
    uint16_t i = TCP_HDR_SIZE;

    while (i < hdr_len && data[i] != TCP_OPT_END && data[i] != TCP_OPT_SACK) {
        if (data[i] == TCP_OPT_NOP) {
            i++;
        } else if (i + 1u >= hdr_len || data[i + 1] < 2) {
            return 0;
        } else {
            i = (uint16_t)(i + data[i + 1]);
        }
    }
    if (i + 1u >= hdr_len || data[i] != TCP_OPT_SACK || data[i + 1] < 10 ||
        i + data[i + 1] > hdr_len) {
        return 0;
    }
    *start = read32be(data + i + 2);
    *end = read32be(data + i + 6);
    if ((int32_t)(*start - ack) < 0) {
        return 1;
    }
    return data[i + 1] >= 18 && (int32_t)(*end - read32be(data + i + 14)) <= 0 &&
                   (int32_t)(*start - read32be(data + i + 10)) >= 0
               ? 2
               : 0;
}

/**
 * Take back the cut of the last recovery of `tcb` once the peer has
 * reported every segment sent again as received twice (`undo_retrans` 0),
 * as Linux's tcp_try_undo_dsack does, counted in TCPDSACKUndo: outside a
 * recovery, and in a SACK recovery with no hole left to send, which it
 * ends. The steps of the reordering window last a recovery more.
 */
static void tcp_dsack_undo(struct tcb *tcb)
{
    if (!tcb->undo_on || tcb->undo_retrans != 0) {
        return;
    }
    if (tcb->recovering &&
        (!tcb->sack_recovery ||
         (tcb->sack_count != 0 && (int32_t)(tcb->retx_nxt - tcp_lost_end(tcb)) < 0))) {
        return;
    }
    tcp_undo(tcb);
    net_mib.tcp_dsack_undo++;
    if (tcb->reo_persist < TCP_RACK_RECOVERY_THRESH) {
        tcb->reo_persist++;
    }
    if (tcb->recovering) {
        tcb->recovering = 0;
        tcb->sack_recovery = 0;
        tcb->recover = tcb->snd_una - 1u;
    }
}

/**
 * Take the report of the acknowledgement `data`, whose header is `hdr_len`
 * bytes and which acknowledges `ack`, that the peer received data twice
 * (D-SACK, RFC 2883), as Linux's tcp_check_dsack and tcp_dsack_seen take
 * it: the first SACK block when it lies below `ack`, counted in
 * TCPDSACKRecv, or inside the second, in TCPDSACKOfoRecv. One longer than
 * the peer's largest window, or of more segments than were ever sent
 * again, is passed over. On a path seen to reorder it asks for a step of
 * the reordering window (`dsack_seen`). One of data acknowledged before,
 * past where the last recovery began, takes its segments off those sent
 * again (`undo_retrans`); when none is left the recovery's cut was
 * needless and is taken back (`tcp_dsack_undo`). Returns 1 for such a
 * report.
 */
static int tcp_dsack_take(struct tcb *tcb, const uint8_t *data, uint16_t hdr_len, uint32_t ack)
{
    uint32_t start = 0, end = 0, segs;
    int which;

    if (!tcb->sack_ok) {
        return 0;
    }
    which = tcp_dsack_find(data, hdr_len, ack, &start, &end);
    if (which == 0) {
        return 0;
    }
    if (which == 1) {
        net_mib.tcp_dsack_recv++;
    } else {
        net_mib.tcp_dsack_ofo_recv++;
    }
    if ((int32_t)(end - start) <= 0 || end - start > tcb->snd_wnd_max) {
        return 1;
    }
    segs = (end - start + tcb->snd_mss - 1u) / tcb->snd_mss;
    tcb->dsack_dups += segs;
    if (tcb->dsack_dups > tcb->retransmits) {
        return 1;
    }
    if (tcb->reord_seen) {
        tcb->dsack_seen = 1;
    }
    if (tcb->undo_on && tcb->undo_retrans > 0 && (int32_t)(end - tcb->snd_una) <= 0 &&
        (int32_t)(end - tcb->undo_marker) > 0) {
        tcb->undo_retrans =
            (uint32_t)tcb->undo_retrans > segs ? tcb->undo_retrans - (int32_t)segs : 0;
        tcp_dsack_undo(tcb);
    }
    return 1;
}

/**
 * Step the reordering window of `tcb` at an acknowledgement of new data up
 * to `ack`, as Linux's tcp_rack_update_reo_wnd does: a report of data
 * received twice (`dsack_seen`) adds a step, once a round trip, since one
 * that comes before the data sent at the last step is acknowledged counts
 * for nothing, and the steps then last TCP_RACK_RECOVERY_THRESH recoveries;
 * with none left the window is one step again.
 */
static void tcp_reo_step(struct tcb *tcb, uint32_t ack)
{
    if (tcb->reo_adjust_on && (int32_t)(ack - tcb->reo_adjust_end) <= 0) {
        tcb->dsack_seen = 0;
    }
    if (tcb->dsack_seen) {
        if (tcb->reo_steps < 255) {
            tcb->reo_steps++;
        }
        tcb->dsack_seen = 0;
        tcb->reo_adjust_on = 1;
        tcb->reo_adjust_end = tcb->snd_nxt;
        tcb->reo_persist = TCP_RACK_RECOVERY_THRESH;
    } else if (!tcb->reo_persist) {
        tcb->reo_steps = 1;
    }
}

/**
 * After a timeout, send the unacknowledged data again from `retx_nxt` up to
 * `recover`, as far as the windows allow with the bytes sent again counted
 * as the bytes in flight: everything else in flight is presumed lost (RFC
 * 5681, section 3.1). Each acknowledgement grows the congestion window and
 * comes back here through tcp_pump, so data lost in a burst is on the wire
 * again within a few round trips, one segment, then two, then four, rather
 * than one segment per timeout. A window with no room stops it; a zero
 * window is probed from the acknowledgement path. Returns 1 when the driver
 * refused a segment, which the next tick sends again.
 */
static int tcp_recover_send(struct tcb *tcb)
{
    while (tcb->recovering == TCP_RECOVER_RTO && (int32_t)(tcb->retx_nxt - tcb->recover) < 0) {
        uint32_t window = tcb->snd_wnd;
        uint32_t out = tcb->retx_nxt - tcb->snd_una;
        int n;

        if (tcb->cwnd < window)
            window = tcb->cwnd;
        if (out >= window) {
            return 0;
        }
        n = tcp_resend(tcb, tcb->retx_nxt, window - out);
        if (n < 0) {
            return 1;
        }
        if (n == 0) {
            return 0;
        }
        tcb->retx_nxt += (uint32_t)n;
    }
    return 0;
}

/**
 * In a SACK recovery, send again the holes judged lost (`tcp_lost_end`),
 * from `retx_nxt`, while the pipe leaves a segment's room
 * in the congestion window (RFC 6675, section 5, step (C)), each counted
 * in TCPFastRetrans. The first, owed while `fast_pending` is set, goes
 * whatever the pipe holds (step (4.3)). `retx_nxt` moves only past what the
 * driver took. Returns 1 when the driver refused a segment, which the
 * next tick sends again, else 0.
 */
static int tcp_sack_send(struct tcb *tcb)
{
    while (tcb->recovering == TCP_RECOVER_FAST && tcb->sack_recovery && tcb->sack_count != 0) {
        const struct tcp_range *r = tcp_sack_of(tcb);
        uint32_t high = tcp_lost_end(tcb);
        uint32_t seq = tcb->retx_nxt, hole_end = high, pipe = tcp_pipe(tcb), i;
        int n;

        if ((int32_t)(seq - tcb->snd_una) < 0) {
            seq = tcb->snd_una;
        }
        i = tcp_sack_find(tcb, seq);
        if (i < tcb->sack_count && (int32_t)(seq - r[i].start) >= 0) {
            seq = r[i].end;
            i++;
        }
        if (i < tcb->sack_count && (int32_t)(r[i].start - high) < 0) {
            hole_end = r[i].start;
        }
        if ((int32_t)(seq - high) >= 0 || (!tcb->fast_pending && pipe + tcb->snd_mss > tcb->cwnd)) {
            return 0;
        }
        n = tcp_resend(tcb, seq, hole_end - seq);
        if (n < 0) {
            return 1;
        }
        tcb->fast_pending = 0;
        if (n == 0) {
            return 0;
        }
        net_mib.tcp_fast_retrans++;
        tcb->retx_nxt = seq + (uint32_t)n;
    }
    return 0;
}

/**
 * Begin recovery after a timeout (RFC 5681, section 3.1): the threshold is
 * half of what was in flight, at least two segments; the congestion window
 * is one segment; the resend starts at the oldest unacknowledged byte. The
 * threshold is cut once for a window of data, as Linux's tcp_enter_loss
 * cuts it: a timeout inside a fast recovery, which has cut it for the same
 * loss, and a second timeout in a row leave it, so that a resend lost in a
 * recovery costs the timeout and not half the rate again. After a timeout's
 * recovery that made progress the flight is the congestion window, since
 * the data beyond it was presumed lost when that recovery began. No round-trip
 * sample is taken from data sent again (Karn's algorithm). The SACK
 * ranges are forgotten (RFC 2018, section 8). The caller has doubled the
 * timeout, and it is restarted here.
 */
static void tcp_enter_rto_recovery(struct tcb *tcb)
{
    uint32_t sent_end = tcb->snd_una + (tcb->send_head - tcb->send_ack);
    uint32_t flight = tcb->recovering ? tcb->cwnd : sent_end - tcb->snd_una;
    uint32_t new_ss = flight / 2u;

    tcp_probe_end_lost(tcb);
    if (new_ss < 2u * tcb->snd_mss)
        new_ss = 2u * tcb->snd_mss;
    if (!tcb->recovering || (tcb->recovering == TCP_RECOVER_RTO && tcb->rto_backoff <= 1)) {
        tcp_undo_begin(tcb);
        tcb->ssthresh = new_ss;
    }
    tcb->cwnd = tcb->snd_mss;
    tcp_sack_forget(tcb);
    tcb->sack_recovery = 0;
    tcb->sack_stale = 1;
    tcb->sack_stale_end = sent_end;
    tcb->hs_found = 0; /* the slow start that follows may end by the round trip too */
    tcb->hs_on = 0;
    tcb->hs_min_us = 0;
    tcb->reo_due = 0;
    tcb->rack_advanced = 0;
    tcb->fast_pending = 0; /* the resend below begins with that hole */
    tcb->recovering = TCP_RECOVER_RTO;
    tcb->recover = sent_end;
    tcb->retx_nxt = tcb->snd_una;
    tcb->dup_acks = 0;
    tcb->rtt_start = 0;
    (void)tcp_recover_send(tcb);
    tcb->rto_due = tcp_due(tcb, tcb->rto);
}

/**
 * Begin recovery at the third duplicate acknowledgement of a peer that
 * reported no ranges, or once data that a peer with ranges does not hold is
 * lost by its time, below `lost_high`, which the caller has set
 * (`tcp_rack_detect`; RFC 5681, section 3.2; RFC 6582; RFC 6675; RFC
 * 8985): the segment the peer keeps asking for is sent
 * again at once, without waiting for the timer, and a resend the driver
 * refuses is owed in `fast_pending`; the threshold is half of what is in
 * flight, at least two segments. Without SACK ranges the congestion window
 * is the threshold plus the three segments the duplicates say have left
 * the network, each further duplicate adds a segment, and a partial
 * acknowledgement sends the next hole again (counted in TCPRenoRecovery).
 * With them it is the threshold, and the holes judged lost go
 * again, the first at once and the others as the pipe leaves room
 * (`tcp_sack_send`, which also owes a refused one), new data after them
 * (TCPSackRecovery). Each resend counts in TCPFastRetrans. The
 * acknowledgement of everything sent before the loss ends the recovery at
 * the threshold.
 */
static void tcp_enter_fast_recovery(struct tcb *tcb)
{
    uint32_t sent_end = tcb->snd_una + (tcb->send_head - tcb->send_ack);
    uint32_t new_ss = (sent_end - tcb->snd_una) / 2u;
    int n;

    tcp_probe_end_lost(tcb);
    if (new_ss < 2u * tcb->snd_mss)
        new_ss = 2u * tcb->snd_mss;
    tcp_undo_begin(tcb);
    tcb->ssthresh = new_ss;
    tcb->recovering = TCP_RECOVER_FAST;
    tcb->recover = sent_end;
    tcb->rtt_start = 0;
    tcb->sack_recovery = tcb->sack_ok && tcb->sack_count != 0;
    if (tcb->sack_recovery) {
        net_mib.tcp_sack_recovery++;
        tcb->cwnd = new_ss;
        tcb->fast_pending = 1;
        tcb->retx_nxt = tcb->snd_una;
        (void)tcp_sack_send(tcb);
        return;
    }
    net_mib.tcp_reno_recovery++;
    n = tcp_resend(tcb, tcb->snd_una, tcb->snd_mss);
    tcb->fast_pending = n < 0;
    net_mib.tcp_fast_retrans += n > 0;
    tcb->cwnd = new_ss + TCP_DUP_ACKS * tcb->snd_mss;
}

/** The run of the send history of `tcb` that holds the byte before `end`,
 * or NULL when it has none. */
static const struct tcp_sent_run *tcp_sent_of(struct tcb *tcb, uint32_t end)
{
    const struct tcp_sent_run *run = tcp_sent(tcb);
    uint32_t i;

    for (i = 0; i < tcb->sent_runs; i++) {
        if ((int32_t)(run[i].end - end) >= 0) {
            return &run[i];
        }
    }
    return NULL;
}

/**
 * Take a round trip of `us` microseconds as the least of `tcb` when it is,
 * or when the least is older than TCP_MIN_RTT_WLEN, as Linux's
 * tcp_update_rtt_min keeps the least of a window of time.
 */
static void tcp_min_rtt(struct tcb *tcb, uint32_t us)
{
    if (us == 0) {
        us = 1;
    }
    if (tcb->min_rtt_us == 0 || us <= tcb->min_rtt_us ||
        TCP_NOW() - tcb->min_rtt_at > TCP_MIN_RTT_WLEN) {
        tcb->min_rtt_us = us;
        tcb->min_rtt_at = TCP_NOW();
    }
}

/**
 * Note that a segment of `tcb` came late: data from `low` on, never sent
 * again, was delivered after data sent later, as Linux's
 * tcp_check_sack_reordering notes it. `una` is `snd_una` as the
 * acknowledgement leaves it. The distance to the start of the highest
 * segment the peer holds, or to `una` when it holds none past it, becomes
 * the connection's `reordering` when it is more, and `ts` says which
 * counter takes the event: TCPTSReorder for one told by an echoed
 * timestamp, TCPSACKReorder otherwise.
 */
static void tcp_reordering(struct tcb *tcb, uint32_t low, uint32_t una, int ts)
{
    uint32_t mss = tcb->snd_mss, fack = una, metric;

    if (tcb->sack_count != 0) {
        const struct tcp_range *last = &tcp_sack_of(tcb)[tcb->sack_count - 1];

        if ((int32_t)(last->end - una) > 0) {
            fack = last->end - mss;
            if ((int32_t)(fack - last->start) < 0) {
                fack = last->start;
            }
        }
    }
    if ((int32_t)(low - fack) >= 0 || mss == 0) {
        return;
    }
    metric = (fack - low + mss - 1u) / mss;
    if (metric > tcb->reordering) {
        tcb->reordering = (uint16_t)(metric < TCP_MAX_REORDERING ? metric : TCP_MAX_REORDERING);
    }
    tcb->reord_seen++;
    if (ts) {
        net_mib.tcp_ts_reorder++;
    } else {
        net_mib.tcp_sack_reorder++;
    }
}

/**
 * Whether the acknowledgement `seg` of new data answers a first send and
 * not the recovery's retransmission, as Linux's tcp_packet_delayed tells
 * it: it echoes a timestamp of this side's older than the first
 * retransmission's (`retx_ts`), or nothing was sent again yet.
 */
static int tcp_ack_of_original(const struct tcb *tcb, const struct tcp_seg *seg)
{
    if (!tcb->retx_ts_on) {
        return 1;
    }
    return tcb->ts_ok && seg->has_ts && seg->ts_ecr != 0 &&
           (int32_t)(seg->ts_ecr - tcb->retx_ts) < 0;
}

/**
 * Take the bytes of `tcb` from `a` up to `b` as delivered now, at `now` on
 * the microsecond clock, and for the first time (`tcp_deliv_part`).
 * What was sent again is left out: in a recovery, the bytes below
 * `retx_nxt`.
 */
static void tcp_rack_part(struct tcb *tcb, uint32_t a, uint32_t b, uint32_t now,
                          struct tcp_late *order)
{
    const struct tcp_sent_run *first, *last;

    if (tcb->recovering && (int32_t)(a - tcb->retx_nxt) < 0) {
        a = tcb->retx_nxt;
    }
    if ((int32_t)(b - a) <= 0) {
        return;
    }
    first = tcp_sent_of(tcb, a + 1u);
    last = tcp_sent_of(tcb, b);
    if (!first || !last) {
        return;
    }
    tcp_min_rtt(tcb, now - first->us);
    tcb->rack_advanced = 1;
    tcb->rack_rtt_us = now - last->us;
    if (!tcb->rack_on || (int32_t)(last->us - tcb->rack_us) > 0 ||
        (last->us == tcb->rack_us && (int32_t)(b - tcb->rack_end) > 0)) {
        tcb->rack_on = 1;
        tcb->rack_us = last->us;
        tcb->rack_end = b;
    }
    if ((int32_t)(a - order->fack) < 0 && (!order->late || (int32_t)(a - order->low) < 0)) {
        order->late = 1;
        order->low = a;
    }
}

/**
 * Begin to tell what an acknowledgement delivers on `tcb`, before its
 * ranges and its number are taken: `d` notes `snd_una` and the start of
 * the highest segment the peer holds so far, by which a part is late. A
 * connection without SACK, and one in a recovery without ranges or after
 * a timeout, where all in flight may have been sent again, judges none.
 */
static void tcp_deliv_begin(const struct tcb *tcb, struct tcp_deliv *d)
{
    d->una = tcb->snd_una;
    d->now = 0;
    d->timed = 0;
    d->on = tcb->sack_ok && !(tcb->recovering && !tcb->sack_recovery);
    d->order.late = 0;
    d->order.low = 0;
    d->order.fack = tcb->snd_una;
    if (tcb->sack_ok && tcb->sack_count != 0) {
        const struct tcp_range *last = &tcp_sack_of(tcb)[tcb->sack_count - 1];

        d->order.fack = last->end - tcb->snd_mss;
        if ((int32_t)(d->order.fack - last->start) < 0) {
            d->order.fack = last->start;
        }
    }
}

/**
 * Take the bytes of `tcb` from `a` up to `b`, which no range held and no
 * acknowledgement covered before, as delivered by the acknowledgement of
 * `d` (`tcp_rack_part`). The first part reads the microsecond clock, once
 * for the acknowledgement (`ack_us`), and `tcp_rack_detect` judges by the
 * same reading.
 */
static void tcp_deliv_part(struct tcb *tcb, struct tcp_deliv *d, uint32_t a, uint32_t b)
{
    if (!d->on) {
        return;
    }
    if (!d->timed) {
        d->timed = 1;
        d->now = tcb->ack_us = timer_now_us();
    }
    tcp_rack_part(tcb, a, b, d->now, &d->order);
}

/**
 * End the telling of what the acknowledgement `seg` delivered on `tcb`, a
 * connection with SACK: the ranges it reported were told as they were
 * taken (`tcp_sack_add`), and here the bytes from `d->una` to `una`,
 * which it acknowledges, less those a range held. The caller has taken
 * the ranges and not yet the acknowledgement, so the send history and the
 * ranges below `una` still have every byte. Of what was never sent again,
 * the part sent last becomes the mark the losses are judged by (`rack_us`,
 * `rack_end`), its round trip the one they wait (`rack_rtt_us`), as
 * Linux's tcp_rack_advance keeps them; and a part below the highest
 * segment the peer held before says that it came late (`tcp_reordering`),
 * as in Linux's tcp_sacktag_one and tcp_clean_rtx_queue. So does, in a
 * SACK recovery, an acknowledgement short of its end that answers a first
 * send (`tcp_ack_of_original`), as in tcp_try_undo_partial. Data sent
 * again tells neither, since which send was delivered is not known: all
 * of it in a recovery without ranges or after a timeout, and the holes
 * below `retx_nxt` in one with them. Ranges that are not all the peer
 * reported (`sack_stale`) tell no order.
 */
static void tcp_deliv_end(struct tcb *tcb, struct tcp_deliv *d, uint32_t una,
                          const struct tcp_seg *seg)
{
    const struct tcp_range *r = tcp_sack_of(tcb);
    uint32_t at = d->una, i;

    if (!d->on) {
        return;
    }
    for (i = 0; (int32_t)(at - una) < 0; i++) {
        if (i >= tcb->sack_count || (int32_t)(r[i].start - una) >= 0) {
            tcp_deliv_part(tcb, d, at, una);
            break;
        }
        tcp_deliv_part(tcb, d, at, r[i].start);
        if ((int32_t)(r[i].end - at) > 0) {
            at = r[i].end;
        }
    }
    if (tcb->sack_stale) {
        return;
    }
    if (d->order.late) {
        tcp_reordering(tcb, d->order.low, una, 0);
    } else if (tcb->sack_recovery && una != d->una && (int32_t)(una - tcb->recover) < 0 &&
               tcb->retx_ts_on && tcp_ack_of_original(tcb, seg)) {
        tcp_reordering(tcb, d->una, una, 1);
    }
}

/**
 * The time a segment of `tcb` may come late before it counts as lost, in
 * microseconds, as Linux's tcp_rack_reo_wnd gives it: none while the path
 * was never seen to reorder and a recovery runs or the peer holds
 * `reordering` segments past a hole, which is the rule of the duplicate
 * acknowledgements; otherwise a quarter of the least round trip, times
 * `reo_steps`, and the smoothed round trip at most.
 */
static uint32_t tcp_reo_wnd(const struct tcb *tcb)
{
    uint32_t srtt = tcb->srtt_us >> 3, wnd;

    if (!tcb->reord_seen && (tcb->recovering || tcp_sacked_below(tcb, tcb->snd_nxt) >
                                                    (tcb->reordering - 1u) * tcb->snd_mss)) {
        return 0;
    }
    if (tcb->min_rtt_us == 0) {
        return srtt;
    }
    wnd = (tcb->min_rtt_us >> 2) * tcb->reo_steps;
    return wnd < srtt ? wnd : srtt;
}

/**
 * Judge which data of `tcb` is lost by its time, after a delivery
 * (`rack_advanced`) or, with `timer`, when the reordering timer ran, as
 * Linux's tcp_rack_detect_loss does: bytes the peer does not hold, sent
 * before the data delivered that was sent last (`rack_us`, and at the same
 * microsecond those below `rack_end`), are lost once the round trip of the
 * last delivery and the reordering window (`tcp_reo_wnd`) have passed since
 * their send. The send history gives the time of a first send only, so
 * holes already judged, below `lost_high` in a recovery, are left to it
 * and to the timeout. Data newly lost begins a SACK recovery, or goes
 * again in the one under way; data that has not waited long enough is
 * judged again by the reordering timer, a tick past its time. Nothing is
 * judged without ranges, in a recovery that has none, or after a timeout,
 * which sends everything again. Returns 1 when it began a recovery, which
 * has sent what it could, else 0.
 */
static int tcp_rack_detect(struct tcb *tcb, int timer)
{
    const struct tcp_sent_run *run = tcp_sent(tcb);
    uint32_t now, reo_wnd, from, lost, high, prev, wait = 0, i;

    if (timer) {
        tcb->reo_due = 0;
    } else if (!tcb->rack_advanced) {
        return 0;
    }
    tcb->rack_advanced = 0;
    if (!tcb->sack_ok || !tcb->rack_on || tcb->sack_count == 0 ||
        (tcb->recovering && !tcb->sack_recovery) || tcb->state < TCP_ESTABLISHED) {
        tcb->reo_due = 0;
        return 0;
    }
    now = timer ? timer_now_us() : tcb->ack_us;
    reo_wnd = tcp_reo_wnd(tcb);
    high = tcp_sack_of(tcb)[tcb->sack_count - 1].end;
    from = tcb->sack_recovery ? tcp_lost_end(tcb) : tcb->snd_una;
    lost = from;
    prev = tcb->snd_una;
    for (i = 0; i < tcb->sent_runs; prev = run[i].end, i++) {
        uint32_t start = prev, end = run[i].end, age = now - run[i].us;

        if ((int32_t)(tcb->rack_us - run[i].us) < 0) {
            break;
        }
        if (run[i].us == tcb->rack_us && (int32_t)(end - tcb->rack_end) > 0) {
            end = tcb->rack_end;
        }
        if ((int32_t)(end - high) > 0) {
            end = high;
        }
        if ((int32_t)(start - from) < 0) {
            start = from;
        }
        if ((int32_t)(end - start) <= 0 || tcp_sack_holds(tcb, start, end)) {
            continue;
        }
        if (age >= tcb->rack_rtt_us + reo_wnd) {
            lost = end;
        } else if (tcb->rack_rtt_us + reo_wnd - age > wait) {
            wait = tcb->rack_rtt_us + reo_wnd - age;
        }
    }
    tcb->reo_due = wait ? tcp_due(tcb, (wait + TICK_US - 1u) / TICK_US + 1u) : 0;
    if (lost == from) {
        return 0;
    }
    tcb->lost_high = lost;
    if (!tcb->recovering) {
        tcp_enter_fast_recovery(tcb);
        return 1;
    }
    return 0;
}

/** Whether `seq` was sent on the connection `tcb` and is unacknowledged, as
 * `tcp_in_flight` says. */
static int tcp_seq_in_flight(const struct tcb *tcb, uint32_t seq)
{
    return tcb->in_use && tcb->state >= TCP_ESTABLISHED && (int32_t)(seq - tcb->snd_una) >= 0 &&
           (int32_t)(seq - tcb->snd_nxt) < 0;
}

/** A call that has the socket does not keep the answer waiting: it moves
 * `snd_nxt` alone, and what is in flight before stays so, as Linux's
 * tcp_v4_err reads the two of a socket a user owns. */
int tcp_in_flight(net_addr_t local_ip, uint16_t local_port, net_addr_t remote_ip,
                  uint16_t remote_port, uint32_t seq)
{
    struct tcb *tcb = tcp_find(local_ip, local_port, remote_ip, remote_port);
    uint32_t flags;
    int in_flight;

    if (!tcb) {
        return 0;
    }
    flags = socket_lock_spin(tcb->sk);
    in_flight = tcp_seq_in_flight(tcb, seq);
    socket_unlock_spin(tcb->sk, flags);
    tcb_put(tcb);
    return in_flight;
}

/** Take a router's report that a segment of `tcb` did not fit a link of `mtu`
 * bytes, as `tcp_path_mtu` describes. */
static void tcp_take_mtu(struct tcb *tcb, uint16_t mtu)
{
    uint32_t hdrs = IP_HDR_SIZE + TCP_HDR_SIZE + tcp_ts_space(tcb);
    uint32_t mss = mtu > hdrs ? mtu - hdrs : 0;

    if (mss < tcp_mss_floor(tcb)) {
        mss = tcp_mss_floor(tcb);
    }
    if (mss < tcb->mss_max) {
        tcb->mss_max = (uint16_t)mss;
    }
    if (mss < tcb->mss_hi) {
        tcb->mss_hi = (uint16_t)mss;
    }
    if (mss >= tcb->snd_mss) {
        return;
    }
    klog(KLOG_INFO, "tcp", "path mtu: %d to port %d: segments of %d bytes", (int)mtu,
         (int)tcb->remote_port, (int)mss);
    tcb->snd_mss = (uint16_t)mss;
    tcp_enter_rto_recovery(tcb);
}

void tcp_path_mtu(uint32_t local_ip, uint32_t remote_ip, uint16_t local_port, uint16_t remote_port,
                  uint32_t seq, uint16_t mtu)
{
    struct tcb *tcb = tcp_find(net_addr4(local_ip), local_port, net_addr4(remote_ip), remote_port);
    uint32_t flags;

    if (!tcb) {
        return;
    }
    flags = socket_lock_spin(tcb->sk);
    if (tcp_seq_in_flight(tcb, seq)) {
        if (!sock_owned(&tcb->sk->lock)) {
            tcp_take_mtu(tcb, mtu);
        } else {
            if (!(tcb->late_work & TCP_WORK_MTU) || mtu < tcb->late_mtu) {
                tcb->late_mtu = mtu;
            }
            tcp_put_off(tcb, TCP_WORK_MTU);
        }
    }
    socket_unlock_spin(tcb->sk, flags);
    tcb_put(tcb);
}

/**
 * Send what a connection can: first the hole a fast recovery without SACK
 * ranges owes when the driver refused its resend (`fast_pending`), then the
 * holes a SACK recovery sends again (`tcp_sack_send`) or the data a timeout's
 * recovery sends again, then new data. Returns 1 when the driver refused a
 * segment.
 */
static int tcp_send_more(struct tcb *tcb)
{
    if (tcb->fast_pending && !tcb->sack_recovery) {
        if (tcp_resend(tcb, tcb->snd_una, tcb->snd_mss) < 0) {
            return 1;
        }
        tcb->fast_pending = 0;
        net_mib.tcp_fast_retrans++;
    }
    if (tcp_sack_send(tcb) || tcp_recover_send(tcb)) {
        return 1;
    }
    return tcp_output(tcb);
}

/**
 * Send queued data, and once the send ring has drained, the FIN a close or
 * a shutdown left pending, which moves ESTABLISHED to FIN_WAIT_1 and
 * CLOSE_WAIT to LAST_ACK. A close so completes even when its data did not
 * fit in one window: the acknowledgements open the window, send more data,
 * and send the FIN after the last byte.
 */
static void tcp_pump(struct tcb *tcb)
{
    (void)tcp_send_more(tcb);

    if (tcb->fin_pending && tcb->send_head == tcb->send_tail) {
        tcb->fin_pending = 0;
        tcp_send_flags(tcb, TCP_FIN | TCP_ACK);
        if (tcb->state == TCP_ESTABLISHED) {
            tcb->state = TCP_FIN_WAIT_1;
        } else if (tcb->state == TCP_CLOSE_WAIT) {
            tcb->state = TCP_LAST_ACK;
        }
    }
}

uint32_t tcp_send_room(const struct tcb *tcb)
{
    uint32_t limit = tcp_snd_limit(tcb->sk), queued = tcb->send_tail - tcb->send_ack;
    uint32_t room = queued < limit ? limit - queued : 0;

    return tcb->mem_due != 0 ? tcp_buf_ready(&tcb->send, tcb->send_tail, room) : room;
}

/**
 * Have blocks for the `n` bytes a send puts at the end of the send ring of
 * `tcb`, and return how many of them have one. When memory is refused the rest
 * waits, as in Linux's sk_stream_wait_memory: the buffer is made smaller
 * (`tcp_snd_moderate`), and its room is what its blocks hold until an
 * acknowledgement or the tick `mem_due`.
 */
static uint32_t tcp_send_back(struct tcb *tcb, uint32_t n)
{
    uint32_t queued = tcb->send_tail - tcb->send_ack, most = n;

    if (!tcp_buf_extend(&tcb->send, tcb->send_ack, queued + n)) {
        most = tcp_buf_reach(&tcb->send) - queued;
    }
    most = tcp_buf_back(&tcb->send, tcb->send_tail, most < n ? most : n);
    if (most < n) {
        uint32_t flags = net_enter();

        tcp_snd_moderate(tcb, queued + most);
        tcb->mem_due = tcp_due(tcb, TCP_MEM_TICKS);
        socket_publish(tcb->sock);
        net_unlock(flags);
    }
    return most;
}

/** Copy `n` bytes from the user buffer `buf` into the send ring of `tcb` at the
 * count `at`, a block at a time. Returns the bytes copied, fewer when a page of
 * the buffer cannot be read. */
static uint32_t ring_from_user(struct tcb *tcb, uint32_t at, const uint8_t __user *buf, uint32_t n)
{
    uint32_t done = 0;

    while (done < n) {
        uint32_t run = n - done, left;
        uint8_t *to = tcp_buf_run(&tcb->send, at + done, &run);

        left = (uint32_t)copy_from_user_left(to, buf + done, run);
        done += run - left;
        if (left != 0) {
            break;
        }
    }
    return done;
}

/** The bytes go in steps of TCP_OUTPUT_MAX, each copied before its bracket,
 * since the copy may sleep for a page: only the caller, which has the socket,
 * moves `send_tail`, and nobody reads the ring past it. */
int tcp_send(struct socket *sock, const uint8_t __user *buf, int len, int urgent)
{
    struct tcb *tcb;
    uint32_t n, room, flags, done = 0, step, got;

    if (!sock || !sock->tcb || len < 0) {
        return -1;
    }
    tcb = sock->tcb;
    if ((tcb->state != TCP_ESTABLISHED && tcb->state != TCP_CLOSE_WAIT) || tcb->fin_pending ||
        (sock->shutdown & SOCK_SEND_SHUTDOWN)) {
        return tcb->state == TCP_SYN_SENT || tcb->state == TCP_SYN_RCVD ? TCP_SEND_CONNECTING : -1;
    }

    room = tcp_send_room(tcb);
    n = (uint32_t)len < room ? (uint32_t)len : room;
    if (n == 0) {
        return 0;
    }
    n = tcp_send_back(tcb, n);
    if (n == 0) {
        return 0;
    }
    do {
        step = n - done < TCP_OUTPUT_MAX ? n - done : TCP_OUTPUT_MAX;
        got = ring_from_user(tcb, tcb->send_tail, buf + done, step);
        if (got == 0) {
            break;
        }
        done += got;
        flags = net_enter();
        tcb->send_tail += got;
        if ((done == n || got < step) &&
            (urgent == TCP_SEND_URGENT ||
             (urgent == TCP_SEND_URGENT_SHORT && done < (uint32_t)len))) {
            tcb->snd_up = tcb->snd_nxt + (tcb->send_tail - tcb->send_head);
        }
        tcp_output(tcb);
        socket_publish(sock);
        net_unlock(flags);
    } while (done < n && got == step);
    return done != 0 ? (int)done : -EFAULT;
}

void tcp_push(struct socket *sock, int force)
{
    uint32_t flags = net_enter();
    struct tcb *tcb = sock ? sock->tcb : NULL;

    if (tcb && (tcb->state == TCP_ESTABLISHED || tcb->state == TCP_CLOSE_WAIT)) {
        tcb->push_once = (uint8_t)(force != 0);
        (void)tcp_send_more(tcb);
        tcb->push_once = 0;
    }
    net_unlock(flags);
}

/**
 * The span used to choose an offset, count probes and subtract on wrapping
 * in a TCP port search over the packed `range`. As in Linux 6.12, the span
 * is rounded down to an even count unless it is 1. The search wraps at
 * the range's unrounded exclusive upper bound.
 */
static uint32_t tcp_port_span(uint32_t range)
{
    uint32_t span = NET_PORT_HIGH(range) + 1u - NET_PORT_LOW(range);

    return span > 1u ? span & ~1u : span;
}

/**
 * A port of the ephemeral range that no block and no bound stream socket
 * holds, or 0 when none is free: Linux's inet_csk_find_open_port, which
 * starts at a random place and tries the ports of that odd offset from the
 * range's low end first, then the even ones, leaving the even ones to
 * `tcp_connect_port`. The place is a keyed hash of a count of the
 * searches, which no host off the machine can predict. The caller holds
 * `tcp_table_lock`.
 */
static uint16_t tcp_free_port(void)
{
    net_addr_t none = net_addr4(0), count;
    uint32_t range = net_port_range;
    uint32_t low = NET_PORT_LOW(range), high = NET_PORT_HIGH(range) + 1u;
    uint32_t span = tcp_port_span(range), offset, i, port;

    tcp_isn_key();
    count = net_addr4(bind_searches++);
    offset = (tcp_tuple_hash(&none, &count, 0, 0) % span) | 1u;
    for (;;) {
        port = low + offset;
        for (i = 0; i < span; i += 2, port += 2) {
            if (port >= high) {
                port -= span;
            }
            if (port_fixed[port] == 0 && port_auto[port] == 0) {
                return (uint16_t)port;
            }
        }
        if (!(offset & 1u)) {
            return 0;
        }
        offset--;
    }
}

/** Whether `a` and `b` are one address, their IPv6 scopes compared unless
 * `bound`: a connection bound to a card is on that card's link whatever
 * scope it connected with, as Linux compares the binding, not a scope. */
static int tcp_addr_is(net_addr_t a, net_addr_t b, int bound)
{
    if (bound && a.family == AF_INET6 && b.family == AF_INET6)
        return ip6_equal(a.v6, b.v6);
    return net_addr_equal(a, b);
}

/** The card a new connection to `remote_ip` bound to `ifindex`, or 0, is on
 * for `tcp_pair_in_use`, or 0 when it names none. A peer whose address a card
 * of this machine owns, whatever scope it names, is on no card, since IPv6
 * routing finds such an address before it reads the scope and its segments
 * come off the loopback backlog, which every binding takes
 * (`tcp_rx_card_ok`). Reads the cards' addresses, inside a bracket. */
static uint32_t tcp_pair_card(net_addr_t remote_ip, int ifindex)
{
    net_addr_t bare = remote_ip;

    bare.scope = 0;
    if (net_addr_local(bare) || (remote_ip.family == AF_INET6 ? ip6_is_loopback(remote_ip.v6)
                                                              : IP_IS_LOOPBACK(remote_ip.v4))) {
        return 0;
    }
    return ifindex ? (uint32_t)ifindex : remote_ip.scope;
}

/**
 * Whether a block other than a listener of the network namespace of `want`
 * has its local address, remote address and remote port, and the local port
 * `local_port`, one in TIME_WAIT included, the four that `tcp_find` matches.
 * `card` is `tcp_pair_card`'s for `want`. The caller holds `tcp_table_lock`.
 *
 * A listener, or a connection from another local address or to another peer,
 * may share the local port: `tcp_find` takes the connection that matches and
 * falls back to a listener only when none does. A block and the new connection
 * are on one card unless both name a card, by a binding or else an IPv6 peer's
 * scope, and the cards differ, as Linux compares bindings. Their addresses are
 * compared as `tcp_find` compares them: without scopes when either block is
 * bound to a card, and with them when neither is (`tcp_addr_is`).
 */
static int tcp_pair_in_use(const struct tcb *want, uint16_t local_port, uint32_t card)
{
    const struct tcb *t;
    uint32_t its;
    int bound;

    for (t = tcp_hash[tcp_hash_index(local_port, &want->remote_ip, want->remote_port)]; t;
         t = t->hash_next) {
        if (t->local_port != local_port || t->ns != want->ns ||
            t->remote_port != want->remote_port) {
            continue;
        }
        its = t->ifindex ? (uint32_t)t->ifindex : t->remote_ip.scope;
        bound = want->ifindex || t->ifindex;
        if ((!card || !its || card == its) && tcp_addr_is(t->remote_ip, want->remote_ip, bound) &&
            tcp_addr_is(t->local_ip, want->local_ip, bound)) {
            return 1;
        }
    }
    return 0;
}

/**
 * The port for the new connection `want`, whose addresses, remote port,
 * namespace and card are set, of a socket with no port, or 0 when none is free,
 * chosen as Linux's __inet_hash_connect chooses it (RFC 6056, algorithm 4). The
 * search starts where the last one to this destination ended, a keyed hash of
 * the addresses and the peer's port picking the place in `port_perturb` that
 * keeps it, tries the ports an even offset from the range's low end first, then
 * the others, and takes the first port that no listener, passive connection or
 * bound socket holds and no connection from its address has to this peer
 * already (`tcp_pair_in_use`, with `card`). So
 * ports can be shared among connections to different peers, and a block in
 * TIME_WAIT keeps its port from the next connection to its peer.
 * The place moves past the port,
 * and a little further by the hash of the chosen pair, as Linux moves it by a
 * random step, so that its next value is not plain to the peer.
 * The caller holds `tcp_table_lock`.
 */
static uint16_t tcp_connect_port(const struct tcb *want, uint32_t card)
{
    const net_addr_t *from = &want->local_ip, *dst = &want->remote_ip;
    uint32_t h = tcp_tuple_hash(from, dst, 0, want->remote_port);
    uint32_t place = h & (TCP_PERTURB_SIZE - 1u);
    uint32_t range = net_port_range;
    uint32_t low = NET_PORT_LOW(range), high = NET_PORT_HIGH(range) + 1u;
    uint32_t span = tcp_port_span(range);
    uint32_t offset = ((port_perturb[place] + (h >> 8)) % span) & ~1u;
    uint32_t i, step, port;

    for (;;) {
        port = low + offset;
        for (i = 0; i < span; i += 2, port += 2) {
            if (port >= high) {
                port -= span;
            }
            if (port_fixed[port] != 0 ||
                (port_auto[port] != 0 && tcp_pair_in_use(want, (uint16_t)port, card))) {
                continue;
            }
            step = (tcp_tuple_hash(from, dst, (uint16_t)port, want->remote_port) >> 29) * 2u;
            port_perturb[place] += (i > step ? i : step) + 2u;
            return (uint16_t)port;
        }
        offset++;
        if (!(offset & 1u) || span <= 1u) {
            return 0;
        }
    }
}

/**
 * Whether a LISTEN block has `port` at an address that meets that of `sock`:
 * either is any address (0), or both are the same one. The caller holds
 * `tcp_table_lock`.
 *
 * A block in another state does not keep a new listener off its local port,
 * `SO_REUSEADDR` changes nothing here, and a listener that shares the port
 * with `sock` by `SO_REUSEPORT` (`socket_reuseport_shares`) does not count.
 */
static int tcp_port_has_listener(const struct socket *sock, uint16_t port)
{
    const struct tcb *t;

    if (port_fixed[port] == 0) {
        return 0; /* every listener counts its port there */
    }
    for (t = tcbs; t && t != tw_first; t = t->next) {
        if (t->state == TCP_LISTEN && t->local_port == port && socket_bind_conflict(t->sk, sock) &&
            !socket_reuseport_shares(t->sk, sock)) {
            return 1;
        }
    }
    return 0;
}

/** Whether another socket keeps `sock`, whose address is set, off `port`: a
 * listener there, or a bound stream of the other family. A port the tables
 * count no holder of (`tcp_port_in_use`) has neither, so no search is made, as
 * Linux's bind table answers for a port without a bucket. The caller holds
 * `tcp_table_lock`. */
static int tcp_port_taken(const struct socket *sock, uint16_t port)
{
    return tcp_port_in_use(port) &&
           (socket_stream_conflict(sock, port) || tcp_port_has_listener(sock, port));
}

/**
 * The port is chosen or judged and counted in one hold of `tcp_table_lock`,
 * so that two binds never get one port of the ephemeral range.
 *
 * `bind` reports the collision with a listener where a server expects to hear
 * of it. The check is advisory: `tcp_listen` is what keeps a second listener
 * off a port unless the two share it by SO_REUSEPORT.
 */
int tcp_bind(struct socket *sock, net_addr_t ip, uint16_t port)
{
    net_addr_t saved = sock->local_ip;
    uint32_t flags = spin_lock_irqsave(&tcp_table_lock);
    int rc = 0;

    sock->local_ip = ip;
    if (port == 0) {
        port = tcp_free_port();
    }
    if (port == 0 || tcp_port_taken(sock, port)) {
        sock->local_ip = saved;
        rc = -EADDRINUSE;
    } else {
        tcp_port_hold(port);
        sock->port_held = port;
        sock->local_port = port;
    }
    spin_unlock_irqrestore(&tcp_table_lock, flags);
    return rc;
}

/**
 * Answer a segment that matches no connection with the reset of RFC 793.
 *
 * Without it a SYN to a closed port is lost, and the peer's `connect` waits
 * until its retransmissions give up; over loopback no other host would
 * answer. A segment with an ACK gets a reset at the sequence number it
 * acknowledged, the next the peer expects, and `seg_occupied` is not read;
 * any other gets a reset that acknowledges every sequence number the
 * segment occupied, its SYN and FIN one each, so that the peer accepts it.
 * The callers never pass a reset, since a reset is not answered with one.
 * The same reset answers a handshake that completes after its listener closed,
 * or at a full accept queue with `tcp_abort_on_overflow` on, and a
 * connection's own resets; `ifindex` is the card such a connection or
 * listener is bound to, which the reset leaves by, and 0 for none.
 */
static void tcp_send_rst_unmatched(int ifindex, net_addr_t local_ip, net_addr_t remote_ip,
                                   uint16_t local_port, uint16_t remote_port, uint8_t seg_flags,
                                   uint32_t seg_seq, uint32_t seg_ack, uint32_t seg_occupied)
{
    uint8_t flags;
    uint32_t seq, ack;

    if (seg_flags & TCP_ACK) {
        flags = TCP_RST;
        seq = seg_ack;
        ack = 0;
    } else {
        flags = TCP_RST | TCP_ACK;
        seq = 0;
        ack = seg_seq + seg_occupied;
    }

    write16be(tcp_tx_buf + 0, local_port);
    write16be(tcp_tx_buf + 2, remote_port);
    write32be(tcp_tx_buf + 4, seq);
    write32be(tcp_tx_buf + 8, ack);
    tcp_tx_buf[12] = (uint8_t)((TCP_HDR_SIZE >> 2) << 4);
    tcp_tx_buf[13] = flags;
    write16be(tcp_tx_buf + 14, 0);
    write16be(tcp_tx_buf + 16, 0);
    write16be(tcp_tx_buf + 18, 0);
    write16be(tcp_tx_buf + 16, tcp_checksum(local_ip, remote_ip, tcp_tx_buf, TCP_HDR_SIZE));
    tcp_ip_tx(NULL, local_ip, remote_ip, ifindex, TCP_HDR_SIZE);
}

void tcp_ns_gone(const struct netns *ns, const struct netns *to)
{
    struct tcb *t;
    uint32_t flags = spin_lock_irqsave(&tcp_table_lock);

    for (t = tcbs; t; t = t->next) {
        if (t->ns == ns) {
            t->ns = to;
        }
    }
    spin_unlock_irqrestore(&tcp_table_lock, flags);
}

/** Whether a segment that came by the card `ip_rx_ifindex` is for `t`: one
 * bound to a card takes only what came by it, or off the loopback backlog,
 * as Linux's socket lookup compares the binding with the arriving card. */
static int tcp_rx_card_ok(const struct tcb *t)
{
    return t->ifindex == 0 || ip_rx_ifindex == 0 || t->ifindex == ip_rx_ifindex;
}

/** Whether the block `t` is a listener of the SO_REUSEPORT group of the
 * listener `first`, as Linux's inet_reuseport_add_sock groups them: of one
 * family, IPV6_V6ONLY, card, address and port, sharing by the option
 * (`socket_reuseport_shares`). `first` is a member when it has the option. */
static int tcp_reuseport_member(const struct tcb *t, const struct tcb *first)
{
    return t->state == TCP_LISTEN && t->local_port == first->local_port && t->ns == first->ns &&
           t->family == first->family && t->ifindex == first->ifindex &&
           t->sk->v6only == first->sk->v6only && net_addr_equal(t->local_ip, first->local_ip) &&
           socket_reuseport_shares(t->sk, first->sk);
}

/**
 * The listener of the SO_REUSEPORT group of `first` that takes a SYN from
 * `remote_ip`:`remote_port` to `local_ip`, or `first` when it has no group:
 * one chosen by a keyed hash of the four, as Linux's reuseport_select_sock
 * spreads connections by reciprocal_scale, so that a SYN sent again goes
 * where the first one went. The caller holds `tcp_table_lock`.
 */
static struct tcb *tcp_reuseport_pick(struct tcb *first, net_addr_t local_ip, net_addr_t remote_ip,
                                      uint16_t remote_port)
{
    struct tcb *t;
    uint32_t n = 0, h, pick;

    if (!(first->sk->sockflags & SOCK_F_REUSEPORT)) {
        return first;
    }
    for (t = tcbs; t && t != tw_first; t = t->next) {
        n += (uint32_t)tcp_reuseport_member(t, first);
    }
    h = tcp_tuple_hash(&local_ip, &remote_ip, first->local_port, remote_port);
    pick = (uint32_t)(((uint64_t)h * n) >> 32);
    for (t = tcbs; t && t != tw_first; t = t->next) {
        if (tcp_reuseport_member(t, first) && pick-- == 0) {
            return t;
        }
    }
    return first;
}

/**
 * The LISTEN block for a SYN from `remote_ip`:`remote_port` to `local_ip`:
 * `local_port` in the network namespace `ip_ns`, or NULL. A listener bound
 * to that address comes before one bound to any; then, as Linux's
 * compute_score ranks them, one bound to a card before one that is not, and
 * one of the segment's family before a dual-stack one. Listeners that share
 * the port by SO_REUSEPORT give the SYN to one of them (`tcp_reuseport_pick`).
 * The caller holds `tcp_table_lock`. What the search reads of a listener's
 * socket, its address, its family and its options, stays in the block's `sk`
 * for as long as the block is on the list.
 */
static struct tcb *tcp_find_listener(net_addr_t local_ip, uint16_t local_port, net_addr_t remote_ip,
                                     uint16_t remote_port)
{
    struct tcb *t;
    struct tcb *best = NULL;
    int score, high = -1;

    for (t = tcbs; t && t != tw_first; t = t->next) {
        if (t->state != TCP_LISTEN || t->local_port != local_port || t->ns != ip_ns ||
            !tcp_rx_card_ok(t))
            continue;
        if (net_addr_equal(t->local_ip, local_ip))
            score = 4;
        else if (socket_address_matches(t->sk, local_ip))
            score = 0;
        else
            continue;
        score += (t->ifindex != 0) * 2 + (t->family == local_ip.family);
        if (score > high) {
            best = t;
            high = score;
        }
    }
    return best ? tcp_reuseport_pick(best, local_ip, remote_ip, remote_port) : NULL;
}

/**
 * The block in any state but LISTEN of the network namespace `ip_ns` with this
 * local address and port, remote address and remote port, from its bucket of
 * `tcp_hash`, or NULL; one bound to a card only when the segment came by it
 * (`tcp_rx_card_ok`). The caller holds `tcp_table_lock` or the bucket's lock.
 */
static struct tcb *tcp_find_conn(net_addr_t local_ip, uint16_t local_port, net_addr_t remote_ip,
                                 uint16_t remote_port)
{
    struct tcb *t = tcp_hash[tcp_hash_index(local_port, &remote_ip, remote_port)];

    while (t && !(t->local_port == local_port && t->ns == ip_ns &&
                  tcp_addr_is(t->local_ip, local_ip, t->ifindex) &&
                  tcp_addr_is(t->remote_ip, remote_ip, t->ifindex) &&
                  t->remote_port == remote_port && tcp_rx_card_ok(t))) {
        t = t->hash_next;
    }
    return t;
}

/**
 * Find the block for an incoming segment: its connection's (`tcp_find_conn`),
 * else the listener for its local address and port (`tcp_find_listener`). The
 * block is returned with a hold for the caller to put; by the time the caller
 * has its socket it may be out of the tables (`in_use`). A connection's
 * segments take their bucket's lock and no other. A segment of none looks again
 * under `tcp_table_lock`, since its connection may have been made meanwhile, or
 * the key drawn that chose the bucket.
 */
static struct tcb *tcp_find(net_addr_t local_ip, uint16_t local_port, net_addr_t remote_ip,
                            uint16_t remote_port)
{
    uint32_t i = tcp_hash_index(local_port, &remote_ip, remote_port);
    uint32_t flags = spin_lock_irqsave(TCP_BUCKET_LOCK(i));
    struct tcb *t = tcp_find_conn(local_ip, local_port, remote_ip, remote_port);

    if (t) {
        tcb_hold(t);
    }
    spin_unlock_irqrestore(TCP_BUCKET_LOCK(i), flags);
    if (t) {
        return t;
    }
    flags = spin_lock_irqsave(&tcp_table_lock);
    t = tcp_find_conn(local_ip, local_port, remote_ip, remote_port);
    if (!t) {
        t = tcp_find_listener(local_ip, local_port, remote_ip, remote_port);
    }
    if (t) {
        tcb_hold(t);
    }
    spin_unlock_irqrestore(&tcp_table_lock, flags);
    return t;
}

/**
 * Send a zero-window probe as Linux's tcp_xmit_probe_skb does: an
 * acknowledgement with no data at `snd_una` less one, a number the peer has
 * had, which it answers with its window whether or not that window would
 * take a byte. A probe that carried a byte at `snd_una` would be taken by a
 * receiver whose free space rounds down to a window of 0, and its answer,
 * past `snd_nxt`, would answer no probe. In urgent mode another goes first,
 * at `snd_una`, as Linux's tcp_write_wakeup sends it: a peer that drops the
 * old number unread still takes this one's urgent pointer. An empty ring sends
 * nothing. Returns what `tcp_emit_flags` returned, or 0 for nothing sent.
 */
static int tcp_send_zwp(struct tcb *tcb)
{
    if (tcb->send_tail == tcb->send_ack)
        return 0;
    if (tcp_urgent_mode(tcb) && tcb->snd_up - tcb->snd_una <= 0xFFFFu) {
        (void)tcp_emit_flags(tcb, TCP_ACK, tcb->snd_una);
    }
    return tcp_emit_flags(tcb, TCP_ACK, tcb->snd_una - 1u);
}

/**
 * Abandon a connection that timed out: close it with ETIMEDOUT, or with the
 * soft error of a send refused for want of a route since the last
 * acknowledgement, as Linux reports `sk_err_soft`, which SO_ERROR and
 * POLLERR report, and wake any blocked call. A passive block in
 * SYN_RCVD, whose handshake the peer never finished, has no descriptor and no
 * place on an accept queue, so it is freed here with its socket; any other
 * block is freed only when it has no socket. Nothing is logged: a timeout is
 * an ordinary event of a network, which the program sees in its error and
 * `nstat` in TcpEstabResets or TcpAttemptFails.
 */
static void tcp_giveup(struct tcb *tcb)
{
    tcp_count_end(tcb->state);
    if (tcb->passive && tcb->state == TCP_SYN_RCVD && tcb->sock) {
        struct socket *sock = tcb->sock;

        tcb->sock = NULL;
        sock->tcb = NULL;
        tcb_free(tcb);
        socket_unref_locked(sock);
        return;
    }
    tcb->open_failed = tcp_opening(tcb);
    tcb->state = TCP_CLOSED;
    tcp_quiet(tcb);
    tcb->so_error = tcb->soft_error ? tcb->soft_error : ETIMEDOUT;
    tcb->recovering = 0;
    tcb->fast_pending = 0;

    if (tcb->sock) {
        socket_tcp_error(tcb->sock);
    } else {
        tcb_free(tcb);
    }
}

/**
 * Send what an earlier tick could not send for `tcb` (`tcp_owe`), and give the
 * connection up when the driver has refused its transmits, with nothing sent
 * between, for more than TCP_REFUSE_GIVEUP_TICKS. While the card reports its
 * link down the wait starts again at each tick, so that it counts only the
 * refusals of a link that is up and a cable out for a minute ends nothing.
 * Returns 1 when it gave the connection up, which may have freed `tcb`, and
 * 0 otherwise.
 */
static int tcp_tick_pump(struct tcb *tcb)
{
    if (tcp_send_more(tcb) != 1 || tcb->refused_since == 0) {
        return 0;
    }
    if (net_addr_link_down(tcb->ns, tcb->mark, tcb->remote_ip, tcb->ifindex)) {
        tcb->refused_since = TCP_NOW() + 1;
        return 0;
    }
    if (TCP_NOW() + 1 - tcb->refused_since > TCP_REFUSE_GIVEUP_TICKS) {
        klog(KLOG_WARN, "tcp", "gave up: the driver refused every transmit for %d ms",
             (int)(tick_msecs((uint32_t)(TCP_NOW() + 1 - tcb->refused_since))));
        tcp_giveup(tcb);
        return 1;
    }
    return 0;
}

/**
 * Whether a connection that is owed a tick's pump (`tcp_owe`) still has
 * anything to send: queued bytes in a state that sends them, ESTABLISHED or
 * CLOSE_WAIT; or, in any state after the handshake but TIME_WAIT, a fast
 * recovery's refused resend or a timeout's recovery with data still to send
 * again, since a close with a lost segment in flight would otherwise wait a
 * timeout per segment.
 */
static int tcp_pumpable(const struct tcb *tcb)
{
    if (tcb->state == TCP_CLOSED || tcb->state == TCP_LISTEN || tcb->state == TCP_TIME_WAIT ||
        tcb->state == TCP_SYN_SENT || tcb->state == TCP_SYN_RCVD) {
        return 0;
    }
    if (tcb->fast_pending || tcb->sack_recovery) {
        return 1;
    }
    if (tcb->recovering == TCP_RECOVER_RTO && (int32_t)(tcb->retx_nxt - tcb->recover) < 0) {
        return 1;
    }
    return (tcb->state == TCP_ESTABLISHED || tcb->state == TCP_CLOSE_WAIT) &&
           tcb->send_tail != tcb->send_head;
}

/**
 * Whether `tcb` is a detached block that still has data or a FIN to deliver,
 * in ESTABLISHED, CLOSE_WAIT, FIN_WAIT_1, CLOSING or LAST_ACK, whose peer has
 * acknowledged nothing since its limit (`timewait_until`) was set, at the
 * close or at the last acknowledgement of new data. No program waits on such
 * a block, so a peer that has gone, or a path that drops its segments, would
 * otherwise hold it for the minutes TCP_MAX_RETX doublings of the timeout
 * take.
 */
static int tcp_orphan_expired(const struct tcb *tcb)
{
    if (tcb->sock) {
        return 0;
    }
    if (tcb->state != TCP_ESTABLISHED && tcb->state != TCP_CLOSE_WAIT &&
        tcb->state != TCP_FIN_WAIT_1 && tcb->state != TCP_CLOSING && tcb->state != TCP_LAST_ACK) {
        return 0;
    }
    return (int32_t)(TCP_NOW() - tcb->timewait_until) >= 0;
}

/**
 * The ticks Linux's retransmissions take before a synchronized connection
 * is given up: the sum of `tcp_retries2` + 1 timeouts, the first
 * TCP_MODEL_RTO_BASE_MS and each twice the one before, up to
 * TCP_MODEL_RTO_MAX_MS, as Linux's `tcp_model_timeout` computes it; 924.6 s
 * for the default of 15.
 */
static uint32_t tcp_retx_limit(void)
{
    uint32_t ms = 0, rto = TCP_MODEL_RTO_BASE_MS;
    int i;

    for (i = 0; i <= tcp_retries2; i++) {
        ms += rto;
        rto = rto >= TCP_MODEL_RTO_MAX_MS / 2u ? TCP_MODEL_RTO_MAX_MS : rto * 2u;
    }
    return tcp_ms_ticks(ms);
}

/**
 * Whether the timeouts in a row of `tcb` have run past its limit, counted
 * from `retx_stamp`: the socket's TCP_USER_TIMEOUT when it set one, in any
 * state; else TCP_SYN_RETRIES retransmissions in the handshake; else the
 * time of `tcp_retx_limit`.
 */
static int tcp_retx_expired(const struct tcb *tcb)
{
    uint32_t elapsed = TCP_NOW() + 1 - tcb->retx_stamp;

    if (tcb->sock && tcb->sock->user_timeout) {
        return elapsed >= tcp_ms_ticks(tcb->sock->user_timeout);
    }
    if (tcb->state == TCP_SYN_SENT || tcb->state == TCP_SYN_RCVD) {
        return tcb->rto_backoff > TCP_SYN_RETRIES;
    }
    return elapsed >= tcp_retx_limit();
}

/** Shorten the retransmission timer to end no later than the socket's
 * TCP_USER_TIMEOUT, so that the give-up comes when it asks, as Linux's
 * `tcp_clamp_rto_to_user_timeout` does. */
static void tcp_user_timeout_clamp(struct tcb *tcb)
{
    uint32_t limit, elapsed;

    if (!tcb->sock || !tcb->sock->user_timeout || tcb->retx_stamp == 0 || tcb->rto_due == 0) {
        return;
    }
    limit = tcp_ms_ticks(tcb->sock->user_timeout);
    elapsed = TCP_NOW() + 1 - tcb->retx_stamp;
    if (elapsed >= limit) {
        tcb->rto_due = tcp_due(tcb, 1);
    } else if (tcp_left(tcb->rto_due) > limit - elapsed) {
        tcb->rto_due = tcp_due(tcb, limit - elapsed);
    }
}

/**
 * The wait `when` before the next zero-window probe, shortened to end no
 * later than TCP_USER_TIMEOUT allows from the first probe, though at least
 * a tick, as Linux's tcp_clamp_probe0_to_user_timeout does.
 */
static uint32_t tcp_zwp_clamp(const struct tcb *tcb, uint32_t when)
{
    uint32_t limit, elapsed;

    if (!tcb->sock || !tcb->sock->user_timeout || tcb->zwp_stamp == 0) {
        return when;
    }
    limit = tcp_ms_ticks(tcb->sock->user_timeout);
    elapsed = TCP_NOW() + 1 - tcb->zwp_stamp;
    if (elapsed >= limit) {
        return 1;
    }
    return when < limit - elapsed ? when : limit - elapsed;
}

/**
 * The wait before the next zero-window probe, as Linux's tcp_probe0_when:
 * the timeout, at least TCP_RTO_MIN, doubled `zwp_backoff` times, up to
 * TCP_PROBE_MAX.
 */
static uint32_t tcp_zwp_when(const struct tcb *tcb)
{
    uint32_t when = tcb->rto > TCP_RTO_MIN ? tcb->rto : TCP_RTO_MIN;
    uint32_t i;

    for (i = 0; i < tcb->zwp_backoff && when < TCP_PROBE_MAX; i++) {
        when <<= 1;
    }
    return when < TCP_PROBE_MAX ? when : TCP_PROBE_MAX;
}

/**
 * Whether the retransmission timer of `tcb` probes a closed window rather
 * than counts a timeout, as Linux's tcp_retransmit_timer does: the peer's
 * window is 0 over data or a FIN in flight, in a synchronized state, and a
 * socket holds the block. A detached block is
 * given up as any other (`tcp_orphan_expired`).
 */
static int tcp_zwp_in_flight(const struct tcb *tcb)
{
    return tcb->snd_wnd == 0 && tcb->sock && tcb->state >= TCP_ESTABLISHED &&
           tcb->snd_una != tcb->snd_nxt;
}

/**
 * Whether the probing of a closed window over data in flight, which the
 * retransmission timer due at `due` does, has run out, as Linux's
 * tcp_rtx_probe0_timed_out says: with TCP_USER_TIMEOUT set, once that long
 * has passed since `retx_stamp`, the loss's first retransmission or the
 * first probe's tick, or at a first probe that no retransmission came
 * before, the oldest data's send (`tcp_rto_expire`); otherwise only once
 * no acceptable acknowledgement (`rcv_stamp`) was received for twice
 * TCP_PROBE_MAX before the timer's deadline and the probes have lasted that
 * long, or the user timeout if shorter. A peer that answers the probes
 * keeps the connection.
 */
static int tcp_zwp_rtx_expired(const struct tcb *tcb, uint32_t due)
{
    uint32_t limit = 2u * TCP_PROBE_MAX, rtx = TCP_NOW() + 1 - tcb->retx_stamp, user;

    if (tcb->sock->user_timeout) {
        user = tcp_ms_ticks(tcb->sock->user_timeout);
        if (rtx > user) {
            return 1;
        }
        if (user < limit) {
            limit = user;
        }
    }
    if ((int32_t)(due - tcb->rcv_stamp) <= (int32_t)limit) {
        return 0;
    }
    return rtx > limit;
}

/**
 * Run the zero-window probe timer of `tcb`, which has expired, as Linux's
 * tcp_probe_timer and tcp_send_probe0 do. With the window open or nothing
 * left to send, nothing goes. With bytes in flight, the retransmission
 * timer probes (`tcp_zwp_in_flight`), and this timer stops until an
 * acknowledgement of them all starts it again. Otherwise each probe
 * (`tcp_send_zwp`) counts in `zwp_probes`,
 * which any acknowledgement clears (`tcp_rx_addr`), and doubles the wait
 * before the next (`tcp_zwp_when`), or waits TCP_RESOURCE_PROBE_TICKS when
 * the driver refused it, each wait clamped by `tcp_zwp_clamp`. The
 * connection is given up with ETIMEDOUT, counted in TCPAbortOnTimeout, as
 * Linux's tcp_write_err gives it up, once `tcp_retries2` probes have gone
 * unanswered, or with TCP_USER_TIMEOUT set, once that long has passed since
 * the first probe while the window stayed closed, answered or not. A
 * detached block is given up sooner by `tcp_orphan_expired`. Returns 1
 * when the connection was given up, and `tcb` may be gone.
 */
static int tcp_zwp_expire(struct tcb *tcb)
{
    uint32_t now = TCP_NOW(), when;
    int expired = 0, rc;

    tcb->zwp_due = 0;
    if (tcb->snd_wnd != 0 || tcb->send_tail == tcb->send_ack) {
        tcb->zwp_probes = 0;
        tcb->zwp_stamp = 0;
        return 0;
    }
    if (tcb->snd_una != tcb->snd_nxt) {
        tcb->zwp_probes = 0;
        tcb->zwp_stamp = 0;
        return 0;
    }
    if (tcb->zwp_stamp == 0) {
        tcb->zwp_stamp = tcp_stamp();
    } else if (tcb->sock && tcb->sock->user_timeout) {
        expired = now + 1 - tcb->zwp_stamp >= tcp_ms_ticks(tcb->sock->user_timeout);
    }
    if (expired || (int)tcb->zwp_probes >= tcp_retries2) {
        net_mib.tcp_abort_on_timeout++;
        tcp_giveup(tcb);
        return 1;
    }
    rc = tcp_send_zwp(tcb);
    if (tcb->zwp_probes < 255) {
        tcb->zwp_probes++;
    }
    if (rc == -ENOBUFS) {
        when = TCP_RESOURCE_PROBE_TICKS;
    } else {
        if ((int)tcb->zwp_backoff < tcp_retries2 && tcb->zwp_backoff < 255) {
            tcb->zwp_backoff++;
        }
        when = tcp_zwp_when(tcb);
    }
    tcb->zwp_due = tcp_due(tcb, tcp_zwp_clamp(tcb, when));
    return 0;
}

/** Send the control segment of `flags` at sequence `seq` again, counted in
 * RetransSegs once IP took it, and a SYN or SYN-ACK in TCPSynRetrans too. */
static void tcp_resend_flags(struct tcb *tcb, uint8_t flags, uint32_t seq)
{
    if (tcp_emit_flags(tcb, flags, seq) == 0) {
        net_mib.tcp_retrans_segs++;
        net_mib.tcp_syn_retrans += (flags & TCP_SYN) != 0;
    }
}

/**
 * Run the retransmission timer of `tcb`, which has expired. The give-up
 * counts from `retx_stamp`, as Linux's from retrans_stamp. In a
 * synchronized state that is the loss's first retransmission, which a fast
 * retransmission may have made before the timeout (`tcp_resend`), or else
 * this timeout's tick; and the first timeout since an acknowledgement of
 * new data never gives up, as Linux's retransmits_timed_out waits for
 * icsk_retransmits. For the first probe of a closed window when no
 * retransmission came before it, it is the first send of the oldest data
 * in flight (`tcp_sent`), as Linux's tcp_retransmit_timer takes
 * retrans_stamp or else the head segment's stamp, and the first probe then
 * stamps its own tick. In the handshake it is the timer's last arming, the
 * timeout before `due`, which is the send of the SYN or SYN-ACK. The
 * connection is given up when `tcp_retx_expired` says so,
 * and otherwise the timeout doubles, up to TCP_RTO_MAX, and no further
 * than TCP_USER_TIMEOUT allows. Data sent and unacknowledged may lower the
 * segment size (`tcp_blackhole`) and starts a timeout's recovery from the
 * oldest byte, even with a FIN sent behind it, since otherwise a lost data
 * segment is never sent again and the close stalls; the FIN's own
 * retransmission resumes once the data is acknowledged (`send_ack` reaches
 * `send_head`). With no data outstanding, the control segment (SYN, SYN-ACK
 * or FIN) is sent again. A peer's window closed over data in flight makes
 * the timeout a probe instead (`tcp_zwp_in_flight`), as on Linux: it is not
 * counted in TCPTimeouts, lowers no segment size, and gives the connection
 * up only as `tcp_zwp_rtx_expired` says. The recovery it starts, which the
 * closed window holds back, sends up to a segment from `snd_una` past the
 * window all the same, counted in TCPRetransSegs and in flight, as Linux's
 * __tcp_retransmit_skb lets the oldest segment past a window of 0: a peer
 * whose window has opened takes it, and one whose window is still closed
 * drops it and answers with its window. Returns 1 when the connection was
 * given up, and `tcb` may be gone.
 */
static int tcp_rto_expire(struct tcb *tcb)
{
    uint32_t due = tcb->rto_due;
    int zwp = tcp_zwp_in_flight(tcb), sync = tcb->state >= TCP_ESTABLISHED;
    int first = tcb->rto_backoff == 0, probe0 = 0, n;

    tcb->rto_due = 0;
    if (tcb->retx_stamp == 0) {
        if (sync && !zwp) {
            tcb->retx_stamp = tcp_stamp();
        } else if (zwp && tcb->sent_runs > 0) {
            tcb->retx_stamp = tcp_sent(tcb)[0].tick;
            probe0 = 1;
        } else {
            tcb->retx_stamp = due + 1 - tcb->rto; /* the arming's tick + 1 */
            if (tcb->retx_stamp == 0)
                tcb->retx_stamp = 1;
            probe0 = zwp;
        }
    }
    if (tcb->rto_backoff < 255)
        tcb->rto_backoff++;
    if (zwp ? tcp_zwp_rtx_expired(tcb, due) : (!sync || !first) && tcp_retx_expired(tcb)) {
        if (sync)
            net_mib.tcp_abort_on_timeout++;
        tcp_giveup(tcb);
        return 1;
    }
    if (probe0)
        tcb->retx_stamp = tcp_stamp(); /* the first probe's */
    if (!zwp) {
        net_mib.tcp_timeouts++;
        tcb->total_rto++;
    }

    tcb->rto <<= 1;
    if (tcb->rto > TCP_RTO_MAX)
        tcb->rto = TCP_RTO_MAX;

    if (tcb->send_head != tcb->send_ack) {
        if (!zwp)
            tcp_blackhole(tcb);
        tcp_enter_rto_recovery(tcb);
        if (zwp) {
            n = tcp_resend(tcb, tcb->snd_una, tcb->snd_mss);
            if (n > 0)
                tcb->retx_nxt += (uint32_t)n;
        }
    } else if (tcb->retx_flags) {
        tcp_resend_flags(tcb, tcb->retx_flags, tcb->retx_seq);
        tcb->retransmits++;
        tcb->rto_due = tcp_due(tcb, tcb->rto);
    }
    tcp_user_timeout_clamp(tcb);
    return 0;
}

/** The ticks of a keepalive time or interval of `secs` seconds, none for
 * 0 or less: /proc/sys/net/ipv4's tcp_keepalive_time and _intvl take
 * either sign, as Linux's `proc_dointvec_jiffies` does, and Linux's timer
 * set that far takes a time already past as due. */
static uint32_t tcp_keep_ticks(int secs)
{
    return secs > 0 ? (uint32_t)secs * TICK_HZ : 0u;
}

/** Whether the keepalive of `tcb` may probe: ESTABLISHED, CLOSE_WAIT or
 * FIN_WAIT_2, with nothing queued or in flight. */
static int tcp_keep_idle(const struct tcb *tcb)
{
    return (tcb->state == TCP_ESTABLISHED || tcb->state == TCP_CLOSE_WAIT ||
            tcb->state == TCP_FIN_WAIT_2) &&
           tcb->snd_una == tcb->snd_nxt && tcb->send_tail == tcb->send_head;
}

/** The idle time of the keepalive of `s` and the interval of its probes, in
 * ticks, the socket's own or the default. */
static void tcp_keep_times(const struct socket *s, uint32_t *idle, uint32_t *intvl)
{
    *idle = tcp_keep_ticks(s->keepidle ? s->keepidle : tcp_keepalive_time);
    *intvl = tcp_keep_ticks(s->keepintvl ? s->keepintvl : tcp_keepalive_intvl);
}

/**
 * Run the keepalive of `tcb` (TCP_KEEPIDLE_DEFAULT). It is armed at the look
 * that finds SO_KEEPALIVE set on the socket, a tick after the option or the
 * handshake (`tcp_keepalive_changed`), which counts as
 * a segment received, and disarmed when the option is cleared. In
 * ESTABLISHED, CLOSE_WAIT or FIN_WAIT_2, with nothing queued or in flight,
 * a probe goes when the idle time has passed since `ka_since`, the last
 * acceptable acknowledgement or in-order data received, and another each
 * interval after it, as Linux's tcp_keepalive_timer counts from the later
 * of rcv_tstamp and lrcvtime. Only an acceptable acknowledgement answers
 * the probes (`tcp_rx_answers`); data alone moves `ka_since`, so that the
 * count goes on from where it was once the idle time has passed again.
 * When the count of probes went unanswered, or with TCP_USER_TIMEOUT set,
 * when a probe is out and that long has passed since `ka_since`, the peer
 * is sent a reset and the connection is given up with ETIMEDOUT, as Linux
 * gives it up. A new value of the socket's applies at once, measured from
 * `ka_since`, and a new default from the next look, as on Linux, whose
 * running timers a write of the file does not move.
 *
 * The probe is an acknowledgement with no data at `snd_una` less one, as
 * Linux's tcp_xmit_probe_skb sends it, a number the peer has had, which it
 * answers with an acknowledgement of `snd_una` (RFC 1122, 4.2.3.6). Each counts
 * in TCPKeepAlive, sent or refused.
 */
static void tcp_keepalive(struct tcb *tcb)
{
    struct socket *s = tcb->sock;
    uint32_t now = TCP_NOW(), idle, intvl, cnt;

    if (!s || !s->keepalive) {
        tcb->ka_armed = 0;
        return;
    }
    if (!tcb->ka_armed) {
        tcb->ka_armed = 1;
        tcb->ka_since = now;
        tcb->ka_probes = 0;
        return;
    }
    if (!tcp_keep_idle(tcb)) {
        return;
    }
    tcp_keep_times(s, &idle, &intvl);
    cnt = (uint32_t)(s->keepcnt ? s->keepcnt : tcp_keepalive_probes);
    if (now - tcb->ka_since < idle || (tcb->ka_probes > 0 && now - tcb->ka_probe_at < intvl)) {
        return;
    }
    if (s->user_timeout ? tcb->ka_probes > 0 && now - tcb->ka_since >= tcp_ms_ticks(s->user_timeout)
                        : tcb->ka_probes >= cnt) {
        (void)tcp_emit_flags(tcb, TCP_RST | TCP_ACK, tcb->snd_nxt);
        tcp_giveup(tcb);
        return;
    }
    (void)tcp_emit_flags(tcb, TCP_ACK, tcb->snd_una - 1u);
    net_mib.tcp_keepalive++;
    if (tcb->ka_probes < 255) {
        tcb->ka_probes++;
    }
    tcb->ka_probe_at = now;
}

/**
 * The tick the keepalive of `tcb` looks at it again, or 0 for none: the
 * later of the idle time's end and of the interval's after the last probe.
 * It names none while data is queued or in flight, or before the handshake
 * ends: the timer then waits for another deadline of the block's, which
 * leaves its look in place when it is met early (`tcp_by`), and asks again
 * at that look.
 */
static uint32_t tcp_keep_next(const struct tcb *tcb)
{
    const struct socket *s = tcb->sock;
    uint32_t idle, intvl, due;

    if (!s || !s->keepalive || !tcp_keep_idle(tcb)) {
        return 0;
    }
    tcp_keep_times(s, &idle, &intvl);
    due = tcb->ka_since + idle;
    if (tcb->ka_probes > 0 && (int32_t)(tcb->ka_probe_at + intvl - due) > 0) {
        due = tcb->ka_probe_at + intvl;
    }
    return due != 0 ? due : 1u;
}

void tcp_keepalive_changed(struct socket *sock)
{
    if (sock->tcb && sock->keepalive) {
        tcp_by(sock->tcb, TCP_NOW() + 1);
    }
}

void tcp_keepalive_set(struct socket *sock, int on)
{
    if (on && !sock->keepalive && sock->tcb) {
        sock->tcb->ka_armed = 0;
    }
    sock->keepalive = on != 0;
    tcp_keepalive_changed(sock);
}

/**
 * Send the acknowledgement `tcb` held, whose deadline has come, with the
 * window as it stands now, in any state that has something to
 * acknowledge. A deadline that comes in ping-pong mode means that the
 * answer the hold waited for did not come, and ends the mode, as Linux's
 * tcp_delack_timer_handler does.
 */
static void tcp_delack_expire(struct tcb *tcb)
{
    tcb->delack_due = 0;
    if (tcb->state != TCP_CLOSED && tcb->state != TCP_LISTEN && tcb->state != TCP_SYN_SENT) {
        tcb->pingpong = 0;
        tcb->rcv_wnd = tcp_rcv_window(tcb);
        tcp_send_flags(tcb, TCP_ACK);
    }
}

/** The sooner of two deadlines, each 0 for none. */
static uint32_t tcp_sooner(uint32_t a, uint32_t b)
{
    return a == 0 || (b != 0 && (int32_t)(b - a) < 0) ? b : a;
}

/** Have the timer look at `tcb` at the first of the deadlines it has left;
 * with none it is not looked at until it sets one. */
static void tcp_next(struct tcb *tcb)
{
    uint32_t due = tcp_sooner(tcb->rto_due, tcb->zwp_due);

    due = tcp_sooner(due, tcb->delack_due);
    due = tcp_sooner(due, tcb->reo_due);
    due = tcp_sooner(due, tcb->cork_due);
    due = tcp_sooner(due, tcb->mem_due);
    due = tcp_sooner(due, tcp_keep_next(tcb));
    if (!tcb->sock && tcb->state >= TCP_ESTABLISHED) {
        due = tcp_sooner(due, tcb->timewait_until);
    }
    if (due != 0) {
        tcp_by(tcb, due);
    }
}

/** Send the data a cork holds on `tcb` once its limit, `cork_due`, has
 * passed, past the cork and Nagle's algorithm, once, as Linux's
 * zero-window probe timer sends a corked segment. */
static void tcp_cork_expire(struct tcb *tcb)
{
    if (tcb->cork_due != 0 && tcp_expired(tcb->cork_due)) {
        tcb->cork_due = 0;
        tcb->push_once = 1;
        (void)tcp_output(tcb);
        tcb->push_once = 0;
    }
}

/**
 * Do what is due for `tcb`, which the timer has taken out of the blocks that
 * wait or of the TIME_WAIT run, and have it wait for what is left
 * (`tcp_next`); the block may be freed.
 *
 * The FIN_WAIT_2 limit, TCP_FIN_WAIT2_TICKS, frees a detached block whose
 * peer went away with neither a FIN nor a reset, and which would otherwise
 * never be freed (cf. Linux tcp_fin_timeout). Any other detached block that
 * still sends is given up once its peer has acknowledged nothing for
 * TCP_ORPHAN_TICKS (`tcp_orphan_expired`).
 *
 * An acknowledgement the interface refused (`ack_owed`) is sent again as a
 * fresh one, carrying the receive state as it now stands, in any state but
 * CLOSED, LISTEN and SYN_SENT, which have nothing to acknowledge. TIME_WAIT
 * is included: a connection enters it by acknowledging the peer's FIN, and a
 * refused acknowledgement would otherwise wait for the peer to send its FIN
 * again, which the block may not outlive.
 *
 * The retransmission timer runs as `tcp_rto_expire` says. The zero-window
 * probe timer, with nothing in flight, sends a probe while the peer's
 * window stays closed, backs off and gives up as `tcp_zwp_expire` says.
 * The reordering timer judges again the data that waited out the
 * reordering window and sends what is lost, as Linux's
 * tcp_rack_reo_timeout does (`tcp_rack_detect`).
 * Then data a cork held past its limit goes (`tcp_cork_expire`), a send that
 * was refused memory asks again (`mem_due`), and the keepalive runs
 * (`tcp_keepalive`).
 */
static void tcp_serve(struct tcb *tcb)
{
    int over = !tcb->sock && (int32_t)(TCP_NOW() - tcb->timewait_until) >= 0;

    if ((tcb->state == TCP_TIME_WAIT || tcb->state == TCP_FIN_WAIT_2) && over) {
        tcb_free(tcb);
        return;
    }
    if (tcb->ack_owed) {
        tcb->ack_owed = 0;
        if (tcb->state != TCP_CLOSED && tcb->state != TCP_LISTEN && tcb->state != TCP_SYN_SENT) {
            tcp_send_flags(tcb, TCP_ACK);
        }
    }
    if (tcb->state == TCP_TIME_WAIT) {
        return;
    }
    if (tcb->delack_due != 0 && tcp_expired(tcb->delack_due)) {
        tcp_delack_expire(tcb);
    }
    if (tcp_orphan_expired(tcb)) {
        tcp_giveup(tcb);
        return;
    }
    if (tcb->rto_due != 0 && tcp_expired(tcb->rto_due) && tcp_rto_expire(tcb)) {
        return;
    }
    if (tcb->zwp_due != 0 && tcp_expired(tcb->zwp_due) && tcp_zwp_expire(tcb)) {
        return;
    }
    if (tcb->reo_due != 0 && tcp_expired(tcb->reo_due)) {
        (void)tcp_rack_detect(tcb, 1);
        tcp_pump(tcb);
    }
    tcp_cork_expire(tcb);
    if (tcb->mem_due != 0 && tcp_expired(tcb->mem_due)) {
        tcb->mem_due = 0;
        socket_tcp_writable(tcb->sock);
    }
    tcp_keepalive(tcb);
    tcp_next(tcb);
}

/** Do the work `work`, TCP_WORK_* bits, on `tcb`, whose socket the caller has;
 * a block out of the tables has none left. The caller holds the block, which
 * may be freed by this. */
static void tcp_work_do(struct tcb *tcb, unsigned int work)
{
    if ((work & TCP_WORK_BATCH) && tcb->in_use) {
        tcp_batch_ack(tcb);
    }
    if ((work & TCP_WORK_MTU) && tcp_seq_in_flight(tcb, tcb->snd_una)) {
        tcp_take_mtu(tcb, tcb->late_mtu);
    }
    if ((work & TCP_WORK_SERVE) && tcb->in_use) {
        tcp_serve(tcb);
    }
    if ((work & TCP_WORK_PUMP) && tcb->in_use && tcp_pumpable(tcb)) {
        (void)tcp_tick_pump(tcb);
    }
}

/** Do the work left on the block of `late` (`tcp_put_off`), in the call that
 * had its socket, and let go of the block. */
static void tcp_work_late(struct sock_lock *l, struct sock_late *late)
{
    struct tcb *tcb = rb_entry(late, struct tcb, late);
    uint32_t flags = net_enter(), held = sock_lock_spin(l);
    unsigned int work = tcb->late_work;

    tcb->late_work = 0;
    sock_unlock_spin(l, held);
    tcp_work_do(tcb, work);
    net_unlock(flags);
    tcb_put(tcb);
}

/** Leave the work `work` on `tcb` to the call that has its socket, once however
 * often it is asked, as Linux's tcp_release_cb. The caller holds the socket's
 * spinlock. */
static void tcp_put_off(struct tcb *tcb, unsigned int work)
{
    if (tcb->late_work == 0) {
        tcb_hold(tcb);
        tcb->late.run = tcp_work_late;
        tcb->late.bytes = 0;
        (void)sock_later(&tcb->sk->lock, &tcb->late, ~(uint32_t)0); /* no limit refuses it */
    }
    tcb->late_work |= work;
}

/** Do the work `work` on `tcb`, or leave it to the call that has its socket.
 * The caller is in a bracket and holds the block, which may be freed by
 * this. */
static void tcp_work(struct tcb *tcb, unsigned int work)
{
    uint32_t flags = socket_lock_spin(tcb->sk);

    if (sock_owned(&tcb->sk->lock)) {
        tcp_put_off(tcb, work);
    } else {
        tcp_work_do(tcb, work);
    }
    socket_unlock_spin(tcb->sk, flags);
}

/**
 * The next block the timer has work on at the tick `now`, taken out of its
 * table and with a hold, and the work in `*work`; NULL when nothing is left.
 * First come the blocks whose deadline has come, then the TIME_WAITs that are
 * over, then up to `*pumps` of the blocks the driver refused, which it counts
 * down. A block asks for the next tick at the earliest, so each is met once
 * for its deadline. The caller holds `tcp_table_lock`.
 */
static struct tcb *tcp_next_work(uint32_t now, uint32_t *pumps, unsigned int *work)
{
    struct tcb *tcb = tcp_first_wait;

    *work = TCP_WORK_SERVE;
    if (tcb && (int32_t)(now - tcb->timer_due) >= 0) {
        tcp_unwait(tcb);
    } else if (tw_first && (int32_t)(now - tw_first->timewait_until) >= 0) {
        tcb = tw_first;
        tcb_unlink(tcb);
    } else if (*pumps > 0 && tcp_owed_first) {
        tcb = tcp_owed_first;
        tcp_unowe(tcb);
        *work = TCP_WORK_PUMP;
        (*pumps)--;
    } else {
        return NULL;
    }
    tcb_hold(tcb);
    return tcb;
}

/**
 * The work of `tcp_timer`: the work of each block that has some
 * (`tcp_next_work`), with no lock of the tables held, and then the start of
 * the timer for the first thing left. A deadline asked for meanwhile is among
 * what is left (`tcp_timer_by`).
 */
static void tcp_timers_run(void)
{
    uint32_t flags = spin_lock_irqsave(&tcp_table_lock);
    uint32_t now = TCP_NOW();
    uint32_t pumps = tcp_owed_count < TCP_TICK_PUMPS ? tcp_owed_count : TCP_TICK_PUMPS;
    unsigned int work;
    struct tcb *tcb;

    tcp_timer_tick = 0;
    tcp_timer_runs = 1;
    while ((tcb = tcp_next_work(now, &pumps, &work)) != NULL) {
        spin_unlock_irqrestore(&tcp_table_lock, flags);
        tcp_work(tcb, work);
        tcb_put(tcb);
        flags = spin_lock_irqsave(&tcp_table_lock);
    }
    if (tcp_first_wait) {
        tcp_timer_by(tcp_first_wait->timer_due);
    }
    if (tw_first) {
        tcp_timer_by(tw_first->timewait_until);
    }
    if (tcp_owed_first) {
        tcp_timer_by(now + 1);
    }
    tcp_timer_runs = 0;
    if (tcp_timer_tick != 0) {
        svc_timer_at(&tcp_timer, timer_tick_at(tcp_timer_tick));
    }
    spin_unlock_irqrestore(&tcp_table_lock, flags);
}

/* The first request dropped at a full accept queue is recorded, so that a log
 * says why a peer waited a second; the rest are only counted, since a listener
 * that falls behind would fill the log. */
static int overflow_logged;

/**
 * The port is checked here and not in `bind`, because `bind` and `listen` are
 * separate system calls with any user code between them: `bind(A, P)`,
 * `bind(B, P)`, `listen(A)`, `listen(B)` passes any check that only `bind`
 * makes, and leaves two LISTEN blocks on one port for `tcp_find` and
 * the passive handshake to disagree about. So the search and the new block
 * are one hold of `tcp_table_lock`, and the check `bind` still makes is
 * advisory.
 * Listeners of one owner that set SO_REUSEPORT share a port, and
 * `tcp_find_listener` gives each SYN to one of them.
 *
 * A socket that never bound a port listens on the next ephemeral one, as a
 * `listen` on Linux binds it, and `getsockname` reports the port chosen.
 */
int tcp_listen(struct socket *sock, uint16_t port)
{
    struct tcb *tcb = tcb_alloc();
    uint32_t flags, held;

    if (!tcb) {
        return call_refused_as(-ENOBUFS);
    }
    held = net_enter(); /* for the namespace, which may end */
    tcb->family = sock->family;
    tcb->ns = sock->ns;
    tcb->mark = sock->mark;
    tcb->local_ip = sock->local_ip;
    tcb->ifindex = sock->bound_device;
    tcb_own(tcb, sock);
    flags = spin_lock_irqsave(&tcp_table_lock);
    tcp_isn_key();
    if (port == 0) {
        port = tcp_free_port();
    }
    if (port == 0 || tcp_port_taken(sock, port)) {
        spin_unlock_irqrestore(&tcp_table_lock, flags);
        net_unlock(held);
        tcb_free(tcb);
        return -EADDRINUSE;
    }
    tcb_take_port(tcb, port, TCP_PORT_FIXED);
    tcb->state = TCP_LISTEN;
    sock->tcb = tcb;
    sock->local_port = port;
    tcb_link(tcb);
    spin_unlock_irqrestore(&tcp_table_lock, flags);
    net_unlock(held);
    socket_publish(sock);
    return 0;
}

/** Settle the local port of the new connection `tcb` of `sock`, whose
 * addresses are set, and put it in the tables, in one hold of
 * `tcp_table_lock`, so that no other connection takes the pair between the
 * search and the entry. Returns 0, or `tcp_connect`'s error when the pair is
 * in use or no port is free. */
static int tcp_connect_enter(struct tcb *tcb, struct socket *sock)
{
    uint32_t card = tcp_pair_card(tcb->remote_ip, tcb->ifindex);
    uint32_t flags = spin_lock_irqsave(&tcp_table_lock);
    uint16_t local = sock->local_port;

    tcp_isn_key();
    tcb->port_auto = local == 0;
    if (tcb->port_auto) {
        local = tcp_connect_port(tcb, card);
    }
    if (local == 0 || (!tcb->port_auto && tcp_pair_in_use(tcb, local, card))) {
        spin_unlock_irqrestore(&tcp_table_lock, flags);
        return local == 0 ? -EADDRNOTAVAIL : -EADDRINUSE;
    }
    tcb_take_port(tcb, local, tcb->port_auto ? TCP_PORT_AUTO : TCP_PORT_FIXED);
    tcb_link(tcb);
    tcb_hash_add(tcb);
    sock->local_port = local;
    spin_unlock_irqrestore(&tcp_table_lock, flags);
    return 0;
}

/**
 * The block is filled in before it enters the tables (`tcp_connect_enter`),
 * so that no search finds a half-built one.
 *
 * A socket that bound a port keeps it. What is refused is a local address
 * and port already paired with this same peer address and port
 * (`tcp_pair_in_use`),
 * since two such blocks would have one connection's segments delivered to
 * the other.
 *
 * A socket without a port takes one `tcp_connect_port` chooses, which no
 * listener holds: over loopback, an ephemeral port equal to that of the
 * listener being dialed would give the looped SYN the same source and
 * destination port, match the caller's own block, and hang the handshake.
 *
 * The connection is opened from the address the socket bound, or else from
 * the one `ip_source` gives: 127.0.0.1 to 127/8, and otherwise the address of
 * the interface the route to the peer leaves by, the only address the answer
 * can come back to. That route, like every later one of the connection, is
 * the one the socket's SO_MARK chooses. An address in 127/8 to a peer that is
 * not this machine is refused, since no card may send from one. A socket bound
 * to a card with SO_BINDTODEVICE takes its source, route and MTU from that
 * card's routes alone (`netdev_route_on`), and its segments leave by that
 * card; an IPv6 peer whose scope names another card is -EINVAL, as on Linux.
 */
int tcp_connect(struct socket *sock, net_addr_t dst_ip, uint16_t dst_port)
{
    struct tcb *tcb;
    uint32_t flags;
    net_addr_t from;
    int rc;

    if (dst_ip.family == AF_INET6 && dst_ip.scope && sock->bound_device &&
        dst_ip.scope != (uint32_t)sock->bound_device) {
        return -EINVAL; /* a link's scope other than the card bound to */
    }
    if (dst_ip.family == AF_INET && IP_IS_MULTICAST(dst_ip.v4)) {
        return -ENETUNREACH;
    }
    flags = net_enter();
    rc =
        net_addr_source_in(sock->ns, sock->mark, sock->local_ip, dst_ip, sock->bound_device, &from);
    if (rc < 0) {
        net_unlock(flags);
        return rc;
    }
    tcb = tcb_alloc();
    if (tcb && tcp_ring_alloc(tcb, sock) != 0) {
        tcb_free(tcb);
        tcb = 0;
    }
    if (!tcb) {
        net_unlock(flags);
        return call_refused_as(-ENOBUFS);
    }

    tcb->family = sock->family;
    tcb->ns = sock->ns;
    tcb->mark = sock->mark;
    tcb->local_ip = from;
    tcb->remote_ip = dst_ip;
    tcb->remote_port = dst_port;
    tcb->ifindex = sock->bound_device;
    tcb->pingpong = sock->quickack_off;
    tcb_own(tcb, sock);
    rc = tcp_connect_enter(tcb, sock);
    if (rc != 0) {
        tcb_free(tcb);
        net_unlock(flags);
        return rc;
    }
    tcb->iss = tcp_isn(tcb);
    tcp_ts_begin(tcb);
    tcb->snd_nxt = tcb->iss;
    tcb->snd_una = tcb->iss;
    tcb->snd_up = tcb->iss;
    tcb->recover = tcb->iss;

    sock->tcb = tcb;
    sock->remote_ip = dst_ip;
    sock->remote_port = dst_port;

    tcp_send_flags(tcb, TCP_SYN);
    tcb->state = TCP_SYN_SENT;
    net_mib.tcp_active_opens++;
    socket_publish(sock);

    net_unlock(flags);
    return 0;
}

/**
 * The peer's FIN, taken in a FIN_WAIT state: a socket the connection's
 * shutdown left attached reads the end of input after the data before it.
 */
static void tcp_take_fin(struct tcb *tcb)
{
    tcb->fin_received = 1;
    if (tcb->sock) {
        socket_tcp_fin(tcb->sock);
    }
}

/**
 * The end of a closed connection: free the block, or, while a socket that
 * shut its sending half holds it, keep it as CLOSED with the data its reader
 * has yet to read, for the socket's close to free, and wake the socket's
 * waiters, a lingering close among them (`socket_close`), as Linux's tcp_done
 * calls sk_state_change.
 */
static void tcp_closed_or_free(struct tcb *tcb)
{
    if (!tcb->sock) {
        tcb_free(tcb);
        return;
    }
    tcb->state = TCP_CLOSED;
    tcp_quiet(tcb);
    socket_tcp_closed(tcb->sock);
}

void tcp_unconnect(struct socket *sock)
{
    struct tcb *tcb = sock->tcb;

    if (tcb->port_auto) {
        sock->local_port = 0;
    }
    sock->tcb = NULL;
    tcb->sock = NULL;
    tcb_free(tcb);
}

/**
 * Disconnect `sock`, whose connection is in SYN_SENT, as Linux's
 * inet_shutdown has tcp_disconnect do for a shutdown in SYN_SENT
 * (net/ipv4/af_inet.c:934-937, net/ipv4/tcp.c:3298-3318): the attempt ends
 * with no segment sent and no count, the socket records ECONNRESET for its
 * `connect` or SO_ERROR, its shutdown flags are cleared, and it may
 * connect again. A port `tcp_connect` chose is given back, as Linux's move
 * to TCP_CLOSE puts a port the socket did not bind.
 */
static void tcp_disconnect(struct socket *sock)
{
    tcp_unconnect(sock);
    sock->so_error = ECONNRESET;
    sock->shutdown = 0;
    socket_tcp_error(sock);
}

/**
 * shutdown(2) judges the state as Linux's inet_shutdown does
 * (net/ipv4/af_inet.c:915-937 in 6.12.115). A listener shut for receiving
 * stops listening, as tcp_disconnect has inet_csk_listen_stop stop it
 * (net/ipv4/tcp.c:3302-3303): its block and its half-open connections are
 * freed, each queued connection is reset (`socket_unlisten`), the
 * socket's accept is woken to fail with EINVAL, and the socket may listen
 * again; SHUT_WR alone leaves a listener as it is. A connection in SYN_SENT
 * is disconnected (`tcp_disconnect`). A socket with no block, never
 * connected or disconnected, is Linux's TCP_CLOSE, and so is a block that is
 * CLOSED, or in TIME_WAIT with its socket attached, which Linux's full
 * socket has left for TCP_CLOSE already (tcp_time_wait calls tcp_done,
 * net/ipv4/tcp_minisocks.c:364): the flags are set and the call is
 * ENOTCONN, as Linux's TCP_CLOSE case falls through to set them, and a
 * later read and poll honour them (`socket_tcp_empty`, `socket_poll`). They
 * stay set if the socket then connects, as Linux's connect leaves
 * sk_shutdown as it is. Any other
 * state takes the flags, and a send shutdown from ESTABLISHED or CLOSE_WAIT
 * queues the FIN after the data, as tcp_shutdown sends it from those states
 * (net/ipv4/tcp.c:3006-3012); SYN_RCVD, a simultaneous open's, sends none,
 * and a later send there fails with EPIPE once the handshake ends
 * (`tcp_send`). Linux's SYN_SENT is in tcp_shutdown's mask too, but
 * inet_shutdown never reaches it from there.
 */
int tcp_shutdown(struct socket *sock, int rd, int wr)
{
    struct tcb *tcb = sock->tcb;
    int rc = 0;

    if (sock->listening) {
        if (rd) {
            socket_unlisten(sock);
            socket_tcp_error(sock);
        }
        return 0;
    }
    if (tcb && tcb->state == TCP_SYN_SENT) {
        tcp_disconnect(sock);
        return 0;
    }
    if (!tcb || tcb->state == TCP_CLOSED || tcb->state == TCP_TIME_WAIT) {
        rc = -ENOTCONN;
    }
    if (rd) {
        sock->shutdown |= SOCK_RCV_SHUTDOWN;
    }
    if (wr) {
        sock->shutdown |= SOCK_SEND_SHUTDOWN;
        if (tcb && (tcb->state == TCP_ESTABLISHED || tcb->state == TCP_CLOSE_WAIT)) {
            uint32_t flags = net_enter();

            tcb->fin_pending = 1;
            tcp_pump(tcb);
            net_unlock(flags);
        }
    }
    socket_publish(sock);
    return rc;
}

/**
 * Linux's tcp_disconnect, which inet_child_forget calls for each queued
 * connection (net/ipv4/inet_connection_sock.c:1388-1391), sends
 * tcp_send_active_reset from the states tcp_need_reset names, ESTABLISHED,
 * CLOSE_WAIT, FIN_WAIT_1, FIN_WAIT_2 and SYN_RCVD (net/ipv4/tcp.c:3249-3254,
 * 3306-3308), and its move to TCP_CLOSE counts EstabResets from
 * ESTABLISHED and CLOSE_WAIT. CLOSING and LAST_ACK, which follow a FIN of
 * this side, are not reached by a connection nobody accepted.
 */
void tcp_forget_queued(struct socket *sock)
{
    struct tcb *tcb = sock->tcb;
    uint32_t flags;

    if (!tcb) {
        return;
    }
    flags = net_enter();
    sock->tcb = NULL;
    tcb->sock = NULL;
    switch (tcb->state) {
    case TCP_ESTABLISHED:
    case TCP_CLOSE_WAIT:
        net_mib.tcp_estab_resets++;
        (void)tcp_emit_flags(tcb, TCP_RST | TCP_ACK, tcb->snd_nxt);
        break;
    case TCP_FIN_WAIT_1:
    case TCP_FIN_WAIT_2:
    case TCP_SYN_RCVD:
        (void)tcp_emit_flags(tcb, TCP_RST | TCP_ACK, tcb->snd_nxt);
        break;
    case TCP_CLOSED:
    case TCP_LISTEN:
    case TCP_SYN_SENT:
    case TCP_CLOSING:
    case TCP_LAST_ACK:
    case TCP_TIME_WAIT:
    default:
        break;
    }
    tcb_free(tcb);
    socket_publish(sock);
    net_unlock(flags);
}

/**
 * Give back the receive ring of a block in TIME_WAIT once no program can
 * read from it: no socket holds the block, or the ring has nothing unread.
 * TIME_WAIT takes no more data, so the ring is never filled again, and a
 * block there keeps only itself, as Linux's TIME_WAIT keeps no buffers; a
 * burst of short connections would otherwise hold a ring each for
 * TCP_2MSL_TICKS and run the heap out.
 */
static void tcp_time_wait_trim(struct tcb *tcb)
{
    if (tcb->state != TCP_TIME_WAIT) {
        return;
    }
    tcp_buf_close(&tcb->send);
    if (tcb->recv.blocks != 0 && (!tcb->sock || tcb->recv_tail == tcb->recv_head)) {
        tcp_buf_close(&tcb->recv);
        if (tcb->recv_seg_heap) {
            kfree(tcb->recv_seg_heap);
            tcb->recv_seg_heap = NULL;
            tcb->recv_seg_cap = 0;
        }
        tcb->recv_seg_first = tcb->recv_seg_count = 0;
    }
}

/**
 * The most blocks the TIME_WAIT run holds, as Linux 6.12 sizes
 * tcp_max_tw_buckets: half the buckets of its established hash, which has
 * the largest power of two of buckets at or below one for each 32 frames
 * of memory, 128 KiB, and from 512 to 524288 of them. Linux on i386 counts
 * only its low memory; this counts every frame on both architectures.
 */
static uint32_t tcp_tw_max(void)
{
    if (!tw_max) {
        size_t want = frame_total_count() >> 5;
        uint32_t buckets = 512;

        while (buckets < 524288u && (size_t)buckets * 2u <= want) {
            buckets *= 2u;
        }
        tw_max = buckets / 2u;
    }
    return tw_max;
}

/**
 * Put `tcb`, a detached block in TIME_WAIT, in the TIME_WAIT run at the
 * list's end, after every block of the run whose TIME_WAIT ends no later:
 * at the end itself for a block that has just begun or restarted its
 * TIME_WAIT, which is the common case and costs no search. `until` is the
 * tick it ends at. The timer comes for the run's first block; a block that
 * still owes an acknowledgement waits for the next tick as well.
 */
static void tcp_tw_list(struct tcb *tcb, uint32_t until)
{
    struct tcb *after;
    uint32_t flags = spin_lock_irqsave(&tcp_table_lock);

    tcb_unlink(tcb);
    tcb->timewait_until = until;
    after = tcb_last;
    while (after && after->tw_listed &&
           (int32_t)(after->timewait_until - tcb->timewait_until) > 0) {
        after = after->prev;
    }
    tcb->prev = after;
    tcb->next = after ? after->next : tcbs;
    if (tcb->next) {
        tcb->next->prev = tcb;
    } else {
        tcb_last = tcb;
    }
    if (after) {
        after->next = tcb;
    } else {
        tcbs = tcb;
    }
    if (!after || !after->tw_listed) {
        tw_first = tcb;
    }
    tcp_unwait(tcb);
    tcb->tw_listed = 1;
    tw_count++;
    tcp_timer_by(tw_first->timewait_until);
    if (tcb->ack_owed) {
        tcp_by_locked(tcb, TCP_NOW() + 1);
    }
    spin_unlock_irqrestore(&tcp_table_lock, flags);
}

/* Whether the TIME_WAIT run's overflow has been logged; Linux logs each,
 * rate-limited, and one line says what the counter then counts. */
static int tw_overflow_logged;

/**
 * Move `tcb` to TIME_WAIT for TCP_2MSL_TICKS with a fresh ACK rate limit
 * unless it already began in detached FIN_WAIT_2, as in Linux's time-wait
 * socket. Trim its buffers and, when no socket holds it, add it to the
 * TIME_WAIT run. With the run full (`tcp_tw_max`) the TIME_WAIT ends at once,
 * counted in TCPTimeWaitOverflow, as Linux's tcp_time_wait closes a
 * connection it has no bucket for. The block is freed at the next tick,
 * or at its socket's close. A socket that holds it is woken, so that a close
 * lingering in CLOSING returns, as Linux's tcp_time_wait wakes it through
 * tcp_done.
 */
static void tcp_enter_time_wait(struct tcb *tcb)
{
    if (tcb->state != TCP_FIN_WAIT_2 || tcb->sock) {
        tcb->oow_stamp = 0;
    }
    tcb->state = TCP_TIME_WAIT;
    tcb->delack_due = 0;
    tcb->timewait_until = TCP_NOW() + TCP_2MSL_TICKS;
    tcp_time_wait_trim(tcb);
    if (tcb->sock) {
        socket_tcp_closed(tcb->sock);
    }
    if (tw_count >= tcp_tw_max()) {
        net_mib.tcp_time_wait_overflow++;
        if (!tw_overflow_logged) {
            tw_overflow_logged = 1;
            klog(KLOG_INFO, "tcp",
                 "time wait: the table of %u is full, and connections skip TIME_WAIT; "
                 "TCPTimeWaitOverflow counts them",
                 (unsigned)tcp_tw_max());
        }
        tcb->timewait_until = TCP_NOW();
        tcp_by(tcb, TCP_NOW() + 1);
        return;
    }
    if (!tcb->sock) {
        tcp_tw_list(tcb, tcb->timewait_until);
    }
}

/**
 * Start the 60 s of `tcb`'s TIME_WAIT again, as Linux's
 * inet_twsk_reschedule does, keeping the block at the run's end, which is
 * ordered by the time each TIME_WAIT ends. A block that skipped TIME_WAIT
 * for a full run (`tcp_enter_time_wait`) is left to end at the next tick.
 */
static void tcp_time_wait_restart(struct tcb *tcb)
{
    if (tcb->tw_listed) {
        tcp_tw_list(tcb, TCP_NOW() + TCP_2MSL_TICKS);
    } else if (tcb->sock) {
        tcb->timewait_until = TCP_NOW() + TCP_2MSL_TICKS;
    }
}

/**
 * End the TIME_WAIT of `tcb` at once, as Linux's inet_twsk_deschedule_put
 * ends it for a reset or a new SYN: a detached block is freed, and one a
 * socket still holds leaves the table of connections as CLOSED, with no
 * error, for the socket's close to free, so that the next segment for its
 * pair finds the listener. The caller must not use a freed `tcb`.
 */
static void tcp_time_wait_kill(struct tcb *tcb)
{
    uint32_t flags;

    if (!tcb->sock) {
        tcb_free(tcb);
        return;
    }
    flags = spin_lock_irqsave(&tcp_table_lock);
    tcb_hash_del(tcb);
    spin_unlock_irqrestore(&tcp_table_lock, flags);
    tcp_closed_or_free(tcb);
}

/**
 * Take the segment `seg`, no reset, that starts at `seq` and ends before
 * `end`, its SYN and FIN counted, for `tcb` in TIME_WAIT, as Linux 6.18's
 * tcp_timewait_state_process takes one (RFC 1122, 4.2.2.13). One whose
 * timestamp is older than the connection's last (`tcp_ts_old`), counted in
 * PAWSTimewait, does neither of the next two things. One at `rcv_nxt` that
 * occupies nothing starts the 60 s again. A SYN without ACK past `rcv_nxt`, or
 * with a newer timestamp than the last, may open the pair again, which
 * `tcp_time_wait_reopen` does. Any other segment starts the 60 s again when it
 * has ACK or an old timestamp, and is acknowledged, as Linux's
 * tcp_timewait_check_oow_rate_limit answers it: one with data or a FIN and
 * no SYN always, a FIN sent again among them, and any other only when
 * `tcp_oow_limited` allows, counted in TCPACKSkippedTimeWait when not.
 * Returns 1 for the SYN that may open the pair again, or 0 when the
 * segment ends here.
 */
static int tcp_rx_time_wait(struct tcb *tcb, const struct tcp_seg *seg, uint32_t seq, uint32_t end)
{
    uint8_t flags = seg->data[13];
    int old = tcp_ts_old(tcb, seg, 0);

    if (!old && seq == tcb->rcv_nxt && end == seq) {
        tcp_time_wait_restart(tcb);
        if (seg->has_ts) {
            tcp_ts_store(tcb, seg->ts_val);
        }
        return 0;
    }
    if (!old && (flags & (TCP_SYN | TCP_ACK)) == TCP_SYN &&
        ((int32_t)(seq - tcb->rcv_nxt) > 0 ||
         (seg->has_ts && (int32_t)(tcb->ts_recent - seg->ts_val) < 0))) {
        return 1;
    }
    net_mib.tcp_paws_time_wait += old;
    if (old || (flags & TCP_ACK)) {
        tcp_time_wait_restart(tcb);
    }
    if (((flags & TCP_SYN) || end == seq) &&
        tcp_oow_limited(tcb, &net_mib.tcp_ack_skipped_time_wait)) {
        return 0;
    }
    tcp_send_flags(tcb, TCP_ACK);
    return 0;
}

/**
 * Open the pair of `tcb`, in TIME_WAIT, again for the SYN `seg` that
 * `tcp_rx_time_wait` let through, as
 * Linux's tcp_v4_rcv and tcp_v6_rcv take TCP_TW_SYN: when a listener has the
 * port (`tcp_find_listener`), the TIME_WAIT ends (`tcp_time_wait_kill`) and the
 * listener is returned with a hold, with in `seg` the initial sequence number
 * its connection must take, 65537 past the last one sent here, so that the new
 * connection's numbers lie above the old one's. With none the
 * SYN is acknowledged and NULL returned.
 */
static struct tcb *tcp_time_wait_reopen(struct tcb *tcb, struct tcp_seg *seg)
{
    uint32_t flags = spin_lock_irqsave(&tcp_table_lock);
    struct tcb *listener =
        tcp_find_listener(seg->dst_ip, seg->dst_port, seg->src_ip, seg->src_port);

    if (listener) {
        tcb_hold(listener);
    }
    spin_unlock_irqrestore(&tcp_table_lock, flags);
    if (!listener) {
        tcp_send_flags(tcb, TCP_ACK);
        return NULL;
    }
    seg->reopens = 1;
    seg->isn = tcb->snd_nxt + 65535u + 2u;
    tcp_time_wait_kill(tcb);
    return listener;
}

/**
 * Whether `tcb` must be ended with a reset at its socket's close, as
 * Linux's __tcp_close ends a connection whose receive queue held a byte
 * past copied_seq (net/ipv4/tcp.c:3085-3093): data received and never read,
 * from ESTABLISHED to LAST_ACK. A block in TIME_WAIT or CLOSED with its
 * socket still attached is one Linux's full socket has left for TCP_CLOSE
 * already (tcp_time_wait, tcp_done), which its close frees with no reset.
 * Bytes held past a hole do not count, as Linux's out-of-order queue does
 * not.
 */
static int tcp_unread_on_close(const struct tcb *tcb)
{
    return tcb->state >= TCP_ESTABLISHED && tcb->state != TCP_TIME_WAIT &&
           tcb->recv_tail != tcb->recv_head;
}

/**
 * End `tcb`, whose socket closed with received data unread, with a reset
 * and free it, as Linux's __tcp_close counts TCPAbortOnClose, moves to
 * TCP_CLOSE and sends tcp_send_active_reset (net/ipv4/tcp.c:3109-3113): an
 * RST and ACK at snd_nxt, tcp_acceptable_seq's answer while the peer's
 * window covers it (net/ipv4/tcp_output.c:3661-3662), and RFC 1122,
 * 4.2.2.13, has the peer told that data was lost. The move to TCP_CLOSE
 * counts EstabResets from ESTABLISHED and CLOSE_WAIT (`tcp_count_end`).
 * The caller must not use `tcb` afterwards.
 */
static void tcp_abort_on_close(struct tcb *tcb)
{
    net_mib.tcp_abort_on_close++;
    (void)tcp_emit_flags(tcb, TCP_RST | TCP_ACK, tcb->snd_nxt);
    tcp_count_end(tcb->state);
    tcb_free(tcb);
}

/**
 * FIN_WAIT_1, CLOSING, LAST_ACK and TIME_WAIT follow a shutdown: the FIN
 * went, and the block finishes the close without its socket, as it does
 * after a close. A detached block that still sends starts its limit,
 * TCP_ORPHAN_TICKS, here. Data the reader left unread ends the connection
 * with a reset instead (`tcp_abort_on_close`).
 */
void tcp_close(struct socket *sock)
{
    struct tcb *tcb;
    uint32_t flags;

    if (!sock || !sock->tcb)
        return;
    tcb = sock->tcb;

    flags = net_enter();

    sock->tcb = NULL;
    tcb->sock = NULL;
    if (tcb->state == TCP_LISTEN) {
        tcp_free_half_opens(sock);
    }
    if (tcp_unread_on_close(tcb)) {
        tcp_abort_on_close(tcb);
        net_unlock(flags);
        return;
    }

    switch (tcb->state) {
    case TCP_ESTABLISHED:
    case TCP_CLOSE_WAIT:
        tcb->timewait_until = tcp_due(tcb, TCP_ORPHAN_TICKS);
        tcb->fin_pending = 1;
        tcp_pump(tcb);
        break;
    case TCP_FIN_WAIT_2:
        tcb->oow_stamp = 0; /* new FIN_WAIT_2 record on Linux */
        tcb->timewait_until = tcp_due(tcb, TCP_FIN_WAIT2_TICKS);
        break;
    case TCP_FIN_WAIT_1:
    case TCP_CLOSING:
    case TCP_LAST_ACK:
        tcb->timewait_until = tcp_due(tcb, TCP_ORPHAN_TICKS);
        break;
    case TCP_TIME_WAIT:
        if ((int32_t)(TCP_NOW() - tcb->timewait_until) >= 0) {
            tcb_free(tcb);
            break;
        }
        tcp_time_wait_trim(tcb);
        tcp_tw_list(tcb, tcb->timewait_until);
        break;
    case TCP_CLOSED:
    case TCP_LISTEN:
    case TCP_SYN_SENT:
    case TCP_SYN_RCVD:
    default:
        tcb_free(tcb);
        break;
    }

    net_unlock(flags);
}

/**
 * The states are numbered so that ESTABLISHED and every closing state compare
 * at least TCP_ESTABLISHED; the handshake states, LISTEN and CLOSED have no
 * peer.
 */
int tcp_is_connected(struct socket *sock)
{
    return sock && sock->type == SOCK_STREAM && !sock->listening && sock->tcb &&
           sock->tcb->state >= TCP_ESTABLISHED;
}

int tcp_queue_bytes(struct socket *sock, int which, uint32_t *out)
{
    const struct tcb *tcb = sock->tcb;
    uint32_t n = 0;
    int fin;

    if (sock->listening || (tcb && tcb->state == TCP_LISTEN)) {
        return -EINVAL;
    }
    if (tcb && tcb->state != TCP_SYN_SENT && tcb->state != TCP_SYN_RCVD) {
        if (which == TCP_QUEUE_IN) {
            n = tcb->recv.blocks != 0 ? tcb->recv_tail - tcb->recv_head : 0;
            if (!(sock->sockflags & SOCK_F_OOBINLINE) && tcp_mark_from(tcb, tcb->recv_head) < n) {
                n = tcp_mark_from(tcb, tcb->recv_head); /* a read stops there */
            }
        } else if (tcb->state != TCP_CLOSED && tcb->state != TCP_TIME_WAIT) {
            /* A FIN is sent and unacknowledged in these three states. */
            fin = tcb->state == TCP_FIN_WAIT_1 || tcb->state == TCP_CLOSING ||
                  tcb->state == TCP_LAST_ACK;
            n = which == TCP_QUEUE_OUT
                    ? tcb->send_tail - tcb->send_ack + (uint32_t)(tcb->fin_pending || fin)
                    : tcb->send_tail - tcb->send_head + (uint32_t)(tcb->fin_pending != 0);
        }
    }
    *out = n;
    return 0;
}

/**
 * A segment received sets `rcv_wnd` again, so the peer learns of a window
 * that shrank. A window grows when the reader moves `recv_head` in a system
 * call, which sends nothing, so it is announced here; without the
 * announcement a peer that filled the ring waits for its own persist timer
 * before probing again.
 *
 * FIN_WAIT_1 and FIN_WAIT_2 are among the states updated, since a reader
 * that shut down its sending half goes on reading. CLOSE_WAIT is not: it is
 * entered on the peer's FIN, after which the peer sends no data. Nor is a
 * socket shut for receiving, as Linux's tcp_cleanup_rbuf announces no window
 * after RCV_SHUTDOWN (net/ipv4/tcp.c:1489).
 *
 * Under `tcp_delack` the read follows the rest of tcp_cleanup_rbuf. A held
 * acknowledgement goes out at once when more than `rcv_mss` is
 * unacknowledged, or when the read emptied the ring after a segment that
 * ended a write of the peer's (`ack_pushed`), in ping-pong mode only after
 * two, since there the answer will carry it. Otherwise a window is
 * announced only while the peer has no more than half the ring left, and
 * only when the new one is at least twice what it has.
 */
/**
 * Whether a read makes the acknowledgement `tcb` holds due, as Linux's
 * tcp_cleanup_rbuf judges it: more than `rcv_mss` is unacknowledged, or
 * the ring is empty after a segment that ended a write of the peer's, two
 * in ping-pong mode.
 */
static int tcp_read_acks(const struct tcb *tcb)
{
    return tcb->delack_due != 0 &&
           (tcb->rcv_nxt - tcb->rcv_acked > tcb->rcv_mss ||
            ((tcb->ack_pushed == 2 || (tcb->ack_pushed == 1 && !tcb->pingpong)) &&
             tcb->recv_tail == tcb->recv_head));
}

/**
 * The window a read that reopened the ring of `tcb` announces, or 0 to
 * stay quiet. Under `tcp_delack` it is Linux's tcp_cleanup_rbuf: the
 * window as it stands, in whole units of the window scale, announced while
 * the peer has no more than half the largest window left and when it is at
 * least twice what the peer has, and never below `rcv_mss`.
 * Otherwise it is RFC 1122's rule of `rcvwnd_update`.
 */
static uint32_t tcp_read_window(const struct tcb *tcb)
{
    uint32_t most = (uint32_t)TCP_WINDOW_SIZE << tcb->rcv_wscale, size = tcp_rcv_space(tcb);
    uint32_t wnd, left, clamp;

    if (!tcp_delack || !tcb->rcv_adv_set) {
        return rcvwnd_update(tcb->rcv_wnd, tcb->recv_tail - tcb->recv_head, size, most, TCP_MSS);
    }
    wnd = tcp_rcv_window(tcb) & ~((1u << tcb->rcv_wscale) - 1u);
    left = tcb->rcv_adv - tcb->rcv_nxt;
    clamp = most > size ? size : most;
    if ((int32_t)left < 0) {
        left = 0;
    }
    if (wnd < tcb->rcv_mss || 2u * left > clamp || wnd < 2u * left) {
        return 0;
    }
    return wnd;
}

/**
 * The work of a read on `sock`'s connection `tcb`, Linux's tcp_cleanup_rbuf:
 * send the acknowledgement the read makes due (`tcp_read_acks`), or else,
 * in ESTABLISHED, FIN_WAIT_1 and FIN_WAIT_2 and while the socket is not
 * shut for receiving, announce the window the read reopened
 * (`tcp_read_window`). A read that makes neither due sends nothing, and takes
 * no lock but the socket's.
 */
static void tcp_cleanup_rbuf(struct socket *sock, struct tcb *tcb)
{
    uint32_t wnd, flags;

    if (tcp_read_acks(tcb)) {
        flags = net_enter();
        tcb->rcv_wnd = tcp_rcv_window(tcb);
        tcp_send_flags(tcb, TCP_ACK);
        net_unlock(flags);
        return;
    }
    if ((sock->shutdown & SOCK_RCV_SHUTDOWN) ||
        (tcb->state != TCP_ESTABLISHED && tcb->state != TCP_FIN_WAIT_1 &&
         tcb->state != TCP_FIN_WAIT_2)) {
        return;
    }
    wnd = tcp_read_window(tcb);
    if (wnd != 0u) {
        flags = net_enter();
        tcb->rcv_wnd = wnd;
        tcp_send_flags(tcb, TCP_ACK);
        net_unlock(flags);
    }
}

void tcp_window_update(struct socket *sock)
{
    struct tcb *tcb = sock ? sock->tcb : NULL;

    if (tcb && (tcb->state == TCP_ESTABLISHED || tcb->state == TCP_FIN_WAIT_1 ||
                tcb->state == TCP_FIN_WAIT_2)) {
        tcp_rcv_adjust(tcb);
        tcp_cleanup_rbuf(sock, tcb);
    }
}

/**
 * TCP_QUICKACK, as Linux's __tcp_sock_set_quickack: 0 puts the connection
 * in ping-pong mode; any other value ends it and, in ESTABLISHED or
 * CLOSE_WAIT with an acknowledgement held, does what a read does with the
 * held acknowledgement taken as ending a write of the peer's
 * (`tcp_cleanup_rbuf`), so that it goes when the ring is empty or more
 * than `rcv_mss` is unacknowledged; then an even value puts the mode back.
 * A socket with no connection keeps the mode for the one `connect` opens.
 */
void tcp_quickack_set(struct socket *sock, int val)
{
    struct tcb *tcb = sock->tcb;

    sock->quickack_off = val == 0;
    if (tcb && !val) {
        tcb->pingpong = 1;
    } else if (tcb) {
        tcb->pingpong = 0;
        if ((tcb->state == TCP_ESTABLISHED || tcb->state == TCP_CLOSE_WAIT) &&
            tcb->delack_due != 0) {
            if (tcb->ack_pushed == 0) {
                tcb->ack_pushed = 1;
            }
            tcp_cleanup_rbuf(sock, tcb);
            if (!(val & 1)) {
                tcb->pingpong = 1;
            }
        }
    }
}

int tcp_quickack_get(const struct socket *sock)
{
    return sock->tcb ? !sock->tcb->pingpong : !sock->quickack_off;
}

/**
 * Move `snd_una` and `send_ack` for an acknowledgement inside the window, in
 * a state where this side's FIN may be outstanding. The FIN's sequence
 * number is not data in the ring, so `send_ack` moves by the data
 * acknowledged only, at most the ring's sent bytes; this keeps the
 * retransmission timer from sending acknowledged data again after the FIN is
 * sent. The caller has checked snd_una < ack_num <= snd_nxt. A fast resend
 * still owed is dropped, since its hole was at the old `snd_una`. A SYN
 * still unacknowledged (`syn_unacked`) is acknowledged by any such number,
 * and its slot in the ring and its retransmission go with it.
 *
 * An acknowledgement that reaches `recover` ends a loss recovery, a fast one
 * with the congestion window set to the threshold. Outside a recovery
 * `recover` follows the acknowledged data, one byte behind it, so the test
 * that keeps duplicates of a recovery's last acknowledgement from beginning
 * another stays in range over any length of stream.
 */
static void tcp_ack_data(struct tcb *tcb, uint32_t ack_num)
{
    uint32_t acked = ack_num - tcb->snd_una;
    uint32_t ring = tcb->send_head - tcb->send_ack, was = tcb->send_ack;

    tcb->send_ack += (acked < ring) ? acked : ring;
    tcp_buf_drop(&tcb->send, was, tcb->send_ack);
    tcb->mem_due = 0; /* a send refused memory may ask again */
    tcb->snd_acked = acked > 0xFFFFFFFFu - tcb->snd_acked ? 0xFFFFFFFFu : tcb->snd_acked + acked;
    if (tcb->syn_unacked) {
        tcb->syn_unacked = 0;
        if (tcb->retx_flags & TCP_SYN) {
            tcb->retx_flags = 0;
        }
    }
    if (tcb->snd_up - tcb->snd_una <= acked) {
        tcb->snd_up = ack_num; /* the urgent byte is acknowledged */
    }
    tcb->snd_una = ack_num;
    tcp_sent_acked(tcb);
    tcp_sack_trim(tcb);
    if (tcb->sack_stale && (int32_t)(ack_num - tcb->sack_stale_end) >= 0) {
        tcb->sack_stale = 0;
    }
    tcb->soft_error = 0;
    tcb->dup_acks = 0;
    tcb->fast_pending = 0;
    if ((tcb->recovering == TCP_RECOVER_RTO || tcb->sack_recovery) &&
        (int32_t)(tcb->retx_nxt - ack_num) < 0) {
        tcb->retx_nxt = ack_num;
    }
    if (tcb->recovering && (int32_t)(ack_num - tcb->recover) >= 0) {
        if (tcb->recovering == TCP_RECOVER_FAST) {
            tcb->cwnd = tcb->ssthresh;
        }
        tcb->recovering = 0;
        tcb->sack_recovery = 0;
    } else if (!tcb->recovering) {
        tcb->recover = ack_num - 1;
    }
}

/**
 * Fold a round trip of `us` microseconds into the estimate `ss -i` reports,
 * by RFC 6298's weights, as the tick estimate beside it is folded.
 */
static void tcp_rtt_us(struct tcb *tcb, uint32_t us)
{
    uint32_t delta;

    if (us == 0) {
        us = 1;
    }
    if (tcb->srtt_us == 0) {
        tcb->srtt_us = us << 3;
        tcb->rttvar_us = us << 1;
        return;
    }
    delta = (tcb->srtt_us >> 3) > us ? (tcb->srtt_us >> 3) - us : us - (tcb->srtt_us >> 3);
    tcb->rttvar_us = tcb->rttvar_us - (tcb->rttvar_us >> 2) + delta;
    tcb->srtt_us = tcb->srtt_us - (tcb->srtt_us >> 3) + us;
}

/** Fold a round trip of `rtt` ticks into the smoothed one of `tcb` and its
 * deviation, and set the retransmission timeout by them (RFC 6298). */
static void tcp_rtt_ticks(struct tcb *tcb, uint32_t rtt)
{
    uint32_t delta;

    if (rtt == 0)
        rtt = 1;
    if (tcb->srtt == 0) {
        tcb->srtt = rtt << 3;
        tcb->rttvar = rtt << 1;
    } else {
        delta = ((tcb->srtt >> 3) > rtt) ? (tcb->srtt >> 3) - rtt : rtt - (tcb->srtt >> 3);
        tcb->rttvar = tcb->rttvar - (tcb->rttvar >> 2) + delta;
        tcb->srtt = tcb->srtt - (tcb->srtt >> 3) + rtt;
    }
    tcb->rto = (tcb->srtt >> 3) + tcb->rttvar;
    if (tcb->rto < TCP_RTO_MIN)
        tcb->rto = TCP_RTO_MIN;
    if (tcb->rto > TCP_RTO_MAX)
        tcb->rto = TCP_RTO_MAX;
}

/* The oldest echo a round trip is timed by, as on Linux: 2^31 microseconds. */
#define TCP_TS_AGE_MAX 2147483u

/**
 * Time a round trip of `tcb` by the timestamp of its own that `seg` echoes,
 * when that acknowledges new data and no sample runs (`rtt_start`), as after a
 * loss: the echo tells which send of the data it answers (RFC 7323, section 4),
 * which the acknowledgement alone does not. The timeout the loss doubled so
 * falls with the first acknowledgement after it, as Linux's
 * tcp_ack_update_rtt has it, and not with that of data sent later.
 */
static void tcp_ts_rtt(struct tcb *tcb, const struct tcp_seg *seg)
{
    uint32_t ack_num = read32be(seg->data + 8), age = tcp_ts_now(tcb) - seg->ts_ecr;

    if (seg->has_ts && seg->ts_ecr != 0 && tcb->rtt_start == 0 && age < TCP_TS_AGE_MAX &&
        (seg->data[13] & TCP_ACK) && (int32_t)(ack_num - tcb->snd_una) > 0 &&
        (int32_t)(ack_num - tcb->snd_nxt) <= 0) {
        tcp_rtt_ticks(tcb, age * TICK_HZ / 1000u);
    }
}

/**
 * End the slow start of `tcb` before it loses anything, at an
 * acknowledgement up to `ack` of data sent once that came at `now`, `us`
 * microseconds after the data went, by the two rules of hystart_update in
 * Linux's tcp_cubic.c. A round is the data in flight when its first
 * acknowledgement came. By the first rule the acknowledgements of a round,
 * each within TCP_HYSTART_ACK_DELTA of the one before, have come for more
 * than half the least round trip: the path's narrowest link carries the
 * window in that time, and a window twice as large would fill its queue. By
 * the second the round trip has grown, so the queue has begun to fill. The
 * threshold becomes the window as it is. Linux adds to the first rule's
 * half up to a millisecond that the receiver may have held its
 * acknowledgements, which is not here.
 */
static void tcp_hystart(struct tcb *tcb, uint32_t ack, uint32_t now, uint32_t us)
{
    uint32_t more;
    int found = 0;

    if (us == 0) {
        us = 1;
    }
    if (tcb->hs_min_us == 0 || us < tcb->hs_min_us) {
        tcb->hs_min_us = us;
    }
    if (tcb->hs_found || tcb->cwnd < TCP_HYSTART_LOW_WINDOW * tcb->snd_mss) {
        return;
    }
    if (!tcb->hs_on || (int32_t)(ack - tcb->hs_end) > 0) {
        tcb->hs_on = 1;
        tcb->hs_end = tcb->snd_nxt;
        tcb->hs_curr_us = us;
        tcb->hs_samples = 0;
        tcb->hs_round_us = now;
        tcb->hs_last_us = now;
    }
    if (now - tcb->hs_last_us <= TCP_HYSTART_ACK_DELTA) {
        tcb->hs_last_us = now;
        found = now - tcb->hs_round_us > tcb->hs_min_us >> 1;
    }
    if (us < tcb->hs_curr_us) {
        tcb->hs_curr_us = us;
    }
    if (tcb->hs_samples < TCP_HYSTART_MIN_SAMPLES) {
        tcb->hs_samples++;
    } else {
        more = tcb->hs_min_us >> 3;
        if (more < TCP_HYSTART_DELAY_MIN) {
            more = TCP_HYSTART_DELAY_MIN;
        }
        if (more > TCP_HYSTART_DELAY_MAX) {
            more = TCP_HYSTART_DELAY_MAX;
        }
        found = found || tcb->hs_curr_us > tcb->hs_min_us + more;
    }
    if (found) {
        tcb->hs_found = 1;
        tcb->ssthresh = tcb->cwnd;
    }
}

/**
 * Take an acknowledgement of new data, in any state where sent data awaits
 * one: the round-trip sample it ends, the ring and the sequence space, the
 * peer's window, the congestion window's growth or the recovery's next step,
 * the timer, a detached block's limit, and then whatever can be sent. The
 * timeouts in a row start again (`rto_backoff`), but their give-up keeps
 * counting from the loss's first retransmission (`retx_stamp`) until the
 * recovery ends, as Linux keeps retrans_stamp while data sent again is
 * unacknowledged. In a fast recovery without SACK ranges that the
 * acknowledgement does not end, the next hole is sent at once and the
 * congestion window is deflated by the bytes acknowledged, plus one segment
 * (RFC 6582); in one with them, the pump sends the next holes as the pipe
 * allows (`tcp_sack_send`). The acknowledgement of a probe of a larger
 * size makes that size the connection's. The caller has checked that the
 * acknowledgement is inside (snd_una, snd_nxt]. The send buffer grows when
 * it was what held the data (`tcp_snd_adjust`), and the writers of the socket
 * are woken, since the ring has room.
 */
static void tcp_take_ack(struct tcb *tcb, uint32_t ack_num, uint32_t window)
{
    uint32_t acked = ack_num - tcb->snd_una;
    uint32_t queued = tcb->send_tail - tcb->send_ack;
    int was = tcb->recovering;
    int was_fast = was == TCP_RECOVER_FAST, was_lost = was != 0;

    if (!was && tcb->cwnd < tcb->ssthresh) {
        const struct tcp_sent_run *run = tcp_sent_of(tcb, ack_num);

        if (run) {
            uint32_t now = timer_now_us();

            tcp_hystart(tcb, ack_num, now, now - run->us);
        }
    }

    if (tcb->rtt_start != 0 && (int32_t)(ack_num - tcb->rtt_seq) >= 0) {
        tcp_rtt_ticks(tcb, TCP_NOW() - (tcb->rtt_start - 1));
        tcb->rtt_start = 0;
        tcp_rtt_us(tcb, timer_now_us() - tcb->rtt_start_us);
    }

    tcp_ack_data(tcb, ack_num);
    tcp_take_wnd(tcb, window);
    tcb->rto_backoff = 0;
    tcp_undo_ack(tcb, was);
    tcb->ack_original = 0;
    tcp_reo_step(tcb, ack_num);
    if (!tcb->recovering) {
        tcb->retx_stamp = 0;
        tcb->retx_ts_on = 0;
    }
    if (tcb->probe_size != 0 && (int32_t)(ack_num - (tcb->probe_seq + tcb->probe_size)) >= 0) {
        tcb->snd_mss = tcb->probe_size;
        tcb->probe_size = 0;
        tcb->probe_after = TCP_NOW();
        net_mib.tcp_mtup_success++;
    }
    if (!tcb->sock) {
        tcb->timewait_until = tcp_due(tcb, TCP_ORPHAN_TICKS);
    }

    if (was_fast) {
        if (tcb->recovering && !tcb->sack_recovery) {
            int n;

            tcb->cwnd = (tcb->cwnd > acked ? tcb->cwnd - acked : 0) + tcb->snd_mss;
            n = tcp_resend(tcb, tcb->snd_una, tcb->snd_mss);
            tcb->fast_pending = n < 0;
            net_mib.tcp_fast_retrans += n > 0;
        }
    } else {
        tcp_ack_grow(tcb, was_lost && acked > tcb->snd_mss ? tcb->snd_mss : acked);
    }

    if (tcb->snd_una == tcb->snd_nxt) {
        tcb->rto_due = 0;
        tcb->zwp_due = 0;
        tcb->reo_due = 0;
        tcb->rack_on = 0;
        tcb->rack_advanced = 0;
    } else {
        tcb->rto_due = tcp_due(tcb, tcb->rto);
        (void)tcp_rack_detect(tcb, 0);
    }
    tcp_arm_zwp(tcb);
    tcp_pump(tcb);
    if (tcb->sock) {
        tcp_snd_adjust(tcb, queued / 2u >= tcp_snd_limit(tcb->sock) / 3u);
        socket_tcp_writable(tcb->sock);
    }
}

/**
 * Grow the congestion window for an acknowledgement of `acked` bytes of new
 * data: by those bytes in slow start, up to the threshold, and by a segment for
 * each window of them after it, as Linux's tcp_slow_start and
 * tcp_cong_avoid_ai count what is acknowledged and not the acknowledgements, of
 * which a peer that joins the segments it receives sends one for many. It
 * grows only while it is what holds the sender back, as Linux's
 * tcp_is_cwnd_limited says: the last output filled it, or, in slow start,
 * it is less than twice the most that was in flight, so that a program
 * that sends little does not earn a window the path was never asked for.
 * After a
 * timeout the caller counts no more than a segment, since such an
 * acknowledgement may cover data that arrived before the loss (RFC 3465,
 * section 2.3).
 */
static void tcp_ack_grow(struct tcb *tcb, uint32_t acked)
{
    if (!tcb->cwnd_limited && (tcb->cwnd >= tcb->ssthresh || tcb->cwnd / 2u >= tcb->flight_max)) {
        return;
    }
    if (tcb->cwnd < tcb->ssthresh) {
        uint32_t room = tcb->ssthresh - tcb->cwnd;

        tcb->cwnd += acked < room ? acked : room;
    } else {
        uint32_t segs = tcb->cwnd / tcb->snd_mss;
        uint32_t inc = acked / (segs ? segs : 1u);

        tcb->cwnd += inc ? inc : 1u;
    }
}

/**
 * Take `len` bytes of in-order data and return how many to move `rcv_nxt`
 * by. A socket gets the data, and may take less than `len` when its receive
 * ring is nearly full, so that the peer sends the rest again. A block whose
 * socket `tcp_close` detached has no reader, and new data ends it with a
 * reset before it gets here (`tcp_rx_closed_data`); were any to come, it
 * would be taken whole and dropped.
 */
static uint16_t tcp_accept_data(struct tcb *tcb, const uint8_t *payload, uint16_t len)
{
    if (tcb->sock) {
        return socket_tcp_deliver(tcb->sock, payload, len);
    }
    return len;
}

/**
 * Record that the sequence numbers [start, end) are kept past a hole, merged
 * with the ranges they overlap or touch. Returns 1, or 0 for a range that
 * would be one more than TCP_OOO_RANGES, which is not recorded and whose
 * bytes the peer sends again.
 */
static int tcp_ooo_add(struct tcb *tcb, uint32_t start, uint32_t end)
{
    int i, j;

    for (i = 0; i < tcb->ooo_count; i++) {
        if ((int32_t)(end - tcb->ooo_start[i]) < 0) {
            break;
        }
        if ((int32_t)(start - tcb->ooo_end[i]) <= 0) {
            if ((int32_t)(start - tcb->ooo_start[i]) < 0)
                tcb->ooo_start[i] = start;
            if ((int32_t)(end - tcb->ooo_end[i]) > 0)
                tcb->ooo_end[i] = end;
            while (i + 1 < tcb->ooo_count &&
                   (int32_t)(tcb->ooo_start[i + 1] - tcb->ooo_end[i]) <= 0) {
                if ((int32_t)(tcb->ooo_end[i + 1] - tcb->ooo_end[i]) > 0)
                    tcb->ooo_end[i] = tcb->ooo_end[i + 1];
                for (j = i + 1; j + 1 < tcb->ooo_count; j++) {
                    tcb->ooo_start[j] = tcb->ooo_start[j + 1];
                    tcb->ooo_end[j] = tcb->ooo_end[j + 1];
                }
                tcb->ooo_count--;
            }
            return 1;
        }
    }
    if (tcb->ooo_count == TCP_OOO_RANGES) {
        return 0;
    }
    for (j = tcb->ooo_count; j > i; j--) {
        tcb->ooo_start[j] = tcb->ooo_start[j - 1];
        tcb->ooo_end[j] = tcb->ooo_end[j - 1];
    }
    tcb->ooo_start[i] = start;
    tcb->ooo_end[i] = end;
    tcb->ooo_count++;
    return 1;
}

/** Forget the first kept range, which rcv_nxt has reached. */
static void tcp_ooo_drop_first(struct tcb *tcb)
{
    int j;

    for (j = 0; j + 1 < tcb->ooo_count; j++) {
        tcb->ooo_start[j] = tcb->ooo_start[j + 1];
        tcb->ooo_end[j] = tcb->ooo_end[j + 1];
    }
    tcb->ooo_count--;
}

/**
 * Note that the sequence numbers [start, end) of `tcb` came a second time,
 * for the next acknowledgement to report (`tcp_sack_option`), in place of
 * any noted before, as Linux's tcp_dsack_set: counted in TCPDSACKOldSent
 * when they begin below rcv_nxt and in TCPDSACKOfoSent when they are kept
 * past a hole. The sender takes back by it a cut of its window that a late
 * segment, and no lost one, made it take. A connection without SACK notes
 * nothing.
 */
static void tcp_dsack_set(struct tcb *tcb, uint32_t start, uint32_t end)
{
    if (!tcb->sack_ok) {
        return;
    }
    if ((int32_t)(start - tcb->rcv_nxt) < 0) {
        net_mib.tcp_dsack_old_sent++;
    } else {
        net_mib.tcp_dsack_ofo_sent++;
    }
    tcb->dsack = 1;
    tcb->dsack_start = start;
    tcb->dsack_end = end;
}

/** Note [start, end) as `tcp_dsack_set` does or, when a range is noted that
 * they overlap or touch, widen that range to hold them, as Linux's
 * tcp_dsack_extend; numbers apart from the range noted are left out, since
 * an acknowledgement reports one. */
static void tcp_dsack_extend(struct tcb *tcb, uint32_t start, uint32_t end)
{
    if (!tcb->dsack) {
        tcp_dsack_set(tcb, start, end);
    } else if ((int32_t)(start - tcb->dsack_end) <= 0 && (int32_t)(tcb->dsack_start - end) <= 0) {
        if ((int32_t)(start - tcb->dsack_start) < 0) {
            tcb->dsack_start = start;
        }
        if ((int32_t)(end - tcb->dsack_end) > 0) {
            tcb->dsack_end = end;
        }
    }
}

/** Note what of [start, end), a segment past a hole, is kept already: its
 * part in the first kept range it meets, as Linux's tcp_data_queue_ofo notes
 * the part of a segment that its queue holds. */
static void tcp_dsack_kept(struct tcb *tcb, uint32_t start, uint32_t end)
{
    int i;

    for (i = 0; i < tcb->ooo_count; i++) {
        uint32_t from = tcb->ooo_start[i], to = tcb->ooo_end[i];

        if ((int32_t)(start - from) > 0) {
            from = start;
        }
        if ((int32_t)(end - to) < 0) {
            to = end;
        }
        if ((int32_t)(to - from) > 0) {
            tcp_dsack_extend(tcb, from, to);
        }
    }
}

/** Note `seq`, the start of a segment just kept past a hole, as the newest
 * of the segments whose ranges an acknowledgement names first. */
static void tcp_sack_note(struct tcb *tcb, uint32_t seq)
{
    int i;

    if (tcb->sack_recent_count < TCP_SACK_BLOCKS) {
        tcb->sack_recent_count++;
    }
    for (i = tcb->sack_recent_count - 1; i > 0; i--) {
        tcb->sack_recent[i] = tcb->sack_recent[i - 1];
    }
    tcb->sack_recent[0] = seq;
}

/**
 * Take the `len` bytes of data at `payload` of a segment that starts at
 * `seq`, with a FIN after them when `fin` is set, as Linux's tcp_data_queue
 * takes it (RFC 9293, section 3.10.7.4). Bytes before rcv_nxt were taken
 * already and are skipped; a segment that ends at or before rcv_nxt, its
 * FIN counted, was taken whole and goes no further (`tcp_rx_resent` counts
 * it). Data that starts at or past the right edge of the windows offered
 * (`rcv_adv`) is dropped, as tcp_data_queue drops it, a closed window's
 * above all: free space that rounds down to a window of 0 takes no
 * zero-window probe of one byte, and a segment whose data was all taken
 * before loses its FIN with the rest. Data at rcv_nxt is delivered, with
 * the kept ranges it reaches; data past it, which a lost segment left a
 * hole before, is kept in the receive ring, so that the resend of the lost
 * segment makes the whole run readable and the peer, whose acknowledgement
 * then covers it, does not send it again. A segment taken at rcv_nxt
 * stamps `ka_since`, as tcp_event_data_recv stamps lrcvtime for a segment
 * with data queued, even when only its FIN is new; a FIN without data
 * stamps nothing here. The caller acknowledges the segment either way.
 *
 * What the segment brings a second time is noted for that acknowledgement
 * to report, as tcp_data_queue, tcp_data_queue_ofo and tcp_ofo_queue note
 * it: its bytes before rcv_nxt, though the window then drops the rest; its
 * part in a kept range; and the head of a kept range that data at rcv_nxt
 * ran into. A segment taken whole before is noted by `tcp_rx_resent`.
 *
 * @return 0 when the window dropped the segment, whose FIN must then not
 * be taken; 1 otherwise.
 */
static int tcp_take_data(struct tcb *tcb, uint32_t seq, const uint8_t *payload, uint16_t len,
                         int fin)
{
    uint32_t skip = 0, n, high;
    uint16_t took;

    if ((int32_t)(seq - tcb->rcv_nxt) < 0) {
        skip = tcb->rcv_nxt - seq;
        if (skip > len || (skip == len && !fin)) {
            return 1;
        }
        tcp_dsack_set(tcb, seq, tcb->rcv_nxt);
        payload += skip;
        len = (uint16_t)(len - skip);
        seq = tcb->rcv_nxt;
    }
    if (tcb->rcv_adv_set && (int32_t)(seq - tcb->rcv_adv) >= 0) {
        tcp_enter_quickack(tcb); /* Linux's out_of_window, a probe's too */
        return 0;
    }
    if (seq != tcb->rcv_nxt) {
        if (tcb->sock) {
            tcp_dsack_kept(tcb, seq, seq + len);
            took = socket_tcp_hold(tcb->sock, seq - tcb->rcv_nxt, payload, len);
            if (took > 0 && tcp_ooo_add(tcb, seq, seq + took)) {
                tcp_sack_note(tcb, seq);
                tcp_rcv_hole(tcb);
            } else if (tcb->dsack) {
                tcp_sack_note(tcb, tcb->dsack_start);
            }
        }
        return 1;
    }
    took = len > 0 ? tcp_accept_data(tcb, payload, len) : 0;
    tcb->rcv_nxt += took;
    tcb->bytes_received += took;
    if (took > 0 || (len == 0 && skip > 0)) {
        tcb->ka_since = TCP_NOW();
    }
    high = tcb->rcv_nxt;
    while (tcb->ooo_count > 0 && (int32_t)(tcb->ooo_start[0] - tcb->rcv_nxt) <= 0) {
        if ((int32_t)(tcb->ooo_start[0] - high) < 0) {
            tcp_dsack_extend(tcb, tcb->ooo_start[0],
                             (int32_t)(tcb->ooo_end[0] - high) < 0 ? tcb->ooo_end[0] : high);
        }
        if ((int32_t)(tcb->ooo_end[0] - tcb->rcv_nxt) > 0) {
            n = tcb->ooo_end[0] - tcb->rcv_nxt;
            socket_tcp_release(tcb->sock, n);
            tcb->rcv_nxt += n;
            tcb->bytes_received += n;
        }
        tcp_ooo_drop_first(tcb);
    }
    if (took > 0) {
        tcp_rcv_measure(tcb);
    }
    return 1;
}

/**
 * Free a passive block that never reached an accept queue, with its socket,
 * which no descriptor holds. The caller has the socket and holds the block.
 */
static void tcp_free_half_open(struct tcb *tcb)
{
    struct socket *s = tcb->sock;

    tcb->sock = NULL;
    if (s) {
        s->tcb = NULL;
        socket_unref_locked(s);
    }
    tcb_free(tcb);
}

/** A passive handshake made by `listener`, with a hold, or NULL when none is
 * left. */
static struct tcb *tcp_half_open(const struct socket *listener)
{
    uint32_t flags = spin_lock_irqsave(&tcp_table_lock);
    struct tcb *t = tcbs;

    while (t && t != tw_first && (t->listener != listener || t->state != TCP_SYN_RCVD)) {
        t = t->next;
    }
    if (t == tw_first) {
        t = NULL;
    }
    if (t) {
        tcb_hold(t);
    }
    spin_unlock_irqrestore(&tcp_table_lock, flags);
    return t;
}

/**
 * Free the passive handshakes made by `listener`, with their sockets.
 *
 * Nobody is left to accept them, and a listener opened on the port later
 * must not take a connection that began under this one, with this one's
 * owner; Linux drops them the same way. The peer's final acknowledgement then
 * finds no block, and is answered with a reset, by a listener opened since too
 * (`tcp_rx_syn`). One whose handshake ends between the search and its lock is
 * the accept queue's (`socket_tcp_accept`). The caller has the listener, so no
 * handshake begins.
 */
static void tcp_free_half_opens(const struct socket *listener)
{
    struct tcb *t;

    while ((t = tcp_half_open(listener)) != NULL) {
        uint32_t flags = socket_lock_spin(t->sk);

        if (t->in_use && t->state == TCP_SYN_RCVD) {
            tcp_free_half_open(t);
        }
        socket_unlock_spin(t->sk, flags);
        tcb_put(t);
    }
}

/**
 * Whether the connection `tcb`, past its handshake and before TIME_WAIT,
 * judges each segment by its receive window (`tcp_rx_check`), as Linux's
 * tcp_rcv_established and tcp_rcv_state_process judge it with
 * tcp_validate_incoming.
 */
static int tcp_synced(const struct tcb *tcb)
{
    return tcb->state >= TCP_ESTABLISHED && tcb->state != TCP_TIME_WAIT;
}

/**
 * Whether a segment that starts at `seq` and ends before `end`, its SYN and
 * FIN counted, is inside the receive window of `tcb`, as Linux's
 * tcp_sequence judges it: it does not end before `rcv_wup`, and does not
 * start past the right edge of the windows offered (`rcv_adv`), or past
 * `rcv_nxt` when that is later. Its data need not fit, so a probe of a
 * closed window, a byte at rcv_nxt, is inside. Before this side has
 * offered a window every segment is.
 */
static int tcp_in_window(const struct tcb *tcb, uint32_t seq, uint32_t end)
{
    uint32_t edge = tcb->rcv_nxt;

    if (!tcb->rcv_adv_set) {
        return 1;
    }
    if ((int32_t)(tcb->rcv_adv - edge) > 0) {
        edge = tcb->rcv_adv;
    }
    return (int32_t)(end - tcb->rcv_wup) >= 0 && (int32_t)(seq - edge) <= 0;
}

/**
 * Whether the acknowledgement that would answer a segment `tcb` cannot
 * accept must be held back, as Linux's __tcp_oow_rate_limited says: when
 * one went less than TCP_INVALID_RATELIMIT ago, which counts in
 * `*skipped`. Otherwise `oow_stamp` takes this tick, and it may go.
 */
static int tcp_oow_limited(struct tcb *tcb, uint32_t *skipped)
{
    uint32_t stamp = tcp_stamp(), since = stamp - tcb->oow_stamp;

    if (tcb->oow_stamp != 0 && (int32_t)since >= 0 && since < TCP_INVALID_RATELIMIT) {
        (*skipped)++;
        return 1;
    }
    tcb->oow_stamp = stamp;
    return 0;
}

/**
 * Send `tcb`'s challenge acknowledgement (RFC 5961), which a true peer
 * answers with a segment this side accepts and a host off the path never
 * sees, as Linux's tcp_send_challenge_ack: at most one in
 * TCP_INVALID_RATELIMIT, counted in TCPChallengeACK, one held back in
 * TCPACKSkippedChallenge. Linux's limit across connections,
 * tcp_challenge_ack_limit, is off by default, and there is none here.
 */
static void tcp_challenge_ack(struct tcb *tcb)
{
    if (tcp_oow_limited(tcb, &net_mib.tcp_ack_skipped_challenge)) {
        return;
    }
    net_mib.tcp_challenge_ack++;
    tcp_send_flags(tcb, TCP_ACK);
}

/**
 * The right edge of the rightmost SACK block `tcb`'s acknowledgements name,
 * which a reset may also have (Linux's tcp_validate_incoming), or `rcv_nxt`
 * when they name none.
 */
static uint32_t tcp_sack_right(const struct tcb *tcb)
{
    uint8_t pick[TCP_SACK_BLOCKS];
    uint8_t n, i;
    uint32_t right = tcb->rcv_nxt;

    if (!tcb->sack_ok || tcb->ooo_count == 0) {
        return right;
    }
    n = tcp_sack_pick(tcb, pick, tcp_sack_room(tcb));
    for (i = 0; i < n; i++) {
        if ((int32_t)(tcb->ooo_end[pick[i]] - right) > 0) {
            right = tcb->ooo_end[pick[i]];
        }
    }
    return right;
}

/* What `tcp_rst_verdict` allows a reset to do. */
#define TCP_RST_IGNORE    0
#define TCP_RST_CHALLENGE 1
#define TCP_RST_ACCEPT    2

/**
 * Judge a reset for `tcb` that starts at `seq` and ends before `end`, as
 * RFC 5961 (section 3.2) asks and Linux's tcp_validate_incoming judges it.
 *
 * A reset at `rcv_nxt` exactly is accepted, and so is one at `rcv_nxt` less
 * one after the peer's FIN, in CLOSE_WAIT, CLOSING or LAST_ACK, since a
 * peer that sent its FIN may reset from the FIN's number (tcp_reset_check),
 * and one at the right edge of the rightmost SACK block this side sends,
 * where a peer that took the acknowledgement for its whole stream may
 * reset. One elsewhere in the receive window (`tcp_in_window`) draws a
 * challenge acknowledgement (`tcp_challenge_ack`), which a true peer
 * answers with a reset at `rcv_nxt`, and one outside it is dropped: a host
 * off the path must then guess the sequence number itself rather than any
 * of the window's values. In SYN_SENT there is no receive window yet, and a
 * reset counts only when it acknowledges the SYN (RFC 793). In SYN_RCVD one
 * at `rcv_nxt` is accepted and one in the window last offered challenged.
 * TIME_WAIT accepts one at `rcv_nxt` alone, which ends it, as Linux's
 * tcp_timewait_state_process does with tcp_rfc1337 off, its default.
 * LISTEN and CLOSED have no connection to reset.
 *
 * @return TCP_RST_ACCEPT, TCP_RST_CHALLENGE or TCP_RST_IGNORE.
 */
static int tcp_rst_verdict(const struct tcb *tcb, uint32_t seq, uint32_t end, uint32_t ack_num,
                           uint8_t flags)
{
    switch (tcb->state) {
    case TCP_LISTEN:
    case TCP_CLOSED:
        return TCP_RST_IGNORE;
    case TCP_TIME_WAIT:
        return seq == tcb->rcv_nxt ? TCP_RST_ACCEPT : TCP_RST_IGNORE;
    case TCP_SYN_SENT:
        return ((flags & TCP_ACK) && ack_num == tcb->snd_nxt) ? TCP_RST_ACCEPT : TCP_RST_IGNORE;
    case TCP_SYN_RCVD:
        if (seq == tcb->rcv_nxt) {
            return TCP_RST_ACCEPT;
        }
        return seq - tcb->rcv_nxt < (uint32_t)tcb->rcv_wnd ? TCP_RST_CHALLENGE : TCP_RST_IGNORE;
    case TCP_CLOSE_WAIT:
    case TCP_CLOSING:
    case TCP_LAST_ACK:
        if (seq == tcb->rcv_nxt - 1u) {
            return TCP_RST_ACCEPT;
        }
        break;
    case TCP_ESTABLISHED:
    case TCP_FIN_WAIT_1:
    case TCP_FIN_WAIT_2:
    default:
        break;
    }
    if (seq == tcb->rcv_nxt) {
        return TCP_RST_ACCEPT;
    }
    if (!tcp_in_window(tcb, seq, end)) {
        return TCP_RST_IGNORE;
    }
    if (tcb->sack_ok && tcb->ooo_count > 0 && seq == tcp_sack_right(tcb)) {
        return TCP_RST_ACCEPT;
    }
    return TCP_RST_CHALLENGE;
}

/**
 * Take a reset for `tcb` that starts at `seq` and ends before `end` after
 * `tcp_rst_verdict` has judged it.
 *
 * A challenged reset is answered through `tcp_challenge_ack`, at most one
 * in TCP_INVALID_RATELIMIT, in SYN_RCVD too, whatever it carries, as
 * Linux's tcp_reqsk_send_challenge_ack and tcp_send_challenge_ack answer
 * it. An accepted one ends the connection (`tcp_reset`), or the TIME_WAIT
 * (`tcp_time_wait_kill`). The caller must not use `tcb` afterwards.
 */
static void tcp_rx_reset(struct tcb *tcb, uint32_t seq, uint32_t end, uint32_t ack_num,
                         uint8_t flags)
{
    int verdict = tcp_rst_verdict(tcb, seq, end, ack_num, flags);

    if (verdict == TCP_RST_CHALLENGE) {
        tcp_challenge_ack(tcb);
        return;
    }
    if (verdict != TCP_RST_ACCEPT) {
        return;
    }
    if (tcb->state == TCP_TIME_WAIT) {
        tcp_time_wait_kill(tcb);
        return;
    }
    tcp_reset(tcb);
}

/**
 * End the connection `tcb` as a reset this side accepted ends it, as
 * Linux's tcp_reset: counted in AttemptFails or EstabResets; a passive
 * block in SYN_RCVD is freed with its socket; any other connection is
 * closed with the error tcp_reset records, ECONNREFUSED in SYN_SENT, EPIPE
 * in CLOSE_WAIT, after the peer's FIN, and ECONNRESET otherwise, SYN_RCVD
 * after an active open among them, which SO_ERROR and POLLERR report; its
 * socket is woken, or the block is freed when it has no socket. Nothing is
 * sent. The caller must not use `tcb` afterwards.
 */
static void tcp_reset(struct tcb *tcb)
{
    tcp_count_end(tcb->state);
    if (tcb->state == TCP_SYN_RCVD && tcb->passive) {
        tcp_free_half_open(tcb);
        return;
    }
    tcp_close_error(tcb, tcb->state == TCP_SYN_SENT     ? ECONNREFUSED
                         : tcb->state == TCP_CLOSE_WAIT ? EPIPE
                                                        : ECONNRESET);
}

/**
 * Close the connection `tcb` with the error `error`, which SO_ERROR and
 * POLLERR report: stop its timers and recovery and wake its socket, or free
 * the block when it has no socket. Nothing is sent or counted. The caller
 * must not use `tcb` afterwards.
 */
static void tcp_close_error(struct tcb *tcb, uint32_t error)
{
    tcb->so_error = error;
    tcb->open_failed = tcp_opening(tcb);
    tcb->state = TCP_CLOSED;
    tcp_quiet(tcb);
    tcb->recovering = 0;
    tcb->fast_pending = 0;
    if (tcb->sock) {
        socket_tcp_error(tcb->sock);
    } else {
        tcb_free(tcb);
    }
}

/** Take the error `error` a router or the peer reported about the segment of
 * `tcb` at sequence `seq`, as `tcp_icmp_error` describes; with `owned` a call
 * has the socket, and the error is only recorded. The caller must not use `tcb`
 * afterwards but to put it. */
static void tcp_take_error(struct tcb *tcb, uint32_t seq, uint32_t error, int owned)
{
    int opening = tcp_opening(tcb);

    if (!tcb->in_use || (int32_t)(seq - tcb->snd_una) < 0 || (int32_t)(seq - tcb->snd_nxt) > 0) {
        return;
    }
    if (opening && !owned) {
        tcp_count_end(tcb->state);
        tcp_close_error(tcb, error);
    } else if (opening || tcb->state >= TCP_ESTABLISHED) {
        tcb->soft_error = error;
    }
}

void tcp_icmp_error(net_addr_t local_ip, uint16_t local_port, net_addr_t remote_ip,
                    uint16_t remote_port, uint32_t seq, uint32_t error)
{
    struct tcb *tcb = tcp_find(local_ip, local_port, remote_ip, remote_port);
    uint32_t flags;

    if (tcb) {
        flags = socket_lock_spin(tcb->sk);
        tcp_take_error(tcb, seq, error, sock_owned(&tcb->sk->lock));
        socket_unlock_spin(tcb->sk, flags);
        tcb_put(tcb);
    }
}

/**
 * Check an inbound segment's length, checksum and header length, and count
 * it in `net_mib`, a malformed one among the errors: its header length, or 0
 * for a segment to drop.
 */
static uint16_t tcp_seg_check(net_addr_t src_ip, net_addr_t dst_ip, const uint8_t *data,
                              uint16_t len)
{
    uint16_t hdr_len;

    net_mib.tcp_in_segs++;
    if (len < TCP_HDR_SIZE || len > TCP_SEG_MAX) {
        net_mib.tcp_in_errs++;
        return 0;
    }
    if (tcp_checksum(src_ip, dst_ip, data, len) != 0) {
        net_mib.tcp_in_errs++;
        klog(KLOG_WARN, "tcp", "rx: bad checksum, dropped");
        return 0;
    }
    hdr_len = (uint16_t)(((data[12] >> 4) & 0xF) * 4);
    if (hdr_len < TCP_HDR_SIZE || hdr_len > len) {
        net_mib.tcp_in_errs++;
        return 0;
    }
    return hdr_len;
}

/**
 * Answer a segment outside the receive window of `tcb`, with no reset or
 * SYN, that starts at `seq` and ends before `end`, its FIN counted, with a
 * duplicate acknowledgement, as Linux's tcp_validate_incoming answers it
 * with tcp_send_dupack; so is one whose timestamp is old (`tcp_rx_paws`). One
 * with neither data nor a FIN is answered only when `tcp_oow_limited` allows,
 * and counts in `*skipped` when not, since two ends that each find the other's
 * acknowledgements stale would otherwise answer each other at once and for
 * ever; data or a FIN, which such a loop does not carry, is always answered
 * (tcp_oow_rate_limited).
 * Data that starts before rcv_nxt, a resend of what was taken, counts in
 * DelayedACKLost, enters quick mode (`tcp_enter_quickack`) and is reported
 * in the answer as far as rcv_nxt (`tcp_dsack_set`), as tcp_send_dupack
 * reports it.
 */
static void tcp_dupack(struct tcb *tcb, uint32_t seq, uint32_t end, uint32_t *skipped)
{
    if (end == seq && tcp_oow_limited(tcb, skipped)) {
        return;
    }
    if (end != seq && (int32_t)(seq - tcb->rcv_nxt) < 0) {
        net_mib.tcp_delayed_ack_lost++;
        tcp_enter_quickack(tcb);
        tcp_dsack_set(tcb, seq, (int32_t)(end - tcb->rcv_nxt) > 0 ? tcb->rcv_nxt : end);
    }
    tcp_send_flags(tcb, TCP_ACK);
}

/**
 * Whether the acknowledgement `ack_num` may be taken by `tcb`, as Linux's
 * tcp_ack judges it, in its order. One below snd_una is old: it is refused
 * when it is further below than the largest window the peer has offered
 * (`snd_wnd_max`) or the bytes it has acknowledged (`snd_acked`), whichever
 * is less (RFC 5961, section 5.2), and otherwise the segment goes on with
 * it. One at or past snd_una is refused when it is past snd_nxt, which
 * acknowledges data never sent. A refused old one is answered with a
 * challenge acknowledgement (`tcp_challenge_ack`); one past snd_nxt is too,
 * but in ESTABLISHED, which Linux's tcp_rcv_established drops with no
 * answer. The bound is judged only below snd_una, so an acknowledgement
 * half the sequence space ahead is past snd_nxt, never too old.
 */
static int tcp_ack_ok(struct tcb *tcb, uint32_t ack_num)
{
    uint32_t most = tcb->snd_acked;

    if ((int32_t)(ack_num - tcb->snd_una) < 0) {
        if (most > tcb->snd_wnd_max) {
            most = tcb->snd_wnd_max;
        }
        if ((int32_t)(ack_num - (tcb->snd_una - most)) < 0) {
            tcp_challenge_ack(tcb);
            return 0;
        }
        return 1;
    }
    if ((int32_t)(ack_num - tcb->snd_nxt) > 0) {
        if (tcb->state != TCP_ESTABLISHED) {
            tcp_challenge_ack(tcb);
        }
        return 0;
    }
    return 1;
}

/**
 * Count in DelayedACKLost a segment of `flags` that starts at `seq` with
 * `len` bytes of data on the synchronized connection `tcb`, which
 * `tcp_rx_check` let on, when it has data or a FIN and was taken whole
 * before, its end at or before rcv_nxt: the peer sent it again because
 * this side's acknowledgement was lost, enter quick mode
 * (`tcp_enter_quickack`) and note the segment for the acknowledgement to
 * report as come a second time (`tcp_dsack_set`). Any segment with data or
 * a FIN schedules an acknowledgement (`ack_sched`), as Linux's
 * inet_csk_schedule_ack.
 * Linux's tcp_data_queue counts it, in ESTABLISHED, the FIN_WAIT states,
 * CLOSE_WAIT, and CLOSING and LAST_ACK unless the segment acknowledged
 * this side's FIN, which tcp_rcv_state_process ends the connection at
 * first; the arms of `tcp_rx_addr` call this in the same places.
 */
static void tcp_rx_resent(struct tcb *tcb, uint8_t flags, uint32_t seq, uint32_t len)
{
    uint32_t end = seq + len + ((flags & TCP_FIN) != 0);

    if (end != seq) {
        tcb->ack_sched = 1;
    }
    if (end != seq && (int32_t)(end - tcb->rcv_nxt) <= 0) {
        net_mib.tcp_delayed_ack_lost++;
        tcp_enter_quickack(tcb);
        tcp_dsack_set(tcb, seq, end);
    }
}

/**
 * Whether `seg`, which ends before `end` and whose timestamp is old, is a
 * duplicate acknowledgement that one sent after it overtook, and is taken all
 * the same, as Linux's tcp_disordered_ack_check says, since a loss is found by
 * counting them: it occupies nothing, at the next number expected,
 * acknowledges `snd_una`, changes no window, and is older by no more than 1.2
 * times the retransmission timeout.
 */
static int tcp_ts_overtaken(const struct tcb *tcb, const struct tcp_seg *seg, uint32_t end)
{
    return (seg->data[13] & TCP_ACK) && end == tcb->rcv_nxt && read32be(seg->data + 4) == end &&
           read32be(seg->data + 8) == tcb->snd_una &&
           (uint32_t)read16be(seg->data + 14) << tcb->snd_wscale == tcb->snd_wnd &&
           tcb->ts_recent - seg->ts_val <= tcb->rto * 1200u / TICK_HZ;
}

/**
 * Whether `seg`, neither a reset nor a SYN, which ends before `end`, is dropped
 * on `tcb` for a timestamp older than the last (`tcp_ts_old`), before its
 * sequence number is looked at, as the first step of Linux's
 * tcp_validate_incoming drops it: after 4 GiB, 34 s on a line of 1 Gbit, that
 * number may be one expected again, and the data of a segment the network kept
 * so long would be taken for new. An acknowledgement alone from before
 * rcv_nxt, which a later segment overtook, is counted in PAWSOldAck and no
 * more; any other is counted in PAWSEstab and acknowledged (`tcp_dupack`), the
 * answers held back in TCPACKSkippedPAWS.
 */
static int tcp_rx_paws(struct tcb *tcb, const struct tcp_seg *seg, uint32_t end)
{
    uint32_t seq = read32be(seg->data + 4);

    if (!tcp_ts_old(tcb, seg, TCP_PAWS_SLACK) || tcp_ts_overtaken(tcb, seg, end)) {
        return 0;
    }
    if ((seg->data[13] & TCP_ACK) && end == seq && (int32_t)(seq - tcb->rcv_nxt) < 0) {
        net_mib.tcp_paws_old_ack++;
        return 1;
    }
    net_mib.tcp_paws_estab++;
    tcp_dupack(tcb, seq, end, &net_mib.tcp_ack_skipped_paws);
    return 1;
}

/**
 * Whether the reset `seg` is ignored on `tcb` for its timestamps, as Linux's
 * tcp_rcv_synsent_state_process, tcp_check_req and tcp_timewait_state_process
 * ignore one: in SYN_SENT and for a passive block in SYN_RCVD when it echoes a
 * timestamp no SYN had (`tcp_ts_stray`), counted in PAWSActive and
 * TSEcrRejected, and in the latter and TIME_WAIT when its own is older than the
 * last, taken less than TCP_PAWS_MSL_TICKS ago, counted in PAWSEstab and
 * PAWSTimewait. An open connection takes a reset whatever its timestamps, since
 * a peer that started again may have another clock (RFC 7323, section 5.2).
 */
static int tcp_rx_reset_old(const struct tcb *tcb, const struct tcp_seg *seg)
{
    int half = tcb->state == TCP_SYN_RCVD && tcb->passive;

    if (half || tcb->state == TCP_TIME_WAIT) {
        if (tcp_ts_old(tcb, seg, 0) && tick_count() - tcb->ts_recent_at < TCP_PAWS_MSL_TICKS) {
            net_mib.tcp_paws_estab += half;
            net_mib.tcp_paws_time_wait += !half;
            return 1;
        }
    }
    if ((half || tcb->state == TCP_SYN_SENT) && tcp_ts_stray(tcb, seg)) {
        net_mib.tcp_tsecr_rejected += half;
        net_mib.tcp_paws_active += !half;
        return 1;
    }
    return 0;
}

/**
 * Judge the segment `seg` with `len` bytes of data for a connection that
 * `tcp_synced` says judges it, before its acknowledgement or data is looked
 * at, as Linux's tcp_rcv_established and tcp_rcv_state_process judge it: one
 * without ACK is dropped; a SYN is dropped and answered with a challenge
 * acknowledgement (RFC 5961, section 4), counted in TCPSYNChallenge, and in
 * ESTABLISHED in InErrs; one with an old timestamp is dropped (`tcp_rx_paws`);
 * one outside the receive window (`tcp_in_window`) is dropped and answered with
 * a duplicate acknowledgement (`tcp_dupack`); and one whose acknowledgement
 * `tcp_ack_ok` refuses is dropped. This is Linux's order: the flags,
 * tcp_validate_incoming's checks of the timestamp, the sequence and a SYN, then
 * tcp_ack's checks. A SYN is judged before the timestamp and the window, since
 * Linux takes one that fails either to the same challenge as one that passes
 * both. A reset never comes here; `tcp_rx_reset` judges it as
 * tcp_validate_incoming does.
 *
 * @return 1 when the segment goes on, 0 when it was dropped.
 */
static int tcp_rx_check(struct tcb *tcb, const struct tcp_seg *seg, uint32_t len)
{
    uint8_t flags = seg->data[13];
    uint32_t seq = read32be(seg->data + 4), ack_num = read32be(seg->data + 8);
    uint32_t end = seq + len + ((flags & TCP_FIN) != 0);

    if (!(flags & (TCP_ACK | TCP_SYN))) {
        return 0;
    }
    if (flags & TCP_SYN) {
        if (tcb->state == TCP_ESTABLISHED) {
            net_mib.tcp_in_errs++;
        }
        net_mib.tcp_syn_challenge++;
        tcp_challenge_ack(tcb);
        return 0;
    }
    if (tcp_rx_paws(tcb, seg, end)) {
        return 0;
    }
    if (!tcp_in_window(tcb, seq, end)) {
        tcp_dupack(tcb, seq, end, &net_mib.tcp_ack_skipped_seq);
        return 0;
    }
    return tcp_ack_ok(tcb, ack_num);
}

/**
 * Note what a segment of `flags` that acknowledges `ack_num` answers on the
 * connection `tcb`, which is not a listener's, once `tcp_rx_check` has let
 * it on. An acknowledgement inside [snd_una, snd_nxt], a duplicate among
 * them, is stamped in `rcv_stamp` and `ka_since` and answers the
 * keepalive's probes and the zero-window probes, as Linux's tcp_ack sets
 * rcv_tstamp and clears icsk_probes_out only past its checks of the
 * acknowledgement (`tcp_keepalive`, `tcp_zwp_expire`, `tcp_zwp_rtx_expired`).
 * Any other segment answers nothing here: one without ACK, one outside
 * the receive window or with an acknowledgement `tcp_ack_ok` refuses never
 * gets this far, and an old acknowledgement answers no probe, as Linux's
 * old_ack returns before them. In-order data it carries stamps `ka_since`
 * alone (`tcp_take_data`), as Linux's lrcvtime.
 */
static void tcp_rx_answers(struct tcb *tcb, uint8_t flags, uint32_t ack_num)
{
    if (tcb->state == TCP_LISTEN || !(flags & TCP_ACK) || (int32_t)(ack_num - tcb->snd_una) < 0 ||
        (int32_t)(ack_num - tcb->snd_nxt) > 0) {
        return;
    }
    tcb->rcv_stamp = TCP_NOW();
    tcb->ka_since = tcb->rcv_stamp;
    tcb->ka_probes = 0;
    tcb->zwp_probes = 0;
}

/**
 * End the connection `tcb` for a segment of `flags` that starts at `seq`
 * with `len` bytes of data and acknowledges `ack_num`, whose data runs past
 * what this side will read, counted in TCPAbortOnData: the connection ends
 * as an accepted reset ends it (`tcp_reset`), and the segment is answered
 * with a reset at `ack_num` (`tcp_send_rst_unmatched`), as Linux's
 * tcp_rcv_state_process returns SKB_DROP_REASON_TCP_ABORT_ON_DATA after
 * tcp_reset (tcp_input.c:7025-7030) and tcp_v4_do_rcv and tcp_v6_do_rcv
 * send the reset for it (tcp_ipv4.c:1944-1950, tcp_ipv6.c:1652-1660). The
 * caller must not use `tcb` afterwards.
 */
static void tcp_abort_on_data(struct tcb *tcb, uint8_t flags, uint32_t seq, uint32_t len,
                              uint32_t ack_num)
{
    net_mib.tcp_abort_on_data++;
    tcp_send_rst_unmatched(tcb->ifindex, tcb->local_ip, tcb->remote_ip, tcb->local_port,
                           tcb->remote_port, flags, seq, ack_num, len + ((flags & TCP_FIN) != 0));
    tcp_reset(tcb);
}

/**
 * End the connection `tcb`, shut for receiving after this side's FIN, for
 * a segment of `flags` that starts at `seq` with `len` bytes of data and
 * acknowledges `ack_num`, when its data or FIN runs past rcv_nxt
 * (`tcp_abort_on_data`), as Linux ends a socket with RCV_SHUTDOWN in
 * FIN_WAIT_1 and FIN_WAIT_2 (net/ipv4/tcp_input.c:7019-7031). RCV_SHUTDOWN
 * comes from the close (net/ipv4/tcp.c:3071), the block here detached, or
 * from shutdown(SHUT_RD) (`SOCK_RCV_SHUTDOWN`); after a close Linux also
 * ends it for the FIN acknowledged in the same segment
 * (tcp_input.c:6958-6966). RFC 1122, 4.2.2.13, has a reset sent for data
 * that no program will read. A block here in ESTABLISHED counts only with
 * its FIN queued behind its data, where Linux's close and shutdown have
 * moved to FIN_WAIT_1 already; without one, data after SHUT_RD alone is
 * taken, as Linux's ESTABLISHED queues it. Data or a FIN the peer sent
 * again, ending at or before rcv_nxt, is taken and acknowledged as before.
 *
 * @return 1 when the connection was ended, and `tcb` may be gone; 0
 * otherwise.
 */
static int tcp_rx_closed_data(struct tcb *tcb, uint8_t flags, uint32_t seq, uint32_t len,
                              uint32_t ack_num)
{
    if ((tcb->sock && !(tcb->sock->shutdown & SOCK_RCV_SHUTDOWN)) ||
        (tcb->state == TCP_ESTABLISHED && !tcb->fin_pending) || (len == 0 && !(flags & TCP_FIN)) ||
        (int32_t)(seq + len - tcb->rcv_nxt) <= 0) {
        return 0;
    }
    tcp_abort_on_data(tcb, flags, seq, len, ack_num);
    return 1;
}

/**
 * Answer a segment of `flags` that starts at `seq` with `len` bytes of
 * data and acknowledges `ack_num`, received after the peer's FIN
 * (CLOSE_WAIT, CLOSING or LAST_ACK), as Linux's tcp_rcv_state_process
 * answers it once its acknowledgement is judged (tcp_input.c:7005-7031).
 * One at or past rcv_nxt follows the FIN and is dropped with no answer.
 * One that starts before rcv_nxt and whose data runs past it, past the
 * peer's FIN, ends the connection and is answered with a reset
 * (`tcp_abort_on_data`): the peer sent data after it closed. Any other
 * with data or a FIN is one the peer sent again, its FIN above all, which
 * tcp_data_queue acknowledges at once and counts (`tcp_rx_resent`).
 *
 * @return 1 when the connection was ended, and `tcb` may be gone; 0
 * otherwise.
 */
static int tcp_rx_after_fin(struct tcb *tcb, uint8_t flags, uint32_t seq, uint32_t len,
                            uint32_t ack_num)
{
    if ((int32_t)(seq - tcb->rcv_nxt) >= 0 || (len == 0 && !(flags & TCP_FIN))) {
        return 0;
    }
    if ((int32_t)(seq + len - tcb->rcv_nxt) > 0) {
        tcp_abort_on_data(tcb, flags, seq, len, ack_num);
        return 1;
    }
    tcp_rx_resent(tcb, flags, seq, len);
    tcp_send_flags(tcb, TCP_ACK);
    return 0;
}

/**
 * Begin the growth of the buffers of `tcb` as its handshake ends
 * (`tcp_buffers_begin`), by the size a segment of its path has on Linux: over
 * the loopback, whose segments here are no longer than a card's, its MTU less
 * the headers, so that a send buffer there holds as much as Linux's. The
 * timestamps count in the size, as in Linux's mss_clamp.
 */
static void tcp_buffers_start(struct tcb *tcb)
{
    uint32_t link;

    (void)tcp_mtus(tcb, &link);
    tcb->loop = link >= NETDEV_LOOPBACK_MTU;
    tcp_buffers_begin(tcb, tcb->loop ? link - 40u : tcb->mss_max + tcp_ts_space(tcb));
}

/**
 * Take `ack_num`, the acknowledgement that ends the handshake, and the
 * peer's window `window`, and enter ESTABLISHED. An acknowledgement of
 * this side's SYN ends the handshake's retransmission. The bytes
 * acknowledged (`snd_acked`) count the SYN on an active open, as Linux's
 * tcp_ack moves bytes_acked past it, and not on a passive one, whose child
 * Linux makes with snd_una past the SYN already.
 *
 * After a simultaneous open an acknowledgement of snd_una, the SYN's own
 * number, ends the handshake too, as Linux's tcp_ack takes it and
 * tcp_rcv_state_process enters ESTABLISHED (tcp_input.c:6880-6929), and
 * leaves the SYN unacknowledged: its retransmission goes on, the SYN-ACK
 * at snd_una, and the SYN holds the send ring's slot before the first byte
 * of data (`syn_unacked`), so that an acknowledgement of the SYN and data
 * moves the ring by both, as Linux's retransmission queue keeps the SYN
 * before the data. The ring is empty here, since data is written only
 * once the connection is established (`tcp_send`). The peer's options are
 * taken before the call, since the buffers' sizes go by its segments'.
 */
static void tcp_handshake_done(struct tcb *tcb, uint32_t ack_num, uint32_t window)
{
    tcb->soft_error = 0;
    tcp_take_wnd(tcb, window);
    tcb->state = TCP_ESTABLISHED;
    if (tcb->sock) {
        tcp_keepalive_changed(tcb->sock);
    }
    tcb->retx_stamp = 0;
    tcp_buffers_start(tcb);
    if (ack_num == tcb->snd_una && ack_num != tcb->snd_nxt) {
        tcb->syn_unacked = 1;
        tcb->send_ack--; /* the SYN's slot */
        tcb->snd_acked = 0;
        return;
    }
    tcb->snd_una = ack_num;
    tcb->snd_up = ack_num;
    tcb->snd_acked = !tcb->passive;
    tcb->retx_flags = 0;
    tcb->rto_due = 0;
    tcb->rto_backoff = 0;
}

/**
 * Note a data segment of `payload_len` bytes, `hdr_len` bytes of header and
 * `flags` that moved `rcv_nxt`, as Linux's tcp_measure_rcv_mss and
 * tcp_event_data_recv do.
 *
 * A segment at least `rcv_mss` long sets `rcv_mss` to its length, no more
 * than TCP_MSS, and ends a write of the peer's when it has PSH. A shorter
 * one that is at least TCP_MSS_DEFAULT long with 20 bytes of header, its
 * header counted, or at least TCP_DELACK_TINY so with none of FIN, SYN, URG
 * and PSH, is a full segment of a smaller size, its length less 20 and the
 * timestamps, which every segment carries, as Linux's tcp_header_len counts
 * them: the second in a row of one length becomes `rcv_mss`, which options that
 * vary, such as SACK blocks, do not upset. Any other shorter one ends a write,
 * and a second such counts twice (`ack_pushed`).
 *
 * The first data, and data after a quiet time longer than the
 * retransmission timeout, grant quick acknowledgements (`tcp_delack_quick`),
 * since the peer is starting its window again.
 */
static void tcp_delack_note(struct tcb *tcb, uint8_t flags, uint8_t hdr_len, uint16_t payload_len)
{
    uint32_t lss = tcb->rcv_last_seg, len = payload_len;
    uint32_t now = TCP_NOW();

    tcb->rcv_last_seg = 0;
    if (len >= tcb->rcv_mss) {
        tcb->rcv_mss = len > TCP_MSS ? TCP_MSS : len;
        if ((flags & TCP_PSH) && tcb->ack_pushed == 0) {
            tcb->ack_pushed = 1;
        }
    } else {
        len += hdr_len;
        if (len >= TCP_MSS_DEFAULT + 20u ||
            (len >= TCP_DELACK_TINY + 20u && !(flags & (TCP_FIN | TCP_SYN | TCP_URG | TCP_PSH)))) {
            len -= 20u + tcp_ts_space(tcb);
            tcb->rcv_last_seg = len;
            if (len == lss) {
                tcb->rcv_mss = len;
                goto seen;
            }
        }
        tcb->ack_pushed = tcb->ack_pushed ? 2 : 1;
    }
seen:
    if (!tcb->rcv_data_seen || now - tcb->rcv_data_at > tcb->rto) {
        tcp_delack_quick(tcb);
    }
    tcb->rcv_data_at = now;
    tcb->rcv_data_seen = 1;
}

/**
 * Grant `tcb` quick acknowledgements for the window it last offered
 * (`rcv_offered`), as Linux's tcp_incr_quickack: one for each two full
 * segments the window holds, at most 16, or 2 when it holds fewer than
 * two, when that is more than it has left.
 */
static void tcp_delack_quick(struct tcb *tcb)
{
    uint32_t n = tcb->rcv_offered / (2u * tcb->rcv_mss);

    if (n == 0u) {
        n = 2u;
    }
    if (n > TCP_DELACK_QUICK) {
        n = TCP_DELACK_QUICK;
    }
    if (n > tcb->ack_quick) {
        tcb->ack_quick = (uint8_t)n;
    }
}

/**
 * Enter quick mode for data the peer sent again, as Linux's
 * tcp_enter_quickack_mode: grant quick acknowledgements and end ping-pong
 * mode, since the peer's resend says an acknowledgement went missing.
 */
static void tcp_enter_quickack(struct tcb *tcb)
{
    tcp_delack_quick(tcb);
    tcb->pingpong = 0;
}

/**
 * Whether the acknowledgement of the segment `seg`, with `payload_len`
 * bytes of data, which found `rcv_nxt` at `expected` and data past a hole
 * when `had_ooo`, may wait, as Linux's __tcp_ack_snd_check lets it. Sets
 * the window the acknowledgement offers (`rcv_wnd`) first. A joined segment
 * counts for `rcv_mss` with the data of one of its parts.
 *
 * Only data taken in order waits, with no FIN and with nothing past a hole
 * before or after. A segment wholly old entered quick mode already
 * (`tcp_rx_resent`).
 *
 * Inside a batch (`tcp_batch_begin`) it waits for the batch's end, and the
 * block joins the batch's list once; `tcp_batch_flush` keeps what one
 * acknowledgement covers within TCP_BATCH_ACK_MAX. Otherwise it waits
 * outside quick mode, while no `ack_quick` is left or the connection is in
 * ping-pong mode, and while no more than `rcv_mss` is unacknowledged, so
 * that every second full segment is acknowledged at once. A held
 * acknowledgement goes out with the next segment sent, at a read that ends
 * a write of the peer's (`tcp_cleanup_rbuf`), at the batch's end in quick
 * mode or past `rcv_mss`, or at its deadline, TCP_DELACK_TICKS after the
 * first segment held (`tcp_delack_expire`).
 */
static int tcp_delack_hold(struct tcb *tcb, const struct tcp_seg *seg, uint32_t expected,
                           int had_ooo, uint16_t payload_len)
{
    uint8_t flags = seg->data[13];
    uint32_t seq = read32be(seg->data + 4), owed;

    tcb->rcv_wnd = tcp_rcv_window(tcb);
    tcb->ack_sched = 1;
    if (payload_len == 0 || tcb->rcv_nxt == expected) {
        return 0;
    }
    tcp_delack_note(tcb, flags, (uint8_t)seg->hdr_len,
                    seg->size < payload_len ? seg->size : payload_len);
    if ((flags & TCP_FIN) || seq != expected || tcb->rcv_nxt != expected + payload_len || had_ooo ||
        tcb->ooo_count != 0) {
        return 0;
    }
    owed = tcb->rcv_nxt - tcb->rcv_acked;
    if (tcp_ack_batch && tcp_batch_depth > 0) {
        if (owed > TCP_BATCH_ACK_MAX || !tcb_batch(tcb)) {
            return 0;
        }
    } else if (!tcp_delack || owed > tcb->rcv_mss || (tcb->ack_quick && !tcb->pingpong)) {
        return 0;
    }
    if (tcb->delack_due == 0) {
        tcb->delack_due = tcp_due(tcb, TCP_DELACK_TICKS);
    }
    return 1;
}

void tcp_batch_begin(void)
{
    uint32_t flags = spin_lock_irqsave(&tcp_table_lock);

    tcp_batch_depth++;
    spin_unlock_irqrestore(&tcp_table_lock, flags);
}

/** Send the acknowledgement `t` held for the batch that ends, unless none is
 * owed any more or its deadline, set when the data came, is to send it. */
static void tcp_batch_ack(struct tcb *t)
{
    if (t->rcv_nxt == t->rcv_acked || t->state == TCP_CLOSED || t->state == TCP_LISTEN ||
        t->state == TCP_SYN_SENT) {
        return;
    }
    if (tcp_delack && t->rcv_nxt - t->rcv_acked <= t->rcv_mss && !(t->ack_quick && !t->pingpong)) {
        return;
    }
    if (t->state != TCP_TIME_WAIT) {
        t->rcv_wnd = tcp_rcv_window(t); /* TIME_WAIT keeps its own */
    }
    tcp_send_flags(t, TCP_ACK);
}

/** The next block that owes the batch an acknowledgement, off the list and
 * with a hold, or NULL when none is left. */
static struct tcb *tcb_batched(void)
{
    uint32_t flags = spin_lock_irqsave(&tcp_table_lock);
    struct tcb *t = tcp_batch_list;

    if (t) {
        tcb_unbatch(t);
        tcb_hold(t);
    }
    spin_unlock_irqrestore(&tcp_table_lock, flags);
    return t;
}

void tcp_batch_end(void)
{
    uint32_t flags = net_enter();
    struct tcb *t;
    int last;

    spin_lock(&tcp_table_lock);
    last = tcp_batch_depth > 0 && --tcp_batch_depth == 0;
    spin_unlock(&tcp_table_lock);
    while (last && (t = tcb_batched()) != NULL) {
        tcp_work(t, TCP_WORK_BATCH);
        tcb_put(t);
    }
    net_unlock(flags);
}

/**
 * Inside a batch, acknowledge what `tcb` holds before it takes the segment
 * of `len` bytes at `seq` when the segment's bytes past `rcv_nxt`, which
 * may follow some it repeats, would carry the unacknowledged data past
 * TCP_BATCH_ACK_MAX, as Linux's GRO sends up what it merged
 * before a segment that would make it too long.
 */
static void tcp_batch_flush(struct tcb *tcb, uint32_t seq, uint16_t len)
{
    uint32_t fresh = seq + len - tcb->rcv_nxt;

    if (tcp_ack_batch && tcp_batch_depth > 0 && tcb->batch_owed &&
        (int32_t)(seq - tcb->rcv_nxt) <= 0 && (int32_t)fresh > 0 &&
        tcb->rcv_nxt - tcb->rcv_acked + fresh > TCP_BATCH_ACK_MAX) {
        tcb->rcv_wnd = tcp_rcv_window(tcb);
        tcp_send_flags(tcb, TCP_ACK);
    }
}

/**
 * Take the peer's FIN at `fin_seq` on `tcb` in ESTABLISHED or FIN_WAIT_1
 * when it is the next in order and the first, entering CLOSE_WAIT or
 * CLOSING and telling the socket.
 */
static void tcp_take_peer_fin(struct tcb *tcb, uint32_t fin_seq)
{
    if (tcb->fin_received || fin_seq != tcb->rcv_nxt) {
        return;
    }
    tcb->rcv_nxt++;
    tcb->fin_received = 1;
    tcb->state = (tcb->state == TCP_FIN_WAIT_1) ? TCP_CLOSING : TCP_CLOSE_WAIT;
    socket_tcp_fin(tcb->sock);
}

/**
 * Take the urgent pointer of a segment, which names the byte that stands at the
 * count `at` in the receive ring of `tcb`, as Linux's tcp_check_urg. A byte
 * before `recv_tail` came earlier, and a pointer to it says nothing new, nor
 * does one no further on than the last. Any other is a new urgent byte, still
 * to come, and the owner of the socket is owed a SIGURG for it at once, since
 * its data may be held back by a closed window. An urgent byte before it, which
 * the reader has come up to and not passed, leaves the stream here, so that the
 * read which passes over the new one does not give the old one as data.
 */
static void tcp_urgent_pointer(struct tcb *tcb, uint32_t at)
{
    struct socket *sock = tcb->sock;

    if ((int32_t)(at - tcb->recv_tail) < 0 ||
        (tcb->urg_state != TCP_URG_NONE && (int32_t)(at - tcb->urg_at) <= 0)) {
        return;
    }
    if (sock->owner) {
        fown_owe_urgent(sock->owner);
    }
    if (tcb->urg_state != TCP_URG_NONE && tcb->urg_at == tcb->recv_head &&
        !(sock->sockflags & SOCK_F_OOBINLINE) && tcb->recv_head != tcb->recv_tail) {
        tcb->recv_head++;
    }
    tcb->urg_state = TCP_URG_AHEAD;
    tcb->urg_at = at;
}

/**
 * Take what the segment `data` of `len` bytes, `hdr_len` of them its header,
 * says of urgent data on `tcb`, before its own data is queued, as Linux's
 * tcp_urg does: its pointer, when it has URG, and the urgent byte an earlier or
 * this pointer named, when the segment carries it, for MSG_OOB to read whether
 * or not the ring has room for the segment. The pointer counts from the
 * segment's start to the byte after the urgent one; 0 names the first byte.
 */
static void tcp_rx_urgent(struct tcb *tcb, const uint8_t *data, uint16_t hdr_len, uint16_t len)
{
    uint32_t ptr = read16be(data + 18), start, off;

    if (!tcb->sock || (!(data[13] & TCP_URG) && tcb->urg_state != TCP_URG_AHEAD)) {
        return;
    }
    /* where the segment's first byte stands in the ring */
    start = tcb->recv_tail + (read32be(data + 4) - tcb->rcv_nxt);
    if (data[13] & TCP_URG) {
        tcp_urgent_pointer(tcb, start + ptr - (ptr != 0));
    }
    off = tcb->urg_at - start;
    if (tcb->urg_state == TCP_URG_AHEAD && off < (uint32_t)(len - hdr_len)) {
        tcb->urg_byte = data[hdr_len + off];
        tcb->urg_state = TCP_URG_HERE;
        socket_tcp_urgent(tcb->sock);
    } else {
        socket_publish(tcb->sock);
    }
}

/**
 * Take a duplicate acknowledgement on `tcb`: in a fast recovery without
 * SACK ranges it adds a segment to the congestion window, for the one that
 * left the network (RFC 6582), and in either recovery lets the pump send;
 * outside one, the third in a row from a peer that reported no ranges
 * begins one, unless the acknowledgement is below the end of the last
 * recovery (RFC 6582, 4.1). With ranges the loss is told by its time and
 * not by the duplicates (`tcp_rack_detect`), as on Linux.
 */
static void tcp_dup_ack(struct tcb *tcb)
{
    if (tcb->recovering == TCP_RECOVER_FAST) {
        if (!tcb->sack_recovery) {
            tcb->cwnd += tcb->snd_mss;
        }
        tcp_pump(tcb);
    } else if (tcb->recovering == 0) {
        if (tcb->dup_acks < TCP_DUP_ACKS)
            tcb->dup_acks++;
        if (tcb->dup_acks == TCP_DUP_ACKS && tcb->sack_count == 0 &&
            (int32_t)(tcb->snd_una - tcb->recover) > 0) {
            tcp_enter_fast_recovery(tcb);
        }
    }
}

/**
 * Take the acknowledgement of the segment `seg`, which has `payload_len`
 * bytes of data and offers `window`, on the connection `tcb` in
 * ESTABLISHED: its SACK ranges and what they and it delivered
 * (`tcp_deliv_end`), then new data acknowledged (`tcp_take_ack`), a
 * duplicate (`tcp_dup_ack`) or a window alone. Data found lost by its time
 * begins a recovery, which sends what it can (`tcp_rack_detect`). SACK
 * ranges that are news in a recovery let the pump send, whatever the
 * segment brings, since data that came with them left the network's count
 * (`tcp_pipe`) and no plain acknowledgement need follow.
 */
static void tcp_rx_ack(struct tcb *tcb, const struct tcp_seg *seg, uint16_t payload_len,
                       uint32_t window)
{
    const uint8_t *data = seg->data;
    uint8_t flags = data[13];
    uint32_t ack_num = read32be(data + 8);
    int advances = (int32_t)(ack_num - tcb->snd_una) > 0 && (int32_t)(ack_num - tcb->snd_nxt) <= 0;
    struct tcp_deliv deliv;
    int news, twice;

    twice = tcp_dsack_take(tcb, data, seg->hdr_len, ack_num);
    tcp_deliv_begin(tcb, &deliv);
    news = tcp_sack_take(tcb, data, seg->hdr_len, advances ? ack_num : tcb->snd_una, &deliv);
    if (advances || news || twice) {
        tcp_deliv_end(tcb, &deliv, advances ? ack_num : tcb->snd_una, seg);
    }
    if (advances) {
        tcb->ack_original = tcb->recovering && tcp_ack_of_original(tcb, seg);
        tcp_take_ack(tcb, ack_num, window);
    } else if (tcp_rack_detect(tcb, 0)) {
        if (ack_num == tcb->snd_una) {
            tcp_take_wnd(tcb, window);
            tcp_arm_zwp(tcb);
        }
    } else if (ack_num == tcb->snd_una && payload_len == 0 && window == tcb->snd_wnd &&
               !(flags & (TCP_SYN | TCP_FIN)) && tcb->send_head != tcb->send_ack && !twice) {
        tcp_dup_ack(tcb);
    } else if (ack_num == tcb->snd_una && window != tcb->snd_wnd) {
        tcp_take_wnd(tcb, window);
        tcp_arm_zwp(tcb);
        tcp_pump(tcb);
    } else if (news && tcb->sack_recovery) {
        tcp_pump(tcb);
    }
}

/**
 * Take the first `len` bytes of the segment `seg`, all that a filter left of it
 * and whose window field gives `window`, on the connection `tcb` in
 * ESTABLISHED, which `tcp_rx_check` let on, or which the segment brought
 * there from SYN_RCVD, as Linux's tcp_rcv_state_process takes the data of
 * the acknowledgement that ends the handshake (`tcp_rx_addr` says how).
 */
static void tcp_rx_established(struct tcb *tcb, const struct tcp_seg *seg, uint16_t len,
                               uint32_t window)
{
    const uint8_t *data = seg->data;
    uint16_t hdr_len = seg->hdr_len;
    uint8_t flags = data[13];
    uint32_t seq = read32be(data + 4), ack_num = read32be(data + 8);
    const uint8_t *payload = data + hdr_len;
    uint16_t payload_len = (uint16_t)(len - hdr_len);
    uint32_t expected = tcb->rcv_nxt;
    int needs_ack, queued = 1, had_ooo = tcb->ooo_count != 0;

    if (flags & TCP_ACK) {
        tcp_rx_ack(tcb, seg, payload_len, window);
    }

    tcp_rx_urgent(tcb, data, hdr_len, len);
    if (tcp_rx_closed_data(tcb, flags, seq, payload_len, ack_num)) {
        return;
    }
    tcp_rx_resent(tcb, flags, seq, payload_len);
    /* a FIN past a hole too, as Linux's tcp_data_queue_ofo acknowledges */
    needs_ack = payload_len > 0 || (flags & TCP_FIN);
    if (payload_len > 0) {
        tcp_batch_flush(tcb, seq, payload_len);
        queued = tcp_take_data(tcb, seq, payload, payload_len, flags & TCP_FIN);
    }

    if ((flags & TCP_FIN) && queued) {
        tcp_take_peer_fin(tcb, seq + payload_len);
    }

    if (needs_ack) {
        if (tcp_delack_hold(tcb, seg, expected, had_ooo, payload_len)) {
            return;
        }
        tcp_send_flags(tcb, TCP_ACK);
    }
}

/**
 * Whether a segment that starts at `seq` and ends before `end` is inside
 * the window the SYN-ACK of the passive block `tcb` offered, as Linux's
 * tcp_check_req judges it with the tcp_in_window of tcp_minisocks.c: it
 * starts at rcv_nxt, or runs past rcv_nxt and starts before the right edge
 * (`rcv_adv`), or is empty at that edge.
 */
static int tcp_syn_rcvd_in_window(const struct tcb *tcb, uint32_t seq, uint32_t end)
{
    if (seq == tcb->rcv_nxt) {
        return 1;
    }
    if ((int32_t)(end - tcb->rcv_nxt) > 0 && (int32_t)(seq - tcb->rcv_adv) < 0) {
        return 1;
    }
    return seq == tcb->rcv_adv && seq == end;
}

/**
 * Send the SYN-ACK of the passive block `tcb` again at once, for the SYN
 * the peer sent again, when `tcp_oow_limited` allows, counted in
 * TCPACKSkippedSynRecv when not, as Linux's tcp_check_req answers a pure
 * resent SYN with inet_rtx_syn_ack: counted in RetransSegs and
 * TCPSynRetrans, and the retransmission timer, when it runs, starts its
 * timeout again.
 */
static void tcp_resend_syn_ack(struct tcb *tcb)
{
    if (tcp_oow_limited(tcb, &net_mib.tcp_ack_skipped_syn_recv)) {
        return;
    }
    tcp_resend_flags(tcb, TCP_SYN | TCP_ACK, tcb->iss);
    if (tcb->rto_due != 0) {
        tcb->rto_due = tcp_due(tcb, tcb->rto);
    }
}

/**
 * Judge a segment for a passive block in SYN_RCVD, as `tcp_rx_syn_rcvd` says,
 * in the order of Linux's tcp_check_req.
 *
 * A SYN sent again at the peer's first number with no ACK, and with no older
 * timestamp than the first, is answered with the SYN-ACK
 * (`tcp_resend_syn_ack`); an ACK of anything but snd_nxt is answered with a
 * reset at that number, as the listener answers it, and the block stays; a
 * segment with an older timestamp than the peer's SYN, counted in PAWSEstab,
 * one that echoes a timestamp no SYN-ACK had, counted in TSEcrRejected, and one
 * outside the window offered (`tcp_syn_rcvd_in_window`) is answered with an
 * acknowledgement, which a segment with neither data nor a FIN, or with a SYN,
 * gets at most once in TCP_INVALID_RATELIMIT, counted in TCPACKSkippedSynRecv
 * when held back, and one with data or a FIN always gets
 * (tcp_minisocks.c:790-804, tcp_input.c:3781-3784); a SYN at any other number
 * resets the handshake, which frees the block with its socket and counts in
 * AttemptFails; and one at the peer's first number with the right ACK draws the
 * challenge Linux's new child socket answers it with (TCPSYNChallenge).
 */
static int tcp_rx_syn_rcvd_passive(struct tcb *tcb, const struct tcp_seg *seg, uint32_t seq,
                                   uint32_t end, uint32_t ack_num)
{
    uint8_t flags = seg->data[13];
    int old = tcp_ts_old(tcb, seg, 0), stray = tcp_ts_stray(tcb, seg);

    if (!old && seq == tcb->irs && (flags & (TCP_SYN | TCP_ACK)) == TCP_SYN) {
        tcp_resend_syn_ack(tcb);
        return 0;
    }
    if ((flags & TCP_ACK) && ack_num != tcb->snd_nxt) {
        tcp_send_rst_unmatched(tcb->ifindex, tcb->local_ip, tcb->remote_ip, tcb->local_port,
                               tcb->remote_port, flags, seq, ack_num, end - seq);
        return 0;
    }
    if (old || stray || !tcp_syn_rcvd_in_window(tcb, seq, end)) {
        net_mib.tcp_paws_estab += old;
        net_mib.tcp_tsecr_rejected += !old && stray;
        if ((end != seq && !(flags & TCP_SYN)) ||
            !tcp_oow_limited(tcb, &net_mib.tcp_ack_skipped_syn_recv)) {
            tcp_send_flags(tcb, TCP_ACK);
        }
        return 0;
    }
    if (flags & TCP_SYN) {
        if (seq != tcb->irs) {
            tcp_send_rst_unmatched(tcb->ifindex, tcb->local_ip, tcb->remote_ip, tcb->local_port,
                                   tcb->remote_port, flags, seq, ack_num, end - seq);
            tcp_reset(tcb);
            return 0;
        }
        net_mib.tcp_syn_challenge++;
        tcp_challenge_ack(tcb);
        return 0;
    }
    return (flags & TCP_ACK) != 0;
}

/**
 * Judge the segment `seg`, not a reset, that starts at `seq`, ends
 * before `end`, its SYN and FIN counted, and acknowledges `ack_num`, for
 * the block `tcb` in SYN_RCVD, before it may end the handshake: for a passive
 * block as `tcp_rx_syn_rcvd_passive` says.
 *
 * The block of a simultaneous open judges it as Linux's
 * tcp_rcv_state_process, in tcp_validate_incoming's order and then
 * tcp_ack's (tcp_input.c:6031-6114, :3988-4009, :6867-6878): a segment
 * with neither ACK nor SYN is dropped; a SYN draws a challenge, inside the
 * receive window or outside it, but for the peer's SYN-ACK at its first
 * number, with no data or FIN and no old timestamp, that acknowledges snd_nxt;
 * any other segment with an old timestamp is dropped (`tcp_rx_paws`); one
 * outside the receive window draws a duplicate acknowledgement (`tcp_dupack`);
 * and an acknowledgement outside [snd_una, snd_nxt] is answered with a reset.
 * One of snd_una, which leaves this side's SYN unacknowledged, ends the
 * handshake as one of snd_nxt does (`tcp_handshake_done`).
 *
 * A segment with no ACK that gets this far is dropped.
 *
 * @return 1 when the segment acknowledges what it must and goes on; 0 when
 * it was answered or dropped here, after which `tcb` may be gone.
 */
static int tcp_rx_syn_rcvd(struct tcb *tcb, const struct tcp_seg *seg, uint32_t seq, uint32_t end,
                           uint32_t ack_num)
{
    uint8_t flags = seg->data[13];

    if (tcb->passive) {
        return tcp_rx_syn_rcvd_passive(tcb, seg, seq, end, ack_num);
    }
    if (!(flags & (TCP_ACK | TCP_SYN))) {
        return 0;
    }
    if ((flags & TCP_SYN) && (!(flags & TCP_ACK) || end != seq + 1u || end != tcb->rcv_nxt ||
                              ack_num != tcb->snd_nxt || tcp_ts_old(tcb, seg, TCP_PAWS_SLACK))) {
        net_mib.tcp_syn_challenge++;
        tcp_challenge_ack(tcb);
        return 0;
    }
    if (tcp_rx_paws(tcb, seg, end)) {
        return 0;
    }
    if (!tcp_in_window(tcb, seq, end)) {
        tcp_dupack(tcb, seq, end, &net_mib.tcp_ack_skipped_seq);
        return 0;
    }
    if (!(flags & TCP_ACK)) {
        return 0;
    }
    if ((int32_t)(ack_num - tcb->snd_una) < 0 || (int32_t)(ack_num - tcb->snd_nxt) > 0) {
        tcp_send_rst_unmatched(tcb->ifindex, tcb->local_ip, tcb->remote_ip, tcb->local_port,
                               tcb->remote_port, flags, seq, ack_num, end - seq);
        return 0;
    }
    return 1;
}

/**
 * Run the filter of `sock` (SO_ATTACH_FILTER) over the segment of `len`
 * bytes at `data`, its header of `hdr_len` bytes first, sent to `dst`, as
 * Linux's tcp_filter runs sk_filter_trim_cap from the TCP header: the
 * bytes of the segment to keep, never fewer than its header, or 0 to drop
 * it. The IP header is not at hand here, so a load from SKF_NET_OFF finds
 * nothing and ends the program with 0, which drops the segment.
 */
static uint16_t tcp_filter(const struct socket *sock, net_addr_t dst, const uint8_t *data,
                           uint16_t len, uint16_t hdr_len)
{
    struct sock_filter_pkt pkt;
    uint32_t keep;

    k_memset(&pkt, 0, sizeof(pkt));
    pkt.data = data;
    pkt.len = len;
    pkt.protocol = (uint16_t)(dst.family == AF_INET6 ? 0x86DD : 0x0800);
    pkt.ifindex = socket_rx_ifindex();
    pkt.hatype = 1;
    pkt.mark = ip_rx_mark;
    keep = sock_filter_run(sock->filter, &pkt);
    if (keep == 0) {
        return 0;
    }
    return keep < hdr_len ? hdr_len : keep < len ? (uint16_t)keep : len;
}

/** Answer `seg`, a SYN or a segment with an ACK, to the listener `tcb` with a
 * reset. */
static void tcp_refuse(const struct tcb *tcb, const struct tcp_seg *seg)
{
    tcp_send_rst_unmatched(tcb->ifindex, seg->dst_ip, seg->src_ip, seg->dst_port, seg->src_port,
                           seg->data[13], read32be(seg->data + 4), read32be(seg->data + 8), 1);
}

/** Enter `conn`, the block of a passive handshake from the SYN `seg`, in the
 * tables: 1, or 0 when a connection of the pair is there already, made for
 * the same SYN sent twice. */
static int tcp_passive_enter(struct tcb *conn, const struct tcp_seg *seg)
{
    uint32_t flags = spin_lock_irqsave(&tcp_table_lock);
    int fresh = tcp_find_conn(seg->dst_ip, seg->dst_port, seg->src_ip, seg->src_port) == NULL;

    if (fresh) {
        tcb_take_port(conn, seg->dst_port, TCP_PORT_FIXED);
        tcb_link(conn);
        tcb_hash_add(conn);
    }
    spin_unlock_irqrestore(&tcp_table_lock, flags);
    return fresh;
}

/** The socket and the block of a connection the listener `tcb` takes, the
 * block with its rings and its socket's, or NULL with no memory. The
 * connection takes its listener's filter, as Linux's clone of the socket
 * takes the program. */
static struct tcb *tcp_passive_alloc(const struct tcb *tcb, uint16_t port)
{
    struct sock_fprog_k *filter = NULL;
    struct socket *sock;
    struct tcb *conn;

    if (tcb->sock->filter && sock_filter_copy(tcb->sock->filter, &filter) != 0) {
        return NULL;
    }
    conn = tcb_alloc();
    if (conn && tcp_ring_alloc(conn, tcb->sock) != 0) {
        tcb_free(conn);
        conn = NULL;
    }
    if (!conn) {
        sock_filter_free(filter);
        klog(KLOG_WARN, "tcp", "accept: no control block for a connection to port %d", (int)port);
        return NULL;
    }
    sock = socket_alloc(SOCK_STREAM);
    if (!sock) {
        sock_filter_free(filter);
        tcb_free(conn);
        klog(KLOG_WARN, "tcp", "accept: no socket for a connection to port %d", (int)port);
        return NULL;
    }
    sock->uid = tcb->sock->uid;
    socket_take_options(sock, tcb->sock);
    sock->filter = filter;
    tcb_own(conn, sock);
    return conn;
}

/** Count what the full accept queue of the listener of `port` dropped, in
 * ListenOverflows and ListenDrops, and log the first of the boot. */
static void tcp_overflow_note(uint16_t port)
{
    net_mib.tcp_listen_overflows++;
    net_mib.tcp_listen_drops++;
    if (!overflow_logged) {
        overflow_logged = 1;
        klog(KLOG_WARN, "tcp",
             "accept: the queue of port %d is full and a request is dropped, which the peer sends "
             "again; later ones are not recorded",
             (int)port);
    }
}

/**
 * Whether `seg`, whose ACK would end the passive handshake `tcb`, finds the
 * accept queue full, and is dropped. The handshake stays, as Linux's
 * tcp_check_req leaves it when tcp_v4_syn_recv_sock makes no child
 * (tcp_minisocks.c:960-968 in 6.18.67): the SYN-ACK goes again by its timer,
 * the peer, which takes the connection for open, answers it or sends its data
 * again, and the first of these to find room ends the handshake. With
 * `tcp_abort_on_overflow` set the peer gets a reset and the handshake is freed,
 * after which `tcb` may be gone.
 */
static int tcp_rx_overflow(struct tcb *tcb, const struct tcp_seg *seg)
{
    if (!tcb->passive || !tcb->listener || !socket_accept_full(tcb->listener)) {
        return 0;
    }
    tcp_overflow_note(tcb->local_port);
    if (tcp_abort_on_overflow) {
        tcp_refuse(tcb, seg);
        tcp_free_half_open(tcb);
    }
    return 1;
}

/**
 * Take the segment `seg`, offering `window`, for the listener `tcb`, which
 * takes only a SYN. A segment with an ACK belongs to a connection this side
 * no longer has, one of the listener before this one or of the machine before
 * it started again, and is answered with a reset (RFC 793, page 65), as
 * Linux's tcp_rcv_state_process has it answered (net/ipv4/tcp_input.c:7026-7028
 * in 6.18): its sender would otherwise wait for ever, or send its data again
 * until it gives up. Any other segment without a SYN is dropped. When the
 * listener's accept queue is full, the SYN is dropped too, whatever
 * `tcp_abort_on_overflow` says, as Linux's tcp_conn_request drops it
 * (tcp_input.c:7528-7531 in 6.18.67): the peer sends it again a second later,
 * when `accept` may have made room, where a reset would fail its connect. When
 * free memory is inside the last quarter of the
 * reserve, the SYN is dropped, and the peer sends it again: a connection may
 * take from the rest, of which a runaway is refused all and the faults of
 * other programs the lower half, so that a login reaches its server on a
 * machine short of memory, even beside a runaway that root started, and a
 * flood of SYNs cannot take the last quarter. With no memory for the block,
 * its rings or the socket it is dropped too, as Linux's tcp_conn_request
 * drops it: the shortage may be over by the next one, where a reset would
 * fail the peer's connect. The new connection is on the address the SYN was
 * sent to, since a listener answers whatever address the machine has, and a
 * machine with two cards has two. Its socket is owned by the listener's
 * owner, since a segment received has no calling process, and takes the
 * listener's keepalive and TCP_USER_TIMEOUT, as on Linux. It has its lock from
 * before it enters the tables until its SYN-ACK is sent, so that whoever finds
 * it there meets a whole one.
 */
static void tcp_rx_syn(struct tcb *tcb, const struct tcp_seg *seg, uint32_t window)
{
    uint32_t seq = read32be(seg->data + 4), flags;
    struct socket *sock;
    struct tcb *conn;

    if (seg->data[13] & TCP_ACK) {
        tcp_refuse(tcb, seg);
        return;
    }
    if (!(seg->data[13] & TCP_SYN)) {
        return;
    }
    if (socket_accept_full(tcb->sock)) {
        tcp_overflow_note(seg->dst_port);
        return;
    }
    if (frame_free_count() <= mem_reserve_frames() / 4u) {
        net_mib.tcp_listen_drops++;
        return;
    }
    conn = tcp_passive_alloc(tcb, seg->dst_port);
    if (!conn) {
        net_mib.tcp_listen_drops++;
        return;
    }
    sock = conn->sock;

    conn->family = tcb->family;
    conn->ns = tcb->ns;
    conn->mark = tcb->mark;
    conn->passive = 1;
    socket_hold(tcb->sock);
    conn->listener = tcb->sock;
    conn->ifindex = tcb->ifindex;
    conn->local_ip = seg->dst_ip;
    conn->local_port = seg->dst_port;
    conn->remote_ip = seg->src_ip;
    conn->remote_port = seg->src_port;
    conn->irs = seq;
    conn->rcv_nxt = seq + 1;
    tcp_take_wnd(conn, window);
    tcp_take_options(conn, seg->data, seg->hdr_len);
    conn->iss = seg->reopens ? seg->isn : tcp_isn(conn);
    tcp_ts_begin(conn);
    conn->snd_nxt = conn->iss;
    conn->snd_una = conn->iss;
    conn->snd_up = conn->iss;
    conn->recover = conn->iss;

    sock->ns = tcb->ns;
    sock->mark = tcb->mark;
    sock->family = tcb->sock->family;
    sock->v6only = tcb->sock->v6only;
    sock->local_ip = seg->dst_ip;
    sock->local_port = seg->dst_port;
    sock->remote_ip = seg->src_ip;
    sock->remote_port = seg->src_port;
    flags = socket_lock_spin_nested(sock);
    if (!tcp_passive_enter(conn, seg)) {
        conn->sock = NULL;
        socket_unref_locked(sock);
        socket_unlock_spin(sock, flags);
        tcb_free(conn);
        return;
    }
    sock->tcb = conn;

    tcp_send_flags(conn, TCP_SYN | TCP_ACK);
    conn->state = TCP_SYN_RCVD;
    socket_publish(sock);
    net_mib.tcp_passive_opens++;
    socket_unlock_spin(sock, flags);
}

/**
 * Answer a segment of `flags` that starts at `seq`, occupies `occupied`
 * numbers and acknowledges `ack_num`, which is not this side's SYN, for `tcb`
 * in SYN_SENT: with a reset at `ack_num` (RFC 793, page 66), as Linux's
 * tcp_rcv_synsent_state_process answers it (net/ipv4/tcp_input.c:6728-6745 in
 * 6.18). The peer still has an old connection of this pair, a TIME_WAIT with
 * no listener behind it or one from before this machine started again, and
 * acknowledges that one's numbers to each SYN until the reset ends it. A SYN
 * not sent again yet goes two ticks later, Linux's TCP_TIMEOUT_MIN, and finds
 * the pair free.
 */
static void tcp_syn_sent_stray(struct tcb *tcb, uint8_t flags, uint32_t seq, uint32_t ack_num,
                               uint32_t occupied)
{
    if (tcb->retransmits == 0) {
        tcb->rto_due = tcp_due(tcb, 2);
    }
    tcp_send_rst_unmatched(tcb->ifindex, tcb->local_ip, tcb->remote_ip, tcb->local_port,
                           tcb->remote_port, flags, seq, ack_num, occupied);
}

/**
 * Step the state machine of `tcb` with the segment `seg`. Returns the
 * listener, with a hold, that takes the segment after it, a SYN that opens
 * the pair of a TIME_WAIT again, or NULL when the segment ends here. The
 * caller has the block's socket, and holds the block, which may be out of the
 * tables afterwards.
 *
 * A reset goes to `tcp_rx_reset`, which takes it only at the next expected
 * sequence number or the few others `tcp_rst_verdict` allows, or in
 * SYN_SENT only when it acknowledges the SYN. After the handshake and before
 * TIME_WAIT, `tcp_rx_check` drops a segment without ACK, a SYN, one
 * outside the receive window and one whose acknowledgement is refused,
 * before anything in it is taken, answering each as Linux does: a peer's
 * keepalive probe, below the next expected sequence number, is so answered
 * with a duplicate acknowledgement (RFC 9293, 3.10.7.4). A segment that
 * goes on answers the keepalive's and the zero-window probes when it
 * acknowledges something inside [snd_una, snd_nxt] (`tcp_rx_answers`).
 *
 * A listener takes only a SYN, and answers an ACK with a reset
 * (`tcp_rx_syn`).
 *
 * Simultaneous open (RFC 793) is handled in SYN_SENT: both ends sent a SYN and
 * neither has seen an ACK, so this end answers with a SYN-ACK and waits in
 * SYN_RCVD for the peer's. `snd_nxt` is rewound to `iss` first. The first SYN
 * left `snd_nxt` at `iss + 1`, the send emits at `snd_nxt` and takes its
 * retransmit sequence from it, and the peer's answering SYN-ACK acknowledges
 * `iss + 1`; a SYN-ACK sent from `iss + 1` would be acknowledged by nothing,
 * and `snd_una`, `snd_nxt` and the retransmit sequence would disagree.
 *
 * That arm is why SYN_RCVD dispatches on `passive`. A passive block was made by
 * a listener and no descriptor owns its socket until `accept` hands one over,
 * so its completion goes on the listener's queue and a reset frees both. A
 * listener's close frees the passive blocks still in their handshake, with
 * their sockets (`tcp_free_half_opens`), and a completion beside it is reset
 * (`socket_tcp_accept`). An active opener's socket belongs to a descriptor
 * already, so its
 * completion wakes that `connect` (there is no listener to queue it on) and a
 * reset is a refused connect, leaving the socket for its descriptor to close.
 * Either kind judges the segments of its handshake first (`tcp_rx_syn_rcvd`),
 * and the ACK that ends it goes on to ESTABLISHED's arm with its data and
 * FIN, as Linux's tcp_rcv_state_process takes them after the handshake: a
 * peer whose pure ACK was lost, or one that held the ACK back for its first
 * data, would otherwise wait for its retransmission.
 *
 * In ESTABLISHED (`tcp_rx_established`), an acknowledgement of new data goes
 * to `tcp_take_ack`. A duplicate (RFC 5681, section 2) acknowledges
 * `snd_una` again, with no data, no SYN or FIN and an unchanged window,
 * while data is outstanding: the peer
 * took a segment past a hole. Three in a row mean the hole is a loss and begin
 * a fast recovery, unless they repeat the acknowledgement that ended the last
 * one; each one during the recovery means a segment has left the network and
 * adds one to the congestion window. An ACK of `snd_una` that only changes the
 * window updates it; an older one changes nothing, as Linux's tcp_ack takes it.
 * In-order data advances `rcv_nxt` by what the receive ring took, so a
 * truncated tail is not acknowledged and is sent again; data past a hole is
 * kept by `tcp_take_data` and acknowledged with the byte the hole starts at,
 * which the peer's duplicate count turns into a resend. A FIN is taken once and
 * only in order, which holds only when its segment's data was taken whole, so a
 * FIN on a truncated segment does not signal EOF before its data is delivered.
 * If the acknowledgement in the same segment let `tcp_pump` send this side's
 * FIN, the peer's FIN leads to CLOSING instead of CLOSE_WAIT, the state that
 * expects the ACK of this side's FIN.
 *
 * The FIN_WAIT states follow `tcp_close` or `tcp_shutdown`. After a
 * close, which detaches the socket, or a shutdown of the receiving half
 * too, data or a FIN past rcv_nxt, which no program will read, ends the
 * connection with a reset (`tcp_rx_closed_data`), in ESTABLISHED too while
 * the FIN waits behind queued data; data and a FIN sent again are
 * acknowledged, and a FIN in order is taken. After a shutdown of the
 * sending half alone the socket reads the data and the FIN
 * (`tcp_take_fin`).
 *
 * FIN_WAIT_1 takes an ACK only inside (snd_una, snd_nxt], since a higher one
 * would move snd_una past what was sent, and moves to FIN_WAIT_2, starting
 * its limit, when this side's FIN is acknowledged. The peer's FIN is taken
 * only in order, leading to CLOSING from FIN_WAIT_1 and to TIME_WAIT from
 * FIN_WAIT_2; a duplicate or early one is acknowledged again. CLOSING and
 * LAST_ACK end when this side's FIN is acknowledged, take an acknowledgement
 * of the data before it, and acknowledge a FIN or data the peer sent again
 * (`tcp_rx_after_fin`). CLOSE_WAIT takes acknowledgements and window
 * updates as ESTABLISHED does, goes on sending queued data and a pending
 * FIN, and acknowledges a FIN or data the peer sent again because its
 * acknowledgement was lost, which would otherwise hold the peer in
 * FIN_WAIT_1 until this side's FIN. Each such segment, taken whole before,
 * counts in DelayedACKLost (`tcp_rx_resent`); one whose data runs past the
 * peer's FIN ends the connection, in all three states, as an accepted reset
 * does, and is answered with a reset (`tcp_abort_on_data`), counted in
 * TCPAbortOnData. TIME_WAIT takes a segment as `tcp_rx_time_wait` says:
 * it acknowledges a FIN the peer sent again because its acknowledgement
 * was lost and restarts its 2MSL wait, ends at a reset at `rcv_nxt`, and
 * gives a SYN past `rcv_nxt` to the listener, which opens the pair again
 * with an initial sequence number above the old connection's.
 */
static struct tcb *tcp_rx_tcb(struct tcb *tcb, struct tcp_seg *seg)
{
    const uint8_t *data = seg->data;
    uint16_t len = seg->len, hdr_len = seg->hdr_len;
    uint32_t seq = read32be(data + 4), ack_num = read32be(data + 8);
    uint8_t flags = data[13];
    uint16_t field = read16be(data + 14);
    uint32_t window, end;

    if (tcb->sock &&
        net_group_refuses_rx(tcb->sock->group, seg->src_ip, seg->dst_ip, IP_PROTO_TCP, data, len)) {
        return NULL; /* the socket's cgroup refuses it, as Linux's tcp_filter drops it */
    }
    if (tcb->sock && tcb->sock->filter) {
        len = tcp_filter(tcb->sock, seg->dst_ip, data, len, hdr_len);
        if (len == 0) {
            return NULL;
        }
    }
    tcb->segs_in += seg->segs;
    tcb->data_segs_in += len > hdr_len ? seg->segs : 0;

    end = seq + (uint32_t)(len - hdr_len) + ((flags & TCP_SYN) != 0) + ((flags & TCP_FIN) != 0);
    seg->has_ts = tcb->ts_offer && tcp_ts_find(seg);
    if (flags & TCP_RST) {
        if (!tcp_rx_reset_old(tcb, seg)) {
            tcp_rx_reset(tcb, seq, end, ack_num, flags);
        }
        return NULL;
    }
    if (tcb->state == TCP_TIME_WAIT) {
        return tcp_rx_time_wait(tcb, seg, seq, end) ? tcp_time_wait_reopen(tcb, seg) : NULL;
    }
    window = (flags & TCP_SYN) ? field : (uint32_t)field << tcb->snd_wscale;
    if (tcp_synced(tcb)) {
        if (!tcp_rx_check(tcb, seg, (uint32_t)(len - hdr_len))) {
            return NULL;
        }
        tcp_ts_take(tcb, seg);
        tcp_ts_rtt(tcb, seg);
    }
    tcp_rx_answers(tcb, flags, ack_num);

    switch (tcb->state) {
    case TCP_LISTEN:
        tcp_rx_syn(tcb, seg, window);
        break;

    case TCP_SYN_RCVD:
        if (!tcp_rx_syn_rcvd(tcb, seg, seq, end, ack_num) || tcp_rx_overflow(tcb, seg)) {
            break;
        }
        tcp_ts_take(tcb, seg);
        tcp_handshake_done(tcb, ack_num, window);
        if (!tcb->passive) {
            socket_tcp_connected(tcb->sock);
        } else if (tcb->listener) {
            socket_tcp_accept(tcb->listener, tcb->sock);
            tcb_forget_listener(tcb);
        }
        if (tcb->in_use) {
            tcp_rx_established(tcb, seg, len, window);
        }
        break;

    case TCP_SYN_SENT:
        if ((flags & TCP_SYN) && !(flags & TCP_ACK)) {
            tcb->irs = seq;
            tcb->rcv_nxt = seq + 1;
            tcp_take_wnd(tcb, window);
            tcp_take_options(tcb, data, hdr_len);
            tcb->snd_nxt = tcb->iss;
            tcp_send_flags(tcb, TCP_SYN | TCP_ACK);
            tcb->state = TCP_SYN_RCVD;
            break;
        }
        if ((flags & TCP_ACK) && ack_num != tcb->snd_nxt) {
            tcp_syn_sent_stray(tcb, flags, seq, ack_num, end - seq);
            break;
        }
        if (tcp_ts_stray(tcb, seg)) {
            net_mib.tcp_paws_active++;
            tcp_send_rst_unmatched(tcb->ifindex, tcb->local_ip, tcb->remote_ip, tcb->local_port,
                                   tcb->remote_port, flags, seq, ack_num, end - seq);
            break;
        }
        if (!(flags & TCP_SYN) || !(flags & TCP_ACK)) {
            break;
        }

        tcb->irs = seq;
        tcb->rcv_nxt = seq + 1;
        tcp_take_options(tcb, data, hdr_len);
        tcp_handshake_done(tcb, ack_num, window);
        tcp_send_flags(tcb, TCP_ACK);
        socket_tcp_connected(tcb->sock);
        break;

    case TCP_ESTABLISHED:
        tcp_rx_established(tcb, seg, len, window);
        break;

    case TCP_FIN_WAIT_1: {
        uint16_t payload_len = (uint16_t)(len - hdr_len);
        const uint8_t *payload = data + hdr_len;
        int needs_ack = 0, queued = 1;

        if ((flags & TCP_ACK) && (int32_t)(ack_num - tcb->snd_una) > 0 &&
            (int32_t)(ack_num - tcb->snd_nxt) <= 0) {
            tcp_take_ack(tcb, ack_num, window);
            if (ack_num == tcb->snd_nxt) {
                tcb->state = TCP_FIN_WAIT_2;
                if (!tcb->sock) {
                    tcb->oow_stamp = 0; /* new FIN_WAIT_2 record on Linux */
                }
                tcb->retx_flags = 0;
                tcb->rto_due = 0;
                tcb->timewait_until = tcp_due(tcb, TCP_FIN_WAIT2_TICKS);
            }
        }

        tcp_rx_urgent(tcb, data, hdr_len, len);
        if (tcp_rx_closed_data(tcb, flags, seq, payload_len, ack_num)) {
            break;
        }
        tcp_rx_resent(tcb, flags, seq, payload_len);
        if (payload_len > 0) {
            queued = tcp_take_data(tcb, seq, payload, payload_len, flags & TCP_FIN);
            needs_ack = 1;
        }

        if (flags & TCP_FIN) {
            if (queued && seq + payload_len == tcb->rcv_nxt) {
                tcb->rcv_nxt++;
                tcp_take_fin(tcb);
                if (tcb->state == TCP_FIN_WAIT_2) {
                    tcp_enter_time_wait(tcb);
                } else {
                    tcb->state = TCP_CLOSING;
                }
            }
            needs_ack = 1;
        }

        if (needs_ack) {
            tcb->rcv_wnd = tcp_rcv_window(tcb);
            tcp_send_flags(tcb, TCP_ACK);
        }
        break;
    }

    case TCP_FIN_WAIT_2: {
        uint16_t payload_len = (uint16_t)(len - hdr_len);
        const uint8_t *payload = data + hdr_len;
        int needs_ack = 0, queued = 1;

        tcp_rx_urgent(tcb, data, hdr_len, len);
        if (tcp_rx_closed_data(tcb, flags, seq, payload_len, ack_num)) {
            break;
        }
        tcp_rx_resent(tcb, flags, seq, payload_len);
        if (payload_len > 0) {
            queued = tcp_take_data(tcb, seq, payload, payload_len, flags & TCP_FIN);
            needs_ack = 1;
        }
        if (flags & TCP_FIN) {
            if (queued && seq + payload_len == tcb->rcv_nxt) {
                tcb->rcv_nxt++;
                tcp_take_fin(tcb);
                tcp_enter_time_wait(tcb);
            }
            needs_ack = 1;
        }
        if (needs_ack) {
            tcb->rcv_wnd = tcp_rcv_window(tcb);
            tcp_send_flags(tcb, TCP_ACK);
        }
        break;
    }

    case TCP_CLOSING:
        if ((flags & TCP_ACK) && ack_num == tcb->snd_nxt) {
            tcb->retx_flags = 0;
            tcb->rto_due = 0;
            tcp_enter_time_wait(tcb);
        } else {
            if ((flags & TCP_ACK) && (int32_t)(ack_num - tcb->snd_una) > 0 &&
                (int32_t)(ack_num - tcb->snd_nxt) < 0) {
                tcp_take_ack(tcb, ack_num, window);
            }
            (void)tcp_rx_after_fin(tcb, flags, seq, (uint32_t)(len - hdr_len), ack_num);
        }
        break;

    case TCP_LAST_ACK:
        if ((flags & TCP_ACK) && ack_num == tcb->snd_nxt) {
            tcp_closed_or_free(tcb);
        } else {
            if ((flags & TCP_ACK) && (int32_t)(ack_num - tcb->snd_una) > 0 &&
                (int32_t)(ack_num - tcb->snd_nxt) < 0) {
                tcp_take_ack(tcb, ack_num, window);
            }
            (void)tcp_rx_after_fin(tcb, flags, seq, (uint32_t)(len - hdr_len), ack_num);
        }
        break;

    case TCP_CLOSE_WAIT:
        if (tcp_rx_after_fin(tcb, flags, seq, (uint32_t)(len - hdr_len), ack_num)) {
            break;
        }
        if ((flags & TCP_ACK) && (int32_t)(ack_num - tcb->snd_una) > 0 &&
            (int32_t)(ack_num - tcb->snd_nxt) <= 0) {
            tcp_take_ack(tcb, ack_num, window);
            break;
        } else if ((flags & TCP_ACK) && ack_num == tcb->snd_una && window != tcb->snd_wnd) {
            tcp_take_wnd(tcb, window);
            tcp_arm_zwp(tcb);
        }
        tcp_pump(tcb);
        break;

    case TCP_TIME_WAIT: /* `tcp_rx_time_wait` took the segment */
    case TCP_CLOSED:
    default:
        break;
    }
    return NULL;
}

/** Answer the segment `seg`, which no block takes, with a reset unless it is
 * one (`tcp_send_rst_unmatched`). */
static void tcp_rx_unmatched(const struct tcp_seg *seg)
{
    uint8_t flags = seg->data[13];

    if (!(flags & TCP_RST)) {
        tcp_send_rst_unmatched(0, seg->dst_ip, seg->src_ip, seg->dst_port, seg->src_port, flags,
                               read32be(seg->data + 4), read32be(seg->data + 8),
                               (uint32_t)(seg->len - seg->hdr_len) + ((flags & TCP_SYN) != 0) +
                                   ((flags & TCP_FIN) != 0));
    }
}

/* A segment left to the call that has its socket, with what the network layer
 * said of it (`ip_rx_ifindex`, `ip_rx_mark`); its bytes follow the record. */
struct tcp_late_seg {
    struct sock_late late;
    struct tcb *tcb; /* the block it was found for, with a hold */
    struct tcp_seg seg;
    int ifindex;
    uint32_t mark;
};

static void tcp_rx_blocks(struct tcp_seg *seg, struct tcb *tcb);

/** The block for the segment `seg`, as `tcp_find` finds it. */
static struct tcb *tcp_seg_find(const struct tcp_seg *seg)
{
    return tcp_find(seg->dst_ip, seg->dst_port, seg->src_ip, seg->src_port);
}

/** Take the segment of `late` in the call that had its socket, and what a
 * listener takes after a TIME_WAIT as a segment that has just come. One whose
 * block was freed meanwhile is dropped, as Linux's tcp_rcv_state_process drops
 * it in TCP_CLOSE: a block out of the tables names a namespace that may have
 * ended (`tcp_ns_gone`), and the peer sends the segment again. */
static void tcp_rx_late(struct sock_lock *l, struct sock_late *late)
{
    struct tcp_late_seg *s = (struct tcp_late_seg *)late; /* its first member */
    struct tcb *tcb = s->tcb;
    uint32_t flags = net_enter(), mark = ip_rx_mark;
    const struct netns *ns = ip_ns;
    int ifindex = ip_rx_ifindex;

    (void)l;
    if (tcb->in_use) {
        struct tcb *listener;

        ip_ns = tcb->ns;
        ip_rx_ifindex = s->ifindex;
        ip_rx_mark = s->mark;
        listener = tcp_rx_tcb(tcb, &s->seg);
        if (listener) {
            tcp_rx_blocks(&s->seg, listener);
        }
        ip_ns = ns;
        ip_rx_ifindex = ifindex;
        ip_rx_mark = mark;
    }
    net_unlock(flags);
    tcb_put(tcb);
    kfree(s);
}

/**
 * Leave to the call that has the socket of `tcb` the `len` bytes of data at
 * `at` of the segment `seg`, with its header, as a segment that stands for
 * `segs` of the network's. Returns 0 when the heap has no room or the bytes
 * left already pass Linux's bound (tcp_add_backlog): twice the receive buffer,
 * half the send buffer and 64 KiB.
 */
static int tcp_rx_keep(struct tcb *tcb, const struct tcp_seg *seg, uint32_t at, uint32_t len,
                       uint16_t segs)
{
    uint32_t bytes = (uint32_t)sizeof(struct tcp_late_seg) + seg->hdr_len + len;
    uint32_t rcv =
        (uint32_t)tcb->sk->rcvbuf < 0x40000000u ? (uint32_t)tcb->sk->rcvbuf : 0x40000000u;
    uint32_t limit = 2u * rcv + (uint32_t)tcb->sk->sndbuf / 2u + 65536u;
    struct tcp_late_seg *s = kmalloc(bytes);
    uint8_t *data;

    if (!s) {
        return 0;
    }
    data = (uint8_t *)(s + 1);
    k_memcpy(data, seg->data, seg->hdr_len);
    k_memcpy(data + seg->hdr_len, seg->data + seg->hdr_len + at, len);
    write32be(data + 4, read32be(data + 4) + at);
    if (seg->hdr_len + at + len < seg->len) {
        data[13] &= (uint8_t)~TCP_PSH; /* the last segment's */
    }
    s->late.run = tcp_rx_late;
    s->late.bytes = bytes;
    s->tcb = tcb;
    s->seg = *seg;
    s->seg.data = data;
    s->seg.len = (uint16_t)(seg->hdr_len + len);
    s->seg.segs = segs;
    s->ifindex = ip_rx_ifindex;
    s->mark = ip_rx_mark;
    if (!sock_later(&tcb->sk->lock, &s->late, limit)) {
        kfree(s);
        return 0;
    }
    tcb_hold(tcb);
    return 1;
}

/**
 * Leave the segment `seg` to the call that has the socket of `tcb`. A joined
 * one that finds no room whole is left as the segments it came in, as far as
 * they do, since a heap in pieces that has none of 32 KiB has some of 2 KiB for
 * long, and the peer would send a stream's data again and again into it. What
 * finds no room is dropped, which the peer mends by sending it again. The
 * caller holds the socket's spinlock.
 */
static void tcp_rx_leave(struct tcb *tcb, const struct tcp_seg *seg)
{
    uint32_t len = (uint32_t)(seg->len - seg->hdr_len), at = 0;

    if (tcp_rx_keep(tcb, seg, 0, len, seg->segs)) {
        return;
    }
    while (seg->segs > 1 && at < len &&
           tcp_rx_keep(tcb, seg, at, len - at < seg->size ? len - at : seg->size, 1)) {
        at += seg->size;
    }
    if (at < len || len == 0) {
        net_mib.tcp_backlog_drop++;
    }
}

/** Give the segment `seg` to `tcb`, found for it, whose hold the caller keeps:
 * the block that takes it next, with a hold, or NULL when it ends here. A block
 * that left the tables between the search and its lock is searched for again,
 * as Linux's tcp_v4_rcv looks up again for a socket that has gone. */
static struct tcb *tcp_rx_block(struct tcb *tcb, struct tcp_seg *seg)
{
    struct tcb *next = NULL;
    uint32_t flags = socket_lock_spin(tcb->sk);
    int gone = !tcb->in_use;

    if (!gone && sock_owned(&tcb->sk->lock)) {
        tcp_rx_leave(tcb, seg);
    } else if (!gone) {
        next = tcp_rx_tcb(tcb, seg);
    }
    socket_unlock_spin(tcb->sk, flags);
    if (gone) {
        next = tcp_seg_find(seg);
        if (!next) {
            tcp_rx_unmatched(seg);
        }
    }
    return next;
}

/** Give the segment `seg` to `tcb`, whose hold this lets go, and to each block
 * that takes it after; with NULL, answer that no block has it. */
static void tcp_rx_blocks(struct tcp_seg *seg, struct tcb *tcb)
{
    if (!tcb) {
        tcp_rx_unmatched(seg);
    }
    while (tcb) {
        struct tcb *next = tcp_rx_block(tcb, seg);

        tcb_put(tcb);
        tcb = next;
    }
}

/**
 * A segment shorter than the header, longer than TCP_SEG_MAX, with a bad
 * checksum, or with a header length below 20 bytes or past its end is
 * dropped. The checksum is computed against the address the segment was sent
 * to, which on a machine with two cards is not always the first card's.
 */
static void tcp_rx_addr(net_addr_t src_ip, net_addr_t dst_ip, const uint8_t *data, uint16_t len)
{
    struct tcp_seg seg;

    net_assert_held();
    k_memset(&seg, 0, sizeof(seg));
    seg.hdr_len = tcp_seg_check(src_ip, dst_ip, data, len);
    if (seg.hdr_len == 0) {
        return;
    }
    seg.src_ip = src_ip;
    seg.dst_ip = dst_ip;
    seg.src_port = read16be(data + 0);
    seg.dst_port = read16be(data + 2);
    seg.data = data;
    seg.len = len;
    seg.segs = 1;
    seg.size = (uint16_t)(len - seg.hdr_len);
    tcp_join_rx(&seg);
}

void tcp_rx_seg(struct tcp_seg *seg)
{
    tcp_rx_blocks(seg, tcp_seg_find(seg));
}

void tcp_count(struct tcp_counts *c)
{
    uint32_t flags;
    const struct tcb *t;

    k_memset(c, 0, sizeof(*c));
    flags = spin_lock_irqsave(&tcp_table_lock);
    for (t = tcbs; t; t = t->next) {
        if (t->state == TCP_TIME_WAIT) {
            c->tw++;
            continue;
        }
        c->alloc++;
        if (t->state == TCP_CLOSED) {
            continue;
        }
        c->inuse++;
        c->orphan += t->sock == NULL;
        c->estab += t->state == TCP_ESTABLISHED || t->state == TCP_CLOSE_WAIT;
    }
    spin_unlock_irqrestore(&tcp_table_lock, flags);
}

/** The bytes from the count `head` to `tail`, or 0 when a call or a segment
 * moved `head` past the `tail` read before it. */
static uint32_t tcp_span(uint32_t tail, uint32_t head)
{
    return (int32_t)(tail - head) > 0 ? tail - head : 0;
}

int tcp_snapshot(struct tcp_row **rows)
{
    uint32_t flags;
    const struct netns *ns = net_ns_here();
    const struct tcb *t;
    struct tcp_row *out;
    int n = 0, room;

    *rows = NULL;
    flags = spin_lock_irqsave(&tcp_table_lock);
    for (t = tcbs; t; t = t->next) {
        n += t->ns == ns;
    }
    spin_unlock_irqrestore(&tcp_table_lock, flags);
    if (n == 0) {
        return 0;
    }
    out = kmalloc(sizeof(*out) * (size_t)n);
    if (!out) {
        return -1;
    }
    room = n;
    n = 0;
    flags = spin_lock_irqsave(&tcp_table_lock);
    for (t = tcbs; t && n < room; t = t->next) {
        if (t->ns != ns) {
            continue;
        }
        out[n].family = t->family;
        out[n].local_ip = t->local_ip;
        out[n].local_port = t->local_port;
        out[n].remote_ip = t->remote_ip;
        out[n].remote_port = t->remote_port;
        out[n].state = (int)t->state;
        out[n].txq = tcp_span(t->send_tail, t->send_ack);
        out[n].rxq = tcp_span(t->recv_tail, t->recv_head);
        out[n].backlog = 0;
        if (t->state == TCP_LISTEN) {
            out[n].rxq = (uint32_t)t->sk->accept_count;
            out[n].backlog = (uint32_t)t->sk->backlog;
        }
        out[n].uid = t->uid;
        out[n].inode = t->sock && t->state != TCP_TIME_WAIT ? t->inode : 0;
        out[n].cookie = t->inode;
        out[n].snd_wnd = t->snd_wnd;
        out[n].cwnd = t->cwnd;
        out[n].in_flight = tcp_span(t->snd_nxt, t->snd_una);
        out[n].unsent = tcp_span(t->send_tail, t->send_head);
        out[n].rto_timer = tcp_left(t->rto_due);
        out[n].zwp_timer = tcp_left(t->zwp_due);
        out[n].tx_refused = t->tx_refused;
        out[n].retransmits = t->retransmits;
        out[n].refused_for = t->refused_since ? TCP_NOW() + 1 - t->refused_since : 0;
        out[n].snd_mss = t->snd_mss;
        out[n].snd_wscale = t->snd_wscale;
        out[n].rcv_wscale = t->rcv_wscale;
        out[n].sack_ok = t->sack_ok;
        out[n].rto_backoff = t->rto_backoff;
        out[n].recovering = t->recovering;
        out[n].rto = t->rto;
        out[n].srtt = t->srtt;
        out[n].rttvar = t->rttvar;
        out[n].srtt_us = t->srtt_us;
        out[n].rttvar_us = t->rttvar_us;
        out[n].ssthresh = t->ssthresh;
        out[n].timewait_left =
            (int32_t)(t->timewait_until - TCP_NOW()) > 0 ? t->timewait_until - TCP_NOW() : 0;
        n++;
    }
    spin_unlock_irqrestore(&tcp_table_lock, flags);
    *rows = out;
    return n;
}

/** Put the 32-bit `v` at byte `at` of `out`, in the machine's order. */
static void info32(uint8_t *out, uint32_t at, uint32_t v)
{
    k_memcpy(out + at, &v, sizeof(v));
}

/** Put the 64-bit `v` at byte `at` of `out`, in the machine's order. */
static void info64(uint8_t *out, uint32_t at, uint64_t v)
{
    k_memcpy(out + at, &v, sizeof(v));
}

/** The milliseconds since the tick `at`, 0 for one never set. */
static uint32_t info_since(uint32_t at)
{
    return at ? (TCP_NOW() - at) * (1000u / TICK_HZ) : 0;
}

/** The segments `bytes` make at the connection's segment size, rounded up. */
static uint32_t info_segs(const struct tcb *t, uint32_t bytes)
{
    uint32_t mss = t->snd_mss ? t->snd_mss : TCP_MSS_DEFAULT;

    return (bytes + mss - 1u) / mss;
}

void tcp_info_get(const struct socket *sock, uint8_t out[TCP_INFO_SIZE])
{
    const struct tcb *t = sock->tcb;
    uint32_t mss, in_flight, sacked;

    k_memset(out, 0, TCP_INFO_SIZE);
    if (!t) {
        out[0] = 7; /* TCP_CLOSE */
        info32(out, 8, TCP_RTO_INIT * TICK_US);
        info32(out, 16, TCP_MSS_DEFAULT);
        info32(out, 20, TCP_MSS_DEFAULT);
        info32(out, 76, 0x7FFFFFFFu); /* TCP_INFINITE_SSTHRESH */
        info32(out, 80, TCP_INIT_SEGS);
        info32(out, 88, TCP_DUP_ACKS);
        info64(out, 112, ~(uint64_t)0);
        return;
    }
    mss = t->snd_mss ? t->snd_mss : TCP_MSS_DEFAULT;
    in_flight = t->snd_nxt - t->snd_una;
    sacked = tcp_sacked_below(t, t->snd_nxt);
    out[0] = (uint8_t)tcp_state_to_linux((int)t->state);
    out[1] = t->recovering == TCP_RECOVER_RTO    ? 4 /* TCP_CA_Loss */
             : t->recovering == TCP_RECOVER_FAST ? 3 /* TCP_CA_Recovery */
             : t->dup_acks || t->sack_count      ? 1 /* TCP_CA_Disorder */
                                                 : 0;     /* TCP_CA_Open */
    out[2] = t->rto_backoff;
    out[3] = t->zwp_probes ? t->zwp_probes : t->ka_probes;
    out[4] = t->rto_backoff;
    out[5] = (uint8_t)((t->ts_ok ? 1u : 0u) | (t->sack_ok ? 2u : 0u) | (t->ws_offer ? 4u : 0u));
    out[6] = (uint8_t)((t->snd_wscale & 15u) | (t->rcv_wscale & 15u) << 4);
    info32(out, 8, t->rto * TICK_US);
    info32(out, 12, TCP_DELACK_TICKS * TICK_US);
    info32(out, 16, mss);
    info32(out, 20, t->rcv_mss);
    if (t->state == TCP_LISTEN) {
        if (t->sock) {
            info32(out, 24, (uint32_t)t->sock->accept_count);
            info32(out, 28, (uint32_t)t->sock->backlog);
        }
    } else {
        info32(out, 24, info_segs(t, in_flight));
        info32(out, 28, info_segs(t, sacked));
    }
    if (t->sack_recovery && t->sack_count) {
        uint32_t high = tcp_lost_end(t);

        if ((int32_t)(high - t->retx_nxt) > 0) {
            info32(out, 32,
                   info_segs(t, (high - t->retx_nxt) - (tcp_sacked_below(t, high) -
                                                        tcp_sacked_below(t, t->retx_nxt))));
        }
    } else if (t->recovering == TCP_RECOVER_RTO) {
        info32(out, 32, info_segs(t, t->recover - t->retx_nxt));
    }
    info32(out, 44, info_since(t->data_sent_at));
    info32(out, 52, t->rcv_data_seen ? info_since(t->rcv_data_at) : 0);
    info32(out, 56, info_since(t->rcv_stamp));
    info32(out, 60, mss + (t->remote_ip.family == AF_INET6 ? 60u : 40u));
    info32(out, 64, t->rcv_wnd);
    info32(out, 68, t->srtt_us >> 3);
    info32(out, 72, t->rttvar_us >> 2);
    info32(out, 76, t->ssthresh >= 0x7FFFFFFFu ? 0x7FFFFFFFu : t->ssthresh / mss);
    info32(out, 80, t->cwnd / mss);
    info32(out, 84, t->mss_max ? t->mss_max : mss);
    info32(out, 88, t->reordering);
    info32(out, 92, t->rcv_rtt_us >> 3);
    info32(out, 96, t->rcvq_space);
    info32(out, 100, t->retransmits);
    info64(out, 112, ~(uint64_t)0);
    info64(out, 120, t->snd_acked);
    info64(out, 128, t->bytes_received);
    info32(out, 136, t->segs_out);
    info32(out, 140, t->segs_in);
    info32(out, 144, t->send_tail - t->send_head);
    info32(out, 152, t->data_segs_in);
    info32(out, 156, t->data_segs_out);
    info32(out, 192, info_segs(t, t->snd_acked));
    info64(out, 200, t->bytes_sent);
    info64(out, 208, t->bytes_retrans);
    info32(out, 216, t->dsack_dups);
    info32(out, 220, t->reord_seen);
    info32(out, 228, t->snd_wnd);
    info32(out, 232, t->rcv_wnd);
    out[240] = (uint8_t)t->total_rto;
    out[241] = (uint8_t)(t->total_rto >> 8);
}

int tcp_state_to_linux(int state)
{
    switch ((tcp_state_t)state) {
    case TCP_ESTABLISHED:
        return 1;
    case TCP_SYN_SENT:
        return 2;
    case TCP_SYN_RCVD:
        return 3;
    case TCP_FIN_WAIT_1:
        return 4;
    case TCP_FIN_WAIT_2:
        return 5;
    case TCP_TIME_WAIT:
        return 6;
    case TCP_CLOSED:
        return 7;
    case TCP_CLOSE_WAIT:
        return 8;
    case TCP_LAST_ACK:
        return 9;
    case TCP_LISTEN:
        return 10;
    case TCP_CLOSING:
        return 11;
    default:
        return 7;
    }
}

/** Deliver an IPv4 segment to the common TCP state machine. */
void tcp_rx(uint32_t src, uint32_t dst, const uint8_t *data, uint16_t len)
{
    tcp_rx_addr(net_addr4(src), net_addr4(dst), data, len);
}

/** Deliver an IPv6 segment with the receiving link's scope. */
void tcp6_rx(int ifindex, const uint8_t *src, const uint8_t *dst, const uint8_t *data, uint16_t len)
{
    tcp_rx_addr(net_addr6(src, (uint32_t)ifindex), net_addr6(dst, (uint32_t)ifindex), data, len);
}
