/*
 * bcache_journal_hosttest.c: the buffer cache, rach2/sys/fs/bcache.c, under a
 * journal of a few lines: no way out of the cache takes a sector the journal
 * keeps.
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
 * The devices are images in memory. Their write asks the cache first whether a
 * sector is one the journal keeps (`bcache_journal_check`), as the block layer
 * does in the kernels the tests boot, so a way out that forgot to ask stops the
 * test at once; the rows also compare the image's bytes.
 *
 * The journal has one record, `record`, which a buffer in a transaction has in
 * its `journal`. `tx_change` changes a range and keeps it, `tx_commit` lets it
 * go, and `wrote`, the cache's call at the end of a write, takes the record off
 * once the version written is the one let go. A range is a whole buffer, as on
 * a volume with blocks of 4 KiB, or one of its four blocks of 1 KiB.
 */

#include "../../rach2/sys/fs/bcache.h"
#include "../../rach2/sys/lib/kerrno.h"
#include "../../rach2/sys/proc/process.h"

extern int printf(const char *fmt, ...);
extern int fork(void);
extern int waitpid(int pid, int *status, int options);
extern void _exit(int status);
extern int fflush(void *stream);

process_t proc_a;
struct percpu cpu_table[NR_CPUS] = {{.current = &proc_a}};
static int fails;
static const char *row; /* the row under way, for a failure's line */

/** Count a failed check and print the row and `what`. */
static void check(int ok, const char *what)
{
    if (!ok) {
        fails++;
        printf("bcache_journal_hosttest: FAIL: %s: %s\n", row, what);
    }
}

/* Set in a child that is to panic: its exit status is then 42. */
static int panic_wanted;

/** The kernel's panic: the end of a child that expects one, or of the test. */
void k_panic(const char *s)
{
    if (!panic_wanted) {
        printf("bcache_journal_hosttest: FAIL: %s: panic: %s\n", row, s);
        (void)fflush(0);
    }
    _exit(panic_wanted ? 42 : 44);
}

/* Whether the caller counts as a file lock's holder, as a thread that commits a
 * journal or has a handle open does. */
static int in_journal;

/** The mount table's answer: `in_journal`. */
int vfs_ns_held_by_caller(void)
{
    return in_journal;
}

static int failed_rc; /* what the cache recorded against a device */

/** Record a failed write. */
void vfs_device_failed(block_device_t *dev, uint64_t lba, int rc)
{
    (void)dev;
    (void)lba;
    failed_rc = rc;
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

/** Wake no one, as `wq_wake_all`. */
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

/** The service point of a long sort: nobody else runs here. */
void sched_service_point(void)
{}

/* The other processor of spinlock_host.c, and the times it ran in a row. */
extern void (*host_spin_hook)(struct spinlock *lock);
static int touches;

/** The end of a turn of a victim search: nobody else runs here. */
void sched_give_way(void)
{}

/* What another thread does when this one waits. */
static void (*wait_hook)(void);

/** A wait, which in one thread would never end unless `wait_hook` ends it. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    void (*hook)(void) = wait_hook;

    (void)wq;
    wait_hook = 0;
    if (hook) {
        hook();
        if (cond(arg)) {
            return 0;
        }
    }
    printf("bcache_journal_hosttest: FAIL: %s: a wait without an end\n", row);
    (void)fflush(0);
    _exit(1);
    return 0;
}

/** A killable wait, as `wq_wait_event_nointr`. */
int wq_wait_event_killable(wait_queue_t *wq, wq_cond_fn cond, void *arg, const char *name)
{
    (void)name;
    return wq_wait_event_nointr(wq, cond, arg);
}

/* The volumes: `disk` and `above`, which stands on it as a loop device does,
 * each with a journal, and `plain` without one. */
#define BLOCKS  256u
#define SECTORS (BLOCKS * 8u)
#define OLD     0x11 /* every byte of the images at a row's start */
static unsigned char image_disk[SECTORS * 512u];
static unsigned char image_above[SECTORS * 512u];
static unsigned char image_plain[SECTORS * 512u];
static int fail_reads, fail_writes;
static uint32_t disk_writes, above_writes; /* the requests each has had */
static void (*write_hook)(void);           /* runs once, inside the next write */
static void (*read_hook)(void);            /* and at the end of the next read of a run */
/* The thread commits the journal of `disk`: a handle opened there now would
 * wait for it for ever. */
static int committing;

/** A device's read. */
static int image_read(block_device_t *d, uint64_t lba, uint32_t count, void *buf)
{
    void (*hook)(void) = read_hook;

    if (fail_reads) {
        return -EIO;
    }
    __builtin_memcpy(buf, (unsigned char *)d->drvdata + lba * 512u, count * 512u);
    if (hook && count > 8) {
        read_hook = 0;
        hook();
    }
    return 0;
}

/** A device's write: the question of the disk's driver, the hook, the bytes. */
static int image_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    void (*hook)(void) = write_hook;

    bcache_journal_check(d, lba, count);
    if (hook) {
        write_hook = 0;
        hook();
    }
    if (fail_writes) {
        return -EIO;
    }
    __builtin_memcpy((unsigned char *)d->drvdata + lba * 512u, buf, count * 512u);
    return 0;
}

/** The write of `disk`. */
static int disk_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    disk_writes++;
    return image_write(d, lba, count, buf);
}

/** The write of `above`, which opens a handle on the volume below. */
static int above_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    above_writes++;
    check(!committing, "a commit writes back for the device that stands on it");
    return image_write(d, lba, count, buf);
}

static block_device_t disk = {.sector_size = 512,
                              .sector_count = SECTORS,
                              .flags = BLOCK_FAULT_SAFE,
                              .max_sectors = 64,
                              .read = image_read,
                              .write = disk_write,
                              .drvdata = image_disk};
static block_device_t above = {.sector_size = 512,
                               .sector_count = SECTORS,
                               .flags = BLOCK_FAULT_SAFE,
                               .max_sectors = 64,
                               .read = image_read,
                               .write = above_write,
                               .drvdata = image_above};
static block_device_t plain = {.sector_size = 512,
                               .sector_count = SECTORS,
                               .flags = BLOCK_FAULT_SAFE,
                               .max_sectors = 64,
                               .read = image_read,
                               .write = image_write,
                               .drvdata = image_plain};

/** A block request, made by the device's own read or write. */
int block_request(block_device_t *device, int write, uint64_t lba, uint32_t count, void *data)
{
    return write ? device->write(device, lba, count, data) : device->read(device, lba, count, data);
}

/* ---- the journal ---- */

static int record;            /* what a buffer in a transaction has in `journal` */
static uint64_t let[BLOCKS];  /* the version each block was let go at, or 0 */
static uint32_t told_calls;   /* the calls of `wrote`, and the last one's words */
static uint32_t told[BLOCKS]; /* the sectors of each block it named, of all calls */
static uint64_t told_version;
static int told_rc;
static int halts; /* it halts the device at a failure, as an abort does */

/** The journal's end of a write (`bcache_journal`). */
static void wrote(void *arg, struct bbuf *b, uint32_t sectors, uint64_t version, int rc)
{
    check(arg == &record, "the journal is told with its argument");
    check(b->holder == (int)proc_a.pid, "and with the buffer held");
    told_calls++;
    told[b->blk] |= sectors;
    told_version = version;
    told_rc = rc;
    if (rc != 0 && halts) {
        bcache_halt_writes(b->dev);
    }
    if (rc == 0 && let[b->blk] && version >= let[b->blk] && !b->kept) {
        b->journal = 0;
        let[b->blk] = 0;
    }
}

/** Change the range [`at`, `at` + `len`) of block `blk` to `byte` in a
 * transaction. */
static void tx_change(block_device_t *d, uint64_t blk, uint32_t at, uint32_t len, int byte)
{
    struct bbuf *b = bcache_get(d, blk);

    b->journal = &record;
    __builtin_memset(b->data + at, byte, len);
    bcache_journal_hold(b, at, len);
    let[blk] = 0;
    bcache_release(b);
}

/** The transaction that changed the range is on the medium. */
static void tx_commit(block_device_t *d, uint64_t blk, uint32_t at, uint32_t len)
{
    struct bbuf *b = bcache_get(d, blk);

    let[blk] = bcache_journal_let(b, at, len);
    check(let[blk] != 0, "a range let go has a version");
    bcache_release(b);
}

/** The block of the range is freed: its record goes, and its bytes nowhere. */
static void tx_forget(block_device_t *d, uint64_t blk, uint32_t at, uint32_t len)
{
    struct bbuf *b = bcache_get(d, blk);

    bcache_journal_drop(b, at, len);
    b->journal = 0;
    let[blk] = 0;
    bcache_release(b);
}

/** Write `byte` into a part of block `blk` as a file's data does. */
static void data_write(block_device_t *d, uint64_t blk, uint32_t at, uint32_t len, int byte,
                       uint64_t owner)
{
    struct bbuf *b = bcache_get(d, blk);

    __builtin_memset(b->data + at, byte, len);
    bcache_dirty_part(b, at, len, owner);
    bcache_release(b);
}

/** Whether every byte of the range of block `blk` is `byte` on the device. */
static int on_disk(const block_device_t *d, uint64_t blk, uint32_t at, uint32_t len, int byte)
{
    const unsigned char *p = (const unsigned char *)d->drvdata + blk * 4096u + at;
    uint32_t i;

    for (i = 0; i < len && p[i] == byte; i++) {
    }
    return i == len;
}

/** Whether the cache has block `blk` with `byte` in the whole range. */
static int in_cache(block_device_t *d, uint64_t blk, uint32_t at, uint32_t len, int byte)
{
    uint32_t i;
    struct bbuf *b;
    int same;

    if (!bcache_cached(d, blk)) {
        return 0;
    }
    b = bcache_get(d, blk);
    for (i = 0; i < len && b->data[at + i] == byte; i++) {
    }
    same = i == len;
    bcache_release(b);
    return same;
}

/** Begin the row `name`: an empty cache of `limit` buffers, images of old
 * bytes, and a journal on `disk`. */
static void begin(const char *name, uint32_t limit)
{
    block_device_t *devs[3];
    uint32_t written = 0;
    int i;

    row = name;
    devs[0] = &disk;
    devs[1] = &above;
    devs[2] = &plain;
    fail_reads = fail_writes = halts = in_journal = committing = 0;
    write_hook = 0;
    read_hook = 0;
    host_spin_hook = 0;
    touches = 0;
    wait_hook = 0;
    for (i = 0; i < 3; i++) {
        (void)bcache_journal(devs[i], 0, 0);
        (void)bcache_drop(devs[i]);
        devs[i]->flags &= ~BLOCK_GONE;
        __builtin_memset(devs[i]->drvdata, OLD, SECTORS * 512u);
    }
    (void)bcache_shrink(100000, 0, &written);
    check(bcache_resident() == 0 && bcache_dirty_count() == 0, "a row begins with no buffer");
    above.backing = 0;
    __builtin_memset(let, 0, sizeof(let));
    __builtin_memset(told, 0, sizeof(told));
    told_calls = disk_writes = above_writes = 0;
    told_rc = failed_rc = 0;
    bcache_set_limit(limit);
    check(bcache_journal(&disk, wrote, &record) == 0, "a device takes a journal");
}

/** Run `fn` in a child, which is to end with a panic. */
static void panics(void (*fn)(void), const char *what)
{
    int status = 0, pid = fork();

    if (pid == 0) {
        panic_wanted = 1;
        fn();
        _exit(43);
    }
    check(waitpid(pid, &status, 0) == pid && status == 42 << 8, what);
}

/* ---- every way out ---- */

/** Change `n` blocks of `plain`, each a miss. A miss takes a clean buffer near
 * the head of the release order when it finds one, and these leave none, so
 * each looks at every buffer in turn and writes the dirty one it takes. */
static void crowd(uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n; i++) {
        struct bbuf *b = bcache_get(&plain, i);

        check(b != 0, "a miss finds a buffer");
        if (b) {
            bcache_dirty(b);
            bcache_release(b);
        }
    }
}

/** A sync with its flush. */
static void way_sync(void)
{
    check(bcache_sync(&disk) == 0, "a sync succeeds");
}

/** The flusher's write-back. */
static void way_writeback(void)
{
    check(bcache_writeback(&disk, bcache_marks()) == 0, "a write-back succeeds");
}

/** The sync of a file, whose data is in the buffer too. */
static void way_owned(void)
{
    check(bcache_sync_owned(&disk, 7) == 0, "a file's sync succeeds");
}

/** The write of one block. */
static void way_block(void)
{
    check(bcache_sync_block(&disk, 5) == 0, "a block's sync succeeds");
}

/** The write of one block and those that wait for it. */
static void way_ordered(void)
{
    check(bcache_sync_block_ready(&disk, 5) == 0 && bcache_sync_block_ordered(&disk, 5) == 0 &&
              bcache_sync_waiting(&disk, 5) == 0,
          "a block's ordered sync succeeds");
}

/** The write of an owner's part of a block. */
static void way_slot(void)
{
    bcache_sync_slots(&disk, 256);
    check(bcache_sync_slot(&disk, 5, 7) == 1, "a part of a block goes with the whole of it");
    bcache_sync_slots(&disk, 0);
    (void)bcache_sync_block(&disk, 5);
}

/** A write through the cache, whose answer the row `through_row` checks. */
static void way_through(void)
{
    struct bbuf *b = bcache_get(&disk, 5);

    (void)bcache_write(b);
    bcache_release(b);
}

/** Misses past the cache's size. */
static void way_evict(void)
{
    crowd(200);
}

/** Misses that find clean buffers to take. */
static void way_clean(void)
{
    uint32_t i;

    for (i = 0; i < 200; i++) {
        bcache_release(bcache_get(&plain, i));
    }
}

/** Reclaim. */
static void way_shrink(void)
{
    uint32_t written = 0;

    (void)bcache_shrink(100000, 1, &written);
}

/** The writes that make room before misses. */
static void way_reserve(void)
{
    crowd(100);
    (void)bcache_reserve(&plain, 64);
}

/** What an O_DIRECT write does to a copy in the cache. */
static void way_forget(void)
{
    bcache_forget(&disk, 5);
}

/** The drop of a device's buffers, refused while a transaction has one. */
static void way_invalidate(void)
{
    if (bcache_invalidate(&disk) == 0) {
        check(!bcache_cached(&disk, 5), "an invalidation drops the block");
    }
}

/* The ways. `writes` is the sectors one writes of a buffer whose third and
 * fourth are kept and whose first two are a file's data: reclaim leaves the
 * buffer, since it could not take it after, and none takes the four that nobody
 * changed, which may be the log's. `places` says that the way writes what was
 * kept once nothing is. */
static const struct way {
    const char *name;
    void (*fn)(void);
    uint32_t writes;
    int places;
} ways[] = {
    {"sync", way_sync, 0x03, 1},
    {"writeback", way_writeback, 0x03, 1},
    {"sync_owned", way_owned, 0x03, 0},
    {"sync_block", way_block, 0x03, 1},
    {"sync_ordered", way_ordered, 0x03, 1},
    {"sync_slot", way_slot, 0x03, 1},
    {"write", way_through, 0x03, 1},
    {"evict", way_evict, 0, 1},
    {"clean victims", way_clean, 0, 0},
    {"shrink", way_shrink, 0, 1},
    {"reserve", way_reserve, 0, 1},
    {"forget", way_forget, 0, 0},
    {"invalidate", way_invalidate, 0, 0},
};
#define WAYS (sizeof(ways) / sizeof(ways[0]))

/** Every way out at a buffer kept whole, or whose second block of 1 KiB is kept
 * and whose first is a file's dirty data; and each again after the commit. */
static void ways_rows(int whole)
{
    uint32_t at = whole ? 0 : 1024, len = whole ? 4096 : 1024, i;

    for (i = 0; i < WAYS; i++) {
        const struct way *w = &ways[i];

        begin(w->name, 64);
        tx_change(&disk, 5, at, len, 0x5A);
        if (!whole) {
            data_write(&disk, 5, 0, 1024, 0xDA, 7);
        }
        check(bcache_state(&disk, 5) == 2, "the device lacks bytes of it");
        check(bcache_dirty_count() == (uint32_t)!whole, "what is kept whole is not dirty");
        disk_writes = 0;
        w->fn();
        check(on_disk(&disk, 5, at, len, OLD), "the kept range stays off the disk");
        check(in_cache(&disk, 5, at, len, 0x5A), "and in the cache");
        if (whole) {
            check(disk_writes == 0 && told_calls == 0, "nothing is written");
        } else {
            check(on_disk(&disk, 5, 0, 1024, w->writes ? 0xDA : OLD), "the data beside it goes");
            check(told[5] == w->writes, "the journal is told what went");
            check(in_cache(&disk, 5, 0, 1024, 0xDA), "and the data stays right in the cache");
        }
        check(bcache_sync(&disk) == 0 && bcache_sync(&plain) == 0, "the rest is written");
        tx_commit(&disk, 5, at, len);
        check(bcache_dirty_count() == 1, "after the commit it is dirty");
        w->fn();
        if (!w->places) {
            check(in_cache(&disk, 5, at, len, 0x5A) && on_disk(&disk, 5, at, len, OLD),
                  "and stays for a write");
            check(bcache_sync(&disk) == 0, "which a sync makes");
        }
        check(on_disk(&disk, 5, at, len, 0x5A), "it is in its place");
        check(let[5] == 0, "and the journal has its version back");
        crowd(200);
        check(!bcache_cached(&disk, 5), "and the buffer is one to take again");
    }
}

/** A run of neighbours passes by the one that is kept, and writes alone the one
 * that is kept in part. */
static void run_row(void)
{
    uint64_t blk;

    begin("run", 64);
    for (blk = 10; blk < 18; blk++) {
        data_write(&disk, blk, 0, 4096, 0xD0, 7);
    }
    tx_change(&disk, 13, 0, 4096, 0x5A);
    tx_change(&disk, 15, 2048, 1024, 0x5A);
    check(bcache_dirty_count() == 7, "a block kept whole is dirty no more");
    check(bcache_sync(&disk) == 0 && disk_writes == 5, "a sync of the run makes five requests");
    check(on_disk(&disk, 10, 0, 3 * 4096, 0xD0) && on_disk(&disk, 14, 0, 4096, 0xD0) &&
              on_disk(&disk, 16, 0, 2 * 4096, 0xD0),
          "the neighbours are on the disk");
    check(on_disk(&disk, 13, 0, 4096, OLD), "the kept one is not");
    check(on_disk(&disk, 15, 0, 2048, 0xD0) && on_disk(&disk, 15, 2048, 1024, OLD) &&
              on_disk(&disk, 15, 3072, 1024, 0xD0),
          "and of the other only what may go");
    check(told_calls == 7 && told[12] == 0xFF && told[13] == 0 && told[15] == 0xCF,
          "the journal is told of each buffer, with its sectors");
    check(bcache_dirty_count() == 0, "nothing is left to write");
    tx_commit(&disk, 13, 0, 4096);
    tx_commit(&disk, 15, 2048, 1024);
    disk_writes = 0;
    check(bcache_sync(&disk) == 0 && disk_writes == 2 && on_disk(&disk, 13, 0, 4096, 0x5A) &&
              on_disk(&disk, 15, 2048, 1024, 0x5A),
          "after the commit both go, and nothing else");
}

/* ---- versions ---- */

static struct bbuf *late;     /* the buffer whose write ends late */
static uint64_t late_version; /* the version it was given meanwhile */

/** Inside the write of `late`: a younger commit lets its bytes go again. */
static void let_again(void)
{
    __builtin_memset(late->data, 0x6B, 4096);
    late_version = bcache_journal_let(late, 0, 4096);
}

/** A write that ends after the bytes have changed again: the journal hears the
 * older version, and the newer bytes are written after. */
static void late_row(int run)
{
    begin(run ? "late write of a run" : "late write", 64);
    tx_change(&disk, 5, 0, 4096, 0x5A);
    tx_commit(&disk, 5, 0, 4096);
    if (run) {
        data_write(&disk, 6, 0, 4096, 0xD0, 7);
    }
    late = bcache_get(&disk, 5);
    bcache_release(late);
    write_hook = let_again;
    check(bcache_sync_unflushed(&disk) == 0 && late_version != 0, "the write goes");
    check(told[5] == 0xFF && let[5] == 0, "the journal is told of the first version");
    check(late->dirty && late->owed == 0xFF, "the newer bytes are still to be written");
    let[5] = late_version;
    late->journal = &record;
    check(bcache_sync(&disk) == 0 && on_disk(&disk, 5, 0, 4096, 0x6B), "and the next sync does");
    check(told_version >= late_version && late->journal == 0 && !late->dirty,
          "with their version, which ends the record");
}

/** The version `wrote` names is older than a commit's made during the write. */
static void version_row(void)
{
    begin("version", 64);
    tx_change(&disk, 5, 0, 4096, 0x5A);
    tx_commit(&disk, 5, 0, 4096);
    late = bcache_get(&disk, 5);
    bcache_release(late);
    write_hook = let_again;
    check(bcache_sync_block(&disk, 5) == 0, "the write goes");
    check(told_version < late_version, "a write that ends late names the older version");
}

/** A failed write is told, and leaves everything to be written again. */
static void fail_row(void)
{
    begin("failed write", 64);
    tx_change(&disk, 5, 1024, 1024, 0x5A);
    data_write(&disk, 5, 0, 1024, 0xDA, 7);
    data_write(&disk, 5, 3072, 1024, 0xDB, 7);
    fail_writes = 1;
    check(bcache_sync(&disk) == -EIO && told_rc == -EIO && told[5] == 0xC3 && failed_rc == -EIO,
          "the journal is told of a failure");
    fail_writes = 0;
    tx_commit(&disk, 5, 1024, 1024);
    check(bcache_sync(&disk) == 0 && on_disk(&disk, 5, 0, 1024, 0xDA) &&
              on_disk(&disk, 5, 1024, 1024, 0x5A) && on_disk(&disk, 5, 3072, 1024, 0xDB),
          "and the next sync writes all of it");
    tx_change(&disk, 9, 0, 4096, 0x5A);
    tx_commit(&disk, 9, 0, 4096);
    halts = fail_writes = 1;
    check(bcache_sync(&disk) == -EIO, "a journal may halt the device from that call");
    fail_writes = 0;
    check(bcache_sync(&disk) == -EIO && on_disk(&disk, 9, 0, 4096, OLD),
          "and nothing is written after it");
}

/* ---- a full cache ---- */

/** Reclaim with every buffer kept but one: each miss takes that one, clean or
 * dirty; with none left a miss fails and does not hang; after the commit all is
 * as before. */
static void full_row(uint32_t at, uint32_t len)
{
    uint64_t blk;
    int error = 0;

    begin("full cache", 16);
    for (blk = 0; blk < 15; blk++) {
        tx_change(&disk, blk, at, len, 0x5A);
    }
    crowd(40);
    data_write(&plain, 50, 0, 4096, 0xDD, 3);
    crowd(40);
    check(on_disk(&plain, 50, 0, 4096, 0xDD), "a dirty block is written for a miss");
    for (blk = 0; blk < 15; blk++) {
        check(in_cache(&disk, blk, at, len, 0x5A), "a kept block stays");
    }
    check(disk_writes == 0, "and nothing of the transaction is written");
    tx_change(&disk, 15, at, len, 0x5A);
    check(bcache_get_status(&plain, 60, 0, &error) == 0 && error == -ENOMEM,
          "with every buffer kept a miss fails, and ends");
    for (blk = 0; blk < 16; blk++) {
        tx_commit(&disk, blk, at, len);
    }
    crowd(40);
    for (blk = 0; blk < 16; blk++) {
        check(on_disk(&disk, blk, at, len, 0x5A), "after the commit misses write the blocks");
    }
}

/** Before each take of a lock, another thread takes a kept block and lets it
 * go; more takes than any search needs end the test. */
static void touch_kept(struct spinlock *lock)
{
    (void)lock;
    host_spin_hook = 0;
    bcache_release(bcache_get(&disk, 3));
    if (++touches > 1000) {
        printf("bcache_journal_hosttest: FAIL: %s: a search without an end\n", row);
        (void)fflush(0);
        _exit(1);
    }
    host_spin_hook = touch_kept;
}

/** A search of a cache that is kept whole ends, though kept buffers are let go
 * all the while. The cache has more buffers than a batch of the search, so
 * that some are let go during a turn. The one let go is kept whole for `form`
 * 0, has a record alone for 1, and is kept in part and dirty in part for 2. */
static void search_row(int form)
{
    uint64_t blk;
    int error = 0;

    begin(form == 0   ? "search past a kept buffer"
          : form == 1 ? "search past a record's buffer"
                      : "search past one kept in part and dirty in part",
          48);
    for (blk = 0; blk < 48; blk++) {
        tx_change(&disk, blk, 0, 4096, 0x5A);
    }
    if (form != 0) {
        struct bbuf *b = bcache_get(&disk, 3);

        bcache_journal_drop(b, 0, form == 1 ? 4096 : 1024);
        bcache_release(b);
    }
    if (form == 2) {
        data_write(&disk, 3, 0, 1024, 0xD7, 7);
    }
    host_spin_hook = touch_kept;
    check(bcache_get_status(&plain, 60, 0, &error) == 0 && error == -ENOMEM,
          "a miss ends without a buffer");
    host_spin_hook = 0;
    check(touches > 2 * 16, "after turns in which kept buffers were let go");
}

/** While a run is read: block 12 of it is changed in part, written and
 * dropped from the cache. */
static void write_in_run(void)
{
    data_write(&disk, 12, 1024, 1024, 0xD5, 7);
    check(bcache_sync_unflushed(&disk) == 0, "a write lands during a read of a run");
    bcache_forget(&disk, 12);
}

/** A run read before a write in part does not bring the older bytes back. */
static void fill_row(void)
{
    begin("read of a run", 64);
    bcache_release(bcache_get(&disk, 9));
    read_hook = write_in_run;
    bcache_release(bcache_get(&disk, 10));
    check(read_hook == 0 && in_cache(&disk, 10, 0, 4096, OLD), "a run is read");
    bcache_release(bcache_get(&disk, 12));
    check(in_cache(&disk, 12, 1024, 1024, 0xD5), "and the newer bytes are those of the cache");
}

/** The buffers a journal keeps are no spare of a short heap. */
static void spare_row(void)
{
    uint64_t blk;

    begin("heap spare", 64);
    way_clean();
    check(bcache_heap_spare() == 32, "half of a clean cache is spare");
    for (blk = 0; blk < 40; blk++) {
        tx_change(&disk, blk, 0, 4096, 0x5A);
    }
    check(bcache_heap_spare() == 16, "but for the kept ones and an eighth beside them");
    for (blk = 0; blk < 40; blk++) {
        tx_forget(&disk, blk, 0, 4096);
    }
    check(bcache_heap_spare() == 32, "until they are let go");
}

/* ---- records, checks, freed blocks ---- */

/** A clean buffer with a record keeps its block, and is let go with it. */
static void record_row(void)
{
    struct bbuf *b;
    uint32_t written = 0;

    begin("record", 64);
    b = bcache_get(&disk, 5);
    b->journal = &record;
    bcache_release(b);
    crowd(200);
    (void)bcache_shrink(100000, 1, &written);
    bcache_forget(&disk, 5);
    check(bcache_invalidate(&disk) == -EBUSY, "a device in a transaction is not dropped");
    check(b->dev == &disk && b->blk == 5 && b->journal == &record, "a record keeps its buffer");
    data_write(&disk, 5, 0, 1024, 0xDA, 7);
    (void)bcache_shrink(100000, 1, &written);
    check(on_disk(&disk, 5, 0, 1024, 0xDA) && in_cache(&disk, 5, 0, 1024, 0xDA),
          "also when reclaim has written what else it has");
    b = bcache_get(&disk, 5);
    b->journal = 0;
    bcache_release(b);
    bcache_forget(&disk, 5);
    check(!bcache_cached(&disk, 5), "and without it the buffer goes");
}

/** `checked` is clear in a buffer just given a block, by each way it gets one,
 * and for a range that was freed or given to a file. */
static void checked_row(void)
{
    struct bbuf *b;
    int i, clear = 1;

    begin("checked", 16);
    b = bcache_get(&disk, 5);
    check(b->checked == 0, "a block read is not checked");
    b->checked = 0xFF;
    bcache_release(b);
    for (i = 0; i < 64; i++) {
        b = i % 2 ? bcache_get_blank(&disk, (uint64_t)(100 + i)) : bcache_get(&plain, (uint64_t)i);
        clear &= b->checked == 0;
        b->checked = 0xFF;
        bcache_release(b);
    }
    for (i = 0; i < 64; i++) {
        b = bcache_get(&plain, (uint64_t)(80 + i)); /* in order, so read in runs */
        clear &= b->checked == 0;
        b->checked = 0xFF;
        bcache_release(b);
    }
    check(clear, "nor is one in a buffer that was, read alone, in a run or blank");
    fail_reads = 1;
    check(bcache_get(&disk, 5) == 0, "a read fails");
    fail_reads = 0;
    b = bcache_get(&disk, 5);
    check(b->checked == 0, "and the block read after it is not checked");
    b->checked = 0xFF;
    bcache_dirty_part(b, 1024, 1024, 7);
    check(b->checked == 0xF3, "a file's data is not checked");
    bcache_journal_drop(b, 2048, 1024);
    check(b->checked == 0xC3, "nor is a freed block");
    bcache_release(b);
}

/** The bytes of a freed block go nowhere, kept or let go already, whatever is
 * written beside them; and a file that has the block next writes its own. */
static void drop_row(void)
{
    begin("freed block", 64);
    tx_change(&disk, 5, 1024, 1024, 0x5A);
    tx_change(&disk, 5, 2048, 1024, 0x5B);
    tx_commit(&disk, 5, 2048, 1024);
    tx_forget(&disk, 5, 1024, 1024);
    tx_forget(&disk, 5, 2048, 1024);
    check(bcache_dirty_count() == 0 && bcache_state(&disk, 5) == 1, "both are given up");
    data_write(&disk, 5, 0, 1024, 0xDA, 7);
    check(bcache_sync(&disk) == 0 && on_disk(&disk, 5, 0, 1024, 0xDA), "data beside them goes");
    check(on_disk(&disk, 5, 1024, 2048, OLD), "without them");
    data_write(&disk, 5, 1024, 1024, 0xDB, 8);
    check(bcache_sync(&disk) == 0 && on_disk(&disk, 5, 1024, 1024, 0xDB) &&
              on_disk(&disk, 5, 2048, 1024, OLD),
          "and a file's bytes in one of them do");
    tx_change(&disk, 6, 0, 4096, 0x5A);
    tx_forget(&disk, 6, 0, 4096);
    crowd(200);
    check(!bcache_cached(&disk, 6) && on_disk(&disk, 6, 0, 4096, OLD),
          "a freed block's buffer is taken without a write");
}

/** Two files in one buffer: the sync of either writes it, with a journal and
 * without; a mark of the whole buffer gives it to one again. */
static void part_row(block_device_t *d)
{
    begin("two files in a buffer", 64);
    data_write(d, 5, 0, 1024, 0xD7, 7);
    data_write(d, 5, 1024, 1024, 0xD8, 8);
    check(bcache_sync_owned(d, 7) == 0 && on_disk(d, 5, 0, 1024, 0xD7),
          "the first file's sync writes its block");
    data_write(d, 7, 0, 1024, 0xD7, 7);
    check(bcache_sync_owned(d, 8) == 0 && on_disk(d, 7, 0, 1024, OLD),
          "a buffer with one file's data is not written by another's");
    data_write(d, 5, 0, 1024, 0xE7, 7);
    data_write(d, 5, 1024, 1024, 0xE8, 8);
    check(bcache_sync_owned(d, 8) == 0 && on_disk(d, 5, 1024, 1024, 0xE8),
          "and the second file's its own");
    data_write(d, 6, 0, 4096, 0xD7, 7);
    data_write(d, 6, 0, 4096, 0xD8, 8);
    check(bcache_sync_owned(d, 7) == 0 && on_disk(d, 6, 0, 4096, OLD) &&
              bcache_sync_owned(d, 8) == 0 && on_disk(d, 6, 0, 4096, 0xD8),
          "a whole buffer is its last owner's alone");
}

/** `data_write` as ext2 does it, which names the file of each sector too. */
static void file_write(block_device_t *d, uint64_t blk, uint32_t at, uint32_t len, int byte,
                       uint32_t file)
{
    struct bbuf *b = bcache_get(d, blk);

    bcache_data(b, at, len, file, 0);
    bcache_release(b);
    data_write(d, blk, at, len, byte, file);
}

/** A removed file's data goes to no disk with a journal, but for what went
 * dirty before a mark, what lies in a buffer with another file's, and a held
 * buffer; what the journal has beside it goes as ever. */
static void removed_row(void)
{
    struct bbuf *b;
    uint64_t mark;

    begin("a removed file", 64);
    file_write(&disk, 5, 0, 4096, 0xD7, 7);
    file_write(&disk, 6, 1024, 1024, 0xD7, 7);
    file_write(&disk, 7, 0, 4096, 0xD8, 8);
    bcache_drop_owned(&disk, 7, 0);
    check(!bcache_cached(&disk, 5) && !bcache_cached(&disk, 6), "its buffers are empty");
    check(bcache_dirty_count() == 1 && bcache_sync(&disk) == 0 && disk_writes == 1 &&
              on_disk(&disk, 5, 0, 4096, OLD) && on_disk(&disk, 6, 0, 4096, OLD) &&
              on_disk(&disk, 7, 0, 4096, 0xD8),
          "another file's data goes and none of it");
    file_write(&disk, 5, 0, 4096, 0xE7, 7);
    file_write(&disk, 6, 0, 1024, 0xE7, 7);
    mark = bcache_marks();
    file_write(&disk, 7, 0, 4096, 0xE9, 7);
    bcache_drop_owned(&disk, 7, mark);
    check(bcache_sync(&disk) == 0 && on_disk(&disk, 5, 0, 4096, 0xE7) &&
              on_disk(&disk, 6, 0, 1024, 0xE7) && on_disk(&disk, 7, 0, 4096, 0xD8),
          "what was dirty before the mark goes");
    file_write(&disk, 8, 0, 1024, 0xD7, 7);
    file_write(&disk, 8, 1024, 1024, 0xD8, 8);
    b = bcache_get(&disk, 9);
    __builtin_memset(b->data, 0xD7, 4096);
    bcache_data(b, 0, 4096, 7, 0);
    bcache_dirty_part(b, 0, 4096, 7);
    bcache_drop_owned(&disk, 7, 0);
    bcache_release(b);
    check(bcache_sync(&disk) == 0 && on_disk(&disk, 8, 0, 1024, 0xD7) &&
              on_disk(&disk, 8, 1024, 1024, 0xD8) && on_disk(&disk, 9, 0, 4096, 0xD7),
          "a buffer of two files or a held one goes whole");
    tx_change(&disk, 10, 1024, 1024, 0x5A);
    file_write(&disk, 10, 0, 1024, 0xD7, 7);
    bcache_drop_owned(&disk, 7, 0);
    check(bcache_dirty_count() == 0 && in_cache(&disk, 10, 1024, 1024, 0x5A),
          "a block of the journal's beside it stays in the cache");
    tx_commit(&disk, 10, 1024, 1024);
    check(bcache_sync(&disk) == 0 && on_disk(&disk, 10, 0, 1024, OLD) &&
              on_disk(&disk, 10, 1024, 1024, 0x5A),
          "and goes alone");
    file_write(&plain, 5, 0, 4096, 0xD7, 7);
    bcache_drop_owned(&plain, 7, 0);
    check(bcache_sync(&plain) == 0 && on_disk(&plain, 5, 0, 4096, 0xD7),
          "without a journal it goes");
}

/** The data in a range of sectors that a file gives up goes to no disk with a
 * journal, whether the range is looked up block by block or found among the
 * file's dirty buffers, but for the other sectors of a buffer and another
 * file's data. */
static void cut_row(void)
{
    begin("a range given up", 64);
    file_write(&disk, 5, 0, 4096, 0xD7, 7);
    file_write(&disk, 6, 0, 4096, 0xD7, 7);
    file_write(&disk, 7, 0, 4096, 0xD7, 7);
    file_write(&disk, 8, 0, 4096, 0xD8, 8);
    bcache_drop_range(&disk, 7, 6 * 8, 8, 0);
    check(!bcache_cached(&disk, 6) && bcache_dirty_count() == 3,
          "a block of the range has an empty buffer, and no other");
    bcache_drop_range(&disk, 7, 5 * 8 + 2, 4, 0);
    check(bcache_sync(&disk) == 0 && on_disk(&disk, 5, 0, 1024, 0xD7) &&
              on_disk(&disk, 5, 1024, 2048, OLD) && on_disk(&disk, 5, 3072, 1024, 0xD7) &&
              on_disk(&disk, 6, 0, 4096, OLD) && on_disk(&disk, 7, 0, 4096, 0xD7) &&
              on_disk(&disk, 8, 0, 4096, 0xD8),
          "the sectors of the range do not go, and the others do");
    file_write(&disk, 5, 0, 4096, 0xE7, 7);
    file_write(&disk, 20, 0, 4096, 0xE7, 7);
    file_write(&disk, 21, 0, 4096, 0xE7, 7);
    file_write(&disk, 22, 0, 4096, 0xE8, 7 + 4096);
    file_write(&disk, 40, 0, 4096, 0xE7, 7);
    bcache_drop_range(&disk, 7, 20 * 8 + 4, 16 * 8, 0);
    check(!bcache_cached(&disk, 21) && bcache_dirty_count() == 4,
          "a long range is found among the file's buffers");
    check(bcache_sync(&disk) == 0 && on_disk(&disk, 5, 0, 4096, 0xE7) &&
              on_disk(&disk, 20, 0, 2048, 0xE7) && on_disk(&disk, 20, 2048, 2048, OLD) &&
              on_disk(&disk, 21, 0, 4096, OLD) && on_disk(&disk, 22, 0, 4096, 0xE8) &&
              on_disk(&disk, 40, 0, 4096, 0xE7),
          "what the file has outside it goes, and another file's inside it");
}

/** What stays of a range given up: what went dirty before a mark, a buffer
 * with another file's data, a held one, the journal's blocks, and all of it
 * without a journal. */
static void cut_kept_row(void)
{
    struct bbuf *b;
    uint64_t mark;

    begin("a range given up, and what stays", 64);
    file_write(&disk, 5, 0, 4096, 0xF7, 7);
    file_write(&disk, 6, 0, 4096, 0xF7, 7);
    file_write(&disk, 30, 0, 4096, 0xF7, 7);
    mark = bcache_marks();
    file_write(&disk, 7, 0, 4096, 0xF7, 7);
    file_write(&disk, 31, 0, 4096, 0xF7, 7);
    bcache_drop_range(&disk, 7, 5 * 8, 3 * 8, mark);
    bcache_drop_range(&disk, 7, 30 * 8, 16 * 8, mark);
    check(bcache_sync(&disk) == 0 && on_disk(&disk, 5, 0, 4096, 0xF7) &&
              on_disk(&disk, 6, 0, 4096, 0xF7) && on_disk(&disk, 30, 0, 4096, 0xF7) &&
              on_disk(&disk, 31, 0, 4096, OLD) && on_disk(&disk, 7, 0, 4096, OLD),
          "what was dirty before the mark goes");
    file_write(&disk, 8, 0, 1024, 0xC7, 7);
    file_write(&disk, 8, 1024, 1024, 0xC8, 8);
    b = bcache_get(&disk, 9);
    __builtin_memset(b->data, 0xC7, 4096);
    bcache_data(b, 0, 4096, 7, 0);
    bcache_dirty_part(b, 0, 4096, 7);
    bcache_drop_range(&disk, 7, 8 * 8, 2 * 8, 0);
    bcache_release(b);
    check(bcache_sync(&disk) == 0 && on_disk(&disk, 8, 0, 1024, 0xC7) &&
              on_disk(&disk, 8, 1024, 1024, 0xC8) && on_disk(&disk, 9, 0, 4096, 0xC7),
          "a buffer of two files or a held one goes whole");
    tx_change(&disk, 10, 1024, 1024, 0x5A);
    file_write(&disk, 10, 0, 1024, 0xC7, 7);
    bcache_drop_range(&disk, 7, 10 * 8, 8, 0);
    check(bcache_dirty_count() == 0 && in_cache(&disk, 10, 1024, 1024, 0x5A),
          "a block of the journal's beside it stays in the cache");
    tx_commit(&disk, 10, 1024, 1024);
    check(bcache_sync(&disk) == 0 && on_disk(&disk, 10, 0, 1024, OLD) &&
              on_disk(&disk, 10, 1024, 1024, 0x5A),
          "and goes alone");
    file_write(&plain, 5, 0, 4096, 0xD7, 7);
    bcache_drop_range(&plain, 7, 5 * 8, 8, 0);
    check(bcache_sync(&plain) == 0 && on_disk(&plain, 5, 0, 4096, 0xD7),
          "without a journal it goes");
}

/** The syncs that end at a mark: of a file, whose younger data stays; and of a
 * volume, which leaves every file's, on a device with a journal alone, but none
 * of the journal's blocks. */
static void bounded_row(void)
{
    uint64_t mark;

    begin("a sync up to a mark", 64);
    data_write(&disk, 5, 0, 4096, 0xD7, 7);
    data_write(&disk, 6, 0, 1024, 0xD7, 7);
    data_write(&disk, 6, 1024, 1024, 0xD8, 8);
    mark = bcache_marks();
    data_write(&disk, 5, 0, 4096, 0xE7, 7);
    data_write(&disk, 7, 0, 4096, 0xE7, 7);
    check(bcache_sync_owned_upto(&disk, 7, mark) == 0 && on_disk(&disk, 5, 0, 4096, 0xE7) &&
              on_disk(&disk, 6, 0, 1024, 0xD7) && on_disk(&disk, 7, 0, 4096, OLD),
          "a file's data dirty since before it goes, as it is now");
    data_write(&disk, 8, 0, 4096, 0xD8, 8);
    data_write(&plain, 8, 0, 4096, 0xD8, 8);
    mark = bcache_marks();
    data_write(&disk, 9, 0, 4096, 0xD8, 8);
    data_write(&disk, 11, 0, 1024, 0xD7, 7);
    data_write(&disk, 11, 1024, 1024, 0xD8, 8);
    data_write(&plain, 9, 0, 4096, 0xD8, 8);
    tx_change(&disk, 10, 0, 4096, 0x5A);
    tx_commit(&disk, 10, 0, 4096);
    check(bcache_sync_volume(&disk, mark) == 0 && on_disk(&disk, 7, 0, 4096, 0xE7) &&
              on_disk(&disk, 8, 0, 4096, 0xD8) && on_disk(&disk, 10, 0, 4096, 0x5A),
          "a volume's older data and its own blocks go");
    check(on_disk(&disk, 9, 0, 4096, OLD) && on_disk(&disk, 11, 0, 4096, OLD),
          "its files' younger data stays");
    check(bcache_sync_volume(&plain, mark) == 0 && on_disk(&plain, 8, 0, 4096, 0xD8) &&
              on_disk(&plain, 9, 0, 4096, 0xD8),
          "without a journal all of it goes");
    check(bcache_sync(&disk) == 0 && on_disk(&disk, 9, 0, 4096, 0xD8) &&
              on_disk(&disk, 11, 1024, 1024, 0xD8),
          "and the next sync has it");
}

/** A write through writes what is marked and not kept, says when all of that is
 * kept, and leaves alone what nobody marked: the journal writes the blocks of
 * its log past the cache, and a buffer that has one beside a block of the
 * volume has its old bytes. */
static void through_row(void)
{
    struct bbuf *b;

    begin("write through", 64);
    b = bcache_get(&plain, 5);
    __builtin_memset(b->data, 0xDA, 4096);
    bcache_dirty_part(b, 1024, 1024, 0);
    bcache_release(b);
    check(bcache_sync(&plain) == 0 && on_disk(&plain, 5, 1024, 1024, 0xDA) &&
              on_disk(&plain, 5, 0, 1024, OLD) && on_disk(&plain, 5, 2048, 2048, OLD),
          "a part marked in a clean buffer goes alone without a journal too");
    tx_change(&disk, 5, 1024, 1024, 0x5A);
    b = bcache_get(&disk, 5);
    __builtin_memset(b->data, 0xDA, 1024);
    bcache_dirty_part(b, 0, 1024, 7);
    __builtin_memset(b->data + 2048, 0xDB, 1024);
    check(bcache_write(b) == 0 && on_disk(&disk, 5, 0, 1024, 0xDA) &&
              on_disk(&disk, 5, 1024, 1024, OLD),
          "a write through leaves out what is kept");
    check(on_disk(&disk, 5, 2048, 2048, OLD), "and what is not marked");
    disk_writes = 0;
    check(bcache_write(b) == -EBUSY && disk_writes == 0, "then nothing of it may go");
    bcache_release(b);
    tx_change(&disk, 6, 0, 4096, 0x5A);
    b = bcache_get(&disk, 6);
    check(bcache_write(b) == -EBUSY && on_disk(&disk, 6, 0, 4096, OLD) && !b->dirty,
          "and with all of it kept is refused");
    bcache_dirty(b);
    bcache_dirty_ordered(b, BCACHE_ORDER_FIRST);
    bcache_dirty_entry(b);
    bcache_dirty_pointer(b, 7, 1);
    check(!b->dirty && b->order == 0 && b->owner == 0, "a mark of it waits for the commit too");
    bcache_release(b);
    data_write(&disk, 7, 0, 4096, 0xD0, 7);
    b = bcache_get(&disk, 7);
    bcache_dirty_ordered(b, BCACHE_ORDER_AFTER);
    check(b->order == 0 && bcache_order_after(&disk, 7) == 0 && proc_a.bcache_ntokens == 0,
          "and a journal's device keeps no order");
    bcache_release(b);
    tx_commit(&disk, 6, 0, 4096);
    check(bcache_sync(&disk) == 0 && on_disk(&disk, 6, 0, 4096, 0x5A), "the commit lets it go");
}

/* ---- the journal's beginning and end, the shares, the devices ---- */

/** A journal begins over dirty buffers and ends with none of its own. */
static void begin_end_row(void)
{
    struct bbuf *b;

    begin("begin and end", 64);
    check(bcache_journal(&disk, wrote, &record) == -EBUSY, "a second journal is refused");
    data_write(&plain, 5, 0, 4096, 0xD0, 7);
    check(bcache_journal(&plain, wrote, &record) == 0, "a device with dirty buffers takes one");
    b = bcache_get(&plain, 5);
    b->data[1024] = 0x5A;
    b->journal = &record;
    bcache_journal_hold(b, 1024, 1024);
    bcache_release(b);
    check(bcache_sync(&plain) == 0 && on_disk(&plain, 5, 0, 1024, 0xD0) &&
              on_disk(&plain, 5, 1024, 1024, OLD) && on_disk(&plain, 5, 2048, 2048, 0xD0),
          "which are written but for what it keeps");
    check(bcache_journal(&plain, 0, 0) == 0 && !bcache_cached(&plain, 5),
          "a block it keeps at its end is given up");
    check(in_cache(&plain, 5, 0, 1, 0x11) == 0, "and is not in the cache");
    b = bcache_get(&plain, 5);
    check(b->data[1024] == OLD, "which reads the disk's bytes again");
    bcache_dirty_entry(b);
    bcache_release(b);
    check(bcache_order_after(&plain, 5) == 0, "a device without a journal keeps orders");
    b = bcache_get(&plain, 5);
    check(bcache_change(b) == 0 && b->older != 0, "and an image");
    bcache_release(b);
    bcache_order_end();
    check(bcache_journal(&plain, wrote, &record) == -EBUSY, "with which it takes no journal");
    check(bcache_sync(&plain) == 0 && bcache_journal(&plain, wrote, &record) == 0,
          "and after a sync does");
    data_write(&plain, 6, 0, 1024, 0xD7, 7);
    check(bcache_journal(&plain, 0, 0) == 0, "it ends with a buffer dirty in part");
    b = bcache_get(&plain, 6);
    __builtin_memset(b->data, 0xE7, 4096);
    bcache_dirty(b);
    bcache_release(b);
    check(bcache_sync(&plain) == 0 && on_disk(&plain, 6, 0, 4096, 0xE7),
          "which a later change makes dirty whole");
}

/** The share of each journal, and the mounts refused one. */
static void share_row(void)
{
    uint32_t share = 0;

    begin("shares", 1200);
    check(bcache_journal_share() == 300, "one journal has a quarter of the cache");
    check(bcache_journal_room(&disk, 75, &share) == 0 && share == 300, "enough for four calls");
    check(bcache_journal_room(&above, 76, &share) == -ENOSPC, "and refused for one block more");
    check(bcache_journal_room(&above, 40, &share) == 0 && share == 300, "a second has as much");
    check(bcache_journal(&above, wrote, &record) == 0 && bcache_journal_share() == 300,
          "which takes nothing from the first");
    check(bcache_journal_room(&plain, 10, &share) == -ENOSPC && share == 200,
          "a third that would leave the first under four calls is refused");
    check(bcache_journal_room(&disk, 50, &share) == 0 &&
              bcache_journal_room(&plain, 10, &share) == 0 && share == 200 &&
              bcache_journal(&plain, wrote, &record) == 0 && bcache_journal_share() == 200,
          "and else all three have half of the cache together");
    (void)bcache_journal(&plain, 0, 0);
    check(bcache_journal_share() == 300, "until one ends");
}

/** Two journals, one on a device that stands on the other's volume, and a cache
 * full of dirty blocks of the upper: the commit of the lower finds its buffers
 * without a write above, and the upper's own thread writes its own. */
static void stack_row(void)
{
    struct bbuf *b;
    uint64_t blk;

    begin("two journals", 16);
    above.backing = &disk;
    check(bcache_journal(&above, wrote, &record) == 0, "the upper device has a journal too");
    for (blk = 0; blk < 5; blk++) {
        tx_change(&disk, blk, 0, 4096, 0x5A);
    }
    for (blk = 20; blk < 30; blk++) {
        data_write(&above, blk, 0, 4096, 0xD0, 7);
    }
    in_journal = committing = 1;
    for (blk = 100; blk < 140; blk++) {
        b = bcache_get(&disk, blk);
        check(b != 0, "the commit below finds a buffer");
        if (b) {
            bcache_release(b);
        }
    }
    for (blk = 0; blk < 5; blk++) {
        tx_commit(&disk, blk, 0, 4096);
    }
    check(bcache_sync(&disk) == 0 && above_writes == 0, "and writes its own blocks alone");
    in_journal = committing = 0;
    for (blk = 40; blk < 80; blk++) {
        data_write(&above, blk, 0, 4096, 0xD1, 7);
    }
    in_journal = 1;
    b = bcache_get(&above, 90);
    check(b != 0 && above_writes > 0, "the commit above writes back its own device's");
    if (b) {
        bcache_release(b);
    }
    in_journal = 0;
}

/** The device goes while a write of its block is under way. */
static void go_now(void)
{
    bcache_device_gone(&disk);
}

/* The buffer another thread reads in place. */
static struct bbuf *reader;

/** The other thread ends its read. */
static void reader_leaves(void)
{
    bcache_unshare(reader);
    reader = 0;
}

/** A device that goes: nothing is kept or written any more, and the buffers
 * with a record stay for the journal until it has taken the record off. */
static void gone_row(void)
{
    struct bbuf *b;
    uint64_t version;

    begin("device gone", 64);
    tx_change(&disk, 5, 0, 4096, 0x5A);
    tx_change(&disk, 6, 1024, 1024, 0x5A);
    data_write(&disk, 6, 0, 1024, 0xDA, 7);
    reader = bcache_share(&disk, 5);
    b = bcache_get(&disk, 7);
    b->journal = &record;
    write_hook = go_now;
    bcache_release(b);
    (void)bcache_sync_block(&disk, 6);
    b = bcache_get(&disk, 7);
    check((disk.flags & BLOCK_GONE) && reader != 0, "a device goes during a write");
    check(bcache_cached(&disk, 5) && bcache_cached(&disk, 6), "a record keeps its buffer");
    check(bcache_dirty_count() == 0, "with nothing to write");
    bcache_release(b);
    wait_hook = reader_leaves;
    bcache_release(bcache_get(&disk, 5));
    check(!reader, "a holder waits for the last reader");
    b = bcache_get(&disk, 7);
    check(b->journal == &record, "nor does a holder's release drop it");
    bcache_journal_hold(b, 0, 4096);
    check(!b->kept, "a change to it keeps nothing");
    version = bcache_journal_let(b, 0, 4096);
    check(!b->kept && !b->dirty && version != 0, "a commit under way goes on over it");
    b->journal = 0;
    bcache_release(b);
    check(!bcache_cached(&disk, 7), "and the record's end drops it");
    b = bcache_get(&disk, 5);
    b->journal = 0;
    bcache_release(b);
    b = bcache_get(&disk, 6);
    b->journal = 0;
    bcache_release(b);
    check(!bcache_cached(&disk, 5) && !bcache_cached(&disk, 6), "as it drops the others");
    check(disk_writes == 1 && bcache_journal(&disk, 0, 0) == 0, "nothing more was written");
}

/** An unmount that gives up its buffers counts those the journal keeps. */
static void unmount_row(void)
{
    begin("unmount", 64);
    tx_change(&disk, 5, 0, 4096, 0x5A);
    data_write(&disk, 6, 0, 4096, 0xD0, 7);
    check(bcache_invalidate(&disk) == -EBUSY, "a device in a transaction is busy");
    check(bcache_drop(&disk) == 2 && bcache_state(&disk, 6) == 0, "both blocks are given up");
    check(disk_writes == 0, "and neither is written");
}

/** Write a sector that is kept, past the cache. */
static void write_kept(void)
{
    unsigned char bytes[512];

    __builtin_memset(bytes, 0, sizeof(bytes));
    (void)block_request(&disk, 1, 5 * 8 + 3, 1, bytes);
}

/** Keep a part of a sector. */
static void keep_part(void)
{
    struct bbuf *b = bcache_get(&disk, 5);

    bcache_journal_hold(b, 100, 512);
}

/** Keep a range on a device without a journal. */
static void keep_plain(void)
{
    struct bbuf *b = bcache_get(&plain, 5);

    bcache_journal_hold(b, 0, 512);
}

/** Keep a range of a buffer that is not held. */
static void keep_unheld(void)
{
    struct bbuf *b = bcache_get(&disk, 5);

    bcache_release(b);
    bcache_journal_hold(b, 0, 512);
}

/** The defects that stop the machine. */
static void panic_rows(void)
{
    begin("panics", 64);
    tx_change(&disk, 5, 1024, 1024, 0x5A);
    panics(write_kept, "a write of a kept sector stops at the disk");
    panics(keep_part, "a range is one of whole sectors");
    panics(keep_plain, "of a device with a journal");
    panics(keep_unheld, "in a buffer the caller holds");
}

int main(void)
{
    proc_a.pid = 9;
    ways_rows(1);
    ways_rows(0);
    run_row();
    late_row(0);
    late_row(1);
    version_row();
    fail_row();
    full_row(0, 4096);
    full_row(1024, 1024);
    search_row(0);
    search_row(1);
    search_row(2);
    fill_row();
    spare_row();
    record_row();
    checked_row();
    drop_row();
    part_row(&plain);
    part_row(&disk);
    removed_row();
    cut_row();
    cut_kept_row();
    bounded_row();
    through_row();
    begin_end_row();
    share_row();
    stack_row();
    gone_row();
    unmount_row();
    panic_rows();
    begin("end", 64);
    if (fails == 0) {
        printf("bcache_journal_hosttest: OK\n");
    }
    return fails > 255 ? 255 : fails;
}
