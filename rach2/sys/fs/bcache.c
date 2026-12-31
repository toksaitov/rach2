/*
 * bcache.c: the buffer cache. The contract is in bcache.h; what is here is
 * the bookkeeping: a list of buffers from the heap keyed by device and
 * block, made as they are needed up to the cache's limit and given back
 * under memory pressure, least-recently-released replacement, and the two
 * hold rules checked on every acquisition.
 *
 * Two locks guard the state. `cache_spin` covers what a reader touches: the
 * index and each buffer's key, the release order, the empties and the list of
 * all buffers, each buffer's holder, release count, waiters, turns, stamp and
 * discard mark, the start of a share and the end of a marked one (`shared`),
 * and the run state of a fill. It is held only while those change or are read
 * for a decision, never across a request or a wait. `wb_lock`, a mutex, covers
 * the write side: the dirty lists and every field of the order the dirty marks
 * give, and so every dirty mark, write, sync, reserve and eviction of a dirty
 * buffer. It is given up around every sleep, a request, a wait for a buffer, a
 * service point, and taken again after, so a step between two sleeps sees the
 * lists whole and the code after a sleep looks again. A field a holder of
 * `cache_spin` alone reads, a buffer's dirty bit, failed write and level, a
 * device's `BLOCK_WRITE_FAILED`, its journal and the blocks it writes last,
 * changes under both locks. `BLOCK_WRITES_HALTED` changes under `cache_spin`,
 * since a journal that a failed write aborts sets it under `wb_lock`, and so do
 * the sectors a journal keeps (`kept`), which only a buffer's holder or the
 * loss of its device changes. Linux's `mark_buffer_dirty` takes no
 * global lock either: it sets the buffer's bit, the folio's under the mapping's
 * `i_pages` lock, and the inode's place on the writeback list under
 * `wb->list_lock` (fs/buffer.c:1179-1210, mm/page-writeback.c:2789-2802,
 * fs/fs-writeback.c:2654), and writeback lets `list_lock` go around each
 * inode's write (fs/fs-writeback.c:2003-2016). The block layer's requests need
 * no lock of the cache's: a miss reads with neither. A holder marks its buffer
 * dirty only under `wb_lock` and `cache_spin`, so a buffer that no one holds
 * keeps its dirty bit while either is held, and a dirty one keeps its key while
 * `wb_lock` is.
 */

#include "bcache.h"
#include "../block/writes.h"
#include "../lib/kstring.h"

#include "vfs.h"

#include "../klog.h"
#include "../lib/lockdep.h"
#include "../lib/kerrno.h"
#include "../lib/kirq.h"
#include "../lib/ksignal.h"
#include "../mm/psi.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "../mm/pressure.h"
#include "../panic.h"
#include "../proc/mutex.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/tgroup.h"

/* Dirty buffers linked both ways, the latest to go dirty at the head. */
struct dirty_list {
    struct bbuf *head;
    struct bbuf *tail;
    uint32_t count; /* the buffers on a list of the index of the classes */
};

static int version_done(const struct bbuf *v);
static int block_last(const struct bbuf *b);
static void version_free(struct bbuf *v);
static int pinned(const struct bbuf *b);

/* The cache's spinlock, as the comment at the top of the file says. */
static struct spinlock cache_spin = SPINLOCK_INIT_NAMED("bcache");

/** Take `cache_spin` with interrupts off; the flags to give back. */
static uint32_t cache_lock(void)
{
    return spin_lock_irqsave(&cache_spin);
}

/** Give back `cache_spin`, which `cache_lock` took with `flags`. */
static void cache_unlock(uint32_t flags)
{
    spin_unlock_irqrestore(&cache_spin, flags);
}

/* The write side's lock, as the comment at the top of the file says. Its
 * place in the kernel's lock order is after every sleeping lock a caller
 * holds and a buffer's hold, and before `cache_spin` (proc/Readme.md,
 * Locking): nothing is waited for while it is held. */
static struct mutex wb_lock = {0,
                               -1,
                               0,
                               {0}
#ifdef RACH2_LOCKDEP
                               ,
                               LOCKDEP_MAP_STATIC("bcache_wb")
#endif
};

/** Take `wb_lock`, sleeping while another holds it; from a context that may
 * sleep, never with it held already. */
static void wb_take(void)
{
    mutex_lock(&wb_lock);
}

/** Give `wb_lock` back. */
static void wb_give(void)
{
    mutex_unlock(&wb_lock);
}

/** Give `wb_lock` up for a sleep when the caller holds it: 1 when it did, for
 * `wb_back`. */
static int wb_out(void)
{
    if (!mutex_held(&wb_lock)) {
        return 0;
    }
    mutex_unlock(&wb_lock);
    return 1;
}

/** Take `wb_lock` again after a sleep when `wb_out` gave it up (`held`). */
static void wb_back(int held)
{
    if (held) {
        mutex_lock(&wb_lock);
    }
}

/** The binary places a count of `dev`'s sectors has more than one of its
 * blocks in the cache: 3 for 4 KiB, or fewer (`bcache_set_block`). */
static uint32_t block_places(const block_device_t *dev)
{
    return BCACHE_BLOCK_PLACES - dev->cache_halved;
}

/** The bytes of a whole block of `dev` in the cache. */
static uint32_t block_whole(const block_device_t *dev)
{
    return BCACHE_BLOCK_BYTES >> dev->cache_halved;
}

/** The first sector of block `blk` of `dev`. */
static uint64_t block_lba(const block_device_t *dev, uint64_t blk)
{
    return blk << block_places(dev);
}

static struct bbuf *bufs;     /* every buffer, newest first, linked both ways */
static uint32_t nbufs;        /* how many */
static struct bbuf *lru_head; /* the keyed buffers, least recently released first */
static struct bbuf *lru_tail;
/* Where reclaim's next batch goes on in the release order (`scan_clean`), or
 * NULL for the oldest buffer: the batches so far could free no older one, and
 * an older one that is written clean takes its place (`set_clean`). And how
 * many buffers the batches have looked at since the last one they could free.
 * Under `cache_spin`. */
static struct bbuf *scan_from;
static uint32_t scan_dry;
/* The dirty buffers the batches met one after another, up to the SCAN_STUCK
 * at which the flusher is asked to write them all (`bcache_scan`): as many as
 * Linux's reclaim takes off a list at a time (SWAP_CLUSTER_MAX). */
#define SCAN_STUCK 32u
static uint32_t scan_stuck;
static struct bbuf *empties;      /* the buffers keyed to nothing */
static uint32_t nempties;         /* how many */
static struct dirty_list dirties; /* the dirty buffers but the firsts */
static struct dirty_list firsts;  /* the dirty buffers of the first class */
/* The index of what a block that names others may wait for (`kin_of`): the
 * shared buffers, and the owned ones by the owner's number. */
#define KIN_BUCKETS 4096
static struct dirty_list kin_shared;
static struct dirty_list kin_owned[KIN_BUCKETS];
static uint32_t ndirty;           /* how many */
static uint32_t nkept;            /* the buffers with sectors a journal keeps */
static uint32_t nrefused;         /* the buffers with data the disk refused */
static block_device_t *journals;  /* the devices with a journal */
static uint64_t marks;            /* counts the dirty marks, for `dirtied` and `touched` */
static struct bbuf *kernel_held;  /* held with no process current */
static block_device_t *ahead_dev; /* the device and block a sequential reader */
static uint64_t ahead_next;       /* reaches next; a miss there fills a run */
/* Counts the writes that reached a device, under `cache_spin`, which a fill
 * whose staged read one may have overtaken checks (`fill_run`). */
static uint32_t write_gen;
/* The block a run is being filled for: not a victim while the run's later
 * blocks are keyed, since the caller has let it go to key them and would
 * otherwise find it gone. Under `cache_spin`. */
static struct bbuf *fill_keep;
/* Counts the buffers let go that a miss may take, under `cache_spin`: each
 * one not kept for a fill that is clean, or dirty with its write not barred
 * (`write_barred`), and the fills that ended the keep of a clean one. A
 * search that lets the lock go reads it to tell a turn in which such a
 * buffer was let go, perhaps behind the turn, from one in which none was
 * (`victim_any`). */
static uint32_t fit_gos;
static uint32_t limit_set; /* a limit given by `bcache_set_limit`, or 0 */
/* Who wakes the flusher at the first dirty buffer of a clean cache and once
 * the dirty buffers pass the background threshold (`bcache_set_flusher`),
 * and who has it write every dirty buffer, for reclaim (`bcache_scan`), or
 * those of the devices alone that have a flusher of their own, or NULL. */
static void (*flusher_kick)(void);
static void (*flusher_want)(int own);
/* The check before a read from a device (`bcache_set_read_check`), or
 * NULL. */
static int (*read_check)(void);

/* Linux's names and defaults (mm/page-writeback.c:70-95): the share of the
 * cache's limit, or the bytes, past which the flusher writes back, and past
 * which a writer writes back itself. A ratio of 0 gives way to the bytes,
 * and the bytes of 0 to the ratio. */
int dirty_background_ratio = 10;
unsigned long dirty_background_bytes;
int vm_dirty_ratio = 20;
unsigned long vm_dirty_bytes;
static uint32_t clock_stamp; /* counts the moves to the tail of the release order */
static uint64_t stat_hits, stat_fills, stat_waits;
/* Every buffer a walk of the cache's lists reads: the whole list, the release
 * order, the empties, a bucket of the index and a process's holds; and each
 * step a sync takes to put a block in its batch. It is what a get, a victim's
 * choice and a sync cost in bookkeeping, and a host test holds it under a
 * bound. */
static uint64_t stat_visits;

/* `bcache_changes`: buffers made, let go by their holders or written
 * clean, under `cache_spin` or `wb_lock`; a lost update of the racy count
 * only delays reclaim's next look. */
static uint64_t stat_ready;

/** The most buffers the cache makes: half of what the caches together may
 * hold under pressure, and never fewer than the floor, since a file system
 * holds up to four at once and a write of one may take one more. Each
 * buffer is a page of the kernel heap, whose region is an eighth of memory
 * and never less than 256 MiB (kheap.h), so the cache also stops at half
 * the region's pages. The memory share, an eighth of memory too, would take
 * the whole region. */
static uint32_t bcache_limit(void)
{
    size_t share = limit_set ? limit_set : mem_cache_target() / 2u;
    uint32_t most = kheap_region_pages() / 2u;
    uint32_t n = share > most ? most : (uint32_t)share;

    return n < BCACHE_MIN_BUFFERS ? BCACHE_MIN_BUFFERS : n;
}

/** The buffers the cache keeps from a heap that is short: half its limit,
 * or the dirty ones, those a journal keeps, those with refused data and an
 * eighth of the limit beside them when that is more, as it can be with
 * `vm_dirty_ratio` past 37 or a large transaction, and never fewer than
 * BCACHE_MIN_BUFFERS. Clean ones are so left among those kept. A cache of dirty
 * buffers alone stops: a miss under a file system's locks writes one back, and
 * on the root image's loop device that write takes the lock of the image's
 * file, whose holder may be waiting for a buffer too. */
static uint32_t heap_floor(void)
{
    uint32_t limit = bcache_limit(), kept = limit / 2u;
    uint32_t clean = ndirty + nkept + nrefused + limit / 8u;

    kept = kept < clean ? clean : kept;
    return kept < BCACHE_MIN_BUFFERS ? BCACHE_MIN_BUFFERS : kept;
}

/** Whether a miss may make a buffer: the cache is under its limit, and the
 * heap has room beside it or the cache is under what it keeps. */
static int may_grow(void)
{
    return nbufs < bcache_limit() && (nbufs < heap_floor() || kheap_lacks(KHEAP_LOW_SHARE) == 0);
}

uint32_t bcache_heap_spare(void)
{
    uint32_t kept = heap_floor(), n = nbufs;

    return n > kept ? n - kept : 0;
}

void bcache_set_limit(uint32_t n)
{
    limit_set = n;
}

uint32_t bcache_resident(void)
{
    return nbufs;
}

uint32_t bcache_capacity(void)
{
    return bcache_limit();
}

/** `n` bytes in buffers, rounded up, or `limit` buffers times `ratio` per
 * cent, as Linux's `domain_dirty_limits` takes the bytes when set. */
static uint32_t dirty_share(unsigned long n, int ratio, uint32_t limit)
{
    if (n) {
        unsigned long want = (n + BCACHE_BLOCK_BYTES - 1u) / BCACHE_BLOCK_BYTES;

        return want > limit ? limit : (uint32_t)want;
    }
    return (uint32_t)(((uint64_t)limit * (uint32_t)ratio) / 100u);
}

/* As Linux's `domain_dirty_limits` (mm/page-writeback.c:398-447): the
 * background threshold is half the limit when it is not below it. */
static void dirty_limits(uint32_t *background, uint32_t *hard)
{
    uint32_t limit = bcache_limit();
    uint32_t bg = dirty_share(dirty_background_bytes, dirty_background_ratio, limit);
    uint32_t th = dirty_share(vm_dirty_bytes, vm_dirty_ratio, limit);

    if (bg >= th) {
        bg = th / 2u;
    }
    *background = bg;
    *hard = th;
}

int bcache_dirty_level(void)
{
    uint32_t bg, th, n = ndirty;

    dirty_limits(&bg, &th);
    return n >= th ? 2 : n >= bg ? 1 : 0;
}

/**
 * Whether a writer of `dev` is held back: the cache is past the dirty limit,
 * and for a writer inside a loop device's transfer `dev`, which the file is on,
 * has as many dirty buffers itself as the background threshold allows. The
 * buffers of the volume on the loop device may be all that fills the cache, and
 * what holds its writes back keeps it full. Linux's loop worker is held back by
 * the lower device's own pages too (PF_LOCAL_THROTTLE, mm/page-writeback.c).
 */
static int balance_due(const block_device_t *dev)
{
    uint32_t bg, th;

    dirty_limits(&bg, &th);
    return ndirty >= th && (current_proc->device_io == 0 || dev->dirties >= bg);
}

uint32_t bcache_dirty_count(void)
{
    return ndirty;
}

void bcache_set_flusher(void (*kick)(void), void (*want)(int own))
{
    flusher_kick = kick;
    flusher_want = want;
}

void bcache_set_read_check(int (*check)(void))
{
    read_check = check;
}

uint64_t bcache_marks(void)
{
    uint32_t flags = cache_lock();
    uint64_t n = marks;

    cache_unlock(flags);
    return n;
}

uint64_t bcache_stat_hits(void)
{
    return stat_hits;
}
uint64_t bcache_stat_fills(void)
{
    return stat_fills;
}
uint64_t bcache_stat_waits(void)
{
    return stat_waits;
}
uint64_t bcache_stat_visits(void)
{
    return stat_visits;
}

/** A buffer from the heap, empty and unheld, on the list; NULL when the
 * heap has no room for it. */
static struct bbuf *buffer_new(void)
{
    struct bbuf *b = kzalloc(sizeof(*b));

    if (!b) {
        return 0;
    }
    b->data = kalloc_cache_page();
    if (!b->data) {
        kfree(b);
        return 0;
    }
    b->holder = -1;
    stat_ready++;
    wait_queue_init(&b->wq);
    b->prev = 0;
    b->next = bufs;
    if (bufs) {
        bufs->prev = b;
    }
    bufs = b;
    nbufs++;
    return b;
}

/*
 * The index by device and block: a lookup walks one bucket and not the
 * whole list, which runs to hundreds of thousands of buffers on a machine
 * with memory. A buffer is in the index from the moment it is keyed to a
 * block until it is emptied.
 *
 * The index has a bucket for each buffer the cache's limit allows, so that
 * a bucket holds one buffer on average when the cache is full. It starts
 * with the BHASH_FIRST buckets of `bhash_first`, which need no heap at
 * boot, and when the buffers outnumber the buckets `index_fit` moves it to
 * a table from the heap sized from the limit. A heap that has no run for
 * the table leaves the index as it is until the buffers have doubled.
 *
 * The move goes a bucket of the old table at a time and lets `cache_spin`
 * go between batches, as Linux's rhashtable moves its buckets to a new
 * table with a `cond_resched` between (lib/rhashtable.c:319-355). Until
 * the move ends, a buffer whose bucket of the old table has not been moved
 * is found there, and every other one in the new table (`bucket_head`).
 */
#define BHASH_FIRST       4096u
#define BHASH_FIRST_SHIFT 12
/* The most buckets: the limit of a machine with 64 GiB of memory. */
#define BHASH_MOST        (1u << 22)
static struct bbuf *bhash_first[BHASH_FIRST];
static struct bbuf **bhash = bhash_first;
static uint32_t bhash_size = BHASH_FIRST; /* a power of two */
static uint32_t bhash_shift = BHASH_FIRST_SHIFT;
static uint32_t bhash_retry;     /* buffers below which a refused table is not asked again */
static struct bbuf **bhash_from; /* the table a move empties, or NULL with none under way */
static uint32_t from_shift;      /* its buckets' shift; it has 1 << from_shift */
static uint32_t from_moved;      /* its buckets below this one have been moved */

uint32_t bcache_buckets(void)
{
    return bhash_size;
}

/** The bucket for block `blk` of `dev` in a table of `1 << shift`
 * buckets. The block's number, its high bits folded onto the low, gives
 * consecutive blocks consecutive buckets, which no two of them share; the
 * device moves its blocks to a place of their own, the top bits of its
 * address's product with the golden ratio's fraction (Knuth's
 * multiplicative hashing), which every bit of the address reaches, so that
 * devices whose records lie a power of two apart are not put on the same
 * buckets. */
static uint32_t bucket_in(const block_device_t *dev, uint64_t blk, uint32_t shift)
{
    uint32_t lo = (uint32_t)blk;
    uint32_t at = lo ^ (lo >> shift) ^ (uint32_t)(blk >> 32);
    uint32_t place = ((uint32_t)((uintptr_t)dev >> 4) * 0x9E3779B1u) >> (32 - shift);

    return (at + place) & ((1u << shift) - 1u);
}

/** The head of the bucket that holds block `blk` of `dev`: in the table a
 * move empties while the block's bucket there has not been moved, in the
 * index's table otherwise. `cache_spin` is held. */
static struct bbuf **bucket_head(const block_device_t *dev, uint64_t blk)
{
    if (bhash_from) {
        uint32_t h = bucket_in(dev, blk, from_shift);

        if (h >= from_moved) {
            return &bhash_from[h];
        }
    }
    return &bhash[bucket_in(dev, blk, bhash_shift)];
}

/** Put the keyed buffer `b` in its bucket of the index. */
static void index_add(struct bbuf *b)
{
    struct bbuf **head = bucket_head(b->dev, b->blk);

    b->hnext = *head;
    *head = b;
}

/** Take `b` out of the index before its device is cleared; an empty
 * buffer is in no bucket. Every way to another block leads here, so one that a
 * journal has a part of (`pinned`) stops the machine: its record would name the
 * other block, and its bytes would be lost. */
static void index_del(struct bbuf *b)
{
    struct bbuf **link;

    if (!b->dev) {
        return;
    }
    if (pinned(b)) {
        k_panic("bcache: journal: a buffer is taken from the transaction that has it");
    }
    for (link = bucket_head(b->dev, b->blk); *link; link = &(*link)->hnext) {
        stat_visits++;
        if (*link == b) {
            *link = b->hnext;
            b->hnext = 0;
            return;
        }
    }
}

/** The buffer keyed to `blk` of `dev`, or NULL. */
static struct bbuf *index_find(const block_device_t *dev, uint64_t blk)
{
    struct bbuf *b;

    for (b = *bucket_head(dev, blk); b; b = b->hnext) {
        stat_visits++;
        if (b->dev == dev && b->blk == blk) {
            return b;
        }
    }
    return 0;
}

/*
 * The release order and the empties.
 *
 * A keyed buffer is on the release-order list from its keying until it is
 * emptied and goes to the tail when it is released (`lru_touch`), so the
 * buffers released longest ago are at the head and a victim search reads from
 * there instead of comparing every buffer's stamp. A buffer keyed to nothing
 * is on the empties list and is the first choice for a fill.
 */

/* A release leaves a buffer where it is among the last 1/LRU_NEAR of all. */
#define LRU_NEAR 8u

/** Whether `b` is on the release order, which a buffer made empty or freed
 * leaves; `cache_spin` is held. */
static int on_lru(const struct bbuf *b)
{
    return b->lru_prev != 0 || lru_head == b;
}

/** Take `b` off the release order; a buffer not on it is left alone. */
static void lru_del(struct bbuf *b)
{
    if (b->lru_prev) {
        b->lru_prev->lru_next = b->lru_next;
    } else if (lru_head == b) {
        lru_head = b->lru_next;
    } else {
        return;
    }
    if (scan_from == b) {
        scan_from = b->lru_next;
    }
    if (b->lru_next) {
        b->lru_next->lru_prev = b->lru_prev;
    } else {
        lru_tail = b->lru_prev;
    }
    b->lru_prev = 0;
    b->lru_next = 0;
}

/** Put `b` at the tail of the release order, the most recently released. Its
 * stamp counts such moves, so that at most `clock_stamp - b->stamp` buffers are
 * behind it from then on. */
static void lru_add_tail(struct bbuf *b)
{
    b->stamp = ++clock_stamp;
    b->lru_prev = lru_tail;
    b->lru_next = 0;
    if (lru_tail) {
        lru_tail->lru_next = b;
    } else {
        lru_head = b;
    }
    lru_tail = b;
}

/** Put `b`, which its holder or a reader has used, at the tail of the release
 * order, unless it is near it already: the blocks that every call uses stay
 * where they are, and no processor waits, with `cache_spin` held, for the lines
 * of their neighbours, which another has just changed. Linux marks a page as
 * used in the same way and moves it later (mm/swap.c, folio_mark_accessed). */
static void lru_touch(struct bbuf *b)
{
    if ((b->lru_prev || lru_head == b) && clock_stamp - b->stamp <= nbufs / LRU_NEAR) {
        return;
    }
    lru_del(b);
    lru_add_tail(b);
}

/*
 * The dirty lists. A buffer is on one while it is dirty and at no other
 * time, so a sync and the ordered writes read the buffers waiting to be
 * written and not the whole cache, which on a machine with memory is
 * hundreds of thousands of buffers. Each list runs from the latest
 * `dirtied` to the earliest, so a walk for the blocks dirty since before a
 * mark starts at the tail. Those of the first class have a list of their
 * own: they are few, and a look for them comes before every write of an
 * `after` and for every dirty victim, while a writer can have the rest of
 * the cache dirty. A dirty buffer is on its device's list too, of both
 * classes and in the same order, so that a write-back of one device reads
 * none of another's, as each device has its own inodes to write on Linux
 * (`struct bdi_writeback`): a volume on a loop device may have a hundred
 * thousand dirty while the disk under it has a few. The lists and their
 * links are `wb_lock`'s.
 */

/** The dirty list `b` belongs on, by its class. */
static struct dirty_list *dirty_list_of(const struct bbuf *b)
{
    return b->order == BCACHE_ORDER_FIRST ? &firsts : &dirties;
}

/*
 * The index of the classes. A block that names others, a table block or a
 * pointer block, waits for the dirty blocks the rules of the classes put
 * before it (`must_precede`), and of the list of the other classes only one
 * of no place, no directory's entries and not of the class written last can
 * be such a block: a shared one, or one of an owner the block may name. The
 * index keeps those on a list of the shared and on a bucket of the owner's
 * number, latest first, so that a look along a block's way reads the shared
 * and the buckets of its owners (`kin_owners`) and not every dirty block:
 * a tree of thousands of files has a table block for every few of them, and
 * a walk of the whole list for each made a sync cost the square of the
 * tree. A buffer's place changes with its class (`kin_update`). The lists
 * and their links are `wb_lock`'s.
 */

/** The list of the index the dirty `b` belongs on, or NULL. */
static struct dirty_list *kin_of(const struct bbuf *b)
{
    if (!b->dirty || b->order != 0 || b->entry || block_last(b)) {
        return 0;
    }
    return b->owner == 0 ? &kin_shared : &kin_owned[b->owner % KIN_BUCKETS];
}

/** Put the dirty `b` on its list of the index (`kin_of`), if any, in its
 * place by `dirtied`. */
static void kin_link(struct bbuf *b)
{
    struct dirty_list *list = kin_of(b);
    struct bbuf *prev = 0, *next;

    b->kin = list;
    if (!list) {
        return;
    }
    for (next = list->head; next && next->dirtied > b->dirtied; next = next->kin_next) {
        stat_visits++;
        prev = next;
    }
    b->kin_prev = prev;
    b->kin_next = next;
    if (prev) {
        prev->kin_next = b;
    } else {
        list->head = b;
    }
    if (next) {
        next->kin_prev = b;
    } else {
        list->tail = b;
    }
    list->count++;
}

/** Take `b` off its list of the index, if any. */
static void kin_unlink(struct bbuf *b)
{
    struct dirty_list *list = b->kin;

    if (!list) {
        return;
    }
    if (b->kin_prev) {
        b->kin_prev->kin_next = b->kin_next;
    } else {
        list->head = b->kin_next;
    }
    if (b->kin_next) {
        b->kin_next->kin_prev = b->kin_prev;
    } else {
        list->tail = b->kin_prev;
    }
    list->count--;
    b->kin = 0;
    b->kin_prev = 0;
    b->kin_next = 0;
}

/** Move the dirty `b` to the list of the index its class now gives it,
 * after a change of its owner, level, place or entries' mark. */
static void kin_update(struct bbuf *b)
{
    if (kin_of(b) != b->kin) {
        kin_unlink(b);
        kin_link(b);
    }
}

/** Put the dirty `b` on its device's list, once, in its place by `dirtied`, as
 * `dirty_link` does on its class's. */
static void dev_dirty_link(struct bbuf *b)
{
    block_device_t *dev = b->dev;
    struct bbuf *prev = 0, *next = dev->dirty_latest;

    while (next && next->dirtied > b->dirtied) {
        stat_visits++;
        prev = next;
        next = next->dev_dirty_next;
    }
    b->dev_dirty_prev = prev;
    b->dev_dirty_next = next;
    if (prev) {
        prev->dev_dirty_next = b;
    } else {
        dev->dirty_latest = b;
    }
    if (next) {
        next->dev_dirty_prev = b;
    } else {
        dev->dirty_earliest = b;
    }
}

/** Take `b` off its device's dirty list. */
static void dev_dirty_unlink(struct bbuf *b)
{
    block_device_t *dev = b->dev;

    if (b->dev_dirty_prev) {
        b->dev_dirty_prev->dev_dirty_next = b->dev_dirty_next;
    } else {
        dev->dirty_latest = b->dev_dirty_next;
    }
    if (b->dev_dirty_next) {
        b->dev_dirty_next->dev_dirty_prev = b->dev_dirty_prev;
    } else {
        dev->dirty_earliest = b->dev_dirty_prev;
    }
    b->dev_dirty_prev = 0;
    b->dev_dirty_next = 0;
}

/** Put `v`, an image of the dirty `b` with `b`'s marks and class, on the
 * device's list beside `b`, and so in its place without a look for it. */
static void dev_dirty_beside(struct bbuf *v, struct bbuf *b)
{
    v->dev_dirty_prev = b;
    v->dev_dirty_next = b->dev_dirty_next;
    if (v->dev_dirty_next) {
        v->dev_dirty_next->dev_dirty_prev = v;
    } else {
        b->dev->dirty_earliest = v;
    }
    b->dev_dirty_next = v;
}

/** Put the dirty `b` on the list of its class, once, in its place by
 * `dirtied`: at the head for a buffer that has just gone dirty. */
static void dirty_link(struct bbuf *b)
{
    struct dirty_list *list = dirty_list_of(b);
    struct bbuf *prev = 0, *next = list->head;

    while (next && next->dirtied > b->dirtied) {
        stat_visits++;
        prev = next;
        next = next->dirty_next;
    }
    b->dirty_prev = prev;
    b->dirty_next = next;
    if (prev) {
        prev->dirty_next = b;
    } else {
        list->head = b;
    }
    if (next) {
        next->dirty_prev = b;
    } else {
        list->tail = b;
    }
    kin_link(b);
}

/** Take `b` off the list of its class, and off the index. */
static void dirty_unlink(struct bbuf *b)
{
    struct dirty_list *list = dirty_list_of(b);

    if (b->dirty_prev) {
        b->dirty_prev->dirty_next = b->dirty_next;
    } else {
        list->head = b->dirty_next;
    }
    if (b->dirty_next) {
        b->dirty_next->dirty_prev = b->dirty_prev;
    } else {
        list->tail = b->dirty_prev;
    }
    b->dirty_prev = 0;
    b->dirty_next = 0;
    kin_unlink(b);
}

/** Mark `b` dirty, stamped with the next count of marks, and put it on its
 * dirty lists, at the head; `wb_lock` and `cache_spin` are held. */
static void set_dirty(struct bbuf *b)
{
    lockdep_assert_held(&wb_lock);
    b->touched = ++marks;
    if (b->dirty) {
        return;
    }
    b->dirty = 1;
    b->dirtied = b->touched;
    ndirty++;
    b->dev->dirties++;
    dirty_link(b);
    dev_dirty_link(b);
}

/** Let go of the orders `b` waits for (`waits`): each buffer it waited for
 * loses the count in its waiters that kept it. The array stays with `b`
 * for its next waits, and goes back to the heap with it. `cache_spin` is
 * held, and `wb_lock`. */
static void waits_clear(struct bbuf *b)
{
    uint32_t i;

    if (!b->waits) {
        return;
    }
    for (i = 0; i < b->waits->n; i++) {
        if (b->waits->w[i].t) {
            b->waits->w[i].t->waiters--;
        }
    }
    b->waits->n = 0;
}

/** Mark `b` clean and take it off its dirty lists, with the orders it waits
 * for let go; `cache_spin` is held, and `wb_lock` too unless `b` is
 * clean. */
static void set_clean(struct bbuf *b)
{
    b->nameless = 0;
    b->write_failed = 0;
    if (!b->dirty) {
        return;
    }
    lockdep_assert_held(&wb_lock);
    b->dirty = 0;
    stat_ready++;
    b->owner = 0;
    b->level = 0;
    b->dirtied = 0;
    b->entry = 0;
    b->only = 0;
    b->need = 0;
    b->mixed = 0;
    b->owed = 0;
    b->alone = 0;
    b->after_names = 0;
    waits_clear(b);
    ndirty--;
    b->dev->dirties--;
    dirty_unlink(b);
    dev_dirty_unlink(b);
    if (scan_from && on_lru(b) && (int32_t)(b->stamp - scan_from->stamp) < 0) {
        scan_from = b;
    }
}

/*
 * The sectors of a buffer whose device has a journal, or of which a part alone
 * was marked (bcache.h): `kept`, which no write takes, and `owed`, which one
 * may take now. They have none in common, and the buffer is dirty while it has
 * any of the second. Only its holder changes them, or the loss of its device,
 * so a write, which holds the buffer, finds at its end those it began with.
 */

/* The sectors of a mark or a write of the whole buffer, however many it has. */
#define WHOLE_BUFFER 0xFFFFFFFFu

/** The sectors `b` has bytes for: a whole block's, or fewer in a device's last
 * one. */
static uint32_t valid_sectors(const struct bbuf *b)
{
    return (1u << (b->bytes / BLOCK_SECTOR_SIZE)) - 1u;
}

/** Whether `b` has to stay with its block: a journal keeps sectors of it, or
 * has a record there, or it has the only bytes of data the disk refused. A
 * holder alone changes the first two, so one that nobody holds stays so while
 * `cache_spin` is held. */
static int pinned(const struct bbuf *b)
{
    return b->journal != 0 || b->kept != 0 || b->refused != 0;
}

/** Whether `b` is kept from whoever looks for a buffer to take: a clean one
 * that is `pinned`, and a dirty one that a write would leave with sectors a
 * journal keeps or the disk refused. A dirty one with a record alone may be
 * written, which can end the record. */
static int journal_bars(const struct bbuf *b)
{
    return b->dirty ? (b->kept | b->refused) != 0 : pinned(b);
}

/** Whether the changes of `b` are told by the sector: its device has a journal,
 * or had one when `b` went dirty, or `b` went dirty by a mark of a part. */
static int in_sectors(const struct bbuf *b)
{
    return b->dev->journal_wrote || b->owed;
}

/** Mark `sectors` of `b` changed, and `b` dirty, unless its device's journal
 * keeps all of them; `wb_lock` and `cache_spin` are held. On a device without a
 * journal a buffer that is dirty as a whole stays so. */
static void sectors_dirty(struct bbuf *b, uint32_t sectors)
{
    if (in_sectors(b) || (!b->dirty && sectors != WHOLE_BUFFER)) {
        b->owed |= sectors & valid_sectors(b) & ~b->kept;
        if (!b->owed) {
            b->touched = ++marks;
            return;
        }
    }
    set_dirty(b);
}

/** Take `sectors` of `b` off those to be written, and `b`'s dirty mark when
 * none is left; `cache_spin` is held, and `wb_lock` too when `b` is dirty. */
static void sectors_clean(struct bbuf *b, uint32_t sectors)
{
    if (b->dirty && b->owed) {
        b->owed &= ~sectors;
        if (!b->owed) {
            set_clean(b);
            b->order = 0;
        }
    }
}

/** Let the journal keep the sectors `kept` of `b` and no other; `cache_spin`
 * is held. */
static void sectors_keep(struct bbuf *b, uint32_t kept)
{
    nkept += (kept != 0) - (b->kept != 0);
    b->kept = kept;
}

/*
 * A file's data that the disk refuses (`bcache_refusals`). Its driver says
 * whose the data is and whether its block is a new one of the file
 * (`bcache_data`). A request that fails with such data in it is no failure of
 * the volume: its buffers go again, each alone, and what the disk refuses there
 * too is `refused`. No write takes it any more, its buffer keeps its block, and
 * the file system is told, which has the volume name no block without its data
 * and then gives it up (`bcache_refused_end`). What the disk refused of a new
 * block is `missing` until a write of it succeeds or it is given up, though the
 * file is written there again. The buffers with either are on the list of their
 * device, which changes under both locks.
 *
 * On a device without a journal a block that names others waits for no refused
 * data. It goes alone, as the file system makes a copy of it that names nothing
 * missing (`names_hide`), and stays dirty, since its own bytes are still to go.
 */

/** The sectors of `sectors` of `b` that are data of `file`, or of any file for
 * 0. */
static uint32_t sectors_of(const struct bbuf *b, uint32_t sectors, uint32_t file)
{
    uint32_t i, of = 0;

    for (i = 0; i < BCACHE_BLOCK_SECTORS; i++) {
        uint32_t f = b->file[i / BCACHE_FILE_SECTORS];

        of |= f != 0 && (file == 0 || f == file) ? 1u << i : 0;
    }
    return of & sectors;
}

/** Let `refused` and `missing` be the sectors of `b` that the disk refused and
 * those it lacks (above), with `b` on its device's list while there are any,
 * the latest first; `cache_spin` is held, and `wb_lock` unless nothing
 * changes. */
static void refused_set(struct bbuf *b, uint32_t refused, uint32_t missing)
{
    int was = (b->refused | b->missing) != 0, is = (refused | missing) != 0;
    block_device_t *dev = b->dev;

    if (is && !was) {
        b->refused_prev = 0;
        b->refused_next = dev->refused;
        if (dev->refused) {
            dev->refused->refused_prev = b;
        }
        dev->refused = b;
        dev->nrefused++;
        nrefused++;
    } else if (was && !is) {
        if (b->refused_prev) {
            b->refused_prev->refused_next = b->refused_next;
        } else {
            dev->refused = b->refused_next;
        }
        if (b->refused_next) {
            b->refused_next->refused_prev = b->refused_prev;
        }
        dev->nrefused--;
        nrefused--;
    }
    b->refused = refused;
    b->missing = missing;
    b->untold &= refused;
}

/** The disk has `sectors` of `b` now, or they are no data of a file any more:
 * nothing of them is refused or missing. `cache_spin` is held, and `wb_lock`
 * while the disk refused something of `b`. */
static void refused_clear(struct bbuf *b, uint32_t sectors)
{
    refused_set(b, b->refused & ~sectors, b->missing & ~sectors);
    b->unhad &= ~sectors;
}

/** Forget whose data `sectors` of `b` are, as `refused_clear`. */
static void files_forget(struct bbuf *b, uint32_t sectors)
{
    uint32_t i;

    refused_clear(b, sectors);
    for (i = 0; i < BCACHE_BLOCK_SECTORS; i++) {
        if (sectors & (1u << i)) {
            b->file[i / BCACHE_FILE_SECTORS] = 0;
        }
    }
}

/** `sectors` of `b` are marked anew, as a block of one file when `data` is set:
 * what the disk refused of them goes again. Under both locks. */
static void files_renew(struct bbuf *b, uint32_t sectors, int data)
{
    if (!data) {
        files_forget(b, sectors);
    }
    if (b->refused) {
        refused_set(b, b->refused & ~sectors, b->missing);
    }
}

/** Take `b` off the index and the release order, keyed to nothing, and put
 * it on the empties; `cache_spin` is held, and `wb_lock` too unless `b` is
 * clean. */
static void make_empty(struct bbuf *b)
{
    index_del(b);
    lru_del(b);
    files_forget(b, WHOLE_BUFFER);
    set_clean(b);
    b->dev = 0;
    b->discard = 0;
    b->order = 0;
    b->empty_next = empties;
    empties = b;
    nempties++;
}

/** An empty buffer off the empties, or NULL when there is none;
 * `cache_spin` is held. */
static struct bbuf *take_empty(void)
{
    struct bbuf *b = empties;

    if (b) {
        empties = b->empty_next;
        b->empty_next = 0;
        nempties--;
    }
    return b;
}

/** An unheld buffer off the cache's lists and onto `*reap`, through its
 * `next`, for `buffers_reap` to give back to the heap once `cache_spin` is
 * let go: a clean keyed one, or an empty one the caller has taken off the
 * empties; `cache_spin` is held. */
static void buffer_unlink(struct bbuf *b, struct bbuf **reap)
{
    stat_visits++;
    if (b->prev) {
        b->prev->next = b->next;
    } else {
        bufs = b->next;
    }
    if (b->next) {
        b->next->prev = b->prev;
    }
    nbufs--;
    index_del(b);
    lru_del(b);
    b->prev = 0;
    b->next = *reap;
    *reap = b;
}

/** Give the buffers `buffer_unlink` put on `*reap` back to the heap, with
 * `cache_spin` let go, since a free of a page flushes every processor's
 * translations (`kfree_pages`), as Linux frees what its LRU scan isolated
 * after it lets `lru_lock` go (mm/vmscan.c:1966-1985). */
static void buffers_reap(struct bbuf **reap)
{
    while (*reap) {
        struct bbuf *b = *reap;

        *reap = b->next;
        kfree_pages(b->data, 1);
        kfree(b->waits);
        kfree(b);
    }
}

/* The buffers a walk of the release order or the empties reads in one hold
 * of `cache_spin`, which keeps interrupts off, before it lets the lock go:
 * Linux's LRU scan takes SWAP_CLUSTER_MAX pages at a time under `lru_lock`
 * (mm/vmscan.c:5729). */
#define WALK_BATCH 32

/**
 * Let `cache_spin`, taken with `flags`, go between two batches of a walk,
 * and take it again: `keep`, the buffer the walk goes on from, or NULL, is
 * counted among its waiters meanwhile, so that no shrink frees it, and the
 * buffers on `*reap`, when `reap` is not NULL, go back to the heap. Returns
 * the flags of the new take. The walk reads `keep` again under the lock,
 * since anything may have changed it but its address.
 */
static uint32_t walk_pause(struct bbuf *keep, struct bbuf **reap, uint32_t flags)
{
    if (keep) {
        keep->waiters++;
    }
    cache_unlock(flags);
    if (reap) {
        buffers_reap(reap);
    }
    flags = cache_lock();
    if (keep) {
        keep->waiters--;
    }
    return flags;
}

/**
 * The buffer after `b` on the list of all buffers, for a walk of the list
 * under `cache_spin`, taken with `*flags`, that lets the lock go every
 * WALK_BATCH buffers, counted in `*n` (`walk_pause`). The buffer returned is
 * kept meanwhile, so no shrink takes it off the list; a buffer made
 * meanwhile goes on at the list's head, behind the walk.
 */
static struct bbuf *bufs_next(struct bbuf *b, uint32_t *n, uint32_t *flags)
{
    struct bbuf *next = b->next;

    if (next && ++*n % WALK_BATCH == 0) {
        *flags = walk_pause(next, 0, *flags);
    }
    return next;
}

/** Whether the buffers outnumber the index's buckets with no move under
 * way, for the caller to call `index_fit` once `cache_spin`, held, is let
 * go. */
static int index_due(void)
{
    return !bhash_from && nbufs > bhash_size && nbufs >= bhash_retry;
}

/**
 * Give the index a bucket for each buffer the limit allows, once the
 * buffers outnumber its buckets: a table from the heap, every keyed buffer
 * moved to it a bucket of the old table at a time, and the old table given
 * back unless it is the first. The table is taken and the old one given
 * back with `cache_spin` let go, since a free of pages flushes every
 * processor's translations (`kfree_pages`), and the move lets the lock go
 * every WALK_BATCH buckets and buffers (`walk_pause`). A second caller
 * while a move is under way leaves it to the first. Called without
 * `cache_spin`.
 */
static void index_fit(void)
{
    uint32_t flags = cache_lock();
    uint32_t most = bcache_limit(), size = bhash_size, shift = bhash_shift;
    uint32_t pages, from_pages = 0, n = 0;
    struct bbuf **table, **from;

    if (!index_due()) {
        cache_unlock(flags);
        return;
    }
    if (most < nbufs) {
        most = nbufs;
    }
    while (size < most && size < BHASH_MOST) {
        size <<= 1;
        shift++;
    }
    if (size == bhash_size) {
        cache_unlock(flags);
        return;
    }
    cache_unlock(flags);
    pages = (uint32_t)((size * sizeof(*table) + PAGE_SIZE - 1) / PAGE_SIZE);
    table = kalloc_pages_try(pages, 0);
    if (table) {
        k_memset(table, 0, (size_t)pages * PAGE_SIZE);
    }
    flags = cache_lock();
    if (!table) {
        bhash_retry = nbufs * 2u;
        cache_unlock(flags);
        return;
    }
    if (bhash_from || bhash_size >= size) {
        cache_unlock(flags);
        kfree_pages(table, pages);
        return;
    }
    bhash_from = bhash;
    from_shift = bhash_shift;
    from_moved = 0;
    bhash = table;
    bhash_size = size;
    bhash_shift = shift;
    while (from_moved < (1u << from_shift)) {
        struct bbuf *b = bhash_from[from_moved];

        bhash_from[from_moved++] = 0;
        while (b) {
            struct bbuf *next = b->hnext;
            uint32_t h = bucket_in(b->dev, b->blk, bhash_shift);

            stat_visits++;
            n++;
            b->hnext = bhash[h];
            bhash[h] = b;
            b = next;
        }
        if (++n >= WALK_BATCH) {
            n = 0;
            flags = walk_pause(0, 0, flags);
        }
    }
    from = bhash_from;
    if (from != bhash_first) {
        from_pages =
            (uint32_t)((((size_t)1 << from_shift) * sizeof(*table) + PAGE_SIZE - 1) / PAGE_SIZE);
    }
    bhash_from = 0;
    cache_unlock(flags);
    if (from_pages) {
        kfree_pages(from, from_pages);
    }
}

/** The pid that holds a buffer for the caller: the current process, or 0
 * with no process current. */
static int caller_pid(void)
{
    return current_proc ? (int)current_proc->pid : 0;
}

/*
 * The holds.
 *
 * The buffers a process holds are on a list of its own, so the hold rules,
 * checked at every acquisition, read the few it holds and not every buffer
 * in the cache, which runs to thousands on a machine with memory.
 */

/** The head of the caller's list of held buffers. */
static struct bbuf **held_list(void)
{
    if (current_proc) {
        return &current_proc->bcache_held;
    }
    return &kernel_held;
}

/** Mark `b`, which nobody holds, held by the caller and put it on the
 * caller's list; `cache_spin` is held. */
static void hold(struct bbuf *b)
{
    struct bbuf **head = held_list();

    b->holder = caller_pid();
    b->hold_next = *head;
    *head = b;
}

/** Mark `b`, which the caller holds, held for a write-out, and count it in its
 * device (`writes_out`) until `unhold`; `cache_spin` is held. */
static void mark_writing(struct bbuf *b)
{
    b->writing = 1;
    b->dev->writes_out++;
}

/** `hold` for a write-out, which stores nothing in `b` until it lets it go,
 * so that readers may share it meanwhile; `cache_spin` is held. */
static void hold_writing(struct bbuf *b)
{
    hold(b);
    mark_writing(b);
}

static int write_barred(const struct bbuf *b);
static void check_sync_holds(const struct bbuf *b, block_device_t *dev);

/* The mark in a buffer's `readers` that its last reader must take
 * `cache_spin` to leave, since someone waits for the readers' end or passed
 * the buffer over for them. */
#define READERS_TOLD 0x80000000u

/** Whether others read `b` in place (`bcache_share`), under `cache_spin`,
 * which new readers take. The last of those found leaves under it too
 * (READERS_TOLD) and does what the end of a hold does. */
static int shared(struct bbuf *b)
{
    uint32_t seen = b->readers;

    while (seen != 0 && !(seen & READERS_TOLD)) {
        uint32_t was = arch_atomic_cmpxchg(&b->readers, seen, seen | READERS_TOLD);

        if (was == seen) {
            return 1;
        }
        seen = was;
    }
    return seen != 0;
}

/** Whether `b` is held, or read in place (`shared`). `cache_spin` is held. */
static int taken(struct bbuf *b)
{
    return b->holder != -1 || shared(b);
}

/* A wait for a buffer: it keeps the buffer alive and names the hold whose end
 * it awaits, or, on the buffer's queue of turns, the caller's place in it. */
struct buffer_wait {
    struct bbuf *buf;         /* counted in its waiters until the wait or the turn
                               * ends, or NULL */
    uint64_t releases;        /* the release count when the held buffer was met */
    struct buffer_wait *next; /* the turn after this one, the first after the last */
    block_device_t *dev;      /* the buffer's key when the turn was asked for */
    uint64_t blk;
    int pid;    /* whose turn it is */
    int stores; /* it takes the buffer to store in it, and so waits for the
                 * readers too; clear for a write-out */
};

/** Whether `turn` is at the block that the buffer `b` has now: a turn left at
 * an earlier block of the buffer is not, nor is one that has ended. */
static int turn_at(const struct buffer_wait *turn, const struct bbuf *b)
{
    return turn->buf == b && turn->dev == b->dev && turn->blk == b->blk;
}

/** The turn `b`'s queue has come to, or NULL with none asked for at the block
 * `b` has now: a turn left from an earlier block of the buffer is passed over,
 * so that it keeps nobody from this one. `cache_spin` is held. */
static struct buffer_wait *turn_first(const struct bbuf *b)
{
    struct buffer_wait *turn = b->turns;

    if (!turn) {
        return 0;
    }
    do {
        turn = turn->next;
        if (turn_at(turn, b)) {
            return turn;
        }
    } while (turn != b->turns);
    return 0;
}

/** Whether the turn at `b` is another process's; `cache_spin` is held. */
static int turn_of_other(const struct bbuf *b)
{
    const struct buffer_wait *first = turn_first(b);

    return first && first->pid != caller_pid();
}

/** Whether a caller that may change `b`, or take its buffer, has to wait: it
 * is taken (`taken`), or the turn is another's (`turn_of_other`). `cache_spin`
 * is held. */
static int barred(struct bbuf *b)
{
    return taken(b) || turn_of_other(b);
}

/** Count in `fit_gos` that `b`, let go or at the end of a turn, may be a
 * miss's again, when it is not kept for a fill or by a journal and is clean or
 * dirty with a write that is not barred, and count the change; `cache_spin` is
 * held. */
static void fit_go(const struct bbuf *b)
{
    if (b != fill_keep && !journal_bars(b) && !(b->dirty && write_barred(b))) {
        fit_gos++;
    }
    stat_ready++;
}

/** Take `b` off the caller's list and mark it unheld (`fit_go`);
 * `cache_spin` is held. */
static void unhold(struct bbuf *b)
{
    struct bbuf **link;

    fit_go(b);

    for (link = held_list(); *link; link = &(*link)->hold_next) {
        stat_visits++;
        if (*link == b) {
            *link = b->hold_next;
            break;
        }
    }
    b->hold_next = 0;
    b->holder = -1;
    if (b->writing) {
        b->writing = 0;
        b->dev->writes_out--;
    }
    b->releases++;
}

/**
 * Let go of `b`, held by the caller, and wake whoever waits for it, under
 * `cache_spin`, which the caller keeps until the wakes are made: once the
 * lock goes, an unheld buffer whose waiters have left may be freed by a
 * shrink (`buffers_reap`), so a wake after it would touch freed memory.
 * Linux's `unlock_buffer` wakes while the holder still has its reference
 * (fs/buffer.c:75-80, `brelse` after it), and wakes only a queue with a
 * sleeper (`__wake_up_bit`, kernel/sched/wait_bit.c:121-127); every
 * sleeper here is counted in `waiters` under the lock before it sleeps, so
 * a buffer with none needs no wake. The processors the wakes interrupt are
 * added to `*cpus`, for `sched_kick_cpus` once the lock is let go, as
 * `wq_wake_all_deferred` asks.
 */
static void unhold_wake(struct bbuf *b, uint64_t *cpus)
{
    unhold(b);
    if (b->waiters > 0) {
        wq_wake_all_deferred(&b->wq, cpus);
    }
}

/**
 * Read `sectors` sectors of `dev` at `lba` into `buf` for a miss: the request
 * waits on its own completion, as Linux's `submit_bio_wait`
 * (block/bio.c:1469-1481). 0, or the request's error.
 */
static int device_read(block_device_t *dev, uint64_t lba, uint32_t sectors, void *buf)
{
    return block_request(dev, 0, lba, sectors, buf);
}

/** Panic when the caller, taking block `blk` of `dev`, would break a rule
 * that keeps holders out of deadlock; called before a wait or a fill. A
 * violation is a driver defect, not a runtime condition.
 *
 * Blocks of one device are taken in order, so two processes holding one each
 * cannot each be waiting for the other's. A second device is allowed only
 * downward: a device that is under everything the caller holds, which is what
 * a loop device's transfer does when it reads or writes the file it is made
 * of. Downward is the only direction there is, since the chain of backing
 * devices has no cycle in it, so the same argument holds across devices as
 * within one. And no caller holds more than `BCACHE_HOLD_MAX` buffers at once.
 *
 * The transfer runs in the thread that reached the loop device, with that
 * device's buffers held, so it enters only the file system its file is on:
 * the name cache's deferred puts, which would enter the file system of any
 * mount, the one on the loop device among them, wait for a thread outside a
 * transfer (`dcache_drain`).
 *
 * Before a panic the record names the two blocks, and each device by its
 * size in sectors and its depth in the chain (`block_depth`).
 */
static void check_hold_rules(block_device_t *dev, uint64_t blk)
{
    int held = 0;
    const struct bbuf *b;

    for (b = *held_list(); b; b = b->hold_next) {
        stat_visits++;
        if (!b->dev) {
            continue;
        }
        held++;
        if (b->dev != dev) {
            if (!block_is_below(dev, b->dev)) {
                klog(KLOG_CRIT, "bcache",
                     "hold rule: block %lu of %lu sectors at depth %d taken, block %lu of %lu "
                     "sectors at depth %d held",
                     (unsigned long)blk, (unsigned long)dev->sector_count, block_depth(dev),
                     (unsigned long)b->blk, (unsigned long)b->dev->sector_count,
                     block_depth(b->dev));
                k_panic("bcache: hold rule: a block on a device that is not under the ones held");
            }
            continue;
        }
        if (b->blk >= blk) {
            klog(KLOG_CRIT, "bcache",
                 "hold rule: block %lu taken, block %lu held, of %lu sectors at depth %d",
                 (unsigned long)blk, (unsigned long)b->blk, (unsigned long)dev->sector_count,
                 block_depth(dev));
            k_panic("bcache: hold rule: a block taken that is not above every held block");
        }
    }
    if (held >= BCACHE_HOLD_MAX) {
        k_panic("bcache: hold rule: a fifth buffer taken");
    }
}

/**
 * Whether a dirty buffer of `victim` may be written while this caller holds
 * what it holds, on the way to a buffer of `filling`.
 *
 * Writing a buffer re-enters its device, and a device with a backing reaches
 * this cache again to do it. That is allowed only where the hold rules allow
 * it: the backing must be under everything held, the victim included. A
 * victim that fails this is passed over, and another buffer takes the
 * eviction, which is why this answers instead of stopping the machine.
 *
 * The caller needs room for two more holds, the victim, held for the write,
 * and the block the write takes on the device under it; with less, another
 * victim is chosen rather than the fifth buffer stopping the machine. And
 * the locks, which this cache cannot see: writing such a buffer goes through
 * the file system holding its file and takes that mount's lock, so a caller
 * that already holds a mount's lock could wait for a lock another caller
 * holds while that one waits for this one. Its own chain is what it may
 * write: a volume on a loop device evicting the device's own buffers is the
 * ordinary case, and the ordering rules cover it.
 *
 * A thread that commits a journal, or has a handle open on one, counts as the
 * holder of a file lock its whole time (`file_locks`, process.h). The write of
 * a device that stands on that volume may open a handle there, which waits for
 * the commit, and so for this thread. The thread of the journal above writes
 * its own device's blocks here (`filling`), whose handles below wait for the
 * commit below and for nothing of its own.
 */
static int victim_may_be_written(block_device_t *victim, block_device_t *filling)
{
    int held = 0;
    const struct bbuf *b;

    if (!victim || !victim->backing) {
        return 1;
    }
    for (b = *held_list(); b; b = b->hold_next) {
        stat_visits++;
        if (!b->dev) {
            continue;
        }
        held++;
        if (b->dev != victim && !block_is_below(victim->backing, b->dev)) {
            return 0;
        }
    }
    if (held + 2 > BCACHE_HOLD_MAX) {
        return 0;
    }
    if (victim == filling) {
        return 1;
    }
    return !vfs_ns_held_by_caller();
}

/** Whether the observed hold ended, even if the buffer was reused before
 * this look. The wait keeps the buffer alive; `cache_spin` covers the
 * release count, including its two-word read on i686. */
static int busy_gone(void *arg)
{
    const struct buffer_wait *wait = arg;
    uint32_t flags = cache_lock();
    int gone = wait->buf->releases != wait->releases;

    cache_unlock(flags);
    return gone;
}

/** Whether the calling thread has SIGKILL pending, its own or its
 * process's; 0 with no process. */
static int caller_killed(void)
{
    return current_proc &&
           ((current_proc->sig_pending | current_proc->tg->pending) & KSIG_BIT(SIGKILL)) != 0;
}

/** The condition of a killable wait for a hold's end: `busy_gone`, or
 * SIGKILL pending, which `wq_wait_event_killable` needs of its condition. */
static int busy_gone_or_killed(void *arg)
{
    return busy_gone(arg) || caller_killed();
}

/** Sleep until the hold observed in `wait` ends, or, `killable`, until
 * SIGKILL is pending, and drop its waiter pin. No cache spinlock is held.
 * Give up `wb_lock` while sleeping, and take it again afterwards when the
 * caller held it. The caller must look up its block again, since another
 * holder may already have reused the buffer. The sleep is a wait for a
 * disk (mm/psi.h), as Linux's __wait_on_buffer sleeps in io_schedule. */
static void wait_release(struct buffer_wait *wait, int killable)
{
    int held = wb_out(), io = psi_io_enter();
    uint32_t flags;
    int done;

    if (killable) {
        (void)wq_wait_event_killable(&wait->buf->wq, busy_gone_or_killed, wait, "__wait_on_buffer");
    } else {
        (void)wq_wait_event_nointr(&wait->buf->wq, busy_gone, wait);
    }
    psi_io_leave(io);
    flags = cache_lock();
    wait->buf->waiters--;
    done = version_done(wait->buf);
    cache_unlock(flags);
    if (done) {
        version_free(wait->buf);
    }
    wb_back(held);
}

/** Sleep until the present holder releases `b`, found held under
 * `cache_spin`, taken with `flags`, and counted among its waiters from that
 * look until the wait ends, so that a shrink does not free it meanwhile;
 * `killable`, SIGKILL pending ends the wait too. Returns with `cache_spin`
 * given back; `wb_lock`, when the caller holds it, is given up for the
 * sleep, since the holder may need it to let `b` go. */
static void wait_unheld_how(struct bbuf *b, uint32_t flags, int killable)
{
    struct buffer_wait wait;

    wait.buf = b;
    wait.releases = b->releases;
    b->waiters++;
    cache_unlock(flags);
    wait_release(&wait, killable);
}

/** `wait_unheld_how` that no signal ends. */
static void wait_unheld(struct bbuf *b, uint32_t flags)
{
    wait_unheld_how(b, flags, 0);
}

/*
 * The turns.
 *
 * A wait for the end of a hold does not say who takes the buffer next: a
 * process that takes a block again at once has it before the woken one looks.
 * One that does so 100,000 times a second, as a change of files' sizes takes
 * their inodes' block, kept a sync from it for seconds. So a caller that has
 * waited asks for a turn: it goes on the buffer's queue, and whoever comes to
 * take the block after it waits behind it (`barred`), as Linux hands a folio's
 * lock to a waiter that found it taken again (`folio_wait_bit_common`,
 * mm/filemap.c:1255-1378). A get asks after TURN_PASSES waits, so that callers
 * that take one block in turn do not switch at every release, and a write-out
 * at its first, since it waits for the disk in any case.
 *
 * A turn is no hold. It keeps out who would take the block to store in it, or
 * its buffer for another block, and neither a write-out nor, while one holds
 * the block, a reader: a block is written once for each time it went dirty,
 * and nobody dirties it meanwhile. What is written, and in which order, is
 * decided as without the turn. A turn is at a block and not at its buffer,
 * which its owner's own miss may give another block meanwhile, as a write
 * through a loop device does, or a device that goes may empty: such a turn
 * keeps nobody out, and its owner asks anew for the new block (`turn_at`).
 *
 * What a block waits for (`way_to`) may be changed as fast as it is written,
 * too: an `after` waits for a table block, which others give new blocks to name
 * while those it named are written. So a write-out whose way has grown so takes
 * its turn at each block there that waits for others (`way_turns`).
 *
 * No wait closes a circle by a turn, since its owner waits for less than a
 * holder of the block may:
 *
 * * A get waits in the queue for the block's holder and its readers, as it
 *   waits without a turn, with the locks and the lower blocks it has, and
 *   takes the block when its turn comes. Whoever is behind it waits as for a
 *   holder.
 * * A write-out holds no block of the device when it waits. In its turn it
 *   waits for `wb_lock`, whose holder waits for nothing, and for requests, as
 *   it does when it holds the block for its write. It keeps the turn in a wait
 *   for another block only when that one is higher (`turns_wait`), as a holder
 *   may take only a higher one (`check_hold_rules`): whoever has the higher
 *   block waits for none below it. A turn asked for with a block held is not
 *   waited for (`way_turns`). So every wait for a block goes upward from the
 *   blocks its caller holds or has its turn at.
 * * Whoever has a block, by a hold or a turn, takes no sleeping lock of its
 *   volume, only those of a volume below a loop device, so that a caller may
 *   wait here with any it has.
 * * A journal's commit takes each block of its transaction by a get, and so has
 *   its turn at a bitmap that every allocation changes. Whoever has the block
 *   waits for no commit, since a handle is opened and a commit waited for with
 *   no buffer held (jbd2.h).
 */

/* The waits for a block's holders after which a get asks for a turn: Linux's
 * `sysctl_page_lock_unfairness` (mm/filemap.c:1089). */
#define TURN_PASSES 5

/** Whether the turn `arg` has come: it is the first of its buffer's queue and
 * nobody holds the buffer, nor reads it when the caller stores in it; or the
 * buffer has another block by now, for which the caller waits no more. */
static int turn_come(void *arg)
{
    const struct buffer_wait *turn = arg;
    struct bbuf *b = turn->buf;
    uint32_t flags = cache_lock();
    int come = !turn_at(turn, b) ||
               (turn_first(b) == turn && b->holder == -1 && (!turn->stores || !shared(b)));

    cache_unlock(flags);
    return come;
}

/** End the caller's turn, or its place in the queue, and its count in the
 * buffer's waiters; nothing with no turn asked for. Unless somebody holds the
 * buffer, whose release then wakes them, whoever waits is woken here, and the
 * end counts as a release, for who waits for one (`wait_unheld`). Called
 * without `cache_spin`. */
static void turn_end(struct buffer_wait *turn)
{
    struct bbuf *b = turn->buf;
    struct buffer_wait *before;
    uint64_t cpus = 0;
    uint32_t flags;
    int done;

    if (!b) {
        return;
    }
    flags = cache_lock();
    turn->buf = 0;
    for (before = turn; before->next != turn; before = before->next) {
    }
    before->next = turn->next;
    if (before == turn) {
        b->turns = 0;
    } else if (b->turns == turn) {
        b->turns = before;
    }
    b->waiters--;
    if (b->holder == -1) {
        fit_go(b);
        b->releases++;
        if (b->waiters > 0) {
            wq_wake_all_deferred(&b->wq, &cpus);
        }
    }
    done = version_done(b);
    cache_unlock(flags);
    sched_kick_cpus(cpus);
    if (done) {
        version_free(b);
    }
}

/** Sleep until the turn `turn` has come (`turn_come`), with `wb_lock` given up
 * meanwhile when the caller holds it, as `wait_release` sleeps. The caller
 * looks up its block again, and ends the turn once it has the block or gives
 * it up (`turn_end`). */
static void turn_wait(struct buffer_wait *turn)
{
    int held = wb_out(), io = psi_io_enter();

    (void)wq_wait_event_nointr(&turn->buf->wq, turn_come, turn);
    psi_io_leave(io);
    wb_back(held);
}

/** Put `turn` last on the queue of `b`, which is counted among its waiters
 * until the turn's end, for a caller that `stores` in it or writes it out;
 * `cache_spin` is held. */
static void turn_ask(struct buffer_wait *turn, struct bbuf *b, int stores)
{
    turn->buf = b;
    turn->dev = b->dev;
    turn->blk = b->blk;
    turn->pid = caller_pid();
    turn->stores = stores;
    turn->next = b->turns ? b->turns->next : turn;
    if (b->turns) {
        b->turns->next = turn;
    }
    b->turns = turn;
    b->waiters++;
}

/**
 * Wait for the turn `turn` at the buffer `met`, which the caller counted among
 * its waiters (`met_note`), for a caller that `stores` in it or writes it out.
 * The turn, when it is at another block, ends there first.
 */
static void turn_next(struct buffer_wait *turn, struct buffer_wait *met, int stores)
{
    struct bbuf *b = met->buf;
    uint32_t flags;

    met->buf = 0;
    if (!turn_at(turn, b)) {
        turn_end(turn);
    }
    flags = cache_lock();
    if (!turn->buf) {
        turn_ask(turn, b, stores);
    }
    b->waiters--;
    cache_unlock(flags);
    turn_wait(turn);
}

/* The turns a write-out may have at once on the way to its block: the way has
 * at most six blocks (`must_precede`), of which the first is the block itself
 * and the last waits for none. */
#define WAY_TURNS 4

/* The turns of a write-out of one block, and of the blocks on its way
 * (`way_to`). */
struct sync_turns {
    struct buffer_wait met;            /* the buffer to wait for, found held, or none */
    struct buffer_wait at;             /* at the block */
    struct buffer_wait way[WAY_TURNS]; /* at blocks that must reach the device before it */
    uint64_t since;                    /* `marks` when the call began */
    int tries;                         /* the blocks on the way dirtied since, up to WAY_TRIES */
};

/* The blocks dirtied since a write-out began that it writes or waits for on the
 * way to its block before it keeps the way from growing. Until then others go
 * on changing the block and those it waits for, as the files of a large copy
 * do; after that it takes its turn at each of them (`way_turns`), so that a
 * process which changes them and what they name faster than the disk takes them
 * cannot keep the write-out. The blocks dirty since before it began are its own
 * work, however many, and keep nobody out. */
#define WAY_TRIES 8

/** Make `turns` no turn at all, for a call that begins now; `wb_lock` is
 * held. */
static void turns_init(struct sync_turns *turns)
{
    int i;

    turns->met.buf = 0;
    turns->at.buf = 0;
    for (i = 0; i < WAY_TURNS; i++) {
        turns->way[i].buf = 0;
    }
    turns->since = marks;
    turns->tries = 0;
}

/** End every one of `turns`, for the next block or a wait of another kind. */
static void turns_end(struct sync_turns *turns)
{
    int i;

    turn_end(&turns->at);
    for (i = 0; i < WAY_TURNS; i++) {
        turn_end(&turns->way[i]);
    }
}

/** Whether the way to a write-out's block has grown as far as it may
 * (WAY_TRIES), and it takes its turn at the block `b` before it goes on. */
static int turns_due(const struct sync_turns *turns, const struct bbuf *b)
{
    return turns->tries >= WAY_TRIES && turns->at.buf != b;
}

/** Count `d`, a dirty block on the way that is written or waited for next, when
 * it went dirty since the write-out began; `wb_lock` is held. */
static void turns_count(struct sync_turns *turns, const struct bbuf *d)
{
    if (d->dirtied > turns->since && turns->tries < WAY_TRIES) {
        turns->tries++;
    }
}

/** The turn on the way at the block of the buffer `b` (`turn_at`), or with `b`
 * NULL a free one; NULL with none. */
static struct buffer_wait *way_turn(struct sync_turns *turns, const struct bbuf *b)
{
    int i;

    for (i = 0; i < WAY_TURNS; i++) {
        if (b ? turn_at(&turns->way[i], b) : !turns->way[i].buf) {
            return &turns->way[i];
        }
    }
    return 0;
}

/** Note `b`, which the caller found held under `cache_spin`, or dirty under
 * `wb_lock`, in `*met`, for a wait once it has let its own buffers go. */
static void met_note(struct bbuf *b, struct buffer_wait *met)
{
    b->waiters++;
    met->buf = b;
    met->releases = b->releases;
}

/** Forget the buffer `met` with no wait for it, whose waiters counted the
 * caller. */
static void met_drop(struct buffer_wait *met)
{
    struct bbuf *b = met->buf;
    uint32_t flags = cache_lock();
    int done;

    met->buf = 0;
    b->waiters--;
    done = version_done(b);
    cache_unlock(flags);
    if (done) {
        version_free(b);
    }
}

/**
 * Wait in turn for the buffer `turns->met` that a write-out of block `blk` of
 * its device noted: that block, which the caller `stores` in or writes out, or
 * one on its way. The other turns are kept when they are at lower blocks, since
 * whoever has the higher one waits for none below it, and end first otherwise;
 * the turn at the block itself ends too while WAY_TRIES lasts. Nothing with no
 * buffer met. The caller holds no buffer of the device; `wb_lock` is given up
 * meanwhile.
 */
static void turns_wait(struct sync_turns *turns, uint64_t blk, int stores)
{
    struct bbuf *b = turns->met.buf;
    struct buffer_wait *turn;
    int i;

    if (!b) {
        return;
    }
    for (i = 0; i < WAY_TURNS; i++) {
        turn = &turns->way[i];
        if (turn->buf && !turn_at(turn, b) && turn->blk >= b->blk) {
            turn_end(turn);
        }
    }
    if (b->blk == blk) {
        turn_next(&turns->at, &turns->met, stores);
        return;
    }
    turns_count(turns, b);
    if (turns->at.buf && (turns->at.blk >= b->blk || turns->tries < WAY_TRIES)) {
        turn_end(&turns->at);
    }
    turn = way_turn(turns, b);
    if (!turn) {
        turn = way_turn(turns, 0);
    }
    turn_next(turn ? turn : &turns->way[WAY_TURNS - 1], &turns->met, 0);
}

/** Hold `b` for the caller when nobody holds it or reads it in place and the
 * turn is no other's, under `cache_spin`: 1 when held, 0 otherwise. */
static int try_hold(struct bbuf *b)
{
    uint32_t flags = cache_lock();
    int got = !barred(b);

    if (got) {
        hold(b);
    }
    cache_unlock(flags);
    return got;
}

/** `try_hold` for a write-out (`hold_writing`). */
static int try_hold_writing(struct bbuf *b)
{
    uint32_t flags = cache_lock();
    int got = b->holder == -1;

    if (got) {
        hold_writing(b);
    }
    cache_unlock(flags);
    return got;
}

/** Sleep until the present holder releases `b`, unless the caller holds
 * it or nobody holds it now: 1 after a wait, 0 with nothing done. */
static int wait_other(struct bbuf *b)
{
    uint32_t flags = cache_lock();

    if (b->holder == -1 || b->holder == caller_pid()) {
        cache_unlock(flags);
        return 0;
    }
    wait_unheld(b, flags);
    return 1;
}

/* What a sync writes and how. */
struct sync_scope {
    uint64_t owner;  /* the owner whose blocks it writes, or 0 for all */
    uint64_t since;  /* the last `dirtied` it owes, or 0 for any */
    uint32_t flags;  /* the request flags of a run */
    int hold;        /* it leaves the device's last blocks for a later sync */
    int hold_afters; /* and its `after` blocks, which a `first` left must precede */
    int reclaim;     /* it leaves what a reclaim may not write (`write_barred`) */
    unsigned levels; /* remaining rounds that may flush for the next level */
    int only;        /* it writes the blocks `bcache_entry_only` noted alone, */
    uint64_t but;    /* and not this one, or ~0 */
    int balance;     /* it ends once the cache is under the dirty limit */
    int passes;      /* it passes over a block that another process holds */
    uint64_t files;  /* the last `dirtied` of a file's data that it owes, or 0
                        for any */
};

/** Whether `b` is a block its device writes last (`bcache_sync_last`). */
static int block_last(const struct bbuf *b)
{
    return b->dev->sync_last && b->dev->sync_last(b->dev->sync_last_arg, b->blk);
}

/** Whether the block `t` of the class `block_last` names may name blocks
 * tagged `owner` (`bcache_sync_last`): 0, BCACHE_NAMES_NEW, or
 * BCACHE_NAMES_OLD when the device has been given all of them. */
static int last_names(const struct bbuf *t, uint64_t owner)
{
    block_device_t *dev = t->dev;

    return dev->sync_names ? dev->sync_names(dev->sync_last_arg, t->blk, owner) : BCACHE_NAMES_NEW;
}

/** Whether `b` names other blocks, which reach the device before it: a
 * block its device writes last, or a pointer block (`bcache_dirty_pointer`). */
static int names_blocks(const struct bbuf *b)
{
    return b->level > 0 || block_last(b);
}

/** Whether `b` waits for other dirty blocks by the rules of the classes:
 * an `after`, or a block that names others. */
static int follows_classes(const struct bbuf *b)
{
    return b->order == BCACHE_ORDER_AFTER || names_blocks(b);
}

/** Whether `b` may wait by orders (`bcache_order_after`): an older image of
 * its block is not yet written, or it keeps waits, met or not, or is to follow
 * the directories' blocks the disk has answered (`bcache_after_names`). */
static int ordered(const struct bbuf *b)
{
    return b->older != 0 || b->after_names || (b->waits && b->waits->n > 0);
}

/** Whether `b` may wait for other dirty blocks before its write, by the
 * classes or by orders. */
static int follows(const struct bbuf *b)
{
    return follows_classes(b) || ordered(b);
}

/*
 * The parts of blocks written last that a write of a block in part put on
 * the device (`bcache_sync_slot`), a record a block: its device and number,
 * its first owner and how many it has, and for each owner the mark past
 * which its part, as it stood at that mark or any before, is on the device,
 * or 0. A write in part carries a part as the cache holds it, with the block
 * held, so the part as it stood at any mark up to the write's is on the
 * device after it, and stays there: any later write of the block carries
 * that part as it stood then or later, since the write in part is made only
 * when no older image of the block is left. An order on such a part
 * (`bcache_order_slot`) is met by the record (`wait_way`). The oldest record
 * gives way to a new block's, and its orders wait for the block's whole
 * write again. Under `wb_lock`.
 */
#define SLOT_RECORDS 16
#define SLOT_MOST    (BCACHE_BLOCK_BYTES / BCACHE_SLOT_LEAST)
static struct slot_record {
    block_device_t *dev; /* NULL: free */
    uint64_t blk;
    uint64_t first;          /* the owner of the block's first part */
    uint32_t count;          /* the owners from `first` on */
    uint32_t used;           /* `slot_uses` at its last write, for the one to give way */
    uint64_t met[SLOT_MOST]; /* each owner's mark, as above */
} slot_records[SLOT_RECORDS];
static uint32_t slot_uses;

/** The record of block `blk` of `dev` (`slot_records`), or NULL. */
static struct slot_record *slot_find(const block_device_t *dev, uint64_t blk)
{
    int i;

    for (i = 0; i < SLOT_RECORDS; i++) {
        if (slot_records[i].dev == dev && slot_records[i].blk == blk) {
            return &slot_records[i];
        }
    }
    return 0;
}

/** Whether a write of block `blk` of `dev` in part put on the device
 * `owner`'s part as it stood at mark `k` (`slot_records`). */
static int slot_met(const block_device_t *dev, uint64_t blk, uint64_t owner, uint64_t k)
{
    const struct slot_record *r = slot_find(dev, blk);

    return r && owner >= r->first && owner - r->first < r->count && r->met[owner - r->first] > k;
}

/** Forget the records of `dev`'s blocks, whose device goes or whose
 * buffers are dropped: a device made later at the same address has none. */
static void slot_forget(const block_device_t *dev)
{
    int i;

    for (i = 0; i < SLOT_RECORDS; i++) {
        if (slot_records[i].dev == dev) {
            slot_records[i].dev = 0;
        }
    }
}

/**
 * The image or dirty buffer to write first for the wait `w`: the oldest
 * of its block not yet written, when that one went dirty at or before the
 * mark the wait names, and NULL when the block as it stood then is on the
 * device, as it is for a wait with no buffer, made met, and for a wait on
 * an owner's part that a write in part put on the device (`slot_met`), as
 * it stood at the mark or at the block's last change before it. A
 * buffer keyed to another block since was clean when it was taken, and so
 * written. `wb_lock` is held, which keeps a dirty buffer's key and the
 * images of a block.
 */
static struct bbuf *wait_way(const struct bcache_wait *w)
{
    struct bbuf *v = w->t;

    if (!v || v->dev != w->dev || v->blk != w->blk || v->version) {
        return 0;
    }
    if (w->owner && slot_met(w->dev, w->blk, w->owner, w->k < v->touched ? w->k : v->touched)) {
        return 0;
    }
    while (v->older) {
        v = v->older;
    }
    return v->dirty && v->dirtied <= w->k ? v : 0;
}

/** The first of the waits of `b` not met (`wait_way`), or NULL. `wb_lock` is
 * held. */
static struct bbuf *wait_before(const struct bbuf *b)
{
    uint32_t i;

    for (i = 0; b->waits && i < b->waits->n; i++) {
        struct bbuf *v = wait_way(&b->waits->w[i]);

        if (v) {
            return v;
        }
    }
    return 0;
}

/** What `b` waits for by orders: the next older image of its block, or the
 * first of its waits not met, or NULL. `wb_lock` is held. */
static struct bbuf *order_before(const struct bbuf *b)
{
    return b->older ? b->older : wait_before(b);
}

/* What the rules of the classes read of a block that may have to reach the
 * device before another (`must_precede`), kept apart from its buffer so
 * that the list of unflushed writes can judge a block written since. */
struct block_class {
    uint64_t dirtied; /* the mark at which it went dirty */
    uint64_t owner;
    int level;
    int order;
    int entry;
    int last;    /* a block its device writes last (`block_last`) */
    int written; /* answered by the disk, and not flushed since (`unflushed`) */
};

/** Fill `c` with the class of the dirty block `d`. */
static void class_of(const struct bbuf *d, struct block_class *c)
{
    c->dirtied = d->dirtied;
    c->owner = d->owner;
    c->level = d->level;
    c->order = d->order;
    c->entry = d->entry;
    c->last = block_last(d);
    c->written = 0;
}

/** The rules of `must_precede` for a block of class `c` of `b`'s device
 * and another block than `b`. An owner's block the disk has answered and not
 * flushed precedes a block written last that names the owner at all: the
 * file system counts a block written once it is answered, and calls the
 * names old (BCACHE_NAMES_OLD) while a loss of power can still take it. */
static int class_precedes(const struct block_class *c, const struct bbuf *b, int last)
{
    int names;

    if (c->dirtied > b->touched || c->entry) {
        return 0;
    }
    if (b->order == BCACHE_ORDER_AFTER && c->order == BCACHE_ORDER_FIRST) {
        return 1;
    }
    if (c->order == BCACHE_ORDER_AFTER || c->last) {
        return 0;
    }
    if (last) {
        names = c->owner == 0 ? BCACHE_NAMES_NEW : last_names(b, c->owner);
        return names == BCACHE_NAMES_NEW || (names && c->written);
    }
    if (b->order == BCACHE_ORDER_AFTER) {
        return 0;
    }
    if (c->owner == b->owner) {
        return c->level < b->level;
    }
    return c->owner == 0 && c->level == 0;
}

/**
 * Whether the dirty block `d` must reach the device before `b`, which
 * `follows`, with `last` saying whether `b` is a block written last. Only a
 * block dirty since before `b`'s last mark can be what that mark wrote into
 * `b`: a `first` before an `after`; before a block written last any block
 * it may name, one not of its class nor an `after`, shared or of an owner
 * the block names; and before a pointer block that is no `after` a block of
 * its owner below its level, of neither class, and before one of a file's
 * tree a shared block that is no pointer block, such as the bitmap that
 * took a block the pointer block names.
 *
 * Each rule leads to a higher rank: a shared block that names nothing, then
 * a pointer block's level, then the class written last, then the `after`
 * class. So a chain of waits has at most six blocks and never comes back to
 * one.
 */
static int must_precede(const struct bbuf *d, const struct bbuf *b, int last)
{
    struct block_class c;

    if (d == b || d->dev != b->dev) {
        return 0;
    }
    class_of(d, &c);
    return class_precedes(&c, b, last);
}

/** The earliest dirtied block of `list` that must reach the device before
 * the dirty block `b` (`must_precede`), or NULL. The walk reads the list
 * from its tail as far as `b`'s last mark. */
static struct bbuf *earliest_before(const struct dirty_list *list, const struct bbuf *b, int last)
{
    struct bbuf *d;

    for (d = list->tail; d && d->dirtied <= b->touched; d = d->dirty_prev) {
        stat_visits++;
        if (must_precede(d, b, last)) {
            return d;
        }
    }
    return 0;
}

/**
 * The owners whose buckets of the index (`kin_of`) hold what the dirty block
 * `b`, which names others, may wait for, from `*first` on; returns how many,
 * at most KIN_BUCKETS, each bucket once. A pointer block waits for blocks of
 * its own owner, or for shared ones alone when it is shared, and a block
 * written last for those of the owners it may name (`last_names`), which
 * the device bounds (`bcache_sync_owners`); without the bound, for every
 * owner.
 */
static uint64_t kin_owners(const struct bbuf *b, int last, uint64_t *first)
{
    block_device_t *dev = b->dev;
    uint64_t count;

    if (!last) {
        *first = b->owner;
        return b->owner != 0;
    }
    if (!dev->sync_names) {
        *first = 0;
        return KIN_BUCKETS;
    }
    if (!dev->sync_owners || !dev->sync_owners(dev->sync_last_arg, b->blk, first, &count) ||
        count > KIN_BUCKETS) {
        *first = 0;
        count = KIN_BUCKETS;
    }
    return count;
}

/** The earliest dirtied block of the list `kin` of the index that must
 * reach the device before the dirty block `b` (`must_precede`) and went
 * dirty before `best`, else `best`. */
static struct bbuf *kin_earliest(const struct dirty_list *kin, const struct bbuf *b, int last,
                                 struct bbuf *best)
{
    struct bbuf *d;

    for (d = kin->tail; d && d->dirtied <= b->touched && (!best || d->dirtied < best->dirtied);
         d = d->kin_prev) {
        stat_visits++;
        if (must_precede(d, b, last)) {
            return d;
        }
    }
    return best;
}

/** The earliest dirtied block of the other list than the firsts that must
 * reach the device before the dirty block `b`, which names others, or NULL:
 * the earliest of the index's shared list and of its owners' buckets
 * (`kin_owners`). */
static struct bbuf *kin_before(const struct bbuf *b, int last)
{
    struct bbuf *best = kin_earliest(&kin_shared, b, last, 0);
    uint64_t first, i, count = kin_owners(b, last, &first);

    for (i = 0; i < count; i++) {
        best = kin_earliest(&kin_owned[(first + i) % KIN_BUCKETS], b, last, best);
    }
    return best;
}

/** Another block that must reach the device before the dirty block `b`, or
 * NULL: the first of its waits not met, else the earliest dirtied block of the
 * classes' rules (`must_precede`). An `after` alone waits only for the first
 * class; a block that names others reads the index of the other list too
 * (`kin_before`). */
static struct bbuf *other_before(const struct bbuf *b)
{
    struct bbuf *d = wait_before(b), *e;
    int last;

    if (d || !follows_classes(b)) {
        return d;
    }
    last = block_last(b);
    d = earliest_before(&firsts, b, last);
    e = names_blocks(b) ? kin_before(b, last) : 0;
    return !d || (e && e->dirtied < d->dirtied) ? e : d;
}

/** What must reach the device before the dirty block `b`, or NULL: the next
 * older image of its block, else another block (`other_before`). */
static struct bbuf *first_before(const struct bbuf *b)
{
    if (!b->dirty) {
        return 0;
    }
    return b->older ? b->older : other_before(b);
}

/** The block to write next on the way to `b`: what `b` waits for, or what
 * that waits for in turn, or NULL when `b` may be written now. */
static struct bbuf *way_to(const struct bbuf *b)
{
    struct bbuf *d = first_before(b), *e;
    uint32_t steps = 0;

    while (d && (e = first_before(d)) != 0) {
        d = e;
        if (++steps > ndirty) {
            klog(KLOG_CRIT, "bcache", "order: blocks wait for each other at block %d", (int)d->blk);
            return d;
        }
    }
    return d;
}

/** Count the block `last`, the next to write on the way to a write-out's block
 * (`turns_count`), and say whether `way_turns` has something to do: the way has
 * grown as far as it may, or a wait left a turn on it. `turns` NULL asks for
 * no turns. `wb_lock` is held. */
static int way_grown(struct sync_turns *turns, const struct bbuf *last)
{
    int i, left = 0;

    if (!turns) {
        return 0;
    }
    turns_count(turns, last);
    for (i = 0; i < WAY_TURNS; i++) {
        left |= turns->way[i].buf != 0;
    }
    return left || turns->tries >= WAY_TRIES;
}

/**
 * Keep the way to a write-out's block from growing further (`way_grown`): take
 * the caller's turn at each block of it that waits for others, from `first`,
 * which the write-out's block waits for, down to `last`, the next to write, and
 * end its turns at blocks written since. The writes are decided as before; a
 * block with the turn at it names no more until its own. No wait is made, so
 * the caller may hold its block. `wb_lock` is held.
 */
static void way_turns(struct sync_turns *turns, struct bbuf *first, const struct bbuf *last)
{
    struct bbuf *way[WAY_TURNS], *d;
    struct buffer_wait *turn;
    uint32_t flags;
    int n = 0, i, k;

    d = turns->tries < WAY_TRIES ? 0 : first;
    while (d && d != last && n < WAY_TURNS) {
        way[n++] = d;
        d = first_before(d);
    }
    for (i = 0; i < WAY_TURNS; i++) {
        turn = &turns->way[i];
        for (k = 0; k < n && !turn_at(turn, way[k]); k++) {
        }
        if (k == n && !turn_at(turn, last)) {
            turn_end(turn);
        }
    }
    for (i = 0; i < n; i++) {
        turn = way_turn(turns, 0);
        if (turn && !way_turn(turns, way[i])) {
            flags = cache_lock();
            turn_ask(turn, way[i], 0);
            cache_unlock(flags);
        }
    }
}

/** Whether the dirty `b` may name data the disk refused, so that a write of it
 * has a copy without those names (`names_hide`) and leaves it dirty: a pointer
 * block of the lowest level or a block written last, on a device without a
 * journal while it lacks such data. */
static int names_lost(const struct bbuf *b)
{
    const block_device_t *dev = b->dev;

    return dev->nrefused != 0 && dev->names && !dev->journal_wrote &&
           (b->level == 1 || block_last(b));
}

/** Whether a write of `b` is kept from an eviction, a shrink or a reserve:
 * its own last write failed, or one would leave it dirty (`names_lost`), its
 * device's writes are halted, or a write of its device failed and it is a block
 * that names others, which may name the block that failed. */
static int write_barred(const struct bbuf *b)
{
    return b->write_failed || names_lost(b) || (b->dev->flags & BLOCK_WRITES_HALTED) ||
           ((b->dev->flags & BLOCK_WRITE_FAILED) && (names_blocks(b) || ordered(b)));
}

/** Whether a write of `scope` leaves `b` for a later one: the reclaim's
 * barred blocks, the blocks a sync's first round holds back, and files' data
 * younger than the sync of their volume (`bcache_sync_volume`). */
static int sync_leaves(const struct bbuf *b, const struct sync_scope *scope)
{
    if (scope->reclaim && write_barred(b)) {
        return 1;
    }
    if (scope->files && b->dirtied > scope->files && (b->owner || b->mixed) && !b->journal) {
        return 1;
    }
    return scope->hold && (block_last(b) || (scope->hold_afters && b->order == BCACHE_ORDER_AFTER));
}

/** The volume on `dev` has failed. Without a journal each later sync tries what
 * is dirty again, and the data that the disk refused before goes with it, as
 * the disk may have refused everything for a while. Both locks are held. */
static void refused_dirty(block_device_t *dev)
{
    struct bbuf *b, *next;

    for (b = dev->journal_wrote ? 0 : dev->refused; b; b = next) {
        uint32_t sectors = b->refused, file = 0, i;
        int was = b->dirty;

        next = b->refused_next;
        if (!sectors) {
            continue;
        }
        for (i = 0; file == 0; i++) {
            file = (sectors & (1u << i)) ? b->file[i / BCACHE_FILE_SECTORS] : 0;
        }
        refused_set(b, 0, b->missing);
        sectors_dirty(b, sectors);
        b->mixed =
            (was && (b->mixed || b->owner != file)) || sectors_of(b, sectors, file) != sectors;
        b->owner = b->mixed ? 0 : file;
        kin_update(b);
        if (!barred(b)) {
            fit_go(b);
        }
    }
}

/**
 * Mark `dev` as failed in a write, and with it `b`, the first buffer of the
 * request that failed, or NULL for a flush, under `cache_spin`, since a
 * release reads both (`write_barred`); `wb_lock` is held. Without a journal
 * what the disk refused goes again (`refused_dirty`).
 */
static void write_failed_mark(block_device_t *dev, struct bbuf *b)
{
    uint32_t flags = cache_lock();

    dev->flags |= BLOCK_WRITE_FAILED;
    if (dev->flags & BLOCK_RECOVERING) {
        dev->flags |= BLOCK_WRITES_HALTED;
    }
    if (b) {
        b->write_failed = 1;
        b->nameless = 0; /* the device may have it */
    }
    refused_dirty(dev);
    cache_unlock(flags);
}

/* The requests in a row that a device refuses before the cache asks for what is
 * left once, and in the request it is in, and no more for each buffer alone:
 * a disk that refuses all of them is no better for being asked twice. */
#define REFUSED_ROW 8u

/**
 * Whether a request of `dev` that has just failed, with a file's data in it, is
 * that data's loss alone and no failure of the volume: its file system asks for
 * that (`bcache_refusals`) and agrees, no write of the device has failed
 * otherwise, it is not gone, halted or under repair, and what it refused so far
 * leaves the cache three quarters. `*row` receives the requests refused in a
 * row, this one counted. `wb_lock` is held.
 */
static int data_alone(block_device_t *dev, uint32_t *row)
{
    const uint32_t bars = BLOCK_WRITE_FAILED | BLOCK_GONE | BLOCK_WRITES_HALTED | BLOCK_RECOVERING;

    if (!dev->refusal || (dev->flags & bars) || dev->nrefused >= bcache_limit() / 4u) {
        return 0;
    }
    if (dev->refused_at != dev->stats.writes) {
        dev->refused_at = dev->stats.writes;
        dev->refused_row = 0;
    }
    *row = ++dev->refused_row;
    return dev->refusal(dev->refusal_arg);
}

/** The disk has refused `sectors` of `b`, all of them files' data, which stood
 * so at the mark `version`: no write takes them again, unless `b` was marked
 * since or the volume failed meanwhile (`refused_dirty`). The file system is
 * told last, since a work that it started at the failure may have looked
 * before. `wb_lock` is held, and `b`. */
static void data_refused(struct bbuf *b, uint32_t sectors, uint64_t version)
{
    uint32_t flags = cache_lock();
    block_device_t *dev = b->dev;
    int set = dev && !b->discard && b->touched == version && b->dirty &&
              (dev->journal_wrote || !(dev->flags & BLOCK_WRITE_FAILED));

    if (set) {
        sectors &= valid_sectors(b);
        b->refusal = ++dev->refusals;
        refused_set(b, b->refused | sectors, b->missing | (sectors & b->unhad));
        b->untold |= sectors;
        b->alone = 0;
        if (dev->journal_wrote) {
            sectors_clean(b, sectors);
        } else {
            set_clean(b);
            b->order = 0;
        }
    }
    cache_unlock(flags);
    if (set && !dev->refusal(dev->refusal_arg)) {
        flags = cache_lock();
        refused_dirty(dev);
        cache_unlock(flags);
    }
}

/** A run with a file's data in it has failed: `b` of it goes again alone, or,
 * when the disk refuses all it is asked (`row`), its `sectors`, data alone, are
 * `data_refused` as they stood at the mark `version`. `wb_lock` is held, and
 * `b`. */
static void data_again(struct bbuf *b, uint32_t sectors, uint64_t version, uint32_t row)
{
    sectors &= valid_sectors(b);
    if (row >= REFUSED_ROW && sectors_of(b, sectors, 0) == sectors) {
        data_refused(b, sectors, version);
    } else {
        b->alone = 1;
    }
}

/*
 * The images of a block (`version`): its bytes as they stood when a change
 * that carries orders came to them while an order waited for them
 * (`bcache_change`). An image is a buffer of its own, from the heap, on the
 * dirty lists with the marks, class, owner and level the block had then,
 * but keyed to nothing: a lookup finds the keyed buffer, whose bytes are
 * the newest, and a block's images, oldest first, are written before it
 * (`order_before`), those whose waits are met in one write of the newest of
 * them (`newest_ready`). A written image is retired, taken off its block's
 * chain, and goes back to the heap at the end of its last hold or wait,
 * whichever comes last (`let_go`, `wait_release`).
 */

/** Take the image `v` off its block's chain and mark it retired, written or
 * dropped. `cache_spin` and `wb_lock` are held. */
static void version_retire(struct bbuf *v)
{
    if (v->version != 1) {
        return;
    }
    if (v->newer) {
        v->newer->older = v->older;
    }
    if (v->older) {
        v->older->newer = v->newer;
    }
    v->older = 0;
    v->newer = 0;
    v->version = 2;
}

/** Whether the retired image `v` may go back to the heap: nobody holds it
 * or waits for it. `cache_spin` is held. */
static int version_done(const struct bbuf *v)
{
    return v->version == 2 && v->holder == -1 && v->waiters == 0;
}

/**
 * Drop the images of the keyed buffer `b`, unwritten, for a device that has
 * gone or an unmount that gives up its dirty buffers: each is made clean
 * and retired, and one nobody holds or waits for goes on `*reap`, through
 * its `next`, for `buffers_reap`, or is left to its last hold or wait. With
 * `reap` NULL every image is left so. The count of dirty images dropped.
 * `cache_spin` and `wb_lock` are held.
 */
static int versions_drop(struct bbuf *b, struct bbuf **reap)
{
    int dropped = 0;

    while (b->older) {
        struct bbuf *v = b->older;

        if (v->dirty) {
            dropped++;
        }
        set_clean(v);
        version_retire(v);
        if (reap && version_done(v)) {
            v->next = *reap;
            *reap = v;
        }
    }
    return dropped;
}

/** Give the retired image `v` back to the heap when `version_done` says it
 * may go, as the caller found under `cache_spin` and has let go since:
 * nobody else reaches it then. */
static void version_free(struct bbuf *v)
{
    v->next = 0;
    buffers_reap(&v);
}

/**
 * Mark the `n` buffers of `run`, just written, clean and in no place of
 * the order, and count the write in `write_gen`, in one step under
 * `cache_spin`; `wb_lock` is held. The count comes before the buffers are
 * let go, as `write_run_met` says.
 */
static void written_clean(struct bbuf **run, int n)
{
    struct bbuf *reap = 0;
    uint32_t flags = cache_lock();
    int i;

    for (i = 0; i < n; i++) {
        if (run[i]->version) {
            version_retire(run[i]);
        } else if (run[i]->older) {
            klog(KLOG_CRIT, "bcache", "order: block %d written before its older image",
                 (int)run[i]->blk);
            versions_drop(run[i], &reap);
        }
        set_clean(run[i]);
        run[i]->order = 0;
        refused_clear(run[i], WHOLE_BUFFER);
    }
    write_gen++;
    cache_unlock(flags);
    buffers_reap(&reap);
}

/** Whether a disk that keeps a cache (`keeps_cache`) is flushed before the
 * `n` buffers of `run`, one request: before one that `follows`, so that what
 * it waits for is on the medium ahead of it through a loss of power, as the
 * cache's reclaim keeps it: what a block names, a free's cleared pointers
 * and inodes ahead of its cleared bits, the block a wait names, met or not,
 * and an image written in its block's place. `order_flush` leaves the flush
 * out before an `after` whose firsts are on the medium already and before a
 * block that needs no write the last flush to begin did not cover
 * (`flush_owed`), and `block_flush` on a write-through disk that answered no
 * write without the flush since its last. */
static int run_flush_before(struct bbuf *const *run, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        if (follows(run[i])) {
            return 1;
        }
    }
    return 0;
}

/** Whether `dev` may answer a write before it is on the medium, so that
 * only a flush puts it there: a write-through disk's write without the
 * flush, and every write of a disk that has a flush and is not
 * write-through, such as a USB stick, whose `flush` is a
 * SYNCHRONIZE CACHE. A disk with neither keeps nothing back. */
static int keeps_cache(block_device_t *dev)
{
    block_device_t *s;

    if (block_flags(dev) & BLOCK_WRITE_THROUGH) {
        return 1;
    }
    s = block_submitter(dev);
    return s && s->flush;
}

/* The blocks the cache wrote that their disk answered without its flush
 * and that no flush begun since has put on the medium, one entry for each
 * block: its device and number, the least mark at which a write of it went
 * dirty, and the device's count of such writes at its newest. The devices
 * share it. A write that finds no room leaves its count in the device's
 * `writes_lost`, which owes the next block that waits a flush, and so does a
 * write whose entry another device's write took (`unflushed_steal`). Under
 * `cache_spin`. */
#define UNFLUSHED_MAX 128
static struct unflushed {
    block_device_t *dev; /* NULL: the entry is free */
    uint64_t blk;
    struct block_class c; /* its class at the write, with the least mark */
    int mixed;            /* writes of other classes: it precedes any block */
    uint64_t seq;
} unflushed[UNFLUSHED_MAX];

/** Whether a write `dev` answered with the request `flags` may still be in
 * the disk's own cache: one with `BLOCK_REQ_NOFLUSH`, and every write of a
 * disk that keeps a cache and is not write-through, as a USB stick, which
 * answers every write before it leaves its cache. */
static int answered_unflushed(block_device_t *dev, uint32_t flags)
{
    return (flags & BLOCK_REQ_NOFLUSH) ||
           (!(block_flags(dev) & BLOCK_WRITE_THROUGH) && keeps_cache(dev));
}

/* The devices that `unflushed_steal` tells apart in a full list: the disks
 * of the mounted file systems and their loop devices. */
#define UNFLUSHED_DEVS 4

/** Free an entry of the full list of unflushed writes for a write of `dev`:
 * one of the device that holds the most entries, when it holds more than
 * `dev` does. That device's next block that waits then owes a flush
 * (`writes_lost`), as after a write that found no room, and the flush drops
 * the rest of its entries. So a device that seldom flushes, as the loop
 * device of a root that syncs seldom, does not keep another device's writes
 * out of the list and have each of that device's blocks that wait flushed
 * for. NULL when no device holds more than `dev`. `cache_spin` is held. */
static struct unflushed *unflushed_steal(const block_device_t *dev)
{
    block_device_t *devs[UNFLUSHED_DEVS];
    int held[UNFLUSHED_DEVS];
    int n = 0, mine = 0, most = 0;
    int i, k;

    for (i = 0; i < UNFLUSHED_MAX; i++) {
        if (unflushed[i].dev == dev) {
            mine++;
            continue;
        }
        for (k = 0; k < n && devs[k] != unflushed[i].dev; k++) {
        }
        if (k == n && n < UNFLUSHED_DEVS) {
            devs[n] = unflushed[i].dev;
            held[n++] = 0;
        }
        if (k < n) {
            held[k]++;
        }
    }
    for (k = 1; k < n; k++) {
        if (held[k] > held[most]) {
            most = k;
        }
    }
    if (n == 0 || held[most] <= mine) {
        return 0;
    }
    for (i = 0; unflushed[i].dev != devs[most]; i++) {
    }
    if (unflushed[i].seq > devs[most]->writes_lost) {
        devs[most]->writes_lost = unflushed[i].seq;
    }
    unflushed[i].dev = 0;
    return &unflushed[i];
}

/** Enter the block of the dirty buffer `b`, written and answered without
 * the flush as its device's write `seq`, in the list of such writes
 * (`unflushed`). A block written again keeps the least mark, and is taken
 * to precede any block once two of its writes differ in class. A full list
 * gives the block an entry of another device that holds more
 * (`unflushed_steal`), or else leaves its write owing a flush.
 * `cache_spin` is held. */
static void unflushed_note(const struct bbuf *b, uint64_t seq)
{
    struct unflushed *free = 0;
    struct block_class c;
    int i;

    class_of(b, &c);
    c.written = 1;
    for (i = 0; i < UNFLUSHED_MAX; i++) {
        struct unflushed *e = &unflushed[i];

        if (e->dev == b->dev && e->blk == b->blk) {
            e->mixed = e->mixed || c.owner != e->c.owner || c.level != e->c.level ||
                       c.order != e->c.order || c.entry != e->c.entry || c.last != e->c.last;
            e->c.dirtied = c.dirtied < e->c.dirtied ? c.dirtied : e->c.dirtied;
            e->seq = seq;
            return;
        }
        if (!e->dev && !free) {
            free = e;
        }
    }
    if (!free) {
        free = unflushed_steal(b->dev);
    }
    if (!free) {
        b->dev->writes_lost = seq;
        return;
    }
    free->dev = b->dev;
    free->blk = b->blk;
    free->c = c;
    free->mixed = 0;
    free->seq = seq;
}

/** Drop from the list of unflushed writes those of `dev` up to its write
 * `seq`, which a flush has put on the medium; all of them for a `seq` of
 * all ones. `cache_spin` is held. */
static void unflushed_drop(block_device_t *dev, uint64_t seq)
{
    int i;

    for (i = 0; i < UNFLUSHED_MAX; i++) {
        if (unflushed[i].dev == dev && unflushed[i].seq <= seq) {
            unflushed[i].dev = 0;
        }
    }
}

/** Count a write of `n` buffers from `run` that `dev` answered with the
 * request `flags`. Answered without the disk's flush (`answered_unflushed`),
 * it takes the next of the device's count of such writes and enters each
 * block in the list of them (`unflushed_note`), and is one more `first`
 * write answered without the flush when a `first` is among its buffers.
 * Called before `written_clean` clears their marks and order. */
static void count_written(block_device_t *dev, struct bbuf *const *run, int n, uint32_t flags)
{
    uint64_t seq;
    uint32_t lf;
    int i, first = 0;

    if (!answered_unflushed(dev, flags)) {
        return;
    }
    lf = cache_lock();
    seq = ++dev->writes_unflushed;
    for (i = 0; i < n; i++) {
        unflushed_note(run[i], seq);
        first = first || run[i]->order == BCACHE_ORDER_FIRST;
    }
    if (first) {
        dev->firsts_unflushed++;
    }
    cache_unlock(lf);
}

/** The request flags of a write that leaves `dev`'s own cache to a later
 * flush; 0 on a disk that has no such write. */
static uint32_t unflushed_flags(block_device_t *dev)
{
    return (block_flags(dev) & BLOCK_WRITE_THROUGH) ? BLOCK_REQ_NOFLUSH : 0;
}

/** The request flags of a reclaim's write of the dirty `b`: without the
 * disk's flush, as Linux's `pageout` writes a page (mm/vmscan.c), but for a
 * `first`, whose flush the order keeps. A block that waits for others has
 * the disk flushed before it whatever wrote them (`write_follower`), so the
 * order holds, and a sync, `fsync` or unmount flushes at its end. */
static uint32_t reclaim_flags(const struct bbuf *b)
{
    return b->order == BCACHE_ORDER_FIRST ? 0 : unflushed_flags(b->dev);
}

/** Flush `dev`, a disk that keeps a cache, for the cache, and on success
 * record that every `first`, and every write, answered before the flush
 * began is on the medium (`unflushed_drop`). A failure is the caller's to
 * record. 0, or -errno. */
static int flush_firsts(block_device_t *dev)
{
    uint32_t lf = cache_lock();
    uint64_t seen = dev->firsts_unflushed;
    uint64_t wseen = dev->writes_unflushed;
    int rc;

    if (dev->flags & BLOCK_WRITES_HALTED) {
        cache_unlock(lf);
        return -EIO;
    }
    cache_unlock(lf);
    rc = block_flush(dev);
    if (rc == 0) {
        lf = cache_lock();
        if (seen > dev->firsts_flushed) {
            dev->firsts_flushed = seen;
        }
        if (wseen > dev->writes_flushed) {
            dev->writes_flushed = wseen;
        }
        unflushed_drop(dev, wseen);
        cache_unlock(lf);
    }
    return rc;
}

/** Whether every buffer of the `n` in `run` that waits for others is an
 * `after` that names no blocks and keeps no order, and so waits for `first`
 * buffers alone. A block that waits by orders waits for blocks of any
 * class, met or not, which the counts of firsts do not follow. */
static int firsts_only(struct bbuf *const *run, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        if (names_blocks(run[i]) || ordered(run[i]) ||
            (follows_classes(run[i]) && run[i]->order != BCACHE_ORDER_AFTER)) {
            return 0;
        }
    }
    return 1;
}

/** Whether the wait `w` is on the block of the unflushed write `e` at a
 * count, its own or that of an order met when it was made, no earlier than the
 * mark at which the write went dirty. */
static int wait_unflushed(const struct bcache_wait *w, const struct unflushed *e)
{
    return w->blk == e->blk && (e->c.dirtied <= w->k || e->c.dirtied <= w->met);
}

/** Whether the write of `b` may need on the medium the unflushed write
 * `e` of another block: `e`'s block is one the rules of the classes put
 * before `b` (`class_precedes`), or went dirty at or before `b`'s last
 * mark in writes of more than one class, or one of `b`'s orders names it
 * at a count no earlier than the least mark at which `e`'s writes went
 * dirty, or it is a directory's, or was in one of its writes, and `b` is to
 * follow those that went dirty before its last mark (`bcache_after_names`).
 * An earlier write of `b`'s own block is not needed: `b`'s write
 * takes its place. Nor is a write that went dirty after the count an order
 * names: the block as it stood at that count went to the device in an earlier
 * write, which a flush has covered, or which is in the list with that write's
 * earlier mark. So a table block whose directory's times wait for a removal on
 * the medium is not flushed for again when a create has since written a new
 * name to that directory block. */
static int needs_unflushed(const struct bbuf *b, const struct unflushed *e)
{
    uint32_t i;

    if (e->blk == b->blk) {
        return 0;
    }
    if (follows_classes(b) &&
        (e->mixed ? e->c.dirtied <= b->touched : class_precedes(&e->c, b, block_last(b)))) {
        return 1;
    }
    if (b->after_names && (e->mixed || e->c.entry) && e->c.dirtied <= b->touched) {
        return 1;
    }
    for (i = 0; b->waits && i < b->waits->n; i++) {
        if (wait_unflushed(&b->waits->w[i], e)) {
            return 1;
        }
    }
    return 0;
}

/** Whether a flush of `dev` must go before the `n` buffers of `run`: one
 * that waits for others may need a write the disk answered without its
 * flush that no flush begun since has covered (`needs_unflushed`), as does
 * one with an older image not yet written, whose waits are not read, or such
 * a write found no room in the list. So a block whose waits an earlier
 * flush covered is written without another, as ext4's commit flushes once
 * for the blocks it orders. `cache_spin` and `wb_lock` are held. */
static int flush_owed(block_device_t *dev, struct bbuf *const *run, int n)
{
    int i, j;

    if (dev->writes_lost > dev->writes_flushed) {
        return 1;
    }
    for (i = 0; i < UNFLUSHED_MAX; i++) {
        if (unflushed[i].dev != dev) {
            continue;
        }
        for (j = 0; j < n; j++) {
            if ((run[j]->older && unflushed[i].blk != run[j]->blk) ||
                (follows(run[j]) && needs_unflushed(run[j], &unflushed[i]))) {
                return 1;
            }
        }
    }
    return 0;
}

/** Whether `order_flush` flushes `dev` before the `n` buffers of `run`: on a
 * disk that keeps a cache, unless they are `after` blocks that follow only
 * firsts on the medium already, or need no write a flush has yet to cover
 * (`flush_owed`). `cache_spin` and `wb_lock` are held. */
static int flush_wants(block_device_t *dev, struct bbuf *const *run, int n)
{
    return keeps_cache(dev) &&
           !(firsts_only(run, n) && dev->firsts_unflushed == dev->firsts_flushed) &&
           flush_owed(dev, run, n);
}

/** `flush_wants` for a caller with `wb_lock` alone. */
static int flush_due(block_device_t *dev, struct bbuf *const *run, int n)
{
    uint32_t lf = cache_lock();
    int due = flush_wants(dev, run, n);

    cache_unlock(lf);
    return due;
}

/** Flush `dev`, a disk that keeps a cache, with `wb_lock` given up for the
 * flush, and record a failure as a failed write's. 0, or -errno. */
static int cache_flush(block_device_t *dev)
{
    int held = wb_out();
    int rc = flush_firsts(dev);

    wb_back(held);
    if (rc != 0) {
        klog(KLOG_WARN, "bcache", "write: flush failed (%d)", rc);
        write_failed_mark(dev, 0);
        vfs_device_failed(dev, 0, rc);
    }
    return rc;
}

/** Put what a disk under `dev` holds in its cache on the medium
 * (`keeps_cache`), before the `n` buffers of `run`, one of which must
 * follow what went before it; a write-through disk with nothing unflushed
 * answers at once (`block_flush`). An `after` that names no blocks follows
 * only the `first` buffers, so a run of such blocks needs the flush only
 * while a first was answered without it since the last flush began
 * (`count_written`): a `first` written to a write-through disk with the
 * flush is on the medium when answered. A failure is recorded as a failed
 * write's. 0, or -errno. */
static int order_flush(block_device_t *dev, struct bbuf *const *run, int n)
{
    return flush_due(dev, run, n) ? cache_flush(dev) : 0;
}

/** Let go of `b`, held by the caller for a write, and wake whoever waits for
 * it. One whose device went during the write, or was dropped, is emptied, as
 * at a release (`bcache_release`), so that a device made later at the same
 * address finds no block of the old one; with readers in it, whom a write does
 * not keep out, the last of them empties it (`bcache_unshare`). `wb_lock` is
 * held. */
static void let_go(struct bbuf *b)
{
    uint64_t cpus = 0;
    uint32_t flags = cache_lock();
    int done;

    unhold_wake(b, &cpus);
    if (b->discard && !pinned(b) && !shared(b)) {
        make_empty(b);
    }
    done = version_done(b);
    cache_unlock(flags);
    sched_kick_cpus(cpus);
    if (done) {
        version_free(b);
    }
}

/** Whether the state `u` of a block may go to the device now in the place of
 * the image before it, which may: what else `u` waits for is there
 * (`other_before`), and on the medium where the disk keeps a cache
 * (`needs_unflushed`). `cache_spin` and `wb_lock` are held. */
static int stands_in(const struct bbuf *u)
{
    int i, owed;

    if (!u->dirty || u->discard || write_barred(u) || other_before(u)) {
        return 0;
    }
    if (!keeps_cache(u->dev)) {
        return 1;
    }
    owed = u->dev->writes_lost > u->dev->writes_flushed;
    for (i = 0; !owed && i < UNFLUSHED_MAX; i++) {
        owed = unflushed[i].dev == u->dev && needs_unflushed(u, &unflushed[i]);
    }
    return !owed;
}

/** Whether the caller holds `b` for a write of its own (`hold_writing`), and
 * so stores nothing in it. */
static int own_write(const struct bbuf *b)
{
    return b->holder == caller_pid() && b->writing;
}

/**
 * The newest state of a block that may go to the device in one write in the
 * place of `b`, which the caller holds and may write now: for an image, the
 * last of the images after it, or the keyed buffer, up to which each may go
 * now (`stands_in`) and has `b`'s place in the order, for which the request's
 * flags were chosen; and else `b`. A block that changed a thousand times
 * while others waited for it would otherwise be written a thousand times in a
 * row. An answer other than `b` is held for its write, by this call with
 * `*took` set, or already by a write of the caller's that waits for `b`
 * (`write_follower`). One held otherwise may be changing, and ends the walk
 * without a wait, which could close a circle with `b`. `wb_lock` is held.
 */
static struct bbuf *newest_ready(struct bbuf *b, int *took)
{
    struct bbuf *t = b, *u;
    uint32_t flags = cache_lock();

    *took = 0;
    while (t->version == 1 && (u = t->newer) != 0 && u->order == b->order &&
           (u->holder == -1 || own_write(u)) && stands_in(u)) {
        t = u;
    }
    cache_unlock(flags);
    if (t == b || own_write(t)) {
        return t;
    }
    *took = try_hold_writing(t);
    return *took ? t : b;
}

/** Mark the images from the written `b` up to `t`, whose bytes took their
 * place, written too, the oldest first, and give back to the heap those
 * nobody holds or waits for. The caller holds both. A device that went during
 * the write dropped them already (`versions_drop`), with `b` off the chain. */
static void images_written(struct bbuf *b, const struct bbuf *t, uint32_t flags)
{
    struct bbuf *v, *newer;

    for (v = b; v && v != t; v = newer) {
        uint32_t lf;
        int done;

        newer = v->newer;
        count_written(v->dev, &v, 1, flags);
        written_clean(&v, 1);
        lf = cache_lock();
        done = version_done(v);
        cache_unlock(lf);
        if (done) {
            version_free(v);
        }
    }
}

/** The end of a write of the `sectors` of `b`, whose device has a journal, as
 * they stood at the mark `version`, with `rc`: those written are owed no more,
 * unless `b` was marked since, and then they go again; and the journal is told
 * (`bcache_journal`), while the writer holds `b` still. A buffer marked since
 * goes dirty anew, so that a sync leaves it to the next. `wb_lock` is held. */
static void sectors_written(struct bbuf *b, uint32_t sectors, uint64_t version, int rc)
{
    block_device_t *dev = b->dev;

    if (rc == 0) {
        uint32_t lf = cache_lock();

        refused_clear(b, sectors);
        if (b->touched == version) {
            sectors_clean(b, sectors);
        } else if (b->dirty) {
            dirty_unlink(b);
            dev_dirty_unlink(b);
            b->dirtied = b->touched;
            dirty_link(b);
            dev_dirty_link(b);
        }
        write_gen++;
        cache_unlock(lf);
    }
    if (dev->journal_wrote) {
        dev->journal_wrote(dev->journal_arg, b, sectors, version, rc);
    }
}

/** Take the lowest stretch of the sectors `*left`, a bit each, off them: its
 * length, with the first in `*at`. */
static uint32_t stretch_take(uint32_t *left, uint32_t *at)
{
    uint32_t first = 0, n = 1;

    while (!(*left & (1u << first))) {
        first++;
    }
    while (*left & (1u << (first + n))) {
        n++;
    }
    *left &= ~(((1u << n) - 1u) << first);
    *at = first;
    return n;
}

/** Write the `n` sectors of the held `b` from its sector `at` on. 0 or
 * -errno. `wb_lock` is given up for the request. */
static int part_send(struct bbuf *b, uint32_t at, uint32_t n, uint32_t flags)
{
    int held = wb_out(), rc;

    rc = block_request_flags(b->dev, 1, block_lba(b->dev, b->blk) + at, n,
                             b->data + at * BLOCK_SECTOR_SIZE, flags);
    wb_back(held);
    return rc;
}

/**
 * The write of the `sectors` of the held `b` has failed with `rc`: when a
 * file's data is among them and is all that is lost (`data_alone`), they go
 * again, each file's by themselves, and `*refused` receives what the disk
 * refuses of them then. A buffer that goes alone after a run, or on a disk that
 * refuses everything, is not asked for again unless it holds more than one
 * file's. 0; or -errno for the failure of the volume that it is otherwise.
 */
static int data_retry(struct bbuf *b, uint32_t sectors, uint32_t flags, int rc, uint32_t *refused)
{
    uint32_t left = sectors, data = sectors_of(b, sectors, 0), row = 0;

    if (data == 0 || b->version || b->older || !data_alone(b->dev, &row)) {
        return rc;
    }
    while (left) {
        uint32_t first = 0, file, part, at, n;

        while (!(left & (1u << first))) {
            first++;
        }
        file = b->file[first / BCACHE_FILE_SECTORS];
        part = file ? sectors_of(b, left, file) : left & ~data;
        n = stretch_take(&part, &at);
        part = ((1u << n) - 1u) << at;
        left &= ~part;
        if (part != sectors || (!b->alone && row < REFUSED_ROW)) {
            rc = part_send(b, at, n, flags);
            if (rc != 0 && (!file || !data_alone(b->dev, &row))) {
                return rc;
            }
        }
        *refused |= rc != 0 ? part : 0;
    }
    return 0;
}

/** Record that the write of the held `b` has failed with `rc`, a failure of the
 * volume. */
static void block_failed(struct bbuf *b, int rc)
{
    uint64_t lba = block_lba(b->dev, b->blk);

    klog(KLOG_WARN, "bcache", "write: sector %d failed (%d), kept dirty", (int)lba, rc);
    write_failed_mark(b->dev, b);
    vfs_device_failed(b->dev, lba, rc);
}

/** `write_buffer_flags` for `b` of a device with a journal: the sectors `owed`
 * alone, in a request for each stretch of them, the disk's flush, when `flags`
 * asks for one, with the last. */
static int write_owed(struct bbuf *b, uint32_t flags)
{
    uint32_t sectors = b->owed, left = sectors, refused = 0, way = unflushed_flags(b->dev);
    uint64_t version = b->touched;
    int rc = 0;

    while (rc == 0 && left) {
        uint32_t at, n = stretch_take(&left, &at);

        rc = part_send(b, at, n, left ? flags | way : flags);
        if (rc != 0) {
            rc = data_retry(b, ((1u << n) - 1u) << at, left ? flags | way : flags, rc, &refused);
        }
    }
    if (rc != 0) {
        block_failed(b, rc);
    } else if (sectors != refused) {
        count_written(b->dev, &b, 1, refused ? flags | way : flags);
    }
    if (refused) {
        data_refused(b, refused, version);
        sectors &= ~refused;
    }
    if (sectors) {
        sectors_written(b, sectors, version, rc);
    }
    return rc;
}

/* Who waits for the page of `names_hide`. */
static wait_queue_t names_wq;

/** The wait condition of `names_hide`: nobody writes the copy that the device
 * `arg` has a page for. */
static int names_idle(void *arg)
{
    return !*(const volatile int *)&((const block_device_t *)arg)->names_busy;
}

/**
 * The bytes for a write of the held `t`, which may name data the disk refused
 * (`names_lost`): a copy, in the page its device has for one such write at a
 * time, of which the file system has taken those names, with `*hidden` set, or
 * `t`'s own when it names none. `wb_lock` is held, and given up for a wait. The
 * caller ends with `names_let`.
 */
static const uint8_t *names_hide(const struct bbuf *t, int *hidden)
{
    block_device_t *dev = t->dev;

    while (dev->names_busy) {
        int held = wb_out();

        wq_wait_event_nointr(&names_wq, names_idle, dev);
        wb_back(held);
    }
    dev->names_busy = 1;
    k_memcpy(dev->names_page, t->data, t->bytes);
    *hidden = dev->names(dev->refusal_arg, t->blk, t->level, dev->names_page);
    return *hidden ? dev->names_page : t->data;
}

/** Give back the page of `names_hide`. `wb_lock` is held. */
static void names_let(block_device_t *dev)
{
    dev->names_busy = 0;
    wq_wake_all(&names_wq);
}

/** The held `b` was written without some of its names: it goes dirty anew, in
 * no place of the order and with every wait on it and of it met, so that a sync
 * leaves it to the next. `wb_lock` is held. */
static void written_anew(struct bbuf *b)
{
    uint32_t flags = cache_lock();

    if (b->dirty) {
        dirty_unlink(b);
        dev_dirty_unlink(b);
        waits_clear(b);
        b->order = 0;
        b->after_names = 0;
        b->nameless = 0;
        b->write_failed = 0;
        b->dirtied = b->touched = ++marks;
        dirty_link(b);
        dev_dirty_link(b);
    }
    write_gen++;
    cache_unlock(flags);
}

/** The disk took `sectors` of the held `b` and refused the others: a write that
 * waits for a flush, as the request that asked for one may have been another
 * part's, and nothing of them is missing. `wb_lock` is held. */
static void rest_written(struct bbuf *b, uint32_t sectors)
{
    uint32_t flags;

    if (sectors) {
        count_written(b->dev, &b, 1, unflushed_flags(b->dev));
        flags = cache_lock();
        refused_clear(b, sectors);
        cache_unlock(flags);
    }
}

/**
 * Write the buffer `b`, which the caller holds, to the device with the
 * request `flags`, with `wb_lock` given up for the request. The bytes of an
 * image's block go as its newest state that may go now has them
 * (`newest_ready`), which settles each wait on a state before it. Those stay
 * dirty until the write has ended, so that nothing that waits for one goes
 * before the end. The disk may as well have kept the last of several writes
 * in a row alone, since no flush went between them. A failure is recorded
 * against the device, through `vfs_device_failed`, and leaves the buffers
 * dirty and `b` and the one written marked failed. A buffer some of whose
 * sectors a journal may keep goes without those (`write_owed`). A file's data
 * that the disk refuses is set aside with 0 (`data_retry`), and a block that
 * names such data goes without the names and stays dirty (`names_hide`).
 */
static int write_buffer_flags(struct bbuf *b, uint32_t flags)
{
    uint64_t version = b->touched;
    int held, took, hides, hidden = 0, rc;
    const uint8_t *data;
    uint32_t refused = 0;
    struct bbuf *t;

    if (b->dev->flags & BLOCK_WRITES_HALTED) {
        return -EIO;
    }
    if (b->owed) {
        return write_owed(b, flags);
    }
    t = newest_ready(b, &took);
    hides = names_lost(t);
    data = hides ? names_hide(t, &hidden) : t->data;
    held = wb_out();
    rc = block_request_flags(b->dev, 1, block_lba(b->dev, b->blk), b->bytes / BLOCK_SECTOR_SIZE,
                             (void *)(uintptr_t)data, flags);

    wb_back(held);
    if (hides) {
        names_let(b->dev);
    }
    if (rc != 0 && t == b) {
        rc = data_retry(b, valid_sectors(b), flags, rc, &refused);
    }
    if (rc != 0) {
        write_failed_mark(b->dev, t);
        block_failed(b, rc);
    } else if (refused) {
        rest_written(b, valid_sectors(b) & ~refused);
        data_refused(b, refused, version);
    } else {
        images_written(b, t, flags);
        count_written(t->dev, &t, 1, flags);
        if (hidden && !t->version) {
            written_anew(t);
        } else {
            written_clean(&t, 1);
        }
    }
    if (took) {
        let_go(t);
    }
    return rc;
}

static int write_one_met(struct bbuf *b, uint32_t flags, struct buffer_wait *met,
                         struct sync_turns *turns);
static int write_run_met(struct bbuf *first, uint64_t *last, uint32_t flags,
                         const struct sync_scope *scope, struct buffer_wait *met,
                         struct sync_turns *turns);

/**
 * The end of a write that met `b`, which another process holds, as `met`
 * asks: with `met` NULL, sleep until its holder releases `b`, unless the caller
 * does or nobody holds it now (`wait_other`); with `met`, sleep for
 * nothing, and when another process holds `b`, count it among `b`'s waiters
 * and save its release count in `*met` for a wait once it has let its own
 * buffers go (`met_wait`). Returns 1, a write's answer after a wait.
 */
static int held_met(struct bbuf *b, struct buffer_wait *met)
{
    uint32_t flags;

    if (!met) {
        (void)wait_other(b);
        return 1;
    }
    flags = cache_lock();
    if (b->holder != -1 && b->holder != caller_pid()) {
        met_note(b, met);
    }
    cache_unlock(flags);
    return 1;
}

/**
 * Finish the deferred wait in `wait`, whose buffer is pinned, now that
 * the caller holds nothing; with `met`, pass the wait to the caller's
 * caller instead, keeping both its pin and observed release count.
 * Returns 1, also when no buffer was met.
 */
static int met_wait(struct buffer_wait *wait, struct buffer_wait *met)
{
    if (met) {
        *met = *wait;
    } else if (wait->buf) {
        wait_release(wait, 0);
    }
    return 1;
}

/** The count of `dev`'s writes the last flush the cache made covers. */
static uint64_t writes_covered(const block_device_t *dev)
{
    uint32_t lf = cache_lock();
    uint64_t n = dev->writes_flushed;

    cache_unlock(lf);
    return n;
}

/* The most blocks one look along a block's way gathers (`way_level`), and
 * the most blocks it keeps to read the waits of. */
#define WAY_LEVEL 64
#define WAY_STACK 128

/* The blocks a look has yet to read the waits of, and the look's number,
 * which each block it meets keeps in `seen`. A look runs under `wb_lock`
 * and does not sleep, so one look at a time uses them. */
static struct bbuf *way_stack[WAY_STACK];
static uint32_t way_look;

/**
 * Meet `p`, a dirty block or image on the way to the block of the present
 * look, once: one that waits for nothing, which for an image means the
 * oldest of its block, puts its block into `out`, of `*n` blocks, when it
 * may be written without a flush of the disk before it and nobody holds it.
 * One that waits, and every image, is kept to read its waits and the
 * image's newer ones in turn, while `way_stack` has room: what those wait
 * for may be ready though the image itself still needs a flush before it.
 */
static void way_meet(struct bbuf *p, uint64_t *out, int *n, int *sp)
{
    int waits;

    if (!p || p->seen == way_look) {
        return;
    }
    p->seen = way_look;
    waits = first_before(p) != 0;
    if ((waits || p->version) && *sp < WAY_STACK) {
        way_stack[(*sp)++] = p;
    }
    if (!waits && *n < WAY_LEVEL && p->holder == -1 && !(follows(p) && flush_due(p->dev, &p, 1))) {
        out[(*n)++] = p->blk;
    }
}

/** Meet on the way to `w`, a block that names others, every block of the
 * index that must reach the device before it (`must_precede`, `kin_owners`,
 * `way_meet`). */
static void kin_meet(const struct bbuf *w, int last, uint64_t *out, int *n, int *sp)
{
    uint64_t first, k, count = kin_owners(w, last, &first);
    struct bbuf *d;

    for (k = 0; k <= count && *n < WAY_LEVEL; k++) {
        const struct dirty_list *kin =
            k == count ? &kin_shared : &kin_owned[(first + k) % KIN_BUCKETS];

        for (d = kin->tail; d && d->dirtied <= w->touched && *n < WAY_LEVEL; d = d->kin_prev) {
            stat_visits++;
            if (must_precede(d, w, last)) {
                way_meet(d, out, n, sp);
            }
        }
    }
}

/**
 * Gather into `out` the blocks on the way to the dirty block `b`, at any
 * depth, that wait for nothing and may be written without a flush of the
 * disk before them (`way_meet`): every image and
 * order of `b` and of the blocks it waits for, and every block the rules of
 * the classes put before them (`must_precede`). An order leads to the
 * oldest image of the block it names (`wait_way`), and every image met
 * leads to the newer ones too, since their waits come next: a directory
 * that took many names keeps an image of its parent's inode table block
 * for each, which waits for that name's own block. The lists of the
 * classes are read for the keyed buffer of a block alone, whose last mark
 * is the latest of its images', so that a block of a thousand images costs
 * one walk of them. Returns how many, at most WAY_LEVEL, and stops once it
 * has that many, since the rest of the look could add none: a pointer
 * block of a file a gigabyte long would otherwise read every dirty block
 * of the file at each look, as `way_sweep` makes one for each WAY_LEVEL
 * blocks it writes. `wb_lock` is held.
 */
static int way_level(struct bbuf *b, uint64_t *out)
{
    int n = 0, sp = 0;

    way_look++;
    b->seen = way_look;
    way_stack[sp++] = b;
    while (sp > 0 && n < WAY_LEVEL) {
        struct bbuf *w = way_stack[--sp];
        struct bbuf *d;
        uint32_t i;
        int last;

        way_meet(w->older, out, &n, &sp);
        way_meet(w->version ? w->newer : 0, out, &n, &sp);
        for (i = 0; w->waits && i < w->waits->n; i++) {
            way_meet(wait_way(&w->waits->w[i]), out, &n, &sp);
        }
        if (!follows_classes(w) || w->version) {
            continue;
        }
        last = block_last(w);
        for (d = firsts.tail; d && d->dirtied <= w->touched && n < WAY_LEVEL; d = d->dirty_prev) {
            stat_visits++;
            if (must_precede(d, w, last)) {
                way_meet(d, out, &n, &sp);
            }
        }
        if (names_blocks(w)) {
            kin_meet(w, last, out, &n, &sp);
        }
    }
    return n;
}

/**
 * Write, with the request `flags`, every block on the way to `b` that waits
 * for nothing and needs no flush of the disk before it (`way_level`), so
 * that the flush the next of them needs serves them all: a flush of each
 * would cost one for each block a directory's entries wait for. A block
 * met by its oldest image has its images written in turn, the oldest
 * first, as long as the next needs no flush: an image after an image of
 * its own block needs none. Each block, `b`'s own among them, is looked up
 * again and checked after every sleep, since a `b` the caller does not
 * hold may be written meanwhile, and an image of it freed. The sweep ends
 * once a look finds only blocks dirtied since it began, so that others who
 * dirty them as fast cannot keep it. `any` and `busy` are those of
 * `write_follower`.
 *
 * @return 0; 1 when a write met a buffer another process holds, given in
 *         `busy` (`held_met`); or the -errno of a failed write.
 */
static int way_sweep(struct bbuf *b, uint32_t flags, const struct sync_scope *any,
                     struct buffer_wait *busy)
{
    block_device_t *dev = b->dev;
    uint64_t root = b->blk, since = marks, blk[WAY_LEVEL];
    uint32_t lf;
    int n, i, owed, image;

    for (;;) {
        n = way_level(b, blk);
        owed = 0;
        image = 0;
        for (i = 0; i < n; i += !image) {
            struct bbuf *c;
            uint64_t end;
            int rc, ready;

            lf = cache_lock();
            c = index_find(dev, blk[i]);
            while (c && c->older) {
                c = c->older;
            }
            ready = c && c->dirty && c->holder == -1;
            cache_unlock(lf);
            if (!ready || (follows(c) && (way_to(c) || flush_due(c->dev, &c, 1)))) {
                image = 0;
                continue;
            }
            image = c->version;
            busy->buf = 0;
            busy->releases = 0;
            owed |= c->dirtied <= since;
            rc = follows(c) ? write_one_met(c, flags, busy, 0)
                            : write_run_met(c, &end, flags, any, busy, 0);
            if (rc != 0) {
                return rc;
            }
        }
        if (n < WAY_LEVEL || !owed) {
            return 0;
        }
        lf = cache_lock();
        b = index_find(dev, root);
        cache_unlock(lf);
        if (!b || !b->dirty) {
            return 0;
        }
    }
}

/**
 * Write the unheld dirty buffer `b`, which `follows`, after what it waits
 * for, with the request `flags`.
 *
 * `b` is held from the first look until its write ends, so that nothing is
 * stored in it meanwhile and what it waits for cannot grow. The blocks are
 * written the earliest dirtied first (`way_to`), each in a run of its
 * neighbours when it waits for nothing itself, and each without the disk's
 * flush, a `first` too; then, on a disk that keeps a cache, the flush, when
 * `b` needs one of them on the medium (`order_flush`); then `b`. A block on
 * the way that needs a flush before it waits until the rest of the way that
 * needs none is written (`way_sweep`), once for each flush, so that one
 * flush serves a level of the way, as ext4's commit flushes once for the
 * blocks it orders: the firsts an `after` waits for cost one flush however
 * many they are, and so do the new entries' blocks and the images of their
 * parents' inodes that a directory's block waits for. One of them held by
 * another process lets `b` go for the wait, since that holder may be
 * waiting for `b`, and the caller looks again; so does a `b` that a reader
 * took since the caller's look. At most three buffers are held at once: `b`,
 * the `first` an `after` waits for while it is written, and the newer state
 * whose bytes that write takes. The caller holds `wb_lock`. The write of `b`'s
 * last image may take `b`'s bytes with it (`write_buffer_flags`); `b` then
 * needs no write of its own, but the disk's flush when `flags` ask for it.
 *
 * A block on the way that waits for others itself is not held, and others may
 * give it new blocks to wait for: `turns`, unless NULL, keeps the way from
 * growing without end (`way_turns`).
 *
 * A write of what `b` waits for that meets a buffer another process holds
 * waits for nothing itself (`held_met`): it gives the buffer back, and
 * `b` is let go before the wait, as is every buffer the callers hold that
 * passed `met`, which then receives the buffer to wait on (`met_wait`), so
 * that no wait is made with `b` held.
 *
 * @return 0 with `b` written; 1 after a wait, or with `met` a buffer to
 *         wait on, with `b` unwritten; or the -errno of a failed write or
 *         flush, which leaves `b` dirty, or -EIO for a block the caller
 *         holds itself.
 */
static int write_follower(struct bbuf *b, uint32_t flags, struct buffer_wait *met,
                          struct sync_turns *turns)
{
    struct sync_scope any;
    struct bbuf *d;
    struct buffer_wait busy;
    uint64_t end, swept = ~(uint64_t)0;
    uint32_t way = unflushed_flags(b->dev);
    int rc = 0;

    k_memset(&any, 0, sizeof(any));

    if (!try_hold_writing(b)) {
        return held_met(b, met);
    }
    while (rc == 0 && (d = way_to(b)) != 0) {
        uint32_t lf = cache_lock();
        int holder = d->holder;

        if (holder != -1 && holder != caller_pid()) {
            uint64_t cpus = 0;

            unhold_wake(b, &cpus);
            met_note(d, &busy);
            cache_unlock(lf);
            sched_kick_cpus(cpus);
            return met_wait(&busy, met);
        }
        cache_unlock(lf);
        busy.buf = 0;
        busy.releases = 0;
        if (way_grown(turns, d)) {
            way_turns(turns, first_before(b), d);
        }
        if (holder != -1) {
            rc = -EIO;
        } else if (follows(d) && flush_due(b->dev, &d, 1) && writes_covered(b->dev) != swept) {
            swept = writes_covered(b->dev);
            rc = way_sweep(b, way, &any, &busy);
        } else if (follows(d)) {
            rc = write_one_met(d, way, &busy, 0);
        } else {
            rc = write_run_met(d, &end, way, &any, &busy, 0);
        }
        if (rc == 1) {
            let_go(b);
            return met_wait(&busy, met);
        }
    }
    if (rc == 0 && !b->dirty) {
        rc = flags == way ? 0 : cache_flush(b->dev);
    } else if (rc == 0) {
        rc = order_flush(b->dev, &b, 1);
        if (rc == 0) {
            rc = write_buffer_flags(b, flags);
        }
    }
    let_go(b);
    return rc;
}

/** Write the unheld buffer `b` alone, held across the write, with the
 * request `flags`, and wake whoever waits for it; one that `follows` goes
 * after what it waits for (`write_follower`). 1 after a wait for a holder
 * that took `b` since the caller's look, or one `write_follower` gave;
 * with `met`, no wait is made, and the buffer to wait on is given in
 * `*met` (`held_met`). The caller holds `wb_lock`. */
static int write_one_met(struct bbuf *b, uint32_t flags, struct buffer_wait *met,
                         struct sync_turns *turns)
{
    int rc;

    if (follows(b)) {
        return write_follower(b, flags, met, turns);
    }
    if (!try_hold_writing(b)) {
        return held_met(b, met);
    }
    rc = write_buffer_flags(b, flags);
    let_go(b);
    return rc;
}

/** `write_one_met` that waits itself. */
static int write_one(struct bbuf *b, uint32_t flags)
{
    return write_one_met(b, flags, 0, 0);
}

/* The staging buffer a run of blocks is written or read through, the most
 * one request moves; taken from the heap at the first run. One run at a time
 * uses it, since the request it hands the bytes to sleeps, and a second run
 * would overwrite them in that window; a writer that finds it in use writes
 * its blocks one at a time, and a read fills its block alone. */
static uint8_t *run_stage;
static int run_stage_busy; /* under `cache_spin`, as `run_stage`'s first set */
#define RUN_BLOCKS (BLOCK_REQ_MAX_SECTORS / BCACHE_BLOCK_SECTORS)
/* The buffers of the write run that has the staging buffer, from
 * `run_gather` to `stage_free`, which only that run's writer reads. They
 * are not on its stack, where 256 pointers took 2 KiB of a frame that a
 * write-back through a loop device has twice for each device on the stack. */
static struct bbuf *run_held[RUN_BLOCKS];
/* The version each had when its bytes were copied (`sectors_written`). */
static uint64_t run_versions[RUN_BLOCKS];

/** Give the staging buffer back for the next run. */
static void stage_free(void)
{
    uint32_t flags = cache_lock();

    run_stage_busy = 0;
    cache_unlock(flags);
}
/* The longest run a read fills: Linux's default readahead window of 128 KiB
 * (VM_READAHEAD_PAGES, include/linux/pagemap.h:1375, which bdi_init gives
 * every device, mm/backing-dev.c:1037). */
#define READ_RUN_BYTES 131072u

/** Whether a write of the dirty `b` leaves out sectors of it, since a journal
 * keeps them or they are not changed: it then goes alone. */
static int goes_in_part(const struct bbuf *b)
{
    return b->owed && b->owed != valid_sectors(b);
}

/** Whether the dirty `b` is in no run: it goes in part or as a copy without
 * some of its names (`names_lost`), or a run with it has failed
 * (`data_again`). */
static int goes_alone(const struct bbuf *b)
{
    return goes_in_part(b) || b->alone || names_lost(b);
}

/** Whether the dirty `b` has data of `owner`, alone or beside others'. */
static int owned_by(const struct bbuf *b, uint64_t owner)
{
    return b->owner == owner || b->mixed;
}

/** Whether a run from `first` takes `b`, a later block of its device, beside
 * it, as `run_gather` says. `cache_spin` is held. */
static int run_takes(struct bbuf *first, struct bbuf *b, const struct sync_scope *scope)
{
    if (!b->dirty || b->holder != -1 || b->order != first->order || goes_alone(b)) {
        return 0;
    }
    if ((scope->owner && !owned_by(b, scope->owner)) || sync_leaves(b, scope)) {
        return 0;
    }
    return follows(b) == follows(first) && !(follows(b) && way_to(b));
}

/**
 * Gather the blocks a run from `first` writes (`write_run`): `first`, then
 * the dirty, unheld blocks after it that `scope` takes, of its place in the
 * order and its kind and dirty as a whole, as far as one request moves and half
 * the cache, while the staging buffer is free and nobody holds `first`. Returns
 * how many, at least 1; a run of two or more is in `run_held`, held whole, and
 * has the staging buffer, all in one step under `cache_spin`, so that no reader
 * takes one of its blocks between the look and the hold. A run of one
 * leaves `run_held` alone, since a write nested in another run's request,
 * as a loop device's is, finds the staging buffer taken and writes alone.
 */
static int run_gather(struct bbuf *first, const struct sync_scope *scope)
{
    block_device_t *dev = first->dev;
    uint32_t most = block_max_sectors(dev) >> block_places(dev);
    const struct bbuf *last = first;
    uint32_t flags;
    int n = 1, i;

    if (most > RUN_BLOCKS) {
        most = RUN_BLOCKS;
    }
    if (most > bcache_limit() / 2u) {
        most = bcache_limit() / 2u;
    }
    flags = cache_lock();
    if (!run_stage && most > 1 && !run_stage_busy) {
        run_stage = kalloc_pages_try(RUN_BLOCKS * BCACHE_BLOCK_BYTES / PAGE_SIZE, 0);
    }
    if (run_stage_busy || first->holder != -1 || goes_alone(first) ||
        (follows(first) && way_to(first))) {
        most = 1;
    }
    while ((uint32_t)n < most && run_stage && last->bytes == block_whole(dev)) {
        struct bbuf *b = index_find(dev, first->blk + (uint64_t)n);

        if (!b || !run_takes(first, b, scope)) {
            break;
        }
        run_held[0] = first;
        run_held[n++] = b;
        last = b;
    }
    if (n > 1) {
        for (i = 0; i < n; i++) {
            hold_writing(run_held[i]);
        }
        run_stage_busy = 1;
    }
    cache_unlock(flags);
    return n;
}

/**
 * Write `first` and the dirty, unheld blocks that follow it on its device
 * in one request, with the request `flags`, so that a file written back
 * goes to the disk in runs and not a page at a time. `*last` receives the
 * last block written. A run stops at a block `scope` leaves out: of another
 * owner, so that one file's sync takes no neighbour's blocks with it, one
 * its device wants written last, or one a reclaim may not write.
 *
 * A run of blocks that wait for others (`follows`) holds only those whose
 * way is clear, which `first`'s is, and no block of the other kind, since
 * one request reaches the device as a whole; it is held while a disk
 * that keeps a cache is flushed before it. A `first` that waits is written
 * after what it waits for and alone (`write_one_met`), which may answer 1,
 * and with `met` makes no wait itself.
 *
 * A run is as long as the device takes at once and at most half the cache,
 * as a read run is: its buffers are held across the request's sleep and let
 * go together, and a run that held every buffer would leave a miss
 * meanwhile with no buffer to take. Every block of a run has the place in
 * the order that `first` has, since a `first` and an `after` in one request
 * would reach the device together. A failure is recorded on `first` as
 * `write_buffer_flags` does, and ends the mark of a block the device has
 * never had (`nameless`) on every block of the run. With files' data in the run
 * it may be that data's alone (`data_alone`): each of its blocks then goes
 * again by itself, and the answer is 1, to look again. A run of one, or a
 * device that takes a page, is `write_buffer_flags`.
 *
 * The write is counted (`written_clean`) before the run's buffers are let
 * go, as `write_buffer_flags` counts it before its caller's `let_go`: a fill
 * without `wb_lock` may take a written buffer as its victim once it is
 * let go, find the block uncached and, with the count unmoved, keep bytes
 * its staged read took before the write, where Linux's readahead puts each
 * folio in the page cache, locked, before it reads (mm/readahead.c:268,
 * 273, 290).
 */
static int write_run_met(struct bbuf *first, uint64_t *last, uint32_t flags,
                         const struct sync_scope *scope, struct buffer_wait *met,
                         struct sync_turns *turns)
{
    struct bbuf **run = run_held;
    block_device_t *dev = first->dev;
    uint32_t bytes = 0, lf, data = 0, row = 0;
    int n, i, rc, held;

    n = run_gather(first, scope);
    *last = first->blk;
    if (n == 1) {
        return write_one_met(first, flags, met, turns);
    }
    rc = run_flush_before(run, n) ? order_flush(dev, run, n) : 0;
    if (rc == 0 && (dev->flags & BLOCK_WRITES_HALTED)) {
        rc = -EIO;
    }
    if (rc != 0) {
        for (i = 0; i < n; i++) {
            let_go(run[i]);
        }
        stage_free();
        return rc;
    }
    for (i = 0; i < n; i++) {
        k_memcpy(run_stage + bytes, run[i]->data, run[i]->bytes);
        bytes += run[i]->bytes;
        run_versions[i] = run[i]->touched;
    }
    held = wb_out();
    rc = block_request_flags(dev, 1, block_lba(dev, first->blk), bytes / BLOCK_SECTOR_SIZE,
                             run_stage, flags);
    wb_back(held);
    if (rc != 0) {
        lf = cache_lock();
        for (i = 0; i < n; i++) {
            run[i]->nameless = 0; /* the device may have any of them */
            data |= sectors_of(run[i], valid_sectors(run[i]), 0);
        }
        cache_unlock(lf);
        if (data && data_alone(dev, &row)) {
            for (i = 0; i < n; i++) {
                data_again(run[i], WHOLE_BUFFER, run_versions[i], row);
            }
            rc = 1;
        } else {
            klog(KLOG_WARN, "bcache", "write: sector %d failed (%d), %d blocks kept dirty",
                 (int)block_lba(dev, first->blk), rc, n);
            write_failed_mark(dev, first);
            vfs_device_failed(dev, block_lba(dev, first->blk), rc);
        }
    }
    if (rc == 0) {
        count_written(dev, run, n, flags);
    }
    if (rc != 1 && dev->journal_wrote) {
        for (i = 0; i < n; i++) {
            sectors_written(run[i], valid_sectors(run[i]), run_versions[i], rc);
        }
    } else if (rc == 0) {
        written_clean(run, n); /* before the let_go: a fill may take a buffer once let go */
    }
    *last = rc == 1 ? first->blk : run[n - 1]->blk;
    for (i = 0; i < n; i++) {
        let_go(run[i]);
    }
    stage_free(); /* last: `run` is `run_held`, which the next run fills */
    return rc;
}

/** `write_run_met` that waits itself. */
static int write_run(struct bbuf *first, uint64_t *last, uint32_t flags,
                     const struct sync_scope *scope)
{
    return write_run_met(first, last, flags, scope, 0, 0);
}

/*
 * Several writes at once.
 *
 * A write that no order binds to another need not wait for its answer: a sync
 * sends the next one meanwhile, up to what a set of the block layer holds
 * (block/writes.h), as Linux's writeback has many bios out. So goes every block
 * that waits for nothing at that time, neither for another block (`way_to`) nor
 * for the disk's flush (`flush_due`). A write that is out leaves its buffers
 * dirty until it has ended, so that a block that must follow one of them still
 * finds it on its way, and is left for the pass's next scan (`several_wait`),
 * which comes after the end of every write and, on a disk that keeps a cache,
 * one flush. A block that can neither go nor be left goes alone: the sync first
 * ends the writes it has out.
 *
 * The buffers of a write are held for it until it has ended, but on a list of
 * the write's own and not on their caller's (`held_list`), which the hold rules
 * read as what the caller has when it waits. A sync with writes out waits for
 * nothing but their answers, neither for a buffer, whose holder may want one of
 * these, nor for room among the requests, some of which may be its own. So the
 * rules hold as if it had none, and it ends them all before it waits for
 * anything else, sends a block that waits for others, or returns. Nothing is
 * flushed, then, while a write that the flush must cover is out.
 *
 * A write that fails marks its own first buffer and keeps its buffers dirty, as
 * a run's does. The others end as they will, no more are sent, and the sync
 * answers the first error. One whose failure is files' data's alone
 * (`several_again`) stops nothing: its buffers go again alone.
 */

/* The most buffers held for writes that are out: 1 MiB, as much as one run of a
 * sync has alone. The longest run is half of that, so that a large copy has two
 * out. With more, an fsync beside the copy, which waits for what the disk was
 * sent before its own writes, would take longer than with one run at a time
 * (dev-log/95-ext4/several-writes.md). */
#define SEVERAL_BLOCKS 256u

/* A write that is out. */
struct sync_write {
    struct bbuf *held; /* its buffers in the order of their blocks, the
                        * states of one from the oldest on, of which the last
                        * goes; NULL with none out */
    uint64_t mark;     /* `marks` when they were held */
    uint64_t lba;
    uint32_t count;   /* the sectors it writes */
    uint32_t sectors; /* those of each buffer, a bit each, or WHOLE_BUFFER */
};

/* The writes a call has out, each at its place in the set. */
struct sync_several {
    struct block_writes set;
    struct sync_write write[BLOCK_WRITES_MOST];
    const struct bbuf *parted; /* a buffer of which more is yet to be sent, or NULL */
    uint32_t flags;            /* the request flags of each */
    uint32_t blocks;           /* the buffers held for them, */
    uint32_t room;             /* and the most that may be */
    uint32_t most;             /* the longest run, shorter once the heap had no memory
                                * for one */
    int on;                    /* the device and the caller can have several out */
    int leaves;                /* a block that waits for others is left for later */
    uint32_t sent;             /* the blocks and runs sent, for the caller to clear */
    uint64_t flushed;          /* one more than the block last flushed for, or 0 */
    int rc;                    /* the first failure */
};

/** Make `out` ready for the writes of a call of `scope` to `dev`. */
static void several_open(struct sync_several *out, block_device_t *dev,
                         const struct sync_scope *scope)
{
    uint32_t most = block_max_sectors(dev) >> block_places(dev), quarter = bcache_limit() / 4u;

    k_memset(out, 0, sizeof(*out));
    out->flags = scope->flags;
    out->room = quarter < SEVERAL_BLOCKS ? quarter : SEVERAL_BLOCKS;
    out->most = most < out->room / 2u ? most : out->room / 2u;
    out->on = block_writes_open(&out->set, dev);
}

/** Let `b`, held for writes of `out`, go when none of them is out or yet to be
 * sent. `wb_lock` is held. */
static void several_let_go(struct sync_several *out, struct bbuf *b)
{
    int i;

    if (b == out->parted) {
        return;
    }
    for (i = 0; i < BLOCK_WRITES_MOST; i++) {
        if (out->write[i].held == b) {
            return;
        }
    }
    out->blocks--;
    let_go(b);
}

/** Whether the write `w`, which failed, is the loss of files' data alone: its
 * buffers go again by themselves then (`data_again`), for the pass's next scan
 * to find. `wb_lock` is held. */
static int several_again(const struct sync_write *w)
{
    uint32_t data = 0, row = 0;
    struct bbuf *b;

    for (b = w->held; b; b = b->hold_next) {
        if (b->version || b->older) {
            return 0;
        }
        data |= sectors_of(b, w->sectors & valid_sectors(b), 0);
    }
    if (!data || !data_alone(w->held->dev, &row)) {
        return 0;
    }
    for (b = w->held; b; b = b->hold_next) {
        data_again(b, w->sectors, b->touched <= w->mark ? b->touched : 0, row);
    }
    return 1;
}

/** End the write `w` of `out`, which is in no place any more, with `rc`, as
 * `write_run_met` ends a run and `write_owed` a stretch, which leaves the rest
 * of its buffer dirty though the journal has ended meanwhile. `wb_lock` is
 * held. */
static void several_ended(struct sync_several *out, const struct sync_write *w, int rc)
{
    block_device_t *dev = w->held->dev;
    struct bbuf *b, *next;
    int again = 0;

    if (rc != 0) {
        uint32_t lf = cache_lock();

        for (b = w->held; b; b = b->hold_next) {
            b->nameless = 0; /* the device may have any of them */
        }
        cache_unlock(lf);
        again = several_again(w);
    }
    if (rc != 0 && !again) {
        klog(KLOG_WARN, "bcache", "write: sector %d failed (%d), %d sectors kept dirty",
             (int)w->lba, rc, (int)w->count);
        for (b = w->held; b && b->blk == w->held->blk; b = b->hold_next) {
            write_failed_mark(dev, b);
        }
        vfs_device_failed(dev, w->lba, rc);
        out->rc = out->rc != 0 ? out->rc : rc;
    }
    for (b = w->held; b; b = next) {
        next = b->hold_next;
        if (rc == 0) {
            count_written(dev, &b, 1, out->flags);
        }
        if (again) {
            several_let_go(out, b);
            continue;
        }
        if (dev->journal_wrote || w->sectors != WHOLE_BUFFER) {
            sectors_written(b, w->sectors & valid_sectors(b),
                            b->touched <= w->mark ? b->touched : 0, rc);
        } else if (rc == 0) {
            written_clean(&b, 1); /* before the let_go, as `write_run_met` says */
        }
        several_let_go(out, b);
    }
}

/** End every write of `out` that the disk has answered; when it has answered
 * none, sleep for one with `wait` set, with `wb_lock` given up. */
static void several_end(struct sync_several *out, int wait)
{
    int rc, place = block_writes_end(&out->set, 0, &rc);

    if (place < 0 && wait) {
        int held = wb_out();

        place = block_writes_end(&out->set, 1, &rc);
        wb_back(held);
    }
    while (place >= 0) {
        struct sync_write w = out->write[place];

        out->write[place].held = 0;
        several_ended(out, &w, rc);
        place = block_writes_end(&out->set, 0, &rc);
    }
}

/** End every write of `out`: 0, or the first failure of any since the call
 * began. */
static int several_drain(struct sync_several *out)
{
    while (out->set.n > 0) {
        several_end(out, 1);
    }
    return out->rc;
}

/**
 * Send the write `w`, whose bytes begin `at` bytes into its first buffer, and
 * let the disk answer it later; with no room for it, end one first. `wb_lock`
 * is given up while the bytes are copied and sent, since nothing is stored in a
 * buffer held for a write.
 *
 * @return 0 with the write out, or ended with its failure in `out->rc`; or with
 *         the buffers still held and nothing sent, -EIO when another write has
 *         failed or the device's writes were halted (`bcache_halt_writes`), be
 *         it during a wait here, and -ENOMEM, with none out, when the heap has
 *         no memory for a request longer than a page.
 */
static int several_send(struct sync_several *out, const struct sync_write *w, uint32_t at)
{
    int place, rc = 0;

    for (;;) {
        uint8_t *to;
        int held;

        if (out->rc != 0 || (w->held->dev->flags & BLOCK_WRITES_HALTED)) {
            return -EIO;
        }
        held = wb_out();
        place = block_writes_begin(&out->set, w->lba, w->count, &to);
        if (place >= 0) {
            uint32_t left = w->count * BLOCK_SECTOR_SIZE;
            const struct bbuf *b;

            for (b = w->held; b; b = b->hold_next) {
                uint32_t n = b->bytes - at < left ? b->bytes - at : left;

                if (b->hold_next && b->hold_next->blk == b->blk) {
                    continue; /* a newer state goes in its place */
                }
                k_memcpy(to, b->data + at, n);
                to += n;
                left -= n;
            }
            out->write[place] = *w;
            rc = block_writes_send(&out->set, place, out->flags);
        }
        wb_back(held);
        if (place != -EAGAIN) {
            break;
        }
        several_end(out, 1);
    }
    if (place == -ENOMEM && w->count > BLOCK_REQ_SECTORS) {
        return place;
    }
    if (place < 0) {
        several_ended(out, w, place);
    } else if (rc != 0) {
        out->write[place].held = 0;
        several_ended(out, w, rc);
    }
    return 0;
}

/** Hold `b` for the write `w`, behind its last buffer `last`, or NULL for the
 * first; `cache_spin` is held. */
static void several_hold(struct sync_write *w, struct bbuf *last, struct bbuf *b)
{
    b->holder = caller_pid();
    mark_writing(b);
    b->hold_next = 0;
    if (last) {
        last->hold_next = b;
    } else {
        w->held = b;
        w->mark = marks;
    }
}

/** Send the sectors that `b` owes, some of them alone (`goes_in_part`), in a
 * write for each stretch, and hold `b` until the last has ended. 0; or 1 when
 * another holds it, or when some were not sent, since a write has failed or
 * the device's writes were halted. */
static int several_parts(struct sync_several *out, struct bbuf *b)
{
    struct sync_write w;
    uint32_t flags = cache_lock(), left = b->owed;
    int rc = 0;

    if (b->holder != -1) {
        cache_unlock(flags);
        return 1;
    }
    several_hold(&w, 0, b);
    cache_unlock(flags);
    out->blocks++;
    out->parted = b;
    while (left && rc == 0) {
        uint32_t at;

        w.count = stretch_take(&left, &at);
        w.lba = block_lba(b->dev, b->blk) + at;
        w.sectors = ((1u << w.count) - 1u) << at;
        rc = several_send(out, &w, at * BLOCK_SECTOR_SIZE);
    }
    out->parted = 0;
    several_let_go(out, b);
    return rc != 0;
}

/** Hold `b` for the write `w`, behind its last buffer `end`, or NULL for the
 * first, and with it the newer states of its block up to the newest that may go
 * in its place (`newest_ready`), whose bytes are written. That one, with their
 * count added to `*n`. `cache_spin` is held. */
static struct bbuf *several_states(struct sync_write *w, struct bbuf *end, struct bbuf *b,
                                   uint32_t *n)
{
    int order = b->order;

    several_hold(w, end, b);
    for (++*n; b->version == 1; ++*n) {
        struct bbuf *u = b->newer;

        if (!u || u->holder != -1 || u->order != order || !stands_in(u)) {
            break;
        }
        several_hold(w, b, u);
        b = u;
    }
    return b;
}

/** The state of the block after `b` that goes behind it in a run of `scope`
 * from `first` (`run_takes`), the oldest not on the device yet, or NULL. One
 * that needs a flush of the disk before it does not go. `cache_spin` is
 * held. */
static struct bbuf *several_after(struct bbuf *first, const struct bbuf *b,
                                  const struct sync_scope *scope)
{
    struct bbuf *next = b->bytes == block_whole(b->dev) ? index_find(b->dev, b->blk + 1) : 0;

    while (next && next->older) {
        next = next->older;
    }
    if (!next || !run_takes(first, next, scope) ||
        (follows(next) && flush_wants(next->dev, &next, 1))) {
        return 0;
    }
    return next;
}

/**
 * Send a run from `first`, which waits for nothing: it and the blocks after it
 * that a run of `scope` takes (`several_after`), `most` at most, each in the
 * newest state that may go now (`several_states`). The request has a buffer of
 * its own for the bytes, where a run that goes alone has the staging buffer.
 * `*last` receives the last block sent. 0; or 1 with nothing sent, when another
 * holds `first`, when another write has failed or the device's writes were
 * halted, or when the heap has no memory for so long a run and the next is to
 * be half as long.
 */
static int several_run(struct sync_several *out, struct bbuf *first, uint64_t *last, uint32_t most,
                       const struct sync_scope *scope)
{
    struct bbuf *b = first, *end = 0, *next;
    struct sync_write w;
    uint32_t held = 0, n, flags = cache_lock();
    int rc;

    if (first->holder != -1) {
        cache_unlock(flags);
        return 1;
    }
    w.lba = block_lba(first->dev, first->blk);
    w.count = 0;
    w.sectors = WHOLE_BUFFER;
    for (n = 0; b && held < most; n++) {
        end = several_states(&w, end, b, &held);
        w.count += b->bytes / BLOCK_SECTOR_SIZE;
        b = several_after(first, end, scope);
    }
    *last = end->blk;
    cache_unlock(flags);
    out->blocks += held;
    rc = several_send(out, &w, 0);
    if (rc == 0) {
        return 0;
    }
    out->most = rc == -ENOMEM ? n / 2u : out->most;
    for (b = w.held; b; b = next) {
        next = b->hold_next;
        several_let_go(out, b);
    }
    return 1;
}

/* What `several_next` did. */
#define SEVERAL_SENT  0 /* the block is on its way, or its write has failed */
#define SEVERAL_LOOK  1 /* it slept: the caller looks for the block again */
#define SEVERAL_ALONE 2 /* nothing: the caller writes the block alone, with none out */
#define SEVERAL_LEFT  3 /* nothing: the block waits for others (`leaves`) */

/** Send `b`, which waits for nothing and nobody holds, for `several_next`: 0,
 * SEVERAL_LOOK with nothing sent, or the -errno of a write that failed, with
 * none out. */
static int several_put(struct sync_several *out, struct bbuf *b, uint32_t most,
                       const struct sync_scope *scope, uint64_t *last)
{
    int rc;

    if (out->set.n == BLOCK_WRITES_MOST || out->blocks + out->most > out->room) {
        several_end(out, 1);
        return SEVERAL_LOOK;
    }
    *last = b->blk;
    if (goes_in_part(b)) {
        rc = several_parts(out, b);
    } else {
        rc = several_run(out, b, last, most < out->most ? most : out->most, scope);
    }
    if (rc == 0) {
        out->sent++;
        return SEVERAL_SENT;
    }
    rc = several_drain(out); /* a stretch of `b` may be out */
    return rc != 0 ? rc : SEVERAL_LOOK;
}

/**
 * Send the blocks on the way to `b` that wait for nothing and that nobody holds
 * (`way_level`), each looked up again, since the call sleeps for the disk's
 * answers. They are written whether the caller's scope has them or not, as
 * `write_ready` writes them. 0, or the -errno of a write that failed, with none
 * out.
 */
static int several_way(struct sync_several *out, struct bbuf *b)
{
    block_device_t *dev = b->dev;
    uint64_t blk[WAY_LEVEL], last;
    struct sync_scope any;
    int i = 0, n = way_level(b, blk), rc;

    k_memset(&any, 0, sizeof(any));
    while (i < n) {
        uint32_t flags = cache_lock();
        struct bbuf *c = index_find(dev, blk[i]);
        int ready;

        while (c && c->older) {
            c = c->older;
        }
        ready = c && c->dirty && c->holder == -1 && !c->alone && !names_lost(c) &&
                !(dev->flags & BLOCK_WRITES_HALTED);
        cache_unlock(flags);
        ready = ready && !way_to(c) && !(follows(c) && flush_due(dev, &c, 1));
        rc = ready ? several_put(out, c, RUN_BLOCKS, &any, &last) : 0;
        if (rc < 0) {
            return rc;
        }
        i += rc == 0;
    }
    return 0;
}

/**
 * What to do with `b`, which waits for others, on a call that leaves such
 * blocks for later: the blocks it waits for are sent (`several_way`), but for
 * one that is out already. When it waits for the disk's flush alone, since the
 * cache has lost count of what the disk answered without one (`writes_lost`),
 * the flush is made here, once for a block: every later block that waits would
 * be left for it.
 *
 * @return SEVERAL_LEFT, SEVERAL_LOOK after a flush, or -errno with none out.
 */
static int several_wait(struct sync_several *out, struct bbuf *b, const struct bbuf *way)
{
    block_device_t *dev = b->dev;
    uint64_t blk = b->blk;
    uint32_t flags;
    int rc, lost;

    if (way) {
        rc = own_write(way) ? 0 : several_way(out, b);
        return rc != 0 ? rc : SEVERAL_LEFT;
    }
    flags = cache_lock();
    lost = dev->writes_lost > dev->writes_flushed;
    cache_unlock(flags);
    if (!lost || out->flushed == blk + 1u) {
        return SEVERAL_LEFT;
    }
    out->flushed = blk + 1u;
    rc = several_drain(out);
    rc = rc != 0 ? rc : cache_flush(dev);
    return rc != 0 ? rc : SEVERAL_LOOK;
}

/**
 * Send the dirty buffer `b`, which a call of `scope` writes next, beside the
 * writes it has out, in a run of at most `most` blocks. `*last` receives the
 * last block sent. One that waits for a block not on the device yet, a write
 * that is out among them, or for the disk's flush, is left when `out` leaves
 * such (`several_wait`), and otherwise goes alone, once the writes out have
 * ended, as does one that another holds, one that waits for a block another
 * holds or for one that goes alone, one whose run has failed, one that may name
 * refused data (`names_lost`), or one whose device takes no writes any more.
 * `wb_lock` is held, and is not given up when the answer is SEVERAL_ALONE.
 *
 * @return SEVERAL_*, or the -errno of a write that failed, with none out.
 */
static int several_next(struct sync_several *out, struct bbuf *b, uint32_t most,
                        const struct sync_scope *scope, uint64_t *last)
{
    struct bbuf *way;
    int rc, waits, alone;

    if (!out->on) {
        return SEVERAL_ALONE;
    }
    several_end(out, 0);
    if (out->rc != 0) {
        return several_drain(out);
    }
    way = follows(b) ? way_to(b) : 0;
    waits = way || (follows(b) && flush_due(b->dev, &b, 1));
    alone = b->holder != -1 || (way && way->holder != -1 && !own_write(way)) || b->alone ||
            names_lost(b) || (way && (way->alone || names_lost(way))) ||
            (b->dev->flags & BLOCK_WRITES_HALTED) || (waits && !out->leaves);
    if (alone && out->set.n == 0) {
        return SEVERAL_ALONE;
    }
    if (alone) {
        rc = several_drain(out);
        return rc != 0 ? rc : SEVERAL_LOOK;
    }
    return waits ? several_wait(out, b, way) : several_put(out, b, most, scope, last);
}

/** The valid byte count of block `blk`: whole, or the device's short tail. */
static uint32_t block_bytes(block_device_t *dev, uint64_t blk)
{
    uint64_t left = dev->sector_count - block_lba(dev, blk);

    if (left >= 1u << block_places(dev)) {
        return block_whole(dev);
    }
    return (uint32_t)left * BLOCK_SECTOR_SIZE;
}

static struct bbuf *get(block_device_t *dev, uint64_t blk, int blank, int *fresh, int *error);
static int fill_run(block_device_t *dev, uint64_t blk);
static int fill_run_checked(block_device_t *dev, uint64_t blk);
static int firsts_pending(const block_device_t *dev);

/* The answer of `firsts_pending` for the device last asked about, kept for
 * one walk of the release order. It is a hint: a walk that lets
 * `cache_spin` go keeps it meanwhile, when a reader without `wb_lock` may
 * take or let go of a `first`, and the write of an `after` checks again
 * through `write_firsts`. */
struct first_ask {
    const block_device_t *dev;
    int pending;
};

/**
 * Whether a miss for a block of `filling` may take `b`. Not one that is held
 * or kept for a fill or by a journal (`journal_bars`), nor a dirty one when
 * `clean` asks for a clean one, or whose last write failed, whose write the
 * caller may not make (`victim_may_be_written`), a block that names others and
 * waits for one (`way_to`), or an `after` whose device has a `first` that
 * cannot be written now. `cache_spin` is held, and `wb_lock` too unless `clean`
 * is set.
 *
 * When `b` waits for an image of a block (`version`) that a miss may write
 * now, and `image` is not NULL, the image is given in `*image`: images are
 * on no list a reclaim walks, and a cache whose buffers all wait for images,
 * as a directory's block and its inode's table block do after the
 * directory grows, has no victim until one is written.
 */
static int victim_fit(struct bbuf *b, block_device_t *filling, struct first_ask *ask, int clean,
                      struct bbuf **image)
{
    struct bbuf *d;

    if (b == fill_keep || journal_bars(b) || barred(b)) {
        return 0;
    }
    if (!b->dirty) {
        return 1;
    }
    if (clean || write_barred(b) || !victim_may_be_written(b->dev, filling)) {
        return 0;
    }
    if ((names_blocks(b) || ordered(b)) && (d = way_to(b)) != 0) {
        if (image && d->version == 1 && victim_fit(d, filling, ask, 0, 0)) {
            *image = d;
        }
        return 0;
    }
    if (b->order != BCACHE_ORDER_AFTER) {
        return 1;
    }
    if (b->dev != ask->dev) {
        ask->dev = b->dev;
        ask->pending = firsts_pending(b->dev);
    }
    return !ask->pending;
}

/**
 * The least recently released buffer a miss for a block of `filling` may
 * take (`victim_fit`), or NULL when there is none.
 *
 * Each buffer passed over is moved to the tail of the release order, so
 * that the next search does not read it again before every buffer now
 * ahead of it has been taken or passed over too. A miss on a full cache
 * then reads the buffer it takes and those it passes over, and a buffer
 * that stays unfit, such as one whose device fails its writes, costs a
 * read for each turn of the whole cache and not one for every miss. The
 * search stops once `*passed`, the buffers the caller's search has passed
 * over, reaches the count of buffers, which means every buffer was passed
 * over. It reads at most WALK_BATCH buffers in one call and then answers
 * NULL with `*more` set, for the caller to let `cache_spin` go and search
 * again, as Linux's LRU scan goes a batch at a time. A buffer let go
 * meanwhile may have been passed over and moved behind the search, fit
 * now, so a turn that ends with nothing taken is followed by another when
 * something was let go during it (`victim_any`). With `clean` set only a
 * clean buffer is taken. A dirty image a buffer passed over waits for is
 * answered in its place (`victim_fit`), for the caller to write, since an
 * image is never keyed: the write lets the buffer that waited be taken by
 * a later search. `cache_spin` is held, and `wb_lock`, which the tests of
 * a dirty buffer read under, unless `clean` is set.
 */
static struct bbuf *victim_find(block_device_t *filling, uint32_t *passed, int *more, int clean)
{
    struct first_ask ask = {0, 0};
    struct bbuf *b, *image;
    int n = 0;

    *more = 0;
    while ((b = lru_head) != 0 && *passed < nbufs) {
        if (n++ == WALK_BATCH) {
            *more = 1;
            return 0;
        }
        stat_visits++;
        image = 0;
        if (victim_fit(b, filling, &ask, clean, &image)) {
            return b;
        }
        if (image) {
            return image;
        }
        lru_del(b);
        lru_add_tail(b);
        (*passed)++;
    }
    return 0;
}

/* How many times a victim search retries a turn in which no buffer went fit
 * before a miss looks for a holder to wait for. Linux's allocator counts
 * only reclaim loops that made no progress, setting the count to 0 after one
 * that made some, and retries MAX_RECLAIM_RETRIES (16) of them
 * (mm/internal.h:460-464, mm/page_alloc.c:4179-4185). */
#define SEARCH_TURNS 16

/* A miss's search for a victim, kept while it lets `cache_spin` go between
 * batches. A turn begins with `passed` 0. */
struct victim_search {
    uint32_t passed; /* the buffers this turn has passed over */
    uint32_t begun;  /* `fit_gos` when this turn began */
    int idle;        /* the turns in a row in which no buffer went fit */
    int ended;       /* a turn has just ended: the caller gives way */
    int clean;       /* it takes a clean buffer alone, without `wb_lock` */
};

/**
 * The victim a miss takes under `wb_lock`, or with interrupts off without
 * it: an empty buffer, a new one while the cache is under its limit, or the
 * least recently released one `filling` may take (`victim_find`), clean
 * when `s->clean` says so, with `*more` set and NULL when the search lets
 * `cache_spin` go before its next batch.
 *
 * A turn that passes over every buffer is progress when a buffer a miss
 * may take was let go during it (`fit_gos`), perhaps behind the turn, which
 * the next turn reads: a clean one, or a dirty one whose write is not
 * barred, which the next turn writes and takes. Linux's
 * `should_reclaim_retry` sets `no_progress_loops` to 0 after a reclaim
 * that made progress (mm/page_alloc.c:4179-4180), and retries while the
 * reclaimable pages, its dirty file pages among them, could meet the
 * watermark (mm/page_alloc.c:4206-4219); its getblk never fails
 * (`__getblk_slow`, fs/buffer.c:1131-1140). A release of a buffer whose
 * write is barred is not progress, since no search takes it. A turn in
 * which no such buffer was let go is counted, and is retried SEARCH_TURNS
 * times in a row before the search ends. A miss then waits for a dirty buffer
 * that others hold or read when the hold order permits (`victim_busy`), and has
 * one made past the limit where others have clean ones alone or it may not wait
 * (`victim_retry`): scans without a release do not prove that outstanding I/O
 * cannot finish. Linux's __bread_gfp uses __GFP_NOFAIL for its buffer
 * allocation (fs/buffer.c), rather than giving up on a count of scans.
 *
 * A buffer let go at every turn and taken again before the search reaches
 * it keeps the search going, so every turn ends with `s->ended` set, for
 * `get` to give way before the next one, as `should_reclaim_retry` calls
 * cond_resched before each retry (mm/page_alloc.c:4226-4233): what could
 * make a buffer fit, a write or a sync, then runs, and the search holds
 * `wb_lock` for one turn at a time.
 * `cache_spin` is held.
 */
static struct bbuf *victim_any(block_device_t *filling, struct victim_search *s, int *more)
{
    struct bbuf *b = take_empty();

    *more = 0;
    if (!b && may_grow()) {
        b = buffer_new();
    }
    if (b) {
        return b;
    }
    if (s->passed == 0) {
        s->begun = fit_gos;
    }
    b = victim_find(filling, &s->passed, more, s->clean);
    if (b || *more || s->passed == 0) {
        return b;
    }
    if (fit_gos != s->begun) {
        s->idle = 0;
    } else if (++s->idle > SEARCH_TURNS) {
        return 0;
    }
    s->passed = 0;
    s->ended = 1;
    *more = 1;
    return 0;
}

/**
 * Whether another caller holds `b`, has its turn at it or reads it in place,
 * and the end of that lets reclaim proceed, with `b` itself or with the buffers
 * that wait for its write. One that a journal keeps, or a dirty one whose write
 * is barred, stays unfit after it. `wb_lock` and `cache_spin` are held.
 */
static int busy_ends(struct bbuf *b)
{
    return !journal_bars(b) && b->holder != caller_pid() && barred(b) &&
           !(b->dirty && write_barred(b));
}

/**
 * Whether a miss for a block of `filling` may wait for the end of what others
 * do with `b` (`busy_ends`), without a cycle: the buffer follows every buffer
 * the caller holds in the hold order, and its device is one the caller may
 * write (`victim_may_be_written`), whose holders want no lock the caller has,
 * to fill a clean buffer as little as to write a dirty one. `wb_lock` and
 * `cache_spin` are held.
 */
static int busy_awaited(const struct bbuf *b, block_device_t *filling)
{
    const struct bbuf *held;

    if (!victim_may_be_written(b->dev, filling)) {
        return 0;
    }
    for (held = *held_list(); held; held = held->hold_next) {
        stat_visits++;
        if (held->dev &&
            (held->dev == b->dev ? held->blk >= b->blk : !block_is_below(b->dev, held->dev))) {
            return 0;
        }
    }
    return 1;
}

/**
 * A buffer whose holder, turn or readers a miss with nothing to take waits for
 * (`busy_ends`, `busy_awaited`), or NULL, with `*past` set when there are such
 * buffers but none it is to wait for: one of the list of all buffers, or an
 * older image of one, which is not on that list and may be all that the rest of
 * the cache waits for. A clean one is waited for only with `clean` set. The
 * caller holds `wb_lock`, which keeps the images of a block, and `cache_spin`,
 * taken with `*flags`; the walk gives the spinlock up every WALK_BATCH buffers.
 * A returned buffer stays so until the caller files its wait with
 * `wait_unheld`, under the hold of the spinlock it was found in.
 */
static struct bbuf *victim_busy(block_device_t *filling, uint32_t *flags, int clean, int *past)
{
    struct bbuf *b, *v;
    uint32_t n = 0;

    *past = 0;
    for (b = bufs; b; b = bufs_next(b, &n, flags)) {
        for (v = b; v; v = v->older) {
            stat_visits++;
            if (busy_ends(v)) {
                if ((v->dirty || clean) && busy_awaited(v, filling)) {
                    return v;
                }
                *past = 1;
            }
            if (v->older && ++n % WALK_BATCH == 0) {
                *flags = walk_pause(b, 0, *flags);
            }
        }
    }
    return 0;
}

/** Let `cache_spin`, taken with `flags`, go between two batches of a victim
 * search, and at a turn's end give way (`victim_any`): pass `wb_lock` to a
 * processor waiting for it and take the switch the tick asked for, unless the
 * caller runs with interrupts off, as a fault on a mapping inside a call with
 * interrupts off reads its block in place (`filemap_read`), and must not sleep.
 * Linux's cond_resched does nothing then (`__cond_resched`,
 * kernel/sched/core.c:7287-7292). */
static void search_pause(struct victim_search *s, uint32_t flags)
{
    int held;

    cache_unlock(flags);
    if (s->ended) {
        s->ended = 0;
        held = wb_out();
        sched_give_way();
        wb_back(held);
    }
}

/**
 * What a miss does whose search `s` found nothing to take: it searches again
 * after the end of a hold or a share (`victim_busy`), or after a release during
 * the look for one, or takes a buffer made past the cache's limit. The caller
 * holds `cache_spin`, taken with `*flags`, and `wb_lock` unless `s->clean`
 * forbids sleeping. Returns 1 for a new search, with the spinlock given up, or
 * 0 with it still held and the buffer made in `*made`, or NULL there when no
 * other caller has one that the search could take. The write lock is given up
 * for a wait.
 *
 * A clean buffer that others have is waited for only when the heap is low.
 * Whoever waits beside many others takes the buffer let go no sooner than they
 * do, and with every buffer held at each moment by a reader of a slow disk a
 * miss for a fast one could wait for minutes. The end of a dirty one's hold is
 * its write, which others wait for with it.
 *
 * A buffer is made past the limit in place of that wait, and where the caller
 * may not wait (`busy_awaited`), since others may wait for a block that it
 * holds or for its locks. Linux allocates there: its getblk has no limit but
 * memory. Those so made are no more than callers hold at once, since a miss
 * takes a clean one that nobody holds first, and a shrink gives them back as
 * any other.
 * While the heap has none to give, the caller gives way and searches again, as
 * __GFP_NOFAIL has Linux's allocator do.
 */
static int victim_retry(block_device_t *filling, struct victim_search *s, uint32_t *flags,
                        struct bbuf **made)
{
    uint32_t seen = fit_gos;
    int past = 0, low = kheap_lacks(KHEAP_LOW_SHARE) != 0;
    struct bbuf *busy = s->clean ? 0 : victim_busy(filling, flags, low, &past);

    *made = 0;
    if (busy) {
        stat_waits++;
        wait_unheld(busy, *flags);
    } else if (fit_gos != seen) {
        cache_unlock(*flags);
    } else {
        *made = past ? buffer_new() : 0;
        if (*made || !past) {
            return 0;
        }
        s->ended = 1;
        search_pause(s, *flags);
    }
    s->passed = 0;
    s->idle = 0;
    return 1;
}

/* The buffers at the head of the release order a miss reads for a clean
 * victim, before it takes `wb_lock` for the whole search. */
#define CLEAN_LOOK 32

/**
 * A victim a miss may take without `wb_lock`: an empty buffer, a new one while
 * the cache is under its limit, or the least recently released clean buffer
 * among the first CLEAN_LOOK of the release order that nobody holds and neither
 * a fill nor a journal keeps; NULL otherwise, for the search under `wb_lock`,
 * which writes a dirty one. A buffer nobody holds stays clean while
 * `cache_spin` is held, since only a holder marks one dirty. `cache_spin` is
 * held.
 */
static struct bbuf *victim_clean(void)
{
    struct bbuf *b = take_empty();
    int n = 0;

    if (!b && may_grow()) {
        b = buffer_new();
    }
    if (b) {
        return b;
    }
    for (b = lru_head; b && n < CLEAN_LOOK; b = b->lru_next, n++) {
        stat_visits++;
        if (b != fill_keep && !b->dirty && !pinned(b) && !barred(b)) {
            return b;
        }
    }
    return 0;
}

/**
 * Whether one of `dev`'s dirty `first` buffers cannot be written now: held,
 * barred (`write_barred`), or a block that names others and waits for one.
 * An `after` buffer of the device is then not a victim, since its write
 * might pass the first: a reclaim does not ask which firsts it follows.
 */
static int firsts_pending(const block_device_t *dev)
{
    const struct bbuf *b;

    for (b = firsts.head; b; b = b->dirty_next) {
        stat_visits++;
        if (b->dev == dev && (b->holder != -1 || write_barred(b) ||
                              ((names_blocks(b) || ordered(b)) && way_to(b)))) {
            return 1;
        }
    }
    return 0;
}

/**
 * Write `dev`'s unheld dirty `first` buffers, each held across its write,
 * before a reclaim writes an `after` buffer of the device. Returns 0 with
 * nothing to write, 1 when something was written, and the first failure's
 * -errno, which marks that buffer and leaves the rest. Every write sleeps,
 * so the scan starts over after each one. A barred buffer (`write_barred`),
 * which may become barred while an earlier write sleeps, is left, and so is
 * a block that names others and waits for one.
 */
static int write_firsts(block_device_t *dev)
{
    struct bbuf *b;
    int wrote = 0;

again:
    for (b = firsts.head; b; b = b->dirty_next) {
        int rc;

        stat_visits++;
        if (b->dev != dev || b->holder != -1 || write_barred(b) ||
            ((names_blocks(b) || ordered(b)) && way_to(b))) {
            continue;
        }
        rc = write_one(b, 0);
        if (rc < 0) {
            return rc;
        }
        wrote = 1;
        goto again;
    }
    return wrote;
}

int bcache_cached(block_device_t *dev, uint64_t blk)
{
    uint32_t flags = cache_lock();
    int cached = index_find(dev, blk) != 0;

    cache_unlock(flags);
    return cached;
}

void bcache_forget(block_device_t *dev, uint64_t blk)
{
    uint32_t flags = cache_lock();
    struct bbuf *b = index_find(dev, blk);

    if (b && !b->dirty && !pinned(b) && !taken(b)) {
        make_empty(b);
    }
    cache_unlock(flags);
}

int bcache_state(block_device_t *dev, uint64_t blk)
{
    uint32_t flags = cache_lock();
    struct bbuf *b = index_find(dev, blk);
    int state = b == 0 ? 0 : b->dirty || b->kept || b->refused ? 2 : 1;

    cache_unlock(flags);
    return state;
}

/* The place changes under `wb_lock` alone (`bcache_dirty_ordered`), but only
 * by a mark of the caller's, who alone dirties the block, and the write
 * that cleans it clears it under both locks, so `cache_spin` is enough. */
int bcache_order(block_device_t *dev, uint64_t blk)
{
    uint32_t flags = cache_lock();
    struct bbuf *b = index_find(dev, blk);
    int order = b != 0 && b->dirty ? b->order : -1;

    cache_unlock(flags);
    return order;
}

void bcache_entry_new(block_device_t *dev, uint64_t blk)
{
    uint32_t flags = cache_lock();
    struct bbuf *b = index_find(dev, blk);

    if (b) {
        b->nameless = b->touched;
    }
    cache_unlock(flags);
}

void bcache_entry_waited(block_device_t *dev, uint64_t blk)
{
    uint32_t flags = cache_lock();
    struct bbuf *b = index_find(dev, blk);

    if (b) {
        b->nameless = 0;
    }
    cache_unlock(flags);
}

int bcache_entry_noted(block_device_t *dev, uint64_t blk)
{
    uint32_t flags = cache_lock();
    const struct bbuf *b = index_find(dev, blk);
    int noted = b && b->nameless != 0;

    cache_unlock(flags);
    return noted;
}

int bcache_entry_unwritten(const struct bbuf *b)
{
    if (b->holder != caller_pid()) {
        k_panic("bcache: hold rule: a look by a process that does not hold the buffer");
        return 0;
    }
    return b->dirty && !b->write_failed && !b->discard && b->nameless != 0;
}

uint64_t bcache_dirtied(block_device_t *dev, uint64_t blk)
{
    uint32_t flags = cache_lock();
    struct bbuf *b = index_find(dev, blk);
    uint64_t dirtied = b != 0 && b->dirty && !b->write_failed ? b->dirtied : 0;

    cache_unlock(flags);
    return dirtied;
}

int bcache_entry_only(block_device_t *dev, uint64_t blk)
{
    uint32_t flags = cache_lock();
    struct bbuf *b = index_find(dev, blk);
    int noted = b && b->only;

    if (b && b->dirty) {
        b->only = 1;
    }
    cache_unlock(flags);
    return noted;
}

/** The earliest dirtied of `dev`'s directory blocks on `list` that went dirty
 * at `upto` or before, with `only` set of those `bcache_entry_only` noted but
 * the block `but`, or NULL. `wb_lock` is held. */
static const struct bbuf *entry_oldest(const struct dirty_list *list, const block_device_t *dev,
                                       uint64_t upto, int only, uint64_t but)
{
    const struct bbuf *b;

    for (b = list->tail; b && b->dirtied <= upto; b = b->dirty_prev) {
        stat_visits++;
        if (b->dev == dev && b->entry && (!only || (b->only && b->blk != but))) {
            return b;
        }
    }
    return 0;
}

/** The least of `at`, unless 0, and the marks at which `dev`'s directory
 * blocks went dirty, at `upto` or before, that the disk answered and no flush
 * has covered: 1 when such a write found no room in the list, 0 for none. A
 * block written in two classes may have held entries at either. */
static uint64_t entries_unflushed(const block_device_t *dev, uint64_t upto, uint64_t at)
{
    uint32_t flags = cache_lock();
    int i;

    if (dev->writes_lost > dev->writes_flushed) {
        at = 1;
    }
    for (i = 0; i < UNFLUSHED_MAX; i++) {
        const struct unflushed *e = &unflushed[i];

        if (e->dev == dev && (e->c.entry || e->mixed) && e->c.dirtied <= upto &&
            (at == 0 || e->c.dirtied < at)) {
            at = e->c.dirtied;
        }
    }
    cache_unlock(flags);
    return at;
}

/* The dirty lists run from the earliest mark, so the first block found on
 * each is its oldest; a write the disk answered without its flush is looked
 * for only when no dirty block is left. */
uint64_t bcache_entry_pending(block_device_t *dev, uint64_t upto, uint64_t *blk)
{
    const struct bbuf *b, *f;
    uint64_t at = 0;

    *blk = ~(uint64_t)0;
    wb_take();
    b = entry_oldest(&dirties, dev, upto, 0, 0);
    f = entry_oldest(&firsts, dev, upto, 0, 0);
    if (!b || (f && f->dirtied < b->dirtied)) {
        b = f;
    }
    if (b) {
        *blk = b->blk;
        at = b->dirtied;
    }
    at = entries_unflushed(dev, upto, at);
    wb_give();
    return at;
}

int bcache_only_pending(block_device_t *dev, uint64_t upto, uint64_t but)
{
    int pending;

    wb_take();
    pending = entry_oldest(&dirties, dev, upto, 1, but) || entry_oldest(&firsts, dev, upto, 1, but);
    pending = pending || entries_unflushed(dev, upto, 0) != 0;
    wb_give();
    return pending;
}

int bcache_copy_cached(block_device_t *dev, uint64_t blk, uint32_t offset, void *out,
                       uint32_t count)
{
    uint32_t flags = cache_lock();
    struct bbuf *b = index_find(dev, blk);
    int copied = 0;

    if (b && !b->discard && b->holder == -1 && offset <= b->bytes && count <= b->bytes - offset) {
        k_memcpy(out, b->data + offset, count);
        copied = 1;
    }
    cache_unlock(flags);
    return copied;
}

int bcache_busy(block_device_t *dev, uint64_t blk)
{
    uint32_t flags = cache_lock();
    struct bbuf *b = index_find(dev, blk);
    int busy = b != 0 && barred(b);

    cache_unlock(flags);
    return busy;
}

int bcache_ready(block_device_t *dev, uint64_t blk)
{
    uint32_t flags = cache_lock();
    struct bbuf *b = index_find(dev, blk);
    int ready = b != 0 && !barred(b);

    cache_unlock(flags);
    return ready;
}

/** Sleep until the hold or the turn found on `dev`'s block `blk` ends, for
 * `bcache_wait_unheld` and, `killable`, for `bcache_wait_unheld_killable`: 0,
 * or -EINTR once SIGKILL is pending in a killable wait. A look for a moment
 * without a holder could go on for ever beside a process that takes the block
 * again and again. */
static int wait_block_unheld(block_device_t *dev, uint64_t blk, int killable)
{
    uint32_t flags = cache_lock();
    struct bbuf *b = index_find(dev, blk);

    if (!b || !barred(b)) {
        cache_unlock(flags);
        return 0;
    }
    if (killable && caller_killed()) {
        cache_unlock(flags);
        return -EINTR;
    }
    stat_waits++;
    wait_unheld_how(b, flags, killable);
    return killable && caller_killed() ? -EINTR : 0;
}

void bcache_wait_unheld(block_device_t *dev, uint64_t blk)
{
    (void)wait_block_unheld(dev, blk, 0);
}

int bcache_wait_unheld_killable(block_device_t *dev, uint64_t blk)
{
    return wait_block_unheld(dev, blk, 1);
}

/** The pointer-only gets log an exhausted search as before. */
static struct bbuf *get_legacy(block_device_t *dev, uint64_t blk, int blank, int *fresh)
{
    int error;
    struct bbuf *b = get(dev, blk, blank, fresh, &error);

    if (!b && error == -ENOMEM) {
        klog(KLOG_WARN, "bcache", "get: no free buffer");
    }
    return b;
}

struct bbuf *bcache_get(block_device_t *dev, uint64_t blk)
{
    return get_legacy(dev, blk, 0, 0);
}

struct bbuf *bcache_get_blank(block_device_t *dev, uint64_t blk)
{
    return get_legacy(dev, blk, 1, 0);
}

struct bbuf *bcache_get_status(block_device_t *dev, uint64_t blk, int blank, int *error)
{
    struct bbuf *b = get(dev, blk, blank, 0, error);

    if (b) {
        *error = 0;
    }
    return b;
}

/**
 * Key clean buffer `b` to block `blk` of `dev` and hold it, under
 * `cache_spin`; its bytes are not yet the block's.
 */
static void key_held(struct bbuf *b, block_device_t *dev, uint64_t blk)
{
    index_del(b);
    b->dev = dev;
    b->blk = blk;
    index_add(b);
    if (!b->lru_prev && lru_head != b) {
        lru_add_tail(b);
    }
    set_clean(b);
    b->order = 0;
    b->discard = 0;
    b->checked = 0;
    hold(b);
    b->bytes = block_bytes(dev, blk);
}

/**
 * Fill the victim `b`, which the caller holds and has just keyed to block
 * `blk` of `dev`, with zeros when `blank` is set and otherwise from the
 * device, unless the read check fails it (`bcache_set_read_check`). The
 * caller holds no lock of the cache's, since the read sleeps.
 * Returns `b`, or NULL when the read failed, with `b` let go and emptied.
 */
static struct bbuf *fill_victim(block_device_t *dev, uint64_t blk, struct bbuf *b, int blank)
{
    uint64_t cpus = 0;
    uint32_t flags;

    if (blank) {
        k_memset(b->data, 0, b->bytes);
        return b;
    }
    if ((read_check && read_check() != 0) ||
        device_read(dev, block_lba(dev, blk), b->bytes / BLOCK_SECTOR_SIZE, b->data) != 0) {
        flags = cache_lock();
        unhold_wake(b, &cpus);
        make_empty(b);
        cache_unlock(flags);
        sched_kick_cpus(cpus);
        return 0;
    }
    flags = cache_lock();
    stat_fills++;
    ahead_dev = dev;
    ahead_next = blk + 1;
    cache_unlock(flags);
    return b;
}

/**
 * Hold the cached block `blk` of `dev` for a get. While another process has
 * it, the caller waits, and after TURN_PASSES waits it has its turn
 * (`turn_ask`), so that it waits no longer than those who came before it hold
 * the block. The block is looked up again after each wait, which gives
 * `wb_lock` up. NULL for a block the cache lacks, with `cache_spin` held,
 * taken with `*flags`.
 */
static struct bbuf *get_cached(block_device_t *dev, uint64_t blk, uint32_t *flags)
{
    struct buffer_wait turn;
    struct bbuf *b;
    int passes = 0;

    turn.buf = 0;
    for (;;) {
        *flags = cache_lock();
        b = index_find(dev, blk);
        if (turn.buf && turn.buf != b) {
            cache_unlock(*flags);
            turn_end(&turn);
            continue;
        }
        if (!b) {
            return 0;
        }
        if (!barred(b)) {
            hold(b);
            stat_hits++;
            cache_unlock(*flags);
            turn_end(&turn);
            return b;
        }
        stat_waits++;
        if (passes++ < TURN_PASSES) {
            wait_unheld(b, *flags);
            continue;
        }
        if (!turn.buf) {
            turn_ask(&turn, b, 1);
        }
        cache_unlock(*flags);
        turn_wait(&turn);
    }
}

/**
 * The two gets: `bcache_get`, and with `blank` set `bcache_get_blank`.
 *
 * A cached block is returned as it is either way; a miss is filled from the
 * device, or, for the blank get, zeroed without a read. `*fresh`, when
 * asked for, says whether the buffer was keyed to the block by this call.
 *
 * A miss takes an empty buffer, or a new one while the cache is under its
 * limit, or else the least recently released unheld buffer this caller may
 * take, a dirty one written first. A dirty buffer whose last write failed,
 * whose write would take a block this caller may not take while it holds
 * what it holds, or an `after` whose device has a `first` that cannot be
 * written now, is not a candidate. The waits and the writes sleep; the
 * lookup starts over after each, since another caller may have filled the
 * block meanwhile. The buffer is keyed and held before the read sleeps, so
 * a second process asking for the block waits for it instead of filling a
 * second one. Every buffer changes hands here, so here a discard mark left
 * by a device that went while the buffer was held is cleared. A cache whose
 * buffers others hold or read gets one more, or is waited for
 * (`victim_retry`). NULL for a block past the device's end, a cache with no
 * buffer to give, or a failed read. On failure `*error` is -ENOMEM for a cache
 * with no buffer to give, whose journals keep them all or whose dirty ones a
 * failed write bars, or that a caller with interrupts off finds taken; or -EIO
 * for a failed or out-of-range read.
 *
 * A block another process holds is waited for, in turn when others take it
 * first again and again (`get_cached`).
 *
 * A hit and a miss that finds a clean victim near the head of the release order
 * (`victim_clean`) take `cache_spin` alone, so a caller reads a cached block,
 * and fills one that the cache can make room for with no write, with no other
 * lock (`device_read`), as Linux's `__getblk_slow` (fs/buffer.c:1117) needs no
 * global lock. A miss that finds no clean victim there takes `wb_lock` for the
 * search, whose writes of a dirty victim keep the order the dirty marks give,
 * and lets it go before the read. Each turn of the search ends by giving way,
 * which lets `wb_lock` go to a processor waiting for it (`search_pause`), as a
 * sleep does. A caller with interrupts off, which may not sleep for `wb_lock`,
 * searches for a clean buffer alone and fails when there is none, as Linux
 * reads nothing in a fault taken with page faults off (`faulthandler_disabled`,
 * arch/x86/mm/fault.c:1270-1273).
 */
static struct bbuf *get(block_device_t *dev, uint64_t blk, int blank, int *fresh, int *error)
{
    struct victim_search search = {0, 0, 0, 0, 0};
    struct bbuf *victim, *b;
    uint32_t flags;
    int wb = 0, filled = blank, more, grow;

    *error = -EIO;
    if (fresh) {
        *fresh = 0;
    }
    if (!dev || blk >= (dev->sector_count + (1u << block_places(dev)) - 1) >> block_places(dev)) {
        return 0;
    }
    check_hold_rules(dev, blk);
    search.clean = !kirq_enabled();

again:
    b = get_cached(dev, blk, &flags);
    if (b) {
        goto done;
    }
    if (!filled && dev == ahead_dev && blk == ahead_next) {
        cache_unlock(flags);
        filled = 1;
        if (wb) {
            wb_give();
            wb = 0;
        }
        if (fill_run_checked(dev, blk) < 0) {
            b = 0;
            goto done;
        }
        goto again;
    }
    if (!wb && !search.clean) {
        victim = victim_clean();
        if (!victim) {
            cache_unlock(flags);
            wb_take();
            wb = 1;
            goto again;
        }
    } else {
        victim = victim_any(dev, &search, &more);
        if (more) {
            search_pause(&search, flags);
            goto again;
        }
        if (!victim && victim_retry(dev, &search, &flags, &victim)) {
            goto again;
        }
        if (!victim) {
            cache_unlock(flags);
            *error = -ENOMEM;
            goto done;
        }
        if (victim->dirty) {
            cache_unlock(flags);
            if (victim->order != BCACHE_ORDER_AFTER || write_firsts(victim->dev) == 0) {
                (void)write_one(victim, reclaim_flags(victim));
            }
            search.passed = 0;
            search.idle = 0;
            goto again;
        }
    }
    key_held(victim, dev, blk);
    grow = index_due();
    cache_unlock(flags);
    if (wb) {
        wb_give();
        wb = 0;
    }
    if (grow) {
        index_fit();
    }
    if (fresh) {
        *fresh = 1;
    }
    b = fill_victim(dev, blk, victim, blank);
done:
    if (wb) {
        wb_give();
    }
    return b;
}

/**
 * Fill block `blk` of `dev` and the whole blocks after it that are not in
 * the cache, as many as one request moves up to 128 KiB, from one read into
 * the staging buffer: a file read in order then costs one request per run
 * and not one per page. The run is Linux's readahead window at its most,
 * which is also Linux's first window for a read of more than 32 KiB
 * (`get_init_ra_size`, mm/readahead.c:361-372); the cache does not see the
 * size of the read that missed, only its pages. A longer run reads what a
 * reader that wanders through a large file never asks for: a mebibyte for
 * each two blocks it happens to take in order. Returns 1 when `blk` is in
 * the cache afterwards, 0 when the run could not be read and the block is
 * to be filled on its own. Each block is taken with the blank get and
 * released at once, so the hold rules see one buffer at a time. The blank
 * get sleeps when it writes a dirty victim, and a block another process
 * filled meanwhile comes back from it keyed already, with bytes newer than
 * the staged ones: only a buffer the get keyed fresh takes the copy. A
 * write that reached any device since the staged read, a dirty buffer of
 * the run evicted by one of these gets included, may have made the staged
 * bytes of a block older than the disk's, and no block is filled from them
 * after one: the fill stops, and a buffer keyed fresh for it is emptied
 * again. A run is at most half the cache's limit, so that its last blocks
 * cannot evict its first, and the caller's block, the first, is no victim
 * until every block is in; it is not held, since the caller may hold three
 * buffers already and a fourth would leave none for the run's own keying.
 * The staging buffer and the count of writes are taken under `cache_spin`.
 */
static int fill_run(block_device_t *dev, uint64_t blk)
{
    uint32_t most = block_max_sectors(dev) >> block_places(dev);
    uint64_t whole = dev->sector_count >> block_places(dev);
    uint32_t n, i, gen, flags;
    struct bbuf *was, *kept;

    if (most > READ_RUN_BYTES / block_whole(dev)) {
        most = READ_RUN_BYTES / block_whole(dev);
    }
    if (most > bcache_limit() / 2u) {
        most = bcache_limit() / 2u;
    }
    if (most <= 1 || blk >= whole) {
        return 0;
    }
    n = whole - blk < most ? (uint32_t)(whole - blk) : most;
    if (n <= 1) {
        return 0;
    }
    flags = cache_lock();
    if (!run_stage && !run_stage_busy) {
        run_stage = kalloc_pages_try(RUN_BLOCKS * BCACHE_BLOCK_BYTES / PAGE_SIZE, 0);
    }
    if (run_stage_busy || !run_stage) {
        cache_unlock(flags);
        return 0;
    }
    run_stage_busy = 1;
    gen = write_gen;
    cache_unlock(flags);
    if (device_read(dev, block_lba(dev, blk), n << block_places(dev), run_stage) != 0) {
        stage_free();
        return 0;
    }
    for (i = 0; i < n; i++) {
        struct bbuf *b;
        int fresh;

        if (bcache_cached(dev, blk + i)) {
            continue;
        }
        b = get_legacy(dev, blk + i, 1, &fresh);
        if (!b) {
            break;
        }
        flags = cache_lock();
        if (fresh && write_gen != gen) {
            uint64_t cpus = 0;

            unhold_wake(b, &cpus);
            make_empty(b);
            cache_unlock(flags);
            sched_kick_cpus(cpus);
            break;
        }
        if (fresh) {
            stat_fills++;
        }
        if (i == 0) {
            fill_keep = b;
        }
        cache_unlock(flags);
        if (fresh) {
            k_memcpy(b->data, run_stage + i * block_whole(dev), block_whole(dev));
        }
        bcache_release(b);
    }
    flags = cache_lock();
    was = fill_keep;
    fill_keep = 0;
    kept = index_find(dev, blk);
    if (was && kept == was && kept->holder == -1 && !kept->dirty && !pinned(kept)) {
        fit_gos++;
    }
    run_stage_busy = 0;
    ahead_dev = dev;
    ahead_next = blk + n;
    cache_unlock(flags);
    return kept != 0;
}

/** `fill_run` once the read check (`bcache_set_read_check`) passes, and
 * -EIO when it fails the read, which fails the caller's get as a failed
 * read of its block does. */
static int fill_run_checked(block_device_t *dev, uint64_t blk)
{
    if (read_check && read_check() != 0) {
        return -EIO;
    }
    return fill_run(dev, blk);
}

/* A discarded buffer is emptied, which drops a dirty one's mark and so
 * takes `wb_lock` first; while the caller holds the buffer only its own mark
 * makes it dirty, so a look under `cache_spin` that finds it clean holds. One
 * that a journal has a record in waits for the release after the record's
 * end. */
void bcache_release(struct bbuf *b)
{
    uint64_t cpus = 0;
    uint32_t flags;
    int wb = 0;

    if (!b || b->holder != caller_pid()) {
        k_panic("bcache: hold rule: a release by a process that does not hold the buffer");
        return;
    }
again:
    flags = cache_lock();
    if (b->discard && b->dirty && !wb) {
        cache_unlock(flags);
        wb_take();
        wb = 1;
        goto again;
    }
    unhold_wake(b, &cpus);
    if (b->discard && !pinned(b)) {
        make_empty(b);
    } else if (b->dev) {
        lru_touch(b);
    }
    cache_unlock(flags);
    if (wb) {
        wb_give();
    }
    sched_kick_cpus(cpus);
}

/* A buffer marked for its last reader (READERS_TOLD) takes no more, and
 * neither does an unheld one whose turn is a caller's that stores in it, so
 * that whoever waits for its readers is not passed by new ones for ever. */
struct bbuf *bcache_share(block_device_t *dev, uint64_t blk)
{
    uint32_t flags = cache_lock();
    struct bbuf *b = index_find(dev, blk);
    const struct buffer_wait *first = b ? turn_first(b) : 0;
    uint32_t seen;

    if (!b || b->discard || (b->holder != -1 && !b->writing) || (b->readers & READERS_TOLD) ||
        (b->holder == -1 && first && first->stores)) {
        cache_unlock(flags);
        return 0;
    }
    do {
        seen = b->readers;
    } while (arch_atomic_cmpxchg(&b->readers, seen, seen + 1) != seen);
    stat_hits++;
    lru_touch(b);
    cache_unlock(flags);
    return b;
}

/* A share ends with one step on the count, and under `cache_spin` only when
 * the buffer is marked (`shared`): then the last reader counts the end of a
 * hold and empties a discarded buffer, as `bcache_release` does. A dirty one
 * keeps its discard mark for the next release, since the mark that makes it
 * dirty is `wb_lock`'s. */
void bcache_unshare(struct bbuf *b)
{
    uint64_t cpus = 0;
    uint32_t flags, seen = b->readers;

    while (!(seen & READERS_TOLD)) {
        uint32_t was;

        if (seen == 0) {
            k_panic("bcache: hold rule: the end of a share that nobody has");
            return;
        }
        was = arch_atomic_cmpxchg(&b->readers, seen, seen - 1);
        if (was == seen) {
            return;
        }
        seen = was;
    }
    flags = cache_lock();
    b->readers--;
    if (b->readers == READERS_TOLD) {
        b->readers = 0;
        b->releases++;
        stat_ready++;
        if (b->holder == -1) {
            fit_gos += !journal_bars(b);
            if (b->discard && !b->dirty && !pinned(b)) {
                make_empty(b);
            }
        }
        if (b->waiters > 0) {
            wq_wake_all_deferred(&b->wq, &cpus);
        }
    }
    cache_unlock(flags);
    sched_kick_cpus(cpus);
}

/** Wake the flusher after a mark: for the first dirty buffer of a clean cache
 * (`first`), so that its readings of the marks start then, and past the
 * background threshold, as Linux's `balance_dirty_pages` starts background
 * writeback. `wb_lock` is held. */
static void mark_kick(int first)
{
    if (flusher_kick && (first || bcache_dirty_level() > 0)) {
        flusher_kick();
    }
}

/**
 * Mark `sectors` of the held buffer `b` dirty, and with `tag` set give it
 * `owner` and `level` (`bcache_dirty_owned`, `bcache_dirty_pointer`), in one
 * step under `cache_spin` with `wb_lock` taken, which the caller then holds and
 * gives back. A part marked beside another owner's makes the buffer several
 * files' (`bcache_dirty_part`). Data of them that the disk refused goes again
 * (`files_renew`). The flusher is woken as `mark_kick` says.
 * Returns 1, or 0 without the lock for a buffer that a journal keeps from any
 * write, which has no place on the dirty lists; panics when the caller does not
 * hold `b`.
 */
static int mark(struct bbuf *b, uint32_t sectors, int tag, uint64_t owner, int level)
{
    uint32_t flags;
    int first, was;

    if (!b || b->holder != caller_pid()) {
        k_panic("bcache: hold rule: a dirty mark by a process that does not hold the buffer");
        return 0;
    }
    wb_take();
    flags = cache_lock();
    first = ndirty == 0;
    was = b->dirty;
    files_renew(b, sectors, tag && owner != 0 && level == 0);
    sectors_dirty(b, sectors);
    if (!b->dirty) {
        cache_unlock(flags);
        wb_give();
        return 0;
    }
    first = first && ndirty > 0;
    if (tag) {
        b->mixed = sectors != WHOLE_BUFFER && was && (b->mixed || b->owner != owner) &&
                   (valid_sectors(b) & ~sectors) != 0;
        b->owner = b->mixed ? 0 : owner;
        b->level = level;
        b->entry = 0;
        b->only = 0;
        kin_update(b);
    }
    cache_unlock(flags);
    mark_kick(first);
    return 1;
}

void bcache_dirty(struct bbuf *b)
{
    if (mark(b, WHOLE_BUFFER, 0, 0, 0)) {
        wb_give();
    }
}

/* The lists and the places are `wb_lock`'s, and nothing a holder of
 * `cache_spin` alone reads changes with the class, so a move to the other
 * list, whose walk may be long, needs no `cache_spin`. */
void bcache_dirty_ordered(struct bbuf *b, int order)
{
    if (!mark(b, WHOLE_BUFFER, 0, 0, 0)) {
        return;
    }
    if (b->dev->journal_wrote) {
        wb_give();
        return;
    }
    if ((b->order == BCACHE_ORDER_FIRST) == (order == BCACHE_ORDER_FIRST)) {
        b->order = order;
        kin_update(b);
    } else {
        dirty_unlink(b);
        b->order = order;
        dirty_link(b);
    }
    wb_give();
}

void bcache_dirty_owned(struct bbuf *b, uint64_t owner)
{
    if (mark(b, WHOLE_BUFFER, 1, owner, 0)) {
        wb_give();
    }
}

/** The sectors in the bytes [`at`, `at` + `len`) of `b`, a bit each. Panics
 * when the caller does not hold `b`, or the range is not one of whole sectors
 * of its block. */
static uint32_t sector_range(const struct bbuf *b, uint32_t at, uint32_t len)
{
    if (!b || b->holder != caller_pid()) {
        k_panic("bcache: hold rule: a range named by a process that does not hold the buffer");
        return 0;
    }
    if (len == 0 || (at | len) % BLOCK_SECTOR_SIZE != 0 || at > b->bytes || len > b->bytes - at) {
        k_panic("bcache: journal: a range that is not whole sectors of the block");
        return 0;
    }
    return ((1u << (len / BLOCK_SECTOR_SIZE)) - 1u) << (at / BLOCK_SECTOR_SIZE);
}

void bcache_dirty_part(struct bbuf *b, uint32_t at, uint32_t len, uint64_t owner)
{
    uint32_t sectors = sector_range(b, at, len);

    b->checked &= ~sectors;
    if (mark(b, sectors, 1, owner, 0)) {
        wb_give();
    }
}

/* A held buffer that is no write's own changes nothing of this but here and at
 * a mark, so a buffer the disk refused nothing of needs `cache_spin` alone. */
void bcache_data(struct bbuf *b, uint32_t at, uint32_t len, uint32_t file, int fresh)
{
    uint32_t sectors = sector_range(b, at, len), other, flags;
    int wb = (b->refused | b->missing) != 0;

    if (wb) {
        wb_take();
    }
    flags = cache_lock();
    other = file ? sectors & ~sectors_of(b, sectors, file) : sectors;
    if (other) {
        files_forget(b, other);
    }
    if (file) {
        uint32_t i;

        for (i = at; i < at + len; i += BLOCK_SECTOR_SIZE) {
            b->file[i / (BCACHE_FILE_SECTORS * BLOCK_SECTOR_SIZE)] = file;
        }
        b->unhad |= fresh ? sectors : 0;
    }
    cache_unlock(flags);
    if (wb) {
        wb_give();
    }
}

void bcache_dirty_pointer(struct bbuf *b, uint64_t owner, int level)
{
    if (mark(b, WHOLE_BUFFER, 1, owner, level)) {
        wb_give();
    }
}

/* The mark is `wb_lock`'s, which `mark` takes, and a holder of
 * `cache_spin` alone does not read it. */
void bcache_dirty_entry(struct bbuf *b)
{
    if (!mark(b, WHOLE_BUFFER, 0, 0, 0)) {
        return;
    }
    b->entry = 1;
    kin_update(b);
    wb_give();
}

/* A release reads the mark under `cache_spin` alone (`write_barred`), so it is
 * set under both locks, as `set_clean` clears it. */
void bcache_after_names(struct bbuf *b)
{
    uint32_t flags;

    if (!b || b->holder != caller_pid()) {
        k_panic("bcache: hold rule: an order of a buffer by a process that does not hold it");
        return;
    }
    wb_take();
    flags = cache_lock();
    b->after_names = b->dirty;
    cache_unlock(flags);
    wb_give();
}

/* The mark is `wb_lock`'s, and the dirty bit both locks', as in `mark`.
 * Nothing waits for an `after` by the classes, and a block that orders
 * name, or that keeps an image, is left, so no wait is cut short. */
int bcache_settle(struct bbuf *b, uint64_t dirtied)
{
    uint32_t flags;
    int settled;

    if (!b || b->holder != caller_pid()) {
        k_panic("bcache: hold rule: a settle by a process that does not hold the buffer");
        return 0;
    }
    wb_take();
    flags = cache_lock();
    settled = b->dirty && !b->write_failed && !b->discard && b->dirtied == dirtied &&
              b->order == BCACHE_ORDER_AFTER && !b->version && !ordered(b) && b->need == 0;
    if (settled) {
        set_clean(b);
        b->order = 0;
    }
    cache_unlock(flags);
    wb_give();
    return settled;
}

/**
 * Whether the wait on `t`, keyed to block `blk` of `dev`, as it stood at
 * the mark `k`, or on `owner`'s part of it, is not met (`wait_way`).
 * `wb_lock` is held.
 */
static int order_open(struct bbuf *t, block_device_t *dev, uint64_t blk, uint64_t owner, uint64_t k)
{
    struct bcache_wait w;

    w.t = t;
    w.dev = dev;
    w.blk = blk;
    w.owner = owner;
    w.k = k;
    return wait_way(&w) != 0;
}

/**
 * Keep the caller's order on block `blk` of `dev` as it stands now, or on
 * `owner`'s part of it when `owner` is not 0 (`bcache_order_after`,
 * `bcache_order_slot`). An order on a part needs a block whose owners have
 * parts (`bcache_sync_slots`), and a second order of the operation on the
 * block for another owner orders the whole block. 0, or -ENOSPC.
 *
 * The order is kept by the caller's process, with a count in the waiters of
 * the block's buffer, so that a shrink does not give it back to the heap
 * while the order names it; a buffer keyed to another block meanwhile was
 * written, which the waits tell by its key (`wait_way`). A second order on
 * one block takes the later mark, on the device or not, since a change
 * after it flushes only for a write of the block that went dirty by its
 * mark (`needs_unflushed`).
 *
 * An order on a block already on the device, clean or gone from the cache,
 * is kept too, with no buffer: the changes after it still wait for it, met,
 * so that `bcache_sync_waiting` finds them, as an fsync of a new file whose
 * inode another file's fsync wrote must still write its name.
 *
 * A device with a journal keeps no order, since a commit is whole or absent,
 * and an image, which goes to its place alone, would pass by the journal.
 */
static int order_take(block_device_t *dev, uint64_t blk, uint64_t owner)
{
    struct process *p = current_proc;
    struct bcache_token *tk = 0;
    struct bbuf *t;
    uint32_t flags, i;
    int rc = 0;

    if (dev->journal_wrote) {
        return 0;
    }
    if (!p) {
        return -ENOSPC;
    }
    if (!dev->sync_slot) {
        owner = 0;
    }
    wb_take();
    flags = cache_lock();
    for (i = 0; i < p->bcache_ntokens; i++) {
        tk = &p->bcache_tokens[i];
        if (tk->dev == dev && tk->blk == blk) {
            break;
        }
    }
    if (i < p->bcache_ntokens && tk->owner != owner) {
        owner = 0;
    }
    t = index_find(dev, blk);
    if (t && !order_open(t, dev, blk, owner, marks)) {
        t = 0;
    }
    if (i < p->bcache_ntokens) {
        if (t && tk->t != t) {
            if (tk->t) {
                tk->t->waiters--;
            }
            t->waiters++;
            tk->t = t;
        }
        tk->owner = owner;
        tk->k = marks;
    } else if (p->bcache_ntokens == BCACHE_TOKENS) {
        rc = -ENOSPC;
    } else {
        tk = &p->bcache_tokens[p->bcache_ntokens++];
        tk->t = t;
        tk->dev = dev;
        tk->blk = blk;
        tk->owner = owner;
        tk->k = marks;
        if (t) {
            t->waiters++;
        }
    }
    cache_unlock(flags);
    wb_give();
    return rc;
}

int bcache_order_after(block_device_t *dev, uint64_t blk)
{
    return order_take(dev, blk, 0);
}

int bcache_order_slot(block_device_t *dev, uint64_t blk, uint64_t owner)
{
    return order_take(dev, blk, owner);
}

void bcache_order_end(void)
{
    struct process *p = current_proc;
    uint32_t flags, i;

    if (!p || p->bcache_ntokens == 0) {
        return;
    }
    flags = cache_lock();
    for (i = 0; i < p->bcache_ntokens; i++) {
        if (p->bcache_tokens[i].t) {
            p->bcache_tokens[i].t->waiters--;
        }
    }
    p->bcache_ntokens = 0;
    cache_unlock(flags);
}

/* The orders are the caller's alone, so none comes or goes while it sleeps
 * in the writes. */
int bcache_order_meet(block_device_t *dev)
{
    struct process *p = current_proc;
    uint32_t flags, i, kept = 0;
    int rc = 0;

    for (i = 0; p && rc == 0 && i < p->bcache_ntokens; i++) {
        if (p->bcache_tokens[i].dev == dev) {
            rc = bcache_sync_block_ordered(dev, p->bcache_tokens[i].blk);
        }
    }
    rc = rc == 0 ? bcache_flush(dev) : rc;
    if (rc != 0 || !p) {
        return rc;
    }
    flags = cache_lock();
    for (i = 0; i < p->bcache_ntokens; i++) {
        if (p->bcache_tokens[i].dev != dev) {
            p->bcache_tokens[kept++] = p->bcache_tokens[i];
        } else if (p->bcache_tokens[i].t) {
            p->bcache_tokens[i].t->waiters--;
        }
    }
    p->bcache_ntokens = kept;
    cache_unlock(flags);
    return 0;
}

/**
 * Keep the bytes of the held, dirty `b` in an image (`version`), before a
 * change, into `v`, a buffer from the heap with its page: the image takes
 * `b`'s marks, class, owner, level and waits, and goes between `b` and its
 * older images; `b` keeps its bytes and goes dirty again at a new mark,
 * with no waits and nothing needed of it. `cache_spin` and `wb_lock` are
 * held.
 */
static void version_keep(struct bbuf *b, struct bbuf *v)
{
    k_memcpy(v->data, b->data, b->bytes);
    v->dev = b->dev;
    v->blk = b->blk;
    v->bytes = b->bytes;
    v->holder = -1;
    v->version = 1;
    v->dirty = 1;
    v->order = b->order;
    v->owner = b->owner;
    v->level = b->level;
    v->entry = b->entry;
    v->only = b->only;
    v->after_names = b->after_names;
    v->dirtied = b->dirtied;
    v->touched = b->touched;
    v->waits = b->waits;
    v->older = b->older;
    if (v->older) {
        v->older->newer = v;
    }
    v->newer = b;
    b->older = v;
    b->waits = 0;
    b->need = 0;
    if (b->touched > b->nameless) {
        b->nameless = 0; /* the image may hold a name */
    }
    ndirty++;
    b->dev->dirties++;
    dirty_link(v);
    dev_dirty_beside(v, b);
    dirty_unlink(b);
    dev_dirty_unlink(b);
    b->dirtied = b->touched = ++marks;
    dirty_link(b);
    dev_dirty_link(b);
}

/** Room in `b`'s waits for `more` more, from `spare`, an array of `cap`
 * entries the caller took from the heap, or NULL: the waits move into it
 * when it is needed. Returns whether `spare` was taken. `cache_spin` and
 * `wb_lock` are held. */
static int waits_room(struct bbuf *b, uint32_t more, struct bcache_waits *spare, uint32_t cap)
{
    uint32_t n = b->waits ? b->waits->n : 0;

    if (b->waits && n + more <= b->waits->cap) {
        return 0;
    }
    spare->cap = cap;
    spare->n = n;
    if (n) {
        k_memcpy(spare->w, b->waits->w, n * sizeof(spare->w[0]));
    }
    b->waits = spare;
    return 1;
}

/** Add the wait on `t`, keyed to block `blk` of `dev`, as it stood at mark
 * `k`, or on `owner`'s part of it, to `b`, which has room, or take the
 * later mark for one it has, and mark in `t` the bytes it needs when they are
 * the newest, `t`'s own and no image's. One wait on another owner's part
 * becomes a wait on the whole block, unless it is met, when the new owner's
 * takes its place: so a block keeps one wait on each block, as many names of
 * a directory's block whose inodes share a table block keep one. A `t`
 * of NULL is an order met already: `b` keeps a wait on the block with no
 * buffer, for `bcache_sync_waiting`, or, when it waits on the block already,
 * that wait as it is with the mark in its `met`. The later mark in `k` would
 * have it wait for bytes whose block keeps no image for it and may wait for
 * `b` itself. A wait on a buffer keyed to the block since replaces one on the
 * buffer it had before, which was written. `cache_spin` and `wb_lock` are
 * held. */
static void wait_add(struct bbuf *b, struct bbuf *t, block_device_t *dev, uint64_t blk,
                     uint64_t owner, uint64_t k)
{
    struct bcache_wait *w;
    uint32_t i;

    for (i = 0; i < b->waits->n; i++) {
        w = &b->waits->w[i];
        if (w->dev != dev || w->blk != blk) {
            continue;
        }
        if (!t) {
            w->met = w->met < k ? k : w->met;
            return;
        }
        if (w->owner != owner) {
            w->owner = w->owner != 0 && !wait_way(w) ? owner : 0;
        }
        if (w->t != t) {
            if (w->t) {
                w->t->waiters--;
            }
            w->t = t;
            w->k = k;
            t->waiters++;
        } else if (w->k < k) {
            w->k = k;
        }
        break;
    }
    if (i == b->waits->n) {
        w = &b->waits->w[b->waits->n++];
        w->t = t;
        w->dev = dev;
        w->blk = blk;
        w->owner = owner;
        w->k = k;
        w->met = 0;
        if (t) {
            t->waiters++;
        }
    }
    if (t && t->dirty && t->dirtied <= k && t->need < k) {
        t->need = k;
    }
}

/** Whether the order `tk` on a block of `dev` is not met: its block as it
 * stood at its mark is not on the device. `wb_lock` is held. */
static int token_open(const struct bcache_token *tk, block_device_t *dev)
{
    return tk->t && order_open(tk->t, dev, tk->blk, tk->owner, tk->k);
}

/** Read the caller's orders `p` for a change of `b`: whether one on `b`'s
 * device is not met, in `*self` the latest mark of those not met on `b`'s
 * own block and in `*more` the count of those on others, met or not, each
 * of which becomes a wait. `wb_lock` is held. */
static int change_scan(const struct process *p, const struct bbuf *b, uint64_t *self,
                       uint32_t *more)
{
    uint32_t i;
    int open = 0;

    *self = 0;
    *more = 0;
    for (i = 0; i < p->bcache_ntokens; i++) {
        const struct bcache_token *tk = &p->bcache_tokens[i];

        if (tk->dev != b->dev) {
            continue;
        }
        if (tk->blk != b->blk) {
            (*more)++;
        }
        if (!token_open(tk, b->dev)) {
            continue;
        }
        open = 1;
        if (tk->blk == b->blk) {
            *self = tk->k > *self ? tk->k : *self;
        }
    }
    return open;
}

/** Take from the heap what a change of `b` needs: with `keep`, an image's
 * buffer and page in `*v`, and when `b`'s waits have no room for `more`
 * after it, a larger array in `*spare`, of `*cap` entries. 0, or -ENOMEM
 * with nothing taken. `wb_lock` is held, and nothing else of the cache. */
static int change_alloc(const struct bbuf *b, int keep, uint32_t more, struct bbuf **v,
                        struct bcache_waits **spare, uint32_t *cap)
{
    *v = 0;
    *spare = 0;
    *cap = 0;
    if (keep) {
        *v = kzalloc(sizeof(**v));
        if (*v) {
            (*v)->data = kalloc_pages_try(1, 0);
        }
        if (!*v || !(*v)->data) {
            kfree(*v);
            *v = 0;
            return -ENOMEM;
        }
        wait_queue_init(&(*v)->wq);
    }
    if (more && (keep || !b->waits || b->waits->n + more > b->waits->cap)) {
        *cap = (keep || !b->waits ? 0 : b->waits->n) + more;
        *cap = *cap < 4 ? 4 : *cap * 2;
        *spare = kmalloc(sizeof(**spare) + (*cap - 1) * sizeof((*spare)->w[0]));
        if (!*spare) {
            if (*v) {
                kfree_pages((*v)->data, 1);
                kfree(*v);
                *v = 0;
            }
            return -ENOMEM;
        }
    }
    return 0;
}

/** Make the change of `b` that `change_scan` and `change_alloc` prepared:
 * the image `v`, when not NULL, kept (`version_keep`), and the caller's
 * orders `p` on other blocks added to `b`'s waits, met or not, in `spare`
 * when they need it. Returns the array the heap takes back: `b`'s old one
 * when `spare` replaced it, else `spare`, or NULL. `cache_spin` and
 * `wb_lock` are held. */
static struct bcache_waits *change_apply(const struct process *p, struct bbuf *b, struct bbuf *v,
                                         struct bcache_waits *spare, uint32_t cap, uint32_t more)
{
    struct bcache_waits *old;
    uint32_t i;

    if (v) {
        version_keep(b, v);
    }
    if (!more) {
        return spare;
    }
    old = b->waits;
    if (spare && waits_room(b, more, spare, cap)) {
        spare = old;
    }
    for (i = 0; i < p->bcache_ntokens; i++) {
        const struct bcache_token *tk = &p->bcache_tokens[i];

        if (tk->dev == b->dev && tk->blk != b->blk) {
            wait_add(b, token_open(tk, b->dev) ? tk->t : 0, b->dev, tk->blk, tk->owner, tk->k);
        }
    }
    return spare;
}

/*
 * The orders the caller keeps on other blocks become waits of `b`, and one
 * met already a wait with no buffer, which orders nothing but tells
 * `bcache_sync_waiting` that `b` follows the block; one on `b`'s own block
 * is met by the order of its images. The image is taken when an order
 * waits for the bytes `b` has now, another's (`need`) or the caller's own,
 * and the change carries an order not met, so that
 * the waits the change makes are the newest bytes' alone. What it needs
 * from the heap is taken first, under `wb_lock` alone, which nothing in
 * the decision changes without. A buffer marked to be dropped at its
 * release takes neither: its device is gone or given up, and its images
 * were dropped with its mark (`versions_drop`).
 */
int bcache_change(struct bbuf *b)
{
    struct process *p = current_proc;
    struct bcache_waits *spare;
    struct bbuf *v;
    uint64_t self;
    uint32_t flags, more, cap;
    int keep, open, rc;

    if (!b || b->holder != caller_pid()) {
        k_panic("bcache: hold rule: a change by a process that does not hold the buffer");
        return -EIO;
    }
    if (!p || p->bcache_ntokens == 0) {
        return 0;
    }
    wb_take();
    open = change_scan(p, b, &self, &more);
    if (b->discard || (!open && !more)) {
        wb_give();
        return 0;
    }
    keep = open && b->dirty && (b->need > self ? b->need : self) >= b->dirtied;
    rc = change_alloc(b, keep, more, &v, &spare, &cap);
    if (rc != 0) {
        wb_give();
        return rc;
    }
    flags = cache_lock();
    spare = change_apply(p, b, v, spare, cap, more);
    cache_unlock(flags);
    wb_give();
    kfree(spare);
    return 0;
}

/** The two writes through, `bcache_write` and `bcache_write_unflushed`: a
 * held buffer, with the request `flags`, under `wb_lock`, which the request
 * gives up. On a device with a journal only what is marked goes, since a
 * neighbour of it may be a block of the log, which is written past the cache:
 * the buffer has its old bytes. -EBUSY for one of which a journal keeps all
 * that has changed, and with `whole` -EIO for one with data the disk
 * refused. */
static int write_held(struct bbuf *b, uint32_t flags, int whole)
{
    uint32_t spin;
    int rc;

    if (!b || b->holder != caller_pid()) {
        k_panic("bcache: hold rule: a write by a process that does not hold the buffer");
        return -EIO;
    }
    wb_take();
    if (b->dev->flags & BLOCK_WRITE_FAILED) {
        wb_give();
        return -EROFS;
    }
    if (!b->dev->journal_wrote) {
        spin = cache_lock();
        sectors_dirty(b, WHOLE_BUFFER);
        cache_unlock(spin);
    }
    rc = b->dirty ? write_buffer_flags(b, flags) : b->kept ? -EBUSY : 0;
    rc = rc == 0 && whole && b->refused ? -EIO : rc;
    wb_give();
    return rc;
}

/* The -EROFS after a failed write keeps an operation in progress from
 * writing across the mount's change to read-only. */
int bcache_write(struct bbuf *b)
{
    return write_held(b, 0, 1);
}

int bcache_write_beside(struct bbuf *b)
{
    return write_held(b, 0, 0);
}

int bcache_write_unflushed(struct bbuf *b)
{
    return write_held(b, BLOCK_REQ_NOFLUSH, 1);
}

/** How many of the `n` numbers at `blk`, in rising order, follow the first
 * without a gap, itself counted. */
static uint32_t list_run(const uint64_t *blk, uint32_t n)
{
    uint32_t run = 1;

    while (run < n && blk[run] == blk[0] + run) {
        run++;
    }
    return run;
}

/** Write the dirty buffer `b` for `bcache_write_blocks`, which has no write out
 * and waits for whoever holds it: 0 with it written, 1 to look for its block
 * again, or -errno. `wb_lock` is held. */
static int list_alone(struct bbuf *b, uint32_t flags, struct sync_turns *turns)
{
    uint64_t blk = b->blk;
    uint32_t lf = cache_lock();
    int rc = b->holder != -1 && b->holder != caller_pid();

    turns->met.buf = 0;
    if (rc) {
        met_note(b, &turns->met);
    }
    cache_unlock(lf);
    if (!rc) {
        check_sync_holds(b, b->dev);
        rc = write_one_met(b, flags, &turns->met, turns);
    }
    if (rc == 1) {
        turns_wait(turns, blk, 0);
    }
    return rc;
}

/* A run takes no block that the list lacks: a neighbour may be a file's, which
 * its writer changes again. */
int bcache_write_blocks(block_device_t *dev, const uint64_t *blk, uint32_t n)
{
    struct sync_several out;
    struct sync_turns turns;
    struct sync_scope scope;
    uint32_t i = 0;
    int rc = 0, drained;

    if (dev->flags & (BLOCK_WRITE_FAILED | BLOCK_WRITES_HALTED)) {
        return -EROFS;
    }
    k_memset(&scope, 0, sizeof(scope));
    wb_take();
    scope.flags = unflushed_flags(dev);
    several_open(&out, dev, &scope);
    turns_init(&turns);
    while (i < n && rc >= 0) {
        uint64_t last = blk[i];
        uint32_t lf = cache_lock();
        struct bbuf *b = index_find(dev, blk[i]);
        int dirty = b && b->dirty;

        cache_unlock(lf);
        rc = 0;
        if (dirty) {
            rc = several_next(&out, b, list_run(blk + i, n - i), &scope, &last);
            rc = rc == SEVERAL_ALONE ? list_alone(b, scope.flags, &turns) : rc;
        }
        if (rc != 1) {
            turns_end(&turns);
        }
        while (rc == 0 && i < n && blk[i] <= last) {
            i++;
        }
    }
    drained = several_drain(&out);
    wb_give();
    return rc < 0 ? rc : drained;
}

/** A dirty `first` buffer of `dev`, or NULL when it has none. */
static struct bbuf *first_dirty(const block_device_t *dev)
{
    struct bbuf *b;

    for (b = firsts.head; b; b = b->dirty_next) {
        stat_visits++;
        if (b->dev == dev) {
            return b;
        }
    }
    return 0;
}

/* The dirty blocks one walk of the dirty buffers gathers for a sync when
 * the heap has no room for a batch of all of them: a walk per run written
 * would read every dirty buffer for every run. This batch is on the stack
 * and small, and a larger one is the sync's own, from the heap, since a
 * write through a loop device syncs the device under it from inside the
 * sync, on the same stack. */
#define SYNC_BATCH       16
/* The most pages a sync asks of the heap for its batch: a reserve run of
 * the heap, which holds 131072 blocks. */
#define SYNC_BATCH_PAGES 256u
/* The blocks of a large batch sorted between service points; a power of 2. */
#define SYNC_SORT_STEP   4096

/**
 * Move the entry at `at` of the max-heap `heap` of `n` blocks down to its
 * place. Each level is a step of a sync's bookkeeping, counted as a visit.
 */
static void batch_sift_down(uint64_t *heap, int n, int at)
{
    for (;;) {
        int child = 2 * at + 1;
        uint64_t moved;

        stat_visits++;
        if (child >= n) {
            return;
        }
        if (child + 1 < n && heap[child + 1] > heap[child]) {
            child++;
        }
        if (heap[at] >= heap[child]) {
            return;
        }
        moved = heap[at];
        heap[at] = heap[child];
        heap[child] = moved;
        at = child;
    }
}

/** Move the entry at `at` of the max-heap `heap` up to its place. */
static void batch_sift_up(uint64_t *heap, int at)
{
    while (at > 0) {
        int parent = (at - 1) / 2;
        uint64_t moved;

        stat_visits++;
        if (heap[parent] >= heap[at]) {
            return;
        }
        moved = heap[at];
        heap[at] = heap[parent];
        heap[parent] = moved;
        at = parent;
    }
}

/** Whether pass `pass` of a sync of `scope` writes `b`: dirty since before
 * the sync began, of its owner, and not left for a later sync. */
static int sync_wants(const struct bbuf *b, int pass, const struct sync_scope *scope)
{
    return b->dirty && (pass != 0 || b->order == BCACHE_ORDER_FIRST) &&
           (pass != 1 || !follows(b)) && (!scope->since || b->dirtied <= scope->since) &&
           (!scope->owner || owned_by(b, scope->owner)) &&
           (!scope->only || (b->only && b->blk != scope->but)) && !sync_leaves(b, scope);
}

/**
 * Gather the lowest `cap` dirty blocks of `dev` from block `from` on that
 * the pass writes (`sync_wants`), in ascending order in `out`. Returns how
 * many. Block numbers and not buffers: a write
 * of the batch sleeps, and a buffer let go of meanwhile can be given to
 * another block or to the heap.
 *
 * The walk is that of the firsts for the pass that writes them alone, and
 * otherwise of the device's own dirty buffers, from the earliest to the last
 * one dirty since before the sync began: other devices' and later ones cost it
 * nothing, so a write-back of the oldest reads what it writes, however many
 * more the cache holds.
 *
 * The batch is gathered in a max-heap, its highest block at `out[0]`, so a
 * block below that one takes its place in at most log2(cap) steps and a
 * block above it costs one comparison, and then sorted in place. The blocks
 * come in any order, and each would shift a sorted batch.
 *
 * Sorting a batch of 100,000 blocks is tens of milliseconds, so it passes
 * service points, with `wb_lock` given up at each: the numbers in `out` are
 * the caller's alone, and the writes that follow them sleep in any case.
 * The walk of the dirty lists has none, since a list may change under a
 * saved link. `wb_lock` is held.
 */
static int gather_dirty(block_device_t *dev, int pass, const struct sync_scope *scope,
                        uint64_t from, uint64_t *out, int cap)
{
    const struct bbuf *b = pass == 0 ? firsts.tail : dev->dirty_earliest;
    int n = 0, i;

    while (b && (!scope->since || b->dirtied <= scope->since)) {
        stat_visits++;
        if (b->dev == dev && sync_wants(b, pass, scope) && b->blk >= from) {
            if (n < cap) {
                out[n] = b->blk;
                batch_sift_up(out, n);
                n++;
            } else if (b->blk < out[0]) {
                out[0] = b->blk;
                batch_sift_down(out, n, 0);
            }
        }
        b = pass == 0 ? b->dirty_prev : b->dev_dirty_prev;
    }
    for (i = n - 1; i > 0; i--) {
        uint64_t highest = out[0];

        out[0] = out[i];
        out[i] = highest;
        batch_sift_down(out, i, 0);
        if ((i & (SYNC_SORT_STEP - 1)) == 0) {
            int held = wb_out();

            sched_service_point();
            wb_back(held);
        }
    }
    return n;
}

/**
 * Panic when the caller could not write `b` of `dev` for a sync: it holds
 * the buffer, or holds another device's that forbids the write.
 */
static void check_sync_holds(const struct bbuf *b, block_device_t *dev)
{
    if (b->holder == caller_pid()) {
        k_panic("bcache: hold rule: a sync while holding a block of the device");
    }
    if (!victim_may_be_written(b->dev, dev)) {
        k_panic("bcache: hold rule: a sync while holding a block of another device");
    }
}

/** Whether `b`, which was the dirty buffer of block `blk` of `dev` or a dirty
 * image of it before a sleep, still is. The device may have gone meanwhile,
 * or an allocation settled a bitmap (`bcache_settle`), and a shrink may then
 * have given `b` back to the heap, so `b` is read only once it is found among
 * the block's buffers. `wb_lock` is held. */
static int still_dirty(block_device_t *dev, uint64_t blk, const struct bbuf *b)
{
    uint32_t flags = cache_lock();
    const struct bbuf *v = index_find(dev, blk);
    int dirty;

    while (v && v != b) {
        v = v->older;
    }
    dirty = v && v->dirty;
    cache_unlock(flags);
    return dirty;
}

/* `write_ready`'s answer for a block left for the next scan of its pass. */
#define WRITE_LATER  2
/* `batch_write`'s for one passed over since another process holds it, or a
 * block on its way (`sync_scope.passes`). */
#define WRITE_PASSED 3

/**
 * Write the dirty buffer `b`, which a pass of a sync wants, with the request
 * `flags`, as far as the writes need no flush of the disk before them: the
 * blocks on its way (`way_to`) one at a time, each in a run of its
 * neighbours and without the disk's flush, and then `b` in a run of its own
 * (`write_run`). A block of them that needs a flush first (`flush_due`)
 * leaves `b` dirty for the pass's next scan, which comes after
 * one flush for every block so left (`sync_batches`); one another process
 * holds is given in `turns->met` for the pass to wait for. `*last`
 * receives the last block of `b`'s run, and `*wrote` is raised for each
 * request. `wb_lock` is held, and `b` is not, so each write on the way is
 * followed by a look for it (`still_dirty`). Others may change `b` while its
 * way is written; once WAY_TRIES blocks dirtied since the pass began were on
 * it, the pass has its turn at `b`, and at those on the way that wait for
 * others, before it writes another such (`*turns`, `way_turns`).
 *
 * @return 0 with `b` written; WRITE_LATER with `b` dirty; 1 with a buffer to
 *         wait for, with the turn at `b` due (`turns_due`), or with `b` clean
 *         or gone after a write on the way; or the -errno of a failed write,
 *         or -EIO for a block on the way that the caller holds itself.
 */
static int write_ready(struct bbuf *b, uint64_t *last, uint32_t flags,
                       const struct sync_scope *scope, uint32_t *wrote, struct sync_turns *turns)
{
    block_device_t *dev = b->dev;
    uint64_t blk = b->blk;
    struct sync_scope any;
    uint32_t way = unflushed_flags(dev);

    k_memset(&any, 0, sizeof(any));
    for (;;) {
        struct bbuf *d = follows(b) ? way_to(b) : 0;
        struct bbuf *t = d ? d : b;
        uint32_t lf = cache_lock();
        uint64_t end;
        int rc;

        if (d && d->holder != -1) {
            if (d->holder == caller_pid()) {
                cache_unlock(lf);
                return -EIO;
            }
            cache_unlock(lf);
            return held_met(d, &turns->met);
        }
        cache_unlock(lf);
        if (follows(t) && flush_due(t->dev, &t, 1)) {
            return WRITE_LATER;
        }
        if (d && d->dirtied > turns->since && turns_due(turns, b)) {
            lf = cache_lock();
            met_note(b, &turns->met);
            cache_unlock(lf);
            return 1;
        }
        if (d && way_grown(turns, d)) {
            way_turns(turns, first_before(b), d);
        }
        rc = d ? write_run_met(d, &end, way, &any, &turns->met, 0)
               : write_run_met(b, last, flags, scope, &turns->met, 0);
        if (rc != 0 || !d) {
            *wrote += rc == 0;
            return rc;
        }
        (*wrote)++;
        if (!still_dirty(dev, blk, b)) {
            return 1;
        }
    }
}

/**
 * Flush `dev`, a disk that keeps a cache, at the end of a scan of a sync's
 * pass that left blocks for the next (`write_ready`), when the disk answered
 * a write without its flush that no flush begun since covers. `*flushed`
 * says whether it flushed. 0, or the -errno of a failed flush, recorded as
 * a failed write's.
 */
static int level_flush(block_device_t *dev, int *flushed)
{
    uint32_t lf;
    int owed;

    *flushed = 0;
    if (!keeps_cache(dev)) {
        return 0;
    }
    lf = cache_lock();
    owed = dev->writes_unflushed > dev->writes_flushed || dev->writes_lost > dev->writes_flushed;
    cache_unlock(lf);
    if (!owed) {
        return 0;
    }
    *flushed = 1;
    return cache_flush(dev);
}

/* The scans of a pass of a sync (`sync_batches`): the requests the present
 * scan made and the blocks it left for the next (`write_ready`), whether the
 * pass still goes a level a scan, and the scans in a row that wrote
 * nothing. */
struct sync_levels {
    uint32_t wrote;
    uint32_t later;
    int on;
    int idle;
};

/* Four rounds cover the common allocation, data, inode and name order
 * without repeating whole scans beside a steady writer. */
#define SYNC_LEVELS 4

/** End a scan of a pass: flush the disk once when the scan left blocks for
 * the next (`level_flush`), and end the levels after a scan that wrote
 * nothing and needed no flush, after two scans that wrote nothing in a
 * row, or when the sync has spent its level budget. The ordinary writer
 * still checks the order of each run. 0, or a failed flush's -errno. */
static int scan_end(block_device_t *dev, struct sync_levels *lv, struct sync_scope *scope)
{
    int flushed, rc = 0;

    if (lv->later != 0 && scope->levels != 0) {
        scope->levels--;
        rc = level_flush(dev, &flushed);
        lv->idle = lv->wrote != 0 ? 0 : lv->idle + 1;
        lv->on = lv->wrote != 0 || (flushed && lv->idle < 2);
    } else if (lv->later != 0) {
        lv->on = 0;
    }
    lv->wrote = lv->later = 0;
    return rc;
}

/** The buffer a pass writes next for block `blk` of `dev`: its oldest image
 * not yet written that the pass wants (`sync_wants`), else its keyed
 * buffer, or NULL for a block gone from the cache; `*image` says whether it
 * is an image. `cache_spin` is held. */
static struct bbuf *sync_next(block_device_t *dev, uint64_t blk, int pass,
                              const struct sync_scope *scope, int *image)
{
    struct bbuf *next = index_find(dev, blk), *v = next;

    *image = 0;
    if (!next) {
        return 0;
    }
    while (v->older) {
        v = v->older;
    }
    while (v != next && !sync_wants(v, pass, scope)) {
        v = v->newer;
    }
    *image = v != next;
    return v;
}

/** Whether a sync of `scope` gathers its batch again after a wait: it holds
 * the last blocks and not the afters, and a `first` went dirty meanwhile
 * (`sync_batches`). */
static int wait_gathers(const block_device_t *dev, const struct sync_scope *scope)
{
    return scope->hold && !scope->hold_afters && first_dirty(dev);
}

/* What a pass keeps from one write to the next. */
struct pass_writes {
    struct sync_levels lv;
    struct sync_several out;
    struct sync_turns turns;
    int wrote; /* the present scan wrote a block, */
    int held;  /* and passed over one (WRITE_PASSED) */
};

/**
 * Write the block of `next` for `sync_batches`, beside the writes that `p` has
 * out when it waits for nothing (`several_next`), and otherwise alone, in its
 * turn when another process holds it; one that is out already, for a block that
 * waits for it, is passed over. `*last` receives the last block written or
 * sent. `wb_lock` is held.
 *
 * @return 0; 1 after a wait, for the caller to look for the block again;
 *         WRITE_LATER; WRITE_PASSED; or the -errno of a write that failed, with
 *         none out.
 */
static int batch_write(struct pass_writes *p, struct bbuf *next, struct sync_scope *scope,
                       uint64_t *last)
{
    struct sync_turns *turns = &p->turns;
    uint64_t blk = next->blk;
    uint32_t flags;
    int rc;

    if (own_write(next)) { /* sent before the block that waits for it */
        *last = blk;
        return 0;
    }
    check_sync_holds(next, next->dev);
    p->out.leaves = p->lv.on;
    rc = several_next(&p->out, next, RUN_BLOCKS, scope, last);
    p->lv.wrote += p->out.sent;
    p->out.sent = 0;
    if (rc != SEVERAL_ALONE) {
        if (rc != SEVERAL_LOOK) {
            turns_end(turns);
        }
        return rc == SEVERAL_LEFT ? WRITE_LATER : rc;
    }
    flags = cache_lock();
    turns->met.buf = 0;
    rc = next->holder != -1 && next->holder != caller_pid();
    if (rc) {
        met_note(next, &turns->met);
    }
    cache_unlock(flags);
    if (!rc) {
        rc = p->lv.on ? write_ready(next, last, scope->flags, scope, &p->lv.wrote, turns)
                      : write_run_met(next, last, scope->flags, scope, &turns->met, turns);
    }
    if (rc == 1 && scope->passes && turns->met.buf) {
        met_drop(&turns->met);
        rc = WRITE_PASSED;
    }
    if (rc == 1) {
        turns_wait(turns, blk, 0);
    } else {
        turns_end(turns);
    }
    return rc;
}

/** Whether a pass of the sync that `scope` describes ends, since it writes for
 * the dirty limit alone and the cache is under it. */
static int scope_balanced(const block_device_t *dev, const struct sync_scope *scope)
{
    return scope->balance && !balance_due(dev);
}

/** Note that the scan of `p` left a block for `rc`, which is WRITE_LATER or
 * WRITE_PASSED, and give `wb_lock` up for a moment. */
static void batch_left(struct pass_writes *p, int rc)
{
    int held = wb_out();

    if (rc == WRITE_LATER) {
        p->lv.later++;
    } else {
        p->held = 1;
    }
    sched_service_point();
    wb_back(held);
}

/**
 * End the scan of `p` that found no more block from `from` on, with none out.
 *
 * @return 1 when the pass goes on with a scan from the start; 0 when it ends,
 *         since the scan began there or passed over what others hold and wrote
 *         nothing; or the -errno of a write or a flush that failed.
 */
static int scan_over(block_device_t *dev, struct pass_writes *p, struct sync_scope *scope,
                     uint64_t from)
{
    int rc = several_drain(&p->out);

    if (rc == 0 && from != 0) {
        rc = scan_end(dev, &p->lv, scope);
    }
    if (rc != 0 || from == 0 || (p->held && !p->wrote)) {
        return rc;
    }
    p->held = p->wrote = 0;
    return 1;
}

/**
 * The writes of one pass of a sync, from batches of `cap` blocks in `batch`,
 * as `sync_pass` describes.
 *
 * The pass is a series of scans of its blocks in ascending order, each a
 * level of the order: a scan writes every block that needs no flush of the
 * disk before it, with the blocks on its way, and leaves the rest
 * (`write_ready`); the next scan comes after one flush. So a pass costs a
 * flush for each level of the waits among its blocks and not one for each
 * block that waits, as ext4's commit flushes once for the blocks it orders.
 * A block left costs a look along its way and no request, so the scan
 * gives `wb_lock` up after each, as the sort does, and a writer's ordered
 * write does not wait for a scan of hundreds of them.
 * A scan that writes nothing ends the levels when it needed no flush, as
 * when what a block waits for is held, and when the scan before it wrote
 * nothing either, as when other writers keep adding what the blocks left
 * wait for: the rest of the pass writes each block after what it waits
 * for, with the flushes between (`write_run`).
 *
 * The batch is gathered again from the start when a scan past the last
 * block written finds nothing, for what a wait passed over. After a wait
 * the batch goes on from the same block, since a gather reads every dirty
 * buffer. A block written, emptied or keyed again
 * while the batch's writes slept is skipped. A sync that holds the last
 * blocks leaves the afters too while any `first` is dirty, since their
 * firsts may be among the last blocks, and gathers again after a wait that
 * found a `first` dirty while it did not leave them. A block another process
 * holds, the next one or one on its way, is waited for in turn (`turns_wait`),
 * so that a process that takes the block again and again cannot keep the pass.
 * A write-back that may leave a block for its next turn passes over such a one
 * instead (`sync_scope.passes`), and ends after a scan that wrote nothing.
 * It does not gather after every wait: two syncs of one device wait for each
 * other's blocks thousands of times in a pass, and each gather sorts every
 * dirty block.
 * Afters it left while the firsts were written meanwhile go in its next
 * round. Each block owed is written once, and one dirtied again since is
 * not owed, so the pass ends whatever other writers do.
 *
 * Blocks that wait for nothing go several writes at a time (`several_next`),
 * and the pass ends those it has out before anything else that takes time: a
 * wait for a buffer, a block that goes alone, a flush, a scan from the start,
 * its return. The states of a block that are left behind an image that is out
 * go in the next scan.
 */
static int sync_batches(block_device_t *dev, int pass, struct sync_scope *scope, uint64_t *batch,
                        int cap)
{
    struct pass_writes p;
    uint64_t from = 0;

    k_memset(&p.lv, 0, sizeof(p.lv));
    p.wrote = p.held = 0;
    p.lv.on = scope->levels != 0;
    turns_init(&p.turns);
    several_open(&p.out, dev, scope);
    for (;;) {
        int n, i;

        if (scope_balanced(dev, scope)) {
            return several_drain(&p.out);
        }
        scope->hold_afters = scope->hold && first_dirty(dev);
        n = gather_dirty(dev, pass, scope, from, batch, cap);
        /* The sort passed service points, where a `first` may have been
         * dirtied behind the choice above. */
        if (scope->hold && !scope->hold_afters && first_dirty(dev)) {
            continue;
        }
        if (n == 0) {
            int rc = scan_over(dev, &p, scope, from);

            if (rc <= 0) {
                return rc;
            }
            from = 0;
            continue;
        }
        for (i = 0; i < n; i++) {
            uint32_t flags = cache_lock();
            uint64_t last = 0;
            int rc, image;
            struct bbuf *next = sync_next(dev, batch[i], pass, scope, &image);

            if (!next || !sync_wants(next, pass, scope) || next->blk < from) {
                cache_unlock(flags);
                turns_end(&p.turns);
                continue;
            }
            cache_unlock(flags);
            rc = batch_write(&p, next, scope, &last);
            if (rc == WRITE_LATER || rc == WRITE_PASSED) {
                batch_left(&p, rc);
                from = batch[i] + 1;
                continue;
            }
            if (rc < 0) {
                return rc;
            }
            p.wrote |= rc == 0;
            if (rc > 0 && wait_gathers(dev, scope)) {
                turns_end(&p.turns);
                break;
            }
            if (rc > 0 || (image && p.out.set.n == 0)) {
                i--;
                continue;
            }
            from = last + 1;
            if (scope_balanced(dev, scope)) {
                break;
            }
        }
    }
}

/** The dirty buffers of `dev` with data of `owner`. */
static uint32_t owned_dirty(const block_device_t *dev, uint64_t owner)
{
    const struct bbuf *b;
    uint32_t n = 0;

    for (b = dev->dirty_latest; b; b = b->dev_dirty_next) {
        stat_visits++;
        if (owned_by(b, owner)) {
            n++;
        }
    }
    return n;
}

/**
 * One pass of a sync: the `first` buffers `scope` covers in pass 0 and every
 * dirty one it covers in pass 1. Returns 0 or the first failure's -errno.
 *
 * The pass gathers every dirty block in one walk when the heap gives a batch
 * that holds them, since a run writes as many as 256 blocks and a batch of
 * `SYNC_BATCH` contiguous ones is spent by one run: with tens of thousands
 * dirty, a walk for each run would read every dirty buffer for every run.
 * Without the room it gathers `SYNC_BATCH` blocks a walk. An owner's sync
 * sizes the batch to the owner's blocks, however many its neighbours have
 * dirty.
 */
static int sync_pass(block_device_t *dev, int pass, struct sync_scope *scope)
{
    uint64_t small[SYNC_BATCH];
    uint64_t *batch = 0;
    uint32_t pages = 0;
    uint32_t count = dev->dirties;
    int rc;

    if (scope->owner && count > SYNC_BATCH) {
        count = owned_dirty(dev, scope->owner);
    }
    if (count > SYNC_BATCH) {
        pages = (count + PAGE_SIZE / 8u - 1u) / (PAGE_SIZE / 8u);
        if (pages > SYNC_BATCH_PAGES) {
            pages = SYNC_BATCH_PAGES;
        }
        batch = kalloc_pages_try(pages, 0);
    }
    if (!batch) {
        return sync_batches(dev, pass, scope, small, SYNC_BATCH);
    }
    rc = sync_batches(dev, pass, scope, batch, (int)(pages * (PAGE_SIZE / 8u)));
    kfree_pages(batch, pages);
    return rc;
}

/** The three passes of a sync: the firsts, then the blocks that wait for
 * nothing, then the rest, so that what the blocks that wait need is mostly
 * written before the first of them, and one flush covers it. */
static int sync_passes(block_device_t *dev, struct sync_scope *scope)
{
    int rc = sync_pass(dev, 0, scope);

    rc = rc != 0 ? rc : sync_pass(dev, 1, scope);
    return rc != 0 ? rc : sync_pass(dev, 2, scope);
}

/* How `sync_device` writes. */
#define SYNC_DURABLE 1 /* it ends with the disk's flush */
#define SYNC_BALANCE 2 /* it ends once the cache is under the dirty limit */
#define SYNC_PASSES  4 /* it passes over what others hold (`sync_scope.passes`) */

static int sync_device(block_device_t *dev, int how, uint64_t since, uint64_t files);

/*
 * A block that waits for others is written after them, whatever their block
 * numbers, and is held from the look that finds its way clear until its
 * write ends, so the order the marks promise holds across the writes'
 * sleeps. A dirty buffer another process holds is waited for, not passed
 * over, since a sync that returned over one would report clean what is still
 * in flight. The place reached is kept as a block number, since a buffer let
 * go of during a wait can be given to another block.
 *
 * On a disk that keeps a cache (`keeps_cache`) a block that waits for others
 * has the disk flushed before it, so what it waits for is on the medium first,
 * whether this sync, another or a reclaim wrote it. The writes themselves, a
 * `first`'s too, leave the disk's cache to the next such flush and to one at
 * the sync's end, which makes the sync durable when it returns, even when a
 * write failed; on a disk that is not write-through that flush is the caller's
 * (`bcache_flush`).
 *
 * On a device that names blocks to write last (`bcache_sync_last`), the
 * passes run twice: without those blocks, then, when that went well, with
 * them. A failure so leaves them dirty, and the `after` blocks with them
 * while a `first` is among them; and what one waits for is mostly written
 * by then, in the first round's runs.
 */
int bcache_sync(block_device_t *dev)
{
    return sync_device(dev, SYNC_DURABLE, 0, 0);
}

int bcache_sync_volume(block_device_t *dev, uint64_t upto)
{
    return sync_device(dev, SYNC_DURABLE, 0, dev->journal_wrote ? upto : 0);
}

int bcache_flush(block_device_t *dev)
{
    int rc = flush_firsts(dev);

    if (rc != 0) {
        klog(KLOG_WARN, "bcache", "flush: failed (%d)", rc);
        wb_take();
        write_failed_mark(dev, 0);
        wb_give();
        vfs_device_failed(dev, 0, rc);
    }
    return rc;
}

/* Set under both locks, since a release reads `last` under `cache_spin`
 * (`write_barred`) and the walks of the dirty lists under `wb_lock`, so
 * that no walk still runs the callbacks once the caller has cleared them. */
void bcache_sync_last(block_device_t *dev, int (*last)(void *arg, uint64_t blk),
                      int (*names)(void *arg, uint64_t blk, uint64_t owner), void *arg)
{
    struct bbuf *b;
    uint32_t flags;

    wb_take();
    flags = cache_lock();
    dev->sync_last = last;
    dev->sync_names = names;
    dev->sync_owners = 0;
    dev->sync_slot = 0;
    dev->sync_last_arg = arg;
    slot_forget(dev);
    cache_unlock(flags);
    for (b = dirties.head; b; b = b->dirty_next) {
        stat_visits++;
        if (b->dev == dev) {
            kin_update(b);
        }
    }
    wb_give();
}

/* Set under both locks, as `bcache_sync_last` sets the others. */
void bcache_sync_owners(block_device_t *dev,
                        int (*owners)(void *arg, uint64_t blk, uint64_t *first, uint64_t *count))
{
    uint32_t flags;

    wb_take();
    flags = cache_lock();
    dev->sync_owners = owners;
    cache_unlock(flags);
    wb_give();
}

/** Name the journal of `dev`, for `bcache_journal`: a buffer dirty already owes
 * all its sectors from now on. An image has a place of its own in the order of
 * the writes, which a journal does not see, so none may be left. `wb_lock` is
 * held, which keeps every mark and every start of a write out. */
static int journal_begin(block_device_t *dev,
                         void (*wrote)(void *arg, struct bbuf *b, uint32_t sectors,
                                       uint64_t version, int rc),
                         void *arg)
{
    uint32_t flags = cache_lock(), n = 0;
    int rc = dev->journal_wrote ? -EBUSY : 0;
    struct bbuf *b;

    for (b = bufs; b && rc == 0; b = bufs_next(b, &n, &flags)) {
        stat_visits++;
        if (b->dev != dev) {
            continue;
        }
        if (b->older) {
            rc = -EBUSY;
        } else if (b->dirty && !b->owed) {
            b->owed = valid_sectors(b);
        }
    }
    if (rc == 0) {
        dev->journal_wrote = wrote;
        dev->journal_arg = arg;
        dev->journal_next = journals;
        journals = dev;
    }
    cache_unlock(flags);
    return rc;
}

/** End the journal of `dev`, for `bcache_journal`. A buffer it still keeps, a
 * defect of the journal, is emptied, or marked to be at its release: its bytes
 * are in no transaction, and the device has older ones. `wb_lock` is held. */
static void journal_end(block_device_t *dev)
{
    uint32_t flags = cache_lock(), n = 0;
    block_device_t **link = &journals;
    struct bbuf *b;
    int lost = 0;

    for (b = bufs; b; b = bufs_next(b, &n, &flags)) {
        stat_visits++;
        if (b->dev != dev || !(b->journal || b->kept)) {
            continue;
        }
        lost++;
        b->journal = 0;
        b->checked = 0;
        sectors_keep(b, 0);
        if (b->dirty) {
            continue;
        }
        if (taken(b)) {
            b->discard = 1;
        } else {
            make_empty(b);
        }
    }
    while (*link && *link != dev) {
        link = &(*link)->journal_next;
    }
    if (*link) {
        *link = dev->journal_next;
    }
    dev->journal_wrote = 0;
    dev->journal_arg = 0;
    dev->journal_next = 0;
    dev->journal_largest = 0;
    cache_unlock(flags);
    if (lost) {
        klog(KLOG_ERR, "bcache", "journal: ended with %d buffers in it, given up", lost);
    }
}

/* Set under both locks, as `bcache_sync_last` sets its callbacks, so that no
 * write's end still calls the journal once the caller has ended it. */
int bcache_journal(block_device_t *dev,
                   void (*wrote)(void *arg, struct bbuf *b, uint32_t sectors, uint64_t version,
                                 int rc),
                   void *arg)
{
    int rc = 0;

    wb_take();
    if (wrote) {
        rc = journal_begin(dev, wrote, arg);
    } else {
        journal_end(dev);
    }
    wb_give();
    return rc;
}

/** Panic when `b` is of a device without a journal, whose transactions alone
 * keep a range of a buffer and let it go. */
static void journal_needed(const struct bbuf *b)
{
    if (!b->dev->journal_wrote) {
        k_panic("bcache: journal: a range kept for a device that has none");
    }
}

/* A block changes many times in a transaction, and is kept from the first on:
 * the caller's hold is enough to see that. The dirty lists, and so `wb_lock`,
 * are asked only for a buffer that is dirty, which only its holder makes it. A
 * buffer whose device has gone has no place to be kept from. */
void bcache_journal_hold(struct bbuf *b, uint32_t at, uint32_t len)
{
    uint32_t sectors = sector_range(b, at, len), flags;
    int wb = b->dirty || (b->refused | b->missing) != 0;

    journal_needed(b);
    if ((b->kept & sectors) == sectors) {
        return;
    }
    if (wb) {
        wb_take();
    }
    flags = cache_lock();
    if (!b->discard) {
        sectors_keep(b, b->kept | sectors);
        sectors_clean(b, sectors);
        files_forget(b, sectors);
    }
    cache_unlock(flags);
    if (wb) {
        wb_give();
    }
}

uint64_t bcache_journal_let(struct bbuf *b, uint32_t at, uint32_t len)
{
    uint32_t sectors = sector_range(b, at, len), flags;
    uint64_t version;
    int first;

    journal_needed(b);
    wb_take();
    flags = cache_lock();
    first = ndirty == 0;
    sectors_keep(b, b->kept & ~sectors);
    if (b->discard) {
        b->touched = ++marks;
    } else {
        sectors_dirty(b, sectors);
    }
    first = first && ndirty > 0;
    version = b->touched;
    cache_unlock(flags);
    mark_kick(first);
    wb_give();
    return version;
}

void bcache_journal_drop(struct bbuf *b, uint32_t at, uint32_t len)
{
    uint32_t sectors = sector_range(b, at, len), flags;
    int wb = b->dirty;

    if (wb) {
        wb_take();
    }
    flags = cache_lock();
    sectors_keep(b, b->kept & ~sectors);
    sectors_clean(b, sectors);
    b->checked &= ~sectors;
    cache_unlock(flags);
    if (wb) {
        wb_give();
    }
}

/** The part of the cache each of `n` journals may keep: half of it, shared by
 * them all, and by two at least. */
static uint32_t journal_part(uint32_t n)
{
    return bcache_limit() / 2u / (n < 2 ? 2 : n);
}

uint32_t bcache_journal_share(void)
{
    uint32_t flags = cache_lock(), n = 0;
    const block_device_t *d;

    for (d = journals; d; d = d->journal_next) {
        n++;
    }
    cache_unlock(flags);
    return journal_part(n);
}

int bcache_journal_room(block_device_t *dev, uint32_t largest, uint32_t *share)
{
    uint32_t flags = cache_lock(), n = 1, most = largest;
    const block_device_t *d;
    int rc = 0;

    for (d = journals; d; d = d->journal_next) {
        if (d != dev) {
            n++;
            most = d->journal_largest > most ? d->journal_largest : most;
        }
    }
    *share = journal_part(n);
    if (*share / BCACHE_JOURNAL_CALLS < most) {
        rc = -ENOSPC;
    } else {
        dev->journal_largest = largest;
    }
    cache_unlock(flags);
    return rc;
}

void bcache_journal_check(block_device_t *dev, uint64_t lba, uint64_t count)
{
    uint64_t blk = lba >> block_places(dev), end = lba + count;
    uint32_t flags;

    if (!dev->journal_wrote) {
        return;
    }
    flags = cache_lock();
    for (; block_lba(dev, blk) < end; blk++) {
        const struct bbuf *b = index_find(dev, blk);
        uint64_t first = block_lba(dev, blk);
        uint32_t i;

        for (i = 0; b && i < 1u << block_places(dev); i++) {
            if ((b->kept & (1u << i)) && first + i >= lba && first + i < end) {
                klog(KLOG_CRIT, "bcache", "journal: sector %lu of %lu written before its commit",
                     (unsigned long)(first + i), (unsigned long)dev->sector_count);
                k_panic("bcache: journal: a write of a sector that a transaction keeps");
            }
        }
    }
    cache_unlock(flags);
}

int bcache_sync_unflushed(block_device_t *dev)
{
    return sync_device(dev, 0, 0, 0);
}

/* A device whose write failed is left to a sync, which tries its blocks
 * again: the flusher's turns would otherwise try them every few seconds. On a
 * loop device a block is held for as long as its write waits for memory, and
 * the write-back passes over it, as Linux's passes over a page under write-back
 * unless a sync asks (WB_SYNC_NONE, mm/page-writeback.c). A device with nothing
 * dirty costs no lock, since the flusher asks for each at every turn. */
int bcache_writeback(block_device_t *dev, uint64_t since)
{
    if (since == 0 || dev->dirties == 0 ||
        (dev->flags & (BLOCK_WRITE_FAILED | BLOCK_WRITES_HALTED))) {
        return 0;
    }
    return sync_device(dev, dev->own ? SYNC_PASSES : 0, since, 0);
}

/* Who waits for another's write of a device past the dirty limit
 * (`bcache_balance`). */
static wait_queue_t balance_wait;

/* The wait for the write of `dev` under way, the one after which its count of
 * them is no longer `balances`. */
struct balance_arg {
    const block_device_t *dev;
    uint32_t balances;
};

/** Whether the write `arg` waits for has ended, or nothing holds the caller
 * back any more. */
static int balance_over(void *arg)
{
    const struct balance_arg *a = arg;

    return a->dev->balances != a->balances || !balance_due(a->dev);
}

int bcache_balance(block_device_t *dev)
{
    struct balance_arg arg;
    uint32_t flags;
    int rc, mine;

    if (!balance_due(dev) || (dev->flags & (BLOCK_WRITE_FAILED | BLOCK_WRITES_HALTED))) {
        return 0;
    }
    if (!dev->own) {
        return bcache_writeback(dev, bcache_marks());
    }
    flags = cache_lock();
    mine = !dev->balancing;
    dev->balancing = 1;
    arg.dev = dev;
    arg.balances = dev->balances;
    cache_unlock(flags);
    if (!mine) {
        (void)wq_wait_event_nointr(&balance_wait, balance_over, &arg);
        return 0;
    }
    rc = sync_device(dev, SYNC_BALANCE | SYNC_PASSES, 0, 0);
    flags = cache_lock();
    dev->balancing = 0;
    dev->balances++;
    cache_unlock(flags);
    wq_wake_all(&balance_wait);
    return rc;
}

/** `bcache_sync` as `how` says. With SYNC_DURABLE the sync ends with the disk's
 * flush; without it the disk's cache is left to the caller's next. `since`
 * bounds the blocks written to those that went dirty at or before that count of
 * marks, and 0 or a count not reached yet to those dirty when the call
 * began; `files`, unless 0, bounds the files' data so. */
static int sync_device(block_device_t *dev, int how, uint64_t since, uint64_t files)
{
    int through = (block_flags(dev) & BLOCK_WRITE_THROUGH) != 0;
    struct sync_scope scope;
    int rc, flushed;

    if (dev->flags & BLOCK_WRITES_HALTED) {
        return -EIO;
    }
    k_memset(&scope, 0, sizeof(scope));
    wb_take();
    scope.since = since && since < marks ? since : marks;
    scope.files = files;
    scope.flags = unflushed_flags(dev);
    scope.hold = dev->sync_last != 0;
    scope.levels = SYNC_LEVELS;
    scope.balance = (how & SYNC_BALANCE) != 0;
    scope.passes = (how & SYNC_PASSES) != 0;
    rc = sync_passes(dev, &scope);
    if (rc == 0 && scope.hold) {
        scope.hold = 0;
        rc = sync_passes(dev, &scope);
    }
    wb_give();
    if (through && (how & SYNC_DURABLE)) {
        flushed = bcache_flush(dev);
        rc = rc != 0 ? rc : flushed;
    }
    return rc;
}

/* A buffer that kept its block for refused data alone has other bytes than the
 * disk, so it goes with the end of the refusals. */
int bcache_refusals(block_device_t *dev, int (*refusal)(void *arg),
                    int (*names)(void *arg, uint64_t blk, int level, uint8_t *data), void *arg)
{
    uint8_t *page = names ? kalloc_pages(1, 0) : 0, *old;
    uint32_t flags;

    if (names && !page) {
        return -ENOMEM;
    }
    wb_take();
    while (dev->names_busy) {
        wb_give();
        wq_wait_event_nointr(&names_wq, names_idle, dev);
        wb_take();
    }
    flags = cache_lock();
    while (!refusal && dev->refused) {
        struct bbuf *b = dev->refused;

        files_forget(b, WHOLE_BUFFER);
        if (!b->dirty && !pinned(b)) {
            if (taken(b)) {
                b->discard = 1;
            } else {
                make_empty(b);
            }
        }
    }
    old = dev->names_page;
    dev->names_page = page;
    dev->names = names;
    dev->refusal = refusal;
    dev->refusal_arg = arg;
    dev->refused_row = 0;
    cache_unlock(flags);
    wb_give();
    if (old) {
        kfree_pages(old, 1);
    }
    return 0;
}

uint32_t bcache_refused(const block_device_t *dev, uint64_t *upto)
{
    uint32_t flags = cache_lock(), n = dev->nrefused;

    if (upto) {
        *upto = dev->refusals;
    }
    cache_unlock(flags);
    return n;
}

uint32_t bcache_refused_untold(block_device_t *dev)
{
    uint32_t file = 0;
    struct bbuf *b;

    wb_take();
    for (b = dev->refused; b; b = b->refused_next) {
        uint32_t i;

        for (i = 0; file == 0 && i < BCACHE_BLOCK_SECTORS; i++) {
            file = (b->untold & (1u << i)) ? b->file[i / BCACHE_FILE_SECTORS] : 0;
        }
        b->untold &= file ? ~sectors_of(b, b->untold, file) : ~0u;
    }
    wb_give();
    return file;
}

uint32_t bcache_refused_file(block_device_t *dev, uint32_t after)
{
    const struct bbuf *b;
    uint32_t file = 0, i;

    wb_take();
    for (b = dev->refused; b; b = b->refused_next) {
        for (i = 0; i < BCACHE_BLOCK_SECTORS; i++) {
            uint32_t f = (b->refused & (1u << i)) ? b->file[i / BCACHE_FILE_SECTORS] : 0;

            file = f > after && (file == 0 || f < file) ? f : file;
        }
    }
    wb_give();
    return file;
}

/** The sectors of `b` that the disk lacks of the data of `file`, or of any for
 * 0: with `refused` those it refused at the last write alone. */
static uint32_t missing_of(const struct bbuf *b, uint32_t file, int refused)
{
    return sectors_of(b, refused ? b->missing & b->refused : b->missing, file);
}

/** The first sector from `*lba` on, before `end`, that `missing_of` gives of
 * `file`, or `end`, by a look at the buffer of each block, of which there are
 * few. A holder of either lock keeps what it finds. */
static uint64_t missing_near(block_device_t *dev, uint32_t file, int refused, uint64_t lba,
                             uint64_t end)
{
    uint32_t places = block_places(dev), mask = (1u << places) - 1u, flags = cache_lock();

    while (lba < end) {
        const struct bbuf *b = index_find(dev, lba >> places);
        uint32_t of = b ? missing_of(b, file, refused) >> ((uint32_t)lba & mask) : 0;

        if (of & 1u) {
            break;
        }
        lba = of ? lba + 1 : (lba | mask) + 1;
    }
    cache_unlock(flags);
    return lba < end ? lba : end;
}

/** `missing_near` for any range, by a walk of the device's list. */
static uint64_t missing_far(block_device_t *dev, uint32_t file, int refused, uint64_t lba,
                            uint64_t end)
{
    const struct bbuf *b;

    wb_take();
    for (b = dev->refused; b; b = b->refused_next) {
        uint32_t of = missing_of(b, file, refused), i;
        uint64_t at = block_lba(dev, b->blk);

        for (i = 0; of >> i; i++) {
            if ((of & (1u << i)) && at + i >= lba && at + i < end) {
                end = at + i;
            }
        }
    }
    wb_give();
    return end;
}

/* The most blocks of a range that `missing_near` looks at. */
#define MISSING_NEAR 64u

int bcache_missing(block_device_t *dev, uint32_t file, int refused, uint64_t *lba, uint64_t *count)
{
    uint64_t end = *lba + *count, first, stop;
    uint32_t places = block_places(dev), mask = (1u << places) - 1u, flags;

    first = *count <= (uint64_t)MISSING_NEAR << places ? missing_near(dev, file, refused, *lba, end)
                                                       : missing_far(dev, file, refused, *lba, end);
    flags = cache_lock();
    for (stop = first; stop < end; stop++) {
        const struct bbuf *b = index_find(dev, stop >> places);

        if (!b || !(missing_of(b, file, refused) & (1u << ((uint32_t)stop & mask)))) {
            break;
        }
    }
    cache_unlock(flags);
    *lba = first;
    *count = stop - first;
    return *count != 0;
}

/* A buffer given up keeps its bytes, which a reader finds until it is used
 * again, as Linux's page cache keeps a page whose write failed. */
void bcache_refused_end(block_device_t *dev, uint32_t file, uint64_t upto)
{
    struct bbuf *b, *next;

    wb_take();
    for (b = dev->refused; b; b = next) {
        uint32_t of = b->refusal <= upto ? sectors_of(b, b->refused, file) : 0, flags;

        next = b->refused_next;
        if (!of) {
            continue;
        }
        flags = cache_lock();
        refused_clear(b, of);
        if (!barred(b)) {
            fit_go(b);
        }
        cache_unlock(flags);
    }
    wb_give();
}

void bcache_refused_again(block_device_t *dev)
{
    uint32_t flags;

    wb_take();
    flags = cache_lock();
    refused_dirty(dev);
    cache_unlock(flags);
    wb_give();
}

/* Set under `cache_spin` alone, since the caller may have `wb_lock`: a walk of
 * the dirty lists that chose a buffer before the halt is refused its write
 * (`write_buffer_flags`). */
void bcache_halt_writes(block_device_t *dev)
{
    uint32_t flags = cache_lock();

    dev->flags |= BLOCK_WRITES_HALTED;
    cache_unlock(flags);
}

/** Serialize the recovery interval with the failed-write mark and syncs. */
void bcache_recovering(block_device_t *dev, int active)
{
    uint32_t flags;

    wb_take();
    flags = cache_lock();
    if (active) {
        dev->flags |= BLOCK_RECOVERING;
        if (dev->flags & BLOCK_WRITE_FAILED) {
            dev->flags |= BLOCK_WRITES_HALTED;
        }
    } else {
        dev->flags &= ~BLOCK_RECOVERING;
    }
    cache_unlock(flags);
    wb_give();
}

/* A `first` keeps its flush here, unlike in `bcache_sync_unflushed`: nothing
 * says that the caller's flush comes before another caller's `after`, and a
 * file's sync is no reason to give up the order the marks promise. */
int bcache_sync_owned(block_device_t *dev, uint64_t owner)
{
    return bcache_sync_owned_upto(dev, owner, ~(uint64_t)0);
}

int bcache_sync_owned_upto(block_device_t *dev, uint64_t owner, uint64_t upto)
{
    struct sync_scope scope;
    int rc;

    if (dev->flags & BLOCK_WRITES_HALTED) {
        return -EIO;
    }
    k_memset(&scope, 0, sizeof(scope));
    wb_take();
    scope.owner = owner;
    scope.since = upto < marks ? upto : marks;
    scope.flags = unflushed_flags(dev);
    scope.levels = SYNC_LEVELS;
    rc = sync_passes(dev, &scope);
    wb_give();
    return rc;
}

/** Write nothing of what the dirty `b`, of one file alone (`mixed`), has of
 * that file's data in `sectors`, unless it is held: those sectors are clean,
 * and with no others dirty or kept the buffer is emptied, since the disk lacks
 * what it holds. Both locks are held. */
static void owned_drop(struct bbuf *b, uint32_t sectors)
{
    uint32_t file = (uint32_t)b->owner, of = sectors_of(b, sectors, file);

    if (!of || taken(b) || b->older || (b->refused & of)) {
        return;
    }
    files_forget(b, of);
    b->checked &= ~of;
    sectors_clean(b, of);
    if (!b->dirty && !pinned(b)) {
        make_empty(b);
    }
}

/* The buffers of one owner are in one bucket of the index, so that a file with
 * nothing dirty costs a look at few. `cache_spin` is given up after each
 * OWNED_STEP of them, since interrupts are off under it; the links are
 * `wb_lock`'s. */
#define OWNED_STEP 64u

void bcache_drop_owned(block_device_t *dev, uint64_t owner, uint64_t since)
{
    struct bbuf *b, *next;
    uint32_t flags, n = 0;

    if (!dev->journal_wrote) {
        return;
    }
    wb_take();
    flags = cache_lock();
    for (b = kin_owned[owner % KIN_BUCKETS].head; b; b = next) {
        next = b->kin_next;
        stat_visits++;
        if (b->dev == dev && b->owner == owner && b->dirtied > since) {
            owned_drop(b, WHOLE_BUFFER);
        }
        if (++n % OWNED_STEP == 0) {
            cache_unlock(flags);
            flags = cache_lock();
        }
    }
    cache_unlock(flags);
    wb_give();
}

/** The sectors that block `blk` of `dev` has of the `count` from `sector` on,
 * a bit each. */
static uint32_t sectors_within(const block_device_t *dev, uint64_t blk, uint64_t sector,
                               uint64_t count)
{
    uint64_t first = blk << block_places(dev), end = first + (block_whole(dev) / BLOCK_SECTOR_SIZE);
    uint32_t from, to;

    if (sector >= end || sector + count <= first) {
        return 0;
    }
    from = sector > first ? (uint32_t)(sector - first) : 0;
    to = (uint32_t)((sector + count < end ? sector + count : end) - first);
    return ((1u << (to - from)) - 1u) << from;
}

/* A range of fewer blocks than the owner's bucket has buffers is looked up
 * block by block, and a longer one found in the bucket, so that a file with
 * little dirty costs little however long the range is, and one given up in many
 * small runs does not pay for the whole bucket at each. */
void bcache_drop_range(block_device_t *dev, uint64_t owner, uint64_t sector, uint64_t count,
                       uint64_t since)
{
    const struct dirty_list *list = &kin_owned[owner % KIN_BUCKETS];
    uint64_t first = sector >> block_places(dev), last, blk;
    struct bbuf *b, *next;
    uint32_t flags, n = 0;

    if (!dev->journal_wrote || count == 0) {
        return;
    }
    last = (sector + count - 1) >> block_places(dev);
    wb_take();
    flags = cache_lock();
    if (last - first < list->count) {
        for (blk = first; blk <= last; blk++) {
            b = index_find(dev, blk);
            if (b && b->dirty && b->owner == owner && b->dirtied > since) {
                owned_drop(b, sectors_within(dev, blk, sector, count));
            }
            if (++n % OWNED_STEP == 0) {
                cache_unlock(flags);
                flags = cache_lock();
            }
        }
    } else {
        for (b = list->head; b; b = next) {
            next = b->kin_next;
            stat_visits++;
            if (b->dev == dev && b->owner == owner && b->dirtied > since && b->blk >= first &&
                b->blk <= last) {
                owned_drop(b, sectors_within(dev, b->blk, sector, count));
            }
            if (++n % OWNED_STEP == 0) {
                cache_unlock(flags);
                flags = cache_lock();
            }
        }
    }
    cache_unlock(flags);
    wb_give();
}

/* The last pass of a sync alone, since a directory's entries are no `first`
 * and nearly all of them wait for an inode. */
int bcache_sync_only(block_device_t *dev, uint64_t upto, uint64_t but)
{
    struct sync_scope scope;
    int rc;

    if (dev->flags & BLOCK_WRITES_HALTED) {
        return -EIO;
    }
    k_memset(&scope, 0, sizeof(scope));
    wb_take();
    scope.only = 1;
    scope.but = but;
    scope.since = upto;
    scope.flags = unflushed_flags(dev);
    scope.levels = SYNC_LEVELS;
    rc = sync_pass(dev, 2, &scope);
    wb_give();
    rc = rc != 0 ? rc : bcache_flush(dev);
    return rc;
}

/** `bcache_sync_block_ready` under `wb_lock`. What the block waits for is
 * written here one block a call, and not held: the caller looks at its own
 * state between the calls. A block another process holds, `blk` or the one to
 * write, is waited for in turn (`turns_wait`). */
static int sync_block_ready(block_device_t *dev, uint64_t blk)
{
    struct sync_turns turns;
    int rc;

    turns_init(&turns);
    for (;;) {
        uint32_t flags = cache_lock();
        struct bbuf *b = index_find(dev, blk), *d;

        turns.met.buf = 0;
        if (!b || !b->dirty) {
            cache_unlock(flags);
            rc = 0;
            break;
        }
        if ((b->holder != -1 && b->holder != caller_pid()) || turns_due(&turns, b)) {
            met_note(b, &turns.met);
            cache_unlock(flags);
            turns_wait(&turns, blk, 0);
            continue;
        }
        cache_unlock(flags);
        d = way_to(b);
        if (!d) {
            rc = 0;
            break;
        }
        if (d->holder == caller_pid()) {
            rc = -EIO;
            break;
        }
        rc = d->holder != -1
                 ? held_met(d, &turns.met)
                 : write_one_met(d, d->order == BCACHE_ORDER_FIRST ? 0 : unflushed_flags(dev),
                                 &turns.met, 0);
        if (rc != 1) {
            rc = rc < 0 ? rc : 1;
            break;
        }
        turns_wait(&turns, blk, 0);
    }
    turns_end(&turns);
    return rc;
}

int bcache_sync_block_ready(block_device_t *dev, uint64_t blk)
{
    int rc;

    wb_take();
    rc = sync_block_ready(dev, blk);
    wb_give();
    return rc;
}

/*
 * A write in part (`bcache_sync_slot`): a block written last, whose owners
 * have parts of their own (`bcache_sync_slots`), written with the part of
 * each owner the block may name new blocks of, `names` says (`last_names`),
 * as the device holds it, and the rest as the cache holds it, `keep`'s part
 * among the rest however `names` answers for it. What such a write carries
 * needs on the device what the whole block needs, less the blocks of the
 * owners whose parts go as the device holds them: those parts name only
 * what the device had when they were last written. The block stays dirty,
 * in its place and with its orders, so that whatever waits for it waits for
 * its whole write still, but for an order on a part the write carried
 * (`slot_met`).
 */

/** Whether the block of class `c` must reach the device before `t`, a
 * block written last, is written in part for `keep` (`slot_held`): as for
 * a whole write (`class_precedes`), but no block of an owner but `keep`
 * whose part goes as the device holds it. Under `wb_lock` or `cache_spin`,
 * where `names` runs. */
static int slot_precedes(const struct block_class *c, const struct bbuf *t, uint64_t keep)
{
    if (c->owner != 0 && c->owner != keep && last_names(t, c->owner) == BCACHE_NAMES_NEW) {
        return 0;
    }
    return class_precedes(c, t, 1);
}

/** `must_precede` for a write of `t` in part for `keep` (`slot_precedes`). */
static int slot_must(const struct bbuf *d, const struct bbuf *t, uint64_t keep)
{
    struct block_class c;

    if (d == t || d->dev != t->dev) {
        return 0;
    }
    class_of(d, &c);
    return slot_precedes(&c, t, keep);
}

/** The earliest dirtied block of `list`, walked from its tail by its `kin`
 * links or by its dirty links, that must reach the device before `t` is
 * written in part for `keep` and went dirty before `best`, else `best`. */
static struct bbuf *slot_earliest(const struct dirty_list *list, int kin, const struct bbuf *t,
                                  uint64_t keep, struct bbuf *best)
{
    struct bbuf *d;

    for (d = list->tail; d && d->dirtied <= t->touched && (!best || d->dirtied < best->dirtied);
         d = kin ? d->kin_prev : d->dirty_prev) {
        stat_visits++;
        if (slot_must(d, t, keep)) {
            return d;
        }
    }
    return best;
}

/**
 * A block that must reach the device before `t`, whose owners are `count`
 * from `first` on, is written in part for `keep`, or NULL: what `t` waits
 * for by orders, else the earliest of the firsts, of the shared and of the
 * buckets of the owners whose parts go as the cache holds them. The buckets
 * of the others are not read, so that a look past the many blocks of a file
 * being copied costs nothing: the owners of one block lie in as many
 * buckets, and no other owner a bucket holds is one `t` names. `wb_lock` is
 * held.
 */
static struct bbuf *slot_before(const struct bbuf *t, uint64_t keep, uint64_t first, uint64_t count)
{
    struct bbuf *d = order_before(t);
    uint64_t i;

    if (d) {
        return d;
    }
    d = slot_earliest(&firsts, 0, t, keep, 0);
    d = slot_earliest(&kin_shared, 1, t, keep, d);
    for (i = 0; i < count; i++) {
        uint64_t owner = first + i;

        if (owner == keep || last_names(t, owner) != BCACHE_NAMES_NEW) {
            d = slot_earliest(&kin_owned[owner % KIN_BUCKETS], 1, t, keep, d);
        }
    }
    return d;
}

/** The block to write next on the way to `t`'s write in part for `keep`
 * (`slot_before`, then `first_before` along what that waits for), or NULL
 * when it may be written now. `wb_lock` is held. */
static struct bbuf *slot_way(const struct bbuf *t, uint64_t keep, uint64_t first, uint64_t count)
{
    struct bbuf *d = slot_before(t, keep, first, count), *e;
    uint32_t steps = 0;

    while (d && (e = first_before(d)) != 0) {
        d = e;
        if (++steps > ndirty) {
            klog(KLOG_CRIT, "bcache", "order: blocks wait for each other at block %d", (int)d->blk);
            return d;
        }
    }
    return d;
}

/** Whether a write of `t` in part for `keep` may need on the medium the
 * unflushed write `e` of another block, as `needs_unflushed` asks for a
 * whole write, by the rules of the part (`slot_precedes`). `t` has no older
 * image. `cache_spin` is held. */
static int slot_needs(const struct bbuf *t, uint64_t keep, const struct unflushed *e)
{
    uint32_t i;

    if (e->blk == t->blk) {
        return 0;
    }
    if (e->mixed ? e->c.dirtied <= t->touched : slot_precedes(&e->c, t, keep)) {
        return 1;
    }
    for (i = 0; t->waits && i < t->waits->n; i++) {
        if (wait_unflushed(&t->waits->w[i], e)) {
            return 1;
        }
    }
    return 0;
}

/** Whether a disk that keeps a cache is flushed before `t` is written in
 * part for `keep`: a write it may need was answered without the flush and
 * no flush begun since covers it (`slot_needs`), or such a write found no
 * room in the list. `wb_lock` is held. */
static int slot_flush_due(block_device_t *dev, const struct bbuf *t, uint64_t keep)
{
    uint32_t lf;
    int i, due;

    if (!keeps_cache(dev)) {
        return 0;
    }
    lf = cache_lock();
    due = dev->writes_lost > dev->writes_flushed;
    for (i = 0; !due && i < UNFLUSHED_MAX; i++) {
        due = unflushed[i].dev == dev && slot_needs(t, keep, &unflushed[i]);
    }
    cache_unlock(lf);
    return due;
}

/** Whether the `n` bytes at `a` and at `b` are the same. */
static int slot_same(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n && a[i] == b[i]; i++) {
    }
    return i == n;
}

/* The parts of a block written last: the `count` owners from `first` on,
 * `size` bytes each from the block's start, in the order of the owners. */
struct slot_shape {
    uint64_t first;
    uint32_t count;
    uint32_t size;
};

/**
 * Make in `page`, which holds the device's bytes of the held `t`, what a
 * write of `t` in part for `keep` carries: the part of each owner of `s`
 * as the device holds it when `names` says the block may name new blocks
 * of that owner and the owner is not `keep`, else as the cache holds it,
 * and the bytes past the parts as the cache holds them. Bit i of
 * `*carried` is set for each part the write carries as the cache holds it,
 * one the device holds so already among them. Returns how many parts go as
 * the device holds them and the cache does not. `wb_lock` is held.
 */
static uint32_t slot_build(const struct bbuf *t, uint64_t keep, uint8_t *page,
                           const struct slot_shape *s, uint32_t *carried)
{
    uint32_t i, kept = 0, size = s->size, end = s->count * s->size;

    *carried = 0;
    for (i = 0; i < s->count; i++) {
        uint8_t *at = page + i * size;
        const uint8_t *now = t->data + i * size;

        if (s->first + i != keep && last_names(t, s->first + i) == BCACHE_NAMES_NEW &&
            !slot_same(at, now, size)) {
            kept++;
            continue;
        }
        k_memcpy(at, now, size);
        *carried |= 1u << i;
    }
    if (end < t->bytes) {
        k_memcpy(page + end, t->data + end, t->bytes - end);
    }
    return kept;
}

/** Record that a write of block `blk` of `dev` in part carried the parts
 * of bits `carried` of the owners of `s` as they stood at mark `mark`
 * (`slot_records`), in the block's record or, for a block with none, in a
 * free one or the one written longest ago. `wb_lock` is held. */
static void slot_note(block_device_t *dev, uint64_t blk, const struct slot_shape *s,
                      uint32_t carried, uint64_t mark)
{
    struct slot_record *r = slot_find(dev, blk);
    uint64_t first = s->first;
    uint32_t i, count = s->count;

    if (!r || r->first != first || r->count != count) {
        if (!r) {
            r = &slot_records[0];
            for (i = 1; i < SLOT_RECORDS && r->dev; i++) {
                if (!slot_records[i].dev || slot_records[i].used < r->used) {
                    r = &slot_records[i];
                }
            }
        }
        k_memset(r, 0, sizeof(*r));
        r->dev = dev;
        r->blk = blk;
        r->first = first;
        r->count = count;
    }
    r->used = ++slot_uses;
    for (i = 0; i < count; i++) {
        if ((carried & (1u << i)) && r->met[i] <= mark) {
            r->met[i] = mark + 1;
        }
    }
}

/** Write `page` in place of the held `t`, with the request `flags`, as a
 * write in part that carried the parts of bits `carried` of the owners of
 * `s` as they stood at mark `mark`: counted as a write of `t`'s block
 * (`count_written`) and recorded (`slot_note`), with `t` left dirty. What the
 * page names of data the disk refused is taken out of it, and then no part
 * counts as written. A failure is recorded as `write_buffer_flags` records
 * one. `wb_lock` is held, and given up for the request. 0, or -errno. */
static int slot_put(struct bbuf *t, uint8_t *page, uint32_t flags, const struct slot_shape *s,
                    uint32_t carried, uint64_t mark)
{
    block_device_t *dev = t->dev;
    int held, rc, hidden;

    if (dev->flags & BLOCK_WRITES_HALTED) {
        return -EIO;
    }
    hidden = names_lost(t) && dev->names(dev->refusal_arg, t->blk, t->level, page);
    held = wb_out();
    rc = block_request_flags(dev, 1, block_lba(dev, t->blk), t->bytes / BLOCK_SECTOR_SIZE, page,
                             flags);
    wb_back(held);
    if (rc != 0) {
        klog(KLOG_WARN, "bcache", "write: sector %d failed (%d), kept dirty",
             (int)block_lba(dev, t->blk), rc);
        write_failed_mark(dev, t);
        vfs_device_failed(dev, block_lba(dev, t->blk), rc);
        return rc;
    }
    count_written(dev, &t, 1, flags);
    if (!hidden) {
        slot_note(dev, t->blk, s, carried, mark);
    }
    return 0;
}

/* What `slot_held` answers when it has let `t` go for a wait on the buffer
 * it gives, after which the caller looks again. */
#define SLOT_AGAIN 2

/**
 * Write, each after what it waits for and without the disk's flush, the
 * blocks that must reach the device before the held `t`'s write in part
 * for `keep`, whose owners `s` gives (`slot_way`), with the request flags
 * `way`. A block another process holds lets `t` go and is given in
 * `turns->met` for the caller's wait, since its holder may wait for `t`, and
 * the way grows no longer than the caller's `turns` let it (`way_turns`).
 * `wb_lock` is held.
 *
 * @return 0 with none left, `t` still held; SLOT_AGAIN after letting `t`
 *         go for a wait; or -errno, `t` still held.
 */
static int slot_clear(struct bbuf *t, uint64_t keep, const struct slot_shape *s, uint32_t way,
                      struct sync_turns *turns)
{
    struct buffer_wait *busy = &turns->met;
    struct sync_scope one;
    uint64_t end;
    struct bbuf *d;
    int rc;

    while ((d = slot_way(t, keep, s->first, s->count)) != 0) {
        uint32_t lf = cache_lock();
        int holder = d->holder;

        if (holder != -1 && holder != caller_pid()) {
            uint64_t cpus = 0;

            unhold_wake(t, &cpus);
            met_note(d, busy);
            cache_unlock(lf);
            sched_kick_cpus(cpus);
            return SLOT_AGAIN;
        }
        cache_unlock(lf);
        if (holder != -1) {
            return -EIO;
        }
        busy->buf = 0;
        busy->releases = 0;
        k_memset(&one, 0, sizeof(one));
        one.owner = d->owner;
        if (way_grown(turns, d)) {
            way_turns(turns, slot_before(t, keep, s->first, s->count), d);
        }
        rc = follows(d) || !d->owner ? write_one_met(d, way, busy, 0)
                                     : write_run_met(d, &end, way, &one, busy, 0);
        if (rc == 1) {
            let_go(t);
            return SLOT_AGAIN;
        }
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

/**
 * Write the held, dirty `t` in part for `keep` (`bcache_sync_slot`), with
 * `page` for the device's bytes, and let it go. What the part's write needs
 * goes first (`slot_clear`). `t` is held from the first look until the
 * write ends, so that nothing is stored in it meanwhile and what it waits
 * for cannot grow. `wb_lock` is held.
 *
 * @return 0 with the part written, or `t` written whole; 1 with nothing
 *         written, when `t` cannot be written so; SLOT_AGAIN after letting
 *         `t` go for a wait; or the -errno of a failed write.
 */
static int slot_held(struct bbuf *t, uint64_t keep, uint8_t *page, struct sync_turns *turns)
{
    block_device_t *dev = t->dev;
    uint32_t way = unflushed_flags(dev), carried;
    struct slot_shape s;
    uint64_t count = 0, seen;
    int rc, held;

    s.size = dev->sync_slot;
    if (t->older || !block_last(t) || !dev->sync_owners ||
        !dev->sync_owners(dev->sync_last_arg, t->blk, &s.first, &count) || count > SLOT_MOST ||
        count * s.size > t->bytes || keep < s.first || keep - s.first >= count) {
        let_go(t);
        return 1;
    }
    s.count = (uint32_t)count;
    if (slot_met(dev, t->blk, keep, t->touched)) {
        let_go(t);
        return 0;
    }
    rc = slot_clear(t, keep, &s, way, turns);
    if (rc == SLOT_AGAIN) {
        return rc;
    }
    if (rc == 0) {
        held = wb_out();
        rc = device_read(dev, block_lba(dev, t->blk), t->bytes / BLOCK_SECTOR_SIZE, page);
        wb_back(held);
        if (rc != 0) {
            let_go(t);
            return 1;
        }
        seen = marks;
        if (slot_build(t, keep, page, &s, &carried) == 0 && !way_to(t)) {
            rc = order_flush(dev, &t, 1);
            if (rc == 0) {
                rc = write_buffer_flags(t, t->order == BCACHE_ORDER_FIRST ? 0 : way);
            }
        } else {
            rc = slot_flush_due(dev, t, keep) ? cache_flush(dev) : 0;
            if (rc == 0) {
                rc = slot_put(t, page, way, &s, carried, seen);
            }
        }
    }
    let_go(t);
    return rc;
}

/** `bcache_sync_slot` under `wb_lock`. A block another process holds, `blk` or
 * one that must go before it, is waited for in turn (`turns_wait`): `blk` until
 * its readers have gone too, as `try_hold` asks. */
static int slot_write(block_device_t *dev, uint64_t blk, uint64_t keep)
{
    struct sync_turns turns;
    uint8_t *page;
    int rc;

    if (dev->flags & BLOCK_WRITES_HALTED) {
        return -EIO;
    }
    if (!dev->sync_slot || dev->journal_wrote) {
        return 1;
    }
    page = kalloc_pages_try(1, 0);
    if (!page) {
        return 1;
    }
    turns_init(&turns);
    for (;;) {
        uint32_t lf = cache_lock();
        struct bbuf *t = index_find(dev, blk);

        if (!t || !t->dirty) {
            cache_unlock(lf);
            rc = 0;
            break;
        }
        if ((barred(t) && t->holder != caller_pid()) || turns_due(&turns, t)) {
            met_note(t, &turns.met);
            cache_unlock(lf);
            turns_wait(&turns, blk, 1);
            continue;
        }
        cache_unlock(lf);
        check_sync_holds(t, dev);
        if (!try_hold(t)) {
            continue;
        }
        rc = slot_held(t, keep, page, &turns);
        if (rc != SLOT_AGAIN) {
            break;
        }
        turns_wait(&turns, blk, 0);
    }
    turns_end(&turns);
    kfree_pages(page, 1);
    return rc;
}

int bcache_sync_slot(block_device_t *dev, uint64_t blk, uint64_t owner)
{
    int rc;

    wb_take();
    rc = slot_write(dev, blk, owner);
    wb_give();
    return rc;
}

/* Set under both locks, as `bcache_sync_last` sets the others. */
void bcache_sync_slots(block_device_t *dev, uint32_t bytes)
{
    uint32_t flags;

    if (bytes != 0 && (bytes < BCACHE_SLOT_LEAST || block_whole(dev) % bytes != 0)) {
        bytes = 0;
    }
    wb_take();
    flags = cache_lock();
    dev->sync_slot = bytes;
    cache_unlock(flags);
    wb_give();
}

/**
 * Write in part (`slot_write`), for its owner, a block written last that
 * the dirty `b` waits for by an order on an owner's part not met
 * (`bcache_order_slot`): the first such of `b`'s waits from `*from` on.
 *
 * The try sleeps with `wb_lock` let go, even one that writes nothing, and
 * the device may go meanwhile, which empties `b`. So the caller looks at `b`
 * again after each. The caller's `turns` end before a try, which asks for turns
 * of its own. `wb_lock` is held, and no buffer.
 *
 * @return 0 when `b` keeps no such wait, with no sleep; 1 after a try, with
 *         `*from` 0 when the wait is met, or else past the wait whose block
 *         cannot be written so; or the -errno of a failed write.
 */
static int slot_waits(const struct bbuf *b, uint32_t *from, struct sync_turns *turns)
{
    uint32_t i;

    for (i = *from; b->waits && i < b->waits->n; i++) {
        struct bcache_wait w = b->waits->w[i];
        struct bbuf *v = w.owner ? wait_way(&w) : 0;
        int rc;

        if (!v || v != w.t || !block_last(v)) {
            continue;
        }
        turns_end(turns);
        rc = slot_write(w.dev, w.blk, w.owner);
        *from = rc > 0 ? i + 1 : 0;
        return rc < 0 ? rc : 1;
    }
    return 0;
}

/* The most writes in part one write of a block makes for the orders it
 * keeps on owners' parts (`slot_waits`) before it waits for the whole
 * blocks instead: a store that goes on meanwhile cannot keep it. */
#define SLOT_TRIES 8

/* A block that waits is held while what it waits for is written
 * (`write_follower`), so a steady writer cannot keep the call: what the
 * block waits for stops growing. Another holder, of the block or of one it
 * waits for, is waited for in turn (`turns_wait`), and the call looks again. A
 * `quiet` call writes a `first` without the disk's flush too. An order on
 * an owner's part of a block is met first by a write of that block in part
 * (`slot_waits`), so that a directory's block whose new name waits for
 * an inode does not wait for the blocks its table block's other inodes
 * name. */
static int sync_block(block_device_t *dev, uint64_t blk, int quiet)
{
    struct sync_turns turns;
    int rc = 1, parts = 0;
    uint32_t from = 0;

    wb_take();
    turns_init(&turns);
    while (rc > 0) {
        uint32_t flags = cache_lock();
        struct bbuf *b = index_find(dev, blk);

        if (!b || !b->dirty) {
            cache_unlock(flags);
            rc = 0;
            break;
        }
        turns.met.buf = 0;
        if ((b->holder != -1 && b->holder != caller_pid()) || turns_due(&turns, b)) {
            met_note(b, &turns.met);
            cache_unlock(flags);
            turns_wait(&turns, blk, 0);
            continue;
        }
        cache_unlock(flags);
        check_sync_holds(b, dev);
        if (parts < SLOT_TRIES && (rc = slot_waits(b, &from, &turns)) != 0) {
            parts += from == 0;
            continue;
        }
        rc = write_one_met(b, quiet || b->order != BCACHE_ORDER_FIRST ? unflushed_flags(dev) : 0,
                           &turns.met, &turns);
        if (rc == 1) {
            turns_wait(&turns, blk, 0);
        }
    }
    turns_end(&turns);
    wb_give();
    return rc;
}

int bcache_sync_block(block_device_t *dev, uint64_t blk)
{
    return sync_block(dev, blk, 0);
}

int bcache_sync_block_ordered(block_device_t *dev, uint64_t blk)
{
    return sync_block(dev, blk, 1);
}

/** Whether `b` keeps a wait on block `blk` of its device, and every one
 * it keeps there is met (`wait_way`), as all are once the block is written
 * whole; `wb_lock` is held. */
static int waits_on(const struct bbuf *b, uint64_t blk)
{
    uint32_t i;
    int on = 0;

    for (i = 0; b->waits && i < b->waits->n; i++) {
        if (b->waits->w[i].blk != blk) {
            continue;
        }
        if (wait_way(&b->waits->w[i])) {
            return 0;
        }
        on = 1;
    }
    return on;
}

/* A wait is let go only by its buffer's write (`set_clean`), so a dirty
 * buffer that keeps one on `blk` is one ordered after it. One whose wait
 * there is not met, as an order on the part of an inode a write of its
 * table block in part left as the device holds it (`bcache_sync_slot`), is
 * left for a later write: its own write would wait for the whole block. An
 * image's block is written whole, its newer images and the keyed buffer
 * with it. Each round gathers at most BCACHE_WAITING blocks and writes
 * them, and a full round is followed by another. Only a block dirty since
 * before the call began is gathered: each round's writes leave fewer of
 * them, so the rounds end under a steady writer. */
int bcache_sync_waiting(block_device_t *dev, uint64_t blk)
{
    uint64_t found[BCACHE_WAITING];
    const struct dirty_list *lists[2];
    const struct bbuf *b;
    uint64_t start = bcache_marks();
    int n, i, l, rc = 0;

    lists[0] = &firsts;
    lists[1] = &dirties;
    do {
        n = 0;
        wb_take();
        for (l = 0; l < 2; l++) {
            for (b = lists[l]->head; b && n < BCACHE_WAITING; b = b->dirty_next) {
                stat_visits++;
                if (b->dev != dev || b->dirtied > start || !waits_on(b, blk)) {
                    continue;
                }
                i = 0;
                while (i < n && found[i] != b->blk) {
                    i++;
                }
                if (i == n) {
                    found[n++] = b->blk;
                }
            }
        }
        wb_give();
        for (i = 0; rc == 0 && i < n; i++) {
            rc = sync_block(dev, found[i], 0);
        }
    } while (rc == 0 && n == BCACHE_WAITING);
    return rc;
}

/* The walk lets `cache_spin` go every WALK_BATCH buffers (`bufs_next`), as
 * Linux's invalidate goes a batch at a time (mm/truncate.c:509-541).
 * `wb_lock`, held throughout, keeps every buffer's dirty mark; a buffer a
 * reader takes meanwhile is dropped at its release, as one held when the
 * walk reaches it is, a dirty mark its holder makes waits for the walk's
 * end, and a miss for `dev` meanwhile fails its read and empties its
 * buffer. */
void bcache_device_gone(block_device_t *dev)
{
    struct bbuf *b, *reap = 0;
    uint32_t flags, n = 0;

    vfs_device_failed(dev, 0, -EIO);
    wb_take();
    flags = cache_lock();
    dev->flags |= BLOCK_GONE;
    unflushed_drop(dev, ~(uint64_t)0);
    slot_forget(dev);
    for (b = bufs; b; b = bufs_next(b, &n, &flags)) {
        stat_visits++;
        if (b->dev != dev) {
            continue;
        }
        (void)versions_drop(b, &reap);
        set_clean(b);
        sectors_keep(b, 0);
        files_forget(b, WHOLE_BUFFER);
        if (pinned(b) || taken(b)) {
            b->discard = 1;
            continue;
        }
        make_empty(b);
    }
    cache_unlock(flags);
    wb_give();
    buffers_reap(&reap);
}

/* The walk lets `cache_spin` go every WALK_BATCH buffers (`bufs_next`),
 * so the count is of each buffer as the walk reaches it. Those a write holds
 * are the device's own count, since an older image that was being written when
 * the device went is on no chain the walk could come by (`versions_drop`). It
 * is read after the walk, which passes over a buffer whose write began in one
 * of its pauses. */
int bcache_device_holds(block_device_t *dev)
{
    struct bbuf *b;
    uint32_t flags = cache_lock(), n = 0;
    int held = 0;

    for (b = bufs; b; b = bufs_next(b, &n, &flags)) {
        stat_visits++;
        if (b->dev == dev && !b->writing && (b->holder != -1 || b->readers != 0)) {
            held++;
        }
    }
    held += (int)dev->writes_out;
    cache_unlock(flags);
    return held;
}

/** The least recently released dirty buffer the shrink may write and
 * free, or NULL: unwaited for, and one the eviction too could write
 * (`victim_fit`); or the image an unheld dirty buffer waits for, which the
 * eviction could write too, and whose page goes back to the heap once it
 * is written. `cache_spin` is held, taken with `*flags`, and let go every
 * WALK_BATCH buffers (`walk_pause`) and examines at most `scan` buffers;
 * the walk ends where the buffer it
 * goes on from has left the release order meanwhile. `wb_lock` is
 * held. A returned buffer is kept in its waiters until `shrink_written`
 * gives that reference back on every outcome of the write. The dirty buffers of
 * a device that sleeps its caller are passed over, which sets `*theirs`, and go
 * to the tail of the release order, so that the next walk begins behind them,
 * as `victim_find` moves what it passes over. */
static struct bbuf *shrink_dirty(uint32_t *flags, uint32_t scan, int *theirs)
{
    struct first_ask ask = {0, 0};
    struct bbuf *b, *image, *next;
    uint32_t n = 0;
    int fit;

    for (b = lru_head; b && n < scan && n <= nbufs; b = next) {
        if (++n % WALK_BATCH == 0) {
            *flags = walk_pause(b, 0, *flags);
            if (!on_lru(b)) {
                return 0;
            }
        }
        next = b->lru_next;
        stat_visits++;
        if (!b->dirty) {
            continue;
        }
        if (b->dev->flags & BLOCK_CALLER_SYNC) {
            *theirs = 1;
            lru_del(b);
            lru_add_tail(b);
            continue;
        }
        image = 0;
        fit = victim_fit(b, 0, &ask, 0, &image);
        if (image) {
            image->waiters++;
            return image;
        }
        if (!fit || b->waiters > 0) {
            continue;
        }
        b->waiters++;
        return b;
    }
    return 0;
}

/**
 * Drop the reference `shrink_dirty` kept in `b`'s waiters, and, if its
 * write succeeded (`wrote`), free it while still clean, keyed, unheld and
 * unwaited for. The reference keeps its address valid through the write's
 * release and this last look, even while another shrink frees clean
 * buffers. A miss may have reused it meanwhile, so every field is read
 * again under `cache_spin`. An image is freed once retired and let go
 * (`version_done`), written or dropped. Returns 1 when freed. Called
 * without the spinlock.
 */
static int shrink_written(struct bbuf *b, int wrote)
{
    struct bbuf *reap = 0;
    uint32_t flags = cache_lock();
    int done;

    b->waiters--;
    if (b->version) {
        done = version_done(b);
        cache_unlock(flags);
        if (done) {
            version_free(b);
        }
        return done;
    }
    if (!wrote || b->dirty || b->holder != -1 || b->waiters > 0 || !b->dev || b->readers != 0 ||
        pinned(b)) {
        cache_unlock(flags);
        return 0;
    }
    buffer_unlink(b, &reap);
    cache_unlock(flags);
    buffers_reap(&reap);
    return 1;
}

/*
 * Three passes, each a walk of one list: the empties; the release order
 * for the clean buffers, oldest first, in one walk, since freeing a clean
 * buffer does not sleep; and with `can_write` the release order again for
 * the dirty ones, from its head after each write, which sleeps. A buffer a
 * process waits for is left, woken or not, since the waiter has its
 * address; so is one dirtied again or waited for while its write slept.
 * The writing pass has a budget, so a buffer dirtied again as fast as it is
 * written cannot keep the shrink here. A written buffer is freed only if,
 * under `cache_spin` again, it is still keyed, clean and nobody holds it or
 * waits for it (`shrink_written`). The writing pass holds `wb_lock`, which
 * its writes give up; the others need only `cache_spin`.
 *
 * The walks let `cache_spin` go every WALK_BATCH buffers, and the buffers
 * are given back to the heap with it let go (`walk_pause`,
 * `buffers_reap`), as Linux's LRU scan isolates a batch under `lru_lock`
 * and frees it after (mm/vmscan.c:1966-1985, 5729). The walk of the
 * empties goes on from the last buffer it passed over, kept meanwhile,
 * whose link ends the walk once a get took it off the empties; that of the
 * release order ends where the buffer it goes on from left the order.
 */
uint32_t bcache_shrink(uint32_t want, int can_write, uint32_t *written)
{
    uint32_t scanned = 0;
    int same;

    return bcache_scan(want, 0xFFFFFFFFu, can_write, written, &scanned, &same);
}

uint64_t bcache_changes(void)
{
    return stat_ready;
}

/** The walk of the empties for `bcache_scan`: frees empty buffers nobody
 * holds or waits for until `*got` reaches `want` or `*seen` reaches `scan`,
 * adding to both and putting the buffers on `*reap`. `cache_spin` is held,
 * and let go every WALK_BATCH buffers (`walk_pause`); returns the flags it
 * was taken again with. */
static uint32_t scan_empties(uint32_t want, uint32_t scan, uint32_t *got, uint32_t *seen,
                             struct bbuf **reap, uint32_t flags)
{
    struct bbuf **link = &empties;
    struct bbuf *b, *at = 0;
    uint32_t n = 0;

    while (*got < want && *link && *seen < scan) {
        if (++n % WALK_BATCH == 0) {
            flags = walk_pause(at, reap, flags);
            link = at ? &at->empty_next : &empties;
            continue;
        }
        b = *link;
        stat_visits++;
        (*seen)++;
        if (b->holder != -1 || b->waiters > 0) {
            at = b;
            link = &b->empty_next;
            continue;
        }
        *link = b->empty_next;
        b->empty_next = 0;
        nempties--;
        buffer_unlink(b, reap);
        (*got)++;
    }
    return flags;
}

/**
 * The walk of the release order for `bcache_scan`, oldest first: frees
 * clean buffers nobody holds or waits for and no journal keeps, as
 * `scan_empties` frees the empties. It ends where the buffer it goes on from
 * left the order while `cache_spin` was let go. A batch goes on from where the
 * one before it stopped (`scan_from`), and after the youngest from the oldest,
 * looking at no buffer twice, as Linux's scan of a list moves the pages it
 * cannot free out of its way: begun at the oldest each time, the batches met
 * the same run of dirty buffers and never the clean ones behind it. A walk with
 * no limit begins at the oldest and leaves the batches' place alone.
 */
static uint32_t scan_clean(uint32_t want, uint32_t scan, uint32_t *got, uint32_t *seen,
                           struct bbuf **reap, uint32_t flags)
{
    int batch = scan != 0xFFFFFFFFu;
    struct bbuf *b = batch && scan_from ? scan_from : lru_head, *next;
    uint32_t n = 0, most = nbufs - nempties;

    for (; b && *got < want && *seen < scan && n < most; b = next) {
        next = b->lru_next;
        if (batch) {
            scan_from = next;
            next = next ? next : lru_head;
            scan_dry++;
            scan_stuck = b->dirty ? scan_stuck + 1u : 0;
        }
        stat_visits++;
        (*seen)++;
        if (!b->dirty && b->holder == -1 && b->waiters == 0 && b->readers == 0 && !pinned(b)) {
            next = next == b ? 0 : next;
            buffer_unlink(b, reap);
            (*got)++;
            scan_dry = 0;
        }
        if (++n % WALK_BATCH == 0 && next) {
            flags = walk_pause(next, reap, flags);
            if (!on_lru(next)) {
                break;
            }
        }
    }
    return flags;
}

/* `stat_ready` when a pass of reclaim last left dirty buffers to the flushers
 * of their devices (`scan_dirty`). */
static uint64_t theirs_ready;

/** The writing pass of `bcache_scan`: writes the dirty buffers back and
 * frees them until `want` came back, `scan` entries were examined or
 * `budget` writes were made. Returns
 * the buffers freed and adds them to `*written`. Called without
 * `cache_spin`; takes `wb_lock`.
 *
 * A loop device's buffers are left to the device's own flusher, which is asked
 * for them: their write is one of a file, which takes that file's lock and
 * needs memory, and this pass may be all there is to free some. Linux's reclaim
 * writes no file's page at all and wakes the flushers (shrink_folio_list,
 * mm/vmscan.c). The pass counts as one that a short wait helps
 * (`mem_reclaim_busy`) while buffers get clean or are let go: with none since
 * the last pass the writes themselves stand for want of memory, and a program
 * must end. */
static uint32_t scan_dirty(uint32_t want, uint32_t scan, int budget, uint32_t *written)
{
    struct bbuf *b;
    uint32_t got = 0, flags;
    int theirs = 0;
    uint64_t visits, used;

    wb_take();
    flags = cache_lock();
    visits = stat_visits;
    cache_unlock(flags);
    while (got < want && budget-- > 0) {
        flags = cache_lock();
        used = stat_visits - visits;
        if (used >= scan) {
            cache_unlock(flags);
            break;
        }
        b = shrink_dirty(&flags, scan - (uint32_t)used, &theirs);
        cache_unlock(flags);
        if (!b) {
            break;
        }
        if (b->order == BCACHE_ORDER_AFTER && write_firsts(b->dev) != 0) {
            (void)shrink_written(b, 0);
            continue;
        }
        if (shrink_written(b, write_one(b, reclaim_flags(b)) == 0)) {
            (*written)++;
            got++;
        }
    }
    wb_give();
    if (theirs) {
        if (stat_ready != theirs_ready) {
            theirs_ready = stat_ready;
            mem_reclaim_busy();
        }
        if (flusher_want) {
            flusher_want(1);
        }
    }
    return got;
}

/* The walks count each buffer they look at against `scan`, and the writing
 * pass, whose walks `shrink_dirty` makes, adds what they looked at by the
 * visits counted meanwhile; under a budget it makes no more writes than
 * the buffers still wanted. A batch that used up its `scan` leaves the writing
 * pass out, unless the batches have looked at every buffer since the last one
 * they could free (`scan_dry`): then only a write gives one back, and the pass
 * may look at `scan` more. That pass is kswapd's and writes the few buffers it
 * wants. A cache whose clean buffers a shortage has taken holds only dirty
 * ones, under the background threshold and not old enough for the flusher, and
 * gave back a hundred a second, while the programs lost their pages at once and
 * read them again. So a run of SCAN_STUCK dirty buffers, whichever batches met
 * them, asks the flusher for all. */
uint32_t bcache_scan(uint32_t want, uint32_t scan, int can_write, uint32_t *written,
                     uint32_t *scanned, int *same)
{
    struct bbuf *reap = 0;
    uint32_t got = 0, flags, seen = 0, left;
    int budget = (int)nbufs * 2, dry, stuck;
    uint64_t visits;

    flags = cache_lock();
    flags = scan_empties(want, scan, &got, &seen, &reap, flags);
    flags = scan_clean(want, scan, &got, &seen, &reap, flags);
    dry = scan_dry >= nbufs - nempties;
    *same = seen >= nbufs;
    stuck = scan_stuck >= SCAN_STUCK;
    if (stuck) {
        scan_stuck = 0;
    }
    cache_unlock(flags);
    buffers_reap(&reap);
    if (stuck && flusher_want) {
        flusher_want(0);
    }
    *scanned += seen;
    left = seen < scan ? scan - seen : dry ? scan : 0;
    if (!can_write || got >= want || left == 0) {
        return got;
    }
    if (scan != 0xFFFFFFFFu && budget > (int)(want - got)) {
        budget = (int)(want - got);
    }
    visits = stat_visits;
    got += scan_dirty(want - got, left, budget, written);
    *scanned += (uint32_t)(stat_visits - visits);
    return got;
}

/**
 * Count, in `*ready`, the buffers the next misses for `dev` take without a
 * write, as far as `want`: the empties, the room under the limit, and the
 * clean buffers `victim_find` reaches first. Returns the first dirty buffer
 * in the way, which a miss would write, or the image one of them waits for
 * (`victim_fit`), or NULL when `want` were found or
 * the release order has ended. The empties are their count, `nempties`,
 * and no walk. `cache_spin` is let go every WALK_BATCH buffers of the
 * release order (`walk_pause`), and the walk ends where the buffer it goes
 * on from has left the order meanwhile. The caller holds `wb_lock`.
 */
static struct bbuf *reserve_walk(block_device_t *dev, uint32_t want, uint32_t *ready)
{
    struct first_ask ask = {0, 0};
    uint32_t limit = bcache_limit(), flags = cache_lock();
    uint32_t have = nbufs < limit ? limit - nbufs : 0, n = 0;
    struct bbuf *b, *image;

    if (have > want) {
        have = want;
    }
    have += nempties < want - have ? nempties : want - have;
    for (b = lru_head; b && have < want; b = b->lru_next) {
        if (++n % WALK_BATCH == 0) {
            flags = walk_pause(b, 0, flags);
            if (!on_lru(b)) {
                break;
            }
        }
        stat_visits++;
        image = 0;
        if (!victim_fit(b, dev, &ask, 0, &image)) {
            if (image) {
                *ready = have;
                cache_unlock(flags);
                return image;
            }
            continue;
        }
        if (b->dirty) {
            *ready = have;
            cache_unlock(flags);
            return b;
        }
        have++;
    }
    *ready = have;
    cache_unlock(flags);
    return 0;
}

/* The budget stops a buffer dirtied again as fast as it is written from
 * keeping the caller here, as it does in the shrink. The walk starts over
 * after each write, which sleeps. A run takes the victim's dirty neighbours
 * too, which saves a request when the walk reaches them, but none a miss
 * could not write; an image, on no list, is written alone. */
uint32_t bcache_reserve(block_device_t *dev, uint32_t n)
{
    uint32_t limit = bcache_limit();
    uint32_t want = n < limit ? n : limit;
    uint32_t ready = 0;
    int budget = (int)want * 2;
    const struct sync_scope reclaim = {0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0};

    wb_take();
    for (;;) {
        struct bbuf *b = reserve_walk(dev, want, &ready);
        uint64_t last;
        int rc;

        if (!b || budget-- <= 0) {
            break;
        }
        if (b->order == BCACHE_ORDER_AFTER) {
            rc = write_firsts(b->dev);
            if (rc < 0) {
                break;
            }
            if (rc > 0) {
                continue;
            }
        }
        if (b->version) {
            rc = write_one(b, reclaim_flags(b));
        } else {
            rc = write_run(b, &last, b->order == BCACHE_ORDER_FIRST ? 0 : unflushed_flags(b->dev),
                           &reclaim);
        }
        if (rc < 0) {
            break;
        }
    }
    wb_give();
    return ready;
}

/** Wait for the end of every write of a buffer of `dev`, or of an image of
 * one, that is on its way: a reclaim writes a block with no use of the mount,
 * and may still wait for a request. A write is chosen under `wb_lock`, which is
 * held at the return, so none begins after the last look. `wb_lock` is held,
 * and given up for each wait. */
static void writes_wait(block_device_t *dev)
{
    uint32_t flags = cache_lock(), n = 0;
    struct bbuf *b = bufs;

    while (b) {
        struct bbuf *v = b->dev == dev ? b : 0;

        stat_visits++;
        while (v && !v->writing) {
            v = v->older;
        }
        if (v) {
            wait_unheld(v, flags);
            flags = cache_lock();
            n = 0;
            b = bufs;
        } else {
            b = bufs_next(b, &n, &flags);
        }
    }
    cache_unlock(flags);
}

/* The walk of `bcache_device_gone` without the device's loss, once no write
 * is on its way (`writes_wait`): it lets `cache_spin` go every WALK_BATCH
 * buffers (`bufs_next`), and `wb_lock`, held throughout, keeps every dirty
 * mark, so a mark a holder makes waits for the walk's end and the buffer is
 * then dropped at its release. The failed-write mark is cleared under
 * `cache_spin`, as `bcache_invalidate` clears it. */
int bcache_drop(block_device_t *dev)
{
    struct bbuf *b, *reap = 0;
    uint32_t flags, n = 0;
    int dropped = 0;

    wb_take();
    writes_wait(dev);
    flags = cache_lock();
    slot_forget(dev);
    for (b = bufs; b; b = bufs_next(b, &n, &flags)) {
        stat_visits++;
        if (b->dev != dev) {
            continue;
        }
        dropped += versions_drop(b, &reap);
        if (b->dirty || b->kept || b->refused) {
            dropped++;
            set_clean(b);
            sectors_keep(b, 0);
            files_forget(b, WHOLE_BUFFER);
        }
        if (pinned(b) || taken(b)) {
            b->discard = 1;
            continue;
        }
        make_empty(b);
    }
    dev->flags &= ~(BLOCK_WRITE_FAILED | BLOCK_WRITES_HALTED);
    dev->cache_halved = 0;
    cache_unlock(flags);
    wb_give();
    buffers_reap(&reap);
    return dropped;
}

/* Two walks of every buffer, the first to find one held or dirty and the
 * second to drop them, each letting `cache_spin` go every WALK_BATCH
 * buffers (`bufs_next`), as Linux's invalidate goes a batch at a time with
 * a `cond_resched` between (mm/truncate.c:509-541). A buffer of `dev` a
 * process takes while the second walk has let the lock go is dropped at
 * its release, as at a device's loss, and one dirtied meanwhile is left
 * for its write. The callers have stopped every use of `dev` before: a loop
 * device's detach, and a disk whose partition table is set or read again
 * (`disk_scan`). A write that is still out keeps `dev`, whatever the walk
 * finds: it may hold an older image that the device's loss took off its chain.
 * The failed-write mark is cleared under `cache_spin`, as every change of it is
 * made. */
int bcache_invalidate(block_device_t *dev)
{
    struct bbuf *b;
    uint32_t flags = cache_lock(), n = 0;

    if (dev->writes_out != 0) {
        cache_unlock(flags);
        return -EBUSY;
    }
    for (b = bufs; b; b = bufs_next(b, &n, &flags)) {
        stat_visits++;
        if (b->dev == dev && (b->holder != -1 || b->readers != 0 || b->dirty || pinned(b))) {
            cache_unlock(flags);
            return -EBUSY;
        }
    }
    for (b = bufs; b; b = bufs_next(b, &n, &flags)) {
        stat_visits++;
        if (b->dev != dev) {
            continue;
        }
        if (taken(b)) {
            b->discard = 1;
        } else if (!b->dirty && !pinned(b)) {
            make_empty(b);
        }
    }
    dev->flags &= ~(BLOCK_WRITE_FAILED | BLOCK_WRITES_HALTED);
    dev->cache_halved = 0;
    cache_unlock(flags);
    return 0;
}

/* No buffer of `dev` is left when the size changes: one that a race left keyed
 * would answer for a block of the new size with another's bytes. */
int bcache_set_block(block_device_t *dev, uint32_t bytes)
{
    uint32_t flags, halved = 0, n = 0;
    struct bbuf *b;
    int rc;

    while (halved < 2 && BCACHE_BLOCK_BYTES >> halved != bytes) {
        halved++;
    }
    if (BCACHE_BLOCK_BYTES >> halved != bytes) {
        return -EINVAL;
    }
    rc = bcache_invalidate(dev);
    if (rc != 0) {
        return rc;
    }
    flags = cache_lock();
    for (b = bufs; b; b = bufs_next(b, &n, &flags)) {
        stat_visits++;
        if (b->dev == dev) {
            cache_unlock(flags);
            return -EBUSY;
        }
    }
    dev->cache_halved = halved;
    cache_unlock(flags);
    return 0;
}
