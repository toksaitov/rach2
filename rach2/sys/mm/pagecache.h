/*
 * The page cache: a window of kernel addresses over a backing store, the
 * KRFFS root on a disk, whose pages are read in when first touched. A fault
 * in the window is served by polling the backing page into a frame of the
 * cache and mapping it; dirty frames are written back on eviction and on
 * sync. The fault path polls and never sleeps, so it runs with interrupts
 * off. A disk root's file system reaches the pages by copies instead
 * (`pc_copy_out`, `pc_copy_in`), which sleep for the disk where they may and
 * map nothing, so it needs no window, and i686 has one only for a boot module
 * read through it (`mmu_layout`, mm/paging.h).
 *
 * The cache has a spinlock of its own, which no call here is made with and
 * which is let go for each read, write and flush of the backing. A caller may
 * hold sleeping locks, and no spinlock but where a call says otherwise.
 */
#ifndef _PAGECACHE_H_
#define _PAGECACHE_H_

#include "../arch/arch.h"
#include "../lib/kint.h"

/* Base of the demand-paged window, the architecture's KVA_PCWIN. */
#define PCWIN_BASE KVA_PCWIN

/* Policy: the largest backing, and so the largest KRFFS root on a disk, 512
 * MiB, sized for the machine that boots from its own disk, not for a test
 * image. */
#define PC_BACKING_MOST 0x20000000u

/* Policy: the most resident pages any machine's cache has, in PAGE_SIZE
 * frames. A machine's own bound is the caches' target, a quarter of its
 * memory, and half of the DMA pool at most (`pc_slots_for`), which this is
 * for a whole pool of 64 MiB. A page's frame is taken when the page is first
 * read and given back under memory pressure (`pc_shrink`), so the cache
 * holds at most 32 MiB and often less. A compile on a KRFFS disk root needs
 * its hot set resident: the compiler, the headers and the objects, and the
 * header page of every node in the ring, since a lookup walks the ring. When
 * they do not fit, every lookup reads the disk again. The kernel's own build
 * on os-real's root needs some 4400 pages at its end, on a machine of 128
 * MiB (tests/host/pagecache_ring_hosttest.c). */
#ifndef PC_SLOTS
#define PC_SLOTS 8192u
#endif

/* The most pages that one backing write takes: the page being written and
 * the dirty pages beside it on the backing. A driver may split the 128 KiB
 * run into several commands. */
#define PC_RUN_PAGES 32u

/*
 * The backing store. `disk_off` is a page-aligned byte offset into it. The
 * read reads one page; the write writes `count` pages, 1 to PC_RUN_PAGES,
 * that follow each other from `disk_off` and lie in `pages` one after
 * another. Both return 0 on success or a negative errno; a write that fails
 * promises nothing of any of its pages. A write that returns 0 has reached
 * the device, and is on the medium once a flush that began after it has
 * returned 0, as Linux's writeback sends its bios without a flush and a
 * sync or a journal's commit sends one after them
 * (Documentation/block/writeback_cache_control.rst). A backing with no
 * flush, NULL, puts each write on the medium before it returns.
 */
typedef int (*pc_read_fn)(uint32_t disk_off, void *page);
typedef int (*pc_write_fn)(uint32_t disk_off, const void *pages, uint32_t count);
typedef int (*pc_flush_fn)(void);

/**
 * Make the page tables of the window, as large as the layout has it
 * (KVA_PCWIN_SIZE), in the kernel's directory, and the cache's own tables for
 * as many pages as the machine's cache may hold: the caches' target
 * (`mem_cache_target`), but half of the DMA pool at most, and 1 to PC_SLOTS.
 * No frame is taken for a page here. The boot calls it once, after
 * `init_paging`, which starts the heap, and before the first fork, and it
 * panics when a table cannot be had. The cache serves no fault until
 * `pc_set_backing` names a backing store.
 */
void init_pagecache(void);

/**
 * Give back up to `want` frames: those of slots that hold no page and clean
 * resident pages first, whatever their age, then, with `can_write`, dirty
 * ones written back through the backing, which may sleep. A pinned slot, a
 * fill or a write in flight, is passed, and so is a page whose writeback
 * fails. Returns how many came back; `*written` gains the writebacks
 * tried.
 */
uint32_t pc_shrink(uint32_t want, int can_write, uint32_t *written);

/** Frames the cache holds now. */
uint32_t pc_resident(void);

/** A count that moves whenever a page may have become one `pc_shrink`
 * can free: a frame taken, a pin let go or a page cleaned. */
uint32_t pc_changes(void);

/**
 * Point the cache at a backing store of `fs_size` bytes and start it again
 * empty. This is a remount: every page a previous backing had is dropped
 * without a writeback, its frame kept by its slot, so a caller whose
 * previous backing has dirty pages or unflushed writes calls `pc_sync`
 * first. The cache must have no I/O in flight. `flush` may be
 * NULL, for a backing whose writes need none. NULL functions and a size of
 * 0 take the backing away. `fs_size` is clamped to PC_BACKING_MOST and
 * rounded up to a whole page; a window fault at or past that bound is a
 * wild pointer the fault handler panics on. A file system that reads the
 * backing by address must fit the window (`pc_window_size`). A failure held for
 * `pc_on_failure`, a previous backing's, is dropped.
 */
void pc_set_backing(pc_read_fn read, pc_write_fn write, pc_flush_fn flush, uint32_t fs_size);

/**
 * Have `failed` called with each backing write or flush error so that the
 * file system can report it on sync. A failed write leaves its pages dirty
 * and a failed flush leaves another flush due. `failed` may be called with
 * interrupts off, from a page fault. NULL calls nothing. The last error
 * before a hook is installed is held and passed to `failed` here.
 */
void pc_on_failure(void (*failed)(int rc));

/**
 * Serve a kernel fault at `fault_address` in the window: the page is read in
 * when it is not resident, and mapped read-only for a read, or writable and
 * marked dirty for a `write`. Returns 1 when the page is mapped; 0, on which
 * the fault handler panics, with no backing, for an address past the backed
 * size (a wild kernel pointer), when no slot can be had, or when the read
 * fails. The page fault handler calls it with interrupts off. A file system
 * that must survive a failed read copies through `pc_copy_out` and
 * `pc_copy_in` instead, which bring pages in the same way.
 */
int pc_fault(uintptr_t fault_address, int write);

/**
 * Copy `size` bytes at byte `off` of the backing into `buf` through the
 * cache, reading in each page that is not resident, as a read through the
 * window would but with the read's failure returned: 0, or -1 with no
 * backing, for a range past the backed size, or when a page cannot be read
 * or given a slot, which leaves `buf` filled up to that page. A file system
 * that must answer a device error, and not panic on it, reads this way. The
 * bytes of one page are copied in one step, which no store of `pc_copy_in`
 * divides. May sleep, for the disk, for another caller's read of the page or
 * for a slot, where the caller may; elsewhere it polls, and is -1 for a page
 * whose reader sleeps.
 */
int pc_copy_out(uint32_t off, void *buf, uint32_t size);

/**
 * Copy `buf` into `size` bytes at byte `off` of the backing through the
 * cache, as `pc_copy_out` reads them, marking each page dirty, as a store
 * through the window would: 0, or -1 as `pc_copy_out` answers. A range
 * that touches at most two pages is stored whole or not at all, since
 * every page it touches is brought in before a byte is copied; a longer
 * one goes in such pieces, and a failure leaves the pieces before it
 * written. A page under writeback takes the bytes and stays dirty for a
 * later write, as a store into it does.
 */
int pc_copy_in(uint32_t off, const void *buf, uint32_t size);

/** As pc_copy_in, with a halt test, made under the cache's lock, after each
 * piece is brought in: -1, before storing the piece, if the backing halted
 * during the reads. */
int pc_copy_in_checked(uint32_t off, const void *buf, uint32_t size, int (*halted)(void));

#define PC_SYNC_BUSY   1
#define PC_SYNC_FAILED 2

/**
 * Write the dirty resident pages to the backing store, for sync and fsync,
 * then flush the backing at most once. Flush when a completed write may
 * still be in the device's cache or another flush is in flight. A flush
 * covers writes completed before it began. Writes completed during it
 * are left pending for another pass.
 *
 * Each page is pinned and mapped read-only before its write, so a store
 * meanwhile marks it dirty again for a later write. Returns 0, or the OR of
 * PC_SYNC_BUSY for pinned slots passed and PC_SYNC_FAILED for failed
 * writes, whose pages stay dirty, or a failed flush, which is told to the
 * failure hook (`pc_on_failure`) and leaves the next sync to flush again.
 * Both bits can be set, so a failure cannot hide a busy slot from a caller
 * that waits for the writes in flight. A pinned slot passed is marked, so
 * that its release is counted (`pc_releases`) and wakes the syncs that wait
 * for it. The backing's writes and its flush may sleep.
 */
int pc_sync(void);

/**
 * Write the dirty resident pages back as `pc_sync` does, and wait for the
 * writes in flight on pinned slots, until a pass meets none: each pass that
 * meets one sleeps until a pin a sync passed is let go (`pc_wait_release`).
 * Returns 0, or PC_SYNC_FAILED when a write or a flush failed in any pass,
 * even when a later pass wrote the page, so that a caller with no error
 * cursor of its own, such as the fsync of a descriptor with no mount,
 * reports it. The last pass, which meets no pin, flushes after the writes
 * it waited for, so they are on the medium too.
 *
 * A pinned slot is another caller's write, the flusher's or reclaim's, which
 * sleeps in the disk driver, or a fill: a sync that must say the pages are on
 * the disk, fsync above all, waits for it with no deadline, as Linux's fsync
 * waits for the pages under write-back (`filemap_write_and_wait_range`,
 * mm/filemap.c:667 in 6.12) and fails only on a write that failed. The
 * caller is a process; it may sleep. It is defined
 * beside sync(2) in syscall_fs.c, which uses it too, since this file builds
 * for the host tests without a scheduler.
 */
int pc_sync_wait(void);

/** The count of releases of pins that `pc_sync` passed, which wraps: the
 * value `pc_wait_release` waits to see move. */
uint32_t pc_releases(void);

/**
 * Sleep until `pc_releases` differs from `seen`, read before the pass of
 * `pc_sync` that met a pinned slot, so that a release during that pass ends
 * the wait at once. The sleep is uninterruptible, as Linux's wait for a page
 * under write-back (`folio_wait_writeback`), and has no deadline; the
 * caller is a process. The host tests that reach it supply their own.
 */
void pc_wait_release(uint32_t seen);

/** `pc_wait_release` until the tick `until` at most, for a shutdown, which
 * ends beside a disk that never answers: 0 once a release was counted, or
 * -1 from `until` on, whether one was or not, so that a caller that waits in
 * turn for pins which others keep taking ends too. */
int pc_wait_release_until(uint32_t seen, uint64_t until);

/** The window's bytes, which its page tables cover: 0 when there is none. */
uint32_t pc_window_size(void);

/**
 * Cap the live cache to `slots` frames, clamped to 1 to the slots that
 * `init_pagecache` made, for the host tests' eviction checks: each resident
 * page at or above the new capacity is written back and dropped. Returns 0,
 * or -1 if a page's writeback failed: that page is left dirty and the
 * capacity is held high enough to keep it reclaimable, so a later sync still
 * writes it. The tests call it on a cache with no window fault in flight, so
 * taking those pages races nothing.
 */
int pc_set_capacity(uint32_t slots);

/**
 * Where the dirty pages stand against Linux's thresholds, taken of the live
 * capacity: 0 below the background threshold (`dirty_background_ratio` per
 * cent, or `dirty_background_bytes` in pages when set), 1 at or past it,
 * and 2 at or past the dirty limit (`vm_dirty_ratio` per cent, or
 * `vm_dirty_bytes`). A background threshold not below the limit is half the
 * limit. A page that goes dirty at or past the threshold wakes the flusher
 * (`pc_set_flusher`), which writes back until the count is under it
 * (`pc_write_background`), and past the limit a writer writes back itself
 * (`pc_balance_dirty`), as Linux's background writeback and
 * `balance_dirty_pages` do, so that the clock, which evicts a clean page
 * before a dirty one, finds clean pages and a fault seldom writes back with
 * interrupts off.
 */
int pc_dirty_level(void);

/** Whether the window has a backing (`pc_set_backing`), so that a page of it
 * may be dirty or a flush be due. Any context. */
int pc_backed(void);

/** The resident pages marked dirty now. */
uint32_t pc_dirty_count(void);

/** Name the call that wakes the flusher when a page goes dirty at or past
 * the background threshold; it is made from a fault, with interrupts off,
 * and must not sleep. NULL calls nothing. */
void pc_set_flusher(void (*kick)(void));

/**
 * Write dirty pages back, a run at a time (`PC_RUN_PAGES`), until the count
 * is under the background threshold or no page is left to try: a page
 * pinned by a write in flight is passed, and so is one whose run failed in
 * this call, which stays dirty and is told to the failure hook. The writes
 * may sleep. Returns the pages written.
 */
uint32_t pc_write_background(void);

/**
 * A writer's throttle: at or past the dirty limit, write runs back until the
 * dirty pages are under the midpoint of the background threshold and the
 * limit, as Linux's `balance_dirty_pages` holds a writer; below the limit,
 * nothing. A file system calls it after each change it makes through the
 * window, from a system call, where the writes may sleep. Returns the pages
 * written.
 */
uint32_t pc_balance_dirty(void);

/** The pages read in since `init_pagecache`, for the host tests. */
uint32_t pc_stat_reads(void);

/** The pages evicted since `init_pagecache`, for the host tests. */
uint32_t pc_stat_evictions(void);

/** The pages that writebacks which succeeded wrote since `init_pagecache`,
 * for the host tests. */
uint32_t pc_stat_writebacks(void);

#endif
