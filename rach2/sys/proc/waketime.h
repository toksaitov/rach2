/* Accounting from a timed wake's deadline to its return to user mode. */
#ifndef _WAKETIME_H_
#define _WAKETIME_H_

#include "../lib/kint.h"

/* Microseconds in disjoint stages. */
#define WAKE_IRQ     0
#define WAKE_TIMER   1
#define WAKE_QUEUE   2
#define WAKE_RETURN  3
#define WAKE_BLOCKED 4
#define WAKE_FIELDS  5

struct wake_record {
    uint32_t phase;              /* 0: none, 1: queued, 2: running, 3: blocked, 4: firing */
    uint32_t since;              /* stage start, microseconds modulo 2^32 */
    uint32_t part[WAKE_FIELDS];  /* the wake still on its way to user mode */
    uint32_t last[WAKE_FIELDS];  /* the most recent completed wake */
    uint32_t worst[WAKE_FIELDS]; /* the completed wake with greatest total */
    uint64_t sum[WAKE_FIELDS];   /* completed wakes, microseconds */
    uint32_t count;              /* completed wakes, modulo 2^32 */
};

struct process;

/** The monotonic clock in microseconds, modulo 2^32, one continuous clock
 * whatever reads it underneath, or 0 before the scheduler runs. */
uint32_t waketime_clock(void);

/** Start a timed wake of blocked user thread `p` at tick `due`.
 * A kernel thread has no user return and starts no record.
 * The caller holds the run queues' lock, under which a wake moves the
 * record's stage, with interrupts off; a waiter's queue's lock, when held,
 * comes before it. An unfinished wake keeps
 * its first deadline, including a later block before returning to user. */
void waketime_expire(struct process *p, uint64_t due);

/** Start a timed wake of `p` as `waketime_expire` does, for a deadline that
 * is a time and not a tick, the clock `late_ns` nanoseconds past it, as an
 * interrupt of the timer finds one: a sleeper's (`sched_wake_time_locked`),
 * or a timerfd's for a
 * thread that waits on it (`timerfd_wake_record`, timerfd.c). */
void waketime_expire_late(struct process *p, int64_t late_ns);

/** Account a change to phase 1 (queued), 2 (running), or 3 (blocked again).
 * The run queues' lock is held; a thread with no timed wake costs no clock
 * reading. */
void waketime_state(struct process *p, unsigned int phase);

/** Finish the current thread's wake just before its return to user mode,
 * with interrupts off. */
void waketime_return(void);

#endif
