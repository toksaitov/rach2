/* The route and socket models of the TCP state machine tests: one IPv4
 * interface, and one IPv6 address, which only tcp_icmp_hosttest.c uses. */
#ifndef RACH2_HOST_TCP_NET_H
#define RACH2_HOST_TCP_NET_H

#include "fs/fowner.h"
#include "network/ip6/ip6.h"
#include "network/driver/netdev.h"
#include "network/socket/sockfilter.h"
#include "mm/usercopy.h"

/** Clear `s` to a new stream, whose buffers have the sizes a machine's do. */
static void sock_clear(struct socket *s)
{
    k_memset(s, 0, sizeof(*s));
    s->rcvbuf = tcp_rmem[1];
    s->sndbuf = tcp_wmem[1];
}

/** The test's tick count, which its timers run by. */
uint64_t tick_count(void)
{
    return kernel_ticks;
}

/** The time of the tick `tick`, which the test's timers turn back into it. */
int64_t timer_tick_at(uint64_t tick)
{
    return (int64_t)tick * TICK_NS;
}

/** The model does not panic. */
int k_panicking(void)
{
    return 0;
}

/** Nothing: the test's one thread has no interrupts. */
uint32_t kirq_save(void)
{
    return 0;
}

/** As `kirq_save`. */
void kirq_restore(uint32_t flags)
{
    (void)flags;
}

/* Whether a call has the row's socket, which a row sets, and what arrived
 * meanwhile, in its order. */
static int model_owned;
static struct sock_late *model_late, *model_late_last;

/** Whether a call has the socket, as the row says. */
int sock_owned(const struct sock_lock *l)
{
    (void)l;
    return model_owned;
}

/** Leave `late` to the call that has the socket; the model has no limit. */
int sock_later(struct sock_lock *l, struct sock_late *late, uint32_t limit)
{
    (void)l;
    (void)limit;
    late->next = NULL;
    if (model_late) {
        model_late_last->next = late;
    } else {
        model_late = late;
    }
    model_late_last = late;
    return 1;
}

/** End the call that has `sock`: do what was left for it, as `sock_unlock`. */
static __attribute__((unused)) void model_release(struct socket *sock)
{
    while (model_late) {
        struct sock_late *late = model_late;

        model_late = late->next;
        late->run(&sock->lock, late);
    }
    model_owned = 0;
}

/** Nothing: one thread runs, and no interrupt. */
uint32_t sock_lock_spin(struct sock_lock *l)
{
    (void)l;
    return 0;
}

/** As `sock_lock_spin`. */
void sock_unlock_spin(struct sock_lock *l, uint32_t flags)
{
    (void)l;
    (void)flags;
}

/** As `sock_lock_spin`. */
uint32_t socket_lock_spin(struct socket *sock)
{
    (void)sock;
    return 0;
}

/** As `sock_lock_spin`. */
uint32_t socket_lock_spin_nested(struct socket *sock)
{
    (void)sock;
    return 0;
}

/** As `sock_lock_spin`. */
void socket_unlock_spin(struct socket *sock, uint32_t flags)
{
    (void)sock;
    (void)flags;
}

/** Let go of a socket whose spinlock is held, as `socket_unref`. */
void socket_unref_locked(struct socket *sock)
{
    socket_unref(sock);
}

/** Copy from the row's own memory, all of which can be read. */
size_t copy_from_user_left(void *dst, const void __user *src, size_t n)
{
    k_memcpy(dst, (const void *)src, n);
    return 0;
}

/* The signals owed to a socket's owner for urgent data, and the urgent bytes
 * whose coming woke its readers. */
static __attribute__((unused)) int urgent_owed, urgent_woken;

/** Count a signal owed. */
void fown_owe_urgent(struct fown *f)
{
    (void)f;
    urgent_owed++;
}

/** Count an urgent byte that came. */
void socket_tcp_urgent(struct socket *sock)
{
    (void)sock;
    urgent_woken++;
}

/** Nothing: a row's sockets are its own records, which outlive no row. */
void socket_hold(struct socket *sock)
{
    (void)sock;
}

/** As `socket_hold`. */
void socket_put(struct socket *sock)
{
    (void)sock;
}

/** Whether the listener's queue is full, as socket.c answers. */
int socket_accept_full(const struct socket *sock)
{
    return sock->accept_count > sock->backlog;
}

/** -EINVAL: the model's sockets hold no filter to copy. */
int sock_filter_copy(struct sock_fprog_k *from, struct sock_fprog_k **out)
{
    (void)from;
    *out = 0;
    return -EINVAL;
}

/** Nothing, as no program is made. */
void sock_filter_free(struct sock_fprog_k *prog)
{
    (void)prog;
}

/** Keep the whole segment, as with no filter. */
uint32_t sock_filter_run(const struct sock_fprog_k *prog, const struct sock_filter_pkt *pkt)
{
    (void)prog;
    (void)pkt;
    return 0xffffffffu;
}

/** The model has only the first network namespace, NULL. */
const struct netns *net_ns_here(void)
{
    return 0;
}

/** The model's segments come in on no card. */
uint32_t socket_rx_ifindex(void)
{
    return 0;
}

/* This machine's one IPv6 address, 2001:db8::1, which no route reaches. */
static const uint8_t model_self6[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};

/** Resolve every model peer through the fixture's one IPv4 interface, or an
 * IPv6 peer from `model_self6`. */
int net_addr_source(net_addr_t bound, net_addr_t dst, int ifindex, net_addr_t *src)
{
    (void)ifindex;
    if (!net_addr_any(bound)) {
        *src = bound;
    } else if (dst.family == AF_INET6) {
        *src = net_addr6(model_self6, dst.scope);
    } else {
        *src = net_addr4(ip_source(dst.v4));
    }
    return 0;
}

/** Choose a source as `net_addr_source` does; the model has one namespace. */
int net_addr_source_in(const struct netns *ns, uint32_t mark, net_addr_t bound, net_addr_t dst,
                       int ifindex, net_addr_t *src)
{
    (void)ns;
    (void)mark;
    return net_addr_source(bound, dst, ifindex, src);
}

/** Test ownership using the fixture's IPv4 interface and loopback range,
 * and `model_self6`. */
int net_addr_local(net_addr_t addr)
{
    return addr.family == AF_INET6 ? ip6_equal(addr.v6, model_self6) : ip_is_local(addr.v4);
}

/* Whether the model's card reports its link down. */
static int link_down;

/** Report the model card's link, whatever the destination and binding. */
int net_addr_link_down(const struct netns *ns, uint32_t mark, net_addr_t dst, int ifindex)
{
    (void)ns;
    (void)mark;
    (void)dst;
    (void)ifindex;
    return link_down;
}

/** Match the model's IPv4 listener address or its wildcard. */
int socket_address_matches(const struct socket *s, net_addr_t dst)
{
    return net_addr_any(s->local_ip) || net_addr_equal(s->local_ip, dst);
}

/** Test the overlap of two IPv4 model listeners. */
int socket_bind_conflict(const struct socket *a, const struct socket *b)
{
    return net_addr_any(a->local_ip) || net_addr_any(b->local_ip) ||
           net_addr_equal(a->local_ip, b->local_ip);
}

/** Whether two model sockets share a port by SO_REUSEPORT, as socket.c
 * answers. */
int socket_reuseport_shares(const struct socket *a, const struct socket *b)
{
    return (a->sockflags & SOCK_F_REUSEPORT) && (b->sockflags & SOCK_F_REUSEPORT) &&
           a->uid == b->uid;
}

/* The searches of the sockets for a conflicting binding, which a row
 * counts. */
static unsigned stream_conflict_calls;

/** The model has no cross-family bindings; the search is counted. */
int socket_stream_conflict(const struct socket *s, uint16_t port)
{
    (void)s;
    (void)port;
    stream_conflict_calls++;
    return 0;
}

/** No IPv6 route exists in the IPv4 state machine fixture. */
struct netdev *ip6_route(const uint8_t *dst, int scope, uint8_t *via)
{
    (void)dst;
    (void)scope;
    (void)via;
    return 0;
}

/** No IPv6 route exists for the segment size either. */
struct netdev *ip6_route_find(const uint8_t *dst, int ifindex, uint8_t *via)
{
    (void)dst;
    (void)ifindex;
    (void)via;
    return 0;
}

/** Report Ethernet's MTU for the unused IPv6 link. */
uint32_t nd6_link_mtu(const struct netdev *nd)
{
    (void)nd;
    return 1500;
}

/* The one card every IPv4 peer of the fixtures is reached by, with
 * Ethernet's MTU. */
static struct netdev model_card;

/** Route every IPv4 destination by the model card, to itself, whatever
 * card a binding names. */
struct netdev *netdev_route_lookup_mark(uint32_t dst, int ifindex, uint32_t mark,
                                        struct netdev_rt *row)
{
    (void)dst;
    (void)ifindex;
    (void)mark;
    (void)row;
    model_card.mtu = 1500;
    return &model_card;
}

/** Send as the test's `ip_tx_from` does: the model has one card, so the
 * binding and the path MTU discovery mode change nothing. */
int ip_tx_opts(uint32_t src, uint32_t dst, uint8_t proto, const uint8_t *payload, uint16_t len,
               uint8_t ttl, int pmtudisc, int ifindex)
{
    (void)pmtudisc;
    (void)ifindex;
    return ip_tx_from(src, dst, proto, payload, len, ttl);
}

/** Report no card address as this machine's beyond what `ip_is_local`
 * already takes. */
int netdev_owns(uint32_t ip)
{
    (void)ip;
    return 0;
}

/* The MTU a report has left the path, which a row sets, or 0 for the card's. */
static uint32_t model_path_mtu;

/** Report the path's MTU, the card's unless a row has lowered it. */
uint32_t ip_path_mtu(const struct netdev *out, uint32_t dst)
{
    (void)dst;
    return model_path_mtu ? model_path_mtu : out->mtu;
}

/** Report Ethernet's MTU for the unused IPv6 output path. */
uint32_t ip6_path_mtu(const struct netdev *nd, const uint8_t *dst)
{
    (void)nd;
    (void)dst;
    return 1500;
}

/** Send an IPv6 segment as the test's `ip_tx_from` sends an IPv4 one,
 * with no addresses, since the model has one card. */
int ip6_tx_opts(const uint8_t *src, const uint8_t *dst, int scope, uint8_t nh, const uint8_t *data,
                uint16_t len, uint8_t hops, int opts)
{
    (void)src;
    (void)dst;
    (void)scope;
    (void)opts;
    return ip_tx_from(0, 0, nh, data, len, hops);
}

/** The hop limit of an IPv6 send: the default. */
uint8_t socket_hops6(const struct socket *sock, const uint8_t *dst, int scope)
{
    (void)sock;
    (void)dst;
    (void)scope;
    return IP6_HOP_LIMIT_DEFAULT;
}

/** Give an accepted connection's socket its listener's options, as
 * socket.c's `socket_take_options` gives them. */
void socket_take_options(struct socket *to, const struct socket *from)
{
    to->keepalive = from->keepalive;
    to->keepidle = from->keepidle;
    to->keepintvl = from->keepintvl;
    to->keepcnt = from->keepcnt;
    to->user_timeout = from->user_timeout;
    to->bound_device = from->bound_device;
    to->reuseaddr = from->reuseaddr;
    to->mark = from->mark;
    to->rcvbuf = from->rcvbuf;
    to->sndbuf = from->sndbuf;
    to->priority = from->priority;
    to->linger_on = from->linger_on;
    to->linger = from->linger;
    to->rcvtimeo = from->rcvtimeo;
    to->sndtimeo = from->sndtimeo;
    to->sockflags = from->sockflags;
    to->rxopt = from->rxopt;
    to->rxopt4 = from->rxopt4;
    to->ip_ttl = from->ip_ttl;
    to->tos = from->tos;
    to->hops6 = from->hops6;
    to->tclass6 = from->tclass6;
    to->pmtudisc = from->pmtudisc;
}

#endif
