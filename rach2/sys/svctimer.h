/*
 * svctimer.h: a timer (hrtimer.h) for the kernel's periodic work, whose
 * function runs under the lock that guards the work's state, the network's
 * (`NET_TIMER_INIT`, network/net.h), or under none, for work that takes its
 * own.
 */
#ifndef _SVCTIMER_H_
#define _SVCTIMER_H_

#include "hrtimer.h"
#include "lib/kint.h"

/* Such a timer, a static record: nobody frees it. */
struct svc_timer {
    struct hrtimer timer;
    void (*run)(void); /* the work, with the timer's lock held, if it
                        * has one, and interrupts off; it may start
                        * its own timer again */
    uint64_t due;      /* the tick count `svc_timer_by` had it run at, or 0;
                        * under the timer's lock */
    int soon;          /* `svc_timer_soon` had it run a millisecond later;
                        * under the timer's lock */
    int running;       /* the work runs now; under the timer's lock */
};

/** The value of a timer that is not started and runs `run` with no lock held.
 * It is started by `svc_timer_in`, `svc_timer_tick` and
 * `svc_timer_at` alone, from any context, since no lock guards what the other
 * calls keep in the record. It never runs on two processors at once
 * (`hrtimer_start`). */
#define SVC_TIMER_INIT(run) {HRTIMER_INIT(svc_timer_event), (run), 0, 0, 0}

/** The function of a timer whose work takes its own locks. */
void svc_timer_event(struct hrtimer *timer);

/** Run the work of `t`, whose time has come, and start the timer for what the
 * work asked. For a timer's function, with the timer's lock held. */
void svc_timer_work(struct svc_timer *t);

/** Have the work of `t` run about `ticks` ticks from now, one at the least,
 * in place of any time it had: at that tick of the processor that calls, or
 * half a tick after it where its tick is stopped. Any context, as
 * `hrtimer_start`. */
void svc_timer_in(struct svc_timer *t, uint32_t ticks);

/** Have the work of `t` run once the tick count is `tick`, and at most a tick
 * after that. A tick already counted is due at once. Any context. */
void svc_timer_tick(struct svc_timer *t, uint64_t tick);

/** Have the work of `t` run once at `ns`, nanoseconds since boot, in place of
 * any time it had, and at most an eighth of a tick after that: for a deadline
 * that is no whole number of ticks away. Any context. */
void svc_timer_at(struct svc_timer *t, int64_t ns);

/** Have the work of `t` run once the low half of the tick count is `due`,
 * within 2^31 ticks of now, unless it is to run sooner already, as Linux's
 * timer_reduce: at the next tick at the earliest, and at most an eighth of a
 * tick late where the lock is free. So whoever gives one of many things a
 * deadline names that one alone, and the work names the deadlines that are
 * left. The caller holds the timer's lock with interrupts off, and starts this
 * timer in no other way but the two below. Nothing in a panic, which runs no
 * timer and may have stopped the holder of a timer's lock. */
void svc_timer_by(struct svc_timer *t, uint32_t due);

/** Have the work of `t` run a millisecond from now, unless it is to run so
 * already: the poll of a device that announces nothing. It takes the place of
 * a time `svc_timer_by` gave, which the work names again. The caller is
 * `svc_timer_by`'s. */
void svc_timer_soon(struct svc_timer *t);

/** `svc_timer_by` for a look at a device whose interrupts work, which finds
 * what a lost one left: at the next tick count that IDLE_LOOK_TICKS divides,
 * so that the looks of several devices share a wake of the processor, as the
 * timers Linux rounds with round_jiffies do. */
void svc_timer_look(struct svc_timer *t);

/** Stop `t`. Its work may still run once when it has begun, or waits for the
 * lock. Any context. */
void svc_timer_stop(struct svc_timer *t);

#endif /* _SVCTIMER_H_ */
