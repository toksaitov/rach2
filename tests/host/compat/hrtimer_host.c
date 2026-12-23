/* The kernel's timers (hrtimer.h) for a host test: they keep their times on
 * the clock the test defines, `rtc_monotonic_ns`, and run when the test makes
 * a pass, at the earliest time their starts allow and in the kernel's order, so
 * that a part which forgets to start its timer fails the test. */
#include "hrtimer_host.h"

#include "../../../rach2/sys/rtc.h"

#include <stddef.h>

#define TIMERS 32

static struct hrtimer *started[TIMERS];
/* When each was last started, in the order of the starts, and the last of
 * them. */
static unsigned long order[TIMERS], starts;
/* The clock's reading of the pass under way, or -1: a time not past it that a
 * function gives waits for the next pass. And the timer whose function runs. */
static int64_t pass_now = -1;
static const struct hrtimer *running;

/** Put `timer` among the started ones, once, as the last started. */
static void hold(struct hrtimer *timer)
{
    int i, free = TIMERS;

    for (i = 0; i < TIMERS; i++) {
        if (started[i] == timer) {
            order[i] = ++starts;
            return;
        }
        if (!started[i] && free == TIMERS) {
            free = i;
        }
    }
    if (free < TIMERS) {
        started[free] = timer;
        order[free] = ++starts;
    }
}

/** Take `timer` from the started ones, since its record may go. */
static void drop(const struct hrtimer *timer)
{
    int i;

    for (i = 0; i < TIMERS; i++) {
        if (started[i] == timer) {
            started[i] = NULL;
        }
    }
}

/** Make `timer` one that is not started and runs `fn`. */
void hrtimer_init(struct hrtimer *timer, void (*fn)(struct hrtimer *timer))
{
    static const struct hrtimer none;

    drop(timer);
    *timer = none;
    timer->fn = fn;
}

/** Give `timer` the time `ns`. */
void hrtimer_start_range(struct hrtimer *timer, int64_t ns, int64_t slack)
{
    if (ns <= pass_now) {
        ns = pass_now + 1;
    }
    timer->soft = ns;
    timer->expires = ns + slack;
    timer->queued = 1;
    hold(timer);
}

/** Give `timer` the time `ns`. */
void hrtimer_start(struct hrtimer *timer, int64_t ns)
{
    hrtimer_start_range(timer, ns, 0);
}

/** Forget the time of `timer`: 1 when it had one. */
int hrtimer_try_to_cancel(struct hrtimer *timer)
{
    int was = timer->queued;

    timer->queued = 0;
    drop(timer);
    return was;
}

/** `hrtimer_try_to_cancel`: no function runs beside the test. */
int hrtimer_cancel(struct hrtimer *timer)
{
    return hrtimer_try_to_cancel(timer);
}

/** Whether `timer` has a time or its function runs. */
int hrtimer_active(struct hrtimer *timer)
{
    return timer->queued || timer == running;
}

int64_t hrtimer_left(const struct hrtimer *timer)
{
    int64_t now = rtc_monotonic_ns();

    if (!timer->queued) {
        return -1;
    }
    return timer->soft > now ? timer->soft - now : 0;
}

/** The slot of the timer that runs next of those due by `now`: the first by its
 * latest time, of equal ones the first started, or -1 for none. */
static int next_due(int64_t now)
{
    int i, best = -1;

    for (i = 0; i < TIMERS; i++) {
        const struct hrtimer *t = started[i];

        if (t && t->queued && t->soft <= now &&
            (best < 0 || t->expires < started[best]->expires ||
             (t->expires == started[best]->expires && order[i] < order[best]))) {
            best = i;
        }
    }
    return best;
}

int hrtimers_pass(void)
{
    int64_t now = rtc_monotonic_ns();
    int i, n = 0;

    pass_now = now;
    while ((i = next_due(now)) >= 0) {
        struct hrtimer *timer = started[i];

        timer->queued = 0;
        started[i] = NULL;
        running = timer;
        timer->fn(timer);
        running = NULL;
        n++;
    }
    pass_now = -1;
    return n;
}
