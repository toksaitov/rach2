/*
 * hrtimer.h: a timer that a part of the kernel owns: a time, a function, and
 * the processor whose tree it is in, as Linux's struct hrtimer
 * (include/linux/hrtimer.h).
 */
#ifndef _HRTIMER_H_
#define _HRTIMER_H_

#include "lib/kint.h"
#include "lib/rbtree.h"

struct hrtimer_base;

/*
 * A timer, embedded in the record of what it serves. All but `fn` is
 * hrtimer.c's own, under the lock of the tree `base` names. A record of
 * zeros with `fn` set is a timer that is not started.
 */
struct hrtimer {
    struct rb_node node;                /* its place in the tree while `queued` */
    int64_t soft;                       /* its time, nanoseconds since boot */
    int64_t expires;                    /* the latest it asks an interrupt for,
                                         * at or past `soft` */
    void (*fn)(struct hrtimer *timer);  /* what runs at its time */
    struct hrtimer_base *volatile base; /* the tree it is in or was in last, NULL
                                         * for one never started */
    int queued;                         /* whether it is in the tree */
};

/** The value of a static timer that is not started and runs `fn`. */
#define HRTIMER_INIT(fn) {{0, 0, 0}, 0, 0, (fn), 0, 0}

/** Give the processors' trees their locks' class, before the first timer is
 * started and before another processor runs. */
void hrtimer_setup(void);

/** Make `timer` a timer that is not started and runs `fn`. The record is new:
 * nobody else has it. */
void hrtimer_init(struct hrtimer *timer, void (*fn)(struct hrtimer *timer));

/**
 * Have `timer` run at `ns`, nanoseconds since boot on the monotonic clock, in
 * place of any time it had: a time that has passed runs it at once, in the
 * next interrupt. It runs once, in the timer's interrupt of the processor
 * that started it, or of the one that is running it now, which stays its
 * processor so that a timer never runs on two at once.
 *
 * `fn` runs with interrupts off and no lock held, the big lock included. It
 * may start its own timer again and may free the record, and it does not
 * sleep; work that sleeps or takes the big lock goes to a thread it wakes.
 * Where the processor's timer has no interrupt between ticks
 * (`timer_wakes_between`), `fn` runs at the first tick at or past `ns`.
 *
 * Any context, under any lock but one that `fn` waits for in an order the
 * caller breaks. Two processors may start one timer at once; the last to do
 * so gives its time.
 */
void hrtimer_start(struct hrtimer *timer, int64_t ns);

/**
 * `hrtimer_start` for a timer that may run up to `slack` nanoseconds late: any
 * interrupt of the processor's timer from `ns` on runs it, and it asks for one
 * of its own only at `ns` plus `slack`, as Linux's hrtimer_start_range_ns. So
 * work whose time is not exact shares the tick's interrupt on a busy
 * processor. A timer that waits behind another's later time in the tree may
 * run as late as its slack allows, though an interrupt came.
 */
void hrtimer_start_range(struct hrtimer *timer, int64_t ns, int64_t slack);

/**
 * Stop `timer` unless its function is running on some processor: 1 when it
 * was waiting and is stopped, 0 when it was not started, and -1 when it is
 * running, which leaves a time it has been given meanwhile. Any context.
 */
int hrtimer_try_to_cancel(struct hrtimer *timer);

/**
 * Stop `timer` and wait until its function has returned: 1 when it was
 * waiting, else 0. After it the function neither runs nor will, until
 * somebody starts the timer again, so its owner may free it. The caller
 * holds no lock `fn` takes and is not `fn` itself.
 */
int hrtimer_cancel(struct hrtimer *timer);

/** Whether `timer` waits for its time or its function is running. Any
 * context; it may have changed by the time the caller looks. */
int hrtimer_active(struct hrtimer *timer);

/** Whether `timer` waits for its time, as Linux's hrtimer_is_queued: asked by
 * its own function, whether somebody has started it again since. Any context;
 * the answer lasts while the caller holds a lock that every start is under. */
int hrtimer_queued(struct hrtimer *timer);

/**
 * Run the timers of this processor whose time has come, in the order of
 * their times, and have its interrupt come for the next
 * (`timer_queue_at`). The clock is read once, so a timer that starts itself
 * again for a time already past waits for the next interrupt. The timer's
 * interrupt calls it, with interrupts off and no lock held. Returns whether
 * any ran.
 */
int hrtimer_run(void);

#endif /* _HRTIMER_H_ */
