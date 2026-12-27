/*
 * net_core.c: the network stack's bring-up and boot report, the big-endian
 * field helpers of byteorder.h, and the network lock, as net.h describes
 * them.
 */

#include "../../arch/arch.h"
#include "../../lib/kirq.h"
#include "../../lib/spinlock.h"
#include "../../mm/paging.h"
#include "../../panic.h"
#include "../../proc/mutex.h"
#include "../../proc/percpu.h"
#include "../../fs/fowner.h"
#include "../../klog.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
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

union net_mib_cpu net_mib_cpus[NR_CPUS] __attribute__((aligned(64)));

void net_counts_add(uint32_t *to, const uint32_t *from, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n; i++) {
        to[i] += from[i];
    }
}

void net_mib_read(struct net_counts *sum)
{
    int cpu;

    k_memset(sum, 0, sizeof(*sum));
    for (cpu = 0; cpu < NR_CPUS; cpu++) {
        net_counts_add((uint32_t *)sum, (const uint32_t *)&net_mib_cpus[cpu].mib,
                       sizeof(*sum) / sizeof(uint32_t));
    }
}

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
 * The TCP and socket lists are emptied before the probe, so that they are ready
 * before a card can deliver its first frame, and the sizes of TCP's buffers set
 * from the memory the heap can take them from; ARP, IP, ICMP and UDP keep their
 * state in statics that start zeroed. Which cards come up is the driver table's
 * (`netdev_probe`). The boot line's address was read before there was an
 * interface to put it on, so it is published once the probe has brought one up
 * (`netconf_publish`), and the `rach2.ifaddr=` entries are applied after it
 * (`netconf_apply_by_mac`). Neighbour discovery draws its key before any card
 * comes up (`nd6_init`). Each card the probe left up then takes its IPv6
 * link-local address and starts neighbour discovery (`netconf_set_up`).
 */
int init_network(void)
{
    size_t heap = KVA_HEAP_SIZE / PAGE_SIZE, frames = frame_total_count();
    int i, found;

    ip_loop_init();
    tcp_init();
    tcp_mem_init((uint32_t)(frames < heap ? frames : heap));
    socket_init();
    nd6_init();

    net_config_lock();
    found = netdev_probe();
    if (found) {
        netconf_publish();
        netconf_apply_by_mac();
        for (i = 0; i < netdev_count(); i++) {
            netconf_set_up(netdev_at(i), 1);
        }
    }
    net_config_unlock();
    return found;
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

/* The configuration's lock, Linux's `rtnl_mutex` (net/core/rtnetlink.c). */
#ifdef RACH2_LOCKDEP
static struct mutex config_lock = {0, -1, 0, {0}, LOCKDEP_MAP_STATIC("net_config")};
#else
static struct mutex config_lock = {0, -1, 0, {0}};
#endif

void net_config_lock(void)
{
    mutex_lock(&config_lock);
}

int net_config_trylock(void)
{
    return mutex_trylock(&config_lock);
}

void net_config_unlock(void)
{
    mutex_unlock(&config_lock);
}

#ifdef RACH2_LOCKDEP
void net_assert_config(void)
{
    if (!mutex_held(&config_lock) && !k_panicking()) {
        k_panic("net: a change of the configuration without its lock");
    }
}
#endif

/* A processor's own lock of the stack, which its `net_enter` takes, on a cache
 * line of its own, and whether the processor has ever been in a bracket. The
 * depth of its brackets and their kind are in its record (percpu.h): the
 * outermost takes the lock, or all of them, and gives back what it took. */
union net_cpu {
    struct {
        struct spinlock lock;
        volatile int joined;
    } own;
    char pad[64];
};

static union net_cpu net_cpus[NR_CPUS] __attribute__((aligned(64)));

/* The lock of whoever takes every processor's, so that two of them do not meet
 * halfway, and the number after the last processor that has joined, which it
 * guards. The checker knows both kinds of bracket as this one lock. */
static struct spinlock net_all = SPINLOCK_INIT_NAMED("net_lock");
static int net_cpu_end;

/* The lock of what lies behind the cards, for those in `net_enter`. */
static struct spinlock net_link = SPINLOCK_INIT_NAMED("net_link");

/* The instruction that called the function this is used in, for the checker. */
#define NET_CALLER ((uintptr_t)(const char *)__builtin_return_address(0))

/** Take this processor's own lock. The first time it joins the processors
 * whose locks `net_lock` takes: whoever has all of them has `net_all` too, so
 * either that bracket is over or it takes this one's as well. */
static void net_take_own(void)
{
    int cpu = (int)arch_cpu_id();
    union net_cpu *me = &net_cpus[cpu];

    if (!me->own.joined) {
        raw_spin_lock(&net_all);
        me->own.joined = 1;
        if (cpu >= net_cpu_end) {
            net_cpu_end = cpu + 1;
        }
        raw_spin_unlock(&net_all);
    }
    raw_spin_lock(&me->own.lock);
}

/** Give back the locks of the processors below `end`, and `net_all`. */
static void net_give_all(int end)
{
    int cpu;

    for (cpu = end - 1; cpu >= 0; cpu--) {
        if (net_cpus[cpu].own.joined) {
            raw_spin_unlock(&net_cpus[cpu].own.lock);
        }
    }
    raw_spin_unlock(&net_all);
}

/** Take the lock of every processor that has joined, or with `try` only if
 * all are free: whether they were taken. A processor in a bracket waits for no
 * lock of a processor that waits here, so the wait ends. */
static int net_take_all(int try)
{
    int cpu;

    if (!try) {
        raw_spin_lock(&net_all);
    } else if (!raw_spin_trylock(&net_all)) {
        return 0;
    }
    for (cpu = 0; cpu < net_cpu_end; cpu++) {
        if (!net_cpus[cpu].own.joined) {
            continue;
        }
        if (!try) {
            raw_spin_lock(&net_cpus[cpu].own.lock);
        } else if (!raw_spin_trylock(&net_cpus[cpu].own.lock)) {
            net_give_all(cpu);
            return 0;
        }
    }
    return 1;
}

#ifdef RACH2_LOCKDEP
/** Panic when this processor, whose record is `me`, asks for the stack inside
 * a `net_enter` bracket. */
static void net_check_nest(const struct percpu *me)
{
    if (!me->net_alone && !k_panicking()) {
        k_panic("net: net_lock inside net_enter");
    }
}
#else
#define net_check_nest(me) ((void)0)
#endif

/** In a panic the processor that panicked runs alone, and one that has a lock
 * may be stopped, so the bracket is then no more than its depth. */
uint32_t net_lock(void)
{
    uint32_t flags = kirq_save();
    struct percpu *me = this_cpu();

    if (me->net_depth++ != 0) {
        net_check_nest(me);
    } else if (!k_panicking()) {
        lockdep_acquire(&net_all.dep, 0, LOCKDEP_SPIN, NET_CALLER);
        (void)net_take_all(0);
        me->net_alone = 1;
    }
    return flags;
}

uint32_t net_enter(void)
{
    uint32_t flags = kirq_save();

    if (this_cpu()->net_depth++ == 0 && !k_panicking()) {
        lockdep_acquire(&net_all.dep, 0, LOCKDEP_SPIN, NET_CALLER);
        net_take_own();
    }
    return flags;
}

int net_trylock(uint32_t *flags)
{
    struct percpu *me;

    *flags = kirq_save();
    me = this_cpu();
    if (!k_panicking() && !me->net_alone) {
        if (me->net_depth != 0 || !net_take_all(1)) {
            kirq_restore(*flags);
            return 0;
        }
        lockdep_acquire(&net_all.dep, 0, LOCKDEP_TRY, NET_CALLER);
        me->net_alone = 1;
    }
    me->net_depth++;
    return 1;
}

/** The depth falls last, when the locks are given back: an NMI on the way,
 * whose record goes to netconsole, finds the processor in a bracket that it may
 * not use, and `net_trylock` fails. The owners owed a signal leave the
 * processor's list before that, so that no NMI's bracket finds them, and are
 * signalled after it, since the process list's lock comes before the
 * network's. */
void net_unlock(uint32_t flags)
{
    struct percpu *me = this_cpu();
    struct fown *owed = NULL;

    if (me->net_depth == 1 && !k_panicking()) {
        owed = me->net_owed;
        me->net_owed = NULL;
        lockdep_release(&net_all.dep, NET_CALLER);
        if (me->net_alone) {
            me->net_alone = 0;
            k_barrier();
            net_give_all(net_cpu_end);
        } else {
            raw_spin_unlock(&net_cpus[arch_cpu_id()].own.lock);
        }
        k_barrier();
    }
    me->net_depth--;
    if (owed) {
        fown_post(owed);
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

int net_alone(void)
{
    return this_cpu()->net_alone;
}

void net_link_lock(void)
{
    struct percpu *me = this_cpu();

    if (!me->net_alone && !k_panicking() && me->net_link_depth++ == 0) {
        spin_lock(&net_link);
    }
}

void net_link_unlock(void)
{
    struct percpu *me = this_cpu();

    if (!me->net_alone && !k_panicking() && --me->net_link_depth == 0) {
        spin_unlock(&net_link);
    }
}

uint32_t net_link_enter(void)
{
    uint32_t flags = net_enter();

    net_link_lock();
    return flags;
}

void net_link_leave(uint32_t flags)
{
    net_link_unlock();
    net_unlock(flags);
}

#ifdef RACH2_LOCKDEP
void net_assert_held(void)
{
    if (!net_lock_held()) {
        k_panic("net: a caller outside a bracket");
    }
}

void net_assert_link(void)
{
    const struct percpu *me = this_cpu();

    if (!k_panicking() && !me->net_alone && me->net_link_depth == 0) {
        k_panic("net: a caller behind the cards without net_link_lock");
    }
}
#endif

/** Run the work of `timer`, whose bracket the caller entered with `flags`, end
 * it and deliver what it sent. The wait for the bracket is as long as another
 * processor's, which does not sleep, so the work runs at its time. */
static void net_timer_run(struct hrtimer *timer, uint32_t flags)
{
    svc_timer_work(rb_entry(timer, struct svc_timer, timer));
    net_unlock(flags);
    (void)ip_loop_drain_from(IP_LOOP_FROM_TIMER);
}

void net_timer_event(struct hrtimer *timer)
{
    net_timer_run(timer, net_lock());
}

void net_timer_event_beside(struct hrtimer *timer)
{
    net_timer_run(timer, net_enter());
}
