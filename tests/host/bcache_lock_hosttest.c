/*
 * bcache_lock_hosttest.c: the buffer cache's write side under its own lock,
 * with host threads that dirty, write, sync, reserve and shrink one
 * device's buffers at once.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/host_threads.c tests/host/compat/psi_none.c
 * host-deps: tests/host/compat/atomic_host.c
 * host-cflags: -pthread
 *
 * The test includes rach2/sys/fs/bcache.c whole, with `current_proc` a
 * thread's own process, the spinlock an atomic exchange, the mutex an
 * atomic owner that a waiter yields the processor for, and a sleep a loop
 * that yields until its condition holds. The device keeps its blocks in
 * memory and yields
 * inside every request, as a disk's sleep lets other callers run, and in
 * its test of a block written last, which every walk of the dirty lists
 * makes for the blocks it passes, as another processor runs while a walk
 * goes on.
 *
 * Every block of the device holds one version: its number in the first and
 * last eight bytes and its low byte in every byte between. A writer takes a
 * block, checks that it holds the version the block's last holder stored,
 * stores a new one, marks the block in one of the cache's ways and lets it
 * go. The device fails the row on a write of a block whose bytes are not one
 * version, which a write of a buffer another process is changing would be,
 * and keeps the version of each block it has. A sync must leave on the
 * device every version let go before it began. At each row's end a last
 * sync leaves every block's last version on the device and the dirty lists
 * empty and whole.
 *
 * One row gives the device a journal, with which a sync has several writes on
 * the disk at once, each ended later in any order, and has a quarter of the
 * blocks kept from their places by a transaction and let go by turns: no kept
 * version may reach the device. It runs again with a device that fails some of
 * those writes, where a sync may fail, but one that answers 0 has still left
 * every version let go before it began; its threads go on until enough have
 * failed.
 *
 * Four rows drop a halted device's buffers, as its unmount does, while a write
 * chosen before the halt is on its way, and then write its block as the next
 * mount's replay would: the older bytes must not come after those. One more has
 * the device go while an older image is on its way: the device must count as
 * held until that write has ended, since its record then serves another. So
 * must a device with a write that began while the count's walk paused.
 *
 * Two rows leave a miss nothing to take but what waits for a dirty block that
 * is read in place, or for an older image on its way to the device: the miss
 * must wait for that and not fail. In four more others hold every block,
 * unchanged: the miss must have a buffer made for it, wait for a holder when
 * the heap is low, have one made all the same when it holds a block above
 * theirs and so may wait for none, and look again while the heap refuses.
 *
 * Before those, one thread plays a rival that takes a block again the moment it
 * lets it go, or changes what a block waits for at each write of it: a get, a
 * sync and a write of one block must end after a few of its turns.
 *
 * Run with RACH2_BCACHE_NO_WB set in the environment, the mutex does
 * nothing: the rows then fail, which shows that they reach what the lock
 * guards, and a walk of a dirty list whose links another thread broke goes
 * round it until the count of blocks a step's walks pass stops the test.
 */

#include "fs/bcache.h"
#include "proc/process.h"

/* Each host thread is a process of its own: `caller_pid` and the holds'
 * lists read `current_proc`, which a processor's record gives in the
 * kernel. The cache's own include of process.h finds it included. */
#undef current_proc
static __thread process_t *thread_proc;
#define current_proc thread_proc

#include "fs/bcache.c"
#include "block/writes.h"
#include "host_threads.h"

extern int printf(const char *format, ...);
extern void *calloc(unsigned long count, unsigned long size);
extern void *malloc(unsigned long n);
extern void free(void *ptr);
extern char *getenv(const char *name);
extern void abort(void);
extern int fflush(void *stream);
extern int sched_yield(void);

static int fails;

#define CHECK(cond, what)                                                                   \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            printf("bcache_lock_hosttest: FAIL: line %d: %s: %s\n", __LINE__, what, #cond); \
            fflush(0);                                                                      \
            __atomic_add_fetch(&fails, 1, __ATOMIC_SEQ_CST);                                \
        }                                                                                   \
    } while (0)

/* Set from the environment: the mutex does nothing. */
static int no_wb;

/* A deterministic clean reclaim at the release of a just-written buffer. */
static struct bbuf *reclaim_target;
static uint32_t release_reclaims;
static int release_hooks;

/* A buffer whose write another process begins when the cache's lock is next let
 * go, as at a pause of a walk (`begun_row`). */
static struct bbuf *write_begins;
static void write_begin(struct bbuf *b);

/* A first held by another process until the victim search has given way
 * sixty-four times, including the modeled sleep; every other buffer is
 * an after behind it. */
static struct bbuf *delayed_first;
static process_t delayed_proc;
static int delayed_turns;
static int irqs_off;

/* Reuse a waited buffer before the wait condition sees its release. */
static struct bbuf *reuse_target, *reuse_held;
static process_t reuse_owner, reuse_taker;
static int reuse_check;
static void reuse_progress(void);

/* A process that takes a block again at once whenever the test's waits for it,
 * or, with `rival_way`, changes a table block and one of the data blocks that
 * must go before it at each request. It stops after RIVAL_MOST takes, so that a
 * cache which lets it go on fails the row and does not hang it. */
#define RIVAL_BLK   7u
#define RIVAL_AFTER 1u
#define RIVAL_TABLE 2u
#define RIVAL_DATA  3u /* and the next */
#define RIVAL_MOST  1000
static process_t rival;
static struct bbuf *rival_held;
static int rival_on, rival_way, rival_takes;
static void rival_again(void);
static void rival_changes(void);

/* The rows of a drop beside a write (`drop_row`): set while one runs; a write
 * has come to the device, which keeps it there until the thread that drops the
 * buffers waits or has ended; and that thread's process. */
static int drop_on, drop_write, drop_waits, drop_ended;
static process_t drop_proc;
static void drop_meets_write(void);
static void busy_progress(void);

/** The kernel's panic: print the text and stop. */
void k_panic(const char *s)
{
    printf("bcache_lock_hosttest: panic: %s\n", s);
    fflush(0);
    abort();
}

/** The kernel log; the records are dropped. */
void klog(int level, const char *sys, const char *fmt, ...)
{
    (void)level;
    (void)sys;
    (void)fmt;
}

/** Take `lock` by an atomic exchange, yielding while another thread holds
 * it. The flags are unused. */
uint32_t spin_lock_irqsave(struct spinlock *lock)
{
    while (__atomic_exchange_n(&lock->locked, 1u, __ATOMIC_ACQUIRE) != 0) {
        sched_yield();
    }
    return 0;
}

/** Release `lock`. */
void spin_unlock_irqrestore(struct spinlock *lock, uint32_t flags)
{
    int reclaim = lock == &cache_spin && reclaim_target && reclaim_target->holder == -1 &&
                  !reclaim_target->dirty;
    struct bbuf *begins = lock == &cache_spin ? write_begins : 0;

    (void)flags;
    if (reclaim) {
        reclaim_target = 0;
    }
    if (begins) {
        write_begins = 0;
    }
    __atomic_store_n(&lock->locked, 0u, __ATOMIC_RELEASE);
    if (reclaim) {
        uint32_t written = 0;

        release_hooks++;
        release_reclaims += bcache_shrink(100000, 0, &written);
    }
    if (begins) {
        write_begin(begins);
    }
}

/** Take `m`, yielding while another thread holds it; a thread that holds it
 * already fails the test, as the kernel's would never wake. */
void mutex_lock(struct mutex *m)
{
    uintptr_t none = 0;

    if (no_wb) {
        return;
    }
    if (__atomic_load_n(&m->owner, __ATOMIC_ACQUIRE) == (uintptr_t)thread_proc) {
        k_panic("mutex: taken again by its holder");
    }
    while (!__atomic_compare_exchange_n(&m->owner, &none, (uintptr_t)thread_proc, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        none = 0;
        sched_yield();
    }
}

/** Give `m` back; it must be the caller's. */
void mutex_unlock(struct mutex *m)
{
    if (no_wb) {
        return;
    }
    if (__atomic_load_n(&m->owner, __ATOMIC_ACQUIRE) != (uintptr_t)thread_proc) {
        k_panic("mutex: an unlock by a thread that does not hold it");
    }
    __atomic_store_n(&m->owner, (uintptr_t)0, __ATOMIC_RELEASE);
}

/** Whether the calling thread holds `m`. */
int mutex_held(const struct mutex *m)
{
    return !no_wb && __atomic_load_n(&m->owner, __ATOMIC_ACQUIRE) == (uintptr_t)thread_proc;
}

/** Clear a wait queue. */
void wait_queue_init(wait_queue_t *wq)
{
    __builtin_memset(wq, 0, sizeof(*wq));
}

/** Advance the delayed holder at a yield or a modeled sleep. */
static void delayed_progress(void)
{
    if (delayed_first && ++delayed_turns == 64) {
        process_t *was = thread_proc;
        struct bbuf *b = delayed_first;

        delayed_first = 0;
        thread_proc = &delayed_proc;
        bcache_release(b);
        thread_proc = was;
    }
}

/** The killable wait, which no row kills: the uninterruptible one. */
int wq_wait_event_killable(wait_queue_t *wq, wq_cond_fn cond, void *arg, const char *name)
{
    (void)name;
    return wq_wait_event_nointr(wq, cond, arg);
}

/** Sleep until `cond(arg)` holds, yielding the processor meanwhile. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    CHECK(!irqs_off && !mutex_held(&wb_lock),
          "a buffer wait has interrupts on and gives the write lock up");
    if (reuse_check) {
        reuse_check = 0;
        CHECK(!cond(arg), "the original holder has not released the buffer");
        reuse_progress();
        CHECK(cond(arg), "a release ends the wait even after reuse by a lower block");
        if (!cond(arg) && reuse_held) {
            process_t *was = thread_proc;

            thread_proc = &reuse_taker;
            bcache_release(reuse_held);
            reuse_held = 0;
            thread_proc = was;
        }
    }
    if (thread_proc == &drop_proc) {
        __atomic_store_n(&drop_waits, 1, __ATOMIC_SEQ_CST);
    }
    while (!cond(arg)) {
        delayed_progress();
        busy_progress();
        rival_again();
        sched_yield();
    }
    return 0;
}

/** A wake, which nobody needs: every sleeper looks again as it yields. */
void wq_wake_all_deferred(wait_queue_t *wq, uint64_t *cpus)
{
    (void)wq;
    (void)cpus;
}

/** The same, of a waker that holds no spinlock. */
void wq_wake_all(wait_queue_t *wq)
{
    (void)wq;
}

/** The kick of the woken processors, which there are none of. */
void sched_kick_cpus(uint64_t cpus)
{
    (void)cpus;
}

/** A service point: yield. */
void sched_service_point(void)
{
    sched_yield();
}

/** Give way: yield. */
void sched_give_way(void)
{
    delayed_progress();
    busy_progress();
    sched_yield();
}

/** The interrupt flag: on except in the restricted victim row. */
int kirq_enabled(void)
{
    return !irqs_off;
}

/* The failed writes the cache records, which one row alone makes. */
static int device_failures;

/** Count a failed write the cache records. */
void vfs_device_failed(block_device_t *dev, uint64_t lba, int rc)
{
    (void)dev;
    (void)lba;
    (void)rc;
    __atomic_add_fetch(&device_failures, 1, __ATOMIC_SEQ_CST);
}

/** No caller holds a mount's lock. */
int vfs_ns_held_by_caller(void)
{
    return 0;
}

/** One device: no device is under another. */
int block_is_below(block_device_t *ancestor, block_device_t *device)
{
    (void)ancestor;
    (void)device;
    return 0;
}

/** One device: it stands under no other, at depth 0. */
int block_depth(block_device_t *device)
{
    (void)device;
    return 0;
}

/** What reclaim passed by for a short wait matters to no row here. */
void mem_reclaim_busy(void)
{}

/** The caches' target in frames, which `bcache_set_limit` overrides. */
size_t mem_cache_target(void)
{
    return 128;
}

/** The kernel heap's pages: room for any cache the rows set. */
uint32_t kheap_region_pages(void)
{
    return 65536;
}

static int heap_low;  /* less of the heap is free than the share asked of */
static int heap_full; /* the heap has no room for a buffer */

/** The pages the heap lacks of a share free: none, or one with `heap_low`. */
uint32_t kheap_lacks(uint32_t share)
{
    (void)share;
    return (uint32_t)heap_low;
}

/** A zeroed allocation, from the C library. */
void *kzalloc(size_t n)
{
    return heap_full ? 0 : calloc(1, n);
}

/** An allocation, from the C library. */
void *kmalloc(size_t n)
{
    return malloc(n);
}

/** Free what `kzalloc` or `kmalloc` gave. */
void kfree(void *p)
{
    free(p);
}

/** A buffer's page. */
void *kalloc_cache_page(void)
{
    return calloc(1, PAGE_SIZE);
}

/** `count` zeroed pages, or NULL. */
void *kalloc_pages_try(uint32_t count, uintptr_t *phys)
{
    if (phys) {
        *phys = 0;
    }
    return calloc(count, PAGE_SIZE);
}

/** The page of `bcache_refusals`, which no row asks for. */
void *kalloc_pages(uint32_t count, uintptr_t *phys)
{
    return kalloc_pages_try(count, phys);
}

/** Free pages from `kalloc_pages_try` or `kalloc_cache_page`. */
void kfree_pages(void *p, uint32_t count)
{
    (void)count;
    free(p);
}

/* The device: BLOCKS blocks in memory, taking eight a request, and the
 * version of each block its last write left, which the rows read. */
#define BLOCKS 256u
static unsigned char image[BLOCKS * BCACHE_BLOCK_BYTES];
static uint64_t on_disk[BLOCKS];
/* Every version's number is unique and taken by the block's holder, so a
 * block's versions rise: the next is taken from here. */
static uint64_t next_version;
/* The version each block's last holder stored, and the highest version of
 * it let go, which a sync that began after must leave on the device. */
static uint64_t stored[BLOCKS];
static uint64_t released[BLOCKS];
/* Writes of a block whose bytes were not one version. */
static int torn_writes;
/* The journal's row: set while it runs; the version a transaction keeps each
 * block at, or 0, which changes only under the block's hold; and the writes of
 * a kept version, the journal's own ends of a write, and the most writes one
 * sync had out. */
static int journal_row;
/* Set while the device fails one in sixteen of the several writes. */
static int failing;
static uint64_t kept_at[BLOCKS];
static int kept_writes, journal_ends, most_out;

/** The version the block at `p` holds, or ~0 when its bytes are not one
 * version: its first and last words differ, or a byte between is not the
 * low byte of the first. */
static uint64_t version_of(const unsigned char *p)
{
    uint64_t first, last;
    uint32_t i;

    __builtin_memcpy(&first, p, 8);
    __builtin_memcpy(&last, p + BCACHE_BLOCK_BYTES - 8, 8);
    if (first != last) {
        return ~(uint64_t)0;
    }
    for (i = 8; i < BCACHE_BLOCK_BYTES - 8; i++) {
        if (p[i] != (unsigned char)first) {
            return ~(uint64_t)0;
        }
    }
    return first;
}

/** Make the block at `p` version `v`, in two halves with a yield between,
 * so that a write of it meanwhile would carry half of each. */
static void version_put(unsigned char *p, uint64_t v)
{
    __builtin_memset(p + 8, (int)(unsigned char)v, BCACHE_BLOCK_BYTES / 2 - 8);
    __builtin_memcpy(p, &v, 8);
    sched_yield();
    __builtin_memset(p + BCACHE_BLOCK_BYTES / 2, (int)(unsigned char)v, BCACHE_BLOCK_BYTES / 2 - 8);
    __builtin_memcpy(p + BCACHE_BLOCK_BYTES - 8, &v, 8);
}

/** Read `count` sectors at `lba`, after a yield, as a disk's sleep. */
static int disk_read(block_device_t *d, uint64_t lba, uint32_t count, void *buf)
{
    (void)d;
    sched_yield();
    __builtin_memcpy(buf, image + lba * 512u, (size_t)count * 512u);
    return 0;
}

/** Write `count` sectors at `lba`, which are whole blocks, after a yield:
 * count a block that is not one version, and keep each block's version. */
static int disk_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    const unsigned char *p = buf;
    uint32_t i;

    (void)d;
    sched_yield();
    rival_changes();
    drop_meets_write();
    for (i = 0; i < count / BCACHE_BLOCK_SECTORS; i++) {
        uint64_t v = version_of(p + (size_t)i * BCACHE_BLOCK_BYTES);
        uint64_t blk = lba / BCACHE_BLOCK_SECTORS + i;

        if (v == ~(uint64_t)0) {
            __atomic_add_fetch(&torn_writes, 1, __ATOMIC_SEQ_CST);
            continue;
        }
        if (v != 0 && v == __atomic_load_n(&kept_at[blk], __ATOMIC_SEQ_CST)) {
            __atomic_add_fetch(&kept_writes, 1, __ATOMIC_SEQ_CST);
        }
        __atomic_store_n(&on_disk[blk], v, __ATOMIC_SEQ_CST);
    }
    __builtin_memcpy(image + lba * 512u, buf, (size_t)count * 512u);
    return 0;
}

/* The blocks a thread's walks of the dirty lists have passed in its step,
 * and the most one step may pass: a few thousand walks of at most the
 * cache's 48 buffers. A count past it is a walk that goes round a list
 * whose links another thread broke, which would never end. */
static __thread unsigned long walked;
#define WALKED_MOST 10000000ul

/**
 * The device's test of a block written last (`bcache_sync_last`), which
 * names none but yields the processor, so that each step of a walk of the
 * dirty lists, which calls it for the blocks it passes, lets the other
 * threads run in the middle of the walk.
 */
static int yield_last(void *arg, uint64_t blk)
{
    (void)arg;
    (void)blk;
    if (++walked > WALKED_MOST) {
        k_panic("a walk of the dirty lists goes round a list for ever");
    }
    sched_yield();
    return 0;
}

static block_device_t disk = {.sector_size = 512,
                              .sector_count = BLOCKS * BCACHE_BLOCK_SECTORS,
                              .flags = BLOCK_FAULT_SAFE,
                              .max_sectors = 64,
                              .read = disk_read,
                              .write = disk_write};

/** The block layer's request, done by the device's own read or write. */
int block_request(block_device_t *device, int write, uint64_t lba, uint32_t count, void *data)
{
    return write ? device->write(device, lba, count, data) : device->read(device, lba, count, data);
}

/** A request with flags: the fake device keeps no cache of its own. */
int block_request_flags(block_device_t *device, int write, uint64_t lba, uint32_t count, void *data,
                        uint32_t flags)
{
    (void)flags;
    return block_request(device, write, lba, count, data);
}

/* The calling thread's own dice for the ends of its writes. */
static __thread uint32_t dice;

/** The next throw, below `n`. */
static uint32_t throw_dice(uint32_t n)
{
    dice = dice * 1664525u + 1013904223u;
    return (dice >> 8) % n;
}

/** Several writes at once (block/writes.h), which the journal's row alone has.
 */
int block_writes_open(struct block_writes *set, block_device_t *device)
{
    __builtin_memset(set, 0, sizeof(*set));
    set->device = device;
    return journal_row;
}

/** A place and its buffer; now and then the pool has no room beside a write
 * that is out, or the heap no memory for a long one. */
int block_writes_begin(struct block_writes *set, uint64_t lba, uint32_t count, uint8_t **data)
{
    struct block_request *r;
    int place = 0;

    if (set->n == BLOCK_WRITES_MOST || (set->n && throw_dice(8) == 0)) {
        return -EAGAIN;
    }
    if (set->n == 0 && count > BLOCK_REQ_SECTORS && throw_dice(8) == 0) {
        return -ENOMEM;
    }
    while (set->out[place]) {
        place++;
    }
    r = calloc(1, sizeof(*r));
    r->page = malloc((size_t)count * BLOCK_SECTOR_SIZE);
    r->lba = lba;
    r->count = count;
    set->out[place] = r;
    set->n++;
    *data = r->page;
    sched_yield();
    return place;
}

/** Send the write, which the device takes when it ends. */
int block_writes_send(struct block_writes *set, int place, uint32_t flags)
{
    set->out[place]->flags = flags;
    if (set->n > __atomic_load_n(&most_out, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&most_out, set->n, __ATOMIC_SEQ_CST);
    }
    return 0;
}

/** End one write of the set, any of them, or none yet when the caller does not
 * wait; the device has its bytes from here on. */
int block_writes_end(struct block_writes *set, int wait, int *status)
{
    int place;

    if (set->n == 0 || (!wait && throw_dice(4) != 0)) {
        return -1;
    }
    CHECK(!wait || !mutex_held(&wb_lock), "a wait for an answer gives the write lock up");
    do {
        place = (int)throw_dice(BLOCK_WRITES_MOST);
    } while (!set->out[place]);
    *status = failing && throw_dice(16) == 0
                  ? -EIO
                  : block_request(set->device, 1, set->out[place]->lba, set->out[place]->count,
                                  set->out[place]->page);
    free(set->out[place]->page);
    free(set->out[place]);
    set->out[place] = 0;
    set->n--;
    return place;
}

/** The device's flush, which has nothing to do. */
int block_flush(block_device_t *device)
{
    (void)device;
    return 0;
}

/** The device's flags. */
uint32_t block_flags(block_device_t *device)
{
    return device->flags;
}

/** The device that takes the requests: a host device has no partition view
 * over it. */
block_device_t *block_submitter(block_device_t *dev)
{
    return dev;
}

/** The most sectors a request moves. */
uint32_t block_max_sectors(block_device_t *device)
{
    return device->max_sectors;
}

/* One thread of a row: its process, its role, its blocks, how many steps it
 * takes, and the seed of its choices. */
struct worker {
    process_t proc;
    int role;
    uint32_t first, count; /* its blocks: [first, first + count) */
    int steps;
    uint32_t seed;
};
#define ROLE_WRITER  1
#define ROLE_SYNCER  2
#define ROLE_RESERVE 3
#define ROLE_SHRINK  4
#define ROLE_READER  5
/* The blocks the readers of a row had in place. */
static int shares;

/** The next of `w`'s choices, below `n`. */
static uint32_t choose(struct worker *w, uint32_t n)
{
    w->seed = w->seed * 1103515245u + 12345u;
    return (w->seed >> 8) % n;
}

/** Raise `*at` to `v` when it is lower. */
static void raise_to(uint64_t *at, uint64_t v)
{
    uint64_t was = __atomic_load_n(at, __ATOMIC_SEQ_CST);

    while (was < v &&
           !__atomic_compare_exchange_n(at, &was, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
    }
}

/** The journal's end of a write (`bcache_journal`): the caller still holds the
 * buffer, whose bytes are those of `version`. */
static void journal_wrote(void *arg, struct bbuf *b, uint32_t sectors, uint64_t version, int rc)
{
    (void)arg;
    CHECK((rc == 0 || failing) && sectors != 0 && b->holder != -1 &&
              (version == 0 || version == b->touched),
          "the journal is told of a write whose buffer is held as it was sent");
    __atomic_add_fetch(&journal_ends, 1, __ATOMIC_SEQ_CST);
}

/** Whether block `blk` is one the journal's row changes in transactions. */
static int journal_block(uint64_t blk)
{
    return journal_row && blk % 4 == 3;
}

/** One step of a writer on a transaction's block: keep a new version of it from
 * its place, or let the one it keeps go there. */
static void journal_step(uint64_t blk)
{
    struct bbuf *b = bcache_get(&disk, blk);
    uint64_t v;

    CHECK(b != 0 || failing, "a transaction's get finds a buffer");
    if (!b) {
        return;
    }
    CHECK(version_of(b->data) == __atomic_load_n(&stored[blk], __ATOMIC_SEQ_CST),
          "a transaction's block holds the version its last holder stored");
    if (kept_at[blk]) {
        __atomic_store_n(&kept_at[blk], 0, __ATOMIC_SEQ_CST);
        (void)bcache_journal_let(b, 0, BCACHE_BLOCK_BYTES);
    } else {
        v = __atomic_add_fetch(&next_version, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&kept_at[blk], v, __ATOMIC_SEQ_CST);
        version_put(b->data, v);
        __atomic_store_n(&stored[blk], v, __ATOMIC_SEQ_CST);
        bcache_journal_hold(b, 0, BCACHE_BLOCK_BYTES);
    }
    bcache_release(b);
}

/**
 * One step of a writer: take a block of its own, check that it holds the
 * version its last holder stored, store a new one and mark it, in one of
 * the six ways a file system marks a block, and let it go.
 */
static void write_step(struct worker *w)
{
    uint64_t blk = w->first + choose(w, w->count);
    int how = (int)choose(w, 6);
    struct bbuf *b;
    uint64_t v;

    if (journal_block(blk)) {
        journal_step(blk);
        return;
    }
    how = journal_row && (how == 1 || how == 3) ? 2 : how; /* its commits keep the order */
    b = bcache_get(&disk, blk);
    CHECK(b != 0 || failing, "a writer's get finds a buffer");
    if (!b) {
        return;
    }
    v = __atomic_add_fetch(&next_version, 1, __ATOMIC_SEQ_CST);
    CHECK(version_of(b->data) == __atomic_load_n(&stored[blk], __ATOMIC_SEQ_CST),
          "a block holds the version its last holder stored, through its writes and evictions");
    version_put(b->data, v);
    __atomic_store_n(&stored[blk], v, __ATOMIC_SEQ_CST);
    if (journal_row && how >= 4) {
        bcache_dirty(b); /* a write through takes the marked sectors alone there */
    }
    switch (how) {
    case 0:
        bcache_dirty(b);
        break;
    case 1:
        bcache_dirty_ordered(b, (blk & 1) ? BCACHE_ORDER_AFTER : BCACHE_ORDER_FIRST);
        break;
    case 2:
        bcache_dirty_owned(b, 1 + blk % 4);
        break;
    case 3:
        bcache_dirty_pointer(b, 1 + blk % 4, 1 + (int)(blk % 2));
        break;
    case 4:
        CHECK(bcache_write(b) == 0 || failing, "a write through succeeds");
        break;
    default:
        CHECK(bcache_write_unflushed(b) == 0 || failing, "an unflushed write through succeeds");
        break;
    }
    bcache_release(b);
    raise_to(&released[blk], v);
}

/**
 * One step of a reader: share a block in place, or bring it into the cache
 * when it cannot be shared, and check that it is one version, the last stored,
 * and stays it while other threads change, write and evict what they may.
 */
static void read_step(struct worker *w)
{
    uint64_t blk = w->first + choose(w, w->count);
    struct bbuf *b = bcache_share(&disk, blk);
    int turns = (int)choose(w, 3);
    uint64_t v;

    if (!b) {
        b = bcache_get(&disk, blk);
        CHECK(b != 0 || failing, "a reader's get finds a buffer");
        if (b) {
            bcache_release(b);
        }
        return;
    }
    v = version_of(b->data);
    CHECK(v == __atomic_load_n(&stored[blk], __ATOMIC_SEQ_CST),
          "a shared block holds the version its last holder stored");
    while (turns-- > 0) {
        sched_yield();
    }
    CHECK(version_of(b->data) == v && b->dev == &disk && b->blk == blk,
          "and keeps it, and its key, until it is given back");
    bcache_unshare(b);
    __atomic_add_fetch(&shares, 1, __ATOMIC_SEQ_CST);
}

/** Whether the device has of each block the version `before` has or a later
 * one, but for a transaction's blocks, whose log has it. */
static int disk_has(const uint64_t *before)
{
    uint32_t i;

    for (i = 0; i < BLOCKS; i++) {
        if (!journal_block(i) && __atomic_load_n(&on_disk[i], __ATOMIC_SEQ_CST) < before[i]) {
            return 0;
        }
    }
    return 1;
}

/** A sync of the journal's row by the ways its volume has beside the others: a
 * checkpoint's of a list of blocks, or the flusher's. */
static void journal_sync(struct worker *w, const uint64_t *before)
{
    static __thread uint64_t list[BLOCKS];
    uint32_t i, n = 0;
    int rc;

    if (choose(w, 2)) {
        CHECK(bcache_writeback(&disk, bcache_marks()) >= 0 || failing, "a write-back succeeds");
        return;
    }
    for (i = 0; i < BLOCKS; i++) {
        list[n++] = i;
    }
    rc = bcache_write_blocks(&disk, list, n);
    CHECK(rc == 0 || failing, "a checkpoint's writes succeed");
    CHECK(rc != 0 || disk_has(before), "and leave every version let go before it began");
}

/**
 * One step of a syncer: note the versions let go so far, sync the device,
 * or one owner's blocks or one block, and check that the device has each
 * of them or a later one.
 */
static void sync_step(struct worker *w)
{
    static __thread uint64_t before[BLOCKS];
    uint32_t i, way = choose(w, 4);
    uint64_t blk = choose(w, BLOCKS);
    int rc;

    for (i = 0; i < BLOCKS; i++) {
        before[i] = __atomic_load_n(&released[i], __ATOMIC_SEQ_CST);
    }
    if (failing) {
        __atomic_and_fetch(&disk.flags, ~(uint32_t)BLOCK_WRITE_FAILED, __ATOMIC_SEQ_CST);
    }
    if (journal_row && choose(w, 2)) {
        journal_sync(w, before);
        return;
    }
    if (way <= 1) {
        rc = way ? bcache_sync_unflushed(&disk) : bcache_sync(&disk);
        CHECK(rc == 0 || failing, "a sync succeeds");
        CHECK(rc != 0 || disk_has(before),
              "a sync leaves on the device every version let go before it began");
    } else if (way == 2) {
        rc = bcache_sync_owned(&disk, 0);
        CHECK(rc == 0 || failing, "a sync of every owner succeeds");
        CHECK(rc != 0 || disk_has(before),
              "a sync of every owner leaves every version let go before it began");
    } else {
        rc = bcache_sync_block(&disk, blk);
        CHECK(rc == 0 || failing, "a sync of one block succeeds");
        CHECK(rc != 0 || journal_block(blk) ||
                  __atomic_load_n(&on_disk[blk], __ATOMIC_SEQ_CST) >= before[blk],
              "a sync of one block leaves the version let go before it began");
    }
}

/** One step of a reserve: ask that up to sixteen misses find a buffer
 * without a write. */
static void reserve_step(struct worker *w)
{
    uint32_t want = 1 + choose(w, 16);

    CHECK(bcache_reserve(&disk, want) <= want, "a reserve answers at most what it was asked");
}

/** One step of a shrinker: reclaim clean buffers or write dirty victims. */
static void shrink_step(struct worker *w)
{
    uint32_t written = 0, want = 1 + choose(w, 8);

    CHECK(bcache_shrink(want, (int)choose(w, 2), &written) <= want,
          "a shrink frees no more buffers than requested");
}

/* The failed writes the row that has them must pass, and the most times its
 * steps that a thread takes for them. */
#define FAILURES_LEAST 100
#define STEPS_MOST     50

/** Whether a thread that has taken `i` steps takes one more: each of its own,
 * and, in the row whose writes fail, others until enough have failed. Only a
 * sync's writes fail, and a syncer may be through its steps before the writers
 * have made it many. */
static int steps_left(const struct worker *w, int i)
{
    return i < w->steps || (failing && i < w->steps * STEPS_MOST &&
                            __atomic_load_n(&device_failures, __ATOMIC_SEQ_CST) <= FAILURES_LEAST);
}

/** A thread of a row: be its process and take its steps. */
static void *worker_run(void *arg)
{
    struct worker *w = arg;
    int i;

    thread_proc = &w->proc;
    dice = w->seed;
    for (i = 0; steps_left(w, i); i++) {
        walked = 0;
        if (w->role == ROLE_WRITER) {
            write_step(w);
        } else if (w->role == ROLE_SYNCER) {
            sync_step(w);
        } else if (w->role == ROLE_SHRINK) {
            shrink_step(w);
        } else if (w->role == ROLE_READER) {
            read_step(w);
        } else {
            reserve_step(w);
        }
    }
    return 0;
}

/**
 * Check the dirty lists whole: each linked both ways, of its class, latest
 * dirtied first, of dirty buffers alone, and as many as `ndirty` and as the
 * buffers marked dirty on the list of all buffers. One thread runs.
 */
static void lists_whole(const char *row)
{
    const struct dirty_list *lists[2];
    const struct bbuf *b, *prev;
    uint32_t n = 0, marked = 0;
    int l;

    lists[0] = &firsts;
    lists[1] = &dirties;
    for (l = 0; l < 2; l++) {
        prev = 0;
        for (b = lists[l]->head; b && n <= nbufs; b = b->dirty_next) {
            CHECK(b->dirty && b->dirty_prev == prev, row);
            CHECK((b->order == BCACHE_ORDER_FIRST) == (l == 0), row);
            CHECK(!prev || prev->dirtied > b->dirtied, row);
            prev = b;
            n++;
        }
        CHECK(lists[l]->tail == prev, row);
    }
    for (b = bufs; b; b = b->next) {
        marked += b->dirty != 0;
    }
    CHECK(n == ndirty && marked == ndirty, row);
}

/**
 * Run a row of `n` threads, each of `roles[i]`, `steps` steps, writers on
 * the blocks [first, first + count). Then, with one thread, sync once more
 * and check that every block's last version is on the device, the lists are
 * whole and empty, and no write was torn.
 */
static void run_row(const char *row, int n, const int *roles, uint32_t first, uint32_t count,
                    int steps)
{
    static struct worker workers[8];
    void *args[8];
    uint32_t i;
    int k;

    for (k = 0; k < n; k++) {
        __builtin_memset(&workers[k], 0, sizeof(workers[k]));
        workers[k].proc.pid = 100 + k;
        workers[k].role = roles[k];
        workers[k].first = first;
        workers[k].count = count;
        workers[k].steps = steps;
        workers[k].seed = 7919u * (uint32_t)(k + 1);
        args[k] = &workers[k];
    }
    CHECK(host_threads_run(n, worker_run, args) == 0,
          "every thread of the row starts and is joined");
    thread_proc = &workers[0].proc;
    CHECK(failing ? device_failures > FAILURES_LEAST : device_failures == 0,
          "writes fail in the row that has them fail, and in no other");
    failing = device_failures = 0;
    disk.flags &= ~(uint32_t)BLOCK_WRITE_FAILED;
    for (i = 0; i < BLOCKS; i++) {
        if (kept_at[i]) {
            journal_step(i);
        }
    }
    CHECK(bcache_sync(&disk) == 0, row);
    for (i = 0; i < BLOCKS; i++) {
        if (on_disk[i] != stored[i]) {
            CHECK(0, "the last sync leaves every block's last version on the device");
            break;
        }
    }
    lists_whole(row);
    CHECK(ndirty == 0, "and the last sync leaves nothing dirty");
    CHECK(torn_writes == 0, "no write carries a block being changed");
    CHECK(device_failures == 0, "the last sync fails no write");
    printf("bcache_lock_hosttest: %s: %d threads, %d steps each\n", row, n, steps);
}

/**
 * Force clean reclaim at each last release: a sync's multi-block run must
 * save its last block before releasing it, and a writing shrink must keep
 * its buffer until its final decision. The old paths read freed storage;
 * AddressSanitizer reports either without depending on thread timing.
 */
static void release_reclaim_rows(void)
{
    struct bbuf *b;
    uint32_t written = 0;
    int i;

    CHECK(bcache_invalidate(&disk) == 0, "the release rows start with no disk buffers");
    (void)bcache_shrink(100000, 0, &written);
    bcache_sync_last(&disk, 0, 0, 0);
    for (i = 0; i < 2; i++) {
        b = bcache_get_blank(&disk, (uint64_t)i);
        CHECK(b != 0, "a release row gets its block");
        if (!b) {
            return;
        }
        bcache_dirty(b);
        bcache_release(b);
    }
    reclaim_target = b;
    CHECK(bcache_sync(&disk) == 0, "a run survives reclaim at its last release");
    CHECK(release_hooks == 1 && release_reclaims == 2,
          "the run's last buffer was freed at its release");
    CHECK(bcache_invalidate(&disk) == 0, "the run leaves nothing dirty");
    (void)bcache_shrink(100000, 0, &written);
    b = bcache_get_blank(&disk, 3);
    CHECK(b != 0, "the writing shrink gets its block");
    if (!b) {
        return;
    }
    bcache_dirty(b);
    bcache_release(b);
    reclaim_target = b;
    written = 0;
    CHECK(bcache_shrink(1, 1, &written) == 1 && written == 1,
          "a writing shrink keeps its buffer through the last look");
    CHECK(release_hooks == 2 && release_reclaims == 2,
          "clean reclaim cannot free the buffer kept by a writing shrink");
    reclaim_target = 0;
}

/**
 * Keep an ordered first held across more idle turns than the victim
 * search's retry limit, with the rest of the full cache after it. A miss
 * must wait for the release and write a victim, without reporting I/O
 * failure while forty-seven buffers can still be reclaimed. With
 * `restricted` 1 the caller holds an after above the first; with 2 its
 * interrupts are off. Neither may wait for the first: the one has a buffer made
 * past the limit, and the other none.
 */
static void delayed_first_row(int restricted)
{
    struct bbuf *b, *own = 0;
    process_t *was = thread_proc;
    uint32_t written = 0;
    unsigned i;

    delayed_turns = 0;
    CHECK(bcache_invalidate(&disk) == 0, "the delayed first starts with no disk buffers");
    (void)bcache_shrink(100000, 0, &written);
    bcache_set_limit(48);
    delayed_proc.pid = 50;
    thread_proc = &delayed_proc;
    b = bcache_get_blank(&disk, 0);
    CHECK(b != 0, "the delayed first gets a buffer");
    if (!b) {
        thread_proc = was;
        return;
    }
    bcache_dirty_ordered(b, BCACHE_ORDER_FIRST);
    delayed_first = b;
    thread_proc = was;
    for (i = 1; i < 48; i++) {
        b = bcache_get_blank(&disk, i);
        CHECK(b != 0, "the delayed first's after gets a buffer");
        if (!b) {
            break;
        }
        bcache_dirty_ordered(b, BCACHE_ORDER_AFTER);
        if (restricted == 1 && i == 1) {
            own = b;
        } else {
            bcache_release(b);
        }
    }
    irqs_off = restricted == 2;
    b = bcache_get_blank(&disk, 100);
    irqs_off = 0;
    if (!restricted) {
        CHECK(b != 0 && delayed_turns == 64,
              "a miss waits for an ordered first past sixteen idle turns");
    } else if (restricted == 1) {
        CHECK(b != 0 && delayed_turns <= 16 && bcache_resident() == 49,
              "a miss does not wait below a held buffer, and has one made for it");
    } else {
        CHECK(b == 0 && delayed_turns <= 16 && bcache_resident() == 48,
              "a miss with interrupts off neither waits nor has a buffer made");
    }
    printf("bcache_lock_hosttest: delayed first: restricted %d, %d pauses, buffer %d\n", restricted,
           delayed_turns, b != 0);
    if (b) {
        bcache_release(b);
    }
    if (own) {
        bcache_release(own);
    }
    if (delayed_first) {
        thread_proc = &delayed_proc;
        bcache_release(delayed_first);
        delayed_first = 0;
        thread_proc = was;
    }
    CHECK(bcache_sync(&disk) == 0, "the delayed first's buffers sync");
    CHECK(bcache_invalidate(&disk) == 0, "the delayed first leaves no disk buffers");
}

/** Write and release the observed buffer, then reclaim it for block 5 as
 * another process, before the sleeper tests its condition again. */
static void reuse_progress(void)
{
    process_t *was = thread_proc;
    struct bbuf *b = reuse_target;

    CHECK(b && b->waiters == 1, "the wait pins its buffer before the release");
    if (!b) {
        return;
    }
    reuse_target = 0;
    thread_proc = &reuse_owner;
    CHECK(bcache_write(b) == 0, "the original holder writes its buffer");
    bcache_release(b);
    thread_proc = &reuse_taker;
    reuse_held = bcache_get_blank(&disk, 5);
    CHECK(reuse_held == b && b->blk == 5 && b->waiters == 1,
          "a waiter pin allows the clean buffer to be rekeyed and held");
    thread_proc = was;
}

/** Force reuse after release in a direct wait, an exhausted victim search
 * and a write's deferred wait. Block 5's new holder could wait for
 * the caller's block 10, so the original wait must end while 5 stays held.
 * The cache fits the clean scan, so the taker finds the released buffer
 * before the full search can write and reuse another dirty buffer.
 * The wait model records a false condition and releases 5 on old code,
 * making the regression fail without hanging the host process. */
static void reuse_wait_row(int mode)
{
    process_t *was = thread_proc;
    struct bbuf *own, *b, *top = 0;
    struct victim_search search = {0, 0, 0, 0, 0};
    struct bbuf *made;
    uint32_t flags, written = 0;
    unsigned i;

    CHECK(bcache_invalidate(&disk) == 0, "the reuse row starts with no disk buffers");
    (void)bcache_shrink(100000, 0, &written);
    bcache_set_limit(BCACHE_MIN_BUFFERS);
    CHECK(bcache_capacity() <= CLEAN_LOOK, "the clean scan covers the reuse row's cache");
    reuse_owner.pid = 50;
    reuse_taker.pid = 51;
    own = bcache_get_blank(&disk, 10);
    CHECK(own != 0, "the waiter gets its lower block");
    if (!own) {
        return;
    }
    if (mode == 2) {
        bcache_dirty_owned(own, 2);
    } else {
        bcache_dirty_ordered(own, BCACHE_ORDER_FIRST);
    }
    thread_proc = &reuse_owner;
    reuse_target = bcache_get_blank(&disk, 20);
    CHECK(reuse_target != 0, "the original holder gets its block");
    if (!reuse_target) {
        thread_proc = was;
        bcache_release(own);
        return;
    }
    if (mode == 2) {
        bcache_dirty_owned(reuse_target, 1);
    } else {
        bcache_dirty_ordered(reuse_target, BCACHE_ORDER_FIRST);
    }
    thread_proc = was;
    for (i = 0; i < bcache_capacity() - 2; i++) {
        b = bcache_get_blank(&disk, 100 + i);
        CHECK(b != 0, "the reuse row fills the cache");
        if (!b) {
            break;
        }
        if (mode == 2) {
            if (i < 2) {
                bcache_dirty_pointer(b, 1, (int)i + 1);
                top = b;
            } else {
                bcache_dirty_owned(b, 2);
            }
        } else {
            bcache_dirty_ordered(b, BCACHE_ORDER_AFTER);
        }
        bcache_release(b);
    }
    reuse_check = 1;
    wb_take();
    if (mode == 2) {
        CHECK(top && write_one(top, 0) == 1, "a write returns to look again after reuse");
    } else {
        flags = cache_lock();
        if (mode == 1) {
            int retry = victim_retry(&disk, &search, &flags, &made);

            CHECK(retry == 1, "a victim search retries after the original release");
            if (!retry) {
                cache_unlock(flags);
            }
        } else {
            wait_unheld(reuse_target, flags);
        }
    }
    CHECK(mutex_held(&wb_lock), "the wait restores the caller's write lock");
    wb_give();
    CHECK(!reuse_check && reuse_held && reuse_held->holder == reuse_taker.pid &&
              reuse_held->waiters == 0,
          "the original wait drops its pin while the new holder keeps block 5");
    reuse_check = 0;
    if (reuse_target) {
        thread_proc = &reuse_owner;
        bcache_release(reuse_target);
        reuse_target = 0;
    }
    if (reuse_held) {
        thread_proc = &reuse_taker;
        bcache_release(reuse_held);
        reuse_held = 0;
    }
    thread_proc = was;
    bcache_release(own);
    CHECK(bcache_sync(&disk) == 0, "the reuse row's buffers sync");
    CHECK(bcache_invalidate(&disk) == 0, "the reuse row leaves no disk buffers");
    printf("bcache_lock_hosttest: reuse before recheck: mode %d\n", mode);
}

/** Let the rival's block go and take it again at once, as a process that is on
 * its processor does before a woken one looks, unless it would have to wait. */
static void rival_again(void)
{
    process_t *was = thread_proc;

    if (!rival_on) {
        return;
    }
    thread_proc = &rival;
    if (rival_held) {
        bcache_release(rival_held);
        rival_held = 0;
    }
    if (rival_takes < RIVAL_MOST && !bcache_busy(&disk, RIVAL_BLK)) {
        rival_held = bcache_get(&disk, RIVAL_BLK);
        CHECK(rival_held != 0, "the rival has its block again");
        if (rival_held) {
            bcache_dirty(rival_held);
            rival_takes++;
        }
    }
    thread_proc = was;
}

/** Change the data block the device is not writing and then the table block,
 * which so waits for it, unless the rival would have to wait for either. */
static void rival_changes(void)
{
    process_t *was = thread_proc;
    uint64_t data = RIVAL_DATA + (uint64_t)(rival_takes & 1);
    struct bbuf *b;

    if (!rival_way || rival_takes >= RIVAL_MOST) {
        return;
    }
    thread_proc = &rival;
    if (bcache_busy(&disk, data)) {
        data = RIVAL_DATA + (data == RIVAL_DATA);
    }
    if (!bcache_busy(&disk, data) && !bcache_busy(&disk, RIVAL_TABLE)) {
        b = bcache_get(&disk, data);
        CHECK(b != 0, "the rival has its data block");
        if (b) {
            bcache_dirty(b);
            bcache_release(b);
        }
        b = bcache_get(&disk, RIVAL_TABLE);
        CHECK(b != 0, "the rival has its table block");
        if (b) {
            bcache_dirty_ordered(b, BCACHE_ORDER_FIRST);
            bcache_release(b);
            rival_takes++;
        }
    }
    thread_proc = was;
}

/** Whether `blk` is the rival's table block, written last. */
static int rival_last(void *arg, uint64_t blk)
{
    (void)arg;
    return blk == RIVAL_TABLE;
}

/**
 * Have the block the rival takes again and again: by a get, or with `call` 1
 * by a sync, with 2 by a sync of the block. The rival may have it a few times
 * more, and then waits behind the caller.
 */
static void rival_row(int call)
{
    static const char *const calls[] = {"get", "sync", "sync of the block"};
    process_t *was = thread_proc;
    struct bbuf *b;

    CHECK(bcache_invalidate(&disk) == 0, "the rival's row starts with no disk buffers");
    rival.pid = 60;
    rival_takes = 0;
    rival_on = 1;
    rival_again();
    if (call == 0) {
        b = bcache_get(&disk, RIVAL_BLK);
        CHECK(b != 0, "the get has the block");
        if (b) {
            bcache_release(b);
        }
    } else {
        CHECK((call == 1 ? bcache_sync(&disk) : bcache_sync_block(&disk, RIVAL_BLK)) == 0,
              "the block is written");
    }
    rival_on = 0;
    CHECK(rival_takes <= 8, "the block passes to who waits for it");
    printf("bcache_lock_hosttest: rival: %s after %d takes\n", calls[call], rival_takes);
    if (rival_held) {
        thread_proc = &rival;
        bcache_release(rival_held);
        rival_held = 0;
        thread_proc = was;
    }
    CHECK(bcache_sync(&disk) == 0, "the rival's block syncs");
}

/**
 * Write a table block, by a sync, or with `after` set an after that waits for
 * it, by a sync of that block, while the rival gives the table block a new data
 * block to wait for at each request. The way must stop growing.
 */
static void rival_way_row(int after)
{
    struct bbuf *b;
    int i;

    CHECK(bcache_invalidate(&disk) == 0, "the way's row starts with no disk buffers");
    bcache_sync_last(&disk, rival_last, 0, 0);
    for (i = 0; i < 2 + after; i++) {
        b = bcache_get(&disk, i == 0 ? RIVAL_DATA : i == 1 ? RIVAL_TABLE : RIVAL_AFTER);
        CHECK(b != 0, "the way's row gets its blocks");
        if (!b) {
            return;
        }
        if (i == 0) {
            bcache_dirty(b);
        } else {
            bcache_dirty_ordered(b, i == 1 ? BCACHE_ORDER_FIRST : BCACHE_ORDER_AFTER);
        }
        bcache_release(b);
    }
    rival_takes = 0;
    rival_way = 1;
    CHECK((after ? bcache_sync_block(&disk, RIVAL_AFTER) : bcache_sync(&disk)) == 0,
          "the block at the way's end is written");
    rival_way = 0;
    CHECK(rival_takes <= 100, "the way to a block stops growing");
    printf("bcache_lock_hosttest: rival: %s after %d changes of its way\n",
           after ? "sync of an after" : "sync of a table block", rival_takes);
    CHECK(bcache_sync(&disk) == 0, "the way's blocks sync");
    bcache_sync_last(&disk, 0, 0, 0);
}

/**
 * Leave two turns of the caller at a block it wrote, one of them on the way of
 * a write-out, and have its own miss take the buffer for another block. The
 * turns must keep nobody from the new block, which another process looks for
 * without a wait, since a turn that did would make it wait for an owner that
 * knows nothing of it. And they must not pass for turns at the new block: the
 * caller asks anew there, by a wait and on a way that has grown.
 */
static void left_turn_row(void)
{
    process_t *was = thread_proc;
    struct sync_turns turns;
    struct buffer_wait turn;
    struct bbuf *b, *left, *last = 0;
    uint32_t flags, written = 0;
    unsigned i;

    CHECK(bcache_invalidate(&disk) == 0, "the left turn starts with no disk buffers");
    (void)bcache_shrink(100000, 0, &written);
    bcache_set_limit(BCACHE_MIN_BUFFERS);
    left = bcache_get_blank(&disk, 20);
    CHECK(left != 0, "the turn's owner gets its block");
    if (!left) {
        return;
    }
    bcache_dirty(left);
    bcache_release(left);
    wb_take();
    turns_init(&turns);
    flags = cache_lock();
    turn_ask(&turns.way[0], left, 0);
    turn_ask(&turn, left, 0);
    cache_unlock(flags);
    CHECK(write_one(left, 0) == 0 && !left->dirty, "the owner writes its block");
    wb_give();
    for (i = 1; i < bcache_capacity(); i++) {
        b = bcache_get_blank(&disk, 100 + i);
        CHECK(b != 0, "the left turn's row fills the cache");
        if (b) {
            last = b;
            bcache_release(b);
        }
    }
    b = bcache_get_blank(&disk, 30);
    CHECK(b == left && b->blk == 30, "the owner's miss takes the buffer with its turn");
    if (b) {
        bcache_release(b);
    }
    rival.pid = 60;
    thread_proc = &rival;
    i = bcache_busy(&disk, 30) != 0;
    CHECK(!i, "a turn left at an earlier block keeps nobody from the buffer's new one");
    if (!i) {
        b = bcache_get(&disk, 30);
        CHECK(b == left, "and another process has the new block at once");
        if (b) {
            bcache_release(b);
        }
    }
    thread_proc = was;
    if (last) {
        wb_take();
        CHECK(!way_turn(&turns, left), "a turn left at an earlier block is none at the new one");
        flags = cache_lock();
        met_note(left, &turns.met);
        cache_unlock(flags);
        turn_next(&turn, &turns.met, 0);
        CHECK(turn.buf == left && turn.blk == 30, "a wait asks anew for the buffer's new block");
        turns.tries = WAY_TRIES;
        way_turns(&turns, left, last);
        CHECK(way_turn(&turns, left) && way_turn(&turns, left)->blk == 30,
              "and so does a way that has grown");
        turns_end(&turns);
        wb_give();
    }
    turn_end(&turn);
    CHECK(left->turns == 0 && left->waiters == 0, "the turn's end leaves the buffer as it was");
    printf("bcache_lock_hosttest: left turn: the new block %s\n", i ? "barred" : "free");
    bcache_set_limit(48);
}

/* The write that `drop_row` has on its way: a reclaim's of a block, a reclaim's
 * of an older image of a block that nobody holds, a sync's of a block in two
 * parts, around a sector that a journal keeps, and one of a sync's several. */
#define DROP_BLOCK   0
#define DROP_IMAGE   1
#define DROP_PARTS   2
#define DROP_SEVERAL 3
#define DROP_BLK     9u  /* the block written */
#define DROP_WAITER  8u  /* a block that waits for it, for DROP_IMAGE */
#define DROP_FIRST   40u /* one that its newer state waits for */

/** Keep a write of the drop's row in the device until the drop waits for it or
 * has ended. */
static void drop_meets_write(void)
{
    if (!drop_on) {
        return;
    }
    __atomic_store_n(&drop_write, 1, __ATOMIC_SEQ_CST);
    while (!__atomic_load_n(&drop_waits, __ATOMIC_SEQ_CST) &&
           !__atomic_load_n(&drop_ended, __ATOMIC_SEQ_CST)) {
        sched_yield();
    }
}

/** Store version `v` in block `blk` as a directory's entries, under the
 * caller's orders. */
static void drop_entry(uint64_t blk, uint64_t v)
{
    struct bbuf *b = bcache_get(&disk, blk);

    CHECK(b != 0 && bcache_change(b) == 0, "the drop's row changes a block of entries");
    if (b) {
        version_put(b->data, v);
        bcache_dirty_entry(b);
        bcache_release(b);
    }
}

/** Make the block of the drop's row dirty, and what `kind` asks for beside it.
 */
static void drop_ready(int kind)
{
    struct bbuf *b;

    if (kind == DROP_IMAGE) {
        drop_entry(DROP_BLK, 1);
        CHECK(bcache_order_after(&disk, DROP_BLK) == 0, "an order on the block is kept");
        drop_entry(DROP_WAITER, 1);
        bcache_order_end();
        drop_entry(DROP_FIRST, 1);
        CHECK(bcache_order_after(&disk, DROP_FIRST) == 0, "and one on another block");
        drop_entry(DROP_BLK, 2);
        bcache_order_end();
        b = index_find(&disk, DROP_BLK);
        CHECK(b && b->older && b->older->dirty, "the block has an older image, not yet written");
        return;
    }
    b = bcache_get_blank(&disk, DROP_BLK);
    CHECK(b != 0, "the drop's row gets its block");
    if (!b) {
        return;
    }
    version_put(b->data, 1);
    bcache_dirty(b);
    if (kind == DROP_PARTS) {
        bcache_journal_hold(b, 2 * BLOCK_SECTOR_SIZE, BLOCK_SECTOR_SIZE);
    }
    bcache_release(b);
}

/** Write the block of the drop's row, as `kind` says. */
static void drop_writes(int kind)
{
    static process_t writer;
    uint32_t written = 0;

    writer.pid = 71;
    thread_proc = &writer;
    if (kind == DROP_BLOCK || kind == DROP_IMAGE) {
        (void)bcache_shrink(1, 1, &written);
    } else {
        (void)bcache_sync_unflushed(&disk);
    }
}

/** Once a write is in the device, halt it, drop its buffers and end its
 * journal, as the unmount of a volume that stopped does, and store other bytes
 * in the block, as the replay of the next mount does. */
static void drop_unmounts(void)
{
    drop_proc.pid = 72;
    thread_proc = &drop_proc;
    while (!__atomic_load_n(&drop_write, __ATOMIC_SEQ_CST)) {
        sched_yield();
    }
    bcache_halt_writes(&disk);
    (void)bcache_drop(&disk);
    (void)bcache_journal(&disk, 0, 0);
    __builtin_memset(image + DROP_BLK * BCACHE_BLOCK_BYTES, 0xEE, BCACHE_BLOCK_BYTES);
    __atomic_store_n(&drop_ended, 1, __ATOMIC_SEQ_CST);
}

/** A thread of the drop's row: the write of the kind at `arg`, or with NULL the
 * unmount. */
static void *drop_run(void *arg)
{
    const int *kind = arg;

    if (kind) {
        drop_writes(*kind);
    } else {
        drop_unmounts();
    }
    return 0;
}

/**
 * Halt the device and drop its buffers while a write of `kind`, chosen before
 * the halt, is in the device. The drop must end after the write, since the
 * device may be mounted again at once, and older bytes that landed then would
 * be under a block that the journal's replay had written.
 */
static void drop_row(int kind)
{
    void *args[2];
    uint32_t i, other = 0, written = 0;

    CHECK(bcache_invalidate(&disk) == 0, "the drop's row starts with no disk buffers");
    (void)bcache_shrink(100000, 0, &written);
    bcache_sync_last(&disk, 0, 0, 0);
    if (kind == DROP_PARTS || kind == DROP_SEVERAL) {
        CHECK(bcache_journal(&disk, journal_wrote, 0) == 0, "the device takes a journal");
        journal_row = kind == DROP_SEVERAL;
    }
    drop_ready(kind);
    drop_write = drop_waits = drop_ended = 0;
    drop_on = 1;
    args[0] = &kind;
    args[1] = 0;
    CHECK(host_threads_run(2, drop_run, args) == 0, "the drop's two threads run");
    drop_on = journal_row = 0;
    for (i = 0; i < BCACHE_BLOCK_BYTES; i++) {
        other += image[DROP_BLK * BCACHE_BLOCK_BYTES + i] != 0xEE;
    }
    CHECK(other == 0, "no byte of a write chosen before the halt lands after the drop");
    CHECK(!(disk.flags & BLOCK_WRITES_HALTED) && ndirty == 0 && !index_find(&disk, DROP_BLK),
          "and the drop leaves neither the halt nor a block");
    lists_whole("a drop beside a write");
    __builtin_memset(on_disk, 0, sizeof(on_disk));
    printf("bcache_lock_hosttest: drop beside a write, kind %d: %u bytes came after it\n", kind,
           (unsigned)other);
}

/**
 * Threads that dirty, sync, checkpoint and reclaim the blocks of a device with
 * a journal, whose syncs have several writes out at once (`sync_several`),
 * beside transactions that keep every fourth block from its place and let it
 * go.
 */
static void several_row(void)
{
    static const int roles[7] = {ROLE_WRITER, ROLE_WRITER, ROLE_WRITER, ROLE_SYNCER,
                                 ROLE_SYNCER, ROLE_SHRINK, ROLE_READER};

    bcache_sync_last(&disk, 0, 0, 0);
    bcache_set_limit(160);
    journal_row = 1;
    CHECK(bcache_journal(&disk, journal_wrote, 0) == 0, "the device takes a journal");
    run_row("several writes", 7, roles, 0, BLOCKS, 20000);
    failing = 1;
    run_row("several writes, some of which fail", 7, roles, 0, BLOCKS, 20000);
    CHECK(kept_writes == 0, "no version a transaction keeps reaches the device");
    CHECK(journal_ends > 1000 && most_out > 2, "and the syncs had several writes out");
    CHECK(bcache_journal(&disk, 0, 0) == 0, "the device's journal ends");
    journal_row = 0;
    bcache_set_limit(48);
}

/* What the cache said of the device in `gone_farewell`: its held buffers, and
 * whether it would let the device's record go. */
static int gone_holds, gone_let_go;

/** Once a reclaim's write of an older image is in the device, the device goes,
 * and the driver asks whether its record may serve another. */
static void gone_farewell(void)
{
    drop_proc.pid = 72;
    thread_proc = &drop_proc;
    while (!__atomic_load_n(&drop_write, __ATOMIC_SEQ_CST)) {
        sched_yield();
    }
    bcache_device_gone(&disk);
    gone_holds = bcache_device_holds(&disk);
    gone_let_go = bcache_invalidate(&disk) == 0;
    __atomic_store_n(&drop_ended, 1, __ATOMIC_SEQ_CST);
}

/** A thread of the row of a device that goes: the write, or with NULL the
 * farewell. */
static void *gone_run(void *arg)
{
    const int *kind = arg;

    if (kind) {
        drop_writes(*kind);
    } else {
        gone_farewell();
    }
    return 0;
}

/**
 * The device goes while a reclaim's write of an older image, which is then on
 * no chain, is on its way. A loop device's record that served another file then
 * would have the image land in that file.
 */
static void gone_row(void)
{
    static int kind = DROP_IMAGE;
    void *args[2] = {&kind, 0};
    uint32_t written = 0;
    int failures = device_failures;

    CHECK(bcache_invalidate(&disk) == 0, "the row of a device that goes starts with no buffers");
    (void)bcache_shrink(100000, 0, &written);
    drop_ready(kind);
    drop_write = drop_waits = drop_ended = 0;
    drop_on = 1;
    CHECK(host_threads_run(2, gone_run, args) == 0, "the row's two threads run");
    drop_on = 0;
    CHECK(gone_holds == 1 && !gone_let_go,
          "a device that went counts as held while an older image is being written to it");
    CHECK(bcache_device_holds(&disk) == 0 && bcache_invalidate(&disk) == 0,
          "and is free once that write has ended");
    disk.flags &= ~(uint32_t)BLOCK_GONE;
    device_failures = failures; /* the loss is recorded as one */
    lists_whole("a device that goes beside a write");
    __builtin_memset(on_disk, 0, sizeof(on_disk));
    printf("bcache_lock_hosttest: gone beside a write: %d held\n", gone_holds);
}

/** Hold `b` for a write by the process of the drop's rows. */
static void write_begin(struct bbuf *b)
{
    process_t *was = thread_proc;

    thread_proc = &drop_proc;
    CHECK(try_hold_writing(b), "a write takes its buffer in the walk's pause");
    thread_proc = was;
}

/** The count of the device's held buffers has a write that began while the walk
 * had let the cache's lock go, on a buffer the walk had yet to reach. */
static void begun_row(void)
{
    process_t *was = thread_proc;
    struct bbuf *b, *first = 0;
    uint32_t written = 0;
    unsigned i;
    int held;

    CHECK(bcache_invalidate(&disk) == 0, "the row of a write begun starts with no buffers");
    (void)bcache_shrink(100000, 0, &written);
    for (i = 0; i < WALK_BATCH + 8u; i++) {
        b = bcache_get_blank(&disk, i);
        CHECK(b != 0, "the row fills more than a batch of the walk");
        if (!b) {
            return;
        }
        first = first ? first : b; /* the last that the walk reaches */
        bcache_release(b);
    }
    drop_proc.pid = 72;
    write_begins = first;
    held = bcache_device_holds(&disk);
    CHECK(held == 1 && !write_begins, "a write begun in the walk's pause is counted");
    thread_proc = &drop_proc;
    wb_take();
    let_go(first);
    wb_give();
    thread_proc = was;
    CHECK(bcache_device_holds(&disk) == 0, "and is not once it has ended");
    printf("bcache_lock_hosttest: a write begun in a pause: %d held\n", held);
}

/** The drop beside a write of each kind, the loss of the device beside one and
 * the count beside one that begins, which `--drop-only` runs alone. */
static void drop_rows(void)
{
    bcache_set_limit(48);
    drop_row(DROP_BLOCK);
    drop_row(DROP_IMAGE);
    drop_row(DROP_PARTS);
    drop_row(DROP_SEVERAL);
    gone_row();
    begun_row();
}

/* What a search with nothing to take waits for in `busy_row`: a dirty block
 * that a reader has in place, or an older image of a block, on its way to the
 * device, when every other buffer of the cache waits for its write; or the
 * holders of unchanged blocks, which have the whole cache. The heap is low from
 * BUSY_LOW on, from BUSY_ABOVE on the miss holds a block above theirs, and with
 * BUSY_FULL the heap refuses it a buffer. */
#define BUSY_READ  0
#define BUSY_IMAGE 1
#define BUSY_HELD  2
#define BUSY_LOW   3
#define BUSY_ABOVE 4
#define BUSY_FULL  5
#define BUSY_MOST  64        /* the yields after which it ends */
static struct bbuf *busy_on; /* or NULL once it has */
static int busy_kind, busy_turns;
static process_t busy_holders[BCACHE_MIN_BUFFERS / BCACHE_HOLD_MAX];
static struct bbuf *busy_held[BCACHE_MIN_BUFFERS];
static struct bbuf *busy_own; /* the block the miss holds, or NULL */

/** Let go of the blocks the row's holders have, if they have any. */
static void busy_let_go(void)
{
    process_t *was = thread_proc;
    unsigned i;

    for (i = 0; i < BCACHE_MIN_BUFFERS; i++) {
        if (busy_held[i]) {
            thread_proc = &busy_holders[i / BCACHE_HOLD_MAX];
            bcache_release(busy_held[i]);
            busy_held[i] = 0;
        }
    }
    thread_proc = was;
}

/** End what the row's search waits for, at its BUSY_MOST-th yield or sleep:
 * more than the turns a search makes with nothing to show, and counted, so that
 * no clock and no other thread has a part in the row. */
static void busy_progress(void)
{
    process_t *was = thread_proc;
    struct bbuf *b = busy_on;

    if (!b || ++busy_turns < BUSY_MOST) {
        return;
    }
    busy_on = 0;
    if (busy_kind >= BUSY_HELD) {
        busy_let_go();
        return;
    }
    thread_proc = &drop_proc;
    if (busy_kind == BUSY_READ) {
        bcache_unshare(b);
    } else {
        wb_take();
        CHECK(write_buffer_flags(b, 0) == 0, "the image's write ends");
        let_go(b);
        wb_give();
    }
    thread_proc = was;
}

/** Bring in `n` blocks that wait for the state block DROP_BLK has now, by an
 * order when `by_order` and else as pointer blocks do. */
static void busy_fill(unsigned n, int by_order)
{
    struct bbuf *b;
    unsigned i;

    for (i = 0; i < n; i++) {
        if (by_order) {
            CHECK(bcache_order_after(&disk, DROP_BLK) == 0, "an order on the block is kept");
            drop_entry(100 + i, 1);
            bcache_order_end();
            continue;
        }
        b = bcache_get_blank(&disk, 100 + i);
        CHECK(b != 0, "the row fills the cache");
        if (!b) {
            return;
        }
        bcache_dirty_pointer(b, 1, 1);
        bcache_release(b);
    }
}

/** Have others hold the whole cache, unchanged, but for the block above theirs
 * that the caller takes for the rows of BUSY_ABOVE and BUSY_FULL. */
static void busy_hold(int kind)
{
    process_t *was = thread_proc;
    unsigned i, n = kind < BUSY_ABOVE ? BCACHE_MIN_BUFFERS : BCACHE_MIN_BUFFERS - 1;

    for (i = 0; i < n; i++) {
        thread_proc = &busy_holders[i / BCACHE_HOLD_MAX];
        thread_proc->pid = 80 + (int)(i / BCACHE_HOLD_MAX);
        busy_held[i] = bcache_get_blank(&disk, 100 + i);
        CHECK(busy_held[i] != 0, "another process holds an unchanged block");
    }
    thread_proc = was;
    busy_on = busy_held[0];
    if (kind >= BUSY_ABOVE) {
        busy_own = bcache_get_blank(&disk, 199);
        CHECK(busy_own != 0, "the miss holds the highest block");
    }
    CHECK(bcache_resident() == BCACHE_MIN_BUFFERS, "the held blocks are the whole cache");
    heap_low = kind >= BUSY_LOW;
    heap_full = kind == BUSY_FULL;
}

/** Make ready what the row of `kind` waits for. */
static void busy_ready(int kind)
{
    struct bbuf *b;

    if (kind >= BUSY_HELD) {
        busy_hold(kind);
        return;
    }
    if (kind == BUSY_READ) {
        b = bcache_get_blank(&disk, DROP_BLK);
        CHECK(b != 0, "the row gets the block to be read");
        if (b) {
            bcache_dirty(b);
            bcache_release(b);
            busy_fill(BCACHE_MIN_BUFFERS - 1, 0);
            busy_on = bcache_share(&disk, DROP_BLK);
        }
        CHECK(busy_on != 0, "a reader has the dirty block in place");
        return;
    }
    drop_ready(DROP_IMAGE);
    CHECK(bcache_sync_block(&disk, DROP_FIRST) == 0, "the newer state may follow the older");
    busy_fill(BCACHE_MIN_BUFFERS - 2, 1); /* the last takes the synced block's buffer */
    b = index_find(&disk, DROP_BLK);
    CHECK(b && b->older, "the block's older image is not yet written");
    if (b && b->older) {
        busy_on = b->older;
        write_begin(busy_on);
    }
}

/**
 * A miss meets a cache with nothing to take, where all waits for something that
 * ends by itself. It must have its buffer once that has ended, and not fail for
 * having looked a count of times.
 */
static void busy_row(int kind)
{
    static const char *const kinds[] = {"a block being read",
                                        "an image being written",
                                        "blocks held unchanged",
                                        "blocks held unchanged, the heap low",
                                        "a block held above them, the heap low",
                                        "a block held above them, the heap full"};
    int made = kind == BUSY_HELD || kind == BUSY_ABOVE;
    uint32_t written = 0;
    struct bbuf *b;

    CHECK(bcache_invalidate(&disk) == 0, "the row of a busy cache starts with no buffers");
    (void)bcache_shrink(100000, 0, &written);
    bcache_sync_last(&disk, 0, 0, 0);
    bcache_set_limit(BCACHE_MIN_BUFFERS);
    drop_proc.pid = 72;
    busy_turns = 0;
    busy_kind = kind;
    busy_ready(kind);
    b = bcache_get_blank(&disk, 200);
    CHECK(b != 0, "a miss waits for what the whole cache waits for");
    printf("bcache_lock_hosttest: busy cache, %s: %d yields, buffer %d\n", kinds[kind], busy_turns,
           b != 0);
    CHECK((busy_turns < BUSY_MOST) == made, "and for nothing that a new buffer spares it");
    CHECK(bcache_resident() == BCACHE_MIN_BUFFERS + made,
          "the cache passes its limit by the one buffer, and only there");
    if (b) {
        bcache_release(b);
    }
    if (busy_own) {
        bcache_release(busy_own);
        busy_own = 0;
    }
    while (busy_on) {
        busy_progress();
    }
    heap_low = heap_full = 0;
    CHECK(bcache_sync(&disk) == 0, "the busy cache syncs");
    CHECK(bcache_invalidate(&disk) == 0, "and leaves no buffers");
    __builtin_memset(on_disk, 0, sizeof(on_disk));
    bcache_set_limit(48);
}

/** The rows of a busy cache, which `--busy-only` runs alone. */
static void busy_rows(void)
{
    int kind;

    for (kind = BUSY_READ; kind <= BUSY_FULL; kind++) {
        busy_row(kind);
    }
}

int main(int argc, char **argv)
{
    static const int dirty_and_sync[6] = {ROLE_WRITER, ROLE_WRITER, ROLE_WRITER,
                                          ROLE_WRITER, ROLE_SYNCER, ROLE_SYNCER};
    static const int one_buffer[4] = {ROLE_WRITER, ROLE_SYNCER, ROLE_SYNCER, ROLE_SYNCER};
    static const int reserves[6] = {ROLE_WRITER,  ROLE_WRITER,  ROLE_WRITER,
                                    ROLE_RESERVE, ROLE_RESERVE, ROLE_SYNCER};
    static const int shrinkers[6] = {ROLE_WRITER, ROLE_WRITER, ROLE_SYNCER,
                                     ROLE_SYNCER, ROLE_SHRINK, ROLE_SHRINK};
    static const int readers[6] = {ROLE_WRITER, ROLE_READER, ROLE_READER,
                                   ROLE_READER, ROLE_SYNCER, ROLE_SHRINK};
    static process_t main_proc;

    no_wb = getenv("RACH2_BCACHE_NO_WB") != 0;
    main_proc.pid = 1;
    thread_proc = &main_proc;
    if (argc > 1 && __builtin_strcmp(argv[1], "--several-only") == 0) {
        several_row();
        printf("bcache_lock_hosttest: several writes: %s\n", fails ? "fail" : "pass");
        return fails != 0;
    }
    if (argc > 1 && __builtin_strcmp(argv[1], "--drop-only") == 0) {
        drop_rows();
        printf("bcache_lock_hosttest: drops: %s\n", fails ? "fail" : "pass");
        return fails != 0;
    }
    if (argc > 1 && __builtin_strcmp(argv[1], "--busy-only") == 0) {
        busy_rows();
        printf("bcache_lock_hosttest: busy cache: %s\n", fails ? "fail" : "pass");
        return fails != 0;
    }
    release_reclaim_rows();
    delayed_first_row(0);
    delayed_first_row(1);
    delayed_first_row(2);
    reuse_wait_row(0);
    reuse_wait_row(1);
    reuse_wait_row(2);
    bcache_set_limit(48);
    rival_row(0);
    rival_row(1);
    rival_row(2);
    rival_way_row(0);
    rival_way_row(1);
    left_turn_row();
    drop_rows();
    busy_rows();
    CHECK(bcache_invalidate(&disk) == 0, "the rival's rows leave no disk buffers");
    __builtin_memset(image, 0, sizeof(image));
    bcache_sync_last(&disk, yield_last, 0, 0);

    /* Several threads dirty, write and sync the buffers of one device, more
     * blocks than the cache holds, so that misses write dirty victims. */
    run_row("dirty and sync", 6, dirty_and_sync, 0, BLOCKS, 20000);
    /* A sync races the dirtying of one buffer, which its writer changes in
     * two halves. */
    run_row("one buffer", 4, one_buffer, 5, 1, 20000);
    /* Reserves run beside writers and a sync. */
    run_row("reserve", 6, reserves, 0, BLOCKS, 20000);

    run_row("shrink", 6, shrinkers, 0, BLOCKS, 20000);
    /* Blocks are read in place beside a writer, a sync and a shrink: many
     * blocks, which are evicted, and then two, which are always wanted. */
    run_row("readers", 6, readers, 0, BLOCKS, 20000);
    run_row("readers of two", 6, readers, 7, 2, 20000);
    CHECK(shares > 1000, "and the readers had blocks in place");

    /* The device has a journal, and each sync several writes out. */
    CHECK(bcache_invalidate(&disk) == 0, "the readers' rows leave no disk buffers");
    several_row();

    if (fails) {
        printf("bcache_lock_hosttest: %d failures\n", fails);
        return 1;
    }
    printf("bcache_lock_hosttest: ok\n");
    return 0;
}
