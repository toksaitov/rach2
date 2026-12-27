/* The nftables register file, expression decoder and packet evaluation. */

#include "nfexpr.h"
#include "nfnetlink.h"
#include "nfset.h"
#include "nftables.h"
#include "../net_hook.h"
#include "../net.h"
#include "../ip/ip.h"
#include "../nat/nat.h"
#include "../ip6/ip6.h"
#include "../ip6/route6.h"
#include "../conntrack/conntrack.h"
#include "../core/byteorder.h"
#include "../driver/netdev.h"
#include "../socket/genetlink.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../proc/ns.h"

#define NFT_MAX_EXPR     32u
#define NFT_META_MARK    3u
#define NFT_META_IIFNAME 6u
#define NFT_META_OIFNAME 7u
#define NFT_META_NFPROTO 15u
#define NFT_META_L4PROTO 16u
#define NFT_CT_STATE     0u

#define FIB_SADDR   1u
#define FIB_DADDR   2u
#define FIB_MARK    4u
#define FIB_IIF     8u
#define FIB_PRESENT 32u

enum nft_op {
    OP_VERDICT,
    OP_IMMEDIATE,
    OP_META,
    OP_PAYLOAD,
    OP_CT,
    OP_CMP,
    OP_BITWISE,
    OP_META_SET,
    OP_CT_SET,
    OP_FIB,
    OP_COUNTER,
    OP_LOOKUP,
    OP_NAT,
    OP_MASQ
};

struct nft_instruction {
    enum nft_op op;
    unsigned source, dest; /* byte offsets into the data register file */
    unsigned len;
    uint32_t key;
    uint32_t offset;
    union {
        struct {
            uint8_t value[NFT_NREG];
            uint8_t mask[NFT_NREG];
        } data;
        struct nft_verdict verdict;
        struct {
            uint64_t handle;
            char name[NFT_NAME_MAX];
        } set;
        struct {
            uint64_t bytes, packets;
            struct spinlock lock; /* a packet's, to add to the two */
        } counter;
        struct {
            unsigned family, width, addr;
            unsigned first, last;
            int ports;
        } nat;
    } arg;
};

struct nft_program {
    unsigned count, refs;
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
int nft_value_read(const struct nlattr *attr, uint8_t *out)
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

int nft_verdict_read(const struct nlattr *attr, struct nft_verdict *out)
{
    const struct nlattr *data[3], *verdict[4];
    uint32_t code;
    const char *name;
    unsigned len;

    if (!attr || nla_parse_nested(attr, NULL, 2, data, NULL) || data[1] || !data[2] ||
        nla_parse_nested(data[2], NULL, 3, verdict, NULL) || expr_u32(verdict[1], &code)) {
        return -EINVAL;
    }
    out->code = (int32_t)code;
    if (verdict[3]) {
        return -EOPNOTSUPP;
    }
    if (out->code == NFT_VERDICT_JUMP) {
        if (!verdict[2]) {
            return -EINVAL;
        }
        name = (const char *)nla_data(verdict[2]);
        len = nla_len(verdict[2]);
        if (len < 2 || len > sizeof(out->chain) || name[len - 1] || k_strlen(name) != len - 1) {
            return -EINVAL;
        }
        k_memcpy(out->chain, name, len);
        return 0;
    }
    return !verdict[2] && (out->code == NET_ACCEPT || out->code == NET_DROP ||
                           out->code == NFT_VERDICT_RETURN)
               ? 0
               : -EOPNOTSUPP;
}

/** Decode a literal register write or an immediate verdict. */
static int expr_immediate(struct nft_instruction *e, const struct nlattr **attr)
{
    uint32_t dest;
    int len;

    if (expr_u32(attr[1], &dest) || !attr[2]) {
        return -EINVAL;
    }
    if (!dest) {
        e->op = OP_VERDICT;
        return nft_verdict_read(attr[2], &e->arg.verdict);
    }
    len = nft_value_read(attr[2], e->arg.data.value);
    if (len < 0 || expr_register(attr[1], (unsigned)len, &e->dest)) {
        return -EINVAL;
    }
    e->len = (unsigned)len;
    return 0;
}

/** Decode a packet or connection metadata access. Only marks are writable. */
static int expr_load(struct nft_instruction *e, const struct nlattr **attr)
{
    const struct nlattr *source = e->op == OP_CT ? attr[4] : attr[3];

    if (expr_u32(attr[2], &e->key) || (!!attr[1] == !!source)) {
        return -EINVAL;
    }
    if (e->op == OP_CT ? attr[3] != NULL : attr[4] != NULL) {
        return -EOPNOTSUPP;
    }
    if (source) {
        if (e->key != NFT_META_MARK) {
            return -EOPNOTSUPP;
        }
        e->op = e->op == OP_CT ? OP_CT_SET : OP_META_SET;
        e->len = 4;
        return expr_register(source, e->len, &e->source);
    }
    if (e->op == OP_CT) {
        if (e->key != NFT_CT_STATE && e->key != NFT_META_MARK) {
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

/** Decode the address-type result and the reverse-path existence check. */
static int expr_fib(struct nft_instruction *e, const struct nlattr **attr)
{
    if (expr_u32(attr[2], &e->key) || expr_u32(attr[3], &e->offset)) {
        return -EINVAL;
    }
    if (e->key == 3 && e->offset == FIB_DADDR) {
        e->len = 4;
    } else if (e->key == 1 &&
               (e->offset & (FIB_SADDR | FIB_PRESENT)) == (FIB_SADDR | FIB_PRESENT) &&
               !(e->offset & ~(FIB_SADDR | FIB_MARK | FIB_IIF | FIB_PRESENT))) {
        e->len = 1;
    } else {
        return -EOPNOTSUPP;
    }
    return expr_register(attr[1], e->len, &e->dest);
}

/** Read the initial bytes and packets of a counter. */
static int expr_counter(struct nft_instruction *e, const struct nlattr **attr)
{
    const uint8_t *data;
    unsigned i;
    uint64_t *value[2];

    spin_lock_init(&e->arg.counter.lock, "nft_counter");
    value[0] = &e->arg.counter.bytes;
    value[1] = &e->arg.counter.packets;
    for (i = 0; i < 2; i++) {
        if (!attr[i + 1]) {
            continue;
        }
        if (nla_len(attr[i + 1]) != 8) {
            return -EINVAL;
        }
        data = nla_data(attr[i + 1]);
        *value[i] = (uint64_t)read32be(data) << 32 | read32be(data + 4);
    }
    return 0;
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

/** Decode a set test or a verdict map access. Resolve its width later. */
static int expr_lookup(struct nft_instruction *e, const struct nlattr **attr)
{
    const char *name = nft_name(attr[1]);
    uint32_t dest, flags = 0;

    if (!name || expr_register(attr[2], 1, &e->source) ||
        (attr[4] && expr_u32(attr[4], &e->offset)) || (attr[5] && expr_u32(attr[5], &flags))) {
        return -EINVAL;
    }
    if (flags > 1 || (attr[3] && (flags || expr_u32(attr[3], &dest) || dest))) {
        return -EOPNOTSUPP;
    }
    e->key = attr[3] ? 2 : flags;
    k_memcpy(e->arg.set.name, name, k_strlen(name) + 1);
    return 0;
}

/** Resolve the set against the batch, retaining its concrete name. */
static int expr_bind_set(struct nft_instruction *e, struct nft_set *sets)
{
    const struct nft_set *set = nft_set_find(sets, e->arg.set.name, e->offset);

    if (!set) {
        return -ENOENT;
    }
    if (set->key_len > NFT_NREG - e->source || nft_set_map(set) != (e->key == 2)) {
        return -EINVAL;
    }
    e->len = set->key_len;
    e->arg.set.handle = set->handle;
    k_memcpy(e->arg.set.name, set->name, k_strlen(set->name) + 1);
    return 0;
}

/** Read the registers of a fixed address and an optional port range. */
static int expr_nat_regs(struct nft_instruction *e, const struct nlattr *addr,
                         const struct nlattr *addr_end, const struct nlattr *first,
                         const struct nlattr *last)
{
    unsigned end;

    if (addr) {
        e->arg.nat.width = e->arg.nat.family == 2 ? 4 : 16;
        if (expr_register(addr, e->arg.nat.width, &e->arg.nat.addr)) {
            return -EINVAL;
        }
    }
    if (addr_end &&
        (!addr || expr_register(addr_end, e->arg.nat.width, &end) || end != e->arg.nat.addr)) {
        return -EOPNOTSUPP;
    }
    if (!first) {
        return last ? -EINVAL : 0;
    }
    if (expr_register(first, 2, &e->arg.nat.first)) {
        return -EINVAL;
    }
    e->arg.nat.last = e->arg.nat.first;
    e->arg.nat.ports = 1;
    return last ? expr_register(last, 2, &e->arg.nat.last) : 0;
}

/** Decode an address or port translation for IPv4 or IPv6. */
static int expr_nat(struct nft_instruction *e, const struct nlattr **attr)
{
    uint32_t family, flags = 0;

    if (expr_u32(attr[1], &e->key) || expr_u32(attr[2], &family) ||
        (attr[7] && expr_u32(attr[7], &flags))) {
        return -EINVAL;
    }
    if (e->key > 1 || (family != 2 && family != 10) || flags & ~3u || (!attr[3] && !attr[5])) {
        return -EOPNOTSUPP;
    }
    e->arg.nat.family = family;
    return expr_nat_regs(e, attr[3], attr[4], attr[5], attr[6]);
}

/** Decode masquerade and its optional source port range. */
static int expr_masq(struct nft_instruction *e, const struct nlattr **attr)
{
    uint32_t flags = 0;

    if (attr[1] && expr_u32(attr[1], &flags)) {
        return -EINVAL;
    }
    if (flags & ~2u) {
        return -EOPNOTSUPP;
    }
    return expr_nat_regs(e, NULL, NULL, attr[2], attr[3]);
}

/** Decode a comparison against a literal. */
static int expr_cmp(struct nft_instruction *e, const struct nlattr **attr)
{
    int len = nft_value_read(attr[3], e->arg.data.value);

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
    if (nft_value_read(attr[4], e->arg.data.mask) != (int)len ||
        nft_value_read(attr[5], e->arg.data.value) != (int)len ||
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
        unsigned maxattr;
        int (*decode)(struct nft_instruction *, const struct nlattr **);
    } supported[] = {{"immediate", OP_IMMEDIATE, 2, expr_immediate},
                     {"meta", OP_META, 3, expr_load},
                     {"payload", OP_PAYLOAD, 8, expr_payload},
                     {"ct", OP_CT, 4, expr_load},
                     {"cmp", OP_CMP, 3, expr_cmp},
                     {"bitwise", OP_BITWISE, 8, expr_bitwise},
                     {"fib", OP_FIB, 3, expr_fib},
                     {"counter", OP_COUNTER, 3, expr_counter},
                     {"lookup", OP_LOOKUP, 5, expr_lookup},
                     {"nat", OP_NAT, 7, expr_nat},
                     {"masq", OP_MASQ, 3, expr_masq}};
    const struct nlattr *expr[3], *attr[9];
    const char *name;
    unsigned i, size;

    if (nla_type(entry) != 1 || nla_parse_nested(entry, NULL, 2, expr, NULL) || !expr[1] ||
        !expr[2] || !nla_len(expr[1])) {
        return -EINVAL;
    }
    name = (const char *)nla_data(expr[1]);
    size = nla_len(expr[1]);
    if (name[size - 1] || k_strlen(name) != size - 1) {
        return -EINVAL;
    }
    for (i = 0; i < sizeof(supported) / sizeof(supported[0]); i++) {
        const char *known = supported[i].name;
        unsigned n = 0;

        while (name[n] && name[n] == known[n]) {
            n++;
        }
        if (name[n] == known[n]) {
            if (nla_parse_nested(expr[2], NULL, 8, attr, NULL)) {
                return -EINVAL;
            }
            for (n = supported[i].maxattr + 1; n <= 8; n++) {
                if (attr[n]) {
                    return -EOPNOTSUPP;
                }
            }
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

/** Return whether each byte in a source register has been initialized. */
static int expr_regs_valid(const uint8_t *valid, unsigned offset, unsigned len)
{
    unsigned i;

    for (i = 0; i < len; i++) {
        if (!valid[offset + i]) {
            return 0;
        }
    }
    return 1;
}

/** Validate accesses, including zero padding to the next 32-bit register. */
static int expr_check_reg(uint8_t *valid, const struct nft_instruction *e)
{
    switch (e->op) {
    case OP_NAT:
    case OP_MASQ:
        if (!expr_regs_valid(valid, e->arg.nat.addr, e->arg.nat.width) ||
            (e->arg.nat.ports && (!expr_regs_valid(valid, e->arg.nat.first, 2) ||
                                  !expr_regs_valid(valid, e->arg.nat.last, 2)))) {
            return -EINVAL;
        }
        return 0;
    case OP_CMP:
    case OP_META_SET:
    case OP_CT_SET:
    case OP_LOOKUP:
        return expr_regs_valid(valid, e->source, e->len) ? 0 : -EINVAL;
    case OP_VERDICT:
    case OP_COUNTER:
        return 0;
    case OP_BITWISE:
        if (!expr_regs_valid(valid, e->source, e->len)) {
            return -EINVAL;
        }
        break;
    case OP_IMMEDIATE:
    case OP_META:
    case OP_PAYLOAD:
    case OP_CT:
    case OP_FIB:
        break;
    default:
        return -EINVAL;
    }
    k_memset(valid + e->dest, 1, (e->len + 3u) & ~3u);
    return 0;
}

int nft_program_new(const struct nlattr *list, struct nft_set *sets, struct nft_program **out)
{
    struct nft_program *p;
    const uint8_t *data;
    int count, rc, i;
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
    p->refs = 1;
    data = nla_data(list);
    for (i = 0; i < count; i++) {
        rc = expr_decode(&p->insn[i], (const struct nlattr *)(const void *)data);
        if (!rc && p->insn[i].op == OP_LOOKUP) {
            rc = expr_bind_set(&p->insn[i], sets);
        }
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

void nft_program_hold(struct nft_program *p)
{
    p->refs++;
}

void nft_program_put(struct nft_program *p)
{
    if (--p->refs == 0) {
        kfree(p);
    }
}

int nft_program_jumps(const struct nft_program *p, struct nft_set *sets,
                      int (*visit)(void *, const char *), void *arg)
{
    unsigned i;

    for (i = 0; i < p->count; i++) {
        const struct nft_instruction *e = &p->insn[i];

        int rc = 0;

        if (e->op == OP_VERDICT && e->arg.verdict.code == NFT_VERDICT_JUMP) {
            rc = visit(arg, e->arg.verdict.chain);
        } else if (e->op == OP_LOOKUP) {
            struct nft_set *set = nft_set_find(sets, e->arg.set.name, 0);

            if (!set || set->handle != e->arg.set.handle) {
                return -EBUSY;
            }
            set->uses++;
            if (nft_set_map(set)) {
                rc = nft_set_jumps(set, visit, arg);
            }
        }
        if (rc) {
            return rc;
        }
    }
    return 0;
}

int nft_program_tracks(const struct nft_program *p)
{
    unsigned i;

    for (i = 0; i < p->count; i++) {
        enum nft_op op = p->insn[i].op;

        if (op == OP_CT || op == OP_CT_SET || op == OP_NAT || op == OP_MASQ) {
            return 1;
        }
    }
    return 0;
}

unsigned nft_program_nat(const struct nft_program *p)
{
    unsigned i, mask = 0;

    for (i = 0; i < p->count; i++) {
        const struct nft_instruction *e = &p->insn[i];

        if (e->op == OP_MASQ || (e->op == OP_NAT && !e->key)) {
            mask |= CT_NAT_SRC;
        } else if (e->op == OP_NAT) {
            mask |= CT_NAT_DST;
        }
    }
    return mask;
}

/** Append a fresh copy of a counter expression with its current totals. */
static void expr_dump_counter(struct genl_msg *msg, const struct nft_instruction *e)
{
    uint8_t data[8];
    unsigned entry = nla_nest_start(msg, 1), body;

    (void)nla_put_string(msg, 1, "counter");
    body = nla_nest_start(msg, 2);
    write32be(data, (uint32_t)(e->arg.counter.bytes >> 32));
    write32be(data + 4, (uint32_t)e->arg.counter.bytes);
    (void)nla_put(msg, 1, data, sizeof(data));
    write32be(data, (uint32_t)(e->arg.counter.packets >> 32));
    write32be(data + 4, (uint32_t)e->arg.counter.packets);
    (void)nla_put(msg, 2, data, sizeof(data));
    (void)nla_nest_end(msg, body);
    (void)nla_nest_end(msg, entry);
}

/** Dump a lookup with its committed name instead of its batch ID. */
static void expr_dump_lookup(struct genl_msg *msg, const struct nft_instruction *e)
{
    unsigned entry = nla_nest_start(msg, 1), body;

    (void)nla_put_string(msg, 1, "lookup");
    body = nla_nest_start(msg, 2);
    (void)nla_put_string(msg, 1, e->arg.set.name);
    nft_put32(msg, 2, e->source / 4 + 8);
    if (e->key == 2) {
        nft_put32(msg, 3, 0);
    } else if (e->key) {
        nft_put32(msg, 5, e->key);
    }
    (void)nla_nest_end(msg, body);
    (void)nla_nest_end(msg, entry);
}

void nft_program_dump(const struct nft_program *p, struct genl_msg *msg, unsigned type,
                      const uint8_t *wire)
{
    unsigned i, list = nla_nest_start(msg, type);
    uint32_t lock = net_lock();

    for (i = 0; i < p->count; i++) {
        unsigned size = nfnl_word(wire);

        if (p->insn[i].op == OP_COUNTER) {
            expr_dump_counter(msg, &p->insn[i]);
        } else if (p->insn[i].op == OP_LOOKUP) {
            expr_dump_lookup(msg, &p->insn[i]);
        } else {
            (void)nla_put(msg, nfnl_word(wire + 2), wire + 4, size - 4);
        }
        wire += (size + 3u) & ~3u;
    }
    net_unlock(lock);
    (void)nla_nest_end(msg, list);
}

/** Read meta data into the selected register. Zero means the datum is
 * unavailable for the packet. */
static int expr_meta(uint8_t *out, unsigned key, const struct net_pkt *pkt, unsigned family,
                     int point)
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
        dev = pkt->ns ? pkt->ns->lo : netdev_loopback();
        if (index && (!dev || index != dev->index)) {
            dev = netdev_by_index(index);
        } else if (!index && (key == NFT_META_OIFNAME || point == NET_HOOK_LOCAL_OUT ||
                              point == NET_HOOK_POST_ROUTING)) {
            dev = NULL;
        }
        if (dev && dev->ns == pkt->ns) {
            k_strncpy((char *)out, dev->name, 16);
        }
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
        cmp = (int)data[i] - (int)e->arg.data.value[i];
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

/** Look up the destination type, or check a route towards the source. */
static void expr_route(uint8_t *out, const struct nft_instruction *e, const struct net_pkt *pkt,
                       unsigned family)
{
    struct netdev *dev;
    uint32_t type, mark = e->offset & FIB_MARK ? pkt->mark : 0;

    if (e->key == 1 && pkt->ct && pkt->ct->looped) {
        out[0] = 1;
        return;
    }
    if (family == 2) {
        uint32_t src = read32be(pkt->data + 12), dst = read32be(pkt->data + 16);
        struct netdev_rt row;

        if (e->key == 3) {
            if (ip_is_local(dst)) {
                type = NETDEV_RTN_LOCAL;
            } else if (netdev_is_broadcast(dst)) {
                type = NETDEV_RTN_BROADCAST;
            } else {
                dev = netdev_route_input(dst, src, pkt->in, mark, &row);
                type = dev ? NETDEV_RTN_UNICAST : row.type;
            }
        } else {
            dev = netdev_route_input(src, dst, pkt->in, mark, &row);
            out[0] = dev && (!(e->offset & FIB_IIF) || dev->index == pkt->in);
            return;
        }
    } else {
        const uint8_t *src = pkt->data + 8, *dst = pkt->data + 24;
        struct route6_row row;

        if (e->key == 3) {
            if (ip6_is_loopback(dst) || netdev_owner6(dst)) {
                type = NETDEV_RTN_LOCAL;
            } else {
                dev = route6_input(dst, src, pkt->in, mark, &row);
                type = dev ? NETDEV_RTN_UNICAST : row.type;
            }
        } else {
            dev = route6_input(src, dst, pkt->in, mark, &row);
            out[0] = dev && (!(e->offset & FIB_IIF) || dev->index == pkt->in);
            return;
        }
    }
    k_memcpy(out, &type, 4);
}

/** Evaluate a register write. The temporary permits overlapping operands
 * and pads the last word with zeroes. Return 0 when a read is unavailable. */
static int expr_write(uint8_t *regs, const struct nft_instruction *e, const struct net_pkt *pkt,
                      unsigned family, int point)
{
    uint8_t out[NFT_NREG] = {0};
    uint32_t state, mark;
    unsigned i;

    switch (e->op) {
    case OP_IMMEDIATE:
        k_memcpy(out, e->arg.data.value, e->len);
        break;
    case OP_META:
        if (!expr_meta(out, e->key, pkt, family, point)) {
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
            out[i] = (regs[e->source + i] & e->arg.data.mask[i]) ^ e->arg.data.value[i];
        }
        break;
    case OP_FIB:
        expr_route(out, e, pkt, family);
        break;
    case OP_VERDICT:
    case OP_CMP:
    case OP_META_SET:
    case OP_CT_SET:
    case OP_COUNTER:
    case OP_LOOKUP:
    case OP_NAT:
    case OP_MASQ:
    default:
        return 0;
    }
    k_memcpy(regs + e->dest, out, (e->len + 3u) & ~3u);
    return 1;
}

/** Apply a translation. A successful binding ends the NAT base chain. */
static int expr_translate(struct net_pkt *pkt, const struct nft_instruction *e, const uint8_t *regs,
                          unsigned family)
{
    struct ct_nat_range range;
    uint8_t addr[16];
    int rc, source = e->op == OP_MASQ || !e->key;

    range.address = NULL;
    range.ports = e->arg.nat.ports;
    range.first = range.ports ? read16be(regs + e->arg.nat.first) : 0;
    range.last = range.ports ? read16be(regs + e->arg.nat.last) : 0;
    if (e->op == OP_MASQ) {
        if (nat_source(pkt, addr)) {
            return NET_DROP;
        }
        range.address = addr;
    } else {
        if (e->arg.nat.family != family) {
            return NFT_VERDICT_NEXT;
        }
        if (e->arg.nat.width) {
            range.address = regs + e->arg.nat.addr;
        }
    }
    rc = ct_nat_bind(pkt, source, &range);
    return rc < 0 ? NET_DROP : rc ? NET_ACCEPT : NFT_VERDICT_NEXT;
}

int nft_program_run(struct nft_program *p, struct nft_set *sets, struct net_pkt *pkt,
                    unsigned family, int point, const char **jump)
{
    uint8_t regs[NFT_NREG] = {0};
    uint32_t mark;
    unsigned i;

    for (i = 0; i < p->count; i++) {
        struct nft_instruction *e = &p->insn[i];

        switch (e->op) {
        case OP_VERDICT:
            *jump = e->arg.verdict.chain;
            return e->arg.verdict.code;
        case OP_CMP:
            if (!expr_compare(regs + e->source, e)) {
                return NFT_VERDICT_NEXT;
            }
            break;
        case OP_META_SET:
        case OP_CT_SET:
            k_memcpy(&mark, regs + e->source, 4);
            if (e->op == OP_META_SET) {
                pkt->mark = mark;
            } else {
                ct_set_mark(pkt, mark);
            }
            break;
        case OP_LOOKUP: {
            const struct nft_set *set = nft_set_find(sets, e->arg.set.name, 0);
            const struct nft_verdict *verdict;
            int hit;

            verdict = nft_set_lookup(set, regs + e->source, &hit);
            if (verdict) {
                *jump = verdict->chain;
                return verdict->code;
            }
            if (hit == (e->key == 1)) {
                return NFT_VERDICT_NEXT;
            }
            break;
        }
        case OP_NAT:
        case OP_MASQ:
            return expr_translate(pkt, e, regs, family);
        case OP_COUNTER:
            spin_lock(&e->arg.counter.lock);
            e->arg.counter.packets++;
            e->arg.counter.bytes += pkt->len;
            spin_unlock(&e->arg.counter.lock);
            break;
        case OP_IMMEDIATE:
        case OP_META:
        case OP_PAYLOAD:
        case OP_CT:
        case OP_BITWISE:
        case OP_FIB:
            if (!expr_write(regs, e, pkt, family, point)) {
                return NFT_VERDICT_NEXT;
            }
            break;
        default:
            return NFT_VERDICT_NEXT;
        }
    }
    return NFT_VERDICT_NEXT;
}
