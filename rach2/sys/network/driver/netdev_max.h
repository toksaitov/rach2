/*
 * netdev_max.h: how many interfaces the kernel keeps at once, the one
 * definition that the stack's tables and /proc/sys/net/ipv6/conf share.
 */
#ifndef _NETDEV_MAX_H_
#define _NETDEV_MAX_H_

/* How many cards the probe brings up. Each card that comes up is an
 * interface, named `eth0` upward in the order the probe finds them and
 * numbered from 2, since `lo` has index 1 and 0 stands for "any", as on
 * Linux. */
#define NETDEV_CARDS 4

/* How many interfaces the kernel keeps at once, `lo` aside: the cards and
 * those registered after the probe, TUN and TAP devices, radios and the
 * kinds of link `ip link add` makes, in every network namespace. A Docker
 * host with a bridge, Tailscale's interface and some thirty containers, each
 * with a pair of veth ends, needs about this many. */
#define NETDEV_MAX 64

/* The slots an interface holds while it is there (`netdev_slot`): one for
 * each interface and one for `lo`. Every table kept for each interface, in
 * the stack or under /proc/sys/net, has this many rows. */
#define NETDEV_SLOTS (NETDEV_MAX + 1)

/* The bytes of an interface's name with its terminating NUL, Linux's
 * IFNAMSIZ: `tailscale0` and Docker's `vethXXXXXXX` fit. */
#define NETDEV_NAME_SIZE 16

#endif
