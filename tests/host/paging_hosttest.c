/**
 * Host test of the range checks of `map_mmio` and `premap_kernel_window`, of
 * the temporary mappings, and of the panic for a supervisor fault in a
 * kernel stack's guard page, on i686.
 *
 * host-deps: tests/host/compat/vm_iter_host.c
 * host-deps: rach2/sys/mm/frame.c rach2/sys/mm/notify.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/mmap_lock_host.c tests/host/compat/commit_none.c
 * host-deps: tests/host/compat/swap_none.c
 * host-deps: tests/host/compat/space_walk_host.c
 * host-deps: tests/host/compat/relax_none.c
 * host-cflags: -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast
 * host-cflags: -U__UINTPTR_TYPE__ -D__UINTPTR_TYPE__=unsigned
 * host-cflags: -U__INTPTR_TYPE__ -D__INTPTR_TYPE__=int
 * host-cflags: -U__SIZE_TYPE__ -D__SIZE_TYPE__=unsigned
 * host-cflags: -U__PTRDIFF_TYPE__ -D__PTRDIFF_TYPE__=int
 * host-cflags: -DRACH2_HOST_CPU
 *
 * `map_mmio` (mm/paging.c) and `premap_kernel_window` (arch/i686/mmu.c)
 * each take a range of the 32-bit address space, and each fails, as its
 * header says, for a range that runs past the top of it. No caller in the
 * kernel passes such a range, so only a test can show the failures.
 * lib/kint.h and lib/kdef.h take `uintptr_t` and `size_t` from the
 * compiler's own names for them, which the flags above make 32 bits wide, as
 * they are on an i686, so every sum in the two functions wraps at 2^32 as it
 * does there.
 *
 * paging.c and the i686's mmu.c are included whole, which reaches the MMIO
 * region's next free page. The processor primitives they call through arch.h,
 * for the control registers, the flags and the TLB, are the test's, and so is
 * the page directory. The heap is a stub that counts the page tables it gives,
 * so a row can say how many tables a window took; the boot allocator must not
 * be reached after the heap exists, and a row that reaches it fails.
 *
 * The rows: a register page mapped at the MMIO region's start; two spans
 * that begin in the first page and end within the last one, whose page
 * count rounded up by `+ PAGE_SIZE - 1` would wrap to a few bytes, which
 * fail with the region's next page unmoved; a region that wraps, which
 * fails; a window below the top given its two tables; a window that runs
 * past the top of the address space, which fails and makes no table; a
 * window that ends exactly at the top given its table; and a window at
 * address 0, given its table.
 *
 * Four rows size the layout as the boot does (`mmu_layout`): with no module the
 * heap ends where the MMIO region starts, 888 MiB up; a module takes whole page
 * tables' spans under it, and no more than 64 MiB; and under `rach2.fswindow`
 * the page-cache window lies between the two.
 *
 * Five rows hold the temporary mappings to their contract on i686: a
 * released slot stays mapped and no caller is given it again until a sweep,
 * which comes only when no slot is free and unmaps every released slot with
 * one change of kernel mappings, so the 960 mappings of the pools make one
 * change; a held slot survives the sweeps; and a mapping fails when every
 * slot is held.
 *
 * Seven more split the slots between processors, as Linux gives each its
 * own kmap_local slots, with `host_cpu` naming the processor that runs: two
 * processors mapping at once take the first slot of each one's own pool and
 * each drops its own translation of it; a slot released on another
 * processor goes back to its owner's pool; a processor that has spent its
 * pool sweeps that pool alone; one whose pool is all held borrows another's
 * free slot, which the owner is then not given; one processor may still hold
 * every slot; and three and 64 processors split the slots in whole words.
 * Every pool's lock is free after each call, and the host's spinlocks trap
 * on a lock taken twice. A processor's own slot past the pools
 * (`kmap_cpu`) maps a frame with interrupts off while every slot of the
 * pools is held, drops its translation on that processor alone, and goes
 * with interrupts restored, touching no pool's bits.
 *
 * Two rows drive the page fault handler with a supervisor write fault: at an
 * address in the guard page below the running thread's kernel stack, which
 * `kstack_overrun_pid` answers with the thread's pid, it must panic as that
 * stack's overrun, and at the stack's lowest byte, above the guard, with the
 * handler's general panic. Each runs in a forked child, whose exit status
 * says which panic came. Two more drive it with faults it recovers from, a
 * page-cache window fault that the fill serves and a user write that
 * becomes SIGSEGV, and check that neither notes a fault for a panic's
 * report, which a later plain panic would show.
 *
 * Four rows give `cow_fault` the entry a second thread's write fault finds
 * when another fault changed it after this one found it present and
 * read-only, as the faults of one address space may at once: made writable
 * by the other's copy, made absent, or its table gone, each of which must
 * run the resolution again and not end in SIGSEGV; and a present read-only
 * page that is not copy-on-write, which stays refused.
 *
 * Five rows run a write-back's walk of the file's list
 * (`paging_wrprotect_spaces`) between a shared store's mark and its entry,
 * through the real walk and both fault paths: the store's fault adds its
 * space to the list before the mark; a fault of an absent page installs
 * nothing (`install_entry`), and one of a read-only page leaves it
 * read-only (`shared_mkwrite`), each because the walk moved the space's
 * count of zaps under the page-table lock; a walk over two regions of a
 * space takes write access from both with one flush of the span it
 * changed, as paging.h says, and leaves alone a space that maps the file
 * but never stored to it; and a space on the list with no region of the
 * file left leaves the list.
 *
 * Three rows give a swap entry's fault a slot that is freed and taken for
 * another page before the entry's lock, which the fault must map nothing
 * for, and one that keeps its frame.
 *
 * Two rows give a /proc reader's `paging_access` with
 * PAGING_ACCESS_KILLABLE a page of a shared file that is not present,
 * whose share runs with the regions' lock let go while another thread
 * takes it to write and keeps it (mmap_lock_host.c's `host_write_held`).
 * SIGKILL reaches the reader while it waits to take the lock again, or
 * before, during the share; each access returns -EINTR without the lock
 * and with no take that would wait for ever, as Linux's GUP takes the lock
 * again with mmap_read_lock_killable.
 *
 * Five rows bring in a page of another process or of a lock's range while no
 * frame is free (`paging_access`, `vm_populate`): the refusal is told from an
 * address out of reach, and its mark left on the call.
 *
 * Returns 0 when every row passes, 1 otherwise.
 */

#include "mm/paging.c"
#include "arch/i686/mmu.c"

extern int printf(const char *format, ...);
extern void *calloc(unsigned long count, unsigned long size);
extern void free(void *p);
extern void exit(int status);
extern int fork(void);
extern int waitpid(int pid, int *status, int options);
extern void _exit(int status);

static int fails;

/** Count a failure and print `row` when `ok` is 0. */
static void check(int ok, const char *row)
{
    if (!ok) {
        printf("paging-hosttest: fail: %s\n", row);
        fails++;
    }
}

/* ---- what paging.c reaches outside itself ---- */

struct percpu cpu_table[NR_CPUS];
unsigned int host_cpu; /* the processor that runs, for `arch_cpu_id` */
uintptr_t mem_reserved_ptr;
volatile uint32_t init_pid = 1; /* no row faults as init */
bool debug_shell_is_home;

static int tables_given;   /* page tables the heap gave since a row began */
static int boot_carves;    /* calls to the boot allocator, which must be none */
static int refusals_noted; /* calls to klog, one for each range that failed */
static unsigned give_ways; /* calls to sched_give_way since a row began */

/** A zeroed page from the host heap, counted as a page table; 0 for more
 * than one page. `*phys` is set to 0. */
void *kalloc_pages(uint32_t count, uintptr_t *phys)
{
    if (phys) {
        *phys = 0;
    }
    if (count != 1) {
        return 0;
    }
    tables_given++;
    return calloc(1, PAGE_SIZE);
}

/** Free a page `kalloc_pages` gave. */
void kfree_pages(void *p, uint32_t count)
{
    (void)count;
    free(p);
}

/** The heap, for a device object's list of spaces, which no row keeps. */
void *kmalloc(size_t size)
{
    return calloc(1, size);
}

/** Free what `kmalloc` gave. */
void kfree(void *p)
{
    free(p);
}

/** The boot allocator: counts the call and gives 0. */
uintptr_t mem_reserve(size_t size, bool align)
{
    (void)size;
    (void)align;
    boot_carves++;
    return 0;
}

/** The boot allocator: counts the call and gives 0. */
void *mem_reserve_ptr(size_t size, bool align)
{
    (void)size;
    (void)align;
    boot_carves++;
    return 0;
}

/** The boot allocator's move past the map's holes: counts the call. */
void mem_reserve_usable(const struct frame_map *map, size_t size)
{
    (void)map;
    (void)size;
    boot_carves++;
}

/** Count the record and print nothing. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
    refusals_noted++;
}

/* Set in a forked child before a fault that must panic: k_panic exits 42
 * when its text contains this and 43 when it does not. */
static const char *expect_panic;

/** Whether the string `hay` contains `needle`. */
static int contains(const char *hay, const char *needle)
{
    const char *h;

    for (h = hay; *h; h++) {
        const char *a = h;
        const char *b = needle;

        while (*a && *b && *a == *b) {
            a++;
            b++;
        }
        if (!*b) {
            return 1;
        }
    }
    return 0;
}

/** With `expect_panic` set, exit 42 when `str` contains it and 43 when it
 * does not; otherwise print `str` and exit 1. */
void k_panic(const char *str)
{
    if (expect_panic) {
        _exit(contains(str, expect_panic) ? 42 : 43);
    }
    printf("paging-hosttest: panic: %s\n", str);
    exit(1);
}

static int notes; /* faults noted for a panic's report since a row began */

/** Count the note: the panic's report shows the last one, and panic.c
 * never clears it, so a note on a path that returns is shown under any
 * later panic of the processor. */
void k_panic_note_fault(const char *name, uintptr_t ip, long error)
{
    (void)name;
    (void)ip;
    (void)error;
    notes++;
}

/** Nothing: the address belongs to the note `k_panic_note_fault` counts. */
void k_panic_note_address(uintptr_t address)
{
    (void)address;
}

/** No panic reads a process here. */
int k_panic_reading(void)
{
    return 0;
}

/** Nothing: the host has no task state segment. */
void tss_set_double_fault_dir(uint32_t dir)
{
    (void)dir;
}

static int segvs; /* SIGSEGVs the fault handler forced since a row began */

/** Count a SIGSEGV; the process is not touched. */
void signal_force(int signo, const struct k_siginfo *info)
{
    (void)info;
    segvs += signo == SIGSEGV;
}

static uint32_t window_bytes; /* the page-cache window's size, 0 for none */
static int window_fills;      /* what `pc_fault` returns */

/** `window_bytes`. */
uint32_t pc_window_size(void)
{
    return window_bytes;
}

/** `window_fills`: 1 when a row has the page cache serve the fault. */
int pc_fault(uintptr_t fault_address, int write)
{
    (void)fault_address;
    (void)write;
    return window_fills;
}

/** Count a reference to `f`, so that a row can see the fault give back
 * what it took. */
void vm_file_get(struct vm_file *f)
{
    f->refs++;
}

/** Count a reference to `f` given back. */
void vm_file_put(struct vm_file *f)
{
    f->refs--;
}

/** NULL: no row maps a device object. */
void *vm_device_object(const struct vm_file *f)
{
    (void)f;
    return 0;
}

/** 0: no row maps a device object. */
int vm_device_whole(const struct vm_file *f)
{
    (void)f;
    return 0;
}

/** NULL: no row maps a device object. */
struct vm_spaces *vm_device_spaces(const struct vm_file *f)
{
    (void)f;
    return 0;
}

/* The processes whose address spaces a walk changes: none, but for the
 * fault-race rows' one. */
process_t *proc_list;

/** The write-combining bits, which no row maps. */
pte_t arch_pte_wc(void)
{
    return PTE_WC;
}

/* The guard page below the running thread's kernel stack, and the thread's
 * pid, as the process layer would answer for them. */
#define GUARD_PAGE 0xC0104000u
#define GUARD_PID  7

/** `GUARD_PID` for an address in `GUARD_PAGE`, -1 for any other. */
int kstack_overrun_pid(uintptr_t addr)
{
    return addr - GUARD_PAGE < PAGE_SIZE ? GUARD_PID : -1;
}

/** 0: the command line has no flags. */
int kcmdline_has(const char *flag)
{
    (void)flag;
    return 0;
}

/** `most`, the largest heap. */
size_t kheap_size_for(uint64_t managed, uint64_t most)
{
    (void)managed;
    return (size_t)most;
}

/** Nothing: the heap is the host's. */
void kheap_init(size_t bytes)
{
    (void)bytes;
}

/** Nothing: the rows call the handler directly. */
void register_isr_handler(uint8_t vector, isr_handler_t handler, const char *name)
{
    (void)vector;
    (void)handler;
    (void)name;
}

/** Nothing: the model's address spaces live as long as the test. */
void mm_get(struct mm *mm)
{
    (void)mm;
}

/** Nothing, as `mm_get`. */
void mm_put(struct mm *mm)
{
    (void)mm;
}

/** Nothing, as `mm_get`. */
void mm_hold(struct mm *mm)
{
    (void)mm;
}

/** Nothing, as `mm_get`. */
void mm_unhold(struct mm *mm)
{
    (void)mm;
}

/** Release the files whose last region went, as mm.c's does with no lock
 * held. */
void mm_reap(void)
{
    vm_file_reap();
}

/** The anonymous identity a truncation gives first, which the model's
 * regions, judged by no merge, need not have. */
void mm_note_anon(struct mm *mm, uintptr_t start, uintptr_t end)
{
    (void)mm;
    (void)start;
    (void)end;
}

/** 0: memory is never short. */
int mem_short(void)
{
    return 0;
}

/** Nothing: a user fault here is signalled through `signal_force`. */
void terminate_current_process(int32_t signo)
{
    (void)signo;
}

/** 0: memory is never short, so no fault finds itself without a frame. */
int mem_oom_fault(void)
{
    return 0;
}

/** 0: memory is never short, so no pre-fault waits for a frame. */
int mem_page_wait(void)
{
    return 0;
}

/** Nothing: no fault has frames charged ahead. */
void mem_fault_end(void)
{}

/* The one region of the fault-race rows, in the space whose regions are
 * `race_space`, or NULL for none. */
static vma_t *race_vma;
static vm_space_t *race_space;

/** `race_vma` for an address within it in `race_space`; 0 for any other
 * address, which no region holds. */
vma_t *vm_find(vm_space_t *vm, uintptr_t addr)
{
    if (race_vma && vm == race_space && addr >= race_vma->start && addr < race_vma->end) {
        return race_vma;
    }
    return 0;
}

/** 0: no page of the rows is a guard page. */
int vm_guarded(const vm_space_t *vm, uintptr_t addr)
{
    (void)vm;
    (void)addr;
    return 0;
}

/** 0: no page of the rows is a guard page. */
int vm_guard_in(const vm_space_t *vm, uintptr_t start, uintptr_t end)
{
    (void)vm;
    (void)start;
    (void)end;
    return 0;
}

/** 0: no stack grows. */
int vm_grow_stack(vm_space_t *vm, uintptr_t page, uintptr_t as_limit)
{
    (void)vm;
    (void)page;
    (void)as_limit;
    return 0;
}

/** Nothing: no file waits to be released. */
void vm_file_reap(void)
{}

/** Nothing: memory is never short. */
void mem_balance(void)
{}

/** 1: memory is never short. */
int mem_may_take(int user_page)
{
    (void)user_page;
    return 1;
}

/** 1: memory is never short. */
int mem_would_take(int user_page)
{
    (void)user_page;
    return 1;
}

/* The mark that a user page with no frame free leaves on the call. */
static uint32_t ran_out_mark;

/** Mark the call as the rows ask; no rule of a sustained stall runs here. */
void mem_frames_ran_out(void)
{
    if (current_proc && ran_out_mark) {
        current_proc->call_refused = ran_out_mark;
    }
}

/** Mark the call as one that found no frame. */
void mem_no_frame(uint32_t count)
{
    (void)count;
    if (current_proc) {
        current_proc->call_refused = CALL_NO_FRAME;
    }
}

/* 0: no frame taken calls the watch. */
volatile uint32_t mem_watch_below;

/** Nothing: no watch looks at the free count. */
void mem_watch_low(void)
{}

/** 0: no list for a processor is made here. */
size_t mem_wmark_low(void)
{
    return 0;
}

/** The same. */
size_t mem_wmark_high(void)
{
    return 0;
}

/** 0: nothing is kept back. */
size_t mem_reserve_frames(void)
{
    return 0;
}

/** One processor runs. */
int smp_cpu_count(void)
{
    return 1;
}

/** 0: no watermark, so the free count is never under it. */
size_t mem_wmark_min(void)
{
    return 0;
}

/** 0: no memory controller charges a frame. */
int mem_charge(uint32_t pages)
{
    (void)pages;
    return 0;
}

/** 0: no group is charged for a page read back from swap. */
int mem_charge_swapin(int id)
{
    (void)id;
    return 0;
}

/** Nothing: no frame has a charge to give back. */
void mem_uncharge(int id, uint32_t pages)
{
    (void)id;
    (void)pages;
}

/* The fault address the handler reads, which the fault rows set. */
static uint32_t fault_cr2;

/** The fault address a fault row set, as CR2 would have it. */
uintptr_t arch_fault_address(void)
{
    return fault_cr2;
}

/** 0: no fault here is one of the user accesses', so none has a fixup. */
int arch_user_fixup(isr_params_t *p)
{
    (void)p;
    return 0;
}

/** 0: the host has no translation root. */
uintptr_t arch_space_root(void)
{
    return 0;
}

/* The reloads of the translation root and the changes of kernel mappings,
 * which the temporary mappings' rows count. */
static int space_loads;
static int kernel_changes;

/** Count a reload of the translation root. */
void arch_space_load(uintptr_t root)
{
    (void)root;
    space_loads++;
}

/* The flushes of user translations, one each, and the span of the last. */
static int shootdowns;
static uintptr_t shot_start, shot_end;

/** One processor: no other has a translation to drop. Counted. */
void smp_tlb_shootdown(const struct page_dir *dir, uintptr_t start, uintptr_t end)
{
    (void)dir;
    shootdowns++;
    shot_start = start;
    shot_end = end;
}

/** Count a change of kernel mappings. */
void smp_kernel_mapping_changed(void)
{
    kernel_changes++;
}

/** Count a change of kernel mappings, as `smp_kernel_mapping_changed`. */
void smp_kernel_flush(uintptr_t start, uintptr_t end)
{
    (void)start;
    (void)end;
    kernel_changes++;
}

/** Nothing: the test has no interrupt flag. */
void arch_irq_enable(void)
{}

/** Nothing: the test has no interrupt flag. */
void arch_irq_disable(void)
{}

/** Nothing: no tick asks for a switch. */
void sched_take_preempt(void)
{}

/** Nothing: the test has no address space that counts its resident pages. */
void mm_resident_add(const struct page_dir *dir, const long change[MM_RSS_KINDS])
{
    (void)dir;
    (void)change;
}

/** Nothing: the test keeps no reverse map. */
void rmap_init(size_t frames)
{
    (void)frames;
}

/** Nothing: the test keeps no reverse map. */
void rmap_add(struct page_dir *dir, uintptr_t va, uintptr_t phys, int list)
{
    (void)dir;
    (void)va;
    (void)phys;
    (void)list;
}

/** Nothing: the test keeps no reverse map. */
void rmap_add_run(struct page_dir *dir, const struct rmap_new *m, uint32_t n)
{
    (void)dir;
    (void)m;
    (void)n;
}

/** Nothing: the test keeps no reverse map. */
void rmap_remove(struct page_dir *dir, uintptr_t va, uintptr_t phys)
{
    (void)dir;
    (void)va;
    (void)phys;
}

/** Nothing: the test keeps no reverse map. */
void rmap_remove_run(struct page_dir *dir, const struct rmap_old *m, uint32_t n)
{
    (void)dir;
    (void)m;
    (void)n;
}

/** Nothing: the test keeps no reverse map. */
void rmap_move(struct page_dir *dir, uintptr_t from, uintptr_t to, uintptr_t phys)
{
    (void)dir;
    (void)from;
    (void)to;
    (void)phys;
}

/** Nothing: the test keeps no page lists. */
void lru_init(size_t frames)
{
    (void)frames;
}

/** Nothing: the test keeps no page lists. */
void lru_make_anon(uintptr_t phys)
{
    (void)phys;
}

void lru_freed(uintptr_t phys)
{
    (void)phys;
}

/** Nothing: the test keeps no swap entries. */
void mm_swap_add(const struct page_dir *dir, long change)
{
    (void)dir;
    (void)change;
}

/** The swap entries of `mm`: none. */
unsigned long mm_swapents(const struct mm *mm)
{
    (void)mm;
    return 0;
}

/** No file of the test is in memory: its pages count as file pages. */
int filemap_in_memory(const struct vm_file *f)
{
    (void)f;
    return 0;
}

/* The drops of one page's translation, and the last page dropped. */
static int page_drops;
static uintptr_t page_dropped;

/** Count the drop of `va`'s translation. */
void arch_tlb_flush_page(uintptr_t va)
{
    page_drops++;
    page_dropped = va;
}

/* Whether the model's interrupts are off, which `kirq_save` turns off. */
static uint32_t irqs_off;

/** Turn the model's interrupts off; whether they were. */
uint32_t kirq_save(void)
{
    uint32_t was = irqs_off;

    irqs_off = 1;
    return was;
}

/** Put the model's interrupts back as `flags`, from `kirq_save`, says. */
void kirq_restore(uint32_t flags)
{
    irqs_off = flags;
}

/** Whether the model's interrupts are on. */
int kirq_enabled(void)
{
    return !irqs_off;
}

/* ---- the rows ---- */

static page_dir_t test_dir;

/* The table index of a kernel virtual address. */
#define TABLE_OF(va) ((uint32_t)(va) / PAGE_SIZE / 1024u)

/** Drop the table at `index`, if the directory has one, so that a row can
 * ask whether a window made it again. */
static void drop_table(uint32_t index)
{
    free(test_dir.logical_page_tables[index]);
    test_dir.logical_page_tables[index] = 0;
    test_dir.phys_page_tables[index] = 0;
}

/**
 * The MMIO region: a page mapped at its start, and three regions refused
 * with the next free page where it was. The region's tables exist, as the
 * kernel's gigabyte has all of its tables from boot.
 */
static void mmio_rows(void)
{
    uint32_t t;
    uintptr_t va, next;

    for (t = TABLE_OF(KVA_MMIO); t < TABLE_OF(KVA_MMIO + KVA_MMIO_SIZE); t++) {
        test_dir.logical_page_tables[t] = calloc(1, PAGE_SIZE);
    }

    va = map_mmio(0xFEC00000u, 0x400u);
    check(va == KVA_MMIO &&
              test_dir.logical_page_tables[TABLE_OF(KVA_MMIO)]->pages[0] == (0xFEC00000u | 0x1Bu),
          "a register page is mapped at the MMIO region's start, uncached");

    next = KVA_MMIO + PAGE_SIZE;
    refusals_noted = 0;
    va = map_mmio(0x0u, 0xFFFFF001u);
    check(va == 0 && refusals_noted == 1,
          "a span from the first page into the last, whose rounding would wrap, is refused");
    va = map_mmio(0x800u, 0xFFFFF7FFu);
    check(va == 0 && refusals_noted == 2,
          "a span ending on the last byte of the address space is refused");
    va = map_mmio(0xFFFFF000u, 0x2000u);
    check(va == 0 && refusals_noted == 3, "a region that wraps is refused");
    check(test_dir.logical_page_tables[TABLE_OF(KVA_MMIO)]->pages[1] == 0,
          "a refused region maps nothing");

    va = map_mmio(0xFED00010u, 0x20u);
    check(va == next + 0x10u,
          "the next region takes the page after the first, at its offset in the page");
    mmio_unmap(KVA_MMIO, 0x400u);
    check(test_dir.logical_page_tables[TABLE_OF(KVA_MMIO)]->pages[0] == 0 &&
              map_mmio(0xFEE00000u, 0x10u) == KVA_MMIO,
          "an unmapped page is cleared, and the next region takes it again");
}

/** The regions that the boot sizes, each case from the last one's. */
static void layout_rows(void)
{
    mmu_layout(0, 0);
    check(KVA_MODULES == KVA_MMIO && KVA_HEAP_SIZE == 888u << 20 && KVA_PCWIN_SIZE == 0,
          "with no module the heap has every address below the MMIO region");
    mmu_layout((47u << 20) + PAGE_SIZE, 0);
    check(KVA_MODULES == KVA_MMIO - (48u << 20) && KVA_HEAP_SIZE == 840u << 20,
          "a module takes whole page tables' spans below the MMIO region");
    mmu_layout(65u << 20, 0);
    check(KVA_MODULES == KVA_MMIO - KVA_MODULES_SIZE,
          "modules past the region's most take that much, for the boot to refuse");
    mmu_layout(4u << 20, 1);
    check(KVA_PCWIN_SIZE == 64u << 20 && KVA_MODULES + (4u << 20) == KVA_PCWIN &&
              KVA_PCWIN + KVA_PCWIN_SIZE == KVA_MMIO && KVA_HEAP_SIZE == 820u << 20,
          "and the page-cache window lies between the modules and the MMIO region");
    mmu_layout(0, 0);
}

/**
 * The windows: tables made below the top, none for a window past it, one
 * for a window that ends at the top and one for a window at address 0.
 */
static void window_rows(void)
{
    uint32_t t;

    for (t = 0; t < 1024; t++) {
        drop_table(t);
    }

    tables_given = 0;
    check(premap_kernel_window(0xC0000000u, 0x800000u) == 0 && tables_given == 2 &&
              test_dir.logical_page_tables[768] != 0 && test_dir.logical_page_tables[769] != 0 &&
              (test_dir.phys_page_tables[768] & 0x3u) == 0x3u,
          "a window below the top of the address space gets its two tables");

    tables_given = 0;
    check(premap_kernel_window(0xC0000000u, 0x800000u) == 0 && tables_given == 0,
          "a window whose tables exist takes no table");

    tables_given = 0;
    check(premap_kernel_window(0xFFC00000u, 0x800000u) == -1 && tables_given == 0 &&
              test_dir.logical_page_tables[1023] == 0 && test_dir.logical_page_tables[0] == 0,
          "a window that runs past the top of the address space is refused and makes no table");

    tables_given = 0;
    check(premap_kernel_window(0xFFC00000u, 0x400000u) == 0 && tables_given == 1 &&
              test_dir.logical_page_tables[1023] != 0 && test_dir.logical_page_tables[0] == 0,
          "a window that ends exactly at the top of the address space gets its table");

    tables_given = 0;
    check(premap_kernel_window(0x0u, 0x400000u) == 0 && tables_given == 1 &&
              test_dir.logical_page_tables[0] != 0,
          "a window that starts at address zero gets its table");

    for (t = 0; t < 1024; t++) {
        drop_table(t);
    }
}

/* The entry of temporary slot `slot`. */
#define TEMP_PTE(slot) (test_dir.logical_page_tables[TABLE_OF(KVA_TEMP)]->pages[slot])

static int temp_unlocked(void);

/**
 * A processor's own slot (`kmap_cpu`), called while every slot of the pools
 * is held: the slot past the pools of the processor's number, mapped at the
 * frame's offset with interrupts off and its translation dropped on that
 * processor alone, and unmapped with interrupts as they were and the
 * translation dropped again; no pool's bits change.
 */
static void temp_own_rows(void)
{
    uint32_t flags, slots0 = _temp_slots[0], stale0 = _temp_stale[0];
    uint8_t *va;

    host_cpu = 5;
    page_drops = 0;
    irqs_off = 0;
    va = kmap_cpu(0x5000123u, &flags);
    check(va == (uint8_t *)KVA_TEMP + (TEMP_POOL_SLOTS + 5u) * PAGE_SIZE + 0x123 &&
              TEMP_PTE(TEMP_POOL_SLOTS + 5u) == (0x5000000u | 0x3u) && irqs_off &&
              page_drops == 1 && page_dropped == ((uintptr_t)va & ~(uintptr_t)0xFFFu),
          "a processor's own slot maps a frame with every pool slot held, interrupts off");
    kunmap_cpu(va, flags);
    check(TEMP_PTE(TEMP_POOL_SLOTS + 5u) == 0 && !irqs_off && page_drops == 2 &&
              _temp_slots[0] == slots0 && _temp_stale[0] == stale0 && temp_unlocked(),
          "and goes with interrupts as they were, touching no pool");
    host_cpu = 0;
}

/**
 * The temporary mappings: a released slot stays mapped and is not given
 * again before a sweep, which comes only when no slot is free and unmaps
 * every released slot with one change of kernel mappings; a held slot
 * survives the sweeps; and with every slot held a mapping is refused.
 */
static void temp_rows(void)
{
    static uint8_t *held[TEMP_POOL_SLOTS];
    uint8_t *va;
    uint32_t i, mapped;
    int wrong = 0;

    test_dir.logical_page_tables[TABLE_OF(KVA_TEMP)] = calloc(1, PAGE_SIZE);
    space_loads = 0;
    kernel_changes = 0;

    va = kmap_temp(0x5000123u);
    check(va == (uint8_t *)KVA_TEMP + 0x123 && TEMP_PTE(0) == (0x5000000u | 0x3u),
          "a frame is mapped at the first temporary slot, at its offset in the page");
    kunmap_temp(va);
    check(TEMP_PTE(0) == (0x5000000u | 0x3u) && kernel_changes == 0,
          "a released temporary slot stays mapped and changes no kernel mapping");

    for (i = 1; i < TEMP_POOL_SLOTS; i++) {
        va = kmap_temp(0x6000000u + i * PAGE_SIZE);
        wrong |= va != (uint8_t *)KVA_TEMP + i * PAGE_SIZE;
        kunmap_temp(va);
    }
    check(!wrong && kernel_changes == 0 && space_loads == 0,
          "960 temporary mappings take the pools' 960 slots in turn with no change of kernel "
          "mappings");

    held[0] = kmap_temp(0x7000000u);
    for (i = 1, mapped = 0; i < TEMP_POOL_SLOTS; i++) {
        mapped += TEMP_PTE(i) != 0;
    }
    check(held[0] == (uint8_t *)KVA_TEMP && mapped == 0 && kernel_changes == 1 && space_loads == 1,
          "with no slot free, a mapping sweeps every released slot with one change of kernel "
          "mappings and takes the first");

    kernel_changes = 0;
    for (i = 0; i < 2 * TEMP_POOL_SLOTS; i++) {
        va = kmap_temp(0x8000000u);
        wrong |= va == held[0];
        kunmap_temp(va);
    }
    check(!wrong && TEMP_PTE(0) == (0x7000000u | 0x3u) && kernel_changes == 2,
          "a held temporary slot is not given again and survives two sweeps");

    for (i = 1; i < TEMP_POOL_SLOTS; i++) {
        held[i] = kmap_temp(0x9000000u);
        wrong |= held[i] == 0;
    }
    check(!wrong && kmap_temp(0xA000000u) == 0,
          "with every temporary slot held, a mapping is refused");
    temp_own_rows();
    for (i = 0; i < TEMP_POOL_SLOTS; i++) {
        kunmap_temp(held[i]);
    }
}

/** Whether a slot of the mapping at `va` is one that `kmap_hold` leaves to
 * `kmap_temp`, the last of each four. */
static int temp_is_left(const uint8_t *va)
{
    return ((uint32_t)((uintptr_t)va - KVA_TEMP) / PAGE_SIZE) % 4u == 3u;
}

/**
 * The slots of a holder that may sleep: three of four, after which `kmap_hold`
 * is refused without a sweep and `kmap_temp` still has the rest, and one given
 * back is swept for the next. Begins and ends with every slot free.
 */
static void temp_hold_rows(void)
{
    static uint8_t *held[TEMP_POOL_SLOTS / 4 * 3];
    uint8_t *va;
    uint32_t i;
    int wrong = 0;

    for (i = 0; i < TEMP_POOL_SLOTS / 4 * 3; i++) {
        held[i] = kmap_hold(0x9000000u);
        wrong |= held[i] == 0 || temp_is_left(held[i]);
    }
    check(!wrong, "720 holders that may sleep have a temporary slot, none of them a fourth one");
    va = kmap_temp(0xA000000u);
    check(va != 0 && temp_is_left(va), "a copy has a slot while they hold theirs");
    kunmap_temp(va);
    kernel_changes = 0;
    check(kmap_hold(0xA000000u) == 0 && kernel_changes == 0,
          "one holder more is refused, and sweeps no slot that it could not have");
    for (i = 0; i < 2 * TEMP_POOL_SLOTS; i++) {
        va = kmap_temp(0xA000000u);
        wrong |= va == 0 || !temp_is_left(va);
        kunmap_temp(va);
    }
    check(!wrong, "and copies go on, each with a slot");
    kunmap_temp(held[5]);
    check(kmap_hold(0xB000000u) == held[5], "a slot given back is the next holder's");
    for (i = 0; i < TEMP_POOL_SLOTS / 4 * 3; i++) {
        kunmap_temp(held[i]);
    }
}

/** Unmap every temporary slot and mark each free. */
static void temp_clear(void)
{
    uint32_t i;

    for (i = 0; i < KVA_TEMP_SLOTS; i++) {
        TEMP_PTE(i) = 0;
    }
    k_memset(_temp_slots, 0, sizeof _temp_slots);
    k_memset(_temp_stale, 0, sizeof _temp_stale);
}

/** Whether no pool's lock is held. */
static int temp_unlocked(void)
{
    uint32_t p;

    for (p = 0; p < TEMP_POOLS_MAX; p++) {
        if (_temp_pools[p].lock.locked) {
            return 0;
        }
    }
    return 1;
}

/** The kernel address of temporary slot `slot`. */
#define TEMP_VA(slot) ((uint8_t *)KVA_TEMP + (slot) * PAGE_SIZE)

/* The slots of the two halves of the pools, for the rows of two pools. */
#define TEMP_HALF (TEMP_POOL_SLOTS / 2)

/**
 * Two processors' pools: each maps from its own, drops its own translation
 * of the slot, and a release on the other processor goes to the owner's
 * pool, still mapped.
 */
static void temp_two_rows(void)
{
    uint8_t *a, *b;

    temp_clear();
    paging_temp_split(2);
    check(_temp_pool_count == 2 && _temp_pools[0].first == 0 && _temp_pools[0].end == TEMP_HALF &&
              _temp_pools[1].first == TEMP_HALF && _temp_pools[1].end == TEMP_POOL_SLOTS,
          "two processors' pools are the two halves of the slots");

    page_drops = 0;
    host_cpu = 0;
    a = kmap_temp(0x5000000u);
    check(page_drops == 1 && page_dropped == (uintptr_t)a,
          "a processor drops its own translation of the slot it maps");
    host_cpu = 1;
    b = kmap_temp(0x5001000u);
    check(a == TEMP_VA(0) && b == TEMP_VA(TEMP_HALF) && TEMP_PTE(0) == (0x5000000u | 0x3u) &&
              TEMP_PTE(TEMP_HALF) == (0x5001000u | 0x3u) && page_drops == 2 &&
              page_dropped == (uintptr_t)b && temp_unlocked(),
          "two processors mapping at once take the first slot of each one's own pool");

    kunmap_temp(a); /* on processor 1, the slot of processor 0 */
    host_cpu = 0;
    kunmap_temp(b);
    check((_temp_stale[0] & 1u) && (_temp_stale[TEMP_HALF / 32] & 1u) && !(_temp_slots[0] & 1u) &&
              !(_temp_slots[TEMP_HALF / 32] & 1u) && TEMP_PTE(0) != 0 && temp_unlocked(),
          "a slot released on another processor goes back to its owner's pool, still mapped");
}

/**
 * Processor 1, after `temp_two_rows`, spends its pool, which it sweeps
 * alone, leaving processor 0's released slot mapped.
 */
static void temp_sweep_rows(void)
{
    uint8_t *va;
    uint32_t i, mapped;
    int wrong = 0;

    host_cpu = 1;
    kernel_changes = 0;
    space_loads = 0;
    for (i = 1; i < TEMP_HALF; i++) {
        va = kmap_temp(0x6000000u);
        wrong |= va != TEMP_VA(TEMP_HALF + i);
        kunmap_temp(va);
    }
    va = kmap_temp(0x7000000u);
    for (i = TEMP_HALF, mapped = 0; i < TEMP_POOL_SLOTS; i++) {
        mapped += TEMP_PTE(i) != 0;
    }
    check(!wrong && va == TEMP_VA(TEMP_HALF) && mapped == 1 && kernel_changes == 1 &&
              space_loads == 1 && TEMP_PTE(0) == (0x5000000u | 0x3u) && temp_unlocked(),
          "a processor that has spent its pool sweeps that pool alone, with one change of kernel "
          "mappings, and the other pool's released slot stays mapped");
    kunmap_temp(va);
    host_cpu = 0;
}

/**
 * Processor 1, after `temp_sweep_rows`, holds its whole pool and borrows
 * from processor 0's, which is then not given the borrowed slot.
 */
static void temp_borrow_rows(void)
{
    static uint8_t *held[TEMP_HALF];
    uint8_t *a, *va;
    uint32_t i;
    int wrong = 0;

    host_cpu = 1;
    for (i = 0; i < TEMP_HALF; i++) {
        held[i] = kmap_temp(0x8000000u);
        wrong |= held[i] < TEMP_VA(TEMP_HALF);
    }
    page_drops = 0;
    va = kmap_temp(0x9000000u);
    host_cpu = 0;
    a = kmap_temp(0xA000000u);
    check(!wrong && va == TEMP_VA(1) && TEMP_PTE(1) == (0x9000000u | 0x3u) && a == TEMP_VA(2) &&
              page_drops == 2 && temp_unlocked(),
          "a processor whose pool is all held borrows a free slot of another's, which the owner "
          "is then not given");
    kunmap_temp(a);
    kunmap_temp(va);
    for (i = 0; i < TEMP_HALF; i++) {
        kunmap_temp(held[i]);
    }
}

/** One processor holds every slot of both pools, and is refused one more. */
static void temp_all_rows(void)
{
    static uint8_t *held[TEMP_POOL_SLOTS];
    uint32_t i;
    int wrong = 0, unlocked = 1;

    host_cpu = 0;
    for (i = 0; i < TEMP_POOL_SLOTS; i++) {
        held[i] = kmap_temp(0xB000000u);
        wrong |= held[i] == 0;
        unlocked &= temp_unlocked();
    }
    for (i = 0; i < TEMP_POOL_SLOTS / 32; i++) {
        wrong |= _temp_slots[i] != 0xFFFFFFFFu;
    }
    check(!wrong && unlocked && kmap_temp(0xC000000u) == 0 && temp_unlocked(),
          "one processor may hold every slot of both pools, and a mapping past them is refused");
    for (i = 0; i < TEMP_POOL_SLOTS; i++) {
        kunmap_temp(held[i]);
    }
}

/** The split for three processors and for 64, in whole words. */
static void temp_split_rows(void)
{
    uint8_t *va;

    paging_temp_split(3);
    check(_temp_pool_count == 3 && _temp_pool_size == 320 && _temp_pools[1].first == 320 &&
              _temp_pools[1].end == 640 && _temp_pools[2].first == 640 &&
              _temp_pools[2].end == TEMP_POOL_SLOTS &&
              temp_pool_of(TEMP_POOL_SLOTS - 1u) == &_temp_pools[2],
          "three processors' pools are whole words, and the last has the rest");

    temp_clear();
    paging_temp_split(64);
    host_cpu = 33;
    va = kmap_temp(0xD000000u);
    check(_temp_pool_count == 30 && _temp_pool_size == 32 && va == TEMP_VA(96) &&
              temp_pool_of(96) == &_temp_pools[3],
          "64 processors share 30 pools of a word each, processor 33 taking pool 3's slots");
    kunmap_temp(va);
    host_cpu = 0;
}

/** The slots split between processors, in order, each row from the state
 * the one before left. */
static void temp_cpu_rows(void)
{
    temp_two_rows();
    temp_sweep_rows();
    temp_borrow_rows();
    temp_all_rows();
    temp_split_rows();
}

/**
 * Drive the page fault handler in a forked child with a supervisor write
 * fault at `addr`, which must panic with a text containing `text`. `what` is
 * the row's text.
 */
static void fault_row(uint32_t addr, const char *text, const char *what)
{
    isr_params_t params;
    int pid = fork();
    int status = 0;

    if (pid == 0) {
        k_memset(&params, 0, sizeof(params));
        params.vector = 14;
        params.error_code = 0x2; /* a write, from supervisor mode */
        params.cs = 0x08;
        fault_cr2 = addr;
        expect_panic = text;
        _page_fault_handler(&params);
        _exit(44);
    }
    check(pid > 0 && waitpid(pid, &status, 0) == pid, "the fault's child ran");
    check((status & 0x7f) == 0 && ((status >> 8) & 0xff) == 42, what);
}

/**
 * A supervisor fault in the guard page below the running thread's kernel
 * stack panics as that stack's overrun; one at the stack's lowest byte,
 * just above the guard, panics as any other kernel fault does.
 */
static void fault_rows(void)
{
    fault_row(GUARD_PAGE + PAGE_SIZE - 4, "a kernel stack ran out",
              "a supervisor fault in the guard page below the running thread's kernel stack "
              "panics as that stack's overrun");
    fault_row(GUARD_PAGE + PAGE_SIZE, "page fault while in kernel mode",
              "a supervisor fault at the stack's lowest byte panics as any kernel fault");
}

/**
 * Faults the handler recovers from note nothing for a panic's report, so
 * that a plain `k_panic` after them reports no exception: a supervisor
 * fault in the page-cache window that the fill serves, and a user write
 * that no region holds, which becomes SIGSEGV. The note was once written
 * before both.
 */
static void recovered_rows(void)
{
    static process_t proc;
    static struct mm mm;
    static struct k_sigaction acts[KSIG_MAX + 1];
    process_t *was = cpu_table[0].current;
    isr_params_t params;

    cpu_table[0].current = &proc;
    k_memset(&params, 0, sizeof(params));
    params.vector = 14;
    params.error_code = 0x2; /* a write, from supervisor mode */
    params.cs = 0x08;
    fault_cr2 = PCWIN_BASE;
    window_bytes = PAGE_SIZE;
    window_fills = 1;
    notes = 0;
    _page_fault_handler(&params);
    check(notes == 0, "a page-cache window fault that the fill serves notes no fault, so a later "
                      "panic reports no exception");
    window_bytes = 0;
    window_fills = 0;

    proc.mm = &mm;
    proc.sigacts = acts;
    params.error_code = 0x6; /* a write, from user mode */
    params.cs = 0x1B;
    fault_cr2 = USER_ADDR_MIN + 0x1000u;
    notes = 0;
    segvs = 0;
    _page_fault_handler(&params);
    check(segvs == 1 && notes == 0, "a user fault that becomes SIGSEGV notes no fault, so a later "
                                    "panic reports no exception");
    proc.mm = 0;
    proc.sigacts = 0;
    cpu_table[0].current = was;
}

/**
 * What `cow_fault` answers for the entry it finds when another fault of the
 * same address space changed it after the caller's look, which found the
 * page present, read-only and copy-on-write: -1, to resolve again, for a
 * page made writable, one made absent and one whose table is gone, as
 * Linux's handle_pte_fault leaves an entry that is not the one it read; 0
 * for a present read-only page that is not copy-on-write. Each answer comes
 * before the frame is looked at, so the entries name frame 1.
 */
static void cow_race_rows(void)
{
    static struct mm mm;
    page_dir_t *dir = calloc(1, sizeof(*dir));
    page_table_t *table = calloc(1, sizeof(*table));
    uintptr_t addr = USER_ADDR_MIN + 0x3000u;
    uint32_t index = (uint32_t)addr / PAGE_SIZE / 1024u;
    pte_t *e = &table->pages[MMU_INDEX(addr)];

    dir->logical_page_tables[index] = table;
    mm.dir = dir;
    *e = (pte_t)PAGE_SIZE | PTE_P | PTE_U | PTE_W;
    check(cow_fault(&mm, addr + 0x10u) == -1,
          "a copy-on-write page another thread's fault made writable after this one found it "
          "read-only is resolved again, not refused");
    *e = 0;
    check(cow_fault(&mm, addr) == -1,
          "a copy-on-write page made absent after the look is resolved again, not refused");
    *e = (pte_t)PAGE_SIZE | PTE_P | PTE_U;
    check(cow_fault(&mm, addr) == 0,
          "a present read-only page that is not copy-on-write is refused");
    dir->logical_page_tables[index] = 0;
    check(cow_fault(&mm, addr) == -1,
          "a page whose table went after the look is resolved again, not refused");
    free(table);
    free(dir);
}

/* ---- a write-back's walk between a shared fault's mark and its entry ---- */

/* The page-table lock's hook, from mmap_lock_host.c. */
extern void (*host_ptl_hook)(struct mm *mm);

/* The file of the fault-race rows, its write-back list, the frame its page
 * has, the count of that frame's references in a table that ends with it,
 * and the marks its `mkwrite` made. */
static struct vm_file race_file;
static struct vm_spaces race_spaces;
#define RACE_FRAME 0x7000u
#define RACE_REFS  race_frames[RACE_FRAME / PAGE_SIZE]
static uint32_t race_frames[RACE_FRAME / PAGE_SIZE + 1];
static int race_marks;

/** The page of `race_file`: `RACE_FRAME`, in memory, so 0, with a reference
 * for the mapping, as filemap.c's share gives one. */
static int race_share(struct vm_file *f, uint32_t pgoff, uintptr_t *phys, uint32_t prot)
{
    (void)f;
    (void)pgoff;
    (void)prot;
    *phys = RACE_FRAME;
    frame_ref(RACE_FRAME);
    return 0;
}

/** A write-back's walk of the file's list over every page, as filemap.c's
 * pass makes it after the mark, run from the page-table lock's hook. */
static void race_walk(struct mm *mm)
{
    (void)mm;
    paging_wrprotect_spaces(&race_spaces, 0, 0xFFFFFFFFu);
}

/** Count the mark, when the fault keeps the page's frame by a reference
 * beside the file's own, and have the walk run before the fault's next take
 * of the page-table lock, which comes after the fault's look at its region
 * (`region_same`) and is the lock its recheck is made under. */
static int race_mkwrite(struct vm_file *f, uint32_t pgoff, uintptr_t phys)
{
    (void)f;
    (void)pgoff;
    race_marks += phys == RACE_FRAME && RACE_REFS == 2;
    host_ptl_hook = race_walk;
    return 0;
}

/**
 * A write-back's walk of the file's list (`paging_wrprotect_spaces`) that
 * runs after a shared store's fault had its file's `mkwrite` mark the page,
 * and after the fault found its region unchanged, but before the fault
 * takes the page-table lock for its entry: the fault added its space to the
 * list before the mark, so the walk moves the space's count of zaps and the
 * fault makes no entry writable, as the mark it made is the one the
 * write-back cleared. A write fault of an absent page installs nothing
 * (`install_entry`), and one of a present read-only page leaves it
 * read-only (`shared_mkwrite`); each answers -1, so the store faults and
 * marks again. Without the space on the list, or without the recheck under
 * the lock, either would leave a writable entry whose stores no mark
 * records. Each fault holds the page's frame while it has the file mark it
 * and gives the reference back; a page whose frame has no room for one more
 * is not marked. A space that maps the file and never stored to it, on the
 * process list, is not walked; one on the list with no region of the file
 * leaves it. The real walk and the real fault paths.
 */
static void fault_race_rows(void)
{
    static process_t proc;
    static struct mm mm, reader, gone;
    static vma_t vma, other, read_vma;
    page_dir_t *dir = calloc(1, sizeof(*dir));
    page_table_t *table = calloc(1, sizeof(*table));
    page_dir_t *reader_dir = calloc(1, sizeof(*reader_dir));
    page_table_t *reader_table = calloc(1, sizeof(*reader_table));
    page_dir_t *gone_dir = calloc(1, sizeof(*gone_dir));
    uintptr_t addr = USER_ADDR_MIN + 0x400000u;
    pte_t *e = &table->pages[MMU_INDEX(addr)];
    pte_t *o = &table->pages[MMU_INDEX(addr + 8u * PAGE_SIZE)];
    pte_t *r = &reader_table->pages[MMU_INDEX(addr)];
    uint32_t *had = _frames;
    size_t number = _frames_number;
    int rc;

    _frames = race_frames;
    _frames_number = RACE_FRAME / PAGE_SIZE + 1u;
    RACE_REFS = 1; /* the file's own */
    dir->logical_page_tables[(uint32_t)addr / PAGE_SIZE / 1024u] = table;
    mm.dir = dir;
    vma.start = addr;
    vma.end = addr + 4u * PAGE_SIZE;
    vma.prot = VM_PROT_READ | VM_PROT_WRITE;
    vma.type = VM_SHARED;
    vma.file = &race_file;
    other = vma;
    other.start = addr + 8u * PAGE_SIZE;
    other.end = other.start + PAGE_SIZE;
    other.pgoff = 8;
    vma.next = &other;
    mm.vm.first = &vma;
    mm.vm.last = &other;
    race_file.share = race_share;
    race_file.mkwrite = race_mkwrite;
    race_file.wb_spaces = &race_spaces;
    race_vma = &vma;
    race_space = &mm.vm;
    reader_dir->logical_page_tables[(uint32_t)addr / PAGE_SIZE / 1024u] = reader_table;
    reader.dir = reader_dir;
    read_vma = vma;
    read_vma.next = 0;
    reader.vm.first = &read_vma;
    reader.vm.last = &read_vma;
    *r = (pte_t)RACE_FRAME | PTE_P | PTE_U;
    proc.mm = &reader;
    proc_list = &proc;

    mmap_read_lock(&mm);
    race_marks = 0;
    rc = shared_fault(&mm, &vma, addr, 1);
    check(race_spaces.count == 1 && race_spaces.mm[0] == &mm,
          "a store's fault adds its space to the file's write-back list before its mark");
    check(rc == -1 && race_marks == 1 && *e == 0 && mm.zaps == 1 && !host_ptl_hook,
          "a store's fault of an absent page that a write-back's walk passes between its mark "
          "and its entry installs nothing and resolves again");
    *e = (pte_t)RACE_FRAME | PTE_P | PTE_U;
    rc = shared_mkwrite(&mm, &vma, addr);
    check(rc == -1 && race_marks == 2 && *e == ((pte_t)RACE_FRAME | PTE_P | PTE_U) &&
              mm.zaps == 2 && !host_ptl_hook,
          "a store's fault of a read-only page that a write-back's walk passes between its "
          "mark and its entry leaves it read-only and resolves again");
    check(RACE_REFS == 1, "and each of the two gives back the reference it held the page by");
    RACE_REFS = FRAME_REF_MAX - 1u;
    check(shared_mkwrite(&mm, &vma, addr) == 0 && race_marks == 2 &&
              RACE_REFS == FRAME_REF_MAX - 1u && *e == ((pte_t)RACE_FRAME | PTE_P | PTE_U),
          "a page whose frame has no room for one more reference is not marked, and stays "
          "read-only");
    RACE_REFS = 1;
    *e = (pte_t)RACE_FRAME | PTE_P | PTE_U | PTE_W;
    *o = (pte_t)RACE_FRAME | PTE_P | PTE_U | PTE_W;
    shootdowns = 0;
    paging_wrprotect_spaces(&race_spaces, 0, 0xFFFFFFFFu);
    check(*e == ((pte_t)RACE_FRAME | PTE_P | PTE_U) && *o == ((pte_t)RACE_FRAME | PTE_P | PTE_U) &&
              mm.zaps == 3 && mm.changing == 0 && mm.changes == 3,
          "the walk takes write access from both regions' entries, the space under way once");
    check(shootdowns == 1 && shot_start == addr && shot_end == addr + 9u * PAGE_SIZE,
          "with one flush for the space, over the span of the pages it changed");
    check(reader.zaps == 0 && reader.changes == 0 && *r == ((pte_t)RACE_FRAME | PTE_P | PTE_U),
          "and leaves alone a space that maps the file but never stored to it");
    gone.dir = gone_dir;
    check(spaces_join(&gone, &race_file, NULL) == 0 && race_spaces.count == 2,
          "a second space joins the list");
    paging_wrprotect_spaces(&race_spaces, 0, 0xFFFFFFFFu);
    check(race_spaces.count == 1 && race_spaces.mm[0] == &mm && gone.zaps == 1 && mm.zaps == 4,
          "a space on the list with no region of the file leaves it at the next walk, which "
          "moves its count, so that a store's fault that met it on the list joins again");
    mmap_unlock(&mm);

    paging_spaces_free(&race_spaces);
    proc_list = 0;
    race_vma = 0;
    race_space = 0;
    _frames = had;
    _frames_number = number;
    free(gone_dir);
    free(reader_table);
    free(reader_dir);
    free(table);
    free(dir);
}

/* The model's swap cache (swap_none.c). */
extern swap_slot_t host_swap_slot;
extern uintptr_t host_swap_frame;
extern int (*host_swap_get)(swap_slot_t s, uintptr_t *phys);

/** The cache's frame for the row's slot, with a reference for the fault. */
static int slot_frame_get(swap_slot_t s, uintptr_t *phys)
{
    (void)s;
    frame_ref(host_swap_frame);
    *phys = host_swap_frame;
    return 1;
}

/** Another processor's turn before the fault takes the page-table lock: the
 * slot is freed and taken for the page of the frame below. */
static void slot_taken_again(struct mm *mm)
{
    (void)mm;
    host_ptl_hook = NULL;
    host_swap_frame = RACE_FRAME - PAGE_SIZE;
}

/**
 * A swap entry's fault whose slot is given to another page while the fault
 * holds the frame it found: the entry reads the same, and the fault maps
 * nothing, gives the frame back without the anonymous mark and resolves
 * again. With the cache's frame unchanged it maps the frame. Before it, what
 * the page's entry tells mincore at each stage (`paging_user_incore`).
 */
static void slot_again_rows(void)
{
    static struct mm mm;
    static vma_t vma;
    static uint32_t marks[RACE_FRAME / PAGE_SIZE / 32u + 1u];
    page_dir_t *dir = calloc(1, sizeof(*dir));
    page_table_t *table = calloc(1, sizeof(*table));
    uintptr_t addr = USER_ADDR_MIN + 0x400000u;
    pte_t *e = &table->pages[MMU_INDEX(addr)];
    pte_t entry = swap_pte(1);
    uint32_t *had = _frames, *had_marks = _frame_anon;
    size_t number = _frames_number;

    _frames = race_frames;
    _frames_number = RACE_FRAME / PAGE_SIZE + 1u;
    _frame_anon = marks;
    dir->logical_page_tables[(uint32_t)addr / PAGE_SIZE / 1024u] = table;
    mm.dir = dir;
    vma.start = addr;
    vma.end = addr + PAGE_SIZE;
    vma.prot = VM_PROT_READ | VM_PROT_WRITE;
    mm.vm.first = mm.vm.last = &vma;
    race_vma = &vma;
    race_space = &mm.vm;
    host_swap_slot = 1;
    host_swap_get = slot_frame_get;
    mmap_read_lock(&mm);

    *e = 0;
    check(paging_user_incore(dir, addr) == -1, "a page never touched has no entry for mincore");
    *e = entry;
    check(paging_user_incore(dir, addr) == 0, "one in swap alone is not in memory");
    host_swap_frame = RACE_FRAME;
    check(paging_user_incore(dir, addr) == 1, "and one the swap cache has is");
    *e = RACE_FRAME | PTE_NONE;
    check(paging_user_incore(dir, addr) == 1, "as is one mapped with no access");

    RACE_REFS = 1;
    race_frames[RACE_FRAME / PAGE_SIZE - 1u] = 1;
    host_ptl_hook = slot_taken_again;
    *e = entry;
    check(swap_fault(&mm, &vma, addr, 0, entry) == -1 && *e == entry && !host_ptl_hook,
          "a swap entry whose slot was given to another page meanwhile maps no frame");
    check(RACE_REFS == 1 && !frame_is_anon(RACE_FRAME),
          "and the frame the fault held is given back as it was");
    host_swap_frame = RACE_FRAME;
    *e = entry;
    check(swap_fault(&mm, &vma, addr, 0, entry) == 1 && PTE_ADDR(*e) == RACE_FRAME &&
              frame_is_anon(RACE_FRAME),
          "a swap entry whose slot has its frame still maps it");

    mmap_unlock(&mm);
    host_swap_slot = 0;
    host_swap_get = NULL;
    host_swap_frame = 0;
    race_vma = 0;
    race_space = 0;
    _frames = had;
    _frames_number = number;
    _frame_anon = had_marks;
    k_memset(race_frames, 0, sizeof(race_frames));
    free(table);
    free(dir);
}

/**
 * A file's page whose references reach a pin's worth reads as one mapping
 * with a pin (`frame_maps`). A private entry of it is never stored into in
 * place all the same: with no frame to be had for a copy, `cow_fault` and
 * `page_private` refuse and leave the entry and the count as they were, and
 * mprotect gives the entry its copy-on-write mark and no write access. An
 * anonymous page with one mapping and a pin is written where it stands.
 */
static void lent_page_rows(void)
{
    static struct mm mm;
    static vma_t vma;
    static struct vm_file file;
    static uint32_t marks[RACE_FRAME / PAGE_SIZE / 32u + 1u];
    page_dir_t *dir = calloc(1, sizeof(*dir));
    page_table_t *table = calloc(1, sizeof(*table));
    uintptr_t addr = USER_ADDR_MIN + 0x400000u;
    pte_t *e = &table->pages[MMU_INDEX(addr)];
    pte_t lent = (pte_t)RACE_FRAME | PTE_P | PTE_U;
    uint32_t *had = _frames, *had_marks = _frame_anon;
    size_t number = _frames_number, i;
    struct flush_batch b;

    for (i = 0; i < RACE_FRAME / PAGE_SIZE; i++) {
        race_frames[i] = 1; /* no frame is free */
    }
    _frames = race_frames;
    _frames_number = RACE_FRAME / PAGE_SIZE + 1u;
    _frame_anon = marks;
    dir->logical_page_tables[(uint32_t)addr / PAGE_SIZE / 1024u] = table;
    mm.dir = dir;
    file.share = race_share;
    vma.start = addr;
    vma.end = addr + PAGE_SIZE;
    vma.prot = VM_PROT_READ | VM_PROT_WRITE;
    vma.type = VM_FILE;
    vma.file = &file;
    mm.vm.first = mm.vm.last = &vma;
    race_vma = &vma;
    race_space = &mm.vm;
    mmap_read_lock(&mm);

    RACE_REFS = FRAME_PIN_BIAS + 1u;
    *e = lent | PTE_COW;
    check(cow_fault(&mm, addr) == 0 && *e == (lent | PTE_COW) && RACE_REFS == FRAME_PIN_BIAS + 1u,
          "a store to a file's page with a pin's worth of mappings is given no write access to it");
    *e = lent;
    check(page_private(&mm, addr, 0) == -ENOMEM && *e == lent && RACE_REFS == FRAME_PIN_BIAS + 1u,
          "and the kernel's own store to it is given no frame");
    batch_start(&b, dir);
    protect_page(&b, e, addr, vma.prot);
    check((*e & (PTE_W | PTE_COW)) == PTE_COW, "and mprotect leaves it to a store's copy");
    (void)anon_mark(RACE_FRAME / PAGE_SIZE, 1);
    *e = lent | PTE_COW;
    check(cow_fault(&mm, addr) == 1 && (*e & (PTE_W | PTE_COW)) == PTE_W &&
              PTE_ADDR(*e) == RACE_FRAME,
          "an anonymous page with one mapping and a pin is written where it stands");

    mmap_unlock(&mm);
    race_vma = 0;
    race_space = 0;
    _frames = had;
    _frames_number = number;
    _frame_anon = had_marks;
    k_memset(race_frames, 0, sizeof(race_frames));
    free(table);
    free(dir);
}

/* ---- a killable access whose fault lets the regions' lock go ---- */

/* What another thread does while the regions' lock is let go and while a
 * take of it waits (mmap_lock_host.c). */
extern struct mm *host_write_held;
extern int host_stuck;
extern void (*host_held_wait)(struct mm *mm);
extern int (*host_killed)(void);

/* The reader of the killed-access rows, its process, the space it reads,
 * the shares of its file, the SIGKILLs sent, and whether the share sends
 * SIGKILL itself rather than while the reader waits. */
static process_t kill_reader;
static struct tgroup kill_group;
static struct mm kill_mm;
static struct vm_file kill_file;
static int kill_shares, kills_sent, kill_in_share;

/** Send the reader SIGKILL, as another thread would. */
static void kill_post(struct mm *mm)
{
    (void)mm;
    kill_group.pending |= KSIG_BIT(SIGKILL);
    kills_sent++;
}

/** Whether the reader has SIGKILL pending. */
static int kill_pending(void)
{
    return (kill_group.pending & KSIG_BIT(SIGKILL)) != 0;
}

/** The page of `kill_file`, `RACE_FRAME`, given while the regions' lock is
 * let go: meanwhile another thread takes that lock to write and keeps it,
 * as its own mmap would, and sends the reader SIGKILL, here or while the
 * reader waits for the lock again. */
static int kill_share(struct vm_file *f, uint32_t pgoff, uintptr_t *phys, uint32_t prot)
{
    (void)f;
    (void)pgoff;
    (void)prot;
    kill_shares++;
    check(!mmap_held(&kill_mm, 0), "the fault lets the regions' lock go across the share");
    host_write_held = &kill_mm;
    if (kill_in_share) {
        kill_post(&kill_mm);
    } else {
        host_held_wait = kill_post;
    }
    *phys = RACE_FRAME;
    return 0;
}

/**
 * A /proc reader's `paging_access` with PAGING_ACCESS_KILLABLE of a page of
 * a shared file that is not present: the fault lets the regions' lock go
 * across the file's share, another thread takes it to write meanwhile, and
 * SIGKILL reaches the reader, once while it waits to take the lock again
 * and once before, which ends the access without the wait, as Linux's GUP
 * asks fatal_signal_pending and takes the lock with
 * mmap_read_lock_killable after a fault let it go. Either way the access
 * returns -EINTR with the lock not held, no take that would wait for ever
 * (`host_stuck`), no entry made, the file's references given back, and the
 * reader's marks of a killable access cleared.
 */
static void killed_access_rows(void)
{
    static vma_t vma;
    page_dir_t *dir = calloc(1, sizeof(*dir));
    page_table_t *table = calloc(1, sizeof(*table));
    uintptr_t addr = USER_ADDR_MIN + 0x800000u;
    pte_t *e = &table->pages[MMU_INDEX(addr)];
    process_t *was = cpu_table[0].current;
    char byte;
    int pass, rc;

    dir->logical_page_tables[(uint32_t)addr / PAGE_SIZE / 1024u] = table;
    kill_mm.dir = dir;
    vma.start = addr;
    vma.end = addr + PAGE_SIZE;
    vma.prot = VM_PROT_READ | VM_PROT_WRITE;
    vma.type = VM_SHARED;
    vma.file = &kill_file;
    kill_mm.vm.first = kill_mm.vm.last = &vma;
    kill_file.share = kill_share;
    race_vma = &vma;
    race_space = &kill_mm.vm;
    kill_reader.tg = &kill_group;
    kill_reader.mm = &kill_mm;
    cpu_table[0].current = &kill_reader;
    host_killed = kill_pending;
    for (pass = 0; pass < 2; pass++) {
        kill_in_share = pass;
        kill_shares = kills_sent = host_stuck = 0;
        kill_group.pending = 0;
        kill_file.refs = 1;
        rc = paging_access(&kill_mm, addr, &byte, 1, PAGING_ACCESS_KILLABLE);
        check(rc == -EINTR && kill_shares == 1 && kills_sent == 1,
              pass ? "a killable access sent SIGKILL across its fault's share returns EINTR"
                   : "a killable access whose take of the lock again SIGKILL ends returns EINTR");
        check(!mmap_held(&kill_mm, 0) && host_stuck == 0 && *e == 0 && kill_file.refs == 1,
              "with the lock not held, no wait for ever, no entry and the file given back");
        check(!kill_reader.access_mm && !kill_reader.access_killed,
              "and the reader's marks of a killable access cleared");
        host_write_held = NULL;
        host_held_wait = NULL;
    }
    host_killed = NULL;
    kill_group.pending = 0;
    cpu_table[0].current = was;
    race_vma = 0;
    race_space = 0;
    free(table);
    free(dir);
}

/**
 * A page that a call brings in while no frame is free: `paging_access` and
 * `vm_populate` tell want of memory from an address they may not reach, and
 * leave the mark by which the call waits and runs again, that of a page
 * (CALL_PAGE), or of a frame when the refusal marked nothing. An address of no
 * region is -EIO, whatever an earlier request was refused, and leaves that
 * one's marks. A populate ends at a pending SIGKILL.
 */
static void refused_page_rows(void)
{
    static process_t caller;
    static struct tgroup group;
    static struct mm mm;
    static vma_t vma;
    static uint32_t marks[RACE_FRAME / PAGE_SIZE / 32u + 1u];
    page_dir_t *dir = calloc(1, sizeof(*dir));
    page_table_t *table = calloc(1, sizeof(*table));
    uintptr_t addr = USER_ADDR_MIN + 0xC00000u, at = 0;
    uint32_t *had = _frames, *had_marks = _frame_anon;
    size_t number = _frames_number, i;
    process_t *was = cpu_table[0].current;
    char byte = 0;

    for (i = 0; i <= RACE_FRAME / PAGE_SIZE; i++) {
        race_frames[i] = 1; /* no frame is free */
    }
    _frames = race_frames;
    _frames_number = RACE_FRAME / PAGE_SIZE + 1u;
    _frame_anon = marks;
    dir->logical_page_tables[(uint32_t)addr / PAGE_SIZE / 1024u] = table;
    mm.dir = dir;
    vma.start = addr;
    vma.end = addr + 2u * PAGE_SIZE;
    vma.prot = VM_PROT_READ | VM_PROT_WRITE;
    vma.type = VM_ANON;
    mm.vm.first = mm.vm.last = &vma;
    race_vma = &vma;
    race_space = &mm.vm;
    caller.tg = &group;
    caller.mm = &mm;
    cpu_table[0].current = &caller;

    ran_out_mark = CALL_REFUSED;
    check(paging_access(&mm, addr, &byte, 1, 0) == -ENOMEM && caller.call_refused == CALL_PAGE,
          "an access whose page finds no frame is out of memory, and its call waits");
    ran_out_mark = 0;
    caller.call_refused = 0;
    check(paging_access(&mm, addr, &byte, 1, PAGING_ACCESS_WRITE) == -ENOMEM &&
              caller.call_refused == CALL_NO_FRAME,
          "so does that of one whose refusal marked nothing");
    caller.call_refused = CALL_REFUSED | ENOLCK << CALL_ERRNO_SHIFT;
    caller.heap_refused = 3;
    caller.frame_refused = 1;
    check(paging_access(&mm, vma.end, &byte, 1, 0) == -EIO &&
              caller.call_refused == (CALL_REFUSED | ENOLCK << CALL_ERRNO_SHIFT) &&
              caller.heap_refused == 3,
          "an address of no region is not, and the marks of an earlier refusal stay");
    ran_out_mark = CALL_REFUSED;
    check(vm_populate(addr, vma.end, &at) == -ENOMEM && at == addr &&
              caller.call_refused == CALL_PAGE,
          "a populate stops at the page that finds no frame, and says so");
    caller.call_refused = 0;
    check(vm_populate(vma.end, vma.end + PAGE_SIZE, &at) == 0 && at == vma.end + PAGE_SIZE &&
              caller.call_refused == 0,
          "and passes over what no region maps");
    group.pending = KSIG_BIT(SIGKILL);
    check(vm_populate(addr, vma.end, &at) == -EINTR && at == addr && caller.call_refused == 0,
          "and asks for no page once a SIGKILL is pending");
    group.pending = 0;

    ran_out_mark = 0;
    cpu_table[0].current = was;
    race_vma = 0;
    race_space = 0;
    _frames = had;
    _frames_number = number;
    _frame_anon = had_marks;
    k_memset(race_frames, 0, sizeof(race_frames));
    free(table);
    free(dir);
}

/** The protection keys are off in the host test, as on a processor without
 * them. */
int fpu_pkeys(void)
{
    return 0;
}

/** PKRU with the keys off. */
uint32_t fpu_pkru(void)
{
    return 0;
}

/** Count a give-way of a walk; one thread has no one to give way to. */
void sched_give_way(void)
{
    give_ways++;
}

/**
 * The give-ways of the walks that free an address space of 1,000 page
 * tables: `free_user_pages` gives way after each table, and
 * `free_page_directory` after each 512 tables it frees, once for the
 * 1,000.
 */
static void give_way_rows(void)
{
    const uint32_t user = HARD_MEMORY_LIMIT / MMU_TABLE_SPAN; /* the first table of user space */
    page_dir_t *dir = calloc(1, sizeof(*dir));
    uint32_t i;

    for (i = 0; i < 1000u; i++) {
        dir->logical_page_tables[i] = calloc(1, PAGE_SIZE);
    }
    give_ways = 0;
    free_user_pages(dir);
    check(give_ways == 1000u - user,
          "freeing the pages of 1,000 tables gives way after each of user "
          "space's");
    give_ways = 0;
    free_page_directory(dir);
    check(give_ways == 1u, "freeing 1,000 tables gives way once, after the 512th");
}

/** Run every row; 0 when each passes, 1 otherwise. */
int main(void)
{
    _kernel_dir = &test_dir;
    _curr_dir = &test_dir;
    _heap_ready = 1;

    mmio_rows();
    layout_rows();
    window_rows();
    temp_rows();
    temp_hold_rows();
    temp_cpu_rows();
    fault_rows();
    recovered_rows();
    cow_race_rows();
    fault_race_rows();
    slot_again_rows();
    lent_page_rows();
    killed_access_rows();
    refused_page_rows();
    give_way_rows();
    check(boot_carves == 0, "no row reached the boot allocator after the heap exists");

    if (fails) {
        printf("paging-hosttest: result: fail: %d rows\n", fails);
        return 1;
    }
    printf("paging-hosttest: result: pass\n");
    return 0;
}
