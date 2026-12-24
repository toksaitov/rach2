/* The waits of proc/wait_queue.h for a host test of one thread: a condition
 * that does not hold at once could never come true, so the wait for it stops
 * the test with a trap. */
#include "../../../rach2/sys/proc/wait_queue.h"

/** Wait for `cond(arg)`, which must hold already. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    if (!cond(arg)) {
        __builtin_trap();
    }
    return 0;
}

/** Nobody sleeps. */
void wq_wake(wait_queue_t *wq, uint32_t kinds)
{
    (void)wq;
    (void)kinds;
}
