/*
 * queue.c: FUSE requests on a virtio file system device's queues, and the
 * worker thread that moves them between each mount's connection and its
 * device.
 */

#include "virtiofs.h"

#include "../fuse/protocol.h"
#include "../../arch/arch.h"
#include "../../klog.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../proc/mutex.h"
#include "../../proc/process.h"
#include "../../proc/refusal.h"
#include "../../virtio/virtio.h"

#define VFS_PAGE 4096u

/* A request on its way to the device and back: the message, in pages the
 * device reads, and room for the reply, in pages it writes. */
struct virtiofs_req {
    struct virtiofs_req *next;     /* the device's list of returned requests */
    struct virtiofs_req *all_next; /* the device's list of all */
    struct virtiofs_req **all_link;
    struct fuse_request *freq; /* the connection's request until it is sent */
    uint64_t unique;           /* the message's identity */
    uint32_t opcode;           /* the message's operation */
    uint32_t out_len;          /* bytes of the message */
    uint32_t in_room;          /* bytes the device may write, 0 for none */
    uint32_t got;              /* bytes the device wrote */
    uint32_t out_pages, in_pages;
    uint64_t *addr;       /* the device's address of each page */
    struct virtio_sg *sg; /* a segment for each page */
    void **page;          /* each page, the message's first */
};

/* The worker's queue, whether some device has work, and the worker, which is
 * made once under `worker_mutex`. */
static wait_queue_t worker_wq;
static volatile int worker_due;
static process_t *worker;
static struct mutex worker_mutex = {0,
                                    -1,
                                    0,
                                    {0}
#ifdef RACH2_LOCKDEP
                                    ,
                                    LOCKDEP_MAP_STATIC("virtiofs_worker")
#endif
};

/** Pages of `bytes` bytes. */
static uint32_t pages_of(uint32_t bytes)
{
    return bytes / VFS_PAGE + (bytes % VFS_PAGE != 0);
}

/** A page the device reaches, with its address in `*addr`, from the spare
 * pages or the transport; NULL when none is left. */
static void *page_get(struct virtiofs *v, uint64_t *addr)
{
    if (v->spares) {
        v->spares--;
        *addr = v->spare_addr[v->spares];
        return v->spare[v->spares];
    }
    return virtio_dma_alloc(v->dev, VFS_PAGE, addr);
}

/** Keep the page `p` at `addr` for a later request, or give it back. */
static void page_put(struct virtiofs *v, void *p, uint64_t addr)
{
    if (v->spares < VIRTIOFS_SPARE_PAGES) {
        v->spare[v->spares] = p;
        v->spare_addr[v->spares] = addr;
        v->spares++;
    } else {
        virtio_dma_free(v->dev, p, VFS_PAGE);
    }
}

/** Free `r` and its pages, taking it off the device's list. */
static void req_free(struct virtiofs *v, struct virtiofs_req *r)
{
    uint32_t i;

    for (i = 0; i < r->out_pages + r->in_pages; i++) {
        if (r->page[i]) {
            page_put(v, r->page[i], r->addr[i]);
        }
    }
    if (r->all_link) {
        *r->all_link = r->all_next;
        if (r->all_next) {
            r->all_next->all_link = r->all_link;
        }
    }
    kfree(r);
}

/**
 * A request of the `out_len` bytes of `message` and room for an answer of
 * `in_room` bytes, its segments made, on the device's list; or NULL when
 * memory is short. The message is copied, so the connection's copy may go
 * once this returns.
 */
static struct virtiofs_req *req_make(struct virtiofs *v, const struct fuse_in *message,
                                     uint32_t out_len, uint32_t in_room)
{
    uint32_t out = pages_of(out_len), in = pages_of(in_room), n = out + in, i, left;
    struct virtiofs_req *r;
    const char *from = (const char *)message;

    r = kzalloc(sizeof(*r) + n * (sizeof(uint64_t) + sizeof(struct virtio_sg) + sizeof(void *)));
    if (!r) {
        return NULL;
    }
    r->addr = (uint64_t *)(r + 1);
    r->sg = (struct virtio_sg *)(r->addr + n);
    r->page = (void **)(r->sg + n);
    r->unique = message->unique;
    r->opcode = message->opcode;
    r->out_len = out_len;
    r->in_room = in_room;
    r->out_pages = out;
    r->in_pages = in;
    r->all_next = v->all;
    if (r->all_next) {
        r->all_next->all_link = &r->all_next;
    }
    r->all_link = &v->all;
    v->all = r;
    for (i = 0; i < n; i++) {
        r->page[i] = page_get(v, &r->addr[i]);
        if (!r->page[i]) {
            req_free(v, r);
            return NULL;
        }
    }
    left = out_len;
    for (i = 0; i < out; i++) {
        uint32_t len = left < VFS_PAGE ? left : VFS_PAGE;

        k_memcpy(r->page[i], from, len);
        r->sg[i].addr = r->addr[i];
        r->sg[i].len = len;
        from += len;
        left -= len;
    }
    for (left = in_room; i < n; i++) {
        r->sg[i].addr = r->addr[i];
        r->sg[i].len = left < VFS_PAGE ? left : VFS_PAGE;
        left -= r->sg[i].len;
    }
    return r;
}

/** End the sent request `unique` of `v`'s connection with `error`, 0 or a
 * negative errno, as if the daemon had answered so. */
static void end_sent(struct virtiofs *v, uint64_t unique, int error)
{
    struct fuse_out out;

    out.len = sizeof(out);
    out.error = error;
    out.unique = unique;
    (void)fuse_reply(v->fc, &out, NULL, 0);
}

/** End the sent request `unique` with `error`, for a reply that cannot be
 * passed on. */
static void fail_sent(struct virtiofs *v, uint64_t unique, int error)
{
    v->failed++;
    end_sent(v, unique, error);
}

/** Copy the first `len` bytes of the body of the reply in the request `source`
 * to `to`, from the pages the device wrote, the header before them. */
static void body_copy(void *source, void *to, uint32_t len)
{
    const struct virtiofs_req *r = source;
    uint32_t i = r->out_pages, from = (uint32_t)sizeof(struct fuse_out), at = 0, n;

    while (at < len) {
        n = len - at < VFS_PAGE - from ? len - at : VFS_PAGE - from;
        k_memcpy((char *)to + at, (const char *)r->page[i] + from, n);
        at += n;
        from = 0;
        i++;
    }
}

/**
 * Pass the reply the device wrote into `r` to the connection. A reply that
 * is shorter than its header, longer than the room or than what the device
 * wrote, or that names another request, ends the request with EIO, as does
 * one the connection refuses as malformed; a reply to a request the client
 * has given up is refused by the connection and dropped. DESTROY returned
 * with nothing written is done: virtiofsd writes no reply to it.
 */
static void answer(struct virtiofs *v, struct virtiofs_req *r)
{
    struct fuse_out out;
    uint32_t len;
    int rc;

    if (r->got == 0 && r->opcode == FUSE_DESTROY) {
        end_sent(v, r->unique, 0);
        return;
    }
    k_memset(&out, 0, sizeof(out));
    if (r->got >= sizeof(out)) {
        k_memcpy(&out, r->page[r->out_pages], sizeof(out));
    }
    if (out.len < sizeof(out) || out.len > r->got || out.len > r->in_room ||
        out.unique != r->unique) {
        if (v->refused++ == 0) {
            klog(KLOG_WARN, "virtiofs", "refused: %s: a reply of %u bytes to request %u", v->tag,
                 (unsigned)r->got, (unsigned)r->unique);
        }
        fail_sent(v, r->unique, -EIO);
        return;
    }
    len = out.len - (uint32_t)sizeof(out);
    if (out.len > VFS_PAGE) {
        rc = fuse_reply_parts(v->fc, &out, len, body_copy, r);
    } else {
        rc = fuse_reply(v->fc, &out, (const struct fuse_out *)r->page[r->out_pages] + 1, len);
    }
    if (rc == -EINVAL) {
        if (v->refused++ == 0) {
            klog(KLOG_WARN, "virtiofs", "refused: %s: a malformed reply to request %u", v->tag,
                 (unsigned)r->unique);
        }
        fail_sent(v, r->unique, -EIO);
    } else if (rc == 0) {
        v->answered++;
    }
}

/** Put `r` on the queue `q`: 0 with the connection told it is delivered,
 * -ENOSPC when the queue has no room now, or the error with which the
 * request was given back to the connection. */
static int submit(struct virtiofs *v, struct virtiofs_queue *q, struct virtiofs_req *r)
{
    int rc = virtqueue_add(q->vq, r->sg, r->out_pages, r->in_pages, r);

    if (rc == -ENOSPC) {
        return rc;
    }
    if (r->freq) {
        fuse_delivered(v->fc, r->freq, rc);
        r->freq = NULL;
    }
    if (rc != 0) {
        v->failed++;
        req_free(v, r);
        return rc;
    }
    v->sent++;
    q->added = 1;
    return 0;
}

/** The queue for a message of `opcode`: forgets on the high-priority queue,
 * as Linux sends them, and the rest on the request queues in turn. */
static struct virtiofs_queue *queue_for(struct virtiofs *v, uint32_t opcode)
{
    if (opcode == FUSE_FORGET || opcode == FUSE_BATCH_FORGET) {
        return &v->q[0];
    }
    v->turn = (v->turn + 1u) % v->nreq;
    return &v->q[1u + v->turn];
}

/** Whether a queue holds a request it had no room for. */
static int held_any(const struct virtiofs *v)
{
    uint32_t i;

    for (i = 0; i <= v->nreq; i++) {
        if (v->q[i].held) {
            return 1;
        }
    }
    return 0;
}

/** `req_make` that waits for reclaim when it is refused memory
 * (`refusal_wait_work`): the program that asked waits in another thread, whose
 * call was refused nothing and would end with the error. */
static struct virtiofs_req *req_make_waiting(struct virtiofs *v, const struct fuse_in *message,
                                             uint32_t out_len, uint32_t in_room)
{
    struct virtiofs_req *r;
    uint64_t since = 0;

    do {
        refusals_forget();
        r = req_make(v, message, out_len, in_room);
    } while (!r && refusal_wait_work(&since));
    return r;
}

/**
 * Send the requests that waited for room, then take requests from the
 * connection and send them until it has none or a queue is full. INTERRUPT
 * is given back with ENOSYS, as Linux's virtiofs sends none: the client's
 * wait goes on until the answer, or until SIGKILL.
 */
static void send_more(struct virtiofs *v)
{
    const struct fuse_in *message;
    struct fuse_request *freq;
    struct virtiofs_req *r;
    struct virtiofs_queue *q;
    uint32_t i, room = (v->max_pages + 1u) * VFS_PAGE;
    int dead = fuse_conn_readable(v->fc) == -ENODEV;
    int rc;

    for (i = 0; i <= v->nreq; i++) {
        r = v->q[i].held;
        if (!r) {
            continue;
        }
        if (dead) {
            v->q[i].held = NULL;
            fuse_delivered(v->fc, r->freq, -ENOTCONN);
            r->freq = NULL;
            req_free(v, r);
        } else if (submit(v, &v->q[i], r) != -ENOSPC) {
            v->q[i].held = NULL;
        }
    }
    while (!dead && !held_any(v)) {
        rc = fuse_dequeue(v->fc, room, &message, &freq);
        if (rc == -EMSGSIZE) {
            continue;
        }
        if (rc < 0) {
            break;
        }
        if (message->opcode == FUSE_INTERRUPT) {
            fuse_delivered(v->fc, freq, -ENOSYS);
            continue;
        }
        q = queue_for(v, message->opcode);
        r = req_make_waiting(v, message, (uint32_t)rc, q == &v->q[0] ? 0 : fuse_reply_room(freq));
        if (!r) {
            v->failed++;
            fuse_delivered(v->fc, freq, -ENOMEM);
            continue;
        }
        r->freq = freq;
        if (submit(v, q, r) == -ENOSPC) {
            q->held = r;
        }
    }
    for (i = 0; i <= v->nreq; i++) {
        if (v->q[i].added) {
            v->q[i].added = 0;
            virtqueue_kick(v->q[i].vq);
        }
    }
}

/** Take the requests the device returned off `v`'s list, and clear its
 * work: the first of them, linked through `next`. */
static struct virtiofs_req *take_done(struct virtiofs *v)
{
    struct virtiofs_req *first;
    uint32_t flags = spin_lock_irqsave(&v->lock);

    first = v->done_first;
    v->done_first = NULL;
    v->done_tail = &v->done_first;
    v->work = 0;
    spin_unlock_irqrestore(&v->lock, flags);
    return first;
}

/** Begin the worker's turn at `v`, in which the requests, the spare pages and
 * the counters of the device are the worker's and a teardown waits
 * (`virtiofs_down`): 1, or 0 for a device with no work or whose queues are
 * down or about to be. */
static int turn_begin(struct virtiofs *v)
{
    uint32_t flags = spin_lock_irqsave(&v->lock);
    int due = v->work && v->up && !v->stopping;

    if (due) {
        v->serving = 1;
    }
    spin_unlock_irqrestore(&v->lock, flags);
    return due;
}

/** End the worker's turn at `v`. */
static void turn_end(struct virtiofs *v)
{
    uint32_t flags = spin_lock_irqsave(&v->lock);

    v->serving = 0;
    spin_unlock_irqrestore(&v->lock, flags);
    wq_wake_all(&v->idle);
}

/** The worker's turn at `v`: the replies the device returned go to the
 * connection, then the connection's queued requests to the device. */
static void service(struct virtiofs *v)
{
    struct virtiofs_req *r, *next;

    for (r = take_done(v); r; r = next) {
        next = r->next;
        if (r->in_pages && v->fc) {
            answer(v, r);
        }
        req_free(v, r);
    }
    if (v->fc && !v->stopping) {
        send_more(v);
    }
}

/** The worker's wait condition: some device has work. */
static int worker_has_work(void *arg)
{
    (void)arg;
    return worker_due;
}

/** kvirtiofs: serve each device that has work, holding the one it is at. */
static void worker_main(void)
{
    struct virtiofs *v;

    arch_irq_enable();
    for (;;) {
        (void)wq_wait_event_idle(&worker_wq, worker_has_work, NULL);
        worker_due = 0;
        for (v = virtiofs_next(NULL); v; v = virtiofs_next(v)) {
            if (turn_begin(v)) {
                service(v);
                turn_end(v);
            }
        }
    }
}

/** Mark `v` as having work and wake the worker, from any context. */
static void wake_for(struct virtiofs *v)
{
    uint32_t flags = spin_lock_irqsave(&v->lock);

    v->work = 1;
    spin_unlock_irqrestore(&v->lock, flags);
    worker_due = 1;
    wq_wake(&worker_wq, WQ_DATA);
}

void virtiofs_kick(void *argument)
{
    wake_for(argument);
}

/** A queue's completion: the device returned `token`, having written `len`
 * bytes. From the queue's interrupt. */
static void req_done(struct virtqueue *vq, void *token, uint32_t len)
{
    struct virtiofs *v = vq->priv;
    struct virtiofs_req *r = token;
    uint32_t flags = spin_lock_irqsave(&v->lock);

    r->got = len;
    r->next = NULL;
    *v->done_tail = r;
    v->done_tail = &r->next;
    v->work = 1;
    spin_unlock_irqrestore(&v->lock, flags);
    worker_due = 1;
    wq_wake(&worker_wq, WQ_DATA);
}

int virtiofs_up(struct virtiofs *v)
{
    struct virtio_dev *d = v->dev;
    uint32_t i, flags, chain = 0;
    int rc;

    d->indirect_len = VIRTIOFS_TABLE_LEN;
    d->indirect_tables = VIRTIOFS_TABLES;
    v->done_first = NULL;
    v->done_tail = &v->done_first;
    rc = virtio_init(d, 0, (uint16_t)(1u + v->nreq));
    if (rc == 0 && d->polled) {
        rc = -ENODEV;
    }
    for (i = 0; rc == 0 && i <= v->nreq; i++) {
        rc = virtio_queue_setup(d, (uint16_t)i, req_done, v, &v->q[i].vq);
        if (rc == 0 && i > 0 && (chain == 0 || v->q[i].vq->max_chain < chain)) {
            chain = v->q[i].vq->max_chain;
        }
    }
    if (rc == 0) {
        rc = chain > 4u ? virtio_ready(d) : -ENODEV;
    }
    if (rc != 0) {
        virtio_teardown(d);
        k_memset(v->q, 0, sizeof(v->q));
        return rc;
    }
    v->max_pages = chain - 4u;
    flags = spin_lock_irqsave(&v->lock);
    v->up = 1;
    spin_unlock_irqrestore(&v->lock, flags);
    return 0;
}

/** Whether the worker has left the device. */
static int not_serving(void *arg)
{
    return !((struct virtiofs *)arg)->serving;
}

void virtiofs_down(struct virtiofs *v)
{
    struct virtiofs_req *r;
    uint32_t i, flags;

    if (!v->up) {
        return;
    }
    flags = spin_lock_irqsave(&v->lock);
    v->stopping = 1;
    spin_unlock_irqrestore(&v->lock, flags);
    (void)wq_wait_event_nointr(&v->idle, not_serving, v);
    virtio_teardown(v->dev);
    (void)take_done(v);
    for (i = 0; i <= v->nreq; i++) {
        v->q[i].held = NULL;
    }
    k_memset(v->q, 0, sizeof(v->q));
    while ((r = v->all) != NULL) {
        if (r->freq) {
            fuse_delivered(v->fc, r->freq, -ENOTCONN);
            r->freq = NULL;
        }
        req_free(v, r);
    }
    while (v->spares) {
        v->spares--;
        virtio_dma_free(v->dev, v->spare[v->spares], VFS_PAGE);
    }
    flags = spin_lock_irqsave(&v->lock);
    v->up = 0;
    v->stopping = 0;
    spin_unlock_irqrestore(&v->lock, flags);
}

int virtiofs_worker_start(void)
{
    int rc;

    mutex_lock(&worker_mutex);
    if (!worker) {
        wait_queue_init_named(&worker_wq, "kvirtiofs");
        worker = kthread_create("kvirtiofs", worker_main);
    }
    rc = worker ? 0 : -ENOMEM;
    mutex_unlock(&worker_mutex);
    return rc;
}
