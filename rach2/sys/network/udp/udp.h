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

/* The origins of an error queue's report (`sock_ee` in socket.h), Linux's
 * SO_EE_ORIGIN_ICMP and SO_EE_ORIGIN_ICMP6. */
#define SOCK_EE_ICMP  2
#define SOCK_EE_ICMP6 3

/* The most of a datagram's payload an error queue's report keeps: what an
 * ICMP error quotes past the IPv6 header and UDP's in the 1280 bytes of
 * IPv6's least MTU, more than an IPv4 error of 576 bytes quotes. */
#define UDP_ERR_QUOTE_MAX 1184

/*
 * An ICMP or ICMPv6 error about a UDP datagram, as the error quotes it: the
 * datagram's source and destination, what the error stands for, and the
 * payload it quotes after the UDP header.
 */
struct udp_icmp_err {
    net_addr_t local;  /* the datagram's source, of this machine */
    net_addr_t remote; /* its destination */
    uint16_t local_port;
    uint16_t remote_port;
    int err;  /* the errno, as Linux's icmp_err_convert gives it */
    int hard; /* whether a connected socket is told without IP_RECVERR */
    /* The rest of the error queue's report (`sock_ee` in socket.h): its
     * origin, the error's type and code, its MTU or pointer, its sender. */
    uint8_t origin;
    uint8_t type;
    uint8_t code;
    uint32_t info;
    net_addr_t offender;
    const uint8_t *payload;
    uint16_t len;
};

/**
 * Tell the socket of `ip_ns` that would take a reply from the datagram's
 * destination (`udp_lookup`) of the error `e`, as Linux's __udp4_lib_err and
 * __udpv6_lib_err do. A socket with IP_RECVERR, for an IPv4 error, or
 * IPV6_RECVERR, for an IPv6 one, has the report queued on its error queue,
 * within its budget, and the errno as its pending error, connected or not;
 * a socket without has the pending error only when it is connected and
 * the error is hard. A fragmentation-needed report is no error to a socket
 * whose IP_MTU_DISCOVER lets its datagrams leave in fragments. Wakes the
 * socket's waiters. Called with interrupts off, from `icmp_rx` and
 * `icmp6_rx`.
 */
void udp_icmp_error(const struct udp_icmp_err *e);

/**
 * Send the `plen` bytes at `payload` as a datagram from `sock` to
 * `dst_ip`:`dst_port`: from its bound address, or the one `ip_source`
 * chooses for a socket bound to any, and its port, with its hop limit.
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
 * them, the source an address of this machine and the interface one that
 * exists, which goes before SO_BINDTODEVICE, as Linux's ip_cmsg_send has
 * them go.
 *
 * Returns what `ip_tx_opts` or `ip6_tx_opts` returned: 0 when the datagram
 * left, went onto the loopback backlog or waits for ARP, and a negative errno
 * for what the caller must hear about, -EINVAL among them for a source of
 * `opt` that is not this machine's or an interface that disagrees, and
 * -ENODEV for an interface of `opt` that does not exist. A
 * payload past UDP_PAYLOAD_MAX, or UDP6_PAYLOAD_MAX over IPv6, is
 * -EMSGSIZE, and -ENOMEM is one past a frame that no block holds. Takes
 * `net_lock` itself.
 */
int udp_tx(const struct socket *sock, net_addr_t dst_ip, uint16_t dst_port, const uint8_t *payload,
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
 * The caller holds net_lock. */
int udp6_rx(int ifindex, const uint8_t *ip6h, const uint8_t *data, uint16_t len);

#endif /* _UDP_H_ */
