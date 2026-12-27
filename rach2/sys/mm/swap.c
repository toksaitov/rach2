/*
 * swap.c: swap entries, the swap cache, the reads of slots and their writer,
 * as swap.h says.
 */

#include "swap.h"

#include "kheap.h"
#include "lru.h"
#include "mm.h"
#include "pressure.h"
#include "psi.h"
#include "rmap.h"
#include "shmem.h"
#include "zswap.h"
#include "../block/block.h"
#include "../klog.h"
#include "../lib/aes.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/rcu.h"
#include "../lib/spinlock.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/wait_queue.h"
#include "../timer.h"

/* A frame's state in the cache. */
#define SC_DIRTY   0x01u /* its slot does not hold what it holds */
#define SC_READING 0x02u /* a read fills it, or a flush is due: a fault waits */
#define SC_WRITING 0x04u /* the writer is writing it */
#define SC_QUEUED  0x08u /* on the writer's ring */
#define SC_DROP    0x10u /* no entry names its slot: leave the cache after the I/O */
#define SC_ERROR   0x20u /* its last write failed */
#define SC_WORKING 0x40u /* in the working set when reclaim took it (lru.h) */
#define SC_NOPOOL  0x80u /* the pool refused it or wrote it back: it goes to disk */

/* The first word of a slot's name in the refault history (`lru_remember`),
 * the slot being the second; a disk file's pages are named by their file. */
#define SHADOW_SWAP 0x53574150u

/* The ring of frames for the writer. A frame is on it at most once while
 * SC_QUEUED is set; an entry whose frame lost the mark, or the cache, is
 * passed. */
#define RING_SIZE 2048u

/* The pool's oldest pages one pass moves back to their slots at most
 * (`pool_writeback`), and the room the ring keeps for them. */
#define CLUSTER 32u

/* The slots one request of the writer spans at most, its pages and the
 * spare slots it crosses between them (`run_gap`): 1 MiB, the most one
 * AHCI or NVMe request moves (BLOCK_REQ_MAX_SECTORS). The disk's pages of a
 * load that fills memory lie about every other slot, between the pool's,
 * and the writer keeps one request in flight, so its rate is the pages a
 * request carries over the time a request takes: with 32 slots a request
 * carried about 15 pages and the writer spent 87% of its time waiting for
 * requests. A device that takes less splits the request (`transfer`), and
 * so does a disk that runs one command at a time and has had a read in the
 * last 100 ms (`volatile_most`). */
#define RUN_MOST 256u

/* The ring entries one pass of the writer takes. */
#define BATCH 128u

/* The frames on the ring at which no more of the pool's pages join them for a
 * group's limit (`swap_pool_reclaim`, `pool_group_room`): what the next two
 * passes take, 1 MiB of frames that no group is charged. */
#define POOL_AHEAD (2u * BATCH)

/* A look for pages kept from the disk (`kept_offer`) goes through so many
 * frames at most, in holds of the lock of so many each. */
#define KEPT_SCAN 262144u
#define KEPT_HOLD 4096u

/* The spare slots, at most, a run may cross between two of its pages
 * (`run_gap`): 32 KiB more to write costs a disk less than a request of its
 * own does. */
#define GAP_MOST 8u

/* The slots one search for a free slot looks at, at most, so that a nearly
 * full area holds the lock for a bounded time. */
#define SEARCH_MOST 8192u

struct swap_area swap_areas[SWAP_AREAS];
int vm_swappiness = 60;
int vm_page_cluster;

/* The swap lock: the areas' maps and counts, the cache, the ring and the
 * counts below. Taken after a page-table lock and a chain lock of the
 * reverse map, and before the frame allocator's lock. */
static struct spinlock swap_lock = SPINLOCK_INIT_NAMED("swap_lock");

/* The cache, by frame number: the slot it holds or 0, the next frame in its
 * bucket's chain or 0, and its SC_ state. Frame 0 is never a user page. */
static uint32_t *_cache_slot;
static uint32_t *_cache_next;
static uint8_t *_cache_state;
static uint32_t *_buckets;
static uint32_t _bucket_mask;
static size_t _cache_frames;

struct ring_entry {
    uint32_t frame;
    swap_slot_t slot;
};

static struct ring_entry *_ring;
static uint32_t _ring_head, _ring_count;
static int _ring_lost; /* a frame found no room on the ring: look at every frame */

/* The dirty frames off the ring whose pages may go to the pool alone, which
 * refused them (`kept_offer`): the frame the next look begins after, and how
 * many times the looks are still to come to the last frame, 2 once another page
 * was refused. */
static uint32_t _kept_at;
static int _kept;

static uint8_t *_buffer; /* RUN_MOST pages the writer copies frames into */
static process_t *_writer;
static wait_queue_t _writer_wq;   /* the writer waits for work */
static wait_queue_t _read_wq;     /* a fault waits for a read of its slot */
static wait_queue_t _progress_wq; /* `swap_writeback_wait` waits for progress */

static int _active; /* areas that take pages */
static uint64_t _cached, _pswpin, _pswpout, _write_errors, _read_errors;
static uint32_t _writing;  /* frames the writer is writing */
static uint32_t _progress; /* runs written, pages given to the pool and passes that freed
                            * a frame: whoever waits for one sees it change */

pte_t swap_pte(swap_slot_t s)
{
    pte_t page = (pte_t)SWAP_PAGE_OF(s) * (pte_t)PAGE_SIZE;

    return (~page & ~(pte_t)PTE_FLAGS) | ((pte_t)SWAP_AREA_OF(s) << PTE_SWAP_AREA_SHIFT) |
           PTE_SWAPMARK;
}

swap_slot_t swap_slot_of(pte_t e)
{
    pte_t page = (~e & ~(pte_t)PTE_FLAGS) / (pte_t)PAGE_SIZE;
    uint32_t area = (uint32_t)((e & PTE_SWAP_AREA_MASK) >> PTE_SWAP_AREA_SHIFT);

    if (!PTE_IS_SWAP(e) || page == 0 || page > SWAP_PAGE_MASK || area >= SWAP_AREAS) {
        return 0;
    }
    return SWAP_SLOT(area, page);
}

int swap_active(void)
{
    return _active != 0;
}

/** The map word of slot `s` in its area, or NULL for a slot no area in use
 * has. The lock is held. */
static uint16_t *map_of(swap_slot_t s)
{
    struct swap_area *a;
    uint32_t page = SWAP_PAGE_OF(s);

    if (s == 0 || SWAP_AREA_OF(s) >= SWAP_AREAS) {
        return NULL;
    }
    a = &swap_areas[SWAP_AREA_OF(s)];
    if (!(a->flags & SWAP_AREA_USED) || page == 0 || page >= a->pages) {
        return NULL;
    }
    return &a->map[page];
}

int swap_slot_group(swap_slot_t s)
{
    return swap_areas[SWAP_AREA_OF(s)].group[SWAP_PAGE_OF(s)];
}

int swap_fault_group(swap_slot_t s)
{
    uint32_t flags = spin_lock_irqsave(&swap_lock);
    int id = map_of(s) ? swap_slot_group(s) : 0;

    spin_unlock_irqrestore(&swap_lock, flags);
    return id;
}

/** Charge slot `s`, which `slot_alloc` has just given the frame `phys`, to the
 * frame's memory group: 0, or -1 when the group is at its memory.swap.max. The
 * frame is held, so that its owner and its group stay. The lock is held. */
static int slot_charge(swap_slot_t s, uintptr_t phys)
{
    int id = paging_frame_group(phys);

    if (mem_swap_charge(id) != 0) {
        return -1;
    }
    swap_areas[SWAP_AREA_OF(s)].group[SWAP_PAGE_OF(s)] = (uint16_t)id;
    return 0;
}

/** Clear the map word `*m` of slot `s` to free when it holds nothing:
 * count the slot out of its area's use, drop its page from the pool, as
 * Linux's swap_entry_free calls zswap_invalidate, and give its charge back to
 * its memory group, whichever way the page went. The lock is held. */
static void map_settle(swap_slot_t s, uint16_t *m)
{
    if (*m == 0) {
        swap_areas[SWAP_AREA_OF(s)].inuse--;
        zswap_invalidate(s);
        mem_swap_uncharge(swap_slot_group(s));
        swap_areas[SWAP_AREA_OF(s)].group[SWAP_PAGE_OF(s)] = 0;
    }
}

/** The bucket of slot `s`. */
static uint32_t bucket_of(swap_slot_t s)
{
    return (uint32_t)(s * 2654435761u) & _bucket_mask;
}

/** The frame number the cache holds for slot `s`, or 0. The lock is held. */
static uint32_t cache_find(swap_slot_t s)
{
    uint32_t f;

    if (!_buckets) {
        return 0;
    }
    for (f = _buckets[bucket_of(s)]; f; f = _cache_next[f]) {
        if (_cache_slot[f] == s) {
            return f;
        }
    }
    return 0;
}

/** Put frame `f` in the cache for slot `s` with the state `state`. The
 * lock is held, and the caller gives the cache its reference. */
static void cache_insert(uint32_t f, swap_slot_t s, uint8_t state)
{
    uint32_t b = bucket_of(s);

    _cache_slot[f] = s;
    _cache_state[f] = state;
    _cache_next[f] = _buckets[b];
    _buckets[b] = f;
    _cached++;
    mem_swap_count(swap_slot_group(s), MEM_SWAP_CACHED, 1);
}

/** Take frame `f` out of the cache, clear its slot's cache mark and free
 * the slot when nothing else holds it. The lock is held; the caller drops
 * the cache's reference after it lets the lock go. */
static void cache_remove(uint32_t f)
{
    swap_slot_t s = _cache_slot[f];
    uint32_t *link = &_buckets[bucket_of(s)];
    uint16_t *m = map_of(s);

    while (*link && *link != f) {
        link = &_cache_next[*link];
    }
    if (*link) {
        *link = _cache_next[f];
    }
    _cache_slot[f] = 0;
    _cache_next[f] = 0;
    _cache_state[f] = 0;
    _cached--;
    mem_swap_count(swap_slot_group(s), MEM_SWAP_CACHED, -1);
    if (m && (*m & SWAP_MAP_CACHE)) {
        *m &= (uint16_t)~SWAP_MAP_CACHE;
        map_settle(s, m);
    }
}

/** Put frame `f` of slot `s` on the writer's ring unless it is there. The
 * lock is held. */
static void ring_push(uint32_t f, swap_slot_t s)
{
    if (_cache_state[f] & SC_QUEUED) {
        return;
    }
    if (_ring_count == RING_SIZE) {
        _ring_lost = 1;
        return;
    }
    _ring[(_ring_head + _ring_count) % RING_SIZE].frame = f;
    _ring[(_ring_head + _ring_count) % RING_SIZE].slot = s;
    _ring_count++;
    _cache_state[f] |= SC_QUEUED;
}

/** The count of entries that name the slot of map word `m`. */
static uint32_t map_count(const uint16_t *m)
{
    return m && *m != SWAP_MAP_BAD ? (uint32_t)(*m & SWAP_MAP_COUNT) : 0;
}

/**
 * A free slot of the area that takes pages and has the highest priority,
 * marked as held by the cache: the next free one from the area's cursor, so
 * that pages taken together go to neighbouring slots and the writer moves
 * them in one request, as Linux's allocator fills a cluster. 0 when no area
 * has one within SEARCH_MOST slots of its cursor. The lock is held.
 */
static swap_slot_t slot_alloc(void)
{
    struct swap_area *best = NULL;
    uint32_t i, n, page;
    int index = -1;

    for (i = 0; i < SWAP_AREAS; i++) {
        struct swap_area *a = &swap_areas[i];

        if ((a->flags & (SWAP_AREA_USED | SWAP_AREA_WRITE)) == (SWAP_AREA_USED | SWAP_AREA_WRITE) &&
            a->inuse < a->usable && (!best || a->prio > best->prio)) {
            best = a;
            index = (int)i;
        }
    }
    if (!best) {
        return 0;
    }
    page = best->cursor;
    for (n = 0; n < SEARCH_MOST && n < best->pages; n++, page++) {
        if (page >= best->pages) {
            page = 1;
        }
        if (best->map[page] == 0) {
            best->map[page] = SWAP_MAP_CACHE;
            best->inuse++;
            best->cursor = page + 1;
            return SWAP_SLOT(index, page);
        }
    }
    best->cursor = page;
    return 0;
}

/** Free slot `s`, which `slot_alloc` gave and nothing names yet. The lock is
 * held. */
static void slot_return(swap_slot_t s)
{
    uint16_t *m = map_of(s);

    *m = 0;
    map_settle(s, m);
}

void swap_counts(struct swap_counts *c)
{
    uint32_t flags = spin_lock_irqsave(&swap_lock);
    uint32_t i;

    k_memset(c, 0, sizeof(*c));
    for (i = 0; i < SWAP_AREAS; i++) {
        const struct swap_area *a = &swap_areas[i];

        if (a->flags & SWAP_AREA_WRITE) {
            c->total += a->usable;
            c->free += a->usable - a->inuse;
        }
    }
    c->cached = _cached;
    c->pswpin = _pswpin;
    c->pswpout = _pswpout;
    c->write_errors = _write_errors;
    c->read_errors = _read_errors;
    c->writeback = _ring_count + _writing;
    spin_unlock_irqrestore(&swap_lock, flags);
}

void swap_log_counts(void)
{
    struct swap_counts c;
    struct zswap_counts z;

    if (!_active) {
        return;
    }
    swap_counts(&c);
    zswap_counts(&z);
    klog(KLOG_WARN, "swap",
         "counts: %lu of %lu slots free, %lu cached, %lu queued or writing, "
         "%lu out, %lu in, %lu write errors; pool: %lu pages in %lu, %lu written back",
         (unsigned long)c.free, (unsigned long)c.total, (unsigned long)c.cached,
         (unsigned long)c.writeback, (unsigned long)c.pswpout, (unsigned long)c.pswpin,
         (unsigned long)c.write_errors, (unsigned long)z.stored, (unsigned long)z.pool_pages,
         (unsigned long)z.zswpwb);
}

unsigned long swap_total_pages(void)
{
    unsigned long total = 0;
    uint32_t i;

    for (i = 0; i < SWAP_AREAS; i++) {
        if (swap_areas[i].flags & SWAP_AREA_WRITE) {
            total += swap_areas[i].usable;
        }
    }
    return total;
}

int swap_slot_use(swap_slot_t s, uintptr_t phys)
{
    uint32_t f = (uint32_t)(phys / PAGE_SIZE), flags = spin_lock_irqsave(&swap_lock);
    uint16_t *m = map_of(s);
    int rc = -ENOMEM;

    if (m && _cache_slot[f] == s && map_count(m) < SWAP_MAP_MAX) {
        (*m)++;
        if (_cache_state[f] & SC_DROP) {
            _cache_state[f] &= (uint8_t)~SC_DROP;
            _cache_state[f] |= zswap_holds(s) ? 0u : SC_DIRTY;
        }
        rc = 0;
    }
    spin_unlock_irqrestore(&swap_lock, flags);
    return rc;
}

void swap_slot_unuse(swap_slot_t s)
{
    uint32_t flags = spin_lock_irqsave(&swap_lock);
    uint16_t *m = map_of(s);

    if (m && map_count(m) > 0) {
        (*m)--;
        map_settle(s, m);
    }
    spin_unlock_irqrestore(&swap_lock, flags);
}

int swap_dup(pte_t e)
{
    swap_slot_t s = swap_slot_of(e);
    uint32_t flags;
    uint16_t *m;
    int rc = -ENOMEM;

    flags = spin_lock_irqsave(&swap_lock);
    m = map_of(s);
    if (m && map_count(m) > 0 && map_count(m) < SWAP_MAP_MAX) {
        (*m)++;
        rc = 0;
    }
    spin_unlock_irqrestore(&swap_lock, flags);
    return rc;
}

void swap_entry_free(pte_t e)
{
    swap_slot_t s = swap_slot_of(e);
    uint32_t flags, f = 0;
    uint16_t *m;

    flags = spin_lock_irqsave(&swap_lock);
    m = map_of(s);
    if (!m || map_count(m) == 0) {
        spin_unlock_irqrestore(&swap_lock, flags);
        klog(KLOG_WARN, "swap", "free: an entry names slot %u of area %d, which is not in use",
             (unsigned)SWAP_PAGE_OF(s), SWAP_AREA_OF(s));
        return;
    }
    (*m)--;
    if (map_count(m) == 0 && (*m & SWAP_MAP_CACHE)) {
        f = cache_find(s);
        if (!f) {
            *m &= (uint16_t)~SWAP_MAP_CACHE;
        } else if (_cache_state[f] & (SC_READING | SC_WRITING | SC_QUEUED)) {
            _cache_state[f] |= SC_DROP; /* the reader or the writer lets it go */
            f = 0;
        } else {
            cache_remove(f); /* which settles the slot */
        }
    }
    if (!f) {
        map_settle(s, m);
    }
    spin_unlock_irqrestore(&swap_lock, flags);
    if (f) {
        frame_unref((uintptr_t)f * PAGE_SIZE);
    }
}

int swap_cache_get(swap_slot_t s, uintptr_t *phys)
{
    uint32_t flags = spin_lock_irqsave(&swap_lock);
    uint32_t f = cache_find(s);
    int rc = 0;

    if (f && (_cache_state[f] & SC_READING)) {
        rc = -1;
    } else if (f && !(_cache_state[f] & SC_DROP)) {
        frame_ref((uintptr_t)f * PAGE_SIZE);
        *phys = (uintptr_t)f * PAGE_SIZE;
        rc = 1;
    }
    spin_unlock_irqrestore(&swap_lock, flags);
    return rc;
}

int swap_cache_ready(swap_slot_t s)
{
    uint32_t flags = spin_lock_irqsave(&swap_lock);
    uint32_t f = cache_find(s);
    int ready = f && !(_cache_state[f] & (SC_READING | SC_DROP));

    spin_unlock_irqrestore(&swap_lock, flags);
    return ready;
}

/** The condition of `swap_wait_read`: no read of the slot `arg` points to is
 * under way. */
static int read_done(void *arg)
{
    swap_slot_t s = *(const swap_slot_t *)arg;
    uint32_t flags = spin_lock_irqsave(&swap_lock);
    uint32_t f = cache_find(s);
    int done = !f || !(_cache_state[f] & SC_READING);

    spin_unlock_irqrestore(&swap_lock, flags);
    return done;
}

void swap_wait_read(swap_slot_t s)
{
    int stall = lru_refault_workingset(SHADOW_SWAP, s), io;
    unsigned long pflags;

    if (stall) {
        psi_memstall_enter(&pflags);
    }
    io = psi_io_enter();
    (void)wq_wait_event_nointr(&_read_wq, read_done, &s);
    psi_io_leave(io);
    if (stall) {
        psi_memstall_leave(&pflags);
    }
}

uint64_t swap_area_lba(const struct swap_area *a, uint32_t page)
{
    uint32_t lo = 0, hi = a->extent_count;

    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        const struct swap_extent *run = &a->extents[mid];

        if (page < run->page) {
            hi = mid;
        } else if (page >= run->page + run->pages) {
            lo = mid + 1u;
        } else {
            return run->lba + (uint64_t)(page - run->page) * (PAGE_SIZE / BLOCK_SECTOR_SIZE);
        }
    }
    return 0;
}

/** Decrypt in place with the key `xts` the page that frame `phys` read from
 * sector `lba`. Sleeps for nothing. The frame is mapped with `kmap_cpu`, as
 * `write_run` maps it, since a sweep of `kmap_temp`'s slots waits for every
 * processor's answer. */
static void page_decrypt(const struct aes_xts *xts, uint64_t lba, uintptr_t phys)
{
    uint32_t flags;
    void *va = kmap_cpu(phys, &flags);

    aes_xts_decrypt(xts, lba, va, va, PAGE_SIZE);
    kunmap_cpu(va, flags);
}

/** Read a slot into a held frame and publish it in the swap cache, as
 * swap_read does. */
static int swap_read_slot(swap_slot_t s, uintptr_t phys)
{
    uint32_t f = (uint32_t)(phys / PAGE_SIZE), flags;
    const struct aes_xts *xts;
    struct block_device *dev;
    uint64_t lba;
    uint16_t *m;
    int rc, drop, pooled, stall, group;
    unsigned long pflags;

    flags = spin_lock_irqsave(&swap_lock);
    m = map_of(s);
    if (!m || map_count(m) == 0) {
        spin_unlock_irqrestore(&swap_lock, flags);
        return -ENOENT;
    }
    if (cache_find(s)) {
        spin_unlock_irqrestore(&swap_lock, flags);
        return -EEXIST;
    }
    dev = swap_areas[SWAP_AREA_OF(s)].dev;
    xts = swap_areas[SWAP_AREA_OF(s)].xts;
    lba = swap_area_lba(&swap_areas[SWAP_AREA_OF(s)], SWAP_PAGE_OF(s));
    frame_ref(phys); /* the cache's */
    cache_insert(f, s, SC_READING);
    *m |= SWAP_MAP_CACHE;
    spin_unlock_irqrestore(&swap_lock, flags);

    /* Reading back the working set is a stall of memory, as Linux's
     * swap_read_folio marks it, the pool's load among it. */
    stall = lru_refault_workingset(SHADOW_SWAP, s);
    if (stall) {
        psi_memstall_enter(&pflags);
    }
    /* The pool first: a page it held is in memory once, here, and its
     * slot may never have been written. */
    pooled = zswap_load(s, phys, 0);
    if (pooled == 0) {
        rc = lba ? block_read_frames(dev, lba, PAGE_SIZE / BLOCK_SECTOR_SIZE, &phys) : -EIO;
        if (rc == 0 && xts) {
            page_decrypt(xts, lba, phys);
        }
    } else {
        rc = pooled > 0 ? 0 : -EIO;
    }
    if (stall) {
        psi_memstall_leave(&pflags);
    }

    flags = spin_lock_irqsave(&swap_lock);
    _cache_state[f] &= (uint8_t)~SC_READING;
    if (pooled > 0) {
        _cache_state[f] |= SC_DIRTY;
    }
    drop = rc != 0 || (_cache_state[f] & SC_DROP);
    group = swap_slot_group(s);
    if (drop) {
        cache_remove(f);
    }
    if (rc != 0) {
        _read_errors++;
    } else if (pooled == 0) {
        _pswpin++;
        mem_swap_count(group, MEM_SWAP_IN, 1);
    }
    spin_unlock_irqrestore(&swap_lock, flags);
    wq_wake_all(&_read_wq);
    if (drop) {
        frame_unref(phys);
    }
    if (rc != 0) {
        klog(KLOG_ERR, "swap", "read: slot %u of area %d: error %d", (unsigned)SWAP_PAGE_OF(s),
             SWAP_AREA_OF(s), rc);
        return -EIO;
    }
    if (!drop) {
        lru_refault(SHADOW_SWAP, s, phys);
    }
    return drop ? -ENOENT : 0;
}

int swap_read(swap_slot_t s, uintptr_t phys)
{
    return swap_read_slot(s, phys);
}

int swap_take(swap_slot_t s, uintptr_t phys)
{
    uint32_t f = (uint32_t)(phys / PAGE_SIZE), flags;
    uint16_t *m;
    int alone = 0, drop = 0;

    flags = spin_lock_irqsave(&swap_lock);
    m = map_of(s);
    if (m && map_count(m) > 0) {
        (*m)--;
        if (map_count(m) == 0) {
            alone = 1;
            if (_cache_slot[f] == s) {
                if (_cache_state[f] & (SC_READING | SC_WRITING | SC_QUEUED)) {
                    _cache_state[f] |= SC_DROP;
                } else {
                    cache_remove(f); /* which settles the slot */
                    drop = 1;
                }
            }
        }
        if (!drop) {
            map_settle(s, m);
        }
    }
    spin_unlock_irqrestore(&swap_lock, flags);
    if (drop) {
        frame_unref(phys);
    }
    return alone;
}

int swap_cache_has(uintptr_t phys)
{
    size_t f = phys / PAGE_SIZE;

    return _cache_slot && f < _cache_frames && *(volatile uint32_t *)&_cache_slot[f] != 0;
}

int swap_cache_is(uintptr_t phys, swap_slot_t s)
{
    size_t f = phys / PAGE_SIZE;

    return _cache_slot && f < _cache_frames && *(volatile uint32_t *)&_cache_slot[f] == s;
}

int swap_cache_exclusive(uintptr_t phys)
{
    uint32_t f = (uint32_t)(phys / PAGE_SIZE), flags;
    swap_slot_t s;
    int left = 0;

    if (!swap_cache_has(phys)) {
        return 0;
    }
    flags = spin_lock_irqsave(&swap_lock);
    s = _cache_slot[f];
    if (s && map_count(map_of(s)) == 0) {
        if (_cache_state[f] & (SC_READING | SC_WRITING | SC_QUEUED)) {
            _cache_state[f] |= SC_DROP;
        } else {
            cache_remove(f);
            left = 1;
        }
    }
    spin_unlock_irqrestore(&swap_lock, flags);
    if (left) {
        frame_unref(phys);
    }
    return left;
}

void swap_unmapped(uintptr_t phys)
{
    uint32_t f = (uint32_t)(phys / PAGE_SIZE), flags;

    if (!swap_cache_has(phys)) {
        return;
    }
    flags = spin_lock_irqsave(&swap_lock);
    if (_cache_slot[f] && !(_cache_state[f] & SC_READING)) {
        ring_push(f, _cache_slot[f]);
    }
    spin_unlock_irqrestore(&swap_lock, flags);
}

/* Set by `writer_kick`, cleared by the writer before it looks. */
static volatile int _kicked;

/** Whether the writer is to look again: it was kicked, or its deadline
 * `*arg` passed. */
static int writer_due(void *arg)
{
    uint64_t deadline = *(const uint64_t *)arg;

    return _kicked || tick_count() >= deadline;
}

/** Have the writer look for work. */
static void writer_wake(void)
{
    if (_writer) {
        _kicked = 1;
        wq_wake_all(&_writer_wq);
    }
}

/** Wake the writer when it has work. */
static void writer_kick(void)
{
    if (_ring_count || _ring_lost) {
        writer_wake();
    }
}

/** Whether the page at `phys` of memory group `group`, which may go nowhere but
 * to the pool, would be taken there now. A pool that is full has the writer
 * make room with the pages of other groups. */
static int pool_admits(uintptr_t phys, int group)
{
    int fits = mem_pool_room(group) > 0 && zswap_admits(phys);

    if (!fits && zswap_full()) {
        writer_wake();
    }
    return fits;
}

/** Remember that frame `f` of the cache leaves memory with its page in its
 * slot, which an entry still names: the page's eviction, for the refault
 * history. The lock is held; the lists' lock is taken inside it. */
static void evicted(uint32_t f)
{
    lru_remember(SHADOW_SWAP, _cache_slot[f],
                 LRU_SHADOW_ANON | ((_cache_state[f] & SC_WORKING) ? LRU_SHADOW_WORKINGSET : 0u));
}

static int reclaim_settle(uint32_t f, swap_slot_t s);

/** Take the cache's reference of the anonymous frame at `phys` for reclaim,
 * whose scan held none: 1, or 0 when its owner has freed it since, given out
 * again or not. While a reference is held the frame keeps its owner, and a
 * frame given out loses its mark before it counts as held (`frame_take`),
 * so one that is held and marked is not a read's from swap, which is about
 * to put it in the cache itself. `*held` says whether a reference was taken
 * all the same, for the caller to drop once it has let go of the lock. */
static int reclaim_get(uintptr_t phys, int *held)
{
    *held = frame_get(phys);
    return *held && paging_frame_anon(phys);
}

/** Try to unmap an anonymous frame and give it a swap slot, as
 * swap_reclaim does. The scan that chose the frame holds no reference to
 * it, so a frame its owner has freed since is left alone, whoever has it
 * now. */
static int swap_reclaim_frame(uintptr_t phys, int *freed)
{
    uint32_t f = (uint32_t)(phys / PAGE_SIZE), flags;
    swap_slot_t s;
    int rc, working, batched, held, group = paging_frame_group(phys);

    *freed = 0;
    if (!_active || !_cache_slot || f >= _cache_frames) {
        return RMAP_KEEP;
    }
    if (mem_pool_only(group) && !(_cache_slot[f] && !(_cache_state[f] & SC_DIRTY)) &&
        !pool_admits(phys, group)) {
        return RMAP_KEEP; /* taken, it would stay in memory all the same */
    }
    if (!paging_frame_anon(phys)) {
        rc = shmem_reclaim(phys, freed); /* a page of a file in memory */
        writer_kick();
        return rc;
    }
    working = (lru_shadow_bits(phys) & LRU_SHADOW_WORKINGSET) != 0;
    flags = spin_lock_irqsave(&swap_lock);
    s = _cache_slot[f];
    if (s) {
        if (_cache_state[f] & (SC_READING | SC_WRITING | SC_DROP)) {
            spin_unlock_irqrestore(&swap_lock, flags);
            return RMAP_BUSY;
        }
    } else {
        if (_ring_count >= RING_SIZE - CLUSTER) {
            spin_unlock_irqrestore(&swap_lock, flags);
            writer_kick();
            return RMAP_BUSY; /* the writer is behind; Linux throttles on writeback */
        }
        s = slot_alloc();
        if (!s) {
            spin_unlock_irqrestore(&swap_lock, flags);
            mem_swap_refused(group, 0);
            return RMAP_KEEP; /* swap is full */
        }
        if (!reclaim_get(phys, &held)) {
            slot_return(s);
            spin_unlock_irqrestore(&swap_lock, flags);
            if (held) {
                frame_unref(phys);
            }
            return RMAP_BUSY; /* its last owner freed it since the scan took it */
        }
        if (slot_charge(s, phys) != 0) {
            group = paging_frame_group(phys);
            slot_return(s);
            spin_unlock_irqrestore(&swap_lock, flags);
            frame_unref(phys);
            mem_swap_refused(group, 1);
            return RMAP_KEEP;
        }
        cache_insert(f, s, SC_DIRTY);
    }
    _cache_state[f] =
        (uint8_t)(working ? _cache_state[f] | SC_WORKING : _cache_state[f] & ~SC_WORKING);
    batched = unmap_batch_room();
    if (batched) {
        _cache_state[f] |= SC_READING; /* until `swap_unmap_flushed` */
    }
    spin_unlock_irqrestore(&swap_lock, flags);

    rc = rmap_unmap_as(phys, paging_swap_entry, &s, NULL);

    if (batched) {
        (void)unmap_batch_swap(phys, rc == RMAP_UNMAPPED);
    } else if (rc == RMAP_UNMAPPED) {
        *freed = reclaim_settle(f, s);
    } else {
        /* An entry stayed, locked, pinned or busy: a slot that none names
         * goes, as Linux frees an mlocked page's swap after try_to_unmap. */
        (void)swap_cache_exclusive(phys);
    }
    writer_kick();
    return rc;
}

int swap_cache_add(uintptr_t phys, swap_slot_t *s, int batched)
{
    uint32_t f = (uint32_t)(phys / PAGE_SIZE), flags;
    int working;

    if (!_active || !_cache_slot || f >= _cache_frames) {
        return RMAP_KEEP;
    }
    working = (lru_shadow_bits(phys) & LRU_SHADOW_WORKINGSET) != 0;
    flags = spin_lock_irqsave(&swap_lock);
    if (_cache_slot[f]) {
        spin_unlock_irqrestore(&swap_lock, flags);
        return RMAP_BUSY; /* its last slot is still being let go */
    }
    if (_ring_count >= RING_SIZE - CLUSTER) {
        spin_unlock_irqrestore(&swap_lock, flags);
        writer_kick();
        return RMAP_BUSY;
    }
    *s = slot_alloc();
    if (!*s || slot_charge(*s, phys) != 0) {
        if (*s) {
            slot_return(*s);
        }
        spin_unlock_irqrestore(&swap_lock, flags);
        mem_swap_refused(paging_frame_group(phys), *s != 0);
        return RMAP_KEEP;
    }
    frame_ref(phys); /* the cache's */
    cache_insert(f, *s,
                 (uint8_t)(SC_DIRTY | (working ? SC_WORKING : 0u) | (batched ? SC_READING : 0u)));
    spin_unlock_irqrestore(&swap_lock, flags);
    return 0;
}

int swap_reclaim(uintptr_t phys, int *freed)
{
    return swap_reclaim_frame(phys, freed);
}

/**
 * The mark is what keeps the page from the pool and the writer while another
 * processor may still store into it, and keeps a fault from mapping it, and so
 * from copying it on a store, meanwhile: SC_READING, which `swap_cache_get`
 * answers with a wait for the frame and the writer, the ring and the pool pass
 * over. With the mark gone the frame is settled as reclaim would have settled
 * it at once: an anonymous frame no entry maps as `reclaim_settle` settles it,
 * one an entry still maps as `swap_cache_exclusive` leaves it, and a page of a
 * file in memory goes to the writer (`swap_unmapped`), but for one that only
 * the pool may have, which is settled at once too, while the pool has the room
 * it was judged by. One whose slot no entry names leaves the cache. The entry
 * that reclaim left may have gone since, in an exit or an munmap, whose
 * `swap_unmapped` passes a marked frame over, so the reverse map is asked again
 * once the mark is gone, under the same hold of the lock: on no page list and
 * not on the ring, the frame would stay until a fault.
 */
uint32_t swap_unmap_flushed(uintptr_t phys, int unmapped)
{
    uint32_t f = (uint32_t)(phys / PAGE_SIZE), flags, freed = 0;
    int here = paging_frame_anon(phys), drop = 0;
    swap_slot_t s;

    if (!_cache_slot || f >= _cache_frames) {
        return 0;
    }
    flags = spin_lock_irqsave(&swap_lock);
    s = _cache_slot[f];
    if (s) {
        _cache_state[f] &= (uint8_t)~SC_READING;
        unmapped = unmapped || !rmap_mapped(phys);
        here = here || mem_pool_only(swap_slot_group(s));
        if (_cache_state[f] & SC_DROP) {
            cache_remove(f);
            drop = 1;
        } else if (unmapped && !here) {
            ring_push(f, s);
        }
    }
    spin_unlock_irqrestore(&swap_lock, flags);
    wq_wake_all(&_read_wq);
    if (drop) {
        freed = frame_unref(phys) == 0;
    } else if (s && unmapped && here) {
        freed = (uint32_t)reclaim_settle(f, s);
    } else if (s && !unmapped) {
        (void)swap_cache_exclusive(phys);
    }
    writer_kick();
    return freed;
}

/* ---- the writer ---- */

/* A frame the writer took from its ring. */
struct job {
    uint32_t frame;
    swap_slot_t slot;
    int mapped;      /* entries that map it, read outside the lock */
    int status;      /* the write's answer, or the pool's */
    uint8_t pool;    /* the pool may take it (zswap.h) */
    uint8_t pooled;  /* the pool took it, in place of a write */
    uint8_t refused; /* the pool refused it: it is not offered again */
    uint8_t only;    /* it may go to the pool alone (`mem_pool_only`) */
};

static struct job _jobs[BATCH];
static uint32_t _taken; /* the jobs of the pass under way, whose frames it holds */

/**
 * Settle frame `j` after a look or a write, with the lock held: it leaves
 * the cache when no entry names its slot (SC_DROP), or when it is written,
 * no entry maps it and nothing holds it but the cache and the writer's pass,
 * the slot keeping its page; a frame that is unmapped and written but held
 * for now goes back on the ring, for a later pass. One still dirty goes back
 * there too, for another try, but for one that the pool alone may have, which
 * stays in the cache off the ring until `kept_offer` finds it, so that the ring
 * has room for what the disk takes. 1 when the cache's reference is the
 * caller's to drop.
 */
static int settle(const struct job *j)
{
    uint32_t f = j->frame;
    uint8_t st;

    if (_cache_slot[f] != j->slot) {
        return 0;
    }
    st = _cache_state[f];
    if (st & (SC_READING | SC_WRITING)) {
        return 0;
    }
    if ((st & SC_DROP) || map_count(map_of(j->slot)) == 0) {
        cache_remove(f);
        return 1;
    }
    if (st & SC_DIRTY) {
        if (j->only) {
            _kept = 2;
        } else {
            ring_push(f, j->slot); /* a failed write: tried again */
        }
        return 0;
    }
    if (j->mapped == 0) {
        if (paging_frame_refs((uintptr_t)f * PAGE_SIZE) == 2) {
            evicted(f);
            cache_remove(f);
            return 1;
        }
        ring_push(f, j->slot);
    }
    return 0;
}

/**
 * Whether frame `f` of slot `s` may go to the pool: dirty, neither read nor
 * written now, named by an entry, not refused by the pool before unless it may
 * go nowhere else (`mem_pool_only`), and of an area that takes pages, while the
 * pool is on. The lock is held.
 */
static int pool_may_take(uint32_t f, swap_slot_t s)
{
    uint8_t st = _cache_state[f];

    return _cache_slot[f] == s && (st & SC_DIRTY) && !(st & (SC_READING | SC_WRITING | SC_DROP)) &&
           map_count(map_of(s)) > 0 && (swap_areas[SWAP_AREA_OF(s)].flags & SWAP_AREA_WRITE) &&
           zswap_enabled() && (!(st & SC_NOPOOL) || mem_pool_only(swap_slot_group(s)));
}

static int pool_store(swap_slot_t s, uintptr_t phys, int admitted);

/**
 * Settle frame `f` of slot `s`, which reclaim has just taken from every entry:
 * give its page to the pool when it may go there, as a write the writer would
 * make, then let the frame go as the writer does after a write (`settle`), so
 * that reclaim has it back at once, as Linux's pageout has a folio back from
 * zswap_store. A page the pool does not take stays queued for the writer, or in
 * the cache when it may go to the pool alone. Nothing holds the frame for the
 * caller: one whose entries went meanwhile, and its slot with them, may be
 * free, and is left alone. 1 when the frame was freed here.
 */
static int reclaim_settle(uint32_t f, swap_slot_t s)
{
    uintptr_t phys = (uintptr_t)f * PAGE_SIZE;
    struct job j;
    uint32_t flags;
    int drop;

    k_memset(&j, 0, sizeof(j));
    j.frame = f;
    j.slot = s;
    if (!frame_get(phys)) { /* the pass's, as the writer takes one */
        return 0;
    }
    flags = spin_lock_irqsave(&swap_lock);
    j.only = (uint8_t)mem_pool_only(swap_slot_group(s));
    j.pool = (uint8_t)pool_may_take(f, s);
    if (j.pool) {
        _cache_state[f] = (uint8_t)((_cache_state[f] & ~SC_DIRTY) | SC_WRITING);
        _writing++;
    }
    spin_unlock_irqrestore(&swap_lock, flags);
    if (j.pool) {
        j.status = pool_store(s, phys, j.only);
        j.pooled = j.status == 0;
        j.refused = j.status != 0 && j.status != -EAGAIN;
    }
    flags = spin_lock_irqsave(&swap_lock);
    if (j.pool) {
        _writing--;
        _cache_state[f] &= (uint8_t)~SC_WRITING;
        if (j.pooled) {
            _cache_state[f] &= (uint8_t)~SC_ERROR;
            _progress++;
        } else {
            _cache_state[f] |= (uint8_t)(SC_DIRTY | (j.refused ? SC_NOPOOL : 0u));
        }
    }
    drop = settle(&j);
    spin_unlock_irqrestore(&swap_lock, flags);
    if (j.pooled) {
        wq_wake_all(&_progress_wq);
    }
    if (drop) {
        frame_unref(phys);
    }
    return frame_unref(phys) == 0;
}

/** Order the jobs to write by slot, so that neighbours meet. */
static void jobs_sort(struct job *jobs, uint32_t n)
{
    uint32_t i, k;

    for (i = 1; i < n; i++) {
        struct job t = jobs[i];

        for (k = i; k > 0 && jobs[k - 1].slot > t.slot; k--) {
            jobs[k] = jobs[k - 1];
        }
        jobs[k] = t;
    }
}

/**
 * Write the run of `n` jobs from `jobs`, sorted by slot, in one request of
 * the `span` slots from the first job's on, which lie one after another on
 * one area and on its device: each frame is copied into the writer's
 * buffer at its slot's place, encrypted when the area has a key, a slot
 * between two jobs being a spare one written as zeroes (`run_gap`), and the
 * request copies the buffer again into its own. The frames do not change
 * meanwhile: no entry maps them writable (swap.h). The request is
 * `BLOCK_REQ_VOLATILE`: swap's pages need not outlive a power loss, so no
 * flush of the disk's cache follows it, as none follows Linux's swap
 * writes, and a flush after each run held the writer to about 150 pages a
 * second under QEMU's IDE disk. Sets each job's status.
 *
 * Each frame is mapped on this processor alone (`kmap_cpu`), with
 * interrupts off for its copy. A slot of `kmap_temp` may need a sweep,
 * which drops every processor's translations and waits for each to answer,
 * for as long as a virtual processor is not run.
 */
static void write_run(struct job *jobs, uint32_t n, uint32_t span)
{
    const struct swap_area *a = &swap_areas[SWAP_AREA_OF(jobs[0].slot)];
    uint64_t lba = swap_area_lba(a, SWAP_PAGE_OF(jobs[0].slot));
    uint32_t i, k = 0, flags;
    int rc;

    for (i = 0; i < span; i++) {
        uint8_t *dst = _buffer + (size_t)i * PAGE_SIZE;
        void *src;

        if (k == n || jobs[k].slot != jobs[0].slot + i) {
            k_memset(dst, 0, PAGE_SIZE);
            continue;
        }
        src = kmap_cpu((uintptr_t)jobs[k].frame * PAGE_SIZE, &flags);
        if (a->xts) {
            aes_xts_encrypt(a->xts, lba + (uint64_t)i * (PAGE_SIZE / BLOCK_SECTOR_SIZE), dst, src,
                            PAGE_SIZE);
        } else {
            k_memcpy(dst, src, PAGE_SIZE);
        }
        kunmap_cpu(src, flags);
        k++;
    }
    rc = lba ? block_request_flags(a->dev, 1, lba, span * (PAGE_SIZE / BLOCK_SECTOR_SIZE), _buffer,
                                   BLOCK_REQ_VOLATILE)
             : -EIO;
    for (i = 0; i < n; i++) {
        jobs[i].status = rc;
    }
    if (rc != 0) {
        klog(KLOG_ERR, "swap", "write: %u slots at slot %u of area %d: error %d", (unsigned)span,
             (unsigned)SWAP_PAGE_OF(jobs[0].slot), SWAP_AREA_OF(jobs[0].slot), rc);
    }
}

/**
 * The spare slots between job `a`'s slot and job `b`'s, later on the same
 * area, that a run of `a` may cross to take in `b`, or -1 when it may not:
 * when they are more than GAP_MOST, when a slot of them or `b`'s does not
 * follow the one before on the device, or when one of them is not spare. A
 * slot is spare when its page on the device is never read: it is free, or
 * no entry names it, or the pool holds its page, which a fault loads from
 * the pool and marks dirty and which the pool writes back to the slot
 * before letting it go (`pool_unload`). Only the writer writes a slot, so
 * none becomes one whose page is on the device before the run is written.
 * Takes the lock.
 */
static int run_gap(const struct job *a, const struct job *b)
{
    const struct swap_area *area = &swap_areas[SWAP_AREA_OF(a->slot)];
    uint64_t lba = swap_area_lba(area, SWAP_PAGE_OF(a->slot));
    uint32_t gap, i, flags;
    int spare = 1;

    if (SWAP_AREA_OF(b->slot) != SWAP_AREA_OF(a->slot) || b->slot <= a->slot ||
        b->slot - a->slot - 1u > GAP_MOST) {
        return -1;
    }
    gap = b->slot - a->slot - 1u;
    flags = spin_lock_irqsave(&swap_lock);
    for (i = 1; i <= gap + 1u && spare; i++) {
        swap_slot_t s = a->slot + i;
        const uint16_t *m = map_of(s);

        spare = swap_area_lba(area, SWAP_PAGE_OF(s)) ==
                    lba + (uint64_t)i * (PAGE_SIZE / BLOCK_SECTOR_SIZE) &&
                (i > gap || (m && *m != SWAP_MAP_BAD && (map_count(m) == 0 || zswap_holds(s))));
    }
    spin_unlock_irqrestore(&swap_lock, flags);
    return spare ? (int)gap : -1;
}

/**
 * Put every frame of the cache that no entry maps and that is not on the
 * ring there, after the ring had no room for one (`_ring_lost`). The lock
 * is held.
 */
static void ring_refill(void)
{
    uint32_t f;

    _ring_lost = 0;
    for (f = 1; f < _cache_frames && _ring_count < RING_SIZE; f++) {
        if (_cache_slot[f] && !(_cache_state[f] & (SC_QUEUED | SC_READING | SC_WRITING))) {
            ring_push(f, _cache_slot[f]);
        }
    }
    if (f < _cache_frames) {
        _ring_lost = 1;
    }
}

/** Count progress and wake who waits for it (`swap_writeback_wait`). A
 * reclaimer counts beside the writer (`reclaim_settle`), hence the lock: a
 * count lost would leave a waiter asleep to its deadline. */
static void progress_made(void)
{
    uint32_t flags = spin_lock_irqsave(&swap_lock);

    _progress++;
    spin_unlock_irqrestore(&swap_lock, flags);
    wq_wake_all(&_progress_wq);
}

/** Take up to BATCH frames from the ring into `_jobs`, each with a
 * reference of the pass's: the count taken. */
static uint32_t jobs_take(void)
{
    uint32_t n = 0, flags = spin_lock_irqsave(&swap_lock);

    if (_ring_lost && _ring_count < RING_SIZE / 2u) {
        ring_refill();
    }
    while (_ring_count && n < BATCH) {
        struct ring_entry e = _ring[_ring_head];

        _ring_head = (_ring_head + 1u) % RING_SIZE;
        _ring_count--;
        if (_cache_slot[e.frame] != e.slot || !(_cache_state[e.frame] & SC_QUEUED)) {
            continue; /* the frame left the cache, or this entry is a stale one */
        }
        _cache_state[e.frame] &= (uint8_t)~SC_QUEUED;
        frame_ref((uintptr_t)e.frame * PAGE_SIZE); /* the pass's, across the lock's gaps */
        k_memset(&_jobs[n], 0, sizeof(_jobs[n]));
        _jobs[n].frame = e.frame;
        _jobs[n].slot = e.slot;
        n++;
    }
    _taken = n;
    spin_unlock_irqrestore(&swap_lock, flags);
    return n;
}

/**
 * Give each of the `w` jobs of `writes` that may go to the pool to it, write
 * the rest in runs of neighbouring slots, but for those that may go to the pool
 * alone and stay dirty, with the lock let go, since the pool compresses and
 * each request sleeps, then settle each, adding to
 * `drop` the frames whose cache reference is to be dropped (`settle`).
 * Returns the writes that failed.
 */
static uint32_t jobs_write(struct job *writes, uint32_t w, uint32_t *drop, uint32_t *drops)
{
    uint32_t i, run, span, flags, errors = 0, disk = 0;
    int gap;
    struct job t;

    for (i = 0; i < w; i++) {
        struct job *j = &writes[i];

        if (j->pool) {
            j->status = pool_store(j->slot, (uintptr_t)j->frame * PAGE_SIZE, 0);
            j->pooled = j->status == 0;
            j->refused = j->status != 0 && j->status != -EAGAIN;
            j->status = 0;
        }
        if (!j->pooled && !j->only) { /* the disk's go first */
            t = writes[disk];
            writes[disk] = *j;
            *j = t;
            disk++;
        }
    }
    if (disk < w) {
        progress_made();
    }
    jobs_sort(writes, disk);
    for (i = 0; i < disk; i += run) {
        span = 1;
        for (run = 1; i + run < disk; run++) {
            gap = run_gap(&writes[i + run - 1], &writes[i + run]);
            if (gap < 0 || span + (uint32_t)gap + 1u > RUN_MOST) {
                break;
            }
            span += (uint32_t)gap + 1u;
        }
        write_run(&writes[i], run, span);
        if (writes[i].status == 0) {
            progress_made(); /* a slow device's pass lasts seconds; a run is less */
        }
    }
    for (i = 0; i < w; i++) {
        writes[i].mapped = (int)rmap_mapcount((uintptr_t)writes[i].frame * PAGE_SIZE);
    }
    flags = spin_lock_irqsave(&swap_lock);
    for (i = 0; i < w; i++) {
        struct job *j = &writes[i];

        _writing--;
        _cache_state[j->frame] &= (uint8_t)~SC_WRITING;
        if (j->only && !j->pooled) {
            _cache_state[j->frame] |= SC_DIRTY;
        } else if (j->status != 0) {
            _cache_state[j->frame] |= SC_DIRTY | SC_ERROR;
            _write_errors++;
            errors++;
        } else {
            _cache_state[j->frame] &= (uint8_t)~SC_ERROR;
            if (!j->pooled) {
                _pswpout++;
                mem_swap_count(swap_slot_group(j->slot), MEM_SWAP_OUT, 1);
            }
        }
        if (j->refused) {
            _cache_state[j->frame] |= SC_NOPOOL;
        }
        if (settle(j)) {
            drop[(*drops)++] = j->frame;
        }
    }
    spin_unlock_irqrestore(&swap_lock, flags);
    return errors;
}

/**
 * Bring slot `s`'s page from the pool into the frame `phys`, a new frame of
 * the caller's, and queue it in the cache to be written to its slot, as
 * Linux's zswap_writeback_entry reads an entry into the swap cache and
 * writes it: the frame is marked as being read while the pool decompresses
 * into it, so that a fault on the slot waits for it and then maps it, and
 * then dirty and kept from the pool. 0; -EBUSY when the cache has a frame of
 * the slot, no entry names it, or it has become the slot of a group whose pages
 * the pool alone may have; -ENOENT or -EIO when the pool no longer has the page
 * or cannot decompress it. The frame is the cache's or free after.
 */
static int pool_unload(swap_slot_t s, uintptr_t phys)
{
    uint32_t f = (uint32_t)(phys / PAGE_SIZE), flags;
    uint16_t *m;
    int rc, drop = 0;

    flags = spin_lock_irqsave(&swap_lock);
    m = map_of(s);
    if (!m || map_count(m) == 0 || cache_find(s) || mem_pool_only(swap_slot_group(s))) {
        spin_unlock_irqrestore(&swap_lock, flags);
        free_frame(phys);
        return -EBUSY;
    }
    cache_insert(f, s, SC_READING); /* the frame's reference is the cache's */
    *m |= SWAP_MAP_CACHE;
    spin_unlock_irqrestore(&swap_lock, flags);

    rc = zswap_load(s, phys, 1);

    flags = spin_lock_irqsave(&swap_lock);
    _cache_state[f] &= (uint8_t)~SC_READING;
    if (rc > 0 && !(_cache_state[f] & SC_DROP)) {
        _cache_state[f] |= SC_DIRTY | SC_NOPOOL;
        ring_push(f, s);
    } else {
        cache_remove(f);
        drop = 1;
    }
    spin_unlock_irqrestore(&swap_lock, flags);
    wq_wake_all(&_read_wq);
    if (drop) {
        frame_unref(phys);
    }
    return !drop ? 0 : rc < 0 ? rc : -ENOENT;
}

/** Move the page of slot `s`, which the pool chose for its write-back, into the
 * cache for the writer (`pool_unload`). It takes a frame until its write, which
 * a reclaimer may take from the reserve. 0; -ENOMEM with no frame, or
 * `pool_unload`'s error. */
static int pool_move(swap_slot_t s)
{
    uintptr_t phys = alloc_frame();
    int rc = phys == 0 ? -ENOMEM : pool_unload(s, phys);

    if (rc != 0) {
        zswap_writeback_failed();
    }
    return rc;
}

/** The `in` of a write-back from one memory group, the one whose id `arg`
 * points to. */
static int group_is(int group, const void *arg)
{
    return group == *(const int *)arg;
}

/** Whether the pool may have another page of memory group `id`, as Linux's
 * zswap_store asks: the group and those above it are below their
 * memory.zswap.max, or the oldest page of the group's makes room for it
 * (shrink_memcg), which its writeback must allow, and its second chance, and a
 * disk that keeps up. */
static int pool_group_room(int id)
{
    int room = mem_pool_room(id);
    swap_slot_t s;
    uint32_t len;

    if (room == 0 && _ring_count < POOL_AHEAD) {
        s = zswap_oldest_in(group_is, &id, 0, &len);
        return s && pool_move(s) == 0;
    }
    return room > 0;
}

/** Give the pool the page of slot `s` in the frame `phys`, as `zswap_store`
 * does, with -ENOSPC also when its memory group has no room there. A page that
 * was `admitted` has been judged (`pool_admits`). */
static int pool_store(swap_slot_t s, uintptr_t phys, int admitted)
{
    if (!admitted && zswap_enabled() && !pool_group_room(swap_slot_group(s))) {
        return -ENOSPC;
    }
    return zswap_store(s, phys, admitted);
}

/**
 * Move up to CLUSTER of the pool's oldest pages into the cache for this
 * pass to write to their slots, while the pool is to write back after it
 * filled (`zswap_oldest`), as Linux's shrink_worker writes zswap's oldest
 * entries back. Returns the pages moved.
 */
static uint32_t pool_writeback(void)
{
    uint32_t moved = 0, n;

    for (n = 0; n < CLUSTER && _ring_count + 2u * CLUSTER < RING_SIZE; n++) {
        swap_slot_t s = zswap_oldest();
        int rc = s ? pool_move(s) : -ENOMEM;

        if (rc == -ENOMEM) {
            break;
        }
        moved += rc == 0;
    }
    return moved;
}

/** Linux's zswap_shrinker_scan, but that it waits where that would submit its
 * writes one by one: the frames the pages are moved to are charged to nobody
 * until the writer has them on the disk, so that no more than POOL_AHEAD may
 * wait there. */
uint32_t swap_pool_reclaim(int (*in)(int group, const void *arg), const void *arg, uint32_t looks,
                           uint32_t pages)
{
    uint32_t bytes = 0, n, failed = 0, len;

    for (n = 0; pages ? bytes < pages * PAGE_SIZE && failed < CLUSTER : n < looks; n++) {
        swap_slot_t s;
        int rc;

        if (_ring_count >= POOL_AHEAD) {
            if (signal_kill_pending() || !swap_writeback_wait()) {
                break;
            }
            failed++;
            continue;
        }
        s = zswap_oldest_in(in, arg, pages != 0, &len);
        if (len == 0) {
            break;
        }
        rc = s ? pool_move(s) : 0;
        if (rc == -ENOMEM) {
            break;
        }
        bytes += s && rc == 0 ? len : 0;
        failed += rc != 0;
    }
    if (bytes) {
        writer_kick();
    }
    return (bytes + PAGE_SIZE - 1u) / PAGE_SIZE;
}

/** Put the frames that the pool refused and that may go nowhere else on the
 * ring again, to be offered once more, until it is half full: KEPT_SCAN frames
 * of memory at a time, and round once more after the last such refusal. */
static void kept_offer(void)
{
    uint32_t n, flags, f;

    for (n = 0; _kept && n < KEPT_SCAN && _ring_count < RING_SIZE / 2u;) {
        flags = spin_lock_irqsave(&swap_lock);
        do {
            f = ++_kept_at;
            if (f >= _cache_frames) {
                _kept_at = 0;
                _kept--;
                break;
            }
            if (_cache_slot[f] && (_cache_state[f] & SC_DIRTY) &&
                !(_cache_state[f] & (SC_READING | SC_WRITING)) &&
                !rmap_mapped((uintptr_t)f * PAGE_SIZE)) {
                ring_push(f, _cache_slot[f]);
            }
        } while (++n % KEPT_HOLD != 0);
        spin_unlock_irqrestore(&swap_lock, flags);
    }
}

/**
 * One pass of the writer: move the pool's oldest pages into the cache while
 * the pool is to write back, take up to BATCH frames from the ring, give
 * the dirty ones to the pool or write them in runs of neighbouring slots,
 * and let go of each that is written and that nothing maps. 1 when it
 * moved, wrote or freed a frame.
 */
static int writer_pass(void)
{
    uint32_t moved, n, w = 0, i, flags, freed = 0, errors = 0;
    uint32_t drop[BATCH];
    uint32_t drops = 0;
    struct job writes[BATCH];

    moved = pool_writeback();
    n = jobs_take();
    if (n == 0) {
        return moved > 0;
    }
    for (i = 0; i < n; i++) {
        _jobs[i].mapped = (int)rmap_mapcount((uintptr_t)_jobs[i].frame * PAGE_SIZE);
    }
    /* Choose the writes; settle the rest. */
    flags = spin_lock_irqsave(&swap_lock);
    for (i = 0; i < n; i++) {
        struct job *j = &_jobs[i];
        uint8_t st = _cache_state[j->frame];

        j->only = (uint8_t)mem_pool_only(swap_slot_group(j->slot));
        if (_cache_slot[j->frame] == j->slot && (st & SC_DIRTY) &&
            !(st & (SC_DROP | SC_READING | SC_WRITING)) && map_count(map_of(j->slot)) > 0) {
            j->pool = (uint8_t)pool_may_take(j->frame, j->slot);
            _cache_state[j->frame] = (uint8_t)((st & ~SC_DIRTY) | SC_WRITING);
            writes[w++] = *j;
            _writing++;
        } else if (settle(j)) {
            drop[drops++] = j->frame;
        }
    }
    spin_unlock_irqrestore(&swap_lock, flags);
    if (w) {
        errors = jobs_write(writes, w, drop, &drops);
    }
    for (i = 0; i < drops; i++) {
        frame_unref((uintptr_t)drop[i] * PAGE_SIZE);
    }
    for (i = 0; i < n; i++) {
        freed += frame_unref((uintptr_t)_jobs[i].frame * PAGE_SIZE) == 0;
    }
    flags = spin_lock_irqsave(&swap_lock);
    _taken = 0;
    spin_unlock_irqrestore(&swap_lock, flags);
    if (freed) {
        progress_made();
    }
    return moved || w > errors || freed || drops;
}

/**
 * The writer's thread: passes while they write or free frames, then a wait for
 * a kick or a second, after which it looks again, for frames the reverse map
 * queued without a kick and for writes that failed, so that a disk that refuses
 * every write is asked once a second, as the pool is for the pages it refused
 * that may go nowhere else (`kept_offer`). `swap_lock` guards the cache and the
 * ring, the pool has its own, the jobs and the buffer are the writer's alone,
 * and an area stays while a frame of it is in the cache, as each is until its
 * write is settled, which swapoff waits for (`swap_area_drain`).
 *
 * It is marked as inside a call while it passes, as the flusher is
 * (fs/writeback.c), so that a disk sleeps it for each answer: outside a
 * call an IDE disk is polled with the processor held, which on one
 * processor starves the faults whose pages it writes, and a disk that
 * cannot be polled stops the kernel (`block_request`). Its passes count as
 * a stall of memory in /proc/pressure, as kswapd's pageout does in Linux.
 */
static void writer_main(void)
{
    uint64_t deadline, offer = 0;
    unsigned long pflags;

    arch_irq_enable();
    current_proc->reclaiming++; /* its requests may take from the reserve */
    for (;;) {
        _kicked = 0;
        current_proc->in_syscall = 1;
        sched_mb();
        psi_memstall_enter(&pflags);
        if (_kept && tick_count() >= offer) {
            kept_offer();
            offer = tick_count() + TICK_HZ;
        }
        while (writer_pass() > 0) {
            sched_give_way();
        }
        psi_memstall_leave(&pflags);
        current_proc->in_syscall = 0;
        sched_mb();
        deadline = tick_count() + TICK_HZ;
        current_proc->wakeup_tick = deadline;
        (void)wq_wait_event_idle(&_writer_wq, writer_due, &deadline);
        current_proc->wakeup_tick = 0;
    }
}

/** The condition of `swap_writeback_wait`: a run written or a frame freed
 * since `*arg`, or its deadline. */
static int progress_seen(void *arg)
{
    const uint64_t *w = arg;

    return _progress != (uint32_t)w[0] || tick_count() >= w[1];
}

int swap_writeback_wait(void)
{
    uint64_t w[2];

    if (!_writer || !current_proc || (_ring_count == 0 && _writing == 0)) {
        return 0;
    }
    w[0] = _progress;
    w[1] = tick_count() + TICK_HZ;
    current_proc->wakeup_tick = w[1];
    writer_kick();
    (void)wq_wait_event_nointr(&_progress_wq, progress_seen, w);
    current_proc->wakeup_tick = 0;
    return _progress != (uint32_t)w[0];
}

/** What `swap_pending_in` asks of the frame `f`, with the last group asked for
 * in `*last` and its answer in `*in_last`, since neighbours on the ring are
 * mostly one group's. */
static int frame_in(uint32_t f, int (*in)(int group, const void *arg), const void *arg, int *last,
                    int *in_last)
{
    int id = paging_frame_group((uintptr_t)f * PAGE_SIZE);

    if (id != *last) {
        *last = id;
        *in_last = in(id, arg);
    }
    return *in_last;
}

int swap_pending_in(int (*in)(int group, const void *arg), const void *arg)
{
    uint32_t flags, i;
    int found, last = -1, in_last = 0;

    if (!_cache_slot) {
        return 0;
    }
    flags = spin_lock_irqsave(&swap_lock);
    found = _ring_lost || _ring_count >= RING_SIZE - CLUSTER;
    for (i = 0; i < _taken && !found; i++) {
        found = frame_in(_jobs[i].frame, in, arg, &last, &in_last);
    }
    for (i = 0; i < _ring_count && !found; i++) {
        const struct ring_entry *e = &_ring[(_ring_head + i) % RING_SIZE];

        found = _cache_slot[e->frame] == e->slot && frame_in(e->frame, in, arg, &last, &in_last);
    }
    spin_unlock_irqrestore(&swap_lock, flags);
    return found;
}

int swap_setup(void)
{
    size_t frames = _frames_number;
    uint32_t buckets = 1, ring_pages, bucket_pages, frame_pages, state_pages;
    struct ring_entry *ring;
    uint8_t *buffer, *state;
    uint32_t *bucket, *next, *slots;
    process_t *writer;

    if (_cache_slot) {
        return 0;
    }
    while (buckets < frames / 4u) {
        buckets <<= 1;
    }
    ring_pages = (uint32_t)((RING_SIZE * sizeof(*ring) + PAGE_SIZE - 1) / PAGE_SIZE);
    bucket_pages = (uint32_t)((buckets * sizeof(uint32_t) + PAGE_SIZE - 1) / PAGE_SIZE);
    frame_pages = (uint32_t)((frames * sizeof(uint32_t) + PAGE_SIZE - 1) / PAGE_SIZE);
    state_pages = (uint32_t)((frames + PAGE_SIZE - 1) / PAGE_SIZE);
    ring = kalloc_pages(ring_pages, NULL);
    buffer = kalloc_pages(RUN_MOST, NULL);
    bucket = kalloc_pages(bucket_pages, NULL);
    next = kalloc_pages(frame_pages, NULL);
    state = kalloc_pages(state_pages, NULL);
    slots = kalloc_pages(frame_pages, NULL);
    if (!ring || !buffer || !bucket || !next || !state || !slots) {
        klog(KLOG_ERR, "swap", "setup: no room in the heap for the cache of %lu frames",
             (unsigned long)frames);
        goto fail;
    }
    k_memset(bucket, 0, (size_t)buckets * sizeof(uint32_t));
    k_memset(next, 0, frames * sizeof(uint32_t));
    k_memset(state, 0, frames);
    k_memset(slots, 0, frames * sizeof(uint32_t));
    wait_queue_init_named(&_writer_wq, "swap_writer_wq");
    wait_queue_init_named(&_read_wq, "swap_read_wq");
    wait_queue_init_named(&_progress_wq, "swap_progress_wq");
    writer = kthread_create("swapwrite", writer_main);
    if (!writer) {
        klog(KLOG_ERR, "swap", "setup: no record or stack for the writer");
        goto fail;
    }
    _ring = ring;
    _buffer = buffer;
    _buckets = bucket;
    _cache_next = next;
    _cache_state = state;
    _bucket_mask = buckets - 1u;
    _cache_frames = frames;
    _writer = writer;
    rcu_assign_pointer(_cache_slot, slots); /* last: `swap_cache_has` looks at it */

    (void)shmem_swap_setup(frames); /* which logs a failure: shmem stays in memory */
    return 0;

fail:
    if (ring) {
        kfree_pages(ring, ring_pages);
    }
    if (buffer) {
        kfree_pages(buffer, RUN_MOST);
    }
    if (bucket) {
        kfree_pages(bucket, bucket_pages);
    }
    if (next) {
        kfree_pages(next, frame_pages);
    }
    if (state) {
        kfree_pages(state, state_pages);
    }
    if (slots) {
        kfree_pages(slots, frame_pages);
    }
    return -ENOMEM;
}

void swap_area_publish(int index)
{
    uint32_t flags = spin_lock_irqsave(&swap_lock);

    swap_areas[index].flags = SWAP_AREA_USED | SWAP_AREA_WRITE;
    _active++;
    lru_set_anon_reclaim(swap_reclaim);
    spin_unlock_irqrestore(&swap_lock, flags);
}

/** Set whether the area at `index` takes pages, and in the same step whether
 * reclaim may send any page to swap, which a swapon decides beside this. */
static void area_write(int index, int write)
{
    uint32_t flags = spin_lock_irqsave(&swap_lock);
    struct swap_area *a = &swap_areas[index];

    if (write && !(a->flags & SWAP_AREA_WRITE)) {
        a->flags |= SWAP_AREA_WRITE;
        _active++;
    } else if (!write && (a->flags & SWAP_AREA_WRITE)) {
        a->flags &= ~SWAP_AREA_WRITE;
        _active--;
    }
    lru_set_anon_reclaim(_active ? swap_reclaim : NULL);
    spin_unlock_irqrestore(&swap_lock, flags);
}

/** The slots of the area at `index` still in use. */
static uint32_t area_inuse(int index)
{
    uint32_t flags = spin_lock_irqsave(&swap_lock);
    uint32_t n = swap_areas[index].inuse;

    spin_unlock_irqrestore(&swap_lock, flags);
    return n;
}

/** Queue every frame of the cache on the area at `index` for the writer,
 * which lets go of those no entry names. */
static void area_flush_cache(int index)
{
    uint32_t flags = spin_lock_irqsave(&swap_lock);
    uint32_t f;

    for (f = 1; f < _cache_frames; f++) {
        if (_cache_slot[f] && SWAP_AREA_OF(_cache_slot[f]) == index &&
            !(_cache_state[f] & SC_READING)) {
            ring_push(f, _cache_slot[f]);
        }
    }
    spin_unlock_irqrestore(&swap_lock, flags);
    writer_kick();
}

/* The mark of the last pass of any swapoff (`struct space_walk`), counted
 * across calls so that one call's marks never pass a space over in the
 * next; swapoff's mutex keeps one call at a time. */
static uint32_t _drain_mark;

int swap_area_drain(int index)
{
    uint32_t pass = 0;
    int rc = 0;

    area_write(index, 0);
    current_proc->swapoff++; /* no reserve and no victim for the pages read back */
    while (area_inuse(index) != 0) {
        struct space_walk w;
        struct mm *mm;

        if (signal_pending()) {
            rc = -EINTR;
            break;
        }
        pass++;
        _drain_mark = SPACE_MARK_NEXT(_drain_mark);
        space_walk_begin(&w, offsetof(struct mm, swap_pass), _drain_mark, mm_put);
        while (rc == 0 && (mm = space_walk_next(&w)) != NULL) {
            rc = paging_swap_unuse(mm, index);
        }
        space_walk_end(&w);
        if (rc == 0) {
            rc = shmem_swap_unuse(index);
        }
        if (rc != 0) {
            break;
        }
        area_flush_cache(index);
        if (area_inuse(index) != 0) {
            (void)swap_writeback_wait();
        }
        if (pass > 64 && area_inuse(index) != 0) {
            klog(KLOG_WARN, "swap", "off: area %d keeps %u slots after %u passes", index,
                 (unsigned)area_inuse(index), (unsigned)pass);
            rc = -EBUSY;
            break;
        }
    }
    current_proc->swapoff--;
    if (rc != 0) {
        area_write(index, 1);
    }
    return rc;
}

void swap_area_forget(int index)
{
    uint32_t flags = spin_lock_irqsave(&swap_lock);
    int i, prio = swap_areas[index].prio;

    swap_areas[index].flags = 0;
    zswap_area_off(index);
    for (i = 0; prio < 0 && i < SWAP_AREAS; i++) {
        if ((swap_areas[i].flags & SWAP_AREA_USED) && swap_areas[i].prio < prio) {
            swap_areas[i].prio++;
        }
    }
    spin_unlock_irqrestore(&swap_lock, flags);
}
