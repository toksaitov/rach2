/*
 * suspend.c: suspend to idle, as suspend.h describes it.
 */

#include "suspend.h"

#include "mutex.h"
#include "process.h"
#include "sched.h"
#include "wait_queue.h"
#include "../arch/arch.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../network/driver/ath9k/ath9k.h"

/* The process that suspended, NULL while none has; the wake events
 * counted, which a suspend waits for the count to move past; and the queue
 * the suspender sleeps on, made at the first suspend. */
static struct process *volatile suspender;
static const struct process *kept; /* the thread a suspend does not hold (`suspend_keep`) */
static volatile unsigned int wakes;
static wait_queue_t suspend_wq;
static int suspend_ready;
static volatile int suspend_preparing;

/* Held by the one suspend under way until it has resumed, and by the shutdown
 * to the machine's end, as Linux's mutex of the name
 * (kernel/power/main.c). */
static struct mutex system_transition_mutex = {0,
                                               -1,
                                               0,
                                               {0}
#ifdef RACH2_LOCKDEP
                                               ,
                                               LOCKDEP_MAP_STATIC("system_transition_mutex")
#endif
};

/** Whether a wake has come since the count `arg` points at was taken. */
static int woken(void *arg)
{
    return wakes != *(const unsigned int *)arg;
}

/** Stop the card, freeze processes until a wake or signal, and restart it.
 * A preparation or freeze already in progress returns -EBUSY. A signal
 * returns -EINTR after resume; a radio resume error is logged separately. */
int suspend_to_idle(void)
{
    unsigned int from;
    int rc, resume_rc;

    if (!mutex_trylock(&system_transition_mutex)) {
        return -EBUSY;
    }
    if (!suspend_ready) {
        wait_queue_init(&suspend_wq);
        suspend_ready = 1;
    }
    from = wakes;
    suspend_preparing = 1;
    ath9k_suspend_all();
    suspender = current_proc;
    sched_hold_waits(1);
    suspend_preparing = 0;
    klog(KLOG_INFO, "suspend", "freeze: the processes are held until a wake event");
    rc = wq_wait_event(&suspend_wq, woken, &from);
    suspend_preparing = 1;
    suspender = NULL;
    sched_hold_waits(0);
    resume_rc = ath9k_resume_all();
    suspend_preparing = 0;
    mutex_unlock(&system_transition_mutex);
    if (resume_rc)
        klog(KLOG_ERR, "ath9k", "resume: failed: %d", resume_rc);
    klog(KLOG_INFO, "suspend", "freeze: %s", rc < 0 ? "ended by a signal" : "woken");
    return rc < 0 ? -EINTR : 0;
}

void suspend_shut(void)
{
    mutex_lock(&system_transition_mutex);
}

int suspend_lets_run(const struct process *p)
{
    return !suspender || p == suspender || p == kept;
}

void suspend_keep(const struct process *p)
{
    kept = p;
}

/** A keyboard's report calls it on any processor without the big lock. So
 * `suspend_preparing` is read first, which a suspend clears only once
 * `suspender` is set, and the count is raised by a compare and exchange. */
void suspend_wake(void)
{
    unsigned int was;

    if (suspend_preparing || suspender) {
        do {
            was = wakes;
        } while (arch_atomic_cmpxchg(&wakes, was, was + 1u) != was);
        wq_wake_all(&suspend_wq);
    }
}
