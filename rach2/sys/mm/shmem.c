/*
 * shmem.c: file bytes in memory, as shmem.h describes them.
 */

#include "shmem.h"
#include "commit.h"

#include "filemap.h"
#include "kheap.h"
#include "kmap.h"
#include "lru.h"
#include "mm.h"
#include "paging.h"
#include "pressure.h"
#include "rmap.h"
#include "swap.h"
#include "usercopy.h"
#include "../arch/arch.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/rcu.h"
#include "../lib/spinlock.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/wait_queue.h"

/* The most pages a file in memory has, SHMEM_MAX_SIZE of them. */
#define SHMEM_MAX_PAGES ((uint32_t)(SHMEM_MAX_SIZE / PAGE_SIZE))

/* Whether the table's entry `v` names a slot of swap, its swap entry
 * (`swap_pte`), and not a frame, whose low bits are 0. */
#define IS_SWAP(v) (((pte_t)(v) & PTE_SWAPMARK) != 0)

/* The bit of an entry that names a frame for a page that `shmem_allocate` set
 * aside and nobody has written, mapped or asked for again since, whose frame
 * holds zeros. Linux tells such a page by its folio, which is not up to date.
 * The bit goes with the frame, so that the entry of a slot never has it. */
#define SET_ASIDE ((uintptr_t)1)

/* The entry `v` without that bit: the frame's address, a slot's entry or 0. */
#define UNMARKED(v) ((v) & ~SET_ASIDE)

/* The tables that are `swap`, with the holds of the walks of them (`unuse`),
 * under `swappable_lock`, which is taken with no table's lock held. */
static struct shmem *_swappable;
static struct spinlock swappable_lock = SPINLOCK_INIT_NAMED("shmem list");

/* The table and the page of each frame such a table holds, by frame number,
 * from the first swapon (`shmem_swap_setup`); NULL before. A frame's two
 * words change under the lock of the table that holds it, and reclaim reads
 * the first under RCU and again under that lock. */
static struct shmem **_owner;
static uint32_t *_owner_page;
static size_t _owner_frames;

/* Their frames and their entries in swap, /proc/meminfo's Shmem, changed in
 * atomic steps (`count_add`). */
static size_t _resident, _swapped;

/* The frames that the tables of disk files hold (`disk`), changed in the same
 * way: once for a run of pages, since the fault that adds one is hot. */
static size_t _disk;

/* The number of the table made last, which starts at 0 and never wraps, under
 * a lock of its own, since i686 cannot count 64 bits in one step. */
static uint64_t _last_id;
static struct spinlock ids_lock = SPINLOCK_INIT_NAMED("shmem ids");

/* A table that leaves the list waits here for the walks' holds. */
static wait_queue_t _unuse_wq;

/** Add `delta` to the count at `p`, which tables with different locks
 * share, in one step. */
static void count_add(size_t *p, long delta)
{
    volatile uintptr_t *at = (volatile uintptr_t *)p;
    uintptr_t old;

    do {
        old = *at;
    } while (arch_atomic_cmpxchg_ptr(at, old, old + (uintptr_t)delta) != old);
}

/** Count `pages` frames more, or fewer when negative, that the table of `sh`
 * holds, when it is a disk file's. No lock is needed. */
static void disk_add(const struct shmem *sh, long pages)
{
    if (sh->disk && pages != 0) {
        count_add(&_disk, pages);
    }
}

void shmem_init(struct shmem *sh)
{
    uint32_t flags = spin_lock_irqsave(&ids_lock);

    sh->id = ++_last_id;
    spin_unlock_irqrestore(&ids_lock, flags);
    spin_lock_init(&sh->lock, "shmem");
    spin_lock_init(&sh->policy_lock, "shmem_policy");
    vm_spaces_init(&sh->spaces);
}

void shmem_map_count(struct shmem *sh, int on)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock);

    if (on) {
        sh->maps++;
    } else {
        sh->maps--;
    }
    spin_unlock_irqrestore(&sh->lock, flags);
}

int shmem_map_writable(struct shmem *sh)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock);
    int rc = sh->writable == SHMEM_SEALED ? -EPERM : 0;

    if (rc == 0) {
        sh->writable++;
    }
    spin_unlock_irqrestore(&sh->lock, flags);
    return rc;
}

void shmem_unmap_writable(struct shmem *sh)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock);

    sh->writable--;
    spin_unlock_irqrestore(&sh->lock, flags);
}

/* The most levels a table has, which reach the largest file's last page. */
#define LEVELS_MOST 6u
typedef char levels_reach_all[LEVELS_MOST * SHMEM_LEAF_BITS >= 32u ? 1 : -1];

/** The pages a table of `levels` levels reaches, one level at the least. */
static uint32_t reach(uint32_t levels)
{
    uint32_t bits = levels * SHMEM_LEAF_BITS;

    return bits < 32u ? 1u << bits : SHMEM_MAX_PAGES;
}

/** The bits of a page's number below the place it has in a node of the table
 * of `sh` that lies `depth` levels below the top one. */
static uint32_t shift_at(const struct shmem *sh, uint32_t depth)
{
    return (sh->levels - 1u - depth) * SHMEM_LEAF_BITS;
}

/** The leaf of page `i`, or NULL when a node on the way is missing or `i` lies
 * past the table's reach. `*shift` is then the bits of a page's number below
 * its place in the last node there is, so that none of the `1 << *shift` pages
 * around `i` has a leaf. Under the table's lock. */
static uintptr_t *leaf_of(const struct shmem *sh, uint32_t i, uint32_t *shift)
{
    uintptr_t *node = i < sh->npages ? sh->root : NULL;
    uint32_t depth;

    *shift = 0;
    for (depth = 0; node && depth + 1u < sh->levels; depth++) {
        *shift = shift_at(sh, depth);
        node = (uintptr_t *)node[(i >> *shift) % SHMEM_LEAF];
    }
    return node;
}

/** The table's entry for page `i`, or NULL when its leaf is missing or `i`
 * lies past the pages the table reaches. Under the table's lock. */
static uintptr_t *slot(const struct shmem *sh, uint32_t i)
{
    uint32_t shift;
    uintptr_t *leaf = leaf_of(sh, i, &shift);

    return leaf ? &leaf[i % SHMEM_LEAF] : NULL;
}

/** The first page from `i` on in a leaf the table has, or `npages` for none.
 * Every node has an entry (`nodes_cut`), so that the search passes 63 empty
 * places in a node of each level at the most. Under the table's lock. */
static uint32_t leaf_next(const struct shmem *sh, uint32_t i)
{
    uint32_t shift, next;

    while (sh->root && i < sh->npages) {
        if (leaf_of(sh, i, &shift)) {
            return i;
        }
        next = ((i >> shift) + 1u) << shift;
        if (next <= i) {
            break; /* past the last page a 32-bit number names */
        }
        i = next;
    }
    return sh->npages;
}

uint32_t shmem_next_leaf(struct shmem *sh, uint32_t pgoff)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock);
    uint32_t next = leaf_next(sh, pgoff);

    spin_unlock_irqrestore(&sh->lock, flags);
    return next;
}

/** Whether `node` has no entry. */
static int node_empty(const uintptr_t *node)
{
    uint32_t i;

    for (i = 0; i < SHMEM_LEAF && !node[i]; i++) {
    }
    return i == SHMEM_LEAF;
}

/** Take the leaf of page `i` out of the table when it has no entry, and each
 * node above it that has none then, as Linux's xas_delete_node does
 * (lib/xarray.c): the nodes, for `nodes_free`, or NULL. A table left with none
 * reaches no page. Under the table's lock. */
static uintptr_t *nodes_cut(struct shmem *sh, uint32_t i)
{
    uintptr_t *path[LEVELS_MOST], *gone = NULL, *node = i < sh->npages ? sh->root : NULL;
    uint32_t n = 0;

    while (node) {
        path[n++] = node;
        node = n < sh->levels ? (uintptr_t *)node[(i >> shift_at(sh, n - 1u)) % SHMEM_LEAF] : NULL;
    }
    while (n > 0 && node_empty(path[n - 1u])) {
        n--;
        if (n > 0) {
            path[n - 1u][(i >> shift_at(sh, n - 1u)) % SHMEM_LEAF] = 0;
        } else {
            sh->root = NULL;
        }
        path[n][0] = (uintptr_t)gone;
        gone = path[n];
    }
    if (!sh->root) {
        sh->levels = 0;
        sh->npages = 0;
    }
    return gone;
}

/** Free what `nodes_cut` took out, linked by their first entries. No lock of
 * the table's is held. */
static void nodes_free(uintptr_t *gone)
{
    while (gone) {
        uintptr_t *next = (uintptr_t *)gone[0];

        kfree(gone);
        gone = next;
    }
}

/** Take out and free the leaf of page `i`, and the nodes above it, that have no
 * entry, after a page that was not had. */
static void leaf_drop(struct shmem *sh, uint32_t i)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock);
    uintptr_t *gone = nodes_cut(sh, i);

    spin_unlock_irqrestore(&sh->lock, flags);
    nodes_free(gone);
}

/** Put the zeroed node `*spare` where the first node is missing on the way to
 * the leaf of page `i`, on top when the table does not reach the page, which
 * leaves it NULL. 1 when the leaf is there, 0 when another node is missing and
 * `*spare` is NULL. Under the table's lock. */
static int leaf_grow(struct shmem *sh, uint32_t i, uintptr_t **spare)
{
    uintptr_t *node;
    uint32_t depth;

    while (i >= sh->npages) {
        if (sh->root) {
            if (!*spare) {
                return 0;
            }
            (*spare)[0] = (uintptr_t)sh->root;
            sh->root = *spare;
            *spare = NULL;
        }
        sh->npages = reach(++sh->levels); /* a table with no node has any height */
    }
    if (!sh->root) {
        sh->root = *spare;
        *spare = NULL;
    }
    node = sh->root;
    for (depth = 0; node && depth + 1u < sh->levels; depth++) {
        uintptr_t *e = &node[(i >> shift_at(sh, depth)) % SHMEM_LEAF];

        if (!*e) {
            *e = (uintptr_t)*spare;
            *spare = NULL;
        }
        node = (uintptr_t *)*e;
    }
    return node != NULL;
}

/**
 * Make the leaf that holds page `i`, and the nodes above it: 0, though another
 * may have made them meanwhile, or -ENOMEM with no memory, or -EFBIG for a page
 * past those a file in memory may have, as Linux's shmem_get_folio_gfp answers
 * both (mm/shmem.c). Each node is allocated with no lock held, clean buffers
 * given back for it when the heap has no room (`mem_heap_room`), and put in
 * place under the table's lock, where one is still missing. A refusal leaves
 * no node without an entry behind.
 */
static int make_leaf(struct shmem *sh, uint32_t i)
{
    uintptr_t *spare = NULL;
    uint32_t flags;
    int made;

    if (i >= SHMEM_MAX_PAGES) {
        return -EFBIG;
    }
    for (;;) {
        flags = spin_lock_irqsave(&sh->lock);
        made = leaf_grow(sh, i, &spare);
        spin_unlock_irqrestore(&sh->lock, flags);
        if (made) {
            kfree(spare);
            return 0;
        }
        do {
            spare = kzalloc(sizeof(uintptr_t) * SHMEM_LEAF);
        } while (!spare && mem_heap_room() != 0);
        if (!spare) {
            break;
        }
    }
    leaf_drop(sh, i);
    return -ENOMEM;
}

/** The condition of the wait of `shmem_set_swap`: no walk holds `arg`. */
static int unuse_done(void *arg)
{
    return *(volatile const uint32_t *)&((const struct shmem *)arg)->unuse == 0;
}

void shmem_set_swap(struct shmem *sh, int on)
{
    uint32_t flags;

    if (!on == !sh->swap) {
        return;
    }
    flags = spin_lock_irqsave(&swappable_lock);
    while (!on && sh->unuse != 0) {
        spin_unlock_irqrestore(&swappable_lock, flags);
        (void)wq_wait_event_nointr(&_unuse_wq, unuse_done, sh);
        flags = spin_lock_irqsave(&swappable_lock);
    }
    if (on) {
        sh->swap_prev = NULL;
        sh->swap_next = _swappable;
        if (_swappable) {
            _swappable->swap_prev = sh;
        }
        _swappable = sh;
    } else {
        if (sh->swap_prev) {
            sh->swap_prev->swap_next = sh->swap_next;
        } else {
            _swappable = sh->swap_next;
        }
        if (sh->swap_next) {
            sh->swap_next->swap_prev = sh->swap_prev;
        }
        sh->swap_prev = sh->swap_next = NULL;
    }
    sh->swap = on != 0;
    spin_unlock_irqrestore(&swappable_lock, flags);
}

/**
 * The next table after `sh`, or the first with `sh` NULL, on the list of
 * those that are `swap`, held (`unuse`) so that it stays there while the
 * caller reads it with no lock, and `sh`'s hold given back; NULL at the end.
 * With `swapped` a table with no page in swap is passed over.
 */
static struct shmem *swappable_next(struct shmem *sh, int swapped)
{
    uint32_t flags = spin_lock_irqsave(&swappable_lock);
    struct shmem *next = sh ? sh->swap_next : _swappable;
    int last = 0;

    while (next && swapped && *(volatile uint32_t *)&next->swapped == 0) {
        next = next->swap_next;
    }
    if (next) {
        next->unuse++;
    }
    if (sh) {
        last = --sh->unuse == 0;
    }
    spin_unlock_irqrestore(&swappable_lock, flags);
    if (last) {
        wq_wake_all(&_unuse_wq);
    }
    return next;
}

/** Give back the hold `swappable_next` took of `sh`. */
static void swappable_put(struct shmem *sh)
{
    uint32_t flags = spin_lock_irqsave(&swappable_lock);
    int last = --sh->unuse == 0;

    spin_unlock_irqrestore(&swappable_lock, flags);
    if (last) {
        wq_wake_all(&_unuse_wq);
    }
}

/** Once swap is set up, record that the table of `sh` holds the frame
 * `phys` as page `i`, unless that is recorded, and keep the frame on the
 * page lists while nothing maps it. Under the table's lock. */
static void own_frame(struct shmem *sh, uint32_t i, uintptr_t phys)
{
    size_t f = phys / PAGE_SIZE;

    if (rcu_dereference(struct shmem *, _owner) && f < _owner_frames && _owner[f] != sh) {
        _owner_page[f] = i;
        rcu_assign_pointer(_owner[f], sh);
        lru_hold(phys);
    }
}

/** Count the frame `phys`, which the table of `sh` has just taken as page
 * `i`, and record it (`own_frame`). Under the table's lock. */
static void own(struct shmem *sh, uint32_t i, uintptr_t phys)
{
    if (sh->swap) {
        count_add(&_resident, 1);
        own_frame(sh, i, phys);
    }
}

/** Undo `own` for the frame `phys`, which the table of `sh` lets go. Under
 * the table's lock. */
static void disown(struct shmem *sh, uintptr_t phys)
{
    size_t f = phys / PAGE_SIZE;

    if (!sh->swap) {
        return;
    }
    count_add(&_resident, -1);
    if (rcu_dereference(struct shmem *, _owner) && f < _owner_frames && _owner[f] == sh) {
        _owner[f] = NULL;
        lru_unhold(phys);
    }
}

void shmem_size_set(struct shmem *sh, uint64_t size)
{
    volatile uint32_t *moves = &sh->size_moves;
    uint32_t flags = spin_lock_irqsave(&sh->lock);

    (*moves)++;
    k_barrier();
    sh->size = size;
    k_barrier();
    (*moves)++;
    spin_unlock_irqrestore(&sh->lock, flags);
}

uint64_t shmem_size(const struct shmem *sh)
{
    const volatile struct shmem *now = sh;
    uint32_t moves;
    uint64_t size;

    for (;;) {
        moves = now->size_moves;
        k_barrier();
        size = now->size;
        k_barrier();
        if (!(moves & 1u) && now->size_moves == moves) {
            return size;
        }
        arch_relax();
    }
}

/** Whether `used` pages fill the quota `q`. */
static int quota_filled(const struct shmem_quota *q, size_t used)
{
    size_t limit = *(volatile const size_t *)&q->limit;

    return q->cap ? used >= q->cap() : limit && used >= limit;
}

/** Take a page of the quota `q`: 1, or 0 when it has no room. The look at
 * the limit and the count are one step, so that files that grow at once
 * never pass it. */
static int quota_take(struct shmem_quota *q)
{
    volatile uintptr_t *at = (volatile uintptr_t *)&q->used;
    uintptr_t old;

    do {
        old = *at;
        if (quota_filled(q, old)) {
            return 0;
        }
    } while (arch_atomic_cmpxchg_ptr(at, old, old + 1u) != old);
    return 1;
}

/** The address space of the calling process, whose size the overcommit
 * policy reads, or NULL for a kernel thread. */
static const vm_space_t *caller_space(void)
{
    return current_proc && current_proc->mm ? &current_proc->mm->vm : NULL;
}

int shmem_commit(struct shmem *sh, uint32_t pages)
{
    int rc = commit_take(caller_space(), pages);

    if (rc != 0) {
        return rc;
    }
    sh->commit += pages;
    sh->commit_each = 0;
    return 0;
}

/** Charge a page for the table of `sh` to its quota and the committed
 * memory, before its frame is had: 1, or 0 when the quota has no room or
 * the overcommit policy refuses it (`commit_each`). No lock is needed. */
static int charge(struct shmem *sh)
{
    if (sh->quota && !quota_take(sh->quota)) {
        return 0;
    }
    if (sh->commit_each && commit_take(caller_space(), 1) != 0) {
        if (sh->quota) {
            count_add(&sh->quota->used, -1);
        }
        return 0;
    }
    return 1;
}

/** Give back the charge of `pages` pages of `sh`. No lock is needed. */
static void uncharge(struct shmem *sh, uint32_t pages)
{
    if (sh->quota) {
        count_add(&sh->quota->used, -(long)pages);
    }
    if (sh->commit_each) {
        vm_commit_add(-(long)pages);
    }
}

/** Put the frame `phys`, with a reference for the table, in the empty entry
 * `e` of page `i` of `sh`, whose charge is taken. Under the table's lock. */
static void fill_entry(struct shmem *sh, uintptr_t *e, uint32_t i, uintptr_t phys)
{
    *e = phys;
    sh->held++;
    if (sh->commit_each) {
        sh->commit++;
    }
    own(sh, i, phys);
    if (sh->disk) {
        lru_file_hold(phys, LRU_FILE_TABLE);
    }
}

/** Empty the entry `e` of `sh`: a slot of swap it names goes back, and a
 * frame is returned, whose reference the caller drops, else 0. The caller
 * gives the page's charge back (`uncharge`). Under the table's lock. */
static uintptr_t clear_entry(struct shmem *sh, uintptr_t *e)
{
    uintptr_t v = UNMARKED(*e);

    *e = 0;
    if (sh->commit_each) {
        sh->commit--;
    }
    if (IS_SWAP(v)) {
        swap_entry_free((pte_t)v);
        sh->swapped--;
        count_add(&_swapped, -1);
        return 0;
    }
    disown(sh, v);
    if (sh->disk) {
        lru_file_drop(v, LRU_FILE_TABLE);
    }
    sh->held--;
    return v;
}

/**
 * Bring page `i` of `sh`, whose entry named the slot `v`, back from swap:
 * from the swap cache, or read from the slot into a new frame, which sleeps,
 * after which the entry is looked at again. 1 when this call read the page
 * from its slot, 0 when it did not or the entry is another now, whoever
 * brought the page back or freed it; -ENOMEM when no frame could be had, -EIO
 * when the slot could not be read. The caller holds no lock of the table's
 * and looks the entry up again after.
 */
static int swap_in(struct shmem *sh, uint32_t i, uintptr_t v)
{
    swap_slot_t s = swap_slot_of((pte_t)v);
    uintptr_t *e, phys = 0;
    uint32_t flags;
    int rc, major = 0;

    if (s == 0) {
        klog(KLOG_ERR, "shmem", "swap: a bad entry 0x%lx at page %u", (unsigned long)v,
             (unsigned)i);
        return -EIO;
    }
    rc = swap_cache_get(s, &phys);
    if (rc < 0) {
        swap_wait_read(s);
        return 0;
    }
    if (rc == 0) {
        phys = alloc_swapin_frame(swap_fault_group(s));
        if (phys == 0) {
            return -ENOMEM;
        }
        rc = swap_read(s, phys);
        if (rc == -EEXIST || rc == -ENOENT) {
            free_frame(phys);
            return 0;
        }
        if (rc != 0) {
            free_frame(phys);
            return -EIO;
        }
        major = 1;
    }
    flags = spin_lock_irqsave(&sh->lock);
    e = slot(sh, i);
    /* The slot may have been freed and given to this page again meanwhile,
     * with another frame: the cache says whose it is. */
    if (!e || *e != v || !swap_cache_is(phys, s)) {
        spin_unlock_irqrestore(&sh->lock, flags);
        swap_unmapped(phys); /* the cache's frame, while still held */
        frame_unref(phys);
        return 0;
    }
    *e = phys; /* the table takes the caller's reference */
    sh->swapped--;
    sh->held++;
    count_add(&_swapped, -1);
    own(sh, i, phys);
    (void)swap_take(s, phys);
    spin_unlock_irqrestore(&sh->lock, flags);
    return major;
}

/** Whether page `i` lies past the size of `sh`, whose lock is held. */
static int past_size(const struct shmem *sh, uint32_t i)
{
    return (uint64_t)i * PAGE_SIZE >= sh->size;
}

/** The entry of page `i` of `sh`, 0 for one with none, or its frame, with a
 * reference taken for the caller. */
static uintptr_t entry_get(struct shmem *sh, uint32_t i)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock);
    const uintptr_t *e = slot(sh, i);
    uintptr_t v = e ? UNMARKED(*e) : 0;

    if (v && !IS_SWAP(v)) {
        frame_ref(v);
    }
    spin_unlock_irqrestore(&sh->lock, flags);
    return v;
}

/** The frame of page `i` in `*phys`, with a reference for the caller, or 0
 * when the page has none, read back when it is in swap (`swap_in`): 0, or
 * -ENOMEM or -EIO. Sleeps. */
static int frame_get_back(struct shmem *sh, uint32_t i, uintptr_t *phys)
{
    int rc;

    *phys = 0;
    for (;;) {
        uintptr_t v = entry_get(sh, i);

        if (!IS_SWAP(v)) {
            *phys = v;
            return 0;
        }
        rc = swap_in(sh, i, v);
        if (rc < 0) {
            return rc;
        }
    }
}

/* How `page_at` takes a page: only within the size, and for `shmem_allocate`,
 * which marks a page it makes as set aside and leaves the mark of another. */
#define TAKE_SIZED 1u
#define TAKE_ASIDE 2u

/** What one look of `page_at` at an entry found. */
#define LOOK_FRAME 0 /* its frame, a reference taken */
#define LOOK_SWAP  1 /* its slot of swap */
#define LOOK_EMPTY 2 /* nothing, and no frame to put there */
#define LOOK_LEAF  3 /* no leaf */
#define LOOK_PAST  4 /* the page is past the size */

/** Look at page `i` of `sh` in one hold of the lock, for `page_at`, and put
 * the frame `*spare`, charged and with a reference for the table, in an
 * empty entry, which leaves it 0. A page taken without TAKE_ASIDE is about to
 * be written or mapped, so it counts as set aside no more. `*v` is the entry,
 * the frame for LOOK_FRAME. */
static int page_look(struct shmem *sh, uint32_t i, uint32_t how, uintptr_t *spare, uintptr_t *v)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock);
    uintptr_t *e = slot(sh, i);
    int got = LOOK_FRAME;

    *v = e ? *e : 0;
    if ((how & TAKE_SIZED) && past_size(sh, i)) {
        got = LOOK_PAST;
    } else if (!e) {
        got = LOOK_LEAF;
    } else if (IS_SWAP(*v)) {
        got = LOOK_SWAP;
    } else if (*v == 0 && *spare == 0) {
        got = LOOK_EMPTY;
    } else {
        if (*v == 0) {
            fill_entry(sh, e, i, *spare);
            *e |= SET_ASIDE;
            *spare = 0;
        }
        if (!(how & TAKE_ASIDE)) {
            *e = UNMARKED(*e);
        }
        *v = UNMARKED(*e);
        frame_ref(*v);
    }
    spin_unlock_irqrestore(&sh->lock, flags);
    return got;
}

/** The frame of page `i`, with a reference taken for the caller, made and
 * zeroed when there is none and read back when it is in swap (`swap_in`),
 * with `*major` set when it was read from its slot; 0 with `*err` -ENXIO
 * with TAKE_SIZED when the page is past the size, -EFBIG when it is past the
 * pages a file in memory may have, since a mapping asks for its page by an
 * offset the caller chose, -ENOSPC when the quota has no room or the
 * overcommit policy refuses the page (`charge`), -ENOMEM when no frame or no
 * node of the table can be had, or -EIO. What a page needs is allocated with
 * no lock held, which may sleep, so the entry is looked at again after. A
 * refusal leaves no leaf made for the page behind. */
static uintptr_t page_at(struct shmem *sh, uint32_t i, uint32_t how, int *err, int *major)
{
    uintptr_t spare = 0, v = 0;
    int rc = 0;

    while (rc >= 0) {
        int got = page_look(sh, i, how, &spare, &v);

        if (got == LOOK_FRAME) {
            break;
        }
        if (got == LOOK_PAST) {
            rc = -ENXIO;
        } else if (got == LOOK_LEAF) {
            rc = make_leaf(sh, i);
        } else if (got == LOOK_SWAP) {
            rc = swap_in(sh, i, v);
            *major |= rc > 0;
        } else if (!charge(sh)) {
            rc = -ENOSPC;
        } else {
            spare = alloc_user_frame();
            if (spare != 0 && paging_zero_frame(spare) != 0) {
                free_frame(spare);
                spare = 0;
            }
            if (spare == 0) {
                uncharge(sh, 1);
                rc = -ENOMEM;
            }
        }
    }
    if (spare != 0) {
        free_frame(spare); /* another made the page meanwhile, or it is past the end */
        uncharge(sh, 1);
    }
    if (rc < 0) {
        leaf_drop(sh, i);
        *err = rc;
        return 0;
    }
    return v;
}

int32_t shmem_read(struct shmem *sh, void *buf, uint32_t count, uint64_t off)
{
    uint8_t *out = (uint8_t *)buf;
    uint32_t done = 0;

    while (done < count && off + done < shmem_size(sh)) {
        uint64_t at = off + done, size;
        uint32_t in = (uint32_t)(at % PAGE_SIZE);
        uint32_t take = PAGE_SIZE - in, left;
        uintptr_t phys;
        int rc = frame_get_back(sh, (uint32_t)(at / PAGE_SIZE), &phys);

        if (rc < 0) {
            return done ? (int32_t)done : rc;
        }
        size = shmem_size(sh); /* a truncation sets it before it frees a page */
        if (at >= size) {
            if (phys) {
                free_frame(phys);
            }
            break;
        }
        if (take > count - done) {
            take = count - done;
        }
        if (take > size - at) {
            take = (uint32_t)(size - at);
        }
        if (phys) {
            left = (uint32_t)kmap_to_buffer(out + done, phys + in, take);
            if (sh->swap) {
                lru_mark_accessed(phys);
            }
            free_frame(phys);
        } else {
            left = (uint32_t)copy_to_buffer(out + done, NULL, take, BUFFER_FAULT);
        }
        done += take - left;
        if (left != 0) {
            return done ? (int32_t)done : -EFAULT;
        }
    }
    return (int32_t)done;
}

/** `page_at` for page `i` that a system call writes: one that the group's
 * memory.max refused is asked for again while the group gives pages of files
 * back for it (`mem_limit_room`). A fault does so once it has let go the
 * regions' lock, which keeps reclaim from the pages of its own space. */
static uintptr_t page_to_write(struct shmem *sh, uint32_t i, int *err, int *major)
{
    uintptr_t phys;

    do {
        phys = page_at(sh, i, 0, err, major);
    } while (!phys && *err == -ENOMEM && mem_limit_room());
    return phys;
}

int32_t shmem_write(struct shmem *sh, const void *buf, uint32_t count, uint64_t off)
{
    const uint8_t *in = (const uint8_t *)buf;
    uint32_t done = 0;
    int err = -ENOSPC, major = 0;

    if (off >= SHMEM_MAX_SIZE || count > SHMEM_MAX_SIZE - off) {
        return -EFBIG;
    }
    while (done < count) {
        uint32_t i = (uint32_t)((off + done) / PAGE_SIZE);
        uint32_t at = (uint32_t)((off + done) % PAGE_SIZE);
        uint32_t take = PAGE_SIZE - at, left;
        uintptr_t phys = page_to_write(sh, i, &err, &major);
        uint8_t *page;

        if (take > count - done) {
            take = count - done;
        }
        if (!phys) {
            break;
        }
        page = kmap_temp(phys);
        if (!page) {
            free_frame(phys);
            err = -ENOMEM;
            break;
        }
        left = (uint32_t)copy_from_buffer(page + at, in + done, take, BUFFER_NOFAULT);
        kunmap_temp(page);
        if (sh->swap) {
            lru_mark_accessed(phys);
        }
        free_frame(phys);
        done += take - left;
        if (take != left && off + done > shmem_size(sh)) {
            shmem_size_set(sh, off + done);
        }
        if (left != 0) {
            return (int32_t)done;
        }
    }
    return done || count == 0 ? (int32_t)done : err;
}

/* The pages one hold of a table's lock frees at most, as Linux's folio
 * batch bounds a step of a truncation. */
#define CUT_BATCH 32u

/**
 * Free pages of `sh`, at most CUT_BATCH in one hold of the lock, from page
 * `*at` on, which moves past them, in the first leaf there, and the leaf once
 * its end is reached and it holds none (`nodes_cut`). `*work` counts the
 * entries of the leaves done. 0 at the table's end, else 1.
 */
static int cut_step(struct shmem *sh, uint32_t *at, uint32_t *work)
{
    uintptr_t gone[CUT_BATCH], *frames, *nodes = NULL;
    uint32_t i, n = 0, pages = 0, shift, flags;

    flags = spin_lock_irqsave(&sh->lock);
    *at = leaf_next(sh, *at);
    frames = leaf_of(sh, *at, &shift);
    if (!frames) {
        spin_unlock_irqrestore(&sh->lock, flags);
        return 0;
    }
    for (i = *at % SHMEM_LEAF; i < SHMEM_LEAF && pages < CUT_BATCH; i++) {
        if (frames[i]) {
            gone[n] = clear_entry(sh, &frames[i]);
            n += gone[n] != 0;
            pages++;
        }
    }
    if (i == SHMEM_LEAF) {
        nodes = nodes_cut(sh, *at);
        *work += SHMEM_LEAF;
    }
    *at = *at - *at % SHMEM_LEAF + i;
    spin_unlock_irqrestore(&sh->lock, flags);
    uncharge(sh, pages);
    disk_add(sh, -(long)n);
    while (n > 0) {
        free_frame(gone[--n]);
    }
    nodes_free(nodes);
    return *at != 0; /* 0 past the last page a 32-bit number names */
}

/**
 * Free the pages of `sh` from page `keep` on, and the leaves left with none.
 * With `give_way` set, the walk gives way after every SHMEM_WALK entries
 * (`sched_give_way`), as Linux's shmem_undo_range calls cond_resched after
 * each batch of folios (mm/shmem.c:1060 and 1101).
 */
static void cut_pages(struct shmem *sh, uint32_t keep, int give_way)
{
    uint32_t at = keep, work = 0;

    while (cut_step(sh, &at, &work)) {
        if (give_way && work >= SHMEM_WALK) {
            sched_give_way();
            work = 0;
        }
    }
}

/** Whether the table of `sh`, a disk file's, holds a page from page `first`
 * on. A shared mapping maps only the table's frames, so a truncation that
 * frees none, as a growth of the file does unless a read-around from the
 * disk put a page past its end, need not walk every process's regions
 * (`filemap_shmem_cut`). */
static int holds_from(struct shmem *sh, uint32_t first)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock);
    uint32_t at = leaf_next(sh, first), shift;
    const uintptr_t *frames;
    int holds = 0;

    while (!holds && (frames = leaf_of(sh, at, &shift)) != NULL) {
        do {
            holds = frames[at % SHMEM_LEAF] && !IS_SWAP(frames[at % SHMEM_LEAF]);
        } while (++at % SHMEM_LEAF && !holds);
        at = at != 0 ? leaf_next(sh, at) : sh->npages;
    }
    spin_unlock_irqrestore(&sh->lock, flags);
    return holds;
}

int shmem_truncate(struct shmem *sh, uint64_t size)
{
    uint64_t old = shmem_size(sh);
    uint32_t keep, tail = (uint32_t)(size % PAGE_SIZE);
    uintptr_t last = 0;
    int rc;

    if (size > SHMEM_MAX_SIZE) {
        return -EFBIG;
    }
    keep = (uint32_t)((size + PAGE_SIZE - 1) / PAGE_SIZE);
    /* The tail first, so that a page that cannot be read changes nothing. */
    if (tail && size < old) {
        rc = frame_get_back(sh, keep - 1u, &last);
        if (rc < 0) {
            return rc;
        }
    } else if (tail) {
        last = entry_get(sh, keep - 1u);
        last = IS_SWAP(last) ? 0 : last;
    }
    if (last) {
        uint32_t flags;
        uint8_t *page = kmap_cpu(last, &flags);

        k_memset(page + tail, 0, PAGE_SIZE - tail);
        kunmap_cpu(page, flags);
        free_frame(last);
    }
    shmem_size_set(sh, size);
    if (size < old || (sh->disk && sh->maps && holds_from(sh, keep))) {
        filemap_shmem_cut(sh, keep);
    }
    cut_pages(sh, keep, !sh->disk);
    return 0;
}

int shmem_get_page(struct shmem *sh, uint32_t pgoff, int sized, uintptr_t *phys)
{
    int err = -ENOSPC, major = 0;

    *phys = page_at(sh, pgoff, sized ? TAKE_SIZED : 0, &err, &major);
    return *phys ? major : err;
}

uintptr_t shmem_map_page(struct shmem *sh, uint32_t pgoff)
{
    uintptr_t phys;

    return shmem_get_page(sh, pgoff, 0, &phys) >= 0 ? phys : 0;
}

uintptr_t shmem_resident(struct shmem *sh, uint32_t pgoff)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock);
    const uintptr_t *e = slot(sh, pgoff);
    uintptr_t v = e && !IS_SWAP(*e) ? UNMARKED(*e) : 0;

    spin_unlock_irqrestore(&sh->lock, flags);
    return v;
}

uint32_t shmem_resident_run(struct shmem *sh, uint32_t first, uint32_t count)
{
    uint32_t i, have = 0, flags = spin_lock_irqsave(&sh->lock);
    const uintptr_t *e = NULL;

    for (i = 0; i < count; i++) {
        e = e && (first + i) % SHMEM_LEAF != 0 ? e + 1 : slot(sh, first + i);
        have |= (uint32_t)(e && *e && !IS_SWAP(*e)) << i;
    }
    spin_unlock_irqrestore(&sh->lock, flags);
    return have;
}

int shmem_incore(struct shmem *sh, uint32_t pgoff)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock);
    const uintptr_t *e = slot(sh, pgoff);
    uintptr_t v = e ? *e : 0;

    spin_unlock_irqrestore(&sh->lock, flags);
    return IS_SWAP(v) ? swap_cache_ready(swap_slot_of((pte_t)v)) : v != 0 && !(v & SET_ASIDE);
}

uint32_t shmem_lend_run(struct shmem *sh, uint32_t first, uint32_t count, int sized,
                        uintptr_t *phys)
{
    uint32_t i, have = 0, flags = spin_lock_irqsave(&sh->lock);
    const uintptr_t *e = NULL;

    for (i = 0; i < count; i++) {
        e = e && (first + i) % SHMEM_LEAF != 0 ? e + 1 : slot(sh, first + i);
        phys[i] =
            e && !IS_SWAP(*e) && !(*e & SET_ASIDE) && !(sized && past_size(sh, first + i)) ? *e : 0;
        have |= (uint32_t)(phys[i] != 0) << i;
    }
    frame_ref_some(phys, have, 1);
    spin_unlock_irqrestore(&sh->lock, flags);
    return have;
}

/* What `count_range` counts: the entries that hold a frame, those that name
 * a slot of swap, or those whose frame a device's pin holds. */
#define COUNT_FRAMES  0
#define COUNT_SWAPPED 1
#define COUNT_PINNED  2

/** Count the entries of [first, last] of the kind `what`, as `shmem_count`
 * says, the leaves of SHMEM_WALK entries in one hold of the lock. */
static uint64_t count_range(struct shmem *sh, uint32_t first, uint32_t last, int what)
{
    uint32_t at = first, i, work, shift, flags;
    const uintptr_t *frames;
    uint64_t count = 0;

    if (last >= SHMEM_MAX_PAGES) {
        last = SHMEM_MAX_PAGES - 1u;
    }
    do {
        flags = spin_lock_irqsave(&sh->lock);
        for (work = 0; work < SHMEM_WALK; work += SHMEM_LEAF) {
            at = leaf_next(sh, at);
            frames = at <= last ? leaf_of(sh, at, &shift) : NULL;
            if (!frames) {
                break;
            }
            for (i = at % SHMEM_LEAF; i < SHMEM_LEAF && at <= last; i++, at++) {
                count += frames[i] != 0 && !IS_SWAP(frames[i]) == (what != COUNT_SWAPPED) &&
                         (what != COUNT_PINNED || frame_pinned(UNMARKED(frames[i])));
            }
        }
        spin_unlock_irqrestore(&sh->lock, flags);
        if (work >= SHMEM_WALK) {
            sched_service_point();
        }
    } while (work >= SHMEM_WALK);
    return count;
}

uint64_t shmem_count(struct shmem *sh, uint32_t first, uint32_t last)
{
    return count_range(sh, first, last, COUNT_FRAMES);
}

uint64_t shmem_swapped_in(struct shmem *sh, uint32_t first, uint32_t last)
{
    return *(volatile uint32_t *)&sh->swapped ? count_range(sh, first, last, COUNT_SWAPPED) : 0;
}

int shmem_seek(struct shmem *sh, int hole, uint64_t from, uint64_t *at)
{
    uint64_t size = shmem_size(sh);
    uint32_t i = (uint32_t)(from >> 12), end = (uint32_t)((size + PAGE_SIZE - 1u) >> 12);
    uint32_t work, next, flags;
    int found = 0;

    if (from >= size) {
        return -ENXIO;
    }
    while (!found && i < end) {
        flags = spin_lock_irqsave(&sh->lock);
        for (work = 0; work < SHMEM_WALK && !found && i < end; work++) {
            const uintptr_t *e = slot(sh, i);

            found = (e && *e && !(*e & SET_ASIDE)) == !hole;
            if (!found) {
                next = e ? i + 1u : leaf_next(sh, i);
                i = next > i ? next : end; /* no page past the table */
            }
        }
        spin_unlock_irqrestore(&sh->lock, flags);
        if (!found && i < end) {
            sched_service_point();
        }
    }
    if (!found && !hole) {
        return -ENXIO;
    }
    *at = !found ? size : (uint64_t)i << 12 > from ? (uint64_t)i << 12 : from;
    return 0;
}

int shmem_deny_writable(struct shmem *sh)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock);
    uint32_t writable = sh->writable;

    if (writable == 0) {
        sh->writable = SHMEM_SEALED;
    }
    spin_unlock_irqrestore(&sh->lock, flags);
    if (writable != 0) {
        return writable == SHMEM_SEALED ? 0 : -EBUSY;
    }
    if (count_range(sh, 0, SHMEM_MAX_PAGES - 1u, COUNT_PINNED) != 0) {
        flags = spin_lock_irqsave(&sh->lock);
        sh->writable = 0;
        spin_unlock_irqrestore(&sh->lock, flags);
        return -EBUSY;
    }
    return 0;
}

uint32_t shmem_adopt_run(struct shmem *sh, uint32_t first, uint32_t which, uintptr_t *phys)
{
    uintptr_t *e, old;
    uint32_t i, got = 0, flags;
    long joined = 0;

    for (i = 0; i < 32u && which >> i != 0; i++) {
        if (!(which & (1u << i))) {
            continue;
        }
        do {
            flags = spin_lock_irqsave(&sh->lock);
            e = slot(sh, first + i);
            if (e) {
                break;
            }
            spin_unlock_irqrestore(&sh->lock, flags);
        } while (make_leaf(sh, first + i) == 0);
        old = phys[i];
        if (!e) {
            phys[i] = 0;
        } else if (*e && !IS_SWAP(*e)) {
            *e = UNMARKED(*e); /* the caller maps it */
            phys[i] = *e;
            frame_ref(phys[i]);
        } else {
            if (*e) {
                (void)clear_entry(sh, e); /* the caller's frame is the page now */
                uncharge(sh, 1);
            }
            if (sh->quota) {
                count_add(&sh->quota->used, 1);
            }
            if (sh->commit_each) {
                vm_commit_add(1);
            }
            fill_entry(sh, e, first + i, old);
            joined++;
            old = 0;
        }
        if (e) {
            spin_unlock_irqrestore(&sh->lock, flags);
        }
        if (old) {
            free_frame(old);
            free_frame(old);
        }
        got |= (uint32_t)(phys[i] != 0) << i;
    }
    disk_add(sh, joined);
    return got;
}

uintptr_t shmem_adopt(struct shmem *sh, uint32_t pgoff, uintptr_t phys)
{
    frame_ref(phys);
    (void)shmem_adopt_run(sh, pgoff, 1u, &phys);
    return phys;
}

int shmem_take(struct shmem *sh, uint32_t pgoff, uintptr_t phys,
               int (*may)(void *arg, uint32_t pgoff, uintptr_t phys), void *arg)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock);
    uintptr_t *e = slot(sh, pgoff), *nodes = NULL;
    int took = e && phys && UNMARKED(*e) == phys && may(arg, pgoff, phys);

    if (took) {
        (void)clear_entry(sh, e);
        nodes = nodes_cut(sh, pgoff);
    }
    spin_unlock_irqrestore(&sh->lock, flags);
    nodes_free(nodes);
    if (took) {
        uncharge(sh, 1);
        disk_add(sh, -1);
    }
    return took;
}

uintptr_t shmem_next(struct shmem *sh, uint32_t *pgoff, uint32_t *looks)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock);
    uintptr_t phys = 0;

    while (phys == 0 && *looks != 0 && *pgoff < sh->npages) {
        const uintptr_t *e = slot(sh, *pgoff);

        phys = e && !IS_SWAP(*e) ? UNMARKED(*e) : 0;
        if (phys == 0) {
            *pgoff = e ? *pgoff + 1u : leaf_next(sh, *pgoff);
        }
        --*looks;
    }
    spin_unlock_irqrestore(&sh->lock, flags);
    return phys;
}

/** The first page from `i` to `last` that the table of `sh` has neither in a
 * frame nor in swap, or the page after `last`, or after the SHMEM_WALK pages
 * that one hold of the lock looks at. A page it passes counts as set aside no
 * more, unless the call that failed last made it (`undone_from`). */
static uint32_t first_missing(struct shmem *sh, uint32_t i, uint32_t last)
{
    uint32_t work, flags = spin_lock_irqsave(&sh->lock);

    for (work = 0; work < SHMEM_WALK && i <= last; work++, i++) {
        uintptr_t *e = slot(sh, i);

        if (!e || !*e) {
            break;
        }
        if (i < sh->undone_from || i >= sh->undone_to) {
            *e = UNMARKED(*e);
        }
    }
    spin_unlock_irqrestore(&sh->lock, flags);
    return i;
}

/** Note that `shmem_allocate` from page `first` on failed at page `i`, for the
 * call that asks again. */
static void allocate_failed(struct shmem *sh, uint32_t first, uint32_t i)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock);

    if (i > first) {
        sh->undone_from = first;
        sh->undone_to = i;
    }
    spin_unlock_irqrestore(&sh->lock, flags);
}

/** Note that `shmem_allocate` of the pages `first` to `last` has them all, so
 * that the next call is their second. */
static void allocate_done(struct shmem *sh, uint32_t first, uint32_t last)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock);

    if (first < sh->undone_to && last >= sh->undone_from) {
        sh->undone_from = 0;
        sh->undone_to = 0;
    }
    spin_unlock_irqrestore(&sh->lock, flags);
}

int shmem_allocate(struct shmem *sh, uint64_t off, uint64_t len)
{
    uint32_t first, i, next, last;

    if (off >= SHMEM_MAX_SIZE || len > SHMEM_MAX_SIZE - off) {
        return -EFBIG;
    }
    first = (uint32_t)(off >> 12);
    last = (uint32_t)((off + len - 1u) >> 12);
    for (i = first; i <= last; i = next) {
        next = first_missing(sh, i, last);
        if (next == i) {
            int err = -ENOSPC, major = 0;
            uintptr_t phys = page_at(sh, i, TAKE_ASIDE, &err, &major);

            if (phys == 0) {
                allocate_failed(sh, first, i);
                return err;
            }
            free_frame(phys);
            next = i + 1u;
        }
        if (next / SHMEM_WALK != i / SHMEM_WALK) {
            sched_give_way();
        }
    }
    allocate_done(sh, first, last);
    return 0;
}

/** Wait for the flush of the translations that the swap entry `v` of a
 * table took the place of, when reclaim's batch still has it to make
 * (`struct unmap_batch`): until then a store through one would go to a frame
 * whose page a punch drops. 1 after a wait, which may have slept, and 0 when
 * none was due. The caller holds no lock of the table's. */
static int flush_waited(uintptr_t v)
{
    swap_slot_t s = swap_slot_of((pte_t)v);
    uintptr_t phys = 0;
    int rc = s ? swap_cache_get(s, &phys) : 0;

    if (rc > 0) {
        frame_unref(phys);
    } else if (rc < 0) {
        swap_wait_read(s);
    }
    return rc < 0;
}

/* What one look of `punch_page` at a page left to do. */
#define PUNCH_DONE 0 /* nothing: it reads as zeros */
#define PUNCH_LEAF 1 /* nothing, and its leaf is missing */
#define PUNCH_SWAP 2 /* it is in swap, and a part of it is to stay */
#define PUNCH_WAIT 3 /* it is in swap and may be mapped: `flush_waited` */

/** Make the bytes `from` to `to - 1` of page `i` of `sh` zeros, in one hold
 * of the lock: a whole page is freed while no mapping maps the memory, and a
 * whole page in swap gives its slot back, for a memory with mappings only
 * when its entry is `flushed`; any other is zeroed in its frame. A leaf left
 * with no page goes too. `*v` is the entry. */
static int punch_page(struct shmem *sh, uint32_t i, uint32_t from, uint32_t to, uintptr_t flushed,
                      uintptr_t *v)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock), irq;
    uintptr_t *e = slot(sh, i), *nodes = NULL, gone = 0;
    int whole = from == 0 && to == PAGE_SIZE, freed = 0, rc = PUNCH_DONE;

    *v = e ? *e : 0;
    if (!e) {
        rc = PUNCH_LEAF;
    } else if (IS_SWAP(*v) && !whole) {
        rc = PUNCH_SWAP;
    } else if (IS_SWAP(*v) && sh->maps != 0 && *v != flushed) {
        rc = PUNCH_WAIT;
    } else if (*v && whole && (IS_SWAP(*v) || sh->maps == 0)) {
        gone = clear_entry(sh, e);
        nodes = nodes_cut(sh, i);
        freed = 1;
    } else if (*v) {
        uint8_t *page = kmap_cpu(UNMARKED(*v), &irq);

        k_memset(page + from, 0, to - from);
        kunmap_cpu(page, irq);
    }
    spin_unlock_irqrestore(&sh->lock, flags);
    nodes_free(nodes);
    if (freed) {
        uncharge(sh, 1);
    }
    if (gone) {
        disk_add(sh, -1);
        free_frame(gone);
    }
    return rc;
}

int shmem_punch(struct shmem *sh, uint64_t off, uint64_t len)
{
    uint64_t end = off + len > (uint64_t)sh->npages << 12 ? (uint64_t)sh->npages << 12 : off + len;
    uint64_t i, next;
    uintptr_t v, flushed = 0;
    int rc;

    for (i = off >> 12; off < end && i << 12 < end;) {
        uint64_t start = i << 12;
        uint32_t from = start < off ? (uint32_t)(off - start) : 0u;
        uint32_t to = end - start < PAGE_SIZE ? (uint32_t)(end - start) : PAGE_SIZE;

        rc = punch_page(sh, (uint32_t)i, from, to, flushed, &v);
        if (rc == PUNCH_SWAP) {
            rc = swap_in(sh, (uint32_t)i, v); /* to zero it in its frame */
            if (rc < 0) {
                return rc;
            }
            continue;
        }
        if (rc == PUNCH_WAIT) {
            flushed = flush_waited(v) ? 0 : v; /* after a wait, look again */
            continue;
        }
        next = rc == PUNCH_LEAF ? shmem_next_leaf(sh, (uint32_t)i) : i + 1u;
        if (next <= i) {
            break; /* the table has no page left and reaches none */
        }
        if (next / SHMEM_WALK != i / SHMEM_WALK) {
            sched_give_way();
        }
        i = next;
    }
    return 0;
}

/** Free what `shmem_free` frees, the pages with or without giving way, as
 * `shmem_truncate` to 0 frees them. A table that is `swap` then leaves the
 * list of those, for which it waits for a swapoff that reads it. */
static void free_all(struct shmem *sh, int give_way)
{
    struct shmem_policy *n;

    shmem_size_set(sh, 0);
    cut_pages(sh, 0, give_way);
    shmem_set_swap(sh, 0);
    while ((n = sh->policies) != NULL) {
        sh->policies = n->next;
        vm_policy_put(n->pol);
        kfree(n);
    }
    vm_commit_add(-(long)sh->commit);
    sh->commit = 0;
    paging_spaces_free(&sh->spaces);
}

void shmem_free(struct shmem *sh)
{
    free_all(sh, 0);
}

void shmem_move(struct shmem *to, struct shmem *from)
{
    uint32_t flags = spin_lock_irqsave(&from->lock);

    to->root = from->root;
    to->levels = from->levels;
    to->npages = from->npages;
    to->held = from->held;
    to->size = from->size;
    from->root = NULL;
    from->levels = 0;
    from->npages = 0;
    from->held = 0;
    spin_unlock_irqrestore(&from->lock, flags);
}

void shmem_free_yielding(struct shmem *sh)
{
    free_all(sh, 1);
}

/** `shmem_reclaim` of the frame `phys`, page `i` of the table of `sh`,
 * whose lock is held. */
static int reclaim_page(struct shmem *sh, uint32_t i, uintptr_t phys)
{
    uintptr_t *e = slot(sh, i);
    swap_slot_t s;
    int rc, batched;

    if (!e || UNMARKED(*e) != phys) {
        return RMAP_KEEP;
    }
    if (sh->locked) {
        return RMAP_LOCKED;
    }
    /* Only the table and the entries may hold it: a device's pin, a
     * driver's mapping, a fault or a copy under way keeps it. */
    if (frame_pinned(phys) || paging_frame_refs(phys) != 1u + rmap_mapcount(phys)) {
        return RMAP_KEEP;
    }
    /* In a batch the writer takes the frame only after the batch's flush,
     * since a store may still reach it until then (`swap_unmap_flushed`). */
    batched = unmap_batch_room();
    rc = swap_cache_add(phys, &s, batched);
    if (rc != 0) {
        return rc;
    }
    /* The table's entry names the slot before the last mapping goes, at
     * which the writer may take the frame. */
    if (swap_slot_use(s, phys) != 0) {
        (void)swap_cache_exclusive(phys);
        if (batched) {
            (void)unmap_batch_swap(phys, 0);
        }
        return RMAP_KEEP;
    }
    rc = rmap_unmap_as(phys, paging_take_shmem, NULL, NULL);
    if (rc != RMAP_UNMAPPED) {
        swap_slot_unuse(s);
        (void)swap_cache_exclusive(phys);
        if (batched) {
            (void)unmap_batch_swap(phys, 0);
        }
        return rc;
    }
    *e = (uintptr_t)swap_pte(s);
    sh->held--;
    sh->swapped++;
    count_add(&_swapped, 1);
    disown(sh, phys);
    if (batched) {
        (void)unmap_batch_swap(phys, 1);
    } else {
        swap_unmapped(phys);
    }
    frame_unref(phys); /* the table's; the cache keeps its own until the write */
    return RMAP_UNMAPPED;
}

int shmem_reclaim(uintptr_t phys, int *freed)
{
    size_t f = phys / PAGE_SIZE;
    struct shmem *sh = NULL;
    uint32_t flags;
    int rc = RMAP_KEEP;

    *freed = 0;
    rcu_read_lock();
    if (rcu_dereference(struct shmem *, _owner) && f < _owner_frames) {
        sh = rcu_dereference(struct shmem, _owner[f]);
    }
    if (!sh) {
        rcu_read_unlock();
        return RMAP_KEEP; /* a driver's page: no table that is `swap` holds it */
    }
    flags = spin_lock_irqsave(&sh->lock);
    rcu_read_unlock(); /* a table that has a frame waits for the lock to free it */
    if (_owner[f] == sh) {
        rc = reclaim_page(sh, _owner_page[f], phys);
    }
    spin_unlock_irqrestore(&sh->lock, flags);
    return rc;
}

/** Record every frame the table of `sh` holds (`own_frame`), a leaf in one
 * hold of its lock. */
static void own_table(struct shmem *sh)
{
    uint32_t at = 0, flags;
    const uintptr_t *e;

    do {
        flags = spin_lock_irqsave(&sh->lock);
        at = leaf_next(sh, at);
        for (e = slot(sh, at); e; e = (++at % SHMEM_LEAF) ? e + 1 : NULL) {
            if (*e && !IS_SWAP(*e)) {
                own_frame(sh, at, UNMARKED(*e));
            }
        }
        spin_unlock_irqrestore(&sh->lock, flags);
    } while (at != 0 && at < sh->npages);
}

/* The arrays are in place before the walk, so a page that joins a table
 * meanwhile is recorded there and the walk passes over it. */
int shmem_swap_setup(size_t frames)
{
    uint32_t owner_pages =
        (uint32_t)((frames * sizeof(struct shmem *) + PAGE_SIZE - 1) / PAGE_SIZE);
    uint32_t page_pages = (uint32_t)((frames * sizeof(uint32_t) + PAGE_SIZE - 1) / PAGE_SIZE);
    struct shmem **owner;
    uint32_t *page, flags;
    struct shmem *sh;
    int mine;

    if (_owner) {
        return 0;
    }
    owner = kalloc_pages(owner_pages, NULL);
    page = kalloc_pages(page_pages, NULL);
    if (owner && page) {
        k_memset(owner, 0, frames * sizeof(*owner));
        k_memset(page, 0, frames * sizeof(*page));
    }
    flags = spin_lock_irqsave(&swappable_lock);
    mine = owner && page && !_owner;
    if (mine) {
        wait_queue_init_named(&_unuse_wq, "shmem_unuse_wq");
        _owner_page = page;
        _owner_frames = frames;
        rcu_assign_pointer(_owner, owner);
    }
    spin_unlock_irqrestore(&swappable_lock, flags);
    if (!mine) {
        if (owner) {
            kfree_pages(owner, owner_pages);
        }
        if (page) {
            kfree_pages(page, page_pages);
        }
        if (_owner) {
            return 0; /* another swapon made them meanwhile */
        }
        klog(KLOG_ERR, "shmem", "swap: off: no room in the heap for %lu frames",
             (unsigned long)frames);
        return -ENOMEM;
    }
    for (sh = swappable_next(NULL, 0); sh; sh = swappable_next(sh, 0)) {
        own_table(sh);
    }
    return 0;
}

/** Count a leaf scanned or a page read back in the `*work` of swapoff's walk
 * of the tables, each as SHMEM_LEAF, and give way once that reaches SHMEM_WALK
 * (`sched_give_way`): after 16 of them, as `cut_pages` does after 16 leaves. */
static void unuse_give_way(uint32_t *work)
{
    *work += SHMEM_LEAF;
    if (*work >= SHMEM_WALK) {
        sched_give_way();
        *work = 0;
    }
}

/** The first entry in the first leaf from page `*i` of `sh` on that names a
 * slot of the area `area`, with `*i` its page; else 0, with `*i` the first page
 * of the next leaf, or 0 past the last. */
static uintptr_t unuse_find(struct shmem *sh, int area, uint32_t *i)
{
    uint32_t flags = spin_lock_irqsave(&sh->lock), at = leaf_next(sh, *i);
    const uintptr_t *e;
    uintptr_t v = 0;

    for (e = slot(sh, at); e && !v; e = (++at % SHMEM_LEAF) ? e + 1 : NULL) {
        if (IS_SWAP(*e) && SWAP_AREA_OF(swap_slot_of((pte_t)*e)) == area) {
            v = *e;
            break;
        }
    }
    if (!v) {
        at = at != 0 ? leaf_next(sh, at) : 0;
        at = at < sh->npages ? at : 0;
    }
    *i = at;
    spin_unlock_irqrestore(&sh->lock, flags);
    return v;
}

/**
 * Read back the pages of `sh` whose slots are on the area `area`; `sh` is
 * held (`unuse`), so it stays on the list. The walk gives way between
 * batches of the work `*work` counts across tables (`unuse_give_way`), as
 * Linux's shmem_unuse reads back a batch of folios at a time and calls
 * cond_resched between inodes: a page the zswap pool holds comes back with
 * no wait for the disk. 0, -EINTR, -ENOMEM or -EIO.
 */
static int unuse_table(struct shmem *sh, int area, uint32_t *work)
{
    uint32_t i = 0;
    uintptr_t v;
    int rc;

    for (;;) {
        v = unuse_find(sh, area, &i);
        if (v) {
            if (signal_pending()) {
                return -EINTR;
            }
            rc = swap_in(sh, i, v);
            if (rc < 0) {
                return rc;
            }
        }
        unuse_give_way(work);
        if ((!v && i == 0) || *(volatile uint32_t *)&sh->swapped == 0) {
            return 0;
        }
    }
}

int shmem_swap_unuse(int area)
{
    struct shmem *sh;
    uint32_t work = 0;
    int rc = 0;

    for (sh = swappable_next(NULL, 1); sh; sh = swappable_next(sh, 1)) {
        rc = unuse_table(sh, area, &work);
        if (rc != 0) {
            swappable_put(sh);
            break;
        }
    }
    return rc;
}

void shmem_counts(struct shmem_counts *c)
{
    c->resident = _resident;
    c->swapped = _swapped;
    c->disk = _disk;
}
