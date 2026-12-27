/*
 * packet_hosttest.c: the receive parsers against frames no peer would send.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c rach2/sys/arch/x86/pit.c
 * host-deps: tests/host/compat/svctimer_host.c
 * host-deps: tests/host/compat/kirq_none.c tests/host/compat/spinlock_host.c
 * host-deps: rach2/sys/network/net_hook.c rach2/sys/network/socket/address.c
 * host-deps: rach2/sys/network/ip6/addr6.c tests/host/compat/tcpjoin_none.c
 * host-deps: rach2/sys/network/socket/address_route.c
 * host-deps: tests/host/compat/hrtimer_host.c
 * host-deps: tests/host/compat/net_beside_none.c
 * host-deps: tests/host/compat/atomic_host.c
 * host-cflags: -DRACH2_HOST_CPU
 *
 * A machine on a real network is handed whatever arrives, and what arrives is
 * not always well formed: a header cut short by a bad cable, a length field
 * that claims more than the frame holds, an options field that runs past the
 * end. The kernel's answer to all of those is to drop the frame,
 * and the way to be sure it does is to hand it one and see that it neither
 * reads past the buffer nor passes the frame on.
 *
 * That cannot be provoked from inside a guest: QEMU's network will not send a
 * malformed frame, and a probe cannot make one arrive. So `ethernet.c` and
 * `ip.c` are compiled natively with the layers under them replaced by
 * recorders, the frames are built here, and the whole thing runs under
 * AddressSanitizer, which is what turns a read past the end of a frame from a
 * value nobody notices into a failure.
 *
 * Every frame is placed at the end of its own allocation, so a read one byte
 * past the length is a read past the allocation and the sanitizer says so.
 * That is the point of the test: the checks below say what was delivered, and
 * the sanitizer says what was touched.
 *
 * The send rows run `ip_tx` against the same recorders: the MTU on every
 * path, with the fragments of a datagram past it, datagrams held on an ARP
 * miss while the card's MTU falls, or until the search for the next hop is
 * answered or fails, a driver's refusal, the heap's and what it has the
 * sending call do, the
 * loopback backlog filled past its limit, an echo answered through it at a
 * limit of 0, its drain ended by its budgets of datagrams and of time
 * on pit.c's stopwatch, over a reference counter of the PM timer's rate
 * and width that the deliveries move, the sends of a thread that changes
 * its processor between them, and the interface a broadcast
 * leaves by on a machine with two cards, the source a connect chooses
 * there, by the card that holds a bound source for a group and with the
 * route's error first for one in 127/8, a datagram to a group by `lo`,
 * which goes onto the backlog, and one to a group with TTL 0, which reaches
 * no driver, with a packet hook and without. `ipfrag.c` is
 * compiled in too, and the receive rows reassemble a datagram from its
 * fragments.
 *
 * The last rows refuse the heap's blocks while a packet is delivered, which is
 * how a datagram was lost after its send had returned: a frame that a bridge
 * passes on, a datagram that its socket keeps, one that is forwarded and waits
 * for ARP, and fragments each go on in the block they came in, and a datagram
 * that is whole when no memory holds it is delivered at a later tick.
 */

extern int printf(const char *fmt, ...);
extern int dprintf(int fd, const char *fmt, ...);
extern void *malloc(unsigned long n);
extern void free(void *p);
extern void *memcpy(void *d, const void *s, unsigned long n);
extern int memcmp(const void *a, const void *b, unsigned long n);

#include "../../rach2/sys/network/ethernet/ethernet.h"
#include "../../rach2/sys/network/driver/netdev.h"
#include "../../rach2/sys/network/ip/ip.h"
#include "../../rach2/sys/network/net.h"
#include "../../rach2/sys/proc/percpu.h"
#include "../../rach2/sys/proc/refusal.h"
#include "../../rach2/sys/lib/kirq.h"
#include "../../rach2/sys/arch/arch.h"
#include "../../rach2/sys/timer.h"
#include "../../rach2/sys/arch/x86/pit.h"
#include "../../rach2/sys/arch/x86/refclock.h"
#include "../../rach2/sys/arch/x86/kvmclock.h"
#include "../../rach2/sys/arch/x86/tsc.h"
#include "../../rach2/sys/arch/x86/kcpu.h"
#include "../../rach2/sys/cmdline.h"
#include "../../rach2/sys/vdso.h"
#include "../../rach2/sys/network/core/rxblock.h"
#include "compat/svctimer_host.h"
#include "compat/hrtimer_host.h"

/* ---- what the layers under the parsers record ---- */

/* The frames or datagrams each layer above was given. */
static unsigned to_arp, to_icmp, to_udp, to_tcp, to_raw, to_packet, to_ip6;

/* The frame `test_pass` is delivering, and how many of its frames each place
 * has seen as they were on the wire: the packet sockets, a hook at PRE_ROUTING
 * and one at LOCAL_IN, TCP, and a bridge. */
enum pass_place { PASS_PACKET, PASS_PRE, PASS_IN, PASS_TCP, PASS_BRIDGE, PASS_PLACES };
static const uint8_t *pass_frame;
static unsigned pass_len, pass_seen[PASS_PLACES];

/** Count at `place` the `len` bytes at `data` when they are those of the frame
 * under way from `off` on. */
static void pass_saw(enum pass_place place, const uint8_t *data, unsigned len, unsigned off)
{
    pass_seen[place] +=
        pass_frame && len + off == pass_len && memcmp(data, pass_frame + off, len) == 0;
}

uint8_t net_mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
uint32_t net_ip_addr = 0x0A00020Fu; /* 10.0.2.15 */
uint32_t net_ip_mask = 0xFFFFFF00u;

/** Save the model interrupt state before a route scan. */
uint32_t net_lock(void)
{
    return kirq_save();
}

/** Restore the model interrupt state when a route scan ends. */
void net_unlock(uint32_t flags)
{
    kirq_restore(flags);
}

/** Count an ARP packet received. */
void arp_rx(struct netdev *nd, const uint8_t *data, uint16_t len)
{
    (void)nd;
    (void)data;
    (void)len;
    to_arp++;
}

/** Count a frame offered to the packet sockets. */
void packet_rx(struct netdev *nd, uint16_t etype, const uint8_t *data, uint16_t len)
{
    (void)nd;
    (void)etype;
    pass_saw(PASS_PACKET, data, len, 0);
    to_packet++;
}

/** Count an IPv6 datagram received. */
void ip6_rx(struct netdev *nd, const uint8_t *data, uint16_t len)
{
    (void)nd;
    (void)data;
    (void)len;
    to_ip6++;
}

/** Count an IPv6 datagram the loopback backlog delivers. */
void ip6_loop_rx(int ifindex, const uint8_t *data, uint32_t len)
{
    (void)ifindex;
    ip6_rx(0, data, (uint16_t)len);
}

/* While `echo_back` is set, an echo request received is answered through
 * `ip_tx`, as icmp.c answers one, and each echo reply received is counted. */
static int echo_back;
static unsigned echo_replies;

int ip_tx(uint32_t dst_ip, uint8_t proto, const uint8_t *payload, uint16_t plen, uint8_t ttl);

/** Count an ICMP message received, and answer an echo request while
 * `echo_back` is set. */
void icmp_rx(uint32_t src, uint32_t dst, uint8_t ttl, const uint8_t *data, uint16_t len)
{
    uint8_t reply[64];
    unsigned i;

    (void)ttl;
    (void)dst;
    to_icmp++;
    if (echo_back && len >= 8 && len <= sizeof(reply) && data[0] == 8) {
        for (i = 0; i < len; i++) {
            reply[i] = data[i];
        }
        reply[0] = 0;
        (void)ip_tx(src, IP_PROTO_ICMP, reply, len, IP_TTL_DEFAULT);
    } else if (echo_back && len >= 8 && data[0] == 0) {
        echo_replies++;
    }
}

/* The destination unreachables asked for; of the last, the code, and the
 * length, the source and the last byte of the datagram it answers. */
static unsigned unreachables;
static uint8_t unreach_code, unreach_last;
static uint16_t unreach_len;
static uint32_t unreach_src;

uint32_t read32be(const uint8_t *p);

/** Record a destination unreachable. The datagram is read to its end, so that
 * one freed too early is a sanitizer report. */
void icmp_unreachable(const uint8_t *dgram, uint16_t len, uint8_t code)
{
    unreachables++;
    unreach_code = code;
    unreach_len = len;
    unreach_src = read32be(dgram + 12);
    unreach_last = dgram[len - 1];
}

/** Send no ICMP time exceeded. */
void icmp_time_exceeded(const uint8_t *dgram, uint16_t len, uint8_t code)
{
    (void)dgram;
    (void)len;
    (void)code;
}

/** Send no ICMP fragmentation needed. */
void icmp_frag_needed(const uint8_t *dgram, uint16_t len, uint32_t mtu)
{
    (void)dgram;
    (void)len;
    (void)mtu;
}

static int forwarding; /* whether the interfaces forward */

/** Whether the model forwards, on every interface alike. */
int netconf4_forwarding(const struct netdev *nd)
{
    (void)nd;
    return forwarding;
}

/* The first two bytes and the length of each UDP payload, in the order they
 * were delivered; the loopback row writes a datagram's number in those
 * bytes. */
#define UDP_SEEN_MAX 256u
static struct {
    uint16_t number, len;
} udp_seen[UDP_SEEN_MAX];

/* ---- the reference counter under pit.c's stopwatch ---- */

/* The reference that keeps the clock, as the ACPI PM timer: 3,579,545 Hz in
 * 24 bits, which wrap every 4.69 s. Each UDP delivery moves it by
 * `udp_cost` counts. Until the loopback time row starts it, the stopwatch
 * reads pit.c's clock under the 8254, which stands still here. */
#define REF_HZ 3579545u
static uint32_t ref_now = 0xFFF000u, udp_cost;

/** Name the test's reference. */
const char *refclock_name(void)
{
    return "pmtimer";
}

/** The reference's count, in its 24 bits. */
uint32_t refclock_read(void)
{
    return ref_now & 0xFFFFFFu;
}

/** The reference's rate. */
uint32_t refclock_hz(void)
{
    return REF_HZ;
}

/** The reference's width. */
uint32_t refclock_mask(void)
{
    return 0xFFFFFFu;
}

/** `a * b / c`, rounded down. */
uint32_t refclock_scale(uint32_t a, uint32_t b, uint32_t c)
{
    return (uint32_t)((uint64_t)a * b / c);
}

/** No row waits on the reference. */
uint32_t refclock_wait_us(uint32_t usec)
{
    (void)usec;
    __builtin_trap();
}

/* What else pit.c reaches: the 8254, whose latch reads a count of 0 and
 * whose tick is never pending, and no TSC, KVM clock, vDSO or command line,
 * so that only the test's reference starts (`timer_tick_clock`). */
uint32_t (*udelay_wait)(uint32_t usec);

/** Write nothing to the 8254. */
void outb(uint16_t port, uint8_t value)
{
    (void)port;
    (void)value;
}

/** Latch the 8254's status and count, all 0. */
int pit_latch(uint8_t command, uint8_t *bytes, int n)
{
    (void)command;
    while (n-- > 0) {
        bytes[n] = 0;
    }
    return 1;
}

/** No row waits on the 8254. */
uint32_t pit_wait_counts(uint32_t counts)
{
    (void)counts;
    __builtin_trap();
}

/** No row waits on the 8254. */
uint32_t pit_wait_us(uint32_t usec)
{
    (void)usec;
    __builtin_trap();
}

/** The tick is never pending. */
int pic_irq_pending(uint8_t irq)
{
    (void)irq;
    return 0;
}

/** Nothing to wait for. */
void arch_relax(void)
{}

/** A TSC that reads 0. */
void host_tsc_read(uint32_t *lo, uint32_t *hi)
{
    *lo = 0;
    *hi = 0;
}

/** No TSC agrees across processors. */
int tsc_synced(int *cpu, uint64_t *behind)
{
    *cpu = 0;
    *behind = 0;
    return 0;
}

/** A processor with no leaf of note. */
void kcpu_id(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    (void)leaf;
    *a = *b = *c = *d = 0;
}

/** An empty command line. */
int kcmdline_has(const char *flag)
{
    (void)flag;
    return 0;
}

/** No KVM clock. */
uint32_t kvmclock_counts_per_tick(void)
{
    return 0;
}

/** No KVM clock. */
int kvmclock_kept(void)
{
    return 0;
}

/** No KVM clock. */
int kvmclock_sample(struct kvmclock_sample *s)
{
    (void)s;
    return KVMCLOCK_NONE;
}

/** No KVM clock. */
int kvmclock_now(uint64_t *tsc, uint64_t *ns)
{
    (void)tsc;
    (void)ns;
    return 0;
}

/** No vDSO clock. */
uint32_t vclock_mode(void)
{
    return 0;
}

/** The tick's sequence count, which no other processor moves. */
uint32_t tick_read_begin(void)
{
    return 0;
}

/** Nothing moved the tick meanwhile. */
int tick_read_retry(uint32_t seq)
{
    (void)seq;
    return 0;
}

/** `n / d`, with the remainder in `*rem`. */
uint64_t tick_div64(uint64_t n, uint64_t d, uint64_t *rem)
{
    if (rem) {
        *rem = n % d;
    }
    return n / d;
}

static int udp_refused; /* `udp_rx` finds no memory for the datagram while set */

/* While `udp_keeps` is set, `udp_rx` keeps the datagram as a socket's queue
 * does: the block it lies in, or NULL when it lies in none, and its header. */
static int udp_keeps;
static void *udp_kept;
static const uint8_t *udp_kept_ip;
static int udp_ifindex; /* the interface of the last datagram (`ip_rx_ifindex`) */

/** Record and count a UDP datagram received; return 0. */
int udp_rx(const uint8_t *iph, const uint8_t *data, uint16_t len)
{
    udp_ifindex = ip_rx_ifindex;
    if (udp_keeps) {
        udp_kept = rx_block_size(iph) ? rx_block_take() : 0;
        udp_kept_ip = iph;
    }
    if (udp_refused) {
        current_proc->call_refused = CALL_REFUSED;
        current_proc->heap_refused = 1;
    }
    if (to_udp < UDP_SEEN_MAX) {
        udp_seen[to_udp].number = len >= 2 ? (uint16_t)((data[0] << 8) | data[1]) : 0;
        udp_seen[to_udp].len = len;
    }
    to_udp++;
    ref_now += udp_cost;
    return 0;
}

/** Count a TCP segment received. */
void tcp_rx(uint32_t src, uint32_t dst, const uint8_t *data, uint16_t len)
{
    (void)src;
    (void)dst;
    pass_saw(PASS_TCP, data, len, 14 + 20);
    to_tcp++;
}

/** Count a datagram offered to the raw sockets. */
int raw_rx(uint8_t proto, const uint8_t *data, uint16_t len)
{
    (void)proto;
    (void)data;
    (void)len;
    to_raw++;
    return 0;
}

/* ARP as the send rows see it: every address resolves while `arp_known` is
   set, and each lookup and request is counted. `ethernet_tx` is `ethernet.c`'s
   own and is compiled in below. */
static int arp_known;
static unsigned arp_queries, arp_requests;
static uint32_t arp_asked; /* the address the last request asked for */

/** Count a lookup; while `arp_known` is set, give 10:11:12:13:14:15 for any
 * address and return 1, else return 0. */
int arp_lookup(struct netdev *nd, uint32_t ip, uint8_t *mac)
{
    unsigned i;

    (void)nd;
    (void)ip;
    arp_queries++;
    if (!arp_known) {
        return 0;
    }
    for (i = 0; i < 6; i++) {
        mac[i] = (uint8_t)(0x10 + i);
    }
    return 1;
}

struct arp_stats arp_stats;

/** Count an ARP request sent and return 0, NETDEV_TX_OK. */
int arp_request(struct netdev *nd, uint32_t ip)
{
    (void)nd;
    arp_asked = ip;
    arp_requests++;
    return 0;
}

uint32_t net_ip_gateway = 0x0A000202u;

/**
 * Read the big-endian 16-bit field at `p`.
 *
 * This and the three functions after it are the byte-order helpers of
 * net_core.c, which has the stack's bring-up and its whole dependency chain
 * with them; they are written out here rather than bringing that in.
 */
uint16_t read16be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

/** Read the big-endian 32-bit field at `p`. */
uint32_t read32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/** Store `v` at `p` in network byte order. */
void write16be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFF);
}

/** Store `v` at `p` in network byte order. */
void write32be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* The interface the cases run on, with the machine's own address so that a
 * datagram addressed to it is taken, and a second card on another network,
 * present only while `ifaces` is 2; `test_broadcast_iface` fills it in. */
static struct netdev the_iface = {
    .name = "eth0", .index = 1, .ip = 0x0A00020Fu, .mask = 0xFFFFFF00u, .gateway = 0x0A000202u};
static struct netdev second_iface;
static int ifaces = 1;

static int route_available = 1; /* netdev_route_on finds a route while set */
static int route_named_only;    /* it reaches only the card named while set */
static unsigned route_queries;  /* the routes netdev_route_on was asked for */

/** Return the interface a datagram to `dst` leaves by, whatever `ifindex`,
 * with `dst` itself as the next hop in `*via`, or NULL when
 * `route_available` is clear; while `route_named_only` is set, as on a
 * machine with no default route, the card `ifindex` names, NULL for 0. */
struct netdev *netdev_route_on(uint32_t dst, int ifindex, uint32_t *via)
{
    route_queries++;
    *via = dst;
    if (route_named_only) {
        return ifindex ? netdev_by_index(ifindex) : 0;
    }
    return route_available ? &the_iface : 0;
}

/** Describe the route used by the packet model, including its source. */
struct netdev *netdev_route_lookup(uint32_t dst, int ifindex, struct netdev_rt *r)
{
    uint32_t via;
    struct netdev *nd = netdev_route_on(dst, ifindex, &via);
    if (nd) {
        r->gw = 0;
        r->src = nd->ip;
    }
    return nd;
}

/** The model's one table serves every packet mark. */
struct netdev *netdev_route_lookup_mark(uint32_t dst, int ifindex, uint32_t mark,
                                        struct netdev_rt *r)
{
    (void)mark;
    return netdev_route_lookup(dst, ifindex, r);
}

/** The model routes a received datagram as one it sends. */
struct netdev *netdev_route_input(uint32_t dst, uint32_t src, int iif, uint32_t mark,
                                  struct netdev_rt *best)
{
    (void)src;
    (void)iif;
    return netdev_route_lookup_mark(dst, 0, mark, best);
}

/** The model has address-generated broadcasts only. */
struct netdev *netdev_added_local(uint32_t dst, int kind)
{
    (void)dst;
    (void)kind;
    return 0;
}

/** Return `nd`'s one address as the source for any next hop. */
uint32_t netdev_source(const struct netdev *nd, uint32_t hop, int scope)
{
    (void)hop;
    (void)scope;
    return nd->ip;
}

/** Report the interfaces present: `ifaces`. */
int netdev_count(void)
{
    return ifaces;
}

/** Return interface `n`, counted from 0, or NULL past the last. */
struct netdev *netdev_at(int n)
{
    if (n == 0) {
        return &the_iface;
    }
    return n == 1 && ifaces == 2 ? &second_iface : 0;
}

/* The loopback interface, whose counts the backlog keeps for each processor. */
static union netdev_lo_cpu lo_cpus[NR_CPUS];
static struct netdev the_lo = {.name = "lo", .loopback = 1, .lo_cpus = lo_cpus};

/** Report `the_lo` as the loopback interface. */
struct netdev *netdev_loopback(void)
{
    return &the_lo;
}

/** Report whether `ip` is the address of an interface present. */
int netdev_owns(uint32_t ip)
{
    int i;

    for (i = 0; i < ifaces; i++) {
        if (ip != 0 && ip == netdev_at(i)->ip) {
            return 1;
        }
    }
    return 0;
}

/** Report the interface present whose address is `ip`, or NULL. */
struct netdev *netdev_holder(uint32_t ip)
{
    int i;

    for (i = 0; i < ifaces; i++) {
        if (ip != 0 && ip == netdev_at(i)->ip) {
            return netdev_at(i);
        }
    }
    return 0;
}

/** Report the all-ones address and the broadcast address of the subnet of
 * an interface present. */
int netdev_is_broadcast(uint32_t ip)
{
    int i;

    if (ip == 0xFFFFFFFFu) {
        return 1;
    }
    for (i = 0; i < ifaces; i++) {
        const struct netdev *nd = netdev_at(i);

        if (ip && (ip == netdev_addr_local(nd, -1, ADDR4_BROADCAST) ||
                   ip == netdev_addr_local(nd, -1, ADDR4_SUBNET_BROADCAST))) {
            return 1;
        }
    }
    return 0;
}

/** Report the interfaces' broadcast addresses, as `netconf.c` does. */
int netconf_is_broadcast(uint32_t ip)
{
    return netdev_is_broadcast(ip);
}

/** Return the first interface. */
struct netdev *netdev_first(void)
{
    return &the_iface;
}

/* Whether the card says its link is up, as `netdev.c` judges it. */
static int link_down;

/** Report the link up unless `link_down` is set. */
int netdev_running(const struct netdev *nd)
{
    return nd && !link_down;
}

/* What the driver answers a frame with, how many it was handed, the
 * length of the longest, and the length, the card and the first bytes of
 * the last one. */
static int tx_answer;
static unsigned tx_frames;
static unsigned tx_refused_at; /* the frame the driver finds no memory for, or 0 */
static uint16_t tx_len, tx_longest;
static struct netdev *tx_card;
static uint8_t tx_frame[64];

/* The payload of the IPv4 datagram the frames handed to the driver make up,
 * put back together by each fragment's offset: the bytes they carried, the
 * identification of the first and whether every later one had it too, and
 * whether a fragment without MF came. */
static uint8_t tx_whole[65536];
static uint32_t tx_whole_bytes;
static uint16_t tx_whole_id;
static int tx_whole_ids_agree, tx_whole_last;

/* The peer of the card's while it stands for a veth, whose send puts the frame
 * on the backlog, or NULL. */
static struct netdev *tx_peer;

/** Record a frame handed to the driver and answer it with `tx_answer`, or with
 * the backlog's answer for `tx_peer`. */
int netdev_tx(struct netdev *nd, const uint8_t *frame, uint16_t len)
{
    unsigned i;

    if (tx_peer) {
        tx_frames++;
        return ip_loop_put_frame(tx_peer, frame, len) == 0 ? NETDEV_TX_OK : NETDEV_TX_DROPPED;
    }

    if (len >= 14 + 20 && read16be(frame + 12) == 0x0800) {
        const uint8_t *ip = frame + 14;
        uint32_t off = (uint32_t)(read16be(ip + 6) & 0x1fffu) * 8u;
        uint32_t n = (uint32_t)read16be(ip + 2) - 20u;

        if (tx_whole_bytes == 0) {
            tx_whole_id = read16be(ip + 4);
            tx_whole_ids_agree = 1;
        }
        tx_whole_ids_agree &= read16be(ip + 4) == tx_whole_id;
        tx_whole_last |= !(read16be(ip + 6) & IP_MF);
        if (off + n <= sizeof(tx_whole)) {
            memcpy(tx_whole + off, ip + 20, n);
        }
        tx_whole_bytes += n;
    }
    tx_card = nd;
    if (len > tx_longest) {
        tx_longest = len;
    }
    for (i = 0; i < len && i < sizeof(tx_frame); i++) {
        tx_frame[i] = frame[i];
    }
    tx_len = len;
    tx_frames++;
    if (tx_frames == tx_refused_at) {
        current_proc->call_refused = CALL_NO_FRAME;
        (void)call_refused_note(-ENOBUFS); /* as `ip_loop_put_frame` for veth */
        return NETDEV_TX_DROPPED;
    }
    return tx_answer;
}

/* The lines the loopback backlog's drop writes, which its row counts.
 * The two files' other records are not what is under test. */
static unsigned loop_lines;

/** Count a record of subsystem "ip" whose format begins "loopback:", and
 * discard any other. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    static const char prefix[] = "loopback:";
    unsigned i = 0;

    (void)level;
    while (prefix[i] != 0 && format[i] == prefix[i]) {
        i++;
    }
    if (subsystem[0] == 'i' && subsystem[1] == 'p' && subsystem[2] == 0 && prefix[i] == 0) {
        loop_lines++;
    }
}

#include "../../rach2/sys/network/ethernet/ethernet.c"
#include "../../rach2/sys/network/ip/ip.c"

/* The CPU table that `current_proc` reads in the loopback backlog's
 * producer. */
struct percpu cpu_table[NR_CPUS];
unsigned int host_cpu; /* the processor a row runs as */

#include "../../rach2/sys/network/ip/ipfrag.c"
#include "../../rach2/sys/network/ip/pmtu.c"

/* The IPv6 half of `address_route.c`, which no row reaches: no IPv6
 * address, route or neighbour. */

/** No card holds an IPv6 address. */
struct netdev *netdev_owner6(const uint8_t *addr)
{
    (void)addr;
    return 0;
}

/** Nor any particular one. */
int netdev_holds6(struct netdev *nd, const uint8_t *addr)
{
    (void)nd;
    (void)addr;
    return 0;
}

/** No route reaches an IPv6 destination. */
struct netdev *ip6_route(const uint8_t *dst, int ifindex, uint8_t *via)
{
    (void)dst;
    (void)ifindex;
    (void)via;
    return 0;
}

/** Nor when only asked which card. */
struct netdev *ip6_route_find(const uint8_t *dst, int ifindex, uint8_t *via)
{
    return ip6_route(dst, ifindex, via);
}

/** No IPv6 source exists. */
int ip6_source(const struct netdev *out, const uint8_t *dst, uint8_t *src)
{
    (void)out;
    (void)dst;
    (void)src;
    return -EADDRNOTAVAIL;
}

/** The default hop limit, which no row reads. */
uint8_t nd6_hop_limit(const struct netdev *nd)
{
    (void)nd;
    return 64;
}

/* ---- the frames ---- */

static int fails;

/* A failure goes to the unbuffered standard error, so that a sanitizer that
 * stops the test at a later row still leaves it in the log. */
#define CHECK(what, cond)                     \
    do {                                      \
        if (!(cond)) {                        \
            dprintf(2, "  FAIL: %s\n", what); \
            fails++;                          \
        }                                     \
    } while (0)

/**
 * Hand `len` bytes to `ethernet_rx` from an allocation of exactly that size, so
 * that one byte past the frame is one byte past the allocation.
 */
static void deliver(const uint8_t *bytes, unsigned len)
{
    uint8_t *exact = (uint8_t *)malloc(len ? len : 1);

    memcpy(exact, bytes, len);
    ethernet_rx(netdev_first(), exact, (uint16_t)len);
    free(exact);
}

/** Deliver what the work of a timer of the network's sent this machine. */
static void loop_drain_net(void)
{
    (void)ip_loop_drain_from(IP_LOOP_FROM_TIMER);
}

/** Mark the interface up and zero the counts of the layers above. */
static void reset(void)
{
    svc_host_net_drain = loop_drain_net;
    the_iface.up = 1;
    the_iface.mtu = 1500;
    to_arp = to_icmp = to_udp = to_tcp = to_raw = to_packet = to_ip6 = 0;
}

/**
 * Write at `f` an Ethernet header to this machine's station address, from
 * AA:AB:AC:AD:AE:AF, of EtherType `etype`; return its length, 14.
 */
static unsigned build_eth(uint8_t *f, uint16_t etype)
{
    unsigned i;

    for (i = 0; i < 6; i++) {
        f[i] = net_mac[i];
        f[6 + i] = (uint8_t)(0xAA + i);
    }
    f[12] = (uint8_t)(etype >> 8);
    f[13] = (uint8_t)(etype & 0xFF);
    return 14;
}

/**
 * Recompute the checksum of the IPv4 header at `ip` after a field is changed:
 * every case changes one field and must not be dropped for the checksum as
 * well.
 */
static void restamp(uint8_t *ip)
{
    uint16_t sum;

    ip[10] = 0;
    ip[11] = 0;
    sum = ip_checksum(ip, (uint16_t)((ip[0] & 0x0F) * 4));
    ip[10] = (uint8_t)(sum >> 8);
    ip[11] = (uint8_t)(sum & 0xFF);
}

/**
 * Write at `f` a well-formed IPv4 header from 10.0.2.2 to this machine,
 * 10.0.2.15, of protocol `proto` over `payload_len` bytes; return its length,
 * 20.
 */
static unsigned build_ip(uint8_t *f, uint8_t proto, unsigned payload_len)
{
    unsigned i;
    uint16_t total = (uint16_t)(20 + payload_len);

    for (i = 0; i < 20; i++) {
        f[i] = 0;
    }
    f[0] = 0x45;
    f[2] = (uint8_t)(total >> 8);
    f[3] = (uint8_t)(total & 0xFF);
    f[8] = 64;
    f[9] = proto;
    f[12] = 10;
    f[13] = 0;
    f[14] = 2;
    f[15] = 2;
    f[16] = 10;
    f[17] = 0;
    f[18] = 2;
    f[19] = 15;
    f[10] = 0;
    f[11] = 0;
    {
        uint16_t sum = ip_checksum(f, 20);

        f[10] = (uint8_t)(sum >> 8);
        f[11] = (uint8_t)(sum & 0xFF);
    }
    return 20;
}

/* The loopback backlog of the one processor the test runs as. */
#define LOOP (&loop_queues[0].q)

/** The datagrams on its process queue, which a drain has taken and left. */
static uint32_t loop_left(void)
{
    struct ip_softnet sn;

    ip_loop_softnet(0, &sn);
    return sn.process;
}

/** Empty the loopback backlog without delivering it, stop its timer, and clear
 * its counts and `lo`'s. */
static void loop_reset(void)
{
    while (loop_take(LOOP)) {
        struct loop_dgram *d = LOOP->taken;

        LOOP->taken = d->next;
        kfree(d);
    }
    LOOP->peak = LOOP->in = LOOP->out = 0;
    LOOP->armed = LOOP->draining = 0;
    (void)hrtimer_cancel(&LOOP->timer);
    memset(loop_softnet, 0, sizeof(loop_softnet));
    memset(lo_cpus, 0, sizeof(lo_cpus));
}

/* The fragments `len` bytes of payload leave in by a card: one within the
 * 1480 bytes a frame leaves after the header, else one for each 1480. */
#define FRAGMENTS(len) ((len) <= 1480u ? 1u : ((len) + 1479u) / 1480u)

/**
 * Check a datagram of `len` bytes of payload that ip_tx took, where path `path`
 * puts it: 0 the loopback backlog, whole and with DF, however long; 1 an ARP
 * request and no data frame, the datagram held whole; any other the driver, one
 * frame with DF within the MTU, else its fragments, of which the last is in
 * `ip_tx_buf`.
 */
static void check_tx_path(unsigned path, uint16_t len)
{
    unsigned frags = FRAGMENTS(len);

    if (path == 0) {
        const uint8_t *dg = (const uint8_t *)LOOP->first + LOOP->first->at;

        CHECK("loopback queues the complete IP datagram",
              LOOP->qlen == 1 && LOOP->first->len == 20u + len && read16be(dg + 2) == 20 + len &&
                  read16be(dg + 6) == 0x4000 && ip_checksum(dg, 20) == 0 && tx_frames == 0 &&
                  arp_queries == 0);
    } else if (path == 1) {
        CHECK("ARP miss holds the datagram whole and requests resolution once without a data "
              "frame",
              arp_queries == 1 && arp_requests == 1 && tx_frames == 0);
    } else if (frags == 1) {
        CHECK("wire datagram includes both headers within the MTU",
              tx_frames == 1 && tx_len == 14 + 20 + len && read16be(ip_tx_buf + 2) == 20 + len &&
                  read16be(ip_tx_buf + 6) == 0x4000 && ip_checksum(ip_tx_buf, 20) == 0 &&
                  arp_requests == 0);
    } else {
        uint16_t last = (uint16_t)(len - (frags - 1) * 1480u);

        CHECK("a datagram past the MTU leaves in fragments of 1480 bytes, the last without MF "
              "and none with DF",
              tx_frames == frags && tx_len == 14u + 20u + last &&
                  read16be(ip_tx_buf + 2) == 20 + last &&
                  read16be(ip_tx_buf + 6) == (uint16_t)((frags - 1) * 1480u / 8u) &&
                  read16be(ip_tx_buf + 4) == 0 && ip_checksum(ip_tx_buf, 20) == 0 &&
                  arp_requests == 0);
    }
}

/**
 * Send `len` bytes of protocol `proto` to `dst` by path `path`, and check the
 * result. The paths are 0 this machine, 1 a next hop missing from the ARP
 * cache, 2 one in it, 3 the limited broadcast and 4 a destination with no
 * route. A payload past 65515 bytes, the largest datagram's, is -EMSGSIZE
 * before any route lookup, ARP, queueing or transmission; with no route the
 * send is -ENETUNREACH; an ICMP broadcast is -EOPNOTSUPP; and anything else
 * is taken, as check_tx_path checks.
 */
static void test_tx_size(unsigned path, uint32_t dst, uint8_t proto, uint16_t len)
{
    static const uint8_t payload[65535];
    int rc, before = fails;

    route_available = path != 4;
    arp_known = path == 2;
    route_queries = arp_queries = arp_requests = tx_frames = 0;
    tx_answer = NETDEV_TX_OK;
    tx_len = 0;
    loop_reset();
    ip_hold_forget(0);
    ip_id_counter = 0;
    ip_tx_here()->id = 0;
    the_iface.tx_dropped = 0;
    rc = ip_tx(dst, proto, payload, len, IP_TTL_DEFAULT);
    if (len > IP_PAYLOAD_MAX) {
        CHECK("oversize IP payload returns -EMSGSIZE on every path", rc == -EMSGSIZE);
        CHECK("oversize IP payload has no routing or transmit side effects",
              route_queries == 0 && arp_queries == 0 && arp_requests == 0 && tx_frames == 0 &&
                  LOOP->qlen == 0 && ip_loop_dropped() == 0 && LOOP->peak == 0 &&
                  ip_id_counter == 0 && ip_tx_here()->id == 0 && the_iface.tx_dropped == 0);
    } else if (path == 4) {
        CHECK("in-range IP payload without a route returns -ENETUNREACH",
              rc == -ENETUNREACH && route_queries == 1 && tx_frames == 0);
    } else if (path == 3 && proto != IP_PROTO_UDP) {
        CHECK("in-range ICMP broadcast returns -EOPNOTSUPP", rc == -EOPNOTSUPP && tx_frames == 0);
    } else {
        CHECK("in-range IP payload is accepted", rc == 0);
        check_tx_path(path, len);
    }
    if (fails != before) {
        printf("packet_hosttest: path %u protocol %u payload %u returned %d\n", path,
               (unsigned)proto, (unsigned)len, rc);
    }
}

/** Check that a card whose link is down is handed no frame of any type. */
static void test_tx_link_down(void)
{
    static const uint8_t dst[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    static const uint8_t payload[28];

    the_iface.up = 1;
    the_iface.tx_dropped = 0;
    the_iface.tx_packets = 0;
    tx_answer = NETDEV_TX_OK;
    tx_frames = 0;
    link_down = 1;
    CHECK("a card whose link is down is handed no IP frame",
          ethernet_tx(&the_iface, dst, ETH_TYPE_IP, payload, 28) == NETDEV_TX_DROPPED);
    CHECK("and no netconsole frame",
          ethernet_tx(&the_iface, dst, 0x88b5, payload, 28) == NETDEV_TX_DROPPED);
    CHECK("and each refusal counts as a transmit drop",
          tx_frames == 0 && the_iface.tx_dropped == 2 && the_iface.tx_packets == 0);
    link_down = 0;
    CHECK("with the link up the frame goes to the card",
          ethernet_tx(&the_iface, dst, ETH_TYPE_IP, payload, 28) == NETDEV_TX_OK &&
              tx_frames == 1 && the_iface.tx_packets == 1);
}

/**
 * Check empty, maximum and oversize payloads of ICMP and UDP on each path of
 * test_tx_size.
 */
static void test_tx_mtu(void)
{
    static const uint32_t destinations[] = {0x0A00020Fu, 0x0A000202u, 0x0A000202u, 0xFFFFFFFFu,
                                            0xC0000201u};
    static const uint16_t lengths[] = {0, 1480, 1481, 1500, 20000, 65515, 65516, 65535};
    static const uint8_t protocols[] = {IP_PROTO_ICMP, IP_PROTO_UDP};
    unsigned path, n, p;

    reset();
    for (p = 0; p < sizeof(protocols); p++) {
        for (path = 0; path < sizeof(destinations) / sizeof(destinations[0]); path++) {
            for (n = 0; n < sizeof(lengths) / sizeof(lengths[0]); n++) {
                test_tx_size(path, destinations[path], protocols[p], lengths[n]);
            }
        }
    }
    route_available = 1;
    loop_reset();
    ip_hold_forget(0);
}

volatile uint64_t kernel_ticks; /* the clock, TICK_HZ ticks to a second */

static int all_idle; /* every processor is halted in an idle wait */

/** What the row says of the processors. */
int sched_all_idle(void)
{
    return all_idle;
}

/** The model does not panic. */
int k_panicking(void)
{
    return 0;
}

/** No row reads the processor's cycles. */
uint64_t arch_cycles(void)
{
    return 0;
}

/** The count, which one thread moves and reads. */
uint64_t tick_count(void)
{
    return kernel_ticks;
}

/** The clock of the plain timers, which moves with the count. */
int64_t rtc_monotonic_ns(void)
{
    return (int64_t)kernel_ticks * TICK_NS;
}

/** The time of the tick `tick`. */
int64_t timer_tick_at(uint64_t tick)
{
    return (int64_t)tick * TICK_NS;
}

/** A datagram sent while its next hop is missing from the ARP cache waits,
 * and leaves when the mapping is learned, once. */
static void test_tx_hold(void)
{
    static const uint8_t mac[6] = {0x02, 0x22, 0x33, 0x44, 0x55, 0x66};
    static uint8_t payload[40];

    reset();
    ip_hold_forget(0);
    arp_known = 0;
    tx_answer = NETDEV_TX_OK;
    tx_frames = 0;
    kernel_ticks = 1000;
    CHECK("a send on an ARP miss is taken and sends no data frame",
          ip_tx(0x0A000202u, IP_PROTO_ICMP, payload, 40, IP_TTL_DEFAULT) == 0 && tx_frames == 0);
    ip_hold_resolved(&the_iface, 0x0A000202u, mac);
    CHECK("the held datagram leaves, whole, when its hop's mapping is learned",
          tx_frames == 1 && tx_len == 14 + 20 + 40 && tx_frame[0] == 0x02 && tx_frame[5] == 0x66 &&
              tx_frame[14 + 9] == IP_PROTO_ICMP);
    ip_hold_resolved(&the_iface, 0x0A000202u, mac);
    CHECK("and only once", tx_frames == 1);
}

/** Run `n` ticks of the searches for next hops. */
static void hold_ticks(uint32_t n)
{
    while (n-- > 0) {
        kernel_ticks++;
        (void)svc_timers_pass();
    }
}

/**
 * A next hop that never answers, as Linux's neigh_timer_handler gives one
 * up: the first datagram to it sends an ARP request and a later one none,
 * two more requests follow a second apart, and a second after the third
 * both datagrams are dropped, each answered with a host unreachable, and the
 * search is counted once in res_failed. A hop whose search began later is
 * left to its own time. After the failure nothing more is asked or said; an
 * answer that comes late sends nothing; and the next datagram to the hop
 * starts a new search, whose answer sends it.
 */
static void test_tx_hold_fails(void)
{
    static const uint8_t mac[6] = {0x02, 0x22, 0x33, 0x44, 0x55, 0x66};
    static uint8_t first[40], second[60];
    uint32_t failed = arp_stats.res_failed;

    reset();
    ip_hold_forget(0);
    first[39] = 0x11;
    second[59] = 0x22;
    arp_known = 0;
    arp_requests = tx_frames = unreachables = 0;
    tx_answer = NETDEV_TX_OK;
    kernel_ticks = 0xFFFFFF00u; /* the low word wraps during the search */
    ip_tx(0x0A000263u, IP_PROTO_TCP, first, 40, IP_TTL_DEFAULT);
    CHECK("a send on an ARP miss asks for the hop", arp_requests == 1 && arp_asked == 0x0A000263u);
    hold_ticks(TICK_HZ / 2);
    ip_tx(0x0A000263u, IP_PROTO_UDP, second, 60, IP_TTL_DEFAULT);
    CHECK("a second to the same hop joins its search", arp_requests == 1);
    hold_ticks(TICK_HZ / 2 - 1);
    CHECK("nothing more is asked within the second", arp_requests == 1);
    hold_ticks(1);
    CHECK("a second request goes after a second", arp_requests == 2);
    ip_tx(0x0A000264u, IP_PROTO_UDP, first, 40, IP_TTL_DEFAULT);
    CHECK("another hop has a search of its own", arp_requests == 3 && arp_asked == 0x0A000264u);
    hold_ticks(TICK_HZ);
    CHECK("each hop is asked for again", arp_requests == 5);
    hold_ticks(TICK_HZ - 1);
    CHECK("no error goes before the third second is over", unreachables == 0);
    hold_ticks(1);
    CHECK("then both datagrams are answered with a host unreachable",
          unreachables == 2 && unreach_code == 1);
    CHECK("which quotes each whole",
          unreach_len == 20 + 60 && unreach_last == 0x22 && unreach_src == the_iface.ip);
    CHECK("the failure is counted once", arp_stats.res_failed == failed + 1);
    CHECK("and the other hop is asked a third time", arp_requests == 6 && arp_asked == 0x0A000264u);
    ip_hold_resolved(&the_iface, 0x0A000264u, mac);
    CHECK("whose answer sends its datagram", tx_frames == 1 && unreachables == 2);
    hold_ticks(5 * TICK_HZ);
    ip_hold_resolved(&the_iface, 0x0A000263u, mac);
    CHECK("after the failure nothing is asked, said or sent, though an answer comes late",
          arp_requests == 6 && unreachables == 2 && tx_frames == 1);
    ip_tx(0x0A000263u, IP_PROTO_TCP, first, 40, IP_TTL_DEFAULT);
    CHECK("the next datagram starts a new search", arp_requests == 7);
    ip_hold_resolved(&the_iface, 0x0A000263u, mac);
    hold_ticks(5 * TICK_HZ);
    CHECK("and leaves at its answer, which ends the search",
          tx_frames == 2 && arp_requests == 7 && unreachables == 2);
    ip_tx(0x0A000265u, IP_PROTO_UDP, first, 40, IP_TTL_DEFAULT);
    hold_ticks(3 * TICK_HZ);
    CHECK("a search for one datagram alone ends in three seconds too",
          arp_requests == 10 && unreachables == 3);
    kernel_ticks = 1000;
}

/**
 * One datagram more than the slots hold, each to a hop of its own, puts out
 * the one held longest, whose search ends with it, counted in
 * unres_discards; the others' searches go on and each fails with its
 * error.
 */
static void test_tx_hold_full(void)
{
    static uint8_t payload[40];
    uint32_t discards = arp_stats.unres_discards;
    unsigned i;

    reset();
    ip_hold_forget(0);
    arp_known = 0;
    arp_requests = unreachables = 0;
    for (i = 0; i <= IP_HOLD_SLOTS; i++) {
        hold_ticks(1);
        ip_tx(0x0A000210u + i, IP_PROTO_UDP, payload, 40, IP_TTL_DEFAULT);
    }
    CHECK("the datagram held longest gives its slot",
          arp_requests == IP_HOLD_SLOTS + 1 && arp_stats.unres_discards == discards + 1);
    hold_ticks(4 * TICK_HZ);
    CHECK("and each of the others is asked for three times and answered with its error",
          arp_requests == IP_HOLD_SLOTS * 3 + 1 && unreachables == IP_HOLD_SLOTS);
}

/**
 * Check that a datagram of 60000 bytes sent at an MTU of 576 to a next hop
 * missing from the ARP cache waits whole and leaves, once the mapping is
 * learned, as all 109 of its fragments, which put it back together byte for
 * byte: held one fragment to a slot, the 64 slots would keep only the last
 * 64.
 */
static void test_tx_hold_fragments(void)
{
    static const uint8_t mac[6] = {0x02, 0x22, 0x33, 0x44, 0x55, 0x66};
    static uint8_t payload[60000];
    uint32_t i;

    reset();
    ip_hold_forget(0);
    for (i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)(i * 7u + i / 251u);
    }
    the_iface.mtu = 576;
    arp_known = 0;
    arp_requests = tx_frames = 0;
    tx_answer = NETDEV_TX_OK;
    kernel_ticks = 5000;
    CHECK("a send of 60000 bytes at MTU 576 on an ARP miss is taken and sends no data frame",
          ip_tx(0x0A000202u, IP_PROTO_UDP, payload, (uint16_t)sizeof(payload), IP_TTL_DEFAULT) ==
                  0 &&
              tx_frames == 0 && arp_requests == 1);
    memset(tx_whole, 0, sizeof(tx_whole));
    tx_whole_bytes = 0;
    tx_whole_last = 0;
    ip_hold_resolved(&the_iface, 0x0A000202u, mac);
    CHECK("it leaves in 109 fragments of 552 bytes when the mapping is learned",
          tx_frames == 109 && tx_len == 14 + 20 + (60000 - 108 * 552));
    CHECK("which carry the whole datagram under one identification, the last without MF",
          tx_whole_bytes == sizeof(payload) && tx_whole_ids_agree && tx_whole_last &&
              memcmp(tx_whole, payload, sizeof(payload)) == 0);
    ip_hold_resolved(&the_iface, 0x0A000202u, mac);
    CHECK("and only once", tx_frames == 109);
    the_iface.mtu = 1500;
}

/** Forget the datagram the frames sent so far made up. */
static void tx_whole_reset(void)
{
    memset(tx_whole, 0, sizeof(tx_whole));
    tx_whole_bytes = 0;
    tx_whole_last = 0;
    tx_longest = 0;
    tx_frames = 0;
}

/**
 * Check datagrams held while the card's MTU falls from 1500 to 1300, as a
 * virtio device bound again with a smaller limit lowers it: one of 1400
 * bytes, held whole with DF under IP_PMTUDISC_WANT, and one of 3000 bytes
 * held whole to be cut at 1500, each leave in fragments of 1300 bytes at
 * most, as Linux's ip_finish_output cuts to the MTU as it is when the
 * datagram leaves, and carry the whole datagram; one sent under
 * IP_PMTUDISC_DO, whose sender forbade fragments, is dropped and counted
 * in FragFails, and no frame past the MTU reaches the driver.
 */
static void test_tx_hold_mtu_falls(void)
{
    static const uint8_t mac[6] = {0x02, 0x22, 0x33, 0x44, 0x55, 0x66};
    static uint8_t payload[2980];
    uint32_t i, fails_before;

    reset();
    ip_hold_forget(0);
    for (i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)(i * 5u + i / 247u);
    }
    arp_known = 0;
    tx_answer = NETDEV_TX_OK;
    kernel_ticks = 9000;
    tx_whole_reset();
    CHECK("a send of 1400 bytes on an ARP miss is taken and held",
          ip_tx(0x0A000202u, IP_PROTO_UDP, payload, 1380, IP_TTL_DEFAULT) == 0 && tx_frames == 0);
    the_iface.mtu = 1300;
    ip_hold_resolved(&the_iface, 0x0A000202u, mac);
    CHECK("after the MTU falls to 1300 it leaves in two fragments, none past the MTU",
          tx_frames == 2 && tx_longest == 14 + 1300 && tx_len == 14 + 20 + 100);
    CHECK("which carry the whole datagram under one identification, the last without MF",
          tx_whole_bytes == 1380 && tx_whole_ids_agree && tx_whole_last &&
              memcmp(tx_whole, payload, 1380) == 0);

    the_iface.mtu = 1500;
    tx_whole_reset();
    CHECK("a send of 3000 bytes at MTU 1500 on an ARP miss is taken and held whole",
          ip_tx(0x0A000202u, IP_PROTO_UDP, payload, (uint16_t)sizeof(payload), IP_TTL_DEFAULT) ==
                  0 &&
              tx_frames == 0);
    the_iface.mtu = 1300;
    ip_hold_resolved(&the_iface, 0x0A000202u, mac);
    CHECK("after the MTU falls to 1300 it leaves in three fragments of 1300 bytes at most",
          tx_frames == 3 && tx_longest == 14 + 1300 && tx_len == 14 + 20 + 2980 - 2 * 1280);
    CHECK("which carry the whole datagram, the last without MF",
          tx_whole_bytes == sizeof(payload) && tx_whole_ids_agree && tx_whole_last &&
              memcmp(tx_whole, payload, sizeof(payload)) == 0);

    the_iface.mtu = 1500;
    tx_whole_reset();
    fails_before = net_mib.ip_frag_fails;
    CHECK("a send of 1400 bytes under IP_PMTUDISC_DO on an ARP miss is taken and held",
          ip_tx_opts(0, 0x0A000202u, IP_PROTO_UDP, payload, 1380, IP_TTL_DEFAULT, IP_PMTUDISC_DO,
                     0) == 0 &&
              tx_frames == 0);
    the_iface.mtu = 1300;
    ip_hold_resolved(&the_iface, 0x0A000202u, mac);
    CHECK("after the MTU falls to 1300 it is dropped, not cut, and counted in FragFails",
          tx_frames == 0 && net_mib.ip_frag_fails == fails_before + 1);
    the_iface.mtu = 1500;
}

/**
 * Check that a send the driver takes is reported sent, that one it does not
 * take is -ENOBUFS, to be kept and sent again, and that a payload past the
 * frame's 1500 bytes leaves in fragments, but under IP_PMTUDISC_DO is
 * -EMSGSIZE and reaches no driver.
 */
static void test_tx_errors(void)
{
    static uint8_t big[1500];

    reset();
    arp_known = 1;
    tx_answer = NETDEV_TX_OK;
    tx_frames = 0;
    CHECK("a send the driver takes is reported sent",
          ip_tx(0x0A000202u, IP_PROTO_ICMP, big, 100, IP_TTL_DEFAULT) == 0 && tx_frames == 1);
    tx_answer = NETDEV_TX_DROPPED;
    CHECK("a send the driver did not take is -ENOBUFS, to be kept and sent again",
          ip_tx(0x0A000202u, IP_PROTO_ICMP, big, 100, IP_TTL_DEFAULT) == -ENOBUFS &&
              tx_frames == 2);
    tx_answer = NETDEV_TX_OK;
    CHECK("a payload that would pass the frame's 1500 bytes with its header leaves in two "
          "fragments",
          ip_tx(0x0A000202u, IP_PROTO_ICMP, big, 1490, IP_TTL_DEFAULT) == 0 && tx_frames == 4);
    CHECK("but under IP_PMTUDISC_DO it is -EMSGSIZE",
          ip_tx_opts(0, 0x0A000202u, IP_PROTO_ICMP, big, 1490, IP_TTL_DEFAULT, IP_PMTUDISC_DO, 0) ==
              -EMSGSIZE);
    CHECK("and reaches no driver", tx_frames == 4);
    CHECK("under IP_PMTUDISC_DONT a datagram within the MTU leaves without DF",
          ip_tx_opts(0, 0x0A000202u, IP_PROTO_ICMP, big, 100, IP_TTL_DEFAULT, IP_PMTUDISC_DONT,
                     0) == 0 &&
              tx_frames == 5 && read16be(ip_tx_buf + 6) == 0);
    arp_known = 0;
}

extern long kheap_host_fail_in;

/**
 * Send 100 bytes to `dst` from a call whose next block the heap refuses, as
 * its allocator marks it, and return what `ip_tx` answers.
 */
static int tx_refused(process_t *thread, uint32_t dst)
{
    static uint8_t payload[100];
    int r;

    thread->call_refused = CALL_NO_FRAME;
    kheap_host_fail_in = 1;
    r = ip_tx(dst, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
    CHECK("the send asks the heap for a block", kheap_host_fail_in == 0);
    kheap_host_fail_in = 0;
    return r;
}

/**
 * Check what a send that finds no memory leaves for its system call to judge
 * (refusal.h). The error stays ENOBUFS, by which TCP sends a segment again, and
 * the mark keeps it, so that the call waits and runs again: for a datagram to
 * this machine, and for one held for ARP, which was lost in silence. A full
 * queue's ENOBUFS keeps nothing, even beside an older mark, nor does a send of
 * which a fragment has left, nor one of an interrupt handler. What a delivery
 * is refused leaves the marks of the thread that drains as they were.
 */
static void test_tx_refused(void)
{
    static process_t thread;
    static uint8_t big[3000];

    reset();
    loop_reset();
    ip_hold_forget(0);
    cpu_table[0].current = &thread;
    tx_answer = NETDEV_TX_OK;
    CHECK("a datagram to this machine that no memory holds is ENOBUFS",
          tx_refused(&thread, net_ip_addr) == -ENOBUFS);
    CHECK("for which the call waits and runs again", call_refused_end(-ENOBUFS) == -ENOMEM);
    CHECK("and another error of the call is its own", call_refused_end(-EPERM) == -EPERM);

    arp_known = 0;
    tx_frames = arp_requests = 0;
    CHECK("a datagram that no memory holds until ARP answers is ENOBUFS",
          tx_refused(&thread, 0x0A000202u) == -ENOBUFS);
    CHECK("asks for no address", arp_requests == 0 && tx_frames == 0);
    CHECK("and has the call run again too", call_refused_end(-ENOBUFS) == -ENOMEM);

    thread.irq_depth = 1;
    CHECK("an interrupt's send that no memory holds is ENOBUFS",
          tx_refused(&thread, net_ip_addr) == -ENOBUFS);
    thread.irq_depth = 0;
    CHECK("and names no error of the call it interrupted", thread.call_refused == CALL_NO_FRAME);

    arp_known = 1;
    tx_answer = NETDEV_TX_DROPPED;
    CHECK("a full queue beside an older mark is ENOBUFS",
          ip_tx(0x0A000202u, IP_PROTO_UDP, big, 100, IP_TTL_DEFAULT) == -ENOBUFS);
    CHECK("which the call returns at once", call_refused_end(-ENOBUFS) == -ENOBUFS);

    tx_answer = NETDEV_TX_OK;
    tx_frames = 0;
    tx_refused_at = 1;
    CHECK("a datagram whose first fragment no memory holds is ENOBUFS",
          ip_tx(0x0A000202u, IP_PROTO_UDP, big, sizeof(big), IP_TTL_DEFAULT) == -ENOBUFS);
    CHECK("and is sent again", tx_frames == 1 && call_refused_end(-ENOBUFS) == -ENOMEM);
    tx_frames = 0;
    tx_refused_at = 2;
    CHECK("one whose second fragment no memory holds is ENOBUFS",
          ip_tx(0x0A000202u, IP_PROTO_UDP, big, sizeof(big), IP_TTL_DEFAULT) == -ENOBUFS);
    CHECK("and is not sent again, since the first has left",
          tx_frames == 2 && call_refused_end(-ENOBUFS) == -ENOBUFS && thread.call_refused == 0);
    tx_refused_at = 0;

    to_udp = 0;
    (void)ip_tx(net_ip_addr, IP_PROTO_UDP, big, 100, IP_TTL_DEFAULT);
    thread.call_refused = CALL_NO_FRAME;
    thread.heap_refused = 5;
    udp_refused = 1;
    ip_loop_drain_from(IP_LOOP_FROM_CALL);
    udp_refused = 0;
    CHECK("a delivery that finds no memory leaves the draining thread's marks as they were",
          to_udp == 1 && thread.call_refused == CALL_NO_FRAME && thread.heap_refused == 5);
    arp_known = 0;
    cpu_table[0].current = 0;
    loop_reset();
}

/**
 * Choose a source as a datagram socket's connect and getsockname do
 * (`ip_source_on`), on a machine of two cards whose routes reach only a
 * card the sender names, as one with no default route does. A group from
 * the second card's address takes that card, in a connect bound to it too
 * (`net_addr_source`), as the send from it does, and nothing else reaches
 * it. A source in 127/8 is ENETUNREACH with no route,
 * and EINVAL with a route by a card, as Linux's ip_route_output_key_hash
 * looks the route up before __mkroute_output refuses the source.
 */
static void test_source_on(void)
{
    static uint8_t data[8];
    uint32_t group = 0xEF010203u, loop = 0x7F000001u, far = 0x08080808u, src = 0;
    net_addr_t from;

    reset();
    second_iface = the_iface;
    second_iface.name[3] = '1';
    second_iface.index = 2;
    second_iface.mac[5] = 0x57;
    second_iface.ip = 0xC0A8070Au;
    second_iface.gateway = 0;
    ifaces = 2;
    tx_answer = NETDEV_TX_OK;
    route_named_only = 1;
    CHECK("a group from no source and by no card has no route",
          ip_source_on(0, group, 0, &src) == -ENETUNREACH);
    CHECK("a group from the second card's address takes that card, from its address",
          ip_source_on(second_iface.ip, group, 0, &src) == 0 && src == second_iface.ip);
    CHECK("and so does a connect bound to that address",
          net_addr_source(net_addr4(second_iface.ip), net_addr4(group), 0, &from) == 0 &&
              from.v4 == second_iface.ip);
    tx_frames = 0;
    tx_card = 0;
    CHECK("as the send from that address leaves by it",
          ip_tx_opts(second_iface.ip, group, IP_PROTO_UDP, data, sizeof(data), 1, IP_PMTUDISC_WANT,
                     0) == 0 &&
              tx_frames == 1 && tx_card == &second_iface);
    route_named_only = 0;
    route_available = 0;
    CHECK("a source in 127/8 with no route is ENETUNREACH",
          ip_source_on(loop, far, 0, &src) == -ENETUNREACH);
    route_available = 1;
    CHECK("and with a route by a card, EINVAL", ip_source_on(loop, far, 0, &src) == -EINVAL);
    ifaces = 1;
}

/**
 * Send to a group by `lo`, as IP_MULTICAST_IF of 127.0.0.1 names it: the
 * datagram goes onto the loopback backlog from 127.0.0.1 and reaches no
 * driver, and so does one from 127.0.0.1 that names no card, which `lo`
 * holds; the backlog's drain delivers neither, since no member waits. One
 * from 127.0.0.1 by a card is EINVAL. A connect from 127.0.0.1 to the
 * group by `lo` keeps that source (`net_addr_source`), and one by a card is
 * EINVAL.
 */
static void test_tx_group_lo(void)
{
    static uint8_t data[8];
    uint32_t group = 0xEF010203u, loop = 0x7F000001u;
    net_addr_t from;

    reset();
    tx_answer = NETDEV_TX_OK;
    tx_frames = 0;
    the_lo.index = 7;
    the_lo.ip = loop;
    the_lo.up = 1;
    memset(lo_cpus, 0, sizeof(lo_cpus));
    CHECK("a send to a group by lo goes onto the loopback backlog from 127.0.0.1",
          ip_tx_opts(0, group, IP_PROTO_UDP, data, sizeof(data), 1, IP_PMTUDISC_WANT, 7) == 0 &&
              tx_frames == 0 && lo_cpus[0].n.packets == 1 && LOOP->last &&
              read32be((const uint8_t *)LOOP->last + LOOP->last->at + 12) == loop);
    CHECK("and so does one from 127.0.0.1 that names no card",
          ip_tx_opts(loop, group, IP_PROTO_UDP, data, sizeof(data), 1, IP_PMTUDISC_WANT, 0) == 0 &&
              tx_frames == 0 && lo_cpus[0].n.packets == 2);
    CHECK("while one from 127.0.0.1 by a card is EINVAL",
          ip_tx_opts(loop, group, IP_PROTO_UDP, data, sizeof(data), 1, IP_PMTUDISC_WANT,
                     the_iface.index) == -EINVAL &&
              tx_frames == 0 && lo_cpus[0].n.packets == 2);
    CHECK("a connect from 127.0.0.1 to the group by lo keeps that source",
          net_addr_source(net_addr4(loop), net_addr4(group), 7, &from) == 0 && from.v4 == loop);
    CHECK("and one by a card is EINVAL",
          net_addr_source(net_addr4(loop), net_addr4(group), the_iface.index, &from) == -EINVAL);
    ip_loop_drain_from(IP_LOOP_FROM_TIMER);
    CHECK("and the drain delivers neither",
          lo_cpus[0].n.packets == 2 && to_udp == 0 && to_raw == 0 && !loop_pending(LOOP));
    the_lo.index = 0;
    the_lo.ip = 0;
    the_lo.up = 0;
}

/* The datagrams the hook of `test_tx_group_ttl0` saw. */
static unsigned group_hook_calls;

/** Count a datagram at POST_ROUTING and let it go on. */
static int group_hook(void *priv, struct net_pkt *pkt, int point)
{
    (void)priv;
    (void)pkt;
    (void)point;
    group_hook_calls++;
    return NET_ACCEPT;
}

/**
 * Send to a group with TTL 0, whole and past the MTU, first with no packet
 * hook and then with one at POST_ROUTING: RFC 1112 keeps such a datagram on
 * this machine, so each send is reported sent and no frame reaches the
 * driver, while the hook still sees it, and one of TTL 1 leaves. It runs
 * last, since a hook once registered stays.
 */
static void test_tx_group_ttl0(void)
{
    static uint8_t big[3000];
    static struct net_hook_ops hook = {group_hook, NULL, NET_HOOK_IPV4, NET_HOOK_POST_ROUTING,
                                       0,          NULL};
    uint32_t group = 0xEF010203u;

    reset();
    tx_answer = NETDEV_TX_OK;
    tx_frames = 0;
    CHECK("a send to a group with TTL 0 is reported sent and reaches no driver",
          ip_tx(group, IP_PROTO_UDP, big, 100, 0) == 0 && tx_frames == 0);
    CHECK("nor does one past the MTU, in fragments",
          ip_tx(group, IP_PROTO_UDP, big, sizeof(big), 0) == 0 && tx_frames == 0);
    CHECK("while one with TTL 1 leaves",
          ip_tx(group, IP_PROTO_UDP, big, 100, 1) == 0 && tx_frames == 1);
    net_hook_register(&hook);
    tx_frames = 0;
    CHECK("with a hook at POST_ROUTING, a send to a group with TTL 0 is reported sent, seen by "
          "the hook, and reaches no driver",
          ip_tx(group, IP_PROTO_UDP, big, 100, 0) == 0 && group_hook_calls == 1 && tx_frames == 0);
    CHECK("and so is one past the MTU", ip_tx(group, IP_PROTO_UDP, big, sizeof(big), 0) == 0 &&
                                            group_hook_calls == 2 && tx_frames == 0);
    CHECK("while one with TTL 1 leaves",
          ip_tx(group, IP_PROTO_UDP, big, 100, 1) == 0 && group_hook_calls == 3 && tx_frames == 1);
}

/**
 * Fill the loopback backlog past its limit and go on sending to this
 * machine's own address.
 *
 * The backlog takes a datagram while no more than `netdev_max_backlog` wait,
 * one more than the limit in all, as Linux's enqueue_to_backlog does. A
 * datagram past that is dropped, and the send still answers 0, as Linux's
 * loopback_xmit ignores the drop; the drop is counted on the processor and
 * as `lo`'s receive drop, and `lo` counts no transmit for it. One line
 * records the first drop and no later one: a line per drop would wrap the
 * kernel log and lose the boot record. Every datagram has its own number in
 * its first two bytes, so the drain shows that the backlog delivers the
 * datagrams it took, in the order they were sent, and none it dropped. A
 * negative limit drops nothing, since Linux compares it as unsigned.
 */
static void test_loop_full(void)
{
    uint8_t payload[64] = {0};
    unsigned i, sent = 0, in_order = 0;
    struct ip_softnet sn;

    reset();
    loop_reset();
    tx_frames = arp_queries = 0;
    loop_drop_logged = 0;
    loop_lines = 0;
    netdev_max_backlog = 8;
    for (i = 0; i < 9; i++) {
        write16be(payload, (uint16_t)i);
        sent += ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT) == 0;
    }
    CHECK("the loopback backlog takes one datagram more than its limit",
          sent == 9 && LOOP->qlen == 9 && ip_loop_dropped() == 0 && lo_cpus[0].n.packets == 9);
    for (i = 0; i < 27; i++) {
        write16be(payload, (uint16_t)(9 + i));
        sent += ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT) == 0;
    }
    CHECK("a datagram past a full backlog is dropped and the send answers 0", sent == 36);
    ip_loop_softnet(0, &sn);
    CHECK("each drop is counted on the processor and as lo's receive drop",
          ip_loop_dropped() == 27 && sn.dropped == 27 && lo_cpus[0].n.dropped == 27);
    CHECK("and lo counts no transmit for a dropped datagram", lo_cpus[0].n.packets == 9);
    CHECK("a full backlog keeps the datagrams it held", LOOP->qlen == 9 && ip_loop_peak() == 9);
    CHECK("one line records the drops, not one a datagram", loop_lines == 1);
    CHECK("a datagram to this machine reaches no driver and asks no ARP",
          tx_frames == 0 && arp_queries == 0);
    ip_loop_drain_from(IP_LOOP_FROM_TIMER);
    ip_loop_softnet(0, &sn);
    CHECK("the drained backlog delivers what it held", to_udp == 9 && !loop_pending(LOOP) &&
                                                           LOOP->qlen == 0 && sn.processed == 9 &&
                                                           lo_cpus[0].n.packets == 9);
    for (i = 0; i < 9; i++) {
        in_order += udp_seen[i].number == i && udp_seen[i].len == sizeof(payload);
    }
    CHECK("the drain delivers the datagrams the backlog took, in the order sent, and none it "
          "dropped",
          in_order == 9);
    for (i = 0; i < 10; i++) {
        (void)ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
    }
    CHECK("the drained backlog takes datagrams again and drops past its limit",
          LOOP->qlen == 9 && ip_loop_dropped() == 28);
    CHECK("and the later drop writes no second line", loop_lines == 1);
    loop_reset();
    netdev_max_backlog = -1;
    for (i = 0; i < 20; i++) {
        (void)ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
    }
    CHECK("a negative limit drops nothing", LOOP->qlen == 20 && ip_loop_dropped() == 0);
    netdev_max_backlog = 1000;
    loop_reset();
}

/**
 * Drain the loopback backlog past its budget.
 *
 * A drain delivers in turns of 64, Linux's dev_rx_weight, and ends after
 * the turn that spends its budget of 300, Linux's netdev_budget, counting
 * the squeeze; what it left is on the process queue, and the limit holds
 * the input queue alone, as Linux's enqueue_to_backlog judges
 * input_pkt_queue.
 */
static void test_loop_budget(void)
{
    uint8_t payload[16] = {0};
    unsigned i, sent;
    struct ip_softnet sn;

    loop_reset();
    reset();
    for (i = 0; i < 400; i++) {
        (void)ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
    }
    ip_loop_drain_from(IP_LOOP_FROM_TIMER);
    ip_loop_softnet(0, &sn);
    CHECK("a drain ends after the turn of 64 that spends its budget of 300 and counts the squeeze",
          to_udp == 320 && sn.squeezed == 1);
    CHECK("and leaves the rest on the process queue", loop_left() == 80 && LOOP->qlen == 0);
    netdev_max_backlog = 8;
    sent = 0;
    for (i = 0; i < 10; i++) {
        sent += ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT) == 0;
    }
    CHECK("the limit holds the input queue alone, whatever the process queue holds",
          sent == 10 && LOOP->qlen == 9 && loop_left() == 80 && ip_loop_dropped() == 1);
    netdev_max_backlog = 1000;
    ip_loop_drain_from(IP_LOOP_FROM_TIMER);
    ip_loop_softnet(0, &sn);
    CHECK("and the next drain delivers the rest, the process queue first",
          to_udp == 409 && !loop_pending(LOOP) && sn.squeezed == 1);
    loop_reset();
}

/**
 * Answer an echo request through the loopback backlog with
 * `netdev_max_backlog` at 0.
 *
 * Linux's process_backlog moves the input queue onto the process queue
 * before it delivers from it, so the request being delivered is not on the
 * input queue that the limit judges, and its reply finds that queue empty
 * and is taken. A second request sent while the first waits is dropped.
 */
static void test_loop_echo_zero(void)
{
    uint8_t request[16] = {8};
    struct ip_softnet sn;
    unsigned sent;

    reset();
    loop_reset();
    netdev_max_backlog = 0;
    echo_back = 1;
    echo_replies = 0;
    sent = ip_tx(net_ip_addr, IP_PROTO_ICMP, request, sizeof(request), IP_TTL_DEFAULT) == 0;
    CHECK("a limit of 0 takes an echo request onto an empty backlog", sent && LOOP->qlen == 1);
    ip_loop_drain_from(IP_LOOP_FROM_TIMER);
    ip_loop_softnet(0, &sn);
    CHECK("and its reply, sent while it is delivered, is taken and delivered",
          echo_replies == 1 && to_icmp == 2 && sn.dropped == 0 && sn.processed == 2 &&
              !loop_pending(LOOP));
    (void)ip_tx(net_ip_addr, IP_PROTO_ICMP, request, sizeof(request), IP_TTL_DEFAULT);
    (void)ip_tx(net_ip_addr, IP_PROTO_ICMP, request, sizeof(request), IP_TTL_DEFAULT);
    CHECK("a second request while one waits is dropped", LOOP->qlen == 1 && ip_loop_dropped() == 1);
    ip_loop_drain_from(IP_LOOP_FROM_TIMER);
    CHECK("and the one taken is answered", echo_replies == 2);
    echo_back = 0;
    netdev_max_backlog = 1000;
    loop_reset();
}

/**
 * End a drain of costly deliveries on time.
 *
 * The drain's time is pit.c's stopwatch over the test's PM timer, which
 * each UDP delivery moves by `udp_cost` counts. As Linux's net_rx_action
 * checks netdev_budget_usecs, the drain ends after the first turn of 64
 * that ends past `netdev_budget_usecs`, counts the squeeze, and marks the
 * rest as the current thread's work (WORK_LOOP), as Linux raises its
 * softirq again. A limit of 0 ends every drain after its first turn, a
 * squeeze even when that turn emptied the backlog, as Linux counts it. A
 * budget of 10 s ends a drain after its second turn of 6.4 s, each longer
 * than the 4.69 s in which the PM timer wraps with no tick between; a
 * stopwatch read once a turn would count 1.7 s of each and deliver all 200
 * datagrams. The rest is delivered by the next drain.
 */
static void test_loop_time(void)
{
    static process_t thread;
    uint8_t payload[16] = {0};
    struct ip_softnet sn;
    unsigned i;

    reset();
    loop_reset();
    cpu_table[0].current = &thread;
    CHECK("pit.c's first tick takes the PM timer as its reference", timer_tick_clock() == 1u);
    netdev_budget_usecs = 1000;
    udp_cost = 358; /* 100 us */
    for (i = 0; i < 200; i++) {
        (void)ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
    }
    thread.work = 0;
    ip_loop_drain_from(IP_LOOP_FROM_TIMER);
    ip_loop_softnet(0, &sn);
    CHECK("a drain of deliveries of 100 us ends after its first turn past 1000 us",
          to_udp == 64 && sn.squeezed == 1 && loop_left() == 136);
    CHECK("and marks the rest as the thread's work", (thread.work & WORK_LOOP) != 0);
    udp_cost = 0;
    thread.work = 0;
    ip_loop_drain_from(IP_LOOP_FROM_CALL);
    ip_loop_softnet(0, &sn);
    CHECK("a drain within its time delivers the rest and counts no squeeze",
          to_udp == 200 && sn.squeezed == 1 && !loop_pending(LOOP) && thread.work == 0);
    netdev_budget_usecs = 0;
    for (i = 0; i < 10; i++) {
        (void)ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
    }
    ip_loop_drain_from(IP_LOOP_FROM_TIMER);
    ip_loop_softnet(0, &sn);
    CHECK("a limit of 0 counts a squeeze after a turn that emptied the backlog",
          to_udp == 210 && sn.squeezed == 2 && !loop_pending(LOOP));
    netdev_budget_usecs = 10000000;
    udp_cost = REF_HZ / 10u; /* 100 ms */
    for (i = 0; i < 200; i++) {
        (void)ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
    }
    thread.work = 0;
    ip_loop_drain_from(IP_LOOP_FROM_TIMER);
    ip_loop_softnet(0, &sn);
    CHECK("a drain of 10 s ends after its second turn of 6.4 s, each past the PM timer's wrap",
          to_udp == 338 && sn.squeezed == 3 && loop_left() == 72 && (thread.work & WORK_LOOP) != 0);
    udp_cost = 0;
    ip_loop_drain_from(IP_LOOP_FROM_CALL);
    ip_loop_softnet(0, &sn);
    CHECK("and the next drain delivers the rest",
          to_udp == 410 && sn.squeezed == 3 && !loop_pending(LOOP));
    netdev_budget_usecs = 2 * 1000000 / TICK_HZ;
    cpu_table[0].current = 0;
    loop_reset();
}

/* What a turn of a wait for the processor that drains does: the turns left
 * before that processor acts, and whether it then delivers what is there one
 * by one or gives the drain up. */
static int other_turns, other_gives_up;

/** The turn of a wait in which the processor that drains may act. */
void smp_service(void)
{
    if (other_turns > 0 && --other_turns == 0) {
        if (other_gives_up) {
            LOOP->draining = 0;
        } else {
            if (loop_take(LOOP)) {
                loop_deliver(LOOP);
            }
            other_turns = 1;
        }
    }
}

/**
 * Check a drain while another processor drains: a timer leaves the backlog to
 * it, and a thread's return waits until it has delivered what is there, or
 * delivers it itself once the other gives the drain up.
 */
static void test_loop_other(void)
{
    uint8_t payload[16] = {0};
    int i;

    reset();
    loop_reset();
    for (i = 0; i < 2; i++) {
        (void)ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
    }
    LOOP->draining = 1;
    CHECK("a timer leaves the backlog to the processor that drains it",
          ip_loop_drain_from(IP_LOOP_FROM_TIMER) == 0 && to_udp == 0);
    other_turns = 3;
    CHECK("a thread's return waits for it to deliver what is there",
          ip_loop_drain_from(IP_LOOP_FROM_CALL) == 0 && to_udp == 2 && LOOP->draining);
    (void)ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
    other_turns = 3;
    other_gives_up = 1;
    CHECK("and delivers what that one leaves", ip_loop_drain_from(IP_LOOP_FROM_CALL) == 1 &&
                                                   to_udp == 3 && !LOOP->draining &&
                                                   !loop_pending(LOOP));
    other_turns = other_gives_up = 0;
    loop_reset();
}

/**
 * A thread that another processor takes over between two sends puts them all on
 * the backlog it began, and its return drains that one, so that what it sent
 * arrives in order. With nothing of its own waiting, its next send goes on the
 * backlog of the processor it runs on by then.
 */
static void test_loop_moved(void)
{
    static process_t thread;
    struct loop_queue *other = &loop_queues[1].q;
    uint8_t payload[16] = {0};
    struct ip_softnet sn;
    unsigned i, in_order = 0;

    reset();
    loop_reset();
    cpu_table[0].current = &thread;
    for (i = 0; i < 3; i++) {
        write16be(payload, (uint16_t)i);
        (void)ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
        cpu_table[0].current = 0;
        cpu_table[1].current = &thread;
        host_cpu = 1;
    }
    CHECK("a thread that moved goes on with the backlog it began",
          LOOP->qlen == 3 && other->qlen == 0 && thread.loop_cpu == 0);
    CHECK("which its return drains on the other processor",
          ip_loop_drain_from(IP_LOOP_FROM_CALL) == 1 && to_udp == 3 && !loop_pending(LOOP));
    ip_loop_softnet(1, &sn);
    CHECK("where the deliveries are counted", sn.processed == 3 && lo_cpus[1].n.packets == 2);
    for (i = 0; i < 3; i++) {
        in_order += udp_seen[i].number == i;
    }
    CHECK("in the order sent", in_order == 3);
    thread.work = 0;
    (void)ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
    CHECK("and its next send goes on the backlog of the processor it is on",
          LOOP->qlen == 0 && other->qlen == 1 && thread.loop_cpu == 1);
    CHECK("which its return drains",
          ip_loop_drain_from(IP_LOOP_FROM_CALL) == 1 && to_udp == 4 && !loop_pending(other));
    other->armed = 0;
    (void)hrtimer_cancel(&other->timer);
    cpu_table[1].current = 0;
    host_cpu = 0;
    loop_reset();
}

/**
 * The backlog's own timer: a datagram put on the backlog is delivered at the
 * next tick when nobody has by then, and so is what a drain's budget left.
 * The timer runs once for a tick's datagrams and stops with the backlog
 * empty. What it finds with every processor halted in an idle wait it counts
 * as left for it (`ip_loop_left_idle`), and nothing else.
 */
static void test_loop_timer(void)
{
    uint8_t payload[16] = {0};
    unsigned i;

    reset();
    loop_reset();
    LOOP->left_idle = 0;
    kernel_ticks++;
    (void)hrtimers_pass();
    CHECK("an empty backlog waits for no timer", hrtimer_left(&LOOP->timer) == -1);
    for (i = 0; i < 2; i++) {
        (void)ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
    }
    CHECK("two datagrams wait for the next tick", hrtimer_left(&LOOP->timer) == TICK_NS);
    kernel_ticks++;
    CHECK("and one run of the timer delivers them",
          hrtimers_pass() == 1 && to_udp == 2 && !loop_pending(LOOP));
    CHECK("which counts none of a busy machine's and stops",
          ip_loop_left_idle() == 0 && hrtimer_left(&LOOP->timer) == -1);
    all_idle = 1;
    for (i = 0; i < 2; i++) {
        (void)ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
    }
    kernel_ticks++;
    (void)hrtimers_pass();
    CHECK("it counts the two an idle machine left", ip_loop_left_idle() == 2 && to_udp == 4);
    (void)ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
    ip_loop_drain_from(IP_LOOP_FROM_IDLE);
    kernel_ticks++;
    (void)hrtimers_pass();
    CHECK("and none the idle wait delivered", ip_loop_left_idle() == 2 && to_udp == 5);
    all_idle = 0;
    netdev_budget = 64;
    for (i = 0; i < 100; i++) {
        (void)ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
    }
    kernel_ticks++;
    (void)hrtimers_pass();
    CHECK("what a budget left waits for the next tick",
          to_udp == 5 + 64 && loop_left() == 36 && hrtimer_left(&LOOP->timer) == TICK_NS);
    kernel_ticks++;
    (void)hrtimers_pass();
    CHECK("which delivers it", to_udp == 105 && !loop_pending(LOOP));
    netdev_budget = 300;
    loop_reset();
}

/**
 * A datagram up to `lo`'s MTU goes round the loopback backlog whole and is
 * delivered whole, and its block of the heap is freed once it is.
 */
static void test_loop_big(void)
{
    static uint8_t payload[65507 + 8];

    reset();
    loop_reset();
    write16be(payload, 0xBEEF);
    CHECK("the largest UDP datagram to this machine goes onto the backlog whole",
          ip_tx(net_ip_addr, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT) == 0 &&
              LOOP->qlen == 1 && LOOP->first->len == 65535u);
    ip_loop_drain_from(IP_LOOP_FROM_TIMER);
    CHECK("and is delivered whole",
          to_udp == 1 && udp_seen[0].number == 0xBEEF && udp_seen[0].len == sizeof(payload));
    CHECK("and its block is freed", LOOP->first == 0 && !loop_pending(LOOP));
    loop_reset();
}

/** Run the rows of the loopback backlog. */
static void test_loops(void)
{
    test_loop_full();
    test_loop_budget();
    test_loop_echo_zero();
    test_loop_time();
    test_loop_other();
    test_loop_moved();
    test_loop_timer();
    test_loop_big();
}

/**
 * Send broadcasts on a machine with two cards.
 *
 * A subnet's broadcast leaves by the card on that subnet, with that card's
 * address as its source, since that is the only address its answers can come
 * back to; the limited broadcast, which names no card, leaves by the first.
 * Both go to the all-ones hardware address without asking ARP. A second card
 * masked /1 has 255.255.255.255 as its subnet's broadcast address, and the
 * limited broadcast still leaves by the first card.
 */
static void test_broadcast_iface(void)
{
    static const uint8_t payload[8];
    static const struct {
        uint32_t dst;
        struct netdev *card;
        const char *what;
    } rows[] = {
        {0xC0A807FFu, &second_iface, "the second card's subnet broadcast leaves by that card"},
        {0x0A0002FFu, &the_iface, "the first card's subnet broadcast leaves by that card"},
        {0xFFFFFFFFu, &the_iface, "the limited broadcast leaves by the first card"},
    };
    unsigned r;

    reset();
    second_iface = the_iface;
    second_iface.name[3] = '1';
    second_iface.index = 2;
    second_iface.mac[5] = 0x57;
    second_iface.ip = 0xC0A8070Au;
    second_iface.gateway = 0;
    ifaces = 2;
    tx_answer = NETDEV_TX_OK;
    for (r = 0; r < sizeof(rows) / sizeof(rows[0]); r++) {
        int rc;

        tx_frames = arp_queries = 0;
        tx_card = 0;
        rc = ip_tx(rows[r].dst, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT);
        CHECK(rows[r].what, rc == 0 && tx_frames == 1 && tx_card == rows[r].card);
        CHECK("with the source address of the card it leaves by",
              read32be(tx_frame + 14 + 12) == rows[r].card->ip);
        CHECK("to the all-ones hardware address, without ARP",
              tx_frame[0] == 0xFF && tx_frame[5] == 0xFF && arp_queries == 0);
    }
    NETDEV_ADDR4(&second_iface, 0).given_broadcast = 1;
    NETDEV_ADDR4(&second_iface, 0).broadcast = 0xc0000260u;
    CHECK("a configured broadcast leaves by its owning interface",
          ip_tx(0xc0000260u, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT) == 0 &&
              tx_card == &second_iface);
    second_iface.mask = 0x80000000u;
    tx_frames = arp_queries = 0;
    tx_card = 0;
    CHECK("the limited broadcast leaves by the first card beside a card masked /1",
          ip_tx(0xFFFFFFFFu, IP_PROTO_UDP, payload, sizeof(payload), IP_TTL_DEFAULT) == 0 &&
              tx_frames == 1 && tx_card == &the_iface);
    ifaces = 1;
}

/** The rows of a datagram held for its next hop: found, never found, and
 * one too many. */
static void test_tx_holds(void)
{
    test_tx_hold();
    test_tx_hold_fails();
    test_tx_hold_full();
}

/**
 * Run the send rows, then the receive rows, each frame built here:
 *
 *   * a whole UDP datagram reaches the port layer, the packet sockets and the
 *     raw layer, and nothing else;
 *   * a frame shorter than an Ethernet header is dropped, and one that is only
 *     the header reaches no IP parser but is still offered to the packet
 *     sockets, which exist to see what the IP layer drops, every reply a DHCP
 *     client is waiting for among them;
 *   * an interface that is down delivers nothing;
 *   * an IPv4 header with a version other than 4, a header length below the
 *     minimum or past the frame, a total length past the frame or below the
 *     header, or a checksum that does not sum is dropped;
 *   * a fragment is held until its datagram is whole, which is then delivered
 *     once, with the reassembly counted; fragments that overlap give the
 *     datagram up; a datagram addressed elsewhere is not delivered;
 *   * ICMP and TCP reach their own parsers and the raw layer; an EtherType with
 *     no parser reaches none; and ARP reaches the ARP parser.
 *
 * Returns 0 when every check passes and 1 otherwise.
 */
extern unsigned long kheap_host_largest;
extern long kheap_host_blocks;

/* The block a frame lay in when the bridge of `test_handed` passed it on, and
 * what the backlog answered. */
static const void *passed_block;
static int passed_rc;
static const uint8_t udp_whole[40000];

/** The bridge's receive: pass each frame on to the second card. */
static void pass_on(struct netdev *nd, struct netdev *port, const uint8_t *frame, uint16_t len)
{
    (void)nd;
    (void)port;
    passed_block = ip_tx_here()->rx.in.mem;
    passed_rc = ip_loop_put_frame(&second_iface, frame, len);
}

/** Put on the backlog, as a veth's send does, a frame of UDP for `the_iface`
 * with `len` bytes of payload at `off` of a datagram, `more` of which follow
 * it, to 10.0.2.`host`. Returns its block. */
static void *handed_put(unsigned host, unsigned off, unsigned len, int more)
{
    static uint8_t f[1514];
    unsigned n = build_eth(f, 0x0800), i;
    uint8_t *ip = f + n;

    memcpy(f, the_iface.mac, 6);
    n += build_ip(ip, IP_PROTO_UDP, len);
    ip[4] = 0x77;
    ip[6] = (uint8_t)((more ? 0x20u : 0u) | off / 8 >> 8);
    ip[7] = (uint8_t)(off / 8);
    ip[19] = (uint8_t)host;
    restamp(ip);
    for (i = 0; i < len; i++) {
        f[n + i] = (uint8_t)((off + i) * 7);
    }
    CHECK("a veth's frame goes on the backlog",
          ip_loop_put_frame(&the_iface, f, (uint32_t)(n + len)) == 0);
    return LOOP->last;
}

/** Whether the `len` bytes at `p` are those `handed_put` wrote from `off`. */
static int handed_bytes(const uint8_t *p, unsigned off, unsigned len)
{
    unsigned i;

    for (i = 0; i < len && p[i] == (uint8_t)((off + i) * 7); i++) {
    }
    return i == len;
}

/** Drain the backlog while the heap gives no block of more than `largest`
 * bytes. */
static void handed_drain(unsigned long largest)
{
    kheap_host_largest = largest;
    ip_loop_drain_from(IP_LOOP_FROM_TIMER);
    kheap_host_largest = 0;
}

/** Let the timers of the network run at the next tick, while the heap gives no
 * block of more than `largest` bytes. */
static void handed_tick(unsigned long largest)
{
    kernel_ticks++;
    kheap_host_largest = largest;
    (void)svc_timers_pass();
    kheap_host_largest = 0;
}

/** Begin a row of `test_handed`: no packet anywhere, and two cards up. Returns
 * the blocks of the heap in use. */
static long handed_begin(void)
{
    reset();
    loop_reset();
    ip_hold_forget(0);
    second_iface.index = 2;
    second_iface.up = 1;
    second_iface.mtu = 1500;
    second_iface.rx_packets = 0;
    arp_known = 0;
    tx_answer = NETDEV_TX_OK;
    tx_frames = 0;
    tx_whole_bytes = 0;
    return kheap_host_blocks;
}

/** A frame that a bridge passes on, and datagrams that their socket keeps. */
static void test_handed_kept(void)
{
    static const struct netdev_link_kind kind = {.port_rx = pass_on};
    static struct netdev bridge = {.name = "br0", .index = 3, .up = 1, .link_kind = &kind};
    long blocks = handed_begin();
    void *block;

    the_iface.master = &bridge;
    block = handed_put(15, 0, 600, 0);
    handed_drain(1);
    the_iface.master = 0;
    CHECK("a bridge passes a frame on in its own block",
          passed_block == block && passed_rc == 0 && second_iface.rx_packets == 1);
    CHECK("which reaches the port layer, and is freed",
          to_udp == 1 && udp_seen[0].len == 600 && kheap_host_blocks == blocks);

    udp_keeps = 1;
    block = handed_put(15, 0, 600, 0);
    handed_drain(1);
    CHECK("a socket keeps the block its datagram came in",
          to_udp == 2 && udp_kept == block && kheap_host_blocks == blocks + 1 &&
              handed_bytes(udp_kept_ip + 20, 0, 600));
    kfree(udp_kept);
    CHECK("and so for one the machine sends itself",
          ip_tx(net_ip_addr, IP_PROTO_UDP, udp_whole, 40000, IP_TTL_DEFAULT) == 0);
    block = LOOP->last;
    handed_drain(1);
    CHECK("however long", to_udp == 3 && udp_kept == block && udp_seen[2].len == 40000);
    kfree(udp_kept);
    udp_keeps = 0;
}

/** A datagram forwarded that waits for ARP. */
static void test_handed_forward(const uint8_t *mac)
{
    long blocks = handed_begin();

    forwarding = 1;
    (void)handed_put(99, 0, 600, 0);
    handed_drain(1);
    CHECK("a datagram forwarded waits for ARP in the block it came in",
          tx_frames == 0 && ip_tx_here()->rx.spare.mem == 0 && kheap_host_blocks == blocks + 1);
    ip_hold_resolved(&the_iface, 0x0A000263u, mac);
    CHECK("and leaves whole", tx_frames == 1 && tx_len == 14 + 20 + 600 &&
                                  handed_bytes(tx_whole, 0, 600) && kheap_host_blocks == blocks);
    forwarding = 0;
}

/** A datagram of `len` bytes by a veth, whose peer's address comes while there
 * is no memory: `what` says where it goes on. */
static void test_handed_held(const uint8_t *mac, uint16_t len, const char *what)
{
    long blocks = handed_begin();

    second_iface.ip = 0x0A000263u;
    CHECK("a datagram by a veth waits for its peer's address",
          ip_tx(second_iface.ip, IP_PROTO_UDP, udp_whole, len, IP_TTL_DEFAULT) == 0 &&
              LOOP->qlen == 0);
    tx_peer = &second_iface;
    kheap_host_largest = 1;
    ip_hold_resolved(&the_iface, second_iface.ip, mac);
    kheap_host_largest = 0;
    tx_peer = 0;
    CHECK(what, tx_frames == FRAGMENTS(len) && LOOP->qlen == tx_frames &&
                    kheap_host_blocks == blocks + (long)tx_frames);
    ifaces = 2;
    the_iface.ip = 0; /* the sender is another machine to the peer */
    handed_drain(0);
    the_iface.ip = net_ip_addr;
    CHECK("which are freed once it is received",
          to_udp == 1 && udp_seen[0].len == len && kheap_host_blocks == blocks);
    second_iface.ip = 0;
    ifaces = 1;
}

/** Fragments, each kept in its block, and the datagram they make, which needs a
 * block of its own and waits for it with the fragments held. */
static void test_handed_fragments(void)
{
    long blocks = handed_begin();

    net_mib.ip_reasm_oks = net_mib.ip_reasm_timeout = net_mib.ip_in_discards = 0;
    udp_ifindex = 0;
    udp_keeps = 1;
    (void)handed_put(15, 0, 800, 1);
    (void)handed_put(15, 800, 800, 0);
    handed_drain(64);
    CHECK("fragments are held in the blocks they came in",
          ip_frag_mem >= 1600 && net_mib.ip_in_discards == 0 && kheap_host_blocks == blocks + 3);
    CHECK("and a whole datagram that no memory holds asks for the next tick",
          to_udp == 0 && svc_timer_left(&ip_frag_timer) == 1);
    handed_tick(64);
    CHECK("and for the one after", to_udp == 0 && svc_timer_left(&ip_frag_timer) == 1);
    handed_tick(0);
    CHECK("then it is delivered, as received by its interface",
          to_udp == 1 && udp_seen[0].len == 1600 && udp_ifindex == the_iface.index &&
              net_mib.ip_reasm_oks == 1 && udp_kept && handed_bytes(udp_kept_ip + 20, 0, 1600));
    CHECK("in one block, with those of its fragments freed",
          ip_frag_mem == 0 && kheap_host_blocks == blocks + 1);
    kfree(udp_kept);
    udp_keeps = 0;

    (void)handed_put(15, 0, 800, 1);
    (void)handed_put(15, 800, 800, 0);
    handed_drain(64);
    kernel_ticks += (uint64_t)IP_FRAG_TIMEOUT_SECONDS * TICK_HZ;
    handed_tick(64);
    CHECK("one that no memory holds until its time is out is given up",
          to_udp == 1 && net_mib.ip_reasm_timeout == 1 && ip_frag_mem == 0 &&
              kheap_host_blocks == blocks);
}

/**
 * Check `ip_checksum` against the sum of RFC 1071 taken a word of 16 bits at a
 * time, over every length up to 200 and one of a full segment, from every
 * alignment of eight, for bytes of no pattern and for all ones, whose every
 * addition carries.
 */
static void test_checksum(void)
{
    static uint8_t bytes[2048];
    unsigned kind, at, len, i, bad = 0;
    uint32_t next = 1;

    for (kind = 0; kind < 2; kind++) {
        for (i = 0; i < sizeof(bytes); i++) {
            next = next * 1103515245u + 12345u;
            bytes[i] = (uint8_t)(kind ? 0xFF : next >> 16);
        }
        for (at = 0; at < 8; at++) {
            for (len = 0; len <= 201; len++) {
                unsigned n = len == 201 ? 1481 : len;
                const uint8_t *p = bytes + at;
                uint32_t sum = 0;

                for (i = 0; i + 1 < n; i += 2) {
                    sum += (uint32_t)p[i] << 8 | p[i + 1];
                }
                sum += i < n ? (uint32_t)p[i] << 8 : 0;
                while (sum >> 16) {
                    sum = (sum & 0xFFFFu) + (sum >> 16);
                }
                bad += ip_checksum(p, (uint16_t)n) != (uint16_t)~sum;
            }
        }
    }
    CHECK("the checksum is RFC 1071's at every length and alignment", bad == 0);
}

/** Count a datagram at a hook, and let it go on. */
static int pass_hook(void *priv, struct net_pkt *pkt, int point)
{
    (void)priv;
    pass_saw(point == NET_HOOK_PRE_ROUTING ? PASS_PRE : PASS_IN, pkt->data, pkt->len, 14);
    return NET_ACCEPT;
}

/** Count a frame a bridge's port received. */
static void pass_bridge(struct netdev *nd, struct netdev *port, const uint8_t *frame, uint16_t len)
{
    (void)nd;
    (void)port;
    pass_saw(PASS_BRIDGE, frame, len, 0);
}

/**
 * Deliver three full segments of a stream, which TCP may join, in one pass of a
 * driver: the packet sockets, the hooks nftables and the tracking use, a bridge
 * and the forwarding have each frame when it comes and as it was on the wire,
 * and TCP each segment. A hook once registered stays, so it runs late.
 */
static void test_pass(void)
{
    static struct net_hook_ops pre = {pass_hook, NULL, NET_HOOK_IPV4, NET_HOOK_PRE_ROUTING,
                                      0,         NULL};
    static struct net_hook_ops in = {pass_hook, NULL, NET_HOOK_IPV4, NET_HOOK_LOCAL_IN, 0, NULL};
    static const struct netdev_link_kind kind = {.port_rx = pass_bridge};
    static struct netdev bridge = {.name = "br0", .index = 3, .up = 1, .link_kind = &kind};
    static const char *const ways[] = {"to TCP", "to a bridge", "forwarded"};
    static uint8_t f[1514];
    unsigned way, i, k, n;

    reset();
    net_hook_register(&pre);
    net_hook_register(&in);
    arp_known = 1;
    tx_answer = NETDEV_TX_OK;
    for (way = 0; way < 3; way++) {
        unsigned whole = 0;

        memset(pass_seen, 0, sizeof(pass_seen));
        tx_frames = 0;
        forwarding = way == 2;
        the_iface.master = way == 1 ? &bridge : 0;
        ethernet_rx_begin();
        for (k = 0; k < 3; k++) {
            n = build_eth(f, 0x0800);
            memcpy(f, the_iface.mac, 6);
            n += build_ip(f + n, IP_PROTO_TCP, 1480);
            f[14 + 19] = way == 2 ? 99 : 15;
            restamp(f + 14);
            for (i = 0; i < 1480; i++) {
                f[n + i] = (uint8_t)(k + i * 7u);
            }
            pass_frame = f;
            pass_len = n + 1480;
            tx_len = 0;
            deliver(f, pass_len);
            whole += pass_seen[PASS_PACKET] == k + 1 &&
                     pass_seen[PASS_PRE] == (way == 1 ? 0 : k + 1) &&
                     pass_seen[PASS_IN] == (way == 0 ? k + 1 : 0) &&
                     pass_seen[PASS_TCP] == (way == 0 ? k + 1 : 0) &&
                     pass_seen[PASS_BRIDGE] == (way == 1 ? k + 1 : 0) &&
                     tx_frames == (way == 2 ? k + 1 : 0) &&
                     (way != 2 || (tx_len == pass_len && memcmp(tx_whole, f + 34, 1480) == 0));
        }
        ethernet_rx_end();
        if (whole != 3) {
            dprintf(2, "  FAIL: %u of 3 frames of a pass seen as on the wire, %s\n", whole,
                    ways[way]);
            fails++;
        }
    }
    pass_frame = 0;
    the_iface.master = 0;
    forwarding = 0;
    arp_known = 0;
}

/** Deliver packets while the heap refuses their copies: each is kept in the
 * block it came in (core/rxblock.h), which is freed once. */
static void test_handed(void)
{
    static const uint8_t mac[6] = {0x02, 0x22, 0x33, 0x44, 0x55, 0x66};

    test_handed_kept();
    test_handed_forward(mac);
    test_handed_held(mac, 600, "and with no memory goes on the backlog in its own block");
    test_handed_held(mac, 5000, "or in the blocks set aside for its fragments");
    test_handed_fragments();
    loop_reset();
}

int main(void)
{
    uint8_t f[256];
    unsigned n;
    int i;

    ip_loop_init();
    test_tx_mtu();
    test_tx_link_down();
    test_tx_errors();
    test_tx_holds();
    test_tx_hold_fragments();
    test_tx_hold_mtu_falls();
    test_loops();
    test_broadcast_iface();

    reset();
    n = build_eth(f, 0x0800);
    n += build_ip(f + n, 17, 8);
    deliver(f, n + 8);
    CHECK("a whole UDP datagram reaches the port layer", to_udp == 1);
    CHECK("and the packet sockets", to_packet == 1);
    CHECK("and the raw layer", to_raw == 1);
    CHECK("and nothing else", to_tcp == 0 && to_icmp == 0);

    reset();
    deliver(f, 13);
    CHECK("a frame shorter than an Ethernet header is dropped", to_packet == 0 && to_udp == 0);
    reset();
    n = build_eth(f, 0x0800);
    deliver(f, n);
    CHECK("a frame that is only an Ethernet header reaches no IP parser",
          to_udp == 0 && to_tcp == 0 && to_icmp == 0 && to_raw == 0);
    CHECK("but the packet sockets are still offered it", to_packet == 1);

    reset();
    the_iface.up = 0; /* the flag the receive path reads is the interface's */
    n = build_eth(f, 0x0800);
    n += build_ip(f + n, 17, 8);
    deliver(f, n + 8);
    CHECK("an interface that is down delivers nothing", to_udp == 0);

    reset();
    n = build_eth(f, 0x0800);
    build_ip(f + n, 17, 8);
    f[n] = 0x65; /* version 6 */
    restamp(f + n);
    deliver(f, n + 28);
    CHECK("a version that is not 4 is dropped", to_udp == 0);

    reset();
    n = build_eth(f, 0x0800);
    build_ip(f + n, 17, 8);
    f[n] = 0x44; /* header length 4 words, below the minimum */
    restamp(f + n);
    deliver(f, n + 28);
    CHECK("a header length below the minimum is dropped", to_udp == 0);

    reset();
    n = build_eth(f, 0x0800);
    build_ip(f + n, 17, 8);
    f[n] = 0x4F; /* 15 words of header, past the end of this frame */
    f[n + 10] = 0;
    f[n + 11] = 0;
    deliver(f, n + 28);
    CHECK("a header length past the end of the frame is dropped", to_udp == 0);

    reset();
    n = build_eth(f, 0x0800);
    build_ip(f + n, 17, 8);
    f[n + 2] = 0xFF; /* a total length far past the frame */
    f[n + 3] = 0xFF;
    restamp(f + n);
    deliver(f, n + 28);
    CHECK("a total length past the frame is dropped", to_udp == 0);

    reset();
    n = build_eth(f, 0x0800);
    build_ip(f + n, 17, 8);
    f[n + 2] = 0;
    f[n + 3] = 10; /* a total length below the header */
    restamp(f + n);
    deliver(f, n + 28);
    CHECK("a total length below the header is dropped", to_udp == 0);

    reset();
    n = build_eth(f, 0x0800);
    build_ip(f + n, 17, 8);
    f[n + 10] ^= 0xFF; /* a checksum that does not sum */
    deliver(f, n + 28);
    CHECK("a header whose checksum does not sum is dropped", to_udp == 0);

    reset();
    net_mib.ip_reasm_reqds = net_mib.ip_reasm_oks = net_mib.ip_reasm_fails = 0;
    net_mib.ip_reasm_timeout = 0;
    n = build_eth(f, 0x0800);
    build_ip(f + n, 17, 8);
    f[n + 4] = 0x12; /* identification 0x1234 */
    f[n + 5] = 0x34;
    f[n + 6] = 0x20; /* more fragments */
    restamp(f + n);
    deliver(f, n + 28);
    CHECK("a fragment is not delivered as a whole datagram", to_udp == 0 && to_raw == 0);
    build_ip(f + n, 17, 8);
    f[n + 4] = 0x12;
    f[n + 5] = 0x34;
    f[n + 7] = 1; /* offset 8 bytes, the last fragment */
    restamp(f + n);
    deliver(f, n + 28);
    CHECK("the fragment that completes it delivers the datagram, whole, once",
          to_udp == 1 && to_raw == 1 && udp_seen[0].len == 16 && net_mib.ip_reasm_oks == 1 &&
              net_mib.ip_reasm_reqds == 2);

    reset();
    n = build_eth(f, 0x0800);
    build_ip(f + n, 17, 16);
    f[n + 4] = 0x56; /* identification 0x5678 */
    f[n + 6] = 0x20;
    restamp(f + n);
    deliver(f, n + 36);
    build_ip(f + n, 17, 16);
    f[n + 4] = 0x56;
    f[n + 7] = 1; /* offset 8, over the first fragment's last 8 bytes */
    restamp(f + n);
    deliver(f, n + 36);
    CHECK("fragments that overlap give the datagram up",
          to_udp == 0 && net_mib.ip_reasm_fails == 1);
    kernel_ticks += (uint64_t)IP_FRAG_TIMEOUT_SECONDS * TICK_HZ + 1u;
    CHECK("the reassembly's timer is due", svc_timer_left(&ip_frag_timer) == 0);
    (void)svc_timers_pass();
    CHECK("and is not started again", svc_timer_left(&ip_frag_timer) == -1);
    for (i = 0; i < IP_FRAG_QUEUES && !ip_frag_queues[i].used; i++) {
    }
    CHECK("and its queue is freed, uncounted, when its time is out",
          ip_frag_mem == 0 && i == IP_FRAG_QUEUES && net_mib.ip_reasm_timeout == 0);

    reset();
    n = build_eth(f, 0x0800);
    build_ip(f + n, 17, 8);
    f[n + 19] = 200; /* a destination this machine does not have */
    restamp(f + n);
    deliver(f, n + 28);
    CHECK("a datagram addressed elsewhere is not delivered", to_udp == 0);

    reset();
    n = build_eth(f, 0x0800);
    n += build_ip(f + n, 1, 8);
    deliver(f, n + 8);
    CHECK("ICMP reaches the ICMP parser", to_icmp == 1 && to_udp == 0);
    CHECK("and the raw layer sees it", to_raw == 1);
    reset();
    n = build_eth(f, 0x0800);
    n += build_ip(f + n, 6, 8);
    deliver(f, n + 8);
    CHECK("TCP reaches the TCP parser", to_tcp == 1 && to_udp == 0);
    CHECK("and the raw layer sees it too", to_raw == 1);

    reset();
    n = build_eth(f, 0x88B5);
    deliver(f, n + 20);
    CHECK("an unknown ethertype reaches no parser",
          to_udp == 0 && to_tcp == 0 && to_icmp == 0 && to_arp == 0 && to_ip6 == 0);

    reset();
    n = build_eth(f, 0x86DD);
    deliver(f, n + 40);
    CHECK("IPv6 reaches the IPv6 layer and the packet sockets", to_ip6 == 1 && to_packet == 1);

    reset();
    n = build_eth(f, 0x0806);
    deliver(f, n + 28);
    CHECK("ARP reaches the ARP parser", to_arp == 1);

    test_tx_refused();
    test_source_on();
    test_tx_group_lo();
    test_tx_group_ttl0();
    test_handed();
    test_pass();
    test_checksum();

    if (fails == 0) {
        printf("packet_hosttest: PASS\n");
    }
    return fails != 0;
}
