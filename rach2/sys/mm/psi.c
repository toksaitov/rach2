/*
 * psi.c: the counts of stalled threads, the time in each state of stall
 * and its averages, as psi.h describes them.
 */

#include "psi.h"

#include "kheap.h"
#include "../svctimer.h"
#include "../fs/procfs.h"
#include "../lib/kirq.h"
#include "../lib/rcu.h"
#include "../lib/spinlock.h"
#include "../proc/cgroup/tree.h"
#include "../proc/percpu.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/smp.h"
#include "../proc/waketime.h"
#include "../rtc.h"
#include "../timer.h"
#include "pressure.h"

/* The states, some and full of each resource, in Linux's order. */
#define PSI_STATES      6
#define STATE_SOME(res) ((res) * 2)
#define STATE_FULL(res) ((res) * 2 + 1)

/* Linux's averages: fixed point with 11 bits of fraction, folded every
 * PSI_FREQ ticks by e^(-2/10), e^(-2/60) and e^(-2/300). */
#define FSHIFT   11
#define FIXED_1  (1u << FSHIFT)
#define EXP_10s  1677u
#define EXP_60s  1981u
#define EXP_300s 2034u
#define PSI_FREQ (2u * TICK_HZ + 1u)

/* The ticks between two samples of the groups' threads. */
#define PSI_GROUP_TICKS 2u

/* The time in each state and its averages, the whole machine's or a
 * group's. */
struct psi_avgs {
    uint64_t total[PSI_STATES];     /* microseconds in each state */
    uint32_t avg[PSI_STATES][3];    /* over 10, 60 and 300 s, fixed point */
    uint64_t avg_total[PSI_STATES]; /* the part of `total` the averages took in */
    uint64_t avg_last;              /* the clock at the last fold */
    uint64_t avg_next;              /* the clock of the next, 0 before the first */
};

/* The processors in each state of a group, of `of` with a thread that has work;
 * and those full of memory's stall by the unit's own counts, `its_full` of
 * `its_of`. */
struct psi_group_shares {
    uint32_t share[PSI_STATES], of;
    uint32_t its_full, its_of;
};

/*
 * A cgroup's pressure, from counts of its threads and its descendants':
 * `nonidle` had work, ready or stalled; `mem` stalled on memory; `io` waited
 * for a disk; `queued` were ready to run and `oncpu` of them ran; `work` were
 * ready and not stalled on memory. The shares of each state, set from them,
 * hold until the next change. While programs stall on memory (`following`) the
 * counts follow each wake, each switch and each stall's start and end
 * (`psi_group_note`), as Linux's psi_task_change does; at other times
 * `psi_sample` alone sets them, every PSI_GROUP_TICKS while some state holds,
 * from the states it finds the threads in, as it sets them right at all times.
 *
 * A record that is a unit, `unit` its number, counts the same again as the
 * rule of a sustained stall reads it (`psi_units_judge`), with the stalls for a
 * group's limit left out: `its_nonidle`, `its_mem` and `its_work`, and the time
 * full of memory's stall by them, with its averages, in `its`, in the one state
 * alone.
 *
 * All under `groups_lock`, which Linux has in two, a group's `avgs_lock` and
 * the sequence count of its per-processor times. A group's record is reached
 * through a thread's group in a read section of RCU, a grace period after
 * which it is freed (cgroup/tree.h).
 */
struct psi_group {
    struct psi_group *next; /* on `groups` */
    uint32_t nonidle, mem, io, queued, oncpu, work;
    uint32_t its_nonidle, its_mem, its_work;
    struct psi_group_shares now;
    uint64_t at; /* the clock when the shares were last added in */
    struct psi_avgs avgs;
    uint32_t unit; /* or UNIT_NONE */
    struct psi_avgs its;
    struct psi_hold hold; /* the rule's */
};

/* The numbers of units: of the programs in the root group itself, and of a
 * group that is none. The others are given in order and not again. */
#define UNIT_ROOT 0u
#define UNIT_NONE 0xFFFFFFFFu

/* What a thread counts for in its groups (`psi_group_bits`). */
#define GB_NONIDLE     1u
#define GB_MEM         2u
#define GB_IO          4u
#define GB_QUEUED      8u
#define GB_ONCPU       16u
#define GB_WORK        32u
/* The same with a stall for a group's limit left out, in the unit's counts. */
#define GB_ITS_NONIDLE 64u
#define GB_ITS_MEM     128u
#define GB_ITS_WORK    256u

static struct spinlock psi_lock = SPINLOCK_INIT_NAMED("psi");

/* The groups' lock, taken under the run queues' lock and before `psi_lock`. */
static struct spinlock groups_lock = SPINLOCK_INIT_NAMED("psi_groups");

/* The threads stalled on memory that neither wait for a disk nor sleep,
 * and so run; those that wait for one, a refault's read; those that sleep,
 * a throttle's wait; and every thread waiting for a disk, the second among
 * them. Under `psi_lock`. */
static uint32_t nr_mem_run, nr_mem_io, nr_mem_sleep, nr_io;

/* The threads of `nr_mem_io` and `nr_mem_sleep` that are ready or running
 * (PSI_TF_WOKEN). Under `psi_lock`. */
static uint32_t mem_woken;

/* The processors in each state, of `of` that have a thread to run or one
 * stalled. */
struct psi_shares {
    uint32_t share[PSI_STATES], of;
};

/* The shares as the counts stood at the last change, and the threads ready
 * to run they were set from (`sched_nr_runnable`), which the scheduler's
 * note compares without the lock (`psi_sched_note`). Under `psi_lock`. */
static struct psi_shares shares;
static uint32_t ready_seen;

/* Whether no state holds and no thread is marked, so that a change of the
 * threads ready to run changes nothing while they are no more than the
 * processors (`psi_sched_note`). Written under `psi_lock`, read without. */
static volatile int quiet;

/* The clock at the first reading, in microseconds of the monotonic clock. */
static uint64_t clock_first;
static int clock_started;

/* The whole machine's states and the clock when their totals were last
 * brought up to date. Under `psi_lock`. */
static struct psi_avgs sys;
static uint64_t counted_at;

/* The record of the programs in the root group itself, the unit UNIT_ROOT,
 * which leaves the groups under it out; every record, that one last; the
 * number of the last sample of them; and the last unit's. Under
 * `groups_lock`. */
static struct psi_group root_programs;
static struct psi_group *groups = &root_programs;
static uint32_t group_gen, last_unit;

/* Whether the groups' counts follow each wake and switch, from a program's
 * stall on memory until PSI_FREQ ticks have passed with none, and the tick of
 * the last one. Written under `psi_lock`; the scheduler's note reads the first
 * without. */
static volatile int following;
static uint64_t stalled_at;

/* The threads marked PSI_TF_MEM or PSI_TF_IO, by their `psi_next`. Under
 * `psi_lock`. */
static process_t *marked;

/* The timer of the samples, and how it stands: off, while no state of stall
 * has held for a period of the averages; for the last time, at the end of
 * that period, whose stalls it folds; or every PSI_GROUP_TICKS, while some
 * state holds. Linux's psi_avgs_work stops as well once a period had no work
 * (kernel/sched/psi.c). Under `psi_lock`. */
static void psi_sample(void);
static struct svc_timer sampler = SVC_TIMER_INIT(psi_sample);
static enum { SAMPLER_OFF, SAMPLER_LAST, SAMPLER_ON } sampling;

/** The smaller of `a` and `b`. */
static uint32_t lesser(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}

/** The clock: microseconds since the first reading, by the monotonic clock,
 * as Linux's PSI counts cpu_clock (kernel/sched/psi.c), which reads the TSC
 * and no device, since a wake and a switch read it under the run queues'
 * lock. Under `psi_lock`. */
static uint64_t psi_clock(void)
{
    uint64_t now = tick_div64((uint64_t)rtc_monotonic_ns(), 1000u, NULL);

    if (!clock_started) {
        clock_started = 1;
        clock_first = now;
    }
    return now - clock_first;
}

/** Add `d` microseconds to each state of `a` that the shares `sh` of `of`
 * processors say held. */
static void psi_add(struct psi_avgs *a, const uint32_t *sh, uint32_t of, uint64_t d)
{
    int s;

    if (of == 0 || d == 0) {
        return;
    }
    for (s = 0; s < PSI_STATES; s++) {
        if (sh[s] == of) {
            a->total[s] += d;
        } else if (sh[s] != 0) {
            a->total[s] += tick_div(d * sh[s], of, NULL);
        }
    }
}

/** Add the time since the last count to each state the shares say held.
 * Under `psi_lock`. */
static void psi_count(void)
{
    uint64_t now = psi_clock(), d = now - counted_at;

    counted_at = now;
    psi_add(&sys, shares.share, shares.of, d);
}

/**
 * Set the shares `*s` from the counts and the threads ready to run now,
 * which it keeps in `ready_seen`. A processor counts when it has a thread
 * ready or stalled, up to the processors there are; of those, some of
 * memory holds where a thread stalled on memory is, full of memory where no
 * thread that does work is, and the like for the disks; some of the
 * processors where more threads are ready than processors. Linux has no
 * full of the processors for the whole machine. The threads stalled on
 * memory that are not asleep in a throttle or a disk's wait are taken to be
 * among the ready, as many as there are, and the rest to sleep on a mutex or
 * another wait inside the stall: those still have work, as Linux counts a
 * task's TSK_MEMSTALL whether or not it runs, and without them a stall whose
 * threads all waited for one lock counted nothing. Those asleep in a throttle
 * or a disk's wait that are ready or running (PSI_TF_WOKEN) are among the
 * ready, and count as stalled and not as work. Under `psi_lock`.
 */
static void psi_share(struct psi_shares *s)
{
    uint32_t cpus = (uint32_t)smp_cpu_count(), ready = sched_nr_runnable(), mem, work, asleep, n;
    uint32_t waits = nr_mem_io + nr_mem_sleep, woken, others;

    ready_seen = ready;
    woken = lesser(lesser(mem_woken, waits), ready);
    others = ready - woken;
    mem = nr_mem_run + waits;
    work = others > nr_mem_run ? others - nr_mem_run : 0;
    asleep = nr_mem_run > others ? nr_mem_run - others : 0;
    n = lesser(ready + asleep + nr_io + nr_mem_sleep - woken, cpus);
    s->of = n;
    s->share[STATE_SOME(PSI_MEM)] = lesser(mem, n);
    s->share[STATE_FULL(PSI_MEM)] = lesser(mem, n - lesser(work, n));
    s->share[STATE_SOME(PSI_IO)] = lesser(nr_io, n);
    s->share[STATE_FULL(PSI_IO)] = lesser(nr_io, n - lesser(ready, n));
    s->share[STATE_SOME(PSI_CPU)] = lesser(ready > cpus ? ready - cpus : 0, n);
    s->share[STATE_FULL(PSI_CPU)] = 0;
}

/** Whether the shares `a` and `b` count the same time: the same processors
 * in each state, of as many processors when some state holds. */
static int psi_same(const struct psi_shares *a, const struct psi_shares *b)
{
    uint32_t held = 0;
    int s;

    for (s = 0; s < PSI_STATES; s++) {
        if (a->share[s] != b->share[s]) {
            return 0;
        }
        held |= a->share[s];
    }
    return held == 0 || a->of == b->of;
}

/** Whether some state of stall holds on some processor. Under `psi_lock`. */
static int psi_held(void)
{
    uint32_t held = 0;
    int s;

    for (s = 0; s < PSI_STATES; s++) {
        held |= shares.share[s];
    }
    return held != 0;
}

/** Start the samples when a state of stall holds and they do not run. Under
 * `psi_lock`. */
static void psi_sample_start(void)
{
    if (sampling != SAMPLER_ON && psi_held()) {
        sampling = SAMPLER_ON;
        svc_timer_in(&sampler, PSI_GROUP_TICKS);
    }
}

/** Set the shares again, first adding the time since the last count to the
 * states the old shares held when the new ones differ, as Linux's
 * psi_group_change counts at every change of a processor's tasks. Under
 * `psi_lock`. */
static void psi_change(void)
{
    struct psi_shares s;

    psi_share(&s);
    if (!psi_same(&s, &shares)) {
        psi_count();
        shares = s;
        psi_sample_start();
    }
    quiet = marked == NULL && !psi_held();
}

/** `decay` to the power `n` in the averages' fixed point, as Linux's
 * fixed_power_int takes it. */
static uint32_t psi_power(uint32_t decay, uint64_t n)
{
    uint32_t result = FIXED_1;

    while (n != 0) {
        if (n & 1u) {
            result = (result * decay + FIXED_1 / 2u) >> FSHIFT;
        }
        n >>= 1;
        decay = (decay * decay + FIXED_1 / 2u) >> FSHIFT;
    }
    return result;
}

/** Linux's calc_load: `load` decayed by `decay`, plus `active` times what
 * the decay took off, rounded up while `active` is above it. */
static uint32_t psi_fold(uint32_t load, uint32_t decay, uint32_t active)
{
    uint32_t next = load * decay + active * (FIXED_1 - decay);

    if (active >= load) {
        next += FIXED_1 - 1u;
    }
    return next >> FSHIFT;
}

/** Fold the averages of every state of `a` at `now`, as Linux's
 * update_averages: each period with no fold counts as one of no stall, and
 * the last as the share of it the state held. */
static void psi_average(struct psi_avgs *a, uint64_t now)
{
    static const uint32_t decay[3] = {EXP_10s, EXP_60s, EXP_300s};
    uint64_t period_us = (uint64_t)PSI_FREQ * (1000000u / TICK_HZ);
    uint64_t missed = 0, period, sample;
    uint32_t pct;
    int s, w;

    if (now - a->avg_next >= period_us) {
        missed = tick_div64(now - a->avg_next, period_us, NULL);
    }
    a->avg_next += (1u + missed) * period_us;
    period = now - (a->avg_last + missed * period_us);
    a->avg_last = now;
    for (s = 0; s < PSI_STATES; s++) {
        sample = a->total[s] - a->avg_total[s];
        if (sample > period) {
            sample = period;
        }
        a->avg_total[s] += sample;
        pct = period != 0 ? (uint32_t)tick_div64(sample * 100u, period, NULL) * FIXED_1 : 0;
        for (w = 0; w < 3; w++) {
            if (missed != 0) {
                a->avg[s][w] = psi_fold(a->avg[s][w], psi_power(decay[w], missed), 0);
            }
            a->avg[s][w] = psi_fold(a->avg[s][w], decay[w], pct);
        }
    }
}

/** Start the averages of `a` at `now`, or fold them when it is time. */
static void psi_average_due(struct psi_avgs *a, uint64_t now)
{
    if (a->avg_next == 0) {
        a->avg_last = now;
        a->avg_next = now + (uint64_t)PSI_FREQ * (1000000u / TICK_HZ);
    } else if (now >= a->avg_next) {
        psi_average(a, now);
    }
}

/** Bring the totals up to date, the shares with them, and the averages
 * when their fold is due. Under `psi_lock`. */
static void psi_update(void)
{
    psi_count();
    psi_share(&shares);
    psi_sample_start();
    psi_average_due(&sys, counted_at);
}

/** Whether the caller is a thread that may mark itself. */
static int psi_may_mark(void)
{
    return current_proc && !in_interrupt();
}

/** PSI_TF_WOKEN for a thread with the marks `f`, ready or running when
 * `ready`: set when it is stalled on memory and marked asleep in a throttle
 * or waiting for a disk, and yet ready, woken and not yet past its mark or
 * not yet asleep, as Linux's TSK_MEMSTALL_RUNNING; else 0. */
static uint32_t psi_woken(uint32_t f, int ready)
{
    return ready && (f & PSI_TF_MEM) && (f & (PSI_TF_SLEEP | PSI_TF_IO)) ? PSI_TF_WOKEN : 0;
}

/** Add a thread with the marks `f` to the counts, `d` 1, or take it off
 * them, `d` 0xFFFFFFFF. Under `psi_lock`. */
static void psi_tally(uint32_t f, uint32_t d)
{
    if (f & PSI_TF_IO) {
        nr_io += d;
    }
    if (!(f & PSI_TF_MEM)) {
        return;
    }
    if (f & PSI_TF_IO) {
        nr_mem_io += d;
    } else if (f & PSI_TF_SLEEP) {
        nr_mem_sleep += d;
    } else {
        nr_mem_run += d;
    }
    if (f & PSI_TF_WOKEN) {
        mem_woken += d;
    }
}

/** Keep `p` among the marked threads when its marks `f` say so. Under
 * `psi_lock`. */
static void psi_link(process_t *p, uint32_t f)
{
    int is = (f & (PSI_TF_MEM | PSI_TF_IO)) != 0;

    if (is == (p->psi_at != NULL)) {
        return;
    }
    if (is) {
        p->psi_next = marked;
        p->psi_at = &marked;
        if (marked) {
            marked->psi_at = &p->psi_next;
        }
        marked = p;
    } else {
        *p->psi_at = p->psi_next;
        if (p->psi_next) {
            p->psi_next->psi_at = p->psi_at;
        }
        p->psi_next = NULL;
        p->psi_at = NULL;
    }
}

/** Give thread `p` the marks `f`, its PSI_TF_WOKEN set by `ready`, moving
 * it between the counts, and set the shares again (`psi_change`). The marks
 * are stored in one write, so that the scheduler's note, which reads them
 * without the lock, never finds half of a change. Under `psi_lock`. */
static void psi_mark(process_t *p, uint32_t f, int ready)
{
    psi_tally(p->psi_flags, 0xFFFFFFFFu);
    f = (f & ~PSI_TF_WOKEN) | psi_woken(f, ready);
    psi_tally(f, 1u);
    psi_link(p, f);
    p->psi_flags = f;
    if (marked) {
        quiet = 0; /* before the shares read the threads ready to run */
    }
    psi_change();
}

static void psi_group_stall(uint64_t now);
static void psi_group_note(process_t *p);

/** Mark the calling thread stalled on memory, with `lim` PSI_TF_LIMIT for
 * a stall for its group's limit or 0, as `psi_memstall_enter` says. */
static void psi_stall_enter(unsigned long *pflags, uint32_t lim)
{
    uint32_t flags;
    uint64_t now;

    *pflags = 1;
    if (!psi_may_mark() || (current_proc->psi_flags & PSI_TF_MEM)) {
        return;
    }
    *pflags = 0;
    flags = spin_lock_irqsave(&psi_lock);
    if (!proc_is_kthread(current_proc)) {
        stalled_at = tick_count();
        following = 1;
    }
    psi_mark(current_proc, current_proc->psi_flags | PSI_TF_MEM | lim, 1);
    now = psi_clock();
    spin_unlock_irqrestore(&psi_lock, flags);
    psi_group_stall(now);
}

void psi_memstall_enter(unsigned long *pflags)
{
    psi_stall_enter(pflags, 0);
}

void psi_memstall_leave(unsigned long *pflags)
{
    uint32_t flags;
    uint64_t now;

    if (*pflags || !psi_may_mark() || !(current_proc->psi_flags & PSI_TF_MEM)) {
        return;
    }
    flags = spin_lock_irqsave(&psi_lock);
    psi_mark(current_proc, current_proc->psi_flags & ~(PSI_TF_MEM | PSI_TF_LIMIT), 1);
    now = psi_clock();
    spin_unlock_irqrestore(&psi_lock, flags);
    psi_group_stall(now);
}

void psi_memstall_limit_enter(unsigned long *pflags)
{
    psi_stall_enter(pflags, PSI_TF_LIMIT);
}

void psi_memstall_limit_leave(unsigned long *pflags)
{
    psi_memstall_leave(pflags);
}

int psi_io_enter(void)
{
    uint32_t flags;

    if (!psi_may_mark() || (current_proc->psi_flags & PSI_TF_IO)) {
        return 1;
    }
    flags = spin_lock_irqsave(&psi_lock);
    psi_mark(current_proc, current_proc->psi_flags | PSI_TF_IO, 1);
    spin_unlock(&psi_lock);
    psi_group_note(current_proc);
    kirq_restore(flags);
    return 0;
}

void psi_io_leave(int token)
{
    uint32_t flags;

    if (token || !psi_may_mark() || !(current_proc->psi_flags & PSI_TF_IO)) {
        return;
    }
    flags = spin_lock_irqsave(&psi_lock);
    psi_mark(current_proc, current_proc->psi_flags & ~PSI_TF_IO, 1);
    spin_unlock(&psi_lock);
    psi_group_note(current_proc);
    kirq_restore(flags);
}

int psi_memsleep_enter(void)
{
    uint32_t flags;

    if (!psi_may_mark() || (current_proc->psi_flags & (PSI_TF_SLEEP | PSI_TF_IO)) ||
        !(current_proc->psi_flags & PSI_TF_MEM)) {
        return 1;
    }
    flags = spin_lock_irqsave(&psi_lock);
    psi_mark(current_proc, current_proc->psi_flags | PSI_TF_SLEEP, 1);
    spin_unlock_irqrestore(&psi_lock, flags);
    return 0;
}

void psi_memsleep_leave(int token)
{
    uint32_t flags;

    if (token || !psi_may_mark() || !(current_proc->psi_flags & PSI_TF_SLEEP)) {
        return;
    }
    flags = spin_lock_irqsave(&psi_lock);
    psi_mark(current_proc, current_proc->psi_flags & ~PSI_TF_SLEEP, 1);
    spin_unlock_irqrestore(&psi_lock, flags);
}

/** A change that comes between a mark's store of `quiet` and its count of the
 * threads ready to run may find neither, and the sample of the next period
 * then puts the shares right (`psi_sample`). */
void psi_sched_note(struct process *p)
{
    int ready = p->state == PROC_READY || p->state == PROC_RUNNING;
    uint32_t f = p->psi_flags, flags, n;

    psi_group_note(p);
    if (psi_woken(f, ready) == (f & PSI_TF_WOKEN)) {
        n = sched_nr_runnable();
        if (n == ready_seen || (quiet && n <= (uint32_t)smp_cpu_count())) {
            return; /* read without the lock: every change is noted after it */
        }
    }
    flags = spin_lock_irqsave(&psi_lock);
    psi_mark(p, p->psi_flags, ready);
    spin_unlock_irqrestore(&psi_lock, flags);
}

/** The part of `psi_group_bits` that a unit's own counts take. A stall for a
 * group's limit is there the work of a thread that runs, and nothing of one
 * that sleeps, since the machine is not short of memory for it. */
static uint32_t psi_its_bits(uint32_t mem, uint32_t io, uint32_t queued, uint32_t limit)
{
    uint32_t bits = 0;

    if (limit) {
        mem = 0;
    }
    if (queued || mem || io) {
        bits |= GB_ITS_NONIDLE;
    }
    bits |= mem ? GB_ITS_MEM : 0u;
    bits |= queued && !mem ? GB_ITS_WORK : 0u;
    return bits;
}

/** What thread `p` counts for in its groups now: GB_ bits, or 0 when it
 * has no work and no stall. */
static uint32_t psi_group_bits(const process_t *p)
{
    uint32_t mem = (p->psi_flags & PSI_TF_MEM) != 0, io = (p->psi_flags & PSI_TF_IO) != 0;
    uint32_t oncpu = p->state == PROC_RUNNING, queued = oncpu || p->state == PROC_READY;
    uint32_t bits = GB_NONIDLE;

    if (!queued && !mem && !io) {
        return 0;
    }
    bits |= mem ? GB_MEM : 0u;
    bits |= io ? GB_IO : 0u;
    bits |= queued ? GB_QUEUED : 0u;
    bits |= oncpu ? GB_ONCPU : 0u;
    bits |= queued && !mem ? GB_WORK : 0u;
    return bits | psi_its_bits(mem, io, queued, p->psi_flags & PSI_TF_LIMIT);
}

/** `n` with one added when `bits` holds `bit`, or one taken off when `off`
 * as well, never below 0. */
static uint32_t psi_counted(uint32_t n, uint32_t bits, uint32_t bit, int off)
{
    if (!(bits & bit)) {
        return n;
    }
    if (!off) {
        return n + 1u;
    }
    return n != 0 ? n - 1u : 0u;
}

/** Add the counts `bits` to group `g`, or take them off when `off`. */
static void psi_group_add(struct psi_group *g, uint32_t bits, int off)
{
    g->nonidle = psi_counted(g->nonidle, bits, GB_NONIDLE, off);
    g->mem = psi_counted(g->mem, bits, GB_MEM, off);
    g->io = psi_counted(g->io, bits, GB_IO, off);
    g->queued = psi_counted(g->queued, bits, GB_QUEUED, off);
    g->oncpu = psi_counted(g->oncpu, bits, GB_ONCPU, off);
    g->work = psi_counted(g->work, bits, GB_WORK, off);
    g->its_nonidle = psi_counted(g->its_nonidle, bits, GB_ITS_NONIDLE, off);
    g->its_mem = psi_counted(g->its_mem, bits, GB_ITS_MEM, off);
    g->its_work = psi_counted(g->its_work, bits, GB_ITS_WORK, off);
}

/** The record in which a thread of the group `in` counts for `c`, that group or
 * one above it: the group's own, or `root_programs` for a thread of the root
 * group itself; else NULL. */
static struct psi_group *psi_record(const struct cgroup *c, const struct cgroup *in)
{
    if (c->parent) {
        return (struct psi_group *)c->psi;
    }
    return c == in ? &root_programs : NULL;
}

/** Add the time up to `now` to the states of `g` at the shares it has. */
static void psi_group_time(struct psi_group *g, uint64_t now)
{
    const struct psi_group_shares *s = &g->now;

    if (now <= g->at) {
        return;
    }
    psi_add(&g->avgs, s->share, s->of, now - g->at);
    if (s->its_full != 0) {
        g->its.total[STATE_FULL(PSI_MEM)] += tick_div((now - g->at) * s->its_full, s->its_of, NULL);
    }
    g->at = now;
}

/** Set the shares of `g` from its counts, as `psi_share` sets the machine's,
 * with "full" of the processors held where threads were ready and none of them
 * ran, as Linux has it for a group. The time up to `now` is first added to the
 * states the old shares held, when the new ones differ. */
static void psi_group_share(struct psi_group *g, uint64_t now)
{
    uint32_t cpus = (uint32_t)smp_cpu_count(), n = lesser(g->nonidle, cpus);
    uint32_t waiting = g->queued - lesser(g->oncpu, g->queued);
    struct psi_group_shares s;
    int same, i;

    s.of = n;
    s.share[STATE_SOME(PSI_MEM)] = lesser(g->mem, n);
    s.share[STATE_FULL(PSI_MEM)] = lesser(g->mem, n - lesser(g->work, n));
    s.share[STATE_SOME(PSI_IO)] = lesser(g->io, n);
    s.share[STATE_FULL(PSI_IO)] = lesser(g->io, n - lesser(g->queued, n));
    s.share[STATE_SOME(PSI_CPU)] = lesser(waiting, n);
    s.share[STATE_FULL(PSI_CPU)] = g->oncpu == 0 ? lesser(waiting, n) : 0;
    s.its_of = lesser(g->its_nonidle, cpus);
    s.its_full = lesser(g->its_mem, s.its_of - lesser(g->its_work, s.its_of));
    same = s.of == g->now.of && s.its_of == g->now.its_of && s.its_full == g->now.its_full;
    for (i = 0; i < PSI_STATES; i++) {
        same = same && s.share[i] == g->now.share[i];
    }
    if (!same) {
        psi_group_time(g, now);
        g->now = s;
    }
}

/** Fold the averages of `g` at `now` when it is time. */
static void psi_group_average(struct psi_group *g, uint64_t now)
{
    psi_average_due(&g->avgs, now);
    if (g->unit != UNIT_NONE) {
        psi_average_due(&g->its, now);
    }
}

/** Add thread `p`'s state to the counts of its group and of each group
 * above it that has a record (`psi_record`), and keep what was counted in `p`.
 * Under `groups_lock`, in a read section of RCU. */
static void psi_group_count(process_t *p)
{
    struct cgroup *in = cgroup_member(p), *c;
    struct psi_group *g;

    p->psi_group_bits = psi_group_bits(p);
    p->psi_group_gen = group_gen;
    p->psi_group_in = in;
    if (p->psi_group_bits == 0) {
        return;
    }
    for (c = in; c; c = c->parent) {
        g = psi_record(c, in);
        if (g) {
            psi_group_add(g, p->psi_group_bits, 0);
        }
    }
}

/**
 * Count in its groups the state the thread `p` has at `now`, in place of the
 * one it was counted with, and set their shares again. What it was counted
 * with is taken off only when this period's sample, or a change since, counted
 * it in the same group; a thread that left its group stays in that one's counts
 * until the next sample. Any thread but a kernel thread; takes `groups_lock`,
 * with interrupts off.
 */
static void psi_group_move(process_t *p, uint64_t now)
{
    struct cgroup *c, *in;
    struct psi_group *g;
    uint32_t bits, was;

    spin_lock(&groups_lock);
    rcu_read_lock();
    in = cgroup_member(p);
    bits = psi_group_bits(p);
    was = p->psi_group_gen == group_gen && p->psi_group_in == in ? p->psi_group_bits : 0u;
    p->psi_group_bits = bits;
    p->psi_group_gen = group_gen;
    p->psi_group_in = in;
    for (c = in; c; c = c->parent) {
        g = psi_record(c, in);
        if (g) {
            psi_group_add(g, was, 1);
            psi_group_add(g, bits, 0);
            psi_group_share(g, now);
        }
    }
    rcu_read_unlock();
    spin_unlock(&groups_lock);
}

/** Count the calling thread's stall on memory, begun or ended at `now`, in its
 * groups at once (`psi_group_move`): memory.high's reclaim, shorter than the
 * samples' period, otherwise fell between two of them and showed no stall in
 * its group's memory.pressure. */
static void psi_group_stall(uint64_t now)
{
    uint32_t flags;

    if (!proc_is_kthread(current_proc)) {
        flags = kirq_save();
        psi_group_move(current_proc, now);
        kirq_restore(flags);
    }
}

/**
 * Follow in its groups the state that the thread `p` has now, while programs
 * stall on memory (`following`): a wake, a switch, or the calling thread's
 * wait for a disk begun or ended. A thread that ran for some microseconds
 * between two stalls otherwise counted as work until the next sample, and a
 * group whose threads waited for a slow disk nearly all the time showed a
 * third of its time as not stalled. The first look, without the lock, saves
 * the rest where the thread counts already as it is. With interrupts off.
 */
static void psi_group_note(process_t *p)
{
    uint64_t now;

    if (!following || (p->psi_group_gen == group_gen && p->psi_group_bits == psi_group_bits(p)) ||
        proc_is_kthread(p)) {
        return;
    }
    spin_lock(&psi_lock);
    now = psi_clock();
    spin_unlock(&psi_lock);
    psi_group_move(p, now);
}

/** Count `p` in its groups for the sample under way, once. Under
 * `groups_lock`. */
static void psi_group_see(process_t *p)
{
    if (p->psi_group_gen != group_gen && p->state != PROC_ZOMBIE && p->state != PROC_UNUSED &&
        !proc_is_kthread(p)) {
        psi_group_count(p);
    }
}

/** `psi_group_see` for a thread of the run queues, whose lock is held. */
static void psi_group_see_active(process_t *p)
{
    spin_lock(&groups_lock);
    psi_group_see(p);
    spin_unlock(&groups_lock);
}

/** Add the time up to `now` to each group's states, count the threads again
 * when `count`, which sets right what the notes since the last sample missed,
 * or have no state hold otherwise, and fold the groups' averages when it is
 * time. Only a thread that is ready, runs or is marked counts for anything
 * (`psi_group_bits`), so the others are not looked at, however many sleep. The
 * run queues' lock comes before the groups', which is let go while the queues
 * are walked: a thread that changes meanwhile counts itself (`psi_group_note`),
 * and the walk leaves it. With interrupts off. */
static void psi_groups_sample(uint64_t now, int count)
{
    struct psi_group *g;
    process_t *p;

    spin_lock(&groups_lock);
    group_gen++;
    for (g = groups; g; g = g->next) {
        psi_group_time(g, now);
        g->nonidle = g->mem = g->io = g->queued = g->oncpu = g->work = 0;
        g->its_nonidle = g->its_mem = g->its_work = 0;
    }
    spin_unlock(&groups_lock);
    if (count) {
        rcu_read_lock();
        sched_each_active(psi_group_see_active);
        spin_lock(&groups_lock);
        spin_lock(&psi_lock);
        for (p = marked; p; p = p->psi_next) {
            psi_group_see(p);
        }
        spin_unlock(&psi_lock);
        spin_unlock(&groups_lock);
        rcu_read_unlock();
    }
    spin_lock(&groups_lock);
    for (g = groups; g; g = g->next) {
        psi_group_share(g, now);
        psi_group_average(g, now);
    }
    spin_unlock(&groups_lock);
}

/**
 * Count the time since the last change, read again how many threads are ready,
 * fold the averages when it is time, and sample the groups' threads: the
 * function of `sampler`, with interrupts off. It asks for the next sample while
 * a state of stall holds; when none does it runs once more, past the end of the
 * averages' period, so that the last stall is folded in the period it was in,
 * and the groups' counts follow the scheduler until then.
 */
static void psi_sample(void)
{
    uint64_t now;
    int held;

    spin_lock(&psi_lock);
    psi_update();
    now = counted_at;
    held = psi_held();
    if (held) {
        svc_timer_in(&sampler, PSI_GROUP_TICKS);
    } else {
        sampling = sampling == SAMPLER_ON ? SAMPLER_LAST : SAMPLER_OFF;
        if (sampling == SAMPLER_LAST) {
            svc_timer_in(&sampler, PSI_FREQ + 1u);
        }
    }
    if (following && nr_mem_run + nr_mem_io + nr_mem_sleep == 0 &&
        tick_count() - stalled_at >= PSI_FREQ) {
        following = 0;
    }
    spin_unlock(&psi_lock);
    psi_groups_sample(now, held || following);
}

void psi_units_judge(void (*judge)(uint32_t unit, uint32_t full, struct psi_hold *hold, void *arg),
                     void *arg)
{
    struct psi_group *g;
    uint64_t now;
    uint32_t flags = spin_lock_irqsave(&groups_lock);

    spin_lock(&psi_lock);
    psi_update();
    now = counted_at;
    spin_unlock(&psi_lock);
    for (g = groups; g; g = g->next) {
        if (g->unit != UNIT_NONE) {
            psi_group_time(g, now);
            psi_group_average(g, now);
            judge(g->unit, g->its.avg[STATE_FULL(PSI_MEM)][0] >> FSHIFT, &g->hold, arg);
        }
    }
    spin_unlock_irqrestore(&groups_lock, flags);
}

int psi_unit_holds(uint32_t unit, const struct process *p)
{
    const struct cgroup *c;
    uint32_t its = UNIT_ROOT;

    rcu_read_lock();
    c = cgroup_member(p);
    while (c->parent && c->parent->parent) {
        c = c->parent;
    }
    if (c->parent) {
        its = ((const struct psi_group *)c->psi)->unit;
    }
    rcu_read_unlock();
    return its == unit;
}

void *psi_group_new(int unit)
{
    struct psi_group *g = kzalloc(sizeof(*g));
    uint32_t flags;

    if (g) {
        flags = spin_lock_irqsave(&groups_lock);
        spin_lock(&psi_lock);
        g->at = counted_at;
        spin_unlock(&psi_lock);
        g->unit = unit ? ++last_unit : UNIT_NONE;
        g->next = groups;
        groups = g;
        spin_unlock_irqrestore(&groups_lock, flags);
    }
    return g;
}

void psi_group_free(void *state)
{
    struct psi_group **at;
    uint32_t flags = spin_lock_irqsave(&groups_lock);

    for (at = &groups; *at && *at != state; at = &(*at)->next) {
    }
    if (*at) {
        *at = ((struct psi_group *)state)->next;
    }
    spin_unlock_irqrestore(&groups_lock, flags);
    kfree(state);
}

/** Write `n` in decimal at `*at`, moving it on. */
static void psi_put_dec(char **at, uint64_t n)
{
    char digits[21];
    int i = 0;
    uint64_t rem;

    do {
        n = tick_div64(n, 10u, &rem);
        digits[i++] = (char)('0' + rem);
    } while (n != 0);
    while (i > 0) {
        *(*at)++ = digits[--i];
    }
}

/** Write `s` at `*at`, moving it on. */
static void psi_put_str(char **at, const char *s)
{
    while (*s) {
        *(*at)++ = *s++;
    }
}

uint32_t psi_text(void *group, int res, char *buf)
{
    static const char *const window[3] = {" avg10=", " avg60=", " avg300="};
    struct psi_group *g = group;
    const struct psi_avgs *a = g ? &g->avgs : &sys;
    uint32_t avgs[2][3], flags, frac;
    uint64_t sum[2], now;
    char *at = buf;
    int full, w;

    flags = spin_lock_irqsave(g ? &groups_lock : &psi_lock);
    if (g) {
        spin_lock(&psi_lock);
    }
    psi_update();
    now = counted_at;
    if (g) {
        spin_unlock(&psi_lock);
        psi_group_time(g, now);
        psi_group_average(g, now);
    }
    for (full = 0; full < 2; full++) {
        for (w = 0; w < 3; w++) {
            avgs[full][w] = a->avg[res * 2 + full][w];
        }
        sum[full] = a->total[res * 2 + full];
    }
    spin_unlock_irqrestore(g ? &groups_lock : &psi_lock, flags);
    for (full = 0; full < 2; full++) {
        psi_put_str(&at, full ? "full" : "some");
        for (w = 0; w < 3; w++) {
            /* Linux's "%lu.%02lu" of LOAD_INT and LOAD_FRAC. */
            frac = ((avgs[full][w] & (FIXED_1 - 1u)) * 100u) >> FSHIFT;
            psi_put_str(&at, window[w]);
            psi_put_dec(&at, avgs[full][w] >> FSHIFT);
            *at++ = '.';
            *at++ = (char)('0' + frac / 10u);
            *at++ = (char)('0' + frac % 10u);
        }
        psi_put_str(&at, " total=");
        psi_put_dec(&at, sum[full]);
        *at++ = '\n';
    }
    *at = 0;
    return (uint32_t)(at - buf);
}

int psi_show(struct procfs_text *t, int res)
{
    char buf[PSI_TEXT_MAX];

    (void)psi_text(NULL, res, buf);
    procfs_put_str(t, buf);
    return 0;
}
