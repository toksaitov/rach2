/* The kernel's queues of work (proc/work.h) for a program of one thread: no
 * thread runs a queue, so whoever waits for a commit of the journal makes it
 * (`jbd2_turn_here`), and the works in the shared queue wait for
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

/* The works in `work_shared`, first come first. */
#define WAITS 8
static struct work *waits[WAITS];
static int nwaits;

int (*work_one_early)(void);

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

/** Take `work` out of the shared queue: 1 when it was there. */
static int waits_drop(const struct work *work)
{
    int i, k = 0;

    for (i = 0; i < nwaits; i++) {
        if (waits[i] != work) {
            waits[k++] = waits[i];
        }
    }
    i = nwaits - k;
    nwaits = k;
    return i;
}

int work_queue(struct workq *queue, struct work *work)
{
    int waited = 0;

    work->queue = queue;
    if (queue == &shared) {
        waited = waits_drop(work);
        if (work_one_early && work_one_early()) {
            work->queue = 0;
            work->fn(work);
            return !waited;
        }
        if (nwaits == WAITS) {
            k_panic("too many works at once");
        }
        waits[nwaits++] = work;
    }
    return !waited;
}

/** `work_queue`: the time of a work comes when the test runs it. */
int work_delay(struct workq *queue, struct work *work, int64_t ns)
{
    (void)ns;
    return work_queue(queue, work);
}

int work_cancel_wait(struct work *work)
{
    int waited = work->queue != 0;

    work->queue = 0;
    (void)waits_drop(work);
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
    return nwaits != 0;
}

void work_one_run(void)
{
    int n;

    for (n = nwaits; n > 0 && nwaits != 0; n--) {
        struct work *work = waits[0];

        (void)waits_drop(work);
        work->queue = 0;
        work->fn(work);
    }
}
