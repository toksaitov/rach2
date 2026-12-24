/*
 * pin: page frames held for a device, which GPU drivers, KVM and VFIO use
 * as Linux's pin_user_pages and account_locked_vm. A pin keeps each frame
 * out of the pool whatever mappings go (`frame_pin`), so a device may read
 * and write it by its physical address, and counts its pages against
 * RLIMIT_MEMLOCK in the address space it is charged to, VmPin of
 * /proc/PID/status.
 *
 * A pin of a user range holds the frames a process's pages have, each made
 * the address space's own first, so that a later write by the process
 * reaches the frame the device has; a fork after it gives the child copies
 * of the pinned private pages. A pin of an object's frames holds frames a
 * driver allocated, a buffer's, charged to a process when one is named.
 *
 * A pin goes in one of three ways. `unpin`, by its holder, drops the
 * frames and the charge and frees the record. An unmap of any page of a
 * user range, or the end of the address space a pin is charged to, first
 * calls the holder's `release`, which stops the device's use of the
 * frames, and then drops them and the charge; the record stays the
 * holder's, which `pin_live` then answers 0 for, until its `unpin`. A
 * holder with PIN_KEEP_PAST_END is the exception at the end of the
 * address space: only the charge goes, and the frames and device pages
 * stay the device's until `unpin`. Its range is then off the list, so a
 * later revocation of its device pages is not heard, as Linux's VFIO
 * type1 hears nothing of its PFN mappings. Such a pin also holds each
 * shared mapping of a disk file its range meets, from the pin to `unpin`,
 * so that the file's pages in memory, the frames pinned among them, stay
 * the file's after the last region mapping it goes and a write(2) of the
 * file reaches them, as Linux's pin holds a page cache folio. `unpin` only
 * drops the hold; the mapping's release, which writes back what the
 * process stored in its pages and may sleep, waits for `vm_file_reap`.
 *
 * A pin made with PIN_FOLLOW holds no frame at first and is filled a page
 * at a time (`pin_refill`); every change the range hears, an unmap, a
 * change of protection, a copy-on-write break, a page `madvise` drops, a
 * truncation, lets go of the pages it touches, after the holder's `forget`
 * has seen the last use of their frames end, so that the frames the pin
 * gives are always the ones the address space maps, as Linux's vhost reaches
 * a guest's memory by copies through the owner's tables. Its pages are
 * charged to no one, since each is one the address space maps. The end of
 * the address space takes it back as any other.
 * No call needs the big lock. The holder of a pin makes each of its calls by
 * itself but `pin_phys`, `pin_live` and `pin_count`, which any thread may make
 * beside them; the changes of the address space come on any processor.
 */
#ifndef _PIN_H_
#define _PIN_H_

#include "../lib/kint.h"

struct mm;
struct pin;

/* A flag of `pin_user`: the device writes the pages, which the range must
 * allow, so each is brought in for a write. */
#define PIN_WRITE    0x1u
/* Permit device pages outside the frame allocator, as VFIO's PFN mappings.
 * They count neither in VmPin nor against RLIMIT_MEMLOCK. */
#define PIN_IO       0x2u
/* A pin Linux makes remotely or by get_user_pages' slow path, as VFIO's
 * pin_user_pages_remote: a region mapped without PROT_READ refuses it a
 * read whatever its page, with no fast path to take a present one. */
#define PIN_SLOW     0x4u
/* A long-term pin, as Linux's FOLL_LONGTERM, VFIO's: a write pin of a
 * writable shared mapping of a disk file is refused with -EFAULT, since
 * writeback finds the file's dirty pages by their table entries and would
 * never see a device's stores, as Linux's writable_file_mapping_allowed. */
#define PIN_LONGTERM 0x8u
/* A pin that follows the address space, as above: nothing is pinned by the
 * call, which only checks the range, and each page by `pin_refill`. Not
 * with PIN_IO or PIN_LONGTERM; the holder must have a `forget`. */
#define PIN_FOLLOW   0x10u

/* A flag of `pin_holder`: the end of the address space leaves the pin live,
 * with its frames and its device pages, and drops only the charge, as
 * Linux's VFIO type1, which has no MMU notifier, keeps its pinned pages and
 * its PFN mappings past the process's exit_mm. A process's address space
 * ends before its descriptors close, so a device whose release comes at the
 * close may use them until then. */
#define PIN_KEEP_PAST_END 0x1u

/*
 * The holder of a pin, a record of the driver's that lives as long as the
 * pin: `release` is what it does when the memory manager takes the pin's
 * frames back, called with `owner`, and must stop the device's use of
 * every frame before it returns. It is called once, without the big lock, by
 * an unmap or the end of an address space, perhaps before `pin_user` has
 * returned to the holder, though not before the pin is in `*out`; it must not
 * sleep, and must not unpin or pin. `unpin` waits for it, so that the holder
 * calls `unpin` without a lock that `release` takes. A NULL holder, or a
 * NULL `release`, is told nothing. `flags` is 0 or PIN_KEEP_PAST_END.
 *
 * `forget`, for a pin made with PIN_FOLLOW, is called when `pin_phys` has
 * stopped giving some of the pin's frames, before they go: it returns once
 * every use of a frame `pin_phys` gave before the call has ended, as a
 * reader's lock taken and let go does. It runs under the pin's own spinlock
 * with interrupts off, so it takes spinlocks alone, none of which is held
 * around a call of this header but the three that any thread may make.
 */
struct pin_holder {
    void (*release)(struct pin *pin, void *owner);
    void *owner;
    uint32_t flags;
    void (*forget)(struct pin *pin, void *owner);
};

/**
 * Pin the pages of [addr, addr + len) of `mm`, the range rounded out to
 * whole pages, for a device: each page is brought in as a fault would, for
 * a write with PIN_WRITE, given a frame of the address space's own when it
 * is private and shared with another, and its frame pinned. The pages count
 * in `mm`'s VmPin against the caller's RLIMIT_MEMLOCK (`mem_lock_room`).
 * `holder` is told when an unmap or the end of `mm` takes the pin back;
 * with PIN_KEEP_PAST_END the pin holds the shared mappings of disk files
 * the range meets, as above. May sleep. 0 with the record in `*out`;
 * -EINVAL for an empty or wrapping range; -EFAULT for a page outside user
 * space, in no region, of device memory without PIN_IO, without the access,
 * or of a writable shared mapping of a disk file for a write pin with
 * PIN_LONGTERM; -ENOMEM past RLIMIT_MEMLOCK, as Linux's account_locked_vm
 * answers, or when memory runs out. On an error
 * nothing is pinned. With PIN_IO, device pages outside the frame allocator
 * are also accepted without a RAM pin or charge; a device revocation or
 * protection change takes back a pin that includes such pages. With
 * PIN_SLOW, a read of a region mapped without PROT_READ is -EFAULT even for
 * a present page. With PIN_FOLLOW nothing is brought in, pinned or
 * charged, and only the empty, wrapping or kernel range is refused.
 */
int pin_user(struct mm *mm, uintptr_t addr, uintptr_t len, uint32_t flags,
             const struct pin_holder *holder, struct pin **out);

/**
 * Pin the `count` frames whose physical addresses `frames` gives, which the
 * frame allocator counts, for a device. With `mm` the pages are charged to
 * it as `pin_user`'s are, against the caller's RLIMIT_MEMLOCK, and the end
 * of `mm` takes the pin back, telling `holder`; with NULL they are charged
 * to no one and go only at `unpin`. Does not sleep. 0 with the record in
 * `*out`; -EINVAL for no frames or one the allocator does not count or
 * cannot pin again; -ENOMEM past RLIMIT_MEMLOCK or with no memory for the
 * record. On an error nothing is pinned.
 */
int pin_frames(struct mm *mm, const uintptr_t *frames, uint32_t count,
               const struct pin_holder *holder, struct pin **out);

/**
 * Pin page `i` of `pin`, a pin made with PIN_FOLLOW, again: bring it in as
 * a fault would, for a write when the pin was made with PIN_WRITE, and pin
 * the frame the address space maps there, which `pin_phys` then gives
 * until the next change of the page. May sleep; takes a user's count of the
 * address space for the call, so it may be made from any thread. 0, also
 * for a page already held; -EFAULT for a pin taken back, a page past its
 * end, or a page `pin_user` would refuse, in no region or without the
 * access; -ENOMEM.
 */
int pin_refill(struct pin *pin, uint32_t i);

/** Drop what `pin` still holds, its frames, its charge and its files, and
 * free the record, once no call of its holder's `release` or `forget` runs;
 * NULL is ignored. Does not sleep: a file whose last
 * reference the pin held waits on the list `vm_file_reap` empties, which a
 * holder of PIN_KEEP_PAST_END runs once it no longer uses anything a sleep
 * could let another thread change or free. */
void unpin(struct pin *pin);

/** Whether `pin` still holds its frames: 1 until an unmap or the end of
 * its address space took them back. */
int pin_live(const struct pin *pin);

/** The pages `pin` holds, or held. */
uint32_t pin_count(const struct pin *pin);

/** The physical address of page `i` of `pin`, or 0 past its end, once it
 * is no longer live, or for a page of a PIN_FOLLOW pin it does not hold.
 * Any context; does not sleep. */
uintptr_t pin_phys(const struct pin *pin, uint32_t i);

/**
 * Pin the frames of the pages of [start, end) of `mm`, page-aligned, as
 * `pin_user` says for `flags` (PIN_WRITE and PIN_SLOW), and put their
 * physical addresses in `frames`, one for each page. The part of paging.c
 * that walks the regions and the tables. 0, -EFAULT or -ENOMEM; on an error
 * nothing is pinned.
 */
int paging_pin_range(struct mm *mm, uintptr_t start, uintptr_t end, uint32_t flags,
                     uintptr_t *frames);

/** Whether a pin may take the page of `mm` that holds `addr`, for writing
 * with `write`, as Linux's get_user_pages judges its region: one that
 * allows the access, by its protection and its key, and is no device
 * memory, memfd_secret region or vDSO data page. A read of a region mapped
 * without PROT_READ needs the page present and not the zero page, as
 * Linux's fast path, the one vmsplice's pin takes, takes it while its slow
 * path refuses the region (PIN_SLOW). Takes no page in and does not
 * sleep. */
int paging_pin_allows(struct mm *mm, uintptr_t addr, int write);

/** As paging_pin_range, also accepting device pages outside the frame
 * allocator. On success, `ram_pages` is the number of RAM frames pinned;
 * the remaining entries in `frames` need no frame pin or memory charge. */
int paging_dma_range(struct mm *mm, uintptr_t start, uintptr_t end, uint32_t flags,
                     uintptr_t *frames, uint32_t *ram_pages);

/** The number of RAM pages in `pin`, excluding uncharged device pages. */
uint32_t pin_ram_count(const struct pin *pin);

#endif /* _PIN_H_ */
