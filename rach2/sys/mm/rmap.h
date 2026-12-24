/*
 * rmap: the reverse map, which finds every user page-table entry that maps
 * a frame, as Linux's rmap finds every mapping of a folio.
 *
 * Each frame a user entry maps has a chain of records, one for each entry:
 * the page directory and the user address. paging.c adds a record where it
 * puts a frame in an entry and takes it out where it takes the frame out
 * (`paging.c`, `rmap_entry`), and the frame joins the page lists (lru.h)
 * with its first record and leaves them with its last, when a frame of the
 * swap cache goes to the swap writer (`swap_unmapped`). A walk reads each
 * entry before it acts on it and passes one that no longer names the frame,
 * so a record left behind by mistake costs a step and never touches another
 * page. A record that could not be had, when the heap had no room, is
 * counted on its frame as lost; a frame with a lost mapping is one reclaim
 * never takes, since it cannot find every entry.
 *
 * Linux finds an anonymous page's mappings through its anon_vma and a
 * file page's through its mapping's tree of regions. Here every mapping is
 * a record of its own, as Linux 2.5's pte_chain and FreeBSD's pv entries
 * keep them: 12 bytes on i686 and 24 on x86-64 for each entry, and a word
 * and a byte for each frame. Records are kept for frames the allocator
 * counts, and not for device memory, the huge zero page or a region of a
 * device (VM_PROT_IO), which reclaim never takes.
 */
#ifndef _RMAP_H_
#define _RMAP_H_

#include "../lib/kdef.h"
#include "../lib/kint.h"

struct page_dir;

/* The page list a frame joins with its first record (`rmap_add`). */
#define RMAP_ANON 0 /* swap-backed: anonymous memory, a private copy, shmem */
#define RMAP_FILE 1 /* a page a disk file can give again */

/* What `rmap_unmap` found. */
#define RMAP_UNMAPPED 0 /* no entry maps the frame now */
#define RMAP_BUSY     1 /* an entry could not be reached now; try later */
#define RMAP_KEEP     2 /* an entry may not be taken: written, private, pinned */
#define RMAP_LOCKED   3 /* an entry is in a locked region (mlock) */

/* The entries `rmap_unmap` takes from one frame at most; a frame mapped more
 * often is in use and is left. */
#define RMAP_UNMAP_MOST 32u

/* The counts /proc/vmstat and the Readme's tests read. */
struct rmap_counts {
    /* records in use: user entries that map a counted frame, the free records
     * the processors keep left out */
    size_t records;
    size_t capacity; /* records the pool has made, in use or free */
    uint64_t lost;   /* mappings no record could be had for, since boot */
    uint64_t stale;  /* records a walk found naming another frame, since boot */
};

/**
 * Make the tables of the reverse map for `frames` frames, the frame
 * allocator's count, from the heap. `init_paging` calls it once, after
 * the heap is made and before the first user entry; when the heap cannot give
 * them it logs a warning, and the map, the page lists and the reclaim of
 * mapped pages stay off.
 */
void rmap_init(size_t frames);

/** Whether `rmap_init` made the tables. */
int rmap_ready(void);

/** Give the free records every processor keeps back to the pool, and the
 * blocks that leaves empty to the heap; returns how many there were. Reclaim
 * calls it, and a mapping that would be lost. Any context that may free heap
 * pages, with no chain lock held. */
uint32_t rmap_drain(void);

/** Whether an entry maps the frame at `phys`, read without its chain's
 * lock: what it says may change at once, but for a caller that has the lock,
 * or the page lists' lock as `lru_del_run` uses it. */
int rmap_mapped(uintptr_t phys);

/** Take the frame at `phys` off the page lists when no entry maps it, for a
 * file in memory that lets it go (`lru_unhold`). Any context, with no chain
 * lock held. */
void rmap_unlist(uintptr_t phys);

/**
 * Record that the entry of `dir` at the page `va` maps the frame at `phys`,
 * which joins the page list `list` (RMAP_ANON or RMAP_FILE) if it is on
 * none. When no record can be had the mapping is counted as lost. Any
 * context; the caller keeps the entry from changing meanwhile (the
 * page-table lock, or the regions' lock to write).
 */
void rmap_add(struct page_dir *dir, uintptr_t va, uintptr_t phys, int list);

/* The entries one `rmap_add_run` or `rmap_remove_run` takes at most: a
 * fault-around's, or a run of those a fork gives a child or a dead space
 * gives back. */
#define RMAP_RUN 16u

/* One entry `rmap_add_run` records, as `rmap_add`'s arguments name it. */
struct rmap_new {
    uintptr_t va;
    uintptr_t phys;
    int list;
};

/**
 * Record the `n` entries `m` of `dir`, at most RMAP_RUN and each of a frame
 * the allocator counts, as `rmap_add` records each, with the locks of the
 * processor's records and its batch taken once for all of them, as Linux's
 * set_pte_range maps a run of pages with one folio_add_file_rmap_ptes
 * (mm/memory.c). A frame joins its list after its chain's lock is let go, so
 * the caller holds the page-table lock, under which alone these records can
 * go again, or gives frames that another entry it keeps from changing maps
 * already, which are on their lists.
 */
void rmap_add_run(struct page_dir *dir, const struct rmap_new *m, uint32_t n);

/**
 * Take out the record of the entry of `dir` at `va` for the frame at
 * `phys`, before the entry's reference on the frame is dropped; the frame
 * leaves the page lists with its last record. A mapping with no record
 * takes one lost mapping off the count instead. Any context.
 */
void rmap_remove(struct page_dir *dir, uintptr_t va, uintptr_t phys);

/* One entry `rmap_remove_run` takes out, as `rmap_remove`'s arguments name
 * it. */
struct rmap_old {
    uintptr_t va;
    uintptr_t phys;
};

/** Take out the records of the `n` entries `m` of `dir`, at most RMAP_RUN,
 * as `rmap_remove` takes out each, with the page lists' lock and that of the
 * processor's records taken once for all of them. */
void rmap_remove_run(struct page_dir *dir, const struct rmap_old *m, uint32_t n);

/** Move the record of the entry of `dir` at `from`, which maps the frame at
 * `phys`, to the entry at `to`, as mremap moves the entry. Any context. */
void rmap_move(struct page_dir *dir, uintptr_t from, uintptr_t to, uintptr_t phys);

/** The entries known to map the frame at `phys`, its lost mappings among
 * them: Linux's folio_mapcount. */
uint32_t rmap_mapcount(uintptr_t phys);

/**
 * Clear the accessed bit of every entry that maps the frame at `phys`, as
 * Linux's folio_referenced clears the young bit of each mapping, and return
 * how many had it set. No translation is flushed: a processor that still
 * caches one may reach the page without setting the bit again until it
 * drops it, which Linux's x86 accepts too. `*exec`, when not NULL, is set
 * to 1 when an entry lets the page be fetched as code, which only a
 * processor with an execute-disable bit tells. Any context but an
 * interrupt; it takes no regions' lock.
 */
uint32_t rmap_referenced(uintptr_t phys, int *exec);

/**
 * Take every entry that maps the frame at `phys` away, so that the next
 * access reads the page again from its file, as Linux's try_to_unmap takes
 * a clean file page from its mappings: each entry must be in a private
 * region of a file on a disk, not writable and not written, of a space no
 * driver mirrors (notify.h), and the frame must be no private copy and
 * unpinned. Each space's regions' lock is taken to read without a wait.
 * `*freed`, when not NULL, is set to 1 when the last reference of the frame
 * went with the last entry, or, in a reclaim with an unmap batch open,
 * when only the batch's references are left (`struct unmap_batch`), which
 * go at its flush. Returns RMAP_UNMAPPED, RMAP_BUSY, RMAP_KEEP or
 * RMAP_LOCKED; on any but the first, entries taken before the one that
 * stopped the walk stay taken, which costs their next access a fault. The
 * caller is a thread and holds no page-table lock. Nothing here sleeps, and
 * two calls for one frame at once each take the entries they find.
 */
int rmap_unmap(uintptr_t phys, int *freed);

struct mm;

/**
 * `rmap_unmap` with `take` in place of `paging_take_clean`: called for each
 * entry, with the space's regions' lock held to read, the entry's address,
 * the frame, where to put the references the frame has left, and `arg`,
 * it answers as `paging_take_clean` does. Swap takes anonymous pages so
 * (`paging_swap_entry`).
 */
int rmap_unmap_as(uintptr_t phys,
                  int (*take)(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left,
                              void *arg),
                  void *arg, int *freed);

/** Read the counts. */
void rmap_counts(struct rmap_counts *c);

#endif /* _RMAP_H_ */
