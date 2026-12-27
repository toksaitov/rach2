/*
 * zswap: a pool of compressed pages in memory in front of the swap areas,
 * as Linux's mm/zswap.c keeps one.
 *
 * Swap (swap.h) offers the pool a page of the swap cache in place of
 * writing it to its slot: the pool compresses it with LZ4 (lib/lz4.h) and
 * keeps it under the slot, and the frame goes back to the allocator at once,
 * with no disk write. A fault on the slot finds the page in the pool first,
 * and takes it out as it decompresses it into the swap cache, as Linux's
 * zswap_load does for a read into the swap cache, so that the page is never
 * in memory twice. The slot itself stays held for the page, so that a page
 * the pool cannot keep has its place on disk.
 *
 * A page whose words are all one value takes no room but its record, as
 * Linux's zswap kept such pages before its swap map took the zero pages. A
 * page LZ4 cannot bring to 3264 bytes, the largest object for which the
 * pool packs more pages than it uses frames, goes to disk, as Linux's zswap
 * refuses a page that compresses poorly.
 *
 * The pool holds at most `max_pool_percent` of the managed frames, 20 at
 * boot, counting the frames of its objects and the pages of its records and
 * index. A store that finds it full is refused and the page goes to disk,
 * and the swap writer then writes pages of the pool to their slots, the oldest
 * of one memory group after another, until it is down to
 * `accept_threshold_percent` of the limit, 90, when it takes pages again, as
 * Linux's shrink_worker does.
 *
 * A group's pages count as its memory here too, by their compressed bytes
 * (`mem_pool_charge`). One at its memory.zswap.max has its oldest page written
 * back for a new one, and one that gives memory back for its memory.max or
 * memory.high gives the pool's pages too (swap.h). The pages of a group whose
 * memory.zswap.writeback is 0 are never written back, and one the pool would
 * refuse stays in memory (`zswap_admits`).
 *
 * /sys/module/zswap/parameters gives `enabled`, Y at boot, `compressor`,
 * which takes lz4 alone, `max_pool_percent` and `accept_threshold_percent`,
 * and the boot line sets each as zswap.NAME=VALUE. /sys/kernel/debug/zswap
 * counts the stores refused, the pages written back, the pool's bytes and
 * the pages it holds; /proc/meminfo gives Zswap and Zswapped, and
 * /proc/vmstat zswpin, zswpout and zswpwb.
 *
 * The lock order: swap's lock, then the compressor's (`comp_lock`), then
 * the pool's (`zswap_lock`), then the heap's and the frame allocator's.
 * Nothing here sleeps; the compression runs with interrupts off.
 */
#ifndef _ZSWAP_H_
#define _ZSWAP_H_

#include "../lib/kint.h"
#include "swap.h"

/* The counts of /proc/meminfo, /proc/vmstat and /sys/kernel/debug/zswap. */
struct zswap_counts {
    uint64_t stored;      /* pages the pool holds, Zswapped */
    uint64_t same_filled; /* of them, pages of one repeated word */
    uint64_t pool_pages;  /* frames and pages the pool takes, Zswap */
    uint64_t zswpin;      /* pages loaded from the pool since boot */
    uint64_t zswpout;     /* pages stored since boot */
    uint64_t zswpwb;      /* pages written back to their slots since boot */
    uint64_t pool_limit_hit;
    uint64_t reject_reclaim_fail;   /* write-backs that failed */
    uint64_t reject_alloc_fail;     /* stores with no frame for the object */
    uint64_t reject_kmemcache_fail; /* stores with no record or index */
    uint64_t reject_compress_fail;  /* stores the compressor failed */
    uint64_t reject_compress_poor;  /* stores of pages that compress too little */
};

/** Read the parameters from the boot line and register
 * /sys/module/zswap/parameters and /sys/kernel/debug/zswap. Called once at
 * boot, before the first swapon. */
void zswap_start(void);

/** Whether the pool takes pages: `enabled` is Y. Any context. */
int zswap_enabled(void);

/**
 * Whether the pool would take the page of the frame `phys` now: it is on and
 * not full, and the page compresses. For a page that may go nowhere else, so
 * that one the pool refuses is not taken from its programs; they may store to
 * it meanwhile, so the answer is of a copy, and may be old. The memory group's
 * room is the caller's to ask (`mem_pool_room`). Any context but an interrupt;
 * does not sleep.
 */
int zswap_admits(uintptr_t phys);

/**
 * Store the page of the frame `phys` under slot `s`, whose area is on: 0
 * when the pool keeps it, which charges its bytes to the slot's memory group;
 * -EAGAIN when the pool is off; -ENOSPC when it is full, unless the page was
 * `admitted` before its programs lost it (`zswap_admits`); -E2BIG when the page
 * compresses too little; -ENOMEM when no frame, record or index page can be
 * had. The caller has asked for the group's room (`mem_pool_room`), and holds
 * the frame, which no entry maps writable, and no lock. Any context but an
 * interrupt; does not sleep.
 */
int zswap_store(swap_slot_t s, uintptr_t phys, int admitted);

/**
 * Load the page of slot `s` into the frame `phys` and take it out of the
 * pool, for a fault or, when `writeback`, for its write to the slot: 1 when
 * it was there; 0 when the pool does not have it; -EIO when it does not
 * decompress to a whole page, after which the pool keeps it. The caller
 * holds the slot through a frame of the swap cache marked as being read, so
 * that no other load or store of the slot runs, and no lock.
 */
int zswap_load(swap_slot_t s, uintptr_t phys, int writeback);

/** Drop slot `s` from the pool, for a slot that is free. Under swap's
 * lock, or with no lock. */
void zswap_invalidate(swap_slot_t s);

/** Whether the pool holds the page of slot `s`. Under swap's lock, or with
 * no lock. */
int zswap_holds(swap_slot_t s);

/**
 * The slot of a page to write back while the pool is to, after it filled and
 * until it is down to the accept threshold; 0 otherwise. The groups whose pages
 * may go to an area (`mem_pool_only`) give their oldest in turn, one each, as
 * Linux's shrink_worker goes round them, and pages of one word only when no
 * group has another. The page is its group's youngest after, so that one that
 * cannot be written back now is not taken again at once. The caller takes it
 * out with `zswap_load` to write it, or calls `zswap_writeback_failed`.
 */
swap_slot_t zswap_oldest(void);

/**
 * `zswap_oldest` whether or not the pool is full, among the groups that `in`
 * answers nonzero for, given `arg`, and without the pages of one word, which
 * take no memory of a group's. The page's compressed bytes are in `*len`, 0
 * when those groups have none. Unless `any` is asked for, a page that is looked
 * at for the first time is passed by, with 0, as the second chance of Linux's
 * shrink_memcg_cb: most are read again before the next look. `in` is called
 * under the pool's lock.
 */
swap_slot_t zswap_oldest_in(int (*in)(int group, const void *arg), const void *arg, int any,
                            uint32_t *len);

/** Whether the pool is full and has pages written back. Any context. */
int zswap_full(void);

/** Count a write-back that could not take its page from the pool. */
void zswap_writeback_failed(void);

/** Free the index of area `index`, which holds no page in the pool, for
 * swapoff. Under swap's lock. */
void zswap_area_off(int index);

/** Read the counts. Any context but an interrupt. */
void zswap_counts(struct zswap_counts *c);

#endif /* _ZSWAP_H_ */
