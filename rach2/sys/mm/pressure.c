/*
 * pressure.c: the targets, the reserve and reclaim, as pressure.h says.
 */

#include "../lib/kirq.h"
#include "pressure.h"

#include "../arch/arch.h"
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
#include "filemap.h"
#include "mm.h"
#include "notify.h"
#include "pagecache.h"
#include "paging.h"
#include "regions.h"
#include "swap.h"

/* The interrupt depth while no process is current, as at boot. While one is,
 * the depth is kept in its record instead: a handler that switches to another
 * process is left only when the process it interrupted runs again, so the
 * count belongs to that process. */
static volatile uint32_t irq_depth;

/* The registered shrinkers, the last registered first. */
static struct mem_shrinker *shrinkers;

/* Direct reclaim and victim selection update these under the big lock. */
static uint64_t reclaimed_frames, oom_kills;

/* The spaces of the victims whose pages a choice waits for, the newest
 * first, under the big lock: each from its kill until its last user has
 * freed it (`mem_oom_freed`) or a reap has taken its private pages, the
 * list holding its record (`mm_hold`). */
static struct mm *oom_spaces;

/* How long a choice waits for a space that no process uses, while the
 * space's regions' lock refuses its reap: a second, as Linux's reaper tries
 * ten times a tenth of a second apart before it sets MMF_OOM_SKIP
 * (mm/oom_kill.c). */
#define OOM_REAP_WAIT TICK_HZ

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

/** Linux 6.12's badness in pages: the resident pages, the swap entries and
 * the page tables. */
static int64_t oom_badness(const process_t *p, size_t total)
{
    struct mm *mm = p->mm;
    unsigned long pages = mm_resident(mm) + mm_swapents(mm) + mmu_user_table_pages(mm->dir);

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

/* The registered controller's charges, or NULL. */
static const struct mem_charge_ops *charge_ops;

/** The id of `p`'s memory group, or 0 before a controller registers. */
static int oom_group_of(const process_t *p)
{
    return charge_ops ? charge_ops->group_of(p) : 0;
}

/** End `victim` and other processes using its space, and put the space on
 * the list a choice waits for, with the big lock held. A thread group takes
 * the signal once, even during a fork. */
static void oom_kill(const process_t *victim)
{
    struct mm *mm = victim->mm;
    struct k_siginfo info = {0};
    process_t *p;

    mm->oom_victim = 1;
    mm->oom_group = oom_group_of(victim);
    mm->oom_refused = 0;
    mm_hold(mm);
    mm->oom_next = oom_spaces;
    oom_spaces = mm;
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

/** A region removed whole keeps every other region where it is
 * (`vm_detach`), so the next one is taken before the removal. */
int mem_oom_reap(struct mm *mm, int try)
{
    vma_t *r, *next;

    if (!try) {
        mmap_write_lock(mm);
    } else if (!mmap_write_trylock(mm)) {
        return 0;
    }
    if (!mm->reaped) {
        mm->reaped = 1;
        paging_zap_note(mm);
        for (r = vm_first(&mm->vm); r; r = next) {
            next = vm_next(r);
            if (r->prot & VM_PROT_IO) {
                continue;
            }
            if (filemap_in_memory(r->file)) {
                (void)regions_unmap(mm, r->start, r->end);
            } else if (r->type != VM_SHARED) {
                mmn_notify(mm, MMN_DROP, r->start, r->end);
                unmap_user_range(mm, r->start, r->end);
            }
        }
    }
    mmap_unlock(mm);
    return 1;
}

/**
 * Whether the pages of the victim's space `mm` are still to come back: 1
 * while a process that uses it can run to its end or its last user frees
 * it, 0 once a reap has taken them. A space that only holders keep, a
 * reader of the victim's memory or khugepaged, or whose every user sleeps
 * where SIGKILL cannot end it, is reaped now, as Linux's reaper reaps it
 * whatever holds it, and the answer is 1 so that the fault tries again with
 * the pages back. A reap the regions' lock refuses is waited for, by a
 * space that no process uses, for OOM_REAP_WAIT from the first refusal,
 * since its holder may never let the lock go, and not at all by one whose
 * users sleep, as before there was a reap.
 *
 * With the big lock held, which the reap may give up while it sleeps. The
 * caller may be a fault, which enters with interrupts off and outside any
 * call, so the reap runs with them on and the thread marked in a call, as
 * `fault_resolve` runs a resolution: its flush needs them, and so does a
 * write of a file that a last put releases (`block_request`), since the
 * holder may let go while the reap sleeps.
 */
static int oom_space_dying(struct mm *mm)
{
    const process_t *p;
    int users = 0, reaped;
    uint32_t irq, in_call;
    uint64_t now, waited = 0;

    if (mm->reaped) {
        return 0;
    }
    for (p = proc_list; p; p = p->next) {
        if (p->state != PROC_UNUSED && p->mm == mm) {
            if (!p->uninterruptible) {
                return 1;
            }
            users++;
        }
    }
    if (!mm_get_live(mm)) {
        return 1;
    }
    irq = kirq_save();
    in_call = current_proc->in_syscall;
    current_proc->in_syscall = 1;
    arch_irq_enable();
    reaped = mem_oom_reap(mm, 1);
    if (!reaped) {
        now = tick_count();
        if (mm->oom_refused == 0) {
            mm->oom_refused = now;
        }
        waited = now - mm->oom_refused;
    }
    mm_put(mm);
    mm_reap();
    kirq_restore(irq);
    current_proc->in_syscall = in_call;
    return reaped || (users == 0 && waited < OOM_REAP_WAIT);
}

int mem_oom_dying_in(int (*member)(int group, const void *arg), const void *arg)
{
    struct mm **link = &oom_spaces, *mm;

    while ((mm = *link) != NULL) {
        if (mm->reaped) {
            *link = mm->oom_next;
            mm_unhold(mm);
        } else if ((!member || member(mm->oom_group, arg)) && oom_space_dying(mm)) {
            return 1;
        } else {
            link = &mm->oom_next;
        }
    }
    return 0;
}

void mem_oom_freed(struct mm *mm)
{
    struct mm **link;

    for (link = &oom_spaces; *link; link = &(*link)->oom_next) {
        if (*link == mm) {
            *link = mm->oom_next;
            mm_unhold(mm);
            return;
        }
    }
}

int mem_oom_kill_in(int (*member)(int group, const void *arg), const void *arg,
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

        if (!t || t->mm->oom_victim || p->tg->exiting ||
            (member && !member(oom_group_of(p), arg))) {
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

unsigned int mem_oom_kill_all_in(int (*member)(int group, const void *arg), const void *arg)
{
    process_t *p;
    unsigned int n = 0;

    for (p = proc_list; p; p = p->next) {
        const process_t *t = signal_process_target(p) ? oom_candidate(p) : NULL;

        if (t && !t->mm->oom_victim && !p->tg->exiting && member(oom_group_of(p), arg) &&
            oom_may_kill_space(t->mm)) {
            oom_kill(t);
            n++;
        }
    }
    return n;
}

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
        /* Pages on their way to swap free frames once written. */
        if (paging_frames_exhausted() && !swap_writeback_wait()) {
            swap_log_counts();
            (void)mem_oom_kill_in(NULL, NULL, NULL);
        }
    }
    if (!current_proc->mm->oom_victim) {
        current_proc->sched_yielded = 1;
        schedule();
    }
}
