/* The checker and interpreter of BPF programs: a cgroup's, which judge its
 * members' device accesses and its sockets' packets, and a socket's filter,
 * which judges the datagrams the socket is given. */
#ifndef RACH2_DEVBPF_H
#define RACH2_DEVBPF_H

#include "../../lib/kint.h"

struct devbpf_map;
struct devbpf_prog;
struct net_group_pkt;
struct sock_fprog_k;

/* The most instructions a program may have, Linux's BPF_MAXINSNS, the most
 * maps one may use, MAX_USED_MAPS, and the bytes of its stack. */
#define DEVBPF_MAX_INSNS 4096u
#define DEVBPF_MAX_MAPS  64u
#define DEVBPF_STACK     512

/* The opcode of a 64-bit constant, which takes two instructions, and the
 * source register that makes it a map. */
#define DEVBPF_LD_IMM64 0x18u
#define DEVBPF_SRC_MAP  1u

/* The mode of a load of the packet's bytes at a constant offset, BPF_ABS. */
#define DEVBPF_MODE_ABS 0x20u

/* One eBPF instruction as bpf(2) takes it: the low four bits of `regs` are
 * the destination register and the high four the source. */
struct devbpf_insn {
    uint8_t code;
    uint8_t regs;
    int16_t off;
    int32_t imm;
};

/* A program's instructions and what they refer to. The constant of an
 * instruction that loads a map is the map's place in `maps`. */
struct devbpf_code {
    struct devbpf_insn *insns;
    uint32_t len;             /* instructions */
    int packet;               /* judges packets, not devices */
    int filter;               /* a socket's filter, BPF_PROG_TYPE_SOCKET_FILTER,
                                 a program of packets whose answer is the
                                 bytes to keep and which may load them by
                                 BPF_LD_ABS */
    struct devbpf_map **maps; /* NULL for none */
    uint32_t nmaps;
};

/*
 * Check a program before it may run, as Linux's verifier would for the
 * instructions these programs need: loads of the context, loads and stores
 * of the stack and of a map's value, an atomic addition to a value, ALU
 * operations other than multiplication, division and byte swaps, forward
 * jumps, a map's lookup, the copy of a packet's bytes to the stack, a
 * filter's BPF_LD_ABS with the context in R6, and exit. Every instruction
 * must be reached and every register and word of the stack read must hold
 * a value; a pointer may be copied, moved by a constant within what it
 * points to and, when it is a lookup's answer, compared with 0, which it
 * must be before it is used; and R0 at each exit must be a number, 0 or 1
 * but in a filter. Returns 0, or -EINVAL for an instruction that is
 * malformed, not supported or not reached, -EACCES for an access the rules
 * forbid, with the reason, which names the instruction, in `why` (`cap`
 * bytes, NUL-terminated), or -ENOMEM.
 */
int devbpf_check(const struct devbpf_code *code, char *why, uint32_t cap);

/*
 * Run a program that `devbpf_check` accepted. `ctx` is a device program's
 * struct bpf_cgroup_dev_ctx: the access, DEVFS_ACC_ bits, in the high half
 * of the first word and the type in the low half, 1 for a block device and
 * 2 for a character device, then the major and the minor; it is not read
 * for a program of packets, which judges `pkt`. Returns the program's
 * answer: 1 to allow and 0 to refuse, or a filter's R0, the bytes to keep,
 * which is 0 too when a BPF_LD_ABS reads past the packet's end, as on
 * Linux. Runs with interrupts off when the program has maps, since a
 * packet's program may run in an interrupt.
 */
uint32_t devbpf_run(const struct devbpf_code *code, const uint32_t ctx[3],
                    const struct net_group_pkt *pkt);

/*
 * SO_ATTACH_BPF (bpf.c): the filter of a socket (sockfilter.h) that runs
 * the program of type BPF_PROG_TYPE_SOCKET_FILTER the caller's descriptor
 * `fd` is open on, with a reference to it, into `*out`, which the caller
 * frees with `sock_filter_free`. Returns 0, -EBADF for no such descriptor,
 * -EINVAL for one of something else, as Linux's bpf_prog_get_type answers,
 * or -ENOMEM.
 */
int devbpf_sock_filter(int fd, struct sock_fprog_k **out);

#endif
