/*
 * socket.c: the socket layer between the system calls and the protocols, as
 * socket.h describes it: the list of live sockets, their lifetime and locks,
 * and the datagram and stream paths. A blocking receive sleeps on the socket's
 * wait queue, and the receive path, which runs with interrupts off, fills the
 * queue and wakes it.
 */

#include "../../klog.h"
#include "socket.h"
#include "netlink.h"
#include "packet.h"
#include "raw.h"
#include "../net.h"
#include "../conntrack/conntrack.h"
#include "../filter/nftables.h"
#include "../ip/ip.h"
#include "../ip6/ip6.h"
#include "../udp/udp.h"
#include "../tcp/tcp.h"
#include "../../io/poll.h"
#include "../../serial.h"
#include "../../lib/holds.h"
#include "../../lib/kirq.h"
#include "../../lib/kstring.h"
#include "../../lib/kerrno.h"
#include "../../mm/kheap.h"
#include "../../mm/paging.h"
#include "../../mm/usercopy.h"
#include "../../ipc/unix.h"
#include "../../fs/fowner.h"
#include "../../proc/ns.h"
#include "../../proc/cgroup/cgroup.h"
#include "../driver/netdev.h"
#include "../../timer.h"
#include "sockfilter.h"

/* The live sockets, each allocated from the heap when opened and freed
 * when its last reference goes. An incoming SYN allocates one from the
 * interrupt side, which the heap allows: it masks interrupts and never
 * sleeps.
 *
 * `sockets_lock` guards the list and the inode counter, for a search or a
 * change and nothing else. It comes after the lock of TCP's tables, and no
 * lock is taken under it. A socket stays on the list until its last reference
 * goes, so what a walk reads of it, its kind, its addresses and its ports, is
 * a live socket's. */
static struct spinlock sockets_lock = SPINLOCK_INIT_NAMED("sockets");
static socket_t *sockets;
static uint32_t next_socket_inode = 1;

static uint32_t stream_ready(const struct socket *sock);

void socket_init(void)
{
    sockets = NULL;
}

/**
 * The next inode to give a socket: rising, nonzero, and not one in use.
 *
 * The number rises, so a socket made later never reads as one that is gone.
 * The counter is 32 bits and wraps, so the live sockets of both kinds, these
 * and the local ones, are checked and a number one of them has is stepped
 * over. Zero is skipped because it is what an unset field reads as. Nobody
 * else is given the number before the counter comes round again, so the local
 * sockets are asked with the lock let go.
 */
uint32_t socket_inode_next(void)
{
    for (;;) {
        uint32_t flags = spin_lock_irqsave(&sockets_lock);
        uint32_t candidate = next_socket_inode++;
        const socket_t *s = sockets;

        while (s && s->inode != candidate) {
            s = s->next;
        }
        spin_unlock_irqrestore(&sockets_lock, flags);
        if (candidate != 0 && !s && !unix_inode_used(candidate)) {
            return candidate;
        }
    }
}

struct socket *socket_alloc(int type)
{
    socket_t *sock = kzalloc(sizeof(*sock));
    uint32_t flags;

    if (!sock) {
        klog(KLOG_WARN, "socket", "open: no memory for a socket");
        return NULL;
    }
    sock->in_use = 1;
    sock->refcount = 1;
    sock->holds = 1;
    sock->type = type;
    sock->family = AF_INET;
    sock->ip_ttl = IP_TTL_DEFAULT;
    sock->mc_ttl = 1;
    sock->mc_loop = 1;
    sock->hops6 = -1;
    sock->mhops6 = 1;
    sock->mloop6 = 1;
    sock->csum6 = -1;
    sock->rcvbuf = SOCK_RCVBUF_DEFAULT;
    sock->sndbuf = type == SOCK_STREAM ? SOCK_SNDBUF_STREAM : SOCK_SNDBUF_DEFAULT;
    sock->pmtudisc = IP_PMTUDISC_WANT;
    sock->local_ip = sock->remote_ip = net_addr4(0);
    wait_queue_init(&sock->waiters);
    if (type == SOCK_STREAM) {
        sock_lock_init(&sock->lock, "TCP");
    } else {
        sock_lock_init(&sock->lock, "datagram");
    }
    spin_lock_init(&sock->accept_lock, "accept");
    spin_lock_init(&sock->rx_lock, "datagrams");
    if (type == SOCK_STREAM) {
        sock->ready = stream_ready(sock);
    }

    flags = spin_lock_irqsave(&sockets_lock);
    sock->next = sockets;
    sockets = sock;
    spin_unlock_irqrestore(&sockets_lock, flags);
    return sock;
}

void socket_number(struct socket *sock)
{
    uint32_t inode = socket_inode_next();

    socket_lock(sock);
    sock->inode = inode;
    if (sock->tcb) {
        sock->tcb->inode = inode;
    }
    socket_unlock(sock);
}

/** Store in the `ready` of the stream `sock` what it answers now, and count
 * the change. The caller holds its `accept_lock`, and has the socket unless it
 * is a listener's, whose answer is made of what that lock guards. */
static void ready_store(struct socket *sock)
{
    sock->ready = stream_ready(sock);
    sock->changes++;
}

#ifdef RACH2_LOCKDEP
/** Panic when the `ready` of the stream `sock`, which the caller has, is not
 * what its state answers: a change was not published. A socket that has ended
 * answers nobody. */
static void ready_check(struct socket *sock)
{
    uint32_t flags = spin_lock_irqsave(&sock->accept_lock);
    uint32_t ready = sock->ready, due = sock->in_use ? stream_ready(sock) : ready;

    spin_unlock_irqrestore(&sock->accept_lock, flags);
    if (ready != due) {
        klog(KLOG_ERR, "socket", "ready: %x published, %x due, state %d", (unsigned)ready,
             (unsigned)due, sock->tcb ? (int)sock->tcb->state : -1);
        k_panic("socket: a change of a stream was not published");
    }
}

/** Report a caller that changes the stream `sock` and does not have it: it is
 * neither the call that took the socket nor holds its spinlock with no call
 * in it. */
static void socket_assert_mine(const struct socket *sock)
{
    const struct sock_lock *l = &sock->lock;

    if (!sock_lock_mine(l) && (sock_owned(l) || !lockdep_is_held(&l->slock.dep))) {
        k_panic("socket: a stream changed by one who does not have it");
    }
}
#else
#define ready_check(sock)        ((void)0)
#define socket_assert_mine(sock) ((void)0)
#endif

void socket_lock(struct socket *sock)
{
    sock_lock(&sock->lock);
}

void socket_unlock(struct socket *sock)
{
    if (sock->type == SOCK_STREAM) {
        ready_check(sock);
    }
    sock_unlock(&sock->lock);
}

uint32_t socket_lock_spin(struct socket *sock)
{
    return sock_lock_spin(&sock->lock);
}

uint32_t socket_lock_spin_nested(struct socket *sock)
{
    return sock_lock_spin_nested(&sock->lock);
}

void socket_unlock_spin(struct socket *sock, uint32_t flags)
{
    if (!sock_owned(&sock->lock)) {
        ready_check(sock);
    }
    sock_unlock_spin(&sock->lock, flags);
}

/* The namespace of the sockets whose network namespace has ended. */
static struct netns net_gone;

int socket_outside(const socket_t *s)
{
    return s->ns != NULL;
}

int socket_ns_reaches(const socket_t *s, net_addr_t a, int up)
{
    struct netdev *lo = s->ns ? s->ns->lo : NULL;

    if (!s->ns) {
        return 1;
    }
    if (a.family == AF_INET6) {
        return !ip6_is_loopback(a.v6) ||
               (lo && netdev_addr6_of(lo, ip6_loopback) && (lo->up || !up));
    }
    return !IP_IS_LOOPBACK(a.v4) || (lo && lo->ip && (lo->up || !up));
}

struct netdev *socket_iface6(const socket_t *s, int ifindex)
{
    struct netdev *nd;

    if (ifindex <= 0) {
        return NULL;
    }
    nd = s->ns && ifindex == 1 ? s->ns->lo : netdev_by_index(ifindex);
    return nd && nd->ns == s->ns ? nd : NULL;
}

/**
 * The interfaces leave before what their frames fill is dropped: a frame
 * that comes between the two regions could otherwise leave a fragment, a
 * path MTU or a connection that names the namespace after it is freed. The
 * sockets leave it in a bracket, since a call and an arrival read a socket's
 * namespace inside one.
 */
void net_ns_gone(struct netns *ns)
{
    socket_t *s;
    uint32_t flags = net_lock();

    spin_lock(&sockets_lock);
    for (s = sockets; s; s = s->next) {
        if (s->ns == ns) {
            s->ns = &net_gone;
        }
    }
    spin_unlock(&sockets_lock);
    tcp_ns_gone(ns, &net_gone);
    net_unlock(flags);
    unix_ns_gone(ns);
    netdev_ns_gone(ns);
    flags = net_lock();
    ip_loop_ns_gone(ns);
    ip_frag_ns_gone(ns);
    ip_pmtu_ns_gone(ns);
    ip6_frag_ns_gone(ns);
    ip6_pmtu_ns_gone(ns);
    ct_ns_gone(ns);
    net_unlock(flags);
    nft_ns_gone(ns);
}

/** Whether `s` is one of the sockets of `family` and `type` asked for, or
 * with `type` 0 a socket of any family and type. */
static int socket_counted(const socket_t *s, int family, int type)
{
    return type == 0 || (s->type == type && s->family == family);
}

/** How many sockets of `family` and `type` there are, as `socket_counted`
 * takes them. */
static int socket_count_in(int family, int type)
{
    const socket_t *s;
    uint32_t flags = spin_lock_irqsave(&sockets_lock);
    int n = 0;

    for (s = sockets; s; s = s->next) {
        n += socket_counted(s, family, type);
    }
    spin_unlock_irqrestore(&sockets_lock, flags);
    return n;
}

int socket_count(int type)
{
    return socket_count_in(AF_INET, type);
}

int socket_snapshot(int family, int type, struct socket_row **rows)
{
    const struct netns *ns = net_ns_here();
    const socket_t *s;
    struct socket_row *out;
    uint32_t flags;
    int n, room;

    *rows = NULL;
    room = socket_count_in(family, type);
    if (room == 0) {
        return 0;
    }
    out = kmalloc(sizeof(*out) * (size_t)room);
    if (!out) {
        return -1;
    }
    n = 0;
    flags = spin_lock_irqsave(&sockets_lock);
    for (s = sockets; s && n < room; s = s->next) {
        if (!socket_counted(s, family, type) || s->ns != ns) {
            continue;
        }
        out[n].local_port = type == SOCK_RAW ? s->protocol : s->local_port;
        out[n].local_ip = s->local_ip;
        out[n].remote_ip = s->remote_ip;
        out[n].remote_port = s->remote_port;
        out[n].connected = s->connected;
        out[n].rxq = s->rq.bytes;
        out[n].uid = s->uid;
        out[n].inode = s->inode;
        n++;
    }
    spin_unlock_irqrestore(&sockets_lock, flags);
    *rows = out;
    return n;
}

void socket_ref(struct socket *sock)
{
    if (sock) {
        holds_get(&sock->refcount);
    }
}

void socket_hold(struct socket *sock)
{
    holds_get(&sock->holds);
}

void socket_put(struct socket *sock)
{
    if (holds_put(&sock->holds)) {
        kfree(sock);
    }
}

/** Take the closed socket `sock` off the list. */
static void socket_unlist(struct socket *sock)
{
    uint32_t flags = spin_lock_irqsave(&sockets_lock);
    socket_t **link = &sockets;

    while (*link && *link != sock) {
        link = &(*link)->next;
    }
    if (*link) {
        *link = sock->next;
    }
    spin_unlock_irqrestore(&sockets_lock, flags);
}

/** Close the connection of the stream `sock`, or stop it as a listener, and
 * give back the port its bind counted. The caller has the socket. */
static void stream_end(struct socket *sock)
{
    if (sock->listening) {
        socket_unlisten(sock);
    } else {
        tcp_close(sock);
    }
    if (sock->port_held) {
        tcp_port_unhold(sock->port_held);
        sock->port_held = 0;
    }
}

/**
 * Tear down `sock`, whose last reference has gone; a stream is the caller's.
 * What the socket holds of others goes here; the record itself may stay for a
 * connection that finishes its close, or a search that found it (`holds`). Each
 * connection a listener has queued is a socket that is not listening, so that
 * its own end, inside this one, is one level deep. A netlink socket's part
 * comes before the bracket, since a family it tells of the close may sleep. A
 * connection ends beside other packets, since an arrival may end one
 * (`socket_tcp_accept`). A listener, a member of a group and a datagram socket
 * change what packets read, and end with the stack to themselves.
 */
static void socket_end(struct socket *sock)
{
    int beside = sock->type == SOCK_STREAM && !sock->listening && sock->ngroups6 == 0;
    uint32_t flags;

    if (sock->family == AF_NETLINK) {
        netlink_close(sock);
    }
    flags = beside ? net_enter() : net_lock();
    socket_leave_groups6(sock);
    if (sock->family == AF_PACKET) {
        packet_unbind(sock);
    } else if (sock->type == SOCK_RAW) {
        raw_unregister(sock);
    } else if (sock->type == SOCK_DGRAM && sock->local_port != 0) {
        udp_unbind(sock);
    } else if (sock->type == SOCK_STREAM) {
        stream_end(sock);
    }

    socket_unlist(sock);
    sock->in_use = 0;
    sock_dgq_flush(&sock->rq);
    sock_dgq_flush(&sock->errq);
    if (sock->group) {
        cgroup_put(sock->group);
        sock->group = NULL;
    }
    sock_filter_free(sock->filter);
    sock->filter = NULL;
    fown_put(sock->owner);
    sock->owner = NULL;
    net_unlock(flags);
}

void socket_unref(struct socket *sock)
{
    if (!sock || !holds_put(&sock->refcount)) {
        return;
    }
    socket_lock(sock);
    socket_end(sock);
    socket_unlock(sock);
    socket_put(sock);
}

void socket_unref_locked(struct socket *sock)
{
    if (holds_put(&sock->refcount)) {
        socket_end(sock);
        socket_put(sock);
    }
}

void socket_set_owner(struct socket *sock, struct fown *owner)
{
    socket_lock(sock);
    if (!sock->owner) {
        sock->owner = fown_get(owner);
    }
    socket_unlock(sock);
}

void socket_set_group(struct socket *sock, struct cgroup *group)
{
    if (group) {
        cgroup_get(group);
    }
    sock->group = group;
}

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
    to->filter_locked = from->filter_locked;
    socket_set_group(to, from->group);
}

uint32_t socket_rx_ifindex(void)
{
    const struct netdev *lo;

    if (ip_rx_ifindex != 0) {
        return (uint32_t)ip_rx_ifindex;
    }
    lo = ip_ns && ip_ns->lo ? ip_ns->lo : netdev_loopback();
    return lo ? (uint32_t)lo->index : 1u;
}

uint32_t socket_rx_reply4(uint32_t dst)
{
    const struct netdev *nd;

    if (net_addr_local(net_addr4(dst))) {
        return dst;
    }
    if (ip_rx_ifindex != 0) {
        nd = netdev_by_index(ip_rx_ifindex);
    } else {
        nd = ip_ns && ip_ns->lo ? ip_ns->lo : netdev_loopback();
    }
    return nd ? nd->ip : 0;
}

uint64_t socket_deadline(const struct socket *sock, int send)
{
    uint64_t limit = send ? sock->sndtimeo : sock->rcvtimeo;

    if (limit == 0 || limit == SOCK_TIMEO_NOW) {
        return limit;
    }
    /* the tick under way is partial, so the wait ends a tick later */
    return tick_count() + limit + 1u;
}

/* The wait of `socket_wait`: its condition, or the call's deadline. */
struct socket_timed {
    int (*cond)(void *);
    void *arg;
    uint64_t deadline;
};

/** The wait condition of `socket_wait`, `arg` its `struct socket_timed`:
 * the caller's condition holds, or the deadline has passed. */
static int socket_timed_ready(void *arg)
{
    struct socket_timed *t = (struct socket_timed *)arg;

    return t->cond(t->arg) || (t->deadline != 0 && tick_count() >= t->deadline);
}

int socket_wait(struct socket *sock, int (*cond)(void *), void *arg, uint64_t deadline)
{
    struct socket_timed t;
    int rc;

    if (deadline == SOCK_TIMEO_NOW) {
        return cond(arg) ? 0 : -EAGAIN;
    }
    if (deadline == 0) {
        return wq_wait_event(&sock->waiters, cond, arg);
    }
    t.cond = cond;
    t.arg = arg;
    t.deadline = deadline;
    current_proc->wakeup_tick = deadline;
    rc = wq_wait_event(&sock->waiters, socket_timed_ready, &t);
    current_proc->wakeup_tick = 0;
    if (rc < 0) {
        current_proc->restart_kind = RESTART_NONE;
        return rc;
    }
    return cond(arg) || tick_count() < deadline ? 0 : -EAGAIN;
}

/* What `socket_stream_wait` sleeps on: a change of the stream since `seen`. */
struct stream_seen {
    const struct socket *sock;
    uint32_t seen;
};

/** The wait predicate of `socket_stream_wait`: the stream has changed. */
static int stream_changed(void *arg)
{
    const struct stream_seen *s = (const struct stream_seen *)arg;

    return s->sock->changes != s->seen;
}

/**
 * The count of changes is read while the caller has the socket, so that a
 * change after `cond` was asked, by the work left to the caller or by whoever
 * takes the socket next, ends the sleep before it begins.
 */
int socket_stream_wait(struct socket *sock, int (*cond)(void *), void *arg, uint64_t deadline)
{
    struct stream_seen s;
    int rc;

    s.sock = sock;
    while (!cond(arg)) {
        if (deadline == SOCK_TIMEO_NOW) {
            return -EAGAIN;
        }
        s.seen = sock->changes;
        socket_unlock(sock);
        rc = socket_wait(sock, stream_changed, &s, deadline);
        socket_lock(sock);
        if (rc < 0) {
            return cond(arg) ? 0 : rc;
        }
    }
    return 0;
}

/** The wait predicate of a lingering close: the connection has left the
 * states that wait for the peer's acknowledgement of the FIN, as Linux's
 * sk_stream_closing judges, or has no block. */
static int linger_done(void *arg)
{
    struct socket *sock = (struct socket *)arg;
    struct tcb *tcb = sock->tcb;

    return !tcb || (tcb->state != TCP_FIN_WAIT_1 && tcb->state != TCP_CLOSING &&
                    tcb->state != TCP_LAST_ACK);
}

/** Obey SO_LINGER on `sock`, whose last descriptor closes, as `socket_close`
 * says. The caller has the socket. */
static void stream_linger(struct socket *sock)
{
    const struct tcb *tcb = sock->tcb;

    if (sock->type != SOCK_STREAM || !sock->linger_on || sock->listening || !tcb ||
        tcb->recv_tail != tcb->recv_head) {
        return;
    }
    if (sock->linger == 0) {
        tcp_forget_queued(sock);
    } else if (!current_proc->exit_begun && !proc_is_kthread(current_proc) &&
               (tcb->state == TCP_ESTABLISHED || tcb->state == TCP_CLOSE_WAIT)) {
        uint64_t deadline = tick_count() + tick_span((int64_t)sock->linger, 0) + 1u;

        (void)tcp_shutdown(sock, 0, 1);
        (void)socket_stream_wait(sock, linger_done, sock, deadline);
    }
}

void socket_close(struct socket *sock)
{
    if (!sock || !holds_put(&sock->refcount)) {
        return;
    }
    socket_lock(sock);
    stream_linger(sock);
    socket_end(sock);
    socket_unlock(sock);
    socket_put(sock);
}

void socket_leave_groups6(struct socket *sock)
{
    int i;

    for (i = 0; i < sock->ngroups6; i++) {
        struct netdev *nd = socket_iface6(sock, sock->groups6[i].ifindex);

        if (nd) {
            netdev_leave6(nd, sock->groups6[i].group);
        }
    }
    sock->ngroups6 = 0;
}

void socket_udp_deliver(struct socket *sock, net_addr_t src_ip, uint16_t src_port,
                        const uint8_t *data, uint16_t len)
{
    socket_udp_deliver_info(sock, src_ip, src_port, data, len, NULL);
}

/** A connected socket takes datagrams from its peer and from nobody else,
 * which is what `connect` means for UDP. */
void socket_udp_deliver_info(struct socket *sock, net_addr_t src_ip, uint16_t src_port,
                             const uint8_t *data, uint16_t len, const struct net_rxinfo *info)
{
    struct sock_dgram meta;
    int kept;

    if (sock->connected &&
        (!net_addr_equal(src_ip, sock->remote_ip) || src_port != sock->remote_port)) {
        return;
    }
    k_memset(&meta, 0, sizeof(meta));
    meta.src = src_ip;
    meta.port = src_port;
    if (info) {
        meta.info = *info;
    } else {
        meta.info.dst = net_addr4(0);
        meta.info.hlim = -1;
        meta.info.tclass = -1;
    }
    spin_lock(&sock->rx_lock);
    meta.info.drops = sock->drops;
    kept = sock_dgq_keep(&sock->rq, sock->rcvbuf, &meta, data, len) != NULL;
    sock->drops += !kept;
    spin_unlock(&sock->rx_lock);
    if (!kept) {
        if (src_ip.family == AF_INET6) {
            net_mib6.udp6_in_errors++;
        } else {
            net_mib.udp_in_errors++;
            net_mib.udp_rcvbuf_errors++;
        }
        return;
    }
    wq_wake(&sock->waiters, WQ_DATA);
}

/** The wait predicate of a stream receive: bytes are buffered, the FIN
 * came, the connection is closed, the socket was shut for receiving, or it
 * has no block, which a sharer's shutdown in SYN_SENT freed during the
 * wait. */
static int tcp_recv_ready(void *arg)
{
    socket_t *sock = (socket_t *)arg;
    struct tcb *tcb = sock->tcb;
    if (!tcb || (sock->shutdown & SOCK_RCV_SHUTDOWN)) {
        return 1;
    }
    return (tcb->recv_tail - tcb->recv_head) != 0 || tcb->fin_received || tcb->state == TCP_CLOSED;
}

/** A stream's error is its socket's, which the caller has. Most calls find
 * none, which takes no lock. */
int socket_dgram_error(struct socket *sock)
{
    uint32_t flags;
    int err;

    if (sock->so_error == 0) {
        return 0;
    }
    flags = net_enter();
    spin_lock(&sock->rx_lock);
    err = sock->so_error;
    sock->so_error = 0;
    spin_unlock(&sock->rx_lock);
    socket_publish(sock);
    net_unlock(flags);
    return -err;
}

/** Whether a datagram waits on `sock`, or on a netlink socket an answer. The
 * count is one word, which a receive judges again under the lock of the
 * queue. */
static int dgram_waits(const struct socket *sock)
{
    return sock->rq.count != 0;
}

/** The wait predicate of a datagram receive: a datagram waits, whatever the
 * family, the socket has an error pending, or it was shut for receiving. */
static int dgram_ready(void *arg)
{
    socket_t *sock = (socket_t *)arg;

    return dgram_waits(sock) || sock->so_error != 0 || (sock->shutdown & SOCK_RCV_SHUTDOWN);
}

int socket_dgram_nowait(struct socket *sock)
{
    int rc = socket_dgram_error(sock);

    return rc == 0 && !dgram_waits(sock) ? -EAGAIN : rc;
}

/** An error pending goes before any datagram, as Linux's receive reports
 * it first. The socket is let go only for the sleep, so that a send and a
 * second receive go on meanwhile, and all is judged again after it: a
 * datagram that another receive took sends this one back to wait, within the
 * one deadline. A socket shut for receiving with nothing queued ends the
 * wait, as Linux's __skb_wait_for_more_packets ends it with no error at
 * RCV_SHUTDOWN (net/core/datagram.c:103-105, 130-133 in 6.12.115). */
int socket_dgram_wait(struct socket *sock)
{
    uint64_t deadline = socket_deadline(sock, 0);
    int rc;

    for (;;) {
        rc = socket_dgram_error(sock);
        if (rc != 0) {
            return rc;
        }
        if (dgram_waits(sock)) {
            return 0;
        }
        if (sock->shutdown & SOCK_RCV_SHUTDOWN) {
            return SOCK_RECV_SHUT;
        }
        socket_unlock(sock);
        rc = socket_wait(sock, dgram_ready, sock, deadline);
        socket_lock(sock);
        if (rc < 0) {
            return rc;
        }
    }
}

struct sock_dgram *socket_dgram_take(struct socket *sock, int peek)
{
    uint32_t flags = net_enter();
    struct sock_dgram *d;

    spin_lock(&sock->rx_lock);
    d = peek ? sock->rq.head : sock_dgq_pop(&sock->rq);
    spin_unlock(&sock->rx_lock);
    if (d) {
        if (sock->family == AF_PACKET) {
            packet_note(sock, d);
        }
        sock->rx_last = d->info;
        sock->rx_any = 1;
    }
    net_unlock(flags);
    return d;
}

int socket_accept_full(const struct socket *listen_sock)
{
    return ((listen_sock->accept_tail + 1) & (SOCK_ACCEPT_BACKLOG - 1)) == listen_sock->accept_head;
}

/* Whether a connection closed for a full accept queue has been logged; one
 * line says what the peers then see, and a listener that falls behind does not
 * fill the log. */
static int accept_refusal_logged;

/**
 * The accept queue is a ring whose size is a power of two, and its indexes
 * wrap by a mask. `tcp_rx` answers a SYN with a reset while the queue is
 * full, so a full queue here meets a connection that completed after the
 * queue filled, and its close sends a FIN. A listener that has stopped has
 * emptied its queue, so the connection is reset as those of the queue were
 * (Linux's inet_csk_reqsk_queue_add).
 */
void socket_tcp_accept(struct socket *listen_sock, struct socket *conn_sock)
{
    uint32_t flags;
    int listening, full;

    if (!listen_sock || !conn_sock)
        return;

    socket_publish(conn_sock);
    flags = spin_lock_irqsave(&listen_sock->accept_lock);
    listening = listen_sock->listening;
    full = socket_accept_full(listen_sock);
    if (listening && !full) {
        listen_sock->accept_queue[listen_sock->accept_tail] = conn_sock;
        listen_sock->accept_tail = (listen_sock->accept_tail + 1) & (SOCK_ACCEPT_BACKLOG - 1);
        ready_store(listen_sock);
    }
    spin_unlock_irqrestore(&listen_sock->accept_lock, flags);
    if (listening && !full) {
        wq_wake(&listen_sock->waiters, WQ_ALL | WQ_TELL(WQ_DATA));
        return;
    }
    if (!listening) {
        tcp_forget_queued(conn_sock);
    } else if (!accept_refusal_logged) {
        accept_refusal_logged = 1;
        klog(KLOG_WARN, "socket",
             "accept: the queue is full and a connection is closed; later ones are not recorded");
    }
    socket_unref_locked(conn_sock);
}

/** Take the oldest connection off the accept queue of `sock`, or NULL when it
 * is empty. The caller holds `accept_lock`. */
static struct socket *accept_pop(struct socket *sock)
{
    struct socket *conn;

    if (sock->accept_head == sock->accept_tail) {
        return NULL;
    }
    conn = sock->accept_queue[sock->accept_head];
    sock->accept_head = (sock->accept_head + 1) & (SOCK_ACCEPT_BACKLOG - 1);
    ready_store(sock);
    return conn;
}

struct socket *socket_tcp_dequeue(struct socket *listen_sock)
{
    uint32_t flags = spin_lock_irqsave(&listen_sock->accept_lock);
    struct socket *conn = listen_sock->listening ? accept_pop(listen_sock) : NULL;

    spin_unlock_irqrestore(&listen_sock->accept_lock, flags);
    return conn;
}

/** Set whether `sock`, which the caller has, takes connections. */
static void listening_set(struct socket *sock, int on)
{
    uint32_t flags = spin_lock_irqsave(&sock->accept_lock);

    sock->listening = on;
    ready_store(sock);
    spin_unlock_irqrestore(&sock->accept_lock, flags);
}

void socket_listen(struct socket *sock)
{
    listening_set(sock, 1);
}

/**
 * The queue is closed first, so that a handshake that ends meanwhile finds the
 * listener stopped and is reset (`socket_tcp_accept`); then the block and the
 * handshakes go, and last what was queued. Linux's inet_csk_listen_stop gives
 * each connection of the accept queue to inet_child_forget, whose
 * tcp_disconnect resets it (net/ipv4/inet_connection_sock.c:1388-1391, 1537 in
 * 6.12.115), so the peer reads ECONNRESET, not the end of input a FIN would
 * give. Nobody has a connection of the queue, which has no descriptor yet, so
 * its spinlock is enough.
 */
void socket_unlisten(struct socket *sock)
{
    uint32_t flags = net_lock();
    struct socket *conn;

    listening_set(sock, 0);
    tcp_close(sock);
    for (;;) {
        uint32_t held = spin_lock_irqsave(&sock->accept_lock);

        conn = accept_pop(sock);
        spin_unlock_irqrestore(&sock->accept_lock, held);
        if (!conn) {
            break;
        }
        socket_hold(conn);
        held = socket_lock_spin(conn);
        tcp_forget_queued(conn);
        socket_unref_locked(conn);
        socket_unlock_spin(conn, held);
        socket_put(conn);
    }
    socket_publish(sock); /* it has no block now, which polls POLLHUP */
    net_unlock(flags);
}

/** Publish the stream `sock`, unless it is NULL, and wake every waiter of it
 * for every kind of change, with `told` for the owner of an O_ASYNC
 * (`WQ_TELL`). */
static void stream_wake(struct socket *sock, uint32_t told)
{
    if (!sock)
        return;

    socket_publish(sock);
    wq_wake(&sock->waiters, WQ_ALL | WQ_TELL(told));
}

void socket_tcp_connected(struct socket *sock)
{
    stream_wake(sock, WQ_ROOM);
}

void socket_tcp_error(struct socket *sock)
{
    stream_wake(sock, WQ_ERROR);
}

void socket_tcp_closed(struct socket *sock)
{
    stream_wake(sock, 0);
}

void socket_tcp_writable(struct socket *sock)
{
    if (!sock)
        return;

    socket_publish(sock);
    wq_wake(&sock->waiters, WQ_ROOM);
}

/** Whether the connection `tcb`, NULL for none, takes bytes to send: it is in
 * a sending state and was not shut down for writing. */
static int send_open(const struct tcb *tcb)
{
    return tcb && !tcb->fin_pending &&
           (tcb->state == TCP_ESTABLISHED || tcb->state == TCP_CLOSE_WAIT);
}

/** The wait predicate of a stream send: the send ring has room, or the
 * connection no longer sends (`send_open`), so that a blocked sender stops
 * waiting and reports it, as Linux's sk_stream_wait_memory stops at
 * SEND_SHUTDOWN. */
static int send_space_ready(void *arg)
{
    const struct tcb *tcb = ((struct socket *)arg)->tcb;

    return !send_open(tcb) || tcp_send_room(tcb) > 0;
}

/** Whether a poll calls the connection `tcb`, which sends, writable: the room
 * in its send ring is at least half of what is queued, a third of the whole,
 * as Linux's sk_stream_is_writeable has it (include/net/sock.h:1401-1405 in
 * 6.18). A program that sends some KiB after the poll on a blocking socket so
 * does not wait for room in the send while the other direction fills, where
 * one free byte would have it wait for the rest. */
static int send_roomy(const struct tcb *tcb)
{
    uint32_t room = tcp_send_room(tcb);

    return room != 0 && room >= (tcb->send_tail - tcb->send_ack) / 2u;
}

/** The wait predicate of a send on a connection still in its handshake:
 * the connection has left SYN_SENT and SYN_RCVD, or has an error, as
 * Linux's sk_stream_wait_connect (net/core/stream.c:75-78) waits. */
static int send_connect_ready(void *arg)
{
    struct socket *sock = (struct socket *)arg;
    struct tcb *tcb = sock->tcb;

    return !tcb || tcb->so_error != 0 || (tcb->state != TCP_SYN_SENT && tcb->state != TCP_SYN_RCVD);
}

/**
 * What a read of the stream socket `sock`, which has no block, answers:
 * the error a shutdown in SYN_SENT recorded, ECONNRESET, once, then 0, the
 * end of input, when the socket was shut for receiving, and otherwise
 * -ENOTCONN, as Linux's tcp_recvmsg tests sk_err, then RCV_SHUTDOWN, then
 * TCP_CLOSE (net/ipv4/tcp.c:2687-2700 in 6.12.115).
 */
static int tcp_unconnected_error(struct socket *sock)
{
    int err = socket_dgram_error(sock);

    if (err != 0) {
        return err;
    }
    return (sock->shutdown & SOCK_RCV_SHUTDOWN) ? 0 : -ENOTCONN;
}

/**
 * The reason the connection `tcb` ended, as a negative errno, or `fallback`
 * when none was recorded or `tcb` is NULL.
 *
 * Whatever ended the connection put the reason in the block's `so_error`,
 * and a reader or a writer of a connection that is gone is given it; a bare
 * -1 would reach the program as `EPERM`. The reason is cleared once given. A
 * block with no reason answers `fallback`, the errno the caller gives for
 * its own case: `-EPIPE` for a sender, `-ECONNRESET` for a reader.
 */
static int tcp_dead_error(struct tcb *tcb, int fallback)
{
    if (tcb && tcb->so_error != 0) {
        int err = (int)tcb->so_error;

        tcb->so_error = 0;
        socket_publish(tcb->sock);
        return -err;
    }
    return fallback;
}

/**
 * `tcp_send` copies what fits without waiting: 0 for a full ring,
 * TCP_SEND_CONNECTING for a connection still in its handshake, and -1 for a
 * block that is gone or not sending. A blocking socket sleeps for room,
 * which `socket_tcp_writable` wakes it for when an ACK frees some, so a
 * nonzero request never returns 0, which a caller would take for the end of
 * input. A send on a connection still in its handshake fails with its
 * pending error if it has one, and otherwise with EAGAIN when nonblocking,
 * or sleeps until the handshake ends and sends then, as Linux's
 * tcp_sendmsg_locked (net/ipv4/tcp.c:1106-1111) has sk_stream_wait_connect
 * (net/core/stream.c:62-82) do; EPIPE comes only from the other states. A
 * socket left with no block, by a shutdown in SYN_SENT before the send or
 * during its wait, fails with the error it recorded, ECONNRESET, once, and
 * EPIPE after, as sk_stream_wait_connect returns sock_error before EPIPE
 * (net/core/stream.c:63-67), and tcp_sendmsg_locked waits there in every
 * state but ESTABLISHED and CLOSE_WAIT (net/ipv4/tcp.c:1106-1111).
 */
int socket_tcp_send(struct socket *sock, const uint8_t __user *buf, int len, int urgent,
                    uint64_t deadline)
{
    for (;;) {
        int rc, sent = tcp_send(sock, buf, len, urgent);

        if (sent == TCP_SEND_CONNECTING) {
            if (sock->tcb->so_error != 0) {
                return tcp_dead_error(sock->tcb, -EPIPE);
            }
            rc = socket_stream_wait(sock, send_connect_ready, sock, deadline);
        } else if (sent == -1) {
            if (!sock->tcb) {
                rc = socket_dgram_error(sock);
                return rc != 0 ? rc : -EPIPE;
            }
            return tcp_dead_error(sock->tcb, -EPIPE);
        } else if (sent != 0 || len == 0) {
            return sent;
        } else {
            rc = socket_stream_wait(sock, send_space_ready, sock, deadline);
        }
        if (rc < 0) {
            return rc;
        }
    }
}

/**
 * Deliver what the calling thread put on the loopback's backlog, letting go of
 * the stream `sock` meanwhile, as the return of its call would (`isr_leave`)
 * and as Linux's local_bh_enable does at each segment sent. A peer on this
 * machine so has the bytes, and may have acknowledged them, before the sender
 * sleeps; left to the idle wait, they would wait for every other thread that
 * is ready on this processor.
 */
static void stream_deliver(struct socket *sock)
{
    uint32_t flags;

    socket_unlock(sock);
    flags = kirq_save();
    (void)ip_loop_drain_from(IP_LOOP_FROM_CALL);
    kirq_restore(flags);
    socket_lock(sock);
}

/**
 * A signal ends a send that finds the ring full before any sleep, as in Linux's
 * sk_stream_wait_memory (net/core/stream.c:141-144 in 6.18), so that a peer
 * that reads fast does not carry a long send past it. The error a connection
 * ended with stays recorded, as tcp_sendmsg_locked returns what it copied and
 * takes sk_err only when that is nothing (net/ipv4/tcp.c:1397-1406). A
 * connection once established keeps its block until the socket's close, so the
 * rest cannot go to another peer.
 */
int socket_tcp_goes_on(struct socket *sock, uint64_t deadline)
{
    if (!send_space_ready(sock)) {
        if (deadline == SOCK_TIMEO_NOW || signal_pending()) {
            return 0;
        }
        stream_deliver(sock);
        if (socket_stream_wait(sock, send_space_ready, sock, deadline) < 0) {
            return 0;
        }
    }
    return send_open(sock->tcb);
}

/** Copy the `n` bytes at `src` into the receive ring of `tcb` at the count
 * `at`, in at most two calls: the ring's size is a power of two and its index
 * wraps through a mask, so a run that crosses the end is two straight runs. */
static void recv_ring_put(struct tcb *tcb, uint32_t at, const uint8_t *src, uint32_t n)
{
    uint32_t head = at & (tcb->recv_size - 1);
    uint32_t first = tcb->recv_size - head;

    if (first > n) {
        first = n;
    }
    k_memcpy(tcb->recv_buf + head, src, first);
    if (n > first) {
        k_memcpy(tcb->recv_buf, src + first, n - first);
    }
}

/** The table of receive-buffer ends of `tcb`, the heap's or the block's
 * own, with its entries in `*cap`. */
static uint32_t *recv_seg_table(struct tcb *tcb, uint32_t *cap)
{
    if (tcb->recv_seg_heap) {
        *cap = tcb->recv_seg_cap;
        return tcb->recv_seg_heap;
    }
    *cap = TCP_RECV_SEGS;
    return tcb->recv_seg_end;
}

/** The end of the `i`th oldest receive buffer of `tcb`. */
static uint32_t recv_seg_at(struct tcb *tcb, uint32_t i)
{
    uint32_t cap;
    const uint32_t *table = recv_seg_table(tcb, &cap);

    return table[(tcb->recv_seg_first + i) % cap];
}

/** Drop the ends of the receive buffers of `tcb` that `recv_head` has
 * passed, and give back the heap's table once none is left. */
static void recv_seg_trim(struct tcb *tcb)
{
    uint32_t cap;

    (void)recv_seg_table(tcb, &cap);
    while (tcb->recv_seg_count > 0 && (int32_t)(recv_seg_at(tcb, 0) - tcb->recv_head) <= 0) {
        tcb->recv_seg_first = (tcb->recv_seg_first + 1u) % cap;
        tcb->recv_seg_count--;
    }
    if (tcb->recv_seg_count == 0 && tcb->recv_seg_heap) {
        kfree(tcb->recv_seg_heap);
        tcb->recv_seg_heap = NULL;
        tcb->recv_seg_cap = 0;
        tcb->recv_seg_first = 0;
    }
}

/** Double the table of receive-buffer ends of `tcb` on the heap, its
 * entries kept in order from the first; refused when the table would take
 * more bytes than the receive ring, or the heap has no room. Returns 1, or
 * 0 when refused. */
static int recv_seg_grow(struct tcb *tcb)
{
    uint32_t cap, i, *bigger;
    uint32_t *table = recv_seg_table(tcb, &cap);

    if (cap > tcb->recv_size / (2u * (uint32_t)sizeof(uint32_t))) {
        return 0;
    }
    bigger = kmalloc((size_t)cap * 2u * sizeof(uint32_t));
    if (!bigger) {
        return 0;
    }
    for (i = 0; i < tcb->recv_seg_count; i++) {
        bigger[i] = table[(tcb->recv_seg_first + i) % cap];
    }
    if (tcb->recv_seg_heap) {
        kfree(tcb->recv_seg_heap);
    }
    tcb->recv_seg_heap = bigger;
    tcb->recv_seg_cap = cap * 2u;
    tcb->recv_seg_first = 0;
    return 1;
}

/** End a receive buffer of `tcb` at `recv_tail`, in a table grown when it
 * is full, or move the last one's end there when it cannot grow. */
static void recv_seg_add(struct tcb *tcb)
{
    uint32_t cap, *table;

    recv_seg_trim(tcb);
    table = recv_seg_table(tcb, &cap);
    if (tcb->recv_seg_count == cap) {
        if (!recv_seg_grow(tcb)) {
            table[(tcb->recv_seg_first + cap - 1u) % cap] = tcb->recv_tail;
            return;
        }
        table = recv_seg_table(tcb, &cap);
    }
    table[(tcb->recv_seg_first + tcb->recv_seg_count) % cap] = tcb->recv_tail;
    tcb->recv_seg_count++;
}

/**
 * `recv_head` and `recv_tail` are free-running counts, masked to the ring's
 * size where they index it. The wake is for data, and comes only when bytes
 * were taken: a full ring takes none, and an edge-triggered registration for
 * input would be told of data with nothing new to read.
 */
uint16_t socket_tcp_deliver(struct socket *sock, const uint8_t *data, uint16_t len)
{
    struct tcb *tcb;
    uint32_t free_space, copy_len;

    if (!sock || !sock->tcb)
        return 0;
    tcb = sock->tcb;

    free_space = tcb->recv_size - (tcb->recv_tail - tcb->recv_head);
    copy_len = (uint32_t)len;
    if (copy_len > free_space)
        copy_len = free_space;

    recv_ring_put(tcb, tcb->recv_tail, data, copy_len);
    tcb->recv_tail += copy_len;

    if (copy_len > 0) {
        recv_seg_add(tcb);
        socket_publish(sock);
        wq_wake(&sock->waiters, WQ_DATA);
    }
    return (uint16_t)copy_len;
}

/** The bytes go where the stream puts them once the hole is filled. Data
 * that fills the hole later writes over them only with the same bytes, since
 * a byte of a stream has one value. */
uint16_t socket_tcp_hold(struct socket *sock, uint32_t offset, const uint8_t *data, uint16_t len)
{
    struct tcb *tcb;
    uint32_t free_space, copy_len;

    if (!sock || !sock->tcb)
        return 0;
    tcb = sock->tcb;

    free_space = tcb->recv_size - (tcb->recv_tail - tcb->recv_head);
    if (offset >= free_space)
        return 0;
    copy_len = (uint32_t)len;
    if (copy_len > free_space - offset)
        copy_len = free_space - offset;

    recv_ring_put(tcb, tcb->recv_tail + offset, data, copy_len);
    return (uint16_t)copy_len;
}

void socket_tcp_release(struct socket *sock, uint32_t n)
{
    if (!sock || !sock->tcb || n == 0)
        return;
    sock->tcb->recv_tail += n;
    recv_seg_add(sock->tcb);
    socket_publish(sock);
    wq_wake(&sock->waiters, WQ_DATA);
}

/** `fin_received` comes first, then an error the connection recorded, then the
 * receive shutdown, as Linux's tcp_recvmsg_locked tests SOCK_DONE, sk_err and
 * RCV_SHUTDOWN in that order (net/ipv4/tcp.c:2684-2693 in 6.12.115): a
 * socket shut for receiving whose connection is then reset reads
 * ECONNRESET once, then 0. A sharer's shutdown in SYN_SENT leaves no block
 * (`tcp_unconnected_error`). */
int socket_tcp_empty(struct socket *sock)
{
    struct tcb *tcb = sock->tcb;

    if (!tcb)
        return tcp_unconnected_error(sock);
    if (tcb->state == TCP_LISTEN)
        return -ENOTCONN;
    if (tcb->fin_received)
        return 0;
    if (tcb->so_error != 0)
        return tcp_dead_error(tcb, -ECONNRESET);
    if (sock->shutdown & SOCK_RCV_SHUTDOWN)
        return 0;
    return tcb->state == TCP_CLOSED ? -ECONNRESET : SOCK_EAGAIN;
}

int socket_tcp_wait(struct socket *sock, uint64_t deadline)
{
    return socket_stream_wait(sock, tcp_recv_ready, sock, deadline);
}

/** The bytes lie in the ring in at most two straight runs (`recv_ring_put`). */
int socket_tcp_copy(const struct socket *sock, uint32_t off, uint8_t __user *buf, uint32_t len)
{
    const struct tcb *tcb = sock->tcb;
    uint32_t head = (tcb->recv_head + off) & (tcb->recv_size - 1);
    uint32_t first = tcb->recv_size - head;

    if (first > len) {
        first = len;
    }
    if (copy_to_user(buf, tcb->recv_buf + head, first) != 0) {
        return -EFAULT;
    }
    if (len > first && copy_to_user(buf + first, tcb->recv_buf, len - first) != 0) {
        return -EFAULT;
    }
    return 0;
}

void socket_tcp_take(struct socket *sock, uint32_t n)
{
    struct tcb *tcb = sock->tcb;

    tcb->recv_head += n;
    if (tcp_mark_from(tcb, tcb->recv_head) == TCP_NO_MARK) {
        tcb->urg_state = TCP_URG_NONE; /* the read has passed the mark */
    }
    socket_publish(sock);
}

void socket_tcp_urgent(struct socket *sock)
{
    socket_publish(sock);
    wq_wake(&sock->waiters, WQ_DATA);
}

/** The order of the tests is Linux's tcp_recv_urg's, after tcp_recvmsg_locked's
 * of a listener: with no urgent byte to read, -EINVAL comes before the end of
 * the connection. */
int socket_tcp_oob(struct socket *sock, int peek, uint8_t *byte)
{
    struct tcb *tcb = sock->tcb;

    if (sock->listening) {
        return -ENOTCONN;
    }
    if (!tcb || (sock->sockflags & SOCK_F_OOBINLINE) || tcb->urg_state == TCP_URG_NONE ||
        tcb->urg_state == TCP_URG_TAKEN) {
        return -EINVAL;
    }
    if (tcb->state == TCP_CLOSED && !tcb->fin_received) {
        return -ENOTCONN;
    }
    if (tcb->urg_state == TCP_URG_HERE) {
        *byte = tcb->urg_byte;
        if (!peek) {
            tcb->urg_state = TCP_URG_TAKEN;
            socket_publish(sock);
        }
        return 1;
    }
    return tcb->state == TCP_CLOSED || tcb->fin_received || (sock->shutdown & SOCK_RCV_SHUTDOWN)
               ? 0
               : SOCK_EAGAIN;
}

/** A byte past every recorded end, which the table's invariant rules out, is
 * counted to the tail. */
uint32_t socket_tcp_buffer(struct socket *sock, uint32_t off)
{
    struct tcb *tcb;
    uint32_t at, n = 0, i;

    if (!sock)
        return 0;
    tcb = sock->tcb;
    if (tcb && tcb->state != TCP_LISTEN && tcb->recv_tail - tcb->recv_head > off) {
        at = tcb->recv_head + off;
        n = tcb->recv_tail - at;
        recv_seg_trim(tcb);
        for (i = 0; i < tcb->recv_seg_count; i++) {
            uint32_t end = recv_seg_at(tcb, i);

            if ((int32_t)(end - at) > 0) {
                n = end - at;
                break;
            }
        }
    }
    return n;
}

/* What `socket_tcp_wait_more` waits on: the socket, and the bytes queued
 * that do not count. */
struct tcp_more {
    socket_t *sock;
    uint32_t have;
};

/** The wait predicate of `socket_tcp_wait_more`: more than `have` bytes are
 * buffered, or the input ended, the socket was shut for receiving, the
 * connection closed or has an error, or the socket has no block. */
static int tcp_more_ready(void *arg)
{
    const struct tcp_more *m = (const struct tcp_more *)arg;
    struct tcb *tcb = m->sock->tcb;

    if (!tcb || (m->sock->shutdown & SOCK_RCV_SHUTDOWN)) {
        return 1;
    }
    return tcb->recv_tail - tcb->recv_head > m->have || tcb->fin_received ||
           tcb->state == TCP_CLOSED || tcb->so_error != 0;
}

int socket_tcp_wait_more(struct socket *sock, uint32_t have, uint64_t deadline)
{
    struct tcp_more m;
    int rc;

    if (!sock || !sock->tcb || sock->tcb->state == TCP_LISTEN)
        return 0;
    m.sock = sock;
    m.have = have;
    rc = socket_stream_wait(sock, tcp_more_ready, &m, deadline);
    if (rc < 0) {
        return rc;
    }
    return sock->tcb && sock->tcb->recv_tail - sock->tcb->recv_head > have;
}

/** With this side shut for sending, both directions have ended, which Linux's
 * tcp_fin tells as POLL_HUP before the input that its caller tells of
 * (net/ipv4/tcp_input.c:4804-4808 in 6.18). */
void socket_tcp_fin(struct socket *sock)
{
    int both = sock && (sock->shutdown & SOCK_SEND_SHUTDOWN);

    stream_wake(sock, both ? WQ_HANGUP | WQ_DATA : WQ_DATA);
}

/**
 * The poll answer of the datagram, raw, packet or netlink socket `sock` for
 * the `events` asked, as `socket_poll` describes it.
 */
static short socket_dgram_poll(struct socket *sock, short events)
{
    short revents = 0;

    if (dgram_waits(sock)) {
        revents |= (short)(events & POLLIN);
    }
    if (sock->shutdown & SOCK_RCV_SHUTDOWN) {
        revents |= (short)(events & (POLLIN | POLLRDHUP));
    }
    if (sock->shutdown == (SOCK_RCV_SHUTDOWN | SOCK_SEND_SHUTDOWN)) {
        revents |= POLLHUP;
    }
    revents |= (short)(events & POLLOUT);
    if (sock->so_error != 0 || sock->errq.count != 0) {
        revents |= POLLERR;
    }
    return revents;
}

/** Whether the stream `sock` with a block has a byte that a read takes: an
 * urgent byte alone at the head is none, which a read passes over and then
 * waits, unless SO_OOBINLINE has it read with the others. */
static int stream_has_input(const struct socket *sock)
{
    const struct tcb *tcb = sock->tcb;
    uint32_t queued = tcb->recv_tail - tcb->recv_head;

    return queued > 1u || (queued == 1u && ((sock->sockflags & SOCK_F_OOBINLINE) ||
                                            tcp_mark_from(tcb, tcb->recv_head) != 0));
}

/**
 * What the stream `sock` answers a poll now, for its `ready`: every event it
 * is ready for among POLLIN, POLLPRI, POLLRDHUP, POLLOUT, POLLHUP and POLLERR,
 * and SOCK_READY_EMPTY. The caller is one `ready_store` allows.
 *
 * A listener is ready for input when a connection waits to be accepted. A
 * stream with no block, never connected or disconnected by a shutdown in
 * SYN_SENT, is Linux's TCP_CLOSE: POLLHUP and POLLOUT, POLLIN and
 * POLLRDHUP once shut for receiving, and POLLERR while an error waits, as
 * tcp_poll judges TCP_CLOSE. A connected stream answers as Linux's tcp_poll
 * does (net/ipv4/tcp.c:559-596 in 6.12.115), with the halves shut counted
 * as its sk_shutdown counts them: the receiving half by SHUT_RD or the
 * peer's FIN, both by a closed or reset connection. A receiving half shut adds
 * POLLIN and POLLRDHUP, since a receive answers at once, and both halves
 * shut, or a closed connection, add POLLHUP. Bytes a read takes add POLLIN
 * (`stream_has_input`). An urgent byte that has come and MSG_OOB has not taken
 * adds POLLPRI until a read has passed its mark. A sending half shut adds
 * POLLOUT past the handshake, since a send fails at once, and nothing in
 * SYN_RCVD, whose send waits; otherwise POLLOUT comes only in a sending state
 * with send-ring room free, so a poll-then-send loop blocks instead of spinning
 * on a full ring. A recorded error adds POLLERR and POLLOUT, so a non-blocking
 * connect polled for POLLOUT wakes and reads SO_ERROR.
 *
 * SOCK_READY_EMPTY is set where no byte is queued and `socket_tcp_empty`
 * answers SOCK_EAGAIN: the receiving half open and no error.
 */
static uint32_t stream_ready(const struct socket *sock)
{
    const struct tcb *tcb = sock->tcb;
    int shut = sock->shutdown;
    uint32_t ready = 0;

    if (sock->listening) {
        return sock->accept_head != sock->accept_tail ? POLLIN : 0;
    }
    if (!tcb) {
        ready = POLLHUP | POLLOUT;
        if (shut & SOCK_RCV_SHUTDOWN) {
            ready |= POLLIN | POLLRDHUP;
        }
        if (sock->so_error != 0) {
            ready |= POLLERR;
        }
        return ready;
    }
    if (tcb->fin_received) {
        shut |= SOCK_RCV_SHUTDOWN;
    }
    if (tcb->state == TCP_CLOSED) {
        shut = SOCK_RCV_SHUTDOWN | SOCK_SEND_SHUTDOWN;
    }
    if (shut == (SOCK_RCV_SHUTDOWN | SOCK_SEND_SHUTDOWN)) {
        ready |= POLLHUP;
    }
    if (shut & SOCK_RCV_SHUTDOWN) {
        ready |= POLLIN | POLLRDHUP;
    }
    if (stream_has_input(sock)) {
        ready |= POLLIN;
    }
    if (tcb->urg_state == TCP_URG_HERE) {
        ready |= POLLPRI;
    }
    if (tcb->recv_tail == tcb->recv_head && !(shut & SOCK_RCV_SHUTDOWN) && tcb->so_error == 0 &&
        tcb->state != TCP_LISTEN) {
        ready |= SOCK_READY_EMPTY;
    }
    if (shut & SOCK_SEND_SHUTDOWN) {
        if (tcb->state != TCP_SYN_SENT && tcb->state != TCP_SYN_RCVD) {
            ready |= POLLOUT;
        }
    } else if ((tcb->state == TCP_ESTABLISHED || tcb->state == TCP_CLOSE_WAIT) && send_roomy(tcb)) {
        ready |= POLLOUT;
    }
    if (tcb->so_error != 0) {
        ready |= POLLERR | POLLOUT;
    }
    return ready;
}

/**
 * The state is read and the answer stored in one hold of `accept_lock`, so
 * that a connection whose handshake ends cannot publish its listener's newer
 * answer between the two, which the store would then replace with the older.
 * One store of an aligned word needs no lock against its readers.
 *
 * No wake is lost. The wake that follows takes the queue's lock, a locked
 * instruction, after this store, and a poller loads the word after it has
 * put its record on the queue and made a full barrier (`wq_poll_add`,
 * `wq_entry_add`). So either the poller reads the new word, or the wake
 * finds its record, as sock_poll_wait's barrier pairs with
 * skwq_has_sleeper's in Linux (include/net/sock.h).
 */
void socket_publish(struct socket *sock)
{
    uint32_t flags;

    if (!sock || sock->type != SOCK_STREAM) {
        return;
    }
    socket_assert_mine(sock);
    flags = spin_lock_irqsave(&sock->accept_lock);
    ready_store(sock);
    spin_unlock_irqrestore(&sock->accept_lock, flags);
}

/**
 * A stream answers from the word its last change stored (`socket_publish`).
 * The query descriptor, a raw socket with no protocol, has only ioctls: it
 * answers POLLERR at once, so a poller does not wait on it forever. A raw,
 * packet or netlink socket polls like a datagram socket, on its own queue,
 * which is what a DHCP client and `ping` poll before they read, and a
 * datagram socket can always send. A datagram socket shut for receiving
 * adds POLLIN and POLLRDHUP, and shut both ways POLLHUP, as Linux's
 * datagram_poll (net/core/datagram.c:913-916 in 6.12.115).
 */
short socket_poll(struct socket *sock, short events, struct wait_queue **wq)
{
    if (!sock) {
        return POLLNVAL;
    }
    if (wq) {
        *wq = &sock->waiters;
    }

    if (sock->type == SOCK_STREAM) {
        return (short)(sock->ready & (uint32_t)((uint16_t)events | POLLERR | POLLHUP));
    }
    if (sock->type == SOCK_RAW && sock->protocol == 0) {
        return (short)POLLERR;
    }
    return socket_dgram_poll(sock, events);
}

/** Match a canonical destination against a socket's bound address. */
int socket_address_matches(const struct socket *sock, net_addr_t dst)
{
    if (sock->ns != ip_ns)
        return 0;
    if (dst.family == AF_INET6 && sock->family != AF_INET6)
        return 0;
    if (dst.family == AF_INET && sock->family == AF_INET6 && sock->v6only)
        return 0;
    if (net_addr_equal(sock->local_ip, dst))
        return 1;
    if (!net_addr_any(sock->local_ip))
        return 0;
    return sock->local_ip.family == dst.family ||
           (sock->family == AF_INET6 && !sock->v6only && sock->local_ip.family == AF_INET6);
}

/** Test overlap in the address sets of two bindings, including dual stack. */
int socket_bind_conflict(const struct socket *a, const struct socket *b)
{
    if (a->ns != b->ns)
        return 0;
    if (a->local_ip.family == b->local_ip.family)
        return net_addr_any(a->local_ip) || net_addr_any(b->local_ip) ||
               net_addr_equal(a->local_ip, b->local_ip);
    return (a->family == AF_INET6 && !a->v6only && a->local_ip.family == AF_INET6 &&
            net_addr_any(a->local_ip)) ||
           (b->family == AF_INET6 && !b->v6only && b->local_ip.family == AF_INET6 &&
            net_addr_any(b->local_ip));
}

/** Whether `a` and `b` may share a port by SO_REUSEPORT: both set it and
 * one user owns both, as Linux's inet_bind_conflict lets them, so that no
 * other user can take a share of a server's connections or datagrams. */
int socket_reuseport_shares(const struct socket *a, const struct socket *b)
{
    return (a->sockflags & SOCK_F_REUSEPORT) && (b->sockflags & SOCK_F_REUSEPORT) &&
           a->uid == b->uid;
}

/** Check every live bound stream, including one not yet listening. */
int socket_stream_conflict(const struct socket *sock, uint16_t port)
{
    const struct socket *s;
    uint32_t flags = spin_lock_irqsave(&sockets_lock);

    for (s = sockets; s; s = s->next) {
        if (s != sock && s->type == SOCK_STREAM && s->family != sock->family &&
            s->local_port == port && socket_bind_conflict(sock, s) &&
            !socket_reuseport_shares(sock, s))
            break;
    }
    spin_unlock_irqrestore(&sockets_lock, flags);
    return s != NULL;
}
