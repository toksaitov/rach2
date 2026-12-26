#ifndef _NETDEV_H_
#define _NETDEV_H_

#include "../../lib/kint.h"
#include "netdev_max.h"

/*
 * netdev.h: the interface between the network stack and its card drivers,
 * and the interface records the stack keeps, one for each card and one for
 * `lo`.
 *
 * A driver is a table of operations, `struct netdev_ops`, and every layer
 * above the drivers works with an interface, `struct netdev`, never with a
 * driver. The four drivers differ in how frames arrive: the virtio network
 * device, the RTL8139 and the e1000 deliver from their interrupt handlers;
 * the RTL8168GU delivers from a thread that its message handler wakes where
 * the machine routes its messages, and that a timer of its own wakes
 * otherwise, as the virtio driver's polls a device with no interrupt.
 */

/* NETDEV_CARDS, the cards the probe brings up, NETDEV_MAX, the interfaces
 * kept at once, NETDEV_SLOTS, the interfaces with `lo`, and
 * NETDEV_NAME_SIZE, the bytes of a name, are in netdev_max.h, which /proc's
 * tables share. */

/* The first card's interface name and index. */
#define NETDEV_IFNAME  "eth0"
#define NETDEV_IFINDEX 1

/* What a driver's `init` returns. */
#define NETDEV_ABSENT 0
#define NETDEV_UP     1
#define NETDEV_FAILED (-1)

/* What a driver's `tx` returns. Every driver drops a frame under some
   condition: a length its buffers will not hold, or a ring the card has not
   given back. The caller counts the drop, which `/proc/net/dev` reports. */
#define NETDEV_TX_OK      0
#define NETDEV_TX_DROPPED (-1)

/**
 * What a card reports about its link.
 *
 * `up` is whether the link is up, which is the part a program asks about;
 * `mbps` and `full_duplex` are what was negotiated, and mean nothing when
 * `up` is zero. A device that does not say, as a virtio network device
 * without VIRTIO_NET_F_SPEED_DUPLEX, reports an `mbps` of 0 and a
 * `full_duplex` of -1, which /sys/class/net shows as Linux shows an
 * unknown speed and duplex, -1 and `unknown`.
 */
struct netdev_link {
    int up;
    uint32_t mbps;
    int full_duplex;
};

struct netdev;
struct netns;

/**
 * What a card counts on its own, for the columns of `/proc/net/dev` and the
 * statistics of `/sys/class/net` that the interface cannot count: frames
 * the card missed for lack of ring room, frames with an alignment error,
 * multicasts received, and on the transmit side errors, underruns,
 * collisions and the transmissions the card aborted. Without them a card
 * that lost frames after taking them could not be told from a network that
 * lost them.
 */
struct netdev_counters {
    uint32_t rx_missed;
    uint32_t rx_frame;
    uint32_t rx_multicast;
    uint32_t tx_errors;
    uint32_t tx_fifo;
    uint32_t tx_collisions;
    uint32_t tx_carrier;
};

/**
 * A driver's operations, which `netdev_probe` and the `netdev_` calls below
 * make on an interface. `dev` is the driver's record for the card, the
 * `nd->dev` that `init` set.
 *
 * `name` is the driver's name, which the boot log prints with each
 * interface.
 *
 * `init` brings up the driver's `nth` card, counting from zero, as the
 * interface `nd`, which the probe has cleared and given its name, index
 * and a `pci_key` of -1. The driver sets `nd->dev` to its record for the
 * card, or leaves it NULL when it keeps its one card in its own statics;
 * sets `nd->mac` and `nd->pci_key`; and keeps `nd`, so that every frame it
 * delivers says which interface it came in on. It returns `NETDEV_UP`;
 * `NETDEV_ABSENT` when the machine has no `nth` card, having touched no
 * register, since the next driver's probe runs after it; or `NETDEV_FAILED`
 * when the card is there and did not start, which puts the reason on the
 * screen of a machine with no network to report it over. A driver with one
 * card returns `NETDEV_ABSENT` for any `nth` but 0. The probe calls it at
 * boot, with interrupts on.
 *
 * `tx` sends one Ethernet frame, from the destination address through the
 * payload, without the frame check sequence, which the card appends, and
 * returns `NETDEV_TX_OK` or `NETDEV_TX_DROPPED`. It is called from system
 * calls and from interrupt handlers, in a bracket or outside one, and each
 * driver takes `net_link_enter` itself around its ring.
 *
 * `stop` stops the card: receiver and transmitter off, interrupts masked,
 * and PCI bus mastering cleared, which ends the card's DMA whatever its
 * state. It must be safe on a card that never finished starting, because
 * the probe calls it after `init` returned `NETDEV_FAILED`, and a driver
 * can fail after enabling bus mastering. It must also be safe to call
 * twice.
 *
 * `link` fills `*out` and returns 1, or returns 0, leaving `*out` alone,
 * when the card cannot report its link at all. The two answers differ: a
 * card that says the link is down is not one that cannot say.
 *
 * `error` returns the reason the driver's last `init` gave, a string that
 * lasts as long as the kernel; the probe asks for it after `NETDEV_FAILED`.
 *
 * `print_info` logs the card's detail lines, which `net_print_info` puts
 * after the interface's own line.
 *
 * `counters` fills `*out` with what the card counts and returns 1, or
 * returns 0 when the card did not answer. A driver whose card keeps no
 * such counts leaves it NULL. `netdev_counters` calls it, for one reader at a
 * time.
 *
 * `set_up` is told that the interface is being brought up (`up` nonzero) or
 * down, before `nd->up` changes, in process context with the configuration's
 * lock and without `net_lock`; it may sleep. It returns 0, or a negative errno
 * that refuses the change and leaves the interface as it was. A card that runs
 * from `init` to `stop` whatever the interface's flags leaves it NULL; a radio
 * starts here, and leaves its network and stops here on the way down.
 */
struct netdev_ops {
    const char *name;
    int (*init)(struct netdev *nd, int nth);
    int (*tx)(void *dev, const uint8_t *data, uint16_t len);
    void (*stop)(void *dev);
    int (*link)(void *dev, struct netdev_link *out);
    const char *(*error)(void);
    void (*print_info)(void *dev);
    int (*counters)(void *dev, struct netdev_counters *out);
    int (*set_up)(void *dev, int up);
};

/* An IPv6 address's scope, in Linux's numbers for `ifa_scope`: the machine
 * alone for ::1, the link for fe80::/10, the deprecated site for fec0::/10,
 * which QEMU's user network still uses, and everywhere for the rest. */
#define NETDEV_SCOPE_GLOBAL 0
#define NETDEV_SCOPE_SITE   200
#define NETDEV_SCOPE_LINK   253
#define NETDEV_SCOPE_HOST   254

/* An IPv6 address's state, in Linux's `IFA_F_` bits, so that netlink can
 * report them as they are: a temporary address of RFC 8981, no duplicate
 * detection is to be done, the detection failed, the preferred lifetime has
 * ended, the detection is still running, and the address was given by hand
 * or made at link up and never expires. */
#define NETDEV_A6_TEMPORARY  0x01
#define NETDEV_A6_NODAD      0x02
#define NETDEV_A6_DADFAILED  0x08
#define NETDEV_A6_DEPRECATED 0x20
#define NETDEV_A6_TENTATIVE  0x40
#define NETDEV_A6_PERMANENT  0x80

/* A lifetime that never ends, as RFC 4862 writes infinity. */
#define NETDEV_LIFETIME_FOREVER 0xFFFFFFFFu

/* Who made an IPv6 address, in Linux's `IFAPROT_` numbers for `IFA_PROTO`:
 * a program or the boot line, the kernel for `lo`, the kernel from a router
 * advertisement (SLAAC and its temporary addresses), and the kernel at link
 * up (the link-local address). */
#define NETDEV_PROTO_UNSPEC    0
#define NETDEV_PROTO_KERNEL_LO 1
#define NETDEV_PROTO_KERNEL_RA 2
#define NETDEV_PROTO_KERNEL_LL 3

/**
 * One IPv6 address of an interface. An address with `NETDEV_A6_TENTATIVE`
 * set is not yet the interface's: it is neither accepted as a destination
 * nor chosen as a source. The lifetimes count in seconds from the tick
 * `since`, when the address was given or its lifetimes last renewed.
 */
struct netdev_addr6 {
    uint8_t addr[16];
    uint8_t peer[16]; /* :: for no distinct destination */
    uint32_t metric;  /* zero selects the default prefix metric */
    uint8_t noprefix, local_route_deleted;
    /* Whether the address holds its one join of its solicited-node group:
     * from its insertion, or its card's up, to its deletion, or its card's
     * down when the address is kept. None on `lo` or an `l3` card. */
    uint8_t solicited;
    uint8_t prefix;     /* the on-link prefix's length, 0 to 128 */
    uint8_t scope;      /* NETDEV_SCOPE_* */
    uint8_t flags;      /* NETDEV_A6_* */
    uint8_t proto;      /* NETDEV_PROTO_* */
    uint32_t valid;     /* seconds, or NETDEV_LIFETIME_FOREVER */
    uint32_t preferred; /* seconds, at most `valid` */
    uint64_t since;     /* the whole tick count, `tick_count` */
    /* Duplicate address detection (nd6.c): the solicitations still to send
     * while the address is tentative, 0 to wait for the last one's answer,
     * and the tick of the next step. */
    uint8_t dad_left;
    uint32_t dad_at;
    /* A SLAAC address of RFC 7217: the DAD_Counter its identifier was made
     * with, which a duplicate raises. A temporary address: whether its
     * successor has been made. */
    uint8_t dad_count;
    uint8_t regen;
};

/* An IPv6 multicast group an interface is a member of, with the count of
 * the joins that hold it. */
struct netdev_group6 {
    uint8_t addr[16];
    uint32_t refs;
};

/* Route attributes of one IPv4 address, indexed from its first slot. */
struct addr4_routes {
    uint32_t broadcast, metric;
    uint64_t valid_until, preferred_until; /* absolute ticks, zero for forever */
    uint32_t created, updated;             /* clock ticks in hundredths of a second */
    uint8_t proto, deprecated, scope;
    uint8_t zero_peer; /* an explicit destination of 0.0.0.0 */
    unsigned char given_broadcast, noprefix, deleted;
};

/* The route attributes of `nd`'s address `k`: 0 for its first, `ip`, and
 * `i + 1` for `ip2[i]`. An lvalue. */
#define NETDEV_ADDR4(nd, k) (*((k) == 0 ? &(nd)->addr4_first : &(nd)->addr4_more[(k) - 1]))

#define ADDR4_PREFIX           1
#define ADDR4_LOCAL            2
#define ADDR4_BROADCAST        4
#define ADDR4_SUBNET_BROADCAST 8

/* The counts of an interface, as `netdev_stats_read` gives them. */
struct netdev_stats {
    uint64_t rx_packets, rx_bytes, rx_errors, rx_dropped;
    uint64_t tx_packets, tx_bytes, tx_dropped;
};

/* What a processor put on `lo`, on a cache line of its own, as Linux's
 * dev->lstats: `lo` receives what it sends, so one count is of both ways, and
 * `dropped` counts what found the backlog full. */
union netdev_lo_cpu {
    struct {
        uint64_t packets, bytes, dropped;
    } n;
    char pad[64];
};

/**
 * One interface: the driver that drives it and that driver's record for the
 * card, with the name and index the rest of the kernel knows it by, the
 * interface's addresses and its counts.
 *
 * Everything above the drivers works with the interface: an address, a
 * route and an ARP entry each belong to one. The addresses are IPv4
 * addresses as numbers, 10.0.2.15 being 0x0A00020F, and 0 where there is
 * none.
 */
struct netdev {
    const struct netdev_ops *ops;
    /* The driver's record for the card, given to every operation; NULL for
     * `lo` and for a driver with one card, which keeps it in its statics. */
    void *dev;
    char name[NETDEV_NAME_SIZE]; /* NUL-terminated, at most 15 letters */
    int index;                   /* 1 for `lo`, the others upward */
    /* The network namespace the interface is in, NULL for the first: set
     * before `netdev_register` and by `netdev_move`. A namespace's own `lo`
     * has its namespace (`netif_lo_of`). Its name is one of that
     * namespace's, and only that namespace's programs see it. */
    const struct netns *ns;
    int slot; /* private protocol-table slot; zero uses index for static devices */
    /* The card's station address, which its driver reads at bring-up and
     * `ethernet_tx` puts in every frame the interface sends; zeros for
     * `lo`. */
    uint8_t mac[6];
    /* The first address, its mask and the interface's gateway, which is its
     * default route. */
    uint32_t ip;
    uint32_t mask;
    uint32_t gateway;
    uint32_t peer; /* a distinct IPv4 destination, or zero (see addr4) */

    /* The `naddr2` addresses after the first, as `ip addr add` gives them,
     * each with its mask and peer: an interface may be on any number of
     * subnets, and answers for each of its addresses. The arrays have room
     * for `room2`, in one block that `netdev_addr4_room` grows and frees
     * when the last of them goes; NULL with no room. */
    uint32_t *ip2;
    uint32_t *mask2;
    uint32_t *peer2; /* same convention as peer */
    int naddr2, room2;
    /* The route attributes of the first address and of each of the others,
     * which NETDEV_ADDR4 names; `addr4_more` is part of the same block. */
    struct addr4_routes addr4_first;
    struct addr4_routes *addr4_more;

    /* The interface's counts, in 64 bits as Linux's `rtnl_link_stats64`,
     * so that none wraps in practice, which ethernet.c keeps, as what lies
     * behind a card (net.h). `lo` has each processor count for itself, in
     * `lo_cpus`, NULL for the others. On i686 a 64-bit add is two instructions,
     * so a reader that ran between them would see a torn value, half old and
     * half new; Linux has `u64_stats_sync` for that. A reader here copies the
     * counts inside `net_lock`, beside no update (`netdev_stats_read`). */
    uint64_t rx_packets;
    uint64_t rx_bytes;
    uint64_t rx_errors;
    uint64_t rx_dropped;
    uint64_t tx_packets;
    uint64_t tx_bytes;
    uint64_t tx_dropped;
    union netdev_lo_cpu *lo_cpus;

    /* Whether the interface is up, `IFF_UP`, as the probe leaves it and an
     * administrator sets it. ethernet.c drops every frame received on an
     * interface that is down and sends no IP or ARP on it; the others are
     * unaffected. */
    int up;

    /* The carrier a reading of the card's link found up, which stands while
     * `carrier_kept` is set and the low half of `kernel_ticks` is before
     * `carrier_until` (`netdev_running`). */
    uint32_t carrier_until;
    int carrier_kept;

    /* The card's PCI function as bus << 8 | device << 3 | function, which
     * its driver sets when it finds the card, or -1; /sys/class/net links
     * the interface's `device` to it. An interface on a device below a
     * function, as a virtio device is, leaves -1, and its driver adds the
     * link to that device itself (fs/sysfs.h). */
    int pci_key;

    /* Nonzero for `lo`, which no card stands behind (`netdev_loopback`). */
    int loopback;

    /* Nonzero for an interface that stays in the first network namespace,
     * as Linux's netns_local keeps a radio's with its wiphy: `netdev_move`
     * refuses it. */
    int ns_local;

    /* Nonzero for an interface of IP datagrams with no link header, a TUN
     * of /dev/net/tun, Linux's ARPHRD_NONE with IFF_POINTOPOINT and
     * IFF_NOARP: it has no station address, `mac` all zeros, and neither
     * ARP nor neighbour discovery finds a next hop on it, so a datagram
     * leaves at once. Its driver's `tx` is given the frame `ethernet_tx`
     * builds, whose header carries only the EtherType, and a datagram it
     * receives comes to `ethernet_rx` behind such a header; the counts are
     * of the datagrams alone. */
    int l3;

    /* The MTU: the largest IP datagram, header included, that the interface
     * sends in one frame. NETDEV_ETH_MTU_MIN to NETDEV_ETH_MTU_MAX on a
     * card, 1500 from the probe; NETDEV_LOOPBACK_MTU on `lo`. */
    uint32_t mtu;

    /* The largest MTU the card takes when that is below NETDEV_ETH_MTU_MAX,
     * as a virtio network device's VIRTIO_NET_F_MTU gives it, which its
     * driver sets at bring-up; 0 for NETDEV_ETH_MTU_MAX. */
    uint32_t mtu_max;

    /* The `naddr6` IPv6 addresses, kept in the order they were given, in
     * an array of `room6` that `netdev_addr6_room` grows and frees when the
     * last goes, which moves them: a pointer to one lasts until the next
     * address is added; `lo` has ::1 and a card its link-local address
     * from the time it comes up (netconf.c). */
    struct netdev_addr6 *addr6;
    int naddr6, room6;

    /* The `ngroup6` IPv6 multicast groups the interface is a member of, in
     * an array of `room_group6` that `netdev_group6_room` grows. A datagram to
     * a group is accepted on an interface that is a member; the cards
     * themselves pass every multicast frame. */
    struct netdev_group6 *group6;
    int ngroup6, room_group6;

    /* The kind of link that made the interface through RTM_NEWLINK, NULL
     * for a card's, `lo` and a TUN or TAP device. */
    const struct netdev_link_kind *link_kind;

    /* The bridge the interface is a port of, as IFLA_MASTER sets it
     * (`netdev_set_master`), or NULL. A frame a port receives goes to its
     * bridge's kind (`port_rx`), not to ARP and IP. */
    struct netdev *master;

    /* Whether a program gave the interface its station address or its MTU,
     * which a bridge then keeps instead of taking its ports'. A program's
     * MTU comes through `netdev_set_mtu`, which sets `mtu_set`. */
    uint8_t mac_set, mtu_set;

    /* The holds on the interface (`netdev_hold`), an atomic word. */
    volatile unsigned int holds;
};

/*
 * What RTM_NEWLINK asks of an interface it makes, read from the request or,
 * for a veth's peer, from its VETH_INFO_PEER (`netlink_link_args`,
 * netlink.h).
 */
struct netdev_link_args {
    const char *name;   /* IFLA_IFNAME's bytes, NULL for the kind to choose */
    uint32_t name_len;  /* a trailing NUL among them or not */
    const uint8_t *mac; /* IFLA_ADDRESS, six bytes of a unicast address, or NULL */
    uint32_t mtu;       /* IFLA_MTU, or 0 for NETDEV_ETH_MTU_MAX */
    /* The namespace it is made in: IFLA_NET_NS_PID's or IFLA_NET_NS_FD's,
     * else the caller's; NULL for the first. */
    const struct netns *ns;
    int master; /* IFLA_MASTER, the index of a bridge to join, or 0 */
    /* The `ifinfomsg`'s ifi_flags and ifi_change, which bring it up as
     * `netdev_link_args_up` says. */
    uint32_t flags, change;
};

/* The addresses a bridge learns at most, and the rows of its forwarding
 * database at most: those, a local row for each port and one for itself. */
#define NETDEV_FDB_LEARNED 128
#define NETDEV_FDB_ROWS    (NETDEV_FDB_LEARNED + NETDEV_MAX + 1)

/* A row of a bridge's forwarding database, as `bridge fdb show` lists it
 * (`fdb`). */
struct netdev_fdb_row {
    uint8_t mac[6];
    /* 1 for the address of the bridge or of a port, which never ages and
     * brings a frame to the bridge itself; 0 for one learned. */
    uint8_t local;
    int index; /* the port the address is behind, or the bridge's own */
};

/*
 * A kind of link that `ip link add NAME type KIND` makes: a RTM_NEWLINK with
 * NLM_F_CREATE whose IFLA_LINKINFO names the kind in IFLA_INFO_KIND, as
 * Linux's rtnl_link_ops, "veth" and "bridge" among them. The operations run
 * in process context with the caller's privilege checked, the configuration's
 * lock held and net_lock not, but for `port_rx` and `peer`.
 */
struct netdev_link_kind {
    const char *kind; /* the IFLA_INFO_KIND string */
    /* Make an interface of the kind as `a` asks (`netdev_link_register`),
     * from the `data_len` bytes of the request's IFLA_INFO_DATA at `data`,
     * NULL when it has none, and set `*made` to it; the caller brings it up
     * and joins it to its bridge. Returns 0 or a negative errno, having made
     * nothing. */
    int (*newlink)(const struct netdev_link_args *a, const uint8_t *data, uint32_t data_len,
                   struct netdev **made);
    /* Remove `nd`, an interface the kind made (RTM_DELLINK); 0 or a negative
     * errno. NULL for a kind whose interfaces stay. */
    int (*dellink)(struct netdev *nd);
    /* Take `port` as a port of `nd`, a bridge, or let it go; `port->master`
     * is set before `enslave` and cleared before `release`. `enslave`
     * returns 0 or a negative errno. NULL for a kind that takes no ports. */
    int (*enslave)(struct netdev *nd, struct netdev *port);
    void (*release)(struct netdev *nd, struct netdev *port);
    /* Take the frame of `len` bytes at `frame`, header included, that
     * `port`, a port of `nd`, received, as `ethernet_rx` hands it on with
     * interrupts off. */
    void (*port_rx)(struct netdev *nd, struct netdev *port, const uint8_t *frame, uint16_t len);
    /* Tell `nd` that its port `port` changed its MTU, station address or
     * state; NULL for none. */
    void (*port_changed)(struct netdev *nd, struct netdev *port);
    /* The interface `nd` is linked to, a veth's peer, which IFLA_LINK
     * reports; NULL for a kind with none. */
    struct netdev *(*peer)(const struct netdev *nd);
    /* Copy up to `max` rows of the forwarding database of `nd`, a bridge,
     * to `rows` and return their number; NULL for a kind with none. Takes
     * net_lock. */
    int (*fdb)(const struct netdev *nd, struct netdev_fdb_row *rows, int max);
};

/**
 * Give `nd`, a new interface of the kind `kind` whose `ops` and `dev` the
 * caller set, what `a` asks: its name, or the first of the kind's name and
 * a number free in its namespace, that namespace, its MTU and its station
 * address, or a random one with the locally administered bit, as Linux's
 * eth_hw_addr_random gives; then register it (`netdev_register`), down.
 * Returns 0, -EINVAL for a name not a name, -EEXIST for one its namespace
 * has, or `netdev_register`'s error. Called as `netdev_register`.
 */
int netdev_link_register(struct netdev *nd, const struct netdev_link_kind *kind,
                         const struct netdev_link_args *a);

/** Whether `a` asks for its interface up: IFF_UP in its flags and in its
 * change mask, or in its flags with no mask, which Linux's
 * rtnl_dev_combine_flags takes as all. */
int netdev_link_args_up(const struct netdev_link_args *a);

/**
 * Make `port` a port of the bridge `master`, as IFLA_MASTER asks, or with
 * `master` NULL leave its bridge, as Linux's do_set_master; a port of
 * another bridge leaves that first. Returns 0; -EOPNOTSUPP for a `master`
 * whose kind takes no ports; -ELOOP for `port` the bridge itself or a
 * bridge; -EINVAL for `lo`, an interface of IP datagrams or one of another
 * namespace; or the kind's error. The caller has the configuration's lock.
 */
int netdev_set_master(struct netdev *port, struct netdev *master);

/** Whether `port`, once in the network namespace `to`, may join `master`,
 * NULL to leave its bridge, as `netdev_set_master` judges it there: 0, or
 * its error but the kind's, with nothing changed. */
int netdev_master_ok(const struct netdev *port, const struct netdev *master,
                     const struct netns *to);

/** Tell the bridge of `port`, if it has one, that `port` changed
 * (`port_changed`). */
void netdev_port_changed(struct netdev *port);

/* The kinds of link that may be registered. */
#define NETDEV_LINK_KINDS_MAX 8

/**
 * Add `kind`, which stays in use for the life of the kernel. A part's start
 * calls this at boot (component.h), so the list takes no lock. Returns 0,
 * -EINVAL for a NULL `kind`, name or `newlink`, -EEXIST for a name already
 * registered, or -ENOSPC past NETDEV_LINK_KINDS_MAX.
 */
int netdev_register_link_kind(const struct netdev_link_kind *kind);

/** The registered kind named by the `len` bytes at `name`, a trailing NUL
 * among them or not, or NULL. */
const struct netdev_link_kind *netdev_link_kind_find(const char *name, uint32_t len);

/* What Linux gives its loopback interface: the hardware type of its
 * address, all zeros, and its MTU. */
#define NETDEV_LOOPBACK_TYPE 772
#define NETDEV_LOOPBACK_MTU  65536

/* Linux's other hardware types of an interface's address (ARPHRD_*): a
 * card's Ethernet, and none for an interface with `l3` set. */
#define NETDEV_ETHER_TYPE 1
#define NETDEV_NONE_TYPE  65534

/* The hardware type of `nd`'s address, Linux's `dev->type`, and the bytes
 * of the address, its `addr_len`: none on an interface with `l3` set. */
#define NETDEV_TYPE(nd) \
    ((nd)->loopback ? NETDEV_LOOPBACK_TYPE : (nd)->l3 ? NETDEV_NONE_TYPE : NETDEV_ETHER_TYPE)
#define NETDEV_ADDR_LEN(nd) ((nd)->l3 ? 0 : 6)

/* The MTUs a card's interface may have, Linux's for Ethernet: the least
 * every IPv4 host must carry (RFC 791) and the most a frame without jumbo
 * support holds. */
#define NETDEV_ETH_MTU_MIN 68
#define NETDEV_ETH_MTU_MAX 1500

/** Whether `nd` may take the MTU `mtu`: within NETDEV_ETH_MTU_MIN to
 * NETDEV_ETH_MTU_MAX on a card, or to the card's own `mtu_max` when it has
 * one, and only NETDEV_LOOPBACK_MTU on `lo`. */
int netdev_mtu_ok(const struct netdev *nd, uint32_t mtu);

/**
 * Set `nd`'s MTU to `mtu`, as SIOCSIFMTU and netlink's IFLA_MTU ask, when
 * `netdev_mtu_ok` allows it. What leaves the interface afterwards obeys
 * it: IPv4 fragments and refuses by it, IPv6 takes it as the link's, and
 * TCP offers and sends segments that fit it. The MTU is the program's
 * (`mtu_set`), and a bridge `nd` is a port of hears of it
 * (`netdev_port_changed`). Takes `net_lock`, so that a frame on its way sees
 * one MTU. Returns 0, or -EINVAL for an MTU out of range. The caller has the
 * configuration's lock.
 */
int netdev_set_mtu(struct netdev *nd, uint32_t mtu);

/** The number of Ethernet and attached radio interfaces, `lo` not counted. The
 * stack, which routes only through cards and also runs in interrupts,
 * counts interfaces by this. */
int netdev_count(void);

/** Whether the caller is in the first network namespace, whose interfaces
 * and tables are the machine's (proc/ns.h), or acts in it (`net_ns_lend`). */
int net_ns_seen(void);

/** The caller's network namespace, NULL for the first and for a caller
 * with no process, as the interfaces' `ns` names it: the one lent to it for
 * the call (`net_ns_lend`), else its own. */
const struct netns *net_ns_here(void);

/**
 * Lend the network namespace `ns` to the caller until `net_ns_return`, so
 * that what it does meanwhile, `net_ns_here`, `net_ns_seen` and `net_admin`
 * among it, is done in `ns`, as Linux answers a netlink request in its
 * socket's namespace whatever the writer's. Returns 1 when lent, or 0 when the
 * caller acts in `ns` already or has no process and nothing was lent. The loan
 * is in the thread's own record and takes no reference, which the socket has.
 */
int net_ns_lend(struct netns *ns);

/** End the loan `net_ns_lend` made to the caller. */
void net_ns_return(void);

/**
 * The caller's network namespace's own `lo`, or NULL in the first, whose
 * `lo` is `netdev_loopback`. It has index 1, which a program finds by its
 * name, by that index and through NETLINK_ROUTE, and which no listing of
 * the machine's interfaces counts: `netdev_seen_count` and
 * `netdev_seen_at` give the namespace's other interfaces. It reaches 127/8
 * while it is up with an address.
 */
struct netdev *netif_ns_lo(void);

/** The `lo` of the network namespace `ns`: `netdev_loopback` for NULL, the
 * first, and the namespace's own otherwise. That one has index 1, reaches
 * 127/8 while it is up with an address and ::1 while it is up, and is not
 * among the machine's interfaces that `netdev_at` lists. */
struct netdev *netif_lo_of(const struct netns *ns);

/** Bring the namespace `lo` `nd` up or down. Up gives it 127.0.0.1/8 when it
 * has no IPv4 address and ::1 when IPv6 is not disabled on it
 * (`nd6_disabled`), as Linux's inetdev and addrconf do; down keeps both. 0, or
 * `netconf_room6`'s error with nothing changed. */
int netif_ns_lo_set_up(struct netdev *nd, int up);

/** Whether the caller may change its network namespace's interfaces: it
 * holds CAP_NET_ADMIN in the user namespace that owns it. */
int net_admin(void);

/** The number of interfaces the caller sees, those of its network
 * namespace (`net_ns_here`): the cards, the interfaces registered since and
 * `lo` after them in the first; in another its interfaces and its own `lo`
 * last. The calls that list interfaces to a program count them by this and
 * take each from `netdev_seen_at`. */
int netdev_seen_count(void);

/** The caller's interface `n`, from 0, of the `netdev_seen_count`, in the
 * order `netdev_at` lists them, a namespace's own `lo` last; NULL past
 * them. */
struct netdev *netdev_seen_at(int n);

/** The caller's interface of index `index`: its namespace's `lo` for 1 in a
 * namespace but the first, else the interface `netdev_by_index` gives when
 * it is in the caller's namespace; NULL for none. */
struct netdev *netdev_seen_by_index(int index);

/** Interface `n`, from 0, of every network namespace: cards, attached
 * radios, then `lo`; NULL past them. A namespace's own `lo` is not listed. */
struct netdev *netdev_at(int n);

/** The number of interfaces `netdev_at` lists, which is netdev_seen_count()
 * in the first network namespace while no interface is in another. */
int netdev_listed(void);

/* The index of every network namespace's `lo`, Linux's LOOPBACK_IFINDEX; the
 * cards are numbered from the next. */
#define NETDEV_LOOPBACK_INDEX 1

/**
 * `lo`, the loopback interface, listed after the cards, or NULL before the
 * probe. Its index is NETDEV_LOOPBACK_INDEX, and it has 127.0.0.1/8 and is
 * always up. A datagram to this machine goes through the IP layer's loopback
 * backlog (`ip_tx_from`), which counts it as `lo`'s traffic, and never
 * through `lo`'s `tx`, so no route names `lo` and a frame a packet socket
 * sends on it is dropped. An address, a route or taking it down is refused,
 * EOPNOTSUPP.
 */
struct netdev *netdev_loopback(void);

/** Make `nd` a loopback interface named `lo` of index `index`, down and with
 * no address: the start of the machine's `lo`, and the whole of a network
 * namespace's (`netif_ns_lo_new`, proc/ns.h). Its counts are the NR_CPUS
 * zeroed records at `cpus`, which last as long as it does. */
void netdev_loopback_init(struct netdev *nd, int index, union netdev_lo_cpu *cpus);

/** Fill `*out` with what `nd`'s card counts, zeros where it counts nothing or
 * does not answer: the driver's `counters`, asked for one reader at a time,
 * since a card may have one place to write them. Process context outside every
 * bracket; the caller holds the interface (`netdev_hold`). May sleep. */
void netdev_counters(const struct netdev *nd, struct netdev_counters *out);

/** The counts of `nd` at one moment, `lo`'s added up over the processors.
 * Takes `net_lock`. */
void netdev_stats_read(const struct netdev *nd, struct netdev_stats *out);

/** The interface of that name in the caller's network namespace
 * (`netdev_by_name_in`), or NULL. */
struct netdev *netdev_by_name(const char *name);

/** Copy the name of `nd` to `out`, whole though a rename comes between. The
 * caller keeps the interface: by a hold, a bracket, the configuration's lock or
 * a lock its end waits for. */
void netdev_name_copy(const struct netdev *nd, char out[NETDEV_NAME_SIZE]);

/** The interface of that name in the network namespace `ns`, NULL for the
 * first, its `lo` among them, or NULL. Names are unique within a
 * namespace, and two namespaces may each have an `eth0`. */
struct netdev *netdev_by_name_in(const struct netns *ns, const char *name);

/**
 * The network namespace that `id` names, a process's id for `by_fd` 0, as
 * the caller sees ids, else a descriptor of the caller's open on a
 * namespace, as Linux's rtnl_link_get_net finds the target of a move: 0
 * with `*to` set, NULL for the first; -ESRCH for no such process, -EBADF for
 * no such descriptor, -EINVAL for a descriptor open on something else, or
 * -EPERM for a caller without CAP_NET_ADMIN over the namespace. The caller has
 * the configuration's lock, and `*to` is good until it lets go, since the end
 * of a namespace takes that lock (`netdev_ns_gone`); no reference is given.
 */
int net_ns_named(int by_fd, uint32_t id, const struct netns **to);

/**
 * Move `nd` into the network namespace `to`, NULL for the first, as Linux's
 * dev_change_net_namespace: it is taken down, loses its addresses, routes,
 * neighbours and IPv6 state as `netdev_withdraw` takes them, and then
 * belongs to `to` alone, under the index it has. 0, or -EINVAL for a `lo` or
 * an interface marked `ns_local`, which stays, -EEXIST when `to` has an
 * interface of its name, or 0 at once when it is there already. The caller
 * has the configuration's lock and a reference to `to`.
 */
int netdev_move(struct netdev *nd, const struct netns *to);

/** Whether `netdev_move` would move `nd` to `to`: 0, or the error it would
 * return, with nothing changed. */
int netdev_move_ok(const struct netdev *nd, const struct netns *to);

/**
 * The network namespace `ns` ends: each interface in it is removed when its
 * kind of link has a `dellink` or it is a TUN or TAP (`tap_ns_gone`), as
 * Linux deletes the virtual ones, and moved back to the first namespace
 * otherwise, a card under a name of `netdev_name_eth`'s when the first has
 * its own; the routes, rules and IPv4 and IPv6 settings of the namespace go
 * with it (`netdev_route_ns_gone`, `net_rule_ns_gone`, `netconf_ns_gone`,
 * `nd6_ns_gone`). Nobody holds one of its interfaces or its `lo` when this
 * returns. Called from `net_ns_gone`, in process context with no lock of the
 * network's; takes the configuration's lock.
 */
void netdev_ns_gone(const struct netns *ns);

/**
 * The interface a datagram for `dst` leaves by, and in `*via` the next hop,
 * a gateway or `dst` itself: among the routes of interfaces that are up
 * whose prefix covers `dst`, the longest prefix, then the lowest metric,
 * then the first found (route.c). Counts the lookup in
 * `net_mib`'s `route_lookups`, and one that finds no route in its
 * `route_misses`.
 *
 * @return the interface, or NULL when no route covers `dst`; `*via` is
 *         filled only when one does.
 */
struct netdev *netdev_route(uint32_t dst, uint32_t *via);

/**
 * `netdev_route` among the routes of the card of index `ifindex` alone, as
 * for a socket bound to it with SO_BINDTODEVICE; any card's when it is 0.
 * When none of the card's routes covers `dst`, the card is returned with
 * `dst` as the next hop, as Linux takes the destination of a bound socket
 * to be on the link when the table has no route for it there. NULL when no
 * route covers `dst` with `ifindex` 0, or when `ifindex` names no card that
 * is up; `lo` is no card, so a socket bound to it reaches only itself.
 */
struct netdev *netdev_route_on(uint32_t dst, int ifindex, uint32_t *via);

/* A route as a reader of the table sees it: packets for `dst`/`mask` leave
 * by the interface of index `ifindex`, to `gw`, or straight to themselves
 * on the link when it is 0, from `src`. `kind` is NETDEV_RT_LINK for the
 * subnet an address implies, NETDEV_RT_DEFAULT for an interface's gateway,
 * NETDEV_RT_ADDED for one a program added, and NETDEV_RT_LOCAL or
 * NETDEV_RT_BROADCAST for one of the local table; the two implied kinds
 * have a `metric` of 0. */
#define NETDEV_RT_LINK      0
#define NETDEV_RT_DEFAULT   1
#define NETDEV_RT_ADDED     2
#define NETDEV_RT_LOCAL     3
#define NETDEV_RT_BROADCAST 4

/* A route's type, Linux's RTN_ number. A route of the last four types has
 * no interface and no gateway, and is kept on `lo`: a lookup that takes one
 * fails, or for a throw route goes on at the next rule (rule.h). */
#define NETDEV_RTN_UNICAST     1
#define NETDEV_RTN_LOCAL       2
#define NETDEV_RTN_BROADCAST   3
#define NETDEV_RTN_BLACKHOLE   6
#define NETDEV_RTN_UNREACHABLE 7
#define NETDEV_RTN_PROHIBIT    8
#define NETDEV_RTN_THROW       9

struct netdev_rt {
    uint32_t dst, mask, gw, metric, src;
    int ifindex;
    int kind;
    uint8_t proto, scope;
    uint8_t type;     /* NETDEV_RTN_*; 0 asks for any in a deletion */
    uint32_t table;   /* NET_TABLE_* (rule.h) or a numbered table; 0 is the main */
    uint32_t prefsrc; /* specified source, or zero for source selection */
};

/** Select the route to dst. On success copy its gateway and source to row. */
struct netdev *netdev_route_lookup(uint32_t dst, int ifindex, struct netdev_rt *row);

/**
 * Select the route to `dst` for a datagram that carries the packet mark
 * `mark`, through the rules (rule.h) and the tables of the network
 * namespace `ip_ns` (ip.h), the one the stack sends or delivers for. The
 * rules match the mark and choose the tables read: in each table, among the
 * routes of interfaces that are up,
 * and of the interface of index `ifindex` alone when it is not 0, that
 * cover `dst`, the longest prefix, then the lowest metric, then the first
 * found. A route of a type that has no interface matches whatever
 * `ifindex` is. With no route, a socket bound to a card reaches `dst` on
 * its link, as `netdev_route_on` says. The send path passes the socket's
 * mark (`ip_mark`, ip.h), and `netdev_route_lookup` passes 0.
 *
 * @return the interface, or NULL when no route is taken.
 */
struct netdev *netdev_route_lookup_mark(uint32_t dst, int ifindex, uint32_t mark,
                                        struct netdev_rt *row);

/**
 * Select the route of a datagram received by the interface of index `iif`
 * from `src` to `dst`, which is not this machine's, with the packet mark
 * `mark` the hooks of PRE_ROUTING left it, for forwarding, as Linux's
 * ip_route_input_slow does: the rules of `ip_ns` match `iif`, `src` and the
 * mark, and the tables they name are read as `netdev_route_lookup_mark`
 * reads them. With a unicast route, returns its interface with the route in
 * `*best`; otherwise NULL, with `best->type` the type of the route or rule
 * that ended the lookup, NETDEV_RTN_BLACKHOLE, NETDEV_RTN_UNREACHABLE or
 * NETDEV_RTN_PROHIBIT, or 0 when nothing covers `dst`. Enters a bracket
 * itself (`net_enter`), and the caller is in one, to use what it returns.
 */
struct netdev *netdev_route_input(uint32_t dst, uint32_t src, int iif, uint32_t mark,
                                  struct netdev_rt *best);

/** Fill `*out` with route `n` of the main table of the network namespace
 * `ns`, from 0, and return 1; 0 past the last. The routes addresses and
 * gateways imply come first, interface by interface, then the added ones.
 * The `_in` calls take the namespace, those without it the caller's
 * (`net_ns_here`). */
int netdev_route_at_in(const struct netns *ns, int n, struct netdev_rt *out);
int netdev_route_at(int n, struct netdev_rt *out);

/** `netdev_route_at` of the routes of the tables but the main and the
 * local, which programs alone add. */
int netdev_route_other_at_in(const struct netns *ns, int n, struct netdev_rt *out);
int netdev_route_other_at(int n, struct netdev_rt *out);

/** Enumerate the local table, with each shared route listed once. */
int netdev_local_route_at_in(const struct netns *ns, int n, struct netdev_rt *out);
int netdev_local_route_at(int n, struct netdev_rt *out);

/** Change a local-table route under net_lock, including an address route,
 * of `nd`'s namespace, or the caller's for a NULL `nd`. */
int netdev_local_route_change(struct netdev *nd, const struct netdev_rt *r, int del, int replace);

/** Return the device of an added local or broadcast route of `ip_ns`
 * covering dst. */
struct netdev *netdev_added_local(uint32_t dst, int kind);

/** Install or change address slot a's prefix metric under net_lock.
 * fresh distinguishes insertion from replacement of an existing address. */
void netdev_prefix_metric(struct netdev *nd, int a, uint32_t metric, int fresh);

/** Whether `nd` has an implied link route to exactly `dst`/`mask`.
 * Call under net_lock. */
int netdev_has_link_route(const struct netdev *nd, uint32_t dst, uint32_t mask);

/**
 * Add a route to `dst`/`mask` by `nd`, through `gw` or on the link when it
 * is 0, of `metric`; with `replace`, an added route of the same prefix and
 * metric, by any interface, is changed to this one instead of refused.
 * Returns 0, or -EINVAL for a mask that is not contiguous or a destination
 * with bits outside it, -ENETUNREACH for a gateway none of `nd`'s subnets
 * has, -EEXIST for an added route of that prefix and metric, -ENOBUFS, noted
 * by `call_refused_note`, when the heap has no room for it. Call under
 * net_lock.
 */
int netdev_route_add(struct netdev *nd, uint32_t dst, uint32_t mask, uint32_t gw, uint32_t metric,
                     int replace);

/** Remove the first added route to `dst`/`mask` by `nd`, or by any
 * interface when it is NULL, through `gw` unless it is 0: 0, or -ESRCH when
 * there is none. Call under net_lock. */
int netdev_route_del(struct netdev *nd, uint32_t dst, uint32_t mask, uint32_t gw);

/** The gateway of `nd`'s default route: its own, else that of its added
 * default route of the lowest metric, as a DHCP client adds at a metric of
 * its own; 0 for none. Call under net_lock. */
uint32_t netdev_default_gateway(const struct netdev *nd);

/** Drop device routes on last address removal (all) or link down.
 * Host-scope routes survive link down. Call under net_lock. */
void netdev_route_flush(struct netdev *nd, int all);

/** Remove the added routes of the network namespace `ns` whose preferred
 * source is `ip`, once no interface of `ns` has that address: another
 * namespace may have it too, and keeps its routes. Call under net_lock. */
void netdev_route_lost_source(const struct netns *ns, uint32_t ip);

/** Remove the IPv4 and IPv6 routes of the network namespace `ns`, which has
 * ended, those of its `lo` among them. Call under net_lock. */
void netdev_route_ns_gone(const struct netns *ns);

/** Change a route of the main or a numbered table, the main for a `table`
 * of 0, under net_lock, in `nd`'s namespace, or the caller's for a NULL
 * `nd`. A route of a type with no interface takes the namespace's `lo` as
 * `nd`. Delete matches the supplied selectors, with scope 255 and zero
 * protocol, metric and type as wildcards. An addition finds the route of
 * the same prefix and metric, one an address implies among them, whatever
 * the new route's type: -EEXIST, or with `replace` the new route in its
 * place. */
int netdev_route_change(struct netdev *nd, const struct netdev_rt *r, int del, int replace);

/** Whether a direct route on the device can resolve a gateway. */
int netdev_gateway_reachable(const struct netdev *nd, uint32_t gw);

/** The IPv4 destination of address `a` (-1 for the first), the local address
 * when there is no distinct peer. This is Linux's IFA_ADDRESS. */
static __inline__ uint32_t netdev_addr_dst(const struct netdev *nd, int a)
{
    uint32_t peer = a < 0 ? nd->peer : nd->peer2[a];

    if (peer || NETDEV_ADDR4(nd, a + 1).zero_peer)
        return peer;
    return a < 0 ? nd->ip : nd->ip2[a];
}

/** Whether an IPv4 address implies a link route to `dst`/`mask`.
 * A host prefix implies one only when it names a distinct peer. */
static __inline__ int netdev_addr_has_route(uint32_t ip, uint32_t dst, uint32_t mask)
{
    return ip != 0 && ((dst & mask) >> 24) != 0 && (mask != 0xFFFFFFFFu || dst != ip);
}

/** Index of the primary address sharing this destination prefix. */
static __inline__ int netdev_primary_slot(const struct netdev *nd, int a)
{
    int i;
    uint32_t mask = a < 0 ? nd->mask : nd->mask2[a];
    uint32_t dst = netdev_addr_dst(nd, a);
    for (i = -1; i < a; i++) {
        if ((i < 0 ? nd->mask : nd->mask2[i]) == mask &&
            ((netdev_addr_dst(nd, i) ^ dst) & mask) == 0) {
            return i;
        }
    }
    return a;
}

/** Whether an earlier address supplies the prefix route for slot a. */
static __inline__ int netdev_secondary(const struct netdev *nd, int a)
{
    return netdev_primary_slot(nd, a) != a;
}

/* Whether a subnet of the contiguous `mask` has a network and a broadcast
 * address: whether its prefix is 1 to 30. Every address of a /31 is a host
 * (RFC 3021), as the one of a /32 is, and Linux gives neither a broadcast
 * address. */
#define NETDEV_MASK_HAS_BROADCAST(mask) ((mask) != 0u && ((mask) | 1u) != 0xFFFFFFFFu)

/** The configured broadcast attribute, including an ioctl-derived one. */
static __inline__ uint32_t netdev_addr_brd(const struct netdev *nd, int a)
{
    uint32_t mask = a < 0 ? nd->mask : nd->mask2[a];
    uint32_t ip = a < 0 ? nd->ip : nd->ip2[a];
    if (NETDEV_ADDR4(nd, a + 1).given_broadcast) {
        return NETDEV_ADDR4(nd, a + 1).broadcast;
    }
    return ip && !nd->l3 && !nd->loopback && NETDEV_MASK_HAS_BROADCAST(mask) ? ip | ~mask : 0;
}

/** Address of the local-table route of kind bit, or zero if absent. */
static __inline__ uint32_t netdev_addr_local(const struct netdev *nd, int a, int bit)
{
    uint32_t ip = a < 0 ? nd->ip : nd->ip2[a];
    uint32_t mask = a < 0 ? nd->mask : nd->mask2[a];
    uint32_t dst = netdev_addr_dst(nd, a);
    if (!ip || (NETDEV_ADDR4(nd, a + 1).deleted & bit))
        return 0;
    if (bit == ADDR4_LOCAL)
        return ip;
    if (!nd->up)
        return 0;
    if (bit == ADDR4_BROADCAST) {
        uint32_t brd = netdev_addr_brd(nd, a);
        return brd == 0xffffffffu ? 0 : brd;
    }
    return NETDEV_MASK_HAS_BROADCAST(mask) && ((dst & mask) >> 24) && !netdev_secondary(nd, a)
               ? dst | ~mask
               : 0;
}

/**
 * Give `nd` room for at least `n` IPv4 addresses after its first, keeping
 * those it holds; with `n` of 0 and none held, free the room. The room
 * grows by doubling, so that adding addresses one at a time copies each a
 * bounded number of times. Returns 0, or -ENOBUFS, noted by
 * `call_refused_note`, when the heap has no room, as Linux's inet_rtm_newaddr
 * answers it, leaving `nd` as it was. The caller holds net_lock.
 */
int netdev_addr4_room(struct netdev *nd, int n);

/**
 * Give `nd` room for at least `n` IPv6 addresses, keeping those it holds;
 * with `n` of 0 and none held, free the room. Returns 0, or -ENOBUFS, noted by
 * `call_refused_note`, when the heap has no room, leaving `nd` as it was. The
 * caller holds net_lock.
 */
int netdev_addr6_room(struct netdev *nd, int n);

/** Free what `nd`'s address and group arrays hold, once its addresses and
 * groups are gone, before its record is freed or cleared. */
void netdev_addr_free(struct netdev *nd);

/** Whether `ip` is one of `nd`'s addresses, its first or another; 0 for a
 * NULL `nd` or an `ip` of 0. */
int netdev_holds(const struct netdev *nd, uint32_t ip);

/** Whether `ip` is on one of `nd`'s subnets or peer prefixes. A /32
 * puts only a distinct peer on the link. */
int netdev_on_link(const struct netdev *nd, uint32_t ip);

/**
 * The source address a route of scope `scope` (Linux's RT_SCOPE_ numbers)
 * through `nd` gives, Linux's inet_select_addr: of `nd`'s primary
 * addresses of that scope or wider, the first whose subnet or peer prefix
 * holds `hop`, or the first of them when `hop` is 0 or none holds it; with
 * none, the first primary address of another interface of `nd`'s network
 * namespace, in order, of that scope or wider and not of link scope; 0 with
 * none at all.
 */
uint32_t netdev_source(const struct netdev *nd, uint32_t hop, int scope);

/** Whether `ip` is an address of one of the cards' interfaces, which makes
 * a datagram to it this machine's. `lo`'s 127.0.0.1 is not counted. */
int netdev_owns(uint32_t ip);

/** The card of the network namespace `ip_ns` (ip.h) one of whose addresses
 * is `ip`, Linux's ip_dev_find, or NULL; `lo`'s 127.0.0.1 is not counted. */
struct netdev *netdev_holder(uint32_t ip);

/** Whether `ip` is 255.255.255.255 or the broadcast address of a subnet
 * one of the cards' interfaces is on. */
int netdev_is_broadcast(uint32_t ip);

/** The address entry of `nd` that is `addr`, tentative or not, or NULL;
 * NULL for a NULL `nd`. */
struct netdev_addr6 *netdev_addr6_of(struct netdev *nd, const uint8_t *addr);

/** Whether `addr` is an IPv6 address of `nd` that is no longer tentative,
 * and so a destination `nd` accepts and a source it may send from. */
int netdev_holds6(struct netdev *nd, const uint8_t *addr);

/** The interface of the network namespace `ip_ns`, a card's or its `lo`,
 * that is up and holds `addr` as `netdev_holds6` judges, or NULL. */
struct netdev *netdev_owner6(const uint8_t *addr);

/** Give `nd` room for `n` more IPv6 multicast groups than it is a member of.
 * Returns 0, or -ENOBUFS, noted by `call_refused_note`, when the heap has no
 * room, leaving `nd` as it was. The caller holds net_lock. */
int netdev_group6_room(struct netdev *nd, int n);

/**
 * Make `nd` a member of the IPv6 multicast group `group`, or count one more
 * join of a group it is a member of. Returns 0, -EINVAL for an address that
 * is no group or a NULL `nd`, or -ENOBUFS, noted by `call_refused_note`, when
 * the heap has no room for another group. Call under net_lock.
 */
int netdev_join6(struct netdev *nd, const uint8_t *group);

/** Take back one join of `group` on `nd`, which stops being a member when
 * the last goes; nothing for a group it is not a member of. Call under
 * net_lock. */
void netdev_leave6(struct netdev *nd, const uint8_t *group);

/** Whether `nd` is a member of the IPv6 multicast group `group`. */
int netdev_member6(const struct netdev *nd, const uint8_t *group);

/** The first Ethernet or radio interface, or NULL when none is registered. */
struct netdev *netdev_first(void);

/**
 * Bring up every card the drivers find, and `lo` after them.
 *
 * The drivers are asked in the order of the table in netdev.c, each for its
 * cards from the first until it answers `NETDEV_ABSENT`. A card that comes
 * up is the next interface, `eth0` upward with indexes from 2, and the
 * first one's station address is copied to `net_mac`. A card that fails is
 * stopped and the next card asked; a driver is given up after
 * `NETDEV_CARDS` failures, and the probe ends once `NETDEV_CARDS` cards are
 * up.
 * `rach2.nicfail=N` on the boot line makes the Nth card to come up, from 0,
 * fail. `netdev_error` gives the reason of the last failure. Called once,
 * from `init_network` at boot.
 *
 * @return 1 when at least one card came up, 0 when none did.
 */
int netdev_probe(void);

/**
 * Send one frame by `nd`'s driver, as its `tx` does.
 *
 * @return `NETDEV_TX_OK`, or `NETDEV_TX_DROPPED` when the driver refused the
 *         frame, `nd` is NULL or its driver has no `tx`.
 */
int netdev_tx(struct netdev *nd, const uint8_t *data, uint16_t len);

/** The name of `nd`'s driver, such as "e1000" or "loopback", or "none" for
 * NULL. */
const char *netdev_name(struct netdev *nd);

/** The reason the last probe's last failed card gave, or "no supported
 * network card" when no card failed; the boot logs it when no card came
 * up. */
const char *netdev_error(void);

/** Log the detail lines of `nd`'s card; nothing for NULL or `lo`. */
void netdev_print_info(struct netdev *nd);

/**
 * Stop `nd`'s card with its driver's `stop`, so that it no longer reads or
 * writes memory; nothing for NULL or `lo`.
 *
 * `kernel_shutdown` stops every card this way after its last log line,
 * which the e1000's and the RTL8168's `stop` wait to send. The card is
 * unusable afterwards: a card left a bus master would go on writing into
 * its rings while the machine resets.
 */
void netdev_stop(struct netdev *nd);

/**
 * Ask `nd`'s card about its link, as its driver's `link` does.
 *
 * @return 1 with `*out` filled, or 0 when `nd` is NULL or its card cannot
 *         report its link, `lo` among them.
 */
int netdev_link(const struct netdev *nd, struct netdev_link *out);

/**
 * Whether the interface is running: the link's state where the card
 * reports one, and 1 where it cannot, `lo` included; 0 for NULL. An
 * interface that is up and running reports `IFF_RUNNING`. ethernet.c sends
 * no frame on an interface that is not running. A card's link found up is
 * taken as up for two seconds (NETDEV_CARRIER_TICKS, netdev.c) without
 * asking the card again, unless its driver reports a change
 * (`netdev_carrier_changed`); a link found down is asked about at each
 * call, so that one coming up is seen at once.
 */
int netdev_running(const struct netdev *nd);

/**
 * Let go of the card of `nd`, an interface of the probe's, so that another
 * driver, vfio-pci above all, can take the function: the interface is set
 * down and keeps its name and index. Its addresses and routes are removed.
 * It drops frames and refuses a request to bring it up. The driver stops
 * the card and releases the PCI function. Return zero on success or
 * -ENODEV for an absent, released or unstoppable card. The caller has the
 * configuration's lock. Waits for whoever holds the interface, who may be
 * asking the card, and for the card to drain.
 */
int netdev_release(struct netdev *nd);

/**
 * Take back the card `netdev_release` let go: the function is brought to
 * D0, the driver starts it again from whatever state its last owner left,
 * with a second try after 100 ms, and the interface, still down, is the
 * card's once more. `driver` is the name /sys shows the function bound to,
 * or NULL for none. 0; -ENODEV for a card that is not away; -EBUSY while
 * another driver has the function; -EIO when it does not start, or the
 * error of `sysfs_pci_bind` when /sys cannot show it bound, with the card
 * stopped and left away either way. Called as `netdev_release`.
 */
int netdev_reclaim(struct netdev *nd, const char *driver);

/** Make /sys/bus/pci/drivers/e1000 and r8169, each with `bind` and
 * `unbind`, and show each of their cards bound. Called once at boot, after
 * the probe and with /sys ready; a failure is logged. */
void netdev_sys_start(void);

/** Forget the carrier `nd`'s last reading kept, so that the next
 * `netdev_running` asks the card, and have IPv6 look at the links at the next
 * tick (`nd6_link_changed`). A driver calls it at each change of the link,
 * which nothing else looks for; a change that follows from another
 * interface's, as a bridge's from its port's, needs no call. Any context;
 * nothing for NULL. */
void netdev_carrier_changed(struct netdev *nd);

/**
 * Hold `nd`, which the caller found in the bracket it is still in, so that it
 * and its driver stay past the bracket's end, as Linux's `dev_hold`: its
 * record is not freed or used again, and its card is not stopped by
 * `netdev_release`, until `netdev_put`. The interface may leave the list and
 * change its name, its namespace and its addresses meanwhile. The holder may
 * sleep, but takes neither the configuration's lock nor the stations', which
 * the interface's end has while it waits for the hold.
 */
void netdev_hold(struct netdev *nd);

/** Give a hold of `netdev_hold` back, as Linux's `dev_put`; nothing of `nd` is
 * touched after it. Any context that may wake a thread. */
void netdev_put(struct netdev *nd);

/** Hold every interface the caller sees, at one moment, and put them in `all`
 * in the order `netdev_seen_at` lists them: their number. The caller gives each
 * back (`netdev_put`). */
int netdev_seen_hold(struct netdev *all[NETDEV_SLOTS]);

/** The caller's interface of index `index`, as `netdev_seen_by_index` gives
 * it, held, or NULL. */
struct netdev *netdev_index_get(int index);

/** The interface of index `index`, a card's or `lo`, or NULL. */
static __inline__ struct netdev *netdev_by_index(int index)
{
    struct netdev *nd;
    int i;

    for (i = 0; (nd = netdev_at(i)) != 0; ++i) {
        if (nd->index == index)
            return nd;
    }
    return 0;
}

/** Return the bounded protocol-table slot, including for static devices. */
static __inline__ int netdev_slot(const struct netdev *nd)
{
    return nd ? (nd->slot ? nd->slot : nd->index) : 0;
}

/**
 * Attach the caller's interface `nd` after the probe, as Linux's
 * register_netdev, listed after the cards there are: it is given the next
 * index, which no interface had before and none will have again, and a slot
 * of the protocols' tables that no listed interface holds. Its record must
 * stay valid until `netdev_unregister` returns. 0; -EINVAL for a record
 * without a `tx` or a name, or with a name an interface has; -ENOSPC with
 * NETDEV_MAX interfaces listed. The caller has the configuration's lock
 * (`net_config_lock`) and is outside a bracket.
 */
int netdev_register(struct netdev *nd);
/** Take `nd` off the list after its owner has cleared what the stack keeps
 * of it (`netdev_withdraw`): an attached interface, or a card of the probe's,
 * whose record is then never used again. No look-up finds it from then on, and
 * the call returns once nobody holds it (`netdev_hold`), so that its record may
 * be freed, as Linux's netdev_wait_allrefs waits. After its driver and its work
 * have stopped; the caller has the configuration's lock and is outside a
 * bracket, since this sleeps. */
void netdev_unregister(struct netdev *nd);
/**
 * Withdraw the card `nd`, as Linux's unregister_netdevice does once its
 * driver has stopped it: set it down, which drops what IPv6 learned on it,
 * remove its IPv6 routes, its added IPv4 routes and its address, forget its
 * neighbours and its IPv6 reassemblies, unbind the packet sockets bound to
 * it with ENETDOWN (`packet_dev_gone`), and take it off the list
 * (`netdev_unregister`). The interface is gone for every lookup by name and
 * index, and nobody holds it; netlink's listeners see the link and its
 * addresses go at their next comparison. Called as `netdev_unregister`.
 */
void netdev_withdraw(struct netdev *nd);

/** Whether the `len` bytes at `name`, which need no NUL, may name an
 * interface, as Linux's dev_valid_name judges: 1 to 15 bytes, not "." or
 * "..", and no '/', ':', NUL or white space. */
static __inline__ int netdev_name_ok(const char *name, uint32_t len)
{
    uint32_t i;

    if (len == 0 || len >= NETDEV_NAME_SIZE || (name[0] == '.' && len == 1) ||
        (name[0] == '.' && name[1] == '.' && len == 2)) {
        return 0;
    }
    for (i = 0; i < len; i++) {
        char c = name[i];

        if (c == '\0' || c == '/' || c == ':' || c == ' ' || (c >= '\t' && c <= '\r')) {
            return 0;
        }
    }
    return 1;
}

/**
 * Rename `nd` to the `len` bytes at `name`, as SIOCSIFNAME and RTM_SETLINK's
 * IFLA_IFNAME ask, Linux's dev_change_name: 0, also for its own name;
 * -EINVAL for a name `netdev_name_ok` refuses; -EOPNOTSUPP for a `lo`;
 * -EBUSY while the interface is up; -EEXIST for a name another interface
 * the caller sees has. The caller has the configuration's lock.
 */
int netdev_rename(struct netdev *nd, const char *name, uint32_t len);

/** Whether `nd` may take the name of `len` bytes at `name` once it is in
 * the network namespace `to`, as `netdev_rename` judges it there: 0, or its
 * error, with nothing changed. An interface that `netdev_move` takes to
 * another namespace goes down, so only one that stays is -EBUSY while up. */
int netdev_rename_ok(const struct netdev *nd, const struct netns *to, const char *name,
                     uint32_t len);

/** Name `nd` `ethN` for the lowest N no listed interface has, as Linux's
 * dev_alloc_name gives "eth%d", for a card that comes after the probe. */
void netdev_name_eth(struct netdev *nd);

#endif /* _NETDEV_H_ */
