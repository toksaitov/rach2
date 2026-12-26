/* pagecache.c: the page cache of pagecache.h, and its build for the host
 * tests. */

#include "pagecache.h"

#ifdef PAGECACHE_HOSTTEST

/*
 * The host tests' build has no frames, page tables or device: each slot
 * points at a static page, mapping does nothing, and the test supplies the
 * backing. The bookkeeping (hash, clock, dirty tracking, eviction order) is
 * what runs. The system stdlib is avoided so it does not redefine kint.h's
 * types.
 */
#define PC_PAGE_SIZE 4096u

static uint8_t pc_host_pages[PC_SLOTS][PC_PAGE_SIZE];

#define KLOG_ERR 3

/** The record a failed writeback leaves has no reader here: the test counts
 * the write it sees fail. */
static void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
}

/** Map nothing: the host tests' pages are not mapped. */
static void pc_platform_map(uintptr_t va, uintptr_t phys, int writable)
{
    (void)va;
    (void)phys;
    (void)writable;
}

/** Unmap nothing. */
static void pc_platform_unmap(uintptr_t va)
{
    (void)va;
}

/** Nothing to exclude: a host test has one thread. The interrupt flags. */
static uint32_t pc_platform_lock(void)
{
    return 0;
}

/** Undo nothing. */
static void pc_platform_unlock(uint32_t flags)
{
    (void)flags;
}

/** Copy the `size` bytes at `from` to `to`, which do not overlap. */
static void pc_copy_bytes(void *to, const void *from, uint32_t size)
{
    uint32_t i;

    for (i = 0; i < size; ++i) {
        ((uint8_t *)to)[i] = ((const uint8_t *)from)[i];
    }
}

/* Whether the caller may sleep, which a row over a model scheduler sets. */
static int pc_host_sleeps;

/** Whether a wait may sleep (`pc_host_sleeps`). */
static int pc_may_sleep(void)
{
    return pc_host_sleeps;
}

/** Nothing to do between two looks at a page: a host test has no other
 * processor that fills one. */
static void pc_platform_relax(void)
{}

#ifndef PAGECACHE_HOST_WAIT
/** Wake nothing: a host test without PAGECACHE_HOST_WAIT has no queue for
 * `pc_wait_release` to sleep on. */
static void pc_platform_released(void)
{}
#endif

/* Linux's defaults for the background threshold and the dirty limit, which
 * the kernel keeps in the buffer cache (bcache.c). */
static int dirty_background_ratio = 10;
static unsigned long dirty_background_bytes;
static int vm_dirty_ratio = 20;
static unsigned long vm_dirty_bytes;

#else

#include "kheap.h"
#include "paging.h"
#include "pressure.h"
#include "../fs/bcache.h"
#include "../klog.h"
#include "../lib/kirq.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../panic.h"
#include "../pci.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/smp.h"
#include "../timer.h"

#define PC_PAGE_SIZE  PAGE_SIZE

/* The window's size when no device memory BAR lies inside it: 512 MiB, the
 * window's whole region in the kernel's layout (cpu.h), and the ceiling on a
 * mounted disk file system, sized for the machine that boots from its own
 * disk, not for a test image. */
#define PC_WINDOW_CAP 0x20000000u

/** Map the frame at `phys` at the window address `va`, writable when
 * `writable` says (`map_kernel_frame`). */
static void pc_platform_map(uintptr_t va, uintptr_t phys, int writable)
{
    map_kernel_frame(va, phys, writable);
}

/** Unmap the window address `va` (`unmap_kernel_frame`). */
static void pc_platform_unmap(uintptr_t va)
{
    unmap_kernel_frame(va);
}

/* The lock over the slots, the hash, the clock and every count and mark below.
 * It is taken with interrupts off, since a window fault comes with them off,
 * and let go for every read, write and flush of the backing, for the failure
 * hook and to take a frame: what a slot has under way then is kept by its pin.
 * Under it only a translation is dropped, a frame freed and a waiter woken. */
static struct spinlock pc_lock = SPINLOCK_INIT_NAMED("pc_lock");

/** Take the cache's lock: the interrupt flags before. */
static uint32_t pc_platform_lock(void)
{
    return spin_lock_irqsave(&pc_lock);
}

/** Let the cache's lock go. */
static void pc_platform_unlock(uint32_t flags)
{
    spin_unlock_irqrestore(&pc_lock, flags);
}

/** Copy the `size` bytes at `from` to `to`, which do not overlap. */
static void pc_copy_bytes(void *to, const void *from, uint32_t size)
{
    k_memcpy(to, from, size);
}

/** Whether a wait may sleep: interrupts on, inside a system call, and the
 * scheduler running, as the disk drivers ask (`ahci_can_sleep`). Asked without
 * the cache's lock. */
static int pc_may_sleep(void)
{
    return kirq_enabled() && proc_in_syscall() && sched_is_enabled();
}

/** Between two looks at a page that another processor fills: answer what the
 * others ask of this one, which may have its interrupts off. */
static void pc_platform_relax(void)
{
    smp_service();
    arch_relax();
}

#endif

/* The kernel sleeps on the release of a pin, and so does a host test built
 * with PAGECACHE_HOST_WAIT over proc/wait_queue.c and a model scheduler. */
#if !defined(PAGECACHE_HOSTTEST) || defined(PAGECACHE_HOST_WAIT)
#include "../proc/wait_queue.h"

/* The syncs that sleep until a pin they passed is let go (`pc_wait_release`).
 * A zeroed queue needs no init. */
static wait_queue_t pc_release_wq;

/** Wake the syncs that wait for a pin to go (`pc_release_wq`). */
static void pc_platform_released(void)
{
    wq_wake_all(&pc_release_wq);
}
#endif

/* One caller's hold of the cache's lock, which the calls it is passed to may
 * let go and take again: the interrupt flags to put back, and whether the
 * caller may sleep, asked before the lock was taken. */
struct pc_hold {
    uint32_t flags;
    int sleeps;
};

/** Take the cache's lock for a caller that let it go. */
static void pc_retake(struct pc_hold *h)
{
    h->flags = pc_platform_lock();
}

/** Take the cache's lock for the caller whose hold is `h`. */
static void pc_enter(struct pc_hold *h)
{
    h->sleeps = pc_may_sleep();
    pc_retake(h);
}

/** Let the cache's lock go. */
static void pc_leave(const struct pc_hold *h)
{
    pc_platform_unlock(h->flags);
}

/* The hash maps a page number to its slot for O(1) lookup. An entry is a
 * slot's index, PC_HASH_EMPTY, or PC_HASH_DELETED for a removed one. */
#define PC_HASH_EMPTY   (-1)
#define PC_HASH_DELETED (-2)

/* One slot of the cache: its backing offset, its frame, and the clock and dirty
 * state, all under `pc_lock`. The bytes of the page are read and stored under
 * it too, but for a fill, a write of the page alone from its frame, and a
 * program of the kernel that reaches the page through the window. `page` is
 * where the backing reads and writes the bytes (the kernel's address of the
 * frame, `phys_to_virt` of it, or a static page on the host); `phys` is the
 * frame to map at the window address, 0 while the slot has none. */
struct pc_entry {
    uint32_t disk_off;
    uintptr_t phys;
    void *page;
    uint8_t valid;    /* the slot holds the page at `disk_off` */
    uint8_t dirty;    /* written since its last writeback */
    uint8_t accessed; /* touched since the clock hand last passed */
    uint8_t pinned;   /* a fill or a writeback is in flight */
    uint8_t filling;  /* a fill of `disk_off`: PC_FILL_POLLS or PC_FILL_SLEEPS */
    uint8_t waited;   /* somebody met it pinned and waits for its release */
    uint8_t mapped;   /* in the window: PC_MAP_READ or PC_MAP_WRITE, 0 for not */
    uint32_t held;    /* stores (`pc_copy_in`) that brought it in and copy next */
    /* The pass whose write of the page failed, 0 for none: that pass's
     * other runs leave it out, and a sync's pass tries it once. */
    uint32_t failed_pass;
};

/* Whether a fill's read may sleep, which says how to wait for its end. */
#define PC_FILL_POLLS  1u
#define PC_FILL_SLEEPS 2u

/* How a fault left the page in the window. The copies map nothing. */
#define PC_MAP_READ  1u
#define PC_MAP_WRITE 2u

/* The tables, which `init_pagecache` makes for the machine's memory, and
 * their entries, 0 before it: `pc_hash_size` is a power of two and at least
 * twice `pc_slot_count`, so the hash always has an empty entry. */
static struct pc_entry *pc_slots;
static int32_t *pc_hash;
static uint32_t pc_slot_count;
static uint32_t pc_hash_size;
static uint32_t pc_tombs; /* PC_HASH_DELETED entries in the hash */

static uint32_t pc_capacity;    /* live slots; the test may shrink this */
static uint32_t pc_clock;       /* clock hand over [0, pc_capacity) */
static uint32_t pc_window_span; /* pre-mapped window bytes */
static uint32_t pc_fs_size;     /* backed size; 0 means no backing */

static pc_read_fn pc_read;
static pc_write_fn pc_write;
static pc_flush_fn pc_flush; /* NULL: each write is on the medium */
/* A completed write or failed flush needs a flush. */
static int pc_flush_pending;
static uint32_t pc_flushing;      /* backing flush calls in flight */
static void (*pc_failed)(int rc); /* told of each failed write or flush, or NULL */
/* The last write or flush error while `pc_failed` is NULL, 0 for none,
 * given to the hook when it is installed: the boot writes the root before
 * the file system that records it exists (`pc_on_failure`). */
static int pc_unclaimed;

static uint32_t pc_reads;
static uint32_t pc_evicts;
static uint32_t pc_writebacks;  /* pages that writebacks which succeeded wrote */
static uint32_t pc_dirty_pages; /* resident pages marked dirty */
/* Who wakes the flusher when a page goes dirty at or past the background
 * threshold (`pc_set_flusher`), or NULL. */
static void (*pc_kick)(void);
static uint32_t pc_pass; /* the last pass given out (`pc_new_pass`) */

/* The pages of a run of more than one, copied one after another for the
 * backing's one write (`pc_writeback`), and whether a writeback has them:
 * a write that sleeps keeps them while another caller writes back, and that
 * one writes its page alone. In the kernel's image, so its bytes are
 * physically contiguous, as a device that is given their addresses needs. */
static uint8_t pc_run_buf[PC_RUN_PAGES * PC_PAGE_SIZE] __attribute__((aligned(4096)));
static int pc_run_busy;
static uint32_t pc_resident_frames; /* slots holding a frame */
static uint32_t pc_freeable;        /* pins let go and pages cleaned */
/* The releases of pins somebody waits for (`waited`), which `pc_sync_wait` and
 * a fill's waiters wait on; it wraps. */
static volatile uint32_t pc_waited_releases;

/* Whether a slot has a frame: on the host every slot has its buffer from
 * the start and `phys` is never set. */
#ifdef PAGECACHE_HOSTTEST
#define PC_HAS_STORAGE(e) ((e)->page != 0)
#else
#define PC_HAS_STORAGE(e) ((e)->phys != 0)
#endif

/**
 * Give slot `e`, which the caller has pinned, a frame if it has none: 1 when it
 * has one, 0 when none can be had or the free frames are the reserve's. The
 * cache's lock, held by `h`, is let go for the allocation, whose reclaim
 * may come back to the cache (`pc_shrink`).
 *
 * A slot's frame comes when the slot is first filled and goes when reclaim
 * takes it, so the cache has what it uses and no more. The frame is of the
 * DMA pool, since a disk's backing may give its address to the device. On
 * the host every slot has its buffer from the start.
 */
static int pc_slot_storage(struct pc_entry *e, struct pc_hold *h)
{
#ifdef PAGECACHE_HOSTTEST
    (void)h;
    return e->page != 0;
#else
    void *frame;

    if (e->phys) {
        return 1;
    }
    pc_leave(h);
    frame = mem_may_take(0) ? alloc_kernel_frame() : NULL;
    pc_retake(h);
    if (!frame) {
        return 0;
    }
    e->phys = virt_to_phys(frame);
    e->page = frame;
    ++pc_resident_frames;
    return 1;
#endif
}

/** Give slot `e`'s frame back, if it has one; on the host, nothing. */
static void pc_slot_release(struct pc_entry *e)
{
#ifdef PAGECACHE_HOSTTEST
    (void)e;
#else
    if (e->phys) {
        free_kernel_frame(e->page);
        e->phys = 0;
        e->page = 0;
        --pc_resident_frames;
    }
#endif
}

/** `bytes` in pages, rounded up, when it is not 0, else `ratio` per cent of
 * the live capacity; at most the capacity and at least one page. The
 * rounding divides first, since the sum would wrap a 32-bit long. */
static uint32_t pc_share(unsigned long bytes, int ratio)
{
    unsigned long want;

    if (bytes) {
        want = bytes / PC_PAGE_SIZE + (bytes % PC_PAGE_SIZE != 0);
    } else {
        want = (unsigned long)(((uint64_t)pc_capacity * (uint32_t)ratio) / 100u);
    }
    if (want > pc_capacity) {
        want = pc_capacity;
    }
    return want ? (uint32_t)want : 1u;
}

/** The dirty limit, past which a writer writes back itself
 * (`pc_balance_dirty`): `vm_dirty_bytes` or `vm_dirty_ratio`, as
 * `pc_share` takes them. */
static uint32_t pc_limit(void)
{
    return pc_share(vm_dirty_bytes, vm_dirty_ratio);
}

/**
 * The dirty pages past which the flusher writes back:
 * `dirty_background_bytes` or `dirty_background_ratio`, as `pc_share` takes
 * them, and half the dirty limit when that is not above it, as in Linux's
 * `domain_dirty_limits`.
 */
static uint32_t pc_background(void)
{
    uint32_t bg = pc_share(dirty_background_bytes, dirty_background_ratio);
    uint32_t limit = pc_limit();

    if (bg >= limit) {
        bg = limit / 2u ? limit / 2u : 1u;
    }
    return bg;
}

/** A pass's number for the marks of its failed writes, never 0. When the
 * count wraps, every mark is cleared, so no old mark matches a new pass. */
static uint32_t pc_new_pass(void)
{
    uint32_t i;

    if (pc_pass == 0xFFFFFFFFu) {
        for (i = 0; i < pc_slot_count; ++i) {
            pc_slots[i].failed_pass = 0;
        }
        pc_pass = 0;
    }
    return ++pc_pass;
}

/** Map the page of `e` at its window address, writable when `writable` says,
 * unless it is so already. */
static void pc_map(struct pc_entry *e, int writable)
{
    uint8_t want = writable ? PC_MAP_WRITE : PC_MAP_READ;

    if (e->mapped != want) {
        pc_platform_map(PCWIN_BASE + e->disk_off, e->phys, writable);
        e->mapped = want;
    }
}

/** Take the page of `e` out of the window, if a fault mapped it. */
static void pc_unmap(struct pc_entry *e)
{
    if (e->mapped) {
        pc_platform_unmap(PCWIN_BASE + e->disk_off);
        e->mapped = 0;
    }
}

/** Mark the page of `e` dirty and count it; a page that goes dirty at or
 * past the background threshold wakes the flusher. Interrupts may be off. */
static void pc_mark_dirty(struct pc_entry *e)
{
    if (e->dirty) {
        return;
    }
    e->dirty = 1;
    ++pc_dirty_pages;
    if (pc_kick && pc_dirty_pages >= pc_background()) {
        pc_kick();
    }
}

/** Clear the dirty mark of `e`, and its count. */
static void pc_mark_clean(struct pc_entry *e)
{
    if (e->dirty) {
        e->dirty = 0;
        --pc_dirty_pages;
        ++pc_freeable;
    }
}

/** The page number of the backing offset `disk_off`, the hash's key. */
static uint32_t pc_page_of(uint32_t disk_off)
{
    return disk_off / PC_PAGE_SIZE;
}

/** Whether the hash leads to slot `e`: it holds a page, or one is being read
 * into it. */
static int pc_hashed(const struct pc_entry *e)
{
    return e->valid || e->filling;
}

/**
 * Rebuild the lookup hash from the slots it leads to (`pc_hashed`), clearing
 * every tombstone.
 * The table has more entries than there are slots, so an empty one is
 * found within the table's length.
 */
static void pc_hash_rebuild(void)
{
    uint32_t i;

    for (i = 0; i < pc_hash_size; ++i) {
        pc_hash[i] = PC_HASH_EMPTY;
    }
    pc_tombs = 0;

    for (i = 0; i < pc_slot_count; ++i) {
        if (pc_hashed(&pc_slots[i])) {
            uint32_t h = pc_page_of(pc_slots[i].disk_off) & (pc_hash_size - 1u);
            uint32_t probes = 0;

            while (pc_hash[h] != PC_HASH_EMPTY) {
                h = (h + 1u) & (pc_hash_size - 1u);
                if (++probes == pc_hash_size) {
                    k_panic("pagecache: the hash table has no empty entry");
                }
            }
            pc_hash[h] = (int32_t)i;
        }
    }
}

/**
 * The slot that caches `disk_off`'s page or is being filled with it, or -1 on a
 * miss.
 */
static int32_t pc_hash_find(uint32_t disk_off)
{
    uint32_t page = pc_page_of(disk_off);
    uint32_t h = page & (pc_hash_size - 1u);
    uint32_t probes = 0;

    while (pc_hash[h] != PC_HASH_EMPTY && probes < pc_hash_size) {
        int32_t s = pc_hash[h];
        if (s >= 0 && pc_hashed(&pc_slots[s]) && pc_page_of(pc_slots[s].disk_off) == page) {
            return s;
        }
        h = (h + 1u) & (pc_hash_size - 1u);
        ++probes;
    }

    return -1;
}

/**
 * Insert `slot` under `disk_off`'s page. The key must be absent (callers
 * insert only after a miss), so the first empty or tombstoned bucket takes
 * it.
 */
static void pc_hash_insert(uint32_t disk_off, uint32_t slot)
{
    uint32_t h = pc_page_of(disk_off) & (pc_hash_size - 1u);

    while (pc_hash[h] >= 0) {
        h = (h + 1u) & (pc_hash_size - 1u);
    }
    if (pc_hash[h] == PC_HASH_DELETED && pc_tombs > 0) {
        --pc_tombs;
    }
    pc_hash[h] = (int32_t)slot;
}

/**
 * Remove `disk_off`'s page from the hash, leaving a tombstone. The table is
 * rebuilt once tombstones pass half the slot count, so probe chains stay
 * short and an insert always finds a bucket.
 */
static void pc_hash_remove(uint32_t disk_off)
{
    uint32_t page = pc_page_of(disk_off);
    uint32_t h = page & (pc_hash_size - 1u);
    uint32_t probes = 0;

    while (pc_hash[h] != PC_HASH_EMPTY && probes < pc_hash_size) {
        int32_t s = pc_hash[h];
        if (s >= 0 && pc_page_of(pc_slots[s].disk_off) == page) {
            pc_hash[h] = PC_HASH_DELETED;
            ++pc_tombs;
            if (pc_tombs >= pc_slot_count / 2u + 1u) {
                pc_hash_rebuild();
            }
            return;
        }
        h = (h + 1u) & (pc_hash_size - 1u);
        ++probes;
    }
}

/**
 * Let go of the pin of `e`. When somebody met the slot pinned and waits, a
 * sync, a caller that wants the page being read into it or one that found no
 * slot, the release is counted and the waiters are woken (`pc_wait_release`);
 * other releases wake nobody.
 */
static void pc_unpin(struct pc_entry *e)
{
    e->pinned = 0;
    ++pc_freeable;
    if (e->waited) {
        e->waited = 0;
        ++pc_waited_releases;
        pc_platform_released();
    }
}

/** Tell the failure hook of `rc`, the error of a write or a flush, or keep it
 * for the hook to come (`pc_on_failure`). Without the cache's lock. */
static void pc_tell_failure(int rc)
{
    void (*failed)(int);
    uint32_t flags = pc_platform_lock();

    failed = pc_failed;
    if (!failed) {
        pc_unclaimed = rc;
    }
    pc_platform_unlock(flags);
    if (failed) {
        failed(rc);
    }
}

/**
 * Gather the run `pc_writeback` writes for the dirty page of `e`: the page
 * and the resident pages next to it on the backing, back and forth, while
 * each is dirty, not pinned and not one whose write failed in `pass`,
 * PC_RUN_PAGES at most. `run` gets them in the backing's order; returns how
 * many.
 */
static uint32_t pc_gather(struct pc_entry *e, struct pc_entry **run, uint32_t pass)
{
    struct pc_entry *before[PC_RUN_PAGES];
    uint32_t back = 0, n = 0, off;
    int32_t s;

    for (off = e->disk_off; off >= PC_PAGE_SIZE && back + 1u < PC_RUN_PAGES;) {
        off -= PC_PAGE_SIZE;
        s = pc_hash_find(off);
        if (s < 0 || !pc_slots[s].dirty || pc_slots[s].pinned || pc_slots[s].failed_pass == pass) {
            break;
        }
        before[back++] = &pc_slots[s];
    }
    while (back > 0) {
        run[n++] = before[--back];
    }
    run[n++] = e;
    for (off = e->disk_off + PC_PAGE_SIZE; off < pc_fs_size && n < PC_RUN_PAGES;
         off += PC_PAGE_SIZE) {
        s = pc_hash_find(off);
        if (s < 0 || !pc_slots[s].dirty || pc_slots[s].pinned || pc_slots[s].failed_pass == pass) {
            break;
        }
        run[n++] = &pc_slots[s];
    }
    return n;
}

/**
 * Write the resident page of `e` back if it is dirty, with the slot pinned
 * meanwhile: the pages written, 0 when it is clean, or -1 when the slot is
 * pinned or the write fails, which leaves the page dirty.
 *
 * The dirty pages beside it on the backing go in the same write, up to
 * PC_RUN_PAGES (`pc_gather`), as Linux's writeback puts a file's contiguous
 * dirty pages in one bio (mm/page-writeback.c, `write_cache_pages`). The
 * backing may split the run into several commands. The write can leave
 * the run in the disk's cache for `pc_sync` to flush. A run of more than one
 * page is copied into `pc_run_buf` while no other writeback has it, and a
 * page alone is written from its frame.
 *
 * The caller holds the cache's lock by `h`. The pins are taken, the
 * marks cleared and the run copied in one hold of it, and it is let go for the
 * write, which may sleep with the pins held. The pins are tested before the
 * dirty marks, since a write in flight clears the mark for its length.
 *
 * A page that the window shows is mapped read-only and its mark cleared before
 * it is copied and written, so a store meanwhile, by a fault or a copy, marks
 * the page dirty again, and a successful write leaves that mark set. A write
 * that fails leaves every page of the run dirty and marked as failed in `pass`,
 * the caller's from `pc_new_pass`, and the hook is told before the pins go, so
 * that whoever waited for the write finds its failure recorded.
 */
static int32_t pc_writeback(struct pc_entry *e, uint32_t pass, struct pc_hold *h)
{
    struct pc_entry *run[PC_RUN_PAGES];
    const void *from;
    uint32_t n = 1, i, at;
    int rc, copied = 0;

    if (e->pinned) {
        return -1;
    }
    if (!e->dirty) {
        return 0;
    }
    if (pc_run_busy) {
        run[0] = e;
    } else {
        n = pc_gather(e, run, pass);
    }
    for (i = 0; i < n; ++i) {
        run[i]->pinned = 1;
        if (run[i]->mapped) {
            pc_map(run[i], 0);
        }
        pc_mark_clean(run[i]);
    }
    from = e->page;
    if (n > 1) {
        pc_run_busy = 1;
        copied = 1;
        for (i = 0; i < n; ++i) {
            pc_copy_bytes(pc_run_buf + i * PC_PAGE_SIZE, run[i]->page, PC_PAGE_SIZE);
        }
        from = pc_run_buf;
    }
    at = run[0]->disk_off;
    pc_leave(h);
    rc = pc_write(at, from, n);
    if (rc != 0) {
        klog(KLOG_ERR, "pagecache",
             "writeback failed at disk offset 0x%X, %u page(s); the pages stay dirty", at, n);
        pc_tell_failure(rc);
    }
    pc_retake(h);
    pc_flush_pending = 1; /* a failed write may also have cached some sectors */
    if (copied) {
        pc_run_busy = 0;
    }
    if (rc != 0) {
        for (i = 0; i < n; ++i) {
            if (!run[i]->dirty) {
                run[i]->dirty = 1;
                ++pc_dirty_pages;
            }
            run[i]->failed_pass = pass;
        }
    } else {
        pc_writebacks += n;
        for (i = 0; i < n; ++i) {
            run[i]->failed_pass = 0;
        }
    }
    for (i = 0; i < n; ++i) {
        pc_unpin(run[i]);
    }
    return rc != 0 ? -1 : (int32_t)n;
}

/**
 * Write back the page of `slot` if it is dirty, as `pc_writeback` does in
 * `pass`, and then unmap it and empty the slot, which keeps its frame.
 * Returns 0 when the slot is emptied or was empty, and -1, with the page
 * kept, when the slot is pinned or held for a store (`pc_copy_in`), the
 * writeback fails, or a store dirtied the page again or came to hold it during
 * the write. The cache's lock, held by `h`, is let go for the write.
 *
 * The slot is emptied before its hash entry is removed, since the removal
 * may rebuild the hash from the valid slots.
 */
static int pc_evict(uint32_t slot, uint32_t pass, struct pc_hold *h)
{
    struct pc_entry *e = &pc_slots[slot];

    if (!e->valid) {
        return 0;
    }
    if (e->held || pc_writeback(e, pass, h) < 0 || e->dirty || e->held) {
        return -1;
    }
    pc_unmap(e);
    e->valid = 0;
    pc_hash_remove(e->disk_off);
    ++pc_evicts;

    return 0;
}

/** Mark that somebody waits for the pin of `e` to go, and return the count that
 * its release moves (`pc_wait_release`). */
static uint32_t pc_await(struct pc_entry *e)
{
    e->waited = 1;
    return pc_waited_releases;
}

/** Sleep, with the cache's lock let go, until the count of awaited releases
 * moves from `seen`: 0, or -1 at once for a caller that may not sleep. */
static int pc_sleep_release(uint32_t seen, struct pc_hold *h)
{
    if (!h->sleeps) {
        return -1;
    }
    pc_leave(h);
#if !defined(PAGECACHE_HOSTTEST) || defined(PAGECACHE_HOST_WAIT)
    pc_wait_release(seen);
#else
    (void)seen;
#endif
    pc_retake(h);
    return 0;
}

/** Wait for the release of a pinned slot, one of the live capacity, whose
 * holder may leave it empty or its page clean: 0 once one was let go, at once
 * when none is pinned any more, or -1 for a caller that may not sleep. */
static int pc_await_slot(struct pc_hold *h)
{
    uint32_t i, seen = 0;
    int pinned = 0;

    for (i = 0; i < pc_capacity; ++i) {
        if (pc_slots[i].pinned) {
            seen = pc_await(&pc_slots[i]);
            pinned = 1;
        }
    }
    return pinned ? pc_sleep_release(seen, h) : 0;
}

/**
 * The clock's victim, emptied, with the page it had written back first if need
 * be: its index, or -1 when none could be emptied, with `*pinned` saying
 * whether a slot was passed for its pin. The clock passes a slot reclaim
 * emptied of its frame, and a victim whose writeback fails is left dirty and
 * passed, so a clean victim is still found. The cache's lock, held by `h`, is
 * let go for a write.
 *
 * The clock's first two sweeps pass dirty pages, the first clearing the marks
 * of use, so that a clean page not used since is taken before any dirty one,
 * and a dirty one only when the sweeps found none: the caller waits for the
 * disk's write, and a fault polls for it with interrupts off, as Linux's direct
 * reclaim leaves dirty file pages to the flusher (mm/vmscan.c,
 * `shrink_folio_list`). The flusher keeps the dirty pages near the background
 * threshold (`pc_write_background`), and a writer keeps them under the dirty
 * limit (`pc_balance_dirty`).
 */
static int32_t pc_clock_victim(int *pinned, struct pc_hold *h)
{
    uint32_t scanned, pass = 0;

    *pinned = 0;
    for (scanned = 0; scanned < pc_capacity * 4u; ++scanned) {
        uint32_t v = pc_clock;

        pc_clock = (pc_clock + 1u) % pc_capacity;
        if (pc_slots[v].pinned) {
            *pinned = 1;
            continue;
        }
        if (!PC_HAS_STORAGE(&pc_slots[v])) {
            continue;
        }
        if (pc_slots[v].accessed) {
            pc_slots[v].accessed = 0;
            continue;
        }
        if (pc_slots[v].dirty && scanned < pc_capacity * 2u) {
            continue;
        }
        if (pc_slots[v].dirty && pass == 0) {
            pass = pc_new_pass();
        }
        if (pc_evict(v, pass, h) == 0) {
            return (int32_t)v;
        }
    }
    return -1;
}

/**
 * A slot to fill, empty, with a frame, and pinned for the caller, never one
 * that was pinned: an empty slot within the live capacity that has a frame,
 * else one a frame can be had for, else the clock's victim (`pc_clock_victim`).
 * When no frame can be had, a resident page gives way. -1 only when no victim
 * could be emptied; while others have every slot pinned the caller waits for
 * one, if it may sleep. The cache's lock, held by `h`, may be let go, so that
 * the caller looks again for the page it wants.
 */
static int32_t pc_get_slot(struct pc_hold *h)
{
    int32_t slot, empty = -1;
    uint32_t i;
    int pinned;

    for (i = 0; i < pc_capacity; ++i) {
        if (pc_slots[i].valid || pc_slots[i].pinned) {
            continue;
        }
        if (PC_HAS_STORAGE(&pc_slots[i])) {
            pc_slots[i].pinned = 1;
            return (int32_t)i;
        }
        if (empty < 0) {
            empty = (int32_t)i;
        }
    }
    if (empty >= 0) {
        pc_slots[empty].pinned = 1;
        if (pc_slot_storage(&pc_slots[empty], h)) {
            return empty;
        }
        pc_unpin(&pc_slots[empty]);
    }
    do {
        slot = pc_clock_victim(&pinned, h);
        if (slot >= 0) {
            pc_slots[slot].pinned = 1;
            return slot;
        }
    } while (pinned && pc_await_slot(h) == 0);
    return -1;
}

/**
 * Wait for the end of the fill of `e`, with the cache's lock, held by
 * `h`, let go meanwhile: 0, for the caller to look for its page again. A
 * caller that may sleep sleeps. One that may not, a window fault above all,
 * looks again after a moment when the fill polls for its read, since it then
 * ends on its own processor, and is -1 when the fill sleeps, since it may need
 * this one.
 */
static int pc_await_fill(struct pc_entry *e, struct pc_hold *h)
{
    int polls = e->filling == PC_FILL_POLLS;

    if (pc_sleep_release(pc_await(e), h) == 0) {
        return 0;
    }
    if (!polls) {
        return -1;
    }
    pc_leave(h);
    pc_platform_relax();
    pc_retake(h);
    return 0;
}

/**
 * Read the page at `disk_off` into the slot `e`, empty and pinned by the
 * caller, and let the pin go: 0, or -1 when the read fails, which leaves the
 * slot empty. The hash leads to the slot from the start, so that whoever wants
 * the page meanwhile waits for this read and starts none (`pc_await_fill`). The
 * cache's lock, held by `h`, is let go for the read.
 */
static int pc_fill(struct pc_entry *e, uint32_t disk_off, struct pc_hold *h)
{
    int rc;

    e->disk_off = disk_off;
    e->filling = h->sleeps ? PC_FILL_SLEEPS : PC_FILL_POLLS;
    pc_hash_insert(disk_off, (uint32_t)(e - pc_slots));
    pc_leave(h);
    rc = pc_read(disk_off, e->page);
    pc_retake(h);
    e->filling = 0;
    if (rc != 0) {
        pc_hash_remove(disk_off);
        pc_unpin(e);
        return -1;
    }
    e->valid = 1;
    e->dirty = 0;
    e->accessed = 1;
    e->failed_pass = 0;
    pc_unpin(e);
    ++pc_reads;
    return 0;
}

/**
 * Bring the page at `disk_off`, page-aligned and inside the backed size, into
 * a slot: the slot's index, or -1 when no slot can be had or the read fails,
 * which leaves nothing resident. The caller holds the cache's lock by
 * `h`, and holds it again at the return, the page resident; it is let go
 * for a read, for a write of the page that gives way and for a wait for
 * another's read of this page.
 */
static int32_t pc_bring(uint32_t disk_off, struct pc_hold *h)
{
    int32_t slot;

    for (;;) {
        slot = pc_hash_find(disk_off);
        if (slot >= 0 && pc_slots[slot].filling) {
            if (pc_await_fill(&pc_slots[slot], h) != 0) {
                return -1;
            }
            continue;
        }
        if (slot >= 0) {
            pc_slots[slot].accessed = 1;
            return slot;
        }
        slot = pc_get_slot(h);
        if (slot < 0) {
            return -1;
        }
        if (pc_hash_find(disk_off) >= 0) {
            pc_unpin(&pc_slots[slot]); /* another brought the page meanwhile */
            continue;
        }
        return pc_fill(&pc_slots[slot], disk_off, h) == 0 ? slot : -1;
    }
}

int pc_fault(uintptr_t fault_address, int write)
{
    uintptr_t page_va = fault_address & ~(uintptr_t)(PC_PAGE_SIZE - 1u);
    struct pc_hold h;
    int32_t slot;

    if (!pc_read || page_va < PCWIN_BASE) {
        return 0;
    }
    if (page_va - PCWIN_BASE >= pc_fs_size) {
        return 0;
    }
    pc_enter(&h);
    slot = pc_bring((uint32_t)(page_va - PCWIN_BASE), &h);
    if (slot >= 0) {
        if (write) {
            pc_mark_dirty(&pc_slots[slot]);
        }
        pc_map(&pc_slots[slot], write || pc_slots[slot].mapped == PC_MAP_WRITE);
    }
    pc_leave(&h);
    return slot >= 0;
}

/** Pages a store holds at once (`pc_copy_in`): a field that crosses an edge. */
#define PC_COPY_HOLD 2u

/**
 * Copy `size` bytes at byte `off` of the backing, in pieces, through the
 * slots that hold them (`pc_bring`): into `to` for a read, or out of `from`
 * into the slots' frames, marked dirty, for a write; the other is NULL. Each
 * piece is brought in first and then copied in one hold of the cache's lock. A
 * read goes a page at a time, so that it needs one slot, as a fault does. A
 * write's piece is at most PC_COPY_HOLD pages, every one brought in, held so
 * that nobody takes one for the next, before it copies a byte, so that a page
 * that cannot be read or given a slot leaves the piece as it was. Returns 0,
 * or -1 with no backing, for a range past the backed size, or when a page
 * cannot be read or given a slot; the pieces before it are copied.
 */
static int pc_copy(uint32_t off, uint8_t *to, const uint8_t *from, uint32_t size,
                   int (*halted)(void))
{
    if (!pc_read || off > pc_fs_size || size > pc_fs_size - off) {
        return -1;
    }
    while (size != 0) {
        uint32_t first = off & ~(PC_PAGE_SIZE - 1u);
        uint32_t span = (from ? PC_COPY_HOLD : 1u) * PC_PAGE_SIZE - (off - first);
        uint32_t n = span < size ? span : size;
        uint32_t pages = (off - first + n + PC_PAGE_SIZE - 1u) / PC_PAGE_SIZE;
        int32_t slots[PC_COPY_HOLD];
        uint32_t k, got, at;
        struct pc_hold h;

        pc_enter(&h);
        for (got = 0; got < pages; ++got) {
            slots[got] = pc_bring(first + got * PC_PAGE_SIZE, &h);
            if (slots[got] < 0) {
                break;
            }
            pc_slots[slots[got]].held++;
        }
        for (k = 0; k < got; ++k) {
            pc_slots[slots[k]].held--;
        }
        if (got < pages || (halted && halted())) {
            pc_leave(&h);
            return -1;
        }
        at = off - first;
        for (k = 0; k < pages; ++k) {
            uint8_t *frame = (uint8_t *)pc_slots[slots[k]].page + at;
            uint32_t m = PC_PAGE_SIZE - at < n ? PC_PAGE_SIZE - at : n;

            if (from) {
                pc_mark_dirty(&pc_slots[slots[k]]);
                pc_copy_bytes(frame, from, m);
                from += m;
            } else {
                pc_copy_bytes(to, frame, m);
                to += m;
            }
            off += m;
            size -= m;
            n -= m;
            at = 0;
        }
        pc_leave(&h);
    }
    return 0;
}

int pc_copy_out(uint32_t off, void *buf, uint32_t size)
{
    return pc_copy(off, (uint8_t *)buf, 0, size, 0);
}

int pc_copy_in(uint32_t off, const void *buf, uint32_t size)
{
    return pc_copy(off, 0, (const uint8_t *)buf, size, 0);
}

/** Check the backing's halt after fetching the pages and before copying. */
int pc_copy_in_checked(uint32_t off, const void *buf, uint32_t size, int (*halted)(void))
{
    return pc_copy(off, 0, (const uint8_t *)buf, size, halted);
}

uint32_t pc_changes(void)
{
    return pc_freeable + pc_resident_frames;
}

uint32_t pc_shrink(uint32_t want, int can_write, uint32_t *written)
{
    struct pc_hold h;
    uint32_t got = 0, id;
    int pass;

    pc_enter(&h);
    id = pc_new_pass();
    for (pass = 0; pass < (can_write ? 2 : 1) && got < want; ++pass) {
        uint32_t i;

        for (i = 0; i < pc_slot_count && got < want; ++i) {
            struct pc_entry *e = &pc_slots[i];

            if (!PC_HAS_STORAGE(e) || e->pinned) {
                continue;
            }
            if (e->valid && (pass == 0 ? e->dirty : 0)) {
                continue;
            }
            if (e->valid && e->dirty) {
                ++(*written);
            }
            if (e->valid && pc_evict(i, id, &h) != 0) {
                continue;
            }
            pc_slot_release(e);
            ++got;
        }
    }
    pc_leave(&h);
    return got;
}

uint32_t pc_resident(void)
{
    return pc_resident_frames;
}

uint32_t pc_releases(void)
{
    return pc_waited_releases;
}

#if !defined(PAGECACHE_HOSTTEST) || defined(PAGECACHE_HOST_WAIT)
/** The condition of `pc_wait_release`: a release has been counted since the
 * count `*arg` was read. */
static int pc_released_since(void *arg)
{
    return pc_waited_releases != *(const uint32_t *)arg;
}

/** A release is counted before its wake, and the waiter is on the queue
 * and blocked before it reads the count, so no wake is lost. */
void pc_wait_release(uint32_t seen)
{
    (void)wq_wait_event_nointr(&pc_release_wq, pc_released_since, &seen);
}
#endif

#ifndef PAGECACHE_HOSTTEST
/** A wait for a release that ends: the count read before it, and the tick of
 * its end. */
struct pc_release_wait {
    uint32_t seen;
    uint64_t until;
};

/** The condition of `pc_wait_release_until`. */
static int pc_released_or_late(void *arg)
{
    const struct pc_release_wait *w = (const struct pc_release_wait *)arg;

    return pc_waited_releases != w->seen || tick_count() >= w->until;
}

int pc_wait_release_until(uint32_t seen, uint64_t until)
{
    struct pc_release_wait w;

    w.seen = seen;
    w.until = until;
    current_proc->wakeup_tick = until;
    (void)wq_wait_event_nointr(&pc_release_wq, pc_released_or_late, &w);
    current_proc->wakeup_tick = 0;
    return tick_count() < until ? 0 : -1;
}
#endif

int pc_dirty_level(void)
{
    if (pc_dirty_pages >= pc_limit()) {
        return 2;
    }
    return pc_dirty_pages >= pc_background() ? 1 : 0;
}

int pc_backed(void)
{
    return pc_read != NULL;
}

uint32_t pc_dirty_count(void)
{
    return pc_dirty_pages;
}

void pc_set_flusher(void (*kick)(void))
{
    pc_kick = kick;
}

/**
 * Write runs back until the dirty pages are fewer than `target`: each dirty
 * page that is not pinned and whose run has not failed in this pass starts
 * a run (`pc_writeback`), which may sleep; a page that goes dirty behind
 * the walk waits for the next pass. Returns the pages written.
 */
static uint32_t pc_write_down(uint32_t target)
{
    struct pc_hold h;
    uint32_t i, written = 0, pass;
    int32_t wrote;

    pc_enter(&h);
    pass = pc_new_pass();
    for (i = 0; i < pc_slot_count && pc_dirty_pages >= target; ++i) {
        struct pc_entry *e = &pc_slots[i];

        if (!e->valid || !e->dirty || e->pinned || e->failed_pass == pass) {
            continue;
        }
        wrote = pc_writeback(e, pass, &h);
        written += wrote > 0 ? (uint32_t)wrote : 0;
    }
    pc_leave(&h);
    return written;
}

uint32_t pc_write_background(void)
{
    return pc_write_down(pc_background());
}

/** Linux's writer waits past the limit until the flusher brings the dirty
 * pages under the midpoint of the threshold and the limit
 * (`dirty_freerun_ceiling`); here the writer writes the runs itself, since
 * the flusher may not run while it holds the processor. */
uint32_t pc_balance_dirty(void)
{
    uint32_t limit = pc_limit();

    if (pc_dirty_pages < limit) {
        return 0;
    }
    return pc_write_down((pc_background() + limit) / 2u);
}

/**
 * Flush the backing if a write may still be in its cache. Clear the pending
 * mark at the start, so a write that ends during the flush sets it for a later
 * pass. Each overlapping caller issues its own flush, since the one in flight
 * may fail. The caller does not hold the cache's lock. Returns 0, or -1 on
 * failure, which restores the mark and tells the failure hook without changing
 * the pages' dirty marks.
 */
static int pc_flush_backing(void)
{
    uint32_t flags = pc_platform_lock();
    int rc;

    if (!pc_flush || (!pc_flush_pending && !pc_flushing)) {
        pc_platform_unlock(flags);
        return 0;
    }
    pc_flush_pending = 0;
    ++pc_flushing;
    pc_platform_unlock(flags);
    rc = pc_flush();
    flags = pc_platform_lock();
    --pc_flushing;
    if (rc != 0) {
        pc_flush_pending = 1;
    }
    pc_platform_unlock(flags);
    if (rc != 0) {
        klog(KLOG_ERR, "pagecache", "flush failed (%d); the writes before it may be lost", rc);
        pc_tell_failure(rc);
        return -1;
    }
    return 0;
}

/**
 * Busy slots and failed writes are reported apart, so that a competing sync
 * can wait for the writes in flight without trying a failed write again for
 * ever. A failure does not stop the walk over the other slots. A busy slot
 * is marked `waited`, so that its release wakes the caller's wait.
 *
 * A pass tries each dirty page once: a page whose run failed in this pass
 * is passed when its own slot comes, since a run's pages lie in any slots,
 * and a mark another pass left, which may run meanwhile, is not this
 * pass's, so the page is written again and a failure is this pass's too.
 */
int pc_sync(void)
{
    struct pc_hold h;
    uint32_t i, pass;
    int result = 0;

    pc_enter(&h);
    pass = pc_new_pass();
    for (i = 0; i < pc_slot_count; ++i) {
        struct pc_entry *e = &pc_slots[i];
        if (!e->valid || e->failed_pass == pass) {
            continue;
        }
        if (e->pinned) {
            (void)pc_await(e);
            result |= PC_SYNC_BUSY;
        } else if (pc_writeback(e, pass, &h) < 0) {
            result |= PC_SYNC_FAILED;
        }
    }
    pc_leave(&h);
    if (pc_flush_backing() != 0) {
        result |= PC_SYNC_FAILED;
    }
    return result;
}

void pc_on_failure(void (*failed)(int rc))
{
    uint32_t flags = pc_platform_lock();
    int unclaimed = failed ? pc_unclaimed : 0;

    pc_failed = failed;
    if (failed) {
        pc_unclaimed = 0;
    }
    pc_platform_unlock(flags);
    if (unclaimed != 0) {
        failed(unclaimed);
    }
}

/** The size is clamped to the window before it is rounded up to a page, so
 * that the rounding cannot overflow; the window's span is page-aligned, so
 * the rounded size never passes it. The window maps whole pages, so the
 * file system's last partial page is a full page there. */
void pc_set_backing(pc_read_fn read, pc_write_fn write, pc_flush_fn flush, uint32_t fs_size)
{
    uint32_t i, flags = pc_platform_lock();

    for (i = 0; i < pc_slot_count; ++i) {
        if (pc_slots[i].valid) {
            pc_unmap(&pc_slots[i]);
            pc_slots[i].valid = 0;
            pc_slots[i].dirty = 0;
            pc_slots[i].accessed = 0;
            pc_slots[i].failed_pass = 0;
        }
    }
    pc_hash_rebuild();
    pc_clock = 0;
    pc_dirty_pages = 0;

    pc_read = read;
    pc_write = write;
    pc_flush = flush;
    pc_flush_pending = 0;
    pc_unclaimed = 0;
    if (fs_size > pc_window_span) {
        fs_size = pc_window_span;
    }
    pc_fs_size = (fs_size + (PC_PAGE_SIZE - 1u)) & ~(PC_PAGE_SIZE - 1u);
    pc_platform_unlock(flags);
}

int pc_set_capacity(uint32_t slots)
{
    struct pc_hold h;
    uint32_t i, pass, stuck = 0;
    int rc = 0;

    pc_enter(&h);
    pass = pc_new_pass();
    if (slots < 1u) {
        slots = 1u;
    }
    if (slots > pc_slot_count) {
        slots = pc_slot_count;
    }
    for (i = slots; i < pc_slot_count; ++i) {
        if (pc_slots[i].valid && pc_evict(i, pass, &h) != 0) {
            stuck = i + 1;
            rc = -1;
        }
    }
    if (stuck > slots) {
        slots = stuck;
    }
    pc_capacity = slots;
    pc_clock = 0;
    pc_leave(&h);
    return rc;
}

uint32_t pc_window_size(void)
{
    return pc_window_span;
}

uint32_t pc_stat_reads(void)
{
    return pc_reads;
}

uint32_t pc_stat_evictions(void)
{
    return pc_evicts;
}

uint32_t pc_stat_writebacks(void)
{
    return pc_writebacks;
}

/**
 * The slots of a machine whose caches' target is `target` frames and whose
 * DMA pool has `pool`: the target, but half the pool at most, so that the
 * drivers always find the other half, and 1 to PC_SLOTS.
 */
static uint32_t pc_slots_for(size_t target, size_t pool)
{
    size_t slots = target < pool / 2u ? target : pool / 2u;

    if (slots > PC_SLOTS) {
        slots = PC_SLOTS;
    }
    return slots ? (uint32_t)slots : 1u;
}

#ifdef PAGECACHE_HOSTTEST

static struct pc_entry pc_host_slots[PC_SLOTS];
static int32_t pc_host_hash[PC_SLOTS * 2u];

/** The host tests' window is 256 MiB, and the tables are static, with
 * PC_SLOTS slots, each with its static page. */
void init_pagecache(void)
{
    uint32_t i;

    pc_window_span = 0x10000000u;
    pc_slots = pc_host_slots;
    pc_hash = pc_host_hash;
    pc_slot_count = pc_slots_for(PC_SLOTS, PC_SLOTS * 2u);
    pc_hash_size = PC_SLOTS * 2u;
    for (i = 0; i < pc_slot_count; ++i) {
        pc_slots[i].phys = 0;
        pc_slots[i].page = pc_host_pages[i];
        pc_slots[i].valid = 0;
        pc_slots[i].dirty = 0;
        pc_slots[i].accessed = 0;
        pc_slots[i].pinned = 0;
        pc_slots[i].filling = 0;
        pc_slots[i].mapped = 0;
        pc_slots[i].waited = 0;
        pc_slots[i].held = 0;
        pc_slots[i].failed_pass = 0;
    }
    pc_capacity = pc_slot_count;
    pc_clock = 0;
    pc_reads = pc_evicts = pc_writebacks = 0;
    pc_dirty_pages = 0;
    pc_hash_rebuild();
}

/** Host-test accessor: the bytes cached for `disk_off`, or NULL on a miss. */
void *pc_test_page(uint32_t disk_off)
{
    int32_t s = pc_hash_find(disk_off & ~(PC_PAGE_SIZE - 1u));
    return (s >= 0) ? pc_slots[s].page : 0;
}

#else

/**
 * Sizes the window from PCWIN_BASE to the lowest device memory BAR whose
 * physical address lies in it, capped at PC_WINDOW_CAP.
 *
 * Reads every function the drivers' searches find (`pci_nth`, bus 0 and
 * each bus behind a bridge), so a BAR behind a bridge counts too. A
 * BAR's physical address and the window's virtual ones do not meet:
 * `map_mmio` maps a BAR into the kernel's MMIO region, whatever its physical
 * address. The comparison is made in 64 bits, a 64-bit BAR's high dword
 * included, so it means the same on either architecture; on x86-64 the
 * window lies above any physical address and is always the cap.
 *
 * The limit is rounded down to a page: a BAR's base need only be 16-byte
 * aligned, but the window's span must be page-aligned, so that a file
 * system's size rounded up to a page never passes it.
 */
static uint32_t pc_probe_window_size(void)
{
    uint64_t limit = (uint64_t)PCWIN_BASE + PC_WINDOW_CAP;
    pci_device_t d;
    int i;

    for (i = 0; pci_nth(i, &d); ++i) {
        uint8_t bari;
        for (bari = 0; bari < 6; ++bari) {
            uint32_t bar = d.bar[bari];
            uint64_t base;
            if (!pci_bar_is_memory(bar)) {
                continue;
            }
            base = pci_bar_address(bar);
            if (pci_bar_is_64bit(bar)) {
                /* The high dword is the next BAR slot; the last has none. */
                base |= bari < 5 ? (uint64_t)d.bar[bari + 1] << 32 : 0;
                ++bari;
            }
            if (base >= PCWIN_BASE && base < limit) {
                limit = base;
            }
        }
    }

    limit &= ~(uint64_t)(PC_PAGE_SIZE - 1u);

    return (uint32_t)(limit - PCWIN_BASE);
}

/** The pages that a table of `bytes` takes. */
#define PC_TABLE_PAGES(bytes) ((uint32_t)(((bytes) + PC_PAGE_SIZE - 1u) / PC_PAGE_SIZE))

/**
 * The window's page tables must exist before the first fork copies the
 * kernel's entries: on i686 `mmu_init` made every table of the kernel's
 * gigabyte and `premap_kernel_window` finds them, and on x86-64 it makes
 * them. A slot gets its frame when it is first filled and gives it back
 * under memory pressure, so the cache is a target the machine's free memory
 * sets and not a reservation; what is taken here is the two tables, some 50
 * bytes for each slot, from the heap and for good.
 */
void init_pagecache(void)
{
    uint32_t i, slots = pc_slots_for(mem_cache_target(), frame_window_total_count());

    pc_window_span = pc_probe_window_size();

    if (premap_kernel_window(PCWIN_BASE, pc_window_span) != 0) {
        k_panic("pagecache: window pre-map failed");
    }

    pc_hash_size = 2u;
    while (pc_hash_size < slots * 2u) {
        pc_hash_size *= 2u;
    }
    pc_slots = (struct pc_entry *)kalloc_pages(PC_TABLE_PAGES(slots * sizeof *pc_slots), 0);
    pc_hash = (int32_t *)kalloc_pages(PC_TABLE_PAGES(pc_hash_size * sizeof *pc_hash), 0);
    if (!pc_slots || !pc_hash) {
        k_panic("pagecache: no memory for the tables");
    }
    pc_slot_count = slots;
    for (i = 0; i < pc_slot_count; ++i) {
        pc_slots[i].phys = 0;
        pc_slots[i].page = 0;
        pc_slots[i].valid = 0;
        pc_slots[i].dirty = 0;
        pc_slots[i].accessed = 0;
        pc_slots[i].pinned = 0;
        pc_slots[i].filling = 0;
        pc_slots[i].mapped = 0;
        pc_slots[i].waited = 0;
        pc_slots[i].held = 0;
        pc_slots[i].failed_pass = 0;
    }
    pc_capacity = pc_slot_count;
    pc_resident_frames = 0;
    pc_clock = 0;
    pc_reads = pc_evicts = pc_writebacks = 0;
    pc_dirty_pages = 0;
    pc_hash_rebuild();
}

#endif
