/* tap.c: /dev/net/tun, Linux's TUN and TAP interfaces, as tap.h describes
 * them: the interfaces, their rings of frames for the reader, and the
 * descriptor's operations. */
#include "tap.h"
#include "netdev.h"
#include "../core/rxblock.h"
#include "../ethernet/ethernet.h"
#include "../net.h"
#include "../netconf.h"
#include "../socket/socket.h"
#include "../../fs/devfs.h"
#include "../../fs/file.h"
#include "../../io/poll.h"
#include "../../klog.h"
#include "../../lib/kerrno.h"
#include "../../lib/krandom.h"
#include "../../lib/kstring.h"
#include "../../lib/rcu.h"
#include "../../lib/spinlock.h"
#include "../../mm/kheap.h"
#include "../../mm/usercopy.h"
#include "../../proc/ns.h"
#include "../../proc/process.h"
#include "../../proc/wait_queue.h"
#include "../../fs/krffs.h"
#include "../../syscall.h"
#include "../../syscall_internal.h"

/* The longest frame an interface carries, without the frame check
 * sequence, and the room each ring slot takes. A TUN's frame is its
 * datagram behind the header `ethernet_tx` builds, which carries only the
 * EtherType. */
#define TAP_FRAME  (ETH_HDR_SIZE + ETH_MTU)
#define TAP_STRIDE 1536u
#define TAP_PAGES  ((TAP_RING * TAP_STRIDE + 4095u) / 4096u)

/* Linux's `struct tun_pi`, before each frame without IFF_NO_PI: a 16-bit
 * word of flags, TUN_PKT_STRIP when a read cut the frame short, and the
 * frame's protocol, big-endian. */
#define TUN_PKT_STRIP 0x0001u

/* The virtio header with IFF_VNET_HDR: Linux's `struct virtio_net_hdr` of
 * TAP_VNET_LEN bytes, then what TUNSETVNETHDRSZ adds, up to TAP_VNET_MAX
 * in all. Its 16-bit fields are little-endian, the processor's order, with
 * or without TUNSETVNETLE. */
#define TAP_VNET_LEN 10u
#define TAP_VNET_MAX 64u

/* The flags and GSO types of the header, and TUNSETOFFLOAD's flags
 * (linux/virtio_net.h, linux/if_tun.h). */
#define VNET_F_NEEDS_CSUM 0x01u
#define VNET_GSO_NONE     0u
#define VNET_GSO_TCPV4    1u
#define VNET_GSO_TCPV6    4u
#define VNET_GSO_ECN      0x80u
#define TUN_F_CSUM        0x01u
#define TUN_F_TSO4        0x02u
#define TUN_F_TSO6        0x04u
#define TUN_F_TSO_ECN     0x08u
#define TUN_F_UFO         0x10u
#define TUN_F_USO4        0x20u
#define TUN_F_USO6        0x40u

/* The room before a frame in a buffer, for the packet information and the
 * virtio header a read puts in front of it. */
#define TAP_HEAD (TAP_PI + TAP_VNET_MAX)

/* A frame buffer: the room before a frame, then the longest frame. Its block
 * has more, before what a write gives, for the record of a socket or of the
 * loopback backlog that keeps the frame with its block (core/rxblock.h). */
#define TAP_BUF   (TAP_HEAD + TAP_FRAME)
#define TAP_BLOCK (RX_BLOCK_HEAD + TAP_BUF)

/* The longest packet a write with the virtio header gives, one that TCP
 * segmentation cuts into frames: a TAP's Ethernet header, an IPv6 header
 * and the most an IP length field counts. A write past TAP_BUF is copied
 * into a buffer of TAP_BIG bytes. */
#define TAP_GSO_MAX (ETH_HDR_SIZE + 40u + 65535u)
#define TAP_BIG     (TAP_PI + TAP_VNET_MAX + TAP_GSO_MAX)

/* The flags of TUNSETIFF an interface keeps from its last attach, as
 * Linux's TUN_FEATURES, but those this device does not offer. */
#define TAP_KEPT (TAP_IFF_NO_PI | TAP_IFF_ONE_QUEUE | TAP_IFF_VNET_HDR)

/* Linux's `struct ifreq`: the name, then a union whose widest member, a
 * `struct ifmap` of two longs, makes it 32 bytes on i686 and 40 on x86-64;
 * an i386 caller's on x86-64 is 32, Linux's compat_ifreq. The flags are a
 * short at the union's start. */
struct tap_ifreq_shape {
    char name[16];
    union {
        uint8_t addr[16];
        struct {
            unsigned long mem_start, mem_end;
            unsigned short base_addr;
            unsigned char irq, dma, port;
        } map;
        uintptr_t data;
    } u;
};
#define TAP_IFNAME     16
#define TAP_IFR_MAX    ((uint32_t)sizeof(struct tap_ifreq_shape))
#define TAP_IFR_COMPAT 32u

/** The bytes of the caller's `struct ifreq`, as Linux's tun copies them
 * (`ifreq_len` in __tun_chr_ioctl). */
static uint32_t tap_ifr_size(void)
{
    uint32_t n = TAP_IFR_MAX;

    if (in_compat_syscall()) {
        n = TAP_IFR_COMPAT; /* equal to the native size on i686 */
    }
    return n;
}

/**
 * One interface. A record is taken from the heap when no record is free
 * and is never freed, since the ARP cache keeps a pointer to an interface's
 * name; an interface that is removed gives its record to the next
 * TUNSETIFF, so the interfaces at once are bounded by the stack's alone.
 */
struct tap {
    struct netdev nd;
    struct tap *next; /* on `taps`, every record registered once */
    int used;         /* the interface is registered, or `gone` */
    int attached;     /* a descriptor holds it, so it has a carrier */
    int persist;      /* TUNSETPERSIST: it outlives its descriptor */
    /* Its network namespace ended (`tap_ns_gone`), which withdrew the
     * interface while a descriptor held it: the descriptor has none, and
     * its close gives the record back. Set before the interface goes, so
     * that a frame given under `net_lock` finds either it or this. */
    int gone;
    /* TAP_IFF_TUN or TAP_IFF_TAP, which the interface was made as, and the
     * TAP_KEPT flags of the TUNSETIFF that last attached it. */
    uint16_t flags;
    /* TUNSETOWNER's user and TUNSETGROUP's group, kernel ids, or -1 for
     * none: who may attach the interface without CAP_NET_ADMIN. */
    int64_t owner, group;
    /* The ring: TAP_RING slots of TAP_STRIDE bytes, taken when the record
     * makes an interface; `count` frames from slot `head`, each of `len`
     * bytes. */
    uint8_t *frames;
    int ring_kept; /* an interface was registered with the ring, which stays */
    uint16_t len[TAP_RING];
    uint32_t head, count;
    struct tap_file *file; /* the open that holds it, while `attached` */
    /* Two frame buffers kept between calls, one for a read and one for a
     * write, so that neither allocates for each frame. */
    uint8_t *spare[2];
    uint8_t *big;                /* a buffer of TAP_BIG bytes, kept between writes */
    struct tap_backend *backend; /* takes the frames in place of the reader */
    /* The bytes of the virtio header with IFF_VNET_HDR, TUNSETVNETHDRSZ's,
     * TAP_VNET_LEN at first, and TUNSETVNETLE's flag, which changes nothing
     * on a little-endian processor. */
    uint16_t vnet_size;
    uint8_t vnet_le;
};

static struct tap *taps;

/* One open of /dev/net/tun, Linux's `struct tun_file`: every descriptor of
 * the open file description has it as its `priv`, so that a descriptor
 * duplicated before TUNSETIFF shares the interface the call gives. */
struct tap_file {
    struct rcu_head rcu; /* first, for the free after a grace period */
    struct tap *t;       /* the interface; NULL before TUNSETIFF */
    /* The reader and the pollers wait here, and an O_ASYNC of the open stands
     * here, before TUNSETIFF as after it. */
    wait_queue_t wq;
};

/** Free the open whose record is at `head`, once no frame's sender can be at
 * its queue (`tap_tx`). */
static void tap_file_free(struct rcu_head *head)
{
    kfree(head);
}

/** The interface of the descriptor `e`, an open of /dev/net/tun, or NULL
 * before TUNSETIFF and once its namespace ended. */
static struct tap *tap_file_of(const fd_entry_t *e)
{
    struct tap *t = e->priv ? ((const struct tap_file *)e->priv)->t : 0;

    return t && !t->gone ? t : 0;
}

/* Guards every ring and spare buffer; taken with interrupts off, since a
 * frame is sent from interrupt handlers too. */
static struct spinlock tap_lock = SPINLOCK_INIT_NAMED("tap_lock");

/** A frame buffer of TAP_BLOCK bytes: a spare of `t`, or a new one; NULL
 * when the heap has none. */
static uint8_t *buf_take(struct tap *t)
{
    uint32_t flags = spin_lock_irqsave(&tap_lock);
    uint8_t *b = 0;
    int i;

    for (i = 0; i < 2 && !b; i++) {
        b = t->spare[i];
        t->spare[i] = 0;
    }
    spin_unlock_irqrestore(&tap_lock, flags);
    return b ? b : (uint8_t *)kmalloc(TAP_BLOCK);
}

/** Give `b` back: kept as a spare of `t` when one is missing, else freed. */
static void buf_give(struct tap *t, uint8_t *b)
{
    uint32_t flags = spin_lock_irqsave(&tap_lock);
    int i;

    for (i = 0; i < 2 && b; i++) {
        if (!t->spare[i]) {
            t->spare[i] = b;
            b = 0;
        }
    }
    spin_unlock_irqrestore(&tap_lock, flags);
    kfree(b);
}

/** A buffer for a write of `len` bytes: `buf_take`'s up to TAP_BUF, with
 * RX_BLOCK_HEAD bytes of its block before it, else one of TAP_BIG bytes, the
 * kept one of `t` or a new one; NULL when the heap has none. */
static uint8_t *write_take(struct tap *t, uint32_t len)
{
    uint32_t flags;
    uint8_t *b;

    if (len <= TAP_BUF) {
        b = buf_take(t);
        return b ? b + RX_BLOCK_HEAD : 0;
    }
    flags = spin_lock_irqsave(&tap_lock);
    b = t->big;
    t->big = 0;
    spin_unlock_irqrestore(&tap_lock, flags);
    return b ? b : (uint8_t *)kmalloc(TAP_BIG);
}

/** Give back the buffer `b` of `write_take` for `len` bytes. */
static void write_give(struct tap *t, uint8_t *b, uint32_t len)
{
    uint32_t flags;

    if (len <= TAP_BUF) {
        buf_give(t, b - RX_BLOCK_HEAD);
        return;
    }
    flags = spin_lock_irqsave(&tap_lock);
    if (!t->big) {
        t->big = b;
        b = 0;
    }
    spin_unlock_irqrestore(&tap_lock, flags);
    kfree(b);
}

/**
 * Shape the frame of `len` bytes at `b + TAP_HEAD` as a reader is given it,
 * as Linux's tun_put_user: a TUN's datagram without the header before it;
 * with IFF_VNET_HDR a virtio header before that, of `vnet_size` bytes, all
 * 0: no checksum left to the reader and no segmentation, since every frame
 * is whole; and without IFF_NO_PI a `struct tun_pi` first, whose protocol
 * is the frame's EtherType and whose flags are TUN_PKT_STRIP when `room`,
 * the reader's bytes, is short of the whole. `*p` is set to the first byte;
 * the bytes shaped, or -EINVAL for room short of the packet information or
 * of the virtio header after it, as Linux's. The frame of a TUN is at least
 * a header long.
 */
static int32_t tap_out(const struct tap *t, uint8_t *b, uint32_t len, uint32_t room, uint8_t **p)
{
    uint8_t *f = b + TAP_HEAD;
    uint32_t vnet = (t->flags & TAP_IFF_VNET_HDR) ? t->vnet_size : 0;
    uint8_t proto[2];
    uint16_t pf = 0;

    proto[0] = f[12];
    proto[1] = f[13];
    if (t->flags & TAP_IFF_TUN) {
        f += ETH_HDR_SIZE;
        len -= ETH_HDR_SIZE;
    }
    if (vnet) {
        f -= vnet;
        k_memset(f, 0, vnet);
        len += vnet;
    }
    *p = f;
    if (t->flags & TAP_IFF_NO_PI) {
        return room < vnet ? -EINVAL : (int32_t)len;
    }
    if (room < TAP_PI || room - TAP_PI < vnet) {
        return -EINVAL;
    }
    if (room < TAP_PI + len) {
        pf = TUN_PKT_STRIP;
    }
    f -= TAP_PI;
    k_memcpy(f, &pf, 2); /* host order, as Linux's */
    f[2] = proto[0];
    f[3] = proto[1];
    *p = f;
    return (int32_t)(TAP_PI + len);
}

/** Offer the frame of `len` bytes at `f` to the backend of `t`, shaped as
 * a reader would be given it (`tap_out`): 1 when it took it. Called with
 * the ring's lock held, whose holder alone uses the buffer of the shape. */
static int tap_backend_give(struct tap *t, const uint8_t *f, uint16_t len)
{
    static uint8_t shaped[TAP_BUF];
    uint8_t *p = (uint8_t *)shaped;
    int32_t n = len;

    if ((t->flags & (TAP_IFF_TUN | TAP_IFF_NO_PI | TAP_IFF_VNET_HDR)) != TAP_IFF_NO_PI) {
        k_memcpy(shaped + TAP_HEAD, f, len);
        n = tap_out(t, shaped, len, TAP_BUF, &p);
        f = p;
    }
    return t->backend->rx(t->backend, f, (uint16_t)n);
}

/**
 * The driver table's `tx`: put the frame in the ring for the reader.
 *
 * A frame sent while no descriptor holds the interface, or while the ring
 * is full, is dropped, which the caller counts. Called from system calls
 * and interrupt handlers; it does not sleep. The open may close once the
 * ring's lock is let go, so the wake is in a reader's section of RCU.
 */
static int tap_tx(void *dev, const uint8_t *data, uint16_t len)
{
    struct tap *t = (struct tap *)dev;
    struct tap_file *file = 0;
    uint32_t flags;

    if (len > TAP_FRAME || len < ETH_HDR_SIZE) {
        return NETDEV_TX_DROPPED;
    }
    rcu_read_lock();
    flags = spin_lock_irqsave(&tap_lock);
    if (t->backend && t->attached && t->count == 0 && tap_backend_give(t, data, len)) {
        spin_unlock_irqrestore(&tap_lock, flags);
        rcu_read_unlock();
        return NETDEV_TX_OK;
    }
    if (t->attached && t->frames && t->count < TAP_RING) {
        uint32_t slot = (t->head + t->count) % TAP_RING;

        k_memcpy(t->frames + slot * TAP_STRIDE, data, len);
        t->len[slot] = len;
        t->count++;
        file = t->file;
    }
    spin_unlock_irqrestore(&tap_lock, flags);
    if (file) {
        wq_wake(&file->wq, WQ_DATA);
    }
    rcu_read_unlock();
    return file ? NETDEV_TX_OK : NETDEV_TX_DROPPED;
}

/** The driver table's `link`: the carrier is the descriptor. The speed is
 * the 10 Mbit/s Linux's tun driver reports, which limits nothing. */
static int tap_link(void *dev, struct netdev_link *out)
{
    struct tap *t = (struct tap *)dev;

    out->up = t->attached;
    out->mbps = 10;
    out->full_duplex = 1;
    return 1;
}

static const struct netdev_ops tap_ops = {"tap", 0, tap_tx, 0, tap_link, 0, 0, 0, 0};

/** The interface of that name among this file's, or NULL. Under the
 * configuration's lock. */
static struct tap *tap_named(const char *name)
{
    struct netdev *nd = netdev_by_name(name);

    return nd && nd->ops == &tap_ops ? (struct tap *)nd->dev : 0;
}

/**
 * Make the interface `name`, a TUN or a TAP as `type` says, in a free
 * record, or a new one when every record is used, and register it: the
 * record, or NULL with `*err` set to -ENOMEM for a record or ring the heap
 * cannot give, or `netdev_register`'s error, -ENOSPC once the stack has as
 * many interfaces as it takes. A record keeps its ring once an interface is
 * registered with it, and gives back a ring, or a new record, it made for a
 * registration that failed. The caller has the configuration's lock, which
 * guards the list of records and `used`. The interface starts down with no
 * owner or group; a TAP has a random station address with the locally
 * administered bit, as Linux gives one, and a TUN, an interface of IP
 * datagrams (`l3`), none.
 */
static struct tap *tap_make(const char *name, uint16_t type, int32_t *err)
{
    struct tap *t;
    int rc, fresh = 0;

    for (t = taps; t && t->used; t = t->next) {
    }
    if (!t) {
        t = (struct tap *)kzalloc(sizeof(*t));
        fresh = 1;
    }
    if (t && !t->frames) {
        t->frames = (uint8_t *)kalloc_pages(TAP_PAGES, 0);
    }
    if (!t || !t->frames) {
        if (fresh) {
            kfree(t);
        }
        *err = -ENOMEM;
        return 0;
    }
    k_memset(&t->nd, 0, sizeof(t->nd));
    t->nd.ns = net_ns_here();
    t->nd.ops = &tap_ops;
    t->nd.dev = t;
    t->nd.pci_key = -1;
    t->nd.mtu = NETDEV_ETH_MTU_MAX;
    t->nd.l3 = type == TAP_IFF_TUN;
    k_strncpy(t->nd.name, name, sizeof(t->nd.name) - 1);
    if (!t->nd.l3) {
        krandom_bytes(t->nd.mac, 6);
        t->nd.mac[0] = (uint8_t)((t->nd.mac[0] & 0xfeu) | 0x02u);
    }
    t->head = 0;
    t->count = 0;
    t->attached = 0;
    t->persist = 0;
    t->gone = 0;
    t->flags = type;
    t->owner = -1;
    t->group = -1;
    t->vnet_size = TAP_VNET_LEN;
    t->vnet_le = 0;
    rc = netdev_register(&t->nd);
    if (rc < 0) {
        if (!t->ring_kept) {
            kfree_pages(t->frames, TAP_PAGES);
            t->frames = 0;
        }
        if (fresh) {
            kfree(t);
        }
        *err = rc;
        return 0;
    }
    t->used = 1;
    t->ring_kept = 1;
    if (fresh) {
        t->next = taps;
        taps = t;
    }
    return t;
}

/**
 * Withdraw the interface of `t` from the stack (`netdev_withdraw`), as the
 * radio layer withdraws its interface (wireless/wiphy.c), and free the
 * record for the next TUNSETIFF, which finds nobody holding the interface.
 */
static void tap_remove(struct tap *t)
{
    netdev_withdraw(&t->nd);
    klog(KLOG_INFO, "tap", "%s: removed", t->nd.name);
    t->used = 0;
}

/** Whether TUNSETIFF's `flags` ask for what this device offers: one
 * queue. */
static int tap_flags_ok(uint16_t flags)
{
    return !(flags & TAP_IFF_MULTI_QUEUE);
}

/** Whether the caller is in the group `gid`, a kernel id, by its effective
 * group or a supplementary one, as Linux's in_egroup_p. */
static int tap_in_group(uint32_t gid)
{
    uint32_t i;

    if (current_proc->cred->egid == gid) {
        return 1;
    }
    for (i = 0; i < current_proc->cred->ngroups; i++) {
        if (current_proc->cred->groups[i] == gid) {
            return 1;
        }
    }
    return 0;
}

/** Whether the caller may not attach `t`, as Linux's tun_not_capable: an
 * owner or group is set that the caller is not, and it lacks the privilege
 * to change the interfaces. */
static int tap_not_capable(const struct tap *t)
{
    return ((t->owner >= 0 && (int64_t)current_proc->cred->euid != t->owner) ||
            (t->group >= 0 && !tap_in_group((uint32_t)t->group))) &&
           !net_admin();
}

/** The first '%' of `s`, or NULL. */
static const char *tap_percent(const char *s)
{
    for (; *s; s++) {
        if (*s == '%') {
            return s;
        }
    }
    return 0;
}

/** The number sscanf reads back, through a template, from the name the
 * template gives the digit `i`: the digit and the digits that follow the
 * template's `%d`, or -1 past two digits. */
static int tap_scan_back(int i, const char *tail)
{
    int v = i;

    for (; *tail >= '0' && *tail <= '9'; tail++) {
        v = v * 10 + (*tail - '0');
        if (v > 99) {
            return -1;
        }
    }
    return v;
}

/**
 * The name TUNSETIFF's `name` asks for, in `out`. An empty name is
 * `dflt`, "tun%d" or "tap%d" as Linux's; a name with a '%' is a template,
 * whose one `%d` takes a digit as Linux's __dev_alloc_name chooses it: a
 * number is taken
 * when the name it gives exists and reads back through the template, with
 * sscanf, as that number, and the first number not taken is the one, or
 * ENFILE when its name exists. A digit after the `%d` is read back with
 * the number, so a00 takes 0 from a%d0 and a01 takes none from a%d1.
 * 0; -EINVAL for a name, or a template once filled in, longer than the
 * kernel's interfaces hold, one `netdev_name_ok` refuses, or a '%' that is
 * not one `%d`; -ENFILE.
 */
static int32_t tap_pick_name(const char *name, const char *dflt, char *out)
{
    const char *pct, *tail;
    uint32_t max = (uint32_t)sizeof(taps->nd.name) - 1;
    int i, head;

    if (name[0] == '\0') {
        name = dflt;
    }
    if (!netdev_name_ok(name, (uint32_t)k_strlen(name))) {
        return -EINVAL;
    }
    pct = tap_percent(name);
    if (!pct) {
        if (k_strlen(name) > max) {
            return -EINVAL;
        }
        k_strncpy(out, name, TAP_IFNAME - 1);
        out[TAP_IFNAME - 1] = '\0';
        return 0;
    }
    tail = pct + 2;
    if (pct[1] != 'd' || tap_percent(tail) || k_strlen(name) - 1 > max) {
        return -EINVAL;
    }
    head = (int)(pct - name);
    for (i = 0; i < 10; i++) {
        k_memcpy(out, name, (size_t)head);
        out[head] = (char)('0' + i);
        k_memcpy(out + head + 1, tail, k_strlen(tail) + 1);
        if (!netdev_by_name(out) || tap_scan_back(i, tail) != i) {
            break;
        }
    }
    return i == 10 || netdev_by_name(out) ? -ENFILE : 0;
}

/**
 * Find or make the interface the `ifreq` `ifr` names, with the flags `flags`,
 * for an open that has none: the record in `*tp` and 0, or the error
 * `tap_set_iff` gives. The caller has the configuration's lock, so that the
 * interface found, or the name found free, is still so when it is attached.
 */
static int32_t tap_iff_find(const uint8_t *ifr, uint16_t flags, struct tap **tp)
{
    char name[TAP_IFNAME];
    uint16_t type;
    int32_t err;

    if (netdev_by_name((const char *)ifr)) {
        if (flags & TAP_IFF_TUN_EXCL) {
            return -EBUSY;
        }
        *tp = tap_named((const char *)ifr);
        if (!*tp || !(flags & (*tp)->flags & (TAP_IFF_TUN | TAP_IFF_TAP))) {
            return -EINVAL;
        }
        if (tap_not_capable(*tp)) {
            return -EPERM;
        }
        if (!tap_flags_ok(flags)) {
            return -EINVAL;
        }
        return (*tp)->attached ? -EBUSY : 0;
    }
    if (!net_admin()) {
        return -EPERM;
    }
    type = (flags & TAP_IFF_TUN) ? TAP_IFF_TUN : (flags & TAP_IFF_TAP) ? TAP_IFF_TAP : 0;
    if (!type || !tap_flags_ok(flags)) {
        return -EINVAL;
    }
    err = tap_pick_name((const char *)ifr, type == TAP_IFF_TUN ? "tun%d" : "tap%d", name);
    if (err != 0) {
        return err;
    }
    *tp = tap_make(name, type, &err);
    return *tp ? 0 : err;
}

/**
 * TUNSETIFF: give the descriptor `e` the interface the `ifreq` at `arg`
 * names, as Linux's tun_set_iff, and write its name back, with the flags as
 * the caller gave them. An interface of that name is attached when it is a
 * TUN asked for with IFF_TUN or a TAP asked for with IFF_TAP and the caller
 * is the owner and in the group it has, of those TUNSETOWNER and
 * TUNSETGROUP gave it, or has the privilege to change the interfaces
 * (`tap_not_capable`); else a TUN, or a TAP for IFF_TAP alone, is made,
 * named as `tap_pick_name` says. The attach keeps IFF_NO_PI, IFF_ONE_QUEUE
 * and IFF_VNET_HDR of the call for the interface. Names are those of the
 * caller's network namespace, where a new interface is made. -EEXIST for
 * an open that has had an interface, as Linux's; for a name an interface
 * has, -EBUSY under IFF_TUN_EXCL, -EINVAL for an interface of another
 * kind, -EPERM for a caller who may not attach it and -EBUSY for one
 * another descriptor holds; else -EPERM without the privilege to make one
 * and -EINVAL for a call with neither IFF_TUN nor IFF_TAP or a name
 * `tap_pick_name` refuses; -EINVAL for IFF_MULTI_QUEUE, which this device
 * does not offer; else `tap_make`'s error.
 *
 * All but the copies is done under the configuration's lock, as Linux's
 * __tun_chr_ioctl does it under its rtnl_lock, so that two calls, on
 * descriptors of one open or for one name, come one after the other. A record
 * and its ring are made only for a request that passed the checks, so a
 * refused one takes no memory.
 */
static int32_t tap_set_iff(fd_entry_t *e, uintptr_t arg)
{
    uint8_t ifr[TAP_IFR_MAX];
    struct tap_file *file = (struct tap_file *)e->priv;
    struct tap *t = 0;
    uint16_t flags;
    uint32_t irq, size = tap_ifr_size();
    int32_t rc;

    k_memset(ifr, 0, sizeof(ifr));
    if (copy_from_user(ifr, (const void __user *)arg, size) != 0) {
        return -EFAULT;
    }
    k_memcpy(&flags, ifr + TAP_IFNAME, 2);
    ifr[TAP_IFNAME - 1] = 0;
    net_config_lock();
    rc = file && file->t ? -EEXIST : tap_iff_find(ifr, flags, &t);
    if (rc == 0) {
        irq = spin_lock_irqsave(&tap_lock);
        t->head = 0;
        t->count = 0;
        t->attached = 1;
        t->file = file;
        t->flags = (uint16_t)((t->flags & (TAP_IFF_TUN | TAP_IFF_TAP)) | (flags & TAP_KEPT));
        spin_unlock_irqrestore(&tap_lock, irq);
        netdev_carrier_changed(&t->nd);
        file->t = t;
        klog(KLOG_INFO, "tap", "%s: attached", t->nd.name);
        k_memset(ifr, 0, TAP_IFNAME);
        k_strncpy((char *)ifr, t->nd.name, TAP_IFNAME - 1);
    }
    net_config_unlock();
    return rc != 0 ? rc : copy_to_user((void __user *)arg, ifr, size) != 0 ? -EFAULT : 0;
}

/** The wait condition of a read: a frame is queued, or the interface left
 * its descriptor. */
static int tap_readable(void *arg)
{
    struct tap *t = (struct tap *)arg;

    return t->count != 0 || !t->attached;
}

/**
 * Take the next frame of the descriptor `e`'s interface into a buffer of
 * `buf_take`'s, at TAP_HEAD bytes into it so that `tap_out` can shape it,
 * waiting for one unless the descriptor does not block: 0 with `*tp`,
 * `*bp` and `*np` set, the caller to give the buffer back with
 * `buf_give`; -EBADFD before TUNSETIFF or once the interface left the
 * descriptor; -EAGAIN with no frame on a descriptor that does not block;
 * -EINTR when a signal ends the wait; -ENOMEM.
 */
static int32_t tap_take(fd_entry_t *e, struct tap **tp, uint8_t **bp, uint32_t *np)
{
    struct tap *t = tap_file_of(e);
    uint8_t *b;
    uint32_t flags;

    if (!t) {
        return -EBADFD;
    }
    b = buf_take(t);
    if (!b) {
        return -ENOMEM;
    }
    for (;;) {
        int got = 0, gone;
        int32_t r;

        flags = spin_lock_irqsave(&tap_lock);
        if (t->count) {
            *np = t->len[t->head];
            k_memcpy(b + TAP_HEAD, t->frames + t->head * TAP_STRIDE, *np);
            t->head = (t->head + 1) % TAP_RING;
            t->count--;
            got = 1;
        }
        gone = !t->attached;
        spin_unlock_irqrestore(&tap_lock, flags);
        if (got) {
            *tp = t;
            *bp = b;
            return 0;
        }
        r = gone ? -EBADFD : (e->ofd->status_flags & OFD_NONBLOCK) ? -EAGAIN : 0;
        if (r == 0 && wq_wait_event(&((struct tap_file *)e->priv)->wq, tap_readable, t) < 0) {
            r = -EINTR;
        }
        if (r != 0) {
            buf_give(t, b);
            return r;
        }
    }
}

/**
 * Read one frame, shaped as `tap_out` says, whole, or its first `count`
 * bytes when the buffer is shorter, as Linux's tun does; errors as
 * `tap_take`, or -EINVAL from `tap_out` or -EFAULT, which lose the frame,
 * as Linux's do.
 */
static int32_t tap_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct tap *t;
    uint8_t *b, *p;
    uint32_t n;
    int32_t r = tap_take(e, &t, &b, &n);

    if (r != 0) {
        return r;
    }
    r = tap_out(t, b, n, count, &p);
    if (r > 0) {
        n = (uint32_t)r < count ? (uint32_t)r : count;
        r = copy_to_user(buf, p, n) != 0 ? -EFAULT : (int32_t)n;
    }
    buf_give(t, b);
    return r;
}

int32_t tap_readv(struct fd_entry *e, const struct kernel_iovec *iov, int count)
{
    struct tap *t;
    uint8_t *b, *p;
    uint32_t n, room = 0, at = 0;
    int32_t r = tap_take(e, &t, &b, &n);
    int i;

    if (r != 0) {
        return r;
    }
    for (i = 0; i < count && room < TAP_BUF; i++) {
        room += iov[i].iov_len < TAP_BUF ? (uint32_t)iov[i].iov_len : TAP_BUF;
    }
    r = tap_out(t, b, n, room, &p);
    if (r < 0) {
        buf_give(t, b);
        return r;
    }
    n = (uint32_t)r;
    r = 0;
    for (i = 0; i < count && at < n; i++) {
        uint32_t len = iov[i].iov_len < n - at ? (uint32_t)iov[i].iov_len : n - at;

        if (len != 0 && copy_to_user((void __user *)iov[i].iov_base, p + at, len) != 0) {
            r = -EFAULT;
            break;
        }
        at += len;
    }
    buf_give(t, b);
    return r != 0 ? r : (int32_t)at;
}

/** The bytes of the packet information and the virtio header before each
 * frame a write of `t` gives. */
static uint32_t tap_before(const struct tap *t)
{
    return ((t->flags & TAP_IFF_NO_PI) ? 0u : TAP_PI) +
           ((t->flags & TAP_IFF_VNET_HDR) ? (uint32_t)t->vnet_size : 0u);
}

/** The fewest bytes a write of `t` holds that `tap_inject` reads: the
 * packet information without IFF_NO_PI, the virtio header with
 * IFF_VNET_HDR, then a TAP's Ethernet header or a TUN's first byte, whose
 * IP version it judges. */
static uint32_t tap_least(const struct tap *t)
{
    return tap_before(t) + ((t->flags & TAP_IFF_TUN) ? 1u : (uint32_t)ETH_HDR_SIZE);
}

/** The most bytes a write of `t` holds that `tap_inject` reads: what comes
 * before the frame, then a TAP's frame of 1514 bytes or a TUN's datagram of
 * 1500, or with IFF_VNET_HDR a packet TCP segmentation cuts, of up to
 * TAP_GSO_MAX bytes for a TAP and an IP header and 65535 more for a TUN. */
static uint32_t tap_most(const struct tap *t)
{
    if (t->flags & TAP_IFF_VNET_HDR) {
        return tap_before(t) + TAP_GSO_MAX - ((t->flags & TAP_IFF_TUN) ? ETH_HDR_SIZE : 0u);
    }
    return tap_before(t) + ((t->flags & TAP_IFF_TUN) ? (uint32_t)ETH_MTU : (uint32_t)TAP_FRAME);
}

/** Give the interface `t` the `len` bytes of a write in the buffer `b` of
 * `write_take` (`tap_inject`), and give the buffer back unless who keeps the
 * frame has it. */
static int32_t write_inject(struct tap *t, uint8_t *b, uint32_t len)
{
    struct rx_block block;
    int32_t r;

    block.mem = b - RX_BLOCK_HEAD;
    block.size = TAP_BLOCK;
    r = tap_inject(t, b, len, len <= TAP_BUF ? &block : 0);
    if (len > TAP_BUF || block.mem) {
        write_give(t, b, len);
    }
    return r;
}

int32_t tap_writev(struct fd_entry *e, const struct kernel_iovec *iov, int count, uint32_t total)
{
    struct tap *t = tap_file_of(e);
    uint8_t *b;
    uint32_t at = 0;
    int i;

    if (!t) {
        return -EBADFD;
    }
    if (total < tap_least(t) || total > tap_most(t)) {
        return tap_inject(t, 0, total, 0);
    }
    b = write_take(t, total);
    if (!b) {
        return -ENOMEM;
    }
    for (i = 0; i < count; i++) {
        if (iov[i].iov_len != 0 &&
            copy_from_user(b + at, (const void __user *)iov[i].iov_base, iov[i].iov_len) != 0) {
            write_give(t, b, total);
            return -EFAULT;
        }
        at += (uint32_t)iov[i].iov_len;
    }
    return write_inject(t, b, total);
}

struct tap *tap_of(const struct fd_entry *e)
{
    return tap_is(e) ? tap_file_of(e) : 0;
}

const char *tap_name(const struct tap *t)
{
    return t->nd.name;
}

int tap_backend_set(struct tap *t, struct tap_backend *b)
{
    uint32_t flags = spin_lock_irqsave(&tap_lock);
    int r = 0;

    if (b && t->backend && t->backend != b) {
        r = -EBUSY;
    } else if (b && t->gone) {
        r = -ENOTSOCK;
    } else {
        t->backend = b;
    }
    spin_unlock_irqrestore(&tap_lock, flags);
    return r;
}

void tap_backend_drain(struct tap *t)
{
    uint32_t flags = spin_lock_irqsave(&tap_lock);

    while (t->backend && t->count != 0 &&
           tap_backend_give(t, t->frames + t->head * TAP_STRIDE, t->len[t->head])) {
        t->head = (t->head + 1) % TAP_RING;
        t->count--;
    }
    spin_unlock_irqrestore(&tap_lock, flags);
}

/* A frame for the stack, under net_lock: a TUN's datagram behind the
 * Ethernet header `ethernet_rx` reads, or a TAP's frame that a checksum or
 * a segmentation changes. */
static uint8_t tap_rx[TAP_FRAME];

/** The 16-bit little-endian field at `p`. */
static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

/** Add the `n` bytes at `p`, as big-endian 16-bit words, an odd last byte
 * padded with a zero, to the one's complement sum `sum`, unfolded. */
static uint32_t sum16(const uint8_t *p, uint32_t n, uint32_t sum)
{
    uint32_t i;

    for (i = 0; i + 1 < n; i += 2) {
        sum += (uint32_t)(p[i] << 8 | p[i + 1]);
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    if (n & 1u) {
        sum += (uint32_t)p[n - 1] << 8;
    }
    return sum;
}

/** The checksum to store of the unfolded sum `sum`: its one's complement,
 * folded to 16 bits, with 0xFFFF in place of 0, as Linux's CSUM_MANGLED_0,
 * which a reader adds up the same and UDP does not take for no checksum. */
static uint16_t sum_end(uint32_t sum)
{
    while (sum >> 16) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return sum == 0xFFFFu ? (uint16_t)0xFFFFu : (uint16_t)~sum;
}

/** Store `v` big-endian at `p`. */
static void be16_put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/** Give the stack the frame of `n` bytes at `f`, an Ethernet frame whose
 * IP header is at byte 14, counted dropped past what the interface
 * carries; `ethernet_rx` takes it in the interface's network namespace.
 * The caller holds net_lock. */
static void tap_deliver(struct tap *t, const uint8_t *f, uint32_t n)
{
    if (n > TAP_FRAME) {
        t->nd.rx_dropped++;
        return;
    }
    ethernet_rx(&t->nd, f, (uint16_t)n);
}

/** Copy the packet of `n` bytes at `pkt` into `tap_rx` as `ethernet_rx`
 * reads it: a TAP's frame as it is, a TUN's datagram behind an Ethernet
 * header of zeros but for the EtherType `proto`. Its own block is then a spare
 * one for who keeps the frame (`rx_block_done`). The frame's length, or 0
 * for one longer than the interface carries, counted as dropped. The
 * caller holds net_lock. */
static uint32_t tap_copy(struct tap *t, const uint8_t *pkt, uint32_t n, uint16_t proto)
{
    uint32_t pad = (t->flags & TAP_IFF_TUN) ? ETH_HDR_SIZE : 0;

    if (pad + n > TAP_FRAME) {
        t->nd.rx_dropped++;
        return 0;
    }
    k_memset(tap_rx, 0, pad);
    tap_rx[12] = (uint8_t)(proto >> 8);
    tap_rx[13] = (uint8_t)proto;
    k_memcpy(tap_rx + pad, pkt, n);
    rx_block_done();
    return pad + n;
}

/* A packet a write gives with the virtio header, as `tap_offload` reads
 * it: the header's fields, and where the packet's IP and TCP headers and
 * its payload start. */
struct tap_gso {
    uint8_t flags, type;
    uint16_t size, csum_start, csum_offset;
    uint32_t ip, tcp, data;
    int v6;
};

/** Read the virtio header at `h` for the packet of `n` bytes at `pkt`, of
 * an IP header at byte `ip`, into `*g`, as Linux's virtio_net_hdr_to_skb
 * judges it: 0, or -EINVAL for a GSO type but TCP's, a GSO size of 0, a
 * checksum or header past the packet, or a TCP packet whose IP header is
 * not IPv4's or IPv6's with TCP next. */
static int32_t tap_gso_read(const uint8_t *h, const uint8_t *pkt, uint32_t n, uint32_t ip,
                            struct tap_gso *g)
{
    uint32_t type;

    g->flags = h[0];
    g->type = h[1];
    g->size = le16(h + 4);
    g->csum_start = le16(h + 6);
    g->csum_offset = le16(h + 8);
    g->ip = ip;
    type = g->type & ~VNET_GSO_ECN;
    if ((g->flags & VNET_F_NEEDS_CSUM) && (uint32_t)g->csum_start + g->csum_offset + 2u > n) {
        return -EINVAL;
    }
    if (type == VNET_GSO_NONE) {
        return 0;
    }
    if ((type != VNET_GSO_TCPV4 && type != VNET_GSO_TCPV6) || g->size == 0 || n < ip + 40u) {
        return -EINVAL;
    }
    g->v6 = type == VNET_GSO_TCPV6;
    if (g->v6 ? (pkt[ip] >> 4) != 6 || pkt[ip + 6] != 6
              : (pkt[ip] >> 4) != 4 || pkt[ip + 9] != 6 || (pkt[ip] & 0x0fu) < 5) {
        return -EINVAL;
    }
    g->tcp = ip + (g->v6 ? 40u : (uint32_t)(pkt[ip] & 0x0fu) * 4u);
    if (n < g->tcp + 20u || n < g->tcp + (uint32_t)(pkt[g->tcp + 12] >> 4) * 4u ||
        (pkt[g->tcp + 12] >> 4) < 5) {
        return -EINVAL;
    }
    g->data = g->tcp + (uint32_t)(pkt[g->tcp + 12] >> 4) * 4u;
    return 0;
}

/** Fill in the TCP checksum of the segment whose IP header is at `ip` of
 * the frame `f`, TCP header at `tcp` and `len` bytes of TCP in all. */
static void tap_tcp_sum(uint8_t *f, uint32_t ip, uint32_t tcp, uint32_t len, int v6)
{
    uint32_t sum = v6 ? sum16(f + ip + 8, 32, 0) : sum16(f + ip + 12, 8, 0);

    sum += 6u + (len >> 16) + (len & 0xFFFFu);
    f[tcp + 16] = f[tcp + 17] = 0;
    be16_put(f + tcp + 16, sum_end(sum16(f + tcp, len, sum)));
}

/**
 * Give the stack the TCP packet of `n` bytes at `pkt`, read as `*g`, cut
 * into segments of `g->size` bytes of payload, as Linux's tcp_gso_segment
 * cuts one: each with the headers of the packet, its own IPv4 length,
 * identification and header checksum or IPv6 payload length, its sequence
 * number, FIN and PSH on the last alone, CWR on the first alone, and its
 * TCP checksum. A TUN's segments are put behind the Ethernet header
 * `ethernet_rx` reads, of protocol `proto`. The segments are one pass
 * (`ethernet_rx_begin`), so that TCP takes the packet as one, as on Linux,
 * which cuts it only for who cannot take it whole. The caller holds net_lock.
 */
static void tap_segment(struct tap *t, const uint8_t *pkt, uint32_t n, uint16_t proto,
                        const struct tap_gso *g)
{
    uint32_t pad = g->ip == 0 ? ETH_HDR_SIZE : 0, at, seq, id, chunk, len, i = 0;
    uint32_t ip = g->ip + pad, tcp = g->tcp + pad, data = g->data + pad;

    seq = (uint32_t)pkt[g->tcp + 4] << 24 | (uint32_t)pkt[g->tcp + 5] << 16 |
          (uint32_t)pkt[g->tcp + 6] << 8 | pkt[g->tcp + 7];
    id = (uint32_t)(pkt[g->ip + 4] << 8 | pkt[g->ip + 5]);
    ethernet_rx_begin();
    for (at = g->data; at < n; at += chunk, i++) {
        chunk = n - at < g->size ? n - at : g->size;
        if (data + chunk > TAP_FRAME) {
            t->nd.rx_dropped++;
            continue;
        }
        k_memset(tap_rx, 0, pad);
        tap_rx[12] = (uint8_t)(proto >> 8);
        tap_rx[13] = (uint8_t)proto;
        k_memcpy(tap_rx + pad, pkt, g->data);
        k_memcpy(tap_rx + data, pkt + at, chunk);
        len = data - tcp + chunk;
        if (g->v6) {
            be16_put(tap_rx + ip + 4, len);
        } else {
            be16_put(tap_rx + ip + 2, tcp - ip + len);
            be16_put(tap_rx + ip + 4, id + i);
            tap_rx[ip + 10] = tap_rx[ip + 11] = 0;
            be16_put(tap_rx + ip + 10, sum_end(sum16(tap_rx + ip, tcp - ip, 0)));
        }
        tap_rx[tcp + 4] = (uint8_t)((seq + i * g->size) >> 24);
        tap_rx[tcp + 5] = (uint8_t)((seq + i * g->size) >> 16);
        tap_rx[tcp + 6] = (uint8_t)((seq + i * g->size) >> 8);
        tap_rx[tcp + 7] = (uint8_t)(seq + i * g->size);
        if (at + chunk < n) {
            tap_rx[tcp + 13] &= (uint8_t)~0x09u; /* FIN and PSH */
        }
        if (i != 0) {
            tap_rx[tcp + 13] &= (uint8_t)~0x80u; /* CWR */
        }
        tap_tcp_sum(tap_rx, ip, tcp, len, g->v6);
        tap_deliver(t, tap_rx, data + chunk);
    }
    ethernet_rx_end();
}

/**
 * Give the stack the packet of `n` bytes at `pkt` that a write gave with
 * the virtio header `h`, as Linux's tun_get_user takes one: a TAP's frame,
 * or a TUN's datagram of protocol `proto`. A packet that asks for its
 * checksum has it filled in, over its bytes from `csum_start` to its end,
 * at `csum_offset` past that; a TCP packet whose payload is longer than
 * its GSO size is cut into segments (`tap_segment`). Returns 0, or -EINVAL
 * as `tap_gso_read` refuses the header, counted as a frame error. The
 * caller holds net_lock.
 */
static int32_t tap_offload(struct tap *t, const uint8_t *pkt, uint32_t n, uint16_t proto,
                           const uint8_t *h)
{
    uint32_t pad = (t->flags & TAP_IFF_TUN) ? ETH_HDR_SIZE : 0, m, at;
    struct tap_gso g;

    if (tap_gso_read(h, pkt, n, ETH_HDR_SIZE - pad, &g) != 0) {
        t->nd.rx_errors++;
        return -EINVAL;
    }
    if ((g.type & ~VNET_GSO_ECN) != VNET_GSO_NONE && n - g.data > g.size) {
        tap_segment(t, pkt, n, proto, &g);
        return 0;
    }
    m = tap_copy(t, pkt, n, proto);
    if (m != 0 && (g.flags & VNET_F_NEEDS_CSUM)) {
        at = pad + g.csum_start;
        be16_put(tap_rx + at + g.csum_offset, sum_end(sum16(tap_rx + at, m - at, 0)));
    }
    if (m != 0) {
        tap_deliver(t, tap_rx, m);
    }
    return 0;
}

/** Give the stack the packet of `n` bytes at `pkt`, of protocol `proto`,
 * that a write gave behind the virtio header `h`, or NULL for none: through
 * `tap_offload` for a header that asks for a checksum or a segmentation, or
 * as it is. 0, `tap_offload`'s -EINVAL, or -EBADFD once the interface's
 * namespace has ended. The caller holds net_lock. */
static int32_t tap_give(struct tap *t, const uint8_t *pkt, uint32_t n, uint16_t proto,
                        const uint8_t *h)
{
    uint32_t m;

    if (t->gone) {
        return -EBADFD;
    }
    if (h && (h[0] || h[1])) {
        return tap_offload(t, pkt, n, proto, h);
    }
    if (!(t->flags & TAP_IFF_TUN)) {
        tap_deliver(t, pkt, n);
        return 0;
    }
    m = tap_copy(t, pkt, n, proto);
    if (m != 0) {
        tap_deliver(t, tap_rx, m);
    }
    return 0;
}

/** `tap_give` of a packet that lies in `*block`, whose `mem` is NULL afterwards
 * when who keeps the packet has taken it; NULL for one that lies elsewhere. */
static int32_t tap_give_in(struct tap *t, const uint8_t *pkt, uint32_t n, uint16_t proto,
                           const uint8_t *h, struct rx_block *block)
{
    static const struct rx_block none = {0, 0};
    struct rx_block in = block ? *block : none;
    struct rx_blocks outer;
    int32_t r;

    rx_block_begin(&outer, in.mem, in.size);
    r = tap_give(t, pkt, n, proto, h);
    in.mem = (uint8_t *)rx_block_end(&outer);
    if (block) {
        *block = in;
    }
    return r;
}

int32_t tap_inject(struct tap *t, const uint8_t *frame, uint32_t len, struct rx_block *block)
{
    int tun = (t->flags & TAP_IFF_TUN) != 0;
    uint32_t pi = (t->flags & TAP_IFF_NO_PI) ? 0 : TAP_PI;
    uint32_t vnet = (t->flags & TAP_IFF_VNET_HDR) ? t->vnet_size : 0;
    uint32_t n, flags, most = tap_most(t) - tap_before(t);
    uint16_t proto = 0;
    const uint8_t *h = 0;
    int32_t r = (int32_t)len;

    if (len < pi + vnet || (!tun && len - pi - vnet < ETH_HDR_SIZE)) {
        return -EINVAL;
    }
    n = len - pi - vnet;
    if (frame) {
        proto = pi ? (uint16_t)(frame[2] << 8 | frame[3]) : 0;
        h = vnet ? frame + pi : 0;
        frame += pi + vnet;
    }
    if (frame && tun && !pi && n != 0 && n <= most) {
        proto = (frame[0] >> 4) == 4 ? ETH_TYPE_IP : (frame[0] >> 4) == 6 ? ETH_TYPE_IPV6 : 0;
    }
    flags = net_lock();
    if (tun && !pi && (n == 0 || (frame && n <= most && proto == 0))) {
        t->nd.rx_dropped++; /* no IP version, as Linux's tun_get_user */
        r = -EINVAL;
    } else if (!frame || n > most) {
        t->nd.rx_dropped++;
    } else {
        r = tap_give_in(t, frame, n, proto, h, block);
        r = r ? r : (int32_t)len;
    }
    net_unlock(flags);
    return r;
}

/**
 * Write one frame, which the interface receives (`tap_inject`): -EBADFD
 * before TUNSETIFF. A write too short for the interface's form, or longer
 * than it carries, is not copied in: `tap_inject` refuses the first and
 * counts the second as dropped and takes it, so that the writer goes on.
 */
static int32_t tap_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct tap *t = tap_file_of(e);
    uint8_t *b;

    if (!t) {
        return -EBADFD;
    }
    if (count < tap_least(t) || count > tap_most(t)) {
        return tap_inject(t, 0, count, 0);
    }
    b = write_take(t, count);
    if (!b) {
        return -ENOMEM;
    }
    if (copy_from_user(b, buf, count) != 0) {
        write_give(t, b, count);
        return -EFAULT;
    }
    return write_inject(t, b, count);
}

/** A descriptor is readable with a frame queued and always writable; one
 * with no interface reports an error, as Linux's does. The queue is the
 * open's from its beginning to its end. */
static short tap_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    struct tap *t = tap_file_of(e);

    *wq = &((struct tap_file *)e->priv)->wq;
    if (!t) {
        return POLLERR;
    }
    return (short)(events & ((t->count ? POLLIN : 0) | POLLOUT));
}

/** Whether `request` is one of the requests on an interface that
 * `tap_ioctl` takes. */
static int tap_request_known(uint32_t request)
{
    switch (request) {
    case TUNGETIFF:
    case TUNSETPERSIST:
    case TUNSETOFFLOAD:
    case TUNSETSNDBUF:
    case TUNGETSNDBUF:
    case TUNSETOWNER:
    case TUNSETGROUP:
    case TUNSETNOCSUM:
    case TUNSETDEBUG:
    case TUNSETLINK:
    case TUNSETVNETHDRSZ:
    case TUNGETVNETHDRSZ:
    case TUNSETVNETLE:
    case TUNGETVNETLE:
        return 1;
    default:
        return 0;
    }
}

/**
 * TUNSETOFFLOAD, as Linux's set_offload: the TUN_F_ flags at `arg` are
 * taken when each is one Linux takes and this device serves, TUN_F_CSUM,
 * with it TUN_F_TSO4, TUN_F_TSO6 and with either TUN_F_TSO_ECN, and
 * TUN_F_UFO, which Linux ignores. They change nothing a reader is given,
 * since every frame is whole with its checksum. -EINVAL for any other, and
 * for TUN_F_USO4 and TUN_F_USO6, since the device does not cut UDP
 * packets; a caller then sends them whole.
 */
static int32_t tap_set_offload(uintptr_t arg)
{
    if (arg & TUN_F_CSUM) {
        arg &= ~(uintptr_t)TUN_F_CSUM;
        if (arg & (TUN_F_TSO4 | TUN_F_TSO6)) {
            arg &= ~(uintptr_t)(TUN_F_TSO4 | TUN_F_TSO6 | TUN_F_TSO_ECN);
        }
        arg &= ~(uintptr_t)TUN_F_UFO;
    }
    return arg != 0 ? -EINVAL : 0;
}

/**
 * The virtio header's requests on `t`, each an `int` at `arg`, as Linux's:
 * TUNSETVNETHDRSZ sets the header's size, -EINVAL below TAP_VNET_LEN, or
 * above TAP_VNET_MAX, which Linux does not bound; TUNGETVNETHDRSZ reads
 * it; TUNSETVNETLE and TUNGETVNETLE set and read the flag for little-endian
 * fields. -EFAULT.
 */
static int32_t tap_vnet_ioctl(struct tap *t, uint32_t request, uintptr_t arg)
{
    int32_t v = 0;

    if ((request == TUNSETVNETHDRSZ || request == TUNSETVNETLE) &&
        copy_from_user(&v, (const void __user *)arg, sizeof(v)) != 0) {
        return -EFAULT;
    }
    switch (request) {
    case TUNSETVNETHDRSZ:
        if (v < (int32_t)TAP_VNET_LEN || v > (int32_t)TAP_VNET_MAX) {
            return -EINVAL;
        }
        t->vnet_size = (uint16_t)v;
        return 0;
    case TUNSETVNETLE:
        t->vnet_le = v != 0;
        return 0;
    case TUNGETVNETHDRSZ:
        v = t->vnet_size;
        break;
    default:
        v = t->vnet_le;
        break;
    }
    return copy_to_user((void __user *)arg, &v, sizeof(v)) != 0 ? -EFAULT : 0;
}

/**
 * The descriptor's control. TUNGETFEATURES answers IFF_TUN, IFF_TAP,
 * IFF_NO_PI and IFF_ONE_QUEUE and leaves out IFF_VNET_HDR, which TUNSETIFF
 * takes, so that a caller that asks for the header only when it is offered,
 * as QEMU does, gives frames no longer than the interface's; TUNSETOFFLOAD
 * as `tap_set_offload`; the virtio header's size and byte order as
 * `tap_vnet_ioctl`; TUNSETOWNER and TUNSETGROUP keep the user or group,
 * -EINVAL for an id the caller's namespace does not map, as Linux's; the
 * send buffer and the debug and checksum words are taken and ignored;
 * big-endian fields and a second queue are -EINVAL, as on a Linux built
 * without TUN_VNET_CROSS_LE. -EBADFD for a request that needs the
 * interface before TUNSETIFF, -ENOTTY for any other request.
 */
static int32_t tap_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    struct tap *t = tap_file_of(e);
    uint8_t ifr[TAP_IFR_MAX];
    uint32_t word;
    uint16_t flags;
    int64_t id;

    switch (request) {
    case TUNGETFEATURES:
        word = TAP_IFF_TUN | TAP_IFF_TAP | TAP_IFF_NO_PI | TAP_IFF_ONE_QUEUE;
        return copy_to_user((void __user *)arg, &word, sizeof(word)) != 0 ? -EFAULT : 0;
    case TUNSETIFF:
        return tap_set_iff(e, arg);
    case TUNSETVNETBE:
    case TUNGETVNETBE:
    case TUNSETQUEUE:
        return -EINVAL;
    default:
        break;
    }
    if (!tap_request_known(request)) {
        return -ENOTTY;
    }
    if (!t) {
        return -EBADFD;
    }
    switch (request) {
    case TUNGETIFF:
        k_memset(ifr, 0, sizeof(ifr));
        k_strncpy((char *)ifr, t->nd.name, TAP_IFNAME - 1);
        flags = (uint16_t)(t->flags | (t->persist ? TAP_IFF_PERSIST : 0));
        k_memcpy(ifr + TAP_IFNAME, &flags, 2);
        return copy_to_user((void __user *)arg, ifr, tap_ifr_size()) != 0 ? -EFAULT : 0;
    case TUNSETPERSIST:
        t->persist = arg != 0;
        return 0;
    case TUNSETOFFLOAD:
        return tap_set_offload(arg);
    case TUNSETVNETHDRSZ:
    case TUNGETVNETHDRSZ:
    case TUNSETVNETLE:
    case TUNGETVNETLE:
        return tap_vnet_ioctl(t, request, arg);
    case TUNGETSNDBUF:
        word = 0x7fffffffu;
        return copy_to_user((void __user *)arg, &word, sizeof(word)) != 0 ? -EFAULT : 0;
    case TUNSETOWNER:
    case TUNSETGROUP:
        id = (uint32_t)arg == 0xffffffffu ? -1
             : request == TUNSETOWNER     ? uid_named((uint32_t)arg)
                                          : gid_named((uint32_t)arg);
        if (id < 0) {
            return -EINVAL;
        }
        if (request == TUNSETOWNER) {
            t->owner = id;
        } else {
            t->group = id;
        }
        return 0;
    default:
        return 0;
    }
}

/**
 * The last descriptor of the open closes: the open's record is freed, and
 * the interface, if TUNSETIFF gave it one, loses its carrier
 * and its queued frames, a reader that waits is woken, and unless
 * TUNSETPERSIST keeps it the interface is withdrawn. A record whose
 * namespace ended is free for the next TUNSETIFF. Under the configuration's
 * lock, as the end of the namespace is, so that one of the two withdraws it.
 */
static void tap_close(fd_entry_t *e)
{
    struct tap_file *file = (struct tap_file *)e->priv;
    struct tap *t = file ? file->t : 0;
    struct tap_backend *b;
    uint32_t flags;

    e->priv = 0;
    if (!t) {
        kfree(file);
        return;
    }
    net_config_lock();
    if (t->gone) {
        t->gone = 0;
        t->used = 0;
        net_config_unlock();
        call_rcu(&file->rcu, tap_file_free);
        return;
    }
    flags = spin_lock_irqsave(&tap_lock);
    t->attached = 0;
    t->file = 0;
    t->count = 0;
    b = t->backend;
    t->backend = 0;
    if (b && b->gone) {
        b->gone(b);
    }
    spin_unlock_irqrestore(&tap_lock, flags);
    wq_wake(&file->wq, WQ_ALL | WQ_TELL(0));
    call_rcu(&file->rcu, tap_file_free);
    netdev_carrier_changed(&t->nd);
    klog(KLOG_INFO, "tap", "%s: detached", t->nd.name);
    if (!t->persist) {
        tap_remove(t);
    }
    net_config_unlock();
}

void tap_ns_gone(const struct netns *ns)
{
    struct tap_backend *b;
    struct tap_file *file;
    struct tap *t;
    uint32_t flags;
    int held;

    for (t = taps; t; t = t->next) {
        if (!t->used || t->gone || t->nd.ns != ns) {
            continue;
        }
        flags = spin_lock_irqsave(&tap_lock);
        held = t->attached;
        file = t->file;
        t->gone = held;
        t->attached = 0;
        t->file = 0;
        t->count = 0;
        b = t->backend;
        t->backend = 0;
        if (b && b->gone) {
            b->gone(b);
        }
        spin_unlock_irqrestore(&tap_lock, flags);
        if (file) {
            wq_wake(&file->wq, WQ_ALL | WQ_TELL(0));
        }
        tap_remove(t);
        t->used = held;
    }
}

/* The rings are under tap_lock, a record's making, its attach and its end under
 * the configuration's lock, and an option of the interface is one word, which a
 * frame reads once. */
static const struct file_ops tap_file_ops = {tap_read,  tap_write, tap_poll, tap_ioctl,
                                             tap_close, NULL,      NULL,     FILE_OPS_ASYNC};

int tap_is(const struct fd_entry *e)
{
    return e && e->ops == &tap_file_ops;
}

/** The node's `open`: give the descriptor its open's record, with no
 * interface yet. 0, or -ENOMEM. */
static int32_t tap_open(struct devfs_node *node, struct fd_entry *e, int flags)
{
    (void)node;
    (void)flags;
    e->priv = kzalloc(sizeof(struct tap_file));
    return e->priv ? 0 : -ENOMEM;
}

/* Linux's numbers for the device, 10:200. */
static struct devfs_node tap_node = {"net/tun", 10, 200, 0666, &tap_file_ops, tap_open, NULL, 0};

void tap_start(void)
{
    int32_t r = devfs_node_register(&tap_node);

    if (r != 0) {
        klog(KLOG_WARN, "tap", "/dev/net/tun not made: error %d", r);
    }
}
