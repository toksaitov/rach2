#ifndef _PACKET_H_
#define _PACKET_H_

#include "../../lib/kint.h"

struct socket;
struct sock_dgram;
struct netdev;

/** The index of the interface `sock` is bound to, or 0 for every interface
 * or for a socket not bound. Takes `net_lock` itself. */
int packet_ifindex(struct socket *sock);

/*
 * packet: AF_PACKET sockets, the tap a DHCP client cannot work without.
 *
 * `ip_rx` drops every datagram not addressed to this machine, and every
 * datagram a DHCP client waits for is one of those: an offer arrives before
 * the machine owns the address it is being offered. So the client opens a
 * socket above the Ethernet layer instead, and this is that socket.
 *
 * The socket's type says whose the link header is. With `SOCK_DGRAM` a
 * receive delivers the payload, the same bytes `ip_rx` or `arp_rx` would have
 * been given, and a send takes that payload and a destination MAC in the
 * `sockaddr_ll`, before which this layer puts the header. With `SOCK_RAW`,
 * which the socket keeps in `made_raw`, a receive delivers the whole frame
 * and a send takes one, both addresses and the EtherType in it the caller's.
 * An interface of IP datagrams, a TUN, has no link header for either.
 *
 * A socket sees one EtherType, its protocol, such as IPv4 for a DHCP client,
 * ARP for `arping` or EAPOL for a Wi-Fi supplicant, or every received frame
 * with ETH_TYPE_ALL, Linux's ETH_P_ALL. One whose protocol is 0 receives
 * nothing, which is Linux's rule and is what a caller that named no protocol
 * asked for. Frames this machine sends are shown to none. The kernel's own
 * handlers still see every frame: a packet socket is offered a copy of each
 * before the handler runs, so ARP still answers and still fills its cache
 * while a client watches the same frames.
 *
 * A socket belongs to the network namespace it was made in (`ns` in
 * socket.h): it binds to, reads from and sends by that namespace's interfaces
 * alone, whoever holds its descriptor. `lo` shows its datagrams to no packet
 * socket and drops what one sends by it, in every namespace.
 *
 * Opening one needs CAP_NET_RAW in the user namespace that owns the network
 * namespace, as on Linux. It reads every frame the namespace's interfaces
 * receive, including other people's TCP, and it sends frames the IP layer
 * never saw.
 */

#define AF_PACKET 17

/* The protocol of a socket that takes frames of every type, in host order. */
#define ETH_TYPE_ALL 0x0003

/* The `sockaddr_ll` a receive reports, and the two fields a reader decides on:
 * `sll_hatype` says the interface is Ethernet, and `sll_pkttype` says who the
 * frame was addressed to. The numbers are Linux's. */
#define PACKET_SLL_LEN      20
#define PACKET_HATYPE_ETHER 1
#define PACKET_HOST         0
#define PACKET_BROADCAST    1
#define PACKET_MULTICAST    2
#define PACKET_OTHERHOST    3

/**
 * Bind a packet socket to an interface index.
 *
 * Binding is what puts the socket in the delivery table; an unbound one
 * receives nothing, and rebinding moves it, dropping what was queued when the
 * interface changes. An index must be one the socket's network namespace has;
 * 0 is every interface there, which is what a socket that named none asked
 * for. A socket bound to one interface is offered that interface's frames and
 * sends through it, so a client watching for a lease on one card is not handed
 * the other card's traffic. The socket's own `protocol` decides what of that
 * it is offered.
 *
 * Returns 0, -ENODEV for an index no interface has, or `call_refused_as` of
 * -ENOBUFS with no memory. Takes `net_lock` itself.
 */
int packet_bind(struct socket *sock, int ifindex);

/**
 * The interface of index `ifindex` is going away: each socket bound to it
 * is bound to none, -1, so that it receives nothing and its sends find no
 * interface, and is given the pending error ENETDOWN, which its next
 * receive or send reports, as Linux's packet_notifier does at
 * NETDEV_UNREGISTER. Takes `net_lock` itself.
 */
void packet_dev_gone(int ifindex);

/* One binding, copied out for /proc/net/packet. */
struct packet_row {
    int refs;          /* the socket's references */
    uint16_t protocol; /* the EtherType, in host order, or 0 for none */
    uint8_t raw;       /* whether the socket is SOCK_RAW */
    int ifindex;       /* the interface, or 0 for every one */
    uint32_t rmem;     /* bytes queued to be read */
    uint32_t uid;
    uint32_t inode;
};

/**
 * Copy the delivery table into an array from the heap at `*rows`, one row
 * for each bound socket of the caller's network namespace (`net_ns_here`),
 * and return the row count. With no such binding `*rows` is NULL and the
 * count 0; otherwise the caller frees the array, even with no rows. Returns
 * -1 when the array cannot be allocated. Takes `net_lock` itself.
 */
int packet_snapshot(struct packet_row **rows);

/** Remove a socket from the delivery table and free what it has queued, when
 * its last reference goes (`socket_unref`). Takes `net_lock` itself. */
void packet_unbind(struct socket *sock);

/**
 * Offer one received frame to every bound socket that asked for its type, of
 * the network namespace `nd` is in.
 *
 * Called under `net_lock`, from `ethernet_rx`, with the interface the
 * frame arrived on, its EtherType (host order) and the whole frame, header
 * included, before the kernel's own handler for that type runs: before
 * `ip_rx` judges the destination address, and before `arp_rx` answers and
 * fills the cache. What is queued is the payload, whole, after its header for
 * a SOCK_RAW socket; the header is read for the sender's address and for who
 * the frame was addressed to, which a reader is given with it, along with
 * the interface it came in on.
 *
 * Each socket queues within its receive budget (`sock_dgq`). Everything the
 * namespace receives arrives here, not just what is addressed to it, so on a
 * busy network the reply a client is waiting for is followed by other
 * people's traffic within the same batch of frames one interrupt drains, and
 * the queue keeps the reply until the client reads it. A frame past the
 * budget is dropped, the newest, counted, and the first drop logged.
 */
void packet_rx(struct netdev *nd, uint16_t ethertype, const uint8_t *frame, uint16_t frame_len);

/** Keep the link address of the datagram `d` that a receive takes from `sock`
 * or peeks at, for `packet_last_addr`. The caller has the socket and is in a
 * bracket. */
void packet_note(struct socket *sock, const struct sock_dgram *d);

/**
 * Drop everything queued for `sock`, and the address kept for
 * `packet_last_addr`.
 *
 * Called when a bind changes the socket's protocol: what is queued arrived
 * under the old one, and a reader would be given it as though it had not.
 */
void packet_flush(struct socket *sock);

/**
 * Write the `sockaddr_ll` of the datagram most recently taken or peeked at
 * into `sll`: the frame's own EtherType, not the socket's, which a bind may
 * have changed since; the interface it arrived on; and its sender and type.
 *
 * The address is reported after the datagram it belongs to has been consumed,
 * which is the order a receive runs in, so the last one is kept rather than
 * read from a queue it has left; a peek keeps the waiting datagram's the
 * same way (`packet_note`). `sll` must have room for `PACKET_SLL_LEN`
 * bytes.
 *
 * @return PACKET_SLL_LEN, or 0 if this socket has taken no datagram.
 */
int packet_last_addr(struct socket *sock, uint8_t *sll);

/* A packet send's destination hardware address and the size of its buffer. */
struct packet_dest {
    const uint8_t *addr;
    uint32_t len;
};

/**
 * Send one payload under `ethertype` (host order). The destination buffer
 * `dst` holds at least six bytes for Ethernet. A TUN uses
 * no destination hardware address. A short destination gives -EINVAL. A
 * SOCK_RAW socket's `data` is the whole frame instead, for which `dst` and
 * `ethertype` are not read, or on a TUN a datagram, whose own version goes
 * before `ethertype`.
 *
 * The caller takes the EtherType from the `sockaddr_ll` it was given, falling
 * back to the socket's own protocol, so a program that names neither is told
 * so rather than having a frame sent under a type it did not choose. `ifindex`
 * is the interface the caller's `sockaddr_ll` named, or 0 for none; the frame
 * leaves by that one, or by the one the socket is bound to, or by the first
 * of the socket's network namespace. The interface is selected without an IP
 * route lookup.
 *
 * Returns the bytes sent; -EMSGSIZE for an empty payload or one past the
 * interface's MTU, `nd->mtu`, -EINVAL for an EtherType of 0 or a SOCK_RAW
 * frame shorter than its header, -ENODEV for an index no interface of the
 * socket's namespace has, or -ENETDOWN with no interface or one that is down,
 * or -ENOBUFS for a frame its driver refused or a card without its link. Takes
 * `net_lock` itself, since the Ethernet transmit buffer is shared with the
 * receive interrupt.
 */
int packet_send(struct socket *sock, int ifindex, struct packet_dest dst, uint16_t ethertype,
                const uint8_t *data, uint16_t len);

#endif /* _PACKET_H_ */
