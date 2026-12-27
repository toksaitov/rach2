/* The FUSE request queue, negotiation, cancellation and reply validation. */

#include "connection.h"
#include "uring.h"

#include "../sleeplock.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../lib/rcu.h"
#include "../../lib/refcount.h"
#include "../../mm/kheap.h"
#include "../../mm/usercopy.h"
#include "../../proc/ns.h"
#include "../../proc/refusal.h"
#include "../../proc/tgroup.h"
#include "../../proc/wait_queue.h"

#define FUSE_REQUEST_LIMIT 64u
#define FUSE_QUEUE_LIMIT   (2u * FUSE_REQUEST_LIMIT)

/* The readahead window offered at INIT, Linux's default of 32 pages. */
#define FUSE_READAHEAD_MAX (32u * 4096u)

/* What INIT offers, each a feature this kernel carries out when the daemon
 * takes it, in the two words of Linux's 64-bit flags. */
#define FUSE_OFFERED                                                                        \
    (FUSE_ASYNC_READ | FUSE_BIG_WRITES | FUSE_AUTO_INVAL_DATA | FUSE_DO_READDIRPLUS |       \
     FUSE_READDIRPLUS_AUTO | FUSE_NO_OPEN_SUPPORT | FUSE_PARALLEL_DIROPS | FUSE_MAX_PAGES | \
     FUSE_CACHE_SYMLINKS | FUSE_NO_OPENDIR_SUPPORT | FUSE_EXPLICIT_INVAL_DATA |             \
     FUSE_ATOMIC_O_TRUNC | FUSE_POSIX_ACL | FUSE_WRITEBACK_CACHE | FUSE_DONT_MASK)
#define FUSE_OFFERED2   (FUSE_HAS_EXPIRE_ONLY | FUSE_PASSTHROUGH)
#define FUSE_RING_MINOR 42u

enum fuse_state { FUSE_NEW, FUSE_NEGOTIATING, FUSE_READY, FUSE_DEAD };

/* FUSE_FILED, 0, for a request in the queue that is not offered yet (`offer`),
 * which its maker sees alone, under the connection's lock. */
enum fuse_request_state { FUSE_FILED, FUSE_QUEUED, FUSE_DELIVERING, FUSE_DELIVERED, FUSE_DONE };

struct fuse_request {
    struct fuse_request *next;
    struct fuse_request **link;
    enum fuse_request_state state;
    uint32_t refs;         /* one at each of the queue, caller and transport */
    uint32_t min, max;     /* success reply body size */
    uint32_t first_arg;    /* bytes in the first argument of the wire body */
    uint32_t op_size;      /* bytes in the operation header on the ring */
    unsigned int ring_qid; /* CPU index plus one, or 0 for the device */
    void *reply;           /* kernel copy, never an address in the client */
    uint64_t interrupted;  /* identity named by an INTERRUPT */
    int result;
    int noreply;
    int signalled; /* its INTERRUPT is due once the daemon has it (`has_request`) */
    /* What a request sent in the background calls once it ends
     * (`fuse_send_background`), with `done_argument`; NULL for none. */
    void (*done)(void *argument);
    void *done_argument;
    struct fuse_conn *spare_of; /* the connection whose spare this is, or NULL */
    /* The room for this request's INTERRUPT, in the same block of memory, as
     * Linux keeps its `intr_entry` in the request, so that a signal reaches the
     * daemon when no memory is free; NULL for one that is sent none. It is in
     * use while it has a reference, and then holds one on this request. */
    struct fuse_request *interrupt;
    struct fuse_request *owner; /* of an INTERRUPT, the request it is kept in */
    struct fuse_in in;          /* request body follows in memory */
};

/* The bytes of an INTERRUPT's record with its body, the identity it names. */
#define FUSE_INTERRUPT_BYTES (sizeof(struct fuse_request) + sizeof(uint64_t))

/* The room of a connection's spare request: the input of any request a
 * write-back sends, a GETATTR's, a READ's and a FLUSH's, a page of data, and
 * the reply, which that of all but a READ fits. A request with no data has the
 * page for its reply too. */
#define FUSE_SPARE_IN    128u
#define FUSE_SPARE_REPLY 128u

/* The most forgets one message carries, from protocol 7.16 on. */
#define FUSE_FORGET_BATCH 16u

/* The body of a BATCH_FORGET. That of a FORGET, whose header names the node,
 * is the count of lookups alone. */
struct fuse_forget_body {
    uint32_t count, padding;
    struct {
        uint64_t node, count;
    } items[FUSE_FORGET_BATCH];
};

struct fuse_conn {
    struct rcu_head rcu; /* first, for the free after a grace period */
    /* What is below but `refs` and `devices`, and everything the file system
     * over the connection keeps (fusefs.h), changes under it. A wait for the
     * daemon lets it go (`fuse_conn_wait`), and so does a copy to or from
     * user memory (`fuse_conn_pause`), whose fault may ask a daemon. */
    struct sleep_lock lock;
    volatile unsigned int refs;
    volatile unsigned int devices; /* open descriptions of /dev/fuse that serve it */
    enum fuse_state state;
    int error; /* negative errno of the ended connection */
    uint32_t minor;
    uint32_t max_write;
    uint32_t flags, flags2; /* what INIT offered and the daemon took */
    uint32_t max_pages;     /* of one READ or WRITE */
    uint32_t pages_limit;   /* the most `max_pages` may be, the transport's */
    uint32_t max_readahead; /* bytes */
    /* With FUSE_PASSTHROUGH taken, the depth the daemon gave, from 1 to
     * FUSE_STACK_MOST: its mounts count as that many file systems stacked,
     * and a backing file must lie on fewer. 0 without passthrough. */
    uint32_t stack_depth;
    void *backing; /* the table of backing files, passthrough.c's */
    /* The request a write-back uses when the heap has no room for another, and
     * whether it is in use, so that dirty pages reach the daemon even then, as
     * Linux's mempools see to. It is made as the connection starts and freed
     * at INIT's reply when the daemon does not take FUSE_WRITEBACK_CACHE. */
    struct fuse_request *spare;
    int spare_busy;
    /* The forgets the transport has yet to take, in the order they came, and
     * the one message they are put into as it takes them, so that none needs
     * memory (`take_forgets`). The message has a reference while the transport
     * is at it, and the forgets wait for it then. `forgets_due` is what they
     * add to `readable`: 1 when there are some and the message is free. */
    struct fuse_forget *forgets;
    struct fuse_forget **forgets_tail;
    struct fuse_request *forgetting;
    uint32_t forgets_due;
    int init_retried;
    uint32_t count;
    /* The queued requests that a read of the device would get, and one for
     * the forgets it would, for a poll and a reader's wait, which take no
     * lock (`request_set`, `forgets_set`). */
    volatile uint32_t readable;
    uint32_t limit, congestion;
    uint64_t unique;
    struct userns *userns;
    struct pidns *pidns;
    struct fuse_request *first;
    struct fuse_request **tail;
    struct fuse_uring ring;
    wait_queue_t device;
    wait_queue_t clients;
    void (*kick)(void *);
    void *argument;
    fuse_notify_fn notify; /* the mount's, for a notification it acts on */
    void *notify_argument;
};

static struct sleep_lock_record conn_locks = SLEEP_LOCK_RECORD("fuse_connection");

void fuse_conn_enter(struct fuse_conn *fc)
{
    sleep_lock_take(&fc->lock);
}

void fuse_conn_leave(struct fuse_conn *fc)
{
    sleep_lock_give(&fc->lock);
}

int fuse_conn_enter_now(struct fuse_conn *fc)
{
    if (sleep_lock_held(&fc->lock)) {
        sleep_lock_take(&fc->lock);
        return 1;
    }
    return sleep_lock_try(&fc->lock);
}

int fuse_conn_pause(struct fuse_conn *fc)
{
    int depth = 0;

    while (sleep_lock_held(&fc->lock)) {
        sleep_lock_give(&fc->lock);
        depth++;
    }
    return depth;
}

void fuse_conn_resume(struct fuse_conn *fc, int depth)
{
    while (depth-- > 0) {
        sleep_lock_take(&fc->lock);
    }
}

/** Return the current thread's identity in the transport's PID namespace. */
static uint32_t wire_pid(const struct fuse_conn *fc)
{
    struct pidns *p;

    if (!current_proc) {
        return 0;
    }
    if (!fc->pidns || fc->pidns->level == 0) {
        return current_proc->pid;
    }
    for (p = current_proc->pidns; p; p = p->parent) {
        if (p == fc->pidns) {
            return current_proc->nspid[p->level];
        }
    }
    return 0;
}

/** Drop the caller's reference to a request. The last one frees it, gives a
 * connection's spare to the next sender that waits for it, or, for an
 * INTERRUPT, leaves its room free and drops its hold on the request that has
 * it. */
static void request_put(struct fuse_request *r)
{
    if (r->owner) {
        if (--r->refs != 0) {
            return;
        }
        r = r->owner;
    }
    if (--r->refs != 0) {
        return;
    }
    if (r->spare_of) {
        r->spare_of->spare_busy = 0;
        wq_wake_all(&r->spare_of->clients);
        return;
    }
    kfree(r->reply);
    kfree(r);
}

/** Whether a read of the device may take `r`. */
static uint32_t device_may_take(const struct fuse_request *r)
{
    return r->state == FUSE_QUEUED && !r->ring_qid;
}

/** Give the queued request `r` the state `state` and the ring's queue `qid`,
 * 0 for the device, and keep the count of those a device read may take. */
static void request_set(struct fuse_conn *fc, struct fuse_request *r, enum fuse_request_state state,
                        unsigned int qid)
{
    uint32_t was = device_may_take(r);

    r->state = state;
    r->ring_qid = qid;
    fc->readable += device_may_take(r) - was;
}

/** Return the first request the transport has yet to receive. */
static struct fuse_request *first_queued(const struct fuse_conn *fc)
{
    struct fuse_request *r;

    for (r = fc->first; r && !device_may_take(r); r = r->next) {
    }
    return r;
}

/** Give the new request `r` to the ring of a connection that has one, when an
 * entry of the ring can carry it: 1, or 0 for one that is for the device. */
static int ring_send(struct fuse_conn *fc, struct fuse_request *r)
{
    unsigned int qid = fuse_uring_route(fc, &r->in, r->first_arg, r->max, &r->op_size);

    if (qid) {
        request_set(fc, r, FUSE_QUEUED, qid);
        fuse_uring_dispatch(fc, qid - 1u);
    }
    return qid != 0;
}

/** Wake the device's reader, or tell the transport's worker, of new work. */
static void device_wake(struct fuse_conn *fc)
{
    wq_wake(&fc->device, WQ_DATA);
    if (fc->kick) {
        fc->kick(fc->argument);
    }
}

/** Offer the queued request `r` to the daemon: by the ring, when `ring` allows
 * it and the connection's can carry it, or else on the device (`device_wake`).
 * Until then neither may take it, so that a poll of the device, which takes no
 * lock, never finds a request that goes to the ring. */
static void offer(struct fuse_conn *fc, struct fuse_request *r, int ring)
{
    if (ring && (fc->flags2 & FUSE_OVER_IO_URING) && ring_send(fc, r)) {
        return;
    }
    request_set(fc, r, FUSE_QUEUED, 0);
    device_wake(fc);
}

/** Put the request `r`, zeroed but for its reply's room, with its wire body
 * at the end of the queue, which takes the initial reference, for the caller to
 * offer (`offer`). The identity field is shared by both architectures. */
static void queue_request(struct fuse_conn *fc, struct fuse_request *r, uint32_t op, uint64_t node,
                          const struct fuse_args *args)
{
    uint32_t len = args->len;
    uint32_t data_len = args->data_len;
    char *wire;

    sleep_lock_assert(&fc->lock, "fuse: a request queued outside its connection's lock");
    r->refs = 1;
    r->first_arg = len;
    r->in.len = sizeof(r->in) + len + data_len;
    r->in.opcode = op;
    r->in.unique = ++fc->unique;
    r->in.nodeid = node;
    if (current_proc && op != FUSE_INIT) {
        const struct cred *c = current_proc->cred;

        r->in.uid = ns_uid_from_kernel(fc->userns, args->real ? c->ruid : current_fsuid());
        r->in.gid = ns_gid_from_kernel(fc->userns, args->real ? c->rgid : current_fsgid());
        r->in.pid = wire_pid(fc);
    }
    wire = (char *)(&r->in + 1);
    if (len) {
        k_memcpy(wire, args->in, len);
    }
    if (args->fill) {
        args->fill(args->fill_argument, wire + len);
    } else if (data_len) {
        k_memcpy(wire + len, args->data, data_len);
    }
    r->link = fc->tail;
    *r->link = r;
    fc->tail = &r->next;
    fc->count++;
}

/** Whether the request `op` is queued whatever the queue's length: one that
 * gives the daemon back a handle, of which there are no more than the kernel
 * held, and which nobody would send again. */
static int gives_back(uint32_t op)
{
    return op == FUSE_RELEASE || op == FUSE_RELEASEDIR;
}

struct fuse_request *fuse_request_ahead(uint32_t len)
{
    return kzalloc(sizeof(struct fuse_request) + len);
}

void fuse_request_drop(struct fuse_request *r)
{
    kfree(r);
}

/** Allocate a request, with the room for its INTERRUPT when a signal is to
 * have one sent (`signals`), or take the one its caller had before
 * (`args->ahead`), which is sent none, and queue it (`queue_request`): the
 * request, or NULL for one too long, a full queue or no memory, with
 * `args->fill` not called. */
static struct fuse_request *enqueue(struct fuse_conn *fc, uint32_t op, uint64_t node,
                                    const struct fuse_args *args, int signals)
{
    struct fuse_request *r;
    size_t size;

    if ((fc->count >= FUSE_QUEUE_LIMIT && !gives_back(op)) ||
        args->len > FUSE_MESSAGE_MAX - sizeof(r->in) ||
        args->data_len > FUSE_MESSAGE_MAX - sizeof(r->in) - args->len) {
        return NULL;
    }
    if (args->ahead) {
        queue_request(fc, args->ahead, op, node, args);
        return args->ahead;
    }
    size = (sizeof(*r) + args->len + args->data_len + 7u) & ~(size_t)7u;
    r = kzalloc(size + (signals ? FUSE_INTERRUPT_BYTES : 0));
    if (!r) {
        return NULL;
    }
    if (signals) {
        r->interrupt = (struct fuse_request *)(void *)((char *)r + size);
    }
    if (args->max) {
        r->reply = kmalloc(args->max);
        if (!r->reply) {
            kfree(r);
            return NULL;
        }
    }
    queue_request(fc, r, op, node, args);
    return r;
}

/** Give the connection its spare request and its message of forgets: 1, or 0
 * with no memory for them. */
static int spare_make(struct fuse_conn *fc)
{
    if (!fc->spare) {
        fc->spare =
            kmalloc(sizeof(*fc->spare) + FUSE_SPARE_IN + FUSE_SPARE_DATA + FUSE_SPARE_REPLY);
    }
    if (!fc->forgetting) {
        fc->forgetting = kzalloc(sizeof(*fc->forgetting) + sizeof(struct fuse_forget_body));
    }
    return fc->spare != NULL && fc->forgetting != NULL;
}

/** Whether the spare request is free or the connection has ended. */
static int spare_free(void *argument)
{
    const struct fuse_conn *fc = argument;

    return fc->state == FUSE_DEAD || !fc->spare_busy;
}

/** Queue a request in the connection's spare once no other uses it, which
 * SIGKILL does not wait for unless it is a write-back's: the request, or NULL
 * when it does not fit, the wait was ended or the connection has. It has no
 * room for an INTERRUPT, so that the daemon is told of no signal. May sleep. */
static struct fuse_request *enqueue_spare(struct fuse_conn *fc, uint32_t op, uint64_t node,
                                          const struct fuse_args *args)
{
    enum fuse_wait how = args->wait == FUSE_WAIT_WRITEBACK ? args->wait : FUSE_WAIT_KILL;
    struct fuse_request *r = fc->spare;
    uint32_t data = args->data_len ? FUSE_SPARE_DATA : 0;

    if (!r || args->len > FUSE_SPARE_IN || args->data_len > data ||
        args->max > FUSE_SPARE_DATA - data + FUSE_SPARE_REPLY) {
        return NULL;
    }
    while (!spare_free(fc)) {
        if (fuse_conn_wait(fc, &fc->clients, spare_free, fc, how, NULL) != 0) {
            return NULL;
        }
    }
    if (fc->state == FUSE_DEAD) {
        return NULL;
    }
    fc->spare_busy = 1;
    k_memset(r, 0, sizeof(*r));
    r->spare_of = fc;
    r->reply = (char *)(r + 1) + FUSE_SPARE_IN + data;
    queue_request(fc, r, op, node, args);
    return r;
}

/** Remove a request, publish its result, call its `done` and give up the
 * queue's reference. */
static void complete(struct fuse_conn *fc, struct fuse_request *r, int result)
{
    void (*done)(void *argument) = r->done;

    sleep_lock_assert(&fc->lock, "fuse: a request ended outside its connection's lock");
    *r->link = r->next;
    if (r->next) {
        r->next->link = r->link;
    } else {
        fc->tail = r->link;
    }
    request_set(fc, r, FUSE_DONE, r->ring_qid);
    r->result = result;
    fc->count--;
    r->done = NULL;
    if (done) {
        done(r->done_argument);
    }
    request_put(r);
    wq_wake_all(&fc->clients);
}

/** Keep the count of what a device read may take (`readable`) after a change of
 * the forgets or of the message that carries them. */
static void forgets_set(struct fuse_conn *fc)
{
    uint32_t due = fc->forgets && !fc->forgetting->refs;

    fc->readable += due - fc->forgets_due;
    fc->forgets_due = due;
}

/** Take the first forget off the list, which has one. */
static struct fuse_forget *forget_first(struct fuse_conn *fc)
{
    struct fuse_forget *f = fc->forgets;

    fc->forgets = f->next;
    if (!fc->forgets) {
        fc->forgets_tail = &fc->forgets;
    }
    return f;
}

/** End negotiation and all outstanding requests, waking every waiter. A
 * request under way ends with ECONNABORTED and a later one with `error`, as
 * Linux's `fuse_abort_conn` ends its lists and `fuse_get_req` refuses a
 * request on a connection that is no longer connected. The end is input to the
 * device's pollers, whose reads fail from here on, so an O_ASYNC there tells of
 * it as POLL_IN, as Linux's `fuse_abort_conn` does by `kill_fasync`. */
static void abort_with(struct fuse_conn *fc, int error)
{
    if (fc->state == FUSE_DEAD) {
        return;
    }
    fc->state = FUSE_DEAD;
    fc->error = error;
    while (fc->first) {
        complete(fc, fc->first, -ECONNABORTED);
    }
    while (fc->forgets) {
        kfree(forget_first(fc));
    }
    forgets_set(fc);
    if (fc->flags2 & FUSE_OVER_IO_URING) {
        fuse_uring_abort(fc);
    }
    wq_wake(&fc->device, WQ_DATA | WQ_HANGUP);
    wq_wake_all(&fc->clients);
    if (fc->kick) {
        fc->kick(fc->argument);
    }
}

struct fuse_conn *fuse_conn_new(void (*kick)(void *), void *argument)
{
    struct fuse_conn *fc = kzalloc(sizeof(*fc));

    if (fc) {
        sleep_lock_init(&fc->lock, &conn_locks, SLEEP_LOCK_FILE);
        fc->refs = 1;
        fc->pages_limit = FUSE_MAX_MAX_PAGES;
        fc->limit = FUSE_REQUEST_LIMIT;
        fc->congestion = 3 * FUSE_REQUEST_LIMIT / 4;
        fc->userns = &init_userns;
        fc->tail = &fc->first;
        fc->forgets_tail = &fc->forgets;
        fc->kick = kick;
        fc->argument = argument;
        if (current_proc) {
            fc->userns = (struct userns *)ns_of(current_proc, NS_USER);
            fc->pidns = (struct pidns *)ns_of(current_proc, NS_PID);
        }
    }
    return fc;
}

void fuse_conn_get(struct fuse_conn *fc)
{
    ref_get(&fc->refs);
}

void fuse_conn_device_add(struct fuse_conn *fc)
{
    ref_get(&fc->devices);
}

uint32_t fuse_conn_device_drop(struct fuse_conn *fc)
{
    return ref_add(&fc->devices, ~0u) - 1u;
}

int fuse_conn_unused(const struct fuse_conn *fc)
{
    return fc->state == FUSE_NEW && fc->refs == 1 && fc->devices == 1;
}

/** Free the connection whose record is at `head`, once no reader of the
 * cache of pages can be at its lock (`cache_shrink`). */
static void conn_free(struct rcu_head *head)
{
    kfree(head);
}

void fuse_conn_put(struct fuse_conn *fc)
{
    if (ref_put(&fc->refs)) {
        fuse_backing_table_free(fc->backing);
        kfree(fc->spare);
        kfree(fc->forgetting);
        wq_wake_free(&fc->device);
        if (fc->userns) {
            ns_put(&fc->userns->c);
        }
        if (fc->pidns) {
            ns_put(&fc->pidns->c);
        }
        call_rcu(&fc->rcu, conn_free);
    }
}

/** Offer the kernel's protocol version and the features it implements. */
static int queue_init(struct fuse_conn *fc, int extended)
{
    struct fuse_init_in in;
    struct fuse_args args = {0};
    struct fuse_request *r;

    k_memset(&in, 0, sizeof(in));
    in.major = FUSE_MAJOR;
    in.minor = FUSE_MINOR;
    in.max_readahead = FUSE_READAHEAD_MAX;
    in.flags = FUSE_OFFERED | (extended ? FUSE_INIT_EXT : 0);
    in.flags2 = extended ? FUSE_OFFERED2 | (fc->devices ? FUSE_OVER_IO_URING : 0) : 0;
    args.in = &in;
    args.len = extended ? sizeof(in) : 16u;
    r = enqueue(fc, FUSE_INIT, 0, &args, 0);
    if (!r) {
        return -ENOMEM;
    }
    offer(fc, r, 0);
    return 0;
}

int fuse_conn_start(struct fuse_conn *fc)
{
    int rc;

    fuse_conn_enter(fc);
    if (fc->state != FUSE_NEW) {
        rc = fc->state == FUSE_DEAD ? fc->error : -EBUSY;
        fuse_conn_leave(fc);
        return rc;
    }
    fc->state = FUSE_NEGOTIATING;
    rc = spare_make(fc) ? queue_init(fc, 1) : -ENOMEM;
    if (rc != 0) {
        fc->state = FUSE_NEW;
    }
    fuse_conn_leave(fc);
    return rc;
}

void fuse_conn_abort(struct fuse_conn *fc)
{
    fuse_conn_enter(fc);
    abort_with(fc, -ENOTCONN);
    fuse_conn_leave(fc);
}

struct wait_queue *fuse_conn_queue(struct fuse_conn *fc)
{
    return &fc->device;
}

int fuse_conn_readable(struct fuse_conn *fc)
{
    if (fc->state == FUSE_NEW) {
        return -EPERM;
    }
    if (fc->state == FUSE_DEAD) {
        return -ENODEV;
    }
    return fc->readable != 0;
}

/** Whether the next message is one of forgets: they are due, and the first came
 * before every request a device read may take. A reply to a RETRIEVE has the
 * daemon's own number in place of its turn (`fuse_send_as`), and may go on
 * either side of them. */
static int forgets_next(const struct fuse_conn *fc)
{
    const struct fuse_request *r = first_queued(fc);

    return fc->forgets_due && (!r || fc->forgets->unique < r->in.unique);
}

/** Put the first forgets, as many as one message of at most `room` bytes
 * carries, into the connection's message for them, a BATCH_FORGET, or before
 * protocol 7.16 a FORGET of one, as Linux's `fuse_read_forget` does: its
 * length, or -EMSGSIZE, with the first forget dropped, when `room` has none. */
static int take_forgets(struct fuse_conn *fc, uint32_t room, const struct fuse_in **message,
                        struct fuse_request **request)
{
    struct fuse_request *r = fc->forgetting;
    struct fuse_forget_body *body = (void *)(&r->in + 1);
    uint32_t item = fc->minor < 16 ? 0 : (uint32_t)sizeof(body->items[0]);
    uint32_t most = item ? FUSE_FORGET_BATCH : 1u;
    struct fuse_forget *f;

    k_memset(r, 0, sizeof(*r) + sizeof(*body));
    r->in.len = sizeof(r->in) + 8u;
    if (room < r->in.len + item) {
        kfree(forget_first(fc));
        forgets_set(fc);
        return -EMSGSIZE;
    }
    r->in.opcode = item ? FUSE_BATCH_FORGET : FUSE_FORGET;
    r->in.unique = fc->forgets->unique;
    while (fc->forgets && most-- && room - r->in.len >= item) {
        f = forget_first(fc);
        if (item) {
            body->items[body->count].node = f->node;
            body->items[body->count].count = f->count;
            body->count++;
        } else {
            r->in.nodeid = f->node;
            k_memcpy(body, &f->count, sizeof(f->count));
        }
        r->in.len += item;
        kfree(f);
    }
    r->state = FUSE_DELIVERING;
    r->noreply = 1;
    r->refs = 1;
    forgets_set(fc);
    *message = &r->in;
    *request = r;
    return (int)r->in.len;
}

/** `fuse_dequeue` with the connection's lock held. */
static int dequeue(struct fuse_conn *fc, uint32_t room, const struct fuse_in **message,
                   struct fuse_request **request)
{
    struct fuse_request *r;
    int rc = fuse_conn_readable(fc);

    if (rc <= 0) {
        return rc < 0 ? rc : -EAGAIN;
    }
    if (forgets_next(fc)) {
        return take_forgets(fc, room, message, request);
    }
    r = first_queued(fc);
    if (room < r->in.len) {
        if (r->in.opcode == FUSE_INIT) {
            abort_with(fc, -EPROTO);
        } else {
            complete(fc, r, -EIO);
        }
        return -EMSGSIZE;
    }
    request_set(fc, r, FUSE_DELIVERING, 0);
    r->refs++;
    *message = &r->in;
    *request = r;
    return (int)r->in.len;
}

int fuse_dequeue(struct fuse_conn *fc, uint32_t room, const struct fuse_in **message,
                 struct fuse_request **request)
{
    int rc;

    fuse_conn_enter(fc);
    rc = dequeue(fc, room, message, request);
    fuse_conn_leave(fc);
    return rc;
}

/** Queue the interruption of the request `owner`, which the daemon has, in the
 * room kept with it, whatever the queue's length. One whose INTERRUPT is still
 * on its way is sent no other. */
static void interrupt_request(struct fuse_conn *fc, struct fuse_request *owner)
{
    struct fuse_request *r = owner->interrupt;
    struct fuse_args args = {0};

    if (!r || r->refs != 0) {
        return;
    }
    args.in = &owner->in.unique;
    args.len = sizeof(owner->in.unique);
    k_memset(r, 0, FUSE_INTERRUPT_BYTES);
    r->owner = owner;
    owner->refs++;
    queue_request(fc, r, FUSE_INTERRUPT, 0, &args);
    r->interrupted = owner->in.unique;
    offer(fc, r, 0);
}

/** Mark `r` as with the daemon, which may answer it from now on, and send the
 * INTERRUPT of a signal that came to its client before (`request_wait`): an
 * INTERRUPT ahead of its request would name one the daemon does not know. */
static void has_request(struct fuse_conn *fc, struct fuse_request *r)
{
    r->state = FUSE_DELIVERED;
    if (r->signalled) {
        r->signalled = 0;
        interrupt_request(fc, r);
    }
}

void fuse_delivered(struct fuse_conn *fc, struct fuse_request *r, int error)
{
    fuse_conn_enter(fc);
    if (r == fc->forgetting) {
        r->refs = 0;
        forgets_set(fc);
        if (fc->forgets_due) {
            device_wake(fc);
        }
        fuse_conn_leave(fc);
        return;
    }
    if (r->state == FUSE_DELIVERING) {
        if (error && r->in.opcode == FUSE_INIT) {
            abort_with(fc, -EPROTO);
        } else if (error || r->noreply) {
            complete(fc, r, error);
        } else {
            has_request(fc, r);
        }
    }
    request_put(r);
    fuse_conn_leave(fc);
}

/** Find an outstanding request that takes a reply by its wire identity. A
 * NOTIFY_REPLY bears the identity the daemon chose, which may be any. */
static struct fuse_request *request_by_id(const struct fuse_conn *fc, uint64_t unique)
{
    struct fuse_request *r;

    for (r = fc->first; r && (r->in.unique != unique || r->noreply); r = r->next) {
    }
    return r;
}

struct fuse_uring *fuse_conn_uring(struct fuse_conn *fc)
{
    return &fc->ring;
}

int fuse_conn_uring_status(const struct fuse_conn *fc)
{
    if (fc->state == FUSE_DEAD) {
        return -ENOTCONN;
    }
    if (fc->state != FUSE_READY) {
        return -EAGAIN;
    }
    return (fc->flags2 & FUSE_OVER_IO_URING) ? 0 : -EOPNOTSUPP;
}

const struct fuse_in *fuse_conn_uring_take(struct fuse_conn *fc, unsigned int qid,
                                           uint32_t *op_size)
{
    struct fuse_request *r;

    for (r = fc->first; r; r = r->next) {
        if (r->state == FUSE_QUEUED && r->ring_qid == qid + 1u) {
            has_request(fc, r);
            *op_size = r->op_size;
            return &r->in;
        }
    }
    return NULL;
}

void fuse_conn_uring_fallback(struct fuse_conn *fc, unsigned int qid)
{
    struct fuse_request *r;
    int wake = 0;

    for (r = fc->first; r; r = r->next) {
        if (r->state == FUSE_QUEUED && r->ring_qid == qid + 1u) {
            request_set(fc, r, FUSE_QUEUED, 0);
            wake = 1;
        }
    }
    if (wake) {
        wq_wake(&fc->device, WQ_DATA);
    }
}

/** Release an interrupt that the daemon might answer only through the
 * original request. On local cancellation, still deliver a pending one. */
static void end_interrupt(struct fuse_conn *fc, uint64_t unique, int canceled)
{
    struct fuse_request *r;

    for (r = fc->first; r; r = r->next) {
        if (r->interrupted == unique) {
            if (canceled && r->state != FUSE_DELIVERED) {
                r->noreply = 1;
                r->interrupted = 0;
            } else {
                complete(fc, r, 0);
            }
            return;
        }
    }
}

/** Take the flags INIT's reply `out`, `len` bytes long, settles: those the
 * kernel offered and the daemon took, the ring transport only on a device
 * connection of protocol 7.42 or later, and passthrough only with a stack
 * depth Linux takes and without the writeback cache, as Linux's
 * `process_init_reply` drops it. */
static void init_flags(struct fuse_conn *fc, const struct fuse_init_out *out, uint32_t len)
{
    uint32_t offered2 = FUSE_OFFERED2;

    if (fc->devices && out->minor >= FUSE_RING_MINOR && !fc->init_retried) {
        offered2 |= FUSE_OVER_IO_URING;
    }
    fc->flags = out->flags & FUSE_OFFERED;
    fc->flags2 = (out->flags & FUSE_INIT_EXT) && len >= 36u ? out->flags2 & offered2 : 0;
    if ((fc->flags2 & FUSE_PASSTHROUGH) && len >= 56u && out->max_stack_depth > 0 &&
        out->max_stack_depth <= FUSE_STACK_MOST && !(fc->flags & FUSE_WRITEBACK_CACHE)) {
        fc->stack_depth = out->max_stack_depth;
    } else {
        fc->flags2 &= ~FUSE_PASSTHROUGH;
    }
}

/** Take what INIT's reply `out`, `len` bytes long, settles about transfers:
 * the flags (`init_flags`), the pages a request may carry, the readahead
 * window, the largest WRITE and the requests the daemon takes at once. */
static void init_limits(struct fuse_conn *fc, const struct fuse_init_out *out, uint32_t len)
{
    init_flags(fc, out, len);
    fc->max_pages = FUSE_DEFAULT_MAX_PAGES;
    if ((fc->flags & FUSE_MAX_PAGES) && len >= 30u && out->max_pages) {
        fc->max_pages = out->max_pages < FUSE_MAX_MAX_PAGES ? out->max_pages : FUSE_MAX_MAX_PAGES;
    }
    if (fc->max_pages > fc->pages_limit) {
        fc->max_pages = fc->pages_limit;
    }
    fc->max_readahead =
        out->max_readahead < FUSE_READAHEAD_MAX ? out->max_readahead & ~4095u : FUSE_READAHEAD_MAX;
    fc->max_write = 4096u;
    if (out->minor >= 9 && (out->flags & FUSE_BIG_WRITES) && out->max_write >= 4096u) {
        fc->max_write =
            out->max_write < fc->max_pages * 4096u ? out->max_write : fc->max_pages * 4096u;
    }
    if (out->max_background && out->max_background < fc->limit) {
        fc->limit = out->max_background;
    }
    if (out->congestion_threshold && out->congestion_threshold < fc->congestion) {
        fc->congestion = out->congestion_threshold;
    }
    if (fc->congestion > fc->limit) {
        fc->congestion = fc->limit;
    }
}

/** Finish negotiation or repeat INIT with the kernel's version when the
 * daemon reported a higher major version. */
static void init_reply(struct fuse_conn *fc, const void *body, uint32_t len, int error)
{
    struct fuse_init_out out;
    int rc;

    if (error || len < 8 || len > sizeof(out)) {
        abort_with(fc, -EPROTO);
        return;
    }
    k_memset(&out, 0, sizeof(out));
    k_memcpy(&out, body, len);
    if (out.major > FUSE_MAJOR && !fc->init_retried) {
        fc->init_retried = 1;
        rc = queue_init(fc, 0);
        if (rc) {
            abort_with(fc, rc);
        }
        return;
    }
    if (out.major != FUSE_MAJOR || out.minor < 8 || len < 24) {
        abort_with(fc, -EPROTO);
        return;
    }
    init_limits(fc, &out, len);
    k_barrier();
    fc->minor = out.minor < FUSE_MINOR ? out.minor : FUSE_MINOR;
    fc->state = FUSE_READY;
    wq_wake_all(&fc->clients);
}

#define FUSE_NAME_LIMIT 1024u /* Linux's FUSE_NAME_MAX */

/** Whether the record of a name notification, `head` bytes ending in a
 * name length, is followed by a name of that length and a NUL, as Linux's
 * `fuse_notify_inval_entry` and `fuse_notify_delete` require. */
static int notify_name_whole(const void *body, uint32_t len, uint32_t head)
{
    uint32_t name;

    if (len < head) {
        return 0;
    }
    name = ((const uint32_t *)body)[head / 4u - 2u];
    return name <= FUSE_NAME_LIMIT && len == head + name + 1u &&
           ((const char *)body)[head + name] == '\0';
}

/**
 * Take a notification, a message of the daemon with no identity whose error
 * field names its kind, once its record is whole, as Linux's `fuse_notify`
 * checks it: INVAL_INODE and RETRIEVE of their fixed size, POLL of a handle,
 * STORE of its header and the bytes it counts, and INVAL_ENTRY and DELETE
 * of a parent, a name length and a name ending in NUL; INVAL_ENTRY's flags
 * may hold only FUSE_EXPIRE_ONLY. The mount acts on it (`fuse_notify_fn`):
 * 0, or its error, -ENOENT for a node it does not hold. A
 * notification with no mount to act on is -ENOENT, a POLL 0. Any other kind
 * or a broken record is -EINVAL.
 */
static int notify(struct fuse_conn *fc, int32_t code, const void *body, uint32_t len)
{
    int whole;

    switch (code) {
    case FUSE_NOTIFY_POLL:
        whole = len == 8u;
        break;
    case FUSE_NOTIFY_INVAL_INODE:
        whole = len == sizeof(struct fuse_notify_inval_inode_out);
        break;
    case FUSE_NOTIFY_INVAL_ENTRY:
        whole = notify_name_whole(body, len, sizeof(struct fuse_notify_inval_entry_out)) &&
                !(((const struct fuse_notify_inval_entry_out *)body)->flags & ~FUSE_EXPIRE_ONLY);
        break;
    case FUSE_NOTIFY_DELETE:
        whole = notify_name_whole(body, len, sizeof(struct fuse_notify_delete_out));
        break;
    case FUSE_NOTIFY_STORE:
        whole = len >= sizeof(struct fuse_notify_store_out) &&
                len - sizeof(struct fuse_notify_store_out) ==
                    ((const struct fuse_notify_store_out *)body)->size;
        break;
    case FUSE_NOTIFY_RETRIEVE:
        whole = len == sizeof(struct fuse_notify_retrieve_out);
        break;
    default:
        whole = 0;
    }
    if (!whole) {
        return -EINVAL;
    }
    if (fc->notify) {
        return fc->notify(fc->notify_argument, code, body, len);
    }
    return code == FUSE_NOTIFY_POLL ? 0 : -ENOENT;
}

/* The body of a reply: whole at `at`, or in pieces of which `copy` puts the
 * first `len` bytes at `to`. */
struct reply_body {
    const void *at;
    void (*copy)(void *source, void *to, uint32_t len);
    void *source;
};

/** Finish the delivered request `r` with the reply `out` and its `len` body
 * bytes, which `reply` checked: 0, or -EINVAL for a body outside the size the
 * request takes. An INTERRUPT's EAGAIN asks again for a request still
 * outstanding. INIT's body is whole, since one in pieces is longer. */
static int answer(struct fuse_conn *fc, struct fuse_request *r, const struct fuse_out *out,
                  const struct reply_body *body, uint32_t len)
{
    struct fuse_request *of;
    uint64_t interrupted;
    int result;

    if (r->in.opcode == FUSE_INIT) {
        if (!out->error && (len < 8 || len > sizeof(struct fuse_init_out))) {
            return -EINVAL;
        }
        complete(fc, r, out->error);
        init_reply(fc, body->at, len, out->error);
        return 0;
    }
    if (!out->error && (len < r->min || len > r->max)) {
        return -EINVAL;
    }
    if (len && body->copy) {
        body->copy(body->source, r->reply, len);
    } else if (len) {
        k_memcpy(r->reply, body->at, len);
    }
    result = out->error ? out->error : (int)len;
    interrupted = r->interrupted;
    if (!interrupted) {
        end_interrupt(fc, r->in.unique, 0);
    }
    complete(fc, r, result);
    of = interrupted && result == -EAGAIN ? request_by_id(fc, interrupted) : NULL;
    if (of) {
        interrupt_request(fc, of);
    }
    return 0;
}

/** `fuse_reply` and `fuse_reply_parts` with the connection's lock held. */
static int reply(struct fuse_conn *fc, const struct fuse_out *out, const struct reply_body *body,
                 uint32_t len)
{
    struct fuse_request *r;

    if (out->len != sizeof(*out) + len || len > FUSE_MESSAGE_MAX - sizeof(*out)) {
        return -EINVAL;
    }
    if (out->unique == 0 && out->error > 0) {
        return fc->state == FUSE_READY && !body->copy ? notify(fc, out->error, body->at, len)
                                                      : -EINVAL;
    }
    if (out->error > 0 || out->error < -4095 || (out->error && len)) {
        return -EINVAL;
    }
    if (fc->state == FUSE_NEW || fc->state == FUSE_DEAD) {
        return -ENOENT;
    }
    r = request_by_id(fc, out->unique);
    if (!r || r->state != FUSE_DELIVERED || r->ring_qid) {
        return -ENOENT;
    }
    return answer(fc, r, out, body, len);
}

int fuse_reply(struct fuse_conn *fc, const struct fuse_out *out, const void *body, uint32_t len)
{
    struct reply_body whole;
    int rc;

    whole.at = body;
    whole.copy = NULL;
    whole.source = NULL;
    fuse_conn_enter(fc);
    rc = reply(fc, out, &whole, len);
    fuse_conn_leave(fc);
    return rc;
}

int fuse_reply_parts(struct fuse_conn *fc, const struct fuse_out *out, uint32_t len,
                     void (*copy)(void *source, void *to, uint32_t len), void *source)
{
    struct reply_body parts;
    int rc;

    parts.at = NULL;
    parts.copy = copy;
    parts.source = source;
    fuse_conn_enter(fc);
    rc = reply(fc, out, &parts, len);
    fuse_conn_leave(fc);
    return rc;
}

void fuse_conn_uring_reply(struct fuse_conn *fc, uint64_t id, const struct fuse_out *out,
                           uint32_t size, void (*copy)(void *, void *, uint32_t), void *source)
{
    struct fuse_request *r = request_by_id(fc, id);
    int result;

    if (!r || r->state != FUSE_DELIVERED || !r->ring_qid) {
        return;
    }
    if (out->unique != id || out->error > 0 || out->error < -4095 || (out->error && size) ||
        (!out->error && (size < r->min || size > r->max))) {
        result = -EIO;
    } else if (out->error) {
        result = out->error;
    } else {
        result = (int)size;
        if (size) {
            copy(source, r->reply, size);
        }
    }
    end_interrupt(fc, id, 0);
    complete(fc, r, result);
}

uint32_t fuse_reply_room(const struct fuse_request *r)
{
    if (r->in.opcode == FUSE_INIT) {
        return (uint32_t)(sizeof(struct fuse_out) + sizeof(struct fuse_init_out));
    }
    return (uint32_t)sizeof(struct fuse_out) + r->max;
}

void fuse_conn_limit_pages(struct fuse_conn *fc, uint32_t pages)
{
    if (pages == 0) {
        pages = 1;
    }
    fc->pages_limit = pages < FUSE_MAX_MAX_PAGES ? pages : FUSE_MAX_MAX_PAGES;
}

struct userns *fuse_conn_userns(const struct fuse_conn *fc)
{
    return fc->userns;
}

uint32_t fuse_conn_minor(const struct fuse_conn *fc)
{
    return fc->minor;
}

uint32_t fuse_conn_max_write(const struct fuse_conn *fc)
{
    return fc->max_write;
}

uint32_t fuse_conn_max_io(const struct fuse_conn *fc)
{
    return fc->max_pages * 4096u;
}

uint32_t fuse_conn_readahead(const struct fuse_conn *fc)
{
    return fc->max_readahead;
}

uint32_t fuse_conn_flags(const struct fuse_conn *fc, int second)
{
    return second ? fc->flags2 : fc->flags;
}

uint32_t fuse_conn_stack_depth(const struct fuse_conn *fc)
{
    return fc->stack_depth;
}

void **fuse_conn_backing(struct fuse_conn *fc)
{
    return &fc->backing;
}

void fuse_conn_set_notify(struct fuse_conn *fc, fuse_notify_fn fn, void *argument)
{
    fuse_conn_enter(fc);
    fc->notify = fn;
    fc->notify_argument = argument;
    fuse_conn_leave(fc);
}

/** Whether SIGKILL is pending for the current thread or its process. */
static int killed(void)
{
    return ((current_proc->sig_pending | current_proc->tg->pending) & KSIG_BIT(SIGKILL)) != 0;
}

/* A wait of `fuse_conn_wait` that SIGKILL ends. */
struct killable_wait {
    int (*cond)(void *argument);
    void *argument;
};

/** Whether the wait `argument` has what it waits for, or its thread is
 * killed. */
static int met_or_killed(void *argument)
{
    const struct killable_wait *w = argument;

    return w->cond(w->argument) || killed();
}

int fuse_conn_wait(struct fuse_conn *fc, struct wait_queue *wq, int (*cond)(void *argument),
                   void *argument, enum fuse_wait how, const char *name)
{
    int depth = fuse_conn_pause(fc), rc = 0;
    struct killable_wait w;

    if (how == FUSE_WAIT_SIGNAL) {
        rc = wq_wait_event_as(wq, cond, argument, name);
    } else if (how == FUSE_WAIT_KILL) {
        w.cond = cond;
        w.argument = argument;
        wq_wait_event_killable(wq, met_or_killed, &w, name);
        rc = killed() && !cond(argument) ? -EINTR : 0;
    } else {
        rc = wq_wait_event_nointr(wq, cond, argument);
    }
    fuse_conn_resume(fc, depth);
    return rc;
}

/** Whether the daemon has answered INIT or the connection has ended. */
static int init_done(void *argument)
{
    const struct fuse_conn *fc = argument;

    return fc->state == FUSE_READY || fc->state == FUSE_DEAD;
}

int fuse_conn_ready(struct fuse_conn *fc)
{
    int rc = 0;

    if (fc->state == FUSE_NEW) {
        return -ENOTCONN;
    }
    if (!init_done(fc)) {
        rc = fuse_conn_wait(fc, &fc->clients, init_done, fc, FUSE_WAIT_KILL, "fuse_wait_init");
    }
    return rc ? rc : fc->error;
}

/** Whether the connection can admit another ordinary request. */
static int request_room(void *argument)
{
    const struct fuse_conn *fc = argument;

    return fc->state == FUSE_DEAD || fc->count < fc->limit;
}

/** Wait for room for one more request, which SIGKILL ends unless `how` is a
 * write-back's: 0 or -EINTR. */
static int room_wait(struct fuse_conn *fc, enum fuse_wait how)
{
    int rc = 0;

    if (how == FUSE_WAIT_SIGNAL) {
        how = FUSE_WAIT_KILL;
    }
    while (rc == 0 && !request_room(fc)) {
        rc = fuse_conn_wait(fc, &fc->clients, request_room, fc, how, "fuse_wait_room");
    }
    return rc;
}

/** Whether the request has a result. */
static int request_done(void *argument)
{
    const struct fuse_request *r = argument;

    return r->state == FUSE_DONE;
}

/** Wait for the answer to `r` as `how` says, and return it. A signal other
 * than SIGKILL has the daemon sent an INTERRUPT, at once or as soon as it has
 * the request (`has_request`), and the wait goes on: the daemon alone knows
 * whether the work can be cut short, and answers EINTR if it is. SIGKILL ends
 * the wait, so that a client can die though its daemon gives no answer, and
 * takes back a request not yet delivered. */
static int request_wait(struct fuse_conn *fc, struct fuse_request *r, enum fuse_wait how)
{
    int rc = 0;

    if (r->state != FUSE_DONE) {
        rc = fuse_conn_wait(fc, &fc->clients, request_done, r, how, "request_wait_answer");
    }
    if (how == FUSE_WAIT_SIGNAL && rc != 0 && r->state != FUSE_DONE) {
        if (r->state == FUSE_DELIVERED) {
            interrupt_request(fc, r);
        } else {
            r->signalled = 1;
        }
        fuse_conn_wait(fc, &fc->clients, request_done, r, FUSE_WAIT_KILL, "request_wait_answer");
    }
    if (r->state != FUSE_DONE) {
        end_interrupt(fc, r->in.unique, 1);
        complete(fc, r, -EINTR);
    }
    return r->result;
}

/** `fuse_submit` with the connection's lock held. A killed thread asks for
 * nothing more, but for a write-back: it may have come here past a wait for
 * a lock of the VFS that its end cut short (`vfs_node_lock`). A request that
 * goes in the spare was refused nothing, so the marks of the call stay as they
 * were. */
static int submit(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args,
                  struct fuse_request **request)
{
    struct fuse_request *r;
    struct call_marks was;
    int rc = fuse_conn_ready(fc);

    if (rc != 0) {
        return rc;
    }
    if (args->min > args->max || args->max > FUSE_MESSAGE_MAX - sizeof(struct fuse_out) ||
        (args->max && !args->out)) {
        return -EINVAL;
    }
    if (args->wait != FUSE_WAIT_WRITEBACK && killed()) {
        return -EINTR;
    }
    rc = room_wait(fc, args->wait);
    if (rc || fc->error) {
        return rc ? rc : fc->error;
    }
    call_marks_keep(&was);
    r = enqueue(fc, op, node, args, args->wait == FUSE_WAIT_SIGNAL);
    if (!r && (args->spare || args->wait == FUSE_WAIT_WRITEBACK)) {
        r = enqueue_spare(fc, op, node, args);
        if (r) {
            call_marks_put(&was);
        } else if (!fc->error && args->wait != FUSE_WAIT_WRITEBACK && killed()) {
            return -EINTR;
        }
    }
    if (!r) {
        return fc->error ? fc->error : -ENOMEM;
    }
    r->min = args->min;
    r->max = args->max;
    r->refs++;
    offer(fc, r, 1);
    *request = r;
    return 0;
}

int fuse_submit(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args,
                struct fuse_request **request)
{
    int rc;

    fuse_conn_enter(fc);
    rc = submit(fc, op, node, args, request);
    fuse_conn_leave(fc);
    return rc;
}

/** Copy the `rc` bytes of the reply of `r`, which has ended, to the user
 * address `to`, with the connection's lock let go: the bytes copied, or
 * -EFAULT for none. */
static int reply_to_user(struct fuse_conn *fc, const struct fuse_request *r, void *to, int rc)
{
    int depth = fuse_conn_pause(fc);
    uint32_t left = (uint32_t)copy_to_user_left((void __user *)to, r->reply, (uint32_t)rc);

    fuse_conn_resume(fc, depth);
    return left == (uint32_t)rc ? -EFAULT : rc - (int)left;
}

int fuse_finish(struct fuse_conn *fc, struct fuse_request *r, const struct fuse_args *args)
{
    int rc;

    fuse_conn_enter(fc);
    rc = request_wait(fc, r, args ? args->wait : FUSE_WAIT_SIGNAL);
    if (rc > 0 && args) {
        if (args->out_user) {
            rc = reply_to_user(fc, r, args->out, rc);
        } else {
            k_memcpy(args->out, r->reply, (uint32_t)rc);
        }
    }
    request_put(r);
    fuse_conn_leave(fc);
    return rc;
}

int fuse_call(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args)
{
    struct fuse_request *r;
    int rc = fuse_submit(fc, op, node, args, &r);

    return rc ? rc : fuse_finish(fc, r, args);
}

/** `fuse_send_as` with the connection's lock held. */
static int send_as(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args,
                   uint64_t unique)
{
    struct fuse_request *r;

    if (fc->state != FUSE_READY) {
        return fc->error ? fc->error : -ENOTCONN;
    }
    r = enqueue(fc, op, node, args, 0);
    if (!r) {
        return -ENOMEM;
    }
    if (unique) {
        r->in.unique = unique;
    }
    r->noreply = 1;
    offer(fc, r, 0);
    return 0;
}

int fuse_send_as(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args,
                 uint64_t unique)
{
    int rc;

    fuse_conn_enter(fc);
    rc = send_as(fc, op, node, args, unique);
    fuse_conn_leave(fc);
    return rc;
}

/** `fuse_send_background` with the connection's lock held. */
static int send_background(struct fuse_conn *fc, uint32_t op, uint64_t node,
                           const struct fuse_args *args, void (*done)(void *argument),
                           void *argument)
{
    struct fuse_request *r;

    if (fc->state != FUSE_READY) {
        return fc->error ? fc->error : -ENOTCONN;
    }
    r = enqueue(fc, op, node, args, 0);
    if (!r) {
        return -ENOMEM;
    }
    r->min = args->min;
    r->max = args->max;
    r->done = done;
    r->done_argument = argument;
    offer(fc, r, 1);
    return 0;
}

int fuse_send_background(struct fuse_conn *fc, uint32_t op, uint64_t node,
                         const struct fuse_args *args, void (*done)(void *argument), void *argument)
{
    int rc;

    fuse_conn_enter(fc);
    rc = send_background(fc, op, node, args, done, argument);
    fuse_conn_leave(fc);
    return rc;
}

int fuse_send(struct fuse_conn *fc, uint32_t op, uint64_t node, const void *in, uint32_t len)
{
    struct fuse_args args = {0};

    args.in = in;
    args.len = len;
    return fuse_send_as(fc, op, node, &args, 0);
}

void fuse_forget(struct fuse_conn *fc, struct fuse_forget *f, uint64_t node, uint64_t count)
{
    fuse_conn_enter(fc);
    if (fc->state != FUSE_READY || !count) {
        fuse_conn_leave(fc);
        kfree(f);
        return;
    }
    f->next = NULL;
    f->node = node;
    f->count = count;
    f->unique = ++fc->unique;
    *fc->forgets_tail = f;
    fc->forgets_tail = &f->next;
    forgets_set(fc);
    device_wake(fc);
    fuse_conn_leave(fc);
}

uint32_t fuse_conn_waiting(const struct fuse_conn *fc)
{
    return fc->count;
}

uint32_t fuse_conn_limit(const struct fuse_conn *fc, int threshold)
{
    return threshold ? fc->congestion : fc->limit;
}

int fuse_conn_set_limit(struct fuse_conn *fc, int threshold, uint32_t value)
{
    fuse_conn_enter(fc);
    if (!value || value > FUSE_REQUEST_LIMIT || (threshold && value > fc->limit)) {
        fuse_conn_leave(fc);
        return -EINVAL;
    }
    if (threshold) {
        fc->congestion = value;
    } else {
        fc->limit = value;
        if (fc->congestion > value) {
            fc->congestion = value;
        }
        wq_wake_all(&fc->clients);
    }
    fuse_conn_leave(fc);
    return 0;
}
