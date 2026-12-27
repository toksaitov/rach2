/*
 * tcpbuf.h: the buffers of a TCP connection: the bytes it holds in each
 * direction, the memory all connections hold, and the sizes each may grow to.
 */
#ifndef _TCPBUF_H_
#define _TCPBUF_H_

#include "../../lib/kint.h"

struct tcb;
struct socket;

/* A buffer's bytes lie in blocks of 16 KiB, each four pages of the heap taken
 * as bytes come and given back as they go, as Linux's queues take their
 * sk_buffs: a buffer that grows moves nothing, and needs no long run of the
 * heap's pages. */
#define TCP_BLOCK_SHIFT 14
#define TCP_BLOCK       (1u << TCP_BLOCK_SHIFT)
#define TCP_BLOCK_PAGES (TCP_BLOCK >> 12)
/* The places a buffer has in the control block, a power of two: enough for the
 * 87040 bytes a sender starts with and the 65536 a receiver offers. */
#define TCP_BUF_FIRST   8

/*
 * One direction's bytes. A byte is named by its count, a number that wraps at
 * 2^32 and is `at` below, as `send_head` and `recv_tail` count them, and lies
 * in the block at the place `at >> TCP_BLOCK_SHIFT` of the table, whose size
 * is a power of two. An open buffer has at least one block, which `spare`
 * keeps while no byte lies in it, so that a connection goes on, if slowly,
 * when no other can be had. The socket's lock guards it all.
 */
struct tcp_buf {
    uint8_t **table;   /* the places: `first`, or an array of the heap's */
    uint32_t entries;  /* the places, a power of two */
    uint32_t blocks;   /* the blocks held, `spare` among them; 0 while closed */
    uint8_t *spare;    /* the next block to use, or NULL */
    const int *limits; /* tcp_wmem or tcp_rmem */
    uint8_t *first[TCP_BUF_FIRST];
};

/** Open the zeroed or closed buffer `b`, whose sizes are `limits`, with one
 * block, which it has whatever the connections hold already. Returns 0, or -1
 * when the heap has none. Any context, as every function here. */
int tcp_buf_open(struct tcp_buf *b, const int *limits);

/** Give back every block of `b` and its table. A closed buffer stays so. */
void tcp_buf_close(struct tcp_buf *b);

/** The bytes in a row the table of `b` has places for, wherever they start. */
uint32_t tcp_buf_reach(const struct tcp_buf *b);

/** Give the table of `b`, whose first byte is at `from`, places for `n` bytes
 * in a row. Returns 1, or 0 when the heap refuses the larger table, and the
 * buffer is as it was. */
int tcp_buf_extend(struct tcp_buf *b, uint32_t from, uint32_t n);

/** Take the blocks that the `n` bytes at `at` lack, `n` within the table's
 * reach. Returns how many of them, from the first on, have a block: fewer
 * than `n` when the bound on all connections or the heap refused one. */
uint32_t tcp_buf_back(struct tcp_buf *b, uint32_t at, uint32_t n);

/** What `tcp_buf_back` would return if every new block were refused. */
uint32_t tcp_buf_ready(const struct tcp_buf *b, uint32_t at, uint32_t n);

/** Where the byte at `at` lies, and in `*n`, the bytes wanted from there, how
 * many of them follow in its block. The bytes have their blocks. */
uint8_t *tcp_buf_run(const struct tcp_buf *b, uint32_t at, uint32_t *n);

/** Copy `n` bytes at `src` into `b` at `at`, or from there to `dst`. The bytes
 * have their blocks. */
void tcp_buf_put(struct tcp_buf *b, uint32_t at, const uint8_t *src, uint32_t n);
void tcp_buf_get(const struct tcp_buf *b, uint32_t at, uint8_t *dst, uint32_t n);

/** Let go of the blocks between `from`, the first byte until now, and `to`,
 * the first from now on. */
void tcp_buf_drop(struct tcp_buf *b, uint32_t from, uint32_t to);

/* Linux's sysctls of these names. tcp_wmem and tcp_rmem are the least, the
 * first and the most bytes of a send and of a receive buffer, tcp_mem the pages
 * of all buffers: below the first there is no pressure, past the second there
 * is until they are below the first again, and none are had past the third.
 * tcp_moderate_rcvbuf at 0 has no receive buffer grow. */
extern int tcp_wmem[3], tcp_rmem[3];
extern unsigned long tcp_mem[3];
extern int tcp_moderate_rcvbuf;

/** Set the sizes for a machine whose buffers may lie in `pages` pages, by the
 * rules of Linux's tcp_init and tcp_init_mem. */
void tcp_mem_init(uint32_t pages);

/** The pages of every connection's buffers, as /proc/net/sockstat counts. */
uint32_t tcp_mem_pages(void);

/** Whether the connections hold much, Linux's tcp_memory_pressure. */
int tcp_mem_tight(void);

/** The bytes of data a receive buffer of `bytes` is for, half of them, as
 * Linux's tcp_win_from_space leaves the rest for the sk_buffs' overhead. */
#define TCP_WIN_OF(bytes) ((bytes) / 2u)

/** The bytes of data `tcb` offers the peer when none is queued: its receive
 * buffer's (`TCP_WIN_OF`), as far as the table reaches. */
uint32_t tcp_rcv_space(const struct tcb *tcb);

/** The bytes a send may have queued on the socket `s`: SO_SNDBUF, or half of it
 * once a program has set it, as Linux counts data and overhead against the
 * doubled value. */
uint32_t tcp_snd_limit(const struct socket *s);

/** The shift of the window field of a connection of `s`, Linux's
 * tcp_select_initial_window: enough for the largest window its receive buffer
 * may grow to. */
uint8_t tcp_wscale_for(const struct socket *s);

/** Begin the growth of both buffers of `tcb`, whose handshake has ended, as
 * Linux's tcp_init_buffer_space. A segment takes `mss` bytes on its path. */
void tcp_buffers_begin(struct tcb *tcb, uint32_t mss);

/** Have the table of `tcb`'s receive buffer reach over all the data SO_RCVBUF
 * lets it hold. A table that the heap refuses bounds the window meanwhile. */
void tcp_rcv_extend(struct tcb *tcb);

/** Note data taken in order, for the time a window of it takes, Linux's
 * tcp_rcv_rtt_measure. */
void tcp_rcv_measure(struct tcb *tcb);

/** Grow the receive buffer of `tcb` to twice what the program read in the last
 * round trip, and more while that grows, Linux's tcp_rcv_space_adjust. For the
 * end of each read. */
void tcp_rcv_adjust(struct tcb *tcb);

/** Grow the receive buffer of `tcb` by what lies past a hole, so that the hole
 * does not stop the peer, as Linux's tcp_data_queue_ofo does. */
void tcp_rcv_hole(struct tcb *tcb);

/** Grow the send buffer of `tcb` after an acknowledgement that found it more
 * than two thirds full when `full`, Linux's tcp_new_space: to twice what the
 * congestion window sends, unless a program set its size, the connections hold
 * much or the congestion window is what holds the data. */
void tcp_snd_adjust(struct tcb *tcb, int full);

/** Have the send buffer of `tcb`, which holds `queued` bytes and was refused
 * memory for more, hold half of them at most from now on, Linux's
 * sk_stream_moderate_sndbuf, so that the socket has no room until the peer has
 * acknowledged some, unless a program set its size. */
void tcp_snd_moderate(struct tcb *tcb, uint32_t queued);

#endif /* _TCPBUF_H_ */
