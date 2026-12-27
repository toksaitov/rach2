/* tap.h: /dev/net/tun, Linux's TUN and TAP interfaces: an interface of IP
 * datagrams or of Ethernet frames whose other end is a descriptor a program
 * reads and writes them on. */
#ifndef _TAP_H_
#define _TAP_H_

#include "../../lib/kint.h"

/*
 * A program opens /dev/net/tun and names an interface with TUNSETIFF; the
 * kernel makes the Ethernet interface `tapN` for IFF_TAP, or the interface
 * of IP datagrams `tunN` for IFF_TUN, or the name asked for, and from then
 * on each frame or datagram the stack sends on the interface is one read
 * of the descriptor, and each write of the descriptor is one the interface
 * receives, each behind Linux's `struct tun_pi` unless IFF_NO_PI is given.
 * QEMU's `-netdev tap` is the user the TAP was written for: it joins a
 * guest's network card to an interface of the host, so that the host
 * routes through the guest or the guest through the host; a VPN's daemon
 * is the TUN's.
 *
 * With IFF_VNET_HDR each also carries Linux's `struct virtio_net_hdr`,
 * after the packet information: a write may leave its checksum to the
 * kernel and may give a TCP packet of up to 64 KiB that the kernel cuts
 * into segments, as wireguard-go writes them; a read's header is all 0,
 * since every frame the stack sends is whole with its checksum. The
 * header is taken but not offered by TUNGETFEATURES, so QEMU, which asks
 * for it only when offered, offers its guest's virtio network device none
 * of the offloads. The interfaces take slots of netdev.h's NETDEV_MAX,
 * which bounds how many there are at once.
 */

/* The frames an interface holds for its reader; one more is dropped and
 * counted, as a card's full ring drops. Linux's tun queues 1000 by default
 * (its tx_queue_len); with 256, a gateway guest that took 50000 frames a
 * second lost one in two of Rach2's acknowledgements and a few percent of
 * its data. */
#define TAP_RING 1024

/* Linux's struct tun_pi: two bytes of flags and two of protocol. */
#define TAP_PI 4u

/* The ioctls of the descriptor, Linux's numbers (linux/if_tun.h). */
#define TUNSETNOCSUM    0x400454c8u
#define TUNSETDEBUG     0x400454c9u
#define TUNSETIFF       0x400454cau
#define TUNSETPERSIST   0x400454cbu
#define TUNSETOWNER     0x400454ccu
#define TUNSETLINK      0x400454cdu
#define TUNSETGROUP     0x400454ceu
#define TUNGETFEATURES  0x800454cfu
#define TUNSETOFFLOAD   0x400454d0u
#define TUNGETIFF       0x800454d2u
#define TUNGETSNDBUF    0x800454d3u
#define TUNSETSNDBUF    0x400454d4u
#define TUNGETVNETHDRSZ 0x800454d7u
#define TUNSETVNETHDRSZ 0x400454d8u
#define TUNSETQUEUE     0x400454d9u
#define TUNSETVNETLE    0x400454dcu
#define TUNGETVNETLE    0x800454ddu
#define TUNSETVNETBE    0x400454deu
#define TUNGETVNETBE    0x800454dfu

/* The flags of TUNSETIFF's `ifr_flags`. */
#define TAP_IFF_TUN         0x0001
#define TAP_IFF_TAP         0x0002
#define TAP_IFF_MULTI_QUEUE 0x0100
#define TAP_IFF_PERSIST     0x0800
#define TAP_IFF_NO_PI       0x1000
#define TAP_IFF_ONE_QUEUE   0x2000
#define TAP_IFF_VNET_HDR    0x4000
#define TAP_IFF_TUN_EXCL    0x8000

/** Register /dev/net/tun. Called once at boot, after devfs is up; a
 * failure is logged and leaves the machine without the device. */
void tap_start(void);

struct netns;

/**
 * The network namespace `ns` ends: each TUN and TAP made in it, or moved to
 * it, is withdrawn, as Linux deletes them with the namespace. A descriptor
 * attached to one reads and writes EBADFD from then on, and its record is
 * free again once the descriptor closes. Called from `netdev_ns_gone`.
 */
void tap_ns_gone(const struct netns *ns);

struct fd_entry;

/** Whether the descriptor `e` is an open of /dev/net/tun. */
int tap_is(const struct fd_entry *e);

struct kernel_iovec;

/**
 * writev(2) of the descriptor `e`: the `count` elements of `iov`, an
 * imported vector of `total` bytes, are one frame, gathered, which the
 * interface receives as a write of it does (`tap_inject`), since a frame
 * is one write however many elements carry it. -EBADFD before TUNSETIFF;
 * -EFAULT; -ENOMEM; else as `tap_inject`.
 */
int32_t tap_writev(struct fd_entry *e, const struct kernel_iovec *iov, int count, uint32_t total);

/**
 * readv(2) of the descriptor `e`: one frame, scattered across the `count`
 * elements of `iov` in order, as Linux's tun_chr_read_iter gives it; the
 * bytes past the vector are lost, as a short read loses them. The bytes
 * read; -EBADFD, -EAGAIN, -EINTR, -EINVAL or -EFAULT as read(2) of the
 * descriptor. May sleep.
 */
int32_t tap_readv(struct fd_entry *e, const struct kernel_iovec *iov, int count);

struct tap;
struct rx_block;

/*
 * A backend that takes the frames the interface sends in place of its
 * reader, as /dev/vhost-net does.
 */
struct tap_backend {
    /* Take the frame of `len` bytes, as a read of the descriptor would give
     * it: 1 when taken, 0 when there is no room, and the frame waits in the
     * ring until `tap_backend_drain`. Called with the ring's lock held and
     * interrupts off; it does not sleep. */
    int (*rx)(struct tap_backend *b, const uint8_t *frame, uint16_t len);
    /* The interface's descriptor closed, or its network namespace ended; the
     * backend has been let go. Called under the configuration's lock and with
     * the ring's lock held and interrupts off, as `rx` is, so that it has
     * ended once a `tap_backend_set` returns; it takes spinlocks alone. */
    void (*gone)(struct tap_backend *b);
};

/** The interface of the descriptor `e`, or NULL when `e` is no open of
 * /dev/net/tun or has no interface yet. */
struct tap *tap_of(const struct fd_entry *e);

/** The name of the interface `t`, such as `tap0`. */
const char *tap_name(const struct tap *t);

/** Give the interface `t` the backend `b`, or take it back with NULL: 0, or
 * -EBUSY when another backend has it, or -ENOTSOCK for a backend given once
 * the interface's network namespace has ended. */
int tap_backend_set(struct tap *t, struct tap_backend *b);

/** Offer the frames waiting in the ring of `t` to its backend, in order,
 * until it takes no more. */
void tap_backend_drain(struct tap *t);

/**
 * Give the interface `t` the `len` bytes at `frame`, in kernel memory, as a
 * write of its descriptor does and as Linux's tun_get_user takes them:
 * after the 4 bytes of a `struct tun_pi` without IFF_NO_PI, whose protocol
 * a TUN's datagram is given as, and with IFF_VNET_HDR the virtio header,
 * an Ethernet frame for a TAP, or for a TUN an IP datagram, whose version
 * gives its protocol with IFF_NO_PI. A header that asks for the checksum
 * has it filled in, and one of a TCP GSO type has its packet cut into
 * segments of its GSO size. `len`, with a frame longer than the interface
 * carries, 1514 bytes for a TAP and 1500 for a TUN, or with the header a
 * packet longer than 64 KiB past its IP header, counted as dropped and
 * `frame` not read, which a NULL `frame` asks for too; -EINVAL for less
 * than the packet information, the header or a TAP's Ethernet header, for
 * a header Linux's virtio_net_hdr_to_skb refuses or one of UDP
 * segmentation, counted as an error, or for a TUN's datagram of no IP
 * version with IFF_NO_PI, counted as dropped; -EBADFD once the interface's
 * namespace has ended.
 *
 * `block`, unless it is NULL, is the block of the heap that has the bytes at
 * `frame`, at least RX_BLOCK_HEAD bytes into it (socket.h). Who keeps the frame
 * may take it (core/rxblock.h), and its `mem` is then NULL: so a frame that the
 * interface received is not lost for want of memory, as Linux's tun_get_user
 * takes the memory in the writer's call.
 */
int32_t tap_inject(struct tap *t, const uint8_t *frame, uint32_t len, struct rx_block *block);

#endif /* _TAP_H_ */
