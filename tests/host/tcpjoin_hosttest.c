/*
 * tcpjoin_hosttest.c: the joining of the segments a card received together,
 * network/tcp/tcpjoin.c.
 *
 * host-deps: rach2/sys/network/tcp/tcpjoin.c rach2/sys/network/socket/address.c
 * host-deps: rach2/sys/network/ip6/addr6.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c
 *
 * Each row gives segments to `tcp_join_rx` and checks what TCP gets: which, in
 * what order, with which bytes, and when. TCP is a recorder. A byte of a
 * stream follows from its sequence number, so one from the wrong place shows,
 * and a segment's memory is overwritten as soon as `tcp_join_rx` returns, as a
 * card fills its buffer again.
 *
 * What a guest cannot make happen on demand is here: a segment that differs
 * from the one before it in a single field, each field in turn, as Linux's
 * tcp_gro_receive tells them apart. tcp_hosttest.c has the joined segment's way
 * through TCP, and packet_hosttest.c what the layers below see.
 */
#include "lib/kstring.h"
#include "network/ip/ip.h"
#include "network/net.h"
#include "network/tcp/tcp.h"
#include "network/tcp/tcpjoin.h"

extern int printf(const char *format, ...);
extern long kheap_host_pages_left; /* kheap_host.c: the page requests granted, or -1 */

static int fails;

#define CHECK(what, cond)                 \
    do {                                  \
        if (!(cond)) {                    \
            printf("  FAIL: %s\n", what); \
            fails++;                      \
        }                                 \
    } while (0)

/* The byte order helpers of net_core.c, which would bring the stack. */
uint16_t read16be(const uint8_t *p)
{
    return (uint16_t)(p[0] << 8 | p[1]);
}

/** Read the big-endian 32-bit field at `p`. */
uint32_t read32be(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/** Store `v` at `p` in network byte order. */
void write16be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/** Store `v` at `p` in network byte order. */
void write32be(uint8_t *p, uint32_t v)
{
    write16be(p, (uint16_t)(v >> 16));
    write16be(p + 2, (uint16_t)v);
}

/** The checksum of ip.c, which addr6.c names and no row reads. */
uint16_t ip_checksum(const uint8_t *buf, uint16_t len)
{
    (void)buf;
    (void)len;
    return 0;
}

/** The network layer's context on the model's one processor. */
struct ip_tx_context *ip_tx_here(void)
{
    static struct ip_tx_context here;

    return &here;
}

#define MSS  1448u /* the data of a full segment with timestamps */
#define PORT 5001u

/* A segment to give, with what the network layer says of it. The timestamp is
 * the peer's; `hdr_len` is 32 with it and 20 without. */
struct shape {
    uint32_t src, dst;
    uint16_t sport, dport;
    uint32_t seq, ack;
    uint16_t len, window, hdr_len;
    uint8_t flags;
    uint32_t stamp, mark;
    int ifindex, v6; /* `v6`: the addresses are IPv6's, made of the same words */
    const struct netns *ns;
};

/* What TCP got, in its order. */
static struct got {
    uint16_t dport, len, segs, size;
    uint32_t seq, stamp, mark;
    uint8_t flags;
    int ifindex, whole; /* every byte of the data is the stream's */
    const struct netns *ns;
} got[128];
static unsigned n_got;

static struct shape *answer; /* what the next segment TCP takes has it get back at once */

/** The byte of a stream at the sequence number `seq`. */
static uint8_t byte_at(uint32_t seq)
{
    return (uint8_t)(seq % 251u);
}

static void give(const struct shape *s);

/** The address of the word `a`, IPv6's for a `v6`. */
static net_addr_t address(uint32_t a, int v6)
{
    uint8_t ip[16];

    k_memset(ip, 0, sizeof(ip));
    ip[0] = 0xFD;
    write32be(ip + 12, a);
    return v6 ? net_addr6(ip, 0) : net_addr4(a);
}

/** Record what TCP takes, after the segment that `answer` brings back. */
void tcp_rx_seg(struct tcp_seg *seg)
{
    struct got *g = &got[n_got++];
    struct shape *back = answer;
    uint32_t i;

    answer = NULL;
    if (back) {
        give(back);
    }
    g->dport = seg->dst_port;
    g->len = (uint16_t)(seg->len - seg->hdr_len);
    g->segs = seg->segs;
    g->size = seg->size;
    g->seq = read32be(seg->data + 4);
    g->flags = seg->data[13];
    g->stamp = seg->hdr_len == 32 ? read32be(seg->data + 24) : 0;
    g->mark = ip_rx_mark;
    g->ifindex = ip_rx_ifindex;
    g->ns = ip_ns;
    g->whole = 1;
    for (i = 0; i < g->len; i++) {
        g->whole &= seg->data[seg->hdr_len + i] == byte_at(g->seq + i);
    }
}

/** A full segment of the first stream at `seq`. */
static struct shape full(uint32_t seq)
{
    struct shape s;

    k_memset(&s, 0, sizeof(s));
    s.src = 0x0A000202u;
    s.dst = 0x0A00020Fu;
    s.sport = PORT;
    s.dport = 40000;
    s.seq = seq;
    s.ack = 77;
    s.len = MSS;
    s.window = 500;
    s.hdr_len = 32;
    s.flags = TCP_ACK;
    s.stamp = 9;
    s.ifindex = 2;
    return s;
}

/** Give the segment `s` to `tcp_join_rx`, from memory that is another frame's
 * once it returns. */
static void give(const struct shape *s)
{
    static uint8_t frames[2][60 + 2000];
    static int depth;
    uint8_t *data = frames[depth];
    struct tcp_seg seg;
    uint32_t i;

    k_memset(data, 0, 60);
    write16be(data, s->sport);
    write16be(data + 2, s->dport);
    write32be(data + 4, s->seq);
    write32be(data + 8, s->ack);
    data[12] = (uint8_t)(s->hdr_len / 4u << 4);
    data[13] = s->flags;
    write16be(data + 14, s->window);
    if (s->hdr_len == 32) {
        data[20] = data[21] = 1;
        data[22] = 8;
        data[23] = 10;
        write32be(data + 24, s->stamp);
        write32be(data + 28, 5);
    }
    for (i = 0; i < s->len; i++) {
        data[s->hdr_len + i] = byte_at(s->seq + i);
    }
    k_memset(&seg, 0, sizeof(seg));
    seg.src_ip = address(s->src, s->v6);
    seg.dst_ip = address(s->dst, s->v6);
    seg.src_port = s->sport;
    seg.dst_port = s->dport;
    seg.data = data;
    seg.len = (uint16_t)(s->hdr_len + s->len);
    seg.hdr_len = s->hdr_len;
    seg.segs = 1;
    seg.size = s->len;
    ip_ns = s->ns;
    ip_rx_mark = s->mark;
    ip_rx_ifindex = s->ifindex;
    depth++;
    tcp_join_rx(&seg);
    depth--;
    k_memset(data, 0xEE, sizeof(frames[0]));
}

/** Give `n` full segments of the first stream from `seq` on, and return the
 * number after the last. */
static uint32_t give_full(uint32_t seq, unsigned n)
{
    for (; n > 0; n--, seq += MSS) {
        struct shape s = full(seq);

        give(&s);
    }
    return seq;
}

/** Whether TCP's `i`th segment is `len` bytes of a stream from `seq` on, whole,
 * for `segs` of the network's. */
static int is(unsigned i, uint32_t seq, uint32_t len, unsigned segs)
{
    return i < n_got && got[i].seq == seq && got[i].len == len && got[i].segs == segs &&
           got[i].whole;
}

/** What joins: a run of full segments, and the shorter or pushed one that ends
 * it, across the wrap of the sequence numbers too. */
static void joined_rows(void)
{
    struct shape s;
    uint32_t next;

    n_got = 0;
    tcp_join_begin();
    next = give_full(0xFFFFFFFFu - 2u * MSS, 5);
    CHECK("five full segments are held", n_got == 0);
    tcp_join_end();
    CHECK("the pass's end gives them as one", n_got == 1 && is(0, next - 5u * MSS, 5u * MSS, 5));
    CHECK("whose size is a segment's", got[0].size == MSS);
    CHECK("whose header is the first's", got[0].flags == TCP_ACK && got[0].stamp == 9);

    n_got = 0;
    tcp_join_begin();
    s = full(give_full(1000, 2));
    s.flags = TCP_ACK | TCP_PSH;
    give(&s);
    CHECK("a pushed segment ends the run", n_got == 1 && is(0, 1000, 3u * MSS, 3));
    CHECK("which is pushed", got[0].flags == (TCP_ACK | TCP_PSH));
    s = full(give_full(9000, 2));
    s.len = 100;
    give(&s);
    CHECK("a shorter one ends it too", n_got == 2 && is(1, 9000, 2u * MSS + 100u, 3));
    tcp_join_end();
    CHECK("and nothing is left", n_got == 2);
}

/** What does not wait: a segment outside a pass, one that ends a write alone,
 * and a segment without data. */
static void at_once_rows(void)
{
    struct shape s = full(1000);

    n_got = 0;
    give(&s);
    CHECK("outside a pass a segment is taken at once", n_got == 1 && is(0, 1000, MSS, 1));
    tcp_join_begin();
    s.flags = TCP_ACK | TCP_PSH;
    give(&s);
    CHECK("a pushed segment alone is taken at once", n_got == 2 && is(1, 1000, MSS, 1));
    s = full(1000);
    s.len = 0;
    give(&s);
    CHECK("so is an acknowledgement alone", n_got == 3 && is(2, 1000, 0, 1));
    tcp_join_end();
    tcp_join_end();
    CHECK("an end without a pass does nothing", n_got == 3);
    give(&s);
    CHECK("the pass is over", n_got == 4);
}

/* What may differ in the second of two segments, and how: each keeps the two
 * apart. */
enum differs {
    GAP,
    AGAIN,
    LONGER,
    NO_DATA,
    ACK_NUMBER,
    WINDOW,
    STAMP,
    NO_STAMP,
    MARK,
    FIN,
    URGENT,
    RESET,
    SYN,
    NO_ACK,
    ECN_ECHO,
    ECN_REDUCED,
    DIFFERS
};

/** Two segments that differ in one field reach TCP as they came, the first
 * before the second. */
static void apart_rows(void)
{
    static const char *const names[DIFFERS] = {"a gap before it",
                                               "data sent again",
                                               "more data than the first",
                                               "no data",
                                               "another acknowledgement",
                                               "another window",
                                               "another timestamp",
                                               "no timestamp",
                                               "another mark",
                                               "FIN",
                                               "URG",
                                               "RST",
                                               "SYN",
                                               "no ACK",
                                               "ECE",
                                               "CWR"};
    static const uint8_t flags[DIFFERS - FIN] = {
        TCP_ACK | TCP_FIN, TCP_ACK | TCP_URG, TCP_ACK | TCP_RST, TCP_ACK | TCP_SYN, 0,
        TCP_ACK | 0x40,    TCP_ACK | 0x80};
    unsigned d;

    for (d = 0; d < DIFFERS; d++) {
        struct shape a = full(5000), b = full(5000 + MSS);

        b.seq += d == GAP ? 1u : d == AGAIN ? 0u - MSS : 0u;
        b.len = (uint16_t)(d == LONGER ? MSS + 1u : d == NO_DATA ? 0u : MSS);
        b.ack += d == ACK_NUMBER;
        b.window = (uint16_t)(b.window + (d == WINDOW));
        b.stamp += d == STAMP;
        b.hdr_len = d == NO_STAMP ? 20 : 32;
        b.mark = d == MARK;
        b.flags = d >= FIN ? flags[d - FIN] : b.flags;
        n_got = 0;
        tcp_join_begin();
        give(&a);
        give(&b);
        tcp_join_end();
        if (n_got != 2 || !is(0, 5000, MSS, 1) || !is(1, b.seq, b.len, 1) ||
            got[1].flags != b.flags || got[1].mark != b.mark || got[0].mark != 0) {
            printf("  FAIL: joined, or out of order, with %s\n", names[d]);
            fails++;
        }
    }
}

/** Streams that differ in an address, a port, the card or the network namespace
 * alone are held side by side, and each gets the context it came in. */
static void stream_rows(void)
{
    static const char here[2]; /* two addresses that stand for namespaces */
    struct shape s[6];
    unsigned i, round;
    uint32_t mark = 0;

    for (i = 0; i < 6; i++) {
        s[i] = full(1000);
        s[i].mark = 100 + i;
    }
    s[1].src++;
    s[2].sport++;
    s[3].ifindex++;
    s[4].ns = (const struct netns *)(const void *)&here[1];
    s[5].dst++;
    n_got = 0;
    tcp_join_begin();
    for (round = 0; round < 3; round++) {
        for (i = 0; i < 6; i++) {
            give(&s[i]);
            s[i].seq += MSS;
        }
    }
    CHECK("six streams are held side by side", n_got == 0);
    ip_ns = (const struct netns *)(const void *)&here[0];
    ip_rx_mark = 7;
    ip_rx_ifindex = 8;
    tcp_join_end();
    CHECK("the caller's context is put back",
          ip_ns == (const struct netns *)(const void *)&here[0] && ip_rx_mark == 7 &&
              ip_rx_ifindex == 8);
    CHECK("each is one segment", n_got == 6);
    for (i = 0; i < n_got && i < 6; i++) {
        CHECK("whole", is(i, 1000, 3u * MSS, 3));
        CHECK("with its card and namespace", got[i].ifindex == (got[i].mark == 103 ? 3 : 2) &&
                                                 (got[i].ns != NULL) == (got[i].mark == 104));
        mark += got[i].mark;
    }
    CHECK("each stream once", mark == 615);
}

/** More streams than there are places: the bytes of each arrive in order. */
static void many_rows(void)
{
    struct shape s[20];
    unsigned i, round, total = 0;
    uint32_t next[20];

    for (i = 0; i < 20; i++) {
        s[i] = full(1000);
        s[i].dport = (uint16_t)(40000 + i);
        next[i] = 1000;
    }
    n_got = 0;
    tcp_join_begin();
    for (round = 0; round < 3; round++) {
        for (i = 0; i < 20; i++) {
            give(&s[i]);
            s[i].seq += MSS;
        }
    }
    tcp_join_end();
    for (i = 0; i < n_got; i++) {
        unsigned at = got[i].dport - 40000u;

        CHECK("a stream's data stays in order", got[i].seq == next[at] && got[i].whole);
        next[at] += got[i].len;
        total += got[i].segs;
    }
    CHECK("every segment of twenty streams arrives", total == 60);
}

/** A run joins while it makes a datagram of at most 65535 bytes with its IP
 * header, as on Linux, and the byte after that begins the next segment. */
static void longest_rows(void)
{
    unsigned v6, over;

    for (v6 = 0; v6 < 2; v6++) {
        for (over = 0; over < 2; over++) {
            uint32_t room = 65535u - (v6 ? 40u : 20u) - 32u, seq = 1000;
            struct shape s;

            n_got = 0;
            tcp_join_begin();
            while (room >= MSS) {
                s = full(seq);
                s.v6 = (int)v6;
                give(&s);
                seq += MSS;
                room -= MSS;
            }
            s = full(seq);
            s.v6 = (int)v6;
            s.len = (uint16_t)(room + over);
            give(&s);
            CHECK("45 segments and the rest of 65535 bytes are one",
                  over || (n_got == 1 && is(0, 1000, 45u * MSS + s.len, 46)));
            tcp_join_end();
            CHECK("a byte more is a segment of its own",
                  !over || (n_got == 2 && is(0, 1000, 45u * MSS, 45) && is(1, seq, s.len, 1)));
        }
    }
}

/** A run longer than a buffer is two, with no byte lost between them. */
static void long_rows(void)
{
    uint32_t seq = 1000, next = 1000;
    unsigned i, segs = 0;

    n_got = 0;
    tcp_join_begin();
    seq = give_full(seq, 60);
    tcp_join_end();
    CHECK("sixty segments are two", n_got == 2);
    for (i = 0; i < n_got; i++) {
        CHECK("each run follows the last", got[i].seq == next && got[i].whole);
        next += got[i].len;
        segs += got[i].segs;
    }
    CHECK("and nothing is lost", next == seq && segs == 60);
}

/** A segment TCP's answer brings back while it reads a joined one, inside the
 * pass, is taken at once and leaves the bytes TCP is reading alone. */
static void answer_rows(void)
{
    struct shape back = full(50000), last;

    back.dport = 41000;
    n_got = 0;
    tcp_join_begin();
    last = full(give_full(1000, 2));
    last.flags = TCP_ACK | TCP_PSH;
    answer = &back;
    give(&last);
    CHECK("the answer is taken at once", n_got == 2 && is(1, 50000, MSS, 1));
    CHECK("and the joined segment is whole", is(0, 1000, 3u * MSS, 3));
    tcp_join_end();
    CHECK("and nothing is left", n_got == 2);
}

/** Without memory for a buffer, which is asked for once in a pass, each segment
 * is taken as it comes. The first row to run, since a buffer is kept. */
static void memory_rows(void)
{
    n_got = 0;
    kheap_host_pages_left = 0;
    tcp_join_begin();
    give_full(1000, 1);
    CHECK("a segment that finds no memory is taken at once", n_got == 1 && is(0, 1000, MSS, 1));
    kheap_host_pages_left = -1;
    give_full(1000 + MSS, 2);
    CHECK("the heap is not asked again in the pass", n_got == 3 && is(2, 1000 + 2u * MSS, MSS, 1));
    tcp_join_end();
    tcp_join_begin();
    give_full(1000, 2);
    CHECK("it is in the next", n_got == 3);
    tcp_join_end();
    CHECK("whose segments are joined", n_got == 4 && is(3, 1000, 2u * MSS, 2));
}

/** Run every row; the exit status says whether all passed. */
int main(void)
{
    memory_rows();
    joined_rows();
    at_once_rows();
    apart_rows();
    stream_rows();
    many_rows();
    longest_rows();
    long_rows();
    answer_rows();
    printf("tcpjoin-hosttest: result: %s: %d failures\n", fails ? "fail" : "pass", fails);
    return fails != 0;
}
