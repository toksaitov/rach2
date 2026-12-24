/*
 * pin.c: page frames held for a device, and charged against RLIMIT_MEMLOCK,
 * as pin.h says.
 */

#include "pin.h"

#include "filemap.h"
#include "kheap.h"
#include "mm.h"
#include "notify.h"
#include "paging.h"
#include "vm.h"
#include "../arch/arch.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../proc/process.h"
#include "../proc/sched.h"

/* The pages whose frames one hold of a pin's lock lets go (`pin_forget`). */
#define PIN_BATCH 1024u

/* A pin: the frames it holds, the address space they are charged to, and
 * the range it hears of unmaps on. `lock`, taken with interrupts off, is over
 * `live`, `taken` and `charged`, and over `frames` of a PIN_FOLLOW pin, whose
 * holder's `forget` it is held across; the frames of any other pin stay as
 * they are while it is live. */
struct pin {
    /* First, so that the range is the record. Its `mm` is the space the pin
     * is charged to, whose record it holds until `unpin`; NULL for no one. */
    struct mmn_range note;
    struct spinlock lock;
    const struct pin_holder *holder;
    /* The physical address of each page; with PIN_FOLLOW, 0 for a page not
     * held, and the address with bit 0 set while a change lets it go. */
    uintptr_t *frames;
    uint32_t count;
    uint32_t ram_pages;     /* frames pinned and charged, excluding device pages */
    uint32_t charged;       /* pages counted in the space's VmPin; 0 once they are not */
    volatile uint32_t live; /* 1 while the frames are held */
    uint32_t taken;         /* a change is taking the pin back */
    uint32_t flags;         /* pin_user's PIN_WRITE, PIN_SLOW and PIN_FOLLOW */
    /* Of a holder with PIN_KEEP_PAST_END: the shared mappings of disk files
     * the range met, each held while the pin is live, or NULL for none. */
    struct vm_file **files;
    uint32_t nfiles;
};

/** Add `pages` to the pinned pages charged to `mm`, unless they pass the
 * caller's RLIMIT_MEMLOCK, in one step, so that two pins at once do not pass
 * it together: 0, or -ENOMEM. */
static int charge_add(struct mm *mm, uint32_t pages)
{
    uintptr_t old;

    do {
        old = mm->pinned;
        if (pages != 0 && !mem_lock_room(old, pages)) {
            return -ENOMEM;
        }
    } while (arch_atomic_cmpxchg_ptr(&mm->pinned, old, old + pages) != old);
    return 0;
}

/** Take the pages of `pin` off its space's charge, once. */
static void charge_drop(struct pin *pin)
{
    uint32_t flags = spin_lock_irqsave(&pin->lock), pages = pin->charged;
    uintptr_t old;

    pin->charged = 0;
    spin_unlock_irqrestore(&pin->lock, flags);
    if (pages == 0) {
        return;
    }
    do {
        old = pin->note.mm->pinned;
    } while (arch_atomic_cmpxchg_ptr(&pin->note.mm->pinned, old, old - pages) != old);
}

/** Drop what `pin` holds, once: its frames' pins, its charge and its files,
 * whose last reference puts each on the list `vm_file_reap` empties. */
static void pin_drop(struct pin *pin)
{
    uint32_t i, was, flags = spin_lock_irqsave(&pin->lock);

    was = pin->live;
    pin->live = 0;
    spin_unlock_irqrestore(&pin->lock, flags);
    if (!was) {
        return;
    }
    for (i = 0; i < pin->count; i++) {
        if (pin->frames[i] != 0) {
            frame_unpin(pin->frames[i]);
            pin->frames[i] = 0;
        }
    }
    charge_drop(pin);
    for (i = 0; i < pin->nfiles; i++) {
        vm_file_put(pin->files[i]);
    }
    kfree(pin->files);
    pin->files = NULL;
    pin->nfiles = 0;
}

/** Whether `f` is among the first `n` of `files`. */
static int pin_file_listed(struct vm_file *const *files, uint32_t n, const struct vm_file *f)
{
    while (n--) {
        if (files[n] == f) {
            return 1;
        }
    }
    return 0;
}

/**
 * Hold each shared mapping of a disk file that [start, end) of `mm` meets,
 * once, in `pin`, as Linux's pin holds a page cache folio: the file's pages
 * in memory, among them the frames pinned, go with its last mapping
 * (`filemap_disk_shared`), and a pin kept past the end of `mm` would then
 * hold frames that a later write(2) of the file no longer reaches. Held,
 * the mapping keeps its pages, the file's descriptor writes reach them, and
 * its release after `unpin` writes back what the process stored in them.
 * The ranges of the regions met cannot change without an unmap, which
 * takes the pin back. Does not sleep. 0, or -ENOMEM with nothing held.
 */
static int pin_keep_files(struct pin *pin, struct mm *mm, uintptr_t start, uintptr_t end)
{
    const vma_t *r;
    uint32_t n = 0;

    for (r = vm_lower(&mm->vm, start); r && r->start < end; r = vm_next(r)) {
        n += filemap_disk_pages(r->file);
    }
    if (n == 0) {
        return 0;
    }
    pin->files = kmalloc((size_t)n * sizeof(*pin->files));
    if (!pin->files) {
        return -ENOMEM;
    }
    for (r = vm_lower(&mm->vm, start); r && r->start < end; r = vm_next(r)) {
        if (filemap_disk_pages(r->file) && !pin_file_listed(pin->files, pin->nfiles, r->file)) {
            vm_file_get(r->file);
            pin->files[pin->nfiles++] = r->file;
        }
    }
    return 0;
}

/** Whether [start, end) of `mm` meets a writable shared disk mapping.
 * Linux's writable_file_mapping_allowed refuses a long-term write pin of
 * one, so pin_user refuses before taking frames or backing-file holds.
 * Does not sleep. */
static int pin_meets_tracked_file(struct mm *mm, uintptr_t start, uintptr_t end)
{
    const vma_t *r;

    for (r = vm_lower(&mm->vm, start); r && r->start < end; r = vm_next(r)) {
        if ((r->prot & VM_PROT_WRITE) && filemap_disk_pages(r->file)) {
            return 1;
        }
    }
    return 0;
}

/**
 * Let go of the pages `first` to `last - 1` of the PIN_FOLLOW pin `pin`: mark
 * each held one going, so that `pin_phys` no longer gives it, wait in the
 * holder's `forget` for the uses of the frames it gave, and unpin them, all
 * in one hold of the pin's lock, so that no refill stores a frame meanwhile.
 */
static void pin_forget(struct pin *pin, uint32_t first, uint32_t last)
{
    uint32_t i, flags = spin_lock_irqsave(&pin->lock);
    int any = 0;

    for (i = first; i < last && pin->live; i++) {
        if (pin->frames[i] != 0) {
            pin->frames[i] |= 1u;
            any = 1;
        }
    }
    if (any) {
        pin->holder->forget(pin, pin->holder->owner);
        for (i = first; i < last; i++) {
            if (pin->frames[i] != 0) {
                frame_unpin(pin->frames[i] & ~(uintptr_t)1);
                pin->frames[i] = 0;
            }
        }
    }
    spin_unlock_irqrestore(&pin->lock, flags);
}

/** Let go of the pages of the PIN_FOLLOW pin `pin` that [start, end), a part
 * of its range, meets, PIN_BATCH at a time, since interrupts are off for each
 * batch. */
static void pin_follow_forget(struct pin *pin, uintptr_t start, uintptr_t end)
{
    uint32_t first = (uint32_t)((start - pin->note.start) / PAGE_SIZE);
    uint32_t last = (uint32_t)((end - pin->note.start + PAGE_SIZE - 1u) / PAGE_SIZE);
    uint32_t next;

    if (last > pin->count) {
        last = pin->count;
    }
    for (; first < last; first = next) {
        next = last - first > PIN_BATCH ? first + PIN_BATCH : last;
        pin_forget(pin, first, next);
    }
}

/** The pin's range heard of a change: an unmap of a page of a user range,
 * or the end of the address space, takes the pin back after the holder
 * has stopped the device, once, for the first of two changes that come
 * together. A pin with device pages also ends before their
 * revocation or protection change; RAM pins survive those changes. At the
 * end, a pin whose holder keeps it past the end, device pages and all,
 * loses only its charge, its range off the list. A PIN_FOLLOW pin
 * lets go of the pages any change but the end touches, and stays live. */
static void pin_invalidate(struct mmn_range *r, int event, uintptr_t start, uintptr_t end)
{
    struct pin *pin = (struct pin *)r;
    uint32_t taken, flags;

    if ((pin->flags & PIN_FOLLOW) && event != MMN_RELEASE) {
        pin_follow_forget(pin, start, end);
        return;
    }
    if (event != MMN_UNMAP && event != MMN_RELEASE &&
        !(pin->ram_pages != pin->count && (event == MMN_TRUNCATE || event == MMN_PROTECT))) {
        return;
    }
    if (event == MMN_RELEASE && pin->holder && (pin->holder->flags & PIN_KEEP_PAST_END)) {
        charge_drop(pin);
        return;
    }
    flags = spin_lock_irqsave(&pin->lock);
    taken = pin->taken;
    pin->taken = 1;
    spin_unlock_irqrestore(&pin->lock, flags);
    if (taken) {
        return;
    }
    if (pin->holder && pin->holder->release) {
        pin->holder->release(pin, pin->holder->owner);
    }
    pin_drop(pin);
    mmn_leave(r);
}

static const struct mmn_ops pin_note_ops = {pin_invalidate};

/** A new record of `count` pages with room for their addresses, when the
 * caller's RLIMIT_MEMLOCK has room for them in `mm`, if that is not NULL: 0
 * with it in `*out`, or -ENOMEM. Nothing is pinned or charged yet. */
static int pin_new(struct mm *mm, uint32_t count, const struct pin_holder *holder, struct pin **out)
{
    struct pin *pin;

    if (mm && !mem_lock_room(mm->pinned, count)) {
        return -ENOMEM;
    }
    pin = kzalloc(sizeof(*pin));
    if (!pin) {
        return -ENOMEM;
    }
    pin->frames = kmalloc((size_t)count * sizeof(uintptr_t));
    if (!pin->frames) {
        kfree(pin);
        return -ENOMEM;
    }
    spin_lock_init(&pin->lock, "pin");
    pin->holder = holder;
    pin->count = count;
    pin->ram_pages = count;
    *out = pin;
    return 0;
}

/** Give the pinned `pin`, whose `charged` pages count in `mm` already, to its
 * holder in `*out` and register its range [start, end), empty for an object's
 * frames, so that the holder hears of the end. The holder has the pin before
 * its first call can come. */
static void pin_start(struct pin *pin, struct mm *mm, uintptr_t start, uintptr_t end,
                      struct pin **out)
{
    pin->live = 1;
    *out = pin;
    if (mm) {
        mmn_register(mm, &pin->note, start, end, &pin_note_ops, pin);
    }
}

/** The pin of `pin_user`, of the page-aligned [start, end), under `mm`'s
 * regions' lock held to read once, which the bringing in of a page may let
 * go and take again. */
static int pin_user_locked(struct mm *mm, uintptr_t start, uintptr_t end, uint32_t flags,
                           const struct pin_holder *holder, struct pin **out)
{
    uintptr_t pages = (end - start) / PAGE_SIZE;
    struct pin *pin;
    int rc;

    if (flags & PIN_FOLLOW) {
        rc = pin_new(NULL, (uint32_t)pages, holder, &pin);
        if (rc != 0) {
            return rc;
        }
        k_memset(pin->frames, 0, (size_t)pages * sizeof(uintptr_t));
        pin->ram_pages = 0;
        pin->flags = flags & (PIN_WRITE | PIN_SLOW | PIN_FOLLOW);
        pin_start(pin, mm, start, end, out);
        return 0;
    }
    if ((flags & (PIN_LONGTERM | PIN_WRITE)) == (PIN_LONGTERM | PIN_WRITE) &&
        pin_meets_tracked_file(mm, start, end)) {
        return -EFAULT;
    }
    rc = pin_new((flags & PIN_IO) ? NULL : mm, (uint32_t)pages, holder, &pin);
    if (rc != 0) {
        return rc;
    }
    if (flags & PIN_IO) {
        rc = paging_dma_range(mm, start, end, flags & (PIN_WRITE | PIN_SLOW), pin->frames,
                              &pin->ram_pages);
    } else {
        rc = paging_pin_range(mm, start, end, flags & (PIN_WRITE | PIN_SLOW), pin->frames);
    }
    if (rc == 0) {
        if ((flags & (PIN_LONGTERM | PIN_WRITE)) == (PIN_LONGTERM | PIN_WRITE) &&
            pin_meets_tracked_file(mm, start, end)) {
            rc = -EFAULT;
        } else if (holder && (holder->flags & PIN_KEEP_PAST_END)) {
            rc = pin_keep_files(pin, mm, start, end);
        }
        if (rc == 0) {
            rc = charge_add(mm, pin->ram_pages);
        }
        if (rc != 0) {
            uint32_t i;

            for (i = 0; i < pin->count; i++) {
                frame_unpin(pin->frames[i]);
            }
            for (i = 0; i < pin->nfiles; i++) {
                vm_file_put(pin->files[i]);
            }
            kfree(pin->files);
        }
    }
    if (rc != 0) {
        kfree(pin->frames);
        kfree(pin);
        return rc;
    }
    pin->flags = flags & (PIN_WRITE | PIN_SLOW);
    pin->charged = pin->ram_pages;
    pin_start(pin, mm, start, end, out);
    return 0;
}

/** The record is made before the pages are brought in, which may sleep, and
 * the charge is made and the regions a long-term write pin refuses are checked
 * again after, since another thread of the address space may have pinned
 * or mapped meanwhile. The regions' lock is held to read across the pin
 * (`mm_read_begin`), so the caller holds none of `mm`'s. */
int pin_user(struct mm *mm, uintptr_t addr, uintptr_t len, uint32_t flags,
             const struct pin_holder *holder, struct pin **out)
{
    uintptr_t start = addr & ~(uintptr_t)(PAGE_SIZE - 1);
    uintptr_t end = addr + len;
    uintptr_t pages;
    int rc;

    if (len == 0 || end < addr ||
        ((flags & PIN_FOLLOW) &&
         ((flags & (PIN_IO | PIN_LONGTERM)) || !holder || !holder->forget))) {
        return -EINVAL;
    }
    end = (end + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1);
    if (end < start) {
        return -EINVAL;
    }
    if (start < USER_ADDR_MIN || end > USER_ADDR_MAX) {
        return -EFAULT;
    }
    pages = (end - start) / PAGE_SIZE;
    if (pages != (uint32_t)pages) {
        return -ENOMEM; /* more than a record counts */
    }
    mm_read_begin(mm);
    rc = pin_user_locked(mm, start, end, flags, holder, out);
    mm_read_end(mm);
    return rc;
}

int pin_frames(struct mm *mm, const uintptr_t *frames, uint32_t count,
               const struct pin_holder *holder, struct pin **out)
{
    struct pin *pin;
    uint32_t i;
    int rc;

    if (count == 0) {
        return -EINVAL;
    }
    rc = pin_new(mm, count, holder, &pin);
    if (rc != 0) {
        return rc;
    }
    for (i = 0; i < count && rc == 0; i++) {
        pin->frames[i] = frames[i] & ~(uintptr_t)(PAGE_SIZE - 1);
        if (frame_pin(pin->frames[i]) != 0) {
            rc = -EINVAL;
            i--;
        }
    }
    if (rc == 0 && mm) {
        rc = charge_add(mm, count);
        pin->charged = count;
    }
    if (rc != 0) {
        while (i--) {
            frame_unpin(pin->frames[i]);
        }
        kfree(pin->frames);
        kfree(pin);
        return rc;
    }
    pin_start(pin, mm, 0, 0, out);
    return 0;
}

/**
 * The page is pinned under the regions' lock held to read, which keeps an
 * unmap, a change of protection and a `madvise` out, and stored only while
 * no change counted by `mmn_change_begin`, a copy-on-write break, a
 * truncation's cut or a write-back's taking of write access, is under way
 * or has finished since the count was read, as KVM's fault checks
 * (kvm/tdp.c). The question and the store are in one hold of the pin's lock,
 * which the change's call takes: a change that begins after the question
 * finds the frame stored, and one before it sends the call round again, after
 * a chance for the change's thread to run.
 */
int pin_refill(struct pin *pin, uint32_t i)
{
    struct mm *mm = pin->note.mm;
    uintptr_t page, frame;
    uint32_t changes, flags;
    int rc;

    for (;;) {
        if (!pin->live || !(pin->flags & PIN_FOLLOW) || i >= pin->count || !mm) {
            return -EFAULT;
        }
        if (((volatile uintptr_t *)pin->frames)[i] != 0) {
            return 0;
        }
        if (!mm_get_live(mm)) {
            return -EFAULT;
        }
        page = pin->note.start + (uintptr_t)i * PAGE_SIZE;
        mm_read_begin(mm);
        changes = mm->changes;
        k_barrier();
        rc = paging_pin_range(mm, page, page + PAGE_SIZE, pin->flags & (PIN_WRITE | PIN_SLOW),
                              &frame);
        if (rc == 0) {
            flags = spin_lock_irqsave(&pin->lock);
            if (!pin->live || pin->frames[i] != 0) {
                rc = 1; /* taken back, or held by another refill */
            } else if (mm->changing || mm->changes != changes) {
                rc = -EAGAIN;
            } else {
                pin->frames[i] = frame;
            }
            spin_unlock_irqrestore(&pin->lock, flags);
            if (rc != 0) {
                frame_unpin(frame);
            }
        }
        mm_read_end(mm);
        mm_put(mm);
        if (rc <= 0 && rc != -EAGAIN) {
            return rc;
        }
        sched_give_way();
    }
}

/** The charge goes while the range still holds the space's record; after the
 * range has left the list no call of it runs, and the record is the caller's
 * alone. */
void unpin(struct pin *pin)
{
    if (!pin) {
        return;
    }
    charge_drop(pin);
    mmn_unregister(&pin->note);
    pin_drop(pin);
    kfree(pin->frames);
    kfree(pin);
}

int pin_live(const struct pin *pin)
{
    return pin->live != 0;
}

uint32_t pin_count(const struct pin *pin)
{
    return pin->count;
}

uint32_t pin_ram_count(const struct pin *pin)
{
    return pin->ram_pages;
}

uintptr_t pin_phys(const struct pin *pin, uint32_t i)
{
    uintptr_t f;

    if (!pin->live || i >= pin->count) {
        return 0;
    }
    f = ((volatile const uintptr_t *)pin->frames)[i];
    return (f & 1u) ? 0 : f;
}
