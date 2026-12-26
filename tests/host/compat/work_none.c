/* The kernel's queues of work (proc/work.h) for a host test in which none is
 * queued: a work is made and called off, and one queued stops the test. */
#include "../../../rach2/sys/proc/work.h"

struct workq *const work_shared = 0;

/** Make `work` one that runs `fn`, which no row asks for. */
void work_init_key(struct work *work, void (*fn)(struct work *work), const char *name,
                   const struct lockdep_key *key)
{
    static const struct work none;

    (void)name;
    (void)key;
    *work = none;
    work->fn = fn;
}

/** Not reached: no row queues a work. */
int work_queue(struct workq *queue, struct work *work)
{
    (void)queue;
    (void)work;
    __builtin_trap();
}

/** Not reached, as `work_queue`. */
int work_delay(struct workq *queue, struct work *work, int64_t ns)
{
    (void)ns;
    return work_queue(queue, work);
}

/** No work waits: 0. */
int work_cancel_wait(struct work *work)
{
    (void)work;
    return 0;
}
