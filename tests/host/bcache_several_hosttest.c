/*
 * bcache_several_hosttest.c: the buffer cache, rach2/sys/fs/bcache.c, with
 * several writes on the disk at once (block/writes.h), which end in any order
 * and any of which may fail.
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
 * Usage: bcache_several_hosttest [-m SEED ROUNDS]
 *
 * A round makes some of the sectors of a small device dirty, and some kept by a
 * journal, and has the cache write them by one of its ways. The test keeps what
 * each sector must hold, `want`, and what may not reach the device yet, `kept`,
 * and judges the device, `medium`, by them. The block layer's stand-in
 * (blockmax_host.c) asks the test which write the disk answers next, and only
 * then gives its bytes to the device. While the cache waits for an answer
 * another process has its turn: it may store in any block that nobody holds,
 * and finds held every block that a write out has. Some rounds halt the
 * device's writes at such a wait, as a journal's abort does, or end the
 * journal.
 *
 * With -m, ROUNDS random rounds from SEED, and nothing else.
 */

#include "../../rach2/sys/fs/bcache.h"
#include "../../rach2/sys/block/writes.h"
#include "../../rach2/sys/lib/kerrno.h"
#include "../../rach2/sys/proc/process.h"

extern int printf(const char *fmt, ...);
extern int atoi(const char *s);
extern void _exit(int status);
extern int fflush(void *stream);

extern int (*blockmax_answers)(int n, int wait);
extern int (*blockmax_room)(int n);
extern uint32_t blockmax_longest;
extern int blockmax_out, blockmax_out_most, blockmax_sent, blockmax_answering;
extern int blockmax_flushes_early, blockmax_flushes;

process_t proc_a, proc_b;
struct percpu cpu_table[NR_CPUS] = {{.current = &proc_a}};
static uint32_t seed = 1, round_no;
static int fails;

/** Count a failed check and print it with the round it is of. */
static void check(int ok, const char *what)
{
    if (!ok && ++fails < 20) {
        printf("bcache_several_hosttest: FAIL: seed %u, round %u: %s\n", seed, round_no, what);
    }
}

static uint32_t state;

/** A random number below `n`. */
static uint32_t roll(uint32_t n)
{
    state = state * 1664525u + 1013904223u;
    return (state >> 8) % n;
}

/** The kernel's panic: the end of the test. */
void k_panic(const char *s)
{
    printf("bcache_several_hosttest: FAIL: seed %u, round %u: panic: %s\n", seed, round_no, s);
    (void)fflush(0);
    _exit(44);
}

/** No caller holds a lock of the mount table. */
int vfs_ns_held_by_caller(void)
{
    return 0;
}

static int recorded; /* the failed writes that the cache recorded */

/** Record a failed write. */
void vfs_device_failed(block_device_t *dev, uint64_t lba, int rc)
{
    (void)dev;
    (void)lba;
    recorded += rc == -EIO;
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

/** Wake no one: the other process runs when the first one waits. */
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

/** The end of a turn of a victim search: nobody else runs here. */
void sched_give_way(void)
{}

/* ---- the device and what it must hold ---- */

#define BLOCKS  96u
#define SECTORS (BLOCKS * 8u)
static unsigned char medium[SECTORS * 512u];
static uint32_t want[SECTORS];         /* the number whose copies fill the sector in memory */
static unsigned char kept[SECTORS];    /* a journal keeps it from its place */
static unsigned char owed[SECTORS];    /* dirty: the next sync writes it */
static unsigned char stored[SECTORS];  /* by the other process during the call */
static unsigned char written[SECTORS]; /* the writes the device had of it in the call */
static uint32_t numbers;               /* the last number given to a sector */
static int journal;                    /* the device has one */
static uint32_t writes, fail_at; /* the requests of the call; the one that fails, from 1, or 0 */
static uint32_t fail_most;       /* how many fail from there on */
static int failed;               /* those that did, */
static int failed_once;          /* in either call of the round */
static int sent;                 /* the writes sent when the first failed */
static struct bbuf *other;       /* the block the other process holds, or NULL */
static uint32_t waits;           /* the call's waits for an answer */
static uint32_t halt_at,
    end_at;             /* that at which the writes are halted, or the journal ends, or 0 */
static int halted;      /* the device's writes are, */
static int sent_before; /* after so many were sent */

/** Fill a sector's bytes with `n`. */
static void fill(unsigned char *at, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < 512; i += 4) {
        __builtin_memcpy(at + i, &n, 4);
    }
}

/** Whether a sector's bytes are copies of `n`. */
static int holds(const unsigned char *at, uint32_t n)
{
    uint32_t i, v;

    for (i = 0; i < 512; i += 4) {
        __builtin_memcpy(&v, at + i, 4);
        if (v != n) {
            return 0;
        }
    }
    return 1;
}

/** The device's read. */
static int medium_read(block_device_t *d, uint64_t lba, uint32_t count, void *buf)
{
    (void)d;
    __builtin_memcpy(buf, medium + lba * 512u, count * 512u);
    return 0;
}

/** The device's write, when the disk answers it: of sectors that the cache owes
 * and no journal keeps, each once in a call, with the bytes that they have in
 * memory now, since nobody stores in a buffer before its write has ended. */
static int medium_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    const unsigned char *from = buf;
    uint32_t i;

    bcache_journal_check(d, lba, count);
    check((!halted && !failed) || blockmax_answering,
          "a write that goes alone after a halt or a failure");
    writes++;
    if (fail_at && writes >= fail_at && writes < fail_at + fail_most) {
        sent = failed ? sent : blockmax_sent;
        failed++;
        failed_once = 1;
        return -EIO;
    }
    for (i = 0; i < count; i++) {
        uint32_t s = (uint32_t)lba + i;

        check(!kept[s], "a write of a sector that the journal keeps");
        check(owed[s], "a write of a sector that is not dirty");
        check(!written[s] || stored[s], "a sector written twice in a call");
        check(holds(from + i * 512u, want[s]), "a write of other bytes than the memory's");
        written[s] = 1;
        owed[s] = 0;
        __builtin_memcpy(medium + s * 512u, from + i * 512u, 512);
    }
    return 0;
}

static block_device_t disk = {.sector_size = 512,
                              .sector_count = SECTORS,
                              .flags = BLOCK_FAULT_SAFE,
                              .read = medium_read,
                              .write = medium_write};

/** A block request, made by the device's own read or write. */
int block_request(block_device_t *device, int write, uint64_t lba, uint32_t count, void *data)
{
    return write ? device->write(device, lba, count, data) : device->read(device, lba, count, data);
}

/** The journal's end of a write: the buffer is still held, and none of the
 * sectors is owed any more unless the write failed. */
static void wrote(void *arg, struct bbuf *b, uint32_t sectors, uint64_t version, int rc)
{
    uint32_t i;

    (void)arg;
    check(journal, "a journal that has ended is told of a write");
    check(b->holder == (int)proc_a.pid, "the journal is told of a buffer that is not held");
    check(version == b->touched, "the journal is told of an old version");
    for (i = 0; i < 8; i++) {
        if (sectors & (1u << i)) {
            check(owed[b->blk * 8u + i] == (rc != 0), "the journal is told of another end");
        }
    }
}

/** Store in the sectors of the bits `which` of block `blk`, as a transaction
 * that keeps them (`keep`), or as a file's data does. */
static void store(uint64_t blk, uint32_t which, int keep)
{
    struct bbuf *b = bcache_get(&disk, blk);
    uint32_t i;

    for (i = 0; i < 8; i++) {
        uint32_t s = (uint32_t)blk * 8u + i;

        if (!(which & (1u << i))) {
            continue;
        }
        want[s] = ++numbers;
        fill(b->data + i * 512u, want[s]);
        if (keep) {
            bcache_journal_hold(b, i * 512u, 512);
        } else if (!kept[s]) {
            bcache_dirty_part(b, i * 512u, 512, 0);
        }
        kept[s] = kept[s] || keep;
        owed[s] = !kept[s];
        stored[s] = 1;
    }
    bcache_release(b);
}

/* ---- the other process, and the disk's answers ---- */

/** A turn of the other process, when the first one waits. */
static void turn_other(void)
{
    uint64_t blk = roll(BLOCKS);

    current_proc = &proc_b;
    if (other) {
        bcache_release(other);
        other = 0;
    } else if (!bcache_busy(&disk, blk)) {
        if (roll(4) == 0) {
            other = bcache_get(&disk, blk);
        } else {
            store(blk, journal ? 1u + roll(255) : 255u, journal && roll(3) == 0);
        }
    }
    current_proc = &proc_a;
}

/** Halt the device's writes, or end its journal when that keeps nothing, if
 * this wait is the one the round has chosen for it. */
static void turn_ends(void)
{
    uint32_t s = 0;

    waits++;
    if (waits == halt_at) {
        bcache_halt_writes(&disk);
        halted = 1;
        sent_before = blockmax_sent;
    }
    while (s < SECTORS && !kept[s]) {
        s++;
    }
    if (journal && waits == end_at && s == SECTORS) {
        current_proc = &proc_b;
        (void)bcache_journal(&disk, 0, 0);
        current_proc = &proc_a;
        journal = 0;
    }
}

/** The disk's next answer, of `n` writes out. Those that ended before it have
 * left dirty what the disk does not have yet, which `bcache_dirtied` says of a
 * block whose last write has not failed. */
static int answers(int n, int wait)
{
    uint32_t s;

    for (s = 0; s < SECTORS && !failed_once; s++) {
        check(!owed[s] || bcache_dirtied(&disk, s / 8) != 0,
              "a block taken for clean with a sector yet to be written");
    }
    if (!wait) {
        return roll(4) == 0 ? (int)roll((uint32_t)n) : -1;
    }
    turn_ends();
    if (roll(3) == 0) {
        turn_other();
    }
    return (int)roll((uint32_t)n);
}

/** Whether the pool has room for one more. */
static int room(int n)
{
    (void)n;
    return roll(8) != 0;
}

/** A wait for a buffer, which the other process has: none of the cache's own
 * writes may be out, since that process may want one of their buffers. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    check(blockmax_out == 0, "a wait for a buffer with a write out");
    if (other) {
        current_proc = &proc_b;
        bcache_release(other);
        other = 0;
        current_proc = &proc_a;
    }
    if (!cond(arg)) {
        k_panic("a wait without an end");
    }
    return 0;
}

/** A killable wait, as `wq_wait_event_nointr`. */
int wq_wait_event_killable(wait_queue_t *wq, wq_cond_fn cond, void *arg, const char *name)
{
    (void)name;
    return wq_wait_event_nointr(wq, cond, arg);
}

/* ---- the rounds ---- */

/** Begin a call: nothing written, stored or failed in it yet. */
static void call_begin(void)
{
    __builtin_memset(stored, 0, sizeof(stored));
    __builtin_memset(written, 0, sizeof(written));
    writes = 0;
    waits = 0;
    failed = 0;
    recorded = 0;
    halted = 0;
}

/** Judge the memory, the medium and the cache's dirty mark of every sector
 * after a call that answered `rc`, for the blocks `mine` says, or all. */
static void call_end(int rc, const unsigned char *mine)
{
    uint32_t s, i, dirty = 0;

    check(blockmax_out == 0, "a call returns with a write out");
    check(blockmax_flushes_early == 0, "a flush begins with a write out");
    check(rc != 0 || !failed, "a failed write is answered");
    check(rc == 0 || failed || halted, "a call fails without a cause");
    check(!halted || blockmax_sent == sent_before, "a write sent after the halt");
    /* A block refused after the halt is recorded too. */
    check(halted ? recorded >= failed : recorded == failed, "each failed write is recorded once");
    check(!failed || sent == blockmax_sent, "a write sent after one had failed");
    if (other) {
        current_proc = &proc_b;
        bcache_release(other);
        other = 0;
        current_proc = &proc_a;
    }
    for (s = 0; s < SECTORS; s += 8) {
        int some = 0;

        for (i = s; i < s + 8; i++) {
            some |= owed[i];
            check(kept[i] || owed[i] || holds(medium + i * 512u, want[i]),
                  "a clean sector that the medium lacks");
            check(!owed[i] || stored[i] || rc != 0 || (mine && !mine[s / 8]),
                  "a call that went well leaves a sector it owed");
        }
        dirty += some;
        check(bcache_dirtied(&disk, s / 8) != 0 || !some || rc != 0,
              "a dirty block that the cache takes for a clean one");
        check(!bcache_busy(&disk, s / 8), "a call leaves a buffer held");
    }
    check(bcache_dirty_count() == dirty, "the cache counts as many dirty blocks as there are");
}

/** Every kept sector's transaction is on the medium: it may go now. */
static void commit(void)
{
    uint32_t s;

    for (s = 0; s < SECTORS; s++) {
        if (kept[s]) {
            struct bbuf *b = bcache_get(&disk, s / 8);

            (void)bcache_journal_let(b, s % 8 * 512u, 512);
            bcache_release(b);
            kept[s] = 0;
            owed[s] = 1;
        }
    }
}

/** Call the cache by the way `way`: 0, or the call's -errno. */
static int call(uint32_t way, const uint64_t *list, uint32_t n)
{
    switch (way) {
    case 0:
        return bcache_sync(&disk);
    case 1:
        return bcache_sync_unflushed(&disk);
    case 2:
        return bcache_writeback(&disk, bcache_marks());
    case 3:
        return bcache_write_blocks(&disk, list, n);
    default:
        return bcache_sync_unflushed(&disk);
    }
}

/** A round: an empty cache, some dirty sectors, a call that may fail, and one
 * after it that does not and leaves nothing. */
static void a_round(void)
{
    static const uint32_t limits[4] = {16, 40, 100, 400};
    unsigned char mine[BLOCKS];
    uint64_t list[BLOCKS];
    uint32_t i, n = 0, way, most = 1 + roll(BLOCKS), rc;

    journal = roll(4) != 0;
    way = journal ? roll(4) : 4;
    (void)bcache_journal(&disk, 0, 0);
    (void)bcache_drop(&disk);
    disk.flags = BLOCK_FAULT_SAFE | (roll(2) ? BLOCK_WRITE_THROUGH : 0);
    disk.max_sectors = 8u << roll(6);
    __builtin_memset(kept, 0, sizeof(kept));
    __builtin_memset(owed, 0, sizeof(owed));
    for (i = 0; i < SECTORS; i++) {
        want[i] = ++numbers;
        fill(medium + i * 512u, want[i]);
    }
    bcache_set_limit(limits[1 + roll(3)] + (journal ? BLOCKS * 2u : BLOCKS));
    blockmax_answers = answers;
    blockmax_room = roll(2) ? room : 0;
    blockmax_longest = roll(4) == 0 ? 8u << roll(4) : 0;
    blockmax_flushes_early = 0;
    if (journal) {
        check(bcache_journal(&disk, wrote, 0) == 0, "a device takes a journal");
    }
    for (i = 0; i < most; i++) {
        store(roll(4) == 0 ? roll(BLOCKS) : i, !journal || roll(3) ? 255u : 1u + roll(255),
              journal && roll(3) == 0);
    }
    if (roll(2)) {
        commit();
    }
    for (i = 0; i < BLOCKS; i++) {
        mine[i] = way != 3 || roll(4) != 0;
        if (mine[i]) {
            list[n++] = i;
        }
    }
    fail_at = roll(3) == 0 ? 1 + roll(12) : 0;
    fail_most = 1 + roll(3);
    failed_once = 0;
    halt_at = roll(6) == 0 ? 1 + roll(8) : 0;
    end_at = roll(6) == 0 ? 1 + roll(8) : 0;
    call_begin();
    rc = (uint32_t)call(way, list, n);
    call_end((int)rc, mine);
    fail_at = halt_at = end_at = 0;
    disk.flags &= ~(BLOCK_WRITE_FAILED | BLOCK_WRITES_HALTED);
    commit();
    call_begin();
    way = journal ? 0 : 4;
    call_end(call(way, list, n), 0);
}

/** The write sent last is answered first, and only when the cache waits. */
static int last_first(int n, int wait)
{
    return wait ? n - 1 : -1;
}

/** Whether a call by the way `way` has as many writes out as it may, one for
 * each block without a neighbour, and flushes once after them if at all. */
static void width_row(uint32_t way)
{
    uint64_t list[BLOCKS / 2];
    uint32_t i;

    (void)bcache_journal(&disk, 0, 0);
    (void)bcache_drop(&disk);
    disk.flags = BLOCK_FAULT_SAFE | BLOCK_WRITE_THROUGH;
    disk.max_sectors = 64;
    bcache_set_limit(1000);
    blockmax_answers = last_first;
    blockmax_room = 0;
    blockmax_longest = 0;
    __builtin_memset(kept, 0, sizeof(kept));
    __builtin_memset(owed, 0, sizeof(owed));
    journal = way != 4;
    if (journal) {
        check(bcache_journal(&disk, wrote, 0) == 0, "a device takes a journal");
    }
    for (i = 0; i < BLOCKS / 2; i++) {
        list[i] = i * 2;
        store(i * 2, 255, 0);
    }
    call_begin();
    blockmax_out_most = blockmax_flushes = 0;
    call_end(call(way, list, BLOCKS / 2), 0);
    check(writes == BLOCKS / 2, "a write for each block that has no neighbour");
    check(blockmax_out_most == BLOCK_WRITES_MOST, "as many writes out as a set holds");
    check(blockmax_flushes == (way == 0), "a sync flushes once, after them");
}

int main(int argc, char **argv)
{
    uint32_t rounds = 1000, seeds = 6, way;

    proc_a.pid = 9;
    proc_b.pid = 10;
    if (argc == 4 && argv[1][1] == 'm') {
        seed = (uint32_t)atoi(argv[2]);
        rounds = (uint32_t)atoi(argv[3]);
        seeds = 1;
    } else {
        for (way = 0; way < 5; way++) {
            width_row(way);
        }
    }
    while (seeds-- > 0 && fails == 0) {
        state = seed * 7919u + 1u;
        for (round_no = 1; round_no <= rounds && fails == 0; round_no++) {
            a_round();
        }
        seed++;
    }
    if (fails == 0) {
        printf("bcache_several_hosttest: OK\n");
    }
    return fails > 255 ? 255 : fails;
}
