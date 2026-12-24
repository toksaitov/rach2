/*
 * bkltimer.c: timers whose functions run under the big lock, and those whose
 * functions take locks of their own (bkltimer.h).
 */

#include "bkltimer.h"

#include "arch/arch.h"
#include "idle_timer.h"
#include "panic.h"
#include "lib/spinlock.h"
#include "proc/percpu.h"
#include "proc/smp.h"
#include "proc/work.h"
#include "rtc.h"
#include "timer.h"

/* The wait of `bkl_timer_soon` and between two tries for the lock, and the
 * try that is the last. */
#define BKL_TIMER_SOON_NS 1000000
#define BKL_TIMER_TRIES   16u

static void late_run(struct work *work);

/* The timers whose last try failed, their lock, row 14 of the lock order, and
 * the work that runs them. Its queue is their own: it is ordered, so that it
 * asks for no memory, which the watch over the free count could wait for. */
static struct bkl_timer *late_first;
static struct spinlock late_lock = SPINLOCK_INIT_NAMED("bkl_timer_late");
static struct work late_work = WORK_INIT(late_run);
static struct workq *late_queue;

/** A little room to share another interrupt and no more: a processor whose
 * tick is stopped wakes at the end of that room, which would make each
 * acknowledgement TCP holds a tick later. */
void bkl_timer_at(struct bkl_timer *t, int64_t ns)
{
    hrtimer_start_range(&t->timer, ns, TICK_NS / 8);
}

/** Start the timer for what `t->soon` and `t->due` ask, if anything. */
static void bkl_timer_start_next(struct bkl_timer *t)
{
    if (t->soon) {
        hrtimer_start(&t->timer, rtc_monotonic_ns() + BKL_TIMER_SOON_NS);
    } else if (t->due != 0) {
        bkl_timer_at(t, timer_tick_at(t->due));
    }
}

void bkl_timer_work(struct bkl_timer *t)
{
    t->due = 0;
    t->soon = 0;
    t->running = 1;
    t->run();
    t->running = 0;
    bkl_timer_start_next(t);
}

/** Give `t` to the thread, once however often it is given: whether threads
 * run. Interrupts are off. */
static int late_put(struct bkl_timer *t)
{
    if (!late_queue || !work_threads_run()) {
        return 0;
    }
    spin_lock(&late_lock);
    if (!t->late) {
        t->late = 1;
        t->late_next = late_first;
        late_first = t;
    }
    spin_unlock(&late_lock);
    (void)work_queue(late_queue, &late_work);
    return 1;
}

/** Take a timer off the list, or NULL. One given again from now on is back on
 * it, and its work runs once more. */
static struct bkl_timer *late_take(void)
{
    uint32_t flags = spin_lock_irqsave(&late_lock);
    struct bkl_timer *t = late_first;

    if (t) {
        late_first = t->late_next;
        t->late = 0;
    }
    spin_unlock_irqrestore(&late_lock, flags);
    return t;
}

/** The thread's work: run the timers on the list, each in a hold of its own.
 * One that somebody started again meanwhile may have run, and then runs
 * early, which its work expects. */
static void late_run(struct work *work)
{
    struct bkl_timer *t;
    uint64_t start;

    (void)work;
    while ((t = late_take()) != NULL) {
        bkl_enter_open();
        start = arch_cycles();
        bkl_timer_work(t);
        bkl_exit();
        (void)bkl_tick_charge_held(t->row, start);
        arch_irq_enable();
    }
}

void bkl_timer_thread_make(void)
{
    if (!late_queue) {
        late_queue = workq_create("kbkltimer", WORKQ_ORDERED | WORKQ_HIGH);
    }
}

void bkl_timer_event(struct hrtimer *timer)
{
    struct bkl_timer *t = rb_entry(timer, struct bkl_timer, timer);
    int nested = this_cpu()->bkl_depth > 0;
    uint64_t start = arch_cycles();

    if (!bkl_try_enter()) {
        if (++t->tries < BKL_TIMER_TRIES) {
            hrtimer_start(timer, rtc_monotonic_ns() + BKL_TIMER_SOON_NS);
            return;
        }
        if (late_put(t)) {
            t->tries = 0;
            return;
        }
        bkl_enter();
    }
    t->tries = 0;
    bkl_timer_work(t);
    bkl_exit();
    (void)bkl_tick_charge_held(t->row, start);
    if (nested) {
        (void)bkl_tick_charge_held(BKL_TICK_NESTED, start);
    }
}

void own_timer_event(struct hrtimer *timer)
{
    struct bkl_timer *t = rb_entry(timer, struct bkl_timer, timer);
    uint64_t start = arch_cycles();

    t->run();
    (void)bkl_tick_charge(t->row, start);
}

void bkl_timer_in(struct bkl_timer *t, uint32_t ticks)
{
    int64_t wait = (int64_t)(ticks != 0 ? ticks : 1u) * TICK_NS - TICK_NS / 2;

    hrtimer_start_range(&t->timer, rtc_monotonic_ns() + wait, TICK_NS);
}

void bkl_timer_tick(struct bkl_timer *t, uint64_t tick)
{
    hrtimer_start_range(&t->timer, timer_tick_at(tick), TICK_NS);
}

/** A time given while the work runs is kept, and the timer started once, when
 * the work has named them all. */
void bkl_timer_by(struct bkl_timer *t, uint32_t due)
{
    uint64_t now = tick_count();
    int32_t left = (int32_t)(due - (uint32_t)now);
    uint64_t tick = now + (left > 0 ? (uint32_t)left : 1u);

    if (t->soon || (t->due != 0 && t->due <= tick) || k_panicking()) {
        return;
    }
    t->due = tick;
    if (!t->running) {
        bkl_timer_start_next(t);
    }
}

void bkl_timer_soon(struct bkl_timer *t)
{
    if (t->soon || k_panicking()) {
        return;
    }
    t->soon = 1;
    if (!t->running) {
        bkl_timer_start_next(t);
    }
}

void bkl_timer_look(struct bkl_timer *t)
{
    uint32_t now = (uint32_t)tick_count();

    bkl_timer_by(t, now + IDLE_LOOK_TICKS - now % IDLE_LOOK_TICKS);
}

void bkl_timer_stop(struct bkl_timer *t)
{
    (void)hrtimer_try_to_cancel(&t->timer);
}
