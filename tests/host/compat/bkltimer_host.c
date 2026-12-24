/* The timers that run under a lock (bkltimer.h) for a host test: they
 * keep their times on the test's tick count and run when the test makes a
 * pass, so that a part which forgets to start its timer fails the test. */
#include "bkltimer_host.h"

#include "../../../rach2/sys/idle_timer.h"

#define TIMERS 32

static struct {
    struct bkl_timer *timer;
    uint64_t at;
} started[TIMERS];

/** The place of `t`, or the first free one, or none, TIMERS. */
static int place(const struct bkl_timer *t)
{
    int i, free = TIMERS;

    for (i = 0; i < TIMERS; i++) {
        if (started[i].timer == t) {
            return i;
        }
        if (!started[i].timer && free == TIMERS) {
            free = i;
        }
    }
    return free;
}

/** Nothing: the test's passes run the timers. */
void bkl_timer_event(struct hrtimer *timer)
{
    (void)timer;
}

/** Nothing, as `bkl_timer_event`: the mark of a timer whose work has locks of
 * its own. */
void own_timer_event(struct hrtimer *timer)
{
    (void)timer;
}

/** Nothing, as `bkl_timer_event`: the mark of a timer of the network's. */
void net_timer_event(struct hrtimer *timer)
{
    (void)timer;
}

/** The same, of one whose work is done beside other packets. */
void net_timer_event_beside(struct hrtimer *timer)
{
    (void)timer;
}

void (*bkl_host_net_drain)(void);

/** Run the work of a timer whose own function has taken its lock. */
void bkl_timer_work(struct bkl_timer *t)
{
    t->run();
}

/** Nothing: no test reads the rows of `bkl/tick`. */
__attribute__((weak)) uint64_t bkl_tick_charge(int part, uint64_t start)
{
    (void)part;
    return start;
}

/** A cycle count that stands still. */
__attribute__((weak)) uint64_t arch_cycles(void)
{
    return 0;
}

/** Give `t` the time `tick`. */
void bkl_timer_tick(struct bkl_timer *t, uint64_t tick)
{
    int i = place(t);

    if (i < TIMERS) {
        started[i].timer = t;
        started[i].at = tick;
    }
}

/** Give `t` the time `ticks` ticks from now, one at the least. */
void bkl_timer_in(struct bkl_timer *t, uint32_t ticks)
{
    bkl_timer_tick(t, tick_count() + (ticks != 0 ? ticks : 1u));
}

/** Give `t` the first tick at or past `ns`. */
void bkl_timer_at(struct bkl_timer *t, int64_t ns)
{
    bkl_timer_tick(t, ((uint64_t)ns + TICK_NS - 1u) / TICK_NS);
}

/** Give `t` the time `due`, of the tick count's low half, unless it has a
 * sooner one. */
void bkl_timer_by(struct bkl_timer *t, uint32_t due)
{
    int32_t left = (int32_t)(due - (uint32_t)tick_count());
    int64_t had = bkl_timer_left(t);

    if (left < 1) {
        left = 1;
    }
    if (had < 0 || had > left) {
        bkl_timer_in(t, (uint32_t)left);
    }
}

/** Give `t` the next tick, the soonest the test's count can tell. */
void bkl_timer_soon(struct bkl_timer *t)
{
    bkl_timer_in(t, 1);
}

/** Give `t` the next count that IDLE_LOOK_TICKS divides, unless it has a
 * sooner time. */
void bkl_timer_look(struct bkl_timer *t)
{
    uint32_t now = (uint32_t)tick_count();

    bkl_timer_by(t, now + IDLE_LOOK_TICKS - now % IDLE_LOOK_TICKS);
}

/** Forget the time of `t`. */
void bkl_timer_stop(struct bkl_timer *t)
{
    int i = place(t);

    if (i < TIMERS && started[i].timer == t) {
        started[i].timer = NULL;
    }
}

int64_t bkl_timer_left(const struct bkl_timer *t)
{
    uint64_t now = tick_count();
    int i = place(t);

    if (i == TIMERS || started[i].timer != t) {
        return -1;
    }
    return started[i].at > now ? (int64_t)(started[i].at - now) : 0;
}

int bkl_timers_pass(void)
{
    uint64_t now = tick_count();
    int i, n = 0;

    for (i = 0; i < TIMERS; i++) {
        struct bkl_timer *t = started[i].timer;

        if (t && started[i].at <= now) {
            started[i].timer = NULL;
            if (t->timer.fn == bkl_timer_event || t->timer.fn == net_timer_event ||
                t->timer.fn == net_timer_event_beside) {
                t->run();
            } else {
                t->timer.fn(&t->timer);
            }
            if ((t->timer.fn == net_timer_event || t->timer.fn == net_timer_event_beside) &&
                bkl_host_net_drain) {
                bkl_host_net_drain();
            }
            n++;
        }
    }
    return n;
}
