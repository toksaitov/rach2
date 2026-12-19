/*
 * psi.c: the counts of stalled threads, the time in each state of stall
 * and its averages, as psi.h describes them.
 */

#include "psi.h"

#include "kheap.h"
#include "../fs/procfs.h"
#include "../lib/spinlock.h"
#include "../proc/cgroup/tree.h"
#include "../proc/percpu.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/smp.h"
#include "../proc/waketime.h"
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

/* A span of ticks longer than `timer_now_us` measures safely. */
#define CLOCK_SPAN (60u * TICK_HZ)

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
 * A cgroup's pressure, which `psi_tick` finds by sampling the states of its
 * threads and its descendants' every PSI_GROUP_TICKS, since the scheduler
 * keeps no count by group: `nonidle` had work, ready or stalled; `mem`
 * stalled on memory; `io` waited for a disk; `queued` were ready to run
 * and `oncpu` of them ran; `work` were ready and not stalled on memory.
 * The shares of each state, set from them, hold until the next sample. All
 * under the big lock, which the tick holds and every change of the groups
 * and of their members takes.
 */
struct psi_group {
    struct psi_group *next; /* on `groups` */
    uint32_t nonidle, mem, io, queued, oncpu, work;
    uint32_t share[PSI_STATES], share_of;
    struct psi_avgs avgs;
};

static struct spinlock psi_lock = SPINLOCK_INIT_NAMED("psi");

/* The threads stalled on memory that neither wait for a disk nor sleep,
 * and so run; those that wait for one, a refault's read; those that sleep,
 * a throttle's wait; and every thread waiting for a disk, the second among
 * them. The `lim_` counts are those of the first three that stall for
 * their group's limit (PSI_TF_LIMIT). Under `psi_lock`. */
static uint32_t nr_mem_run, nr_mem_io, nr_mem_sleep, nr_io;
static uint32_t lim_run, lim_io, lim_sleep;

/* The threads stalled on memory and asleep in a throttle or a disk's wait
 * that the last tick found ready or running, woken but not yet past their
 * mark, and those of them that stall for their group's limit
 * (`psi_woken_sample`). Under `psi_lock`. */
static uint32_t mem_woken, mem_woken_lim;

/* The processors that spun for the big lock over the last tick, rounded,
 * and the waits for it that every processor had made and the clock at that
 * tick (`psi_spin_sample`). `spinning` is under `psi_lock`; the others are
 * the tick's. */
static uint32_t spinning, spin_total, spin_clock;

/* The processors in each state, of `share_of` that have a thread to run
 * or one stalled, as the counts stood at the last change; and the
 * processors some and full of memory's stall with the stalls for a group's
 * limit left out, which `any` counts. */
static uint32_t share[PSI_STATES], share_of;
static uint32_t short_some, short_full;

/* The clock: microseconds since the first reading, and the readings of
 * `timer_now_us` and the tick that moved it last. */
static uint64_t clock_now;
static uint32_t clock_us;
static uint64_t clock_tick;
static int clock_started;

/* The whole machine's states and the clock when their totals were last
 * brought up to date; and, in the memory states of `any`, the time in which
 * the state held on some processor, whatever the others ran, for a stall
 * other than a group's limit, with its averages (`psi_mem_full_avg10`).
 * Under `psi_lock`. */
static struct psi_avgs sys, any;
static uint64_t counted_at;

/* Every group's record, the ticks since the last sample of them and the
 * clock at it. Under the big lock. */
static struct psi_group *groups;
static uint32_t group_ticks;
static uint64_t groups_at;

/** The smaller of `a` and `b`. */
static uint32_t lesser(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}

/** Move the clock to now and return it. The microsecond counter wraps
 * after 71 minutes, so a longer span is taken from the tick; a reading an
 * earlier caller passed moves nothing. Under `psi_lock`. */
static uint64_t psi_clock(void)
{
    uint32_t us = timer_now_us();
    uint64_t ticks = tick_count();

    if (!clock_started) {
        clock_started = 1;
    } else if (ticks - clock_tick > CLOCK_SPAN) {
        clock_now += (ticks - clock_tick) * (1000000u / TICK_HZ);
    } else if ((int32_t)(us - clock_us) > 0) {
        clock_now += us - clock_us;
    } else {
        return clock_now;
    }
    clock_us = us;
    clock_tick = ticks;
    return clock_now;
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
    psi_add(&sys, share, share_of, d);
    if (short_some != 0) {
        any.total[STATE_SOME(PSI_MEM)] += d;
    }
    if (short_full != 0) {
        any.total[STATE_FULL(PSI_MEM)] += d;
    }
}

/**
 * Set the shares from the counts now, `ready_less` taken off the threads
 * ready to run for a caller about to sleep. A processor counts when it has
 * a thread ready or stalled, up to the processors there are; of those,
 * some of memory holds where a thread stalled on memory is, full of memory
 * where no thread that does work is, and the like for the disks; some of
 * the processors where more threads are ready than processors. Linux has
 * no full of the processors for the whole machine. The threads stalled on
 * memory that are not asleep in a throttle or a disk's wait are taken to be
 * among the ready, as many as there are, and the rest to sleep on the big
 * lock or another wait inside the stall: those still have work, as Linux
 * counts a task's TSK_MEMSTALL whether or not it runs, and without them a
 * stall whose threads all waited for the big lock counted nothing. Those
 * asleep in a throttle or a disk's wait that the tick found woken
 * (`psi_woken_sample`) are taken to be among the ready too, ahead of the
 * rest, and not as work, and as many as processors spun for the big lock
 * (`psi_spin_sample`) are left out of the ready. The same is done again
 * with the stalls for a group's limit left out, those that run counted as
 * work and those that sleep as idle, for `any`. Under `psi_lock`.
 */
static void psi_share(uint32_t ready_less)
{
    uint32_t cpus = (uint32_t)smp_cpu_count(), ready = sched_nr_running(), mem, work, asleep, n;
    uint32_t run = nr_mem_run - lim_run, sleep = nr_mem_sleep - lim_sleep;
    uint32_t waits = nr_mem_io - lim_io + sleep, woken, others;

    ready_less += spinning;
    ready = ready > ready_less ? ready - ready_less : 0;
    woken = lesser(lesser(mem_woken - mem_woken_lim, waits), ready);
    others = ready - woken;
    mem = run + waits;
    work = others > run ? others - run : 0;
    asleep = run > others ? run - others : 0;
    n = lesser(ready + asleep + nr_io + sleep - woken, cpus);
    short_some = lesser(mem, n);
    short_full = lesser(mem, n - lesser(work, n));
    waits = nr_mem_io + nr_mem_sleep;
    woken = lesser(lesser(mem_woken, waits), ready);
    others = ready - woken;
    mem = nr_mem_run + waits;
    work = others > nr_mem_run ? others - nr_mem_run : 0;
    asleep = nr_mem_run > others ? nr_mem_run - others : 0;
    n = lesser(ready + asleep + nr_io + nr_mem_sleep - woken, cpus);
    share_of = n;
    share[STATE_SOME(PSI_MEM)] = lesser(mem, n);
    share[STATE_FULL(PSI_MEM)] = lesser(mem, n - lesser(work, n));
    share[STATE_SOME(PSI_IO)] = lesser(nr_io, n);
    share[STATE_FULL(PSI_IO)] = lesser(nr_io, n - lesser(ready, n));
    share[STATE_SOME(PSI_CPU)] = lesser(ready > cpus ? ready - cpus : 0, n);
    share[STATE_FULL(PSI_CPU)] = 0;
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
    psi_share(0);
    psi_average_due(&sys, counted_at);
    psi_average_due(&any, counted_at);
}

/** Whether the caller is a thread that may mark itself. */
static int psi_may_mark(void)
{
    return current_proc && !in_interrupt();
}

void psi_memstall_enter(unsigned long *pflags)
{
    uint32_t flags, lim;

    *pflags = 1;
    if (!psi_may_mark() || (current_proc->psi_flags & PSI_TF_MEM)) {
        return;
    }
    *pflags = 0;
    flags = spin_lock_irqsave(&psi_lock);
    psi_count();
    current_proc->psi_flags |= PSI_TF_MEM;
    lim = (current_proc->psi_flags & PSI_TF_LIMIT) != 0;
    if (current_proc->psi_flags & PSI_TF_IO) {
        nr_mem_io++;
        lim_io += lim;
    } else {
        nr_mem_run++;
        lim_run += lim;
    }
    psi_share(0);
    spin_unlock_irqrestore(&psi_lock, flags);
}

void psi_memstall_leave(unsigned long *pflags)
{
    uint32_t flags, lim;

    if (*pflags || !psi_may_mark() || !(current_proc->psi_flags & PSI_TF_MEM)) {
        return;
    }
    flags = spin_lock_irqsave(&psi_lock);
    psi_count();
    current_proc->psi_flags &= ~PSI_TF_MEM;
    lim = (current_proc->psi_flags & PSI_TF_LIMIT) != 0;
    if (current_proc->psi_flags & PSI_TF_IO) {
        nr_mem_io--;
        lim_io -= lim;
    } else {
        nr_mem_run--;
        lim_run -= lim;
    }
    psi_share(0);
    spin_unlock_irqrestore(&psi_lock, flags);
}

void psi_memstall_limit_enter(unsigned long *pflags)
{
    if (psi_may_mark() && !(current_proc->psi_flags & PSI_TF_MEM)) {
        current_proc->psi_flags |= PSI_TF_LIMIT; /* read under the lock */
    }
    psi_memstall_enter(pflags);
}

void psi_memstall_limit_leave(unsigned long *pflags)
{
    int ours = !*pflags;

    psi_memstall_leave(pflags);
    if (ours && psi_may_mark()) {
        current_proc->psi_flags &= ~PSI_TF_LIMIT;
    }
}

int psi_io_enter(void)
{
    uint32_t flags, lim;

    if (!psi_may_mark() || (current_proc->psi_flags & PSI_TF_IO)) {
        return 1;
    }
    flags = spin_lock_irqsave(&psi_lock);
    psi_count();
    current_proc->psi_flags |= PSI_TF_IO;
    nr_io++;
    if (current_proc->psi_flags & PSI_TF_MEM) {
        lim = (current_proc->psi_flags & PSI_TF_LIMIT) != 0;
        nr_mem_run--;
        nr_mem_io++;
        lim_run -= lim;
        lim_io += lim;
    }
    psi_share(1);
    spin_unlock_irqrestore(&psi_lock, flags);
    return 0;
}

void psi_io_leave(int token)
{
    uint32_t flags, lim;

    if (token || !psi_may_mark() || !(current_proc->psi_flags & PSI_TF_IO)) {
        return;
    }
    flags = spin_lock_irqsave(&psi_lock);
    psi_count();
    current_proc->psi_flags &= ~PSI_TF_IO;
    nr_io--;
    if (current_proc->psi_flags & PSI_TF_MEM) {
        lim = (current_proc->psi_flags & PSI_TF_LIMIT) != 0;
        nr_mem_io--;
        nr_mem_run++;
        lim_io -= lim;
        lim_run += lim;
    }
    psi_share(0);
    spin_unlock_irqrestore(&psi_lock, flags);
}

int psi_memsleep_enter(void)
{
    uint32_t flags, lim;

    if (!psi_may_mark() || (current_proc->psi_flags & (PSI_TF_SLEEP | PSI_TF_IO)) ||
        !(current_proc->psi_flags & PSI_TF_MEM)) {
        return 1;
    }
    flags = spin_lock_irqsave(&psi_lock);
    psi_count();
    current_proc->psi_flags |= PSI_TF_SLEEP;
    lim = (current_proc->psi_flags & PSI_TF_LIMIT) != 0;
    nr_mem_run--;
    nr_mem_sleep++;
    lim_run -= lim;
    lim_sleep += lim;
    psi_share(1);
    spin_unlock_irqrestore(&psi_lock, flags);
    return 0;
}

void psi_memsleep_leave(int token)
{
    uint32_t flags, lim;

    if (token || !psi_may_mark() || !(current_proc->psi_flags & PSI_TF_SLEEP)) {
        return;
    }
    flags = spin_lock_irqsave(&psi_lock);
    psi_count();
    current_proc->psi_flags &= ~PSI_TF_SLEEP;
    lim = (current_proc->psi_flags & PSI_TF_LIMIT) != 0;
    nr_mem_sleep--;
    nr_mem_run++;
    lim_sleep -= lim;
    lim_run += lim;
    psi_share(0);
    spin_unlock_irqrestore(&psi_lock, flags);
}

/** Add thread `p`'s state to the counts of its group and of each group
 * above it that has a record. */
static void psi_group_count(const process_t *p)
{
    uint32_t mem = (p->psi_flags & PSI_TF_MEM) != 0, io = (p->psi_flags & PSI_TF_IO) != 0;
    uint32_t oncpu = p->state == PROC_RUNNING, queued = oncpu || p->state == PROC_READY;
    struct cgroup *c;
    struct psi_group *g;

    if (!queued && !mem && !io) {
        return;
    }
    for (c = cgroup_member(p); c; c = c->parent) {
        g = (struct psi_group *)c->psi;
        if (g) {
            g->nonidle++;
            g->mem += mem;
            g->io += io;
            g->queued += queued;
            g->oncpu += oncpu;
            g->work += queued && !mem;
        }
    }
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

/** Every PSI_GROUP_TICKS, add the time since the last sample to each
 * group's states as that sample found them, sample every thread again,
 * and fold the groups' averages when it is time. The big lock is held. */
static void psi_groups_sample(uint64_t now)
{
    uint32_t cpus = (uint32_t)smp_cpu_count();
    struct psi_group *g;
    const process_t *p;

    if (!groups || ++group_ticks < PSI_GROUP_TICKS) {
        return;
    }
    group_ticks = 0;
    for (g = groups; g; g = g->next) {
        psi_add(&g->avgs, g->share, g->share_of, now - groups_at);
        g->nonidle = g->mem = g->io = g->queued = g->oncpu = g->work = 0;
    }
    groups_at = now;
    for (p = proc_list; p; p = p->next) {
        if (p->state != PROC_ZOMBIE && p->state != PROC_UNUSED && !proc_is_kthread(p)) {
            psi_group_count(p);
        }
    }
    for (g = groups; g; g = g->next) {
        psi_group_share(g, cpus);
        psi_average_due(&g->avgs, now);
    }
}

/**
 * Count in `*all` the threads stalled on memory and asleep in a throttle or
 * a disk's wait that are ready or running, woken but not yet past their
 * mark, and in `*lim` those of them that stall for their group's limit.
 * Linux counts such a thread as stalled and runnable (TSK_MEMSTALL_RUNNING)
 * from its wake; here it marks the wait's end only once it runs, and a
 * throttle's wake makes many ready at once. The big lock is held.
 */
static void psi_woken_sample(uint32_t *all, uint32_t *lim)
{
    const process_t *p;

    *all = 0;
    *lim = 0;
    if (nr_mem_io == 0 && nr_mem_sleep == 0) {
        return; /* read without the lock: a sample */
    }
    for (p = proc_list; p; p = p->next) {
        if ((p->psi_flags & PSI_TF_MEM) && (p->psi_flags & (PSI_TF_SLEEP | PSI_TF_IO)) &&
            (p->state == PROC_READY || p->state == PROC_RUNNING)) {
            ++*all;
            *lim += (p->psi_flags & PSI_TF_LIMIT) != 0;
        }
    }
}

/**
 * The processors that spun for the big lock since the last call, on
 * average, rounded: every processor's waits for it (`waketime_lock_waits`)
 * over the time between. A thread that waits for the lock is blocked, as
 * Linux, having no big lock, would have it asleep on a lock of its own,
 * and a stall whose holder reclaims under the big lock otherwise counted
 * the threads queued behind it as work. Every slot is read, since a
 * processor that did not start leaves a gap, and its slot reads 0. From
 * the tick, which holds the lock, so that no wait ends while it reads them.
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

void psi_tick(void)
{
    uint32_t woken, woken_lim, spun, flags;
    uint64_t now;

    psi_woken_sample(&woken, &woken_lim);
    spun = psi_spin_sample((uint32_t)smp_cpu_count());
    flags = spin_lock_irqsave(&psi_lock);
    mem_woken = woken;
    mem_woken_lim = woken_lim;
    spinning = spun;
    psi_update();
    now = counted_at;
    spin_unlock_irqrestore(&psi_lock, flags);
    psi_groups_sample(now);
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

    if (g) {
        if (!groups) {
            groups_at = counted_at;
        }
        g->next = groups;
        groups = g;
    }
    return g;
}

void psi_group_free(void *state)
{
    struct psi_group **at;

    for (at = &groups; *at; at = &(*at)->next) {
        if (*at == state) {
            *at = ((struct psi_group *)state)->next;
            kfree(state);
            return;
        }
    }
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

uint32_t psi_text(const void *group, int res, char *buf)
{
    static const char *const window[3] = {" avg10=", " avg60=", " avg300="};
    const struct psi_avgs *a = group ? &((const struct psi_group *)group)->avgs : &sys;
    uint32_t avgs[2][3], flags = 0, frac;
    uint64_t sum[2];
    char *at = buf;
    int full, w;

    if (!group) {
        flags = spin_lock_irqsave(&psi_lock);
        psi_update();
    }
    for (full = 0; full < 2; full++) {
        for (w = 0; w < 3; w++) {
            avgs[full][w] = a->avg[res * 2 + full][w];
        }
        sum[full] = a->total[res * 2 + full];
    }
    if (!group) {
        spin_unlock_irqrestore(&psi_lock, flags);
    }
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
