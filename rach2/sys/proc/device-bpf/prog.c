/*
 * prog.c: the checker and the interpreter of the cgroup device programs
 * that bpf(2) loads, as devbpf.h gives their contracts.
 */

#include "devbpf.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"

/* The fields of an instruction's code, Linux's include/uapi/linux/bpf.h and
 * bpf_common.h. */
#define CLASS(code) ((code) & 0x07u)
#define SIZE(code)  ((code) & 0x18u)
#define MODE(code)  ((code) & 0xe0u)
#define OP(code)    ((code) & 0xf0u)
#define SRCX(code)  ((code) & 0x08u)

#define C_LDX   0x01u
#define C_ALU   0x04u
#define C_JMP   0x05u
#define C_JMP32 0x06u
#define C_ALU64 0x07u

#define S_W  0x00u
#define S_H  0x08u
#define S_B  0x10u
#define S_DW 0x18u

#define M_MEM 0x60u

#define A_ADD  0x00u
#define A_SUB  0x10u
#define A_OR   0x40u
#define A_AND  0x50u
#define A_LSH  0x60u
#define A_RSH  0x70u
#define A_NEG  0x80u
#define A_XOR  0xa0u
#define A_MOV  0xb0u
#define A_ARSH 0xc0u

#define J_JA   0x00u
#define J_JEQ  0x10u
#define J_JGT  0x20u
#define J_JGE  0x30u
#define J_JSET 0x40u
#define J_JNE  0x50u
#define J_JSGT 0x60u
#define J_JSGE 0x70u
#define J_CALL 0x80u
#define J_EXIT 0x90u
#define J_JLT  0xa0u
#define J_JLE  0xb0u
#define J_JSLT 0xc0u
#define J_JSLE 0xd0u

#define DST(insn) ((insn)->regs & 0x0fu)
#define SRC(insn) ((insn)->regs >> 4)

/* The registers, R0 to R9 and the frame pointer R10, which a device
 * program has no use for and may neither read nor write. */
#define NREGS 11

/* The context's size, struct bpf_cgroup_dev_ctx's. */
#define CTX_SIZE 12

/* What the checker knows of a register: the bits a scalar may have set, from
 * 0 to 64, or one of these. */
#define R_UNINIT 0xffu
#define R_CTX    0xfeu

/* The checker's state: the program, the instruction it is at, the
 * registers there, each instruction's registers as the paths seen so far
 * leave them and whether a path reaches it, and the buffer for the reason
 * of a refusal. */
struct checker {
    const struct devbpf_insn *insns;
    uint32_t len;
    uint32_t at;
    uint8_t regs[NREGS];
    uint8_t *st;   /* NREGS bytes for each instruction */
    uint8_t *seen; /* one byte for each instruction */
    char *why;
    uint32_t cap;
};

/** Write "insn N: reason" for the instruction the checker is at into its
 * buffer, and return `rc`. */
static int refuse(struct checker *c, const char *reason, int rc)
{
    char num[12];
    uint32_t at = 0, k = 0, n = c->at;
    const char *head = "insn ";

    if (c->cap == 0) {
        return rc;
    }
    do {
        num[k++] = (char)('0' + n % 10u);
        n /= 10u;
    } while (n != 0);
    while (*head && at + 1 < c->cap) {
        c->why[at++] = *head++;
    }
    while (k != 0 && at + 1 < c->cap) {
        c->why[at++] = num[--k];
    }
    if (at + 2 < c->cap) {
        c->why[at++] = ':';
        c->why[at++] = ' ';
    }
    while (*reason && at + 1 < c->cap) {
        c->why[at++] = *reason++;
    }
    c->why[at] = 0;
    return rc;
}

/** The number of significant bits of `v`. */
static uint8_t bitlen(uint32_t v)
{
    uint8_t n = 0;

    while (v != 0) {
        n++;
        v >>= 1;
    }
    return n;
}

/** The bits an immediate may set in a 64-bit or, when `narrow`, a 32-bit
 * operation, which sign-extends it to 64 bits or keeps its 32. */
static uint8_t imm_bits(int32_t imm, int narrow)
{
    if (narrow) {
        return bitlen((uint32_t)imm);
    }
    return imm < 0 ? 64 : bitlen((uint32_t)imm);
}

/** Merge what reaches an instruction by one more path into `into`. */
static void merge(uint8_t *into, const uint8_t *from)
{
    unsigned int r;

    for (r = 0; r < NREGS; r++) {
        if (into[r] == from[r]) {
            continue;
        }
        if (into[r] == R_UNINIT || from[r] == R_UNINIT || into[r] == R_CTX || from[r] == R_CTX) {
            into[r] = R_UNINIT;
        } else if (from[r] > into[r]) {
            into[r] = from[r];
        }
    }
}

/** Pass the current registers on to the instruction `to`. */
static void reach(struct checker *c, uint32_t to)
{
    if (!c->seen[to]) {
        k_memcpy(c->st + to * NREGS, c->regs, NREGS);
        c->seen[to] = 1;
    } else {
        merge(c->st + to * NREGS, c->regs);
    }
}

/** Whether `op` is one of the ALU operations the checker takes. */
static int alu_supported(unsigned int op)
{
    return op == A_ADD || op == A_SUB || op == A_OR || op == A_AND || op == A_LSH || op == A_RSH ||
           op == A_NEG || op == A_XOR || op == A_MOV || op == A_ARSH;
}

/** Check the encoding of an ALU instruction, its operation, registers and
 * reserved fields. Returns 0 or the refusal. */
static int alu_form(struct checker *c, const struct devbpf_insn *insn)
{
    unsigned int op = OP(insn->code), d = DST(insn), s = SRC(insn);
    int x = SRCX(insn->code) != 0;

    if (!alu_supported(op)) {
        return refuse(c, "unsupported ALU operation", -EINVAL);
    }
    if (insn->off != 0 || d >= NREGS || s >= NREGS || (op == A_NEG && (x || insn->imm))) {
        return refuse(c, "invalid ALU instruction", -EINVAL);
    }
    if (d == 10) {
        return refuse(c, "frame pointer is read only", -EACCES);
    }
    if (x ? insn->imm != 0 : s != 0) {
        return refuse(c, "reserved fields in use", -EINVAL);
    }
    return 0;
}

/** The bits the destination of a checked operation other than a move may
 * have set after it, from `dv` and `sv` before it, `width` the operation's
 * width. */
static uint8_t alu_bits(const struct devbpf_insn *insn, uint8_t dv, uint8_t sv, uint8_t width)
{
    unsigned int op = OP(insn->code);
    int x = SRCX(insn->code) != 0;

    if (dv > width) {
        dv = width;
    }
    if (op == A_AND) {
        if (!x && width == 64 && insn->imm < 0) {
            sv = width;
        }
        return dv < sv ? dv : sv;
    }
    if (op == A_RSH && !x) {
        return dv > insn->imm ? (uint8_t)(dv - insn->imm) : 0;
    }
    return op == A_RSH ? dv : width;
}

/** Check one ALU instruction and apply it to the registers. Returns 0 or
 * the refusal. */
static int check_alu(struct checker *c, const struct devbpf_insn *insn)
{
    unsigned int op = OP(insn->code), d = DST(insn);
    int narrow = CLASS(insn->code) == C_ALU, x = SRCX(insn->code) != 0;
    uint8_t width = narrow ? 32 : 64, dv, sv;
    int rc = alu_form(c, insn);

    if (rc) {
        return rc;
    }
    sv = x ? c->regs[SRC(insn)] : imm_bits(insn->imm, narrow);
    if (sv == R_UNINIT) {
        return refuse(c, "source register not set", -EACCES);
    }
    if (op == A_MOV) {
        if (sv == R_CTX && narrow) {
            return refuse(c, "context pointer truncated", -EACCES);
        }
        c->regs[d] = sv == R_CTX ? R_CTX : (sv > width ? width : sv);
        return 0;
    }
    dv = c->regs[d];
    if (dv == R_UNINIT) {
        return refuse(c, "destination register not set", -EACCES);
    }
    if (dv == R_CTX || sv == R_CTX) {
        return refuse(c, "arithmetic on the context pointer", -EACCES);
    }
    if ((op == A_LSH || op == A_RSH || op == A_ARSH) && !x &&
        (insn->imm < 0 || insn->imm >= width)) {
        return refuse(c, "invalid shift", -EINVAL);
    }
    c->regs[d] = alu_bits(insn, dv, sv, width);
    return 0;
}

/** Check one load and apply it to the registers: a load of the context
 * alone, at the offsets and sizes Linux's cgroup_dev_is_valid_access lets
 * through. */
static int check_ldx(struct checker *c, const struct devbpf_insn *insn)
{
    static const uint8_t bytes[4] = {4, 2, 1, 8};
    unsigned int d = DST(insn), s = SRC(insn);
    int size;

    if (MODE(insn->code) != M_MEM || insn->imm != 0 || d >= NREGS || s >= NREGS) {
        return refuse(c, "invalid load", -EINVAL);
    }
    if (d == 10) {
        return refuse(c, "frame pointer is read only", -EACCES);
    }
    if (c->regs[s] != R_CTX) {
        return refuse(c, "load from other than the context", -EACCES);
    }
    size = bytes[SIZE(insn->code) >> 3];
    if (insn->off < 0 || insn->off + size > CTX_SIZE || insn->off % size != 0 ||
        (insn->off < 4 ? size > 4 : size != 4)) {
        return refuse(c, "invalid context access", -EACCES);
    }
    c->regs[d] = (uint8_t)(size * 8);
    return 0;
}

/** Check an exit: R0 must hold 0 or 1. */
static int check_exit(struct checker *c, const struct devbpf_insn *insn)
{
    if (CLASS(insn->code) != C_JMP || SRCX(insn->code) || insn->regs || insn->off || insn->imm) {
        return refuse(c, "invalid exit", -EINVAL);
    }
    if (c->regs[0] == R_UNINIT || c->regs[0] == R_CTX) {
        return refuse(c, "R0 holds no value", -EACCES);
    }
    if (c->regs[0] > 1) {
        return refuse(c, "R0 may be other than 0 or 1", -EINVAL);
    }
    return 0;
}

/** Check a conditional jump's operands: scalars, with the reserved field of
 * the form unused. */
static int check_compare(struct checker *c, const struct devbpf_insn *insn)
{
    unsigned int d = DST(insn), s = SRC(insn);
    int x = SRCX(insn->code) != 0;

    if (d >= NREGS || s >= NREGS || (x ? insn->imm != 0 : s != 0)) {
        return refuse(c, "invalid jump", -EINVAL);
    }
    if (c->regs[d] == R_UNINIT || (x && c->regs[s] == R_UNINIT)) {
        return refuse(c, "comparison of a register not set", -EACCES);
    }
    if (c->regs[d] == R_CTX || (x && c->regs[s] == R_CTX)) {
        return refuse(c, "comparison of the context pointer", -EACCES);
    }
    return 0;
}

/** Check one jump or exit, and pass the registers on to where it goes. */
static int check_jmp(struct checker *c, const struct devbpf_insn *insn)
{
    unsigned int op = OP(insn->code);
    uint32_t to;
    int rc;

    if (op == J_EXIT) {
        return check_exit(c, insn);
    }
    if (op == J_CALL || op > J_JSLE) {
        return refuse(c, "unsupported jump", -EINVAL);
    }
    if (insn->off < 0) {
        return refuse(c, "back jump", -EINVAL);
    }
    to = c->at + 1u + (uint32_t)insn->off;
    if (to >= c->len) {
        return refuse(c, "jump out of range", -EINVAL);
    }
    if (op == J_JA) {
        if (CLASS(insn->code) != C_JMP || SRCX(insn->code) || insn->regs || insn->imm) {
            return refuse(c, "invalid jump", -EINVAL);
        }
        reach(c, to);
        return 0;
    }
    rc = check_compare(c, insn);
    if (rc == 0 && c->at + 1u == c->len) {
        rc = refuse(c, "falls off the end of the program", -EINVAL);
    }
    if (rc == 0) {
        reach(c, to);
        reach(c, c->at + 1u);
    }
    return rc;
}

/** Check the instruction the checker is at, and pass the registers on. */
static int check_one(struct checker *c)
{
    const struct devbpf_insn *insn = &c->insns[c->at];
    unsigned int cls = CLASS(insn->code);
    int rc;

    if (!c->seen[c->at]) {
        return refuse(c, "unreachable instruction", -EINVAL);
    }
    k_memcpy(c->regs, c->st + c->at * NREGS, NREGS);
    if (cls == C_JMP || cls == C_JMP32) {
        return check_jmp(c, insn);
    }
    if (cls == C_ALU || cls == C_ALU64) {
        rc = check_alu(c, insn);
    } else if (cls == C_LDX) {
        rc = check_ldx(c, insn);
    } else {
        rc = refuse(c, "unsupported instruction class", -EINVAL);
    }
    if (rc == 0 && c->at + 1u == c->len) {
        rc = refuse(c, "falls off the end of the program", -EINVAL);
    }
    if (rc == 0) {
        reach(c, c->at + 1u);
    }
    return rc;
}

int devbpf_check(const struct devbpf_insn *insns, uint32_t len, char *why, uint32_t cap)
{
    struct checker c;
    int rc = 0;

    if (cap) {
        why[0] = 0;
    }
    if (len == 0 || len > DEVBPF_MAX_INSNS) {
        return len ? -E2BIG : -EINVAL;
    }
    c.insns = insns;
    c.len = len;
    c.why = why;
    c.cap = cap;
    c.st = kmalloc(len * (NREGS + 1u));
    if (!c.st) {
        return -ENOMEM;
    }
    c.seen = c.st + len * NREGS;
    k_memset(c.seen, 0, len);
    k_memset(c.st, R_UNINIT, NREGS);
    c.st[1] = R_CTX;
    c.seen[0] = 1;
    for (c.at = 0; c.at < len && rc == 0; c.at++) {
        rc = check_one(&c);
    }
    kfree(c.st);
    return rc;
}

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

int devbpf_run(const struct devbpf_insn *insns, const uint32_t ctx[3])
{
    uint64_t r[NREGS];
    uint32_t pc = 0;

    k_memset(r, 0, sizeof(r));
    for (;;) {
        const struct devbpf_insn *insn = &insns[pc++];
        unsigned int cls = CLASS(insn->code), op = OP(insn->code);
        unsigned int d = DST(insn);
        uint64_t sv, dv;

        if (cls == C_LDX) {
            /* The checker proved the source is the context: read it. */
            const uint8_t *at = (const uint8_t *)ctx + insn->off;

            switch (SIZE(insn->code)) {
            case S_B:
                r[d] = at[0];
                break;
            case S_H:
                r[d] = (uint64_t)at[0] | (uint64_t)at[1] << 8;
                break;
            default:
                r[d] = ctx[insn->off / 4];
                break;
            }
            continue;
        }
        if (cls == C_JMP || cls == C_JMP32) {
            if (op == J_EXIT) {
                return (int)(r[0] & 1u);
            }
            if (op == J_JA) {
                pc += (uint32_t)insn->off;
                continue;
            }
            dv = r[d];
            sv = SRCX(insn->code) ? r[SRC(insn)] : (uint64_t)(int64_t)insn->imm;
            if (cls == C_JMP32) {
                dv = (uint32_t)dv;
                sv = (uint32_t)sv;
                if (op == J_JSGT || op == J_JSGE || op == J_JSLT || op == J_JSLE) {
                    dv = (uint64_t)(int64_t)(int32_t)dv;
                    sv = (uint64_t)(int64_t)(int32_t)sv;
                }
            }
            if (compare(op, dv, sv)) {
                pc += (uint32_t)insn->off;
            }
            continue;
        }
        dv = r[d];
        sv = SRCX(insn->code) ? r[SRC(insn)] : (uint64_t)(int64_t)insn->imm;
        if (cls == C_ALU) {
            dv = (uint32_t)dv;
            sv = (uint32_t)sv;
        }
        switch (op) {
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
            dv <<= sv & (cls == C_ALU ? 31u : 63u);
            break;
        case A_RSH:
            dv >>= sv & (cls == C_ALU ? 31u : 63u);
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
            if (cls == C_ALU) {
                dv = (uint32_t)((int32_t)dv >> (sv & 31u));
            } else {
                dv = (uint64_t)((int64_t)dv >> (sv & 63u));
            }
            break;
        }
        r[d] = cls == C_ALU ? (uint32_t)dv : dv;
    }
}
