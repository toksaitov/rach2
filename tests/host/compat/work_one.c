/* The kernel's queues of work (proc/work.h) for a program of one thread: no
 * thread runs a queue, so whoever waits for a commit of the journal makes it
 * (`jbd2_turn_here`), and a work in the shared queue waits for
 * `work_one_run`. */
#include "../../../rach2/sys/proc/wait_queue.h"
#include "../../../rach2/sys/proc/work.h"
#include "work_one.h"

extern void k_panic(const char *s);

struct workq {
    int unused;
};
static struct workq shared, own;
struct workq *const work_shared = &shared;
static struct work *waits; /* the one work in `work_shared` */

/** Processes may sleep: 1. */
int sched_is_enabled(void)
{
    return 1;
}

/** A tick is a hundredth of a second. */
uint64_t tick_centisecs(uint32_t hundredths)
{
    return hundredths;
}

int work_threads_run(void)
{
    return 0;
}

/** The queue of a journal's thread, whose work never runs. */
struct workq *workq_create(const char *name, unsigned int flags)
{
    (void)name;
    (void)flags;
    return &own;
}

void work_init_key(struct work *work, void (*fn)(struct work *work), const char *name,
                   const struct lockdep_key *key)
{
    static const struct work none;

    (void)name;
    (void)key;
    *work = none;
    work->fn = fn;
}

int work_queue(struct workq *queue, struct work *work)
{
    work->queue = queue;
    if (queue == &shared) {
        if (waits && waits != work) {
            k_panic("two works at once");
        }
        waits = work;
    }
    return 1;
}

int work_cancel_wait(struct work *work)
{
    int waited = work->queue != 0;

    work->queue = 0;
    waits = waits == work ? 0 : waits;
    return waited;
}

/** Not reached: this is a thread's wait for its next work. */
int wq_wait_event_idle(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    (void)cond;
    (void)arg;
    k_panic("a thread of work runs");
    return 0;
}

int work_one_waits(void)
{
    return waits != 0;
}

void work_one_run(void)
{
    struct work *work = waits;

    waits = 0;
    if (work) {
        work->queue = 0;
        work->fn(work);
    }
}
