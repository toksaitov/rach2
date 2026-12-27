/*
 * tcpjoin.c: the joining of the segments of a stream that a card received
 * together into one, for which TCP takes the socket, wakes the reader and
 * acknowledges once.
 *
 * It stands at TCP's entrance, where Linux's GRO stands at the driver's, so
 * that a packet socket, a bridge, nftables and the forwarding see each frame as
 * it was on the wire, and each segment's checksum is judged before it is
 * joined. The data is copied, so that the driver has its buffer back when the
 * frame has been handed up.
 */
#include "tcpjoin.h"

#include "../../arch/arch.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../core/byteorder.h"
#include "../ip/ip.h"
#include "../ip6/ip6.h"
#include "../net.h"
#include "../socket/socket.h"
#include "tcp.h"

/* The streams a processor holds at once, as many as a hash bucket of Linux's
 * (MAX_GRO_SKBS); the most bytes of a joined segment and the IP header before
 * it, as skb_gro_receive keeps them below GRO_LEGACY_MAX_SIZE; and the pages of
 * a buffer that holds as many. */
#define JOIN_STREAMS 8
#define JOIN_BYTES   65535u
#define JOIN_PAGES   (JOIN_BYTES / PAGE_SIZE + 1u)

/* A stream's segments held as one, none while `seg.segs` is 0: `seg`, whose
 * bytes are in `buf`, what the network layer said of each, and the sequence
 * number after the last. `buf`, taken at the first use, is kept. */
struct join {
    struct tcp_seg seg;
    const struct netns *ns;
    uint32_t mark;
    int ifindex;
    uint32_t next;
    uint8_t *buf;
};

/* What a processor holds: `open` inside a pass, the streams in `used` of the
 * places, the place emptied last for a stream that found none free, and
 * whether the heap has refused a buffer in this pass. */
struct joins {
    int open, used, last, refused;
    struct join stream[JOIN_STREAMS];
};

static struct joins joins[NR_CPUS];

/**
 * Give TCP what `j` holds, with what the network layer said of it, and free the
 * place. No segment is held meanwhile, since one that TCP's answer brings back
 * through the loopback could take the place whose bytes TCP is reading.
 */
static void join_flush(struct joins *js, struct join *j)
{
    const struct netns *ns = ip_ns;
    uint32_t mark = ip_rx_mark;
    int ifindex = ip_rx_ifindex, open = js->open;
    struct tcp_seg seg = j->seg;

    j->seg.segs = 0;
    js->used--;
    js->open = 0;
    ip_ns = j->ns;
    ip_rx_mark = j->mark;
    ip_rx_ifindex = j->ifindex;
    tcp_rx_seg(&seg);
    ip_ns = ns;
    ip_rx_mark = mark;
    ip_rx_ifindex = ifindex;
    js->open = open;
}

/** The place that holds the stream of `seg`, or NULL. */
static struct join *join_find(struct joins *js, const struct tcp_seg *seg)
{
    int i, left = js->used;

    for (i = 0; left > 0; i++) {
        struct join *j = &js->stream[i];

        if (j->seg.segs == 0) {
            continue;
        }
        left--;
        if (j->seg.src_port == seg->src_port && j->seg.dst_port == seg->dst_port &&
            net_addr_equal(j->seg.src_ip, seg->src_ip) &&
            net_addr_equal(j->seg.dst_ip, seg->dst_ip) && j->ns == ip_ns &&
            j->ifindex == ip_rx_ifindex) {
            return j;
        }
    }
    return NULL;
}

/** The most bytes a joined segment of the stream of `seg` may have, its header
 * among them: what an IP header without options leaves of JOIN_BYTES. */
static uint32_t join_room(const struct tcp_seg *seg)
{
    return JOIN_BYTES - (seg->dst_ip.family == AF_INET6 ? IP6_HDR_SIZE : IP_HDR_SIZE);
}

/** Whether `seg`, of the stream `j` holds and with `len` bytes of data, may be
 * joined to it (`tcp_join_rx`). */
static int join_fits(const struct join *j, const struct tcp_seg *seg, uint32_t len)
{
    const uint8_t *a = j->seg.data, *b = seg->data;

    return read32be(b + 4) == j->next && len <= j->seg.size && j->seg.len + len <= join_room(seg) &&
           j->mark == ip_rx_mark && seg->hdr_len == j->seg.hdr_len &&
           read32be(b + 8) == read32be(a + 8) && read16be(b + 14) == read16be(a + 14) &&
           k_bytes_same((const char *)a + TCP_HDR_SIZE, (const char *)b + TCP_HDR_SIZE,
                        seg->hdr_len - (size_t)TCP_HDR_SIZE);
}

/** A free place with a buffer, one emptied when all are taken, or NULL when the
 * heap has no buffer for it, which it is asked for once in a pass. */
static struct join *join_place(struct joins *js)
{
    struct join *j;
    int i = 0;

    if (js->used == JOIN_STREAMS) {
        js->last = (js->last + 1) % JOIN_STREAMS;
        join_flush(js, &js->stream[js->last]);
    }
    while (js->stream[i].seg.segs != 0) {
        i++;
    }
    j = &js->stream[i];
    if (!j->buf && !js->refused) {
        j->buf = kalloc_pages_try(JOIN_PAGES, NULL);
        js->refused = j->buf == NULL;
    }
    return j->buf ? j : NULL;
}

void tcp_join_rx(struct tcp_seg *seg)
{
    struct joins *js = &joins[arch_cpu_id()];
    uint32_t len = (uint32_t)(seg->len - seg->hdr_len);
    uint8_t flags = seg->data[13];
    int joins_on = len > 0 && (flags & ~TCP_PSH) == TCP_ACK;
    struct join *j = join_find(js, seg);

    if (j && joins_on && join_fits(j, seg, len)) {
        k_memcpy(j->buf + j->seg.len, seg->data + seg->hdr_len, len);
        j->buf[13] |= flags;
        j->seg.len = (uint16_t)(j->seg.len + len);
        j->seg.segs++;
        j->next += len;
        if ((flags & TCP_PSH) || len < j->seg.size) {
            join_flush(js, j);
        }
        return;
    }
    if (j) {
        join_flush(js, j);
    }
    if (js->open && joins_on && !(flags & TCP_PSH) && seg->len <= join_room(seg) &&
        (j = join_place(js)) != NULL) {
        j->seg = *seg;
        j->seg.data = k_memcpy(j->buf, seg->data, seg->len);
        j->ns = ip_ns;
        j->mark = ip_rx_mark;
        j->ifindex = ip_rx_ifindex;
        j->next = read32be(seg->data + 4) + len;
        js->used++;
        return;
    }
    tcp_rx_seg(seg);
}

void tcp_join_begin(void)
{
    joins[arch_cpu_id()].open = 1;
}

void tcp_join_end(void)
{
    struct joins *js = &joins[arch_cpu_id()];
    int i;

    js->open = 0;
    js->refused = 0;
    for (i = 0; js->used > 0; i++) {
        if (js->stream[i].seg.segs != 0) {
            join_flush(js, &js->stream[i]);
        }
    }
}
