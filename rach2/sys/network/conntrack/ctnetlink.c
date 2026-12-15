/* NETLINK_NETFILTER connection dumps and deletion, using Linux's ABI. */

#include "conntrack.h"
#include "../net.h"
#include "../net_hook.h"
#include "../core/byteorder.h"
#include "../driver/netdev.h"
#include "../ip/ip.h"
#include "../ip6/ip6.h"
#include "../socket/genetlink.h"
#include "../socket/netlink.h"
#include "../socket/socket.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../proc/ns.h"
#include "../../proc/process.h"

#define CT_NEW_MSG    0x100u
#define CT_GET_MSG    0x101u
#define CT_DELETE_MSG 0x102u
#define AF_UNSPEC     0u

#define NLMSG_DONE  3u
#define NLM_F_MULTI 2u
#define NLM_F_ACK   4u
#define NLM_F_DUMP  0x300u
#define NFGEN_LEN   20u

#define CTA_TUPLE_ORIG  1u
#define CTA_TUPLE_REPLY 2u
#define CTA_STATUS      3u
#define CTA_TIMEOUT     7u
#define CTA_MARK        8u
#define CTA_ID          12u

#define CTA_TUPLE_IP    1u
#define CTA_TUPLE_PROTO 2u
#define CTA_TUPLE_ZONE  3u
#define CTA_IP_V4_SRC   1u
#define CTA_IP_V4_DST   2u
#define CTA_IP_V6_SRC   3u
#define CTA_IP_V6_DST   4u

#define CTA_PROTO_NUM         1u
#define CTA_PROTO_SRC_PORT    2u
#define CTA_PROTO_DST_PORT    3u
#define CTA_PROTO_ICMP_ID     4u
#define CTA_PROTO_ICMP_TYPE   5u
#define CTA_PROTO_ICMP_CODE   6u
#define CTA_PROTO_ICMPV6_ID   7u
#define CTA_PROTO_ICMPV6_TYPE 8u
#define CTA_PROTO_ICMPV6_CODE 9u

/** Append a network-order 16-bit attribute. */
static void cta_put16(struct genl_msg *m, unsigned type, uint16_t value)
{
    uint8_t data[2];

    write16be(data, value);
    (void)nla_put(m, type, data, sizeof(data));
}

/** Append a network-order 32-bit attribute. */
static void cta_put32(struct genl_msg *m, unsigned type, uint32_t value)
{
    uint8_t data[4];

    write32be(data, value);
    (void)nla_put(m, type, data, sizeof(data));
}

/** Append a complete tuple nest. Its address family comes from nfgenmsg. */
static void cta_put_tuple(struct genl_msg *m, unsigned type, const struct ct_tuple *t)
{
    unsigned v4 = t->family == NET_HOOK_IPV4;
    unsigned size = v4 ? 4 : 16;
    unsigned tuple = nla_nest_start(m, type);
    unsigned ip = nla_nest_start(m, CTA_TUPLE_IP);
    unsigned proto;

    (void)nla_put(m, v4 ? CTA_IP_V4_SRC : CTA_IP_V6_SRC, t->src, size);
    (void)nla_put(m, v4 ? CTA_IP_V4_DST : CTA_IP_V6_DST, t->dst, size);
    (void)nla_nest_end(m, ip);
    proto = nla_nest_start(m, CTA_TUPLE_PROTO);
    (void)nla_put_u8(m, CTA_PROTO_NUM, t->proto);
    if (t->proto == IP_PROTO_ICMP || t->proto == IP6_NH_ICMP6) {
        cta_put16(m, v4 ? CTA_PROTO_ICMP_ID : CTA_PROTO_ICMPV6_ID, t->sport);
        (void)nla_put_u8(m, v4 ? CTA_PROTO_ICMP_TYPE : CTA_PROTO_ICMPV6_TYPE, t->icmp_type);
        (void)nla_put_u8(m, v4 ? CTA_PROTO_ICMP_CODE : CTA_PROTO_ICMPV6_CODE, 0);
    } else {
        cta_put16(m, CTA_PROTO_SRC_PORT, t->sport);
        cta_put16(m, CTA_PROTO_DST_PORT, t->dport);
    }
    (void)nla_nest_end(m, proto);
    (void)nla_nest_end(m, tuple);
}

/** Whether an attribute holds exactly `len` payload bytes. */
static int cta_has(const struct nlattr *attr, unsigned len)
{
    return attr && nla_len(attr) == len;
}

/** Read TCP or UDP ports or an ICMP echo type and identifier. */
static int cta_read_proto(struct ct_tuple *t, const struct nlattr *attr)
{
    const struct nlattr *proto[CTA_PROTO_ICMPV6_CODE + 1];
    unsigned v4 = t->family == NET_HOOK_IPV4;
    unsigned id, type, code;

    if (nla_parse_nested(attr, NULL, CTA_PROTO_ICMPV6_CODE, proto, NULL) ||
        !cta_has(proto[CTA_PROTO_NUM], 1)) {
        return -EINVAL;
    }
    t->proto = nla_get_u8(proto[CTA_PROTO_NUM]);
    if (t->proto == IP_PROTO_TCP || t->proto == IP_PROTO_UDP) {
        if (!cta_has(proto[CTA_PROTO_SRC_PORT], 2) || !cta_has(proto[CTA_PROTO_DST_PORT], 2)) {
            return -EINVAL;
        }
        t->sport = read16be(nla_data(proto[CTA_PROTO_SRC_PORT]));
        t->dport = read16be(nla_data(proto[CTA_PROTO_DST_PORT]));
        return 0;
    }
    if (t->proto != (v4 ? IP_PROTO_ICMP : IP6_NH_ICMP6)) {
        return -EOPNOTSUPP;
    }
    id = v4 ? CTA_PROTO_ICMP_ID : CTA_PROTO_ICMPV6_ID;
    type = v4 ? CTA_PROTO_ICMP_TYPE : CTA_PROTO_ICMPV6_TYPE;
    code = v4 ? CTA_PROTO_ICMP_CODE : CTA_PROTO_ICMPV6_CODE;
    if (!cta_has(proto[id], 2) || !cta_has(proto[type], 1) || !cta_has(proto[code], 1) ||
        nla_get_u8(proto[code])) {
        return -EINVAL;
    }
    t->sport = read16be(nla_data(proto[id]));
    t->icmp_type = nla_get_u8(proto[type]);
    return 0;
}

/** Decode a selector for one TCP, UDP or ICMP echo connection. */
static int cta_read_tuple(struct ct_tuple *t, int family, const struct nlattr *attr)
{
    const struct nlattr *tuple[CTA_TUPLE_ZONE + 1];
    const struct nlattr *ip[CTA_IP_V6_DST + 1];
    unsigned v4 = family == NET_HOOK_IPV4;
    unsigned src = v4 ? CTA_IP_V4_SRC : CTA_IP_V6_SRC;
    unsigned dst = v4 ? CTA_IP_V4_DST : CTA_IP_V6_DST;
    unsigned size = v4 ? 4 : 16;

    if (family < 0 || nla_parse_nested(attr, NULL, CTA_TUPLE_ZONE, tuple, NULL) ||
        !tuple[CTA_TUPLE_IP] || !tuple[CTA_TUPLE_PROTO] ||
        nla_parse_nested(tuple[CTA_TUPLE_IP], NULL, CTA_IP_V6_DST, ip, NULL) ||
        !cta_has(ip[src], size) || !cta_has(ip[dst], size)) {
        return -EINVAL;
    }
    if (tuple[CTA_TUPLE_ZONE]) {
        return -EOPNOTSUPP;
    }
    k_memset(t, 0, sizeof(*t));
    t->family = (uint8_t)family;
    k_memcpy(t->src, nla_data(ip[src]), size);
    k_memcpy(t->dst, nla_data(ip[dst]), size);
    return cta_read_proto(t, tuple[CTA_TUPLE_PROTO]);
}

/** Send one coherent snapshot and the multipart terminator. A connection
 * may expire after the snapshot; deletion by tuple and ID checks again. */
static int ctn_dump(struct socket *sock, uint32_t portid, const struct netns *ns, int family,
                    uint32_t seq)
{
    struct genl_family header;
    struct ct_row *rows;
    int count = ct_snapshot(ns, family, &rows);
    struct genl_msg m;
    uint8_t buffer[256];
    int i, rc = 0;

    if (count < 0) {
        return count;
    }
    k_memset(&header, 0, sizeof(header));
    header.id = CT_NEW_MSG;
    for (i = 0; i < count && !rc; i++) {
        const struct ct_row *row = &rows[i];
        uint8_t af = row->tuple[0].family == NET_HOOK_IPV4 ? AF_INET : AF_INET6;

        genl_msg_init(&m, buffer, sizeof(buffer));
        (void)genl_msg_begin(&m, &header, af, seq, NLM_F_MULTI, NULL);
        cta_put_tuple(&m, CTA_TUPLE_ORIG, &row->tuple[0]);
        cta_put_tuple(&m, CTA_TUPLE_REPLY, &row->tuple[1]);
        cta_put32(&m, CTA_STATUS, row->status);
        cta_put32(&m, CTA_TIMEOUT, row->seconds);
        cta_put32(&m, CTA_MARK, row->mark);
        cta_put32(&m, CTA_ID, row->id);
        rc = genl_msg_end(&m);
        if (!rc) {
            rc = netlink_proto_reply(sock, portid, m.data, m.len);
        }
    }
    kfree(rows);
    if (rc) {
        return rc;
    }
    genl_msg_init(&m, buffer, sizeof(buffer));
    header.id = NLMSG_DONE;
    /* The generic header's four zero bytes are NLMSG_DONE's zero error. */
    (void)genl_msg_begin(&m, &header, 0, seq, NLM_F_MULTI, NULL);
    (void)genl_msg_end(&m);
    return netlink_proto_reply(sock, portid, m.data, m.len);
}

/** Delete the selected flow. Deleting by a copied dump entry is safe even
 * when a new connection has reused the tuple. */
static int ctn_delete(const struct netns *ns, int family, const uint8_t *data, unsigned len)
{
    const struct nlattr *attr[CTA_ID + 1];
    const struct nlattr *selector;
    struct ct_tuple tuple;
    uint32_t id = 0, lock;
    int rc;

    if (nla_parse(data, len, NULL, CTA_ID, attr, NULL)) {
        return -EINVAL;
    }
    selector = attr[CTA_TUPLE_ORIG] ? attr[CTA_TUPLE_ORIG] : attr[CTA_TUPLE_REPLY];
    if (!selector) {
        return -EOPNOTSUPP;
    }
    if (attr[CTA_ID]) {
        if (!cta_has(attr[CTA_ID], 4)) {
            return -EINVAL;
        }
        id = read32be(nla_data(attr[CTA_ID]));
    }
    rc = cta_read_tuple(&tuple, family, selector);
    if (rc) {
        return rc;
    }
    lock = net_lock();
    rc = ct_delete(ns, &tuple, id);
    net_unlock(lock);
    return rc;
}

/** Dispatch one connection tracking message from an administrator in
 * the socket's namespace. Returns errors through the netlink ack. */
static int ctn_request(struct socket *sock, uint32_t portid, const uint8_t *req, unsigned len)
{
    unsigned msg = (unsigned)req[4] | ((unsigned)req[5] << 8);
    unsigned flags = (unsigned)req[6] | ((unsigned)req[7] << 8);
    uint32_t seq;
    int family, rc;

    if (sock->ns != (net_ns_seen() ? NULL : proc_netns(current_proc)) || !net_admin()) {
        return netlink_ack(sock, req, -EPERM, NULL, 0);
    }
    if (len < NFGEN_LEN || req[17] || read16be(req + 18)) {
        return netlink_ack(sock, req, -EINVAL, NULL, 0);
    }
    switch (req[16]) {
    case AF_UNSPEC:
        family = -1;
        break;
    case AF_INET:
        family = NET_HOOK_IPV4;
        break;
    case AF_INET6:
        family = NET_HOOK_IPV6;
        break;
    default:
        return netlink_ack(sock, req, -EAFNOSUPPORT, NULL, 0);
    }
    if (msg == CT_GET_MSG && (flags & NLM_F_DUMP) == NLM_F_DUMP && len == NFGEN_LEN) {
        seq = (uint32_t)req[8] | ((uint32_t)req[9] << 8) | ((uint32_t)req[10] << 16) |
              ((uint32_t)req[11] << 24);
        rc = ctn_dump(sock, portid, sock->ns, family, seq);
        return rc ? netlink_ack(sock, req, rc, NULL, 0) : 0;
    }
    rc = msg == CT_DELETE_MSG ? ctn_delete(sock->ns, family, req + NFGEN_LEN, len - NFGEN_LEN)
                              : -EOPNOTSUPP;
    return rc || (flags & NLM_F_ACK) ? netlink_ack(sock, req, rc, NULL, 0) : 0;
}

void ctnetlink_start(void)
{
    static const struct netlink_proto protocol = {NETLINK_NETFILTER, ctn_request, NULL};

    (void)netlink_register_proto(&protocol);
}
