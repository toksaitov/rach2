/*
 * notify.c: the ranges an address space tells of changes to its pages, as
 * notify.h says.
 */

#include "notify.h"

#include "mm.h"
#include "../arch/arch.h"
#include "../lib/kirq.h"
#include "../proc/smp.h"

/* A range's `state`, changed under its space's page-table lock. */
#define MMN_OFF   0 /* on no list */
#define MMN_ON    1 /* on its space's list */
#define MMN_GOING 2 /* told of no more changes; off the list once no call of it runs */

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

/** Take `r` off its space's list when it is going and no call of it runs.
 * Under the page-table lock. Its owner may free the record as soon as it reads
 * MMN_OFF, so the caller reads nothing of `r` after. */
static void range_settle(struct mmn_range *r)
{
    if (r->state != MMN_GOING || r->calls != 0) {
        return;
    }
    *r->pprev = r->next;
    if (r->next) {
        r->next->pprev = r->pprev;
    }
    r->next = NULL;
    r->pprev = NULL;
    k_barrier();
    r->state = MMN_OFF;
}

/**
 * Call `r` for `event` and the part it has of [start, end), with the
 * page-table lock, whose saved flags are in `*flags`, let go meanwhile. The
 * call is counted in the range, which keeps it on the list and its record its
 * owner's until the call has returned. Returns the range after it, read under
 * the lock again, before the range can leave the list.
 */
static struct mmn_range *range_call(struct mm *mm, struct mmn_range *r, int event, uintptr_t start,
                                    uintptr_t end, uint32_t *flags)
{
    struct mmn_range *next;

    r->seq++;
    r->calls++;
    mm_ptl_unlock(mm, *flags);
    r->ops->invalidate(r, event, r->start > start ? r->start : start, r->end < end ? r->end : end);
    *flags = mm_ptl_lock(mm);
    r->calls--;
    next = r->next;
    range_settle(r);
    return next;
}

/** Answer the other processors' requests while this one waits for a call to
 * return, which may wait for the answer. */
static void call_wait(void)
{
    if (!kirq_enabled()) {
        smp_service();
    }
    arch_relax();
}

/** The range holds the space's record, not the space, until its owner's
 * `mmn_unregister`, which may come after the space's end. */
void mmn_register(struct mm *mm, struct mmn_range *r, uintptr_t start, uintptr_t end,
                  const struct mmn_ops *ops, void *owner)
{
    uint32_t flags;

    mm_hold(mm);
    r->mm = mm;
    r->start = start;
    r->end = end;
    r->ops = ops;
    r->owner = owner;
    r->seq = 0;
    r->calls = 0;
    flags = mm_ptl_lock(mm);
    r->state = MMN_ON;
    r->next = mm->notify;
    if (r->next) {
        r->next->pprev = &r->next;
    }
    r->pprev = &mm->notify;
    mm->notify = r;
    mm_ptl_unlock(mm, flags);
}

void mmn_leave(struct mmn_range *r)
{
    uint32_t flags = mm_ptl_lock(r->mm);

    if (r->state == MMN_ON) {
        r->state = MMN_GOING;
    }
    mm_ptl_unlock(r->mm, flags);
}

void mmn_unregister(struct mmn_range *r)
{
    struct mm *mm = r->mm;
    uint32_t flags;

    if (!mm) {
        return;
    }
    flags = mm_ptl_lock(mm);
    if (r->state == MMN_ON) {
        r->state = MMN_GOING;
    }
    range_settle(r);
    mm_ptl_unlock(mm, flags);
    while (r->state != MMN_OFF) {
        call_wait();
    }
    r->mm = NULL;
    mm_unhold(mm);
}

int mmn_live(const struct mmn_range *r)
{
    return r->state == MMN_ON;
}

int mmn_meets(const struct mm *mm, uintptr_t start, uintptr_t end)
{
    const struct mmn_range *r;

    for (r = mm->notify; r; r = r->next) {
        if (r->state == MMN_ON && r->start < end && start < r->end) {
            return 1;
        }
    }
    return 0;
}

void mmn_notify(struct mm *mm, int event, uintptr_t start, uintptr_t end)
{
    struct mmn_range *r;
    uint32_t flags;

    if (!mm || start >= end || !mm->notify) {
        return;
    }
    flags = mm_ptl_lock(mm);
    r = mm->notify;
    while (r) {
        if (r->state == MMN_ON && r->start < end && start < r->end) {
            r = range_call(mm, r, event, start, end, &flags);
        } else {
            r = r->next;
        }
    }
    mm_ptl_unlock(mm, flags);
}

/** A range that is going already is its owner's or another call's to take
 * off, and is waited for, so that no call for the space runs once this
 * returns. */
void mmn_release(struct mm *mm)
{
    struct mmn_range *r;
    uint32_t flags = mm_ptl_lock(mm);

    while (mm->notify) {
        for (r = mm->notify; r && r->state != MMN_ON; r = r->next) {
        }
        if (r) {
            r->state = MMN_GOING;
            (void)range_call(mm, r, MMN_RELEASE, r->start, r->end, &flags);
            continue;
        }
        mm_ptl_unlock(mm, flags);
        call_wait();
        flags = mm_ptl_lock(mm);
    }
    mm_ptl_unlock(mm, flags);
}
