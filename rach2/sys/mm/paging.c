/*
 * paging.c: the frame allocator, the shared code of the page tables and the
 * page fault handler of paging.h.
 */

#include "../arch/arch.h"
#include "../../kernel.h"
#include "../cmdline.h"
#include "../fpu.h"
#include "../klog.h"
#include "paging.h"
#include "kheap.h"
#include "pagecache.h"
#include "frame.h"
#include "usercopy.h"
#include "../serial.h"
#include "../lib/ksignal.h"
#include "../lib/kerrno.h"
#include "../lib/kirq.h"
#include "../lib/refcount.h"
#include "../proc/process.h"
#include "../proc/ptrace.h"
#include "../proc/refusal.h"
#include "../proc/sched.h"
#include "../proc/smp.h"
#include "../proc/tgroup.h"
#include "../lib/spinlock.h"
#include "../timer.h"
#include "commit.h"
#include "mm.h"
#include "filemap.h"
#include "notify.h"
#include "pin.h"
#include "pressure.h"
#include "lru.h"
#include "rmap.h"
#include "swap.h"
#include "thp.h"

/* SIGBUS's code for an address with no object behind it (Linux's). */
#define BUS_ADRERR 2

page_dir_t *_kernel_dir;

uint32_t *_frames;
size_t _frames_number;
/* One bit per frame: a private anonymous page, kept across fork and COW.
 * Reserved beside the reference table and changed by an atomic step, since
 * the frames of one word are different processors' (`anon_mark`). */
static uint32_t *_frame_anon;
/* The id of the memory cgroup each user frame is charged to, 0 for none
 * (mm/pressure.h, `mem_charge_ops`); NULL until a controller registers.
 * Written before the frame is published and once its last reference is gone. */
static uint16_t *_frame_charge;
/* The frames of the window, below HARD_MEMORY_LIMIT, which
 * `alloc_kernel_frame` gives out: frames whose physical address a device can
 * be given. */
static size_t _window_frames;
/* The frames the allocator manages, counted at boot (`frame_total_count`). */
static size_t _managed_frames;
/* Those of them in the window (`frame_window_total_count`). */
static size_t _managed_window_frames;
/* The frames of the pool: words of the table that are 0, kept by every writer.
 * Those on the processors' lists are counted there (`struct frame_list`). */
static size_t _free_frames;

static void frame_take(uintptr_t frame);
static void frame_make_anon(uintptr_t phys);
static int frame_is_anon(uintptr_t phys);
static int rss_kind(const vma_t *r, uintptr_t phys);
static int rss_file_kind(const vma_t *r);
static void rss_count(const page_dir_t *dir, int kind, long pages);
static void rmap_entry(page_dir_t *dir, uintptr_t va, pte_t old, pte_t now, int list);
static uintptr_t rmap_frame(pte_t e);
static uintptr_t user_frame(int anon, int group);
static int rmap_list(const vma_t *r, uintptr_t phys);
static int rmap_kind_list(const vma_t *r, int kind);
static int spaces_join(struct mm *mm, const struct vm_file *f, const struct mm *parent);

/* Where the next scan of the window for a free frame starts: no frame of
 * the window from `_user_frames_start` up to it is free. A scan from the
 * bottom of a million-frame table for every page would cost the table's
 * length squared over a large mapping. */
static uintptr_t _next_free_frame;
/* The hint for the frames above the window, which are taken first: the
 * window's frames are the only ones a device can be given the address of,
 * so the last WINDOW_KEEP of them are left to `alloc_kernel_frame`, which
 * takes from the window's top for the block requests and the page cache. */
static uintptr_t _next_free_upper;
static size_t _free_window_frames; /* free frames of the window */
/* The fewest free frames the window has had since the boot counted them
 * (`frame_window_free_min`). */
static size_t _free_window_min;
#define WINDOW_KEEP 64u
/* rach2.framehigh, a test switch: the scan for a frame starts at 4 GiB, so
 * the heap's pages and the buffers a device is given of them lie above it
 * on a machine that has memory there, and the frames between the window and
 * 4 GiB are taken once those above are gone. Set while they are left. */
static int _framehigh_low;
#define FRAME_HIGH_FIRST (0x100000000ULL / PAGE_SIZE)
/* The index of the free frames, as Linux's free lists: `_frame_group_free[g]`
 * counts the free frames of group g, the FRAME_GROUP frames from
 * g * FRAME_GROUP, and bit g of `_frame_group_bits` is set while that count
 * is not 0, so that a search passes 32 groups with no free frame in one word
 * and never reads the used frames one at a time. Reserved beside the
 * reference table and kept under frame_lock by `frame_take` and
 * `frame_freed` once `_frame_index_ready`; the boot's searches before then
 * read the table itself. */
#define FRAME_GROUP      64u
static uint32_t *_frame_group_bits;
static uint8_t *_frame_group_free;
static int _frame_index_ready;
/* rach2.framefail: the allocation that fails on purpose, counted down. */
static volatile uint32_t _framefail_left;
static int _framefail_on = -1; /* -1 until the boot line is read */

/** Whether this allocation is the one armed to fail: one made in a system
 * call, a fault its copies take among them, that brings the armed count to
 * 0. A fault from user mode (`in_fault`) marks itself as in a call too, so
 * that it may sleep (`fault_resolve`), and is not counted: a count a fork
 * did not spend would otherwise end the parent or the child at its first
 * write. Allocations on two processors each take one of the count. */
static int framefail_now(void)
{
    uint32_t left;

    if (_framefail_left == 0 || !current_proc || !current_proc->in_syscall ||
        current_proc->in_fault) {
        return 0;
    }
    do {
        left = _framefail_left;
        if (left == 0) {
            return 0;
        }
    } while (arch_atomic_cmpxchg(&_framefail_left, left, left - 1u) != left);
    if (left != 1u) {
        return 0;
    }
    klog(KLOG_WARN, "vm", "frame allocation failed on purpose (rach2.framefail)");
    return 1;
}

int paging_framefail_arm(uint32_t count)
{
    if (_framefail_on < 0) {
        _framefail_on = kcmdline_has("rach2.framefail");
    }
    if (!_framefail_on) {
        return -1;
    }
    _framefail_left = count;
    return 0;
}

#ifndef ARCH_DIRECT_MAP_ALL
/* The slots of the region `kmap_temp` gives out, those before the slot of
 * each processor's own that `kmap_cpu` maps. */
#define TEMP_POOL_SLOTS (KVA_TEMP_SLOTS - NR_CPUS)
/* Policy: the slots of each word of the maps that `kmap_hold` gives out, three
 * of four. The others are left to the callers of `kmap_temp`, which hold one
 * for no longer than a copy, so that there are more than the processors hold
 * at once whatever the threads that sleep have. */
#define TEMP_HOLD_SLOTS 0x77777777u
#define TEMP_ANY_SLOTS  0xFFFFFFFFu
/* The temporary mappings: one bit per slot of the pools set while a caller
 * holds it, and one per slot given back but still mapped, which no caller is
 * given until the next sweep of its pool unmaps it. A pool's lock covers its
 * bits. */
static uint32_t _temp_slots[TEMP_POOL_SLOTS / 32];
static uint32_t _temp_stale[TEMP_POOL_SLOTS / 32];
/* The most pools: each has whole words of the two maps, so that no two
 * pools' locks cover one word. */
#define TEMP_POOLS_MAX (TEMP_POOL_SLOTS / 32u)
/*
 * The slots split into a pool for each processor, as Linux gives each its
 * own slots of the kmap_local fixmap (`kmap_local_calc_idx`,
 * mm/highmem.c:476-480), so that processors mapping at once take their own
 * locks and two never take one slot. A processor borrows from another's pool
 * only when its own has nothing free even after a sweep.
 */
struct temp_pool {
    struct spinlock lock; /* over `next` and the pool's bits of the maps */
    uint32_t first, end;  /* the slots [first, end), multiples of 32 */
    uint32_t next;        /* the slot the next search starts at */
};
static struct temp_pool _temp_pools[TEMP_POOLS_MAX] = {
    {SPINLOCK_INIT_NAMED("kva_temp_pool"), 0, TEMP_POOL_SLOTS, 0}};
/* The pools in use and the slots of each but the last, which also has the
 * rest; one pool of every slot until `paging_temp_split`, which sets them
 * once, before a second processor runs. */
static uint32_t _temp_pool_count = 1;
static uint32_t _temp_pool_size = TEMP_POOL_SLOTS;
#endif
/* The pages of the MMIO region, a bit each, set while a window or a
 * mapping of `map_mmio` has the page. `mmio_lock` covers them, the large
 * spans' records and the region's entries. */
#define MMIO_PAGES (KVA_MMIO_SIZE / PAGE_SIZE)
static uint32_t _mmio_used[MMIO_PAGES / 32u];
static struct spinlock mmio_lock = SPINLOCK_INIT_NAMED("mmio_lock");
/* The first physical address past what an entry can name: 4 GiB on i686,
 * 2^52 on x86-64. */
#define MMIO_PHYS_TOP ((uint64_t)PTE_ADDR(~(pte_t)0) + PAGE_SIZE)
#if KVA_MMIO_LARGE
/* The region's spans of a leaf table that a large page maps, a bit each,
 * and for each the directory entry it replaced (`mmu_kernel_large`). */
#define MMIO_SPANS (KVA_MMIO_SIZE / MMU_TABLE_SPAN)
static uint32_t _mmio_large[(MMIO_SPANS + 31u) / 32u];
static pte_t _mmio_tables[MMIO_SPANS];
#endif

/**
 * The first frame above the boot's reservations and the floor of every scan
 * of the window for a free frame. Set once at init time to
 * `mem_reserved_ptr / PAGE_SIZE`, so a frame freed below a break that a later
 * `mem_reserve` raised is still found.
 */
static uintptr_t _user_frames_start = 0;

/* Frames `alloc_kernel_frame` has taken from the top of the window, the page
 * cache's among them, for the record a failed user allocation writes. */
static uint32_t _kernel_frames_reserved;

static void _page_fault_handler(isr_params_t *params);

/** The words of `_frame_group_bits`, one bit for each group of the table. */
static size_t frame_index_words(void)
{
    size_t groups = (_frames_number + FRAME_GROUP - 1u) / FRAME_GROUP;

    return (groups + 31u) / 32u;
}

/** Where the index begins in the frame table's reservation: after the
 * reference words and the words of the anonymous-frame bits. */
static size_t frame_index_offset(void)
{
    return (_frames_number + (_frames_number + 31u) / 32u) * sizeof(uint32_t);
}

/** The index's bytes: its group bits and a count for each group. */
static size_t frame_index_bytes(void)
{
    return frame_index_words() * sizeof(uint32_t) +
           (_frames_number + FRAME_GROUP - 1u) / FRAME_GROUP;
}

/** Count the free frames of each group from the table, once the boot has
 * marked what it holds, and from then on keep the index with each change. */
static void frame_index_build(void)
{
    uintptr_t frame;

    k_memset(_frame_group_bits, 0, frame_index_bytes());
    for (frame = 0; frame < _frames_number; frame++) {
        if (_frames[frame] == 0) {
            uintptr_t g = frame / FRAME_GROUP;

            _frame_group_free[g]++;
            _frame_group_bits[g / 32u] |= 1u << (g % 32u);
        }
    }
    _frame_index_ready = 1;
}

/** `frame`, which was free, is taken. `frame_lock` is held. */
static void frame_index_take(uintptr_t frame)
{
    uintptr_t g = frame / FRAME_GROUP;

    if (_frame_index_ready && --_frame_group_free[g] == 0) {
        _frame_group_bits[g / 32u] &= ~(1u << (g % 32u));
    }
}

/** `frame` is free again. `frame_lock` is held. */
static void frame_index_put(uintptr_t frame)
{
    uintptr_t g = frame / FRAME_GROUP;

    if (_frame_index_ready && _frame_group_free[g]++ == 0) {
        _frame_group_bits[g / 32u] |= 1u << (g % 32u);
    }
}

/** The lowest free frame in [from, to), or `to` when there is none. A group
 * the index has no free frame in is passed whole, and 32 such groups with
 * one word. `frame_lock` is held. */
static uintptr_t frame_next_free(uintptr_t from, uintptr_t to)
{
    uintptr_t g, end;

    if (!_frame_index_ready) {
        for (; from < to; from++) {
            if (_frames[from] == 0) {
                return from;
            }
        }
        return to;
    }
    while (from < to) {
        g = from / FRAME_GROUP;
        if (_frame_group_free[g] != 0) {
            end = (g + 1u) * FRAME_GROUP < to ? (g + 1u) * FRAME_GROUP : to;
            for (; from < end; from++) {
                if (_frames[from] == 0) {
                    return from;
                }
            }
            continue;
        }
        g++;
        while (g * FRAME_GROUP < to && !(_frame_group_bits[g / 32u] >> (g % 32u))) {
            g = (g / 32u + 1u) * 32u;
        }
        while (g * FRAME_GROUP < to && _frame_group_free[g] == 0) {
            g++;
        }
        from = g * FRAME_GROUP;
    }
    return to;
}

/** The highest free frame in [floor, from), or `floor` - 1 when there is
 * none, passing groups as `frame_next_free` does. `floor` is above 0.
 * `frame_lock` is held. */
static uintptr_t frame_prev_free(uintptr_t floor, uintptr_t from)
{
    uintptr_t g, start;

    if (!_frame_index_ready) {
        while (from-- > floor) {
            if (_frames[from] == 0) {
                return from;
            }
        }
        return floor - 1u;
    }
    while (from > floor) {
        g = (from - 1u) / FRAME_GROUP;
        if (_frame_group_free[g] != 0) {
            start = g * FRAME_GROUP > floor ? g * FRAME_GROUP : floor;
            while (from-- > start) {
                if (_frames[from] == 0) {
                    return from;
                }
            }
            from = start;
            continue;
        }
        while (g > 0 && g * FRAME_GROUP > floor &&
               !(_frame_group_bits[(g - 1u) / 32u] << (31u - (g - 1u) % 32u))) {
            g = (g - 1u) / 32u * 32u;
        }
        while (g > 0 && g * FRAME_GROUP > floor && _frame_group_free[g - 1u] == 0) {
            g--;
        }
        from = g * FRAME_GROUP > floor ? g * FRAME_GROUP : floor;
    }
    return floor - 1u;
}

/** Count the frames the allocator manages, the free ones above the boot's
 * reservations, and those of them in the window, once at boot. */
static void frame_count_managed(void)
{
    uintptr_t frame;

    _managed_frames = 0;
    _managed_window_frames = 0;
    for (frame = _user_frames_start; frame < _frames_number; frame++) {
        if (_frames[frame] == 0) {
            _managed_frames++;
            _managed_window_frames += frame < _window_frames;
        }
    }
}

/**
 * The architecture places the frame table (`mmu_frame_table`): below the
 * window with the other boot tables on i686, at the top of memory on
 * x86-64. A map with nothing usable gets the window, so a machine whose
 * firmware gives no map still boots. A table carved at the boot allocator's
 * break, as on i686, is placed before the map is consulted, so a table that
 * lies over memory the map does not offer would overwrite firmware's
 * memory, and the machine is refused by name in the memory report and stops
 * rather than run on it: on a machine too small for the kernel, its modules
 * and the table, this is where the table is placed. A frame the map does not
 * offer is marked `FRAME_ABSENT`.
 *
 * `mmu_init` marks the frames it carves, and every frame below
 * `mem_reserved_ptr` and of the table is marked used once more, for the
 * tables carved at frames the architecture had already passed and for those
 * carved after it. The map has the same ranges reserved, and what the
 * allocator manages and has free is counted from the table and not from the
 * map's arithmetic, so the boot's report compares the two. frame.h gives
 * HARD_MEMORY_LIMIT and PAGE_SIZE again, so that frame.c compiles on the
 * host, and the boot stops if the two copies differ.
 */
void init_paging(struct frame_map *map)
{
    uintptr_t frame, first, last;
    size_t table_bytes;
    uint32_t i;

    if (FRAME_DIRECT_MAP_LIMIT != HARD_MEMORY_LIMIT || FRAME_PAGE_SIZE != PAGE_SIZE) {
        k_panic("frame.h constants drifted from the architecture's");
    }

    _frames_number = map->top_frame ? (size_t)map->top_frame : (HARD_MEMORY_LIMIT / PAGE_SIZE);
    _window_frames = _frames_number < HARD_MEMORY_LIMIT / PAGE_SIZE ? _frames_number
                                                                    : HARD_MEMORY_LIMIT / PAGE_SIZE;
    table_bytes = frame_index_offset() + frame_index_bytes();
    _frames = mmu_frame_table(map, table_bytes);
    if (_frames == NULL) {
        k_panic("init_paging: no reserved memory for the frame table");
    }
    first = virt_to_phys(_frames) / PAGE_SIZE;
    last = (virt_to_phys(_frames) + table_bytes - 1) / PAGE_SIZE;
    if (map->top_frame) {
        for (frame = first; frame <= last; frame++) {
            if (!frame_map_usable(map, frame)) {
                klog(KLOG_ERR, "memory",
                     "refused: the frame table needs memory past what the map offers after the "
                     "kernel's reservations");
                k_panic("memory: too little for this kernel");
            }
        }
        if (frame_map_reserve(map, (uint64_t)first * PAGE_SIZE, (uint64_t)(last + 1) * PAGE_SIZE) !=
            0) {
            k_panic("init_paging: the frame table splits more ranges than the map keeps");
        }
    }
    _frame_anon = _frames + _frames_number;
    k_memset(_frame_anon, 0, (_frames_number + 31u) / 32u * sizeof(uint32_t));
    _frame_group_bits = _frames + frame_index_offset() / sizeof(uint32_t);
    _frame_group_free = (uint8_t *)(_frame_group_bits + frame_index_words());
    if (map->top_frame == 0) {
        k_memset(_frames, 0, table_bytes);
    } else {
        for (frame = 0; frame < _frames_number; frame++) {
            _frames[frame] = FRAME_ABSENT;
        }
        for (i = 0; i < map->count; i++) {
            uintptr_t lo = (uintptr_t)((map->usable[i].start + PAGE_SIZE - 1) / PAGE_SIZE);
            uintptr_t hi = (uintptr_t)(map->usable[i].end / PAGE_SIZE);

            for (frame = lo; frame < hi; frame++) {
                _frames[frame] = 0;
            }
        }
    }

    mmu_init();

    {
        uintptr_t final_frame = mem_reserved_ptr / PAGE_SIZE;
        uintptr_t f;
        for (f = 0; f < final_frame && f < _frames_number; f++) {
            _frames[f] = 1;
        }
    }
    for (frame = first; frame <= last; frame++) {
        _frames[frame] = 1;
    }

    _user_frames_start = mem_reserved_ptr / PAGE_SIZE;
    _next_free_frame = _user_frames_start;
    _next_free_upper = _window_frames;
    if (_frames_number > FRAME_HIGH_FIRST && kcmdline_has("rach2.framehigh")) {
        _next_free_upper = (uintptr_t)FRAME_HIGH_FIRST;
        _framehigh_low = 1;
        klog(KLOG_INFO, "memory", "rach2.framehigh: frames are taken from 4 GiB up first");
    }
    if (map->top_frame) {
        frame_map_reserve(map, 0, mem_reserved_ptr);
    }
    frame_count_managed();
    _free_frames = 0;
    _free_window_frames = 0;
    for (frame = 0; frame < _frames_number; frame++) {
        if (_frames[frame] == 0) {
            _free_frames++;
            if (frame < _window_frames) {
                _free_window_frames++;
            }
        }
    }
    _free_window_min = _free_window_frames;
    frame_index_build();

    register_isr_handler(PAGE_FAULT_VECTOR, &_page_fault_handler, "page fault");
    mmu_start();

    mmu_heap_ready();
    kheap_init(kheap_size_for((uint64_t)_managed_frames * PAGE_SIZE, KVA_HEAP_SIZE));
    rmap_init(_frames_number); /* before the first user entry */
    lru_init(_frames_number);
}

void frame_take_boot(uintptr_t frame)
{
    if (_frames != NULL && frame < _frames_number) {
        frame_take(frame);
    }
}

/* The unmap batches with a take whose flush has not ended, one more by an
 * atomic step before the page-table lock of the batch's first take goes and one
 * less after its flush: while there is none, no space needs a flush for one
 * (`batch_late`, `fill_due`). */
static volatile unsigned int late_batches;

/* Whether the entry `e` maps a page a read brought in zeroed that nothing
 * has stored into since (PTE_ZEROFILL): Linux's zero page. */
#define PTE_IS_ZERO(e) (((e) & (pte_t)(PTE_ZEROFILL | PTE_DIRTY)) == (pte_t)PTE_ZEROFILL)

static int cow_fault(struct mm *mm, uintptr_t addr);
static int page_private(struct mm *mm, uintptr_t addr, int writable);
static uint32_t frame_maps(uintptr_t frame);
static int frame_own(const vma_t *r, uintptr_t phys);
static int frame_hold(uintptr_t frame, uint32_t n);
static uint32_t refs_word(uintptr_t frame);
static void frame_unref_run(const uintptr_t *phys, uint32_t n);
static int install_entry(struct mm *mm, uintptr_t page, uintptr_t phys, pte_t flags,
                         const uint32_t *seq, int ref);

/** The entry of `dir`'s own table for the user address `addr`, or NULL where
 * there is no table. */
static pte_t *user_pte(page_dir_t *dir, uintptr_t addr)
{
    pte_t *table = mmu_user_table(dir, addr, 0);

    return table ? &table[MMU_INDEX(addr)] : NULL;
}

/** The entry of `dir` for the user address `addr`, read once, or 0 where
 * there is no table. The regions' lock held to read does not keep it: a
 * fault, a zap and reclaim change it under the page-table lock. So a caller
 * without that lock has the entry of a moment that may have passed, and one
 * that uses the frame takes a hold of it under the lock (`access_hold`,
 * `pin_page`, `cow_source_get`). */
static pte_t user_entry(page_dir_t *dir, uintptr_t addr)
{
    const volatile pte_t *e = user_pte(dir, addr);

    return e ? *e : 0;
}

/** The kernel directory's entry for the kernel address `addr`, or NULL. */
static pte_t *kernel_pte(uintptr_t addr)
{
    pte_t *table = mmu_kernel_table(addr);

    return table ? &table[MMU_INDEX(addr)] : NULL;
}

/**
 * Whether the page at `addr` is present and writable in `dir`. A
 * copy-on-write page is not, so the resolver makes it private before it
 * returns 1 for a write there.
 */
static int pte_writable(page_dir_t *dir, uintptr_t addr)
{
    return (user_entry(dir, addr) & (PTE_P | PTE_W)) == (PTE_P | PTE_W);
}

/**
 * Whether the page at `addr` is present in `dir`, a page of a PROT_NONE
 * region among them (PTE_MAPPED). The resolver backs only a page that is
 * not: a second frame for a page exec loaded or a pre-fault backed would
 * leak the first and lose the page's contents.
 */
static int pte_present(page_dir_t *dir, uintptr_t addr)
{
    pte_t e = user_entry(dir, addr);

    return PTE_MAPPED(e);
}

/** Count a page fault the current thread took, a major one when `major`
 * says its page was read through a file system (`process.h`). */
static void fault_count(int major)
{
    if (current_proc) {
        if (major) {
            current_proc->maj_flt++;
        } else {
            current_proc->min_flt++;
        }
    }
}

/**
 * Mark the current process's fault as out of memory when no page table
 * could be had for it, as a refused frame marks it (`alloc_user_frame`), so
 * that the fault handler tries to make room (`mem_oom_fault`) instead of
 * raising SIGSEGV for a legal access, as Linux answers a failed allocation
 * with VM_FAULT_OOM (mm/memory.c:5274) and the out-of-memory path
 * (arch/x86/mm/fault.c:1440). A pin reads the failure as -ENOMEM
 * (`pin_resolve`).
 */
static void table_refused(void)
{
    if (current_proc) {
        current_proc->frame_refused = 1;
    }
}

/** Whether the protection `prot` allows no access, PROT_NONE's. */
#define PROT_NO_ACCESS(prot) (((prot) & (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC)) == 0)

/** The entry bits `flags`, which a fault computed for a page of a region of
 * protection `prot`, as the entry must hold them: a region with no access,
 * which only a forced access backs (`paging_access`), gets the PROT_NONE
 * entry `protect_page` makes, holding the frame where no access reaches it,
 * as Linux's fault maps a page with the region's PAGE_NONE protection. */
static pte_t entry_for(uint32_t prot, pte_t flags)
{
    if (PROT_NO_ACCESS(prot)) {
        return (flags & ~(pte_t)(PTE_P | PTE_U | PTE_W)) | PTE_NONE;
    }
    return flags;
}

/**
 * Install `phys` at the user page `page` of `mm` with the entry bits
 * `flags`, the second phase of a fault, whose frame was had, filled and
 * zeroed outside every lock: under the page-table lock the entry is read
 * again and set only while it is still empty, so that of two faults on one
 * page the first to get there maps it and the other finds it taken, as
 * Linux's do_anonymous_page checks pte_none under the lock
 * (mm/memory.c:4805-4810). 0 once installed; 1 when the entry is not empty,
 * after which the caller gives its frame back and resolves again; -1 with
 * no memory for a table, marked as out of memory (`table_refused`). x86
 * caches no translation of an entry that is not present, so nothing is
 * flushed but what a take by reclaim may have left (`fill_due`).
 */
static int install_new(struct mm *mm, uintptr_t page, uintptr_t phys, pte_t flags)
{
    return install_entry(mm, page, phys, flags, NULL, 0);
}

/**
 * Whether a fault that found an entry of `mm` empty, under the page-table
 * lock, must let the lock go, flush the page and look again before it fills
 * the entry: reclaim may have taken a page of zeros from it and left the
 * flush to its batch, and a thread on another processor that is told of a
 * store to the new page would go on reading the zeros. A swap entry in its
 * place makes the fault wait instead, and Linux never takes its zero page. A
 * private file's page has the same window, here as on Linux
 * (mm/rmap.c:2085 of 6.18.67). `*flushed` is the count of takes a flush has
 * answered, the space's `late_flushed` at first and then the count this has
 * asked for: the last take of zeros is due when it lies after that count and
 * not after `late`, by differences, since the counts wrap. */
static int fill_due(const struct mm *mm, uint32_t *flushed)
{
    uint32_t late = mm->late;

    if (late_batches == 0 || mm->late_empty - *flushed - 1u >= late - *flushed) {
        return 0;
    }
    *flushed = late;
    return 1;
}

/**
 * `install_new`, which with `seq` not NULL also installs nothing, and
 * answers 1, once the space's count of zaps has moved from `*seq`: a shared
 * page whose file's `mkwrite` marked it before a write-protecting walk
 * (`paging_wrprotect_spaces`) cleared the mark again gets no writable entry
 * after it, and its store faults and marks it once more, as Linux's
 * do_shared_fault holds the folio's lock from page_mkwrite to the entry.
 * The walk moves the count under the page-table lock, under which it is
 * read here. So does a zap of a device object, which may change a space
 * that its caller holds to read, beside this fault: with `ref` the entry's
 * reference to the frame is taken here too, in the same hold as the read of
 * the count, before which the object keeps the frame and after which the
 * zap finds the entry.
 */
static int install_entry(struct mm *mm, uintptr_t page, uintptr_t phys, pte_t flags,
                         const uint32_t *seq, int ref)
{
    uint32_t flushed = mm->late_flushed, lock = mm_ptl_lock(mm);
    pte_t *table = mmu_user_table(mm->dir, page, 1);
    int rc = -1;

    while (table && table[MMU_INDEX(page)] == 0 && fill_due(mm, &flushed)) {
        mm_ptl_unlock(mm, lock);
        paging_flush_dir(mm->dir, page);
        lock = mm_ptl_lock(mm);
        table = mmu_user_table(mm->dir, page, 1);
    }
    if (table) {
        rc = table[MMU_INDEX(page)] != 0 || (seq && mm->zaps != *seq);
        if (rc == 0) {
            const vma_t *r = vm_find(&mm->vm, page);

            if (ref) {
                frame_ref(phys);
            }
            table[MMU_INDEX(page)] = PTE_ADDR((pte_t)phys) | (flags & (pte_t)PTE_FLAGS);
            rmap_entry(mm->dir, page, 0, table[MMU_INDEX(page)], rmap_list(r, phys));
            rss_count(mm->dir, rss_kind(r, phys), 1);
        }
    }
    mm_ptl_unlock(mm, lock);
    if (!table) {
        table_refused();
    }
    return rc;
}

/**
 * Let go of `mm`'s regions' lock before an operation of a mapped file, a
 * fill, a share or a device object's page, which may sleep: a fill may wait
 * for a file's lock, which comes before the regions' lock, so the lock goes
 * across the operation, as Linux's fault lets it go across a read
 * (`lock_folio_maybe_drop_mmap`, mm/filemap.c:3094-3119), and the operation
 * takes the file's own locks. 1 when the lock was let go; 0 when the caller
 * holds it more than once or to write (`mmap_may_drop`), and the operation is
 * not made, since it could then wait for a file whose holder waits for the
 * regions' lock.
 */
static int callback_begin(struct mm *mm)
{
    if (!mmap_may_drop(mm)) {
        return 0;
    }
    mmap_unlock(mm);
    return 1;
}

/** Whether the current thread has SIGKILL pending, its own or its
 * process's. */
static int access_sigkill(void)
{
    return ((current_proc->sig_pending | current_proc->tg->pending) & KSIG_BIT(SIGKILL)) != 0;
}

/** Whether the current thread's regions' lock of `mm` was let go and SIGKILL
 * ended the take again (`relock_read`): the caller then reads nothing of
 * the regions and returns. */
static int access_lost(void)
{
    return current_proc && current_proc->access_killed;
}

/** Whether a take again of `mm`'s regions' lock is to be killable: within a
 * `paging_access` of PAGING_ACCESS_KILLABLE in `mm`. */
static int access_killable(const struct mm *mm)
{
    return current_proc && current_proc->access_mm == mm;
}

/**
 * Take `mm`'s regions' lock again, to write when `write`, after a fill, a
 * balance or a stack's growth let it go. Within a `paging_access` of
 * PAGING_ACCESS_KILLABLE a pending SIGKILL leaves it let go, and the wait
 * for it is one SIGKILL ends, as Linux's GUP asks fatal_signal_pending and
 * takes the lock with mmap_read_lock_killable after a fault let it go
 * (mm/gup.c, __get_user_pages_locked): 0 with the lock held, or -EINTR with
 * it let go and `access_killed` set (`access_lost`). Any other caller waits
 * for the lock, and gets 0.
 */
static int relock(struct mm *mm, int write)
{
    if (!access_killable(mm)) {
        if (write) {
            mmap_write_lock(mm);
        } else {
            mmap_read_lock(mm);
        }
        return 0;
    }
    if (access_sigkill() ||
        (write ? mmap_write_lock_killable(mm) : mmap_read_lock_killable(mm)) != 0) {
        current_proc->access_killed = 1;
        return -EINTR;
    }
    return 0;
}

/** End what `callback_begin` began: the regions' lock taken again, to read
 * (`relock`). 0, or -EINTR with the lock let go, after which the caller drops
 * what it holds and answers -1, reading nothing of the regions. */
static int callback_end(struct mm *mm)
{
    return relock(mm, 0);
}

/**
 * Whether the region of `mm` at `page` is the one a fault found before its
 * file's operation let the regions' lock go: one that maps the file `f`
 * with the protection `prot`, its page `pgoff` at `page`, and no unmap of
 * a device object's or a truncated file's pages since (`zaps` as `seq`
 * read it), which may have taken back the page the operation gave.
 */
static int region_same(struct mm *mm, uintptr_t page, const struct vm_file *f, uint32_t prot,
                       uint32_t pgoff, uint32_t seq)
{
    const vma_t *vma = vm_find(&mm->vm, page);

    return vma && vma->file == f && vma->prot == prot &&
           vma->pgoff + (page - vma->start) / PAGE_SIZE == pgoff && mm->zaps == seq;
}

/**
 * Back a page of a region that maps a file: a frame filled from the file and
 * mapped once it is full. A read maps it copy-on-write; a store marks it
 * anonymous and maps it writable. The mapping is private: a store changes
 * the frame, never the file. The fault counts as
 * major when the fill read the page through the file system.
 *
 * The fill may sleep in the disk and runs with the regions' lock let go
 * (`callback_begin`). The file is held from before the fill, so a thread
 * that unmaps the region meanwhile cannot free it under the read, and the
 * region is looked up again after it: a region that
 * changed in any way, its protection included, leaves the frame unused, and
 * the resolution runs again against what is there now, so a page is never
 * mapped with rights its region no longer gives; so does a page another
 * fault mapped meanwhile (`install_new`). 1 with the page mapped, 0 when no
 * frame could be had, the read failed or the lock could not be let go, -1
 * to resolve again. A failed read sets `bus_fault`, so that a user access
 * ends in SIGBUS, as Linux's filemap_fault answers a page it could not read
 * with VM_FAULT_SIGBUS (mm/filemap.c), and not in a SIGSEGV that reads as
 * an access outside the program's regions.
 */
static int file_fault(struct mm *mm, const vma_t *vma, uintptr_t addr, int write)
{
    struct vm_file *f = vma->file;
    uintptr_t page = addr & ~(PAGE_SIZE - 1);
    uint32_t pgoff = vma->pgoff + (uint32_t)((page - vma->start) / PAGE_SIZE);
    uint32_t prot = vma->prot;
    uint32_t seq = mm->zaps;
    uintptr_t phys = alloc_user_frame();
    int filled, rc;

    if (phys == 0) {
        return 0;
    }
    vm_file_get(f);
    if (!callback_begin(mm)) {
        vm_file_put(f);
        free_frame(phys);
        return 0;
    }
    filled = f->fill(f, pgoff, phys);
    if (callback_end(mm) != 0) {
        vm_file_put(f);
        free_frame(phys);
        return -1;
    }
    rc = filled >= 0 ? 1 : 0;
    if (!region_same(mm, page, f, prot, pgoff, seq)) {
        rc = -1;
    } else if (rc == 0 && current_proc) {
        if (filled == -ENOMEM) {
            table_refused();
        } else {
            current_proc->bus_fault = 1;
        }
    }
    vm_file_put(f);
    if (rc == 1 && write) {
        frame_make_anon(phys);
    }
    if (rc == 1) {
        rc = install_new(
            mm, page, phys,
            entry_for(prot, PTE_P | PTE_U | (write ? PTE_W : PTE_COW) | paging_prot_bits(prot)));
        if (rc == 0) {
            fault_count(filled > 0);
            return 1;
        }
        rc = rc > 0 ? -1 : 0;
    }
    free_frame(phys);
    return rc;
}

/* The pages a read fault of a file maps at most, its own among them:
 * Linux's fault_around_pages, 64 KiB (mm/memory.c:5194-5195). */
#define FAULT_AROUND      RMAP_RUN
#define FAULT_AROUND_SPAN ((uintptr_t)FAULT_AROUND * PAGE_SIZE)

/**
 * Map each frame `phys[i]`, 0 for none, of the `n` pages of the region `vma`
 * from `from` on, at most FAULT_AROUND, whose entry is empty and which is no
 * guard page, with the entry bits `flags`; the entry takes the caller's
 * reference on the frame. The frames are pages of the region's file, so
 * they are of one kind. The reverse map and the resident counts take them
 * in one call each. The page-table lock is held, and one table, which is
 * there, holds the pages. Returns the pages mapped, a bit each.
 */
static uint32_t map_run(struct mm *mm, const vma_t *vma, uintptr_t from, const uintptr_t *phys,
                        uint32_t n, pte_t flags)
{
    pte_t *e = mmu_user_table(mm->dir, from, 0);
    long change[MM_RSS_KINDS] = {0, 0, 0};
    int guards = vm_guard_in(&mm->vm, from, from + (uintptr_t)n * PAGE_SIZE);
    int kind = rss_file_kind(vma), list = rmap_kind_list(vma, kind);
    struct rmap_new recs[FAULT_AROUND];
    uint32_t i, count = 0, mapped = 0;

    if (!e) {
        return 0;
    }
    e += MMU_INDEX(from);
    for (i = 0; i < n; i++) {
        if (!phys[i] || e[i] != 0 ||
            (guards && vm_guarded(&mm->vm, from + (uintptr_t)i * PAGE_SIZE))) {
            continue;
        }
        e[i] = PTE_ADDR((pte_t)phys[i]) | (flags & (pte_t)PTE_FLAGS);
        change[kind]++;
        mapped |= 1u << i;
        if (list >= 0 && rmap_frame(e[i])) {
            recs[count].va = from + (uintptr_t)i * PAGE_SIZE;
            recs[count].phys = phys[i];
            recs[count++].list = list;
        }
    }
    rmap_add_run(mm->dir, recs, count);
    mm_resident_add(mm->dir, change);
    return mapped;
}

/**
 * Map the pages of the file `f` around `page`, which a read fault of its
 * region has just mapped with the entry bits `flags`, that the file has in
 * memory, with the same bits, as Linux's do_fault_around maps the pages a
 * file's map_pages finds in the page cache (mm/memory.c:5254-5284 and
 * 5300-5330): a program that reads its text and its libraries a page at a
 * time then takes one fault in sixteen pages, not one a page. The window is
 * FAULT_AROUND pages from the multiple of FAULT_AROUND pages at or below
 * `page`, or from the region's start when that is higher, cut at the
 * region's end and at the end of the page table, so that one table holds
 * it. A missing table is made before the file is asked, as Linux allocates
 * it before fault-around and fails the fault without it (mm/memory.c:5271),
 * so that the file counts no page as found when none can be mapped, and a
 * fault whose page the file has completes here and counts that page once;
 * a user table, once made, stays until the space is freed. The file is
 * asked with the regions' lock let go, as for its share, and its pages are
 * mapped only while the region still maps the whole window of the file as
 * it did and no unmap of a truncated file's pages has come since; a page
 * another fault mapped meanwhile is left as it is, and a guard page
 * (`vm_guarded`) is not mapped. `hits` asks the file to
 * count the pages it lends as found in memory (`struct vm_file`). Called
 * from `shared_fault` with the regions' lock held to read, which it lets go
 * and takes again. 1 when it mapped `page` itself, which with `hits`
 * counts the fault as minor, -1 when the table could not be made, marked
 * as out of memory (`table_refused`), else 0.
 */
static int share_around(struct mm *mm, uintptr_t page, struct vm_file *f, pte_t flags, int hits)
{
    const vma_t *vma = vm_find(&mm->vm, page);
    uintptr_t phys[FAULT_AROUND];
    uintptr_t from, to, last;
    uint32_t prot, pgoff, seq, n, i, lock;
    pte_t *table;
    uint32_t mapped = 0;

    if (!vma || vma->file != f || !f->around) {
        return 0;
    }
    from = page & ~(FAULT_AROUND_SPAN - 1);
    if (from < vma->start) {
        from = vma->start;
    }
    last = page | (MMU_TABLE_SPAN - 1);
    to = from + FAULT_AROUND_SPAN;
    if (to - 1 > last) {
        to = last + 1;
    }
    if (to > vma->end) {
        to = vma->end;
    }
    n = (uint32_t)((to - from) / PAGE_SIZE);
    if (n <= 1) {
        return 0;
    }
    lock = mm_ptl_lock(mm);
    table = mmu_user_table(mm->dir, from, 1);
    mm_ptl_unlock(mm, lock);
    if (!table) {
        table_refused();
        return -1;
    }
    prot = vma->prot;
    pgoff = vma->pgoff + (uint32_t)((from - vma->start) / PAGE_SIZE);
    seq = mm->zaps;
    vm_file_get(f);
    if (!callback_begin(mm)) {
        vm_file_put(f);
        return 0;
    }
    i = f->around(f, pgoff, n, phys, hits);
    vma = callback_end(mm) == 0 ? vm_find(&mm->vm, from) : NULL;
    if (vma && i != 0 && region_same(mm, from, f, prot, pgoff, seq) && vma->end >= to) {
        lock = mm_ptl_lock(mm);
        if (mm->zaps == seq) {
            mapped = map_run(mm, vma, from, phys, n, flags);
        }
        mm_ptl_unlock(mm, lock);
    }
    for (i = 0; i < n; i++) {
        if (phys[i] && !(mapped & (1u << i))) {
            free_frame(phys[i]);
        }
    }
    vm_file_put(f);
    if (!(mapped & (1u << ((page - from) / PAGE_SIZE)))) {
        return 0;
    }
    if (hits) {
        fault_count(0);
    }
    return 1;
}

/* What a fault asks a file for: page `pgoff` of `f`, for a region of
 * protection `prot`, and with `mark`, for a shared store, its frame validated
 * and marked too. */
struct share_ask {
    struct vm_file *f;
    uint32_t pgoff;
    uint32_t prot;
    int mark;
};

/**
 * Borrow the page `*ask` names. A nonnegative share result gives `*phys` a
 * held frame; a negative errno leaves no hold for the caller to release.
 */
static int fault_share(const struct share_ask *ask, uintptr_t *phys)
{
    int got = ask->f->share(ask->f, ask->pgoff, phys, ask->prot);
    int rc;

    if (got >= 0 && ask->mark) {
        rc = ask->f->mkwrite(ask->f, ask->pgoff, *phys);
        if (rc != 0) {
            free_frame(*phys);
            return rc;
        }
    }
    return got;
}

/**
 * The entry for a file page that `shared_fault` maps in a region of
 * protection `prot`: copy-on-write in a private region, and in a shared one
 * writable when the region is, except for a read of a file that counts its
 * stores (`notify`), which a store's `mkwrite` makes writable later.
 */
static pte_t shared_flags(uint32_t prot, int private, int write, int notify)
{
    pte_t w = 0;

    if (private) {
        w = PTE_COW;
    } else if ((prot & VM_PROT_WRITE) && (write || !notify)) {
        w = PTE_W;
    }
    return entry_for(prot, PTE_P | PTE_U | w | paging_prot_bits(prot));
}

/**
 * Run `fault_share` with the regions' lock let go, as `file_fault`'s fill
 * runs, the caller holding the file. 0 with `*got` the share's result, and
 * `*phys` a held frame when that is nonnegative; 1 when the lock could not
 * be let go; -1, with no frame held, when a killable access lost the lock,
 * before the share or in taking it again after.
 */
static int share_unlocked(struct mm *mm, const struct share_ask *ask, uintptr_t *phys, int *got)
{
    if (access_lost()) {
        return -1;
    }
    if (!callback_begin(mm)) {
        return 1;
    }
    *got = fault_share(ask, phys);
    if (callback_end(mm) != 0) {
        if (*got >= 0) {
            free_frame(*phys);
        }
        return -1;
    }
    return 0;
}

/**
 * Mark the fault whose share of a file page gave `got` for the handler. Out
 * of memory for -ENOMEM, and for any error but -ENXIO while the free count
 * is under the min watermark or once the kernel heap refused this fault a
 * request, since the buffer cache reports its shortage as -EIO: the handler
 * then makes room and the access runs again
 * (`mem_oom_fault`), as Linux's filemap_fault answers a failed allocation
 * with VM_FAULT_OOM. SIGBUS for every other error, a page past EOF (-ENXIO)
 * and one the file system could not read among them, as filemap_fault
 * answers both with VM_FAULT_SIGBUS (mm/filemap.c). A `got` of 0 or more
 * marks nothing.
 */
static void share_failed(int got)
{
    if (got >= 0 || !current_proc) {
        return;
    }
    if (got == -ENOMEM ||
        (got != -ENXIO && (current_proc->heap_refused != 0 ||
                           frame_free_count() < mem_wmark_min() || paging_frames_exhausted()))) {
        table_refused();
    } else {
        current_proc->bus_fault = 1;
    }
}

/**
 * Back `page`, missing from a private region of protection `prot`, for a
 * store with a copy of the file's page in the frame `phys`, on which the
 * caller holds a reference, as Linux's do_cow_fault does (mm/memory.c): the
 * file's own frame is never mapped, so no processor has a translation to
 * drop, where mapping it first and breaking the copy after would interrupt
 * every other processor the space runs on. Nothing is mapped once the
 * space's count of zaps has moved from `seq`. The fault counts as major when
 * `major`. Returns as `anon_fault` does.
 */
static int store_copy(struct mm *mm, uintptr_t page, uint32_t prot, uintptr_t phys, uint32_t seq,
                      int major)
{
    uintptr_t copy = user_frame(1, 0);
    int rc;

    if (copy == 0) {
        return 0;
    }
    if (paging_copy_frame(copy, phys) != 0) {
        free_frame(copy);
        return 0;
    }
    rc = install_entry(mm, page, copy,
                       entry_for(prot, PTE_P | PTE_U | PTE_W | paging_prot_bits(prot)), &seq, 0);
    if (rc != 0) {
        free_frame(copy);
        return rc > 0 ? -1 : 0;
    }
    fault_count(major);
    return 1;
}

/**
 * Borrow a resident file or shared-memory page. A shared region maps it
 * writable when allowed, except that a file with `mkwrite` has a read map
 * it read-only and a store first call `mkwrite`; a private region maps it
 * copy-on-write, and a copy of it for a store (`store_copy`). ENXIO
 * raises SIGBUS past EOF, as does an I/O error. A refused allocation
 * goes to the OOM path instead.
 *
 * The share of a disk file's pages reads a page from the file the first
 * time, which may sleep, so it runs as `file_fault`'s fill does, with the
 * file held across it and the region looked up again after: a region that
 * changed, or a page backed meanwhile, has the resolution run again. A read
 * fault first maps the file's pages in memory around the page
 * (`share_around`), its own among them when the file has it, as Linux's
 * do_read_fault tries do_fault_around before it reads the page
 * (mm/memory.c:5300-5330), so that the pages counted as found in memory are
 * those the file had before this fault's read; after a read it maps the
 * pages around once more, the ones the read brought in among them, counting
 * none. A store to a file that counts its stores adds the space to the
 * file's write-back list (`spaces_join`) before `mkwrite` marks the page,
 * so that a write-back's walk (`paging_wrprotect_spaces`) that comes
 * between the mark and the entry moves this space's count of zaps. Any fault
 * on a file in memory adds the space to the file's list for a truncation
 * (`cut_spaces`) before it asks for a page. 1 with
 * the page mapped, 0 when no frame, page table or room on the list could be
 * had or the lock could not be let go, -1 to resolve again.
 */
static int shared_fault(struct mm *mm, const vma_t *vma, uintptr_t addr, int write)
{
    struct vm_file *f = vma->file;
    int private = vma->type != VM_SHARED;
    uintptr_t page = addr & ~(PAGE_SIZE - 1);
    uint32_t pgoff = vma->pgoff + (uint32_t)((page - vma->start) / PAGE_SIZE);
    uint32_t prot = vma->prot;
    uint32_t seq = mm->zaps;
    uintptr_t phys = 0;
    int notify = !private && (prot & VM_PROT_WRITE) && f->mkwrite;
    int joins = f->cut_spaces || (notify && write);
    pte_t flags = shared_flags(prot, private, write, notify);
    struct share_ask ask;
    int got = 0, rc = 1;

    vm_file_get(f);
    if (joins && spaces_join(mm, f, NULL) != 0) {
        vm_file_put(f);
        table_refused();
        return 0;
    }
    if (!write && (got = share_around(mm, page, f, flags, 1)) != 0) {
        vm_file_put(f);
        return got > 0;
    }
    ask.f = f;
    ask.pgoff = pgoff;
    ask.prot = prot;
    ask.mark = notify && write;
    rc = share_unlocked(mm, &ask, &phys, &got);
    if (rc != 0) {
        vm_file_put(f);
        return rc < 0 ? -1 : 0;
    }
    rc = 1;
    if (got == -EAGAIN || !region_same(mm, page, f, prot, pgoff, seq)) {
        rc = -1;
    }
    vm_file_put(f);
    if (rc == 1) {
        share_failed(got);
    }
    if (got < 0) {
        return rc < 0 ? -1 : 0;
    }
    if (rc == 1 && write && private) {
        rc = store_copy(mm, page, prot, phys, seq, got > 0);
    } else if (rc == 1) {
        rc = install_entry(mm, page, phys, flags, joins ? &seq : NULL, 0);
        if (rc == 0) {
            fault_count(got > 0);
            if (!write) {
                (void)share_around(mm, page, f, flags, 0);
            }
            return 1;
        }
        rc = rc > 0 ? -1 : 0;
    }
    free_frame(phys);
    return rc;
}

/**
 * Validate and mark the present page at `addr` of writable shared region
 * `vma`, whose file counts its stores (`mkwrite`), then give it write
 * access, as Linux's do_shared_fault and
 * wp_page_shared call page_mkwrite before they make the entry writable
 * (mm/memory.c). `mkwrite` may sleep, so it runs as `shared_fault`'s
 * share does, with the file and frame held and the region looked up again
 * after. The entry is read and its frame held in one hold of the page-table
 * lock: the page is read-only and clean, and reclaim, which the regions' lock
 * held to read does not keep away, may take it and give its frame to another
 * page until then. An entry changed meanwhile is left as it is and the
 * access runs again, and so is one of a space whose count of zaps a
 * write-back's walk moved since the mark (`paging_wrprotect_spaces`), which
 * the walk moves under the page-table lock and this reads under it, so that
 * no entry is made writable after a write-back cleared the mark. The space
 * joins the file's write-back list (`spaces_join`) before the mark, so that
 * the walk meets it. No flush follows: a processor that kept the read-only
 * entry faults on it, which drops it, and finds the page writable. 1 with
 * the page writable, 0 when the file could not mark it, the list could not
 * grow or the lock could not be let go, -1 to resolve again.
 */
static int shared_mkwrite(struct mm *mm, const vma_t *vma, uintptr_t addr)
{
    struct vm_file *f = vma->file;
    uintptr_t page = addr & ~(PAGE_SIZE - 1);
    uint32_t pgoff = vma->pgoff + (uint32_t)((page - vma->start) / PAGE_SIZE);
    uint32_t prot = vma->prot, seq = mm->zaps, lock;
    pte_t *e, before;
    int got, rc = 1;

    if (spaces_join(mm, f, NULL) != 0) {
        table_refused();
        return 0;
    }
    lock = mm_ptl_lock(mm);
    before = user_entry(mm->dir, page);
    got = (before & PTE_P) ? frame_get(PTE_ADDR(before)) : -1;
    mm_ptl_unlock(mm, lock);
    if (got <= 0) {
        return got; /* -1: a cut or reclaim took it: fault it in again */
    }
    vm_file_get(f);
    if (!callback_begin(mm)) {
        vm_file_put(f);
        free_frame(PTE_ADDR(before));
        return 0;
    }
    got = f->mkwrite(f, pgoff, PTE_ADDR(before));
    if (callback_end(mm) != 0) {
        free_frame(PTE_ADDR(before));
        vm_file_put(f);
        return -1;
    }
    free_frame(PTE_ADDR(before));
    if (got == -EAGAIN || !region_same(mm, page, f, prot, pgoff, seq)) {
        rc = -1;
    }
    vm_file_put(f);
    if (rc < 0 || got != 0) {
        if (rc > 0 && current_proc) {
            if (got == -ENOMEM) {
                table_refused();
            } else {
                current_proc->bus_fault = 1;
            }
        }
        return rc < 0 ? -1 : 0;
    }
    lock = mm_ptl_lock(mm);
    e = user_pte(mm->dir, page);
    if (!e || *e != before || mm->zaps != seq) {
        rc = -1; /* changed, or a write-back's walk came after the mark */
    } else {
        *e = before | PTE_W;
    }
    mm_ptl_unlock(mm, lock);
    if (rc == 1) {
        fault_count(0);
    }
    return rc;
}

/** The cache bits of a page table entry for a device region of protection
 * `prot`: write-combining for VM_PROT_WC (`arch_pte_wc`), PTE_NOCACHE for
 * VM_PROT_UC, and none for a cached region. */
static pte_t device_cache(uint32_t prot)
{
    if (prot & VM_PROT_WC) {
        return arch_pte_wc();
    }
    return (prot & VM_PROT_UC) ? PTE_NOCACHE : 0;
}

/* The pages of a device region whose frames one look of its object gives,
 * when a fault maps the whole region (`device_map_rest`), on the stack. */
#define DEVICE_BATCH 64u

/** Take the space at the place `i` off the list `s`, whose lock is held,
 * and return it with the list's hold, which the caller lets go of
 * (`mm_unhold`) once it has given the lock back. */
static struct mm *spaces_take(struct vm_spaces *s, uint32_t i)
{
    struct mm *mm = s->mm[i];

    s->mm[i] = NULL;
    while (s->count && !s->mm[s->count - 1u]) {
        s->count--;
    }
    return mm;
}

/**
 * Put `mm` at a free place of the list `s`, whose lock is held, unless it is
 * on it: 1 when it is there now, 0 when the array has no room. The place is
 * after that of `parent`, a space that is being forked into `mm`, or any with
 * NULL. A space whose last user has gone is taken off instead and returned in
 * `*gone`, for the caller to let go of and look again.
 */
static int spaces_put(struct vm_spaces *s, struct mm *mm, const struct mm *parent, struct mm **gone)
{
    uint32_t i, at = s->count;
    int on = 0;

    *gone = NULL;
    for (i = 0; i < s->count; i++) {
        if (!s->mm[i]) {
            at = i;
        } else if (!s->mm[i]->dir) {
            *gone = spaces_take(s, i);
            return 0;
        } else if (s->mm[i] == mm) {
            on = 1;
        } else if (s->mm[i] == parent) {
            at = s->count;
        }
    }
    if (on) {
        return 1;
    }
    if (at == s->cap) {
        return 0;
    }
    mm_hold(mm);
    s->mm[at] = mm;
    if (at == s->count) {
        s->count++;
    }
    return 1;
}

/**
 * Add `mm` to the list `s` of a device object's or a file's spaces (vm.h)
 * unless it is on it, taking off the spaces whose last user has gone: 0, or
 * -ENOMEM when the list could not grow. The array grows by a new one, which the
 * allocation may sleep for, so the list is read again after it. `parent` is as
 * in `spaces_put`.
 */
static int spaces_add(struct vm_spaces *s, struct mm *mm, const struct mm *parent)
{
    struct mm **room = NULL, **old, *gone;
    uint32_t flags, cap = 0;
    int on;

    for (;;) {
        old = NULL;
        flags = spin_lock_irqsave(&s->lock);
        if (cap > s->cap) {
            if (s->count) {
                k_memcpy(room, s->mm, s->count * sizeof(*room));
            }
            old = s->mm;
            s->mm = room;
            s->cap = cap;
            room = NULL;
        }
        on = spaces_put(s, mm, parent, &gone);
        cap = s->cap ? 2u * s->cap : 4u;
        spin_unlock_irqrestore(&s->lock, flags);
        kfree(old);
        kfree(room);
        room = NULL;
        if (on) {
            return 0;
        }
        if (gone) {
            mm_unhold(gone);
            cap = 0;
            continue;
        }
        room = kmalloc(cap * sizeof(*room));
        if (!room) {
            return -ENOMEM;
        }
    }
}

/** Add `mm` to the list of spaces the region's file `f` keeps: a device
 * object's (`vm_device_spaces`), a disk file's for its write-back
 * (`wb_spaces`) or a file in memory's for its truncation (`cut_spaces`),
 * none of which keeps another; after the place of `parent`, unless it is NULL
 * (`spaces_put`). The caller holds `mm`'s regions' lock, which it lets go only
 * after it has read the space's count of zaps, so that a walk that takes the
 * space off the list, under that lock too, moves the count of a fault that met
 * it there. 0, or -ENOMEM. */
static int spaces_join(struct mm *mm, const struct vm_file *f, const struct mm *parent)
{
    struct vm_spaces *s = vm_device_spaces(f);

    if (!s && f) {
        s = f->cut_spaces ? f->cut_spaces : f->wb_spaces;
    }
    return s ? spaces_add(s, mm, parent) : 0;
}

void paging_spaces_free(struct vm_spaces *s)
{
    uint32_t i;

    for (i = 0; i < s->count; i++) {
        mm_unhold(s->mm[i]);
    }
    kfree(s->mm);
    s->mm = NULL;
    s->count = 0;
    s->cap = 0;
}

int paging_spaces_fork(struct mm *child, const struct mm *parent)
{
    const vma_t *r;

    for (r = vm_first(&child->vm); r; r = vm_next(r)) {
        if (spaces_join(child, r->file, parent) != 0) {
            return -ENOMEM;
        }
    }
    return 0;
}

/**
 * Map every page of the device region around `page` that is not yet
 * present, after a fault has mapped `page` itself, for an object whose
 * pages a mapping may take at once (`vm_device_whole`), as Linux's
 * remap_pfn_range does at mmap for virtio-gpu's blobs of host memory
 * (virtgpu_vram.c:32-67) and i915's fault does for a whole object
 * (i915_gem_mman.c:253-295): a program that touches a blob of 16,384
 * pages then takes one fault, not 16,384. The object is asked for a batch
 * of pages at a time with the regions' lock let go, as `device_fault` asks
 * for one, and the batch is mapped only while the region and the count of
 * zaps are as they were, so that no page the object took back meanwhile is
 * mapped. The first page the object has not got, or a table that cannot be
 * had, ends the walk and leaves the rest to their faults. A region of the
 * one page the fault mapped has nothing left, and the walk does not let the
 * locks go for it. The caller holds the regions' lock to read, as on entry
 * to `device_fault`.
 */
static void device_map_rest(struct mm *mm, uintptr_t page, struct vm_file *f, uint32_t prot)
{
    const vma_t *vma = vm_find(&mm->vm, page);
    pte_t flags = PTE_P | PTE_U | ((prot & VM_PROT_WRITE) ? PTE_W : 0) | paging_prot_bits(prot) |
                  device_cache(prot);
    uintptr_t start, end, at, stop, phys[DEVICE_BATCH];
    uint32_t base, seq, n, i;
    int rc = 0;

    if (!vma || vma->file != f || vma->end - vma->start <= PAGE_SIZE) {
        return;
    }
    start = vma->start;
    end = vma->end;
    base = vma->pgoff;
    for (at = start; rc >= 0 && at < end; at = stop) {
        stop = end - at > DEVICE_BATCH * PAGE_SIZE ? at + DEVICE_BATCH * PAGE_SIZE : end;
        seq = mm->zaps;
        vm_file_get(f);
        if (!callback_begin(mm)) {
            vm_file_put(f);
            break;
        }
        for (n = 0; at + n * PAGE_SIZE < stop; n++) {
            if (f->device(f, base + (uint32_t)((at - start) / PAGE_SIZE) + n, &phys[n]) != 0) {
                rc = -1;
                break;
            }
        }
        vma = callback_end(mm) == 0 &&
                      region_same(mm, at, f, prot, base + (uint32_t)((at - start) / PAGE_SIZE), seq)
                  ? vm_find(&mm->vm, at)
                  : NULL;
        vm_file_put(f);
        if (!vma) {
            break;
        }
        if ((vma->end - at) / PAGE_SIZE < n) {
            n = (uint32_t)((vma->end - at) / PAGE_SIZE);
            rc = -1;
        }
        for (i = 0; i < n; i++) {
            if (install_entry(mm, at + i * PAGE_SIZE, phys[i], flags, &seq, 1) < 0) {
                rc = -1;
                break;
            }
        }
    }
}

/**
 * Back a page of a device region (`vm_device_map`): map the physical
 * address the object gives for it, writable when the region is, with the
 * region's cache type, and take a reference for the mapping, which counts
 * only a frame the allocator counts and which unmapping drops. The object's
 * `page` may sleep, so it runs as `file_fault`'s fill does, and the region
 * is looked up again after, with the count of unmaps of device pages, so
 * that a page the object took back meanwhile is not mapped. An object that
 * keeps a list of the spaces that map it has `mm` added to it before the
 * count is read, so that a zap that walks the list alone
 * (`paging_zap_spaces`) moves the count of a fault under way. 1 with the
 * page mapped; 0 when the object has no page there, with `bus_fault` set
 * for the fault handler's SIGBUS, when it cannot give the page yet, with
 * `fault_retry` set for the handler's return to user mode, when no page
 * table or room on the list could be had, or when the lock could not be
 * let go; -1 to resolve again.
 */
static int device_fault(struct mm *mm, const vma_t *vma, uintptr_t addr)
{
    struct vm_file *f = vma->file;
    uintptr_t page = addr & ~(PAGE_SIZE - 1);
    uint32_t pgoff = vma->pgoff + (uint32_t)((page - vma->start) / PAGE_SIZE);
    uint32_t prot = vma->prot;
    uint32_t seq;
    uintptr_t phys = 0;
    int got, rc;

    if (spaces_join(mm, f, NULL) != 0) {
        table_refused();
        return 0;
    }
    seq = mm->zaps;
    vm_file_get(f);
    if (!callback_begin(mm)) {
        vm_file_put(f);
        return 0;
    }
    got = f->device(f, pgoff, &phys);
    if (callback_end(mm) != 0 || !region_same(mm, page, f, prot, pgoff, seq)) {
        vm_file_put(f);
        return -1;
    }
    vm_file_put(f);
    if (got != 0) {
        if (current_proc) {
            if (got > 0) {
                current_proc->fault_retry = 1;
            } else if (got == -ENOMEM) {
                table_refused();
            } else {
                current_proc->bus_fault = 1;
            }
        }
        return 0;
    }
    rc = install_entry(mm, page, phys,
                       PTE_P | PTE_U | ((prot & VM_PROT_WRITE) ? PTE_W : 0) |
                           paging_prot_bits(prot) | device_cache(prot),
                       &seq, 1);
    if (rc != 0) {
        return rc > 0 ? -1 : 0;
    }
    fault_count(0);
    if (vm_device_whole(f)) {
        device_map_rest(mm, page, f, prot);
    }
    return 1;
}

/** Whether the region `vma` of `mm` allows the access at `addr`: a write
 * needs write, and a read needs read, which mmap and the ELF loader give
 * every region with write or execute; a guard page allows none
 * (`vm_guarded`). */
static int region_allows(const struct mm *mm, const vma_t *vma, uintptr_t addr, int write)
{
    return (vma->prot & (write ? VM_PROT_WRITE : VM_PROT_READ)) != 0 && !vm_guarded(&mm->vm, addr);
}

/**
 * Whether the running thread's PKRU lets it make a data access, a `write`
 * or a read, to the pages of the region `vma` of the address space `mm`,
 * as Linux's arch_vma_access_permitted asks: the keys count for the
 * thread's own accesses, its faults and the copies and pins the kernel
 * makes for it, and not for another address space, which ptrace,
 * /proc/PID/mem and process_vm_readv reach through `paging_access` and
 * which is always allowed. Always 1 with the keys off.
 */
static int pkey_allows(const struct mm *mm, const vma_t *vma, int write)
{
    uint32_t key, pkru;

    if (!fpu_pkeys() || !current_proc || mm != current_proc->mm || !vma) {
        return 1;
    }
    key = VM_PROT_KEY(vma->prot);
    pkru = fpu_pkru();
    return !(pkru & PKRU_AD(key)) && !(write && (pkru & PKRU_WD(key)));
}

/**
 * Grow the stack down to `page` for a fault outside every region, as
 * `vm_grow_stack` does under RLIMIT_AS `as_limit`; a locked stack's growth
 * also counts against RLIMIT_MEMLOCK, and a charged one's must fit the
 * overcommit policy (commit.h), as Linux's acct_stack_growth checks both.
 * 1 if grown, 0 if not. The caller holds `vm`'s lock to write, which
 * guards every change of the regions (mm.h).
 */
static int grow_stack(vm_space_t *vm, uintptr_t page, uintptr_t as_limit)
{
    const vma_t *above = vm_lower(vm, page);

    if (!above || above->type != VM_STACK || page >= above->start) {
        return vm_grow_stack(vm, page, as_limit);
    }
    if ((above->prot & VM_PROT_LOCKED) &&
        !mem_lock_room(vm_locked(vm) / PAGE_SIZE, (above->start - page) / PAGE_SIZE)) {
        return 0;
    }
    if ((above->prot & VM_PROT_ACCOUNT) &&
        commit_check(vm, (above->start - page) / PAGE_SIZE, 0) != 0) {
        return 0;
    }
    return vm_grow_stack(vm, page, as_limit);
}

/**
 * Grow the stack of `mm` down to `page` for a fault outside every region
 * (`grow_stack`). The growth changes the regions, so it needs the lock to
 * write: a caller that holds it to read once lets it go and takes it to
 * write for the growth, as Linux's lock_mm_and_find_vma takes it to write
 * to expand a stack (mm/memory.c:6197-6248), and takes it to read again
 * after, each take killable within a killable `paging_access` (`relock`).
 * -1 once the stack grew, for the resolution to run again and back the page
 * in the stack's region, or when SIGKILL ended a take, with the lock let go
 * (`access_lost`); 0 when it did not grow, or when the caller holds the
 * lock to read more than once and cannot let it go.
 */
static int grow_fault(struct mm *mm, uintptr_t page, uintptr_t as_limit)
{
    int grown;

    if (mmap_held(mm, 1)) {
        return grow_stack(&mm->vm, page, as_limit) ? -1 : 0;
    }
    if (!mmap_may_drop(mm)) {
        return 0;
    }
    mmap_unlock(mm);
    if (relock(mm, 1) != 0) {
        return -1;
    }
    grown = grow_stack(&mm->vm, page, as_limit);
    mmap_unlock(mm);
    if (relock(mm, 0) != 0) {
        return -1;
    }
    return grown ? -1 : 0;
}

/** Let `mm`'s regions' lock go, which the caller holds once to read
 * (`mmap_may_drop`), have the caches give frames back (`mem_balance`), and
 * take the regions' lock again (`relock`): 0, or -EINTR with it let go. */
static int balance_unlocked(struct mm *mm)
{
    mmap_unlock(mm);
    mem_balance();
    return relock(mm, 0);
}

#if MMU_HUGE
/*
 * Transparent huge pages, as Linux 6.12's mm/huge_memory.c gives anonymous
 * memory on x86-64. A user directory entry maps 2 MiB of a private
 * anonymous region with one page (`mmu_user_huge`), and the leaf table it
 * replaced stays beneath it, kept in step: each entry names the frame and
 * the rights the 4 KiB page would have alone, so that every walk that reads
 * entries reads that table unchanged. A change of an entry splits the page
 * first (`huge_split`), which gives the directory entry back to the table.
 * The page and the table agree on every address, frame and right, so a
 * processor may hold a 2 MiB and a 4 KiB translation of one address that
 * agree, which the Intel and AMD manuals allow; AMD's family 0x10 fails
 * with them (Erratum 383), and makes no huge page (`mmu_huge_usable`,
 * `thp_refuse`). So that no two translations disagree, a split drops the
 * 2 MiB translation before any entry beneath it changes, and a promotion
 * drops the 4 KiB ones of a table whose entries changed before it sets the
 * page. Each frame keeps its own reference count, so a
 * split frees nothing, and a partial unmap frees its frames at once where
 * Linux splits the folio later (deferred_split_folio).
 *
 * A table with entries becomes a huge page (`huge_promote`) only under the
 * regions' lock held to write, by a change that covers the 2 MiB whole and
 * found a huge page there, or by a collapse; a fault makes one only from a
 * table with no entry, under the page-table lock (`huge_install`). So a
 * holder of the lock to read that splits a page under the page-table lock
 * changes the entries of a table that no one makes a page again meanwhile.
 */
#define HUGE_PAGES             MMU_TABLE_ENTRIES
/* The bits the processor sets in an entry as it reaches and writes the
 * page, which the entries of one huge page need not share. */
#define HUGE_AD                ((pte_t)(PTE_ACCESSED | PTE_DIRTY))
/* Whether [addr, next) is the whole 2 MiB from a boundary. */
#define HUGE_WHOLE(addr, next) (((addr) & (HUGE_SPAN - 1)) == 0 && (next) - (addr) == HUGE_SPAN)

/* The huge zero page: HUGE_PAGES consecutive zeroed frames from a 2 MiB
 * boundary, made at the first read fault that maps it and 0 before, as
 * Linux's huge_zero_folio. Each frame keeps a reference of its own beside
 * one for each entry that maps it, until the shrinker finds no entry left
 * (`huge_zero_shrink`). `huge_zero_lock` covers the word and the taking of
 * mapping references. */
static uintptr_t _huge_zero;
static struct spinlock huge_zero_lock = SPINLOCK_INIT_NAMED("huge_zero_lock");

/** Whether the entry `e` maps a frame of the huge zero page, which the
 * entry's reference keeps while it maps it. */
static int huge_zero_entry(pte_t e)
{
    uintptr_t base = _huge_zero;

    return base && PTE_MAPPED(e) && PTE_ADDR(e) - base < HUGE_SPAN;
}

/* For each 2 MiB block of frames from physical 0, the directory entries
 * that map it as one huge page, so that `thp_mapped` counts a page that a
 * fork left in two spaces once, as Linux counts a folio at its first whole
 * mapping (folio_add_anon_rmap_pmd); NULL until `paging_thp_init`, which
 * refuses huge pages when it has no memory for it. `huge_maps_lock` covers
 * the counts and their change of `thp_mapped`, so that a page mapped and
 * unmapped at once counts in order. */
static uint32_t *_huge_maps;
static size_t _huge_blocks;
static struct spinlock huge_maps_lock = SPINLOCK_INIT_NAMED("huge_maps_lock");

static uintptr_t alloc_huge_frames(void);

void paging_huge_mapped(pte_t leaf, int delta)
{
    uintptr_t block = PTE_ADDR(leaf) / HUGE_SPAN;
    uint32_t flags, was;

    if (leaf & PTE_ZEROFILL) {
        return;
    }
    flags = spin_lock_irqsave(&huge_maps_lock);
    if (!_huge_maps || block >= _huge_blocks) {
        thp_mapped_add(delta);
    } else {
        was = _huge_maps[block];
        _huge_maps[block] = was + (uint32_t)delta;
        if (delta > 0 ? was == 0 : was == 1) {
            thp_mapped_add(delta);
        }
    }
    spin_unlock_irqrestore(&huge_maps_lock, flags);
}

/** Mark the frames of the huge page at `base`, whose references are the
 * caller's alone, as charged to `id`. */
static void huge_charged(uintptr_t base, int id)
{
    uintptr_t frame = base / PAGE_SIZE;
    uint32_t i;

    for (i = 0; _frame_charge && id > 0 && i < HUGE_PAGES; i++) {
        _frame_charge[frame + i] = (uint16_t)id;
    }
}

/** The charge of the first present page of `table`'s span, 0 for none: the
 * group a huge page that collapses the span takes its charge from. */
static int table_charge(const pte_t *table)
{
    uint32_t i;

    for (i = 0; _frame_charge && i < HUGE_PAGES; i++) {
        uintptr_t frame = PTE_ADDR(table[i]) / PAGE_SIZE;

        if ((table[i] & PTE_P) && frame < _frames_number && _frame_charge[frame]) {
            return _frame_charge[frame];
        }
    }
    return 0;
}

/** Drop one reference of each of the HUGE_PAGES frames from `base`. */
static void huge_unref(uintptr_t base)
{
    uintptr_t run[RMAP_RUN];
    uint32_t i;

    for (i = 0; i < HUGE_PAGES; i++) {
        run[i % RMAP_RUN] = base + (uintptr_t)i * PAGE_SIZE;
        if ((i + 1u) % RMAP_RUN == 0) {
            frame_unref_run(run, RMAP_RUN);
        }
    }
}

/**
 * Split the huge page of `dir` over the user address `va`, when there is
 * one: the directory entry names its kept table again, whose entries take
 * the accessed and dirty bits the processor set in the page. The caller
 * holds the regions' lock to write, or the page-table lock, and has every
 * processor drop the page's translation before it changes an entry beneath
 * it, so that none keeps the page beside the entry changed (`huge_split`,
 * `huge_chunk_split`). 1 when a page was split, 0 when there was none.
 */
static int huge_split_held(page_dir_t *dir, uintptr_t va)
{
    pte_t leaf = mmu_user_huge_clear(dir, va);
    pte_t *table;
    uint32_t i;

    if (!leaf) {
        return 0;
    }
    table = mmu_user_table(dir, va, 0);
    if (table && (leaf & HUGE_AD)) {
        for (i = 0; i < HUGE_PAGES; i++) {
            if (PTE_MAPPED(table[i])) {
                table[i] |= leaf & HUGE_AD;
            }
        }
    }
    paging_huge_mapped(leaf, -1);
    thp_note(THP_SPLIT_PMD);
    return 1;
}

/** `huge_split_held`, and every processor drops the page's translation;
 * the caller then flushes the entries it changes. */
static int huge_split(page_dir_t *dir, uintptr_t va)
{
    if (!huge_split_held(dir, va)) {
        return 0;
    }
    paging_flush_dir(dir, va); /* one address drops the 2 MiB translation */
    return 1;
}

/** `huge_split` under the page-table lock of `mm`, for a holder of its
 * regions' lock to read that changes the entry of `va`. */
static void huge_split_mm(struct mm *mm, uintptr_t va)
{
    uint32_t flags;

    if (!mmu_user_huge(mm->dir, va)) {
        return;
    }
    flags = mm_ptl_lock(mm);
    huge_split(mm->dir, va);
    mm_ptl_unlock(mm, flags);
}

/**
 * Make the 2 MiB of `dir` from the 2 MiB boundary `start` one huge page,
 * when the entries of its table each map a present user page of RAM, the
 * HUGE_PAGES frames from a 2 MiB boundary in order, with the same rights
 * and marks; the page takes the accessed and dirty bits any of them has.
 * With `flush`, every processor drops its translations of the range
 * first, which may hold the rights or frames the entries had before the
 * caller changed them; without, the caller has flushed every entry it
 * changed since the page's translation was dropped, or no entry it changed
 * was present before. The caller holds the regions' lock to write and found
 * a huge page here, or made one. 1 when promoted, 0 when the entries differ
 * or the directory keeps no table (`mmu_user_huge_set`).
 */
static int huge_promote(page_dir_t *dir, uintptr_t start, int flush)
{
    pte_t *table = mmu_user_table(dir, start, 0);
    pte_t first, ad = 0;
    uintptr_t base;
    uint32_t i;

    if (!table || mmu_user_huge(dir, start)) {
        return 0;
    }
    first = table[0];
    base = PTE_ADDR(first);
    if ((first & (PTE_P | PTE_U | PTE_NONE | PTE_PS)) != (PTE_P | PTE_U) ||
        (base & (HUGE_SPAN - 1)) != 0 || paging_frame_is_device(base)) {
        return 0;
    }
    for (i = 0; i < HUGE_PAGES; i++) {
        pte_t e = table[i];

        if (PTE_ADDR(e) != base + (uintptr_t)i * PAGE_SIZE ||
            ((e ^ first) & (pte_t)PTE_FLAGS & ~HUGE_AD) != 0) {
            return 0;
        }
    }
    if (flush) {
        paging_flush_range(dir, start, start + HUGE_SPAN);
    }
    for (i = 0; i < HUGE_PAGES; i++) {
        ad |= table[i] & HUGE_AD;
    }
    if (mmu_user_huge_set(dir, start, (pte_t)base | (first & (pte_t)PTE_FLAGS & ~HUGE_AD) | ad) !=
        0) {
        return 0;
    }
    paging_huge_mapped(first, 1);
    return 1;
}

/**
 * Map the HUGE_PAGES frames from `base` at the 2 MiB of `mm` from `start`,
 * with the entry bits `flags`, under the page-table lock, while the table
 * there has no entry, as Linux's __do_huge_pmd_anonymous_page sets the
 * entry only while it is still none: the entries are written first, each a
 * page ready to use, and then the directory entry becomes the huge page.
 * A processor that cached the directory entry naming an empty table there
 * may translate the new entries beside the page, which agree with it. 0
 * once mapped; 1 when an entry was made meanwhile, after which the caller
 * gives its frames back and resolves again; 2 when the directory keeps no
 * table, so that no huge page fits there, and -1 with no memory for a
 * table, marked as out of memory, after either of which the caller gives
 * its frames back and maps one page.
 */
static int huge_install(struct mm *mm, uintptr_t start, uintptr_t base, pte_t flags)
{
    uint32_t flushed = mm->late_flushed, lock = mm_ptl_lock(mm);
    pte_t *table = mmu_user_table(mm->dir, start, 1);
    uint32_t i;
    int rc = -1;

    while (table && fill_due(mm, &flushed)) {
        mm_ptl_unlock(mm, lock);
        paging_flush_range(mm->dir, start, start + HUGE_SPAN);
        lock = mm_ptl_lock(mm);
        table = mmu_user_table(mm->dir, start, 1);
    }
    if (table) {
        for (i = 0; i < HUGE_PAGES && table[i] == 0; i++) {
        }
        rc = i < HUGE_PAGES;
        if (rc == 0 && !mmu_user_keeps(mm->dir, start)) {
            rc = 2;
        }
        if (rc == 0) {
            for (i = 0; i < HUGE_PAGES; i++) {
                table[i] =
                    PTE_ADDR((pte_t)(base + (uintptr_t)i * PAGE_SIZE)) | (flags & (pte_t)PTE_FLAGS);
                rmap_entry(mm->dir, start + (uintptr_t)i * PAGE_SIZE, 0, table[i], RMAP_ANON);
            }
            if (!(flags & PTE_ZEROFILL)) {
                rss_count(mm->dir, rss_kind(vm_find(&mm->vm, start), base), HUGE_PAGES);
            }
            mmu_user_huge_set(mm->dir, start, (pte_t)base | (flags & (pte_t)PTE_FLAGS));
            paging_huge_mapped((pte_t)base | flags, 1);
        }
    }
    mm_ptl_unlock(mm, lock);
    if (!table) {
        table_refused();
    }
    return rc;
}

/**
 * The huge zero page's first frame with a reference taken on each of its
 * frames for the entries of one mapping, made zeroed at the first call; 0
 * when no huge page could be had for it.
 */
static uintptr_t huge_zero_get(void)
{
    uintptr_t base, made = 0;
    uint32_t flags, i;

    if (!_huge_zero) {
        made = alloc_huge_frames();
        for (i = 0; made && i < HUGE_PAGES; i++) {
            (void)paging_zero_frame(made + (uintptr_t)i * PAGE_SIZE);
        }
        thp_note(made ? THP_ZERO_PAGE_ALLOC : THP_ZERO_PAGE_ALLOC_FAILED);
    }
    flags = spin_lock_irqsave(&huge_zero_lock);
    if (!_huge_zero) {
        _huge_zero = made;
        made = 0;
    }
    base = _huge_zero;
    for (i = 0; base && i < HUGE_PAGES; i++) {
        frame_ref(base + (uintptr_t)i * PAGE_SIZE);
    }
    spin_unlock_irqrestore(&huge_zero_lock, flags);
    if (made) {
        huge_unref(made);
    }
    return base;
}

/** Give the huge zero page back when no entry maps it, as Linux's
 * shrinker frees huge_zero_folio once its count is its own. The frames it
 * gave back. */
static uint32_t huge_zero_shrink(void)
{
    uint32_t flags = spin_lock_irqsave(&huge_zero_lock), i;
    uintptr_t base = _huge_zero;

    for (i = 0; base && i < HUGE_PAGES; i++) {
        if (refs_word((base + (uintptr_t)i * PAGE_SIZE) / PAGE_SIZE) != 1) {
            base = 0;
        }
    }
    if (base) {
        _huge_zero = 0;
    }
    spin_unlock_irqrestore(&huge_zero_lock, flags);
    if (!base) {
        return 0;
    }
    huge_unref(base);
    return HUGE_PAGES;
}

static uint32_t huge_shrink_underused(uint32_t want);

/** Give reclaim the frames of transparent huge pages: the huge zero page
 * once no entry maps it, as Linux's huge_zero_page_shrinker frees it, and
 * then the pages of zeros of underused huge pages
 * (`huge_shrink_underused`). Nothing here sleeps. */
static uint32_t huge_shrink(struct mem_shrinker *s, uint32_t want, int may_sleep)
{
    uint32_t got;

    (void)s;
    if (!may_sleep) {
        return 0;
    }
    got = huge_zero_shrink();
    return got >= want ? got : got + huge_shrink_underused(want - got);
}

static struct mem_shrinker _huge_shrinker = MEM_SHRINKER_INIT("huge", huge_shrink, NULL, NULL);

/**
 * Back the 2 MiB around the missing page `addr` of the anonymous region
 * `vma` of `mm` with one huge page, as Linux's do_huge_pmd_anonymous_page:
 * when the policy allows it there (`thp_region_allows`) and the table there
 * has no entry, a read maps the huge zero page read-only, copy-on-write in
 * a writable region, while `use_zero_page` is set, and any other fault a
 * zeroed huge page of its own, dirty, as Linux marks its entry. Every frame
 * is filled before it is mapped. 1 when mapped, -1 when an entry was made
 * meanwhile and the resolution runs again, and 0 when the caller backs the
 * 4 KiB page alone, as Linux falls back (THP_FAULT_FALLBACK when no huge
 * page could be had).
 */
static int huge_fault(struct mm *mm, const vma_t *vma, uintptr_t addr, int write)
{
    uintptr_t start = addr & ~(HUGE_SPAN - 1);
    pte_t *table = mmu_user_table(mm->dir, start, 0);
    pte_t flags = PTE_P | PTE_U | paging_prot_bits(vma->prot);
    uintptr_t base;
    uint32_t i;
    int rc;

    if (PROT_NO_ACCESS(vma->prot) || !thp_region_allows(mm, vma, start, THP_FAULT) ||
        !mmu_user_keeps(mm->dir, start) || vm_guard_in(&mm->vm, start, start + HUGE_SPAN)) {
        return 0;
    }
    for (i = 0; table && i < HUGE_PAGES; i++) {
        if (table[i] != 0) {
            return 0;
        }
    }
    if (!write && thp_policy.zero_page) {
        base = huge_zero_get();
        flags |= PTE_ZEROFILL | ((vma->prot & VM_PROT_WRITE) ? PTE_COW : 0);
    } else {
        base = alloc_huge_frames();
        if (base) {
            int charge = mem_charge(HUGE_PAGES);

            if (charge < 0) {
                huge_unref(base);
                base = 0;
            }
            huge_charged(base, charge);
        }
        for (i = 0; base && i < HUGE_PAGES; i++) {
            frame_make_anon(base + (uintptr_t)i * PAGE_SIZE);
            (void)paging_zero_frame(base + (uintptr_t)i * PAGE_SIZE);
        }
        flags |= PTE_ACCESSED | PTE_DIRTY | ((vma->prot & VM_PROT_WRITE) ? PTE_W : 0);
        if (!base) {
            thp_note(THP_FAULT_FALLBACK);
        }
    }
    if (!base) {
        return 0;
    }
    rc = huge_install(mm, start, base, flags);
    if (rc != 0) {
        huge_unref(base);
        return rc == 1 ? -1 : 0;
    }
    if (!(flags & PTE_ZEROFILL)) {
        thp_note(THP_FAULT_ALLOC);
    }
    fault_count(0);
    return 1;
}
#endif

/** 1 when the entry `e` counts as a resident page of its space: one that
 * maps a page, the huge zero page's aside, as Linux counts its zero pages
 * in no RSS; or 0. */
static long pte_resident(pte_t e)
{
#if MMU_HUGE
    if (huge_zero_entry(e)) {
        return 0;
    }
#endif
    return PTE_MAPPED(e) != 0;
}

/**
 * The kind of resident page (MM_RSS_ANON and on) that the frame `phys`
 * makes in the region `r`, by the rule of smaps that /proc/PID/status
 * reads: a private region's pages are anonymous, but for those of a region
 * read from a file whose frame is no private copy (`frame_is_anon`), which
 * are the file's still; a shared region's are the file's. A file's pages
 * are shared memory when the file is in memory (`filemap_in_memory`), and
 * file pages otherwise, device memory among them. A page outside every
 * region counts as anonymous. A frame's mark changes only while one entry
 * maps it, where that entry changes too, so a page keeps its kind from its
 * entry's store to its removal unless the store that marks it counts the
 * change (`rss_change`).
 */
static int rss_kind(const vma_t *r, uintptr_t phys)
{
    if (!r) {
        return MM_RSS_ANON;
    }
    if (r->type != VM_SHARED &&
        ((!r->file && r->type != VM_CODE && r->type != VM_DATA) || frame_is_anon(phys))) {
        return MM_RSS_ANON;
    }
    return rss_file_kind(r);
}

/** The kind of resident page (`rss_kind`) that a page of the file of the
 * region `r` makes there, no private copy of one. */
static int rss_file_kind(const vma_t *r)
{
    return filemap_in_memory(r->file) ? MM_RSS_SHMEM : MM_RSS_FILE;
}

/** Count `pages` more, or fewer, resident pages of the kind `kind` in the
 * space of `dir` (`mm_resident_add`). */
static void rss_count(const page_dir_t *dir, int kind, long pages)
{
    long change[MM_RSS_KINDS] = {0, 0, 0};

    change[kind] = pages;
    mm_resident_add(dir, change);
}

/**
 * Count, in the space of `dir`, the change of one entry from a page of the
 * kind `from` to a resident page of the kind `to`, a copy-on-write break or
 * a private copy: the entry held `was` resident pages before, 0 for the
 * huge zero page (`pte_resident`) and 1 for any other. A page made a
 * private copy where it stands has `was` 1, and moves to its new kind. The
 * caller holds the page-table lock it changed the entry under, which a zap
 * takes too (`unmap_user_range_as`), so that a zap that takes the page
 * after the change finds it counted with its new kind.
 */
static void rss_change(const page_dir_t *dir, int from, long was, int to)
{
    long change[MM_RSS_KINDS] = {0, 0, 0};

    change[from] -= was;
    change[to]++;
    mm_resident_add(dir, change);
}

/**
 * The region of `mm` that holds `va`: a live one, or one that `vm_detach`
 * took out, whose entries the caller is taking away; NULL for none.
 * `*hint`, the last one found or NULL, is tried first, so that a walk in
 * address order looks each region up once. The caller holds the regions'
 * lock.
 */
static const vma_t *rss_region(struct mm *mm, uintptr_t va, const vma_t **hint)
{
    const vma_t *r = *hint;

    if (r && va >= r->start && va < r->end) {
        return r;
    }
    r = vm_find(&mm->vm, va);
    if (!r) {
        for (r = mm->vm.detached; r && (va < r->start || va >= r->end); r = r->next) {
        }
    }
    *hint = r;
    return r;
}

/** The physical address of the frame the entry `e` maps, when the reverse
 * map keeps a record of the entry: a mapped page of a frame the allocator
 * counts, the huge zero page's aside; 0 for any other. */
static uintptr_t rmap_frame(pte_t e)
{
    uintptr_t phys = PTE_ADDR(e), frame = phys / PAGE_SIZE;
    uint32_t word;

    if (!PTE_MAPPED(e) || !pte_resident(e) || phys == 0 || frame >= _frames_number) {
        return 0;
    }
    word = refs_word(frame);
    return word == 0 || word >= FRAME_REF_MAX ? 0 : phys;
}

/**
 * The page list (rmap.h) a frame of the resident kind `kind` (`rss_kind`)
 * joins when an entry of the region `r` maps it: a page of a file on a
 * disk, the file list; anonymous memory, a private copy and a page of a file
 * in memory, the anonymous list, as Linux keeps shmem on its anonymous
 * lists; -1, no list and no record, for a device's region.
 */
static int rmap_kind_list(const vma_t *r, int kind)
{
    if (r && ((r->prot & VM_PROT_IO) || (r->file && r->file->device))) {
        return -1;
    }
    return kind == MM_RSS_FILE ? RMAP_FILE : RMAP_ANON;
}

/** `rmap_kind_list` for the frame `phys`. */
static int rmap_list(const vma_t *r, uintptr_t phys)
{
    return rmap_kind_list(r, rss_kind(r, phys));
}

/**
 * Tell the reverse map that the entry of `dir` at `va` went from `old` to
 * `now`: the record of the frame `old` mapped goes, and one for the frame
 * `now` maps comes, which joins the page list `list` with its first record,
 * or none with -1. Called where the entry changes, under the lock that
 * keeps it, before the old frame's reference is dropped.
 */
static void rmap_entry(page_dir_t *dir, uintptr_t va, pte_t old, pte_t now, int list)
{
    uintptr_t was = rmap_frame(old), is = rmap_frame(now);

    if (was == is) {
        return;
    }
    if (was) {
        rmap_remove(dir, va, was);
    }
    if (is && list >= 0) {
        rmap_add(dir, va, is, list);
    }
}

/* What `take_file_entry` takes. */
#define TAKE_CLEAN  0 /* `paging_take_clean`'s */
#define TAKE_DISK   1 /* `paging_take_disk`'s */
#define TAKE_MEMORY 2 /* `paging_take_shmem`'s */

/**
 * Whether the entry `old` of region `r`, which maps the frame at `phys`,
 * may be taken: for TAKE_DISK, as `paging_take_disk` takes it, a page of a
 * disk file's pages in memory, in a private or a shared region, not
 * writable; for TAKE_MEMORY, a page of a file in memory, writable or not;
 * for TAKE_CLEAN, as `paging_take_clean`, a page a private region of a file
 * on a disk read, neither writable nor written. Never a private copy or a
 * region of a device.
 */
static int take_allowed(const vma_t *r, uintptr_t phys, pte_t old, int kind)
{
    if (!r->file || r->file->device || (r->prot & VM_PROT_IO) || frame_is_anon(phys)) {
        return 0;
    }
    if (kind == TAKE_MEMORY) {
        return r->file->share && filemap_in_memory(r->file);
    }
    if (old & PTE_W) {
        return 0;
    }
    if (kind == TAKE_DISK) {
        return r->file->share && !filemap_in_memory(r->file);
    }
    return !r->file->share && r->type != VM_SHARED && !(old & PTE_DIRTY);
}

/** The references of the frame at `phys` that the running thread's unmap
 * batch holds. */
static uint32_t batch_held(uintptr_t phys)
{
    const struct unmap_batch *b = current_proc ? current_proc->unmap_batch : NULL;
    uint32_t i, n = 0;

    for (i = 0; b && i < b->helds; i++) {
        n += b->held[i] == phys;
    }
    return n;
}

/**
 * Leave the flush of the entry of `dir` at `va`, which a take has just
 * cleared, and the reference of the frame at `phys` that the entry held, to
 * the running thread's unmap batch, dropping the translation on this
 * processor alone: 1, with the references left besides the batch's in
 * `*left`; 0 when the thread has no batch, it has no room or the frame is
 * no counted one, and the caller flushes and drops the reference itself.
 */
static int take_defer(const page_dir_t *dir, uintptr_t va, uintptr_t phys, uint32_t *left)
{
    struct unmap_batch *b = current_proc ? current_proc->unmap_batch : NULL;
    uintptr_t frame = phys / PAGE_SIZE;
    uint32_t refs, d;

    if (!b || b->helds == UNMAP_BATCH_HELD || frame >= _frames_number) {
        return 0;
    }
    refs = refs_word(frame); /* the entry's reference keeps it above 0 */
    if (refs == 0 || refs >= FRAME_REF_MAX) {
        return 0;
    }
    for (d = 0; d < b->spaces && b->space[d] != dir; d++) {
    }
    if (d == b->spaces) {
        if (b->spaces < UNMAP_BATCH_SPACES) {
            b->space[b->spaces++] = dir;
        } else {
            b->all = 1;
        }
    }
    if (dir == _curr_dir) {
        arch_tlb_flush_page(va);
    }
    b->held[b->helds++] = phys;
    *left = refs - batch_held(phys);
    return 1;
}

int unmap_batch_room(void)
{
    const struct unmap_batch *b = current_proc ? current_proc->unmap_batch : NULL;

    return b && b->helds + RMAP_UNMAP_MOST <= UNMAP_BATCH_HELD && b->swaps < UNMAP_BATCH_SWAP;
}

int unmap_batch_swap(uintptr_t phys, int unmapped)
{
    struct unmap_batch *b = current_proc ? current_proc->unmap_batch : NULL;

    if (!b || b->swaps == UNMAP_BATCH_SWAP) {
        return -1;
    }
    b->swap[b->swaps].phys = phys & ~(uintptr_t)(PAGE_SIZE - 1);
    b->swap[b->swaps].unmapped = unmapped;
    b->swaps++;
    return 0;
}

/** Count the entry `old`, which a take has just cleared, among those of
 * `mm` whose flush waits (`struct mm`'s `late`), and the running thread's
 * batch among those with such a flush to make, when the entry was present
 * and the thread has a batch; `emptied` says that the page was one of zeros
 * and its entry is empty now, so that a fault waits for nothing before it
 * fills it. The caller holds the page-table lock it cleared the entry
 * under. */
static void take_late(struct mm *mm, pte_t old, int emptied)
{
    struct unmap_batch *b = current_proc ? current_proc->unmap_batch : NULL;

    if (!(old & PTE_P) || !b) {
        return;
    }
    mm->late++;
    if (emptied) {
        mm->late_empty = mm->late;
    }
    if (!b->late) {
        b->late = 1;
        ref_get(&late_batches);
    }
}

void unmap_batch_flushed(struct unmap_batch *b)
{
    if (b->late) {
        b->late = 0;
        (void)ref_put(&late_batches);
    }
}

/** The body of `paging_take_clean`, `paging_take_disk` and
 * `paging_take_shmem`, by `kind`. */
static int take_file_entry(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left, int kind)
{
    page_dir_t *dir = mm->dir;
    const vma_t *r;
    uint32_t lock;
    pte_t *e;
    pte_t old;
    int rc = 0;

    va &= ~(uintptr_t)(PAGE_SIZE - 1);
    if (!dir || mm->reaped) {
        return RMAP_BUSY;
    }
    r = vm_find(&mm->vm, va);
    lock = mm_ptl_lock(mm);
    e = user_pte(dir, va);
    old = e ? *e : 0;
    if (rmap_frame(old) != phys) {
        rmap_remove(dir, va, phys); /* a record left behind: its entry names another frame */
        mm_ptl_unlock(mm, lock);
        return -1;
    }
#if MMU_HUGE
    if (mmu_user_huge(dir, va)) {
        mm_ptl_unlock(mm, lock);
        return RMAP_KEEP;
    }
#endif
    if (!r || va < r->start) {
        rc = RMAP_KEEP;
    } else if (r->prot & VM_PROT_LOCKED) {
        rc = RMAP_LOCKED;
    } else if (!take_allowed(r, phys, old, kind) || mm->notify || frame_pinned(phys)) {
        rc = RMAP_KEEP;
    }
    if (rc == 0) {
        *e = 0;
        take_late(mm, old, 0);
        rmap_entry(dir, va, old, 0, RMAP_FILE);
        rss_count(dir, rss_kind(r, phys), -pte_resident(old));
    }
    mm_ptl_unlock(mm, lock);
    if (rc != 0) {
        return rc;
    }
    if ((old & PTE_P) && take_defer(dir, va, phys, left)) {
        return 0;
    }
    if (old & PTE_P) {
        paging_flush_dir(dir, va);
    }
    *left = paging_unref_left(phys);
    return 0;
}

int paging_take_clean(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left)
{
    return take_file_entry(mm, va, phys, left, TAKE_CLEAN);
}

int paging_take_disk(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left, void *arg)
{
    (void)arg;
    return take_file_entry(mm, va, phys, left, TAKE_DISK);
}

int paging_take_shmem(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left, void *arg)
{
    (void)arg;
    return take_file_entry(mm, va, phys, left, TAKE_MEMORY);
}

/** Put `swp`, or nothing for a page of zeros, in place of the entry `*e` of
 * `dir` at `va`, whose huge page, if it lies in one, is split first, and return
 * the entry it replaced. An exchange: a store another processor makes meanwhile
 * sets the dirty bit, which tells a written page from one of zeros. The lock
 * over the page table is held. */
static pte_t swap_exchange(page_dir_t *dir, uintptr_t va, pte_t *e, pte_t swp)
{
    pte_t old, now;

#if MMU_HUGE
    huge_split(dir, va);
#else
    (void)dir;
    (void)va;
#endif
    for (;;) {
        old = *(volatile pte_t *)e;
        now = PTE_IS_ZERO(old) ? 0 : swp;
        if (arch_atomic_cmpxchg_ptr((volatile uintptr_t *)e, (uintptr_t)old, (uintptr_t)now) ==
            (uintptr_t)old) {
            return old;
        }
    }
}

int paging_swap_entry(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left, void *arg)
{
    swap_slot_t slot = *(const swap_slot_t *)arg;
    pte_t swp = swap_pte(slot);
    page_dir_t *dir = mm->dir;
    const vma_t *r;
    uint32_t lock;
    pte_t *e;
    pte_t old, now;
    int rc = 0;

    va &= ~(uintptr_t)(PAGE_SIZE - 1);
    if (!dir || mm->reaped) {
        return RMAP_BUSY;
    }
    r = vm_find(&mm->vm, va);
    lock = mm_ptl_lock(mm);
    e = user_pte(dir, va);
    old = e ? *e : 0;
    if (rmap_frame(old) != phys) {
        rmap_remove(dir, va, phys); /* a record left behind: its entry names another frame */
        mm_ptl_unlock(mm, lock);
        return -1;
    }
    if (!r || va < r->start) {
        rc = RMAP_KEEP;
    } else if (r->prot & VM_PROT_LOCKED) {
        rc = RMAP_LOCKED;
    } else if (r->type == VM_SHARED || (r->prot & VM_PROT_IO) || rss_kind(r, phys) != MM_RSS_ANON ||
               !frame_is_anon(phys) || mm->notify || frame_pinned(phys) ||
               swap_slot_use(slot, phys) != 0) {
        rc = RMAP_KEEP;
    }
    if (rc == 0) {
        old = swap_exchange(dir, va, e, swp);
        now = PTE_IS_ZERO(old) ? 0 : swp;
        if (now == 0) {
            swap_slot_unuse(slot);
        } else {
            mm_swap_add(dir, 1);
        }
        take_late(mm, old, now == 0);
        rmap_entry(dir, va, old, 0, RMAP_ANON);
        rss_count(dir, MM_RSS_ANON, -pte_resident(old));
    }
    mm_ptl_unlock(mm, lock);
    if (rc != 0) {
        return rc;
    }
    if ((old & PTE_P) && take_defer(dir, va, phys, left)) {
        return 0;
    }
    if (old & PTE_P) {
        paging_flush_dir(dir, va);
    }
    *left = paging_unref_left(phys);
    return 0;
}

int paging_frame_anon(uintptr_t phys)
{
    return frame_is_anon(phys);
}

uint32_t paging_frame_refs(uintptr_t phys)
{
    return frame_maps(phys / PAGE_SIZE) - batch_held(phys & ~(uintptr_t)(PAGE_SIZE - 1));
}

uint32_t paging_unref_left(uintptr_t phys)
{
    return frame_unref(phys) - batch_held(phys & ~(uintptr_t)(PAGE_SIZE - 1));
}

/**
 * Give back the frame `phys` that a swap fault holds and does not map. With
 * `cached`, the frame is the swap cache's too, and goes to the writer
 * (`swap_unmapped`) while the fault's reference still keeps it: once that
 * reference goes, another processor may drop the cache's and free the
 * frame, and another reclaim may take it again. A frame that a read did not
 * put in the cache is the fault's alone, and is freed.
 */
static void swap_fault_drop(uintptr_t phys, int cached)
{
    if (cached) {
        swap_unmapped(phys);
    }
    frame_unref(phys);
}

/** Mark the fault whose page could not be read from its slot: out of memory
 * when the kernel heap had no page for the request, so that it runs again once
 * room is made (`mem_oom_fault`), and SIGBUS for every other failure. */
static void swap_read_failed(void)
{
    if (current_proc && current_proc->heap_refused != 0) {
        table_refused();
    } else if (current_proc) {
        current_proc->bus_fault = 1;
    }
}

/**
 * Bring back the page at `addr` of `mm`, whose entry is the swap entry
 * `pte`, from the swap cache or from its slot (swap.h), and map it with the
 * rights of its region, as Linux's do_swap_page. A read of the slot runs
 * with the regions' lock let go when the caller allows it (`mmap_may_drop`),
 * as Linux lets mmap_lock go across the read, and the region is found again
 * after it; a fault that finds another's read under way waits for it and
 * resolves again. The entry is replaced, and the frame marked anonymous,
 * only while the entry is still `pte` and the cache still has the frame for
 * the slot, under the page-table lock: an entry may name a slot again that
 * was freed and taken for another page meanwhile, as Linux's do_swap_page
 * looks at the folio's entry again (folio_matches_swap_entry). When no other
 * entry names the slot after this one, the frame leaves the cache
 * (`swap_take`), and a write maps it writable at once when no other
 * reference holds the frame either (`frame_maps`): an entry that shared the
 * slot, the parent's or a child's after a fork, may have mapped the cache's
 * frame before this one, and a store through this mapping would then change
 * that process's page, so Linux's do_swap_page maps a page writable only
 * when its swap entry was exclusive or the folio's count is its own
 * (mm/memory.c). Otherwise the page is mapped read-only, copy-on-write in a
 * writable region, so that a shared frame is never written. 1 when the page
 * is mapped and allows the access; -1 to resolve again: the entry or the
 * slot's frame changed, a read was waited for, or a write found the page
 * shared, whose copy the next try makes; 0 when no frame could be had, or
 * the read failed (`swap_read_failed`), as Linux answers a page it could not
 * read with VM_FAULT_SIGBUS: a page is never zeroed in its place.
 */
static int swap_fault(struct mm *mm, const vma_t *vma, uintptr_t addr, int write, pte_t pte)
{
    uintptr_t page = addr & ~(PAGE_SIZE - 1);
    swap_slot_t slot = swap_slot_of(pte);
    uintptr_t phys = 0;
    uint32_t lock, prot;
    pte_t *e;
    pte_t flags;
    int rc, major = 0, dropped, alone;

    if (slot == 0) {
        klog(KLOG_ERR, "swap", "fault: a bad swap entry 0x%lx at 0x%lx", (unsigned long)pte,
             (unsigned long)page);
        if (current_proc) {
            current_proc->bus_fault = 1;
        }
        return 0;
    }
    rc = swap_cache_get(slot, &phys);
    if (rc < 0) {
        dropped = mmap_may_drop(mm);
        if (dropped) {
            mmap_unlock(mm);
        }
        swap_wait_read(slot);
        if (dropped) {
            (void)relock(mm, 0);
        }
        return -1;
    }
    if (rc == 0) {
        phys = alloc_swapin_frame(swap_fault_group(slot));
        if (phys == 0) {
            return 0;
        }
        dropped = mmap_may_drop(mm);
        if (dropped) {
            mmap_unlock(mm);
        }
        rc = swap_read(slot, phys);
        if (dropped && relock(mm, 0) != 0) {
            swap_fault_drop(phys, rc == 0);
            return -1;
        }
        if (rc == -EEXIST || rc == -ENOENT) {
            free_frame(phys);
            return -1;
        }
        if (rc != 0) {
            free_frame(phys);
            swap_read_failed();
            return 0;
        }
        major = 1;
        vma = vm_find(&mm->vm, page);
        if (!vma) {
            swap_fault_drop(phys, 1);
            return -1;
        }
    }
    prot = vma->prot;
    lock = mm_ptl_lock(mm);
    e = user_pte(mm->dir, page);
    if (!e || *e != pte || !swap_cache_is(phys, slot)) {
        mm_ptl_unlock(mm, lock);
        swap_fault_drop(phys, 1);
        return -1;
    }
    frame_make_anon(phys);
    alone = swap_take(slot, phys) && frame_maps(phys / PAGE_SIZE) == 1;
    flags = PTE_P | PTE_U | paging_prot_bits(prot);
    if (prot & VM_PROT_WRITE) {
        flags |= alone && write ? PTE_W | PTE_DIRTY : PTE_COW;
    }
    *e = PTE_ADDR((pte_t)phys) | (entry_for(prot, flags) & (pte_t)PTE_FLAGS);
    rmap_entry(mm->dir, page, 0, *e, RMAP_ANON);
    rss_count(mm->dir, rss_kind(vma, phys), 1);
    mm_swap_add(mm->dir, -1);
    mm_ptl_unlock(mm, lock);
    fault_count(major);
    return write && !(flags & PTE_W) ? -1 : 1;
}

/**
 * Back the missing page `page` of `mm` in an anonymous region of protection
 * `prot` with a zeroed frame of its own, read-only and marked PTE_ZEROFILL
 * for a read, and count the fault. 1 when the page is mapped, -1 when
 * another fault mapped it first and this frame is given back, and 0 when no
 * frame could be had.
 */
static int anon_fault(struct mm *mm, uintptr_t page, uint32_t prot, int write)
{
    uintptr_t phys = user_frame(1, 0);
    int rc;

    if (phys == 0) {
        return 0;
    }
    (void)paging_zero_frame(phys);
    rc = install_new(mm, page, phys,
                     entry_for(prot, PTE_P | PTE_U | ((prot & VM_PROT_WRITE) ? PTE_W : 0) |
                                         (write ? 0 : PTE_ZEROFILL) | paging_prot_bits(prot)));
    if (rc != 0) {
        free_frame(phys);
        return rc > 0 ? -1 : 0;
    }
    fault_count(0);
    return 1;
}

/** Whether an access at `addr` in `vma` may be resolved: the region allows
 * it, or `force` reads a region with no access that is not a guard. */
static int access_legal(const struct mm *mm, const vma_t *vma, uintptr_t addr, int write, int force)
{
    return region_allows(mm, vma, addr, write) ||
           (force && !write && PROT_NO_ACCESS(vma->prot) && !vm_guarded(&mm->vm, addr));
}

/** Back the missing page at `addr` of the region `vma`: a device's, a
 * file's or an anonymous one. As `vm_resolve_once` returns. */
static int back_missing(struct mm *mm, const vma_t *vma, uintptr_t addr, int write)
{
    if (vma->prot & VM_PROT_IO) {
        return vma->file && vma->file->device ? device_fault(mm, vma, addr) : 0;
    }
    if (vma->file) {
        return vma->file->share ? shared_fault(mm, vma, addr, write)
                                : file_fault(mm, vma, addr, write);
    }
#if MMU_HUGE
    {
        int rc = huge_fault(mm, vma, addr, write);

        if (rc != 0) {
            return rc;
        }
    }
#endif
    return anon_fault(mm, addr & ~(PAGE_SIZE - 1), vma->prot, write);
}

/**
 * One try at `vm_resolve_in`: 1 when the page is present and allows the
 * access, 0 when the access is illegal or no frame could be had, and -1
 * when the regions or the entry changed while a lock was let go. With
 * `force`, a read of a region with no access is legal too, as Linux's
 * FOLL_FORCE reads a PROT_NONE region (mm/gup.c, check_vma_flags), and
 * its page is backed with a PROT_NONE entry (`entry_for`).
 *
 * A page that is there and allows the access needs nothing. A space whose
 * private pages a reap has freed backs no other, as Linux's MMF_UNSTABLE
 * fails the fault, so that what holds a dying process's space cannot fill
 * it again (`mem_oom_reap`). Any other needs
 * a frame, or a copy-on-write copy, so the caches give frames back first
 * when memory is short (`mem_balance`), once for the resolution, as
 * `*balanced` records: reclaim may write a file back under the file's lock,
 * which comes before the regions' lock, so a caller that may let the lock
 * go balances with it let go and resolves again, and one that cannot does
 * not balance. Each page backed or copied counts as a fault of the current
 * thread (`fault_count`).
 */
static int vm_resolve_once(struct mm *mm, uintptr_t addr, int write, uintptr_t as_limit,
                           int *balanced, int force)
{
    page_dir_t *dir = mm->dir;
    vm_space_t *vm = &mm->vm;
    vma_t *vma = vm_find(vm, addr);
    uintptr_t page = addr & ~(PAGE_SIZE - 1);
    pte_t e;
    int rc;

    if (vma && region_allows(mm, vma, addr, write) && pte_present(dir, addr) &&
        (!write || pte_writable(dir, addr))) {
        return 1;
    }
    if (mm->reaped) {
        return 0;
    }
    if (!*balanced) {
        *balanced = 1;
        if (mem_short() && mmap_may_drop(mm)) {
            (void)balance_unlocked(mm); /* a lost lock ends the caller's loop */
            return -1;
        }
    }
    if (!vma) {
        return grow_fault(mm, page, as_limit);
    }
    if (!access_legal(mm, vma, addr, write, force)) {
        return 0;
    }
    e = user_entry(dir, addr);
    if (PTE_IS_SWAP(e)) {
        return swap_fault(mm, vma, addr, write, e);
    }
    if (!PTE_MAPPED(e)) {
        return back_missing(mm, vma, addr, write);
    }
    if (!write || pte_writable(dir, addr)) {
        return 1;
    }
    if (vma->type == VM_SHARED && vma->file && vma->file->mkwrite) {
        return shared_mkwrite(mm, vma, addr);
    }
    rc = cow_fault(mm, addr);
    if (rc > 0) {
        fault_count(0);
    }
    return rc;
}

/**
 * Decide whether an access at `addr`, which need not be aligned, is legal in
 * the address space `mm` and, if so, make sure the page is backed. `write`
 * is 1 for a write, and `as_limit` is the RLIMIT_AS a grown stack is held
 * to. The caller holds `mm`'s regions' lock, to read or to write; a caller
 * that holds it to read once may find it let go and taken again on return,
 * so it keeps no region it found before.
 *
 * Outside every region the one legal access grows the stack down
 * (`vm_grow_stack`, under RLIMIT_AS). Inside one, the region's protection
 * must allow the access: a write to a read-only region and any access to a
 * PROT_NONE region are never backed. A present page is left as it is, except
 * that a write to one that is not writable goes to `cow_fault`: a page shared
 * by a fork is present, read-only and copy-on-write in a writable region, and
 * a pre-fault that answered "backed" would promise the kernel a page it
 * cannot write. A present page that is neither writable nor copy-on-write
 * then reports unresolved, since reporting it backed would fault on the same
 * instruction forever.
 *
 * A missing page is anonymous memory (heap, stack, an anonymous mapping or
 * a segment's pages past its file bytes), a page of a file, a segment's
 * or a mapping's, or a page of a device object, which the object gives
 * (`device_fault`) or, gone, answers with SIGBUS. An
 * anonymous one gets a zeroed frame, read-only in the PTE when its region
 * is, so a later write faults. One a
 * read brings in is marked PTE_ZEROFILL, and stands for Linux's base zero page
 * until a store sets its dirty bit or the kernel stores into its frame
 * (`page_private`, `cow_fault`, a pin). A file's
 * page is read into its frame, which may sleep, and when the regions
 * changed meanwhile the resolution runs again (`vm_resolve_once`), so
 * success always means a page that is present and allows the access.
 *
 * Returns 1 if the page is now mapped, 0 if the access is illegal or no
 * frame could be had or zeroed; the fault handler then signals the process,
 * and a pre-fault answers -EFAULT. `mm` is the current process's for a fault
 * and a pre-fault, and a stopped tracee's for ptrace. Within a killable
 * `paging_access`, 0 too when SIGKILL ended a take of the lock again, which
 * leaves it let go (`access_lost`).
 */
static int vm_resolve_in(struct mm *mm, uintptr_t addr, int write, uintptr_t as_limit)
{
    int rc, balanced = 0;

    do {
        rc = vm_resolve_once(mm, addr, write, as_limit, &balanced, 0);
    } while (rc < 0 && !access_lost());
    return rc < 0 ? 0 : rc;
}

/** `vm_resolve_in` for a read that `paging_access` forces: the page of a
 * region with no access is backed too (`vm_resolve_once`). */
static int vm_resolve_forced(struct mm *mm, uintptr_t addr)
{
    int rc, balanced = 0;

    do {
        rc = vm_resolve_once(mm, addr, 0, (uintptr_t)RLIM_INFINITY, &balanced, 1);
    } while (rc < 0 && !access_lost());
    return rc < 0 ? 0 : rc;
}

/** RLIMIT_MEMLOCK is the caller's, as Linux reads the current task's; a
 * caller holding CAP_IPC_LOCK has no bound. */
int mem_lock_room(unsigned long have, unsigned long pages)
{
    unsigned long limit;

    if (!current_proc || proc_capable(current_proc, CAP_IPC_LOCK)) {
        return 1;
    }
    limit = current_proc->rlim[RLIM_MEMLOCK].cur;
    if (limit == RLIM_INFINITY) {
        return 1;
    }
    limit /= PAGE_SIZE;
    return have <= limit && pages <= limit - have;
}

/** `vm_resolve_in` for the current process's address space, for a data
 * access the thread's protection keys must allow (`pkey_allows`): a copy,
 * a pre-fault or a populate. */
static int vm_resolve(uintptr_t addr, int write)
{
    struct mm *mm = current_proc->mm;

    if (!pkey_allows(mm, vm_find(&mm->vm, addr), write)) {
        return 0;
    }
    return vm_resolve_in(mm, addr, write, current_proc->rlim[RLIM_AS].cur);
}

/** Whether every page of [start, end) is present in `mm` and allows the
 * access, found with nothing that sleeps. */
static int range_ready(struct mm *mm, uintptr_t start, uintptr_t end, int write)
{
    uintptr_t page;

    for (page = start & ~(PAGE_SIZE - 1); page < end; page += PAGE_SIZE) {
        const vma_t *vma = vm_find(&mm->vm, page);

        if (!vma || !region_allows(mm, vma, page, write) || !pkey_allows(mm, vma, write) ||
            !pte_present(mm->dir, page) || (write && !pte_writable(mm->dir, page))) {
            return 0;
        }
    }
    return 1;
}

/** Let `mm`'s regions' lock go, which the caller holds once to read
 * (`mmap_may_drop`), wait for the frames a page that was
 * refused one needs (`mem_page_wait`), and take the regions' lock again
 * (`relock`): 1 when the page is to be brought in again, 0 once the wait
 * ended without the frames, or -EINTR with the lock let go. */
static int refused_unlocked(struct mm *mm)
{
    int again;

    mmap_unlock(mm);
    again = mem_page_wait();
    if (relock(mm, 0) != 0) {
        return -EINTR;
    }
    return again;
}

/** Bring in the page at `page` of `mm`, the current process's, for
 * `prefault_locked`: 1, or 0 for an access that is not allowed or a page that
 * cannot be had. One refused a frame waits for reclaim with the regions' lock
 * let go, when the caller allows it, and is resolved again, with the frames a
 * group at its memory.max has charged for it, which counts in `*refused`; with
 * `cut` it is left out instead, and -1 returned. */
static int prefault_page(struct mm *mm, uintptr_t page, int write, int cut, uint32_t *refused)
{
    int ok;

    do {
        current_proc->frame_refused = 0;
        current_proc->heap_refused = 0;
        ok = vm_resolve(page, write);
        if (!ok && current_proc->frame_refused && cut) {
            return -1;
        }
    } while (!ok && current_proc->frame_refused && !access_lost() && mmap_may_drop(mm) &&
             refused_unlocked(mm) > 0);
    if (current_proc->limit_needs != 0) {
        (*refused)++;
        mem_fault_end();
        current_proc->refused_row = 0;
    }
    return ok;
}

/* The times that a range is brought in whole while a group's memory.max refuses
 * some of its pages: once more than a range that fits needs, when another
 * thread takes a page of it. */
#define PREFAULT_PASSES 2

/** `vm_prefault_range`'s resolution of [addr, end) of `mm`, the current
 * process's, whose regions' lock the caller holds to read. A range whose
 * pages are all present and allow the access, as a copy's almost always
 * are, is answered by one check, since resolving a present page changes
 * nothing; Linux's copy_user_generic touches the range with no check at
 * all and resolves only a page that faults (arch/x86/include/asm/
 * uaccess_64.h:119-131). A page refused a frame waits for reclaim
 * (`prefault_page`), as a copy's fault waits (`fault_oom`) and Linux's
 * allocator waits in reclaim under get_user_pages; the caller answers -EFAULT
 * only once the wait ends without the frames. A range larger than what a group
 * at its memory.max has left for files is never there whole, since each page
 * takes the frame of one before it: after PREFAULT_PASSES passes over it the
 * answer is 1 all the same. With `part` the range ends at the first page but
 * its first that is refused a frame. */
static int prefault_locked(struct mm *mm, uintptr_t addr, uintptr_t end, int write, int part)
{
    uintptr_t first = addr & ~(PAGE_SIZE - 1), page;
    uint32_t refused = 0;
    int ok = 1, passes = 0;

    if (range_ready(mm, addr, end, write)) {
        return 1;
    }
    do {
        for (page = first; ok && page < end; page += PAGE_SIZE) {
            ok = prefault_page(mm, page, write, part && page != first, &refused);
            if (ok < 0) {
                end = page;
            }
        }
        passes += refused != 0;
    } while (ok && passes < PREFAULT_PASSES && !range_ready(mm, addr, end, write));
    return ok != 0;
}

/**
 * The resolution of one page may sleep, reading a file or writing a cache
 * back, with the regions' lock let go, and another thread may meanwhile
 * unmap or protect a page already brought in. So once every page is in, the
 * range is checked again with the lock held and nothing that sleeps, and
 * brought in again when a page went. A range that wraps is refused, since
 * the loop would end early and leave its tail unbacked. A kernel buffer the
 * thread opened to the checks (`user_window_open`) is present already.
 */
static int prefault_range(uintptr_t addr, uintptr_t len, int write, int part)
{
    uintptr_t end = addr + len;
    struct mm *mm;
    int ok;

    if (!current_proc || current_proc->mm == NULL) {
        return 0;
    }
    if (len == 0 || proc_window_covers(current_proc, addr, len)) {
        return 1;
    }
    if (end < addr) {
        return 0;
    }
    mm = current_proc->mm;
    mmap_read_lock(mm);
    ok = prefault_locked(mm, addr, end, write, part);
    mmap_unlock(mm);
    return ok;
}

int vm_prefault_range(uintptr_t addr, uintptr_t len, int write)
{
    return prefault_range(addr, len, write, 0);
}

int vm_prefault_part(uintptr_t addr, uintptr_t len, int write)
{
    return prefault_range(addr, len, write, 1);
}

void paging_zap_note(struct mm *mm)
{
    uint32_t lock = mm_ptl_lock(mm);

    mm->zaps++;
    mm_ptl_unlock(mm, lock);
}

/** Begin to bring in one page for a system call that waits for memory as it
 * returns: the marks of the call's earlier refusals go to `*was`, so that
 * those `bring_end` finds are this page's. */
static void bring_begin(struct call_marks *was)
{
    call_marks_keep(was);
    refusals_forget();
}

/**
 * End what `bring_begin` began, with `rc` the page's 0 or -errno, and return
 * it: -ENOMEM in place of -EIO when the page was refused memory
 * (`frame_refused`), as Linux's get_user_pages tells VM_FAULT_OOM from an
 * address it may not reach. The call is then marked CALL_PAGE, by which it
 * waits for reclaim and runs again (`syscall_refused_again`), or keeps the mark
 * of a table that found no frame; a refusal that marked nothing, as a file's
 * own, marks it as such a one (`mem_no_frame`). After any other result the
 * marks of `*was` are back.
 */
static int bring_end(const struct call_marks *was, int rc)
{
    if (rc == -EIO && current_proc && current_proc->frame_refused) {
        if (!current_proc->call_refused) {
            mem_no_frame(1);
        } else if (current_proc->call_refused == CALL_REFUSED) {
            current_proc->call_refused = CALL_PAGE;
        }
        rc = -ENOMEM;
    }
    if (rc != -ENOMEM) {
        call_marks_put(was);
    }
    return rc;
}

/**
 * A region that is private and writable has its pages brought in for a write,
 * which gives each its own frame now, as Linux's populate breaks the sharing
 * of copy-on-write pages; any other for a read, so that a shared page is not
 * made dirty for nothing. A region with no access, device memory or
 * memfd_secret's is passed over, as Linux's populate passes over a VM_IO
 * region and one its get_user_pages refuses, and a guard page stops the
 * populate with -EFAULT, as Linux's get_user_pages fails on one. A pending
 * SIGKILL stops it with -EINTR, as Linux's get_user_pages looks for a fatal
 * signal before each page: a victim of the OOM killer, whom the reserve refuses
 * nothing, would otherwise fill the rest of its mapping from it. Each
 * page brought in counts as a fault (`fault_count`), as Linux counts its
 * populate's. The regions' lock is taken to read, as Linux's __mm_populate
 * takes it after the change that asked for the pages has let it go
 * (mm/gup.c), and each page's region is found again, since the lock may
 * go around a page's fill.
 */
int vm_populate(uintptr_t start, uintptr_t end, uintptr_t *at)
{
    struct call_marks was;
    struct mm *mm;
    uintptr_t page;
    int rc = 0;

    if (!current_proc || !current_proc->mm) {
        return -EIO;
    }
    mm = current_proc->mm;
    mmap_read_lock(mm);
    for (page = start & ~(PAGE_SIZE - 1); page < end; page += PAGE_SIZE) {
        const vma_t *vma = vm_find(&mm->vm, page);
        int write;

        if (!vma || !(vma->prot & VM_PROT_READ) || (vma->prot & (VM_PROT_IO | VM_PROT_SECRET))) {
            continue;
        }
        if (vm_guarded(&mm->vm, page)) {
            rc = -EFAULT;
            break;
        }
        if (access_sigkill()) {
            rc = -EINTR;
            break;
        }
        write = (vma->prot & VM_PROT_WRITE) && vma->type != VM_SHARED;
        bring_begin(&was);
        rc = bring_end(&was, vm_resolve(page, write) ? 0 : -EIO);
        if (rc != 0) {
            break;
        }
    }
    mmap_unlock(mm);
    *at = page;
    return rc;
}

/** Whether a read pin may take the page at `page` of the region `vma` of
 * `mm`: always in a region mapped with PROT_READ, and in one without it
 * (VM_PROT_NOREAD) only a page present and not the zero page, as Linux's
 * get_user_pages_fast takes such a page from its entry, and never with
 * `slow`, as the slow path and a remote pin refuse a region without
 * VM_READ. */
static int pin_read_allows(struct mm *mm, const vma_t *vma, uintptr_t page, int slow)
{
    pte_t e;

    if (VM_READABLE(vma->prot)) {
        return 1;
    }
    if (slow) {
        return 0;
    }
    e = user_entry(mm->dir, page);
    return (e & PTE_P) && !PTE_IS_ZERO(e);
}

/** Whether the region allows the access of a pin with `flags`, PIN_WRITE
 * for a write, and with PIN_IO device memory; a region of memfd_secret and
 * the vDSO's data page never do, as Linux's get_user_pages refuses both,
 * and a read of a region mapped without PROT_READ needs its page there
 * already, and is refused with PIN_SLOW (`pin_read_allows`). */
static int pin_allows(struct mm *mm, uintptr_t page, uint32_t flags)
{
    const vma_t *vma = vm_find(&mm->vm, page);
    int write = (flags & PIN_WRITE) != 0;

    return vma && ((flags & PIN_IO) || !(vma->prot & VM_PROT_IO)) &&
           !(vma->prot & (VM_PROT_SECRET | VM_PROT_VVAR)) && region_allows(mm, vma, page, write) &&
           (write || pin_read_allows(mm, vma, page, (flags & PIN_SLOW) != 0)) &&
           pkey_allows(mm, vma, write);
}

int paging_pin_allows(struct mm *mm, uintptr_t addr, int write)
{
    return pin_allows(mm, addr & ~(uintptr_t)(PAGE_SIZE - 1), write ? PIN_WRITE : 0u);
}

/** Resolve a pin's page, preserving the caller's pending SIGBUS detail. */
static int pin_resolve(struct mm *mm, uintptr_t page, int write, uintptr_t as_limit)
{
    int saved = current_proc ? current_proc->bus_fault : 0;
    int resolved, bus;

    if (current_proc) {
        current_proc->bus_fault = 0;
    }
    resolved = vm_resolve_in(mm, page, write, as_limit);
    bus = current_proc ? current_proc->bus_fault : 0;
    if (current_proc) {
        current_proc->bus_fault = saved;
    }
    return resolved ? 0 : (bus ? -EFAULT : -ENOMEM);
}

/**
 * Whether the frame of the present entry `pte` of the region `vma` is the
 * page a store through another mapping of it, a device's or the kernel's,
 * may reach: any page of a shared region, and of a private one a page that
 * is this address space's alone, neither copy-on-write nor marked as zeros
 * (`page_private`). The caller holds the page-table lock when it acts on the
 * answer.
 */
static int entry_own(const vma_t *vma, pte_t pte)
{
    return vma->type == VM_SHARED ||
           (!(pte & (PTE_COW | PTE_ZEROFILL)) && ((pte & PTE_W) || frame_own(vma, PTE_ADDR(pte))));
}

/**
 * Pin the present page of `mm` at `page` as `flags` ask, into `*frame`, which
 * has the frame an earlier look pinned there, or 0. A private page shared
 * with another address space, by a fork or as a file's page, is first given
 * a frame of its own with its rights (`page_private`), so that a later write
 * by the process reaches the frame the device has, as Linux unshares a page
 * it pins. The entry is read and its frame pinned in one hold of the
 * page-table lock: reclaim takes a page under that lock and leaves a pinned
 * one (`paging_swap_entry`, `take_file_entry`), so the pin has the page the
 * process has, as Linux's follow_page_pte takes its pin under the lock
 * (mm/gup.c). A frame pinned before that the entry no longer names is let
 * go. A device page, which PIN_IO allows, is kept without a pin. Nothing
 * sleeps. 0; -EAGAIN when the page has gone, or a store may no longer reach
 * it, and it is to be resolved again; -EFAULT for a page the region or the
 * pin refuses, or -ENOMEM.
 */
static int pin_page(struct mm *mm, uintptr_t page, uint32_t flags, uintptr_t *frame)
{
    const vma_t *vma = vm_find(&mm->vm, page);
    uintptr_t had = *frame, phys;
    uint32_t lock;
    pte_t e;
    int rc = 0, io;

    if (!pin_allows(mm, page, flags)) {
        return -EFAULT;
    }
    io = (vma->prot & VM_PROT_IO) != 0;
    if (!io) {
        paging_entry_clear(mm, page, PTE_ZEROFILL);
        e = user_entry(mm->dir, page);
        if (PTE_MAPPED(e) && !entry_own(vma, e)) {
            rc = page_private(mm, page, (vma->prot & VM_PROT_WRITE) != 0);
            if (rc != 0) {
                return rc;
            }
        }
    }
    lock = mm_ptl_lock(mm);
    e = user_entry(mm->dir, page);
    phys = PTE_ADDR(e);
    if (!PTE_MAPPED(e) || ((flags & PIN_WRITE) && !(e & PTE_W)) || (!io && !entry_own(vma, e))) {
        rc = -EAGAIN;
    } else if (io && !paging_frame_is_device(phys)) {
        rc = -EFAULT;
    } else if (phys != had && !io && frame_pin(phys) != 0) {
        rc = -ENOMEM;
    } else {
        *frame = phys;
    }
    mm_ptl_unlock(mm, lock);
    if (rc == 0 && had != 0 && had != phys) {
        frame_unpin(had);
    }
    return rc;
}

/**
 * Each page is brought in as a fault would, which may sleep, and once every
 * page has been, each is pinned with nothing that sleeps (`pin_page`), so
 * that a change of the regions made while a fill had let their lock go is
 * seen. A page that reclaim took in between is brought in again while the
 * others keep their pins, so that each round leaves less to do however short
 * memory is, and a round that finds every page pinned ends the work. With
 * PIN_IO in `flags`, device pages outside the allocator are kept without
 * pins; `ram_pages` counts only the RAM frames that were pinned. The caller
 * holds `mm`'s regions' lock to read, once, so that a page's fill may let it
 * go; no fault can change a pinned page afterwards, since each is writable
 * or of its own frame.
 */
static int pin_range(struct mm *mm, uintptr_t start, uintptr_t end, uint32_t flags,
                     uintptr_t *frames, uint32_t *ram_pages)
{
    uintptr_t as_limit = current_proc ? current_proc->rlim[RLIM_AS].cur : RLIM_INFINITY;
    uintptr_t page;
    uint32_t i, n = 0, ram = 0;
    int again, rc = 0;

    for (page = start; page < end; page += PAGE_SIZE) {
        frames[n++] = 0;
    }
    do {
        again = 0;
        for (i = 0; i < n && rc == 0; i++) {
            page = start + (uintptr_t)i * PAGE_SIZE;
            if (!pin_allows(mm, page, flags)) {
                rc = -EFAULT;
                break;
            }
            rc = pin_resolve(mm, page, (flags & PIN_WRITE) != 0, as_limit);
            if (rc != 0 && !pin_allows(mm, page, flags)) {
                rc = -EFAULT;
            }
        }
        for (i = 0; i < n && rc == 0; i++) {
            rc = pin_page(mm, start + (uintptr_t)i * PAGE_SIZE, flags, &frames[i]);
            if (rc == -EAGAIN) {
                again = 1;
                rc = 0;
            }
        }
    } while (again && rc == 0);
    for (i = 0; i < n; i++) {
        if (rc != 0 && frames[i] != 0) {
            frame_unpin(frames[i]); /* which leaves a device page alone */
        }
        ram += !paging_frame_is_device(frames[i]);
    }
    *ram_pages = ram;
    return rc;
}

int paging_pin_range(struct mm *mm, uintptr_t start, uintptr_t end, uint32_t flags,
                     uintptr_t *frames)
{
    uint32_t ram;

    return pin_range(mm, start, end, flags & ~PIN_IO, frames, &ram);
}

int paging_dma_range(struct mm *mm, uintptr_t start, uintptr_t end, uint32_t flags,
                     uintptr_t *frames, uint32_t *ram_pages)
{
    return pin_range(mm, start, end, PIN_IO | flags, frames, ram_pages);
}

/*
 * The hold of a change of a present user entry made by a holder of the
 * regions' lock to read, a fault or a pin, whom no other such holder is
 * kept from (`page_change_begin`).
 */
struct page_change {
    int counted;    /* whether it counts itself under way (`mmn_change_begin`) */
    uint32_t flags; /* the page-table lock's saved flags */
};

/**
 * Begin the second phase of a change of the present entry of `mm` at
 * `page`, by a holder of the regions' lock to read: the ranges registered
 * on the space are told of `event` first, unless it is 0, and then the
 * page-table lock is taken, as Linux's wp_page_copy calls
 * mmu_notifier_invalidate_range_start before it takes that lock
 * (mm/memory.c:3384-3390). A change that gives the page a new frame (`event`
 * set) and that a range meets counts itself under way from before the notice
 * to the end (`mmn_change_begin`), so that a driver that reads the entry
 * meanwhile maps nothing. 0; or -1, with nothing held, when a range was
 * registered over the page after the look that found none, and the change is
 * made again.
 */
static int page_change_begin(struct mm *mm, struct page_change *c, int event, uintptr_t page)
{
    int ranges = 0;

    if (mm->notify) {
        c->flags = mm_ptl_lock(mm);
        ranges = mmn_meets(mm, page, page + PAGE_SIZE);
        mm_ptl_unlock(mm, c->flags);
    }
    c->counted = ranges && event;
    if (c->counted) {
        mmn_change_begin(mm);
        mmn_notify(mm, event, page, page + PAGE_SIZE);
    }
    c->flags = mm_ptl_lock(mm);
    if (!ranges && mmn_meets(mm, page, page + PAGE_SIZE)) {
        mm_ptl_unlock(mm, c->flags);
        return -1;
    }
    return 0;
}

/** End what `page_change_begin` began. */
static void page_change_end(struct mm *mm, const struct page_change *c)
{
    mm_ptl_unlock(mm, c->flags);
    if (c->counted) {
        mmn_change_end(mm);
    }
}

/**
 * Take a reference of the caller's own on the frame of the entry `e` of
 * `mm`, the source of a copy made with no lock but the regions', as Linux's
 * wp_page_copy holds the old folio across its copy (mm/memory.c:3737): the
 * entry is read again under the page-table lock, and the reference is
 * taken only while it is still `pte`. Until then the entry's own mapping
 * reference keeps the frame: a fault or a pin changes the entry only under
 * the lock, and a zap drops the reference only after its shootdown, which
 * this processor, running `mm` with interrupts off, answers only once the
 * lock is let go. Another thread may install its copy and drop that
 * reference, and the process that shares the frame unmap it, while the copy
 * is made; the caller's reference keeps the frame meanwhile, and the caller
 * drops it (`frame_unref`) on every path, after the copy is made or given
 * up. A queued copy keeps it through revalidation. 1 when the
 * reference is held; 0 when the frame has no room for one more, and no
 * copy can be made; -1 when the entry changed, and the page is resolved
 * again.
 */
static int cow_source_get(struct mm *mm, pte_t *e, pte_t pte)
{
    uint32_t flags = mm_ptl_lock(mm);
    int rc = -1;

    if (*(volatile pte_t *)e == pte) {
        rc = frame_get(PTE_ADDR(pte));
    }
    mm_ptl_unlock(mm, flags);
    return rc;
}

/* A prepared COW copy. The caller holds the regions' lock, owns new_phys,
 * and waits for its result under ptl. The old mapping's reference belongs
 * to the caller once its entry has been replaced and flushed. */
struct cow_copy {
    struct cow_copy *next;
    uintptr_t addr, new_phys;
    pte_t *entry;
    pte_t old;
    const vma_t *region;
    int kind;
    int result; /* 0 queued, 1 installed and flushed, -1 retry */
};

/**
 * Map a prepared copy under the page-table lock, read-only and
 * copy-on-write still, and update its reverse map and resident count. The
 * caller flushes the old translation next, then lets the page be stored to
 * (`cow_allow`), and only then lets the lock go and drops the old mapping's
 * reference. Were the copy writable before the flush, a thread that has no
 * translation of the page could store to it with no fault, while another
 * went on reading the page it replaced after it was told of the store.
 * Linux's wp_page_copy clears the entry and flushes it before it sets the
 * new one for the same reason; here the page stays present and may be read,
 * and until the flush no store of the process reaches either page.
 */
static void cow_install(page_dir_t *dir, struct cow_copy *c)
{
    *c->entry = (pte_t)c->new_phys | PTE_P | PTE_U | PTE_COW | (c->old & (PTE_NOEXEC | PTE_PKEY));
    rmap_entry(dir, c->addr, c->old, *c->entry, RMAP_ANON);
    rss_change(dir, c->kind, pte_resident(c->old), rss_kind(c->region, c->new_phys));
}

/** Let the copy that `cow_install` mapped be stored to, once no processor
 * has a translation of the page it replaced, under the same hold of the
 * page-table lock. A processor that has read the copy meanwhile faults at
 * its store and finds the page writable, so nothing is flushed. */
static void cow_allow(const struct cow_copy *c)
{
    *c->entry = (*c->entry & ~(pte_t)PTE_COW) | PTE_W;
}

static int cow_copy_batch(struct mm *mm, struct cow_copy *copy);

/** Whether an ordinary fault in this space can queue its prepared copy.
 * A registered notifier needs the notice path, and a caller working on
 * another space completes its own change. */
static int cow_batchable(struct mm *mm)
{
    return !mm->notify && current_proc && current_proc->mm == mm && smp_cpu_count() > 1;
}

#if MMU_HUGE
/**
 * Make the copy-on-write huge page of `mm` over `addr` writable in place
 * when this space alone holds each of its frames, as Linux's
 * do_huge_pmd_wp_page reuses a folio its mapping holds alone, so that a
 * write after the child of a fork has gone splits nothing. The huge zero
 * page is never reused. 1 when the page is writable after, or 0.
 */
static int huge_reuse(struct mm *mm, uintptr_t addr)
{
    page_dir_t *dir = mm->dir;
    pte_t leaf = mmu_user_huge(dir, addr);
    const vma_t *r = vm_find(&mm->vm, addr);
    long change[MM_RSS_KINDS] = {0, 0, 0};
    pte_t *table;
    uintptr_t base;
    uint32_t lock, i;
    int ok = 0;

    if (!leaf || (leaf & (PTE_COW | PTE_ZEROFILL)) != PTE_COW) {
        return 0;
    }
    lock = mm_ptl_lock(mm);
    leaf = mmu_user_huge(dir, addr);
    table = mmu_user_table(dir, addr, 0);
    base = PTE_ADDR(leaf);
    if (leaf && table && (leaf & (PTE_COW | PTE_ZEROFILL)) == PTE_COW) {
        for (i = 0; i < HUGE_PAGES && frame_own(r, base + (uintptr_t)i * PAGE_SIZE); i++) {
        }
        ok = i == HUGE_PAGES;
    }
    if (ok) {
        for (i = 0; i < HUGE_PAGES; i++) {
            uintptr_t phys = base + (uintptr_t)i * PAGE_SIZE;

            change[rss_kind(r, phys)]--;
            frame_make_anon(phys);
            change[rss_kind(r, phys)]++;
            table[i] = (table[i] & ~(pte_t)(PTE_COW | PTE_ZEROFILL)) | PTE_W;
        }
        mmu_user_huge_change(dir, addr, PTE_COW | PTE_ZEROFILL, PTE_W);
    }
    mm_resident_add(dir, change); /* under the lock, as `rss_change` */
    mm_ptl_unlock(mm, lock);
    return ok;
}
#endif

/**
 * Resolve a write to the present copy-on-write (PTE_COW) page at `addr` of
 * `mm`. When this address space holds the frame's last mapping, the page is
 * made writable in place and loses its mark, whatever pins the frame has, and
 * no processor's translation is dropped: one that still has the page read-only
 * faults at its next store, which itself drops the translation (Intel SDM
 * volume 3, 4.10.4.1), and finds the entry writable, as Linux's `wp_page_reuse`
 * leaves it (mm/memory.c; `ptep_set_access_flags`, arch/x86/mm/pgtable.c).
 * Otherwise a writable copy of its own takes the page's place, the ranges
 * registered on the page are told (MMN_COW), and the shared frame's reference
 * is dropped. A huge page over the page is made writable whole when this space
 * alone holds its frames (`huge_reuse`), and is split otherwise. The copy is
 * made first, with no lock but the regions' and with a reference on the shared
 * frame (`cow_source_get`), and the entry is read again under the page-table
 * lock and replaced only while it is the one copied (`page_change_begin`,
 * `cow_copy_batch`). The copy may be stored to only once every processor has
 * dropped the page it replaces, under the same hold of the lock (`cow_install`,
 * `cow_allow`). A copy queued for `cow_copy_batch` retains its source reference
 * through the entry's revalidation, so the allocator cannot reuse its frame
 * while the copy waits. The caller balanced memory before it looked at the
 * page, so nothing here sleeps. Every caller found the page present. Returns 1
 * if it resolved the page; -1 when the entry changed meanwhile and the
 * resolution runs again: another thread's fault on the page made it writable
 * after this one found it read-only, which the faults of one address space may
 * do at once, each under its regions' lock held to read, or a zap made it
 * absent, which `paging_zap_where` may do while its caller holds that lock to
 * read, as Linux's handle_pte_fault leaves an entry that is no longer the one
 * it read and calls do_wp_page only for one present and not writable
 * (mm/memory.c:5799-5805); and 0 if the page is not copy-on-write or no frame
 * could be had or copied for it.
 */
static int cow_fault(struct mm *mm, uintptr_t addr)
{
    page_dir_t *dir = mm->dir;
    pte_t *e = user_pte(dir, addr);
    const vma_t *r = vm_find(&mm->vm, addr);
    struct page_change c;
    struct cow_copy copy;
    pte_t pte;
    uintptr_t old_phys;
    uintptr_t new_phys = 0;
    int rc = 1, kind;

#if MMU_HUGE
    if (huge_reuse(mm, addr)) {
        return 1;
    }
    huge_split_mm(mm, addr);
#endif
    addr &= ~(uintptr_t)(PAGE_SIZE - 1);
    pte = e ? *e : 0;
    if (!(pte & PTE_P) || (pte & PTE_W)) {
        return -1;
    }
    if (!(pte & PTE_COW)) {
        return 0;
    }
    old_phys = PTE_ADDR(pte);
    kind = rss_kind(r, old_phys);         /* before the frame is marked */
    (void)swap_cache_exclusive(old_phys); /* its reference, when its slot is no entry's */
    if (!frame_own(r, old_phys)) {
        rc = cow_source_get(mm, e, pte);
        if (rc <= 0) {
            return rc;
        }
        new_phys = user_frame(1, 0);
        if (new_phys == 0) {
            frame_unref(old_phys);
            return 0;
        }
        rc = paging_copy_frame(new_phys, old_phys);
        if (rc != 0) {
            frame_unref(old_phys);
            free_frame(new_phys);
            return 0;
        }
        rc = 1;
        copy.addr = addr;
        copy.new_phys = new_phys;
        copy.entry = e;
        copy.old = pte;
        copy.region = r;
        copy.kind = kind;
    }
    if (new_phys && cow_batchable(mm)) {
        rc = cow_copy_batch(mm, &copy);
    } else if (page_change_begin(mm, &c, new_phys ? MMN_COW : 0, addr) != 0) {
        rc = -1;
    } else {
#if MMU_HUGE
        huge_split(dir, addr); /* a huge fault may have mapped it since */
#endif
        if (*(volatile pte_t *)e != pte) { /* another fault may have changed it */
            rc = -1;
        } else if (!new_phys) {
            frame_make_anon(old_phys);
            *e = (pte & ~(pte_t)(PTE_COW | PTE_ZEROFILL)) | PTE_W;
        } else {
            cow_install(dir, &copy);
            paging_flush_dir(dir, addr);
            cow_allow(&copy);
        }
        if (rc > 0 && !new_phys && pte_resident(pte)) {
            rss_change(dir, kind, pte_resident(pte), rss_kind(r, old_phys));
        }
        page_change_end(mm, &c);
    }
    if (new_phys) {
        frame_unref(old_phys); /* the copy's source reference */
        if (rc < 0) {
            free_frame(new_phys);
        } else {
            frame_unref(old_phys); /* the replaced mapping's reference */
        }
    }
    return rc;
}

/**
 * Give the present page at `addr` of `mm` a frame of its own, as a
 * copy-on-write fault would, but keeping its rights: a store the kernel then
 * makes through its own mapping of the frame changes this address space alone.
 * A copy-on-write page of a region that is `writable` takes the copy-on-write
 * path, which also makes it writable, as its region is. A page already writable
 * is this space's alone and is used as it is, whatever references its frame
 * has, as Linux's can_follow_write_pte takes a writable entry: two spaces share
 * a page read-only, so another reference is a holder's, such as io_uring's
 * across a read into the page, and a copy would lose what other threads store
 * meanwhile and leave the holder with the old frame. Any other page another
 * address space shares, the text a fork left in both or a copy-on-write page of
 * a region mprotect made read-only since, gets a copy with the same rights,
 * read-only still, and one this space alone holds is used as it is; either way
 * the frame is this space's alone after, and the page loses its copy-on-write
 * mark. The entry is replaced in two phases, as `cow_fault` replaces it, with a
 * reference on the shared frame across the copy (`cow_source_get`), and the
 * change is made again when the entry changed meanwhile. The caller balanced
 * memory first, so nothing here sleeps. 0; -EAGAIN when the page is not
 * present, and the caller resolves it again, since reclaim may have taken it
 * from under a caller that saw it; or -ENOMEM when no frame could be had or
 * copied.
 */
static int page_private(struct mm *mm, uintptr_t addr, int writable)
{
    page_dir_t *dir = mm->dir;
    vma_t *r = vm_find(&mm->vm, addr);
    struct page_change c;
    uintptr_t old_phys, new_phys;
    pte_t *e;
    pte_t pte;
    int rc, kind;

    if (r) {
        r->vacant = 0; /* a store by force may come where none is allowed */
    }
    addr &= ~(uintptr_t)(PAGE_SIZE - 1);
#if MMU_HUGE
    huge_split_mm(mm, addr);
#endif
    for (;;) {
        e = user_pte(dir, addr);
        pte = user_entry(dir, addr);
        if (!e || !PTE_MAPPED(pte)) {
            return -EAGAIN;
        }
        if ((pte & PTE_COW) && writable) {
            rc = cow_fault(mm, addr);
            if (rc < 0) {
                continue;
            }
            return rc ? 0 : -ENOMEM;
        }
        old_phys = PTE_ADDR(pte);
        new_phys = old_phys;
        kind = rss_kind(r, old_phys); /* before the frame is marked */
        (void)swap_cache_exclusive(old_phys);
        if (!(pte & PTE_W) && !frame_own(r, old_phys)) {
            rc = cow_source_get(mm, e, pte);
            if (rc < 0) {
                continue;
            }
            if (rc == 0) {
                return -ENOMEM;
            }
            new_phys = alloc_user_frame();
            if (new_phys == 0) {
                frame_unref(old_phys);
                return -ENOMEM;
            }
            rc = paging_copy_frame(new_phys, old_phys);
            frame_unref(old_phys);
            if (rc != 0) {
                free_frame(new_phys);
                return -ENOMEM;
            }
        }
        if (page_change_begin(mm, &c, new_phys != old_phys ? MMN_COW : 0, addr) == 0) {
#if MMU_HUGE
            huge_split(dir, addr); /* a huge fault may have mapped it since */
#endif
            if (*e == pte) {
                frame_make_anon(new_phys);
                *e = (pte_t)new_phys | (pte & PTE_FLAGS & ~(pte_t)(PTE_COW | PTE_ZEROFILL));
                rmap_entry(dir, addr, pte, *e, RMAP_ANON);
                paging_flush_dir(dir, addr);
                if (new_phys != old_phys || pte_resident(pte)) {
                    rss_change(dir, kind, pte_resident(pte), rss_kind(r, new_phys));
                }
                page_change_end(mm, &c);
                if (new_phys != old_phys) {
                    frame_unref(old_phys);
                }
                return 0;
            }
            page_change_end(mm, &c);
        }
        if (new_phys != old_phys) {
            free_frame(new_phys);
        }
    }
}

void paging_entry_clear(struct mm *mm, uintptr_t addr, pte_t bits)
{
    uint32_t flags = mm_ptl_lock(mm);
    pte_t *e = user_pte(mm->dir, addr);

    if (e && PTE_MAPPED(*e) && (*e & bits)) {
#if MMU_HUGE
        huge_split(mm->dir, addr);
#endif
        *e &= ~bits;
    }
    mm_ptl_unlock(mm, flags);
}

/** `access_page` for the device region `vma`, whose page tables may not
 * reach its bytes: through its object's `access`, as Linux's
 * __access_remote_vm calls the region's, with the file held across it,
 * since it may sleep. 0, -ENOMEM, or -EIO for any other refusal. */
static int access_device(const vma_t *vma, uintptr_t addr, uint8_t *p, uint32_t len, int write)
{
    struct vm_file *f = vma->file;
    int rc;

    vm_file_get(f);
    rc = vm_device_access(f, ((uint64_t)vma->pgoff << PAGE_SHIFT) + (uint64_t)(addr - vma->start),
                          p, len, write);
    vm_file_put(f);
    return rc == 0 ? 0 : (rc == -ENOMEM ? -ENOMEM : -EIO);
}

/**
 * Prepare a kernel store to `vma` at `addr`: copy a private page or mark
 * the shared file's held frame. 1 permits the store, 0 refuses it, and -1
 * asks the caller to resolve again after a change across the callback, or
 * when reclaim took the page. Called with the regions' read lock, which a
 * callback may let go.
 */
static int access_write(struct mm *mm, const vma_t *vma, uintptr_t addr)
{
    int rc;

    if (vma->type != VM_SHARED) {
        rc = page_private(mm, addr, (vma->prot & VM_PROT_WRITE) != 0);
        return rc == 0 ? 1 : rc == -EAGAIN ? -1 : 0;
    }
    if (!(vma->prot & VM_PROT_WRITE)) {
        return 0;
    }
    return vma->file && vma->file->mkwrite ? shared_mkwrite(mm, vma, addr) : 1;
}

/** Whether `paging_access` refuses the page at `addr` of the region `vma`,
 * NULL for none, with -EIO: memfd_secret's, the vDSO's data, a guard, or a
 * region with no access unless `force`. */
static int access_refused(const struct mm *mm, const vma_t *vma, uintptr_t addr, int force)
{
    return vma == NULL || (!force && PROT_NO_ACCESS(vma->prot)) ||
           (vma->prot & (VM_PROT_SECRET | VM_PROT_VVAR)) || vm_guarded(&mm->vm, addr);
}

/**
 * Hold the frame of the present page at `addr` of `mm`, in the region `vma`,
 * in `*phys` across a copy through a mapping of the kernel's own, which the
 * regions' lock held to read does not keep from reclaim: the entry is read
 * and the frame held in one hold of the page-table lock, under which
 * reclaim takes a page. A read takes a reference (`cow_source_get`): the
 * page may go meanwhile, and its frame keeps the bytes it had. A `write`
 * takes a pin, which keeps the page in its entry (`paging_swap_entry`,
 * `take_file_entry`): beside a reference alone the page could be written to
 * swap before the store, and the frame then dropped with the store in it. A
 * write-back of a file that meets the pin writes the page again
 * (`dshare_write_word`), as Linux's ptrace marks the page dirty after its
 * store (set_page_dirty_lock in __access_remote_vm). 0, for the caller to
 * let go with `access_drop`; -EAGAIN when the page has gone, or the store
 * may no longer reach it (`access_write`), and it is to be resolved again;
 * or -ENOMEM when the frame has no room for one more hold.
 */
static int access_hold(struct mm *mm, const vma_t *vma, uintptr_t addr, int write, uintptr_t *phys)
{
    uint32_t lock = mm_ptl_lock(mm);
    pte_t e = user_entry(mm->dir, addr);
    int rc = 0;

    *phys = PTE_ADDR(e);
    if (!PTE_MAPPED(e) || (write && (!entry_own(vma, e) || (vma->type == VM_SHARED && vma->file &&
                                                            vma->file->mkwrite && !(e & PTE_W))))) {
        rc = -EAGAIN;
    } else if (!paging_frame_is_device(*phys) &&
               !frame_hold(*phys / PAGE_SIZE, write ? FRAME_PIN_BIAS : 1u)) {
        rc = -ENOMEM;
    }
    mm_ptl_unlock(mm, lock);
    return rc;
}

/** Let go of what `access_hold` took, which leaves a frame the allocator
 * does not count alone. */
static void access_drop(uintptr_t phys, int write)
{
    if (write) {
        frame_unpin(phys);
    } else {
        frame_unref(phys);
    }
}

/** Copy `len` bytes between `p` and the present page at `addr` of `mm`, in
 * the region `vma`, into the page when `write`. 0; -EAGAIN when the page is
 * to be resolved again (`access_hold`); or -ENOMEM when no temporary mapping
 * was free. */
static int access_copy(struct mm *mm, const vma_t *vma, uintptr_t addr, uint8_t *p, uint32_t len,
                       int write)
{
    uintptr_t phys;
    uint8_t *map;
    int rc = access_hold(mm, vma, addr, write, &phys);

    if (rc != 0) {
        return rc;
    }
    map = kmap_temp(phys);
    if (!map) {
        rc = -ENOMEM;
    } else {
        if (write) {
            k_memcpy(map + (addr & (PAGE_SIZE - 1)), p, len);
        } else {
            k_memcpy(p, map + (addr & (PAGE_SIZE - 1)), len);
        }
        kunmap_temp(map);
    }
    access_drop(phys, write);
    return rc;
}

/** Bring in the missing page at `addr` of `mm`, in the region `vma`, for a
 * read, by force in a region with no access (`vm_resolve_forced`). The
 * regions' lock may be let go and taken again. 0; -EIO when the page cannot
 * be had; or -EINTR, with the lock let go, when SIGKILL ended a take of it
 * (`access_lost`). */
static int access_bring(struct mm *mm, const vma_t *vma, uintptr_t addr)
{
    int rc = PROT_NO_ACCESS(vma->prot) ? vm_resolve_forced(mm, addr)
                                       : vm_resolve_in(mm, addr, 0, (uintptr_t)RLIM_INFINITY);

    if (access_lost()) {
        return -EINTR;
    }
    return rc ? 0 : -EIO;
}

/** One page's part of `paging_access`: `len` bytes at `addr`, within one page,
 * to or from `p`, a write when `flags` has PAGING_ACCESS_WRITE; 0, -EIO or
 * -ENOMEM as `paging_access` says. A device region's bytes go through
 * `access_device`, and a region of memfd_secret and the vDSO's data page are
 * -EIO, as Linux's get_user_pages refuses both. A region with no access is
 * -EIO unless `flags` has PAGING_ACCESS_FORCE: then a read of a page of
 * private anonymous memory that has none, in memory or in swap, gives zeros,
 * as Linux's zero page does, and any other page is backed with a PROT_NONE
 * entry (`vm_resolve_forced`). The resolution and, for a write, the balance
 * of memory before a copy, made once, may sleep with `mm`'s regions' lock let
 * go, so the region is looked up again after them, and must still allow some
 * access, or with the force any. A page that reclaim takes at any moment
 * before the copy holds its frame is resolved again. A shared file's frame is
 * held and validated by `mkwrite` before every kernel store, even when the
 * entry already allows writes, so writeback includes the copied bytes. -EINTR
 * when SIGKILL ended a take of the lock again within a killable access, which
 * left the lock let go (`access_lost`). */
static int access_page(struct mm *mm, uintptr_t addr, uint8_t *p, uint32_t len, int flags)
{
    const vma_t *vma;
    int write = (flags & PAGING_ACCESS_WRITE) != 0;
    int force = (flags & PAGING_ACCESS_FORCE) != 0;
    int rc, balanced = 0;

retry:
    vma = vm_find(&mm->vm, addr);
    if (addr < USER_ADDR_MIN || addr >= USER_ADDR_MAX || access_refused(mm, vma, addr, force)) {
        return -EIO;
    }
    if (vm_device_object(vma->file)) {
        return access_device(vma, addr, p, len, write);
    }
    if (vma->prot & VM_PROT_IO) {
        return -EIO;
    }
    if (!pte_present(mm->dir, addr)) {
        if (PROT_NO_ACCESS(vma->prot) && !write && !vma->file &&
            !paging_user_backed(mm->dir, addr)) {
            k_memset(p, 0, len);
            return 0;
        }
        rc = access_bring(mm, vma, addr);
        if (rc != 0) {
            return rc;
        }
    }
    if (write && !balanced && mem_short() && mmap_may_drop(mm)) {
        balanced = 1;
        if (balance_unlocked(mm) != 0) {
            return -EINTR;
        }
    }
    vma = vm_find(&mm->vm, addr);
    if (access_refused(mm, vma, addr, force) || (vma->prot & VM_PROT_IO)) {
        return -EIO;
    }
    if (write) {
        rc = access_write(mm, vma, addr);
        if (access_lost()) {
            return -EINTR;
        }
        if (rc < 0) {
            goto retry;
        }
        if (rc == 0) {
            return -EIO;
        }
        vma = vm_find(&mm->vm, addr);
        if (!vma) {
            goto retry;
        }
    }
    rc = access_copy(mm, vma, addr, p, len, write);
    if (rc == -EAGAIN) {
        goto retry;
    }
    return rc;
}

int paging_access(struct mm *mm, uintptr_t addr, void *buf, uint32_t len, int flags)
{
    int killable = (flags & PAGING_ACCESS_KILLABLE) != 0 && current_proc;
    struct mm *outer = current_proc ? current_proc->access_mm : NULL;
    struct call_marks was;
    uint8_t *p = buf;
    int rc = 0, lost = 0;

    if (!killable) {
        mmap_read_lock(mm);
    } else if (mmap_read_lock_killable(mm) != 0) {
        return -EINTR;
    } else {
        current_proc->access_mm = mm;
        current_proc->access_killed = 0;
    }
    while (len > 0 && rc == 0) {
        uint32_t chunk = PAGE_SIZE - (addr & (PAGE_SIZE - 1));

        if (chunk > len) {
            chunk = len;
        }
        if (killable && access_sigkill()) {
            rc = -EINTR;
            break;
        }
        bring_begin(&was);
        rc = bring_end(&was, access_page(mm, addr, p, chunk, flags));
        addr += chunk;
        p += chunk;
        len -= chunk;
    }
    if (killable) {
        lost = current_proc->access_killed != 0;
        current_proc->access_mm = outer;
        current_proc->access_killed = 0;
    }
    if (!lost) {
        mmap_unlock(mm);
    }
    mm_reap();
    return rc;
}

/** Whether the fault `p` at the user address `addr` is an instruction fetch
 * outside every region that may be executed, which no resolution makes
 * legal: the page may be present and readable, and would then be fetched
 * from again for ever. */
static int fetch_refused(uintptr_t addr, const isr_params_t *p)
{
    const vma_t *vma;

    if (!FAULT_EXEC(p)) {
        return 0;
    }
    vma = vm_find(&current_proc->mm->vm, addr);
    return !vma || !(vma->prot & VM_PROT_EXEC);
}

/**
 * The protection key that refuses the current thread's user fault `params`
 * at `addr`, a `write` or a read, or -1 when none does: the key of the
 * region that holds the address, when the error code says a key refused the
 * access or the thread's PKRU refuses it to the region, as Linux's
 * access_error asks before the region's own protection. An instruction
 * fetch is never refused by a key.
 */
static int fault_key(const isr_params_t *params, uintptr_t addr, int write)
{
    const vma_t *vma;

    if (FAULT_EXEC(params) || !fpu_pkeys()) {
        return -1;
    }
    vma = vm_find(&current_proc->mm->vm, addr);
    if (!vma || (!FAULT_PK(params) && pkey_allows(current_proc->mm, vma, write))) {
        return -1;
    }
    return (int)VM_PROT_KEY(vma->prot);
}

/**
 * Signal the current process for its user fault `params` at `addr` that no
 * resolution made legal, a `write` or a read: with `bus`, SIGBUS with
 * BUS_ADRERR, for a page its object or its file could not give; with a `key` of
 * 0 or more, which refused it, SIGSEGV with SEGV_PKUERR and the key in
 * `si_pkey`; else SIGSEGV, SEGV_ACCERR when `mapped`, a region that is no guard
 * holding the address, and SEGV_MAPERR when none does or a guard does, as Linux
 * answers a guard's fault. Each is forced as Linux forces it, and the death is
 * logged only when no handler and no tracer will see a SIGSEGV.
 */
static void fault_signal(const isr_params_t *params, uintptr_t addr, int write, int bus, int key,
                         int mapped)
{
    struct k_siginfo info;
    int signo = bus ? SIGBUS : SIGSEGV;

    k_memset(&info, 0, sizeof(info));
    if (bus) {
        info.code = BUS_ADRERR;
    } else if (key >= 0) {
        info.code = SEGV_PKUERR;
        info.pkey = (uint32_t)key;
    } else {
        info.code = mapped ? SEGV_ACCERR : SEGV_MAPERR;
    }
    info.addr = addr;
    current_proc->trap_nr = PAGE_FAULT_VECTOR;
    current_proc->trap_err = (uint32_t)params->error_code;
    current_proc->trap_addr = addr;
    signal_force(signo, &info);
    if (!bus && current_proc->sigacts[SIGSEGV].handler == KSIG_DFL &&
        !(current_proc->ptrace & PT_TRACED)) {
        klog(KLOG_WARN, "vm", "fault: killing pid %d: bad %s at 0x%lx (err 0x%x)",
             current_proc->pid, write ? "write" : "read", (unsigned long)addr,
             (uint32_t)params->error_code);
    }
}

#ifdef FRAME_FP
/* How many callers a kernel fault's record names. */
#define FAULT_CALLERS 16

/**
 * Log the return addresses of the kernel frames that led to a fault in
 * kernel mode, by the frame-pointer chain from `fp`, so that a fault in a
 * shared helper such as k_strlen names its callers. Only links that climb
 * the running thread's kernel stack are followed, so a broken chain ends
 * the record and never faults again.
 */
static void fault_callers(uintptr_t fp)
{
    uintptr_t top, bottom;
    int depth;

    if (!current_proc || current_proc->kernel_stack < KERNEL_STACK_SIZE) {
        return;
    }
    top = current_proc->kernel_stack;
    bottom = top - KERNEL_STACK_SIZE;
    for (depth = 0; depth < FAULT_CALLERS; depth++) {
        const uintptr_t *frame = (const uintptr_t *)fp;

        if (fp < bottom || fp > top - 2 * sizeof(uintptr_t) || fp % sizeof(uintptr_t) != 0) {
            return;
        }
        klog(KLOG_CRIT, "vm", "fault: called from 0x%lX", (unsigned long)frame[1]);
        if (frame[0] <= fp) {
            return;
        }
        fp = frame[0];
    }
}
#endif

/**
 * Write the fault's note for the panic's report (`k_panic_note_fault`).
 * Called only just before a `k_panic`: the note is never cleared, so one
 * written on a path that returns would be reported under a later panic
 * that has nothing to do with it. Linux likewise prints a page fault only
 * on the path that dies (arch/x86/mm/fault.c:641-718, `show_fault_oops`
 * at 705).
 */
static void note_fault(const isr_params_t *params, uintptr_t fault_address)
{
    k_panic_note_fault("page fault", (uintptr_t)FRAME_PC(params), (long)params->error_code);
    k_panic_note_address(fault_address);
}

/**
 * Resolve the fault at the user address `addr` of the current process under
 * its regions' lock, held to read, with interrupts on when the faulting code
 * had them on, as Linux's do_user_addr_fault enables them before it takes
 * mmap_lock (arch/x86/mm/fault.c:1359); a program's fault comes with them
 * on already, and they are left alone. Sets `*key` to the protection key
 * that refused the access, or -1, and, when it returns 0, `*mapped` to
 * whether a region other than a guard holds the address, both for the
 * signal. Returns 1 when the page is backed and allows the access.
 */
static int fault_resolve(isr_params_t *params, uintptr_t addr, int write, int *key, int *mapped)
{
    struct mm *mm = current_proc->mm;
    struct mm *access = current_proc->access_mm;
    uint32_t was_in_call = current_proc->in_syscall;
    int raised = FRAME_IRQ_ON(params) && !kirq_enabled();
    const vma_t *vma;
    int resolved;

    current_proc->access_mm = NULL; /* a fault takes no lock killably */
    current_proc->frame_refused = 0;
    current_proc->heap_refused = 0;
    current_proc->bus_fault = 0;
    current_proc->fault_retry = 0;
    if (FRAME_IRQ_ON(params)) {
        current_proc->in_syscall = 1;
    }
    if (raised) {
        arch_irq_enable(); /* the address is read; a nested fault cannot lose it */
    }
    mmap_read_lock(mm);
    *key = fault_key(params, addr, write);
    resolved = *key < 0 && !fetch_refused(addr, params) &&
               vm_resolve_in(mm, addr, write, current_proc->rlim[RLIM_AS].cur);
    if (!resolved) {
        vma = vm_find(&mm->vm, addr);
        *mapped = vma && !vm_guarded(&mm->vm, addr);
    }
    mmap_unlock(mm);
    mm_reap();
    if (raised) {
        arch_irq_disable();
    }
    current_proc->in_syscall = was_in_call;
    current_proc->access_mm = access;
    return resolved;
}

/** Run the OOM retry after a refused fault has released its region lock.
 * Use the interrupted code's interrupt state, as fault_resolve does. Returns 1
 * when the fault is to be resolved again at once (`mem_oom_fault`). */
static int fault_oom(isr_params_t *params)
{
    uint32_t was_in_call = current_proc->in_syscall;
    int raised = FRAME_IRQ_ON(params) && !kirq_enabled();
    int again;

    current_proc->in_syscall = 1;
    if (raised) {
        arch_irq_enable();
    }
    again = mem_oom_fault();
    if (raised) {
        arch_irq_disable();
    }
    current_proc->in_syscall = was_in_call;
    return again;
}

/** A sum of the registers in the frame `params` that a program or the kernel's
 * copies count and point with, the instruction's address and the program's
 * stack pointer among them, by which `user_fault_done` knows an instruction
 * that has not ended since its last fault. */
static uint32_t frame_sum(const isr_params_t *params)
{
    const uint32_t *w = (const uint32_t *)params;
    uint32_t sum = (uint32_t)FRAME_PC(params), i;

    for (i = 0; i < offsetof(isr_params_t, vector) / sizeof(*w); i++) {
        sum = sum * 31u + w[i];
    }
    return FAULT_USER(params) ? sum * 31u + (uint32_t)FRAME_SP(params) : sum;
}

/**
 * Resolve a fault at `addr`, a user address of the current process, which has
 * an address space (`fault_resolve`, whose `key` and `mapped` these are).
 * Returns 1 when nothing more is to be done: the page is mapped and the
 * instruction runs again, an access refused a frame, a user's or a sleepable
 * kernel copy's, is to run again after OOM reclaim (`fault_oom`), or a user's
 * fault is to run again after its signals (`fault_retry`), or a fault in the
 * kernel's own access to user memory resumes at the access's fixup, which ends
 * it (`arch_user_fixup`); 0 when the fault goes on to be ended. While the
 * thread's `user_nofault` is set, such an access ends at once, with nothing
 * resolved and no lock taken, since it may run under a spinlock, as Linux's
 * kernel faults with page faults disabled do (arch/x86/mm/fault.c:1270-1273).
 *
 * A fault that a group's memory.max refused is resolved again here once the
 * group has made room, with the frames charged for it, as Linux charges again
 * within the fault (try_charge_memcg): run again, the instruction would first
 * fault on its own page, when reclaim took that, and the room would go to it.
 *
 * An instruction needs all its pages at once, its text and what it reads and
 * writes, and in a group that has fewer left for files it never ends: each
 * page that comes from the disk takes the frame of another. Its faults find the
 * same registers each time, so such refusals are counted in `refused_row`, by
 * which `mem_oom_fault` ends the row. Linux has no such count, and a runaway
 * that is down to the pages of its own program reads them for seconds there.
 */
static int user_fault_done(isr_params_t *params, uintptr_t addr, int write, int *key, int *mapped)
{
    int user = FAULT_USER(params), done;
    int waits = user || (FRAME_IRQ_ON(params) && current_proc->irq_depth == 0);
    uint32_t call_heap = current_proc->heap_refused; /* the call's that this may interrupt */

    if (!user && current_proc->user_nofault) {
        return arch_user_fixup(params);
    }
    if (current_proc->refused_row != 0) {
        if (current_proc->refused_regs == frame_sum(params)) {
            current_proc->reads_alone = 1;
        } else {
            current_proc->refused_row = 0;
        }
    }
    do {
        done = fault_resolve(params, addr, write, key, mapped);
    } while (!done && waits && current_proc->frame_refused && fault_oom(params));
    current_proc->heap_refused = call_heap;
    if (current_proc->reads_alone != 0) {
        current_proc->refused_regs = frame_sum(params);
        mem_fault_end();
    }
    if (done) {
        return 1;
    }
    if (user) {
        return current_proc->fault_retry != 0 || current_proc->frame_refused != 0;
    }
    if (waits && current_proc->frame_refused && !current_proc->tg->exiting &&
        !current_proc->mm->oom_victim) {
        return 1;
    }
    return arch_user_fixup(params);
}

/**
 * Resolve a page fault, or end what caused it.
 *
 * Tried in order. A fault while the panic reads the running process or
 * walks its stack never gets here: the router panics for it before it
 * takes a lock (`panic_if_reading` in isr.c). Any fault at a
 * user-space address of a live user process goes to `vm_resolve_in`, but
 * an instruction fetch
 * from a region without
 * execute (`fetch_refused`) and a data access that the thread's protection
 * keys refuse (`fault_key`), which no resolution makes legal and which is
 * SIGSEGV with SEGV_PKUERR and the key; the test is of the address and not
 * of the processor's mode, so that a kernel touch of a user page not yet
 * backed resolves too. A write to a page shared by a fork reaches `cow_fault`
 * through it, and only once the region's protection allows the write: a
 * region mprotect made read-only keeps its copy-on-write pages read-only. A
 * supervisor fault inside the page-cache window is filled by `pc_fault`,
 * whose polled read is safe with interrupts off; a fault past the backed
 * size, or one the fill cannot serve, panics. The window is a kernel-only
 * mapping, so a user-mode fault there, which would fault again on the
 * supervisor-only page the fill maps, is not filled and falls through to
 * the segfault.
 *
 * A user fault in a device region whose object has no page there now
 * (`device_fault`) is SIGBUS with BUS_ADRERR and the address, forced as
 * the SIGSEGV below is, as Linux answers a driver's VM_FAULT_SIGBUS; so is
 * one of a file mapping whose page lies past the file's end or could not be
 * read (`file_fault`, `share_failed`).
 * A legal user access that needs a frame goes to `mem_oom_fault`. The
 * faulting instruction retries after reclaim or while another process
 * releases its space. A faulting victim takes SIGKILL on the way out.
 * A SIGSEGV handler that returned would fault again. Any other user fault
 * is SIGSEGV with the address, SEGV_ACCERR when a region holds it and
 * SEGV_MAPERR when none does, forced as Linux forces it: a handler runs and
 * the faulting instruction runs again after it returns, and a tracer takes
 * the stop; the death is logged only when no handler and no tracer will see
 * the signal.
 *
 * Every panic here, the page-cache window's among them, follows the fault's
 * note for the report (`note_fault`), written just before it, so that no
 * path that returns leaves a note behind. A kernel-mode fault at a user
 * address that no resolution serves, in an access of the usercopy helpers
 * (usercopy.s), resumes at the access's fixup, which ends it, as Linux's
 * kernel faults end at an exception table's entry
 * (`kernelmode_fixup_or_oops`, arch/x86/mm/fault.c:721-728). What is left
 * panics: only those accesses may touch user memory that is not known to
 * stay present, so another kernel-mode fault here, or one with no user
 * context, is a kernel bug. One in the guard page below the running thread's
 * kernel stack is that stack running out, and the panic says so. Most
 * overruns do not reach this handler: the fault's own frame would be pushed
 * into the same guard, and the processor raises a double fault instead
 * (`isr_double_fault`).
 */
static void page_fault(isr_params_t *params, uintptr_t fault_address)
{
    int write, user_mode, have_user_proc, in_user_range, pid, key = -1;
    int mapped = 0;

    write = FAULT_WRITE(params);
    user_mode = FAULT_USER(params);
    have_user_proc = (current_proc != NULL && current_proc->mm != NULL);
    in_user_range = (fault_address >= USER_ADDR_MIN && fault_address < USER_ADDR_MAX);

    if (have_user_proc && in_user_range &&
        user_fault_done(params, fault_address, write, &key, &mapped)) {
        return;
    }

    if (!user_mode && fault_address >= PCWIN_BASE &&
        fault_address < PCWIN_BASE + pc_window_size()) {
        if (!current_proc) {
            note_fault(params, fault_address);
            k_panic("pagecache: window fault with no current process");
        }
        if (pc_fault(fault_address, write)) {
            return;
        }
        note_fault(params, fault_address);
        k_panic("pagecache: unrecoverable disk fault");
    }

    if (user_mode && have_user_proc) {
        fault_signal(params, fault_address, write, in_user_range && current_proc->bus_fault,
                     in_user_range ? key : -1, mapped);
        return;
    }

    note_fault(params, fault_address);
    pid = kstack_overrun_pid(fault_address);
    if (pid >= 0) {
        klog(KLOG_CRIT, "vm",
             "fault: in kernel mode at 0x%lX (err 0x%X), pc 0x%lX: "
             "pid %d ran past the end of its kernel stack",
             (unsigned long)fault_address, (uint32_t)params->error_code,
             (unsigned long)FRAME_PC(params), pid);
#ifdef FRAME_FP
        fault_callers((uintptr_t)FRAME_FP(params));
#endif
        k_panic("page fault: a kernel stack ran out");
    }

    klog(KLOG_CRIT, "vm", "fault: in kernel mode at 0x%lX (err 0x%X), pc 0x%lX",
         (unsigned long)fault_address, (uint32_t)params->error_code,
         (unsigned long)FRAME_PC(params));
#ifdef FRAME_FP
    fault_callers((uintptr_t)FRAME_FP(params));
#endif

    k_panic("Unrecoverable error: page fault while in kernel mode.");
}

/**
 * Read the fault's address and handle the fault (`page_fault`), with
 * interrupts on for a fault from user mode, as Linux's `do_user_addr_fault`
 * turns them on (arch/x86/mm/fault.c), since its fill may sleep on a file's
 * locks. The address is read first, before an interrupt's own fault could
 * change it. Meanwhile the tick leaves its switch for the fault's end
 * (`in_fault`), as it does in a system call, since kernel code is switched
 * away from only where it sleeps or gives way; the end takes it, as the
 * dispatcher does at a call's.
 */
static void _page_fault_handler(isr_params_t *params)
{
    uintptr_t fault_address = arch_fault_address();

    if (!FAULT_USER(params) || !current_proc) {
        page_fault(params, fault_address);
        return;
    }
    current_proc->in_fault = 1;
    arch_irq_enable();
    page_fault(params, fault_address);
    arch_irq_disable();
    current_proc->in_fault = 0;
    sched_take_preempt();
}

uintptr_t map_mmio(uintptr_t phys_addr, size_t size)
{
    return map_mmio_typed(phys_addr, size, PTE_NOCACHE);
}

/** The bit of page `i` of the MMIO region in `_mmio_used`. `mmio_lock` is
 * held. */
static int mmio_bit(uintptr_t i)
{
    return (_mmio_used[i / 32u] >> (i % 32u)) & 1u;
}

/** Mark the `count` pages of the MMIO region from page `i` used, or free
 * when `used` is 0. `mmio_lock` is held. */
static void mmio_mark(uintptr_t i, uintptr_t count, int used)
{
    for (; count > 0; i++, count--) {
        if (used) {
            _mmio_used[i / 32u] |= 1u << (i % 32u);
        } else {
            _mmio_used[i / 32u] &= ~(1u << (i % 32u));
        }
    }
}

/**
 * The first page of the lowest free run of `count` pages of the MMIO region
 * whose index is `phase` modulo `align`, or MMIO_PAGES when there is none.
 * The region has 32768 pages, so a first fit over the bit map is cheap.
 * `mmio_lock` is held.
 */
static uintptr_t mmio_find(uintptr_t count, uintptr_t align, uintptr_t phase)
{
    uintptr_t i, n;

    for (i = phase; i + count <= MMIO_PAGES; i += align) {
        for (n = 0; n < count && !mmio_bit(i + n); n++) {
        }
        if (n == count) {
            return i;
        }
    }
    return MMIO_PAGES;
}

#if KVA_MMIO_LARGE
/** Whether the span of MMU_TABLE_SPAN at `va`, a window's kernel address,
 * and `phys` behind it can be one large page within [lo, hi). */
static int mmio_span_large(uintptr_t va, uint64_t phys, uintptr_t lo, uintptr_t hi)
{
    return (va & (MMU_TABLE_SPAN - 1)) == 0 && (phys & (MMU_TABLE_SPAN - 1)) == 0 && va >= lo &&
           hi - va >= MMU_TABLE_SPAN;
}
#endif

/** Map the window of `pages` pages at the region's page `first` to the
 * device memory at `phys`, page-aligned, with the entry flags `flags`:
 * each aligned span with a large page where the architecture has them, the
 * rest a page at a time. `mmio_lock` is held. */
static void mmio_fill(uintptr_t first, uintptr_t pages, uint64_t phys, pte_t flags)
{
    uintptr_t lo = KVA_MMIO + first * PAGE_SIZE;
    uintptr_t hi = lo + pages * PAGE_SIZE;
    uintptr_t va = lo;

    while (va < hi) {
#if KVA_MMIO_LARGE
        uintptr_t slot = (va - KVA_MMIO) / MMU_TABLE_SPAN;

        if (mmio_span_large(va, phys, lo, hi) &&
            mmu_kernel_large(va, (phys_addr_t)phys, flags, &_mmio_tables[slot]) == 0) {
            _mmio_large[slot / 32u] |= 1u << (slot % 32u);
            arch_tlb_flush_page(va);
            va += MMU_TABLE_SPAN;
            phys += MMU_TABLE_SPAN;
            continue;
        }
#endif
        *kernel_pte(va) = (pte_t)phys | flags;
        va += PAGE_SIZE;
        phys += PAGE_SIZE;
    }
}

/**
 * The MMIO region's page tables exist from the boot (`mmu_init`) and every
 * directory shares them, so a mapping made here at any time is seen by
 * every process. A bit for each page of the region says it is taken, so a
 * window `mmio_unmap` frees is used again. `mmio_lock` covers the search,
 * the marks and the entries, so two processors never take one run.
 *
 * The page count is rounded up by division and not by adding a page less
 * one: a region reaching the top of the address space would wrap that sum to
 * a few bytes, count no pages, map nothing and still return an address.
 */
uintptr_t mmio_map(uint64_t phys, size_t size, pte_t cache)
{
    uint64_t start_page = phys & ~(uint64_t)(PAGE_SIZE - 1);
    uint64_t end_addr = phys + size;
    uint64_t span;
    uintptr_t pages, first, align = 1, phase = 0;
    uint32_t flags;

    if (size == 0 || end_addr < phys || end_addr > MMIO_PHYS_TOP) {
        klog(KLOG_ERR, "vm", "map_mmio: bad region 0x%x%08x, %zu bytes", (uint32_t)(phys >> 32),
             (uint32_t)phys, size);
        return 0;
    }
    span = end_addr - start_page;
    if (span / PAGE_SIZE + ((span % PAGE_SIZE) ? 1u : 0u) > MMIO_PAGES) {
        klog(KLOG_ERR, "vm", "map_mmio: 0x%x%08x, %zu bytes, is larger than the MMIO region",
             (uint32_t)(phys >> 32), (uint32_t)phys, size);
        return 0;
    }
    pages = (uintptr_t)(span / PAGE_SIZE + ((span % PAGE_SIZE) ? 1u : 0u));
#if KVA_MMIO_LARGE
    if (span >= MMU_TABLE_SPAN) {
        align = MMU_TABLE_SPAN / PAGE_SIZE;
        phase = (uintptr_t)((start_page / PAGE_SIZE) % align);
    }
#endif
    flags = spin_lock_irqsave(&mmio_lock);
    first = mmio_find(pages, align, phase);
#if KVA_MMIO_LARGE
    if (first >= MMIO_PAGES && align > 1) {
        first = mmio_find(pages, 1, 0); /* any run, in 4 KiB pages */
    }
#endif
    if (first >= MMIO_PAGES) {
        spin_unlock_irqrestore(&mmio_lock, flags);
        klog(KLOG_ERR, "vm", "map_mmio: no run of %lu pages free in the MMIO region",
             (unsigned long)pages);
        return 0;
    }
    mmio_mark(first, pages, 1);
    mmio_fill(first, pages, start_page, PTE_P | PTE_W | PTE_NOEXEC | cache);

    /* Every translation the processor cached goes. */
    arch_space_load(arch_space_root());
    smp_kernel_mapping_changed();
    spin_unlock_irqrestore(&mmio_lock, flags);

    return KVA_MMIO + first * PAGE_SIZE + (uintptr_t)(phys - start_page);
}

uintptr_t mmio_map_frames(const uintptr_t *frames, uintptr_t count, pte_t cache)
{
    uintptr_t first, i, va;
    uint32_t flags;

    if (count == 0 || count > MMIO_PAGES) {
        klog(KLOG_ERR, "vm", "map_mmio: bad list of %lu frames", (unsigned long)count);
        return 0;
    }
    flags = spin_lock_irqsave(&mmio_lock);
    first = mmio_find(count, 1, 0);
    if (first >= MMIO_PAGES) {
        spin_unlock_irqrestore(&mmio_lock, flags);
        klog(KLOG_ERR, "vm", "map_mmio: no run of %lu pages free in the MMIO region",
             (unsigned long)count);
        return 0;
    }
    mmio_mark(first, count, 1);
    va = KVA_MMIO + first * PAGE_SIZE;
    for (i = 0; i < count; i++) {
        *kernel_pte(va + i * PAGE_SIZE) =
            (pte_t)(frames[i] & ~(uintptr_t)(PAGE_SIZE - 1)) | PTE_P | PTE_W | PTE_NOEXEC | cache;
    }
    arch_space_load(arch_space_root());
    smp_kernel_mapping_changed();
    spin_unlock_irqrestore(&mmio_lock, flags);
    return va;
}

void mmio_unmap(uintptr_t va, size_t size)
{
    uintptr_t lo = va & ~(uintptr_t)(PAGE_SIZE - 1);
    uintptr_t hi = va + size;
    uint32_t flags;

    if (size == 0 || lo < KVA_MMIO || hi < va || hi > KVA_MMIO + KVA_MMIO_SIZE) {
        return;
    }
    hi = (hi + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1); /* the region's end is aligned */
    flags = spin_lock_irqsave(&mmio_lock);
    mmio_mark((lo - KVA_MMIO) / PAGE_SIZE, (hi - lo) / PAGE_SIZE, 0);
    for (va = lo; va < hi;) {
#if KVA_MMIO_LARGE
        uintptr_t slot = (va - KVA_MMIO) / MMU_TABLE_SPAN;

        if (_mmio_large[slot / 32u] & (1u << (slot % 32u))) {
            _mmio_large[slot / 32u] &= ~(1u << (slot % 32u));
            mmu_kernel_unlarge(va, _mmio_tables[slot]);
            arch_tlb_flush_page(va);
            va += MMU_TABLE_SPAN;
            continue;
        }
#endif
        *kernel_pte(va) = 0;
        arch_tlb_flush_page(va);
        va += PAGE_SIZE;
    }
    smp_kernel_mapping_changed();
    spin_unlock_irqrestore(&mmio_lock, flags);
}

size_t mmio_page_size(uintptr_t va)
{
    size_t size;
    uint32_t flags;
    pte_t *e;

    if (va < KVA_MMIO || va - KVA_MMIO >= KVA_MMIO_SIZE) {
        return 0;
    }
    flags = spin_lock_irqsave(&mmio_lock);
#if KVA_MMIO_LARGE
    {
        uintptr_t slot = (va - KVA_MMIO) / MMU_TABLE_SPAN;

        if (_mmio_large[slot / 32u] & (1u << (slot % 32u))) {
            spin_unlock_irqrestore(&mmio_lock, flags);
            return MMU_TABLE_SPAN;
        }
    }
#endif
    e = kernel_pte(va);
    size = e && (*e & PTE_P) ? PAGE_SIZE : 0;
    spin_unlock_irqrestore(&mmio_lock, flags);
    return size;
}

void mmio_usage(size_t *used, size_t *largest)
{
    uintptr_t i, run = 0, best = 0, taken = 0;
    uint32_t flags = spin_lock_irqsave(&mmio_lock);

    for (i = 0; i < MMIO_PAGES; i++) {
        if (mmio_bit(i)) {
            taken++;
            run = 0;
        } else if (++run > best) {
            best = run;
        }
    }
    spin_unlock_irqrestore(&mmio_lock, flags);
    *used = taken * PAGE_SIZE;
    *largest = best * PAGE_SIZE;
}

uintptr_t map_mmio_typed(uintptr_t phys_addr, size_t size, pte_t cache)
{
    return mmio_map((uint64_t)phys_addr, size, cache);
}

#ifdef ARCH_DIRECT_MAP_ALL
/** The direct map reaches every frame: a temporary mapping is the frame's
 * address there, which changes no entry, so no processor has a translation
 * to drop. */
void *kmap_temp(uintptr_t phys)
{
    return phys_to_virt(phys);
}

void *kmap_hold(uintptr_t phys)
{
    return phys_to_virt(phys);
}

void kunmap_temp(void *va)
{
    (void)va;
}

void *kmap_cpu(uintptr_t phys, uint32_t *flags)
{
    *flags = kirq_save();
    return phys_to_virt(phys);
}

void kunmap_cpu(void *va, uint32_t flags)
{
    (void)va;
    kirq_restore(flags);
}

void paging_temp_split(unsigned int cpus)
{
    (void)cpus;
}
#else
void paging_temp_split(unsigned int cpus)
{
    uint32_t flags = kirq_save();
    uint32_t p;

    _temp_pool_count = cpus < 1u ? 1u : cpus > TEMP_POOLS_MAX ? TEMP_POOLS_MAX : cpus;
    _temp_pool_size = (TEMP_POOL_SLOTS / _temp_pool_count) & ~31u;
    for (p = 0; p < _temp_pool_count; p++) {
        struct temp_pool *pool = &_temp_pools[p];

        pool->first = p * _temp_pool_size;
        pool->end = p + 1u == _temp_pool_count ? TEMP_POOL_SLOTS : pool->first + _temp_pool_size;
        pool->next = pool->first;
    }
    kirq_restore(flags);
}

/** The pool that has `slot`. */
static struct temp_pool *temp_pool_of(uint32_t slot)
{
    uint32_t p = slot / _temp_pool_size;

    return &_temp_pools[p < _temp_pool_count ? p : _temp_pool_count - 1u];
}

/**
 * The first slot of `pool` from its `next` that is neither held nor stale and
 * is one of `these` of its word, or `KVA_TEMP_SLOTS` when there is none. The
 * pool's lock is held.
 */
static uint32_t temp_find(struct temp_pool *pool, uint32_t these)
{
    uint32_t n = pool->end - pool->first;
    uint32_t i;

    for (i = 0; i < n; i++) {
        uint32_t slot = pool->first + (pool->next - pool->first + i) % n;
        uint32_t bit = 1u << (slot % 32);

        if ((these & bit) && !((_temp_slots[slot / 32] | _temp_stale[slot / 32]) & bit)) {
            pool->next = slot + 1u < pool->end ? slot + 1u : pool->first;
            return slot;
        }
    }
    return KVA_TEMP_SLOTS;
}

/** Whether a slot of `pool` that is one of `these` of its word is stale, so
 * that a sweep would free it. The pool's lock is held. */
static int temp_has_stale(const struct temp_pool *pool, uint32_t these)
{
    uint32_t w;

    for (w = pool->first / 32; w < pool->end / 32; w++) {
        if (_temp_stale[w] & these) {
            return 1;
        }
    }
    return 0;
}

/**
 * Unmap every stale slot of `pool` and drop every processor's translations
 * before returning (`smp_kernel_mapping_changed`): one change of kernel
 * mappings for all the slots of the pool given back since its last sweep,
 * where unmapping each as it was given back would be one change for each.
 * The pool's lock is held.
 */
static void temp_sweep(const struct temp_pool *pool)
{
    uint32_t w, slot;

    for (w = pool->first / 32; w < pool->end / 32; w++) {
        for (slot = w * 32; _temp_stale[w] != 0 && slot < w * 32 + 32; slot++) {
            if (_temp_stale[w] & (1u << (slot % 32))) {
                *kernel_pte(KVA_TEMP + slot * PAGE_SIZE) = 0;
                _temp_stale[w] &= ~(1u << (slot % 32));
            }
        }
    }
    arch_space_load(arch_space_root());
    smp_kernel_mapping_changed();
}

/**
 * Map the frame at `phys` at a slot that is one of `these` of its word, or
 * return 0 when each of them is held. It is taken from this processor's pool,
 * sweeping it when nothing in it is free, and then from each other pool in
 * turn the same way, so that one processor may hold every slot of the region.
 * The new entry's translation is dropped on this processor, since a sweep by
 * another processor, or of another's pool, left this one's translations of the
 * slot in place. The others need nothing: a sweep drops every processor's
 * translations before it returns, so none has one of a slot taken after it.
 */
static void *temp_map(uintptr_t phys, uint32_t these)
{
    uint32_t home = arch_cpu_id() % _temp_pool_count;
    uint32_t slot = KVA_TEMP_SLOTS;
    uint32_t i, flags;
    uintptr_t va;

    for (i = 0; i < _temp_pool_count && slot == KVA_TEMP_SLOTS; i++) {
        struct temp_pool *pool = &_temp_pools[(home + i) % _temp_pool_count];

        flags = spin_lock_irqsave(&pool->lock);
        slot = temp_find(pool, these);
        if (slot == KVA_TEMP_SLOTS && temp_has_stale(pool, these)) {
            temp_sweep(pool);
            slot = temp_find(pool, these);
        }
        if (slot != KVA_TEMP_SLOTS) {
            _temp_slots[slot / 32] |= 1u << (slot % 32);
            *kernel_pte(KVA_TEMP + slot * PAGE_SIZE) =
                (pte_t)(phys & ~(PAGE_SIZE - 1)) | PTE_P | PTE_W;
        }
        spin_unlock_irqrestore(&pool->lock, flags);
    }
    if (slot == KVA_TEMP_SLOTS) {
        return 0;
    }
    va = KVA_TEMP + slot * PAGE_SIZE;
    arch_tlb_flush_page(va);
    return (void *)(va + (phys & (PAGE_SIZE - 1)));
}

void *kmap_temp(uintptr_t phys)
{
    void *va = temp_map(phys, TEMP_ANY_SLOTS);

    if (!va) {
        klog(KLOG_ERR, "vm", "temporary mappings: every slot is held");
    }
    return va;
}

void *kmap_hold(uintptr_t phys)
{
    return temp_map(phys, TEMP_HOLD_SLOTS);
}

void kunmap_temp(void *va)
{
    uintptr_t addr = (uintptr_t)va & ~(PAGE_SIZE - 1);
    uint32_t slot = (uint32_t)((addr - KVA_TEMP) / PAGE_SIZE);
    struct temp_pool *pool;
    uint32_t flags;

    if (addr < KVA_TEMP || slot >= TEMP_POOL_SLOTS) {
        return;
    }
    pool = temp_pool_of(slot);
    flags = spin_lock_irqsave(&pool->lock);
    _temp_slots[slot / 32] &= ~(1u << (slot % 32));
    _temp_stale[slot / 32] |= 1u << (slot % 32);
    spin_unlock_irqrestore(&pool->lock, flags);
}
/**
 * The slot past the pools of this processor, which interrupts off keep from
 * any other user while it is mapped: no other processor touches it, so its
 * entry's translation is dropped on this processor alone, at each map and
 * unmap.
 */
void *kmap_cpu(uintptr_t phys, uint32_t *flags)
{
    uintptr_t va;

    *flags = kirq_save();
    va = KVA_TEMP + (TEMP_POOL_SLOTS + arch_cpu_id()) * PAGE_SIZE;
    *kernel_pte(va) = (pte_t)(phys & ~(PAGE_SIZE - 1)) | PTE_P | PTE_W;
    arch_tlb_flush_page(va);
    return (void *)(va + (phys & (PAGE_SIZE - 1)));
}

void kunmap_cpu(void *va, uint32_t flags)
{
    uintptr_t addr = (uintptr_t)va & ~(PAGE_SIZE - 1);

    *kernel_pte(addr) = 0;
    arch_tlb_flush_page(addr);
    kirq_restore(flags);
}
#endif

int paging_zero_frame(uintptr_t phys)
{
    uint32_t flags;
    void *va = kmap_cpu(phys, &flags);

    k_memset(va, 0, PAGE_SIZE);
    kunmap_cpu(va, flags);
    return 0;
}

int paging_copy_frame(uintptr_t dst, uintptr_t src)
{
    void *d = kmap_temp(dst);
    void *s = kmap_temp(src);
    int rc = d && s ? 0 : -1;

    if (d && s) {
        k_memcpy(d, s, PAGE_SIZE);
    }
    if (s) {
        kunmap_temp(s);
    }
    if (d) {
        kunmap_temp(d);
    }
    return rc;
}

/*
 * The lock of the frames' pool: which frames are free there, the counts of
 * them and the hints the scans start from, against an allocation or a
 * release on any processor and in any interrupt. It is taken with interrupts
 * off, after the heap's lock and the lock of a processor's list
 * (`struct frame_list`), and nothing under it takes another but that of a
 * processor's timers (`mem_watch_low`). The references of a frame in use
 * change by atomic steps on its word, without it (`frame_hold`,
 * `frame_drop`), as Linux's do in a folio.
 */
static struct spinlock frame_lock = SPINLOCK_INIT_NAMED("frame_lock");

/*
 * The free frames a processor keeps by itself, Linux's struct per_cpu_pages
 * (include/linux/mmzone.h:744): an allocation takes the frame its own
 * processor freed last, and a free puts one there, with no lock that another
 * processor wants. An empty list takes `_list_batch` frames from the pool
 * under one hold of its lock, and one that has reached its limit
 * (`list_limit`) gives as many back, those that lay there longest. A frame on
 * a list has the word FRAME_LISTED, so that no search of the pool finds it.
 * Only frames above the window are kept, as Linux has lists for each zone:
 * what a device can be given goes back to the pool, where
 * `alloc_kernel_frame` looks. `lock` is taken with interrupts off, by its
 * processor and by whoever empties the lists of all (`paging_lists_drain`),
 * and before `frame_lock`.
 *
 * `pair` keeps two consecutive frames whole, the page directories of x86-64
 * (`free_frame_pair`), as Linux keeps lists of the orders above 0. A fork
 * takes a pair for each (`alloc_frame_pair`), and one whose halves went back
 * as single frames would have to be sought again in the pool, past every
 * single free frame below it.
 */
#if MMU_HUGE
#define FRAME_LIST_PAIRS 32u
#else
#define FRAME_LIST_PAIRS 0u
#endif
#define FRAME_LIST_MOST ((PAGE_SIZE - 128u) / sizeof(uint32_t) - FRAME_LIST_PAIRS)
struct frame_list {
    struct spinlock lock;
    uint32_t count;
#if MMU_HUGE
    uint32_t pairs;
    uint32_t pair[FRAME_LIST_PAIRS]; /* the first frame of each, the last freed last */
#endif
    uint32_t frame[FRAME_LIST_MOST]; /* the last freed last */
};
typedef char frame_list_fits[sizeof(struct frame_list) <= PAGE_SIZE ? 1 : -1];
/* Each processor's, a page of the heap; NULL until `paging_lists_start`, and
 * for a processor that has none, whose frames come from the pool. */
static struct frame_list *_frame_lists[NR_CPUS];
static uint32_t _list_batch; /* Linux's pcp->batch */
static uint32_t _list_high;  /* and its pcp->high_min */
#if MMU_HUGE
static uint32_t _list_pairs; /* the most pairs on a list: a batch, FRAME_LIST_PAIRS at most */
static uint32_t _frees;      /* frames the pool got back, for `alloc_huge_frames` */
/* No two consecutive frames above the window are free in the pool: a search
 * for a pair came to the pool's end, and no frame has gone back beside a free
 * one since. Under `frame_lock`. */
static int _pairs_gone;
#endif

int paging_charge_start(void)
{
    uint32_t pages = (uint32_t)((_frames_number * sizeof(uint16_t) + PAGE_SIZE - 1) / PAGE_SIZE);
    uint16_t *table = kalloc_pages(pages, NULL);

    if (!table) {
        return -ENOMEM;
    }
    k_memset(table, 0, (size_t)pages * PAGE_SIZE);
    _frame_charge = table;
    return 0;
}

int paging_frame_group(uintptr_t phys)
{
    uintptr_t frame = phys / PAGE_SIZE;

    return _frame_charge && frame < _frames_number ? _frame_charge[frame] : 0;
}

/** Whether the pool, which had no frame for the caller, is to be looked at
 * once more: the lists of all processors gave it some, or gave none for the
 * first time, `*last` being 0 before, since another processor may have
 * emptied them into the pool after the caller's look, as Linux tries once
 * more after a drain whatever it gave (mm/page_alloc.c:4522). */
static int lists_gave(int *last)
{
    return paging_lists_drain() != 0 || (*last)++ == 0;
}

int paging_frames_exhausted(void)
{
    uint32_t flags;
    int none, last = 0;

    do {
        flags = spin_lock_irqsave(&frame_lock);
        none = _free_frames == _free_window_frames && _free_window_frames <= WINDOW_KEEP;
        spin_unlock_irqrestore(&frame_lock, flags);
    } while (none && lists_gave(&last));
    return none || !mem_would_take(1);
}

/** The word of `frame`, read once: an atomic step on it goes on from here. */
static uint32_t refs_word(uintptr_t frame)
{
    return *(const volatile uint32_t *)&_frames[frame];
}

/** Set the mark of an anonymous frame to `anon`; returns whether it changed.
 * The caller has a reference of the frame or takes it from the pool. */
static int anon_mark(uintptr_t frame, int anon)
{
    volatile unsigned int *word = &_frame_anon[frame / 32u];
    unsigned int bit = 1u << (frame % 32u), was;

    do {
        was = *word;
        if (((was & bit) != 0) == (anon != 0)) {
            return 0;
        }
    } while (arch_atomic_cmpxchg(word, was, was ^ bit) != was);
    return 1;
}

/** Take `frame`, which is free, out of the pool's counts and index.
 * `frame_lock` is held, or the boot runs alone. */
static void pool_take(uintptr_t frame)
{
    _free_frames--;
    if (frame < _window_frames && --_free_window_frames < _free_window_min) {
        _free_window_min = _free_window_frames;
    }
    frame_index_take(frame);
    if (_free_frames < mem_watch_below) {
        mem_watch_low();
    }
}

/** Mark `frame` used with one reference, whatever it held, and keep the
 * free counts. The anonymous mark of its last use goes first, since reclaim
 * may look at the frame without a reference (swap.c). `frame_lock` is held,
 * or the boot runs alone. */
static void frame_take(uintptr_t frame)
{
    if (_frames[frame] == 0) {
        pool_take(frame);
    }
    (void)anon_mark(frame, 0);
    _frames[frame] = 1;
}

/** Mark an allocated frame as anonymous before publishing a private copy.
 * The caller owns a reference. */
static void frame_make_anon(uintptr_t phys)
{
    uintptr_t frame = phys / PAGE_SIZE;
    uint32_t word = frame < _frames_number ? refs_word(frame) : 0;

    if (word != 0 && word < FRAME_REF_MAX && anon_mark(frame, 1)) {
        lru_make_anon(phys); /* a mapped page made a private copy where it stands */
    }
}

/** Whether a mapped frame is anonymous. The caller keeps the frame mapped
 * or holds a reference to it. Its bit lasts until reuse. Other frames in
 * the same word can change, so read the word once. */
static int frame_is_anon(uintptr_t phys)
{
    uintptr_t frame = phys / PAGE_SIZE;
    const volatile uint32_t *marks = _frame_anon;

    return frame < _frames_number && (marks[frame / 32u] & (1u << (frame % 32u))) != 0;
}

/** The lowest free frame above the window, or `_frames_number` when the pool
 * has none there. The hint says that no frame below it is free, and the
 * search from it passes the groups the index has no free frame in
 * (`frame_next_free`). `frame_lock` is held. */
static uintptr_t find_upper_frame(void)
{
    uintptr_t frame = frame_next_free(_next_free_upper, _frames_number);

    if (frame >= _frames_number && _framehigh_low) {
        _framehigh_low = 0;
        _next_free_upper = _window_frames;
        frame = frame_next_free(_next_free_upper, _frames_number);
    }
    _next_free_upper = frame < _frames_number ? frame + 1 : _frames_number;
    return frame;
}

/**
 * A free frame for a user page or a kernel object: from above the window
 * first, then from below it while more than WINDOW_KEEP are free there;
 * `_frames_number` when there is none. `frame_lock` is held.
 */
static uintptr_t find_free_frame(void)
{
    uintptr_t frame = find_upper_frame();

    if (frame < _frames_number) {
        return frame;
    }
    if (_free_window_frames <= WINDOW_KEEP) {
        return _frames_number;
    }
    frame = frame_next_free(_next_free_frame, _window_frames);
    if (frame < _window_frames) {
        _next_free_frame = frame + 1;
        return frame;
    }
    return _frames_number;
}

/** Put `frame`, whose last reference is gone, in the pool. A frame below a
 * hint moves the hint down to it. `frame_lock` is held. */
static void pool_put(uintptr_t frame)
{
#if MMU_HUGE
    _frees++;
    if (_pairs_gone && ((frame > _window_frames && _frames[frame - 1u] == 0) ||
                        (frame + 1u < _frames_number && _frames[frame + 1u] == 0))) {
        _pairs_gone = 0;
    }
#endif
    _frames[frame] = 0;
    _free_frames++;
    frame_index_put(frame);
    if (frame < _window_frames) {
        _free_window_frames++;
        if (frame >= _user_frames_start && frame < _next_free_frame) {
            _next_free_frame = frame;
        }
    } else if (frame < _next_free_upper) {
        _next_free_upper = frame;
    }
}

/** The frames a list may keep: `_list_high`, and while the pool is below the
 * high watermark no more than four batches, as Linux's nr_pcp_high has it
 * while reclaim runs (mm/page_alloc.c:2865). */
static uint32_t list_limit(void)
{
    return _free_frames < mem_wmark_high() && _list_high > 4u * _list_batch ? 4u * _list_batch
                                                                            : _list_high;
}

/** Take a batch of frames from the pool onto the empty list `l`, the lowest
 * on top. The list's lock is held. */
static void list_fill(struct frame_list *l)
{
    uint32_t i, n, batch = _list_batch;
    uintptr_t frame;

    spin_lock(&frame_lock);
    for (n = 0; n < batch; n++) {
        frame = find_upper_frame();
        if (frame >= _frames_number) {
            break;
        }
        pool_take(frame);
        _frames[frame] = FRAME_LISTED;
        l->frame[batch - 1u - n] = (uint32_t)frame;
    }
    spin_unlock(&frame_lock);
    for (i = 0; n < batch && i < n; i++) {
        l->frame[i] = l->frame[batch - n + i];
    }
    l->count = n;
}

/** Give the `n` frames that lay longest on the list `l`, whose lock is held,
 * back to the pool. */
static void list_give(struct frame_list *l, uint32_t n)
{
    uint32_t i;

    spin_lock(&frame_lock);
    for (i = 0; i < n; i++) {
        pool_put(l->frame[i]);
    }
    spin_unlock(&frame_lock);
    l->count -= n;
    k_memmove(l->frame, l->frame + n, l->count * sizeof(l->frame[0]));
}

#if MMU_HUGE
/** Give the `n` pairs that lay longest on the list `l`, whose lock is held,
 * back to the pool. */
static void pairs_give(struct frame_list *l, uint32_t n)
{
    uint32_t i;

    spin_lock(&frame_lock);
    for (i = 0; i < n; i++) {
        pool_put(l->pair[i]);
        pool_put(l->pair[i] + 1u);
    }
    spin_unlock(&frame_lock);
    l->pairs -= n;
    k_memmove(l->pair, l->pair + n, l->pairs * sizeof(l->pair[0]));
}
#endif

/** A frame from the running processor's list, filled first when it is empty;
 * `_frames_number` when it has none or the pool has no frame above the
 * window. */
static uintptr_t list_take(void)
{
    uintptr_t frame = _frames_number;
    uint32_t flags = kirq_save();
    struct frame_list *l = _frame_lists[arch_cpu_id()];

    if (l) {
        spin_lock(&l->lock);
        if (l->count == 0) {
            list_fill(l);
        }
        if (l->count != 0) {
            frame = l->frame[--l->count];
        }
        spin_unlock(&l->lock);
    }
    kirq_restore(flags);
    return frame;
}

/** Take the `n` frames `frame`, whose last references `frame_drop` took, from
 * their groups' charges and from what the page lists know of them. */
static void frames_forget(const uintptr_t *frame, uint32_t n)
{
    uint32_t i, pages = 0;
    int id = 0;

    for (i = 0; i < n; i++) {
        lru_freed(frame[i] * PAGE_SIZE);
        if (_frame_charge && _frame_charge[frame[i]] != 0) {
            if (_frame_charge[frame[i]] != id) {
                mem_uncharge(id, pages);
                id = _frame_charge[frame[i]];
                pages = 0;
            }
            _frame_charge[frame[i]] = 0;
            pages++;
        }
    }
    mem_uncharge(id, pages);
}

/**
 * Free the `n` frames `frame`, whose last references `frame_drop` took
 * (`frames_forget`): each goes onto the running processor's list, or to the
 * pool when it lies in the window or the processor has no list. Any context.
 */
static void frames_free(const uintptr_t *frame, uint32_t n)
{
    struct frame_list *l;
    uint32_t i, flags, limit;
    int held = 0;

    frames_forget(frame, n);
    flags = kirq_save();
    l = _frame_lists[arch_cpu_id()];
    for (i = 0; i < n; i++) {
        if (!l || frame[i] < _window_frames) {
            if (!held) {
                spin_lock(&frame_lock);
                held = 1;
            }
            pool_put(frame[i]);
        }
    }
    if (held) {
        spin_unlock(&frame_lock);
    }
    if (l) {
        limit = list_limit();
        spin_lock(&l->lock);
        for (i = 0; i < n; i++) {
            if (frame[i] >= _window_frames) {
                if (l->count >= limit) {
                    list_give(l, l->count - limit + _list_batch);
                }
                l->frame[l->count++] = (uint32_t)frame[i];
            }
        }
        spin_unlock(&l->lock);
    }
    kirq_restore(flags);
}

/** The frames on the list `l`, a count at one moment without its lock. */
static uint32_t list_frames(const struct frame_list *l)
{
    uint32_t n = *(const volatile uint32_t *)&l->count;

#if MMU_HUGE
    n += 2u * *(const volatile uint32_t *)&l->pairs;
#endif
    return n;
}

uint32_t paging_lists_drain(void)
{
    uint32_t c, flags, got = 0;

    for (c = 0; c < NR_CPUS; c++) {
        struct frame_list *l = _frame_lists[c];

        if (!l || list_frames(l) == 0) {
            continue;
        }
        flags = spin_lock_irqsave(&l->lock);
        got += list_frames(l);
        list_give(l, l->count);
#if MMU_HUGE
        pairs_give(l, l->pairs);
#endif
        spin_unlock_irqrestore(&l->lock, flags);
    }
    return got;
}

/** The sizes are Linux's: a batch is a 4096th of the frames above the
 * window, 64 at most, and one less than a power of two (`zone_batchsize`,
 * mm/page_alloc.c:6092); a list keeps its processor's part of the low
 * watermark, the reserve left out, and at least four batches
 * (`zone_highsize`, 6141). */
void paging_lists_start(void)
{
    size_t upper = _managed_frames - _managed_window_frames, high;
    uint32_t batch = (uint32_t)(upper >> 10 < 256u ? upper >> 10 : 256u) / 4u, power = 1;
    int c, cpus = smp_cpu_count();

    if (upper == 0 || _frames_number / 2u > 0x7FFFFFFFu) {
        return; /* or a frame's number does not fit a list's word */
    }
    batch += batch / 2u;
    while (power * 2u <= batch) {
        power *= 2u;
    }
    _list_batch = power > 1u ? power - 1u : 1u;
    high = (mem_wmark_low() - mem_reserve_frames()) / (size_t)(cpus > 0 ? cpus : 1);
    high = high > 4u * _list_batch ? high : 4u * _list_batch;
    _list_high = high < FRAME_LIST_MOST ? (uint32_t)high : (uint32_t)FRAME_LIST_MOST;
#if MMU_HUGE
    _list_pairs = _list_batch < FRAME_LIST_PAIRS ? _list_batch : FRAME_LIST_PAIRS;
#endif
    for (c = 0; c < NR_CPUS; c++) {
        struct frame_list *l = cpu_table[c].online ? kalloc_pages(1, NULL) : NULL;

        if (l) {
            k_memset(l, 0, sizeof(*l));
            spin_lock_init(&l->lock, "frame_list");
            _frame_lists[c] = l;
        }
    }
    klog(KLOG_INFO, "memory", "frame lists: %u frames for each processor, %u at a time", _list_high,
         _list_batch);
}

/**
 * A free frame with one reference, marked anonymous or not as `anon` says:
 * from the running processor's list, or from the pool; when that has none
 * either, from what the lists of all processors held (`paging_lists_drain`),
 * as Linux's __alloc_pages_direct_reclaim tries once more after a drain
 * (mm/page_alloc.c:4522). `_frames_number` when no frame is left but the
 * window's last WINDOW_KEEP. The caller has judged whether it may take one.
 */
static uintptr_t frame_any(int anon)
{
    uintptr_t frame = list_take();
    uint32_t flags;
    int last = 0;

    if (frame < _frames_number) {
        (void)anon_mark(frame, anon);
        _frames[frame] = 1;
        return frame;
    }
    do {
        flags = spin_lock_irqsave(&frame_lock);
        frame = find_free_frame();
        if (frame < _frames_number) {
            frame_take(frame);
        }
        spin_unlock_irqrestore(&frame_lock, flags);
    } while (frame >= _frames_number && lists_gave(&last));
    if (frame < _frames_number && anon) {
        (void)anon_mark(frame, 1);
    }
    return frame;
}

uintptr_t alloc_frame(void)
{
    uintptr_t frame;

    if (framefail_now() || !mem_may_take(0)) {
        return 0;
    }
    frame = frame_any(0);
    if (frame >= _frames_number) {
        mem_no_frame(1);
        return 0;
    }
    return frame * PAGE_SIZE;
}

/** The first frame of the lowest run of `count` free frames in [from, to),
 * or `to` when there is none: each candidate is the next free frame the
 * index gives, and a used frame inside a run restarts the search past it.
 * `frame_lock` is held. */
static uintptr_t frame_run_free(uintptr_t from, uintptr_t to, uint32_t count)
{
    uintptr_t first, i;

    while (from < to && to - from >= count) {
        first = frame_next_free(from, to);
        if (first >= to || to - first < count) {
            return to;
        }
        i = 1;
        while (i < count && _frames[first + i] == 0) {
            i++;
        }
        if (i == count) {
            return first;
        }
        from = first + i + 1u;
    }
    return to;
}

/** Take the lowest run of `count` free frames where `find_free_frame` takes
 * single ones: above the window, from its hint and then below it, where
 * `rach2.framehigh` leaves frames free; then in the window while WINDOW_KEEP
 * frames would be left to `alloc_kernel_frame`. The first of them, or
 * `_frames_number` when the pool has no such run. */
static uintptr_t pool_take_run(uint32_t count)
{
    uint32_t flags = spin_lock_irqsave(&frame_lock);
    uintptr_t frame = frame_run_free(_next_free_upper, _frames_number, count), i;

    if (frame >= _frames_number) {
        frame = frame_run_free(_window_frames, _next_free_upper, count);
        if (frame >= _next_free_upper) {
            frame = _frames_number;
        }
    }
    if (frame >= _frames_number && _free_window_frames > WINDOW_KEEP + count) {
        frame = frame_run_free(_user_frames_start, _window_frames, count);
        if (frame >= _window_frames) {
            frame = _frames_number;
        }
    }
    for (i = 0; frame < _frames_number && i < count; i++) {
        frame_take(frame + i);
    }
    spin_unlock_irqrestore(&frame_lock, flags);
    return frame;
}

#if MMU_HUGE
/** Take the lowest pairs above the window onto the list `l`, which has none,
 * half of what it may keep, in one walk of the pool, the lowest on top, and
 * in none while the pool has no pair (`_pairs_gone`): the walk passes every
 * single free frame, with interrupts off and `frame_lock` held. The list's
 * lock is held. */
static void pairs_fill(struct frame_list *l)
{
    uint32_t i, n, want = (_list_pairs + 1u) / 2u;
    uintptr_t at;

    spin_lock(&frame_lock);
    at = _next_free_upper;
    for (n = 0; n < want && !_pairs_gone; n++) {
        at = frame_run_free(at, _frames_number, 2);
        if (at >= _frames_number) {
            _pairs_gone = !_framehigh_low; /* which leaves frames below the hint */
            break;
        }
        for (i = 0; i < 2u; i++) {
            pool_take(at + i);
            _frames[at + i] = FRAME_LISTED;
        }
        l->pair[want - 1u - n] = (uint32_t)at;
        at += 2u;
    }
    spin_unlock(&frame_lock);
    for (i = 0; n < want && i < n; i++) {
        l->pair[i] = l->pair[want - n + i];
    }
    l->pairs = n;
}

/** The first of two consecutive frames from the running processor's list,
 * each with one reference; `_frames_number` when it has no list or the pool
 * has no such run above its hint. */
static uintptr_t pair_take(void)
{
    uintptr_t frame = _frames_number, i;
    uint32_t flags = kirq_save();
    struct frame_list *l = _frame_lists[arch_cpu_id()];

    if (l) {
        spin_lock(&l->lock);
        if (l->pairs == 0) {
            pairs_fill(l);
        }
        if (l->pairs != 0) {
            frame = l->pair[--l->pairs];
        }
        spin_unlock(&l->lock);
    }
    kirq_restore(flags);
    for (i = 0; frame < _frames_number && i < 2u; i++) {
        (void)anon_mark(frame + i, 0);
        _frames[frame + i] = 1;
    }
    return frame;
}

/** The lists stay as they are when the pool has no pair, and the window is
 * left to the devices: a fork asks three times, and each search and each
 * drain of the lists would cost it more than the pairs are worth. A processor
 * without a list looks through the pool once. */
uintptr_t alloc_frame_pair(void)
{
    uintptr_t frame;

    if (framefail_now() || !mem_may_take(0)) {
        return 0;
    }
    frame = pair_take();
    if (frame >= _frames_number && !_frame_lists[arch_cpu_id()]) {
        frame = pool_take_run(2);
    }
    return frame < _frames_number ? frame * PAGE_SIZE : 0;
}
#endif

/** A frame on a processor's list breaks the run it lies in, so the lists are
 * emptied before a run is given up. */
uintptr_t alloc_frames(uint32_t count)
{
    uintptr_t frame;
    int last = 0;

    if (count == 0 || framefail_now() || !mem_may_take(0)) {
        return 0;
    }
#if MMU_HUGE
    if (count == 2) {
        frame = pair_take();
        if (frame < _frames_number) {
            return frame * PAGE_SIZE;
        }
    }
#endif
    do {
        frame = pool_take_run(count);
    } while (frame >= _frames_number && lists_gave(&last));
    if (frame >= _frames_number) {
        mem_no_frame(count);
        return 0;
    }
    return frame * PAGE_SIZE;
}

/** Above the window and below `limit` first, from the lowest, and then in
 * the window while WINDOW_KEEP frames would be left to `alloc_kernel_frame`,
 * as `find_free_frame` orders them, from the pool and then from what the
 * processors' lists held; as `alloc_frame` when every frame lies below
 * `limit`. */
uintptr_t alloc_frame_below(uint64_t limit)
{
    uintptr_t frame, top, end;
    uint32_t flags;
    int last = 0;

    if ((uint64_t)_frames_number * PAGE_SIZE <= limit) {
        return alloc_frame();
    }
    if (framefail_now() || !mem_may_take(0)) {
        return 0;
    }
    top = (uintptr_t)(limit / PAGE_SIZE);
    do {
        flags = spin_lock_irqsave(&frame_lock);
        frame = top > _window_frames ? frame_next_free(_window_frames, top) : top;
        if (frame >= top && _free_window_frames > WINDOW_KEEP) {
            end = top < _window_frames ? top : _window_frames;
            frame = frame_next_free(_user_frames_start, end);
            frame = frame < end ? frame : top;
        }
        if (frame < top) {
            frame_take(frame);
        }
        spin_unlock_irqrestore(&frame_lock, flags);
    } while (frame >= top && lists_gave(&last));
    if (frame >= top) {
        mem_no_frame(0);
        return 0;
    }
    return frame * PAGE_SIZE;
}

#if MMU_HUGE
/* Where the next search for a huge page's frames starts, a frame number on
 * a 2 MiB boundary, and the frees counted when the last search found none
 * (`_frees`), so that a search runs again only once a frame has come back. */
static uintptr_t _next_huge;
static uint32_t _frees_at_miss = 0xFFFFFFFFu;

/** Whether the HUGE_PAGES frames from `frame`, a multiple of HUGE_PAGES, are
 * all free: their FRAME_GROUP groups are full, or, before the index is
 * built, each frame's word is 0. `frame_lock` is held. */
static int huge_block_free(uintptr_t frame)
{
    uintptr_t g, i;

    if (!_frame_index_ready) {
        for (i = 0; i < HUGE_PAGES; i++) {
            if (_frames[frame + i] != 0) {
                return 0;
            }
        }
        return 1;
    }
    for (g = frame / FRAME_GROUP; g < (frame + HUGE_PAGES) / FRAME_GROUP; g++) {
        if (_frame_group_free[g] != FRAME_GROUP) {
            return 0;
        }
    }
    return 1;
}

/** Take the HUGE_PAGES frames of the next 2 MiB block above the window that
 * is free whole: the first of them, or 0 when the pool has no such block. */
static uintptr_t pool_take_huge(void)
{
    uintptr_t lo = (_window_frames + HUGE_PAGES - 1u) & ~(uintptr_t)(HUGE_PAGES - 1u);
    uint32_t flags = spin_lock_irqsave(&frame_lock);
    uintptr_t n = _frames_number > lo ? (_frames_number - lo) / HUGE_PAGES : 0, k, j, frame;

    if (_frees == _frees_at_miss) {
        n = 0;
    }
    k = _next_huge >= lo && _next_huge < lo + n * HUGE_PAGES ? (_next_huge - lo) / HUGE_PAGES : 0;
    for (j = 0; j < n; j++) {
        frame = lo + ((k + j) % n) * HUGE_PAGES;
        if (huge_block_free(frame)) {
            for (k = 0; k < HUGE_PAGES; k++) {
                frame_take(frame + k);
            }
            _next_huge = frame + HUGE_PAGES;
            spin_unlock_irqrestore(&frame_lock, flags);
            return frame;
        }
    }
    _frees_at_miss = _frees;
    spin_unlock_irqrestore(&frame_lock, flags);
    return 0;
}

/**
 * The first of HUGE_PAGES free frames from a 2 MiB boundary above the
 * window, each taken with one reference, as Linux's THP allocation takes
 * an order-9 page; 0 when there is no such run, or when taking it would
 * leave less than the reserve (`mem_reserve_frames`) free, since a huge
 * page is never worth the kernel's own last frames. The search starts
 * after the last run given and goes once round. The window's frames, which
 * a device can be given, are never taken: a huge page there would hold an
 * eighth of the window. There is no compaction, so the runs are what the
 * single frames leave free, those on the processors' lists among them,
 * which are emptied before the search gives up.
 */
static uintptr_t alloc_huge_frames(void)
{
    uintptr_t frame;

    if (framefail_now() || !mem_would_take(1) ||
        _free_frames < mem_reserve_frames() + 2u * HUGE_PAGES) {
        return 0;
    }
    do {
        frame = pool_take_huge();
    } while (frame == 0 && paging_lists_drain() != 0);
    return frame * PAGE_SIZE;
}
#endif

void free_frame(uintptr_t phys)
{
    frame_unref(phys);
}

int paging_frame_is_device(uintptr_t phys)
{
    uintptr_t frame = phys / PAGE_SIZE;
    uint32_t word = frame < _frames_number ? refs_word(frame) : FRAME_ABSENT;

    return word >= FRAME_REF_MAX && word != FRAME_LISTED;
}

static pte_t *user_span(page_dir_t *dir, uintptr_t va, uintptr_t end, uintptr_t *next);

/** The region is found once for each it crosses and the leaf table once
 * for each table's span, so that a run of n pages costs n reads of entries
 * and not n walks from the top. The page-table lock is let go between two
 * tables, for an interrupt that waits. */
uint64_t paging_user_ram_frames(struct mm *mm, uintptr_t va, uint64_t n, uintptr_t *frames)
{
    const vma_t *vma = NULL;
    pte_t *table = NULL;
    uintptr_t addr, end, next = 0, phys;
    uint64_t got = 0;
    uint32_t flags;
    pte_t e;

    if (!mm->dir || n > (~(uintptr_t)0 - va) / PAGE_SIZE) {
        return 0;
    }
    end = va + (uintptr_t)n * PAGE_SIZE;
    flags = mm_ptl_lock(mm);
    for (addr = va; addr < end; addr += PAGE_SIZE, got++) {
        if (!vma || addr >= vma->end) {
            vma = vm_find(&mm->vm, addr);
            if (!vma || !(vma->prot & VM_PROT_WRITE) ||
                (vma->prot & (VM_PROT_IO | VM_PROT_SECRET))) {
                break;
            }
        }
        if (vm_guarded(&mm->vm, addr)) {
            break;
        }
        if (!table || addr >= next) {
            mm_ptl_unlock(mm, flags);
            flags = mm_ptl_lock(mm);
            table = user_span(mm->dir, addr, end, &next);
            if (!table) {
                break;
            }
        }
        e = table[MMU_INDEX(addr)];
        if ((e & (PTE_P | PTE_W)) != (PTE_P | PTE_W) || (e & PTE_COW)) {
            break;
        }
        phys = PTE_ADDR(e);
        if (paging_frame_is_device(phys) ||
            (vma->type != VM_SHARED && frame_maps(phys / PAGE_SIZE) > 1)) {
            break;
        }
        frame_ref(phys);
        frames[got] = phys;
    }
    mm_ptl_unlock(mm, flags);
    return got;
}

uintptr_t paging_user_phys(page_dir_t *dir, uintptr_t va)
{
    pte_t e = user_entry(dir, va);

    return PTE_MAPPED(e) ? PTE_ADDR(e) | (va & (PAGE_SIZE - 1)) : 0;
}

int paging_user_backed(page_dir_t *dir, uintptr_t va)
{
    pte_t e = user_entry(dir, va);

    return PTE_MAPPED(e) || PTE_IS_SWAP(e);
}

int paging_user_incore(page_dir_t *dir, uintptr_t va)
{
    pte_t e = user_entry(dir, va);

    if (PTE_IS_SWAP(e)) {
        return swap_cache_ready(swap_slot_of(e));
    }
    return PTE_MAPPED(e) ? 1 : -1;
}

/**
 * The leaf table of `dir` for the user address `va`, with the end of the span
 * it covers in `*next`; or NULL, with the end of the span around `va` whose
 * tables `dir` lacks (`mmu_user_skip`). `*next` is clipped to `end`. A walk
 * over a user range steps from span to span, and visits only the tables the
 * range has, so that a region of terabytes with few pages costs few steps.
 */
static pte_t *user_span(page_dir_t *dir, uintptr_t va, uintptr_t end, uintptr_t *next)
{
    pte_t *table = mmu_user_table(dir, va, 0);

    *next = table ? (va & ~(MMU_TABLE_SPAN - 1)) + MMU_TABLE_SPAN : mmu_user_skip(dir, va, end);
    if (*next > end || *next <= va) {
        *next = end;
    }
    return table;
}

int paging_user_page(page_dir_t *dir, uintptr_t va)
{
    pte_t e = user_entry(dir, va);

    if (!PTE_MAPPED(e)) {
        return PAGING_PAGE_NONE;
    }
    if (PTE_IS_ZERO(e)) {
        return PAGING_PAGE_ZERO;
    }
    if (paging_frame_is_device(PTE_ADDR(e))) {
        return PAGING_PAGE_DEVICE;
    }
    return PAGING_PAGE_FRAME;
}

void paging_user_frames(page_dir_t *dir, uintptr_t start, uintptr_t end,
                        struct paging_frame_counts *counts)
{
    uintptr_t va, next;

    k_memset(counts, 0, sizeof(*counts));
    for (va = start; va < end; va = next) {
        pte_t *table = user_span(dir, va, end, &next);

        for (; table && va < next; va += PAGE_SIZE) {
            pte_t e = table[MMU_INDEX(va)];

            counts->swapped += PTE_IS_SWAP(e) != 0;
            if (!PTE_MAPPED(e) || PTE_IS_ZERO(e) || paging_frame_is_device(PTE_ADDR(e))) {
                continue;
            }
            counts->frames++;
            counts->dirty += (e & PTE_DIRTY) != 0;
            counts->pinned += frame_pinned(PTE_ADDR(e)) != 0;
            counts->anon += frame_is_anon(PTE_ADDR(e));
        }
    }
}

int paging_user_private(page_dir_t *dir, uintptr_t start, uintptr_t end, int file)
{
    uintptr_t va, next;

    for (va = start; va < end; va = next) {
        pte_t *table = user_span(dir, va, end, &next);

        for (; table && va < next; va += PAGE_SIZE) {
            pte_t e = table[MMU_INDEX(va)];

            if (e == 0) {
                continue;
            }
            if (PTE_IS_SWAP(e)) {
                return 1;
            }
            if (!PTE_MAPPED(e) || PTE_IS_ZERO(e) || paging_frame_is_device(PTE_ADDR(e))) {
                continue;
            }
            if (!file || frame_is_anon(PTE_ADDR(e))) {
                return 1;
            }
        }
    }
    return 0;
}

void paging_user_count(struct mm *mm, uintptr_t start, uintptr_t end, unsigned long *present,
                       unsigned long *dirty, unsigned long *anon)
{
    uintptr_t va, next;

    *present = *dirty = *anon = 0;
    for (va = start; va < end; va = next) {
        uint32_t flags = mm_ptl_lock(mm);
        pte_t *table = user_span(mm->dir, va, end, &next);

        for (; table && va < next; va += PAGE_SIZE) {
            pte_t e = table[MMU_INDEX(va)];

            if (pte_resident(e)) {
                (*present)++;
                *dirty += (e & PTE_DIRTY) != 0;
                *anon += frame_is_anon(PTE_ADDR(e));
            }
        }
        mm_ptl_unlock(mm, flags);
    }
}

unsigned long paging_user_swapped(struct mm *mm, uintptr_t start, uintptr_t end)
{
    unsigned long n = 0;
    uintptr_t va, next;

    for (va = start; va < end; va = next) {
        uint32_t flags = mm_ptl_lock(mm);
        pte_t *table = user_span(mm->dir, va, end, &next);

        for (; table && va < next; va += PAGE_SIZE) {
            n += PTE_IS_SWAP(table[MMU_INDEX(va)]) != 0;
        }
        mm_ptl_unlock(mm, flags);
    }
    return n;
}

/* The pages `paging_swap_unuse` reads back, and the spans of leaf tables
 * its search steps over, before it gives way to other threads: a page in
 * zswap's pool comes back with no wait for the disk, and a pass that finds
 * nothing still reads every entry of every space, as Linux's unuse_pmd_range
 * calls cond_resched for each table. */
#define UNUSE_BATCH  16u
#define UNUSE_TABLES 16u

/** The first page of `mm` at or above `va` whose entry names a slot of the
 * swap area `area`, or 0 for none. The regions' lock is held, which keeps
 * them while other threads run after every UNUSE_TABLES spans. */
static uintptr_t swap_next_of(struct mm *mm, uintptr_t va, int area)
{
    const vma_t *r;
    uintptr_t next;
    uint32_t spans = 0;

    for (r = vm_lower(&mm->vm, va); r; r = vm_next(r)) {
        if (va < r->start) {
            va = r->start;
        }
        for (; va < r->end; va = next) {
            pte_t *table;

            if (++spans % UNUSE_TABLES == 0) {
                sched_give_way();
            }
            table = user_span(mm->dir, va, r->end, &next);
            for (; table && va < next; va += PAGE_SIZE) {
                pte_t e = table[MMU_INDEX(va)];

                if (PTE_IS_SWAP(e) && SWAP_AREA_OF(swap_slot_of(e)) == area) {
                    return va;
                }
            }
        }
    }
    return 0;
}

/** Read back the page of `mm` at `va` as a forced read (`vm_resolve_forced`)
 * while its entry names a slot of the swap area `area`. The read lets the
 * regions' lock go, and the page may be unmapped, reaped or read back
 * meanwhile, which leaves nothing to do, as Linux's unuse_pte passes over
 * an entry that changed: a resolution of what is there now would back a new
 * page or grow a stack. 1 when the page is in or the entry names the area
 * no more, and 0 when it could not be read back (`paging_swap_unuse`). */
static int swap_unuse_page(struct mm *mm, uintptr_t va, int area)
{
    int rc = -1, balanced = 0;

    while (rc < 0 && !access_lost()) {
        pte_t e = user_entry(mm->dir, va);

        if (!PTE_IS_SWAP(e) || SWAP_AREA_OF(swap_slot_of(e)) != area) {
            return 1;
        }
        rc = vm_resolve_once(mm, va, 0, (uintptr_t)RLIM_INFINITY, &balanced, 1);
    }
    return rc < 0 ? 0 : rc;
}

int paging_swap_unuse(struct mm *mm, int area)
{
    uintptr_t va = 0;
    uint32_t pages = 0;
    int rc = 0;

    mmap_read_lock(mm);
    while (rc == 0 && (va = swap_next_of(mm, va, area)) != 0) {
        if (current_proc) {
            current_proc->frame_refused = 0;
            current_proc->heap_refused = 0;
            current_proc->bus_fault = 0;
        }
        if (!swap_unuse_page(mm, va, area)) {
            if (current_proc && current_proc->frame_refused) {
                rc = -ENOMEM;
            } else if (current_proc && current_proc->bus_fault) {
                rc = -EIO;
            } else {
                va += PAGE_SIZE;
            }
        } else if (++pages % UNUSE_BATCH == 0) {
            sched_give_way(); /* the walk keeps only `va` */
        }
    }
    mmap_unlock(mm);
    mm_reap();
    return rc;
}

#ifdef RACH2_RSS_CHECK
/**
 * Walk every user entry of `mm`, each leaf table once, a huge page's kept
 * table among them, and count the resident pages by the kind their region
 * gives them (`rss_kind`), as each count was kept, and the mapped entries
 * outside every region, which no path makes. The counts by kind must equal
 * the walk's, the total their sum, and no entry may be outside a region; nor
 * may a region marked `vacant` have a page of its own.
 */
int paging_rss_check(struct mm *mm)
{
    unsigned long have[MM_RSS_KINDS] = {0, 0, 0};
    unsigned long kept[MM_RSS_KINDS];
    unsigned long orphans = 0, total;
    const vma_t *r = NULL;
    uintptr_t va, next;
    int k;

    if (!mm || !mm->dir) {
        return 0;
    }
    for (va = USER_ADDR_MIN; va < USER_ADDR_MAX; va = next) {
        pte_t *table = user_span(mm->dir, va, USER_ADDR_MAX, &next);

        for (; table && va < next; va += PAGE_SIZE) {
            pte_t e = table[MMU_INDEX(va)];

            if (!PTE_MAPPED(e)) {
                continue;
            }
            if (!r || va < r->start || va >= r->end) {
                r = vm_find(&mm->vm, va);
            }
            if (!r) {
                orphans++;
                continue;
            }
            have[rss_kind(r, PTE_ADDR(e))] += (unsigned long)pte_resident(e);
        }
    }
    mm_rss_snapshot(mm, kept);
    total = mm_resident(mm);
    for (r = vm_first(&mm->vm); r; r = vm_next(r)) {
        if (r->vacant && paging_user_private(mm->dir, r->start, r->end, r->file != NULL)) {
            klog(KLOG_ERR, "mm", "region at %p: marked vacant with a page of its own",
                 (void *)r->start);
            return -1;
        }
    }
    for (k = 0; k < MM_RSS_KINDS && have[k] == kept[k]; k++) {
    }
    if (k == MM_RSS_KINDS && orphans == 0 &&
        total == kept[MM_RSS_ANON] + kept[MM_RSS_FILE] + kept[MM_RSS_SHMEM]) {
        return 0;
    }
    klog(KLOG_ERR, "mm",
         "rss: drift: pid %d: anon %lu counted %lu, file %lu counted %lu, shmem %lu counted %lu, "
         "total counted %lu, %lu outside every region",
         current_proc ? (int)current_proc->pid : 0, have[MM_RSS_ANON], kept[MM_RSS_ANON],
         have[MM_RSS_FILE], kept[MM_RSS_FILE], have[MM_RSS_SHMEM], kept[MM_RSS_SHMEM], total,
         orphans);
    return -1;
}
#endif

#if MMU_HUGE
/** The next user address after `va` at which `dir` may have a huge page:
 * the next 2 MiB boundary, or past the span of absent tables around `va`
 * (`mmu_user_skip`), so that a walk to `end` over a sparse region takes few
 * steps. */
static uintptr_t huge_next(page_dir_t *dir, uintptr_t va, uintptr_t end)
{
    uintptr_t skip = mmu_user_skip(dir, va, end);

    return skip > va ? skip : (va & ~(HUGE_SPAN - 1)) + HUGE_SPAN;
}
#endif

void paging_thp_init(void)
{
#if MMU_HUGE
    size_t blocks = (_frames_number + HUGE_PAGES - 1) / HUGE_PAGES;
    uint32_t *maps = kmalloc(blocks * sizeof(*maps));

    if (maps) {
        k_memset(maps, 0, blocks * sizeof(*maps));
        _huge_blocks = blocks;
        _huge_maps = maps;
    } else {
        klog(KLOG_WARN, "thp", "huge pages off: no memory to count them");
        thp_refuse();
    }
    mem_shrinker_register(&_huge_shrinker);
#endif
}

unsigned long paging_user_huge(page_dir_t *dir, uintptr_t start, uintptr_t end)
{
    unsigned long pages = 0;
#if MMU_HUGE
    uintptr_t va, lo, hi;

    for (va = start; va < end && va >= start; va = huge_next(dir, va, end)) {
        if (mmu_user_huge(dir, va) && !(mmu_user_huge(dir, va) & PTE_ZEROFILL)) {
            lo = va & ~(HUGE_SPAN - 1);
            hi = lo + HUGE_SPAN;
            lo = lo > start ? lo : start;
            hi = hi < end ? hi : end;
            pages += (hi - lo) / PAGE_SIZE;
        }
    }
#else
    (void)dir;
    (void)start;
    (void)end;
#endif
    return pages;
}

void paging_huge_split_edges(struct mm *mm, uintptr_t start, uintptr_t end)
{
#if MMU_HUGE
    uintptr_t edge[2];
    int i;

    edge[0] = start;
    edge[1] = end;
    for (i = 0; i < 2; i++) {
        uintptr_t va = edge[i];

        if ((va & (HUGE_SPAN - 1)) != 0 && mmu_user_huge(mm->dir, va) &&
            vm_find(&mm->vm, va) != vm_find(&mm->vm, va - 1)) {
            huge_split(mm->dir, va);
        }
    }
#else
    (void)mm;
    (void)start;
    (void)end;
#endif
}

/**
 * The scan runs down from the top of the window, while user pages come from
 * above the window first and then from the window's bottom up, so a kernel
 * frame and user pages rarely contend.
 */
void *alloc_kernel_frame(void)
{
    uint32_t flags = spin_lock_irqsave(&frame_lock);
    uintptr_t frame = frame_prev_free(_user_frames_start, _window_frames);

    if (frame >= _user_frames_start && frame < _window_frames) {
        frame_take(frame);
        _kernel_frames_reserved++;
        spin_unlock_irqrestore(&frame_lock, flags);
        return phys_to_virt(frame * PAGE_SIZE);
    }
    spin_unlock_irqrestore(&frame_lock, flags);
    return 0;
}

/** The frame comes from `frame_any`, which keeps WINDOW_KEEP of the
 * window for `alloc_kernel_frame`, and then from the window's top. Neither
 * is counted in `_kernel_frames_reserved`, which counts what
 * `alloc_kernel_frame` holds. */
void *alloc_dma64_frame(void)
{
#ifdef ARCH_DIRECT_MAP_ALL
    uintptr_t frame = frame_any(0);
    uint32_t flags;

    if (frame >= _frames_number) {
        flags = spin_lock_irqsave(&frame_lock);
        frame = frame_prev_free(_user_frames_start, _window_frames);
        if (frame >= _user_frames_start && frame < _window_frames) {
            frame_take(frame);
        } else {
            frame = _frames_number;
        }
        spin_unlock_irqrestore(&frame_lock, flags);
    }
    return frame < _frames_number ? phys_to_virt(frame * PAGE_SIZE) : 0;
#else
    return alloc_kernel_frame();
#endif
}

void free_dma64_frame(void *frame)
{
#ifdef ARCH_DIRECT_MAP_ALL
    frame_unref(virt_to_phys(frame));
#else
    free_kernel_frame(frame);
#endif
}

void paging_mark_reserved(uintptr_t frame)
{
    uint32_t flags = spin_lock_irqsave(&frame_lock);

    if (frame < _frames_number) {
        frame_take(frame);
    }
    spin_unlock_irqrestore(&frame_lock, flags);
}

void free_kernel_frame(void *frame)
{
    uint32_t flags = spin_lock_irqsave(&frame_lock);

    _kernel_frames_reserved--;
    spin_unlock_irqrestore(&frame_lock, flags);
    frame_unref(virt_to_phys(frame));
}

size_t frame_total_count(void)
{
    return _managed_frames;
}

/** One word is read and nothing scanned. A count at one moment is what
 * reclaim needs, so no lock is taken. */
size_t frame_free_count(void)
{
    return _free_frames;
}

size_t frame_free_total(void)
{
    size_t n = _free_frames;
    uint32_t c;

    for (c = 0; c < NR_CPUS; c++) {
        if (_frame_lists[c]) {
            n += list_frames(_frame_lists[c]);
        }
    }
    return n;
}

size_t frame_window_total_count(void)
{
    return _managed_window_frames;
}

/** Read without a lock, as `frame_free_count` is. */
size_t frame_window_free_count(void)
{
    return _free_window_frames;
}

size_t frame_window_free_min(void)
{
    return _free_window_min;
}

/**
 * An entry that was not present is in no processor's TLB, since x86 caches
 * no translation of a page that is not present, so a new mapping is
 * flushed on this processor alone; a changed one everywhere.
 */
void map_kernel_frame(uintptr_t va, uintptr_t phys, int writable)
{
    pte_t *e = kernel_pte(va);
    pte_t old;

    if (!e) {
        return;
    }
    old = *e;
    *e = (pte_t)(phys & ~(PAGE_SIZE - 1)) | PTE_P | (writable ? PTE_W : 0);
    if (old & PTE_P) {
        paging_flush_tlb(va);
    } else {
        arch_tlb_flush_page(va);
    }
}

void unmap_kernel_frame(uintptr_t va)
{
    unmap_kernel_frames(va, 1);
}

int unmap_kernel_frames_here(uintptr_t va, uint32_t count)
{
    uint32_t i;
    int present = 0;

    for (i = 0; i < count; i++) {
        pte_t *e = kernel_pte(va + (uintptr_t)i * PAGE_SIZE);

        if (e && (*e & PTE_P)) {
            *e = 0;
            arch_tlb_flush_page(va + (uintptr_t)i * PAGE_SIZE);
            present = 1;
        }
    }
    return present;
}

void unmap_kernel_frames(uintptr_t va, uint32_t count)
{
    if (unmap_kernel_frames_here(va, count)) {
        smp_kernel_flush(va, va + (uintptr_t)count * PAGE_SIZE);
    }
}

void paging_set_writable(page_dir_t *dir, uintptr_t addr, bool writable)
{
    pte_t *e = user_pte(dir, addr);

    if (!e || !(*e & PTE_P)) {
        return;
    }
#if MMU_HUGE
    huge_split(dir, addr);
#endif
    if (writable) {
        *e |= PTE_W;
    } else {
        *e &= ~(pte_t)PTE_W; /* read-only for both user and kernel */
    }
    paging_flush_dir(dir, addr);
}

void paging_set_exec(page_dir_t *dir, uintptr_t addr, bool exec)
{
    pte_t *e = user_pte(dir, addr);

    if (!e || !(*e & PTE_P)) {
        return;
    }
#if MMU_HUGE
    huge_split(dir, addr);
#endif
    *e &= ~(pte_t)PTE_NOEXEC;
    if (!exec) {
        *e |= PTE_NOEXEC;
    }
    paging_flush_dir(dir, addr);
}

pte_t paging_prot_bits(uint32_t prot)
{
    pte_t bits = PTE_NOEXEC;

    if (prot & VM_PROT_EXEC) {
        bits = 0;
    }
#if PTE_PKEY_SHIFT
    bits |= ((pte_t)VM_PROT_KEY(prot) << PTE_PKEY_SHIFT) & (pte_t)PTE_PKEY;
#endif
    return bits;
}

void paging_flush_tlb(uintptr_t addr)
{
    paging_flush_dir(_curr_dir, addr);
}

void paging_flush_dir(const page_dir_t *dir, uintptr_t addr)
{
    if (addr < USER_ADDR_MIN || addr >= USER_ADDR_MAX) {
        addr &= ~(uintptr_t)(PAGE_SIZE - 1);
        arch_tlb_flush_page(addr);
        smp_kernel_flush(addr, addr + PAGE_SIZE);
        return;
    }
    addr &= ~(uintptr_t)(PAGE_SIZE - 1);
    paging_flush_range(dir, addr, addr + PAGE_SIZE);
}

void paging_flush_range(const page_dir_t *dir, uintptr_t start, uintptr_t end)
{
    uintptr_t va;

    if (start >= end) {
        return;
    }
    if ((end - start) / PAGE_SIZE > PAGING_FLUSH_CEILING) {
        if (dir == _curr_dir) {
            arch_space_load(arch_space_root());
        }
        smp_tlb_shootdown(dir, CPU_TLB_ALL, 0);
        return;
    }
    if (dir == _curr_dir) {
        for (va = start; va < end; va += PAGE_SIZE) {
            arch_tlb_flush_page(va);
        }
    }
    smp_tlb_shootdown(dir, start, end);
}

/*
 * The span of user pages of `dir` whose entries a walk changed, which one
 * flush drops at the walk's end (`batch_flush`) instead of a flush for each
 * page; `lo` equal to `hi` is an empty span. With `late` not NULL the span
 * is the whole of user space, and its flush answers the first `takes` of
 * that space's takes by reclaim (`batch_late`).
 */
struct flush_batch {
    const page_dir_t *dir;
    uintptr_t lo, hi;
    struct mm *late;
    uint32_t takes;
};

/** Start an empty batch for `dir`. */
static void batch_start(struct flush_batch *b, const page_dir_t *dir)
{
    b->dir = dir;
    b->lo = b->hi = 0;
    b->late = NULL;
    b->takes = 0;
}

/** Add the page `va` to the span of `b`. */
static void batch_add(struct flush_batch *b, uintptr_t va)
{
    va &= ~(uintptr_t)(PAGE_SIZE - 1);
    if (b->lo == b->hi) {
        b->lo = va;
        b->hi = va + PAGE_SIZE;
        return;
    }
    if (va < b->lo) {
        b->lo = va;
    }
    if (va + PAGE_SIZE > b->hi) {
        b->hi = va + PAGE_SIZE;
    }
}

/**
 * Have the flush of `b`, the batch of a change of the entries of `mm`, drop
 * every translation of the space when reclaim has taken entries of it since
 * the last such flush and left theirs to its own batch (`struct
 * unmap_batch`). The walk finds a swap entry or none in such a place and
 * would flush nothing for it, while a processor, the caller's too, may still
 * hold the page's translation, a writable one of anonymous memory: a store
 * through it after munmap, MADV_DONTNEED, mprotect, mremap or fork would go
 * to a frame that is about to be freed or that a child shares. Linux asks
 * the same at the start of each such walk of a table
 * (flush_tlb_batched_pending, mm/rmap.c:748, called in mm/memory.c:1872,
 * mm/mprotect.c:295 and mm/mremap.c:257 of 6.18.67), and its fork always
 * flushes the parent whole (mm/mmap.c:1867). Nothing is flushed for takes
 * while no batch has a flush to make, which one read tells. A caller that
 * holds the regions' lock to write, which keeps reclaim from the space, asks
 * before its walk or after it. One that holds it only to read asks after its
 * walk and before the flush: a take whose entry the walk found empty, or a
 * swap entry, is counted by then, under the page-table lock it was made in.
 */
static void batch_late(struct flush_batch *b, struct mm *mm)
{
    uint32_t lock, takes;
    int due;

    if (late_batches == 0) {
        return;
    }
    lock = mm_ptl_lock(mm);
    takes = mm->late;
    due = takes != mm->late_flushed;
    mm_ptl_unlock(mm, lock);
    if (due) {
        b->lo = USER_ADDR_MIN;
        b->hi = USER_ADDR_MAX;
        b->late = mm;
        b->takes = takes;
    }
}

/** Drop the translations of the span of `b` and empty it. The takes the
 * flush answers are those counted before it, so one that came during it
 * keeps the space due for another. */
static void batch_flush(struct flush_batch *b)
{
    uint32_t lock;

    paging_flush_range(b->dir, b->lo, b->hi);
    b->lo = b->hi = 0;
    if (b->late) {
        lock = mm_ptl_lock(b->late);
        b->late->late_flushed = b->takes;
        mm_ptl_unlock(b->late, lock);
        b->late = NULL;
    }
}

/**
 * Queue a prepared copy before waiting for ptl. The first waiter to take
 * ptl detaches the current list under cow_lock and revalidates each entry
 * under ptl, as page_change_begin does for a single copy. No notifier may
 * be registered: if one appeared while the copies waited, all retry via
 * the notice path. The regions' read locks keep the tables and regions
 * alive. Each waiter keeps interrupts off until it has read its result,
 * so its stack record remains live and the queue is bounded by the number
 * of processors. No one waits for ptl with cow_lock held.
 *
 * All changed entries, reverse maps and counts stay under ptl until one
 * flush covers them, and no copy may be stored to before it (`cow_allow`).
 * A processor may retain an old translation until that
 * flush, so each caller retains the replaced mapping's reference until
 * it reads its result under ptl. Readers under ptl see each change after
 * invalidation; readers without ptl have the same entry and TLB rules as
 * for a single copy. Waiters for ptl service shootdown requests as usual.
 * Return 1 for a completed copy or -1 to resolve the entry again.
 */
static int cow_copy_batch(struct mm *mm, struct cow_copy *copy)
{
    uint32_t irq = kirq_save(), lock;
    struct cow_copy *c, *first;
    struct flush_batch b;

    copy->result = 0;
    spin_lock(&mm->cow_lock);
    copy->next = mm->cow_pending;
    mm->cow_pending = copy;
    spin_unlock(&mm->cow_lock);

    lock = mm_ptl_lock(mm);
    if (!copy->result) {
        spin_lock(&mm->cow_lock);
        first = mm->cow_pending;
        mm->cow_pending = NULL;
        spin_unlock(&mm->cow_lock);
        batch_start(&b, mm->dir);
        for (c = first; c; c = c->next) {
            c->result = -1;
            if (mm->notify) {
                continue;
            }
#if MMU_HUGE
            huge_split(mm->dir, c->addr);
#endif
            if (*(volatile pte_t *)c->entry != c->old) {
                continue;
            }
            cow_install(mm->dir, c);
            batch_add(&b, c->addr);
            c->result = 1;
        }
        batch_flush(&b);
        for (c = first; c; c = c->next) {
            if (c->result > 0) {
                cow_allow(c);
            }
        }
    }
    mm_ptl_unlock(mm, lock);
    kirq_restore(irq);
    return copy->result;
}

/** Add `n` to the word of `frame`, references or a pin (FRAME_PIN_BIAS): 1,
 * or 0 for a frame past the table, a free one, a state word or one with no
 * room for as many, which stays as it is. */
static int frame_hold(uintptr_t frame, uint32_t n)
{
    uint32_t was;

    if (frame >= _frames_number) {
        return 0;
    }
    do {
        was = refs_word(frame);
        if (was == 0 || was >= FRAME_REF_MAX - n) {
            return 0;
        }
    } while (arch_atomic_cmpxchg(&_frames[frame], was, was + n) != was);
    return 1;
}

/**
 * Take `n` from the word of `frame`, a reference or a pin (FRAME_PIN_BIAS)
 * that the caller gives up, and return what is left. When it was the last,
 * `*last` is set and the word becomes FRAME_LISTED in the same step, so that
 * no other processor holds or finds the frame before the caller frees it
 * (`frames_free`). A frame past the table or free answers 0, and a word below
 * `n` or of an absent frame is returned as it is; nothing changes then.
 */
static uint32_t frame_drop(uintptr_t frame, uint32_t n, int *last)
{
    uint32_t was;

    *last = 0;
    if (frame >= _frames_number) {
        return 0;
    }
    do {
        was = refs_word(frame);
        if (was < n || was >= FRAME_REF_MAX) {
            return was == FRAME_LISTED ? 0 : was;
        }
    } while (arch_atomic_cmpxchg(&_frames[frame], was, was == n ? FRAME_LISTED : was - n) != was);
    *last = was == n;
    return was - n;
}

void frame_ref(uintptr_t phys)
{
    (void)frame_get(phys);
}

int frame_get(uintptr_t phys)
{
    return frame_hold(phys / PAGE_SIZE, 1);
}

void frame_ref_some(const uintptr_t *phys, uint32_t which, uint32_t refs)
{
    for (; which != 0; which >>= 1, phys++) {
        if (which & 1u) {
            (void)frame_hold(*phys / PAGE_SIZE, refs);
        }
    }
}

/** A frame at FRAME_REF_MAX - FRAME_PIN_BIAS or above has no room for one
 * more pin below the state words. */
int frame_pin(uintptr_t phys)
{
    return frame_hold(phys / PAGE_SIZE, FRAME_PIN_BIAS) ? 0 : -1;
}

void frame_unpin(uintptr_t phys)
{
    uintptr_t frame = phys / PAGE_SIZE;
    int last;

    (void)frame_drop(frame, FRAME_PIN_BIAS, &last);
    if (last) {
        frames_free(&frame, 1);
    }
}

/** The references of `frame` that are not pins: its mappings, and the
 * table of a file's pages that keeps one. 0 for one past the table or a
 * state word. */
static uint32_t frame_maps(uintptr_t frame)
{
    uint32_t word = frame < _frames_number ? refs_word(frame) : FRAME_ABSENT;

    return word >= FRAME_REF_MAX ? 0 : word % FRAME_PIN_BIAS;
}

/**
 * Whether the frame at `phys`, which a private entry of the region `r` maps,
 * may be stored into where it stands: no other mapping has it, whatever pins
 * it has. A page that its file lends (`share`) and that is no private copy is
 * the entry's own only when its word is that one reference, since the
 * mappings of a file's page have no bound below FRAME_PIN_BIAS and may read
 * as pins (`frame_maps`), as Linux reuses only an anonymous page.
 */
static int frame_own(const vma_t *r, uintptr_t phys)
{
    if (frame_maps(phys / PAGE_SIZE) > 1) {
        return 0;
    }
    return !r || !r->file || !r->file->share || !frame_pinned(phys) || frame_is_anon(phys);
}

int frame_pinned(uintptr_t phys)
{
    uintptr_t frame = phys / PAGE_SIZE;
    uint32_t word = frame < _frames_number ? refs_word(frame) : 0;

    return word >= FRAME_PIN_BIAS && word < FRAME_REF_MAX;
}

uint32_t frame_unref(uintptr_t phys)
{
    uintptr_t frame = phys / PAGE_SIZE;
    uint32_t left;
    int last;

    left = frame_drop(frame, 1, &last);
    if (last) {
        frames_free(&frame, 1);
    }
    return left;
}

#if MMU_HUGE
/** A pair one of whose frames is still held, or that lies in the window,
 * goes back a frame at a time. */
void free_frame_pair(uintptr_t phys)
{
    struct frame_list *l;
    uintptr_t frame[2];
    uint32_t flags;
    int last[2], i, kept = 0;

    for (i = 0; i < 2; i++) {
        frame[i] = phys / PAGE_SIZE + (uintptr_t)i;
        (void)frame_drop(frame[i], 1, &last[i]);
    }
    if (last[0] && last[1] && frame[0] >= _window_frames) {
        flags = kirq_save();
        l = _frame_lists[arch_cpu_id()];
        if (l) {
            frames_forget(frame, 2);
            spin_lock(&l->lock);
            if (l->pairs >= _list_pairs) {
                pairs_give(l, (_list_pairs + 1u) / 2u);
            }
            l->pair[l->pairs++] = (uint32_t)frame[0];
            spin_unlock(&l->lock);
            kept = 1;
        }
        kirq_restore(flags);
    }
    for (i = 0; !kept && i < 2; i++) {
        if (last[i]) {
            frames_free(&frame[i], 1);
        }
    }
}
#endif

/** `frame_unref` of the `n` frames `phys`, at most RMAP_RUN, which frees
 * those whose last reference it was together, as Linux's folios_put does. */
static void frame_unref_run(const uintptr_t *phys, uint32_t n)
{
    uintptr_t gone[RMAP_RUN];
    uint32_t i, got = 0;
    int last;

    for (i = 0; i < n; i++) {
        (void)frame_drop(phys[i] / PAGE_SIZE, 1, &last);
        if (last) {
            gone[got++] = phys[i] / PAGE_SIZE;
        }
    }
    if (got != 0) {
        frames_free(gone, got);
    }
}

/** Take out the records of the `n` entries `m` of `dir`, at most RMAP_RUN,
 * and then drop the reference each held on its frame. */
static void entries_gone(page_dir_t *dir, const struct rmap_old *m, uint32_t n)
{
    uintptr_t phys[RMAP_RUN];
    uint32_t i;

    if (n == 0) {
        return;
    }
    rmap_remove_run(dir, m, n);
    for (i = 0; i < n; i++) {
        phys[i] = m[i].phys;
    }
    frame_unref_run(phys, n);
}

int paging_free_table(page_dir_t *dir, uintptr_t phys, pte_t *table, uintptr_t va)
{
    struct rmap_old gone[RMAP_RUN];
    uint32_t i, n = 0;
    int changed = 0;

    for (i = 0; i < MMU_TABLE_ENTRIES; i++) {
        pte_t pte = table[i];

        if (pte == 0) {
            continue;
        }
        if (PTE_IS_SWAP(pte)) {
            swap_entry_free(pte);
            table[i] = 0;
            continue;
        }
        if (!PTE_MAPPED(pte) || !(pte & (PTE_U | PTE_NONE))) {
            continue;
        }
        table[i] = 0;
        changed = 1;
        if (PTE_ADDR(pte) != 0 && PTE_ADDR(pte) != phys) {
            gone[n].va = va + (uintptr_t)i * PAGE_SIZE;
            gone[n].phys = PTE_ADDR(pte);
            if (++n == RMAP_RUN) {
                entries_gone(dir, gone, n);
                n = 0;
            }
        }
    }
    entries_gone(dir, gone, n);
    return changed;
}

/** `map_user_frame`, whose frame joins the page list `list` (rmap.h), or
 * no list and no record for -1, with its first mapping. */
static int map_user_frame_on(page_dir_t *dir, uintptr_t virt, uintptr_t phys, pte_t flags, int kind,
                             int list)
{
    pte_t *table;
    pte_t old;

    virt &= ~(PAGE_SIZE - 1);
    table = mmu_user_table(dir, virt, 1);
    if (!table) {
        return -1;
    }
#if MMU_HUGE
    huge_split(dir, virt);
#endif

    old = table[MMU_INDEX(virt)];
    table[MMU_INDEX(virt)] = PTE_ADDR((pte_t)phys) | (flags & (pte_t)PTE_FLAGS);
    if (PTE_IS_SWAP(old)) {
        swap_entry_free(old);
        mm_swap_add(dir, -1);
    }
    rmap_entry(dir, virt, old, table[MMU_INDEX(virt)], list);
    rss_count(dir, kind, pte_resident(PTE_ADDR((pte_t)phys) | flags) - pte_resident(old));
    /* x86 caches no translation of an entry that is not present. */
    if (old & PTE_P) {
        paging_flush_dir(dir, virt);
    }
    return 0;
}

int map_user_frame(page_dir_t *dir, uintptr_t virt, uintptr_t phys, pte_t flags, int kind)
{
    return map_user_frame_on(dir, virt, phys, flags, kind,
                             kind == MM_RSS_FILE ? RMAP_FILE : RMAP_ANON);
}

/** Limit the two user-frame refusal messages together to ten in five
 * seconds. */
static int user_refusal_log(void)
{
    static struct spinlock lock = SPINLOCK_INIT_NAMED("user_refusal_log");
    static uint64_t since;
    static uint32_t count;
#ifdef RACH2_HOSTTEST
    uint64_t now = 0;
#else
    uint64_t now = tick_count();
#endif
    uint32_t flags = spin_lock_irqsave(&lock);
    int log;

    if (now - since >= 5u * TICK_HZ) {
        since = now;
        count = 0;
    }
    log = count < 10u;
    if (log) {
        count++;
    }
    spin_unlock_irqrestore(&lock, flags);
    return log;
}

/** `alloc_user_frame`, for a frame that `anon` marks as anonymous memory or
 * a private copy from the start, as `frame_make_anon` marks one in use, or
 * `alloc_swapin_frame` for a `group` that is not 0. */
static uintptr_t user_frame(int anon, int group)
{
    uintptr_t frame;
    int charge;

    if (!mem_may_take(1)) {
        if (user_refusal_log()) {
            klog(KLOG_WARN, "vm",
                 "user page: refused: free frames are the reserve's, pid %d, %ld free",
                 current_proc ? (int)current_proc->pid : 0, (long)frame_free_count());
        }
        if (current_proc) {
            current_proc->frame_refused = 1;
        }
        return 0;
    }
    charge = mem_charge_swapin(group);
    if (charge < 0) {
        current_proc->frame_refused = 1;
        return 0;
    }
    frame = framefail_now() ? _frames_number : frame_any(anon);
    if (frame < _frames_number) {
        if (_frame_charge) {
            _frame_charge[frame] = (uint16_t)charge;
        }
    } else {
        mem_uncharge(charge, 1);
        if (user_refusal_log()) {
            klog(KLOG_ERR, "vm", "user page: no free frames available, free %ld, pid %d",
                 (long)frame_free_count(), current_proc ? current_proc->pid : 0);
        }
        mem_frames_ran_out();
        if (current_proc) {
            current_proc->frame_refused = 1;
        }
        return 0;
    }
    return frame * PAGE_SIZE;
}

/** Allocate and charge a user frame, marking a refusal for the fault path. */
uintptr_t alloc_user_frame(void)
{
    return user_frame(0, 0);
}

uintptr_t alloc_swapin_frame(int group)
{
    return user_frame(0, group);
}

/** The table is made first: one that cannot be had then leaves no frame
 * to give back. */
uintptr_t alloc_user_page(page_dir_t *dir, uintptr_t virt_addr)
{
    uintptr_t phys_addr;
    pte_t *table;
    pte_t old;

    virt_addr &= ~(PAGE_SIZE - 1);

    table = mmu_user_table(dir, virt_addr, 1);
    if (!table) {
        return 0;
    }
    phys_addr = alloc_user_frame();
    if (phys_addr == 0) {
        return 0;
    }
#if MMU_HUGE
    huge_split(dir, virt_addr);
#endif

    frame_make_anon(phys_addr);
    old = table[MMU_INDEX(virt_addr)];
    table[MMU_INDEX(virt_addr)] = (pte_t)phys_addr | PTE_P | PTE_W | PTE_U;
    rmap_entry(dir, virt_addr, old, table[MMU_INDEX(virt_addr)], RMAP_ANON);
    rss_count(dir, MM_RSS_ANON, 1 - ((old & PTE_P) ? pte_resident(old) : 0));
    if (old & PTE_P) {
        paging_flush_dir(dir, virt_addr);
    }

    return phys_addr;
}

/*
 * The entries an unmap visits, an absent span of the directory counting as
 * one, before it flushes the pages it marked and frees their frames: 2048
 * pages, 8 MiB, rounded up to a whole leaf table, so that an unmap of 4 GiB
 * is 512 flushes. Linux's zap gives way after each page table
 * (zap_pmd_range's cond_resched) and flushes when its gather of pages fills
 * (tlb_flush_mmu).
 */
#ifndef ZAP_BATCH /* a host test's model has fewer tables */
#define ZAP_BATCH 2048u
#endif

/* The walk of one unmap (`unmap_user_range_as`), which `zap_mark` moves on
 * batch by batch. `like` is the region of every page, or NULL for each
 * page's own, and `hint` the region of the last page counted
 * (`rss_region`); [lo, hi) is the span of the batch's marked pages, for
 * `zap_free`. */
struct zap {
    struct mm *mm;
    const struct vma *like;
    const vma_t *hint;
    struct flush_batch b; /* the batch's pages that were present */
    uintptr_t at, end;    /* where the walk is, and where it ends */
    uintptr_t lo, hi;
};

/**
 * Mark the entries of [`z->at`, `z->end`) that hold a page as going, for
 * `unmap_user_range_as`, until `ZAP_BATCH` entries have been visited, and
 * leave `z->at` where the walk stopped, at a leaf table's boundary or the
 * end. Each
 * present page is added to `z->b`, and the span of the pages marked to
 * [`z->lo`, `z->hi`). A swap entry gives its slot back at once: the frame
 * it had goes only after the flush of the batch that took it, and a
 * translation left of it is dropped by the walk's own flush, which asks
 * `batch_late` after this.
 * The caller holds the space's lock as `unmap_user_range_as` says.
 */
static void zap_mark(struct zap *z)
{
    page_dir_t *dir = z->mm->dir;
    uintptr_t addr, next;
    uint32_t visited = 0;

    for (addr = z->at; addr < z->end && visited < ZAP_BATCH; addr = next) {
        pte_t *table = user_span(dir, addr, z->end, &next);
        long gone[MM_RSS_KINDS] = {0, 0, 0};
        long swapped = 0;
        uint32_t lock;

        if (!table) {
            visited++;
            continue;
        }
        visited += (uint32_t)((next - addr) / PAGE_SIZE);
        lock = mm_ptl_lock(z->mm);
#if MMU_HUGE
        huge_split(dir, addr);
#endif
        for (; addr < next; addr += PAGE_SIZE) {
            pte_t *e = &table[MMU_INDEX(addr)];

            if (PTE_IS_SWAP(*e)) {
                swap_entry_free(*e);
                *e = 0;
                swapped++;
                continue;
            }
            if (!PTE_MAPPED(*e)) {
                continue;
            }
            if (*e & PTE_P) {
                batch_add(&z->b, addr); /* a PROT_NONE entry is in no TLB */
            }
            gone[rss_kind(z->like ? z->like : rss_region(z->mm, addr, &z->hint), PTE_ADDR(*e))] -=
                pte_resident(*e);
            rmap_entry(dir, addr, *e, 0, RMAP_ANON);
            *e = PTE_ADDR(*e) | PTE_NONE | PTE_U;
            z->lo = addr < z->lo ? addr : z->lo;
            z->hi = addr + PAGE_SIZE;
        }
        mm_resident_add(dir, gone);
        mm_swap_add(dir, -swapped);
        mm_ptl_unlock(z->mm, lock);
    }
    z->at = addr;
}

/** Clear each entry of [lo, hi) of `dir` that `zap_mark` marked going and
 * drop its frame's reference, once its translation has been flushed
 * everywhere. */
static void zap_free(page_dir_t *dir, uintptr_t lo, uintptr_t hi)
{
    uintptr_t addr, next, gone[RMAP_RUN];
    uint32_t n = 0;

    for (addr = lo; addr < hi; addr = next) {
        pte_t *table = user_span(dir, addr, hi, &next);

        for (; table && addr < next; addr += PAGE_SIZE) {
            pte_t *e = &table[MMU_INDEX(addr)];

            if (PTE_GOING(*e)) {
                gone[n] = PTE_ADDR(*e);
                *e = 0;
                if (gone[n] != 0 && ++n == RMAP_RUN) {
                    frame_unref_run(gone, n);
                    n = 0;
                }
            }
        }
    }
    if (n != 0) {
        frame_unref_run(gone, n);
    }
}

/**
 * Two walks for each batch of the range: the first marks each entry that
 * holds a page, present or PROT_NONE, as one going (PTE_GOING), which takes
 * its present bit and leaves its frame in it, and the second, after the
 * batch's one flush, clears those entries and drops their frames. So no
 * processor can reach a frame after it is freed, and a batch costs one
 * shootdown, not one a page. The caller holds the space's lock to write, or
 * the space is no thread's, so no fault installs an entry meanwhile, or
 * holds it to read for a zap (`paging_zap_spaces`); a walk under the lock to
 * read takes a marked entry for one not present, and reclaim takes none.
 * The walk runs under those locks alone, as Linux's zap runs under mmap_lock
 * and the page tables' locks (mm/memory.c): a page may go in the middle of
 * any copy the kernel makes of it, which then ends there (usercopy.h). A
 * batch is `ZAP_BATCH` entries, after which the walk flushes, frees and
 * gives way to the tick's switch (`sched_give_way`) before the next, as
 * Linux's zap_pte_range flushes and frees each full gather. Each table's
 * entries are marked under the page-table lock, which a fault of a space
 * held to read changes an entry and its count under (`rss_change`), and
 * each page goes, under that lock, from the count of the kind its region
 * gave it (`rss_kind`), the live or detached region that holds it
 * (`rss_region`) or `like`, while its entry still names its frame.
 */
void unmap_user_range_as(struct mm *mm, uintptr_t start, uintptr_t end, const struct vma *like)
{
    struct zap z;

    if (!mm || !mm->dir) {
        return;
    }
    z.mm = mm;
    z.like = like;
    z.hint = NULL;
    z.at = start;
    z.end = end;
    do {
        z.lo = end;
        z.hi = start;
        batch_start(&z.b, mm->dir);
        zap_mark(&z);
        batch_late(&z.b, mm);
        batch_flush(&z.b);
        zap_free(mm->dir, z.lo, z.hi);
        if (z.at < end) {
            sched_give_way();
        }
    } while (z.at < end);
}

void unmap_user_range(struct mm *mm, uintptr_t start, uintptr_t end)
{
    unmap_user_range_as(mm, start, end, NULL);
}

/**
 * Write-lock `mm`, a space with a user, for `paging_zap_where`, unless the
 * caller holds its regions' lock already: to write, or only to read, which a
 * zap cannot wait for, so that the space is zapped as it stands. Returns
 * whether this call took a hold to give back.
 */
static int zap_lock(struct mm *mm)
{
    if (mmap_held(mm, 0)) {
        return 0;
    }
    mmap_write_lock(mm);
    return 1;
}

/** A number for a walk of the spaces that no other walk has, from the last
 * one given, `*last` (`SPACE_MARK_NEXT`). Two walks at once each write their
 * own number into the spaces, so that one may come to a space twice, once for
 * another of its threads, and passes none over. */
static uint32_t walk_number(volatile unsigned int *last)
{
    uint32_t was;

    do {
        was = *last;
    } while (arch_atomic_cmpxchg(last, was, SPACE_MARK_NEXT(was)) != was);
    return SPACE_MARK_NEXT(was);
}

/* The number of the last walk of `paging_zap_where` (`walk_number`). */
static volatile unsigned int zap_walks;

/**
 * Take write access from every present entry of [start, end) of `mm`, for
 * `paging_wrprotect_spaces`, adding each page changed to `b`, which the
 * caller flushes once for the space (`walk_space`). Each table's entries
 * change under the page-table lock, so a fault of a space the caller holds
 * only to read changes none of them meanwhile.
 */
static void wrprotect_user_range(struct mm *mm, struct flush_batch *b, uintptr_t start,
                                 uintptr_t end)
{
    uintptr_t addr, next;
    uint32_t lock;

    for (addr = start; addr < end; addr = next) {
        pte_t *table = user_span(mm->dir, addr, end, &next);

        if (!table) {
            continue;
        }
        lock = mm_ptl_lock(mm);
#if MMU_HUGE
        huge_split(mm->dir, addr);
#endif
        for (; addr < next; addr += PAGE_SIZE) {
            pte_t *e = &table[MMU_INDEX(addr)];

            if ((*e & (PTE_P | PTE_W)) == (PTE_P | PTE_W)) {
                *e &= ~(pte_t)PTE_W;
                batch_add(b, addr);
            }
        }
        mm_ptl_unlock(mm, lock);
    }
}

/**
 * Change each region of `mm` that `match` picks, for `paging_zap_where`,
 * `paging_zap_spaces` and `paging_wrprotect_spaces`: unmap
 * it for MMN_TRUNCATE, once its private copies have given it an anonymous
 * identity (`mm_note_anon`), which Linux's region keeps after truncation,
 * or take write access from it for MMN_PROTECT. A
 * write-protecting walk counts the space under way once, from before its
 * first region's notice to after its one flush. The caller holds the space's
 * regions' lock to write, or to read when its own caller held it so, and has
 * moved the space's count of zaps (`paging_zap_note`) under the page-table
 * lock, under which a fault that gives a shared page write access or maps a
 * device object's reads it again before its entry (`install_entry`,
 * `shared_mkwrite`), so that a fault whose file's `mkwrite` or whose
 * object's `page` ran before this walk makes no such entry after it.
 */
static void walk_space(struct mm *mm,
                       int (*match)(const struct vma *r, void *arg, uintptr_t *lo, uintptr_t *hi),
                       void *arg, int event)
{
    struct flush_batch b;
    const vma_t *r;
    uintptr_t lo, hi;
    int begun = 0;

    for (r = vm_first(&mm->vm); r; r = vm_next(r)) {
        if (!match(r, arg, &lo, &hi)) {
            continue;
        }
        if (event == MMN_TRUNCATE) {
            mm_note_anon(mm, lo, hi);
            mmn_change_begin(mm);
            mmn_notify(mm, event, lo, hi);
            unmap_user_range(mm, lo, hi);
            mmn_change_end(mm);
            continue;
        }
        if (!begun) {
            mmn_change_begin(mm);
            batch_start(&b, mm->dir);
            begun = 1;
        }
        mmn_notify(mm, event, lo, hi);
        wrprotect_user_range(mm, &b, lo, hi);
    }
    if (begun) {
        batch_flush(&b);
        mmn_change_end(mm);
    }
}

/*
 * Each thread of a process has its own record on the process list and the
 * address space of its process; the walk changes each space once, the first
 * time it meets it, and passes it for the threads after, as Linux's
 * unmap_mapping_range visits each region that maps the object once
 * (mm/memory.c:3755-3774): QEMU's space, which a VM's threads share, would
 * otherwise be walked region by region for each of its dozen threads. Each
 * space is changed under its regions' lock held to write (`zap_lock`), and its
 * count of zaps moves, so that a fault that let the lock go across a file's or
 * a device's operation maps no page taken back meanwhile.
 *
 * One pass is enough, since the caller's object gives none of the pages any
 * more. A child whose fork copied entries the walk had still to take is met
 * after its parent: its record joined the end of the process list before the
 * copy began, and its space is there before the parent's lock goes
 * (`fork_mm`), for which the walk waited. A program that execs has a new
 * space, without such entries.
 */
void paging_zap_where(int (*match)(const struct vma *r, void *arg, uintptr_t *lo, uintptr_t *hi),
                      void *arg)
{
    struct space_walk w;
    struct mm *mm;
    int taken;

    space_walk_begin(&w, offsetof(struct mm, zap_walk), walk_number(&zap_walks), mm_put_async);
    while ((mm = space_walk_next(&w)) != NULL) {
        taken = zap_lock(mm);
        paging_zap_note(mm);
        walk_space(mm, match, arg, MMN_TRUNCATE);
        if (taken) {
            mmap_unlock(mm);
        }
    }
}

/** The part of the region `r` that maps the pages `first` to `end - 1` of
 * its file or object, in `*lo` and `*hi`: 1, or 0 when it maps none. */
static int region_part(const vma_t *r, uint32_t first, uint32_t end, uintptr_t *lo, uintptr_t *hi)
{
    uint32_t last = r->pgoff + (uint32_t)((r->end - r->start) / PAGE_SIZE);
    uint32_t from = r->pgoff > first ? r->pgoff : first;
    uint32_t to = last < end ? last : end;

    if (from >= to) {
        return 0;
    }
    *lo = r->start + (uintptr_t)(from - r->pgoff) * PAGE_SIZE;
    *hi = r->start + (uintptr_t)(to - r->pgoff) * PAGE_SIZE;
    return 1;
}

/** What `paging_zap_device` unmaps: its object, and pages `first` to `end`
 * of it. */
struct zap_device {
    const void *obj;
    uint32_t first, end;
};

/** The `paging_zap_where` match of `paging_zap_device`: the part of the
 * region `r` that maps the pages of `arg`, a `struct zap_device`. */
static int zap_device_match(const vma_t *r, void *arg, uintptr_t *lo, uintptr_t *hi)
{
    const struct zap_device *z = arg;

    return vm_device_object(r->file) == z->obj && region_part(r, z->first, z->end, lo, hi);
}

void paging_zap_device(const void *obj, uint32_t pgoff, uint32_t count)
{
    struct zap_device z;

    if (!obj) {
        return;
    }
    z.obj = obj;
    z.first = pgoff;
    z.end = count > 0xFFFFFFFFu - pgoff ? 0xFFFFFFFFu : pgoff + count;
    paging_zap_where(zap_device_match, &z);
}

/**
 * Change each space on the list `s` once, for `paging_zap_spaces`,
 * `paging_cut_spaces` and `paging_wrprotect_spaces`, as `walk_space` does with
 * `match` and `event`; `*seen`, in `arg`, is what `match` sets when a region of
 * the space keeps the list. No lock is held from one space to the next but the
 * caller's own, and none is needed: a space keeps its place on the list
 * (`spaces_take`), and one that joins behind the walk does so before it asks
 * the object for a page or the file for a mark (`spaces_join`), which waits for
 * the caller's lock, or looks at a size the caller set before, and then finds
 * what the change left. The child of a fork joins with entries it has already,
 * at a place after its parent's, for whose lock this waits until the child is
 * there (`paging_spaces_fork`), so a walk that finds the parent's entries finds
 * the child's too. Each is changed under its regions' lock held to write,
 * unless the caller holds it, and leaves the list under that lock when no
 * region of it keeps the list or its last user has gone. A fault that let the
 * lock go before the walk took it met the space on the list, and the count of
 * zaps, moved here for each space, has it begin again and join once more.
 */
static void walk_listed(struct vm_spaces *s,
                        int (*match)(const struct vma *r, void *arg, uintptr_t *lo, uintptr_t *hi),
                        void *arg, int *seen, int event)
{
    struct mm *mm, *gone;
    uint32_t i, flags;
    int taken;

    for (i = 0;; i++) {
        flags = spin_lock_irqsave(&s->lock);
        while (i < s->count && !s->mm[i]) {
            i++;
        }
        mm = i < s->count ? s->mm[i] : NULL;
        if (mm) {
            mm_hold(mm);
        }
        spin_unlock_irqrestore(&s->lock, flags);
        if (!mm) {
            return;
        }
        taken = !mmap_held(mm, 0);
        if (taken) {
            mmap_write_lock(mm);
        }
        paging_zap_note(mm);
        *seen = 0;
        if (mm->dir) {
            walk_space(mm, match, arg, event);
        }
        gone = NULL;
        flags = spin_lock_irqsave(&s->lock);
        if (!*seen && i < s->count && s->mm[i] == mm) {
            gone = spaces_take(s, i);
        }
        spin_unlock_irqrestore(&s->lock, flags);
        if (taken) {
            mmap_unlock(mm);
        }
        mm_unhold(gone);
        mm_unhold(mm);
    }
}

/** What `paging_zap_spaces` unmaps in a space: each region of an object of
 * the list `s`, whole, or with `z.obj` set the part `zap_device_match`
 * picks; `seen` says a region of an object of the list was met. */
struct zap_listed {
    const struct vm_spaces *s;
    struct zap_device z;
    int seen;
};

/** The `walk_space` match of `paging_zap_spaces`, given a `struct
 * zap_listed`. */
static int zap_listed_match(const vma_t *r, void *arg, uintptr_t *lo, uintptr_t *hi)
{
    struct zap_listed *l = arg;

    if (vm_device_spaces(r->file) != l->s) {
        return 0;
    }
    l->seen = 1;
    if (l->z.obj) {
        return zap_device_match(r, &l->z, lo, hi);
    }
    *lo = r->start;
    *hi = r->end;
    return 1;
}

void paging_zap_spaces(struct vm_spaces *s, const void *obj, uint32_t pgoff, uint32_t count)
{
    struct zap_listed l;

    l.s = s;
    l.z.obj = obj;
    l.z.first = pgoff;
    l.z.end = count > 0xFFFFFFFFu - pgoff ? 0xFFFFFFFFu : pgoff + count;
    walk_listed(s, zap_listed_match, &l, &l.seen, MMN_TRUNCATE);
}

/** What `paging_cut_spaces` unmaps in a space: the pages from `first` on of
 * the file in memory whose list is `s`; `seen` says a region of it was met. */
struct cut_listed {
    const struct vm_spaces *s;
    uint32_t first;
    int seen;
};

/** The `walk_space` match of `paging_cut_spaces`, given a `struct
 * cut_listed`: the part of the region `r` that maps the cut pages. */
static int cut_listed_match(const vma_t *r, void *arg, uintptr_t *lo, uintptr_t *hi)
{
    struct cut_listed *l = arg;
    uintptr_t pages = (r->end - r->start) / PAGE_SIZE;

    if (!r->file || r->file->cut_spaces != l->s) {
        return 0;
    }
    l->seen = 1;
    if (r->pgoff < l->first && pages <= l->first - r->pgoff) {
        return 0;
    }
    *lo = r->pgoff < l->first ? r->start + (uintptr_t)(l->first - r->pgoff) * PAGE_SIZE : r->start;
    *hi = r->end;
    return 1;
}

void paging_cut_spaces(struct vm_spaces *s, uint32_t first)
{
    struct cut_listed l;

    l.s = s;
    l.first = first;
    walk_listed(s, cut_listed_match, &l, &l.seen, MMN_TRUNCATE);
}

/** What `paging_wrprotect_spaces` takes write access from in a space: the
 * pages `first` to `end - 1` of the file whose write-back list is `s`, in
 * each region whose file keeps that list; `seen` says such a region was
 * met. */
struct wb_listed {
    const struct vm_spaces *s;
    uint32_t first, end;
    int seen;
};

/** The `walk_space` match of `paging_wrprotect_spaces`, given a `struct
 * wb_listed`: the part of the region `r` that maps its pages. */
static int wb_listed_match(const vma_t *r, void *arg, uintptr_t *lo, uintptr_t *hi)
{
    struct wb_listed *l = arg;

    if (!r->file || r->file->wb_spaces != l->s) {
        return 0;
    }
    l->seen = 1;
    return region_part(r, l->first, l->end, lo, hi);
}

void paging_wrprotect_spaces(struct vm_spaces *s, uint32_t first, uint32_t end)
{
    struct wb_listed l;

    l.s = s;
    l.first = first;
    l.end = end;
    walk_listed(s, wb_listed_match, &l, &l.seen, MMN_PROTECT);
}

/** The tables of the new range are made first, so that the move cannot stop
 * half way. The caller holds the space's lock to write, which keeps faults,
 * reclaim and every other change of the entries out, and the flushes follow the
 * moves. Each entry is taken in one exchange, as Linux's move_ptes takes it
 * with ptep_get_and_clear, so that a dirty bit the processor sets for another
 * thread's store meanwhile moves with it: it tells a page stored into from one
 * of zeros (PTE_IS_ZERO), which reclaim drops. */
int paging_move_range(struct mm *mm, uintptr_t from, uintptr_t to, uintptr_t len)
{
    page_dir_t *dir = mm->dir;
    uintptr_t addr, next, end = from + len;
    struct flush_batch moved, replaced;
    const vma_t *hint = NULL;
    pte_t *table;
    long gone[MM_RSS_KINDS] = {0, 0, 0};

    for (addr = from; addr < end; addr = next) {
        for (table = user_span(dir, addr, end, &next); table && addr < next; addr += PAGE_SIZE) {
            if (table[MMU_INDEX(addr)] && !mmu_user_table(dir, to + (addr - from), 1)) {
                return -1;
            }
        }
    }
    batch_start(&moved, dir);
    batch_late(&moved, mm);
    batch_start(&replaced, dir);
    for (addr = from; addr < end; addr = next) {
#if MMU_HUGE
        uintptr_t span = addr;
        int was = 0, over = 0;
#endif

        table = user_span(dir, addr, end, &next);
#if MMU_HUGE
        if (table) {
            was = huge_split(dir, addr);
            huge_split(dir, to + (addr - from));
            huge_split(dir, to + (next - from) - 1);
        }
#endif
        for (; table && addr < next; addr += PAGE_SIZE) {
            pte_t *e = &table[MMU_INDEX(addr)];

            if (*e) {
                pte_t *dst = user_pte(dir, to + (addr - from));

                if (*dst & PTE_P) {
                    batch_add(&replaced, to + (addr - from));
#if MMU_HUGE
                    over = 1;
#endif
                }
                if (pte_resident(*dst)) {
                    gone[rss_kind(rss_region(mm, to + (addr - from), &hint), PTE_ADDR(*dst))]--;
                }
                if (PTE_IS_SWAP(*dst)) {
                    swap_entry_free(*dst);
                    mm_swap_add(dir, -1);
                }
                rmap_entry(dir, to + (addr - from), *dst, 0, RMAP_ANON);
                if (pte_resident(*e) && PTE_MAPPED(*e)) {
                    rmap_move(dir, addr, to + (addr - from), PTE_ADDR(*e));
                }
                *dst = (pte_t)arch_atomic_xchg_ptr((volatile uintptr_t *)e, 0);
                if (*dst & PTE_P) {
                    batch_add(&moved, addr);
                }
            }
        }
#if MMU_HUGE
        if (was && HUGE_WHOLE(span, next) && ((to - from) & (HUGE_SPAN - 1)) == 0) {
            huge_promote(dir, to + (span - from), over);
        }
#endif
    }
    batch_flush(&moved);
    batch_flush(&replaced);
    mm_resident_add(dir, gone);
    return 0;
}

#if MMU_HUGE
/* The huge pages a walk splits at most before it has their translations
 * dropped and changes the entries beneath them: 64 MiB. */
#define HUGE_CHUNK 32

/* A run of a walk over the user pages of one directory, whose huge pages
 * are split first and their translations dropped together, and which are
 * made huge again together once the entries changed beneath them are
 * flushed, as Linux flushes a range of entries once (`huge_chunk_split`,
 * `huge_chunk_promote`). */
struct huge_chunk {
    uintptr_t whole[HUGE_CHUNK]; /* the boundaries of the pages split whole */
    uint32_t n;                  /* the entries of `whole` */
};

/**
 * Split the huge pages of `dir` from `addr` towards `end`, HUGE_CHUNK at
 * most, noting in `c` each whose 2 MiB lies inside the range, and have
 * every processor drop their translations at once: by one address for one
 * page, which drops its 2 MiB translation alone, and by the range for more,
 * one request where one for each page would wait on each. Return where the run
 * ends, for the caller to change the entries up to there and then call
 * `huge_chunk_promote`. Under the regions' lock held to write.
 */
static uintptr_t huge_chunk_split(struct huge_chunk *c, page_dir_t *dir, uintptr_t addr,
                                  uintptr_t end)
{
    uintptr_t next, lo = 0, hi = 0;
    uint32_t split = 0;

    c->n = 0;
    for (; addr < end && split < HUGE_CHUNK; addr = next) {
        pte_t *table = user_span(dir, addr, end, &next);

        if (table && huge_split_held(dir, addr)) {
            lo = split++ == 0 ? addr : lo;
            hi = next;
            if (HUGE_WHOLE(addr, next)) {
                c->whole[c->n++] = addr;
            }
        }
    }
    if (split == 1) {
        paging_flush_dir(dir, lo);
    } else if (split > 1) {
        paging_flush_range(dir, lo, hi);
    }
    return addr;
}

/**
 * Make each page that `c` noted huge again (`huge_promote`), once the
 * entries changed beneath them, which the batch `b` holds, are flushed;
 * and the same ranges of `child` when it is not NULL, a fork's child's
 * directory, which no processor has loaded yet.
 */
static void huge_chunk_promote(struct huge_chunk *c, struct flush_batch *b, page_dir_t *dir,
                               page_dir_t *child)
{
    uint32_t i;

    if (c->n == 0) {
        return;
    }
    batch_flush(b);
    for (i = 0; i < c->n; i++) {
        huge_promote(dir, c->whole[i], 0);
        if (child) {
            huge_promote(child, c->whole[i], 0);
        }
    }
    c->n = 0;
}
#endif

/** Give the user page `addr`, whose entry is `e`, the protection `prot`,
 * for `paging_protect_range`, and add it to the batch `b` to flush when the
 * processor could reach it; a page not there is left alone, since its fault
 * reads the region's protection. No access makes the entry PROT_NONE, not
 * present to the processor (PTE_PROTNONE), and any access makes it present
 * again. */
static void protect_page(struct flush_batch *b, pte_t *e, uintptr_t addr, uint32_t prot)
{
    pte_t pte, was;
    uintptr_t frame;

again:
    pte = *(volatile pte_t *)e;
    was = pte;
    if (!PTE_MAPPED(pte)) {
        return;
    }
    if (!(prot & (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC))) {
        pte = (pte & ~(pte_t)(PTE_P | PTE_W | PTE_U)) | PTE_NONE;
    } else {
        pte = (pte & ~(pte_t)(PTE_NONE | PTE_NOEXEC | PTE_PKEY)) | PTE_P | PTE_U |
              paging_prot_bits(prot);
        frame = PTE_ADDR(pte) / PAGE_SIZE;
        if (!(prot & VM_PROT_WRITE)) {
            pte &= ~(pte_t)PTE_W;
        } else if (prot & VM_PROT_SHARED) {
            pte |= (prot & VM_PROT_MKWRITE) ? 0 : PTE_W; /* else at its write fault */
        } else if (pte & PTE_COW) {
            /* Still shared: the first write copies or takes it. */
        } else if (frame_maps(frame) > 1 ||
                   (frame_pinned(PTE_ADDR(pte)) && !frame_is_anon(PTE_ADDR(pte)))) {
            pte = (pte & ~(pte_t)PTE_W) | PTE_COW; /* a file's may be: `frame_own` */
        } else {
            pte |= PTE_W;
        }
    }
    /* An exchange, so that a dirty bit the processor sets meanwhile stays,
     * which tells a page stored into from one of zeros (PTE_IS_ZERO). */
    if (arch_atomic_cmpxchg_ptr((volatile uintptr_t *)e, (uintptr_t)was, (uintptr_t)pte) !=
        (uintptr_t)was) {
        goto again;
    }
    if (was & PTE_P) {
        batch_add(b, addr);
    }
}

/** The caller holds the space's lock to write, which keeps every other
 * change of these entries out, as mmap_lock keeps it out of Linux's
 * change_protection; the flush follows the walk. */
void paging_protect_range(page_dir_t *dir, uintptr_t start, uintptr_t end, uint32_t prot)
{
    struct mm *mm = current_proc ? current_proc->mm : NULL;
    struct flush_batch b;
    uintptr_t addr, next, stop;
    pte_t *table;
#if MMU_HUGE
    struct huge_chunk c;
#endif

    batch_start(&b, dir);
    if (mm && mm->dir == dir) {
        batch_late(&b, mm);
    }
    for (addr = start; addr < end; addr = stop) {
#if MMU_HUGE
        stop = huge_chunk_split(&c, dir, addr, end);
#else
        stop = end;
#endif
        for (; addr < stop; addr = next) {
            table = user_span(dir, addr, stop, &next);
            for (; table && addr < next; addr += PAGE_SIZE) {
                protect_page(&b, &table[MMU_INDEX(addr)], addr, prot);
            }
        }
#if MMU_HUGE
        huge_chunk_promote(&c, &b, dir, NULL);
#endif
    }
    batch_flush(&b);
}

/**
 * Make the parent's writable private page whose entry is `*e` read-only and
 * copy-on-write for a fork, in one exchange, so that a dirty bit the
 * processor sets for another thread's store meanwhile stays: it tells a page
 * stored into from one of zeros (PTE_IS_ZERO), which reclaim drops. Returns
 * the entry as it was at the exchange. Linux's ptep_set_wrprotect clears the
 * bit in place for the same reason.
 */
static pte_t fork_protect(pte_t *e)
{
    pte_t pte, now;

    do {
        pte = *(volatile pte_t *)e;
        now = (pte & ~(pte_t)PTE_W) | PTE_COW;
    } while (arch_atomic_cmpxchg_ptr((volatile uintptr_t *)e, (uintptr_t)pte, (uintptr_t)now) !=
             (uintptr_t)pte);
    return pte;
}

/* The pages of one leaf table that a fork gives the child, whose references,
 * records and counts are taken a run at a time (`fork_run_take`), as Linux's
 * copy_present_ptes takes those of a large folio's pages together. */
struct fork_run {
    page_dir_t *dir; /* the child's */
    pte_t *table;    /* its leaf table for the span, NULL until a page needs it */
    uint32_t pages, maps;
    uintptr_t phys[RMAP_RUN];
    struct rmap_new map[RMAP_RUN];
    long resident[MM_RSS_KINDS];
    long swapped;
};

/** Take the references and the records of the pages of `f` whose entries the
 * child has by now, and empty the run. */
static void fork_run_take(struct fork_run *f)
{
    frame_ref_some(f->phys, (1u << f->pages) - 1u, 1);
    rmap_add_run(f->dir, f->map, f->maps);
    f->pages = f->maps = 0;
}

/** Begin a leaf table of the child, with nothing given yet. */
static void fork_run_begin(struct fork_run *f)
{
    f->table = NULL;
    f->pages = f->maps = 0;
    f->resident[MM_RSS_ANON] = f->resident[MM_RSS_FILE] = f->resident[MM_RSS_SHMEM] = 0;
    f->swapped = 0;
}

/** End a leaf table: what the run still holds is taken, and the child's
 * counts take the table's pages at once, as Linux's add_mm_rss_vec does. */
static void fork_run_end(struct fork_run *f)
{
    fork_run_take(f);
    mm_resident_add(f->dir, f->resident);
    mm_swap_add(f->dir, f->swapped);
}

/**
 * The child's entry for `va`, empty, its leaf table made with the first; NULL
 * with no memory for the table. No huge page of the child is there: the walk
 * comes to each page once, and makes a page huge only behind it.
 */
static pte_t *fork_entry(struct fork_run *f, uintptr_t va)
{
    if (!f->table) {
        f->table = mmu_user_table(f->dir, va, 1);
    }
    return f->table ? &f->table[MMU_INDEX(va)] : NULL;
}

/** Give the child the entry `now` at `*to` for the page `m`, a page of the
 * kind `kind`, whose record joins the list `m` names, or no list for one
 * below 0 (`rmap_list`). */
static void fork_give(struct fork_run *f, pte_t *to, pte_t now, int kind, const struct rmap_new *m)
{
    *to = now;
    f->phys[f->pages++] = m->phys;
    if (m->list >= 0 && rmap_frame(now)) {
        f->map[f->maps++] = *m;
    }
    f->resident[kind] += pte_resident(now);
    if (f->pages == RMAP_RUN) {
        fork_run_take(f);
    }
}

/**
 * Give the child of `f` the page of the parent, the directory in use, whose
 * entry is `*e`, at `va` in the parent's region `r`, as `paging_fork_copy`
 * describes: 0, or -1 with no memory for a table or a copy. The child's page
 * counts as resident of the kind it has in the parent, since the child's copy
 * of the region maps the same file the same way and its frame has the same
 * mark, but for a private copy, which is anonymous. A page is given only when
 * it is present, user or PROT_NONE, and names a frame other than 0. A writable
 * private page is made read-only and copy-on-write in the parent too, so that
 * the first write on either side faults into `cow_fault`, before the child gets
 * it, which takes the dirty bit the entry had then (`fork_protect`). A private
 * page pinned for a device (`frame_pin`) stays the parent's as it is, and the
 * child gets a copy with the same rights, marked anonymous whatever its source
 * was, as Linux's copy_present_page makes a new anonymous page of a page that
 * may be pinned at fork: a write by the parent would otherwise move the parent
 * to a copy and leave the device with the frame the child has. The child's
 * entry starts with its accessed bit clear, as Linux's copy_present_ptes makes
 * it old, so that a scan of the page lists finds a page the fork shares
 * referenced through the parent's entry alone and does not take it for one in
 * use by two (lru.h). A parent's page made read-only is added to the batch `b`,
 * which the caller flushes.
 */
static int fork_copy_page(struct flush_batch *b, struct fork_run *f, pte_t *e, uintptr_t va,
                          const vma_t *r)
{
    pte_t pte = *e;
    pte_t child = pte & (pte_t)PTE_FLAGS & ~(pte_t)PTE_ACCESSED;
    uintptr_t phys = PTE_ADDR(pte), copy;
    struct rmap_new page;
    pte_t *to;
    int kind;

    if (!PTE_IS_SWAP(pte) && (!PTE_MAPPED(pte) || !(pte & (PTE_U | PTE_NONE)) || phys == 0)) {
        return 0;
    }
    to = fork_entry(f, va);
    if (!to) {
        return -1;
    }
    if (PTE_IS_SWAP(pte)) {
        if (swap_dup(pte) != 0) {
            return -1;
        }
        *to = pte;
        f->swapped++;
        return 0;
    }
    if (r->type != VM_SHARED && frame_pinned(phys)) {
        copy = alloc_user_frame();
        if (copy == 0) {
            return -1;
        }
        frame_make_anon(copy);
        if (paging_copy_frame(copy, phys) != 0 ||
            map_user_frame(f->dir, va, copy, child, MM_RSS_ANON) != 0) {
            free_frame(copy);
            return -1;
        }
        return 0;
    }
    kind = rss_kind(r, phys);
    if (r->type != VM_SHARED && (pte & PTE_W)) {
        pte = fork_protect(e);
        batch_add(b, va);
        child = PTE_P | PTE_U | PTE_COW | (pte & (PTE_NOEXEC | PTE_PKEY | PTE_DIRTY)) |
                (PTE_IS_ZERO(pte) ? PTE_ZEROFILL : 0);
    }
    page.va = va;
    page.phys = phys;
    page.list = rmap_list(r, phys);
    fork_give(f, to, PTE_ADDR((pte_t)phys) | child, kind, &page);
    return 0;
}

/**
 * The walk is over the parent's regions, and in each over the leaf tables
 * the parent has there, passing a table's span where it has none: every
 * user page lies in a region, and a walk of the whole of user space would
 * take 64 million steps on x86-64. The ranges registered on a writable
 * private region are told first (MMN_PROTECT), since its pages become
 * read-only in the parent. The parent's pages made read-only are flushed
 * before a run of huge pages split by the walk is made huge again
 * (`huge_chunk_promote`), and those still pending at the end, as Linux's
 * fork flushes the parent's whole space once: a write another thread makes
 * meanwhile through the old translation lands in the frame both share, as
 * if it came before the fork.
 *
 * A region that maps a file's own pages (`share`) and has none of its own
 * (`anon`, which the caller has brought up to date by `mm_note_anon`) is
 * passed over, and the child faults its pages in from the file, as Linux's
 * vma_needs_copy leaves out a region with no anon_vma. A region read
 * through `fill` is copied, since its pages are the process's alone.
 *
 * The walk gives way after each leaf table (`sched_give_way`), as Linux's
 * copy_pte_range calls cond_resched, so that a thread that wakes waits for one
 * table's copy and not for the whole. The regions' lock, held to write, keeps
 * the parent's regions, tables and entries as they are meanwhile: a fault, a
 * change of the regions, a second fork and swapoff wait for it, as does a walk
 * that takes a device's or a truncated file's pages back, which then finds the
 * child, behind the parent on a list of spaces (`walk_listed`) or as it starts
 * again (`zap_lock`); reclaim and khugepaged pass over a space whose lock is
 * held, but for the accessed bits, which a scan may clear.
 * Reclaim, which finds the child's entries through the reverse map, passes
 * over the child as well, whose lock the caller holds until its regions are
 * there (`fork_mm`). A translation of a page made read-only may serve stores
 * until the flush, as the paragraph above says; no other space has such a page
 * but the child's, which does not run.
 *
 * The regions' lock keeps the parent, nothing else reaches the child, and what
 * both take of, frames, records of the reverse map, swap slots and counts, has
 * locks of its own.
 */
int paging_fork_copy(struct mm *from, page_dir_t *child_dir)
{
    page_dir_t *parent_dir = from->dir;
    const vma_t *region;
    struct flush_batch b;
    struct fork_run f;
    int rc = 0;
#if MMU_HUGE
    struct huge_chunk c;
#endif

    f.dir = child_dir;
    batch_start(&b, parent_dir);
    batch_late(&b, from);
    for (region = vm_first(&from->vm); region && rc == 0; region = vm_next(region)) {
        uintptr_t va, next, stop;

        if (region->prot & (VM_PROT_DONTFORK | VM_PROT_WIPEONFORK)) {
            continue; /* a wiped region's child faults in zero pages */
        }
        if (region->file && region->file->share && !region->file->device && !region->anon &&
            !(region->prot & VM_PROT_IO)) {
            continue; /* the child's faults find the file's own pages */
        }
        if (region->type != VM_SHARED && (region->prot & VM_PROT_WRITE)) {
            mmn_notify(from, MMN_PROTECT, region->start, region->end);
        }
        for (va = region->start; va < region->end && rc == 0; va = stop) {
#if MMU_HUGE
            stop = huge_chunk_split(&c, parent_dir, va, region->end);
#else
            stop = region->end;
#endif
            for (; va < stop && rc == 0; va = next) {
                pte_t *table = user_span(parent_dir, va, stop, &next);

                if (!table) {
                    continue;
                }
                fork_run_begin(&f);
                for (; va < next && rc == 0; va += PAGE_SIZE) {
                    rc = fork_copy_page(&b, &f, &table[MMU_INDEX(va)], va, region);
                }
                fork_run_end(&f);
                sched_give_way();
            }
#if MMU_HUGE
            /* after a failure the parent's pages split ahead of the walk,
             * whose entries it left as they were, are made huge again */
            huge_chunk_promote(&c, &b, parent_dir, rc == 0 ? child_dir : NULL);
#endif
        }
    }
    batch_flush(&b);
    return rc;
}

uintptr_t paging_enter_kernel(void)
{
    uintptr_t saved = arch_space_root();
    uintptr_t kernel = get_page_dir_phys(_kernel_dir);

    if (saved == kernel) {
        return 0;
    }
    arch_space_load(kernel);
    return saved;
}

void paging_leave_kernel(uintptr_t saved)
{
    if (saved != 0) {
        arch_space_load(saved);
    }
}

#if MMU_HUGE
/**
 * Take the present bit from the user entry `e`, marking it going
 * (PTE_GOING), in one exchange, so that a dirty bit another processor
 * sets through its translation meanwhile stays in the entry; the caller
 * flushes the page after.
 */
static void huge_entry_going(pte_t *e)
{
    pte_t old;

    do {
        old = *e;
    } while (arch_atomic_cmpxchg_ptr((volatile uintptr_t *)e, (uintptr_t)old,
                                     (uintptr_t)((old & ~(pte_t)PTE_P) | PTE_NONE | PTE_U)) !=
             (uintptr_t)old);
}

/* What `collapse_scan` found in the entries of a 2 MiB range. */
struct collapse_scan {
    uint32_t mapped;     /* entries that hold a page */
    uint32_t none;       /* entries with no page, or a page never written */
    uint32_t shared;     /* pages another mapping holds too */
    uint32_t referenced; /* pages the processor marked accessed */
    int writable;        /* whether any entry allows a write */
};

/**
 * Read the entries of `table`, the 2 MiB of `mm` from `start`, for a collapse
 * by `how`, as Linux 6.12's hpage_collapse_scan_pmd reads them, filling `*sc`:
 * an entry with no page, or a page a read fault left zeroed that nothing has
 * stored into (PTE_IS_ZERO), counts as none, and khugepaged takes at most
 * `max_ptes_none` of those and `max_ptes_shared` pages another mapping holds; a
 * page of a device, a pinned page or an entry that holds no page but is not
 * empty (a guard's or one being taken away) refuses the range. 0, or the
 * negative errno MADV_COLLAPSE returns for the refusal
 * (madvise_collapse_errno): -EBUSY past `max_ptes_none`, -EAGAIN for a pinned
 * page, -EINVAL for any other.
 */
static int collapse_scan(struct mm *mm, const pte_t *table, uintptr_t start, int how,
                         struct collapse_scan *sc)
{
    uint32_t i, none_max = how == THP_SCAN ? thp_policy.max_ptes_none : HUGE_PAGES;
    uint32_t shared_max = how == THP_SCAN ? thp_policy.max_ptes_shared : HUGE_PAGES;

    k_memset(sc, 0, sizeof(*sc));
    if (vm_guard_in(&mm->vm, start, start + HUGE_SPAN)) {
        return -EINVAL;
    }
    for (i = 0; i < HUGE_PAGES; i++) {
        pte_t e = table[i];
        uintptr_t phys = PTE_ADDR(e);

        if (e == 0 || PTE_IS_ZERO(e)) {
            if (++sc->none > none_max) {
                return -EBUSY;
            }
        }
        if (e == 0) {
            continue;
        }
        if ((e & (PTE_P | PTE_U)) != (PTE_P | PTE_U) || paging_frame_is_device(phys)) {
            return -EINVAL;
        }
        if (frame_pinned(phys)) {
            return -EAGAIN;
        }
        sc->mapped++;
        if (!PTE_IS_ZERO(e) && frame_maps(phys / PAGE_SIZE) > 1 && ++sc->shared > shared_max) {
            return -EINVAL;
        }
        sc->writable |= (e & PTE_W) != 0;
        sc->referenced += (e & PTE_ACCESSED) != 0;
    }
    if (!sc->writable) {
        return -EINVAL;
    }
    if (how == THP_SCAN && sc->referenced == 0) {
        return -EINVAL;
    }
    return 0;
}

int paging_collapse(struct mm *mm, uintptr_t start, int how)
{
    page_dir_t *dir = mm->dir;
    const vma_t *vma = vm_find(&mm->vm, start);
    long change[MM_RSS_KINDS] = {0, 0, 0};
    pte_t flags, *table;
    struct collapse_scan sc;
    struct flush_batch b;
    uintptr_t base, addr;
    uint32_t i, lock;
    int rc, charge;

    if (!vma || !thp_region_allows(mm, vma, start, how)) {
        return -EINVAL;
    }
    if (mmu_user_huge(dir, start)) {
        return 0;
    }
    table = mmu_user_table(dir, start, 0);
    if (!table || !mmu_user_keeps(dir, start)) {
        return -EINVAL;
    }
    rc = collapse_scan(mm, table, start, how, &sc);
    if (rc != 0) {
        return rc;
    }
    base = alloc_huge_frames();
    thp_note(base ? THP_COLLAPSE_ALLOC : THP_COLLAPSE_ALLOC_FAILED);
    if (!base) {
        return -ENOMEM;
    }
    charge = table_charge(table);
    if (mem_charge_to(charge, HUGE_PAGES) < 0) {
        huge_unref(base);
        return -EBUSY;
    }
    huge_charged(base, charge);
    mmn_notify(mm, MMN_DROP, start, start + HUGE_SPAN);
    batch_start(&b, dir);
    batch_late(&b, mm);
    for (i = 0; i < HUGE_PAGES; i++) {
        addr = start + (uintptr_t)i * PAGE_SIZE;
        change[rss_kind(vma, PTE_ADDR(table[i]))] -= pte_resident(table[i]);
        if (table[i] & PTE_P) {
            batch_add(&b, addr);
            huge_entry_going(&table[i]);
        }
    }
    batch_flush(&b);
    for (i = 0; i < HUGE_PAGES; i++) {
        uintptr_t to = base + (uintptr_t)i * PAGE_SIZE;

        frame_make_anon(to);
        if (table[i] == 0 ? paging_zero_frame(to) : paging_copy_frame(to, PTE_ADDR(table[i]))) {
            break;
        }
    }
    lock = mm_ptl_lock(mm);
    if (i < HUGE_PAGES) { /* no temporary mapping: the old pages come back */
        for (i = 0; i < HUGE_PAGES; i++) {
            if (PTE_GOING(table[i])) {
                table[i] = (table[i] & ~(pte_t)PTE_NONE) | PTE_P;
            }
        }
        mm_ptl_unlock(mm, lock);
        huge_unref(base);
        return -ENOMEM;
    }
    flags = PTE_P | PTE_U | PTE_ACCESSED | PTE_DIRTY | paging_prot_bits(vma->prot) |
            ((vma->prot & VM_PROT_WRITE) ? PTE_W : 0);
    for (i = 0; i < HUGE_PAGES; i++) {
        pte_t old = table[i];

        table[i] = PTE_ADDR((pte_t)(base + (uintptr_t)i * PAGE_SIZE)) | (flags & (pte_t)PTE_FLAGS);
        if (old != 0) {
            /* a going entry holds its frame still, whose record goes too */
            rmap_entry(dir, start + (uintptr_t)i * PAGE_SIZE,
                       PTE_GOING(old) ? (old & ~(pte_t)PTE_NONE) | PTE_P : old, 0, RMAP_ANON);
            frame_unref(PTE_ADDR(old));
        }
        rmap_entry(dir, start + (uintptr_t)i * PAGE_SIZE, 0, table[i], RMAP_ANON);
    }
    if (mmu_user_huge_set(dir, start, (pte_t)base | (flags & (pte_t)PTE_FLAGS)) == 0) {
        paging_huge_mapped((pte_t)base | flags, 1);
    }
    mm_ptl_unlock(mm, lock);
    change[rss_kind(vma, base)] += HUGE_PAGES; /* the rollback above counts nothing */
    mm_resident_add(dir, change);
    if (how == THP_SCAN) {
        thp_note(THP_PAGES_COLLAPSED);
    }
    return 0;
}

/** Whether the frame at physical `phys` holds only zeros; 0 when it could
 * not be mapped. */
static int frame_is_zero(uintptr_t phys)
{
    uint32_t *w = kmap_temp(phys), any = 0, i;

    if (!w) {
        return 0;
    }
    for (i = 0; i < PAGE_SIZE / sizeof(*w) && any == 0; i++) {
        any |= w[i];
    }
    kunmap_temp(w);
    return any == 0;
}

/**
 * Split the huge page of `mm` at the 2 MiB boundary `start` when it is
 * underused, as Linux 6.12's deferred split shrinker splits a folio that
 * thp_underused finds: more than `max_ptes_none` of its pages hold only
 * zeros, every frame being this mapping's alone and unpinned. The entries
 * lose their present bit and every processor drops their translations
 * first, so that no thread writes meanwhile; then each page of zeros is
 * unmapped and its frame freed, to read as zeros again at its next fault,
 * as Linux maps such a page to the zero page (try_to_map_unused_to_zeropage),
 * and every other page is mapped again as it was. The caller holds the
 * regions' lock to write. The frames freed.
 */
static uint32_t huge_underused_split(struct mm *mm, uintptr_t start)
{
    page_dir_t *dir = mm->dir;
    pte_t leaf = mmu_user_huge(dir, start);
    pte_t *table = mmu_user_table(dir, start, 0);
    const vma_t *r = vm_find(&mm->vm, start);
    long gone[MM_RSS_KINDS] = {0, 0, 0};
    struct flush_batch b;
    uint32_t i, zeros = 0, freed = 0;
    uintptr_t addr;

    if (!leaf || (leaf & PTE_ZEROFILL) || !table) {
        return 0;
    }
    for (i = 0; i < HUGE_PAGES; i++) {
        uintptr_t phys = PTE_ADDR(table[i]);

        if (frame_maps(phys / PAGE_SIZE) != 1 || frame_pinned(phys)) {
            return 0;
        }
        zeros += (uint32_t)frame_is_zero(phys);
    }
    if (zeros <= thp_policy.max_ptes_none) {
        return 0;
    }
    mmn_notify(mm, MMN_DROP, start, start + HUGE_SPAN);
    huge_split(dir, start);
    batch_start(&b, dir);
    for (i = 0; i < HUGE_PAGES; i++) {
        addr = start + (uintptr_t)i * PAGE_SIZE;
        if (table[i] & PTE_P) {
            batch_add(&b, addr);
            huge_entry_going(&table[i]);
        }
    }
    batch_flush(&b);
    for (i = 0; i < HUGE_PAGES; i++) {
        if (!PTE_GOING(table[i])) {
            continue;
        }
        if (frame_is_zero(PTE_ADDR(table[i]))) {
            gone[rss_kind(r, PTE_ADDR(table[i]))]--;
            rmap_entry(dir, start + (uintptr_t)i * PAGE_SIZE, (table[i] & ~(pte_t)PTE_NONE) | PTE_P,
                       0, RMAP_ANON);
            frame_unref(PTE_ADDR(table[i]));
            table[i] = 0;
            freed++;
        } else {
            table[i] = (table[i] & ~(pte_t)PTE_NONE) | PTE_P;
        }
    }
    mm_resident_add(dir, gone);
    thp_note(THP_SPLIT_PAGE);
    thp_note(THP_UNDERUSED_SPLIT_PAGE);
    return freed;
}

/**
 * Free up to `want` frames from underused huge pages of private anonymous
 * memory (`huge_underused_split`), while `shrink_underused` is set and
 * `max_ptes_none` is below 511, as Linux 6.12's deferred split shrinker splits
 * them only then. Each address space is visited once, and taken only when its
 * regions' lock is free to take to write without a wait and the current thread
 * holds no hold of it, since the caller may be inside a change of its own
 * space, and none is when the thread holds two already; a locked region is
 * passed over, and so is each span of absent tables (`huge_next`). Nothing here
 * sleeps. The frames freed.
 */
static uint32_t huge_shrink_underused(uint32_t want)
{
    static volatile unsigned int pass;
    uint32_t freed = 0;
    struct space_walk w;
    struct mm *mm;
    const vma_t *r;
    uintptr_t va;

    if (!thp_policy.shrink_underused || thp_policy.max_ptes_none >= HUGE_PAGES - 1u ||
        !mmap_hold_free()) {
        return 0;
    }
    space_walk_begin(&w, offsetof(struct mm, thp_shrink), walk_number(&pass), mm_put_async);
    while (freed < want && (mm = space_walk_next(&w)) != NULL) {
        if (mmap_held(mm, 0) || !mmap_write_trylock(mm)) {
            continue;
        }
        for (r = vm_first(&mm->vm); r && freed < want; r = vm_next(r)) {
            if (r->file || r->type == VM_SHARED || (r->prot & VM_PROT_LOCKED)) {
                continue; /* a locked page stays resident, as Linux leaves it */
            }
            va = (r->start + HUGE_SPAN - 1) & ~(uintptr_t)(HUGE_SPAN - 1);
            for (; va >= r->start && va < r->end && r->end - va >= HUGE_SPAN && freed < want;
                 va = huge_next(mm->dir, va, r->end)) {
                freed += huge_underused_split(mm, va);
            }
        }
        mmap_unlock(mm);
    }
    space_walk_end(&w);
    return freed;
}
#endif
