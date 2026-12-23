/*
 * shmem.c: file bytes in memory, as shmem.h describes them.
 */

#include "shmem.h"
#include "commit.h"

#include "filemap.h"
#include "kheap.h"
#include "lru.h"
#include "mm.h"
#include "paging.h"
#include "rmap.h"
#include "swap.h"
#include "usercopy.h"
#include "../arch/arch.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/smp.h"
#include "../proc/wait_queue.h"

/* The most pages a file in memory has, SHMEM_MAX_SIZE of them. */
#define SHMEM_MAX_PAGES ((uint32_t)(SHMEM_MAX_SIZE / PAGE_SIZE))

/* Whether the table's entry `v` names a slot of swap, its swap entry
 * (`swap_pte`), and not a frame, whose low bits are 0. */
#define IS_SWAP(v) (((pte_t)(v) & PTE_SWAPMARK) != 0)

/* The tables that are `swap`, under the big lock. */
static struct shmem *_swappable;

/* The table and the page of each frame such a table holds, by frame number,
 * from the first swapon (`shmem_swap_setup`); NULL before. Under the big
 * lock. */
static struct shmem **_owner;
static uint32_t *_owner_page;
static size_t _owner_frames;

/* Their frames and their entries in swap, /proc/meminfo's Shmem. */
static size_t _resident, _swapped;

/* A free waits here for swapoff's hold (`unuse`). */
static wait_queue_t _unuse_wq;
static uint32_t _unuse_pass;

/** Make the directory reach leaf `n - 1`; 0, or -ENOSPC. The length doubles
 * from 4; the largest file's directory has 4194304 entries, 16 MiB on i686
 * and 32 MiB on x86-64, which a write near its end needs and the heap may
 * not have. */
static int reach(struct shmem *sh, uint32_t n)
{
    uint32_t cap = sh->nleaves ? sh->nleaves : 4u;
    uintptr_t **grown;

    if (n <= sh->nleaves) {
        return 0;
    }
    while (cap < n) {
        cap *= 2;
    }
    grown = kzalloc(sizeof(uintptr_t *) * cap);
    if (!grown) {
        return -ENOSPC;
    }
    if (sh->nleaves) {
        k_memcpy(grown, sh->leaves, sizeof(uintptr_t *) * sh->nleaves);
    }
    kfree(sh->leaves);
    sh->leaves = grown;
    sh->nleaves = cap;
    sh->npages = cap > SHMEM_MAX_PAGES / SHMEM_LEAF ? SHMEM_MAX_PAGES : cap * SHMEM_LEAF;
    return 0;
}

/** The table's entry for page `i`, or NULL when its leaf is missing; with
 * `make`, the leaf is made, and NULL means no memory or `i` past the pages
 * a file in memory may have. */
static uintptr_t *slot(struct shmem *sh, uint32_t i, int make)
{
    uint32_t leaf = i / SHMEM_LEAF;

    if (i >= SHMEM_MAX_PAGES) {
        return NULL;
    }
    if (leaf >= sh->nleaves || !sh->leaves[leaf]) {
        if (!make || reach(sh, leaf + 1u) != 0) {
            return NULL;
        }
        sh->leaves[leaf] = kzalloc(sizeof(uintptr_t) * SHMEM_LEAF);
        if (!sh->leaves[leaf]) {
            return NULL;
        }
    }
    return &sh->leaves[leaf][i % SHMEM_LEAF];
}

void shmem_set_swap(struct shmem *sh, int on)
{
    if (!on == !sh->swap) {
        return;
    }
    if (on) {
        sh->swap_prev = NULL;
        sh->swap_next = _swappable;
        if (_swappable) {
            _swappable->swap_prev = sh;
        }
        _swappable = sh;
        sh->swap = 1;
        return;
    }
    if (sh->swap_prev) {
        sh->swap_prev->swap_next = sh->swap_next;
    } else {
        _swappable = sh->swap_next;
    }
    if (sh->swap_next) {
        sh->swap_next->swap_prev = sh->swap_prev;
    }
    sh->swap_prev = sh->swap_next = NULL;
    sh->swap = 0;
}

/** Count the frame `phys`, which the table of `sh` has just taken as page
 * `i`, and, once swap is set up, record its owner and keep it on the page
 * lists while nothing maps it. */
static void own(struct shmem *sh, uint32_t i, uintptr_t phys)
{
    size_t f = phys / PAGE_SIZE;

    if (!sh->swap) {
        return;
    }
    _resident++;
    if (_owner && f < _owner_frames) {
        _owner[f] = sh;
        _owner_page[f] = i;
        lru_hold(phys);
    }
}

/** Undo `own` for the frame `phys`, which the table of `sh` lets go. */
static void disown(struct shmem *sh, uintptr_t phys)
{
    size_t f = phys / PAGE_SIZE;

    if (!sh->swap) {
        return;
    }
    _resident--;
    if (_owner && f < _owner_frames && _owner[f] == sh) {
        _owner[f] = NULL;
        lru_unhold(phys);
    }
}

void shmem_size_set(struct shmem *sh, uint64_t size)
{
    volatile uint32_t *moves = &sh->size_moves;

    (*moves)++;
    k_barrier();
    sh->size = size;
    k_barrier();
    (*moves)++;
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

int shmem_quota_full(const struct shmem *sh)
{
    const struct shmem_quota *q = sh->quota;

    if (!q) {
        return 0;
    }
    if (q->cap) {
        return q->used >= q->cap();
    }
    return q->limit && q->used >= q->limit;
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

/** Count a frame the table takes: 1, or 0 when the quota has no room for
 * it or the overcommit policy refuses its charge (`commit_each`). */
static int take_page(struct shmem *sh)
{
    if (sh->quota && shmem_quota_full(sh)) {
        return 0;
    }
    if (sh->commit_each) {
        if (commit_take(caller_space(), 1) != 0) {
            return 0;
        }
        sh->commit++;
    }
    if (sh->quota) {
        sh->quota->used++;
    }
    sh->held++;
    return 1;
}

/** Count a page the table gives back: a frame, or with `swapped` an entry
 * that named a slot of swap. */
static void give_entry(struct shmem *sh, int swapped)
{
    if (sh->quota) {
        sh->quota->used--;
    }
    if (sh->commit_each) {
        sh->commit--;
        vm_commit_add(-1);
    }
    if (swapped) {
        sh->swapped--;
        _swapped--;
    } else {
        sh->held--;
    }
}

/** Count a frame the table gives back. */
static void give_page(struct shmem *sh)
{
    give_entry(sh, 0);
}

/** Give back the slot of swap the entry `*e` of `sh` names, which goes. */
static void drop_swap(struct shmem *sh, uintptr_t *e)
{
    swap_entry_free((pte_t)*e);
    *e = 0;
    give_entry(sh, 1);
}

/**
 * Bring page `i` of `sh` back from swap when its entry names a slot: from
 * the swap cache, or read from the slot into a new frame, which sleeps and
 * lets the big lock go, after which the entry is looked up again. 1 when
 * this call read the page from its slot, 0 when the entry names no slot
 * now, whoever brought the page back or freed it; -ENOMEM when no frame
 * could be had, -EIO when the slot could not be read. The caller holds the
 * big lock and looks the entry up again after.
 */
static int swap_in(struct shmem *sh, uint32_t i)
{
    uintptr_t *e = slot(sh, i, 0);
    uintptr_t v, phys = 0;
    swap_slot_t s;
    int rc, major = 0;

    if (!e || !IS_SWAP(*e)) {
        return 0;
    }
    v = *e;
    s = swap_slot_of((pte_t)v);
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
        phys = alloc_user_frame();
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
    e = slot(sh, i, 0);
    if (!e || *e != v) {
        swap_unmapped(phys); /* the cache's frame, while still held */
        frame_unref(phys);
        return 0;
    }
    *e = phys; /* the table takes the caller's reference */
    sh->swapped--;
    _swapped--;
    sh->held++;
    own(sh, i, phys);
    (void)swap_take(s, phys);
    return major;
}

/** The frame of page `i`, made and zeroed when there is none and read back
 * when it is in swap (`swap_in`), with `*major` set when it was read from
 * its slot; 0 with `*err` -ENOSPC when the quota or the table has no room
 * or `i` is past the pages a file in memory may have, since a mapping asks
 * for its page by an offset the caller chose, -ENOMEM when no frame can be
 * had, or -EIO. An allocation may sleep, so the entry is looked up again
 * after one. */
static uintptr_t page_at(struct shmem *sh, uint32_t i, int *err, int *major)
{
    uintptr_t *e;
    uintptr_t phys;
    int rc;

    for (;;) {
        e = slot(sh, i, 1);
        if (!e) {
            *err = -ENOSPC;
            return 0;
        }
        if (IS_SWAP(*e)) {
            rc = swap_in(sh, i);
            if (rc < 0) {
                *err = rc;
                return 0;
            }
            *major |= rc;
            continue;
        }
        if (*e != 0) {
            return *e;
        }
        if (!take_page(sh)) {
            *err = -ENOSPC;
            return 0;
        }
        phys = alloc_user_frame();
        if (phys != 0 && paging_zero_frame(phys) != 0) {
            free_frame(phys);
            phys = 0;
        }
        if (phys == 0) {
            give_page(sh);
            *err = -ENOMEM;
            return 0;
        }
        e = slot(sh, i, 1);
        if (!e || *e != 0) {
            free_frame(phys); /* another took the page, or the table, meanwhile */
            give_page(sh);
            continue;
        }
        *e = phys;
        own(sh, i, phys);
        return phys;
    }
}

int32_t shmem_read(struct shmem *sh, void *buf, uint32_t count, uint64_t off)
{
    uint8_t *out = (uint8_t *)buf;
    uint32_t done = 0;

    if (off >= sh->size) {
        return 0;
    }
    if (count > sh->size - off) {
        count = (uint32_t)(sh->size - off);
    }
    while (done < count) {
        uint32_t i = (uint32_t)((off + done) / PAGE_SIZE);
        uint32_t in = (uint32_t)((off + done) % PAGE_SIZE);
        uint32_t take = PAGE_SIZE - in, left;
        uintptr_t *e = slot(sh, i, 0);
        uintptr_t phys;

        if (take > count - done) {
            take = count - done;
        }
        if (e && IS_SWAP(*e)) {
            int rc = swap_in(sh, i);

            if (rc < 0) {
                return done ? (int32_t)done : rc;
            }
            if (off + done >= sh->size) {
                break; /* cut while the page was read */
            }
            if (count - done > sh->size - off - done) {
                count = (uint32_t)(sh->size - off);
            }
            continue;
        }
        phys = e ? *e : 0;
        if (phys) {
            uint8_t *page;

            frame_ref(phys); /* kept from reclaim across a fault on `buf` */
            page = kmap_temp(phys);
            if (!page) {
                frame_unref(phys);
                return done ? (int32_t)done : -EIO;
            }
            left = (uint32_t)copy_to_buffer(out + done, page + in, take, BUFFER_FAULT);
            kunmap_temp(page);
            if (sh->swap) {
                lru_mark_accessed(phys);
            }
            frame_unref(phys);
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
        uintptr_t phys = page_at(sh, i, &err, &major);
        uint8_t *page;

        if (take > count - done) {
            take = count - done;
        }
        if (!phys) {
            break;
        }
        frame_ref(phys); /* kept from reclaim across a fault on `buf` */
        page = kmap_temp(phys);
        if (!page) {
            frame_unref(phys);
            err = -ENOSPC;
            break;
        }
        left = (uint32_t)copy_from_buffer(page + at, in + done, take, BUFFER_FAULT);
        kunmap_temp(page);
        if (sh->swap) {
            lru_mark_accessed(phys);
        }
        frame_unref(phys);
        done += take - left;
        if (take != left && off + done > sh->size) {
            shmem_size_set(sh, off + done);
        }
        if (left != 0) {
            err = -EFAULT;
            break;
        }
    }
    if (done || count == 0) {
        return (int32_t)done;
    }
    return err == -EIO || err == -EFAULT ? err : -ENOSPC;
}

/**
 * Free the pages of `sh` from page `keep` on, and the leaves that hold none
 * below `keep`. With `give_way` set, the walk gives way after each leaf, or
 * each SHMEM_LEAF slots of the table with no leaf (`sched_give_way`), as
 * Linux's shmem_undo_range calls cond_resched after each batch of folios
 * (mm/shmem.c:1060 and 1101); each leaf is whole then, its freed entries
 * cleared and a freed leaf off the table.
 */
static void cut_pages(struct shmem *sh, uint32_t keep, int give_way)
{
    uint32_t i, leaf, work = 0;

    for (leaf = keep / SHMEM_LEAF; leaf < sh->nleaves; leaf++) {
        uintptr_t *frames;

        if (give_way && work >= SHMEM_LEAF) {
            sched_give_way();
            work = 0;
        }
        frames = sh->leaves[leaf];
        if (!frames) {
            work++;
            continue;
        }
        work += SHMEM_LEAF;
        for (i = leaf == keep / SHMEM_LEAF ? keep % SHMEM_LEAF : 0; i < SHMEM_LEAF; i++) {
            if (frames[i] && IS_SWAP(frames[i])) {
                drop_swap(sh, &frames[i]);
            } else if (frames[i]) {
                disown(sh, frames[i]);
                free_frame(frames[i]);
                frames[i] = 0;
                give_page(sh);
            }
        }
        if (leaf * SHMEM_LEAF >= keep) {
            kfree(frames);
            sh->leaves[leaf] = NULL;
        }
    }
}

/** Whether the table holds a frame from page `first` on. A shared mapping
 * maps only the table's frames, never a page in swap, so a truncation that
 * frees none, as a growth of the file does unless a read-around from the
 * disk put a page past its end, need not walk every process's regions
 * (`filemap_shmem_cut`). */
static int holds_from(const struct shmem *sh, uint32_t first)
{
    uint32_t i, leaf;

    for (leaf = first / SHMEM_LEAF; leaf < sh->nleaves; leaf++) {
        const uintptr_t *frames = sh->leaves[leaf];

        if (!frames) {
            continue;
        }
        for (i = leaf == first / SHMEM_LEAF ? first % SHMEM_LEAF : 0; i < SHMEM_LEAF; i++) {
            if (frames[i] && !IS_SWAP(frames[i])) {
                return 1;
            }
        }
    }
    return 0;
}

int shmem_truncate(struct shmem *sh, uint64_t size)
{
    uint32_t keep, tail = (uint32_t)(size % PAGE_SIZE);
    uintptr_t *e, last;
    int rc;

    if (size > SHMEM_MAX_SIZE) {
        return -EFBIG;
    }
    keep = (uint32_t)((size + PAGE_SIZE - 1) / PAGE_SIZE);
    /* The tail first, so that a page that cannot be read changes nothing. */
    while (tail && size < sh->size && (e = slot(sh, keep - 1u, 0)) != NULL && IS_SWAP(*e)) {
        rc = swap_in(sh, keep - 1u);
        if (rc < 0) {
            return rc;
        }
    }
    last = tail ? shmem_resident(sh, keep - 1u) : 0;
    if (last) {
        uint32_t flags;
        uint8_t *page = kmap_cpu(last, &flags);

        k_memset(page + tail, 0, PAGE_SIZE - tail);
        kunmap_cpu(page, flags);
    }
    if (sh->maps && (size < sh->size || holds_from(sh, keep))) {
        filemap_shmem_cut(sh, keep);
    }
    cut_pages(sh, keep, 0);
    shmem_size_set(sh, size);
    return 0;
}

int shmem_get_page(struct shmem *sh, uint32_t pgoff, uintptr_t *phys)
{
    int err = -ENOSPC, major = 0;

    *phys = page_at(sh, pgoff, &err, &major);
    if (!*phys) {
        return err;
    }
    frame_ref(*phys);
    return major;
}

uintptr_t shmem_map_page(struct shmem *sh, uint32_t pgoff)
{
    uintptr_t phys;

    return shmem_get_page(sh, pgoff, &phys) >= 0 ? phys : 0;
}

uintptr_t shmem_resident(const struct shmem *sh, uint32_t pgoff)
{
    uint32_t leaf = pgoff / SHMEM_LEAF;
    uintptr_t v;

    if (leaf >= sh->nleaves || !sh->leaves[leaf]) {
        return 0;
    }
    v = sh->leaves[leaf][pgoff % SHMEM_LEAF];
    return IS_SWAP(v) ? 0 : v;
}

uint32_t shmem_resident_run(const struct shmem *sh, uint32_t first, uint32_t count, uintptr_t *phys)
{
    const uintptr_t *frames = NULL;
    uint32_t i, at, leaf, have = 0;

    for (i = 0; i < count; i++) {
        at = (first + i) % SHMEM_LEAF;
        leaf = (first + i) / SHMEM_LEAF;
        if (i == 0 || at == 0) {
            frames = leaf < sh->nleaves ? sh->leaves[leaf] : NULL;
        }
        phys[i] = frames && !IS_SWAP(frames[at]) ? frames[at] : 0;
        have |= (uint32_t)(phys[i] != 0) << i;
    }
    return have;
}

int shmem_has_leaf(const struct shmem *sh, uint32_t pgoff)
{
    uint32_t leaf = pgoff / SHMEM_LEAF;

    return pgoff < SHMEM_MAX_PAGES && leaf < sh->nleaves && sh->leaves[leaf] != NULL;
}

/** Count the entries of [first, last] that hold a frame, or with `swapped`
 * those that name a slot of swap, as `shmem_count` says. */
static uint64_t count_range(const struct shmem *sh, uint32_t first, uint32_t last, int swapped)
{
    uint32_t leaf = first / SHMEM_LEAF;
    uint32_t end = last / SHMEM_LEAF;
    uint64_t count = 0;
    uint32_t work = 0;

    for (; leaf <= end && leaf < sh->nleaves; leaf++) {
        const uintptr_t *frames = sh->leaves[leaf];
        uint32_t from = leaf == first / SHMEM_LEAF ? first % SHMEM_LEAF : 0;
        uint32_t to = leaf == end ? last % SHMEM_LEAF : SHMEM_LEAF - 1;
        uint32_t i;

        if (frames) {
            for (i = from; i <= to; i++) {
                count += frames[i] != 0 && !IS_SWAP(frames[i]) == !swapped;
            }
            work += SHMEM_LEAF;
        } else {
            work++;
        }
        if (work >= SHMEM_LEAF) {
            sched_service_point();
            work = 0;
        }
    }
    return count;
}

uint64_t shmem_count(const struct shmem *sh, uint32_t first, uint32_t last)
{
    return count_range(sh, first, last, 0);
}

uint64_t shmem_swapped_in(const struct shmem *sh, uint32_t first, uint32_t last)
{
    return sh->swapped ? count_range(sh, first, last, 1) : 0;
}

/** `shmem_adopt` of the frame `phys`, which has the mapping's reference
 * beside the caller's, both given back with the frame, at the page's entry
 * `e`, NULL when the table cannot reach it. */
static uintptr_t adopt_held(struct shmem *sh, uintptr_t *e, uint32_t pgoff, uintptr_t phys)
{
    if (!e) {
        free_frame(phys);
        free_frame(phys);
        return 0;
    }
    if (*e && IS_SWAP(*e)) {
        drop_swap(sh, e); /* the caller's frame is the page now */
    }
    if (*e) {
        free_frame(phys);
        free_frame(phys);
        frame_ref(*e);
    } else {
        sh->held++;
        if (sh->quota) {
            sh->quota->used++;
        }
        if (sh->commit_each) {
            sh->commit++;
            vm_commit_add(1);
        }
        *e = phys;
        own(sh, pgoff, phys);
    }
    return *e;
}

uintptr_t shmem_adopt(struct shmem *sh, uint32_t pgoff, uintptr_t phys)
{
    frame_ref(phys);
    return adopt_held(sh, slot(sh, pgoff, 1), pgoff, phys);
}

uint32_t shmem_adopt_run(struct shmem *sh, uint32_t first, uint32_t which, uintptr_t *phys)
{
    uintptr_t *e = NULL;
    uint32_t i, at, last = 0, got = 0;

    for (i = 0; i < 32u && which >> i != 0; i++) {
        if (which & (1u << i)) {
            at = first + i;
            e = e && at / SHMEM_LEAF == last / SHMEM_LEAF ? e + (at - last) : slot(sh, at, 1);
            last = at;
            phys[i] = adopt_held(sh, e, at, phys[i]);
            got |= (uint32_t)(phys[i] != 0) << i;
        }
    }
    return got;
}

int shmem_take(struct shmem *sh, uint32_t pgoff, uintptr_t phys)
{
    uintptr_t *e = slot(sh, pgoff, 0);

    if (!e || *e != phys || !phys) {
        return 0;
    }
    *e = 0;
    disown(sh, phys);
    give_page(sh);
    return 1;
}

int shmem_allocate(struct shmem *sh, uint64_t off, uint64_t len)
{
    uint32_t i, last;

    if (off >= SHMEM_MAX_SIZE || len > SHMEM_MAX_SIZE - off) {
        return -EFBIG;
    }
    last = (uint32_t)((off + len - 1u) >> 12);
    for (i = (uint32_t)(off >> 12); i <= last; i++) {
        int err = -ENOSPC, major = 0;

        if (page_at(sh, i, &err, &major) == 0) {
            return err == -EIO ? -EIO : -ENOSPC;
        }
    }
    return 0;
}

/** Wait for the flush of the translations that the swap entry `v` of a
 * table took the place of, when reclaim's batch still has it to make
 * (`struct unmap_batch`): until then a store through one would go to a frame
 * whose page a punch drops. 1 after a wait, which may have slept, and 0 when
 * none was due. */
static int flush_waited(uintptr_t v)
{
    swap_slot_t s = swap_slot_of((pte_t)v);
    uintptr_t phys;
    int rc = s ? swap_cache_get(s, &phys) : 0;

    if (rc > 0) {
        frame_unref(phys);
    } else if (rc < 0) {
        swap_wait_read(s);
    }
    return rc < 0;
}

int shmem_punch(struct shmem *sh, uint64_t off, uint64_t len)
{
    uint64_t end = off + len > (uint64_t)sh->npages << 12 ? (uint64_t)sh->npages << 12 : off + len;
    uint64_t i;
    int rc;

    for (i = off >> 12; off < end && i << 12 < end; i++) {
        uint64_t start = i << 12;
        uint32_t from = start < off ? (uint32_t)(off - start) : 0u;
        uint32_t to = end - start < PAGE_SIZE ? (uint32_t)(end - start) : PAGE_SIZE;
        uintptr_t *e = slot(sh, (uint32_t)i, 0);
        uint32_t flags;
        uint8_t *page;

        if (!e) {
            i |= SHMEM_LEAF - 1u;
            continue;
        }
        if (!*e) {
            continue;
        }
        if (IS_SWAP(*e) && from == 0 && to == PAGE_SIZE) {
            if (sh->maps != 0 && flush_waited(*e)) {
                i--; /* it may have slept: look the entry up again */
                continue;
            }
            drop_swap(sh, e); /* no entry maps a page in swap */
            continue;
        }
        if (IS_SWAP(*e)) {
            rc = swap_in(sh, (uint32_t)i);
            if (rc < 0) {
                return rc;
            }
            i--; /* zero it in its frame; the table may have moved */
            continue;
        }
        if (from == 0 && to == PAGE_SIZE && sh->maps == 0) {
            disown(sh, *e);
            free_frame(*e);
            *e = 0;
            give_page(sh);
            continue;
        }
        page = kmap_cpu(*e, &flags);
        k_memset(page + from, 0, to - from);
        kunmap_cpu(page, flags);
    }
    return 0;
}

/** The condition of the wait of `free_all`: no swapoff reads `arg`. */
static int unuse_done(void *arg)
{
    return ((const struct shmem *)arg)->unuse == 0;
}

/** Free what `shmem_free` frees, the pages with or without giving way, as
 * `shmem_truncate` to 0 frees them; a free that gives way first waits for
 * a swapoff that reads the table, which holds it meanwhile, and the table
 * leaves the list of those that are `swap`. */
static void free_all(struct shmem *sh, int give_way)
{
    struct shmem_policy *n;

    if (sh->maps && sh->size > 0) {
        filemap_shmem_cut(sh, 0);
    }
    cut_pages(sh, 0, give_way);
    if (sh->unuse && give_way) {
        (void)wq_wait_event_nointr(&_unuse_wq, unuse_done, sh);
    }
    shmem_set_swap(sh, 0);
    shmem_size_set(sh, 0);
    kfree(sh->leaves);
    sh->leaves = NULL;
    sh->nleaves = 0;
    sh->npages = 0;
    while ((n = sh->policies) != NULL) {
        sh->policies = n->next;
        kfree(n);
    }
    vm_commit_add(-(long)sh->commit);
    sh->commit = 0;
}

void shmem_free(struct shmem *sh)
{
    free_all(sh, 0);
}

void shmem_free_yielding(struct shmem *sh)
{
    free_all(sh, 1);
}

int shmem_reclaim(uintptr_t phys, int *freed)
{
    size_t f = phys / PAGE_SIZE;
    struct shmem *sh;
    uintptr_t *e;
    swap_slot_t s;
    uint32_t i;
    int rc, batched;

    *freed = 0;
    if (!_owner || f >= _owner_frames || (sh = _owner[f]) == NULL) {
        return RMAP_KEEP; /* a driver's page: no table that is `swap` holds it */
    }
    i = _owner_page[f];
    e = slot(sh, i, 0);
    if (!e || *e != phys) {
        return RMAP_KEEP;
    }
    if (sh->locked) {
        return RMAP_LOCKED;
    }
    /* Only the table and the entries may hold it: a device's pin, a
     * driver's mapping or a copy under way keeps it. */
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
    _swapped++;
    disown(sh, phys);
    if (batched) {
        (void)unmap_batch_swap(phys, 1);
    } else {
        swap_unmapped(phys);
    }
    frame_unref(phys); /* the table's; the cache keeps its own until the write */
    return RMAP_UNMAPPED;
}

int shmem_swap_setup(size_t frames)
{
    uint32_t owner_pages =
        (uint32_t)((frames * sizeof(struct shmem *) + PAGE_SIZE - 1) / PAGE_SIZE);
    uint32_t page_pages = (uint32_t)((frames * sizeof(uint32_t) + PAGE_SIZE - 1) / PAGE_SIZE);
    struct shmem **owner;
    uint32_t *page;
    struct shmem *sh;
    uint32_t leaf, i;
    int big;

    if (_owner) {
        return 0;
    }
    owner = kalloc_pages(owner_pages, NULL);
    page = kalloc_pages(page_pages, NULL);
    big = !bkl_held();
    if (big) {
        bkl_enter();
    }
    if (!owner || !page || _owner) {
        if (owner) {
            kfree_pages(owner, owner_pages);
        }
        if (page) {
            kfree_pages(page, page_pages);
        }
        if (big) {
            bkl_exit();
        }
        if (_owner) {
            return 0; /* another swapon made them meanwhile */
        }
        klog(KLOG_ERR, "shmem", "swap: off: no room in the heap for %lu frames",
             (unsigned long)frames);
        return -ENOMEM;
    }
    k_memset(owner, 0, frames * sizeof(*owner));
    k_memset(page, 0, frames * sizeof(*page));
    wait_queue_init_named(&_unuse_wq, "shmem_unuse_wq");
    _owner_page = page;
    _owner_frames = frames;
    _owner = owner;
    for (sh = _swappable; sh; sh = sh->swap_next) {
        for (leaf = 0; leaf < sh->nleaves; leaf++) {
            const uintptr_t *frames_of = sh->leaves[leaf];

            for (i = 0; frames_of && i < SHMEM_LEAF; i++) {
                uintptr_t v = frames_of[i];

                if (v && !IS_SWAP(v) && v / PAGE_SIZE < frames) {
                    owner[v / PAGE_SIZE] = sh;
                    page[v / PAGE_SIZE] = leaf * SHMEM_LEAF + i;
                    lru_hold(v);
                }
            }
        }
    }
    if (big) {
        bkl_exit();
    }
    return 0;
}

/* The work of swapoff's walk of the tables between two breaks of the big
 * lock is SHMEM_LEAF: a leaf scanned counts SHMEM_LEAF, a missing leaf 1,
 * and a page read back UNUSE_PAGE, so that the lock goes after each leaf,
 * as `cut_pages` gives way, or after each 16 pages read back. */
#define UNUSE_PAGE (SHMEM_LEAF / 16u)

/** Add `cost` to the walk's `*work`, and let the big lock go for a moment
 * once it reaches SHMEM_LEAF (`bkl_mem_break`). */
static void unuse_give_way(uint32_t *work, uint32_t cost)
{
    *work += cost;
    if (*work >= SHMEM_LEAF) {
        bkl_mem_break();
        *work = 0;
    }
}

/**
 * Read back the pages of `sh` whose slots are on the area `area`; `sh` is
 * held (`unuse`), so it stays on the list and keeps its count of leaves.
 * The big lock goes between batches of the work `*work` counts across
 * tables (`unuse_give_way`), as Linux's shmem_unuse reads back a batch of
 * folios at a time and calls cond_resched between inodes: a page the zswap
 * pool holds comes back with no wait for the disk, and the lock would
 * otherwise stay held from one such page to the next. The leaf and the
 * entry are looked up again after. 0, -EINTR, -ENOMEM or -EIO.
 */
static int unuse_table(struct shmem *sh, int area, uint32_t *work)
{
    uint32_t leaf, i;
    int rc;

    for (leaf = 0; leaf < sh->nleaves && sh->swapped; leaf++) {
        for (i = 0; sh->leaves[leaf] && i < SHMEM_LEAF; i++) {
            uintptr_t v = sh->leaves[leaf][i];

            if (!v || !IS_SWAP(v) || SWAP_AREA_OF(swap_slot_of((pte_t)v)) != area) {
                continue;
            }
            if (signal_pending()) {
                return -EINTR;
            }
            rc = swap_in(sh, leaf * SHMEM_LEAF + i);
            if (rc < 0) {
                return rc;
            }
            unuse_give_way(work, UNUSE_PAGE);
            /* It slept or gave way: the directory may have moved and the
             * leaf gone. */
            if (leaf >= sh->nleaves) {
                return 0;
            }
            i--;
        }
        unuse_give_way(work, sh->leaves[leaf] ? SHMEM_LEAF : 1u);
    }
    return 0;
}

int shmem_swap_unuse(int area)
{
    struct shmem *sh;
    uint32_t work = 0;
    int rc = 0;

    bkl_enter();
    _unuse_pass = _unuse_pass == 0xFFFFFFFFu ? 1u : _unuse_pass + 1u;
    for (sh = _swappable; sh && rc == 0;) {
        struct shmem *next;

        if (sh->swapped == 0 || sh->unuse_mark == _unuse_pass) {
            sh = sh->swap_next;
            continue;
        }
        sh->unuse_mark = _unuse_pass;
        sh->unuse++;
        rc = unuse_table(sh, area, &work);
        /* Held, it stayed on the list, whose next is current. */
        next = sh->swap_next;
        if (--sh->unuse == 0) {
            wq_wake_all(&_unuse_wq);
        }
        sh = next;
    }
    bkl_exit();
    return rc;
}

void shmem_counts(struct shmem_counts *c)
{
    c->resident = _resident;
    c->swapped = _swapped;
}
