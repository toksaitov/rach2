/*
 * netdev_max.h: how many interfaces the kernel keeps at once, the one
 * definition that the stack's tables and /proc/sys/net/ipv6/conf share.
 */
#ifndef _NETDEV_MAX_H_
#define _NETDEV_MAX_H_

/* How many cards this kernel drives at once. Each card that comes up is an
 * interface, named `eth0` upward in the order the probe finds them and
 * numbered from 1, since Linux reserves index 0 for "any". */
#define NETDEV_MAX 4

/* The slots an interface holds while it is there (`netdev_slot`): one for
 * each card and one for `lo`. Every table kept for each interface, in the
 * stack or under /proc/sys/net, has this many rows. */
#define NETDEV_SLOTS (NETDEV_MAX + 1)

#endif
