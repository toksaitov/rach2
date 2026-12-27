#ifndef _NET_H_
#define _NET_H_

#include "../arch/arch.h"
#include "../svctimer.h"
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
 * (socket/socklock.h). Everything else in the stack is used inside a bracket,
 * with interrupts off, and there are two kinds:
 *
 *   * `net_lock`: this processor has the stack to itself, and no other is in a
 *     bracket of either kind. It may change anything.
 *   * `net_enter`: other processors may be in the stack too, each in a bracket
 *     of this kind. It reads the interfaces, the addresses, the routes, the
 *     rules, the filters and the bound sockets, which nobody can be changing,
 *     and what it changes has a lock of its own, is a processor's own, or is an
 *     atomic word.
 *
 * Each processor has a lock on a cache line of its own. `net_enter` takes the
 * processor's own and `net_lock` takes all of them, so that packets on two
 * processors share no line for it, and a change waits until every packet under
 * way has gone by and finds no other: what it frees, no packet still reads. A
 * pointer to an interface, a route or a binding is therefore good until its
 * bracket ends, and no longer.
 *
 * `net_lock` may not be entered inside `net_enter`: two processors that did so
 * at once would wait for each other for ever. The lock checker's kernel panics
 * there. So a path enters by `net_enter` only when all that it can reach keeps
 * the rule above, and by `net_lock` otherwise. By `net_enter` come the sends
 * and receives of TCP and UDP, TCP's timer, the TCP segments and UDP datagrams
 * the loopback delivers, and every function that only looks something up. By
 * `net_lock` come the arrivals of the cards, the other deliveries and timers
 * (`NET_TIMER_INIT`), and every change of what a packet reads.
 *
 * What only calls change, the interfaces, addresses, routes and rules among it,
 * they change under the configuration's lock (`net_config_lock`), Linux's
 * `rtnl_mutex`, and inside a `net_lock` bracket both, so a reader needs that
 * lock or a bracket of either kind. Whoever has the lock may sleep, and finds
 * an interface it looked up there until it lets go. What an arrival or a timer
 * changes too, the addresses and routes of a router's advertisement and the
 * ends of lifetimes, any reader reads inside a bracket. Whoever must sleep
 * with an interface and does not want the lock holds the interface by a count
 * (`netdev_hold`), which its end waits for.
 *
 * All that lies behind a card, the neighbours and the datagrams held for them,
 * the frame being built and the driver's transmit, is for one processor at a
 * time: whoever has the stack to itself, or in `net_enter` whoever has
 * `net_link_lock`. A datagram takes it on its way out to a card.
 *
 * The order of the locks is the configuration's, the wireless stations', the
 * bracket, a TCP socket's spinlock, `net_link_lock` and then the locks of the
 * tables, of the queues and of the cards. Nobody sleeps or copies from or to
 * user memory inside a bracket. Brackets nest on a processor, and most drivers'
 * transmits take one around their descriptors as well. The RTL8168 serializes
 * its descriptors with its own lock, and its deferred poll enters a bracket
 * only around the input of a batch.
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
 * Linux's do on i386. Each processor has its own, as Linux's SNMP counters
 * are per processor, and a path counts in its processor's by the name
 * `net_mib`, with interrupts off, so that two packets write no cache line in
 * common. Who reports them adds them up (`net_mib_read`).
 */
struct net_counts {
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
    uint32_t tcp_rcv_pruned; /* a segment's data dropped for want of memory */
    uint32_t tcp_delayed_ack_lost;
    /* The segments refused for their timestamps (RFC 7323): a SYN-ACK that
     * echoes no SYN sent, a segment older than the last, an ACK of a SYN-ACK
     * that echoes none sent, an old acknowledgement alone, and a segment for
     * a connection in TIME_WAIT; and the answers to them held back. */
    uint32_t tcp_paws_active;
    uint32_t tcp_paws_estab;
    uint32_t tcp_tsecr_rejected;
    uint32_t tcp_paws_old_ack;
    uint32_t tcp_paws_time_wait;
    uint32_t tcp_ack_skipped_paws;
    uint32_t tcp_listen_overflows; /* a SYN or a last ACK at a full accept queue */
    uint32_t tcp_listen_drops;     /* those, and the SYNs no memory was left for */
    uint32_t tcp_reno_recovery;
    uint32_t tcp_sack_recovery;
    uint32_t tcp_fast_retrans;
    uint32_t tcp_sack_reorder; /* late segments told by a SACK range */
    uint32_t tcp_ts_reorder;   /* and by the timestamp an acknowledgement echoes */
    /* The cuts of the window taken back: at the end of a recovery, in one
     * by an acknowledgement of a first send, by reports of data received
     * twice, and after a timeout; and those reports, of data below the
     * acknowledgement and past it. */
    uint32_t tcp_full_undo;
    uint32_t tcp_partial_undo;
    uint32_t tcp_dsack_undo;
    uint32_t tcp_loss_undo;
    uint32_t tcp_dsack_recv;
    uint32_t tcp_dsack_ofo_recv;
    uint32_t tcp_timeouts;
    /* The reports of data that came a second time (D-SACK, RFC 2883) noted
     * for an acknowledgement: of data below rcv_nxt, and of data kept past
     * a hole. */
    uint32_t tcp_dsack_old_sent;
    uint32_t tcp_dsack_ofo_sent;
    uint32_t tcp_abort_on_data;
    uint32_t tcp_abort_on_close;
    uint32_t tcp_abort_on_timeout;
    uint32_t tcp_memory_pressures; /* the times the connections came to hold much */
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
    /* The lookups `netdev_route` made, and those that found no route, which
     * /proc/net/stat/rt_cache reports. */
    uint32_t route_lookups;
    uint32_t route_misses;
};

/* One processor's counts, on cache lines of their own. */
union net_mib_cpu {
    struct net_counts mib;
    char pad[(sizeof(struct net_counts) + 63u) / 64u * 64u];
};

extern union net_mib_cpu net_mib_cpus[];

/* The running processor's counts, with interrupts off. */
#define net_mib (net_mib_cpus[arch_cpu_id()].mib)

/** Add up every processor's counts into `*sum`. One counted meanwhile is in the
 * sum or not. */
void net_mib_read(struct net_counts *sum);

/** Add the `n` counts at `from` to the `n` at `to`. */
void net_counts_add(uint32_t *to, const uint32_t *from, uint32_t n);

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
 * Take the lock of the network's configuration, as Linux's `rtnl_lock`: of the
 * interfaces' coming and going, their names, namespaces, ports and flags, and
 * of the addresses, routes, neighbours and rules that a call changes. It
 * sleeps until the lock is free. The caller is outside every bracket, has no
 * station's lock (`wlan_lock`), holds no interface by a count, and does not
 * have the lock already; it copies nothing from or to user memory before it
 * lets go, since a fault may wait for a program that waits for the lock.
 */
void net_config_lock(void);

/** `net_config_lock` if the lock is free: 1, or 0 at once. For the radios'
 * worker, which whoever has the lock may be waiting for. */
int net_config_trylock(void);

/** Give the lock back. */
void net_config_unlock(void);

/** Report, in the lock checker's kernel, a caller without the lock of the
 * configuration. */
#ifdef RACH2_LOCKDEP
void net_assert_config(void);
#else
#define net_assert_config() ((void)0)
#endif

/**
 * Enter a bracket in which this processor has the stack to itself, with
 * interrupts off, and return the flags `net_unlock` restores at its end. A
 * bracket inside another on the same processor only counts; the other is not
 * `net_enter`'s. The rule for the brackets is at the top of this file. The
 * caller holds no lock that is taken inside one, and does not sleep or copy
 * from or to user memory before the bracket ends.
 */
uint32_t net_lock(void);

/** Enter a bracket beside the other processors' `net_enter` brackets, as
 * `net_lock` enters one alone. Inside any other bracket it only counts, so a
 * function that looks something up enters by this wherever it is called. */
uint32_t net_enter(void);

/** End a bracket of either kind. */
void net_unlock(uint32_t flags);

/** `net_lock`, unless another processor is in the stack or this one is in a
 * `net_enter` bracket: 1 with the flags in `*flags`, or 0 with nothing changed.
 * For the network console, whose records may come from code that holds a lock
 * taken inside a bracket. */
int net_trylock(uint32_t *flags);

/** Whether this processor is inside a bracket of either kind. */
int net_lock_held(void);

/** Whether this processor has the stack to itself. Interrupts are off. */
int net_alone(void);

/** Take, and give back, what lies behind the cards for this processor: nothing
 * to do for one that has the stack to itself. It nests on a processor. The
 * caller is inside a bracket and holds no lock of a table or a queue. */
void net_link_lock(void);
void net_link_unlock(void);

/** Enter a bracket by `net_enter` with `net_link_lock` taken in it, and end
 * both: for a driver's transmit and whatever else is called in a bracket or
 * out of one. */
uint32_t net_link_enter(void);
void net_link_leave(uint32_t flags);

/** Panic, in the lock checker's kernel, when the caller is outside a
 * bracket, or for `net_assert_link` when it is in `net_enter`'s without
 * `net_link_lock`. */
#ifdef RACH2_LOCKDEP
void net_assert_held(void);
void net_assert_link(void);
#else
#define net_assert_held() ((void)0)
#define net_assert_link() ((void)0)
#endif

/** The function of a timer of the stack: run its work with the stack to itself,
 * then deliver what it left on the loopback backlog (`ip_loop_drain_from`),
 * outside the bracket. */
void net_timer_event(struct hrtimer *timer);

/** `net_timer_event` for work that keeps to the rule of `net_enter`. */
void net_timer_event_beside(struct hrtimer *timer);

/** The value of a timer that is not started and runs `run` in a `net_lock`
 * bracket: a `struct svc_timer` (../svctimer.h) whose lock is that bracket, so
 * that its starts, but `svc_timer_at` and the others of any context, are made
 * inside one, or in `net_enter`'s under the lock of what the timer serves.
 */
#define NET_TIMER_INIT(run) {HRTIMER_INIT(net_timer_event), (run), 0, 0, 0}

/** `NET_TIMER_INIT` for work done in a `net_enter` bracket. */
#define NET_TIMER_BESIDE_INIT(run) {HRTIMER_INIT(net_timer_event_beside), (run), 0, 0, 0}

#endif /* _NET_H_ */
