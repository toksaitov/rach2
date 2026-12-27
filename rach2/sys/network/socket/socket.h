#ifndef _SOCKET_H_
#define _SOCKET_H_

#include "../../lib/kint.h"
#include "../../lib/spinlock.h"
#include "address.h"
#include "socklock.h"
#include "../../proc/process.h"
#include "../../proc/wait_queue.h"

/*
 * socket: the kernel object behind a descriptor of type FD_TYPE_SOCKET, for
 * AF_INET and AF_INET6 stream, datagram and raw sockets and for AF_PACKET and
 * AF_NETLINK ones. A socket is allocated from the heap and kept on a list of
 * the live sockets. Its reference count has one for each descriptor that refers
 * to it, which fork, dup and a descriptor passed over a local socket add to,
 * and the socket is torn down when the last goes.
 *
 * A stream is guarded by its own lock (socklock.h): a call takes it with
 * `socket_lock`, a segment or a timer with `socket_lock_spin`, and what those
 * find of a socket that a call has they leave to that call. What a stream sends
 * goes through the rest of the network, so a call enters a bracket too
 * (`net_enter`), for as long as it sends.
 *
 * The calls of a datagram, raw, packet or netlink socket take the same lock,
 * but a netlink send, whose request may sleep (`netlink_send`). An arrival
 * does not: what it reads, the socket's addresses and its filter among it,
 * changes under `net_lock` alone, while no packet is in the stack, and what it
 * writes, the queue, the error and the count of drops, has a lock of its own,
 * `rx_lock`, since two processors may deliver to one socket. What the kernel
 * queues on a netlink socket, and the port and the groups it goes by, change
 * under `net_lock`.
 */

#define SOCK_STREAM         1 /* TCP */
#define SOCK_DGRAM          2 /* UDP */
/* An AF_INET raw socket of IPPROTO_ICMP, or an AF_INET6 one of
 * IPPROTO_ICMPV6 (raw.h). An AF_INET one opened with
 * IPPROTO_RAW has protocol 0 and accepts the interface ioctls and nothing
 * else: a DHCP client opens one to ask this machine about itself (busybox's
 * `udhcp_read_interface`), and every other operation on it is refused. */
#define SOCK_RAW            3
#define AF_INET             2  /* IPv4 address family */
#define AF_INET6            10 /* IPv6 address family */
/* Linux's default and largest receive budget of a datagram socket, its
 * `net.core.rmem_default` and `rmem_max`, and the least SO_RCVBUF leaves
 * it, SOCK_MIN_RCVBUF. SO_RCVBUF doubles what it is given, as Linux does, to
 * cover each datagram's record; a socket's budget is `rcvbuf`. */
#define SOCK_RCVBUF_DEFAULT 212992
#define SOCK_RCVBUF_MAX     212992
#define SOCK_RCVBUF_MIN     2304
/* The largest backlog a listener, a local one too, gets from `listen`: Linux's
 * net.core.somaxconn, 4096 unless written through
 * /proc/sys/net/core/somaxconn. A listener made before a write keeps its own.
 */
extern int net_somaxconn;

/* What a receive or a stream send that does not wait returns when it would
 * have to wait: EAGAIN, negated. */
#define SOCK_EAGAIN (-11)

/* What `socket_dgram_wait` returns when the socket was shut for receiving
 * and holds no datagram: the receive returns 0, with no sender. */
#define SOCK_RECV_SHUT 1

/* The bits of a socket's `shutdown`, Linux's RCV_SHUTDOWN and
 * SEND_SHUTDOWN. */
#define SOCK_RCV_SHUTDOWN  0x1
#define SOCK_SEND_SHUTDOWN 0x2

/* Policy: an AF_INET6 socket holds at most eight multicast memberships
 * (IPV6_JOIN_GROUP), each a group on one interface. */
#define SOCK_GROUPS6 8

/* The ancillary data a socket asks a receive for, the bits of `rxopt`:
 * IPV6_RECVPKTINFO, IPV6_RECVHOPLIMIT and IPV6_RECVTCLASS of an AF_INET6
 * socket, IP_RECVTTL of an AF_INET one, SO_PASSCRED of an AF_NETLINK one,
 * and the SO_TIMESTAMP family of a UDP, raw or packet socket: TSTAMP asks
 * for the time of arrival, TSTAMPNS in nanoseconds, TSNEW in the 64-bit
 * layout of SO_TIMESTAMP_NEW and SO_TIMESTAMPNS_NEW. */
#define SOCK_RX_PKTINFO  0x1
#define SOCK_RX_HOPLIMIT 0x2
#define SOCK_RX_TCLASS   0x4
#define SOCK_RX_TTL      0x8
#define SOCK_RX_CREDS    0x10
#define SOCK_RX_TSTAMP   0x20
#define SOCK_RX_TSTAMPNS 0x40
#define SOCK_RX_TSNEW    0x80

/* The bits of `rxopt4`, the ancillary data an AF_INET socket's receives
 * give beside IP_RECVTTL's: IP_PKTINFO, the interface a datagram came in
 * on, the local address a reply goes from and its destination; and
 * IP_RECVTOS, its type of service. IP_RETOPTS keeps the caller's setting. */
#define SOCK_RX4_PKTINFO 0x1
#define SOCK_RX4_TOS     0x2
#define SOCK_RX4_RETOPTS 0x4

/* The address families whose ICMP errors a socket queues. */
#define SOCK_ERR_V4 0x1
#define SOCK_ERR_V6 0x2

/* Linux's sock_extended_err fields for a queued ICMP error. */
struct net_rxerror {
    uint32_t error;
    uint8_t origin, type, code, pad;
    uint32_t info, data;
};

#define NET_ERR_ICMP  2
#define NET_ERR_ICMP6 3

/**
 * Whether the ICMP or ICMPv6 error `e` is one Linux calls fatal, which a
 * connected UDP, ICMP or raw socket reports though it did not ask for
 * errors (`recverr`): a port, protocol or host that is not there, a
 * prohibition, a parameter problem, or a datagram too big. The others, no
 * route, a host that does not answer and a time exceeded, may pass, and only
 * a socket that asked hears of them.
 */
int net_rxerror_fatal(const struct net_rxerror *e);

/* The bits of `sockflags`: SO_DEBUG, SO_OOBINLINE and SO_PASSCRED as a
 * socket of any family keeps them, though only a netlink socket's receives
 * carry credentials (`rxopt`); TCP_NODELAY and TCP_CORK of a stream
 * (`tcp_output`); whether SO_SNDBUF and SO_RCVBUF were set, which then
 * bound a stream's queue and window; SO_RXQ_OVFL, with which a receive
 * reports the datagrams the queue dropped (`drops`); and SO_REUSEPORT,
 * with which UDP sockets or TCP listeners of one owner share a port
 * (`socket_reuseport_shares`). */
#define SOCK_F_DEBUG     0x001
#define SOCK_F_OOBINLINE 0x002
#define SOCK_F_PASSCRED  0x004
#define SOCK_F_NODELAY   0x008
#define SOCK_F_CORK      0x010
#define SOCK_F_SNDBUF    0x020
#define SOCK_F_RCVBUF    0x040
#define SOCK_F_RXQ_OVFL  0x080
#define SOCK_F_REUSEPORT 0x100

/* Linux's default SO_SNDBUF of a datagram socket, `net.core.wmem_default`, a
 * stream's being `tcp_wmem`'s middle value (tcp/tcpbuf.h); the most SO_SNDBUF
 * takes, `wmem_max`, before it doubles it; and the least it leaves, Linux's
 * SOCK_MIN_SNDBUF. */
#define SOCK_SNDBUF_DEFAULT 212992
#define SOCK_SNDBUF_MAX     212992
#define SOCK_SNDBUF_MIN     4608

/* A time limit of SO_RCVTIMEO or SO_SNDTIMEO that waits not at all, as a
 * negative one does on Linux; 0 is no limit. */
#define SOCK_TIMEO_NOW 0xFFFFFFFFFFFFFFFFull

/*
 * What the network layer saw of a datagram it delivered to a UDP or raw
 * socket, kept beside the datagram for the ancillary data of `recvmsg`.
 * UDP over IPv4 keeps the destination alone: `udp_rx` is not given the
 * interface, the TTL or the type of service, so they are 0, -1 and -1.
 */
struct net_rxinfo {
    net_addr_t dst;   /* the destination the datagram was sent to */
    uint32_t ifindex; /* the interface it came in on, 0 when not known */
    uint32_t reply4;  /* IPv4: the local address a reply goes from, or 0 (`socket_rx_reply4`) */
    int16_t hlim;     /* its hop limit, or -1 when not known */
    int16_t tclass;   /* its traffic class, or -1 when not known */
    int64_t tsec;     /* when it was queued, by `rtc_realtime`: seconds */
    int32_t tnsec;    /* and nanoseconds */
    uint32_t drops;   /* the socket's `drops` when it was queued */
    /* A packet socket's, which PACKET_AUXDATA reports: the frame's bytes
     * from where the socket reads, before its filter cut them, `origlen`;
     * the bytes it kept, `snaplen`; and where in them the network header
     * begins, `netoff`. */
    uint32_t origlen, snaplen;
    uint16_t netoff;
};

/*
 * What one send asks beyond the socket's options: the control messages of
 * `sendmsg`, IPV6_PKTINFO, IPV6_HOPLIMIT and IPV6_TCLASS, or IP_PKTINFO,
 * IP_TTL and IP_TOS, and SO_MARK.
 */
struct net_txopt {
    net_addr_t src; /* the source to send from; unspecified for the usual */
    int ifindex;    /* the interface to leave by, or 0 */
    int16_t hlim;   /* the hop limit or TTL, or -1 for the socket's */
    int16_t tclass; /* the traffic class or type of service, -1 for the socket's */
    uint32_t mark;  /* the mark, when `marked`, in place of the socket's */
    uint8_t marked;
};

/*
 * One received datagram, a block of the heap that begins with this record of
 * what a receive reports of it and has its `len` bytes `at` bytes from the
 * start. A UDP datagram keeps its sender in
 * `src` and `port`; a raw one its IP source in `src`; a packet socket's its
 * link address in `lladdr`, `pkttype` and `llproto`, and its interface in
 * `info.ifindex`. An error record holds the original destination in `src`
 * and `port`, the ICMP sender in `info.dst` and the error in `error`.
 */
struct sock_dgram {
    struct sock_dgram *next;
    uint32_t len;
    uint32_t at;
    uint32_t held; /* what the queue is charged for it, the block's bytes */
    net_addr_t src;
    uint16_t port;
    struct net_rxinfo info;
    uint8_t lladdr[6];
    uint8_t pkttype;
    uint16_t llproto;
    struct net_rxerror error;
};

/* The bytes before the packet in a block that a datagram's queue may take over
 * (core/rxblock.h): room for the record, the longest a keeper puts there. */
#define RX_BLOCK_HEAD ((uint32_t)sizeof(struct sock_dgram))

/*
 * A queue of received datagrams in arrival order, whole, within a budget
 * of bytes: a datagram is taken while the bytes held, each datagram's
 * record counted with it, are within the socket's `rcvbuf`, and dropped
 * otherwise, as Linux drops one that finds the receive buffer full. So an
 * empty queue takes any datagram, however long.
 */
struct sock_dgq {
    struct sock_dgram *head, *tail;
    uint32_t count; /* datagrams queued */
    uint32_t bytes; /* their payloads' bytes */
    uint32_t held;  /* the heap they hold, records included */
};

/**
 * Append a copy of the `len` bytes at `data` to `q`, with the record
 * `meta`'s fields beside it, under the budget `rcvbuf`. Returns the record
 * queued, or NULL when the budget is spent or there is no memory, which
 * drops the datagram. The caller has the queue, and interrupts off.
 */
struct sock_dgram *sock_dgq_put(struct sock_dgq *q, int rcvbuf, const struct sock_dgram *meta,
                                const uint8_t *data, uint32_t len);

/** `sock_dgq_put` of a datagram that nobody but the queue reads any more, which
 * takes over the block that `data` lies in and so needs no memory, as Linux
 * queues the sender's sk_buff. A datagram that fills less than half of its
 * block is copied into one of its size while memory can be had, so that small
 * ones do not spend the budget by large blocks. */
struct sock_dgram *sock_dgq_keep(struct sock_dgq *q, int rcvbuf, const struct sock_dgram *meta,
                                 const uint8_t *data, uint32_t len);

/** The bytes of the datagram `d`. */
#define SOCK_DGRAM_DATA(d) ((uint8_t *)(d) + (d)->at)

/** Unlink the oldest datagram of `q` and return it for the caller to free
 * with `kfree`, or NULL when `q` is empty. The caller has the queue: the
 * socket's `rx_lock`, or the stack to itself. */
struct sock_dgram *sock_dgq_pop(struct sock_dgq *q);

/** Free every datagram of `q` and leave it empty. The caller has the queue. */
void sock_dgq_flush(struct sock_dgq *q);

/** Copy up to `len` bytes of the oldest datagram of `q`, from `offset`
 * bytes into it: the count copied, 0 at or past its end or for a negative
 * `len`, or -1 when `q` is empty. The caller has the queue. */
int sock_dgq_peek(const struct sock_dgq *q, uint32_t offset, uint8_t *buf, int len);

struct cgroup;       /* defined in ../../proc/cgroup */
struct fown;         /* defined in ../../fs/fowner.c */
struct tcb;          /* defined in tcp/tcp.h */
struct sock_fprog_k; /* defined in sockfilter.h */

/* The bit of `ready`, past the POLL* events of poll(2), that says a receive
 * of the stream would find nothing and wait: it has a connection, or one in
 * its handshake, with no byte queued, no end of input and no error. */
#define SOCK_READY_EMPTY 0x10000u

typedef struct socket {
    struct socket *next; /* the list of live sockets */
    int in_use;
    /* A stream's guards the members below that a call or a segment changes,
     * and the control block, `tcb`; not the list's, the counts' or those
     * `accept_lock` guards. A datagram, raw or packet socket's orders its
     * calls; what an arrival reads of one changes in a `net_lock` bracket, and
     * what it writes has `rx_lock`. */
    struct sock_lock lock;
    /* Who uses the socket: its descriptors, a call that sleeps on it, and a
     * listener's queue before accept (`socket_ref`). With the last the socket
     * is closed. */
    unsigned int refcount;
    /* Who keeps the record: one for all of `refcount`, one for each TCP
     * control block made for the socket and one for each handshake a listener
     * began, which may outlive its close (`socket_hold`). */
    unsigned int holds;
    int type; /* SOCK_DGRAM, SOCK_STREAM or SOCK_RAW */
    /* AF_INET, AF_PACKET for the tap above the Ethernet layer (packet.h), or
     * AF_NETLINK for the kernel's routing answers (netlink.h). The three
     * families share this record, and the code of the other two branches on
     * it. */
    uint16_t family;
    uint16_t local_port;
    /* The port a stream's bind counted in TCP's table of ports in use
     * (`tcp_bind`), which its last close takes back; 0 for none. */
    uint16_t port_held;

    /* The canonical address bind gave, including an IPv6 link's scope.
     * Unspecified means any address in the binding's family; :: also
     * accepts IPv4 unless v6only is set. */
    net_addr_t local_ip;

    /* For AF_PACKET, the EtherType this socket sends and receives, in host
     * order, or 0 for none. Linux takes it in network order at `socket` and
     * again in the `sockaddr_ll` at `bind`, where a nonzero one replaces it; a
     * socket whose protocol is 0 receives nothing, which is what a client
     * that asked for nothing asked for. For a raw socket, the IP protocol,
     * or 0 for AF_INET's descriptor that takes only the interface ioctls. */
    uint16_t protocol;
    /* Whether a netlink or packet socket was made as SOCK_RAW, which SO_TYPE
     * reports: its `type` is SOCK_DGRAM either way. The two are one thing to
     * netlink; a packet socket reads and sends its frames whole with it
     * (packet.h). */
    uint8_t made_raw;
    /* Whether a packet socket's receives give PACKET_AUXDATA. */
    uint8_t auxdata;

    /* The hop limit of this socket's datagrams, IP_TTL_DEFAULT until the
     * IP_TTL option sets it, as traceroute does. A UDP send and a raw send
     * both use it. */
    uint8_t ip_ttl;

    /* The options of a UDP or raw send to an IPv4 group (syscall_net.c):
     * `mc_ttl`, IP_MULTICAST_TTL, its hop limit, 1 unless set; `mc_loop`,
     * IP_MULTICAST_LOOP, which is kept and read back, though no IPv4 group
     * can be joined here for such a datagram to come back to; `mc_index`,
     * IP_MULTICAST_IF's interface, the index of the one it leaves by when
     * the send names none, or 0 for the route's; and `mc_addr` its source
     * when neither the socket's address nor the send names one, or 0. */
    uint8_t mc_ttl;
    uint8_t mc_loop;
    int mc_index;
    uint32_t mc_addr;

    /* Remote endpoint: a stream's peer, or the address a datagram socket was
     * connected to. A connected datagram socket sends there without being told
     * again, and receives from nobody else, which is what `connect` means for
     * UDP and what a DHCP client's renewal uses. */
    net_addr_t remote_ip;
    uint16_t remote_port;
    int connected;
    int v6only; /* IPV6_V6ONLY; zero permits mapped IPv4 peers */

    /*
     * The IPv6 options of an AF_INET6 socket, which its UDP and raw sends and
     * its receives honour (syscall_net.c). `hops6` is IPV6_UNICAST_HOPS, -1 for
     * the default of 64; `mhops6` IPV6_MULTICAST_HOPS, 1 unless set; `tclass6`
     * IPV6_TCLASS, 0 to 255; `mif6` IPV6_MULTICAST_IF, the index of the
     * interface a datagram to a group leaves by when its address names none, or
     * 0; `mloop6` IPV6_MULTICAST_LOOP, whether such a datagram also comes back
     * to this machine's members of the group; `rxopt` the SOCK_RX_* the
     * receives answer with, of either family; `csum6` IPV6_CHECKSUM, where in
     * a raw socket's messages the kernel writes and checks their checksum, -1
     * for nowhere. `groups6` are the `ngroups6`
     * groups IPV6_JOIN_GROUP made the socket a member of, each holding one join
     * of the interface, which the socket's end gives back.
     */
    int16_t hops6;
    int16_t mhops6;
    int16_t tclass6;
    uint8_t mloop6;
    uint8_t rxopt;
    int mif6;
    int csum6;
    struct {
        uint8_t group[16];
        int ifindex;
    } groups6[SOCK_GROUPS6];
    int ngroups6;

    /* The error an ICMP message reported for a connected datagram socket's
     * peer, ECONNREFUSED for a port unreachable, or 0: the next receive,
     * send or SO_ERROR reports it once, and poll reports POLLERR while it
     * waits, as Linux does. */
    int so_error;

    /* Three socket options. `broadcast`, SO_BROADCAST, is required before a
     * UDP datagram may go to a broadcast address, because a program that
     * broadcasts by accident reaches every machine on the wire. `reuseaddr`,
     * SO_REUSEADDR, lets UDP sockets share a port (`udp_bind`).
     * `bound_device`, SO_BINDTODEVICE, is an interface's index, or 0 for
     * none, also used as the scope of an IPv6 endpoint with no scope id. */
    int broadcast;
    int reuseaddr;
    int bound_device;

    /* A stream's keepalive and give-up (tcp.h): SO_KEEPALIVE, and
     * TCP_KEEPIDLE and TCP_KEEPINTVL in seconds and TCP_KEEPCNT, each 0 for
     * the /proc/sys default; TCP_USER_TIMEOUT in milliseconds, 0 for none.
     * A connection a listener accepts takes the listener's. */
    int keepalive;
    int keepidle;
    int keepintvl;
    int keepcnt;
    uint32_t user_timeout;
    /* 1 when TCP_QUICKACK was last set to 0: the mode a socket with no
     * connection reads back, and the connection `connect` opens starts
     * with (`pingpong`). */
    uint8_t quickack_off;
    /* TCP_DEFER_ACCEPT as Linux keeps it: the count of SYN-ACK
     * retransmissions its seconds span, 0 for none. Kept and read back
     * only; `accept` does not wait for data. A connection a listener
     * accepts does not take it. */
    uint8_t defer_accept;

    /* The TCP control block of a stream socket. NULL for the other types,
     * and for a stream before `connect` or `listen` or once the block has
     * been detached from it (tcp.h). */
    struct tcb *tcb;

    /* A listener's connections not yet accepted, the oldest first, linked by
     * `accept_next`, with their count, and `backlog`, from `listen`, the count
     * past which the queue is full. `accept_lock` guards the queue,
     * `listening`, which only the call that has the socket changes, and each
     * store of `ready`; `backlog` and the count are read without it. It is
     * Linux's rskq_lock: a connection whose handshake ends has its own lock and
     * may not take its listener's, and `accept` need not wait for a call that
     * has the listener. It comes after a socket's lock, and nothing is taken
     * under it. */
    struct spinlock accept_lock;
    struct socket *accept_first, *accept_last;
    struct socket *accept_next; /* of a connection in a listener's queue */
    volatile int accept_count;
    volatile int backlog;
    volatile int listening;

    /* The halves shut by shutdown(2), as Linux's sk_shutdown. On a stream
     * SOCK_RCV_SHUTDOWN, from SHUT_RD, makes a read of an empty stream the
     * end of input and poll report POLLIN and POLLRDHUP, and has new data
     * after this side's FIN answered with a reset (`tcp_rx_closed_data`);
     * SOCK_SEND_SHUTDOWN, from SHUT_WR, has poll report POLLOUT, where a
     * send fails with EPIPE. On a UDP or ICMP datagram socket
     * SOCK_RCV_SHUTDOWN ends a blocking receive of an empty queue with 0
     * and has poll report POLLIN and POLLRDHUP, SOCK_SEND_SHUTDOWN has a
     * send fail with EPIPE and no SIGPIPE, and both bits have poll report
     * POLLHUP. A raw socket's send still goes. */
    int shutdown;

    /*
     * Identity, for the files that report sockets. `inode` is this socket's
     * number in the one namespace `/proc/net/tcp`, `/proc/<pid>/fd/N` and
     * `fstat` all report it by (`socket_number`), and 0 for a connection not
     * yet accepted, as on Linux. `uid` is the owner: the effective uid of the
     * process that made the socket, or for a passive connection, which is
     * allocated in receive context with no process to ask, the listener's.
     */
    uint32_t inode;
    uint32_t uid;

    /* What an arrival and a call both change of a datagram, raw or packet
     * socket, `rq`, `errq`, `so_error` and `drops`, as Linux's
     * sk_receive_queue.lock guards its queue. Only whoever has the stack to
     * itself (net.h) may go without. It comes after every lock of a table,
     * and only the heap's are taken under it. */
    struct spinlock rx_lock;
    /* The queue of received datagrams (`sock_dgq`). `rcvbuf` is SO_RCVBUF,
     * the bytes it may hold. A netlink socket's queue is its own
     * (netlink.c), and `rq.count` alone is of that one. */
    struct sock_dgq rq;
    struct sock_dgq errq; /* ICMP errors about sent datagrams */
    uint8_t recverr;      /* SOCK_ERR_V4 and SOCK_ERR_V6 */
    int rcvbuf;
    uint32_t icmp_filter; /* a set bit blocks reception of that IPv4 ICMP type */

    /* IP_MTU_DISCOVER, an IP_PMTUDISC_* value: whether an IPv4 datagram
     * past its route's MTU leaves in fragments or is refused, and whether
     * one within it carries DF (`ip_tx_opts`). */
    uint8_t pmtudisc;

    /* What the network layer saw of the UDP, raw or packet datagram most
     * recently taken or peeked (`socket_dgram_take`), for recvmsg's ancillary
     * data. */
    struct net_rxinfo rx_last;
    /* Whether one has been, so that `rx_last` holds a datagram's: what
     * SIOCGSTAMP reports (`socket_gettstamp`). */
    uint8_t rx_any;

    /* What a poll of a stream answers now: the POLL* events it is ready
     * for, and SOCK_READY_EMPTY. `socket_publish` alone stores it, whole, so
     * that a reader with no lock loads one consistent answer, once. 0 and
     * unused for the other types. */
    volatile uint32_t ready;
    /* Counts the stores of `ready`: a call that waits for the stream gives
     * up its lock, and a count that has moved says that what it waits for may
     * have come (`socket_stream_wait`). */
    volatile uint32_t changes;
    /* The processes and pollers waiting for data, room, a connection or an
     * accept. A wake from the receive path wakes every one; each checks its
     * own condition again. */
    wait_queue_t waiters;

    /* AF_NETLINK only: the socket's port id and its queue of answers
     * (netlink.c). */
    void *netlink;
    /* The network namespace the socket was made in (proc/ns.h): NULL for
     * the first, whose interfaces are the machine's, and for a netlink
     * socket, which keeps its own (netlink.c), but for a NETLINK_NETFILTER
     * one of another namespace, whose rules it changes; `net_gone` in
     * socket.c once its namespace has ended. A socket of another reaches
     * what `socket_ns_reaches` allows, by its namespace's interfaces. */
    const struct netns *ns;
    /* The cgroup whose policy judges what the socket sends and is given
     * (`net_group_refuses_rx`, net_hook.h): that of the process that made it,
     * which a move of the process does not change, as on Linux, or for a
     * connection accepted its listener's. The socket holds a reference
     * (`cgroup_member_get`, `socket_set_group`). NULL for a family the policy
     * does not judge. */
    struct cgroup *group;
    /* The owner of the socket's description (fs/fowner.h), whom a stream's
     * urgent data signals, with a reference (`socket_set_owner`); NULL before
     * the description has one, and for a connection until its accept gave it
     * a description and a program that an owner. */
    struct fown *owner;
    /* The mark its datagrams and segments carry, Linux's SO_MARK, which a
     * send puts in `ip_mark` (ip.h) for the route lookup and the packet
     * hooks; 0 for none. A connection accepted takes its listener's. */
    uint32_t mark;

    /* The other options the socket keeps (syscall_net.c): `rxopt4`, the
     * SOCK_RX4_* bits; `tos`, IP_TOS, the type of service of its IPv4
     * datagrams and segments; `sockflags`, the SOCK_F_* bits; `sndbuf`,
     * SO_SNDBUF as Linux keeps it, doubled; `priority`, SO_PRIORITY, which
     * orders nothing here, where no queue stands before a card's driver;
     * `linger_on` and `linger`, SO_LINGER's switch and seconds, which a
     * stream's last close obeys (`socket_close`); `rcvtimeo` and
     * `sndtimeo`, SO_RCVTIMEO and SO_SNDTIMEO in ticks, 0 for none and
     * SOCK_TIMEO_NOW for no wait (`socket_deadline`); and `filter`, the
     * classic BPF program SO_ATTACH_FILTER gave, which every datagram must
     * pass before it is queued (sockfilter.h), locked against change by
     * SO_LOCK_FILTER with `filter_locked`. A connection accepted takes its
     * listener's (`socket_take_options`). `drops` counts the datagrams its
     * queue had no room for, which SO_RXQ_OVFL reports. */
    uint8_t rxopt4;
    uint8_t tos;
    uint16_t sockflags;
    uint8_t linger_on;
    uint8_t filter_locked;
    int sndbuf;
    uint32_t priority;
    uint32_t linger;
    uint64_t rcvtimeo;
    uint64_t sndtimeo;
    struct sock_fprog_k *filter;
    uint32_t drops;
} socket_t;

/* Whether a receive on `sock` that does not wait answers -EAGAIN now: a
 * stream with SOCK_READY_EMPTY in its `ready`, loaded once, with no lock.
 * As when Linux's tcp_recvmsg finds the queue empty and lets lock_sock go,
 * a byte that comes the moment after is the next receive's. */
#define SOCKET_EMPTY(sock) ((sock)->type == SOCK_STREAM && ((sock)->ready & SOCK_READY_EMPTY) != 0)

/**
 * Take `sock` for a call, as Linux's lock_sock, waiting while another call has
 * it. The caller may sleep, holds no spinlock, and may sleep and copy to and
 * from user memory while it has the socket. What an arrival reads of a
 * datagram, raw or packet socket changes under `net_lock` as well, and what it
 * writes under `rx_lock`.
 */
void socket_lock(struct socket *sock);

/** Let go of what `socket_lock` took, after the segments and the timer's work
 * that came meanwhile. The caller has a reference to `sock` or a hold on it. */
void socket_unlock(struct socket *sock);

/** Take the spinlock of the stream `sock` in the code of a segment or of a
 * timer, and return the flags for `socket_unlock_spin`. The socket is the
 * caller's only when `sock_owned` then says 0. */
uint32_t socket_lock_spin(struct socket *sock);

/** `socket_lock_spin` for a new connection under its listener's lock. */
uint32_t socket_lock_spin_nested(struct socket *sock);

/** Let go of what `socket_lock_spin` took. */
void socket_unlock_spin(struct socket *sock, uint32_t flags);

/** Keep `owner`, the owner of the description of `sock`, to be signalled of
 * urgent data until the socket's end, with a reference of the socket's own. A
 * socket has one description for its life, so the first owner given stays. The
 * caller has a reference to `sock` and not its lock, and may sleep. */
void socket_set_owner(struct socket *sock, struct fown *owner);

/** Have `sock`, which has none yet, belong to the cgroup `group`, holding a
 * reference to it until the socket's end; NULL leaves it with none. The
 * caller keeps `group` meanwhile (`cgroup_get`). */
void socket_set_group(struct socket *sock, struct cgroup *group);

/** Give `to`, the socket of a connection the listener `from` accepted, the
 * options of `from` that a connection inherits on Linux: the keepalive and
 * its values, the give-up, the interface, the mark, the buffers, the
 * priority, the linger, the time limits, the flags, the hop limits, the
 * class or type of service, the lock of the filter and the cgroup; TCP
 * gives it a copy of the filter itself. The caller has `from`. */
void socket_take_options(struct socket *to, const struct socket *from);

/** The interface a datagram the IP layer is delivering came in on: the
 * card's index (`ip_rx_ifindex`), or `lo`'s, of its network namespace,
 * for one off the loopback backlog. Called with interrupts off. */
uint32_t socket_rx_ifindex(void);

/**
 * The local address a reply to the IPv4 datagram for `dst` that the IP layer
 * is delivering goes from, as Linux's fib_compute_spec_dst chooses it: `dst`
 * when it is an address of the network namespace `ip_ns`, else, for a
 * broadcast, the first address of the interface it came in on, 0 when that
 * has none. It is judged as the datagram comes, in its own namespace, and
 * kept with it. Called with interrupts off.
 */
uint32_t socket_rx_reply4(uint32_t dst);

/**
 * The deadline of a wait of a call on `sock`, taken once at the call's
 * start as Linux's sock_rcvtimeo and sock_sndtimeo take the limit: with
 * `send` SO_SNDTIMEO's, else SO_RCVTIMEO's. 0 for none, SOCK_TIMEO_NOW for
 * no wait, else the tick at which the wait ends.
 */
uint64_t socket_deadline(const struct socket *sock, int send);

/**
 * Wait on `sock`'s queue until `cond(arg)`, a signal, or the tick
 * `deadline` (`socket_deadline`), and leave the wait's verdict to the
 * caller's test of `cond`. Returns 0 when `cond` held, which another call may
 * have undone since, so the caller judges again and waits on; -EAGAIN when the
 * deadline passed first or there is no wait (SOCK_TIMEO_NOW); or -EINTR
 * for a signal, which a wait with a limit does not restart, as Linux's
 * sock_intr_errno gives -ERESTARTSYS only for a wait with none.
 */
int socket_wait(struct socket *sock, int (*cond)(void *), void *arg, uint64_t deadline);

/**
 * `socket_wait` for a call that has the stream `sock`: the socket is let go for
 * each sleep and taken again after it, as Linux's sk_wait_event, and `cond` is
 * asked only while the caller has it. Whatever the caller read of the
 * connection before may have changed when this returns, whether or not it
 * slept.
 */
int socket_stream_wait(struct socket *sock, int (*cond)(void *), void *arg, uint64_t deadline);

/**
 * Before the last close of `sock` by a process, obey SO_LINGER as Linux's
 * tcp_close does: a stream whose linger is on with 0 seconds is reset and
 * its queued data dropped (`tcp_forget_queued`); with more, and no unread
 * data, its FIN goes after the queued data and the close waits until the
 * peer has acknowledged it, the time runs out or a signal comes. Then drop
 * the reference (`socket_unref`). A process that is exiting does not wait,
 * as Linux skips the wait for PF_EXITING, and neither does a kernel thread,
 * which closes for a program that has gone on and serves others besides.
 */
void socket_close(struct socket *sock);

/** Whether a bound socket accepts a datagram at the canonical address: one
 * of the datagram's network namespace, `ip_ns`, bound to that address or to
 * any. */
int socket_address_matches(const struct socket *sock, net_addr_t dst);
/** Whether the bindings of two sockets cover any common local address. */
int socket_bind_conflict(const struct socket *a, const struct socket *b);
/** Whether `a` and `b` may share a port: both set SO_REUSEPORT and have
 * one owner. */
int socket_reuseport_shares(const struct socket *a, const struct socket *b);
/** Whether another bound stream socket of the other family conflicts with
 * sock at port, one that shares by SO_REUSEPORT aside; sock is excluded. The
 * caller holds the lock of TCP's tables, under which a stream takes a port. */
int socket_stream_conflict(const struct socket *sock, uint16_t port);

/** Start with no sockets; called once from init_network. */
void socket_init(void);

/**
 * Allocate a socket of `type`, SOCK_STREAM, SOCK_DGRAM or SOCK_RAW, from the
 * heap and put it on the list: AF_INET, one reference, the default hop limit
 * and no inode number. Returns NULL with no memory. The caller sets the
 * family, the protocol and the owner's uid, since whether there is a process
 * to take the uid from depends on the caller's context. Takes the list's lock
 * itself, and may be called from the receive path, where an incoming SYN
 * allocates one.
 */
struct socket *socket_alloc(int type);

/** Give `sock`, which gets its first descriptor, its inode number
 * (`socket_inode_next`), as Linux numbers a socket at socket(2) or accept(2)
 * and no connection before. The caller may sleep and does not have the
 * socket. */
void socket_number(struct socket *sock);

/** Whether `s` was made in a network namespace other than the first. A
 * socket of one, of any kind, binds, connects, sends and receives by that
 * namespace's interfaces alone, and by its `lo` as `socket_ns_reaches` allows
 * (`do_bind` and the rest in syscall_net.c). */
int socket_outside(const struct socket *s);

struct netdev;

/** The interface of index `ifindex` that the socket `s`, of AF_INET6,
 * AF_INET or AF_PACKET, may name, or NULL for none: one of the socket's
 * network namespace, index 1 being that namespace's `lo`, so that a socket
 * neither joins a group nor sends by an interface of another namespace. 0 and
 * negative indexes name nothing. The caller is in a bracket. */
struct netdev *socket_iface6(const struct socket *s, int ifindex);

/** Whether the socket `s` reaches the address `a`: any, for a socket of the
 * first network namespace; else any address its namespace's own interfaces
 * and routes carry or refuse, but for 127/8 only while its namespace's `lo`
 * has its IPv4 address and ::1 only while it has ::1, each, with `up`, while
 * `lo` is up, as a send needs and a bind does not. */
int socket_ns_reaches(const struct socket *s, net_addr_t a, int up);

/* One datagram or raw socket, copied out for /proc/net/udp, raw and their
 * IPv6 files and for inet_diag. An AF_INET6 socket's addresses may be IPv4,
 * which it shows mapped. A raw socket's `local_port` is its protocol, 0 for the
 * descriptor that only takes configuration ioctls. */
struct socket_row {
    net_addr_t local_ip;
    uint16_t local_port;
    net_addr_t remote_ip;
    uint16_t remote_port;
    int connected;
    uint32_t rxq; /* bytes queued to read */
    uint32_t uid;
    uint32_t inode;
};

/**
 * Copy the sockets of `family`, AF_INET or AF_INET6, and `type`, SOCK_DGRAM
 * or SOCK_RAW, in the network namespace the caller acts in (`net_ns_here`)
 * into an array from the heap at `*rows`, and return the row count. With no
 * socket of the kind, `*rows` is NULL and the count 0; otherwise the caller
 * frees the array, even with no rows. Returns -1 when the array cannot be
 * allocated.
 */
int socket_snapshot(int family, int type, struct socket_row **rows);

/** How many live sockets there are of `type` in AF_INET, or of every type
 * and family with `type` 0, in every network namespace. */
int socket_count(int type);

/** A new inode number for a socket of this list or a local one
 * (ipc/unix.c): rising, nonzero, and not one a live socket of either kind
 * has. The caller holds no spinlock. */
uint32_t socket_inode_next(void);

/** Add a reference, for a descriptor that comes to share the socket. NULL
 * is ignored. The caller holds the descriptor it shares it with, or the lock of
 * a table that has that one open, so that the count is not 0. */
void socket_ref(struct socket *sock);

/** Keep the record of `sock` until `socket_put`, through its close if that
 * comes first: what the close leaves in it is its lock, its addresses and its
 * options. The caller has a reference, or a lock that keeps the socket in a
 * table. */
void socket_hold(struct socket *sock);

/** Let go of the record of `sock`, which the last hold frees. Any context. */
void socket_put(struct socket *sock);

/**
 * The hop limit of a datagram from the AF_INET6 socket `sock` to `dst`,
 * leaving in the scope `ifindex`: IPV6_MULTICAST_HOPS for a group, else
 * IPV6_UNICAST_HOPS, or with that at -1 the hop limit routers advertised
 * for the interface the route takes (`nd6_hop_limit`), 64 without one. The
 * caller is in a bracket.
 */
uint8_t socket_hops6(const struct socket *sock, const uint8_t *dst, int ifindex);

/** Give back every multicast membership `sock` holds (IPV6_JOIN_GROUP),
 * one join of its interface each, as the socket's end does. The caller
 * holds `net_lock`, or with no membership to give back is in any bracket. */
void socket_leave_groups6(struct socket *sock);

/**
 * Drop a reference, and at the last tear the socket down: give back its
 * multicast memberships, free a netlink
 * socket's state, remove a packet, raw or UDP socket's binding, or close a
 * stream's connection (`tcp_close`, after which the block finishes the close
 * on its own); release a listener's connections not yet accepted; and take
 * the socket off the list and free it. NULL is ignored. The caller may sleep
 * and does not have the socket.
 */
void socket_unref(struct socket *sock);

/** `socket_unref` for a stream the caller has, by `socket_lock` or
 * `socket_lock_spin`, and whose record it holds past this (`socket_hold`, or
 * a block of the socket's), so that it can let the lock go. The stream is a
 * connection no descriptor has, so it listens to nothing and is in no group.
 * Any context, inside a bracket of either kind. */
void socket_unref_locked(struct socket *sock);

/**
 * Queue the UDP payload of `len` bytes at `data`, from `src_ip`:`src_port`,
 * whole, on `sock` and wake its readers. A datagram that finds the queue's
 * budget spent (`sock_dgq`), or that comes from other than the peer of a
 * connected socket, is dropped, the first counted in the socket's `drops`.
 * Called with interrupts off, from `udp_rx`.
 */
void socket_udp_deliver(struct socket *sock, net_addr_t src_ip, uint16_t src_port,
                        const uint8_t *data, uint16_t len);

/** `socket_udp_deliver` with what the network layer saw of the datagram,
 * kept for the ancillary data of a receive; `info` NULL knows nothing. */
void socket_udp_deliver_info(struct socket *sock, net_addr_t src_ip, uint16_t src_port,
                             const uint8_t *data, uint16_t len, const struct net_rxinfo *info);

/*
 * A receive from a UDP, raw, packet or netlink socket (`readv_dgram`,
 * syscall_fs.c) waits for a datagram, takes it and copies it out. The caller
 * has the socket (`socket_lock`) from the wait to the end of the copy, so the
 * datagram taken is the one the wait found, and what `rx_last` and
 * `packet_last_addr` then report is of that datagram. A netlink socket's
 * answers are taken by netlink.h's calls, in the same hold.
 */

/** Wait for a datagram, as long as SO_RCVTIMEO allows, letting the socket go
 * for the sleep. Returns 0, SOCK_RECV_SHUT when the socket was shut for
 * receiving and none is queued, or a negative errno: -EAGAIN when the time ran
 * out, -EINTR on a signal, or the socket's pending error, which this takes. */
int socket_dgram_wait(struct socket *sock);

/** Take the socket's pending error: its negative errno, or 0 for none. */
int socket_dgram_error(struct socket *sock);

/** For a receive that does not wait: the pending error, which this takes,
 * else -EAGAIN when no datagram waits, else 0. */
int socket_dgram_nowait(struct socket *sock);

/**
 * Take the oldest datagram of a UDP, raw or packet socket off its queue, for
 * the caller to free with `kfree`, or with `peek` leave it at the head, where
 * it stays while the caller has the socket, since an arrival only appends.
 * What the network layer saw of it is kept in `rx_last`, and a packet socket
 * keeps its link address (`packet_last_addr`). Returns NULL when none waits.
 */
struct sock_dgram *socket_dgram_take(struct socket *sock, int peek);

/*
 * The stream side. The TCP layer calls `socket_tcp_accept`,
 * `socket_tcp_connected`, `socket_tcp_writable`, `socket_tcp_deliver`,
 * `socket_tcp_hold`, `socket_tcp_release`, `socket_tcp_fin`,
 * `socket_tcp_error` and `socket_tcp_closed` from its
 * receive path and its timers, with interrupts off; the send and the receives
 * are for system calls. The caller of each has the socket but where it says
 * otherwise. Each ignores a NULL socket, and a send returns -1 for one.
 */

/** Whether the accept queue of `listen_sock` holds more than its backlog, so
 * one connection more than that, as Linux's sk_acceptq_is_full has it. A look
 * with no lock, good for the moment. */
int socket_accept_full(const struct socket *listen_sock);

/** Have the stream `sock`, whose block is in LISTEN, take connections, with
 * the queue full once more than `backlog` wait. A listener's queue only gets
 * the new bound, and keeps what is past it. */
void socket_listen(struct socket *sock, int backlog);

/** Stop the listener `sock`: it takes no more connections, its block goes
 * with the handshakes it began (`tcp_close`), and each connection not yet
 * accepted is reset and its socket released. */
void socket_unlisten(struct socket *sock);

/** Queue the established connection `conn_sock`, which the caller has and holds
 * past this, on the listener `listen_sock`, whose record the caller holds, and
 * wake its waiters. The connection is reset when the listener has stopped since
 * the SYN. */
void socket_tcp_accept(struct socket *listen_sock, struct socket *conn_sock);

/** Take the oldest connection off the accept queue of `listen_sock`, with the
 * reference it was queued with; NULL when none waits or the socket no longer
 * listens. The caller need not have the listener. */
struct socket *socket_tcp_dequeue(struct socket *listen_sock);
/** Publish `sock` and wake every waiter of it when its connection is
 * established. The owner of an O_ASYNC hears of room, as on Linux. */
void socket_tcp_connected(struct socket *sock);
/** Wake a writer or a poller for output when an ACK frees send-ring room. */
void socket_tcp_writable(struct socket *sock);
/**
 * Queue the `len` bytes at `buf` on the stream, waiting for room in the send
 * ring as long as none is free, and for a connection still in its handshake to
 * be established, each until `deadline` (`socket_deadline`), and return the
 * count queued, never 0 for a nonzero `len`. Returns SOCK_EAGAIN instead of
 * waiting for SOCK_TIMEO_NOW or when the time ran out, -EINTR on a signal, the
 * error recorded for a connection that has one, or for a socket a shutdown in
 * SYN_SENT left with none, and -EPIPE for one past its handshake and no longer
 * in a sending state or shut for sending. `buf` is a user buffer, from which
 * what can be read is sent, or -EFAULT returned when its first byte cannot, as
 * Linux's tcp_sendmsg does. `urgent` is `tcp_send`'s, a TCP_SEND_ value
 * (tcp.h). The caller has the socket, which is let go for the waits.
 */
int socket_tcp_send(struct socket *sock, const uint8_t __user *buf, int len, int urgent,
                    uint64_t deadline);
/**
 * Whether a send on the stream `sock` that has queued some of its bytes goes on
 * with the rest (`socket_tcp_send`): with the send ring full it waits for room
 * until `deadline`. 0 when the send ends with the count it has: there is no
 * room and no wait (SOCK_TIMEO_NOW), the time ran out, a signal is pending, or
 * the connection no longer sends, whose error is left for the next call. The
 * caller has the socket, which is let go for the wait, so that another send may
 * queue its bytes between the two parts.
 */
int socket_tcp_goes_on(struct socket *sock, uint64_t deadline);
/** Copy in-order stream bytes into the receive ring and wake a reader;
 * returns the count taken, less than `len` when the ring was nearly full, so
 * that the caller advances `rcv_nxt` by only what fit and the peer sends the
 * rest again. */
uint16_t socket_tcp_deliver(struct socket *sock, const uint8_t *data, uint16_t len);
/** Keep stream bytes that arrived past a hole, `offset` bytes past the
 * receive ring's tail, unreadable until `socket_tcp_release`; returns how
 * many fit in the ring's free space. */
uint16_t socket_tcp_hold(struct socket *sock, uint32_t offset, const uint8_t *data, uint16_t len);
/** Make `n` bytes kept past the receive ring's tail readable, once the hole
 * before them is filled, and wake a reader. */
void socket_tcp_release(struct socket *sock, uint32_t n);
/** What a receive of the stream `sock` answers with no byte queued: 0 at the
 * end of input, the peer's FIN or a socket shut for receiving; the error
 * recorded for the connection, which this takes, or -ECONNRESET for a closed
 * one with none; -ENOTCONN for a listener or a stream that never connected; or
 * SOCK_EAGAIN, for which a receive waits. */
int socket_tcp_empty(struct socket *sock);
/** Wait, for a receive that found nothing (`socket_tcp_empty`), until bytes
 * are queued, the input or the connection ends, or `deadline`, which the call
 * took once at its start (`socket_deadline`), with the socket let go for the
 * sleep. Returns 0, SOCK_EAGAIN when the time ran out, or -EINTR. */
int socket_tcp_wait(struct socket *sock, uint64_t deadline);
/** Copy the `len` queued bytes of `sock` that lie `off` bytes past the next
 * unread one to the user buffer `buf`, leaving them queued: 0, or -EFAULT when
 * `buf` cannot be written whole. The caller has seen that they are queued
 * (`socket_tcp_buffer`) since it took the socket. */
int socket_tcp_copy(const struct socket *sock, uint32_t off, uint8_t __user *buf, uint32_t len);
/** Take the `n` bytes just copied, or the urgent byte passed over, off the
 * receive queue of `sock`, and forget the mark once it is behind. The caller
 * then tells the peer of the room (`tcp_window_update`) before it waits or
 * returns. */
void socket_tcp_take(struct socket *sock, uint32_t n);
/** Publish `sock`, whose peer's urgent byte has come, and wake its readers and
 * whoever polls it for POLLPRI. */
void socket_tcp_urgent(struct socket *sock);
/**
 * Read the peer's urgent byte into `*byte`, for a receive with MSG_OOB, which
 * never waits; with `peek` it may be read again. Its place among the queued
 * bytes stays (`tcp_mark_from`). Returns 1; -EINVAL when there is none, it was
 * read already or SO_OOBINLINE leaves it to the other reads; SOCK_EAGAIN when
 * its pointer came before it; 0 then at the end of input; or -ENOTCONN for a
 * listener, and for a connection that has ended with no FIN from the peer.
 */
int socket_tcp_oob(struct socket *sock, int peek, uint8_t *byte);
/** The bytes from `off` past the next unread one of `sock` to the end of the
 * receive buffer they lie in, the most a stream receive takes from there
 * as one copy, as Linux's tcp_recvmsg_locked copies one sk_buff at a time;
 * 0 when no byte lies past `off`. Never waits. */
uint32_t socket_tcp_buffer(struct socket *sock, uint32_t off);
/**
 * Wait, for a stream receive that has taken bytes and wants more
 * (MSG_WAITALL), until more than `have` bytes are queued: 1 when they are;
 * 0 when the input ended, the connection closed or has an error, or the
 * socket has no connection, which the receive leaves for the next call;
 * SOCK_EAGAIN when the receive's `deadline`, the one its first wait had,
 * passed; -EINTR or the wait's error on a signal.
 */
int socket_tcp_wait_more(struct socket *sock, uint32_t have, uint64_t deadline);
/** Publish `sock` and wake every waiter of it on the peer's FIN. The owner of
 * an O_ASYNC hears of input, and first of a hangup when this side is shut for
 * sending too. */
void socket_tcp_fin(struct socket *sock);
/** Publish `sock` and wake every waiter of it when its connection ends with an
 * error, or it is disconnected. The owner of an O_ASYNC hears of an error, as
 * from Linux's sk_error_report. */
void socket_tcp_error(struct socket *sock);
/** Publish `sock` and wake every waiter of it when its connection has ended
 * after the FINs of both sides. The owner of an O_ASYNC hears nothing, as from
 * the sk_state_change of Linux's tcp_done: the peer's FIN told it. */
void socket_tcp_closed(struct socket *sock);

/**
 * Store in the `ready` of the stream `sock` what its state now answers a
 * poll and an empty receive; any other socket, or NULL, is left alone.
 * Whoever changes what the answer is made of (the connection's state, error,
 * end of input, receive counts or send room, the halves shut, the accept
 * queue, `listening`, or whether the socket has a block) publishes before
 * it lets the socket go and before it wakes a waiter; the lock checker's kernel
 * judges `ready` at each release of the lock and panics when a change was not
 * published. The caller has the socket.
 */
void socket_publish(struct socket *sock);

/**
 * The events among `events` that `sock` is ready for now, with POLLERR and
 * POLLHUP whether asked for or not, and POLLNVAL for a NULL socket. Sets
 * `*wq` to the socket's wait queue when `wq` is not NULL, for the poller to
 * sleep on. A stream is answered from its `ready` and needs no lock, as Linux's
 * tcp_poll takes none, nor does a socket of another type, whose queue is asked
 * as it stands.
 */
short socket_poll(struct socket *sock, short events, struct wait_queue **wq);

#endif /* _SOCKET_H_ */
