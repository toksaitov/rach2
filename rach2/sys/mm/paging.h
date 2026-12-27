/*
 * paging: the frame allocator, the page tables of the kernel and of each
 * address space, and the page fault handler. Each architecture's mmu.c builds
 * and walks its own tables; the code here decides what goes in an entry.
 */
#ifndef _PAGING_H_
#define _PAGING_H_

#include "frame.h"
#include "heap.h"

#include "../panic.h"
#include "../irq.h"

#include "../lib/kdef.h"
#include "../lib/kint.h"
#include "../lib/kstd.h"

#include "../lib/kstring.h"
#include "../proc/percpu.h"

/*
 * A page directory, the root of an address space's page tables. Its layout
 * is the architecture's (its mmu.h); the shared code holds it by pointer and
 * reaches its entries through the leaf tables below.
 */
typedef struct page_dir page_dir_t;

/* The bytes of address space a leaf table covers, and an address's entry in
 * the leaf table that covers it. */
#define MMU_TABLE_SPAN ((uintptr_t)MMU_TABLE_ENTRIES * PAGE_SIZE)
#define MMU_INDEX(va)  (((uintptr_t)(va) / PAGE_SIZE) % MMU_TABLE_ENTRIES)

/*
 * The states of a user entry beside 0 and present. A page of a PROT_NONE
 * region keeps its frame with PTE_NONE and neither PTE_P nor PTE_U, so that
 * every access to it, the kernel's too, faults, as Linux's PROT_NONE entry
 * is _PAGE_PROTNONE without _PAGE_PRESENT (arch/x86/include/asm/
 * pgtable_types.h:206). An entry that `unmap_user_range` is taking away
 * holds its frame with PTE_NONE and PTE_U, still without PTE_P, until the
 * flush. PTE_MAPPED is whether an entry holds a page, as Linux's
 * pte_present reads _PAGE_PRESENT | _PAGE_PROTNONE (asm/pgtable.h:1051):
 * every walker that keeps, moves, counts or frees the frame asks it, and
 * only what the processor reaches asks PTE_P.
 */
#define PTE_PROTNONE(e) (((e) & (pte_t)(PTE_P | PTE_U | PTE_NONE)) == (pte_t)PTE_NONE)
#define PTE_GOING(e)    (((e) & (pte_t)(PTE_P | PTE_U | PTE_NONE)) == (pte_t)(PTE_U | PTE_NONE))
#define PTE_MAPPED(e)   (((e) & (pte_t)PTE_P) != 0 || PTE_PROTNONE(e))

/*
 * A swap entry, which names a page written to a swap area (swap.h): neither
 * present nor PROT_NONE nor going, with bit 9, which a present entry uses
 * for PTE_COW, set. It holds no frame, so PTE_MAPPED is 0 for it; every
 * walker that keeps, moves or frees a user entry asks PTE_IS_SWAP too, as
 * Linux's walkers ask is_swap_pte.
 */
#define PTE_SWAPMARK   ((pte_t)0x200u)
#define PTE_IS_SWAP(e) (((e) & (pte_t)(PTE_P | PTE_NONE | PTE_SWAPMARK)) == PTE_SWAPMARK)

/**
 * The leaf table of `dir` that covers the user address `va`, an array of
 * MMU_TABLE_ENTRIES entries read and written with cpu.h's PTE_ bits, or
 * NULL where `dir` has no table of its own there. With `create` a missing
 * table is made, and one the kernel's directory shares is copied, so that
 * the entries written are this address space's alone; NULL then when no
 * memory could be had. Each architecture's mmu.c defines it.
 */
pte_t *mmu_user_table(page_dir_t *dir, uintptr_t va, int create);

/** Count the user table frames beneath `dir`, excluding the root. The
 * caller keeps the directory alive. Published tables stay until teardown. */
unsigned long mmu_user_table_pages(const page_dir_t *dir);

/** Whether a normal frame allocation for the caller would exhaust its
 * usable pools, including the reserve and the device window's margin. */
int paging_frames_exhausted(void);

/** Make the table of the memory cgroup each user frame is charged to, at
 * boot, for `mem_charge_register` (pressure.h). Returns 0 or -ENOMEM. */
int paging_charge_start(void);

/** The memory cgroup id the user frame at `phys` is charged to, 0 for none
 * or before the table is made. Any context; the answer may be stale by the
 * time the caller acts on it. */
int paging_frame_group(uintptr_t phys);

/**
 * The first user address at or after `va` whose leaf table `dir` may have
 * of its own: `va` when it has one there, and otherwise the end of a
 * span around `va` whose tables it lacks, so that a walk over a
 * sparse region passes an absent upper level in one step. `end` is where
 * the caller's walk ends: spans that begin there or above are not looked
 * at, though the answer may lie above it. Each architecture's mmu.c defines
 * it.
 */
uintptr_t mmu_user_skip(page_dir_t *dir, uintptr_t va, uintptr_t end);

/* Whether a user directory entry may map a huge page, 2 MiB of anonymous
 * memory (cpu.h); 0 where the architecture does not say. */
#ifndef MMU_HUGE
#define MMU_HUGE 0
#endif

#if MMU_HUGE
/* The bytes a huge page maps: one leaf table's span. */
#define HUGE_SPAN MMU_TABLE_SPAN

/**
 * The huge page of `dir` over the user address `va`, a directory entry with
 * PTE_PS and the bits of a leaf entry, or 0 when the entry there names a
 * leaf table or nothing. Beneath a huge page the leaf table it replaced is
 * kept, and `mmu_user_table` and `mmu_user_skip` give that table, whose
 * entries the shared code keeps in step with the page (paging.c). x86-64's
 * mmu.c defines it and the two below.
 */
pte_t mmu_user_huge(page_dir_t *dir, uintptr_t va);

/**
 * Replace the directory entry of `dir` over `va`, which names a leaf table,
 * with the huge page `leaf`, whose address is 2 MiB-aligned; the table is
 * kept. 0, or -1 when the entry names no table or its directory has no room
 * to keep one, as one made without two consecutive frames has none.
 */
int mmu_user_huge_set(page_dir_t *dir, uintptr_t va, pte_t leaf);

/**
 * Put back the leaf table the huge page of `dir` over `va` replaced, and
 * return the page's entry as it was at the exchange, with the accessed and
 * dirty bits the processor set in it; 0 when there was no huge page.
 */
pte_t mmu_user_huge_clear(page_dir_t *dir, uintptr_t va);

/**
 * Clear the bits `clear` of the huge page of `dir` over `va` and set the
 * bits `set`, in one exchange, and return the entry as it is after; 0 when
 * there is no huge page. The caller holds the page-table lock and flushes
 * where the change takes a right away.
 */
pte_t mmu_user_huge_change(page_dir_t *dir, uintptr_t va, pte_t clear, pte_t set);

/** Whether the processor may hold a 2 MiB and a 4 KiB translation of one
 * address that agree, as a split or a promotion leaves them until its
 * flush: 0 on AMD's family 0x10 (Erratum 383). */
int mmu_huge_usable(void);

/**
 * Whether the directory of `dir` over `va` keeps its tables, so that a
 * huge page may be made there, or is not made yet and will keep them when
 * two consecutive frames are free for it then.
 */
int mmu_user_keeps(page_dir_t *dir, uintptr_t va);

/**
 * Count the huge page that the directory entry `leaf` maps as mapped by one
 * more entry (`delta` 1) or one fewer (-1): `thp_mapped` counts a block of
 * frames while any entry maps it whole, and never the huge zero page.
 */
void paging_huge_mapped(pte_t leaf, int delta);
#endif

/** The kernel directory's leaf table that covers the kernel address `va`,
 * which every directory shares, or NULL where there is none. */
pte_t *mmu_kernel_table(uintptr_t va);

#if KVA_MMIO_LARGE
/**
 * Map the kernel address `va` and the MMU_TABLE_SPAN after it with one
 * large page at `phys`, both aligned to the span, with the entry flags
 * `flags`, in place of the leaf table the kernel's directory has there,
 * whose entry `*saved` keeps for `mmu_kernel_unlarge`; the table's own
 * entries must be clear. 0, or -1 where there is no table to replace, a
 * large page is there already or an address is not aligned. The caller
 * drops the translations. Defined by mmu.c where cpu.h sets KVA_MMIO_LARGE.
 */
int mmu_kernel_large(uintptr_t va, phys_addr_t phys, pte_t flags, pte_t *saved);

/** Put back at `va` the directory entry `saved` that `mmu_kernel_large`
 * took, so that the leaf table maps the span again. */
void mmu_kernel_unlarge(uintptr_t va, pte_t saved);
#endif

/**
 * Size the regions of the kernel's layout that the boot decides, before
 * `init_paging`: `modules` bytes of whole pages for the boot modules, and the
 * page-cache window when `window` says that a file system is to be read
 * through it. On i686, whose kernel has a gigabyte of addresses, the heap has
 * what they leave; on x86-64 every region has its size already. Each
 * architecture's mmu.c defines it.
 */
void mmu_layout(size_t modules, int window);

/**
 * Make the kernel's page tables that every directory shares, a step of
 * `init_paging`, marking each frame carved for them used
 * (`frame_take_boot`). On i686 that is the kernel's directory, with the
 * window identity-mapped and a table for every 4 MiB of the kernel's
 * gigabyte; on x86-64, whose directory and direct map `mmu_frame_table`
 * made, it is the windows' PML4 entries and the tables of the MMIO and
 * module regions. Each architecture's mmu.c defines it.
 */
void mmu_init(void);

/** Translate through the kernel's directory from here on, a step of
 * `init_paging`: on i686 this turns paging on; on x86-64 the loader did,
 * and the directory is loaded again. */
void mmu_start(void);

/** Note that the frame allocator is counted and the heap is next, the last
 * step of `init_paging` before it: every page table made from then on comes
 * from the heap on i686 and from the frame allocator on x86-64. */
void mmu_heap_ready(void);

/**
 * The first physical address the kernel cannot reach, which bounds the
 * memory the frame allocator takes: 4 GiB on i686, whose physical addresses
 * without PAE are 32 bits, and the direct map's end on x86-64.
 */
uint64_t mmu_phys_reach(void);

/**
 * The kernel's address of `bytes` for the frame table, page-aligned, or
 * NULL when no memory holds it. `map` is the firmware's memory with the
 * kernel and the modules reserved; the caller reserves the table in it. On
 * i686 the table is carved at the boot allocator's break, in the identity
 * window. On x86-64 the direct map is built and loaded first, so that the
 * table may lie anywhere, and it goes at the top of the highest usable
 * range above the window that holds it, or at the break when none does.
 */
void *mmu_frame_table(struct frame_map *map, size_t bytes);

/** Mark the boot's frame `frame` used, for the architecture's table carving
 * before the heap exists; nothing before the frame table exists. */
void frame_take_boot(uintptr_t frame);

struct mm;
struct vma;
struct vm_spaces;

/**
 * Give the directory `child` the user pages of `from`, the address space in
 * use, as fork does: each present user page of `from`'s regions is the same
 * frame in the child, with a reference taken, and nothing is copied. A writable
 * page of a private region becomes read-only and copy-on-write (PTE_COW) in
 * both, so that the first write on either side takes a copy of its own; a
 * read-only page is shared as it is, and a write to it still faults; a page
 * of a shared region keeps its rights in both, so that a store is seen by
 * both. A region marked VM_PROT_DONTFORK is passed over, since the child
 * does not get it (`vm_copy`). VM_PROT_WIPEONFORK regions are passed over
 * too, so the child faults in zero pages of its own, and so are the regions
 * of files with no page of the process's own, whose pages the child faults
 * in from the file. The caller has called `mm_note_anon` for the whole
 * space, and holds its regions' lock to write.
 * Returns 0, or -1 when a page table of the child cannot be had.
 */
int paging_fork_copy(struct mm *from, page_dir_t *child);

/**
 * Add the child `child` of a fork of `parent`, whose regions are made, to the
 * list of spaces (`struct vm_spaces`, vm.h) of each device object its regions
 * map that keeps one, and of each file they map that keeps one, for its
 * write-back (`wb_spaces`) or its truncation (`cut_spaces`), since the fork
 * gave it the entries of the parent's pages (`paging_fork_copy`), writable
 * ones among them. The caller holds the parent's regions' lock to write, for
 * which a walk of the list waits at the parent; it then finds the child too,
 * whose place on the list is after the parent's. 0, or -ENOMEM. May sleep.
 */
int paging_spaces_fork(struct mm *child, const struct mm *parent);

/**
 * Build the frame table and the kernel's directory, turn translation on and
 * start the heap; the boot calls it once. `map` is the physical memory the
 * firmware's map establishes, with the kernel image and the modules already
 * reserved; the frame table is sized from it, one word per frame below its
 * top, and the table and the boot allocator's memory are reserved in it
 * before this returns. The heap is sized from what the frame allocator then
 * manages (`kheap_size_for`). A frame table that would need memory the map
 * does not offer stops the boot with a panic.
 */
void init_paging(struct frame_map *map);

/**
 * Give the page at `addr` in the directory in use the user bit, or take it
 * away. Setting it sets it in the entries above the leaf too, since the
 * processor tests it at each level; clearing it leaves them. A page with no
 * table is left alone. The debug shell's ring-3 exercise uses it on the
 * kernel's own pages. Each architecture's mmu.c defines it.
 */
void paging_set_user(uintptr_t addr, bool user);

/**
 * Set or clear the write bit of the present page at `addr` in `dir`; nothing
 * when the page is not present. The ELF loader makes a page of a segment
 * without write read-only with it, after it has copied the page in through
 * a temporary mapping, so that a user store there faults. The entry is read
 * and then stored, so the space must be one that no processor runs yet, as
 * the loader's is: a bit that a processor set between the two would be lost.
 */
void paging_set_writable(page_dir_t *dir, uintptr_t addr, bool writable);

/**
 * Allow or forbid instruction fetches from the present page at `addr` in
 * `dir`, by PTE_NOEXEC, which is 0 where the processor has no such bit;
 * nothing when the page is not present. The ELF loader uses it to keep a
 * page of a segment without execute from running. As for
 * `paging_set_writable`, no processor runs the space yet.
 */
void paging_set_exec(page_dir_t *dir, uintptr_t addr, bool exec);

/** The bits of a user page's entry that a region with the protection `prot`
 * (VM_PROT_*) gives it beside its access: PTE_NOEXEC when the region has no
 * VM_PROT_EXEC, and its protection key (VM_PROT_KEY) in PTE_PKEY. */
pte_t paging_prot_bits(uint32_t prot);

/** Drop the translation of `addr` in the running processor's directory
 * wherever a processor has it (`paging_flush_dir`). */
void paging_flush_tlb(uintptr_t addr);

/**
 * Drop the translation of `addr` in `dir` wherever a processor has it.
 *
 * A user address is dropped on this processor when it translates through
 * `dir`, and on every other that does (`smp_tlb_shootdown`), before this
 * returns, so that the caller may free the page's frame next. A kernel
 * address is in every directory, and is dropped on every processor before
 * this returns (`smp_kernel_flush`).
 */
void paging_flush_dir(const page_dir_t *dir, uintptr_t addr);

/**
 * Drop the translations of the user pages [`start`, `end`) of `dir`,
 * page-aligned, wherever a processor has them: this processor's when it
 * translates through `dir`, and every other's with one shootdown, before
 * this returns. Past `PAGING_FLUSH_CEILING` pages every user translation
 * is dropped instead, as Linux's `tlb_single_page_flush_ceiling` has it.
 * An empty range does nothing.
 */
void paging_flush_range(const page_dir_t *dir, uintptr_t start, uintptr_t end);

/* The most pages `paging_flush_range` drops one at a time: Linux's 33. */
#define PAGING_FLUSH_CEILING 33u

/**
 * A new directory for an address space, or NULL when no memory can be had.
 * The kernel's entries are copied from the kernel's directory, so that the
 * kernel's tables are shared and a mapping made in them later is seen
 * through this one too; no user page is mapped. The kernel's tables all
 * exist from the boot, since one made after the copy would be missing
 * here. Each architecture's mmu.c defines it.
 */
page_dir_t *clone_page_directory(void);

/** The physical address of `dir`'s top table, which the processor's page
 * table register (CR3) takes. */
uintptr_t get_page_dir_phys(page_dir_t *dir);

/** Translate through `dir` on this processor, loading CR3, and record it
 * as the one in use (`_curr_dir`); nothing when it is already. */
void switch_page_directory(page_dir_t *dir);

/**
 * Translate through the kernel's own page directory, for an interrupt
 * handler that touches kernel data an arbitrary process's directory may not
 * map, and return what `paging_leave_kernel` needs to put the interrupted
 * one back. The processor's register is read and written directly, since
 * the record `switch_page_directory` keeps may be out of step here.
 */
uintptr_t paging_enter_kernel(void);

/** Put back the translation `paging_enter_kernel` replaced, if it did. */
void paging_leave_kernel(uintptr_t saved);

/**
 * Back the user address `virt_addr`, rounded down to its page, in `dir` with
 * a frame from `alloc_user_frame`, present, writable and user, and return
 * the frame's physical address; 0 when no page table or no frame can be
 * had. The frame is not zeroed. It is marked a private copy and counts as
 * an anonymous resident page, as does an entry it replaces.
 */
uintptr_t alloc_user_page(page_dir_t *dir, uintptr_t virt_addr);

/**
 * A free frame for a user page, with one reference, not mapped and not
 * zeroed, for a page that is filled before it is mapped. Returns its
 * physical address, or 0 when the free frames are the reserve's and the
 * caller may not take them (`mem_may_take`), when none is free, or when
 * `rach2.framefail` fails it. A refusal is logged and sets the current
 * process's `frame_refused`, by which the page fault handler ends the
 * process with SIGKILL.
 */
uintptr_t alloc_user_frame(void);

/** `alloc_user_frame` for a page read back from swap, charged to `group`, the
 * memory group its slot is charged to (`swap_fault_group`), as Linux's
 * mem_cgroup_swapin_charge_folio charges it. */
uintptr_t alloc_swapin_frame(int group);

/**
 * Map the frame at `phys` at the user address `virt`, rounded down to its
 * page, in `dir`, with the entry bits `flags` (any of those PTE_FLAGS
 * covers), making `dir`'s own table for it when needed, and drop the old
 * translation wherever a processor has it. No frame is allocated and no
 * reference changes: the caller owns the frame's references. The page
 * counts as resident of the kind `kind` (MM_RSS_ANON and on, mm.h), which
 * the caller reads from the region it maps the page for, and an entry it
 * replaces as one of the same kind. Returns 0, or -1 when no table can be
 * had.
 */
int map_user_frame(page_dir_t *dir, uintptr_t virt, uintptr_t phys, pte_t flags, int kind);

/**
 * Bring in every page of [addr, addr + len) of the current process for a
 * read, or for a write when `write` says so, as a user fault would, the
 * stack's growth included, so that the kernel can touch the range without
 * faulting. Returns 1 when every page is present and allows the access, and
 * for an empty range; 0 when a page lies in no region or its region does
 * not allow the access, when no frame can be had once the wait for reclaim
 * that a refused frame starts has ended without one (`mem_page_wait`),
 * when the range wraps, or when there is no current address space, and
 * the caller then answers -EFAULT. It may sleep. A 1 says only that each page
 * was there, and not all at once in a group at its memory.max that has not the
 * room: another thread's unmap or reclaim may take a page at once, the
 * regions' lock held to read or not, so the caller reaches the range through
 * the calls of usercopy.h, whose faults bring a page in again or end them.
 */
int vm_prefault_range(uintptr_t addr, uintptr_t len, int write);

/** `vm_prefault_range` for a caller that goes on with what is there and comes
 * back for the rest, a write that copies piece by piece: it brings in the pages
 * up to the first that is refused a frame, and waits for a frame only for the
 * first of the range. */
int vm_prefault_part(uintptr_t addr, uintptr_t len, int write);

/** Clear `bits` in the present entry of `mm` at the user address `addr`, a
 * mark a pin or a guest's mapping ends, under the page-table lock, so that
 * a fault's change of the entry is not undone. The caller holds `mm`'s
 * regions' lock, which keeps an unmap out (mm.h). */
void paging_entry_clear(struct mm *mm, uintptr_t addr, pte_t bits);

/**
 * Move the count of zaps of `mm` (`struct mm`'s `zaps`) for a change made
 * under its regions' lock held to write that takes pages away without
 * changing a region, as MADV_GUARD_INSTALL does: a fault that let the lock
 * go across a file's operation then maps nothing it found before.
 */
void paging_zap_note(struct mm *mm);

/**
 * Bring in the pages of [start, end) of the current process's regions as
 * faults would, for mmap's MAP_POPULATE and for regions that are locked
 * (`populate_wait`, syscall_proc.c): those of a private writable region for a
 * write, the others for a read; a region with no access or device memory is
 * passed over.
 * It stops at the first page that cannot be had: 0; -ENOMEM when that page was
 * refused memory, which marks the call (`call_refused`) and waits for nothing
 * here; -EFAULT at a guard page (`vm_guarded`), as Linux's populate; -EINTR
 * once a SIGKILL is pending; or -EIO for any other. The page it stopped at, or
 * the end, goes to `*at`. It takes the regions' lock to read, so the caller
 * holds none, and may sleep.
 */
int vm_populate(uintptr_t start, uintptr_t end, uintptr_t *at);

/**
 * Whether the current process may have `pages` more pages locked or pinned
 * when `have` are already, by its soft RLIMIT_MEMLOCK: always for a
 * privileged process, which has Linux's CAP_IPC_LOCK, and for the kernel
 * outside any process. The mlock calls ask it with the pages of the locked
 * regions (`vm_locked`) and the pins with the pages already pinned
 * (`struct mm`'s `pinned`), each bounded on its own, as Linux bounds
 * locked_vm and pinned_vm.
 */
int mem_lock_room(unsigned long have, unsigned long pages);

/**
 * Drop the reference of every present user page in `dir`'s own tables and
 * clear its entry; a frame goes back to the pool with its last reference.
 * The tables stay, for `free_page_directory`. The last user of an address
 * space calls it (`mm_put`), once no other processor translates through
 * `dir` (`smp_space_release`), so that one flush at the end, on this
 * processor alone, is enough. The walk gives way to the tick's switch every
 * bounded batch of pages (`sched_give_way`), so the caller has made `dir`
 * unreachable first: no thread, address space or processor names it. Each
 * architecture's mmu.c defines it.
 */
void free_user_pages(page_dir_t *dir);

/** Make the count of the entries that map each 2 MiB block whole, refusing
 * huge pages (`thp_refuse`) with no memory for it, and register the shrinker
 * that gives reclaim the frames of transparent huge pages, once, at boot
 * (thp.c). Nothing where no entry maps a huge page. */
void paging_thp_init(void);

/** The 4 KiB pages of [start, end), page-aligned, of `dir` that huge pages
 * map, the huge zero page aside: AnonHugePages of a region's smaps. 0
 * where no entry maps one. */
unsigned long paging_user_huge(page_dir_t *dir, uintptr_t start, uintptr_t end);

/**
 * Split each huge page of `mm` across an edge of [start, end), page-aligned,
 * where a region now ends, after a change that may have split a region
 * there, as Linux's vma_adjust_trans_huge splits one, so that no huge page
 * spans two regions; a change that failed or split nothing leaves the page.
 * Under the regions' lock held to write. Nothing where no entry maps a huge
 * page.
 */
void paging_huge_split_edges(struct mm *mm, uintptr_t start, uintptr_t end);

#if MMU_HUGE
/**
 * Collapse the 2 MiB of `mm` from the 2 MiB boundary `start` into one huge
 * page, for khugepaged (`how` THP_SCAN) or MADV_COLLAPSE (THP_COLLAPSE), as
 * Linux 6.12's collapse_huge_page: when the region allows it
 * (`thp_region_allows`) and the entries pass `collapse_scan`, a new huge page
 * is taken, the ranges registered on the space hear that the old pages go
 * (MMN_DROP), the entries lose their present bit and every processor drops
 * their translations, as Linux's pmdp_collapse_flush, so that no thread writes
 * a page while it is copied; then each page is copied into its place in the new
 * one, and each entry with no page, or with a page a read left zeroed, is
 * zeroed; and the entries name the new frames, writable as the region is, and
 * the directory entry becomes the huge page. The old frames' references go
 * last. The caller holds the regions' lock to write, so no fault or pin of this
 * space runs meanwhile. The huge page is charged whole to the group of the
 * first page's charge before the old pages go, as Linux charges the new folio,
 * so the group must have room for all of it under each memory.max above it. 0
 * when the range is a huge page now, or already was; otherwise the negative
 * errno of `collapse_scan`, -ENOMEM when no huge page could be had, -EBUSY when
 * a memory.max refuses its charge, as Linux's SCAN_CGROUP_CHARGE_FAIL, or
 * -EINVAL when the region does not allow one.
 */
int paging_collapse(struct mm *mm, uintptr_t start, int how);
#endif

/**
 * Unmap the present user pages of [start, end) in `mm`, page-aligned: each has
 * its entry cleared and its translation dropped wherever a processor has it,
 * with one flush of the span of pages unmapped in each batch of the range
 * (`paging_flush_range`), and then drops its frame's reference, which frees the
 * frame with its last. A page never backed is passed, and a batch with no page
 * present costs no flush. A NULL `mm`, or one without a directory, changes
 * nothing. munmap, madvise and a brk that shrinks the heap call it, with the
 * space's regions' lock held to write or the space no thread's: it flushes and
 * frees each batch of 8 MiB of entries and gives way before the next. Each
 * page leaves the resident count of its kind, which its
 * region gives it: a live region of `mm`, or one that `vm_detach` took out and
 * `vm_release_detached` has not yet let go.
 */
void unmap_user_range(struct mm *mm, uintptr_t start, uintptr_t end);

/** `unmap_user_range` for pages whose region is no longer in `mm`, nor on
 * its detached list, and was like `like`: the pages a failed mremap moved
 * before their region could be made. */
void unmap_user_range_as(struct mm *mm, uintptr_t start, uintptr_t end, const struct vma *like);

/**
 * Unmap, in every address space, the pages of the device object `obj`
 * (`vm_device_map`) from its page `pgoff` for `count` pages, as Linux's
 * unmap_mapping_range does: a driver calls it when a page moves, when the
 * object frees it, and when the device goes. The regions stay, and the next
 * access to a page faults to the object's `page` again, which maps the page
 * where it is now or, with -1, raises SIGBUS. It may sleep for a space's
 * regions' lock (`paging_zap_where`), so never under a spinlock.
 */
void paging_zap_device(const void *obj, uint32_t pgoff, uint32_t count);

/**
 * `paging_zap_device` for a device object that keeps the list `s` of the
 * spaces that may map it (`struct vm_spaces`, vm.h), which walks those
 * spaces alone, once: with `obj` NULL every page of each region that maps
 * an object whose list is `s`, as a driver whose object has several
 * mappable parts takes all of them back at once, and otherwise the pages
 * `pgoff` to `pgoff + count - 1` of `obj` alone. A space with no such
 * region left, or whose last user has gone, leaves the list. Each space is
 * changed under its regions' lock held to write, which the walk may wait
 * for, or as it stands when the caller holds that lock to read, and its count
 * of zaps moves. The caller has already made the object's `page` refuse or
 * answer anew, by its state or by a lock that `page` takes and the caller holds
 * across the call: no fault that asks the object after the walk began may be
 * given a page of the range.
 */
void paging_zap_spaces(struct vm_spaces *s, const void *obj, uint32_t pgoff, uint32_t count);

/** Let go of the spaces on the list `s` and of its array, for the free of
 * an object that no region maps and nothing else reaches. */
void paging_spaces_free(struct vm_spaces *s);

/**
 * Unmap from every address space the part of each region that `match`
 * picks, given `arg`, and returns 1 for with its range in `*lo` and `*hi`,
 * as a device object's or a truncated file's pages are taken back. Each
 * space is changed under its regions' lock held to write, which the walk
 * may wait for; a space the caller holds to read only is changed as it
 * stands. The caller has already made the object or the file refuse the
 * pages, as for `paging_zap_spaces`.
 */
void paging_zap_where(int (*match)(const struct vma *r, void *arg, uintptr_t *lo, uintptr_t *hi),
                      void *arg);

/**
 * Unmap the pages from page `first` on of the file in memory whose list of
 * spaces is `s` (`struct vm_file`'s `cut_spaces`) from every address space,
 * for a truncation that has set the size and frees them next, as Linux's
 * shmem_setattr calls unmap_mapping_range between i_size_write and
 * shmem_truncate_range (mm/shmem.c), a private mapping's copies among them.
 * A fault that asks the file for a page after the size was set gets none of
 * these, and one that asked before had joined the list, so that the walk
 * moves its space's count of zaps and it maps nothing. Each space is changed as
 * `paging_zap_spaces` changes it.
 */
void paging_cut_spaces(struct vm_spaces *s, uint32_t first);

/**
 * Take write access from every entry of the pages `first` to `end - 1` of
 * the file whose write-back list is `s` (`struct vm_file`'s `wb_spaces`),
 * in each region whose file keeps that list, in the spaces on the list
 * alone, as Linux's folio_mkclean finds each mapping of a folio through
 * its file's tree of regions before its write-back (mm/rmap.c:1014-1118):
 * the next store to such a page faults and calls its file's `mkwrite`. The
 * registered ranges hear MMN_PROTECT first, and each space has one flush.
 * Each space is changed under its regions' lock held to write, which the
 * walk may wait for, and its count of zaps moves under the page-table lock,
 * so that a fault that marked a page before the walk makes it writable only
 * by marking it again; a store's fault joins the list before it marks, so
 * the walk meets every such fault. A space with no region of the file left,
 * or whose last user has gone, leaves the list. The caller holds the file's
 * lock, under which its `mkwrite` marks a page.
 */
void paging_wrprotect_spaces(struct vm_spaces *s, uint32_t first, uint32_t end);

/**
 * Move the entries of [from, from + len) in `mm` to [to, to + len), for
 * mremap: each frame moves with its flags and keeps its references, and a
 * page never backed stays so. The two ranges must not overlap. A moved page
 * keeps its kind of resident page, since the region it goes to is a copy of
 * its own; one it replaces leaves the count of the kind its region gave it.
 * Returns 0, or -1 when a page table for the new range cannot be had, with
 * nothing moved.
 */
int paging_move_range(struct mm *mm, uintptr_t from, uintptr_t to, uintptr_t len);

/**
 * Bring the present pages of [start, end) in `dir`, the space of the calling
 * process or one no thread runs, to the region protection
 * `prot` (VM_PROT_*): no access makes them PTE_NONE, read-only clears the
 * write bit, and write sets it only on a page this process alone holds; a
 * shared page becomes copy-on-write instead, unless `prot` has
 * VM_PROT_SHARED for a shared region, whose pages are written in place, and
 * a copy-on-write page stays so. The no-execute bit follows `prot`. A page
 * not present is left alone, since its fault reads the region's protection.
 */
void paging_protect_range(page_dir_t *dir, uintptr_t start, uintptr_t end, uint32_t prot);

/** Give `dir` and its own page tables back, after `free_user_pages` has
 * dropped its pages. The kernel's directory and the one in use are left in
 * place: a caller switches to another first. It gives way as
 * `free_user_pages` does, to a caller that has made `dir` unreachable.
 * Each architecture's mmu.c defines it. */
void free_page_directory(page_dir_t *dir);

/**
 * Map the device memory [phys_addr, phys_addr + size) into the kernel's
 * MMIO region, cache-disabled (PCD and PWT, PTE_NOCACHE), so that a read of
 * a register is never stale, and return its kernel address; 0, with a
 * record, when the range is empty or wraps or the region has no room left.
 * The address is not the physical one: a driver reaches its registers
 * through what this returns. A region is mapped in tables every directory
 * shares, as `mmio_map` maps a window, and stays for the life of the
 * kernel unless its driver gives it to `mmio_unmap`.
 */
uintptr_t map_mmio(uintptr_t phys_addr, size_t size);

/**
 * Map an MMIO region as `map_mmio` does, with the entries' cache bits
 * `cache` in place of PTE_NOCACHE: PTE_WC for a framebuffer, whose writes
 * then merge into bursts, where the architecture made that entry
 * write-combining.
 */
uintptr_t map_mmio_typed(uintptr_t phys_addr, size_t size, pte_t cache);

/**
 * Map the device memory [phys, phys + size) into a window of the kernel's
 * MMIO region with the cache bits `cache`, PTE_NOCACHE or PTE_WC, and
 * return its kernel address, at the offset `phys` has in its page; 0, with
 * a record, when the range is empty, wraps, lies past what an entry holds
 * (4 GiB on i686) or finds no free run of the region. Each span of
 * MMU_TABLE_SPAN that the range covers whole and that starts at a physical
 * address aligned to it is one large page where cpu.h sets KVA_MMIO_LARGE,
 * 2 MiB on x86-64, for which the window is placed at the same offset from
 * an aligned kernel address; the rest is 4 KiB pages. `mmio_unmap` takes
 * the window away again, so a driver may move a window over a BAR larger
 * than the region. Pages are never executable where the architecture has
 * no-execute. Takes a spinlock of its own, `mmio_lock`, with interrupts off.
 */
uintptr_t mmio_map(uint64_t phys, size_t size, pte_t cache);

/**
 * Map the `count` frames of `frames`, in order and each a page, into one
 * window of the kernel's MMIO region with the cache bits `cache`, 0 for
 * write-back, and return its kernel address; 0, with a record, when
 * `count` is 0 or no free run of the region holds it. The frames need not be
 * adjacent: this is how a driver reaches a buffer of scattered pages, such
 * as the shared memory a memfd holds, as one range. The caller keeps its
 * references to the frames while the window is mapped, and gives the window
 * to `mmio_unmap` with `count` pages. Takes `mmio_lock` as `mmio_map` does.
 */
uintptr_t mmio_map_frames(const uintptr_t *frames, uintptr_t count, pte_t cache);

/**
 * Unmap the window `mmio_map` returned at `va` for `size` bytes, the same
 * size it was given, and give its room back to the region; every processor
 * has dropped its translations when this returns. Nothing for a range
 * outside the region.
 */
void mmio_unmap(uintptr_t va, size_t size);

/** The page that maps `va` in the MMIO region: PAGE_SIZE, MMU_TABLE_SPAN
 * for a large page, or 0 where nothing is mapped. */
size_t mmio_page_size(uintptr_t va);

/** The bytes of the MMIO region in use in `*used`, and the longest free
 * run, the largest window that can be mapped now, in `*largest`. */
void mmio_usage(size_t *used, size_t *largest);

/**
 * Map the frame at physical `phys` at a temporary kernel address and return
 * it, or 0, with a record, when every slot is held. The mapping lasts until
 * `kunmap_temp`, which any processor may call; a slot is its holder's alone.
 * The holder neither sleeps nor touches user memory before that, so that no
 * more slots are held than processors run, and one is always free; a caller
 * that may sleep has `kmap_hold`. Any context. The paths that zero, copy or
 * fill a user frame use these, because on i686 a user frame may lie above the
 * identity-mapped window. Where the direct map reaches every frame
 * (`ARCH_DIRECT_MAP_ALL`, x86-64), the address is the frame's there and nothing
 * is mapped.
 */
void *kmap_temp(uintptr_t phys);

/**
 * `kmap_temp` for a holder that may sleep, and wake on another processor: a
 * sweep of a slot drops every processor's translations before the slot is
 * taken again (`smp_kernel_flush`). It gives out three slots of four, and 0
 * with no record when each of them is held, as when some 700 threads sleep in
 * a read. The caller then does without one, as `kmap_read` and the copies
 * beside it do (mm/kmap.h): it neither fails nor waits, since a holder of a
 * slot may wait for a loop device whose thread needs one as well.
 */
void *kmap_hold(uintptr_t phys);

/**
 * Map the frame at physical `phys` at a kernel address of this processor's
 * own and return it, with interrupts off from here to `kunmap_cpu`, which
 * restores them as `*flags` saved them. It never fails, so a copy that
 * must reach a frame while holding a file's lock neither fails nor waits
 * for a slot that a holder of `kmap_hold` may keep across a sleep on that
 * lock. Nothing may sleep or fault between the two, and a processor maps
 * one frame so at a time: on i686 each has a slot past the pools of
 * `kmap_temp` that no other processor uses, as Linux's kmap_atomic maps a
 * fixmap slot of the processor's own with preemption off (mm/highmem.c).
 * Where the direct map reaches every frame (`ARCH_DIRECT_MAP_ALL`), the
 * address is the frame's there. Any context.
 */
void *kmap_cpu(uintptr_t phys, uint32_t *flags);

/** Release the mapping `kmap_cpu` returned and restore interrupts as
 * `flags`, which it saved, says. */
void kunmap_cpu(void *va, uint32_t flags);

/**
 * Split the temporary slots into a pool for each of `cpus` processors, at
 * most 32, of whole words of the slot maps; with more processors, several
 * share a pool by their index modulo the count. Called once, while the boot
 * processor alone runs; a slot held then stays held and is given back to the
 * pool its index now falls in. Nothing on x86-64.
 */
void paging_temp_split(unsigned int cpus);

/** Whether the frame of the physical address `phys` is not the allocator's:
 * past the top of memory, or one the memory map does not offer, which
 * firmware and devices have. /dev/mem reaches these and the first megabyte,
 * as Linux's STRICT_DEVMEM allows. */
int paging_frame_is_device(uintptr_t phys);

/**
 * Release a mapping `kmap_temp` or `kmap_hold` returned. The caller must not
 * use the address again. On i686 the slot stays mapped until its pool is next
 * swept: when a pool has none free, every released slot of it is unmapped at
 * once and every processor drops its translations, once for all the pool's
 * releases, as Linux's `kmap` does with its pool.
 */
void kunmap_temp(void *va);

/**
 * Zero the frame at physical `phys`. It maps the frame on this processor
 * alone (`kmap_cpu`), as Linux's clear_highpage maps by kmap_local, so it
 * takes no slot of `kmap_temp`, whose sweep waits for every processor, and it
 * cannot fail: returns 0. Any context but between `kmap_cpu` and `kunmap_cpu`,
 * since a processor maps one frame so at a time.
 */
int paging_zero_frame(uintptr_t phys);

/** Copy the frame at physical `src` into the one at physical `dst`; -1
 * when no temporary mapping was free, and then nothing was copied. */
int paging_copy_frame(uintptr_t dst, uintptr_t src);

/**
 * A free frame from anywhere the map offers, marked used with one
 * reference: from above the window first, and from the window only while it
 * has frames to spare for `alloc_kernel_frame`. 0 when none is free, when
 * the free frames are the reserve's and the caller may not take them
 * (`mem_may_take`), or when `rach2.framefail` fails it. The caller reaches
 * it through a mapping, never through its physical address. It never
 * sleeps.
 */
uintptr_t alloc_frame(void);

/**
 * `count` free frames at consecutive physical addresses, each marked used
 * with one reference, for a structure a device or the processor reads by
 * its physical address across pages, as Linux's alloc_pages of an order
 * above 0 gives: the physical address of the first, or 0 when no run of
 * `count` is free or under the same refusals as `alloc_frame`. The run is
 * sought in the frame table itself, so it does not depend on the order in
 * which frames were freed; on x86-64 a run of two comes from the running
 * processor's list first. Each frame is given back on its own
 * (`free_frame`), or a run of two whole (`free_frame_pair`). It never
 * sleeps.
 */
uintptr_t alloc_frames(uint32_t count);

#if MMU_HUGE
/**
 * Two consecutive free frames for a caller that does with one when there are
 * none, a program's page directory: the physical address of the first, each
 * marked used with one reference, from the running processor's list, which
 * one search of the frame table fills, or 0 at once when it finds none, or
 * under the refusals of `alloc_frame`. Unlike `alloc_frames` it neither
 * empties the other processors' lists nor searches again until a frame has
 * gone back beside a free one. It never sleeps.
 */
uintptr_t alloc_frame_pair(void);

/** Drop one reference of each of the two consecutive frames at `phys`, which
 * `alloc_frame_pair` gave, or `alloc_frames` as a run of two: they stay
 * together on the running processor's list, for the next such run, when both
 * references were the last. Any context. */
void free_frame_pair(uintptr_t phys);
#endif

/**
 * A free frame wholly below the physical address `limit`, marked used with
 * one reference, for a device that drives fewer address bits than the
 * machine has, as Linux's GFP_DMA32 gives one below 4 GiB: its physical
 * address, or 0 when none is free there or under the same refusals as
 * `alloc_frame`. The caller reaches it through a mapping, and gives it back
 * with `free_frame`. It never sleeps.
 */
uintptr_t alloc_frame_below(uint64_t limit);

/** Drop a reference to the frame at `phys`, as `frame_unref` does; the
 * frame goes back to the pool with its last. */
void free_frame(uintptr_t phys);

/** The physical address behind kernel virtual address `va` in the kernel
 * directory, or 0 when nothing is mapped there. Each architecture's mmu.c
 * walks its tables, large pages included where it has them. */
uintptr_t paging_virt_to_phys(uintptr_t va);

/** The physical address `dir` maps the user address `va` to, or 0 when the
 * page is not present, a page in swap among them. It takes no hold: beside
 * reclaim the page may leave that frame at any moment, whatever lock of the
 * regions the caller holds to read, so the answer names a frame and does not
 * lend it. */
uintptr_t paging_user_phys(page_dir_t *dir, uintptr_t va);

/** Whether the address space of `dir` has a page at `va`, in memory or in
 * swap. The caller holds the regions' lock, so that the tables stay. */
int paging_user_backed(page_dir_t *dir, uintptr_t va);

/** What the entry of `dir` at `va` tells mincore(2): 1 for a page in memory,
 * mapped or, for an entry that names a slot of swap, in the swap cache; 0 for
 * one in swap alone; and -1 where there is no page. The caller holds the
 * regions' lock, so that the tables stay. */
int paging_user_incore(page_dir_t *dir, uintptr_t va);

/* What `paging_user_page` finds at an address. */
#define PAGING_PAGE_NONE   0 /* no page */
#define PAGING_PAGE_ZERO   1 /* a page a read brought in zeroed, never stored into */
#define PAGING_PAGE_DEVICE 2 /* a frame the allocator does not count */
#define PAGING_PAGE_FRAME  3 /* a page of memory */

/** What `dir` maps the user address `va` to, a PAGING_PAGE_ value. A page a
 * read brought in zeroed and nothing has stored into since is told apart,
 * since Linux maps its zero page there, which belongs to no node. */
int paging_user_page(page_dir_t *dir, uintptr_t va);

/* Counts of resident RAM pages in a user range; device and zero pages are
 * excluded. Anonymous ownership is independent of the dirty bit. `swapped`
 * counts the entries that name a swap slot, which are not in `frames`. */
struct paging_frame_counts {
    unsigned long frames;
    unsigned long dirty;
    unsigned long pinned;
    unsigned long anon;
    unsigned long swapped;
};

/** Count the pages paging_user_page calls PAGING_PAGE_FRAME in [start, end)
 * of `dir` into `counts`, including dirty, pinned and anonymous subsets.
 * Pass absent tables as paging_user_count does. */
void paging_user_frames(page_dir_t *dir, uintptr_t start, uintptr_t end,
                        struct paging_frame_counts *counts);

/** Whether [start, end) of `dir`, in one private region, has a page of the
 * region's own: a page in swap, a frame marked anonymous (`frame_make_anon`)
 * or, for a region of no file (`file` 0), any page paging_user_page calls
 * PAGING_PAGE_FRAME. The walk ends at the first. The caller holds the
 * regions' lock to write, or to read with the entries' changes kept out. */
int paging_user_private(page_dir_t *dir, uintptr_t start, uintptr_t end, int file);

struct mm;

/**
 * The frames of the RAM pages `mm` maps at the `n` pages from the user
 * address `va`, into `frames`, for a mapping of them into another program
 * that writes them, as KVM gives a guest's pages to the transport over
 * memory shared with the VM: each page present, writable and not
 * copy-on-write in a writable region that is neither a device's, a guard nor
 * memfd_secret's, its frame one the allocator counts, and, in a private
 * region, mapped by no other address space. A frame is given with a
 * reference, taken under the page-table lock with the read of the entry, so
 * that a change of the page meanwhile cannot free it first; the caller drops
 * each (`frame_unref`).
 *
 * The number of pages from the first whose frames it gave, less than `n` at
 * the first page it refuses, and 0 once `mm` has ended (`mm->dir` NULL). One
 * walk of the tables serves the run, as Linux's vfio_pin_pages_remote takes a
 * batch of pages a call at a time (vfio_iommu_type1.c:551-590 and 597-713).
 * The caller holds the regions' lock to read. It brings nothing in and does
 * not sleep.
 */
uint64_t paging_user_ram_frames(struct mm *mm, uintptr_t va, uint64_t n, uintptr_t *frames);

/* The debug kernel, the lock checker's, also checks the resident counts
 * against the page tables at the end of each change of the regions
 * (`paging_rss_check`), and stops at a count that would go below zero
 * (mm.c, `mm_resident_add`). */
#if defined(RACH2_LOCKDEP) && !defined(RACH2_RSS_CHECK)
#define RACH2_RSS_CHECK 1
#endif

#ifdef RACH2_RSS_CHECK
/**
 * Check the resident counts of `mm` by kind (`mm_rss_snapshot`) and their
 * total (`mm_resident`) against a walk of every user entry of its page
 * tables, the debug kernel's check that no change of an entry went
 * uncounted: 0 when the kinds agree, the total is their sum and no entry
 * maps a page outside every region, else -1, with the figures logged. Run
 * between changes, never midway through one, with the regions' lock held
 * to write.
 */
int paging_rss_check(struct mm *mm);
#endif

/** Count the present pages of the user range [start, end) of `mm` into
 * `*present`, those the processor marked dirty into `*dirty`, and those
 * whose frames are marked anonymous into `*anon`,
 * passing a span of absent tables in one step (`mmu_user_skip`), so that a
 * large region with few pages costs few steps. The caller holds the
 * regions' lock. Each span is read under the page-table lock. */
void paging_user_count(struct mm *mm, uintptr_t start, uintptr_t end, unsigned long *present,
                       unsigned long *dirty, unsigned long *anon);

struct mm;

/* The flags of `paging_access`: a write, not a read; Linux's FOLL_FORCE,
 * which ptrace and /proc/PID/mem give and nothing else; and a wait for the
 * regions' lock that SIGKILL ends, as access_remote_vm's, which /proc's
 * readers of another process's memory give. */
#define PAGING_ACCESS_WRITE    1
#define PAGING_ACCESS_FORCE    2
#define PAGING_ACCESS_KILLABLE 4

/**
 * Read or write `len` bytes at `addr` of the address space `mm`, which need
 * not be the one in use, a write when `flags` has PAGING_ACCESS_WRITE:
 * missing pages are brought in as a fault would bring them, and a write
 * reaches a read-only private page, a breakpoint in the program's text,
 * through a copy of its own. With PAGING_ACCESS_FORCE, as Linux's
 * FOLL_FORCE (mm/gup.c, check_vma_flags), a page of a PROT_NONE region is
 * reached too, for a write only in a private one; without it such a page is
 * -EIO. An address outside user space, a page of no region, of a guard, of
 * device memory, of memfd_secret or of the vDSO's data pages, [vvar], a
 * page that cannot be backed, and a page of a read-only shared region for a
 * write are -EIO, as Linux's get_user_pages refuses them.
 * Returns 0, -EIO, or -ENOMEM when no temporary mapping was free or a page
 * was refused memory, which marks the call (`call_refused`): it waits for
 * nothing here, since the caller may hold locks, and a system call that ends
 * with -ENOMEM waits as it returns (`mem_call_wait`). The bytes before the
 * page that failed are read or written. It may
 * sleep, bringing a page in or releasing a file a region let go of
 * meanwhile, and looks each page up again after a sleep.
 *
 * With PAGING_ACCESS_KILLABLE, as Linux's access_remote_vm and
 * __get_user_pages (mm/gup.c), SIGKILL ends every wait for `mm`'s regions'
 * lock, the first and each take again after a fill, a balance or a stack's
 * growth let it go, and a SIGKILL pending before a page, or before a take
 * again, ends the access there: -EINTR, the pages before it read or
 * written. Without the flag each wait is for the lock alone.
 */
int paging_access(struct mm *mm, uintptr_t addr, void *buf, uint32_t len, int flags);

/**
 * Test switch: with `rach2.framefail` on the boot line, `/dev/framefail`
 * takes a count, and the count-th frame allocation made inside a system
 * call from then on fails as a full machine's would. Allocations for a
 * user page fault are not counted, so the process arming it is not the
 * one that fails. Returns -1 when the switch is off.
 */
int paging_framefail_arm(uint32_t count);

/**
 * Take a free frame of the window for the kernel, with one reference and no
 * user mapping, and return the kernel's address of it; NULL when the window
 * has none free. The reserve does not apply. The frame is of the DMA pool,
 * below the window's top, HARD_MEMORY_LIMIT, so `virt_to_phys` gives a
 * device its address, which fits 32 bits. The caller owns it until
 * `free_kernel_frame`.
 */
void *alloc_kernel_frame(void);

/** Return a frame `alloc_kernel_frame` gave. */
void free_kernel_frame(void *frame);

/**
 * Take a free frame for a device that is given 64-bit addresses, such as
 * a virtio 1.x device, with one reference and no user mapping, and return
 * the kernel's address of it; NULL when none is free. The reserve does not
 * apply. Where the direct map reaches every frame (`ARCH_DIRECT_MAP_ALL`,
 * x86-64) the frame is taken as `alloc_frame` takes one, from above the
 * window first, and from the window's top only when no other is free, as
 * Linux gives such a device any memory (its DMA mask of 64 bits), so that
 * the device's pages leave the window to the devices that need it; on
 * i686 it is `alloc_kernel_frame`'s, the window being the memory with a
 * kernel address. `virt_to_phys` gives the device its address. The caller
 * owns it until `free_dma64_frame`.
 */
void *alloc_dma64_frame(void);

/** Return a frame `alloc_dma64_frame` gave. */
void free_dma64_frame(void *frame);

/** Mark `frame` used by a boot reservation, with the counts kept; for
 * `mem_reserve`, which takes memory after the table exists. */
void paging_mark_reserved(uintptr_t frame);

/** The frames the allocator manages, counted at boot: those above the
 * boot's reservations that were free then. */
size_t frame_total_count(void);

/** The least memory, in KiB, the kernel boots with once its own image, the
 * modules and the frame table are reserved. Below it the boot faults in
 * whatever first takes a frame, so the boot stops such a machine with a
 * panic that names the cause instead (kernel.c); the recovery image on
 * 10 MiB has 1408 KiB and boots. */
#define FRAME_MIN_MANAGED_KIB 1024u

/** The physical frames free in the pool now, Linux's NR_FREE_PAGES, a count
 * every writer of the table keeps, read without a lock: what reclaim and the
 * watermarks go by. The frames on the processors' lists are not in it. */
size_t frame_free_count(void);

/** The frames free now in the pool and on the processors' lists, read without
 * a lock: what MemFree and sysinfo report, to the frame where nothing takes
 * or frees one meanwhile. */
size_t frame_free_total(void);

/** Give each processor started a list of free frames of its own, so that an
 * allocation takes no lock that another processor wants. Once, at boot,
 * after the processors are started; until then, and on a machine with no
 * memory above the window, every frame comes from the pool. */
void paging_lists_start(void);

/**
 * Give the frames on every processor's list back to the pool, as Linux's
 * drain_all_pages does (mm/page_alloc.c:2813): how many there were. Whoever
 * finds memory short asks this before it reclaims, refuses or ends a
 * process, and tries again when the answer is not 0. Any context, under any
 * lock but the frames' own.
 */
uint32_t paging_lists_drain(void);

/** The frames of the window, below HARD_MEMORY_LIMIT, that the allocator
 * manages, counted at boot as `frame_total_count` counts them: the pool of
 * `alloc_kernel_frame`, and of user pages once the frames above it are
 * gone. */
size_t frame_window_total_count(void);

/** The window's frames free now: what `alloc_kernel_frame` can still give,
 * read without a lock. */
size_t frame_window_free_count(void);

/** The fewest frames the window has had free at once since boot, read
 * without a lock: how near `alloc_kernel_frame` came to failing, even for
 * an instant no sampling of `frame_window_free_count` would see. */
size_t frame_window_free_min(void);

/**
 * Make every page table of [va_start, va_start + size) in the kernel's
 * directory, with no page mapped, so that `map_kernel_frame` can later write
 * an entry every directory sees: a table made after a directory copied the
 * kernel's entries would be missing from it. On i686 `va_start` must be
 * aligned to a table's span, 4 MiB; on x86-64 it need not be, and the range
 * must lie in the PML4 entries the boot made. Returns 0, or -1 when a table
 * cannot be had or the range runs past the end of the address space. Each
 * architecture's mmu.c defines it.
 */
int premap_kernel_window(uintptr_t va_start, size_t size);

/**
 * Map the frame at `phys` at the page-aligned kernel address `va`, present
 * and supervisor-only, writable when `writable` says, and drop the address's
 * old translation (`paging_flush_tlb`). The page table must exist
 * (`premap_kernel_window`); where it does not, nothing is mapped. The page
 * cache maps a frame read-only on a read fault, so that the first write
 * faults again and marks it dirty.
 */
void map_kernel_frame(uintptr_t va, uintptr_t phys, int writable);

/** Clear the entry of the page-aligned kernel address `va` and drop its
 * translation (`paging_flush_tlb`); nothing where the page table is
 * absent. */
void unmap_kernel_frame(uintptr_t va);

/** Clear the entries of the `count` kernel pages from the page-aligned `va`
 * and drop their translations on every processor, with one request to each
 * other (`smp_kernel_flush`), before this returns; pages not mapped are
 * passed over. The caller frees the frames only after. */
void unmap_kernel_frames(uintptr_t va, uint32_t count);

/** Clear the entries of the `count` kernel pages from the page-aligned `va`
 * and drop this processor's translations of them, as `unmap_kernel_frames`
 * does, but not the other processors': the caller drops theirs
 * (`smp_kernel_flush`) before it frees a frame the entries named. Returns 1
 * when any of the pages was mapped. */
int unmap_kernel_frames_here(uintptr_t va, uint32_t count);

/** The kernel's directory, whose tables of the kernel's layout every
 * directory shares. */
extern page_dir_t *_kernel_dir;

/*
 * The page directory the running processor translates through, in its
 * record (proc/percpu.h).
 */
#define _curr_dir (this_cpu()->space)

/*
 * The frame table: one word per physical frame below the map's top, named
 * by frame number. 0 means the frame is free; N below `FRAME_REF_MAX` means
 * N mappings share it. A fresh allocation sets the count to 1; copy-on-write
 * fork raises it; freeing a mapping lowers it, and the frame returns to the
 * pool only when the last reference is gone. A pin for a device
 * (`frame_pin`) adds `FRAME_PIN_BIAS` and not 1, as Linux's
 * GUP_PIN_COUNTING_BIAS, so the word tells a pinned frame apart and its
 * mappings are the word modulo the bias: copy-on-write and fork read the
 * mappings, and a frame pinned and mapped once is still this address space's
 * alone, unless a file lends it (`frame_own` in paging.c). The count of a frame
 * in use changes by atomic steps, as a folio's in Linux, and a word goes to and
 * from 0 under the pool's lock. The words at and above `FRAME_REF_MAX` are
 * states and not counts: a frame the map does not offer, and a free one that a
 * processor keeps on its own list or is about to free.
 */
#define FRAME_REF_MAX  0xFFFFFF00u
#define FRAME_LISTED   0xFFFFFFFEu
#define FRAME_ABSENT   0xFFFFFFFFu
#define FRAME_PIN_BIAS 0x100000u
extern uint32_t *_frames;
extern size_t _frames_number; /* the words of the table, the map's top frame */

/**
 * Take another reference on the frame at the physical address `phys`, for a
 * page that another mapping shares, as after a fork. Nothing for a free
 * frame, one past the table, a state word, or a frame already at the most
 * references, FRAME_REF_MAX - 1.
 */
void frame_ref(uintptr_t phys);

/** `frame_ref`, saying whether it took the reference: 1, or 0 for a frame it
 * leaves alone, which a later `frame_unref` must then not drop. For a caller
 * that nothing assures of the frame, as reclaim's scan. */
int frame_get(uintptr_t phys);

/** Take `refs` references, as `frame_ref` takes one, on each `phys[i]` whose
 * bit `i` of `which` is set. The caller keeps each frame from going
 * meanwhile, as `frame_ref`'s does. */
void frame_ref_some(const uintptr_t *phys, uint32_t which, uint32_t refs);

/**
 * Drop a reference on the frame at `phys`; the frame goes back to the pool
 * with its last. Returns the references left, 0 when the frame is free now,
 * and also 0 for a frame past the table or one already free; a state word
 * is returned as it is and nothing changes.
 */
uint32_t frame_unref(uintptr_t phys);

/**
 * Pin the frame at `phys` for a device: it stays out of the pool until
 * `frame_unpin`, whatever mappings go. 0, or -1 for a free frame, one past
 * the table, a state word, or a frame with no room for one more pin, some
 * four thousand.
 */
int frame_pin(uintptr_t phys);

/** Drop a pin `frame_pin` took; the frame goes back to the pool when
 * nothing else refers to it. Nothing for a frame without a pin. */
void frame_unpin(uintptr_t phys);

/** Whether the frame at `phys` has a pin. */
int frame_pinned(uintptr_t phys);

/**
 * Free the pages of `table`, the leaf table at `phys` of the dead space of
 * `dir`, whose first entry maps `va`, for `free_user_pages`: each user page,
 * one with no access (PROT_NONE) too, loses its entry, its record in the
 * reverse map (rmap.h) and then its reference, a run of them at a time, and
 * a swap entry gives its slot back (`swap_entry_free`). An entry that names
 * frame 0 or the table itself is corrupt and is cleared without touching a
 * frame. Returns whether a page went, whose translation the caller flushes.
 */
int paging_free_table(page_dir_t *dir, uintptr_t phys, pte_t *table, uintptr_t va);

struct mm;

/**
 * Take the entry of `mm` at the user page `va` away when it maps the frame
 * at `phys` and the page can be read again from its file, for `rmap_unmap`:
 * a page of a private region of a file on a disk, mapped neither writable
 * nor written, of an unlocked region, that is no private copy, is not
 * pinned and is in a space no driver mirrors (notify.h). The entry is
 * cleared, its record and its count of resident pages go, its translation
 * is flushed and its reference dropped, with the references left in
 * `*left`. 0 when taken; RMAP_KEEP or RMAP_LOCKED (rmap.h) when the entry
 * stays; RMAP_BUSY for a space being freed; -1 when the entry names another
 * frame, whose record is then taken out. The caller holds the regions' lock
 * to read, and holds no page-table lock.
 */
int paging_take_clean(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left);

/**
 * `paging_take_clean` for a page of a disk file's pages in memory (filemap.c),
 * which a private or a shared region of an ext2 file maps, for the
 * `rmap_unmap_as` of `filemap_reclaim`, which has a reference on the page and
 * has found it clean: the entry must not be writable, and the frame no
 * private copy, not pinned, in an unlocked region of a space no driver
 * mirrors. `arg` is unused. Answers as `paging_take_clean`.
 */
int paging_take_disk(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left, void *arg);

/**
 * `paging_take_clean` for a page of a file in memory (shmem.h), which a
 * shared region maps, or a private one until its first store, for the
 * `rmap_unmap_as` of `shmem_reclaim`, which puts the page in swap: the
 * entry may be writable and written, since the frame keeps the page until
 * the swap writer has copied it, and the frame must be no private copy, not
 * pinned, in an unlocked region of a space no driver mirrors. `arg` is
 * unused. Answers as `paging_take_clean`.
 */
int paging_take_shmem(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left, void *arg);

/**
 * Put the swap entry of the slot `*(swap_slot_t *)arg` (swap.h) in place of
 * the entry of `mm` at `va` when it maps the frame at `phys`, for swap's
 * `rmap_unmap_as`: a page of private anonymous memory or a private copy, of an
 * unlocked region, not pinned, of a space no driver mirrors. A page that a
 * read brought in zeroed and nothing has stored into (PTE_ZEROFILL) gets an
 * empty entry, and its next access a zeroed page again. The slot counts the
 * entry; the space counts one resident page fewer and one swap entry more; the
 * translation is flushed and the frame's reference dropped, with the
 * references left in `*left`. A page within a huge page splits it, as Linux
 * splits a huge page that its swap has no 2 MiB of slots for. Answers as
 * `paging_take_clean`.
 */
int paging_swap_entry(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left, void *arg);

/**
 * Bring back every page of `mm` whose entry names a slot of the swap area
 * `area`, as forced reads (`paging_access`), for swapoff: 0, -ENOMEM when no
 * frame could be had, or -EIO when a read failed. A page unmapped, reaped or
 * read back while a read let the regions' lock go needs nothing more, and
 * one that could not be read back for another reason is passed over for
 * swapoff's next pass. Takes the regions' lock to read, and gives way to other
 * threads after every 16 pages read back and every 16 leaf tables searched;
 * sleeps.
 */
int paging_swap_unuse(struct mm *mm, int area);

/** The swap entries of `mm` in [start, end), for smaps' Swap. The caller
 * holds the regions' lock. */
unsigned long paging_user_swapped(struct mm *mm, uintptr_t start, uintptr_t end);

/** Whether the frame at `phys` is anonymous memory or a private copy, which
 * swap may take: the mark `frame_make_anon` sets. */
int paging_frame_anon(uintptr_t phys);

/** The references of the frame at `phys` that are not pins, less those the
 * running thread's unmap batch holds (`struct unmap_batch`). */
uint32_t paging_frame_refs(uintptr_t phys);

/** Drop a reference of the frame at `phys`, as `frame_unref` does: the
 * references left besides those the running thread's unmap batch holds, 0
 * when the frame is free or will be at the batch's flush. */
uint32_t paging_unref_left(uintptr_t phys);

/* The most frame references, spaces and swap frames an unmap batch holds. */
#define UNMAP_BATCH_HELD   128u
#define UNMAP_BATCH_SPACES 16u
#define UNMAP_BATCH_SWAP   16u

/*
 * The entries reclaim took from their address spaces with their
 * translations left on other processors, as Linux's tlbflush_unmap_batch
 * gathers the unmaps of try_to_unmap (TTU_BATCH_FLUSH, mm/rmap.c), so that
 * one flush serves them all: the scan of the page lists opens one for each
 * call and flushes it every few pages (`lru_shrink`). A take of a reclaim
 * whose thread has one open clears the entry, drops its translation on this
 * processor, and leaves the entry's reference of the frame to the batch
 * instead of dropping it; a frame whose other references are gone is
 * counted reclaimed then, and goes back to the pool only at the flush.
 * Until then no frame of the batch is reused, so no processor reads or
 * writes another's page through a translation it still holds. A change of
 * the space's entries meanwhile flushes the space itself, since each take
 * counts in `struct mm`'s `late`. A write(2) to a file whose page went does
 * not: another processor may read the old bytes through a mapping until the
 * batch's flush, as on Linux, whose shrink_folio_list takes a folio from the
 * page cache before try_to_unmap_flush (mm/vmscan.c:1376, 1559, 1574 and
 * 1643 of 6.18.67). A store through that translation faults, since only a
 * page mapped read-only is taken from a disk file.
 *
 * A frame of the swap cache (swap.h) whose entries may be written through
 * such a translation is marked meanwhile, so that its page is neither
 * copied out nor mapped again before the flush (`swap_unmap_flushed`).
 */
struct unmap_batch {
    const struct page_dir *space[UNMAP_BATCH_SPACES]; /* those whose entries went */
    uintptr_t held[UNMAP_BATCH_HELD];                 /* a frame for each reference held */
    struct {
        uintptr_t phys; /* a frame of the swap cache marked for the flush */
        int unmapped;   /* every entry that mapped it went */
    } swap[UNMAP_BATCH_SWAP];
    uint32_t spaces, helds, swaps;
    int all;                   /* more spaces than `space` holds went: flush every processor */
    int late;                  /* a take since the last flush: `unmap_batch_flushed` is due */
    struct unmap_batch *outer; /* the batch open when this one began */
};

/** Note that every processor has dropped the translations of the takes of
 * `b`, so that a change of a space's entries flushes nothing for them any
 * more. */
void unmap_batch_flushed(struct unmap_batch *b);

/** Whether the running thread's batch has room for the unmap of one more
 * page, which takes at most RMAP_UNMAP_MOST entries (rmap.h): 0 when it has
 * none or no room. */
int unmap_batch_room(void);

/**
 * Add the frame at `phys` of the swap cache, which the caller marked while
 * its entries go, to the running thread's batch, with `unmapped` 1 when no
 * entry maps it after: at the flush `swap_unmap_flushed` settles it. -1
 * when the thread has no batch or it has no room, and nothing changes.
 */
int unmap_batch_swap(uintptr_t phys, int unmapped);

#endif
