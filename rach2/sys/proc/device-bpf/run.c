/*
 * run.c: the interpreter of BPF programs, as devbpf.h gives its contract.
 * It runs only what the checker accepted, so a pointer in a register points
 * where the program may read and write, and no access is checked again but
 * a packet's, whose length the checker cannot know.
 */

#include "devbpf.h"
#include "insn.h"
#include "map.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../network/net_hook.h"

/** Whether the comparison `op` of `a` with `b` holds. */
static int compare(unsigned int op, uint64_t a, uint64_t b)
{
    switch (op) {
    case J_JEQ:
        return a == b;
    case J_JGT:
        return a > b;
    case J_JGE:
        return a >= b;
    case J_JSET:
        return (a & b) != 0;
    case J_JNE:
        return a != b;
    case J_JSGT:
        return (int64_t)a > (int64_t)b;
    case J_JSGE:
        return (int64_t)a >= (int64_t)b;
    case J_JLT:
        return a < b;
    case J_JLE:
        return a <= b;
    case J_JSLT:
        return (int64_t)a < (int64_t)b;
    default:
        return (int64_t)a <= (int64_t)b;
    }
}

/** Whether the jump `insn` is taken with the registers `r`. */
static int jump_taken(const struct devbpf_insn *insn, const uint64_t *r)
{
    unsigned int op = OP(insn->code);
    uint64_t dv = r[DST(insn)];
    uint64_t sv = SRCX(insn->code) ? r[SRC(insn)] : (uint64_t)(int64_t)insn->imm;

    if (op == J_JA) {
        return 1;
    }
    if (CLASS(insn->code) == C_JMP32) {
        dv = (uint32_t)dv;
        sv = (uint32_t)sv;
        if (op == J_JSGT || op == J_JSGE || op == J_JSLT || op == J_JSLE) {
            dv = (uint64_t)(int64_t)(int32_t)dv;
            sv = (uint64_t)(int64_t)(int32_t)sv;
        }
    }
    return compare(op, dv, sv);
}

/** Carry out the ALU instruction `insn` on the registers `r`. */
static void alu(const struct devbpf_insn *insn, uint64_t *r)
{
    int narrow = CLASS(insn->code) == C_ALU;
    uint64_t dv = r[DST(insn)];
    uint64_t sv = SRCX(insn->code) ? r[SRC(insn)] : (uint64_t)(int64_t)insn->imm;

    if (narrow) {
        dv = (uint32_t)dv;
        sv = (uint32_t)sv;
    }
    switch (OP(insn->code)) {
    case A_ADD:
        dv += sv;
        break;
    case A_SUB:
        dv -= sv;
        break;
    case A_OR:
        dv |= sv;
        break;
    case A_AND:
        dv &= sv;
        break;
    case A_LSH:
        dv <<= sv & (narrow ? 31u : 63u);
        break;
    case A_RSH:
        dv >>= sv & (narrow ? 31u : 63u);
        break;
    case A_NEG:
        dv = 0 - dv;
        break;
    case A_XOR:
        dv ^= sv;
        break;
    case A_MOV:
        dv = sv;
        break;
    default:
        if (narrow) {
            dv = (uint32_t)((int32_t)dv >> (sv & 31u));
        } else {
            dv = (uint64_t)((int64_t)dv >> (sv & 63u));
        }
        break;
    }
    r[DST(insn)] = narrow ? (uint32_t)dv : dv;
}

/** Load `size` bytes at `at`, the rest of the result 0. Both architectures
 * are little-endian. */
static uint64_t load(const void *at, uint32_t size)
{
    uint64_t v = 0;

    k_memcpy(&v, at, size);
    return v;
}

/** Carry out the store `insn`: of a register or a constant, or the addition
 * of a register to what is there, which nothing comes between, since a
 * program with maps runs with interrupts off under the big lock. */
static void store(const struct devbpf_insn *insn, const uint64_t *r)
{
    uint8_t *at = (uint8_t *)(uintptr_t)r[DST(insn)] + insn->off;
    uint64_t v = CLASS(insn->code) == C_ST ? (uint64_t)(int64_t)insn->imm : r[SRC(insn)];
    uint32_t size = SIZE_BYTES(insn->code);

    if (MODE(insn->code) == M_ATOMIC) {
        v += load(at, size);
    }
    k_memcpy(at, &v, size);
}

/** Copy `len` bytes of `pkt` from `off`, counted from its IP header, to
 * `to`, as Linux's bpf_skb_load_bytes does: -EFAULT with `to` zeroed when
 * the packet ends before them. */
static int64_t packet_load(const struct net_group_pkt *pkt, uint32_t off, uint8_t *to, uint32_t len)
{
    uint32_t total = pkt->hdr_len + pkt->len, n = 0;

    if (off > total || len > total - off) {
        k_memset(to, 0, len);
        return -EFAULT;
    }
    if (off < pkt->hdr_len) {
        n = pkt->hdr_len - off < len ? pkt->hdr_len - off : len;
        k_memcpy(to, pkt->hdr + off, n);
    }
    if (n < len) {
        k_memcpy(to + n, pkt->data + (off + n - pkt->hdr_len), len - n);
    }
    return 0;
}

/** Carry out a filter's BPF_LD_ABS `insn` on `pkt`: R0 takes the bytes at
 * the offset, from network order. Returns 0, or -EFAULT when the packet
 * ends before them or the offset is negative, one of Linux's SKF_ offsets
 * to headers this packet's copy has not. */
static int load_abs(const struct devbpf_insn *insn, uint64_t *r, const struct net_group_pkt *pkt)
{
    uint8_t b[4];
    uint32_t i, n = SIZE_BYTES(insn->code);

    if (insn->imm < 0 || packet_load(pkt, (uint32_t)insn->imm, b, n) != 0) {
        return -EFAULT;
    }
    r[0] = 0;
    for (i = 0; i < n; i++) {
        r[0] = r[0] << 8 | b[i];
    }
    return 0;
}

/** Carry out the call of the helper `id`: its answer in R0. */
static void call(int id, uint64_t *r, const struct net_group_pkt *pkt)
{
    if (id == F_SKB_LOAD) {
        r[0] =
            (uint64_t)packet_load(pkt, (uint32_t)r[2], (uint8_t *)(uintptr_t)r[3], (uint32_t)r[4]);
    } else {
        const struct devbpf_map *map = (const struct devbpf_map *)(uintptr_t)r[1];
        void *found = devbpf_map_find(map, (const void *)(uintptr_t)r[2]);

        r[0] = (uintptr_t)found;
    }
}

uint32_t devbpf_run(const struct devbpf_code *code, const uint32_t ctx[3],
                    const struct net_group_pkt *pkt)
{
    uint64_t r[NREGS], stack[DEVBPF_STACK / 8];
    uint32_t skb[SKB_WORDS], pc = 0;

    k_memset(r, 0, sizeof(r));
    k_memset(stack, 0, sizeof(stack));
    if (code->packet) {
        k_memset(skb, 0, sizeof(skb));
        skb[SKB_LEN] = pkt->hdr_len + pkt->len;
        skb[SKB_PROTOCOL] = (uint32_t)(pkt->protocol >> 8 | (pkt->protocol & 0xffu) << 8);
        ctx = skb;
    }
    r[1] = (uintptr_t)ctx;
    r[10] = (uintptr_t)(stack + DEVBPF_STACK / 8);
    for (;;) {
        const struct devbpf_insn *insn = &code->insns[pc++];

        switch (CLASS(insn->code)) {
        case C_LD: /* a filter's load of the packet, a constant of two
                      instructions, or a map */
            if (MODE(insn->code) == DEVBPF_MODE_ABS) {
                if (load_abs(insn, r, pkt) != 0) {
                    return 0;
                }
                break;
            }
            if (SRC(insn) == DEVBPF_SRC_MAP) {
                r[DST(insn)] = (uintptr_t)code->maps[insn->imm];
            } else {
                r[DST(insn)] = (uint32_t)insn->imm | (uint64_t)(uint32_t)insn[1].imm << 32;
            }
            pc++;
            break;
        case C_LDX:
            r[DST(insn)] =
                load((const uint8_t *)(uintptr_t)r[SRC(insn)] + insn->off, SIZE_BYTES(insn->code));
            break;
        case C_ST:
        case C_STX:
            store(insn, r);
            break;
        case C_JMP:
        case C_JMP32:
            if (OP(insn->code) == J_EXIT) {
                return code->filter ? (uint32_t)r[0] : (uint32_t)(r[0] & 1u);
            }
            if (OP(insn->code) == J_CALL) {
                call(insn->imm, r, pkt);
            } else if (jump_taken(insn, r)) {
                pc += (uint32_t)insn->off;
            }
            break;
        default:
            alu(insn, r);
            break;
        }
    }
}
