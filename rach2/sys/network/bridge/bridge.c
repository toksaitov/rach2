/*
 * bridge.c: Ethernet bridges, Linux's bridge without its spanning tree or
 * VLANs. A bridge joins its ports into one segment: it learns which port
 * each station address is behind, forwards a frame to that port, floods one
 * whose destination it has not learned, and takes for itself a frame sent to
 * its own address, a port's or a group. `ip link add br0 type bridge` makes
 * one and `ip link set PORT master br0` gives it a port.
 */

#include "../../component.h"
#include "../driver/netdev.h"
#include "../core/rxblock.h"
#include "../ethernet/ethernet.h"
#include "../net.h"
#include "../socket/netlink.h"
#include "../../klog.h"
#include "../../timer.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"

/* The learned addresses a bridge keeps; past them the oldest is replaced. */
#define BRIDGE_FDB_MAX NETDEV_FDB_LEARNED

/* How long a learned address is kept without a frame from it, in hundredths
 * of a second as IFLA_BR_AGEING_TIME gives it: Linux's 300 seconds. */
#define BRIDGE_AGEING_CS 30000u

/* The attributes of a bridge's IFLA_INFO_DATA that it judges, Linux's
 * IFLA_BR_*. */
#define IFLA_BR_AGEING_TIME    4
#define IFLA_BR_STP_STATE      5
#define IFLA_BR_VLAN_FILTERING 7

/* A learned address. */
struct bridge_fdb {
    uint8_t mac[6];
    struct netdev *port; /* the port it was seen behind; NULL for a free entry */
    uint32_t seen;       /* kernel_ticks when a frame last came from it */
};

/*
 * A bridge. A record is kept once made and taken again by a later bridge,
 * as veth.c keeps its, so that a pointer to an interface that has gone never
 * reaches freed memory. Its ports are the interfaces whose `master` is `nd`.
 */
struct bridge {
    struct netdev nd;
    struct bridge *next; /* every record, used or not */
    int used;
    uint32_t ageing; /* ticks a learned address lives; 0 learns none */
    struct bridge_fdb fdb[BRIDGE_FDB_MAX];
};

static struct bridge *bridges;

static const struct netdev_link_kind bridge_kind;

/** Whether the station addresses at `a` and `b` are the same. */
static int same(const uint8_t *a, const uint8_t *b)
{
    int i;

    for (i = 0; i < 6 && a[i] == b[i]; i++) {
    }
    return i == 6;
}

/** Whether the station address at `mac` is a group's, multicast or
 * broadcast, or all zeros: no station sends from one. */
static int not_station(const uint8_t *mac)
{
    return (mac[0] & 1u) || (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0;
}

/** The next port of `br` from interface `*i` of `netdev_at`'s list on,
 * advancing `*i` past it; NULL past the last. */
static struct netdev *next_port(const struct bridge *br, int *i)
{
    struct netdev *nd;

    while ((nd = netdev_at((*i)++)) != 0) {
        if (nd->master == &br->nd) {
            return nd;
        }
    }
    return 0;
}

/** Whether `port`, a port of `br`, forwards: it is up and running, as a
 * port of Linux's bridge without a spanning tree forwards once its link
 * is. */
static int forwards(const struct bridge *br, const struct netdev *port)
{
    return port->master == &br->nd && port->up && netdev_running(port);
}

/** Whether `mac` is the bridge's own address or a port's, which brings a
 * frame to the bridge itself, as Linux's local entries do. */
static int own(const struct bridge *br, const uint8_t *mac)
{
    struct netdev *p;
    int i = 0;

    if (same(mac, br->nd.mac)) {
        return 1;
    }
    while ((p = next_port(br, &i)) != 0) {
        if (same(mac, p->mac)) {
            return 1;
        }
    }
    return 0;
}

/** Whether the entry `f` of `br` holds an address that has not aged. */
static int alive(const struct bridge *br, const struct bridge_fdb *f)
{
    return f->port && (uint32_t)kernel_ticks - f->seen < br->ageing;
}

/** The port behind which `br` has learned `mac`, or NULL. Under net_lock. */
static struct netdev *fdb_port(const struct bridge *br, const uint8_t *mac)
{
    int i;

    for (i = 0; i < BRIDGE_FDB_MAX; i++) {
        if (alive(br, &br->fdb[i]) && same(br->fdb[i].mac, mac)) {
            return br->fdb[i].port;
        }
    }
    return 0;
}

/** Learn that `mac` is behind `port`, as Linux's br_fdb_update: refresh or
 * move its entry, or take a free one, an aged one or else the oldest.
 * Under net_lock. */
static void learn(struct bridge *br, struct netdev *port, const uint8_t *mac)
{
    uint32_t now = (uint32_t)kernel_ticks;
    struct bridge_fdb *f = 0, *old = &br->fdb[0];
    int i;

    for (i = 0; i < BRIDGE_FDB_MAX && !f; i++) {
        if (br->fdb[i].port && same(br->fdb[i].mac, mac)) {
            f = &br->fdb[i];
        }
    }
    for (i = 0; i < BRIDGE_FDB_MAX && !f; i++) {
        if (!alive(br, &br->fdb[i])) {
            f = &br->fdb[i];
        } else if (now - br->fdb[i].seen > now - old->seen) {
            old = &br->fdb[i];
        }
    }
    if (!f) {
        f = old;
    }
    k_memcpy(f->mac, mac, 6);
    f->port = port;
    f->seen = now;
}

/** Forget what `br` learned behind `port`, or everything for NULL. Takes
 * net_lock. */
static void forget(struct bridge *br, const struct netdev *port)
{
    uint32_t flags = net_lock();
    int i;

    for (i = 0; i < BRIDGE_FDB_MAX; i++) {
        if (!port || br->fdb[i].port == port) {
            br->fdb[i].port = 0;
        }
    }
    net_unlock(flags);
}

/** Send the frame of `len` bytes at `frame` out of `port`, which forwards,
 * as Linux's br_forward; one past the port's MTU is dropped and counted. */
static void send_to(struct netdev *port, const uint8_t *frame, uint16_t len)
{
    if ((uint32_t)(len - ETH_HDR_SIZE) > port->mtu) {
        port->tx_dropped++;
        return;
    }
    (void)ethernet_tx_frame(port, frame, len);
}

/** `send_to` for a frame that is read again after it, which the port copies
 * where it would else keep the frame's block (core/rxblock.h), as Linux's
 * deliver_clone. */
static void send_copy(struct netdev *port, const uint8_t *frame, uint16_t len)
{
    struct rx_block was = rx_block_hide();

    send_to(port, frame, len);
    rx_block_show(was);
}

/** Send the frame of `len` bytes at `frame` out of every port of `br` that
 * forwards but `from`, the port it came by, or NULL for a frame of the
 * bridge's own, as Linux's br_flood. The last port is given the frame itself,
 * unless the bridge `keeps` it for what follows. */
static void flood(struct bridge *br, const struct netdev *from, const uint8_t *frame, uint16_t len,
                  int keeps)
{
    struct netdev *p, *last = 0;
    int i = 0;

    while ((p = next_port(br, &i)) != 0) {
        if (p != from && forwards(br, p)) {
            if (last) {
                send_copy(last, frame, len);
            }
            last = p;
        }
    }
    if (last && keeps) {
        send_copy(last, frame, len);
    } else if (last) {
        send_to(last, frame, len);
    }
}

/** The driver table's `tx`: send what the stack sends by the bridge out of
 * the port that has learned its destination, or out of every port, as
 * Linux's br_dev_xmit. */
static int bridge_tx(void *dev, const uint8_t *data, uint16_t len)
{
    struct bridge *br = (struct bridge *)dev;
    struct netdev *to = 0;
    uint32_t flags;

    if (len < ETH_HDR_SIZE) {
        return NETDEV_TX_DROPPED;
    }
    flags = net_link_enter();
    if (!not_station(data)) {
        to = fdb_port(br, data);
    }
    net_link_leave(flags);
    if (!to) {
        flood(br, 0, data, len, 0);
    } else if (forwards(br, to)) {
        send_to(to, data, len);
    }
    return NETDEV_TX_OK;
}

/** The driver table's `link`: the carrier is up while the bridge is up and
 * a port forwards, at the fastest such port's speed, as Linux's bridge
 * turns its carrier on and reports its speed. */
static int bridge_link(void *dev, struct netdev_link *out)
{
    struct bridge *br = (struct bridge *)dev;
    struct netdev_link l;
    struct netdev *p;
    int i = 0;

    out->up = 0;
    out->mbps = 0;
    out->full_duplex = 1;
    while (br->nd.up && (p = next_port(br, &i)) != 0) {
        if (forwards(br, p)) {
            out->up = 1;
            if (netdev_link(p, &l) && l.mbps > out->mbps) {
                out->mbps = l.mbps;
            }
        }
    }
    return 1;
}

static const struct netdev_ops bridge_ops = {"bridge", 0, bridge_tx, 0, bridge_link, 0, 0, 0, 0};

/**
 * The kind's `port_rx`: take the frame `port` received, as Linux's
 * br_handle_frame: learn its source, bring it to the bridge itself when it
 * is sent to a group or to the bridge's or a port's address, and forward it
 * to the port that has learned its destination, or flood it when none has
 * or it is a group's. A frame from a group's or a zero address, or one while
 * the bridge is down, is dropped.
 */
static void bridge_port_rx(struct netdev *nd, struct netdev *port, const uint8_t *frame,
                           uint16_t len)
{
    struct bridge *br = (struct bridge *)nd->dev;
    struct netdev *to = 0;
    int mine, group = frame[0] & 1u;
    uint32_t flags;

    if (!nd->up || not_station(frame + 6)) {
        return;
    }
    flags = net_lock();
    if (br->ageing && !own(br, frame + 6)) {
        learn(br, port, frame + 6);
    }
    mine = !group && own(br, frame);
    if (!group && !mine) {
        to = fdb_port(br, frame);
    }
    net_unlock(flags);
    if (group || (!mine && !to)) {
        flood(br, port, frame, len, group);
    } else if (to && to != port && forwards(br, to)) {
        send_to(to, frame, len);
    }
    if (group || mine) {
        ethernet_rx(nd, frame, len);
    }
}

/**
 * Give `br` the MTU and the station address its ports give it, as Linux's
 * br_mtu_auto_adjust and br_stp_recalculate_bridge_id: the least MTU of its
 * ports, or NETDEV_ETH_MTU_MAX with none, and the lowest of their
 * addresses, unless a program set the bridge's own. With no ports the
 * address stays.
 */
static void adjust(struct bridge *br)
{
    struct netdev *p, *low = 0;
    uint32_t mtu = 0;
    int i = 0, k;

    while ((p = next_port(br, &i)) != 0) {
        if (mtu == 0 || p->mtu < mtu) {
            mtu = p->mtu;
        }
        for (k = 0; low && k < 5 && p->mac[k] == low->mac[k]; k++) {
        }
        if (!low || p->mac[k] < low->mac[k]) {
            low = p;
        }
    }
    if (!br->nd.mtu_set) {
        br->nd.mtu = mtu ? mtu : NETDEV_ETH_MTU_MAX;
    }
    if (!br->nd.mac_set && low) {
        k_memcpy(br->nd.mac, low->mac, 6);
    }
}

/** The kind's `enslave`: take `port`, whose `master` is set, and adjust the
 * bridge's MTU and address. Returns 0. */
static int bridge_enslave(struct netdev *nd, struct netdev *port)
{
    (void)port;
    adjust((struct bridge *)nd->dev);
    return 0;
}

/** The kind's `release`: forget what was learned behind `port`, whose
 * `master` is cleared, and adjust the bridge's MTU and address. */
static void bridge_release(struct netdev *nd, struct netdev *port)
{
    struct bridge *br = (struct bridge *)nd->dev;

    forget(br, port);
    adjust(br);
}

/** The kind's `port_changed`: a port's MTU or address changed, so adjust
 * the bridge's. */
static void bridge_port_changed(struct netdev *nd, struct netdev *port)
{
    (void)port;
    adjust((struct bridge *)nd->dev);
}

/** A free record, cleared, or a new one; NULL when the heap has no room. */
static struct bridge *bridge_take(void)
{
    struct bridge *br;

    for (br = bridges; br && br->used; br = br->next) {
    }
    if (!br) {
        br = (struct bridge *)kzalloc(sizeof(*br));
        if (!br) {
            return 0;
        }
        br->next = bridges;
        bridges = br;
    }
    k_memset(&br->nd, 0, sizeof(br->nd));
    k_memset(br->fdb, 0, sizeof(br->fdb));
    br->nd.ops = &bridge_ops;
    br->nd.dev = br;
    br->used = 1;
    return br;
}

/** The u32 attribute `type` among the `len` bytes at `data` into `*v`;
 * returns whether there is one. */
static int option(const uint8_t *data, uint32_t len, uint16_t type, uint32_t *v)
{
    uint16_t n = 0;
    const uint8_t *at = data ? netlink_attr(data, len, type, &n) : 0;

    *v = 0;
    if (at && n >= 1) {
        k_memcpy(v, at, n >= 4 ? 4 : 1);
    }
    return at != 0;
}

/**
 * Read the bridge's IFLA_INFO_DATA of `len` bytes at `data`, NULL for none,
 * into `*ageing`, in ticks: IFLA_BR_AGEING_TIME in hundredths of a second,
 * or Linux's default. Returns 0, or -EOPNOTSUPP for a spanning tree or VLAN
 * filtering asked for, which this bridge has neither of. Other options are
 * ignored.
 */
static int bridge_options(const uint8_t *data, uint32_t len, uint32_t *ageing)
{
    uint32_t cs = BRIDGE_AGEING_CS, v;

    if (option(data, len, IFLA_BR_STP_STATE, &v) && v) {
        return -EOPNOTSUPP;
    }
    if (option(data, len, IFLA_BR_VLAN_FILTERING, &v) && (v & 0xffu)) {
        return -EOPNOTSUPP;
    }
    if (option(data, len, IFLA_BR_AGEING_TIME, &v)) {
        cs = v > 1000000000u ? 1000000000u : v;
    }
    *ageing = cs / 100u * TICK_HZ + cs % 100u * TICK_HZ / 100u;
    return 0;
}

/**
 * The kind's `newlink`: make the bridge `a` asks for, with the options of
 * its IFLA_INFO_DATA (`bridge_options`), down and with no ports. It stays in
 * its namespace, as Linux's bridge is local to its own. Its MTU follows its
 * ports' until a later change sets it: one given when it is made is not
 * kept, since Linux's rtnl_create_link sets it without br_change_mtu, which
 * marks an MTU the user's. Returns 0 with `*made` the bridge, or the
 * options' error, -ENOMEM or the error of `netdev_link_register`.
 */
static int bridge_newlink(const struct netdev_link_args *a, const uint8_t *data, uint32_t data_len,
                          struct netdev **made)
{
    struct bridge *br;
    uint32_t ageing;
    int rc = bridge_options(data, data_len, &ageing);

    if (rc) {
        return rc;
    }
    br = bridge_take();
    if (!br) {
        return -ENOMEM;
    }
    br->ageing = ageing;
    br->nd.ns_local = 1;
    rc = netdev_link_register(&br->nd, &bridge_kind, a);
    if (rc) {
        br->used = 0;
        return rc;
    }
    br->nd.mtu_set = 0;
    *made = &br->nd;
    return 0;
}

/** The kind's `dellink`: let every port go and remove the bridge, as
 * Linux's br_dev_delete. Returns 0. */
static int bridge_dellink(struct netdev *nd)
{
    struct bridge *br = (struct bridge *)nd->dev;
    struct netdev *p;
    int i = 0;

    while ((p = next_port(br, &i)) != 0) {
        (void)netdev_set_master(p, 0);
    }
    netdev_withdraw(nd);
    klog(KLOG_INFO, "bridge", "%s: removed", nd->name);
    forget(br, 0);
    br->used = 0;
    return 0;
}

/** Copy the address of `nd`, a bridge or a port, to `row` as a local row. */
static void local_row(struct netdev_fdb_row *row, const struct netdev *nd)
{
    k_memcpy(row->mac, nd->mac, 6);
    row->local = 1;
    row->index = nd->index;
}

/**
 * The kind's `fdb`: the forwarding database of `nd`, as Linux's
 * br_fdb_dump lists it: a local row for each port's address and for the
 * bridge's own when no port has it, then the addresses learned that have
 * not aged. Up to `max` rows go to `rows`; returns their number.
 */
static int bridge_fdb(const struct netdev *nd, struct netdev_fdb_row *rows, int max)
{
    const struct bridge *br = (const struct bridge *)nd->dev;
    struct netdev *p;
    int i = 0, n = 0, theirs = 0;
    uint32_t flags = net_lock();

    while ((p = next_port(br, &i)) != 0 && n < max) {
        local_row(&rows[n++], p);
        theirs |= same(p->mac, nd->mac);
    }
    if (!theirs && n < max) {
        local_row(&rows[n++], nd);
    }
    for (i = 0; i < BRIDGE_FDB_MAX && n < max; i++) {
        if (alive(br, &br->fdb[i])) {
            k_memcpy(rows[n].mac, br->fdb[i].mac, 6);
            rows[n].local = 0;
            rows[n++].index = br->fdb[i].port->index;
        }
    }
    net_unlock(flags);
    return n;
}

static const struct netdev_link_kind bridge_kind = {
    "bridge",       bridge_newlink, bridge_dellink,      bridge_enslave,
    bridge_release, bridge_port_rx, bridge_port_changed, 0,
    bridge_fdb,
};

/** Register the kind of link "bridge" (netdev.h). */
void bridge_start(void)
{
    if (netdev_register_link_kind(&bridge_kind) != 0) {
        klog(KLOG_WARN, "bridge", "start: the kind of link is not registered");
    }
}
