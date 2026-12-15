/* The checker and interpreter of a cgroup's device programs. */
#ifndef RACH2_DEVBPF_H
#define RACH2_DEVBPF_H

#include "../../lib/kint.h"

/* The most instructions a program may have, Linux's BPF_MAXINSNS. */
#define DEVBPF_MAX_INSNS 4096u

/* One eBPF instruction as bpf(2) takes it: the low four bits of `regs` are
 * the destination register and the high four the source. */
struct devbpf_insn {
    uint8_t code;
    uint8_t regs;
    int16_t off;
    int32_t imm;
};

/*
 * Check a program of BPF_PROG_TYPE_CGROUP_DEVICE before it may run, as
 * Linux's verifier would for the instructions such a program needs: loads
 * of the context, ALU operations other than multiplication, division and
 * byte swaps, forward jumps and exit. Every instruction must be reached,
 * every register read must hold a value, the context pointer may be copied
 * but not changed, compared or returned, and R0 at each exit must be 0 or
 * 1. Returns 0, or -EINVAL for an instruction that is malformed, not
 * supported or not reached, or -EACCES for a register or context access the
 * rules forbid, with the reason, which names the instruction, in `why`
 * (`cap` bytes, NUL-terminated).
 */
int devbpf_check(const struct devbpf_insn *insns, uint32_t len, char *why, uint32_t cap);

/*
 * Run a program that `devbpf_check` accepted on the context Linux's struct
 * bpf_cgroup_dev_ctx holds: the access, DEVFS_ACC_ bits, in the high half
 * of the first word and the type in the low half, 1 for a block device and 2
 * for a character device, then the major and the minor. Returns the
 * program's answer, 1 to allow and 0 to refuse.
 */
int devbpf_run(const struct devbpf_insn *insns, const uint32_t ctx[3]);

#endif
