/*
 * tcpbuf_hosttest.c: the buffers of a TCP connection, network/tcp/tcpbuf.c.
 *
 * host-deps: rach2/sys/network/tcp/tcpbuf.c rach2/sys/tick.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/atomic_host.c
 *
 * The first rows put a stream through a buffer and check each byte: as blocks
 * are taken and let go, across the counts' wrap at 2^32, past a hole, and while
 * the table grows with bytes in it. The next refuse memory, by the heap and by
 * `tcp_mem`, and check that a buffer keeps its last block and that every page
 * counted is given back. The last check the sizes by Linux's rules: what a
 * machine's memory gives, what a connection starts with, and when each buffer
 * grows and when it stays. The expected sizes are those of Linux 6.18 for the
 * same segments, windows and reads.
 */
#include "lib/kstring.h"
#include "network/net.h"
#include "network/socket/socket.h"
#include "network/tcp/tcp.h"

extern int printf(const char *format, ...);
extern long kheap_host_pages_left;       /* kheap_host.c: the page requests granted, or -1 */
extern unsigned long kheap_host_largest; /* kheap_host.c: the largest kmalloc granted, or 0 */
extern long kheap_host_blocks;           /* kheap_host.c: the kmalloc blocks held */

union net_mib_cpu net_mib_cpus[NR_CPUS];

static uint32_t now_us; /* the clock, which a row moves */

/** The clock of a receive buffer's growth: `now_us`. */
uint32_t timer_now_us(void)
{
    return now_us;
}

/** Nothing: the test's one thread has no interrupts. */
uint32_t kirq_save(void)
{
    return 0;
}

/** As `kirq_save`. */
void kirq_restore(uint32_t flags)
{
    (void)flags;
}

static int fails;

#define CHECK(what, cond)                 \
    do {                                  \
        if (!(cond)) {                    \
            printf("  FAIL: %s\n", what); \
            fails++;                      \
        }                                 \
    } while (0)

/** The byte a stream has at the count `at`. */
static uint8_t byte_of(uint32_t at)
{
    return (uint8_t)(at * 31u + (at >> 8) + (at >> 16) * 7u);
}

/** Put the stream's `n` bytes at `at` into `b`, which has their blocks. */
static void put_stream(struct tcp_buf *b, uint32_t at, uint32_t n)
{
    static uint8_t part[1000];
    uint32_t i, now;

    for (; n > 0; at += now, n -= now) {
        now = n < sizeof(part) ? n : (uint32_t)sizeof(part);
        for (i = 0; i < now; i++) {
            part[i] = byte_of(at + i);
        }
        tcp_buf_put(b, at, part, now);
    }
}

/** The bytes of the `n` at `at` in `b` that are not the stream's. */
static uint32_t wrong_in(const struct tcp_buf *b, uint32_t at, uint32_t n)
{
    static uint8_t part[1500];
    uint32_t i, now, wrong = 0;

    for (; n > 0; at += now, n -= now) {
        now = n < sizeof(part) ? n : (uint32_t)sizeof(part);
        tcp_buf_get(b, at, part, now);
        for (i = 0; i < now; i++) {
            wrong += part[i] != byte_of(at + i);
        }
    }
    return wrong;
}

/** A stream of 1 MiB that wraps the counts, 60000 bytes at a time at most in
 * the buffer: every byte comes out as it went in, and the buffer has no more
 * blocks than the bytes in it and its spare need. */
static void stream_rows(void)
{
    struct tcp_buf b;
    uint32_t tail = 0u - 500001u, head = tail, end = tail + 1048576u, wrong = 0, most = 0;

    CHECK("a buffer opens with one block",
          tcp_buf_open(&b, tcp_wmem) == 0 && b.blocks == 1 && tcp_mem_pages() == TCP_BLOCK_PAGES);
    while (head != end) {
        uint32_t room = 60000u - (tail - head), n = 7001u;

        n = n < end - tail ? n : end - tail;
        n = n < room ? n : room;
        if (tcp_buf_back(&b, tail, n) != n) {
            CHECK("every block is had", 0);
            break;
        }
        put_stream(&b, tail, n);
        tail += n;
        most = b.blocks > most ? b.blocks : most;
        if (tail - head > 50000u || tail == end) {
            n = tail - head < 23456u ? tail - head : 23456u;
            wrong += wrong_in(&b, head, n);
            tcp_buf_drop(&b, head, head + n);
            head += n;
        }
    }
    CHECK("each byte comes out as it went in, past the wrap at 2^32", wrong == 0 && head == end);
    CHECK("60000 bytes take at most five blocks and the spare", most <= 6);
    CHECK("and an empty buffer has one or two",
          b.blocks <= 2 && tcp_mem_pages() == b.blocks * TCP_BLOCK_PAGES);
    tcp_buf_close(&b);
    CHECK("a closed one has none", b.blocks == 0 && tcp_mem_pages() == 0);
    tcp_buf_close(&b);
    CHECK("and may be closed again", b.blocks == 0 && tcp_mem_pages() == 0);
}

/** A buffer that holds bytes and, past a hole, more, and whose table then
 * grows: no byte moves. The bytes begin inside a block, before the wrap. */
static void extend_rows(void)
{
    struct tcp_buf b;
    uint32_t from = 0u - 40000u, reach;
    long blocks = kheap_host_blocks;

    CHECK("a buffer opens", tcp_buf_open(&b, tcp_rmem) == 0);
    reach = tcp_buf_reach(&b);
    CHECK("its first table reaches what both buffers start with",
          reach >= 87040u && reach >= 65536u);
    CHECK("two runs of bytes are backed, the last to the table's reach",
          tcp_buf_back(&b, from, 30000) == 30000 &&
              tcp_buf_back(&b, from + reach - 20000u, 20000) == 20000);
    put_stream(&b, from, 30000);
    put_stream(&b, from + reach - 20000u, 20000);
    CHECK("the hole between them has no block",
          tcp_buf_ready(&b, from + 40000u, TCP_BLOCK) == 0 && b.blocks < TCP_BUF_FIRST);

    kheap_host_largest = 1;
    CHECK("a larger table that the heap refuses leaves the buffer as it was",
          tcp_buf_extend(&b, from, 6000000) == 0 && tcp_buf_reach(&b) == reach &&
              wrong_in(&b, from, 30000) == 0);
    kheap_host_largest = 0;
    CHECK("and one it gives reaches as far as asked",
          tcp_buf_extend(&b, from, 6000000) == 1 && tcp_buf_reach(&b) >= 6000000u);
    CHECK("with every byte where it was",
          wrong_in(&b, from, 30000) == 0 && wrong_in(&b, from + reach - 20000u, 20000) == 0);
    CHECK("a table is never made smaller",
          tcp_buf_extend(&b, from, 1) == 1 && tcp_buf_reach(&b) >= 6000000u);
    tcp_buf_drop(&b, from, from + reach);
    tcp_buf_close(&b);
    CHECK("the close gives back the table and every block",
          kheap_host_blocks == blocks && tcp_mem_pages() == 0);
}

/** A heap that refuses: the buffer has what it was given, goes on with its one
 * block, and takes more once there is some. */
static void refused_rows(void)
{
    struct tcp_buf b;
    uint32_t at = 1000, i;

    kheap_host_pages_left = 0;
    CHECK("a buffer does not open without a block",
          tcp_buf_open(&b, tcp_wmem) != 0 && tcp_mem_pages() == 0);
    kheap_host_pages_left = 3;
    CHECK("one opens with the first of three", tcp_buf_open(&b, tcp_wmem) == 0);
    CHECK("of 100000 bytes three blocks take as many as they hold",
          tcp_buf_back(&b, at, 100000) == 3u * TCP_BLOCK - 1000u && b.blocks == 3);
    CHECK("the fourth is not counted, and the connections hold much",
          tcp_mem_pages() == 3u * TCP_BLOCK_PAGES && tcp_mem_tight());
    put_stream(&b, at, 3u * TCP_BLOCK - 1000u);
    CHECK("the bytes are good", wrong_in(&b, at, 3u * TCP_BLOCK - 1000u) == 0);
    tcp_buf_drop(&b, at, 3u * TCP_BLOCK);
    at = 3u * TCP_BLOCK;
    CHECK("let go of while memory is short, all but the last block go back to the heap",
          b.blocks == 1 && tcp_buf_ready(&b, at, 100000) == TCP_BLOCK);
    for (i = 0; i < 20; i++) {
        if (tcp_buf_back(&b, at, TCP_BLOCK) != TCP_BLOCK) {
            CHECK("the last block carries the stream on", 0);
            break;
        }
        put_stream(&b, at, TCP_BLOCK);
        CHECK("each block of it is good", wrong_in(&b, at, TCP_BLOCK) == 0);
        tcp_buf_drop(&b, at, at + TCP_BLOCK);
        at += TCP_BLOCK;
    }
    kheap_host_pages_left = -1;
    CHECK("with memory again the rest is had",
          tcp_buf_back(&b, at, 100000) == 100000 && !tcp_mem_tight());
    tcp_buf_close(&b);
    CHECK("and all given back", tcp_mem_pages() == 0);
}

/** The bound on all connections, 3000 KiB of tcp_mem: Linux's
 * __sk_mem_raise_allocated. */
static void bound_rows(void)
{
    static struct tcp_buf many[60], big;
    unsigned long kept[3];
    uint32_t i, had, times = net_mib.tcp_memory_pressures;

    k_memcpy(kept, tcp_mem, sizeof(kept));
    tcp_mem[0] = 400;
    tcp_mem[1] = 600;
    tcp_mem[2] = 800;
    CHECK("a buffer opens", tcp_buf_open(&big, tcp_wmem) == 0 && tcp_buf_extend(&big, 0, 8000000));
    CHECK("one buffer alone takes all to the third value",
          tcp_buf_back(&big, 0, 8000000) == 200u * TCP_BLOCK && tcp_mem_pages() == 800);
    CHECK("which counts once as much memory",
          tcp_mem_tight() && net_mib.tcp_memory_pressures == times + 1u);
    CHECK("another opens past it, for its one block",
          tcp_buf_open(&many[0], tcp_wmem) == 0 && tcp_mem_pages() == 804);
    CHECK("and is refused more", tcp_buf_back(&many[0], 0, 2u * TCP_BLOCK) == TCP_BLOCK);
    tcp_buf_drop(&big, 0, 80u * TCP_BLOCK);
    CHECK("between the first and the second it is still much",
          tcp_mem_pages() == 484 && tcp_mem_tight());
    CHECK("where one with its share has more",
          tcp_buf_back(&many[0], TCP_BLOCK, TCP_BLOCK) == TCP_BLOCK);
    for (i = 1; i < 60; i++) {
        CHECK("many open", tcp_buf_open(&many[i], tcp_wmem) == 0);
    }
    had = big.blocks;
    CHECK("and one with more than its share has none",
          tcp_buf_back(&big, 200u * TCP_BLOCK, TCP_BLOCK) == 0 && big.blocks == had);
    tcp_buf_close(&big);
    CHECK("below the first it is not much any more", tcp_mem_pages() < 400 && !tcp_mem_tight());
    for (i = 0; i < 60; i++) {
        tcp_buf_close(&many[i]);
    }
    CHECK("every page is given back", tcp_mem_pages() == 0);
    k_memcpy(tcp_mem, kept, sizeof(kept));
}

/** The sizes Linux gives machines of `pages` pages for TCP. */
static void limits_rows(void)
{
    tcp_mem_init(1u << 20);
    CHECK("4 GiB: tcp_mem", tcp_mem[0] == 49152 && tcp_mem[1] == 65536 && tcp_mem[2] == 98304);
    CHECK("4 GiB: tcp_wmem and tcp_rmem", tcp_wmem[0] == 4096 && tcp_wmem[1] == 16384 &&
                                              tcp_wmem[2] == 4194304 && tcp_rmem[0] == 4096 &&
                                              tcp_rmem[1] == 131072 && tcp_rmem[2] == 33554432);
    tcp_mem_init(65536);
    CHECK("256 MiB: 2 MiB for each buffer at most",
          tcp_wmem[2] == 2097152 && tcp_rmem[2] == 2097152 && tcp_mem[1] == 4096);
    tcp_mem_init(1024);
    CHECK("4 MiB: the least of each", tcp_wmem[2] == 65536 && tcp_rmem[2] == 131072 &&
                                          tcp_mem[0] == 96 && tcp_mem[1] == 128 &&
                                          tcp_mem[2] == 192);
    tcp_mem_init(1u << 20);
}

static struct socket sock;
static struct tcb conn;

/** Make `conn` a connection of `sock` with new buffers and segments of `mss`
 * bytes, whose window has a scale of 10, as its handshake ends. */
static void conn_open(uint32_t mss)
{
    tcp_buf_close(&conn.send);
    tcp_buf_close(&conn.recv);
    k_memset(&conn, 0, sizeof(conn));
    k_memset(&sock, 0, sizeof(sock));
    sock.sndbuf = tcp_wmem[1];
    sock.rcvbuf = tcp_rmem[1];
    conn.sk = &sock;
    conn.sock = &sock;
    CHECK("the buffers of a connection open",
          tcp_buf_open(&conn.send, tcp_wmem) == 0 && tcp_buf_open(&conn.recv, tcp_rmem) == 0);
    conn.rcv_wscale = tcp_wscale_for(&sock);
    conn.rcv_wnd = 65535;
    conn.snd_mss = (uint16_t)(mss < TCP_MSS ? mss : TCP_MSS);
    conn.cwnd = 10u * conn.snd_mss;
    now_us = 5000000;
}

/** The send buffer: Linux's tcp_sndbuf_expand and tcp_should_expand_sndbuf. */
static void send_rows(void)
{
    conn_open(1460);
    tcp_buffers_begin(&conn, 1460);
    CHECK("on an Ethernet the send buffer starts at 87040 bytes", sock.sndbuf == 87040);
    CHECK("and all of it is a program's", tcp_snd_limit(&sock) == 87040u);
    conn.cwnd = 100u * 1460u;
    tcp_snd_adjust(&conn, 0);
    CHECK("one that is not full stays", sock.sndbuf == 87040);
    conn.snd_nxt = conn.snd_una + conn.cwnd;
    tcp_snd_adjust(&conn, 1);
    CHECK("and one whose congestion window is full", sock.sndbuf == 87040);
    conn.snd_nxt = conn.snd_una + conn.cwnd - 5000u;
    tcp_snd_adjust(&conn, 1);
    CHECK("full with room in the window it holds two windows", sock.sndbuf == 870400);
    conn.cwnd = 5000u * 1460u;
    tcp_snd_adjust(&conn, 1);
    CHECK("and at most tcp_wmem's third value", sock.sndbuf == tcp_wmem[2]);

    conn_open(65495);
    tcp_buffers_begin(&conn, 65495);
    CHECK("on the loopback it starts at 2626560 bytes", sock.sndbuf == 2626560);

    conn_open(1460);
    sock.sndbuf = 50000;
    sock.sockflags |= SOCK_F_SNDBUF;
    tcp_buffers_begin(&conn, 1460);
    conn.cwnd = 100u * 1460u;
    tcp_snd_adjust(&conn, 1);
    CHECK("a size a program set stays, and half of it holds data",
          sock.sndbuf == 50000 && tcp_snd_limit(&sock) == 25000u);
}

/** Have `conn` take `n` bytes in `us` microseconds and the program read them.
 * */
static void take_and_read(uint32_t n, uint32_t us)
{
    now_us += us;
    conn.rcv_nxt += n;
    conn.recv_tail += n;
    tcp_rcv_measure(&conn);
    conn.recv_head += n;
    tcp_rcv_adjust(&conn);
}

/** The receive buffer: Linux's tcp_rcv_space_adjust and tcp_rcvbuf_grow. */
static void receive_rows(void)
{
    int before;

    conn_open(1460);
    tcp_buffers_begin(&conn, 1460);
    CHECK("a receive buffer of 131072 bytes offers 65536",
          sock.rcvbuf == 131072 && tcp_rcv_space(&conn) == 65536u);
    CHECK("and its window's scale is for the 32 MiB it may grow to", conn.rcv_wscale == 10);
    CHECK("the first measure is of ten segments", conn.rcvq_space == 14600u);
    take_and_read(1000, 100);
    CHECK("the first data begins the measure of a round trip",
          conn.rcv_rtt_on && conn.rcv_rtt_us == 0 && sock.rcvbuf == 131072);
    take_and_read(65535, 10000);
    CHECK("a window later the round trip is known", conn.rcv_rtt_us == 80000u);
    CHECK("and what was read in it grows the buffer", sock.rcvbuf > 131072);
    CHECK("whose table reaches the whole of the window it may offer",
          tcp_rcv_space(&conn) == (uint32_t)sock.rcvbuf / 2u);
    before = sock.rcvbuf;
    take_and_read(50000, 10000);
    CHECK("a round trip with less read leaves it", sock.rcvbuf == before);
    take_and_read(400000, 5000);
    CHECK("and so does one not yet over", sock.rcvbuf == before);
    take_and_read(4000000, 5000);
    CHECK("a fast reader has at most tcp_rmem's third value",
          sock.rcvbuf == tcp_rmem[2] && tcp_rcv_space(&conn) == (uint32_t)tcp_rmem[2] / 2u);
}

/** What keeps a receive buffer as it is, and a hole, which grows it. */
static void receive_kept_rows(void)
{
    conn_open(1460);
    sock.rcvbuf = 40000;
    sock.sockflags |= SOCK_F_RCVBUF;
    tcp_buffers_begin(&conn, 1460);
    take_and_read(1000, 100);
    take_and_read(65535, 10000);
    CHECK("a size a program set stays", sock.rcvbuf == 40000 && tcp_rcv_space(&conn) == 20000u);

    conn_open(1460);
    tcp_buffers_begin(&conn, 1460);
    tcp_moderate_rcvbuf = 0;
    take_and_read(1000, 100);
    take_and_read(65535, 10000);
    CHECK("with tcp_moderate_rcvbuf at 0 it stays too", sock.rcvbuf == 131072);
    tcp_moderate_rcvbuf = 1;

    conn_open(1460);
    tcp_buffers_begin(&conn, 1460);
    kheap_host_largest = 1;
    take_and_read(1000, 100);
    take_and_read(400000, 10000);
    CHECK("a table that the heap refuses leaves it", sock.rcvbuf == 131072);
    kheap_host_largest = 0;
    take_and_read(400000, 10000);
    CHECK("and the next round trip asks again",
          sock.rcvbuf > 1600000 && tcp_rcv_space(&conn) == (uint32_t)sock.rcvbuf / 2u);

    conn_open(1460);
    tcp_buffers_begin(&conn, 1460);
    conn.ooo_count = 1;
    conn.ooo_start[0] = conn.rcv_nxt + 1460u;
    conn.ooo_end[0] = conn.rcv_nxt + 60000u;
    tcp_rcv_hole(&conn);
    CHECK("data past a hole grows the window by as much, over twice the last measure",
          sock.rcvbuf == 2 * (2 * 14600 + 60000));

    conn_open(1460);
    conn.rcv_wscale = 0;
    tcp_buffers_begin(&conn, 1460);
    take_and_read(1000, 100);
    take_and_read(400000, 10000);
    CHECK("without a scale the table reaches over what a slow reader leaves and a window past it",
          tcp_rcv_space(&conn) == (uint32_t)sock.rcvbuf / 2u && tcp_rcv_space(&conn) > 400000u);
}

/** The shift of the window field for SO_RCVBUF's sizes and tcp_rmem's. */
static void scale_rows(void)
{
    int kept = tcp_rmem[2];

    k_memset(&sock, 0, sizeof(sock));
    sock.rcvbuf = 131072;
    tcp_rmem[2] = 131072;
    CHECK("a machine whose buffers stay small scales by what SO_RCVBUF may ask",
          tcp_wscale_for(&sock) == 2);
    tcp_rmem[2] = 6291456;
    CHECK("6 MiB take a scale of 7", tcp_wscale_for(&sock) == 7);
    sock.rcvbuf = 0x40000000;
    CHECK("and a gigabyte the largest, 14", tcp_wscale_for(&sock) == 14);
    tcp_rmem[2] = kept;
}

/** Run every row; the exit status is 0 when each passes. */
int main(void)
{
    stream_rows();
    extend_rows();
    refused_rows();
    bound_rows();
    limits_rows();
    send_rows();
    receive_rows();
    receive_kept_rows();
    scale_rows();
    tcp_buf_close(&conn.send);
    tcp_buf_close(&conn.recv);
    CHECK("nothing is left", tcp_mem_pages() == 0 && kheap_host_blocks == 0);
    printf("tcpbuf-hosttest: result: %s: %d failures\n", fails ? "fail" : "pass", fails);
    return fails != 0;
}
