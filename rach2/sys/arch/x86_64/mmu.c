/*
 * mmu.c: the x86-64's page tables, under the shared paging of
 * ../../mm/paging.c.
 *
 * The kernel's PML4 has the upper half: the direct map of all physical
 * memory, the kernel's windows and the image (cpu.h). Every upper-half
 * PML4 entry the kernel will use is made here, at boot, and a process's
 * PML4 is a copy of those 256 entries, so the tables below them are shared
 * and a mapping made in a window later is seen by every process. A
 * process's own tables are the lower half's. The shared code decides what a
 * page entry holds; this file decides which table holds it.
 */

#include "mmu.h"
#include "percpu.h"

#include "../arch.h"
#include "../x86/kcpu.h"

#include "../../klog.h"
#include "../../panic.h"
#include "../../mm/heap.h"
#include "../../mm/paging.h"
#include "../../mm/swap.h"
#include "../../lib/kstring.h"
#include "../../proc/sched.h"

pte_t mmu_nx;
pte_t mmu_global;

/* Set once the frame allocator is counted: from then on a table is a frame
 * from anywhere the map offers, reached through the direct map and given
 * back when the table goes. Before, the boot carves one below the window,
 * and it stays for good. */
static int _heap_ready;

/* The firmware's memory while the boot carves, which a carved page must lie
 * in: on a machine too small for the kernel and its modules the break is
 * past the memory, and a table there would read back as garbage. */
static const struct frame_map *_boot_map;

#define GIB 0x40000000UL
#define MIB 0x100000UL

/* The entry an address takes in the table of `level`: 4 for the PML4, 3
 * for a page directory pointer table, 2 for a page directory, 1 for a page
 * table. */
#define LEVEL_INDEX(va, level) (((uintptr_t)(va) >> (3 + 9 * (level))) & 511u)

/* The first PML4 entry of the upper half, and the kernel's windows: the
 * entries from KVA_HEAP's for 4 TiB, which exist from the boot whether a
 * window uses them yet or not, so that premap_kernel_window can place one
 * there later. */
#define PML4_UPPER        256u
#define PML4_WINDOWS      LEVEL_INDEX(KVA_HEAP, 4)
#define PML4_WINDOW_COUNT 8u

/* The image's bounds (link.ld): the loader's entry from _head to _ehead,
 * read-only data from _rodata, text from _text to _etext, data and .bss from
 * _data to _end, which is physical; and in .bss the page below the boot
 * stack, which the boot unmaps (kernel.c, `guard_boot_stack`). */
extern char _head[], _ehead[], _rodata[], _text[], _etext[], _data[], stack_guard[];

/**
 * A zeroed page for a table, by physical address; 0 when there is none.
 * The boot carves its pages at the break, and passes over a page the map
 * does not offer, a firmware's hole below the window's end; a page past the
 * memory the map offers refuses the machine by name, as `init_paging`
 * refuses one too small for the frame table.
 */
static uintptr_t table_alloc(void)
{
    uintptr_t phys;

    if (_heap_ready) {
        phys = alloc_frame();
    } else {
        do {
            phys = mem_reserve(PAGE_SIZE, true);
        } while (phys && _boot_map && _boot_map->top_frame &&
                 phys / PAGE_SIZE < _boot_map->top_frame &&
                 !frame_map_usable(_boot_map, phys / PAGE_SIZE));
        if (phys && _boot_map && _boot_map->top_frame &&
            !frame_map_usable(_boot_map, phys / PAGE_SIZE)) {
            klog(KLOG_ERR, "memory",
                 "refused: the kernel's page tables need memory past what the map offers after "
                 "the kernel's reservations");
            k_panic("memory: too little for this kernel");
        }
        if (phys) {
            frame_take_boot(phys / PAGE_SIZE);
        }
    }
    if (phys) {
        k_memset(MMU_VIRT(phys), 0, PAGE_SIZE);
    }
    return phys;
}

/*
 * Bit 9 of a user page directory pointer table entry, which the processor
 * ignores: the page directory it names is the first of two consecutive
 * pages, and the second keeps, for each entry of the first, the physical
 * address of the leaf table that entry names, set when a 2 MiB page takes
 * the entry's place (`mmu_user_huge_set`). The table is kept in step with
 * the page, each of its entries naming the frame and the rights a 4 KiB
 * entry would, so that every walk of the user's tables reads it unchanged,
 * and a split puts it back (`mmu_user_huge_clear`), as Linux deposits a
 * page table with each huge page (pgtable_trans_huge_deposit). A directory
 * for which no two consecutive frames could be had has no bit, and no
 * entry of it is ever a 2 MiB page.
 */
#define PDPT_KEEPS 0x200UL

/** Two zeroed consecutive pages for a user page directory and the tables it
 * keeps, by the physical address of the first; 0 when there are none. */
static uintptr_t pd_alloc(void)
{
    uintptr_t phys = alloc_frames(2);

    if (phys) {
        k_memset(MMU_VIRT(phys), 0, 2 * PAGE_SIZE);
    }
    return phys;
}

/** The kept leaf table of the user directory entry `e`, which a 2 MiB page
 * holds: the second page of the directory, at `e`'s index. */
static pte_t *kept_table(const pte_t *e)
{
    return MMU_VIRT(PTE_ADDR(e[MMU_TABLE_ENTRIES]));
}

/**
 * The table of `level` under `pml4` that holds the entry of `va`, or NULL.
 *
 * With `create`, a missing table on the way is made, and the entry naming it
 * gets `flags` with the present bit; NULL then when there was no memory. A
 * user page directory is made with the page that keeps its tables
 * (PDPT_KEEPS) once the frame allocator runs, and without it when no two
 * consecutive frames are free. A large page on the way has no table below
 * it, and gives NULL too, but for a user 2 MiB page, below which the leaf
 * table it keeps is the one asked for.
 */
static pte_t *table_for(pte_t *pml4, uintptr_t va, int level, int create, pte_t flags)
{
    pte_t *table = pml4;
    int l;

    for (l = 4; l > level; l--) {
        pte_t *e = &table[LEVEL_INDEX(va, l)];
        pte_t v = *(volatile pte_t *)e; /* read once: a fault may make it huge */

        if (!(v & PTE_P)) {
            uintptr_t phys = 0;
            pte_t keeps = 0;

            if (!create) {
                return NULL;
            }
            if (l == 3 && va < USER_ADDR_MAX && _heap_ready) {
                phys = pd_alloc();
                keeps = phys ? PDPT_KEEPS : 0;
            }
            if (!phys) {
                phys = table_alloc();
            }
            if (!phys) {
                return NULL;
            }
            v = phys | PTE_P | flags | keeps;
            *e = v;
        } else if (v & PTE_PS) {
            if (l == 2 && level == 1 && va < USER_ADDR_MAX) {
                return kept_table(e);
            }
            return NULL;
        }
        table = MMU_VIRT(PTE_ADDR(v));
    }
    return table;
}

/** Make every page table of [va, va + size) in the kernel's PML4, or panic:
 * for the boot's windows. */
static void boot_tables(uintptr_t va, uintptr_t size)
{
    uintptr_t at;

    for (at = va; at - va < size; at += MMU_TABLE_SPAN) {
        if (!table_for(_kernel_dir->entries, at, 1, 1, PTE_W)) {
            k_panic("init_paging: no reserved memory for the kernel's page tables");
        }
    }
}

/** Map the image's pages [from, to), virtual, to their physical addresses
 * with `flags`, at boot, or panic: each 2 MiB that lies whole in the range
 * with one large page, the rest a page at a time. An entry below a large
 * page cannot be changed later, so a page whose entry will change is in a
 * range of its own. */
static void map_image(uintptr_t from, uintptr_t to, pte_t flags)
{
    uintptr_t va = from & ~(uintptr_t)(PAGE_SIZE - 1);

    while (va < to) {
        int large = (va & (MMU_TABLE_SPAN - 1)) == 0 && to - va >= MMU_TABLE_SPAN;
        int level = large ? 2 : 1;
        pte_t *table = table_for(_kernel_dir->entries, va, level, 1, PTE_W);

        if (!table) {
            k_panic("init_paging: no reserved memory for the image's page tables");
        }
        table[LEVEL_INDEX(va, level)] =
            (va - KVA_IMAGE) | PTE_P | (large ? PTE_PS : 0) | mmu_global | flags;
        va += large ? MMU_TABLE_SPAN : PAGE_SIZE;
    }
}

/* The direct map's reach on a processor without 1 GiB pages, where each GiB
 * takes a page directory of 2 MiB pages, carved in the boot's window below
 * HARD_MEMORY_LIMIT: 64 GiB take 256 KiB of it. */
#define DIRECT_2M_REACH (64UL * GIB)

/** Whether the processor has 1 GiB pages (CPUID 0x80000001, EDX bit 26). */
static int has_gib_pages(void)
{
    uint32_t max_ext = 0, edx = 0;

    kcpu_id(0x80000000u, &max_ext, NULL, NULL, NULL);
    if (max_ext >= 0x80000001u) {
        kcpu_id(0x80000001u, NULL, NULL, NULL, &edx);
    }
    return (edx & (1u << 26)) != 0;
}

/** Whether the processor has global pages (CPUID 1, EDX bit 13). */
static int has_global_pages(void)
{
    uint32_t edx = 0;

    kcpu_id(1, NULL, NULL, NULL, &edx);
    return (edx & (1u << 13)) != 0;
}

/**
 * Build the kernel's PML4 with the direct map and the image.
 *
 * The direct map covers physical memory to the top of the frame table and at
 * least the first 4 GiB, where the firmware's tables and the devices' registers
 * are, up to the reach (`mmu_phys_reach`), in 1 GiB pages where the processor
 * has them (`has_gib_pages`) and in 2 MiB pages where it does not. Its pages
 * are writable and never executable. The image's text is read-only, its
 * read-only data read-only and not executable, its data and .bss writable and
 * not executable, in 2 MiB pages where a whole one lies in one of them
 * (`map_image`), as Linux maps its own: link.ld starts the text at such a page.
 * All of it is global (PTE_GLOBAL).
 *
 * This PML4 has nothing in the lower half: the loader's tables, which map
 * the first 4 GiB at 0 too, are left once it is loaded.
 */
static void map_direct_and_image(void)
{
    uintptr_t top, at, i;
    int gib_pages = has_gib_pages();

    if (msr_read(MSR_EFER) & EFER_NXE) {
        mmu_nx = PTE_NX;
    }
    if (has_global_pages()) {
        mmu_global = PTE_G;
    }

    at = table_alloc();
    if (at == 0) {
        k_panic("init_paging: no reserved memory for the kernel page directory");
    }
    _kernel_dir = MMU_VIRT(at);
    _curr_dir = _kernel_dir;

    top = (uintptr_t)_frames_number * PAGE_SIZE;
    if (top < 4 * GIB) {
        top = 4 * GIB;
    }
    top = (top + GIB - 1) & ~(GIB - 1);
    if (top > mmu_phys_reach()) {
        top = mmu_phys_reach();
    }
    for (at = 0; at < top; at += GIB) {
        pte_t *pdpt = table_for(_kernel_dir->entries, KVA_DIRECT + at, 3, 1, PTE_W);
        pte_t *pd;
        uintptr_t pd_phys;

        if (!pdpt) {
            k_panic("init_paging: no reserved memory for the direct map");
        }
        if (gib_pages) {
            pdpt[LEVEL_INDEX(KVA_DIRECT + at, 3)] =
                at | PTE_P | PTE_W | PTE_PS | mmu_global | mmu_nx;
            continue;
        }
        pd_phys = table_alloc();
        if (pd_phys == 0) {
            k_panic("init_paging: no reserved memory for the direct map");
        }
        pd = MMU_VIRT(pd_phys);
        for (i = 0; i < MMU_TABLE_ENTRIES; i++) {
            pd[i] = (at + i * 2 * MIB) | PTE_P | PTE_W | PTE_PS | mmu_global | mmu_nx;
        }
        pdpt[LEVEL_INDEX(KVA_DIRECT + at, 3)] = pd_phys | PTE_P | PTE_W;
    }

    map_image((uintptr_t)_head, (uintptr_t)_ehead, 0);
    map_image((uintptr_t)_rodata, (uintptr_t)_text, mmu_nx);
    map_image((uintptr_t)_text, (uintptr_t)_etext, 0);
    map_image((uintptr_t)_data, (uintptr_t)stack_guard + PAGE_SIZE, PTE_W | mmu_nx);
    map_image((uintptr_t)stack_guard + PAGE_SIZE, KVA_IMAGE + (uintptr_t)&_end, PTE_W | mmu_nx);
}

/** The direct map's end: every physical address below it has a kernel
 * address, and none above it does. It is the region's 64 TiB in 1 GiB pages,
 * and DIRECT_2M_REACH without them. */
uint64_t mmu_phys_reach(void)
{
    return has_gib_pages() ? KVA_DIRECT_SIZE : DIRECT_2M_REACH;
}

/* CR4's enable of global pages (Intel SDM Vol. 3A, 2.5). */
#define CR4_PGE 0x80UL

/** Have the processor keep the translations of global pages through a load
 * of CR3, where it has them. A processor started later takes the boot
 * processor's CR4 (x86/smpboot.c). */
static void global_pages_enable(void)
{
    uintptr_t cr4;

    if (mmu_global) {
        __asm__ __volatile__("mov %%cr4, %0" : "=r"(cr4));
        __asm__ __volatile__("mov %0, %%cr4" : : "r"(cr4 | CR4_PGE) : "memory");
    }
}

/**
 * Build the kernel's PML4 with the direct map and the image and load it, so
 * that all of memory is reached from here, and place the frame table at the
 * top of the highest usable range above the window that holds it, out of
 * the window the boot's tables and the DMA pool share. A machine with no
 * room for it above the window has it carved at the break, as on i686.
 */
void *mmu_frame_table(struct frame_map *map, size_t bytes)
{
    uint64_t at;

    _boot_map = map;
    map_direct_and_image();
    arch_space_load(get_page_dir_phys(_kernel_dir));
    global_pages_enable();
    if (frame_map_place(map, bytes, HARD_MEMORY_LIMIT, &at) == 0) {
        return phys_to_virt(at);
    }
    mem_reserve_usable(map, bytes);
    return mem_reserve_ptr(bytes, true);
}

/**
 * Give the windows their eight PML4 entries, and the MMIO and module
 * regions every page table, so that map_mmio and the mapping of the boot
 * modules write entries that exist. The heap's tables are made for the size
 * the heap is given, by `kheap_init` (mm/kheap.c), and the page-cache
 * window's by `init_pagecache`, since a region's PML4 entry has room for
 * far more than one machine uses.
 */
void mmu_init(void)
{
    uintptr_t i;

    for (i = 0; i < PML4_WINDOW_COUNT; i++) {
        uintptr_t pdpt = table_alloc();

        if (pdpt == 0) {
            k_panic("init_paging: no reserved memory for the kernel's page tables");
        }
        _kernel_dir->entries[PML4_WINDOWS + i] = pdpt | PTE_P | PTE_W;
    }
    boot_tables(KVA_MMIO, KVA_MMIO_SIZE);
    boot_tables(KVA_MODULES, KVA_MODULES_SIZE);
}

/**
 * Translate through the kernel's PML4, which `mmu_frame_table` loaded
 * already, so this loads it once more. The loader already turned paging,
 * PAE, long mode and write protection on (loader.s); CR0.WP makes a ring-0
 * write to a read-only page fault, which the page cache's dirty tracking
 * and copy-on-write depend on, as on i686.
 */
void mmu_start(void)
{
    arch_space_load(get_page_dir_phys(_kernel_dir));
}

void mmu_heap_ready(void)
{
    _boot_map = NULL;
    _heap_ready = 1;
}

/**
 * Only a PML4 entry the boot made can take new tables (`mmu_init`): one
 * made after the first process would be missing from its copy. The result
 * is -1 also for a range that leaves those entries or the upper half, or
 * that runs past the end of the address space; `va_start` need not be
 * aligned.
 */
int premap_kernel_window(uintptr_t va_start, size_t size)
{
    uintptr_t at, last;

    if (size == 0) {
        return 0;
    }
    if (va_start < KVA_BASE || size - 1 > ~va_start) {
        return -1;
    }
    last = (va_start + (size - 1)) & ~(MMU_TABLE_SPAN - 1);
    for (at = va_start & ~(MMU_TABLE_SPAN - 1);; at += MMU_TABLE_SPAN) {
        if (!(_kernel_dir->entries[LEVEL_INDEX(at, 4)] & PTE_P) ||
            !table_for(_kernel_dir->entries, at, 1, 1, PTE_W)) {
            return -1;
        }
        if (at == last) {
            return 0;
        }
    }
}

/**
 * The leaf entry changes, and with `user` every entry above it too, since
 * the processor tests the user bit at each level; clearing it leaves the
 * levels above as they are. A page with no entry, or one inside a large
 * page, is left alone. The debug shell's ring-3 exercise uses it on the
 * kernel's own pages.
 */
void paging_set_user(uintptr_t addr, bool user)
{
    pte_t *table = _curr_dir->entries;
    int l;

    for (l = 4; l > 1; l--) {
        pte_t *e = &table[LEVEL_INDEX(addr, l)];

        if (!(*e & PTE_P) || (*e & PTE_PS)) {
            return;
        }
        if (user) {
            *e |= PTE_U;
        }
        table = MMU_VIRT(PTE_ADDR(*e));
    }
    if (user) {
        table[LEVEL_INDEX(addr, 1)] |= PTE_U;
    } else {
        table[LEVEL_INDEX(addr, 1)] &= ~(pte_t)PTE_U;
    }
    paging_flush_tlb(addr);
}

/**
 * The new PML4 copies the kernel's 256 upper-half entries, so the tables
 * below them are shared; its lower half is empty.
 */
page_dir_t *clone_page_directory(void)
{
    uintptr_t phys = table_alloc();
    page_dir_t *dir;
    uint32_t i;

    if (phys == 0) {
        return NULL;
    }
    dir = MMU_VIRT(phys);
    for (i = PML4_UPPER; i < MMU_TABLE_ENTRIES; i++) {
        dir->entries[i] = _kernel_dir->entries[i];
    }
    return dir;
}

/** The address CR3 takes for `dir`: its PML4's, in the direct map. */
uintptr_t get_page_dir_phys(page_dir_t *dir)
{
    return (uintptr_t)dir - KVA_DIRECT;
}

void switch_page_directory(page_dir_t *dir)
{
    if (dir == _curr_dir) {
        return;
    }
    _curr_dir = dir;
    arch_space_load(get_page_dir_phys(dir));
}

/**
 * A table made here has the user bit and the write bit in the entries above
 * it, so the leaf entry alone decides an access. The kernel's PML4 shares
 * no table of the lower half, so none is copied; an address at or above
 * USER_ADDR_MAX has no table.
 */
pte_t *mmu_user_table(page_dir_t *dir, uintptr_t va, int create)
{
    if (va >= USER_ADDR_MAX) {
        return NULL;
    }
    return table_for(dir->entries, va, 1, create, PTE_W | PTE_U);
}

/** Count the frames under one user page table. A huge page keeps its leaf
 * table, and `PDPT_KEEPS` counts the directory's extra frame. */
static unsigned long user_table_pages(const pte_t *table, unsigned int level, unsigned int end)
{
    unsigned long pages = 0;
    unsigned int i;

    for (i = 0; i < end; i++) {
        pte_t entry = ((const volatile pte_t *)table)[i];

        if (!(entry & PTE_P)) {
            continue;
        }
        pages++;
        if (level > 2) {
            pages += user_table_pages(MMU_VIRT(PTE_ADDR(entry)), level - 1, MMU_TABLE_ENTRIES);
        }
        if (level == 3 && (entry & PDPT_KEEPS)) {
            pages++;
        }
    }
    return pages;
}

/** Count the user table frames below the lower half of the root. */
unsigned long mmu_user_table_pages(const page_dir_t *dir)
{
    return user_table_pages(dir->entries, 4, PML4_UPPER);
}

/**
 * The span an absent entry covers is 512 GiB in the PML4, 1 GiB in a page
 * directory pointer table and 2 MiB in a page directory; `va` comes back
 * when the walk reaches a page table, and also at or above USER_ADDR_MAX.
 */
uintptr_t mmu_user_skip(page_dir_t *dir, uintptr_t va)
{
    pte_t *table = dir->entries;
    int l;

    if (va >= USER_ADDR_MAX) {
        return va;
    }
    for (l = 4; l > 1; l--) {
        pte_t e = table[LEVEL_INDEX(va, l)];

        if (l == 2 && (e & (PTE_P | PTE_PS)) == (PTE_P | PTE_PS)) {
            return va; /* a 2 MiB page, which keeps its table */
        }
        if (!(e & PTE_P) || (e & PTE_PS)) {
            uintptr_t span = (uintptr_t)1 << (3 + 9 * l);

            return (va & ~(span - 1)) + span;
        }
        table = MMU_VIRT(PTE_ADDR(e));
    }
    return va;
}

/**
 * The directory entry of `dir` over the user address `va` when its
 * directory keeps its tables (PDPT_KEEPS), so that the entry may be a 2 MiB
 * page; NULL otherwise.
 */
static pte_t *user_pde(page_dir_t *dir, uintptr_t va)
{
    pte_t e4, e3;
    pte_t *pdpt;

    if (va >= USER_ADDR_MAX) {
        return NULL;
    }
    e4 = dir->entries[LEVEL_INDEX(va, 4)];
    if (!(e4 & PTE_P)) {
        return NULL;
    }
    pdpt = MMU_VIRT(PTE_ADDR(e4));
    e3 = pdpt[LEVEL_INDEX(va, 3)];
    if ((e3 & (PTE_P | PTE_PS | PDPT_KEEPS)) != (PTE_P | PDPT_KEEPS)) {
        return NULL;
    }
    return &((pte_t *)MMU_VIRT(PTE_ADDR(e3)))[LEVEL_INDEX(va, 2)];
}

pte_t mmu_user_huge(page_dir_t *dir, uintptr_t va)
{
    pte_t *e = user_pde(dir, va);
    pte_t v = e ? *(volatile pte_t *)e : 0;

    return (v & (PTE_P | PTE_PS)) == (PTE_P | PTE_PS) ? v : 0;
}

/**
 * The table's address goes to the directory's second page before the page
 * replaces it, so that a walk that finds the page finds the table too
 * (`table_for`). The two map the same frames, and the caller has flushed
 * every translation of the table's entries that may disagree with the
 * page, or knows that none is cached (`huge_promote`).
 */
int mmu_user_huge_set(page_dir_t *dir, uintptr_t va, pte_t leaf)
{
    pte_t *e = user_pde(dir, va);

    if (!e || (*e & (PTE_P | PTE_PS)) != PTE_P) {
        return -1;
    }
    e[MMU_TABLE_ENTRIES] = PTE_ADDR(*e);
    __asm__ __volatile__("" ::: "memory");
    *(volatile pte_t *)e = leaf | PTE_PS;
    return 0;
}

/** The entry is exchanged at once, so that an accessed or dirty bit the
 * processor sets in the page meanwhile is in what comes back. */
pte_t mmu_user_huge_clear(page_dir_t *dir, uintptr_t va)
{
    pte_t *e = user_pde(dir, va);

    if (!e || (*e & (PTE_P | PTE_PS)) != (PTE_P | PTE_PS)) {
        return 0;
    }
    return (pte_t)arch_atomic_xchg_ptr(
        (volatile uintptr_t *)e,
        (uintptr_t)(PTE_ADDR(e[MMU_TABLE_ENTRIES]) | PTE_P | PTE_W | PTE_U));
}

/** An exchange, so that an accessed bit the processor sets meanwhile stays;
 * a write right only added needs no flush, since the processor drops the
 * translation of an address on its page fault. */
pte_t mmu_user_huge_change(page_dir_t *dir, uintptr_t va, pte_t clear, pte_t set)
{
    pte_t *e = user_pde(dir, va);
    pte_t old, now;

    do {
        old = e ? *(volatile pte_t *)e : 0;
        if ((old & (PTE_P | PTE_PS)) != (PTE_P | PTE_PS)) {
            return 0;
        }
        now = (old & ~clear) | set;
    } while (arch_atomic_cmpxchg_ptr((volatile uintptr_t *)e, (uintptr_t)old, (uintptr_t)now) !=
             (uintptr_t)old);
    return now;
}

int mmu_huge_usable(void)
{
    return !kcpu_amd_erratum_383();
}

int mmu_user_keeps(page_dir_t *dir, uintptr_t va)
{
    pte_t e4, e3;

    if (va >= USER_ADDR_MAX) {
        return 0;
    }
    e4 = dir->entries[LEVEL_INDEX(va, 4)];
    if (!(e4 & PTE_P)) {
        return 1;
    }
    e3 = ((pte_t *)MMU_VIRT(PTE_ADDR(e4)))[LEVEL_INDEX(va, 3)];
    return !(e3 & PTE_P) || (e3 & (PTE_PS | PDPT_KEEPS)) == PDPT_KEEPS;
}

pte_t *mmu_kernel_table(uintptr_t va)
{
    if (va < KVA_BASE) {
        return NULL;
    }
    return table_for(_kernel_dir->entries, va, 1, 0, 0);
}

/** The directory entry of the kernel's PML4 for `va`, which the boot made
 * for the MMIO region; NULL where there is none. */
static pte_t *kernel_pde(uintptr_t va)
{
    pte_t *pd;

    if (va < KVA_BASE) {
        return NULL;
    }
    pd = table_for(_kernel_dir->entries, va, 2, 0, 0);
    return pd ? &pd[LEVEL_INDEX(va, 2)] : NULL;
}

/** The entry takes PTE_PS, which makes it a 2 MiB page, and the cache bits
 * PWT and PCD, which sit at the same places as in a 4 KiB entry; PAT entry
 * 1, write-combining, is reached the same way. */
int mmu_kernel_large(uintptr_t va, phys_addr_t phys, pte_t flags, pte_t *saved)
{
    pte_t *e = kernel_pde(va);

    if (!e || !(*e & PTE_P) || (*e & PTE_PS) || ((va | phys) & (MMU_TABLE_SPAN - 1)) != 0) {
        return -1;
    }
    *saved = *e;
    *e = (pte_t)phys | PTE_PS | flags;
    return 0;
}

void mmu_kernel_unlarge(uintptr_t va, pte_t saved)
{
    pte_t *e = kernel_pde(va);

    if (e) {
        *e = saved;
    }
}

/**
 * The physical address the kernel's PML4 maps `va` to, through a 1 GiB or
 * 2 MiB page of the direct map as through a 4 KiB one; 0 when nothing is
 * mapped there.
 */
uintptr_t paging_virt_to_phys(uintptr_t va)
{
    pte_t *table = _kernel_dir->entries;
    int l;

    if (va < KVA_BASE) {
        return 0;
    }
    for (l = 4; l >= 1; l--) {
        pte_t e = table[LEVEL_INDEX(va, l)];
        uintptr_t span = (uintptr_t)PAGE_SIZE << (9 * (l - 1));

        if (!(e & PTE_P)) {
            return 0;
        }
        if (l == 1 || (l <= 3 && (e & PTE_PS))) {
            return (PTE_ADDR(e) & ~(span - 1)) | (va & (span - 1));
        }
        table = MMU_VIRT(PTE_ADDR(e));
    }
    return 0;
}

phys_addr_t mmu_virt_to_phys(const volatile void *v)
{
    uintptr_t va = (uintptr_t)v;

    return va >= KVA_IMAGE ? va - KVA_IMAGE : va - KVA_DIRECT;
}

/** The table an entry names. */
static pte_t *entry_table(pte_t e)
{
    return MMU_VIRT(PTE_ADDR(e));
}

/**
 * Only the lower half is walked. Each present user page loses its frame
 * reference and its entry; a PROT_NONE page counts, though it has no user
 * bit. A swap entry gives its slot back (`swap_entry_free`). An entry naming
 * frame 0 is corrupt and is cleared without touching a frame. No other
 * processor translates through `dir` (`smp_space_release`), so the pages are
 * flushed once, at the end. The walk gives way after each leaf table, 512
 * pages, as Linux's zap_pmd_range calls cond_resched after
 * each PMD entry (mm/memory.c:1740); `dir` is unreachable then (paging.h),
 * so the pointers into it stay valid. A 2 MiB page gives its directory
 * entry back to the table it keeps, whose entries hold the references, and
 * leaves the count of huge pages mapped (`paging_huge_mapped`). The
 * tables stay, for `free_page_directory`.
 */
void free_user_pages(page_dir_t *dir)
{
    uint32_t i4, i3, i2, i1;
    int changed = 0;

    if (!dir) {
        return;
    }
    for (i4 = 0; i4 < PML4_UPPER; i4++) {
        pte_t *pdpt;

        if (!(dir->entries[i4] & PTE_P)) {
            continue;
        }
        pdpt = entry_table(dir->entries[i4]);
        for (i3 = 0; i3 < MMU_TABLE_ENTRIES; i3++) {
            pte_t *pd;

            if (!(pdpt[i3] & PTE_P)) {
                continue;
            }
            pd = entry_table(pdpt[i3]);
            for (i2 = 0; i2 < MMU_TABLE_ENTRIES; i2++) {
                pte_t *pt;

                if (!(pd[i2] & PTE_P)) {
                    continue;
                }
                if (pd[i2] & PTE_PS) {
                    paging_huge_mapped(pd[i2], -1);
                    pd[i2] = PTE_ADDR(pd[i2 + MMU_TABLE_ENTRIES]) | PTE_P | PTE_W | PTE_U;
                }
                pt = entry_table(pd[i2]);
                for (i1 = 0; i1 < MMU_TABLE_ENTRIES; i1++) {
                    pte_t pte = pt[i1];

                    if (PTE_IS_SWAP(pte)) {
                        swap_entry_free(pte);
                        pt[i1] = 0;
                        continue;
                    }
                    if (!PTE_MAPPED(pte) || !(pte & (PTE_U | PTE_NONE))) {
                        continue;
                    }
                    if (PTE_ADDR(pte) != 0) {
                        paging_entry_gone(dir,
                                          ((uintptr_t)i4 << 39) | ((uintptr_t)i3 << 30) |
                                              ((uintptr_t)i2 << 21) | ((uintptr_t)i1 << 12),
                                          pte);
                        frame_unref(PTE_ADDR(pte));
                    }
                    pt[i1] = 0;
                    changed = 1;
                }
                sched_give_way();
            }
        }
    }
    if (changed) {
        paging_flush_range(dir, USER_ADDR_MIN, USER_ADDR_MAX);
    }
}

/**
 * The PML4 and its lower half's tables go back to the allocator, a 2 MiB
 * page's kept table and a directory's page of kept tables (PDPT_KEEPS)
 * among them; the upper half's tables are the kernel's and stay. The
 * kernel's directory and the one in use are left in place: a caller
 * switches to another first. The walk gives way after each page
 * directory's tables, at most 512, as `free_user_pages` does after each
 * table.
 */
void free_page_directory(page_dir_t *dir)
{
    uint32_t i4, i3, i2;

    if (!dir || dir == _kernel_dir || dir == _curr_dir) {
        return;
    }
    for (i4 = 0; i4 < PML4_UPPER; i4++) {
        pte_t *pdpt;

        if (!(dir->entries[i4] & PTE_P)) {
            continue;
        }
        pdpt = entry_table(dir->entries[i4]);
        for (i3 = 0; i3 < MMU_TABLE_ENTRIES; i3++) {
            pte_t *pd;

            if (!(pdpt[i3] & PTE_P)) {
                continue;
            }
            pd = entry_table(pdpt[i3]);
            for (i2 = 0; i2 < MMU_TABLE_ENTRIES; i2++) {
                if ((pd[i2] & (PTE_P | PTE_PS)) == (PTE_P | PTE_PS)) {
                    frame_unref(PTE_ADDR(pd[i2 + MMU_TABLE_ENTRIES]));
                } else if (pd[i2] & PTE_P) {
                    frame_unref(PTE_ADDR(pd[i2]));
                }
            }
            if (pdpt[i3] & PDPT_KEEPS) {
                frame_unref(PTE_ADDR(pdpt[i3]) + PAGE_SIZE);
            }
            frame_unref(PTE_ADDR(pdpt[i3]));
            sched_give_way();
        }
        frame_unref(PTE_ADDR(dir->entries[i4]));
        dir->entries[i4] = 0;
    }
    frame_unref(get_page_dir_phys(dir));
}
