#ifndef _UDP_H_
#define _UDP_H_

#include "../../lib/kint.h"
#include "../socket/address.h"

/*
 * udp: the User Datagram Protocol. A datagram sent gets an 8-byte header and
 * goes to `ip_tx_opts`; one received comes from `ip_rx` and is given to the
 * socket bound to its address and destination port. Both families send the
 * pseudo-header checksum; IPv4 checks one received unless it is 0, which
 * says the sender gave none, and IPv6 requires it.
 */

#define UDP_HDR_SIZE 8

/* The largest payload over each family: the largest IPv4 datagram less its
 * header and UDP's, and the largest IPv6 payload less UDP's header. */
#define UDP_PAYLOAD_MAX  (65535 - 20 - UDP_HDR_SIZE)
#define UDP6_PAYLOAD_MAX (65535 - UDP_HDR_SIZE)

struct socket;
struct net_txopt;
struct net_rxerror;

/**
 * Give the UDP datagram of `len` bytes at `data`, header included, whose
 * IPv4 header is at `iph`, to a socket on its destination port: the one
 * connected to its sender, else the one bound to the destination most
 * recently, else the one bound to any address most recently. The socket's
 * filter (sockfilter.h) may drop or shorten it. A receive reports the
 * header's TTL and type of service and the interface it came in on
 * (`socket_rx_ifindex`) when the socket asks.
 *
 * Returns -1 when no socket has the address and port, which `ip_rx` answers
 * with a port unreachable, and 0 otherwise, a malformed datagram included:
 * one shorter than the header, or whose length field is below the header's
 * size or above `len`, which is dropped. Counts in `net_mib`. Called with
 * interrupts off, from `ip_rx`.
 */
int udp_rx(const uint8_t *iph, const uint8_t *data, uint16_t len);

/**
 * Report an ICMP error quoting `len` bytes of a UDP datagram at `data`
 * from `local` to `remote`. `offender` sent the error. The socket that sent
 * the datagram queues it when it has receive errors enabled, and a connected
 * one without them hears only of a fatal one (`net_rxerror_fatal`), by
 * SO_ERROR. An IPv4 fragmentation needed reaches no socket whose
 * IP_MTU_DISCOVER is IP_PMTUDISC_DONT, an IPv4 option that leaves an IPv6
 * Packet Too Big alone. Called with the network lock held in the datagram's
 * namespace.
 */
void udp_error(net_addr_t local, net_addr_t remote, net_addr_t offender, const uint8_t *data,
               uint16_t len, const struct net_rxerror *error);

/**
 * Send the datagram at `dgram` from `sock` to `dst_ip`:`dst_port`: UDP_HDR_SIZE
 * bytes for the header, which this writes, and the `plen` bytes of its payload
 * after them, all in the kernel's memory, since they are read with interrupts
 * off. It goes from the socket's bound address, or the one `ip_source` chooses
 * for a socket bound to any, and its port, with its hop limit.
 *
 * Over IPv6 the socket's options apply (socket.h): the hop limit is
 * IPV6_MULTICAST_HOPS for a group and IPV6_UNICAST_HOPS otherwise, or with
 * that at -1 the one routers advertise; a group with no scope in its address
 * leaves by IPV6_MULTICAST_IF, and comes back to this machine as
 * IPV6_MULTICAST_LOOP says; the class is IPV6_TCLASS. `opt`, when not NULL,
 * is sendmsg's control messages, which go before the socket's: a source,
 * which must be an address of this machine, an interface, which must agree
 * with the address's scope, a hop limit and a class.
 *
 * Over IPv4 the datagram leaves under the socket's IP_MTU_DISCOVER
 * (`pmtudisc`): in fragments past the route's MTU, or refused; with its
 * IP_TTL and IP_TOS, or those `opt` gives in `hlim` and `tclass`; and from
 * the source and by the interface of `opt`'s IP_PKTINFO when it names
 * them, the source an address of this machine and the interface one of the
 * socket's network namespace, which goes before SO_BINDTODEVICE, as Linux's
 * ip_cmsg_send has them go. A datagram to a group leaves with
 * IP_MULTICAST_TTL in place of IP_TTL, by IP_MULTICAST_IF's interface when
 * neither names one, and from its address when the socket is bound to none
 * and `opt` gives none.
 *
 * Returns what `ip_tx_opts` or `ip6_tx_opts` returned: 0 when the datagram
 * left, went onto the loopback backlog or waits for ARP, and a negative errno
 * for what the caller must hear about, -EINVAL among them for a source of
 * `opt` that is not this machine's or an interface that disagrees, and
 * -ENODEV for an interface of `opt` that the socket's namespace does not
 * have. A payload past UDP_PAYLOAD_MAX, or UDP6_PAYLOAD_MAX over IPv6, is
 * -EMSGSIZE. Enters a bracket itself (`net_enter`).
 */
int udp_tx(const struct socket *sock, net_addr_t dst_ip, uint16_t dst_port, uint8_t *dgram,
           uint16_t plen, const struct net_txopt *opt);

/** Bind `sock` to `port` at its `local_ip`: 0 on success, -1 on conflict,
 * -ENOMEM on allocation failure. Two bindings conflict when one is to any
 * address or both are to the same one; sharing requires SO_REUSEADDR on
 * every such socket, regardless of its owner. Takes `net_lock` itself. */
int udp_bind(uint16_t port, struct socket *sock);

/** Bind `sock` to a port of the ephemeral range, `net_port_range`, that no
 * binding has, at any address, from a random start, and record it in
 * `sock->local_port`: the port, or 0 when every one is taken or there is
 * no memory for a binding. */
uint16_t udp_bind_ephemeral(struct socket *sock);

/** Remove every binding `sock` has, when the socket closes or binds again.
 * Takes `net_lock` itself. */
void udp_unbind(struct socket *sock);

/** Deliver the UDP message of `len` bytes at `data`, of the IPv6 datagram
 * whose fixed header is at `ip6h`, received on the interface of index
 * `ifindex`, after verifying its mandatory checksum, with the datagram's
 * destination, hop limit and class kept for the receive's ancillary data.
 * Returns -1 for no binding, zero for delivery or a malformed message.
 * The caller is in a bracket. */
int udp6_rx(int ifindex, const uint8_t *ip6h, const uint8_t *data, uint16_t len);

#endif /* _UDP_H_ */
