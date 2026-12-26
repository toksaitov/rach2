/*
 * lru: the page lists, Linux's active and inactive lists of anonymous and
 * file pages, by which reclaim ages the pages processes map and takes the
 * ones least used.
 *
 * A frame joins a list when a user entry first maps it, by way of its
 * processor's batch (`lru_add`), and leaves when the last one goes (rmap.h).
 * A page of a file in memory that may go to swap is on a list while its file
 * holds it (`lru_hold`), and a page of an ext2 file that no entry maps is on
 * none, but goes back by a source of reclaim's own (`filemap_scan`). A
 * swap-backed frame, anonymous memory, a private copy or a page of a file in
 * memory, joins the inactive anonymous list, and a page of a file on a disk the
 * inactive file list, as Linux 6.12
 * adds a new folio to its inactive list. A frame that becomes a private copy
 * where it stands moves to the anonymous list of the same age.
 *
 * Aging is Linux's second chance by the accessed bits (rmap_referenced).
 * The scan of an active list moves each page from its tail to the inactive
 * list, but for a referenced page of executable file text, which goes round
 * the active list once more (shrink_active_list). The scan of an inactive
 * list takes each page from its tail: a page referenced through more than
 * one entry, or referenced again since the scan last marked it, goes to the
 * active list; one referenced once is marked and kept; one not referenced
 * is reclaimed (folio_check_references). A file page is reclaimed by taking
 * it from every entry that maps it, after which its next access reads it
 * again from its file: a page of an ext2 file's mappings also leaves the
 * file's pages in memory, once clean (`filemap_reclaim`), and any other by
 * `rmap_unmap`. A page in a locked region goes to the unevictable list, a
 * dirty page of an ext2 file's shared mapping back to the inactive list
 * while the flusher writes it, and one that may not be taken now, written
 * or pinned, to the active list. The inactive file list is refilled from the
 * active one when it is the smaller by Linux's inactive ratio, the square
 * root of ten times the gigabytes the two lists hold.
 *
 * Anonymous pages are aged and reclaimed only once something can take
 * them, a swap device (`lru_set_anon_reclaim`), as Linux leaves its
 * anonymous lists alone without swap (can_age_anon_pages).
 *
 * The scans run as a shrinker of reclaim (pressure.h), after the caches, on
 * several processors at once, and never sleep. How much of a batch each kind
 * gives is Linux's get_scan_count (`lru_file_share`).
 */
#ifndef _LRU_H_
#define _LRU_H_

#include "../lib/kdef.h"
#include "../lib/kint.h"

/* The lists, Linux's enum lru_list. */
#define LRU_INACTIVE_ANON 0
#define LRU_ACTIVE_ANON   1
#define LRU_INACTIVE_FILE 2
#define LRU_ACTIVE_FILE   3
#define LRU_UNEVICTABLE   4
#define LRU_LISTS         5

/* The sizes of the lists and the events of the scans since boot, which
 * /proc/meminfo and /proc/vmstat give under Linux's names. */
struct lru_counts {
    size_t pages[LRU_LISTS];
    uint64_t activate;   /* pgactivate: to an active list */
    uint64_t deactivate; /* pgdeactivate: from an active list to an inactive one */
    uint64_t refill;     /* pgrefill: active pages scanned */
    uint64_t scan_anon;  /* pgscan_anon: inactive anonymous pages scanned */
    uint64_t scan_file;  /* pgscan_file: inactive file pages scanned */
    uint64_t steal_anon; /* pgsteal_anon: anonymous frames given back */
    uint64_t steal_file; /* pgsteal_file: file frames given back */
    uint64_t culled;     /* unevictable_pgs_culled: to the unevictable list */
    uint64_t rescued;    /* unevictable_pgs_rescued: back from it */
    uint64_t unmapped;   /* frames whose last user entry went (`lru_leave`) */
    /* workingset_refault_*: pages that came back and found their eviction
     * remembered; workingset_activate_*: of them, those near enough to join
     * an active list; workingset_restore_*: of those, the ones that were in
     * the working set when they went (`lru_refault`). */
    uint64_t refault_anon, refault_file;
    uint64_t activate_anon, activate_file;
    uint64_t restore_anon, restore_file;
};

/**
 * Make the lists' links for `frames` frames, from the heap, and register
 * the scans as a shrinker. `init_paging` calls it once, after `rmap_init`
 * made the reverse map; without the map, or when the heap cannot give the
 * links, it logs a warning and the lists stay empty.
 */
void lru_init(size_t frames);

/** Have the frame at `phys`, whose first entry is on its chain (rmap.h),
 * join the inactive list of the kind `list` names (RMAP_ANON or RMAP_FILE)
 * unless it is on a list. It waits in the running processor's batch and joins
 * at the head of the list with the others there, once 31 wait or
 * `lru_drain` empties the batches, as Linux's folio_add_lru has it wait in a
 * folio_batch (mm/swap.c). Any context, with no chain lock held. */
void lru_add(uintptr_t phys, int list);

/** `lru_add` of the `n` frames `phys`. */
void lru_add_run(const uintptr_t *phys, uint32_t n, int list);

/** Put the frames that wait in every processor's batch on their lists. A
 * scan begins with it, and so does whoever counts the lists, as Linux's
 * reclaim begins with lru_add_drain (mm/vmscan.c:2038), which empties its
 * own processor's alone. Any context. */
void lru_drain(void);

/** The last entry of the frame at `phys` is off its chain, whose lock the
 * caller holds: count it, and take the frame out of the batch it waits in.
 * Returns 1 when the frame is on a list, and the caller then gives it to
 * `lru_del_run` once no chain lock is held; 0 when nothing is left to do, as
 * for a frame a file in memory holds. */
int lru_leave(uintptr_t phys);

/** Take the `n` frames `phys`, which `lru_leave` answered 1 for, off their
 * lists under one hold of the lists' lock, but for one that is mapped again.
 * The caller has a reference of each. */
void lru_del_run(const uintptr_t *phys, uint32_t n);

/** Keep the frame at `phys`, a page of a file in memory that may go to
 * swap (shmem.h), on the anonymous lists whether or not an entry maps it,
 * as Linux keeps every shmem folio on its lists: it joins the inactive
 * anonymous list now if it is on none, and stays when its last entry goes,
 * until `lru_unhold`. Any context. */
void lru_hold(uintptr_t phys);

/** Let the frame at `phys` go off the lists with its last entry again, at
 * once when none maps it now. Any context but under a chain lock of the
 * reverse map. */
void lru_unhold(uintptr_t phys);

/** Count a read or a write of the page at `phys` through a call, as
 * Linux's folio_mark_accessed: a page on an inactive list that was marked
 * referenced moves to the active list, any other on a list is marked. Any
 * context. */
void lru_mark_accessed(uintptr_t phys);

/** Move the frame at `phys`, which has just become a private copy where it
 * stands (`frame_make_anon`), from a file list to the anonymous list of
 * the same age. Any context. */
void lru_make_anon(uintptr_t phys);

/**
 * Let `reclaim` take anonymous pages: it is given a frame from the tail of
 * the inactive anonymous list that no entry has reached since the last
 * scan, and returns what `rmap_unmap` returns, with `*freed` as it sets
 * it. NULL turns the anonymous scans off again. Swap registers it.
 */
void lru_set_anon_reclaim(int (*reclaim)(uintptr_t phys, int *freed));

/* Who holds a frame as a page of a file: the file page cache, and the table of
 * the pages of a mapped file on a disk, which the cache lends its frames. */
#define LRU_FILE_CACHE 1u
#define LRU_FILE_TABLE 2u

/** Record that `holder`, LRU_FILE_CACHE or LRU_FILE_TABLE, has taken the frame
 * at `phys` as a page of a file. Any context. */
void lru_file_hold(uintptr_t phys, uint32_t holder);

/** Record that `holder` lets the frame at `phys` go, before it gives up its
 * reference. Any context. */
void lru_file_drop(uintptr_t phys, uint32_t holder);

/** The frames that the file page cache, a mapped file's table or both hold,
 * each once; 0 while the lists are off. Any context. */
size_t lru_file_frames(void);

/*
 * The refault history, Linux's workingset (mm/workingset.c). Whoever evicts
 * a page that may come back, a file's page or an anonymous page
 * written to swap, records it under two words that name it, the file and
 * the page or the swap slot, when its frame goes (`lru_remember`), with the
 * bits `lru_shadow_bits` read from the frame before its last entry went.
 * Whoever brings such a page back from the disk tells the lists
 * (`lru_refault`) before it maps the new frame: when the page went no
 * longer ago, in evictions and activations since, than the active lists
 * hold, it joins an active list at once, as a page that would have stayed
 * had it been active. /proc/vmstat counts both under Linux's names.
 */

/* What `lru_shadow_bits` gives: a swap-backed page; one that was in the working
 * set, on an active list, since it was last mapped; and a file page that a scan
 * came to in its turn and could not take, for its file's lock or a space's was
 * held, so that it went a turn of the inactive list later. Such a page came
 * back early only because it went late: four readers of one mapped file larger
 * than memory hold its lock at half of reclaim's tries, and the return of each
 * ended the rule that takes file pages alone (`lru_file_share`) for 2 s. */
#define LRU_SHADOW_ANON       1u
#define LRU_SHADOW_WORKINGSET 2u
#define LRU_SHADOW_LATE       4u

/** The first word that names a page of a file for `lru_remember` and
 * `lru_refault`, from its base mount `mnt` and inode number `ino`, the same
 * in the file page cache and in the pages its mappings hold, or for a file
 * of the boot root its node and 0. */
uint32_t lru_file_key(const void *mnt, uint64_t ino);

/** The kind and the working-set mark of the frame at `phys`, which a list
 * or a scan holds, for `lru_remember`. Any context. */
uint32_t lru_shadow_bits(uintptr_t phys);

/** Forget the marks `lru_refault` left on the frame at `phys`, which went
 * back to the allocator before any entry mapped it, so that its next use
 * starts inactive. Any context. */
void lru_freed(uintptr_t phys);

/** Remember that the page named by `a` and `b` was evicted with `bits` from
 * `lru_shadow_bits`, and move the clock. A page that went late
 * (LRU_SHADOW_LATE) is remembered as of the turn it was due in, as many
 * evictions ago as the inactive file list has pages, which a turn of it frees
 * at the most. Any context. */
void lru_remember(uint32_t a, uint32_t b, uint32_t bits);

/** The page named by `a` and `b` is back in the frame at `phys`, read from
 * the disk and not yet mapped: count the refault when its eviction is
 * remembered, and have the frame join an active list when the eviction was
 * recent. Returns 0 when it was not, LRU_REFAULT_RECENT when it was, and
 * LRU_REFAULT_WORKINGSET when the page was besides on an active list since it
 * was last read, as Linux marks such a folio PG_workingset before its read. Any
 * context. */
#define LRU_REFAULT_RECENT     1
#define LRU_REFAULT_WORKINGSET 2
int lru_refault(uint32_t a, uint32_t b, uintptr_t phys);

/** `lru_refault` of each page `first + i` of the file `a` that bit i of
 * `which` names, in the frame `phys[i]`. */
void lru_refault_run(uint32_t a, uint32_t first, uint32_t which, const uintptr_t *phys);

/** Whether `lru_refault` would answer LRU_REFAULT_WORKINGSET for the page named
 * by `a` and `b`, about to be read from the disk, so that the read is a stall
 * of memory (psi.h). The first return of a page is none, however soon: it may
 * be used no more, and only what was in use and went is a loss of the working
 * set. Looks, and changes nothing. Any context. */
int lru_refault_workingset(uint32_t a, uint32_t b);

/**
 * Age the lists and reclaim up to `want` frames from their inactive tails,
 * looking at no more than `scan` pages, half of them on each kind's lists while
 * both are scanned, as Linux's shrink_lruvec does at one priority: the file
 * lists for `file` of them, and the anonymous ones, while they can be reclaimed
 * (`lru_anon_reclaimable`), for the rest; otherwise the file lists are asked
 * for all of `want`, as Linux scans only the file lists once swap is full
 * (SCAN_FILE), and so they are for a `file` of LRU_FILES_ALONE, whatever swap
 * has. Neither kind is asked for what the other could not give, as Linux scans
 * each only as far as get_scan_count set, but in a reclaim for a group, the
 * size of whose kinds nobody knows: its anonymous pages make up for its file
 * pages. No list gives the call more pages to look at than it held when the
 * call began, as Linux's shrink_lruvec takes from each list no more than
 * get_scan_count set from its size, so that a page one pass moved to another
 * list, or to its own list's head, is not judged again in the same call: the
 * second look of the file lists would otherwise deactivate and free a page the
 * first look activated, before anything could touch it again, and a reclaimer
 * whose own pages are all that is left would free each page it needs next. An
 * anonymous page that goes to swap comes back to the allocator once it is
 * written, so the count leaves it out. Each scan of an inactive list notes its
 * cost (`lru_note_cost`): the pages it sent to swap, and the pages it looked at
 * and kept. Returns the frames given back to the allocator and adds the pages
 * looked at to `*scanned`. From a thread that holds no spinlock; nothing here
 * sleeps. With `give_way`, which kswapd's pass sets, it may switch to another
 * thread every few pages that reclaim tries, since each page may wait for every
 * processor's flush of its translations, and every 32 pages a scan looks at
 * (`sched_give_way`); the caller then holds no lock.
 */
#define LRU_FILES_ALONE 0xFFFFFFFFu
uint32_t lru_shrink(uint32_t want, uint32_t file, uint32_t scan, int give_way, uint32_t *scanned);

/*
 * The balance of reclaim between the two kinds of pages, Linux's
 * get_scan_count. The file side is the file lists and the caches, the
 * buffer cache, the file page cache and the disk page cache, which Linux
 * keeps on its file lists; the anonymous side is the anonymous lists. Each
 * kind keeps the cost of its reclaim, Linux's lruvec anon_cost and
 * file_cost (`lru_note_cost`): 32 for each page written to swap or
 * read back from the working set, and 1 for each page a scan looked at and
 * kept, halved whenever the two together pass a quarter of the pages of the
 * lists and the caches, so that recent events weigh most.
 */

/** Add to the cost of the kind `file`, 1 for the file side and 0 for the
 * anonymous one, `io` pages written out or read back and `rotated` pages
 * looked at and kept, as Linux's lru_note_cost. Any context. */
void lru_note_cost(int file, uint32_t io, uint32_t rotated);

/* A whole batch in the fractions that `lru_file_share` gives. */
#define LRU_SHARE_SHIFT 16
#define LRU_SHARE_ONE   (1u << LRU_SHARE_SHIFT)

/** Whether the anonymous lists can be reclaimed: a reclaimer is registered
 * and swap has a free slot, Linux's can_reclaim_anon_pages. Any context. */
int lru_anon_reclaimable(void);

/**
 * The fraction of a batch of reclaim, out of LRU_SHARE_ONE, that goes to
 * the file side, whose caches hold `caches` pages, the rest going to the
 * anonymous lists, as Linux's prepare_scan_control and get_scan_count
 * choose; sets `*lists` to the pages of the file lists. It is:
 *
 * * all of it while the anonymous lists cannot be reclaimed
 *   (`lru_anon_reclaimable`);
 * * with `equal`, which kswapd sets once its batches give nothing
 *   (`reclaim_to`), a share by the kinds' sizes alone, as Linux scans at
 *   priority 0 (SCAN_EQUAL), unless vm.swappiness is 0;
 * * none while the file side and the free frames together are at the high
 *   watermark or below, the inactive anonymous list holds 4096 pages or
 *   more and the anonymous side is not being deactivated (file_is_tiny);
 * * all of it while the caches and the inactive file list hold 4096
 *   pages or more and the file side is not being deactivated
 *   (cache_trim_mode);
 * * otherwise a share by each kind's size times its weight, vm.swappiness
 *   for the anonymous side and 200 less it for the file side, each over its
 *   cost, at least a third of the weight going to each (SCAN_FRACT).
 *
 * A kind is being deactivated, Linux's DEACTIVATE_ANON and DEACTIVATE_FILE,
 * while its pages of the working set came back since the last snapshot
 * (`lru_snapshot_refaults`) or its inactive pages are few beside its active
 * ones, the caches counting as inactive file pages. The fraction is not
 * rounded to frames: the caller divides it among the file side's sources by
 * their sizes and carries what comes to less than a frame on to its next
 * batch, as Linux's scan of each list grows with the list, so that a small
 * source gives frames in proportion over many batches, instead of one a
 * batch or none. Any context.
 */
uint32_t lru_file_share(size_t caches, int equal, size_t *lists);

/** Take the counts of the working set read back as the snapshot that
 * `lru_file_share` compares them with, at the end of a reclaim, as Linux's
 * snapshot_refaults; at most once in LRU_SNAPSHOT_TICKS (lru.c), as Linux
 * reads the counts flushed at most every 2 s. Any context. */
void lru_snapshot_refaults(void);

/** Read the sizes and the events, once the batches are empty
 * (`lru_drain`), so that every mapped page is counted. Any context. */
void lru_counts(struct lru_counts *c);

#endif /* _LRU_H_ */
