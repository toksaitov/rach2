/*
 * bcache_cost_hosttest.c: what the buffer cache, rach2/sys/fs/bcache.c,
 * reads to serve a get, to choose a victim and to sync, and where it stops
 * growing.
 *
 * host-deps: rach2/sys/fs/bcache.c rach2/sys/block/chain.c
 * host-deps: rach2/sys/lib/kstring.c
 * host-deps: rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/blockmax_host.c
 * host-deps: tests/host/compat/pressure_host.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/mutex_none.c tests/host/compat/kirq_on.c
 * host-deps: tests/host/compat/psi_none.c tests/host/compat/atomic_host.c
 *
 * The cache counts every buffer a walk of one of its lists reads
 * (`bcache_stat_visits`), and these rows hold that count under bounds that
 * are the same on every machine. With sixteen thousand buffers, a walk of
 * the whole cache on each get or each run written would be most of what a
 * write costs. The hold rules read the caller's own holds, the victim is
 * the head of the release order, and a sync gathers the lowest dirty
 * blocks, 16 or more a walk. Each row that measures the count also requires
 * it to be at least the reads the row names, since a counter that counted
 * nothing would pass every upper bound.
 *
 * The rows run on a cache of 1024 buffers keyed to consecutive blocks of one
 * device, which the index keeps in buckets of their own, so a lookup reads
 * its own buffer and no other. A hit with three buffers held reads the three
 * and its own; a miss reads the head of the release order and the bucket its
 * victim leaves; a release reads the caller's holds as far as the buffer it
 * lets go of. So a hit and its release read at least five buffers, and a miss
 * and its release at least three. The bound is eight buffers for a get and
 * its release, where one walk of the cache is 1024.
 *
 * A sync reads the dirty buffers and not the cache, since they are on a list
 * of their own; a small file's write syncs about nine times, so a sync that
 * walked the cache would read it nine times over. A sync of 1024 dirty
 * blocks, on a device that takes eight blocks a request, gathers them all in
 * one walk into a batch the heap gives it, sorted in a heap where a block
 * takes at most ten steps to go in and ten to come out in order; it walks
 * the list once more for its pass over the firsts, and reads each block a
 * few times more, for its lookup in the batch, its place in a run and its
 * hold across the request. The walk goes from the earliest dirtied, and the
 * row dirties the highest block first, so a batch kept by insertion sort
 * would shift the whole batch for each. The bound allows four
 * walks of the cache, eight reads a block and the heap's steps, where
 * batches of 128 would take 43940 and an insertion sort half a million, and
 * the count must be at least the two walks' 2048 reads.
 *
 * Without room in the heap the sync gathers 16 blocks a walk on its stack,
 * which a write-back through a loop device has once for each device: one
 * walk for each batch, in a list 16 shorter after each, and four steps of
 * the heap a block each way. The bound allows those walks, four walks of
 * the cache, eight reads a block and the steps, which a walk for every run
 * of eight written would pass, and the count must be at least the walks'
 * reads: 1024 for the firsts and 1024, 1008 and so on down to 16 for the
 * batches. A sync of eight dirty blocks in a full cache of 1024 reads the
 * eight, at most twelve times each, where a walk of the cache is 1024 reads.
 *
 * The tree row stands for a sync of a tree of small files: 64 blocks written
 * last, as inode tables, each naming the blocks of 15 owners, one block each,
 * dirtied before them and filling the rest of the cache, synced one table
 * block at a time. The look for what each waits for reads the shared dirty
 * blocks and its own owners' (`bcache_sync_owners`), some 19 reads, and a
 * table block's sync makes a few looks; a look that walked every dirty block
 * read 35488 in all. The bound is eight looks of 19 reads a table block, and
 * the count must be at least the 960 owners' blocks.
 *
 * The neighbour row stands for a volume on a loop device that keeps the cache
 * past the background threshold while the flusher writes the disk under it
 * back: eight blocks of one device go dirty, eight of another, and then as many
 * of the first as fill the cache. A write-back of the first device's eight
 * oldest, and then one of the other device, each read those eight, at most
 * twelve times each. A walk of every dirty buffer is 1024 reads, and a turn of
 * the flusher makes hundreds of such write-backs under `wb_lock`.
 *
 * A buffer is a page of the kernel heap, whose region on i686 is 256 MiB
 * whatever the machine's memory, and on a machine of more than 2 GiB the
 * caches' memory share is larger than the heap. The cap row stands for a
 * machine of 3 GiB, writes past half the heap's pages, and requires the
 * cache to stop there and make room by writing its oldest buffers back. The
 * last row does the same with a heap whose region is a quarter of that,
 * standing for a region the boot sized otherwise, as it sizes x86-64's from
 * the memory: the cap is half of whatever region the heap has.
 *
 * No hosted headers, as in bcache_hosttest.c: the kernel headers define the
 * fixed-width types, and the libc calls used here are declared by hand. The
 * device keeps no bytes; no row reads data.
 */

#include "../../rach2/sys/fs/bcache.h"
#include "../../rach2/sys/mm/kheap.h"
#include "../../rach2/sys/mm/paging.h"
#include "../../rach2/sys/proc/process.h"

extern int printf(const char *fmt, ...);
extern void _exit(int status);

/* The caches' memory target, in frames, that the pressure stub reports. */
extern uint32_t host_cache_target;
/* The heap's region in pages, which the stand-in heap reports. */
extern uint32_t kheap_host_region_pages;
/* The largest allocation the stand-in heap grants, in bytes, or 0. */
extern unsigned long kheap_host_largest;

/* The cache the cost rows fill, and the most a get and its release may read. */
#define CACHE_BUFFERS 1024u
#define GET_MOST      8u
/* The least a hit with three buffers held and its release read, and the least
 * a miss and its release read. */
#define HIT_LEAST     5u
#define MISS_LEAST    3u
/* The most a sync of CACHE_BUFFERS dirty blocks may read with a batch of
 * them all: four walks of the cache, eight reads a block, and ten steps of
 * the heap for each block going in and ten coming out. The least is its two
 * walks of the dirty list, one for the firsts and the one that gathers; the
 * walks after the writes find the list empty. */
#define SYNC_MOST     (CACHE_BUFFERS * (4u + 8u + 2u * 10u))
#define SYNC_LEAST    (CACHE_BUFFERS * 2u)
/* Such a sync in batches of STACK_BATCH, bcache.c's SYNC_BATCH, walks the
 * dirty list once for each batch, a list that much shorter each time, 1024
 * down to 16: BATCH_READS. The most it may read is those, four walks of the
 * cache, eight reads a block, and HEAP_STEPS steps for each block a walk
 * reads into the batch and for each it takes out in order; a walk for each
 * run of eight would pass it. The least is BATCH_READS and the walk for the
 * firsts. */
#define STACK_BATCH   16u
#define BATCH_READS   ((CACHE_BUFFERS / STACK_BATCH) * (CACHE_BUFFERS + STACK_BATCH) / 2u)
#define HEAP_STEPS    4u
#define BATCH_MOST    (BATCH_READS + 12u * CACHE_BUFFERS + HEAP_STEPS * (BATCH_READS + CACHE_BUFFERS))
#define BATCH_LEAST   (CACHE_BUFFERS + BATCH_READS)
/* A sync of a full cache with FEW_DIRTY dirty blocks reads the dirty ones,
 * at most twelve times each: its walks of the dirty buffers and its reads of
 * each block to write it. It reads them at least twice, once for the pass
 * over the firsts and once for the batch it writes. */
#define FEW_DIRTY     8u
#define FEW_MOST      (12u * FEW_DIRTY)
#define FEW_LEAST     (2u * FEW_DIRTY)
/* The tree row: TREE_TABLES blocks written last, 0 to 63, each naming the
 * blocks of TREE_OWNERS owners, one block each, which fill the rest of the
 * cache; each table block is synced alone. A look for what one waits for
 * reads its owners' blocks, about TREE_LOOK reads a look, and a table
 * block's sync makes a few looks; a walk of every dirty block for each look
 * would read the cache's 1024 blocks several times for each table block. */
#define TREE_TABLES   64u
#define TREE_OWNERS   15u
#define TREE_LOOK     (TREE_OWNERS + 4u)
#define TREE_MOST     (TREE_TABLES * 8u * TREE_LOOK)
#define TREE_LEAST    (TREE_TABLES * TREE_OWNERS)
/* What the ATA disk takes in one request: a run of eight blocks. */
#define RUN_SECTORS   64u
/* The cap: half the kernel heap's pages. The cap row writes PAST_SHARE
 * blocks beyond it, and the device has room for them. */
#define HEAP_SHARE    ((KHEAP_FLOOR / PAGE_SIZE) / 2u)
/* A heap of a quarter of i686's region, and its cap. */
#define SMALL_REGION  (KHEAP_FLOOR / PAGE_SIZE / 4u)
#define SMALL_SHARE   (SMALL_REGION / 2u)
#define PAST_SHARE    256u
#define DISK_BLOCKS   (HEAP_SHARE + PAST_SHARE)
#define DISK_SECTORS  ((uint64_t)DISK_BLOCKS * 8u)
/* The caches' target on a machine of 3 GiB: a quarter of its frames. */
#define TARGET_3GIB   (3u * 262144u / 4u)

process_t proc_a;
struct percpu cpu_table[NR_CPUS] = {{.current = &proc_a}};
static int fails;
static uint32_t writes_made;
static uint64_t hit_visits, miss_visits, sync_visits, batch_visits, few_visits, tree_visits;
static uint64_t old_visits, neighbour_visits;

/** Count a failed check and print `what`. */
static void check(int ok, const char *what)
{
    if (!ok) {
        fails++;
        printf("bcache_cost_hosttest: FAIL: %s\n", what);
    }
}

/** The kernel's panic: print `s` and exit with status 44. */
void k_panic(const char *s)
{
    printf("bcache_cost_hosttest: unexpected panic: %s\n", s);
    _exit(44);
}

/** The caller holds no namespace lock. */
int vfs_ns_held_by_caller(void)
{
    return 0;
}

/** A device write failed, which no row expects. */
void vfs_device_failed(block_device_t *dev, uint64_t lba, int rc)
{
    (void)dev;
    (void)lba;
    (void)rc;
    check(0, "no write fails in these rows");
}

/** The kernel log; the records are dropped. */
void klog(int level, const char *sys, const char *fmt, ...)
{
    (void)level;
    (void)sys;
    (void)fmt;
}

/** Make `wq` an empty wait queue. */
void wait_queue_init(wait_queue_t *wq)
{
    __builtin_memset(wq, 0, sizeof(*wq));
}

/** Wake no one: no process waits here. */
void wq_wake_all(wait_queue_t *wq)
{
    (void)wq;
}

/** The wake of a waker that holds a spinlock, which, as `wq_wake_all`
 *  here, has nobody to wake. */
void wq_wake_all_deferred(wait_queue_t *wq, uint64_t *cpus)
{
    (void)wq;
    (void)cpus;
}

/** Interrupt no processor: the test runs on one. */
void sched_kick_cpus(uint64_t cpus)
{
    (void)cpus;
}

/** The killable wait, which no row kills: the uninterruptible one. */
int wq_wait_event_killable(wait_queue_t *wq, wq_cond_fn cond, void *arg, const char *name)
{
    (void)name;
    return wq_wait_event_nointr(wq, cond, arg);
}

/** The sleeping wait, which fails the test and exits with status 1: one
 *  process runs here, so a wait would never end. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    (void)cond;
    (void)arg;
    printf("bcache_cost_hosttest: FAIL: a row reached the sleeping wait\n");
    _exit(1);
    return 0;
}

/** The device's read, which moves no bytes and succeeds. */
static int disk_read(block_device_t *d, uint64_t lba, uint32_t count, void *buf)
{
    (void)d;
    (void)lba;
    (void)count;
    (void)buf;
    return 0;
}

/** The device's write, which keeps no bytes, counts the request in
 *  `writes_made`, and succeeds. */
static int disk_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    (void)d;
    (void)lba;
    (void)count;
    (void)buf;
    writes_made++;
    return 0;
}

/* The members in order, as in bcache_hosttest.c: the sector size, the count,
 * the flags, the deadline's period and its periods, the most sectors a
 * request moves, the two polled calls, the two a sleeping device has, the
 * device this one's bytes live on, and the driver's own pointer. */
static block_device_t disk = {.sector_size = 512,
                              .sector_count = DISK_SECTORS,
                              .flags = BLOCK_FAULT_SAFE,
                              .max_sectors = RUN_SECTORS,
                              .read = disk_read,
                              .write = disk_write};
/* The device whose dirty blocks are few beside those of `disk`. */
static block_device_t neighbour = {.sector_size = 512,
                                   .sector_count = DISK_SECTORS,
                                   .flags = BLOCK_FAULT_SAFE,
                                   .max_sectors = RUN_SECTORS,
                                   .read = disk_read,
                                   .write = disk_write};

/** A block request, made here by calling the device's polled read or write
 *  directly, in place of the kernel's request pool. */
int block_request(block_device_t *device, int write, uint64_t lba, uint32_t count, void *data)
{
    if (write) {
        return device->write(device, lba, count, data);
    }
    return device->read(device, lba, count, data);
}

/** Key `count` blocks of `dev` from `first` on with the blank get, each
 *  released at once, dirty when `dirty` is set. */
static void key_blocks_of(block_device_t *dev, uint64_t first, uint64_t count, int dirty)
{
    uint64_t i;

    for (i = first; i < first + count; i++) {
        struct bbuf *b = bcache_get_blank(dev, i);

        if (!b) {
            check(0, "a blank get is served");
            return;
        }
        if (dirty) {
            bcache_dirty(b);
        }
        bcache_release(b);
    }
}

/** `key_blocks_of` the disk of most rows. */
static void key_blocks(uint64_t first, uint64_t count, int dirty)
{
    key_blocks_of(&disk, first, count, dirty);
}

/** Fill the cache with blocks 0 to 1023, and measure a get and release of
 *  block 1023 while blocks 0, 1 and 2 are held. */
static void hit_row(void)
{
    struct bbuf *held[3];
    struct bbuf *b;
    uint64_t before;
    int i;

    bcache_set_limit(CACHE_BUFFERS);
    key_blocks(0, CACHE_BUFFERS, 0);
    check(bcache_resident() == CACHE_BUFFERS, "the rows have a cache of 1024 buffers");
    for (i = 0; i < 3; i++) {
        held[i] = bcache_get(&disk, (uint64_t)i);
        check(held[i] != 0, "a held block is a hit");
    }
    before = bcache_stat_visits();
    b = bcache_get(&disk, CACHE_BUFFERS - 1u);
    if (b) {
        bcache_release(b);
    }
    hit_visits = bcache_stat_visits() - before;
    check(b != 0 && hit_visits <= GET_MOST,
          "a hit with three buffers held reads its holds and its own buffer, not the cache");
    check(hit_visits >= HIT_LEAST, "the counter counts the buffers a hit and its release read");
    for (i = 2; i >= 0; i--) {
        if (held[i]) {
            bcache_release(held[i]);
        }
    }
}

/** Measure a miss for each buffer of the full cache: blocks 1024 to 2047,
 *  each taking the least recently released buffer. */
static void miss_row(void)
{
    uint64_t before = bcache_stat_visits();

    key_blocks(CACHE_BUFFERS, CACHE_BUFFERS, 0);
    miss_visits = bcache_stat_visits() - before;
    check(bcache_resident() == CACHE_BUFFERS, "the misses reuse the cache's buffers");
    check(miss_visits <= (uint64_t)GET_MOST * CACHE_BUFFERS,
          "a miss on a full cache reads the head of the release order, not the cache");
    check(miss_visits >= (uint64_t)MISS_LEAST * CACHE_BUFFERS,
          "the counter counts the buffers each miss and its release read");
}

/** Dirty the disk's blocks CACHE_BUFFERS - 1 to 0, in that order. */
static void dirty_downwards(void)
{
    uint32_t block = CACHE_BUFFERS;

    while (block--) {
        key_blocks(block, 1, 1);
    }
}

/** Measure a sync of a cache whose every buffer is dirty, blocks 0 to 1023. */
static void sync_row(void)
{
    uint64_t before;

    check(bcache_invalidate(&disk) == 0, "the cache is emptied for the sync");
    dirty_downwards();
    writes_made = 0;
    before = bcache_stat_visits();
    check(bcache_sync(&disk) == 0, "the sync writes every dirty block");
    sync_visits = bcache_stat_visits() - before;
    check(writes_made == CACHE_BUFFERS / 8u, "in runs of eight blocks");
    check(sync_visits <= SYNC_MOST,
          "a sync gathers its dirty blocks in one walk and sorts them in a heap");
    check(sync_visits >= SYNC_LEAST, "the counter counts the sync's two walks of the dirty list");
}

/** As `sync_row`, with a heap that grants nothing longer than a page, so the
 *  sync gathers its batches on its stack. */
static void batch_row(void)
{
    uint64_t before;

    check(bcache_invalidate(&disk) == 0, "the cache is emptied for the batched sync");
    dirty_downwards();
    writes_made = 0;
    kheap_host_largest = PAGE_SIZE;
    before = bcache_stat_visits();
    check(bcache_sync(&disk) == 0, "the batched sync writes every dirty block");
    batch_visits = bcache_stat_visits() - before;
    kheap_host_largest = 0;
    check(writes_made == CACHE_BUFFERS / 8u, "in runs of eight blocks, batched");
    check(batch_visits <= BATCH_MOST,
          "without room for one batch, a sync reads the cache once for each 16 dirty blocks, "
          "not once for each run, and sorts each batch in a heap");
    check(batch_visits >= BATCH_LEAST,
          "the counter counts the batched sync's walks of the dirty list");
}

/** Measure a sync of a full cache of clean blocks 0 to 1015 and dirty
 *  blocks 2048 to 2055. */
static void few_row(void)
{
    uint64_t before;

    check(bcache_invalidate(&disk) == 0, "the cache is emptied for the few dirty blocks");
    key_blocks(0, CACHE_BUFFERS - FEW_DIRTY, 0);
    key_blocks(2u * CACHE_BUFFERS, FEW_DIRTY, 1);
    check(bcache_resident() == CACHE_BUFFERS, "the cache is full");
    writes_made = 0;
    before = bcache_stat_visits();
    check(bcache_sync(&disk) == 0, "the sync writes the dirty blocks");
    few_visits = bcache_stat_visits() - before;
    check(writes_made == 1, "in one run of eight blocks");
    check(few_visits <= FEW_MOST,
          "a sync of a full cache with eight dirty blocks reads the eight, not the cache");
    check(few_visits >= FEW_LEAST, "the counter counts the sync's two walks of the eight");
}

/** Measure two write-backs in a cache whose every buffer is dirty: of the
 *  disk's FEW_DIRTY oldest blocks, and of its neighbour's FEW_DIRTY. */
static void neighbour_row(void)
{
    uint64_t before, since;

    check(bcache_invalidate(&disk) == 0, "the cache is emptied for the two devices");
    key_blocks(0, FEW_DIRTY, 1);
    since = bcache_marks();
    key_blocks_of(&neighbour, 0, FEW_DIRTY, 1);
    key_blocks(2u * CACHE_BUFFERS, CACHE_BUFFERS - 2u * FEW_DIRTY, 1);
    check(bcache_dirty_count() == CACHE_BUFFERS, "every buffer of the cache is dirty");
    writes_made = 0;
    before = bcache_stat_visits();
    check(bcache_writeback(&disk, since) == 0, "the oldest blocks are written back");
    old_visits = bcache_stat_visits() - before;
    check(writes_made == 1 && bcache_dirty_count() == CACHE_BUFFERS - FEW_DIRTY,
          "in one run, and none of the later ones");
    check(old_visits <= FEW_MOST, "a write-back of the oldest blocks reads no later one");
    check(old_visits >= FEW_LEAST, "the counter counts the write-back's walks of the oldest");
    before = bcache_stat_visits();
    check(bcache_writeback(&neighbour, bcache_marks()) == 0, "the neighbour is written back");
    neighbour_visits = bcache_stat_visits() - before;
    check(writes_made == 2 && bcache_dirty_count() == CACHE_BUFFERS - 2u * FEW_DIRTY,
          "in one run, and none of the disk's");
    check(neighbour_visits <= FEW_MOST, "a write-back of one device reads no block of another");
    check(neighbour_visits >= FEW_LEAST, "the counter counts the walks of the neighbour's");
    check(bcache_sync(&disk) == 0 && bcache_dirty_count() == 0 &&
              bcache_invalidate(&neighbour) == 0,
          "the rest is written, and the neighbour leaves the cache");
}

/** Whether `blk` is a table block of the tree row. */
static int tree_last(void *arg, uint64_t blk)
{
    (void)arg;
    return blk < TREE_TABLES;
}

/** Whether the table block `blk` names the blocks of `owner`: its own
 *  TREE_OWNERS owners' and the shared ones. */
static int tree_names(void *arg, uint64_t blk, uint64_t owner)
{
    (void)arg;
    return owner == 0 || (owner - 1u) / TREE_OWNERS == blk;
}

/** The owners the table block `blk` names, from `*first` on. */
static int tree_owners(void *arg, uint64_t blk, uint64_t *first, uint64_t *count)
{
    (void)arg;
    *first = blk * TREE_OWNERS + 1u;
    *count = TREE_OWNERS;
    return 1;
}

/** Measure the syncs, one at a time, of TREE_TABLES table blocks dirtied
 *  after the blocks of the owners they name, which fill the rest of the
 *  cache: blocks 64 to 1023, one owner each, 1 to 960. */
static void tree_row(void)
{
    uint64_t before, i;
    int rc = 0;

    check(bcache_invalidate(&disk) == 0, "the cache is emptied for the tree");
    bcache_sync_last(&disk, tree_last, tree_names, 0);
    bcache_sync_owners(&disk, tree_owners);
    for (i = TREE_TABLES; i < CACHE_BUFFERS; i++) {
        struct bbuf *b = bcache_get_blank(&disk, i);

        if (!b) {
            check(0, "a blank get of the tree is served");
            return;
        }
        bcache_dirty_owned(b, i - TREE_TABLES + 1u);
        bcache_release(b);
    }
    key_blocks(0, TREE_TABLES, 1);
    before = bcache_stat_visits();
    for (i = 0; i < TREE_TABLES; i++) {
        rc = rc != 0 ? rc : bcache_sync_block(&disk, i);
    }
    tree_visits = bcache_stat_visits() - before;
    check(rc == 0 && bcache_dirty_count() == 0,
          "each table block's sync writes its owners' blocks and it, and so every block");
    check(tree_visits <= TREE_MOST,
          "a table block's sync reads its own owners' blocks, not every dirty block");
    check(tree_visits >= TREE_LEAST, "the counter counts the owners' blocks the looks read");
    bcache_sync_last(&disk, 0, 0, 0);
}

/** Write every block of the device through the cache, on a machine whose
 *  memory share is three times the cap, and require the cache to stop at
 *  the cap. */
static void cap_row(void)
{
    host_cache_target = TARGET_3GIB;
    bcache_set_limit(0);
    writes_made = 0;
    key_blocks(0, DISK_BLOCKS, 1);
    check(bcache_resident() == HEAP_SHARE,
          "a machine whose memory share passes the kernel heap has a cache of half the heap's "
          "pages");
    check(writes_made == PAST_SHARE,
          "and the blocks written past it make room by writing the oldest back");
    host_cache_target = 128;
}

/** As `cap_row`, on a heap of a quarter of the region, after the cache is
 *  emptied: the cap is half of what the heap has, not of i686's region. */
static void region_row(void)
{
    uint32_t written = 0;

    check(bcache_sync(&disk) == 0 && bcache_invalidate(&disk) == 0 &&
              bcache_shrink(0xFFFFFFFFu, 0, &written) == HEAP_SHARE && bcache_resident() == 0,
          "the cache is emptied and its buffers given back for a heap of another size");
    kheap_host_region_pages = SMALL_REGION;
    host_cache_target = TARGET_3GIB;
    writes_made = 0;
    key_blocks(0, SMALL_SHARE + PAST_SHARE, 1);
    check(bcache_resident() == SMALL_SHARE,
          "a heap of another size has a cache of half its own pages");
    check(writes_made == PAST_SHARE,
          "and the blocks written past that make room by writing the oldest back");
    host_cache_target = 128;
    kheap_host_region_pages = KHEAP_FLOOR / PAGE_SIZE;
}

/** One thread here, with no lock to pass and nothing to switch to. */
void sched_service_point(void)
{}

/** Run the rows in order, each on the cache the one before it left, and
 *  print the counts. Returns 0 when every check passed and 1 otherwise. */
int main(void)
{
    proc_a.pid = 1;
    hit_row();
    miss_row();
    sync_row();
    batch_row();
    few_row();
    neighbour_row();
    tree_row();
    cap_row();
    region_row();
    printf("bcache_cost_hosttest: visits: a hit %llu, 1024 misses %llu, a sync of 1024 blocks "
           "%llu, batched %llu, a sync of 8 of 1024 %llu, 64 table blocks synced alone %llu, "
           "a write-back of the 8 oldest of 1024 %llu, one of a neighbour's 8 %llu\n",
           (unsigned long long)hit_visits, (unsigned long long)miss_visits,
           (unsigned long long)sync_visits, (unsigned long long)batch_visits,
           (unsigned long long)few_visits, (unsigned long long)tree_visits,
           (unsigned long long)old_visits, (unsigned long long)neighbour_visits);
    if (fails == 0) {
        printf("bcache_cost_hosttest: result: pass: a get, a victim and a sync read what they "
               "need, and the cache stops at half the heap\n");
    }
    return fails != 0;
}

/** The service point, as the kernel's with interrupts on: the code under
 * test runs with them on here. */
void sched_give_way(void)
{
    sched_service_point();
}
