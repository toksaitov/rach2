/*
 * autogroup.c: a task group for each session, made at setsid and inherited
 * at fork, Linux 6.12's autogroup.
 */

#include "autogroup.h"

#include "fair.h"
#include "process.h"
#include "tgroup.h"
#include "../fs/krffs.h"
#include "../lib/kerrno.h"
#include "../lib/refcount.h"
#include "../mm/kheap.h"
#include "../syscall.h"
#include "../syscall_internal.h"
#include "../timer.h"

/* The last group's id, as Linux's autogroup_seq_nr. */
static volatile unsigned int autogroup_ids;

/* The groups that exist. */
static volatile unsigned int autogroups;

/* The tick before which a caller without privilege may not change a nice
 * value again, as the `next` of Linux's proc_sched_autogroup_set_nice; under
 * the signal state's lock. */
static uint64_t autogroup_nice_next;

/** Drop a reference to `ag`, and free it and its task group with the last.
 * NULL is the root group, which is never freed. */
static void autogroup_put(struct autogroup *ag)
{
    if (ag && ref_put(&ag->refs)) {
        tg_free(ag->tg);
        (void)ref_put(&autogroups);
        kfree(ag);
    }
}

/** A new group with one reference, the caller's, or NULL with no memory
 * for it, which stands for the root group as Linux's fallback to
 * autogroup_default does. */
static struct autogroup *autogroup_create(void)
{
    struct autogroup *ag = kzalloc(sizeof(*ag));

    if (!ag) {
        return NULL;
    }
    ag->tg = tg_create();
    if (!ag->tg) {
        kfree(ag);
        return NULL;
    }
    ag->tg->autogroup = ag;
    ag->refs = 1;
    ag->id = ref_add(&autogroup_ids, 1u) + 1u;
    ref_get(&autogroups);
    return ag;
}

/** The group `p`'s entity is in, or NULL for the root group. */
static struct autogroup *autogroup_of_thread(const struct process *p)
{
    return p->sched_task_group ? p->sched_task_group->autogroup : NULL;
}

/** Make `ag`, NULL for the root group, the group of the thread `p`, moving
 * its entity and its reference from the old group to the new one. Returns
 * the old group, whose reference the caller drops, or NULL when there is none
 * to drop. Under the signal state's lock. */
static struct autogroup *autogroup_set_thread(struct process *p, struct autogroup *ag)
{
    struct autogroup *old = autogroup_of_thread(p);

    if (old == ag) {
        return NULL;
    }
    if (ag) {
        ref_get(&ag->refs);
    }
    tg_move_task(p, ag ? ag->tg : NULL);
    return old;
}

/** Whether `t`, a thread of its process, is one a move takes along: one that
 * has not ended or begun to, Linux's test of PF_EXITING. A thread that a clone
 * still builds, PROC_UNUSED, is none: Linux's autogroup_move_group moves only
 * the threads on the thread group's list, which a clone joins after its last
 * failure (kernel/sched/autogroup.c:184-185, kernel/fork.c:2578-2626), so that
 * a clone that fails leaves no group a member it never gives back. One it has
 * attached, PROC_NEW, is moved, and takes the group as it is by then when the
 * clone comes to it (`autogroup_fork`). */
static int autogroup_member(const struct process *t)
{
    return t->state != PROC_ZOMBIE && t->state != PROC_UNUSED && t->futex_exit_state == 0;
}

void autogroup_setsid(struct process *p)
{
    struct autogroup *ag = autogroup_create(), *prev;
    struct tgroup *tg = p->tg;
    process_t *t;
    uint32_t flags, irq;

    /* As Linux's autogroup_move_group: the threads move before the old
     * group is let go. A thread that has begun to end keeps its group until
     * its autogroup_exit, and its reference with it. */
    flags = tasklist_read_lock();
    irq = signal_state_lock();
    prev = tg->autogroup;
    tg->autogroup = ag;
    tgroup_for_each(t, tg)
    {
        if (autogroup_member(t)) {
            autogroup_put(autogroup_set_thread(t, ag));
        }
    }
    signal_state_unlock(irq);
    tasklist_read_unlock(flags);
    autogroup_put(prev);
}

void autogroup_fork(struct process *child, struct process *parent)
{
    struct tgroup *tg = child->tg;
    struct autogroup *old;
    uint32_t irq = signal_state_lock();

    if (tg != parent->tg) {
        tg->autogroup = parent->tg->autogroup;
        if (tg->autogroup) {
            ref_get(&tg->autogroup->refs);
        }
    }
    old = autogroup_set_thread(child, tg->autogroup);
    signal_state_unlock(irq);
    autogroup_put(old);
}

void autogroup_exit(struct process *p)
{
    struct tgroup *tg = p->tg;
    struct autogroup *old, *ag = NULL;
    uint32_t irq = signal_state_lock();

    old = autogroup_set_thread(p, NULL);
    if (tg && tg->live == 0) {
        ag = tg->autogroup;
        tg->autogroup = NULL;
    }
    signal_state_unlock(irq);
    autogroup_put(old);
    autogroup_put(ag);
}

int autogroup_nice(struct process *p, int nice)
{
    struct autogroup *ag;
    uint32_t irq;
    int waits;

    if (nice < -20 || nice > 19) {
        return -EINVAL;
    }
    if (nice < 0 && !proc_nice_allowed(current_proc, nice)) {
        return -EPERM;
    }
    irq = signal_state_lock();
    waits = !cred_privileged() && kernel_ticks < autogroup_nice_next;
    if (!waits) {
        autogroup_nice_next = kernel_ticks + TICK_HZ / 10;
        ag = p->tg ? p->tg->autogroup : NULL;
        if (ag) {
            tg_set_shares(ag->tg, sched_prio_to_weight[nice + 20]);
            ag->nice = nice;
        }
    }
    signal_state_unlock(irq);
    return waits ? -EAGAIN : 0;
}

int autogroup_enabled(void)
{
    return fair_groups_enabled;
}

void autogroup_set_enabled(int on)
{
    process_t *t;
    uint32_t flags, irq;

    on = on != 0;
    flags = tasklist_read_lock();
    irq = signal_state_lock();
    if (on != fair_groups_enabled) {
        fair_groups_enabled = on;
        proc_for_each(t)
        {
            if (t->sched_task_group) {
                tg_move_task(t, t->sched_task_group);
            }
        }
    }
    signal_state_unlock(irq);
    tasklist_read_unlock(flags);
}

int autogroup_show(const struct process *p, unsigned long *id, int *nice)
{
    const struct autogroup *ag;
    uint32_t irq = signal_state_lock();

    ag = p->tg ? p->tg->autogroup : NULL;
    if (ag) {
        *id = ag->id;
        *nice = ag->nice;
    }
    signal_state_unlock(irq);
    return ag != NULL;
}

uint32_t autogroup_count(void)
{
    return autogroups;
}
