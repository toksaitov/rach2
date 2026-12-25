/* One-shot readiness, monotonic timeouts and cancellation for io_uring. */

#include "../../arch/arch.h"
#include "../../fs/fd.h"
#include "../../fs/fuse/uring.h"
#include "../../lib/kdef.h"
#include "../../lib/kerrno.h"
#include "../../lib/kirq.h"
#include "../../lib/spinlock.h"
#include "../../mm/kheap.h"
#include "../../mm/usercopy.h"
#include "../../proc/process.h"
#include "../../proc/proc_hooks.h"
#include "../../proc/sched.h"
#include "../../proc/tgroup.h"
#include "../../proc/wait_queue.h"
#include "../../proc/work.h"
#include "../../rtc.h"
#include "../../syscall.h"
#include "../poll.h"
#include "internal.h"

#define URING_PENDING_MAX 1024u

/* A request that waits. It has a reference to its ring, and names the thread
 * that made it, which cancels it as it ends or runs another program, and to
 * that thread's process, whose queue its record may be on. While it
 * is `listed` it is on `pending`, which holds it, and whoever takes it off is
 * the one that completes it. The worker also holds the one it looks at, which
 * another may take off meanwhile, and the last hold ends it, for the worker by
 * the work `end`. `listed`, `refs`, `pass` and the `next` of one listed are
 * under `pending_lock`; the `next` of one taken off is its taker's. */
struct uring_pending {
    struct uring_pending *next;
    int listed;
    unsigned int refs;
    uint32_t pass; /* the worker's last scan that came to it */
    struct uring *ring;
    process_t *owner;
    struct tgroup *tg;
    struct fd_kept *kept;
    fd_entry_t *entry;
    struct wq_waiter waiter;
    struct poll_deadline deadline;
    struct work end;
    uint64_t data;
    short events;
    uint8_t opcode;
};

/* The requests that wait, and the count of all there are, those whose end is
 * under way too, under `pending_lock`, a leaf. */
static struct uring_pending *pending;
static unsigned int pending_count;
static struct spinlock pending_lock = SPINLOCK_INIT_NAMED("uring_pending");
static wait_queue_t work;
static process_t *worker;
static volatile unsigned int due;

/* Runs the ends of the requests whose last hold the worker or an ending thread
 * drops: the close of a description may wait for as long as another program
 * likes, a FUSE server among them, and every ring waits for the one worker. */
static struct workq *ends;

void uring_async_kick(void)
{
    arch_atomic_xchg(&due, 1);
    wq_wake_all(&work);
}

/** Queue a scan from a target's wait queue callback, with interrupts off. */
static int poll_wake(struct wq_waiter *w, uint32_t kinds, unsigned int nest, uint64_t *cpus)
{
    (void)w;
    (void)kinds;
    arch_atomic_xchg(&due, 1);
    wq_wake_nested(&work, 0, nest, cpus);
    return 1;
}

/** Report readiness on the held description, as the submitter would find it,
 * and arm its queue if necessary. Only the submitter, before it lists the
 * request, and then the worker call it, with no spinlock, since a poll may
 * sleep (`poll_fd`). */
static int poll_pending(struct uring_pending *req)
{
    struct wait_queue *source = NULL;
    struct poll_for whom;
    short events;

    whom.thread = req->owner;
    whom.tg = req->tg;
    current_proc->poll_for = &whom;
    events = poll_fd(req->entry, req->events, &source);
    if (!events && source && source != req->waiter.wq) {
        wq_entry_remove(&req->waiter);
        wq_entry_add(source, &req->waiter);
        events = poll_fd(req->entry, req->events, &source);
    }
    current_proc->poll_for = NULL;
    if (!events && !source) {
        return -EOPNOTSUPP;
    }
    return events;
}

/** Let go of what `req`, which nobody holds any more, has: of the
 * description, whose close may sleep, of the ring and of the process. */
static void pending_end(struct uring_pending *req)
{
    uint32_t flags;

    fd_unkeep(req->kept);
    uring_put(req->ring);
    tgroup_put(req->tg);
    kfree(req);
    flags = spin_lock_irqsave(&pending_lock);
    pending_count--;
    spin_unlock_irqrestore(&pending_lock, flags);
}

/** Mark the calling thread of the kernel as in a call, or with 0 as in none
 * again: the close of a file may ask the disk for a block, and a disk that
 * sleeps its caller takes no other thread. */
static void in_call(uint32_t in)
{
    current_proc->in_syscall = in;
    sched_mb();
}

/** `pending_end` as a work of `ends`. */
static void end_work(struct work *end)
{
    in_call(1);
    pending_end(
        (struct uring_pending *)(void *)((char *)end - offsetof(struct uring_pending, end)));
    in_call(0);
}

/** Drop a hold of `req`. The last waits out any wake callback and ends the
 * request, in the caller's own call, which may sleep, or with `later` in a
 * thread of `ends`. */
static void pending_put(struct uring_pending *req, int later)
{
    uint32_t flags = spin_lock_irqsave(&pending_lock);
    int last = --req->refs == 0;

    spin_unlock_irqrestore(&pending_lock, flags);
    if (!last) {
        return;
    }
    wq_entry_remove(&req->waiter);
    if (later) {
        (void)work_queue(ends, &req->end);
    } else {
        pending_end(req);
    }
}

/** Take the request at `*link` off the list, under `pending_lock`: the caller
 * has the list's hold of it, and its completion to publish. */
static struct uring_pending *pending_take(struct uring_pending **link)
{
    struct uring_pending *req = *link;

    *link = req->next;
    req->next = NULL;
    req->listed = 0;
    return req;
}

/** Take every request of `ring`, or with NULL of the thread `owner`, off the
 * list, and return them as a list of the caller's, linked by `next`. */
static struct uring_pending *pending_take_all(const struct uring *ring, const process_t *owner)
{
    uint32_t flags = spin_lock_irqsave(&pending_lock);
    struct uring_pending **link = &pending;
    struct uring_pending *req, *taken = NULL;

    while ((req = *link) != NULL) {
        if (ring ? req->ring == ring : req->owner == owner) {
            pending_take(link);
            req->next = taken;
            taken = req;
        } else {
            link = &req->next;
        }
    }
    spin_unlock_irqrestore(&pending_lock, flags);
    return taken;
}

/** Advance past a deadline iff monotonic time has reached it. */
static int deadline_before(const struct poll_deadline *d, int64_t sec, int64_t nsec)
{
    return d->sec < sec || (d->sec == sec && d->nsec <= nsec);
}

/** Whether the worker must scan again before it can sleep. */
static int work_ready(void *arg)
{
    (void)arg;
    return due != 0;
}

/** The request after `req` that the scan `pass` has not come to, or the first
 * when `req` is NULL or no longer listed, marked and held, or NULL. */
static struct uring_pending *pending_step(const struct uring_pending *req, uint32_t pass)
{
    uint32_t flags = spin_lock_irqsave(&pending_lock);
    struct uring_pending *next = req && req->listed ? req->next : pending;

    while (next && next->pass == pass) {
        next = next->next;
    }
    if (next) {
        next->pass = pass;
        next->refs++;
    }
    spin_unlock_irqrestore(&pending_lock, flags);
    return next;
}

/** Take `req`, which the caller holds, off the list for its completion: 0 when
 * another has. */
static int pending_claim(struct uring_pending *req)
{
    uint32_t flags = spin_lock_irqsave(&pending_lock);
    struct uring_pending **link = &pending;
    int mine = req->listed;

    if (mine) {
        while (*link != req) {
            link = &(*link)->next;
        }
        pending_take(link);
    }
    spin_unlock_irqrestore(&pending_lock, flags);
    return mine;
}

/** Look once at each request that waits and complete those now ready; the
 * oldest deadline of the others in `next`. A request is looked at under no
 * lock, since a poll may sleep, and the one after it is held first, so that
 * the scan goes on from there though this one leaves the list. */
static void work_scan(struct poll_deadline *next)
{
    static uint32_t pass;
    struct uring_pending *req, *after;
    int64_t sec, nsec;
    int rc;

    pass++;
    if (pass == 0) {
        pass = 1;
    }
    rtc_monotonic(&sec, &nsec);
    for (req = pending_step(NULL, pass); req; req = after) {
        rc = 0;
        if (req->opcode == URING_OP_POLL_ADD) {
            rc = poll_pending(req);
        } else if (deadline_before(&req->deadline, sec, nsec)) {
            rc = -ETIME;
        } else if (!next->set || deadline_before(&req->deadline, next->sec, next->nsec)) {
            *next = req->deadline;
        }
        after = pending_step(req, pass);
        if (rc != 0 && pending_claim(req)) {
            uring_complete(req->ring, req->data, rc);
            pending_put(req, 1);
        }
        pending_put(req, 1);
    }
}

/** Complete what is ready, then sleep until a target wakes the worker or its
 * oldest timeout expires. The worker may be the last to let go of a FUSE
 * connection, and so of the files its daemon gave it. */
static void worker_main(void)
{
    struct poll_deadline next;

    arch_irq_enable();
    for (;;) {
        arch_atomic_xchg(&due, 0);
        in_call(1);
        fuse_uring_reap();
        in_call(0);
        next.set = 0;
        work_scan(&next);
        if (next.set) {
            (void)poll_wait_queue(&work, work_ready, NULL, &next, "io_uring_worker");
        } else {
            (void)wq_wait_event_idle(&work, work_ready, NULL);
        }
    }
}

/** Cancel the requests of the calling thread `p`, which leaves its address
 * space, by its end or an execve. None outlives it, since another thread may
 * have its record next. The list's lock is taken only when a request waits:
 * one of `p`'s own was made by an earlier call of its. A thread of `ends` lets
 * go of what the requests hold. */
static void async_task_end(struct process *p)
{
    struct uring_pending *req, *next;

    if (*(struct uring_pending *const volatile *)&pending == NULL) {
        return;
    }
    for (req = pending_take_all(NULL, p); req; req = next) {
        next = req->next;
        uring_complete(req->ring, req->data, -ECANCELED);
        pending_put(req, 1);
    }
}

int uring_async_start(void)
{
    static const struct proc_hooks hooks = {"io_uring",     NULL, NULL, NULL, async_task_end,
                                            async_task_end, NULL, NULL, NULL};
    uintptr_t base;
    uint32_t flags;

    ends = workq_create("io_uring_end", 0);
    if (!ends || proc_hooks_register(&hooks) != 0) {
        return 0;
    }

    wait_queue_init_named(&work, "uring_work");
    flags = kirq_save();
    base = kstack_alloc();
    worker = base ? alloc_process() : NULL;
    if (worker) {
        worker->kernel_stack = base + KERNEL_STACK_SIZE;
        worker->space_root = 0;
        worker->page_dir = NULL;
        worker->parent_pid = 0;
        proc_set_comm(worker, "io_uring");
        setup_process_stack(worker, worker_main);
        sched_make_ready(worker);
    } else if (base) {
        kstack_free(base + KERNEL_STACK_SIZE);
    }
    kirq_restore(flags);
    return worker != NULL;
}

/** Cancel a request matching the user tag and optional opcode. */
static int32_t cancel(struct uring *ring, uint64_t data, unsigned int op)
{
    uint32_t flags = spin_lock_irqsave(&pending_lock);
    struct uring_pending **link = &pending;
    struct uring_pending *req;

    while ((req = *link) != NULL &&
           (req->ring != ring || req->data != data || (op && req->opcode != op))) {
        link = &req->next;
    }
    if (req) {
        pending_take(link);
    }
    spin_unlock_irqrestore(&pending_lock, flags);
    if (!req) {
        return op ? -ENOENT : fuse_uring_cancel(ring, data);
    }
    uring_complete(ring, data, -ECANCELED);
    pending_put(req, 0);
    return 0;
}

/** A request that another has taken off, or that the worker looks at now, has
 * its own reference to the ring and goes when that one lets it go. */
void uring_async_close(struct uring *ring)
{
    struct uring_pending *req, *next;

    for (req = pending_take_all(ring, NULL); req; req = next) {
        next = req->next;
        pending_put(req, 0);
    }
}

/** Hold the poll target, any open descriptor, and arm or report its one-shot
 * readiness. */
static int32_t prepare_poll(struct uring_pending *req, const struct uring_sqe *sqe)
{
    int32_t rc;

    req->kept = fd_keep(current_proc, sqe->fd, &req->entry, &rc);
    if (!req->kept) {
        return rc;
    }
    if (req->entry->flags & FD_FLAG_PATH) {
        return -EBADF;
    }
    req->events = (short)(sqe->op_flags | POLLERR | POLLHUP);
    req->waiter.func = poll_wake;
    return poll_pending(req);
}

/** Read a relative 64-bit timespec and compute its monotonic deadline. */
static int32_t prepare_timeout(struct uring_pending *req, const struct uring_sqe *sqe)
{
    int64_t ts[2];

    if (sqe->addr != (uintptr_t)sqe->addr || (in_compat_syscall() && sqe->addr > 0xffffffffu) ||
        copy_from_user(ts, (const void __user *)(uintptr_t)sqe->addr, sizeof(ts)) != 0) {
        return -EFAULT;
    }
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) {
        return -EINVAL;
    }
    poll_ts_deadline(ts[0], (uint32_t)ts[1], &req->deadline);
    return 0;
}

/** A new request of the calling thread for `sqe`, with one hold, not listed;
 * NULL with -EAGAIN in `*err` past URING_PENDING_MAX, or -ENOMEM. */
static struct uring_pending *pending_new(struct uring *ring, const struct uring_sqe *sqe,
                                         int32_t *err)
{
    struct uring_pending *req = kzalloc(sizeof(*req));
    uint32_t flags = spin_lock_irqsave(&pending_lock);
    int room = pending_count < URING_PENDING_MAX;

    if (req && room) {
        pending_count++;
    }
    spin_unlock_irqrestore(&pending_lock, flags);
    if (!req || !room) {
        *err = room ? -ENOMEM : -EAGAIN;
        kfree(req);
        return NULL;
    }
    uring_hold(ring);
    req->refs = 1;
    req->ring = ring;
    req->owner = current_proc;
    req->tg = current_proc->tg;
    tgroup_get(req->tg);
    req->data = sqe->user_data;
    req->opcode = sqe->opcode;
    work_init(&req->end, end_work);
    return req;
}

int32_t uring_async_submit(struct uring *ring, const struct uring_sqe *sqe, int *queued)
{
    struct uring_pending *req;
    uint32_t flags;
    int32_t rc;

    if (sqe->opcode != URING_OP_POLL_ADD && sqe->opcode != URING_OP_TIMEOUT) {
        unsigned int op = sqe->opcode == URING_OP_POLL_REMOVE      ? URING_OP_POLL_ADD
                          : sqe->opcode == URING_OP_TIMEOUT_REMOVE ? URING_OP_TIMEOUT
                                                                   : 0;

        return cancel(ring, sqe->addr, op);
    }
    if (!worker) {
        return -EOPNOTSUPP;
    }
    req = pending_new(ring, sqe, &rc);
    if (!req) {
        return rc;
    }
    rc = req->opcode == URING_OP_POLL_ADD ? prepare_poll(req, sqe) : prepare_timeout(req, sqe);
    if (rc != 0) {
        pending_put(req, 0);
        return rc;
    }
    *queued = 1;
    flags = spin_lock_irqsave(&pending_lock);
    req->listed = 1;
    req->next = pending;
    pending = req;
    spin_unlock_irqrestore(&pending_lock, flags);
    uring_async_kick();
    return 0;
}
