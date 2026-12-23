/* One-shot readiness, monotonic timeouts and cancellation for io_uring. */

#include "../../arch/arch.h"
#include "../../fs/fd.h"
#include "../../fs/fuse/uring.h"
#include "../../lib/kerrno.h"
#include "../../lib/kirq.h"
#include "../../mm/kheap.h"
#include "../../mm/usercopy.h"
#include "../../proc/process.h"
#include "../../proc/proc_hooks.h"
#include "../../proc/sched.h"
#include "../../proc/smp.h"
#include "../../proc/wait_queue.h"
#include "../../rtc.h"
#include "../../syscall.h"
#include "../eventfd.h"
#include "../poll.h"
#include "internal.h"

#define URING_PENDING_MAX 1024u

struct uring_pending {
    struct uring_pending *next;
    struct uring *ring;
    process_t *owner;
    struct fd_kept *kept;
    fd_entry_t *entry;
    struct wq_waiter waiter;
    struct poll_deadline deadline;
    uint64_t data;
    short events;
    uint8_t opcode;
};

static struct uring_pending *pending;
static struct uring_pending *garbage;
static unsigned int pending_count;
static wait_queue_t work;
static process_t *worker;
static volatile unsigned int due;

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

/** Report readiness on the held description and arm its queue if necessary. */
static int poll_pending(struct uring_pending *req)
{
    struct wait_queue *source = NULL;
    short events = poll_fd_held(req->entry, req->events, &source);

    if (!events && source && source != req->waiter.wq) {
        wq_entry_remove(&req->waiter);
        wq_entry_add(source, &req->waiter);
        events = poll_fd_held(req->entry, req->events, &source);
    }
    if (!events && !source) {
        return -EOPNOTSUPP;
    }
    return events;
}

/** Release a detached pending record and the description it held. */
static void pending_free(struct uring_pending *req)
{
    wq_entry_remove(&req->waiter);
    fd_unkeep(req->kept);
    kfree(req);
    pending_count--;
}

/** Unlink a request under the big lock and wait out any of its wake
 * callbacks. */
static struct uring_pending *pending_take(struct uring_pending **link)
{
    struct uring_pending *req = *link;

    *link = req->next;
    wq_entry_remove(&req->waiter);
    return req;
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

/** Scan pending requests under the big lock and complete those now ready. */
static struct uring_pending *work_scan(struct poll_deadline *next)
{
    struct uring_pending **link = &pending;
    struct uring_pending *req, *done = NULL;
    int64_t sec, nsec;
    int rc;

    rtc_monotonic(&sec, &nsec);
    while ((req = *link) != NULL) {
        if (req->opcode == URING_OP_POLL_ADD) {
            rc = poll_pending(req);
        } else if (deadline_before(&req->deadline, sec, nsec)) {
            rc = -ETIME;
        } else {
            if (!next->set || deadline_before(&req->deadline, next->sec, next->nsec)) {
                *next = req->deadline;
            }
            rc = 0;
        }
        if (rc != 0) {
            pending_take(link);
            uring_complete(req->ring, req->data, rc);
            req->next = done;
            done = req;
        } else {
            link = &req->next;
        }
    }
    return done;
}

/** Free a list after unlinking every request, since dropping a file may
 * sleep. */
static void pending_free_list(struct uring_pending *list)
{
    while (list) {
        struct uring_pending *req = list;

        list = req->next;
        pending_free(req);
    }
}

/** Sleep until a target wakes the worker or its oldest timeout expires. */
static void worker_main(void)
{
    struct poll_deadline next;
    struct uring_pending *gone;

    bkl_enter();
    for (;;) {
        arch_atomic_xchg(&due, 0);
        fuse_uring_reap();
        next.set = 0;
        gone = garbage;
        garbage = NULL;
        pending_free_list(work_scan(&next));
        pending_free_list(gone);
        if (next.set) {
            (void)poll_wait_queue(&work, work_ready, NULL, &next, "io_uring_worker");
        } else {
            (void)wq_wait_event_idle(&work, work_ready, NULL);
        }
    }
}

/** Cancel the requests of a thread that ends. The end of every thread comes
 * here, without the big lock, which guards the list of every program's
 * requests; it is taken only while some request waits. The thread alone puts
 * its own there, so an empty list, read without the lock, has none of them. */
static void async_task_end(struct process *p)
{
    struct uring_pending **link = &pending;
    struct uring_pending *req;
    int changed = 0;

    if (!*(struct uring_pending *const volatile *)&pending) {
        return;
    }
    bkl_enter();
    while ((req = *link) != NULL) {
        if (req->owner == p) {
            pending_take(link);
            uring_complete(req->ring, req->data, -ECANCELED);
            req->next = garbage;
            garbage = req;
            changed = 1;
        } else {
            link = &req->next;
        }
    }
    if (changed) {
        uring_async_kick();
    }
    bkl_exit();
}

int uring_async_start(void)
{
    static const struct proc_hooks hooks = {"io_uring", NULL, NULL, NULL, async_task_end,
                                            NULL,       NULL, NULL, NULL};
    uintptr_t base;
    uint32_t flags;

    if (proc_hooks_register(&hooks) != 0) {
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
    struct uring_pending **link = &pending;
    struct uring_pending *req;

    while ((req = *link) != NULL) {
        if (req->ring == ring && req->data == data && (!op || req->opcode == op)) {
            pending_take(link);
            uring_complete(ring, data, -ECANCELED);
            pending_free(req);
            return 0;
        }
        link = &req->next;
    }
    return op ? -ENOENT : fuse_uring_cancel(ring, data);
}

void uring_async_close(struct uring *ring)
{
    struct uring_pending **link = &pending;
    struct uring_pending *req, *done = NULL;

    while ((req = *link) != NULL) {
        if (req->ring == ring) {
            pending_take(link);
            req->next = done;
            done = req;
        } else {
            link = &req->next;
        }
    }
    pending_free_list(done);
}

/** Hold a supported poll target and arm or report its one-shot readiness. */
static int32_t prepare_poll(struct uring_pending *req, const struct uring_sqe *sqe)
{
    struct eventfd *event;
    int32_t rc;

    req->kept = fd_keep(current_proc, sqe->fd, &req->entry, &rc);
    if (!req->kept) {
        return rc;
    }
    if (req->entry->flags & FD_FLAG_PATH) {
        return -EBADF;
    }
    if (req->entry->type != FD_TYPE_FILE && req->entry->type != FD_TYPE_PIPE &&
        req->entry->type != FD_TYPE_SOCKET) {
        event = eventfd_entry_get(req->entry, &rc);
        if (!event) {
            return -EOPNOTSUPP;
        }
        eventfd_put(event);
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

int32_t uring_async_submit(struct uring *ring, const struct uring_sqe *sqe, int *queued)
{
    struct uring_pending *req;
    int rc;

    if (sqe->opcode != URING_OP_POLL_ADD && sqe->opcode != URING_OP_TIMEOUT) {
        unsigned int op = sqe->opcode == URING_OP_POLL_REMOVE      ? URING_OP_POLL_ADD
                          : sqe->opcode == URING_OP_TIMEOUT_REMOVE ? URING_OP_TIMEOUT
                                                                   : 0;

        return cancel(ring, sqe->addr, op);
    }
    if (!worker) {
        return -EOPNOTSUPP;
    }
    if (pending_count >= URING_PENDING_MAX) {
        return -EAGAIN;
    }
    pending_count++;
    req = kzalloc(sizeof(*req));
    if (!req) {
        pending_count--;
        return -ENOMEM;
    }
    req->ring = ring;
    req->owner = current_proc;
    req->data = sqe->user_data;
    req->opcode = sqe->opcode;
    rc = req->opcode == URING_OP_POLL_ADD ? prepare_poll(req, sqe) : prepare_timeout(req, sqe);
    if (rc != 0) {
        pending_free(req);
        return rc;
    }
    req->next = pending;
    pending = req;
    *queued = 1;
    uring_async_kick();
    return 0;
}
