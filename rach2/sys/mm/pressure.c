/*
 * pressure.c: the targets, the reserve and reclaim, as pressure.h says.
 */

#include "../lib/kirq.h"
#include "pressure.h"

#include "../fs/bcache.h"
#include "../fs/procfs.h"
#include "../fs/synthfs.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../proc/ns.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/smp.h"
#include "../proc/tgroup.h"
#include "../timer.h"
#include "filecache.h"
#include "mm.h"
#include "pagecache.h"
#include "paging.h"

/* The interrupt depth while no process is current, as at boot. While one is,
 * the depth is kept in its record instead: a handler that switches to another
 * process is left only when the process it interrupted runs again, so the
 * count belongs to that process. */
static volatile uint32_t irq_depth;

/* The registered shrinkers, the last registered first. */
static struct mem_shrinker *shrinkers;

/* Direct reclaim and victim selection update these under the big lock. */
static uint64_t reclaimed_frames, oom_kills;

void mem_pressure_counts(struct mem_pressure_counts *counts)
{
    counts->charged = frame_total_count() - frame_free_count();
    counts->reclaimed = reclaimed_frames;
    counts->oom_kills = oom_kills;
}

void mem_shrinker_register(struct mem_shrinker *s)
{
    s->next = shrinkers;
    shrinkers = s;
}

void mem_shrinker_unregister(struct mem_shrinker *s)
{
    struct mem_shrinker **link;

    for (link = &shrinkers; *link; link = &(*link)->next) {
        if (*link == s) {
            *link = s->next;
            s->next = NULL;
            return;
        }
    }
}

/** Ask each shrinker for frames until `want` came back or each was asked;
 * returns how many came back. The next is read before the call, so a
 * shrinker may unregister itself. */
static uint32_t shrinkers_shrink(uint32_t want, int may_sleep)
{
    struct mem_shrinker *s, *next;
    uint32_t got = 0;

    for (s = shrinkers; s && got < want; s = next) {
        next = s->next;
        got += s->shrink(s, want - got, may_sleep);
    }
    return got;
}

void irq_enter(void)
{
    if (current_proc) {
        current_proc->irq_depth++;
    } else {
        irq_depth++;
    }
}

void irq_leave(void)
{
    if (current_proc) {
        current_proc->irq_depth--;
    } else {
        irq_depth--;
    }
}

int in_interrupt(void)
{
    return current_proc ? current_proc->irq_depth > 0 : irq_depth > 0;
}

size_t mem_cache_target(void)
{
    return frame_total_count() / 4u;
}

size_t mem_reserve_frames(void)
{
    return frame_total_count() / 32u;
}

/**
 * The free-frame count below which `mem_balance` starts reclaim: a sixteenth
 * of managed memory. Reclaim stops at `high_mark`, an eighth, so it runs in
 * bursts and not on every allocation.
 */
static size_t low_mark(void)
{
    return frame_total_count() / 16u;
}

/**
 * The free-frame count at which `mem_reclaim` stops: an eighth of managed
 * memory.
 */
static size_t high_mark(void)
{
    return frame_total_count() / 8u;
}

/** A process that is reclaiming may take from the reserve: the writeback a
 * reclaim starts needs requests, and the reserve is kept for them. */
int mem_may_take(int user_page)
{
    (void)user_page;
    if (in_interrupt() || !current_proc || proc_privileged(current_proc) ||
        current_proc->reclaiming || (current_proc->mm && current_proc->mm->oom_victim)) {
        return 1;
    }
    return frame_free_count() > mem_reserve_frames();
}

/**
 * Whether reclaim may write dirty pages back from here: inside a system call
 * with interrupts on, where a writeback may sleep.
 *
 * A page fault enters with interrupts off and outside any call, and
 * `block_request` panics when a device that sleeps its caller is reached
 * there.
 */
static int may_write_back(void)
{
    return kirq_enabled() && proc_in_syscall();
}

/** The calling process is marked as reclaiming meanwhile, so that the
 * requests a writeback needs come from the reserve even when the caller
 * itself may not take from it: the writeback is what the reserve is kept
 * for. The caches and the shrinkers are walked under the big lock, taken
 * when the caller runs without it, until each has a lock of its own. */
uint32_t mem_reclaim(void)
{
    size_t before = frame_free_count();
    uint32_t got = 0, written = 0;
    int can_write = may_write_back();
    int taken = !bkl_held();

    if (taken) {
        bkl_enter();
    }

    if (current_proc) {
        current_proc->reclaiming++;
    }
    while (frame_free_count() < high_mark()) {
        size_t short_by = high_mark() - frame_free_count();
        uint32_t want = (uint32_t)short_by == short_by ? (uint32_t)short_by : 0xFFFFFFFFu;
        uint32_t freed = bcache_shrink(want, can_write, &written);

        if (freed < want) {
            freed += filecache_shrink(want - freed);
        }
        if (freed < want) {
            freed += pc_shrink(want - freed, can_write, &written);
        }
        if (freed < want) {
            freed += shrinkers_shrink(want - freed, can_write);
        }
        if (freed == 0) {
            break;
        }
        got += freed;
    }
    if (current_proc) {
        current_proc->reclaiming--;
    }
    reclaimed_frames += got;
    if (taken) {
        bkl_exit();
    }
    if (got) {
        klog(KLOG_INFO, "memory",
             "reclaim: %d frames from the caches, %d written back, %ld free before", (int)got,
             (int)written, (long)before);
    }
    return got;
}

/** The caller holds the big lock and is marked as reclaiming, as in
 * `mem_reclaim`. */
uint32_t mem_reclaim_cache(uint32_t want)
{
    uint32_t got;

    if (current_proc) {
        current_proc->reclaiming++;
    }
    got = filecache_shrink(want);
    if (current_proc) {
        current_proc->reclaiming--;
    }
    reclaimed_frames += got;
    return got;
}

int mem_short(void)
{
    return !in_interrupt() && frame_free_count() < low_mark();
}

void mem_balance(void)
{
    if (!mem_short()) {
        return;
    }
    mem_reclaim();
}

/** Whether `p` is process 1 or a kernel thread. */
static int oom_system_task(const process_t *p)
{
    return p->tgid == 1 || proc_is_kthread(p);
}

/** Whether `p` or a process sharing its space must be spared. */
static int oom_protected(const process_t *p)
{
    return oom_system_task(p) || p->tg->oom_score_adj == OOM_SCORE_ADJ_MIN;
}

/** The thread with an address space for `p`'s process, or NULL. The
 * leader can have exited while other threads still use the space. */
static const process_t *oom_thread(const process_t *p)
{
    const process_t *t;

    if (p->mm) {
        return p;
    }
    for (t = p->tg->threads; t; t = t->group_link.next) {
        if (t->mm) {
            return t;
        }
    }
    return NULL;
}

/** The thread to score for `p`, or NULL when the process is ineligible. */
static const process_t *oom_candidate(const process_t *p)
{
    const process_t *t;

    if (oom_protected(p)) {
        return NULL;
    }
    t = oom_thread(p);
    return t && t->mm->dir && !t->mm->reaped && !t->vfork_waiting ? t : NULL;
}

/** Set the adjustment of `tg` and, for a privileged writer, its floor. */
static void oom_set_adjustment(struct tgroup *tg, int value, int privileged)
{
    tg->oom_score_adj = value;
    if (privileged) {
        tg->oom_score_adj_min = value;
    }
}

int mem_oom_adjust(struct process *p, int value)
{
    int privileged = ns_capable(current_proc, NULL, CAP_SYS_RESOURCE);
    const process_t *t, *q;

    if (value < OOM_SCORE_ADJ_MIN || value > OOM_SCORE_ADJ_MAX) {
        return -EINVAL;
    }
    if (value < p->tg->oom_score_adj_min && !privileged) {
        return -EACCES;
    }
    oom_set_adjustment(p->tg, value, privileged);
    t = oom_thread(p);
    if (!t || p->vfork_waiting || t->mm->users == 1) {
        return 0;
    }
    for (q = proc_list; q; q = q->next) {
        if (q->mm == t->mm && q->tg != p->tg && !oom_system_task(q) && !q->vfork_waiting) {
            oom_set_adjustment(q->tg, value, privileged);
        }
    }
    return 0;
}

/** Linux 6.12's badness in pages. There are no swap entries. */
static int64_t oom_badness(const process_t *p, size_t total)
{
    struct mm *mm = p->mm;
    unsigned long pages = mm_resident(mm) + mmu_user_table_pages(mm->dir);

    return (int64_t)pages + (int64_t)p->tg->oom_score_adj * (int64_t)(total / 1000u);
}

unsigned long mem_oom_score(const struct process *p)
{
    const process_t *t = oom_candidate(p);
    size_t total = frame_total_count();
    int64_t points, scaled;

    if (!t || total == 0) {
        return 0;
    }
    points = oom_badness(t, total) * 1000;
    scaled = (int64_t)tick_div64(points < 0 ? (uint64_t)-points : (uint64_t)points, total, NULL);
    return (unsigned long)((1000 + (points < 0 ? -scaled : scaled)) * 2 / 3);
}

/** Append /proc/PID/oom_score of the process or thread `pid`, the kernel's
 * id, to `t`, with the big lock held: 0, or -ENOENT once it is gone. */
static int oom_score_show(struct procfs_text *t, int pid)
{
    const process_t *p = get_process((uint32_t)pid);

    if (!p || p->state == PROC_UNUSED) {
        return -ENOENT;
    }
    procfs_put_u64(t, mem_oom_score(p));
    procfs_put_char(t, '\n');
    return 0;
}

/* /proc/PID/oom_score, in each process's directory and each thread's, as
 * Linux's `proc_oom_score` (fs/proc/base.c) gives it. */
static const struct proc_file_def oom_score_def = {"oom_score", oom_score_show};

void mem_start(void)
{
    int rc = proc_file_register(&oom_score_def);

    if (rc != 0) {
        klog(KLOG_ERR, "memory", "refused: oom_score: %d", rc);
    }
}

/** Whether every process sharing `mm` may be killed with its owner. The
 * caller holds the big lock. */
static int oom_may_kill_space(const struct mm *mm)
{
    const process_t *p;

    if (mm->users == 1) {
        return 1;
    }
    for (p = proc_list; p; p = p->next) {
        if (p->mm == mm && oom_protected(p)) {
            return 0;
        }
    }
    return 1;
}

/** End `victim` and other processes using its space, with the big lock
 * held. A thread group takes the signal once, even during a fork. */
static void oom_kill(const process_t *victim)
{
    struct mm *mm = victim->mm;
    struct k_siginfo info = {0};
    process_t *p;

    mm->oom_victim = 1;
    oom_kills++;
    info.code = SI_KERNEL;
    klog(KLOG_WARN, "memory", "oom: killed pid %d (%s), %lu kib resident, oom_score_adj %d",
         victim->tgid, victim->comm, mm_resident(mm) * (PAGE_SIZE / 1024u),
         victim->tg->oom_score_adj);
    for (p = proc_list; p; p = p->next) {
        if (signal_process_target(p)) {
            const process_t *t;

            for (t = p->tg->threads; t; t = t->group_link.next) {
                if (t->mm == mm) {
                    signal_post_multi(p, SIGKILL, &info);
                    break;
                }
            }
        }
    }
}

/** Whether `p` has a victim's space that has not been freed, or is freeing
 * one it has let go of, so that the victim's pages are still to come back. */
static int oom_dying(const process_t *p)
{
    if (p->state == PROC_UNUSED || p->uninterruptible) {
        return 0;
    }
    return p->oom_freeing != 0 || (p->mm && p->mm->oom_victim && !p->mm->reaped);
}

int mem_oom_dying_in(int (*member)(const struct process *p, const void *arg), const void *arg)
{
    const process_t *p;

    for (p = proc_list; p; p = p->next) {
        if (oom_dying(p) && (!member || member(p, arg))) {
            return 1;
        }
    }
    return 0;
}

int mem_oom_kill_in(int (*member)(const struct process *p, const void *arg), const void *arg,
                    const struct process **victim)
{
    process_t *p;
    const process_t *chosen = NULL;
    int64_t best = 0;
    size_t total = frame_total_count();

    if (mem_oom_dying_in(member, arg)) {
        return 1;
    }
    for (p = proc_list; p; p = p->next) {
        const process_t *t = signal_process_target(p) ? oom_candidate(p) : NULL;
        int64_t score;

        if (!t || t->mm->oom_victim || p->tg->exiting || (member && !member(p, arg))) {
            continue;
        }
        score = oom_badness(t, total);
        if ((!chosen || score > best) && oom_may_kill_space(t->mm)) {
            chosen = t;
            best = score;
        }
    }
    if (!chosen) {
        return 0;
    }
    oom_kill(chosen);
    if (victim) {
        *victim = chosen;
    }
    return 2;
}

unsigned int mem_oom_kill_all_in(int (*member)(const struct process *p, const void *arg),
                                 const void *arg)
{
    process_t *p;
    unsigned int n = 0;

    for (p = proc_list; p; p = p->next) {
        const process_t *t = signal_process_target(p) ? oom_candidate(p) : NULL;

        if (t && !t->mm->oom_victim && !p->tg->exiting && member(p, arg) &&
            oom_may_kill_space(t->mm)) {
            oom_kill(t);
            n++;
        }
    }
    return n;
}

/* The registered controller's charges, or NULL. */
static const struct mem_charge_ops *charge_ops;

int mem_charge_register(const struct mem_charge_ops *ops)
{
    int rc = paging_charge_start();

    if (rc == 0) {
        charge_ops = ops;
    }
    return rc;
}

int mem_charge(uint32_t pages)
{
    return charge_ops ? charge_ops->charge(pages) : 0;
}

int mem_charge_to(int id, uint32_t pages)
{
    return charge_ops && id > 0 ? charge_ops->charge_to(id, pages) : 0;
}

void mem_uncharge(int id, uint32_t pages)
{
    if (charge_ops && id > 0) {
        charge_ops->uncharge(id, pages);
    }
}

void mem_oom_fault(void)
{
    if (current_proc->tg->exiting || current_proc->mm->oom_victim) {
        return;
    }
    if (!(charge_ops && charge_ops->oom()) && paging_frames_exhausted()) {
        mem_reclaim();
        if (paging_frames_exhausted()) {
            (void)mem_oom_kill_in(NULL, NULL, NULL);
        }
    }
    if (!current_proc->mm->oom_victim) {
        current_proc->sched_yielded = 1;
        schedule();
    }
}
