/*
 * lru.c: the page lists and their scans, as lru.h says.
 */

#include "lru.h"

#include "filemap.h"
#include "kheap.h"
#include "paging.h"
#include "pressure.h"
#include "rmap.h"
#include "swap.h"
#include "../klog.h"
#include "../lib/kirq.h"
#include "../lib/kstring.h"
#include "../lib/lockdep.h"
#include "../lib/spinlock.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/smp.h"
#include "../timer.h"

/* A frame's state byte: the list it is on, plus one, or 0 for none, or
 * LRU_TAKEN while a scan holds it off every list; Linux's PG_referenced,
 * which the scan of an inactive list sets on a page it keeps; whether
 * the page is swap-backed, which the anonymous lists set and the file
 * lists clear, so that a page on the unevictable list or a scan's goes
 * back to a list of its kind; Linux's PG_workingset, set when the page
 * joins an active list and kept until it leaves the lists; on a frame on
 * no list, that it joins an active list with its first entry, since its
 * page came back soon after an eviction (`lru_refault`); and that a file
 * in memory holds it, so that it stays on its list when its last entry
 * goes (`lru_hold`). */
#define LRU_LIST_MASK  0x07u
#define LRU_TAKEN      0x07u
#define LRU_REFERENCED 0x08u
#define LRU_ANON       0x10u
#define LRU_WORKINGSET 0x20u
#define LRU_ACTIVATE   0x40u
#define LRU_HELD       0x80u

/* The pages a scan looks at, at the least, as Linux's SWAP_CLUSTER_MAX. */
#define LRU_BATCH 32u

/* The pages reclaim tries between two flushes of its unmap batch, at which
 * kswapd also gives other threads a turn at the big lock (`lru_shrink`).
 * A scan lets other threads have the lock at least every LRU_BATCH pages it
 * looks at, tried or not, as Linux's scans reschedule (`scan_break`). */
#define LRU_GIVE_WAY 4u

/* The pages of the unevictable list a scan puts back on the inactive list
 * to be looked at again, when the others gave too little. */
#define LRU_RESCUE 16u

/* The share of the heap's region the shadow table may take at most: a
 * sixteenth. On x86-64, whose region is an eighth of memory, two slots for
 * each frame always fit, a 256th of memory; on i686 the table takes at most
 * 16 MiB of the region's 256 MiB. */
#define LRU_SHADOWS_SHARE 16u

/* The bits below the clock in a shadow's value (LRU_SHADOW_*, lru.h). */
#define SHADOW_CLOCK 2

/* Linux's DEF_PRIORITY: a list shorter than 1 << LRU_PRIORITY pages counts
 * as empty to `lru_file_share`, as Linux's first passes scan a list's size
 * shifted right by it. */
#define LRU_PRIORITY 12

/* Linux's MAX_SWAPPINESS: the weights of the two kinds add up to it. */
#define LRU_WEIGHTS 200u

/* How often at most `lru_snapshot_refaults` takes its snapshot: 2 s, as
 * Linux flushes the counts that prepare_scan_control reads at most every
 * FLUSH_TIME, so that a refault within the last seconds counts as one since
 * the snapshot however often reclaim ends. */
#define LRU_SNAPSHOT_TICKS (2u * TICK_HZ)

/* What a scan does with a page it took. */
#define TO_INACTIVE 0
#define TO_ACTIVE   1
#define TO_LOCKED   2
#define GONE        3

/* Each frame's neighbours on its list, by frame number, 0 for none: frame 0
 * is never a user page. */
struct lru_link {
    uint32_t prev;
    uint32_t next;
};

/* A list: its head, where pages join, and its tail, where scans take them. */
struct lru_list {
    uint32_t head;
    uint32_t tail;
    size_t count;
};

static struct lru_link *_links;
static uint8_t *_state;
static size_t _frame_count;
static struct lru_list _lists[LRU_LISTS];
static struct lru_counts _events; /* the events alone; the sizes are `_lists` */
static int (*_anon_reclaim)(uintptr_t phys, int *freed);

/* The cost of each kind's reclaim, anonymous [0] and file [1], as lru.h
 * says, Linux's lruvec anon_cost and file_cost; the caches' pages that the
 * last `lru_file_share` was told of, which `note_cost` counts with the
 * lists; and the working set read back, anonymous and file, at the last
 * snapshot and the tick it was taken (`lru_snapshot_refaults`). */
static size_t _cost[2];
static size_t _cache_pages;
static uint64_t _refaults_seen[2];
static uint64_t _refaults_at;

/*
 * The evictions remembered, Linux's shadow entries (mm/workingset.c): for
 * each page evicted, its key, a hash of what names the page, never 0, and
 * the clock when it went. The clock, Linux's nonresident_age, moves at each
 * eviction and at each activation of a page that came back. A page that
 * comes back finds its record and measures how far the clock has moved
 * since: the evictions and activations in between, the refault distance,
 * which against the pages of the active lists tells whether it would have
 * stayed had it been active. A slot keeps the last eviction that hashes to
 * it, as Linux's shadow nodes give way under their own shrinker. NULL when
 * the heap had no room, and nothing is remembered.
 */
struct lru_shadow {
    uint32_t key;
    uint32_t value; /* the clock above SHADOW_CLOCK bits, and LRU_SHADOW_* */
};
static struct lru_shadow *_shadows;
static uint32_t _shadow_mask;
static uint32_t _clock;

/* The lists' lock: the links, the states, the lists and the events. Taken
 * last, under a chain's lock (rmap.c) or the frame allocator's lock
 * (`frame_make_anon`), and it takes no other. */
static struct spinlock lru_lock = SPINLOCK_INIT_NAMED("lru_lock");

static uint32_t lru_shrinker_scan(struct mem_shrinker *s, struct mem_shrink_control *sc);

static struct mem_shrinker _shrinker = MEM_SHRINKER_INIT("lru", NULL, lru_shrinker_scan, NULL);

/** Make the shadow table, two slots for each frame, since a page evicted
 * later takes the slot of any it hashes with, in a power of two of slots
 * within LRU_SHADOWS_SHARE of the heap's region, or none when the heap has
 * no room for it. A refault is recent only within as many evictions as
 * memory holds pages (`shadow_recent`), so a table for fewer forgets the
 * evictions of a working set larger than it, whose faults then count as no
 * stall and no read back, where Linux, whose shadows the page cache and the
 * swap cache keep, finds them. */
static void shadows_init(size_t frames)
{
    uint32_t n = 1, pages;
    uint32_t most =
        kheap_region_pages() / LRU_SHADOWS_SHARE * (PAGE_SIZE / sizeof(struct lru_shadow));
    struct lru_shadow *t;

    while (n < 2 * frames && 2u * n <= most) {
        n <<= 1;
    }
    pages = (uint32_t)((n * sizeof(struct lru_shadow) + PAGE_SIZE - 1) / PAGE_SIZE);
    t = kalloc_pages(pages, NULL);
    if (!t) {
        klog(KLOG_WARN, "lru", "workingset: off: no room in the heap");
        return;
    }
    k_memset(t, 0, (size_t)pages * PAGE_SIZE);
    _shadow_mask = n - 1u;
    _shadows = t;
}

void lru_init(size_t frames)
{
    uint32_t link_pages =
        (uint32_t)((frames * sizeof(struct lru_link) + PAGE_SIZE - 1) / PAGE_SIZE);
    uint32_t state_pages = (uint32_t)((frames + PAGE_SIZE - 1) / PAGE_SIZE);
    struct lru_link *links;
    uint8_t *state;

    if (!rmap_ready() || frames / 2u > 0x7FFFFFFFu) {
        klog(KLOG_WARN, "lru", "off: no reverse map");
        return;
    }
    links = kalloc_pages(link_pages, NULL);
    state = kalloc_pages(state_pages, NULL);
    if (!links || !state) {
        if (links) {
            kfree_pages(links, link_pages);
        }
        if (state) {
            kfree_pages(state, state_pages);
        }
        klog(KLOG_WARN, "lru", "off: no room in the heap for %lu frames", (unsigned long)frames);
        return;
    }
    k_memset(links, 0, (size_t)link_pages * PAGE_SIZE);
    k_memset(state, 0, (size_t)state_pages * PAGE_SIZE);
    shadows_init(frames);
    _links = links;
    _frame_count = frames;
    _state = state; /* last: the hooks look at it */
    mem_shrinker_register(&_shrinker);
}

/** The frame number of `phys` when the lists keep it, or 0. */
static uint32_t frame_of(uintptr_t phys)
{
    size_t frame = phys / PAGE_SIZE;

    return _state && frame > 0 && frame < _frame_count ? (uint32_t)frame : 0;
}

/** The list frame `f` is on, or -1 for none or a scan's; the lock is held. */
static int list_of(uint32_t f)
{
    uint32_t s = _state[f] & LRU_LIST_MASK;

    return s == 0 || s == LRU_TAKEN ? -1 : (int)s - 1;
}

/** Put frame `f`, on no list, at the head of list `l`; the lock is held. */
static void link_head(uint32_t f, int l)
{
    struct lru_list *list = &_lists[l];

    _links[f].prev = 0;
    _links[f].next = list->head;
    if (list->head) {
        _links[list->head].prev = f;
    } else {
        list->tail = f;
    }
    list->head = f;
    list->count++;
    _state[f] = (uint8_t)((_state[f] & ~LRU_LIST_MASK) | (uint32_t)(l + 1));
    if (l == LRU_ACTIVE_ANON || l == LRU_ACTIVE_FILE) {
        _state[f] |= LRU_WORKINGSET;
    }
    if (l == LRU_INACTIVE_ANON || l == LRU_ACTIVE_ANON) {
        _state[f] |= LRU_ANON;
    } else if (l != LRU_UNEVICTABLE) {
        _state[f] &= (uint8_t)~LRU_ANON;
    }
}

/** Take frame `f` off its list `l`, leaving its state; the lock is held. */
static void unlink(uint32_t f, int l)
{
    struct lru_list *list = &_lists[l];
    uint32_t p = _links[f].prev, n = _links[f].next;

    if (p) {
        _links[p].next = n;
    } else {
        list->head = n;
    }
    if (n) {
        _links[n].prev = p;
    } else {
        list->tail = p;
    }
    _links[f].prev = _links[f].next = 0;
    list->count--;
}

/** `lru_add` for frame `f`; the lock is held. */
static void add_locked(uint32_t f, int list)
{
    if ((_state[f] & LRU_LIST_MASK) == 0) {
        int active = (_state[f] & LRU_ACTIVATE) != 0;

        _state[f] &= (uint8_t)(LRU_WORKINGSET | LRU_HELD);
        if (list == RMAP_ANON) {
            link_head(f, active ? LRU_ACTIVE_ANON : LRU_INACTIVE_ANON);
        } else {
            link_head(f, active ? LRU_ACTIVE_FILE : LRU_INACTIVE_FILE);
        }
    }
}

void lru_add(uintptr_t phys, int list)
{
    lru_add_run(&phys, 1, list);
}

void lru_add_run(const uintptr_t *phys, uint32_t n, int list)
{
    uint32_t i, f, flags;

    if (n == 0) {
        return;
    }
    flags = spin_lock_irqsave(&lru_lock);
    for (i = 0; i < n; i++) {
        f = frame_of(phys[i]);
        if (f) {
            add_locked(f, list);
        }
    }
    spin_unlock_irqrestore(&lru_lock, flags);
}

void lru_del(uintptr_t phys)
{
    uint32_t f = frame_of(phys), flags;
    int l;

    if (!f) {
        return;
    }
    flags = spin_lock_irqsave(&lru_lock);
    _events.unmapped++;
    if (_state[f] & LRU_HELD) {
        spin_unlock_irqrestore(&lru_lock, flags); /* a file in memory keeps it listed */
        return;
    }
    l = list_of(f);
    if (l >= 0) {
        unlink(f, l);
    }
    _state[f] = 0; /* a scan's frame too: its put back finds it gone */
    spin_unlock_irqrestore(&lru_lock, flags);
}

void lru_hold(uintptr_t phys)
{
    uint32_t f = frame_of(phys), flags;

    if (!f) {
        return;
    }
    flags = spin_lock_irqsave(&lru_lock);
    _state[f] |= LRU_HELD;
    if ((_state[f] & LRU_LIST_MASK) == 0) {
        int active = (_state[f] & LRU_ACTIVATE) != 0;

        _state[f] &= (uint8_t)(LRU_WORKINGSET | LRU_HELD);
        link_head(f, active ? LRU_ACTIVE_ANON : LRU_INACTIVE_ANON);
    }
    spin_unlock_irqrestore(&lru_lock, flags);
}

void lru_unhold(uintptr_t phys)
{
    uint32_t f = frame_of(phys), flags;

    if (!f) {
        return;
    }
    flags = spin_lock_irqsave(&lru_lock);
    _state[f] &= (uint8_t)~LRU_HELD;
    spin_unlock_irqrestore(&lru_lock, flags);
    if (rmap_mapcount(phys) == 0) {
        lru_del(phys);
    }
}

void lru_mark_accessed(uintptr_t phys)
{
    uint32_t f = frame_of(phys), flags;
    int l;

    if (!f) {
        return;
    }
    flags = spin_lock_irqsave(&lru_lock);
    l = list_of(f);
    if ((l == LRU_INACTIVE_ANON || l == LRU_INACTIVE_FILE) && (_state[f] & LRU_REFERENCED)) {
        unlink(f, l);
        _state[f] &= (uint8_t)~LRU_REFERENCED;
        link_head(f, l == LRU_INACTIVE_ANON ? LRU_ACTIVE_ANON : LRU_ACTIVE_FILE);
        _events.activate++;
    } else if (l >= 0) {
        _state[f] |= LRU_REFERENCED;
    }
    spin_unlock_irqrestore(&lru_lock, flags);
}

void lru_freed(uintptr_t phys)
{
    uint32_t f = frame_of(phys), flags;

    if (!f || _state[f] == 0) {
        return;
    }
    flags = spin_lock_irqsave(&lru_lock);
    if ((_state[f] & LRU_LIST_MASK) == 0) {
        _state[f] = 0;
    }
    spin_unlock_irqrestore(&lru_lock, flags);
}

void lru_make_anon(uintptr_t phys)
{
    uint32_t f = frame_of(phys), flags;
    int l;

    if (!f) {
        return;
    }
    flags = spin_lock_irqsave(&lru_lock);
    l = list_of(f);
    if (l == LRU_INACTIVE_FILE || l == LRU_ACTIVE_FILE) {
        unlink(f, l);
        link_head(f, l == LRU_ACTIVE_FILE ? LRU_ACTIVE_ANON : LRU_INACTIVE_ANON);
    } else if (_state[f] != 0) {
        _state[f] |= LRU_ANON; /* a scan's, or unevictable: its kind for later */
    }
    spin_unlock_irqrestore(&lru_lock, flags);
}

void lru_set_anon_reclaim(int (*reclaim)(uintptr_t phys, int *freed))
{
    uint32_t flags = spin_lock_irqsave(&lru_lock);

    _anon_reclaim = reclaim;
    spin_unlock_irqrestore(&lru_lock, flags);
}

uint32_t lru_file_key(const void *mnt, uint64_t ino)
{
    return (uint32_t)(uintptr_t)mnt ^ (uint32_t)ino ^ (uint32_t)(ino >> 32) * 0x9E3779B1u;
}

/* The pages that have their slots in a row, from a multiple of it on. */
#define SHADOW_ROW 8u

/** The shadow table's slot and key for the page named by `a` and `b`. The
 * SHADOW_ROW pages of `b` that differ in the last three bits have slots in
 * a row and one key, and a hash of the rest spreads the rows: a fault that
 * maps the pages of a file around its own asks for sixteen, and with a slot
 * anywhere for each it would miss the processor's cache sixteen times. */
static struct lru_shadow *shadow_slot(uint32_t a, uint32_t b, uint32_t *key)
{
    uint32_t h = a * 0x9E3779B1u ^ (b / SHADOW_ROW) * 0x85EBCA77u;

    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    *key = (h * 0x297A2D39u) | 1u;
    return &_shadows[(h * SHADOW_ROW | b % SHADOW_ROW) & _shadow_mask];
}

uint32_t lru_shadow_bits(uintptr_t phys)
{
    uint32_t f = frame_of(phys), flags, bits = 0;

    if (!f) {
        return 0;
    }
    flags = spin_lock_irqsave(&lru_lock);
    if (_state[f] & LRU_ANON) {
        bits |= LRU_SHADOW_ANON;
    }
    if (_state[f] & LRU_WORKINGSET) {
        bits |= LRU_SHADOW_WORKINGSET;
    }
    spin_unlock_irqrestore(&lru_lock, flags);
    return bits;
}

void lru_remember(uint32_t a, uint32_t b, uint32_t bits)
{
    struct lru_shadow *e;
    uint32_t key, flags;

    if (!_shadows) {
        return;
    }
    flags = spin_lock_irqsave(&lru_lock);
    e = shadow_slot(a, b, &key);
    e->key = key;
    e->value = _clock << SHADOW_CLOCK | (bits & (LRU_SHADOW_ANON | LRU_SHADOW_WORKINGSET));
    _clock++;
    spin_unlock_irqrestore(&lru_lock, flags);
}

/** The pages a page that comes back measures its refault distance against,
 * as Linux 6.12's workingset_test_recent: the active file list; for an
 * anonymous page the inactive file list too; and, while swap takes pages,
 * the active anonymous list, and for a file page the inactive anonymous
 * one. The lock is held. */
static size_t workingset_size(int anon)
{
    size_t n = _lists[LRU_ACTIVE_FILE].count;

    if (anon) {
        n += _lists[LRU_INACTIVE_FILE].count;
    }
    if (_anon_reclaim) {
        n += _lists[LRU_ACTIVE_ANON].count;
        if (!anon) {
            n += _lists[LRU_INACTIVE_ANON].count;
        }
    }
    return n;
}

/** Whether the eviction a shadow's `value` records is recent: no more
 * evictions and activations since than the working set holds. The lock is
 * held. */
static int shadow_recent(uint32_t value)
{
    uint32_t distance = (_clock - (value >> SHADOW_CLOCK)) & (0xFFFFFFFFu >> SHADOW_CLOCK);

    return distance <= workingset_size((value & LRU_SHADOW_ANON) != 0);
}

/** Add `io` pages written out or read back and `rotated` pages looked at
 * and kept to the cost of the kind `file`, and halve both kinds' costs once
 * they pass a quarter of the pages of the evictable lists and the caches,
 * as Linux's lru_note_cost decays them. The lock is held. */
static void note_cost(int file, uint32_t io, uint32_t rotated)
{
    size_t pages = _cache_pages;
    int l;

    _cost[file != 0] += (size_t)io * LRU_BATCH + rotated;
    for (l = 0; l < LRU_UNEVICTABLE; l++) {
        pages += _lists[l].count;
    }
    if (_cost[0] + _cost[1] > pages / 4u) {
        _cost[0] /= 2u;
        _cost[1] /= 2u;
    }
}

void lru_note_cost(int file, uint32_t io, uint32_t rotated)
{
    uint32_t flags;

    if (!_state || (io == 0 && rotated == 0)) {
        return;
    }
    flags = spin_lock_irqsave(&lru_lock);
    note_cost(file, io, rotated);
    spin_unlock_irqrestore(&lru_lock, flags);
}

/** Whether the shadow of the page named by `a` and `b` may be in the table,
 * read without the lock: a page that is not in it, as most that a program's
 * start maps, then takes no lock. The caller keeps the page from being
 * evicted meanwhile, so the shadow it asks for was written before, and a 0
 * for one another page's shadow is just replacing loses nothing. */
static int shadow_may_hold(uint32_t a, uint32_t b)
{
    uint32_t key;
    const volatile struct lru_shadow *e = shadow_slot(a, b, &key);

    return e->key == key;
}

int lru_refault_recent(uint32_t a, uint32_t b)
{
    struct lru_shadow *e;
    uint32_t key, flags;
    int recent;

    if (!_shadows || !shadow_may_hold(a, b)) {
        return 0;
    }
    flags = spin_lock_irqsave(&lru_lock);
    e = shadow_slot(a, b, &key);
    recent = e->key == key && shadow_recent(e->value);
    spin_unlock_irqrestore(&lru_lock, flags);
    return recent;
}

int lru_refault(uint32_t a, uint32_t b, uintptr_t phys)
{
    struct lru_shadow *e;
    uint32_t key, flags, value, f = frame_of(phys);
    int anon, recent;

    if (!_shadows || !shadow_may_hold(a, b)) {
        return 0;
    }
    flags = spin_lock_irqsave(&lru_lock);
    e = shadow_slot(a, b, &key);
    if (e->key != key) {
        spin_unlock_irqrestore(&lru_lock, flags);
        return 0;
    }
    value = e->value;
    e->key = 0;
    anon = (value & LRU_SHADOW_ANON) != 0;
    if (anon) {
        _events.refault_anon++;
    } else {
        _events.refault_file++;
    }
    recent = shadow_recent(value);
    if (recent) {
        _clock++;
        if (anon) {
            _events.activate_anon++;
        } else {
            _events.activate_file++;
        }
        if (value & LRU_SHADOW_WORKINGSET) {
            if (anon) {
                _events.restore_anon++;
            } else {
                _events.restore_file++;
            }
            note_cost(!anon, 1, 0);
        }
        if (f && (_state[f] & LRU_LIST_MASK) == 0) {
            _state[f] = (uint8_t)(LRU_ACTIVATE | LRU_WORKINGSET);
        } else if (f && list_of(f) == LRU_INACTIVE_ANON) {
            unlink(f, LRU_INACTIVE_ANON);
            link_head(f, LRU_ACTIVE_ANON);
        } else if (f && list_of(f) == LRU_INACTIVE_FILE) {
            unlink(f, LRU_INACTIVE_FILE);
            link_head(f, LRU_ACTIVE_FILE);
        }
    }
    spin_unlock_irqrestore(&lru_lock, flags);
    return recent;
}

void lru_refault_run(uint32_t a, uint32_t first, uint32_t which, const uintptr_t *phys)
{
    const volatile struct lru_shadow *row = NULL;
    uint32_t i, b, key = 0;

    for (i = 0; _shadows && i < 32u && which >> i != 0; i++) {
        b = first + i;
        if (!row || b % SHADOW_ROW == 0) {
            row = shadow_slot(a, b - b % SHADOW_ROW, &key);
        }
        if ((which & (1u << i)) && row[b % SHADOW_ROW].key == key) {
            (void)lru_refault(a, b, phys[i]);
        }
    }
}

/** Take the frame at the tail of list `l` off it for a scan, marked taken,
 * with its referenced mark in `*referenced`, which it loses: its number, or
 * 0 when the list is empty. */
static uint32_t take_tail(int l, int *referenced)
{
    uint32_t flags = spin_lock_irqsave(&lru_lock);
    uint32_t f = _lists[l].tail;

    if (f) {
        unlink(f, l);
        *referenced = (_state[f] & LRU_REFERENCED) != 0;
        _state[f] = (uint8_t)(LRU_TAKEN | (_state[f] & (LRU_ANON | LRU_WORKINGSET | LRU_HELD)));
    }
    spin_unlock_irqrestore(&lru_lock, flags);
    return f;
}

/**
 * Put frame `f`, which `take_tail` took, where `to` says, on the list of its
 * kind, which may have become anonymous meanwhile (`lru_make_anon`), with
 * the referenced mark when `referenced`; nothing when its last entry went
 * meanwhile (`lru_del`), and a frame since mapped again is on a list
 * already.
 */
static void put_back(uint32_t f, int to, int referenced)
{
    uint32_t flags = spin_lock_irqsave(&lru_lock);
    int anon = (_state[f] & LRU_ANON) != 0;
    int l;

    if ((_state[f] & LRU_LIST_MASK) == LRU_TAKEN && to != GONE) {
        if (to == TO_LOCKED) {
            l = LRU_UNEVICTABLE;
            _events.culled++;
        } else if (to == TO_ACTIVE) {
            l = anon ? LRU_ACTIVE_ANON : LRU_ACTIVE_FILE;
        } else {
            l = anon ? LRU_INACTIVE_ANON : LRU_INACTIVE_FILE;
        }
        _state[f] &= (uint8_t)(LRU_ANON | LRU_WORKINGSET | LRU_HELD);
        link_head(f, l);
        if (referenced) {
            _state[f] |= LRU_REFERENCED;
        }
    } else if ((_state[f] & LRU_LIST_MASK) == LRU_TAKEN) {
        _state[f] = 0;
    }
    spin_unlock_irqrestore(&lru_lock, flags);
}

/** Count `n` more of the event `*e` under the lock. */
static void count(uint64_t *e, uint32_t n)
{
    uint32_t flags = spin_lock_irqsave(&lru_lock);

    *e += n;
    spin_unlock_irqrestore(&lru_lock, flags);
}

/** Whether `inactive` pages of a kind are few beside its `active` ones, as
 * Linux's inactive_is_low: with g the gigabytes the two hold, `inactive`
 * times the square root of 10g, or times 1 below a gigabyte, is less than
 * `active`. */
static int low_by(size_t inactive, size_t active)
{
    size_t gb = (inactive + active) / (0x40000000u / PAGE_SIZE);
    size_t ratio = 1, r;

    if (gb) {
        for (r = 1; (r + 1) * (r + 1) <= 10 * gb; r++) {
        }
        ratio = r;
    }
    return inactive * ratio < active;
}

/** Whether the inactive list of the kind `anon` is short beside its active
 * list (`low_by`). */
static int inactive_low(int anon)
{
    uint32_t flags = spin_lock_irqsave(&lru_lock);
    size_t inactive = _lists[anon ? LRU_INACTIVE_ANON : LRU_INACTIVE_FILE].count;
    size_t active = _lists[anon ? LRU_ACTIVE_ANON : LRU_ACTIVE_FILE].count;

    spin_unlock_irqrestore(&lru_lock, flags);
    return low_by(inactive, active);
}

/** The pages list `l` holds now. */
static size_t list_size(int l)
{
    uint32_t flags = spin_lock_irqsave(&lru_lock);
    size_t n = _lists[l].count;

    spin_unlock_irqrestore(&lru_lock, flags);
    return n;
}

/* What one call of `lru_shrink` keeps across its passes. */
struct shrink_call {
    size_t left[LRU_LISTS];   /* the pages each list may still give the call */
    uint32_t passed;          /* pages the last inactive scan passed over */
    int give_way;             /* `lru_shrink`'s: let other threads run at times */
    struct unmap_batch batch; /* the unmaps whose flush waits (paging.h) */
};

/** Open the empty batch `b` for the running thread's unmaps (paging.h); a
 * batch already open waits for this one's end. */
static void batch_begin(struct unmap_batch *b)
{
    k_memset(b, 0, sizeof(*b));
    b->outer = current_proc->unmap_batch;
    current_proc->unmap_batch = b;
}

/**
 * Flush the running thread's batch `b`, as Linux's try_to_unmap_flush ends
 * a batch of unmaps: the big lock is let go, every processor that runs one
 * of the batch's spaces drops its translations with one wait for them all
 * (`smp_tlb_shootdown_spaces`), with `give_way` other threads may run
 * (`sched_give_way`), and the lock is taken back. Then the batch's frame
 * references go and its frames of the swap cache are settled
 * (`swap_unmap_flushed`). Returns the frames those settles freed; the batch
 * is empty and open after.
 *
 * The flush is the invariant's guarantee: each frame reference the batch
 * holds goes only after every processor that ran one of its spaces has
 * dropped its translations, or was marked to load the space again before it
 * next runs a thread of it, so no frame goes back to the pool while a
 * processor may still reach it through an entry the batch took. The lock is
 * kept with interrupts off or in an interrupt, where reclaim never gives it
 * up (`sched_give_way`), since a caller there may hold a spinlock taken
 * after it. The batch is closed while its swap frames settle, whose stores
 * to the pool may allocate and reclaim.
 */
static uint32_t batch_flush(struct unmap_batch *b, int give_way)
{
    uint32_t i, irq, freed = 0;
    int depth = 0, drop;

    if (b->spaces == 0 && !b->all && b->helds == 0 && b->swaps == 0 && !b->late) {
        if (give_way) {
            bkl_mem_break();
        }
        return 0;
    }
    drop = kirq_enabled() && !in_interrupt();
    if (drop) {
        irq = kirq_save();
        depth = bkl_drop();
        kirq_restore(irq);
    }
    smp_tlb_shootdown_spaces(b->space, b->all ? -1 : (int)b->spaces);
    if (drop) {
        if (give_way) {
            sched_give_way();
        }
        irq = kirq_save();
        bkl_take(depth);
        kirq_restore(irq);
    }
    unmap_batch_flushed(b);
    for (i = 0; i < b->helds; i++) {
        frame_unref(b->held[i]);
    }
    b->spaces = 0;
    b->helds = 0;
    b->all = 0;
    current_proc->unmap_batch = b->outer;
    for (i = 0; i < b->swaps; i++) {
        freed += swap_unmap_flushed(b->swap[i].phys, b->swap[i].unmapped);
    }
    b->swaps = 0;
    current_proc->unmap_batch = b;
    return freed;
}

/** Flush `b` without giving way and close it, the batch open before it open
 * again: the frames freed. */
static uint32_t batch_end(struct unmap_batch *b)
{
    uint32_t freed = batch_flush(b, 0);

    current_proc->unmap_batch = b->outer;
    return freed;
}

/**
 * Let other threads have the big lock in a scan of the call `c` that has
 * looked at LRU_BATCH pages since it last let the lock go, as Linux's scans
 * reschedule at each folio, direct reclaim's among them: kswapd flushes the
 * call's batch and gives way (`batch_flush`); a fault or a system call,
 * which may not switch here, lets a processor that has claimed the lock
 * have it and takes it back (`bkl_yield`), when interrupts are on outside an
 * interrupt, as `batch_flush` lets the lock go only there. Each page the
 * scan took is back on a list. Returns the frames the flush freed.
 */
static uint32_t scan_break(struct shrink_call *c)
{
    uint32_t flags;

    if (c->give_way) {
        return batch_flush(&c->batch, 1);
    }
    if (kirq_enabled() && !in_interrupt()) {
        flags = kirq_save();
        bkl_yield();
        kirq_restore(flags);
    }
    return 0;
}

/**
 * Scan up to `nr` pages from the tail of the active list of the kind `anon`,
 * as Linux's shrink_active_list: each one's accessed bits are cleared, and
 * it goes to the inactive list unless it is referenced executable text of a
 * file, which goes round the active list again and counts in the file
 * side's cost (`lru_note_cost`). A page reclaim passes over, within
 * memory.low or outside the group a reclaim is for, goes round untouched
 * (`mem_frame_protected`). Each page taken counts against what the list may
 * still give the call `c`. Other threads may have the big lock every
 * LRU_BATCH pages (`scan_break`), as Linux's shrink_active_list reschedules
 * at each folio: the call's batch is empty then, since nothing here unmaps
 * and `shrink_inactive` ends with its batch flushed. Returns the pages
 * scanned.
 */
static uint32_t shrink_active(int anon, uint32_t nr, struct shrink_call *c)
{
    int l = anon ? LRU_ACTIVE_ANON : LRU_ACTIVE_FILE;
    uint32_t i, deactivated = 0, rotated = 0;

    for (i = 0; i < nr && c->left[l] != 0 && !mem_reclaim_due(); i++) {
        int referenced, exec = 0;
        uint32_t f;

        if (i != 0 && i % LRU_BATCH == 0) {
            (void)scan_break(c);
        }
        f = take_tail(l, &referenced);
        if (!f) {
            break;
        }
        c->left[l]--;
        if (mem_frame_protected((uintptr_t)f * PAGE_SIZE)) {
            put_back(f, TO_ACTIVE, referenced);
            continue;
        }
        if (rmap_referenced((uintptr_t)f * PAGE_SIZE, &exec) && exec && !anon) {
            put_back(f, TO_ACTIVE, referenced);
            rotated++;
            continue;
        }
        put_back(f, TO_INACTIVE, referenced);
        deactivated++;
    }
    count(&_events.refill, i);
    count(&_events.deactivate, deactivated);
    lru_note_cost(1, 0, rotated);
    return i;
}

/** Take the frame of the unreferenced page `phys` of the kind `anon` from
 * every entry that maps it, as `shrink_inactive` judges the page: an RMAP_*
 * answer, with `*gone` set when the frame came back. */
static int reclaim_page(int anon, uintptr_t phys, int *gone)
{
    const char *outer = bkl_mem_scope(BKL_MEM_RECLAIM, anon ? "unmap-anon" : "unmap-file");
    int rc = anon ? (_anon_reclaim ? _anon_reclaim(phys, gone) : RMAP_KEEP)
                  : filemap_reclaim(phys, gone);

    if (rc < 0) {
        rc = rmap_unmap(phys, gone);
    }
    (void)bkl_mem_scope(BKL_MEM_RECLAIM, outer);
    return rc;
}

/** Whether a pass over the lists of the kind `anon` ends after a page that
 * reclaim answered with `rc`: an anonymous page kept for want of a slot,
 * with none free (`lru_anon_reclaimable`). */
static int pass_ends(int anon, int rc)
{
    return anon && rc == RMAP_KEEP && !lru_anon_reclaimable();
}

/**
 * Judge up to `nr` pages from the tail of the inactive list of the kind
 * `anon`, looking at no more than `room`, reclaiming those no entry reached
 * since the last look, until `want` frames have come back, as Linux's
 * shrink_inactive_list with folio_check_references: returns the frames
 * freed and adds the pages looked at to `*seen`. A page reclaim passes
 * over, within memory.low or outside the group a reclaim is for, goes round
 * the list again with its accessed bits unread (`mem_frame_protected`), as
 * Linux leaves such a group's lists alone, and counts against `room`
 * alone, so that a batch reaches the pages past such pages; it adds them to
 * `c->passed`. Reclaim for a group keeps the group's referenced pages on the
 * inactive list, as their group's own lists in Linux would be short of
 * inactive pages and give up active ones. Each page taken counts against
 * what the list may still give the call `c`. The unmaps of the pages
 * it tries wait in the call's batch, which is flushed with the big lock let
 * go every LRU_GIVE_WAY pages, sooner when it has no room for the next, and
 * at the end; with `c->give_way` other threads may run at each flush. Once
 * LRU_BATCH pages were looked at since the last flush, tried or not, other
 * threads may have the lock too (`scan_break`), as Linux's
 * shrink_folio_list reschedules at each folio. Each page is back on a list
 * by then. The frames freed count those the flush gives
 * back: a frame of the swap cache is settled only then. An anonymous page
 * kept for want of a slot ends the pass once no slot is free (`pass_ends`),
 * since every page after it would have its entries read under the big lock
 * only to be kept too. The scan's
 * cost is the pages it sent to swap and the pages it judged less the frames
 * freed (`lru_note_cost`), as Linux's shrink_inactive_list notes
 * nr_pageout and nr_scanned less nr_reclaimed.
 */
static uint32_t shrink_inactive(int anon, uint32_t nr, uint32_t room, uint32_t want, uint32_t *seen,
                                struct shrink_call *c)
{
    int l = anon ? LRU_INACTIVE_ANON : LRU_INACTIVE_FILE, group = mem_reclaim_group();
    uint32_t i, judged = 0, freed = 0, activated = 0, tried = 0, out = 0, looked = 0;

    for (i = 0; judged < nr && i < room && freed < want && c->left[l] != 0 && !mem_reclaim_due();
         i++) {
        int referenced, exec = 0, gone = 0, to, rc;
        uint32_t f, ptes;
        uintptr_t phys;

        if (!unmap_batch_room()) {
            freed += batch_flush(&c->batch, c->give_way);
            looked = 0;
        } else if (looked == LRU_BATCH) {
            freed += scan_break(c);
            looked = 0;
        }
        f = take_tail(l, &referenced);
        phys = (uintptr_t)f * PAGE_SIZE;
        if (!f) {
            break;
        }
        looked++;
        c->left[l]--;
        if (mem_frame_protected(phys)) {
            put_back(f, TO_INACTIVE, referenced);
            c->passed++;
            continue;
        }
        judged++;
        ptes = rmap_referenced(phys, &exec);
        if (ptes) {
            if (!group && (referenced || ptes > 1 || (exec && !anon))) {
                activated++;
                put_back(f, TO_ACTIVE, 0);
            } else {
                put_back(f, TO_INACTIVE, 1);
            }
            continue;
        }
        rc = reclaim_page(anon, phys, &gone);
        switch (rc) {
        case RMAP_UNMAPPED:
            to = GONE;
            out += (uint32_t)anon;
            break;
        case RMAP_LOCKED:
            to = TO_LOCKED;
            break;
        case RMAP_KEEP:
            to = TO_ACTIVE;
            activated++;
            break;
        default:
            to = TO_INACTIVE;
            break;
        }
        put_back(f, to, 0);
        freed += (uint32_t)gone;
        if (pass_ends(anon, rc)) {
            i++;
            break;
        }
        if (++tried % LRU_GIVE_WAY == 0) {
            freed += batch_flush(&c->batch, c->give_way);
            looked = 0;
        }
    }
    freed += batch_flush(&c->batch, 0);
    count(anon ? &_events.scan_anon : &_events.scan_file, i);
    count(anon ? &_events.steal_anon : &_events.steal_file, freed);
    count(&_events.activate, activated);
    lru_note_cost(!anon, out, judged > freed ? judged - freed : 0u);
    *seen += i;
    return freed;
}

/** Put up to LRU_RESCUE pages of the unevictable list back on their
 * inactive lists, to be looked at again, as Linux puts back the pages that
 * munlock leaves (check_move_unevictable_folios). */
static void rescue(void)
{
    uint32_t i, flags;

    flags = spin_lock_irqsave(&lru_lock);
    for (i = 0; i < LRU_RESCUE && _lists[LRU_UNEVICTABLE].tail; i++) {
        uint32_t f = _lists[LRU_UNEVICTABLE].tail;

        unlink(f, LRU_UNEVICTABLE);
        link_head(f, (_state[f] & LRU_ANON) ? LRU_INACTIVE_ANON : LRU_INACTIVE_FILE);
    }
    _events.rescued += i;
    spin_unlock_irqrestore(&lru_lock, flags);
}

/** The lesser of `n` and what is left of the budget `scan` once `seen`
 * pages were looked at. */
static uint32_t budget(uint32_t n, uint32_t scan, uint32_t seen)
{
    return seen >= scan ? 0 : n < scan - seen ? n : scan - seen;
}

/**
 * Age the lists of the kind `anon` and reclaim up to `want` frames from
 * its inactive list, looking at no more than what the budget `scan` has
 * left past `*seen`, to which it adds the pages looked at, giving way as
 * `shrink_inactive` does: the frames freed. Reclaim for a group gives half
 * the budget to the active list and always deactivates. Pages of groups
 * within memory.low lie on the same lists as the rest, where Linux keeps
 * each group's apart: when the inactive scan gave too little and passed
 * such pages over, the active list is aged by as many pages again, as Linux
 * would find the other groups' inactive lists short of what those pages
 * make the shared one seem to hold. `c` is the call's, as `shrink_active`
 * takes it.
 */
static uint32_t shrink_kind(int anon, uint32_t want, uint32_t scan, uint32_t *seen,
                            struct shrink_call *c)
{
    int group = mem_reclaim_group();
    uint32_t nr = budget(group                   ? scan / 2u
                         : want * 2u < LRU_BATCH ? LRU_BATCH
                                                 : want * 2u,
                         scan, *seen),
             room, freed;
    size_t have;

    if (group || inactive_low(anon)) {
        *seen += shrink_active(anon, nr, c);
    }
    have = list_size(anon ? LRU_INACTIVE_ANON : LRU_INACTIVE_FILE);
    room = budget(have < 0xFFFFFFFFu ? (uint32_t)have : 0xFFFFFFFFu, scan, *seen);
    nr = want * 4u < LRU_BATCH ? LRU_BATCH : want * 4u;
    c->passed = 0;
    freed = shrink_inactive(anon, nr < room ? nr : room, room, want, seen, c);
    if (!group && freed < want && c->passed) {
        *seen += shrink_active(anon, c->passed, c);
    }
    return freed;
}

uint32_t lru_shrink(uint32_t want, uint32_t file, uint32_t scan, int give_way, uint32_t *scanned)
{
    uint32_t freed = 0, file_seen = 0, anon_seen = 0, flags;
    struct shrink_call c;
    int l, anon = lru_anon_reclaimable();

    if (!_state || !current_proc || want == 0) {
        return 0;
    }
    bkl_assert_held();
    flags = spin_lock_irqsave(&lru_lock);
    for (l = 0; l < LRU_LISTS; l++) {
        c.left[l] = _lists[l].count;
    }
    spin_unlock_irqrestore(&lru_lock, flags);
    c.passed = 0;
    c.give_way = give_way;
    batch_begin(&c.batch);
    if (anon) {
        scan /= 2u;
    }
    if (!anon || file > want) {
        file = want;
    }
    if (file) {
        freed = shrink_kind(0, file, scan, &file_seen, &c);
    }
    if (anon && freed < want) {
        freed += shrink_kind(1, want - freed, scan, &anon_seen, &c);
    }
    if (freed < want && !mem_reclaim_due()) {
        rescue();
    }
    freed += batch_end(&c.batch);
    *scanned += file_seen + anon_seen;
    return freed;
}

/** `lru_shrink` as reclaim's shrinker, which may run inside a fault. Its
 * lists turn as it scans them, so a second pass looks at other pages. */
static uint32_t lru_shrinker_scan(struct mem_shrinker *s, struct mem_shrink_control *sc)
{
    (void)s;
    sc->same = 0;
    return lru_shrink(sc->want, sc->file, sc->scan, sc->may_sleep, &sc->scanned);
}

void lru_snapshot_refaults(void)
{
    uint64_t now = tick_count();
    uint32_t flags;

    if (!_state) {
        return;
    }
    flags = spin_lock_irqsave(&lru_lock);
    if (now - _refaults_at >= LRU_SNAPSHOT_TICKS) {
        _refaults_seen[0] = _events.activate_anon;
        _refaults_seen[1] = _events.activate_file;
        _refaults_at = now;
    }
    spin_unlock_irqrestore(&lru_lock, flags);
}

int lru_anon_reclaimable(void)
{
    struct swap_counts slots;

    if (!_anon_reclaim) {
        return 0;
    }
    swap_counts(&slots);
    return slots.free != 0;
}

uint32_t lru_file_share(size_t caches, int equal, size_t *lists)
{
    size_t n[LRU_LISTS], file, anon, free_frames, high;
    uint64_t anon_cost, file_cost, total, ap, fp, num, den;
    int l, deactivate_anon, deactivate_file, swappiness = vm_swappiness;
    uint32_t flags;

    *lists = 0;
    if (!_state) {
        return LRU_SHARE_ONE;
    }
    free_frames = frame_free_count();
    high = mem_wmark_high();
    flags = spin_lock_irqsave(&lru_lock);
    _cache_pages = caches;
    for (l = 0; l < LRU_LISTS; l++) {
        n[l] = _lists[l].count;
    }
    anon_cost = _cost[0];
    file_cost = _cost[1];
    deactivate_anon = _events.activate_anon != _refaults_seen[0];
    deactivate_file = _events.activate_file != _refaults_seen[1];
    spin_unlock_irqrestore(&lru_lock, flags);
    *lists = n[LRU_INACTIVE_FILE] + n[LRU_ACTIVE_FILE];
    if (!lru_anon_reclaimable()) {
        return LRU_SHARE_ONE;
    }
    anon = n[LRU_INACTIVE_ANON] + n[LRU_ACTIVE_ANON];
    file = caches + *lists;
    deactivate_anon |= low_by(n[LRU_INACTIVE_ANON], n[LRU_ACTIVE_ANON]);
    deactivate_file |= low_by(caches + n[LRU_INACTIVE_FILE], n[LRU_ACTIVE_FILE]);
    if (equal && swappiness != 0) {
        ap = fp = 1u;
    } else if (file + free_frames <= high && !deactivate_anon &&
               (n[LRU_INACTIVE_ANON] >> LRU_PRIORITY) != 0) {
        return 0;
    } else if (((caches + n[LRU_INACTIVE_FILE]) >> LRU_PRIORITY) != 0 && !deactivate_file) {
        return LRU_SHARE_ONE;
    } else {
        /* Each kind's cost has the sum of both added, so that neither
         * kind takes less than a third of the pressure before the weights
         * of vm.swappiness. */
        total = anon_cost + file_cost;
        anon_cost += total;
        file_cost += total;
        total = anon_cost + file_cost;
        ap = tick_div64((uint64_t)swappiness * (total + 1u), anon_cost + 1u, NULL);
        fp = tick_div64((uint64_t)(LRU_WEIGHTS - (uint32_t)swappiness) * (total + 1u),
                        file_cost + 1u, NULL);
    }
    num = (uint64_t)file * fp;
    den = num + (uint64_t)anon * ap;
    if (den == 0) {
        return LRU_SHARE_ONE;
    }
    /* Room for the shift below. */
    while ((den >> (63 - LRU_SHARE_SHIFT)) != 0) {
        num >>= 1;
        den >>= 1;
    }
    return (uint32_t)tick_div64(num << LRU_SHARE_SHIFT, den, NULL);
}

void lru_counts(struct lru_counts *c)
{
    uint32_t flags = spin_lock_irqsave(&lru_lock);
    int l;

    *c = _events;
    for (l = 0; l < LRU_LISTS; l++) {
        c->pages[l] = _lists[l].count;
    }
    spin_unlock_irqrestore(&lru_lock, flags);
}
