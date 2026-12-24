/* The kernel's queues of work (work.h) for a host test of one thread: a work
 * waits until the test makes a pass, and one with a time until a pass at which
 * the clock the test defines, `rtc_ticks_now`, has reached it. */
#include "work_host.h"

#include "../../../rach2/sys/proc/work.h"
#include "../../../rach2/sys/rtc.h"
#include "../../../rach2/sys/timer.h"

#include <stddef.h>

struct workq {
    const char *name;
};

#define QUEUES 4
static struct workq shared = {"kworker"}, queues[QUEUES];
struct workq *const work_shared = &shared;

/* The works that wait, through `next`, in the order queued. A work's `number`
 * is the tick it waits for, and `held` its runs in the pass under way. */
static struct work *waiting;

/** Make `work` one that waits for nothing. */
void work_init_key(struct work *work, void (*fn)(struct work *work), const char *name,
                   const struct lockdep_key *key)
{
    static const struct work none;

    (void)name;
    (void)key;
    *work = none;
    work->fn = fn;
}

/** Nothing: no work has its timer started here. */
void work_timer_event(struct hrtimer *timer)
{
    (void)timer;
}

/** A queue, or NULL once QUEUES are made. */
struct workq *workq_create(const char *name, unsigned int flags)
{
    static int made;

    (void)flags;
    if (made == QUEUES) {
        return NULL;
    }
    queues[made].name = name;
    return &queues[made++];
}

/** Have `work` wait for nothing: 1 when it did wait. */
int work_cancel(struct work *work)
{
    struct work **link = &waiting;

    while (*link && *link != work) {
        link = &(*link)->next;
    }
    if (!*link) {
        return 0;
    }
    *link = work->next;
    return 1;
}

/** `work_cancel`: no work runs while the test's one thread asks. */
int work_cancel_wait(struct work *work)
{
    return work_cancel(work);
}

/** Whether `work` waits. */
int work_pending(struct work *work)
{
    const struct work *w = waiting;

    while (w && w != work) {
        w = w->next;
    }
    return w != NULL;
}

/** Have `work` run `ns` from now, in place of any time it waited for: 1 when it
 * waited for nothing before. */
int work_delay(struct workq *queue, struct work *work, int64_t ns)
{
    int waited = work_cancel(work);
    struct work **link = &waiting;

    while (*link) {
        link = &(*link)->next;
    }
    *link = work;
    work->next = NULL;
    work->queue = queue;
    work->number = rtc_ticks_now() + (ns > 0 ? ((uint64_t)ns + TICK_NS - 1) / TICK_NS : 0);
    return !waited;
}

/** Have `work` run at the next pass: 0 when it would have anyway. */
int work_queue(struct workq *queue, struct work *work)
{
    if (work_pending(work) && work->number <= rtc_ticks_now()) {
        return 0;
    }
    (void)work_delay(queue, work, 0);
    return 1;
}

void works_pass(void)
{
    struct work *w;

    for (w = waiting; w; w = w->next) {
        w->held = 0;
    }
    for (;;) {
        for (w = waiting; w && (w->number > rtc_ticks_now() || w->held == 2); w = w->next) {
        }
        if (!w) {
            return;
        }
        (void)work_cancel(w);
        w->held++;
        w->fn(w);
    }
}
