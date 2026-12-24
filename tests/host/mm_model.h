/**
 * A model of what mm/paging.c reaches outside itself, for the host tests
 * that include it whole: pin_hosttest.c, mmnotify_hosttest.c,
 * tlb_hosttest.c and rss_hosttest.c, each on i686's `cpu.h` and, with
 * RACH2_HOST_X86_64, on x86-64's, and thp64_hosttest.c.
 *
 * A user page directory is a run of leaf tables over a window of user
 * space, which is all `mmu_user_table` and `mmu_user_skip` are asked for;
 * on x86-64 each table has a directory entry that `mmu_user_huge_set` makes
 * a 2 MiB page over the table it keeps and `mmu_user_huge_clear` gives back,
 * as x86-64's mmu.c does, unless a row sets `model_no_keep`.
 * The kernel's tables are those of the MMIO region alone, made whole as the
 * boot makes them; on x86-64 each has a directory entry that
 * `mmu_kernel_large` replaces with a 2 MiB page and `mmu_kernel_unlarge`
 * puts back, as x86-64's mmu.c does. Memory is never short unless a test
 * defines MM_MODEL_PRESSURE and includes mm/pressure.c itself. Two address
 * spaces and their processes, A the running one, are set up by
 * `model_start` and freed by `model_end`.
 */

#include "arch/arch.h"
#include "lib/kstring.h"

/* The frames' contents, which the direct map reaches on x86-64 and the
 * temporary slots on i686: host memory, FRAMES pages from physical 0. */
static unsigned char *frame_mem;
static void *model_frame(uintptr_t phys);
#undef phys_to_virt
#define phys_to_virt(p) model_frame((uintptr_t)(p))
#ifndef RACH2_HOST_X86_64
static void *model_memset(void *p, int c, size_t n);
static void *model_memcpy(void *d, const void *s, size_t n);
#define k_memset model_memset
#define k_memcpy model_memcpy
#endif

#include "mm/paging.c"
#include "mm/thp.c"

#ifndef RACH2_HOST_X86_64
#undef k_memset
#undef k_memcpy
#endif

extern int printf(const char *format, ...);
extern void *calloc(unsigned long count, unsigned long size);
extern void *malloc(unsigned long n);
extern void free(void *p);
extern void exit(int status);

/* The test's name, which every line it prints starts with. */
static const char *model_name;
static int fails;

/** Count a failure and print `row` when `ok` is 0. */
static void check(int ok, const char *row)
{
    if (!ok) {
        printf("%s: fail: %s\n", model_name, row);
        fails++;
    }
}

/** `vm_resolve_in` as the fault handler calls it, with `mm`'s regions' lock
 * held to read once, which a file's or a device's fill lets go. */
static int resolve_held(struct mm *mm, uintptr_t addr, int write, uintptr_t as_limit)
{
    int rc;

    mmap_read_lock(mm);
    rc = vm_resolve_in(mm, addr, write, as_limit);
    mmap_unlock(mm);
    return rc;
}

/* ---- the user page directory: leaf tables over a window of user space ---- */

#define SPAN       ((uintptr_t)MMU_TABLE_ENTRIES * PAGE_SIZE)
#define WIN_BASE   (64 * SPAN) /* above USER_ADDR_MIN on both */
#define WIN_TABLES 4u

struct page_dir {
    pte_t *tables[WIN_TABLES];
    pte_t huge[WIN_TABLES]; /* the 2 MiB page over each table, 0 for none */
    long resident;          /* the pages `mm_resident_add` counted */
    long rss[MM_RSS_KINDS]; /* of them, those of each kind */
};

/** The leaf table of `dir` for `va`, made with `create`; NULL outside the
 * window. */
pte_t *mmu_user_table(page_dir_t *dir, uintptr_t va, int create)
{
    uintptr_t i;

    if (va < WIN_BASE || va >= WIN_BASE + WIN_TABLES * SPAN) {
        return NULL;
    }
    i = (va - WIN_BASE) / SPAN;
    if (!dir->tables[i] && create) {
        dir->tables[i] = calloc(MMU_TABLE_ENTRIES, sizeof(pte_t));
    }
    return dir->tables[i];
}

/** `va` when `dir` has its table; else the window's start below it, the
 * end of user space above it, and the start of the next table's span in
 * it, so that a walk of all of user space takes few steps. */
uintptr_t mmu_user_skip(page_dir_t *dir, uintptr_t va, uintptr_t end)
{
    (void)end;
    if (mmu_user_table(dir, va, 0)) {
        return va;
    }
    if (va < WIN_BASE) {
        return WIN_BASE;
    }
    if (va >= WIN_BASE + WIN_TABLES * SPAN) {
        return va < USER_ADDR_MAX ? USER_ADDR_MAX : va;
    }
    return (va & ~(SPAN - 1)) + SPAN;
}

#if MMU_HUGE
/* Set by a row whose directories keep no table, as one x86-64 made without
 * two consecutive frames: no entry becomes a 2 MiB page. */
static int model_no_keep;

/** The window's index of `va`, or -1 outside it. */
static int model_span(uintptr_t va)
{
    return va < WIN_BASE || va >= WIN_BASE + WIN_TABLES * SPAN ? -1 : (int)((va - WIN_BASE) / SPAN);
}

/** The 2 MiB page over `va`, or 0. */
pte_t mmu_user_huge(page_dir_t *dir, uintptr_t va)
{
    int i = model_span(va);

    return i < 0 ? 0 : dir->huge[i];
}

/** As x86-64's mmu.c: the entry must name a table. */
int mmu_user_huge_set(page_dir_t *dir, uintptr_t va, pte_t leaf)
{
    int i = model_span(va);

    if (i < 0 || model_no_keep || !dir->tables[i] || dir->huge[i]) {
        return -1;
    }
    dir->huge[i] = leaf | PTE_PS;
    return 0;
}

/** The page as it was, its table back. */
pte_t mmu_user_huge_clear(page_dir_t *dir, uintptr_t va)
{
    int i = model_span(va);
    pte_t was;

    if (i < 0) {
        return 0;
    }
    was = dir->huge[i];
    dir->huge[i] = 0;
    return was;
}

/** As x86-64's mmu.c, without the exchange. */
pte_t mmu_user_huge_change(page_dir_t *dir, uintptr_t va, pte_t clear, pte_t set)
{
    int i = model_span(va);

    if (i < 0 || !dir->huge[i]) {
        return 0;
    }
    dir->huge[i] = (dir->huge[i] & ~clear) | set;
    return dir->huge[i];
}

/** 1: the host is no AMD family 0x10 part. */
int mmu_huge_usable(void)
{
    return 1;
}

/** Whether the window keeps its tables, as x86-64's directories do. */
int mmu_user_keeps(page_dir_t *dir, uintptr_t va)
{
    (void)dir;
    return model_span(va) >= 0 && !model_no_keep;
}

#endif

/** 0: no row loads a directory. */
uintptr_t get_page_dir_phys(page_dir_t *dir)
{
    (void)dir;
    return 0;
}

/** Free the tables of `dir`. */
static void dir_free(page_dir_t *dir)
{
    uint32_t i;

    for (i = 0; i < WIN_TABLES; i++) {
        free(dir->tables[i]);
        dir->tables[i] = NULL;
        dir->huge[i] = 0;
    }
}

/* ---- the kernel's tables: the MMIO region's ---- */

#define MODEL_TABLES (KVA_MMIO_SIZE / MMU_TABLE_SPAN)
static pte_t *mmio_leaf[MODEL_TABLES];

#ifdef RACH2_HOST_X86_64
pte_t mmu_nx = PTE_NX;
/* The directory entry of each table: MODEL_TABLE while it names its leaf
 * table, a 2 MiB page's entry while `mmu_kernel_large` replaced it. */
#define MODEL_TABLE ((pte_t)0x5000 | PTE_P | PTE_W)
static pte_t mmio_pde[MODEL_TABLES];
/* Set when `mmu_kernel_large` found a leaf entry still present. */
static int large_over_entries;

/** 0: no row asks a kernel address's frame. */
phys_addr_t mmu_virt_to_phys(const volatile void *v)
{
    (void)v;
    return 0;
}

/** As x86-64's mmu.c: the entry must name a table, and both addresses
 * must be aligned to the span. */
int mmu_kernel_large(uintptr_t va, phys_addr_t phys, pte_t flags, pte_t *saved)
{
    uintptr_t i = (va - KVA_MMIO) / MMU_TABLE_SPAN;
    uint32_t n;

    if (va < KVA_MMIO || i >= MODEL_TABLES || mmio_pde[i] != MODEL_TABLE ||
        ((va | phys) & (MMU_TABLE_SPAN - 1)) != 0) {
        return -1;
    }
    for (n = 0; n < MMU_TABLE_ENTRIES; n++) {
        large_over_entries |= mmio_leaf[i][n] != 0;
    }
    *saved = mmio_pde[i];
    mmio_pde[i] = (pte_t)phys | PTE_PS | flags;
    return 0;
}

/** Put the entry back. */
void mmu_kernel_unlarge(uintptr_t va, pte_t saved)
{
    mmio_pde[(va - KVA_MMIO) / MMU_TABLE_SPAN] = saved;
}

/** The directory entry of the MMIO region's span at `va`. */
static pte_t model_pde(uintptr_t va)
{
    return mmio_pde[(va - KVA_MMIO) / MMU_TABLE_SPAN];
}
#endif

#ifndef RACH2_HOST_X86_64
/* The leaf table of i686's temporary slots, one table's span. */
static pte_t temp_table[KVA_TEMP_SLOTS];
#endif

/** The MMIO region's leaf table for `va`, none under a large page, as the
 * kernel's walk finds none there, or on i686 the temporary slots' table;
 * NULL elsewhere. */
pte_t *mmu_kernel_table(uintptr_t va)
{
    uintptr_t i;

#ifndef RACH2_HOST_X86_64
    if (va >= KVA_TEMP && va - KVA_TEMP < KVA_TEMP_SLOTS * PAGE_SIZE) {
        return temp_table;
    }
#endif
    if (va < KVA_MMIO || va - KVA_MMIO >= KVA_MMIO_SIZE) {
        return NULL;
    }
    i = (va - KVA_MMIO) / MMU_TABLE_SPAN;
#ifdef RACH2_HOST_X86_64
    if (mmio_pde[i] & PTE_PS) {
        return NULL;
    }
#endif
    return mmio_leaf[i];
}

/** The MMIO region's leaf entry for `va`, 0 where there is none. */
static pte_t model_kpte(uintptr_t va)
{
    pte_t *t = mmu_kernel_table(va);

    return t ? t[MMU_INDEX(va)] : 0;
}

/* ---- what paging.c reaches outside itself ---- */

struct percpu cpu_table[NR_CPUS];
uintptr_t mem_reserved_ptr;
process_t *proc_list;

/** Write-combining, as a machine with the page attribute table has it. */
pte_t arch_pte_wc(void)
{
    return PTE_WC;
}

/** Nothing: the rows need no frame map. */
void mmu_init(void)
{}

/** Nothing. */
void mmu_start(void)
{}

/** Nothing. */
void mmu_heap_ready(void)
{}

/** NULL: no row builds the frame table from a map. */
void *mmu_frame_table(struct frame_map *map, size_t bytes)
{
    (void)map;
    (void)bytes;
    return NULL;
}

/* The shootdowns and kernel flushes asked for, which a row may count; the
 * last shootdown's range; and a row's check, run at each shootdown. */
static uint32_t shootdowns, kernel_flushes;
static uintptr_t shot_start, shot_end;
static void (*shot_check)(const struct page_dir *dir, uintptr_t start, uintptr_t end);

/** One processor runs, so no copy waits for another's flush. */
int smp_cpu_count(void)
{
    return 1;
}

/** Count, keep the range and run the row's check: one processor, no TLB. */
void smp_tlb_shootdown(const struct page_dir *dir, uintptr_t start, uintptr_t end)
{
    shootdowns++;
    shot_start = start;
    shot_end = end;
    if (shot_check) {
        shot_check(dir, start, end);
    }
}

/** Count. */
void smp_kernel_mapping_changed(void)
{
    kernel_flushes++;
}

/** Count, as `smp_kernel_mapping_changed`. */
void smp_kernel_flush(uintptr_t start, uintptr_t end)
{
    (void)start;
    (void)end;
    kernel_flushes++;
}

/* Set by a row that calls as a caller without the big lock does, as munmap
 * and madvise do, and the depth of the code's own takes meanwhile. */
static int model_bkl_free, model_bkl_depth;

/** Whether the test holds the big lock: always, as the kernel under it,
 * unless a row reports it free and the code has not taken it. */
int bkl_held(void)
{
    return !model_bkl_free || model_bkl_depth > 0;
}

/** Take the big lock: counted while a row reports it free. */
void bkl_enter(void)
{
    if (model_bkl_free) {
        model_bkl_depth++;
    }
}

/** Give back a take of the big lock. */
void bkl_exit(void)
{
    if (model_bkl_free) {
        model_bkl_depth--;
    }
}

/** 0: no other processor waits for the big lock here. */
int bkl_pause(void)
{
    return 0;
}

/** Nothing: `bkl_pause` lets nothing go. */
void bkl_resume(int depth)
{
    (void)depth;
}

/** No hold of the big lock is measured here, so no scope is named. */
const char *bkl_mem_scope(int kind, const char *site)
{
    (void)kind;
    (void)site;
    return NULL;
}

/* Set by a row whose counts went below zero, as the debug kernel stops. */
static int model_rss_below;

/** Count `change` in the directory's own counts, which a row may read. */
void mm_resident_add(const struct page_dir *dir, const long change[MM_RSS_KINDS])
{
    struct page_dir *d = (struct page_dir *)dir;
    uint32_t k;

    for (k = 0; k < MM_RSS_KINDS; k++) {
        d->rss[k] += change[k];
        d->resident += change[k];
        model_rss_below |= d->rss[k] < 0;
    }
}

/** The total `mm_resident_add` kept in the directory of `mm`. */
unsigned long mm_resident(const struct mm *mm)
{
    return (unsigned long)mm->dir->resident;
}

/** The counts `mm_resident_add` kept in the directory of `mm`. */
void mm_rss_snapshot(struct mm *mm, unsigned long pages[MM_RSS_KINDS])
{
    uint32_t k;

    for (k = 0; k < MM_RSS_KINDS; k++) {
        pages[k] = (unsigned long)mm->dir->rss[k];
    }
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

/* The file a row counts as in memory, a tmpfs file's or a memfd's. */
static const struct vm_file *model_shmem;

/** Whether `f` is the row's file in memory. */
int filemap_in_memory(const struct vm_file *f)
{
    return f && f == model_shmem;
}

/** Nothing. */
void arch_tlb_flush_page(uintptr_t va)
{
    (void)va;
}

/** 0. */
uintptr_t arch_space_root(void)
{
    return 0;
}

/** Nothing. */
void arch_space_load(uintptr_t root)
{
    (void)root;
}

/** 0: no row takes a fault through the handler. */
uintptr_t arch_fault_address(void)
{
    return 0;
}

/** 0. */
uint32_t kirq_save(void)
{
    return 0;
}

/** Nothing. */
void kirq_restore(uint32_t flags)
{
    (void)flags;
}

/* The records klog was asked for, which a refusal row counts. */
static uint32_t logged;

/** Count, and print nothing. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
    logged++;
}

/** Print `str` and stop. */
void k_panic(const char *str)
{
    printf("%s: panic: %s\n", model_name, str);
    exit(1);
}

/** Nothing: no row takes a fault through the handler. */
void signal_force(int signo, const struct k_siginfo *info)
{
    (void)signo;
    (void)info;
}

/** 0. */
uint32_t pc_window_size(void)
{
    return 0;
}

/** 0. */
int pc_fault(uintptr_t fault_address, int write)
{
    (void)fault_address;
    (void)write;
    return 0;
}

/** -1: no address is a kernel stack's guard. */
int kstack_overrun_pid(uintptr_t addr)
{
    (void)addr;
    return -1;
}

/** 0. */
int kcmdline_has(const char *flag)
{
    (void)flag;
    return 0;
}

/** `most`. */
size_t kheap_size_for(uint64_t managed, uint64_t most)
{
    (void)managed;
    return (size_t)most;
}

/** Nothing. */
void kheap_init(size_t bytes)
{
    (void)bytes;
}

/** The host's malloc. */
void *kmalloc(size_t n)
{
    return malloc(n);
}

/** The host's calloc. */
void *kzalloc(size_t n)
{
    return calloc(1, n);
}

/** The host's free. */
void kfree(void *p)
{
    free(p);
}

/** NULL: no row takes pages from the heap. */
void *kalloc_pages(uint32_t count, uintptr_t *phys)
{
    (void)count;
    if (phys) {
        *phys = 0;
    }
    return NULL;
}

/** Nothing. */
void kfree_pages(void *p, uint32_t count)
{
    (void)p;
    (void)count;
}

/** 0. */
uintptr_t mem_reserve(size_t size, bool align)
{
    (void)size;
    (void)align;
    return 0;
}

/** NULL. */
void *mem_reserve_ptr(size_t size, bool align)
{
    (void)size;
    (void)align;
    return NULL;
}

/** Nothing. */
void mem_reserve_usable(const struct frame_map *map, size_t size)
{
    (void)map;
    (void)size;
}

/** Nothing. */
void register_isr_handler(uint8_t vector, isr_handler_t handler, const char *name)
{
    (void)vector;
    (void)handler;
    (void)name;
}

/** Nothing: the model has no big lock to leave out of an entry. */
void exception_unlock(uint8_t vector)
{
    (void)vector;
}

/** Nothing: the model's interrupt flag is `kirq_save`'s. */
void arch_irq_enable(void)
{}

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

/** A user's count of a space that has a user, which is nothing here. */
int mm_get_live(struct mm *mm)
{
    return mm->users != 0;
}

/* The calls to `sched_give_way`, which a row may read. */
static unsigned int model_give_ways;

/** No other thread to give way to: counted. */
void sched_give_way(void)
{
    model_give_ways++;
}

/** No other thread waits for the big lock in the model, and no background
 * reclaimer runs: nothing. */
void bkl_mem_break(void)
{}

/** No hold of the big lock is timed in the model, so no walk or scan stops
 * for one. */
uint32_t bkl_hold_us(void)
{
    return 0;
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

/** Nothing. */
void terminate_current_process(int32_t signo)
{
    (void)signo;
}

/** Nothing: the fault's note is for the panic's report, which no row reads. */
void k_panic_note_fault(const char *name, uintptr_t ip, long error)
{
    (void)name;
    (void)ip;
    (void)error;
}

/** Nothing, as `k_panic_note_fault`. */
void k_panic_note_address(uintptr_t address)
{
    (void)address;
}

/** No panic reads a process here. */
int k_panic_reading(void)
{
    return 0;
}

#ifdef MM_MODEL_PRESSURE
/** Nothing: the test looks at the free count itself. */
void bkl_timer_in(struct bkl_timer *t, uint32_t ticks)
{
    (void)t;
    (void)ticks;
}

/** Nothing: no timer of the test's runs. */
void bkl_timer_event(struct hrtimer *timer)
{
    (void)timer;
}

/** Nothing, as `bkl_timer_event`. */
void own_timer_event(struct hrtimer *timer)
{
    (void)timer;
}
#else
/* 0: no frame taken calls the watch. */
volatile uint32_t mem_watch_below;

/** Nothing: memory is never short. */
void mem_watch_low(void)
{}

/** Nothing: memory is never short. */
void mem_balance(void)
{}

/** 0: memory is never short. */
int mem_balance_due(void)
{
    return 0;
}

/** 0: memory is never short. */
int mem_short(void)
{
    return 0;
}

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

/** Nothing: no rule of a sustained stall runs here. */
void mem_frames_ran_out(void)
{}

/** 0: memory is never short, so no frame is refused and nothing waits. */
int mem_call_wait(void)
{
    return 0;
}

/** 0: no watermark, so the free count is never under it. */
size_t mem_wmark_min(void)
{
    return 0;
}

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

/** Nothing: memory is never short, so no shrinker is asked. */
void mem_shrinker_register(struct mem_shrinker *s)
{
    (void)s;
}

/** 0: no memory controller charges a frame. */
int mem_charge(uint32_t pages)
{
    (void)pages;
    return 0;
}

/** 0: no limit refuses a charge. */
int mem_charge_to(int id, uint32_t pages)
{
    (void)id;
    (void)pages;
    return 0;
}

/** Nothing: no frame has a charge to give back. */
void mem_uncharge(int id, uint32_t pages)
{
    (void)id;
    (void)pages;
}
#endif

/* ---- the frames, the address spaces and the processes ---- */

/* The frames the allocator counts, which a test may set first, the first
 * USER_FRAME0 of them kept back so that a frame a row names stays apart
 * from those faults take. */
#ifndef FRAMES
#define FRAMES 2048u
#endif
#define USER_FRAME0 64u

static struct mm mm_a, mm_b;
static page_dir_t dir_a, dir_b;
static struct cred proc_a_cred, proc_b_cred;
static process_t proc_a = {.cred = &proc_a_cred}, proc_b = {.cred = &proc_b_cred};
static struct k_sigaction acts[KSIG_MAX + 1];

/** The host address of the physical address `phys`, NULL past the frames. */
static void *model_frame(uintptr_t phys)
{
    return phys < (uintptr_t)FRAMES * PAGE_SIZE ? frame_mem + phys : NULL;
}

#ifndef RACH2_HOST_X86_64
/** The host address of `p`: of the frame its slot maps when it is one of
 * the temporary slots, else `p`. */
static void *model_host(const void *p)
{
    unsigned long long va = (unsigned long long)p; /* the host's width, not uintptr_t's */

    if (va >= KVA_TEMP && va - KVA_TEMP < KVA_TEMP_SLOTS * PAGE_SIZE) {
        pte_t e = temp_table[(va - KVA_TEMP) / PAGE_SIZE];

        return model_frame((uintptr_t)PTE_ADDR(e) + (uintptr_t)(va & (PAGE_SIZE - 1)));
    }
    return (void *)p;
}

/** k_memset through the temporary slots. */
static void *model_memset(void *p, int c, size_t n)
{
    k_memset(model_host(p), c, n);
    return p;
}

/** k_memcpy through the temporary slots. */
static void *model_memcpy(void *d, const void *s, size_t n)
{
    k_memcpy(model_host(d), model_host(s), n);
    return d;
}
#endif

/** The frame word of the physical address `phys`. */
static uint32_t frame_word(uintptr_t phys)
{
    return _frames[phys / PAGE_SIZE];
}

/** The entry of `dir` for `va`, 0 when it has none. */
static pte_t pte_of(page_dir_t *dir, uintptr_t va)
{
    pte_t *t = mmu_user_table(dir, va, 0);

    return t ? t[MMU_INDEX(va)] : 0;
}

/** Set up the frame table, the MMIO region's tables and A and B, with A
 * running, for the test `name`. */
static void model_start(const char *name)
{
    uint32_t i;

    model_name = name;
    _frames = calloc(FRAMES, sizeof(uint32_t));
    /* init_paging's anonymous-frame bits */
    _frame_anon = calloc((FRAMES + 31u) / 32u, sizeof(uint32_t));
    frame_mem = calloc(FRAMES, PAGE_SIZE);
    _frames_number = FRAMES;
    _window_frames = FRAMES;
    _managed_frames = FRAMES - USER_FRAME0;
    _free_frames = FRAMES - USER_FRAME0;
    _free_window_frames = FRAMES - USER_FRAME0;
    _user_frames_start = USER_FRAME0;
    _next_free_frame = USER_FRAME0;
    _next_free_upper = FRAMES;
    for (i = 0; i < USER_FRAME0; i++) {
        _frames[i] = 1;
    }
    for (i = 0; i < MODEL_TABLES; i++) {
        mmio_leaf[i] = calloc(MMU_TABLE_ENTRIES, sizeof(pte_t));
#ifdef RACH2_HOST_X86_64
        mmio_pde[i] = MODEL_TABLE;
#endif
    }
    mm_a.dir = &dir_a;
    mm_b.dir = &dir_b;
    mm_a.users = mm_b.users = 1;
    proc_a.sigacts = acts;
    proc_a.mm = &mm_a;
    proc_b.mm = &mm_b;
    proc_a.next = &proc_b;
    for (i = 0; i < RLIM_COUNT; i++) {
        proc_a.rlim[i].cur = proc_a.rlim[i].max = RLIM_INFINITY;
    }
    proc_list = &proc_a;
    cpu_table[0].current = &proc_a;
    _curr_dir = &dir_a;
    _kernel_dir = &dir_a;
}

/** Free what `model_start` and the rows made, and print the result: 0 when
 * every row passed, 1 otherwise. */
static int model_end(void)
{
    uint32_t i;

    dir_free(&dir_a);
    dir_free(&dir_b);
    vm_free(&mm_a.vm);
    vm_free(&mm_b.vm);
    vm_file_reap();
    for (i = 0; i < MODEL_TABLES; i++) {
        free(mmio_leaf[i]);
    }
    free(_frame_anon);
    free(_frames);
    free(frame_mem);
    if (fails) {
        printf("%s: result: fail: %d rows\n", model_name, fails);
        return 1;
    }
    printf("%s: result: pass\n", model_name);
    return 0;
}
