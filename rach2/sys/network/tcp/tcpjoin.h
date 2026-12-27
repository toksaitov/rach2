/*
 * tcpjoin.h: a segment as TCP takes it, and the joining of the segments of a
 * stream that a card received together into one, as Linux's GRO joins them.
 */
#ifndef _TCPJOIN_H_
#define _TCPJOIN_H_

#include "../../lib/kint.h"
#include "../socket/address.h"

/* A segment received, its checksum and lengths checked: the addresses and
 * ports it came with, its `len` bytes from the header on, of which the header
 * has `hdr_len`; the `segs` segments of the network it stands for, one unless
 * they were joined, and `size`, the data of the first of them, the longest; for
 * a SYN that opens again the pair of a TIME_WAIT (`tcp_time_wait_reopen`),
 * `reopens` and the initial sequence number `isn` the new connection must take;
 * and, once `has_ts`, the peer's timestamp and the one of this side's it
 * echoes, for a connection that has them or has offered them (`tcp_rx_tcb`). */
struct tcp_seg {
    net_addr_t src_ip, dst_ip;
    uint16_t src_port, dst_port;
    const uint8_t *data;
    uint16_t len, hdr_len;
    uint16_t segs, size;
    int reopens;
    uint32_t isn;
    int has_ts;
    uint32_t ts_val, ts_ecr;
};

/**
 * Begin a pass: the segments this processor gives `tcp_join_rx` until
 * `tcp_join_end` came to a card together, and those of one stream may reach
 * TCP as one. Called inside a `net_lock` bracket that lasts to the end of the
 * pass. A call inside a pass changes nothing.
 */
void tcp_join_begin(void);

/** End the pass: TCP takes every segment still held, the streams in the order
 * of their places. Nothing outside a pass. */
void tcp_join_end(void);

/**
 * Take the segment `seg`, which the network layer has let through: TCP gets it
 * at once (`tcp_rx_seg`), or, inside a pass, joined to the segments of its
 * stream before and after it, at the end of the pass at the latest. The bytes
 * of `seg` are the caller's again when this returns.
 *
 * A segment is joined to those before it when it is the next in sequence, has
 * data, no more of it than the first had, and the same acknowledgement, window,
 * options and mark, and no flag but ACK and PSH, as Linux's tcp_gro_receive
 * joins them, and the whole with its IP header stays below Linux's 64 KiB. One
 * with PSH, or shorter than the first, is the last. Any other segment of a
 * stream comes after what is held of it, so that TCP sees a stream in the order
 * the card did.
 */
void tcp_join_rx(struct tcp_seg *seg);

/** Give `seg` to the connection it is for, or answer that there is none, with
 * what the network layer says of it in `ip_ns`, `ip_rx_mark` and
 * `ip_rx_ifindex`. tcp.c has it, for `tcp_join_rx`. */
void tcp_rx_seg(struct tcp_seg *seg);

#endif
