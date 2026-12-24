/*
 * bkltimer.h: a timer (hrtimer.h) for periodic work, charged to a row of
 * `bkl/tick`, whose function runs under the lock that guards the work's state:
 * the big lock, for work that has none of its own yet, the network's
 * (`NET_TIMER_INIT`, network/net.h), or none, for work that takes its own.
 */
#ifndef _BKLTIMER_H_
#define _BKLTIMER_H_

#include "hrtimer.h"
#include "lib/kint.h"

/* Such a timer, a static record: nobody frees it. */
struct bkl_timer {
    struct hrtimer timer;
    void (*run)(void);           /* the work, with the timer's lock held, if it
                                  * has one, and interrupts off; it may start
                                  * its own timer again */
    int row;                     /* the row of `bkl/tick` its time is charged to */
    unsigned int tries;          /* the tries for the lock that failed, in a row; the
                                  * function's own */
    uint64_t due;                /* the tick count `bkl_timer_by` had it run at, or 0;
                                  * under the timer's lock */
    int soon;                    /* `bkl_timer_soon` had it run a millisecond later;
                                  * under the timer's lock */
    int running;                 /* the work runs now; under the timer's lock */
    int late;                    /* it waits in bkltimer.c's list for the thread, */
    struct bkl_timer *late_next; /* with the next there; under its lock */
};

/** The value of a timer that is not started and runs `run` under the big
 * lock, charged to `row`. */
#define BKL_TIMER_INIT(run, row) {HRTIMER_INIT(bkl_timer_event), (run), (row), 0, 0, 0, 0, 0, 0}

/** The value of a timer that is not started and runs `run` with no lock held,
 * charged to `row`. It is started by `bkl_timer_in`, `bkl_timer_tick` and
 * `bkl_timer_at` alone, from any context, since no lock guards what the other
 * calls keep in the record. It never runs on two processors at once
 * (`hrtimer_start`). */
#define OWN_TIMER_INIT(run, row) {HRTIMER_INIT(own_timer_event), (run), (row), 0, 0, 0, 0, 0, 0}

/** The function of a timer whose work takes its own locks. */
void own_timer_event(struct hrtimer *timer);

/** The function of every timer of the big lock: take the lock and run the
 * work, or try again a millisecond later when another processor holds it. The
 * BKL_TIMER_TRIES'th try that fails gives the work to a thread, which waits
 * for its turn with interrupts on. While no threads run, before the first
 * program and once the scheduler is off, that try waits itself. */
void bkl_timer_event(struct hrtimer *timer);

/** Run the work of `t`, whose time has come, and start the timer for what the
 * work asked. For a timer's function, with the timer's lock held. */
void bkl_timer_work(struct bkl_timer *t);

/** Make the queue of that thread, which starts with the others
 * (`work_threads_start`): just before the first program, in its caller's
 * context. Without memory for it the last try waits, as while no threads
 * run. */
void bkl_timer_thread_make(void);

/** Have the work of `t` run about `ticks` ticks from now, one at the least,
 * in place of any time it had: at that tick of the processor that calls, or
 * half a tick after it where its tick is stopped. Any context, as
 * `hrtimer_start`; the work can run early when the lock was busy at its last
 * time, so it looks at what is due. */
void bkl_timer_in(struct bkl_timer *t, uint32_t ticks);

/** Have the work of `t` run once the tick count is `tick`, and at most a tick
 * after that. A tick already counted is due at once. Any context. */
void bkl_timer_tick(struct bkl_timer *t, uint64_t tick);

/** Have the work of `t` run once at `ns`, nanoseconds since boot, in place of
 * any time it had, and at most an eighth of a tick after that where the lock
 * is free: for a deadline that is no whole number of ticks away. Any
 * context. */
void bkl_timer_at(struct bkl_timer *t, int64_t ns);

/** Have the work of `t` run once the low half of the tick count is `due`,
 * within 2^31 ticks of now, unless it is to run sooner already, as Linux's
 * timer_reduce: at the next tick at the earliest, and at most an eighth of a
 * tick late where the lock is free. So whoever gives one of many things a
 * deadline names that one alone, and the work names the deadlines that are
 * left. The caller holds the timer's lock with interrupts off, and starts this
 * timer in no other way but the two below. Nothing in a panic, which runs no
 * timer and may have stopped the holder of a timer's lock. */
void bkl_timer_by(struct bkl_timer *t, uint32_t due);

/** Have the work of `t` run a millisecond from now, unless it is to run so
 * already: the poll of a device that announces nothing. It takes the place of
 * a time `bkl_timer_by` gave, which the work names again. The caller is
 * `bkl_timer_by`'s. */
void bkl_timer_soon(struct bkl_timer *t);

/** `bkl_timer_by` for a look at a device whose interrupts work, which finds
 * what a lost one left: at the next tick count that IDLE_LOOK_TICKS divides,
 * so that the looks of several devices share a wake of the processor, as the
 * timers Linux rounds with round_jiffies do. */
void bkl_timer_look(struct bkl_timer *t);

/** Stop `t`. Its work may still run once when it has begun, or waits for the
 * lock. Any context. */
void bkl_timer_stop(struct bkl_timer *t);

#endif /* _BKLTIMER_H_ */
