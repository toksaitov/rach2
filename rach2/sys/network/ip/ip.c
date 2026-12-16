/*
 * ip.c: the IPv4 layer, as ip.h describes it: the checks of a received
 * datagram, the transmit, its choice of interface and its fragments, the
 * datagrams held for ARP, and the loopback backlog; ipfrag.c reassembles. The
 * 20-byte header has the source and destination addresses, the protocol number,
 * a TTL, and a one's complement checksum over the header, its multi-byte fields
 * big-endian.
 */

#include "../../klog.h"
#include "../../lib/lockdep.h"
#include "../../lib/kerrno.h"
#include "ip.h"
#include "icmp.h"
#include "../udp/udp.h"
#include "../tcp/tcp.h"
#include "../arp/arp.h"
#include "../core/byteorder.h"
#include "../ethernet/ethernet.h"
#include "../driver/netdev.h"
#include "../socket/raw.h"
#include "../ip6/ip6.h"
#include "../net.h"
#include "../net_hook.h"
#include "../netconf.h"
#include "../../proc/ns.h"
#include "../../proc/process.h"
#include "../../serial.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../timer.h"

/**
 * The words are summed four bytes a turn into a 32-bit accumulator, which
 * cannot overflow before 65536 words, and the carries are folded back into
 * the low 16 bits once at the end.
 */
uint16_t ip_checksum(const uint8_t *buf, uint16_t len)
{
    uint32_t sum = 0;
    uint16_t i = 0;

    while ((uint32_t)len - i >= 4u) {
        sum += (uint32_t)(((uint32_t)buf[i] << 8) | buf[i + 1]) +
               (uint32_t)(((uint32_t)buf[i + 2] << 8) | buf[i + 3]);
        i = (uint16_t)(i + 4);
    }
    for (; i + 1 < len; i = (uint16_t)(i + 2)) {
        sum += (uint32_t)(((uint32_t)buf[i] << 8) | buf[i + 1]);
    }
    if (len & 1) {
        sum += (uint32_t)buf[len - 1] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }

    return (uint16_t)(~sum & 0xFFFF);
}

/**
 * Run the packet hooks of `point` (net_hook.h) on the received datagram of
 * `*len` bytes at `*data`, which a hook may replace with its own copy.
 * Returns whether the datagram goes on.
 */
static int ip_hooks_rx(int point, const uint8_t **data, uint16_t *len)
{
    struct net_pkt pkt;

    pkt.data = *data;
    pkt.len = *len;
    pkt.room = 0xFFFFu;
    pkt.in = ip_rx_ifindex;
    pkt.out = 0;
    pkt.mark = 0;
    pkt.ns = ip_ns;
    if (net_hook_run(NET_HOOK_IPV4, point, &pkt) != NET_ACCEPT) {
        return 0;
    }
    *data = pkt.data;
    *len = (uint16_t)pkt.len;
    return 1;
}

/**
 * A broadcast is given to UDP and to nothing else: a DHCP server may answer
 * a machine that has no address yet by broadcast, and a renewal's refusal
 * arrives as one. Answering a broadcast echo request would make this machine
 * one of the many that reply to one packet, at whatever address the sender
 * claimed, and a broadcast TCP segment is not a connection anyone opened.
 *
 * A datagram from the wire whose source is an address of this machine or in
 * 127/8 is a martian, a spoof no peer sends, and is dropped before any reply
 * can be steered onto the loopback backlog or sent with a loopback source. A
 * datagram on the loopback backlog has this machine's source by design, so the
 * check depends on the path the datagram came by and not on its source. One
 * from the wire to 127/8 is dropped too, so that a socket bound to 127.0.0.1
 * is reachable from this machine alone. A fragment is judged by the same
 * checks as a whole datagram, each by its own header, before it is kept.
 */
void ip_rx(const uint8_t *data, uint16_t len, int from_loopback)
{
    uint8_t ihl, proto;
    uint16_t total_len, hdr_len;
    uint32_t src_ip, dst_ip;
    int to_broadcast;

    bkl_assert_held();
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
    if (!ip_hooks_rx(NET_HOOK_PRE_ROUTING, &data, &total_len)) {
        return;
    }
    hdr_len = (uint16_t)((data[0] & 0x0F) * 4);

    dst_ip = read32be(data + 16);
    to_broadcast = netdev_is_broadcast(dst_ip);
    if (!netdev_owns(dst_ip) && !to_broadcast && !(from_loopback && IP_IS_LOOPBACK(dst_ip))) {
        if ((dst_ip & 0xF0000000u) != 0xE0000000u) {
            net_mib.ip_in_addr_errors++;
        }
        return;
    }

    src_ip = read32be(data + 12);

    if (!from_loopback && (netdev_owns(src_ip) || (src_ip & 0xFF000000u) == 0x7F000000u)) {
        net_mib.ip_in_addr_errors++;
        return;
    }

    proto = data[9];

    if (to_broadcast && proto != IP_PROTO_UDP) {
        net_mib.ip_in_discards++;
        return;
    }

    if (read16be(data + 6) & (IP_MF | IP_FRAG_OFFSET)) {
        ip_frag_input(data, total_len, hdr_len, to_broadcast);
        return;
    }
    ip_deliver(data, total_len, to_broadcast);
}

void ip_deliver(const uint8_t *data, uint16_t total_len, int to_broadcast)
{
    uint16_t hdr_len;
    uint32_t src_ip, dst_ip;
    uint8_t proto;

    if (!ip_hooks_rx(NET_HOOK_LOCAL_IN, &data, &total_len)) {
        return;
    }
    hdr_len = (uint16_t)((data[0] & 0x0F) * 4);
    src_ip = read32be(data + 12);
    dst_ip = read32be(data + 16);
    proto = data[9];

    raw_rx(proto, data, total_len);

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
        net_mib.ip_in_unknown_protos++;
        break;
    }
}

/* The identification field of the next datagram sent. */
static uint16_t ip_id_counter = 0;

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
 * ip_finish_output cuts what the route's MTU no longer passes, unless its
 * sender forbade fragments, when it is dropped and counted in FragFails. A
 * slot is free when its length is 0, or once its datagram has waited longer
 * than any reply takes, IP_HOLD_TICKS, three seconds; `since` is the tick
 * the datagram was put in. A held datagram is a copy on the heap, its
 * header included, freed when it leaves or is dropped. */
#define IP_HOLD_SLOTS 64
#define IP_HOLD_TICKS MS_TO_TICKS(3000)
static struct ip_hold {
    struct netdev *out;
    uint32_t hop;
    uint32_t since;
    uint16_t len;
    uint32_t mtu; /* the most its fragments may be, 0 when it may not be cut */
    uint8_t *datagram;
} ip_hold[IP_HOLD_SLOTS];

static int ip_fragment_to(struct netdev *out, const uint8_t *mac, const uint8_t *hdr,
                          const uint8_t *payload, uint16_t plen, uint32_t mtu, uint8_t *buf);

/** Free the datagram held in `h` and free the slot. */
static void ip_hold_free(struct ip_hold *h)
{
    kfree(h->datagram);
    h->datagram = 0;
    h->len = 0;
}

/**
 * Keep the datagram of the IP header `hdr` and `plen` bytes at `payload`
 * for `hop` on `out`, in a free slot, or in place of the one held longest
 * when none is free; `mtu` is the most its fragments may be when it leaves,
 * or 0 for one whose sender forbade fragments. A datagram put out of its slot
 * counts in `arp_stats`: as `res_failed` when it was past its wait, as
 * `unres_discards` when it was not. A datagram no memory holds is dropped,
 * as a send promises no delivery.
 */
static void ip_hold_put(struct netdev *out, uint32_t hop, const uint8_t *hdr,
                        const uint8_t *payload, uint16_t plen, uint32_t mtu)
{
    uint16_t len = (uint16_t)(IP_HDR_SIZE + plen);
    uint8_t *copy = kmalloc(len);

    struct ip_hold *h = &ip_hold[0];
    int i;

    for (i = 0; i < IP_HOLD_SLOTS; i++) {
        struct ip_hold *c = &ip_hold[i];

        if (c->len == 0 || ((uint32_t)kernel_ticks - c->since) > IP_HOLD_TICKS) {
            h = c;
            break;
        }
        if ((int32_t)(c->since - h->since) < 0) {
            h = c;
        }
    }
    if (h->len != 0 && ((uint32_t)kernel_ticks - h->since) > IP_HOLD_TICKS) {
        arp_stats.res_failed++;
    } else if (h->len != 0) {
        arp_stats.unres_discards++;
    }
    ip_hold_free(h);
    if (!copy) {
        net_mib.ip_out_discards++;
        return;
    }
    k_memcpy(copy, hdr, IP_HDR_SIZE);
    k_memcpy(copy + IP_HDR_SIZE, payload, plen);
    h->out = out;
    h->hop = hop;
    h->since = (uint32_t)kernel_ticks;
    h->len = len;
    h->mtu = mtu;
    h->datagram = copy;
}

void ip_hold_resolved(struct netdev *nd, uint32_t hop, const uint8_t *mac)
{
    int i;

    for (i = 0; i < IP_HOLD_SLOTS; i++) {
        struct ip_hold *h = &ip_hold[i];
        uint32_t cut = h->mtu && h->mtu < nd->mtu ? h->mtu : nd->mtu;

        if (h->len != 0 && h->out == nd && h->hop == hop) {
            if (((uint32_t)kernel_ticks - h->since) > IP_HOLD_TICKS) {
                /* past its wait: dropped */
            } else if (h->len <= cut) {
                ethernet_tx(nd, mac, ETH_TYPE_IP, h->datagram, h->len);
            } else if (h->mtu) {
                ip_fragment_to(nd, mac, h->datagram, h->datagram + IP_HDR_SIZE,
                               (uint16_t)(h->len - IP_HDR_SIZE), cut, ip_hold_frag_buf);
            } else {
                net_mib.ip_frag_fails++;
            }
            ip_hold_free(h);
        }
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

/* The loopback backlog: datagrams addressed to this machine, each copied
 * whole into a block of its own on the heap and delivered in the order sent
 * by `ip_loop_drain_from`, from the timer tick, the idle wait, or the return
 * to user mode of a thread that put one there (WORK_LOOP). It is Linux's
 * backlog, the queues that loopback_xmit fills through __netif_rx
 * (net/core/dev.c, enqueue_to_backlog) and process_backlog empties, kept
 * once for the machine, since the big lock orders every producer and the
 * drain. One list holds both of Linux's queues: its first `loop_proc`
 * datagrams are the process queue, which a drain has taken and delivers
 * from, and the `loop_qlen` after them the input queue, which a sender
 * appends to. A datagram that finds more than `netdev_max_backlog` on the
 * input queue is dropped and counted, and its sender is told nothing, as
 * loopback_xmit ignores the drop; TCP sends the segment again when it finds
 * it lost. The datagram being delivered is on the process queue, so a reply
 * it sends is judged by what waits behind it alone. */
struct loop_dgram {
    struct loop_dgram *next;
    const struct netns *ns; /* the namespace it is delivered in, `ip_ns` when put */
    int ifindex;            /* IPv6: the card it is received as by, 0 for `lo` */
    uint32_t len;           /* its bytes, which follow; 0 once `ip_loop_ns_gone` dropped it */
};
static struct loop_dgram *loop_first, *loop_last;
/* The datagrams on the input queue, Linux's input_pkt_queue. */
static uint32_t loop_qlen;
/* The datagrams on the process queue, Linux's process_queue, the one being
 * delivered among them. */
static uint32_t loop_proc;

/* The most datagrams one turn of a drain delivers before it checks its
 * budgets, Linux's dev_rx_weight, the backlog's NAPI weight. */
#define LOOP_WEIGHT 64

int netdev_max_backlog = 1000;
int netdev_budget = 300;
int netdev_budget_usecs = 2 * 1000000 / TICK_HZ;

/* Each processor's counts, as Linux's softnet_data keeps them: the
 * datagrams its drains delivered, those it put on a full backlog, and its
 * drains that ended on either budget. */
static struct {
    uint32_t processed;
    uint32_t dropped;
    uint32_t squeezed;
} loop_softnet[NR_CPUS];

/* Each processor's namespace, mark and type of service (ip.h). */
static struct ip_tx_context ip_tx_contexts[NR_CPUS];

struct ip_tx_context *ip_tx_here(void)
{
    return &ip_tx_contexts[arch_cpu_id()];
}

/* Whether a drop has been logged. Only the first is: a line for each would
 * wrap the kernel log and lose the boot record with it. */
static int loop_drop_logged;
/* The most the backlog has held at once. */
static uint32_t loop_peak;

/* Nonzero while `ip_loop_drain_from` is running, so a delivery that sends a
 * reply onto the backlog cannot drain it again from inside itself. */
static int loop_draining;

/**
 * The interface a broadcast to `dst` leaves by: the card whose subnet `dst`
 * is the broadcast address of, or the first card for the limited broadcast,
 * 255.255.255.255, which names no card, and for an address no card's subnet
 * has. The limited broadcast is judged first, since it is also the subnet
 * broadcast of a card on 128.0.0.0/1.
 */
static struct netdev *ip_broadcast_iface(uint32_t dst)
{
    int i;

    if (dst == 0xFFFFFFFFu) {
        return netdev_first();
    }
    for (i = 0; i < netdev_count(); i++) {
        struct netdev *nd = netdev_at(i);

        int a;

        for (a = -1; a < nd->naddr2; a++) {
            if (dst && (netdev_addr_local(nd, a, ADDR4_BROADCAST) == dst ||
                        netdev_addr_local(nd, a, ADDR4_SUBNET_BROADCAST) == dst))
                return nd;
        }
    }
    {
        struct netdev *nd = netdev_added_local(dst, NETDEV_RT_BROADCAST);
        return nd ? nd : netdev_first();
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

/** Count a datagram dropped on a full backlog, on this processor and as a
 * receive drop of `lo`, the interface it was sent on, as enqueue_to_backlog
 * counts it, and log the first. */
static void loop_drop(struct netdev *lo)
{
    loop_softnet[arch_cpu_id()].dropped++;
    if (lo) {
        lo->rx_dropped++;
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
    struct loop_dgram *d;
    struct netdev *lo;
    uint8_t *at;

    if (total_len > NETDEV_LOOPBACK_MTU) {
        return -EMSGSIZE;
    }
    lo = ip_ns ? ip_ns->lo : netdev_loopback();
    /* Linux compares the int as unsigned: a negative limit drops nothing. */
    if (loop_qlen > (uint32_t)netdev_max_backlog) {
        loop_drop(lo);
        return 0;
    }
    d = kmalloc(sizeof(*d) + total_len);
    if (!d) {
        return -ENOBUFS;
    }
    at = (uint8_t *)(d + 1);
    k_memcpy(at, hdr, hlen);
    if (plen) {
        k_memcpy(at + hlen, payload, plen);
    }
    d->next = 0;
    d->ns = ip_ns;
    d->ifindex = ifindex;
    d->len = total_len;
    if (loop_last) {
        loop_last->next = d;
    } else {
        loop_first = d;
    }
    loop_last = d;
    loop_qlen++;
    proc_work_set(current_proc, WORK_LOOP);
    if (lo) {
        lo->tx_packets++;
        lo->tx_bytes += total_len;
    }
    if (loop_qlen + loop_proc > loop_peak) {
        loop_peak = loop_qlen + loop_proc;
    }
    return 0;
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

int ip_rx_ifindex;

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
 * Hand the datagram of `len` bytes in `ip_tx_buf` to `out`, toward
 * `route_ip`: to the all-ones station address for a broadcast to `dst_ip`
 * or on an interface of IP datagrams (`l3`), which has no ARP, else to the
 * next hop's from ARP. On a miss the datagram is held and an ARP request
 * goes out; `mtu` is the most its fragments may be should the
 * card's MTU fall below it while it waits, or 0 when its sender forbade
 * fragments (`ip_hold_put`). Returns 0, -EMSGSIZE or -ENOBUFS, as
 * `ip_tx_opts` says.
 */
static int ip_emit(struct netdev *out, uint32_t route_ip, uint32_t dst_ip, uint16_t len,
                   uint32_t mtu)
{
    static const uint8_t all_ones[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    uint8_t dst_mac[6];
    const uint8_t *to = dst_mac;
    int sent;

    if (netconf_is_broadcast(dst_ip) || out->l3) {
        to = all_ones;
    } else if (!arp_lookup(out, route_ip, dst_mac)) {
        ip_hold_put(out, route_ip, ip_tx_buf, ip_tx_buf + IP_HDR_SIZE,
                    (uint16_t)(len - IP_HDR_SIZE), mtu);
        arp_request(out, route_ip);
        return 0;
    }
    sent = ethernet_tx(out, to, ETH_TYPE_IP, ip_tx_buf, len);
    if (sent == ETHERNET_TX_TOOLONG) {
        return -EMSGSIZE;
    }
    if (sent != NETDEV_TX_OK) {
        net_mib.ip_out_discards++;
        return -ENOBUFS;
    }
    return 0;
}

/**
 * Send the `plen` bytes at `payload` by `out` to the station address `mac`
 * in fragments of at most `mtu` bytes each, built in `buf`: the most payload
 * `mtu` leaves room for, a multiple of 8, 1480 bytes at 1500, each with MF
 * but the last. Each fragment's header is `hdr`'s, the 20 bytes of a
 * header without options, with its own length and offset. The first
 * fragment that cannot leave ends the send, counted in FragFails. Returns
 * 0, -EMSGSIZE or -ENOBUFS, as `ip_tx_opts` says.
 */
static int ip_fragment_to(struct netdev *out, const uint8_t *mac, const uint8_t *hdr,
                          const uint8_t *payload, uint16_t plen, uint32_t mtu, uint8_t *buf)
{
    uint32_t unit = (mtu - IP_HDR_SIZE) & ~7u;
    uint32_t off;
    int sent;

    for (off = 0; off < plen; off += unit) {
        uint32_t n = plen - off < unit ? plen - off : unit;
        uint16_t frag = (uint16_t)(off >> 3);

        if (off + n < plen) {
            frag |= IP_MF;
        }
        ip_header(buf, (uint16_t)(IP_HDR_SIZE + n), read16be(hdr + 4), frag, hdr[8], hdr[9],
                  read32be(hdr + 12), read32be(hdr + 16));
        k_memcpy(buf + IP_HDR_SIZE, payload + off, n);
        sent = ethernet_tx(out, mac, ETH_TYPE_IP, buf, (uint16_t)(IP_HDR_SIZE + n));
        if (sent != NETDEV_TX_OK) {
            net_mib.ip_frag_fails++;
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
 * each by `out`, as `ip_tx_opts` says, to the all-ones station address for
 * a broadcast or on an interface of IP datagrams, else to the next hop's
 * from ARP. On a miss the datagram is held whole and an ARP request goes
 * out.
 */
static int ip_fragment(struct netdev *out, uint32_t route_ip, uint32_t src, uint32_t dst_ip,
                       uint8_t proto, const uint8_t *payload, uint16_t plen, uint8_t ttl,
                       uint32_t mtu)
{
    static const uint8_t all_ones[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    uint8_t hdr[IP_HDR_SIZE], mac[6];

    ip_header(hdr, (uint16_t)(IP_HDR_SIZE + plen), ip_id_counter++, 0, ttl, proto, src, dst_ip);
    if (netconf_is_broadcast(dst_ip) || out->l3) {
        return ip_fragment_to(out, all_ones, hdr, payload, plen, mtu, ip_tx_buf);
    }
    if (!arp_lookup(out, route_ip, mac)) {
        ip_hold_put(out, route_ip, hdr, payload, plen, mtu);
        arp_request(out, route_ip);
        return 0;
    }
    return ip_fragment_to(out, mac, hdr, payload, plen, mtu, ip_tx_buf);
}

/** Whether a sender's IP_PMTUDISC_* value `pmtudisc` lets its datagram be
 * cut into fragments: all but DO and PROBE do, as Linux's ip_sk_ignore_df
 * says. */
static int ip_may_cut(int pmtudisc)
{
    return pmtudisc != IP_PMTUDISC_DO && pmtudisc != IP_PMTUDISC_PROBE;
}

/**
 * Choose the card a datagram from `src` to `dst` leaves by, as `ip_tx_opts`
 * says, into `*out`, NULL for the loopback backlog, and its next hop into
 * `*hop`. An address of this machine's is reached through the loopback backlog
 * whatever card `ifindex` names, as on Linux. A unicast route is looked up
 * with the sender's packet mark (`ip_mark`). Returns 0, -EINVAL for a
 * source in 127/8 and a destination that is not this machine's, or
 * -ENETUNREACH with no route. The caller holds net_lock.
 */
static int ip_tx_route(uint32_t *src, uint32_t dst, int ifindex, struct netdev **out, uint32_t *hop)
{
    struct netdev_rt row;
    uint32_t selected = 0;
    if (ip_is_local(dst)) {
        *out = 0;
        *hop = dst;
        selected = IP_IS_LOOPBACK(dst) ? IP_LOOPBACK_ADDR : dst;
    } else {
        if (IP_IS_LOOPBACK(*src))
            return -EINVAL;
        if (netdev_is_broadcast(dst)) {
            *out = ifindex ? netdev_route_on(dst, ifindex, hop) : ip_broadcast_iface(dst);
            *hop = dst;
            selected = !*out                ? 0
                       : dst == 0xFFFFFFFFu ? netdev_source(*out, 0, NETDEV_SCOPE_LINK)
                                            : netdev_source(*out, dst, NETDEV_SCOPE_LINK);
        } else {
            *out = netdev_route_lookup_mark(dst, ifindex, ip_mark, &row);
            if (*out) {
                *hop = row.gw ? row.gw : dst;
                selected = row.src;
            }
        }
        if (!*out)
            return -ENETUNREACH;
    }
    if (!*src || !ip_is_local(*src))
        *src = selected;
    return 0;
}

int ip_source_on(uint32_t dst, int ifindex, uint32_t *src)
{
    struct netdev *out;
    uint32_t flags = net_lock(), hop, selected = 0;
    int rc = ip_tx_route(&selected, dst, ifindex, &out, &hop);

    net_unlock(flags);
    if (!rc)
        *src = selected;
    return rc;
}

uint32_t ip_source(uint32_t dst)
{
    uint32_t src;

    return ip_source_on(dst, 0, &src) ? net_ip_addr : src;
}

/**
 * Run the packet hooks of LOCAL_OUT, then of POST_ROUTING (net_hook.h), on
 * the datagram of `*len` bytes in `ip_tx_buf` that leaves by `out`, whose
 * MTU is `mtu`. A datagram a hook changed is copied back, at most `mtu`
 * bytes, and `*len` set to its length. Returns NET_ACCEPT when it goes on,
 * NET_STOLEN when a hook took it, or NET_DROP when a hook dropped it or
 * gave it more bytes than its room.
 */
static int ip_hooks_tx(struct netdev *out, uint32_t *len, uint32_t mtu)
{
    struct net_pkt pkt;
    int verdict;

    pkt.data = ip_tx_buf;
    pkt.len = *len;
    pkt.room = mtu < ETH_MTU ? mtu : ETH_MTU;
    pkt.in = 0;
    pkt.out = out->index;
    pkt.mark = ip_mark;
    pkt.ns = ip_ns;
    verdict = net_hook_run(NET_HOOK_IPV4, NET_HOOK_LOCAL_OUT, &pkt);
    if (verdict == NET_ACCEPT) {
        verdict = net_hook_run(NET_HOOK_IPV4, NET_HOOK_POST_ROUTING, &pkt);
    }
    if (verdict != NET_ACCEPT) {
        return verdict;
    }
    if (pkt.data != ip_tx_buf) {
        if (pkt.len > pkt.room) {
            return NET_DROP;
        }
        k_memcpy(ip_tx_buf, pkt.data, pkt.len);
    }
    *len = pkt.len;
    return NET_ACCEPT;
}

/** The longest datagram to send to `dst_ip` by `out`: the path's MTU, or for
 * the modes of IP_MTU_DISCOVER that do not trust it the card's. */
static uint32_t ip_tx_mtu(const struct netdev *out, uint32_t dst_ip, int pmtudisc)
{
    if (pmtudisc == IP_PMTUDISC_INTERFACE || pmtudisc == IP_PMTUDISC_OMIT) {
        return out->mtu;
    }
    return ip_path_mtu(out, dst_ip);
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
 * ENOBUFS.
 */
int ip_tx_opts(uint32_t src, uint32_t dst_ip, uint8_t proto, const uint8_t *payload, uint16_t plen,
               uint8_t ttl, int pmtudisc, int ifindex)
{
    uint32_t total_len = (uint32_t)IP_HDR_SIZE + plen;
    uint32_t route_ip, mtu;
    struct cgroup *group = ip_group;
    uint16_t df;
    struct netdev *out;
    int local, r;

    ip_group = NULL; /* what is sent on the way is the stack's own */
    if (plen > IP_PAYLOAD_MAX) {
        klog(KLOG_WARN, "ip", "tx: payload of %d bytes is too large, refused", (int)plen);
        return -EMSGSIZE;
    }

    net_mib.ip_out_requests++;

    if (ip_ns && (!IP_IS_LOOPBACK(dst_ip) || !ip_ns->lo || !ip_ns->lo->up || !ip_ns->lo->ip)) {
        net_mib.ip_out_no_routes++;
        return -ENETUNREACH;
    }

    r = ip_tx_route(&src, dst_ip, ifindex, &out, &route_ip);
    if (r < 0) {
        if (r == -ENETUNREACH)
            net_mib.ip_out_no_routes++;
        return r;
    }
    local = IP_IS_LOOPBACK(dst_ip) || netdev_owns(dst_ip);
    if (!local && netconf_is_broadcast(dst_ip) && proto != IP_PROTO_UDP) {
        klog(KLOG_WARN, "ip", "tx: refused to broadcast a datagram that is not UDP");
        return -EOPNOTSUPP;
    }

    mtu = local ? NETDEV_LOOPBACK_MTU : ip_tx_mtu(out, dst_ip, pmtudisc);
    if (total_len > mtu && !ip_may_cut(pmtudisc)) {
        net_mib.ip_frag_fails++;
        return -EMSGSIZE;
    }
    if (net_group_refuses_tx(group, net_addr4(src), net_addr4(dst_ip), proto, payload, plen)) {
        return -EPERM;
    }
    if (total_len > mtu) {
        return ip_fragment(out, route_ip, src, dst_ip, proto, payload, plen, ttl, mtu);
    }

    df = pmtudisc == IP_PMTUDISC_DONT || pmtudisc == IP_PMTUDISC_OMIT ||
                 pmtudisc == IP_PMTUDISC_INTERFACE
             ? 0
             : IP_DF;
    ip_header(ip_tx_buf, (uint16_t)total_len, ip_id_counter++, df, ttl, proto, src, dst_ip);
    if (local) {
        return loop_put(ip_tx_buf, payload, plen);
    }
    k_memcpy(ip_tx_buf + IP_HDR_SIZE, payload, plen);
    r = ip_hooks_tx(out, &total_len, mtu);
    if (r != NET_ACCEPT) {
        return r == NET_DROP ? -EPERM : 0;
    }
    return ip_emit(out, route_ip, dst_ip, (uint16_t)total_len, ip_may_cut(pmtudisc) ? mtu : 0);
}

uint32_t ip_loop_dropped(void)
{
    uint32_t n = 0;
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        n += loop_softnet[c].dropped;
    }
    return n;
}

void ip_loop_softnet(int cpu, struct ip_softnet *out)
{
    out->processed = loop_softnet[cpu].processed;
    out->dropped = loop_softnet[cpu].dropped;
    out->squeezed = loop_softnet[cpu].squeezed;
}

void ip_loop_qlens(uint32_t *input, uint32_t *process)
{
    *input = loop_qlen;
    *process = loop_proc;
}

int ip_loop_pending(void)
{
    return loop_first != 0;
}

uint32_t ip_loop_peak(void)
{
    return loop_peak;
}

/* Datagrams a tick found on the backlog with every processor idle. */
static uint32_t loop_left_idle;

void ip_loop_count_idle(void)
{
    loop_left_idle += loop_qlen + loop_proc;
}

uint32_t ip_loop_left_idle(void)
{
    return loop_left_idle;
}

/* Datagrams delivered, counted by who drained them (`IP_LOOP_FROM_*`). */
static uint32_t loop_delivered[3];

uint32_t ip_loop_delivered(int from)
{
    return from >= 0 && from < 3 ? loop_delivered[from] : 0;
}

/**
 * Deliver the datagram at the head of the process queue and free it,
 * counting it on processor `cpu` and under `from`.
 */
static void loop_deliver(unsigned cpu, int from)
{
    struct loop_dgram *d = loop_first;
    const uint8_t *dg = (const uint8_t *)(d + 1);
    struct netdev *lo;
    int was = ip_rx_ifindex;

    ip_rx_ifindex = 0;
    ip_ns = d->ns;
    lo = d->len == 0 ? 0 : ip_ns ? ip_ns->lo : netdev_loopback();
    if (lo) {
        lo->rx_packets++;
        lo->rx_bytes += d->len;
    }
    if (d->len == 0) {
        /* dropped when its namespace ended */
    } else if ((dg[0] >> 4) == 6) {
        ip6_loop_rx(d->ifindex, dg, d->len);
    } else if (d->len <= 0xFFFFu) {
        ip_rx(dg, (uint16_t)d->len, 1);
    }
    ip_ns = 0;
    ip_rx_ifindex = was;
    loop_first = d->next;
    if (!loop_first) {
        loop_last = 0;
    }
    loop_proc--;
    kfree(d);
    loop_softnet[cpu].processed++;
    if (from >= 0 && from < 3) {
        loop_delivered[from]++;
    }
}

/**
 * Deliver up to `quota` datagrams, as Linux's process_backlog does: from
 * the process queue, and once it is empty from the whole input queue moved
 * onto it, until both are empty. Each delivery is followed by a reading of
 * the drain's stopwatch `watch`. Returns the datagrams delivered.
 */
static int loop_poll(unsigned cpu, int from, int quota, struct timer_watch *watch)
{
    int work = 0;

    for (;;) {
        while (loop_proc != 0) {
            loop_deliver(cpu, from);
            (void)timer_watch_us(watch);
            if (++work >= quota) {
                return work;
            }
        }
        if (loop_qlen == 0) {
            return work;
        }
        loop_proc = loop_qlen;
        loop_qlen = 0;
    }
}

/**
 * Each caller has interrupts off and has left any `net_lock` bracket of its
 * own, so every delivery finds the stack at rest, as a card's interrupt
 * does. A delivery may itself send onto the backlog (an acknowledgement, an
 * echo reply), behind the datagram being read, which leaves the process
 * queue only after `ip_rx` returns.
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
 * What is left is marked as the current thread's work
 * (WORK_LOOP), as Linux raises NET_RX_SOFTIRQ again, so that its next
 * return to user mode, after the interrupts held off meanwhile, drains it,
 * if the idle wait or the tick does not first.
 */
void ip_loop_drain_from(int from)
{
    int budget = netdev_budget;
    uint32_t usecs = netdev_budget_usecs < 0 ? 0u : (uint32_t)netdev_budget_usecs;
    struct timer_watch watch;
    unsigned cpu = arch_cpu_id();

    if (loop_draining) {
        return;
    }
    loop_draining = 1;
    timer_watch_start(&watch);
    while (loop_first) {
        budget -= loop_poll(cpu, from, LOOP_WEIGHT, &watch);
        if (budget <= 0 || timer_watch_us(&watch) >= usecs) {
            loop_softnet[cpu].squeezed++;
            break;
        }
    }
    if (loop_first) {
        proc_work_set(current_proc, WORK_LOOP);
    }
    loop_draining = 0;
}

void ip_loop_ns_gone(const struct netns *ns)
{
    struct loop_dgram *d;

    for (d = loop_first; d; d = d->next) {
        if (d->ns == ns) {
            d->len = 0;
        }
    }
}

void ip_loop_drain(void)
{
    ip_loop_drain_from(IP_LOOP_FROM_TICK);
}
