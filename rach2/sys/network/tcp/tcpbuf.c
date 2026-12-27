/*
 * tcpbuf.c: the buffers of a TCP connection: their bytes, in blocks of the
 * heap, the bound on the memory of all connections, and their growth by the
 * rules of Linux's net/ipv4/tcp_input.c.
 */
#include "tcpbuf.h"

#include "../../arch/arch.h"
#include "../../lib/kirq.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../timer.h"
#include "../net.h"
#include "../socket/socket.h"
#include "tcp.h"

/* A count's block, with the counts' wrap at 2^32. */
#define BLOCK_OF(at) ((at) >> TCP_BLOCK_SHIFT)
#define BLOCK_MASK   (0xFFFFFFFFu >> TCP_BLOCK_SHIFT)
/* The most places of a table: a gigabyte's, SO_RCVBUFFORCE's most. */
#define ENTRIES_MAX  0x20000u

/* Linux's initial congestion window, by which it sizes both buffers. */
#define SIZE_SEGS 10u
/* What Linux adds to a segment in memory: the headers' room and the shared
 * record of an sk_buff's data, 320 bytes each, before the sum is rounded up to
 * a power of two, and the sk_buff after (tcp_sndbuf_expand). */
#define SKB_IN    640u
#define SKB_AFTER 256u

int tcp_wmem[3] = {4096, 16384, 4194304};
int tcp_rmem[3] = {4096, 131072, 33554432};
unsigned long tcp_mem[3] = {0x7FFFFFFFul, 0x7FFFFFFFul, 0x7FFFFFFFul};
int tcp_moderate_rcvbuf = 1;

static volatile unsigned int mem_held; /* the pages of all buffers */
static volatile unsigned int mem_open; /* the open buffers */
static volatile int mem_tight;         /* the connections hold much */

/** Add `n`, which may be a negative number's two's complement, to `*word`, and
 * return the sum. */
static unsigned int word_add(volatile unsigned int *word, unsigned int n)
{
    unsigned int old;

    do {
        old = *word;
    } while (arch_atomic_cmpxchg(word, old, old + n) != old);
    return old + n;
}

/** Begin the time in which the connections hold much, counted in
 * TCPMemoryPressures. */
static void mem_tighten(void)
{
    uint32_t flags;

    if (!mem_tight) {
        mem_tight = 1;
        flags = kirq_save();
        net_mib.tcp_memory_pressures++;
        kirq_restore(flags);
    }
}

/** End that time when the connections hold `held` pages, few enough. */
static void mem_ease(unsigned int held)
{
    if (mem_tight && held <= tcp_mem[0]) {
        mem_tight = 0;
    }
}

/** Give the pages of a block back to the bound. */
static void mem_give(void)
{
    mem_ease(word_add(&mem_held, 0u - TCP_BLOCK_PAGES));
}

/**
 * Count the pages of another block of `b` against the bound on all
 * connections: 1, or 0 when `b` may not have it. Linux's
 * __sk_mem_raise_allocated: past tcp_mem's third value nobody has more, and
 * while the connections hold much only a buffer below its least size, or one
 * that holds less than its share of all of them.
 */
static int mem_take(const struct tcp_buf *b)
{
    unsigned int held = word_add(&mem_held, TCP_BLOCK_PAGES);

    if (held <= tcp_mem[0]) {
        mem_ease(held);
        return 1;
    }
    if (held > tcp_mem[1]) {
        mem_tighten();
    }
    if (held <= tcp_mem[2] && (!mem_tight || b->blocks * TCP_BLOCK < (uint32_t)b->limits[0] ||
                               tcp_mem[2] > (uint64_t)mem_open * (b->blocks * TCP_BLOCK_PAGES))) {
        return 1;
    }
    (void)word_add(&mem_held, 0u - TCP_BLOCK_PAGES);
    return 0;
}

/** A block of the heap for `b`, whose pages the bound has counted, or NULL,
 * and the bound has them back. */
static uint8_t *block_new(struct tcp_buf *b)
{
    uint8_t *p = kalloc_pages_try(TCP_BLOCK_PAGES, NULL);

    if (p) {
        b->blocks++;
    } else {
        mem_give();
        mem_tighten();
    }
    return p;
}

/** A block for bytes of `b`: its spare or a new one, or NULL. */
static uint8_t *block_take(struct tcp_buf *b)
{
    uint8_t *p = b->spare;

    b->spare = NULL;
    return p || !mem_take(b) ? p : block_new(b);
}

/** Give the block `p` of `b` back to the heap. */
static void block_free(struct tcp_buf *b, uint8_t *p)
{
    kfree_pages(p, TCP_BLOCK_PAGES);
    b->blocks--;
    mem_give();
}

/** The place in the table of `b` of the block `block`. */
static uint8_t **block_at(const struct tcp_buf *b, uint32_t block)
{
    return &b->table[block & (b->entries - 1u)];
}

int tcp_buf_open(struct tcp_buf *b, const int *limits)
{
    k_memset(b, 0, sizeof(*b));
    b->table = b->first;
    b->entries = TCP_BUF_FIRST;
    b->limits = limits;
    (void)word_add(&mem_held, TCP_BLOCK_PAGES);
    b->spare = block_new(b);
    if (!b->spare) {
        return -1;
    }
    (void)word_add(&mem_open, 1u);
    return 0;
}

void tcp_buf_close(struct tcp_buf *b)
{
    uint32_t i;

    if (b->blocks == 0) {
        return;
    }
    for (i = 0; i < b->entries; i++) {
        if (b->table[i]) {
            block_free(b, b->table[i]);
        }
    }
    if (b->spare) {
        block_free(b, b->spare);
    }
    if (b->table != b->first) {
        kfree(b->table);
    }
    k_memset(b->first, 0, sizeof(b->first));
    b->table = b->first;
    b->entries = TCP_BUF_FIRST;
    b->spare = NULL;
    (void)word_add(&mem_open, 0u - 1u);
}

/** The bytes may start anywhere in the first block, so one place is not
 * counted. */
uint32_t tcp_buf_reach(const struct tcp_buf *b)
{
    return (b->entries - 1u) << TCP_BLOCK_SHIFT;
}

int tcp_buf_extend(struct tcp_buf *b, uint32_t from, uint32_t n)
{
    uint32_t entries = b->entries, i;
    uint8_t **table;

    while (entries < ENTRIES_MAX && (entries - 1u) << TCP_BLOCK_SHIFT < n) {
        entries *= 2u;
    }
    if (entries == b->entries) {
        return 1;
    }
    table = kzalloc(entries * sizeof(*table));
    if (!table) {
        return 0;
    }
    for (i = 0; i < b->entries; i++) {
        table[(BLOCK_OF(from) + i) & (entries - 1u)] = *block_at(b, BLOCK_OF(from) + i);
    }
    if (b->table != b->first) {
        kfree(b->table);
    }
    b->table = table;
    b->entries = entries;
    return 1;
}

uint32_t tcp_buf_back(struct tcp_buf *b, uint32_t at, uint32_t n)
{
    uint32_t got = 0;

    while (got < n) {
        uint8_t **place = block_at(b, BLOCK_OF(at + got));

        if (!*place) {
            *place = block_take(b);
        }
        if (!*place) {
            return got;
        }
        got += TCP_BLOCK - ((at + got) & (TCP_BLOCK - 1u));
    }
    return n;
}

uint32_t tcp_buf_ready(const struct tcp_buf *b, uint32_t at, uint32_t n)
{
    uint32_t got = 0;
    int spare = b->spare != NULL;

    while (got < n) {
        if (!*block_at(b, BLOCK_OF(at + got)) && !spare--) {
            return got;
        }
        got += TCP_BLOCK - ((at + got) & (TCP_BLOCK - 1u));
    }
    return n;
}

uint8_t *tcp_buf_run(const struct tcp_buf *b, uint32_t at, uint32_t *n)
{
    uint32_t in = at & (TCP_BLOCK - 1u);

    if (*n > TCP_BLOCK - in) {
        *n = TCP_BLOCK - in;
    }
    return *block_at(b, BLOCK_OF(at)) + in;
}

void tcp_buf_put(struct tcp_buf *b, uint32_t at, const uint8_t *src, uint32_t n)
{
    while (n > 0) {
        uint32_t run = n;
        uint8_t *p = tcp_buf_run(b, at, &run);

        k_memcpy(p, src, run);
        at += run;
        src += run;
        n -= run;
    }
}

void tcp_buf_get(const struct tcp_buf *b, uint32_t at, uint8_t *dst, uint32_t n)
{
    while (n > 0) {
        uint32_t run = n;
        const uint8_t *p = tcp_buf_run(b, at, &run);

        k_memcpy(dst, p, run);
        at += run;
        dst += run;
        n -= run;
    }
}

/** A block let go of is the spare when there is none, so that a stream that
 * goes on asks the heap for nothing; while the connections hold much only the
 * last block is. Whether they still do is asked after, as Linux asks when
 * memory is given back, since a connection that keeps to its one block takes no
 * other to ask at. */
void tcp_buf_drop(struct tcp_buf *b, uint32_t from, uint32_t to)
{
    uint32_t block = BLOCK_OF(from);

    for (; block != BLOCK_OF(to); block = (block + 1u) & BLOCK_MASK) {
        uint8_t **place = block_at(b, block), *p = *place;

        *place = NULL;
        if (p && !b->spare && (!mem_tight || b->blocks == 1u)) {
            b->spare = p;
        } else if (p) {
            block_free(b, p);
        }
    }
    if (from != to) {
        mem_ease(mem_held);
    }
}

/** A share of a machine of `pages` pages, one in 128 of its bytes and at most
 * `most`, but `least` at the least. */
static int mem_share(uint32_t pages, uint32_t most, uint32_t least)
{
    uint32_t bytes = pages > (most >> 5) ? most : pages << 5;

    return (int)(bytes < least ? least : bytes);
}

void tcp_mem_init(uint32_t pages)
{
    unsigned long limit = pages / 16u < 128u ? 128u : pages / 16u;

    tcp_mem[0] = limit / 4u * 3u;
    tcp_mem[1] = limit;
    tcp_mem[2] = tcp_mem[0] * 2u;
    tcp_wmem[2] = mem_share(pages, 4194304u, 65536u);
    tcp_rmem[2] = mem_share(pages, 33554432u, 131072u);
}

uint32_t tcp_mem_pages(void)
{
    return mem_held;
}

int tcp_mem_tight(void)
{
    return mem_tight;
}

uint32_t tcp_rcv_space(const struct tcb *tcb)
{
    uint32_t space = TCP_WIN_OF((uint32_t)tcb->sk->rcvbuf), reach = tcp_buf_reach(&tcb->recv);

    return space < reach ? space : reach;
}

uint32_t tcp_snd_limit(const struct socket *s)
{
    return s->sockflags & SOCK_F_SNDBUF ? (uint32_t)s->sndbuf / 2u : (uint32_t)s->sndbuf;
}

uint8_t tcp_wscale_for(const struct socket *s)
{
    uint32_t most = SOCK_RCVBUF_MAX;
    uint8_t shift = 0;

    if ((uint32_t)tcp_rmem[2] > most) {
        most = (uint32_t)tcp_rmem[2];
    }
    if ((uint32_t)s->rcvbuf > most) {
        most = (uint32_t)s->rcvbuf;
    }
    while (shift < TCP_WSCALE_MAX && most >> 16 >> shift != 0) {
        shift++;
    }
    return shift;
}

/** Let `tcb`'s send buffer hold twice what the congestion window sends, at
 * least SIZE_SEGS segments, in the memory Linux takes for it: Linux's
 * tcp_sndbuf_expand. */
static void sndbuf_expand(struct tcb *tcb)
{
    uint32_t segs = tcb->cwnd / tcb->seg_size;
    uint64_t bytes;

    if (segs < SIZE_SEGS) {
        segs = SIZE_SEGS;
    }
    bytes = (uint64_t)(2u * segs) * tcb->seg_mem;
    if (bytes > (uint32_t)tcp_wmem[2]) {
        bytes = (uint32_t)tcp_wmem[2];
    }
    if (bytes > (uint32_t)tcb->sk->sndbuf) {
        tcb->sk->sndbuf = (int)bytes;
    }
}

/** The table reaches past the largest window the field can count, 65535
 * bytes for a peer that does not scale it, since the bytes a slow reader has
 * not taken have places too, and the window would shrink by each. */
void tcp_rcv_extend(struct tcb *tcb)
{
    if (tcb->recv.blocks != 0) {
        (void)tcp_buf_extend(&tcb->recv, tcb->recv_head, TCP_WIN_OF((uint32_t)tcb->sk->rcvbuf));
    }
}

void tcp_buffers_begin(struct tcb *tcb, uint32_t mss)
{
    uint32_t mem = 1;

    while (mem < mss + SKB_IN) {
        mem *= 2u;
    }
    tcb->seg_size = mss;
    tcb->seg_mem = mem + SKB_AFTER;
    if (!(tcb->sk->sockflags & SOCK_F_SNDBUF)) {
        sndbuf_expand(tcb);
    }
    tcp_rcv_extend(tcb);
    tcb->rcvq_space = tcb->rcv_wnd < SIZE_SEGS * mss ? tcb->rcv_wnd : SIZE_SEGS * mss;
    tcb->rcvq_at = tcb->recv_head;
    tcb->rcvq_us = timer_now_us();
}

/** A round trip is at most the time in which the peer sends a whole window, of
 * which the shortest counts. The timestamps give none here: this side's are
 * read to the tick, longer than the round trip of a local network. */
void tcp_rcv_measure(struct tcb *tcb)
{
    uint32_t now, took;

    if (tcb->rcv_rtt_on && (int32_t)(tcb->rcv_nxt - tcb->rcv_rtt_seq) < 0) {
        return;
    }
    now = timer_now_us();
    if (tcb->rcv_rtt_on) {
        took = now - tcb->rcv_rtt_at;
        took = took == 0 ? 1u : took > 0x1FFFFFFFu ? 0x1FFFFFFFu : took;
        if (tcb->rcv_rtt_us == 0 || took << 3 < tcb->rcv_rtt_us) {
            tcb->rcv_rtt_us = took << 3;
        }
    }
    tcb->rcv_rtt_on = 1;
    tcb->rcv_rtt_seq = tcb->rcv_nxt + tcb->rcv_wnd;
    tcb->rcv_rtt_at = now;
}

/**
 * Let the receive buffer of `tcb` hold twice `copied`, the bytes read in a
 * round trip, since the measure is one round trip late; twice as much again as
 * they grew by since the last, for a peer that doubles its rate; and what lies
 * past a hole. Linux's tcp_rcvbuf_grow. When the heap refuses the table for it,
 * the buffer stays, and the next measure asks again.
 */
static void rcvbuf_grow(struct tcb *tcb, uint32_t copied)
{
    struct socket *s = tcb->sk;
    uint32_t before = tcb->rcvq_space;
    uint64_t win = (uint64_t)copied * 2u;

    tcb->rcvq_space = copied;
    if (!tcp_moderate_rcvbuf || (s->sockflags & SOCK_F_RCVBUF)) {
        return;
    }
    if (copied > before && before != 0) {
        win += tick_div(win * (copied - before), before, NULL) * 2u;
    }
    if (tcb->ooo_count != 0) {
        win += tcb->ooo_end[tcb->ooo_count - 1] - tcb->rcv_nxt;
    }
    if (win > TCP_WIN_OF((uint32_t)tcp_rmem[2])) {
        win = TCP_WIN_OF((uint32_t)tcp_rmem[2]);
    }
    if (win <= TCP_WIN_OF((uint32_t)s->rcvbuf)) {
        return;
    }
    if (tcp_buf_extend(&tcb->recv, tcb->recv_head, (uint32_t)win)) {
        s->rcvbuf = (int)((uint32_t)win * 2u);
    } else {
        tcb->rcvq_space = before;
    }
}

void tcp_rcv_adjust(struct tcb *tcb)
{
    uint32_t now, copied;

    if (tcb->rcv_rtt_us == 0) {
        return;
    }
    now = timer_now_us();
    if (now - tcb->rcvq_us < tcb->rcv_rtt_us >> 3) {
        return;
    }
    copied = (tcb->recv_head - tcb->rcvq_at) - (tcb->recv_tail - tcb->recv_head);
    if ((int32_t)copied > (int32_t)tcb->rcvq_space) {
        rcvbuf_grow(tcb, copied);
    }
    tcb->rcvq_at = tcb->recv_head;
    tcb->rcvq_us = now;
}

void tcp_rcv_hole(struct tcb *tcb)
{
    rcvbuf_grow(tcb, tcb->rcvq_space);
}

void tcp_snd_moderate(struct tcb *tcb, uint32_t queued)
{
    struct socket *s = tcb->sk;
    uint32_t bytes = queued / 2u < SOCK_SNDBUF_MIN ? SOCK_SNDBUF_MIN : queued / 2u;

    if (!(s->sockflags & SOCK_F_SNDBUF) && bytes < (uint32_t)s->sndbuf) {
        s->sndbuf = (int)bytes;
    }
}

void tcp_snd_adjust(struct tcb *tcb, int full)
{
    if (full && !(tcb->sk->sockflags & SOCK_F_SNDBUF) && !mem_tight && mem_held < tcp_mem[0] &&
        tcb->snd_nxt - tcb->snd_una + tcb->snd_mss <= tcb->cwnd) {
        sndbuf_expand(tcb);
    }
}
