/*
 * zswap.c: the pool of compressed swapped pages, its objects, its index of
 * slots, its order of age and its parameters, as zswap.h says.
 *
 * The objects are kept by class, a class for each 32 bytes of size up to
 * 3264, in zspages, as Linux's zsmalloc names them: one to four frames that
 * hold a whole number of the class's objects end to end, an object running
 * from one frame into the next where it falls across their border. A class
 * takes the number of frames that wastes the least of them, and at most 128
 * objects, so that a zspage's map of the objects in use is four words. Each
 * class keeps a list of its zspages that have a free object; a zspage whose
 * last object goes gives its frames back.
 *
 * A page in the pool has a record, its entry: its slot, its object or the
 * word it repeats, its compressed length and its place in the order of age of
 * its memory group. Each group has two such orders, as Linux's zswap keeps a
 * list for each: one of its pages that have an object, and one of those of one
 * word, whose write-back gives a group no memory. The groups that have a page
 * here are a ring, along which the write-backs of a full pool go in turn.
 * The entries, and the zspages' descriptors, are kept in tables of heap
 * pages. A record is taken from the lowest page of its table that has one
 * free, so that a table stays packed, and a page whose records are all free
 * goes back to the heap. The index finds a slot's entry: for each area, a
 * heap page for each 1024 slots that have a page in the pool, holding the
 * number of each one's entry. The groups' orders lie in heap pages by the
 * group's id, each there while one of its groups has a page in the pool.
 */

#include "zswap.h"

#include "kheap.h"
#include "paging.h"
#include "pressure.h"
#include "../block/diskinfo.h"
#include "../cmdline.h"
#include "../fs/debugfs.h"
#include "../fs/sysfs.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstd.h"
#include "../lib/kstring.h"
#include "../lib/lz4.h"
#include "../lib/spinlock.h"

/* The classes of objects: one for each CLASS_STEP bytes up to MAX_OBJECT,
 * the largest size at which a zspage of MAX_FRAMES frames holds more
 * objects than it has frames: five of 3264 bytes in four frames. */
#define CLASS_STEP  32u
#define MAX_OBJECT  3264u
#define CLASSES     (MAX_OBJECT / CLASS_STEP)
#define MAX_FRAMES  4u
#define MAX_OBJECTS 128u

/* The slots of one page of an area's index. */
#define INDEX_SLOTS 1024u

/* The memory groups of one page of orders, and the pages that all ids, of 16
 * bits, take. */
#define GROUP_IDS   128u
#define GROUP_PAGES (65536u / GROUP_IDS)

/* The orders of age of a group: its pages with an object and those of one
 * word. */
#define ORDER_OBJECTS 0
#define ORDER_WORDS   1
#define ORDERS        2

/* The bit of an object's length that no write-back for its group has come to it
 * yet, Linux's zswap_entry.referenced: the first passes it by (`looked_at`). */
#define VALUE_NEW 0x80000000u

/* A handle names an object: its zspage's number and its own below it. */
#define HANDLE(z, o)     (((uint32_t)(z) << 7) | (uint32_t)(o))
#define HANDLE_ZSPAGE(h) ((h) >> 7)
#define HANDLE_OBJECT(h) ((h) & (MAX_OBJECTS - 1u))

/* A page in the pool. */
struct zentry {
    swap_slot_t slot;        /* 0 for a free record */
    uint32_t handle;         /* its object, or 0 for a page of one word */
    uint32_t value;          /* the bytes of the object and VALUE_NEW, or the word */
    uint32_t older, younger; /* its neighbours in its order of age, or 0 */
};

/* A zspage of objects of one class. */
struct zspage {
    uint32_t frames;                  /* frames held; 0 for a free record */
    uint32_t frame[MAX_FRAMES];       /* their numbers */
    uint32_t used[MAX_OBJECTS / 32u]; /* the objects in use, a bit each */
    uint32_t prev, next;              /* the class's list of zspages with room */
    uint16_t inuse;                   /* objects in use */
    uint16_t cls;                     /* its class */
};

/* A table of records in pages of the heap: record n, from 1, is the
 * ((n - 1) % per)-th of page (n - 1) / per. A record whose first word is 0
 * is free. */
struct ztable {
    uint8_t **page; /* the pages, or NULL */
    uint16_t *free; /* each page's free records */
    uint32_t pages; /* the room in `page` and `free` */
    uint32_t per;   /* the records of a page */
    uint32_t size;  /* the bytes of a record */
    uint32_t low;   /* no page below it has a free record */
};

/* A memory group's pages in the pool. */
struct zgroup {
    uint32_t youngest[ORDERS], oldest[ORDERS]; /* the ends of its orders, or 0 */
    uint32_t stored;                           /* the entries on both */
    uint16_t prev, next;                       /* its neighbours in the ring, by id */
};

/* An area's index: the number of the entry of each slot in the pool. */
struct zindex {
    uint32_t **page; /* the entries of each INDEX_SLOTS slots, or NULL */
    uint16_t *live;  /* the slots of each page that name one */
    uint32_t pages;
};

/* The compressor's lock: its state and `_buf`, held across a compression
 * or a decompression and taken before the pool's. */
static struct spinlock comp_lock = SPINLOCK_INIT_NAMED("zswap_comp");
/* The pool's lock: everything else here. */
static struct spinlock zswap_lock = SPINLOCK_INIT_NAMED("zswap_lock");

static struct lz4_state _lz4;
static uint8_t _buf[MAX_OBJECT];
static uint8_t _copy[PAGE_SIZE]; /* the page that `zswap_admits` tries */

static uint8_t class_frames[CLASSES];
static uint8_t class_objects[CLASSES];
static uint32_t class_list[CLASSES]; /* the first zspage with room, or 0 */

static struct ztable _entries = {
    NULL, NULL, 0, PAGE_SIZE / sizeof(struct zentry), sizeof(struct zentry), 0};
static struct ztable _zspages = {
    NULL, NULL, 0, PAGE_SIZE / sizeof(struct zspage), sizeof(struct zspage), 0};
static struct zindex _index[SWAP_AREAS];

static struct zgroup *_groups[GROUP_PAGES]; /* the groups' orders, or NULL */
static uint16_t _group_live[GROUP_PAGES];   /* the groups of each page with an entry */
static uint32_t _ring_groups;               /* the groups on the ring */
static uint16_t _turn;                      /* the group whose turn is next, if any is */
static size_t _pool_frames;                 /* frames of the zspages */
static size_t _meta_pages;                  /* heap pages of the tables and the index */
static int _full;                           /* refusing stores until down to the threshold */
static int _ready;
static struct zswap_counts _c; /* but stored, same_filled and pool_pages */
static uint64_t _stored, _same_filled;

/* The parameters. */
static int _enabled = 1;
static uint32_t _max_pool_percent = 20;
static uint32_t _accept_percent = 90;

/* ---- the tables ---- */

/** Record `n` of `t`. */
static void *ztable_at(const struct ztable *t, uint32_t n)
{
    return t->page[(n - 1u) / t->per] + (size_t)((n - 1u) % t->per) * t->size;
}

/** Make room in `t` for twice its pages, or 16 at first: 0, or -ENOMEM. */
static int ztable_grow(struct ztable *t)
{
    uint32_t n = t->pages ? t->pages * 2u : 16u, i;
    uint8_t **page = kzalloc(n * sizeof(*page));
    uint16_t *free = kzalloc(n * sizeof(*free));

    if (!page || !free) {
        kfree(page);
        kfree(free);
        return -ENOMEM;
    }
    for (i = 0; i < t->pages; i++) {
        page[i] = t->page[i];
        free[i] = t->free[i];
    }
    kfree(t->page);
    kfree(t->free);
    t->page = page;
    t->free = free;
    t->pages = n;
    return 0;
}

/**
 * A free record of `t`, from its lowest page that has one: its number, or 0
 * when no page can be had. The record is zeroed, and the caller makes its
 * first word nonzero before it lets the lock go.
 */
static uint32_t ztable_take(struct ztable *t)
{
    uint32_t p, i;

    for (p = t->low; p < t->pages && t->page[p] && t->free[p] == 0; p++) {
    }
    if (p == t->pages && ztable_grow(t) != 0) {
        return 0;
    }
    if (!t->page[p]) {
        t->page[p] = kalloc_pages_try(1, NULL);
        if (!t->page[p]) {
            return 0;
        }
        k_memset(t->page[p], 0, PAGE_SIZE);
        t->free[p] = (uint16_t)t->per;
        _meta_pages++;
    }
    t->low = p;
    for (i = 0; i < t->per; i++) {
        const uint32_t *first = (const void *)(t->page[p] + (size_t)i * t->size);

        if (*first == 0) {
            t->free[p]--;
            return p * t->per + i + 1u;
        }
    }
    return 0; /* not reached: the page's count says one is free */
}

/** Free record `n` of `t`, and its page when no record of it is in use. */
static void ztable_give(struct ztable *t, uint32_t n)
{
    uint32_t p = (n - 1u) / t->per;

    k_memset(ztable_at(t, n), 0, t->size);
    if (++t->free[p] == t->per) {
        kfree_pages(t->page[p], 1);
        t->page[p] = NULL;
        _meta_pages--;
    }
    if (p < t->low) {
        t->low = p;
    }
}

/** Entry `n`. */
static struct zentry *entry(uint32_t n)
{
    return (struct zentry *)ztable_at(&_entries, n);
}

/** Zspage `n`. */
static struct zspage *zspage(uint32_t n)
{
    return (struct zspage *)ztable_at(&_zspages, n);
}

/* ---- the index ---- */

/** The number of the entry of slot `s`, or 0. */
static uint32_t index_get(swap_slot_t s)
{
    const struct zindex *ix = &_index[SWAP_AREA_OF(s)];
    uint32_t p = SWAP_PAGE_OF(s) / INDEX_SLOTS;

    return p < ix->pages && ix->page[p] ? ix->page[p][SWAP_PAGE_OF(s) % INDEX_SLOTS] : 0;
}

/** Name entry `n` for slot `s`, which names none: 0, or -ENOMEM when no
 * page of the index can be had. The area of `s` is on, so its size holds. */
static int index_put(swap_slot_t s, uint32_t n)
{
    struct zindex *ix = &_index[SWAP_AREA_OF(s)];
    uint32_t p = SWAP_PAGE_OF(s) / INDEX_SLOTS;

    if (ix->pages == 0) {
        uint32_t pages = swap_areas[SWAP_AREA_OF(s)].pages / INDEX_SLOTS + 1u;

        ix->page = kzalloc(pages * sizeof(*ix->page));
        ix->live = kzalloc(pages * sizeof(*ix->live));
        if (!ix->page || !ix->live) {
            kfree(ix->page);
            kfree(ix->live);
            ix->page = NULL;
            ix->live = NULL;
            return -ENOMEM;
        }
        ix->pages = pages;
    }
    if (p >= ix->pages) {
        return -ENOMEM; /* not reached: the area's slots are below its size */
    }
    if (!ix->page[p]) {
        ix->page[p] = kalloc_pages_try(1, NULL);
        if (!ix->page[p]) {
            return -ENOMEM;
        }
        k_memset(ix->page[p], 0, PAGE_SIZE);
        _meta_pages++;
    }
    ix->page[p][SWAP_PAGE_OF(s) % INDEX_SLOTS] = n;
    ix->live[p]++;
    return 0;
}

/** Take slot `s`'s entry out of the index, and the page when it names no
 * other. */
static void index_clear(swap_slot_t s)
{
    struct zindex *ix = &_index[SWAP_AREA_OF(s)];
    uint32_t p = SWAP_PAGE_OF(s) / INDEX_SLOTS;

    ix->page[p][SWAP_PAGE_OF(s) % INDEX_SLOTS] = 0;
    if (--ix->live[p] == 0) {
        kfree_pages(ix->page[p], 1);
        ix->page[p] = NULL;
        _meta_pages--;
    }
}

/* ---- the objects ---- */

/** Choose each class's frames: the count from 1 to MAX_FRAMES whose
 * objects, at most MAX_OBJECTS, fill the largest share of them, the fewest
 * frames on a tie, as Linux's zsmalloc chooses a zspage's pages. */
static void classes_init(void)
{
    uint32_t c, f;

    for (c = 0; c < CLASSES; c++) {
        uint32_t size = (c + 1u) * CLASS_STEP, best_f = 1, best_n = 0;

        for (f = 1; f <= MAX_FRAMES; f++) {
            uint32_t n = f * PAGE_SIZE / size;

            if (n > MAX_OBJECTS) {
                n = MAX_OBJECTS;
            }
            if (n * best_f > best_n * f) {
                best_f = f;
                best_n = n;
            }
        }
        class_frames[c] = (uint8_t)best_f;
        class_objects[c] = (uint8_t)best_n;
    }
}

/** The class of an object of `len` bytes, 1 to MAX_OBJECT. */
static uint32_t class_of(uint32_t len)
{
    return (len + CLASS_STEP - 1u) / CLASS_STEP - 1u;
}

/** Put zspage `n` at the head of its class's list. */
static void list_insert(uint32_t n, struct zspage *z)
{
    z->prev = 0;
    z->next = class_list[z->cls];
    if (z->next) {
        zspage(z->next)->prev = n;
    }
    class_list[z->cls] = n;
}

/** Take zspage `z` off its class's list. */
static void list_remove(struct zspage *z)
{
    if (z->prev) {
        zspage(z->prev)->next = z->next;
    } else {
        class_list[z->cls] = z->next;
    }
    if (z->next) {
        zspage(z->next)->prev = z->prev;
    }
    z->prev = 0;
    z->next = 0;
}

/** A new zspage of class `c` on its list: its number, or 0 with the count
 * of the failure taken, the frames' or the record's. */
static uint32_t zspage_new(uint32_t c)
{
    uint32_t n = ztable_take(&_zspages), i;
    struct zspage *z;

    if (n == 0) {
        _c.reject_kmemcache_fail++;
        return 0;
    }
    z = zspage(n);
    for (i = 0; i < class_frames[c]; i++) {
        uintptr_t phys = alloc_frame();

        if (phys == 0) {
            while (i > 0) {
                free_frame((uintptr_t)z->frame[--i] * PAGE_SIZE);
            }
            ztable_give(&_zspages, n);
            _c.reject_alloc_fail++;
            return 0;
        }
        z->frame[i] = (uint32_t)(phys / PAGE_SIZE);
    }
    z->frames = class_frames[c];
    z->cls = (uint16_t)c;
    _pool_frames += z->frames;
    list_insert(n, z);
    return n;
}

/** A free object of class `c`: its handle, or 0 when none can be had. */
static uint32_t obj_alloc(uint32_t c)
{
    uint32_t n = class_list[c], o;
    struct zspage *z;

    if (n == 0) {
        n = zspage_new(c);
        if (n == 0) {
            return 0;
        }
    }
    z = zspage(n);
    for (o = 0; o < class_objects[c] && (z->used[o / 32u] & (1u << (o % 32u))); o++) {
    }
    z->used[o / 32u] |= 1u << (o % 32u);
    if (++z->inuse == class_objects[c]) {
        list_remove(z);
    }
    return HANDLE(n, o);
}

/** Free the object `h`, and its zspage's frames with its last object. */
static void obj_free(uint32_t h)
{
    uint32_t n = HANDLE_ZSPAGE(h), o = HANDLE_OBJECT(h), i;
    struct zspage *z = zspage(n);
    int was_full = z->inuse == class_objects[z->cls];

    z->used[o / 32u] &= ~(1u << (o % 32u));
    z->inuse--;
    if (z->inuse == 0) {
        if (!was_full) {
            list_remove(z);
        }
        for (i = 0; i < z->frames; i++) {
            free_frame((uintptr_t)z->frame[i] * PAGE_SIZE);
        }
        _pool_frames -= z->frames;
        ztable_give(&_zspages, n);
    } else if (was_full) {
        list_insert(n, z);
    }
}

/** Copy `len` bytes between `buf` and the object `h`: into the object when
 * `in`, out of it otherwise, a frame of the zspage at a time. */
static void obj_copy(uint32_t h, uint8_t *buf, uint32_t len, int in)
{
    const struct zspage *z = zspage(HANDLE_ZSPAGE(h));
    uint32_t off = HANDLE_OBJECT(h) * ((uint32_t)z->cls + 1u) * CLASS_STEP;

    while (len > 0) {
        uint32_t at = off % PAGE_SIZE, n = PAGE_SIZE - at, flags;
        uint8_t *p;

        if (n > len) {
            n = len;
        }
        p = kmap_cpu((uintptr_t)z->frame[off / PAGE_SIZE] * PAGE_SIZE, &flags);
        if (in) {
            k_memcpy(p + at, buf, n);
        } else {
            k_memcpy(buf, p + at, n);
        }
        kunmap_cpu(p, flags);
        buf += n;
        off += n;
        len -= n;
    }
}

/* ---- the entries ---- */

/** The orders of group `id`, which has an entry here or `group_room` for one.
 * */
static struct zgroup *group_at(int id)
{
    return &_groups[(uint32_t)id / GROUP_IDS][(uint32_t)id % GROUP_IDS];
}

/** Make the page of orders that group `id` lies in: 0, or -ENOMEM. */
static int group_room(int id)
{
    uint32_t p = (uint32_t)id / GROUP_IDS;

    if (!_groups[p]) {
        _groups[p] = kalloc_pages_try(1, NULL);
        if (!_groups[p]) {
            return -ENOMEM;
        }
        k_memset(_groups[p], 0, PAGE_SIZE);
        _meta_pages++;
    }
    return 0;
}

/** Free the page of orders of group `id` when no group of it has an entry. */
static void group_trim(int id)
{
    uint32_t p = (uint32_t)id / GROUP_IDS;

    if (_groups[p] && _group_live[p] == 0) {
        kfree_pages(_groups[p], 1);
        _groups[p] = NULL;
        _meta_pages--;
    }
}

/** The order of its group that entry `e` belongs to. */
static int order_of(const struct zentry *e)
{
    return e->handle ? ORDER_OBJECTS : ORDER_WORDS;
}

/** The bytes that entry `e` has in the pool, none for a page of one word. */
static uint32_t entry_bytes(const struct zentry *e)
{
    return e->handle ? e->value & ~VALUE_NEW : 0;
}

/** Make entry `n` the youngest of its order. */
static void age_link(struct zgroup *g, uint32_t n, struct zentry *e)
{
    int o = order_of(e);

    e->older = g->youngest[o];
    e->younger = 0;
    if (e->older) {
        entry(e->older)->younger = n;
    } else {
        g->oldest[o] = n;
    }
    g->youngest[o] = n;
}

/** Take entry `e` out of its order. */
static void age_unlink(struct zgroup *g, struct zentry *e)
{
    int o = order_of(e);

    if (e->older) {
        entry(e->older)->younger = e->younger;
    } else {
        g->oldest[o] = e->younger;
    }
    if (e->younger) {
        entry(e->younger)->older = e->older;
    } else {
        g->youngest[o] = e->older;
    }
}

/** Add entry `n` to its group's order, and a group with no other to the ring,
 * the last of the turns. */
static void group_add(uint32_t n, struct zentry *e)
{
    int id = swap_slot_group(e->slot);
    struct zgroup *g = group_at(id);

    age_link(g, n, e);
    if (g->stored++ == 0) {
        if (_ring_groups++ == 0) {
            g->prev = (uint16_t)id;
            _turn = (uint16_t)id;
        } else {
            g->prev = group_at(_turn)->prev;
            group_at(g->prev)->next = (uint16_t)id;
            group_at(_turn)->prev = (uint16_t)id;
        }
        g->next = _turn;
        _group_live[(uint32_t)id / GROUP_IDS]++;
    }
}

/** Take entry `e` from its group's order, and a group with no other from the
 * ring. */
static void group_remove(struct zentry *e)
{
    int id = swap_slot_group(e->slot);
    struct zgroup *g = group_at(id);

    age_unlink(g, e);
    if (--g->stored == 0) {
        group_at(g->prev)->next = g->next;
        group_at(g->next)->prev = g->prev;
        if (_turn == (uint16_t)id) {
            _turn = g->next;
        }
        _ring_groups--;
        _group_live[(uint32_t)id / GROUP_IDS]--;
        group_trim(id);
    }
}

/** Drop entry `n`, its object and its place in the index. */
static void entry_drop(uint32_t n)
{
    struct zentry *e = entry(n);

    group_remove(e);
    mem_pool_charge(swap_slot_group(e->slot), -1, -(int32_t)entry_bytes(e));
    if (e->handle) {
        obj_free(e->handle);
    } else {
        _same_filled--;
    }
    index_clear(e->slot);
    _stored--;
    ztable_give(&_entries, n);
}

/* ---- the limits ---- */

/** `share` percent of `n`, at most all of it, in the native word, since
 * i686 has no 64-bit division without libgcc. */
static size_t percent_of(size_t n, uint32_t share)
{
    if (share > 100u) {
        share = 100u;
    }
    return n / 100u * share + n % 100u * share / 100u;
}

/** Whether the pool is at its limit, or its records and index take an
 * eighth of the heap, which other kernel users need. */
static int over_limit(void)
{
    return _pool_frames + _meta_pages >= percent_of(frame_total_count(), _max_pool_percent) ||
           _meta_pages >= kheap_region_pages() / 8u;
}

/** Whether the pool is down to its accept threshold of the limit. */
static int under_threshold(void)
{
    return _pool_frames + _meta_pages <=
               percent_of(percent_of(frame_total_count(), _max_pool_percent), _accept_percent) &&
           _meta_pages <= percent_of(kheap_region_pages() / 8u, _accept_percent);
}

/** Whether a store is refused for the pool's size, as Linux's
 * zswap_check_limits: at the limit, and after it until the pool is down to
 * the threshold. */
static int check_limits(void)
{
    if (over_limit()) {
        _c.pool_limit_hit++;
        _full = 1;
    } else if (_full && under_threshold()) {
        _full = 0;
    }
    return _full;
}

/* ---- stores and loads ---- */

int zswap_enabled(void)
{
    return _ready && _enabled;
}

/** Whether the page at `p` is one word repeated, with the word in `*word`. */
static int same_filled(const void *p, uint32_t *word)
{
    const uint32_t *w = p;
    uint32_t i;

    for (i = 1; i < PAGE_SIZE / 4u; i++) {
        if (w[i] != w[0]) {
            return 0;
        }
    }
    *word = w[0];
    return 1;
}

/** `check_limits` for a caller without the pool's lock. */
static int pool_refuses(void)
{
    uint32_t flags = spin_lock_irqsave(&zswap_lock);
    int full = check_limits();

    spin_unlock_irqrestore(&zswap_lock, flags);
    return full;
}

int zswap_admits(uintptr_t phys)
{
    uint32_t cflags, mflags, word;
    void *src;
    int fits;

    if (!zswap_enabled() || pool_refuses()) {
        return 0;
    }
    cflags = spin_lock_irqsave(&comp_lock);
    src = kmap_cpu(phys, &mflags);
    k_memcpy(_copy, src, PAGE_SIZE);
    kunmap_cpu(src, mflags);
    fits = same_filled(_copy, &word) || lz4_compress(&_lz4, _copy, PAGE_SIZE, _buf, MAX_OBJECT) > 0;
    spin_unlock_irqrestore(&comp_lock, cflags);
    if (!fits) {
        cflags = spin_lock_irqsave(&zswap_lock);
        _c.reject_compress_poor++;
        spin_unlock_irqrestore(&zswap_lock, cflags);
    }
    return fits;
}

int zswap_store(swap_slot_t s, uintptr_t phys, int admitted)
{
    uint32_t cflags, flags, mflags, len = 0, word = 0, n, h = 0;
    int id = swap_slot_group(s), same, rc = 0;
    void *src;

    if (!zswap_enabled()) {
        return -EAGAIN;
    }
    cflags = spin_lock_irqsave(&comp_lock);
    rc = !admitted && pool_refuses() ? -ENOSPC : 0;
    if (rc != 0) {
        spin_unlock_irqrestore(&comp_lock, cflags);
        return rc;
    }
    src = kmap_cpu(phys, &mflags);
    same = same_filled(src, &word);
    if (!same) {
        len = (uint32_t)lz4_compress(&_lz4, src, PAGE_SIZE, _buf, MAX_OBJECT);
    }
    kunmap_cpu(src, mflags);
    flags = spin_lock_irqsave(&zswap_lock);
    if (!same && len == 0) {
        _c.reject_compress_poor++;
        rc = -E2BIG;
        goto out;
    }
    n = index_get(s);
    if (n) {
        /* Not reached: a load or a free of the slot takes its entry. */
        klog(KLOG_WARN, "zswap", "store: slot %u of area %d is in the pool already",
             (unsigned)SWAP_PAGE_OF(s), SWAP_AREA_OF(s));
        entry_drop(n);
    }
    if (group_room(id) != 0) {
        _c.reject_kmemcache_fail++;
        rc = -ENOMEM;
        goto out;
    }
    n = ztable_take(&_entries);
    if (n == 0) {
        _c.reject_kmemcache_fail++;
        rc = -ENOMEM;
        goto out;
    }
    if (!same) {
        h = obj_alloc(class_of(len));
        if (h == 0) {
            ztable_give(&_entries, n);
            rc = -ENOMEM;
            goto out;
        }
        obj_copy(h, _buf, len, 1);
    }
    if (index_put(s, n) != 0) {
        if (h) {
            obj_free(h);
        }
        ztable_give(&_entries, n);
        _c.reject_kmemcache_fail++;
        rc = -ENOMEM;
        goto out;
    }
    entry(n)->slot = s;
    entry(n)->handle = h;
    entry(n)->value = same ? word : len | VALUE_NEW;
    group_add(n, entry(n));
    _stored++;
    mem_pool_charge(id, 1, (int32_t)len);
    mem_swap_count(id, MEM_POOL_OUT, 1);
    if (same) {
        _same_filled++;
    }
    _c.zswpout++;
out:
    if (rc == -ENOMEM) {
        group_trim(id);
    }
    spin_unlock_irqrestore(&zswap_lock, flags);
    spin_unlock_irqrestore(&comp_lock, cflags);
    return rc;
}

int zswap_load(swap_slot_t s, uintptr_t phys, int writeback)
{
    uint32_t cflags, flags, mflags, n, h, value, i;
    uint32_t *dst;
    long got;
    int rc;

    if (!_ready) {
        return 0;
    }
    cflags = spin_lock_irqsave(&comp_lock);
    flags = spin_lock_irqsave(&zswap_lock);
    n = index_get(s);
    if (n == 0) {
        spin_unlock_irqrestore(&zswap_lock, flags);
        spin_unlock_irqrestore(&comp_lock, cflags);
        return 0;
    }
    h = entry(n)->handle;
    value = entry(n)->handle ? entry_bytes(entry(n)) : entry(n)->value;
    if (h) {
        obj_copy(h, _buf, value, 0);
    }
    spin_unlock_irqrestore(&zswap_lock, flags);

    dst = kmap_cpu(phys, &mflags);
    if (h) {
        got = lz4_decompress(_buf, value, (uint8_t *)dst, PAGE_SIZE);
    } else {
        for (i = 0; i < PAGE_SIZE / 4u; i++) {
            dst[i] = value;
        }
        got = PAGE_SIZE;
    }
    kunmap_cpu(dst, mflags);

    flags = spin_lock_irqsave(&zswap_lock);
    if (got == (long)PAGE_SIZE) {
        if (index_get(s) == n) {
            entry_drop(n);
        }
        if (writeback) {
            _c.zswpwb++;
        } else {
            _c.zswpin++;
        }
        mem_swap_count(swap_slot_group(s), writeback ? MEM_POOL_BACK : MEM_POOL_IN, 1);
        rc = 1;
    } else {
        rc = -EIO;
    }
    spin_unlock_irqrestore(&zswap_lock, flags);
    spin_unlock_irqrestore(&comp_lock, cflags);
    if (rc < 0) {
        klog(KLOG_ERR, "zswap", "load: slot %u of area %d: %u bytes decompress to %ld",
             (unsigned)SWAP_PAGE_OF(s), SWAP_AREA_OF(s), (unsigned)value, got);
    }
    return rc;
}

void zswap_invalidate(swap_slot_t s)
{
    uint32_t flags, n;

    if (!_ready) {
        return;
    }
    flags = spin_lock_irqsave(&zswap_lock);
    n = index_get(s);
    if (n) {
        entry_drop(n);
    }
    spin_unlock_irqrestore(&zswap_lock, flags);
}

int zswap_holds(swap_slot_t s)
{
    uint32_t flags, n;

    if (!_ready) {
        return 0;
    }
    flags = spin_lock_irqsave(&zswap_lock);
    n = index_get(s);
    spin_unlock_irqrestore(&zswap_lock, flags);
    return n != 0;
}

/** Whether entry `e` was looked at for a write-back before; it has been now. */
static int looked_at(struct zentry *e)
{
    int before = !(e->value & VALUE_NEW);

    e->value &= ~VALUE_NEW;
    return before;
}

/**
 * The oldest entry of the order `o` of the next group in turn that `in` answers
 * nonzero for, any with none given, and whose pages may go to an area
 * (`mem_pool_only`), or 0. The entry becomes the youngest and the group's turn
 * is over, so that one that cannot be written back now is not taken again at
 * once.
 */
static struct zentry *oldest_of(int o, int (*in)(int group, const void *arg), const void *arg)
{
    uint32_t i, n;
    int id = _turn;

    for (i = 0; i < _ring_groups; i++) {
        struct zgroup *g = group_at(id);

        n = g->oldest[o];
        if (n && (!in || in(id, arg)) && !mem_pool_only(id)) {
            age_unlink(g, entry(n));
            age_link(g, n, entry(n));
            _turn = g->next;
            return entry(n);
        }
        id = g->next;
    }
    return NULL;
}

swap_slot_t zswap_oldest(void)
{
    struct zentry *e = NULL;
    uint32_t flags;
    swap_slot_t s;

    if (!_ready) {
        return 0;
    }
    flags = spin_lock_irqsave(&zswap_lock);
    if (_full && under_threshold()) {
        _full = 0;
    }
    if (_full) {
        e = oldest_of(ORDER_OBJECTS, NULL, NULL);
        e = e ? e : oldest_of(ORDER_WORDS, NULL, NULL);
    }
    s = e ? e->slot : 0;
    spin_unlock_irqrestore(&zswap_lock, flags);
    return s;
}

swap_slot_t zswap_oldest_in(int (*in)(int group, const void *arg), const void *arg, int any,
                            uint32_t *len)
{
    struct zentry *e;
    uint32_t flags;
    swap_slot_t s = 0;

    *len = 0;
    if (!_ready) {
        return 0;
    }
    flags = spin_lock_irqsave(&zswap_lock);
    e = oldest_of(ORDER_OBJECTS, in, arg);
    if (e) {
        *len = entry_bytes(e);
        s = looked_at(e) || any ? e->slot : 0;
    }
    spin_unlock_irqrestore(&zswap_lock, flags);
    return s;
}

int zswap_full(void)
{
    return _full;
}

void zswap_writeback_failed(void)
{
    uint32_t flags = spin_lock_irqsave(&zswap_lock);

    _c.reject_reclaim_fail++;
    spin_unlock_irqrestore(&zswap_lock, flags);
}

void zswap_area_off(int index)
{
    struct zindex *ix = &_index[index];
    uint32_t flags, p, i;

    flags = spin_lock_irqsave(&zswap_lock);
    for (p = 0; p < ix->pages; p++) {
        /* Not reached: each slot's free took its entry. */
        for (i = 0; ix->page[p] && i < INDEX_SLOTS; i++) {
            if (ix->page[p][i]) {
                klog(KLOG_WARN, "zswap", "off: slot %u of area %d is still in the pool",
                     (unsigned)(p * INDEX_SLOTS + i), index);
                entry_drop(ix->page[p][i]);
            }
        }
    }
    kfree(ix->page);
    kfree(ix->live);
    ix->page = NULL;
    ix->live = NULL;
    ix->pages = 0;
    spin_unlock_irqrestore(&zswap_lock, flags);
}

void zswap_counts(struct zswap_counts *c)
{
    uint32_t flags = spin_lock_irqsave(&zswap_lock);

    *c = _c;
    c->stored = _stored;
    c->same_filled = _same_filled;
    c->pool_pages = (uint64_t)(_pool_frames + _meta_pages);
    spin_unlock_irqrestore(&zswap_lock, flags);
}

/* ---- the parameters and the counts' files ---- */

/* The parameters, in the order of /sys/module/zswap/parameters. */
#define PARAM_ACCEPT     0
#define PARAM_COMPRESSOR 1
#define PARAM_ENABLED    2
#define PARAM_MAX_POOL   3
#define PARAMS           4

static const char *const param_names[PARAMS] = {"accept_threshold_percent", "compressor", "enabled",
                                                "max_pool_percent"};

/** Write `text` into `buf` of `cap` bytes as far as it goes: its length. */
static int32_t put_text(char *buf, uint32_t cap, const char *text)
{
    uint32_t n = (uint32_t)k_strlen(text);

    k_memcpy(buf, text, n < cap ? n : cap);
    return (int32_t)n;
}

/** Write `v` and a newline into `buf` of `cap` bytes: its length. */
static int32_t put_u64(char *buf, uint32_t cap, uint64_t v)
{
    char text[24];
    int n = diskinfo_u64_dec(text, (int)sizeof(text) - 1, v);

    text[n] = '\n';
    text[n + 1] = '\0';
    return put_text(buf, cap, text);
}

/** A parameter's file, as Linux's param_get_bool, param_get_uint and
 * param_get_charp write them. */
static int32_t param_show(void *obj, int arg, char *buf, uint32_t cap)
{
    (void)obj;
    switch (arg) {
    case PARAM_ACCEPT:
        return put_u64(buf, cap, _accept_percent);
    case PARAM_COMPRESSOR:
        return put_text(buf, cap, "lz4\n");
    case PARAM_ENABLED:
        return put_text(buf, cap, _enabled ? "Y\n" : "N\n");
    default:
        return put_u64(buf, cap, _max_pool_percent);
    }
}

/** Whether the `len` bytes at `name` are lz4, the one compressor. */
static int is_lz4(const char *name, uint32_t len)
{
    return len == 3u && name[0] == 'l' && name[1] == 'z' && name[2] == '4';
}

/** Read the unsigned int at `buf`, `len` bytes, as Linux's kstrtouint
 * with base 0: 0 with it in `*v`, or -EINVAL or -ERANGE. */
static int parse_uint(const char *buf, uint32_t len, uint32_t *v)
{
    unsigned long n;
    int rc = k_strtoul(buf, len, &n);

    if (rc != 0) {
        return rc;
    }
    if (n > 0xFFFFFFFFul) {
        return -ERANGE;
    }
    *v = (uint32_t)n;
    return 0;
}

/**
 * A write of a parameter's file: `len`, or -EINVAL for a value the
 * parameter does not take, as Linux's param_set_bool and param_set_uint
 * refuse one; -ENOENT for a compressor other than lz4, as Linux's answers
 * one the kernel lacks. A share above 100 is taken and counts as 100.
 */
static int32_t param_store(void *obj, int arg, const char *buf, uint32_t len)
{
    char text[8];
    uint32_t i, v, end = len;
    int on;

    (void)obj;
    switch (arg) {
    case PARAM_ACCEPT:
        if (parse_uint(buf, len, &v) != 0) {
            return -EINVAL;
        }
        _accept_percent = v;
        return (int32_t)len;
    case PARAM_COMPRESSOR:
        /* Linux's strim: the name without the spaces around it. */
        while (end > 0 && (buf[end - 1] == '\n' || buf[end - 1] == ' ' || buf[end - 1] == '\t')) {
            end--;
        }
        for (i = 0; i < end && (buf[i] == ' ' || buf[i] == '\t'); i++) {
        }
        if (!is_lz4(buf + i, end - i)) {
            return -ENOENT;
        }
        return (int32_t)len;
    case PARAM_ENABLED:
        for (i = 0; i < 2u && i < len; i++) {
            text[i] = buf[i];
        }
        text[i] = '\0';
        if (kcmdline_parse_bool(text, &on) != 0) {
            return -EINVAL;
        }
        _enabled = on;
        return (int32_t)len;
    default:
        if (parse_uint(buf, len, &v) != 0) {
            return -EINVAL;
        }
        _max_pool_percent = v;
        return (int32_t)len;
    }
}

/* The files of /sys/kernel/debug/zswap, as Linux's zswap_debugfs_init
 * makes them, and same_filled_pages, which Linux's zswap had while it
 * kept such pages. */
#define COUNT_POOL_LIMIT_HIT        0
#define COUNT_REJECT_RECLAIM_FAIL   1
#define COUNT_REJECT_ALLOC_FAIL     2
#define COUNT_REJECT_KMEMCACHE_FAIL 3
#define COUNT_REJECT_COMPRESS_FAIL  4
#define COUNT_REJECT_COMPRESS_POOR  5
#define COUNT_WRITTEN_BACK_PAGES    6
#define COUNT_POOL_TOTAL_SIZE       7
#define COUNT_STORED_PAGES          8
#define COUNT_SAME_FILLED_PAGES     9
#define COUNTS                      10

static const char *const count_names[COUNTS] = {
    "zswap/pool_limit_hit",        "zswap/reject_reclaim_fail",  "zswap/reject_alloc_fail",
    "zswap/reject_kmemcache_fail", "zswap/reject_compress_fail", "zswap/reject_compress_poor",
    "zswap/written_back_pages",    "zswap/pool_total_size",      "zswap/stored_pages",
    "zswap/same_filled_pages"};

/* The index of each count's file, the data its hooks are given. */
static int count_ids[COUNTS] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};

/** A count's file: the count in decimal and a newline, as Linux's
 * debugfs_create_u64 writes it; pool_total_size in bytes. */
static int32_t count_show(void *data, char *buf, uint32_t cap)
{
    struct zswap_counts c;
    uint64_t v;

    zswap_counts(&c);
    switch (*(const int *)data) {
    case COUNT_POOL_LIMIT_HIT:
        v = c.pool_limit_hit;
        break;
    case COUNT_REJECT_RECLAIM_FAIL:
        v = c.reject_reclaim_fail;
        break;
    case COUNT_REJECT_ALLOC_FAIL:
        v = c.reject_alloc_fail;
        break;
    case COUNT_REJECT_KMEMCACHE_FAIL:
        v = c.reject_kmemcache_fail;
        break;
    case COUNT_REJECT_COMPRESS_FAIL:
        v = c.reject_compress_fail;
        break;
    case COUNT_REJECT_COMPRESS_POOR:
        v = c.reject_compress_poor;
        break;
    case COUNT_WRITTEN_BACK_PAGES:
        v = c.zswpwb;
        break;
    case COUNT_POOL_TOTAL_SIZE:
        v = c.pool_pages * PAGE_SIZE;
        break;
    case COUNT_STORED_PAGES:
        v = c.stored;
        break;
    default:
        v = c.same_filled;
        break;
    }
    return put_u64(buf, cap, v);
}

static const struct debugfs_text_ops count_ops = {count_show, NULL};

void zswap_start(void)
{
    struct sysfs_attr attr;
    char name[16];
    int added[PARAMS];
    int made, dir, i, h = 0;

    classes_init();
    _enabled = kcmdline_param_bool("zswap.enabled", _enabled);
    _max_pool_percent = kcmdline_param_uint("zswap.max_pool_percent", _max_pool_percent);
    _accept_percent = kcmdline_param_uint("zswap.accept_threshold_percent", _accept_percent);
    if (kcmdline_value("zswap.compressor", name, sizeof(name)) &&
        !is_lz4(name, (uint32_t)k_strlen(name))) {
        klog(KLOG_WARN, "zswap", "compressor %s not available, using lz4", name);
    }
    _ready = 1;

    dir = sysfs_module_params("zswap", &made);
    attr.mode = 0644u;
    attr.show = param_show;
    attr.store = param_store;
    for (i = 0; dir >= 0 && i < PARAMS; i++) {
        attr.name = param_names[i];
        h = sysfs_add_attr(dir, &attr, NULL, i);
        if (h < 0) {
            sysfs_module_params_undo(made, added, i);
            break;
        }
        added[i] = h;
    }
    if (dir < 0 || h < 0) {
        klog(KLOG_WARN, "zswap", "failed: /sys/module/zswap not made: %d", dir < 0 ? dir : h);
    }
    for (i = 0; i < COUNTS; i++) {
        if (debugfs_create_text(count_names[i], 0444u, &count_ops, &count_ids[i]) != 0) {
            klog(KLOG_WARN, "zswap", "failed: /sys/kernel/debug/%s not made", count_names[i]);
            break;
        }
    }
    klog(KLOG_INFO, "zswap", "pool: lz4, %s, at most %u%% of memory", _enabled ? "on" : "off",
         (unsigned)_max_pool_percent);
}
