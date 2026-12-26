/*
 * psi: pressure stall information, the share of time in which threads
 * waited for memory, for the disks or for a processor, as Linux's
 * kernel/sched/psi.c counts it and /proc/pressure shows it.
 *
 * A resource's "some" time is time in which at least one thread that had
 * work stalled on it, and its "full" time is time in which every such
 * thread did, so that no work was done at all. Each counts on every
 * processor that has a thread to run or a thread stalled, weighted by how
 * many processors had one, so that on one processor the times are Linux's
 * own and on several they are what Linux's per-processor sum gives with
 * the threads spread evenly. A thread stalls on memory while it reclaims
 * (kswapd and direct reclaim) or reads back, or waits for, a page of the
 * working set: one that was active before the file cache evicted it or
 * reclaim wrote it to swap, and that came back soon. It stalls on the disks
 * while it waits for a request, and on a processor while it is ready and
 * another runs. The averages over 10, 60 and 300 seconds are folded every
 * two seconds, as Linux folds them.
 *
 * A cgroup's pressure, its memory.pressure, io.pressure and cpu.pressure,
 * is taken from samples of its threads' states every second tick while some
 * state of stall holds, since the scheduler keeps no count by group, by a
 * timer that runs from the first stall on, and from the start and end of
 * each of its threads' stalls on memory, so that a short one counts; the
 * root group's is the machine's.
 */
#ifndef _PSI_H_
#define _PSI_H_

#include "../lib/kint.h"

/* The resources, in Linux's order (enum psi_res). */
#define PSI_IO  0
#define PSI_MEM 1
#define PSI_CPU 2

/* The bits of a thread's `psi_flags`: stalled on memory, waiting for a
 * disk, asleep while stalled on memory, stalled on memory for its group's
 * limit (`psi_memstall_limit_enter`), and ready or running while stalled on
 * memory and marked asleep or waiting for a disk (`psi_sched_note`). */
#define PSI_TF_MEM   1u
#define PSI_TF_IO    2u
#define PSI_TF_SLEEP 4u
#define PSI_TF_LIMIT 8u
#define PSI_TF_WOKEN 16u

/* The most bytes `psi_text` writes, its terminating 0 among them. */
#define PSI_TEXT_MAX 160

struct procfs_text;
struct process;

/** Mark the calling thread as stalled on memory, as Linux's
 * psi_memstall_enter: `*pflags` keeps whether it was already, for the
 * `psi_memstall_leave` that ends the stall. Nothing in an interrupt. */
void psi_memstall_enter(unsigned long *pflags);

/** End the stall `psi_memstall_enter` began, unless it found one already
 * begun. */
void psi_memstall_leave(unsigned long *pflags);

/** Mark the calling thread as stalled on memory for its group's limit, as
 * `psi_memstall_enter` does, while it reclaims for the group or sleeps in
 * memory.high's throttle: the stall counts in /proc/pressure and in each
 * group's memory.pressure, as Linux counts it, but not in the figure the
 * rule of a sustained stall reads (`psi_units_judge`). A thread already stalled
 * stays as it was. */
void psi_memstall_limit_enter(unsigned long *pflags);

/** End the stall `psi_memstall_limit_enter` began. */
void psi_memstall_limit_leave(unsigned long *pflags);

/** Mark the calling thread as waiting for a disk, as Linux's
 * io_schedule_prepare: returns what `psi_io_leave` takes. Nothing in an
 * interrupt. */
int psi_io_enter(void);

/** End the wait `psi_io_enter` began. */
void psi_io_leave(int token);

/** Mark the calling thread, stalled on memory, as asleep, as a throttle's
 * wait is, so that it counts as a thread with work although it is not
 * ready: returns what `psi_memsleep_leave` takes. */
int psi_memsleep_enter(void);

/** End the sleep `psi_memsleep_enter` began. */
void psi_memsleep_leave(int token);

/** A cgroup's record of pressure, which its group keeps in `psi` and
 * frees with `psi_group_free`: NULL when the heap has no room. `unit` is
 * nonzero for a group right below the root (`psi_units_judge`). Takes a
 * spinlock. */
void *psi_group_new(int unit);

/** Free the record `psi_group_new` gave, once a grace period of RCU has passed
 * since a thread was in its group. */
void psi_group_free(void *group);

/** Write the text of resource `res` that /proc/pressure shows, or, for a
 * group's record, its cgroup's file shows, into `buf`, which has room for
 * PSI_TEXT_MAX bytes; returns its length. NULL is the machine's. */
uint32_t psi_text(void *group, int res, char *buf);

/* How long the rule of a sustained stall has held for a unit, which the rule
 * alone reads and writes (pressure.c, `unit_judge`): the tick since which it
 * holds, the pages of the working set read back by then, the count of the
 * rule's restarts at which it began, 0 while it does not hold, and whether no
 * frame was left to come back to throughout. All 0 in a new unit. */
struct psi_hold {
    uint64_t since, base;
    uint32_t round;
    int starved;
};

/**
 * Call `judge` for every unit with its number, its figure and its hold, under
 * the groups' lock, with interrupts off. A unit is what systemd-oomd judges by
 * its own pressure: a group right below the root, as system.slice and
 * user.slice are, with the groups under it; and, as one more, the programs in
 * the root group itself, which on a system without groups are all of them. The
 * figure is the avg10 of the "full" line of the unit's memory.pressure, in per
 * cent, but for the stalls for a group's limit, which count as the work or the
 * idle sleep they are to the machine: it is not short of memory for them. A
 * kernel thread, kswapd at its reclaim, is in no unit. Any context.
 */
void psi_units_judge(void (*judge)(uint32_t unit, uint32_t full, struct psi_hold *hold, void *arg),
                     void *arg);

/** Whether the thread `p` is in the unit of the number `unit`, which no other
 * unit has had or will have. Any context. */
int psi_unit_holds(uint32_t unit, const struct process *p);

/**
 * Follow a change of the scheduler's: `p` was made ready, switched away from or
 * switched to, and the threads ready to run may have changed in number. `p`'s
 * PSI_TF_WOKEN is set while it is ready or running, stalled on memory and
 * marked asleep or waiting for a disk, so that it counts as stalled and not
 * as work, as Linux counts a woken task in its stall as
 * TSK_MEMSTALL_RUNNING; and when the states move, the time since the last
 * change is added to the states that held, as Linux's psi_task_change and
 * psi_task_switch count at every enqueue, dequeue and switch. A processor
 * that goes idle and stops its tick is such a switch, and so is its wake,
 * so no stall time waits for a tick that does not come. The run queues'
 * lock is held, with interrupts off; a note that changes nothing takes no
 * lock and reads no clock.
 */
void psi_sched_note(struct process *p);

/** Append /proc/pressure's text of resource `res`, PSI_IO, PSI_MEM or
 * PSI_CPU, to `t`: a "some" line and a "full" line, each with the averages
 * as percentages and the total in microseconds. Returns 0. */
int psi_show(struct procfs_text *t, int res);

#endif /* _PSI_H_ */
