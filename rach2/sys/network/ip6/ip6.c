/*
 * ip6.c: the IPv6 layer, as ip6.h describes it: the choice of a source
 * address, the checks of a received datagram and of its extension headers,
 * and the transmit. The address helpers and the checksum are in addr6.c,
 * fragments in frag6.c and the path MTU in pmtu6.c.
 */

#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "ip6.h"
#include "route6.h"
#include "../net.h"
#include "../net_hook.h"
#include "../conntrack/conntrack.h"
#include "../tcp/tcp.h"
#include "../udp/udp.h"
#include "icmp6.h"
#include "frag6.h"
#include "nd6.h"
#include "../ip/ip.h"
#include "../core/byteorder.h"
#include "../core/rxblock.h"
#include "../ethernet/ethernet.h"
#include "../driver/netdev.h"
#include "../socket/raw.h"
#include "../../proc/percpu.h"
#include "../../mm/kheap.h"
#include "../../proc/refusal.h"

union net_mib6_cpu net_mib6_cpus[NR_CPUS] __attribute__((aligned(64)));

void net_mib6_read(struct net_counts6 *sum)
{
    int cpu;

    k_memset(sum, 0, sizeof(*sum));
    for (cpu = 0; cpu < NR_CPUS; cpu++) {
        net_counts_add((uint32_t *)sum, (const uint32_t *)&net_mib6_cpus[cpu].mib,
                       sizeof(*sum) / sizeof(uint32_t));
    }
}

/** The scope of RFC 6724 of a Linux scope number: a larger number is a
 * wider scope. */
static int scope_rank(int scope)
{
    switch (scope) {
    case NETDEV_SCOPE_HOST:
        return 1;
    case NETDEV_SCOPE_LINK:
        return 2;
    case NETDEV_SCOPE_SITE:
        return 5;
    default:
        return 14;
    }
}

/**
 * Whether the address `a` is a better source for `dst`, of scope rank
 * `want`, than `b`: rule 2 of RFC 6724, the smallest scope at least as wide
 * as the destination's, or the widest when none is; then rule 3, an address
 * that is not deprecated; then rule 7, a temporary address when `temp`,
 * use_tempaddr 2, and a public one otherwise, as Linux has it; then the
 * longest prefix shared with `dst`.
 */
static int better_source(const struct netdev_addr6 *a, const struct netdev_addr6 *b,
                         const uint8_t *dst, int want, int temp)
{
    int ra = scope_rank(a->scope), rb = scope_rank(b->scope);
    int da = (a->flags & NETDEV_A6_DEPRECATED) != 0, db = (b->flags & NETDEV_A6_DEPRECATED) != 0;
    int ta = (a->flags & NETDEV_A6_TEMPORARY) != 0, tb = (b->flags & NETDEV_A6_TEMPORARY) != 0;

    if (ra != rb) {
        if (ra < rb) {
            return ra >= want;
        }
        return rb < want;
    }
    if (da != db) {
        return db;
    }
    if (ta != tb) {
        return temp ? ta : tb;
    }
    return ip6_common_prefix(a->addr, dst) > ip6_common_prefix(b->addr, dst);
}

/** Select a source from the address arrays inside the caller's bracket. */
static int source_locked(const struct netdev *out, const uint8_t *dst, uint8_t *src)
{
    const struct netdev_addr6 *best = 0;
    int want, i;

    if (ip6_is_loopback(dst)) {
        k_memcpy(src, ip6_loopback, IP6_ADDR_LEN);
        return 0;
    }
    if (!ip6_is_multicast(dst) && netdev_owner6(dst)) {
        k_memcpy(src, dst, IP6_ADDR_LEN);
        return 0;
    }
    if (!out) {
        return -EADDRNOTAVAIL;
    }
    if (!ip6_is_multicast(dst) && !ip6_link_scoped(dst) && route6_preferred_source(out, dst, src))
        return 0;
    if (ip6_is_multicast(dst)) {
        want = scope_rank(ip6_link_scoped(dst) ? NETDEV_SCOPE_LINK : NETDEV_SCOPE_GLOBAL);
    } else {
        want = scope_rank(ip6_scope(dst));
    }
    for (i = 0; i < out->naddr6; i++) {
        const struct netdev_addr6 *a = &out->addr6[i];

        if (a->flags & (NETDEV_A6_TENTATIVE | NETDEV_A6_DADFAILED)) {
            continue;
        }
        if (!best || better_source(a, best, dst, want, nd6_prefer_temp(out))) {
            best = a;
        }
    }
    if (!best) {
        return -EADDRNOTAVAIL;
    }
    k_memcpy(src, best->addr, IP6_ADDR_LEN);
    return 0;
}

int ip6_source(const struct netdev *out, const uint8_t *dst, uint8_t *src)
{
    uint32_t flags = net_enter();
    int rc = source_locked(out, dst, src);

    net_unlock(flags);
    return rc;
}

/* The option types every node knows (RFC 8200, 4.2): one byte of padding,
 * and N bytes. */
#define IP6_OPT_PAD1 0
#define IP6_OPT_PADN 1

/** The datagram `dg` of `len` bytes as `icmp6_error` takes it, its length
 * held to 16 bits: an error quotes no more than 1232 bytes of it. */
static void ip6_param_problem(struct netdev *nd, const uint8_t *dg, uint32_t len, uint8_t code,
                              uint32_t pointer)
{
    icmp6_error(nd, dg, (uint16_t)(len > 0xffffu ? 0xffffu : len), ICMP6_PARAM_PROB, code, pointer);
}

/**
 * Process the options of the hop-by-hop or destination options header of
 * `hlen` bytes at offset `off` of `dg`. Padding is skipped; an option of
 * another type is one this machine does not know, and the top two bits of
 * its type say what to do (RFC 8200, 4.2): 00 skip it, 01 drop the
 * datagram, 10 drop it and send a parameter problem of code 2 pointing at
 * the type, and 11 do so only when the datagram was not sent to a group.
 * Router Alert, which multicast listener reports carry, is of the first
 * kind. Returns 0 to go on, or -1 when the datagram is dropped; an option
 * that runs past the header counts as a header error.
 */
static int ip6_options(struct netdev *nd, const uint8_t *dg, uint32_t len, uint32_t off,
                       uint32_t hlen)
{
    uint32_t p = off + 2, end = off + hlen;

    while (p < end) {
        uint8_t type = dg[p];

        if (type == IP6_OPT_PAD1) {
            p++;
            continue;
        }
        if (end - p < 2 || (uint32_t)dg[p + 1] + 2 > end - p) {
            net_mib6.ip6_in_hdr_errors++;
            return -1;
        }
        if (type != IP6_OPT_PADN) {
            switch (type >> 6) {
            case 0:
                break;
            case 1:
                net_mib6.ip6_in_hdr_errors++;
                return -1;
            case 3:
                if (ip6_is_multicast(dg + 24)) {
                    net_mib6.ip6_in_hdr_errors++;
                    return -1;
                }
                /* fall through */
            default:
                net_mib6.ip6_in_hdr_errors++;
                ip6_param_problem(nd, dg, len, ICMP6_PARAM_OPTION, p);
                return -1;
            }
        }
        p += (uint32_t)dg[p + 1] + 2;
    }
    return 0;
}

/**
 * Whether the destination `dst` of a datagram received on `nd`, NULL for
 * the loopback backlog, is this machine's. A link-local address belongs to one
 * link, so it is accepted only on the interface that holds it; another
 * address of any interface is accepted on any card, as IPv4's are.
 */
static int destined_here(struct netdev *nd, const uint8_t *dst)
{
    struct netdev *holder;

    if (ip6_is_multicast(dst)) {
        return nd && netdev_member6(nd, dst);
    }
    if (!nd && ip6_is_loopback(dst)) {
        return 1;
    }
    holder = netdev_owner6(dst);
    if (!holder) {
        return 0;
    }
    return !nd || !ip6_is_linklocal(dst) || holder == nd;
}

/**
 * Run the packet hooks of `point` (net_hook.h) on the datagram of `*len`
 * bytes at `*data` received on `nd`, NULL for the loopback backlog, with the
 * packet mark `*mark`, which a hook may replace with its own copy and its own
 * mark. Returns whether the datagram goes on.
 */
static int ip6_hooks_rx(int point, const struct netdev *nd, const uint8_t **data, uint32_t *len,
                        uint32_t *mark, struct ct_path *ct)
{
    struct net_pkt pkt;

    pkt.data = *data;
    pkt.len = *len;
    pkt.room = (uint32_t)IP6_HDR_SIZE + 0xFFFFu;
    pkt.in = nd ? nd->index : 0;
    pkt.out = 0;
    pkt.mark = *mark;
    pkt.ct = ct;
    pkt.ns = ip_ns;
    if (net_hook_run(NET_HOOK_IPV6, point, &pkt) != NET_ACCEPT) {
        return 0;
    }
    *data = pkt.data;
    *len = pkt.len;
    *mark = pkt.mark;
    return 1;
}

/** Take back into `buf`, of `room` bytes, the datagram a hook gave `pkt` in
 * a buffer of its own (net_hook.h): NET_ACCEPT, or NET_DROP for one past
 * `room`. */
static int ip6_hook_back(struct net_pkt *pkt, uint8_t *buf, uint32_t room)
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

/** Route a received IPv6 datagram destined for another machine. */
static void ip6_forward(struct netdev *in, const uint8_t *data, uint32_t len, uint32_t mark,
                        struct ct_path *ct);

/**
 * Check a datagram received on `nd`, NULL for the loopback backlog; `looped`
 * is set for a copy of this machine's own datagram to a group, which
 * `ip6_loop_rx` gives as the card's, and whose source is this machine's by
 * design.
 */
static void ip6_input(struct netdev *nd, const uint8_t *data, uint32_t len, int looped);

void ip6_rx(struct netdev *nd, const uint8_t *data, uint16_t len)
{
    ip6_input(nd, data, len, 0);
}

void ip6_loop_rx(int ifindex, const uint8_t *data, uint32_t len)
{
    struct netdev *nd = ifindex > 0 ? netdev_by_index(ifindex) : 0;
    int was = ip6_rx_link;

    if (nd && ip6_is_multicast(data + 24)) {
        ip6_input(nd, data, len, 1);
    } else {
        ip6_rx_link = ifindex > 0 ? ifindex : 0;
        ip6_input(0, data, len, 0);
        ip6_rx_link = was;
    }
}

/**
 * A datagram from the wire with this machine's source, or with ::1 at
 * either end, is a spoof no peer sends, and is dropped before any answer
 * could go to it, as `ip_rx` drops IPv4's martians. A group is no sender.
 * What lies past the payload length, an Ethernet frame's padding, is not
 * the datagram's. One from the loopback backlog carries its sender's packet
 * mark (`ip_rx_mark`), and one from a card none; the mark PRE_ROUTING
 * leaves is the one LOCAL_IN sees and a forwarded datagram is routed by, and
 * the one LOCAL_IN leaves is the one the sockets' filters read. No mark of a
 * datagram received becomes one of a datagram sent (`ip_mark`). A datagram
 * from a card for a unicast address that is not this machine's is
 * forwarded (`ip6_forward`).
 */
static void ip6_input(struct netdev *nd, const uint8_t *data, uint32_t len, int looped)
{
    const uint8_t *src, *dst;
    uint32_t mark = ip_rx_ifindex ? 0 : ip_rx_mark;
    uint16_t plen;
    struct ct_path ct = {0};

    if (nd && nd6_disabled(nd)) {
        return;
    }
    net_mib6.ip6_in_receives++;
    if (len < IP6_HDR_SIZE || (data[0] >> 4) != 6) {
        net_mib6.ip6_in_hdr_errors++;
        return;
    }
    plen = read16be(data + 4);
    if (plen == 0 || (uint32_t)IP6_HDR_SIZE + plen > len) {
        net_mib6.ip6_in_hdr_errors++;
        return;
    }
    len = (uint32_t)IP6_HDR_SIZE + plen;
    ct.looped = !nd || looped;
    ct.own = rx_block_bytes(data);
    if (!ip6_hooks_rx(NET_HOOK_PRE_ROUTING, nd, &data, &len, &mark, &ct)) {
        goto done;
    }
    ip_rx_mark = mark;
    src = data + 8;
    dst = data + 24;
    if (ip6_is_multicast(src) ||
        (nd && !looped && (ip6_is_loopback(src) || ip6_is_loopback(dst) || netdev_owner6(src)))) {
        net_mib6.ip6_in_addr_errors++;
        goto done;
    }
    if (ip6_is_multicast(dst)) {
        net_mib6.ip6_in_mcast_pkts++;
    }
    if (!destined_here(nd, dst)) {
        if (ip6_is_multicast(dst)) {
            /* a group no socket here joined, which no route forwards */
        } else if (nd && !looped) {
            ip6_forward(nd, data, len, mark, &ct);
        } else {
            net_mib6.ip6_in_addr_errors++;
        }
        goto done;
    }
    if (!ip6_hooks_rx(NET_HOOK_LOCAL_IN, nd, &data, &len, &mark, &ct)) {
        goto done;
    }
    ip_rx_mark = mark;

    ip6_walk(nd, data, len, IP6_HDR_SIZE, data[6], 6, 0);
done:
    kfree(ct.rewrite);
}

/**
 * Give the message at byte `off` of the datagram of `len` bytes at `dg`, of
 * next header `nh`, to the raw sockets and then to its protocol, as `ip6_walk`
 * says. One no protocol takes counts as delivered when a raw socket has that
 * protocol; otherwise the sender hears that the next header, whose field is
 * at byte `nhoff`, is unknown.
 */
static void ip6_deliver(struct netdev *nd, const uint8_t *dg, uint32_t len, uint32_t off,
                        uint8_t nh, uint32_t nhoff)
{
    const uint8_t *dst = dg + 24, *msg = dg + off;
    uint16_t mlen = (uint16_t)(len - off);
    int ifindex;

    if (nd) {
        ifindex = nd->index;
    } else if (netdev_owner6(dst)) {
        ifindex = netdev_owner6(dst)->index;
    } else {
        ifindex = netdev_loopback() ? netdev_loopback()->index : 0;
    }
    if (!raw6_rx(ifindex, dg, nh, msg, mlen) && nh != IP6_NH_TCP && nh != IP6_NH_UDP &&
        nh != IP6_NH_ICMP6) {
        net_mib6.ip6_in_unknown_protos++;
        ip6_param_problem(nd, dg, len, ICMP6_PARAM_NEXTHEADER, nhoff);
        return;
    }
    net_mib6.ip6_in_delivers++;
    if (nh == IP6_NH_TCP) {
        tcp6_rx(ifindex, dg + 8, dst, msg, mlen);
    } else if (nh == IP6_NH_UDP) {
        if (udp6_rx(ifindex, dg, msg, mlen) < 0) {
            icmp6_error(nd, dg, (uint16_t)(len > 1280 ? 1280 : len), ICMP6_DST_UNREACH, 4, 0);
        }
    } else if (nh == IP6_NH_ICMP6) {
        icmp6_rx(nd, dg + 8, dst, dg[7], msg, mlen);
    }
}

/**
 * The headers come one after another, each naming the next, until an
 * upper layer's or the end of the chain. Every extension header is a
 * multiple of 8 bytes and at least 8 long, so the walk moves forward at
 * each step and ends within the datagram. The interface a raw socket
 * reports a message arrived on is the card's, or for the loopback backlog the
 * one that holds the destination, else `lo`.
 */
void ip6_walk(struct netdev *nd, const uint8_t *dg, uint32_t len, uint32_t off, uint8_t nh,
              uint32_t nhoff, int reassembled)
{
    uint32_t hlen;

    for (;;) {
        switch (nh) {
        case IP6_NH_HOPOPTS:
            if (off != IP6_HDR_SIZE) {
                net_mib6.ip6_in_unknown_protos++;
                ip6_param_problem(nd, dg, len, ICMP6_PARAM_NEXTHEADER, nhoff);
                return;
            }
            /* fall through */
        case IP6_NH_DSTOPTS:
        case IP6_NH_ROUTING:
            if (len - off < 8 || (hlen = ((uint32_t)dg[off + 1] + 1) * 8) > len - off) {
                net_mib6.ip6_in_hdr_errors++;
                return;
            }
            if (nh != IP6_NH_ROUTING) {
                if (ip6_options(nd, dg, len, off, hlen) != 0) {
                    return;
                }
            } else if (dg[off + 3] != 0) {
                /* Segments left: no routing type is one this machine acts
                 * on, type 0 being deprecated (RFC 5095) and the others
                 * off, as on Linux by default. */
                net_mib6.ip6_in_hdr_errors++;
                ip6_param_problem(nd, dg, len, ICMP6_PARAM_HEADER, off + 2);
                return;
            }
            nhoff = off;
            nh = dg[off];
            off += hlen;
            break;
        case IP6_NH_FRAGMENT:
            if (len - off < IP6_FRAG_HDR_SIZE || reassembled) {
                net_mib6.ip6_in_hdr_errors++;
                return;
            }
            if ((read16be(dg + off + 2) & (IP6_FRAG_OFFSET | IP6_FRAG_MORE)) != 0) {
                frag6_input(nd, dg, len, off, nhoff);
                return;
            }
            /* An atomic fragment, at offset 0 with no more to come, is the
             * whole datagram, and needs no queue (RFC 6946). */
            net_mib6.ip6_reasm_reqds++;
            net_mib6.ip6_reasm_oks++;
            nhoff = off;
            nh = dg[off];
            off += IP6_FRAG_HDR_SIZE;
            break;
        case IP6_NH_NONE:
            net_mib6.ip6_in_delivers++;
            return;
        default:
            ip6_deliver(nd, dg, len, off, nh, nhoff);
            return;
        }
    }
}

void ip6_header(uint8_t *buf, const uint8_t *src, const uint8_t *dst, uint8_t nh, uint16_t plen,
                uint8_t hlim)
{
    buf[0] = 0x60; /* version 6, traffic class 0 */
    buf[1] = 0;
    buf[2] = 0; /* flow label 0 */
    buf[3] = 0;
    write16be(buf + 4, plen);
    buf[6] = nh;
    buf[7] = hlim;
    k_memcpy(buf + 8, src, IP6_ADDR_LEN);
    k_memcpy(buf + 24, dst, IP6_ADDR_LEN);
}

void ip6_set_class(uint8_t *buf, uint8_t tclass)
{
    buf[0] = (uint8_t)(0x60 | (tclass >> 4));
    buf[1] = (uint8_t)(((tclass & 0x0f) << 4) | (buf[1] & 0x0f));
}

int ip6_emit(struct netdev *out, const uint8_t *via, const uint8_t *buf, uint32_t len, uint32_t mtu)
{
    uint8_t mac[6];
    int sent;

    if (out->loopback) {
        if (ip_loop_put(buf, len) != 0) {
            net_mib6.ip6_out_discards++;
            return -ENOBUFS;
        }
        return 0;
    }
    if (!ip6_is_multicast(via) && !out->l3) {
        return nd6_output(out, via, buf, (uint16_t)len, mtu);
    }
    if (ip6_is_multicast(via)) {
        net_mib6.ip6_out_mcast_pkts++;
    }
    ip6_mcast_mac(via, mac);
    sent = ethernet_tx(out, mac, ETH_TYPE_IPV6, buf, (uint16_t)len);
    if (sent == ETHERNET_TX_TOOLONG) {
        return -EMSGSIZE;
    }
    if (sent != NETDEV_TX_OK) {
        net_mib6.ip6_out_discards++;
        return -ENOBUFS;
    }
    return 0;
}

void ip6_forget_dev(struct netdev *nd)
{
    frag6_forget(nd);
}

/* The datagram being sent, a buffer for each processor, so that two sends
 * need not share one. */
static uint8_t ip6_tx_bufs[NR_CPUS][IP6_MTU];
#define ip6_tx_buf (ip6_tx_bufs[arch_cpu_id()])

/* The hop-by-hop options header that carries a router alert for MLD
 * (RFC 2711): next header, length 0, the alert of value 0, and two bytes of
 * PadN. The next header is filled in. */
#define IP6_RTALERT_LEN 8

int ip6_tx(const uint8_t *src, const uint8_t *dst, int ifindex, uint8_t nh, const uint8_t *payload,
           uint16_t plen, uint8_t hlim)
{
    return ip6_tx_opts(src, dst, ifindex, nh, payload, plen, hlim, 0);
}

/**
 * The route comes first, since the interface decides the source. A
 * datagram for this machine goes round the loopback backlog, whose drain gives
 * it to `ip6_rx`, so that a send never runs the receive path inside the
 * sender's own call, as `ip_tx_from` keeps IPv4's. A source of ::1 may
 * reach only this machine, which no card may carry. A unicast next hop is
 * the neighbour cache's (`nd6_output`), which may hold the datagram while
 * it asks. A datagram with a router alert is MLD's, small enough never to
 * be fragmented. While a packet hook of LOCAL_OUT or POST_ROUTING is
 * registered, every datagram is built whole and sent by `ip6_tx_hooked`.
 * With none, a datagram past this file's buffer can only be one for the
 * loopback backlog, whose MTU is `lo`'s, and goes onto the backlog in two
 * parts, the header from the buffer and the payload where it lies, and
 * fragments are cut from the payload where it lies. The datagram is the
 * network namespace `ip_ns`'s: its routes, its interfaces, its `lo` and its
 * hooks, whether a socket of that namespace sends it or the stack answers
 * one received there.
 */
/**
 * Send the whole datagram of `len` bytes at `dg` by `out` to the next hop
 * `via`: as one datagram within the path's MTU (`ip6_emit`), onto the
 * loopback backlog for `lo`, or else in fragments (`frag6_output`), which a
 * datagram with a hop-by-hop header, MLD's, is never cut into. A datagram in
 * `ip6_tx_buf` is copied out before it is cut, since a neighbour
 * solicitation sent meanwhile is built there. `ifindex` and `opts` are
 * `ip6_tx_opts`'s: with IP6_TXF_LOOP a datagram to a group `out` is a
 * member of is given to this machine too, and with IP6_TXF_LINK one for
 * `lo` goes onto the backlog with `ifindex`. Returns `ip6_emit`'s or
 * `frag6_output`'s result, -EMSGSIZE or -ENOBUFS.
 */
static int ip6_out_whole(struct netdev *out, const uint8_t *via, const uint8_t *dg, uint32_t len,
                         int ifindex, int opts)
{
    const uint8_t *dst = dg + 24;
    uint32_t mtu = ip6_path_mtu(out, dst);
    uint8_t *copy = 0;
    int r, looped;

    if (len > mtu) {
        if (dg[6] == IP6_NH_HOPOPTS) {
            return -EMSGSIZE;
        }
        if (dg == ip6_tx_buf) {
            copy = kmalloc(len);
            if (!copy) {
                net_mib6.ip6_out_discards++;
                return call_refused_note(-ENOBUFS);
            }
            k_memcpy(copy, dg, len);
            dg = copy;
        }
        r = frag6_output(out, via, dg + 8, dg + 24, dg[6], dg + IP6_HDR_SIZE,
                         (uint16_t)(len - IP6_HDR_SIZE), dg[7],
                         (uint8_t)(((dg[0] & 0x0f) << 4) | (dg[1] >> 4)), mtu);
        kfree(copy);
        return r;
    }
    if (out->loopback && (opts & IP6_TXF_LINK) && ifindex > 0) {
        if (ip_loop_put_on(dg, len, ifindex) != 0) {
            net_mib6.ip6_out_discards++;
            return -ENOBUFS;
        }
        return 0;
    }
    if ((opts & IP6_TXF_LOOP) && !out->loopback && ip6_is_multicast(dst) &&
        netdev_member6(out, dst)) {
        /* The copy is this machine's to receive whether or not the wire
         * takes the original, as Linux loops it back before the card, and
         * Linux takes it with GFP_ATOMIC. */
        looped = ip_loop_put_on(dg, len, out->index) == 0;
        if (!looped) {
            net_mib6.ip6_out_discards++;
            call_refused_forget();
        }
        r = ip6_emit(out, via, dg, len, dg[6] == IP6_NH_HOPOPTS ? 0 : mtu);
        if (r != 0 && looped) {
            call_refused_forget();
        }
        return r;
    }
    return ip6_emit(out, via, dg, len, dg[6] == IP6_NH_HOPOPTS ? 0 : mtu);
}

/** `ip6_out_whole` with what lies behind the cards taken (`net_link_lock`),
 * which a datagram for `lo` needs only to be cut. */
static int ip6_out_linked(struct netdev *out, const uint8_t *via, const uint8_t *dg, uint32_t len,
                          int ifindex, int opts)
{
    int r;

    if (out->loopback && len <= ip6_path_mtu(out, dg + 24)) {
        return ip6_out_whole(out, via, dg, len, ifindex, opts);
    }
    net_link_lock();
    r = ip6_out_whole(out, via, dg, len, ifindex, opts);
    net_link_unlock();
    return r;
}

/** `ip6_emit` of a datagram that may not be cut, with what lies behind the
 * cards taken unless it goes onto the loopback backlog. */
static int ip6_emit_linked(struct netdev *out, const uint8_t *via, const uint8_t *dg, uint32_t len)
{
    int r;

    if (out->loopback) {
        return ip6_emit(out, via, dg, len, 0);
    }
    net_link_lock();
    r = ip6_emit(out, via, dg, len, 0);
    net_link_unlock();
    return r;
}

/**
 * Run the packet hooks of LOCAL_OUT and POST_ROUTING on the whole datagram of
 * `len` bytes at `dg`, `ip6_tx_buf` or a block of `len`, that this machine
 * sends by `*out` toward `via`, the sender's card being `ifindex`, 0 for any,
 * and its options `opts`. A destination LOCAL_OUT changed is routed again, as
 * Linux's ip6_route_me_harder routes it, into `*out` and `via`, and
 * POST_ROUTING sees the card of that route. Returns the datagram's length,
 * which a hook may have changed, with `ip_mark` the mark the hooks left,
 * for the caller to put back; 0 when a hook took the datagram; -EPERM when
 * one dropped it; or -ENETUNREACH with no route to a changed destination.
 */
static int32_t ip6_hooks_tx(struct netdev **out, uint8_t *via, uint8_t *dg, uint32_t len,
                            int ifindex, int opts)
{
    uint32_t room = dg == ip6_tx_buf ? (uint32_t)sizeof(ip6_tx_buf) : len;
    uint8_t dst[IP6_ADDR_LEN];
    struct net_pkt pkt;
    struct ct_path ct = {0};
    int verdict;
    int32_t r;

    k_memcpy(dst, dg + 24, IP6_ADDR_LEN);
    ct.own = dg;
    pkt.data = dg;
    pkt.len = len;
    pkt.room = room;
    pkt.in = 0;
    pkt.out = (*out)->index;
    pkt.mark = ip_mark;
    pkt.ct = &ct;
    pkt.ns = ip_ns;
    verdict = net_hook_run(NET_HOOK_IPV6, NET_HOOK_LOCAL_OUT, &pkt);
    if (verdict == NET_ACCEPT) {
        verdict = ip6_hook_back(&pkt, dg, room);
    }
    if (verdict == NET_ACCEPT && !ip6_equal(dg + 24, dst)) {
        ip_mark = pkt.mark;
        if (opts & IP6_TXF_ONLINK) {
            k_memcpy(via, dg + 24, IP6_ADDR_LEN);
        } else {
            *out = ip6_route(dg + 24, ifindex, via);
        }
        if (!*out) {
            kfree(ct.rewrite);
            return -ENETUNREACH;
        }
        pkt.out = (*out)->index;
    }
    if (verdict == NET_ACCEPT) {
        verdict = net_hook_run(NET_HOOK_IPV6, NET_HOOK_POST_ROUTING, &pkt);
    }
    if (verdict == NET_ACCEPT) {
        verdict = ip6_hook_back(&pkt, dg, room);
    }
    if (verdict == NET_ACCEPT) {
        ip_mark = pkt.mark;
        r = (int32_t)pkt.len;
    } else {
        r = verdict == NET_DROP ? -EPERM : 0;
    }
    kfree(ct.rewrite);
    return r;
}

/** Whether a packet hook sees what this machine sends by IPv6. */
static int ip6_tx_is_hooked(void)
{
    return net_hook_any(NET_HOOK_IPV6, NET_HOOK_LOCAL_OUT) ||
           net_hook_any(NET_HOOK_IPV6, NET_HOOK_POST_ROUTING);
}

/**
 * The send of `ip6_tx_opts` while a packet hook of LOCAL_OUT or
 * POST_ROUTING is registered, of the datagram whose header and extension
 * header, the router alert of IP6_TXF_RTALERT in `opts`, are built in
 * `ip6_tx_buf`, and whose `plen` bytes of
 * payload are at `payload`, routed by `out` toward `via`. It is gathered
 * whole, in `ip6_tx_buf` when it fits and in a block of the heap otherwise,
 * so that the hooks see it before it is cut into fragments
 * (`ip6_hooks_tx`); then it leaves as `ip6_out_whole` sends it. Returns as
 * `ip6_tx_opts` does, or as `ip6_hooks_tx` does when the hooks end it.
 */
static int ip6_tx_hooked(struct netdev *out, uint8_t *via, const uint8_t *payload, uint16_t plen,
                         int ifindex, int opts)
{
    uint32_t hlen = IP6_HDR_SIZE + ((opts & IP6_TXF_RTALERT) ? IP6_RTALERT_LEN : 0);
    uint32_t len = hlen + plen, mark = ip_mark;
    uint8_t *dg = len <= sizeof(ip6_tx_buf) ? ip6_tx_buf : kmalloc(len);
    int32_t r;

    if (!dg) {
        net_mib6.ip6_out_discards++;
        return call_refused_note(-ENOBUFS);
    }
    if (dg != ip6_tx_buf) {
        k_memcpy(dg, ip6_tx_buf, hlen);
    }
    k_memcpy(dg + hlen, payload, plen);
    r = ip6_hooks_tx(&out, via, dg, len, ifindex, opts);
    if (r > 0) {
        r = ip6_out_linked(out, via, dg, (uint32_t)r, ifindex, opts);
    }
    ip_mark = mark;
    if (dg != ip6_tx_buf) {
        kfree(dg);
    }
    return (int)r;
}

int ip6_tx_opts(const uint8_t *src, const uint8_t *dst, int ifindex, uint8_t nh,
                const uint8_t *payload, uint16_t plen, uint8_t hlim, int opts)
{
    static const uint8_t alert[IP6_RTALERT_LEN] = {0, 0, 5, 2, 0, 0, 1, 0};
    uint8_t via[IP6_ADDR_LEN], from[IP6_ADDR_LEN];
    uint32_t ext = (opts & IP6_TXF_RTALERT) ? IP6_RTALERT_LEN : 0;
    uint32_t total = (uint32_t)IP6_HDR_SIZE + ext + plen;
    uint32_t mtu;
    struct cgroup *group = ip_group;
    struct netdev *out;
    int r;

    ip_group = NULL; /* a solicitation on the way is the stack's own */
    net_mib6.ip6_out_requests++;
    if (ip6_is_unspecified(dst) || ip6_is_v4mapped(dst)) {
        return -EINVAL;
    }
    if (opts & IP6_TXF_ONLINK) {
        out = netdev_by_index(ifindex);
        if (out && (out->ns != ip_ns || !out->up || out->loopback || nd6_disabled(out))) {
            out = 0;
        }
        if (!out) {
            return -ENETUNREACH;
        }
        k_memcpy(via, dst, IP6_ADDR_LEN);
    } else {
        out = ip6_route(dst, ifindex, via);
    }
    if (!out) {
        if (ifindex == 0 && ip6_link_scoped(dst) && route6_cards_here(0) > 1) {
            return -EINVAL;
        }
        return -ENETUNREACH;
    }
    if ((opts & IP6_TXF_UNSPEC) && !out->loopback) {
        k_memset(from, 0, IP6_ADDR_LEN);
    } else if (!src || ip6_is_unspecified(src)) {
        r = ip6_source(out, dst, from);
        if (r != 0) {
            return r;
        }
    } else {
        if (!ip6_is_loopback(src) && !netdev_owner6(src)) {
            return -EINVAL;
        }
        if (ip6_is_loopback(src) && !out->loopback) {
            return -EINVAL;
        }
        k_memcpy(from, src, IP6_ADDR_LEN);
    }

    mtu = ip6_path_mtu(out, dst);
    if (total > mtu && ext) {
        return -EMSGSIZE;
    }
    if (net_group_refuses_tx(group, net_addr6(from, 0), net_addr6(dst, 0), nh, payload, plen)) {
        return -EPERM;
    }
    ip6_header(ip6_tx_buf, from, dst, ext ? IP6_NH_HOPOPTS : nh, (uint16_t)(ext + plen), hlim);
    ip6_set_class(ip6_tx_buf, IP6_TXF_CLASS_OF(opts));
    if (ext) {
        k_memcpy(ip6_tx_buf + IP6_HDR_SIZE, alert, IP6_RTALERT_LEN);
        ip6_tx_buf[IP6_HDR_SIZE] = nh;
    }
    if (ip6_tx_is_hooked()) {
        return ip6_tx_hooked(out, via, payload, plen, ifindex, opts);
    }
    if (total > mtu) {
        net_link_lock();
        r = frag6_output(out, via, from, dst, nh, payload, plen, hlim, IP6_TXF_CLASS_OF(opts), mtu);
        net_link_unlock();
        return r;
    }
    if (total > sizeof(ip6_tx_buf)) {
        if (!out->loopback) {
            return -EMSGSIZE;
        }
        if (ip_loop_put_parts(ip6_tx_buf, IP6_HDR_SIZE, payload, plen, 0) != 0) {
            net_mib6.ip6_out_discards++;
            return -ENOBUFS;
        }
        return 0;
    }
    k_memcpy(ip6_tx_buf + IP6_HDR_SIZE + ext, payload, plen);
    return ip6_out_linked(out, via, ip6_tx_buf, total, ifindex, opts);
}

/**
 * No source is chosen and nothing in the header is checked against this
 * machine's addresses: the caller is privileged, and a datagram that names
 * another source on purpose is the point of such a socket. The hooks see a
 * copy in `ip6_tx_buf`, which holds the largest that may leave by a card; one
 * for `lo` past it takes a block of the heap. What they leave may have a
 * route with a smaller MTU, and is refused as the caller's own would be,
 * since nothing cuts a datagram whose header the caller wrote.
 */
int ip6_tx_whole(const uint8_t *dg, uint32_t len, const uint8_t *dst, int ifindex)
{
    uint8_t via[IP6_ADDR_LEN], *copy;
    struct cgroup *group = ip_group;
    uint32_t mark = ip_mark;
    struct netdev *out;
    int32_t r;

    ip_group = NULL;
    if (len < IP6_HDR_SIZE || (dg[0] >> 4) != 6 ||
        (uint32_t)read16be(dg + 4) + IP6_HDR_SIZE != len) {
        return -EINVAL;
    }
    net_mib6.ip6_out_requests++;
    if (ip6_is_unspecified(dst) || ip6_is_v4mapped(dst)) {
        return -EINVAL;
    }
    out = ip6_route(dst, ifindex, via);
    if (!out) {
        return ifindex == 0 && ip6_link_scoped(dst) && route6_cards_here(0) > 1 ? -EINVAL
                                                                                : -ENETUNREACH;
    }
    if (len > ip6_path_mtu(out, dst)) {
        return -EMSGSIZE;
    }
    if (net_group_refuses_tx(group, net_addr6(dg + 8, 0), net_addr6(dg + 24, 0), dg[6],
                             dg + IP6_HDR_SIZE, len - IP6_HDR_SIZE)) {
        return -EPERM;
    }
    if (!ip6_tx_is_hooked()) {
        return ip6_emit_linked(out, via, dg, len);
    }
    copy = len <= sizeof(ip6_tx_buf) ? ip6_tx_buf : kmalloc(len);
    if (!copy) {
        net_mib6.ip6_out_discards++;
        return call_refused_note(-ENOBUFS);
    }
    k_memcpy(copy, dg, len);
    r = ip6_hooks_tx(&out, via, copy, len, ifindex, 0);
    if (r > 0) {
        len = (uint32_t)r;
        r = len > ip6_path_mtu(out, copy + 24) ? -EMSGSIZE : ip6_emit_linked(out, via, copy, len);
    }
    ip_mark = mark;
    if (copy != ip6_tx_buf) {
        kfree(copy);
    }
    return (int)r;
}

/* The datagram being forwarded, a buffer for each processor: a copy of the
 * one received, whose hop limit changes on the way through. */
static uint8_t ip6_fwd_bufs[NR_CPUS][IP6_MTU];
#define ip6_fwd_buf (ip6_fwd_bufs[arch_cpu_id()])

/** `icmp6_error` about the datagram of `len` bytes at `dg`, received on
 * `in`, with its length held to 16 bits. */
static void ip6_fwd_error(struct netdev *in, const uint8_t *dg, uint32_t len, uint8_t type,
                          uint8_t code, uint32_t param)
{
    icmp6_error(in, dg, (uint16_t)(len > 0xffffu ? 0xffffu : len), type, code, param);
}

/**
 * The card the datagram of `len` bytes at `data`, received on `in` with the
 * packet mark `mark`, is forwarded by, with its route in `row` and the
 * outgoing link's MTU in `*mtu`, as `ip6_forward` says; NULL, the datagram
 * counted and answered, when it may not go on.
 */
static struct netdev *ip6_forward_route(struct netdev *in, const uint8_t *data, uint32_t len,
                                        uint32_t mark, struct route6_row *row, uint32_t *mtu)
{
    const uint8_t *src = data + 8, *dst = data + 24;
    struct netdev *out;
    uint32_t hlen;

    if (ip6_is_unspecified(dst) || ip6_is_linklocal(dst)) {
        net_mib6.ip6_in_addr_errors++;
        return 0;
    }
    if (data[6] == IP6_NH_HOPOPTS) {
        if (len - IP6_HDR_SIZE < 8 ||
            (hlen = ((uint32_t)data[IP6_HDR_SIZE + 1] + 1) * 8) > len - IP6_HDR_SIZE) {
            net_mib6.ip6_in_hdr_errors++;
            return 0;
        }
        if (ip6_options(in, data, len, IP6_HDR_SIZE, hlen) != 0) {
            return 0;
        }
    }
    out = route6_input(dst, src, in->index, mark, row);
    if (!out) {
        if (row->type != NETDEV_RTN_BLACKHOLE) {
            net_mib6.ip6_in_no_routes++;
            ip6_fwd_error(in, data, len, ICMP6_DST_UNREACH,
                          row->type == NETDEV_RTN_PROHIBIT ? ICMP6_DST_ADMIN : ICMP6_DST_NOROUTE,
                          0);
        }
        return 0;
    }
    if (data[7] <= 1) {
        net_mib6.ip6_in_hdr_errors++;
        ip6_fwd_error(in, data, len, ICMP6_TIME_EXCEEDED, ICMP6_TIME_HOPLIMIT, 0);
        return 0;
    }
    if (out != in && (ip6_is_unspecified(src) || ip6_is_loopback(src) || ip6_is_linklocal(src))) {
        if (ip6_is_linklocal(src)) {
            ip6_fwd_error(in, data, len, ICMP6_DST_UNREACH, ICMP6_DST_SCOPE, 0);
        }
        net_mib6.ip6_in_addr_errors++;
        return 0;
    }
    *mtu = nd6_link_mtu(out) < IP6_MTU_MIN ? IP6_MTU_MIN : nd6_link_mtu(out);
    if (len > *mtu) {
        net_mib6.ip6_in_too_big_errors++;
        net_mib6.ip6_frag_fails++;
        ip6_fwd_error(in, data, len, ICMP6_PACKET_TOO_BIG, 0, *mtu);
        return 0;
    }
    return out;
}

/**
 * Forward the datagram of `len` bytes at `data`, received whole and valid on
 * `in` for a unicast address that is not this machine's, with the packet
 * mark `mark` PRE_ROUTING left it, as Linux's ip6_route_input and
 * ip6_forward do.
 *
 * The namespace must forward (`nd6_forwarding`), else the datagram counts in
 * InAddrErrors, as it did before forwarding was turned on; and the frame must
 * have been sent to the card's own station address. One to ::, or to a
 * link-local address, which no router passes on, counts in InAddrErrors. A
 * hop-by-hop header is read as a router must read it (`ip6_options`). The
 * route is the one the rules choose for the card, the source and the mark
 * (`route6_input`): with none, or one of type unreachable, the source hears
 * no route, and with one of type prohibit, administratively prohibited, both
 * counted in InNoRoutes; blackhole drops in silence. A hop limit of 1 or 0
 * gives time exceeded and counts in InHdrErrors. Leaving by another card, a
 * source of :: or ::1 counts in InAddrErrors, and a link-local one, which
 * may not leave its link, hears beyond scope too. A datagram past the
 * outgoing link's MTU, 1280 at least, gives packet too big with that MTU,
 * counted in InTooBigErrors and FragFails, since a router never fragments.
 *
 * What passes is copied, its hop limit lowered, and meets the hooks of
 * FORWARD, then of POST_ROUTING, each of which may change it or its mark; it
 * counts in OutForwDatagrams once FORWARD has passed it, and leaves by
 * `ip6_emit` toward the route's gateway or the datagram's destination. No
 * redirect is sent for a datagram that leaves by the card it came in by.
 */
static void ip6_forward(struct netdev *in, const uint8_t *data, uint32_t len, uint32_t mark,
                        struct ct_path *ct)
{
    uint8_t via[IP6_ADDR_LEN];
    struct route6_row row;
    struct netdev *out;
    struct net_pkt pkt;
    uint32_t mtu = 0, room;
    uint8_t *dg;
    int verdict;

    if (in->ns != ip_ns || !nd6_forwarding(in)) {
        net_mib6.ip6_in_addr_errors++;
        return;
    }
    out = ip_rx_to_host ? ip6_forward_route(in, data, len, mark, &row, &mtu) : 0;
    if (!out) {
        return;
    }
    dg = len <= sizeof(ip6_fwd_buf) ? ip6_fwd_buf : kmalloc(len);
    if (!dg) {
        net_mib6.ip6_in_discards++;
        return;
    }
    room = dg == ip6_fwd_buf ? (uint32_t)sizeof(ip6_fwd_buf) : len;
    k_memcpy(dg, data, len);
    rx_block_done();
    ct->own = dg;
    dg[7]--;
    pkt.data = dg;
    pkt.len = len;
    pkt.room = room;
    pkt.in = in->index;
    pkt.out = out->index;
    pkt.mark = mark;
    pkt.ct = ct;
    pkt.ns = ip_ns;
    verdict = net_hook_run(NET_HOOK_IPV6, NET_HOOK_FORWARD, &pkt);
    if (verdict == NET_ACCEPT) {
        verdict = ip6_hook_back(&pkt, dg, room);
    }
    if (verdict == NET_ACCEPT) {
        net_mib6.ip6_out_forw_datagrams++;
        verdict = net_hook_run(NET_HOOK_IPV6, NET_HOOK_POST_ROUTING, &pkt);
    }
    if (verdict == NET_ACCEPT) {
        verdict = ip6_hook_back(&pkt, dg, room);
    }
    if (verdict == NET_ACCEPT) {
        if (pkt.len > mtu) {
            net_mib6.ip6_frag_fails++;
            ip6_fwd_error(in, dg, pkt.len, ICMP6_PACKET_TOO_BIG, 0, mtu);
        } else {
            k_memcpy(via, ip6_is_unspecified(row.gw) ? dg + 24 : row.gw, IP6_ADDR_LEN);
            (void)ip6_emit(out, via, dg, pkt.len, 0);
        }
    }
    if (dg != ip6_fwd_buf) {
        kfree(dg);
    }
}
