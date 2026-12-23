/* Internet addresses shared by sockets and transports. */
#ifndef _NET_ADDRESS_H_
#define _NET_ADDRESS_H_
#include "../../lib/kint.h"

/* IPv4 is a host-order word; IPv6 is in wire order. Scope is an interface
 * index for link-scoped IPv6 addresses, zero otherwise. Mapped addresses
 * are stored as IPv4 and converted at the socket boundary. */
typedef struct net_addr {
    uint16_t family;
    uint32_t scope;
    uint32_t v4;
    uint8_t v6[16];
} net_addr_t;

/** Make an IPv4 address from a host-order word. */
net_addr_t net_addr4(uint32_t ip);
/** Make an IPv6 address, normalizing mapped addresses to IPv4. */
net_addr_t net_addr6(const uint8_t *ip, uint32_t scope);
/** Whether an address is unspecified in its family. */
int net_addr_any(net_addr_t a);
/** Whether two canonical addresses, including scope, are equal. */
int net_addr_equal(net_addr_t a, net_addr_t b);
/** Write an IPv6 address or the mapped form of an IPv4 address; IPv4's
 * unspecified address is written as ::. */
void net_addr_to6(net_addr_t a, uint8_t *out);
/** Whether the address belongs to this machine and is usable now, among
 * the addresses of the network namespace `ip_ns` (ip.h). */
int net_addr_local(net_addr_t a);
/** Choose a usable source and route for dst, respecting a bound source and
 * the card of index `ifindex` a socket is bound to with SO_BINDTODEVICE, 0
 * for any, which an IPv6 `dst` with a scope of its own does not consult,
 * by the routes of the network namespace `ip_ns` and the mark `ip_mark`.
 * Returns zero or a negative errno before a transport allocates state.
 * The caller is in a bracket. */
int net_addr_source(net_addr_t bound, net_addr_t dst, int ifindex, net_addr_t *src);

struct netns;
struct socket;

/** Apply IP_MULTICAST_IF to a datagram from `sock` to `dst` when that is an
 * IPv4 group: its card into `*ifindex` when no other names one, and its
 * address into `*bound` when neither the socket nor the send names one, as
 * Linux's udp_sendmsg and ip4_datagram_connect take them, so that a send,
 * a connect and getsockname choose one source. */
void net_addr_mcast4(const struct socket *sock, net_addr_t dst, int *ifindex, net_addr_t *bound);

/** `net_addr_local` among the addresses of the network namespace `ns`, NULL
 * for the first, as a socket made there judges a bind; for a datagram
 * socket, `dgram` nonzero, a broadcast address of `ns` counts too. */
int net_addr_local_in(const struct netns *ns, net_addr_t a, int dgram);

/** `net_addr_source` with the routes and addresses of the network namespace
 * `ns`, NULL for the first, and the packet mark `mark`, as a socket made
 * there with that SO_MARK connects, so that the source is the one of the
 * route its datagrams take. The caller is in a bracket. */
int net_addr_source_in(const struct netns *ns, uint32_t mark, net_addr_t bound, net_addr_t dst,
                       int ifindex, net_addr_t *src);
/** Whether the card a datagram to `dst` from the network namespace `ns`
 * with the packet mark `mark` leaves by, among the routes of the
 * card of index `ifindex` alone when it is not 0, reports its link down,
 * so that what it refuses says nothing of the path; 0 for an address no
 * card routes to and for one of this machine's. The caller is in a bracket. */
int net_addr_link_down(const struct netns *ns, uint32_t mark, net_addr_t dst, int ifindex);
#endif
