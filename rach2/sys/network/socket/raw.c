/*
 * raw.c: AF_INET and AF_INET6 SOCK_RAW sockets, and the ICMP datagram
 * sockets built on them, as raw.h describes them: the list of registered
 * sockets and their receive queues. `sendto` in syscall_net.c makes a raw
 * send.
 */

#include "../../klog.h"
#include "raw.h"
#include "sockfilter.h"
#include "socket.h"
#include "../net.h"
#include "../net_hook.h"
#include "../ip/ip.h"
#include "../ip/icmp.h"
#include "../ip6/ip6.h"
#include "../ip6/icmp6.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../serial.h"
#include "../../proc/wait_queue.h"

/* What a registration keeps of the datagrams its socket took: whether the
 * queue's budget has dropped one, which is logged once, and what the
 * network layer saw of the datagram most recently taken. The queue itself is
 * the socket's (`sock_dgq`). */
struct raw_last {
    int dropped;
    int reported; /* whether a drop has been logged */
    net_addr_t src;
    uint32_t ifindex; /* ingress, including global addresses */
    struct net_rxinfo info;
};

/* A registered socket: the socket, its registered protocol, whether it is
 * an AF_INET6 one, whether it is an ICMP datagram socket and its echo
 * identifier then, its ICMPv6 filter, and what it took last, one record
 * from the heap per registration, on a list the receive path walks. */
struct raw_binding {
    struct raw_binding *next;
    struct socket *sock;
    uint8_t proto;
    int v6;
    int echo;
    uint16_t echo_id;
    int echo_bound;                   /* whether a bind, send or connect has fixed `echo_id` */
    uint8_t filter6[RAW_FILTER6_LEN]; /* bit t of byte t / 8 blocks type t */
    struct raw_last last;
};

static struct raw_binding *raws;

/** The registration of `sock`, or NULL if it has none. */
static struct raw_binding *binding_of(struct socket *sock)
{
    struct raw_binding *b;

    for (b = raws; b; b = b->next) {
        if (b->sock == sock) {
            return b;
        }
    }
    return NULL;
}

/** What `sock` took last, or NULL if it is not registered. */
static struct raw_last *last_of(struct socket *sock)
{
    struct raw_binding *b = binding_of(sock);

    return b ? &b->last : NULL;
}

int raw_register(struct socket *sock, uint8_t proto, int echo)
{
    uint32_t flags;
    struct raw_binding *b;

    flags = net_lock();
    b = binding_of(sock);
    if (b) {
        b->proto = proto;
        net_unlock(flags);
        return 0;
    }
    b = kzalloc(sizeof(*b));
    if (!b) {
        net_unlock(flags);
        return -ENOBUFS;
    }
    b->sock = sock;
    b->proto = proto;
    b->v6 = sock->family == AF_INET6;
    b->echo = echo;
    if (echo) {
        b->echo_id = icmp_echo_id();
    }
    b->next = raws;
    raws = b;
    net_unlock(flags);
    return 0;
}

void raw_unregister(struct socket *sock)
{
    uint32_t flags;
    struct raw_binding **link;

    flags = net_lock();
    for (link = &raws; *link; link = &(*link)->next) {
        if ((*link)->sock == sock) {
            struct raw_binding *b = *link;

            *link = b->next;
            sock_dgq_flush(&sock->rq);
            kfree(b);
            break;
        }
    }
    net_unlock(flags);
}

int raw_echo_id_used(uint16_t id)
{
    struct raw_binding *b;

    for (b = raws; b; b = b->next) {
        if (b->echo && b->echo_id == id) {
            return 1;
        }
    }
    return 0;
}

/** Whether a socket other than `b`'s, or a ping of the kernel's, holds the
 * echo identifier `id`. Called under `net_lock`. */
static int echo_id_taken(const struct raw_binding *b, uint16_t id)
{
    const struct raw_binding *o;

    for (o = raws; o; o = o->next) {
        if (o != b && o->echo && o->echo_id == id) {
            return 1;
        }
    }
    return icmp_ping_id_used(id);
}

int raw_echo_bind(struct socket *sock, uint16_t id)
{
    struct raw_binding *b;
    uint32_t flags = net_lock();
    int r = 0;

    b = binding_of(sock);
    if (!b || !b->echo || b->echo_bound) {
        r = -EINVAL;
    } else if (id != 0 && id != b->echo_id && echo_id_taken(b, id)) {
        r = -EADDRINUSE;
    } else {
        if (id != 0) {
            b->echo_id = id;
        }
        b->echo_bound = 1;
    }
    net_unlock(flags);
    return r;
}

void raw_echo_hold(struct socket *sock)
{
    struct raw_binding *b;
    uint32_t flags = net_lock();

    b = binding_of(sock);
    if (b && b->echo) {
        b->echo_bound = 1;
    }
    net_unlock(flags);
}

int raw_echo_port(struct socket *sock)
{
    struct raw_binding *b;
    uint32_t flags = net_lock();
    int port = -1;

    b = binding_of(sock);
    if (b && b->echo) {
        port = b->echo_bound ? (int)b->echo_id : 0;
    }
    net_unlock(flags);
    return port;
}

int raw_echo_stamp(struct socket *sock, uint8_t *msg, int len, uint8_t request)
{
    struct raw_binding *b;
    uint32_t flags;
    uint16_t id;

    flags = net_lock();
    b = binding_of(sock);
    if (!b || !b->echo) {
        net_unlock(flags);
        return 0;
    }
    b->echo_bound = 1;
    id = b->echo_id;
    net_unlock(flags);
    if (len < 8 || msg[0] != request || msg[1] != 0) {
        return -1;
    }
    msg[2] = 0;
    msg[3] = 0;
    msg[4] = (uint8_t)(id >> 8);
    msg[5] = (uint8_t)id;
    return 1;
}

int raw_echo_id(struct socket *sock)
{
    struct raw_binding *b;
    uint32_t flags = net_lock();
    int id;

    b = binding_of(sock);
    id = b && b->echo ? (int)b->echo_id : -1;
    net_unlock(flags);
    return id;
}

/** Whether the cgroup of `b`'s socket refuses it the datagram whose IP
 * header is at `nh`, `nh_len` bytes to the end, with the message of `len`
 * bytes at `data` for IPv6 (`net_group_refuses_rx`). */
static int raw_refused(const struct raw_binding *b, const struct sock_dgram *meta,
                       const uint8_t *data, uint32_t len, const uint8_t *nh, uint32_t nh_len)
{
    if (!b->v6) {
        uint32_t ihl = (uint32_t)(nh[0] & 0x0Fu) * 4u;

        ihl = ihl < nh_len ? ihl : nh_len;
        data = nh + ihl;
        len = nh_len - ihl;
    }
    return net_group_refuses_rx(b->sock->group, meta->src, meta->info.dst, (uint8_t)b->proto, data,
                                len);
}

/**
 * Queue the `len` bytes at `data` on `b`'s socket, whole, with `meta`, and
 * wake its readers, unless the socket's cgroup refuses it. The socket's
 * filter (sockfilter.h) sees what is queued, with the network header at
 * `nh`, `nh_len` bytes to the end, as Linux's sock_queue_rcv_skb runs it,
 * and may drop it or keep only its first bytes. A datagram past the queue's
 * budget is dropped, the newest, keeping the unread ones in order, and
 * counted in the socket's `drops`, whose count `meta` takes for SO_RXQ_OVFL;
 * the first drop is logged.
 */
static void raw_queue(struct raw_binding *b, struct sock_dgram *meta, const uint8_t *data,
                      uint32_t len, const uint8_t *nh, uint32_t nh_len)
{
    if (raw_refused(b, meta, data, len, nh, nh_len)) {
        return;
    }
    if (b->sock->filter) {
        struct sock_filter_pkt pkt;
        uint32_t keep;

        k_memset(&pkt, 0, sizeof(pkt));
        pkt.data = data;
        pkt.len = len;
        pkt.net = nh;
        pkt.net_len = nh_len;
        pkt.protocol = (uint16_t)(b->v6 ? 0x86DD : 0x0800);
        pkt.ifindex = meta->info.ifindex;
        pkt.hatype = 1;
        pkt.mark = ip_rx_mark;
        keep = sock_filter_run(b->sock->filter, &pkt);
        if (keep == 0) {
            return;
        }
        if (keep < len) {
            len = keep;
        }
    }
    meta->info.drops = b->sock->drops;
    if (!sock_dgq_put(&b->sock->rq, b->sock->rcvbuf, meta, data, len)) {
        b->sock->drops++;
        b->last.dropped++;
        if (!b->last.reported) {
            b->last.reported = 1;
            klog(KLOG_WARN, "raw", "rx: the queue is full, dropping datagrams");
        }
        return;
    }
    wq_wake(&b->sock->waiters, WQ_DATA);
}

/** Whether the ICMP message of `len` bytes at `msg` is an echo of `type`
 * with `b`'s identifier. The checksum is the caller's to judge. */
static int raw_echo_matches(const struct raw_binding *b, const uint8_t *msg, uint32_t len,
                            uint8_t type)
{
    return len >= 8 && msg[0] == type && msg[1] == 0 &&
           (uint16_t)((msg[4] << 8) | msg[5]) == b->echo_id;
}

/** Whether `sock` hears of the error `e`, as Linux's ping_err and raw_err
 * have it: with the receive-error option `option` of every one, and
 * without it, when connected, of a fatal one. */
static int raw_hears_error(const struct socket *sock, uint8_t option, const struct net_rxerror *e)
{
    return (sock->recverr & option) || (sock->connected && net_rxerror_fatal(e));
}

void raw_icmp_error(net_addr_t local, const struct sock_dgram *quote, const uint8_t *msg,
                    uint16_t len)
{
    int v6 = local.family == AF_INET6;
    uint8_t proto = v6 ? IP6_NH_ICMP6 : IP_PROTO_ICMP;
    uint8_t option = v6 ? SOCK_ERR_V6 : SOCK_ERR_V4;
    uint8_t request = v6 ? ICMP6_ECHO_REQUEST : ICMP_ECHO_REQUEST;
    struct raw_binding *b;

    for (b = raws; b; b = b->next) {
        struct socket *sock = b->sock;

        if (b->v6 != v6 || b->proto != proto || sock->ns != ip_ns ||
            !raw_hears_error(sock, option, &quote->error) ||
            (!net_addr_any(sock->local_ip) && !net_addr_equal(sock->local_ip, local)) ||
            (sock->bound_device && ip_rx_ifindex != 0 &&
             (uint32_t)sock->bound_device != quote->info.ifindex) ||
            (!b->echo && sock->connected && !net_addr_equal(sock->remote_ip, quote->src))) {
            continue;
        }
        if (b->echo &&
            (!b->echo_bound || !raw_echo_matches(b, msg, len, request) ||
             (!v6 && quote->error.error == EMSGSIZE && sock->pmtudisc == IP_PMTUDISC_DONT))) {
            continue;
        }
        if (sock->recverr & option) {
            sock_dgq_put(&sock->errq, sock->rcvbuf, quote, msg, len);
        }
        sock->so_error = (int)quote->error.error;
        wq_wake(&sock->waiters, WQ_HANGUP);
    }
}

/** `ip_rx` runs with interrupts off, so the list and the queues are touched
 * without taking `net_lock`. Only the sockets of the datagram's network
 * namespace, `ip_ns`, take it. An ICMP datagram socket takes only the echo
 * replies that carry its identifier and whose ICMP checksum holds, without
 * the IP header, as Linux's icmp_rcv drops a message with a bad checksum
 * before a ping socket sees it; a raw socket takes the datagram whatever
 * its checksum, as on Linux. */
int raw_rx(uint8_t proto, const uint8_t *data, uint16_t total_len)
{
    struct sock_dgram meta;
    struct raw_binding *b;
    uint32_t ihl;
    int found = 0;
    int sum_ok = -1; /* the ICMP checksum's verdict, -1 until it is needed */

    if (total_len < IP_HDR_SIZE) {
        return 0;
    }
    ihl = (uint32_t)(data[0] & 0x0Fu) * 4u;
    k_memset(&meta, 0, sizeof(meta));
    meta.src = net_addr4(((uint32_t)data[12] << 24) | ((uint32_t)data[13] << 16) |
                         ((uint32_t)data[14] << 8) | (uint32_t)data[15]);
    meta.info.dst = net_addr4(((uint32_t)data[16] << 24) | ((uint32_t)data[17] << 16) |
                              ((uint32_t)data[18] << 8) | (uint32_t)data[19]);
    meta.info.ifindex = socket_rx_ifindex();
    meta.info.reply4 = socket_rx_reply4(meta.info.dst.v4);
    meta.info.hlim = (int16_t)data[8];
    meta.info.tclass = (int16_t)data[1];

    for (b = raws; b; b = b->next) {
        if (b->v6 || b->proto != proto || b->sock->ns != ip_ns) {
            continue;
        }
        found = 1;
        if (!b->echo) {
            if (proto == IP_PROTO_ICMP && ihl < total_len && data[ihl] < 32 &&
                (b->sock->icmp_filter & (1u << data[ihl]))) {
                continue;
            }
            raw_queue(b, &meta, data, total_len, data, total_len);
        } else if (ihl >= IP_HDR_SIZE && ihl <= total_len &&
                   raw_echo_matches(b, data + ihl, total_len - ihl, ICMP_ECHO_REPLY)) {
            if (sum_ok < 0) {
                sum_ok = ip_checksum(data + ihl, (uint16_t)(total_len - ihl)) == 0;
            }
            if (sum_ok) {
                raw_queue(b, &meta, data + ihl, total_len - ihl, data, total_len);
            }
        }
    }
    return found;
}

/** Whether `b`'s ICMPv6 filter blocks the message of `len` bytes at `msg`:
 * a set bit for its type, or no type at all. Other protocols pass. An
 * ICMP datagram socket blocks all but its own echo replies. */
static int raw_filtered6(const struct raw_binding *b, const uint8_t *msg, uint16_t len)
{
    if (b->echo) {
        return !raw_echo_matches(b, msg, len, ICMP6_ECHO_REPLY);
    }
    if (b->proto != IP6_NH_ICMP6) {
        return 0;
    }
    return len < 1 || (b->filter6[msg[0] >> 3] & (1u << (msg[0] & 7))) != 0;
}

/**
 * As `raw_rx`, from `ip6_rx`; what is queued is the message alone, as an
 * AF_INET6 raw socket receives it on Linux. The filter is judged before the
 * message is queued, so that a message blocked costs no room and no drop,
 * and the checksum is computed only once a socket that asks for it would
 * take the message: one of ICMPv6, or with an IPV6_CHECKSUM.
 */
int raw6_rx(int ifindex, const uint8_t *ip6h, uint8_t nh, const uint8_t *msg, uint16_t len)
{
    struct sock_dgram meta;
    struct raw_binding *b;
    int found = 0;
    int sum_ok = -1; /* the checksum's verdict, -1 until it is needed */

    k_memset(&meta, 0, sizeof(meta));
    meta.src = net_addr6(ip6h + 8, (uint32_t)ifindex);
    meta.info.dst = net_addr6(ip6h + 24, (uint32_t)ifindex);
    meta.info.ifindex = (uint32_t)ifindex;
    meta.info.hlim = (int16_t)ip6h[7];
    meta.info.tclass = (int16_t)(((ip6h[0] & 0x0f) << 4) | (ip6h[1] >> 4));

    for (b = raws; b; b = b->next) {
        int summed = nh == IP6_NH_ICMP6 || b->sock->csum6 >= 0;

        if (!b->v6 || b->proto != nh || b->sock->ns != ip_ns) {
            continue;
        }
        found = 1;
        if (raw_filtered6(b, msg, len)) {
            continue;
        }
        if (summed && sum_ok < 0) {
            sum_ok = (nh != IP6_NH_ICMP6 || len >= 4) &&
                     ip6_checksum(ip6h + 8, ip6h + 24, nh, msg, len) == 0;
        }
        if (summed && !sum_ok) {
            continue;
        }
        raw_queue(b, &meta, msg, len, ip6h, (uint32_t)(msg - ip6h) + len);
    }
    return found;
}

void raw_consume(struct socket *sock)
{
    struct raw_last *l;
    struct sock_dgram *d;
    uint32_t flags;

    flags = net_lock();
    l = last_of(sock);
    d = l ? sock_dgq_pop(&sock->rq) : NULL;
    if (d) {
        l->src = d->src;
        l->ifindex = d->info.ifindex;
        l->info = d->info;
    }
    net_unlock(flags);
    kfree(d);
}

uint32_t raw_head_src(struct socket *sock)
{
    uint32_t flags, src;

    flags = net_lock();
    src = sock->rq.head ? sock->rq.head->src.v4 : 0u;
    net_unlock(flags);
    return src;
}

uint32_t raw_last_src(struct socket *sock)
{
    struct raw_last *l;
    uint32_t flags, src;

    flags = net_lock();
    l = last_of(sock);
    src = l ? l->src.v4 : 0u;
    net_unlock(flags);
    return src;
}

int raw_head_src6(struct socket *sock, uint8_t *src)
{
    uint32_t flags;
    int ifindex = -1;

    flags = net_lock();
    if (sock->rq.head) {
        net_addr_to6(sock->rq.head->src, src);
        ifindex = (int)sock->rq.head->info.ifindex;
    }
    net_unlock(flags);
    return ifindex;
}

int raw_last_src6(struct socket *sock, uint8_t *src)
{
    struct raw_last *l;
    uint32_t flags;
    int ifindex = -1;

    flags = net_lock();
    l = last_of(sock);
    if (l) {
        if (l->src.family == AF_INET6)
            net_addr_to6(l->src, src);
        else
            k_memset(src, 0, 16);
        ifindex = (int)l->ifindex;
    }
    net_unlock(flags);
    return ifindex;
}

/** Copy the canonical address of the oldest message, or unspecified. */
void raw_head_address(struct socket *sock, net_addr_t *src)
{
    *src = sock->rq.head ? sock->rq.head->src : net_addr4(0);
}

/** Copy the canonical address of the message most recently consumed. */
void raw_last_address(struct socket *sock, net_addr_t *src)
{
    struct raw_last *l = last_of(sock);
    *src = l ? l->src : net_addr4(0);
}

int raw_set_filter6(struct socket *sock, const uint8_t *filter, uint32_t len)
{
    struct raw_binding *b;
    uint32_t flags = net_lock();

    b = binding_of(sock);
    if (b) {
        k_memcpy(b->filter6, filter, len < RAW_FILTER6_LEN ? len : RAW_FILTER6_LEN);
    }
    net_unlock(flags);
    return b ? 0 : -1;
}

int raw_get_filter6(struct socket *sock, uint8_t *filter)
{
    struct raw_binding *b;
    uint32_t flags = net_lock();

    b = binding_of(sock);
    if (b) {
        k_memcpy(filter, b->filter6, RAW_FILTER6_LEN);
    }
    net_unlock(flags);
    return b ? 0 : -1;
}

void raw_head_info(struct socket *sock, struct net_rxinfo *info)
{
    if (sock->rq.head) {
        *info = sock->rq.head->info;
        return;
    }
    k_memset(info, 0, sizeof(*info));
    info->dst = net_addr4(0);
    info->hlim = -1;
    info->tclass = -1;
}

void raw_last_info(struct socket *sock, struct net_rxinfo *info)
{
    struct raw_last *l = last_of(sock);

    if (l) {
        *info = l->info;
        return;
    }
    raw_head_info(sock, info);
}
