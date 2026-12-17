/*
 * udp.c: UDP, as udp.h describes it: the list of bindings, which maps a port
 * at an address of this machine, or at any (`local_ip` 0), to a socket, and
 * the datagrams received and sent. The 8-byte header is, big-endian, the
 * source port, destination port, length and checksum.
 */

#include "../../klog.h"
#include "../../lib/kerrno.h"
#include "udp.h"
#include "../net.h"
#include "../net_hook.h"
#include "../socket/socket.h"
#include "../socket/sockfilter.h"
#include "../ip/ip.h"
#include "../ip6/ip6.h"
#include "../driver/netdev.h"
#include "../core/byteorder.h"
#include "../../serial.h"
#include "../../lib/kstring.h"
#include "../../lib/krandom.h"
#include "../../mm/kheap.h"

/* A destination port and the socket that receives its datagrams: one record
   from the heap for each binding, on a list, the newest first. */
typedef struct udp_binding {
    struct udp_binding *next;
    uint16_t port;
    struct socket *sock;
} udp_binding_t;

static udp_binding_t *bindings;

/* The bindings of each port, indexed by port, which `udp_bind_ephemeral`
 * reads in place of the list. Every port is counted, since a write of
 * ip_local_port_range may move the ephemeral range over ports bound
 * before it. */
static uint32_t udp_ports[65536];

/** Count a binding of `port` made (`delta` 1) or taken away (-1) in
 * `udp_ports`. */
static void udp_port_count(uint16_t port, int delta)
{
    udp_ports[port] += (uint32_t)delta;
}

/* The datagram being sent when it fits one frame; a larger one is built in
 * a block of the heap. */
static uint8_t udp_tx_buf[UDP_HDR_SIZE + 1500];

/**
 * The checksum of the UDP datagram of `len` bytes at `data` from `src` to
 * `dst` over IPv4, with its pseudo-header (RFC 768): the two addresses, the
 * protocol and the length. A datagram whose checksum field is right gives 0.
 */
static uint16_t udp4_checksum(uint32_t src, uint32_t dst, const uint8_t *data, uint16_t len)
{
    uint32_t sum = (uint16_t)~ip_checksum(data, len);

    sum += (src >> 16) + (src & 0xFFFFu) + (dst >> 16) + (dst & 0xFFFFu) + IP_PROTO_UDP + len;
    while (sum >> 16) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return (uint16_t)(sum ^ 0xFFFFu);
}

/** Whether the UDP socket `s` may share a port with `b`, the socket of a
 * binding: both set SO_REUSEADDR, or both set SO_REUSEPORT and have one
 * owner, as Linux's udp_lib_lport_inuse lets them. A binding of no socket
 * shares with none. */
static int udp_may_share(const struct socket *b, const struct socket *s)
{
    if (!b || !s) {
        return 0;
    }
    if (b->reuseaddr && s->reuseaddr) {
        return 1;
    }
    return (b->sockflags & SOCK_F_REUSEPORT) && (s->sockflags & SOCK_F_REUSEPORT) &&
           b->uid == s->uid;
}

/** Two bindings to different addresses do not meet, as on Linux:
 * 127.0.0.1 and an interface's address may each have a server on port 53.
 * Two that meet must be allowed to share (`udp_may_share`). The list is
 * searched only for a port `udp_ports` counts a binding of, so that an
 * ephemeral bind reads no other socket's binding. */
int udp_bind(uint16_t port, struct socket *sock)
{
    udp_binding_t *b;
    uint32_t flags;
    int met = 0;

    flags = net_lock();

    for (b = udp_ports[port] ? bindings : NULL; b; b = b->next) {
        if (b->port == port && (!b->sock || socket_bind_conflict(b->sock, sock)) &&
            !udp_may_share(b->sock, sock)) {
            met = 1;
        }
    }
    if (met) {
        net_unlock(flags);
        klog(KLOG_DEBUG, "udp", "bind: port %d is already bound", (int)port);
        return -1;
    }

    b = kzalloc(sizeof(*b));
    if (!b) {
        net_unlock(flags);
        klog(KLOG_WARN, "udp", "bind: no memory for a binding, port %d refused", (int)port);
        return -ENOMEM;
    }
    b->port = port;
    b->sock = sock;
    b->next = bindings;
    bindings = b;
    udp_port_count(port, 1);
    net_unlock(flags);
    return 0;
}

/**
 * The scan starts at a random port of the range, as Linux's
 * udp_lib_get_port starts, so that a host off the path cannot guess a
 * resolver's source port (RFC 5452, RFC 6056), goes forward, wrapping at the
 * top, past every port `udp_ports` counts a binding of, and stops at the
 * first failure to allocate, since no other port would help. A send from a
 * socket without a port (`dgram_send`), a `bind` to port 0 and a `connect`
 * call this, each in system call context, where `krandom_u32` may be
 * drawn. The port is recorded in `sock->local_port`, so that the socket's
 * later sends do not bind a fresh port each time and its close unbinds it.
 */
uint16_t udp_bind_ephemeral(struct socket *sock)
{
    uint32_t r = net_port_range, low = NET_PORT_LOW(r);
    uint32_t span = NET_PORT_HIGH(r) - low + 1u, start = krandom_u32() % span, i, k;
    uint16_t port;

    for (i = 0; i < span; i++) {
        k = start + i;
        if (k >= span) {
            k -= span;
        }
        port = (uint16_t)(low + k);
        if (udp_ports[port] == 0) {
            int rc = udp_bind(port, sock);

            if (rc == -ENOMEM) {
                return 0;
            }
            if (rc == 0) {
                sock->local_port = port;
                return port;
            }
        }
    }
    return 0;
}

/**
 * Bindings are matched by socket and not by port: two sockets may share a
 * port, and releasing the first entry with that port would take the other
 * one's binding away and leave this one's behind.
 */
void udp_unbind(struct socket *sock)
{
    udp_binding_t **link;
    uint32_t flags;

    flags = net_lock();
    link = &bindings;
    while (*link) {
        udp_binding_t *b = *link;

        if (b->sock == sock) {
            *link = b->next;
            udp_port_count(b->port, -1);
            kfree(b);
        } else {
            link = &b->next;
        }
    }
    net_unlock(flags);
}

/**
 * Run the filter of `sock` (SO_ATTACH_FILTER) over the UDP datagram of
 * `udp_len` bytes at `data`, header included, whose network header is the
 * `nh_len` bytes at `nh`, which run to the datagram's end, as Linux's
 * udp_queue_rcv_one_skb runs sk_filter_trim_cap from the UDP header.
 * Returns the bytes of payload to keep, at most `udp_len` less the header,
 * or -1 to drop the datagram, which counts as a receive error.
 */
static int udp_filter(const struct socket *sock, const uint8_t *nh, uint16_t nh_len,
                      const uint8_t *data, uint16_t udp_len)
{
    struct sock_filter_pkt pkt;
    uint32_t keep;

    if (!sock->filter) {
        return udp_len - UDP_HDR_SIZE;
    }
    k_memset(&pkt, 0, sizeof(pkt));
    pkt.data = data;
    pkt.len = udp_len;
    pkt.net = nh;
    pkt.net_len = nh_len;
    pkt.protocol = (uint16_t)(nh[0] >> 4 == 6 ? 0x86DD : 0x0800);
    pkt.ifindex = socket_rx_ifindex();
    pkt.hatype = 1;
    pkt.mark = ip_rx_mark;
    keep = sock_filter_run(sock->filter, &pkt);
    if (keep == 0) {
        return -1;
    }
    if (keep < UDP_HDR_SIZE) {
        keep = UDP_HDR_SIZE;
    }
    return keep < udp_len ? (int)(keep - UDP_HDR_SIZE) : udp_len - UDP_HDR_SIZE;
}

/** Whether `s` is in the SO_REUSEPORT group of `first`: an unconnected
 * socket with the option, of the same owner, bound to the same address and
 * port, that takes a datagram for `dst`. */
static int udp_reuseport_member(const struct socket *s, const struct socket *first, net_addr_t dst)
{
    return s && !s->connected && (s->sockflags & SOCK_F_REUSEPORT) && s->uid == first->uid &&
           s->local_port == first->local_port && net_addr_equal(s->local_ip, first->local_ip) &&
           socket_address_matches(s, dst);
}

/**
 * The socket of the SO_REUSEPORT group of `first` that takes a datagram
 * from `src` and `src_port` to `dst` and `dst_port`: one chosen by a hash
 * of the four, so that one sender's datagrams keep to one socket, as
 * Linux's reuseport_select_sock spreads them with reciprocal_scale.
 * Called with interrupts off.
 */
static struct socket *udp_reuseport_pick(struct socket *first, net_addr_t dst, uint16_t dst_port,
                                         net_addr_t src, uint16_t src_port)
{
    const udp_binding_t *b;
    uint32_t n = 0, pick, h, i;

    for (b = bindings; b; b = b->next) {
        if (b->port == dst_port && udp_reuseport_member(b->sock, first, dst)) {
            n++;
        }
    }
    h = ((uint32_t)src_port << 16 | dst_port) ^ src.v4;
    if (src.family == AF_INET6) {
        for (i = 0; i < 16; i += 4) {
            h ^= (uint32_t)src.v6[i] << 24 | (uint32_t)src.v6[i + 1] << 16 |
                 (uint32_t)src.v6[i + 2] << 8 | src.v6[i + 3];
        }
    }
    h *= 0x9E3779B1u;
    pick = (uint32_t)(((uint64_t)h * n) >> 32);
    for (b = bindings; b; b = b->next) {
        if (b->port == dst_port && udp_reuseport_member(b->sock, first, dst) && pick-- == 0) {
            return b->sock;
        }
    }
    return first;
}

/**
 * Give the UDP datagram of `len` bytes at `data` from `src_ip` to `dst_ip`,
 * whose network header begins at `nh`, to the socket that takes it, as
 * `udp_rx` says. Returns -1 when no socket has the address and port, else
 * 0.
 *
 * A length field below the header's size would underflow the payload's
 * length and hand the receive memory after it to user space. The socket
 * connected to the sender takes the datagram before any other, because it
 * asked for that sender by name, and a renewal's answer must not go to a
 * socket that is merely listening. The policy of the socket's cgroup may
 * refuse the datagram (`net_group_refuses_rx`), and its filter
 * (`udp_filter`) may drop or shorten the payload, which goes to
 * `socket_udp_deliver_info` with the sender's address and port. A datagram
 * is counted in net_mib, or for IPv6 in net_mib6; one the filter drops as a
 * receive error, as Linux counts it, and so is one the policy refuses.
 */
static int udp_rx_addr(net_addr_t src_ip, net_addr_t dst_ip, const uint8_t *nh, const uint8_t *data,
                       uint16_t len, const struct net_rxinfo *info)
{
    uint16_t dst_port, udp_len;
    int v6 = dst_ip.family == AF_INET6, keep;
    uint32_t *in_datagrams = v6 ? &net_mib6.udp6_in_datagrams : &net_mib.udp_in_datagrams;
    uint32_t *in_errors = v6 ? &net_mib6.udp6_in_errors : &net_mib.udp_in_errors;

    if (len < UDP_HDR_SIZE) {
        ++*in_errors;
        return 0;
    }

    dst_port = read16be(data + 2);
    udp_len = read16be(data + 4);

    if (udp_len < UDP_HDR_SIZE || udp_len > len) {
        ++*in_errors;
        return 0;
    }
    {
        struct socket *listener = NULL;
        uint16_t src_port = read16be(data + 0);
        const udp_binding_t *b;

        for (b = bindings; b; b = b->next) {
            struct socket *cand = b->sock;

            if (b->port != dst_port || !cand || !socket_address_matches(cand, dst_ip)) {
                continue;
            }
            if (cand->connected) {
                if (net_addr_equal(cand->remote_ip, src_ip) && cand->remote_port == src_port) {
                    listener = cand;
                    break;
                }
                continue;
            }
            if (!listener || (net_addr_any(listener->local_ip) && !net_addr_any(cand->local_ip))) {
                listener = cand;
            }
        }
        if (!listener) {
            if (v6) {
                net_mib6.udp6_no_ports++;
            } else {
                net_mib.udp_no_ports++;
            }
            return -1;
        }
        if (!listener->connected && (listener->sockflags & SOCK_F_REUSEPORT)) {
            listener = udp_reuseport_pick(listener, dst_ip, dst_port, src_ip, src_port);
        }
        if (net_group_refuses_rx(listener->group, src_ip, dst_ip, IP_PROTO_UDP, data, udp_len)) {
            ++*in_errors;
            return 0;
        }
        keep = udp_filter(listener, nh, (uint16_t)(data - nh + udp_len), data, udp_len);
        if (keep < 0) {
            ++*in_errors;
            return 0;
        }
        ++*in_datagrams;
        socket_udp_deliver_info(listener, src_ip, src_port, data + UDP_HDR_SIZE, (uint16_t)keep,
                                info);
    }
    return 0;
}

void udp_error(net_addr_t local, net_addr_t remote, net_addr_t offender, const uint8_t *data,
               uint16_t len, const struct net_rxerror *error)
{
    uint16_t local_port, remote_port, udp_len;
    unsigned option = remote.family == AF_INET6 ? SOCK_ERR_V6 : SOCK_ERR_V4;
    struct socket *s = NULL;
    const udp_binding_t *b;

    if (len < UDP_HDR_SIZE) {
        return;
    }
    local_port = read16be(data);
    remote_port = read16be(data + 2);
    udp_len = read16be(data + 4);
    if (udp_len < UDP_HDR_SIZE) {
        return;
    }
    for (b = udp_ports[local_port] ? bindings : NULL; b; b = b->next) {
        struct socket *cand = b->sock;

        if (b->port != local_port || !cand || !socket_address_matches(cand, local)) {
            continue;
        }
        if (cand->connected) {
            if (net_addr_equal(cand->remote_ip, remote) && cand->remote_port == remote_port) {
                s = cand;
                break;
            }
        } else if (!s || (net_addr_any(s->local_ip) && !net_addr_any(cand->local_ip))) {
            s = cand;
        }
    }
    if (!s ||
        (error->error == EMSGSIZE && option == SOCK_ERR_V4 && s->pmtudisc == IP_PMTUDISC_DONT)) {
        return;
    }
    if (s->recverr & option) {
        struct sock_dgram meta;
        uint16_t size = len < udp_len ? len : udp_len;

        k_memset(&meta, 0, sizeof(meta));
        meta.src = remote;
        meta.port = remote_port;
        meta.info.dst = offender;
        meta.error = *error;
        sock_dgq_put(&s->errq, s->rcvbuf, &meta, data + UDP_HDR_SIZE, size - UDP_HDR_SIZE);
    } else if (!s->connected || !net_rxerror_fatal(error) ||
               (error->error == EMSGSIZE && s->pmtudisc == IP_PMTUDISC_DONT)) {
        return;
    }
    s->so_error = (int)error->error;
    wq_wake(&s->waiters, WQ_DATA);
}

/**
 * Choose the interface and source of a datagram from `sock` to the IPv6
 * `dst` under the control messages `opt`, into `*dst` and `*from`, as
 * `udp_tx` says. Returns 0 or a negative errno. The caller holds net_lock.
 */
static int udp_route6(const struct socket *sock, net_addr_t *dst, const struct net_txopt *opt,
                      net_addr_t *from)
{
    if (opt && opt->ifindex) {
        if (dst->scope && dst->scope != (uint32_t)opt->ifindex) {
            return -EINVAL;
        }
        if (!netdev_by_index(opt->ifindex)) {
            return -ENODEV;
        }
        dst->scope = (uint32_t)opt->ifindex;
    } else if (!dst->scope && sock->bound_device) {
        dst->scope = (uint32_t)sock->bound_device; /* SO_BINDTODEVICE */
    } else if (!dst->scope && ip6_is_multicast(dst->v6) && sock->mif6) {
        dst->scope = (uint32_t)sock->mif6; /* a group of wider scope */
    }
    if (opt && opt->src.family == AF_INET6 && !net_addr_any(opt->src)) {
        net_addr_t src = opt->src;

        src.scope = 0;
        if (!net_addr_local(src)) {
            return -EINVAL;
        }
        return net_addr_source(src, *dst, 0, from);
    }
    return net_addr_source(sock->local_ip, *dst, 0, from);
}

/**
 * Choose the source of a datagram from `sock` to the IPv4 `dst` under the
 * control messages `opt`, into `*from`, and the interface it must leave by,
 * 0 for any, into `*oif`, as `udp_tx` says: IP_PKTINFO's interface, which
 * must exist, else SO_BINDTODEVICE's, else for a group IP_MULTICAST_IF's;
 * and its source, which must be this machine's, or with none the socket's
 * bound address, else for a group IP_MULTICAST_IF's, as Linux's udp_sendmsg
 * chooses them. Returns 0 or a negative errno. The caller holds net_lock.
 */
static int udp_route4(const struct socket *sock, net_addr_t dst, const struct net_txopt *opt,
                      net_addr_t *from, int *oif)
{
    net_addr_t bound = sock->local_ip;

    *oif = sock->bound_device;
    if (opt && opt->ifindex) {
        if (!netdev_by_index(opt->ifindex)) {
            return -ENODEV;
        }
        *oif = opt->ifindex;
    }
    if (opt && opt->src.family == AF_INET && opt->src.v4 != 0) {
        if (!net_addr_local(opt->src)) {
            return -EINVAL;
        }
        bound = opt->src;
    }
    if (IP_IS_MULTICAST(dst.v4)) {
        if (!*oif) {
            *oif = sock->mc_index;
        }
        if (net_addr_any(bound) && sock->mc_addr) {
            bound = net_addr4(sock->mc_addr);
        }
    }
    return net_addr_source(bound, dst, *oif, from);
}

/**
 * Sum and send the IPv6 datagram of `len` bytes at `buf`, its UDP header
 * first, from `from` to `dst` with the hop limit and class of the control
 * messages `opt`, else the socket's, and its multicast loop, as `udp_tx`
 * says. Returns what `ip6_tx_opts` returned. The caller holds net_lock.
 */
static int udp_tx6(const struct socket *sock, net_addr_t from, net_addr_t dst, uint8_t *buf,
                   uint16_t len, const struct net_txopt *opt)
{
    uint16_t sum = ip6_checksum(from.v6, dst.v6, IP6_NH_UDP, buf, len);
    int tclass = opt && opt->tclass >= 0 ? opt->tclass : sock->tclass6;
    uint8_t hlim =
        opt && opt->hlim >= 0 ? (uint8_t)opt->hlim : socket_hops6(sock, dst.v6, (int)dst.scope);

    write16be(buf + 6, sum ? sum : 0xffff);
    return ip6_tx_opts(from.v6, dst.v6, (int)dst.scope, IP6_NH_UDP, buf, len, hlim,
                       IP6_TXF_TCLASS(tclass) | (sock->mloop6 ? IP6_TXF_LOOP : 0));
}

/**
 * The shared transmit buffer is filled and sent under `net_lock`, since a
 * sender in an interrupt must not enter it at the same time (net.h); a
 * datagram past it is built in a block of the caller's own, which IP
 * fragments. The datagram is routed, its source chosen, and sent in the
 * socket's network namespace (`ip_ns`), judged by its cgroup (`ip_group`),
 * with its mark (`ip_mark`) or the one SO_MARK's control message gave this
 * send.
 */
int udp_tx(const struct socket *sock, net_addr_t dst_ip, uint16_t dst_port, const uint8_t *payload,
           uint16_t plen, const struct net_txopt *opt)
{
    const struct netns *was;
    uint32_t was_mark;
    uint8_t was_tos;
    uint16_t udp_len;
    uint32_t flags;
    uint8_t *buf = udp_tx_buf;
    int r, oif = 0;
    net_addr_t from;

    if (plen > (dst_ip.family == AF_INET6 ? UDP6_PAYLOAD_MAX : UDP_PAYLOAD_MAX)) {
        return -EMSGSIZE;
    }

    udp_len = (uint16_t)(UDP_HDR_SIZE + plen);
    if (udp_len > sizeof(udp_tx_buf)) {
        buf = kmalloc(udp_len);
        if (!buf) {
            return -ENOMEM;
        }
    }

    flags = net_lock();
    was = ip_ns;
    was_mark = ip_mark;
    was_tos = ip_tos;
    ip_ns = sock->ns;
    ip_mark = opt && opt->marked ? opt->mark : sock->mark;

    if (dst_ip.family == AF_INET6) {
        r = udp_route6(sock, &dst_ip, opt, &from);
    } else {
        r = udp_route4(sock, dst_ip, opt, &from, &oif);
    }
    if (r < 0) {
        ip_ns = was;
        ip_mark = was_mark;
        net_unlock(flags);
        if (buf != udp_tx_buf) {
            kfree(buf);
        }
        return r;
    }
    write16be(buf + 0, sock->local_port);
    write16be(buf + 2, dst_port);
    write16be(buf + 4, udp_len);
    write16be(buf + 6, 0x0000);
    k_memcpy(buf + UDP_HDR_SIZE, payload, plen);

    ip_group = sock->group;
    if (dst_ip.family == AF_INET6) {
        r = udp_tx6(sock, from, dst_ip, buf, udp_len, opt);
    } else {
        /* A source ip_tx_opts keeps is summed; one it chooses, for a
         * machine with no address, leaves 0, which says "no checksum". */
        if (from.v4 != 0 && ip_is_local(from.v4)) {
            uint16_t sum = udp4_checksum(from.v4, dst_ip.v4, buf, udp_len);

            write16be(buf + 6, sum ? sum : 0xffff);
        }
        ip_tos = opt && opt->tclass >= 0 ? (uint8_t)opt->tclass : sock->tos;
        r = ip_tx_opts(from.v4, dst_ip.v4, IP_PROTO_UDP, buf, udp_len,
                       opt && opt->hlim >= 0        ? (uint8_t)opt->hlim
                       : IP_IS_MULTICAST(dst_ip.v4) ? sock->mc_ttl
                                                    : sock->ip_ttl,
                       sock->pmtudisc, oif);
        ip_tos = was_tos;
    }
    ip_ns = was;
    ip_mark = was_mark;
    ip_group = NULL;
    if (r == 0 && dst_ip.family == AF_INET6) {
        net_mib6.udp6_out_datagrams++;
    } else if (r == 0) {
        net_mib.udp_out_datagrams++;
    }

    net_unlock(flags);
    if (buf != udp_tx_buf) {
        kfree(buf);
    }
    return r;
}

/** Deliver an IPv4 datagram through the common address-aware binding list,
 * after checking its checksum when the sender gave one; 0 says it gave
 * none, which IPv4 allows. */
int udp_rx(const uint8_t *iph, const uint8_t *data, uint16_t len)
{
    struct net_rxinfo info;
    uint32_t src = read32be(iph + 12), dst = read32be(iph + 16);

    if (len >= UDP_HDR_SIZE && read16be(data + 6) != 0 && read16be(data + 4) >= UDP_HDR_SIZE &&
        read16be(data + 4) <= len && udp4_checksum(src, dst, data, read16be(data + 4)) != 0) {
        net_mib.udp_in_errors++;
        return 0;
    }

    info.dst = net_addr4(dst);
    info.ifindex = socket_rx_ifindex();
    info.reply4 = socket_rx_reply4(dst);
    info.hlim = (int16_t)iph[8];
    info.tclass = (int16_t)iph[1]; /* the type of service */
    return udp_rx_addr(net_addr4(src), net_addr4(dst), iph, data, len, &info);
}

/** Verify IPv6's mandatory UDP checksum before looking up a binding. */
int udp6_rx(int ifindex, const uint8_t *ip6h, const uint8_t *data, uint16_t len)
{
    const uint8_t *src = ip6h + 8, *dst = ip6h + 24;
    struct net_rxinfo info;
    uint16_t size;

    if (len < UDP_HDR_SIZE) {
        net_mib6.udp6_in_errors++;
        return 0;
    }
    size = read16be(data + 4);
    if (size < UDP_HDR_SIZE || size != len || !read16be(data + 6) ||
        ip6_checksum(src, dst, IP6_NH_UDP, data, size) != 0) {
        net_mib6.udp6_in_errors++;
        return 0;
    }
    info.dst = net_addr6(dst, (uint32_t)ifindex);
    info.ifindex = (uint32_t)ifindex;
    info.reply4 = 0;
    info.hlim = (int16_t)ip6h[7];
    info.tclass = (int16_t)(((ip6h[0] & 0x0f) << 4) | (ip6h[1] >> 4));
    return udp_rx_addr(net_addr6(src, (uint32_t)ifindex), net_addr6(dst, (uint32_t)ifindex), ip6h,
                       data, size, &info);
}
