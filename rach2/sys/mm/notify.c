/*
 * notify.c: the ranges an address space tells of changes to its pages, as
 * notify.h says.
 */

#include "notify.h"

#include "mm.h"
#include "../arch/arch.h"
#include "../proc/smp.h"

/** Add `delta` to `*count` in one atomic step, a full barrier on x86. */
static void count_add(volatile uint32_t *count, uint32_t delta)
{
    uint32_t old;

    do {
        old = *count;
    } while (arch_atomic_cmpxchg((volatile unsigned int *)count, old, old + delta) != old);
}

void mmn_change_begin(struct mm *mm)
{
    count_add(&mm->changing, 1u);
}

void mmn_change_end(struct mm *mm)
{
    count_add(&mm->changes, 1u);
    count_add(&mm->changing, (uint32_t)-1);
}

/** The list is changed under the page-table lock too, so that a fault that
 * changes a present page reads it in the same hold as it changes the entry
 * (`page_change_begin` in paging.c). */
void mmn_register(struct mm *mm, struct mmn_range *r, uintptr_t start, uintptr_t end,
                  const struct mmn_ops *ops, void *owner)
{
    uint32_t flags;

    r->mm = mm;
    r->start = start;
    r->end = end;
    r->ops = ops;
    r->owner = owner;
    r->seq = 0;
    flags = mm_ptl_lock(mm);
    r->next = mm->notify;
    if (r->next) {
        r->next->pprev = &r->next;
    }
    r->pprev = &mm->notify;
    mm->notify = r;
    mm_ptl_unlock(mm, flags);
}

void mmn_unregister(struct mmn_range *r)
{
    uint32_t flags;

    if (!r->mm) {
        return;
    }
    flags = mm_ptl_lock(r->mm);
    *r->pprev = r->next;
    if (r->next) {
        r->next->pprev = r->pprev;
    }
    mm_ptl_unlock(r->mm, flags);
    r->mm = NULL;
    r->next = NULL;
    r->pprev = NULL;
}

int mmn_meets(const struct mm *mm, uintptr_t start, uintptr_t end)
{
    const struct mmn_range *r;

    for (r = mm->notify; r; r = r->next) {
        if (r->start < end && start < r->end) {
            return 1;
        }
    }
    return 0;
}

/** The next range is read before the call, since a callback may unregister
 * its own range, which clears that range's link. The walk and the calls
 * are made under the big lock, taken when the caller runs without it, once
 * a look under the page-table lock has found a range that hears of the
 * change. */
void mmn_notify(struct mm *mm, int event, uintptr_t start, uintptr_t end)
{
    struct mmn_range *r, *next;
    uint32_t flags;
    int taken, any;

    if (!mm || start >= end || !mm->notify) {
        return;
    }
    flags = mm_ptl_lock(mm);
    any = mmn_meets(mm, start, end);
    mm_ptl_unlock(mm, flags);
    if (!any) {
        return;
    }
    taken = !bkl_held();
    if (taken) {
        bkl_enter();
    }
    for (r = mm->notify; r; r = next) {
        next = r->next;
        if (r->start < end && start < r->end) {
            r->seq++;
            r->ops->invalidate(r, event, r->start > start ? r->start : start,
                               r->end < end ? r->end : end);
        }
    }
    if (taken) {
        bkl_exit();
    }
}

/** The page-table lock is taken for the look at a list with no range, so
 * that a driver that has just taken the last one off, under both locks, has
 * let go of the space. */
void mmn_release(struct mm *mm)
{
    struct mmn_range *r;
    uint32_t flags = mm_ptl_lock(mm);
    int any = mm->notify != NULL;

    mm_ptl_unlock(mm, flags);
    if (!any) {
        return;
    }
    bkl_enter();
    while ((r = mm->notify) != NULL) {
        mm->notify = r->next;
        if (r->next) {
            r->next->pprev = &mm->notify;
        }
        r->mm = NULL;
        r->next = NULL;
        r->pprev = NULL;
        r->seq++;
        r->ops->invalidate(r, MMN_RELEASE, r->start, r->end);
    }
    bkl_exit();
}
