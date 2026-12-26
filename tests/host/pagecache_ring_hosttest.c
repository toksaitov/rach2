/**
 * pagecache_ring_hosttest.c: the slots of rach2/sys/mm/pagecache.c against
 * the lookups of a compile on a KRFFS disk root.
 *
 * host-deps:
 *
 * A lookup on a KRFFS volume reads the header of every node in the ring
 * (`krffs_find_child_err`), and on a disk root each of those reads goes through
 * the page cache. A compile on such a root needs the ring's header pages and
 * its own pages resident together; when they do not fit, every lookup
 * refills the cache from the disk.
 *
 * The test models that on a count, at the slots that the kernel's
 * `pc_slots_for` gives the machine of machine.selfbuild.kernel, 128 MiB. The
 * headers of os-real's ring are on 1686 pages as staged, and on some 3831
 * once the kernel's build has copied its tree there and compiled it, 2145 of
 * them the build's; the compile has 560 pages of its own. An eighth of that
 * machine's memory, which was the bound once, holds the staged ring beside
 * them, and not the ring with the build's nodes. A round is the compile's
 * pages and then two lookups, each reading every header page in ring order;
 * the first round fills the cache, and the rows count the pages the next
 * three read from the backing. At the machine's slots they must read none.
 * Two control rows run the same rounds at the old bound: without the build's
 * nodes they read none, and with them every round reads the ring again, so
 * the model does show the fault.
 *
 * The other rows are of `pc_slots_for` alone: a small machine, one whose
 * pool is short, a large one, and one with next to nothing.
 *
 * Built with PAGECACHE_HOSTTEST and the slots pagecache.h sets, it includes
 * pagecache.c whole; the backing is a function that stamps each page with
 * its number.
 */
#define PAGECACHE_HOSTTEST

/* The hash rebuild panics when its table has no empty entry, which the
 * sizes make impossible; the stub below traps, which fails the test. */
void k_panic(const char *s);

#include "mm/pagecache.c"

extern int printf(const char *fmt, ...);

/** The kernel's panic: stop the test with a trap. */
void k_panic(const char *s)
{
    (void)s;
    __builtin_trap();
}

/* The ring's header pages once the build's nodes are in it, the build's
 * share of them, and the compile's own pages. */
#define RING_PAGES  3831u
#define BUILD_PAGES 2145u
#define HOT_PAGES   560u
/* The machine's caches' target and its DMA pool, in frames, on i686, whose
 * figures are the smaller, and the slots of the control rows, half the
 * target. */
#define TARGET      7393u
#define POOL        13221u
#define OLD_SLOTS   (TARGET / 2u)
/* A round to fill the cache, then the rounds that are counted. */
#define ROUNDS      4u

static int fails;
static uint32_t unserved;

/** Count a failed check and print `what`. */
static void check(int ok, const char *what)
{
    if (!ok) {
        fails++;
        printf("pagecache_ring_hosttest: FAIL: %s\n", what);
    }
}

/** The backing's read: stamp the page's number in its first byte. */
static int backing_read(uint32_t disk_off, void *page)
{
    ((uint8_t *)page)[0] = (uint8_t)(disk_off / PC_PAGE_SIZE);
    return 0;
}

/** The backing's write, which keeps nothing and succeeds. */
static int backing_write(uint32_t disk_off, const void *pages, uint32_t count)
{
    (void)disk_off;
    (void)pages;
    (void)count;
    return 0;
}

/** Stand in for a read through the window: fault page `p` in, counting a
 *  fault the cache did not serve in `unserved`. */
static void touch(uint32_t p)
{
    if (pc_fault(PCWIN_BASE + p * PC_PAGE_SIZE, 0) != 1) {
        unserved++;
    }
}

/** One round of a compile over a ring of `ring` header pages: the compile's
 *  own pages, which lie after the ring, and two lookups. */
static void compile_round(uint32_t ring)
{
    uint32_t p, walk;

    for (p = ring; p < ring + HOT_PAGES; p++) {
        touch(p);
    }
    for (walk = 0; walk < 2; walk++) {
        for (p = 0; p < ring; p++) {
            touch(p);
        }
    }
}

/** The pages the rounds after the first read from the backing, on a fresh
 *  cache of `slots` slots, at most PC_SLOTS. */
static uint32_t fills_once_warm(uint32_t ring, uint32_t slots)
{
    uint32_t round, before;

    init_pagecache();
    pc_set_backing(backing_read, backing_write, 0, (ring + HOT_PAGES) * PC_PAGE_SIZE);
    pc_set_capacity(slots);
    compile_round(ring);
    before = pc_stat_reads();
    for (round = 1; round < ROUNDS; round++) {
        compile_round(ring);
    }
    return pc_stat_reads() - before;
}

/** Run the row at the machine's slots, the two control rows at the old bound
 *  and the rows of `pc_slots_for`, and print the counts. Returns 0 when
 *  every check passed and 1 otherwise. */
int main(void)
{
    uint32_t slots = pc_slots_for(TARGET, POOL);
    uint32_t now = fills_once_warm(RING_PAGES, slots);
    uint32_t old_without = fills_once_warm(RING_PAGES - BUILD_PAGES, OLD_SLOTS);
    uint32_t old_with = fills_once_warm(RING_PAGES, OLD_SLOTS);

    check(unserved == 0, "every page of the model is served");
    check(old_without == 0, "at the old bound the staged ring fits beside a compile");
    check(old_with >= (ROUNDS - 1u) * RING_PAGES,
          "and with the build's nodes every round reads the ring from the disk again");
    check(now == 0,
          "at the machine's slots a compile's lookups over the ring with the build's nodes read "
          "nothing from the disk once warm");
    check(pc_slots_for(1250, 5000) == 1250, "a small machine's slots are the caches' target");
    check(pc_slots_for(1u << 20, 9000) == 4500, "and never more than half the DMA pool");
    check(pc_slots_for(1u << 20, 16384) == PC_SLOTS, "a whole pool's half is PC_SLOTS");
    check(pc_slots_for(1u << 20, 1u << 20) == PC_SLOTS, "which no machine's slots pass");
    check(pc_slots_for(0, 1) == 1, "and every machine has one");
    printf("pagecache_ring_hosttest: fills once warm: %u at %u slots, %u and %u at %u slots "
           "without and with the build's nodes\n",
           now, slots, old_without, old_with, OLD_SLOTS);
    if (fails == 0) {
        printf("pagecache_ring_hosttest: result: pass: the ring's header pages and a compile's "
               "fit the page cache\n");
    }
    return fails != 0;
}
