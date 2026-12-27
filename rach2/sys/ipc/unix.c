/*
 * unix.c: AF_UNIX sockets, as unix.h describes them.
 */

#include "unix.h"

#include "../irq.h"
#include "../fs/file.h"
#include "../fs/krffs.h"
#include "../fs/vfs.h"
#include "../proc/process.h"
#include "../proc/mutex.h"
#include "../lib/kirq.h"
#include "../proc/ns.h"
#include "../proc/pidfd.h"
#include "../proc/wait_queue.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "../mm/pressure.h"
#include "../mm/usercopy.h"
#include "../lib/kerrno.h"
#include "../lib/ksignal.h"
#include "../lib/kstring.h"
#include "../network/socket/socket.h"
#include "../rtc.h"
#include "../timer.h"
#include "../syscall_internal.h"

#define SOCK_CLOEXEC  02000000
#define SOCK_NONBLOCK 04000
#define AF_UNSPEC     0

/* Format: where sun_path starts in a sockaddr_un. */
#define SUN_PATH_OFF 2

/* Policy: the bytes a socket's receive queue takes before a sender waits,
 * Linux's default buffer size, and the datagrams it takes, the value
 * systemd gives Linux's net.unix.max_dgram_qlen at boot, whose kernel default
 * is 10. A message is charged its record and descriptor array beside its
 * bytes, as Linux charges an skb's true size, so that 512 small messages
 * still fit and a queue of messages with descriptors fills by bytes first.
 * wpa_supplicant drops an event and detaches its monitor at a full queue, and
 * wpa_cli reads none while its action runs, so 10 lose events in a two-second
 * action. A stream send is queued in pieces of at most UNIX_CHUNK bytes, so a
 * reader drains the first while the rest waits. */
#define UNIX_BUF          212992u
#define UNIX_DGRAM_QLEN   512u
#define UNIX_CHUNK        65536u
/* Policy: the most bytes that a message's record and data together take from
 * the heap however short that is, its largest size class. The data of a longer
 * message then has frames of its own (`msg_alloc`). */
#define UNIX_BLOCK        2048u
/* Policy: a longer message's data goes into the heap only while one page in
 * this many of its region is free. The disks' cache keeps at most half of the
 * region, and the records of a memory full of messages in frames fit in the
 * rest: 64 MiB of i686's 256, 256 bytes for each page of 1 GiB. */
#define UNIX_HEAP_SHARE   4u
/* Format: the descriptors one message may have, Linux's SCM_MAX_FD. */
#define UNIX_MAX_FDS      253u
/* Policy: the sockets on queues past which a send of descriptors has the
 * circles searched for, Linux's UNIX_INFLIGHT_TRIGGER_GC. */
#define UNIX_CARRIED_MOST 16000u
/* Policy: the connections a listener queues at most, Linux's somaxconn. */
#define UNIX_SOMAXCONN    4096
/* A socket time limit that waits not at all, which negative seconds set. */
#define UNIX_TIMEO_NOW    (~(uint64_t)0)

#define MSG_OOB          0x1
#define MSG_PEEK         0x2
#define MSG_CTRUNC       0x8
#define MSG_TRUNC        0x20
#define MSG_DONTWAIT     0x40
#define MSG_WAITALL      0x100
#define MSG_NOSIGNAL     0x4000
#define MSG_CMSG_CLOEXEC 0x40000000

#define SOL_SOCKET     1
#define SO_REUSEADDR   2
#define SO_TYPE        3
#define SO_ERROR       4
#define SO_BROADCAST   6
#define SO_SNDBUF      7
#define SO_RCVBUF      8
#define SO_KEEPALIVE   9
#define SO_PRIORITY    12
#define SO_LINGER      13
#define SO_PASSCRED    16
#define SO_PEERCRED    17
#define SO_RCVLOWAT    18
#define SO_SNDLOWAT    19
#define SO_ACCEPTCONN  30
#define SO_SNDBUFFORCE 32
#define SO_RCVBUFFORCE 33
#define SO_PROTOCOL    38
#define SO_DOMAIN      39
#define SO_COOKIE      57
#define SO_PEERPIDFD   77

#define SCM_RIGHTS      1
#define SCM_CREDENTIALS 2

#define POLLIN     0x001
#define POLLOUT    0x004
#define POLLERR    0x008
#define POLLHUP    0x010
#define POLLRDNORM 0x040
#define POLLWRNORM 0x100
#define POLLRDHUP  0x2000

#define TIOCOUTQ 0x5411
#define FIONREAD 0x541B

/* A socket's shutdown bits: it receives nothing more, it sends nothing
 * more. */
#define SHUT_RCV  1
#define SHUT_SEND 2
#define SHUT_BOTH 3

enum { US_UNCONNECTED, US_LISTENING, US_CONNECTED };

/* Credentials, Linux's struct ucred, as SO_PEERCRED and SCM_CREDENTIALS
 * give them; kept as the kernel's ids. */
struct unix_cred {
    uint32_t pid;
    uint32_t uid;
    uint32_t gid;
};

/* What a socket keeps of its peer from the connect, the listen or the
 * socketpair that gave it one: the credentials, and a hold on the process
 * they name, by which SO_PEERPIDFD gives a pidfd of it also once it has
 * ended, as Linux's sk_peer_cred and sk_peer_pid. The sockets given the
 * same share one record, `refs` of them and of the calls that use it. */
struct unix_peerid {
    volatile unsigned int refs; /* changed atomically */
    struct unix_cred cred;
    struct pidfd_ref proc;
};

struct unix_sock;

/* A bucket of a table of sockets, and a socket's place in one, both under
 * the bucket's lock: the next socket and the pointer that names this one. */
struct unix_bucket {
    struct spinlock lock;
    struct unix_sock *head;
};
struct unix_link {
    struct unix_bucket *at; /* NULL in none; set once, by its owner's call */
    struct unix_sock *next;
    struct unix_sock **pprev;
};

/* A name as a sockaddr_un has it: `len` bytes of sun_path, 0 for none. An
 * abstract name begins with a NUL byte; a path is kept without its NUL,
 * with one after it. */
struct unix_name {
    uint32_t len;
    char path[UNIX_PATH_MAX + 1];
};

/* Descriptors in flight, under flight_lock from acquisition to installation
 * or close, including sends and receives whose user copies may sleep. */
struct unix_flight {
    uint32_t nfds;
    fd_entry_t *fds; /* their array; NULL for a flight that never had any or
                        whose descriptors were moved away or closed, which only
                        its owner sets, under flight_lock */
    /* For a message on a queue with a Unix socket among its descriptors,
     * the socket whose descriptor alone leads to it, the queue's own or the
     * listener of a connection not yet accepted, and the place on that
     * socket's `carries`; NULL for any other flight. */
    struct unix_sock *at;
    struct unix_flight *at_next;
    struct unix_flight **at_pprev;
};

/* A message on a receive queue: `len` bytes, at `data` behind the record or,
 * when `data` is NULL, in the frames that the array `frames` behind the
 * record names, a page of them in each but the last (`msg_copy`), and the
 * sender's credentials and name. A stream reader has taken `off`
 * bytes of it so far; the others take it whole. `fds` are the `nfds`
 * descriptors sent with it, each holding its open file as a descriptor in a
 * table would. */
struct unix_msg {
    struct unix_msg *next;
    uint32_t len;
    uint32_t off;
    uint32_t charge; /* what it holds of its queue's `rq_charge`, in bytes,
                        0 until it is queued */
    int64_t tsec;    /* when it was sent, by `rtc_realtime`: seconds */
    int32_t tnsec;   /* and nanoseconds */
    struct unix_cred cred;
    struct unix_name from;
    struct unix_flight flight;
    struct unix_sock *sender; /* a datagram's, with a reference until the
                                 message is freed (`sender_put`), or NULL */
    uint8_t *data;
    uintptr_t *frames; /* charged to the sender's memory group, as Linux
                          charges an skb's pages (GFP_KERNEL_ACCOUNT) */
};

/*
 * A socket. `refs` counts the descriptors' side, one reference however many
 * descriptors share it, which a connection has from its making and keeps on
 * the accept queue; each socket connected to this one; each datagram it sent
 * that is not yet freed; and each call that uses it by a search of the tables
 * or as a peer. The references change atomically, and the last put frees the
 * record.
 *
 * A socket is in `sock_table` while its descriptors' side lasts, and in
 * `name_table` from its bind too: `unix_release` takes it off both before it
 * marks it closed, and puts that side's reference last. So a socket found in
 * a bucket has a reference that lasts as long as the hold of the bucket's
 * lock, a put needs no lock, and a search made after a socket was found
 * closed does not find it again, as Linux's unix_release_sock has it
 * (net/unix/af_unix.c:665-749 in 6.18).
 */
struct unix_sock {
    struct spinlock state_lock; /* state, peer and options */
    struct spinlock queue_lock; /* receive queue and its counts, rcvbuf */
    struct mutex bindlock;      /* a bind across file-system sleeps */
    struct mutex iolock;        /* one receive or queue purge across a copy */
    struct unix_link all;       /* its bucket of sock_table, by `inode` */
    struct unix_link named;     /* its bucket of name_table, once `bound` */
    /* The network namespace it was made in, whose abstract names it alone
     * finds (proc/ns.h). */
    const struct netns *ns;
    uint32_t refs;
    int type;
    int state;
    int closed; /* its descriptors' side has ended */
    uint32_t inode;
    uint32_t uid; /* its maker's effective uid; an accepted one has the listener's */
    /* The name bind gave it, or for an accepted socket the listener's name,
     * which it reports; only a `bound` socket is found by its name. Written
     * under state_lock, and for one in name_table under the bucket's lock
     * too, so that a holder of either may read it. */
    struct unix_name name;
    int bound;
    int bound_fs; /* bound to a path, whose socket file `fs_ref` holds */
    struct vfs_ref fs_ref;
    uint64_t fs_id; /* and what names it on its mount (`fs_socket_bind`) */
    struct unix_sock *peer;
    struct unix_msg *rq_head;
    struct unix_msg *rq_tail;
    uint32_t rq_bytes;  /* bytes queued and not yet read */
    uint32_t rq_charge; /* those bytes and the queued messages' records and
                           descriptor arrays, which `rcvbuf` bounds */
    uint32_t rq_count;
    int shut; /* SHUT_RCV and SHUT_SEND */
    int err;  /* a pending positive errno, for SO_ERROR or the next call */
    int passcred;
    uint8_t tstamp;             /* SO_TIMESTAMP and SO_TIMESTAMPNS, as SOCK_RX_TS* bits */
    int priority;               /* SO_PRIORITY, kept for getsockopt; it orders nothing here */
    struct unix_peerid *peerid; /* what SO_PEERCRED and SO_PEERPIDFD give, or NULL */
    int backlog;
    struct unix_sock *acc_head;
    struct unix_sock *acc_tail;
    struct unix_sock *acc_next; /* the next on the listener's queue it is on */
    uint32_t acc_len;
    struct unix_sock *listener; /* until its accept, the listener it is
                                   queued on; under queue_lock once joined */
    uint32_t sndbuf;            /* bytes */
    volatile unsigned int sent; /* a datagram socket's: the `charge` of what
                                   it has on queues, changed atomically */
    uint32_t rcvbuf;
    uint64_t rcvtimeo; /* ticks, 0 for none, UNIX_TIMEO_NOW for no wait */
    uint64_t sndtimeo;
    wait_queue_t wq;
    /* A datagram socket's alone: the senders asleep until its queue has
     * room, and the `full` of each socket connected to it that a poll or a
     * send left waiting for that. */
    wait_queue_t room;
    /* The socket's record on its peer's `room`, there from the first poll or
     * send without a wait that finds the peer's queue full until the peer is
     * left, under state_lock; and whether the next room is to wake the
     * pollers of `wq`, which either sets and the wake clears
     * (`full_join`). */
    struct wq_waiter full;
    volatile int full_due;
    /* What the search for circles reads (`circles`), under flight_lock: the
     * messages that carry a Unix socket and that a descriptor of this one
     * leads to, and the place on `carriers` while there are any; the copies
     * of its own descriptor on queues, and with one its description, whose
     * count has these and every other descriptor; the last search that found
     * it alive, or whether one took it to end it; and the next on a list of
     * that search. */
    struct unix_flight *carries;
    struct unix_sock *carry_next;
    struct unix_sock **carry_pprev;
    uint32_t inflight;
    const struct open_file *ofd;
    uint64_t alive;
    int taken;
    struct unix_sock *found;
};

/* A call that closes the descriptors of messages (`reap`), on its stack and
 * on `reapers` while it does: its thread, the messages it has still to
 * close, first to last, and whether a socket ended since it last searched for
 * circles. Under flight_lock. */
struct unix_reaper {
    struct unix_reaper *next;
    const process_t *who;
    struct unix_msg *head;
    struct unix_msg *tail;
    int search_due;
};

/* What a send has besides its bytes: descriptors and credentials. */
struct unix_out {
    struct unix_flight flight;
    int has_cred;
    struct unix_cred cred;
};

/* What a receive gives besides its bytes. */
struct unix_in {
    struct unix_name from;
    struct unix_cred cred;
    int has_cred;
    uint8_t tstamp; /* the timestamp asked for, as SOCK_RX_TS* bits, or 0 */
    int64_t tsec;   /* the message's time, when `tstamp` */
    int32_t tnsec;
    struct unix_flight flight;
    uint32_t flags; /* MSG_TRUNC, MSG_CTRUNC */
};

static int32_t unix_read(fd_entry_t *e, char __user *buf, uint32_t count);
static int32_t unix_write(fd_entry_t *e, const char __user *buf, uint32_t count);
static short unix_poll(fd_entry_t *e, short events, struct wait_queue **wq);
static int32_t unix_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg);
static void unix_close(fd_entry_t *e);
static int full_wake(struct wq_waiter *w, uint32_t kinds, unsigned int nest, uint64_t *cpus);

static const struct file_ops unix_ops = {unix_read,  unix_write, unix_poll, unix_ioctl,
                                         unix_close, NULL,       NULL,      FILE_OPS_ASYNC};

/* Order: bindlock or iolock, the lock of one bucket, state_lock (two by
 * address), queue_lock, flight_lock, wait queues. No spinlock spans a user
 * copy, backing-file operation, reference release or sleep. */
static struct spinlock flight_lock = SPINLOCK_INIT_NAMED("unix_flight");
static struct unix_sock *carriers; /* the sockets with `carries` */
static uint32_t carried;           /* the sum of every `inflight` */

/* Policy: the buckets of each table, as many as Linux has for the abstract
 * names and as many for the paths (UNIX_HASH_SIZE / 2). The locks of a table
 * are one class; no call holds two. */
#define UNIX_BUCKETS 256u
#ifdef RACH2_LOCKDEP
static struct lockdep_key socks_key, names_key;
#define UNIX_BUCKET(name, key) {{0, {name, key, 0, 0}}, NULL}
#else
#define UNIX_BUCKET(name, key) {{0}, NULL}
#endif
#define UNIX_4(name, key) \
    UNIX_BUCKET(name, key), UNIX_BUCKET(name, key), UNIX_BUCKET(name, key), UNIX_BUCKET(name, key)
#define UNIX_16(name, key) \
    UNIX_4(name, key), UNIX_4(name, key), UNIX_4(name, key), UNIX_4(name, key)
#define UNIX_64(name, key) \
    UNIX_16(name, key), UNIX_16(name, key), UNIX_16(name, key), UNIX_16(name, key)

/* Every socket whose descriptors' side lasts, by its inode number, and how
 * many there are, changed atomically. */
static struct unix_bucket sock_table[UNIX_BUCKETS] = {
    UNIX_64("unix_socks", &socks_key), UNIX_64("unix_socks", &socks_key),
    UNIX_64("unix_socks", &socks_key), UNIX_64("unix_socks", &socks_key)};
static volatile unsigned int sock_count;

/* The bound ones among them: by the hash of an abstract name and the type
 * (`name_bucket`), or by the inode number of a path's socket file. */
static struct unix_bucket name_table[UNIX_BUCKETS] = {
    UNIX_64("unix_names", &names_key), UNIX_64("unix_names", &names_key),
    UNIX_64("unix_names", &names_key), UNIX_64("unix_names", &names_key)};

/* The calls that close descriptors of messages, and how many searches for
 * circles there were (`circles`), under flight_lock. */
static struct unix_reaper *reapers;
static uint64_t search;

void unix_init(void)
{
    reapers = NULL;
    carriers = NULL;
    carried = 0;
}

/** Add `by`, which may be the unsigned form of -1, to the count `n` in one
 * step: the count it had. */
static unsigned int count_add(volatile unsigned int *n, unsigned int by)
{
    unsigned int old;

    do {
        old = *n;
    } while (arch_atomic_cmpxchg(n, old, old + by) != old);
    return old;
}

/** Add a reference to a socket that the caller has one of, or that is in a
 * bucket whose lock it holds. */
static void unix_get(struct unix_sock *s)
{
    (void)count_add(&s->refs, 1u);
}

/** The bucket of `sock_table` of the inode number `ino`. */
static struct unix_bucket *sock_bucket(uint32_t ino)
{
    return &sock_table[ino % UNIX_BUCKETS];
}

/** Put `s` in the bucket `b`, whose lock the caller holds, by its place `l`. */
static void link_add(struct unix_sock *s, struct unix_link *l, struct unix_bucket *b)
{
    l->at = b;
    l->next = b->head;
    l->pprev = &b->head;
    b->head = s;
}

/** Lock two sockets in address order, once for a self connection, with
 * interrupts off, as Linux's unix_state_double_lock (af_unix.c:1400-1412). */
static uint32_t state_pair(struct unix_sock *a, struct unix_sock *b)
{
    uint32_t flags = kirq_save();

    if (!b || a == b) {
        spin_lock(&a->state_lock);
    } else if ((uintptr_t)a < (uintptr_t)b) {
        spin_lock(&a->state_lock);
        spin_lock_nested(&b->state_lock, 1);
    } else {
        spin_lock(&b->state_lock);
        spin_lock_nested(&a->state_lock, 1);
    }
    return flags;
}

/** Release the state locks taken by state_pair and restore interrupts. */
static void state_unpair(struct unix_sock *a, struct unix_sock *b, uint32_t flags)
{
    if (b && a != b) {
        if ((uintptr_t)a < (uintptr_t)b) {
            spin_unlock(&b->state_lock);
            spin_unlock(&a->state_lock);
        } else {
            spin_unlock(&a->state_lock);
            spin_unlock(&b->state_lock);
        }
    } else {
        spin_unlock(&a->state_lock);
    }
    kirq_restore(flags);
}

/** Hold the current peer, or return NULL; the caller drops the reference. */
static struct unix_sock *peer_get(struct unix_sock *s)
{
    uint32_t flags = spin_lock_irqsave(&s->state_lock);
    struct unix_sock *p = s->peer;

    if (p) {
        unix_get(p);
    }
    spin_unlock_irqrestore(&s->state_lock, flags);
    return p;
}

/** The Unix socket whose descriptor `e`, a copy in flight, is, or NULL. */
static struct unix_sock *socket_in(const fd_entry_t *e)
{
    return e->ops == &unix_ops ? (struct unix_sock *)e->priv : NULL;
}

/** Enter the flight `f` of a message that goes on the queue of `s`, or on
 * that of a connection which waits on the listener `s`, with what the search
 * for circles reads. The caller holds that queue's lock and flight_lock. */
static void flight_on(struct unix_flight *f, struct unix_sock *s)
{
    uint32_t i;
    int carries = 0;

    for (i = 0; i < f->nfds; i++) {
        struct unix_sock *t = socket_in(&f->fds[i]);

        if (t) {
            t->inflight++;
            carried++;
            t->ofd = f->fds[i].ofd;
            carries = 1;
        }
    }
    if (!carries) {
        return;
    }
    if (!s->carries) {
        s->carry_next = carriers;
        s->carry_pprev = &carriers;
        if (carriers) {
            carriers->carry_pprev = &s->carry_next;
        }
        carriers = s;
    }
    f->at = s;
    f->at_next = s->carries;
    f->at_pprev = &s->carries;
    if (s->carries) {
        s->carries->at_pprev = &f->at_next;
    }
    s->carries = f;
}

/** Undo `flight_on` for a message that leaves its queue, or whose
 * descriptors do; the caller holds flight_lock. */
static void flight_off(struct unix_flight *f)
{
    struct unix_sock *s = f->at;
    uint32_t i;

    if (!s) {
        return;
    }
    *f->at_pprev = f->at_next;
    if (f->at_next) {
        f->at_next->at_pprev = f->at_pprev;
    }
    f->at = NULL;
    if (!s->carries) {
        *s->carry_pprev = s->carry_next;
        if (s->carry_next) {
            s->carry_next->carry_pprev = s->carry_pprev;
        }
    }
    for (i = 0; i < f->nfds; i++) {
        struct unix_sock *t = socket_in(&f->fds[i]);

        if (t) {
            t->inflight--;
            carried--;
        }
    }
}

/** Move the descriptors in flight `from` has to `to`, which has none; the
 * caller holds flight_lock. */
static void flight_move(struct unix_flight *from, struct unix_flight *to)
{
    flight_off(from);
    to->nfds = from->nfds;
    to->fds = from->fds;
    from->nfds = 0;
    from->fds = NULL;
}

/** The caller's descriptor table. */
static fd_table_t *table(void)
{
    return current_proc->fds;
}

/** The socket of the descriptor `e`. */
static struct unix_sock *sock_of(const fd_entry_t *e)
{
    return (struct unix_sock *)e->priv;
}

/** Whether a call on `e` with `flags` must not wait: MSG_DONTWAIT, or
 * O_NONBLOCK on the description. */
static int nonblocking(const fd_entry_t *e, int flags)
{
    return (flags & MSG_DONTWAIT) || (e->ofd && (e->ofd->status_flags & OFD_NONBLOCK));
}

int unix_inode_used(uint32_t ino)
{
    struct unix_bucket *b = sock_bucket(ino);
    const struct unix_sock *s;
    uint32_t flags = spin_lock_irqsave(&b->lock);

    for (s = b->head; s && s->inode != ino; s = s->all.next) {
    }
    spin_unlock_irqrestore(&b->lock, flags);
    return s != NULL;
}

int unix_count(void)
{
    return (int)sock_count;
}

/** The row of `s`, which is in the bucket whose lock the caller holds, into
 * `*row`. */
static void row_of(struct unix_sock *s, struct unix_row *row)
{
    struct unix_sock *peer;

    spin_lock(&s->state_lock);
    row->refs = s->refs;
    row->type = s->type;
    row->listening = s->state == US_LISTENING;
    row->connected = s->state == US_CONNECTED;
    row->inode = s->inode;
    row->uid = s->uid;
    peer = s->peer;
    row->peer = peer && !peer->closed ? peer->inode : 0;
    spin_lock(&s->queue_lock);
    row->rqueue = s->state == US_LISTENING ? s->acc_len : s->rq_bytes;
    spin_unlock(&s->queue_lock);
    row->wqueue = 0;
    if (s->state == US_LISTENING) {
        row->wqueue = (uint32_t)s->backlog;
    } else if (peer) {
        spin_lock(&peer->queue_lock);
        row->wqueue = peer->rq_bytes;
        spin_unlock(&peer->queue_lock);
    }
    row->name_len = s->name.len;
    k_memcpy(row->path, s->name.path, s->name.len);
    row->path[s->name.len] = '\0';
    spin_unlock(&s->state_lock);
}

int unix_snapshot(struct unix_row **rows)
{
    struct unix_sock *s;
    struct unix_row *out;
    int n = 0, room = unix_count();
    uint32_t i, flags;

    *rows = NULL;
    if (room == 0) {
        return 0;
    }
    out = kmalloc(sizeof(*out) * (size_t)room);
    if (!out) {
        return -1;
    }
    for (i = 0; i < UNIX_BUCKETS && n < room; i++) {
        flags = spin_lock_irqsave(&sock_table[i].lock);
        for (s = sock_table[i].head; s && n < room; s = s->all.next) {
            if (s->ns == proc_netns(current_proc)) {
                row_of(s, &out[n++]);
            }
        }
        spin_unlock_irqrestore(&sock_table[i].lock, flags);
    }
    *rows = out;
    return n;
}

int unix_is_stream(const fd_entry_t *e)
{
    return sock_of(e)->type == SOCK_STREAM;
}

uint32_t unix_inode(const fd_entry_t *e)
{
    return sock_of(e)->inode;
}

/** A new unconnected socket of `type`, the caller's, in `sock_table` with
 * the descriptors' reference; NULL when the heap has no room. */
static struct unix_sock *unix_alloc(int type)
{
    struct unix_sock *s = kzalloc(sizeof(*s));
    struct unix_bucket *b;
    uint32_t flags;

    if (!s) {
        return NULL;
    }
    s->refs = 1;
    s->type = type;
    s->ns = proc_netns(current_proc);
    s->state = US_UNCONNECTED;
    s->inode = socket_inode_next();
    s->uid = current_fsuid(); /* as Linux owns a socket's inode */
    s->sndbuf = UNIX_BUF;
    s->rcvbuf = UNIX_BUF;
    wait_queue_init(&s->wq);
    wait_queue_init(&s->room);
    s->full.func = full_wake;
    spin_lock_init(&s->state_lock, "unix_state");
    spin_lock_init(&s->queue_lock, "unix_queue");
    mutex_init(&s->bindlock, "unix_bind");
    mutex_init(&s->iolock, "unix_io");
    b = sock_bucket(s->inode);
    flags = spin_lock_irqsave(&b->lock);
    if (b->head) {
        b->head->all.pprev = &s->all.next;
    }
    link_add(s, &s->all, b);
    spin_unlock_irqrestore(&b->lock, flags);
    (void)count_add(&sock_count, 1u);
    return s;
}

/** The caller's credentials into `c`: the effective ids SO_PEERCRED
 * reports, or the real ids a message has unless the sender gives others. */
static void own_cred(struct unix_cred *c, int effective)
{
    c->pid = current_proc->tgid;
    c->uid = effective ? current_proc->cred->euid : current_proc->cred->ruid;
    c->gid = effective ? current_proc->cred->egid : current_proc->cred->rgid;
}

/** The caller as the peer of a socket, with one reference, the caller's;
 * NULL when the heap has no room. Made before the sockets' locks are taken,
 * since it comes from the heap, as Linux's prepare_peercred
 * (net/unix/af_unix.c:756). */
static struct unix_peerid *peerid_new(void)
{
    struct unix_peerid *id = kmalloc(sizeof(*id));

    if (id) {
        id->refs = 1;
        own_cred(&id->cred, 1);
        pidfd_ref_self(&id->proc);
    }
    return id;
}

/** One more reference to `id`, which something keeps already, or NULL for
 * NULL. Any context. */
static struct unix_peerid *peerid_get(struct unix_peerid *id)
{
    if (id) {
        (void)count_add(&id->refs, 1u);
    }
    return id;
}

/** Drop a reference to `id`, unless it is NULL; the last lets the process
 * go. Process context, with no spinlock held. */
static void peerid_put(struct unix_peerid *id)
{
    if (id && count_add(&id->refs, ~0u) == 1) {
        pidfd_ref_put(&id->proc);
        kfree(id);
    }
}

/** Credentials of kernel ids as the current process sees them in its user
 * and PID namespaces, under no lock: a pid is looked up under RCU, and the
 * map of a namespace's ids stays as its one write made it. */
static struct unix_cred cred_seen(struct unix_cred c)
{
    c.pid = pid_seen(c.pid);
    c.uid = uid_seen(c.uid);
    c.gid = gid_seen(c.gid);
    return c;
}

/** The credentials of the peer of `s` into `*c`: 1, or 0 with `*c` as it is
 * when `s` has none. The caller holds the socket's state lock. */
static int peercred_of(const struct unix_sock *s, struct unix_cred *c)
{
    if (!s->peerid) {
        return 0;
    }
    *c = s->peerid->cred;
    return 1;
}

/** What SO_PEERCRED gives for the credentials `c`: with a `peer`, `c` as the
 * caller sees them (cred_seen); with none, `c` as it is, pid 0 and ids -1,
 * which Linux's cred_to_ucred leaves untranslated (net/core/sock.c:1666), so
 * that a user namespace does not make them the overflow ids. */
static struct unix_cred peercred_seen(struct unix_cred c, int peer)
{
    return peer ? cred_seen(c) : c;
}

/** Take the references a descriptor in a table holds, for the copy `e` of
 * it that goes in flight; `flight_drop` drops them as a close would. */
static void flight_hold(fd_entry_t *e)
{
    fd_ofd_ref(e->ofd);
    if (e->type == FD_TYPE_SOCKET) {
        socket_ref(e->sock);
    }
}

/**
 * Close the last of the descriptors in flight `f` has, as a close of it in a
 * table would. It is closed from a copy, taken from its place first, since the
 * close can sleep.
 */
static void flight_drop(struct unix_flight *f)
{
    fd_entry_t e;
    uint32_t flags = spin_lock_irqsave(&flight_lock);

    e = f->fds[--f->nfds];
    spin_unlock_irqrestore(&flight_lock, flags);
    fd_release_backing(&e);
}

/** Close the descriptors in flight `f` has, and forget them. */
static void flight_empty(struct unix_flight *f)
{
    fd_entry_t *fds;
    uint32_t flags;

    while (f->nfds) {
        flight_drop(f);
    }
    flags = spin_lock_irqsave(&flight_lock);
    fds = f->fds;
    f->fds = NULL;
    spin_unlock_irqrestore(&flight_lock, flags);
    kfree(fds);
}

/** The pages that the data of a message of `len` bytes fills. */
static uint32_t msg_pages(uint32_t len)
{
    return (len + PAGE_SIZE - 1) / PAGE_SIZE;
}

/** Give back the memory of the message `m`, which has no descriptors and no
 * hold of its sender any more. Any context. */
static void msg_drop(struct unix_msg *m)
{
    uint32_t i, n = m->frames ? msg_pages(m->len) : 0;

    for (i = 0; i < n && m->frames[i]; i++) {
        free_frame(m->frames[i]);
    }
    kfree(m);
}

/** Whether a send whose request for memory was just refused asks again: once
 * it has waited for memory, when it was a frame that the reserve or a memory
 * group's limit refused or a run of pages that the heap did not have
 * (`mem_call_wait`, whose `since` this is), or has taken clean buffers back for
 * a longer run than that wait is for (`mem_heap_room`). 0 when no buffer is
 * left to take, when no process may be ended for the heap, when this one is
 * ending or once no frame was free for too long. It waits in a send that may
 * not wait for room in a queue too, as Linux's sock_alloc_send_pskb allocates
 * with GFP_KERNEL whatever the call's flags. With no spinlock held. May sleep.
 */
static int memory_wait(uint64_t *since)
{
    int again;

    if (current_proc->call_refused || current_proc->frame_refused) {
        again = mem_call_wait(since) != 0;
        current_proc->call_refused = 0;
        current_proc->frame_refused = 0;
        return again;
    }
    return mem_heap_room() != 0;
}

/** Forget what the running thread was refused so far, so that `memory_wait`
 * goes by the next request alone. */
static void refusals_forget(void)
{
    current_proc->call_refused = 0;
    current_proc->frame_refused = 0;
    current_proc->heap_refused = 0;
    current_proc->heap_tries = 0;
}

/** A message with room for `len` bytes in frames of their own and nothing
 * else set, or NULL (`memory_wait`). It keeps the frames it has while it waits
 * for the next, so that a group at its limit is seen to be full. */
static struct unix_msg *msg_in_frames(uint32_t len)
{
    uint32_t i, n = msg_pages(len);
    uint64_t since = 0;
    struct unix_msg *m;

    do {
        m = kzalloc(sizeof(*m) + n * sizeof(uintptr_t));
    } while (!m && memory_wait(&since));
    if (!m) {
        return NULL;
    }
    m->len = len;
    m->frames = (uintptr_t *)(m + 1);
    for (i = 0; i < n; i++) {
        do {
            m->frames[i] = alloc_user_frame();
        } while (!m->frames[i] && memory_wait(&since));
        if (!m->frames[i]) {
            msg_drop(m);
            return NULL;
        }
    }
    return m;
}

/**
 * A message with room for `len` bytes and nothing else set, for a send, which
 * reclaims first when memory is short (`mem_balance`); NULL when there is no
 * memory for it even after a wait (`memory_wait`). The data lies behind the
 * record, which one copy fills. Once less than one page in UNIX_HEAP_SHARE of
 * the heap's region is free, or the heap has no run for it, that of a message
 * past UNIX_BLOCK goes into frames, a page to a copy, so that what waits on
 * sockets takes memory and leaves the heap's addresses, of which i686 has 256
 * MiB whatever its memory, to the rest of the kernel. With no spinlock held.
 * May sleep.
 */
static struct unix_msg *msg_alloc(uint32_t len)
{
    struct unix_msg *m = NULL;
    int small = sizeof(*m) + len <= UNIX_BLOCK;
    uint64_t since = 0;

    mem_balance();
    refusals_forget();
    if (small || kheap_lacks(UNIX_HEAP_SHARE) == 0) {
        do {
            m = kmalloc(sizeof(*m) + len);
        } while (!m && small && memory_wait(&since));
    }
    if (m) {
        k_memset(m, 0, sizeof(*m));
        m->len = len;
        m->data = (uint8_t *)(m + 1);
        return m;
    }
    if (small) {
        return NULL;
    }
    refusals_forget(); /* of the run that the frames stand in for */
    return msg_in_frames(len);
}

/** Whether every descriptor of the socket `s` is on a queue, by the count
 * of its description. The caller holds flight_lock. */
static int queued_only(const struct unix_sock *s)
{
    return s->inflight && *(const volatile uint32_t *)&s->ofd->refcount <= s->inflight;
}

/** Note that the search under way found the socket `s` alive, and put it on
 * the list `*work` of those whose messages it has yet to look at; nothing
 * when it was noted before, or when an earlier search took it: `found` has it
 * on the list of that one's call, and what it alone leads to is dead too. */
static void enliven(struct unix_sock *s, struct unix_sock **work)
{
    if (s->alive != search && !s->taken) {
        s->alive = search;
        s->found = *work;
        *work = s;
    }
}

/**
 * Search for the circles: the sockets whose every descriptor is in a message
 * that only a descriptor of another of them leads to, two that were sent
 * over each other and closed the least of them. No call can receive from
 * such a socket, so its messages keep it for good unless they are freed here.
 *
 * A socket is alive when it has a descriptor that is on no queue, in a table
 * or in the hands of a call, or when a message that a descriptor of a live one
 * leads to carries it. The search starts at the first kind and follows the
 * messages, each once, so it takes a time in proportion to the descriptors on
 * queues, as Linux's walk of the graph of them does (__unix_walk_scc,
 * net/unix/garbage.c:451 in 6.18). It is one hold of flight_lock, which the
 * caller has: no descriptor joins or leaves a queue meanwhile. A peek counts
 * the copies it makes without the lock, but its call keeps the receiver's own
 * descriptor until it has taken the lock, so what it copies is a live
 * socket's.
 *
 * Every socket of a circle carries one and is on queues alone. While none is
 * so, which a look at the few that carry one tells, there is nothing to
 * search, as Linux walks no graph that it knows to have no cycle
 * (garbage.c:614).
 *
 * Returns the ones of the circles that carry others, linked by `found`, each
 * with a reference, for the caller alone to end: a search beside this one
 * passes over them. They stay as they are, since nobody has a descriptor of
 * one to give away.
 */
static struct unix_sock *circles(void)
{
    struct unix_sock *work = NULL, *dead = NULL, *s;
    const struct unix_flight *f;
    uint32_t i;

    for (s = carriers; s && !queued_only(s); s = s->carry_next) {
    }
    if (!s) {
        return NULL;
    }
    search++;
    for (s = carriers; s; s = s->carry_next) {
        if (!queued_only(s)) {
            enliven(s, &work);
        }
    }
    while (work) {
        s = work;
        work = s->found;
        for (f = s->carries; f; f = f->at_next) {
            for (i = 0; i < f->nfds; i++) {
                struct unix_sock *t = socket_in(&f->fds[i]);

                if (t) {
                    enliven(t, &work);
                }
            }
        }
    }
    for (s = carriers; s; s = s->carry_next) {
        if (s->alive != search && !s->taken) {
            s->taken = 1;
            unix_get(s);
            s->found = dead;
            dead = s;
        }
    }
    return dead;
}

static void purge(struct unix_sock *s);
static void drop_embryos(struct unix_sock *s);
static void unix_put(struct unix_sock *s);

/** Give the call `r` the message `m` to close, which leaves its queue's
 * list, or with NULL a search for circles; the caller holds flight_lock. */
static void reaper_add(struct unix_reaper *r, struct unix_msg *m)
{
    if (!m) {
        r->search_due = 1;
        return;
    }
    flight_off(&m->flight);
    m->next = NULL;
    if (r->tail) {
        r->tail->next = m;
    } else {
        r->head = m;
    }
    r->tail = m;
}

/**
 * Close the descriptors of the message `m`, which is off its queue, and free
 * it, or with NULL search for circles, whose messages are then closed the
 * same way and take their sockets with them. May sleep.
 *
 * Closing a descriptor in flight can close an AF_UNIX socket, whose queue
 * can have the only descriptor of another, and so on down a chain as long
 * as its senders made it. Freeing each queue inside the close of the socket
 * before it would take kernel stack for every socket in the chain, so the
 * thread's outermost call alone closes, one descriptor at a time, while the
 * closes it makes leave their messages and their searches to it, as Linux's
 * fput leaves each close to the end of its thread's call (fs/file_table.c).
 * Each thread has its own, so that none waits for another's closes or does
 * them, and a close returns once what was on its queue is closed.
 */
static void reap(struct unix_msg *m)
{
    struct unix_reaper mine, *r, **at;
    struct unix_sock *dead, *s;
    uint32_t flags = spin_lock_irqsave(&flight_lock);

    for (r = reapers; r && r->who != current_proc; r = r->next) {
    }
    if (!r) {
        k_memset(&mine, 0, sizeof(mine));
        mine.who = current_proc;
        mine.next = reapers;
        reapers = &mine;
    }
    reaper_add(r ? r : &mine, m);
    if (r) {
        spin_unlock_irqrestore(&flight_lock, flags);
        return;
    }
    while (mine.head || mine.search_due) {
        m = mine.head;
        if (!m) {
            mine.search_due = 0;
            dead = circles();
            spin_unlock_irqrestore(&flight_lock, flags);
            while (dead) {
                s = dead;
                dead = s->found;
                drop_embryos(s);
                purge(s);
                unix_put(s);
            }
        } else if (m->flight.nfds) {
            spin_unlock_irqrestore(&flight_lock, flags);
            flight_drop(&m->flight);
        } else {
            mine.head = m->next;
            if (!mine.head) {
                mine.tail = NULL;
            }
            spin_unlock_irqrestore(&flight_lock, flags);
            kfree(m->flight.fds);
            msg_drop(m);
        }
        flags = spin_lock_irqsave(&flight_lock);
    }
    for (at = &reapers; *at != &mine; at = &(*at)->next) {
    }
    *at = mine.next;
    spin_unlock_irqrestore(&flight_lock, flags);
}

/** Have the circles searched for, at the end of a socket as Linux does
 * (af_unix.c:747 in 6.18): the last descriptor that led to one from outside
 * may have gone since the last search. No queue has a Unix socket most of the
 * time, which is read without the lock. No spinlock is held; may sleep. */
static void reap_circles(void)
{
    if (carriers) {
        reap(NULL);
    }
}

/**
 * Tell the pollers of the sender of the datagram `m`, which is being freed,
 * of room, and put the sender; nothing for a message of another type. Linux
 * charges a datagram to its sender's buffer, and its `sock_wfree` calls
 * `unix_write_space` when the message is freed, whether it was received,
 * dropped with its queue or refused by a full one (af_unix.c:597-613 in
 * 6.18). So a sender that names its receiver, whom no queue knows, learns of
 * room at an edge-triggered epoll. It is told only while what it has on queues
 * is at most a quarter of its buffer, as by Linux's `unix_writable`: one that
 * filled a queue itself would otherwise have each refusal for an edge, and
 * send again at once. A thread asleep on the sender's queue waits for data,
 * and sleeps on. No spinlock is held.
 */
static void sender_put(struct unix_msg *m)
{
    struct unix_sock *s = m->sender;

    if (s) {
        m->sender = NULL;
        if (count_add(&s->sent, 0u - m->charge) - m->charge <= s->sndbuf / 4u) {
            wq_wake_pollers(&s->wq, WQ_ROOM);
        }
        unix_put(s);
    }
}

/**
 * Free the message `m`, which is off its queue, with its hold of its sender
 * (`sender_put`), and close the descriptors sent with it (`reap`). A message
 * that never had any, or whose descriptors a receive took, is freed at once.
 */
static void msg_free(struct unix_msg *m)
{
    sender_put(m);
    if (m->flight.fds) {
        reap(m);
    } else {
        msg_drop(m);
    }
}

/** Whether `s`'s receive queue is full: at `rcvbuf` bytes charged, or for
 * a datagram or sequenced-packet socket at more than UNIX_DGRAM_QLEN messages
 * as well. */
static int queue_full(const struct unix_sock *s)
{
    if (s->type == SOCK_STREAM) {
        return s->rq_charge >= s->rcvbuf;
    }
    return s->rq_count > UNIX_DGRAM_QLEN || s->rq_charge >= s->rcvbuf;
}

/** Append `m`, with its descriptors attached, to `s`'s receive queue,
 * charging it, and the sender of a datagram, its record, bytes and descriptor
 * array. queue_lock is held; the caller wakes data waiters once it releases
 * the socket locks. */
static void enqueue(struct unix_sock *s, struct unix_msg *m)
{
    m->charge = (uint32_t)sizeof(*m) + m->len + m->flight.nfds * (uint32_t)sizeof(fd_entry_t);
    m->next = NULL;
    if (s->rq_tail) {
        s->rq_tail->next = m;
    } else {
        s->rq_head = m;
    }
    s->rq_tail = m;
    s->rq_bytes += m->len;
    s->rq_charge += m->charge;
    s->rq_count++;
    if (m->sender) {
        (void)count_add(&m->sender->sent, m->charge);
    }
}

/**
 * Wake whoever waits for room in `s`'s queue. For a datagram socket those
 * are on `room`: the senders, and the sockets connected to it whose poll
 * found the queue full, as Linux's __unix_dgram_recvmsg wakes `peer_wait`
 * (af_unix.c:2644-2647 in 6.18). A stream or sequenced-packet socket has one
 * peer, which state_lock pins: its senders sleep on `s`'s own queue, where
 * the room changes none of `s`'s own events, and its pollers on its own,
 * where it is room to write.
 */
static void wake_writers(struct unix_sock *s)
{
    uint32_t flags;

    if (s->type == SOCK_DGRAM) {
        wq_wake(&s->room, WQ_ROOM);
        return;
    }
    wq_wake(&s->wq, 0);
    flags = spin_lock_irqsave(&s->state_lock);
    if (s->peer) {
        wq_wake(&s->peer->wq, WQ_ROOM);
    }
    spin_unlock_irqrestore(&s->state_lock, flags);
}

/** The wake of a socket's `full`, under the lock of its peer's `room`: the
 * pollers of the socket are woken once for each call that asked, as Linux's
 * unix_dgram_peer_wake_relay takes its record off after one
 * (af_unix.c:499-517 in 6.18). */
static int full_wake(struct wq_waiter *w, uint32_t kinds, unsigned int nest, uint64_t *cpus)
{
    struct unix_sock *s = (struct unix_sock *)((char *)w - (char *)&((struct unix_sock *)0)->full);

    if (s->full_due) {
        s->full_due = 0;
        wq_wake_nested(&s->wq, kinds, nest + 1u, cpus);
    }
    return 0;
}

/** Have the next room in the queue of `p`, the peer of the datagram socket
 * `s`, wake the pollers of `s`. The caller holds `s`'s state lock. Either it
 * still has the hold of that queue's lock in which it found the queue full,
 * so that the room comes after this; or it looks at the queue again after
 * this, under that lock, whose take is a full barrier: then the look sees the
 * room, or the receive that makes it finds the record and `full_due`. */
static void full_join(struct unix_sock *s, struct unix_sock *p)
{
    s->full_due = 1;
    if (!s->full.wq) {
        wq_entry_add(&p->room, &s->full);
    }
}

/** Take `s`'s record off the `room` of the peer it is leaving, whose
 * reference is put after; the caller holds `s`'s state lock. */
static void full_leave(struct unix_sock *s)
{
    if (s->full.wq) {
        wq_entry_remove(&s->full);
    }
}

/** Take the head message off `s`'s queue, with whatever of it was not
 * read; queue_lock is held. The caller frees it and wakes writers with
 * no socket spinlock held. */
static struct unix_msg *dequeue(struct unix_sock *s)
{
    struct unix_msg *m = s->rq_head;

    s->rq_head = m->next;
    if (!s->rq_head) {
        s->rq_tail = NULL;
    }
    s->rq_bytes -= m->len - m->off;
    s->rq_charge -= m->charge;
    s->rq_count--;
    m->next = NULL;
    return m;
}

/** Detach every message under queue_lock, then close its descriptors with
 * no socket lock held. The socket has ended, or is one of a circle
 * (`circles`), so no receive can be active. */
static void purge(struct unix_sock *s)
{
    struct unix_msg *head, *m;
    uint32_t flags = spin_lock_irqsave(&s->queue_lock);

    head = s->rq_head;
    s->rq_head = NULL;
    s->rq_tail = NULL;
    s->rq_bytes = 0;
    s->rq_charge = 0;
    s->rq_count = 0;
    spin_unlock_irqrestore(&s->queue_lock, flags);
    while (head) {
        m = head;
        head = m->next;
        msg_free(m);
    }
    wake_writers(s);
}

/** Drop a reference to `s`; the last frees it. `unix_release` has ended it
 * by then, so it is in no table and nothing is on its queue. No socket
 * spinlock is held. */
static void unix_put(struct unix_sock *s)
{
    if (count_add(&s->refs, ~0u) == 1) {
        peerid_put(s->peerid);
        kfree(s);
    }
}

/** Take `s` out of the tables, so that no search finds it from now on: an
 * abstract name is free at once, and the socket file of a path stays until it
 * is removed, as in Linux. No bind of `s` is under way. */
static void unlist(struct unix_sock *s)
{
    struct unix_bucket *b = s->named.at;
    uint32_t flags;

    if (b) {
        flags = spin_lock_irqsave(&b->lock);
        *s->named.pprev = s->named.next;
        if (s->named.next) {
            s->named.next->named.pprev = s->named.pprev;
        }
        spin_unlock_irqrestore(&b->lock, flags);
    }
    b = s->all.at;
    flags = spin_lock_irqsave(&b->lock);
    *s->all.pprev = s->all.next;
    if (s->all.next) {
        s->all.next->all.pprev = s->all.pprev;
    }
    spin_unlock_irqrestore(&b->lock, flags);
    (void)count_add(&sock_count, ~0u);
}

static void unix_release(struct unix_sock *s, int embryo);

/** End a listener's queued connections, never accepted, as if closed. */
static void drop_embryos(struct unix_sock *s)
{
    struct unix_sock *c, *head;
    uint32_t flags = spin_lock_irqsave(&s->state_lock);

    head = s->acc_head;
    s->acc_head = NULL;
    s->acc_tail = NULL;
    s->acc_len = 0;
    spin_unlock_irqrestore(&s->state_lock, flags);
    while (head) {
        c = head;
        head = c->acc_next;
        c->acc_next = NULL;
        unix_release(c, 1);
    }
}

/**
 * The end of the descriptors' side of `s`, at its last close, with `embryo`
 * of a connection never accepted, or by a call that made `s` and fails.
 *
 * The socket leaves the tables first (`struct unix_sock`). A connected peer
 * sees the end of input; unread data, or a connection that was never
 * accepted, gives it ECONNRESET as well, as in Linux. The queue is dropped
 * now, and takes nothing more, since a send judges `closed` in the hold that
 * queues its message, so the descriptors in flight on it are closed now. The
 * reference the descriptors' side had is put last, so the record outlives
 * whatever those closes do.
 */
static void unix_release(struct unix_sock *s, int embryo)
{
    struct unix_sock *peer;
    struct vfs_ref ref;
    int reset, bound_fs;
    uint32_t flags;

    unlist(s);
    flags = spin_lock_irqsave(&s->state_lock);
    s->closed = 1;
    s->shut = SHUT_BOTH;
    peer = s->peer;
    s->peer = NULL;
    full_leave(s);
    bound_fs = s->bound_fs;
    ref = s->fs_ref;
    s->bound_fs = 0;
    s->bound = 0;
    spin_lock(&s->queue_lock);
    reset = s->rq_head != NULL || embryo;
    s->listener = NULL;
    spin_unlock(&s->queue_lock);
    spin_unlock_irqrestore(&s->state_lock, flags);
    if (bound_fs) {
        fs_socket_unbind(&ref);
    }
    drop_embryos(s);
    if (peer) {
        flags = spin_lock_irqsave(&peer->state_lock);
        if (s->type != SOCK_DGRAM && peer->peer == s) {
            peer->shut = SHUT_BOTH;
            if (reset) {
                peer->err = ECONNRESET;
            }
        }
        spin_unlock_irqrestore(&peer->state_lock, flags);
        wq_wake(&peer->wq, WQ_ALL | WQ_TELL(s->type != SOCK_DGRAM ? WQ_HANGUP : 0));
        unix_put(peer);
    }
    wq_wake_all(&s->wq);
    purge(s);
    unix_put(s);
    reap_circles();
}

/** A socket call's time limit, taken once at the call's start as Linux's
 * sock_rcvtimeo and sock_sndtimeo take it: the socket's limit `ticks`, or
 * none to wait when the call does not block. The caller holds the socket's
 * state lock, which keeps the 64-bit limit whole. 0 is no limit,
 * UNIX_TIMEO_NOW none to wait. The lines of Linux cited beside each use are
 * of Linux 6.12, af_unix.c in net/unix and sock.c and datagram.c in
 * net/core. */
static uint64_t timeo_of(uint64_t ticks, int nonblock)
{
    return nonblock ? UNIX_TIMEO_NOW : ticks;
}

/* The wait of `unix_wait`: its condition, or the socket's time limit. */
struct timed_cond {
    wq_cond_fn cond;
    void *arg;
    uint64_t deadline;
    int timed;
};

/** The wait condition of `unix_wait`, `arg` its `struct timed_cond`: the
 * caller's condition holds, or the time limit has passed. */
static int timed_ready(void *arg)
{
    struct timed_cond *t = (struct timed_cond *)arg;

    return t->cond(t->arg) || (t->timed && tick_count() >= t->deadline);
}

/**
 * Wait on `wq` until `cond(arg)`, a signal, or the end of the time left to
 * the socket call, `*timeo`, which `timeo_of` took at the call's start, and
 * leave in `*timeo` the time still left, as Linux's schedule_timeout returns
 * it (kernel/time/timer.c:2621-2624). Only the time asleep here is spent, so
 * a copy or a wait for the receive lock between two waits of a call costs
 * the call none of its limit, as in Linux.
 *
 * Returns -EAGAIN at once when no time is left (UNIX_TIMEO_NOW), as each of
 * Linux's callers tests `!timeo` before its wait; -EINTR for a signal; and
 * 0 otherwise, after which the caller judges its state again and waits
 * again with the time left. A signal makes the call EINTR in every case
 * when it has a limit, and lets the dispatcher restart it when it has none,
 * as Linux's sock_intr_errno gives -ERESTARTSYS only for a wait with no
 * limit (include/net/sock.h:2542-2545).
 */
static int unix_wait(wait_queue_t *wq, wq_cond_fn cond, void *arg, uint64_t *timeo)
{
    struct timed_cond t;
    uint64_t now;
    int rc;

    if (*timeo == UNIX_TIMEO_NOW) {
        return -EAGAIN;
    }
    t.cond = cond;
    t.arg = arg;
    t.timed = *timeo != 0;
    t.deadline = 0;
    if (t.timed) {
        /* the tick under way is partial, so the wait ends a tick later */
        t.deadline = tick_count() + *timeo + 1u;
        current_proc->wakeup_tick = t.deadline;
    }
    rc = wq_wait_event_as(wq, timed_ready, &t, "unix_wait");
    if (t.timed) {
        current_proc->wakeup_tick = 0;
        now = tick_count();
        *timeo = now + 1u < t.deadline ? t.deadline - 1u - now : UNIX_TIMEO_NOW;
    }
    if (rc < 0) {
        if (t.timed) {
            current_proc->restart_kind = RESTART_NONE;
        }
        return -EINTR;
    }
    return 0;
}

/**
 * Reserve the lowest free descriptor for a socket a call is making: 0 or
 * more, or `fd_alloc`'s -EMFILE for a full table or -ENOMEM for a heap with
 * no room.
 *
 * A reserved slot has no type yet, so no other thread sharing the table can
 * look it up, close it or duplicate over it. The call copies the number to
 * the caller, which may sleep in a page fault, and only then gives the slot
 * its socket with `publish`; a copy that fails frees the slot with
 * `fd_free`, and nothing else can have used it.
 */
static int reserve(void)
{
    return fd_alloc(table());
}

/** Give the reserved descriptor `fd` the socket `s`, which takes the
 * reference the caller had, with the creation `flags` SOCK_CLOEXEC and
 * SOCK_NONBLOCK. */
static void publish(int fd, struct unix_sock *s, int flags)
{
    fd_entry_t *e = fd_slot(table(), fd);

    e->sock = NULL;
    e->ops = &unix_ops;
    e->priv = s;
    e->flags = FD_FLAG_READ | FD_FLAG_WRITE;
    if (flags & SOCK_CLOEXEC) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    if (flags & SOCK_NONBLOCK) {
        e->ofd->status_flags |= OFD_NONBLOCK;
    }
    e->type = FD_TYPE_UNIX;
    fd_install(table(), fd);
}

/** Check the type `*type` and the protocol of a new socket: 0, or
 * `unix_socket`'s -ESOCKTNOSUPPORT or -EPROTONOSUPPORT. */
static int32_t check_type(int *type, int protocol)
{
    if (*type == SOCK_RAW) {
        *type = SOCK_DGRAM; /* as Linux takes it */
    }
    if (*type != SOCK_STREAM && *type != SOCK_DGRAM && *type != SOCK_SEQPACKET) {
        return -ESOCKTNOSUPPORT;
    }
    if (protocol != 0 && protocol != AF_UNIX) {
        return -EPROTONOSUPPORT;
    }
    return 0;
}

int32_t unix_socket(int type, int protocol, int flags)
{
    struct unix_sock *s;
    int32_t rc = check_type(&type, protocol);
    int fd;

    if (rc != 0) {
        return rc;
    }
    s = unix_alloc(type);
    if (!s) {
        return -ENOMEM;
    }
    fd = reserve();
    if (fd < 0) {
        unix_release(s, 0);
        return fd;
    }
    publish(fd, s, flags);
    return fd;
}

/** Join `a` and `b` as the two ends of one connection, each taking a
 * reference to the other. */
static void join(struct unix_sock *a, struct unix_sock *b)
{
    a->peer = b;
    unix_get(b);
    b->peer = a;
    unix_get(a);
    a->state = US_CONNECTED;
    b->state = US_CONNECTED;
}

/**
 * The two descriptors are reserved and their numbers copied to `sv` before
 * either is published, so a failed copy leaves nothing that another thread
 * could have used, and both sockets are released. Each socket's peer
 * credentials are the caller's.
 */
int32_t unix_socketpair(int type, int protocol, int flags, uintptr_t sv)
{
    struct unix_sock *a, *b;
    struct unix_peerid *id;
    int32_t rc = check_type(&type, protocol);
    int fds[2];

    if (rc != 0) {
        return rc;
    }
    a = unix_alloc(type);
    b = a ? unix_alloc(type) : NULL;
    id = b ? peerid_new() : NULL;
    if (!id) {
        if (b) {
            unix_release(b, 0);
        }
        if (a) {
            unix_release(a, 0);
        }
        return -ENOMEM;
    }
    {
        uint32_t saved = state_pair(a, b);

        join(a, b);
        a->peerid = id;
        b->peerid = peerid_get(id);
        state_unpair(a, b, saved);
    }
    fds[0] = reserve();
    fds[1] = fds[0] >= 0 ? reserve() : fds[0];
    rc = fds[1] < 0 ? fds[1] : 0;
    if (rc == 0 && copy_to_user((void __user *)sv, fds, sizeof(fds)) != 0) {
        rc = -EFAULT;
    }
    if (rc != 0) {
        if (fds[1] >= 0) {
            fd_free(table(), fds[1]);
        }
        if (fds[0] >= 0) {
            fd_free(table(), fds[0]);
        }
        unix_release(a, 0);
        unix_release(b, 0);
        return rc;
    }
    publish(fds[0], a, flags);
    publish(fds[1], b, flags);
    return 0;
}

/**
 * Copy a sockaddr_un from the caller into `n`. An address of the family
 * alone gives an empty name; a path ends at its first NUL or at the end of
 * the address. EINVAL for a length or a family that is not AF_UNIX's,
 * EFAULT for an address it cannot read.
 */
static int32_t get_name(uintptr_t addr, uint32_t addrlen, struct unix_name *n)
{
    uint8_t sa[SUN_PATH_OFF + UNIX_PATH_MAX];
    uint32_t i;

    if (addrlen < SUN_PATH_OFF || addrlen > sizeof(sa)) {
        return -EINVAL;
    }
    if (copy_from_user(sa, (const void __user *)addr, addrlen) != 0) {
        return -EFAULT;
    }
    if ((sa[0] | (sa[1] << 8)) != AF_UNIX) {
        return -EINVAL;
    }
    k_memset(n, 0, sizeof(*n));
    n->len = addrlen - SUN_PATH_OFF;
    k_memcpy(n->path, sa + SUN_PATH_OFF, n->len);
    if (n->len > 0 && n->path[0] != '\0') {
        for (i = 0; i < n->len && n->path[i] != '\0'; i++) {
        }
        n->len = i;
    }
    return 0;
}

/** Whether `n` is a name in the abstract namespace. */
static int abstract(const struct unix_name *n)
{
    return n->len > 0 && n->path[0] == '\0';
}

/** Whether `a` and `b` are the same name. */
static int same_name(const struct unix_name *a, const struct unix_name *b)
{
    uint32_t i;

    if (a->len != b->len) {
        return 0;
    }
    for (i = 0; i < a->len && a->path[i] == b->path[i]; i++) {
    }
    return i == a->len;
}

/** The length of the sockaddr_un a name is reported in: the family alone
 * for no name, and a path with its NUL. */
static uint32_t name_addrlen(const struct unix_name *n)
{
    if (n->len == 0) {
        return SUN_PATH_OFF;
    }
    return SUN_PATH_OFF + n->len + (abstract(n) ? 0u : 1u);
}

/**
 * Report a name through the caller's address and length: as much of the
 * address as the caller's length has room for, and the true length. A
 * receive, with `sender` set, reports a sender with no name as a length of
 * 0. Returns 0, -EINVAL for a negative length, or -EFAULT.
 */
static int32_t put_name(uintptr_t addr, uintptr_t lenp, const struct unix_name *n, int sender)
{
    uint8_t sa[SUN_PATH_OFF + UNIX_PATH_MAX + 1];
    uint32_t full = (sender && n->len == 0) ? 0u : name_addrlen(n);
    int32_t given;

    if (copy_from_user(&given, (const void __user *)lenp, sizeof(given)) != 0) {
        return -EFAULT;
    }
    if (given < 0) {
        return -EINVAL;
    }
    k_memset(sa, 0, sizeof(sa));
    sa[0] = AF_UNIX;
    k_memcpy(sa + SUN_PATH_OFF, n->path, n->len);
    if (addr && given > 0 && full > 0 &&
        copy_to_user((void __user *)addr, sa, (uint32_t)given < full ? (uint32_t)given : full) !=
            0) {
        return -EFAULT;
    }
    if (copy_to_user((void __user *)lenp, &full, sizeof(full)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/** The bucket of `name_table` of the abstract name `n` of a socket of
 * `type`, as Linux hashes both (af_unix.c:215-226 in 6.18). */
static struct unix_bucket *name_bucket(const struct unix_name *n, int type)
{
    uint32_t i, hash = (uint32_t)type;

    for (i = 0; i < n->len; i++) {
        hash = hash * 31u + (uint8_t)n->path[i];
    }
    return &name_table[(hash ^ (hash >> 8) ^ (hash >> 16)) % UNIX_BUCKETS];
}

/** The socket of `type` in the namespace `ns` that is bound to the abstract
 * name `n`, whose bucket is `b`, or NULL. The caller holds the lock of `b`. */
static struct unix_sock *find_abstract(const struct unix_bucket *b, const struct unix_name *n,
                                       int type, const struct netns *ns)
{
    struct unix_sock *s;

    for (s = b->head; s; s = s->named.next) {
        if (!s->bound_fs && s->type == type && s->ns == ns && same_name(&s->name, n)) {
            break;
        }
    }
    return s;
}

/** The bucket of `name_table` of the socket file `id`, a number that may be a
 * record's address, whose lowest bits say nothing. */
static struct unix_bucket *file_bucket(uint64_t id)
{
    uint32_t low = (uint32_t)id;

    return &name_table[(low ^ (low >> 8) ^ (low >> 16)) % UNIX_BUCKETS];
}

/** The socket bound to the socket file `id` (`fs_socket_bind`) on the mount
 * `mnt`, whatever its type, with a reference the caller puts, or NULL. The
 * caller holds the file, whose number and mount then are no other's. */
static struct unix_sock *find_file(const struct vfs_mount *mnt, uint64_t id)
{
    struct unix_bucket *b = file_bucket(id);
    struct unix_sock *s;
    uint32_t flags = spin_lock_irqsave(&b->lock);

    for (s = b->head; s; s = s->named.next) {
        if (s->bound_fs && s->fs_id == id && vfs_mount_base(s->fs_ref.mnt) == vfs_mount_base(mnt)) {
            unix_get(s);
            break;
        }
    }
    spin_unlock_irqrestore(&b->lock, flags);
    return s;
}

/**
 * The live socket bound to `n`, with a reference the caller puts, or NULL
 * with the reason in `*err`. An abstract name is found among the sockets of
 * `type` of the caller's network namespace, as in Linux; a path is found
 * through its socket file, of any type. The socket may be closed by the time
 * the caller takes its state lock; the caller then puts it and looks again.
 */
static struct unix_sock *lookup(const struct unix_name *n, int type, int32_t *err)
{
    struct unix_sock *s;

    *err = -ECONNREFUSED;
    if (abstract(n)) {
        struct unix_bucket *b = name_bucket(n, type);
        uint32_t flags = spin_lock_irqsave(&b->lock);

        s = find_abstract(b, n, type, proc_netns(current_proc));
        if (s) {
            unix_get(s);
        }
        spin_unlock_irqrestore(&b->lock, flags);
    } else {
        struct vfs_ref file;
        uint64_t id;
        int32_t rc;

        s = NULL;
        rc = fs_socket_lookup(n->path, &file, &id);
        if (rc == 0) {
            s = find_file(file.mnt, id);
            fs_socket_release(&file);
        } else {
            *err = rc;
        }
    }
    return s;
}

/** Give `s`, whose bind lock the caller holds, the name `n`, in the bucket
 * `b`, whose lock the caller holds too; with `file` the name is a path, whose
 * socket file is `file`, which `id` names (`fs_socket_bind`). */
static void name_set(struct unix_sock *s, const struct unix_name *n, struct unix_bucket *b,
                     const struct vfs_ref *file, uint64_t id)
{
    spin_lock(&s->state_lock);
    if (file) {
        s->fs_ref = *file;
        s->fs_id = id;
        s->bound_fs = 1;
    }
    s->name = *n;
    s->bound = 1;
    spin_unlock(&s->state_lock);
    if (b->head) {
        b->head->named.pprev = &s->named.next;
    }
    link_add(s, &s->named, b);
}

/** Bind `s`, whose bind lock the caller holds, to the abstract name `n`: 0,
 * or -EADDRINUSE when another socket of its type and namespace has it. The
 * test and the binding are one hold of the bucket's lock. */
static int32_t bind_abstract(struct unix_sock *s, const struct unix_name *n)
{
    struct unix_bucket *b = name_bucket(n, s->type);
    uint32_t flags = spin_lock_irqsave(&b->lock);
    int32_t rc = find_abstract(b, n, s->type, s->ns) ? -EADDRINUSE : 0;

    if (rc == 0) {
        name_set(s, n, b, NULL, 0);
    }
    spin_unlock_irqrestore(&b->lock, flags);
    return rc;
}

/** Bind an unnamed socket, whose bind lock the caller holds, to a free
 * abstract name of five hex digits, as Linux's autobind does; -ENOSPC when
 * every one is taken. */
static int32_t autobind(struct unix_sock *s)
{
    static volatile unsigned int order;
    static const char hex[] = "0123456789abcdef";
    struct unix_name n;
    uint32_t tries, i, v;

    for (tries = 0; tries < 0x100000u; tries++) {
        v = count_add(&order, 1u) & 0xFFFFFu;
        k_memset(&n, 0, sizeof(n));
        n.len = 6;
        for (i = 0; i < 5; i++) {
            n.path[5 - i] = hex[(v >> (4 * i)) & 15u];
        }
        if (bind_abstract(s, &n) == 0) {
            return 0;
        }
    }
    return -ENOSPC;
}

/**
 * Take `s`'s bind lock: 0, or -EINTR when a signal ends the wait for it,
 * which the call returns and no handler restarts, as Linux returns the
 * -EINTR of mutex_lock_interruptible.
 *
 * A bind to a path holds it across the file system's sleeps, so that a
 * second bind, and the name a connect or a send gives a socket with
 * SO_PASSCRED, waits for the first to finish and then finds the socket
 * named, as Linux's bindlock has it.
 */
static int32_t bind_lock(struct unix_sock *s)
{
    int32_t rc = mutex_lock_interruptible(&s->bindlock);

    if (rc == -EINTR) {
        current_proc->restart_kind = RESTART_NONE; /* EINTR, af_unix.c:1201 */
    }
    return rc;
}

/** Let go of `s`'s bind lock and wake its waiters. */
static void bind_unlock(struct unix_sock *s)
{
    mutex_unlock(&s->bindlock);
}

/**
 * Take `s`'s receive lock, which a receive holds from choosing a message to
 * consuming it, as Linux holds its iolock.
 *
 * The copy to the caller's buffers can sleep in a page fault, even for pages
 * made present before it, since another thread sharing the address space
 * can unmap one. The message must stay while the copy sleeps, so another
 * receiver, and a connect that drops the queue, wait for the lock. The wait
 * is the length of one copy, and a signal does not end it.
 */
static void recv_lock(struct unix_sock *s)
{
    mutex_lock(&s->iolock);
}

/** Let go of `s`'s receive lock and wake its waiters. */
static void recv_unlock(struct unix_sock *s)
{
    mutex_unlock(&s->iolock);
}

/** Give a socket with SO_PASSCRED and no name the automatic one, before a
 * connect or a send, as Linux does; 0, or the error of `bind_lock` or
 * `autobind`. */
static int32_t passcred_name(struct unix_sock *s)
{
    uint32_t flags = spin_lock_irqsave(&s->state_lock);
    int needed = s->passcred && !s->bound;
    int32_t rc;

    spin_unlock_irqrestore(&s->state_lock, flags);
    if (!needed) {
        return 0;
    }
    rc = bind_lock(s);
    if (rc == 0) {
        rc = s->bound ? 0 : autobind(s);
        bind_unlock(s);
    }
    return rc;
}

/** Bind the socket `s`, whose bind lock the caller holds, to the name `n`:
 * 0, or `unix_bind`'s errors but those of the address and the lock. */
static int32_t bind_name(struct unix_sock *s, const struct unix_name *n)
{
    struct unix_bucket *b;
    struct vfs_ref ref;
    uint32_t flags;
    uint64_t id;
    int32_t rc;

    if (s->bound || s->closed) {
        return -EINVAL;
    }
    if (n->len == 0) {
        return autobind(s);
    }
    if (abstract(n)) {
        return bind_abstract(s, n);
    }
    rc = fs_socket_bind(n->path, 0777u & ~current_proc->fs->umask, &ref, &id);
    if (rc != 0) {
        return rc;
    }
    b = file_bucket(id);
    flags = spin_lock_irqsave(&b->lock);
    name_set(s, n, b, &ref, id);
    spin_unlock_irqrestore(&b->lock, flags);
    return 0;
}

/**
 * The name is judged free and taken under the socket's bind lock
 * (`bind_lock`), and the socket file a path makes is recorded only once it
 * is made, so two binds of one socket cannot both succeed and lose the
 * first one's hold on its file and its mount.
 */
int32_t unix_bind(fd_entry_t *e, uintptr_t addr, uint32_t addrlen)
{
    struct unix_sock *s = sock_of(e);
    struct unix_name n;
    int32_t rc = get_name(addr, addrlen, &n);

    if (rc == 0) {
        rc = bind_lock(s);
    }
    if (rc == 0) {
        rc = bind_name(s, &n);
        bind_unlock(s);
    }
    return rc;
}

/** The connects waiting for room in the queue are woken, since a larger
 * backlog may have made room. */
int32_t unix_listen(fd_entry_t *e, int backlog)
{
    struct unix_sock *s = sock_of(e);
    struct unix_peerid *id, *old;
    uint32_t flags;
    int32_t rc = 0;

    if (s->type == SOCK_DGRAM) {
        return -EOPNOTSUPP;
    }
    old = id = peerid_new();
    if (!id) {
        return -ENOMEM;
    }
    flags = spin_lock_irqsave(&s->state_lock);
    if (s->state == US_CONNECTED || !s->bound) {
        rc = -EINVAL;
    } else {
        if (backlog < 0 || backlog > UNIX_SOMAXCONN) {
            backlog = UNIX_SOMAXCONN;
        }
        s->backlog = backlog;
        s->state = US_LISTENING;
        old = s->peerid;
        s->peerid = id;
    }
    spin_unlock_irqrestore(&s->state_lock, flags);
    peerid_put(old);
    wq_wake(&s->wq, WQ_ALL | WQ_TELL(0));
    return rc;
}

/** Whether a connect waiting for room on the listener `l` can stop: there
 * is room, or `l` takes connections no more. */
static int listener_has_room(void *arg)
{
    struct unix_sock *l = (struct unix_sock *)arg;
    uint32_t flags = spin_lock_irqsave(&l->state_lock);
    int ready = l->closed || l->state != US_LISTENING || (l->shut & SHUT_RCV) ||
                (int)l->acc_len <= l->backlog;

    spin_unlock_irqrestore(&l->state_lock, flags);
    return ready;
}

/** The live datagram socket bound to `to`, with a reference the caller
 * puts, or NULL with `lookup`'s reason in `*err`, or -EPROTOTYPE for a path
 * bound by a socket of another type. */
static struct unix_sock *dgram_target(const struct unix_name *to, int32_t *err)
{
    struct unix_sock *t = lookup(to, SOCK_DGRAM, err);

    if (t && t->type != SOCK_DGRAM) {
        unix_put(t);
        *err = -EPROTOTYPE;
        return NULL;
    }
    return t;
}

/**
 * Make `target` the peer of the datagram socket `s`, or with NULL leave `s`
 * with none, and take the reference the caller had: 0, or with `s` as it was
 * -EPERM for a target connected to another socket, as Linux's unix_may_send
 * has it, or -ECONNREFUSED for one that has closed.
 *
 * A socket that leaves its peer for another, or for none, drops the
 * messages it has queued, whoever sent them, as Linux's
 * unix_dgram_disconnected does; the receive lock keeps a receive's message
 * until its copy ends. The peer it leaves then gets ECONNRESET when it was
 * connected back, its end of a pair whose messages were lost. A poller of
 * `s` that waits for room in the old peer's queue is woken, since the new
 * one's may have it (af_unix.c:1606 in 6.18).
 */
static int32_t dgram_repeer(struct unix_sock *s, struct unix_sock *target)
{
    struct unix_sock *old;
    struct unix_msg *head = NULL, *m;
    uint32_t flags;
    int32_t rc = 0;
    int lost;

    recv_lock(s);
    flags = state_pair(s, target);
    if (target && target->closed) {
        rc = -ECONNREFUSED;
    } else if (target && target->peer && target->peer != s) {
        rc = -EPERM;
    }
    if (rc) {
        state_unpair(s, target, flags);
        recv_unlock(s);
        unix_put(target);
        return rc;
    }
    old = s->peer;
    s->peer = target;
    if (old && old != target) {
        full_leave(s);
        spin_lock(&s->queue_lock);
        head = s->rq_head;
        s->rq_head = NULL;
        s->rq_tail = NULL;
        s->rq_bytes = s->rq_charge = s->rq_count = 0;
        spin_unlock(&s->queue_lock);
    }
    state_unpair(s, target, flags);
    recv_unlock(s);
    if (old) {
        flags = spin_lock_irqsave(&old->state_lock);
        lost = head && !old->closed && old->peer == s;
        if (lost) {
            old->err = ECONNRESET;
        }
        spin_unlock_irqrestore(&old->state_lock, flags);
        wq_wake(&old->wq, WQ_ALL | WQ_TELL(lost ? WQ_ERROR : 0));
        unix_put(old);
        wq_wake(&s->wq, WQ_ROOM);
    }
    while (head) {
        m = head;
        head = m->next;
        msg_free(m);
    }
    wake_writers(s);
    return 0;
}

/**
 * connect(2) of a datagram socket: the target becomes the peer its sends
 * without a name go to, or with AF_UNSPEC it has none (`dgram_repeer`). A
 * target that closed after it was found is looked for again.
 */
static int32_t connect_dgram(struct unix_sock *s, uintptr_t addr, uint32_t addrlen)
{
    struct unix_name n;
    struct unix_sock *target;
    uint8_t family[2];
    int32_t rc;

    if (addrlen >= SUN_PATH_OFF &&
        copy_from_user(family, (const void __user *)addr, sizeof(family)) == 0 &&
        (family[0] | (family[1] << 8)) == AF_UNSPEC) {
        return dgram_repeer(s, NULL);
    }
    rc = get_name(addr, addrlen, &n);
    if (rc != 0) {
        return rc;
    }
    if (n.len == 0) {
        return -EINVAL;
    }
    rc = passcred_name(s);
    if (rc != 0) {
        return rc;
    }
    do {
        target = dgram_target(&n, &rc);
        if (!target) {
            return rc;
        }
        rc = dgram_repeer(s, target);
    } while (rc == -ECONNREFUSED); /* af_unix.c:1573-1577 */
    return rc;
}

/**
 * Why the stream or sequenced-packet socket `s` cannot connect to `target`
 * now, or 0 when it can. A listener shut down for reading is
 * ECONNREFUSED, as in Linux.
 */
static int32_t connect_refusal(const struct unix_sock *s, const struct unix_sock *target)
{
    if (s->state != US_UNCONNECTED) {
        return s->state == US_CONNECTED ? -EISCONN : -EINVAL;
    }
    if (target->type != s->type) {
        return -EPROTOTYPE;
    }
    if (target->state != US_LISTENING || (target->shut & SHUT_RCV)) {
        return -ECONNREFUSED;
    }
    return 0;
}

/**
 * Copying the address, finding a path's socket file and waiting for room in
 * the listener's queue can each sleep, and another thread may connect the
 * socket, or make it listen, while this one sleeps; so the state of both
 * sockets is judged after the last of them, and nothing between that and
 * the join can sleep.
 */
int32_t unix_connect(fd_entry_t *e, uintptr_t addr, uint32_t addrlen)
{
    struct unix_sock *s = sock_of(e);
    struct unix_sock *target, *c;
    struct unix_peerid *id;
    struct unix_name n;
    uint64_t timeo;
    uint32_t flags;
    int32_t rc;

    if (s->type == SOCK_DGRAM) {
        return connect_dgram(s, addr, addrlen);
    }
    rc = get_name(addr, addrlen, &n);
    if (rc != 0) {
        return rc;
    }
    if (n.len == 0) {
        return -EINVAL;
    }
    rc = passcred_name(s);
    if (rc != 0) {
        return rc;
    }
    flags = spin_lock_irqsave(&s->state_lock);
    timeo = timeo_of(s->sndtimeo, nonblocking(e, 0)); /* af_unix.c:1563 */
    spin_unlock_irqrestore(&s->state_lock, flags);
    c = unix_alloc(s->type);
    id = c ? peerid_new() : NULL;
    if (!id) {
        if (c) {
            unix_release(c, 0);
        }
        return -ENOMEM;
    }
    c->peerid = id;
    for (;;) {
        target = lookup(&n, s->type, &rc);
        if (!target) {
            break;
        }
        flags = state_pair(s, target);
        if (target->closed) { /* af_unix.c:1713-1717 */
            state_unpair(s, target, flags);
            unix_put(target);
            continue;
        }
        rc = connect_refusal(s, target);
        if (rc == 0 && (int)target->acc_len <= target->backlog) {
            spin_lock_nested(&c->state_lock, 2);
            c->uid = target->uid;
            c->name = target->name;
            c->passcred = target->passcred;
            c->listener = target;
            join(s, c);
            s->peerid = peerid_get(target->peerid);
            spin_unlock(&c->state_lock);
            if (target->acc_tail) {
                target->acc_tail->acc_next = c;
            } else {
                target->acc_head = c;
            }
            target->acc_tail = c;
            target->acc_len++;
            state_unpair(s, target, flags);
            wq_wake(&target->wq, WQ_DATA);
            unix_put(target);
            return 0;
        }
        state_unpair(s, target, flags);
        if (rc == 0) {
            rc =
                unix_wait(&target->wq, listener_has_room, target, &timeo); /* af_unix.c:1608-1617 */
        }
        unix_put(target);
        if (rc != 0) {
            break;
        }
    }
    unix_release(c, 0);
    return rc;
}

/** Let the connection `c`, which an accept took off its listener's queue,
 * lead to the messages on its own queue itself; the listener did till now. */
static void embryo_taken(struct unix_sock *c)
{
    struct unix_msg *m;
    uint32_t flags = spin_lock_irqsave(&c->queue_lock);

    c->listener = NULL;
    for (m = c->rq_head; m; m = m->next) {
        if (m->flight.at) {
            spin_lock(&flight_lock);
            flight_off(&m->flight);
            flight_on(&m->flight, c);
            spin_unlock(&flight_lock);
        }
    }
    spin_unlock_irqrestore(&c->queue_lock, flags);
}

/** Whether an accept waiting on the listener `l` can stop: a connection is
 * queued, or `l` takes connections no more. */
static int has_connection(void *arg)
{
    struct unix_sock *l = (struct unix_sock *)arg;
    uint32_t flags = spin_lock_irqsave(&l->state_lock);
    int ready = l->acc_head != NULL || l->state != US_LISTENING || (l->shut & SHUT_RCV);

    spin_unlock_irqrestore(&l->state_lock, flags);
    return ready;
}

/**
 * The descriptor is reserved before the connection is taken off the queue,
 * so a caller with none free leaves it queued, and published only after the
 * peer's name is copied out: a copy that fails frees the slot and ends the
 * connection as a close of it would, and no other thread can have used the
 * socket or freed the peer whose name is copied. An address with no length
 * pointer is such a failure, EFAULT, as in Linux. A listener shut down for
 * reading still hands out the connections queued before the shutdown, and
 * then fails with EINVAL, as Linux's does.
 */
int32_t unix_accept(fd_entry_t *e, uintptr_t addr, uintptr_t addrlen_ptr, int flags)
{
    struct unix_sock *s = sock_of(e), *c;
    struct unix_name n;
    uint64_t timeo;
    uint32_t saved;
    int32_t rc;
    int fd;

    if (s->type == SOCK_DGRAM) {
        return -EOPNOTSUPP;
    }
    if (flags & ~(SOCK_CLOEXEC | SOCK_NONBLOCK)) {
        return -EINVAL;
    }
    fd = reserve();
    if (fd < 0) {
        return fd;
    }
    saved = spin_lock_irqsave(&s->state_lock);
    timeo = timeo_of(s->rcvtimeo, nonblocking(e, 0)); /* datagram.c:293 */
    spin_unlock_irqrestore(&s->state_lock, saved);
    for (;;) {
        saved = spin_lock_irqsave(&s->state_lock);
        c = s->acc_head;
        if (c) {
            s->acc_head = c->acc_next;
            if (!s->acc_head) {
                s->acc_tail = NULL;
            }
            c->acc_next = NULL;
            s->acc_len--;
            spin_unlock_irqrestore(&s->state_lock, saved);
            break;
        }
        rc = s->state != US_LISTENING || (s->shut & SHUT_RCV) ? -EINVAL : 0;
        spin_unlock_irqrestore(&s->state_lock, saved);
        if (rc == 0) {
            rc = unix_wait(&s->wq, has_connection, s, &timeo); /* datagram.c:303-305 */
        }
        if (rc != 0) {
            fd_free(table(), fd);
            return rc;
        }
    }
    embryo_taken(c);
    wq_wake(&s->wq, 0);
    if (addr) {
        struct unix_sock *peer = peer_get(c);

        k_memset(&n, 0, sizeof(n));
        if (peer) {
            saved = spin_lock_irqsave(&peer->state_lock);
            n = peer->name;
            spin_unlock_irqrestore(&peer->state_lock, saved);
            unix_put(peer);
        }
        rc = put_name(addr, addrlen_ptr, &n, 0);
        if (rc != 0) {
            fd_free(table(), fd);
            unix_release(c, 0);
            return rc;
        }
    }
    publish(fd, c, flags);
    return fd;
}

int32_t unix_getname(fd_entry_t *e, uintptr_t addr, uintptr_t addrlen_ptr, int peer)
{
    struct unix_sock *s = sock_of(e), *p = peer ? peer_get(s) : NULL;
    struct unix_name n;
    uint32_t flags;

    if (peer && !p) {
        return -ENOTCONN;
    }
    flags = state_pair(s, p);
    n = p ? p->name : s->name;
    state_unpair(s, p, flags);
    if (p) {
        unix_put(p);
    }
    return put_name(addr, addrlen_ptr, &n, 0);
}

/**
 * A connection's other end has the matching direction shut too. Whoever
 * waits on either socket is woken, and so are the sockets connected to a
 * datagram socket `s`, whose sends to it now fail and which poll therefore
 * reports writable. The owner of the other end's O_ASYNC hears of a hangup when
 * both directions end, of input when the other end can read no more, and of
 * nothing otherwise, as from Linux's unix_shutdown.
 */
int32_t unix_shutdown(fd_entry_t *e, int how)
{
    struct unix_sock *s = sock_of(e), *p;
    uint32_t flags;
    int mode;

    if (how < 0 || how > 2) {
        return -EINVAL;
    }
    mode = how + 1;
    flags = spin_lock_irqsave(&s->state_lock);
    s->shut |= mode;
    p = s->type != SOCK_DGRAM ? s->peer : NULL;
    if (p) {
        unix_get(p);
    }
    spin_unlock_irqrestore(&s->state_lock, flags);
    if (p) {
        flags = spin_lock_irqsave(&p->state_lock);
        p->shut |= ((mode & SHUT_RCV) << 1) | ((mode & SHUT_SEND) >> 1);
        spin_unlock_irqrestore(&p->state_lock, flags);
        wq_wake(&p->wq, WQ_ALL | WQ_TELL(mode == SHUT_BOTH    ? WQ_HANGUP
                                         : (mode & SHUT_SEND) ? WQ_DATA
                                                              : 0));
        unix_put(p);
    }
    wq_wake(&s->wq, WQ_ALL | WQ_TELL(0));
    if (s->type == SOCK_DGRAM) {
        wake_writers(s);
    }
    return 0;
}

/** A time limit of SO_RCVTIMEO or SO_SNDTIMEO, seconds and microseconds,
 * in ticks into `*ticks`, 0 for none (`tick_span`), as Linux's
 * sock_set_timeout keeps it: negative seconds wait not at all
 * (UNIX_TIMEO_NOW). -EDOM for microseconds out of range. */
static int32_t timeval_ticks(const int64_t tv[2], uint64_t *ticks)
{
    if (tv[1] < 0 || tv[1] >= 1000000) {
        return -EDOM;
    }
    *ticks = tv[0] < 0 ? UNIX_TIMEO_NOW : tick_span(tv[0], (uint32_t)tv[1] * 1000u);
    return 0;
}

/** The seconds and microseconds of the time limit `ticks` into `tv`, 0 for
 * none or none to wait, as Linux's sock_get_timeout gives it. */
static void ticks_timeval(uint64_t ticks, int64_t tv[2])
{
    uint32_t rem = 0;

    tv[0] = 0;
    tv[1] = 0;
    if (ticks != UNIX_TIMEO_NOW && ticks != 0) {
        tv[0] = (int64_t)tick_div(ticks, TICK_HZ, &rem);
        tv[1] = (int64_t)rem * TICK_US;
    }
}

/** A buffer size set by SO_SNDBUF or SO_RCVBUF: twice the value asked, at
 * least 4608 and at most twice Linux's limit, as Linux keeps it. */
static uint32_t buf_size(int32_t v)
{
    if (v < 2304) {
        return 4608u;
    }
    if ((uint32_t)v > UNIX_BUF) {
        return UNIX_BUF * 2u;
    }
    return (uint32_t)v * 2u;
}

int32_t unix_setsockopt(fd_entry_t *e, int level, int name, uintptr_t val, uint32_t len)
{
    struct unix_sock *s = sock_of(e);
    int32_t v = 0, rc = 0;
    uint32_t saved;

    if (level != SOL_SOCKET) {
        return -ENOPROTOOPT;
    }
    if (name == SO_RCVTIMEO_OLD || name == SO_SNDTIMEO_OLD || name == SO_RCVTIMEO_NEW ||
        name == SO_SNDTIMEO_NEW) {
        int64_t tv[2];
        uint64_t ticks;
        int32_t err = sock_timeo_get(name, val, len, tv);

        if (err != 0) {
            return err;
        }
        if (timeval_ticks(tv, &ticks) != 0) {
            return -EDOM;
        }
        saved = spin_lock_irqsave(&s->state_lock);
        if (name == SO_RCVTIMEO_OLD || name == SO_RCVTIMEO_NEW) {
            s->rcvtimeo = ticks;
        } else {
            s->sndtimeo = ticks;
        }
        spin_unlock_irqrestore(&s->state_lock, saved);
        return 0;
    }
    if (name == SO_LINGER) {
        return len < 8 ? -EINVAL : 0;
    }
    if (len < sizeof(v)) {
        return -EINVAL;
    }
    if (copy_from_user(&v, (const void __user *)val, sizeof(v)) != 0) {
        return -EFAULT;
    }
    saved = spin_lock_irqsave(&s->state_lock);
    switch (name) {
    case SO_PASSCRED:
        s->passcred = v != 0;
        break;
    case SO_TIMESTAMP_OLD:
    case SO_TIMESTAMPNS_OLD:
    case SO_TIMESTAMP_NEW:
    case SO_TIMESTAMPNS_NEW:
        s->tstamp = sock_tstamp_set(s->tstamp, name, v);
        break;
    case SO_PRIORITY:
        if ((v < 0 || v > 6) && !proc_capable(current_proc, CAP_NET_ADMIN) &&
            !proc_capable(current_proc, CAP_NET_RAW)) {
            rc = -EPERM;
            break;
        }
        s->priority = v;
        break;
    case SO_SNDBUF:
    case SO_SNDBUFFORCE:
        s->sndbuf = buf_size(v);
        break;
    case SO_RCVBUF:
    case SO_RCVBUFFORCE:
        spin_lock(&s->queue_lock);
        s->rcvbuf = buf_size(v);
        spin_unlock(&s->queue_lock);
        break;
    case SO_REUSEADDR:
    case SO_KEEPALIVE:
    case SO_BROADCAST:
    case SO_RCVLOWAT:
    case SO_SNDLOWAT:
        break;
    default:
        rc = -ENOPROTOOPT;
        break;
    }
    spin_unlock_irqrestore(&s->state_lock, saved);
    if (name == SO_RCVBUF || name == SO_RCVBUFFORCE) {
        wake_writers(s);
    }
    return rc;
}

/** SO_COOKIE of `s`: its inode number in 64 bits, as the sockets of the
 * network and NETLINK_SOCK_DIAG give theirs, for a caller with room for
 * `given` bytes. Returns 0, -EINVAL for fewer than 8, or -EFAULT. */
static int32_t cookie_get(const struct unix_sock *s, int32_t given, uintptr_t val,
                          uintptr_t len_ptr)
{
    uint64_t cookie = s->inode;
    uint32_t n = sizeof(cookie);

    if (given < (int32_t)n) {
        return -EINVAL;
    }
    return copy_to_user((void __user *)val, &cookie, n) != 0 ||
                   copy_to_user((void __user *)len_ptr, &n, sizeof(n)) != 0
               ? -EFAULT
               : 0;
}

/** SO_PEERPIDFD of `s`, as Linux's sk_getsockopt gives it on an AF_UNIX
 * socket (net/core/sock.c:1903): a new close-on-exec pidfd of the process
 * the peer's credentials name, ended and reaped or not and whatever PID
 * namespace the caller is in, its number cut to the `given` bytes the
 * caller has room for. Returns 0, -ENODATA with no peer, -EMFILE, -ENOMEM,
 * or -EFAULT, which leaves no descriptor. */
static int32_t peerpidfd_get(struct unix_sock *s, int32_t given, uintptr_t val, uintptr_t len_ptr)
{
    struct unix_peerid *id;
    struct pidfd *pf;
    uint32_t flags = spin_lock_irqsave(&s->state_lock);
    uint32_t n = given < (int32_t)sizeof(int) ? (uint32_t)given : (uint32_t)sizeof(int);
    int fd;

    id = peerid_get(s->peerid);
    spin_unlock_irqrestore(&s->state_lock, flags);
    if (!id) {
        return -ENODATA;
    }
    fd = reserve();
    if (fd < 0) {
        peerid_put(id);
        return fd;
    }
    pf = pidfd_of_ref(&id->proc);
    peerid_put(id);
    if (!pf) {
        fd_free(table(), fd);
        return -ENOMEM;
    }
    if (copy_to_user((void __user *)val, &fd, n) != 0 ||
        copy_to_user((void __user *)len_ptr, &n, sizeof(n)) != 0) {
        fd_free(table(), fd);
        pidfd_free(pf);
        return -EFAULT;
    }
    pidfd_install(pf, fd, 0);
    return 0;
}

int32_t unix_getsockopt(fd_entry_t *e, int level, int name, uintptr_t val, uintptr_t len_ptr)
{
    struct unix_sock *s = sock_of(e);
    struct unix_cred c = {0, 0xFFFFFFFFu, 0xFFFFFFFFu};
    uint8_t out[16];
    uint32_t n = 4, saved;
    int32_t given, v = 0;
    int peer = 0;
    int64_t tv[2];

    if (level != SOL_SOCKET) {
        return -ENOPROTOOPT;
    }
    if (copy_from_user(&given, (const void __user *)len_ptr, sizeof(given)) != 0) {
        return -EFAULT;
    }
    if (given < 0) {
        return -EINVAL;
    }
    if (name == SO_COOKIE) {
        return cookie_get(s, given, val, len_ptr);
    }
    if (name == SO_PEERPIDFD) {
        return peerpidfd_get(s, given, val, len_ptr);
    }
    saved = spin_lock_irqsave(&s->state_lock);
    spin_lock(&s->queue_lock);
    switch (name) {
    case SO_TYPE:
        v = s->type;
        break;
    case SO_ERROR:
        v = s->err;
        s->err = 0;
        break;
    case SO_PASSCRED:
        v = s->passcred;
        break;
    case SO_TIMESTAMP_OLD:
    case SO_TIMESTAMPNS_OLD:
    case SO_TIMESTAMP_NEW:
    case SO_TIMESTAMPNS_NEW:
        v = sock_tstamp_get(s->tstamp, name);
        break;
    case SO_PRIORITY:
        v = s->priority;
        break;
    case SO_SNDBUF:
        v = (int32_t)s->sndbuf;
        break;
    case SO_RCVBUF:
        v = (int32_t)s->rcvbuf;
        break;
    case SO_ACCEPTCONN:
        v = s->state == US_LISTENING;
        break;
    case SO_DOMAIN:
        v = AF_UNIX;
        break;
    case SO_PROTOCOL:
    case SO_REUSEADDR:
    case SO_KEEPALIVE:
    case SO_BROADCAST:
        break;
    case SO_RCVLOWAT:
    case SO_SNDLOWAT:
        v = 1;
        break;
    case SO_PEERCRED:
        peer = peercred_of(s, &c);
        n = sizeof(c);
        break;
    case SO_RCVTIMEO_OLD:
    case SO_RCVTIMEO_NEW:
    case SO_SNDTIMEO_OLD:
    case SO_SNDTIMEO_NEW:
        ticks_timeval(
            name == SO_RCVTIMEO_OLD || name == SO_RCVTIMEO_NEW ? s->rcvtimeo : s->sndtimeo, tv);
        n = sock_timeo_put(name, tv, out);
        break;
    default:
        spin_unlock(&s->queue_lock);
        spin_unlock_irqrestore(&s->state_lock, saved);
        return -ENOPROTOOPT;
    }
    spin_unlock(&s->queue_lock);
    spin_unlock_irqrestore(&s->state_lock, saved);
    if (name == SO_PEERCRED) {
        c = peercred_seen(c, peer);
        k_memcpy(out, &c, sizeof(c));
    } else if (name != SO_RCVTIMEO_OLD && name != SO_RCVTIMEO_NEW && name != SO_SNDTIMEO_OLD &&
               name != SO_SNDTIMEO_NEW) {
        k_memcpy(out, &v, sizeof(v));
    }
    if ((uint32_t)given < n) {
        n = (uint32_t)given;
    }
    if (copy_to_user((void __user *)val, out, n) != 0 ||
        copy_to_user((void __user *)len_ptr, &n, sizeof(n)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/** Copy `n` bytes of the caller's buffers from `skip` on to `k`, or with
 * `to_user` from `k` to them; 0, or -EFAULT. */
static int iov_copy(const struct kernel_iovec *iov, uint32_t iovlen, uint32_t skip, uint8_t *k,
                    uint32_t n, int to_user)
{
    uint32_t i;

    for (i = 0; i < iovlen && n > 0; i++) {
        uint32_t take;

        if (skip >= iov[i].iov_len) {
            skip -= (uint32_t)iov[i].iov_len;
            continue;
        }
        take = (uint32_t)(iov[i].iov_len - skip);
        if (take > n) {
            take = n;
        }
        if (to_user ? copy_to_user((void __user *)(iov[i].iov_base + skip), k, take)
                    : copy_from_user(k, (const void __user *)(iov[i].iov_base + skip), take)) {
            return -EFAULT;
        }
        k += take;
        n -= take;
        skip = 0;
    }
    return 0;
}

/** Add to `out` the `n` descriptors of one SCM_RIGHTS message, whose
 * numbers are at `data`, each with the references of a descriptor taken.
 * Past UNIX_CARRIED_MOST sockets on queues it first has the circles among
 * them ended, since a program that makes circles alone never ends a socket.
 * -EINVAL past UNIX_MAX_FDS in all, -EBADF for one not open, -ENOMEM,
 * -EFAULT; the ones added before an error stay in `out`. */
static int32_t get_rights(uintptr_t data, uint32_t n, struct unix_out *out)
{
    fd_entry_t *grown, *old;
    uint32_t i, flags;

    if (out->flight.nfds + n > UNIX_MAX_FDS) {
        return -EINVAL;
    }
    if (carried > UNIX_CARRIED_MOST) {
        reap_circles();
    }
    grown = kmalloc(sizeof(fd_entry_t) * (out->flight.nfds + n + 1u));
    if (!grown) {
        return -ENOMEM;
    }
    flags = spin_lock_irqsave(&flight_lock);
    old = out->flight.fds;
    if (out->flight.nfds) {
        k_memcpy(grown, old, sizeof(fd_entry_t) * out->flight.nfds);
    }
    out->flight.fds = grown;
    spin_unlock_irqrestore(&flight_lock, flags);
    kfree(old);
    for (i = 0; i < n; i++) {
        int32_t fd;
        fd_entry_t *e, copy;

        if (copy_from_user(&fd, (const void __user *)(data + 4u * i), sizeof(fd)) != 0) {
            return -EFAULT;
        }
        e = fd_get(table(), fd);
        if (!e) {
            return -EBADF;
        }
        flags = fd_table_lock(table());
        copy = *e;
        fd_table_unlock(table(), flags);
        copy.flags &= ~(uint32_t)(FD_FLAG_CLOEXEC | FD_FLAG_CLOSING | FD_FLAG_RELEASING);
        flight_hold(&copy);
        flags = spin_lock_irqsave(&flight_lock);
        out->flight.fds[out->flight.nfds] = copy;
        out->flight.nfds++;
        spin_unlock_irqrestore(&flight_lock, flags);
    }
    return 0;
}

/** The credentials of an SCM_CREDENTIALS message at `data` into `out`: the
 * sender's own process id, the thread group's and not a thread's, unless it
 * holds CAP_SYS_ADMIN, and ids, unless it holds CAP_SETUID or CAP_SETGID,
 * as Linux's scm_check_creds checks them. They are given in the
 * sender's namespaces and kept as the kernel's ids. -EINVAL for an id of
 * -1 or one its user namespace does not map, -EPERM, -EFAULT. */
static int32_t get_cred(uintptr_t data, struct unix_out *out)
{
    const process_t *p = current_proc;
    struct unix_cred c;
    int64_t uid;
    int64_t gid;

    if (copy_from_user(&c, (const void __user *)data, sizeof(c)) != 0) {
        return -EFAULT;
    }
    uid = uid_named(c.uid);
    gid = gid_named(c.gid);
    if (c.uid == 0xFFFFFFFFu || c.gid == 0xFFFFFFFFu || uid < 0 || gid < 0) {
        return -EINVAL;
    }
    c.pid = pid_named(c.pid);
    c.uid = (uint32_t)uid;
    c.gid = (uint32_t)gid;
    if ((c.pid != p->tgid && !proc_privileged(p)) ||
        (c.uid != p->cred->ruid && c.uid != p->cred->euid && c.uid != p->cred->suid &&
         !proc_capable(p, CAP_SETUID)) ||
        (c.gid != p->cred->rgid && c.gid != p->cred->egid && c.gid != p->cred->sgid &&
         !proc_capable(p, CAP_SETGID))) {
        return -EPERM;
    }
    out->cred = c;
    out->has_cred = 1;
    return 0;
}

/** Read the caller's control messages, in its layout (`cmsg_get`), into
 * `out`: -EINVAL for a malformed
 * header, a level other than SOL_SOCKET or another type, and the errors of
 * `get_rights` and `get_cred`. */
static int32_t get_control(uintptr_t control, uint32_t controllen, struct unix_out *out)
{
    uint32_t off = 0;

    while (off + cmsg_hdr() <= controllen) {
        struct kernel_cmsghdr hdr;
        uint32_t head = cmsg_hdr();
        int32_t rc;

        if (cmsg_get(&hdr, control + off) != 0) {
            return -EFAULT;
        }
        if (hdr.cmsg_len < head || hdr.cmsg_len > controllen - off ||
            hdr.cmsg_level != SOL_SOCKET) {
            return -EINVAL;
        }
        if (hdr.cmsg_type == SCM_RIGHTS) {
            rc = get_rights(control + off + head, (uint32_t)(hdr.cmsg_len - head) / 4u, out);
        } else if (hdr.cmsg_type == SCM_CREDENTIALS &&
                   hdr.cmsg_len == head + sizeof(struct unix_cred)) {
            rc = get_cred(control + off + head, out);
        } else {
            rc = -EINVAL;
        }
        if (rc != 0) {
            return rc;
        }
        off += cmsg_align((uint32_t)hdr.cmsg_len);
    }
    return 0;
}

/** Close the descriptors in flight `out` has and forget them; a send that
 * took none has nothing to do. */
static void release_out(struct unix_out *out)
{
    if (out->flight.fds) {
        flight_empty(&out->flight);
    }
}

/** `iov_copy` between the caller's buffers and the `n` bytes at the physical
 * address `at`, all in one frame, in parts by way of the stack, for when
 * `kmap_hold` has no mapping to give: the processor's own is held across no
 * access to user memory. */
static int frame_copy(const struct kernel_iovec *iov, uint32_t iovlen, uint32_t skip, uintptr_t at,
                      uint32_t n, int to_user)
{
    uint8_t part[256];
    uint32_t in = (uint32_t)(at % PAGE_SIZE), done, take, flags;
    uint8_t *page;

    for (done = 0; done < n; done += take) {
        take = n - done < sizeof(part) ? n - done : (uint32_t)sizeof(part);
        if (!to_user && iov_copy(iov, iovlen, skip + done, part, take, 0) != 0) {
            return -EFAULT;
        }
        page = kmap_cpu(at - in, &flags);
        if (to_user) {
            k_memcpy(part, page + in + done, take);
        } else {
            k_memcpy(page + in + done, part, take);
        }
        kunmap_cpu(page, flags);
        if (to_user && iov_copy(iov, iovlen, skip + done, part, take, 1) != 0) {
            return -EFAULT;
        }
    }
    return 0;
}

/* The `n` bytes of the message `m` from `off` on. */
struct msg_part {
    const struct unix_msg *m;
    uint32_t off;
    uint32_t n;
};

/** Copy from the caller's buffers, `skip` bytes in, to the part `p` of a
 * message, or with `to_user` from it to them; 0, or -EFAULT. */
static int msg_copy(const struct kernel_iovec *iov, uint32_t iovlen, uint32_t skip,
                    const struct msg_part *p, int to_user)
{
    uint32_t off = p->off, end = p->off + p->n, in, take;
    uintptr_t frame;
    uint8_t *page;
    int rc = 0;

    if (!p->m->frames) {
        return iov_copy(iov, iovlen, skip, p->m->data + off, p->n, to_user);
    }
    for (; off < end && !rc; off += take, skip += take) {
        while (iovlen > 0 && skip >= iov->iov_len) {
            skip -= (uint32_t)iov->iov_len;
            iov++;
            iovlen--;
        }
        in = off % PAGE_SIZE;
        take = PAGE_SIZE - in < end - off ? PAGE_SIZE - in : end - off;
        frame = p->m->frames[off / PAGE_SIZE];
        page = kmap_hold(frame);
        if (page) {
            rc = iov_copy(iov, iovlen, skip, page + in, take, to_user);
            kunmap_temp(page);
        } else {
            rc = frame_copy(iov, iovlen, skip, frame + in, take, to_user);
        }
    }
    return rc;
}

/** Fill the message `m` with the caller's bytes from `skip` on: 0, or
 * -EFAULT. */
static int msg_fill(const struct kernel_iovec *iov, uint32_t iovlen, uint32_t skip,
                    const struct unix_msg *m)
{
    struct msg_part p;

    p.m = m;
    p.off = 0;
    p.n = m->len;
    return msg_copy(iov, iovlen, skip, &p, 0);
}

/** Copy `n` bytes of the message `m` from `off` on to the caller's buffers,
 * `skip` bytes in: 0, or -EFAULT. */
static int msg_take(const struct kernel_iovec *iov, uint32_t iovlen, uint32_t skip,
                    const struct unix_msg *m, uint32_t off, uint32_t n)
{
    struct msg_part p;

    p.m = m;
    p.off = off;
    p.n = n;
    return msg_copy(iov, iovlen, skip, &p, 1);
}

/** A message of `len` bytes of the caller's buffers from `skip` bytes in,
 * with the sender's name and credentials and for a datagram a reference to
 * the sender, or NULL with -ENOBUFS or -EFAULT in `*err`. */
static struct unix_msg *build(struct unix_sock *s, const struct kernel_iovec *iov, uint32_t iovlen,
                              uint32_t skip, uint32_t len, const struct unix_out *out, int32_t *err)
{
    struct unix_msg *m = msg_alloc(len);

    if (!m) {
        *err = -ENOBUFS;
        return NULL;
    }
    if (msg_fill(iov, iovlen, skip, m) != 0) {
        msg_drop(m);
        *err = -EFAULT;
        return NULL;
    }
    if (out->has_cred) {
        m->cred = out->cred;
    } else {
        own_cred(&m->cred, 0);
    }
    {
        uint32_t flags = spin_lock_irqsave(&s->state_lock);

        m->from = s->name;
        spin_unlock_irqrestore(&s->state_lock, flags);
    }
    if (s->type == SOCK_DGRAM) {
        unix_get(s);
        m->sender = s;
    }
    {
        int64_t sec, nsec;

        rtc_realtime(&sec, &nsec);
        m->tsec = sec;
        m->tnsec = (int32_t)nsec;
    }
    return m;
}

/** Move the descriptors in flight `out` has into `m`, which goes on the
 * queue of `t` in the same hold of its queue_lock; a send that took none has
 * nothing to move. */
static void attach(struct unix_msg *m, struct unix_out *out, struct unix_sock *t)
{
    uint32_t flags;

    if (!out->flight.fds) {
        return;
    }
    flags = spin_lock_irqsave(&flight_lock);
    flight_move(&out->flight, &m->flight);
    flight_on(&m->flight, t->listener ? t->listener : t);
    spin_unlock_irqrestore(&flight_lock, flags);
}

/** Raise SIGPIPE in the calling thread, as Linux sends it, unless `flags`
 * has MSG_NOSIGNAL. The caller has no spinlock (`signal_post_thread`). */
static void broken_pipe(int flags)
{
    struct k_siginfo info;

    if (flags & MSG_NOSIGNAL) {
        return;
    }
    k_memset(&info, 0, sizeof(info));
    info.code = SI_USER;
    info.pid = current_proc->tgid;
    info.uid = current_proc->cred->ruid;
    signal_post_thread(current_proc, SIGPIPE, &info);
}

/** The wait condition of a send on the connected socket `arg`: its peer
 * has room, or the send ends at once. */
static int peer_has_room(void *arg)
{
    struct unix_sock *s = (struct unix_sock *)arg, *p = peer_get(s);
    uint32_t flags = state_pair(s, p);
    int ready = !p || p->closed || (s->shut & SHUT_SEND) || s->err;

    if (p) {
        spin_lock(&p->queue_lock);
        ready |= (p->shut & SHUT_RCV) || !queue_full(p);
        spin_unlock(&p->queue_lock);
    }
    state_unpair(s, p, flags);
    if (p) {
        unix_put(p);
    }
    return ready;
}

/** Whether a send on the connected socket `s` to its peer `p` must end with
 * EPIPE: the connection is gone, or shut down in the send's direction. */
static int send_stopped(const struct unix_sock *s, const struct unix_sock *p)
{
    return !p || p->closed || (s->shut & SHUT_SEND) || (p->shut & SHUT_RCV);
}

/** Choose a connected send's next piece under both state locks and the
 * peer's queue lock. A packet stays whole; a stream takes the room left. */
static uint32_t send_chunk(const struct unix_sock *s, const struct unix_sock *p, uint32_t remaining)
{
    uint32_t chunk = remaining;

    if (s->type == SOCK_STREAM) {
        if (chunk > p->rcvbuf - p->rq_charge) {
            chunk = p->rcvbuf - p->rq_charge;
        }
        if (chunk > UNIX_CHUNK) {
            chunk = UNIX_CHUNK;
        }
    }
    return chunk;
}

/**
 * A send of `total` bytes of `iov` on a connected stream or
 * sequenced-packet socket, with what `out` has, which the first piece
 * queued takes; the bytes queued, or `unix_sendto`'s errors for its kind.
 * A stream's bytes go in pieces as the peer's queue has room; a packet goes
 * whole. Copying a piece from the caller can sleep, and the connection is
 * judged again after it, so a piece is not queued past an error or a
 * shutdown that came meanwhile. Each piece has SO_SNDTIMEO whole, read as
 * the piece starts and spent only by its waits, as Linux's
 * unix_stream_sendmsg takes a fresh limit for each skb it allocates
 * (sock_alloc_send_pskb, net/core/sock.c:2867). A stream that can send no
 * more as the call begins fails with EPIPE and keeps the ECONNRESET of a
 * peer that closed with bytes unread, for a read or SO_ERROR.
 */
static int32_t send_conn(struct unix_sock *s, int nonblock, const struct kernel_iovec *iov,
                         uint32_t iovlen, uint32_t total, struct unix_out *out, int flags)
{
    struct unix_sock *p;
    struct unix_msg *m = NULL;
    uint32_t done = 0, saved, chunk = 0;
    uint64_t timeo = 0;
    int fresh = 1;
    int32_t rc = 0;

    saved = spin_lock_irqsave(&s->state_lock);
    if (s->state != US_CONNECTED) {
        rc = -ENOTCONN;
    } else if (s->type == SOCK_SEQPACKET && total > s->sndbuf - 32u) {
        rc = -EMSGSIZE;
    } else if (s->type == SOCK_STREAM && (s->shut & SHUT_SEND)) {
        rc = -EPIPE;
    }
    spin_unlock_irqrestore(&s->state_lock, saved);
    if (rc == -EPIPE) {
        broken_pipe(flags);
    }
    if (rc || (s->type == SOCK_STREAM && total == 0)) {
        return rc;
    }
    p = peer_get(s);
    for (;;) {
        int full = 0, queued = 0;

        saved = state_pair(s, p);
        if (fresh) {
            timeo = timeo_of(s->sndtimeo, nonblock); /* sock.c:2867 */
            fresh = 0;
        }
        if (s->err) {
            rc = -s->err;
            s->err = 0;
        } else if (send_stopped(s, p)) {
            rc = -EPIPE;
        }
        if (!rc) {
            spin_lock(&p->queue_lock);
            full = queue_full(p);
            if (!full && m) {
                attach(m, out, p);
                enqueue(p, m);
                done += m->len;
                m = NULL;
                queued = 1;
            } else if (!full) {
                chunk = send_chunk(s, p, total - done);
            }
            spin_unlock(&p->queue_lock);
        }
        state_unpair(s, p, saved);
        if (rc) {
            break;
        }
        if (full) {
            rc = unix_wait(&p->wq, peer_has_room, s, &timeo); /* sock.c:2882-2887, 2896 */
            if (rc) {
                break;
            }
            continue;
        }
        if (queued) {
            wq_wake(&p->wq, WQ_DATA);
            if (done >= total) {
                break;
            }
            fresh = 1;
            continue;
        }
        m = build(s, iov, iovlen, done, chunk, out, &rc);
        if (!m) {
            break;
        }
    }
    if (m) {
        msg_free(m);
    }
    if (p) {
        unix_put(p);
    }
    if (rc == -EPIPE && done == 0) {
        broken_pipe(flags);
    }
    return done ? (int32_t)done : rc;
}

/** Whether a datagram send waiting for room in the queue of `t` can stop:
 * there is room, or `t` is gone or takes nothing more, when the send fails. */
static int target_has_room(void *arg)
{
    struct unix_sock *t = (struct unix_sock *)arg;
    uint32_t flags = spin_lock_irqsave(&t->state_lock);
    int ready;

    spin_lock(&t->queue_lock);
    ready = t->closed || (t->shut & SHUT_RCV) || !queue_full(t);
    spin_unlock(&t->queue_lock);
    spin_unlock_irqrestore(&t->state_lock, flags);
    return ready;
}

/** Judge a datagram send under both state locks. A closed connected peer
 * is detached, with its reference left for the caller to drop after unlock. */
static int32_t dgram_refusal(struct unix_sock *s, struct unix_sock *t, const struct unix_name *to,
                             int *drop_peer)
{
    if (s->shut & SHUT_SEND) {
        return -EPIPE;
    }
    if (t->closed) {
        if (!to && s->peer == t) {
            s->peer = NULL;
            full_leave(s);
            *drop_peer = 1;
        }
        return -ECONNREFUSED;
    }
    if (t->peer && t->peer != s) {
        return -EPERM;
    }
    return t->shut & SHUT_RCV ? -EPIPE : 0;
}

/** A send of one message of `total` bytes of `iov` on a datagram socket, to
 * `to` or to the connected peer, with what `out` has; `total`, or
 * `unix_sendto`'s errors for its kind. One that finds the connected peer's
 * queue full and has no time to wait has the next room there wake the pollers
 * of `s`, as Linux's has (af_unix.c:2301-2317 in 6.18): an edge-triggered
 * epoll that reported the socket polls it again only after a wake, so no poll
 * would ask for that room. */
static int32_t send_dgram(struct unix_sock *s, int nonblock, const struct kernel_iovec *iov,
                          uint32_t iovlen, uint32_t total, const struct unix_name *to,
                          struct unix_out *out)
{
    struct unix_sock *t = NULL;
    struct unix_msg *m;
    uint64_t timeo;
    uint32_t flags;
    int32_t rc = 0;
    int drop_peer = 0;

    flags = spin_lock_irqsave(&s->state_lock);
    if (total > s->sndbuf - 32u) {
        rc = -EMSGSIZE;
    } else if (s->shut & SHUT_SEND) {
        rc = -EPIPE;
    }
    spin_unlock_irqrestore(&s->state_lock, flags);
    if (rc) {
        return rc;
    }
    rc = passcred_name(s);
    if (rc) {
        return rc;
    }
    if (!to) {
        t = peer_get(s);
        if (!t) {
            return -ENOTCONN;
        }
    }
    m = build(s, iov, iovlen, 0, total, out, &rc);
    if (!m) {
        if (t) {
            unix_put(t);
        }
        return rc;
    }
    /* copy, time limit, then the named lookup: af_unix.c:2063-2075 */
    flags = spin_lock_irqsave(&s->state_lock);
    timeo = timeo_of(s->sndtimeo, nonblock);
    spin_unlock_irqrestore(&s->state_lock, flags);
    if (to) {
        t = dgram_target(to, &rc);
        if (!t) {
            msg_free(m);
            return rc;
        }
    }
    for (;;) {
        flags = state_pair(s, t);
        rc = dgram_refusal(s, t, to, &drop_peer);
        if (!rc) {
            spin_lock(&t->queue_lock);
            if (!queue_full(t)) {
                attach(m, out, t);
                enqueue(t, m);
                m = NULL;
            } else if (timeo == UNIX_TIMEO_NOW && s->peer == t) {
                full_join(s, t);
            }
            spin_unlock(&t->queue_lock);
        }
        state_unpair(s, t, flags);
        if (rc == -ECONNREFUSED && to) {
            /* closed since it was found: af_unix.c:2227-2264 in 6.18 */
            unix_put(t);
            t = dgram_target(to, &rc);
            if (!t) {
                msg_free(m);
                return rc;
            }
            continue;
        }
        if (rc || !m) {
            break;
        }
        rc = unix_wait(&t->room, target_has_room, t, &timeo); /* af_unix.c:2130-2138 */
        if (rc) {
            break;
        }
    }
    if (m) {
        msg_free(m);
    } else {
        wq_wake(&t->wq, WQ_DATA);
    }
    if (drop_peer) {
        unix_put(t);
    }
    unix_put(t);
    return rc ? rc : (int32_t)total;
}

/** A send on `e` of `total` bytes of `iov`, to `to` or to the peer, with
 * what `out` has, which it releases whatever the result (`unix_sendto`). */
static int32_t send_core(fd_entry_t *e, const struct kernel_iovec *iov, uint32_t iovlen,
                         uint32_t total, const struct unix_name *to, struct unix_out *out,
                         int flags)
{
    struct unix_sock *s = sock_of(e);
    int nonblock = nonblocking(e, flags);
    int32_t rc;

    if (flags & MSG_OOB) {
        rc = -EOPNOTSUPP;
    } else if (s->type == SOCK_DGRAM) {
        rc = send_dgram(s, nonblock, iov, iovlen, total, to, out);
    } else if (to) {
        uint32_t saved = spin_lock_irqsave(&s->state_lock);

        rc = s->state == US_CONNECTED ? -EISCONN : -EOPNOTSUPP;
        spin_unlock_irqrestore(&s->state_lock, saved);
    } else {
        rc = send_conn(s, nonblock, iov, iovlen, total, out, flags);
    }
    release_out(out);
    return rc;
}

/** The wait condition of `wait_data`. */
static int has_data(void *arg)
{
    struct unix_sock *s = (struct unix_sock *)arg;
    uint32_t flags = spin_lock_irqsave(&s->state_lock);
    int ready;

    spin_lock(&s->queue_lock);
    ready = s->rq_head != NULL || s->err || (s->shut & SHUT_RCV);
    spin_unlock(&s->queue_lock);
    spin_unlock_irqrestore(&s->state_lock, flags);
    return ready;
}

/** Why a receive that finds no message stops, under the state lock: the
 * socket's pending error, which it clears, 1 at the end of input, or
 * -EAGAIN, in POSIX's order (af_unix.c:2840-2850). */
static int32_t data_end(struct unix_sock *s)
{
    int32_t rc;

    if (s->err) {
        rc = -s->err;
        s->err = 0;
        return rc;
    }
    return (s->shut & SHUT_RCV) ? 1 : -EAGAIN;
}

/** Wait for a message within the time left to the receive, `*timeo`, which
 * `unix_wait` leaves reduced by the time it slept: 0 with one at the head
 * of the queue, 1 at the end of input, or the socket's pending error,
 * -EAGAIN or -EINTR. */
static int32_t wait_data(struct unix_sock *s, uint64_t *timeo)
{
    int32_t rc;
    uint32_t flags;

    for (;;) {
        flags = spin_lock_irqsave(&s->state_lock);
        spin_lock(&s->queue_lock);
        rc = s->rq_head ? 0 : data_end(s);
        spin_unlock(&s->queue_lock);
        spin_unlock_irqrestore(&s->state_lock, flags);
        if (rc != -EAGAIN) {
            return rc;
        }
        rc = unix_wait(&s->wq, has_data, s, timeo);
        if (rc) {
            return rc;
        }
    }
}

/** Move a message's descriptors into `in`, or with `peek` copies of them;
 * whether it had any, or -ENOMEM for no room for the copies, after which the
 * peek, which has taken nothing, fails and may run again. */
static int take_fds(struct unix_msg *m, struct unix_in *in, int peek)
{
    uint32_t i, flags;
    fd_entry_t *fds;

    if (m->flight.nfds == 0) {
        return 0;
    }
    if (!peek) {
        flags = spin_lock_irqsave(&flight_lock);
        flight_move(&m->flight, &in->flight);
        spin_unlock_irqrestore(&flight_lock, flags);
        return 1;
    }
    fds = kmalloc(sizeof(fd_entry_t) * m->flight.nfds);
    if (!fds) {
        return -ENOMEM;
    }
    for (i = 0; i < m->flight.nfds; i++) {
        fds[i] = m->flight.fds[i];
        flight_hold(&fds[i]);
    }
    flags = spin_lock_irqsave(&flight_lock);
    in->flight.fds = fds;
    in->flight.nfds = m->flight.nfds;
    spin_unlock_irqrestore(&flight_lock, flags);
    return 1;
}

/** Whether `a` and `b` are the same credentials. */
static int same_cred(const struct unix_cred *a, const struct unix_cred *b)
{
    return a->pid == b->pid && a->uid == b->uid && a->gid == b->gid;
}

/** The message a stream read continues from after `copied` bytes, and the
 * offset in it; a peek does not consume, so it counts them off. */
static struct unix_msg *stream_at(struct unix_sock *s, uint32_t copied, int peek, uint32_t *off)
{
    struct unix_msg *m = s->rq_head;

    if (!peek) {
        *off = m ? m->off : 0;
        return m;
    }
    while (m && copied >= m->len - m->off) {
        copied -= m->len - m->off;
        m = m->next;
    }
    *off = m ? m->off + copied : 0;
    return m;
}

/** Consume `chunk` bytes of the stream message `m` at the head of `s`'s
 * queue, and the message once they are all read. */
static void stream_consume(struct unix_sock *s, struct unix_msg *m, uint32_t chunk)
{
    struct unix_msg *dead = NULL;
    uint32_t flags = spin_lock_irqsave(&s->queue_lock);

    m->off += chunk;
    m->charge -= chunk;
    s->rq_bytes -= chunk;
    s->rq_charge -= chunk;
    if (m->off == m->len) {
        dead = dequeue(s);
    }
    spin_unlock_irqrestore(&s->queue_lock, flags);
    if (dead) {
        msg_free(dead);
    }
}

/* What a stream receive carries from one look at its socket to the next
 * (`stream_look`). */
struct stream_look {
    int first;      /* no look yet: check the state and read the limit */
    int nonblock;   /* the call may not wait */
    int peek;       /* MSG_PEEK */
    uint32_t want;  /* the bytes that end the receive at an empty queue */
    uint64_t timeo; /* SO_RCVTIMEO as the first look read it, less waits */
    uint32_t off;   /* where to read the message found */
    int passcred;   /* SO_PASSCRED at the look */
};

/**
 * One hold of `s`'s state lock for a stream receive that has read `copied`
 * bytes: the message to read next, with its offset and SO_PASSCRED in `l`,
 * or NULL with `*rc` 0 when the receive has enough, -EINVAL at the first
 * look of a socket not connected, or else `data_end`'s. The queue, and with
 * none queued the pending error and the shutdown, are read in the one
 * hold, as Linux's unix_stream_read_generic reads them under its iolock
 * (af_unix.c:2785-2860), so a receive that finds nothing takes the state
 * lock once. The first look also checks the state and reads SO_RCVTIMEO.
 */
static struct unix_msg *stream_look(struct unix_sock *s, struct stream_look *l, uint32_t copied,
                                    int32_t *rc)
{
    struct unix_msg *m;
    uint32_t saved = spin_lock_irqsave(&s->state_lock);

    *rc = 0;
    if (l->first) {
        l->first = 0;
        if (s->state != US_CONNECTED) {
            spin_unlock_irqrestore(&s->state_lock, saved);
            *rc = -EINVAL;
            return NULL;
        }
        l->timeo = timeo_of(s->rcvtimeo, l->nonblock);
    }
    l->passcred = s->passcred;
    spin_lock(&s->queue_lock);
    m = stream_at(s, copied, l->peek, &l->off);
    spin_unlock(&s->queue_lock);
    if (!m && copied < l->want && (copied == 0 || !(l->peek || l->nonblock))) {
        *rc = data_end(s);
    }
    spin_unlock_irqrestore(&s->state_lock, saved);
    return m;
}

/**
 * A receive of up to `total` bytes into `iov` on a stream socket: bytes
 * across messages, up to and including one that has descriptors, and not
 * past a change of credentials when they are asked for; the bytes read, or
 * `unix_recvfrom`'s errors before any. The receive lock is held throughout
 * but for a wait for data; a receive that may not wait keeps it then too.
 * A consumption that found the queue full wakes the writers. Each turn looks
 * at the socket once (`stream_look`). The message found stays after the look,
 * since only a holder of the receive lock takes the head off while a call
 * holds the socket. SO_RCVTIMEO is read once, at the first look, and each wait
 * for data has what the waits before it left (af_unix.c:2841-2848).
 */
static int32_t recv_stream(struct unix_sock *s, int nonblock, const struct kernel_iovec *iov,
                           uint32_t iovlen, uint32_t total, int flags, struct unix_in *in)
{
    struct stream_look l;
    uint32_t copied = 0, saved;
    int32_t rc = 0;

    if (total == 0) {
        saved = spin_lock_irqsave(&s->state_lock);
        rc = s->state == US_CONNECTED ? 0 : -EINVAL;
        spin_unlock_irqrestore(&s->state_lock, saved);
        return rc;
    }
    l.first = 1;
    l.nonblock = nonblock;
    l.peek = (flags & MSG_PEEK) != 0;
    l.want = (flags & MSG_WAITALL) ? total : 1u;
    l.timeo = 0;
    recv_lock(s);
    for (;;) {
        uint32_t chunk;
        struct unix_msg *m = stream_look(s, &l, copied, &rc);
        int had_fds;

        if (!m) {
            if (rc == -EAGAIN && l.timeo != UNIX_TIMEO_NOW) {
                recv_unlock(s);
                rc = wait_data(s, &l.timeo);
                recv_lock(s);
                if (rc == 0) {
                    continue;
                }
            }
            if (rc == 1 || copied > 0) {
                rc = 0;
            }
            break;
        }
        if (l.passcred && copied > 0 && !same_cred(&in->cred, &m->cred)) {
            break;
        }
        chunk = m->len - l.off;
        if (chunk > total - copied) {
            chunk = total - copied;
        }
        if (msg_take(iov, iovlen, copied, m, l.off, chunk) != 0) {
            rc = -EFAULT;
            break;
        }
        if (copied == 0) {
            in->from = m->from;
            in->cred = m->cred;
            in->has_cred = l.passcred;
        }
        copied += chunk;
        had_fds = take_fds(m, in, l.peek);
        if (had_fds < 0) {
            copied = 0;
            rc = had_fds;
            break;
        }
        if (!l.peek) {
            stream_consume(s, m, chunk);
            wake_writers(s);
        }
        if (had_fds || copied >= total) {
            break;
        }
    }
    recv_unlock(s);
    return copied ? (int32_t)copied : rc;
}

/** A receive of one message into `iov` on a datagram or sequenced-packet
 * socket, which the receive lock keeps from its choice to its consumption;
 * its length as `unix_recvfrom` gives it, or its errors. A copy that faults
 * is -EFAULT and consumes the message, closing its descriptors, unless
 * MSG_PEEK, as Linux's __unix_dgram_recvmsg has dequeued the skb before its
 * copy and frees it (net/unix/af_unix.c:2459-2460, 2501-2502 and
 * 2541-2542 in 6.12). */
static int32_t recv_msg(struct unix_sock *s, int nonblock, const struct kernel_iovec *iov,
                        uint32_t iovlen, uint32_t total, int flags, struct unix_in *in)
{
    int peek = (flags & MSG_PEEK) != 0;
    struct unix_msg *m;
    uint64_t timeo;
    uint32_t chunk, saved;
    int32_t rc;

    saved = spin_lock_irqsave(&s->state_lock);
    rc = s->type == SOCK_SEQPACKET && s->state != US_CONNECTED ? -ENOTCONN : 0;
    timeo = timeo_of(s->rcvtimeo, nonblock); /* af_unix.c:2429 */
    spin_unlock_irqrestore(&s->state_lock, saved);
    if (rc) {
        return rc;
    }
    for (;;) {
        rc = wait_data(s, &timeo); /* af_unix.c:2447-2449 */
        if (rc) {
            return rc == 1 ? 0 : rc;
        }
        recv_lock(s);
        saved = spin_lock_irqsave(&s->queue_lock);
        m = s->rq_head;
        if (m && !peek) {
            dequeue(s);
        }
        spin_unlock_irqrestore(&s->queue_lock, saved);
        if (m) {
            break;
        }
        recv_unlock(s);
    }
    chunk = m->len < total ? m->len : total;
    rc = msg_take(iov, iovlen, 0, m, 0, chunk);
    if (!rc) {
        if (m->len > total) {
            in->flags |= MSG_TRUNC;
        }
        in->from = m->from;
        in->cred = m->cred;
        saved = spin_lock_irqsave(&s->state_lock);
        in->has_cred = s->passcred;
        in->tstamp = s->tstamp;
        spin_unlock_irqrestore(&s->state_lock, saved);
        in->tsec = m->tsec;
        in->tnsec = m->tnsec;
        rc = take_fds(m, in, peek);
        if (rc >= 0) {
            rc = (flags & MSG_TRUNC) ? (int32_t)m->len : (int32_t)chunk;
        }
    }
    recv_unlock(s);
    if (!peek) {
        msg_free(m);
        wake_writers(s);
    }
    return rc;
}

/** A receive on `e` into `iov`, with the sender's name and credentials and
 * the message's descriptors in `in` (`unix_recvfrom`). */
static int32_t recv_core(fd_entry_t *e, const struct kernel_iovec *iov, uint32_t iovlen,
                         uint32_t total, int flags, struct unix_in *in)
{
    struct unix_sock *s = sock_of(e);
    int nonblock = nonblocking(e, flags);

    if (flags & MSG_OOB) {
        return -EOPNOTSUPP;
    }
    if (s->type == SOCK_STREAM) {
        return recv_stream(s, nonblock, iov, iovlen, total, flags, in);
    }
    return recv_msg(s, nonblock, iov, iovlen, total, flags, in);
}

/** Close the descriptors `in` received and forget them; a receive that
 * took none has nothing to do. */
static void release_in(struct unix_in *in)
{
    if (in->flight.fds) {
        flight_empty(&in->flight);
    }
}

/** Reserve a descriptor for one that a receive took off its queue (`fd_alloc`).
 * The message is gone, so the call cannot run again as others do: a request
 * that was refused memory waits for it here and asks again, as Linux's
 * receive_fd does in its allocator (`memory_wait`). The descriptor, -EMFILE,
 * -ENFILE, or -ENOMEM once the wait is over in vain. With no lock held. May
 * sleep. */
static int rights_fd(void)
{
    uint64_t since = 0;
    int fd;

    refusals_forget();
    do {
        fd = fd_alloc(table());
    } while (fd == -ENOMEM && memory_wait(&since));
    return fd;
}

/**
 * Install the received descriptors, as many as the `room` of the control
 * buffer takes, and write their numbers after the header at `at`. Returns
 * the number given.
 *
 * Each descriptor is reserved, its number copied out, and only then given
 * its open file, as Linux's receive_fd_user does: the copy can sleep, and a
 * thread sharing the table must find nothing there it could use or close.
 * The open file goes from the flight to the slot in one hold of the table's
 * lock, under which a walk of the table reads every slot, the reserved ones
 * too, and the description the reservation made is let go after it.
 * The descriptors that do not fit are closed and MSG_CTRUNC set, and so are
 * the rest once the table or the heap has no room for one or its number
 * cannot be written; the receive succeeds, as in Linux.
 */
static uint32_t put_rights(uintptr_t at, uint32_t room, struct unix_in *in, int flags)
{
    uint32_t given = 0;

    while (given < in->flight.nfds && given < room) {
        int fd = rights_fd();
        fd_entry_t *slot, copy;
        struct open_file *reserved;
        uint32_t saved;

        if (fd < 0) {
            break;
        }
        if (copy_to_user((void __user *)(at + cmsg_hdr() + 4u * given), &fd, sizeof(fd)) != 0) {
            fd_free(table(), fd);
            break;
        }
        slot = fd_slot(table(), fd);
        saved = fd_table_lock(table());
        reserved = slot->ofd;
        spin_lock(&flight_lock);
        copy = in->flight.fds[given];
        in->flight.fds[given++].type = FD_TYPE_NONE;
        spin_unlock(&flight_lock);
        copy.pending = 1;
        if (flags & MSG_CMSG_CLOEXEC) {
            copy.flags |= FD_FLAG_CLOEXEC;
        }
        *slot = copy;
        fd_table_unlock(table(), saved);
        fd_install(table(), fd);
        fd_ofd_unref(reserved);
    }
    if (given < in->flight.nfds) {
        in->flags |= MSG_CTRUNC;
    }
    while (in->flight.nfds > given) {
        flight_drop(&in->flight);
    }
    {
        uint32_t saved = spin_lock_irqsave(&flight_lock);

        in->flight.nfds = 0; /* the rest are in the table */
        spin_unlock_irqrestore(&flight_lock, saved);
    }
    flight_empty(&in->flight);
    return given;
}

/**
 * Write the control messages of a receive to the caller's buffer, in its
 * layout (`cmsg_put`), in Linux's order: the timestamp the socket asked for
 * (`sock_tstamp_put`), the credentials, and the descriptors, each installed
 * as a new descriptor.
 * Returns the bytes of the buffer used, a message's padding to the next
 * alignment counted only as far as the buffer goes, as Linux's `put_cmsg`
 * counts it, so that the length given back covers no byte past the buffer.
 */
static uint32_t put_control(uintptr_t control, uint32_t controllen, struct unix_in *in, int flags)
{
    uint32_t head = cmsg_hdr();
    uint32_t used = 0;
    struct kernel_cmsghdr hdr;
    uint32_t given;
    struct unix_cred seen;

    k_memset(&hdr, 0, sizeof(hdr));
    if (in->tstamp & SOCK_RX_TSTAMP) {
        uint8_t ts[16];
        uint32_t n = sock_tstamp_put(in->tstamp, in->tsec, in->tnsec, &hdr.cmsg_type, ts);

        hdr.cmsg_len = head + n;
        hdr.cmsg_level = SOL_SOCKET;
        if (!control || controllen < hdr.cmsg_len || cmsg_put(control, &hdr) != 0 ||
            copy_to_user((void __user *)(control + head), ts, n) != 0) {
            in->flags |= MSG_CTRUNC;
        } else {
            used = cmsg_align((uint32_t)hdr.cmsg_len);
            used = used > controllen ? controllen : used;
        }
    }
    if (in->has_cred) {
        seen = cred_seen(in->cred);
        hdr.cmsg_len = head + sizeof(seen);
        hdr.cmsg_level = SOL_SOCKET;
        hdr.cmsg_type = SCM_CREDENTIALS;
        if (!control || controllen - used < hdr.cmsg_len || cmsg_put(control + used, &hdr) != 0 ||
            copy_to_user((void __user *)(control + used + head), &seen, sizeof(seen)) != 0) {
            in->flags |= MSG_CTRUNC;
        } else {
            used += cmsg_align((uint32_t)hdr.cmsg_len);
            used = used > controllen ? controllen : used;
        }
    }
    if (in->flight.nfds == 0) {
        return used;
    }
    given = put_rights(
        control + used,
        (control && controllen > used + head) ? (uint32_t)(controllen - used - head) / 4u : 0u, in,
        flags);
    if (given > 0) {
        hdr.cmsg_len = head + 4u * given;
        hdr.cmsg_level = SOL_SOCKET;
        hdr.cmsg_type = SCM_RIGHTS;
        if (cmsg_put(control + used, &hdr) == 0) {
            used += cmsg_align((uint32_t)hdr.cmsg_len);
            used = used > controllen ? controllen : used;
        }
    }
    return used;
}

int32_t unix_sendto(fd_entry_t *e, uintptr_t buf, uint32_t len, int flags, uintptr_t addr,
                    uint32_t addrlen)
{
    struct kernel_iovec iov;
    struct unix_out out;
    struct unix_name to;
    int32_t rc;

    if (len > 0x7FFFFFFFu) {
        return -EINVAL;
    }
    if (addr) {
        rc = get_name(addr, addrlen, &to);
        if (rc != 0) {
            return rc;
        }
    }
    iov.iov_base = buf;
    iov.iov_len = len;
    k_memset(&out, 0, sizeof(out));
    rc = send_core(e, &iov, 1, len, addr ? &to : NULL, &out, flags);
    return rc;
}

/** An address with no length pointer is EFAULT before anything is taken,
 * so the message stays queued; Linux fails the call only after it has
 * taken the message. */
int32_t unix_recvfrom(fd_entry_t *e, uintptr_t buf, uint32_t len, int flags, uintptr_t addr,
                      uintptr_t addrlen_ptr)
{
    struct kernel_iovec iov;
    struct unix_in in;
    int32_t rc;

    if (len > 0x7FFFFFFFu) {
        return -EINVAL;
    }
    if (addr && !addrlen_ptr) {
        return -EFAULT;
    }
    iov.iov_base = buf;
    iov.iov_len = len;
    k_memset(&in, 0, sizeof(in));
    rc = recv_core(e, &iov, 1, len, flags, &in);
    release_in(&in);
    if (rc >= 0 && addr) {
        int32_t err = put_name(addr, addrlen_ptr, &in.from, 1);

        if (err != 0) {
            return err;
        }
    }
    return rc;
}

int32_t unix_readv(fd_entry_t *e, const struct kernel_iovec *iov, int count, uint32_t total)
{
    struct unix_in in;
    int32_t rc;

    k_memset(&in, 0, sizeof(in));
    rc = recv_core(e, iov, (uint32_t)count, total, 0, &in);
    release_in(&in);
    return rc;
}

/** Send the imported vector as one socket write, preserving a datagram's
 * boundary and committing each stream piece only after every element of
 * that piece has been copied, as Linux's sock_write_iter (net/socket.c:
 * 1132-1149 in 6.12). The descriptor is held. */
int32_t unix_writev(fd_entry_t *e, const struct kernel_iovec *iov, int count, uint32_t total)
{
    struct unix_out out;

    k_memset(&out, 0, sizeof(out));
    return send_core(e, iov, (uint32_t)count, total, NULL, &out, 0);
}

/** The caller's iovec array in `*iov`, copied in in its layout and checked
 * (`iov_import`), with its total length, cut at MAX_RW_COUNT, in `*total`:
 * 0, or -EMSGSIZE past IOV_MAX_LOCAL vectors, -EINVAL for a negative
 * length, -ENOMEM, -EFAULT. The caller frees the array, whatever the
 * result. */
static int32_t get_iov(uintptr_t uiov, unsigned long iovlen, struct kernel_iovec **iov,
                       uint32_t *total)
{
    long rc;

    *iov = NULL;
    *total = 0;
    if (iovlen > IOV_MAX_LOCAL) {
        return -EMSGSIZE;
    }
    if (iovlen == 0) {
        return 0;
    }
    *iov = kmalloc(sizeof(struct kernel_iovec) * iovlen);
    if (!*iov) {
        return -ENOMEM;
    }
    rc = iov_import(*iov, uiov, (int)iovlen, -1);
    if (rc < 0) {
        return (int32_t)rc;
    }
    *total = (uint32_t)rc;
    return 0;
}

int32_t unix_sendmsg(fd_entry_t *e, uintptr_t msg, int flags)
{
    struct kernel_msghdr hdr;
    struct kernel_iovec *iov;
    struct unix_out out;
    struct unix_name to;
    int named;
    uint32_t total;
    int32_t rc;

    if (msghdr_get(&hdr, msg) != 0) {
        return -EFAULT;
    }
    named = hdr.msg_name != 0 && hdr.msg_namelen != 0;
    if (named) {
        rc = get_name(hdr.msg_name, hdr.msg_namelen, &to);
        if (rc != 0) {
            return rc;
        }
    }
    k_memset(&out, 0, sizeof(out));
    rc = get_iov(hdr.msg_iov, hdr.msg_iovlen, &iov, &total);
    if (rc == 0 && hdr.msg_control && hdr.msg_controllen) {
        rc = get_control(hdr.msg_control, USER_LEN32(hdr.msg_controllen), &out);
    }
    if (rc == 0) {
        rc = send_core(e, iov, (uint32_t)hdr.msg_iovlen, total, named ? &to : NULL, &out, flags);
    } else {
        release_out(&out);
    }
    kfree(iov);
    return rc;
}

/** The header and the control buffer are checked writable before the
 * receive, so that a bad one fails before a message is taken. */
int32_t unix_recvmsg(fd_entry_t *e, uintptr_t msg, int flags)
{
    struct kernel_msghdr hdr;
    struct kernel_iovec *iov;
    struct unix_in in;
    uint32_t total;
    int32_t rc;

    if (msghdr_get(&hdr, msg) != 0) {
        return -EFAULT;
    }
    if (!user_buffer_ok(msg, msghdr_size(), 1) ||
        (hdr.msg_control && !user_buffer_ok(hdr.msg_control, USER_LEN32(hdr.msg_controllen), 1))) {
        return -EFAULT;
    }
    rc = get_iov(hdr.msg_iov, hdr.msg_iovlen, &iov, &total);
    if (rc != 0) {
        kfree(iov);
        return rc;
    }
    k_memset(&in, 0, sizeof(in));
    rc = recv_core(e, iov, (uint32_t)hdr.msg_iovlen, total, flags, &in);
    kfree(iov);
    if (rc < 0) {
        release_in(&in);
        return rc;
    }
    hdr.msg_controllen = put_control(hdr.msg_control, USER_LEN32(hdr.msg_controllen), &in, flags);
    if (hdr.msg_name) {
        uint8_t sa[SUN_PATH_OFF + UNIX_PATH_MAX + 1];
        uint32_t full = in.from.len ? name_addrlen(&in.from) : 0u;
        uint32_t give = (uint32_t)hdr.msg_namelen < full ? (uint32_t)hdr.msg_namelen : full;

        k_memset(sa, 0, sizeof(sa));
        sa[0] = AF_UNIX;
        k_memcpy(sa + SUN_PATH_OFF, in.from.path, in.from.len);
        if (give > 0 && copy_to_user((void __user *)hdr.msg_name, sa, give) != 0) {
            return -EFAULT;
        }
        hdr.msg_namelen = full;
    }
    hdr.msg_flags = in.flags;
    if (msghdr_put(msg, &hdr) != 0) {
        return -EFAULT;
    }
    return rc;
}

/** read(2) of a socket: a receive with no flags (`unix_recvfrom`). */
static int32_t unix_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    return unix_recvfrom(e, (__force uintptr_t)buf, count, 0, 0, 0);
}

/** write(2) of a socket: a send with no flags (`unix_sendto`). */
static int32_t unix_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    return unix_sendto(e, (__force uintptr_t)buf, count, 0, 0, 0);
}

/** One look at whether a send from `s` to its peer `p` would not wait: `p`
 * has room in its queue, or the send fails at once, `p` being gone or the
 * connection shut down in the send's direction, which the send then
 * reports. The caller holds `s`'s state lock. */
static int send_ready(const struct unix_sock *s, struct unix_sock *p)
{
    int full;

    if (*(volatile int *)&p->closed || (s->shut & SHUT_SEND) ||
        (*(volatile int *)&p->shut & SHUT_RCV)) {
        return 1;
    }
    spin_lock(&p->queue_lock);
    full = queue_full(p);
    spin_unlock(&p->queue_lock);
    return !full;
}

/** Whether the queue of `p`, the peer of a stream socket, has at most a
 * quarter of its bytes taken, as Linux's unix_writable asks of the sender's
 * buffer (af_unix.c:591-595 in 6.18): a send of some KiB on a blocking socket
 * then does not wait for room while the other direction fills. */
static int stream_roomy(struct unix_sock *p)
{
    int roomy;

    spin_lock(&p->queue_lock);
    roomy = p->rq_charge <= p->rcvbuf / 4u;
    spin_unlock(&p->queue_lock);
    return roomy;
}

/** Whether a poll calls `s`, whose state lock the caller holds, writable: a
 * send would not wait, and a stream's peer has read all but a quarter of its
 * queue (`stream_roomy`). A datagram socket whose sends each give the
 * receiver's name cannot tell and says yes, as Linux does; so does a stream
 * socket that is not connected, whose send fails at once. A listener is never
 * writable. When a connected datagram socket's send would wait and the poll
 * `asks` for room, the next room in the peer's queue wakes `s`'s pollers
 * (`full_join`). */
static int writable(struct unix_sock *s, int asks)
{
    struct unix_sock *p = s->peer;

    if (s->state == US_LISTENING) {
        return 0;
    }
    if (!p) {
        return 1;
    }
    if (send_ready(s, p)) {
        return s->type != SOCK_STREAM || send_stopped(s, p) || stream_roomy(p);
    }
    if (s->type != SOCK_DGRAM || !asks) {
        return 0;
    }
    full_join(s, p);
    return send_ready(s, p);
}

/**
 * The poll of a socket, on its queue `wq`: POLLERR with a pending error;
 * POLLHUP when it is shut down both ways, or for a stream or
 * sequenced-packet socket never connected; POLLIN with POLLRDHUP once it is
 * shut down for reading, and POLLIN with a message or a connection queued;
 * POLLOUT while a send would not wait (`writable`). POLLERR and POLLHUP are
 * reported whatever `events` asks. The state lock pins the peer until the
 * snapshot ends; no reference is released here, since epoll polls under a
 * spinlock and the last reference can close descriptors and sleep.
 */
static short unix_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    struct unix_sock *s = sock_of(e);
    short mask = 0;
    uint32_t flags = spin_lock_irqsave(&s->state_lock);

    if (wq) {
        *wq = &s->wq;
    }
    if (s->err) {
        mask |= POLLERR;
    }
    if (s->shut == SHUT_BOTH || (s->type != SOCK_DGRAM && s->state == US_UNCONNECTED)) {
        mask |= POLLHUP;
    }
    if (s->shut & SHUT_RCV) {
        mask |= POLLRDHUP | POLLIN | POLLRDNORM;
    }
    spin_lock(&s->queue_lock);
    if (s->rq_head || s->acc_head) {
        mask |= POLLIN | POLLRDNORM;
    }
    spin_unlock(&s->queue_lock);
    if (writable(s, (events & (POLLOUT | POLLWRNORM)) != 0)) {
        mask |= POLLOUT | POLLWRNORM;
    }
    spin_unlock_irqrestore(&s->state_lock, flags);
    return (short)((mask & events) | (mask & (POLLERR | POLLHUP)));
}

/** The ioctls of a socket, an int stored at `arg`: FIONREAD gives the bytes
 * queued to a stream socket, the length of the next message to another, or
 * -EINVAL for a listener; TIOCOUTQ the bytes waiting in the peer's queue of
 * a connected stream or sequenced-packet socket, else 0. -EFAULT, or
 * -ENOTTY for another request. */
static int32_t unix_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    struct unix_sock *s = sock_of(e), *p;
    int32_t n;
    uint32_t flags;

    switch (request) {
    case FIONREAD:
        flags = spin_lock_irqsave(&s->state_lock);
        if (s->state == US_LISTENING) {
            spin_unlock_irqrestore(&s->state_lock, flags);
            return -EINVAL;
        }
        spin_lock(&s->queue_lock);
        n = s->type == SOCK_STREAM ? (int32_t)s->rq_bytes
            : s->rq_head           ? (int32_t)s->rq_head->len
                                   : 0;
        spin_unlock(&s->queue_lock);
        spin_unlock_irqrestore(&s->state_lock, flags);
        break;
    case TIOCOUTQ:
        p = s->type != SOCK_DGRAM ? peer_get(s) : NULL;
        n = 0;
        if (p) {
            flags = spin_lock_irqsave(&p->queue_lock);
            n = (int32_t)p->rq_bytes;
            spin_unlock_irqrestore(&p->queue_lock, flags);
            unix_put(p);
        }
        break;
    default:
        return -ENOTTY;
    }
    if (copy_to_user((void __user *)arg, &n, sizeof(n)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/** The last close of a socket's description: the end of its descriptors'
 * side (`unix_release`). */
static void unix_close(fd_entry_t *e)
{
    struct unix_sock *s = sock_of(e);

    if (s) {
        e->priv = NULL;
        unix_release(s, 0);
    }
}

void unix_ns_gone(const struct netns *ns)
{
    static const struct netns gone;
    struct unix_sock *s;
    uint32_t i, flags;

    for (i = 0; i < UNIX_BUCKETS; i++) {
        flags = spin_lock_irqsave(&sock_table[i].lock);
        for (s = sock_table[i].head; s; s = s->all.next) {
            if (s->ns == ns) {
                s->ns = &gone;
            }
        }
        spin_unlock_irqrestore(&sock_table[i].lock, flags);
    }
}
