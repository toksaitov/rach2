#ifndef _NETLINK_H_
#define _NETLINK_H_

#include "../../lib/kint.h"

struct socket;
struct netdev_link_args;

/*
 * netlink: AF_NETLINK sockets of the NETLINK_ROUTE protocol, the way a Linux
 * program asks the kernel what interfaces, addresses and routes it has, and
 * changes them. NETLINK_GENERIC dispatches registered families through
 * genetlink.h, with nlctrl discovery, multipart replies and group events.
 *
 * BusyBox's `ip` works through such a socket, and Chromium watches the
 * machine's addresses through one. A request is a netlink message, a
 * `struct nlmsghdr` and a body, sent to the kernel; the answer is queued on
 * the socket as datagrams of netlink messages, which the caller reads as a
 * datagram socket's. The answers come from the interface records the ioctls
 * read and write, the IPv4 and IPv6 route tables, and the ARP and neighbour
 * caches.
 *
 * The socket answers the dump requests RTM_GETLINK, RTM_GETADDR, RTM_GETROUTE,
 * RTM_GETNEIGH, RTM_GETRULE (the rules of the caller's network namespace,
 * rule.h), RTM_GETQDISC (`noqueue` on each interface) and RTM_GETNETCONF;
 * and, for one object, RTM_GETLINK by an interface's index or name,
 * RTM_GETROUTE for a destination (`ip route get`) and RTM_GETNETCONF by an
 * index; RTM_GETNEIGH of the family AF_BRIDGE lists
 * the bridges' forwarding databases. The changes RTM_NEWLINK and RTM_SETLINK
 * (an interface up or down, its MTU, link mode and operstate, the station
 * address of one a kind made, and with IFLA_MASTER the bridge it is a port
 * of), RTM_NEWADDR, RTM_DELADDR, RTM_NEWROUTE, RTM_DELROUTE, RTM_NEWNEIGH
 * and RTM_DELNEIGH are made for a privileged caller through the operations
 * the ioctls use, and refused with EPERM for any other; an MTU out of the
 * interface's range is EINVAL. RTM_NEWLINK and RTM_SETLINK move an interface
 * to the network namespace IFLA_NET_NS_PID or IFLA_NET_NS_FD names
 * (`netdev_move`). A RTM_NEWLINK with NLM_F_CREATE that names no interface
 * there is makes one of the kind its IFLA_LINKINFO names, through the kinds
 * of link registered (`netdev_register_link_kind`, netdev.h), "veth" and
 * "bridge" among them, and RTM_DELLINK removes one a kind made; any other
 * kind, and any other interface, is EOPNOTSUPP. Another request is answered
 * with an NLMSG_ERROR of EOPNOTSUPP. Each
 * request is about the caller's network namespace, its interfaces and its
 * own addresses, neighbours, routes and rules, the caller's being the
 * namespace the socket was made in.
 *
 * A socket joins multicast groups by its bind's `nl_groups`, groups 1 to
 * 32, and by NETLINK_ADD_MEMBERSHIP, and hears of the first namespace's
 * changes as Linux tells them, each in a datagram of its own with sequence
 * number 0: RTM_NEWLINK in RTNLGRP_LINK when an interface's flags, link or
 * MTU change; RTM_NEWADDR and RTM_DELADDR in RTNLGRP_IPV4_IFADDR and
 * RTNLGRP_IPV6_IFADDR, an IPv6 address's again when its state or lifetimes
 * change; RTM_NEWROUTE and RTM_DELROUTE in RTNLGRP_IPV4_ROUTE and
 * RTNLGRP_IPV6_ROUTE; and RTM_NEWNDUSEROPT in RTNLGRP_ND_USEROPT with each
 * RDNSS and DNSSL option of a router advertisement. An interface's removal
 * sends no RTM_DELLINK, and neighbours are not announced. A
 * socket whose queue of notifications would pass NL_NOTIFY_QUEUE_MAX bytes
 * misses the next one and its next receive fails with ENOBUFS, unless it
 * set NETLINK_NO_ENOBUFS.
 *
 * A socket of NETLINK_SOCK_DIAG answers the dump SOCK_DIAG_BY_FAMILY, which
 * `ss` lists sockets with: for AF_INET the TCP, UDP or raw sockets in the
 * states asked for, as `struct inet_diag_msg`, the raw ones with their
 * protocol; for AF_UNIX the local sockets, as `struct unix_diag_msg` with the
 * name, the peer, the queues and the owner when asked, or the one whose
 * inode number the request gives; and for AF_INET6 none.
 * Another family or protocol is answered with ENOENT, which is what Linux
 * answers when no module handles it, and a filter's bytecode is not run:
 * `ss` judges each socket by its filter again.
 *
 * A socket of NETLINK_KOBJECT_UEVENT, which udev's monitors open to hear of
 * devices that come and go, hears the kernel's uevents in group 1 once it
 * joins it (`netlink_uevent`), each a datagram of NUL-ended strings from
 * port id 0, with nl_groups 1 in the sender's address. What is sent on it
 * is dropped.
 *
 * Opening one is anyone's, as on Linux; a change needs privilege.
 */

#define AF_NETLINK             16
#define NETLINK_GENERIC        16
#define NETLINK_ROUTE          0
#define NETLINK_SOCK_DIAG      4
#define NETLINK_NETFILTER      12
#define NETLINK_KOBJECT_UEVENT 15

/* The sockaddr_nl: the family, two bytes of padding, the port id and the
 * multicast groups, twelve bytes in all. */
#define SOCKADDR_NL_LEN 12

/** Give `sock` the state of a netlink socket of `protocol`; 0, -ENOMEM, or
 * -EPROTONOSUPPORT for a protocol other than NETLINK_ROUTE,
 * NETLINK_SOCK_DIAG, NETLINK_KOBJECT_UEVENT, NETLINK_GENERIC and those
 * registered (`netlink_register_proto`). */
int netlink_open(struct socket *sock, int protocol);

/*
 * A netlink protocol another part of the kernel answers, as Linux's
 * netlink_kernel_create makes one: NETLINK_NETFILTER, 12, for nftables,
 * among them. This file keeps the protocol's sockets, their port ids,
 * groups and queues, as for NETLINK_GENERIC, whose group 1 to 32 a bind or
 * NETLINK_ADD_MEMBERSHIP joins unchecked; the part answers each request by
 * `netlink_answer`, and sends its notices with `netlink_proto_unicast` and
 * `netlink_proto_multicast`.
 */
struct netlink_proto {
    int protocol; /* the NETLINK_ number, below NETLINK_PROTO_LIMIT */
    /* Answer the request `req` of `len` bytes, its header included, sent on
     * `sock` bound to `portid`, in process context with no lock held:
     * 0 once its answer is queued, or a negative errno that fails the
     * send, as `genl_dispatch` does; the send does not run again for want
     * of memory, which `netlink_answer` waits for. */
    int (*request)(struct socket *sock, uint32_t portid, const uint8_t *req, unsigned len);
    /* The socket bound to `portid` closed; NULL for a part that keeps
     * nothing for a port. Called with no lock held. */
    void (*release)(uint32_t portid);
    int datagrams; /* request takes the entire send, for protocols with batches */
};

/* The protocol numbers there are, Linux's MAX_LINKS, and how many may be
 * registered. */
#define NETLINK_PROTO_LIMIT 32
#define NETLINK_PROTOS_MAX  4

/**
 * Add `proto`, which stays in use for the life of the kernel. A part's start
 * calls this at boot (component.h), before any socket is opened, so the list
 * takes no lock. Returns 0, -EINVAL for a NULL `proto` or `request` or a
 * number out of range, -EEXIST for a protocol this file answers or one
 * already registered, or -ENOSPC past NETLINK_PROTOS_MAX.
 */
int netlink_register_proto(const struct netlink_proto *proto);

/** Free the state of a netlink socket and what is queued on it, once the
 * family or protocol that keeps something for its port has heard of the close.
 * Process context without net_lock; may sleep. */
void netlink_close(struct socket *sock);

/** Bind `sock` to the port id `pid` and the multicast `groups`, a bit for
 * each of groups 1 to 32. With `pid` 0 the kernel picks one: the
 * calling process's id when no other netlink socket has it, else the next
 * free one of a count from 2^31, where no process id is. Returns 0, or
 * -EADDRINUSE when another socket of this protocol has the port id asked
 * for, or -EINVAL for an unknown generic group. Takes
 * `net_lock` itself. */
int netlink_bind(struct socket *sock, uint32_t pid, uint32_t groups);

/** Put the groups `sock` has joined in `words`, `max` of them, as Linux's
 * NETLINK_LIST_MEMBERSHIPS gives them: group G is bit (G - 1) % 32 of word
 * (G - 1) / 32. Returns the number of words the groups need, which may pass
 * `max`, 0 for none. Takes net_lock. */
uint32_t netlink_memberships(struct socket *sock, uint32_t *words, uint32_t max);

/** Set the SOL_NETLINK option `optname` of `sock` to `val`, the int the caller
 * gave in `optlen` bytes: NETLINK_ADD_MEMBERSHIP and NETLINK_DROP_MEMBERSHIP a
 * group, including generic groups above 32; NETLINK_NO_ENOBUFS, NETLINK_EXT_ACK
 * and NETLINK_CAP_ACK. Another option has no effect. Returns 0, or -EINVAL for
 * a value shorter than an int or a group of 0 or less or an unknown generic
 * group, or -ENOMEM. Takes net_lock. */
int32_t netlink_setsockopt(struct socket *sock, int optname, int val, int optlen);

struct netdev;

/** Send the option of `len` bytes at `opt`, of a router advertisement from
 * `src` received on `nd`, to RTNLGRP_ND_USEROPT as RTM_NEWNDUSEROPT, as
 * Linux sends RDNSS and DNSSL options for a program to take the name
 * servers from. Interrupts off. */
void netlink_nd_useropt(const struct netdev *nd, const uint8_t *src, const uint8_t *opt,
                        uint32_t len);

/** The socket's own sockaddr_nl, SOCKADDR_NL_LEN bytes at `sa`, binding it
 * first when it is not bound, as Linux does. */
void netlink_name(struct socket *sock, uint8_t *sa);

/** Take the netlink messages of `buf`, `len` bytes the caller copied in, and
 * queue the answers of those with NLM_F_REQUEST, made in the network
 * namespace the socket was made in, which it holds while it is open, as on
 * Linux, whatever the writer's (`net_ns_lend`); returns `len` or -ENOMEM.
 * The messages end at one shorter than a header or longer than the bytes
 * left, and what follows is ignored, as Linux ignores it: iproute2's ip sends
 * a request in a buffer longer than the request, with zeros after it. An
 * unbound socket is bound first, as by `netlink_bind` with 0. On a socket of
 * NETLINK_KOBJECT_UEVENT a datagram to the kernel is dropped. The caller has a
 * reference to the socket but does not have it, since a request may sleep and
 * another thread reads the answers meanwhile, as Linux's netlink_sendmsg takes
 * no lock_sock. The caller has none of the locks a request takes, the
 * configuration's among them (netlink.c). */
int32_t netlink_send(struct socket *sock, const uint8_t *buf, uint32_t len);

/* The destination of a datagram a program sends, from its sockaddr_nl:
 * the port, 0 for the kernel, and the group, the lowest bit of nl_groups
 * as a number from 1, or 0; and of its sender, whether it may send to a
 * group or a port, as CAP_NET_ADMIN lets it on Linux, and its process,
 * user and group ids, which a receiver with SO_PASSCRED gets. */
struct nl_dest {
    uint32_t pid;
    uint32_t group;
    int privileged;
    int32_t cred[3];
};

/** Send as `netlink_send` does, to `dst`. On a socket of
 * NETLINK_KOBJECT_UEVENT a datagram to a group goes whole to every such
 * socket of the sender's namespace in that group, the sender too when it is
 * in it, and a datagram to a port to that socket, as udevd passes uevents
 * on to libudev's monitors: `len`, -EPERM for a sender without the
 * privilege, -ECONNREFUSED for a port no socket has, -EMSGSIZE past
 * NL_DGRAM_MAX bytes, or -ENOMEM, when no socket has got it. */
int32_t netlink_send_to(struct socket *sock, const uint8_t *buf, uint32_t len,
                        const struct nl_dest *dst);

/** Send the uevent of `len` bytes at `msg` to every NETLINK_KOBJECT_UEVENT
 * socket of the first network namespace in group 1, as Linux broadcasts
 * kobject uevents; a socket whose queue would pass its bound (netlink.c)
 * misses it, as a notification is missed, and one for which no memory is free
 * gets it late. Returns 0, or, with `waits`, -EAGAIN with nothing sent while so
 * many notices are late that there is no room to keep this one, for the caller
 * to wait for memory and send it again, since nobody tells of a device twice.
 * Takes net_lock. */
int netlink_uevent(const uint8_t *msg, uint32_t len, int waits);

/** The attribute `type` among the `len` bytes of attributes at `at`, its
 * type's NLA_F_NESTED and NLA_F_NET_BYTEORDER bits aside, with its
 * payload's length in `*alen`; NULL when there is none. */
const uint8_t *netlink_attr(const uint8_t *at, uint32_t len, uint16_t type, uint16_t *alen);

/**
 * Read into `*a` what the `len` bytes at `ifi`, a `struct ifinfomsg` and
 * its attributes, ask of an interface to be made (netdev.h): its flags,
 * IFLA_IFNAME, IFLA_ADDRESS, IFLA_MTU, IFLA_MASTER, and the namespace of
 * IFLA_NET_NS_PID or IFLA_NET_NS_FD, else the caller's. A RTM_NEWLINK's
 * body is read so, and a veth's VETH_INFO_PEER. Returns 0; -EINVAL for a
 * body shorter than the `ifinfomsg`, an address not six bytes long, an MTU
 * not four bytes long or outside NETDEV_ETH_MTU_MIN to NETDEV_ETH_MTU_MAX,
 * or an index or namespace attribute not four bytes long; -EADDRNOTAVAIL
 * for a group's address or all zeros; or `net_ns_named`'s error.
 */
int netlink_link_args(const uint8_t *ifi, uint32_t len, struct netdev_link_args *a);

/** The protocol `sock` was made with, NETLINK_ROUTE and the rest, which
 * SO_PROTOCOL reads. */
int netlink_protocol(struct socket *sock);

/** The nl_groups of the sender's address of the datagram `sock` read or
 * peeked at last: the bit of the group it was sent to, as Linux's
 * netlink_group_mask gives it, and 0 for an answer or a group above 32. The
 * caller has had the socket (`socket_lock`) since that read. */
uint32_t netlink_last_group(struct socket *sock);

/** The sender's port of that datagram, 0 for the kernel, and its process,
 * user and group ids into `cred`, all 0 for the kernel, for the same
 * caller. */
uint32_t netlink_last_sender(struct socket *sock, int32_t cred[3]);

/** Bytes in the oldest queued datagram, or -1 when none is queued. */
int netlink_pending(struct socket *sock);

/** Copy part of the oldest datagram from `offset` without taking it; the
 * count copied, 0 past its end, or -1 when none is queued. */
int netlink_peek(struct socket *sock, uint32_t offset, uint8_t *buf, int len);

/** Drop the oldest queued datagram. */
void netlink_consume(struct socket *sock);

/** Note a read of `len` bytes on `sock`: the largest read so far sizes the
 * answers built after it, as Linux sizes a dump's buffers by its reader's
 * (NL_DGRAM_MAX in netlink.c). Called under `net_lock`. */
void netlink_note_recv(struct socket *sock, uint32_t len);

/** Internal generic transport: copy replies and multicast datagrams.
 * Each takes net_lock; return 0 or negative errno. */
int netlink_genl_reply(struct socket *sock, uint32_t portid, const uint8_t *data, unsigned len);
int netlink_genl_multicast(uint32_t group, const uint8_t *data, unsigned len);
/** Queue one generic datagram for the socket of `portid`; 0, -ECONNREFUSED
 * when there is none, -EMSGSIZE, or -ENOBUFS when it misses it, as a member of
 * a group does (`netlink_proto_multicast`). Takes net_lock. */
int netlink_genl_unicast(uint32_t portid, const uint8_t *data, unsigned len);

/** Add the answer `data` of `len` bytes, one or more messages, to the one the
 * current thread makes (`netlink_answer`), or queue it, on `sock`
 * of NETLINK_GENERIC or a registered protocol, bound to `portid`, which each
 * message's header gets as its port id. Returns 0, -ENOENT when `sock` is
 * not bound to `portid`, -EMSGSIZE or -ENOMEM. Takes net_lock. */
int netlink_proto_reply(struct socket *sock, uint32_t portid, const uint8_t *data, unsigned len);
/** Queue `data` on every socket of `protocol` in the first namespace that
 * has joined `group`; a socket whose queue is full misses it and its next
 * receive fails with ENOBUFS, unless it set NETLINK_NO_ENOBUFS, and one for
 * which no memory is free gets it as soon as there is some.
 * Returns 0, -EMSGSIZE, or -ENOBUFS when one missed it. Takes net_lock. */
int netlink_proto_multicast(int protocol, uint32_t group, const uint8_t *data, unsigned len);
/** Queue `data` on the socket of `protocol` bound to `portid`, as
 * `netlink_genl_unicast` does for NETLINK_GENERIC. Takes net_lock. */
int netlink_proto_unicast(int protocol, uint32_t portid, const uint8_t *data, unsigned len);
/** Queue NLMSG_ERROR for a bounded request, honoring CAP_ACK and EXT_ACK.
 * Return 0, -ENOENT for a closed socket, -EMSGSIZE or -ENOMEM. */
int netlink_ack(struct socket *sock, const uint8_t *req, int error, const char *detail,
                unsigned bad_offset);

/* A request of NETLINK_GENERIC or a registered protocol while it is answered.
 * The first four members are the caller's; `run` sets the others for the error
 * it returns, and finds them empty each time it begins. */
struct netlink_request {
    struct socket *sock;
    uint32_t portid;
    const uint8_t *req; /* its header, whose nlmsg_len is at most `len` */
    unsigned len;
    const uint8_t *failed; /* the message at fault, for a batch; `req` at first */
    const char *detail;    /* static text on the error, or NULL */
    unsigned bad;          /* the offset of the attribute at fault, or 0 */
};

/**
 * Answer the request `r` by `run`, and queue its answer whole or not at all.
 *
 * What `run` gives `netlink_proto_reply` and `netlink_ack` is kept until it
 * returns: 0 for an answer that is complete, 1 for one that a positive
 * acknowledgement ends, or a negative errno, whose message is then the whole
 * answer. -ENOMEM says that it changed nothing: when a refusal marked the call
 * it runs again after a wait for reclaim, for four seconds at most. So a `run`
 * that changes something asks for all its memory first, its replies' too. For
 * the acknowledgement of one that is done only that memory is waited for.
 *
 * Returns 0, or -ENOENT for a closed socket or -ENOMEM with nothing queued; the
 * call is not marked, so that the send does not run again. Process context
 * with no lock held; may sleep.
 */
int netlink_answer(struct netlink_request *r, int (*run)(struct netlink_request *r));

#endif /* _NETLINK_H_ */
