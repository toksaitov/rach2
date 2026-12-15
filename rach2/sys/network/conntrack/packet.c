/* Decode the network and transport headers used in connection tuples. */

#include "conntrack.h"
#include "../net_hook.h"
#include "../core/byteorder.h"
#include "../ip/ip.h"
#include "../ip6/ip6.h"
#include "../tcp/tcp.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"

/** Walk the IPv6 extension headers up to the upper-layer header, or stop
 * at a fragment that needs reassembly. Returns the ct_packet_header result. */
static int ct_header6(struct ct_packet *p, const uint8_t *data, uint32_t len)
{
    uint32_t offset = IP6_HDR_SIZE;
    uint8_t next = data[6];

    for (;;) {
        uint32_t size;

        switch (next) {
        case IP6_NH_HOPOPTS:
        case IP6_NH_ROUTING:
        case IP6_NH_DSTOPTS:
            if (len - offset < 8) {
                return -EINVAL;
            }
            size = ((uint32_t)data[offset + 1] + 1) * 8;
            break;
        case IP6_NH_FRAGMENT:
            if (len - offset < IP6_FRAG_HDR_SIZE) {
                return -EINVAL;
            }
            if (read16be(data + offset + 2) & (IP6_FRAG_OFFSET | IP6_FRAG_MORE)) {
                return 0;
            }
            size = IP6_FRAG_HDR_SIZE;
            break;
        case IP6_NH_AH:
            if (len - offset < 12) {
                return -EINVAL;
            }
            size = ((uint32_t)data[offset + 1] + 2) * 4;
            if (size < 12) {
                return -EINVAL;
            }
            break;
        default:
            p->offset = offset;
            p->len = len - offset;
            p->tuple.proto = next;
            return 1;
        }
        if (size > len - offset) {
            return -EINVAL;
        }
        next = data[offset];
        offset += size;
    }
}

int ct_packet_header(struct ct_packet *p, const uint8_t *data, uint32_t len, int quote)
{
    uint32_t total, offset;

    k_memset(p, 0, sizeof(*p));
    if (!len) {
        return -EINVAL;
    }
    switch (data[0] >> 4) {
    case 4:
        if (len < IP_HDR_SIZE) {
            return -EINVAL;
        }
        total = read16be(data + 2);
        offset = (data[0] & 15u) * 4;
        if (offset < IP_HDR_SIZE || offset > total || offset > len || (!quote && total > len)) {
            return -EINVAL;
        }
        if (read16be(data + 6) & (IP_MF | IP_FRAG_OFFSET)) {
            return 0;
        }
        p->tuple.family = NET_HOOK_IPV4;
        p->tuple.proto = data[9];
        k_memcpy(p->tuple.src, data + 12, 4);
        k_memcpy(p->tuple.dst, data + 16, 4);
        p->offset = offset;
        p->len = (len < total ? len : total) - offset;
        return 1;
    case 6:
        if (len < IP6_HDR_SIZE) {
            return -EINVAL;
        }
        total = IP6_HDR_SIZE + (uint32_t)read16be(data + 4);
        if (!quote && total > len) {
            return -EINVAL;
        }
        p->tuple.family = NET_HOOK_IPV6;
        k_memcpy(p->tuple.src, data + 8, 16);
        k_memcpy(p->tuple.dst, data + 24, 16);
        return ct_header6(p, data, len < total ? len : total);
    default:
        return -EINVAL;
    }
}

/** Whether the tuple names an ICMP message of its own address family. */
static int ct_is_icmp(const struct ct_tuple *t)
{
    return t->proto == (t->family == NET_HOOK_IPV4 ? IP_PROTO_ICMP : IP6_NH_ICMP6);
}

int ct_packet_tuple(struct ct_packet *p, const uint8_t *data, int quote)
{
    const uint8_t *seg = data + p->offset;
    struct ct_tuple *t = &p->tuple;
    uint32_t size;

    if (t->proto == IP_PROTO_TCP || t->proto == IP_PROTO_UDP) {
        if (p->len < 4) {
            return -EINVAL;
        }
        if (!quote) {
            if (t->proto == IP_PROTO_TCP) {
                if (p->len < TCP_HDR_SIZE) {
                    return -EINVAL;
                }
                size = (seg[12] >> 4) * 4u;
                if (size < TCP_HDR_SIZE || size > p->len) {
                    return -EINVAL;
                }
            } else {
                if (p->len < 8) {
                    return -EINVAL;
                }
                size = read16be(seg + 4);
                if (size < 8 || size > p->len) {
                    return -EINVAL;
                }
                p->len = size;
            }
        }
        t->sport = read16be(seg);
        t->dport = read16be(seg + 2);
        return 1;
    }
    if (!ct_is_icmp(t)) {
        return 0;
    }
    if (p->len < 8) {
        return -EINVAL;
    }
    if (t->family == NET_HOOK_IPV4 ? (seg[0] != 8 && seg[0] != 0)
                                   : (seg[0] != 128 && seg[0] != 129)) {
        return 0;
    }
    if (seg[1]) {
        return -EINVAL;
    }
    t->icmp_type = seg[0];
    t->sport = read16be(seg + 4);
    return 1;
}

int ct_packet_valid(const struct ct_packet *p, const uint8_t *data)
{
    const uint8_t *seg = data + p->offset;
    const struct ct_tuple *t = &p->tuple;
    uint32_t sum;

    if (t->family == NET_HOOK_IPV6) {
        if (t->proto == IP_PROTO_UDP && read16be(seg + 6) == 0) {
            return 0;
        }
        return ip6_checksum(t->src, t->dst, t->proto, seg, (uint16_t)p->len) == 0;
    }
    sum = (uint16_t)~ip_checksum(seg, (uint16_t)p->len);
    if (!ct_is_icmp(t)) {
        if (t->proto == IP_PROTO_UDP && read16be(seg + 6) == 0) {
            return 1;
        }
        sum += read16be(t->src) + read16be(t->src + 2) + read16be(t->dst) + read16be(t->dst + 2);
        sum += t->proto + p->len;
    }
    while (sum >> 16) {
        sum = (sum & 0xffffu) + (sum >> 16);
    }
    return sum == 0xffffu;
}

void ct_tuple_reverse(struct ct_tuple *reply, const struct ct_tuple *tuple)
{
    struct ct_tuple out = *tuple;

    k_memcpy(out.src, tuple->dst, sizeof(out.src));
    k_memcpy(out.dst, tuple->src, sizeof(out.dst));
    if (ct_is_icmp(tuple)) {
        out.icmp_type ^= tuple->family == NET_HOOK_IPV4 ? 8u : 1u;
    } else {
        out.sport = tuple->dport;
        out.dport = tuple->sport;
    }
    *reply = out;
}
