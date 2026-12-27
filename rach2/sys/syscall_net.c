/*
 * The socket calls of the system call layer: socketcall, the direct socket
 * calls and the operations they share, over the socket layer. Each
 * architecture's `arch_syscall_init` registers them; what this file shares
 * with the rest of the layer is in syscall_internal.h.
 */
#include "../kernel.h"
#include "mm/kheap.h"
#include "klog.h"
#include "syscall.h"
#include "power.h"
#include "serial.h"
#include "panic.h"
#include "kio.h"
#include "kbd.h"
#include "input.h"
#include "mouse.h"
#include "proc/process.h"
#include "proc/refusal.h"
#include "proc/ns.h"
#include "proc/cgroup/cgroup.h"
#include "proc/device-bpf/devbpf.h"
#include "proc/sched.h"
#include "proc/elf.h"
#include "proc/uimage.h"
#include "lib/krandom.h"
#include "lib/kerrno.h"
#include "lib/ksignal.h"
#include "fs/fd.h"
#include "fs/file.h"
#include "fs/fasync.h"
#include "fs/fowner.h"
#include "ipc/pipe.h"
#include "io/poll.h"
#include "tty/tty.h"
#include "tty/pty.h"
#include "rtc.h"
#include "block/loop.h"
#include "fs/krffs.h"
#include "fs/devfs.h"
#include "fs/synthfs.h"
#include "fs/vfs.h"
#include "block/usbdisk.h"
#include "fs/procfs.h"
#include "mm/paging.h"
#include "mm/pressure.h"
#include "mm/pagecache.h"
#include "mm/heap.h"
#include "mm/usercopy.h"
#include "mm/vm.h"
#include "lib/kuser.h"
#include "lib/kstring.h"
#include "display/fb.h"
#include "speaker.h"
#include "audio/audio.h"
#include "network/socket/socket.h"
#include "network/socket/netlink.h"
#include "network/socket/packet.h"
#include "network/socket/raw.h"
#include "network/socket/sockfilter.h"
#include "network/ethernet/ethernet.h"
#include "network/netif.h"
#include "network/driver/netdev.h"
#include "network/udp/udp.h"
#include "network/tcp/tcp.h"
#include "network/ip/ip.h"
#include "network/ip/icmp.h"
#include "network/ip6/ip6.h"
#include "network/ip6/icmp6.h"
#include "network/core/byteorder.h"
#include "network/net.h"
#include "network/netconf.h" /* netconf_is_broadcast */
#include "cmdline.h"         /* kcmdline_has, for the ENOSYS trace flag */
#include "ipc/unix.h"
#include "syscall_internal.h"

/* Read and write the little-endian words of a caller's own structures (a
 * sockaddr_nl's port id and groups, a sockaddr_ll's interface index), which
 * are in host order rather than wire order. */
#define SC_LE32(p)                                                            \
    (((uint32_t)((uint8_t *)(p))[0]) | ((uint32_t)((uint8_t *)(p))[1] << 8) | \
     ((uint32_t)((uint8_t *)(p))[2] << 16) | ((uint32_t)((uint8_t *)(p))[3] << 24))

#define SC_WLE32(p, v)                              \
    do {                                            \
        ((uint8_t *)(p))[0] = (uint8_t)(v);         \
        ((uint8_t *)(p))[1] = (uint8_t)((v) >> 8);  \
        ((uint8_t *)(p))[2] = (uint8_t)((v) >> 16); \
        ((uint8_t *)(p))[3] = (uint8_t)((v) >> 24); \
    } while (0)

/* Read and write big-endian sockaddr fields (sin_port, sin_addr). */
#define SC_BE16(p) ((uint16_t)(((uint8_t *)(p))[0] << 8 | ((uint8_t *)(p))[1]))

#define SC_BE32(p)                                                                   \
    (((uint32_t)((uint8_t *)(p))[0] << 24) | ((uint32_t)((uint8_t *)(p))[1] << 16) | \
     ((uint32_t)((uint8_t *)(p))[2] << 8) | ((uint32_t)((uint8_t *)(p))[3]))

#define SC_WBE16(p, v)                             \
    do {                                           \
        ((uint8_t *)(p))[0] = (uint8_t)((v) >> 8); \
        ((uint8_t *)(p))[1] = (uint8_t)(v);        \
    } while (0)

#define SC_WBE32(p, v)                              \
    do {                                            \
        ((uint8_t *)(p))[0] = (uint8_t)((v) >> 24); \
        ((uint8_t *)(p))[1] = (uint8_t)((v) >> 16); \
        ((uint8_t *)(p))[2] = (uint8_t)((v) >> 8);  \
        ((uint8_t *)(p))[3] = (uint8_t)(v);         \
    } while (0)

/* socketcall sub-function numbers (Linux standard). */
#define SC_SOCKET 1

#define SC_BIND 2

#define SC_CONNECT 3

#define SC_LISTEN 4

#define SC_ACCEPT 5

#define SC_GETSOCKNAME 6

#define SC_GETPEERNAME 7

#define SC_SEND 9

#define SC_RECV 10

#define SC_SENDTO 11

#define SC_RECVFROM 12

#define SC_SHUTDOWN 13

#define SC_SETSOCKOPT 14

#define SC_GETSOCKOPT 15

#define SC_SOCKETPAIR 8

#define SC_SENDMSG 16

#define SC_RECVMSG 17

#define SC_ACCEPT4 18

#define SC_RECVMMSG 19

#define SC_SENDMMSG 20

/* A struct mmsghdr: a struct msghdr, then the count the call stores for
 * it. */
struct kernel_mmsghdr {
    struct kernel_msghdr msg_hdr;
    unsigned int msg_len;
};

#define MMSG_LEN_OFF offsetof(struct kernel_mmsghdr, msg_len)

/* Policy: the messages one sendmmsg or recvmmsg takes, Linux's UIO_MAXIOV. */
#define MMSG_MAX 1024u

/* recvmmsg: wait for the first message only. */
#define MSG_WAITFORONE 0x10000u

/* The flag Linux's i386 message calls add, which a native call may not
 * pass. */
#define MSG_CMSG_COMPAT 0x80000000u

/* recvmsg: close-on-exec for descriptors a control message passes, which
 * Linux echoes in msg_flags. */
#define MSG_CMSG_CLOEXEC 0x40000000u

/* The creation flags socket(2) takes above the type's low four bits and
 * accept4(2) takes in its flags: the values of O_CLOEXEC and O_NONBLOCK,
 * as Linux defines them. */
#define SOCK_TYPE_MASK 0xf

#define SOCK_CLOEXEC 02000000

#define SOCK_NONBLOCK 04000

/* Rach2's ICMP echo sub-call of socketcall, numbered clear of Linux's
 * sub-calls; tests/pingcall.h has the same values for the probes that make
 * it. SC_PING takes the destination. */
#define SC_PING      0x1000
/* The same with the data size and hop limit. */
#define SC_PING_DATA 0x1001
/* An IPv6 echo: the address of the 16-byte destination, its scope, the data
 * size and the hop limit. */
#define SC_PING6     0x1002

/**
 * Answer a send of `len` bytes that IP or UDP answered with `r`: `len`, or
 * `r` when it is an error other than the -ENOBUFS of a full queue.
 *
 * -ENOBUFS says that a full driver queue lost the datagram, or that no memory
 * was free to hold it, for which the call waits and sends it again, and fails
 * with it in the end (`call_refused_end`), as a send does on Linux, which takes
 * the memory before it hands the datagram on.
 * A datagram may be lost on the way in any case, and the sender's own timer
 * covers it. Linux, whose device queue stands in front of its driver, tells
 * a raw or UDP socket nothing of it without IP_RECVERR, and BusyBox ping
 * exits at the first error from sendto.
 */
static int32_t dgram_sent(int r, int32_t len)
{
    r = call_refused_end(r);
    return r < 0 && r != -ENOBUFS ? r : len;
}

/** Whether `dst` is a broadcast address in the network namespace of `sock`
 * (`netconf_is_broadcast`), whose interfaces the datagram leaves by. */
static int dgram_to_broadcast(const struct socket *sock, uint32_t dst)
{
    uint32_t flags = net_enter();
    const struct netns *was = ip_ns;
    int yes;

    ip_ns = sock->ns;
    yes = netconf_is_broadcast(dst);
    ip_ns = was;
    net_unlock(flags);
    return yes;
}

/**
 * Send the UDP datagram at `dgram`, its header's UDP_HDR_SIZE bytes and `len`
 * bytes of payload (`udp_tx`), from `sock` to `dst_ip` and `dst_port` with
 * sendmsg's control messages `opt`, NULL for none, checking the destination
 * first, and binding the socket to an ephemeral port when it has none. Returns
 * `len`, or the socket's pending error, -EACCES for a broadcast address without
 * `SO_BROADCAST`, -EMSGSIZE past 65,507 IPv4 or 65,527 IPv6 bytes
 * (`UDP_PAYLOAD_MAX`), -EAGAIN when no ephemeral port is free, -EPIPE when
 * shutdown(2) shut the sending half, or the error of `udp_tx` that
 * `dgram_sent` reports.
 *
 * The EPIPE comes after the other checks and the bind, and posts no
 * SIGPIPE, as Linux's: udp_sendmsg and udpv6_sendmsg build the datagram
 * with a UDP header (net/ipv4/udp.c:1332-1334, net/ipv6/udp.c:1632-1633 in
 * 6.12.115), so __ip_append_data and __ip6_append_data allocate it with
 * sock_alloc_send_skb (net/ipv4/ip_output.c:1135-1137,
 * net/ipv6/ip6_output.c:1664-1666), which fails with -EPIPE at
 * SEND_SHUTDOWN after a pending error (net/core/sock.c:2929-2935).
 *
 * A datagram to a broadcast address reaches every machine on the wire, so a
 * program must set `SO_BROADCAST` on the socket before it can send one: a
 * program that broadcasts by accident wakes the whole network. A datagram
 * past one frame leaves in fragments. The hop limit is the socket's, which
 * IP_TTL sets and traceroute counts up, or over IPv6 IPV6_UNICAST_HOPS.
 */
static int32_t dgram_send(struct socket *sock, net_addr_t dst_ip, uint16_t dst_port, uint8_t *dgram,
                          uint16_t len, const struct net_txopt *opt)
{
    int r = socket_dgram_error(sock);

    if (r < 0) {
        return r;
    }
    if (dst_ip.family != AF_INET6 && !sock->broadcast && dgram_to_broadcast(sock, dst_ip.v4)) {
        return -EACCES;
    }
    if (len > (dst_ip.family == AF_INET6 ? UDP6_PAYLOAD_MAX : UDP_PAYLOAD_MAX)) {
        return -EMSGSIZE;
    }
    if (sock->local_port == 0 && udp_bind_ephemeral(sock) == 0) {
        return call_refused_as(-EAGAIN);
    }
    if (sock->shutdown & SOCK_SEND_SHUTDOWN) {
        return -EPIPE;
    }
    return dgram_sent(udp_tx(sock, dst_ip, dst_port, dgram, len, opt), (int32_t)len);
}

/**
 * Ready the ICMP message of `len` bytes at `msg` for a send on the raw
 * socket `sock`: on an ICMP datagram socket, check that it is an echo
 * request of type `request` and write the socket's identifier in
 * (`raw_echo_stamp`). Returns 1 for an echo request so stamped, whose
 * checksum the caller writes, 0 on a raw socket, which sends what it was
 * given, -EINVAL for a message an ICMP datagram socket does not send, or
 * -EPIPE when shutdown(2) shut its sending half, with no SIGPIPE.
 *
 * Linux's ping_v4_sendmsg and ping_v6_sendmsg append the message with an
 * ICMP header (net/ipv4/ping.c:834-836, net/ipv6/ping.c:177-178 in
 * 6.12.115), so it meets sock_alloc_send_skb's SEND_SHUTDOWN check, as
 * `dgram_send` says. A raw socket still sends after SHUT_WR: raw_sendmsg
 * and rawv6_sendmsg pass no transport header (net/ipv4/raw.c:651-653,
 * net/ipv6/raw.c:913-914), and __ip_append_data and __ip6_append_data then
 * allocate with alloc_skb, which reads no shutdown.
 */
static int raw_echo_send(struct socket *sock, uint8_t *msg, int len, uint8_t request)
{
    int echo = raw_echo_stamp(sock, msg, len, request);

    if (echo < 0) {
        return -EINVAL;
    }
    if (echo && (sock->shutdown & SOCK_SEND_SHUTDOWN)) {
        return -EPIPE;
    }
    return echo;
}

/** Count the ICMP message of `len` bytes at `msg` that a raw socket sent,
 * when IP took it (`r` is 0), as Linux counts one. */
static void raw_count_sent(const struct socket *sock, int r, const uint8_t *msg, int len)
{
    if (r == 0 && sock->protocol == IP_PROTO_ICMP && len > 0) {
        icmp_count_out(msg[0]);
    }
}

/* recv flags honored beside MSG_PEEK and MSG_DONTWAIT (syscall_internal.h):
 * MSG_TRUNC has a receive on a datagram socket answer the datagram's whole
 * length, MSG_WAITALL has a stream receive wait until its buffers are full
 * (`stream_readv`), and MSG_OOB has one read the peer's urgent byte alone
 * (`stream_recv_oob`). A send on a stream with MSG_OOB makes the last byte of
 * its message urgent (`stream_writev`). */
#define MSG_OOB     0x1
#define MSG_TRUNC   0x20
#define MSG_WAITALL 0x100

#define IPPROTO_RAW 255

/** The answer of a socket call on a descriptor that is no socket: EBADF for
 * one that is not open or was opened with O_PATH, as Linux gives it, and
 * ENOTSOCK for another kind of file. gnulib's tests of accept, bind, connect,
 * listen and setsockopt expect the first of each. */
static int32_t not_a_socket(const fd_entry_t *entry)
{
    return entry && !(entry->flags & FD_FLAG_PATH) ? -ENOTSOCK : -EBADF;
}

#define IPPROTO_ICMP 1

#define IPPROTO_UDP 17

#define IPPROTO_ICMPV6 58

/* setsockopt(2)/getsockopt(2) at the IP level: the hop limit a socket's
 * datagrams leave with, the option that would hand the caller the header,
 * which this stack does not implement, and the IP options of a socket's
 * packets, of which it keeps none. */
#define SOL_IPV6    41
#define IPV6_V6ONLY 26

/* The IPv6 options of RFC 3493 and RFC 3542, by Linux's numbers, which an
 * AF_INET6 socket keeps (socket.h), and the control message types a
 * receive answers with and a send takes: IPV6_PKTINFO, IPV6_HOPLIMIT and
 * IPV6_TCLASS. */
#define IPV6_CHECKSUM       7
#define IPV6_UNICAST_HOPS   16
#define IPV6_MULTICAST_IF   17
#define IPV6_MULTICAST_HOPS 18
#define IPV6_MULTICAST_LOOP 19
#define IPV6_JOIN_GROUP     20
#define IPV6_LEAVE_GROUP    21
#define IPV6_RECVERR        25
#define IPV6_RECVPKTINFO    49
#define IPV6_PKTINFO        50
#define IPV6_RECVHOPLIMIT   51
#define IPV6_HOPLIMIT       52
#define IPV6_RECVTCLASS     66
#define IPV6_TCLASS         67

/* struct ipv6_mreq: the group (16 bytes) and an interface index (4); and
 * struct in6_pktinfo: an address (16) and an interface index (4). */
#define IPV6_MREQ_LEN   20
#define IN6_PKTINFO_LEN 20

/* The filters of raw ICMP sockets, at the ICMPv6 and raw levels. */
#define SOL_ICMPV6   58
#define ICMP6_FILTER 1
#define SOL_RAW      255
#define ICMP_FILTER  1

/* The packet level, and the option that has a receive tell what Linux's
 * struct tpacket_auxdata holds, 20 bytes; TP_STATUS_USER is its status for
 * a frame whose checksums are whole. */
#define SOL_PACKET      263
#define PACKET_AUXDATA  8
#define TPACKET_AUX_LEN 20
#define TP_STATUS_USER  1

/* Netlink's level, whose options `netlink_setsockopt` takes. */
#define SOL_NETLINK              270
#define NETLINK_LIST_MEMBERSHIPS 9 /* getsockopt: the groups joined */

/* msg_flags: the control messages did not all fit the caller's buffer. */
#define MSG_CTRUNC   0x8
#define MSG_ERRQUEUE 0x2000

/* The options of SOL_IP a socket of AF_INET, or one of AF_INET6 for its
 * IPv4 traffic, keeps, by Linux's numbers: IP_TOS and IP_TTL, the type of
 * service and the TTL of its datagrams and segments; IP_PKTINFO, IP_RECVTTL
 * and IP_RECVTOS, with which a receive answers with a control message of
 * SOL_IP and type IP_PKTINFO, IP_TTL or IP_TOS; IP_MTU_DISCOVER, an
 * IP_PMTUDISC_* value (ip.h); IP_OPTIONS, which reads back empty and takes
 * only none; IP_MULTICAST_IF, IP_MULTICAST_TTL and IP_MULTICAST_LOOP, the
 * interface, source, hop limit and loop of its sends to a group; and
 * IP_HDRINCL, which is refused. */
#define SOL_IP            0
#define IP_TOS            1
#define IP_TTL            2
#define IP_HDRINCL        3
#define IP_OPTIONS        4
#define IP_RETOPTS        7
#define IP_PKTINFO        8
#define IP_MTU_DISCOVER   10
#define IP_RECVERR        11
#define IP_RECVTTL        12
#define IP_RECVTOS        13
#define IP_MULTICAST_IF   32
#define IP_MULTICAST_TTL  33
#define IP_MULTICAST_LOOP 34

/* struct ip_mreqn, which IP_MULTICAST_IF reads: the group (4 bytes), an
 * address of the interface (4) and its index (4); struct ip_mreq is its
 * first 8 bytes and struct in_addr the address alone. */
#define IP_MREQN_LEN 12
#define IP_MREQ_LEN  8

/* struct in_pktinfo: the interface's index (4 bytes), the local address a
 * reply goes from (4) and the datagram's destination (4). */
#define IN_PKTINFO_LEN 12

/* The level of UDP's options and control messages, UDP_SEGMENT and UDP_GRO
 * among them, of which none is carried out. */
#define SOL_UDP 17

/* The first 8 bytes of a sockaddr: the sin_family, sin_port and sin_addr
 * that are read. */
#define SOCKADDR_MIN 8

/* The whole of a struct sockaddr_in: family (2), port (2), address (4), and
 * eight bytes of padding. `SOCKADDR_MIN` above is only the part that is read.
 */
#define SOCKADDR_IN_LEN 16

/* struct sockaddr_ll, the address a packet socket binds and sends to, with the
 * offset of each field beside it: family 0 (2 bytes), protocol 2 (2), ifindex
 * 4 (4), hatype 8 (2), pkttype 10 (1), halen 11 (1), addr 12 (8), for 20 in
 * all. A caller declaring fewer bytes gets -EINVAL, and nothing past them is
 * read. */
#define SOCKADDR_LL_LEN 20

#define SOCKADDR_LL_PROTOCOL 2

#define SOCKADDR_LL_IFINDEX 4

#define SOCKADDR_LL_HATYPE 8

#define SOCKADDR_LL_HALEN 11

#define SOCKADDR_LL_ADDR 12

/* struct sockaddr_in6: family 0 (2 bytes), port 2 (2), flow information 4
 * (4), address 8 (16) and scope id 24 (4), for 28 in all. A caller may
 * declare RFC 2133's 24 bytes, without the scope id, as on Linux, and no
 * fewer. The scope id is an interface index in host order. */
#define SOCKADDR_IN6_LEN   28
#define SOCKADDR_IN6_MIN   24
#define SOCKADDR_IN6_ADDR  8
#define SOCKADDR_IN6_SCOPE 24

/**
 * Read the sockaddr_in6 the caller declared `addrlen` bytes of at `sa_ptr`
 * into `addr` and its scope id into `*scope`, 0 when the caller gave none.
 * With `unspec`, a family of 0 is taken for AF_INET6, as Linux's
 * rawv6_sendmsg takes it, which libndp's router solicitation relies on.
 * Returns 0, -EINVAL for fewer than 24 bytes, -EAFNOSUPPORT for another
 * family, or -EFAULT.
 */
static int sockaddr_in6_in(uintptr_t sa_ptr, int addrlen, int unspec, uint8_t *addr, int *scope)
{
    uint16_t family;
    uint8_t sa[SOCKADDR_IN6_LEN];

    if (addrlen < SOCKADDR_IN6_MIN) {
        return -EINVAL;
    }
    k_memset(sa, 0, sizeof(sa));
    if (copy_from_user(sa, (const void __user *)sa_ptr,
                       addrlen < SOCKADDR_IN6_LEN ? (uint32_t)addrlen : SOCKADDR_IN6_LEN) != 0) {
        return -EFAULT;
    }
    family = (uint16_t)((uint16_t)sa[0] | ((uint16_t)sa[1] << 8));
    if (family != AF_INET6 && (family != 0 || !unspec)) {
        return -EAFNOSUPPORT;
    }
    k_memcpy(addr, sa + SOCKADDR_IN6_ADDR, 16);
    *scope = (int)((uint32_t)sa[SOCKADDR_IN6_SCOPE] | ((uint32_t)sa[SOCKADDR_IN6_SCOPE + 1] << 8) |
                   ((uint32_t)sa[SOCKADDR_IN6_SCOPE + 2] << 16) |
                   ((uint32_t)sa[SOCKADDR_IN6_SCOPE + 3] << 24));
    return 0;
}

/** Fill the 28 bytes at `sa` as the sockaddr_in6 of `addr`, with the scope
 * `ifindex` for a link-local address and 0 for another, as a receive
 * reports its sender. */
static void sockaddr_in6_out(uint8_t *sa, const uint8_t *addr, int ifindex)
{
    uint32_t scope = ip6_link_scoped(addr) && ifindex > 0 ? (uint32_t)ifindex : 0u;

    k_memset(sa, 0, SOCKADDR_IN6_LEN);
    sa[0] = (uint8_t)AF_INET6;
    k_memcpy(sa + SOCKADDR_IN6_ADDR, addr, 16);
    sa[SOCKADDR_IN6_SCOPE] = (uint8_t)scope;
    sa[SOCKADDR_IN6_SCOPE + 1] = (uint8_t)(scope >> 8);
    sa[SOCKADDR_IN6_SCOPE + 2] = (uint8_t)(scope >> 16);
    sa[SOCKADDR_IN6_SCOPE + 3] = (uint8_t)(scope >> 24);
}

/** Read an Internet endpoint and normalize mapped addresses. A link-scoped
 * IPv6 address with no scope id takes the socket's bound interface, then
 * `pktif`, a sendmsg's IPV6_PKTINFO interface or 0, and a group with none
 * of them IPV6_MULTICAST_IF's, as on Linux. Returns zero or a negative
 * errno: -EINVAL for a link-scoped address left with no interface, -ENODEV
 * for one the socket may not name (`socket_iface6`); checks the socket's
 * family and V6ONLY. */
static int inet_endpoint_in(const struct socket *sock, uintptr_t ptr, int len, int pktif,
                            net_addr_t *addr, uint16_t *port)
{
    uint8_t sa[SOCKADDR_MIN], ip[16];
    int scope, rc;
    uint16_t family;
    uint32_t flags;
    if (len < SOCKADDR_MIN)
        return -EINVAL;
    if (copy_from_user(sa, (const void __user *)ptr, sizeof(sa)))
        return -EFAULT;
    family = (uint16_t)(sa[0] | (sa[1] << 8));
    if (sock->family == AF_INET6 && family == AF_INET6) {
        rc = sockaddr_in6_in(ptr, len, 0, ip, &scope);
        if (rc)
            return rc;
        *addr = net_addr6(ip, (uint32_t)scope);
    } else if (family == AF_INET &&
               (sock->family == AF_INET || (sock->family == AF_INET6 && !sock->v6only))) {
        *addr = net_addr4(SC_BE32(sa + 4));
    } else
        return -EAFNOSUPPORT;
    if (sock->v6only && addr->family != AF_INET6)
        return -ENETUNREACH;
    if (addr->family == AF_INET6 && ip6_link_scoped(addr->v6)) {
        if (!addr->scope)
            addr->scope = (uint32_t)sock->bound_device;
        if (!addr->scope)
            addr->scope = (uint32_t)pktif; /* IPV6_PKTINFO */
        if (!addr->scope && ip6_is_multicast(addr->v6))
            addr->scope = (uint32_t)sock->mif6; /* IPV6_MULTICAST_IF */
        if (!addr->scope)
            return -EINVAL;
        flags = net_enter();
        rc = socket_iface6(sock, (int)addr->scope) ? 0 : -ENODEV;
        net_unlock(flags);
        if (rc)
            return rc;
    }
    *port = SC_BE16(sa + 2);
    return 0;
}

/** Build an Internet sockaddr in the family the socket exposes. */
static void inet_endpoint_out(uint8_t *sa, uint16_t family, net_addr_t addr, uint16_t port)
{
    if (family == AF_INET6) {
        uint8_t ip[16];
        net_addr_to6(addr, ip);
        sockaddr_in6_out(sa, ip, (int)addr.scope);
    } else {
        k_memset(sa, 0, SOCKADDR_IN_LEN);
        sa[0] = AF_INET;
        SC_WBE32(sa + 4, addr.v4);
    }
    SC_WBE16(sa + 2, port);
}

/**
 * Build the sender of a datagram receive in `sa`, as `inet_endpoint_out`
 * does, or, for a receive that a shutdown ended with no datagram, whose
 * `addr` the receive left with family 0, set the address's length `*len`
 * and the bytes to copy `*give` to 0, as Linux's recvfrom and recvmsg give
 * msg_namelen 0 when udp_recvmsg names no sender.
 */
static void inet_sender_out(uint8_t *sa, uint16_t family, net_addr_t addr, uint16_t port,
                            uint32_t *len, uint32_t *give)
{
    if (addr.family == 0) {
        *len = 0;
        *give = 0;
        return;
    }
    inet_endpoint_out(sa, family, addr, port);
}

/**
 * Write an Internet source/peer sockaddr back to a caller's (addr, addrlen)
 * pair.
 *
 * Respects the caller's declared buffer capacity: read the in/out socklen,
 * copy at most that many of the 16 or 28 sockaddr bytes, and report the true
 * length, the recvfrom(2)/accept(2) truncation semantics. A null
 * address or length pointer writes nothing. Returns 0 or -EFAULT.
 *
 * sin_family is in host byte order, little-endian here, and only sin_port
 * and sin_addr in network order: a big-endian AF_INET would read back as
 * 0x0200, which a reader of the peer's address, such as dropbear's logging
 * of a connection, takes for an unknown family.
 */
static int copy_sockaddr_to_user(uintptr_t sa_ptr, uintptr_t salen_ptr, uint16_t port,
                                 net_addr_t ip, uint16_t family)
{
    uint8_t sa[SOCKADDR_IN6_LEN];
    uint32_t width = family == AF_INET6 ? SOCKADDR_IN6_LEN : SOCKADDR_IN_LEN;
    uint32_t caller_len;
    uint32_t copy_len;

    if (!sa_ptr || !salen_ptr) {
        return 0; /* no address to report */
    }

    if (copy_from_user(&caller_len, (const void __user *)salen_ptr, sizeof(caller_len)) != 0) {
        return -EFAULT;
    }

    inet_endpoint_out(sa, family, ip, port);

    copy_len = (caller_len < width) ? caller_len : (uint32_t)width;
    if (copy_len > 0 && copy_to_user((void __user *)sa_ptr, sa, copy_len) != 0) {
        return -EFAULT;
    }

    caller_len = (uint32_t)width;
    if (copy_to_user((void __user *)salen_ptr, &caller_len, sizeof(caller_len)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/**
 * Give the new descriptor `entry` the creation flags in `flags`: close-on-exec
 * for SOCK_CLOEXEC, and for SOCK_NONBLOCK an open file whose calls do not
 * block, as O_CLOEXEC and O_NONBLOCK give an opened file.
 */
static void sock_fd_flags(fd_entry_t *entry, uint32_t flags)
{
    if (flags & SOCK_CLOEXEC) {
        entry->flags |= FD_FLAG_CLOEXEC;
    }
    if (flags & SOCK_NONBLOCK) {
        entry->ofd->status_flags |= OFD_NONBLOCK;
    }
}

/** Whether `protocol` is 0 or the IP protocol of stream or datagram `type`,
 * TCP's or UDP's, the two an IPv4 or IPv6 socket of those types may name. */
static int ip_protocol_ok(int type, int protocol)
{
    return protocol == 0 || protocol == (type == SOCK_STREAM ? 6 : 17);
}

/**
 * Check the kind of socket socket(2) is asked to make, `domain`, `*type` and
 * `protocol`: AF_INET and AF_INET6 with TCP, UDP or SOCK_RAW of any protocol
 * from 1 to 255, either with SOCK_DGRAM and ICMP or ICMPv6, and AF_PACKET
 * and AF_NETLINK with SOCK_RAW or SOCK_DGRAM. Those last two keep their
 * frames and answers as datagrams: `*type` is set to SOCK_DGRAM for them, and
 * the socket's `made_raw` keeps the one asked for, which SO_TYPE reports. An
 * ICMP datagram socket (raw.h) is made as a raw one: `*type` is set to
 * SOCK_RAW and `*echo` to 1, and any caller may open it. The other raw and
 * packet forms need a privileged caller (-EPERM); a netlink protocol
 * is checked when the socket is made. Returns 0, or -EAFNOSUPPORT for another
 * family, -EPROTONOSUPPORT, -ESOCKTNOSUPPORT or -EINVAL for a type or a
 * protocol the family does not have.
 *
 * The families are IPv4, IPv6, packet and netlink. IPv4's IPPROTO_RAW is the
 * query descriptor: a DHCP client opens it and does nothing with it but use
 * the interface ioctls (BusyBox's `udhcp_read_interface`), so here it is a
 * descriptor that takes ioctls and closes, and fails to send or receive,
 * since this stack sends no IPv4 header a caller wrote. AF_INET6's
 * IPPROTO_RAW is Linux's: it
 * sends datagrams the caller built whole, header included, and receives
 * nothing. A packet socket reads every frame of its
 * protocol the machine receives and sends frames the IP layer never saw,
 * which is why it and the raw sockets need privilege. Its protocol is an
 * EtherType in network byte order, as Linux takes it, ETH_P_ALL for all, or 0
 * for none yet, as `arping` opens one before its bind gives ARP.
 */
static int32_t socket_kind(int domain, int *type, int protocol, int *echo)
{
    int inet = domain == AF_INET || domain == AF_INET6;

    *echo = 0;
    if (!inet && domain != AF_PACKET && domain != AF_NETLINK) {
        return -EAFNOSUPPORT;
    }
    if (*type == SOCK_DGRAM && ((domain == AF_INET && protocol == IPPROTO_ICMP) ||
                                (domain == AF_INET6 && protocol == IPPROTO_ICMPV6))) {
        *type = SOCK_RAW;
        *echo = 1;
        return 0;
    }
    if (*type != SOCK_RAW && *type != SOCK_DGRAM && *type != SOCK_STREAM) {
        return domain == AF_INET ? -EINVAL : -ESOCKTNOSUPPORT;
    }
    if (inet && *type != SOCK_RAW) {
        return ip_protocol_ok(*type, protocol) ? 0 : -EPROTONOSUPPORT;
    }
    if (inet && (protocol <= 0 || protocol > 255)) {
        return protocol == 0 ? -EPROTONOSUPPORT : -EINVAL;
    }
    if (domain != AF_NETLINK &&
        (!current_proc ||
         !ns_capable(current_proc, proc_netns(current_proc)->c.owner, CAP_NET_RAW))) {
        return -EPERM;
    }
    if (!inet) {
        if (*type == SOCK_STREAM) {
            return -ESOCKTNOSUPPORT;
        }
        *type = SOCK_DGRAM;
    }
    return 0;
}

/** socket(2): a socket of a kind `socket_kind` allows. Returns a new socket
 * fd or -errno: `socket_kind`'s, -ENOMEM, or the error of `netlink_open`,
 * `raw_register` or `fd_alloc`. */
static int32_t do_socket(int domain, int type, int protocol)
{
    struct socket *sock;
    fd_entry_t *entry;
    int echo;
    int made = type;
    int32_t rc = socket_kind(domain, &type, protocol, &echo);
    int fd;

    if (rc != 0) {
        return rc;
    }
    sock = socket_alloc(type);
    if (!sock) {
        return -ENOMEM;
    }
    socket_number(sock);
    sock->family = (uint16_t)domain;
    if (domain == AF_INET6) {
        sock->local_ip = sock->remote_ip = net_addr6(ip6_any, 0);
    }
    if (domain != AF_NETLINK && proc_netns(current_proc) != &init_netns) {
        sock->ns = proc_netns(current_proc);
    }
    if (domain == AF_INET || domain == AF_INET6) {
        sock->group = cgroup_member_get(current_proc); /* socket_end puts it */
    }
    if (domain == AF_NETLINK) {
        int opened = netlink_open(sock, protocol);

        if (opened != 0) {
            socket_unref(sock);
            return opened;
        }
    }
    if (domain == AF_NETLINK || domain == AF_PACKET) {
        sock->made_raw = made == SOCK_RAW;
    }
    if (type == SOCK_RAW && (protocol != IPPROTO_RAW || domain == AF_INET6)) {
        int reg;

        sock->protocol = (uint16_t)protocol;
        reg = raw_register(sock, (uint8_t)protocol, echo);
        if (reg != 0) {
            socket_unref(sock);
            return reg;
        }
    }
    if (domain == AF_PACKET) {
        /* The argument is in network order and the socket keeps host order. */
        sock->protocol =
            (uint16_t)(((uint32_t)protocol & 0xffu) << 8 | (((uint32_t)protocol >> 8) & 0xffu));
    }
    sock->uid = current_fsuid(); /* as Linux owns a socket's inode */

    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        socket_unref(sock);
        return fd;
    }

    entry = fd_slot(current_proc->fds, fd);
    entry->type = FD_TYPE_SOCKET;
    entry->sock = sock;
    entry->ofd->offset = 0;
    entry->flags = FD_FLAG_READ | FD_FLAG_WRITE;
    return fd;
}

/**
 * The socket operation of socketcall: `do_socket` with the creation flags
 * Linux takes in the type. SOCK_CLOEXEC and SOCK_NONBLOCK above the type's
 * low four bits are given to the new descriptor, and any other bit there is
 * EINVAL before the family is looked at, as in Linux.
 */
static int32_t socket_with_flags(int domain, int type, int protocol)
{
    uint32_t flags = (uint32_t)type & ~(uint32_t)SOCK_TYPE_MASK;
    int32_t fd;

    if (flags & ~(uint32_t)(SOCK_CLOEXEC | SOCK_NONBLOCK)) {
        return -EINVAL;
    }
    fd = do_socket(domain, type & SOCK_TYPE_MASK, protocol);
    if (fd >= 0) {
        sock_fd_flags(fd_slot(current_proc->fds, fd), flags);
        fd_install(current_proc->fds, fd);
    }
    return fd;
}

/** Bind the netlink socket `sock` to the port id and the groups of the
 * sockaddr_nl of `addrlen` bytes at user address `sa_ptr`. Returns
 * `netlink_bind`'s result, -EINVAL for a short address or another family, or
 * -EFAULT. */
static int32_t netlink_bind_user(struct socket *sock, uintptr_t sa_ptr, int addrlen)
{
    uint8_t nl[SOCKADDR_NL_LEN];

    if (addrlen < SOCKADDR_NL_LEN) {
        return -EINVAL;
    }
    if (copy_from_user(nl, (const void __user *)sa_ptr, SOCKADDR_NL_LEN) != 0) {
        return -EFAULT;
    }
    if ((nl[0] | (nl[1] << 8)) != AF_NETLINK) {
        return -EINVAL;
    }
    return netlink_bind(sock, SC_LE32(nl + 4), SC_LE32(nl + 8));
}

/** `socket_ns_reaches` inside the bracket it needs, since a
 * namespace ends and its interfaces change in one. A socket of the first
 * namespace stays one and reaches any address. */
static int sock_reaches(const struct socket *sock, net_addr_t a, int up)
{
    uint32_t flags;
    int reaches;

    if (!socket_outside(sock)) {
        return 1;
    }
    flags = net_enter();
    reaches = socket_ns_reaches(sock, a, up);
    net_unlock(flags);
    return reaches;
}

/** Whether `sock` may bind the address `ip`: any, or one its namespace has
 * (`net_addr_local_in`), a broadcast address among them for a datagram
 * socket alone. */
static int sock_may_bind(const struct socket *sock, net_addr_t ip)
{
    uint32_t flags;
    int local;

    if (net_addr_any(ip)) {
        return 1;
    }
    flags = net_enter();
    local = net_addr_local_in(sock->ns, ip, sock->type == SOCK_DGRAM);
    net_unlock(flags);
    return local;
}

/**
 * Bind the TCP or UDP socket `sock` to the address `ip` and port `port`, as
 * `do_bind` describes: the address checked first, then the port's owner, a
 * datagram socket's registration and a stream's listener. Returns 0,
 * -EADDRNOTAVAIL, -EACCES, -EINVAL for a stream that has a port already, as
 * Linux's inet_bind refuses it, -EADDRINUSE, or -ENOMEM when there is no
 * memory to register a datagram socket's port. A stream's port is counted
 * in TCP's table of ports in use (`tcp_bind`) until its last close.
 *
 * A port below 1024 is a service's, and a service is root's; otherwise any
 * user could take the port a DHCP client or an SSH server answers on and be
 * the one machines on the wire talk to. A datagram send before bind binds an
 * ephemeral source port, whose registration is dropped before the port asked
 * for is taken, or its slot in the port table would stay taken for the
 * socket's life. Port 0 means any port: a datagram socket takes a free
 * ephemeral one, as a send before bind does, and a stream is given one at the
 * bind, as on Linux, so that `getsockname` reports it before `listen`. The
 * check for a stream's listener is advisory, and is where a server learns of
 * the conflict: the rule belongs to `tcp_listen`, since `bind` and `listen`
 * are separate calls and a check made only here is bypassed by binding both
 * sockets first.
 */
static int32_t bind_inet(struct socket *sock, net_addr_t ip, uint16_t port)
{
    int rc;

    if (!sock_may_bind(sock, ip)) {
        return -EADDRNOTAVAIL;
    }

    if (port != 0 && port < NET_PORT_UNPRIVILEGED &&
        (!current_proc || !proc_capable(current_proc, CAP_NET_BIND_SERVICE))) {
        return -EACCES;
    }

    if (sock->type == SOCK_DGRAM) {
        if (sock->local_port != 0) {
            udp_unbind(sock);
            sock->local_port = 0;
        }
        sock->local_ip = ip;
        if (port == 0) {
            if (udp_bind_ephemeral(sock) == 0) {
                sock->local_ip = sock->family == AF_INET6 ? net_addr6(ip6_any, 0) : net_addr4(0);
                return call_refused_as(-EADDRINUSE);
            }
            return 0;
        }
        rc = udp_bind(port, sock);
        if (rc < 0) {
            sock->local_ip = sock->family == AF_INET6 ? net_addr6(ip6_any, 0) : net_addr4(0);
            return rc == -ENOMEM ? -ENOMEM : -EADDRINUSE;
        }
    }
    if (sock->type == SOCK_STREAM) {
        socket_lock(sock);
        rc = sock->local_port != 0 ? -EINVAL : tcp_bind(sock, ip, port);
        socket_unlock(sock);
        return rc;
    }
    sock->local_ip = ip;
    sock->local_port = port;
    return 0;
}

/**
 * bind(2): record the local address and port from the sockaddr; a datagram
 * socket also registers them with UDP (-EADDRINUSE if taken), and a netlink
 * socket takes a port id (`netlink_bind_user`). The address must be any (0),
 * one of 127/8, an interface's, or for a datagram socket a broadcast address;
 * any other is -EADDRNOTAVAIL, as on Linux. A sockaddr shorter than the 8
 * bytes read is -EINVAL, and nothing past what the caller declared is read.
 * A socket of a network namespace other than the first binds to any, to an
 * address of either family of its namespace's interfaces, to 127/8 while its
 * `lo` has 127.0.0.1 or to ::1 while `lo` has ::1 (`socket_ns_reaches`,
 * `net_addr_local_in`), and any other is -EADDRNOTAVAIL; a packet socket
 * there binds to an interface of its namespace (`packet_bind`).
 *
 * A packet socket binds to an interface and has no port: the address is a
 * sockaddr_ll, and the bind is what puts the socket in the delivery table. A
 * protocol given there replaces the one `socket` was given, which is Linux's
 * rule and is how a client that opened with 0 gives the frames it reads; 0
 * leaves the socket's own. The change is made only after the bind succeeds,
 * so a bind that fails leaves the socket receiving what it received before,
 * and it discards what is queued, which arrived under the old protocol and
 * would reach a reader labelled with the new one.
 *
 * A raw socket binds to an address and has no port: the address is the one
 * of the machine's addresses it receives datagrams for, a sockaddr_in6 of at
 * least 24 bytes for an AF_INET6 one. `traceroute` binds its
 * receive socket to the address its send socket ended up with, and exits if
 * it cannot. The bind is checked against the addresses the socket's
 * namespace has and filters nothing afterwards; an address it does not have
 * is -EADDRNOTAVAIL rather than accepted and ignored. The query descriptor
 * binds to nothing (-EOPNOTSUPP).
 *
 * An ICMP datagram socket binds an address as a raw one does, and the port
 * is its echo identifier, which `raw_echo_bind` takes: -EINVAL when a bind,
 * send or connect has fixed it already, -EADDRINUSE when another holds it.
 * The address is kept only once the identifier is taken.
 */
static int32_t do_bind(fd_entry_t *entry, uintptr_t sa_ptr, int addrlen)
{
    uint8_t sa[SOCKADDR_MIN];

    if (addrlen < SOCKADDR_MIN) {
        return -EINVAL;
    }

    if (copy_from_user(sa, (const void __user *)sa_ptr, SOCKADDR_MIN) != 0) {
        return -EFAULT;
    }

    if (!entry || entry->type != FD_TYPE_SOCKET || !entry->sock) {
        return not_a_socket(entry);
    }

    if (entry->sock->family == AF_NETLINK) {
        return netlink_bind_user(entry->sock, sa_ptr, addrlen);
    }

    if (entry->sock->family == AF_PACKET) {
        uint8_t sll[SOCKADDR_LL_LEN];
        int32_t ifindex;
        uint16_t proto;
        uint32_t flags;
        int32_t r;

        if (addrlen < SOCKADDR_LL_LEN) {
            return -EINVAL;
        }
        if (copy_from_user(sll, (const void __user *)sa_ptr, SOCKADDR_LL_LEN) != 0) {
            return -EFAULT;
        }
        ifindex = (int32_t)((uint32_t)sll[SOCKADDR_LL_IFINDEX] |
                            ((uint32_t)sll[SOCKADDR_LL_IFINDEX + 1] << 8) |
                            ((uint32_t)sll[SOCKADDR_LL_IFINDEX + 2] << 16) |
                            ((uint32_t)sll[SOCKADDR_LL_IFINDEX + 3] << 24));
        proto = SC_BE16(sll + SOCKADDR_LL_PROTOCOL);
        r = packet_bind(entry->sock, (int)ifindex);
        if (r != 0) {
            return r;
        }
        if (proto != 0 && proto != entry->sock->protocol) {
            flags = net_lock(); /* no arrival between the two */
            entry->sock->protocol = proto;
            packet_flush(entry->sock);
            net_unlock(flags);
        }
        return 0;
    }

    {
        net_addr_t addr;
        uint16_t port;
        uint32_t flags;
        int rc;

        if (sock_is_query(entry->sock))
            return -EOPNOTSUPP;
        rc = inet_endpoint_in(entry->sock, sa_ptr, addrlen, 0, &addr, &port);
        if (rc)
            return rc;
        if (!net_addr_any(addr) && !sock_reaches(entry->sock, addr, 0))
            return -EADDRNOTAVAIL;
        if (entry->sock->type == SOCK_RAW) {
            if (!sock_may_bind(entry->sock, addr))
                return -EADDRNOTAVAIL;
            if (raw_echo_port(entry->sock) >= 0) {
                rc = raw_echo_bind(entry->sock, port);
                if (rc)
                    return rc;
            }
            flags = net_lock(); /* an arrival compares the whole address */
            entry->sock->local_ip = addr;
            net_unlock(flags);
            return 0;
        }
        return bind_inet(entry->sock, addr, port);
    }
}

/**
 * Send the IPv4 payload of `len` bytes at `msg` from the raw AF_INET socket
 * `sock` to `dst`, with the socket's TTL, type of service, mark, path MTU
 * discovery and interface, and before them sendmsg's control messages
 * `opt`, NULL for none: IP_PKTINFO's interface, which must be one of the
 * socket's namespace, and its source, which must be an address there,
 * IP_TTL, IP_TOS and SO_MARK, as Linux's raw_sendmsg takes them. To a group
 * it goes with IP_MULTICAST_TTL in place of the TTL, and with
 * IP_MULTICAST_IF's interface and source where neither the socket nor `opt`
 * names its own. Returns 0 or the error of `ip_tx_opts`, -ENODEV for an
 * interface the namespace does not have, -EINVAL for a source that is not
 * local, or -EACCES for a UDP message to a broadcast address without
 * SO_BROADCAST. The caller holds `net_lock` and has set `ip_ns` to the
 * socket's namespace, by whose interfaces, addresses and routes all of it is
 * judged and sent.
 */
static int raw4_tx(const struct socket *sock, uint32_t dst, uint8_t *msg, uint16_t len,
                   const struct net_txopt *opt)
{
    uint32_t src = sock->local_ip.v4, was_mark = ip_mark;
    uint8_t was_tos = ip_tos;
    int oif = sock->bound_device, r;

    if (opt && opt->ifindex) {
        if (!socket_iface6(sock, opt->ifindex)) {
            return -ENODEV;
        }
        oif = opt->ifindex;
    }
    if (sock->protocol == IPPROTO_UDP && !sock->broadcast && netconf_is_broadcast(dst)) {
        return -EACCES;
    }
    if (opt && opt->src.family == AF_INET && opt->src.v4 != 0) {
        if (!net_addr_local(opt->src)) {
            return -EINVAL;
        }
        src = opt->src.v4;
    }
    if (IP_IS_MULTICAST(dst)) {
        net_addr_t from = net_addr4(src);

        net_addr_mcast4(sock, net_addr4(dst), &oif, &from);
        src = from.v4;
    }
    ip_mark = opt && opt->marked ? opt->mark : sock->mark;
    ip_group = sock->group;
    ip_tos = opt && opt->tclass >= 0 ? (uint8_t)opt->tclass : sock->tos;
    r = ip_tx_opts(src, dst, (uint8_t)sock->protocol, msg, len,
                   opt && opt->hlim >= 0  ? (uint8_t)opt->hlim
                   : IP_IS_MULTICAST(dst) ? sock->mc_ttl
                                          : sock->ip_ttl,
                   sock->pmtudisc, oif);
    ip_mark = was_mark;
    ip_group = NULL;
    ip_tos = was_tos;
    return r;
}

/* The message of a send that is no stream's: the `count` buffers of the copied
 * vector `iov`, `len` bytes in all. */
struct dgram_msg {
    const struct kernel_iovec *iov;
    uint32_t count;
    int len;
};

/**
 * Copy the buffers of `m`, in order, to a block of the heap, `*out`, after
 * `room` bytes that the caller fills; the caller frees the block. A send makes
 * the copy last, once it has read the address, and before the bracket it sends
 * in, where nothing may sleep, as a copy may on a page. Returns 0, or -ENOMEM
 * or -EFAULT with `*out` NULL.
 */
static int32_t msg_copy(const struct dgram_msg *m, uint32_t room, uint8_t **out)
{
    uint32_t i, size = room + (uint32_t)m->len;
    uint8_t *buf = kmalloc(size ? size : 1u), *to;

    *out = NULL;
    if (!buf) {
        return -ENOMEM;
    }
    to = buf + room;
    for (i = 0; i < m->count; i++) {
        uint32_t n = (uint32_t)m->iov[i].iov_len;

        if (n != 0 && copy_from_user(to, (const void __user *)m->iov[i].iov_base, n) != 0) {
            kfree(buf);
            return -EFAULT;
        }
        to += n;
    }
    *out = buf;
    return 0;
}

/* Where an IPv6 raw message goes and how: its source, :: for the route's, its
 * destination, the interface's index or 0, the hop limit and the IP6_TXF_*. */
struct raw6_route {
    uint8_t src[16];
    uint8_t dst[16];
    int scope;
    uint8_t hlim;
    int opts;
};

/**
 * Send the `len` bytes at `msg` from the raw IPv6 socket `sock` by `to`, under
 * the socket's protocol. ICMPv6's checksum is always written, and another
 * protocol's at the offset IPV6_CHECKSUM gave, as Linux's
 * rawv6_push_pending_frames writes it: over the source, so the source is
 * chosen first. Returns as `ip6_tx_opts` does, or -EINVAL for a message that
 * ends before its checksum. The caller holds `net_lock` and has set `ip_ns`
 * to the socket's namespace, whose routes and addresses are used.
 */
static int raw6_tx(const struct socket *sock, struct raw6_route *to, uint8_t *msg, uint16_t len)
{
    int off = sock->csum6;
    uint16_t sum;

    if (sock->protocol == IPPROTO_ICMPV6) {
        return icmp6_send_opts(to->src, to->dst, to->scope, msg, len, to->hlim, to->opts);
    }
    if (off >= 0) {
        if (off + 2 > (int)len) {
            return -EINVAL;
        }
        if (ip6_is_unspecified(to->src)) {
            uint8_t via[16];
            struct netdev *out = ip6_route(to->dst, to->scope, via);
            int r = out ? ip6_source(out, to->dst, to->src) : -ENETUNREACH;

            if (r != 0) {
                return r;
            }
        }
        write16be(msg + off, 0);
        sum = ip6_checksum(to->src, to->dst, (uint8_t)sock->protocol, msg, len);
        if (sum == 0 && sock->protocol == IPPROTO_UDP) {
            sum = 0xffff; /* 0 says there is none (RFC 8200, 8.1) */
        }
        write16be(msg + off, sum);
    }
    return ip6_tx_opts(to->src, to->dst, to->scope, (uint8_t)sock->protocol, msg, len, to->hlim,
                       to->opts);
}

/**
 * The route of a send of the raw IPv6 socket `sock` to the sockaddr_in6 of
 * `addrlen` bytes at `sa_ptr`, or with none to its peer, with sendmsg's
 * control messages `opt`, NULL for none, into `*to`, but for its hop limit, as
 * `raw6_sendto` says. A raw socket's address may have the family 0, and an
 * ICMP datagram socket's may not, as on Linux. A source in `opt` is judged by
 * the addresses of the socket's namespace.
 * Returns 0, the error of `sockaddr_in6_in`, or -EINVAL.
 */
static int32_t raw6_route_of(struct socket *sock, uintptr_t sa_ptr, int addrlen,
                             const struct net_txopt *opt, struct raw6_route *to)
{
    uint32_t flags;
    int r;

    if (sa_ptr) {
        r = sockaddr_in6_in(sa_ptr, addrlen, raw_echo_port(sock) < 0, to->dst, &to->scope);
        if (r != 0) {
            return r;
        }
    } else {
        net_addr_to6(sock->remote_ip, to->dst);
        to->scope = (int)sock->remote_ip.scope;
    }
    if (!to->scope) {
        to->scope = sock->bound_device; /* SO_BINDTODEVICE, for any destination */
    }
    if (opt && opt->ifindex) {
        if (to->scope && to->scope != opt->ifindex) {
            return -EINVAL;
        }
        to->scope = opt->ifindex;
    } else if (!to->scope && ip6_is_multicast(to->dst)) {
        to->scope = sock->mif6;
    }
    net_addr_to6(sock->local_ip, to->src);
    if (sock->local_ip.family != AF_INET6) {
        k_memset(to->src, 0, sizeof(to->src));
    }
    if (opt && opt->src.family == AF_INET6 && !net_addr_any(opt->src)) {
        net_addr_t from = opt->src;

        from.scope = 0;
        flags = net_enter(); /* the namespace does not end meanwhile */
        r = net_addr_local_in(sock->ns, from, 0);
        net_unlock(flags);
        if (!r) {
            return -EINVAL;
        }
        k_memcpy(to->src, opt->src.v6, sizeof(to->src));
    }
    to->opts = IP6_TXF_TCLASS(opt && opt->tclass >= 0 ? opt->tclass : sock->tclass6) |
               (sock->mloop6 ? IP6_TXF_LOOP : 0);
    return 0;
}

/**
 * Send the message `m` from the raw IPv6 socket
 * `sock` to the sockaddr_in6 at `sa_ptr`, in the scope of its scope id, or
 * with no address from a connected socket to its peer.
 * The kernel sums an ICMPv6 message, as Linux does whatever the
 * caller wrote, since the pseudo-header holds the source it chooses, and
 * another where IPV6_CHECKSUM asks (`raw6_tx`). The
 * socket's IPv6 options apply as they do to UDP (`udp_tx`): a group is sent
 * to with IPV6_MULTICAST_HOPS, 1 unless set, by IPV6_MULTICAST_IF when its
 * address has no scope, and any other address with IPV6_UNICAST_HOPS; the
 * class is IPV6_TCLASS; and sendmsg's control messages `opt`, NULL for
 * none, go before them. A message past the path MTU leaves in fragments.
 * A socket of IPPROTO_RAW sends instead the datagram `m` whole,
 * toward the address, as `ip6_tx_whole` says, whatever the options.
 *
 * An ICMP datagram socket sends only an echo request, with its own
 * identifier written in, and none once shutdown(2) shuts its sending half
 * (`raw_echo_send`).
 *
 * Returns the bytes sent, the error of `sockaddr_in6_in`, or the error of
 * `raw6_tx` or `ip6_tx_whole` that `dgram_sent` reports, -EINVAL for a message
 * too short to hold its checksum, or from an ICMP datagram socket one that is
 * no echo request, -EPIPE from an ICMP datagram socket shut for sending, a
 * source in `opt` that is not this machine's or an interface that disagrees
 * with the address's scope, -EMSGSIZE past the largest payload, 65535
 * bytes, or past one 1500-byte datagram for IPPROTO_RAW, or -ENOMEM or
 * -EFAULT of the message's copy (`msg_copy`). The copy runs with
 * interrupts on, and the send under the network lock, in the socket's
 * network namespace (`ip_ns`), as an IPv4 raw send does.
 */
static int32_t raw6_sendto(struct socket *sock, const struct dgram_msg *m, uintptr_t sa_ptr,
                           int addrlen, const struct net_txopt *opt)
{
    struct raw6_route to;
    const struct netns *was;
    uint8_t *buf;
    uint32_t netflags, was_mark;
    int whole = sock->protocol == IPPROTO_RAW;
    int32_t r = raw6_route_of(sock, sa_ptr, addrlen, opt, &to);

    if (r != 0) {
        return r;
    }
    if (m->len < 4 && (whole || sock->protocol == IPPROTO_ICMPV6)) {
        return -EINVAL;
    }
    if (m->len > (whole ? (int)IP6_MTU : (int)IP6_PAYLOAD_MAX)) {
        return -EMSGSIZE;
    }
    r = msg_copy(m, 0, &buf);
    if (r != 0) {
        return r;
    }
    r = raw_echo_send(sock, buf, m->len, ICMP6_ECHO_REQUEST);
    if (r >= 0) {
        netflags = net_lock();
        was = ip_ns;
        was_mark = ip_mark;
        ip_ns = sock->ns;
        ip_mark = opt && opt->marked ? opt->mark : sock->mark;
        ip_group = sock->group;
        to.hlim = opt && opt->hlim >= 0 ? (uint8_t)opt->hlim : socket_hops6(sock, to.dst, to.scope);
        r = whole ? ip6_tx_whole(buf, (uint32_t)m->len, to.dst, to.scope)
                  : raw6_tx(sock, &to, buf, (uint16_t)m->len);
        ip_ns = was;
        ip_mark = was_mark;
        ip_group = NULL;
        net_unlock(netflags);
    }
    kfree(buf);
    return dgram_sent(r, (int32_t)m->len);
}

/**
 * Send the message `m` from the raw or ICMP datagram socket `sock` to the
 * sockaddr of `addrlen` bytes at `sa_ptr`, or with none to its peer, with
 * sendmsg's control messages `opt`, NULL for none: an AF_INET6 one as
 * `raw6_sendto` says, and an IPv4 one by `raw4_tx`. Either is sent in the
 * socket's network namespace, whatever the caller's is. Returns the bytes
 * sent or -errno, as `do_sendto` says.
 */
static int32_t raw_sendto(struct socket *sock, const struct dgram_msg *m, uintptr_t sa_ptr,
                          int addrlen, const struct net_txopt *opt)
{
    uint8_t raw_sa[SOCKADDR_IN_LEN];
    uint8_t *msg;
    uint32_t raw_dst = sock->remote_ip.v4;
    int32_t r;

    if (!sa_ptr && !sock->connected) {
        return -EDESTADDRREQ;
    }
    if (sa_ptr && addrlen < SOCKADDR_MIN) {
        return -EINVAL;
    }
    if (sock->family == AF_INET6) {
        return raw6_sendto(sock, m, sa_ptr, addrlen, opt);
    }
    if (sa_ptr) {
        k_memset(raw_sa, 0, sizeof(raw_sa));
        if (copy_from_user(raw_sa, (const void __user *)sa_ptr, SOCKADDR_MIN) != 0) {
            return -EFAULT;
        }
        if ((uint16_t)((uint16_t)raw_sa[0] | ((uint16_t)raw_sa[1] << 8)) != AF_INET) {
            return -EAFNOSUPPORT;
        }
        raw_dst = SC_BE32(raw_sa + 4);
    }
    if (m->len > IP_PAYLOAD_MAX) {
        return -EMSGSIZE;
    }
    r = msg_copy(m, 0, &msg);
    if (r != 0) {
        return r;
    }
    r = raw_echo_send(sock, msg, m->len, ICMP_ECHO_REQUEST);
    if (r >= 0) {
        uint32_t netflags = net_lock();
        const struct netns *was = ip_ns;

        if (r > 0) {
            write16be(msg + 2, ip_checksum(msg, (uint16_t)m->len));
        }
        ip_ns = sock->ns;
        r = raw4_tx(sock, raw_dst, msg, (uint16_t)m->len, opt);
        ip_ns = was;
        raw_count_sent(sock, r, msg, m->len);
        net_unlock(netflags);
    }
    kfree(msg);
    return dgram_sent(r, (int32_t)m->len);
}

/**
 * Send the message `m` from the packet socket `sock` by the
 * sockaddr_ll of `addrlen` bytes at `sa_ptr`: a payload to its hardware
 * address under its protocol, or the socket's when that is 0, by its
 * interface, or the bound one when that is 0. A SOCK_RAW socket sends a whole
 * frame, and may leave the address out (packet.h). Returns the bytes sent,
 * -EINVAL for an address shorter than a sockaddr_ll or than the hardware
 * address it claims, -EMSGSIZE, the error of `msg_copy`, or that of
 * `packet_send`.
 */
static int32_t packet_sendto(struct socket *sock, const struct dgram_msg *m, uintptr_t sa_ptr,
                             int addrlen)
{
    uint8_t sll[SOCKADDR_LL_LEN], *frame;
    struct packet_dest dst;
    uint16_t proto;
    int32_t rc;

    if ((uint32_t)m->len > ETH_MTU + (sock->made_raw ? ETH_HDR_SIZE : 0u)) {
        return -EMSGSIZE;
    }
    k_memset(sll, 0, sizeof(sll));
    if (sa_ptr || !sock->made_raw) {
        if (addrlen < SOCKADDR_LL_LEN) {
            return -EINVAL;
        }
        if (copy_from_user(sll, (const void __user *)sa_ptr, SOCKADDR_LL_LEN) != 0) {
            return -EFAULT;
        }
        if (sll[SOCKADDR_LL_HALEN] > addrlen - SOCKADDR_LL_ADDR) {
            return -EINVAL;
        }
    }
    proto = SC_BE16(sll + SOCKADDR_LL_PROTOCOL);
    if (proto == 0) {
        proto = sock->protocol;
    }
    dst.addr = sll + SOCKADDR_LL_ADDR;
    dst.len = sizeof(sll) - SOCKADDR_LL_ADDR;
    rc = msg_copy(m, 0, &frame);
    if (rc == 0) {
        rc = packet_send(sock, (int)SC_LE32(sll + SOCKADDR_LL_IFINDEX), dst, proto, frame,
                         (uint16_t)m->len);
        kfree(frame);
    }
    return call_refused_end(rc);
}

/**
 * Send the message `m`, of at most 65535 bytes, from the UDP socket `sock` to
 * the sockaddr at `sa_ptr`, or with none to the address it is connected to. One
 * send path, so the broadcast permission and the ephemeral bind are the same
 * for sendto, sendmsg and a write to a connected socket. A connected datagram
 * socket needs no destination: `send` is `sendto` with none, which is what
 * musl's send() issues. `opt` is sendmsg's control messages, or NULL. Returns
 * what `dgram_send` returns, -EDESTADDRREQ with no destination on a socket that
 * is not connected, -EINVAL for a sockaddr shorter than 8 bytes, or the error
 * of `msg_copy`.
 */
static int32_t udp_sendto(struct socket *sock, const struct dgram_msg *m, uintptr_t sa_ptr,
                          int addrlen, const struct net_txopt *opt)
{
    net_addr_t dst;
    uint16_t port;
    uint8_t *dgram;
    int32_t rc;

    if (!sa_ptr || !addrlen) {
        if (!sock->connected) {
            return -EDESTADDRREQ;
        }
        dst = sock->remote_ip;
        port = sock->remote_port;
    } else {
        rc = inet_endpoint_in(sock, sa_ptr, addrlen, opt ? opt->ifindex : 0, &dst, &port);
        if (rc != 0) {
            return rc;
        }
    }
    rc = msg_copy(m, UDP_HDR_SIZE, &dgram);
    if (rc == 0) {
        rc = dgram_send(sock, dst, port, dgram, (uint16_t)m->len, opt);
        kfree(dgram);
    }
    return rc;
}

/** The length of the sockaddr a receive on `sock` reports its sender in. */
static uint32_t sockaddr_len_of(const struct socket *sock)
{
    if (sock->family == AF_PACKET) {
        return (uint32_t)SOCKADDR_LL_LEN;
    }
    if (sock->family == AF_NETLINK) {
        return (uint32_t)SOCKADDR_NL_LEN;
    }
    if (sock->family == AF_INET6) {
        return (uint32_t)SOCKADDR_IN6_LEN;
    }
    return (uint32_t)SOCKADDR_IN_LEN;
}

/* Policy: a netlink request is at most 64 KiB, far past the few dozen bytes
 * of the requests the socket answers. */
#define NETLINK_SEND_MAX 65536

/**
 * Read the destination of a netlink send, the caller's sockaddr_nl of
 * `addrlen` bytes at `sa_ptr`, or none, into `dst`, with the sender's
 * privilege and credentials, its process and real user and group ids, as
 * Linux's netlink_sendmsg takes them. 0, -EINVAL for an address too short or
 * of another family, or -EFAULT.
 */
static int32_t netlink_dest(uintptr_t sa_ptr, int addrlen, struct nl_dest *dst)
{
    uint8_t nl[SOCKADDR_NL_LEN];
    uint32_t groups;

    k_memset(dst, 0, sizeof(*dst));
    dst->privileged = proc_capable(current_proc, CAP_NET_ADMIN);
    dst->cred[0] = (int32_t)current_proc->tgid;
    dst->cred[1] = (int32_t)current_proc->cred->ruid;
    dst->cred[2] = (int32_t)current_proc->cred->rgid;
    if (!sa_ptr || addrlen == 0) {
        return 0;
    }
    if (addrlen < SOCKADDR_NL_LEN) {
        return -EINVAL;
    }
    if (copy_from_user(nl, (const void __user *)sa_ptr, sizeof(nl)) != 0) {
        return -EFAULT;
    }
    if ((nl[0] | nl[1] << 8) != AF_NETLINK) {
        return -EINVAL;
    }
    dst->pid =
        (uint32_t)nl[4] | (uint32_t)nl[5] << 8 | (uint32_t)nl[6] << 16 | (uint32_t)nl[7] << 24;
    groups =
        (uint32_t)nl[8] | (uint32_t)nl[9] << 8 | (uint32_t)nl[10] << 16 | (uint32_t)nl[11] << 24;
    for (dst->group = 0; groups != 0 && !(groups & 1u); groups >>= 1) {
        dst->group++;
    }
    dst->group += groups != 0;
    return 0;
}

/** Send the netlink message `m` from the socket `sock` to the caller's address
 * of `addrlen` bytes at `sa_ptr`, or none, holding a reference to the socket,
 * since a generic netlink request may sleep and another thread may close the
 * descriptor meanwhile. Returns `netlink_send_to`'s result, or the error of
 * `msg_copy` or `netlink_dest`. */
static int32_t netlink_sendto(struct socket *sock, const struct dgram_msg *m, uintptr_t sa_ptr,
                              int addrlen)
{
    struct nl_dest dst;
    uint8_t *copy;
    int32_t rc = msg_copy(m, 0, &copy);

    if (rc != 0) {
        return rc;
    }
    rc = netlink_dest(sa_ptr, addrlen, &dst);
    if (rc == 0) {
        socket_ref(sock);
        rc = netlink_send_to(sock, copy, (uint32_t)m->len, &dst);
        socket_unref(sock);
    }
    kfree(copy);
    return rc;
}

/** The sockaddr_nl of the sender of the datagram `sock` read last into `sa`,
 * which is zeroed: its port id, 0 for the kernel, with the bit of the group
 * the datagram went to in nl_groups. */
static void netlink_sender(struct socket *sock, uint8_t *sa)
{
    uint32_t group = netlink_last_group(sock);
    int32_t cred[3];
    uint32_t pid = netlink_last_sender(sock, cred);

    sa[0] = (uint8_t)AF_NETLINK;
    sa[4] = (uint8_t)pid;
    sa[5] = (uint8_t)(pid >> 8);
    sa[6] = (uint8_t)(pid >> 16);
    sa[7] = (uint8_t)(pid >> 24);
    sa[8] = (uint8_t)group;
    sa[9] = (uint8_t)(group >> 8);
    sa[10] = (uint8_t)(group >> 16);
    sa[11] = (uint8_t)(group >> 24);
}

/** Copy the sockaddr_nl `nl` to the caller's (sa_ptr, salen_ptr), truncated
 * to its capacity, with the true length written back. Returns 0 or -EFAULT. */
static int32_t netlink_addr_to_user(const uint8_t *nl, uintptr_t sa_ptr, uintptr_t salen_ptr)
{
    uint32_t cap, give;

    if (copy_from_user(&cap, (const void __user *)salen_ptr, sizeof(cap)) != 0) {
        return -EFAULT;
    }
    give = cap < (uint32_t)SOCKADDR_NL_LEN ? cap : (uint32_t)SOCKADDR_NL_LEN;
    if (give > 0 && copy_to_user((void __user *)sa_ptr, nl, give) != 0) {
        return -EFAULT;
    }
    cap = (uint32_t)SOCKADDR_NL_LEN;
    return copy_to_user((void __user *)salen_ptr, &cap, sizeof(cap)) == 0 ? 0 : -EFAULT;
}

/** The SIGPIPE of a stream send that failed with EPIPE: SI_USER, from the
 * sender, to its thread, as Linux's sk_stream_error raises it. The caller does
 * not have the socket. */
static void stream_sigpipe(void)
{
    struct k_siginfo info;

    k_memset(&info, 0, sizeof(info));
    info.code = SI_USER;
    info.pid = current_proc->tgid;
    info.uid = current_proc->cred->ruid;
    signal_post_thread(current_proc, SIGPIPE, &info);
}

int fd_is_net(const fd_entry_t *e)
{
    return e && e->type == FD_TYPE_SOCKET && e->sock && !e->ops;
}

int32_t fd_own(fd_entry_t *entry, int type, int who)
{
    int32_t rc = entry->ofd ? fown_set(entry->ofd, type, who) : 0;

    if (entry->ofd && entry->ofd->owner && fd_is_net(entry) && entry->sock->type == SOCK_STREAM) {
        socket_set_owner(entry->sock, entry->ofd->owner);
    }
    return rc;
}

int32_t fd_own_signed(fd_entry_t *entry, int who)
{
    if (who == -0x7FFFFFFF - 1) {
        return -EINVAL;
    }
    return who < 0 ? fd_own(entry, FOWN_GROUP, -who) : fd_own(entry, FOWN_PROCESS, who);
}

int32_t fd_owner_signed(const fd_entry_t *entry)
{
    int type = FOWN_THREAD;
    int32_t nr = entry->ofd ? (int32_t)fown_read(entry->ofd, &type) : 0;

    return type == FOWN_GROUP ? -nr : nr;
}

/* The requests of a socket's owner, by Linux's numbers: FIO*'s and SIOC*'s
 * pairs do the same. */
#define SOCK_FIOSETOWN 0x8901u
#define SOCK_SIOCSPGRP 0x8902u
#define SOCK_FIOGETOWN 0x8903u
#define SOCK_SIOCGPGRP 0x8904u

int32_t socket_owner_ioctl(fd_entry_t *entry, uint32_t request, uintptr_t arg, int *handled)
{
    int32_t who;

    *handled = (request == SOCK_FIOSETOWN || request == SOCK_SIOCSPGRP ||
                request == SOCK_FIOGETOWN || request == SOCK_SIOCGPGRP) &&
               (fd_is_net(entry) || entry->type == FD_TYPE_UNIX);
    if (!*handled) {
        return 0;
    }
    if (request == SOCK_FIOSETOWN || request == SOCK_SIOCSPGRP) {
        if (copy_from_user(&who, (const void __user *)arg, sizeof(who)) != 0) {
            return -EFAULT;
        }
        return fd_own_signed(entry, who);
    }
    who = fd_owner_signed(entry);
    return copy_to_user((void __user *)arg, &who, sizeof(who)) != 0 ? -EFAULT : 0;
}

/**
 * Send the `len` bytes at the user's `base` on the stream `sock` for
 * `stream_writev`, whose call has queued `*total` bytes before them, and add to
 * `*total` those queued here. Returns `len`, or less when the call ends with
 * the bytes it has queued (`socket_tcp_goes_on`), or the error of the first
 * send that queued none (`socket_tcp_send`).
 */
static int32_t stream_put(struct socket *sock, uintptr_t base, int len, int urgent,
                          uint64_t deadline, int32_t *total)
{
    int done = 0;

    while (done < len) {
        int rc;

        if (*total > 0 && !socket_tcp_goes_on(sock, deadline)) {
            break;
        }
        rc = socket_tcp_send(sock, (const uint8_t __user *)(base + (uint32_t)done), len - done,
                             urgent, deadline);
        if (rc < 0) {
            return rc;
        }
        done += rc;
        *total += rc;
    }
    return done;
}

/**
 * The elements are sent in one hold of the socket, which is let go only in a
 * wait for room or for the handshake, as Linux's tcp_sendmsg holds lock_sock
 * across the whole vector (net/ipv4/tcp.c:1419-1428 in 6.18), so the bytes of
 * two sends do not mix but at such a wait. SO_SNDTIMEO's time is taken once.
 * With MSG_OOB the last byte of the whole message is the urgent one, and at
 * each wait for room the last byte queued, as tcp_push marks it there
 * (net/ipv4/tcp.c:758, 1373-1375).
 */
int32_t stream_writev(fd_entry_t *entry, const struct kernel_iovec *iov, uint32_t count, int flags)
{
    struct socket *sock = entry->sock;
    int nonblock =
        (flags & MSG_DONTWAIT) || (entry->ofd && (entry->ofd->status_flags & OFD_NONBLOCK));
    int urgent = TCP_SEND_PLAIN;
    uint64_t deadline;
    int32_t total = 0, rc = 0;
    uint32_t i, last = 0;

    for (i = 0; (flags & MSG_OOB) && i < count; i++) {
        last = iov[i].iov_len != 0 ? i : last;
    }
    socket_lock(sock);
    deadline = nonblock ? SOCK_TIMEO_NOW : socket_deadline(sock, 1);
    for (i = 0; i < count; i++) {
        int len = (int)iov[i].iov_len;

        if (len == 0) {
            continue;
        }
        if (flags & MSG_OOB) {
            urgent = i == last ? TCP_SEND_URGENT : TCP_SEND_URGENT_SHORT;
        }
        rc = stream_put(sock, iov[i].iov_base, len, urgent, deadline, &total);
        if (rc < len) {
            break;
        }
    }
    if (total == 0 && rc == 0) {
        rc = socket_tcp_send(sock, NULL, 0, urgent, deadline); /* the state alone answers */
    }
    socket_unlock(sock);
    if (total > 0) {
        return total;
    }
    if (rc == -EPIPE && !(flags & MSG_NOSIGNAL)) {
        stream_sigpipe();
    }
    return rc;
}

/** Send the `len` bytes at the user's `buf_ptr` on the stream of `entry`: a
 * vector of one (`stream_writev`). */
static int32_t stream_send(fd_entry_t *entry, uintptr_t buf_ptr, int len, int flags)
{
    struct kernel_iovec one;

    one.iov_base = buf_ptr;
    one.iov_len = (unsigned long)(uint32_t)len;
    return stream_writev(entry, &one, 1, flags);
}

/**
 * Send the `count` buffers of the copied vector `iov` as one message from the
 * socket `sock`, which is no stream, to the address of `namelen` bytes at
 * `name_ptr`, or with none to its peer, with sendmsg's control messages `opt`,
 * NULL for none, which a UDP or raw send applies. Returns the bytes sent,
 * -EMSGSIZE past the family's largest message, before its length is cut to the
 * 16 bits of a datagram's, or the error of the family's send.
 */
static int32_t send_message(struct socket *sock, const struct kernel_iovec *iov, uint32_t count,
                            uintptr_t name_ptr, int namelen, const struct net_txopt *opt)
{
    uint32_t i, total = 0, most = sock->family == AF_NETLINK ? NETLINK_SEND_MAX : 0xFFFFu;
    struct dgram_msg m;

    for (i = 0; i < count; i++) {
        if (iov[i].iov_len > most - total) {
            return -EMSGSIZE;
        }
        total += (uint32_t)iov[i].iov_len;
    }
    m.iov = iov;
    m.count = count;
    m.len = (int)total;
    if (sock->family == AF_NETLINK) {
        return netlink_sendto(sock, &m, name_ptr, namelen);
    }
    if (sock->family == AF_PACKET) {
        return packet_sendto(sock, &m, name_ptr, namelen);
    }
    return sock->type == SOCK_RAW ? raw_sendto(sock, &m, name_ptr, namelen, opt)
                                  : udp_sendto(sock, &m, name_ptr, namelen, opt);
}

/**
 * sendto(2): a stream socket ignores the destination and behaves like send; a
 * datagram socket sends to the sockaddr, binding an ephemeral source port
 * first. Returns the bytes sent or -errno.
 *
 * The query descriptor takes ioctls and nothing else: it has no protocol to
 * send under, and a caller given success here would wait for a reply that
 * cannot arrive (-EOPNOTSUPP). A netlink socket's message goes to the kernel,
 * the only destination it has. A connected stream socket sends to its peer
 * whatever the destination, or with none, which is the path musl's send()
 * takes: sendto with a null address. A datagram socket's payload must fit
 * one UDP datagram, sent in fragments past one frame.
 *
 * A raw socket sends the message the caller built, checksum included:
 * this layer supplies the IPv4 header and rewrites nothing, since a program
 * sending a wrong checksum on purpose is testing something. An ICMP
 * datagram socket sends only an echo request, whose identifier and checksum
 * the kernel writes (`raw_echo_stamp`), and -EINVAL for any other message, as
 * on Linux; with no address a connected one sends to its peer. Once
 * shutdown(2) shuts its sending half, it is -EPIPE where a raw socket still
 * sends (`raw_echo_send`). A raw send with no address and no peer is
 * -EDESTADDRREQ, and one with an address shorter than a sockaddr_in
 * -EINVAL. A raw or ICMP datagram socket sends from the address it is bound
 * to, if any, and by the card SO_BINDTODEVICE names, if any (`ip_tx_opts`).
 * A message past one frame leaves in fragments under the socket's
 * IP_MTU_DISCOVER, up to the largest IPv4 payload. An AF_INET6 one sends as
 * `raw6_sendto` says, and a packet socket as `packet_sendto` does.
 *
 * Every message is copied into a block of the heap before the send enters its
 * bracket (`msg_copy`), and a stream's bytes into its send ring, as much as
 * it takes and can be read (`socket_tcp_send`).
 */
static int32_t do_sendto(fd_entry_t *entry, uintptr_t buf_ptr, int len, int flags, uintptr_t sa_ptr,
                         int addrlen)
{
    struct kernel_iovec one[1];

    if (len < 0 || !user_access_ok(buf_ptr, (uint32_t)len)) {
        return -EFAULT;
    }

    if (!entry || entry->type != FD_TYPE_SOCKET || !entry->sock) {
        return not_a_socket(entry);
    }

    if (sock_is_query(entry->sock)) {
        return -EOPNOTSUPP;
    }
    if (entry->sock->type == SOCK_STREAM) {
        return stream_send(entry, buf_ptr, len, flags);
    }
    one[0].iov_base = buf_ptr;
    one[0].iov_len = (unsigned long)(uint32_t)len;
    return send_message(entry->sock, one, 1, sa_ptr, addrlen, 0);
}

/**
 * Receive on the stream socket of `entry` into the `len` bytes at
 * `buf_ptr`, cut at MAX_RW_COUNT and checked only to end in user space
 * (`user_span_ok`), for recv(2) and recvfrom(2): one buffer read as
 * `stream_readv` reads a vector, with MSG_PEEK, MSG_DONTWAIT and
 * MSG_WAITALL from `flags`, as Linux's recv reads a stream through
 * tcp_recvmsg with the buffer as an iov_iter that import_ubuf checked with
 * access_ok alone (net/socket.c:2232, lib/iov_iter.c:1527-1535). The wait,
 * the end of input and -EAGAIN come before any page of the buffer is
 * touched, and each queued buffer's destination is checked as it is copied,
 * so a buffer whose later pages cannot be written still takes what fits
 * before them. Returns the bytes read or -errno.
 */
static int32_t stream_recv(fd_entry_t *entry, uintptr_t buf_ptr, int len, int flags)
{
    struct kernel_iovec one;

    one.iov_base = buf_ptr;
    one.iov_len = (unsigned long)(uint32_t)len;
    return stream_readv(entry, &one, 1, flags);
}

/**
 * recvfrom(2): a stream socket behaves like recv (no source writeback); a
 * datagram socket reports the source address, truncated to the caller's
 * capacity. An address with no length pointer is EFAULT before anything is
 * taken, so the message stays queued; Linux fails the call only after it
 * has taken the message. Honors MSG_PEEK, MSG_DONTWAIT and O_NONBLOCK, the
 * last a status flag of the open file description, which dup and fork share,
 * and on a stream MSG_WAITALL (`stream_recv`). Returns the bytes received or
 * -errno.
 *
 * Where the source address will land is settled before a datagram is taken:
 * taking one destroys it, and a fault found afterwards would report an error
 * for a message that no longer exists. The caller's capacity is read once and
 * kept, so that a caller whose length word overlaps its own receive buffer
 * cannot change it under the writeback. What is checked is what will be
 * written: twenty bytes for a packet socket's sockaddr_ll, sixteen for an
 * AF_INET sender, twenty-eight for an AF_INET6 one, twelve for a netlink
 * socket's sockaddr_nl. A receive that
 * fails leaves the address arguments alone, since there is no sender to
 * report. The address is then written truncated to the capacity read before
 * the datagram was taken: for a packet socket the link address the frame came
 * from, for a netlink socket the kernel, and for an AF_INET one the sender.
 *
 * The query descriptor takes ioctls and nothing else: nothing is delivered to
 * a descriptor with no protocol, and a receive that waited here would wait
 * for a datagram that cannot arrive (-EOPNOTSUPP). A connected stream socket
 * receives as recv does, from the connection's peer, so the address is not
 * written and a null sockaddr is fine; this is the path musl's recv() takes,
 * recvfrom with a null address. A stream's buffer is checked only to end
 * in user space and is reached a queued buffer at a time (`stream_recv`); a
 * datagram's is checked and brought in whole (`user_buffer_ok`) before the
 * datagram is taken.
 */
static int32_t do_recvfrom(fd_entry_t *entry, uintptr_t buf_ptr, int len, int flags,
                           uintptr_t sa_ptr, uintptr_t salen_ptr)
{
    net_addr_t src_ip;
    uint16_t src_port = 0;
    uint32_t addr_len = 0;
    uint32_t addr_give = 0;
    struct kernel_iovec one;
    int want_addr;
    int32_t bytes, whole = 0;

    k_memset(&src_ip, 0, sizeof(src_ip));
    if (len < 0 || !user_span_ok(buf_ptr, (uint32_t)len)) {
        return -EFAULT;
    }
    if (!entry || entry->type != FD_TYPE_SOCKET || !entry->sock) {
        return not_a_socket(entry);
    }
    want_addr = sa_ptr != 0;
    if (want_addr) {
        uint32_t cap = 0;

        if (!salen_ptr || !user_buffer_ok(salen_ptr, sizeof(cap), 1) ||
            copy_from_user(&cap, (const void __user *)salen_ptr, sizeof(cap)) != 0) {
            return -EFAULT;
        }
        addr_len = sockaddr_len_of(entry->sock);
        addr_give = cap < addr_len ? cap : addr_len;
        if (addr_give > 0 && !user_buffer_ok(sa_ptr, addr_give, 1)) {
            return -EFAULT;
        }
    }

    if (sock_is_query(entry->sock)) {
        return -EOPNOTSUPP;
    }

    if (entry->sock->type == SOCK_STREAM) {
        return stream_recv(entry, buf_ptr, len, flags);
    }
    if (!user_buffer_ok(buf_ptr, (uint32_t)len, 1)) {
        return -EFAULT;
    }
    one.iov_base = buf_ptr;
    one.iov_len = (unsigned long)(uint32_t)len;
    bytes = readv_dgram(entry, &one, 1, &src_ip, &src_port, flags, &whole);
    if (bytes < 0) {
        return bytes;
    }

    if (want_addr) {
        uint8_t sa[SOCKADDR_IN6_LEN];

        k_memset(sa, 0, sizeof(sa));
        if (entry->sock->family == AF_NETLINK) {
            netlink_sender(entry->sock, sa);
        } else if (entry->sock->family == AF_PACKET) {
            if (packet_last_addr(entry->sock, sa) == 0) {
                addr_len = 0;
                addr_give = 0;
            }
        } else {
            inet_sender_out(sa, entry->sock->family, src_ip, src_port, &addr_len, &addr_give);
        }
        if (addr_give > 0 && copy_to_user((void __user *)sa_ptr, sa, addr_give) != 0) {
            return -EFAULT;
        }
        if (copy_to_user((void __user *)salen_ptr, &addr_len, sizeof(addr_len)) != 0) {
            return -EFAULT;
        }
    }
    return (flags & MSG_TRUNC) ? whole : bytes;
}

/**
 * SC_PING_DATA: an ICMP echo to the address `args[0]` with `args[1]` bytes
 * of data and the hop limit `args[2]`. Returns the reply's ICMP length in
 * the low 16 bits and its hop limit in the 8 above them, or -EINVAL for a
 * hop limit outside 1 to 255, -EMSGSIZE, or the error of `icmp_ping_data`.
 */
static int32_t do_ping_data(const unsigned long *args)
{
    uint16_t got = 0;
    uint8_t got_ttl = 0;
    int rc;

    if (args[2] < 1 || args[2] > 255) {
        return -EINVAL;
    }
    if (args[1] != (uint32_t)args[1]) {
        return -EMSGSIZE;
    }
    rc = icmp_ping_data((uint32_t)args[0], (uint32_t)args[1], (uint8_t)args[2], &got, &got_ttl);
    return rc < 0 ? rc : (int32_t)((uint32_t)got | (uint32_t)got_ttl << 16);
}

/**
 * SC_PING6: an ICMPv6 echo to the 16 bytes at `args[0]`, in the scope of
 * the interface of index `args[1]`, 0 for none, with `args[2]` bytes of data
 * and the hop limit `args[3]`. Returns the reply's ICMPv6 length in the low
 * 16 bits and its hop limit in the 8 above them, or -EINVAL for a hop limit
 * outside 1 to 255, -ENODEV for an index no interface of the caller's
 * network namespace has, -EMSGSIZE, -EFAULT, or the error of
 * `icmp_ping6_data`.
 */
static int32_t do_ping6(const unsigned long *args)
{
    uint8_t dst[16];
    uint16_t got = 0;
    uint8_t got_hlim = 0;
    uint32_t flags;
    int rc, known;

    if (args[3] < 1 || args[3] > 255) {
        return -EINVAL;
    }
    flags = net_enter();
    known = !args[1] || (args[1] <= 0x7ffffffful && netdev_seen_by_index((int)args[1]) != NULL);
    net_unlock(flags);
    if (!known) {
        return -ENODEV;
    }
    if (args[2] != (uint32_t)args[2]) {
        return -EMSGSIZE;
    }
    if (copy_from_user(dst, (const void __user *)args[0], sizeof(dst)) != 0) {
        return -EFAULT;
    }
    rc = icmp_ping6_data(dst, (int)args[1], (uint32_t)args[2], (uint8_t)args[3], &got, &got_hlim);
    return rc < 0 ? rc : (int32_t)((uint32_t)got | (uint32_t)got_hlim << 16);
}

/** Whether sub-call `call` is one of the kernel's own echo, which names no
 * socket. */
static int is_ping(int call)
{
    return call == SC_PING || call == SC_PING_DATA || call == SC_PING6;
}

/**
 * Run the echo sub-call `call` with its arguments `args`, in the caller's
 * network namespace (icmp.h). SC_PING returns the round-trip time in ticks or
 * the error of `icmp_ping`, and the others what `do_ping_data` and `do_ping6`
 * do, but for -ENOMEM when no memory was free for the first request.
 */
static int32_t do_ping(int call, const unsigned long *args)
{
    int32_t rc;

    if (call == SC_PING_DATA) {
        rc = do_ping_data(args);
    } else if (call == SC_PING6) {
        rc = do_ping6(args);
    } else {
        rc = (int32_t)icmp_ping((uint32_t)args[0]);
    }
    return call_refused_end(rc);
}

/** Whether the handshake of `sock` has completed: ESTABLISHED, or
 * CLOSE_WAIT, since a peer's FIN does not undo the completed handshake. */
static int connect_established(struct socket *sock)
{
    return sock->tcb && (sock->tcb->state == TCP_ESTABLISHED || sock->tcb->state == TCP_CLOSE_WAIT);
}

/** The wait predicate of connect: true once the handshake has completed or
 * the connection has failed. */
static int connect_done(void *arg)
{
    struct socket *sock = (struct socket *)arg;
    return sock->tcb == NULL || connect_established(sock) || sock->tcb->state == TCP_CLOSED;
}

/** The error of a handshake that has ended with no connection, which SO_ERROR
 * then no longer gives, or -ECONNABORTED when SO_ERROR gave it before. The
 * socket has no connection from then on and may connect again, as Linux's
 * __inet_stream_connect disconnects it (net/ipv4/af_inet.c in 6.18). The caller
 * has the socket. */
static int32_t connect_failed(struct socket *sock)
{
    int32_t rc = sock->tcb->so_error != 0 ? -(int32_t)sock->tcb->so_error : -ECONNABORTED;

    tcp_unconnect(sock);
    sock->shutdown = 0;
    socket_publish(sock);
    return rc;
}

/**
 * Wait out the handshake of a blocking connect on the stream socket `sock`,
 * which the caller has, for at most its SO_SNDTIMEO, as Linux's
 * __inet_stream_connect waits.
 * Returns 0 once it is established, -EINPROGRESS when the time limit ends
 * the wait first, -EINTR on a signal, and for a handshake that ended the
 * error that ended it, which SO_ERROR then no longer gives, or -ECONNABORTED
 * when none was recorded, as Linux's __inet_stream_connect returns
 * sock_error: ECONNREFUSED for a reset, ETIMEDOUT, that of an ICMP error,
 * EHOSTUNREACH when the next hop did not answer among them, and ECONNRESET
 * for a sharer's shutdown in SYN_SENT.
 */
static int32_t connect_wait(struct socket *sock)
{
    int rc = socket_stream_wait(sock, connect_done, sock, socket_deadline(sock, 1));

    if (rc == -EAGAIN) {
        return -EINPROGRESS;
    }
    if (rc < 0) {
        return rc;
    }
    if (!sock->tcb) {
        rc = socket_dgram_error(sock);
        return rc != 0 ? rc : -ECONNABORTED;
    }
    return connect_established(sock) ? 0 : connect_failed(sock);
}

/** connect(2) on the stream socket `sock` to `ip`:`port`, as `do_connect`
 * describes it: with `nonblock` without the wait for the handshake, whose
 * failure the next connect then tells (`connect_failed`). The socket is the
 * call's but for the wait. */
static int32_t stream_connect(struct socket *sock, net_addr_t ip, uint16_t port, int nonblock)
{
    int32_t rc;

    socket_lock(sock);
    if (!sock->listening && sock->tcb && sock->tcb->open_failed) {
        rc = connect_failed(sock);
    } else if (sock->listening || sock->tcb) {
        rc = sock->tcb && sock->tcb->state == TCP_SYN_SENT ? -EALREADY : -EISCONN;
    } else {
        rc = tcp_connect(sock, ip, port);
        if (rc == 0) {
            rc = !nonblock ? connect_wait(sock) : connect_established(sock) ? 0 : -EINPROGRESS;
        }
    }
    socket_unlock(sock);
    return rc;
}

/** Wait predicate: a listening socket has a connection queued for accept, or
 * no longer listens. It is asked with no lock: `socket_tcp_dequeue` judges. */
static int accept_ready(void *arg)
{
    struct socket *sock = (struct socket *)arg;
    return !sock->listening || sock->accept_count != 0;
}

/**
 * Choose into `*from` the source of a datagram from `sock` to `dst`, as a
 * send chooses it: by the socket's address, the card SO_BINDTODEVICE names
 * and, for an IPv4 group, IP_MULTICAST_IF's (`net_addr_mcast4`), by the
 * routes of its namespace and its mark. Returns `net_addr_source`'s answer.
 * The caller is in a bracket.
 */
static int sock_source(const struct socket *sock, net_addr_t dst, net_addr_t *from)
{
    net_addr_t bound = sock->local_ip;
    int oif = sock->bound_device;

    net_addr_mcast4(sock, dst, &oif, &bound);
    return net_addr_source_in(sock->ns, sock->mark, bound, dst, oif, from);
}

/** Have the datagram socket `sock` let go of its peer, in a bracket, since an
 * arrival judges its sender by the three words. */
static void dgram_disconnect(struct socket *sock)
{
    uint32_t held = net_lock();

    sock->connected = 0;
    sock->remote_ip = sock->family == AF_INET6 ? net_addr6(ip6_any, 0) : net_addr4(0);
    sock->remote_port = 0;
    net_unlock(held);
}

/**
 * connect(2) on the ICMP datagram socket `sock`: record the peer of the
 * sockaddr at `sa_ptr`, of `addrlen` bytes, to which a send with no address
 * goes, and fix the socket's echo identifier, as Linux's ip4_datagram_connect
 * and ip6_datagram_connect do for a ping socket. The port is kept for
 * getpeername and means nothing else. AF_UNSPEC lets go of the peer. A
 * reply is taken from any host, as on Linux, whose ping_lookup matches the
 * identifier alone. Returns 0, -EINVAL for an address too short, -EAFNOSUPPORT
 * for one of another family, an IPv4-mapped one among them, -ENETUNREACH for
 * a loopback address the socket's namespace does not reach (`sock_reaches`),
 * the error of `net_addr_source` for one no route reaches, or -EFAULT.
 */
static int32_t connect_echo(struct socket *sock, uintptr_t sa_ptr, int addrlen)
{
    net_addr_t dst, from;
    uint16_t port, family;
    uint8_t sa[2];
    uint32_t held;
    int rc;

    if (addrlen < 2) {
        return -EINVAL;
    }
    if (copy_from_user(sa, (const void __user *)sa_ptr, 2) != 0) {
        return -EFAULT;
    }
    family = (uint16_t)((uint16_t)sa[0] | ((uint16_t)sa[1] << 8));
    if (family == 0) {
        dgram_disconnect(sock);
        return 0;
    }
    rc = inet_endpoint_in(sock, sa_ptr, addrlen, 0, &dst, &port);
    if (rc) {
        return rc;
    }
    if (dst.family != sock->family) {
        return -EAFNOSUPPORT;
    }
    if (!sock_reaches(sock, dst, 1)) {
        return -ENETUNREACH;
    }
    held = net_lock();
    rc = sock_source(sock, dst, &from);
    if (rc == 0) {
        sock->remote_ip = dst;
        sock->remote_port = port;
        sock->connected = 1;
    }
    net_unlock(held);
    if (rc < 0) {
        return rc;
    }
    raw_echo_hold(sock);
    return 0;
}

/**
 * connect(2): start the TCP handshake to the sockaddr. A blocking socket waits
 * it out (-EINTR on a signal, and the error that ended the handshake when it
 * fails, `connect_wait`); a non-blocking one returns 0 or -EINPROGRESS, and
 * the caller polls for the end. A datagram socket records its peer instead,
 * and a netlink socket has its one peer, the kernel, already. Returns 0 or
 * -errno.
 *
 * The descriptor is resolved before its argument is read, so that a call on
 * something that is not a socket reports that instead of whatever was wrong
 * with an address it was never going to use. A raw or packet socket
 * has no peer to connect to (-EOPNOTSUPP), but for an ICMP datagram socket,
 * which connects as a datagram socket does, as Linux's ping socket does
 * (`connect_echo`): a packet socket is bound to an
 * interface and sends to a hardware address each time, and the datagram path
 * would put it in the UDP port table, which its teardown never unbinds from.
 *
 * The family is read first and on its own, because a disconnect is a family
 * and nothing else: `connect(fd, &unspec, sizeof(sa_family_t))` is how a
 * program lets go of a peer, and requiring a whole address for it would leave
 * that program connected. Two bytes are enough for a disconnect and only for
 * a disconnect, and only a datagram socket has one to do, since a stream's
 * connection ends by closing it; any other family must give a whole address,
 * or the bytes past the family would be this function's stack.
 *
 * A datagram socket's connect records where it will send and whom it will
 * hear from; there is no handshake and nothing to wait for, and AF_UNSPEC
 * undoes it. Something must answer, so the socket needs a source port: the
 * same ephemeral bind a send before bind would take. The bind and the peer
 * are published together, under one hold of the network lock. A bind that
 * landed first would put the socket in the port table with no peer recorded,
 * and a datagram arriving in that interval would be admitted from anyone; a
 * reconnect that published a new port beside an old address would admit a
 * sender that is neither the old peer nor the new one.
 *
 * A stream socket that is already listening, connecting or connected keeps
 * its TCB (-EALREADY while the handshake is in progress, the error of one that
 * has failed, once, -EISCONN otherwise); a second `tcp_connect` would allocate
 * another and leak the first, whose stale delivery could reach a socket that
 * reused it. The error of `tcp_connect` is returned as it is: the refusal of a
 * closed port comes from the handshake, not from here, so turning a full pool
 * or a duplicate pairing into -ECONNREFUSED would report a local failure as the
 * peer's answer.
 *
 * In a network namespace other than the first, a socket reaches what the
 * namespace's own interfaces and routes do, and 127/8 and ::1 only while its
 * `lo` is up with the address (`socket_ns_reaches`); any other peer is
 * -ENETUNREACH.
 */
static int32_t do_connect(fd_entry_t *entry, uintptr_t sa_ptr, int addrlen)
{
    net_addr_t dst_ip;
    uint16_t dst_port;
    uint16_t family;
    uint8_t sa[SOCKADDR_MIN];
    int rc;

    if (!entry || entry->type != FD_TYPE_SOCKET || !entry->sock) {
        return not_a_socket(entry);
    }
    if (entry->sock->type == SOCK_RAW && raw_echo_port(entry->sock) < 0) {
        return -EOPNOTSUPP;
    }
    if (entry->sock->family == AF_NETLINK) {
        return 0;
    }
    if (entry->sock->family == AF_PACKET) {
        return -EOPNOTSUPP;
    }
    if (entry->sock->type == SOCK_RAW) {
        return connect_echo(entry->sock, sa_ptr, addrlen);
    }

    k_memset(sa, 0, sizeof(sa));
    if (addrlen < 2) {
        return -EINVAL;
    }
    if (copy_from_user(sa, (const void __user *)sa_ptr, 2) != 0) {
        return -EFAULT;
    }
    family = (uint16_t)((uint16_t)sa[0] | ((uint16_t)sa[1] << 8));
    if (family == 0) {
        if (entry->sock->type != SOCK_DGRAM)
            return -EAFNOSUPPORT;
        dgram_disconnect(entry->sock);
        return 0;
    }
    rc = inet_endpoint_in(entry->sock, sa_ptr, addrlen, 0, &dst_ip, &dst_port);
    if (rc)
        return rc;
    if (!sock_reaches(entry->sock, dst_ip, 1))
        return -ENETUNREACH;
    if (entry->sock->type == SOCK_DGRAM) {
        net_addr_t from;
        uint32_t held = net_lock();
        rc = sock_source(entry->sock, dst_ip, &from);
        if (rc < 0) {
            net_unlock(held);
            return rc;
        }
        if (!entry->sock->local_port && !udp_bind_ephemeral(entry->sock)) {
            net_unlock(held);
            return call_refused_as(-EAGAIN);
        }
        entry->sock->remote_ip = dst_ip;
        entry->sock->remote_port = dst_port;
        entry->sock->connected = 1;
        net_unlock(held);
        return 0;
    }
    if (entry->sock->type != SOCK_STREAM) {
        return -EOPNOTSUPP;
    }
    return stream_connect(entry->sock, dst_ip, dst_port,
                          entry->ofd && (entry->ofd->status_flags & OFD_NONBLOCK));
}

/** listen(2): mark a stream socket passive and open its LISTEN TCB, with a
 * queue of `backlog` connections and one, or give a listener's queue that
 * bound, as Linux's __inet_listen_sk does. Returns 0, -EOPNOTSUPP for a socket
 * that is not a stream, -EINVAL for one connected, or the error of
 * `tcp_listen`. */
static int32_t do_listen(fd_entry_t *entry, int backlog)
{
    struct socket *sock;
    int rc = -EINVAL;

    if (!entry || entry->type != FD_TYPE_SOCKET || !entry->sock) {
        return not_a_socket(entry);
    }
    sock = entry->sock;
    if (sock->type != SOCK_STREAM) {
        return -EOPNOTSUPP;
    }
    socket_lock(sock);
    if (sock->listening) {
        rc = 0;
    } else if (!sock->tcb) { /* another block would leak the one it has */
        rc = tcp_listen(sock, sock->local_port);
    }
    if (rc == 0) {
        socket_listen(sock, backlog);
    }
    socket_unlock(sock);
    return rc;
}

/**
 * accept(2) and accept4(2): dequeue a completed connection (blocking, or
 * -EAGAIN on a non-blocking listener), give a new descriptor for it the
 * creation flags `flags`, and report the peer address. A flag other than
 * SOCK_CLOEXEC and SOCK_NONBLOCK is EINVAL. A socket that is not a stream,
 * raw, datagram, packet or netlink, is EOPNOTSUPP, as Linux's
 * sock_no_accept answers for each (net/core/sock.c:3403-3407 in 6.12.115,
 * the accept of inet_dgram_ops and inet_sockraw_ops at
 * net/ipv4/af_inet.c:1094 and 1126, of inet6_dgram_ops at
 * net/ipv6/af_inet6.c:726, of inet6_sockraw_ops at net/ipv6/raw.c:1282, of
 * the packet ops at net/packet/af_packet.c:4835 and 4854, and of
 * netlink_ops at net/netlink/af_netlink.c:2813); a stream that is not
 * listening is EINVAL. A listener stopped by shutdown(2) while the call
 * waits fails it with EINVAL, as Linux's inet_csk_wait_for_connect ends once
 * the socket leaves TCP_LISTEN (net/ipv4/inet_connection_sock.c:631-633 in
 * 6.12.115).
 *
 * The descriptor is reserved before the connection is dequeued
 * (`socket_tcp_dequeue`), so a sharer that took the
 * connection or stopped the listener meanwhile sends the call back to wait
 * or fail, and a caller with none free leaves it queued, and gets its
 * socket only after the address is copied out: the copy can sleep, and a
 * thread sharing the table must find nothing it could use or close. A copy
 * that fails frees the slot and the connection, and so does an address
 * with no length pointer, which is EFAULT, as in Linux. The address is
 * truncated to the caller's declared length (`copy_sockaddr_to_user`). The
 * queued socket has the reference it was queued with (`socket_tcp_accept`),
 * which the new descriptor takes over, and gets its inode number here.
 */
static int32_t do_accept(fd_entry_t *entry, uintptr_t sa_ptr, uintptr_t salen_ptr, uint32_t flags)
{
    fd_entry_t *new_entry;
    struct socket *listen_sock;
    struct socket *conn_sock;
    int new_fd;
    uint64_t deadline;

    if (flags & ~(uint32_t)(SOCK_CLOEXEC | SOCK_NONBLOCK)) {
        return -EINVAL;
    }
    if (!entry || entry->type != FD_TYPE_SOCKET || !entry->sock) {
        return not_a_socket(entry);
    }
    listen_sock = entry->sock;
    if (listen_sock->type != SOCK_STREAM) {
        return -EOPNOTSUPP;
    }
    if (!listen_sock->listening) {
        return -EINVAL;
    }

    deadline = socket_deadline(listen_sock, 0);
    for (;;) {
        int rc;

        if (!listen_sock->listening) {
            return -EINVAL;
        }
        if (entry->ofd && (entry->ofd->status_flags & OFD_NONBLOCK) &&
            listen_sock->accept_count == 0) {
            return -EAGAIN;
        }
        rc = socket_wait(listen_sock, accept_ready, listen_sock, deadline);
        if (rc < 0) {
            return rc;
        }
        new_fd = fd_alloc(current_proc->fds);
        if (new_fd < 0) {
            return new_fd;
        }
        conn_sock = socket_tcp_dequeue(listen_sock);
        if (conn_sock) {
            break;
        }
        fd_free(current_proc->fds, new_fd);
    }
    socket_number(conn_sock);

    if ((sa_ptr && !salen_ptr) ||
        copy_sockaddr_to_user(sa_ptr, salen_ptr, conn_sock->remote_port, conn_sock->remote_ip,
                              conn_sock->family) != 0) {
        fd_free(current_proc->fds, new_fd);
        socket_unref(conn_sock);
        return -EFAULT;
    }
    new_entry = fd_slot(current_proc->fds, new_fd);
    new_entry->sock = conn_sock;
    new_entry->ofd->offset = 0;
    new_entry->flags = FD_FLAG_READ | FD_FLAG_WRITE;
    sock_fd_flags(new_entry, flags);
    new_entry->type = FD_TYPE_SOCKET;
    fd_install(current_proc->fds, new_fd);
    return new_fd;
}

/** send(2): write to the socket's connected peer. On a stream that is the
 * connection's; any other socket sends as sendto(2) with no address does,
 * which is what POSIX makes send, and what glibc's DNS resolver uses on a
 * connected UDP socket through subcall 9. A stream blocks for room in its
 * send ring unless MSG_DONTWAIT or O_NONBLOCK is set, and sends what it can
 * read of the buffer (`socket_tcp_send`). Returns the bytes sent or -errno. */
static int32_t do_send(fd_entry_t *entry, uintptr_t buf_ptr, int len, int flags)
{
    if (len < 0 || !user_access_ok(buf_ptr, (uint32_t)len)) {
        return -EFAULT;
    }

    if (!entry || entry->type != FD_TYPE_SOCKET || !entry->sock) {
        return not_a_socket(entry);
    }
    return entry->sock->type == SOCK_STREAM ? stream_send(entry, buf_ptr, len, flags)
                                            : do_sendto(entry, buf_ptr, len, flags, 0, 0);
}

/**
 * recv(2): read from a connected stream socket, or one message from a
 * datagram socket. Honors MSG_PEEK, MSG_DONTWAIT and O_NONBLOCK, on a stream
 * MSG_WAITALL (`stream_recv`), and on a datagram socket MSG_TRUNC, which
 * answers the datagram's whole length.
 * Returns the bytes received or -errno, -EOPNOTSUPP for the query
 * descriptor, which takes only ioctls.
 *
 * A datagram or raw socket reads one message with no sender reported, which is
 * what `recv` is: `recvfrom` without the address. Failing it here would leave
 * one of the four ways of reading a socket disagreeing with the other three
 * about whether the same queued datagram exists. A stream's buffer is checked
 * only to end in user space and is reached a queued buffer at a time
 * (`stream_recv`); a datagram's is checked and brought in whole
 * (`user_buffer_ok`) before the datagram is taken.
 */
static int32_t do_recv(fd_entry_t *entry, uintptr_t buf_ptr, int len, int flags)
{
    struct kernel_iovec one;
    int32_t rc, whole = 0;

    if (len < 0 || !user_span_ok(buf_ptr, (uint32_t)len)) {
        return -EFAULT;
    }

    if (!entry || entry->type != FD_TYPE_SOCKET || !entry->sock) {
        return not_a_socket(entry);
    }
    if (sock_is_query(entry->sock)) {
        return -EOPNOTSUPP;
    }
    if (entry->sock->type == SOCK_STREAM) {
        return stream_recv(entry, buf_ptr, len, flags);
    }
    if (!user_buffer_ok(buf_ptr, (uint32_t)len, 1)) {
        return -EFAULT;
    }
    one.iov_base = buf_ptr;
    one.iov_len = (unsigned long)(uint32_t)len;
    rc = readv_dgram(entry, &one, 1, 0, 0, flags, &whole);
    return rc >= 0 && (flags & MSG_TRUNC) ? whole : rc;
}

/** `a` with the scope of the card a stream socket `sock` is bound to, when
 * it is an IPv6 address of a link's scope: a bound connection is on that
 * card's link whatever scope it connected with, as Linux reports it. */
static net_addr_t stream_scoped(const struct socket *sock, net_addr_t a)
{
    if (sock->type == SOCK_STREAM && sock->bound_device && a.family == AF_INET6 && a.scope) {
        a.scope = (uint32_t)sock->bound_device;
    }
    return a;
}

/**
 * Report the local address: a TCP control block's, else the address the
 * socket bound, except that a connected datagram socket bound to any address
 * reports the one its datagrams leave from, as Linux does. Packet sockets
 * report their binding's interface; an unbound socket or an all-interface
 * binding has index zero and no MAC. A netlink socket reports its own
 * sockaddr_nl. Unlike accept and recvfrom, which take a null address as no
 * address to report (`copy_sockaddr_to_user`), getsockname needs both
 * pointers, and is -EFAULT without them. Returns 0 or -errno, -EOPNOTSUPP for
 * a raw socket but an ICMP datagram socket, which reports its address as a
 * datagram socket does and its echo identifier as the port once a bind,
 * send or connect has fixed it, 0 before (`raw_echo_port`), as Linux does.
 */
static int32_t do_getsockname(fd_entry_t *entry, uintptr_t sa_ptr, uintptr_t salen_ptr)
{
    net_addr_t local_ip;
    uint16_t local_port;

    if (!entry || entry->type != FD_TYPE_SOCKET || !entry->sock) {
        return not_a_socket(entry);
    }
    local_port = entry->sock->local_port;
    if (entry->sock->type == SOCK_RAW) {
        int echo = raw_echo_port(entry->sock);

        if (echo < 0) {
            return -EOPNOTSUPP;
        }
        local_port = (uint16_t)echo;
    }
    if (!sa_ptr || !salen_ptr) {
        return -EFAULT;
    }
    if (entry->sock->family == AF_NETLINK) {
        uint8_t nl[SOCKADDR_NL_LEN];

        netlink_name(entry->sock, nl);
        return netlink_addr_to_user(nl, sa_ptr, salen_ptr);
    }
    if (entry->sock->family == AF_PACKET) {
        uint8_t sll[SOCKADDR_LL_LEN];
        uint32_t caller_len, copy_len, flags;
        int ifindex = packet_ifindex(entry->sock);
        const struct netdev *nd;

        if (copy_from_user(&caller_len, (const void __user *)salen_ptr, sizeof(caller_len)) != 0) {
            return -EFAULT;
        }
        k_memset(sll, 0, sizeof(sll));
        sll[0] = (uint8_t)(AF_PACKET & 0xff);
        sll[1] = (uint8_t)((AF_PACKET >> 8) & 0xff);
        sll[SOCKADDR_LL_PROTOCOL] = (uint8_t)((entry->sock->protocol >> 8) & 0xff);
        sll[SOCKADDR_LL_PROTOCOL + 1] = (uint8_t)(entry->sock->protocol & 0xff);
        SC_WLE32(sll + SOCKADDR_LL_IFINDEX, (uint32_t)ifindex);
        flags = net_enter();
        nd = socket_iface6(entry->sock, ifindex);
        if (nd) {
            sll[SOCKADDR_LL_HATYPE] = (uint8_t)(NETDEV_TYPE(nd) & 0xff);
            sll[SOCKADDR_LL_HATYPE + 1] = (uint8_t)(NETDEV_TYPE(nd) >> 8);
            sll[SOCKADDR_LL_HALEN] = (uint8_t)NETDEV_ADDR_LEN(nd);
            k_memcpy(sll + SOCKADDR_LL_ADDR, nd->mac, 6);
        }
        net_unlock(flags);
        copy_len = caller_len < (uint32_t)SOCKADDR_LL_LEN ? caller_len : (uint32_t)SOCKADDR_LL_LEN;
        if (copy_len > 0 && copy_to_user((void __user *)sa_ptr, sll, copy_len) != 0) {
            return -EFAULT;
        }
        caller_len = (uint32_t)SOCKADDR_LL_LEN; /* the true length, as Linux reports */
        if (copy_to_user((void __user *)salen_ptr, &caller_len, sizeof(caller_len)) != 0) {
            return -EFAULT;
        }
        return 0;
    }
    if (entry->sock->type == SOCK_STREAM) {
        socket_lock(entry->sock);
        local_ip = entry->sock->tcb ? entry->sock->tcb->local_ip : entry->sock->local_ip;
        local_port = entry->sock->local_port;
        socket_unlock(entry->sock);
    } else if (net_addr_any(entry->sock->local_ip) && entry->sock->connected) {
        uint32_t flags = net_enter();
        int rc = sock_source(entry->sock, entry->sock->remote_ip, &local_ip);

        net_unlock(flags);
        if (rc < 0) {
            return rc;
        }
    } else {
        local_ip = entry->sock->local_ip;
    }
    return copy_sockaddr_to_user(sa_ptr, salen_ptr, local_port,
                                 stream_scoped(entry->sock, local_ip), entry->sock->family);
}

/** getpeername: the connected peer's address (an established stream socket
 * or a datagram socket that connect(2) gave a peer). A stream has a peer
 * once its handshake completes, and not as a listener, in SYN_SENT or once
 * closed; a datagram socket has one, with no handshake, once connected, and a
 * netlink socket's is the kernel. Returns 0, -ENOTCONN with no peer, -EFAULT
 * without both pointers, or -EOPNOTSUPP for a raw socket but a connected
 * ICMP datagram socket, which reports its peer as a datagram socket does. */
static int32_t do_getpeername(fd_entry_t *entry, uintptr_t sa_ptr, uintptr_t salen_ptr)
{
    struct socket *sock;
    net_addr_t peer;
    uint16_t port;
    int connected;

    if (!entry || entry->type != FD_TYPE_SOCKET || !entry->sock) {
        return not_a_socket(entry);
    }
    sock = entry->sock;
    if (sock->type == SOCK_RAW && raw_echo_port(sock) < 0) {
        return -EOPNOTSUPP;
    }
    if (sock->family == AF_NETLINK) {
        uint8_t nl[SOCKADDR_NL_LEN];

        if (!sa_ptr || !salen_ptr) {
            return -EFAULT;
        }
        k_memset(nl, 0, sizeof(nl));
        nl[0] = (uint8_t)AF_NETLINK; /* the kernel, port id 0 */
        return netlink_addr_to_user(nl, sa_ptr, salen_ptr);
    }
    socket_lock(sock);
    connected = sock->type == SOCK_DGRAM || sock->type == SOCK_RAW ? sock->connected
                                                                   : tcp_is_connected(sock);
    peer = stream_scoped(sock, sock->remote_ip);
    port = sock->remote_port;
    socket_unlock(sock);
    if (!connected) {
        return -ENOTCONN;
    }
    if (!sa_ptr || !salen_ptr) {
        return -EFAULT;
    }
    return copy_sockaddr_to_user(sa_ptr, salen_ptr, port, peer, sock->family);
}

/* The `how` of shutdown(2), Linux's values. */
#define SHUT_RD 0

#define SHUT_WR 1

#define SHUT_RDWR 2

/**
 * shutdown(how): SHUT_RD(0)/SHUT_WR(1)/SHUT_RDWR(2), as Linux's
 * inet_shutdown. A stream is judged by `tcp_shutdown`. SHUT_WR closes the
 * sending half: the FIN goes after the queued data, a later send is EPIPE,
 * and the peer's data and FIN still reach the reader, as `nc` needs when it
 * has sent its input and reads the answer. SHUT_RD closes the receiving
 * half: a read gives the bytes buffered and then the end of input without
 * waiting, and poll reports POLLIN and POLLRDHUP; data past rcv_nxt once
 * this side's FIN has gone ends the connection with a reset. SHUT_RDWR does
 * both. The socket keeps its connection until its close. A connection still
 * in SYN_SENT is disconnected and records ECONNRESET, a listener shut for
 * receiving stops listening, and a stream with no block takes the flags and
 * is ENOTCONN. A UDP socket and a raw IPv4 or IPv6 socket, ICMP
 * datagram sockets among them, take the flags, which end a blocking receive
 * with 0 and show in poll, and the call is ENOTCONN when the socket has no
 * peer, as Linux's TCP_CLOSE case (net/ipv4/af_inet.c:915-924 in 6.12.115),
 * since inet_sockraw_ops and inet6_sockraw_ops shut down with inet_shutdown
 * (net/ipv4/af_inet.c:1132, net/ipv6/raw.c:1288). A packet or netlink
 * socket is EOPNOTSUPP, as their sock_no_shutdown answers. Returns 0,
 * -EINVAL for another `how`, -ENOTCONN or -EOPNOTSUPP.
 *
 * Every waiter is woken to judge the socket again, after a failure too, as
 * Linux calls sk_state_change whatever the outcome: a sharer asleep in
 * `recv`, `send`, `connect` or `accept`, and a poller.
 */
static int32_t do_shutdown(fd_entry_t *entry, int how)
{
    struct socket *sock;
    int rc;

    if (!entry || entry->type != FD_TYPE_SOCKET || !entry->sock) {
        return not_a_socket(entry);
    }
    sock = entry->sock;
    if (sock->family == AF_PACKET || sock->family == AF_NETLINK) {
        return -EOPNOTSUPP;
    }
    if (how < SHUT_RD || how > SHUT_RDWR) {
        return -EINVAL;
    }
    if (sock->type == SOCK_STREAM) {
        socket_lock(sock);
        rc = tcp_shutdown(sock, how != SHUT_WR, how != SHUT_RD);
        socket_unlock(sock);
    } else {
        uint32_t held = net_lock();

        sock->shutdown |=
            (how != SHUT_WR ? SOCK_RCV_SHUTDOWN : 0) | (how != SHUT_RD ? SOCK_SEND_SHUTDOWN : 0);
        net_unlock(held);
        rc = sock->connected ? 0 : -ENOTCONN;
    }
    wq_wake(&sock->waiters, WQ_ALL | WQ_TELL(0));
    return rc;
}

/* The options of SOL_SOCKET, by Linux's numbers (asm-generic/socket.h);
 * SO_RCVTIMEO, SO_SNDTIMEO and the timestamps are in syscall_internal.h.
 * SO_GET_FILTER, which getsockopt reads, has SO_ATTACH_FILTER's number, and
 * SO_DETACH_BPF has SO_DETACH_FILTER's. */
#define SOL_SOCKET        1
#define SO_DEBUG          1
#define SO_REUSEADDR      2
#define SO_TYPE           3
#define SO_ERROR          4
#define SO_BROADCAST      6
#define SO_SNDBUF         7
#define SO_RCVBUF         8
#define SO_KEEPALIVE      9
#define SO_OOBINLINE      10
#define SO_PRIORITY       12
#define SO_LINGER         13
#define SO_BSDCOMPAT      14
#define SO_REUSEPORT      15
#define SO_PASSCRED       16
#define SO_PEERCRED       17
#define SO_RCVLOWAT       18
#define SO_SNDLOWAT       19
#define SO_BINDTODEVICE   25
#define SO_ATTACH_FILTER  26
#define SO_DETACH_FILTER  27
#define SO_GET_FILTER     SO_ATTACH_FILTER
#define SO_ACCEPTCONN     30
#define SO_SNDBUFFORCE    32
#define SO_RCVBUFFORCE    33
#define SO_MARK           36
#define SO_PROTOCOL       38
#define SO_DOMAIN         39
#define SO_RXQ_OVFL       40
#define SO_LOCK_FILTER    44
#define SO_BPF_EXTENSIONS 48
#define SO_ATTACH_BPF     50
#define SO_COOKIE         57
#define SO_PEERGROUPS     59
#define SO_PEERPIDFD      77
#define SO_BINDTOIFINDEX  62

#define IFNAMSIZ 16

#define SCM_RIGHTS      1
#define SCM_CREDENTIALS 2

/* Linux's SKF_AD_MAX, which SO_BPF_EXTENSIONS reads: the ancillary loads of
 * a socket filter are those of Linux (sockfilter.h). */
#define SOCK_FILTER_EXTENSIONS 64

/* What SO_PEERCRED gives on a socket of the network: no process, and the
 * overflow user and group, as Linux's cred_to_ucred gives for no
 * credentials. */
#define PEERCRED_NOBODY 65534

#define SOCK_RX_TSALL (SOCK_RX_TSTAMP | SOCK_RX_TSTAMPNS | SOCK_RX_TSNEW)

/* The options of IPPROTO_TCP a stream keeps, by Linux's numbers. */
#define IPPROTO_TCP      6
#define TCP_NODELAY      1
#define TCP_MAXSEG       2
#define TCP_CORK         3
#define TCP_KEEPIDLE     4
#define TCP_KEEPINTVL    5
#define TCP_KEEPCNT      6
#define TCP_DEFER_ACCEPT 9
#define TCP_INFO         11
#define TCP_QUICKACK     12
#define TCP_USER_TIMEOUT 18

/* Linux's TCP_MSS_DEFAULT, what TCP_MAXSEG reads before a connection has
 * agreed its own. */
#define TCP_MSS_UNAGREED 536

/* Linux's TCP_TIMEOUT_INIT and TCP_RTO_MAX in seconds, the first and the
 * longest wait between SYN-ACKs, by which TCP_DEFER_ACCEPT's seconds become
 * a count of retransmissions and back. */
#define DEFER_TIMEOUT_INIT 1
#define DEFER_RTO_MAX      120

/** The count of SYN-ACK retransmissions, at most 255, whose waits first
 * span `secs` seconds, 0 for none or fewer than one, as Linux's
 * secs_to_retrans gives it. */
static uint8_t defer_secs_to_retrans(int secs)
{
    int timeout = DEFER_TIMEOUT_INIT, period = DEFER_TIMEOUT_INIT;
    uint8_t n = 0;

    if (secs > 0) {
        n = 1;
        while (secs > period && n < 255) {
            n++;
            timeout = timeout * 2 > DEFER_RTO_MAX ? DEFER_RTO_MAX : timeout * 2;
            period += timeout;
        }
    }
    return n;
}

/** The seconds that `n` SYN-ACK retransmissions span, as Linux's
 * retrans_to_secs gives TCP_DEFER_ACCEPT back. */
static int defer_retrans_to_secs(uint8_t n)
{
    int timeout = DEFER_TIMEOUT_INIT, period = 0;

    if (n > 0) {
        period = timeout;
        while (--n) {
            timeout = timeout * 2 > DEFER_RTO_MAX ? DEFER_RTO_MAX : timeout * 2;
            period += timeout;
        }
    }
    return period;
}

/** The SOCK_F_* bit (socket.h) that the flag `optname` of `level` keeps,
 * or 0 for an option that is not one of them. */
static uint16_t sock_flag_bit(int level, int optname)
{
    if (level == IPPROTO_TCP) {
        return optname == TCP_NODELAY ? SOCK_F_NODELAY : optname == TCP_CORK ? SOCK_F_CORK : 0;
    }
    switch (optname) {
    case SO_DEBUG:
        return SOCK_F_DEBUG;
    case SO_OOBINLINE:
        return SOCK_F_OOBINLINE;
    case SO_PASSCRED:
        return SOCK_F_PASSCRED;
    case SO_RXQ_OVFL:
        return SOCK_F_RXQ_OVFL;
    case SO_REUSEPORT:
        return SOCK_F_REUSEPORT;
    default:
        return 0;
    }
}

/**
 * setsockopt at IPPROTO_TCP on the stream socket `sock`, with `val` its int,
 * by Linux's bounds: TCP_NODELAY, which on sends everything queued
 * (`tcp_push`); TCP_CORK, whose end sends what it held, past Nagle's
 * algorithm when TCP_NODELAY is on; TCP_KEEPIDLE and TCP_KEEPINTVL 1 to
 * 32767 seconds, TCP_KEEPCNT 1 to 127, and TCP_USER_TIMEOUT any count of
 * milliseconds not negative, 0 for none, which the connection's timers read
 * as they run (tcp.h); TCP_QUICKACK, any value, which acts at once
 * (`tcp_quickack_set`); and TCP_DEFER_ACCEPT, any count of seconds, kept as
 * Linux keeps it (`defer_secs_to_retrans`) and read back, though `accept`
 * does not wait for data. Returns 0, -EINVAL for a value shorter than an
 * int or out of range, or -ENOPROTOOPT for another option, TCP_MAXSEG among
 * them, which is read and not set here.
 */
static int32_t tcp_option_set(struct socket *sock, int optname, int optlen, int val)
{
    int most = TCP_KEEPINTVL_MAX;
    uint16_t bit = sock_flag_bit(IPPROTO_TCP, optname);

    if (optname != TCP_NODELAY && optname != TCP_CORK && optname != TCP_KEEPIDLE &&
        optname != TCP_KEEPINTVL && optname != TCP_KEEPCNT && optname != TCP_QUICKACK &&
        optname != TCP_USER_TIMEOUT && optname != TCP_DEFER_ACCEPT) {
        return -ENOPROTOOPT;
    }
    if (optlen < (int)sizeof(int)) {
        return -EINVAL;
    }
    if (bit) {
        sock->sockflags = (uint16_t)(val ? sock->sockflags | bit : sock->sockflags & ~bit);
        if (optname == TCP_NODELAY ? val != 0 : val == 0) {
            tcp_push(sock, (sock->sockflags & SOCK_F_NODELAY) != 0);
        }
        return 0;
    }
    if (optname == TCP_KEEPCNT) {
        most = TCP_KEEPCNT_MAX;
    } else if (optname == TCP_KEEPIDLE) {
        most = TCP_KEEPIDLE_MAX;
    }
    if (optname == TCP_QUICKACK) {
        tcp_quickack_set(sock, val);
        return 0;
    }
    if (optname == TCP_DEFER_ACCEPT) {
        sock->defer_accept = defer_secs_to_retrans(val);
        return 0;
    }
    if (optname == TCP_USER_TIMEOUT) {
        if (val < 0) {
            return -EINVAL;
        }
        sock->user_timeout = (uint32_t)val;
        return 0;
    }
    if (val < 1 || val > most) {
        return -EINVAL;
    }
    if (optname == TCP_KEEPIDLE) {
        sock->keepidle = val;
    } else if (optname == TCP_KEEPINTVL) {
        sock->keepintvl = val;
    } else {
        sock->keepcnt = val;
    }
    tcp_keepalive_changed(sock);
    return 0;
}

/**
 * The int option `optname` of IPPROTO_TCP of the stream socket `sock` as
 * getsockopt reads it, into `*val`: TCP_NODELAY and TCP_CORK as set; a
 * keepalive value as the socket set it, else the /proc/sys default it
 * takes; TCP_QUICKACK as the connection's mode gives it
 * (`tcp_quickack_get`); TCP_USER_TIMEOUT as set; TCP_DEFER_ACCEPT in
 * seconds as Linux rounds them (`defer_retrans_to_secs`); and TCP_MAXSEG the
 * connection's MSS, or Linux's 536 before it has one. Returns 0, or
 * -ENOPROTOOPT for an option that is not one of these.
 */
static int32_t tcp_option_get(const struct socket *sock, int optname, int *val)
{
    switch (optname) {
    case TCP_NODELAY:
    case TCP_CORK:
        *val = (sock->sockflags & sock_flag_bit(IPPROTO_TCP, optname)) != 0;
        return 0;
    case TCP_KEEPIDLE:
        *val = sock->keepidle ? sock->keepidle : tcp_keepalive_time;
        return 0;
    case TCP_KEEPINTVL:
        *val = sock->keepintvl ? sock->keepintvl : tcp_keepalive_intvl;
        return 0;
    case TCP_KEEPCNT:
        *val = sock->keepcnt ? sock->keepcnt : tcp_keepalive_probes;
        return 0;
    case TCP_QUICKACK:
        *val = tcp_quickack_get(sock);
        return 0;
    case TCP_USER_TIMEOUT:
        *val = (int)sock->user_timeout;
        return 0;
    case TCP_DEFER_ACCEPT:
        *val = defer_retrans_to_secs(sock->defer_accept);
        return 0;
    case TCP_MAXSEG:
        *val = sock->tcb && sock->tcb->snd_mss ? sock->tcb->snd_mss : TCP_MSS_UNAGREED;
        return 0;
    default:
        return -ENOPROTOOPT;
    }
}

/**
 * Join or leave, as `join` says, the group of the struct ipv6_mreq of
 * `optlen` bytes at `optval_ptr` for the AF_INET6 socket `sock`
 * (IPV6_JOIN_GROUP, IPV6_LEAVE_GROUP). A join names its interface, or with
 * index 0 takes the one the group's route takes; a leave with index 0 takes
 * the first membership of the group on any interface. Returns 0, -EINVAL
 * for a value shorter than the structure or an address that is no group,
 * -EPROTO on a stream socket, -EFAULT, -ENODEV for an interface the socket
 * may not name (`socket_iface6`) or no route in the socket's network
 * namespace, -EADDRINUSE for a group the
 * socket has joined there, -EADDRNOTAVAIL for a leave of one it has not,
 * -ENOBUFS past SOCK_GROUPS6 memberships or the interface's groups, or the
 * -ENOMEM of `call_refused_end` with no memory for the interface's list.
 */
static int32_t group6_change(struct socket *sock, int join, uintptr_t optval_ptr, int optlen)
{
    uint8_t mreq[IPV6_MREQ_LEN], via[16];
    struct netdev *nd;
    uint32_t flags;
    int ifindex, i, r = 0;

    if (optlen < IPV6_MREQ_LEN) {
        return -EINVAL;
    }
    if (sock->type == SOCK_STREAM) {
        return -EPROTO;
    }
    if (!optval_ptr || copy_from_user(mreq, (const void __user *)optval_ptr, sizeof(mreq)) != 0) {
        return -EFAULT;
    }
    if (!ip6_is_multicast(mreq)) {
        return -EINVAL;
    }
    ifindex = (int)SC_LE32(mreq + 16);
    flags = net_lock();
    for (i = 0; i < sock->ngroups6; i++) {
        if (ip6_equal(sock->groups6[i].group, mreq) &&
            (ifindex == 0 || sock->groups6[i].ifindex == ifindex)) {
            break;
        }
    }
    if (!join) {
        if (i == sock->ngroups6) {
            r = -EADDRNOTAVAIL;
        } else {
            nd = socket_iface6(sock, sock->groups6[i].ifindex);
            if (nd) {
                netdev_leave6(nd, mreq);
            }
            sock->groups6[i] = sock->groups6[--sock->ngroups6];
        }
    } else if (i < sock->ngroups6) {
        r = -EADDRINUSE;
    } else if (sock->ngroups6 == SOCK_GROUPS6) {
        r = -ENOBUFS;
    } else {
        if (ifindex) {
            nd = socket_iface6(sock, ifindex);
        } else {
            const struct netns *was = ip_ns;

            ip_ns = sock->ns;
            nd = ip6_route_find(mreq, 0, via);
            ip_ns = was;
        }
        r = nd ? netdev_join6(nd, mreq) : -ENODEV;
        if (r == 0) {
            k_memcpy(sock->groups6[sock->ngroups6].group, mreq, 16);
            sock->groups6[sock->ngroups6].ifindex = nd->index;
            sock->ngroups6++;
        } else if (r == -ENOSPC) {
            r = -ENOBUFS;
        }
    }
    net_unlock(flags);
    return call_refused_end(r);
}

/** Whether `optname` is an option of SOL_IPV6 that `ipv6_set` keeps. */
static int ipv6_option_known(int optname)
{
    switch (optname) {
    case IPV6_UNICAST_HOPS:
    case IPV6_MULTICAST_IF:
    case IPV6_MULTICAST_HOPS:
    case IPV6_MULTICAST_LOOP:
    case IPV6_JOIN_GROUP:
    case IPV6_LEAVE_GROUP:
    case IPV6_RECVERR:
    case IPV6_RECVPKTINFO:
    case IPV6_RECVHOPLIMIT:
    case IPV6_RECVTCLASS:
    case IPV6_TCLASS:
    case IPV6_CHECKSUM:
        return 1;
    default:
        return 0;
    }
}

/** Whether UDP, a raw ICMP socket or an ICMP datagram socket can queue
 * errors from the address family of `bit`. */
static int recverr_supported(const struct socket *sock, uint8_t bit)
{
    return sock->type == SOCK_DGRAM ||
           (sock->type == SOCK_RAW && (bit == SOCK_ERR_V4 ? sock->protocol == IPPROTO_ICMP
                                                          : sock->protocol == IPPROTO_ICMPV6));
}

/** Set one family's receive-error flag under the network lock, or return
 * -ENOPROTOOPT. Clearing it discards the queued errors, as on Linux. */
static int32_t recverr_set(struct socket *sock, uint8_t bit, int val)
{
    uint32_t held;

    if (!recverr_supported(sock, bit)) {
        return -ENOPROTOOPT;
    }
    held = net_lock();
    if (val) {
        sock->recverr |= bit;
    } else {
        sock->recverr &= (uint8_t)~bit;
        sock_dgq_flush(&sock->errq);
    }
    net_unlock(held);
    return 0;
}

/** The SOCK_RX_* bit of the IPV6_RECV* option `optname`, or 0. */
static uint8_t ipv6_rx_bit(int optname)
{
    switch (optname) {
    case IPV6_RECVPKTINFO:
        return SOCK_RX_PKTINFO;
    case IPV6_RECVHOPLIMIT:
        return SOCK_RX_HOPLIMIT;
    case IPV6_RECVTCLASS:
        return SOCK_RX_TCLASS;
    default:
        return 0;
    }
}

/** Whether `sock` may name the interface of index `ifindex` now. */
static int sock_has_iface6(const struct socket *sock, int ifindex)
{
    uint32_t flags = net_enter();
    int has = socket_iface6(sock, ifindex) != NULL;

    net_unlock(flags);
    return has;
}

/**
 * setsockopt at SOL_IPV6 of an option `ipv6_option_known` names, on the
 * AF_INET6 socket `sock`, with `val` the int at `optval_ptr` when `optlen`
 * holds one. The hop limits and the class take -1 to 255, -1 for the
 * default (64 or the routers', 1, and 0); the loop 0 or 1; the multicast
 * interface an index the socket may name (`socket_iface6`), or 0, and when
 * the socket is bound to an interface, that one. IPV6_CHECKSUM, on a raw
 * socket, takes the even offset of the checksum in its messages, or -1 for
 * none; an ICMPv6 one's is not the caller's to choose. Returns 0, -EINVAL for
 * a value shorter than an int or out of range, -ENODEV for an interface the
 * socket may not name, -ENOPROTOOPT for IPV6_CHECKSUM on another socket, or
 * the errors of `group6_change`.
 */
static int32_t ipv6_set(struct socket *sock, int optname, uintptr_t optval_ptr, int optlen, int val)
{
    int whole = optlen >= (int)sizeof(int);

    if (optname == IPV6_JOIN_GROUP || optname == IPV6_LEAVE_GROUP) {
        return group6_change(sock, optname == IPV6_JOIN_GROUP, optval_ptr, optlen);
    }
    if (!whole) {
        return -EINVAL;
    }
    switch (optname) {
    case IPV6_UNICAST_HOPS:
    case IPV6_MULTICAST_HOPS:
    case IPV6_TCLASS:
        if (val < -1 || val > 255) {
            return -EINVAL;
        }
        if (optname == IPV6_UNICAST_HOPS) {
            sock->hops6 = (int16_t)val;
        } else if (optname == IPV6_MULTICAST_HOPS) {
            sock->mhops6 = (int16_t)(val < 0 ? 1 : val);
        } else {
            sock->tclass6 = (int16_t)(val < 0 ? 0 : val);
        }
        return 0;
    case IPV6_MULTICAST_LOOP:
        if (val != 0 && val != 1) {
            return -EINVAL;
        }
        sock->mloop6 = (uint8_t)val;
        return 0;
    case IPV6_MULTICAST_IF:
        if (val != 0 && !sock_has_iface6(sock, val)) {
            return -ENODEV;
        }
        if (val != 0 && sock->bound_device && val != sock->bound_device) {
            return -EINVAL;
        }
        sock->mif6 = val;
        return 0;
    case IPV6_RECVERR:
        return recverr_set(sock, SOCK_ERR_V6, val);
    case IPV6_CHECKSUM:
        if (sock->type != SOCK_RAW) {
            return -ENOPROTOOPT;
        }
        if (sock->protocol == IPPROTO_ICMPV6 || (val > 0 && (val & 1))) {
            return -EINVAL;
        }
        sock->csum6 = val < 0 ? -1 : val;
        return 0;
    default:
        if (val) {
            sock->rxopt |= ipv6_rx_bit(optname);
        } else {
            sock->rxopt &= (uint8_t)~ipv6_rx_bit(optname);
        }
        return 0;
    }
}

/** The value getsockopt reports for the option `optname` of SOL_IPV6,
 * which `ipv6_option_known` names, on the AF_INET6 socket `sock`, into
 * `*val`. Returns 0, or -ENOPROTOOPT for a join or a leave, which are set
 * and not read, or for IPV6_CHECKSUM on a socket that is not raw. */
static int32_t ipv6_get(const struct socket *sock, int optname, int *val)
{
    switch (optname) {
    case IPV6_UNICAST_HOPS:
        *val = sock->hops6 >= 0 ? sock->hops6 : IP6_HOP_LIMIT_DEFAULT;
        return 0;
    case IPV6_MULTICAST_HOPS:
        *val = sock->mhops6;
        return 0;
    case IPV6_TCLASS:
        *val = sock->tclass6;
        return 0;
    case IPV6_MULTICAST_LOOP:
        *val = sock->mloop6;
        return 0;
    case IPV6_MULTICAST_IF:
        *val = sock->mif6;
        return 0;
    case IPV6_CHECKSUM:
        if (sock->type != SOCK_RAW) {
            return -ENOPROTOOPT;
        }
        *val = sock->protocol == IPPROTO_ICMPV6 ? 2 : sock->csum6;
        return 0;
    case IPV6_RECVERR:
        if (!recverr_supported(sock, SOCK_ERR_V6)) {
            return -ENOPROTOOPT;
        }
        *val = (sock->recverr & SOCK_ERR_V6) != 0;
        return 0;
    case IPV6_RECVPKTINFO:
    case IPV6_RECVHOPLIMIT:
    case IPV6_RECVTCLASS:
        *val = (sock->rxopt & ipv6_rx_bit(optname)) != 0;
        return 0;
    default:
        return -ENOPROTOOPT;
    }
}

/**
 * setsockopt(SOL_ICMPV6, ICMP6_FILTER) on `sock`: the first `optlen` bytes
 * of the 32 of a struct icmp6_filter at `optval_ptr` replace the filter's,
 * as `raw_set_filter6` says. Returns 0, -ENOPROTOOPT on a socket that is
 * not an AF_INET6 raw one, -EOPNOTSUPP on one of IPPROTO_RAW, -EINVAL for
 * a negative length, or -EFAULT.
 */
static int32_t icmp6_filter_set(struct socket *sock, uintptr_t optval_ptr, int optlen)
{
    uint8_t filter[RAW_FILTER6_LEN];
    uint32_t take;

    if (sock->type != SOCK_RAW || sock->family != AF_INET6) {
        return -ENOPROTOOPT;
    }
    if (sock->protocol != IPPROTO_ICMPV6) {
        return -EOPNOTSUPP;
    }
    if (optlen < 0) {
        return -EINVAL;
    }
    take = (uint32_t)optlen < sizeof(filter) ? (uint32_t)optlen : (uint32_t)sizeof(filter);
    if (take > 0 &&
        (!optval_ptr || copy_from_user(filter, (const void __user *)optval_ptr, take) != 0)) {
        return -EFAULT;
    }
    return raw_set_filter6(sock, filter, take) == 0 ? 0 : -ENOPROTOOPT;
}

/** getsockopt(SOL_ICMPV6, ICMP6_FILTER): the filter, cut to the caller's
 * length, which is written back. Returns 0, the errors of
 * `icmp6_filter_set` but -EFAULT for a null pointer, or -EINVAL for a
 * negative length. */
static int32_t icmp6_filter_get(struct socket *sock, uintptr_t optval_ptr, uintptr_t optlen_ptr)
{
    uint8_t filter[RAW_FILTER6_LEN];
    int32_t olen;

    if (sock->type != SOCK_RAW || sock->family != AF_INET6) {
        return -ENOPROTOOPT;
    }
    if (sock->protocol != IPPROTO_ICMPV6) {
        return -EOPNOTSUPP;
    }
    if (!optval_ptr || !optlen_ptr ||
        copy_from_user(&olen, (const void __user *)optlen_ptr, sizeof(olen)) != 0) {
        return -EFAULT;
    }
    if (olen < 0) {
        return -EINVAL;
    }
    if (olen > RAW_FILTER6_LEN) {
        olen = RAW_FILTER6_LEN;
    }
    if (raw_get_filter6(sock, filter) != 0) {
        return -ENOPROTOOPT;
    }
    if ((olen > 0 && copy_to_user((void __user *)optval_ptr, filter, (uint32_t)olen) != 0) ||
        copy_to_user((void __user *)optlen_ptr, &olen, sizeof(olen)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/** Whether `optname` is a timestamp option (syscall_internal.h). */
int sock_tstamp_opt(int optname)
{
    return optname == SO_TIMESTAMP_OLD || optname == SO_TIMESTAMPNS_OLD ||
           optname == SO_TIMESTAMP_NEW || optname == SO_TIMESTAMPNS_NEW;
}

/** The timestamp bits turning the timestamp option `optname` on asks for. */
static uint8_t tstamp_bits(int optname)
{
    uint8_t bits = SOCK_RX_TSTAMP;

    if (optname == SO_TIMESTAMPNS_OLD || optname == SO_TIMESTAMPNS_NEW) {
        bits |= SOCK_RX_TSTAMPNS;
    }
    if (optname == SO_TIMESTAMP_NEW || optname == SO_TIMESTAMPNS_NEW) {
        bits |= SOCK_RX_TSNEW;
    }
    return bits;
}

/** setsockopt of a timestamp option (syscall_internal.h). */
uint8_t sock_tstamp_set(uint8_t bits, int optname, int val)
{
    return (uint8_t)((bits & ~SOCK_RX_TSALL) | (val ? tstamp_bits(optname) : 0));
}

/** getsockopt of a timestamp option (syscall_internal.h). */
int sock_tstamp_get(uint8_t bits, int optname)
{
    return (bits & SOCK_RX_TSALL) == tstamp_bits(optname);
}

/** SO_TIMESTAMP_OLD is a timeval and SO_TIMESTAMPNS_OLD a timespec, each
 * two of the caller's longs, and the new ones two 64-bit words in every
 * ABI, as Linux's __sock_recv_timestamp writes them. */
uint32_t sock_tstamp_put(uint8_t bits, int64_t sec, int32_t nsec, int *type, uint8_t out[16])
{
    int ns = (bits & SOCK_RX_TSTAMPNS) != 0;
    int wide = (bits & SOCK_RX_TSNEW) != 0;
    int64_t tv[2];

    tv[0] = sec;
    tv[1] = ns ? nsec : nsec / 1000;
    *type = wide ? (ns ? SO_TIMESTAMPNS_NEW : SO_TIMESTAMP_NEW)
                 : (ns ? SO_TIMESTAMPNS_OLD : SO_TIMESTAMP_OLD);
    return sock_timeo_put(wide ? SO_RCVTIMEO_NEW : SO_RCVTIMEO_OLD, tv, out);
}

/** Whether `name` is a SOL_SOCKET time limit, SO_RCVTIMEO or SO_SNDTIMEO,
 * old or new. */
static int sock_timeo_opt(int name)
{
    return name == SO_RCVTIMEO_OLD || name == SO_SNDTIMEO_OLD || name == SO_RCVTIMEO_NEW ||
           name == SO_SNDTIMEO_NEW;
}

/** A time limit of SO_RCVTIMEO or SO_SNDTIMEO, seconds and microseconds,
 * in ticks into `*ticks`, as Linux's sock_set_timeout keeps it: 0 for none,
 * and SOCK_TIMEO_NOW for negative seconds, which wait not at all. Returns
 * 0, or -EDOM for microseconds out of range. */
static int32_t timeo_ticks(const int64_t tv[2], uint64_t *ticks)
{
    if (tv[1] < 0 || tv[1] >= 1000000) {
        return -EDOM;
    }
    *ticks = tv[0] < 0 ? SOCK_TIMEO_NOW : tick_span(tv[0], (uint32_t)tv[1] * 1000u);
    return 0;
}

/** The seconds and microseconds of the time limit `ticks` into `tv`, 0 for
 * none and for no wait, as Linux's sock_get_timeout gives them. */
static void timeo_timeval(uint64_t ticks, int64_t tv[2])
{
    uint32_t rem = 0;

    tv[0] = 0;
    tv[1] = 0;
    if (ticks != SOCK_TIMEO_NOW && ticks != 0) {
        tv[0] = (int64_t)tick_div(ticks, TICK_HZ, &rem);
        tv[1] = (int64_t)rem * TICK_US;
    }
}

/** SO_SNDBUF or SO_RCVBUF as Linux's __sock_set_sndbuf and
 * __sock_set_rcvbuf keep it: `val`, at most `most` unless `force`, which
 * takes a negative value as 0 instead, then doubled and at least `least`. */
static int sock_buf_size(int val, int force, int most, int least)
{
    if (force) {
        val = val < 0 ? 0 : val;
    } else if ((uint32_t)val > (uint32_t)most) {
        val = most;
    }
    if (val > 0x3FFFFFFF) {
        val = 0x3FFFFFFF;
    }
    return val * 2 < least ? least : val * 2;
}

/** Whether the caller holds CAP_NET_RAW, or with `admin` CAP_NET_ADMIN, in
 * the user namespace that owns the network namespace of `sock`, as Linux's
 * sockopt_ns_capable asks. A netlink socket keeps no namespace here and takes
 * the caller's. The answer is made in a bracket, in which the socket's
 * namespace, and with it its owner, does not end (`net_ns_gone`). */
static int sock_ns_capable(const struct socket *sock, int admin)
{
    const struct netns *ns;
    const struct userns *owner;
    uint32_t flags;
    int able;

    if (!current_proc) {
        return 0;
    }
    flags = net_enter();
    ns = sock->family == AF_NETLINK ? proc_netns(current_proc) : sock->ns;
    owner = ns ? ns->c.owner : NULL;
    able = ns_capable(current_proc, owner, CAP_NET_RAW) ||
           (admin && ns_capable(current_proc, owner, CAP_NET_ADMIN));
    net_unlock(flags);
    return able;
}

/** Whether the caller may set SO_MARK and a SO_PRIORITY above 6 on `sock`:
 * with either capability, as on Linux. */
static int sock_net_capable(const struct socket *sock)
{
    return sock_ns_capable(sock, 1);
}

/** Whether the caller holds CAP_NET_ADMIN in the first user namespace, as
 * Linux's sockopt_capable asks before SO_DEBUG and the forced buffers. */
static int sock_net_admin(void)
{
    return current_proc && proc_capable(current_proc, CAP_NET_ADMIN);
}

/** Linux's rt_tos2priority: the SO_PRIORITY an IP_TOS of `tos` gives, by
 * its four bits of type of service: best effort 0, bulk 2, interactive
 * bulk 4 and interactive 6. */
static uint32_t tos_priority(uint8_t tos)
{
    static const uint8_t prio[16] = {0, 0, 0, 0, 2, 2, 2, 2, 6, 6, 6, 6, 4, 4, 4, 4};

    return prio[(tos & 0x1Eu) >> 1];
}

/** The SO_PROTOCOL of `sock`: a stream's IPPROTO_TCP, a datagram socket's
 * IPPROTO_UDP, and a raw, ping, packet or netlink socket's own, a packet
 * socket's in network order, as Linux keeps it. */
static int sock_protocol(struct socket *sock)
{
    if (sock->family == AF_PACKET) {
        return (int)(((uint32_t)sock->protocol >> 8) | (((uint32_t)sock->protocol & 0xFFu) << 8));
    }
    if (sock->family == AF_NETLINK) {
        return netlink_protocol(sock);
    }
    if (sock->type == SOCK_RAW) {
        return sock_is_query(sock) ? IPPROTO_RAW : sock->protocol;
    }
    return sock->type == SOCK_STREAM ? IP_PROTO_TCP : IP_PROTO_UDP;
}

/**
 * Bind `sock` to the interface of index `index`, 0 for none, for
 * SO_BINDTODEVICE and SO_BINDTOIFINDEX, as Linux's
 * sock_bindtoindex_locked binds it, without asking that the index exist.
 * Returns 0, -EINVAL for a negative index, or -EPERM for a change of a
 * binding the socket has without CAP_NET_RAW over its network namespace, as
 * Linux refuses it.
 */
static int32_t bind_index_set(struct socket *sock, int index)
{
    uint32_t flags;

    if (sock->bound_device && index != sock->bound_device && !sock_ns_capable(sock, 0)) {
        return -EPERM;
    }
    if (index < 0) {
        return -EINVAL;
    }
    flags = net_lock();
    if (sock->type == SOCK_STREAM) {
        tcp_bind_device(sock, index);
    } else {
        sock->bound_device = index;
    }
    net_unlock(flags);
    return 0;
}

/**
 * setsockopt's SO_BINDTODEVICE on `sock`: the interface whose name is at
 * `optval_ptr`, of which at most IFNAMSIZ of `optlen` bytes are read, or
 * none for an empty name, bound as `bind_index_set` binds an index. The
 * name is looked up in the socket's network namespace, or for a netlink
 * socket, which keeps none here, in the caller's.
 * BusyBox passes a whole `struct ifreq`, whose name comes first. Returns
 * 0, -EINVAL for no bytes, -EFAULT, -ENODEV for an unknown interface, or
 * the errors of `bind_index_set`.
 */
static int32_t bind_device_set(struct socket *sock, uintptr_t optval_ptr, int optlen)
{
    char name[IFNAMSIZ];
    const struct netdev *nd;
    uint32_t take = (optlen < 0) ? 0u : (uint32_t)optlen, flags;
    int index = 0;

    if (take == 0) {
        return -EINVAL;
    }
    if (take > IFNAMSIZ) {
        take = IFNAMSIZ;
    }
    k_memset(name, 0, sizeof(name));
    if (!optval_ptr || copy_from_user(name, (const void __user *)optval_ptr, take) != 0) {
        return -EFAULT;
    }
    name[IFNAMSIZ - 1] = '\0';
    if (name[0] != '\0') {
        flags = net_enter();
        nd = sock->family == AF_NETLINK ? netdev_by_name(name) : netdev_by_name_in(sock->ns, name);
        index = nd ? nd->index : -1;
        net_unlock(flags);
        if (index < 0) {
            return -ENODEV;
        }
    }
    return bind_index_set(sock, index);
}

/**
 * getsockopt's SO_BINDTODEVICE: the name of the interface `sock` is bound
 * to, with its NUL, and that length at `optlen_ptr`, as Linux's
 * sock_getbindtodevice gives it: a length of 0 and nothing written for a
 * socket bound to none. `len` is the caller's length. Returns 0, -EINVAL for
 * a length shorter than IFNAMSIZ on a bound socket, -ENODEV when its
 * interface has gone or is in another network namespace, or -EFAULT.
 */
static int32_t bound_device_get(const struct socket *sock, uintptr_t optval_ptr,
                                uintptr_t optlen_ptr, int32_t len)
{
    char name[IFNAMSIZ];
    const struct netdev *nd;
    uint32_t flags;
    int32_t give = 0;

    if (sock->bound_device) {
        if (len < IFNAMSIZ) {
            return -EINVAL;
        }
        k_memset(name, 0, sizeof(name));
        flags = net_enter();
        nd = sock->family == AF_NETLINK ? netdev_seen_by_index(sock->bound_device)
                                        : socket_iface6(sock, sock->bound_device);
        if (nd) {
            k_strncpy(name, nd->name, sizeof(name) - 1);
        }
        net_unlock(flags);
        if (!nd) {
            return -ENODEV;
        }
        give = (int32_t)k_strlen(name) + 1;
        if (!optval_ptr || copy_to_user((void __user *)optval_ptr, name, (uint32_t)give) != 0) {
            return -EFAULT;
        }
    }
    return copy_to_user((void __user *)optlen_ptr, &give, sizeof(give)) != 0 ? -EFAULT : 0;
}

/** The size of the caller's struct sock_fprog, a 16-bit count and a
 * pointer: 8 bytes in an i386 call, Linux's compat_sock_fprog, else two of
 * the kernel's words. */
static uint32_t fprog_size(void)
{
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (in_compat_syscall()) {
        return 8u;
    }
#endif
    return (uint32_t)(2 * sizeof(uintptr_t));
}

/**
 * SO_ATTACH_FILTER on `sock`: read the caller's struct sock_fprog of
 * `optlen` bytes at `optval_ptr` and the program it points to, check it
 * (`sock_filter_make`) and put it in place of the socket's, as Linux's
 * sk_attach_filter does. Returns 0, -EINVAL for a structure of another
 * size, no program, more than SOCK_FILTER_MAX instructions or one the
 * check refuses, -EPERM once SO_LOCK_FILTER is set, -ENOMEM or -EFAULT.
 */
static int32_t filter_attach(struct socket *sock, uintptr_t optval_ptr, int optlen)
{
    uint8_t fp[16];
    uint32_t size = fprog_size(), count, flags;
    uintptr_t prog_ptr;
    struct sock_filter_insn *insns;
    struct sock_fprog_k *prog, *old;
    int32_t r;

    if ((uint32_t)optlen != size) {
        return -EINVAL;
    }
    if (!optval_ptr || copy_from_user(fp, (const void __user *)optval_ptr, size) != 0) {
        return -EFAULT;
    }
    count = (uint32_t)fp[0] | (uint32_t)fp[1] << 8;
    if (size == 8u) {
        prog_ptr = (uintptr_t)SC_LE32(fp + 4);
    } else {
        k_memcpy(&prog_ptr, fp + sizeof(uintptr_t), sizeof(prog_ptr));
    }
    if (sock->filter_locked) {
        return -EPERM;
    }
    if (!prog_ptr || count == 0 || count > SOCK_FILTER_MAX) {
        return -EINVAL;
    }
    insns = kmalloc(count * sizeof(*insns));
    if (!insns) {
        return -ENOMEM;
    }
    if (copy_from_user(insns, (const void __user *)prog_ptr, count * sizeof(*insns)) != 0) {
        kfree(insns);
        return -EFAULT;
    }
    r = sock_filter_make(insns, count, &prog);
    kfree(insns);
    if (r != 0) {
        return r;
    }
    flags = net_lock();
    old = sock->filter;
    sock->filter = prog;
    net_unlock(flags);
    sock_filter_free(old);
    return 0;
}

/**
 * SO_ATTACH_BPF on `sock`: put a filter that runs the eBPF program the
 * caller's descriptor `fd` is open on, of type BPF_PROG_TYPE_SOCKET_FILTER,
 * in place of the socket's, as Linux's sk_attach_bpf does. Returns 0,
 * -EINVAL for an option other than an int (`optlen`) or a descriptor of
 * something else, -EPERM once SO_LOCK_FILTER is set, -EBADF or -ENOMEM.
 */
static int32_t filter_attach_bpf(struct socket *sock, int optlen, int fd)
{
    struct sock_fprog_k *prog, *old;
    uint32_t flags;
    int32_t r;

    if (optlen != (int)sizeof(int)) {
        return -EINVAL;
    }
    if (sock->filter_locked) {
        return -EPERM;
    }
    r = devbpf_sock_filter(fd, &prog);
    if (r != 0) {
        return r;
    }
    flags = net_lock();
    old = sock->filter;
    sock->filter = prog;
    net_unlock(flags);
    sock_filter_free(old);
    return 0;
}

/**
 * SO_DETACH_FILTER, or SO_LOCK_FILTER of the int `val`, on `sock`: the
 * detach drops the program, and the lock, once on, keeps it as it is until
 * the socket closes, as Linux's sk_detach_filter and SOCK_FILTER_LOCKED
 * do. Returns 0, -ENOENT for a detach with no program, or -EPERM for a
 * detach or an unlock of a locked socket.
 */
static int32_t filter_change(struct socket *sock, int optname, int val)
{
    struct sock_fprog_k *old;
    uint32_t flags;

    if (optname == SO_LOCK_FILTER) {
        if (sock->filter_locked && !val) {
            return -EPERM;
        }
        sock->filter_locked = (uint8_t)(val != 0);
        return 0;
    }
    if (sock->filter_locked) {
        return -EPERM;
    }
    flags = net_lock();
    old = sock->filter;
    sock->filter = NULL;
    net_unlock(flags);
    if (!old) {
        return -ENOENT;
    }
    sock_filter_free(old);
    return 0;
}

/**
 * getsockopt's SO_GET_FILTER on `sock`, whose length, `len` at
 * `optlen_ptr`, counts instructions, as Linux's sk_get_filter counts them:
 * with no program the length is set to 0; with a length of 0, to the
 * program's count; with one shorter than the program, -EINVAL; else the
 * program is copied to `optval_ptr` and the length set to its count.
 * Returns 0, -EACCES for an eBPF program, which has no classic instructions
 * to give, as on Linux, -EINVAL, -ENOMEM or -EFAULT.
 */
static int32_t filter_get(const struct socket *sock, uintptr_t optval_ptr, uintptr_t optlen_ptr,
                          int32_t len)
{
    struct sock_filter_insn *copy = NULL;
    uint32_t flags, bytes = 0;
    int32_t n, r = 0;
    int ebpf;

    flags = net_lock();
    ebpf = sock->filter && sock->filter->ops;
    n = sock->filter ? (int32_t)sock->filter->len : 0;
    if (n > 0 && len >= n) {
        bytes = (uint32_t)n * sizeof(*copy);
        copy = kmalloc(bytes);
        if (copy) {
            k_memcpy(copy, sock->filter->insns, bytes);
        }
    }
    net_unlock(flags);
    if (ebpf) {
        return -EACCES;
    }
    if (n > 0 && len != 0) {
        if (len < n) {
            r = -EINVAL;
        } else if (!copy) {
            r = -ENOMEM;
        } else if (!optval_ptr || copy_to_user((void __user *)optval_ptr, copy, bytes) != 0) {
            r = -EFAULT;
        }
    }
    kfree(copy);
    if (r == 0 && copy_to_user((void __user *)optlen_ptr, &n, sizeof(n)) != 0) {
        r = -EFAULT;
    }
    return r;
}

/** SO_RCVTIMEO or SO_SNDTIMEO, old or new, of `sock`: the caller's
 * structure of `optlen` bytes at `optval_ptr` (`sock_timeo_get`) as ticks
 * (`timeo_ticks`). Returns 0, -EINVAL for a short structure, -EDOM for
 * microseconds out of range, or -EFAULT. */
static int32_t sock_timeo_set(struct socket *sock, int optname, uintptr_t optval_ptr, int optlen)
{
    int64_t tv[2];
    uint64_t ticks = 0;
    int32_t r = sock_timeo_get(optname, optval_ptr, (uint32_t)optlen, tv);

    if (r == 0) {
        r = timeo_ticks(tv, &ticks);
    }
    if (r != 0) {
        return r;
    }
    if (optname == SO_RCVTIMEO_OLD || optname == SO_RCVTIMEO_NEW) {
        sock->rcvtimeo = ticks;
    } else {
        sock->sndtimeo = ticks;
    }
    return 0;
}

/**
 * The SOL_SOCKET options of `sol_socket_set` that keep a value on `sock`,
 * `val` the int at `optval_ptr`: the buffers, SO_SNDBUF and SO_RCVBUF,
 * doubled and bounded (`sock_buf_size`), and their forced forms past the
 * bound, which need CAP_NET_ADMIN; SO_PRIORITY, which needs CAP_NET_RAW or
 * CAP_NET_ADMIN above 6, and SO_MARK, which needs either for any value
 * (`sock_net_capable`); and SO_LINGER, a struct linger of two ints of the
 * `optlen` bytes. Returns 0, -EPERM without the privilege, -EINVAL for a
 * short struct linger, -EFAULT, or -ENOPROTOOPT for another option.
 */
static int32_t sock_value_set(struct socket *sock, int optname, uintptr_t optval_ptr, int optlen,
                              int val)
{
    uint32_t flags;

    switch (optname) {
    case SO_SNDBUFFORCE:
    case SO_RCVBUFFORCE:
        if (!sock_net_admin()) {
            return -EPERM;
        }
        /* fall through */
    case SO_SNDBUF:
    case SO_RCVBUF:
        flags = net_lock();
        if (optname == SO_SNDBUF || optname == SO_SNDBUFFORCE) {
            sock->sndbuf =
                sock_buf_size(val, optname == SO_SNDBUFFORCE, SOCK_SNDBUF_MAX, SOCK_SNDBUF_MIN);
            sock->sockflags |= SOCK_F_SNDBUF;
            socket_publish(sock);
        } else {
            sock->rcvbuf =
                sock_buf_size(val, optname == SO_RCVBUFFORCE, SOCK_RCVBUF_MAX, SOCK_RCVBUF_MIN);
            sock->sockflags |= SOCK_F_RCVBUF;
            if (sock->tcb) {
                tcp_rcv_extend(sock->tcb);
            }
        }
        net_unlock(flags);
        wq_wake(&sock->waiters,
                optname == SO_SNDBUF || optname == SO_SNDBUFFORCE ? WQ_ROOM : WQ_ALL | WQ_TELL(0));
        return 0;
    case SO_PRIORITY:
        if ((val < 0 || val > 6) && !sock_net_capable(sock)) {
            return -EPERM;
        }
        sock->priority = (uint32_t)val;
        return 0;
    case SO_MARK:
        if (!sock_net_capable(sock)) {
            return -EPERM;
        }
        flags = net_lock();
        sock->mark = (uint32_t)val;
        if (sock->type == SOCK_STREAM && sock->tcb) {
            sock->tcb->mark = (uint32_t)val;
        }
        net_unlock(flags);
        return 0;
    case SO_LINGER: {
        int ling[2];

        if (optlen < (int)sizeof(ling)) {
            return -EINVAL;
        }
        if (!optval_ptr ||
            copy_from_user(ling, (const void __user *)optval_ptr, sizeof(ling)) != 0) {
            return -EFAULT;
        }
        sock->linger = (uint32_t)ling[1];
        sock->linger_on = ling[0] != 0;
        return 0;
    }
    default:
        return -ENOPROTOOPT;
    }
}

/**
 * setsockopt at SOL_SOCKET on `sock`, `val` the int at `optval_ptr` when
 * `optlen` holds one, as Linux's sk_setsockopt takes each:
 *
 * The flags SO_REUSEADDR, SO_BROADCAST, SO_KEEPALIVE, SO_OOBINLINE,
 * SO_PASSCRED, SO_RXQ_OVFL, SO_REUSEPORT and, but on a stream, the
 * timestamps; and SO_DEBUG, which needs CAP_NET_ADMIN to set. The buffers,
 * SO_PRIORITY, SO_MARK and SO_LINGER (`sock_value_set`). SO_RCVTIMEO and
 * SO_SNDTIMEO, old and new (`sock_timeo_set`). The interface, by name or index.
 * A filter, classic BPF or with SO_ATTACH_BPF an eBPF program, attached,
 * detached or locked, which a stream runs on each segment (`tcp_filter`).
 * SO_RCVLOWAT of 1, the only one kept, and SO_BSDCOMPAT, which Linux
 * ignores.
 *
 * Returns 0, -EINVAL for a value shorter than an int or out of range,
 * -EACCES or -EPERM without the privilege, -EDOM for a time limit's
 * microseconds out of range, the errors of the interface and the filter,
 * -EFAULT, or -ENOPROTOOPT for an option that is not carried out:
 * SO_SNDLOWAT, as on Linux, SO_RCVLOWAT above 1, SO_DONTROUTE, SO_NO_CHECK
 * and the rest that Linux has and this stack does not, and an option that
 * reads only, SO_TYPE, SO_ERROR, SO_ACCEPTCONN, SO_PROTOCOL, SO_DOMAIN,
 * SO_PEERCRED and SO_COOKIE among them.
 */
static int32_t sol_socket_set(struct socket *sock, int optname, uintptr_t optval_ptr, int optlen,
                              int val)
{
    uint16_t bit = sock_flag_bit(SOL_SOCKET, optname);
    uint32_t flags;

    if (optname == SO_BINDTODEVICE) {
        return bind_device_set(sock, optval_ptr, optlen);
    }
    if (optlen < (int)sizeof(int)) {
        return -EINVAL;
    }
    if (sock_timeo_opt(optname)) {
        return sock_timeo_set(sock, optname, optval_ptr, optlen);
    }
    if (bit) {
        if (optname == SO_DEBUG && val && !sock_net_admin()) {
            return -EACCES;
        }
        flags = net_lock();
        sock->sockflags = (uint16_t)(val ? sock->sockflags | bit : sock->sockflags & ~bit);
        if (optname == SO_OOBINLINE) {
            socket_publish(sock); /* an urgent byte alone is input or is none */
        }
        if (optname == SO_PASSCRED && sock->family == AF_NETLINK) {
            sock->rxopt =
                (uint8_t)(val ? sock->rxopt | SOCK_RX_CREDS : sock->rxopt & ~SOCK_RX_CREDS);
        }
        net_unlock(flags);
        return 0;
    }
    if (sock_tstamp_opt(optname)) {
        if (sock->type == SOCK_STREAM) {
            return -ENOPROTOOPT;
        }
        sock->rxopt = sock_tstamp_set(sock->rxopt, optname, val);
        return 0;
    }
    switch (optname) {
    case SO_REUSEADDR:
        sock->reuseaddr = val != 0;
        return 0;
    case SO_BROADCAST:
        sock->broadcast = val != 0;
        return 0;
    case SO_KEEPALIVE:
        tcp_keepalive_set(sock, val != 0);
        return 0;
    case SO_BSDCOMPAT:
        return 0;
    case SO_RCVLOWAT:
        return val >= 0 && val <= 1 ? 0 : -ENOPROTOOPT;
    case SO_BINDTOIFINDEX:
        return bind_index_set(sock, val);
    case SO_ATTACH_FILTER:
        return filter_attach(sock, optval_ptr, optlen);
    case SO_ATTACH_BPF:
        return filter_attach_bpf(sock, optlen, val);
    case SO_DETACH_FILTER:
    case SO_LOCK_FILTER:
        return filter_change(sock, optname, val);
    default:
        return sock_value_set(sock, optname, optval_ptr, optlen, val);
    }
}

/**
 * The SOL_SOCKET options of `sol_socket_get` that are ints, into `*v`:
 * SO_TYPE, SO_ERROR, read and cleared under the network lock, the flags
 * kept apart from `sockflags`, SO_SNDBUF and SO_RCVBUF as kept,
 * SO_PRIORITY, SO_MARK, SO_BINDTOIFINDEX, SO_ACCEPTCONN, SO_PROTOCOL,
 * SO_DOMAIN, SO_LOCK_FILTER, SO_BPF_EXTENSIONS, and 1 for SO_RCVLOWAT and
 * SO_SNDLOWAT. Returns 0, or -ENOPROTOOPT for another option.
 */
static int32_t sock_int_get(struct socket *sock, int optname, int *v)
{
    uint32_t flags;

    switch (optname) {
    case SO_TYPE:
        *v = raw_echo_id(sock) >= 0 ? SOCK_DGRAM : sock->made_raw ? SOCK_RAW : sock->type;
        break;
    case SO_ERROR:
        flags = net_lock();
        if (sock->tcb) {
            *v = (int)sock->tcb->so_error;
            sock->tcb->so_error = 0;
        } else {
            *v = sock->so_error;
            sock->so_error = 0;
        }
        socket_publish(sock);
        net_unlock(flags);
        break;
    case SO_REUSEADDR:
        *v = sock->reuseaddr;
        break;
    case SO_BROADCAST:
        *v = sock->broadcast;
        break;
    case SO_KEEPALIVE:
        *v = sock->keepalive;
        break;
    case SO_SNDBUF:
        *v = sock->sndbuf;
        break;
    case SO_RCVBUF:
        *v = sock->rcvbuf;
        break;
    case SO_PRIORITY:
        *v = (int)sock->priority;
        break;
    case SO_MARK:
        *v = (int)sock->mark;
        break;
    case SO_BINDTOIFINDEX:
        *v = sock->bound_device;
        break;
    case SO_ACCEPTCONN:
        *v = sock->listening != 0;
        break;
    case SO_PROTOCOL:
        *v = sock_protocol(sock);
        break;
    case SO_DOMAIN:
        *v = sock->family;
        break;
    case SO_LOCK_FILTER:
        *v = sock->filter_locked;
        break;
    case SO_BPF_EXTENSIONS:
        *v = SOCK_FILTER_EXTENSIONS;
        break;
    case SO_RCVLOWAT:
    case SO_SNDLOWAT:
        *v = 1;
        break;
    case SO_BSDCOMPAT:
        *v = 0;
        break;
    default:
        return -ENOPROTOOPT;
    }
    return 0;
}

/**
 * The SOL_SOCKET option `optname` of `sock` as getsockopt reads it, into
 * `out`, with its bytes in `*width`; `len` is the caller's length. An int
 * for most: the flags, the timestamps and those of `sock_int_get`. SO_LINGER,
 * a struct linger; the time limits in the caller's layout (`sock_timeo_put`);
 * SO_PEERCRED a struct ucred of no process and the overflow ids, as Linux
 * gives on a socket of the network; and SO_COOKIE the socket's inode number
 * in 64 bits. Returns 0, -EINVAL for a SO_COOKIE length shorter than 8,
 * -ENODATA for SO_PEERGROUPS and SO_PEERPIDFD, which no socket here has, or
 * -ENOPROTOOPT.
 */
static int32_t sol_socket_get(struct socket *sock, int optname, int32_t len, uint8_t *out,
                              uint32_t *width)
{
    uint16_t bit = sock_flag_bit(SOL_SOCKET, optname);
    int v = 0;

    if (sock_timeo_opt(optname)) {
        int64_t tv[2];

        timeo_timeval(optname == SO_RCVTIMEO_OLD || optname == SO_RCVTIMEO_NEW ? sock->rcvtimeo
                                                                               : sock->sndtimeo,
                      tv);
        *width = sock_timeo_put(optname, tv, out);
        return 0;
    }
    if (bit) {
        v = (sock->sockflags & bit) != 0;
    } else if (sock_tstamp_opt(optname)) {
        v = sock_tstamp_get(sock->rxopt, optname);
    } else if (sock_int_get(sock, optname, &v) != 0) {
        switch (optname) {
        case SO_LINGER: {
            int ling[2];

            ling[0] = sock->linger_on;
            ling[1] = (int)sock->linger;
            k_memcpy(out, ling, sizeof(ling));
            *width = (uint32_t)sizeof(ling);
            return 0;
        }
        case SO_PEERCRED: {
            int32_t cred[3];

            cred[0] = 0;
            cred[1] = PEERCRED_NOBODY;
            cred[2] = PEERCRED_NOBODY;
            k_memcpy(out, cred, sizeof(cred));
            *width = (uint32_t)sizeof(cred);
            return 0;
        }
        case SO_COOKIE: {
            uint64_t cookie = sock->inode;

            if (len < (int32_t)sizeof(cookie)) {
                return -EINVAL;
            }
            k_memcpy(out, &cookie, sizeof(cookie));
            *width = (uint32_t)sizeof(cookie);
            return 0;
        }
        case SO_PEERGROUPS:
        case SO_PEERPIDFD:
            return -ENODATA;
        default:
            return -ENOPROTOOPT;
        }
    }
    k_memcpy(out, &v, sizeof(v));
    *width = (uint32_t)sizeof(v);
    return 0;
}

/**
 * setsockopt at SOL_IP on `sock`, `val` the caller's int, or with fewer
 * bytes its one byte, or with none 0, as Linux's do_ip_setsockopt reads
 * them: IP_TOS, which on a stream keeps the ECN bits TCP owns and sets
 * SO_PRIORITY as Linux does (`tos_priority`); IP_TTL, 1 to 255 or -1 for the
 * default; IP_MTU_DISCOVER, an IP_PMTUDISC_* value; IP_PKTINFO, IP_RECVTTL
 * and IP_RECVTOS, which have a receive report what they name
 * (`put_rx_control`); IP_RETOPTS, whose flag is stored but which returns
 * no options; IP_OPTIONS, which takes no options; IP_MULTICAST_TTL, the hop
 * limit of a send to a group, 0 to 255 or -1 for the default of 1, refused
 * on a stream; and IP_MULTICAST_LOOP, a flag. Returns 0, -EINVAL for a
 * value out of range or missing, or -ENOPROTOOPT for IP options to set and
 * for every other option, IP_HDRINCL, IP_MTU, IP_FREEBIND, IP_TRANSPARENT,
 * IP_MULTICAST_ALL and the joins of groups among them, since no IPv4 group
 * can be joined here. IP_MULTICAST_IF is `mcast_if_set`'s.
 */
static int32_t ip_option_set(struct socket *sock, int optname, int optlen, int val)
{
    uint8_t bit = 0;
    uint32_t flags;

    switch (optname) {
    case IP_TOS:
        flags = net_lock();
        if (sock->type == SOCK_STREAM) {
            val = (val & ~3) | (sock->tos & 3);
        }
        sock->tos = (uint8_t)val;
        sock->priority = tos_priority((uint8_t)val);
        net_unlock(flags);
        return 0;
    case IP_TTL:
        if (optlen < 1 || (val != -1 && (val < 1 || val > 255))) {
            return -EINVAL;
        }
        sock->ip_ttl = (uint8_t)(val < 0 ? IP_TTL_DEFAULT : val);
        return 0;
    case IP_MTU_DISCOVER:
        if (val < IP_PMTUDISC_DONT || val > IP_PMTUDISC_OMIT) {
            return -EINVAL;
        }
        sock->pmtudisc = (uint8_t)val;
        return 0;
    case IP_OPTIONS:
        if (optlen > 40) {
            return -EINVAL;
        }
        return optlen == 0 ? 0 : -ENOPROTOOPT;
    case IP_RECVERR:
        return recverr_set(sock, SOCK_ERR_V4, val);
    case IP_RECVTTL:
        sock->rxopt = (uint8_t)(val ? sock->rxopt | SOCK_RX_TTL : sock->rxopt & ~SOCK_RX_TTL);
        return 0;
    case IP_PKTINFO:
        bit = SOCK_RX4_PKTINFO;
        break;
    case IP_RECVTOS:
        bit = SOCK_RX4_TOS;
        break;
    case IP_RETOPTS:
        bit = SOCK_RX4_RETOPTS;
        break;
    case IP_MULTICAST_TTL:
        if (sock->type == SOCK_STREAM || optlen < 1 || val < -1 || val > 255) {
            return -EINVAL;
        }
        sock->mc_ttl = (uint8_t)(val < 0 ? 1 : val);
        return 0;
    case IP_MULTICAST_LOOP:
        if (optlen < 1) {
            return -EINVAL;
        }
        sock->mc_loop = val != 0;
        return 0;
    default:
        return -ENOPROTOOPT;
    }
    sock->rxopt4 = (uint8_t)(val ? sock->rxopt4 | bit : sock->rxopt4 & ~bit);
    return 0;
}

/**
 * setsockopt(IP_MULTICAST_IF) on `sock`: the interface its datagrams to a
 * group leave by and their source, from the `optlen` bytes at `optval_ptr`
 * read as Linux's do_ip_setsockopt reads them: 12 or more as a struct
 * ip_mreqn, 8 to 11 as a struct ip_mreq, 4 to 7 as a struct in_addr. So a
 * struct sockaddr_in, which BusyBox's ping -I passes, names its sin_addr.
 * An index names its interface, whose source is the address given, or with
 * none the interface's own; with no index an address names the card that
 * holds it (`netdev_holder`), or `lo` for one in 127/8 while `lo` has its
 * address; with neither the choice is undone. Returns 0, -EINVAL on a
 * stream, for fewer than 4 bytes, or for an interface other than the one
 * SO_BINDTODEVICE bound the socket to, -EADDRNOTAVAIL for an index or an
 * address of no interface of the socket's network namespace, or -EFAULT.
 */
static int32_t mcast_if_set(struct socket *sock, uintptr_t optval_ptr, int optlen)
{
    uint8_t mreq[IP_MREQN_LEN];
    const struct netns *was;
    const struct netdev *nd;
    uint32_t addr, flags;
    int ifindex, n;

    if (sock->type == SOCK_STREAM || optlen < 4) {
        return -EINVAL;
    }
    n = optlen >= IP_MREQN_LEN ? IP_MREQN_LEN : optlen >= IP_MREQ_LEN ? IP_MREQ_LEN : 4;
    k_memset(mreq, 0, sizeof(mreq));
    if (!optval_ptr ||
        copy_from_user(n == 4 ? mreq + 4 : mreq, (const void __user *)optval_ptr, (size_t)n) != 0) {
        return -EFAULT;
    }
    addr = SC_BE32(mreq + 4);
    ifindex = (int)SC_LE32(mreq + 8);
    if (ifindex == 0 && addr == 0) {
        sock->mc_index = 0;
        sock->mc_addr = 0;
        return 0;
    }
    flags = net_lock();
    was = ip_ns;
    ip_ns = sock->ns;
    if (ifindex) {
        nd = socket_iface6(sock, ifindex);
    } else if (IP_IS_LOOPBACK(addr)) {
        nd = sock->ns ? sock->ns->lo : netdev_loopback();
        nd = nd && nd->ip ? nd : 0;
    } else {
        nd = netdev_holder(addr);
    }
    ifindex = nd ? nd->index : 0;
    ip_ns = was;
    net_unlock(flags);
    if (ifindex == 0) {
        return -EADDRNOTAVAIL;
    }
    if (sock->bound_device && ifindex != sock->bound_device) {
        return -EINVAL;
    }
    sock->mc_index = ifindex;
    sock->mc_addr = addr;
    return 0;
}

/** The SOL_IP option `optname` of `sock` as getsockopt reads it, into
 * `*val`, with its bytes in `*width`: what `ip_option_set` keeps, IP_TTL
 * the default when none was set and IP_OPTIONS empty, of no bytes, since
 * no socket keeps IP options: OpenSSH's server ends a connection whose
 * socket reports any. IP_MULTICAST_IF is the struct in_addr of the source
 * it was given, its bytes in `*val`. Returns 0 or -ENOPROTOOPT. */
static int32_t ip_option_get(const struct socket *sock, int optname, int *val, uint32_t *width)
{
    *width = (uint32_t)sizeof(int);
    switch (optname) {
    case IP_TOS:
        *val = sock->tos;
        return 0;
    case IP_TTL:
        *val = sock->ip_ttl;
        return 0;
    case IP_MTU_DISCOVER:
        *val = sock->pmtudisc;
        return 0;
    case IP_OPTIONS:
        *width = 0;
        return 0;
    case IP_RECVERR:
        if (!recverr_supported(sock, SOCK_ERR_V4)) {
            return -ENOPROTOOPT;
        }
        *val = (sock->recverr & SOCK_ERR_V4) != 0;
        return 0;
    case IP_RECVTTL:
        *val = (sock->rxopt & SOCK_RX_TTL) != 0;
        return 0;
    case IP_PKTINFO:
        *val = (sock->rxopt4 & SOCK_RX4_PKTINFO) != 0;
        return 0;
    case IP_RECVTOS:
        *val = (sock->rxopt4 & SOCK_RX4_TOS) != 0;
        return 0;
    case IP_RETOPTS:
        *val = (sock->rxopt4 & SOCK_RX4_RETOPTS) != 0;
        return 0;
    case IP_MULTICAST_TTL:
        *val = sock->mc_ttl;
        return 0;
    case IP_MULTICAST_LOOP:
        *val = sock->mc_loop;
        return 0;
    case IP_MULTICAST_IF:
        SC_WBE32((uint8_t *)val, sock->mc_addr);
        return 0;
    default:
        return -ENOPROTOOPT;
    }
}

/** Set `optname` at SOL_RAW on `sock`. IPv4's ICMP filter is a 32-bit mask;
 * a short value overwrites its low bytes. For ICMPv6 the checksum is
 * always at offset 2, which iputils also sets explicitly. */
static int32_t raw_option_set(struct socket *sock, int optname, uintptr_t optval_ptr, int optlen,
                              int val)
{
    uint8_t bytes[sizeof(sock->icmp_filter)];

    if (sock->family == AF_INET && optname == ICMP_FILTER) {
        if (sock->protocol != IPPROTO_ICMP) {
            return -EOPNOTSUPP;
        }
        if (optlen >= (int)sizeof(bytes)) {
            sock->icmp_filter = (uint32_t)val;
        } else if (optlen > 0) {
            uint32_t mask;

            if (copy_from_user(bytes, (const void __user *)optval_ptr, (size_t)optlen) != 0) {
                return -EFAULT;
            }
            mask = sock->icmp_filter;
            k_memcpy(&mask, bytes, (size_t)optlen);
            sock->icmp_filter = mask;
        }
        return 0;
    }
    if (sock->family == AF_INET6 && sock->protocol == IPPROTO_ICMPV6 && optname == IPV6_CHECKSUM) {
        return optlen >= (int)sizeof(int) && val == 2 ? 0 : -EINVAL;
    }
    return -ENOPROTOOPT;
}

/** Read `optname` at SOL_RAW into the four bytes at `out`, or return the
 * socket or option error that `raw_option_set` gives. */
static int32_t raw_option_get(struct socket *sock, int optname, uint8_t *out)
{
    uint32_t val;

    if (sock->type != SOCK_RAW || raw_echo_id(sock) >= 0) {
        return -ENOPROTOOPT;
    }
    if (sock->family == AF_INET && optname == ICMP_FILTER) {
        if (sock->protocol != IPPROTO_ICMP) {
            return -EOPNOTSUPP;
        }
        val = sock->icmp_filter;
    } else if (sock->family == AF_INET6 && sock->protocol == IPPROTO_ICMPV6 &&
               optname == IPV6_CHECKSUM) {
        val = 2;
    } else {
        return -ENOPROTOOPT;
    }
    k_memcpy(out, &val, sizeof(val));
    return 0;
}

/**
 * setsockopt(2) on `sock`, which the caller has (`socket_lock`), as
 * `do_setsockopt` says, with `val` the caller's int, or byte at SOL_IP.
 */
static int32_t sock_option_set(struct socket *sock, int level, int optname, uintptr_t optval_ptr,
                               int optlen, int val)
{
    if (level == SOL_SOCKET) {
        return sol_socket_set(sock, optname, optval_ptr, optlen, val);
    }
    if (level == SOL_NETLINK && sock->family == AF_NETLINK) {
        return netlink_setsockopt(sock, optname, val, optlen);
    }
    if (level == SOL_ICMPV6 && optname == ICMP6_FILTER) {
        return icmp6_filter_set(sock, optval_ptr, optlen);
    }
    if (level == SOL_PACKET && sock->family == AF_PACKET && optname == PACKET_AUXDATA) {
        if (optlen < (int)sizeof(int)) {
            return -EINVAL;
        }
        sock->auxdata = val != 0;
        return 0;
    }
    if (sock->family != AF_INET && sock->family != AF_INET6) {
        return -ENOPROTOOPT;
    }
    if (level == SOL_RAW && sock->type == SOCK_RAW && raw_echo_id(sock) < 0) {
        return raw_option_set(sock, optname, optval_ptr, optlen, val);
    }
    if (level == IPPROTO_TCP && sock->type == SOCK_STREAM) {
        return tcp_option_set(sock, optname, optlen, val);
    }
    if (level == SOL_IP && (sock->family == AF_INET || sock->type != SOCK_RAW)) {
        return optname == IP_MULTICAST_IF ? mcast_if_set(sock, optval_ptr, optlen)
                                          : ip_option_set(sock, optname, optlen, val);
    }
    if (level == SOL_IPV6 && sock->family == AF_INET6 && optname == IPV6_V6ONLY) {
        if (optlen < (int)sizeof(int) || sock->local_port || sock->tcb ||
            !net_addr_any(sock->local_ip)) {
            return -EINVAL;
        }
        sock->v6only = val != 0;
        return 0;
    }
    if (level == SOL_IPV6 && sock->family == AF_INET6 && ipv6_option_known(optname)) {
        return ipv6_set(sock, optname, optval_ptr, optlen, val);
    }
    return -ENOPROTOOPT;
}

/**
 * setsockopt(2): the options a socket keeps and carries out, each refused
 * as Linux refuses it, and every option this stack does not carry out
 * refused with -ENOPROTOOPT, so that a program never takes for done what
 * was not: Tailscale, for one, takes a success of UDP_SEGMENT for a kernel
 * that cuts its sends. By level:
 *
 * SOL_SOCKET on any socket (`sol_socket_set`); SOL_NETLINK on a netlink
 * socket (`netlink_setsockopt`); SOL_ICMPV6's filter on a raw ICMPv6 socket
 * (`icmp6_filter_set`); and on an AF_INET or AF_INET6 socket IPPROTO_TCP on
 * a stream (`tcp_option_set`), SOL_IP on an AF_INET one and for the IPv4
 * traffic of an AF_INET6 one that is not raw (`ip_option_set`), and
 * SOL_IPV6 on an AF_INET6 one: IPV6_V6ONLY before the socket is bound, and
 * the options `ipv6_set` keeps; SOL_PACKET's PACKET_AUXDATA on a packet
 * socket, which NetworkManager's DHCP client needs. Any other level, SOL_UDP
 * among them, is -ENOPROTOOPT. A negative length is -EINVAL, and an
 * int-sized value at a null pointer -EFAULT. The call has the socket while it
 * sets the option, as Linux's sockopt_lock_sock.
 */
static int32_t do_setsockopt(fd_entry_t *entry, int level, int optname, uintptr_t optval_ptr,
                             int optlen)
{
    struct socket *sock;
    int32_t rc;
    int val = 0;

    if (!entry || entry->type != FD_TYPE_SOCKET || !entry->sock) {
        return not_a_socket(entry);
    }
    sock = entry->sock;
    if (optlen < 0) {
        return -EINVAL;
    }
    if (optlen >= (int)sizeof(int) && !(level == SOL_SOCKET && optname == SO_BINDTODEVICE)) {
        if (!optval_ptr ||
            copy_from_user(&val, (const void __user *)optval_ptr, sizeof(val)) != 0) {
            return -EFAULT;
        }
    } else if (optlen >= 1 && level == SOL_IP) {
        uint8_t byte;

        if (!optval_ptr || copy_from_user(&byte, (const void __user *)optval_ptr, 1) != 0) {
            return -EFAULT;
        }
        val = byte;
    }
    socket_lock(sock);
    rc = sock_option_set(sock, level, optname, optval_ptr, optlen, val);
    socket_unlock(sock);
    return rc;
}

/** getsockopt(SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS) of netlink socket
 * `sock`: the groups it has joined (`netlink_memberships`), in as many whole
 * 32-bit words as the caller's length holds, and that length set to the
 * bytes all of them need, as Linux's netlink_getsockopt answers, so that a
 * caller asks first with a null buffer and a length of 0. 0 or -EFAULT. */
static int32_t netlink_memberships_get(struct socket *sock, uintptr_t optval_ptr,
                                       uintptr_t optlen_ptr)
{
    uint32_t words[32], len, need, i;

    need = netlink_memberships(sock, words, 32) * 4u;
    if (copy_from_user(&len, (const void __user *)optlen_ptr, sizeof(len)) != 0) {
        return -EFAULT;
    }
    if ((int32_t)len < 0) {
        return -EINVAL;
    }
    for (i = 0; i < 32 && (i + 1) * 4u <= need && (i + 1) * 4u <= len; i++) {
        if (copy_to_user((void __user *)(optval_ptr + i * 4u), &words[i], 4) != 0) {
            return -EFAULT;
        }
    }
    return copy_to_user((void __user *)optlen_ptr, &need, sizeof(need)) != 0 ? -EFAULT : 0;
}

/**
 * getsockopt(2) on `sock`, which the caller has when it is a stream, as
 * `do_getsockopt` says, with `len` the caller's length.
 */
static int32_t sock_option_get(struct socket *sock, int level, int optname, uintptr_t optval_ptr,
                               uintptr_t optlen_ptr, int32_t len)
{
    uint8_t out[TCP_INFO_SIZE];
    uint32_t width = (uint32_t)sizeof(int), n;
    int32_t r;
    int val = 0;

    k_memset(out, 0, sizeof(out));
    if (level == SOL_SOCKET && optname == SO_BINDTODEVICE) {
        return bound_device_get(sock, optval_ptr, optlen_ptr, len);
    } else if (level == SOL_SOCKET && optname == SO_GET_FILTER) {
        return filter_get(sock, optval_ptr, optlen_ptr, len);
    } else if (level == SOL_SOCKET) {
        r = sol_socket_get(sock, optname, len, out, &width);
    } else if (level == SOL_NETLINK && sock->family == AF_NETLINK) {
        if (optname != NETLINK_LIST_MEMBERSHIPS) {
            return -ENOPROTOOPT;
        }
        return netlink_memberships_get(sock, optval_ptr, optlen_ptr);
    } else if (level == SOL_ICMPV6 && optname == ICMP6_FILTER) {
        return icmp6_filter_get(sock, optval_ptr, optlen_ptr);
    } else if (level == SOL_PACKET && sock->family == AF_PACKET && optname == PACKET_AUXDATA) {
        val = sock->auxdata;
        k_memcpy(out, &val, sizeof(val));
        r = 0;
    } else if (sock->family != AF_INET && sock->family != AF_INET6) {
        return -ENOPROTOOPT;
    } else if (level == SOL_RAW) {
        r = raw_option_get(sock, optname, out);
    } else if (level == IPPROTO_TCP && sock->type == SOCK_STREAM && optname == TCP_INFO) {
        tcp_info_get(sock, out);
        width = TCP_INFO_SIZE;
        r = 0;
    } else if (level == IPPROTO_TCP && sock->type == SOCK_STREAM) {
        r = tcp_option_get(sock, optname, &val);
        k_memcpy(out, &val, sizeof(val));
    } else if (level == SOL_IP && (sock->family == AF_INET || sock->type != SOCK_RAW)) {
        r = ip_option_get(sock, optname, &val, &width);
        if (r == 0 && width == sizeof(int) && len > 0 && len < (int32_t)sizeof(int) && val >= 0 &&
            val <= 255 && optname != IP_MULTICAST_IF) {
            width = 1;
            out[0] = (uint8_t)val;
        } else {
            k_memcpy(out, &val, sizeof(val));
        }
    } else if (level == SOL_IPV6 && sock->family == AF_INET6) {
        if (optname == IPV6_V6ONLY) {
            val = sock->v6only;
            r = 0;
        } else {
            r = ipv6_option_known(optname) ? ipv6_get(sock, optname, &val) : -ENOPROTOOPT;
        }
        k_memcpy(out, &val, sizeof(val));
    } else {
        return -ENOPROTOOPT;
    }
    if (r != 0) {
        return r;
    }
    n = (uint32_t)len < width ? (uint32_t)len : width;
    if (n > 0 && (!optval_ptr || copy_to_user((void __user *)optval_ptr, out, n) != 0)) {
        return -EFAULT;
    }
    if (copy_to_user((void __user *)optlen_ptr, &n, sizeof(n)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/**
 * getsockopt(2): the options `do_setsockopt` keeps, read back by the same
 * levels, and those that are only read: SOL_SOCKET's (`sol_socket_get`),
 * with SO_BINDTODEVICE's name (`bound_device_get`) and SO_GET_FILTER's
 * program (`filter_get`); a netlink socket's groups
 * (`netlink_memberships_get`); a raw ICMPv6 socket's filter
 * (`icmp6_filter_get`); a stream's TCP options (`tcp_option_get`) and its
 * struct tcp_info (`tcp_info_get`); SOL_IP's (`ip_option_get`), an int, or
 * one byte for a caller that offered fewer than an int's and a value that
 * fits, as Linux's do_ip_getsockopt answers; and SOL_IPV6's
 * (`ipv6_get`). The caller's length is read first, and the result is cut
 * to it and the length written back is what was copied. Returns 0,
 * -EINVAL for a negative length, -ENOPROTOOPT for an option of no level
 * here, or the errors of the readers, or -EFAULT.
 */
static int32_t do_getsockopt(fd_entry_t *entry, int level, int optname, uintptr_t optval_ptr,
                             uintptr_t optlen_ptr)
{
    struct socket *sock;
    int32_t len, r;

    if (!entry || entry->type != FD_TYPE_SOCKET || !entry->sock) {
        return not_a_socket(entry);
    }
    sock = entry->sock;
    if (!optlen_ptr || copy_from_user(&len, (const void __user *)optlen_ptr, sizeof(len)) != 0) {
        return -EFAULT;
    }
    if (len < 0) {
        return -EINVAL;
    }
    socket_lock(sock);
    r = sock_option_get(sock, level, optname, optval_ptr, optlen_ptr, len);
    socket_unlock(sock);
    return r;
}

/*
 * The caller's socket structures in its own layout: an i386 call's on the
 * x86-64 kernel (`in_compat_syscall`), whose msghdr has 32-bit pointers and
 * lengths and whose control messages have a 32-bit length and 4-byte
 * alignment, as Linux's MSG_CMSG_COMPAT picks them; else the kernel's own.
 * The socket calls read and write the caller's headers, vectors
 * (`iov_fetch`) and control messages through these, so that an i386 call
 * runs the same code as a native one.
 */

#if defined(IA32_SYSCALL_TABLE_SIZE)
/** Whether this call's structures are i386's. */
static int sock_compat(void)
{
    return in_compat_syscall();
}
#endif

/** The size of the caller's msghdr (syscall_internal.h). */
uint32_t msghdr_size(void)
{
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (sock_compat()) {
        return IA32_MSGHDR_LEN;
    }
#endif
    return (uint32_t)sizeof(struct kernel_msghdr);
}

/** Read the caller's msghdr (syscall_internal.h). */
int msghdr_get(struct kernel_msghdr *h, uintptr_t u)
{
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (sock_compat()) {
        return ia32_msghdr_get(h, u);
    }
#endif
    return copy_from_user(h, (const void __user *)u, sizeof(*h)) != 0 ? -EFAULT : 0;
}

/** Write back what a receive gives of `h` (syscall_internal.h). */
int msghdr_put(uintptr_t u, const struct kernel_msghdr *h)
{
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (sock_compat()) {
        return ia32_msghdr_put(u, h);
    }
#endif
    if ((h->msg_name &&
         copy_to_user((void __user *)(u + offsetof(struct kernel_msghdr, msg_namelen)),
                      &h->msg_namelen, sizeof(h->msg_namelen)) != 0) ||
        copy_to_user((void __user *)(u + offsetof(struct kernel_msghdr, msg_controllen)),
                     &h->msg_controllen, sizeof(h->msg_controllen)) != 0 ||
        copy_to_user((void __user *)(u + offsetof(struct kernel_msghdr, msg_flags)), &h->msg_flags,
                     sizeof(h->msg_flags)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/** The size of the caller's mmsghdr. */
static uint32_t mmsghdr_size(void)
{
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (sock_compat()) {
        return IA32_MMSGHDR_LEN;
    }
#endif
    return (uint32_t)sizeof(struct kernel_mmsghdr);
}

/** The offset of the count in the caller's mmsghdr. */
static uint32_t mmsg_len_off(void)
{
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (sock_compat()) {
        return IA32_MMSG_LEN_OFF;
    }
#endif
    return (uint32_t)MMSG_LEN_OFF;
}

/** The size of the caller's control message header (syscall_internal.h). */
uint32_t cmsg_hdr(void)
{
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (sock_compat()) {
        return IA32_CMSG_HDR;
    }
#endif
    return (uint32_t)CMSG_HDR;
}

/** `n` aligned as the caller's control messages are (syscall_internal.h). */
uint32_t cmsg_align(uint32_t n)
{
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (sock_compat()) {
        return IA32_CMSG_ALIGN(n);
    }
#endif
    return (uint32_t)CMSG_ALIGN(n);
}

/** Read the caller's control message header (syscall_internal.h). */
int cmsg_get(struct kernel_cmsghdr *h, uintptr_t at)
{
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (sock_compat()) {
        return ia32_cmsg_get(h, at);
    }
#endif
    return copy_from_user(h, (const void __user *)at, sizeof(*h)) != 0 ? -EFAULT : 0;
}

/** Write the caller's control message header (syscall_internal.h). */
int cmsg_put(uintptr_t at, const struct kernel_cmsghdr *h)
{
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (sock_compat()) {
        return ia32_cmsg_put(at, h);
    }
#endif
    return copy_to_user((void __user *)at, h, sizeof(*h)) != 0 ? -EFAULT : 0;
}

/** The caller's time limit (syscall_internal.h): two 64-bit words for a new
 * option, else the caller's timeval. */
int32_t sock_timeo_get(int name, uintptr_t val, uint32_t len, int64_t tv[2])
{
    if (name == SO_RCVTIMEO_NEW || name == SO_SNDTIMEO_NEW) {
        uint32_t w[4];

        if (len < sizeof(w)) {
            return -EINVAL;
        }
        if (copy_from_user(w, (const void __user *)val, sizeof(w)) != 0) {
            return -EFAULT;
        }
        tv[0] = (int64_t)((uint64_t)w[0] | (uint64_t)w[1] << 32);
        tv[1] = (int64_t)((uint64_t)w[2] | (uint64_t)w[3] << 32);
        return 0;
    }
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (sock_compat()) {
        int32_t t[2];

        if (len < sizeof(t)) {
            return -EINVAL;
        }
        if (copy_from_user(t, (const void __user *)val, sizeof(t)) != 0) {
            return -EFAULT;
        }
        tv[0] = t[0];
        tv[1] = t[1];
    } else
#endif
    {
        long t[2];

        if (len < sizeof(t)) {
            return -EINVAL;
        }
        if (copy_from_user(t, (const void __user *)val, sizeof(t)) != 0) {
            return -EFAULT;
        }
        tv[0] = t[0];
        tv[1] = t[1];
    }
    return 0;
}

/** The time limit `tv` in the layout `sock_timeo_get` reads
 * (syscall_internal.h). */
uint32_t sock_timeo_put(int name, const int64_t tv[2], uint8_t out[16])
{
    if (name == SO_RCVTIMEO_NEW || name == SO_SNDTIMEO_NEW) {
        uint32_t w[4];

        w[0] = (uint32_t)(uint64_t)tv[0];
        w[1] = (uint32_t)((uint64_t)tv[0] >> 32);
        w[2] = (uint32_t)(uint64_t)tv[1];
        w[3] = (uint32_t)((uint64_t)tv[1] >> 32);
        k_memcpy(out, w, sizeof(w));
        return (uint32_t)sizeof(w);
    }
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (sock_compat()) {
        int32_t t[2];

        t[0] = (int32_t)tv[0];
        t[1] = (int32_t)tv[1];
        k_memcpy(out, t, sizeof(t));
        return (uint32_t)sizeof(t);
    } else
#endif
    {
        long t[2];

        t[0] = (long)tv[0];
        t[1] = (long)tv[1];
        k_memcpy(out, t, sizeof(t));
        return (uint32_t)sizeof(t);
    }
}

/** Whether a receive on `sock` answers with control messages: an AF_INET6
 * UDP or raw socket that asked for one (IPV6_RECV*), an AF_INET one, or an
 * AF_INET6 one for IPv4 traffic, that asked for IP_PKTINFO, IP_RECVTTL or
 * IP_RECVTOS, a UDP, raw or packet socket that asked for a timestamp or
 * SO_RXQ_OVFL, or an AF_NETLINK one with SO_PASSCRED. */
static int rx_control(const struct socket *sock)
{
    if (sock->type == SOCK_STREAM) {
        return 0;
    }
    if (sock->family == AF_NETLINK) {
        return (sock->rxopt & SOCK_RX_CREDS) != 0;
    }
    if (sock->family == AF_PACKET && sock->auxdata) {
        return 1;
    }
    return (sock->family == AF_INET6 || sock->family == AF_INET || sock->family == AF_PACKET) &&
           (sock->rxopt != 0 || sock->rxopt4 != 0 || (sock->sockflags & SOCK_F_RXQ_OVFL));
}

/**
 * Write one control message of `level` and `type` with the `len` bytes at
 * `data` at offset `*used` of the caller's control buffer of `controllen`
 * bytes at `control`, in the caller's layout (`cmsg_put`), and move `*used`
 * past it and its padding, as far as the buffer goes, as Linux's `put_cmsg`
 * counts it. A message that does not
 * fit whole is not written and sets MSG_CTRUNC in `*mflags`, after which no
 * other is, so that what was written is a prefix of what was asked for.
 * Returns 0, or -EFAULT.
 */
static int32_t put_cmsg(uintptr_t control, uint32_t controllen, uint32_t *used, int level, int type,
                        const void *data, uint32_t len, unsigned int *mflags)
{
    struct kernel_cmsghdr hdr;
    uint32_t need = cmsg_hdr() + len;

    if ((*mflags & MSG_CTRUNC) || !control || controllen < *used || controllen - *used < need) {
        *mflags |= MSG_CTRUNC;
        return 0;
    }
    k_memset(&hdr, 0, sizeof(hdr));
    hdr.cmsg_len = need;
    hdr.cmsg_level = level;
    hdr.cmsg_type = type;
    if (cmsg_put(control + *used, &hdr) != 0 ||
        copy_to_user((void __user *)(control + *used + cmsg_hdr()), data, len) != 0) {
        return -EFAULT;
    }
    *used += cmsg_align(need);
    if (*used > controllen) {
        *used = controllen;
    }
    return 0;
}

/* SIOCGSTAMP and SIOCGSTAMPNS: the old ones of the caller's longs, the new
 * ones of two 64-bit words, _IOR(0x89, 6 or 7, long long[2]). */
#define SIOCGSTAMP_OLD   0x8906u
#define SIOCGSTAMPNS_OLD 0x8907u
#define SIOCGSTAMP_NEW   0x80108906u
#define SIOCGSTAMPNS_NEW 0x80108907u

/** The time is the one SO_TIMESTAMP reports (`sock_tstamp_put`), so that a
 * caller of either sees the same; Linux gives the time of the call instead
 * when no socket on the machine has asked for timestamps, since it then
 * stamps no datagram. */
int32_t socket_gettstamp(struct socket *sock, uint32_t request, uintptr_t arg, int *handled)
{
    uint8_t bits = SOCK_RX_TSTAMP;
    uint8_t out[16];
    uint32_t len = 0;
    int type;

    *handled = 0;
    if ((request != SIOCGSTAMP_OLD && request != SIOCGSTAMPNS_OLD && request != SIOCGSTAMP_NEW &&
         request != SIOCGSTAMPNS_NEW) ||
        (sock->family != AF_INET && sock->family != AF_INET6 && sock->family != AF_PACKET)) {
        return 0;
    }
    *handled = 1;
    if (request == SIOCGSTAMPNS_OLD || request == SIOCGSTAMPNS_NEW) {
        bits |= SOCK_RX_TSTAMPNS;
    }
    if (request == SIOCGSTAMP_NEW || request == SIOCGSTAMPNS_NEW) {
        bits |= SOCK_RX_TSNEW;
    }
    socket_lock(sock);
    if (sock->rx_any && sock->type != SOCK_STREAM) {
        len = sock_tstamp_put(bits, sock->rx_last.tsec, sock->rx_last.tnsec, &type, out);
    }
    socket_unlock(sock);
    if (len == 0) {
        return -ENOENT;
    }
    return copy_to_user((void __user *)arg, out, len) != 0 ? -EFAULT : 0;
}

/* The queue requests of a socket. FIONREAD is SIOCINQ and TIOCOUTQ is
 * SIOCOUTQ, as Linux numbers them. */
#define SOCK_FIONREAD    0x541Bu
#define SOCK_TIOCOUTQ    0x5411u
#define SOCK_SIOCATMARK  0x8905u
#define SOCK_SIOCOUTQNSD 0x894Bu

/**
 * A stream's counts are TCP's (`tcp_queue_bytes`), and SIOCATMARK is 1 when
 * the next byte is the peer's urgent one, come or still to come, read by
 * MSG_OOB or not. A datagram socket's SIOCINQ is the length of
 * the datagram a receive would take next, as Linux's udp_ioctl and
 * raw_ioctl give it, and its SIOCOUTQ is 0, since a send here has left the
 * socket by the time it returns; SIOCATMARK and SIOCOUTQNSD are not a
 * datagram socket's, as udp_ioctl does not answer them.
 */
int32_t socket_queue_ioctl(struct socket *sock, uint32_t request, uintptr_t arg, int *handled)
{
    uint32_t n = 0, flags;
    int32_t rc = 0;
    int v;

    *handled = 0;
    if (sock->family != AF_INET && sock->family != AF_INET6 && sock->family != AF_PACKET) {
        return 0;
    }
    if (sock->type == SOCK_STREAM) {
        if (request != SOCK_FIONREAD && request != SOCK_TIOCOUTQ && request != SOCK_SIOCOUTQNSD &&
            request != SOCK_SIOCATMARK) {
            return 0;
        }
        socket_lock(sock);
        if (request == SOCK_SIOCATMARK) {
            n = sock->tcb && tcp_mark_from(sock->tcb, sock->tcb->recv_head) == 0;
        } else {
            rc = tcp_queue_bytes(sock,
                                 request == SOCK_FIONREAD   ? TCP_QUEUE_IN
                                 : request == SOCK_TIOCOUTQ ? TCP_QUEUE_OUT
                                                            : TCP_QUEUE_UNSENT,
                                 &n);
        }
        socket_unlock(sock);
    } else if (request == SOCK_FIONREAD) {
        flags = net_lock();
        n = sock->rq.head ? sock->rq.head->len : 0;
        net_unlock(flags);
    } else if (request != SOCK_TIOCOUTQ) {
        return 0;
    }
    *handled = 1;
    if (rc != 0) {
        return rc;
    }
    v = n > 0x7FFFFFFFu ? 0x7FFFFFFF : (int)n;
    return copy_to_user((void __user *)arg, &v, sizeof(v)) != 0 ? -EFAULT : 0;
}

/**
 * Write the timestamp control message the socket `sock` asked for about the
 * datagram `info` describes, the time it was queued (`sock_tstamp_put`).
 * Returns 0, or -EFAULT.
 */
static int32_t put_tstamp(const struct socket *sock, const struct net_rxinfo *info,
                          uintptr_t control, uint32_t controllen, uint32_t *used,
                          unsigned int *mflags)
{
    uint8_t out[16];
    uint32_t len;
    int type;

    len = sock_tstamp_put(sock->rxopt, info->tsec, info->tnsec, &type, out);
    return put_cmsg(control, controllen, used, SOL_SOCKET, type, out, len, mflags);
}

/**
 * Write the IPv4 control messages the socket `sock` asked for about the
 * IPv4 datagram `info` describes, in the order of Linux's
 * ip_cmsg_recv_offset: IP_PKTINFO, a struct in_pktinfo of the interface it
 * came in on, the local address a reply goes from (`reply4`), and
 * its destination; IP_TTL, an int; and IP_TOS, one byte. A datagram that
 * came by the loopback gives `lo`'s index, as Linux's does. Returns 0, or
 * -EFAULT.
 */
static int32_t put_rx_control4(const struct socket *sock, const struct net_rxinfo *info,
                               uintptr_t control, uint32_t controllen, uint32_t *used,
                               unsigned int *mflags)
{
    int32_t r = 0;
    int v;

    if (sock->rxopt4 & SOCK_RX4_PKTINFO) {
        uint8_t pi[IN_PKTINFO_LEN];

        k_memset(pi, 0, sizeof(pi));
        SC_WLE32(pi, info->ifindex);
        SC_WBE32(pi + 4, info->reply4);
        SC_WBE32(pi + 8, info->dst.v4);
        r = put_cmsg(control, controllen, used, SOL_IP, IP_PKTINFO, pi, sizeof(pi), mflags);
    }
    if (r == 0 && (sock->rxopt & SOCK_RX_TTL) && info->hlim >= 0) {
        v = info->hlim;
        r = put_cmsg(control, controllen, used, SOL_IP, IP_TTL, &v, sizeof(v), mflags);
    }
    if (r == 0 && (sock->rxopt4 & SOCK_RX4_TOS) && info->tclass >= 0) {
        uint8_t tos = (uint8_t)info->tclass;

        r = put_cmsg(control, controllen, used, SOL_IP, IP_TOS, &tos, sizeof(tos), mflags);
    }
    return r;
}

/**
 * Write the control messages the socket `sock` asked for about the
 * datagram a receive took, which `rx_last` describes, in the order Linux
 * writes them: first its timestamp (`put_tstamp`) and SO_RXQ_OVFL, the
 * datagrams the queue had dropped when it was queued, a 32-bit count, when that
 * is not 0; then for a packet socket that asked for it PACKET_AUXDATA, the
 * frame's lengths and where its network header begins, with the status
 * TP_STATUS_USER, since this stack's checksums are always whole, and no
 * VLAN, as Linux's packet_recvmsg gives them; then for an AF_INET6 socket
 * IPV6_PKTINFO, its destination and the interface it came in on, an IPv4
 * one's destination mapped; then for an IPv4 datagram the IPv4 ones
 * (`put_rx_control4`), and for an IPv6 one IPV6_HOPLIMIT and IPV6_TCLASS,
 * each an int, when the datagram's are known, as Linux's udpv6_recvmsg gives
 * either kind. An AF_NETLINK socket with SO_PASSCRED gets
 * SCM_CREDENTIALS, the sender's struct ucred, all 0 for the kernel, as Linux
 * gives a uevent. Sets `*used` to the bytes of the buffer used. Returns 0, or
 * -EFAULT.
 */
static int32_t put_rx_control(struct socket *sock, uintptr_t control, uint32_t controllen,
                              uint32_t *used, unsigned int *mflags)
{
    const struct net_rxinfo *info = &sock->rx_last;
    int32_t r = 0;
    int v;

    *used = 0;
    if (sock->family == AF_NETLINK) {
        int32_t cred[3];

        (void)netlink_last_sender(sock, cred);
        return put_cmsg(control, controllen, used, SOL_SOCKET, SCM_CREDENTIALS, cred, sizeof(cred),
                        mflags);
    }
    if (sock->rxopt & SOCK_RX_TSTAMP) {
        r = put_tstamp(sock, info, control, controllen, used, mflags);
    }
    if (r == 0 && (sock->sockflags & SOCK_F_RXQ_OVFL) && info->drops != 0) {
        uint32_t drops = info->drops;

        r = put_cmsg(control, controllen, used, SOL_SOCKET, SO_RXQ_OVFL, &drops, sizeof(drops),
                     mflags);
    }
    if (r == 0 && sock->family == AF_PACKET && sock->auxdata) {
        uint8_t aux[TPACKET_AUX_LEN];

        k_memset(aux, 0, sizeof(aux));
        SC_WLE32(aux, TP_STATUS_USER);
        SC_WLE32(aux + 4, info->origlen);
        SC_WLE32(aux + 8, info->snaplen);
        aux[14] = (uint8_t)info->netoff;
        aux[15] = (uint8_t)(info->netoff >> 8);
        r = put_cmsg(control, controllen, used, SOL_PACKET, PACKET_AUXDATA, aux, sizeof(aux),
                     mflags);
    }
    if (r != 0 || sock->family == AF_PACKET) {
        return r;
    }
    if (sock->family == AF_INET6 && (sock->rxopt & SOCK_RX_PKTINFO)) {
        uint8_t pi[IN6_PKTINFO_LEN];

        net_addr_to6(info->dst, pi);
        SC_WLE32(pi + 16, info->ifindex);
        r = put_cmsg(control, controllen, used, SOL_IPV6, IPV6_PKTINFO, pi, sizeof(pi), mflags);
    }
    if (r == 0 && info->dst.family == AF_INET) {
        return put_rx_control4(sock, info, control, controllen, used, mflags);
    }
    if (r == 0 && sock->family == AF_INET6 && (sock->rxopt & SOCK_RX_HOPLIMIT) && info->hlim >= 0) {
        v = info->hlim;
        r = put_cmsg(control, controllen, used, SOL_IPV6, IPV6_HOPLIMIT, &v, sizeof(v), mflags);
    }
    if (r == 0 && sock->family == AF_INET6 && (sock->rxopt & SOCK_RX_TCLASS) && info->tclass >= 0) {
        v = info->tclass;
        r = put_cmsg(control, controllen, used, SOL_IPV6, IPV6_TCLASS, &v, sizeof(v), mflags);
    }
    return r;
}

/**
 * Read a control message of SOL_SOCKET of type `type` and `dlen` bytes at
 * `data` of a sendmsg on `sock` into `opt`, as Linux's __sock_cmsg_send
 * reads it: SO_MARK, a 32-bit mark for this send alone, which needs
 * CAP_NET_RAW or CAP_NET_ADMIN (`sock_net_capable`); SCM_RIGHTS and
 * SCM_CREDENTIALS, which a socket of the network passes over. Returns 0,
 * -EPERM, -EINVAL for a mark of another size or another type, the
 * timestamping and transmit time among them, or -EFAULT.
 */
static int32_t tx_control_socket(const struct socket *sock, int type, uintptr_t data, uint32_t dlen,
                                 struct net_txopt *opt)
{
    uint32_t mark;

    if (type == SCM_RIGHTS || type == SCM_CREDENTIALS) {
        return 0;
    }
    if (type != SO_MARK) {
        return -EINVAL;
    }
    if (!sock_net_capable(sock)) {
        return -EPERM;
    }
    if (dlen != sizeof(mark)) {
        return -EINVAL;
    }
    if (copy_from_user(&mark, (const void __user *)data, sizeof(mark)) != 0) {
        return -EFAULT;
    }
    opt->mark = mark;
    opt->marked = 1;
    return 0;
}

/**
 * Read a control message of SOL_IP of type `type` and `dlen` bytes at
 * `data` of a sendmsg on an AF_INET socket into `opt`, as Linux's
 * ip_cmsg_send reads it: IP_PKTINFO, a struct in_pktinfo whose interface,
 * when not 0, and whose local address, when not 0, the send leaves by and
 * from (`udp_tx`); IP_TTL, an int from 1 to 255; IP_TOS, an int or a byte
 * from 0 to 255. Each must be its exact size. Returns 0, -EINVAL for
 * another size, a value out of range or another type, IP_RETOPTS among
 * them, since no IP options are sent, or -EFAULT.
 */
static int32_t tx_control_ip(int type, uintptr_t data, uint32_t dlen, struct net_txopt *opt)
{
    uint8_t buf[IN_PKTINFO_LEN];
    uint32_t want = type == IP_PKTINFO ? IN_PKTINFO_LEN : (uint32_t)sizeof(int);
    int v;

    if (type == IP_TOS && dlen == 1) {
        want = 1;
    }
    if ((type != IP_PKTINFO && type != IP_TTL && type != IP_TOS) || dlen != want) {
        return -EINVAL;
    }
    if (copy_from_user(buf, (const void __user *)data, want) != 0) {
        return -EFAULT;
    }
    if (type == IP_PKTINFO) {
        opt->ifindex = (int)SC_LE32(buf);
        opt->src = net_addr4(SC_BE32(buf + 4));
        return 0;
    }
    if (want == 1) {
        v = buf[0];
    } else {
        k_memcpy(&v, buf, sizeof(v));
    }
    if (type == IP_TTL) {
        if (v < 1 || v > 255) {
            return -EINVAL;
        }
        opt->hlim = (int16_t)v;
    } else {
        if (v < 0 || v > 255) {
            return -EINVAL;
        }
        opt->tclass = (int16_t)v;
    }
    return 0;
}

/**
 * Read a control message of SOL_IPV6 of type `type` and `dlen` bytes at
 * `data` of a sendmsg on the AF_INET6 socket `sock` into `opt`:
 * IPV6_PKTINFO, a source address, :: for none, and an interface, 0 for
 * none; IPV6_HOPLIMIT and IPV6_TCLASS, each an int from -1 to 255, -1 for
 * the socket's. Returns 0, -EINVAL for another type, a message too short or
 * a value out of range, -ENODEV for an interface the socket may not name
 * (`socket_iface6`), or -EFAULT.
 */
static int32_t tx_control_ip6(const struct socket *sock, int type, uintptr_t data, uint32_t dlen,
                              struct net_txopt *opt)
{
    uint8_t buf[IN6_PKTINFO_LEN];
    uint32_t flags, want = type == IPV6_PKTINFO ? IN6_PKTINFO_LEN : (uint32_t)sizeof(int);
    int v, found;

    if ((type != IPV6_PKTINFO && type != IPV6_HOPLIMIT && type != IPV6_TCLASS) || dlen < want) {
        return -EINVAL;
    }
    if (copy_from_user(buf, (const void __user *)data, want) != 0) {
        return -EFAULT;
    }
    if (type == IPV6_PKTINFO) {
        opt->ifindex = (int)SC_LE32(buf + 16);
        flags = net_lock();
        found = opt->ifindex == 0 || socket_iface6(sock, opt->ifindex) != NULL;
        net_unlock(flags);
        if (!found) {
            return -ENODEV;
        }
        opt->src = net_addr6(buf, 0);
        return 0;
    }
    k_memcpy(&v, buf, sizeof(v));
    if (v < -1 || v > 255) {
        return -EINVAL;
    }
    if (type == IPV6_HOPLIMIT) {
        opt->hlim = (int16_t)v;
    } else {
        opt->tclass = (int16_t)v;
    }
    return 0;
}

/**
 * Read the control messages of a sendmsg on the AF_INET or AF_INET6
 * datagram socket `sock`, the `controllen` bytes at `control`, into `opt`:
 * SOL_SOCKET's (`tx_control_socket`), then SOL_IP's on an AF_INET socket
 * (`tx_control_ip`) and SOL_IPV6's on an AF_INET6 one (`tx_control_ip6`).
 * SOL_UDP's, UDP_SEGMENT among them, are refused on a UDP socket, since no
 * send here is cut into segments, and a message of another level is passed
 * over, as Linux passes it. Returns 0, -EINVAL for a header whose length is
 * short or runs past the buffer, or the errors of the readers.
 */
static int32_t get_tx_control(const struct socket *sock, uintptr_t control, uint32_t controllen,
                              struct net_txopt *opt)
{
    uint32_t off = 0;
    int udp = sock->type == SOCK_DGRAM; /* a ping socket is SOCK_RAW here */

    k_memset(opt, 0, sizeof(*opt));
    opt->src = net_addr4(0);
    opt->hlim = -1;
    opt->tclass = -1;
    while (control && controllen - off >= cmsg_hdr()) {
        struct kernel_cmsghdr hdr;
        uintptr_t data;
        uint32_t dlen;
        int32_t r = 0;

        if (cmsg_get(&hdr, control + off) != 0) {
            return -EFAULT;
        }
        if (hdr.cmsg_len < cmsg_hdr() || hdr.cmsg_len > controllen - off) {
            return -EINVAL;
        }
        data = control + off + cmsg_hdr();
        dlen = (uint32_t)(hdr.cmsg_len - cmsg_hdr());
        if (hdr.cmsg_level == SOL_SOCKET) {
            r = tx_control_socket(sock, hdr.cmsg_type, data, dlen, opt);
        } else if (hdr.cmsg_level == SOL_UDP && udp) {
            r = -EINVAL;
        } else if (hdr.cmsg_level == SOL_IP && sock->family == AF_INET) {
            r = tx_control_ip(hdr.cmsg_type, data, dlen, opt);
        } else if (hdr.cmsg_level == SOL_IPV6 && sock->family == AF_INET6) {
            r = tx_control_ip6(sock, hdr.cmsg_type, data, dlen, opt);
        }
        if (r != 0) {
            return r;
        }
        if (cmsg_align((uint32_t)hdr.cmsg_len) >= controllen - off) {
            break;
        }
        off += cmsg_align((uint32_t)hdr.cmsg_len);
    }
    return 0;
}

/**
 * Copy `n` queued bytes of the stream `sock` from `from` bytes past the next
 * unread one into the copied vector `iov` of `count` elements from `skip` bytes
 * into it, which has room for them, and leave them queued. Returns 0, or
 * -EFAULT when a page of the vector's memory cannot be written.
 */
static int stream_copy(const struct socket *sock, const struct kernel_iovec *iov, uint32_t count,
                       uint32_t skip, uint32_t from, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < count && n > 0; i++) {
        uint32_t len = (uint32_t)iov[i].iov_len;

        if (skip >= len) {
            skip -= len;
            continue;
        }
        len -= skip;
        if (len > n) {
            len = n;
        }
        if (socket_tcp_copy(sock, from, (uint8_t __user *)(iov[i].iov_base + skip), len) != 0) {
            return -EFAULT;
        }
        skip = 0;
        from += len;
        n -= len;
    }
    return 0;
}

/** The bytes from `from` past the next unread one of `sock` to the peer's
 * urgent byte, or TCP_NO_MARK (tcp.h), also with no connection. */
static uint32_t stream_mark(const struct socket *sock, uint32_t from)
{
    return sock->tcb ? tcp_mark_from(sock->tcb, sock->tcb->recv_head + from) : TCP_NO_MARK;
}

/** Whether a signal waits for a receive that has come up to the peer's urgent
 * byte with nothing taken, SIGURG above all, whose handler is to look at the
 * mark before a read goes past it: 0 for none, -EINTR, or -EAGAIN for a receive
 * that does not wait, as Linux's tcp_recvmsg_locked answers. `deadline` is the
 * receive's: with SO_RCVTIMEO set the call is not started again. The caller has
 * `sock`, whose SIGURG for this byte is posted by the answer. */
static int32_t mark_interrupted(const struct socket *sock, int nonblock, uint64_t deadline)
{
    if (sock->owner) {
        fown_wait_sent(sock->owner);
    }
    if (!signal_pending()) {
        return 0;
    }
    if (nonblock || deadline == SOCK_TIMEO_NOW) {
        return -EAGAIN;
    }
    if (deadline != 0) {
        current_proc->restart_kind = RESTART_NONE;
    }
    return -EINTR;
}

/**
 * Wait for a stream receive that has taken `copied` bytes and finds no byte at
 * `from` past the next unread one, or tell why it ends there: at once when it
 * does not wait, at the end of input and on an error. Returns 1 when there may
 * be a byte now, 0, which the bytes taken or the end of input answer, or
 * -errno. The caller has the socket, which is let go for the wait.
 */
static int32_t stream_wait(struct socket *sock, uint32_t from, uint32_t copied, int nonblock,
                           uint64_t deadline)
{
    int32_t r;

    if (copied > 0) {
        if (nonblock) {
            return 0;
        }
        tcp_window_update(sock);
        return socket_tcp_wait_more(sock, from, deadline) > 0;
    }
    r = socket_tcp_empty(sock);
    if (r != SOCK_EAGAIN || nonblock) {
        return r;
    }
    r = from > 0 ? socket_tcp_wait_more(sock, from, deadline) : socket_tcp_wait(sock, deadline);
    return r < 0 ? r : 1;
}

/**
 * The stream is read as Linux's tcp_recvmsg_locked reads it, one receive
 * buffer at a time (`socket_tcp_buffer`), until the vector is full or no
 * buffer is queued and `target` bytes are taken: one, or the vector's whole
 * length with MSG_WAITALL (net/ipv4/tcp.c:2628). With nothing taken, the
 * wait, the end of input and -EAGAIN come first; with some taken, the call
 * returns them where it would wait without MSG_WAITALL, and with it once
 * SO_RCVTIMEO's time, taken once for the whole call, has passed, on a
 * nonblocking socket, at the end of input, an error or a signal
 * (:2673-2712). Each buffer, as much of it as the vector takes, is copied,
 * which may sleep for a page of the destination, and then taken (:2737-2739,
 * 2798-2800). A destination that cannot be written leaves its buffer queued
 * whole and ends the call with the bytes taken before it, or -EFAULT when
 * there are none, as Linux leaves an sk_buff whose copy fails (:2765-2772). The
 * peer is told of the room before a wait and at the end, as tcp_cleanup_rbuf
 * is called there (:2716, 2856).
 *
 * The peer's urgent byte divides the stream. A receive that has taken bytes
 * ends before it, MSG_WAITALL's too, so that the reader can find itself at the
 * mark (SIOCATMARK); the next one begins past it, the byte itself being for
 * MSG_OOB, or with it under SO_OOBINLINE (:2703-2712, 2810-2825). `hole` is 1
 * once a receive with MSG_PEEK, which leaves the byte queued, has passed it.
 *
 * The caller has the socket, which is let go only for a wait for data, as
 * Linux's sk_wait_data lets it go (net/core/sock.c); another reader may take
 * bytes during such a wait, so the end of input is judged again after it.
 */
static int32_t stream_readv_locked(struct socket *sock, const struct kernel_iovec *iov,
                                   uint32_t iovlen, int flags, int nonblock)
{
    uint32_t i, n, want = 0, copied = 0, target, from, mark, hole = 0;
    int peek = (flags & MSG_PEEK) != 0;
    uint64_t deadline = socket_deadline(sock, 0);
    int32_t r = 0;

    for (i = 0; i < iovlen; i++) {
        want += (uint32_t)iov[i].iov_len;
    }
    target = (flags & MSG_WAITALL) && want > 0 ? want : 1u;
    for (;;) {
        from = peek ? copied + hole : 0;
        mark = stream_mark(sock, from);
        if (mark == 0) {
            r = copied > 0 ? 0 : mark_interrupted(sock, nonblock, deadline);
            if (copied > 0 || r != 0) {
                break;
            }
        }
        n = socket_tcp_buffer(sock, from);
        if (n == 0) {
            r = copied < target ? stream_wait(sock, from, copied, nonblock, deadline) : 0;
            if (r <= 0) {
                break;
            }
            r = 0;
            continue;
        }
        if (copied == want) {
            break;
        }
        if (mark == 0 && !(sock->sockflags & SOCK_F_OOBINLINE)) {
            if (peek) {
                hole = 1;
            } else {
                socket_tcp_take(sock, 1);
            }
            continue;
        }
        if (mark != 0 && n > mark) {
            n = mark;
        }
        if (n > want - copied) {
            n = want - copied;
        }
        r = stream_copy(sock, iov, iovlen, copied, from, n);
        if (r != 0) {
            break;
        }
        if (!peek) {
            socket_tcp_take(sock, n);
        }
        copied += n;
    }
    if (copied > 0 && !peek) {
        tcp_window_update(sock);
    }
    return copied > 0 ? (int32_t)copied : r;
}

/**
 * Receive with MSG_OOB in `flags` on the stream `sock`, which the caller has:
 * the peer's urgent byte alone (`socket_tcp_oob`) into the first of the
 * `iovlen` elements of `iov` that has room, and taken unless MSG_PEEK.
 * MSG_TRUNC takes it without a copy. Never waits. Returns 1, 0 for a vector of
 * no bytes or at the end of input, or -errno, -EFAULT with the byte taken; and
 * in `*mflags` MSG_OOB with the byte, and MSG_TRUNC when it had no room, as
 * Linux's tcp_recv_urg gives them.
 */
static int32_t stream_recv_oob(struct socket *sock, const struct kernel_iovec *iov, uint32_t iovlen,
                               int flags, unsigned int *mflags)
{
    uint8_t byte = 0;
    uint32_t i;
    int32_t r = socket_tcp_oob(sock, (flags & MSG_PEEK) != 0, &byte);

    *mflags = 0;
    if (r <= 0) {
        return r;
    }
    *mflags = MSG_OOB;
    for (i = 0; i < iovlen; i++) {
        if (iov[i].iov_len != 0) {
            return !(flags & MSG_TRUNC) &&
                           copy_to_user((void __user *)iov[i].iov_base, &byte, 1) != 0
                       ? -EFAULT
                       : 1;
        }
    }
    *mflags |= MSG_TRUNC;
    return 0;
}

/** `stream_readv`, with the MSG_ flags a recvmsg(2) reports in `*mflags`. */
static int32_t stream_readv_flags(fd_entry_t *entry, const struct kernel_iovec *iov,
                                  uint32_t iovlen, int flags, unsigned int *mflags)
{
    struct socket *sock = entry->sock;
    int nonblock =
        (flags & MSG_DONTWAIT) || (entry->ofd && (entry->ofd->status_flags & OFD_NONBLOCK));
    int32_t r;

    *mflags = 0;
    socket_lock(sock);
    r = (flags & MSG_OOB) ? stream_recv_oob(sock, iov, iovlen, flags, mflags)
                          : stream_readv_locked(sock, iov, iovlen, flags, nonblock);
    socket_unlock(sock);
    return r;
}

/**
 * Read the stream socket of `entry` into the copied vector `iov` of
 * `iovlen` elements with MSG_PEEK, MSG_DONTWAIT, MSG_WAITALL and MSG_OOB from
 * `flags`, for read(2), readv(2), recv(2), recvfrom(2) and recvmsg(2):
 * `stream_readv_locked` in a call that has the socket, so that no second
 * reader takes a buffer while this one copies it, as Linux's tcp_recvmsg holds
 * lock_sock across tcp_recvmsg_locked and its copies
 * (net/ipv4/tcp.c:2869-2871). Returns the bytes read or -errno.
 */
int32_t stream_readv(fd_entry_t *entry, const struct kernel_iovec *iov, uint32_t iovlen, int flags)
{
    unsigned int mflags;

    return stream_readv_flags(entry, iov, iovlen, flags, &mflags);
}

/**
 * recvmsg(2) on the stream socket `entry` with the header `hdr` read from
 * `msg_ptr`: the vector copied once, its ranges checked and its total cut
 * at MAX_RW_COUNT (`iov_import`), then read by `stream_readv_flags`, and the
 * header written back with no address and no control data, `msg_flags`
 * keeping MSG_CMSG_CLOEXEC and telling of an urgent byte, as Linux's do. The
 * copy keeps an earlier buffer that overlaps the vector list from replacing a
 * later destination. Returns the bytes read, or -errno, including -ENOMEM for
 * the vector copy.
 */
static int32_t recvmsg_stream(fd_entry_t *entry, struct kernel_msghdr *hdr, uintptr_t msg_ptr,
                              int flags)
{
    struct kernel_iovec local[8], *iov = local;
    uint32_t count = (uint32_t)hdr->msg_iovlen;
    unsigned int mflags = 0;
    long checked;
    int32_t taken;

    if (count > sizeof(local) / sizeof(local[0])) {
        iov = kmalloc((size_t)count * sizeof(*iov));
        if (!iov) {
            return -ENOMEM;
        }
    }
    checked = iov_import(iov, hdr->msg_iov, (int)count, -1);
    taken = checked < 0 ? (int32_t)checked : stream_readv_flags(entry, iov, count, flags, &mflags);
    if (iov != local) {
        kfree(iov);
    }
    if (taken < 0) {
        return taken;
    }
    hdr->msg_namelen = 0;
    hdr->msg_controllen = 0;
    hdr->msg_flags = mflags | ((unsigned int)flags & MSG_CMSG_CLOEXEC);
    return msghdr_put(msg_ptr, hdr) != 0 ? -EFAULT : taken;
}

/**
 * Receive one datagram of the socket of `entry` into the buffers of the
 * user's vector that the header `hdr` names, for `do_recvmsg`: the vector
 * copied once and each range checked to end in user space, with no page
 * brought in (`iov_import`), as Linux checks only access_ok
 * (lib/iov_iter.c:1474); then the receive (`readv_dgram`), which reports the
 * sender in `src_ip` and `src_port` and the datagram's length in `whole`. Only
 * the buffers the datagram reaches are written, and one that cannot be makes
 * the call -EFAULT with the datagram consumed, or kept with MSG_PEEK, as
 * Linux's udp_recvmsg copies no more than the datagram and drops it on a
 * failed copy (net/ipv4/udp.c:1909-1913, 1941-1949). Returns the bytes copied,
 * or -errno, -ENOMEM for the copy of a vector of more than eight buffers among
 * them.
 */
static int32_t recvmsg_dgram(fd_entry_t *entry, const struct kernel_msghdr *hdr, int flags,
                             net_addr_t *src_ip, uint16_t *src_port, int32_t *whole)
{
    struct kernel_iovec local[8], *iov = local;
    uint32_t iovlen = (uint32_t)hdr->msg_iovlen;
    int32_t taken;

    if (iovlen > sizeof(local) / sizeof(local[0])) {
        iov = kmalloc((size_t)iovlen * sizeof(*iov));
        if (!iov) {
            return -ENOMEM;
        }
    }
    taken = (int32_t)iov_import(iov, hdr->msg_iov, (int)iovlen, -1);
    if (taken >= 0) {
        taken = readv_dgram(entry, iov, (int)iovlen, src_ip, src_port, flags, whole);
    }
    if (iov != local) {
        kfree(iov);
    }
    return taken;
}

/**
 * Return the oldest ICMP error as a Linux MSG_ERRQUEUE receive. Its quote
 * supplies the payload and destination, and the control message carries
 * the error and the ICMP source. Return bytes copied or a negative errno.
 */
static int32_t recvmsg_error(struct socket *sock, struct kernel_msghdr *hdr, uintptr_t msg,
                             int flags)
{
    struct kernel_iovec local[8], *iov = local;
    int count = (int)hdr->msg_iovlen;
    struct sock_dgram *d;
    struct {
        struct net_rxerror err;
        uint8_t offender[SOCKADDR_IN6_LEN];
    } control;
    uint8_t addr[SOCKADDR_IN6_LEN];
    uint32_t held, addr_len, give, used = 0;
    int family, level, option;
    long rc;

    if (count > (int)(sizeof(local) / sizeof(local[0]))) {
        iov = kmalloc((size_t)count * sizeof(*iov));
        if (!iov) {
            return -ENOMEM;
        }
    }
    rc = iov_import(iov, hdr->msg_iov, count, -1);
    if (rc < 0) {
        goto out;
    }
    held = net_lock();
    d = sock_dgq_pop(&sock->errq);
    if (d) {
        sock->so_error = sock->errq.head ? (int)sock->errq.head->error.error : 0;
    }
    net_unlock(held);
    if (!d) {
        rc = -EAGAIN;
        goto out;
    }
    rc = dgram_spread(iov, count, SOCK_DGRAM_DATA(d), d->len);
    if (rc < 0) {
        goto drop;
    }
    hdr->msg_flags = MSG_ERRQUEUE | ((unsigned int)flags & MSG_CMSG_CLOEXEC);
    if ((uint32_t)rc < d->len) {
        hdr->msg_flags |= MSG_TRUNC;
    }
    addr_len = sockaddr_len_of(sock);
    give = (uint32_t)hdr->msg_namelen;
    if (give > addr_len) {
        give = addr_len;
    }
    inet_endpoint_out(addr, sock->family, d->src, d->port);
    hdr->msg_namelen = hdr->msg_name ? (int)addr_len : 0;
    if (hdr->msg_name && give && copy_to_user((void __user *)hdr->msg_name, addr, give) != 0) {
        rc = -EFAULT;
        goto drop;
    }
    family = d->error.origin == NET_ERR_ICMP6 || sock->family == AF_INET6 ? AF_INET6 : AF_INET;
    level = family == AF_INET6 ? SOL_IPV6 : SOL_IP;
    option = family == AF_INET6 ? IPV6_RECVERR : IP_RECVERR;
    control.err = d->error;
    addr_len = family == AF_INET6 ? SOCKADDR_IN6_LEN : SOCKADDR_IN_LEN;
    inet_endpoint_out(control.offender, (uint16_t)family, d->info.dst, 0);
    if (put_cmsg(hdr->msg_control, (uint32_t)hdr->msg_controllen, &used, level, option, &control,
                 (uint32_t)sizeof(control.err) + addr_len, &hdr->msg_flags) != 0) {
        rc = -EFAULT;
        goto drop;
    }
    hdr->msg_controllen = used;
    if (msghdr_put(msg, hdr) != 0) {
        rc = -EFAULT;
    }
drop:
    kfree(d);
out:
    if (iov != local) {
        kfree(iov);
    }
    return (int32_t)rc;
}

/**
 * Receive one datagram, or a stream's bytes, into a scatter list (recvmsg,
 * socketcall 17).
 *
 * A connected stream socket is read as recv(2) reads it, the buffers filled
 * in order by `recvmsg_stream`, with MSG_DONTWAIT, O_NONBLOCK, MSG_PEEK and
 * MSG_WAITALL honoured, and no address or control data reported.
 * QEMU reads its socket channels, QMP's among them, this way.
 *
 * A DHCP client reads its packet socket through `recvmsg`, not `read`, so
 * that it can look for `PACKET_AUXDATA` in the control data. The control
 * buffer is answered with a length of zero, the true answer, but on a socket
 * that asked for control messages (`rx_control`), which `put_rx_control`
 * writes; a message that does not fit sets MSG_CTRUNC, and the buffer is
 * checked before the datagram is taken.
 *
 * A datagram longer than the buffers is cut, and `msg_flags` says so with
 * MSG_TRUNC; with MSG_TRUNC in `flags` the call answers the datagram's whole
 * length, which netlink's programs, iproute2's ip among them, use with
 * MSG_PEEK and no buffer before they read a message.
 *
 * The sender is reported through `msg_name`: a `sockaddr_in` for an AF_INET
 * socket, and for a packet socket the `sockaddr_ll` the frame came from, with
 * the sender's hardware address and who the frame was addressed to. A struct
 * sockaddr_in is 16 bytes (family, port, address, and eight bytes of padding
 * a caller may compare against sizeof) and a sockaddr_ll is 20. Either is
 * written whole where it fits and truncated where the caller's buffer is
 * smaller, and `msg_namelen` is the true length either way, which is what
 * Linux does and how a caller learns its buffer was too small; it is zero
 * for a packet socket that has no sender to report.
 *
 * The vector is copied once, and the copy, with its cut lengths, serves the
 * transfer. Its buffers are checked only to lie below the top of user space
 * (`iov_import`), as Linux's import checks them: the datagram is copied into
 * as many of them as it fills, and a copy that fails makes the call -EFAULT
 * with the datagram taken, or kept with MSG_PEEK, as readv(2) fails
 * (`readv_dgram`), so that a bad buffer the datagram does not reach is no
 * error and one on an empty socket waits, or answers -EAGAIN. The address
 * and the control buffer are checked before the datagram is taken, and of
 * the address only what will be written, twenty bytes for a packet socket
 * and sixteen for an AF_INET one, however much the caller declared, since
 * checking the whole declared capacity would fail a call whose address
 * fits.
 *
 * Returns the bytes taken, or with MSG_TRUNC the datagram's whole length, or
 * -errno: -EOPNOTSUPP on a socket that is neither a stream, a datagram nor a
 * raw socket, or on the raw descriptor that takes only ioctls, -EINVAL for
 * more than IOV_MAX_LOCAL buffers or a buffer of a negative length
 * (`iov_import`), -EFAULT, -ENOMEM for the copy of a vector of more than
 * eight buffers, or the error of the receive.
 */
static int32_t do_recvmsg(fd_entry_t *entry, uintptr_t msg_ptr, int flags)
{
    struct kernel_msghdr hdr;
    uintptr_t name_ptr;
    uint32_t namelen;
    uint32_t addr_len, addr_give;
    net_addr_t src_ip;
    uint16_t src_port = 0;
    int32_t taken;
    int32_t whole = 0;

    k_memset(&src_ip, 0, sizeof(src_ip));
    if (msghdr_get(&hdr, msg_ptr) != 0) {
        return -EFAULT;
    }
    if (!entry || entry->type != FD_TYPE_SOCKET || !entry->sock) {
        return not_a_socket(entry);
    }
    if ((entry->sock->type != SOCK_DGRAM && entry->sock->type != SOCK_RAW &&
         entry->sock->type != SOCK_STREAM) ||
        sock_is_query(entry->sock)) {
        return -EOPNOTSUPP;
    }

    name_ptr = hdr.msg_name;
    namelen = (uint32_t)hdr.msg_namelen;
    if (hdr.msg_iovlen > IOV_MAX_LOCAL) {
        return -EINVAL;
    }

    if (!user_buffer_ok(msg_ptr, msghdr_size(), 1)) {
        return -EFAULT;
    }
    if (flags & MSG_ERRQUEUE) {
        if (entry->sock->type == SOCK_STREAM ||
            (entry->sock->family != AF_INET && entry->sock->family != AF_INET6)) {
            return -EAGAIN;
        }
        return recvmsg_error(entry->sock, &hdr, msg_ptr, flags);
    }
    if (entry->sock->type == SOCK_STREAM) {
        return recvmsg_stream(entry, &hdr, msg_ptr, flags);
    }
    if (rx_control(entry->sock) && hdr.msg_control && hdr.msg_controllen > 0 &&
        (hdr.msg_controllen > 0x7FFFFFFFu ||
         !user_buffer_ok(hdr.msg_control, (uint32_t)hdr.msg_controllen, 1))) {
        return -EFAULT;
    }
    addr_len = sockaddr_len_of(entry->sock);
    addr_give = namelen < addr_len ? namelen : addr_len;
    if (name_ptr && addr_give > 0 && !user_buffer_ok(name_ptr, addr_give, 1)) {
        return -EFAULT;
    }
    taken = recvmsg_dgram(entry, &hdr, flags, &src_ip, &src_port, &whole);
    if (taken < 0) {
        return taken;
    }

    if (name_ptr && addr_len > 0) {
        uint8_t sa[SOCKADDR_IN6_LEN];

        k_memset(sa, 0, sizeof(sa));
        if (entry->sock->family == AF_NETLINK) {
            netlink_sender(entry->sock, sa);
        } else if (entry->sock->family == AF_PACKET) {
            if (packet_last_addr(entry->sock, sa) == 0) {
                addr_len = 0;
                addr_give = 0;
            }
        } else {
            inet_sender_out(sa, entry->sock->family, src_ip, src_port, &addr_len, &addr_give);
        }
        if (addr_give > 0 && copy_to_user((void __user *)name_ptr, sa, addr_give) != 0) {
            return -EFAULT;
        }
    }
    hdr.msg_namelen = (int)addr_len;
    hdr.msg_flags =
        (whole > taken ? (unsigned int)MSG_TRUNC : 0u) | ((unsigned int)flags & MSG_CMSG_CLOEXEC);
    if (rx_control(entry->sock)) {
        uint32_t used;

        if (put_rx_control(entry->sock, hdr.msg_control, (uint32_t)hdr.msg_controllen, &used,
                           &hdr.msg_flags) != 0) {
            return -EFAULT;
        }
        hdr.msg_controllen = used;
    } else {
        hdr.msg_controllen = 0;
    }
    if (msghdr_put(msg_ptr, &hdr) != 0) {
        return -EFAULT;
    }
    return (flags & MSG_TRUNC) ? whole : taken;
}

/**
 * sendmsg(2) on the stream socket of `entry`: the vector of `iovlen`
 * elements at `iov_user` copied once, its ranges checked and its total cut at
 * MAX_RW_COUNT (`iov_import`), as Linux's import_iovec does before a byte is
 * sent, and then sent (`stream_writev`). Returns the bytes sent, or -errno,
 * including -ENOMEM for the vector's copy.
 */
static int32_t sendmsg_stream(fd_entry_t *entry, uintptr_t iov_user, uint32_t iovlen, int flags)
{
    struct kernel_iovec local[8], *iov = local;
    long checked;
    int32_t rc;

    if (iovlen > sizeof(local) / sizeof(local[0])) {
        iov = kmalloc((size_t)iovlen * sizeof(*iov));
        if (!iov) {
            return -ENOMEM;
        }
    }
    checked = iov_import(iov, iov_user, (int)iovlen, -1);
    rc = checked < 0 ? (int32_t)checked : stream_writev(entry, iov, iovlen, flags);
    if (iov != local) {
        kfree(iov);
    }
    return rc;
}

/** The control messages of the sendmsg header `hdr` on `sock`, into
 * `*txopt` with `*opt` pointing at it, or `*opt` NULL when none apply: on
 * an AF_INET or AF_INET6 socket that is not a stream (`get_tx_control`).
 * Returns 0, -EINVAL for a control length past 2^31 - 1, or the errors of
 * `get_tx_control`. */
static int32_t sendmsg_control(const struct socket *sock, const struct kernel_msghdr *hdr,
                               struct net_txopt *txopt, const struct net_txopt **opt)
{
    int32_t rc;

    *opt = 0;
    if ((sock->family != AF_INET && sock->family != AF_INET6) || sock->type == SOCK_STREAM ||
        !hdr->msg_control || hdr->msg_controllen == 0) {
        return 0;
    }
    if (hdr->msg_controllen > 0x7FFFFFFFu) {
        return -EINVAL;
    }
    rc = get_tx_control(sock, hdr->msg_control, (uint32_t)hdr->msg_controllen, txopt);
    if (rc == 0) {
        *opt = txopt;
    }
    return rc;
}

int32_t socket_writev(fd_entry_t *entry, const struct kernel_iovec *iov, int count)
{
    int32_t rc;

    if (entry->sock->type == SOCK_STREAM) {
        return stream_writev(entry, iov, (uint32_t)count, 0);
    }
    if (sock_is_query(entry->sock)) {
        return -EOPNOTSUPP;
    }
    if (entry->sock->family == AF_NETLINK) {
        return send_message(entry->sock, iov, (uint32_t)count, 0, 0, 0);
    }
    socket_lock(entry->sock);
    rc = send_message(entry->sock, iov, (uint32_t)count, 0, 0, 0);
    socket_unlock(entry->sock);
    return rc;
}

/**
 * sendmsg(2) on an AF_INET, AF_INET6, packet or netlink socket: the
 * caller's buffers in order, as one send. A stream sends them one after
 * another and stops at the first that goes short; another socket
 * gathers up to IOV_MAX_LOCAL, Linux's 1024, into one message, of at most
 * 65535 bytes or `NETLINK_SEND_MAX`. On a UDP or raw socket of either family
 * the control messages apply to this send alone (`get_tx_control`); on another
 * socket they are passed over. Returns the bytes sent, a stream's count before
 * a failure, or -errno: -EMSGSIZE for too many buffers or bytes, -ENOMEM for a
 * vector past eight buffers or the gathered message, an error of
 * `get_tx_control`, or the send's.
 */
static int32_t do_sendmsg(fd_entry_t *entry, uintptr_t msg_ptr, int flags)
{
    struct kernel_msghdr hdr;
    struct net_txopt txopt;
    const struct net_txopt *opt = 0;
    struct kernel_iovec local[8], *iov = local;
    struct socket *sock;
    uintptr_t iov_user, name_ptr;
    uint32_t iovlen, namelen, i;
    int32_t rc;

    if (msghdr_get(&hdr, msg_ptr) != 0) {
        return -EFAULT;
    }
    if (!entry || entry->type != FD_TYPE_SOCKET || !entry->sock) {
        return not_a_socket(entry);
    }
    sock = entry->sock;
    name_ptr = hdr.msg_name;
    namelen = (uint32_t)hdr.msg_namelen;
    iov_user = hdr.msg_iov;
    if (hdr.msg_iovlen > IOV_MAX_LOCAL) {
        return -EMSGSIZE;
    }
    iovlen = (uint32_t)hdr.msg_iovlen;
    rc = sendmsg_control(sock, &hdr, &txopt, &opt);
    if (rc != 0) {
        return rc;
    }
    if (sock->type == SOCK_STREAM) {
        return sendmsg_stream(entry, iov_user, iovlen, flags);
    }
    if (iovlen > sizeof(local) / sizeof(local[0])) {
        iov = kmalloc((size_t)iovlen * sizeof(*iov));
        if (!iov) {
            return -ENOMEM;
        }
    }
    rc = 0;
    for (i = 0; i < iovlen && rc == 0; i++) {
        if (iov_fetch(&iov[i], iov_user, i) != 0) {
            rc = -EFAULT;
        }
    }
    if (rc == 0 && sock_is_query(sock)) {
        rc = -EOPNOTSUPP;
    } else if (rc == 0) {
        rc = send_message(sock, iov, iovlen, name_ptr, (int)namelen, opt);
    }
    if (iov != local) {
        kfree(iov);
    }
    return rc;
}

/** The backlog a listen given `backlog` sets: at most `net_somaxconn`, which a
 * negative one gets too, as in Linux's __sys_listen_socket. */
static int listen_backlog(int backlog)
{
    return (uint32_t)backlog > (uint32_t)net_somaxconn ? net_somaxconn : backlog;
}

/** The calls on an AF_UNIX socket, which ipc/unix.c answers; -EOPNOTSUPP
 * for a sub-call it does not have. */
static int32_t unix_call(int call, fd_entry_t *e, const unsigned long *args)
{
    switch (call) {
    case SC_BIND:
        return unix_bind(e, args[1], (uint32_t)args[2]);
    case SC_CONNECT:
        return unix_connect(e, args[1], (uint32_t)args[2]);
    case SC_LISTEN:
        return unix_listen(e, listen_backlog((int)args[1]));
    case SC_ACCEPT:
        return unix_accept(e, args[1], args[2], 0);
    case SC_ACCEPT4:
        return unix_accept(e, args[1], args[2], (int)args[3]);
    case SC_GETSOCKNAME:
        return unix_getname(e, args[1], args[2], 0);
    case SC_GETPEERNAME:
        return unix_getname(e, args[1], args[2], 1);
    case SC_SEND:
        return unix_sendto(e, args[1], USER_RW_LEN(args[2]), (int)args[3], 0, 0);
    case SC_RECV:
        return unix_recvfrom(e, args[1], USER_RW_LEN(args[2]), (int)args[3], 0, 0);
    case SC_SENDTO:
        return unix_sendto(e, args[1], USER_RW_LEN(args[2]), (int)args[3], args[4],
                           (uint32_t)args[5]);
    case SC_RECVFROM:
        return unix_recvfrom(e, args[1], USER_RW_LEN(args[2]), (int)args[3], args[4], args[5]);
    case SC_SHUTDOWN:
        return unix_shutdown(e, (int)args[1]);
    case SC_SETSOCKOPT:
        return unix_setsockopt(e, (int)args[1], (int)args[2], args[3], (uint32_t)args[4]);
    case SC_GETSOCKOPT:
        return unix_getsockopt(e, (int)args[1], (int)args[2], args[3], args[4]);
    case SC_SENDMSG:
        return unix_sendmsg(e, args[1], (int)args[2]);
    case SC_RECVMSG:
        return unix_recvmsg(e, args[1], (int)args[2]);
    default:
        return -EOPNOTSUPP;
    }
}

/** socket(2) and socketpair(2) of AF_UNIX: the type with its SOCK_CLOEXEC and
 * SOCK_NONBLOCK bits taken off, and any other bit -EINVAL. */
static int32_t unix_make(int call, const unsigned long *args)
{
    uint32_t flags = (uint32_t)args[1] & ~(uint32_t)SOCK_TYPE_MASK;
    int type = (int)(args[1] & SOCK_TYPE_MASK);

    if (flags & ~(uint32_t)(SOCK_CLOEXEC | SOCK_NONBLOCK)) {
        return -EINVAL;
    }
    if (call == SC_SOCKETPAIR) {
        return unix_socketpair(type, (int)args[2], (int)flags, args[3]);
    }
    return unix_socket(type, (int)args[2], (int)flags);
}

/** Whether the message of the caller's msghdr at `u` has bytes left after
 * the `sent` a send took of it, as Linux's msg_data_left tells; 0 when the
 * header or its vector cannot be read, which the send has already found. */
static int msg_left(uintptr_t u, uint32_t sent)
{
    struct kernel_msghdr hdr;
    struct kernel_iovec iov;
    uint64_t total = 0;
    uint32_t i;

    if (msghdr_get(&hdr, u) != 0 || hdr.msg_iovlen > IOV_MAX_LOCAL) {
        return 0;
    }
    for (i = 0; i < (uint32_t)hdr.msg_iovlen; i++) {
        if (iov_fetch(&iov, hdr.msg_iov, i) != 0) {
            return 0;
        }
        total += iov.iov_len;
        if (total > sent) {
            return 1;
        }
    }
    return 0;
}

/**
 * sendmmsg(2): sendmsg on the socket `fd` with `flags` for each of the
 * `vlen` headers of the caller's mmsghdr array at `vec`, at most MMSG_MAX,
 * storing each message's count in its header, as Linux's does; glibc's
 * resolver sends its two queries with it. A message sent in part ends the
 * call. Returns the messages sent, or the first error when none was.
 */
static int32_t mmsg_send(unsigned long fd, uintptr_t vec, uint32_t vlen, unsigned long flags)
{
    unsigned long sub[3];
    uint32_t done = 0, size = mmsghdr_size();
    int32_t rc = 0;

    if (vlen > MMSG_MAX) {
        vlen = MMSG_MAX;
    }
    sub[0] = fd;
    sub[2] = flags;
    while (done < vlen) {
        sub[1] = vec + done * size;
        rc = socket_call(SC_SENDMSG, sub);
        if (rc < 0) {
            break;
        }
        if (copy_to_user((void __user *)(sub[1] + mmsg_len_off()), &rc, sizeof(rc)) != 0) {
            rc = -EFAULT;
            break;
        }
        done++;
        if (msg_left(sub[1], (uint32_t)rc)) {
            break;
        }
    }
    return done > 0 ? (int32_t)done : rc;
}

/**
 * recvmmsg(2): recvmsg on the socket `fd` with `flags` into each of the
 * `vlen` headers at `vec`, at most MMSG_MAX, storing each message's count
 * in its header, as Linux's do_recvmmsg does. Each receive waits as the
 * socket's would, unless MSG_WAITFORONE, after which none waits once a
 * message has come. A receive with MSG_OOB is the last, since one urgent byte
 * is all there is. With the timeout `ts`, seconds and nanoseconds, the call
 * ends after the message during which it ran out, and `ts` is left the time
 * that remains, 0 once it has run out; as on Linux, it does not end a wait
 * for a message. Returns the messages received, the first error when none
 * was, or -EINVAL for a timeout out of range.
 */
static int32_t mmsg_recv(unsigned long fd, uintptr_t vec, uint32_t vlen, unsigned long flags,
                         int64_t *ts)
{
    unsigned long sub[3];
    uint32_t done = 0, size = mmsghdr_size();
    int64_t end_s = 0, end_ns = 0, now_s, now_ns;
    int32_t rc = 0;

    if (ts) {
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) {
            return -EINVAL;
        }
        rtc_monotonic(&now_s, &now_ns);
        end_s = ts[0] > 0x3FFFFFFFFFFFFFFFLL - now_s ? 0x3FFFFFFFFFFFFFFFLL : now_s + ts[0];
        end_ns = now_ns + ts[1];
        if (end_ns >= 1000000000) {
            end_ns -= 1000000000;
            end_s++;
        }
    }
    if (vlen > MMSG_MAX) {
        vlen = MMSG_MAX;
    }
    sub[0] = fd;
    sub[2] = flags & ~MSG_WAITFORONE;
    while (done < vlen) {
        sub[1] = vec + done * size;
        rc = socket_call(SC_RECVMSG, sub);
        if (rc < 0) {
            break;
        }
        if (copy_to_user((void __user *)(sub[1] + mmsg_len_off()), &rc, sizeof(rc)) != 0) {
            rc = -EFAULT;
            break;
        }
        done++;
        if (flags & MSG_WAITFORONE) {
            sub[2] |= MSG_DONTWAIT;
        }
        if (ts) {
            rtc_monotonic(&now_s, &now_ns);
            ts[0] = end_s - now_s;
            ts[1] = end_ns - now_ns;
            if (ts[1] < 0) {
                ts[1] += 1000000000;
                ts[0]--;
            }
            if (ts[0] < 0) {
                ts[0] = 0;
                ts[1] = 0;
            }
            if (ts[0] == 0 && ts[1] == 0) {
                break;
            }
        }
        if (flags & MSG_OOB) {
            break;
        }
    }
    return done > 0 ? (int32_t)done : rc;
}

/** Read a recvmmsg timeout at `u` into `ts`: with `wide` Linux's
 * __kernel_timespec of a 32-bit caller's _time64 call, the high word of its
 * nanoseconds dropped as get_timespec64 drops it, else the caller's struct
 * timespec of longs, two 32-bit words for an i386 call. 0 or -EFAULT. */
static int mmsg_ts_get(uintptr_t u, int wide, int64_t ts[2])
{
    if (wide) {
        uint32_t w[4];

        if (copy_from_user(w, (const void __user *)u, sizeof(w)) != 0) {
            return -EFAULT;
        }
        ts[0] = (int64_t)((uint64_t)w[0] | (uint64_t)w[1] << 32);
        ts[1] = (int64_t)w[2];
        return 0;
    }
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (sock_compat()) {
        int32_t t[2];

        if (copy_from_user(t, (const void __user *)u, sizeof(t)) != 0) {
            return -EFAULT;
        }
        ts[0] = t[0];
        ts[1] = t[1];
    } else
#endif
    {
        long t[2];

        if (copy_from_user(t, (const void __user *)u, sizeof(t)) != 0) {
            return -EFAULT;
        }
        ts[0] = t[0];
        ts[1] = t[1];
    }
    return 0;
}

/** Write the time `ts` left of a recvmmsg timeout back to `u`, in the
 * layout `mmsg_ts_get` read; 0 or -EFAULT. */
static int mmsg_ts_put(uintptr_t u, int wide, const int64_t ts[2])
{
    if (wide) {
        uint32_t w[4];

        w[0] = (uint32_t)(uint64_t)ts[0];
        w[1] = (uint32_t)((uint64_t)ts[0] >> 32);
        w[2] = (uint32_t)ts[1];
        w[3] = 0;
        return copy_to_user((void __user *)u, w, sizeof(w)) != 0 ? -EFAULT : 0;
    }
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (sock_compat()) {
        int32_t t[2];

        t[0] = (int32_t)ts[0];
        t[1] = (int32_t)ts[1];
        return copy_to_user((void __user *)u, t, sizeof(t)) != 0 ? -EFAULT : 0;
    } else
#endif
    {
        long t[2];

        t[0] = (long)ts[0];
        t[1] = (long)ts[1];
        return copy_to_user((void __user *)u, t, sizeof(t)) != 0 ? -EFAULT : 0;
    }
}

/** recvmmsg with its arguments `args`, the timeout at `args[4]` or none, in
 * the layout `wide` picks (`mmsg_ts_get`), which is written back with the
 * time left when a message came. */
static int32_t recvmmsg_call(const unsigned long *args, int wide)
{
    int64_t ts[2];
    uintptr_t uts = args[4];
    int32_t n;

    if (uts && mmsg_ts_get(uts, wide, ts) != 0) {
        return -EFAULT;
    }
    n = mmsg_recv(args[0], args[1], (uint32_t)args[2], args[3], uts ? ts : NULL);
    if (n > 0 && uts && mmsg_ts_put(uts, wide, ts) != 0) {
        return -EFAULT;
    }
    return n;
}

/** The argument words of socketcall's sub-call `call`, 0 for none it has
 * (syscall_internal.h). */
int socketcall_nargs(int call)
{
    switch (call) {
    case SC_PING:
        return 1;
    case SC_LISTEN:
    case SC_SHUTDOWN:
        return 2;
    case SC_PING_DATA:
    case SC_SOCKET:
    case SC_BIND:
    case SC_CONNECT:
    case SC_ACCEPT:
    case SC_GETSOCKNAME:
    case SC_GETPEERNAME:
    case SC_RECVMSG:
    case SC_SENDMSG:
        return 3;
    case SC_PING6:
    case SC_SOCKETPAIR:
    case SC_SEND:
    case SC_RECV:
    case SC_ACCEPT4:
    case SC_SENDMMSG:
        return 4;
    case SC_SETSOCKOPT:
    case SC_GETSOCKOPT:
    case SC_RECVMMSG:
        return 5;
    case SC_SENDTO:
    case SC_RECVFROM:
        return 6;
    default:
        return 0;
    }
}

/**
 * Multiplexed socket syscall (socketcall).
 *
 * Its arguments are the SC_* sub-call number and a user pointer to its argument
 * array, of longs. Copies as many as the sub-call takes in one fault-checked
 * read, then dispatches through `socket_call`. Returns its result,
 * -EINVAL for an unknown sub-call, or -EFAULT.
 */
long sys_socketcall(isr_params_t *params)
{
    int call = (int)SC_ARG(params, 0);
    uintptr_t argp = SC_ARG(params, 1);
    unsigned long args[6];
    int nargs = socketcall_nargs(call);

    if (nargs == 0) {
        return -EINVAL;
    }
    if (copy_from_user(args, (const void __user *)argp, (uint32_t)nargs * sizeof(args[0])) != 0) {
        return -EFAULT;
    }
    return socket_call(call, args);
}

/** Whether the message call `call` with `args` passes MSG_CMSG_COMPAT, which
 * Linux keeps for its own i386 calls and refuses from a native one. */
static int cmsg_compat_refused(int call, const unsigned long *args)
{
    unsigned long flags;

    if (call == SC_SENDMSG || call == SC_RECVMSG) {
        flags = args[2];
    } else if (call == SC_SENDMMSG || call == SC_RECVMMSG) {
        flags = args[3];
    } else {
        return 0;
    }
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (sock_compat()) {
        return 0;
    }
#endif
    return (flags & MSG_CMSG_COMPAT) != 0;
}

/** Run sub-call `call` with its arguments `args` on the socket of the
 * network that `e` is a descriptor of, NULL for a call that takes none. */
static int32_t socket_run(int call, fd_entry_t *e, const unsigned long *args)
{
    switch (call) {
    case SC_SOCKET:
        return socket_with_flags((int)args[0], (int)args[1], (int)args[2]);
    case SC_BIND:
        return do_bind(e, args[1], (int)args[2]);
    case SC_SENDTO:
        return do_sendto(e, args[1], (int)USER_RW_LEN(args[2]), (int)args[3], args[4],
                         (int)args[5]);
    case SC_RECVFROM:
        return do_recvfrom(e, args[1], (int)USER_RW_LEN(args[2]), (int)args[3], args[4], args[5]);
    case SC_CONNECT:
        return do_connect(e, args[1], (int)args[2]);
    case SC_LISTEN:
        return do_listen(e, listen_backlog((int)args[1]));
    case SC_ACCEPT:
        return do_accept(e, args[1], args[2], 0);
    case SC_ACCEPT4:
        return do_accept(e, args[1], args[2], (uint32_t)args[3]);
    case SC_GETSOCKNAME:
        return do_getsockname(e, args[1], args[2]);
    case SC_GETPEERNAME:
        return do_getpeername(e, args[1], args[2]);
    case SC_SHUTDOWN:
        return do_shutdown(e, (int)args[1]);
    case SC_SETSOCKOPT:
        return do_setsockopt(e, (int)args[1], (int)args[2], args[3], (int)args[4]);
    case SC_GETSOCKOPT:
        return do_getsockopt(e, (int)args[1], (int)args[2], args[3], args[4]);
    case SC_SEND:
        return do_send(e, args[1], (int)USER_RW_LEN(args[2]), (int)args[3]);
    case SC_RECV:
        return do_recv(e, args[1], (int)USER_RW_LEN(args[2]), (int)args[3]);
    case SC_RECVMSG:
        return do_recvmsg(e, args[1], (int)args[2]);
    case SC_SENDMSG:
        return do_sendmsg(e, args[1], (int)args[2]);
    default:
        return -EINVAL;
    }
}

/** Whether sub-call `call` on the datagram, raw, packet or netlink socket of
 * `e` has the socket for the whole of it, so that what one call finds, takes
 * and reports is of one state of it. A stream's calls take their socket
 * themselves, and so do shutdown, getpeername and the options, and a netlink
 * send goes without (`netlink_send`). */
static int call_has_socket(int call, const fd_entry_t *e)
{
    if (!fd_is_net(e) || e->sock->type == SOCK_STREAM) {
        return 0;
    }
    switch (call) {
    case SC_SEND:
    case SC_SENDTO:
    case SC_SENDMSG:
        return e->sock->family != AF_NETLINK;
    case SC_BIND:
    case SC_CONNECT:
    case SC_GETSOCKNAME:
    case SC_RECV:
    case SC_RECVFROM:
    case SC_RECVMSG:
        return 1;
    default:
        return 0;
    }
}

/** `socket_run` with the socket taken for the calls that `call_has_socket`
 * names, as Linux's udp_sendmsg and packet_bind take lock_sock. */
static int32_t socket_run_held(int call, fd_entry_t *e, const unsigned long *args)
{
    int32_t rc;

    if (!call_has_socket(call, e)) {
        return socket_run(call, e, args);
    }
    socket_lock(e->sock);
    rc = socket_run(call, e, args);
    socket_unlock(e->sock);
    return rc;
}

/**
 * Run a call of a local socket, with `local`, or of a socket of the network.
 * The locks of unix.c, or the socket's own, guard the whole operation. The
 * descriptor lookup holds the socket's description across this call.
 */
static int32_t socket_by_family(int call, fd_entry_t *e, const unsigned long *args, int local)
{
    if (!local) {
        return socket_run_held(call, e, args);
    }
    return e ? unix_call(call, e, args) : unix_make(call, args);
}

/**
 * Whether sub-call `call` with the arguments `args` on the descriptor `e` is
 * a recv(2), or a recvfrom(2) with no address, that finds a TCP socket empty
 * and does not wait, by MSG_DONTWAIT or O_NONBLOCK: the answer is -EAGAIN.
 * Takes no lock. A range past user memory answers no, so that the call
 * itself fails it with -EFAULT first, as `do_recv` and `do_recvfrom` do, and
 * one with MSG_OOB does not look at the queue.
 */
static int recv_finds_empty(int call, const unsigned long *args, const fd_entry_t *e)
{
    if ((call != SC_RECV && (call != SC_RECVFROM || args[4] != 0)) || !e ||
        e->type != FD_TYPE_SOCKET || !e->sock || !SOCKET_EMPTY(e->sock) ||
        ((int)args[3] & MSG_OOB)) {
        return 0;
    }
    return (((int)args[3] & MSG_DONTWAIT) || (e->ofd && (e->ofd->status_flags & OFD_NONBLOCK))) &&
           user_span_ok(args[1], USER_RW_LEN(args[2]));
}

/** The result `rc` of the sub-call `call` on the socket `e`, returned as it is:
 * a send that found no room has the owner of a socket with O_ASYNC told of the
 * next (`fasync_no_room`). */
static int32_t send_ended(int call, fd_entry_t *e, int32_t rc)
{
    if (e && rc == -EAGAIN && (call == SC_SEND || call == SC_SENDTO || call == SC_SENDMSG)) {
        fasync_no_room(e);
    }
    return rc;
}

/**
 * Run socket sub-call `call` with its arguments `args`, for socketcall and
 * for the direct socket calls. A call on an AF_UNIX socket, or one that
 * makes one, goes to ipc/unix.c; the rest to the calls above. Returns the
 * sub-call's result, -EOPNOTSUPP for a socketpair of another family, or
 * -EINVAL for an unknown sub-call or for a native message call whose flags
 * have MSG_CMSG_COMPAT (`cmsg_compat_refused`). The descriptor is looked up
 * once, so that a dup2 by another sharer of the table cannot put another kind
 * of socket under a call already begun. A descriptor that is no socket is
 * refused by the call itself (`socket_run_held`).
 */
int32_t socket_call(int call, unsigned long *args)
{
    fd_entry_t *e;

    if (cmsg_compat_refused(call, args)) {
        return -EINVAL;
    }
    if ((call == SC_SOCKET || call == SC_SOCKETPAIR) && (uint32_t)args[0] == AF_UNIX) {
        return socket_by_family(call, NULL, args, 1);
    }
    if (call == SC_SOCKETPAIR) {
        return -EOPNOTSUPP;
    }
    if (call == SC_SENDMMSG) {
        return mmsg_send(args[0], args[1], (uint32_t)args[2], args[3]);
    }
    if (call == SC_RECVMMSG) {
        return recvmmsg_call(args, 0);
    }
    if (is_ping(call)) {
        return do_ping(call, args);
    }
    e = (call != SC_SOCKET && current_proc) ? fd_get(current_proc->fds, (int)args[0])
                                            : (fd_entry_t *)0;
    if (e && e->type == FD_TYPE_UNIX) {
        return send_ended(call, e, socket_by_family(call, e, args, 1));
    }
    if (recv_finds_empty(call, args, e)) {
        return -EAGAIN;
    }
    return send_ended(call, e, socket_by_family(call, e, args, 0));
}

/** The body of the direct socket calls: the same sub-calls with their
 * arguments in registers. They are x86-64's socket calls; on i386 they are
 * numbers 359 to 373, and recvmmsg and sendmmsg, which a C library built for
 * a Linux of 4.3 or later makes instead of socketcall. */
static int32_t direct(int call, isr_params_t *params)
{
    unsigned long args[6];

    args[0] = SC_ARG(params, 0);
    args[1] = SC_ARG(params, 1);
    args[2] = SC_ARG(params, 2);
    args[3] = SC_ARG(params, 3);
    args[4] = SC_ARG(params, 4);
    args[5] = SC_ARG(params, 5);
    return socket_call(call, args);
}

/** socket(2), the sub-call SC_SOCKET. */
long sys_socket(isr_params_t *params)
{
    return direct(SC_SOCKET, params);
}

/** socketpair(2), the sub-call SC_SOCKETPAIR. */
long sys_socketpair(isr_params_t *params)
{
    return direct(SC_SOCKETPAIR, params);
}

/** bind(2), the sub-call SC_BIND. */
long sys_bind(isr_params_t *params)
{
    return direct(SC_BIND, params);
}

/** connect(2), the sub-call SC_CONNECT. */
long sys_connect(isr_params_t *params)
{
    return direct(SC_CONNECT, params);
}

/** listen(2), the sub-call SC_LISTEN. */
long sys_listen(isr_params_t *params)
{
    return direct(SC_LISTEN, params);
}

/** accept4(2), the sub-call SC_ACCEPT4. */
long sys_accept4(isr_params_t *params)
{
    return direct(SC_ACCEPT4, params);
}

/** getsockopt(2), the sub-call SC_GETSOCKOPT. */
long sys_getsockopt(isr_params_t *params)
{
    return direct(SC_GETSOCKOPT, params);
}

/** setsockopt(2), the sub-call SC_SETSOCKOPT. */
long sys_setsockopt(isr_params_t *params)
{
    return direct(SC_SETSOCKOPT, params);
}

/** getsockname(2), the sub-call SC_GETSOCKNAME. */
long sys_getsockname(isr_params_t *params)
{
    return direct(SC_GETSOCKNAME, params);
}

/** getpeername(2), the sub-call SC_GETPEERNAME. */
long sys_getpeername(isr_params_t *params)
{
    return direct(SC_GETPEERNAME, params);
}

/** sendto(2), the sub-call SC_SENDTO. */
long sys_sendto(isr_params_t *params)
{
    return direct(SC_SENDTO, params);
}

/** sendmsg(2), the sub-call SC_SENDMSG. */
long sys_sendmsg(isr_params_t *params)
{
    return direct(SC_SENDMSG, params);
}

/** recvfrom(2), the sub-call SC_RECVFROM. */
long sys_recvfrom(isr_params_t *params)
{
    return direct(SC_RECVFROM, params);
}

/** recvmsg(2), the sub-call SC_RECVMSG. */
long sys_recvmsg(isr_params_t *params)
{
    return direct(SC_RECVMSG, params);
}

/** shutdown(2), the sub-call SC_SHUTDOWN. */
long sys_shutdown(isr_params_t *params)
{
    return direct(SC_SHUTDOWN, params);
}

/** recvmmsg(2), the sub-call SC_RECVMMSG. */
long sys_recvmmsg(isr_params_t *params)
{
    return direct(SC_RECVMMSG, params);
}

/** recvmmsg_time64, i386's recvmmsg with Linux's __kernel_timespec, on
 * i686 and in the x86-64 kernel's compat table. */
long sys_recvmmsg_time64(isr_params_t *params)
{
    unsigned long args[5];

    args[0] = SC_ARG(params, 0);
    args[1] = SC_ARG(params, 1);
    args[2] = SC_ARG(params, 2);
    args[3] = SC_ARG(params, 3);
    args[4] = SC_ARG(params, 4);
    return recvmmsg_call(args, 1);
}

/** sendmmsg(2), the sub-call SC_SENDMMSG. */
long sys_sendmmsg(isr_params_t *params)
{
    return direct(SC_SENDMMSG, params);
}
