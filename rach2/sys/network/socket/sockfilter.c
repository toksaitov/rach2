/*
 * sockfilter.c: classic BPF socket filters, as sockfilter.h describes them:
 * the check of a program before it is attached, after Linux's
 * bpf_check_classic, and the interpreter that runs it on each datagram.
 */

#include "sockfilter.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../proc/process.h"

/* The parts of an operation, by Linux's numbers: its class, the size and
 * mode of a load, the operation of an ALU or a jump, and its source. */
#define BPF_CLASS(c) ((c) & 0x07)
#define BPF_LD       0x00
#define BPF_LDX      0x01
#define BPF_ST       0x02
#define BPF_STX      0x03
#define BPF_ALU      0x04
#define BPF_JMP      0x05
#define BPF_RET      0x06
#define BPF_MISC     0x07

#define BPF_W   0x00
#define BPF_H   0x08
#define BPF_B   0x10
#define BPF_IMM 0x00
#define BPF_ABS 0x20
#define BPF_IND 0x40
#define BPF_MEM 0x60
#define BPF_LEN 0x80
#define BPF_MSH 0xa0

#define BPF_ADD 0x00
#define BPF_SUB 0x10
#define BPF_MUL 0x20
#define BPF_DIV 0x30
#define BPF_OR  0x40
#define BPF_AND 0x50
#define BPF_LSH 0x60
#define BPF_RSH 0x70
#define BPF_NEG 0x80
#define BPF_MOD 0x90
#define BPF_XOR 0xa0

#define BPF_JA   0x00
#define BPF_JEQ  0x10
#define BPF_JGT  0x20
#define BPF_JGE  0x30
#define BPF_JSET 0x40

#define BPF_K   0x00
#define BPF_X   0x08
#define BPF_A   0x10
#define BPF_TAX 0x00
#define BPF_TXA 0x80

/* The words of scratch memory, Linux's BPF_MEMWORDS. */
#define BPF_MEMWORDS 16

/* The offsets of a load that reach past the datagram: Linux's SKF_AD_OFF,
 * at and above which a load is an ancillary one, and SKF_NET_OFF and
 * SKF_LL_OFF, from which it reads the network and link-layer headers. */
#define SKF_AD_OFF  0xFFFFF000u
#define SKF_NET_OFF (-0x100000L)
#define SKF_LL_OFF  (-0x200000L)

/* The ancillary loads, offsets from SKF_AD_OFF. */
#define SKF_AD_PROTOCOL         0
#define SKF_AD_PKTTYPE          4
#define SKF_AD_IFINDEX          8
#define SKF_AD_NLATTR           12
#define SKF_AD_NLATTR_NEST      16
#define SKF_AD_MARK             20
#define SKF_AD_QUEUE            24
#define SKF_AD_HATYPE           28
#define SKF_AD_RXHASH           32
#define SKF_AD_CPU              36
#define SKF_AD_ALU_XOR_X        40
#define SKF_AD_VLAN_TAG         44
#define SKF_AD_VLAN_TAG_PRESENT 48
#define SKF_AD_RANDOM           56
#define SKF_AD_VLAN_TPID        60

/** Whether `code` is an operation a program may use, Linux's
 * chk_code_allowed. */
static int code_allowed(uint16_t code)
{
    switch (code) {
    case BPF_ALU | BPF_ADD | BPF_K:
    case BPF_ALU | BPF_ADD | BPF_X:
    case BPF_ALU | BPF_SUB | BPF_K:
    case BPF_ALU | BPF_SUB | BPF_X:
    case BPF_ALU | BPF_MUL | BPF_K:
    case BPF_ALU | BPF_MUL | BPF_X:
    case BPF_ALU | BPF_DIV | BPF_K:
    case BPF_ALU | BPF_DIV | BPF_X:
    case BPF_ALU | BPF_MOD | BPF_K:
    case BPF_ALU | BPF_MOD | BPF_X:
    case BPF_ALU | BPF_AND | BPF_K:
    case BPF_ALU | BPF_AND | BPF_X:
    case BPF_ALU | BPF_OR | BPF_K:
    case BPF_ALU | BPF_OR | BPF_X:
    case BPF_ALU | BPF_XOR | BPF_K:
    case BPF_ALU | BPF_XOR | BPF_X:
    case BPF_ALU | BPF_LSH | BPF_K:
    case BPF_ALU | BPF_LSH | BPF_X:
    case BPF_ALU | BPF_RSH | BPF_K:
    case BPF_ALU | BPF_RSH | BPF_X:
    case BPF_ALU | BPF_NEG:
    case BPF_LD | BPF_W | BPF_ABS:
    case BPF_LD | BPF_H | BPF_ABS:
    case BPF_LD | BPF_B | BPF_ABS:
    case BPF_LD | BPF_W | BPF_LEN:
    case BPF_LD | BPF_W | BPF_IND:
    case BPF_LD | BPF_H | BPF_IND:
    case BPF_LD | BPF_B | BPF_IND:
    case BPF_LD | BPF_IMM:
    case BPF_LD | BPF_MEM:
    case BPF_LDX | BPF_W | BPF_LEN:
    case BPF_LDX | BPF_B | BPF_MSH:
    case BPF_LDX | BPF_IMM:
    case BPF_LDX | BPF_MEM:
    case BPF_ST:
    case BPF_STX:
    case BPF_MISC | BPF_TAX:
    case BPF_MISC | BPF_TXA:
    case BPF_RET | BPF_K:
    case BPF_RET | BPF_A:
    case BPF_JMP | BPF_JA:
    case BPF_JMP | BPF_JEQ | BPF_K:
    case BPF_JMP | BPF_JEQ | BPF_X:
    case BPF_JMP | BPF_JGE | BPF_K:
    case BPF_JMP | BPF_JGE | BPF_X:
    case BPF_JMP | BPF_JGT | BPF_K:
    case BPF_JMP | BPF_JGT | BPF_X:
    case BPF_JMP | BPF_JSET | BPF_K:
    case BPF_JMP | BPF_JSET | BPF_X:
        return 1;
    default:
        return 0;
    }
}

/** Whether `k` is an ancillary load this interpreter carries out. Linux's
 * SKF_AD_PAY_OFFSET, the offset of a datagram's payload by its flow
 * dissector, is not one, and a program that asks for it is refused, as
 * Linux refuses an ancillary load it does not know. */
static int ancillary_known(uint32_t k)
{
    switch (k - SKF_AD_OFF) {
    case SKF_AD_PROTOCOL:
    case SKF_AD_PKTTYPE:
    case SKF_AD_IFINDEX:
    case SKF_AD_NLATTR:
    case SKF_AD_NLATTR_NEST:
    case SKF_AD_MARK:
    case SKF_AD_QUEUE:
    case SKF_AD_HATYPE:
    case SKF_AD_RXHASH:
    case SKF_AD_CPU:
    case SKF_AD_ALU_XOR_X:
    case SKF_AD_VLAN_TAG:
    case SKF_AD_VLAN_TAG_PRESENT:
    case SKF_AD_RANDOM:
    case SKF_AD_VLAN_TPID:
        return 1;
    default:
        return 0;
    }
}

/** Whether a conditional jump's operation is `code`. */
static int cond_jump(uint16_t code)
{
    return BPF_CLASS(code) == BPF_JMP && (code & 0xf0) != BPF_JA;
}

/**
 * Linux's check_load_and_stores: every read of a scratch word follows a
 * store to it on every path that reaches the read. `valid` holds a bit for
 * each word stored, and `masks` the words each instruction is reached with
 * stored by every jump to it. 0, -EINVAL or -ENOMEM.
 */
static int check_stores(const struct sock_filter_insn *f, uint32_t len)
{
    uint16_t *masks = kmalloc((size_t)len * sizeof(*masks));
    uint16_t valid = 0;
    uint32_t pc;
    int rc = 0;

    if (!masks) {
        return -ENOMEM;
    }
    for (pc = 0; pc < len; pc++) {
        masks[pc] = 0xFFFFu;
    }
    for (pc = 0; pc < len && rc == 0; pc++) {
        uint16_t code = f[pc].code;

        valid &= masks[pc];
        if (code == BPF_ST || code == BPF_STX) {
            valid |= (uint16_t)(1u << f[pc].k);
        } else if (code == (BPF_LD | BPF_MEM) || code == (BPF_LDX | BPF_MEM)) {
            if (!(valid & (1u << f[pc].k))) {
                rc = -EINVAL;
            }
        } else if (code == (BPF_JMP | BPF_JA)) {
            masks[pc + 1 + f[pc].k] &= valid;
            valid = 0xFFFFu;
        } else if (cond_jump(code)) {
            masks[pc + 1 + f[pc].jt] &= valid;
            masks[pc + 1 + f[pc].jf] &= valid;
            valid = 0xFFFFu;
        }
    }
    kfree(masks);
    return rc;
}

/** Whether the instruction `t`, at `pc` of a program of `len`, passes
 * Linux's bpf_check_classic: an operation it allows, no division by a
 * constant 0, no shift of 32 or more, a scratch word that exists, a jump
 * that lands inside the program, and an ancillary load it knows. */
static int insn_valid(const struct sock_filter_insn *t, uint32_t pc, uint32_t len)
{
    uint16_t code = t->code;

    if (!code_allowed(code)) {
        return 0;
    }
    if ((code == (BPF_ALU | BPF_DIV | BPF_K) || code == (BPF_ALU | BPF_MOD | BPF_K)) && t->k == 0) {
        return 0;
    }
    if ((code == (BPF_ALU | BPF_LSH | BPF_K) || code == (BPF_ALU | BPF_RSH | BPF_K)) &&
        t->k >= 32) {
        return 0;
    }
    if ((code == (BPF_LD | BPF_MEM) || code == (BPF_LDX | BPF_MEM) || code == BPF_ST ||
         code == BPF_STX) &&
        t->k >= BPF_MEMWORDS) {
        return 0;
    }
    if (code == (BPF_JMP | BPF_JA) && t->k >= len - pc - 1) {
        return 0;
    }
    if (cond_jump(code) && (pc + t->jt + 1 >= len || pc + t->jf + 1 >= len)) {
        return 0;
    }
    return !(BPF_CLASS(code) == BPF_LD && (code & 0xe0) == BPF_ABS && t->k >= SKF_AD_OFF &&
             !ancillary_known(t->k));
}

int sock_filter_make(const struct sock_filter_insn *insns, uint32_t len, struct sock_fprog_k **out)
{
    struct sock_fprog_k *prog;
    uint32_t pc;
    int rc;

    if (len == 0 || len > SOCK_FILTER_MAX) {
        return -EINVAL;
    }
    for (pc = 0; pc < len; pc++) {
        if (!insn_valid(&insns[pc], pc, len)) {
            return -EINVAL;
        }
    }
    if (insns[len - 1].code != (BPF_RET | BPF_K) && insns[len - 1].code != (BPF_RET | BPF_A)) {
        return -EINVAL;
    }
    rc = check_stores(insns, len);
    if (rc != 0) {
        return rc;
    }
    prog = kmalloc(sizeof(*prog) + (size_t)(len - 1) * sizeof(prog->insns[0]));
    if (!prog) {
        return -ENOMEM;
    }
    prog->ops = NULL;
    prog->ebpf = NULL;
    prog->shares = 1;
    prog->len = len;
    k_memcpy(prog->insns, insns, (size_t)len * sizeof(insns[0]));
    *out = prog;
    return 0;
}

int sock_filter_copy(struct sock_fprog_k *from, struct sock_fprog_k **out)
{
    if (from->ops) {
        from->ops->hold(from);
        *out = from;
        return 0;
    }
    return sock_filter_make(from->insns, from->len, out);
}

void sock_filter_free(struct sock_fprog_k *prog)
{
    if (prog && prog->ops) {
        prog->ops->put(prog);
        return;
    }
    kfree(prog);
}

/**
 * The `size` bytes a load at the signed offset `off` reads, as Linux's
 * load_pointer finds them: from the datagram at 0 and up, from the network
 * header at SKF_NET_OFF and up, and from the link-layer header at
 * SKF_LL_OFF and up. NULL when they are not all there.
 */
static const uint8_t *load_at(const struct sock_filter_pkt *pkt, long off, uint32_t size)
{
    const uint8_t *base;
    uint32_t have;
    unsigned long at;

    if (off >= 0) {
        base = pkt->data;
        have = pkt->len;
        at = (unsigned long)off;
    } else if (off >= SKF_NET_OFF) {
        base = pkt->net;
        have = pkt->net_len;
        at = (unsigned long)(off - SKF_NET_OFF);
    } else if (off >= SKF_LL_OFF) {
        base = pkt->ll;
        have = pkt->ll_len;
        at = (unsigned long)(off - SKF_LL_OFF);
    } else {
        return NULL;
    }
    if (!base || at > have || size > have - at) {
        return NULL;
    }
    return base + at;
}

/** Read `size`, 1, 2 or 4, bytes at `p` in network order. */
static uint32_t load_be(const uint8_t *p, uint32_t size)
{
    if (size == 1) {
        return p[0];
    }
    if (size == 2) {
        return ((uint32_t)p[0] << 8) | p[1];
    }
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/**
 * Linux's nla_find over the netlink attributes in the `len` bytes at
 * `head`: the first whose type, its flags left out, is `type`; NULL for
 * none.
 */
static const uint8_t *nla_find(const uint8_t *head, uint32_t len, uint32_t type)
{
    while (len >= 4) {
        uint32_t nla_len = (uint32_t)head[0] | ((uint32_t)head[1] << 8);
        uint32_t nla_type = ((uint32_t)head[2] | ((uint32_t)head[3] << 8)) & 0x3FFFu;
        uint32_t step = (nla_len + 3u) & ~3u;

        if (nla_len < 4 || nla_len > len) {
            return NULL;
        }
        if (nla_type == type) {
            return head;
        }
        if (step >= len) {
            return NULL;
        }
        head += step;
        len -= step;
    }
    return NULL;
}

/**
 * The ancillary loads that read netlink attributes, Linux's
 * bpf_skb_get_nlattr and bpf_skb_get_nlattr_nest: the offset of the
 * attribute of type `x` among those at offset `a`, or inside the nested
 * attribute there, 0 for none.
 */
static uint32_t nlattr_at(const struct sock_filter_pkt *pkt, uint32_t a, uint32_t x, int nest)
{
    const uint8_t *nla, *head;
    uint32_t len;

    if (pkt->len < 4 || a > pkt->len - 4) {
        return 0;
    }
    head = pkt->data + a;
    len = pkt->len - a;
    if (nest) {
        uint32_t outer = (uint32_t)head[0] | ((uint32_t)head[1] << 8);

        if (outer > len || outer < 4) {
            return 0;
        }
        head += 4;
        len = outer - 4;
    }
    nla = nla_find(head, len, x);
    return nla ? (uint32_t)(nla - pkt->data) : 0;
}

/* A generator for SKF_AD_RANDOM, Linux's prandom: xorshift32, seeded with
 * a constant, since a filter's random draw samples and is no secret. */
static uint32_t filter_rand_state = 0x9E3779B9u;

/** The next draw of SKF_AD_RANDOM. */
static uint32_t filter_rand(void)
{
    uint32_t x = filter_rand_state;

    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    filter_rand_state = x;
    return x;
}

/**
 * An ancillary load: the value it gives into `*a`, from the accumulator
 * `a` and the index `x` where it reads them. Returns 0 when the program
 * ends there, with nothing kept, as Linux's does for an interface's index
 * or type when the datagram came by none.
 */
static int ancillary(const struct sock_filter_pkt *pkt, uint32_t k, uint32_t *a, uint32_t x)
{
    switch (k - SKF_AD_OFF) {
    case SKF_AD_PROTOCOL:
        *a = pkt->protocol;
        return 1;
    case SKF_AD_PKTTYPE:
        *a = pkt->pkttype;
        return 1;
    case SKF_AD_IFINDEX:
        *a = pkt->ifindex;
        return pkt->ifindex != 0;
    case SKF_AD_NLATTR:
        *a = nlattr_at(pkt, *a, x, 0);
        return 1;
    case SKF_AD_NLATTR_NEST:
        *a = nlattr_at(pkt, *a, x, 1);
        return 1;
    case SKF_AD_MARK:
        *a = pkt->mark;
        return 1;
    case SKF_AD_HATYPE:
        *a = pkt->hatype;
        return pkt->ifindex != 0;
    case SKF_AD_CPU:
        *a = (uint32_t)arch_cpu_id();
        return 1;
    case SKF_AD_ALU_XOR_X:
        *a ^= x;
        return 1;
    case SKF_AD_RANDOM:
        *a = filter_rand();
        return 1;
    default: /* the queue, the hash and the VLAN tags: none here */
        *a = 0;
        return 1;
    }
}

/**
 * The load `t` into the accumulator `*a` or the index `*x`, from a
 * constant, the scratch words `mem`, the datagram's length, its bytes in
 * network order or an ancillary load (`ancillary`). Returns 0 when the
 * program ends there with nothing kept, as Linux's does for a load past the
 * bytes it has.
 */
static int load(const struct sock_filter_pkt *pkt, const struct sock_filter_insn *t,
                const uint32_t *mem, uint32_t *a, uint32_t *x)
{
    const uint8_t *p;
    uint32_t size;
    long off;

    if (t->code == (BPF_LD | BPF_IMM)) {
        *a = t->k;
    } else if (t->code == (BPF_LDX | BPF_IMM)) {
        *x = t->k;
    } else if (t->code == (BPF_LD | BPF_MEM)) {
        *a = mem[t->k];
    } else if (t->code == (BPF_LDX | BPF_MEM)) {
        *x = mem[t->k];
    } else if (t->code == (BPF_LD | BPF_W | BPF_LEN)) {
        *a = pkt->len;
    } else if (t->code == (BPF_LDX | BPF_W | BPF_LEN)) {
        *x = pkt->len;
    } else if (t->code == (BPF_LDX | BPF_B | BPF_MSH)) {
        p = load_at(pkt, (long)(int32_t)t->k, 1);
        if (!p) {
            return 0;
        }
        *x = 4u * (p[0] & 0x0Fu);
    } else if ((t->code & 0xe0) == BPF_ABS && t->k >= SKF_AD_OFF) {
        return ancillary(pkt, t->k, a, *x);
    } else {
        size = (t->code & 0x18) == BPF_B ? 1u : (t->code & 0x18) == BPF_H ? 2u : 4u;
        off = (long)(int32_t)t->k;
        if ((t->code & 0xe0) == BPF_IND) {
            off = (long)(int32_t)(*x + t->k);
        }
        p = load_at(pkt, off, size);
        if (!p) {
            return 0;
        }
        *a = load_be(p, size);
    }
    return 1;
}

/** The ALU operation of `code` on the accumulator `*a` and `src`. Returns
 * 0 for a division or remainder by 0, which ends the program with nothing
 * kept, as Linux's does. */
static int alu(uint16_t code, uint32_t *a, uint32_t src)
{
    switch (code & 0xf0) {
    case BPF_ADD:
        *a += src;
        break;
    case BPF_SUB:
        *a -= src;
        break;
    case BPF_MUL:
        *a *= src;
        break;
    case BPF_DIV:
    case BPF_MOD:
        if (src == 0) {
            return 0;
        }
        *a = (code & 0xf0) == BPF_DIV ? *a / src : *a % src;
        break;
    case BPF_OR:
        *a |= src;
        break;
    case BPF_AND:
        *a &= src;
        break;
    case BPF_XOR:
        *a ^= src;
        break;
    case BPF_LSH:
        *a <<= (src & 31u);
        break;
    case BPF_RSH:
        *a >>= (src & 31u);
        break;
    default: /* BPF_NEG */
        *a = 0u - *a;
        break;
    }
    return 1;
}

/** Whether the conditional jump of `code` holds for `a` and `src`. */
static int jump_taken(uint16_t code, uint32_t a, uint32_t src)
{
    switch (code & 0xf0) {
    case BPF_JEQ:
        return a == src;
    case BPF_JGT:
        return a > src;
    case BPF_JGE:
        return a >= src;
    default: /* BPF_JSET */
        return (a & src) != 0;
    }
}

uint32_t sock_filter_run(const struct sock_fprog_k *prog, const struct sock_filter_pkt *pkt)
{
    uint32_t mem[BPF_MEMWORDS];
    uint32_t a = 0, x = 0, pc = 0;

    if (prog->ops) {
        return prog->ops->run(prog, pkt);
    }
    k_memset(mem, 0, sizeof(mem));
    while (pc < prog->len) {
        const struct sock_filter_insn *t = &prog->insns[pc++];
        uint32_t src = (t->code & BPF_X) ? x : t->k;

        switch (BPF_CLASS(t->code)) {
        case BPF_RET:
            return (t->code & BPF_A) ? a : t->k;
        case BPF_LD:
        case BPF_LDX:
            if (!load(pkt, t, mem, &a, &x)) {
                return 0;
            }
            break;
        case BPF_ST:
            mem[t->k] = a;
            break;
        case BPF_STX:
            mem[t->k] = x;
            break;
        case BPF_MISC:
            if (t->code == (BPF_MISC | BPF_TAX)) {
                x = a;
            } else {
                a = x;
            }
            break;
        case BPF_ALU:
            if (!alu(t->code, &a, src)) {
                return 0;
            }
            break;
        default: /* BPF_JMP */
            if ((t->code & 0xf0) == BPF_JA) {
                pc += t->k;
            } else {
                pc += jump_taken(t->code, a, src) ? t->jt : t->jf;
            }
            break;
        }
    }
    return 0;
}
