/*
 * sockfilter.h: classic BPF, the socket filters of SO_ATTACH_FILTER, as
 * Linux's net/core/filter.c checks and runs them. A program is a list of
 * at most SOCK_FILTER_MAX instructions over an accumulator A, an index X
 * and sixteen words of scratch memory, run on each datagram a socket is
 * given before it is queued: its answer is how many bytes of the datagram
 * to keep, 0 dropping it. libudev's monitors, DHCP clients and libpcap
 * attach one.
 */

#ifndef _SOCKFILTER_H_
#define _SOCKFILTER_H_

#include "../../lib/kint.h"

/* Linux's BPF_MAXINSNS, the most instructions a program may have. */
#define SOCK_FILTER_MAX 4096

/* One instruction, Linux's struct sock_filter: an operation, the jumps
 * taken when a test holds and when it does not, and a constant. */
struct sock_filter_insn {
    uint16_t code;
    uint8_t jt;
    uint8_t jf;
    uint32_t k;
};

/* A checked program, from the heap: `len` instructions in `insns`. */
struct sock_fprog_k {
    uint32_t len;
    struct sock_filter_insn insns[1];
};

/*
 * The datagram a program runs on and what the socket layer knows of it.
 * Offset 0 is `data`, the bytes the socket would queue: the IP datagram for
 * a raw IPv4 socket, the message after the IP header for a ping or raw IPv6
 * one, the frame past its link-layer header for a packet socket, which is
 * SOCK_DGRAM here, the UDP header and its payload for a UDP socket, and a
 * netlink message for a netlink one. Linux's negative offsets reach the
 * network header, `net`, from SKF_NET_OFF, and the link-layer header,
 * `ll`, from SKF_LL_OFF; NULL when there is none. The rest are what the
 * ancillary loads read: the EtherType in host order, the packet type
 * (PACKET_HOST and the rest), the interface's index, the mark and the
 * hardware type of the interface.
 */
struct sock_filter_pkt {
    const uint8_t *data;
    uint32_t len;
    const uint8_t *net;
    uint32_t net_len;
    const uint8_t *ll;
    uint32_t ll_len;
    uint16_t protocol;
    uint8_t pkttype;
    uint16_t hatype;
    uint32_t ifindex;
    uint32_t mark;
};

/**
 * Check the `len` instructions at `insns` as Linux's bpf_check_classic
 * does: a length from 1 to SOCK_FILTER_MAX, known operations, a constant
 * division and shift in range, scratch memory within its sixteen words and
 * never read before every path stored it, jumps that land inside the
 * program, and a return last. On success the program is copied to the heap
 * into `*out`, which the caller frees with `sock_filter_free`. Returns 0,
 * -EINVAL for a program the check refuses, or -ENOMEM.
 */
int sock_filter_make(const struct sock_filter_insn *insns, uint32_t len, struct sock_fprog_k **out);

/** Free a program `sock_filter_make` gave; NULL is ignored. */
void sock_filter_free(struct sock_fprog_k *prog);

/**
 * Run `prog` on `pkt` and return its answer, the bytes to keep: 0 drops
 * the datagram. A load past the bytes there is ends the program with 0, as
 * on Linux, and so does a division by an X of 0. Never sleeps.
 */
uint32_t sock_filter_run(const struct sock_fprog_k *prog, const struct sock_filter_pkt *pkt);

#endif /* _SOCKFILTER_H_ */
