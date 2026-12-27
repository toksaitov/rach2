/* Update address and transport checksums for NAT, including ICMP quotes. */

#include "nat.h"
#include "../conntrack/conntrack.h"
#include "../core/byteorder.h"
#include "../driver/netdev.h"
#include "../ip/ip.h"
#include "../ip6/ip6.h"
#include "../net_hook.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../proc/ns.h"

#define UDP_CHECKSUM 6u
#define TCP_CHECKSUM 16u

/** The packet's bytes to change: those of the path itself, where they are its
 * own, which needs no memory, or its writable copy, made large enough for this
 * hook. */
static uint8_t *nat_copy(struct net_pkt *pkt)
{
    struct ct_path *ct = pkt->ct;

    if (ct->own && ct->own == pkt->data) {
        return ct->own;
    }
    if (ct->rewrite == pkt->data) {
        return ct->rewrite;
    }
    if (ct->room < pkt->len) {
        uint8_t *buf = kmalloc(pkt->len);

        if (!buf) {
            return NULL;
        }
        kfree(ct->rewrite);
        ct->rewrite = buf;
        ct->room = pkt->len;
    }
    k_memcpy(ct->rewrite, pkt->data, pkt->len);
    pkt->data = ct->rewrite;
    return ct->rewrite;
}

/** Add an address difference to the uncomplemented ones' complement sum. */
static uint32_t nat_delta(uint32_t sum, const uint8_t *old, const uint8_t *new, unsigned len)
{
    unsigned i;

    for (i = 0; i < len; i += 2) {
        sum += (uint16_t)~read16be(old + i) + read16be(new + i);
    }
    return sum;
}

/** Fold a transport sum into its checksum field. UDP transmits zero as -0. */
static void nat_checksum(uint8_t *at, uint32_t sum, int udp)
{
    while (sum >> 16) {
        sum = (sum & 0xffffu) + (sum >> 16);
    }
    write16be(at, udp && sum == 0xffffu ? 0xffffu : (uint16_t)(0xffffu ^ sum));
}

/** Return the transport checksum's offset within the upper header. */
static unsigned nat_check_offset(unsigned proto)
{
    if (proto == IP_PROTO_TCP) {
        return TCP_CHECKSUM;
    }
    return proto == IP_PROTO_UDP ? UDP_CHECKSUM : 2;
}

/** Rewrite addresses and repair the IPv4 header checksum. */
static void nat_addresses(uint8_t *data, const struct ct_tuple *to)
{
    if (to->family == NET_HOOK_IPV4) {
        k_memcpy(data + 12, to->src, 4);
        k_memcpy(data + 16, to->dst, 4);
        write16be(data + 10, 0);
        write16be(data + 10, ip_checksum(data, (data[0] & 15u) * 4u));
    } else {
        k_memcpy(data + 8, to->src, 16);
        k_memcpy(data + 24, to->dst, 16);
    }
}

/** Rewrite a complete or quoted datagram. A truncated quote can omit the
 * TCP checksum. The parts that it does carry are still changed. */
static void nat_fields(uint8_t *data, const struct ct_packet *from, const struct ct_tuple *to)
{
    const struct ct_tuple *old = &from->tuple;
    uint8_t *seg = data + from->offset;
    unsigned offset = nat_check_offset(old->proto), wide = old->family == NET_HOOK_IPV6;
    int ports = old->proto == IP_PROTO_TCP || old->proto == IP_PROTO_UDP;
    uint16_t check = from->len >= offset + 2 ? read16be(seg + offset) : 0;
    uint32_t sum = (uint16_t)~check;

    if (ports || wide) {
        sum = nat_delta(sum, old->src, to->src, wide ? 16 : 4);
        sum = nat_delta(sum, old->dst, to->dst, wide ? 16 : 4);
    }
    sum += (uint16_t)~old->sport + to->sport;
    if (ports) {
        sum += (uint16_t)~old->dport + to->dport;
        write16be(seg, to->sport);
        write16be(seg + 2, to->dport);
    } else {
        write16be(seg + 4, to->sport);
    }
    if (from->len >= offset + 2 && (wide || check || old->proto != IP_PROTO_UDP)) {
        nat_checksum(seg + offset, sum, old->proto == IP_PROTO_UDP);
    }
    nat_addresses(data, to);
}

int nat_rewrite(struct net_pkt *pkt, const struct ct_packet *from, const struct ct_tuple *to)
{
    uint8_t *copy = nat_copy(pkt);

    if (!copy) {
        return -ENOMEM;
    }
    nat_fields(copy, from, to);
    return 0;
}

int nat_error(struct net_pkt *pkt, const struct ct_packet *outer, const struct ct_tuple *tuple,
              int source)
{
    struct ct_packet quoted;
    struct ct_tuple inner, envelope = outer->tuple;
    const uint8_t *quote = pkt->data + outer->offset + 8;
    uint8_t *copy, *icmp;
    uint16_t check;

    if (ct_packet_header(&quoted, quote, outer->len - 8, 1) != 1 ||
        ct_packet_tuple(&quoted, quote, 1) != 1) {
        return -EINVAL;
    }
    inner = quoted.tuple;
    if (source) {
        if (ip6_equal(envelope.src, inner.dst)) {
            k_memcpy(envelope.src, tuple->dst, 16);
        }
        k_memcpy(inner.dst, tuple->dst, 16);
        inner.dport = tuple->dport;
    } else {
        k_memcpy(envelope.dst, tuple->src, 16);
        k_memcpy(inner.src, tuple->src, 16);
        inner.sport = tuple->sport;
    }
    if (inner.proto == IP_PROTO_ICMP || inner.proto == IP6_NH_ICMP6) {
        inner.sport = tuple->sport;
    }
    copy = nat_copy(pkt);
    if (!copy) {
        return -ENOMEM;
    }
    icmp = copy + outer->offset;
    nat_fields(icmp + 8, &quoted, &inner);
    nat_addresses(copy, &envelope);
    write16be(icmp + 2, 0);
    check =
        envelope.family == NET_HOOK_IPV4
            ? ip_checksum(icmp, (uint16_t)outer->len)
            : ip6_checksum(envelope.src, envelope.dst, IP6_NH_ICMP6, icmp, (uint16_t)outer->len);
    write16be(icmp + 2, check);
    return 0;
}

int nat_source(const struct net_pkt *pkt, uint8_t *addr)
{
    const struct netdev *dev = pkt->ns ? pkt->ns->lo : netdev_loopback();
    uint32_t src;

    if (!dev || pkt->out != dev->index) {
        dev = netdev_by_index(pkt->out);
    }
    if (!dev || dev->ns != pkt->ns) {
        return -EADDRNOTAVAIL;
    }
    if ((pkt->data[0] >> 4) == 6) {
        return ip6_source(dev, pkt->data + 24, addr);
    }
    src = netdev_source(dev, read32be(pkt->data + 16), NETDEV_SCOPE_LINK);
    if (!src) {
        return -EADDRNOTAVAIL;
    }
    k_memset(addr, 0, 16);
    write32be(addr, src);
    return 0;
}
