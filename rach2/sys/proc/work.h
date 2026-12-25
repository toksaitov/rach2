/*
 * work.h: work that may sleep, handed from any context to a thread of the
 * kernel, as Linux's work queues (include/linux/workqueue.h, 6.18).
 */
#ifndef _WORK_H_
#define _WORK_H_

#include "../hrtimer.h"
#include "../lib/kint.h"
#include "../lib/lockdep.h"

struct workq;

/*
 * A work, embedded in the record of what it serves. All of it is work.c's
 * own, under the lock of the queues. A record is made by `work_init`, or in
 * the kernel's image by WORK_INIT.
 *
 * What holds for every work:
 *
 *   - `fn` runs in a thread of the kernel, with interrupts on and no lock
 *     held, and may sleep.
 *   - `fn` never runs in two threads at once. A work queued while it runs
 *     runs once more after that.
 *   - `fn` may queue its own work again, and may free the record it is in:
 *     the thread does not read it after the call.
 *   - Whatever the caller wrote before it queued the work, `fn` sees.
 *   - A `fn` that may reach a disk, as the close of a file may, sets its
 *     thread's `in_syscall` for that time: a disk that sleeps its caller, a
 *     stick or a loop device, stops the kernel at a thread outside a call.
 *
 * Nobody queues a work that memory waits for, one that writes a page out or
 * frees frames, on a queue that is not WORKQ_ORDERED, since the queue may
 * need memory for one more thread before it can run it.
 */
struct work {
    void (*fn)(struct work *work);
    struct work *next, **link; /* its place in the queue while it waits there */
    struct workq *queue;       /* the queue it waits for or ran on last */
    uint64_t number;           /* its number among the works of that queue */
    struct hrtimer timer;      /* runs at its time (`work_delay`) */
    unsigned char state;       /* what it waits for, one of work.c's WORK_ */
    unsigned char timed;       /* the timer was started since the last run */
    unsigned short held;       /* the `work_cancel_wait` calls under way */
#ifdef RACH2_LOCKDEP
    struct lockdep_map dep; /* stands for "`fn` runs", for the lock checker */
#endif
};

/** Make `work`, a new record, one that waits for nothing and runs `fn`. All
 * works made at one place are of one class for the lock checker. */
#ifdef RACH2_LOCKDEP
#define WORK_INIT(fn) \
    {(fn), 0, 0, 0, 0, HRTIMER_INIT(work_timer_event), 0, 0, 0, LOCKDEP_MAP_STATIC(#fn)}
#define work_init(work, fn)                           \
    do {                                              \
        static struct lockdep_key work_key_;          \
        work_init_key((work), (fn), #fn, &work_key_); \
    } while (0)
#else
#define WORK_INIT(fn)       {(fn), 0, 0, 0, 0, HRTIMER_INIT(work_timer_event), 0, 0, 0}
#define work_init(work, fn) work_init_key((work), (fn), #fn, 0)
#endif

/** `work_init` for the checker's class `key`, named `name`. */
void work_init_key(struct work *work, void (*fn)(struct work *work), const char *name,
                   const struct lockdep_key *key);

/** The function of every work's timer. */
void work_timer_event(struct hrtimer *timer);

/* How a queue runs its works, for `workq_create`. */
#define WORKQ_ORDERED 1u /* one at a time, in the order they were queued */
#define WORKQ_HIGH    2u /* in threads of nice -20, ahead of the programs */

/* The queue for a work that needs none of its own. Its works run beside each
 * other, in no order, so one that sleeps holds up none of the others. */
extern struct workq *const work_shared;

/**
 * Make a queue named `name`, at most 15 characters that stay, which its
 * threads are named too. Without WORKQ_ORDERED its works run beside each
 * other, in up to WORKQ_THREADS threads (work.c), which the queue starts as
 * it needs them and then keeps: once so many works sleep, the next one waits.
 * NULL when memory for the queue or its first thread cannot be had. The queue
 * stays for good. Process context; no lock held.
 *
 * Before the first program starts there are no threads, since init is process
 * 1: a queue made then gets its thread from `work_threads_start`, and the
 * works put on it wait until that.
 */
struct workq *workq_create(const char *name, unsigned int flags);

/** Start the first thread of every queue made so far, once the first program
 * has its pid. */
void work_threads_start(void);

/** Whether the threads run, so that a work queued now is run: from the first
 * program's start until the scheduler goes off. Any context. */
int work_threads_run(void);

/**
 * Have `work` run on `queue` as soon as a thread is free, also when it waited
 * for a time (`work_delay`). 1, or 0 when nothing changes: it is on a queue
 * already, whose next run then sees what the caller wrote, or a
 * `work_cancel_wait` is under way. A work that runs just now goes back to the
 * queue it runs on, whatever `queue` names.
 *
 * Any context: an interrupt, a timer's function, an RCU callback, and under
 * any lock that a wake may stand under, so not under a run queue's.
 */
int work_queue(struct workq *queue, struct work *work);

/** Have `work` go to `queue` `ns` nanoseconds from now, or up to half a
 * millisecond later to share an interrupt, in place of any time or queue it
 * waited for, as Linux's mod_delayed_work; at once for `ns` of 0 or less. 1
 * when it waited for nothing before, else 0, also when a `work_cancel_wait`
 * is under way, which leaves it stopped. Contexts as `work_queue`. */
int work_delay(struct workq *queue, struct work *work, int64_t ns);

/** Have `work` wait for nothing: 1 when it did, else 0. `fn` may be running
 * still, so the record stays. Contexts as `work_queue`. */
int work_cancel(struct work *work);

/** Whether `work` waits for its time or for a thread, so that `fn` runs again
 * after a run under way. It says so only for the moment, unless the caller
 * keeps out whoever queues or cancels the work. Contexts as `work_queue`. */
int work_pending(struct work *work);

/**
 * `work_cancel`, and wait until `fn` has returned: after it `fn` neither runs
 * nor will, until somebody queues the work again, and the record may be
 * freed. A queueing meanwhile, `fn`'s own among them, does nothing, so a work
 * that starts itself again stops too.
 *
 * It may sleep. The caller holds no lock that `fn` takes, which the lock
 * checker reports, whether `fn` runs at that moment or not. `fn` itself does
 * not call it: that is logged, and it does not wait.
 */
int work_cancel_wait(struct work *work);

/**
 * Wait until every work that was on `queue` at the call has run or been
 * cancelled; one that waits for its time is not on it. Sleeps, locks and the
 * checker as `work_cancel_wait`. 0, or -EDEADLK, logged, where the wait would
 * not end: from a work of the same queue, or while the threads do not run,
 * before the first program and once the scheduler is off.
 */
int work_flush(struct workq *queue);

#endif /* _WORK_H_ */
