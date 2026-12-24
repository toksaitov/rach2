#ifndef _NETIF_H_
#define _NETIF_H_

#include "../lib/kint.h"

/*
 * netif: the interface ioctls, Linux's `SIOC*` requests on a socket, through
 * which `ifconfig`, `route`, `arp` and a DHCP client read and set each
 * interface's address, mask, flags and routes and the ARP cache's mappings.
 * A request names its interface in a `struct ifreq`, `struct rtentry` or
 * `struct arpreq`, and one that names no interface the caller sees, a card
 * or `lo`, is ENODEV.
 *
 * Reading is anyone's; changing is root's, EPERM otherwise, since a program
 * that could set this machine's address could take another machine's and
 * send from it. A request sees the interfaces of the caller's network
 * namespace alone; in a namespace other than the first, changing is for a
 * process with privilege in the user namespace that owns it.
 */

/* The requests, with Linux's numbers. `ifreq` is 16 bytes of name followed by
 * a union: a sockaddr for the addresses, a short for the flags, an int for the
 * index, 32 bytes in all on i686 and 40 on x86-64. */
#define SIOCGIFNAME    0x8910
#define SIOCGIFCONF    0x8912
#define SIOCGIFFLAGS   0x8913
#define SIOCSIFFLAGS   0x8914
#define SIOCGIFADDR    0x8915
#define SIOCSIFADDR    0x8916
#define SIOCGIFDSTADDR 0x8917
#define SIOCSIFDSTADDR 0x8918
#define SIOCGIFBRDADDR 0x8919
#define SIOCSIFBRDADDR 0x891a
#define SIOCGIFNETMASK 0x891b
#define SIOCSIFNETMASK 0x891c
#define SIOCGIFMTU     0x8921
#define SIOCSIFMTU     0x8922
#define SIOCSIFNAME    0x8923
#define SIOCGIFHWADDR  0x8927
#define SIOCGIFINDEX   0x8933
#define SIOCDIFADDR    0x8936
#define SIOCADDRT      0x890b
#define SIOCDELRT      0x890c
#define SIOCDARP       0x8953
#define SIOCSARP       0x8955
#define SIOCETHTOOL    0x8946

/* The bridge and VLAN requests of brctl(8) and vconfig(8), which Linux
 * answers with ENOPKG when neither module is in the kernel. */
#define SIOCGIFBR   0x8940
#define SIOCSIFBR   0x8941
#define SIOCGIFVLAN 0x8982
#define SIOCSIFVLAN 0x8983
#define SIOCBRADDBR 0x89a0
#define SIOCBRDELBR 0x89a1

/* The interface flags this kernel reports, with Linux's values. */
#define IFF_UP          0x0001
#define IFF_BROADCAST   0x0002
#define IFF_LOOPBACK    0x0008
#define IFF_POINTOPOINT 0x0010
#define IFF_RUNNING     0x0040
#define IFF_NOARP       0x0080
#define IFF_MULTICAST   0x1000

/* The flags of `nd`'s kind, Linux's `dev->flags` but for IFF_UP: loopback
 * for `lo`, point-to-point and no ARP for an interface of IP datagrams
 * (`l3`), as Linux's tun_net_initialize sets them, and broadcast for a
 * card; multicast for both of the last. */
#define NETIF_KIND_FLAGS(nd)                                                  \
    ((nd)->loopback ? IFF_LOOPBACK                                            \
     : (nd)->l3     ? (uint32_t)(IFF_POINTOPOINT | IFF_NOARP | IFF_MULTICAST) \
                    : (uint32_t)(IFF_BROADCAST | IFF_MULTICAST))

/**
 * Answer one interface ioctl, which `sys_ioctl` passes for a socket of any
 * family: the requests above, with the bridge and VLAN ones ENOPKG. On a
 * socket of AF_INET6, SIOCSIFADDR and SIOCDIFADDR take Linux's `struct
 * in6_ifreq` and add or remove an IPv6 address, and SIOCADDRT and SIOCDELRT
 * take its `struct in6_rtmsg` and add or remove an IPv6 route, which is
 * how BusyBox's `ifconfig IF add ADDR/LEN` and `route -A inet6` ask.
 *
 * `handled` is set to 0 for a request this does not own, so the caller can go
 * on looking; the return value is then -ENOTTY and means nothing. System
 * call context without the big lock; a change takes the configuration's lock
 * (`net_config_lock`), a reading a bracket.
 *
 * @param request the ioctl number.
 * @param arg     the user pointer to a `struct ifreq`, `struct ifconf`,
 *                `struct rtentry` or `struct arpreq`, or of IPv6's.
 * @param family  the socket's address family, AF_UNIX for a unix one.
 * @return 0 or a negative errno.
 */
int32_t netif_ioctl(uint32_t request, uintptr_t arg, int family, int *handled);

/** Whether `name` is the name of an interface, a card or `lo`
 * (`netdev_by_name`), whatever the caller's network namespace. */
int netif_name_is_ours(const char *name);

#endif /* _NETIF_H_ */
