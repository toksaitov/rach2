/*
 * rmap.c: the reverse map of user entries to frames, as rmap.h says.
 */

#include "rmap.h"

#include "kheap.h"
#include "lru.h"
#include "mm.h"
#include "paging.h"
#include "swap.h"
#include "../klog.h"
#include "../lib/kirq.h"
#include "../lib/lockdep.h"
#include "../lib/spinlock.h"
#include "../proc/process.h"
#include "../proc/smp.h"

/* The locks of the chains, each for runs of RMAP_LOCK_RUN frames, those
 * whose first records lie in one cache line, so that faults on different
 * frames seldom wait for each other: a processor's free frames come from the
 * pool in runs (`struct frame_list`, paging.c), and the locks of its frames
 * are then in its own cache. A chain's lock is taken after the page-table
 * lock and before the locks of the page lists' batches; a walk takes the lock
 * of the table of spaces by directory under it (`mm_dir_call`) and a
 * page-table lock only by a try. */
#define RMAP_LOCKS    512u
#define RMAP_LOCK_RUN 16u

/* The pages of one block of records the pool takes from the heap. */
#define RMAP_BLOCK_PAGES 4u

/* The records the pool may make, for each frame: a library mapped by many
 * processes has many records, and anonymous memory one. Past it a mapping
 * is lost. */
#define RMAP_PER_FRAME 4u

/* One mapping: the entry of `dir` at `va`. */
struct rmap_rec {
    struct page_dir *dir;
    uintptr_t va;  /* page-aligned */
    uint32_t next; /* the next record of the chain or of its block's free list, 0 for none */
};

/* The free records a processor keeps by itself, and how many it takes from
 * the pool or gives back at once. */
#define RMAP_CACHE 64u
#define RMAP_MOVE  32u

/* The records of one block. */
#define RMAP_PER_BLOCK ((uint32_t)(RMAP_BLOCK_PAGES * PAGE_SIZE / sizeof(struct rmap_rec)))

/*
 * A place for a block of records, a slab of the pool. Record i, from 1, is the
 * ((i - 1) % RMAP_PER_BLOCK)th of the block in place (i - 1) / RMAP_PER_BLOCK.
 * A block with a record to give is on the pool's partial list, which gives
 * from its first, and a block whose last record in use is given back goes back
 * to the heap at once. Linux's SLUB gives an empty slab of anon_vma or
 * anon_vma_chain objects back to the page allocator once its node has
 * min_partial partial slabs besides (`__slab_free`, mm/slub.c); here the heap
 * keeps the block's run mapped, with its frames, for its next request of as
 * many pages (kheap.c, `lazy`), which serves as those slabs do, and
 * MemAvailable counts it there.
 */
struct rmap_block {
    struct rmap_rec *recs; /* the block's records, NULL when the place is free */
    uint32_t free;         /* a record given back to the block, 0 for none */
    uint32_t fresh;        /* the records given out since the block was taken, from its first */
    uint32_t used;         /* its records in use */
    uint32_t next;         /* the place + 1 of the next block on the partial list, 0 for none */
    uint32_t prev;         /* and of the one before it */
};

/* Each frame's first record, 0 for none; and its mappings with no record,
 * at most 255, which then stays. Both under the frame's chain lock. */
static uint32_t *_heads;
static uint8_t *_lost;
static size_t _frame_count;

/* The places of the blocks, `_block_most` of them. `recs` of a place is read
 * without the pool's lock by a holder of a record of its block, which was
 * published before the record and stays until the record is given back;
 * the rest is the pool's lock's. Every place below `_place_low` holds a
 * block. */
static struct rmap_block *_blocks;
static uint32_t _block_count; /* the blocks taken */
static uint32_t _block_most;
static uint32_t _place_low;
static uint32_t _partial; /* the place + 1 of the first block with a record to give */
static size_t _in_use;    /* the records given out, the processors' free ones among them */
static uint64_t _lost_total;
static uint64_t _stale_total;

/* Each in 64 bytes of its own, a cache line, so that two processors at
 * different chains do not wait for one line. */
struct chain_lock {
    struct spinlock lock;
    char rest[64u - sizeof(struct spinlock) % 64u];
};

static struct chain_lock _locks[RMAP_LOCKS];
/* The pool's lock: the blocks, their lists and the counts. Taken last. */
static struct spinlock pool_lock = SPINLOCK_INIT_NAMED("rmap_pool_lock");

/* Each processor's free records, the array_cache of Linux's slab or the
 * sheaf of its SLUB, so that a fault and an unmap take `pool_lock` once for
 * RMAP_MOVE records. To the pool they are in use, and their blocks stay.
 * `lock` is taken with interrupts off, by its processor and by whoever
 * empties the caches of all (`rmap_drain`), and before `pool_lock`. */
struct rec_cache {
    struct spinlock lock;
    uint32_t count;
    uint32_t rec[RMAP_CACHE]; /* the last given back last */
    char rest[64];            /* no line of the next one's */
};
static struct rec_cache _caches[NR_CPUS];

/** The chain lock of frame number `frame`. */
static struct spinlock *chain_lock(size_t frame)
{
    return &_locks[frame / RMAP_LOCK_RUN % RMAP_LOCKS].lock;
}

/** Take the chain lock of `frame` in place of `*held`, the one the caller
 * holds or NULL, unless it is the same: a run of frames that lie together
 * takes one lock. Interrupts are off. */
static void chain_relock(struct spinlock **held, size_t frame)
{
    struct spinlock *lock = chain_lock(frame);

    if (lock != *held) {
        if (*held) {
            spin_unlock(*held);
        }
        spin_lock(lock);
        *held = lock;
    }
}

/** Record number `i`, from 1. */
static struct rmap_rec *rec_at(uint32_t i)
{
    return &_blocks[(i - 1u) / RMAP_PER_BLOCK].recs[(i - 1u) % RMAP_PER_BLOCK];
}

void rmap_init(size_t frames)
{
    uint32_t head_pages = (uint32_t)((frames * sizeof(uint32_t) + PAGE_SIZE - 1) / PAGE_SIZE);
    uint32_t lost_pages = (uint32_t)((frames + PAGE_SIZE - 1) / PAGE_SIZE);
    uint32_t block_pages;
    uint32_t *heads;
    uint8_t *lost;
    struct rmap_block *blocks;
    size_t most;
    uint32_t i;

    most = frames * RMAP_PER_FRAME / RMAP_PER_BLOCK + 16u;
    if (most > 0xFFFFFFFFu / RMAP_PER_BLOCK - 1u) {
        most = 0xFFFFFFFFu / RMAP_PER_BLOCK - 1u;
    }
    block_pages = (uint32_t)((most * sizeof(*blocks) + PAGE_SIZE - 1) / PAGE_SIZE);
    heads = kalloc_pages(head_pages, NULL);
    lost = kalloc_pages(lost_pages, NULL);
    blocks = kalloc_pages(block_pages, NULL);
    if (!heads || !lost || !blocks) {
        if (heads) {
            kfree_pages(heads, head_pages);
        }
        if (lost) {
            kfree_pages(lost, lost_pages);
        }
        if (blocks) {
            kfree_pages(blocks, block_pages);
        }
        klog(KLOG_WARN, "rmap", "off: no room in the heap for %lu frames", (unsigned long)frames);
        return;
    }
    k_memset(heads, 0, (size_t)head_pages * PAGE_SIZE);
    k_memset(lost, 0, (size_t)lost_pages * PAGE_SIZE);
    k_memset(blocks, 0, (size_t)block_pages * PAGE_SIZE);
    for (i = 0; i < RMAP_LOCKS; i++) {
        spin_lock_init(&_locks[i].lock, "rmap_chain_lock");
    }
    for (i = 0; i < NR_CPUS; i++) {
        spin_lock_init(&_caches[i].lock, "rmap_cache");
    }
    _blocks = blocks;
    _block_most = (uint32_t)most;
    _place_low = 0;
    _lost = lost;
    _frame_count = frames;
    _heads = heads; /* last: the hooks look at it */
    klog(KLOG_INFO, "rmap", "ready: %lu frames, up to %lu records", (unsigned long)frames,
         (unsigned long)most * RMAP_PER_BLOCK);
}

int rmap_ready(void)
{
    return _heads != NULL;
}

/** Put the block in place `place` first on the partial list; the pool's
 * lock is held. */
static void partial_push(uint32_t place)
{
    struct rmap_block *b = &_blocks[place];

    b->prev = 0;
    b->next = _partial;
    if (_partial) {
        _blocks[_partial - 1u].prev = place + 1u;
    }
    _partial = place + 1u;
}

/** Take the block in place `place` off the partial list; the pool's lock
 * is held. */
static void partial_drop(uint32_t place)
{
    struct rmap_block *b = &_blocks[place];

    if (b->prev) {
        _blocks[b->prev - 1u].next = b->next;
    } else {
        _partial = b->next;
    }
    if (b->next) {
        _blocks[b->next - 1u].prev = b->prev;
    }
    b->next = 0;
    b->prev = 0;
}

/**
 * Add a block to the pool, with no lock held across the heap's call: 1 when
 * a block has a record to give after, 0 when the pool is at its most or the
 * heap has no room. A block another processor added meanwhile is used and
 * this one given back, so that no block waits empty.
 */
static int pool_grow(void)
{
    struct rmap_rec *recs;
    uint32_t flags, place;
    int ok;

    flags = spin_lock_irqsave(&pool_lock);
    if (_partial || _block_count >= _block_most) {
        ok = _partial != 0;
        spin_unlock_irqrestore(&pool_lock, flags);
        return ok;
    }
    spin_unlock_irqrestore(&pool_lock, flags);
    recs = kalloc_pages_try(RMAP_BLOCK_PAGES, NULL);
    if (!recs) {
        return 0;
    }
    flags = spin_lock_irqsave(&pool_lock);
    if (_partial || _block_count >= _block_most) {
        ok = _partial != 0;
        spin_unlock_irqrestore(&pool_lock, flags);
        kfree_pages(recs, RMAP_BLOCK_PAGES);
        return ok;
    }
    /* A place is free, since fewer blocks than places are taken, and none
     * below `_place_low`. */
    for (place = _place_low; _blocks[place].recs; place++) {
    }
    _place_low = place + 1u;
    _blocks[place].recs = recs;
    _blocks[place].free = 0;
    _blocks[place].fresh = 0;
    _blocks[place].used = 0;
    _block_count++;
    partial_push(place);
    spin_unlock_irqrestore(&pool_lock, flags);
    return 1;
}

/** Take a record from the first block of the partial list, which is not
 * empty; the pool's lock is held. */
static uint32_t rec_take(void)
{
    uint32_t place = _partial - 1u, i;
    struct rmap_block *b = &_blocks[place];

    if (b->free) {
        i = b->free;
        b->free = rec_at(i)->next;
    } else {
        i = place * RMAP_PER_BLOCK + b->fresh + 1u;
        b->fresh++;
    }
    b->used++;
    if (!b->free && b->fresh == RMAP_PER_BLOCK) {
        partial_drop(place);
    }
    _in_use++;
    return i;
}

/** Take `n` free records, at most RMAP_RUN, into `rec`: from the running
 * processor's cache, which is filled from the pool when it has fewer.
 * Returns how many could be had, the first of `rec`. Before it gives up it
 * empties the caches of all processors, and looks once more when they had
 * none, since another processor may have emptied them just before. */
static uint32_t recs_alloc(uint32_t *rec, uint32_t n)
{
    struct rec_cache *c;
    uint32_t flags, got = 0;
    int last = 0;

    for (;;) {
        flags = kirq_save();
        c = &_caches[arch_cpu_id()];
        spin_lock(&c->lock);
        if (c->count < n - got) {
            spin_lock(&pool_lock);
            while (c->count < RMAP_MOVE && _partial) {
                c->rec[c->count++] = rec_take();
            }
            spin_unlock(&pool_lock);
        }
        while (got < n && c->count != 0) {
            rec[got++] = c->rec[--c->count];
        }
        spin_unlock(&c->lock);
        kirq_restore(flags);
        if (got == n || (!pool_grow() && rmap_drain() == 0 && last++)) {
            return got;
        }
    }
}

/** Give record `i` back to the pool, whose lock is held: the records of its
 * block when it was the block's last in use, which the caller gives back to
 * the heap (`block_free`) with no lock held, or NULL. */
static struct rmap_rec *rec_put(uint32_t i)
{
    uint32_t place = (i - 1u) / RMAP_PER_BLOCK;
    struct rmap_block *b = &_blocks[place];
    struct rmap_rec *gone = NULL;
    int full = !b->free && b->fresh == RMAP_PER_BLOCK;

    rec_at(i)->dir = NULL;
    rec_at(i)->next = b->free;
    b->free = i;
    b->used--;
    _in_use--;
    if (b->used == 0) {
        if (!full) {
            partial_drop(place);
        }
        gone = b->recs;
        b->recs = NULL;
        _block_count--;
        if (place < _place_low) {
            _place_low = place;
        }
    } else if (full) {
        partial_push(place);
    }
    return gone;
}

/** Give the records of a block `rec_put` let go back to the heap. */
static void block_free(struct rmap_rec *recs)
{
    if (recs) {
        kfree_pages(recs, RMAP_BLOCK_PAGES);
    }
}

/** Give the `n` records that lay longest in the cache `c`, at most
 * RMAP_CACHE, back to the pool: `gone[i]` is a block to give to the heap
 * once no lock is held (`block_free`), or NULL. The cache's lock is held. */
static void cache_give(struct rec_cache *c, uint32_t n, struct rmap_rec **gone)
{
    uint32_t i;

    spin_lock(&pool_lock);
    for (i = 0; i < n; i++) {
        gone[i] = rec_put(c->rec[i]);
    }
    spin_unlock(&pool_lock);
    c->count -= n;
    k_memmove(c->rec, c->rec + n, c->count * sizeof(c->rec[0]));
}

/** Give the `n` records `rec`, at most RMAP_RUN, back to the running
 * processor's cache, which gives RMAP_MOVE to the pool when it has no room
 * for them, and the blocks that leaves empty to the heap. No chain lock is
 * held. */
static void recs_free(const uint32_t *rec, uint32_t n)
{
    struct rmap_rec *gone[RMAP_MOVE];
    struct rec_cache *c;
    uint32_t i, flags, given = 0;

    if (n == 0) {
        return;
    }
    flags = kirq_save();
    c = &_caches[arch_cpu_id()];
    spin_lock(&c->lock);
    if (c->count + n > RMAP_CACHE) {
        given = RMAP_MOVE;
        cache_give(c, given, gone);
    }
    for (i = 0; i < n; i++) {
        c->rec[c->count++] = rec[i];
    }
    spin_unlock(&c->lock);
    kirq_restore(flags);
    for (i = 0; i < given; i++) {
        block_free(gone[i]);
    }
}

uint32_t rmap_drain(void)
{
    struct rmap_rec *gone[RMAP_MOVE];
    uint32_t cpu, i, n, flags, given = 0;

    for (cpu = 0; cpu < NR_CPUS; cpu++) {
        struct rec_cache *c = &_caches[cpu];

        while (*(const volatile uint32_t *)&c->count != 0) {
            flags = spin_lock_irqsave(&c->lock);
            n = c->count < RMAP_MOVE ? c->count : RMAP_MOVE;
            cache_give(c, n, gone);
            spin_unlock_irqrestore(&c->lock, flags);
            for (i = 0; i < n; i++) {
                block_free(gone[i]);
            }
            given += n;
        }
    }
    return given;
}

/** The frame number of `phys` when the map keeps its chain, or
 * `_frame_count`. */
static size_t frame_of(uintptr_t phys)
{
    size_t frame = phys / PAGE_SIZE;

    return _heads && frame < _frame_count ? frame : _frame_count;
}

/** Put record `i`, or a lost mapping when it is 0, for the entry of `dir`
 * at `va` on the chain of `frame`, whose lock is held; 1 when it is the
 * frame's first mapping. */
static int chain_add(size_t frame, struct page_dir *dir, uintptr_t va, uint32_t i)
{
    int first = _heads[frame] == 0 && _lost[frame] == 0;

    if (i) {
        struct rmap_rec *r = rec_at(i);

        r->dir = dir;
        r->va = va & ~(uintptr_t)(PAGE_SIZE - 1);
        r->next = _heads[frame];
        _heads[frame] = i;
    } else if (_lost[frame] < 0xFFu) {
        _lost[frame]++;
    }
    return first;
}

/** Count `n` mappings that got no record. */
static void lost_count(uint32_t n)
{
    uint32_t flags;

    if (n) {
        flags = spin_lock_irqsave(&pool_lock);
        _lost_total += n;
        spin_unlock_irqrestore(&pool_lock, flags);
    }
}

void rmap_add(struct page_dir *dir, uintptr_t va, uintptr_t phys, int list)
{
    size_t frame = frame_of(phys);
    uint32_t i = 0, flags;
    int first;

    if (frame >= _frame_count) {
        return;
    }
    (void)recs_alloc(&i, 1);
    flags = spin_lock_irqsave(chain_lock(frame));
    first = chain_add(frame, dir, va, i);
    spin_unlock_irqrestore(chain_lock(frame), flags);
    if (first) {
        lru_add(phys, list);
    }
    lost_count(i == 0);
}

void rmap_add_run(struct page_dir *dir, const struct rmap_new *m, uint32_t n)
{
    uint32_t rec[RMAP_RUN];
    uintptr_t first[2][RMAP_RUN]; /* the frames that join each list */
    uint32_t firsts[2] = {0, 0};
    struct spinlock *held = NULL;
    uint32_t got, i, flags;

    if (!_heads || n == 0) {
        return;
    }
    got = recs_alloc(rec, n);
    flags = kirq_save();
    for (i = 0; i < n; i++) {
        size_t frame = frame_of(m[i].phys);
        int file = m[i].list == RMAP_FILE;

        chain_relock(&held, frame);
        if (chain_add(frame, dir, m[i].va, i < got ? rec[i] : 0)) {
            first[file][firsts[file]++] = m[i].phys;
        }
    }
    spin_unlock(held);
    kirq_restore(flags);
    lru_add_run(first[0], firsts[0], RMAP_ANON);
    lru_add_run(first[1], firsts[1], RMAP_FILE);
    lost_count(n - got);
}

/** The link that names the record of `dir` at `va` in `frame`'s chain, or
 * NULL; the chain lock is held. */
static uint32_t *chain_find(size_t frame, const struct page_dir *dir, uintptr_t va)
{
    uint32_t *link = &_heads[frame];

    va &= ~(uintptr_t)(PAGE_SIZE - 1);
    while (*link) {
        const struct rmap_rec *r = rec_at(*link);

        if (r->dir == dir && r->va == va) {
            return link;
        }
        link = &rec_at(*link)->next;
    }
    return NULL;
}

int rmap_mapped(uintptr_t phys)
{
    size_t frame = frame_of(phys);

    return frame < _frame_count && (*(const volatile uint32_t *)&_heads[frame] != 0 ||
                                    *(const volatile uint8_t *)&_lost[frame] != 0);
}

/** Unlink the record of the entry of `dir` at `va` from the chain of
 * `frame`, whose lock is held, or count one lost mapping of it less, and
 * set `*rec` to the record, which the caller gives back (`recs_free`), or 0
 * for none. Returns 1 when that was the frame's last mapping and it is on a
 * page list, which the caller takes it off once the lock is let go
 * (`lru_del_run`). */
static int chain_drop(const struct page_dir *dir, uintptr_t va, size_t frame, uint32_t *rec)
{
    uint32_t *link = chain_find(frame, dir, va);
    uintptr_t phys = (uintptr_t)frame * PAGE_SIZE;
    int on_list = 0;

    *rec = 0;
    if (link) {
        *rec = *link;
        *link = rec_at(*rec)->next;
    } else if (_lost[frame] > 0 && _lost[frame] < 0xFFu) {
        _lost[frame]--;
    } else {
        return 0;
    }
    if (_heads[frame] == 0 && _lost[frame] == 0) {
        on_list = lru_leave(phys);
        swap_unmapped(phys);
    }
    return on_list;
}

void rmap_remove(struct page_dir *dir, uintptr_t va, uintptr_t phys)
{
    struct rmap_old one;

    one.va = va;
    one.phys = phys;
    rmap_remove_run(dir, &one, 1);
}

void rmap_remove_run(struct page_dir *dir, const struct rmap_old *m, uint32_t n)
{
    uint32_t rec[RMAP_RUN];
    uintptr_t gone[RMAP_RUN]; /* the frames to take off their lists */
    struct spinlock *held = NULL;
    uint32_t i, r, got = 0, left = 0, flags = kirq_save();

    for (i = 0; i < n; i++) {
        size_t frame = frame_of(m[i].phys);

        if (frame >= _frame_count) {
            continue;
        }
        chain_relock(&held, frame);
        if (chain_drop(dir, m[i].va, frame, &r)) {
            gone[left++] = m[i].phys;
        }
        if (r) {
            rec[got++] = r;
        }
    }
    if (held) {
        spin_unlock(held);
    }
    kirq_restore(flags);
    if (left != 0) {
        lru_del_run(gone, left);
    }
    if (got != 0) {
        recs_free(rec, got);
    }
}

void rmap_unlist(uintptr_t phys)
{
    size_t frame = frame_of(phys);
    uint32_t flags;
    int on_list;

    if (frame >= _frame_count) {
        return;
    }
    flags = spin_lock_irqsave(chain_lock(frame));
    on_list = !rmap_mapped(phys) && lru_leave(phys);
    spin_unlock_irqrestore(chain_lock(frame), flags);
    lru_del_run(&phys, on_list ? 1u : 0u);
}

void rmap_move(struct page_dir *dir, uintptr_t from, uintptr_t to, uintptr_t phys)
{
    size_t frame = frame_of(phys);
    uint32_t *link, flags;

    if (frame >= _frame_count) {
        return;
    }
    flags = spin_lock_irqsave(chain_lock(frame));
    link = chain_find(frame, dir, from);
    if (link) {
        rec_at(*link)->va = to & ~(uintptr_t)(PAGE_SIZE - 1);
    }
    spin_unlock_irqrestore(chain_lock(frame), flags);
}

uint32_t rmap_mapcount(uintptr_t phys)
{
    size_t frame = frame_of(phys);
    uint32_t n = 0, i, flags;

    if (frame >= _frame_count) {
        return 0;
    }
    flags = spin_lock_irqsave(chain_lock(frame));
    for (i = _heads[frame]; i; i = rec_at(i)->next) {
        n++;
    }
    n += _lost[frame];
    spin_unlock_irqrestore(chain_lock(frame), flags);
    return n;
}

/* What `young_one` reads and counts for one record. */
struct young {
    uintptr_t va;
    uintptr_t phys;
    uint32_t referenced;
    int exec;
};

/**
 * Clear the accessed bit of the entry of `mm` at `y->va` when it maps
 * `y->phys`, under the lock of the table of spaces by directory, which keeps
 * the directory and its tables: in one exchange, so that a store another
 * processor makes to the entry meanwhile is not lost. A huge page's bit is
 * in its directory entry, which is changed only under the page-table lock,
 * taken by a try; when the try fails the page counts as referenced and its
 * bit stays.
 */
static int young_one(struct mm *mm, void *arg)
{
    struct young *yg = arg;
    struct page_dir *dir = mm->dir;
    pte_t *table = dir ? mmu_user_table(dir, yg->va, 0) : NULL;
    volatile pte_t *e;
    pte_t old;

    if (!table) {
        return 0;
    }
    e = &table[MMU_INDEX(yg->va)];
    old = *e;
    if (!PTE_MAPPED(old) || PTE_ADDR(old) != yg->phys) {
        return 0;
    }
    if (PTE_NOEXEC && (old & PTE_U) && !(old & PTE_NOEXEC)) {
        yg->exec = 1;
    }
#if MMU_HUGE
    {
        pte_t leaf = mmu_user_huge(dir, yg->va);

        if (leaf) {
            if (leaf & PTE_ACCESSED) {
                yg->referenced++;
                if (spin_trylock(&mm->ptl)) {
                    mmu_user_huge_change(dir, yg->va, PTE_ACCESSED, 0);
                    spin_unlock(&mm->ptl);
                }
            }
            return 0;
        }
    }
#endif
    while (PTE_MAPPED(old) && PTE_ADDR(old) == yg->phys && (old & PTE_ACCESSED)) {
        pte_t was = (pte_t)arch_atomic_cmpxchg_ptr((volatile uintptr_t *)e, (uintptr_t)old,
                                                   (uintptr_t)(old & ~PTE_ACCESSED));

        if (was == old) {
            yg->referenced++;
            break;
        }
        old = was;
    }
    return 0;
}

uint32_t rmap_referenced(uintptr_t phys, int *exec)
{
    size_t frame = frame_of(phys);
    struct young yg;
    uint32_t i, flags;

    yg.phys = phys & ~(uintptr_t)(PAGE_SIZE - 1);
    yg.referenced = 0;
    yg.exec = 0;
    if (frame < _frame_count) {
        flags = spin_lock_irqsave(chain_lock(frame));
        for (i = _heads[frame]; i; i = rec_at(i)->next) {
            yg.va = rec_at(i)->va;
            mm_dir_call(rec_at(i)->dir, young_one, &yg);
        }
        spin_unlock_irqrestore(chain_lock(frame), flags);
    }
    if (exec) {
        *exec = yg.exec;
    }
    return yg.referenced;
}

/** `mm_dir_call`'s function for `rmap_unmap`: the space itself, held, so
 * that its record stays when its last user goes. */
static int space_of(struct mm *mm, void *arg)
{
    mm_hold(mm);
    *(struct mm **)arg = mm;
    return 1;
}

/** `paging_take_clean` as `rmap_unmap_as` calls it. */
static int take_clean(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left, void *arg)
{
    (void)arg;
    return paging_take_clean(mm, va, phys, left);
}

int rmap_unmap(uintptr_t phys, int *freed)
{
    return rmap_unmap_as(phys, take_clean, NULL, freed);
}

/**
 * Take the regions' lock of `mm`, a space the caller holds, to read: 1 with
 * it held, or 0 when that needs a wait or the space has ended. Its end takes
 * its directory `dir` away with that lock held to write (`mm_put`), and frees
 * the pages and the tables after, so they stay while the lock is held here.
 */
static int space_lock(struct mm *mm, const struct page_dir *dir)
{
    if (mmap_held(mm, 0) || !mmap_read_trylock(mm)) {
        return 0;
    }
    if (mm->dir == dir) {
        return 1;
    }
    mmap_unlock(mm);
    return 0;
}

int rmap_unmap_as(uintptr_t phys,
                  int (*take)(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left,
                              void *arg),
                  void *arg, int *freed)
{
    size_t frame = frame_of(phys);
    uint32_t pass, flags;

    phys &= ~(uintptr_t)(PAGE_SIZE - 1);
    if (freed) {
        *freed = 0;
    }
    if (frame >= _frame_count) {
        return RMAP_KEEP;
    }
    bkl_assert_held();
    if (!current_proc || !mmap_hold_free()) {
        return RMAP_BUSY; /* no thread to hold a regions' lock, or two held */
    }
    if (frame_pinned(phys)) {
        return RMAP_KEEP;
    }
    for (pass = 0; pass < RMAP_UNMAP_MOST; pass++) {
        struct page_dir *dir;
        struct mm *mm;
        uintptr_t va;
        uint32_t left = 1;
        int rc;

        flags = spin_lock_irqsave(chain_lock(frame));
        if (_lost[frame]) {
            spin_unlock_irqrestore(chain_lock(frame), flags);
            return RMAP_KEEP;
        }
        if (_heads[frame] == 0) {
            spin_unlock_irqrestore(chain_lock(frame), flags);
            return RMAP_UNMAPPED;
        }
        dir = rec_at(_heads[frame])->dir;
        va = rec_at(_heads[frame])->va;
        spin_unlock_irqrestore(chain_lock(frame), flags);

        if (!mm_dir_call(dir, space_of, &mm)) {
            return RMAP_BUSY;
        }
        if (!space_lock(mm, dir)) {
            mm_unhold(mm);
            return RMAP_BUSY;
        }
        rc = take(mm, va, phys, &left, arg);
        mmap_unlock(mm);
        mm_unhold(mm);
        if (rc < 0) {
            flags = spin_lock_irqsave(&pool_lock);
            _stale_total++;
            spin_unlock_irqrestore(&pool_lock, flags);
            continue; /* the record named another frame and is gone */
        }
        if (rc > 0) {
            return rc;
        }
        if (left == 0) {
            if (freed) {
                *freed = 1;
            }
            return RMAP_UNMAPPED;
        }
    }
    return RMAP_BUSY;
}

void rmap_counts(struct rmap_counts *c)
{
    size_t cached = 0;
    uint32_t flags, cpu;

    for (cpu = 0; cpu < NR_CPUS; cpu++) {
        cached += *(const volatile uint32_t *)&_caches[cpu].count;
    }
    flags = spin_lock_irqsave(&pool_lock);
    c->records = _in_use > cached ? _in_use - cached : 0;
    c->capacity = (size_t)_block_count * RMAP_PER_BLOCK;
    c->lost = _lost_total;
    c->stale = _stale_total;
    spin_unlock_irqrestore(&pool_lock, flags);
}
