/*
 * prog.c: the checker of BPF programs, as devbpf.h gives its contract.
 */

#include "devbpf.h"
#include "insn.h"
#include "map.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"

/* The size of a device program's context, struct bpf_cgroup_dev_ctx. */
#define DEV_CTX_SIZE 12

/* The words of the stack. */
#define STACK_WORDS (DEVBPF_STACK / 4)

/* What a register holds: nothing yet; a number, of which the checker knows
 * the bits that may be set and sometimes the value; or a pointer, to the
 * context, the end of the stack, a map, the value a lookup found, or the
 * same before it was compared with 0, when it may be no value. */
#define R_UNINIT 0u
#define R_SCALAR 1u
#define R_CTX    2u
#define R_STACK  3u
#define R_MAP    4u
#define R_VALUE  5u
#define R_FOUND  6u

/* One register. A field that its kind does not use is 0, so that two can be
 * compared whole. */
struct reg {
    uint8_t kind;
    uint8_t bits;  /* the low bits a number may have set, 0 to 64 */
    uint8_t known; /* a number whose value is `val`, not negative */
    uint8_t map;   /* the map of R_MAP, R_VALUE and R_FOUND */
    int32_t val;   /* or the offset of a pointer to the stack or a value */
};

/* What is known before an instruction: the registers, and for each word of
 * the stack, from the lowest, whether it was written. */
struct state {
    struct reg r[NREGS];
    uint32_t stack[STACK_WORDS / 32];
};

/* The checker's state: the program, the instruction it is at and what is
 * known there, each instruction's state as the paths seen so far leave it
 * and whether a path reaches it, and the buffer for the reason of a
 * refusal. */
struct checker {
    const struct devbpf_code *code;
    uint32_t at;
    struct state now;
    struct state *st; /* one for each instruction */
    uint8_t *seen;    /* one byte for each instruction */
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

/** Whether `a` and `b` are known to hold the same. */
static int reg_same(const struct reg *a, const struct reg *b)
{
    return a->kind == b->kind && a->bits == b->bits && a->known == b->known && a->map == b->map &&
           a->val == b->val;
}

/** Make `r` hold nothing but `kind`, with `map` and the offset `val`. */
static void reg_set(struct reg *r, unsigned int kind, unsigned int map, int32_t val)
{
    k_memset(r, 0, sizeof(*r));
    r->kind = (uint8_t)kind;
    r->map = (uint8_t)map;
    r->val = val;
}

/** Make `r` a number with at most its `bits` low bits set. */
static void reg_number(struct reg *r, unsigned int bits)
{
    reg_set(r, R_SCALAR, 0, 0);
    r->bits = (uint8_t)bits;
}

/** Make `r` the number `v`. */
static void reg_value(struct reg *r, int32_t v, int narrow)
{
    reg_number(r, imm_bits(v, narrow));
    if (v >= 0) {
        r->known = 1;
        r->val = v;
    }
}

/** Merge what reaches an instruction by one more path into `into`. */
static void merge(struct state *into, const struct state *from)
{
    unsigned int i;

    for (i = 0; i < NREGS; i++) {
        struct reg *a = &into->r[i];
        const struct reg *b = &from->r[i];

        if (reg_same(a, b)) {
            continue;
        }
        if (a->kind == R_SCALAR && b->kind == R_SCALAR) {
            reg_number(a, a->bits > b->bits ? a->bits : b->bits);
        } else {
            reg_set(a, R_UNINIT, 0, 0);
        }
    }
    for (i = 0; i < STACK_WORDS / 32; i++) {
        into->stack[i] &= from->stack[i];
    }
}

/** Pass what is known now on to the instruction `to`. */
static void reach(struct checker *c, uint32_t to)
{
    if (!c->seen[to]) {
        c->st[to] = c->now;
        c->seen[to] = 1;
    } else {
        merge(&c->st[to], &c->now);
    }
}

/** Whether every word of the stack that holds one of the `size` bytes at
 * `off` from its end was written. */
static int stack_written(const struct checker *c, int off, int size)
{
    int w, last = (DEVBPF_STACK + off + size - 1) / 4;

    for (w = (DEVBPF_STACK + off) / 4; w <= last; w++) {
        if (!(c->now.stack[w / 32] & (1u << (w % 32)))) {
            return 0;
        }
    }
    return 1;
}

/** Record that the `size` bytes at `off` from the stack's end, which are
 * whole words, were written. */
static void stack_write(struct checker *c, int off, int size)
{
    int w;

    for (w = (DEVBPF_STACK + off) / 4; w < (DEVBPF_STACK + off + size) / 4; w++) {
        c->now.stack[w / 32] |= 1u << (w % 32);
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

/** Move the pointer in register `d` by the constant of an addition: one to
 * the stack or to a map's value, to another place within it. Returns 0 or
 * the refusal. */
static int pointer_add(struct checker *c, const struct devbpf_insn *insn)
{
    struct reg *r = &c->now.r[DST(insn)];
    int32_t low = 0, high;

    if ((r->kind != R_STACK && r->kind != R_VALUE) || OP(insn->code) != A_ADD ||
        CLASS(insn->code) != C_ALU64 || SRCX(insn->code)) {
        return refuse(c, "arithmetic on a pointer", -EACCES);
    }
    if (r->kind == R_STACK) {
        low = -DEVBPF_STACK;
        high = 0;
    } else {
        high = (int32_t)c->code->maps[r->map]->value_size;
    }
    if (insn->imm < low - high || insn->imm > high - low || r->val + insn->imm < low ||
        r->val + insn->imm > high) {
        return refuse(c, "pointer moved out of what it points to", -EACCES);
    }
    r->val += insn->imm;
    return 0;
}

/** Check one move and apply it to the registers. */
static int check_mov(struct checker *c, const struct devbpf_insn *insn)
{
    struct reg *d = &c->now.r[DST(insn)];
    const struct reg *s = &c->now.r[SRC(insn)];
    int narrow = CLASS(insn->code) == C_ALU;

    if (!SRCX(insn->code)) {
        reg_value(d, insn->imm, narrow);
        return 0;
    }
    if (s->kind == R_UNINIT) {
        return refuse(c, "source register not set", -EACCES);
    }
    if (narrow && s->kind != R_SCALAR) {
        return refuse(c, "pointer truncated", -EACCES);
    }
    *d = *s;
    if (narrow && d->bits > 32) {
        d->bits = 32;
    }
    return 0;
}

/** Check one ALU instruction and apply it to the registers. Returns 0 or
 * the refusal. */
static int check_alu(struct checker *c, const struct devbpf_insn *insn)
{
    unsigned int op = OP(insn->code);
    struct reg *d = &c->now.r[DST(insn)];
    const struct reg *s = &c->now.r[SRC(insn)];
    int narrow = CLASS(insn->code) == C_ALU, x = SRCX(insn->code) != 0;
    uint8_t width = narrow ? 32 : 64;
    int rc = alu_form(c, insn);

    if (rc) {
        return rc;
    }
    if (op == A_MOV) {
        return check_mov(c, insn);
    }
    if (d->kind == R_UNINIT) {
        return refuse(c, "destination register not set", -EACCES);
    }
    if (x && s->kind == R_UNINIT) {
        return refuse(c, "source register not set", -EACCES);
    }
    if (x && s->kind != R_SCALAR) {
        return refuse(c, "arithmetic on a pointer", -EACCES);
    }
    if (d->kind != R_SCALAR) {
        return pointer_add(c, insn);
    }
    if ((op == A_LSH || op == A_RSH || op == A_ARSH) && !x &&
        (insn->imm < 0 || insn->imm >= width)) {
        return refuse(c, "invalid shift", -EINVAL);
    }
    reg_number(d, alu_bits(insn, d->bits, x ? s->bits : imm_bits(insn->imm, narrow), width));
    return 0;
}

/** Whether a load of `size` bytes at `off` of the context is one that Linux
 * lets a program of this kind make: cgroup_dev_is_valid_access, or of a
 * packet's struct __sk_buff the length and the protocol. */
static int ctx_readable(const struct checker *c, int off, int size)
{
    if (c->code->packet) {
        return size == 4 && (off == SKB_LEN * 4 || off == SKB_PROTOCOL * 4);
    }
    return off >= 0 && off + size <= DEV_CTX_SIZE && off % size == 0 &&
           (off < 4 ? size <= 4 : size == 4);
}

/** Check that the `size` bytes at `off` from the pointer `r` are within the
 * stack or the value it points to, and aligned to their size. Returns 0 or
 * the refusal. */
static int check_range(struct checker *c, const struct reg *r, int off, int size)
{
    int at = r->val + off;

    if (r->kind != R_STACK && r->kind != R_VALUE) {
        return refuse(c,
                      r->kind == R_FOUND ? "use of a value not compared with 0"
                                         : "access through other than a pointer to memory",
                      -EACCES);
    }
    if (r->kind == R_STACK ? at < -DEVBPF_STACK || at + size > 0
                           : at < 0 || at + size > (int)c->code->maps[r->map]->value_size) {
        return refuse(c, "access out of bounds", -EACCES);
    }
    return at % size != 0 ? refuse(c, "misaligned access", -EACCES) : 0;
}

/** Check one load and apply it to the registers. */
static int check_ldx(struct checker *c, const struct devbpf_insn *insn)
{
    unsigned int d = DST(insn), s = SRC(insn);
    int size = SIZE_BYTES(insn->code), rc;

    if (MODE(insn->code) != M_MEM || insn->imm != 0 || d >= NREGS || s >= NREGS) {
        return refuse(c, "invalid load", -EINVAL);
    }
    if (d == 10) {
        return refuse(c, "frame pointer is read only", -EACCES);
    }
    if (c->now.r[s].kind == R_CTX) {
        if (!ctx_readable(c, insn->off, size)) {
            return refuse(c, "invalid context access", -EACCES);
        }
    } else {
        rc = check_range(c, &c->now.r[s], insn->off, size);
        if (rc) {
            return rc;
        }
        if (c->now.r[s].kind == R_STACK && !stack_written(c, c->now.r[s].val + insn->off, size)) {
            return refuse(c, "load of stack not written", -EACCES);
        }
    }
    reg_number(&c->now.r[d], (unsigned int)size * 8u);
    return 0;
}

/** Check one store, of a number to the stack or a map's value, or an atomic
 * addition to a map's value, and record the words of the stack it writes,
 * which it writes whole. */
static int check_store(struct checker *c, const struct devbpf_insn *insn)
{
    unsigned int d = DST(insn), s = SRC(insn), mode = MODE(insn->code);
    int reg = CLASS(insn->code) == C_STX, size = SIZE_BYTES(insn->code), rc;
    const struct reg *to;

    if (d >= NREGS || s >= NREGS || (reg ? insn->imm != 0 : s != 0) ||
        (mode != M_MEM && !(reg && mode == M_ATOMIC && size >= 4))) {
        return refuse(c, "invalid or unsupported store", -EINVAL);
    }
    to = &c->now.r[d];
    if (reg && c->now.r[s].kind != R_SCALAR) {
        return refuse(c, "store of other than a number", -EACCES);
    }
    rc = check_range(c, to, insn->off, size);
    if (rc) {
        return rc;
    }
    if (to->kind == R_STACK) {
        if (mode == M_ATOMIC || size < 4) {
            return refuse(c, "unsupported store to the stack", -EINVAL);
        }
        stack_write(c, to->val + insn->off, size);
    }
    return 0;
}

/** Check the load of a constant, which takes the next instruction too: a
 * 64-bit number, or a map. */
static int check_imm64(struct checker *c, const struct devbpf_insn *insn)
{
    const struct devbpf_insn *next = insn + 1;
    struct reg *d;

    if (insn->code != DEVBPF_LD_IMM64) {
        return refuse(c, "unsupported instruction class", -EINVAL);
    }
    if (c->at + 1u >= c->code->len || next->code || next->regs || next->off || insn->off ||
        DST(insn) >= NREGS || SRC(insn) > DEVBPF_SRC_MAP) {
        return refuse(c, "invalid load of a constant", -EINVAL);
    }
    if (DST(insn) == 10) {
        return refuse(c, "frame pointer is read only", -EACCES);
    }
    if (c->seen[c->at + 1u]) {
        return refuse(c, "jump into a constant", -EINVAL);
    }
    d = &c->now.r[DST(insn)];
    if (SRC(insn) != DEVBPF_SRC_MAP) {
        reg_number(d, 64);
        return 0;
    }
    if (next->imm != 0 || insn->imm < 0 || (uint32_t)insn->imm >= c->code->nmaps) {
        return refuse(c, "invalid map", -EINVAL);
    }
    reg_set(d, R_MAP, (unsigned int)insn->imm, 0);
    return 0;
}

/** Check a filter's BPF_LD_ABS, as Linux's check_ld_abs does: R6 must hold
 * the context, R0 takes the bytes at the constant offset, and R1 to R5 hold
 * nothing after it. */
static int check_ld_abs(struct checker *c, const struct devbpf_insn *insn)
{
    unsigned int i;

    if (!c->code->filter) {
        return refuse(c, "BPF_LD_ABS not allowed for this program type", -EINVAL);
    }
    if (insn->regs != 0 || insn->off != 0 || SIZE(insn->code) == S_DW) {
        return refuse(c, "BPF_LD_ABS uses reserved fields", -EINVAL);
    }
    if (c->now.r[6].kind != R_CTX) {
        return refuse(c, "R6 is not the context", -EINVAL);
    }
    for (i = 1; i <= 5; i++) {
        reg_set(&c->now.r[i], R_UNINIT, 0, 0);
    }
    reg_number(&c->now.r[0], (unsigned int)SIZE_BYTES(insn->code) * 8u);
    return 0;
}

/** Check a load of the class BPF_LD: a filter's BPF_LD_ABS, or a constant,
 * which takes the next instruction too, past which the checker then moves. */
static int check_ld(struct checker *c, const struct devbpf_insn *insn)
{
    int rc;

    if (MODE(insn->code) == DEVBPF_MODE_ABS) {
        return check_ld_abs(c, insn);
    }
    rc = check_imm64(c, insn);
    c->at += rc == 0;
    return rc;
}

/** Check that R2 of a lookup points to a key of `size` bytes on the stack,
 * all written. */
static int check_key(struct checker *c, int size)
{
    const struct reg *key = &c->now.r[2];

    if (key->kind != R_STACK || key->val % 4 != 0 || key->val + size > 0) {
        return refuse(c, "R2 is no key on the stack", -EACCES);
    }
    return stack_written(c, key->val, size) ? 0 : refuse(c, "key not written", -EACCES);
}

/** Check that R2 to R4 of a packet's copy are an offset, a buffer on the
 * stack and its constant length, whole words, and record the copy. */
static int check_copy(struct checker *c)
{
    const struct reg *to = &c->now.r[3], *len = &c->now.r[4];

    if (c->now.r[2].kind != R_SCALAR) {
        return refuse(c, "R2 is no offset", -EACCES);
    }
    if (len->kind != R_SCALAR || !len->known || len->val == 0 || len->val > DEVBPF_STACK) {
        return refuse(c, "R4 is no known length", -EACCES);
    }
    if (to->kind != R_STACK || to->val + len->val > 0) {
        return refuse(c, "R3 is no buffer on the stack", -EACCES);
    }
    if (to->val % 4 != 0 || len->val % 4 != 0) {
        return refuse(c, "unsupported copy of part of a word", -EINVAL);
    }
    stack_write(c, to->val, len->val);
    return 0;
}

/** Check the call of a helper and apply it: R0 is its answer, and R1 to R5
 * hold nothing after it. */
static int check_call(struct checker *c, const struct devbpf_insn *insn)
{
    struct reg answer;
    unsigned int i;
    int rc;

    if (insn->code != (C_JMP | J_CALL) || insn->regs || insn->off ||
        !(insn->imm == F_MAP_LOOKUP || (insn->imm == F_SKB_LOAD && c->code->packet))) {
        return refuse(c, "unsupported call", -EINVAL);
    }
    if (insn->imm == F_MAP_LOOKUP) {
        unsigned int map = c->now.r[1].map;

        if (c->now.r[1].kind != R_MAP) {
            return refuse(c, "R1 is no map", -EACCES);
        }
        rc = check_key(c, (int)c->code->maps[map]->key_size);
        reg_set(&answer, R_FOUND, map, 0);
    } else {
        if (c->now.r[1].kind != R_CTX) {
            return refuse(c, "R1 is not the context", -EACCES);
        }
        rc = check_copy(c);
        reg_number(&answer, 64);
    }
    if (rc) {
        return rc;
    }
    c->now.r[0] = answer;
    for (i = 1; i <= 5; i++) {
        reg_set(&c->now.r[i], R_UNINIT, 0, 0);
    }
    return 0;
}

/** Check an exit: R0 must hold a number, 0 or 1 but in a filter. */
static int check_exit(struct checker *c, const struct devbpf_insn *insn)
{
    if (CLASS(insn->code) != C_JMP || SRCX(insn->code) || insn->regs || insn->off || insn->imm) {
        return refuse(c, "invalid exit", -EINVAL);
    }
    if (c->now.r[0].kind != R_SCALAR) {
        return refuse(c, "R0 holds no value", -EACCES);
    }
    if (c->now.r[0].bits > 1 && !c->code->filter) {
        return refuse(c, "R0 may be other than 0 or 1", -EINVAL);
    }
    return 0;
}

/** Whether the jump `insn` compares the answer of a lookup with 0. */
static int null_test(const struct checker *c, const struct devbpf_insn *insn)
{
    unsigned int op = OP(insn->code);

    return c->now.r[DST(insn)].kind == R_FOUND && CLASS(insn->code) == C_JMP && !SRCX(insn->code) &&
           insn->imm == 0 && (op == J_JEQ || op == J_JNE);
}

/** Check a conditional jump's operands: numbers, or a lookup's answer
 * compared with 0, with the reserved field of the form unused. */
static int check_compare(struct checker *c, const struct devbpf_insn *insn)
{
    unsigned int d = DST(insn), s = SRC(insn);
    int x = SRCX(insn->code) != 0;

    if (d >= NREGS || s >= NREGS || (x ? insn->imm != 0 : s != 0)) {
        return refuse(c, "invalid jump", -EINVAL);
    }
    if (c->now.r[d].kind == R_UNINIT || (x && c->now.r[s].kind == R_UNINIT)) {
        return refuse(c, "comparison of a register not set", -EACCES);
    }
    if ((c->now.r[d].kind != R_SCALAR || (x && c->now.r[s].kind != R_SCALAR)) &&
        !null_test(c, insn)) {
        return refuse(c, "comparison of a pointer", -EACCES);
    }
    return 0;
}

/** Pass what is known on to the two places a checked conditional jump goes:
 * after a test of a lookup's answer, one has the value and the other 0. */
static void branch(struct checker *c, const struct devbpf_insn *insn, uint32_t to)
{
    struct reg *r = &c->now.r[DST(insn)], found = *r;
    int test = null_test(c, insn), if_null = OP(insn->code) == J_JEQ;

    if (test && if_null) {
        reg_value(r, 0, 0);
    } else if (test) {
        reg_set(r, R_VALUE, found.map, 0);
    }
    reach(c, to);
    if (test && if_null) {
        reg_set(r, R_VALUE, found.map, 0);
    } else if (test) {
        reg_value(r, 0, 0);
    }
    reach(c, c->at + 1u);
}

/** Check one jump, other than a call or an exit, and pass what is known on
 * to where it goes. */
static int check_jmp(struct checker *c, const struct devbpf_insn *insn)
{
    unsigned int op = OP(insn->code);
    uint32_t to;
    int rc;

    if (op > J_JSLE) {
        return refuse(c, "unsupported jump", -EINVAL);
    }
    if (insn->off < 0) {
        return refuse(c, "back jump", -EINVAL);
    }
    to = c->at + 1u + (uint32_t)insn->off;
    if (to >= c->code->len) {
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
    if (rc == 0) {
        branch(c, insn, to);
    }
    return rc;
}

/** Check the instruction the checker is at, and pass what is known on. */
static int check_one(struct checker *c)
{
    const struct devbpf_insn *insn = &c->code->insns[c->at];
    unsigned int cls = CLASS(insn->code);
    int rc;

    if (!c->seen[c->at]) {
        return refuse(c, "unreachable instruction", -EINVAL);
    }
    c->now = c->st[c->at];
    if ((cls == C_JMP || cls == C_JMP32) && OP(insn->code) == J_EXIT) {
        return check_exit(c, insn);
    }
    if ((cls == C_JMP || cls == C_JMP32) && OP(insn->code) != J_CALL) {
        return check_jmp(c, insn);
    }
    if (cls == C_ALU || cls == C_ALU64) {
        rc = check_alu(c, insn);
    } else if (cls == C_LDX) {
        rc = check_ldx(c, insn);
    } else if (cls == C_ST || cls == C_STX) {
        rc = check_store(c, insn);
    } else if (cls == C_LD) {
        rc = check_ld(c, insn);
    } else {
        rc = check_call(c, insn);
    }
    if (rc == 0 && c->at + 1u == c->code->len) {
        rc = refuse(c, "falls off the end of the program", -EINVAL);
    }
    if (rc == 0) {
        reach(c, c->at + 1u);
    }
    return rc;
}

int devbpf_check(const struct devbpf_code *code, char *why, uint32_t cap)
{
    struct checker *c;
    uint32_t len = code->len;
    int rc = 0;

    if (cap) {
        why[0] = 0;
    }
    if (len == 0 || len > DEVBPF_MAX_INSNS) {
        return len ? -E2BIG : -EINVAL;
    }
    c = kzalloc(sizeof(*c) + len * (sizeof(*c->st) + 1u));
    if (!c) {
        return -ENOMEM;
    }
    c->code = code;
    c->why = why;
    c->cap = cap;
    c->st = (struct state *)(c + 1);
    c->seen = (uint8_t *)(c->st + len);
    c->st[0].r[1].kind = R_CTX;
    c->st[0].r[10].kind = R_STACK;
    c->seen[0] = 1;
    for (; c->at < len && rc == 0; c->at++) {
        rc = check_one(c);
    }
    kfree(c);
    return rc;
}
