/*
 * psi.c: the counts of stalled threads, the time in each state of stall
 * and its averages, as psi.h describes them.
 */

#include "psi.h"

#include "kheap.h"
#include "../bkltimer.h"
#include "../fs/procfs.h"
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

/*
 * A cgroup's pressure, which `psi_sample` finds by sampling the states of its
 * threads and its descendants' every PSI_GROUP_TICKS, since the scheduler
 * keeps no count by group, and which a thread's stall on memory changes at
 * its start and end (`psi_group_stall`): `nonidle` had work, ready or
 * stalled; `mem` stalled on memory; `io` waited for a disk; `queued` were
 * ready to run and `oncpu` of them ran; `work` were ready and not stalled
 * on memory. The shares of each state, set from them, hold until the next
 * change. All under `groups_lock`, which Linux has in two, a group's
 * `avgs_lock` and the sequence count of its per-processor times. A group's
 * record is reached through a thread's group in a read section of RCU, a grace
 * period after which it is freed (cgroup/tree.h).
 */
struct psi_group {
    struct psi_group *next; /* on `groups` */
    uint32_t nonidle, mem, io, queued, oncpu, work;
    uint32_t share[PSI_STATES], share_of;
    uint64_t at; /* the clock when the shares were last added in */
    struct psi_avgs avgs;
};

/* What a thread counts for in its groups (`psi_group_bits`). */
#define GB_NONIDLE 1u
#define GB_MEM     2u
#define GB_IO      4u
#define GB_QUEUED  8u
#define GB_ONCPU   16u
#define GB_WORK    32u

static struct spinlock psi_lock = SPINLOCK_INIT_NAMED("psi");

/* The groups' lock, taken before the run queues' and before `psi_lock`. */
static struct spinlock groups_lock = SPINLOCK_INIT_NAMED("psi_groups");

/* The threads stalled on memory that neither wait for a disk nor sleep,
 * and so run; those that wait for one, a refault's read; those that sleep,
 * a throttle's wait; and every thread waiting for a disk, the second among
 * them. The `lim_` counts are those of the first three that stall for
 * their group's limit (PSI_TF_LIMIT). Under `psi_lock`. */
static uint32_t nr_mem_run, nr_mem_io, nr_mem_sleep, nr_io;
static uint32_t lim_run, lim_io, lim_sleep;

/* The threads of `nr_mem_io` and `nr_mem_sleep` that are ready or running
 * (PSI_TF_WOKEN), and those of them that stall for their group's limit.
 * Under `psi_lock`. */
static uint32_t mem_woken, mem_woken_lim;

/* The processors that spun for the big lock over the last sample's time,
 * rounded, and the waits for it that every processor had made and the clock
 * at that sample (`psi_spin_sample`). `spinning` is under `psi_lock`; the
 * others are the sample's, under `groups_lock`. */
static uint32_t spinning, spin_total, spin_clock;

/* The processors in each state, of `of` that have a thread to run or one
 * stalled, and the processors some and full of memory's stall with the
 * stalls for a group's limit left out, which `any` counts. */
struct psi_shares {
    uint32_t share[PSI_STATES], of;
    uint32_t short_some, short_full;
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
 * brought up to date; and, in the memory states of `any`, the time in which
 * the state held on some processor, whatever the others ran, for a stall
 * other than a group's limit, with its averages (`psi_mem_full_avg10`).
 * Under `psi_lock`. */
static struct psi_avgs sys, any;
static uint64_t counted_at;

/* Every group's record and the number of the last sample of them. Under
 * `groups_lock`. */
static struct psi_group *groups;
static uint32_t group_gen;

/* The threads marked PSI_TF_MEM or PSI_TF_IO, by their `psi_next`. Under
 * `psi_lock`. */
static process_t *marked;

/* The timer of the samples, and how it stands: off, while no state of stall
 * has held for a period of the averages; for the last time, at the end of
 * that period, whose stalls it folds; or every PSI_GROUP_TICKS, while some
 * state holds. Linux's psi_avgs_work stops as well once a period had no work
 * (kernel/sched/psi.c). Under `psi_lock`. */
static void psi_sample(void);
static struct bkl_timer sampler = OWN_TIMER_INIT(psi_sample, BKL_TICK_LOAD);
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
    if (shares.short_some != 0) {
        any.total[STATE_SOME(PSI_MEM)] += d;
    }
    if (shares.short_full != 0) {
        any.total[STATE_FULL(PSI_MEM)] += d;
    }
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
 * among the ready, as many as there are, and the rest to sleep on the big
 * lock or another wait inside the stall: those still have work, as Linux
 * counts a task's TSK_MEMSTALL whether or not it runs, and without them a
 * stall whose threads all waited for the big lock counted nothing. Those
 * asleep in a throttle or a disk's wait that are ready or running
 * (PSI_TF_WOKEN) are among the ready, and count as stalled and not as
 * work, and as many as processors spun for the big lock (`psi_spin_sample`)
 * are left out of the ready. The same is done again with the stalls for a
 * group's limit left out, those that run counted as work and those that
 * sleep as idle, for `any`. Under `psi_lock`.
 */
static void psi_share(struct psi_shares *s)
{
    uint32_t cpus = (uint32_t)smp_cpu_count(), ready = sched_nr_runnable(), mem, work, asleep, n;
    uint32_t run = nr_mem_run - lim_run, sleep = nr_mem_sleep - lim_sleep;
    uint32_t waits = nr_mem_io - lim_io + sleep, woken, others;

    ready_seen = ready;
    ready = ready > spinning ? ready - spinning : 0;
    woken = lesser(lesser(mem_woken - mem_woken_lim, waits), ready);
    others = ready - woken;
    mem = run + waits;
    work = others > run ? others - run : 0;
    asleep = run > others ? run - others : 0;
    n = lesser(ready + asleep + nr_io + sleep - woken, cpus);
    s->short_some = lesser(mem, n);
    s->short_full = lesser(mem, n - lesser(work, n));
    waits = nr_mem_io + nr_mem_sleep;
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

    if (a->short_some != b->short_some || a->short_full != b->short_full) {
        return 0;
    }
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
        bkl_timer_in(&sampler, PSI_GROUP_TICKS);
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
    psi_average_due(&any, counted_at);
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
    uint32_t lim = (f & PSI_TF_LIMIT) ? d : 0;

    if (f & PSI_TF_IO) {
        nr_io += d;
    }
    if (!(f & PSI_TF_MEM)) {
        return;
    }
    if (f & PSI_TF_IO) {
        nr_mem_io += d;
        lim_io += lim;
    } else if (f & PSI_TF_SLEEP) {
        nr_mem_sleep += d;
        lim_sleep += lim;
    } else {
        nr_mem_run += d;
        lim_run += lim;
    }
    if (f & PSI_TF_WOKEN) {
        mem_woken += d;
        mem_woken_lim += lim;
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
    spin_unlock_irqrestore(&psi_lock, flags);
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
    spin_unlock_irqrestore(&psi_lock, flags);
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
    return bits;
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
}

/** Add thread `p`'s state to the counts of its group and of each group
 * above it that has a record, and keep what was counted in `p`. Under
 * `groups_lock`, in a read section of RCU. */
static void psi_group_count(process_t *p)
{
    struct cgroup *c = cgroup_member(p);

    p->psi_group_bits = psi_group_bits(p);
    p->psi_group_gen = group_gen;
    p->psi_group_in = c;
    if (p->psi_group_bits == 0) {
        return;
    }
    for (; c; c = c->parent) {
        if (c->psi) {
            psi_group_add((struct psi_group *)c->psi, p->psi_group_bits, 0);
        }
    }
}

static void psi_group_share(struct psi_group *g, uint32_t cpus);

/**
 * Count the calling thread's stall on memory, begun or ended at `now`, in
 * its groups at once: add to each the time since its last change at the
 * shares it had, take off what the thread counted for and put on what it
 * counts for now. The other threads stay as the last sample found them. A
 * stall shorter than the samples' period otherwise fell between two of
 * them and counted nothing in the group: memory.high's reclaim showed no
 * stall in its group's memory.pressure. What the thread counted for is taken
 * off only when this period's sample, or a change since, counted it in the
 * same group. The look at `groups` without the lock only saves a machine
 * without groups the rest.
 */
static void psi_group_stall(uint64_t now)
{
    process_t *p = current_proc;
    struct cgroup *c, *in;
    struct psi_group *g;
    uint32_t cpus, bits, was, flags;

    if (!groups || proc_is_kthread(p)) {
        return;
    }
    flags = spin_lock_irqsave(&groups_lock);
    rcu_read_lock();
    in = cgroup_member(p);
    bits = psi_group_bits(p);
    was = p->psi_group_gen == group_gen && p->psi_group_in == in ? p->psi_group_bits : 0u;
    cpus = (uint32_t)smp_cpu_count();
    p->psi_group_bits = bits;
    p->psi_group_gen = group_gen;
    p->psi_group_in = in;
    for (c = in; c; c = c->parent) {
        g = (struct psi_group *)c->psi;
        if (!g) {
            continue;
        }
        if (now > g->at) {
            psi_add(&g->avgs, g->share, g->share_of, now - g->at);
            g->at = now;
        }
        psi_group_add(g, was, 1);
        psi_group_add(g, bits, 0);
        psi_group_share(g, cpus);
    }
    rcu_read_unlock();
    spin_unlock_irqrestore(&groups_lock, flags);
}

/** Set a group's shares from its counts, as `psi_share` sets the
 * machine's, with "full" of the processors held where threads were ready
 * and none of them ran, as Linux has it for a group. */
static void psi_group_share(struct psi_group *g, uint32_t cpus)
{
    uint32_t n = lesser(g->nonidle, cpus), waiting = g->queued - g->oncpu;

    g->share_of = n;
    g->share[STATE_SOME(PSI_MEM)] = lesser(g->mem, n);
    g->share[STATE_FULL(PSI_MEM)] = lesser(g->mem, n - lesser(g->work, n));
    g->share[STATE_SOME(PSI_IO)] = lesser(g->io, n);
    g->share[STATE_FULL(PSI_IO)] = lesser(g->io, n - lesser(g->queued, n));
    g->share[STATE_SOME(PSI_CPU)] = lesser(waiting, n);
    g->share[STATE_FULL(PSI_CPU)] = g->oncpu == 0 ? lesser(waiting, n) : 0;
}

/** Count `p` in its groups for the sample under way, once. */
static void psi_group_see(process_t *p)
{
    if (p->psi_group_gen != group_gen && p->state != PROC_ZOMBIE && p->state != PROC_UNUSED &&
        !proc_is_kthread(p)) {
        psi_group_count(p);
    }
}

/** Add the time since the last sample to each group's states as that sample
 * found them, sample the threads again when some state holds, `held`, and
 * have no state hold otherwise, and fold the groups' averages when it is
 * time. Only a thread that is ready, runs or is marked counts for anything
 * (`psi_group_bits`), so the others are not looked at, however many sleep.
 * Under `groups_lock`. */
static void psi_groups_sample(uint64_t now, int held)
{
    uint32_t cpus = (uint32_t)smp_cpu_count();
    struct psi_group *g;
    process_t *p;

    if (!groups) {
        return;
    }
    group_gen++;
    for (g = groups; g; g = g->next) {
        if (now > g->at) {
            psi_add(&g->avgs, g->share, g->share_of, now - g->at);
            g->at = now;
        }
        g->nonidle = g->mem = g->io = g->queued = g->oncpu = g->work = 0;
    }
    if (held) {
        rcu_read_lock();
        sched_each_active(psi_group_see);
        spin_lock(&psi_lock);
        for (p = marked; p; p = p->psi_next) {
            psi_group_see(p);
        }
        spin_unlock(&psi_lock);
        rcu_read_unlock();
    }
    for (g = groups; g; g = g->next) {
        psi_group_share(g, cpus);
        psi_average_due(&g->avgs, now);
    }
}

/**
 * The processors that spun for the big lock since the last call, on
 * average, rounded: every processor's waits for it (`waketime_lock_waits`)
 * over the time between. A thread that waits for the lock is blocked, as
 * Linux, having no big lock, would have it asleep on a lock of its own,
 * and a stall whose holder reclaims under the big lock otherwise counted
 * the threads queued behind it as work. Every slot is read, since a
 * processor that did not start leaves a gap, and its slot reads 0. A wait that
 * ends between two reads of its slot may be missed or counted twice, which the
 * next sample puts right. Under `groups_lock`.
 */
static uint32_t psi_spin_sample(uint32_t cpus)
{
    uint32_t now = waketime_clock(), total = 0, dt, spun, i;

    for (i = 0; i < NR_CPUS; i++) {
        total += waketime_lock_waits((int)i, now);
    }
    dt = now - spin_clock;
    spun = total - spin_total;
    spin_clock = now;
    spin_total = total;
    if (dt == 0 || dt > 1000000u || spun > dt * cpus) {
        return 0; /* the first call, a gap, or a wait a slow reading split */
    }
    return (spun + dt / 2u) / dt;
}

/**
 * Count the time since the last change, read again how many threads are
 * ready and how many processors spun for the big lock, fold the averages
 * when it is time, and sample the groups' threads: the function of `sampler`,
 * with interrupts off. It asks for the next sample while a state of stall
 * holds; when none does it runs once more, past the end of the averages'
 * period, so that the last stall is folded in the period it was in.
 */
static void psi_sample(void)
{
    uint32_t spun;
    uint64_t now;
    int held;

    spin_lock(&groups_lock);
    spun = psi_spin_sample((uint32_t)smp_cpu_count());
    spin_lock(&psi_lock);
    spinning = spun;
    psi_update();
    now = counted_at;
    held = psi_held();
    if (held) {
        bkl_timer_in(&sampler, PSI_GROUP_TICKS);
    } else {
        spinning = 0;
        sampling = sampling == SAMPLER_ON ? SAMPLER_LAST : SAMPLER_OFF;
        if (sampling == SAMPLER_LAST) {
            bkl_timer_in(&sampler, PSI_FREQ + 1u);
        }
    }
    spin_unlock(&psi_lock);
    psi_groups_sample(now, held);
    spin_unlock(&groups_lock);
}

uint32_t psi_mem_full_avg10(void)
{
    uint32_t flags = spin_lock_irqsave(&psi_lock);
    uint32_t avg;

    psi_update();
    avg = any.avg[STATE_FULL(PSI_MEM)][0] >> FSHIFT;
    spin_unlock_irqrestore(&psi_lock, flags);
    return avg;
}

void *psi_group_new(void)
{
    struct psi_group *g = kzalloc(sizeof(*g));
    uint32_t flags;

    if (g) {
        flags = spin_lock_irqsave(&groups_lock);
        spin_lock(&psi_lock);
        g->at = counted_at;
        spin_unlock(&psi_lock);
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
        if (now > g->at) {
            psi_add(&g->avgs, g->share, g->share_of, now - g->at);
            g->at = now;
        }
        psi_average_due(&g->avgs, now);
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
