#ifndef _NET_H_
#define _NET_H_

#include "../lib/kint.h"

/*
 * net: the network stack's entry from the kernel, its default address, its
 * counters and its lock.
 *
 * The stack defaults to QEMU's SLIRP user network; netconf.h takes another
 * address from the boot line. Every address here is in host byte order, and
 * the protocol layers convert to network order as they build packets.
 *
 * A TCP socket and its control block have a lock of their own
 * (socket/socklock.h). The rest of the stack is guarded by the big lock
 * (../proc/smp.h) and `net_lock` together: a call on a stream takes them only
 * for the parts that reach it (`net_enter`), and every other entry takes the
 * big lock at its start, so that the rest runs on one processor at a time, in
 * one of two contexts. Its shared state has no lock of its own: each layer
 * builds an outgoing packet in a buffer of its file (`eth_tx_frame`,
 * `ip_tx_buf` and `ip6_tx_buf`, which are each processor's own, `tcp_tx_buf`,
 * the ARP, ICMP and UDP buffers), each driver has one transmit ring, and both
 * contexts walk the datagram sockets and the ARP cache.
 *
 *   * Interrupt context: a card's receive handler, which may answer with an
 *     acknowledgement, a reset, an ARP reply or an ICMP message, and the
 *     timers, TCP's and the others'. Handlers run with interrupts off
 *     and do not nest, so two of them never interleave.
 *   * System call context: `sendto`, `connect`, `listen`, a ping and the
 *     rest, which run with interrupts on, so that the timer and audio keep
 *     running through a long call. A card's or the timer's interrupt can
 *     arrive while such a call is half way through building a packet.
 *
 * A system call therefore brackets every use of the shared state with
 * `net_lock` and `net_unlock`, which disable interrupts for the bracket; in a
 * handler, where interrupts are already off, the bracket changes nothing. A
 * system call transmits or touches the ARP cache only inside one. Most
 * drivers' transmits take `net_lock` around their descriptors as well. The
 * RTL8168 serializes its descriptors with its own lock, and its deferred poll
 * takes the big lock only around the input of a batch.
 */

/* The address, mask and gateway the first interface takes when the boot
   line gives none: QEMU's SLIRP network. The configuration in force is in
   each interface's record, and the first's also in netconf.h's
   `net_ip_addr`, `net_ip_mask` and `net_ip_gateway`. */
#define NET_IP_ADDR_DEFAULT    0x0A00020FUL /* 10.0.2.15     */
#define NET_IP_MASK_DEFAULT    0xFFFFFF00UL /* 255.255.255.0 */
#define NET_IP_GATEWAY_DEFAULT 0x0A000202UL /* 10.0.2.2      */

/* The ephemeral ports, which TCP and UDP give a socket that bound none, as
   Linux keeps its ip_local_port_range: the lowest in the low 16 bits of
   `net_port_range` and the highest in the high 16, so that one load reads
   both ends of one range. 32768 to 60999 until a write of
   /proc/sys/net/ipv4/ip_local_port_range sets others (`net_port_range_set`). */
#define NET_PORT_RANGE_DEFAULT ((60999UL << 16) | 32768UL)
#define NET_PORT_LOW(r)        ((uint32_t)(r) & 0xFFFFu)
#define NET_PORT_HIGH(r)       ((uint32_t)(r) >> 16)
extern uint32_t net_port_range;

/* The first port a process without privilege may bind, Linux's PROT_SOCK,
   and the lowest the ephemeral range may start at. */
#define NET_PORT_UNPRIVILEGED 1024u

/** Make `low` through `high` the ephemeral range, as Linux's
 * `ipv4_local_port_range` does after a write: 0, or -EINVAL, which changes
 * nothing, when `high` is below `low`, `low` below NET_PORT_UNPRIVILEGED
 * or `high` above 65535. The first range set whose ends are both even or
 * both odd is logged, as Linux logs it, since the port searches give a
 * connection the ports of the low end's parity and a bind the others. */
int net_port_range_set(int low, int high);

/* The first interface's station address, which `netdev_probe` copies in; all
   zeros with no card. */
extern uint8_t net_mac[6];

/*
 * The MIB counters /proc/net/snmp reports, named as RFC 1213 and Linux name
 * them: the datagrams and segments each layer took in and sent out, and the
 * ones it dropped, by reason. They count from boot and wrap at 2^32, as
 * Linux's do on i386. Every path that changes one runs with interrupts off,
 * as the rule above has it, so they need no lock of their own.
 */
struct net_mib {
    uint32_t ip_in_receives;       /* every datagram a card or the loopback gave IP */
    uint32_t ip_in_hdr_errors;     /* a bad version, length or header checksum */
    uint32_t ip_in_addr_errors;    /* for another host, not a group, or a spoofed source */
    uint32_t ip_forw_datagrams;    /* forwarded to another host (`ip_forward`) */
    uint32_t ip_in_no_routes;      /* to be forwarded, with no route to its destination */
    uint32_t ip_in_unknown_protos; /* a protocol other than ICMP, UDP and TCP */
    uint32_t ip_in_discards;       /* a broadcast that is not UDP, or no memory */
    uint32_t ip_in_delivers;       /* handed to ICMP, UDP or TCP */
    uint32_t ip_out_requests;      /* every datagram the protocols gave IP to send */
    uint32_t ip_out_discards;  /* refused by a full card, or no memory for the loopback backlog */
    uint32_t ip_out_no_routes; /* no interface reaches the destination */
    uint32_t ip_reasm_timeout; /* datagrams whose fragments did not all come in time */
    uint32_t ip_reasm_reqds;   /* fragments received */
    uint32_t ip_reasm_oks;     /* datagrams reassembled */
    uint32_t ip_reasm_fails;   /* datagrams given up: overlap, timeout, limits */
    uint32_t ip_frag_oks;      /* datagrams sent in fragments */
    uint32_t ip_frag_fails;    /* datagrams refused for DF, or a fragment that could not leave */
    uint32_t ip_frag_creates;  /* fragments made */
    uint32_t icmp_in_msgs;
    uint32_t icmp_in_errors; /* shorter than an ICMP header */
    uint32_t icmp_in_dest_unreachs;
    uint32_t icmp_in_time_excds;
    uint32_t icmp_in_echos;
    uint32_t icmp_in_echo_reps;
    uint32_t icmp_out_msgs;
    uint32_t icmp_out_dest_unreachs;
    uint32_t icmp_out_echos;
    uint32_t icmp_out_echo_reps;
    uint32_t tcp_active_opens;  /* a connect's SYN */
    uint32_t tcp_passive_opens; /* a listener's SYN-ACK */
    uint32_t tcp_attempt_fails; /* a handshake ended by a reset or a timeout */
    uint32_t tcp_estab_resets;  /* an open connection ended by a reset or a timeout */
    uint32_t tcp_in_segs;
    uint32_t tcp_out_segs;
    uint32_t tcp_retrans_segs;
    /* A bad length, header length or checksum, or a SYN in ESTABLISHED. */
    uint32_t tcp_in_errs;
    uint32_t tcp_out_rsts;
    /* The TcpExt counts of /proc/net/netstat, as Linux names them: the
     * segments of data received again whole (DelayedACKLost), the
     * retransmission timeouts, the connections ended by data no program
     * will read, by a close with data unread and by the timeouts, the
     * connections that skipped TIME_WAIT for a full table of them, the
     * challenge acknowledgements of
     * RFC 5961 sent, the SYNs challenged, the SYNs and SYN-ACKs sent
     * again, which RetransSegs counts too, the answers of a handshake not
     * yet ended, of a segment outside the receive window, of one to a
     * connection in TIME_WAIT and of a challenge held back by
     * TCP_INVALID_RATELIMIT, the keepalive probes sent, and
     * the probes of a larger segment lost and taken; the fast
     * recoveries without SACK and with it, and the segments they sent
     * again; and the segments dropped because a call had the socket and
     * too much was left to it already, or there was no memory to leave
     * them. */
    uint32_t tcp_delayed_ack_lost;
    uint32_t tcp_reno_recovery;
    uint32_t tcp_sack_recovery;
    uint32_t tcp_fast_retrans;
    uint32_t tcp_timeouts;
    uint32_t tcp_abort_on_data;
    uint32_t tcp_abort_on_close;
    uint32_t tcp_abort_on_timeout;
    uint32_t tcp_backlog_drop;
    uint32_t tcp_time_wait_overflow;
    uint32_t tcp_challenge_ack;
    uint32_t tcp_syn_challenge;
    uint32_t tcp_syn_retrans;
    uint32_t tcp_ack_skipped_syn_recv;
    uint32_t tcp_ack_skipped_seq;
    uint32_t tcp_ack_skipped_time_wait;
    uint32_t tcp_ack_skipped_challenge;
    uint32_t tcp_keepalive;
    uint32_t tcp_mtup_fail;
    uint32_t tcp_mtup_success;
    uint32_t udp_in_datagrams;
    uint32_t udp_no_ports; /* no socket has the port */
    uint32_t udp_in_errors;
    uint32_t udp_out_datagrams;
    uint32_t udp_rcvbuf_errors; /* dropped for a receive queue's budget */
};

extern struct net_mib net_mib;

/**
 * Bring the stack up: empty the lists of control blocks and sockets, probe
 * the cards, give the first the boot line's address (`netconf_publish`), and
 * give each card that a `rach2.ifaddr=` names the address it gives
 * (`netconf_apply_by_mac`). Returns 1 when a card came up, 0 when none did.
 *
 * Called once, at boot, after PCI enumeration and with interrupts ready,
 * unless the boot line has `rach2.nonet`.
 */
int init_network(void);

/** The name of the first interface's driver, for the boot log, or "none". */
const char *net_status(void);

/** Why `init_network` brought no card up, for the boot log: the reason of
 * the last card that failed, or "no supported network card". */
const char *net_error(void);

/** Log each card's driver, station address, driver detail and IPv4
 * configuration, then netconsole's state. Called once, at boot, after
 * `init_network` returned 1. */
void net_print_info(void);

/**
 * Disable interrupts for a bracket around the stack's shared state, and
 * return the flags `net_unlock` restores at its end. A bracket inside another
 * is safe, since each restores the flags it saved. The rule for using them is
 * at the top of this file.
 */
uint32_t net_lock(void);
void net_unlock(uint32_t flags);

/**
 * Enter the parts of the network that the big lock and `net_lock` still guard,
 * for a call that has a stream (socket/socket.h): to send, to ask a route or to
 * draw a random number. Returns the flags for `net_leave`. Brackets nest, and
 * so do these inside an arrival's or a timer's. The caller holds no spinlock
 * unless it holds the big lock already.
 */
uint32_t net_enter(void);

/** Leave what `net_enter` entered. */
void net_leave(uint32_t flags);

#endif /* _NET_H_ */
