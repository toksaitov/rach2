#ifndef _TCP_H_
#define _TCP_H_

#include "../../lib/kint.h"
#include "../../lib/rbtree.h"
#include "../socket/address.h"
#include "../socket/socklock.h"
#include "../../timer.h"
#include "tcpbuf.h"

/*
 * tcp: the Transmission Control Protocol. Each connection, and each
 * listener, is a control block (`struct tcb`) from the kernel heap, on one
 * list. The socket layer opens, sends on and closes connections through the
 * calls below, each on a socket it has; `ip_rx` gives each segment
 * received to `tcp_rx`, and one timer (sys/svctimer.h) runs at the first
 * deadline any connection waits for, both with interrupts off.
 */

/* The flag bits of a segment's byte 13. */
#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_PSH 0x08
#define TCP_ACK 0x10
#define TCP_URG 0x20

/* The states of the peer's urgent byte (`urg_state` in struct tcb), Linux's
 * TCP_URG_NOTYET, TCP_URG_VALID and TCP_URG_READ: none, or none the reader has
 * not passed; named by a pointer and still to come; here, for MSG_OOB; and
 * taken by MSG_OOB, its place in the stream still ahead of the reader. */
#define TCP_URG_NONE  0
#define TCP_URG_AHEAD 1
#define TCP_URG_HERE  2
#define TCP_URG_TAKEN 3

/* The header without options, and the largest segment either side sends:
 * a card's largest MTU, 1500 bytes, less 40 bytes of IPv4 and TCP headers.
 * A SYN offers its interface's MTU less the headers, at most this, and a
 * segment sent fits the path's MTU. */
#define TCP_HDR_SIZE            20
#define TCP_MSS                 1460
#define TCP_INIT_SEGS           4 /* initial congestion window, in segments (RFC 6928) */
#define TCP_INIT_CWND           (TCP_INIT_SEGS * TCP_MSS)
/* The slow-start threshold of a connection that has lost nothing yet: none,
 * as Linux's TCP_INFINITE_SSTHRESH (RFC 5681, section 3.1). */
#define TCP_SSTHRESH_NONE       0x7FFFFFFFu
/* A slow start ends before it loses anything, as the HyStart of Linux's
 * default congestion control ends it (`tcp_hystart`), from a window of
 * TCP_HYSTART_LOW_WINDOW segments on: once the acknowledgements of a round,
 * none more than TCP_HYSTART_ACK_DELTA microseconds after the one before,
 * have come for more than half the connection's least round trip, or once
 * the least of a round's round trips, of which the first
 * TCP_HYSTART_MIN_SAMPLES only add to the count, is more than the least
 * of the connection by an eighth of that, 4 ms at least and 16 at most.
 * Policy: the gap is Linux's 2 ms and a tick, since this side takes an
 * acknowledgement up to a tick late, behind an output or the timer's
 * pass, and one late acknowledgement would end the train for its round. */
#define TCP_HYSTART_LOW_WINDOW  16u
#define TCP_HYSTART_MIN_SAMPLES 8u
#define TCP_HYSTART_ACK_DELTA   (2000u + TICK_US)
#define TCP_HYSTART_DELAY_MIN   4000u
#define TCP_HYSTART_DELAY_MAX   16000u
/* The segment size a peer gets when its SYN has no MSS option (RFC 9293),
 * and the least one may ask for: Linux's floor against a peer that asks
 * for tiny segments to make a sender do more work per byte. */
#define TCP_MSS_DEFAULT         536
#define TCP_MSS_MIN             48
/* The window field's largest value, and the largest shift of the window scale
 * option (RFC 7323, section 2.3). */
#define TCP_WINDOW_SIZE         65535
#define TCP_WSCALE_MAX          14
/* Policy: the new bytes one output sends, and one step of a send copies: 64
 * KiB, some 45 segments, since an output runs with interrupts off. The
 * acknowledgements of what went bring the output back for the rest. */
#define TCP_OUTPUT_MAX          65536u
/* Policy: the bytes in flight to a peer on this machine, whose segments wait on
 * a loopback backlog that holds `netdev_max_backlog` datagrams, a thousand, of
 * every program, and drops one too many. They are acknowledged as soon as they
 * are delivered, so more would carry nothing faster. */
#define TCP_LOOP_FLIGHT         65536u
/* How long a send that was refused memory waits before it asks again, when no
 * acknowledgement comes first: 20 ms, within the 200 that Linux's
 * sk_stream_wait_memory draws from. */
#define TCP_MEM_TICKS           (TICK_HZ / 50u)
/* How many connections with bytes the driver refused a tick sends for, in
 * rotation, so that a full card does not hold the timer for every blocked
 * connection's wait and no connection waits behind the others for ever. */
#define TCP_TICK_PUMPS          4
/* Policy: a connection keeps data that arrived past holes in up to 128
 * ranges of sequence numbers, one for each hole at a time. A path that brings
 * a share of the frames late opens as many holes at once as frames come late
 * within that delay, 5 per cent by 5 ms at a gigabit a second some twenty,
 * and a range past the table is dropped and sent again as if it were lost;
 * Linux keeps every segment its receive buffer has room for. */
#define TCP_OOO_RANGES          128
/* The SACK blocks an acknowledgement names at most: four, 36 bytes of
 * options, or three beside the timestamps (RFC 2018). */
#define TCP_SACK_BLOCKS         4
/* The bytes the timestamps take in the header of each segment of a connection
 * that has them: two NOPs and the option (RFC 7323, appendix A). */
#define TCP_TS_SPACE            12u
/* The ranges a sender keeps of those the peer's SACK options reported:
 * TCP_SACK_SCORE in the control block, twice what an option holds, which
 * serve a loss of a few segments, and beyond them a heap array four times
 * as large at each step up to TCP_SACK_SCORE_MAX (`struct tcb`'s
 * `sack_more`), since a queue that overflows in a slow start leaves a hole
 * between each two segments of hundreds, and the peer names a range only
 * when it changes. Linux marks each segment of its queue. */
#define TCP_SACK_SCORE          8
#define TCP_SACK_SCORE_MAX      2048u
/* The ends of receive buffers a block keeps in itself; more go to a table
 * on the heap (`recv_seg_heap`). */
#define TCP_RECV_SEGS           32
/* The most bytes of the table of receive buffers on the heap. */
#define TCP_RECV_SEG_BYTES      524288u

/* The timers are written in milliseconds and kept in ticks of the kernel's
 * clock; TCP_MS rounds up, so that no timer is shorter than asked or 0. */
#define TCP_MS(ms)               MS_TO_TICKS(ms)
/* The retransmission timeout: 1 s before a round trip is measured (RFC
 * 6298), then the smoothed round trip plus four deviations, at least 200 ms,
 * Linux's floor, which covers a peer's delayed acknowledgement, and at most
 * 60 s after doubling. */
#define TCP_RTO_INIT             TCP_MS(1000)
#define TCP_RTO_MIN              TCP_MS(200)
#define TCP_RTO_MAX              TCP_MS(60000)
/* TIME_WAIT lasts 60 s, Linux's TCP_TIMEWAIT_LEN, so that no segment of a
 * connection is taken for one of the next on the same addresses and ports;
 * policy: a detached block in FIN_WAIT_2, whose peer may go with neither a
 * FIN nor a reset, is freed after 10 s (cf. Linux's tcp_fin_timeout). */
#define TCP_2MSL_TICKS           TCP_MS(60000)
#define TCP_FIN_WAIT2_TICKS      TCP_MS(10000)
/* Policy: a detached block that still has data or a FIN to deliver, in
 * ESTABLISHED, CLOSE_WAIT, FIN_WAIT_1, CLOSING or LAST_ACK, is given up when
 * its peer has acknowledged nothing for 30 s, rather than after the minutes
 * TCP_MAX_RETX doublings can take, since no program waits on it (cf. Linux's
 * tcp_orphan_retries). */
#define TCP_ORPHAN_TICKS         TCP_MS(30000)
/* How long queued bytes may wait from the first transmit the driver refused
 * to the last, with no segment sent between and the link up, before the
 * connection is given up: 30 s. While the link is down the wait does not
 * run, so a cable out for a minute ends nothing. */
#define TCP_REFUSE_GIVEUP_TICKS  TCP_MS(30000)
/* The wait before the next zero-window probe when the driver refused the
 * last, as Linux's TCP_RESOURCE_PROBE_INTERVAL: 500 ms. */
#define TCP_RESOURCE_PROBE_TICKS TCP_MS(500)
/* The least wait between two acknowledgements a connection sends to answer
 * segments it cannot accept, a sequence outside the receive window, a SYN,
 * a reset or an acknowledgement it challenges (RFC 5961), as Linux's
 * tcp_invalid_ratelimit: 500 ms, so that two ends that each find the
 * other's segments unacceptable do not answer each other for ever. */
#define TCP_INVALID_RATELIMIT    TCP_MS(500)
/* The protection against wrapped sequence numbers (RFC 7323, section 5), with
 * Linux's figures: an open connection takes a timestamp one millisecond older
 * than the last (TCP_PAWS_WINDOW), and any at all when the last came 24 days
 * ago (TCP_PAWS_WRAP), before which the peer's clock cannot have passed half
 * its circle; and a connection opening or in TIME_WAIT takes a reset with any
 * timestamp 60 s after the last (TCP_PAWS_MSL). */
#define TCP_PAWS_SLACK           1
#define TCP_PAWS_WRAP_TICKS      (24u * 86400u * TICK_HZ)
#define TCP_PAWS_MSL_TICKS       (60u * TICK_HZ)
/* A handshake is given up after this many retransmissions of its SYN or
 * SYN-ACK. */
#define TCP_SYN_RETRIES          7
/*
 * The give-up of a synchronized connection is Linux's: the time that
 * `tcp_retries2` retransmissions take when the first waits 200 ms and each
 * doubles up to 120 s, about 924.6 s for the default of 15, measured from
 * the first retransmission of the loss, a fast one or a timeout's, as
 * Linux measures it (`tcp_retx_limit`). These are Linux's figures
 * and not this stack's own bounds above, so that a connection to a peer
 * that went away lasts as long as on Linux. TCP_USER_TIMEOUT replaces the
 * figure with the socket's own, in milliseconds, in every state.
 */
#define TCP_RETRIES2_DEFAULT     15
#define TCP_MODEL_RTO_BASE_MS    200u
#define TCP_MODEL_RTO_MAX_MS     120000u
/* The longest wait between zero-window probes, Linux's TCP_RTO_MAX of 120 s,
 * the cap of its tcp_probe0_when, so that with a timeout of 200 ms the
 * connection is given up after `tcp_retries2` unanswered probes 924.6 s
 * after the window closed, as on Linux. */
#define TCP_PROBE_MAX            TCP_MS(TCP_MODEL_RTO_MAX_MS)

/*
 * Keepalive, as Linux's: a connection with SO_KEEPALIVE set and nothing
 * queued or in flight that has received nothing for TCP_KEEPIDLE seconds is
 * sent a probe, one old byte, and another each TCP_KEEPINTVL seconds while
 * none is answered; when TCP_KEEPCNT probes went unanswered the connection
 * is reset and closed with ETIMEDOUT. A socket's 0 is the default, the
 * value of /proc/sys/net/ipv4/tcp_keepalive_time, _intvl or _probes. The
 * bounds a socket's value must keep to are Linux's.
 */
#define TCP_KEEPIDLE_DEFAULT  7200
#define TCP_KEEPINTVL_DEFAULT 75
#define TCP_KEEPCNT_DEFAULT   9
#define TCP_KEEPIDLE_MAX      32767
#define TCP_KEEPINTVL_MAX     32767
#define TCP_KEEPCNT_MAX       127

/*
 * Path MTU black-hole detection, as Linux's `tcp_mtu_probing` (RFC 4821).
 * Mode 0, the default as on Linux, does neither, since a stall of a radio
 * link times out as a black hole does and would leave a flow on small
 * segments for TCP_PROBE_INTERVAL. Mode 1 starts it when a full-size segment
 * has timed out TCP_RETRIES1 times in a row: the segment size falls to
 * TCP_BASE_MSS, and halves at each further timeout, down to the floor of
 * TCP_MSS_DEFAULT on IPv4 and TCP_MSS_FLOOR6 on IPv6, less the timestamps. Once
 * started, a probe
 * of the size halfway to the largest the path may carry is sent from new
 * data; its acknowledgement raises the segment size to it, and its loss
 * lowers the top of the search. A search that has closed to within
 * TCP_MTU_PROBE_THRESH bytes starts again from the top after
 * TCP_PROBE_INTERVAL, as does one TCP_PROBE_INTERVAL after a timeout
 * lowered the size. Mode 2, or any mode above it, as Linux's
 * `tcp_mtup_init` reads it, starts every connection at TCP_BASE_MSS and
 * probes upward.
 */
#define TCP_MTU_PROBING_DEFAULT 0
#define TCP_RETRIES1            3
#define TCP_BASE_MSS            1024u
#define TCP_MSS_FLOOR6          1220u
#define TCP_MTU_PROBE_THRESH    8u
#define TCP_PROBE_INTERVAL      TCP_MS(600000)

/* Loss recovery (RFC 5681, RFC 6582). The third duplicate acknowledgement
 * in a row means a segment was lost and the ones after it arrived. After a
 * timeout the unacknowledged data is sent again from the oldest byte as
 * the congestion window grows; after duplicates the hole is sent again at
 * once and each partial acknowledgement names the next. */
#define TCP_DUP_ACKS     3
#define TCP_RECOVER_RTO  1
#define TCP_RECOVER_FAST 2
/* The runs of data in flight whose send time a connection keeps in the
 * control block itself (`sent_first`): a run is the bytes sent in one
 * tick and within TCP_SENT_RUN_US microseconds of its first. */
#define TCP_SENT_RUNS    16
#define TCP_SENT_RUN_US  1000u

/* Loss by time (RFC 8985, Linux's tcp_recovery.c). On a connection with
 * SACK a segment counts as lost once one sent after it was delivered and
 * the round trip and the reordering window have passed since its own
 * send. The window is nothing until the path was seen to reorder, when
 * the peer holds `reordering` segments past a hole or a recovery runs,
 * which is the rule of the three duplicates; after that it is a quarter
 * of the least round trip, times `reo_steps`, and the smoothed round trip
 * at most. `reordering` starts at TCP_REORDERING segments and grows to
 * the distance a late segment was seen to come, TCP_MAX_REORDERING at
 * most, as tcp_reordering and tcp_max_reordering. The least round trip
 * is that of the last TCP_MIN_RTT_WLEN, as tcp_min_rtt_wlen. A report
 * that the peer received data twice (D-SACK, RFC 2883) on a path seen to
 * reorder adds a step to the window, once a round trip, and the steps
 * last TCP_RACK_RECOVERY_THRESH recoveries that end with nothing taken
 * back. */
#define TCP_REORDERING           3u
#define TCP_MAX_REORDERING       300u
#define TCP_MIN_RTT_WLEN         TCP_MS(300000)
#define TCP_RACK_RECOVERY_THRESH 16u

/* TCP connection states (RFC 793). */
typedef enum {
    TCP_CLOSED = 0,
    TCP_LISTEN,
    TCP_SYN_SENT,
    TCP_SYN_RCVD,
    TCP_ESTABLISHED,
    TCP_FIN_WAIT_1,
    TCP_FIN_WAIT_2,
    TCP_CLOSE_WAIT,
    TCP_CLOSING,
    TCP_LAST_ACK,
    TCP_TIME_WAIT
} tcp_state_t;

struct socket; /* defined in socket/socket.h */

/* The values of `struct tcb`'s `port_held`. */
#define TCP_PORT_FIXED 1
#define TCP_PORT_AUTO  2

struct netns;

/** A stretch of sequence numbers, [start, end), that the peer reported
 * holding in a SACK option. */
struct tcp_range {
    uint32_t start;
    uint32_t end;
};

/* A run of the send history (`struct tcb`'s `sent_first`): the bytes before
 * `end` that the run before it does not hold, sent at the tick before
 * `tick`, ticks+1 as `retx_stamp` keeps it, never 0. */
struct tcp_sent_run {
    uint32_t end;
    uint32_t tick;
    uint32_t us; /* timer_now_us() at the run's first send */
};

/*
 * A connection's control block, or a listener's.
 *
 * What it says of the connection belongs to whoever has its socket, `sk`: the
 * call that took the socket, or the code of a segment or of the timer. The
 * members that place it in the tables, `next`, `prev`, `hash_next`, `hashed`,
 * `tw_listed`, `port_held`, `timer_node`, `timer_due`, `timed`, the `owed` and
 * the `batch` ones, are `tcp_table_lock`'s (tcp.c), and so is the change of
 * `in_use`. The addresses, the ports, `ns`, `ifindex` and `sk` are set before
 * the block enters the tables or under that lock, and a search reads them
 * there; so does the copy
 * for /proc/net/tcp with every other member it shows, each a word that may be
 * one segment older than the next.
 */
struct tcb {
    /* The list of control blocks, those in the TIME_WAIT run last
     * (`tw_listed`); `hash_next` chains a connection's bucket of the table
     * `tcp_find` reads. */
    struct tcb *next, *prev;
    struct tcb *hash_next;
    uint8_t hashed;
    /* 1 for a detached block in TIME_WAIT, which sits in the run at the
     * list's end that is in the order its TIME_WAIT ends. */
    uint8_t tw_listed;
    /* How the block counts in the table of ephemeral ports in use: 0 not at
     * all, its port being outside the range, TCP_PORT_FIXED for a listener,
     * a passive connection or one from a port the socket bound, which no
     * other connection may share, or TCP_PORT_AUTO for one whose port
     * `tcp_connect` chose, which a connection to another peer may share. */
    uint8_t port_held;
    /* 1 until `tcb_free` takes the block out of the tables. Whoever found the
     * block there and then takes its socket reads it again. */
    volatile int in_use;
    /* Who keeps the record (`tcb_hold`): one for the tables until `tcb_free`,
     * and one for each search that found the block and is not done with it. */
    unsigned int holds;
    tcp_state_t state;

    /* 1 when a listener made this block for a SYN it received: no descriptor
     * owns its socket until `accept` gives it one. An active open reaches
     * SYN_RCVD too, through a simultaneous open, and there the socket is the
     * caller's already: its completion wakes the `connect` and goes on no
     * listener's queue, and a reset leaves the socket's reference alone,
     * since the descriptor still has it. */
    int passive;
    /* The listener's socket, whose record the block holds, until a passive
     * handshake completes; NULL otherwise. */
    struct socket *listener;
    /* 1 when `tcp_connect` gave the socket an ephemeral port, which a
     * shutdown in SYN_SENT gives back (`tcp_shutdown`), and so does a
     * handshake that failed (`tcp_unconnect`). */
    uint8_t port_auto;
    /* 1 for a block whose active open ended, CLOSED, before a connection:
     * refused, timed out or unreachable. Its socket may connect again. */
    uint8_t open_failed;

    uint16_t family; /* socket family, including mapped IPv4 on AF_INET6 */
    /* The network namespace of its socket, NULL for the first: it sends in
     * that namespace and takes segments only from it (`ip_ns`). */
    const struct netns *ns;
    /* Its socket's mark when it connected or listened, or its listener's
     * when it was accepted, which each segment it sends carries
     * (`ip_mark`). */
    uint32_t mark;
    net_addr_t local_ip;
    uint16_t local_port;
    net_addr_t remote_ip;
    uint16_t remote_port;
    /* The card its segments leave by, its socket's SO_BINDTODEVICE index
     * when it connected or its listener's when it was accepted, or 0 for
     * the card the route chooses. */
    int ifindex;

    /* Send sequence space. */
    uint32_t iss;
    uint32_t snd_una; /* oldest unacknowledged sequence number  */
    uint32_t snd_nxt; /* next sequence number to send           */
    /* The number after the last urgent byte sent or queued, Linux's snd_up.
     * It equals `snd_una` when nothing urgent is unacknowledged, and moves
     * with it then; otherwise the connection is in urgent mode, and each
     * segment that starts before it says so (`tcp_put_urgent`). */
    uint32_t snd_up;
    uint32_t snd_wnd; /* remote's receive window, in bytes      */
    /* The largest window the remote has offered, as Linux's max_window. */
    uint32_t snd_wnd_max;
    /* The bytes the remote has acknowledged, as Linux's bytes_acked: the
     * data, the FIN, and the SYN of an active open but not of a passive
     * one. It stops at 0xFFFFFFFF, above every window, where Linux's
     * counter has 64 bits; the lesser of it and `snd_wnd_max` bounds an
     * old acknowledgement (`tcp_ack_ok`). */
    uint32_t snd_acked;
    uint16_t snd_mss; /* largest segment the remote takes       */
    /* Window scaling (RFC 7323): the shifts of the remote's window field and
     * of this side's, 0 when either SYN lacked the option, and whether this
     * side's SYN carries it. */
    uint8_t snd_wscale;
    uint8_t rcv_wscale;
    uint8_t ws_offer;
    /* Selective acknowledgement (RFC 2018), on the receiving side only:
     * whether this side's SYN offers it, whether both SYNs had it, and the
     * starts of the last segments kept past a hole, the newest first, whose
     * ranges an acknowledgement names first, in that order. */
    uint8_t sack_offer;
    uint8_t sack_ok;
    /* Timestamps (RFC 7323): whether this side's SYN offers them, and whether
     * both SYNs had them, after which every segment has. This side's are the
     * milliseconds since the boot plus `ts_offset` (`tcp_ts_now`), `ts_syn`
     * no later than that of its first SYN and `ts_syn_last` that of its last.
     * `ts_recent` is the peer's to echo, which a segment's own is judged by
     * (`tcp_ts_old`), and `ts_recent_at` the tick it was taken at, whole. */
    uint8_t ts_offer;
    uint8_t ts_ok;
    uint32_t ts_offset;
    uint32_t ts_syn;
    uint32_t ts_syn_last;
    uint32_t ts_recent;
    uint64_t ts_recent_at;
    uint8_t sack_recent_count;
    uint32_t sack_recent[TCP_SACK_BLOCKS];
    /* While `dsack` is 1, the sequence numbers [dsack_start, dsack_end)
     * that came a second time, which the next acknowledgement reports in
     * the first block of its SACK option and then forgets (RFC 2883). */
    uint8_t dsack;
    uint32_t dsack_start;
    uint32_t dsack_end;
    /* Selective acknowledgement on the sending side (RFC 2018, RFC 6675):
     * the `sack_count` ranges above `snd_una` the peer's SACK options said
     * it holds, in order, apart and inside [snd_una, snd_nxt], which a loss
     * recovery sends around (`tcp_sack_send`), in `sack_first` or, past
     * TCP_SACK_SCORE of them, in the heap array `sack_more`, which is freed
     * with the last range (`tcp_sack`); `sack_recovery` is 1 while
     * the recovery under way is one of them. A timeout forgets the ranges,
     * since the peer may drop what it reported (RFC 2018, section 8). */
    uint32_t sack_count;
    uint32_t sack_cap; /* the ranges `sack_more` has room for */
    uint8_t sack_recovery;
    struct tcp_range sack_first[TCP_SACK_SCORE];
    struct tcp_range *sack_more;

    /* Receive sequence space. */
    uint32_t irs;
    uint32_t rcv_nxt; /* next expected sequence number          */
    uint32_t rcv_wnd; /* the window last offered, in bytes      */
    /* The right edge of the windows offered, the farthest sequence number
     * a segment sent has offered, which data may not start at or past, as
     * Linux's rcv_wup + rcv_wnd; valid once `rcv_adv_set`. */
    uint32_t rcv_adv;
    uint8_t rcv_adv_set;
    /* rcv_nxt as the last segment sent with an ACK had it, as Linux's
     * rcv_wup: a segment that ends before it is old (`tcp_seq_ok`). */
    uint32_t rcv_wup;

    /* Data that arrived past a hole, kept in the receive ring past
     * `recv_tail`, where it belongs, and not yet readable: the ranges
     * [ooo_start, ooo_end) of sequence numbers, in order and apart. */
    uint8_t ooo_count;
    uint32_t ooo_start[TCP_OOO_RANGES];
    uint32_t ooo_end[TCP_OOO_RANGES];

    /*
     * The send ring and the receive ring, each a buffer of blocks (tcpbuf.h). A
     * listener has neither open, and a block in TIME_WAIT closes both once no
     * program can read from it (`tcp_time_wait_trim`). Each head and tail
     * counts bytes and wraps at 2^32, so the bytes in a ring are its tail less
     * its head in unsigned arithmetic. `send_ack` is the count of the oldest
     * byte not yet acknowledged. The sizes they may take are the socket's
     * `sndbuf` and `rcvbuf`, which grow with the connection.
     */
    struct tcp_buf send, recv;
    uint32_t send_head, send_tail; /* head = next to send, tail = next to fill */
    uint32_t recv_head, recv_tail; /* head = next to read, tail = next to fill */
    /* A segment of the path, and the memory Linux takes for one, by which the
     * send buffer is sized (`tcp_buffers_begin`). */
    uint32_t seg_size, seg_mem;
    /* The tick at which a send that was refused memory asks again, and until
     * then the send buffer's room is what its blocks hold; 0 = none. */
    uint32_t mem_due;
    /* 1 when the peer is on this machine, over the loopback. */
    uint8_t loop;
    /* The growth of the receive buffer, as Linux's rcvq_space: the bytes read
     * in the last round trip measured, and where the reader was, and when, as
     * this one began. */
    uint32_t rcvq_space, rcvq_at, rcvq_us;
    /* The peer's round trip as its data shows it, Linux's rcv_rtt_est: eight
     * times the least microseconds a window took to come, 0 before the first,
     * and, once `rcv_rtt_on`, the number at which the window under way ends
     * and the time it began. */
    uint32_t rcv_rtt_us, rcv_rtt_seq, rcv_rtt_at;
    uint8_t rcv_rtt_on;
    /*
     * The receive buffers of the bytes in the receive ring, as Linux's
     * receive queue holds them in its sk_buffs, which a stream receive
     * copies whole or not at all: the end of each, a count like
     * `recv_tail`, the oldest at `recv_seg_first` of a circle of entries,
     * the TCP_RECV_SEGS of `recv_seg_end` or, once more are queued, the
     * `recv_seg_cap` of `recv_seg_heap`, which doubles as needed and is
     * given back when every buffer has been read. Each in-order segment the
     * ring takes is a buffer, and so are the bytes past a hole that its
     * filling makes readable at once. Only when the table would take more
     * bytes than the ring may, or TCP_RECV_SEG_BYTES, or the heap has no room,
     * does a new buffer join
     * the last, as Linux's tcp_prune_queue has tcp_collapse join the queue's
     * buffers once their overhead passes the receive buffer. Linux also
     * joins an in-order segment to the queue's tail whenever
     * tcp_try_coalesce can (net/ipv4/tcp_input.c:4930-4963, 5208-5216),
     * which depends on how the sk_buffs are laid out and shared, so it may
     * keep fewer bounds than these. An end at or before `recv_head` has been
     * read, and is dropped when next looked at.
     */
    uint32_t recv_seg_first, recv_seg_count;
    uint32_t recv_seg_cap;   /* entries of `recv_seg_heap`; 0 while unused */
    uint32_t *recv_seg_heap; /* the table on the heap, or NULL */
    uint32_t recv_seg_end[TCP_RECV_SEGS];

    /* The peer's urgent byte, one at most, the last its urgent pointers
     * named: `urg_state`, a TCP_URG_ state, where the byte stands in the
     * receive ring, a count like `recv_tail` and past it until its data
     * comes, and, once it has come, its value. The byte stays in the ring
     * among the others, and a read passes over it there (`stream_readv`).
     * Linux's urg_seq and urg_data. */
    uint8_t urg_state;
    uint8_t urg_byte;
    uint32_t urg_at;

    int fin_received; /* the peer's FIN was taken: a read sees the end */
    int fin_pending;  /* a close or shutdown asked for a FIN after the data */

    uint32_t so_error; /* pending SO_ERROR (positive errno); 0 = none */
    /* Why the last send since an acknowledgement found no route, ENETUNREACH
     * for a source address the machine no longer has (positive errno), which
     * a give-up reports in place of ETIMEDOUT; 0 = none. */
    uint32_t soft_error;

    /* Retransmission and congestion control (RFC 6298 / RFC 5681). */
    uint32_t rto;        /* current retransmit timeout (ticks)     */
    uint32_t rto_due;    /* tick the retransmit is due, never 0; 0 = off */
    uint32_t srtt;       /* smoothed RTT x 8 (fixed point)         */
    uint32_t rttvar;     /* RTT variance x 4 (fixed point)         */
    uint32_t rtt_start;  /* ticks+1 at RTT sample start; 0 = none  */
    uint8_t rto_backoff; /* consecutive timeouts; retransmit count */
    uint32_t cwnd;       /* congestion window (bytes)              */
    uint32_t ssthresh;   /* slow-start threshold (bytes)           */
    /* Whether the congestion window is what holds the sender back, as
     * Linux's is_cwnd_limited, max_packets_out and cwnd_usage_seq
     * (`tcp_cwnd_validate`): `cwnd_limited` is 1 when the last output of
     * this round filled the window, `flight_max` is the most bytes that
     * were in flight in the round, and the round lasts until `snd_una`
     * reaches `cwnd_usage_seq`. The window grows only while it is used
     * (`tcp_ack_grow`). */
    uint32_t flight_max;
    uint32_t cwnd_usage_seq;
    uint8_t cwnd_limited;
    /* The end of slow start before a loss (TCP_HYSTART_LOW_WINDOW above),
     * as Linux's struct bictcp keeps it: `hs_min_us` is the least round
     * trip of the connection since its last timeout, 0 for none,
     * `hs_curr_us` the least of the round, which lasts until `hs_end` is
     * acknowledged once `hs_on`, `hs_round_us` the time of the round's
     * first acknowledgement and `hs_last_us` of the last one of its train,
     * `hs_samples` the round trips of the round counted so far, and
     * `hs_found` 1 once a slow start was ended so. */
    uint32_t hs_min_us;
    uint32_t hs_curr_us;
    uint32_t hs_end;
    uint32_t hs_round_us;
    uint32_t hs_last_us;
    uint8_t hs_samples;
    uint8_t hs_on;
    uint8_t hs_found;
    uint32_t send_ack; /* send ring position of acknowledged data */
    /* The tick TIME_WAIT ends at, the limit of a detached FIN_WAIT_2, or
     * the limit of any other detached block, which each acknowledgement of
     * new data moves TCP_ORPHAN_TICKS ahead. */
    uint32_t timewait_until;
    uint32_t zwp_due; /* tick the zero-window probe is due; 0 = off */
    /* Zero-window probing with nothing in flight, as Linux's
     * icsk_probes_out, icsk_backoff and icsk_probes_tstamp: the probes sent
     * since an acknowledgement was last taken, the doublings of the
     * interval since the window last opened, at most `tcp_retries2`, and
     * ticks+1 at the first probe since then; 0 = none. */
    uint8_t zwp_probes;
    uint8_t zwp_backoff;
    uint32_t zwp_stamp;
    uint32_t tx_refused;    /* transmits the driver refused, a count */
    uint32_t refused_since; /* ticks+1 at the first refusal still unresolved; 0 = none */
    /* ticks+1 at what the give-up of the timeouts in a row counts from, as
     * Linux's retrans_stamp: in a synchronized state the first
     * retransmission of data since the last recovery ended, kept through
     * the recovery (`tcp_resend`), the send of the oldest data in flight
     * (`sent_first`) at a closed window's first probe, as Linux's
     * tcp_retransmit_timer takes the head segment's stamp, or the first
     * timeout when it sends no data; in the handshake the send; 0 = none
     * (`tcp_rto_expire`). */
    uint32_t retx_stamp;
    /* The send tick of the data in flight, as Linux stamps each segment it
     * sends: `sent_runs` runs (`struct tcp_sent_run`), the oldest first,
     * held in `sent_first` and, once its TCP_SENT_RUNS are not enough, in
     * `sent_more`, a heap array of `sent_cap` runs that doubles when it
     * would fill and is freed when the history empties. An acknowledgement
     * drops the runs it covers. New data takes a run only when one stays
     * free after it for the FIN, and waits in the send ring while the heap
     * refuses a larger array, so that each byte keeps its own send's tick
     * (`tcp_sent_room`). The FIN counts as a byte. `tcp_rto_expire` reads
     * it for a closed window's first probe, and the loss by time reads
     * each run's microseconds (`tcp_rack_detect`). */
    uint32_t sent_runs;
    uint32_t sent_cap;
    struct tcp_sent_run *sent_more;
    struct tcp_sent_run sent_first[TCP_SENT_RUNS];
    /* ticks+1 at the last acknowledgement sent to answer a segment this
     * side could not accept, as Linux's last_oow_ack_time; 0 = none
     * (`tcp_oow_limited`). */
    uint32_t oow_stamp;
    /* The tick of the last acknowledgement received inside [snd_una,
     * snd_nxt] on a segment `tcp_rx_check` let on, as Linux's rcv_tstamp,
     * which a closed window over data in flight is given up by
     * (`tcp_rx_answers`). */
    uint32_t rcv_stamp;

    /* Keepalive. `ka_armed` is set once the timer has seen SO_KEEPALIVE on
     * the socket, and `ka_since` is the tick of that arming, of the last
     * `rcv_stamp` or of the last in-order data taken, whichever is
     * latest, as Linux's keepalive counts from rcv_tstamp and lrcvtime;
     * `ka_probes` counts the probes sent since an acknowledgement last
     * answered them, as icsk_probes_out, the last sent at the tick
     * `ka_probe_at`. */
    uint8_t ka_armed;
    uint8_t ka_probes;
    uint32_t ka_since;
    uint32_t ka_probe_at;

    /* Black-hole detection and probing (TCP_MTU_PROBING_DEFAULT). `mss_max`
     * is the largest segment the peer and the path allow, which `snd_mss`
     * returns to; `mss_hi` the top of the search; `mtup_on` whether the
     * search has started. A probe of `probe_size` bytes at `probe_seq` is in
     * flight while `probe_size` is not 0, and the next may go at the tick
     * `probe_after`. */
    uint8_t mtup_on;
    uint16_t mss_max;
    uint16_t mss_hi;
    uint16_t probe_size;
    uint32_t probe_seq;
    uint32_t probe_after;

    /* The round-trip samples timed to the microsecond, for `ss -i`: the
     * timer above runs on ticks, and a round trip on a LAN is under one. */
    uint32_t rtt_start_us; /* timer_now_us() at the sample's start */
    uint32_t srtt_us;      /* smoothed RTT x 8, microseconds */
    uint32_t rttvar_us;    /* RTT variance x 4, microseconds */

    /* Loss recovery. `recover` is the end of the data sent when the loss
     * was found, and the recovery lasts until an acknowledgement reaches
     * it; after a timeout `retx_nxt` walks the unacknowledged data again.
     * `rtt_seq` is the end of the segment the round-trip sample was started
     * on: the sample ends at the acknowledgement that covers it. */
    uint8_t recovering;   /* 0, TCP_RECOVER_RTO or TCP_RECOVER_FAST  */
    uint8_t dup_acks;     /* duplicate acknowledgements in a row     */
    uint8_t fast_pending; /* the first fast resend is owed           */
    uint32_t recover;     /* sequence number that ends the recovery  */
    uint32_t retx_nxt;    /* next sequence number to send again      */
    uint32_t rtt_seq;     /* the sample ends at an ACK covering this */
    uint32_t retransmits; /* segments sent again, for the report     */

    /* Loss by time (TCP_REORDERING above), as Linux's tp->rack. `rack_us`
     * and `rack_end` are the send time and the end of the data delivered
     * that was sent last, valid while `rack_on`, and `rack_rtt_us` the
     * round trip of the data delivered last; `rack_advanced` is 1 from a
     * delivery until the losses are judged by it. `min_rtt_us` is the least
     * round trip since the tick `min_rtt_at`, 0 for none. `reordering` is
     * in segments and `reord_seen` counts the late segments seen, as
     * tcpi_reordering and tcpi_reord_seen. `reo_due` is the tick at which
     * the data that waits out the reordering window is judged again, 0
     * for none. In a SACK recovery the bytes below `lost_high` that the
     * peer does not hold are lost, and go again (`tcp_sack_send`).
     * `sack_stale` is 1 while the ranges kept are not all the peer
     * reported, after a timeout or past TCP_SACK_SCORE of them, until
     * `snd_una` reaches `sack_stale_end`: a range reported again then says
     * nothing of the order its data came in. `retx_ts` is this side's
     * timestamp at the first retransmission of the recovery, valid while
     * `retx_ts_on`, which an echo older than it tells an original's
     * acknowledgement by. */
    uint32_t rack_us;
    uint32_t rack_end;
    uint32_t rack_rtt_us;
    uint32_t ack_us; /* the microsecond clock as the last acknowledgement came */
    uint32_t min_rtt_us;
    uint32_t min_rtt_at;
    uint32_t reord_seen;
    uint32_t reo_due;
    uint32_t lost_high;
    uint32_t sack_stale_end;
    uint32_t retx_ts;
    uint16_t reordering;
    uint8_t rack_on;
    uint8_t rack_advanced;
    uint8_t reo_steps;
    uint8_t sack_stale;
    uint8_t retx_ts_on;

    /* The undo of a cut of the window that proves needless, as Linux's
     * undo_marker, undo_retrans, prior_cwnd and prior_ssthresh. While
     * `undo_on`, the windows as they were before the recovery are in
     * `undo_cwnd` and `undo_ssthresh`, `undo_marker` is `snd_una` as the
     * recovery began, and `undo_retrans` counts the segments sent again
     * since that the peer has not reported as received twice, -1 before
     * the first. The cut is taken back when all were, or when an
     * acknowledgement in the recovery answers a first send, which
     * `ack_original` says of the one being taken (`tcp_undo_ack`).
     * `dsack_dups` counts the segments reported twice, as tcpi_dsack_dups.
     * `dsack_seen` is 1 from such a report on a path seen to reorder until
     * the reordering window takes its step; `reo_persist` is the
     * recoveries the steps still last, and no report counts for a step
     * until `snd_una` has passed `reo_adjust_end`, a round trip after the
     * last (`reo_adjust_on`). */
    uint32_t undo_marker;
    uint32_t undo_cwnd;
    uint32_t undo_ssthresh;
    int32_t undo_retrans;
    uint32_t dsack_dups;
    uint32_t reo_adjust_end;
    uint8_t undo_on;
    uint8_t ack_original;
    uint8_t dsack_seen;
    uint8_t reo_persist;
    uint8_t reo_adjust_on;

    /* Outstanding control segment to retransmit (SYN/SYN-ACK/FIN). */
    uint8_t retx_flags; /* 0 = none, else the control flags       */
    uint8_t ack_owed;   /* a bare acknowledgement the driver refused */
    uint32_t retx_seq;  /* sequence number the control occupies   */

    /*
     * The delayed acknowledgement (`tcp_delack_hold`). `rcv_acked` is the
     * acknowledgement number of the last segment IP took, which counts what is
     * unacknowledged, and `rcv_offered` the window in bytes that segment
     * offered, which quick acknowledgements are granted from; `rcv_wup` moves
     * when a segment is built, whether or not it goes. `rcv_mss` is the payload
     * Linux's icsk_ack.rcv_mss takes for a full segment, 536 until data comes,
     * and `rcv_last_seg` its last_seg_size, the length of the last shorter
     * segment that may become it. `ack_quick` counts the acknowledgements still
     * to go at once, Linux's icsk_ack.quick, and `ack_sched` is 1 from data or
     * a FIN received until an acknowledgement goes, Linux's ICSK_ACK_SCHED,
     * which spends one. `delack_due` is the tick at which a held
     * acknowledgement goes out, 0 when none is held. `ack_pushed` counts, up to
     * 2, the segments since the last acknowledgement that ended a write of the
     * peer's, Linux's ICSK_ACK_PUSHED and ICSK_ACK_PUSHED2; `pingpong` is 1
     * while this side answers what it receives, Linux's pingpong mode, and
     * `rcv_data_at` the tick of the last data received, Linux's lrcvtime, valid
     * once `rcv_data_seen`.
     */
    uint32_t rcv_acked;
    uint32_t rcv_offered;
    uint32_t rcv_mss;
    uint32_t rcv_last_seg;
    uint32_t delack_due;
    uint32_t rcv_data_at;
    uint8_t rcv_data_seen;
    uint8_t ack_pushed;
    uint8_t ack_quick;
    uint8_t ack_sched;
    uint8_t pingpong;
    /* 1 while an acknowledgement waits for the end of a batch of frames
     * (`tcp_batch_begin`), on the list `batch_next` links. */
    uint8_t batch_owed;
    struct tcb *batch_next;
    /*
     * 1 from a simultaneous open's ACK of snd_una until an acknowledgement
     * of the SYN: the SYN, at snd_una, holds the send ring's slot before
     * the data, so that ring position send_ack is sequence number snd_una,
     * and `tcp_resend` sends the SYN-ACK for it.
     */
    uint8_t syn_unacked;

    /* Nagle's algorithm and TCP_CORK (`tcp_nagle_holds`): `snd_sml` is the
     * end of the last segment sent shorter than a full one, as Linux's
     * snd_sml; `cork_due` the tick at which data a cork holds with nothing
     * in flight goes anyway, 0 for none; `push_once` is 1 while one output
     * goes past both, for TCP_NODELAY's flush and the cork's limit. */
    uint32_t snd_sml;
    uint32_t cork_due;
    uint8_t push_once;

    /* What TCP_INFO reports beside the fields above, as Linux's tcp_sock
     * counts it (`tcp_info_get`): the segments sent and taken, those of
     * them with data, the data bytes sent, those sent again, and those
     * taken in order, the timeouts, and the tick the last data went at. */
    uint32_t segs_out;
    uint32_t segs_in;
    uint32_t data_segs_out;
    uint32_t data_segs_in;
    uint64_t bytes_sent;
    uint64_t bytes_retrans;
    uint64_t bytes_received;
    uint16_t total_rto;
    uint32_t data_sent_at;

    /* The timer looks at the block at the tick `timer_due` while `timed`,
     * its place among those that wait `timer_node`: no later than the first
     * of the deadlines above (`tcp_by`). While `owed`, the block is among
     * those whose bytes the next ticks send, which `owed_next` and
     * `owed_prev` link (`tcp_owe`). */
    struct rb_node timer_node;
    uint32_t timer_due;
    uint8_t timed;
    uint8_t owed;
    struct tcb *owed_next, *owed_prev;

    struct socket *sock; /* owning socket (NULL once detached)     */
    /* The socket the block was made for, attached or not, whose record it
     * holds (`socket_hold`) until its own goes. */
    struct socket *sk;
    /* What the timer, the end of a batch and a router's report left to the
     * call that has the socket (`tcp_put_off`): `late_work`, bits of the work,
     * and `late_mtu`, the least MTU reported, both under the socket's
     * spinlock. While a bit is set `late` is in the socket's queue and the
     * block has a hold for it. */
    struct sock_late late;
    unsigned int late_work;
    uint16_t late_mtu;

    /*
     * The owner and the socket's inode number, copied from the socket:
     * `sock` is NULL once the descriptor is closed, and a block in a closing
     * state would otherwise report owner 0, root, for what an ordinary
     * account opened, and lose the cookie that a diagnostic request names it
     * by.
     */
    uint32_t uid;
    uint32_t inode;
};

/* `tcp_mark_from`'s answer for no mark, past every count of queued bytes. */
#define TCP_NO_MARK 0xFFFFFFFFu

/** The bytes from the count `at` in the receive ring of `tcb`, its `recv_head`
 * or one past it, to the peer's urgent byte, whose place in the stream is the
 * mark: 0 when `at` is at the mark, TCP_NO_MARK when no urgent byte is there or
 * further on. The caller has the socket. */
static __inline__ uint32_t tcp_mark_from(const struct tcb *tcb, uint32_t at)
{
    uint32_t ahead = tcb->urg_at - at;

    return tcb->urg_state != TCP_URG_NONE && (int32_t)ahead >= 0 ? ahead : TCP_NO_MARK;
}

/*
 * The /proc/sys/net/ipv4 settings: tcp_keepalive_time and
 * tcp_keepalive_intvl in seconds, of either sign, a time of 0 or less
 * being due at once, as on Linux; tcp_keepalive_probes, tcp_retries2,
 * tcp_mtu_probing and tcp_abort_on_overflow, 0 unless written, which has a last
 * ACK at a full accept queue answered with a reset, from 0 to 255; each read by
 * each connection when it needs it, so that a write applies to the connections
 * open as well as to new ones.
 */
extern int tcp_keepalive_time;
extern int tcp_keepalive_intvl;
extern int tcp_keepalive_probes;
extern int tcp_retries2;
extern int tcp_mtu_probing;
extern int tcp_abort_on_overflow;
/* net/ipv4/tcp_timestamps, from 0 to 255: 0 has a connection opened after the
 * write neither offer timestamps nor take the peer's offer, 1, the default,
 * adds an offset of the two addresses to them, so that they do not tell how
 * long the machine has run, and any other adds none. */
extern int tcp_timestamps;
/* 1 to hold acknowledgements as Linux does (`tcp_delack_hold`) and to
 * announce a reopened window by Linux's rule (`tcp_window_update`), 0 to
 * acknowledge every segment at once; 1 to acknowledge a batch of frames
 * once at its end (`tcp_batch_end`), 0 to acknowledge each as `tcp_delack`
 * says. Both are 1 in the kernel; the host tests that count every
 * segment's acknowledgement set them to 0. */
extern int tcp_delack;
extern int tcp_ack_batch;

/**
 * Begin a batch of frames received together, such as what a vhost-net
 * transmit pass gives the stack, as Linux's GRO hands TCP one segment for
 * a NAPI poll's worth. Batches nest; until the outermost `tcp_batch_end`,
 * the acknowledgement of in-order data waits, up to TCP_BATCH_ACK_MAX
 * bytes a connection. The depth and the list of blocks owed are global, under
 * the table's lock, so a batch is one receive pass, which does not sleep; a
 * frame that is delivered meanwhile, on any processor, joins the batch, which
 * acknowledges it at its end or at the deadline its first segment set.
 */
void tcp_batch_begin(void);

/**
 * End a batch. At the outermost, each connection that held an
 * acknowledgement for the batch sends it, or keeps holding it as
 * `tcp_delack` would for the data received; one whose socket a call has
 * leaves that to the call. Enters a bracket itself (`net_enter`).
 */
void tcp_batch_end(void);

/** Empty the list of control blocks, and have the next `tcp_listen` or
 * `tcp_connect` draw a new key for the initial sequence numbers. Called
 * once, at boot, from `init_network`. */
void tcp_init(void);

/**
 * Take a router's report that a segment sent from `local_ip`:`local_port` to
 * `remote_ip`:`remote_port` at sequence `seq` did not fit a link of `mtu`
 * bytes (RFC 1191): the connection's segments shrink to the MTU less 40
 * bytes of headers, but not below TCP_MSS_DEFAULT, and what is
 * unacknowledged is sent again from the oldest byte, as after a timeout. The
 * largest size black-hole probing may return to falls with it, even when the
 * segments are already smaller. A report for no connection or one still in
 * its handshake, or whose sequence is not in flight, changes nothing. A call
 * that has the socket takes the report when it lets the socket go, as Linux's
 * tcp_v4_mtu_reduced. Called with interrupts off, from ICMP's receive path.
 */
void tcp_path_mtu(uint32_t local_ip, uint32_t remote_ip, uint16_t local_port, uint16_t remote_port,
                  uint32_t seq, uint16_t mtu);

/**
 * Whether the sequence number `seq` was sent and is unacknowledged on a
 * connection from `local_ip`:`local_port` to `remote_ip`:`remote_port`,
 * established or later: the check an ICMP report quoting a TCP segment must
 * pass before it may change anything, the shared path MTU among it, since
 * any host can forge one (RFC 5927, 4.1). Called with interrupts off.
 */
int tcp_in_flight(net_addr_t local_ip, uint16_t local_port, net_addr_t remote_ip,
                  uint16_t remote_port, uint32_t seq);

/**
 * Take an ICMP or ICMPv6 error, other than a report that a datagram was too
 * big, about a segment sent from `local_ip`:`local_port` to
 * `remote_ip`:`remote_port` at sequence `seq`; `error` is its errno, such as
 * EHOSTUNREACH for a host unreachable. As Linux's tcp_v4_err and tcp_v6_err
 * take one, an error whose sequence is not from `snd_una` to `snd_nxt` is
 * ignored, since any host can forge one; a connection this side opens, still
 * in SYN_SENT or SYN_RCVD, ends with `error`, counted in AttemptFails, so that
 * connect fails at once instead of sending its SYN again until the limit; and
 * an established connection keeps going and only records `error` as the one
 * a later timeout reports, and so does one in its handshake while a call has
 * its socket. A passive open in SYN_RCVD is left alone. Called with interrupts
 * off, from ICMP's receive path.
 */
void tcp_icmp_error(net_addr_t local_ip, uint16_t local_port, net_addr_t remote_ip,
                    uint16_t remote_port, uint32_t seq, uint32_t error);

/*
 * Of the functions below, one that takes a `struct socket` is for a caller that
 * has it: a call, by `socket_lock`, or, for `tcp_close` and
 * `tcp_forget_queued`, the code of a segment or of a timer. What sends enters a
 * bracket itself (`net_enter`).
 */

/** Set or clear SO_KEEPALIVE on `sock`; setting it where it was clear starts
 * the idle time of its connection anew. */
void tcp_keepalive_set(struct socket *sock, int on);

/** Have a new keepalive value of `sock`, which it keeps already, apply to its
 * connection at the next tick. */
void tcp_keepalive_changed(struct socket *sock);

/** A control block from the heap, zeroed but for the starting values of a
 * connection, with no rings and in no table; NULL when the heap has no
 * room. */
struct tcb *tcb_alloc(void);

/** Take `tcb` out of every table, free its rings and let go of it, which
 * frees the record once nobody else holds it; NULL is ignored. The caller has
 * detached the block's socket, since this does not clear `sock->tcb`. */
void tcb_free(struct tcb *tcb);

/**
 * Take the segment of `len` bytes at `data`, header included, sent from
 * `src_ip` to `dst_ip`: check it, find its connection or else its listener, and
 * step that block's state machine (RFC 9293). A malformed segment is dropped,
 * and one that matches no block is answered with a reset unless it is a reset.
 * A segment for a socket that a call has is left to that call, or dropped and
 * counted in TCPBacklogDrop when too much is left already. Counts in `net_mib`.
 * Called with interrupts off, from `ip_rx`: in a card's interrupt, the timer's
 * poll of a card, or a delivery from the loopback backlog.
 */
void tcp_rx(uint32_t src_ip, uint32_t dst_ip, const uint8_t *data, uint16_t len);

/**
 * Bind the stream socket `sock`, which has no port, to the address `ip` and
 * the port `port`, or with 0 to a port of the ephemeral range,
 * `net_port_range`, that no control block and no stream socket has, which
 * Linux gives at the bind; the search for one starts at a place no host off the
 * machine can predict and tries the ports an odd offset from the range's low
 * end first, as Linux's inet_csk_find_open_port does, leaving the others to
 * `connect`. The port is counted as bound, so that every later choice of an
 * ephemeral port passes over it, until `tcp_port_unhold`. Returns 0, or
 * -EADDRINUSE when no port is free, a listener has the port at an address that
 * meets this one, or a bound stream of the other family does
 * (`socket_stream_conflict`), and then `sock` is as it was.
 */
int tcp_bind(struct socket *sock, net_addr_t ip, uint16_t port);

/** Take back the count of `port` that `tcp_bind` made; nothing for 0. */
void tcp_port_unhold(uint16_t port);

/**
 * Make `sock` a listener on `port`, at the address it bound or any, or on
 * the next ephemeral port when `port` is 0, and set `sock->local_port` to
 * the port. Returns 0, -EADDRINUSE when a listener has the port at an
 * address that meets this one or no ephemeral port is free, or
 * `call_refused_as` of -ENOBUFS with no memory for a control block.
 */
int tcp_listen(struct socket *sock, uint16_t port);

/**
 * Begin an active open of `sock` to `dst_ip`:`dst_port`, from the address it
 * bound, or else the one `ip_source` chooses, and from its port, or else the
 * next ephemeral one: send the SYN and enter SYN_SENT. Does not wait; the
 * handshake completes in `tcp_rx`, which wakes the socket.
 *
 * Returns 0 when the open has started, -EINVAL from an address in 127/8 to
 * one that is not this machine's, -ENETUNREACH for an IPv4 group, which no
 * connection reaches, as on Linux, -EADDRINUSE when the socket's port already
 * has a connection to that peer, -EADDRNOTAVAIL when no ephemeral port is
 * free, or `call_refused_as` of -ENOBUFS with no memory for a control block or
 * its receive ring, in which case nothing was sent and `sock` is as it was.
 */
int tcp_connect(struct socket *sock, net_addr_t dst_ip, uint16_t dst_port);

/* `tcp_send`'s answer for a connection still in its handshake, SYN_SENT or
 * SYN_RCVD, which can send once it is established. */
#define TCP_SEND_CONNECTING (-2)

/* What a send makes of its last byte (`tcp_send`): nothing; the urgent one,
 * for the end of a message sent with MSG_OOB; or the urgent one only when the
 * send queues less than it was given, for an earlier part of such a message,
 * whose end is then where the send stopped, as Linux's tcp_push marks what a
 * send has queued when it must wait or return. */
#define TCP_SEND_PLAIN        0
#define TCP_SEND_URGENT       1
#define TCP_SEND_URGENT_SHORT 2

/**
 * Queue up to `len` bytes of the user buffer `buf` on the send ring of `sock`'s
 * connection, and send what the windows allow; the bytes stay in the ring until
 * they are acknowledged. `urgent`, a TCP_SEND_ value, says whether the last
 * byte queued is the urgent one, which the segments then point at
 * (`tcp_put_urgent`) and Nagle's algorithm and a cork do not hold. Returns the
 * bytes queued, fewer when the ring has less room or a page of `buf` cannot be
 * read, 0 when the ring is full, TCP_SEND_CONNECTING for a connection in
 * SYN_SENT or SYN_RCVD, -EFAULT when no byte of `buf` can be read, or -1 for a
 * socket with no connection, a negative `len`, or a connection in another state
 * than ESTABLISHED or CLOSE_WAIT or whose sending half is shut. The caller may
 * sleep.
 */
int tcp_send(struct socket *sock, const uint8_t __user *buf, int len, int urgent);

/**
 * Detach `sock` from its connection and begin closing it. A connection
 * from ESTABLISHED to LAST_ACK with received data its reader never read is
 * ended with a reset and freed, counted in TCPAbortOnClose. Otherwise, in
 * ESTABLISHED or CLOSE_WAIT the queued data goes out and a FIN after it; in
 * FIN_WAIT_2 the wait for the peer's FIN is limited to TCP_FIN_WAIT2_TICKS;
 * in FIN_WAIT_1, CLOSING, LAST_ACK or TIME_WAIT, after a shutdown, the
 * block finishes as it is; in any other state it is freed, and a
 * listener's close first frees the blocks still in their handshake on its
 * port, with their sockets. The caller keeps `sock`.
 */
void tcp_close(struct socket *sock);

/**
 * The bytes a send may queue on `tcb` now: what its socket's send buffer has
 * free (`tcp_snd_limit`), as Linux's sk_stream_memory_free judges the bytes
 * queued; after a send that was refused memory, and until the next
 * acknowledgement or TCP_MEM_TICKS later, no more than the ring's blocks take.
 * The caller has the socket.
 */
uint32_t tcp_send_room(const struct tcb *tcb);

/**
 * Send what the send ring of the stream socket `sock` holds, as Linux's
 * tcp_push_pending_frames does when TCP_NODELAY is set or TCP_CORK
 * cleared: with `force` past Nagle's algorithm and the cork, once, as
 * setting TCP_NODELAY flushes, else under them. Only ESTABLISHED and
 * CLOSE_WAIT send.
 */
void tcp_push(struct socket *sock, int force);

/**
 * Shut down `sock`, a stream socket, as shutdown(2) asks: `rd` sets the
 * socket's SOCK_RCV_SHUTDOWN, `wr` its SOCK_SEND_SHUTDOWN, and a send
 * shutdown from ESTABLISHED or CLOSE_WAIT sends the FIN after the queued
 * data. The block stays attached until the socket's close. A connection
 * still in SYN_SENT is disconnected instead: its block is freed, nothing
 * is sent, and the socket records ECONNRESET and may connect again. A
 * listener shut for receiving stops listening, its queued connections
 * reset. Returns 0, or -ENOTCONN for a socket with no connection, or one
 * whose block is CLOSED or in TIME_WAIT, which still takes the flags.
 */
int tcp_shutdown(struct socket *sock, int rd, int wr);

/**
 * Free the block of `sock`, whose handshake is under way or has failed, so that
 * the socket may connect again: a port `tcp_connect` chose is given back, and
 * one the socket bound is kept. Nothing is sent, counted or told. The caller
 * has the socket.
 */
void tcp_unconnect(struct socket *sock);

/**
 * End the connection of `sock`, queued on a closing or stopped listener and
 * never accepted, as Linux's tcp_disconnect ends it: with a reset from a
 * synchronized state, whether or not its data was read, and its block
 * freed, leaving `sock` with none.
 */
void tcp_forget_queued(struct socket *sock);

/** Whether `sock`, a stream socket that is not listening, has a connection
 * in ESTABLISHED or a later state, the closing states included. */
int tcp_is_connected(struct socket *sock);

/* What `tcp_queue_bytes` counts. */
#define TCP_QUEUE_IN     0 /* bytes a read would take now, up to the mark: SIOCINQ */
#define TCP_QUEUE_OUT    1 /* bytes the peer has not acknowledged: SIOCOUTQ */
#define TCP_QUEUE_UNSENT 2 /* bytes not yet sent: SIOCOUTQNSD */

/**
 * The bytes of the stream socket `sock` that `which`, a TCP_QUEUE_* value,
 * counts, as Linux's tcp_ioctl answers SIOCINQ, SIOCOUTQ and SIOCOUTQNSD:
 * the unread bytes of the receive ring; the bytes written and not yet
 * acknowledged; or those not yet sent; the last two count a FIN that a
 * shutdown or a close queued, as Linux's write_seq does, until it is
 * acknowledged or sent. A connection in its handshake and a socket with
 * no connection count 0, and one whose connection has ended counts only
 * the bytes still unread. Stores the count in `*out` and returns 0, or
 * returns -EINVAL for a listener.
 */
int tcp_queue_bytes(struct socket *sock, int which, uint32_t *out);

/**
 * After a read that took bytes from the ring, send a held acknowledgement
 * that the read makes due, or announce a receive window that reopened.
 * Sends at most one bare ACK, and only in ESTABLISHED, FIN_WAIT_1 and
 * FIN_WAIT_2, where the peer may still send. Safe to call after every read: it
 * stays quiet until the window has grown enough to be worth a segment.
 */
void tcp_window_update(struct socket *sock);

/**
 * Bind the stream socket `sock`, and its connection or listener, to the
 * card of index `ifindex`, 0 for none (SO_BINDTODEVICE), so that the
 * connection's later segments leave by that card and only those that come
 * by it are its own, matched by their addresses without IPv6 scopes, as
 * Linux matches a bound socket.
 */
void tcp_bind_device(struct socket *sock, int ifindex);

/** Set TCP_QUICKACK on the stream socket `sock`: 0 holds acknowledgements
 * for this side's answers to carry, any other value acknowledges as a read
 * would and ends that; a socket with no connection keeps the mode for the
 * one `tcp_connect` opens. */
void tcp_quickack_set(struct socket *sock, int val);

/** Read TCP_QUICKACK: 0 while the connection of `sock` is in ping-pong
 * mode, else 1. */
int tcp_quickack_get(const struct socket *sock);

/** Move the connections and listeners of the network namespace `ns`, which
 * has ended, to `to`, a namespace no process is in, as its sockets go
 * (`net_ns_gone`). */
void tcp_ns_gone(const struct netns *ns, const struct netns *to);

/* One connection, copied out for a reader of /proc/net/tcp. */
struct tcp_row {
    uint16_t family; /* socket family, including mapped IPv4 on AF_INET6 */
    net_addr_t local_ip;
    uint16_t local_port;
    net_addr_t remote_ip;
    uint16_t remote_port;
    int state;
    uint32_t txq;     /* bytes queued to send, sent and unacknowledged included */
    uint32_t rxq;     /* bytes queued to read; for a listener, connections to accept */
    uint32_t backlog; /* for a listener, the most connections it queues */
    uint32_t uid;
    /* The socket's number while a program has it, and 0 once its last
     * descriptor is closed and in TIME_WAIT, as Linux's `sock_i_ino` gives it;
     * and the number it had, for SO_COOKIE's place in a diagnostic message. */
    uint32_t inode;
    uint32_t cookie;
    /* This stack's own view, after Linux's columns: the peer's window, the
     * congestion window, the bytes in flight, the bytes not yet sent, the
     * retransmission and zero-window timers, the ticks left on each, at
     * least 1 while it runs and 0 when it is off, the transmits the driver
     * refused and how long ago the standing refusal began, in ticks. */
    uint32_t snd_wnd;
    uint32_t cwnd;
    uint32_t in_flight;
    uint32_t unsent;
    uint32_t rto_timer;
    uint32_t zwp_timer;
    uint32_t tx_refused;
    uint32_t refused_for;
    uint32_t retransmits;
    /* What `ss -i` and `ss -o` report: the segment size and the window
     * shifts, whether both sides permit selective acknowledgement, the
     * retransmission timeout and the smoothed round trip and its variance
     * in ticks (the last two in eighths and quarters, as the block keeps
     * them), the slow-start threshold, the timeouts in a row, the loss
     * recovery under way, and the ticks left of TIME_WAIT. */
    uint16_t snd_mss;
    uint8_t snd_wscale;
    uint8_t rcv_wscale;
    uint8_t sack_ok;
    uint8_t rto_backoff;
    uint8_t recovering;
    uint32_t rto;
    uint32_t srtt;
    uint32_t rttvar;
    uint32_t srtt_us;
    uint32_t rttvar_us;
    uint32_t ssthresh;
    uint32_t timewait_left;
};

/**
 * Copy the control blocks of the caller's network namespace
 * (`net_ns_here`) into rows of an array from `kmalloc`, set `*rows` to it,
 * and return how many, or -1 with no memory.
 *
 * The blocks are counted under `tcp_table_lock`, the array allocated outside
 * it, and the blocks copied under it again, at most as many as were counted. A
 * new block goes at the head of the list, so a block opened between the two
 * is copied and as many of the oldest are left out. `*rows` is NULL when
 * there were none or no memory; otherwise the caller frees it, even when 0
 * is returned.
 */
int tcp_snapshot(struct tcp_row **rows);

/* The connections as /proc/net/sockstat and /proc/net/snmp count them, in
 * the terms Linux counts its sockets in. */
struct tcp_counts {
    int inuse;  /* in a state other than CLOSED and TIME_WAIT */
    int orphan; /* in such a state with no socket left */
    int tw;     /* in TIME_WAIT */
    int alloc;  /* every block not in TIME_WAIT */
    int estab;  /* ESTABLISHED or CLOSE_WAIT, Linux's CurrEstab */
};

/** Count the control blocks into `c`. */
void tcp_count(struct tcp_counts *c);

/**
 * This stack's state as the number Linux's `/proc/net/tcp` uses.
 *
 * The two enumerations do not agree, and a reader prints the name that goes
 * with the number it is given, so an unmapped value would name the wrong state
 * rather than a missing one. Linux's order is ESTABLISHED 1, SYN_SENT 2,
 * SYN_RECV 3, FIN_WAIT1 4, FIN_WAIT2 5, TIME_WAIT 6, CLOSE 7, CLOSE_WAIT 8,
 * LAST_ACK 9, LISTEN 10, CLOSING 11.
 */
int tcp_state_to_linux(int state);

/* The bytes of Linux 6.12's struct tcp_info, which TCP_INFO reads. */
#define TCP_INFO_SIZE 248

/**
 * Fill `out` with the struct tcp_info of the stream socket `sock`, as
 * Linux's tcp_get_info lays it out: the state in Linux's numbering, the
 * congestion state, the timer's backoff and the probes, the options agreed,
 * the retransmission timeout, the delayed acknowledgement's and the round
 * trip and its variance in microseconds, the segment sizes, the segments
 * in flight, reported held and judged lost, the milliseconds since data
 * last went and came and since the last acknowledgement, the path MTU, the
 * windows, the threshold and the congestion window in segments, and the
 * counts of segments and bytes sent, sent again, acknowledged and taken,
 * and the timeouts. A listener gives its queue and its backlog in place of
 * the segments in flight; a socket with no connection the state CLOSE and
 * a new connection's values. What this stack does not keep (the pacing
 * rate, the receive round trip, the times limited by window or buffer) is
 * 0, and the most pacing allows all ones.
 */
void tcp_info_get(const struct socket *sock, uint8_t out[TCP_INFO_SIZE]);

/** Deliver IPv6 TCP with its receiving interface's scope; interrupts off. */
void tcp6_rx(int ifindex, const uint8_t *src, const uint8_t *dst, const uint8_t *data,
             uint16_t len);
#endif /* _TCP_H_ */
