/*
 * veth.c: pairs of virtual Ethernet interfaces, Linux's veth. A frame one end
 * sends is received by the other through the loopback backlog, and the two
 * ends may be in different network namespaces, which is how a container
 * reaches the machine. `ip link add NAME type veth peer name PEER` makes a
 * pair, and removing either end removes both.
 */

#include "../../component.h"
#include "../driver/netdev.h"
#include "../ethernet/ethernet.h"
#include "../ip/ip.h"
#include "../net.h"
#include "../netconf.h"
#include "../socket/netlink.h"
#include "../../klog.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"

/* The attribute of a veth's IFLA_INFO_DATA that holds its peer's `struct
 * ifinfomsg` and attributes, Linux's VETH_INFO_PEER. */
#define VETH_INFO_PEER 1

/* The speed a veth reports, Linux's SPEED_10000, which limits nothing. */
#define VETH_MBPS 10000

/*
 * One end of a pair. A record is kept once made and taken again by a later
 * pair, as tap.c keeps its, so that a pointer to an interface that has gone
 * never reaches freed memory.
 */
struct veth {
    struct netdev nd;
    struct veth *peer; /* the other end, NULL until paired and once gone */
    struct veth *next; /* every record, used or not */
    int used;
};

static struct veth *veths;

static const struct netdev_link_kind veth_kind;

/**
 * The driver table's `tx`: put the frame on the loopback backlog for the
 * peer to receive (`ip_loop_put_frame`), as Linux's veth_xmit hands it to
 * netif_rx. A frame while the peer is down or gone, or one past the peer's
 * MTU, is dropped and counts as the peer's receive drop, as
 * __dev_forward_skb counts it. Called with interrupts off.
 */
static int veth_tx(void *dev, const uint8_t *data, uint16_t len)
{
    struct veth *v = (struct veth *)dev;
    struct netdev *to = v->peer ? &v->peer->nd : 0;

    if (!to) {
        return NETDEV_TX_DROPPED;
    }
    if (!to->up || len < ETH_HDR_SIZE || (uint32_t)(len - ETH_HDR_SIZE) > to->mtu) {
        to->rx_dropped++;
        return NETDEV_TX_DROPPED;
    }
    return ip_loop_put_frame(to, data, len) == 0 ? NETDEV_TX_OK : NETDEV_TX_DROPPED;
}

/** The driver table's `link`: the carrier is up while both ends are, as
 * Linux's veth_open turns it on for both. */
static int veth_link(void *dev, struct netdev_link *out)
{
    struct veth *v = (struct veth *)dev;

    out->up = v->nd.up && v->peer && v->peer->nd.up;
    out->mbps = VETH_MBPS;
    out->full_duplex = 1;
    return 1;
}

static const struct netdev_ops veth_ops = {"veth", 0, veth_tx, 0, veth_link, 0, 0, 0, 0};

/** A free record, cleared, or a new one; NULL when the heap has no room. */
static struct veth *veth_take(void)
{
    struct veth *v;

    for (v = veths; v && v->used; v = v->next) {
    }
    if (!v) {
        v = (struct veth *)kzalloc(sizeof(*v));
        if (!v) {
            return 0;
        }
        v->next = veths;
        veths = v;
    }
    k_memset(&v->nd, 0, sizeof(v->nd));
    v->nd.ops = &veth_ops;
    v->nd.dev = v;
    v->peer = 0;
    v->used = 1;
    return v;
}

/** Withdraw the interface of `v`, registered, from the stack
 * (`netdev_withdraw`), which drops the frames waiting for it, and free the
 * record. */
static void veth_remove(struct veth *v)
{
    uint32_t flags;

    netdev_withdraw(&v->nd);
    klog(KLOG_INFO, "veth", "%s: removed", v->nd.name);
    flags = net_lock();
    v->peer = 0;
    v->used = 0;
    net_unlock(flags);
}

/** The peer's request in a veth's IFLA_INFO_DATA of `len` bytes at `data`,
 * read into `*pa` (`netlink_link_args`): with none, a name of the kind's
 * own in the caller's namespace. Returns 0 or the reader's error. */
static int veth_peer_args(const uint8_t *data, uint32_t len, struct netdev_link_args *pa)
{
    uint16_t plen = 0;
    const uint8_t *peer = data ? netlink_attr(data, len, VETH_INFO_PEER, &plen) : 0;

    if (peer) {
        return netlink_link_args(peer, plen, pa);
    }
    k_memset(pa, 0, sizeof(*pa));
    pa->ns = net_ns_here();
    return 0;
}

/**
 * The kind's `newlink`: make the pair, the peer that VETH_INFO_PEER asks for
 * registered first and then the interface `a` asks for, as Linux's
 * veth_newlink orders them, so that two ends with no names given are veth0,
 * the peer, and veth1. The peer is brought up when its own flags ask; the
 * caller brings up the other end. Returns 0 with `*made` the other end, or
 * the error of reading the peer's request, -ENOMEM, or the error of
 * `netdev_link_register` or `netconf_set_up`, having made nothing.
 */
static int veth_newlink(const struct netdev_link_args *a, const uint8_t *data, uint32_t data_len,
                        struct netdev **made)
{
    struct netdev_link_args pa;
    struct veth *x, *y;
    uint32_t flags;
    int rc = veth_peer_args(data, data_len, &pa);

    if (rc) {
        return rc;
    }
    y = veth_take();
    x = y ? veth_take() : 0;
    if (!x) {
        if (y) {
            y->used = 0;
        }
        return -ENOMEM;
    }
    rc = netdev_link_register(&y->nd, &veth_kind, &pa);
    if (rc) {
        x->used = 0;
        y->used = 0;
        return rc;
    }
    rc = netdev_link_register(&x->nd, &veth_kind, a);
    if (rc) {
        x->used = 0;
        veth_remove(y);
        return rc;
    }
    flags = net_lock();
    x->peer = y;
    y->peer = x;
    net_unlock(flags);
    if (netdev_link_args_up(&pa) && (rc = netconf_set_up(&y->nd, 1)) != 0) {
        veth_remove(x);
        veth_remove(y);
        return rc;
    }
    *made = &x->nd;
    return 0;
}

/** The kind's `dellink`: remove `nd` and its peer, as Linux's veth_dellink
 * unregisters both. Returns 0. */
static int veth_dellink(struct netdev *nd)
{
    struct veth *v = (struct veth *)nd->dev;
    struct veth *p = v->peer;

    veth_remove(v);
    if (p) {
        veth_remove(p);
    }
    return 0;
}

/** The kind's `peer`: the other end, or NULL once it has gone. */
static struct netdev *veth_peer(const struct netdev *nd)
{
    const struct veth *v = (const struct veth *)nd->dev;

    return v->peer ? &v->peer->nd : 0;
}

static const struct netdev_link_kind veth_kind = {
    "veth", veth_newlink, veth_dellink, 0, 0, 0, 0, veth_peer, 0,
};

/** Register the kind of link "veth" (netdev.h). */
void veth_start(void)
{
    if (netdev_register_link_kind(&veth_kind) != 0) {
        klog(KLOG_WARN, "veth", "start: the kind of link is not registered");
    }
}
