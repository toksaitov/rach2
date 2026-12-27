#ifndef _IP_H_
#define _IP_H_

#include "../../lib/kint.h"

/*
 * ip: the IPv4 layer, which every ICMP, UDP and TCP message travels in. A
 * received datagram is checked, reassembled when it came in fragments
 * (ipfrag.c), and given to its protocol, or, when it is for another host
 * and its card forwards, sent on toward that host (`ip_forward`, ip.c). A
 * datagram sent has a 20-byte
 * header with no options, and leaves by its route, by broadcast, or round
 * the loopback backlog when it is addressed to this machine. One within its
 * path MTU carries DF, as Linux's path MTU discovery sends it; a larger
 * one leaves in fragments, unless its socket asked for DF with
 * IP_MTU_DISCOVER. The path MTU is the interface's MTU, lowered for a
 * destination by the fragmentation-needed reports that come back (pmtu.c).
 * Addresses are host-order uint32_t values (10.0.2.15 is
 * 0x0A00020F), converted at the header.
 */

/* Protocol numbers (the IP header's protocol field). */
#define IP_PROTO_ICMP 1
#define IP_PROTO_TCP  6
#define IP_PROTO_UDP  17

/* Fixed IPv4 header size (IHL = 5 words). */
#define IP_HDR_SIZE 20

/* The largest payload a datagram's 16-bit total length leaves room for
 * after the header. */
#define IP_PAYLOAD_MAX (65535 - IP_HDR_SIZE)

/* The flags and offset field: DF, MF, and the offset in 8-byte units. */
#define IP_DF          0x4000u
#define IP_MF          0x2000u
#define IP_FRAG_OFFSET 0x1FFFu

/* IP_MTU_DISCOVER's values, Linux's: never set DF; set it on a datagram
 * within the path MTU and fragment a larger one, the default; refuse a
 * larger one with EMSGSIZE (DO and PROBE); and, for INTERFACE and OMIT,
 * fragment by the interface's MTU, whatever the path's, with DF never
 * set. */
#define IP_PMTUDISC_DONT      0
#define IP_PMTUDISC_WANT      1
#define IP_PMTUDISC_DO        2
#define IP_PMTUDISC_PROBE     3
#define IP_PMTUDISC_INTERFACE 4
#define IP_PMTUDISC_OMIT      5

/* The least path MTU a report may set, Linux's `ip_rt_min_pmtu`: 512
 * bytes of payload behind the IPv4 and TCP headers. A smaller one counts as
 * this. */
#define IP_PMTU_MIN 552

/* The loopback network, 127/8, and the address a datagram to it leaves
 * from. Its datagrams never reach a card: they go round the loopback backlog,
 * and one that arrives from the wire is dropped. */
#define IP_IS_LOOPBACK(ip) (((ip) & 0xFF000000u) == 0x7F000000u)
#define IP_LOOPBACK_ADDR   0x7F000001u

/* The groups, 224/4. One in 224.0.0.0/24 never passes a router. */
#define IP_IS_MULTICAST(ip)       (((ip) & 0xF0000000u) == 0xE0000000u)
#define IP_IS_LOCAL_MULTICAST(ip) (((ip) & 0xFFFFFF00u) == 0xE0000000u)

/** Whether `ip` is an address of this machine: an interface's, or one of
 * 127/8. */
int ip_is_local(uint32_t ip);

/** The address a datagram to `dst` leaves from: 127.0.0.1 for 127/8, else
 * the address of the interface the route to `dst` leaves by on the next
 * hop's subnet, or that interface's first (`netdev_source`), or the first
 * interface's address (`net_ip_addr`) when no route reaches `dst`. */
uint32_t ip_source(uint32_t dst);

/** Choose `*src` by the transmit route to `dst` that a datagram from `from`,
 * 0 for none, takes, as `ip_tx_opts` routes it: by the card of index
 * `ifindex`, or any card for 0, and for a group by the card that holds a
 * `from` of this machine's when `ifindex` is 0. `*src` is `from` when that
 * is this machine's, else the route's source. Return 0, -ENETUNREACH for
 * no route, or -EINVAL for a `from` in 127/8 on a route by a card. */
int ip_source_on(uint32_t from, uint32_t dst, int ifindex, uint32_t *src);

/**
 * Check the IPv4 datagram of `len` bytes at `data` and give it to its
 * protocol. `from_loopback` is nonzero only for a datagram from the loopback
 * ring.
 *
 * A datagram with a bad version, header length, total length or header
 * checksum is dropped. One addressed to neither an address of an interface
 * nor a broadcast is forwarded when it came from a card that forwards, as
 * ip.c's `ip_forward` says, and dropped otherwise; an interface with no
 * address holds none, so 0.0.0.0 is nobody's. Options are skipped. A
 * datagram from the wire is also dropped when it is addressed to 127/8, as
 * Linux drops it, or its source is an address of this machine or in 127/8.
 * A broadcast is given to UDP alone. A fragment goes to `ip_frag_input`,
 * which gives the datagram it completes to `ip_deliver`, as an accepted
 * whole datagram is given.
 *
 * Each datagram counts in `net_mib` as received, and a dropped one by its
 * reason; a multicast datagram, for a group no socket here can join, counts
 * only as received, as Linux counts one for a group it has not joined.
 * Called with interrupts off, from `ethernet_rx` and the loopback drain.
 */
void ip_rx(const uint8_t *data, uint16_t len, int from_loopback);

/**
 * Give the accepted, whole datagram of `total_len` bytes at `data` to its
 * protocol: offered whole to the raw sockets of its protocol (`raw_rx`),
 * and its payload given to `icmp_rx`, `udp_rx` or `tcp_rx`; a unicast UDP
 * datagram for a port no socket has, one not sent to a broadcast as
 * `to_broadcast` says, is answered with a port unreachable
 * (`icmp_unreachable`). Called with interrupts off, from `ip_rx` and
 * `ip_frag_input`.
 */
void ip_deliver(const uint8_t *data, uint16_t total_len, int to_broadcast);

/*
 * Reassembly (ipfrag.c), as RFC 791 has it and Linux keeps it. A fragment
 * is kept in its datagram's queue, keyed by its source, destination,
 * protocol and identification, until every byte of the datagram has come,
 * when the datagram, its header the first fragment's with the total length
 * set and the fragment fields cleared, goes to `ip_deliver`. A datagram is
 * given up when two fragments overlap, as Linux gives one up, when its
 * fragments disagree about its end or it would pass 65535 bytes, past
 * IP_FRAG_PIECES fragments, and IP_FRAG_TIMEOUT_SECONDS after its first
 * fragment came; an exact duplicate is dropped alone. At most IP_FRAG_QUEUES
 * datagrams are reassembled at once, in at most IP_FRAG_MEM_MAX bytes of
 * the heap, Linux's `ipfrag_high_thresh`; a new one takes the place of the
 * one that would time out first. Each fragment counts in ReasmReqds, each
 * datagram made in ReasmOKs, and each given up in ReasmFails.
 */
#define IP_FRAG_QUEUES          16
#define IP_FRAG_PIECES          192
#define IP_FRAG_MEM_MAX         (4u * 1024u * 1024u)
#define IP_FRAG_TIMEOUT_SECONDS 30u

/**
 * Take the fragment of `len` bytes at `data`, whose header of `hdr_len`
 * bytes ip_rx has checked, sent to a broadcast when `to_broadcast` is set.
 * A fragment other than the last whose data is not a multiple of 8 bytes,
 * or one that reaches past 65535 bytes, is dropped as a header error.
 * Called with interrupts off, from `ip_rx`.
 */
void ip_frag_input(const uint8_t *data, uint16_t len, uint16_t hdr_len, int to_broadcast);

/* The hop limit a datagram leaves with unless the sender asked for another.
 * A socket may set its own with IP_TTL, which is what traceroute is. */
#define IP_TTL_DEFAULT 64

/** `ip_tx_from` from the source `ip_source` chooses. */
int ip_tx(uint32_t dst_ip, uint8_t proto, const uint8_t *payload, uint16_t plen, uint8_t ttl);

/** `ip_tx_opts` under IP_PMTUDISC_WANT, Linux's default. */
int ip_tx_from(uint32_t src, uint32_t dst_ip, uint8_t proto, const uint8_t *payload, uint16_t plen,
               uint8_t ttl);

/**
 * Send the `plen` bytes at `payload` as a datagram of protocol `proto` from
 * `src` to `dst_ip`, with the hop limit `ttl`, under `pmtudisc`, an
 * IP_PMTUDISC_* value, by the card of index `ifindex`, that of the
 * sender's SO_BINDTODEVICE, or by any card for 0. `src` is one of this
 * machine's addresses, which a connection or a bound socket keeps; 0, or an
 * address that is not this machine's (`ip_is_local`), takes the one
 * `ip_source_on` chooses.
 *
 * A datagram to 127/8 or to an address an interface holds goes onto the
 * loopback backlog, whose MTU is `lo`'s, 65536 bytes, so that it never needs
 * fragments; `ip_loop_drain_from` delivers it later. A broadcast, to
 * 255.255.255.255 or a subnet's broadcast address, goes to the all-ones
 * station address by the card on that subnet, or the first card for
 * 255.255.255.255, or by `ifindex` when it is not 0. A datagram to a group,
 * in 224/4, goes with no ARP and no gateway to the group's station address,
 * 01:00:5e and the group's low 23 bits, by the card `ifindex` names, else
 * the card that holds `src`, else the route's; with no `src` it leaves from
 * the named card's address, or the route's source. `lo`, named or holding a
 * `src` in 127/8, takes one onto the loopback backlog, from 127.0.0.1 with
 * no `src`, where no member takes it; a `src` in 127/8 leaves by no card.
 * One whose TTL is 0, as
 * the hooks leave it, leaves by no card, whole or in fragments, since RFC
 * 1112 keeps it on this machine, where no IPv4 group is joined for it to
 * come back to; it is reported sent, as Linux's ip_mc_output reports it.
 * Any other datagram
 * leaves by the route `netdev_route_on` chooses for `ifindex`, to the next
 * hop's station address from ARP; on a miss the datagram waits for the
 * reply in one of IP_HOLD_SLOTS slots while up to three ARP requests go out
 * a second apart, and when none is answered it is dropped and its source
 * hears host unreachable (`ip_hold_step`). A datagram past
 * the path MTU (`ip_path_mtu`), or the interface's under
 * IP_PMTUDISC_INTERFACE and OMIT, leaves in fragments, each a multiple of 8
 * bytes of the payload but the last, all with one identification and none
 * with DF, counted in FragOKs and FragCreates. Every datagram, to a card or
 * to this machine, meets the packet hooks of LOCAL_OUT and POST_ROUTING
 * (net_hook.h) whole, before it is cut into fragments or put on the
 * loopback backlog, and one whose destination LOCAL_OUT changed is routed
 * again.
 *
 * Returns 0 when the datagram left, went onto the loopback backlog, waits
 * for ARP, was a group's of TTL 0, or a packet hook took it: a datagram
 * send promises no delivery.
 * Returns -EPERM when a packet hook dropped it, as Linux's ip_local_out
 * does, or when the policy of the sending socket's cgroup (`ip_group`)
 * refused it, as its ip_finish_output does. Returns a negative errno
 * for what the caller must hear about: -EMSGSIZE for a payload past
 * IP_PAYLOAD_MAX, or past the MTU under IP_PMTUDISC_DO or PROBE, counted
 * in FragFails; -ENETUNREACH for a destination with no route, -ENOBUFS when the
 * driver did not take a frame, or when no memory holds a datagram for the
 * loopback backlog or for the ARP reply, which the mark of the caller's system
 * call keeps unless a fragment has left (`call_refused_note`); -EOPNOTSUPP for
 * a broadcast of
 * anything but UDP; and -EINVAL for a datagram from 127/8 to an address
 * that is not this machine's, which no card may carry. A datagram is sent in
 * the network namespace `ip_ns`, by its interfaces, routes and rules; in a
 * namespace other than the first, 127/8 is reached only while the
 * namespace's `lo` is up with its address, and is -ENETUNREACH otherwise.
 *
 * A datagram is built in a buffer of this file's, so the caller has
 * interrupts off (a bracket of net.h in a system call).
 */
int ip_tx_opts(uint32_t src, uint32_t dst_ip, uint8_t proto, const uint8_t *payload, uint16_t plen,
               uint8_t ttl, int pmtudisc, int ifindex);

/* The interface a held datagram leaves by. */
struct netdev;

/**
 * The largest datagram, header included, that may leave by `out` for `dst`
 * without being fragmented: `out`'s MTU, or less when a
 * fragmentation-needed report has lowered the path's estimate for `dst` in
 * the network namespace `ip_ns` within the last ten minutes
 * (`ip_pmtu_lower`); NETDEV_LOOPBACK_MTU for a NULL `out`, the loopback
 * backlog. Called with interrupts off.
 */
uint32_t ip_path_mtu(const struct netdev *out, uint32_t dst);

/**
 * Take the MTU `mtu` a fragmentation-needed report gave for the path to
 * `dst` in the network namespace `ip_ns` (RFC 1191). An MTU below
 * IP_PMTU_MIN counts as IP_PMTU_MIN, and the path's estimate only falls,
 * never rises, until it ages out ten minutes after it last fell. The table
 * holds 16 destinations, and a new one takes the place of the one nearest
 * its end. Called with interrupts off.
 */
void ip_pmtu_lower(uint32_t dst, uint32_t mtu);

/**
 * Send the datagrams held for the next hop `hop` on `nd`, whose station
 * address `mac` ARP has just learned, and free their slots, which ends the
 * hop's search. One past `nd`'s MTU as it
 * is now leaves in fragments of it, or, when its sender forbade fragments
 * (IP_PMTUDISC_DO or PROBE) or it is forwarded with DF, is dropped, counted
 * in FragFails, and its source hears fragmentation needed with that MTU.
 * Called with interrupts off, when ARP stores a mapping.
 */
void ip_hold_resolved(struct netdev *nd, uint32_t hop, const uint8_t *mac);

/** Drop the held datagrams that leave by `nd`, or all of them for NULL,
 * when an address changes and their source with it. Called with interrupts
 * off, from `arp_flush` and `arp_forget_dev`. */
void ip_hold_forget(struct netdev *nd);

struct cgroup;
struct netns;

/* The blocks of the heap that a delivery may give to whoever keeps its packet
 * (core/rxblock.h): `in`, which holds the packet, and `spare`, which the packet
 * has been copied out of, or a list of blocks of one size, each of which begins
 * with the address of the next. One of the two at most is there. */
struct rx_blocks {
    struct rx_block {
        uint8_t *mem;  /* NULL for none */
        uint32_t size; /* its bytes, the packet's and those before them */
    } in, spare;
};

/*
 * What one processor's send or delivery works in, kept for each processor
 * so that sends on two processors need not share it once the stack's lock
 * is narrowed (net.h).
 *
 * `ns` is the network namespace the datagram being sent or delivered is in:
 * NULL for the first, whose interfaces are the machine's, else another,
 * whose one interface is its own `lo` (proc/ns.h). A sender of a
 * namespace's socket or connection sets it around its call to
 * `ip_tx_from`, and `ip_loop_drain_from` around each delivery of a datagram
 * one sent, so that the demultiplexers of TCP and UDP match only that
 * namespace's sockets.
 *
 * `mark` is the sending socket's mark, Linux's SO_MARK, which the route
 * lookups of IPv4 and IPv6 read (`netdev_route_lookup`, `route6_lookup`)
 * and a packet hook sees (net_hook.h); 0 for a socket with none and for a
 * datagram the stack makes itself. The sender sets it beside `ns`, and the
 * loopback backlog keeps it with each datagram it holds.
 *
 * `tos` is the type of service of the IPv4 datagrams the sender builds,
 * Linux's IP_TOS, which `ip_header` writes; 0 for a socket with none and
 * for a datagram the stack makes itself.
 *
 * `group` is the cgroup of the sending socket, whose policy judges the
 * datagram (`net_group_refuses_tx`, net_hook.h), NULL for a datagram the stack
 * makes itself. The sender sets it before its call, which takes it and
 * leaves NULL, so that what the stack sends of its own on the way, a
 * neighbour's solicitation, is not judged as the socket's.
 *
 * `rx_mark` is the mark of the datagram `ip_rx` or `ip6_rx` is receiving: the
 * one the loopback backlog kept, or 0 from a card, as the hooks of PRE_ROUTING
 * leave it, which the hooks of LOCAL_IN see, and then as those leave it,
 * which a socket's filter reads (SKF_AD_MARK).
 *
 * `rx_ifindex` is the index of the card whose frame `ethernet_rx` is passing
 * to IPv4 or IPv6, 0 for a datagram off the loopback backlog and outside a
 * receive: a TCP connection bound to a card takes segments that came by it
 * alone. `rx_to_host` says whether that frame was sent to the card's own
 * station address, or came by an interface of IP datagrams (`l3`), Linux's
 * PACKET_HOST: only such a datagram is forwarded. `rx_link` is, while
 * `ip6_loop_rx` delivers a datagram about a card's link (IP6_TXF_LINK), the
 * card's index, in whose scope an ICMPv6 error takes the link-local peer it
 * quotes; 0 otherwise. `rx` has the block of the heap that holds the packet
 * being received.
 *
 * Each is set only with interrupts off, and back to what it was before
 * interrupts are on again.
 *
 * `id` numbers the datagrams with DF this processor sends (`ip_next_id`).
 */
struct ip_tx_context {
    const struct netns *ns;
    struct cgroup *group;
    uint32_t mark;
    uint32_t rx_mark;
    int rx_ifindex;
    int rx_to_host;
    int rx_link;
    uint16_t id;
    uint8_t tos;
    struct rx_blocks rx;
};

/** The running processor's context. Called with interrupts off. */
struct ip_tx_context *ip_tx_here(void);

/* The running processor's namespace, mark, type of service and socket's
 * cgroup, and what it is receiving, as `ip_tx_context` says; each is an lvalue
 * that a sender or a receiver sets and puts back. */
#define ip_ns         (ip_tx_here()->ns)
#define ip_mark       (ip_tx_here()->mark)
#define ip_tos        (ip_tx_here()->tos)
#define ip_group      (ip_tx_here()->group)
#define ip_rx_mark    (ip_tx_here()->rx_mark)
#define ip_rx_ifindex (ip_tx_here()->rx_ifindex)
#define ip_rx_to_host (ip_tx_here()->rx_to_host)
#define ip6_rx_link   (ip_tx_here()->rx_link)

/** Drop the datagrams of the network namespace `ns`, which has ended, on every
 * processor's loopback backlog, so that none reaches a namespace made at its
 * address later. Called in a `net_lock` bracket. */
void ip_loop_ns_gone(const struct netns *ns);

/** Free the unfinished datagrams of the network namespace `ns`, which has
 * ended, so that no timeout answers through it and no namespace made at its
 * address later completes one. Called with interrupts off. */
void ip_frag_ns_gone(const struct netns *ns);

/** Forget the path MTUs of the network namespace `ns`, which has ended.
 * Called with interrupts off. */
void ip_pmtu_ns_gone(const struct netns *ns);

/**
 * Put the datagram of `total_len` bytes at `dgram`, IPv4 or IPv6, on this
 * processor's loopback backlog, or on that where the current thread's earlier
 * ones still wait, counted as `lo`'s traffic, as Linux counts it, and
 * marked with `ip_ns`, the namespace it is delivered in. Returns 0 when it
 * is queued and also when more than `netdev_max_backlog` datagrams wait on
 * the input queue, those no drain has taken yet, which drops it, counts the
 * drop on this processor and as `lo`'s receive drop and logs the first, as
 * Linux's loopback_xmit ignores the drop of enqueue_to_backlog; -EMSGSIZE
 * past `lo`'s MTU, NETDEV_LOOPBACK_MTU; or -ENOBUFS, noted by
 * `call_refused_note`, when no memory holds the datagram. Called with
 * interrupts off.
 */
int ip_loop_put(const uint8_t *dgram, uint32_t total_len);

/** `ip_loop_put` of an IPv6 datagram that the drain gives `ip6_loop_rx` as
 * received by the card of index `ifindex`, or as `lo`'s for 0. */
int ip_loop_put_on(const uint8_t *dgram, uint32_t total_len, int ifindex);

/** `ip_loop_put_on` of the datagram whose first `hlen` bytes, its headers,
 * are at `hdr` and the rest, `plen` bytes, at `payload`, so that a sender
 * need not gather a datagram past its own buffer first. Marks the current
 * thread's work (WORK_LOOP), so that its return to user mode delivers the
 * backlog. */
int ip_loop_put_parts(const uint8_t *hdr, uint32_t hlen, const uint8_t *payload, uint32_t plen,
                      int ifindex);

/**
 * Put the Ethernet frame of `len` bytes at `frame`, at most a header and
 * ETH_MTU, on the loopback backlog for `ethernet_rx` to take on `to`, as
 * Linux's veth_xmit hands a frame to its peer through netif_rx: a send
 * never runs the receive of the frame inside itself. A frame that is itself
 * being received, which a bridge passes on, goes in the block it lies in, and
 * one that a router passes on in the block it came in (core/rxblock.h), so
 * that neither needs memory. Returns 0, or -ENOBUFS when no memory holds it,
 * noted by `call_refused_note`, or when more than `netdev_max_backlog` wait on
 * the input queue, which counts as a receive drop of `to`. Called with
 * interrupts off.
 */
int ip_loop_put_frame(struct netdev *to, const uint8_t *frame, uint32_t len);

/** Drop the frames for `nd`, which is leaving its namespace or the stack, on
 * every processor's loopback backlog. Called in a `net_lock` bracket. */
void ip_loop_dev_gone(const struct netdev *nd);

/** Make the processors' backlogs, at boot, from `init_network`. */
void ip_loop_init(void);

/* Who drains the loopback: a timer, the queue's own or, after its work, one of
 * the network's (`net_timer_event`), as Linux's softirq receives what its
 * timers sent; the idle wait; or the return to user mode of a thread that put a
 * datagram on it, or a thread's end. `ip_loop_delivered` counts the datagrams
 * each delivered. */
#define IP_LOOP_FROM_TIMER 0
#define IP_LOOP_FROM_IDLE  1
#define IP_LOOP_FROM_CALL  2

/**
 * Deliver the datagrams on a loopback backlog through `ip_rx`, or `ip6_rx`
 * for an IPv6 datagram, in the order sent, counting them under `from`, an
 * `IP_LOOP_FROM_*` value, and on this processor: the backlog on which the
 * current thread's datagrams wait, and with none there this processor's. As
 * Linux's net_rx_action,
 * it delivers in turns of up to 64 and ends after the turn that spends
 * `netdev_budget` datagrams or ends `netdev_budget_usecs` after it began,
 * counting that end as a squeeze, and leaves the rest to the current
 * thread's return to user mode (WORK_LOOP), the idle wait or the backlog's
 * own timer, which runs at the first tick after a datagram was put on it.
 *
 * Called with interrupts off and outside every bracket (net.h), since it
 * delivers in brackets of its own. The callers are a timer's function, the idle
 * wait, the return to user mode of a thread that put a datagram on the backlog
 * (`syscall_loop_drain`) and a thread's end, once its descriptors are closed.
 * Returns 1 once it has drained, or 0 when the backlog is empty or another
 * processor drains it, which then delivers what is there or leaves it as above.
 * A thread's return and its end wait for that processor, spinning, until it has
 * delivered what was on the backlog when they came, and drain themselves what
 * it leaves.
 */
int ip_loop_drain_from(int from);

/** The datagrams the drains of `from` have delivered since boot; 0 for a
 * value that is no `IP_LOOP_FROM_*`. */
uint32_t ip_loop_delivered(int from);

/** The datagrams the backlogs' timers have found, since boot, with every
 * processor online halted in an idle wait. */
uint32_t ip_loop_left_idle(void);

/** Datagrams dropped on a full loopback backlog since boot, on every
 * processor. */
uint32_t ip_loop_dropped(void);

/** The most datagrams one processor's loopback backlog has held at once. */
uint32_t ip_loop_peak(void);

/** The most datagrams a loopback backlog's input queue holds before it
 * drops one, less one: Linux's net.core.netdev_max_backlog, 1000 unless
 * written through /proc/sys/net/core/netdev_max_backlog. A negative value
 * drops nothing, since Linux compares it as unsigned. */
extern int netdev_max_backlog;

/** The datagrams a drain of the loopback backlog delivers before it ends,
 * which its last turn of 64 may pass: Linux's net.core.netdev_budget, 300
 * unless written through /proc/sys/net/core/netdev_budget. A value of 0 or
 * less ends a drain after its first turn. */
extern int netdev_budget;

/** The microseconds after which a drain of the loopback backlog ends at the
 * end of its turn: Linux's net.core.netdev_budget_usecs, two ticks, 8000,
 * unless written through /proc/sys/net/core/netdev_budget_usecs, which
 * takes two ticks or more, as Linux 6.12.115's does. */
extern int netdev_budget_usecs;

/* A processor's loopback backlog in Linux's /proc/net/softnet_stat: what the
 * processor counted, and what its backlog holds now. */
struct ip_softnet {
    uint32_t processed; /* datagrams its drains delivered */
    uint32_t dropped;   /* datagrams it put on a full backlog */
    uint32_t squeezed;  /* drains it ended on their budget of datagrams or time */
    uint32_t input;     /* datagrams on its input queue, which no drain has taken yet */
    uint32_t process;   /* those a drain has taken and not yet delivered */
};

/** Copy processor `cpu`'s counts, below NR_CPUS, into `*out`. */
void ip_loop_softnet(int cpu, struct ip_softnet *out);

/**
 * The Internet checksum of the `len` bytes at `buf`: the one's complement of
 * the one's complement sum of its 16-bit big-endian words, an odd last byte
 * padded with a zero. A header whose checksum field is right sums to zero,
 * so a receiver checks one by asking for zero.
 */
uint16_t ip_checksum(const uint8_t *buf, uint16_t len);

#endif /* _IP_H_ */
