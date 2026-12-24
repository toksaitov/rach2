/*
 * svctimer.c: timers for the kernel's periodic work, and the deadlines such
 * work names (svctimer.h).
 */

#include "svctimer.h"

#include "idle_timer.h"
#include "panic.h"
#include "rtc.h"
#include "timer.h"

/* The wait of `svc_timer_soon`. */
#define SVC_TIMER_SOON_NS 1000000

/** A little room to share another interrupt and no more: a processor whose
 * tick is stopped wakes at the end of that room, which would make each
 * acknowledgement TCP holds a tick later. */
void svc_timer_at(struct svc_timer *t, int64_t ns)
{
    hrtimer_start_range(&t->timer, ns, TICK_NS / 8);
}

/** Start the timer for what `t->soon` and `t->due` ask, if anything. */
static void svc_timer_start_next(struct svc_timer *t)
{
    if (t->soon) {
        hrtimer_start(&t->timer, rtc_monotonic_ns() + SVC_TIMER_SOON_NS);
    } else if (t->due != 0) {
        svc_timer_at(t, timer_tick_at(t->due));
    }
}

void svc_timer_work(struct svc_timer *t)
{
    t->due = 0;
    t->soon = 0;
    t->running = 1;
    t->run();
    t->running = 0;
    svc_timer_start_next(t);
}

void svc_timer_event(struct hrtimer *timer)
{
    struct svc_timer *t = rb_entry(timer, struct svc_timer, timer);

    t->run();
}

void svc_timer_in(struct svc_timer *t, uint32_t ticks)
{
    int64_t wait = (int64_t)(ticks != 0 ? ticks : 1u) * TICK_NS - TICK_NS / 2;

    hrtimer_start_range(&t->timer, rtc_monotonic_ns() + wait, TICK_NS);
}

void svc_timer_tick(struct svc_timer *t, uint64_t tick)
{
    hrtimer_start_range(&t->timer, timer_tick_at(tick), TICK_NS);
}

/** A time given while the work runs is kept, and the timer started once, when
 * the work has named them all. */
void svc_timer_by(struct svc_timer *t, uint32_t due)
{
    uint64_t now = tick_count();
    int32_t left = (int32_t)(due - (uint32_t)now);
    uint64_t tick = now + (left > 0 ? (uint32_t)left : 1u);

    if (t->soon || (t->due != 0 && t->due <= tick) || k_panicking()) {
        return;
    }
    t->due = tick;
    if (!t->running) {
        svc_timer_start_next(t);
    }
}

void svc_timer_soon(struct svc_timer *t)
{
    if (t->soon || k_panicking()) {
        return;
    }
    t->soon = 1;
    if (!t->running) {
        svc_timer_start_next(t);
    }
}

void svc_timer_look(struct svc_timer *t)
{
    uint32_t now = (uint32_t)tick_count();

    svc_timer_by(t, now + IDLE_LOOK_TICKS - now % IDLE_LOOK_TICKS);
}

void svc_timer_stop(struct svc_timer *t)
{
    (void)hrtimer_try_to_cancel(&t->timer);
}
