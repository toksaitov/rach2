/*
 * work.c: the queues of work that may sleep and the threads that run it
 * (work.h), after Linux 6.18's kernel/workqueue.c, whose pools of workers
 * serve many queues, where each queue here has threads of its own.
 */

#include "work.h"

#include "../arch/arch.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kirq.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"
#include "../rtc.h"
#include "../timer.h"
#include "percpu.h"
#include "process.h"
#include "sched.h"
#include "smp.h"
#include "wait_queue.h"

/* The most threads of a queue that is not ordered, each some KERNEL_STACK_SIZE
 * of memory; and the nice value of a WORKQ_HIGH queue's. */
#define WORKQ_THREADS 16u
#define WORK_NICE     (-20)

/* How late a delayed work may be, to share an interrupt. */
#define WORK_SLACK_NS (TICK_NS / 8)

/* What a work waits for (`state`). */
#define WORK_NOTHING 0
#define WORK_TIME    1 /* its timer */
#define WORK_THREAD  2 /* a thread: it is on its queue */

/* A thread of a queue. */
struct worker {
    struct worker *next; /* the queue's threads */
    struct workq *queue;
    struct work *work;             /* the work it runs, NULL for none:
                                    * compared, never read, since `fn` may
                                    * free it */
    void (*fn)(struct work *work); /* that work's function, which tells it
                                    * from a new work in the same memory */
    uint64_t number;               /* that work's number */
};

struct workq {
    struct workq *next; /* every queue, `queues` */
    const char *name;
    unsigned int flags;
    struct work *first; /* the works that wait, in the order queued */
    struct work **last; /* where the next one goes */
    uint64_t numbers;   /* the number given last */
    struct worker *workers;
    unsigned int threads; /* how many, one that is being made counted */
    unsigned int most;    /* and how many there may be */
    unsigned int free;    /* those that run no work: each looks at the
                           * list before it sleeps */
    int refused;          /* a thread could not be made: logged once */
    wait_queue_t wait;    /* the threads with nothing to do */
#ifdef RACH2_LOCKDEP
    struct lockdep_map dep; /* stands for "a work of it runs" */
    struct lockdep_key key; /* its class, one for each queue, since a work of
                             * one queue may flush another */
#endif
};

static struct workq shared = {
#ifdef RACH2_LOCKDEP
    0,
    "kworker",
    0,
    0,
    &shared.first,
    0,
    0,
    0,
    WORKQ_THREADS,
    0,
    0,
    {0},
    LOCKDEP_MAP_STATIC("work_shared"),
    {0}
#else
    0, "kworker", 0,  0, &shared.first, 0, 0, 0, WORKQ_THREADS,
    0, 0,         {0}
#endif
};

struct workq *const work_shared = &shared;

/* Every queue, and whether the threads may be made (`work_threads_start`). */
static struct workq *queues = &shared;
static int threads_ready;

/* The one lock over the queues, their threads' records and every work, a leaf
 * but for the locks of a timer's tree and of the clock. Row 14 of the lock
 * order. */
static struct spinlock work_lock = SPINLOCK_INIT_NAMED("work_lock");

/* Where the calls that wait for a work's end sleep, and how many there are,
 * under `work_lock`: the thread that ends a work reads the count under the
 * lock too, so none is missed. */
static wait_queue_t ended;
static unsigned int waiting;

/* The checker's notes that a map's work runs, or is waited for. */
#ifdef RACH2_LOCKDEP
#define DEP_CALLER      ((uintptr_t)(const char *)__builtin_return_address(0))
#define DEP_BEGIN(map)  lockdep_acquire((map), 0, LOCKDEP_SLEEPING, DEP_CALLER)
#define DEP_END(map)    lockdep_release((map), DEP_CALLER)
#define DEP_AWAIT(what) (DEP_BEGIN(&(what)->dep), DEP_END(&(what)->dep))
#else
#define DEP_AWAIT(what) ((void)0)
#endif

static void worker_main(void);

/** The thread that runs `work`, or NULL. Only the threads of the queue it ran
 * on last can. `work_lock` is held. */
static const struct worker *work_runner(const struct work *work)
{
    const struct worker *w = work->queue ? work->queue->workers : NULL;

    while (w && !(w->work == work && w->fn == work->fn)) {
        w = w->next;
    }
    return w;
}

/** The first work on `q` that no thread runs just now, or NULL. The lock is
 * held. */
static struct work *queue_ready(const struct workq *q)
{
    struct work *work = q->first;

    while (work && work_runner(work)) {
        work = work->next;
    }
    return work;
}

/** Put `work`, which waits for nothing, at the end of `q`. The lock is
 * held; the caller wakes a thread once it is let go (`queue_wake`). */
static void queue_put(struct workq *q, struct work *work)
{
    work->queue = q;
    work->number = ++q->numbers;
    work->state = WORK_THREAD;
    work->next = NULL;
    work->link = q->last;
    *q->last = work;
    q->last = &work->next;
}

/** Take `work`, which is on a queue, off it. The lock is held. */
static void queue_drop(struct work *work)
{
    *work->link = work->next;
    if (work->next) {
        work->next->link = work->link;
    } else {
        work->queue->last = work->link;
    }
    work->state = WORK_NOTHING;
}

/** Nothing: `wq_wake_first` alone wakes. */
static void queue_woken(struct process *first, void *arg)
{
    (void)first;
    (void)arg;
}

/** Wake one thread of `q` that sleeps, if one does; any other looks at the
 * list before it sleeps. */
static void queue_wake(struct workq *q)
{
    wq_wake_first(&q->wait, queue_woken, NULL);
}

/** Have `work` wait for nothing: whether it waited. Its timer's function may
 * be about to take the lock on another processor, and then finds nothing to
 * do. The lock is held. */
static int work_stop(struct work *work)
{
    int state = work->state;

    if (state == WORK_THREAD) {
        queue_drop(work);
    } else if (state == WORK_TIME) {
        (void)hrtimer_try_to_cancel(&work->timer);
        work->state = WORK_NOTHING;
    }
    return state != WORK_NOTHING;
}

/** Count one more thread of `q`, for `worker_make`. The lock is held. */
static void worker_count(struct workq *q)
{
    q->threads++;
    q->free++;
}

/** Give the lock back and wake those who wait for a work's end, if there are
 * any: a work ended or was cancelled. */
static void work_unlock_ended(uint32_t flags)
{
    int wake = waiting != 0;

    spin_unlock_irqrestore(&work_lock, flags);
    if (wake) {
        wq_wake_all(&ended);
    }
}

void work_init_key(struct work *work, void (*fn)(struct work *work), const char *name,
                   const struct lockdep_key *key)
{
    work->fn = fn;
    work->next = NULL;
    work->link = NULL;
    work->queue = NULL;
    work->number = 0;
    hrtimer_init(&work->timer, work_timer_event);
    work->state = WORK_NOTHING;
    work->timed = 0;
    work->held = 0;
    lockdep_init_map(&work->dep, name, key);
    (void)name;
    (void)key;
}

/** A timer that was started again while this waited for the lock is in its
 * tree: that start's run comes later. The work may run, and be gone, once the
 * lock is let go. */
void work_timer_event(struct hrtimer *timer)
{
    struct work *work = rb_entry(timer, struct work, timer);
    struct workq *q = NULL;
    uint32_t flags = spin_lock_irqsave(&work_lock);

    if (work->state == WORK_TIME && !hrtimer_queued(timer)) {
        q = work->queue;
        queue_put(q, work);
    }
    spin_unlock_irqrestore(&work_lock, flags);
    if (q) {
        queue_wake(q);
    }
}

int work_queue(struct workq *queue, struct work *work)
{
    uint32_t flags = spin_lock_irqsave(&work_lock);
    int put = work->state != WORK_THREAD && work->held == 0;

    if (put) {
        queue = work_runner(work) ? work->queue : queue;
        (void)work_stop(work);
        queue_put(queue, work);
    }
    spin_unlock_irqrestore(&work_lock, flags);
    if (put) {
        queue_wake(queue);
    }
    return put;
}

int work_delay(struct workq *queue, struct work *work, int64_t ns)
{
    uint32_t flags = spin_lock_irqsave(&work_lock);
    int put = 0, waited = 1;

    if (work->held == 0) {
        queue = work_runner(work) ? work->queue : queue;
        waited = work_stop(work);
        put = ns <= 0;
        if (put) {
            queue_put(queue, work);
        } else {
            work->queue = queue;
            work->state = WORK_TIME;
            work->timed = 1;
            hrtimer_start_range(&work->timer, rtc_monotonic_ns() + ns, WORK_SLACK_NS);
        }
    }
    work_unlock_ended(flags);
    if (put) {
        queue_wake(queue);
    }
    return !waited;
}

int work_cancel(struct work *work)
{
    uint32_t flags = spin_lock_irqsave(&work_lock);
    int waited = work_stop(work);

    work_unlock_ended(flags);
    return waited;
}

int work_pending(struct work *work)
{
    uint32_t flags = spin_lock_irqsave(&work_lock);
    int waits = work->state != WORK_NOTHING;

    spin_unlock_irqrestore(&work_lock, flags);
    return waits;
}

int work_threads_run(void)
{
    return threads_ready && sched_is_enabled();
}

/** The caller's record when it is a thread of a queue, and so in a work. */
static const struct worker *worker_self(void)
{
    if (!current_proc || current_proc->kthread_entry != worker_main) {
        return NULL;
    }
    return (const struct worker *)current_proc->kthread_data;
}

/** Whether no thread runs the work `arg`. */
static int work_ended(void *arg)
{
    uint32_t flags = spin_lock_irqsave(&work_lock);
    int over = work_runner((const struct work *)arg) == NULL;

    spin_unlock_irqrestore(&work_lock, flags);
    return over;
}

/** Sleep until `over(arg)`, which the end of a work may make true. */
static void work_await(wq_cond_fn over, void *arg)
{
    uint32_t flags = spin_lock_irqsave(&work_lock);

    waiting++;
    spin_unlock_irqrestore(&work_lock, flags);
    (void)wq_wait_event_nointr(&ended, over, arg);
    flags = spin_lock_irqsave(&work_lock);
    waiting--;
    spin_unlock_irqrestore(&work_lock, flags);
}

/** The timer's function is waited for as well, since it reads the record. Once
 * the scheduler is off no thread returns from a work it was switched away in,
 * and none begins one. */
int work_cancel_wait(struct work *work)
{
    const struct worker *self = worker_self();
    uint32_t flags;
    int waited, timed;

    DEP_AWAIT(work);
    flags = spin_lock_irqsave(&work_lock);
    work->held++;
    waited = work_stop(work);
    timed = work->timed;
    if (self && self != work_runner(work)) {
        self = NULL;
    }
    work_unlock_ended(flags);
    if (timed) {
        (void)hrtimer_cancel(&work->timer);
    }
    if (self) {
        klog(KLOG_ERR, "work", "cancel: refused: a work of %s waits for its own end",
             self->queue->name);
    } else if (work_threads_run() && !work_ended(work)) {
        work_await(work_ended, work);
    }
    flags = spin_lock_irqsave(&work_lock);
    work->held--;
    spin_unlock_irqrestore(&work_lock, flags);
    return waited;
}

/* What `work_flush` waits for: the works of `queue` up to number `last`. */
struct flush {
    const struct workq *queue;
    uint64_t last;
};

/** Whether the works that the flush `arg` waits for are over: the list has the
 * lowest number first. */
static int flush_over(void *arg)
{
    const struct flush *f = (const struct flush *)arg;
    const struct worker *w;
    uint32_t flags = spin_lock_irqsave(&work_lock);
    int over = !f->queue->first || f->queue->first->number > f->last;

    for (w = f->queue->workers; w && over; w = w->next) {
        over = !w->work || w->number > f->last;
    }
    spin_unlock_irqrestore(&work_lock, flags);
    return over;
}

int work_flush(struct workq *queue)
{
    const struct worker *self = worker_self();
    struct flush f;
    uint32_t flags;

    if ((self && self->queue == queue) || !work_threads_run()) {
        klog(KLOG_ERR, "work", "flush: refused: %s would never be done", queue->name);
        return -EDEADLK;
    }
    DEP_AWAIT(queue);
    flags = spin_lock_irqsave(&work_lock);
    f.queue = queue;
    f.last = queue->numbers;
    spin_unlock_irqrestore(&work_lock, flags);
    if (!flush_over(&f)) {
        work_await(flush_over, &f);
    }
    return 0;
}

/** Make the thread of `q` that the caller has counted (`worker_count`): 0, or
 * -ENOMEM with the counts taken back. The record is on the queue's list before
 * the thread runs. Process context, with no lock but the big one. */
static int worker_make(struct workq *q)
{
    struct worker *w = kzalloc(sizeof(*w)), **link;
    process_t *p = NULL;
    uint32_t flags;
    int refused;

    if (w) {
        w->queue = q;
        flags = spin_lock_irqsave(&work_lock);
        w->next = q->workers;
        q->workers = w;
        spin_unlock_irqrestore(&work_lock, flags);
        bkl_enter();
        p = kthread_create_data(q->name, worker_main, w);
        bkl_exit();
    }
    if (p) {
        return 0;
    }
    flags = spin_lock_irqsave(&work_lock);
    for (link = &q->workers; w && *link; link = &(*link)->next) {
        if (*link == w) {
            *link = w->next;
            break;
        }
    }
    q->threads--;
    q->free--;
    refused = q->refused;
    q->refused = 1;
    spin_unlock_irqrestore(&work_lock, flags);
    kfree(w);
    if (!refused) {
        klog(KLOG_ERR, "work", "thread: refused: no memory for one more of %s", q->name);
    }
    return -ENOMEM;
}

/**
 * The next work for `me`, which ran none: taken off the list and noted as run
 * by it, or NULL. When that leaves the queue without a free thread, one more
 * is made before the work begins, since it may sleep long, as Linux's worker
 * makes one before it works when no other is idle (`manage_workers`).
 *
 * A work's timer may still be in its tree, or its function about to take the
 * lock, when the work was queued ahead of its time. `fn` may free the record,
 * so both are over before it begins.
 */
static struct work *worker_take(struct worker *me)
{
    struct workq *q = me->queue;
    struct work *work;
    uint32_t flags = spin_lock_irqsave(&work_lock);
    int more = 0;

    while ((work = queue_ready(q)) != NULL && work->timed &&
           hrtimer_try_to_cancel(&work->timer) < 0) {
        spin_unlock_irqrestore(&work_lock, flags);
        arch_relax();
        flags = spin_lock_irqsave(&work_lock);
    }
    if (work) {
        queue_drop(work);
        work->timed = 0;
        me->work = work;
        me->fn = work->fn;
        me->number = work->number;
        q->free--;
        more = q->free == 0 && q->threads < q->most;
        if (more) {
            worker_count(q);
        }
    }
    spin_unlock_irqrestore(&work_lock, flags);
    if (more) {
        (void)worker_make(q);
    }
    return work;
}

/** Run `work`, which `me` has taken, and note its end. The checker's map is
 * copied, since the record may be gone after the call. */
static void worker_run(struct worker *me, struct work *work)
{
    uint32_t flags;
#ifdef RACH2_LOCKDEP
    struct lockdep_map dep = work->dep;

    DEP_BEGIN(&me->queue->dep);
    DEP_BEGIN(&dep);
#endif
    me->fn(work);
#ifdef RACH2_LOCKDEP
    DEP_END(&dep);
    DEP_END(&me->queue->dep);
#endif
    if (bkl_held() || !kirq_enabled()) {
        klog(KLOG_ERR, "work", "run: fault: the work at %p of %s left %s",
             (void *)(uintptr_t)me->fn, me->queue->name,
             bkl_held() ? "the big lock held" : "interrupts off");
        while (bkl_held()) {
            bkl_exit();
        }
        arch_irq_enable();
    }
    flags = spin_lock_irqsave(&work_lock);
    me->work = NULL;
    me->queue->free++;
    work_unlock_ended(flags);
}

/** Whether the queue `arg` has a work for one more thread. */
static int worker_wanted(void *arg)
{
    uint32_t flags = spin_lock_irqsave(&work_lock);
    int wanted = queue_ready((const struct workq *)arg) != NULL;

    spin_unlock_irqrestore(&work_lock, flags);
    return wanted;
}

/** A queue's thread: run its works while there are some, with a service point
 * after each, as Linux's worker calls cond_resched, since the tick does not
 * switch a kernel thread; then sleep until one is queued. */
static void worker_main(void)
{
    struct worker *me = (struct worker *)current_proc->kthread_data;
    struct work *work;

    if (me->queue->flags & WORKQ_HIGH) {
        sched_set_nice(current_proc, WORK_NICE);
    }
    bkl_exit();
    arch_irq_enable();
    for (;;) {
        (void)wq_wait_event_idle(&me->queue->wait, worker_wanted, me->queue);
        while ((work = worker_take(me)) != NULL) {
            worker_run(me, work);
            sched_service_point();
        }
    }
}

struct workq *workq_create(const char *name, unsigned int flags)
{
    struct workq *q = kzalloc(sizeof(*q)), **link;
    uint32_t irq;
    int ready;

    if (!q) {
        return NULL;
    }
    q->name = name;
    q->flags = flags;
    q->last = &q->first;
    q->most = (flags & WORKQ_ORDERED) ? 1u : WORKQ_THREADS;
    wait_queue_init(&q->wait);
    lockdep_init_map(&q->dep, name, &q->key);
    irq = spin_lock_irqsave(&work_lock);
    q->next = queues;
    queues = q;
    ready = threads_ready;
    if (ready) {
        worker_count(q);
    }
    spin_unlock_irqrestore(&work_lock, irq);
    if (!ready || worker_make(q) == 0) {
        return q;
    }
    irq = spin_lock_irqsave(&work_lock);
    for (link = &queues; *link != q; link = &(*link)->next) {
    }
    *link = q->next;
    spin_unlock_irqrestore(&work_lock, irq);
    kfree(q);
    return NULL;
}

/** A queue whose thread cannot be made is passed over, and logged. */
void work_threads_start(void)
{
    struct workq *q;
    uint32_t flags = spin_lock_irqsave(&work_lock);

    threads_ready = 1;
    for (q = queues; q; q = q->next) {
        if (q->threads == 0) {
            worker_count(q);
            spin_unlock_irqrestore(&work_lock, flags);
            (void)worker_make(q);
            flags = spin_lock_irqsave(&work_lock);
        }
    }
    spin_unlock_irqrestore(&work_lock, flags);
}
