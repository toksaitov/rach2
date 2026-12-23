/*
 * net_core.c: the network stack's bring-up and boot report, the big-endian
 * field helpers of byteorder.h, and the network lock, as net.h describes
 * them.
 */

#include "../../arch/arch.h"
#include "../../lib/kirq.h"
#include "../../lib/spinlock.h"
#include "../../panic.h"
#include "../../proc/percpu.h"
#include "../../proc/smp.h"
#include "../../klog.h"
#include "../../lib/kerrno.h"
#include "../net.h"
#include "byteorder.h"
#include "../driver/netdev.h"
#include "../netconsole.h"
#include "../netconf.h"
#include "../ip/ip.h"
#include "../ip6/nd6.h"
#include "../tcp/tcp.h"
#include "../socket/socket.h"
#include "../../serial.h"

/* The first interface's station address, which netdev_probe copies in. */
uint8_t net_mac[6] = {0, 0, 0, 0, 0, 0};

struct net_mib net_mib;

uint32_t net_port_range = NET_PORT_RANGE_DEFAULT;

int net_port_range_set(int low, int high)
{
    static int parity_logged;

    if (high < low || low < (int)NET_PORT_UNPRIVILEGED || high > 65535) {
        return -EINVAL;
    }
    if (!((low ^ high) & 1) && !parity_logged) {
        parity_logged = 1;
        klog(KLOG_ERR, "net", "ip_local_port_range: prefer different parity for start/end values");
    }
    net_port_range = ((uint32_t)high << 16) | (uint32_t)low;
    return 0;
}

uint16_t read16be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

uint32_t read32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

void write16be(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)(value & 0xFF);
}

void write32be(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)(value & 0xFF);
}

/**
 * The TCP and socket lists are emptied before the probe, so that they are
 * ready before a card can deliver its first frame; ARP, IP, ICMP and UDP
 * keep their state in statics that start zeroed. Which cards come up is the
 * driver table's (`netdev_probe`). The boot line's address was read before
 * there was an interface to put it on, so it is published once the probe
 * has brought one up (`netconf_publish`), and the `rach2.ifaddr=` entries
 * are applied after it (`netconf_apply_by_mac`). Neighbour discovery
 * draws its key before any card comes up (`nd6_init`). Each card the probe
 * left up then takes its IPv6 link-local address and starts neighbour
 * discovery (`netconf_set_up`).
 */
int init_network(void)
{
    int i;

    tcp_init();
    socket_init();
    nd6_init();

    if (!netdev_probe()) {
        return 0;
    }
    netconf_publish();
    netconf_apply_by_mac();
    for (i = 0; i < netdev_count(); i++) {
        netconf_set_up(netdev_at(i), 1);
    }

    return 1;
}

const char *net_status(void)
{
    return netdev_name(netdev_first());
}

const char *net_error(void)
{
    return netdev_error();
}

/**
 * Each card's lines begin with its interface's name: its driver and station
 * address, the lines its driver writes about the card (`netdev_print_info`),
 * and its IPv4 configuration. Netconsole's state comes last.
 */
void net_print_info(void)
{
    char addr[16], gw[16];
    int i;

    for (i = 0; i < netdev_count(); i++) {
        struct netdev *nd = netdev_at(i);

        klog(KLOG_INFO, "net", "%s: %s, station %X%X:%X%X:%X%X:%X%X:%X%X:%X%X", nd->name,
             netdev_name(nd), (unsigned)(nd->mac[0] >> 4), (unsigned)(nd->mac[0] & 0xF),
             (unsigned)(nd->mac[1] >> 4), (unsigned)(nd->mac[1] & 0xF), (unsigned)(nd->mac[2] >> 4),
             (unsigned)(nd->mac[2] & 0xF), (unsigned)(nd->mac[3] >> 4),
             (unsigned)(nd->mac[3] & 0xF), (unsigned)(nd->mac[4] >> 4),
             (unsigned)(nd->mac[4] & 0xF), (unsigned)(nd->mac[5] >> 4),
             (unsigned)(nd->mac[5] & 0xF));
        netdev_print_info(nd);
        if (nd->ip == 0) {
            klog(KLOG_INFO, "net", "%s: no address", nd->name);
            continue;
        }
        netconf_format(nd->ip, addr);
        if (nd->gateway != 0) {
            netconf_format(nd->gateway, gw);
            klog(KLOG_INFO, "net", "%s: IPv4 %s/%d, gateway %s", nd->name, addr,
                 netconf_prefix_of(nd->mask), gw);
        } else {
            klog(KLOG_INFO, "net", "%s: IPv4 %s/%d, no gateway: this subnet only", nd->name, addr,
                 netconf_prefix_of(nd->mask));
        }
    }
    netconsole_print_info();
}

/* `net_lock`'s lock. The depth of its brackets on a processor is in the
 * processor's record (percpu.h), and the lock is taken by the first of them
 * and given back at the end of that one. */
static struct spinlock net_stack = SPINLOCK_INIT_NAMED("net_lock");

/** In a panic the processor that panicked runs alone, and the one that has the
 * lock may be stopped, so the bracket is then no more than its depth. */
uint32_t net_lock(void)
{
    uint32_t flags = kirq_save();

    if (this_cpu()->net_depth++ == 0 && !k_panicking()) {
        spin_lock(&net_stack);
    }
    return flags;
}

int net_trylock(uint32_t *flags)
{
    *flags = kirq_save();
    if (this_cpu()->net_depth == 0 && !k_panicking() && !spin_trylock(&net_stack)) {
        kirq_restore(*flags);
        return 0;
    }
    this_cpu()->net_depth++;
    return 1;
}

void net_unlock(uint32_t flags)
{
    if (--this_cpu()->net_depth == 0 && !k_panicking()) {
        spin_unlock(&net_stack);
    }
    kirq_restore(flags);
}

int net_lock_held(void)
{
    uint32_t flags = kirq_save();
    int held = this_cpu()->net_depth > 0;

    kirq_restore(flags);
    return held;
}

#ifdef RACH2_LOCKDEP
void net_assert_held(void)
{
    if (!net_lock_held()) {
        k_panic("net: a caller without net_lock");
    }
}
#endif

/** The wait for the lock is as long as another processor's bracket, which
 * does not sleep, so the work runs at its time and never tries again later, as
 * `bkl_timer_event` must. */
void net_timer_event(struct hrtimer *timer)
{
    struct bkl_timer *t = rb_entry(timer, struct bkl_timer, timer);
    uint64_t start = arch_cycles();
    uint32_t flags = net_lock();

    bkl_timer_work(t);
    net_unlock(flags);
    if (ip_loop_pending()) {
        ip_loop_drain();
    }
    (void)bkl_tick_charge(t->row, start);
}
