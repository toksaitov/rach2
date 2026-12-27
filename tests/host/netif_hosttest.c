/**
 * Exercise the socket address and option handlers with two interfaces, a
 * stream's keepalive options, the creation flags of socket and accept4, an
 * accept the heap has no room to give a descriptor, a recvfrom given an address
 * and no length pointer, the descriptor accept reserves while it copies the
 * peer's address, and the socket a stream read has while it brings in a
 * destination.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: rach2/sys/network/socket/address.c
 * host-deps: tests/host/compat/kheap_host.c rach2/sys/network/ip6/addr6.c
 * host-deps: rach2/sys/network/socket/dgq.c
 * host-deps: tests/host/compat/fd_flat.c
 * host-deps: rach2/sys/network/socket/sockfilter.c rach2/sys/tick.c
 * host-deps: tests/host/compat/ip_tx_none.c
 * host-deps: tests/host/compat/fown_none.c
 * host-cflags: -Wno-int-to-pointer-cast
 *
 * User pointers are offsets in an arena, preserving the 32-bit syscall ABI
 * on a 64-bit host. Unused syscall entry points are private to this test so
 * the compiler discards handlers whose dependencies are not modelled here.
 */
#include "syscall.h"
#include "network/socket/socket.h"
static long sys_socketcall(isr_params_t *params);
static long sys_accept4(isr_params_t *params);
static long sys_bind(isr_params_t *params);
static long sys_connect(isr_params_t *params);
static long sys_getpeername(isr_params_t *params);
static long sys_getsockname(isr_params_t *params);
static long sys_getsockopt(isr_params_t *params);
static long sys_listen(isr_params_t *params);
static long sys_recvfrom(isr_params_t *params);
static long sys_recvmmsg(isr_params_t *params);
static long sys_recvmsg(isr_params_t *params);
static long sys_sendmmsg(isr_params_t *params);
static long sys_sendmsg(isr_params_t *params);
static long sys_sendto(isr_params_t *params);
static long sys_setsockopt(isr_params_t *params);
static long sys_shutdown(isr_params_t *params);
static long sys_socket(isr_params_t *params);
static long sys_socketpair(isr_params_t *params);
struct kernel_msghdr;
struct kernel_cmsghdr;
struct kernel_iovec;
static int32_t stream_readv(struct fd_entry *entry, const struct kernel_iovec *iov, uint32_t iovlen,
                            int flags);
static int32_t socket_writev(struct fd_entry *entry, const struct kernel_iovec *iov, int count);
static int32_t stream_writev(struct fd_entry *entry, const struct kernel_iovec *iov, uint32_t count,
                             int flags);
static int socketcall_nargs(int call);
static int32_t socket_call(int call, unsigned long *args);
static long sys_recvmmsg_time64(isr_params_t *params);
static uint32_t msghdr_size(void);
static int msghdr_get(struct kernel_msghdr *h, uintptr_t u);
static int msghdr_put(uintptr_t u, const struct kernel_msghdr *h);
static uint32_t cmsg_hdr(void);
static uint32_t cmsg_align(uint32_t n);
static int cmsg_get(struct kernel_cmsghdr *h, uintptr_t at);
static int cmsg_put(uintptr_t at, const struct kernel_cmsghdr *h);
static int32_t sock_timeo_get(int name, uintptr_t val, uint32_t len, int64_t tv[2]);
static uint32_t sock_timeo_put(int name, const int64_t tv[2], uint8_t out[16]);
#include "syscall_net.c"
#include "network/socket/packet.c"
#include "ns_first.h"

/* Linux's if_arp.h: the hardware type of an Ethernet card. */
#define ARPHRD_ETHER 1

extern int printf(const char *format, ...);
extern int dprintf(int fd, const char *format, ...);
extern int memcmp(const void *a, const void *b, __SIZE_TYPE__ n);

static struct cred own_cred;
static process_t proc = {.cred = &own_cred};
static fd_table_t files; /* the process's table, whose entries are `table` */
struct percpu cpu_table[NR_CPUS] = {{.current = &proc}};
uint32_t net_ip_addr = 0x0a00020fu;
uint8_t net_mac[6] = {0x52, 0x54, 0, 0x12, 0x34, 0x56};
/* The keepalive defaults getsockopt reads, which tcp.c defines. */
int tcp_keepalive_time = TCP_KEEPIDLE_DEFAULT;
int tcp_keepalive_intvl = TCP_KEEPINTVL_DEFAULT;
int tcp_keepalive_probes = TCP_KEEPCNT_DEFAULT;
static struct netdev cards[2]; /* eth0 and eth1, indices 1 and 2 */
static struct socket sock;     /* the socket of descriptor 3 */
static struct tcb control;
static fd_entry_t entry; /* descriptor 3 */
static struct open_file description;
static uint8_t user[128]; /* user memory; a pointer is an offset */
static int failures;
static int waits;          /* waits that would have blocked */
static int alloc_to = -1;  /* what fd_alloc returns; -1 forbids it */
static int takes;          /* receives that took data */
static struct socket made; /* the socket socket_alloc gives */
static fd_entry_t table[8];
static struct open_file made_description;
static void (*copy_sleep)(void); /* run once by the next copy in */
static int sibling_found = -1;   /* what close_four found, or -1 */
static int thread = 1;           /* the thread the model runs as */
static int owner;                /* the thread that has the stream, or 0 */

/* A stream's queued bytes, for the row of two readers: `ends` of `count`
 * receive buffers, as offsets into `bytes`, of which `head` are read. While
 * `on` is clear the stream stubs answer as for the rows before it. */
static struct {
    int on;
    const char *bytes;
    uint32_t ends[4], count, head, tail;
    uintptr_t fault_at;  /* the destination whose first copy sleeps */
    uintptr_t other_buf; /* the competing reader's destination */
    int other_waited;    /* the competing reader found the socket had */
    int32_t other_took;  /* what the competing reader read, if it ran */
} stream;

#define CHECK(condition, detail)                          \
    do {                                                  \
        if (!(condition)) {                               \
            dprintf(2, "netif-test: fail: %s\n", detail); \
            failures++;                                   \
        }                                                 \
    } while (0)

/** Copy a range of `user`, failing with EFAULT for a null pointer or one past
 * the arena. A row may arm `copy_sleep`, the call another thread makes while
 * the copy sleeps in a page fault, which runs once before the copy. */
int copy_from_user(void *dst, const void __user *src, size_t n)
{
    unsigned long at = (unsigned long)src;
    void (*during)(void) = copy_sleep;

    copy_sleep = NULL;
    if (during) {
        during();
    }
    if (!at || at > sizeof(user) || n > sizeof(user) - at) {
        return -EFAULT;
    }
    k_memcpy(dst, user + at, n);
    return 0;
}

/** Copy into a range of `user`, failing as copy_from_user does. */
int copy_to_user(void __user *dst, const void *src, size_t n)
{
    unsigned long at = (unsigned long)dst;

    if (!at || at > sizeof(user) || n > sizeof(user) - at) {
        return -EFAULT;
    }
    k_memcpy(user + at, src, n);
    return 0;
}

/** Return descriptor 3, which each row works on, or a slot of `table` that
 * the creating rows fill; a slot that is free or only reserved gives NULL. */
fd_entry_t *fd_get(fd_table_t *fds, int fd)
{
    if (fd == 3) {
        return &entry;
    }
    return fds == &files && fd >= 0 && fd < 8 && table[fd].type != FD_TYPE_NONE ? &table[fd] : NULL;
}

/** Return `alloc_to`: descriptor 4 for the rows that make a socket, or the
 * error of the row that is denied one. An `alloc_to` of -1 marks the rows
 * that must not allocate, the invalid accepts, and fails the row. */
int fd_alloc(fd_table_t *fds)
{
    (void)fds;
    CHECK(alloc_to != -1, "invalid accept must not allocate a descriptor");
    return alloc_to;
}

/** Return `made`, cleared and of type `type`: the one socket record the
 * creating rows make. */
struct socket *socket_alloc(int type)
{
    k_memset(&made, 0, sizeof(made));
    made.type = type;
    return &made;
}

/** Fail the row and return -ENOBUFS: no row makes a raw socket. */
int raw_register(struct socket *s, uint8_t proto, int echo)
{
    (void)s;
    (void)proto;
    (void)echo;
    CHECK(0, "no row registers a raw socket");
    return -ENOBUFS;
}

/** The group of a new socket: none here. */
struct cgroup *cgroup_member_get(const struct process *thread)
{
    (void)thread;
    return NULL;
}

/** Leave a new socket without a group. */
void socket_set_group(struct socket *s, struct cgroup *group)
{
    s->group = group;
}

/** No row makes an ICMP datagram socket. */
int raw_echo_id(struct socket *s)
{
    (void)s;
    return -1;
}

/** No row makes an ICMP datagram socket, which alone has an echo port. */
int raw_echo_port(struct socket *s)
{
    (void)s;
    return -1;
}

/** No row attaches an eBPF filter. */
int devbpf_sock_filter(int fd, struct sock_fprog_k **out)
{
    (void)fd;
    (void)out;
    return -EBADF;
}

/** No row binds an ICMP datagram socket. */
int raw_echo_bind(struct socket *s, uint16_t id)
{
    (void)s;
    (void)id;
    CHECK(0, "no row binds an echo identifier");
    return -EINVAL;
}

/** No row connects an ICMP datagram socket. */
void raw_echo_hold(struct socket *s)
{
    (void)s;
    CHECK(0, "no row connects an ICMP datagram socket");
}

/** No row makes an ICMP datagram socket, so no message is stamped. */
int raw_echo_stamp(struct socket *s, uint8_t *msg, int len, uint8_t request)
{
    (void)s;
    (void)msg;
    (void)len;
    (void)request;
    return 0;
}

/** No row makes an IPv6 raw socket, which alone has an ICMPv6 filter. */
int raw_set_filter6(struct socket *s, const uint8_t *filter, uint32_t len)
{
    (void)s;
    (void)filter;
    (void)len;
    CHECK(0, "no row sets an ICMPv6 filter");
    return -1;
}

/** No row makes an IPv6 raw socket, which alone has an ICMPv6 filter. */
int raw_get_filter6(struct socket *s, uint8_t *filter)
{
    (void)s;
    (void)filter;
    CHECK(0, "no row reads an ICMPv6 filter");
    return -1;
}

/** No row joins an IPv6 group, which alone asks for the group's route. */
struct netdev *ip6_route_find(const uint8_t *dst, int ifindex, uint8_t *via)
{
    (void)dst;
    (void)ifindex;
    (void)via;
    CHECK(0, "no row routes an IPv6 group");
    return NULL;
}

/** No row joins an IPv6 group. */
int netdev_join6(struct netdev *nd, const uint8_t *group)
{
    (void)nd;
    (void)group;
    CHECK(0, "no row joins an IPv6 group");
    return -EINVAL;
}

/** No row leaves an IPv6 group. */
void netdev_leave6(struct netdev *nd, const uint8_t *group)
{
    (void)nd;
    (void)group;
    CHECK(0, "no row leaves an IPv6 group");
}

/** Fail the row: only accept's error path frees a descriptor here, and no
 * row reaches it. */
int fd_free(fd_table_t *table, int fd)
{
    (void)table;
    (void)fd;
    CHECK(0, "invalid accept must not free a descriptor");
    return 0;
}

/** Fail the row: only accept's error path releases a descriptor here. */
void fd_release_backing(fd_entry_t *e)
{
    (void)e;
    CHECK(0, "invalid accept must not release a descriptor");
}

/** Report whether the user range a receive checks lies inside `user`. */
int user_buffer_ok(uintptr_t addr, size_t len, int write)
{
    (void)write;
    return addr && addr <= sizeof(user) && len <= sizeof(user) - addr;
}

/** Report that a socket is not the query descriptor, the raw socket a DHCP
 * client opens for the interface ioctls; no row makes one. */
int sock_is_query(const struct socket *s)
{
    (void)s;
    return 0;
}

/** Receive one byte from the first interface's address, port 7, and count
 * the receive unless it is a peek. */
int32_t readv_dgram(fd_entry_t *e, const struct kernel_iovec *iov, int iovcnt, net_addr_t *src_ip,
                    uint16_t *src_port, int flags, int32_t *whole)
{
    (void)e;
    (void)iov;
    (void)iovcnt;
    *src_ip = net_addr4(net_ip_addr);
    *src_port = 7;
    *whole = 1;
    takes += flags & MSG_PEEK ? 0 : 1;
    return 1;
}

/** Publish a socket's answer to a poll: a no-op, since no row polls one. */
void socket_publish(struct socket *s)
{
    (void)s;
}

/** Have the socket for `thread`; a socket another thread has would be waited
 * for, which no row may do, since the model has one thread at a time. */
void socket_lock(struct socket *s)
{
    (void)s;
    CHECK(owner == 0, "a call for a socket another call has would wait");
    owner = thread;
}

/** Let go of the socket, which `thread` must have. */
void socket_unlock(struct socket *s)
{
    (void)s;
    CHECK(owner == thread, "a call lets go of a socket it does not have");
    owner = 0;
}

/** Fail the row: none reads a stream with MSG_OOB. */
int socket_tcp_oob(struct socket *s, int peek, uint8_t *byte)
{
    (void)s;
    (void)peek;
    (void)byte;
    CHECK(0, "no row reads an urgent byte");
    return -EINVAL;
}

/** No stream here has an urgent byte, at which a signal is looked for. */
int signal_pending(void)
{
    return 0;
}

/** Nothing: no row gives a socket an owner. */
void socket_set_owner(struct socket *s, struct fown *owner)
{
    (void)s;
    (void)owner;
}

/** Answer that a stream has nothing queued. */
int socket_tcp_empty(struct socket *s)
{
    (void)s;
    return SOCK_EAGAIN;
}

/** Fail the row: every read of a stream here is nonblocking. */
int socket_tcp_wait(struct socket *s, uint64_t deadline)
{
    (void)s;
    (void)deadline;
    CHECK(0, "no row waits for stream data");
    return -EINTR;
}

/**
 * Copy `len` bytes from `off` past the stream's next unread one to the user
 * offset `buf`. At `stream.fault_at` the copy sleeps for the destination's
 * page, during which the row's competing reader, thread 2, reads four bytes of
 * the stream when no call has the socket, or else is counted as waiting for it.
 */
int socket_tcp_copy(const struct socket *s, uint32_t off, uint8_t __user *buf, uint32_t len)
{
    struct kernel_iovec other;

    (void)s;
    if (stream.fault_at && (uintptr_t)buf == stream.fault_at) {
        stream.fault_at = 0;
        other.iov_base = stream.other_buf;
        other.iov_len = 4;
        if (owner != 0) {
            stream.other_waited = 1;
        } else {
            thread = 2;
            stream.other_took = stream_readv(&entry, &other, 1, MSG_DONTWAIT);
            thread = 1;
        }
    }
    k_memcpy(user + (uintptr_t)buf, stream.bytes + stream.head + off, len);
    return 0;
}

/** Nothing: no row's stream has a receive buffer. */
void tcp_rcv_extend(struct tcb *tcb)
{
    (void)tcb;
}

/** Announce a receive window: nothing, since the stream has no peer. */
void tcp_window_update(struct socket *s)
{
    (void)s;
}

/** Take the stream's next `n` bytes. */
void socket_tcp_take(struct socket *s, uint32_t n)
{
    (void)s;
    stream.head += n;
}

/** Report the bytes of the receive buffer `off` bytes past the stream's
 * next unread one, to that buffer's end, or 0 past the queue. */
uint32_t socket_tcp_buffer(struct socket *s, uint32_t off)
{
    uint32_t at = stream.head + off, i;

    (void)s;
    if (!stream.on || at >= stream.tail) {
        return 0;
    }
    i = 0;
    while (i < stream.count && stream.ends[i] <= at) {
        i++;
    }
    return i < stream.count ? stream.ends[i] - at : stream.tail - at;
}

/** Report the input ended, so that a receive returns what it took. */
int socket_tcp_wait_more(struct socket *s, uint32_t have, uint64_t deadline)
{
    (void)deadline;
    (void)s;
    (void)have;
    return 0;
}

/** Ignore TCP_QUICKACK: no row sets it. */
void tcp_quickack_set(struct socket *sock, int val)
{
    (void)sock;
    (void)val;
}

/** Keep SO_KEEPALIVE's value, which getsockopt reads. */
void tcp_keepalive_set(struct socket *sock, int on)
{
    sock->keepalive = on != 0;
}

/** Nothing: no row's stream has a connection for a new value to reach. */
void tcp_keepalive_changed(struct socket *sock)
{
    (void)sock;
}

/** Send what a stream holds: no row sends on a stream. */
void tcp_push(struct socket *sock, int force)
{
    (void)sock;
    (void)force;
}

/** A stream's struct tcp_info: zeros, since no row reads one. */
void tcp_info_get(const struct socket *sock, uint8_t out[TCP_INFO_SIZE])
{
    (void)sock;
    k_memset(out, 0, TCP_INFO_SIZE);
}

/** The deadline of a socket's wait: none, since no row sets a time limit. */
uint64_t socket_deadline(const struct socket *sock, int send)
{
    (void)sock;
    (void)send;
    return 0;
}

/** A stream's wait, which no row makes: `wq_wait_event`. */
int socket_stream_wait(struct socket *s, int (*cond)(void *), void *arg, uint64_t deadline)
{
    (void)deadline;
    return wq_wait_event(&s->waiters, cond, arg);
}

/** Nothing: no row reads a socket's inode number. */
void socket_number(struct socket *s)
{
    (void)s;
}

/** Fail the row: no row makes a listener by the call. */
void socket_listen(struct socket *s, int backlog)
{
    (void)s;
    (void)backlog;
    CHECK(0, "no row listens");
}

/** The listener's oldest connection, or NULL, as socket.c takes it. */
struct socket *socket_tcp_dequeue(struct socket *s)
{
    struct socket *conn = NULL;

    if (s->listening && s->accept_first) {
        conn = s->accept_first;
        s->accept_first = conn->accept_next;
        s->accept_count--;
    }
    return conn;
}

/** Queue `conn` last on the listener `s`, as `socket_tcp_accept` does. */
static void queue_conn(struct socket *s, struct socket *conn)
{
    conn->accept_next = NULL;
    if (s->accept_first) {
        s->accept_last->accept_next = conn;
    } else {
        s->accept_first = conn;
    }
    s->accept_last = conn;
    s->accept_count++;
}

/** A socket's wait with no time limit: `wq_wait_event`, as socket.c's. */
int socket_wait(struct socket *sock, int (*cond)(void *), void *arg, uint64_t deadline)
{
    (void)deadline;
    return wq_wait_event(&sock->waiters, cond, arg);
}

/** Report TCP_QUICKACK as a fresh socket's 1: no row reads it. */
int tcp_quickack_get(const struct socket *sock)
{
    (void)sock;
    return 1;
}

/** A stream's queues: empty, since no row asks for them. */
int tcp_queue_bytes(struct socket *sock, int which, uint32_t *out)
{
    (void)sock;
    (void)which;
    *out = 0;
    return 0;
}

/** Report whether a user range lies inside `user`, as `user_buffer_ok`. */
int user_range_ok(uintptr_t addr, size_t len)
{
    return user_buffer_ok(addr, len, 1);
}

/** Report whether the user range a stream receive checks first lies inside
 * `user`, as `user_buffer_ok`. */
int user_span_ok(uintptr_t addr, size_t len)
{
    return user_buffer_ok(addr, len, 1);
}

/** Fail the row: no row releases a socket. */
void socket_unref(struct socket *s)
{
    (void)s;
    CHECK(0, "invalid accept must not release a socket");
}

/** Return 0 at once when `ready` is true, as the kernel's wait does;
 * otherwise count the wait and return -EINTR, so a row that would block, such
 * as an accept with a check missing, fails without hanging. */
int wq_wait_event(wait_queue_t *q, int (*ready)(void *), void *arg)
{
    (void)q;
    if (ready(arg)) {
        return 0;
    }
    waits++;
    return -EINTR;
}

static wait_queue_t *woken;  /* the queue wq_wake last named */
static uint32_t woken_kinds; /* the WQ_ kinds of every wake, or-ed together */

/** Record the queue a receive wakes and the kinds of change it names; no
 * process waits in this model. */
void wq_wake(wait_queue_t *q, uint32_t kinds)
{
    woken = q;
    woken_kinds |= kinds;
}

/** Record a wake of `q` for every kind of change. */
void wq_wake_all(wait_queue_t *q)
{
    wq_wake(q, WQ_ALL);
}

/** The wall clock `sock_dgq_put` stamps a datagram with: the epoch, since
 * no test here reads a timestamp. */
void rtc_realtime(int64_t *seconds, int64_t *nanoseconds)
{
    *seconds = 0;
    *nanoseconds = 0;
}

/** Rebind a TCP socket's connection to a card: no TCP runs in this model. */
void tcp_bind_device(struct socket *sock, int ifindex)
{
    (void)sock;
    (void)ifindex;
}

/** Take the network lock: a no-op, since no interrupt runs in this model. */
uint32_t net_lock(void)
{
    return 0;
}

/** No interrupt and no other processor runs: 0. */
uint32_t net_enter(void)
{
    return 0;
}

/** Release the network lock: a no-op. */
void net_unlock(uint32_t flags)
{
    (void)flags;
}

/** Return the first interface's address as the source for any destination. */
uint32_t ip_source(uint32_t dst)
{
    (void)dst;
    return net_ip_addr;
}

/** Report the model's two interfaces. */
int netdev_count(void)
{
    return 2;
}

/** Every interface is in the caller's network namespace. */
int netdev_seen_count(void)
{
    return netdev_count();
}

/** The caller is in the first network namespace. */
int net_ns_seen(void)
{
    return 1;
}

/** The caller's network namespace is the first, NULL. */
const struct netns *net_ns_here(void)
{
    return NULL;
}

/** Return interface `n`, counted from 0, or NULL for any `n` past the two. */
struct netdev *netdev_at(int n)
{
    return n >= 0 && n < 2 ? &cards[n] : NULL;
}

/** Return the first interface, where a packet socket bound to none sends. */
struct netdev *netdev_first(void)
{
    return &cards[0];
}

/** Return the interface whose address is `ip`, or NULL. */
struct netdev *netdev_holder(uint32_t ip)
{
    int i;

    for (i = 0; i < 2; i++) {
        if (ip != 0 && cards[i].ip == ip) {
            return &cards[i];
        }
    }
    return NULL;
}

/** No row names the loopback interface. */
struct netdev *netdev_loopback(void)
{
    return NULL;
}

/** Return the interface whose name is the whole of `name`, or NULL. */
struct netdev *netdev_by_name(const char *name)
{
    int i;

    for (i = 0; i < 2; i++) {
        if (k_strlen(name) == 4 && memcmp(name, cards[i].name, 5) == 0) {
            return &cards[i];
        }
    }
    return NULL;
}

/** The interface named `name` of the first namespace, where every socket
 * here is. */
struct netdev *netdev_by_name_in(const struct netns *ns, const char *name)
{
    (void)ns;
    return netdev_by_name(name);
}

/** The interface of index `index`, eth0 being 1 and eth1 2, or NULL. */
struct netdev *netdev_seen_by_index(int index)
{
    return index > 0 ? netdev_at(index - 1) : NULL;
}

/** Fail the row and return NETDEV_TX_OK: no row sends a frame. */
int ethernet_tx(struct netdev *nd, const uint8_t *dst, uint16_t type, const uint8_t *data,
                uint16_t len)
{
    (void)nd;
    (void)dst;
    (void)type;
    (void)data;
    (void)len;
    CHECK(0, "address query must not transmit");
    return NETDEV_TX_OK;
}

/** Fail the row and return NETDEV_TX_OK: no row sends a frame. */
int ethernet_tx_frame(struct netdev *nd, const uint8_t *frame, uint16_t len)
{
    (void)nd;
    (void)frame;
    (void)len;
    CHECK(0, "address query must not transmit a frame");
    return NETDEV_TX_OK;
}

/** Discard a kernel log record; packet.c logs a full queue, and no row fills
 * one. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
}

/** Set and read SO_BINDTODEVICE: an interface's name binds its index, an
 * unknown name fails with ENODEV and keeps the binding, and an empty name
 * clears it. */
static void device_option(void)
{
    k_memcpy(user + 16, "eth1", 5);
    CHECK(do_setsockopt(&entry, SOL_SOCKET, SO_BINDTODEVICE, 16, 5) == 0, "set eth1");
    CHECK(sock.bound_device == 2, "device index is two");
    SC_WLE32(user + 8, 16);
    CHECK(do_getsockopt(&entry, SOL_SOCKET, SO_BINDTODEVICE, 32, 8) == 0, "read eth1");
    CHECK(SC_LE32(user + 8) == 5 && memcmp(user + 32, "eth1", 5) == 0, "device name is eth1");
    k_memcpy(user + 16, "eth9", 5);
    CHECK(do_setsockopt(&entry, SOL_SOCKET, SO_BINDTODEVICE, 16, 5) == -ENODEV,
          "unknown device refused");
    CHECK(sock.bound_device == 2, "failed device bind preserves index");
    user[16] = 0;
    CHECK(do_setsockopt(&entry, SOL_SOCKET, SO_BINDTODEVICE, 16, 1) == 0, "clear device");
    SC_WLE32(user + 8, 16);
    CHECK(do_getsockopt(&entry, SOL_SOCKET, SO_BINDTODEVICE, 32, 8) == 0, "read cleared device");
    CHECK(!sock.bound_device && SC_LE32(user + 8) == 0, "device is clear");
}

/**
 * Set and read a stream's keepalive options: SO_KEEPALIVE as set, the
 * keepalive values the /proc/sys defaults until set and as set after,
 * values out of Linux's range refused with EINVAL and the value kept, and
 * TCP_USER_TIMEOUT in milliseconds. A datagram socket has none of the TCP
 * options, as on Linux.
 */
static void keepalive_options(void)
{
    int type = sock.type;
    uint16_t family = sock.family;

    sock.family = AF_INET;
    sock.type = SOCK_STREAM;
    SC_WLE32(user + 8, 4);
    CHECK(do_getsockopt(&entry, IPPROTO_TCP, TCP_KEEPIDLE, 32, 8) == 0 &&
              SC_LE32(user + 32) == 7200,
          "keepidle reads the default");
    SC_WLE32(user + 16, 1);
    CHECK(do_setsockopt(&entry, SOL_SOCKET, SO_KEEPALIVE, 16, 4) == 0 && sock.keepalive == 1,
          "keepalive set");
    SC_WLE32(user + 8, 4);
    CHECK(do_getsockopt(&entry, SOL_SOCKET, SO_KEEPALIVE, 32, 8) == 0 && SC_LE32(user + 32) == 1,
          "keepalive reads back");
    SC_WLE32(user + 16, 2);
    CHECK(do_setsockopt(&entry, IPPROTO_TCP, TCP_KEEPIDLE, 16, 4) == 0, "keepidle set");
    SC_WLE32(user + 16, 1);
    CHECK(do_setsockopt(&entry, IPPROTO_TCP, TCP_KEEPINTVL, 16, 4) == 0, "keepintvl set");
    SC_WLE32(user + 16, 3);
    CHECK(do_setsockopt(&entry, IPPROTO_TCP, TCP_KEEPCNT, 16, 4) == 0, "keepcnt set");
    SC_WLE32(user + 8, 4);
    CHECK(do_getsockopt(&entry, IPPROTO_TCP, TCP_KEEPCNT, 32, 8) == 0 && SC_LE32(user + 32) == 3,
          "keepcnt reads back");
    SC_WLE32(user + 16, 128);
    CHECK(do_setsockopt(&entry, IPPROTO_TCP, TCP_KEEPCNT, 16, 4) == -EINVAL && sock.keepcnt == 3,
          "keepcnt past 127 refused");
    SC_WLE32(user + 16, 0);
    CHECK(do_setsockopt(&entry, IPPROTO_TCP, TCP_KEEPIDLE, 16, 4) == -EINVAL && sock.keepidle == 2,
          "keepidle of 0 refused");
    SC_WLE32(user + 16, 5000);
    CHECK(do_setsockopt(&entry, IPPROTO_TCP, TCP_USER_TIMEOUT, 16, 4) == 0 &&
              sock.user_timeout == 5000,
          "user timeout set");
    SC_WLE32(user + 8, 4);
    CHECK(do_getsockopt(&entry, IPPROTO_TCP, TCP_USER_TIMEOUT, 32, 8) == 0 &&
              SC_LE32(user + 32) == 5000,
          "user timeout reads back");
    sock.type = SOCK_DGRAM;
    SC_WLE32(user + 8, 4);
    CHECK(do_getsockopt(&entry, IPPROTO_TCP, TCP_KEEPIDLE, 32, 8) == -ENOPROTOOPT,
          "a datagram socket keeps no TCP option");
    sock.type = type;
    sock.family = family;
    sock.keepalive = sock.keepidle = sock.keepintvl = sock.keepcnt = 0;
    sock.user_timeout = 0;
}

/**
 * Set and read TCP_DEFER_ACCEPT on a stream as Linux keeps it, a count of
 * SYN-ACK retransmissions read back in seconds: 1 reads 1, 5 reads 7 (1 +
 * 2 + 4), 0 and a negative value read 0. Apache Thrift's server, JCEF's
 * among them, sets it before it listens and gives up when it is refused.
 */
static void defer_accept_option(void)
{
    int type = sock.type;
    uint16_t family = sock.family;

    sock.family = AF_INET;
    sock.type = SOCK_STREAM;
    SC_WLE32(user + 16, 1);
    CHECK(do_setsockopt(&entry, IPPROTO_TCP, TCP_DEFER_ACCEPT, 16, 4) == 0 &&
              sock.defer_accept == 1,
          "defer accept of 1 s set");
    SC_WLE32(user + 8, 4);
    CHECK(do_getsockopt(&entry, IPPROTO_TCP, TCP_DEFER_ACCEPT, 32, 8) == 0 &&
              SC_LE32(user + 32) == 1,
          "defer accept reads 1 s back");
    SC_WLE32(user + 16, 5);
    CHECK(do_setsockopt(&entry, IPPROTO_TCP, TCP_DEFER_ACCEPT, 16, 4) == 0 &&
              sock.defer_accept == 3,
          "defer accept of 5 s is three retransmissions");
    SC_WLE32(user + 8, 4);
    CHECK(do_getsockopt(&entry, IPPROTO_TCP, TCP_DEFER_ACCEPT, 32, 8) == 0 &&
              SC_LE32(user + 32) == 7,
          "defer accept of 5 s reads 7 s back");
    SC_WLE32(user + 16, (uint32_t)-1);
    CHECK(do_setsockopt(&entry, IPPROTO_TCP, TCP_DEFER_ACCEPT, 16, 4) == 0 &&
              sock.defer_accept == 0,
          "a negative defer accept is none");
    SC_WLE32(user + 8, 4);
    CHECK(do_getsockopt(&entry, IPPROTO_TCP, TCP_DEFER_ACCEPT, 32, 8) == 0 &&
              SC_LE32(user + 32) == 0,
          "no defer accept reads 0");
    sock.type = type;
    sock.family = family;
}

/**
 * Check getsockname on a packet socket bound to each interface and to none:
 * the index, family, protocol and hardware address, the length of 20 given
 * back whole when the buffer is smaller and the address cut to fit, and an
 * index of 0 once unbound.
 */
static void packet_names(void)
{
    int index;

    sock.family = AF_PACKET;
    sock.protocol = ETH_TYPE_ARP;
    for (index = 2; index >= 0; index--) {
        CHECK(packet_bind(&sock, index) == 0, "packet bind");
        k_memset(user + 32, 0xa5, 21);
        SC_WLE32(user + 8, 20);
        CHECK(do_getsockname(&entry, 32, 8) == 0, "packet getsockname");
        CHECK(SC_LE32(user + 36) == (uint32_t)index, "packet interface index");
        CHECK(SC_LE32(user + 8) == 20 && user[52] == 0xa5, "packet address length");
        CHECK(user[32] == AF_PACKET && SC_BE16(user + 34) == ETH_TYPE_ARP,
              "packet family and protocol");
        if (index) {
            CHECK(user[40] == ARPHRD_ETHER && user[43] == 6 &&
                      memcmp(user + 44, cards[index - 1].mac, 6) == 0,
                  "packet interface mac");
        } else {
            CHECK(user[40] == 0 && user[43] == 0 && user[44] == 0,
                  "all-interface binding has no mac");
        }
    }
    CHECK(packet_bind(&sock, 2) == 0, "packet rebind");
    k_memset(user + 32, 0xa5, 20);
    SC_WLE32(user + 8, 7);
    CHECK(do_getsockname(&entry, 32, 8) == 0 && SC_LE32(user + 8) == 20 && user[39] == 0xa5,
          "packet truncated address");
    packet_unbind(&sock);
    SC_WLE32(user + 8, 20);
    CHECK(do_getsockname(&entry, 32, 8) == 0 && SC_LE32(user + 36) == 0,
          "unbound packet index is zero");
}

/** Check that a frame queued for a bound packet socket wakes its queue for
 * data alone, so an edge-triggered epoll registration for output gets no
 * event from it. */
static void packet_wake(void)
{
    static uint8_t frame[ETH_HDR_SIZE + 28];

    sock.family = AF_PACKET;
    sock.protocol = ETH_TYPE_ARP;
    CHECK(packet_bind(&sock, 0) == 0, "packet bind for a frame");
    sock.rcvbuf = SOCK_RCVBUF_DEFAULT;
    woken = NULL;
    woken_kinds = 0;
    packet_rx(&cards[0], ETH_TYPE_ARP, frame, sizeof(frame));
    CHECK(sock.rq.count == 1 && sock.rq.head->len == sizeof(frame) - ETH_HDR_SIZE,
          "a frame for a bound packet socket is queued, its payload whole");
    CHECK(woken == &sock.waiters && woken_kinds == WQ_DATA,
          "a frame wakes its packet socket for data alone");
    packet_unbind(&sock);
}

/** A TCP endpoint reports its saved local address, including passive opens,
 * and a socket without a control block the address it bound. */
static void inet_names(void)
{
    sock.family = AF_INET;
    sock.type = SOCK_STREAM;
    sock.local_port = 7400;
    sock.tcb = &control;
    control.local_ip = net_addr4(cards[1].ip);
    SC_WLE32(user + 8, 16);
    CHECK(do_getsockname(&entry, 32, 8) == 0, "tcp getsockname");
    CHECK(SC_BE32(user + 36) == cards[1].ip, "tcp local address");
    CHECK(SC_BE16(user + 34) == 7400 && SC_LE32(user + 8) == 16, "tcp port and length");
    sock.tcb = NULL;
    SC_WLE32(user + 8, 16);
    CHECK(do_getsockname(&entry, 32, 8) == 0 && SC_BE32(user + 36) == 0,
          "an unbound socket without a control block reports any address");
    sock.local_ip = net_addr4(cards[1].ip);
    SC_WLE32(user + 8, 16);
    CHECK(do_getsockname(&entry, 32, 8) == 0 && SC_BE32(user + 36) == cards[1].ip,
          "and a bound one the address it bound");
    sock.local_ip = net_addr4(0);
}

/** A UDP socket whose IP_MULTICAST_IF names eth1 connects to the group
 * 239.1.2.3, which only a card named reaches in this model, as on a machine
 * with no default route, and getsockname then gives eth1's address, the
 * source its sends take (`net_addr_mcast4`). */
static void group_names(void)
{
    sock.family = AF_INET;
    sock.type = SOCK_DGRAM;
    sock.local_port = 7401;
    sock.tcb = NULL;
    k_memset(user + 16, 0, 12);
    SC_WLE32(user + 24, 2);
    CHECK(do_setsockopt(&entry, SOL_IP, IP_MULTICAST_IF, 16, 12) == 0 && sock.mc_index == 2,
          "IP_MULTICAST_IF names eth1");
    k_memset(user + 32, 0, 16);
    user[32] = AF_INET;
    SC_WBE16(user + 34, 5000);
    SC_WBE32(user + 36, 0xef010203u);
    CHECK(do_connect(&entry, 32, 16) == 0 && sock.connected, "a connect to a group takes its card");
    k_memset(user + 32, 0, 16);
    SC_WLE32(user + 8, 16);
    CHECK(do_getsockname(&entry, 32, 8) == 0 && SC_BE32(user + 36) == cards[1].ip,
          "and getsockname gives the card's address");
    sock.connected = 0;
    sock.remote_ip = net_addr4(0);
    sock.remote_port = 0;
    sock.mc_index = 0;
    sock.local_port = 0;
}

/** Check that accept fails a datagram, unlistening or raw socket, and an
 * unknown accept4 flag, at once, before it waits or allocates, with or without
 * O_NONBLOCK; and that an empty nonblocking listener gives EAGAIN. */
static void invalid_accept(void)
{
    int nonblock;

    for (nonblock = 0; nonblock <= 1; nonblock++) {
        description.status_flags = nonblock ? OFD_NONBLOCK : 0;
        sock.type = SOCK_DGRAM;
        CHECK(do_accept(&entry, 0, 0, 0) == -EOPNOTSUPP, "datagram accept returns eopnotsupp");
        sock.type = SOCK_STREAM;
        CHECK(do_accept(&entry, 0, 0, 0) == -EINVAL, "nonlistener accept returns einval");
        sock.type = SOCK_RAW;
        CHECK(do_accept(&entry, 0, 0, 0) == -EOPNOTSUPP, "raw accept remains unsupported");
    }
    CHECK(do_accept(&entry, 0, 0, 0x1) == -EINVAL,
          "accept4 refuses a flag other than SOCK_CLOEXEC and SOCK_NONBLOCK");
    CHECK(waits == 0, "invalid accept never waits");
    sock.type = SOCK_STREAM;
    sock.listening = 1;
    CHECK(do_accept(&entry, 0, 0, 0) == -EAGAIN, "empty nonblocking listener still returns eagain");
    CHECK(do_accept(&entry, 0, 0, SOCK_CLOEXEC | SOCK_NONBLOCK) == -EAGAIN,
          "accept4 takes SOCK_CLOEXEC and SOCK_NONBLOCK");
}

/** The creation flags in a socket's type: taken onto the new descriptor, and
 * any other bit above the type's low four refused before the family. */
static void socket_flags(void)
{
    proc.fds = &files;
    files.chunks[0] = table;
    table[4].ofd = &made_description;
    CHECK(socket_with_flags(AF_INET, SOCK_STREAM | 0x10, 0) == -EINVAL,
          "a type bit other than SOCK_CLOEXEC and SOCK_NONBLOCK is refused");
    CHECK(socket_with_flags(1, SOCK_STREAM | 0x100000, 0) == -EINVAL,
          "a bad type bit is refused before the family");
    CHECK(socket_with_flags(1, SOCK_STREAM | SOCK_CLOEXEC, 0) == -EAFNOSUPPORT,
          "the creation flags leave the family's check as it was");
    alloc_to = 4;
    CHECK(socket_with_flags(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0) == 4 &&
              made.type == SOCK_STREAM,
          "a stream socket is made with both creation flags");
    CHECK((table[4].flags & FD_FLAG_CLOEXEC) && (made_description.status_flags & OFD_NONBLOCK),
          "SOCK_CLOEXEC and SOCK_NONBLOCK reach the descriptor");
    made_description.status_flags = 0;
    CHECK(socket_with_flags(AF_INET, SOCK_DGRAM, 0) == 4 && made.type == SOCK_DGRAM,
          "a datagram socket is made without creation flags");
    CHECK(!(table[4].flags & FD_FLAG_CLOEXEC) && !(made_description.status_flags & OFD_NONBLOCK),
          "a socket made without the flags has neither");
    alloc_to = -1;
}

/** A queued connection accepted with both creation flags gets both, and one
 * accepted with none gets neither. */
static void accept_flags(void)
{
    static struct socket conn[2];
    int i;

    proc.fds = &files;
    files.chunks[0] = table;
    table[4].ofd = &made_description;
    sock.type = SOCK_STREAM;
    sock.listening = 1;
    alloc_to = 4;
    for (i = 0; i < 2; i++) {
        queue_conn(&sock, &conn[i]);
    }
    made_description.status_flags = 0;
    CHECK(do_accept(&entry, 0, 0, SOCK_CLOEXEC | SOCK_NONBLOCK) == 4 && table[4].sock == &conn[0],
          "accept4 with both flags takes the first queued connection");
    CHECK((table[4].flags & FD_FLAG_CLOEXEC) && (made_description.status_flags & OFD_NONBLOCK),
          "a connection accepted with both flags has both");
    made_description.status_flags = 0;
    CHECK(do_accept(&entry, 0, 0, 0) == 4 && table[4].sock == &conn[1],
          "accept takes the second queued connection");
    CHECK(!(table[4].flags & FD_FLAG_CLOEXEC) && !(made_description.status_flags & OFD_NONBLOCK),
          "a connection accepted with no flags has neither");
    alloc_to = -1;
}

/** An accept whose descriptor the heap has no room for returns ENOMEM, as
 * the allocator answered, and leaves the connection queued. */
static void accept_refused(void)
{
    static struct socket conn;

    sock.type = SOCK_STREAM;
    sock.listening = 1;
    queue_conn(&sock, &conn);
    alloc_to = -ENOMEM;
    CHECK(do_accept(&entry, 0, 0, 0) == -ENOMEM && sock.accept_first == &conn,
          "an accept the heap has no room for is ENOMEM and leaves the connection queued");
    alloc_to = -1;
    (void)socket_tcp_dequeue(&sock);
}

/** A recvfrom given an address and no length pointer is EFAULT, as on
 * Linux, and takes nothing, on a stream as on a datagram socket, where Linux
 * takes the message first; one given a length pointer takes the datagram and
 * reports its sender. */
static void recvfrom_no_length(void)
{
    int type;

    sock.family = AF_INET;
    for (type = SOCK_STREAM; type <= SOCK_DGRAM; type++) {
        sock.type = type;
        takes = 0;
        CHECK(do_recvfrom(&entry, 64, 8, 0, 32, 0) == -EFAULT && takes == 0,
              "a recvfrom with an address and no length is EFAULT before it takes anything");
    }
    takes = 0;
    SC_WLE32(user + 8, 16);
    CHECK(do_recvfrom(&entry, 64, 8, 0, 32, 8) == 1 && takes == 1 && SC_LE32(user + 8) == 16 &&
              SC_BE16(user + 34) == 7,
          "a recvfrom with a length pointer takes the datagram and reports its sender");
}

/**
 * A stream read has the socket while it brings in a destination, as Linux's
 * lock_sock: with buffers AAAA, BBBB and CCCC queued and BBBB's destination not
 * present, a second reader that runs while the first brings it in finds the
 * socket had, and the first returns all twelve bytes in order. Otherwise the
 * second would take BBBB and the first return AAAACCCC, bytes not adjacent in
 * the stream.
 */
static void two_readers(void)
{
    struct kernel_iovec iov;
    int32_t n;

    sock.type = SOCK_STREAM;
    stream.on = 1;
    stream.bytes = "AAAABBBBCCCC";
    stream.ends[0] = 4;
    stream.ends[1] = 8;
    stream.ends[2] = 12;
    stream.count = 3;
    stream.head = 0;
    stream.tail = 12;
    stream.fault_at = 16 + 4;
    stream.other_buf = 40;
    stream.other_took = 0;
    k_memset(user + 16, 0, 12);
    iov.iov_base = 16;
    iov.iov_len = 12;
    n = stream_readv(&entry, &iov, 1, MSG_DONTWAIT);
    CHECK(n == 12 && memcmp(user + 16, "AAAABBBBCCCC", 12) == 0 && stream.other_waited &&
              stream.other_took == 0,
          "a stream read that brings in a destination keeps a second reader out");
    CHECK(owner == 0, "a stream read lets the socket go");
    iov.iov_base = 40;
    iov.iov_len = 4;
    thread = 2;
    CHECK(stream_readv(&entry, &iov, 1, MSG_DONTWAIT) == -EAGAIN,
          "the second reader then finds the stream empty");
    thread = 1;
    stream.on = 0;
}

/** Another thread's close of descriptor 4 while a copy sleeps: whether it
 * found a descriptor there, which it closes. */
static void close_four(void)
{
    fd_entry_t *e = fd_get(&files, 4);

    sibling_found = e != NULL;
    if (e) {
        e->type = FD_TYPE_NONE;
    }
}

/** The descriptor accept makes is reserved while the peer's address is
 * copied out, which can sleep: another thread's close of its number then
 * finds nothing, and the connection is published after the copy. */
static void accept_reserved(void)
{
    static struct socket conn;

    proc.fds = &files;
    files.chunks[0] = table;
    k_memset(&table[4], 0, sizeof(table[4]));
    table[4].ofd = &made_description;
    sock.type = SOCK_STREAM;
    sock.listening = 1;
    alloc_to = 4;
    queue_conn(&sock, &conn);
    SC_WLE32(user + 8, 16);
    copy_sleep = close_four;
    CHECK(do_accept(&entry, 32, 8, 0) == 4,
          "an accept with an address takes the queued connection");
    CHECK(sibling_found == 0, "another thread's close of the number accept reserved finds nothing "
                              "while the copy of the peer's address sleeps");
    CHECK(table[4].type == FD_TYPE_SOCKET && table[4].sock == &conn && SC_LE32(user + 8) == 16,
          "accept publishes the connection once the peer's address is copied");
    alloc_to = -1;
}

/** Fail with EPROTONOSUPPORT: no row opens a netlink socket. */
int netlink_open(struct socket *sock, int protocol)
{
    (void)sock;
    (void)protocol;
    return -EPROTONOSUPPORT;
}

/** Write no netlink address: no row opens a netlink socket. */
void netlink_name(struct socket *sock, uint8_t *sa)
{
    (void)sock;
    (void)sa;
}

/** NETLINK_ROUTE: no row opens a netlink socket. */
int netlink_protocol(struct socket *sock)
{
    (void)sock;
    return 0;
}

/** Whether `p` holds `cap`: as privileged, the first user namespace being
 * the only one here. */
int ns_capable(const process_t *p, const struct userns *ns, uint32_t cap)
{
    (void)ns;
    (void)cap;
    return proc_privileged(p);
}

/** No datagram came from a group: no row opens a netlink socket. */
uint32_t netlink_last_group(struct socket *sock)
{
    (void)sock;
    return 0;
}

/** No datagram came from a sender: no row opens a netlink socket. */
uint32_t netlink_last_sender(struct socket *sock, int32_t cred[3])
{
    (void)sock;
    cred[0] = cred[1] = cred[2] = 0;
    return 0;
}

/** No netlink socket has joined a group: no row opens one. */
uint32_t netlink_memberships(struct socket *sock, uint32_t *words, uint32_t max)
{
    (void)sock;
    (void)words;
    (void)max;
    return 0;
}

/** No row sends on a TCP stream that fails: no signal is posted. */
void signal_post_thread(process_t *t, int signo, const struct k_siginfo *info)
{
    (void)t;
    (void)signo;
    (void)info;
}

/** Refuse every option: no row opens a netlink socket. */
int32_t netlink_setsockopt(struct socket *s, int optname, int val, int optlen)
{
    (void)s;
    (void)optname;
    (void)val;
    (void)optlen;
    return -ENOPROTOOPT;
}

/** Every socket here is in the first network namespace. */
int socket_outside(const struct socket *s)
{
    (void)s;
    return 0;
}

/** A socket of the first network namespace reaches every address. */
int socket_ns_reaches(const struct socket *s, net_addr_t a, int up)
{
    (void)s;
    (void)a;
    (void)up;
    return 1;
}

/** Stands in for the connect that gives up a failed handshake's block. */
void tcp_unconnect(struct socket *s)
{
    (void)s;
}

/** Fail the row: no row connects a stream. */
int tcp_connect(struct socket *s, net_addr_t dst_ip, uint16_t dst_port)
{
    (void)s;
    (void)dst_ip;
    (void)dst_port;
    CHECK(0, "no row connects a stream");
    return -EINVAL;
}

/** Fail the row: the datagram socket a row connects has its port. */
uint16_t udp_bind_ephemeral(struct socket *s)
{
    (void)s;
    CHECK(0, "the connected datagram socket has its port");
    return 0;
}

/** No error waits on a socket a row connects. */
int socket_dgram_error(struct socket *s)
{
    (void)s;
    return 0;
}

/** A socket of the first network namespace names both interfaces, eth0 as
 * index 1 and eth1 as 2. */
struct netdev *socket_iface6(const struct socket *s, int ifindex)
{
    (void)s;
    return ifindex > 0 ? netdev_at(ifindex - 1) : NULL;
}

/** Set up eth0 and eth1, with distinct addresses and station addresses, and
 * descriptor 3, then run the rows; return 0 when every one passes. */
int main(void)
{
    int i;

    for (i = 0; i < 2; i++) {
        cards[i].index = i + 1;
        k_memcpy(cards[i].name, i ? "eth1" : "eth0", 5);
        k_memcpy(cards[i].mac, net_mac, 6);
        cards[i].mac[5] += (uint8_t)i;
        cards[i].ip = i ? 0x0a000305u : net_ip_addr;
        cards[i].mtu = 1500;
    }
    entry.type = FD_TYPE_SOCKET;
    entry.sock = &sock;
    entry.ofd = &description;
    device_option();
    keepalive_options();
    defer_accept_option();
    packet_names();
    packet_wake();
    inet_names();
    group_names();
    invalid_accept();
    socket_flags();
    accept_flags();
    accept_refused();
    recvfrom_no_length();
    accept_reserved();
    two_readers();
    if (!failures) {
        printf("netif-test: pass: socket interface contracts\n");
    }
    return failures ? 1 : 0;
}

/** Choose a source as a machine with no default route does: an IPv4 group
 * only by the card `ifindex` names, from its address, and any other
 * destination from the first interface's. */
int net_addr_source(net_addr_t bound, net_addr_t dst, int ifindex, net_addr_t *src)
{
    if (dst.family == AF_INET && IP_IS_MULTICAST(dst.v4)) {
        if (ifindex < 1 || ifindex > 2) {
            return -ENETUNREACH;
        }
        *src = net_addr_any(bound) ? net_addr4(cards[ifindex - 1].ip) : bound;
        return 0;
    }
    *src = net_addr_any(bound) ? net_addr4(ip_source(dst.v4)) : bound;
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
