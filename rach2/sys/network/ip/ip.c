/*
 * ip.c: the IPv4 layer, as ip.h describes it: the checks of a received
 * datagram, the transmit, its choice of interface and its fragments, the
 * datagrams held for ARP, and the loopback backlog; ipfrag.c reassembles. The
 * 20-byte header has the source and destination addresses, the protocol number,
 * a TTL, and a one's complement checksum over the header, its multi-byte fields
 * big-endian.
 */

#include "../../svctimer.h"
#include "../../hrtimer.h"
#include "../../klog.h"
#include "../../lib/lockdep.h"
#include "../../lib/kerrno.h"
#include "ip.h"
#include "icmp.h"
#include "../udp/udp.h"
#include "../tcp/tcp.h"
#include "../arp/arp.h"
#include "../core/byteorder.h"
#include "../core/rxblock.h"
#include "../socket/socket.h"
#include "../ethernet/ethernet.h"
#include "../driver/netdev.h"
#include "../socket/raw.h"
#include "../ip6/ip6.h"
#include "../net.h"
#include "../net_hook.h"
#include "../conntrack/conntrack.h"
#include "../netconf.h"
#include "../../proc/ns.h"
#include "../../proc/process.h"
#include "../../proc/sched.h"
#include "../../panic.h"
#include "../../proc/smp.h"
#include "../../serial.h"
#include "../../lib/kstring.h"
#include "../../lib/refcount.h"
#include "../../mm/kheap.h"
#include "../../proc/refusal.h"
#include "../../timer.h"

/* Four bytes of a packet, which lie at any address. */
struct ip_word {
    uint32_t v;
} __attribute__((packed));

/**
 * The sum of the 16-bit words is the same in either order of their bytes, but
 * for the order of its own, since a carry out of one byte goes into the other
 * (RFC 1071, section 2). So the words are added four bytes at a time as the
 * processor reads them, into 64 bits, which 65535 bytes cannot overflow, and
 * the sum's halves are folded together and its bytes exchanged at the end.
 */
uint16_t ip_checksum(const uint8_t *buf, uint16_t len)
{
    const struct ip_word *w = (const struct ip_word *)(const void *)buf;
    uint32_t left = len, low, high;
    uint64_t sum = 0;

    for (; left >= 32u; left -= 32u, w += 8) {
        sum += ((uint64_t)w[0].v + w[1].v) + ((uint64_t)w[2].v + w[3].v);
        sum += ((uint64_t)w[4].v + w[5].v) + ((uint64_t)w[6].v + w[7].v);
    }
    for (; left >= 4u; left -= 4u, w++) {
        sum += w->v;
    }
    buf = (const uint8_t *)w;
    if (left & 2u) {
        sum += (uint32_t)buf[0] | (uint32_t)buf[1] << 8;
        buf += 2;
    }
    if (left & 1u) {
        sum += buf[0];
    }
    low = (uint32_t)(sum & 0xFFFFFFFFu);
    high = (uint32_t)(sum >> 32);
    low = (low & 0xFFFFu) + (low >> 16) + (high & 0xFFFFu) + (high >> 16);
    while (low >> 16) {
        low = (low & 0xFFFFu) + (low >> 16);
    }
    low = ~low;
    return (uint16_t)((low & 0xFFu) << 8 | (low >> 8 & 0xFFu));
}

/**
 * Run the packet hooks of `point` (net_hook.h) on the received datagram of
 * `*len` bytes at `*data`, with the packet mark `*mark`, which a hook may
 * replace with its own copy and its own mark. Returns whether the datagram
 * goes on.
 */
static int ip_hooks_rx(int point, const uint8_t **data, uint16_t *len, uint32_t *mark,
                       struct ct_path *ct)
{
    struct net_pkt pkt;

    pkt.data = *data;
    pkt.len = *len;
    pkt.room = 0xFFFFu;
    pkt.in = ip_rx_ifindex;
    pkt.out = 0;
    pkt.mark = *mark;
    pkt.ct = ct;
    pkt.ns = ip_ns;
    if (net_hook_run(NET_HOOK_IPV4, point, &pkt) != NET_ACCEPT) {
        return 0;
    }
    *data = pkt.data;
    *len = (uint16_t)pkt.len;
    *mark = pkt.mark;
    return 1;
}

/** Route a received datagram that is destined for another machine. */
static void ip_forward(const uint8_t *data, uint16_t len, uint32_t mark, struct ct_path *ct);

/** Pass one whole datagram through the input hooks to its protocol. */
static void ip_deliver_path(const uint8_t *data, uint16_t len, int to_broadcast,
                            struct ct_path *ct);

/**
 * A broadcast is given to UDP and to nothing else: a DHCP server may answer
 * a machine that has no address yet by broadcast, and a renewal's refusal
 * arrives as one. Answering a broadcast echo request would make this machine
 * one of the many that reply to one packet, at whatever address the sender
 * claimed, and a broadcast TCP segment is not a connection anyone opened.
 *
 * A datagram from the wire whose source is an address of this machine, in
 * 127/8 or a group is a martian, a spoof no peer sends, and is dropped before
 * any reply can be steered onto the loopback backlog, sent with a loopback
 * source or sent to a group. A datagram to a group is dropped, since no
 * socket here can join one. A datagram on the loopback backlog has this
 * machine's source by design, so the check depends on the path the datagram
 * came by and not on its source. One from the wire to 127/8 is dropped too,
 * so that a socket bound to 127.0.0.1 is reachable from this machine alone.
 * A fragment is judged by the same checks as a whole datagram, each by its
 * own header, before it is kept.
 */
void ip_rx(const uint8_t *data, uint16_t len, int from_loopback)
{
    uint8_t ihl, proto;
    uint16_t total_len, hdr_len;
    uint32_t src_ip, dst_ip, mark = from_loopback ? ip_rx_mark : 0;
    int to_broadcast;
    struct ct_path ct = {0};

    net_assert_held();
    net_mib.ip_in_receives++;
    if (len < IP_HDR_SIZE) {
        net_mib.ip_in_hdr_errors++;
        return;
    }

    if ((data[0] >> 4) != 4) {
        net_mib.ip_in_hdr_errors++;
        return;
    }

    /* IHL counts 32-bit words; 5, 20 bytes, is a header with no options. */
    ihl = data[0] & 0x0F;
    hdr_len = (uint16_t)(ihl * 4);
    if (hdr_len < IP_HDR_SIZE || hdr_len > len) {
        net_mib.ip_in_hdr_errors++;
        return;
    }

    total_len = read16be(data + 2);
    if (total_len > len || total_len < hdr_len) {
        net_mib.ip_in_hdr_errors++;
        return;
    }

    if (ip_checksum(data, hdr_len) != 0) {
        net_mib.ip_in_hdr_errors++;
        return;
    }
    ct.looped = from_loopback;
    ct.own = rx_block_bytes(data);
    if (!ip_hooks_rx(NET_HOOK_PRE_ROUTING, &data, &total_len, &mark, &ct)) {
        goto done;
    }
    ip_rx_mark = mark;
    hdr_len = (uint16_t)((data[0] & 0x0F) * 4);

    dst_ip = read32be(data + 16);
    to_broadcast = netdev_is_broadcast(dst_ip);
    if (!netdev_owns(dst_ip) && !to_broadcast && !(from_loopback && IP_IS_LOOPBACK(dst_ip))) {
        if (IP_IS_MULTICAST(dst_ip)) {
            /* a group no socket here can join */
        } else if (!from_loopback) {
            ip_forward(data, total_len, mark, &ct);
        } else {
            net_mib.ip_in_addr_errors++;
        }
        goto done;
    }

    src_ip = read32be(data + 12);

    if (!from_loopback &&
        (netdev_owns(src_ip) || IP_IS_LOOPBACK(src_ip) || IP_IS_MULTICAST(src_ip))) {
        net_mib.ip_in_addr_errors++;
        goto done;
    }

    proto = data[9];

    if (to_broadcast && proto != IP_PROTO_UDP) {
        net_mib.ip_in_discards++;
        goto done;
    }

    if (read16be(data + 6) & (IP_MF | IP_FRAG_OFFSET)) {
        ip_frag_input(data, total_len, hdr_len, to_broadcast);
        goto done;
    }
    ip_deliver_path(data, total_len, to_broadcast, &ct);
done:
    kfree(ct.rewrite);
}

void ip_deliver(const uint8_t *data, uint16_t total_len, int to_broadcast)
{
    struct ct_path ct = {0};

    ct.looped = ip_rx_ifindex == 0;
    ct.own = rx_block_bytes(data);
    ip_deliver_path(data, total_len, to_broadcast, &ct);
    kfree(ct.rewrite);
}

/** Pass one whole datagram through the input hooks to its protocol. */
static void ip_deliver_path(const uint8_t *data, uint16_t total_len, int to_broadcast,
                            struct ct_path *ct)
{
    uint16_t hdr_len;
    uint32_t src_ip, dst_ip;
    uint8_t proto;
    uint32_t mark = ip_rx_mark;
    int raw;

    if (!ip_hooks_rx(NET_HOOK_LOCAL_IN, &data, &total_len, &mark, ct)) {
        return;
    }
    ip_rx_mark = mark;
    hdr_len = (uint16_t)((data[0] & 0x0F) * 4);
    src_ip = read32be(data + 12);
    dst_ip = read32be(data + 16);
    proto = data[9];

    raw = raw_rx(proto, data, total_len);

    switch (proto) {
    case IP_PROTO_ICMP:
        net_mib.ip_in_delivers++;
        icmp_rx(src_ip, dst_ip, data[8], data + hdr_len, (uint16_t)(total_len - hdr_len));
        break;
    case IP_PROTO_UDP:
        net_mib.ip_in_delivers++;
        if (udp_rx(data, data + hdr_len, (uint16_t)(total_len - hdr_len)) != 0 && !to_broadcast) {
            icmp_unreachable(data, total_len, ICMP_PORT_UNREACH);
        }
        break;
    case IP_PROTO_TCP:
        net_mib.ip_in_delivers++;
        tcp_rx(src_ip, dst_ip, data + hdr_len, (uint16_t)(total_len - hdr_len));
        break;
    default:
        if (raw) {
            net_mib.ip_in_delivers++;
        } else {
            net_mib.ip_in_unknown_protos++;
        }
        break;
    }
}

/* The datagrams without DF sent, which number them. */
static volatile unsigned int ip_id_counter;

/**
 * The identification of a datagram about to be sent with the flags `frag`.
 * One that may be cut takes the next of the machine's, so that no two
 * processors give one number to datagrams whose fragments could meet. One with
 * DF is never put together again, and takes the next of its processor's, which
 * no other writes, as Linux's ip_select_ident_segs keeps to the socket for it
 * and goes to a shared table for the others (include/net/ip.h:564-583 in
 * 6.18.67).
 */
static uint16_t ip_next_id(uint16_t frag)
{
    if (frag & IP_DF) {
        return ip_tx_here()->id++;
    }
    return (uint16_t)ref_add(&ip_id_counter, 1u);
}

/* The datagram, or the fragment, being sent: one frame's payload, a buffer
 * for each processor, so that two sends need not share one. */
static uint8_t ip_tx_bufs[NR_CPUS][ETH_MTU];
#define ip_tx_buf (ip_tx_bufs[arch_cpu_id()])

/* The fragment being sent of a held datagram whose hop's address came. */
static uint8_t ip_hold_frag_buf[ETH_MTU];

/* Datagrams that wait for their next hop's hardware address, as Linux's
 * neighbour queue keeps them, so that the first datagram to a host not yet in
 * the ARP cache leaves when the reply comes and is not lost: a ping's first
 * request, a connect's SYN. A datagram past the MTU is held whole, before
 * fragmentation, and cut into fragments of `mtu` bytes when it leaves, so
 * that the 119 fragments of the largest at 576 bytes take one slot and no
 * fragment of it can put out another. The card's MTU may fall while a
 * datagram waits, as when its device is bound again with a smaller limit;
 * the datagram then leaves in fragments of the card's MTU, as Linux's
 * ip_finish_output cuts what the route's MTU no longer passes, unless it may
 * not be cut, its sender having forbidden fragments or it being forwarded
 * with DF, when it is dropped, counted in FragFails and answered with
 * fragmentation needed, as Linux's ip_fragment answers it. A held datagram
 * is a copy on the heap, its header included, freed when it leaves or is
 * dropped; a slot is free when its length is 0.
 *
 * The datagrams that wait for one hop share its search, which each of their
 * slots has a copy of, so that the search goes on while any of them waits:
 * the requests sent, IP_HOLD_PROBES at most, IP_HOLD_STEP ticks apart,
 * Linux's mcast_solicit and retrans_time, and the tick of its next step.
 * When no answer came to the last request, the search has failed, and
 * `ip_hold_step` drops every datagram that waited for it and tells its
 * source. */
#define IP_HOLD_SLOTS  64
#define IP_HOLD_PROBES 3
#define IP_HOLD_STEP   MS_TO_TICKS(1000)
static struct ip_hold {
    struct netdev *out;
    uint32_t hop;
    uint32_t since; /* the tick it was put in */
    uint32_t due;   /* the tick of its search's next step */
    uint8_t probes; /* the requests its search has sent */
    uint16_t len;
    uint32_t mtu;      /* the most its fragments may be, 0 when it may not be cut */
    uint8_t *datagram; /* `rx_held_alloc`'s */
    uint8_t *frames;   /* for one past `mtu`, the blocks its fragments are queued
                          in when no other can be had then, else NULL */
} ip_hold[IP_HOLD_SLOTS];

/* The timer of the searches, started for the next step of any. */
static void ip_hold_step(void);
static struct svc_timer ip_hold_timer = NET_TIMER_INIT(ip_hold_step);

static int ip_fragment_to(struct netdev *out, const uint8_t *mac, const uint8_t *hdr,
                          const uint8_t *payload, uint16_t plen, uint32_t mtu, uint8_t *buf);

/** Take the datagram held in `h` out of its slot, which is free then. */
static struct ip_hold ip_hold_take(struct ip_hold *h)
{
    struct ip_hold was = *h;

    h->datagram = 0;
    h->frames = 0;
    h->len = 0;
    return was;
}

/** Free the datagram held in `h` and free the slot. */
static void ip_hold_free(struct ip_hold *h)
{
    struct ip_hold was = ip_hold_take(h);

    rx_held_free(was.datagram);
    rx_list_free(was.frames);
}

/* The most payload that a fragment of at most `mtu` bytes carries after a
 * header of `hlen`, a multiple of 8. */
#define IP_FRAG_UNIT(mtu, hlen) (((mtu) - (hlen)) & ~7u)

/** The slot of a datagram that waits for `hop` on `out`, whose search is
 * every such datagram's, or NULL when none waits. */
static struct ip_hold *ip_hold_of(const struct netdev *out, uint32_t hop)
{
    int i;

    for (i = 0; i < IP_HOLD_SLOTS; i++) {
        if (ip_hold[i].len != 0 && ip_hold[i].out == out && ip_hold[i].hop == hop) {
            return &ip_hold[i];
        }
    }
    return 0;
}

/**
 * Keep the datagram of the IP header `hdr`, of the length its IHL gives,
 * and `plen` bytes at `payload` for `hop` on `out`, in a free slot, or in
 * place of the one held longest when none is free, which counts in
 * `arp_stats` as `unres_discards`; `mtu` is the most its fragments may be
 * when it leaves, or 0 for one that may not be cut. The first datagram to
 * wait for `hop` starts its search with an ARP request, and a later one
 * joins the search under way and asks nothing, as Linux's
 * __neigh_event_send does. Returns 0, or -ENOBUFS for a datagram no memory
 * holds, which is dropped.
 */
static int ip_hold_put(struct netdev *out, uint32_t hop, const uint8_t *hdr, const uint8_t *payload,
                       uint16_t plen, uint32_t mtu)
{
    uint16_t hlen = (uint16_t)((hdr[0] & 0x0F) * 4);
    uint16_t len = (uint16_t)(hlen + plen);
    uint8_t *copy = rx_held_alloc(len), *frames = 0;
    const struct ip_hold *search = ip_hold_of(out, hop);
    uint32_t now = (uint32_t)kernel_ticks, due = search ? search->due : now + IP_HOLD_STEP;
    uint8_t probes = search ? search->probes : 1;
    struct ip_hold *h = &ip_hold[0];
    int i;

    if (copy && mtu && len > mtu) {
        uint32_t unit = IP_FRAG_UNIT(mtu, hlen);

        frames = rx_list_alloc(RX_HELD_HEAD + mtu, (plen + unit - 1u) / unit);
        if (!frames) {
            rx_held_free(copy);
            copy = 0;
        }
    }
    if (!copy) {
        net_mib.ip_out_discards++;
        return call_refused_note(-ENOBUFS);
    }
    for (i = 0; i < IP_HOLD_SLOTS; i++) {
        struct ip_hold *c = &ip_hold[i];

        if (c->len == 0) {
            h = c;
            break;
        }
        if ((int32_t)(c->since - h->since) < 0) {
            h = c;
        }
    }
    if (h->len != 0) {
        arp_stats.unres_discards++;
    }
    ip_hold_free(h);
    k_memcpy(copy, hdr, hlen);
    k_memcpy(copy + hlen, payload, plen);
    h->out = out;
    h->hop = hop;
    h->since = now;
    h->due = due;
    h->probes = probes;
    h->len = len;
    h->mtu = mtu;
    h->datagram = copy;
    h->frames = frames;
    svc_timer_by(&ip_hold_timer, due);
    if (!search) {
        arp_request(out, hop);
    }
    return 0;
}

/** Send the held datagram `h`, taken out of its slot, by `nd` to `mac`, as
 * `ip_hold_resolved` says, and free it. The answer that brings it here may be
 * delivered while no memory is free, so that what it leaves in is a spare block
 * of the send. */
static void ip_hold_send(struct netdev *nd, const uint8_t *mac, const struct ip_hold *h)
{
    uint32_t cut = h->mtu && h->mtu < nd->mtu ? h->mtu : nd->mtu;
    const struct netns *was = ip_ns;
    struct rx_blocks outer;

    if (h->len <= cut) {
        rx_held_begin(&outer, h->datagram, h->len, 0, 0);
        ethernet_tx(nd, mac, ETH_TYPE_IP, h->datagram, h->len);
        rx_held_end(&outer);
        rx_list_free(h->frames);
        return;
    }
    if (h->frames) {
        rx_held_begin(&outer, h->datagram, h->len, h->frames, RX_HELD_HEAD + h->mtu);
    }
    if (h->mtu) {
        uint16_t hlen = (uint16_t)((h->datagram[0] & 0x0F) * 4);

        ip_fragment_to(nd, mac, h->datagram, h->datagram + hlen, (uint16_t)(h->len - hlen), cut,
                       ip_hold_frag_buf);
    } else {
        net_mib.ip_frag_fails++;
        ip_ns = nd->ns;
        icmp_frag_needed(h->datagram, h->len, cut);
        ip_ns = was;
    }
    if (h->frames) {
        rx_held_end(&outer);
    }
    rx_held_free(h->datagram);
}

/** Each datagram leaves its slot before it is sent, since the answer to one
 * may itself be held, and take the slot put in longest ago. */
void ip_hold_resolved(struct netdev *nd, uint32_t hop, const uint8_t *mac)
{
    int i;

    for (i = 0; i < IP_HOLD_SLOTS; i++) {
        struct ip_hold h;

        if (ip_hold[i].len == 0 || ip_hold[i].out != nd || ip_hold[i].hop != hop) {
            continue;
        }
        h = ip_hold_take(&ip_hold[i]);
        ip_hold_send(nd, mac, &h);
    }
}

/**
 * The search for `hop` on `out` has failed: drop each datagram that waited
 * for it and answer it with a host unreachable, in the network namespace of
 * `out`, as Linux's arp_error_report does through ipv4_link_failure. Each
 * leaves its slot first, since the error about one forwarded may itself be
 * held.
 */
static void ip_hold_fail(struct netdev *out, uint32_t hop)
{
    const struct netns *was = ip_ns;
    struct ip_hold *h;

    arp_stats.res_failed++;
    ip_ns = out->ns;
    while ((h = ip_hold_of(out, hop)) != 0 && h->probes >= IP_HOLD_PROBES) {
        struct ip_hold failed = ip_hold_take(h);

        icmp_unreachable(failed.datagram, failed.len, ICMP_HOST_UNREACH);
        ip_hold_free(&failed);
    }
    ip_ns = was;
}

/**
 * Step the searches for the next hops of held datagrams whose time has
 * come, as Linux's neigh_timer_handler does: ask again, up to three requests
 * a second apart, and a second after the last drop the datagrams that wait
 * for the hop, each answered with an ICMP host unreachable to its source
 * (`icmp_unreachable`). One this machine sent is so answered from its own
 * address to itself, round the loopback backlog, and the error reaches the
 * sending socket as one from a router does: a connect fails with
 * EHOSTUNREACH some three seconds after it began. A later datagram to the
 * hop starts a new search. A step moves the search in every slot that has a
 * copy of it, so that the slots after the first find it done, and name its
 * next time to the timer.
 */
static void ip_hold_step(void)
{
    uint32_t now = (uint32_t)kernel_ticks;
    int i, j;

    for (i = 0; i < IP_HOLD_SLOTS; i++) {
        struct netdev *out = ip_hold[i].out;
        uint32_t hop = ip_hold[i].hop;

        if (ip_hold[i].len == 0) {
            continue;
        }
        if ((int32_t)(now - ip_hold[i].due) < 0) {
            svc_timer_by(&ip_hold_timer, ip_hold[i].due);
            continue;
        }
        if (ip_hold[i].probes >= IP_HOLD_PROBES) {
            ip_hold_fail(out, hop);
            continue;
        }
        for (j = i; j < IP_HOLD_SLOTS; j++) {
            if (ip_hold[j].len != 0 && ip_hold[j].out == out && ip_hold[j].hop == hop) {
                ip_hold[j].probes++;
                ip_hold[j].due = now + IP_HOLD_STEP;
            }
        }
        svc_timer_by(&ip_hold_timer, now + IP_HOLD_STEP);
        arp_request(out, hop);
    }
}

void ip_hold_forget(struct netdev *nd)
{
    int i;

    for (i = 0; i < IP_HOLD_SLOTS; i++) {
        if (!nd || ip_hold[i].out == nd) {
            ip_hold_free(&ip_hold[i]);
        }
    }
}

/* A datagram on the loopback backlog, or a frame a veth sends its peer
 * (`ip_loop_put_frame`): a block of the heap that begins with this header and
 * has the bytes `at` bytes from its start. */
struct loop_dgram {
    struct loop_dgram *next;
    /* For a frame (`ip_loop_put_frame`), the interface that receives it,
     * which `ethernet_rx` is given it on; NULL for a datagram. */
    struct netdev *dev;
    const struct netns *ns; /* the namespace it is delivered in, `ip_ns` when put */
    int ifindex;            /* IPv6: the card it is received as by, 0 for `lo` */
    uint32_t mark;          /* its packet mark, `ip_mark` when put, which its
                               receive's hooks see */
    uint32_t len;           /* its bytes; 0 once `ip_loop_ns_gone` dropped it */
    int alone;              /* whether its delivery has the stack to itself (`loop_alone`) */
    uint32_t at;            /* where its bytes begin */
    uint32_t size;          /* the block's bytes when a keeper of the packet may
                               take it (core/rxblock.h), else 0 */
};

/* A block that a keeper may take has room for the longest record that one puts
 * at its start, a datagram socket's. */
typedef char loop_dgram_fits[sizeof(struct loop_dgram) <= RX_BLOCK_HEAD ? 1 : -1];

/*
 * The loopback backlog, one for each processor, as Linux's softnet_data: the
 * queues that loopback_xmit fills through __netif_rx (net/core/dev.c,
 * enqueue_to_backlog) and process_backlog empties. What threads on two
 * processors send themselves waits on two queues, which the two deliver beside
 * each other.
 *
 * A sender appends to the input queue. A drain (`loop_drain`), from a timer,
 * the idle wait, or the return to user mode of a thread that put a datagram
 * there (WORK_LOOP), moves the whole of it onto the process queue and delivers
 * from that, in the order sent. The datagram being delivered stays on the
 * process queue until its delivery is over, in the same bracket, so whoever has
 * the stack to itself finds every datagram on a queue (`ip_loop_dev_gone`).
 *
 * A datagram that finds more than `netdev_max_backlog` on the input queue is
 * dropped and counted, and its sender is told nothing, as loopback_xmit
 * ignores the drop; TCP sends the segment again when it finds it lost.
 *
 * `lock` guards the members up to `timer`, and `draining`. What follows that
 * is the processor's that set it, which drains the queue and which need not be
 * the queue's own: a thread that has moved takes its datagrams from the queue
 * it left them on (`loop_queue_here`).
 */
struct loop_queue {
    struct spinlock lock;
    struct loop_dgram *first, *last; /* the input queue, Linux's input_pkt_queue */
    uint32_t qlen;                   /* the datagrams on it */
    uint32_t peak;                   /* the most both queues have held at once */
    volatile uint32_t in;            /* the datagrams put since boot, modulo 2^32 */
    uint32_t left_idle;              /* those `timer` found with every processor idle */
    int armed;                       /* whether `timer` is started */
    struct hrtimer timer;            /* delivers what nobody has by the next tick */
    volatile int draining;           /* a processor drains it */
    struct loop_dgram *taken;        /* the process queue, Linux's process_queue */
    volatile uint32_t out;           /* the datagrams delivered since boot, modulo 2^32 */
};

/* Each processor's, on cache lines of its own. */
static union {
    struct loop_queue q;
    char pad[(sizeof(struct loop_queue) + 63u) / 64u * 64u];
} loop_queues[NR_CPUS] __attribute__((aligned(64)));

/* The most datagrams one turn of a drain delivers before it checks its
 * budgets, Linux's dev_rx_weight, the backlog's NAPI weight. */
#define LOOP_WEIGHT 64

/* The time in microseconds a drain keeps its bracket, for which a processor
 * that wants the stack to itself waits, and the delivery under way when it
 * ends. To let it go at every datagram cost a stream between two processors a
 * tenth of its rate. */
#define LOOP_HOLD_US 50u

int netdev_max_backlog = 1000;
int netdev_budget = 300;
int netdev_budget_usecs = 2 * 1000000 / TICK_HZ;

/* What a processor counts, as Linux's softnet_data does: the datagrams its
 * drains delivered, by who drained them (`IP_LOOP_FROM_*`), those it put on a
 * full backlog, and its drains that ended on either budget. And the queue it
 * drains now, or NULL. */
static union {
    struct {
        uint32_t delivered[3];
        uint32_t dropped;
        uint32_t squeezed;
        struct loop_queue *draining;
    } n;
    char pad[64];
} loop_softnet[NR_CPUS] __attribute__((aligned(64)));

/* Each processor's context (ip.h), on cache lines of its own. */
static union {
    struct ip_tx_context here;
    char pad[(sizeof(struct ip_tx_context) + 63u) / 64u * 64u];
} ip_tx_contexts[NR_CPUS] __attribute__((aligned(64)));

struct ip_tx_context *ip_tx_here(void)
{
    return &ip_tx_contexts[arch_cpu_id()].here;
}

/* Whether a drop has been logged. Only the first is: a line for each would
 * wrap the kernel log and lose the boot record with it. */
static int loop_drop_logged;

/** The first interface of the network namespace `ip_ns`, in the order
 * `netdev_at` lists them, or NULL. */
static struct netdev *ip_first_here(void)
{
    struct netdev *nd;
    int i;

    for (i = 0; i < netdev_count(); i++) {
        nd = netdev_at(i);
        if (nd->ns == ip_ns) {
            return nd;
        }
    }
    return 0;
}

/**
 * The interface a broadcast to `dst` leaves by, among those of `ip_ns`: the
 * card whose subnet `dst` is the broadcast address of, or the first card for
 * the limited broadcast, 255.255.255.255, which names no card, and for an
 * address no card's subnet has. The limited broadcast is judged first,
 * since it is also the subnet broadcast of a card on 128.0.0.0/1.
 */
static struct netdev *ip_broadcast_iface(uint32_t dst)
{
    int i;

    if (dst == 0xFFFFFFFFu) {
        return ip_first_here();
    }
    for (i = 0; i < netdev_count(); i++) {
        struct netdev *nd = netdev_at(i);

        int a;

        for (a = -1; a < nd->naddr2 && nd->ns == ip_ns; a++) {
            if (dst && (netdev_addr_local(nd, a, ADDR4_BROADCAST) == dst ||
                        netdev_addr_local(nd, a, ADDR4_SUBNET_BROADCAST) == dst))
                return nd;
        }
    }
    {
        struct netdev *nd = netdev_added_local(dst, NETDEV_RT_BROADCAST);
        return nd ? nd : ip_first_here();
    }
}

int ip_loop_put(const uint8_t *dgram, uint32_t total_len)
{
    return ip_loop_put_parts(dgram, total_len, 0, 0, 0);
}

int ip_loop_put_on(const uint8_t *dgram, uint32_t total_len, int ifindex)
{
    return ip_loop_put_parts(dgram, total_len, 0, 0, ifindex);
}

/** Whether `q` holds anything, the datagram being delivered included. Without
 * its lock the answer is right for what the caller has put there itself. */
static int loop_pending(const struct loop_queue *q)
{
    return q->in != q->out;
}

/** The queue on which thread `p` has work (WORK_LOOP), or NULL when it has
 * none, or all that was there has been delivered. */
static struct loop_queue *loop_queue_of(const process_t *p)
{
    struct loop_queue *q = p ? &loop_queues[p->loop_cpu].q : 0;

    return p && (p->work & WORK_LOOP) && loop_pending(q) ? q : 0;
}

/** The queue for a datagram sent now: that which this processor drains, whose
 * deliveries send it; else that on which the current thread's earlier ones
 * wait, though it has moved since, so that what one thread sends stays in
 * order; else this processor's. Interrupts are off. */
static struct loop_queue *loop_queue_here(void)
{
    struct loop_queue *q = loop_softnet[arch_cpu_id()].n.draining;

    if (!q) {
        q = loop_queue_of(current_proc);
    }
    return q ? q : &loop_queues[arch_cpu_id()].q;
}

/** Leave `q` to whoever comes first: the return to user mode of the thread `p`,
 * unless it is NULL, or the queue's timer at the next tick, since the thread
 * may sleep before it returns. The caller holds the queue's lock. In a panic no
 * timer runs. */
static void loop_ask_drain(struct loop_queue *q, process_t *p)
{
    if (p) {
        p->loop_cpu = (int)(((const char *)q - (const char *)loop_queues) / sizeof(loop_queues[0]));
        if (!(p->work & WORK_LOOP)) {
            proc_work_set(p, WORK_LOOP);
        }
    }
    if (!q->armed && !k_panicking()) {
        q->armed = 1;
        hrtimer_start_range(&q->timer, timer_tick_at(tick_count() + 1), TICK_NS / 8);
    }
}

/** Whether the datagram whose IP header is at `dg` may be kept in its block:
 * all but TCP's segments, whose bytes go to the ring of the connection. */
static int loop_kept(const uint8_t *dg)
{
    return ((dg[0] >> 4) == 6 ? dg[6] : dg[9]) != IP_PROTO_TCP;
}

/** Whether the datagram at `dg` is delivered in a `net_lock` bracket. A whole
 * one of TCP or UDP is delivered beside other packets (`net_enter`), since all
 * its way changes has a lock or is the processor's own. The rest are few, and
 * change what those read or what has no lock: a fragment the unfinished
 * datagrams, and ICMP the paths' MTUs, the neighbours and the echo sockets. */
static int loop_alone(const uint8_t *dg)
{
    uint8_t proto;

    if ((dg[0] >> 4) == 6) {
        return dg[6] != IP6_NH_TCP && dg[6] != IP6_NH_UDP;
    }
    proto = dg[9];
    return (read16be(dg + 6) & (IP_MF | IP_FRAG_OFFSET)) ||
           (proto != IP_PROTO_TCP && proto != IP_PROTO_UDP);
}

/** Put `d` at the end of the input queue of `q`, which is `loop_queue_here`'s,
 * and have it drained, which the processor that drains it now does without
 * being asked. */
static void loop_append(struct loop_queue *q, struct loop_dgram *d)
{
    d->next = 0;
    spin_lock(&q->lock);
    if (loop_softnet[arch_cpu_id()].n.draining != q) {
        loop_ask_drain(q, current_proc);
    }
    if (q->last) {
        q->last->next = d;
    } else {
        q->first = d;
    }
    q->last = d;
    q->in++;
    q->qlen++;
    if (q->in - q->out > q->peak) {
        q->peak = q->in - q->out;
    }
    spin_unlock(&q->lock);
}

/** Count a datagram dropped on a full backlog, on this processor and as a
 * receive drop of `to`, the `lo` it was sent on or the veth it was sent to, as
 * enqueue_to_backlog counts it, and log the first. */
static void loop_drop(struct netdev *to)
{
    loop_softnet[arch_cpu_id()].n.dropped++;
    if (to && to->lo_cpus) {
        to->lo_cpus[arch_cpu_id()].n.dropped++;
    } else if (to) {
        to->rx_dropped++;
    }
    if (!loop_drop_logged) {
        loop_drop_logged = 1;
        klog(KLOG_WARN, "ip", "loopback: the backlog is full, dropped; further drops are counted");
    }
}

int ip_loop_put_parts(const uint8_t *hdr, uint32_t hlen, const uint8_t *payload, uint32_t plen,
                      int ifindex)
{
    uint32_t total_len = hlen + plen;
    int kept = loop_kept(hdr);
    uint32_t head = kept ? RX_BLOCK_HEAD : (uint32_t)sizeof(struct loop_dgram);
    struct loop_queue *q = loop_queue_here();
    struct loop_dgram *d;
    struct netdev *lo;
    uint8_t *at;

    if (total_len > NETDEV_LOOPBACK_MTU) {
        return -EMSGSIZE;
    }
    lo = ip_ns ? ip_ns->lo : netdev_loopback();
    /* Linux compares the int as unsigned: a negative limit drops nothing. */
    if (q->qlen > (uint32_t)netdev_max_backlog) {
        loop_drop(lo);
        return 0;
    }
    d = kmalloc(head + total_len);
    if (!d) {
        return call_refused_note(-ENOBUFS);
    }
    at = (uint8_t *)d + head;
    k_memcpy(at, hdr, hlen);
    if (plen) {
        k_memcpy(at + hlen, payload, plen);
    }
    d->dev = 0;
    d->ns = ip_ns;
    d->ifindex = ifindex;
    d->mark = ip_mark;
    d->len = total_len;
    d->alone = loop_alone(at);
    d->at = head;
    d->size = kept ? head + total_len : 0;
    loop_append(q, d);
    if (lo && lo->lo_cpus) {
        lo->lo_cpus[arch_cpu_id()].n.packets++;
        lo->lo_cpus[arch_cpu_id()].n.bytes += total_len;
    }
    return 0;
}

int ip_loop_put_frame(struct netdev *to, const uint8_t *frame, uint32_t len)
{
    struct loop_queue *q = loop_queue_here();
    uint32_t size = rx_block_size(frame), at = RX_BLOCK_HEAD;
    struct loop_dgram *d;

    if (q->qlen > (uint32_t)netdev_max_backlog) {
        loop_drop(to);
        return -ENOBUFS;
    }
    if (size) {
        d = rx_block_take();
        at = (uint32_t)(frame - (const uint8_t *)d);
    } else {
        size = at + len;
        d = rx_block_alloc(size);
        if (!d) {
            return call_refused_note(-ENOBUFS);
        }
        k_memcpy((uint8_t *)d + at, frame, len);
    }
    d->dev = to;
    d->ns = to->ns;
    d->ifindex = 0;
    d->mark = 0;
    d->len = len;
    d->alone = 1;
    d->at = at;
    d->size = size;
    loop_append(q, d);
    return 0;
}

/** Drop the frames for `nd`, unless it is NULL, or else the datagrams of the
 * namespace `ns`, on the list that begins with `d`. */
static void loop_forget(struct loop_dgram *d, const struct netdev *nd, const struct netns *ns)
{
    for (; d; d = d->next) {
        if (nd ? d->dev == nd : d->ns == ns) {
            d->len = 0;
        }
    }
}

/** `loop_forget` on every processor's queues, which are still: the caller has
 * the stack to itself. */
static void loop_forget_all(const struct netdev *nd, const struct netns *ns)
{
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        loop_forget(loop_queues[c].q.taken, nd, ns);
        loop_forget(loop_queues[c].q.first, nd, ns);
    }
}

void ip_loop_dev_gone(const struct netdev *nd)
{
    loop_forget_all(nd, 0);
}

/** Put the datagram whose header is in `hdr` and whose `plen` bytes of
 * payload are at `payload` on the loopback backlog, counting a refusal in
 * `net_mib`. */
static int loop_put(const uint8_t *hdr, const uint8_t *payload, uint16_t plen)
{
    int r = ip_loop_put_parts(hdr, IP_HDR_SIZE, payload, plen, 0);

    if (r != 0) {
        net_mib.ip_out_discards++;
    }
    return r;
}

int ip_is_local(uint32_t ip)
{
    return IP_IS_LOOPBACK(ip) || netdev_owns(ip);
}

int ip_tx(uint32_t dst_ip, uint8_t proto, const uint8_t *payload, uint16_t plen, uint8_t ttl)
{
    return ip_tx_opts(0, dst_ip, proto, payload, plen, ttl, IP_PMTUDISC_WANT, 0);
}

int ip_tx_from(uint32_t src, uint32_t dst_ip, uint8_t proto, const uint8_t *payload, uint16_t plen,
               uint8_t ttl)
{
    return ip_tx_opts(src, dst_ip, proto, payload, plen, ttl, IP_PMTUDISC_WANT, 0);
}

/** Write a 20-byte header into `buf`: a datagram of `total_len` bytes with
 * the sender's type of service (`ip_tos`), the identification `id`, the
 * flags and offset field `frag`, the hop limit `ttl` and protocol `proto`,
 * from `src` to `dst`, and its checksum. */
static void ip_header(uint8_t *buf, uint16_t total_len, uint16_t id, uint16_t frag, uint8_t ttl,
                      uint8_t proto, uint32_t src, uint32_t dst)
{
    buf[0] = 0x45; /* version 4, IHL 5 */
    buf[1] = ip_tos;
    write16be(buf + 2, total_len);
    write16be(buf + 4, id);
    write16be(buf + 6, frag);
    buf[8] = ttl;
    buf[9] = proto;
    write16be(buf + 10, 0x0000);
    write32be(buf + 12, src);
    write32be(buf + 16, dst);
    write16be(buf + 10, ip_checksum(buf, IP_HDR_SIZE));
}

/**
 * The station address a datagram to `dst` leaves `out` for without ARP: the
 * all-ones address for a broadcast or on an interface of IP datagrams
 * (`l3`), which has none, or for a group 01:00:5e and the group's low 23
 * bits (RFC 1112, 6.4), written to `mac`; NULL when the next hop's must
 * come from ARP.
 */
static const uint8_t *ip_station(const struct netdev *out, uint32_t dst, uint8_t *mac)
{
    static const uint8_t all_ones[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

    if (out->l3 || netdev_is_broadcast(dst)) {
        return all_ones;
    }
    if (!IP_IS_MULTICAST(dst)) {
        return 0;
    }
    mac[0] = 0x01;
    mac[1] = 0x00;
    mac[2] = 0x5e;
    mac[3] = (uint8_t)((dst >> 16) & 0x7f);
    mac[4] = (uint8_t)(dst >> 8);
    mac[5] = (uint8_t)dst;
    return mac;
}

/**
 * Hand the datagram of `len` bytes at `buf`, at most `out`'s MTU, to `out`,
 * toward `route_ip`: to the station address `ip_station` gives for
 * `dst_ip`, else to the next hop's from ARP. On a miss the datagram is held
 * while ARP searches for it; `mtu` is the most its fragments may be should
 * the card's MTU fall below it while it waits, or 0 when it may not be cut
 * (`ip_hold_put`). Returns 0, -EMSGSIZE or -ENOBUFS, as `ip_tx_opts` says.
 */
static int ip_emit(struct netdev *out, uint32_t route_ip, uint32_t dst_ip, const uint8_t *buf,
                   uint16_t len, uint32_t mtu)
{
    uint8_t dst_mac[6];
    const uint8_t *to = ip_station(out, dst_ip, dst_mac);
    uint16_t hlen = (uint16_t)((buf[0] & 0x0F) * 4);
    int sent;

    if (!to && arp_lookup(out, route_ip, dst_mac)) {
        to = dst_mac;
    } else if (!to) {
        return ip_hold_put(out, route_ip, buf, buf + hlen, (uint16_t)(len - hlen), mtu);
    }
    sent = ethernet_tx(out, to, ETH_TYPE_IP, buf, len);
    if (sent == ETHERNET_TX_TOOLONG) {
        return -EMSGSIZE;
    }
    if (sent != NETDEV_TX_OK) {
        net_mib.ip_out_discards++;
        return -ENOBUFS;
    }
    return 0;
}

/** Overwrite with no-operations, in the header of `hlen` bytes at `h`, the
 * options whose copied flag is clear, which only a datagram's first
 * fragment carries (RFC 791), as Linux's ip_options_fragment does; the
 * header keeps its length. */
static void ip_options_later(uint8_t *h, uint32_t hlen)
{
    uint32_t i = IP_HDR_SIZE, olen;

    while (i < hlen && h[i] != 0) {
        if (h[i] == 1) {
            i++;
            continue;
        }
        if (i + 1 >= hlen || (olen = h[i + 1]) < 2 || olen > hlen - i) {
            break;
        }
        if (!(h[i] & 0x80)) {
            k_memset(h + i, 1, olen);
        }
        i += olen;
    }
}

/**
 * Send the `plen` bytes at `payload` by `out` to the station address `mac`
 * in fragments of at most `mtu` bytes each, built in `buf`: the most payload
 * `mtu` leaves room for after the header, a multiple of 8, 1480 bytes at
 * 1500 with no options, each with MF but the last. Each fragment's header is
 * `hdr`'s, of the length its IHL gives, with its own length, offset and
 * checksum and DF clear. The offsets count from `hdr`'s own and the last
 * fragment keeps `hdr`'s MF, so that a fragment forwarded is cut again as
 * RFC 791 cuts it; fragments after the first carry only the options to be
 * copied (`ip_options_later`). The first fragment that cannot leave ends
 * the send, counted in FragFails, which is not made again once one has left.
 * Returns 0, -EMSGSIZE or -ENOBUFS, as `ip_tx_opts` says.
 */
static int ip_fragment_to(struct netdev *out, const uint8_t *mac, const uint8_t *hdr,
                          const uint8_t *payload, uint16_t plen, uint32_t mtu, uint8_t *buf)
{
    uint32_t hlen = (uint32_t)(hdr[0] & 0x0F) * 4u;
    uint32_t unit = IP_FRAG_UNIT(mtu, hlen);
    uint16_t field = read16be(hdr + 6);
    uint32_t base = (uint32_t)(field & IP_FRAG_OFFSET) * 8u;
    uint8_t later[60];
    uint32_t off;
    int sent;

    k_memcpy(later, hdr, hlen);
    ip_options_later(later, hlen);
    for (off = 0; off < plen; off += unit) {
        uint32_t n = plen - off < unit ? plen - off : unit;
        uint16_t frag = (uint16_t)((base + off) >> 3);

        if (off + n < plen || (field & IP_MF)) {
            frag |= IP_MF;
        }
        k_memcpy(buf, off == 0 ? hdr : later, hlen);
        write16be(buf + 2, (uint16_t)(hlen + n));
        write16be(buf + 6, frag);
        write16be(buf + 10, 0);
        write16be(buf + 10, ip_checksum(buf, (uint16_t)hlen));
        k_memcpy(buf + hlen, payload + off, n);
        sent = ethernet_tx(out, mac, ETH_TYPE_IP, buf, (uint16_t)(hlen + n));
        if (sent != NETDEV_TX_OK) {
            net_mib.ip_frag_fails++;
            if (off != 0) {
                call_refused_forget();
            }
            if (sent == ETHERNET_TX_TOOLONG) {
                return -EMSGSIZE;
            }
            net_mib.ip_out_discards++;
            return -ENOBUFS;
        }
        net_mib.ip_frag_creates++;
    }
    net_mib.ip_frag_oks++;
    return 0;
}

/**
 * Send the `plen` bytes at `payload` in fragments of at most `mtu` bytes
 * each by `out`, as `ip_tx_opts` says, to the station address `ip_station`
 * gives, else to the next hop's from ARP. On a miss the datagram is held
 * whole while ARP searches for it.
 */
static int ip_fragment(struct netdev *out, uint32_t route_ip, uint32_t src, uint32_t dst_ip,
                       uint8_t proto, const uint8_t *payload, uint16_t plen, uint8_t ttl,
                       uint32_t mtu)
{
    uint8_t hdr[IP_HDR_SIZE], mac[6];
    const uint8_t *to = ip_station(out, dst_ip, mac);

    ip_header(hdr, (uint16_t)(IP_HDR_SIZE + plen), ip_next_id(0), 0, ttl, proto, src, dst_ip);
    if (to) {
        return ip_fragment_to(out, to, hdr, payload, plen, mtu, ip_tx_buf);
    }
    if (!arp_lookup(out, route_ip, mac)) {
        return ip_hold_put(out, route_ip, hdr, payload, plen, mtu);
    }
    return ip_fragment_to(out, mac, hdr, payload, plen, mtu, ip_tx_buf);
}

/**
 * Send the whole datagram of `len` bytes at `dg` by `out` toward `hop`: as
 * one frame when it is within `mtu` (`ip_emit`), else, when `may_cut` is set
 * and it does not carry DF, in fragments of `mtu`, which a datagram held for
 * ARP is cut into when it leaves; else it is dropped, counted in FragFails.
 * DF on one within `mtu` that this machine sends forbids nothing while
 * `may_cut` is set, since the sender's IP_PMTUDISC_* value decides; the
 * caller clears `may_cut` for one it forwards with DF.
 * The fragments are built in `ip_tx_buf`, so a datagram there is copied out
 * first. Returns 0, -EMSGSIZE or -ENOBUFS, as `ip_tx_opts` says.
 */
static int ip_out_whole(struct netdev *out, uint32_t hop, const uint8_t *dg, uint32_t len,
                        uint32_t mtu, int may_cut)
{
    uint32_t hlen = (uint32_t)(dg[0] & 0x0F) * 4u, dst = read32be(dg + 16);
    uint8_t mac[6], *copy = 0;
    const uint8_t *to;
    int r;

    if (len <= mtu) {
        return ip_emit(out, hop, dst, dg, (uint16_t)len, may_cut ? mtu : 0);
    }
    if (!may_cut || (read16be(dg + 6) & IP_DF)) {
        net_mib.ip_frag_fails++;
        return -EMSGSIZE;
    }
    to = ip_station(out, dst, mac);
    if (!to && arp_lookup(out, hop, mac)) {
        to = mac;
    } else if (!to) {
        return ip_hold_put(out, hop, dg, dg + hlen, (uint16_t)(len - hlen), mtu);
    }
    if (dg == ip_tx_buf) {
        copy = kmalloc(len);
        if (!copy) {
            net_mib.ip_out_discards++;
            return call_refused_note(-ENOBUFS);
        }
        k_memcpy(copy, dg, len);
        dg = copy;
    }
    r = ip_fragment_to(out, to, dg, dg + hlen, (uint16_t)(len - hlen), mtu, ip_tx_buf);
    kfree(copy);
    return r;
}

/** Whether a sender's IP_PMTUDISC_* value `pmtudisc` lets its datagram be
 * cut into fragments: all but DO and PROBE do, as Linux's ip_sk_ignore_df
 * says. */
static int ip_may_cut(int pmtudisc)
{
    return pmtudisc != IP_PMTUDISC_DO && pmtudisc != IP_PMTUDISC_PROBE;
}

/**
 * Choose the card a datagram to the group `dst` leaves by, as `ip_tx_opts`
 * says, into `*out`, and its source into `*selected`, as Linux's
 * ip_route_output_key_hash does: the card of index `ifindex`, from its own
 * address; else, for a `src` of this machine's, the card that holds it;
 * else the route's, from the route's source. NULL in `*out` when `ifindex`
 * names no card that is up, or no route covers `dst`. The caller is in a
 * bracket.
 */
static void ip_group_route(uint32_t src, uint32_t dst, int ifindex, uint32_t mark,
                           struct netdev **out, uint32_t *selected)
{
    struct netdev *holder = !ifindex && src ? netdev_holder(src) : 0;
    struct netdev_rt row;

    if (holder) {
        ifindex = holder->index;
    }
    *out = netdev_route_lookup_mark(dst, ifindex, mark, &row);
    if (*out && ifindex) {
        *selected = netdev_source(
            *out, 0, IP_IS_LOCAL_MULTICAST(dst) ? NETDEV_SCOPE_LINK : NETDEV_SCOPE_GLOBAL);
    } else if (*out) {
        *selected = row.src;
    }
}

/**
 * The namespace's `lo`, up and with its address, when a datagram from `src`
 * to a group goes by it, else NULL: when `ifindex` names it, as
 * IP_MULTICAST_IF may, or names no card and `src` is in 127/8, which `lo`
 * holds, as Linux's ip_route_output_key_hash takes the card that holds the
 * source. The caller is in a bracket.
 */
static struct netdev *ip_group_lo(uint32_t src, int ifindex)
{
    struct netdev *lo = ip_ns ? ip_ns->lo : netdev_loopback();

    if (!lo || !lo->up || !lo->ip) {
        return 0;
    }
    return (ifindex ? ifindex == lo->index : IP_IS_LOOPBACK(src)) ? lo : 0;
}

/**
 * Choose the card a datagram from `src` to `dst` leaves by, as `ip_tx_opts`
 * says, into `*out`, NULL for the loopback backlog, and its next hop into
 * `*hop`. An address of this machine's is reached through the loopback backlog
 * whatever card `ifindex` names, as on Linux, and so is a group by `lo`
 * (`ip_group_lo`), from 127.0.0.1 when `src` names no source, where no member
 * takes it, since no IPv4 group is joined here. A unicast route is looked up
 * with the sender's packet mark (`ip_mark`). Returns 0, -ENETUNREACH with no
 * route, or else -EINVAL for a source in 127/8 and a destination that is not
 * this machine's, in that order, as Linux's ip_route_output_key_hash looks
 * the route up before __mkroute_output refuses the source. The caller is in
 * a bracket.
 */
static int ip_tx_route(uint32_t *src, uint32_t dst, int ifindex, uint32_t mark, struct netdev **out,
                       uint32_t *hop)
{
    struct netdev_rt row;
    struct netdev *lo = IP_IS_MULTICAST(dst) ? ip_group_lo(*src, ifindex) : 0;
    uint32_t selected = 0;

    if (ip_is_local(dst)) {
        *out = 0;
        *hop = dst;
        selected = IP_IS_LOOPBACK(dst) ? IP_LOOPBACK_ADDR : dst;
    } else if (lo) {
        *out = 0;
        *hop = dst;
        selected = lo->ip;
    } else {
        if (IP_IS_MULTICAST(dst)) {
            ip_group_route(ip_is_local(*src) ? *src : 0, dst, ifindex, mark, out, &selected);
            *hop = dst;
        } else if (netdev_is_broadcast(dst)) {
            *out = ifindex ? netdev_route_on(dst, ifindex, hop) : ip_broadcast_iface(dst);
            *hop = dst;
            selected = !*out                ? 0
                       : dst == 0xFFFFFFFFu ? netdev_source(*out, 0, NETDEV_SCOPE_LINK)
                                            : netdev_source(*out, dst, NETDEV_SCOPE_LINK);
        } else {
            *out = netdev_route_lookup_mark(dst, ifindex, mark, &row);
            if (*out) {
                *hop = row.gw ? row.gw : dst;
                selected = row.src;
            }
        }
        if (!*out)
            return -ENETUNREACH;
        if (IP_IS_LOOPBACK(*src))
            return -EINVAL;
    }
    if (!*src || !ip_is_local(*src))
        *src = selected;
    return 0;
}

int ip_source_on(uint32_t from, uint32_t dst, int ifindex, uint32_t *src)
{
    struct netdev *out;
    uint32_t flags = net_enter(), hop, selected = from;
    int rc = ip_tx_route(&selected, dst, ifindex, ip_mark, &out, &hop);

    net_unlock(flags);
    if (!rc)
        *src = selected;
    return rc;
}

uint32_t ip_source(uint32_t dst)
{
    uint32_t src;

    return ip_source_on(0, dst, 0, &src) ? net_ip_addr : src;
}

/** The MTU a datagram to `dst` leaving by `out`, NULL for the loopback
 * backlog, is held to under the sender's IP_PMTUDISC_* value `pmtudisc`, as
 * `ip_tx_opts` says. */
static uint32_t ip_tx_mtu(const struct netdev *out, uint32_t dst, int pmtudisc)
{
    if (!out) {
        return NETDEV_LOOPBACK_MTU;
    }
    if (pmtudisc == IP_PMTUDISC_INTERFACE || pmtudisc == IP_PMTUDISC_OMIT) {
        return out->mtu;
    }
    return ip_path_mtu(out, dst);
}

/** Whether a datagram to `dst` with the hop limit `ttl` may leave by no
 * card: one to a group with TTL 0, which RFC 1112, 6.1, keeps on the sending
 * machine, as Linux's ip_mc_output does after its loop copy. No IPv4 group
 * is joined here, so such a datagram has no member to come back to. */
static int ip_stays_here(uint32_t dst, uint8_t ttl)
{
    return IP_IS_MULTICAST(dst) && ttl == 0;
}

/** Take back into `buf`, of `room` bytes, the datagram a hook gave `pkt` in
 * a buffer of its own (net_hook.h), so that the path goes on in its own
 * buffer: NET_ACCEPT, or NET_DROP for one past `room`. */
static int ip_hook_back(struct net_pkt *pkt, uint8_t *buf, uint32_t room)
{
    if (pkt->data != buf) {
        if (pkt->len > room) {
            return NET_DROP;
        }
        k_memcpy(buf, pkt->data, pkt->len);
        pkt->data = buf;
    }
    return NET_ACCEPT;
}

/**
 * The send of `ip_tx_opts` while a packet hook of LOCAL_OUT or POST_ROUTING
 * is registered, for the datagram whose header is built in `ip_tx_buf` and
 * whose `plen` bytes of payload are at `payload`, routed by `out`, NULL for
 * the loopback backlog, toward `hop`, under the sender's IP_PMTUDISC_*
 * value `pmtudisc`. It is gathered whole, in `ip_tx_buf` when it fits a
 * frame and in a block of the heap otherwise, so that the hooks see it
 * before it is cut into fragments. LOCAL_OUT sees it leave by `out`, or by
 * `lo` for this machine; a destination LOCAL_OUT changed is routed again
 * from the same source and with the sender's card `ifindex`, as Linux's
 * ip_route_me_harder routes it, and POST_ROUTING sees the interface of
 * that route. The datagram then goes onto the loopback backlog or leaves as
 * `ip_out_whole` sends it, unless it is to a group with TTL 0, which the
 * hooks see and no card takes. Returns as `ip_tx_opts` does, and the error
 * of the route taken again.
 */
static int ip_tx_hooked(struct netdev *out, uint32_t hop, const uint8_t *payload, uint16_t plen,
                        int pmtudisc, int ifindex)
{
    struct netdev *lo = ip_ns ? ip_ns->lo : netdev_loopback();
    uint32_t len = (uint32_t)IP_HDR_SIZE + plen, room, dst = read32be(ip_tx_buf + 16), to;
    uint8_t *dg = len <= ETH_MTU ? ip_tx_buf : kmalloc(len);
    struct net_pkt pkt;
    struct ct_path ct = {0};
    int verdict, r = 0;

    if (!dg) {
        net_mib.ip_out_discards++;
        return call_refused_note(-ENOBUFS);
    }
    room = dg == ip_tx_buf ? ETH_MTU : len;
    if (dg != ip_tx_buf) {
        k_memcpy(dg, ip_tx_buf, IP_HDR_SIZE);
    }
    k_memcpy(dg + IP_HDR_SIZE, payload, plen);
    ct.own = dg;
    pkt.data = dg;
    pkt.len = len;
    pkt.room = room;
    pkt.in = 0;
    pkt.out = out ? out->index : lo ? lo->index : 0;
    pkt.mark = ip_mark;
    pkt.ct = &ct;
    pkt.ns = ip_ns;
    verdict = net_hook_run(NET_HOOK_IPV4, NET_HOOK_LOCAL_OUT, &pkt);
    if (verdict == NET_ACCEPT) {
        verdict = ip_hook_back(&pkt, dg, room);
    }
    to = read32be(dg + 16);
    if (verdict == NET_ACCEPT && to != dst) {
        uint32_t from = read32be(dg + 12);

        r = ip_tx_route(&from, to, ifindex, pkt.mark, &out, &hop);
        if (r < 0) {
            goto done;
        }
        dst = to;
        pkt.out = out ? out->index : lo ? lo->index : 0;
    }
    if (verdict == NET_ACCEPT) {
        verdict = net_hook_run(NET_HOOK_IPV4, NET_HOOK_POST_ROUTING, &pkt);
    }
    if (verdict == NET_ACCEPT) {
        verdict = ip_hook_back(&pkt, dg, room);
    }
    if (verdict != NET_ACCEPT) {
        r = verdict == NET_DROP ? -EPERM : 0;
    } else if (!out) {
        uint32_t mark = ip_mark;

        ip_mark = pkt.mark;
        r = ip_loop_put_parts(dg, pkt.len, 0, 0, 0);
        ip_mark = mark;
        if (r != 0) {
            net_mib.ip_out_discards++;
        }
    } else if (ip_stays_here(read32be(dg + 16), dg[8])) {
        r = 0;
    } else {
        net_link_lock();
        r = ip_out_whole(out, hop, dg, pkt.len, ip_tx_mtu(out, dst, pmtudisc),
                         ip_may_cut(pmtudisc));
        net_link_unlock();
    }
done:
    kfree(ct.rewrite);
    if (dg != ip_tx_buf) {
        kfree(dg);
    }
    return r;
}

/**
 * The interface is chosen first, since its address is the datagram's source
 * and the only address a reply can come back to; a datagram to 127/8 needs
 * no route. A datagram to this machine never touches ARP or the wire, and
 * its delivery waits for the drain: the stack's shared transmit buffers and
 * protocol state depend on the interrupt discipline of net.h, and a datagram
 * given straight back to `ip_rx` here would enter TCP again inside the
 * sender's own call.
 *
 * A broadcast goes with no ARP and no gateway, and only for UDP: a broadcast
 * SYN is one machine asking every machine on the wire to answer, and a
 * broadcast echo request is one packet answered by all of them, at whatever
 * address the sender claimed. Whether a datagram may be broadcast at all is
 * the socket's permission, checked before it gets here. A datagram held for
 * ARP is reported sent, since a datagram lost when no reply comes is not an
 * error a sender is told about. A frame `ethernet_tx` finds too long is
 * EMSGSIZE, which no retry passes, and a frame the driver refused is
 * ENOBUFS, as is want of memory, for which the call that sends waits
 * (`call_refused_note`). With no packet hook to see it, a datagram is never
 * gathered whole: its header and payload go onto the loopback backlog in two
 * parts, and its fragments are cut from the payload where it lies.
 */
int ip_tx_opts(uint32_t src, uint32_t dst_ip, uint8_t proto, const uint8_t *payload, uint16_t plen,
               uint8_t ttl, int pmtudisc, int ifindex)
{
    uint32_t total_len = (uint32_t)IP_HDR_SIZE + plen;
    uint32_t route_ip, mtu;
    struct cgroup *group = ip_group;
    uint16_t df;
    struct netdev *out;
    int r;

    ip_group = NULL; /* what is sent on the way is the stack's own */
    if (plen > IP_PAYLOAD_MAX) {
        klog(KLOG_WARN, "ip", "tx: payload of %d bytes is too large, refused", (int)plen);
        return -EMSGSIZE;
    }

    net_mib.ip_out_requests++;

    if (ip_ns && IP_IS_LOOPBACK(dst_ip) && (!ip_ns->lo || !ip_ns->lo->up || !ip_ns->lo->ip)) {
        net_mib.ip_out_no_routes++;
        return -ENETUNREACH;
    }

    r = ip_tx_route(&src, dst_ip, ifindex, ip_mark, &out, &route_ip);
    if (r < 0) {
        if (r == -ENETUNREACH)
            net_mib.ip_out_no_routes++;
        return r;
    }
    if (out && netdev_is_broadcast(dst_ip) && proto != IP_PROTO_UDP) {
        klog(KLOG_WARN, "ip", "tx: refused to broadcast a datagram that is not UDP");
        return -EOPNOTSUPP;
    }

    mtu = ip_tx_mtu(out, dst_ip, pmtudisc);
    if (total_len > mtu && !ip_may_cut(pmtudisc)) {
        net_mib.ip_frag_fails++;
        return -EMSGSIZE;
    }
    if (net_group_refuses_tx(group, net_addr4(src), net_addr4(dst_ip), proto, payload, plen)) {
        return -EPERM;
    }
    df = total_len > mtu || pmtudisc == IP_PMTUDISC_DONT || pmtudisc == IP_PMTUDISC_OMIT ||
                 pmtudisc == IP_PMTUDISC_INTERFACE
             ? 0
             : IP_DF;
    if (net_hook_any(NET_HOOK_IPV4, NET_HOOK_LOCAL_OUT) ||
        net_hook_any(NET_HOOK_IPV4, NET_HOOK_POST_ROUTING)) {
        ip_header(ip_tx_buf, (uint16_t)total_len, ip_next_id(df), df, ttl, proto, src, dst_ip);
        return ip_tx_hooked(out, route_ip, payload, plen, pmtudisc, ifindex);
    }
    if (ip_stays_here(dst_ip, ttl)) {
        return 0;
    }
    if (total_len > mtu) {
        net_link_lock();
        r = ip_fragment(out, route_ip, src, dst_ip, proto, payload, plen, ttl, mtu);
        net_link_unlock();
        return r;
    }
    ip_header(ip_tx_buf, (uint16_t)total_len, ip_next_id(df), df, ttl, proto, src, dst_ip);
    if (!out) {
        return loop_put(ip_tx_buf, payload, plen);
    }
    k_memcpy(ip_tx_buf + IP_HDR_SIZE, payload, plen);
    net_link_lock();
    r = ip_emit(out, route_ip, dst_ip, ip_tx_buf, (uint16_t)total_len,
                ip_may_cut(pmtudisc) ? mtu : 0);
    net_link_unlock();
    return r;
}

/**
 * The card the datagram of `len` bytes at `data`, received on `in` with the
 * packet mark `mark`, is forwarded by, with its route in `row`, as
 * `ip_forward` says; NULL, the datagram counted and answered, when it is
 * a martian, has no route or one that refuses it, has run out of TTL, or
 * is too long for the card with DF set.
 */
static struct netdev *ip_forward_route(struct netdev *in, const uint8_t *data, uint16_t len,
                                       uint32_t mark, struct netdev_rt *row)
{
    uint32_t src = read32be(data + 12), dst = read32be(data + 16);
    struct netdev *out;

    if (src == 0 || IP_IS_LOOPBACK(src) || (src & 0xF0000000u) == 0xE0000000u ||
        netdev_is_broadcast(src) || netdev_owns(src) || (dst >> 24) == 0 || IP_IS_LOOPBACK(dst)) {
        net_mib.ip_in_addr_errors++;
        return 0;
    }
    out = netdev_route_input(dst, src, in->index, mark, row);
    if (!out) {
        if (row->type == NETDEV_RTN_PROHIBIT) {
            icmp_unreachable(data, len, ICMP_PKT_FILTERED);
        } else if (row->type == NETDEV_RTN_UNREACHABLE) {
            icmp_unreachable(data, len, ICMP_HOST_UNREACH);
        } else if (row->type != NETDEV_RTN_BLACKHOLE) {
            net_mib.ip_in_no_routes++;
            icmp_unreachable(data, len, ICMP_NET_UNREACH);
        }
        return 0;
    }
    if (data[8] <= 1) {
        net_mib.ip_in_hdr_errors++;
        icmp_time_exceeded(data, len, ICMP_TIME_TTL);
        return 0;
    }
    if (len > out->mtu && (read16be(data + 6) & IP_DF)) {
        net_mib.ip_frag_fails++;
        icmp_frag_needed(data, len, out->mtu);
        return 0;
    }
    return out;
}

/* The datagram being forwarded, a buffer for each processor: a copy of the
 * one received, whose TTL and checksum change on the way through. */
static uint8_t ip_fwd_bufs[NR_CPUS][ETH_MTU];
#define ip_fwd_buf (ip_fwd_bufs[arch_cpu_id()])

/**
 * Forward the datagram of `len` bytes at `data`, received whole and valid
 * by the card of index `ip_rx_ifindex` for an address that is not this
 * machine's, with the packet mark `mark` PRE_ROUTING left it, as Linux's
 * ip_route_input_slow and ip_forward do.
 *
 * The card must forward (`netconf4_forwarding`), else the datagram counts in
 * InAddrErrors, as it did before forwarding was turned on; and the frame
 * must have been sent to the card's own station address, since one sent to
 * a group or to every station was not meant for a router. A martian, from
 * 0.0.0.0, 127/8, a group, a broadcast or an address of this machine, or to
 * 0/8 or 127/8, is dropped in InAddrErrors. The route is the one the rules
 * choose for the card, the source and the mark (`netdev_route_input`): with
 * none the source hears net unreachable, counted in InNoRoutes; a route or
 * rule of type unreachable gives host unreachable, prohibit gives
 * communication prohibited, and blackhole drops in silence. A TTL of 1 or 0
 * gives time exceeded and counts in InHdrErrors. A datagram past the
 * outgoing card's MTU with DF set gives fragmentation needed with that MTU,
 * counted in FragFails.
 *
 * What passes is copied, its TTL lowered and its checksum made again, and
 * meets the hooks of FORWARD, then of POST_ROUTING, each of which may change
 * it or its mark; it counts in ForwDatagrams once FORWARD has passed it, and
 * leaves as `ip_out_whole` sends it, cut into fragments past the MTU unless
 * DF is set, also when the MTU falls while it waits for ARP. No
 * redirect is sent for a datagram that leaves by the card it came in by.
 */
static void ip_forward(const uint8_t *data, uint16_t len, uint32_t mark, struct ct_path *ct)
{
    struct netdev *in = ip_rx_ifindex ? netdev_by_index(ip_rx_ifindex) : 0;
    uint32_t hlen = (uint32_t)(data[0] & 0x0F) * 4u, room, mtu;
    struct netdev_rt row;
    struct netdev *out;
    struct net_pkt pkt;
    uint8_t *dg;
    int verdict;

    if (!in || in->ns != ip_ns || !netconf4_forwarding(in)) {
        net_mib.ip_in_addr_errors++;
        return;
    }
    out = ip_rx_to_host ? ip_forward_route(in, data, len, mark, &row) : 0;
    if (!out) {
        return;
    }
    mtu = out->mtu;
    dg = len <= ETH_MTU ? ip_fwd_buf : kmalloc(len);
    if (!dg) {
        net_mib.ip_in_discards++;
        return;
    }
    room = dg == ip_fwd_buf ? ETH_MTU : len;
    k_memcpy(dg, data, len);
    rx_block_done();
    ct->own = dg;
    dg[8]--;
    write16be(dg + 10, 0);
    write16be(dg + 10, ip_checksum(dg, (uint16_t)hlen));
    pkt.data = dg;
    pkt.len = len;
    pkt.room = room;
    pkt.in = in->index;
    pkt.out = out->index;
    pkt.mark = mark;
    pkt.ct = ct;
    pkt.ns = ip_ns;
    verdict = net_hook_run(NET_HOOK_IPV4, NET_HOOK_FORWARD, &pkt);
    if (verdict == NET_ACCEPT) {
        verdict = ip_hook_back(&pkt, dg, room);
    }
    if (verdict == NET_ACCEPT) {
        net_mib.ip_forw_datagrams++;
        verdict = net_hook_run(NET_HOOK_IPV4, NET_HOOK_POST_ROUTING, &pkt);
    }
    if (verdict == NET_ACCEPT) {
        verdict = ip_hook_back(&pkt, dg, room);
    }
    if (verdict == NET_ACCEPT) {
        if (pkt.len > mtu && (read16be(dg + 6) & IP_DF)) {
            net_mib.ip_frag_fails++;
            icmp_frag_needed(dg, (uint16_t)pkt.len, mtu);
        } else {
            (void)ip_out_whole(out, row.gw ? row.gw : read32be(dg + 16), dg, pkt.len, mtu,
                               !(read16be(dg + 6) & IP_DF));
        }
    }
    if (dg != ip_fwd_buf) {
        kfree(dg);
    }
}

uint32_t ip_loop_dropped(void)
{
    uint32_t n = 0;
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        n += loop_softnet[c].n.dropped;
    }
    return n;
}

void ip_loop_softnet(int cpu, struct ip_softnet *out)
{
    const struct loop_queue *q = &loop_queues[cpu].q;
    uint32_t held = q->in - q->out;
    int from;

    out->processed = 0;
    for (from = 0; from < 3; from++) {
        out->processed += loop_softnet[cpu].n.delivered[from];
    }
    out->dropped = loop_softnet[cpu].n.dropped;
    out->squeezed = loop_softnet[cpu].n.squeezed;
    out->input = q->qlen;
    out->process = held > out->input ? held - out->input : 0;
}

uint32_t ip_loop_peak(void)
{
    uint32_t peak = 0;
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        if (loop_queues[c].q.peak > peak) {
            peak = loop_queues[c].q.peak;
        }
    }
    return peak;
}

uint32_t ip_loop_left_idle(void)
{
    uint32_t n = 0;
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        n += loop_queues[c].q.left_idle;
    }
    return n;
}

uint32_t ip_loop_delivered(int from)
{
    uint32_t n = 0;
    int c;

    for (c = 0; from >= 0 && from < 3 && c < NR_CPUS; c++) {
        n += loop_softnet[c].n.delivered[from];
    }
    return n;
}

/** Move the input queue of `q` onto its process queue when that is empty.
 * Whether there is anything to deliver. */
static int loop_take(struct loop_queue *q)
{
    if (!q->taken) {
        spin_lock(&q->lock);
        q->taken = q->first;
        q->first = 0;
        q->last = 0;
        q->qlen = 0;
        spin_unlock(&q->lock);
    }
    return q->taken != 0;
}

/** Deliver the datagram at the head of the process queue of `q` and free its
 * block, unless who keeps the datagram has taken it, and may have freed it by
 * then (core/rxblock.h). */
static void loop_deliver(struct loop_queue *q)
{
    struct loop_dgram *d = q->taken, *next = d->next;
    const uint8_t *dg = (const uint8_t *)d + d->at;
    int was = ip_rx_ifindex, offered = d->size != 0;
    struct rx_blocks outer;

    rx_block_begin(&outer, offered ? d : 0, d->size);

    ip_rx_ifindex = 0;
    ip_ns = d->ns;
    ip_rx_mark = d->mark;
    if (d->len == 0) {
        /* dropped when its namespace or its interface ended */
    } else if (d->dev) {
        ethernet_rx(d->dev, dg, (uint16_t)d->len);
    } else if ((dg[0] >> 4) == 6) {
        ip6_loop_rx(d->ifindex, dg, d->len);
    } else if (d->len <= 0xFFFFu) {
        ip_rx(dg, (uint16_t)d->len, 1);
    }
    ip_ns = 0;
    ip_rx_mark = 0;
    ip_rx_ifindex = was;
    q->taken = next;
    q->out++;
    kfree(rx_block_end(&outer));
    if (!offered) {
        kfree(d);
    }
}

/**
 * Deliver up to `quota` datagrams of `q`, as Linux's process_backlog does: from
 * the process queue, and once it is empty from the whole input queue moved
 * onto it, until both are empty, each in the bracket it asks for
 * (`loop_alone`). Each delivery is followed by a reading of the drain's
 * stopwatch `watch`, and the bracket is given up and taken again once it is
 * LOOP_HOLD_US old. Returns the datagrams delivered.
 */
static int loop_poll(struct loop_queue *q, int quota, struct timer_watch *watch)
{
    uint32_t flags = net_enter();
    uint32_t since = timer_watch_us(watch), now = since;
    int work = 0, alone = 0;

    while (work < quota && loop_take(q)) {
        if (q->taken->alone != alone || now - since >= LOOP_HOLD_US) {
            alone = q->taken->alone;
            net_unlock(flags);
            flags = alone ? net_lock() : net_enter();
            since = now;
        }
        loop_deliver(q);
        work++;
        now = timer_watch_us(watch);
    }
    net_unlock(flags);
    return work;
}

/**
 * Begin a drain of `q` for `from`: 1 once this processor has it to deliver, 0
 * when it is empty or another processor drains it. A thread's return waits for
 * the other until that one has delivered all that was put before the wait
 * began, and has the queue itself when the other gives it up sooner: a
 * thread that reads what it sent itself finds it then, as on Linux, whose
 * softirq runs on the sender's own processor. The other is there only when the
 * thread moved after it sent, or for what the queue's own processor's idle wait
 * or a timer began. The wait is as long as the other's budgets at most and
 * answers what other processors ask, as a spinlock's does, since interrupts are
 * off.
 */
static int loop_drain_begin(struct loop_queue *q, int from)
{
    uint32_t until;
    int got;

    if (!loop_pending(q)) {
        return 0;
    }
    spin_lock(&q->lock);
    until = q->in;
    while (q->draining && from == IP_LOOP_FROM_CALL && (int32_t)(until - q->out) > 0) {
        spin_unlock(&q->lock);
        while (q->draining && (int32_t)(until - q->out) > 0) {
            smp_service();
            arch_relax();
        }
        spin_lock(&q->lock);
    }
    got = !q->draining && loop_pending(q);
    if (got) {
        q->draining = 1;
    }
    spin_unlock(&q->lock);
    return got;
}

/**
 * Each caller has interrupts off and has left any bracket of its own, so every
 * delivery finds the stack at rest on this processor, as a card's interrupt
 * does. A delivery may itself send onto the backlog (an acknowledgement, an
 * echo reply): behind the datagram being read, on the queue being drained.
 *
 * The turns and their budgets are Linux's net_rx_action's: after each turn
 * the drain ends when `netdev_budget` is spent or `netdev_budget_usecs` have
 * passed since it began, and counts the end as a squeeze whether or not
 * datagrams are left. Linux counts that time in jiffies, which go on
 * through its softirq; the drain keeps interrupts off, so no tick counts
 * here, and its time is a stopwatch's (`timer_watch_us`) instead. The
 * stopwatch reads the reference that keeps the clock, the HPET, the PM
 * timer, KVM's clock or a trusted TSC, and adds each reading's counts to
 * the last, whether or not the processor's cycle counter has a measured
 * rate. It is read after every delivery, not once a turn: the readings are
 * then a datagram's delivery apart, far closer than the 4.7 s in which the
 * 24-bit PM timer wraps, so that a turn of any length counts whole and the
 * stopwatch reaches any budget `netdev_budget_usecs` takes, up to its
 * 71 minutes.
 * What is left is marked as the current thread's work (WORK_LOOP), unless that
 * has a queue of its own to drain, as Linux raises NET_RX_SOFTIRQ again, so
 * that its next return to user mode, after the interrupts held off meanwhile,
 * drains it, if the idle wait or the queue's timer does not first.
 *
 * One processor drains a queue at a time, so that the datagrams of a
 * connection stay in order. The one that drains sees the queue empty and gives
 * the drain up under the queue's lock, so a timer or an idle wait that is
 * refused the drain leaves what is there to the other, or to whom that one
 * leaves it, and a thread's return waits for its own (`loop_drain_begin`).
 *
 * A thread that waits inside its call may be the one that drains, and what a
 * delivery is refused is no refusal of that call (`call_marks_keep`).
 */
static int loop_drain(struct loop_queue *q, int from)
{
    int budget = netdev_budget, spent, work;
    uint32_t usecs = netdev_budget_usecs < 0 ? 0u : (uint32_t)netdev_budget_usecs;
    struct timer_watch watch;
    struct call_marks marks;
    unsigned cpu = arch_cpu_id();

    if (!loop_drain_begin(q, from)) {
        return 0;
    }
    call_marks_keep(&marks);
    loop_softnet[cpu].n.draining = q;
    timer_watch_start(&watch);
    for (;;) {
        work = loop_poll(q, LOOP_WEIGHT, &watch);
        loop_softnet[cpu].n.delivered[from] += (uint32_t)work;
        budget -= work;
        spent = budget <= 0 || timer_watch_us(&watch) >= usecs;
        spin_lock(&q->lock);
        if (spent || !loop_pending(q)) {
            break;
        }
        spin_unlock(&q->lock);
    }
    loop_softnet[cpu].n.squeezed += (uint32_t)spent;
    loop_softnet[cpu].n.draining = 0;
    q->draining = 0;
    if (loop_pending(q)) {
        loop_ask_drain(q, loop_queue_of(current_proc) ? 0 : current_proc);
    }
    spin_unlock(&q->lock);
    call_marks_put(&marks);
    return 1;
}

int ip_loop_drain_from(int from)
{
    return loop_drain(from == IP_LOOP_FROM_CALL && current_proc
                          ? &loop_queues[current_proc->loop_cpu].q
                          : loop_queue_here(),
                      from);
}

void ip_loop_ns_gone(const struct netns *ns)
{
    loop_forget_all(0, ns);
}

/** The function of a queue's timer: deliver what is there, counted first when
 * every processor online is halted in an idle wait. The idle wait of a blocked
 * process (`idle_wait_irq_off`) delivers the backlog before it halts, so what
 * waits then was left for the timer. */
static void loop_timer_run(struct hrtimer *timer)
{
    struct loop_queue *q = rb_entry(timer, struct loop_queue, timer);
    int idle = sched_all_idle();

    spin_lock(&q->lock);
    q->armed = 0;
    if (idle) {
        q->left_idle += q->in - q->out;
    }
    spin_unlock(&q->lock);
    (void)loop_drain(q, IP_LOOP_FROM_TIMER);
}

void ip_loop_init(void)
{
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        spin_lock_init(&loop_queues[c].q.lock, "loopback");
        hrtimer_init(&loop_queues[c].q.timer, loop_timer_run);
    }
}
