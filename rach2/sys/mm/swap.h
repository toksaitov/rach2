/*
 * swap: anonymous pages written out to a swap area and read back on their
 * next access, as Linux swaps them: the entries that name a page on disk,
 * the swap cache of pages between memory and disk, and the swap areas.
 *
 * A swap area is a partition or a file of Linux's swap format, which
 * swapon(2) adds and swapoff(2) takes away (swapfile.c). Its first page is
 * Linux's swap header; each page after it is a slot that holds one page of
 * memory, and the area keeps for each slot the count of the page-table
 * entries that name it, as Linux's swap_map does.
 *
 * Reclaim takes a private anonymous page from the tail of the inactive
 * anonymous list (lru.h): it gives the page's frame a slot and puts it in
 * the swap cache, then replaces every entry that maps the frame with a swap
 * entry naming the slot (`paging_swap_entry`). A page of a file in memory
 * (shmem.h) goes the same way, but its entries are taken away and its
 * file's table names the slot, as the one entry the slot counts
 * (`shmem_reclaim`). Once no entry maps it, the
 * writer, a kernel thread, writes the frame to its slot, in runs of
 * neighbouring slots, and frees it. An access to a swap entry faults: the
 * fault finds the frame in the cache, or reads it from its slot into a new
 * one, and maps it again (`swap_fault` in paging.c).
 *
 * A frame in the swap cache is never mapped writable, so its slot always
 * holds what the frame holds once it is written: a write to it faults and
 * copies it, or takes it out of the cache first when no entry names its
 * slot any more (`swap_cache_exclusive`). The cache keeps a frame whose
 * write failed, and the writer tries again: the last good copy stays until
 * a write succeeds. A read that fails is an error, SIGBUS for the faulting
 * thread; the slot is never read as zeros.
 *
 * Each page goes to its slot encrypted, as Linux's crypttab sets up swap
 * with a random key and OpenBSD encrypts its swap: swapon makes the area a
 * key from the kernel's random generator, keeps it in memory alone and
 * wipes it at swapoff, so that what an area held cannot be read after it
 * is gone, nor from the disk while it is on. The writer encrypts a page as
 * it copies it for its write, and a read decrypts it in its frame before
 * any fault sees it, with XTS-AES-256 (lib/aes.h), a page being a data unit
 * whose tweak is the sector it starts at on the area's device. A path that
 * writes or reads a slot does it through `write_run` and `swap_read`, which
 * do both. `rach2.noswapcrypt` on the boot line writes pages as they are.
 *
 * Slots are numbered by area and page: `swap_slot_t` is the area's index in
 * the high bits and the page in the low SWAP_PAGE_BITS, so that an area is
 * used up to 512 GiB, and 4 GiB on i686, whose entries keep 20 bits of the
 * page.
 */
#ifndef _SWAP_H_
#define _SWAP_H_

#include "../lib/kdef.h"
#include "../lib/kint.h"
#include "paging.h"

/* The areas swapon(2) may add at once, Linux's MAX_SWAPFILES. */
#define SWAP_AREAS 32

/* A slot: (area << SWAP_PAGE_BITS) | page, the page from 1; 0 for none. */
typedef uint32_t swap_slot_t;
#define SWAP_PAGE_BITS        27
#define SWAP_PAGE_MASK        ((1u << SWAP_PAGE_BITS) - 1u)
#define SWAP_SLOT(area, page) (((swap_slot_t)(area) << SWAP_PAGE_BITS) | (swap_slot_t)(page))
#define SWAP_AREA_OF(s)       ((int)((s) >> SWAP_PAGE_BITS))
#define SWAP_PAGE_OF(s)       ((uint32_t)((s) & SWAP_PAGE_MASK))

/*
 * A swap entry: a user entry that is not present, not PROT_NONE and not
 * going (paging.h), with PTE_SWAPMARK. Bits 1 to 5 hold the area and the
 * address bits the page, inverted, as Linux's x86 keeps a swap offset
 * inverted so that a speculative access through an entry that is not
 * present names memory that is not there (L1TF). The processor reads no
 * bit of an entry that is not present.
 */
#define PTE_SWAP_AREA_SHIFT 1
#define PTE_SWAP_AREA_MASK  ((pte_t)0x3Eu)

/** The swap entry that names slot `s`. */
pte_t swap_pte(swap_slot_t s);

/** The slot the swap entry `e` names, or 0 when it names none an area
 * could hold. */
swap_slot_t swap_slot_of(pte_t e);

/* The counts /proc/meminfo, /proc/vmstat and sysinfo(2) give. */
struct swap_counts {
    uint64_t total;   /* slots of the areas on, SwapTotal, in pages; an area
                       * that swapoff is emptying is no longer counted */
    uint64_t free;    /* of them, free, SwapFree */
    uint64_t cached;  /* frames in the swap cache, SwapCached */
    uint64_t pswpin;  /* pages read from swap since boot */
    uint64_t pswpout; /* pages written to swap since boot */
    uint64_t write_errors;
    uint64_t read_errors;
    uint64_t writeback; /* frames waiting for the writer or being written */
};

/** Read the counts. Any context but an interrupt. */
void swap_counts(struct swap_counts *c);

/** Log the counts, for an OOM kill's record. Any context but an interrupt. */
void swap_log_counts(void);

/** SwapTotal in pages, read without the lock, for the commit limit, as
 * Linux's total_swap_pages. Any context. */
unsigned long swap_total_pages(void);

/** Swappiness, vm.swappiness: from 0 to 200, the weight of the anonymous
 * lists against the file pages in reclaim, out of 200 (`lru_file_share`). */
extern int vm_swappiness;

/** vm.page-cluster: from 0 to 31, the power of two of the pages Linux reads
 * from swap at a fault. A fault here reads its own page alone, as 0 asks, so
 * the value is kept and nothing reads it. */
extern int vm_page_cluster;

/**
 * Wait, for a fault or a reclaim that found no frame, until the writer has
 * written a run or freed frames, or for a second: 1 when it did, so that
 * the caller tries again before an OOM kill, as Linux's reclaim waits on
 * writeback (reclaim_throttle); 0 at once when nothing is being written,
 * and after a second with no progress. Sleeps; the caller holds no lock.
 */
int swap_writeback_wait(void);

/**
 * Whether a frame of a memory group that `in` answers nonzero for, given its id
 * and `arg` (`struct mem_target`), waits for the writer or is with it: one that
 * leaves the group's charge once it is written, though no scan of the page
 * lists finds it. Also 1 while the ring has no room, for which every page
 * stays. Any context but an interrupt; `in` is called under the swap lock.
 */
int swap_pending_in(int (*in)(int group, const void *arg), const void *arg);

/**
 * Give back memory that the compressed pages of the memory groups that `in`
 * answers nonzero for take, given an id and `arg`, for a reclaim of such a
 * group: their oldest pages leave the pool for the writer, which writes each to
 * its slot from a frame of its own, charged to no group. It looks at `looks` of
 * them and gives each new one its second chance (`zswap_oldest_in`), or with
 * `pages` other than 0 it goes on, with no such chance, until so many pages of
 * memory are back. None goes whose group may use the pool alone
 * (`mem_pool_only`). While the writer has much to write the call waits for it,
 * for a second at most in which it writes nothing. Returns the pages of memory
 * given back, rounded up. `in` is called under the pool's lock; the caller
 * holds none, and is a reclaimer (`reclaiming`).
 */
uint32_t swap_pool_reclaim(int (*in)(int group, const void *arg), const void *arg, uint32_t looks,
                           uint32_t pages);

/** The memory group that slot `s` is charged to, or 0: for the pool (zswap.h),
 * whose caller keeps the slot in use, and under the swap lock. */
int swap_slot_group(swap_slot_t s);

/** `swap_slot_group` for a fault on an entry, which may be another by now: 0
 * for a slot that is free. Any context; takes the swap lock. */
int swap_fault_group(swap_slot_t s);

/** Whether an area takes pages now. */
int swap_active(void);

/* ---- entries, for paging.c ---- */

/**
 * Count one more entry that names the slot of the swap entry `e`, for a
 * fork that copies it: 0, or -ENOMEM when the slot's count is full or `e`
 * names no slot in use. Any context; takes the swap lock.
 */
int swap_dup(pte_t e);

/**
 * Count one more entry that names slot `s`, which reclaim gave the frame
 * `phys` and is about to write in place of a mapping: 0, or -ENOMEM when the
 * count is full or the slot is not the frame's any more. Since reclaim gave
 * the slot, a store to the page or an exit on another processor may have
 * found that no entry named it, and freed it, or marked the frame to leave
 * the cache (`swap_cache_exclusive`, `swap_entry_free`, `swap_take`). The
 * look and the count are one step under the swap lock, which also takes such
 * a mark back, so that a frame marked to go is always one whose slot no
 * entry names. The frame is dirty then, unless the pool holds the page,
 * since the writer may have written zeros over a slot no entry named.
 * `swap_slot_unuse` takes the count back when the entry was not written
 * after all. Any context; the caller may hold a page-table lock, inside
 * which the swap lock is taken.
 */
int swap_slot_use(swap_slot_t s, uintptr_t phys);
void swap_slot_unuse(swap_slot_t s);

/**
 * Take away an entry that named the slot of the swap entry `e`, for an
 * unmap, an exit or a zap: the slot is freed with its last entry, and its
 * frame, if the cache has one, leaves the cache. Any context; takes the
 * swap lock and the frame allocator's.
 */
void swap_entry_free(pte_t e);

/**
 * The frame the swap cache holds for slot `s`, with a reference taken for
 * the caller: 1 with `*phys` set; 0 when the cache has none; -1 while a
 * read of the slot is under way, which the caller waits for with
 * `swap_wait_read` before it looks again.
 */
int swap_cache_get(swap_slot_t s, uintptr_t *phys);

/** Whether the swap cache has the page of slot `s` in memory, for mincore(2):
 * not while a read still fills the frame, or while the flush that reclaim owes
 * the frame is due. The answer may be old once it is given. Any context; takes
 * the swap lock. */
int swap_cache_ready(swap_slot_t s);

/** Sleep until no read of slot `s` is under way: a wait for a disk, and a stall
 * of memory for a page of the working set, as the read itself is (`swap_read`)
 * and as Linux's folio_wait_bit_common counts one. The caller holds no lock. */
void swap_wait_read(swap_slot_t s);

/**
 * Read slot `s` into the frame `phys`, a new frame of the caller's, which the
 * cache keeps a reference of its own on: 0 once it is read, -EEXIST when
 * another fault put a frame of the slot in the cache first, -ENOENT when no
 * entry names the slot any more, or -EIO when the read failed, after which the
 * frame is out of the cache. The read sleeps; the caller holds no spinlock and
 * no space's regions' lock. A read of a page of the working set that went
 * recently is a stall of memory meanwhile (psi.h, `lru_refault_workingset`).
 */
int swap_read(swap_slot_t s, uintptr_t phys);

/**
 * Count one fewer entry that names slot `s`, whose frame `phys`, from
 * `swap_cache_get` or `swap_read`, has just taken an entry's place: 1 when
 * no entry names the slot after, and the frame has left the cache, or will
 * once the writer or a reclaim that has it is done, until when the cache's
 * reference shows that the entry may not be writable; 0 when others still
 * name it, and the entry must stay read-only. Under the page-table lock of
 * the entry.
 */
int swap_take(swap_slot_t s, uintptr_t phys);

/**
 * Take the frame `phys`, about to be written through a copy-on-write
 * entry, out of the swap cache when no entry names its slot, so that the
 * write may reuse it: 1 when it was in the cache and left it; 0 otherwise.
 */
int swap_cache_exclusive(uintptr_t phys);

/**
 * Give the frame `phys`, a page of a file in memory, a free slot and put it in
 * the swap cache, dirty, with a reference of the cache's, for `shmem_reclaim`,
 * which counts its table's entry with `swap_slot_use` and takes it out again
 * with `swap_cache_exclusive`: 0 with `*s` the slot; RMAP_BUSY while the frame
 * is in the cache or the writer is behind; RMAP_KEEP when no area takes pages
 * or has a free slot, or the frame's memory group is at its memory.swap.max
 * (`mem_swap_charge`). With `batched` the frame is marked for the flush of the
 * caller's unmap batch, which the caller then adds it to (`unmap_batch_swap`).
 * Any context.
 */
int swap_cache_add(uintptr_t phys, swap_slot_t *s, int batched);

/**
 * Settle the frame `phys` of the swap cache, which a reclaim marked while
 * its entries went and added to its unmap batch (paging.h), once the batch's
 * flush has dropped every processor's translations of it: `unmapped` is 1
 * when reclaim left no entry that maps it, and one that it left and that has
 * gone since makes no difference. The mark goes and a fault waiting for it
 * goes on. Returns 1 when the frame was freed. The caller has no batch open.
 */
uint32_t swap_unmap_flushed(uintptr_t phys, int unmapped);

/** Whether the swap cache holds the frame `phys` for slot `s`, for a caller
 * that keeps an entry that names the slot, so that the answer lasts. Any
 * context. */
int swap_cache_is(uintptr_t phys, swap_slot_t s);

/** Whether the frame `phys` is in the swap cache. Any context. */
int swap_cache_has(uintptr_t phys);

/**
 * The frame `phys` has no entry left that maps it (rmap.c): a frame of the
 * swap cache then goes to the writer, to be written or freed. Any context,
 * under a chain lock of the reverse map; takes the swap lock.
 */
void swap_unmapped(uintptr_t phys);

/* ---- the areas, for swapfile.c ---- */

/** A run of an area's pages on its device: pages `page` to `page + pages -
 * 1` at sector `lba` and on. A partition is one run; a file has one for
 * each run of its blocks. */
struct swap_extent {
    uint32_t page;
    uint32_t pages;
    uint64_t lba;
};

/* A slot's count in an area's map: the entries that name it, and whether
 * the cache has its frame. SWAP_MAP_BAD marks a page the header lists as
 * bad, or one past those for which a file has blocks that serve
 * (`map_file`). */
#define SWAP_MAP_CACHE 0x8000u
#define SWAP_MAP_COUNT 0x7FFFu
#define SWAP_MAP_MAX   0x7FFEu
#define SWAP_MAP_BAD   0x7FFFu

/* An area's state: added and taking pages; added, but taking none while
 * swapoff brings its pages back. */
#define SWAP_AREA_USED  1u
#define SWAP_AREA_WRITE 2u

struct aes_xts;
struct block_device;

struct swap_area {
    uint32_t flags;              /* SWAP_AREA_* */
    int prio;                    /* higher is used first */
    struct block_device *dev;    /* the device the pages are on */
    uint32_t pages;              /* the slots, header among them */
    uint32_t usable;             /* of them, the slots that may hold a page */
    uint32_t inuse;              /* of them, those in use */
    uint32_t cursor;             /* where the next search for a free slot begins */
    uint16_t *map;               /* each slot's count, SWAP_MAP_* */
    uint16_t *group;             /* the memory group each slot is charged to, or 0 */
    struct swap_extent *extents; /* the runs of pages on the device, by page */
    uint32_t extent_count;
    struct aes_xts *xts; /* the area's key, or NULL: its pages go as they are */
};

/** The areas, by index, under the swap lock. */
extern struct swap_area swap_areas[SWAP_AREAS];

/**
 * Make the swap cache's tables for the frame allocator's frames and start
 * the writer, once, at the first swapon: 0, or -ENOMEM with every table
 * given back to the heap and nothing kept, so that the next swapon tries
 * again. The tables are published only once the writer is made, which
 * looks at none of them until a frame of the cache is queued. The caller
 * holds swapon's lock, so that two first swapons make one cache and one
 * writer.
 */
int swap_setup(void);

/**
 * Publish the area at `index`, whose fields the caller has filled: from now
 * on reclaim may give its slots, and its pages count. Takes the swap lock.
 */
void swap_area_publish(int index);

/**
 * Stop the area at `index` taking pages, bring back every page on it into
 * memory and take it away, for swapoff: 0, -ENOMEM when memory above the
 * reserve has no room for them, which ends no process, -EINTR on a signal,
 * or -EIO for a page that cannot be read; on an error the area takes pages
 * again and those read back stay in memory. The caller holds no lock; this
 * sleeps.
 */
int swap_area_drain(int index);

/** Take the area at `index`, drained, off the list; its tables are the
 * caller's to free after. The areas below one with a default priority, which
 * is negative, close the gap, as Linux's swapoff moves them. */
void swap_area_forget(int index);

/** The sector of slot page `page` of `a`, or 0 for none. */
uint64_t swap_area_lba(const struct swap_area *a, uint32_t page);

/** The reclaimer of anonymous pages (lru.h): reclaim registers it with the
 * first area and takes it back with the last. */
int swap_reclaim(uintptr_t phys, int *freed);

#endif /* _SWAP_H_ */
