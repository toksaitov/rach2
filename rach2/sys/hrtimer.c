/*
 * hrtimer.c: the timers of the kernel's parts, a tree for each processor in
 * the order of their times, after Linux 6.18's kernel/time/hrtimer.c.
 */

#include "hrtimer.h"

#include "arch/arch.h"
#include "lib/kirq.h"
#include "lib/spinlock.h"
#include "proc/percpu.h"
#include "proc/smp.h"
#include "rtc.h"
#include "timer.h"

/* A processor's timers. `lock` is a leaf: nothing is taken under it, and no
 * two of them are held at once. */
struct hrtimer_base {
    struct spinlock lock;
    struct rb_root_cached timers; /* by time, the timers of one time in the
                                   * order they were started */
    struct hrtimer *running;      /* the timer whose function runs now, compared
                                   * only, since the function may free it */
    int pass;                     /* whether `hrtimer_run` is under way, which
                                   * asks for the next interrupt at its end; the
                                   * processor's own */
    int64_t now;                  /* the clock's reading of that pass */
};

static struct hrtimer_base bases[NR_CPUS];

/* What `base` names while a timer moves from one tree to another, under
 * neither's lock: whoever wants the timer meanwhile looks again. */
static struct hrtimer_base moving;

/** The tree that `timer` is in or was in last, with its lock taken. The timer
 * may move until the lock is held, so its tree is read again under it, as
 * Linux's lock_hrtimer_base does (hrtimer.c:171-189). Interrupts are off. */
static struct hrtimer_base *base_lock(struct hrtimer *timer)
{
    struct hrtimer_base *base;

    for (;;) {
        base = timer->base;
        if (base == NULL) {
            base = &bases[0];
        }
        if (base != &moving) {
            spin_lock(&base->lock);
            if (timer->base == base || (timer->base == NULL && base == &bases[0])) {
                return base;
            }
            spin_unlock(&base->lock);
        }
        smp_service();
        arch_relax();
    }
}

/** Take `timer` out of `base`, whose lock is held; whether it was in it. */
static int dequeue(struct hrtimer_base *base, struct hrtimer *timer)
{
    if (!timer->queued) {
        return 0;
    }
    if (base->timers.rb_leftmost == &timer->node) {
        base->timers.rb_leftmost = rb_next(&timer->node);
    }
    rb_erase(&timer->node, &base->timers.rb_root);
    timer->queued = 0;
    return 1;
}

/** Put `timer` into `base` in the order of the times, after those of its own
 * time; whether it is the first now. The lock is held. */
static int enqueue(struct hrtimer_base *base, struct hrtimer *timer)
{
    struct rb_node **link = &base->timers.rb_root.rb_node, *parent = NULL;
    int first = 1;

    while (*link) {
        parent = *link;
        if (timer->expires < rb_entry(parent, struct hrtimer, node)->expires) {
            link = &parent->rb_left;
        } else {
            link = &parent->rb_right;
            first = 0;
        }
    }
    rb_link_node(&timer->node, parent, link);
    rb_insert_color(&timer->node, &base->timers.rb_root);
    if (first) {
        base->timers.rb_leftmost = &timer->node;
    }
    timer->queued = 1;
    return first;
}

void hrtimer_setup(void)
{
    unsigned int i;

    for (i = 0; i < NR_CPUS; i++) {
        spin_lock_init(&bases[i].lock, "hrtimer_base");
    }
}

void hrtimer_init(struct hrtimer *timer, void (*fn)(struct hrtimer *timer))
{
    timer->fn = fn;
    timer->base = NULL;
    timer->soft = 0;
    timer->expires = 0;
    timer->queued = 0;
}

void hrtimer_start(struct hrtimer *timer, int64_t ns)
{
    hrtimer_start_range(timer, ns, 0);
}

void hrtimer_start_range(struct hrtimer *timer, int64_t ns, int64_t slack)
{
    uint32_t flags = kirq_save();
    struct hrtimer_base *here = &bases[arch_cpu_id()];
    struct hrtimer_base *base = base_lock(timer);
    int first;

    ns = ns > 0 ? ns : 1; /* 0 is no time for `timer_queue_at` */
    (void)dequeue(base, timer);
    if (base != here && base->running != timer) {
        timer->base = &moving;
        spin_unlock(&base->lock);
        spin_lock(&here->lock);
        base = here;
    }
    timer->base = base;
    if (base->pass && ns <= base->now) {
        ns = base->now + 1; /* the next interrupt's, so that the pass ends */
    }
    timer->soft = ns;
    timer->expires = ns + slack;
    first = enqueue(base, timer);
    spin_unlock(&base->lock);
    if (first && base == here && !here->pass) {
        timer_queue_at(ns, ns + slack);
    }
    kirq_restore(flags);
}

int hrtimer_try_to_cancel(struct hrtimer *timer)
{
    uint32_t flags = kirq_save();
    struct hrtimer_base *base = base_lock(timer);
    int result = base->running == timer ? -1 : dequeue(base, timer);

    spin_unlock(&base->lock);
    kirq_restore(flags);
    return result;
}

int hrtimer_cancel(struct hrtimer *timer)
{
    int result;

    while ((result = hrtimer_try_to_cancel(timer)) < 0) {
        uint32_t flags = kirq_save();

        /* The function may wait for this processor's answer. */
        smp_service();
        kirq_restore(flags);
        arch_relax();
    }
    return result;
}

int hrtimer_active(struct hrtimer *timer)
{
    uint32_t flags = kirq_save();
    struct hrtimer_base *base = base_lock(timer);
    int active = timer->queued || base->running == timer;

    spin_unlock(&base->lock);
    kirq_restore(flags);
    return active;
}

int hrtimer_queued(struct hrtimer *timer)
{
    uint32_t flags = kirq_save();
    struct hrtimer_base *base = base_lock(timer);
    int queued = timer->queued;

    spin_unlock(&base->lock);
    kirq_restore(flags);
    return queued;
}

int hrtimer_run(void)
{
    struct hrtimer_base *base = &bases[arch_cpu_id()];
    int64_t now = rtc_monotonic_ns(), soft = 0, next = 0;
    int ran = 0;
    struct hrtimer *timer;
    void (*fn)(struct hrtimer *timer);

    spin_lock(&base->lock);
    base->pass = 1;
    base->now = now;
    while (base->timers.rb_leftmost != NULL) {
        timer = rb_entry(base->timers.rb_leftmost, struct hrtimer, node);
        if (timer->soft > now) {
            soft = timer->soft;
            next = timer->expires;
            break;
        }
        (void)dequeue(base, timer);
        base->running = timer;
        fn = timer->fn;
        spin_unlock(&base->lock);
        fn(timer);
        ran = 1;
        spin_lock(&base->lock);
        base->running = NULL;
    }
    base->pass = 0;
    spin_unlock(&base->lock);
    timer_queue_at(soft, next);
    return ran;
}
