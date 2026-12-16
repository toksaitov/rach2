/* The fields of an eBPF instruction's code, from Linux's
 * include/uapi/linux/bpf.h and bpf_common.h, for the checker and the
 * interpreter. */
#ifndef RACH2_DEVBPF_INSN_H
#define RACH2_DEVBPF_INSN_H

#define CLASS(code) ((code) & 0x07u)
#define SIZE(code)  ((code) & 0x18u)
#define MODE(code)  ((code) & 0xe0u)
#define OP(code)    ((code) & 0xf0u)
#define SRCX(code)  ((code) & 0x08u)

#define C_LD    0x00u
#define C_LDX   0x01u
#define C_ST    0x02u
#define C_STX   0x03u
#define C_ALU   0x04u
#define C_JMP   0x05u
#define C_JMP32 0x06u
#define C_ALU64 0x07u

#define S_W  0x00u
#define S_H  0x08u
#define S_B  0x10u
#define S_DW 0x18u

#define M_MEM    0x60u
#define M_ATOMIC 0xc0u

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

/* The registers: R0 to R9, and the frame pointer R10, the end of the stack,
 * which may not be written. */
#define NREGS 11

/* The helpers a program may call, Linux's BPF_FUNC_ numbers. */
#define F_MAP_LOOKUP 1
#define F_SKB_LOAD   26

/* The words of a packet's context, Linux's struct __sk_buff, up to the last
 * one a program may read, and the two it may: the packet's length from its
 * IP header, and its EtherType in network order. */
#define SKB_WORDS    5
#define SKB_LEN      0
#define SKB_PROTOCOL 4

/** The bytes a load or store of `code` moves. */
#define SIZE_BYTES(code) \
    (SIZE(code) == S_DW ? 8 : SIZE(code) == S_W ? 4 : SIZE(code) == S_H ? 2 : 1)

#endif
