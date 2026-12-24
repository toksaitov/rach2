/*
 * notify: callbacks on a range of a process's memory, called when what the
 * range maps changes under a driver that keeps its own view of the pages,
 * as Linux's MMU notifiers are. A driver that pins a process's pages for a
 * device, maps them into a GPU's or a guest's page tables, or caches their
 * physical addresses registers the range, and the memory manager calls it
 * before the pages there go or change: an unmap, a change of protection, a
 * copy-on-write break, a page `madvise` drops, a truncation or revocation
 * of the object behind the pages, and the end of the address space.
 *
 * The record is the caller's, embedded in its own, so a registration cannot
 * fail. The list is under the address space's page-table lock, which no call
 * is made under: a range counts the calls of it that run, as Linux's notifiers
 * are called in a read section of SRCU (mm/mmu_notifier.c), and
 * `mmn_unregister` waits until none does, after which its owner may free the
 * record. A caller of `mmn_unregister` therefore holds no lock that a callback
 * waits for. The calls are made without the big lock, and two threads may
 * call one range at once, so a driver keeps its records under a lock of its
 * own. A callback must not sleep or give way (`sched_give_way`), since a
 * thread that unregisters the range spins until it returns.
 * A change made under the regions' lock held to write, an unmap, a change
 * of protection, a move or a drop, calls before its entries change: a
 * driver that reads entries holds the regions' lock to read (`pin_user`,
 * KVM's fault, i915's userptr, `kvm_gpamap_new`), which keeps such a change
 * out from its notice to its last entry, and with it a range registered in
 * between. A fault that changes a page already present, a copy-on-write
 * break, holds that lock to read as the driver does, and so does a
 * truncation's cut in one case: such a change counts itself under way from
 * before the call to after the change (`mmn_change_begin`), and a driver that
 * reads an entry and maps what it found asks for the counts under the lock
 * its callback takes.
 */
#ifndef _NOTIFY_H_
#define _NOTIFY_H_

#include "../lib/kint.h"

struct mm;
struct mmn_range;

/* What happened to [start, end) of a registered range, the event given to
 * `invalidate`. */
#define MMN_UNMAP    1 /* munmap, mremap, brk, a MAP_FIXED mapping over it, shmdt */
#define MMN_PROTECT  2 /* mprotect changed the access the pages allow */
#define MMN_COW      3 /* a private page was given a new frame, a copy of the old */
#define MMN_DROP     4 /* madvise let the pages go; the next touch backs them anew */
#define MMN_TRUNCATE 5 /* the file or device object behind the pages took them back */
#define MMN_RELEASE  6 /* the address space ends; the range hears of nothing after */

/*
 * What a registered range does. `invalidate` is called before the pages of
 * [start, end), the part of the range the event touches, change: the driver
 * stops the device's use of them and forgets their frames. It must not
 * sleep, and may take its own range off the list with `mmn_leave`.
 */
struct mmn_ops {
    void (*invalidate)(struct mmn_range *r, int event, uintptr_t start, uintptr_t end);
};

/*
 * A registered range, [start, end) of the address space `mm`, page-aligned.
 * An empty range, start equal to end, is called at MMN_RELEASE alone, for a
 * driver that wants to know only when the address space ends. `seq` counts
 * the invalidations the range has had, as the sequence of Linux's interval
 * notifier: a driver reads it before it looks the pages up and again before
 * it uses what it found, and looks again when the two differ. `state`, `calls`
 * and the links are under the space's page-table lock.
 */
struct mmn_range {
    /* The space, whose record the range holds (`mm_hold`), from the
     * registration to `mmn_unregister`; NULL otherwise. */
    struct mm *mm;
    uintptr_t start;
    uintptr_t end;
    const struct mmn_ops *ops;
    void *owner;              /* the driver's, for `invalidate` */
    struct mmn_range *next;   /* the next range of `mm` */
    struct mmn_range **pprev; /* the link that points at this range */
    volatile uint32_t seq;
    volatile uint32_t state; /* on the list, going or off it; notify.c's */
    uint32_t calls;          /* the calls of `invalidate` that run */
};

/** Register `r` on [start, end) of `mm`, with `ops` and `owner`; `r` must
 * not be registered already. */
void mmn_register(struct mm *mm, struct mmn_range *r, uintptr_t start, uintptr_t end,
                  const struct mmn_ops *ops, void *owner);

/**
 * Take `r` off its address space's list, wait until no call of it runs, and
 * let go of the space's record; nothing for a range that is not registered.
 * The owner calls it before it frees the record, also after `mmn_leave` or
 * MMN_RELEASE took the range off, never from the range's own callback, and
 * without a lock that the callback waits for. Does not sleep.
 */
void mmn_unregister(struct mmn_range *r);

/** Tell `r` of no more changes, from its own callback: it leaves the list
 * when the last call of it that runs has returned. Its owner still calls
 * `mmn_unregister`. */
void mmn_leave(struct mmn_range *r);

/** Whether `r` is still told of changes: 0 once it is unregistered, has left
 * the list by `mmn_leave`, or its address space has ended. */
int mmn_live(const struct mmn_range *r);

/** Whether a registered range of `mm` meets [start, end). The caller holds
 * `mm`'s page-table lock. */
int mmn_meets(const struct mm *mm, uintptr_t start, uintptr_t end);

/**
 * Tell each range of `mm` that meets [start, end) of the event `event`, one
 * of MMN_UNMAP to MMN_TRUNCATE, with the part they share. Nothing for a
 * NULL `mm` or an empty range. The memory manager calls it before the
 * change, with the regions or the page tables still as they were and under no
 * spinlock.
 */
void mmn_notify(struct mm *mm, int event, uintptr_t start, uintptr_t end);

/**
 * Count a change of present pages of `mm` under way, before its
 * `mmn_notify`, as Linux's mmu_notifier_invalidate_range_start raises
 * mmu_invalidate_in_progress; `mmn_change_end` after the new entries. Only
 * a change made under `mmap_lock` held to read calls it; one under the
 * write lock is not counted. A driver that reads an entry and maps it
 * elsewhere therefore reads `mm->changes` first, holds the lock to read from
 * its read of the entry to its map, and maps nothing while `changing` is not
 * 0 or `changes` has moved, which it asks under the lock that its callback
 * takes, so that a change that begins after the question finds the map. Any
 * context; atomic.
 */
void mmn_change_begin(struct mm *mm);

/** End what `mmn_change_begin` began: `changes` moves before `changing`
 * falls, as Linux's mmu_notifier_invalidate_range_end moves
 * mmu_invalidate_seq before it lowers mmu_invalidate_in_progress
 * (virt/kvm/kvm_main.c:806-830). */
void mmn_change_end(struct mm *mm);

/**
 * Take every range of `mm` off the list and call each with MMN_RELEASE and
 * its whole range, for the last put of the address space, before its pages go.
 * Returns once no call of a range of `mm` runs. Each owner still calls
 * `mmn_unregister` before it frees its record.
 */
void mmn_release(struct mm *mm);

#endif /* _NOTIFY_H_ */
