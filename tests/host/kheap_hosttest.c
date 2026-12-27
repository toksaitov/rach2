/*
 * kheap_hosttest.c: the heap's size, its page runs, the reserve for large
 * ones, the guarded runs kernel stacks come from, and the two ends the
 * cache's pages and the rest are taken from, the freed runs it keeps, and
 * the runs given back that wait, mapped, for one flush of them all. The
 * class rows count free-list steps in a mass free and check every size,
 * with the free blocks of the first pass poisoned for AddressSanitizer, so
 * that a free that walks the class's other free blocks stops the test. The
 * stack rows run as two processors in turn, each with free blocks of its
 * own, and the mark rows free what is free already. The open rows have pages
 * free one by one and no run among them: a run of the reserve opened then
 * serves kernel stacks and single pages, none of them the cache's, takes them
 * back and closes, and half of the reserve is never opened. The told rows see
 * which refusals reach the thread that waits.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/spinlock_host.c
 * host-cflags: -DRACH2_HOST_CPU
 *
 * The page allocator is driven with the frames replaced by a counter and
 * the page tables by a map of the region's pages that have a mapping.
 * Nothing on this path is dereferenced, since a page from `kalloc_pages`
 * has no header, so the addresses are the kernel's own and the arithmetic
 * on the page map is what is tested. The rows of the runs give the heap a
 * small region, 8192 pages, of which the reserve is 4096, with its page map
 * in the image. The region is 260 MiB of host memory, so that the last rows
 * give the heap the whole of it, more than KHEAP_FLOOR, whose page map is
 * then in the region's own first pages. The spill rows give the small region
 * as many pages past it as it has itself, by way of the frames the model says
 * are managed; every other row has none. The size the boot gives the heap is
 * checked on i686's region and on x86-64's, at the sizes of memory a machine
 * has: an eighth, the floor and the cap.
 */

extern int printf(const char *fmt, ...);

/* The kernel's integer types, with the pointer-sized one the host's width,
 * so that a pointer into the region below survives the round trip through
 * it: the region is a static array here, which `kmalloc` writes its headers
 * into, and the kernel's 32-bit type would cut its address. */
#define _KINT_H_
typedef signed char int8_t;
typedef unsigned char uint8_t;
typedef signed short int16_t;
typedef unsigned short uint16_t;
typedef signed int int32_t;
typedef unsigned int uint32_t;
typedef signed long long int64_t;
typedef unsigned long long uint64_t;
typedef unsigned long uintptr_t;

#include "../../rach2/sys/lib/kerrno.h"
#include "../../rach2/sys/mm/paging.h"
#undef KVA_HEAP_SIZE
#define KVA_HEAP_SIZE (260u * 1024u * 1024u)
static unsigned char heap_mem[KVA_HEAP_SIZE] __attribute__((aligned(4096)));
#undef KVA_HEAP
#define KVA_HEAP ((uintptr_t)heap_mem)

/* The region the rows of the runs give the heap. */
#define SMALL_REGION (32u * 1024u * 1024u)

/* What the architectures' layouts give the heap: i686's 888 MiB with no
 * module, and the PML4 entry of x86-64's (cpu.h). */
#define I686_REGION   0x37800000ULL
#define X86_64_REGION 0x8000000000ULL

/* The frames: a counter of those out, and a limit past which none is
 * given, for the row about a shortage inside a run. */
static unsigned frames_out;
static unsigned frame_limit = 0xffffffffu;

/* The frames the allocator manages, by which the heap sizes its spill. */
static size_t managed;

/** The frames managed. */
size_t frame_total_count(void)
{
    return managed;
}

/* The region's pages that have a mapping, as the kernel directory's page
 * tables would say: the guard rows read it, and `kfree_guarded` asks it
 * through `paging_virt_to_phys`. */
static unsigned char mapped[KVA_HEAP_SIZE / PAGE_SIZE];

/** The index in the region of the page at `va`. */
static unsigned region_page(uintptr_t va)
{
    return (unsigned)((va - KVA_HEAP) / PAGE_SIZE);
}

/**
 * A frame's physical address, distinct for each frame out, or 0 at
 * `frame_limit`.
 */
uintptr_t alloc_frame(void)
{
    if (frames_out >= frame_limit) {
        return 0;
    }
    frames_out++;
    return 0x10000000u + frames_out * PAGE_SIZE;
}

/** `count` frames at consecutive addresses, or 0 when they would pass
 * `frame_limit`. */
uintptr_t alloc_frames(uint32_t count)
{
    uintptr_t first;

    if (count == 0 || frame_limit - frames_out < count) {
        return 0;
    }
    first = 0x10000000u + (frames_out + 1u) * PAGE_SIZE;
    frames_out += count;
    return first;
}

/** Count a frame given back. */
void free_frame(uintptr_t phys)
{
    (void)phys;
    frames_out--;
}

/** No row takes a kernel frame: NULL. */
void *alloc_kernel_frame(void)
{
    return (void *)0;
}

/** `va` itself while its page of the region has a mapping, 0 otherwise. */
uintptr_t paging_virt_to_phys(uintptr_t va)
{
    return mapped[region_page(va)] ? va : 0;
}

/** Note a mapping of the page at `va`. */
void map_kernel_frame(uintptr_t va, uintptr_t phys, int writable)
{
    (void)phys;
    (void)writable;
    mapped[region_page(va)] = 1;
}

/** Note that the page at `va` has no mapping. */
void unmap_kernel_frame(uintptr_t va)
{
    mapped[region_page(va)] = 0;
}

/* What `premap_kernel_window` was last asked for, the heap's tables, and
 * whether it has no frame for them. */
static uintptr_t premapped_va;
static size_t premapped_size;
static int premap_short;

/** Keep the range asked for: 0, or -1 for `premap_short`. */
int premap_kernel_window(uintptr_t va_start, size_t size)
{
    if (premap_short) {
        return -1;
    }
    premapped_va = va_start;
    premapped_size = size;
    return 0;
}

/* The calls of `k_panic`, which returns here. */
static unsigned panics;

/** Count a panic and return. */
void k_panic(const char *message)
{
    (void)message;
    panics++;
}

/** The host has no interrupts to mask: 0. */
uint32_t kirq_save(void)
{
    return 0;
}

/** The host has no interrupts to unmask. */
void kirq_restore(uint32_t flags)
{
    (void)flags;
}

/* The records logged. */
static unsigned klogs;

/** Count a record. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
    klogs++;
}

/* The clock of the refusals' rate limit (`short_may_log`): each reading is
 * a window past the last, so that every refusal is logged, as the rows that
 * count the records expect. */
volatile uint64_t kernel_ticks;

/** The next window's start, in milliseconds. */
uint64_t tick_msecs(uint64_t ticks)
{
    static uint64_t now;

    (void)ticks;
    now += 10000u;
    return now;
}

/* The times the heap asked for a look at its room (`mem_watch_low`). */
static unsigned watch_asks;

/** Count the call. */
void mem_watch_low(void)
{
    watch_asks++;
}

/* The shrinker the heap registered, which the kept rows call as reclaim. */
static struct mem_shrinker *shrinker;

/* The run the heap last had none of, as its thread is told, and how often. */
static unsigned told_run, tells;

/** Keep the length of the run. */
void mem_heap_refused(uint32_t count)
{
    told_run = count;
    tells++;
}

/** Keep `s` as the one shrinker. */
void mem_shrinker_register(struct mem_shrinker *s)
{
    shrinker = s;
}

/** Forget `s` when it is the one kept. */
void mem_shrinker_unregister(struct mem_shrinker *s)
{
    if (shrinker == s) {
        shrinker = 0;
    }
}

/* The flushes of every other processor's translations asked for. */
static unsigned flushes;

/** Count a flush. */
void smp_kernel_flush(uintptr_t start, uintptr_t end)
{
    (void)start;
    (void)end;
    flushes++;
}

/* The list links a class free visits, which kheap.c counts through
 * CLASS_STEP; a heap without that hook counts none. */
static uint32_t class_steps;
#define CLASS_STEP() ((void)class_steps++)

/* The processor the test runs as, and the processors' records, of which the
 * heap reads whether each runs. */
unsigned int host_cpu;

#include "../../rach2/sys/mm/kheap.c"

struct percpu cpu_table[NR_CPUS];
/* What the locks' host model calls before each take. */
extern void (*host_spin_hook)(struct spinlock *lock);

#if defined(__SANITIZE_ADDRESS__)
#define TEST_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define TEST_ASAN 1
#endif
#endif
#ifdef TEST_ASAN
void __asan_poison_memory_region(void const volatile *addr, size_t size);
void __asan_unpoison_memory_region(void const volatile *addr, size_t size);
#define POISON(p, n)   __asan_poison_memory_region((p), (n))
#define UNPOISON(p, n) __asan_unpoison_memory_region((p), (n))
#else
#define POISON(p, n)   ((void)(p), (void)(n))
#define UNPOISON(p, n) ((void)(p), (void)(n))
#endif

/** Give back the blocks the processors keep and unmap the waiting runs, as
 * an allocation that finds no room or reclaim would, before a row counts the
 * frames out. */
static void settle(void)
{
    stacks_drain();
    (void)lazy_purge();
}

static int fails;

/** Count and print a failure when `cond` is false; `what` says what held. */
#define CHECK(cond, what)                   \
    do {                                    \
        if (!(cond)) {                      \
            fails++;                        \
            printf("  FAIL: %s\n", (what)); \
        }                                   \
    } while (0)

#define REGION_PAGES  (SMALL_REGION / PAGE_SIZE)
#define RESERVE_PAGES (KHEAP_RUNS * KHEAP_RUN_PAGES)
#define RESERVE_BASE  (KVA_HEAP + (REGION_PAGES - RESERVE_PAGES) * PAGE_SIZE)
/* The pages of a small region that an ordinary search gives: all but the page
 * map's one, the first, and the reserve's. */
#define OPEN_PAGES    (REGION_PAGES - RESERVE_PAGES - 1)

/** Start the heap over SMALL_REGION. The frame of its page map is the boot's,
 * out for good, and is left out of the rows' count. */
static void start_small(void)
{
    kheap_init(SMALL_REGION);
    frames_out--;
}

/* The single pages `take_singles` took, NULL where one was given back. */
static void *singles[REGION_PAGES];

/** Take single pages into `singles` until `kalloc_pages` returns NULL; the
 * count taken. */
static unsigned take_singles(void)
{
    unsigned n = 0;

    while (n < REGION_PAGES) {
        singles[n] = kalloc_pages(1, 0);
        if (!singles[n]) {
            break;
        }
        n++;
    }
    return n;
}

/** Give back the first `n` of `singles` still out, as single pages. */
static void give_singles(unsigned n)
{
    while (n > 0) {
        n--;
        if (singles[n]) {
            kfree_pages(singles[n], 1);
            singles[n] = 0;
        }
    }
    settle();
}

/**
 * The two ends of the region. A cache that takes its pages a page at a time
 * between the single pages of everything else, until the region is full,
 * holds the top of it and the rest the bottom; when the rest gives its
 * pages back, as pipes and sockets do when they close, they form one run,
 * so a pipe's buffer of 17 pages is found among the cache's pages. A page
 * the cache gives back is the next page it takes.
 */
static void ends_rows(void)
{
    static void *cache[REGION_PAGES];
    unsigned c = 0, n = 0, i, below = 1;
    void *run, *again;

    start_small();
    for (;;) {
        cache[c] = kalloc_cache_page();
        if (!cache[c]) {
            break;
        }
        c++;
        singles[n] = kalloc_pages(1, 0);
        if (!singles[n]) {
            break;
        }
        n++;
    }
    CHECK(c + n == OPEN_PAGES,
          "cache pages and single pages taken in turn fill the region up to the reserve");
    give_singles(n);
    run = kalloc_pages(17, 0);
    for (i = 0; i < c; i++) {
        below = below && (uintptr_t)run < (uintptr_t)cache[i];
    }
    CHECK(run != 0 && below,
          "with the single pages given back, a run of 17 lies below every cache page");
    kfree_pages(cache[c / 2], 1);
    again = kalloc_cache_page();
    CHECK(again == cache[c / 2], "a page the cache gives back is the next cache page");
    cache[c / 2] = again;
    if (run) {
        kfree_pages(run, 17);
    }
    for (i = 0; i < c; i++) {
        kfree_pages(cache[i], 1);
    }
    settle();
    CHECK(frames_out == 0, "and every frame went back after the two ends");
}

/**
 * The guarded runs a kernel stack comes from. The page below the run is
 * taken and never mapped, takes no frame, and is given to no other
 * allocation while the run is out; the free gives back the run's frames and
 * the guard's place. A shortage of frames inside the run leaves no guard
 * behind and no page of the run mapped, and a run with no guard below it is
 * refused by the guarded free and kept, with the page below it untouched.
 */
static void guard_rows(void)
{
    char *stack, *below, *plain;
    unsigned n, i, guard, hit;

    start_small();
    stack = kalloc_guarded(4);
    CHECK(stack != 0 && frames_out == 4, "four guarded pages take four frames and the guard none");
    if (!stack) {
        return;
    }
    guard = region_page((uintptr_t)stack) - 1;
    CHECK(mapped[guard + 1] && mapped[guard + 4] && !mapped[guard],
          "the four pages are mapped and the page below them is not");
    n = take_singles();
    CHECK(n == OPEN_PAGES - 5,
          "single pages fill the region around the guarded run and leave its guard");
    for (i = 0, hit = 0; i < n; i++) {
        hit += singles[i] == stack - PAGE_SIZE;
    }
    CHECK(hit == 0 && !mapped[guard], "no single page is the guard, and the guard stays unmapped");
    give_singles(n);
    kfree_guarded(stack, 4);
    settle();
    CHECK(frames_out == 0, "the guarded free gives back the four frames");
    n = take_singles();
    CHECK(n == OPEN_PAGES, "and the guard's page with them");
    give_singles(n);

    start_small();
    for (i = 0, hit = 0; i < REGION_PAGES; i++) {
        hit += mapped[i];
    }
    frame_limit = frames_out + 2;
    klogs = 0;
    CHECK(kalloc_guarded(4) == 0 && frames_out == 0 && klogs == 1,
          "a guarded run the frames cannot fill is refused, with a record and no frame kept");
    frame_limit = 0xffffffffu;
    for (i = 0; i < REGION_PAGES; i++) {
        hit -= mapped[i];
    }
    CHECK(hit == 0, "and unmaps each page it had mapped");
    n = take_singles();
    CHECK(n == OPEN_PAGES, "and leaves no guard behind");
    give_singles(n);

    start_small();
    CHECK(kalloc_guarded(0) == 0 && kalloc_guarded(KHEAP_RUN_LEAST) == 0,
          "a guarded run of no pages, or of a reserve run's size, is refused");

    start_small();
    below = kalloc_pages(1, 0);
    plain = kalloc_pages(4, 0);
    klogs = 0;
    kfree_guarded(plain, 4);
    CHECK(below != 0 && plain != 0 && klogs == 1 && frames_out == 5 &&
              mapped[region_page((uintptr_t)below)] && page_taken(region_page((uintptr_t)below)),
          "pages with no guard below them are refused by the guarded free, the page below kept");
    kfree_pages(plain, 4);
    kfree_pages(below, 1);
    settle();
    CHECK(frames_out == 0, "and every frame went back after the refusal");
}

#define MIB(n) ((uint64_t)(n) * 1024u * 1024u)
#define GIB(n) (MIB(n) * 1024u)

/**
 * The size the boot gives the heap's region: an eighth of the memory managed,
 * in grains of 4 MiB, the floor of 256 MiB below 2 GiB, and on x86-64 the PML4
 * entry's 512 GiB at 4 TiB and above. The 8 GiB machine is QEMU's at -m 8192,
 * whose boot manages 8362944 KiB.
 */
static void size_rows(void)
{
    CHECK(kheap_size_for(MIB(128), I686_REGION) == MIB(256), "i686, 128 MiB: the floor");
    CHECK(kheap_size_for(GIB(3), I686_REGION) == MIB(384), "i686, 3 GiB: an eighth");
    CHECK(kheap_size_for(GIB(4), I686_REGION) == MIB(512), "i686, all it reaches: an eighth");
    CHECK(kheap_size_for(MIB(512), X86_64_REGION) == MIB(256), "x86-64, 512 MiB: the floor");
    CHECK(kheap_size_for(GIB(2) - 1, X86_64_REGION) == MIB(256), "x86-64, under 2 GiB: the floor");
    CHECK(kheap_size_for(GIB(3), X86_64_REGION) == MIB(384), "x86-64, 3 GiB: an eighth");
    CHECK(kheap_size_for(8362944ULL * 1024u, X86_64_REGION) == MIB(1020),
          "x86-64, QEMU's 8 GiB: an eighth in grains of 4 MiB");
    CHECK(kheap_size_for(GIB(64), X86_64_REGION) == GIB(8), "x86-64, 64 GiB: an eighth");
    CHECK(kheap_size_for(GIB(4096) - MIB(1), X86_64_REGION) == GIB(512) - MIB(4),
          "x86-64, just under 4 TiB: an eighth, under the cap");
    CHECK(kheap_size_for(GIB(4096), X86_64_REGION) == GIB(512), "x86-64, 4 TiB: the cap");
    CHECK(kheap_size_for(GIB(64 * 1024), X86_64_REGION) == GIB(512), "x86-64, 64 TiB: the cap");
    CHECK(kheap_size_for(GIB(64), MIB(64)) == MIB(64), "a region under the floor: the region");
}

/**
 * A heap of the whole 260 MiB, more than the floor: its tables are made for
 * the region it has and no more, its page map takes the region's first
 * three pages, mapped, taken and held, the first allocation comes after
 * them, the reserve is the region's last 16 MiB, and the heap's size and
 * its large objects follow the region.
 */
static void region_rows(void)
{
    uint32_t pages = KVA_HEAP_SIZE / PAGE_SIZE;
    uint32_t held = 0;
    size_t used = 0;
    void *one, *run, *big;

    frames_out = 0;
    panics = 0;
    kheap_init(KVA_HEAP_SIZE);
    CHECK(panics == 0, "a heap past the floor starts");
    CHECK(premapped_va == KVA_HEAP && premapped_size == KVA_HEAP_SIZE,
          "with the tables of its region made, and no more");
    CHECK(kheap_region_pages() == pages, "and the region's pages counted");
    CHECK(page_bits == (uint32_t *)KVA_HEAP, "its page map is the region's first page");
    CHECK(frames_out == 3 && mapped[0] && mapped[2] && !mapped[3],
          "of three pages, a frame each, for 66560 pages");
    CHECK(page_taken(0) && page_taken(2) && !page_taken(3), "and taken");
    kheap_stats(&held, &used);
    CHECK(held == 3 && used == 0, "and held by the heap, with nothing in use");
    CHECK(kheap_lacks(16) == 0 && kheap_lacks(1) == RESERVE_PAGES + 3u,
          "it lacks no sixteenth free, the reserve and the map not counted as free");
    one = kalloc_pages(1, 0);
    CHECK(one == (void *)(KVA_HEAP + 3u * PAGE_SIZE), "the first page given is after the map");
    CHECK(page_taken(pages - RESERVE_PAGES) && !page_taken(pages - RESERVE_PAGES - 1),
          "the reserve is the region's last 16 MiB");
    run = kalloc_pages(pages - RESERVE_PAGES - 4, 0);
    CHECK(run != 0 && (uintptr_t)run + (pages - RESERVE_PAGES - 4) * (uintptr_t)PAGE_SIZE ==
                          KVA_HEAP + (uintptr_t)(pages - RESERVE_PAGES) * PAGE_SIZE,
          "every page below the reserve but the map's is one run");
    CHECK(kheap_lacks(16) == pages / 16u && kheap_lacks(8) == pages / 8u,
          "a region full to the reserve lacks each share whole");
    big = kmalloc(KHEAP_RUN_PAGES * PAGE_SIZE - KHEAP_HDR);
    CHECK(big != 0 && (uintptr_t)big >= KVA_HEAP + (uintptr_t)(pages - RESERVE_PAGES) * PAGE_SIZE,
          "and a large object then comes from the reserve");
    kheap_stats(&held, &used);
    CHECK(used == KHEAP_RUN_PAGES * PAGE_SIZE - KHEAP_HDR, "counted in the bytes in use");
    kfree(big);
    kfree_pages(run, pages - RESERVE_PAGES - 4);
    kfree_pages(one, 1);
    settle();
    CHECK(frames_out == 3, "and every frame but the map's went back");
    CHECK(kmalloc((size_t)KVA_HEAP_SIZE) == 0, "an object the size of the region is refused");
}

/** The address of page `n` of the spill of a small region. */
static char *spill_at(unsigned n)
{
    return (char *)KVA_HEAP + (uintptr_t)(REGION_PAGES + n) * PAGE_SIZE;
}

/** The spill serves the kinds of run that a full region has none for: a run
 * of the reserve's size once the reserve is out, a kernel stack with its
 * guard, consecutive frames and a page of the cache; the count of frames
 * taken is then what it was. The region is full. */
static void spill_kinds(void)
{
    void *runs[KHEAP_RUNS + 1];
    unsigned k, before = frames_out, in = 0;
    char *stack, *again, *contig, *cache;
    uintptr_t phys = 0;

    for (k = 0; k <= KHEAP_RUNS; k++) {
        runs[k] = kalloc_pages(KHEAP_RUN_PAGES, 0);
        in += (uintptr_t)runs[k] >= RESERVE_BASE && (char *)runs[k] < spill_at(0);
    }
    CHECK(in == KHEAP_RUNS && (char *)runs[KHEAP_RUNS] >= spill_at(0),
          "a large run comes from the reserve first and then from the spill");
    for (k = 0; k <= KHEAP_RUNS; k++) {
        if (runs[k]) {
            kfree_pages(runs[k], KHEAP_RUN_PAGES);
        }
    }
    CHECK(run_bits == 0, "and each goes back to where it came from");
    stack = kalloc_guarded(4);
    CHECK(stack > spill_at(0) && !mapped[region_page((uintptr_t)stack) - 1],
          "a kernel stack comes from the spill with its guard");
    if (stack) {
        kfree_guarded(stack, 4);
    }
    again = kalloc_guarded(4);
    CHECK(again == stack, "and its run, given back, is the next stack's");
    if (again) {
        kfree_guarded(again, 4);
    }
    contig = kalloc_contig(3, &phys);
    cache = kalloc_cache_page();
    CHECK(contig >= spill_at(0) && phys != 0 && cache >= spill_at(0),
          "and so do consecutive frames and a page of the cache");
    if (contig) {
        kfree_pages(contig, 3);
    }
    if (cache) {
        kfree_pages(cache, 1);
    }
    settle();
    CHECK(frames_out == before && spill_held == 0, "and every frame of the spill went back");
}

/** The spill's free pages count for a caller that waits for a run: with the
 * region full and as many pages of the spill `a`, taken whole, free one by one
 * as a run of the reserve has, one is opened to shorter requests. The pages
 * given back are taken again. */
static void spill_scattered(char *a)
{
    uint32_t room = 0, k;
    char *two;

    CHECK(kheap_most_pages() == 2 * REGION_PAGES,
          "the heap has the region's pages and the spill's");
    CHECK(!kheap_finds(1, &room) && room == 0 && !kheap_open_run(),
          "a heap full to its last page has no room, and no run is opened for it");
    for (k = 0; k < KHEAP_RUN_PAGES; k++) {
        kfree_pages(a + (uintptr_t)(2 * k) * PAGE_SIZE, 1);
    }
    settle();
    CHECK(!kheap_finds(2, &room) && room == KHEAP_RUN_PAGES,
          "the spill's pages that came free one by one are counted");
    CHECK(kheap_open_run(), "and open a run of the reserve");
    two = kalloc_pages(2, 0);
    CHECK((uintptr_t)two >= RESERVE_BASE && two < spill_at(0), "which gives two in a row");
    if (two) {
        kfree_pages(two, 2);
    }
    settle();
    CHECK(run_bits == 0 && open_bits == 0, "and is the reserve's again");
    for (k = 0; k < KHEAP_RUN_PAGES; k++) {
        CHECK(kalloc_pages(1, 0) == a + (uintptr_t)(2 * k) * PAGE_SIZE, "the pages go out again");
    }
}

/**
 * The spill. A region that has addresses past it serves what fits first, and
 * a page past its last comes from the spill, whose page tables are made
 * KHEAP_GRAIN at a time as it gets there; without a frame for a table the
 * request is refused and nothing is held. What the spill holds counts as
 * taken, and not in what the region lacks. A page of the region that comes
 * free is taken before the spill's next, and two beside each other are found
 * after a search that found none. With the spill full too, a request is
 * refused as one that found no run.
 */
static void spill_rows(void)
{
    unsigned n, base = OPEN_PAGES;
    char *a, *b;
    uint32_t lacks, held;
    size_t used;

    frames_out = 0;
    managed = REGION_PAGES;
    start_small();
    CHECK(premapped_va == KVA_HEAP && premapped_size == SMALL_REGION &&
              kheap_region_pages() == REGION_PAGES,
          "the boot makes the region's tables and none of the spill's");
    for (n = 0; n < base; n++) {
        singles[n] = kalloc_pages(1, 0);
    }
    CHECK((uintptr_t)singles[base - 1] == RESERVE_BASE - PAGE_SIZE, "the region serves first");
    lacks = kheap_lacks(KHEAP_LOW_SHARE);
    (void)kheap_refused(1);
    klogs = 0;
    premap_short = 1;
    CHECK(kalloc_pages(1, 0) == 0 && frames_out == base && !kheap_refused(0) && klogs == 1,
          "with no frame for a table a request is refused, for want of a frame");
    premap_short = 0;
    a = kalloc_pages(1, 0);
    CHECK(a == spill_at(0) && premapped_va == (uintptr_t)a && premapped_size == KHEAP_GRAIN,
          "the page past a full region is the spill's first, with a grain of tables");
    b = kalloc_pages(KHEAP_GRAIN / PAGE_SIZE, 0);
    kheap_stats(&held, &used);
    CHECK(premapped_va == (uintptr_t)spill_at(KHEAP_GRAIN / PAGE_SIZE) && held == frames_out + 1 &&
              kheap_lacks(KHEAP_LOW_SHARE) == lacks,
          "which counts as held and not in what the region lacks");
    if (b) {
        kfree_pages(b, KHEAP_GRAIN / PAGE_SIZE);
    }
    kfree_pages(singles[8], 1);
    settle();
    b = kalloc_pages(1, 0);
    CHECK(b == (char *)singles[8],
          "a page of the region that came free is taken before the spill's");
    b = kalloc_pages(2, 0);
    CHECK(b >= spill_at(0), "two pages beside each other come from the spill");
    kfree_pages(b, 2);
    kfree_pages(singles[20], 1);
    kfree_pages(singles[21], 1);
    settle();
    b = kalloc_pages(2, 0);
    CHECK(b == (char *)singles[20], "until the region has two again");
    kfree_pages(a, 1);
    settle();
    CHECK(spill_held == 0, "the spill's last page went back");
    spill_kinds();
    a = kalloc_pages(REGION_PAGES, 0);
    CHECK(a == spill_at(0) && !kheap_refused(0), "the whole spill is one run");
    CHECK(kalloc_pages(1, 0) == 0 && kheap_refused(0), "and past it a request finds no run");
    if (a) {
        spill_scattered(a);
        kfree_pages(a, REGION_PAGES);
    }
    kfree_pages(b, 2);
    singles[20] = singles[21] = 0;
    give_singles(base);
    CHECK(frames_out == 0, "and every frame went back");
    managed = 0;
}

/* A large object of three pages with its header. */
#define THREE_PAGES (3u * PAGE_SIZE - KHEAP_HDR)

/**
 * The kept runs. A freed object of three pages keeps its run mapped, the
 * next object of its length takes the same run with no new frame, and the
 * heap's shrinker gives the run's frames back to kswapd's reclaim and to no
 * reclaim that may not sleep. With no frame left, a buffer cache page and a
 * kernel stack each give the kept runs back and are served from their
 * frames, as an allocation of `take_pages` is.
 */
static void kept_rows(void)
{
    unsigned base;
    void *a, *b;

    frames_out = 0;
    start_small();
    base = frames_out;
    CHECK(shrinker == &kept_shrinker, "the heap registers its shrinker");
    a = kmalloc(THREE_PAGES);
    kfree(a);
    CHECK(frames_out == base + 3 && kept_runs[2] == 1, "a freed run of three pages is kept mapped");
    b = kmalloc(THREE_PAGES);
    CHECK(b == a && frames_out == base + 3 && kept_runs[2] == 0,
          "and the next object of its length takes it, with no new frame");
    kfree(b);
    CHECK(shrinker && shrinker->shrink(shrinker, 1, 0) == 0 && kept_runs[2] == 1,
          "reclaim that may not sleep gets nothing");
    CHECK(shrinker && shrinker->shrink(shrinker, 1, 1) == 3,
          "kswapd's reclaim gets its three frames");
    CHECK(frames_out == base && kept[2] == 0 && kept_runs[2] == 0, "and the run goes back");
    CHECK(shrinker && shrinker->shrink(shrinker, 1, 1) == 0, "and none after");

    a = kmalloc(THREE_PAGES);
    kfree(a);
    frame_limit = frames_out;
    a = kalloc_cache_page();
    CHECK(a != 0 && kept_runs[2] == 0, "a cache page with no frame left gives the kept runs back");
    CHECK(frames_out == base + 1, "and is served from their frames");
    frame_limit = 0xffffffffu;
    kfree_pages(a, 1);

    a = kmalloc(THREE_PAGES);
    kfree(a);
    frame_limit = frames_out;
    a = kalloc_guarded(2);
    CHECK(a != 0 && kept_runs[2] == 0, "a kernel stack with no frame left gives them back too");
    CHECK(frames_out == base + 2, "and is served from their frames");
    frame_limit = 0xffffffffu;
    kfree_guarded(a, 2);
    settle();
    CHECK(frames_out == base, "and every frame went back after the kept rows");
}

/** Unmap the `count` pages from `va`, a page at a time: 1 when one was
 * mapped. */
int unmap_kernel_frames_here(uintptr_t va, uint32_t count)
{
    uint32_t i;
    int present = 0;

    for (i = 0; i < count; i++) {
        present |= mapped[region_page(va + (uintptr_t)i * PAGE_SIZE)];
        unmap_kernel_frame(va + (uintptr_t)i * PAGE_SIZE);
    }
    return present;
}

/** The same, with the flush of every other processor counted. */
void unmap_kernel_frames(uintptr_t va, uint32_t count)
{
    if (unmap_kernel_frames_here(va, count)) {
        smp_kernel_flush(va, va + (uintptr_t)count * PAGE_SIZE);
    }
}

/**
 * The runs given back that wait, mapped, for one flush of them all. A run
 * given back keeps its mapping and its frames and asks no processor to
 * flush, and the next run of its length takes it back. The run that finds
 * KHEAP_LAZY_RUNS waiting unmaps them with one flush. A cache page given
 * back is the next cache page while it waits, and a waiting page below the
 * cache's pages is not one. An allocation with no frame left unmaps the
 * waiting runs and is served from their frames, and a run longer than
 * KHEAP_LAZY_PAGES goes back at once.
 */
static void lazy_rows(void)
{
    static void *ones[KHEAP_LAZY_RUNS];
    unsigned base, was, i;
    char *a, *b, *c, *d, *e, *f;

    frames_out = 0;
    start_small();
    base = frames_out;
    flushes = 0;
    a = kalloc_pages(2, 0);
    kfree_pages(a, 2);
    CHECK(a != 0 && mapped[region_page((uintptr_t)a)] && frames_out == base + 2 && flushes == 0,
          "a run given back stays mapped, with its frames, and asks no flush");
    b = kalloc_pages(2, 0);
    CHECK(b == a && frames_out == base + 2, "and the next run of its length takes it back");
    for (i = 0; i < KHEAP_LAZY_RUNS; i++) {
        ones[i] = kalloc_pages(1, 0);
    }
    kfree_pages(b, 2);
    for (i = 0; i < KHEAP_LAZY_RUNS; i++) {
        kfree_pages(ones[i], 1);
    }
    CHECK(flushes == 1 && frames_out == base + 1 && !mapped[region_page((uintptr_t)b)],
          "the run that finds 64 waiting unmaps them with one flush");
    settle();
    CHECK(flushes == 2 && frames_out == base, "and the last one with the next");

    c = kalloc_cache_page();
    kfree_pages(c, 1);
    d = kalloc_cache_page();
    CHECK(c != 0 && d == c, "a cache page given back is the next cache page while it waits");
    e = kalloc_pages(1, 0);
    kfree_pages(e, 1);
    f = kalloc_cache_page();
    CHECK(e != 0 && f != 0 && f != e, "and a waiting page below the cache's pages is not one");
    kfree_pages(d, 1);
    kfree_pages(f, 1);
    settle();
    CHECK(frames_out == base, "and every frame went back after the cache pages");

    a = kalloc_pages(3, 0);
    kfree_pages(a, 3);
    frame_limit = frames_out;
    b = kalloc_pages(2, 0);
    CHECK(
        b != 0 && frames_out == base + 2,
        "an allocation with no frame left unmaps the waiting runs and is served from their frames");
    frame_limit = 0xffffffffu;
    kfree_pages(b, 2);
    settle();

    a = kalloc_pages(KHEAP_LAZY_PAGES + 1u, 0);
    was = flushes;
    kfree_pages(a, KHEAP_LAZY_PAGES + 1u);
    CHECK(a != 0 && flushes == was + (KHEAP_LAZY_PAGES + KHEAP_UNMAP_BATCH) / KHEAP_UNMAP_BATCH &&
              frames_out == base,
          "a run longer than the batch goes back at once, with a flush for each 16 pages");
}

/**
 * A guarded run given back, a kernel stack's, waits with its guard and is
 * counted reclaimable; a second free of it is refused, a plain run of its
 * length passes it, and the next guarded run of its length takes it back.
 * Its guard comes free when it is unmapped.
 */
static void guarded_lazy_rows(void)
{
    unsigned base, was;
    char *a, *b, *c;

    frames_out = 0;
    start_small();
    base = frames_out;
    a = kalloc_guarded(4);
    was = flushes;
    kfree_guarded(a, 4);
    CHECK(a != 0 && frames_out == base + 4 && flushes == was && kheap_reclaimable() == 4 &&
              mapped[region_page((uintptr_t)a)] && page_taken(region_page((uintptr_t)a) - 1u),
          "a guarded run given back waits mapped with its guard, and is counted reclaimable");
    klogs = 0;
    kfree_guarded(a, 4);
    CHECK(klogs == 1 && lazy_runs == 1, "and a second free of it is refused");
    b = kalloc_pages(4, 0);
    CHECK(b != 0 && b != a && frames_out == base + 8, "a plain run of its length passes it");
    c = kalloc_guarded(4);
    CHECK(c == a && frames_out == base + 8 && kheap_reclaimable() == 0,
          "and the next guarded run of its length takes it back");
    kfree_pages(b, 4);
    kfree_guarded(c, 4);
    settle();
    CHECK(frames_out == base && !page_taken(region_page((uintptr_t)a) - 1u) &&
              kheap_reclaimable() == 0,
          "and its guard comes free when the run is unmapped");
}

/** With room below the reserve, a large run is taken there, and the
 * reserve stays whole. */
static void room_rows(void)
{
    void *run;

    start_small();
    run = kalloc_pages(KHEAP_RUN_PAGES, 0);
    CHECK(run != 0 && (uintptr_t)run < RESERVE_BASE,
          "a run with room below the reserve is taken below it");
    CHECK(run_bits == 0, "and the reserve stays whole");
    kfree_pages(run, KHEAP_RUN_PAGES);
    settle();
}

/** A refusal is logged by `kalloc_pages` and not by `kalloc_pages_try`. */
static void refusal_rows(void)
{
    unsigned n;

    start_small();
    n = take_singles();
    klogs = 0;
    CHECK(kalloc_pages(1, 0) == 0 && klogs == 1, "a refusal is logged once");
    CHECK(kalloc_pages_try(1, 0) == 0 && klogs == 1, "and not by the quiet form");
    give_singles(n);
}

/** A page taken with a sixteenth of the region left asks for a look, whoever
 * takes it, and one taken before asks for none. */
static void watch_rows(void)
{
    uint32_t pages = KVA_HEAP_SIZE / PAGE_SIZE, most = pages - RESERVE_PAGES - 3u - pages / 16u;
    void *run, *one, *contig, *cached;

    kheap_init(KVA_HEAP_SIZE);
    watch_asks = 0;
    run = kalloc_pages(most, 0);
    CHECK(run != 0 && kheap_lacks(KHEAP_LOW_SHARE) == 0 && watch_asks == 0,
          "a heap with a sixteenth of its region left asks for no look");
    one = kalloc_pages(1, 0);
    CHECK(one != 0 && watch_asks == 1, "a page past that asks for one");
    contig = kalloc_contig(1, 0);
    CHECK(contig != 0 && watch_asks == 2, "and so does one of consecutive frames");
    cached = kalloc_cache_page();
    CHECK(cached != 0 && watch_asks == 3, "and one for the buffer cache");
    kfree_pages(cached, 1);
    kfree_pages(contig, 1);
    kfree_pages(one, 1);
    settle();
    one = kalloc_pages(1, 0);
    CHECK(one != 0 && watch_asks == 4, "and the next once they are given back");
    kfree_pages(one, 1);
    kfree_pages(run, most);
    settle();
    CHECK(watch_asks == 4, "a page given back asks for none");
}

/** The runs whose bits are set in `bits`, `run_bits` or `open_bits`. */
static unsigned runs_out(uint32_t bits)
{
    unsigned n = 0;

    for (; bits != 0; bits &= bits - 1u) {
        n++;
    }
    return n;
}

/** Fill the region up to the reserve and give back `free_pages` of its pages,
 * each between two that stay. The count of `singles` taken. */
static unsigned scatter(unsigned free_pages)
{
    unsigned n, i;

    start_small();
    n = take_singles();
    for (i = 0; i < free_pages; i++) {
        kfree_pages(singles[2 * i], 1);
        singles[2 * i] = 0;
    }
    settle();
    return n;
}

/**
 * A run of the reserve opened for a waiting request. `kheap_finds` counts the
 * scattered pages and finds no run for a stack among them. No run is opened
 * while fewer pages are free than it has. The one opened serves a stack, whose
 * free is taken, and closes with it. Pages at its start, with the last page of
 * a closed one below them, have no guard.
 */
static void open_rows(void)
{
    unsigned n, before = frames_out; /* an earlier region's map */
    uint32_t room = 0;
    char *stack, *plain;

    n = scatter(KHEAP_RUN_PAGES - 1u);
    CHECK(kheap_finds(1, &room) && room == KHEAP_RUN_PAGES - 1u && !kheap_finds(5, &room),
          "255 scattered pages are counted, and hold no run of five");
    CHECK(kheap_finds(KHEAP_RUN_LEAST, &room), "a run of 64 is had from the reserve");
    CHECK(!kheap_open_run() && run_bits == 0, "no run is opened for fewer pages than it has");
    give_singles(n);

    n = scatter(KHEAP_RUN_PAGES);
    CHECK(kheap_open_run() && runs_out(run_bits) == 1 && kheap_finds(5, &room) &&
              room == 2u * KHEAP_RUN_PAGES,
          "with 256 scattered pages one is opened, and has a run of five");
    klogs = 0;
    stack = kalloc_guarded(4);
    CHECK(stack != 0 && (uintptr_t)stack >= RESERVE_BASE, "a stack comes from the open run");
    kfree_guarded(stack, 4);
    settle();
    CHECK(klogs == 0 && frames_out == before + n - KHEAP_RUN_PAGES, "its free is taken");
    CHECK(run_bits == 0 && open_bits == 0 && !kheap_finds(5, &room) && room == KHEAP_RUN_PAGES,
          "and the run is the reserve's again");

    CHECK(kheap_open_run(), "it is opened again");
    plain = kalloc_pages(4, 0);
    klogs = 0;
    kfree_guarded(plain, 4);
    CHECK((uintptr_t)plain == RESERVE_BASE + (KHEAP_RUNS - 1u) * KHEAP_RUN_PAGES * PAGE_SIZE &&
              klogs == 1 && frames_out == before + n - KHEAP_RUN_PAGES + 4u,
          "four pages at its start, above a closed run, have no guard and are kept");
    kfree_pages(plain, 4);
    give_singles(n);
    CHECK(run_bits == 0 && frames_out == before, "and all of it goes back");
}

/** Who takes the pages of an open run: the buffer cache none, which has the
 * scattered pages alone, and everybody else a single page once those are gone;
 * a run of 256 pages still comes from a closed one. */
static void open_single_rows(void)
{
    static void *cache[KHEAP_RUN_PAGES];
    unsigned n = scatter(KHEAP_RUN_PAGES), i, in = 0;
    void *one, *big;

    CHECK(kheap_open_run(), "a run is opened beside the cache");
    for (i = 0; i < KHEAP_RUN_PAGES; i++) {
        cache[i] = kalloc_cache_page();
        in += cache[i] != 0 && (uintptr_t)cache[i] < RESERVE_BASE;
    }
    CHECK(in == KHEAP_RUN_PAGES && kalloc_cache_page() == 0,
          "which takes the scattered pages and none of the open run");
    for (i = 0; i < KHEAP_RUN_PAGES; i++) {
        kfree_pages(cache[i], 1);
    }
    settle();
    for (i = 0; i < KHEAP_RUN_PAGES; i++) {
        singles[2 * i] = kalloc_pages(1, 0);
        in -= singles[2 * i] != 0 && (uintptr_t)singles[2 * i] < RESERVE_BASE;
    }
    one = kalloc_pages(1, 0);
    big = kalloc_pages(KHEAP_RUN_PAGES, 0);
    CHECK(in == 0 && one != 0 && (uintptr_t)one >= RESERVE_BASE,
          "a single page is taken there once none is free below it");
    CHECK(big != 0 && (uintptr_t)big >= RESERVE_BASE && runs_out(run_bits) == 2 &&
              runs_out(open_bits) == 1,
          "and a run of 256 pages from a closed one");
    kfree_pages(big, KHEAP_RUN_PAGES);
    kfree_pages(one, 1);
    CHECK(kalloc_cache_page() == 0 && run_bits == 0,
          "the page given back there is not the cache's, whose request closes the run");
    give_singles(n);
}

/** Half of the reserve is never opened, and pages or a stack across two open
 * runs close both. */
static void open_most_rows(void)
{
    unsigned n = scatter(KHEAP_RUN_PAGES), i;
    char *big, *stack;

    for (i = 0; i <= KHEAP_RUNS && kheap_open_run(); i++) {
    }
    CHECK(i == KHEAP_RUNS / 2u && runs_out(open_bits) == i,
          "half of the reserve is opened and no more");
    big = kalloc_pages(KHEAP_RUN_PAGES + 44u, 0);
    CHECK((uintptr_t)big >= RESERVE_BASE, "300 pages lie across two open runs");
    kfree_pages(big, KHEAP_RUN_PAGES + 44u);
    settle();
    CHECK(runs_out(open_bits) == KHEAP_RUNS / 2u - 2u && run_bits == open_bits,
          "and both close with them");
    big = kalloc_pages(KHEAP_RUN_PAGES - 2u, 0);
    stack = kalloc_guarded(4);
    kfree_pages(big, KHEAP_RUN_PAGES - 2u);
    settle();
    CHECK(stack == big + (KHEAP_RUN_PAGES - 1u) * PAGE_SIZE &&
              runs_out(open_bits) == KHEAP_RUNS / 2u - 2u,
          "a stack lies across the next two and keeps them open");
    kfree_guarded(stack, 4);
    settle();
    CHECK(runs_out(open_bits) == KHEAP_RUNS / 2u - 4u && run_bits == open_bits,
          "and both close with it");
    give_singles(n);
}

/** Which refusals the waiting thread is told of: a run of pages, a stack with
 * its guard and a small object's page that the region has no room for, and
 * neither a quiet request, one of the buffer cache's nor a want of frames. */
static void told_rows(void)
{
    unsigned n;
    void *run;

    n = scatter(KHEAP_RUN_PAGES);
    tells = 0;
    CHECK(kalloc_pages_try(3, 0) == 0 && tells == 0, "a quiet refusal is told to nobody");
    CHECK(kalloc_pages(3, 0) == 0 && tells == 1 && told_run == 3, "one of three pages is");
    CHECK(kalloc_guarded(4) == 0 && tells == 2 && told_run == 5, "a stack's counts its guard");
    CHECK(kmalloc(2 * PAGE_SIZE) == 0 && tells == 3 && told_run == 3,
          "and a large object's its header");
    give_singles(n);

    start_small();
    n = take_singles();
    tells = 0;
    CHECK(kalloc_cache_page() == 0 && tells == 0, "the cache's is told to nobody");
    CHECK(kmalloc(16) == 0 && tells == 1 && told_run == 1, "a small object's is one page");
    give_singles(n);
    tells = 0;
    frame_limit = frames_out + 2;
    CHECK(kalloc_pages(3, 0) == 0 && kalloc_guarded(4) == 0 && tells == 0,
          "and a want of frames is told to nobody here");
    frame_limit = 0xffffffffu;
    run = kalloc_pages(3, 0);
    CHECK(run != 0 && tells == 0, "nor is a request that is met");
    kfree_pages(run, 3);
    settle();
}

/** A region with many pages free and no three beside each other: a request of
 * three is refused and notes it for kswapd, with one look asked for until the
 * note is taken, and so is a kernel stack's. One that asks quietly, one the
 * region has a run for and no frames, and one that is met note nothing. */
static void refused_rows(void)
{
    unsigned n, i;
    void *run;

    start_small();
    n = take_singles();
    for (i = 0; i < n; i += 2) {
        kfree_pages(singles[i], 1);
    }
    CHECK(kheap_refused(1), "a region filled to its last page notes the refusal");
    watch_asks = 0;
    CHECK(kheap_lacks(KHEAP_LOW_SHARE) == 0 && kalloc_pages_try(3, 0) == 0 && !kheap_refused(0) &&
              watch_asks == 0,
          "a quiet request that finds no run in a half empty region notes nothing");
    CHECK(kalloc_pages(3, 0) == 0 && kheap_refused(0) && watch_asks == 1,
          "a request of three pages notes that there is no run");
    CHECK(kmalloc(2 * PAGE_SIZE) == 0 && watch_asks == 1, "a second asks for no other look");
    CHECK(kheap_refused(1) && !kheap_refused(0), "and the note is taken once");
    CHECK(kalloc_guarded(4) == 0 && kheap_refused(1) && watch_asks == 2,
          "a kernel stack that finds no run notes it");
    for (i = 1; i < n; i += 2) {
        kfree_pages(singles[i], 1);
    }
    settle();
    run = kalloc_pages(3, 0);
    CHECK(run != 0 && !kheap_refused(0), "a run that is had notes nothing");
    kfree_pages(run, 3);
    settle();
    frame_limit = frames_out + 2;
    CHECK(kalloc_pages(3, 0) == 0 && !kheap_refused(0), "and neither does a want of frames");
    frame_limit = 0xffffffffu;
}

/** The rows of a refusal: what it notes, who is told and what is opened. */
static void waiting_rows(void)
{
    refused_rows();
    told_rows();
    open_rows();
    open_single_rows();
    open_most_rows();
}

#define MASS_BLOCKS 240000u

/** Free every other block first, so many pages have free blocks when the
 * second pass empties them. Check each free and count the pages returned.
 * The blocks the first pass freed are poisoned through the second, which
 * neither frees nor allocates them: a free that visits the class's free
 * blocks outside its own page, as a walk of one free list for the class
 * does when a page goes back, reads one of them, and AddressSanitizer
 * stops the test there. */
static void class_row(uint32_t cls, uint32_t count)
{
    static void *blocks[MASS_BLOCKS];
    struct kheap_class info;
    uint32_t i, pass, held, longest = 0, longest_return = 0;
    int aligned = 1;
    void *again;

    frames_out = 0;
    start_small();
    for (i = 0; i < count; i++) {
        blocks[i] = kmalloc(class_size[cls]);
        if (!blocks[i]) {
            break;
        }
        *(uint32_t *)blocks[i] = i;
        aligned = aligned && ((uintptr_t)blocks[i] & 15u) == 0;
    }
    CHECK(i == count && aligned, "the class gives all the blocks, aligned to 16 bytes");
    count = i;
    kheap_class(cls, &info);
    held = info.pages;
    CHECK(info.live == count && held == (count + info.per_page - 1u) / info.per_page,
          "class accounting matches the blocks and pages taken");
    for (i = 0; i < count && *(uint32_t *)blocks[i] == i; i++) {
    }
    CHECK(i == count, "no block was given out twice");
    for (pass = 0; pass < 2; pass++) {
        stacks_drain();
        for (i = 0; pass == 1 && i < count; i += 2) {
            POISON(blocks[i], class_size[cls]);
        }
        for (i = pass; i < count; i += 2) {
            uint32_t before = class_pages[cls];

            class_steps = 0;
            kfree(blocks[i]);
            if (class_steps > longest) {
                longest = class_steps;
            }
            if (class_pages[cls] < before) {
                if (class_steps > longest_return) {
                    longest_return = class_steps;
                }
            }
        }
    }
    for (i = 0; i < count; i += 2) {
        UNPOISON(blocks[i], class_size[cls]);
    }
    CHECK(longest > 0 && longest <= 5 * class_batch[cls],
          "a free that gives a batch back visits at most five free-list entries for each");
    CHECK(longest_return > 0 && longest_return <= 5 * class_batch[cls],
          "and no more when surplus class pages go back with it");
    settle();
    kheap_class(cls, &info);
    CHECK(frames_out == KHEAP_CLASS_SPARE && info.live == 0 && bytes_in_use() == 0,
          "only the spare pages stay and every block is free");
    again = kmalloc(class_size[cls]);
    CHECK(again && frames_out == KHEAP_CLASS_SPARE, "the class reuses a spare page");
    kfree(again);
}

/* The takes of `heap_lock` since a row set it to 0. */
static unsigned heap_takes;

/** Count a take of `heap_lock`. */
static void count_takes(struct spinlock *lock)
{
    heap_takes += lock == &heap_lock;
}

/** The blocks of class `cls` in use, as /proc/slabinfo has them. */
static uint32_t live(uint32_t cls)
{
    struct kheap_class info;

    kheap_class(cls, &info);
    return info.live;
}

/**
 * The stacks of free blocks that each processor keeps. A batch of
 * allocations takes the heap's lock once and their frees never, and a load
 * that swings about any point takes it no more. What one processor
 * allocates another may free, whose stacks fill and give whole batches
 * back, and the blocks that wait there count as free.
 */
static void stack_rows(void)
{
    static void *b[96];
    uint32_t n = class_batch[2], i;

    frames_out = 0;
    start_small();
    cpu_table[0].online = cpu_table[1].online = 1;
    host_spin_hook = count_takes;
    heap_takes = 0;
    for (i = 0; i < n; i++) {
        b[i] = kmalloc(64);
    }
    CHECK(heap_takes == 1, "a batch of blocks takes the heap's lock once");
    for (i = 0; i < n; i++) {
        kfree(b[i]);
    }
    CHECK(heap_takes == 1, "and their frees never");
    for (i = 0; i < 6 * n; i++) {
        b[i] = kmalloc(64);
    }
    heap_takes = 0;
    for (i = 0; i < 1000; i++) {
        kfree(b[i % n]);
        kfree(b[n + i % n]);
        b[i % n] = kmalloc(64);
        b[n + i % n] = kmalloc(64);
    }
    CHECK(heap_takes == 0, "a load that swings about a full stack takes it no more");
    host_cpu = 1;
    heap_takes = 0;
    for (i = 0; i < 6 * n; i++) {
        kfree(b[i]);
    }
    CHECK(heap_takes == 4, "another processor frees six batches, keeps two and gives four back");
    host_spin_hook = 0;
    CHECK(live(2) == 0 && bytes_in_use() == 0 && cpu_blocks[1].cls[2].now.count == n &&
              cpu_blocks[1].cls[2].before.count == n,
          "and those it keeps count as free");
    host_cpu = 0;
    settle();
    CHECK(class_out[2] == 0 && frames_out == class_pages[2], "until they go back to their pages");
    cpu_table[0].online = cpu_table[1].online = 0;
}

/**
 * The last blocks. With no frame left, a block that waits on another
 * processor's stack is found before a request is refused, one of the same
 * class at once and one of another class by the page it frees. A processor
 * that was stopped for good inside its own lock is passed over.
 */
static void last_block_rows(void)
{
    void *a, *c;

    frames_out = 0;
    start_small();
    cpu_table[0].online = cpu_table[1].online = 1;
    host_cpu = 1;
    a = kmalloc(2048);
    kfree(a);
    host_cpu = 0;
    frame_limit = frames_out;
    c = kmalloc(2048);
    CHECK(a != 0 && c == a, "the last block of a class comes from another processor's stack");
    klogs = 0;
    CHECK(kmalloc(2048) == 0 && kmalloc(16) == 0 && klogs == 2,
          "and with every block in use a request is refused, with a line for each");
    host_cpu = 1;
    kfree(c);
    host_cpu = 0;
    cpu_table[1].online = 0;
    cpu_blocks[1].lock.locked = 1;
    CHECK(kmalloc(2048) == 0, "a processor stopped inside its own lock is passed over");
    cpu_blocks[1].lock.locked = 0;
    CHECK(kmalloc(2048) == a, "and one that let go of it is not");
    frame_limit = 0xffffffffu;
    start_small();
}

/** Free `p` a second time, with the free ones on `where`, and check that it
 * is refused and given to nobody twice. */
static void twice_row(void *p, const char *where)
{
    uint32_t out = class_out[2], used = live(2);
    void *x, *y;

    klogs = 0;
    kfree(p);
    CHECK(klogs == 1 && class_out[2] == out && live(2) == used, where);
    x = kmalloc(64);
    y = kmalloc(64);
    CHECK(x != 0 && y != 0 && x != y, "and the next two blocks are two");
    kfree(y);
    kfree(x);
}

/**
 * A block freed twice, with others of its page in use, is refused wherever
 * it waits: on the processor's stack, on another's and on its page's list. A
 * block whose owner wrote what the mark would be is freed like any other,
 * and a pointer into a block is refused.
 */
static void mark_rows(void)
{
    void *keep, *a, *b;

    start_small();
    cpu_table[0].online = cpu_table[1].online = 1;
    keep = kmalloc(64);
    a = kmalloc(64);
    b = kmalloc(64);
    kfree(a);
    kfree(b);
    twice_row(a, "a block freed twice is refused while it waits on the processor's stack");
    host_cpu = 1;
    twice_row(a, "and on another processor's");
    host_cpu = 0;
    settle();
    twice_row(a, "and on its page's list");
    a = kmalloc(64);
    ((struct free_block *)a)->mark = block_mark(a);
    klogs = 0;
    kfree(a);
    CHECK(klogs == 0 && live(2) == 1, "a block in use that has the mark in it is freed");
    kfree((char *)keep + 16);
    CHECK(klogs == 1 && live(2) == 1, "a pointer into a block is refused");
    kfree(keep);
    CHECK(klogs == 1 && live(2) == 0, "and the block itself is freed");
    settle();
    cpu_table[0].online = cpu_table[1].online = 0;
}

/** Exercise every class, with a separate mass free of 64-byte blocks. */
static void class_rows(void)
{
    struct kheap_class info;
    uint32_t cls;

    for (cls = 0; cls < KHEAP_CLASSES; cls++) {
        kheap_class(cls, &info);
        class_row(cls, 5u * info.per_page + 8u * class_batch[cls]);
    }
    class_row(2, MASS_BLOCKS);
}

/**
 * Run the rows of the reserve on the small region, then the guard, ends, size
 * and region rows; the count of failures, at most 255.
 *
 * The region gives single pages every page below the reserve and none of it.
 * With the free pages scattered one in two, as a cache leaves them, no run of
 * two remains below the reserve, a run of 256 pages comes from the reserve
 * sixteen times and the seventeenth is refused, one given back lets another
 * come, and the runs given back keep the reserve closed to single pages. A
 * large object of `kmalloc` beside the scatter comes from the reserve too, and
 * its `kfree` gives the run back and keeps the reserve closed, so that the two
 * ways pages leave the heap agree. `kalloc_pages_try` logs no refusal, since
 * its callers go on with less. With room below the reserve, a large run is
 * taken there and the reserve stays whole. A shortage of frames inside a
 * reserve run gives the run back: the allocation is refused, and once frames
 * are there again the same run serves.
 */
int main(int argc, char **argv)
{
    unsigned n, i, k;
    void *runs[KHEAP_RUNS + 1];

    if (argc == 2 && __builtin_strcmp(argv[1], "--class-only") == 0) {
        class_rows();
        return fails > 255 ? 255 : fails;
    }
    /* The reserve is closed to single pages from the start. */
    start_small();
    n = take_singles();
    CHECK(n == OPEN_PAGES, "single pages fill the region up to the reserve and no further");
    give_singles(n);
    CHECK(frames_out == 0, "and every frame went back");

    /* The free pages scattered one in two, as a cache leaves them. */
    start_small();
    n = take_singles();
    for (i = 0; i < n; i += 2) {
        kfree_pages(singles[i], 1);
        singles[i] = 0;
    }
    CHECK(kalloc_pages(2, 0) == 0, "no run of two remains among the scattered pages");
    for (k = 0; k <= KHEAP_RUNS; k++) {
        runs[k] = kalloc_pages(KHEAP_RUN_PAGES, 0);
    }
    for (k = 0; k < KHEAP_RUNS; k++) {
        unsigned j;

        CHECK(runs[k] != 0, "a run of 256 pages comes from the reserve beside the scatter");
        CHECK(runs[k] == 0 || (uintptr_t)runs[k] >= RESERVE_BASE, "and lies in the reserve");
        for (j = 0; j < k; j++) {
            uintptr_t a = (uintptr_t)runs[k], b = (uintptr_t)runs[j];

            CHECK(a >= b + KHEAP_RUN_PAGES * PAGE_SIZE || b >= a + KHEAP_RUN_PAGES * PAGE_SIZE,
                  "and apart from every other run");
        }
    }
    CHECK(runs[KHEAP_RUNS] == 0, "the seventeenth run is refused");
    kfree_pages(runs[3], KHEAP_RUN_PAGES);
    runs[3] = kalloc_pages(KHEAP_RUN_PAGES, 0);
    CHECK(runs[3] != 0 && (uintptr_t)runs[3] >= RESERVE_BASE, "a run given back is given again");
    for (k = 0; k < KHEAP_RUNS; k++) {
        kfree_pages(runs[k], KHEAP_RUN_PAGES);
    }
    /* A run given back keeps the reserve closed to single pages. */
    for (i = 0; i < n; i += 2) {
        singles[i] = kalloc_pages(1, 0);
    }
    CHECK(kalloc_pages(1, 0) == 0,
          "single pages still do not enter the reserve after its runs came back");
    give_singles(n);
    CHECK(frames_out == 0, "and every frame went back after the scatter");

    start_small();
    n = take_singles();
    for (i = 0; i < n; i += 2) {
        kfree_pages(singles[i], 1);
        singles[i] = 0;
    }
    {
        void *big = kmalloc(KHEAP_RUN_LEAST * PAGE_SIZE);

        CHECK(big != 0 && (uintptr_t)big >= RESERVE_BASE,
              "a large object beside the scatter comes from the reserve");
        CHECK(run_bits != 0, "taking a run");
        kfree(big);
        CHECK(run_bits == 0, "and its free gives the run back");
        for (i = 0; i < n; i += 2) {
            singles[i] = kalloc_pages(1, 0);
        }
        CHECK(kalloc_pages(1, 0) == 0, "with the reserve still closed to single pages");
    }
    give_singles(n);
    CHECK(frames_out == 0, "and every frame went back after the large object");

    refusal_rows();
    room_rows();

    /* A shortage of frames inside a reserve run gives the run back. */
    start_small();
    n = take_singles();
    for (i = 0; i < n; i += 2) {
        kfree_pages(singles[i], 1);
        singles[i] = 0;
    }
    frame_limit = frames_out + 100;
    CHECK(kalloc_pages(KHEAP_RUN_PAGES, 0) == 0, "a run the frames cannot fill is refused");
    CHECK(run_bits == 0, "and its run is given back");
    frame_limit = 0xffffffffu;
    runs[0] = kalloc_pages(KHEAP_RUN_PAGES, 0);
    CHECK(runs[0] != 0 && (uintptr_t)runs[0] >= RESERVE_BASE,
          "and comes once the frames are there");
    kfree_pages(runs[0], KHEAP_RUN_PAGES);
    give_singles(n);
    CHECK(frames_out == 0, "and every frame went back after the shortage");
    guard_rows();
    kept_rows();
    lazy_rows();
    guarded_lazy_rows();
    ends_rows();
    size_rows();
    region_rows();
    spill_rows();
    watch_rows();
    waiting_rows();
    stack_rows();
    last_block_rows();
    mark_rows();
    class_rows();
    if (fails == 0) {
        printf("kheap_hosttest: PASS\n");
    }
    return fails > 255 ? 255 : fails;
}
