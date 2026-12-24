/*
 * jbd2_commit.c: the commit of a journal's transactions, the thread that makes
 * it, and the journal's beginning, end and abort (jbd2.h).
 */

#include "jbd2.h"
#include "../lib/kerrno.h"
#include "../proc/sched.h"

int jbd2_open(const struct jbd2_setup *setup, struct jbd2 **out)
{
    (void)setup;
    *out = 0;
    return -EOPNOTSUPP;
}

/* A commit asked for already needs no second wake. */
void jbd2_commit_ask(struct jbd2 *j, uint32_t tid)
{
    uint32_t flags = spin_lock_irqsave(&j->lock);
    uint64_t cpus = 0;

    if (jbd2_tid_before(j->asked_tid, tid)) {
        j->asked_tid = tid;
        wq_wake_all_deferred(&j->commit_wq, &cpus);
    }
    spin_unlock_irqrestore(&j->lock, flags);
    sched_kick_cpus(cpus);
}

/* The commit's own wait, for the last handle, goes on: only a handle's end is
 * what it waits for. */
void jbd2_abort(struct jbd2 *j, int error)
{
    uint32_t flags = spin_lock_irqsave(&j->lock);
    uint64_t cpus = 0;
    int first = j->error == 0;

    if (first) {
        j->error = error;
        wq_wake_all_deferred(&j->room_wq, &cpus);
        wq_wake_all_deferred(&j->commit_wq, &cpus);
        wq_wake_all_deferred(&j->done_wq, &cpus);
    }
    spin_unlock_irqrestore(&j->lock, flags);
    sched_kick_cpus(cpus);
    if (first) {
        j->ops->aborted(j->arg, error);
    }
}

int jbd2_commit_wait(struct jbd2 *j, uint32_t tid)
{
    (void)j;
    (void)tid;
    return -EOPNOTSUPP;
}
