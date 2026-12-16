/* The FUSE request queue, negotiation, cancellation and reply validation. */

#include "connection.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../mm/usercopy.h"
#include "../../proc/ns.h"
#include "../../proc/tgroup.h"
#include "../../proc/wait_queue.h"

#define FUSE_REQUEST_LIMIT 64u
#define FUSE_QUEUE_LIMIT   (2u * FUSE_REQUEST_LIMIT)

enum fuse_state { FUSE_NEW, FUSE_NEGOTIATING, FUSE_READY, FUSE_DEAD };

enum fuse_request_state { FUSE_QUEUED, FUSE_DELIVERING, FUSE_DELIVERED, FUSE_DONE };

struct fuse_request {
    struct fuse_request *next;
    struct fuse_request **link;
    enum fuse_request_state state;
    uint32_t refs;        /* one at each of the queue, caller and transport */
    uint32_t min, max;    /* success reply body size */
    void *reply;          /* kernel copy, never an address in the client */
    uint64_t interrupted; /* identity named by an INTERRUPT */
    int result;
    int noreply;
    struct fuse_in in; /* request body follows in memory */
};

struct fuse_conn {
    uint32_t refs;
    uint32_t devices; /* open descriptions of /dev/fuse that serve it */
    enum fuse_state state;
    int error; /* negative errno of the ended connection */
    uint32_t minor;
    uint32_t max_write;
    int init_retried;
    uint32_t count;
    uint32_t limit, congestion;
    uint64_t unique;
    struct userns *userns;
    struct pidns *pidns;
    struct fuse_request *first;
    struct fuse_request **tail;
    wait_queue_t device;
    wait_queue_t clients;
    void (*kick)(void *);
    void *argument;
};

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

/** Drop the caller's reference to a request. */
static void request_put(struct fuse_request *r)
{
    if (--r->refs == 0) {
        kfree(r->reply);
        kfree(r);
    }
}

/** Return the first request the transport has yet to receive. */
static struct fuse_request *first_queued(const struct fuse_conn *fc)
{
    struct fuse_request *r;

    for (r = fc->first; r && r->state != FUSE_QUEUED; r = r->next) {
    }
    return r;
}

/** Wake a device reader, and tell a transport that has a worker of its own. */
static void kick_transport(struct fuse_conn *fc)
{
    wq_wake(&fc->device, WQ_DATA);
    if (fc->kick) {
        fc->kick(fc->argument);
    }
}

/** Allocate and enqueue the request and its wire body. The queue takes the
 * initial reference. The identity field is shared by both architectures. */
static struct fuse_request *enqueue(struct fuse_conn *fc, uint32_t op, uint64_t node,
                                    const struct fuse_args *args)
{
    struct fuse_request *r;
    char *wire;
    uint32_t len = args->len;
    uint32_t data_len = args->data_len;

    if (fc->count >= FUSE_QUEUE_LIMIT || len > FUSE_MESSAGE_MAX - sizeof(r->in) ||
        data_len > FUSE_MESSAGE_MAX - sizeof(r->in) - len) {
        return NULL;
    }
    r = kzalloc(sizeof(*r) + len + data_len);
    if (!r) {
        return NULL;
    }
    if (args->max) {
        r->reply = kmalloc(args->max);
        if (!r->reply) {
            kfree(r);
            return NULL;
        }
    }
    r->refs = 1;
    r->in.len = sizeof(r->in) + len + data_len;
    r->in.opcode = op;
    r->in.unique = ++fc->unique;
    r->in.nodeid = node;
    if (current_proc && op != FUSE_INIT) {
        r->in.uid = ns_uid_from_kernel(fc->userns, proc_fsuid(current_proc));
        r->in.gid = ns_gid_from_kernel(fc->userns, proc_fsgid(current_proc));
        r->in.pid = wire_pid(fc);
    }
    wire = (char *)(&r->in + 1);
    if (len) {
        k_memcpy(wire, args->in, len);
    }
    if (data_len) {
        k_memcpy(wire + len, args->data, data_len);
    }
    r->link = fc->tail;
    *r->link = r;
    fc->tail = &r->next;
    fc->count++;
    return r;
}

/** Remove a request, publish its result and give up the queue's reference. */
static void complete(struct fuse_conn *fc, struct fuse_request *r, int result)
{
    *r->link = r->next;
    if (r->next) {
        r->next->link = r->link;
    } else {
        fc->tail = r->link;
    }
    r->state = FUSE_DONE;
    r->result = result;
    fc->count--;
    request_put(r);
    wq_wake_all(&fc->clients);
}

/** End negotiation and all outstanding requests, waking every waiter. A
 * request under way ends with ECONNABORTED and a later one with `error`, as
 * Linux's `fuse_abort_conn` ends its lists and `fuse_get_req` refuses a
 * request on a connection that is no longer connected. */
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
    wq_wake(&fc->device, WQ_HANGUP);
    wq_wake_all(&fc->clients);
}

struct fuse_conn *fuse_conn_new(void (*kick)(void *), void *argument)
{
    struct fuse_conn *fc = kzalloc(sizeof(*fc));

    if (fc) {
        fc->refs = 1;
        fc->limit = FUSE_REQUEST_LIMIT;
        fc->congestion = 3 * FUSE_REQUEST_LIMIT / 4;
        fc->userns = &init_userns;
        fc->tail = &fc->first;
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
    fc->refs++;
}

void fuse_conn_device_add(struct fuse_conn *fc)
{
    fc->devices++;
}

uint32_t fuse_conn_device_drop(struct fuse_conn *fc)
{
    return --fc->devices;
}

int fuse_conn_unused(const struct fuse_conn *fc)
{
    return fc->state == FUSE_NEW && fc->refs == 1 && fc->devices == 1;
}

void fuse_conn_put(struct fuse_conn *fc)
{
    if (--fc->refs == 0) {
        wq_wake_free(&fc->device);
        if (fc->userns) {
            ns_put(&fc->userns->c);
        }
        if (fc->pidns) {
            ns_put(&fc->pidns->c);
        }
        kfree(fc);
    }
}

/** Offer the kernel's protocol version and the features it implements. */
static int queue_init(struct fuse_conn *fc, int extended)
{
    struct fuse_init_in in;
    struct fuse_args args = {0};

    k_memset(&in, 0, sizeof(in));
    in.major = FUSE_MAJOR;
    in.minor = FUSE_MINOR;
    in.flags = FUSE_BIG_WRITES | (extended ? FUSE_INIT_EXT : 0);
    args.in = &in;
    args.len = extended ? sizeof(in) : 16u;
    if (!enqueue(fc, FUSE_INIT, 0, &args)) {
        return -ENOMEM;
    }
    kick_transport(fc);
    return 0;
}

int fuse_conn_start(struct fuse_conn *fc)
{
    int rc;

    if (fc->state != FUSE_NEW) {
        return fc->state == FUSE_DEAD ? fc->error : -EBUSY;
    }
    fc->state = FUSE_NEGOTIATING;
    rc = queue_init(fc, 1);
    if (rc != 0) {
        abort_with(fc, rc);
    }
    return rc;
}

void fuse_conn_abort(struct fuse_conn *fc)
{
    abort_with(fc, -ENOTCONN);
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
    return first_queued(fc) != NULL;
}

int fuse_dequeue(struct fuse_conn *fc, uint32_t room, const struct fuse_in **message,
                 struct fuse_request **request)
{
    struct fuse_request *r;
    int rc = fuse_conn_readable(fc);

    if (rc <= 0) {
        return rc < 0 ? rc : -EAGAIN;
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
    r->state = FUSE_DELIVERING;
    r->refs++;
    *message = &r->in;
    *request = r;
    return (int)r->in.len;
}

void fuse_delivered(struct fuse_conn *fc, struct fuse_request *r, int error)
{
    if (r->state == FUSE_DELIVERING) {
        if (error && r->in.opcode == FUSE_INIT) {
            abort_with(fc, -EPROTO);
        } else if (error || r->noreply) {
            complete(fc, r, error);
        } else {
            r->state = FUSE_DELIVERED;
        }
    }
    request_put(r);
}

/** Find an outstanding request by its wire identity. */
static struct fuse_request *request_by_id(const struct fuse_conn *fc, uint64_t unique)
{
    struct fuse_request *r;

    for (r = fc->first; r && r->in.unique != unique; r = r->next) {
    }
    return r;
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
    fc->minor = out.minor < FUSE_MINOR ? out.minor : FUSE_MINOR;
    fc->max_write = 4096u;
    if (fc->minor >= 9 && (out.flags & FUSE_BIG_WRITES) && out.max_write >= 4096u) {
        fc->max_write = out.max_write < FUSE_IO_MAX ? out.max_write : FUSE_IO_MAX;
    }
    if (out.max_background && out.max_background < fc->limit) {
        fc->limit = out.max_background;
    }
    if (out.congestion_threshold && out.congestion_threshold < fc->congestion) {
        fc->congestion = out.congestion_threshold;
    }
    if (fc->congestion > fc->limit) {
        fc->congestion = fc->limit;
    }
    fc->state = FUSE_READY;
    wq_wake_all(&fc->clients);
}

/** Queue the interruption of an already delivered or delivering request. */
static void interrupt_request(struct fuse_conn *fc, uint64_t unique)
{
    struct fuse_args args = {0};
    struct fuse_request *r;

    args.in = &unique;
    args.len = sizeof(unique);
    r = enqueue(fc, FUSE_INTERRUPT, 0, &args);

    if (r) {
        r->interrupted = unique;
        kick_transport(fc);
    }
}

#define FUSE_NAME_LIMIT         1024u /* Linux's FUSE_NAME_MAX */
#define FUSE_NOTIFY_INVAL_INODE 2
#define FUSE_NOTIFY_INVAL_ENTRY 3
#define FUSE_NOTIFY_DELETE      6

/**
 * Take a notification, a message of the daemon with no identity whose error
 * field names its kind. The kernel caches no attributes, names or pages, so
 * the three that drop cached state find nothing to drop and succeed once
 * their records are whole, as Linux's do for a node it has no inode of:
 * INVAL_INODE of 24 bytes, and INVAL_ENTRY and DELETE of a parent, a name
 * length and a name ending in NUL. Any other kind is -EINVAL.
 */
static int notify(int32_t code, const void *body, uint32_t len)
{
    const uint32_t *word = body;
    uint32_t head = code == FUSE_NOTIFY_DELETE ? 24u : 16u;
    uint32_t name;

    switch (code) {
    case FUSE_NOTIFY_INVAL_INODE:
        return len == 24u ? 0 : -EINVAL;
    case FUSE_NOTIFY_INVAL_ENTRY:
    case FUSE_NOTIFY_DELETE:
        if (len < head) {
            return -EINVAL;
        }
        name = word[head / 4u - 2u]; /* the parent, then the child for DELETE */
        if (name > FUSE_NAME_LIMIT || len != head + name + 1u ||
            ((const char *)body)[head + name] != '\0') {
            return -EINVAL;
        }
        return 0;
    default:
        return -EINVAL;
    }
}

/** Finish the delivered request `r` with the reply `out` and its `len` body
 * bytes, which `fuse_reply` checked: 0, or -EINVAL for a body outside the
 * size the request takes. An INTERRUPT's EAGAIN asks again for a request
 * still outstanding. */
static int answer(struct fuse_conn *fc, struct fuse_request *r, const struct fuse_out *out,
                  const void *body, uint32_t len)
{
    uint64_t interrupted;
    int result;

    if (r->in.opcode == FUSE_INIT) {
        if (!out->error && (len < 8 || len > sizeof(struct fuse_init_out))) {
            return -EINVAL;
        }
        complete(fc, r, out->error);
        init_reply(fc, body, len, out->error);
        return 0;
    }
    if (!out->error && (len < r->min || len > r->max)) {
        return -EINVAL;
    }
    if (len) {
        k_memcpy(r->reply, body, len);
    }
    result = out->error ? out->error : (int)len;
    interrupted = r->interrupted;
    if (!interrupted) {
        end_interrupt(fc, r->in.unique, 0);
    }
    complete(fc, r, result);
    if (interrupted && result == -EAGAIN && request_by_id(fc, interrupted)) {
        interrupt_request(fc, interrupted);
    }
    return 0;
}

int fuse_reply(struct fuse_conn *fc, const struct fuse_out *out, const void *body, uint32_t len)
{
    struct fuse_request *r;

    if (out->len != sizeof(*out) + len || len > FUSE_MESSAGE_MAX - sizeof(*out)) {
        return -EINVAL;
    }
    if (out->unique == 0 && out->error > 0) {
        return fc->state == FUSE_READY ? notify(out->error, body, len) : -EINVAL;
    }
    if (out->error > 0 || out->error < -4095 || (out->error && len)) {
        return -EINVAL;
    }
    if (fc->state == FUSE_NEW || fc->state == FUSE_DEAD) {
        return -ENOENT;
    }
    r = request_by_id(fc, out->unique);
    if (!r || r->state != FUSE_DELIVERED) {
        return -ENOENT;
    }
    return answer(fc, r, out, body, len);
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

/** Whether the daemon has answered INIT or the connection has ended. */
static int init_done(void *argument)
{
    const struct fuse_conn *fc = argument;

    return fc->state == FUSE_READY || fc->state == FUSE_DEAD;
}

int fuse_conn_ready(struct fuse_conn *fc)
{
    int rc;

    if (fc->state == FUSE_NEW) {
        return -ENOTCONN;
    }
    rc = wq_wait_event_as(&fc->clients, init_done, fc, "fuse_wait_init");
    return rc ? rc : fc->error;
}

/** Whether the connection can admit another ordinary request. */
static int request_room(void *argument)
{
    const struct fuse_conn *fc = argument;

    return fc->state == FUSE_DEAD || fc->count < fc->limit;
}

/** Whether the request has a result. */
static int request_done(void *argument)
{
    const struct fuse_request *r = argument;

    return r->state == FUSE_DONE;
}

/** A sent request can wait for the daemon after interruption, but the
 * client's death ends the wait even if the daemon gives no reply. */
static int request_done_or_killed(void *argument)
{
    return request_done(argument) ||
           ((current_proc->sig_pending | current_proc->tg->pending) & KSIG_BIT(SIGKILL)) != 0;
}

/** Wait first for a reply or signal. Once the daemon has the request, send
 * INTERRUPT and wait for its answer to the original request or SIGKILL. */
static int request_wait(struct fuse_conn *fc, struct fuse_request *r)
{
    int rc = wq_wait_event_as(&fc->clients, request_done, r, "request_wait_answer");

    if (rc != 0 && r->state != FUSE_DONE && r->state != FUSE_QUEUED) {
        interrupt_request(fc, r->in.unique);
        wq_wait_event_killable(&fc->clients, request_done_or_killed, r, "request_wait_answer");
    }
    if (r->state != FUSE_DONE) {
        end_interrupt(fc, r->in.unique, 1);
        complete(fc, r, rc ? rc : -EINTR);
    }
    return r->result;
}

int fuse_call(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args)
{
    struct fuse_request *r;
    int rc = fuse_conn_ready(fc);

    if (rc != 0) {
        return rc;
    }
    if (args->min > args->max || args->max > FUSE_MESSAGE_MAX - sizeof(struct fuse_out) ||
        (args->max && !args->out)) {
        return -EINVAL;
    }
    rc = wq_wait_event_as(&fc->clients, request_room, fc, "fuse_wait_room");
    if (rc || fc->error) {
        return rc ? rc : fc->error;
    }
    r = enqueue(fc, op, node, args);
    if (!r) {
        return -ENOMEM;
    }
    r->min = args->min;
    r->max = args->max;
    r->refs++;
    kick_transport(fc);
    rc = request_wait(fc, r);
    if (rc > 0) {
        if (args->out_user) {
            uint32_t left =
                (uint32_t)copy_to_user_left((void __user *)args->out, r->reply, (uint32_t)rc);
            rc = left == (uint32_t)rc ? -EFAULT : rc - (int)left;
        } else {
            k_memcpy(args->out, r->reply, (uint32_t)rc);
        }
    }
    request_put(r);
    return rc;
}

int fuse_send(struct fuse_conn *fc, uint32_t op, uint64_t node, const void *in, uint32_t len)
{
    struct fuse_args args = {0};
    struct fuse_request *r;

    if (fc->state != FUSE_READY) {
        return fc->error ? fc->error : -ENOTCONN;
    }
    args.in = in;
    args.len = len;
    r = enqueue(fc, op, node, &args);
    if (!r) {
        return -ENOMEM;
    }
    r->noreply = 1;
    kick_transport(fc);
    return 0;
}

#define FUSE_FORGET_BATCH 16u

struct fuse_forget_body {
    uint32_t count, padding;
    struct {
        uint64_t node, count;
    } items[FUSE_FORGET_BATCH];
};

/** Find the latest queued batch that can take one more forget. */
static struct fuse_request *queued_forget(const struct fuse_conn *fc)
{
    struct fuse_request *r, *batch = NULL;

    for (r = fc->first; r; r = r->next) {
        if (r->state == FUSE_QUEUED && r->in.opcode == FUSE_BATCH_FORGET &&
            r->in.len < sizeof(r->in) + sizeof(struct fuse_forget_body)) {
            batch = r;
        }
    }
    return batch;
}

int fuse_forget(struct fuse_conn *fc, uint64_t node, uint64_t count)
{
    struct fuse_forget_body *body;
    struct fuse_args args = {0};
    struct fuse_request *r;
    uint32_t i;

    if (fc->state != FUSE_READY || fc->minor < 16) {
        return fuse_send(fc, FUSE_FORGET, node, &count, sizeof(count));
    }
    r = queued_forget(fc);
    if (!r) {
        struct fuse_forget_body space;

        k_memset(&space, 0, sizeof(space));
        args.in = &space;
        args.len = sizeof(space);
        r = enqueue(fc, FUSE_BATCH_FORGET, 0, &args);
        if (!r) {
            return -ENOMEM;
        }
        r->noreply = 1;
        r->in.len = sizeof(r->in) + 8u;
    }
    body = (void *)(&r->in + 1);
    i = body->count++;
    body->items[i].node = node;
    body->items[i].count = count;
    r->in.len += sizeof(body->items[0]);
    kick_transport(fc);
    return 0;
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
    if (!value || value > FUSE_REQUEST_LIMIT || (threshold && value > fc->limit)) {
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
    return 0;
}
