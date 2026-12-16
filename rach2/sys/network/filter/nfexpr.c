/* The nftables register file, expression decoder and packet evaluation. */

#include "nfexpr.h"
#include "nfnetlink.h"
#include "../net_hook.h"
#include "../conntrack/conntrack.h"
#include "../core/byteorder.h"
#include "../driver/netdev.h"
#include "../socket/genetlink.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../proc/ns.h"

#define NFT_NREG         64u
#define NFT_MAX_EXPR     32u
#define NFT_META_MARK    3u
#define NFT_META_IIFNAME 6u
#define NFT_META_OIFNAME 7u
#define NFT_META_NFPROTO 15u
#define NFT_META_L4PROTO 16u
#define NFT_CT_STATE     0u
#define NFT_CT_MARK      3u

enum nft_op { OP_VERDICT, OP_IMMEDIATE, OP_META, OP_PAYLOAD, OP_CT, OP_CMP, OP_BITWISE };

struct nft_instruction {
    enum nft_op op;
    unsigned source, dest; /* byte offsets into the data register file */
    unsigned len;
    uint32_t key;
    uint32_t offset;
    uint8_t value[NFT_NREG];
    uint8_t mask[NFT_NREG];
};

struct nft_program {
    unsigned count;
    struct nft_instruction insn[1];
};

/** Verify and read a network-order integer attribute. */
static int expr_u32(const struct nlattr *attr, uint32_t *out)
{
    if (!attr || nla_len(attr) != 4) {
        return -EINVAL;
    }
    *out = read32be(nla_data(attr));
    return 0;
}

/** Convert a Linux register number to its position in the 64-byte file.
 * Register zero is reserved for verdicts. */
static int expr_register(const struct nlattr *attr, unsigned len, unsigned *out)
{
    uint32_t reg;

    if (expr_u32(attr, &reg)) {
        return -EINVAL;
    }
    if (reg >= 1 && reg <= 4) {
        *out = (reg - 1) * 16;
    } else if (reg >= 8 && reg <= 23) {
        *out = (reg - 8) * 4;
    } else {
        return -EINVAL;
    }
    return len && len <= NFT_NREG - *out ? 0 : -EINVAL;
}

/** Copy one nested data value, returning its size or -EINVAL. */
static int expr_value(const struct nlattr *attr, uint8_t *out)
{
    const struct nlattr *data[3];
    unsigned len;

    if (!attr || nla_parse_nested(attr, NULL, 2, data, NULL) || !data[1] || data[2]) {
        return -EINVAL;
    }
    len = nla_len(data[1]);
    if (!len || len > NFT_NREG) {
        return -EINVAL;
    }
    k_memcpy(out, nla_data(data[1]), len);
    return (int)len;
}

/** Decode a literal register write or an immediate verdict. */
static int expr_immediate(struct nft_instruction *e, const struct nlattr **attr)
{
    const struct nlattr *data[3], *verdict[4];
    uint32_t dest;
    int len;

    if (expr_u32(attr[1], &dest) || !attr[2]) {
        return -EINVAL;
    }
    if (dest) {
        len = expr_value(attr[2], e->value);
        if (len < 0 || expr_register(attr[1], (unsigned)len, &e->dest)) {
            return -EINVAL;
        }
        e->len = (unsigned)len;
        return 0;
    }
    if (nla_parse_nested(attr[2], NULL, 2, data, NULL) || data[1] || !data[2] ||
        nla_parse_nested(data[2], NULL, 3, verdict, NULL) || expr_u32(verdict[1], &e->key)) {
        return -EINVAL;
    }
    if (verdict[2] || verdict[3] ||
        (e->key != NET_ACCEPT && e->key != NET_DROP && (int32_t)e->key != NFT_VERDICT_RETURN)) {
        return -EOPNOTSUPP;
    }
    e->op = OP_VERDICT;
    return 0;
}

/** Decode a meta or ct register load. Writes use the packet context
 * passed between hooks and are refused until that context is provided. */
static int expr_load(struct nft_instruction *e, const struct nlattr **attr)
{
    if (expr_u32(attr[2], &e->key)) {
        return -EINVAL;
    }
    if (attr[3] || attr[4]) {
        return -EOPNOTSUPP;
    }
    if (e->op == OP_CT) {
        if (e->key != NFT_CT_STATE && e->key != NFT_CT_MARK) {
            return -EOPNOTSUPP;
        }
        e->len = 4;
    } else {
        switch (e->key) {
        case NFT_META_MARK:
            e->len = 4;
            break;
        case NFT_META_IIFNAME:
        case NFT_META_OIFNAME:
            e->len = 16;
            break;
        case NFT_META_NFPROTO:
        case NFT_META_L4PROTO:
            e->len = 1;
            break;
        default:
            return -EOPNOTSUPP;
        }
    }
    return expr_register(attr[1], e->len, &e->dest);
}

/** Decode a bounded read of the network or transport header. */
static int expr_payload(struct nft_instruction *e, const struct nlattr **attr)
{
    uint32_t len;

    if (expr_u32(attr[2], &e->key) || expr_u32(attr[3], &e->offset) || expr_u32(attr[4], &len)) {
        return -EINVAL;
    }
    if ((e->key != 1 && e->key != 2) || attr[5] || attr[6] || attr[7] || attr[8]) {
        return -EOPNOTSUPP;
    }
    e->len = len;
    return expr_register(attr[1], len, &e->dest);
}

/** Decode a comparison against a literal. */
static int expr_cmp(struct nft_instruction *e, const struct nlattr **attr)
{
    int len = expr_value(attr[3], e->value);

    if (len < 0 || expr_u32(attr[2], &e->key) || e->key > 5) {
        return -EINVAL;
    }
    e->len = (unsigned)len;
    return expr_register(attr[1], e->len, &e->source);
}

/** Decode a mask-and-xor operation on a fixed number of bytes. */
static int expr_bitwise(struct nft_instruction *e, const struct nlattr **attr)
{
    uint32_t len, op = 0;

    if (expr_u32(attr[3], &len) || !len || len > NFT_NREG || (attr[6] && expr_u32(attr[6], &op))) {
        return -EINVAL;
    }
    if (op || attr[7] || attr[8]) {
        return -EOPNOTSUPP;
    }
    if (expr_value(attr[4], e->mask) != (int)len || expr_value(attr[5], e->value) != (int)len ||
        expr_register(attr[1], len, &e->source) || expr_register(attr[2], len, &e->dest)) {
        return -EINVAL;
    }
    e->len = len;
    return 0;
}

/** Decode one list member and select its expression by exact name. */
static int expr_decode(struct nft_instruction *e, const struct nlattr *entry)
{
    static const struct {
        const char *name;
        enum nft_op op;
        int (*decode)(struct nft_instruction *, const struct nlattr **);
    } supported[] = {{"immediate", OP_IMMEDIATE, expr_immediate},
                     {"meta", OP_META, expr_load},
                     {"payload", OP_PAYLOAD, expr_payload},
                     {"ct", OP_CT, expr_load},
                     {"cmp", OP_CMP, expr_cmp},
                     {"bitwise", OP_BITWISE, expr_bitwise}};
    const struct nlattr *expr[3], *attr[9];
    const char *name;
    unsigned i, size;

    if (nla_type(entry) != 1 || nla_parse_nested(entry, NULL, 2, expr, NULL) || !expr[1] ||
        !expr[2] || !nla_len(expr[1])) {
        return -EINVAL;
    }
    name = (const char *)nla_data(expr[1]);
    size = nla_len(expr[1]);
    if (name[size - 1] || k_strlen(name) != size - 1 ||
        nla_parse_nested(expr[2], NULL, 8, attr, NULL)) {
        return -EINVAL;
    }
    for (i = 0; i < sizeof(supported) / sizeof(supported[0]); i++) {
        const char *known = supported[i].name;
        unsigned n = 0;

        while (name[n] && name[n] == known[n]) {
            n++;
        }
        if (name[n] == known[n]) {
            e->op = supported[i].op;
            return supported[i].decode(e, attr);
        }
    }
    return -EOPNOTSUPP;
}

/** Confirm the expression list's entry boundaries and count. */
static int expr_count(const struct nlattr *list)
{
    unsigned len = nla_len(list), count = 0;
    const uint8_t *data = nla_data(list);

    while (len >= 4) {
        unsigned size = nfnl_word(data);
        unsigned aligned = (size + 3u) & ~3u;

        if (size < 4 || aligned > len) {
            return -EINVAL;
        }
        len -= aligned;
        data += aligned;
        count++;
    }
    if (len || count == 0) {
        return -EINVAL;
    }
    return count > NFT_MAX_EXPR ? -E2BIG : (int)count;
}

/** Validate accesses to the register file, including Linux's zero-filled
 * padding to the next 32-bit register. */
static int expr_check_reg(uint8_t *valid, const struct nft_instruction *e)
{
    unsigned i;

    if (e->op == OP_CMP || e->op == OP_BITWISE) {
        for (i = 0; i < e->len; i++) {
            if (!valid[e->source + i]) {
                return -EINVAL;
            }
        }
    }
    if (e->op != OP_CMP && e->op != OP_VERDICT) {
        k_memset(valid + e->dest, 1, (e->len + 3u) & ~3u);
    }
    return 0;
}

int nft_program_new(const struct nlattr *list, struct nft_program **out)
{
    struct nft_program *p;
    const uint8_t *data;
    int count, rc = 0, i;
    uint8_t valid[NFT_NREG] = {0};

    if (!list) {
        return -EINVAL;
    }
    count = expr_count(list);
    if (count <= 0) {
        return count;
    }
    p = kzalloc(sizeof(*p) + (count - 1) * sizeof(p->insn[0]));
    if (!p) {
        return -ENOMEM;
    }
    p->count = (unsigned)count;
    data = nla_data(list);
    for (i = 0; i < count; i++) {
        rc = expr_decode(&p->insn[i], (const struct nlattr *)(const void *)data);
        if (!rc) {
            rc = expr_check_reg(valid, &p->insn[i]);
        }
        if (rc) {
            kfree(p);
            return rc;
        }
        data += (nfnl_word(data) + 3u) & ~3u;
    }
    *out = p;
    return 0;
}

struct nft_program *nft_program_copy(const struct nft_program *p)
{
    unsigned size = sizeof(*p) + (p->count - 1) * sizeof(p->insn[0]);
    struct nft_program *out = kmalloc(size);

    if (out) {
        k_memcpy(out, p, size);
    }
    return out;
}

/** Read meta data into the selected register. Zero means the datum is
 * unavailable for the packet. */
static int expr_meta(uint8_t *out, unsigned key, const struct net_pkt *pkt, unsigned family)
{
    const struct netdev *dev;
    int index;
    struct ct_packet p;

    switch (key) {
    case NFT_META_MARK:
        k_memcpy(out, &pkt->mark, 4);
        return 1;
    case NFT_META_NFPROTO:
        out[0] = (uint8_t)family;
        return 1;
    case NFT_META_L4PROTO:
        if (ct_packet_header(&p, pkt->data, pkt->len, 0) != 1) {
            return 0;
        }
        out[0] = p.tuple.proto;
        return 1;
    case NFT_META_IIFNAME:
    case NFT_META_OIFNAME:
        index = key == NFT_META_IIFNAME ? pkt->in : pkt->out;
        dev = pkt->ns ? pkt->ns->lo : netdev_by_index(index);
        if (!dev || dev->index != index) {
            return 0;
        }
        k_strncpy((char *)out, dev->name, 16);
        return 1;
    default:
        return 0;
    }
}

/** Read bytes of the packet, refusing a read beyond the selected header
 * and payload. Transport-header reads require a complete datagram. */
static int expr_read(uint8_t *out, const struct nft_instruction *e, const struct net_pkt *pkt)
{
    struct ct_packet p;
    uint32_t at = 0, len = pkt->len;

    if (e->key == 2) {
        if (ct_packet_header(&p, pkt->data, pkt->len, 0) != 1) {
            return 0;
        }
        at = p.offset;
        len = p.len;
    }
    if (e->offset > len || e->len > len - e->offset) {
        return 0;
    }
    k_memcpy(out, pkt->data + at + e->offset, e->len);
    return 1;
}

/** Compare register bytes in unsigned byte order, as nft_cmp does. */
static int expr_compare(const uint8_t *data, const struct nft_instruction *e)
{
    unsigned i;
    int cmp = 0;

    for (i = 0; i < e->len && cmp == 0; i++) {
        cmp = (int)data[i] - (int)e->value[i];
    }
    switch (e->key) {
    case 0:
        return cmp == 0;
    case 1:
        return cmp != 0;
    case 2:
        return cmp < 0;
    case 3:
        return cmp <= 0;
    case 4:
        return cmp > 0;
    case 5:
        return cmp >= 0;
    default:
        return 0;
    }
}

/** Evaluate a register write. The temporary permits overlapping operands
 * and pads the last word with zeroes. Return 0 when a read is unavailable. */
static int expr_write(uint8_t *regs, const struct nft_instruction *e, const struct net_pkt *pkt,
                      unsigned family)
{
    uint8_t out[NFT_NREG] = {0};
    uint32_t state, mark;
    unsigned i;

    switch (e->op) {
    case OP_IMMEDIATE:
        k_memcpy(out, e->value, e->len);
        break;
    case OP_META:
        if (!expr_meta(out, e->key, pkt, family)) {
            return 0;
        }
        break;
    case OP_PAYLOAD:
        if (!expr_read(out, e, pkt)) {
            return 0;
        }
        break;
    case OP_CT:
        state = ct_state(pkt, &mark);
        k_memcpy(out, e->key == NFT_CT_STATE ? &state : &mark, 4);
        break;
    case OP_BITWISE:
        for (i = 0; i < e->len; i++) {
            out[i] = (regs[e->source + i] & e->mask[i]) ^ e->value[i];
        }
        break;
    case OP_VERDICT:
    case OP_CMP:
    default:
        return 0;
    }
    k_memcpy(regs + e->dest, out, (e->len + 3u) & ~3u);
    return 1;
}

int nft_program_run(const struct nft_program *p, const struct net_pkt *pkt, unsigned family)
{
    uint8_t regs[NFT_NREG] = {0};
    unsigned i;

    for (i = 0; i < p->count; i++) {
        const struct nft_instruction *e = &p->insn[i];

        if (e->op == OP_VERDICT) {
            return (int32_t)e->key;
        }
        if ((e->op == OP_CMP && !expr_compare(regs + e->source, e)) ||
            (e->op != OP_CMP && !expr_write(regs, e, pkt, family))) {
            break;
        }
    }
    return NFT_VERDICT_NEXT;
}
