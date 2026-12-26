/**
 * Wake sockets from the receive side with the kernel's socket.c, and check
 * the kind of change each wake names.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: rach2/sys/network/socket/address.c rach2/sys/network/ip6/addr6.c
 * host-deps: tests/host/compat/kheap_host.c
 * host-deps: rach2/sys/network/socket/dgq.c
 * host-deps: rach2/sys/network/socket/sockfilter.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/atomic_host.c
 * host-deps: rach2/sys/network/socket/socklock.c
 * host-deps: tests/host/compat/net_beside_none.c
 * host-deps: tests/host/compat/fown_none.c
 *
 * A datagram delivered to a UDP socket, and data delivered to a TCP
 * connection, wake the socket's queue for data alone, and data a full TCP
 * receive ring takes none of wakes nothing; an acknowledgement that
 * frees send-ring space wakes it for room alone; a FIN, a connection that
 * completes or ends, and a connection queued on a listener wake it for every
 * kind. So an edge-triggered epoll registration of a socket for output alone
 * is not told of data that comes, nor one for input alone of room made.
 *
 * The answers after shutdown(2) and a listener's close are checked with the
 * same file: a stream shut for receiving whose connection was then reset
 * reads ECONNRESET once and then 0, as Linux's tcp_recvmsg_locked tests
 * sk_err before RCV_SHUTDOWN; a send on a socket a shutdown in SYN_SENT left
 * with no block fails with ECONNRESET once and then EPIPE, as
 * sk_stream_wait_connect gives sock_error first; a stream with no block,
 * Linux's TCP_CLOSE, reads ENOTCONN and polls POLLHUP and POLLOUT, and
 * once shut for receiving reads a recorded error once and then 0 and adds
 * POLLIN and POLLRDHUP, as tcp_recvmsg_locked and tcp_poll; a UDP socket
 * shut for receiving ends a blocking receive with 0 once its queue is empty
 * and polls POLLIN and POLLRDHUP, and POLLHUP shut both ways, as
 * datagram_poll; a receive with a time limit whose datagram another receive
 * took waits on for the next; and a closing listener resets each queued
 * connection before releasing it, as inet_csk_listen_stop. A close with
 * SO_LINGER waits for the peer in a program's thread, and not in a kernel
 * thread. The protocol layers are substitutes.
 *
 * The word a poll reads, `ready`, is checked through a stream's life, and at
 * every wake: a stream's word must already say what its state answers when
 * the wake is made, or a poller on another processor could look, find
 * nothing and sleep.
 */
#include "network/socket/socket.c"
#include "ns_first.h"

extern int printf(const char *format, ...);

/** No socket of the model has a cgroup to hold. */
void cgroup_get(struct cgroup *group)
{
    (void)group;
}

/** As `cgroup_get`. */
void cgroup_put(struct cgroup *group)
{
    (void)group;
}

/** Report that the caller sees the devices of the model's one network
 * namespace, the first. */
int net_ns_seen(void)
{
    return 1;
}

/** The namespace of every caller: the first. */
const struct netns *net_ns_here(void)
{
    return 0;
}

/** Own every address: no row receives a datagram. */
int net_addr_local(net_addr_t a)
{
    (void)a;
    return 1;
}

/** Do nothing: no row ends the namespace. */
void unix_ns_gone(const struct netns *ns)
{
    (void)ns;
}

/** Do nothing: no row ends the namespace. */
void tcp_ns_gone(const struct netns *ns, const struct netns *to)
{
    (void)ns;
    (void)to;
}

/** Do nothing: no row ends the namespace. */
void ip_loop_ns_gone(const struct netns *ns)
{
    (void)ns;
}

/** Do nothing: no row ends the namespace. */
void ip_frag_ns_gone(const struct netns *ns)
{
    (void)ns;
}

/** Do nothing: no row ends the namespace. */
void ip_pmtu_ns_gone(const struct netns *ns)
{
    (void)ns;
}

/** Do nothing: no row ends the namespace. */
void ip6_frag_ns_gone(const struct netns *ns)
{
    (void)ns;
}

/** Do nothing: no row ends the namespace. */
void ip6_pmtu_ns_gone(const struct netns *ns)
{
    (void)ns;
}

/** Do nothing: no row ends the namespace. */
void ct_ns_gone(const struct netns *ns)
{
    (void)ns;
}

/** Do nothing: no row ends the namespace. */
void nft_ns_gone(const struct netns *ns)
{
    (void)ns;
}

/** The send context of the model's one processor (ip.h): the first
 * namespace, the model's only one, and no mark. */
struct ip_tx_context *ip_tx_here(void)
{
    static struct ip_tx_context here;

    return &here;
}

static wait_queue_t *woken;  /* the queue wq_wake last named; NULL before */
static uint32_t woken_kinds; /* the WQ_ kinds of every wake, or-ed together */
static int wakes;            /* the wakes of streams looked at */
static int late;             /* those made before the change was published */
static int failures;

#define CHECK(condition, detail)                                  \
    do {                                                          \
        if (!(condition)) {                                       \
            printf("socket-wake-hosttest: failed: %s\n", detail); \
            failures++;                                           \
        }                                                         \
    } while (0)

/** Record the queue a wake names and the kinds of change, and whether the
 * stream it belongs to had published the change; no process waits in this
 * model. */
void wq_wake(wait_queue_t *wq, uint32_t kinds)
{
    const struct socket *sock =
        (const struct socket *)(const void *)((const char *)wq - offsetof(struct socket, waiters));

    woken = wq;
    woken_kinds |= kinds;
    if (sock->type == SOCK_STREAM) {
        wakes++;
        late += sock->ready != stream_ready(sock);
    }
}

/** Record a wake of `wq` for every kind of change. */
void wq_wake_all(wait_queue_t *wq)
{
    wq_wake(wq, WQ_ALL);
}

/** Make `wq` an empty queue. */
void wait_queue_init(wait_queue_t *wq)
{
    wq->head = NULL;
}

/* What the row's other thread does at a wait: with 0 while it sleeps, and with
 * 1 between the wake and the sleeper's next look. NULL for nothing. */
static void (*meanwhile)(int woken);

/** Return 0 when `cond` holds, once `meanwhile` had its turn; otherwise fail
 * the row and return -EINTR, since nothing else ends the wait in this model. */
int wq_wait_event(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    if (meanwhile) {
        meanwhile(0);
    }
    if (cond(arg)) {
        if (meanwhile) {
            meanwhile(1);
        }
        return 0;
    }
    CHECK(0, "no row waits for a condition that does not hold");
    return -EINTR;
}

/** As `wq_wait_event`: no row waits for a socket another call has. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    return wq_wait_event(wq, cond, arg);
}

/** Nothing: the model has no other thread to offer the processor to. */
void sched_give_way(void)
{}

/** Whether a call waits for a socket: never, with one thread. */
int wq_active(const wait_queue_t *wq)
{
    (void)wq;
    return 0;
}

/** Wake nobody, since nobody waits. */
void wq_wake_first(wait_queue_t *wq, void (*fn)(struct process *first, void *arg), void *arg)
{
    (void)wq;
    (void)fn;
    (void)arg;
}

/** End the test: the kernel's own checks found a fault. */
void k_panic(const char *why)
{
    printf("socket-wake-hosttest: panic: %s\n", why);
    __builtin_trap();
}

/** Copy to the row's own memory, all of which can be written. */
int copy_to_user(void __user *dst, const void *src, size_t n)
{
    k_memcpy((void *)dst, src, n);
    return 0;
}

/** The wall clock `sock_dgq_put` stamps a datagram with: the epoch, since
 * no test here reads a timestamp. */
void rtc_realtime(int64_t *seconds, int64_t *nanoseconds)
{
    *seconds = 0;
    *nanoseconds = 0;
}

/** Take the network lock: a no-op, since no interrupt runs in this model. */
uint32_t net_lock(void)
{
    return 0;
}

/** Release the network lock: a no-op. */
void net_unlock(uint32_t flags)
{
    (void)flags;
}

/** Discard a kernel log record. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
}

/** Unbind a packet socket: a no-op, since no row makes one. */
void packet_unbind(struct socket *sock)
{
    (void)sock;
}

/** Keep the address of a packet socket's datagram: a no-op. */
void packet_note(struct socket *sock, const struct sock_dgram *d)
{
    (void)sock;
    (void)d;
}

/** Unregister a raw socket: a no-op, since no row makes one. */
void raw_unregister(struct socket *sock)
{
    (void)sock;
}

/** Return -1 for a socket with no block, as the kernel's does; fail the row
 * otherwise, since no row sends on a connection. */
int tcp_send(struct socket *sock, const uint8_t __user *buf, int len, int urgent)
{
    (void)buf;
    (void)len;
    (void)urgent;
    if (!sock->tcb) {
        return -1;
    }
    CHECK(0, "no row sends on a connection");
    return 0;
}

static struct socket *forgotten; /* the socket tcp_forget_queued last ended */

/** Record the queued connection ended, and take its block, as the kernel's
 * does. */
void tcp_forget_queued(struct socket *sock)
{
    forgotten = sock;
    sock->tcb = NULL;
}

/** The bytes a send may queue on `tcb`: what its ring has free, as tcp.c
 * counts them for a socket with no SO_SNDBUF. */
uint32_t tcp_send_room(const struct tcb *tcb)
{
    return TCP_RING_SIZE - (tcb->send_tail - tcb->send_ack);
}

static int lingers; /* the closes that sent a FIN to wait for its answer */

/** Count a close that lingers, whose FIN the peer acknowledges at once. */
int tcp_shutdown(struct socket *sock, int rd, int wr)
{
    (void)rd;
    (void)wr;
    lingers++;
    sock->tcb->state = TCP_FIN_WAIT_2;
    return 0;
}

static int kernel_thread; /* whether the thread that closes is the kernel's */

/** Whether the row's thread is a kernel thread. */
int proc_is_kthread(const process_t *p)
{
    (void)p;
    return kernel_thread;
}

/* The model's processors, which run no process: no wait here has a time
 * limit, the only kind of wait that reads one. */
struct percpu cpu_table[NR_CPUS];

/** The loopback interface: none in this model. */
struct netdev *netdev_loopback(void)
{
    return NULL;
}

/** No interface in this model holds an IPv6 address. */
struct netdev_addr6 *netdev_addr6_of(struct netdev *nd, const uint8_t *addr)
{
    (void)nd;
    (void)addr;
    return NULL;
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

/** The kernel's tick count, which never moves in this model. */
uint64_t tick_count(void)
{
    return 0;
}

/** The ticks of a time limit: none is set here. */
uint64_t tick_span(int64_t sec, uint32_t nsec)
{
    (void)sec;
    (void)nsec;
    return 0;
}

/** Close a TCP connection: a no-op. */
void tcp_close(struct socket *sock)
{
    (void)sock;
}

/** Give back a stream's bound port in TCP's table: a no-op, since no row
 * binds one. */
void tcp_port_unhold(uint16_t port)
{
    (void)port;
}

/** Announce a TCP receive window: a no-op. */
void tcp_window_update(struct socket *sock)
{
    (void)sock;
}

/** Report every host range brought in: no row receives into a buffer. */
int vm_prefault_range(uintptr_t addr, uintptr_t len, int write)
{
    (void)addr;
    (void)len;
    (void)write;
    return 1;
}

/** Unbind a UDP socket: a no-op. */
void udp_unbind(struct socket *sock)
{
    (void)sock;
}

/** Report that no Unix-domain socket uses inode `ino`. */
int unix_inode_used(uint32_t ino)
{
    (void)ino;
    return 0;
}

/** Forget the wakes recorded so far. */
static void reset(void)
{
    woken = NULL;
    woken_kinds = 0;
}

/** Close a netlink socket: a no-op, since no row makes one. */
void netlink_close(struct socket *sock)
{
    (void)sock;
}

/** Report an empty netlink socket queue: -1. */
int netlink_pending(struct socket *sock)
{
    (void)sock;
    return -1;
}

/** Copy nothing from a netlink socket's queue and return -1. */
int netlink_peek(struct socket *sock, uint32_t offset, uint8_t *buf, int len)
{
    (void)sock;
    (void)offset;
    (void)buf;
    (void)len;
    return -1;
}

/** Drop a netlink socket's head message: a no-op. */
void netlink_consume(struct socket *sock)
{
    (void)sock;
}

/** Note a netlink read's size: a no-op, since no row reads one. */
void netlink_note_recv(struct socket *sock, uint32_t len)
{
    (void)sock;
    (void)len;
}

/** Read up to `len` bytes of the stream `sock` into `buf` as a nonblocking
 * read(2) does, one buffer: the bytes, or `socket_tcp_empty`'s answer. */
static int stream_read(struct socket *sock, uint8_t *buf, uint32_t len)
{
    uint32_t n;
    int rc;

    socket_lock(sock);
    n = socket_tcp_buffer(sock, 0);
    if (n == 0) {
        rc = socket_tcp_empty(sock);
    } else {
        rc = (int)(n < len ? n : len);
        CHECK(socket_tcp_copy(sock, 0, buf, (uint32_t)rc) == 0, "the bytes queued can be copied");
        socket_tcp_take(sock, (uint32_t)rc);
    }
    socket_unlock(sock);
    return rc;
}

/** Receive a datagram of `sock` as `readv_dgram` does, with `wait` as a call
 * that waits: its length, or the answer that ended the wait. */
static int gram_read(struct socket *sock, int wait)
{
    struct sock_dgram *d;
    int rc;

    socket_lock(sock);
    rc = wait ? socket_dgram_wait(sock) : socket_dgram_nowait(sock);
    if (rc == 0) {
        d = socket_dgram_take(sock, 0);
        CHECK(d != NULL, "the datagram a wait found is there to be taken");
        rc = d ? (int)d->len : 0;
        kfree(d);
    }
    socket_unlock(sock);
    return rc;
}

/* The socket of `gram_taken` and the datagrams that came to it. */
static struct socket shared;
static int grams;

/** Another receive takes the first datagram that ends the wait. */
static void gram_other(int woken)
{
    static const uint8_t bytes[4] = {1, 2, 3, 4};

    if (!woken) {
        grams++;
        socket_udp_deliver(&shared, net_addr4(0x0A000002u), 7, bytes, (uint16_t)grams);
    } else if (grams == 1) {
        CHECK(gram_read(&shared, 0) == 1, "a second receive takes the first datagram");
    }
}

/** A receive with a time limit, whose clock never reaches it, waits on when
 * another receive took the datagram that woke it. */
static void gram_taken(void)
{
    static struct process reader;

    shared.type = SOCK_DGRAM;
    shared.rcvbuf = SOCK_RCVBUF_DEFAULT;
    shared.rcvtimeo = 10;
    current_proc = &reader;
    meanwhile = gram_other;
    CHECK(gram_read(&shared, 1) == 2, "and the receive it woke waits on for the second");
    meanwhile = NULL;
    current_proc = NULL;
}

/**
 * The answers of a stream, a UDP socket and a listener after shutdown(2) or
 * a close, as the file's comment lists them.
 */
static void shutdown_rows(void)
{
    static struct socket tcp, udp;
    static struct tcb block;
    static uint8_t ring[TCP_RECV_RING_SMALL];
    static const uint8_t bytes[4] = {1, 2, 3, 4};
    static uint8_t buf[8];
    struct socket *listener, *conn;

    k_memset(&block, 0, sizeof(block));
    block.recv_buf = ring;
    block.recv_size = sizeof(ring);
    block.state = TCP_CLOSED;
    block.so_error = ECONNRESET;
    tcp.tcb = &block;
    tcp.shutdown = SOCK_RCV_SHUTDOWN;
    CHECK(stream_read(&tcp, buf, sizeof(buf)) == -ECONNRESET,
          "a read after SHUT_RD of a reset connection gives ECONNRESET");
    CHECK(stream_read(&tcp, buf, sizeof(buf)) == 0, "and then the end of input");

    tcp.tcb = NULL;
    tcp.shutdown = 0;
    tcp.so_error = ECONNRESET;
    socket_lock(&tcp);
    CHECK(socket_tcp_send(&tcp, bytes, sizeof(bytes), TCP_SEND_PLAIN, 0) == -ECONNRESET,
          "a send after a shutdown in SYN_SENT gives the recorded ECONNRESET");
    CHECK(socket_tcp_send(&tcp, bytes, sizeof(bytes), TCP_SEND_PLAIN, 0) == -EPIPE,
          "and then EPIPE");
    socket_unlock(&tcp);

    k_memset(&tcp, 0, sizeof(tcp));
    tcp.type = SOCK_STREAM;
    socket_publish(&tcp);
    CHECK(stream_read(&tcp, buf, sizeof(buf)) == -ENOTCONN,
          "a read of a stream that never connected is ENOTCONN");
    CHECK(socket_poll(&tcp, (short)(POLLIN | POLLOUT | POLLRDHUP), NULL) ==
              (short)(POLLHUP | POLLOUT),
          "and it polls POLLHUP and POLLOUT");
    tcp.shutdown = SOCK_RCV_SHUTDOWN;
    tcp.so_error = ECONNRESET;
    socket_publish(&tcp);
    CHECK((socket_poll(&tcp, 0, NULL) & POLLERR) != 0, "a recorded error polls POLLERR");
    CHECK(stream_read(&tcp, buf, sizeof(buf)) == -ECONNRESET,
          "shut for receiving, it reads a recorded error first");
    CHECK(stream_read(&tcp, buf, sizeof(buf)) == 0, "and then the end of input");
    CHECK(socket_poll(&tcp, (short)(POLLIN | POLLOUT | POLLRDHUP), NULL) ==
              (short)(POLLHUP | POLLOUT | POLLIN | POLLRDHUP),
          "and polls POLLIN and POLLRDHUP beside POLLHUP and POLLOUT");

    udp.rcvbuf = SOCK_RCVBUF_DEFAULT;
    udp.type = SOCK_DGRAM;
    udp.shutdown = SOCK_RCV_SHUTDOWN;
    socket_udp_deliver(&udp, net_addr4(0x0A000002u), 7, bytes, sizeof(bytes));
    CHECK(gram_read(&udp, 1) == (int)sizeof(bytes),
          "a UDP socket shut for receiving still gives the datagram queued");
    CHECK(gram_read(&udp, 1) == SOCK_RECV_SHUT, "and then ends the wait at the shutdown");
    CHECK(gram_read(&udp, 0) == -EAGAIN, "and one that does not wait EAGAIN, as Linux's");
    CHECK(socket_poll(&udp, (short)(POLLIN | POLLOUT | POLLRDHUP), NULL) ==
              (short)(POLLIN | POLLOUT | POLLRDHUP),
          "it polls POLLIN and POLLRDHUP");
    udp.shutdown |= SOCK_SEND_SHUTDOWN;
    CHECK((socket_poll(&udp, POLLIN, NULL) & POLLHUP) != 0, "and POLLHUP shut both ways");

    listener = socket_alloc(SOCK_STREAM);
    conn = socket_alloc(SOCK_STREAM);
    CHECK(listener && conn, "a listener and a connection can be made");
    if (!listener || !conn) {
        return;
    }
    listener->listening = 1;
    conn->tcb = &block;
    forgotten = NULL;
    socket_tcp_accept(listener, conn);
    socket_unref(listener);
    CHECK(forgotten == conn, "a listener's close resets the connection nobody accepted");
}

/** Whether `sock` polls exactly `events` with every event asked for, and
 * its word says that a receive would find nothing just when `empty`. */
static int answers(struct socket *sock, int events, int empty)
{
    return socket_poll(sock, (short)(POLLIN | POLLOUT | POLLRDHUP), NULL) == (short)events &&
           ((sock->ready & SOCK_READY_EMPTY) != 0) == empty;
}

/** The word of a stream from its opening to a reset, and a listener's. */
static void ready_rows(void)
{
    static struct tcb block;
    static uint8_t ring[TCP_RECV_RING_SMALL];
    static const uint8_t bytes[4] = {1, 2, 3, 4};
    static uint8_t buf[8];
    struct socket *sock = socket_alloc(SOCK_STREAM), *conn = socket_alloc(SOCK_STREAM);

    CHECK(sock && conn, "two streams can be made");
    if (!sock || !conn) {
        return;
    }
    wakes = late = 0;
    CHECK(answers(sock, POLLHUP | POLLOUT, 0), "a new stream polls POLLHUP and POLLOUT");

    block.recv_buf = ring;
    block.recv_size = sizeof(ring);
    block.state = TCP_SYN_SENT;
    block.sock = sock;
    sock->tcb = &block;
    socket_publish(sock);
    CHECK(answers(sock, 0, 1), "one in its handshake polls nothing and has nothing to read");
    block.state = TCP_ESTABLISHED;
    socket_tcp_connected(sock);
    CHECK(answers(sock, POLLOUT, 1), "a connection polls POLLOUT and has nothing to read");
    block.send_tail = block.send_ack + TCP_RING_SIZE;
    socket_publish(sock);
    CHECK(answers(sock, 0, 1), "a full send ring polls nothing");
    block.send_ack = block.send_tail;
    socket_tcp_writable(sock);
    CHECK(answers(sock, POLLOUT, 1), "an acknowledgement makes it POLLOUT again");

    CHECK(socket_tcp_deliver(sock, bytes, sizeof(bytes)) == sizeof(bytes) &&
              answers(sock, POLLIN | POLLOUT, 0),
          "data polls POLLIN");
    CHECK(stream_read(sock, buf, 2) == 2 && answers(sock, POLLIN | POLLOUT, 0),
          "a read of a part leaves POLLIN");
    CHECK(stream_read(sock, buf, sizeof(buf)) == 2 && answers(sock, POLLOUT, 1),
          "a read of the rest takes POLLIN back");
    CHECK(stream_read(sock, buf, sizeof(buf)) == SOCK_EAGAIN,
          "where a receive finds nothing, as the word says");
    CHECK(socket_poll(sock, POLLIN, NULL) == 0, "and a poll for input alone answers nothing");

    block.so_error = ECONNRESET;
    block.state = TCP_CLOSED;
    socket_tcp_error(sock);
    CHECK(answers(sock, POLLIN | POLLRDHUP | POLLOUT | POLLHUP | POLLERR, 0),
          "a reset polls every event");
    CHECK(stream_read(sock, buf, sizeof(buf)) == -ECONNRESET &&
              answers(sock, POLLIN | POLLRDHUP | POLLOUT | POLLHUP, 0),
          "and the read that takes its error takes POLLERR back");

    sock->tcb = NULL;
    sock->listening = 1;
    socket_publish(sock);
    CHECK(answers(sock, 0, 0), "a listener with no connection polls nothing");
    socket_tcp_accept(sock, conn);
    CHECK(answers(sock, POLLIN, 0), "and POLLIN with one");
    CHECK(socket_tcp_dequeue(sock) == conn && answers(sock, 0, 0),
          "and nothing once the queue is empty");
    CHECK(wakes == 5 && late == 0, "every wake came after its change was published");
    socket_unref(sock);
}

/** The close of a connection with SO_LINGER of 5 s, by a program's thread and
 * by a kernel thread, such as the one that lets go of what io_uring held. */
static void linger_rows(void)
{
    static process_t closer;
    static struct tcb block;
    struct socket *sock = socket_alloc(SOCK_STREAM);

    CHECK(sock, "a stream can be made");
    if (!sock) {
        return;
    }
    sock->tcb = &block;
    sock->linger_on = 1;
    sock->linger = 5;
    current_proc = &closer;
    block.state = TCP_ESTABLISHED;
    stream_linger(sock);
    CHECK(lingers == 1, "a close by a program's thread lingers");
    block.state = TCP_ESTABLISHED;
    kernel_thread = 1;
    stream_linger(sock);
    CHECK(lingers == 1, "a close by a kernel thread does not");
    kernel_thread = 0;
    current_proc = NULL;
    sock->tcb = NULL;
    socket_unref(sock);
}

/** Run the rows; return 0 when every one passes and 1 otherwise. */
int main(void)
{
    static struct socket udp, tcp, listener, conn;
    static struct tcb block;
    static uint8_t ring[TCP_RECV_RING_SMALL];
    static const uint8_t bytes[4] = {1, 2, 3, 4};

    udp.rcvbuf = SOCK_RCVBUF_DEFAULT;
    reset();
    socket_udp_deliver(&udp, net_addr4(0x0A000002u), 7, bytes, sizeof(bytes));
    CHECK(udp.rq.count == 1 && woken == &udp.waiters && woken_kinds == WQ_DATA,
          "a datagram wakes a UDP socket for data alone");

    tcp.tcb = &block;
    block.recv_buf = ring;
    block.recv_size = sizeof(ring);
    reset();
    CHECK(socket_tcp_deliver(&tcp, bytes, sizeof(bytes)) == sizeof(bytes),
          "a TCP connection takes the data delivered");
    CHECK(woken == &tcp.waiters && woken_kinds == WQ_DATA,
          "data wakes a TCP connection for data alone");
    block.recv_tail = block.recv_head + block.recv_size;
    reset();
    CHECK(socket_tcp_deliver(&tcp, bytes, sizeof(bytes)) == 0 && woken == NULL && woken_kinds == 0,
          "data a full TCP receive ring takes none of wakes nothing");
    reset();
    socket_tcp_writable(&tcp);
    CHECK(woken == &tcp.waiters && woken_kinds == WQ_ROOM,
          "freed send-ring space wakes a TCP connection for room alone");
    reset();
    socket_tcp_fin(&tcp);
    CHECK(woken == &tcp.waiters && woken_kinds == (WQ_ALL | WQ_TELL(WQ_DATA)),
          "a FIN wakes a TCP connection for every kind and tells of input");
    reset();
    tcp.shutdown = SOCK_SEND_SHUTDOWN;
    socket_tcp_fin(&tcp);
    tcp.shutdown = 0;
    CHECK(woken == &tcp.waiters && woken_kinds == (WQ_ALL | WQ_TELL(WQ_HANGUP | WQ_DATA)),
          "and of a hangup too when this side is shut for sending");
    reset();
    socket_tcp_connected(&tcp);
    CHECK(woken == &tcp.waiters && woken_kinds == (WQ_ALL | WQ_TELL(WQ_ROOM)),
          "a connection that completes wakes it for every kind and tells of room");
    reset();
    socket_tcp_error(&tcp);
    CHECK(woken == &tcp.waiters && woken_kinds == (WQ_ALL | WQ_TELL(WQ_ERROR)),
          "one that fails tells of an error");
    reset();
    socket_tcp_closed(&tcp);
    CHECK(woken == &tcp.waiters && woken_kinds == (WQ_ALL | WQ_TELL(0)),
          "and one that ends after both FINs tells nothing");
    reset();
    listener.listening = 1;
    socket_tcp_accept(&listener, &conn);
    CHECK(woken == &listener.waiters && woken_kinds == (WQ_ALL | WQ_TELL(WQ_DATA)),
          "a connection queued on a listener wakes it for every kind and tells of input");
    gram_taken();
    shutdown_rows();
    ready_rows();
    linger_rows();
    printf("socket-wake-hosttest: result: %s: %d failures\n", failures ? "fail" : "pass", failures);
    return failures ? 1 : 0;
}

/** No interface exists in the wake fixture. */
struct netdev *netdev_at(int n)
{
    (void)n;
    return NULL;
}

/** The model's namespaces have no interfaces of their own. */
void netdev_ns_gone(const struct netns *ns)
{
    (void)ns;
}

/** No socket of the wake fixture joins a group. */
void netdev_leave6(struct netdev *nd, const uint8_t *group)
{
    (void)nd;
    (void)group;
}
