/*
 * jbd2_tx_hosttest.c: the handles and the running transaction of a journal,
 * rach2/sys/fs/jbd2_tx.c, its revokes, rach2/sys/fs/jbd2_revoke.c, and the
 * handles of the ext2 driver over them, rach2/sys/fs/ext2_tx.c.
 *
 * host-deps: rach2/sys/fs/jbd2_tx.c rach2/sys/fs/jbd2_revoke.c
 * host-deps: rach2/sys/fs/ext2_tx.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/spinlock_host.c
 *
 * Under the code lie a cache of a few buffers, a disk and a log, all of the
 * test's own. The log is a list of records, so nothing here knows the format of
 * a journal. The commit and the checkpoint are the test's too, some lines each,
 * in the order of the real ones, and give other handles a turn between any two
 * steps.
 *
 * The judge is a loss of power at every write. A copy of the disk gets what the
 * log has of whole transactions, by the rule that a revoke hides the copies of
 * its transaction and of those before it, and must then hold, for each block in
 * use, the bytes the last of them left there, and in a file's block the file's.
 *
 * Without an argument every row runs. `-m SEED N` runs N rounds of the random
 * load alone.
 */
#include "../../rach2/sys/fs/ext2_internal.h"
#include "../../rach2/sys/fs/jbd2.h"
#include "../../rach2/sys/lib/kdef.h"
#include "../../rach2/sys/lib/kerrno.h"

extern int printf(const char *fmt, ...);
extern void exit(int status);
extern int atoi(const char *s);
extern int strcmp(const char *a, const char *b);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern void *memset(void *s, int c, unsigned long n);
extern void *memcpy(void *to, const void *from, unsigned long n);

extern long kheap_host_blocks;
extern unsigned long kheap_host_largest;
extern long kheap_host_pages_left;
extern void (*host_spin_hook)(struct spinlock *lock);

static int fails;
static const char *row = "";

/* Count and print a failed check of the row, in the words of a printf. */
#define CHECK(cond, ...)                           \
    do {                                           \
        if (!(cond)) {                             \
            printf("  FAIL: %s: ", row);           \
            printf(__VA_ARGS__);                   \
            printf(" (line %d)\n", (int)__LINE__); \
            if (++fails > 20) {                    \
                exit(1);                           \
            }                                      \
        }                                          \
    } while (0)

/* A generator with a state of its own, so that a run is the same each time. */
static uint32_t dice = 1;

/** A number below `n`. */
static uint32_t roll(uint32_t n)
{
    dice ^= dice << 13;
    dice ^= dice >> 17;
    dice ^= dice << 5;
    return dice % n;
}

/* ---- the kernel under the journal ---- */

/* What another thread does while the caller of a wait sleeps. */
static void (*other_thread)(void);
static int waits;     /* the sleeps so far */
static uint32_t asks; /* the calls of `jbd2_commit_ask` */
static int records;   /* the lines of the kernel's log */

/* The one thread of the test, for the handle it has open. */
static struct process proc;
struct percpu cpu_table[NR_CPUS] = {{.current = &proc}};

void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
    records++;
}

uint64_t tick_count(void)
{
    static uint64_t now;

    return ++now;
}

void sched_kick_cpus(uint64_t cpus)
{
    (void)cpus;
}

/** A refused allocation is answered at once and not waited for (`tx_again`). */
int ext2_memory_wait(const struct ext2_mount *em)
{
    (void)em;
    return 0;
}

int wq_active(const wait_queue_t *wq)
{
    (void)wq;
    return 1;
}

void wq_wake_all_deferred(wait_queue_t *wq, uint64_t *cpus)
{
    (void)wq;
    (void)cpus;
}

/** Sleep until `cond(arg)`: the other thread runs, a hundred turns at most. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    int turns = 0;

    (void)wq;
    while (!cond(arg)) {
        waits++;
        if (!other_thread || ++turns > 100) {
            printf("  FAIL: %s: a wait that nothing ends\n", row);
            exit(1);
        }
        other_thread();
    }
    return 0;
}

void jbd2_commit_ask(struct jbd2 *j, uint32_t tid)
{
    asks++;
    if (jbd2_tid_before(j->asked_tid, tid)) {
        j->asked_tid = tid;
    }
}

int jbd2_commit_wait(struct jbd2 *j, uint32_t tid)
{
    (void)tid;
    return j->error;
}

/* The test's thread makes its turns inside a wait. */
int jbd2_turn_here(struct jbd2 *j)
{
    (void)j;
    return 0;
}

void jbd2_abort(struct jbd2 *j, int error)
{
    if (j->error == 0) {
        j->error = error;
    }
}

/* ---- the disk and the cache ---- */

#define BUFFERS 10u
#define BLOCKS  (BUFFERS * 4u) /* of 1 KiB, the smallest */
#define SECTOR  512u

static uint8_t disk[BUFFERS][BCACHE_BLOCK_BYTES];
static uint8_t memory[BUFFERS][BCACHE_BLOCK_BYTES];
static struct bbuf bufs[BUFFERS];
static uint32_t dirt[BUFFERS]; /* the dirty sectors of each */
static int cached[BUFFERS];
static uint64_t marks;
static struct jbd2 J;
static block_device_t device;

/** The blocks of the volume, in the journal's size. */
static uint32_t volume_blocks(void)
{
    return BUFFERS * (BCACHE_BLOCK_BYTES / J.block_size);
}

/** The buffer of block `blk` of the volume, and its place there in `*at`. */
static uint32_t buffer_of(uint32_t blk, uint32_t *at)
{
    uint32_t per = BCACHE_BLOCK_BYTES / J.block_size;

    *at = blk % per * J.block_size;
    return blk / per;
}

/** The sectors of a range, a bit each. */
static uint32_t sectors(uint32_t at, uint32_t len)
{
    CHECK(at % SECTOR == 0 && len % SECTOR == 0 && at + len <= BCACHE_BLOCK_BYTES,
          "a range of %u at %u, not of whole sectors", (unsigned)len, (unsigned)at);
    return ((1u << (len / SECTOR)) - 1u) << (at / SECTOR);
}

int bcache_cached(block_device_t *dev, uint64_t blk)
{
    (void)dev;
    return cached[blk];
}

struct bbuf *bcache_get(block_device_t *dev, uint64_t blk)
{
    struct bbuf *b = &bufs[blk];

    CHECK(dev == &device && blk < BUFFERS, "a get of buffer %lu", (unsigned long)blk);
    if (b->holder != -1) {
        printf("  FAIL: %s: buffer %lu taken twice\n", row, (unsigned long)blk);
        exit(1);
    }
    if (!cached[blk]) {
        memcpy(memory[blk], disk[blk], BCACHE_BLOCK_BYTES);
        cached[blk] = 1;
    }
    b->holder = 1;
    return b;
}

void bcache_release(struct bbuf *b)
{
    CHECK(b->holder == 1, "a release of a buffer nobody holds");
    b->holder = -1;
}

void bcache_journal_hold(struct bbuf *b, uint32_t at, uint32_t len)
{
    CHECK(b->holder == 1, "a hold of sectors without the buffer");
    b->kept |= sectors(at, len);
    dirt[b->blk] |= sectors(at, len);
    marks++;
}

uint64_t bcache_journal_let(struct bbuf *b, uint32_t at, uint32_t len)
{
    CHECK(b->holder == 1, "sectors let go without the buffer");
    b->kept &= ~sectors(at, len);
    dirt[b->blk] |= sectors(at, len);
    return ++marks;
}

void bcache_journal_drop(struct bbuf *b, uint32_t at, uint32_t len)
{
    CHECK(b->holder == 1, "a drop of sectors without the buffer");
    b->kept &= ~sectors(at, len);
    dirt[b->blk] &= ~sectors(at, len);
}

/* The journal's share of the cache, as `begin` or a row sets it. */
static uint32_t cache_share;

uint32_t bcache_journal_share(void)
{
    return cache_share;
}

static uint64_t dirty_marks; /* the cache's count, as a row sets it */

uint64_t bcache_marks(void)
{
    return dirty_marks;
}

/* The drops of a removed file's data, and the last one's file and mark. */
static uint32_t drops;
static uint64_t drop_file, drop_since;

void bcache_drop_owned(block_device_t *dev, uint64_t owner, uint64_t since)
{
    (void)dev;
    drops++;
    drop_file = owner;
    drop_since = since;
}

/* The same for the ranges that a file gives up, in sectors. */
static uint32_t cuts;
static uint64_t cut_file, cut_sector, cut_count, cut_since;

void bcache_drop_range(block_device_t *dev, uint64_t owner, uint64_t sector, uint64_t count,
                       uint64_t since)
{
    (void)dev;
    cuts++;
    cut_file = owner;
    cut_sector = sector;
    cut_count = count;
    cut_since = since;
}

/* ---- the log, and the loss of power ---- */

#define LOG_MOST 4096u
#define TIDS     64u

enum kind { COPY, REVOKE, COMMIT };

struct record {
    enum kind kind;
    uint32_t tid;
    uint32_t blk;
    uint8_t data[BCACHE_BLOCK_BYTES];
};

static struct record log_[LOG_MOST];
static uint32_t log_n;
static uint32_t tail_tid; /* the ID the log begins with */

/* What a block of the volume is for. */
enum use { FREE, META, DATA };

struct volume {
    enum use use[BLOCKS];
    uint8_t bytes[BLOCKS][BCACHE_BLOCK_BYTES];
};

static struct volume live;        /* as the open handles leave it */
static struct volume truth[TIDS]; /* as transaction tid % TIDS left it */
static uint32_t free_tid[BLOCKS]; /* the transaction that freed a block, or 0 */
static uint32_t committed_tid;
static uint32_t first_tid = 7; /* of the next journal `begin` makes */
static uint32_t cuts;

/** The last whole transaction in the log, or the one before its start. */
static uint32_t log_end(void)
{
    uint32_t tid = tail_tid - 1, i;

    for (i = 0; i < log_n; i++) {
        if (log_[i].kind == COMMIT && log_[i].tid == tid + 1) {
            tid++;
        }
    }
    return tid;
}

/** Whether a transaction from `tid` to `end` revoked `blk`. */
static int revoked(uint32_t blk, uint32_t tid, uint32_t end)
{
    uint32_t i;

    for (i = 0; i < log_n; i++) {
        if (log_[i].kind == REVOKE && log_[i].blk == blk && !jbd2_tid_before(log_[i].tid, tid) &&
            !jbd2_tid_before(end, log_[i].tid)) {
            return 1;
        }
    }
    return 0;
}

/** Lose the power now: replay the log on a copy of the disk and judge it. */
static void cut(void)
{
    static uint8_t after[BUFFERS][BCACHE_BLOCK_BYTES];
    uint32_t end = log_end(), i, at, n;
    const struct volume *v = &truth[end % TIDS];

    cuts++;
    memcpy(after, disk, sizeof(after));
    for (i = 0; i < log_n; i++) {
        const struct record *r = &log_[i];

        if (r->kind == COPY && !jbd2_tid_before(end, r->tid) && !revoked(r->blk, r->tid, end)) {
            n = buffer_of(r->blk, &at);
            memcpy(after[n] + at, r->data, J.block_size);
        }
    }
    for (i = 0; i < volume_blocks(); i++) {
        n = buffer_of(i, &at);
        CHECK(v->use[i] == FREE || memcmp(after[n] + at, v->bytes[i], J.block_size) == 0,
              "a cut after transaction %u leaves other bytes in block %u, %s", (unsigned)end,
              (unsigned)i, v->use[i] == META ? "metadata" : "a file's");
    }
}

/** Write a record to the log. */
static void log_write(enum kind kind, uint32_t tid, uint32_t blk, const uint8_t *data)
{
    struct record *r = &log_[log_n];

    CHECK(log_n < LOG_MOST, "the test's log is full");
    r->kind = kind;
    r->tid = tid;
    r->blk = blk;
    if (data) {
        memcpy(r->data, data, J.block_size);
    }
    log_n++;
    cut();
}

/** Write what the cache may of buffer `n` to its place, and tell the journal,
 * as `jbd2_wrote` does. */
static void cache_write(uint32_t n)
{
    struct bbuf *b = &bufs[n];
    uint32_t go = dirt[n] & ~b->kept, s;
    struct jbd2_block *jb, *beside;

    if (go == 0) {
        return;
    }
    for (s = 0; s < BCACHE_BLOCK_BYTES / SECTOR; s++) {
        if (go >> s & 1u) {
            memcpy(disk[n] + s * SECTOR, memory[n] + s * SECTOR, SECTOR);
        }
    }
    dirt[n] &= ~go;
    cut();
    for (jb = b->journal; jb; jb = beside) {
        beside = jb->beside;
        if (jb->place_tx && jb->version != 0 && (sectors(jb->at, J.block_size) & ~go) == 0) {
            spin_lock(&J.lock);
            jbd2_tx_placed(jb);
            spin_unlock(&J.lock);
        }
    }
}

/** Take buffer `n` for another block when the cache may. */
static void cache_evict(uint32_t n)
{
    if (bufs[n].holder == -1 && !bufs[n].journal && dirt[n] == 0) {
        cached[n] = 0;
        memset(memory[n], 0xee, BCACHE_BLOCK_BYTES);
    }
}

/* ---- the commit and the checkpoint ---- */

/* The turn of the other handles between two steps of a commit. */
static void (*between)(void);
static uint32_t commits;

/** Give the other handles a turn. */
static void turn(void)
{
    if (between) {
        between();
    }
}

/** Write the data of the files that `tx` names, one block each. */
static void commit_data(const struct jbd2_tx *tx)
{
    const struct jbd2_data *d;
    uint32_t at, n;

    for (d = tx->data; d; d = d->next) {
        n = buffer_of((uint32_t)d->file, &at);
        cache_write(n);
        CHECK((dirt[n] & sectors(at, J.block_size)) == 0, "a file's data waits for a commit");
        turn();
    }
}

/** Close the running transaction. What the handles have done is what it holds.
 * NULL with none. */
static struct jbd2_tx *commit_close(void)
{
    struct jbd2_tx *tx = jbd2_tx_close(&J);

    if (tx) {
        CHECK(tx == J.committing && !J.running && tx->handles == 0 && tx->promised == 0 &&
                  tx->promised_revokes == 0,
              "closed with %u handles and %u blocks promised", (unsigned)tx->handles,
              (unsigned)tx->promised);
        CHECK(tx->state == JBD2_TX_DATA, "closed in the state %d", tx->state);
        truth[tx->tid % TIDS] = live;
    }
    return tx;
}

/** Write the closed transaction `tx` to the log, but for its commit block. */
static void commit_log(struct jbd2_tx *tx)
{
    static uint8_t out[BCACHE_BLOCK_BYTES];
    uint32_t cost = jbd2_tx_cost(&J, tx->nblocks, tx->nrevokes), at = 0, n, i, copies = 0;
    struct jbd2_block *jb;
    uint64_t list[3];

    CHECK(cost <= J.free && cost <= J.most, "a commit of %u blocks, %u free, %u at most",
          (unsigned)cost, (unsigned)J.free, (unsigned)J.most);
    J.free -= cost;
    tx->log_count = cost;
    commit_data(tx);
    tx->state = JBD2_TX_LOGGING;
    for (jb = tx->blocks; jb; jb = jb->next) {
        if (!jb->forgotten) {
            jbd2_tx_bytes(jb, out);
            log_write(COPY, tx->tid, (uint32_t)jb->blk, out);
            copies++;
        }
        turn();
    }
    CHECK(copies == tx->nblocks, "%u blocks logged, %u counted", (unsigned)copies,
          (unsigned)tx->nblocks);
    copies = 0;
    while ((n = jbd2_revoke_list(tx, &at, list, 3)) != 0) {
        for (i = 0; i < n; i++) {
            log_write(REVOKE, tx->tid, (uint32_t)list[i], 0);
        }
        copies += n;
        turn();
    }
    CHECK(copies == tx->nrevokes, "%u revokes logged, %u counted", (unsigned)copies,
          (unsigned)tx->nrevokes);
}

/** The commit block of `tx`, and what follows it. */
static void commit_end(struct jbd2_tx *tx)
{
    uint32_t tid = tx->tid;

    log_write(COMMIT, tid, 0, 0);
    jbd2_tx_done(tx);
    CHECK(!J.committing && tx->state == JBD2_TX_DONE && !tx->data && tx->nrevokes == 0,
          "a transaction not done after its commit");
    J.done_tid = committed_tid = tid;
    commits++;
}

/** A whole commit; whether there was one to make. */
static int commit(void)
{
    struct jbd2_tx *tx = commit_close();

    if (tx) {
        commit_log(tx);
        commit_end(tx);
    }
    return tx != 0;
}

/** Write the blocks of the oldest transactions to their places, and take from
 * the log those that have them all there. */
static void checkpoint(void)
{
    while (J.placing) {
        struct jbd2_tx *tx = J.placing;
        uint32_t i, n = 0;

        for (i = 0; i < BUFFERS; i++) {
            cache_write(i);
        }
        if (tx->places) {
            return; /* a younger transaction keeps some */
        }
        for (i = 0; i < log_n; i++) {
            if (log_[i].tid != tx->tid) {
                log_[n++] = log_[i];
            }
        }
        log_n = n;
        tail_tid = tx->tid + 1;
        cut();
        J.free += tx->log_count;
        J.placing = tx->next;
        jbd2_tx_drop(tx);
    }
}

static void finish_one(void);

/** What the journal's thread does when a start waits. Its own wait, for the
 * handles, gives them their turns. */
static void thread_turn(void)
{
    other_thread = finish_one;
    if (J.running && !jbd2_tid_before(J.asked_tid, J.running->tid)) {
        (void)commit();
    }
    if (J.asked_room != 0) {
        checkpoint();
        if (J.free < J.asked_room) {
            (void)commit();
            checkpoint();
        }
        J.asked_room = 0;
    }
    other_thread = thread_turn;
}

/* ---- the calls of a file system ---- */

static uint32_t copies_frozen, revokes_back; /* how often the load met each */

/** A block of new bytes, unlike any before. */
static void fill(uint8_t *p, uint32_t n)
{
    static uint32_t stamp;
    uint32_t i;

    stamp++;
    for (i = 0; i < n; i++) {
        p[i] = (uint8_t)(stamp * 31u + (i % 4u == 0 ? stamp >> 8 : i / 7u));
    }
}

/** The record of block `blk`, or NULL. */
static struct jbd2_block *record_of(uint32_t blk)
{
    uint32_t at, n = buffer_of(blk, &at);
    struct jbd2_block *jb = bufs[n].journal;

    while (jb && jb->at != at) {
        jb = jb->beside;
    }
    return jb;
}

/** Change block `blk` of metadata in `h`, or with `fresh` make it. */
static int change(struct jbd2_handle *h, uint32_t blk, int fresh)
{
    uint32_t at, n = buffer_of(blk, &at), from, len;
    struct bbuf *b = bcache_get(&device, n);
    int rc;

    from = fresh ? 0 : roll(J.block_size - 1);
    len = fresh ? J.block_size : 1 + roll(J.block_size - from);
    rc = jbd2_access(h, b, at + from, len, fresh);
    if (rc == 0) {
        copies_frozen += record_of(blk)->frozen != 0;
        fill(memory[n] + at + from, len);
        jbd2_dirty(h, b, at + from, len);
        live.use[blk] = META;
        memcpy(live.bytes[blk], memory[n] + at, J.block_size);
    }
    bcache_release(b);
    return rc;
}

/** Free block `blk` of metadata in `h`. */
static int release(struct jbd2_handle *h, uint32_t blk)
{
    int rc = jbd2_forget(h, blk);

    if (rc == 0) {
        live.use[blk] = FREE;
        free_tid[blk] = h->tx->tid;
    }
    return rc;
}

/** Give block `blk` to a file, which has the block's number, with new bytes. */
static void give_file(struct jbd2_handle *h, uint32_t blk)
{
    uint32_t at, n = buffer_of(blk, &at);
    struct bbuf *b = bcache_get(&device, n);

    fill(memory[n] + at, J.block_size);
    dirt[n] |= sectors(at, J.block_size);
    marks++;
    bcache_release(b);
    CHECK(jbd2_data_add(h, blk, 0, J.block_size - 1) == 0, "no range for a file");
    live.use[blk] = DATA;
    memcpy(live.bytes[blk], memory[n] + at, J.block_size);
}

/** Whether an allocator may give block `blk` out. */
static int may_give(uint32_t blk)
{
    return live.use[blk] == FREE && !jbd2_tid_before(committed_tid, free_tid[blk]);
}

/** Begin a journal of `log` blocks over an empty volume, whose first `meta`
 * blocks hold metadata that is in its place. */
static void begin(uint32_t block_size, uint32_t log, uint32_t share, uint32_t meta)
{
    uint32_t i, at, n;

    CHECK(kheap_host_blocks == 0, "%ld pieces of the heap left by the row before",
          kheap_host_blocks);
    kheap_host_blocks = 0;
    memset(&J, 0, sizeof(J));
    memset(bufs, 0, sizeof(bufs));
    memset(dirt, 0, sizeof(dirt));
    memset(cached, 0, sizeof(cached));
    memset(&live, 0, sizeof(live));
    J.dev = &device;
    J.block_size = block_size;
    J.first = 1;
    J.last = 1 + log;
    J.free = log;
    J.next_tid = tail_tid = first_tid;
    J.asked_tid = committed_tid = first_tid - 1;
    for (i = 0; i < BLOCKS; i++) {
        free_tid[i] = committed_tid;
    }
    log_n = 0;
    cache_share = share;
    jbd2_tx_setup(&J, share);
    for (i = 0; i < BUFFERS; i++) {
        bufs[i].dev = &device;
        bufs[i].blk = i;
        bufs[i].data = memory[i];
        bufs[i].holder = -1;
        fill(disk[i], BCACHE_BLOCK_BYTES);
    }
    for (i = 0; i < meta; i++) {
        n = buffer_of(i, &at);
        live.use[i] = META;
        memcpy(live.bytes[i], disk[n] + at, block_size);
    }
    truth[committed_tid % TIDS] = live;
    other_thread = 0;
    between = 0;
    waits = 0;
    asks = 0;
}

/** Commit and place everything, and look that nothing is left. */
static void end(void)
{
    uint32_t i;

    between = 0;
    while (commit()) {
    }
    checkpoint();
    CHECK(!J.placing && J.free == J.last - J.first && log_n == 0, "a log not empty at the end");
    for (i = 0; i < BUFFERS; i++) {
        CHECK(!bufs[i].journal && bufs[i].kept == 0 && dirt[i] == 0,
              "buffer %u has a record, or sectors kept or dirty, at the end", (unsigned)i);
    }
    CHECK(kheap_host_blocks == 0, "%ld pieces of the heap lost", kheap_host_blocks);
}

/** Open a handle that must open. */
static void start(struct jbd2_handle *h, uint32_t blocks, uint32_t revokes)
{
    int rc = jbd2_start(&J, h, blocks, revokes);

    CHECK(rc == 0, "a handle refused with %d", rc);
}

/** One handle that changes block `blk`. */
static void change_one(uint32_t blk)
{
    struct jbd2_handle h;

    start(&h, 1, 0);
    CHECK(change(&h, blk, 0) == 0, "a change refused");
    jbd2_stop(&h);
}

/* ---- the rows ---- */

/** A block changed while its older bytes commit, before and after the commit
 * has copied them. */
static void frozen_row(uint32_t block_size)
{
    struct jbd2_tx *tx;

    row = "frozen";
    begin(block_size, 1024, 1024, 4);
    change_one(0);
    change_one(1);
    tx = commit_close();
    change_one(0); /* not copied yet */
    CHECK(record_of(0)->frozen && record_of(0)->next_tx == J.running, "no frozen copy");
    commit_log(tx);
    change_one(1); /* copied */
    CHECK(!record_of(1)->frozen, "a copy frozen of a block the commit has");
    cache_write(0);
    commit_end(tx);
    CHECK(record_of(0)->tx == J.running && record_of(0)->place_tx == tx && !record_of(0)->frozen,
          "a block not handed on");
    checkpoint();
    CHECK(J.placing == tx, "a checkpoint past a block that the running transaction keeps");
    end();
}

/** Blocks freed, and used again, in each state they may be in. */
static void revoke_row(uint32_t block_size)
{
    struct jbd2_handle h;
    struct jbd2_tx *tx;
    uint32_t blk, at;

    row = "revoke";
    begin(block_size, 1024, 1024, 8);
    for (blk = 0; blk < 6; blk++) {
        change_one(blk);
    }
    (void)commit(); /* 0 to 5 are in the log and not in their places */
    tx = J.placing;
    start(&h, 4, 8);
    CHECK(release(&h, 0) == 0 && release(&h, 1) == 0, "a release refused");
    CHECK(record_of(0)->forgotten && record_of(0)->place_tx == tx, "a freed block lost its log");
    CHECK(change(&h, 1, 1) == 0, "no use again as metadata");
    CHECK(h.tx->nrevokes == 1 && !record_of(1)->fresh, "a revoke not taken back");
    CHECK(release(&h, 1) == 0 && h.tx->nrevokes == 2, "a block freed twice without a revoke");
    blk = volume_blocks() - 1;
    CHECK(change(&h, blk, 1) == 0 && release(&h, blk) == 0, "a block made and freed");
    CHECK(h.tx->nrevokes == 2 && !record_of(blk), "a revoke of a block no log has");
    CHECK(h.blocks == 4 && h.revokes == 6, "room of a freed block not given back");
    cache_write(buffer_of(4, &at));
    CHECK(!record_of(4) && J.placing == tx, "void: block 4 is not in its place, or not in the log");
    CHECK(release(&h, 4) == 0 && change(&h, 4, 1) == 0 && release(&h, 4) == 0 &&
              h.tx->nrevokes == 3,
          "no revoke of a block made again, whose older copy the log has");
    jbd2_stop(&h);
    checkpoint(); /* before the release commits */
    CHECK(J.placing == tx && tx->nplaces == 2 && tail_tid == tx->tid,
          "the tail passed a block whose release is not committed");
    (void)commit();
    CHECK(tx->nplaces == 0, "a freed block still waited for after its release");
    start(&h, 4, 8);
    give_file(&h, 0);
    give_file(&h, 4);
    CHECK(change(&h, 1, 1) == 0, "no use as metadata after the commit");
    jbd2_stop(&h);
    (void)commit();
    CHECK(log_n > 0, "void: the log has lost transaction 1 before the cut");
    for (blk = 0; blk < BUFFERS; blk++) {
        cache_write(blk);
    }
    end();

    begin(block_size, 1024, 1024, 8); /* freed while its transaction commits */
    change_one(2);
    change_one(3);
    tx = commit_close();
    change_one(3);
    start(&h, 0, 2);
    CHECK(release(&h, 2) == 0 && release(&h, 3) == 0, "a release beside a commit refused");
    jbd2_stop(&h);
    commit_log(tx);
    commit_end(tx);
    checkpoint();
    CHECK(J.placing == tx && tx->nplaces == 2, "the tail passed blocks freed beside the commit");
    (void)commit();
    start(&h, 0, 0);
    give_file(&h, 2);
    give_file(&h, 3);
    jbd2_stop(&h);
    (void)commit();
    end();
}

/** Four blocks of one buffer have four records, and a file's goes to the disk
 * beside metadata that may not. */
static void parts_row(void)
{
    struct jbd2_handle h;

    row = "parts";
    begin(1024, 1024, 1024, 2);
    start(&h, 2, 0);
    CHECK(change(&h, 0, 0) == 0 && change(&h, 1, 0) == 0, "a change refused");
    give_file(&h, 2);
    CHECK(record_of(0) && record_of(1) && record_of(0) != record_of(1) && !record_of(2),
          "blocks of a buffer that share a record");
    cache_write(0);
    CHECK(dirt[0] == 0x0fu, "sectors %x dirty after a file's block went", (unsigned)dirt[0]);
    jbd2_stop(&h);
    end();
}

/** Whether a start for `blocks` and `revokes` would open at once. */
static int fits(uint32_t blocks, uint32_t revokes)
{
    const struct jbd2_tx *tx = J.running;
    uint32_t cost;

    if (tx) {
        blocks += tx->nblocks + tx->promised;
        revokes += tx->nrevokes + tx->promised_revokes;
    }
    cost = jbd2_tx_cost(&J, blocks, revokes);
    tx = tx && tx->state != JBD2_TX_RUNNING ? 0 : J.committing;
    if (J.running && J.running->state != JBD2_TX_RUNNING) {
        return 0;
    }
    return cost <= J.most &&
           cost + (tx && tx->log_count == 0 ? jbd2_tx_cost(&J, tx->nblocks, tx->nrevokes) : 0) <=
               J.free;
}

#define HANDLES 3u
static struct jbd2_handle others[HANDLES]; /* open ones have a transaction */

/** Another thread finishes its call: it may change a block, gets no more room
 * while the transaction closes, and closes its handle. */
static void finish_one(void)
{
    uint32_t i, blk = roll(volume_blocks());

    for (i = 0; i < HANDLES; i++) {
        struct jbd2_handle *h = &others[i];

        if (h->tx) {
            CHECK(h->tx->state != JBD2_TX_CLOSING || jbd2_extend(h, 1, 0) == 1,
                  "more room in a transaction that closes");
            if (h->blocks != 0 && live.use[blk] == META) {
                CHECK(change(h, blk, 0) == 0, "a handle of a closing transaction lost its room");
            }
            jbd2_stop(h);
            CHECK(!h->tx, "a closed handle keeps its transaction");
            return;
        }
    }
}

static struct jbd2_tx *closed; /* what `late_commit` has yet to log */

/** The thread logs the transaction it has closed, and empties the log. */
static void late_commit(void)
{
    commit_log(closed);
    commit_end(closed);
    J.free += 156;
    checkpoint();
    J.asked_room = 0;
}

/** A start beside a transaction that is closed and has not taken its part of
 * the log yet, when the rest is too little. */
static void untaken_row(void)
{
    struct jbd2_handle small, large;
    uint32_t i;

    row = "untaken";
    begin(1024, 256, 1024, BLOCKS);
    for (i = 0; i < BLOCKS; i++) {
        change_one(i);
    }
    closed = commit_close();
    J.free -= 156; /* as if older transactions had it: 100 are left */
    start(&small, 1, 0);
    CHECK(jbd2_extend(&small, 56, 0) == 1, "more room, which the commit beside it needs");
    jbd2_stop(&small);
    other_thread = late_commit;
    start(&large, 60, 0); /* 62 blocks, beside the 42 to be logged */
    CHECK(waits == 1, "a start into the room of the commit beside it");
    jbd2_stop(&large);
    end();
}

/** The bounds of a transaction, one of the largest and the start after it, and
 * a log that is full. */
static void room_row(void)
{
    struct jbd2_handle h;
    uint32_t most, i, k;

    row = "room";
    begin(1024, 256, 1024, 0);
    CHECK(J.most == 64, "a quarter of the log is %u", (unsigned)J.most);
    begin(1024, 4096, 40, 12);
    CHECK(J.most == 20, "half of the share is %u", (unsigned)J.most);
    for (most = 1; jbd2_tx_cost(&J, most + 1, 0) <= J.most; most++) {
    }
    CHECK(most == 18, "%u blocks at most", (unsigned)most);
    CHECK(jbd2_start(&J, &h, most + 1, 0) == -ENOSPC && jbd2_start(&J, &h, ~0u, 0) == -ENOSPC &&
              jbd2_start(&J, &h, 0, ~0u) == -ENOSPC && !J.running,
          "a handle past the largest transaction");
    start(&h, most, 0);
    CHECK(jbd2_extend(&h, 1, 0) == 1 && jbd2_extend(&h, 0, 1) == 1, "more room than the most");
    CHECK(jbd2_extend(&h, ~0u, 0) == 1 && h.blocks == most && h.tx->promised == most,
          "more room than 32 bits count");
    for (i = 0; i < 12; i++) {
        CHECK(change(&h, i, 0) == 0 && change(&h, i, 0) == 0, "a change refused");
    }
    CHECK(h.blocks == most - 12, "a block counted twice");
    others[0] = h;
    other_thread = thread_turn;
    start(&h, most, 0); /* waits for a commit, and that for the other handle */
    CHECK(waits > 0 && asks > 0 && commits > 0 && h.tx->tid == first_tid + 1,
          "a start beside the largest transaction");
    CHECK(jbd2_extend(&h, 0, 0) == 0, "no more room refused");
    jbd2_stop(&h);
    end();

    begin(1024, 4096, 80, 12);
    start(&h, 30, 0);
    CHECK(change(&h, 0, 0) == 0, "a change refused");
    jbd2_stop(&h);
    cache_share = 40; /* another volume with a journal is mounted */
    CHECK(J.most == 40, "the running transaction keeps its room");
    (void)commit();
    CHECK(jbd2_start(&J, &h, 30, 0) == -ENOSPC && !J.running && waits == 0,
          "a handle past a share that has shrunk");
    start(&h, most, 0);
    CHECK(J.most == 20, "half of the new share is %u", (unsigned)J.most);
    jbd2_stop(&h);
    (void)commit();
    cache_share = 80; /* and unmounted */
    CHECK(jbd2_start(&J, &h, 30, 0) == 0, "a handle that fits a share that has grown again");
    if (h.tx) {
        jbd2_stop(&h);
    }
    end();

    begin(1024, 256, 1024, BLOCKS);
    other_thread = thread_turn;
    for (k = 0; k < 12; k++) {
        start(&h, 10, 0);
        for (i = 0; i < 10; i++) {
            CHECK(change(&h, i, 0) == 0, "a change refused");
        }
        jbd2_stop(&h);
        start(&h, 45, 0); /* the ten blocks keep older ones in the log */
        for (i = 10; i < BLOCKS; i++) {
            CHECK(change(&h, i, 0) == 0, "a change refused");
        }
        jbd2_stop(&h);
        (void)commit();
    }
    CHECK(waits > 0 && J.asked_room == 0, "void: the log was never full");
    end();
}

/** A handle that asks for too little, or for leave past one block. */
static void reserve_row(void)
{
    struct jbd2_handle h;
    struct bbuf *b;

    row = "reserve";
    begin(1024, 1024, 1024, 8);
    start(&h, 1, 0);
    CHECK(change(&h, 0, 0) == 0 && change(&h, 1, 0) == -ENOSPC && !record_of(1),
          "a second block in a handle of one");
    CHECK(release(&h, 5) == -ENOSPC && live.use[5] == META, "a revoke in a handle with none");
    CHECK(jbd2_extend(&h, 1, 1) == 0 && change(&h, 1, 0) == 0 && release(&h, 5) == 0,
          "more room refused");
    b = bcache_get(&device, 0);
    CHECK(jbd2_access(&h, b, 1000, 100, 0) == -EINVAL && jbd2_access(&h, b, 0, 0, 0) == -EINVAL &&
              jbd2_access(&h, b, 4096, 1, 0) == -EINVAL,
          "leave for more than one block");
    bcache_release(b);
    h.sync = 1;
    jbd2_stop(&h);
    CHECK(asks == 1 && J.asked_tid == first_tid, "no commit asked for by a handle of sync");
    end();
}

/** Blocks that a handle takes and gives back need no room for a revoke, which a
 * transaction that a commit waits for does not give: one that was made in the
 * handle, which the commit leaves out, and one that was not changed. */
static void untake_row(void)
{
    struct jbd2_handle h;
    uint32_t blocks;

    row = "untake";
    begin(1024, 1024, 1024, 4);
    start(&h, 2, 0);
    CHECK(change(&h, 0, 0) == 0, "a change refused");
    blocks = J.running->nblocks;
    CHECK(change(&h, 9, 1) == 0 && J.running->nblocks == blocks + 1, "a new block refused");
    J.running->state = JBD2_TX_CLOSING;
    CHECK(jbd2_extend(&h, 0, 1) == 1, "void: a transaction that closes gives room");
    CHECK(jbd2_untake(&h, 9) == 0 && jbd2_untake(&h, 10) == 0, "a block's return refused");
    CHECK(J.running->nblocks == blocks && J.running->nrevokes == 0 && !record_of(9),
          "%u blocks and %u revokes after it", (unsigned)J.running->nblocks,
          (unsigned)J.running->nrevokes);
    J.running->state = JBD2_TX_RUNNING;
    live.use[9] = FREE;
    CHECK(change(&h, 10, 1) == 0, "no room for a block in place of the one given back");
    jbd2_stop(&h);
    end();
}

/** Give back every transaction of an aborted journal, the oldest first. */
static void drop_all(void)
{
    uint32_t i;

    while (J.placing) {
        struct jbd2_tx *tx = J.placing;

        J.placing = tx->next;
        jbd2_tx_drop(tx);
    }
    if (J.committing) {
        jbd2_tx_drop(J.committing);
    }
    if (J.running) {
        jbd2_tx_drop(J.running);
    }
    J.committing = J.running = 0;
    for (i = 0; i < BUFFERS; i++) {
        CHECK(!bufs[i].journal && bufs[i].kept == 0, "an aborted journal keeps buffer %u",
              (unsigned)i);
    }
    CHECK(kheap_host_blocks == 0, "%ld pieces of the heap lost by an abort", kheap_host_blocks);
}

/* The mount of the rows on the driver's handles, and its handle. */
static struct ext2_mount em;
static struct ext2_tx tx;

/* The block of that mount that is its inode table, or 0 for none. */
static uint32_t table;

/** The driver's look whether a pointer may name block `b`. */
int ext2_data_block_ok(const struct ext2_mount *m, ext2_blk_t b)
{
    (void)m;
    return b != 0 && b != table && b < BLOCKS;
}

/** Ask for `blocks` and `revokes` in the driver's handle: the answer must be
 * `want`, and the handle then have them, or stay as it was with `want`
 * negative. */
static void ask(uint32_t blocks, uint32_t revokes, int want, const char *what)
{
    struct ext2_tx was = tx;
    int rc = ext2_tx_room(&em, blocks, revokes);

    CHECK(rc == want, "%s: %d", what, rc);
    if (want < 0) {
        CHECK(memcmp(&was, &tx, sizeof(tx)) == 0, "%s: another handle", what);
        return;
    }
    CHECK(tx.em == &em && proc.fs_tx == &tx && tx.handle.tx == J.running, "%s: no handle", what);
    CHECK(proc.file_locks == 1, "%s: a handle counted %d times", what, proc.file_locks);
    CHECK(tx.handle.blocks == blocks && tx.handle.revokes == revokes, "%s: %u blocks", what,
          (unsigned)tx.handle.blocks);
    CHECK((tx.handle.tx == was.handle.tx) == (want == 0), "%s: another transaction", what);
}

/** Look that the driver's handle is closed, and end it. */
static void closed_look(const char *what)
{
    CHECK(!tx.em && !proc.fs_tx && J.running->handles == 0, "%s: a handle left open", what);
    CHECK(proc.file_locks == 0, "%s: a closed handle is counted", what);
    ext2_tx_end(&tx);
}

/** Open the driver's handle, or `t` inside it. */
static void ext2_start(struct ext2_tx *t, uint32_t blocks, uint32_t revokes)
{
    CHECK(ext2_tx_begin(&em, t, blocks, revokes) == 0, "a handle refused");
}

/** Room asked of the driver's handle: what it has, what its transaction still
 * gives, and what only the next one has; the last refused to a handle that is
 * shared, with nothing committed. */
static void again_row(void)
{
    static struct ext2_mount below;
    struct ext2_tx inner, low;
    uint32_t i, was;

    row = "again";
    em.journal = 0;
    CHECK(ext2_tx_room(&em, 9, 9) == 0, "no room without a journal");
    begin(1024, 4096, 40, 16);
    em.journal = &J;
    other_thread = thread_turn;
    CHECK(ext2_tx_room(&em, 1, 0) == -EIO, "room with no handle open");
    ext2_start(&tx, 10, 1);
    for (i = 0; i < 6; i++) {
        CHECK(change(&tx.handle, i, 0) == 0, "a change refused");
    }
    ask(4, 1, 0, "room it has");
    ask(8, 1, 0, "room its transaction has");
    was = commits;
    records = 0;
    ext2_start(&inner, 3, 0);
    ask(8, 1, 0, "room a shared handle has");
    ask(18, 0, -EIO, "room for a shared handle");
    ext2_tx_end(&inner);
    memset(&low, 0, sizeof(low));
    low.em = &below;
    low.outer = &tx;
    proc.fs_tx = &low;
    ask(18, 0, -EIO, "room under a handle on another mount");
    proc.fs_tx = &tx;
    CHECK(records == 2 && commits == was, "%d records and %u commits of what was refused", records,
          (unsigned)(commits - was));
    tx.handle.sync = 1;
    ask(18, 0, 1, "room of the next transaction");
    CHECK(commits == was + 1 && tx.handle.sync == 1, "no commit, or a sync lost");
    CHECK(change(&tx.handle, 1, 0) == 0, "a change refused");
    ext2_tx_end(&tx);
    CHECK(J.asked_tid == J.running->tid, "no commit asked for");
    closed_look("the end");
    end();
}

/** The same with no room anywhere and after an abort, which close a handle that
 * is not shared. */
static void again_fault_row(void)
{
    struct ext2_tx inner;

    row = "again, fault";
    begin(1024, 4096, 40, 4);
    ext2_start(&tx, 1, 0);
    CHECK(ext2_tx_room(&em, 19, 0) == -ENOSPC, "more than a transaction holds");
    closed_look("too much");
    ext2_start(&tx, 1, 0);
    ext2_start(&inner, 1, 0);
    jbd2_abort(&J, -EROFS);
    ask(2, 0, -EROFS, "a shared handle after an abort");
    ext2_tx_end(&inner);
    CHECK(ext2_tx_room(&em, 2, 0) == -EROFS, "room after an abort");
    closed_look("an abort");
    CHECK(ext2_tx_forget(&em, 1) == -EIO, "a change after it");
    drop_all();
}

/** The release of a removed directory whose damaged pointer names a block of
 * the inode table, or none of the volume's: the table keeps what other files
 * have changed there, in the log and in this handle, and gets no revoke. */
static void damaged_row(void)
{
    row = "damaged";
    begin(1024, 4096, 40, 8);
    table = 2;
    change_one(table);
    CHECK(commit(), "nothing to commit");
    ext2_start(&tx, 4, 2);
    CHECK(change(&tx.handle, table, 0) == 0, "a change refused");
    CHECK(ext2_tx_forget(&em, table) == 0, "a table's number fails the release");
    CHECK(ext2_tx_forget(&em, BLOCKS) == 0, "a number past the end fails the release");
    CHECK(ext2_tx_forget(&em, (ext2_blk_t)1 << 32) == 0, "a number past 32 bits fails it");
    CHECK(tx.handle.revokes == 2 && J.running->nrevokes == 0, "a revoke of it");
    CHECK(ext2_tx_forget(&em, 5) == 0 && J.running->nrevokes == 1, "a good number not forgotten");
    live.use[5] = FREE;
    free_tid[5] = J.running->tid;
    ext2_tx_end(&tx);
    end();
    table = 0;
}

/** An abort with a handle open, one transaction in the log and one that
 * commits. */
static void abort_row(void)
{
    static uint8_t before[BUFFERS][BCACHE_BLOCK_BYTES];
    struct jbd2_handle h, late;
    uint32_t i;

    row = "abort";
    begin(1024, 1024, 1024, 12);
    for (i = 0; i < 4; i++) {
        change_one(i);
    }
    (void)commit();
    change_one(0);
    change_one(4);
    (void)commit_close();
    start(&h, 6, 4);
    CHECK(change(&h, 0, 0) == 0 && change(&h, 1, 0) == 0 && release(&h, 2) == 0 &&
              release(&h, 4) == 0,
          "a change refused");
    jbd2_abort(&J, -EIO);
    CHECK(change(&h, 5, 0) == -EIO && change(&h, 1, 0) == -EIO && release(&h, 6) == -EIO,
          "a change after an abort");
    CHECK(jbd2_extend(&h, 1, 0) == -EIO && jbd2_start(&J, &late, 1, 0) == -EIO && !late.tx,
          "room after an abort");
    jbd2_stop(&h);
    CHECK(J.running->handles == 0, "a handle left open");
    for (i = 0; i < BUFFERS; i++) {
        cache_write(i); /* what is committed may go to its place still */
    }
    memcpy(before, disk, sizeof(before));
    drop_all();
    for (i = 0; i < BUFFERS; i++) {
        cache_write(i);
    }
    CHECK(memcmp(before, disk, sizeof(before)) == 0, "a write in place after an abort");
    cut();
}

/** Blocks changed without leave, one that no transaction has and one that is
 * committed and not in its place: the journal is aborted, and neither goes
 * anywhere. */
static void leave_row(void)
{
    static uint8_t before[BUFFERS][BCACHE_BLOCK_BYTES];
    struct jbd2_handle h;
    struct bbuf *b;
    uint32_t i;

    row = "leave";
    begin(1024, 1024, 1024, 8);
    change_one(4);
    (void)commit();
    start(&h, 2, 0);
    CHECK(change(&h, 0, 0) == 0, "a change refused");
    memcpy(before, disk, sizeof(before));
    for (i = 3; i <= 4; i++) {
        b = bcache_get(&device, i / 4);
        fill(memory[i / 4] + i % 4 * 1024, 1024);
        jbd2_dirty(&h, b, i % 4 * 1024, 1024);
        bcache_release(b);
    }
    CHECK(J.error == -EUCLEAN, "a change without leave, and no abort");
    jbd2_stop(&h);
    for (i = 0; i < BUFFERS; i++) {
        cache_write(i);
    }
    CHECK(memcmp(before, disk, sizeof(before)) == 0, "bytes without leave in their place");
    cut();
    drop_all();
}

/** The heap refuses at each place that asks it, and nothing has changed. */
static void memory_row(void)
{
    struct jbd2_handle h;
    struct jbd2_tx *tx;

    row = "memory";
    begin(4096, 1024, 1024, 8);
    kheap_host_largest = 1;
    CHECK(jbd2_start(&J, &h, 1, 0) == -ENOMEM && !J.running, "a start without memory");
    kheap_host_largest = 0;
    change_one(0);
    tx = commit_close();
    start(&h, 2, 2);
    kheap_host_largest = 1;
    CHECK(change(&h, 1, 0) == -ENOMEM && !record_of(1), "a record without memory");
    CHECK(change(&h, 0, 0) == -ENOMEM && !record_of(0)->next_tx && h.blocks == 2,
          "a frozen copy without memory");
    CHECK(jbd2_data_add(&h, 1, 0, 1) == -ENOMEM && !h.tx->data, "a range without memory");
    CHECK(release(&h, 0) == -ENOMEM && live.use[0] == META, "a table of revokes without memory");
    kheap_host_largest = 0;
    kheap_host_pages_left = 0;
    CHECK(release(&h, 0) == -ENOMEM && !record_of(0)->next_tx, "a revoke without memory");
    kheap_host_pages_left = 1;
    CHECK(release(&h, 0) == -ENOMEM && h.revokes == 2 && h.tx->nrevokes == 0,
          "a revoke without a page of its own");
    kheap_host_pages_left = -1;
    CHECK(change(&h, 0, 0) == 0 && change(&h, 1, 0) == 0 && release(&h, 0) == 0,
          "a change refused once there is memory");
    jbd2_stop(&h);
    commit_log(tx);
    commit_end(tx);
    end();
}

/* What another processor does just before the lock is taken the `hook_at`th
 * time. */
static uint32_t hook_at;
static void (*hook_does)(void);

/** Run `hook_does` once, before the take of the journal's lock that
 * `hook_at` counts down to. */
static void hook(struct spinlock *lock)
{
    if (lock == &J.lock && --hook_at == 0) {
        host_spin_hook = 0;
        hook_does();
    }
}

static uint8_t hook_copy[BCACHE_BLOCK_BYTES];
static struct jbd2_handle hook_handle;

/** The commit copies block 0 into the log. */
static void hook_bytes(void)
{
    jbd2_tx_bytes(record_of(0), hook_copy);
}

/** Another process opens a handle for one block. */
static void hook_start(void)
{
    start(&hook_handle, 1, 0);
}

/** The commit copies a block while a handle fetches the memory to freeze it,
 * and two first handles of a transaction meet. */
static void race_row(void)
{
    struct jbd2_handle h;
    struct jbd2_tx *tx;

    row = "race";
    begin(4096, 1024, 1024, 4);
    change_one(0);
    tx = commit_close();
    start(&h, 1, 0);
    hook_at = 2; /* the first try finds that it needs the memory */
    hook_does = hook_bytes;
    host_spin_hook = hook;
    CHECK(change(&h, 0, 0) == 0 && !host_spin_hook, "void: no race for the copy");
    CHECK(!record_of(0)->frozen && memcmp(hook_copy, truth[tx->tid % TIDS].bytes[0], 4096) == 0,
          "the commit's copy has a younger change");
    record_of(0)->copied = 0; /* the commit below copies it again */
    record_of(0)->frozen = 0;
    jbd2_stop(&h);
    J.free -= 3;
    tx->log_count = 3;
    log_write(COPY, tx->tid, 0, hook_copy);
    commit_end(tx);
    (void)commit();
    hook_at = 2;
    hook_does = hook_start;
    host_spin_hook = hook;
    start(&h, 1, 0);
    CHECK(!host_spin_hook && h.tx == hook_handle.tx && h.tx->handles == 2,
          "two transactions begun at once");
    jbd2_stop(&h);
    jbd2_stop(&hook_handle);
    end();
}

#define MANY 5000u

/** The block that the `i`th revoke of the table's row names. */
static uint64_t revoke_blk(uint32_t i)
{
    return (uint64_t)i * 1024u + ((uint64_t)(i % 3u) << 33);
}

/** A table of many revokes, added twice, taken back and listed. */
static void table_row(void)
{
    static struct jbd2_tx tx;
    static uint8_t seen[MANY];
    uint64_t list[7];
    uint32_t i, n, at = 0, count = 0;

    row = "table";
    CHECK(jbd2_revoke_list(&tx, &at, list, 7) == 0 && !jbd2_revoke_cancel(&tx, 1),
          "a revoke in no table");
    for (i = 0; i < 2 * MANY; i++) {
        CHECK(jbd2_revoke_add(&tx, revoke_blk(i % MANY)) == 0, "a revoke refused");
    }
    CHECK(tx.nrevokes == MANY, "%u revokes of %u blocks", (unsigned)tx.nrevokes, MANY);
    for (i = 0; i < MANY; i += 3) {
        CHECK(jbd2_revoke_cancel(&tx, revoke_blk(i)) && !jbd2_revoke_cancel(&tx, revoke_blk(i)),
              "a revoke not taken back, or twice");
    }
    for (i = 0; i < MANY; i += 6) {
        CHECK(jbd2_revoke_add(&tx, revoke_blk(i)) == 0, "a revoke refused");
    }
    while ((n = jbd2_revoke_list(&tx, &at, list, 7)) != 0) {
        for (i = 0; i < n; i++) {
            uint32_t k = (uint32_t)(list[i] & 0xffffffffu) / 1024u;

            CHECK(k < MANY && list[i] == revoke_blk(k) && !seen[k], "a block listed twice");
            seen[k % MANY] = 1;
            count++;
        }
    }
    for (i = 0; i < MANY; i++) {
        CHECK(seen[i] == (i % 3 != 0 || i % 6 == 0), "block %u listed wrongly", (unsigned)i);
    }
    CHECK(count == tx.nrevokes, "%u revokes listed of %u", (unsigned)count, (unsigned)tx.nrevokes);
    jbd2_revoke_free(&tx);
    CHECK(kheap_host_blocks == 0 && !tx.revokes, "a table not given back");
}

/** One range for each file, of all its new data. */
static void data_row(void)
{
    struct jbd2_handle h;
    const struct jbd2_data *d;
    uint32_t i, n = 0;

    row = "data";
    begin(4096, 1024, 1024, 4);
    start(&h, 1, 0);
    for (i = 0; i < 400; i++) {
        CHECK(jbd2_data_add(&h, i % 200, 5000 - i, 6000 + i) == 0, "a range refused");
    }
    for (d = h.tx->data; d; d = d->next) {
        CHECK(d->first == 5000 - 200 - d->file && d->last == 6000 + 200 + d->file,
              "file %lu from %lu to %lu", (unsigned long)d->file, (unsigned long)d->first,
              (unsigned long)d->last);
        n++;
    }
    CHECK(n == 200, "%u ranges for 200 files", (unsigned)n);
    jbd2_stop(&h);
    J.running->data->file = 0; /* the rest are no blocks of the volume */
    J.error = -EIO;
    drop_all();
}

/** Drop the data of file `ino`, made in transaction `made` at the mark 40: all
 * of it, what went dirty after `since`, or with `since` -1 nothing. */
static void drop_look(uint32_t ino, uint32_t made, int since, const char *what)
{
    static struct ext2_node n;
    uint32_t was = drops;

    n.ino = ino;
    n.made_tid = made;
    n.made_at = 40;
    ext2_tx_data_drop(&em, &n);
    CHECK(drops == was + (since >= 0) &&
              (since < 0 || (drop_file == ino && drop_since == (uint64_t)since)),
          "%s: %u drops, since %lu", what, (unsigned)(drops - was), (unsigned long)drop_since);
}

/** What a removed file has dirty is dropped unless the transaction that commits
 * has yet to write it, which goes by the number and by who had it then. */
static void removed_row(void)
{
    struct jbd2_tx *closed;

    row = "removed";
    begin(4096, 1024, 1024, 4);
    em.journal = &J;
    drop_look(7, 0, 0, "no transaction");
    ext2_start(&tx, 1, 0);
    CHECK(jbd2_data_add(&tx.handle, 7, 0, 4095) == 0, "no range for a file");
    ext2_tx_end(&tx);
    drop_look(7, 0, 0, "the running transaction has it");
    dirty_marks = 30;
    closed = commit_close();
    dirty_marks = 50;
    CHECK(closed->closed_at == 30, "closed at the mark %lu", (unsigned long)closed->closed_at);
    drop_look(7, 0, -1, "a commit waits for it");
    drop_look(7, closed->tid, -1, "a commit waits for one it made");
    drop_look(7, closed->tid + 1, 40, "a file made since has the number");
    drop_look(8, 0, 0, "a file the commit does not name");
    closed->tid = 0xffffffffu;
    drop_look(7, 1, 40, "a file made since the IDs wrapped");
    drop_look(7, 0xfffffffeu, -1, "a file made before that");
    closed->state = JBD2_TX_LOGGING;
    drop_look(7, 0, 0, "the commit has written it");
    closed->data->file = 0; /* no block of the volume */
    J.error = -EIO;
    drop_all();
    em.journal = 0;
    drop_look(7, 0, -1, "no journal");
}

/** Take three blocks of 1 KiB from block 100 on out of file `ino`: their data
 * is dropped but for what went dirty up to `since`, or with `since` -1 none of
 * it is. */
static void cut_look(uint32_t ino, uint32_t mode, int since, const char *what)
{
    static struct ext2_node n;
    uint32_t was = cuts;

    n.ino = ino;
    n.mode = mode;
    ext2_tx_data_cut(&em, &n, 100, 3);
    CHECK(cuts == was + (since >= 0) &&
              (since < 0 || (cut_file == ino && cut_sector == 200 && cut_count == 6 &&
                             cut_since == (uint64_t)since)),
          "%s: %u drops, since %lu", what, (unsigned)(cuts - was), (unsigned long)cut_since);
}

/** What a file has dirty of blocks that leave it is dropped, but for what the
 * transaction that commits has yet to write: the data that was dirty when it
 * closed. */
static void cut_row(void)
{
    struct jbd2_tx *closed;

    row = "cut";
    begin(4096, 1024, 1024, 4);
    em.journal = &J;
    em.block_shift = 10;
    cut_look(7, S_IFREG_, 0, "no transaction");
    cut_look(7, S_IFDIR_, -1, "a directory");
    ext2_start(&tx, 1, 0);
    CHECK(jbd2_data_add(&tx.handle, 7, 0, 4095) == 0, "no range for a file");
    cut_look(7, S_IFREG_, 0, "the running transaction has it");
    ext2_tx_end(&tx);
    dirty_marks = 30;
    closed = commit_close();
    dirty_marks = 50;
    cut_look(7, S_IFREG_, 30, "a commit waits for it");
    cut_look(8, S_IFREG_, 0, "a file the commit does not name");
    closed->state = JBD2_TX_LOGGING;
    cut_look(7, S_IFREG_, 0, "the commit has written it");
    closed->data->file = 0; /* no block of the volume */
    J.error = -EIO;
    drop_all();
    em.journal = 0;
    cut_look(7, S_IFREG_, -1, "no journal");
}

/* ---- the random load ---- */

static int committing; /* the thread is inside a commit, so no start may wait */

/** Open a handle for another thread, or not when it would wait for a commit
 * that waits for this turn. */
static void load_open(void)
{
    uint32_t blocks = 1 + roll(6), revokes = roll(4), i;
    struct jbd2_handle h;

    if (committing && !fits(blocks, revokes)) {
        return;
    }
    start(&h, blocks, revokes);
    for (i = 0; i < HANDLES && others[i].tx; i++) {
    }
    if (i < HANDLES) {
        others[i] = h;
    } else {
        jbd2_stop(&h);
    }
}

/** One step of the open handle `h`: a block changed, made, freed or given to a
 * file, more room, or the end. */
static void load_step(struct jbd2_handle *h)
{
    uint32_t blk = roll(volume_blocks()), what = roll(10), was = h->tx->nrevokes;

    if (what < 4 && live.use[blk] == META && h->blocks != 0) {
        CHECK(change(h, blk, 0) == 0, "a change refused");
    } else if (what < 6 && h->blocks != 0 && may_give(blk)) {
        CHECK(change(h, blk, 1) == 0, "a new block refused");
    } else if (what < 6 && h->blocks != 0 && free_tid[blk] == h->tx->tid && live.use[blk] == FREE &&
               truth[(h->tx->tid - 1) % TIDS].use[blk] == META) {
        CHECK(change(h, blk, 1) == 0, "a block freed here refused as metadata");
        revokes_back += h->tx->nrevokes < was;
    } else if (what < 7 && may_give(blk)) {
        CHECK(!record_of(blk), "a file is given a block with a record");
        give_file(h, blk);
    } else if (what < 9 && live.use[blk] == META && h->revokes != 0) {
        CHECK(release(h, blk) == 0, "a release refused");
    } else if (what < 9 && live.use[blk] == DATA) {
        live.use[blk] = FREE;
        free_tid[blk] = h->tx->tid;
    } else if (what == 9 && jbd2_extend(h, 1, 1) != 0) {
        jbd2_stop(h);
    }
}

/** One turn of everybody but the thread. */
static void load_turn(void)
{
    struct jbd2_handle *h = &others[roll(HANDLES)];

    switch (roll(8)) {
    case 0:
        load_open();
        break;
    case 1:
        cache_write(roll(BUFFERS));
        break;
    case 2:
        cache_evict(roll(BUFFERS));
        break;
    case 3:
        if (h->tx) {
            jbd2_stop(h);
        }
        break;
    default:
        if (h->tx) {
            load_step(h);
        }
    }
}

/** Turns between two steps of a commit. */
static void load_between(void)
{
    uint32_t n = roll(9);

    committing++;
    while (n-- > 0) {
        load_turn();
    }
    committing--;
}

/** `rounds` journals, each with some hundred turns. */
static void load(uint32_t rounds)
{
    static const uint32_t sizes[3] = {1024, 2048, 4096};
    uint32_t i;

    row = "load";
    while (rounds-- > 0) {
        first_tid = roll(4) == 0 ? ~0u - roll(8) : 1 + roll(1000);
        begin(sizes[roll(3)], 80 + roll(200), 40 + roll(100), 4);
        other_thread = thread_turn;
        between = load_between;
        for (i = 0; i < 400; i++) {
            load_turn();
            if (roll(24) == 0) {
                checkpoint();
            } else if (roll(24) == 0) {
                other_thread = finish_one;
                (void)commit();
                other_thread = thread_turn;
            }
        }
        for (i = 0; i < HANDLES; i++) {
            if (others[i].tx) {
                jbd2_stop(&others[i]);
            }
        }
        end();
    }
    first_tid = 7;
}

int main(int argc, char **argv)
{
    if (argc == 4 && strcmp(argv[1], "-m") == 0) {
        dice = (uint32_t)atoi(argv[2]) * 2654435761u | 1u;
        load((uint32_t)atoi(argv[3]));
    } else {
        frozen_row(1024);
        frozen_row(4096);
        revoke_row(1024);
        revoke_row(4096);
        parts_row();
        room_row();
        untaken_row();
        reserve_row();
        untake_row();
        again_row();
        again_fault_row();
        damaged_row();
        abort_row();
        leave_row();
        memory_row();
        race_row();
        table_row();
        data_row();
        removed_row();
        cut_row();
        load(300);
        CHECK(copies_frozen > 0 && revokes_back > 0 && waits + asks > 0,
              "void: the load froze %u copies and took %u revokes back", (unsigned)copies_frozen,
              (unsigned)revokes_back);
    }
    printf("jbd2_tx: %u commits, %u cuts, %u copies frozen, %u revokes taken back, %d failed\n",
           (unsigned)commits, (unsigned)cuts, (unsigned)copies_frozen, (unsigned)revokes_back,
           fails);
    return fails != 0;
}
