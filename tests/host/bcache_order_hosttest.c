/*
 * bcache_order_hosttest.c: the order of the buffer cache's writes,
 * rach2/sys/fs/bcache.c, on a device without a journal: a disk that answers in
 * any order, and one that keeps what it answered in a cache of its own.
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
 * Usage: bcache_order_hosttest [-m SEED ROUNDS]
 *
 * A round changes blocks of every class that the cache orders (bcache.h):
 * firsts, afters, a directory's entries, blocks written last, pointer blocks,
 * and data of owners and shared; some changes ask for an order after another
 * block. Then it has the cache write by one of its ways, with several writes
 * out at once or one, while another process changes blocks at the waits. The
 * test numbers the changes, and a block holds the number of its last. At the
 * end of each write it judges every change the write has put on the device: all
 * that must come before it was on the medium when the write was sent. There it
 * is once the disk has answered it, and on a disk that keeps a cache once a
 * flush that began after the answer has ended, unless the write asked for the
 * flush itself.
 *
 * With -m, ROUNDS random rounds from SEED, and nothing else.
 */

#include "../../rach2/sys/fs/bcache.h"
#include "../../rach2/sys/block/writes.h"
#include "../../rach2/sys/lib/kerrno.h"
#include "../../rach2/sys/klog.h"
#include "../../rach2/sys/proc/process.h"

extern int printf(const char *fmt, ...);
extern int atoi(const char *s);
extern void _exit(int status);
extern int fflush(void *stream);

extern int (*blockmax_answers)(int n, int wait);
extern int (*blockmax_room)(int n);
extern void (*blockmax_sending)(uint64_t lba, uint32_t count);
extern uint32_t blockmax_longest, blockmax_last_flags;
extern int blockmax_out, blockmax_sent, blockmax_answering;
extern int blockmax_flushes_early, blockmax_flushes, blockmax_flush_rc;

process_t proc_a, proc_b;
struct percpu cpu_table[NR_CPUS] = {{.current = &proc_a}};
static uint32_t seed = 1, round_no;
static int fails;

/** Count a failed check and print it with the round it is of. */
static void check(int ok, const char *what)
{
    if (!ok && ++fails < 20) {
        printf("bcache_order_hosttest: FAIL: seed %u, round %u: %s\n", seed, round_no, what);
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
    printf("bcache_order_hosttest: FAIL: seed %u, round %u: panic: %s\n", seed, round_no, s);
    (void)fflush(0);
    _exit(44);
}

/** No caller holds a lock of the mount table. */
int vfs_ns_held_by_caller(void)
{
    return 0;
}

/** Record no failed write: the test fails them itself. */
void vfs_device_failed(block_device_t *dev, uint64_t lba, int rc)
{
    (void)dev;
    (void)lba;
    (void)rc;
}

/** The kernel log: a record of a broken order is a failure. */
void klog(int level, const char *sys, const char *fmt, ...)
{
    (void)sys;
    check(level > KLOG_CRIT, fmt);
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

/* ---- the blocks and their changes ---- */

#define BLOCKS  240u /* more than the cache's list of unflushed writes holds */
#define CHANGES 900u
#define OWNERS  6u

/* The classes, each a stretch of blocks, so that neighbours go in runs. */
enum kind { FIRST, AFTER, ENTRY, LAST, POINTER, DATA, SHARED };

/** The class of block `blk`. */
static enum kind kind_of(uint32_t blk)
{
    static const unsigned char ends[7] = {40, 60, 110, 140, 160, 200, 240};
    int k = 0;

    while (blk >= ends[k]) {
        k++;
    }
    return (enum kind)k;
}

/** The owner of a block of data or pointers, or the one a block written last
 * names. */
static uint64_t owner_of(uint32_t blk)
{
    return blk % OWNERS + 1u;
}

/** The level of a pointer block, and 0 for any other. */
static int level_of(uint32_t blk)
{
    return kind_of(blk) != POINTER ? 0 : blk < 150 ? 1 : 2;
}

/* A change, by its number from 1. */
static struct change {
    uint32_t blk;
    int first;         /* it was marked as a `first` */
    uint32_t after[2]; /* the blocks it was ordered after, as they stood then, */
    int orders;        /* so many of them */
    uint32_t answered; /* the time at which the disk answered a write that has it, */
    uint32_t durable;  /* and that at which it was on the medium; 0 for not yet */
} changes[CHANGES + 1u];
static uint32_t numbers;      /* the last change's number */
static uint32_t want[BLOCKS]; /* the number of the last change of each block, 0 for none */
static uint32_t medium[BLOCKS];
static uint32_t now;                        /* the time: writes sent, answers and flushes */
static uint32_t sent_at[1u << 16];          /* the time each write of a set was sent */
static int flushes_seen;                    /* of `blockmax_flushes` */
static int keeps;                           /* the disk keeps a cache of its own */
static int fail_in;                         /* the writes until one fails, or 0 */
static struct bbuf *other;                  /* the block the other process holds, or NULL */
static int in_turn;                         /* the other process has its turn */
static uint32_t limits[3] = {40, 90, 2000}; /* of the cache's buffers */

/** Whether the change `d` must be on the medium before `c` reaches the device,
 * by the contracts of bcache.h. */
static int precedes(uint32_t d, uint32_t c)
{
    const struct change *a = &changes[d], *b = &changes[c];
    enum kind before = kind_of(a->blk), after = kind_of(b->blk);
    int i;

    if (d >= c || a->blk == b->blk) {
        return 0;
    }
    for (i = 0; i < b->orders; i++) {
        if (b->after[i] == a->blk) {
            return 1;
        }
    }
    if (after == AFTER) {
        return a->first;
    }
    if ((after != LAST && after != POINTER) || before == AFTER || before == LAST ||
        before == ENTRY) {
        return 0;
    }
    if (before == FIRST || before == SHARED) {
        return 1;
    }
    return owner_of(a->blk) == owner_of(b->blk) &&
           (after == LAST || level_of(a->blk) < level_of(b->blk));
}

/** Take note of a flush that has ended since the last call: what the disk had
 * answered before it is on the medium. */
static void flushes_note(void)
{
    uint32_t i;

    if (blockmax_flushes == flushes_seen) {
        return;
    }
    flushes_seen = blockmax_flushes;
    check(blockmax_flushes_early == 0, "a flush begins with a write out");
    now++;
    for (i = 1; i <= numbers && blockmax_flush_rc == 0; i++) {
        if (changes[i].answered && !changes[i].durable) {
            changes[i].durable = now;
        }
    }
}

/** Note the time at which a write of a set is sent. */
static void sending(uint64_t lba, uint32_t count)
{
    (void)lba;
    (void)count;
    flushes_note();
    sent_at[blockmax_sent & 0xffff] = ++now;
}

static void turn_other(void);

/** The device's read. */
static int medium_read(block_device_t *d, uint64_t lba, uint32_t count, void *buf)
{
    uint32_t i;

    (void)d;
    for (i = 0; i < count; i++) {
        __builtin_memcpy((char *)buf + i * 512u, &medium[(lba + i) / 8], 4);
    }
    return 0;
}

/** Judge the change `c`, which a write sent at the time `at` has put on the
 * device. */
static void judge(uint32_t c, uint32_t at)
{
    uint32_t d;

    for (d = 1; d < c; d++) {
        if (precedes(d, c) && (!changes[d].durable || changes[d].durable > at) && ++fails < 20) {
            printf("bcache_order_hosttest: FAIL: seed %u, round %u: change %u, of block %u, "
                   "sent before change %u, of block %u, was on the medium\n",
                   seed, round_no, c, changes[c].blk, d, changes[d].blk);
        }
    }
}

/** The device's write, when the disk answers it. */
static int medium_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    const char *from = buf;
    int lasts = !keeps || (!blockmax_answering && (d->flags & BLOCK_WRITE_THROUGH) &&
                           !(blockmax_last_flags & BLOCK_REQ_NOFLUSH));
    uint32_t i, c, at, n;

    flushes_note();
    at = blockmax_answering ? sent_at[blockmax_answering & 0xffff] : ++now;
    if (!blockmax_answering) {
        check(blockmax_out == 0, "a write that goes alone beside others");
        turn_other();
    }
    if (fail_in && --fail_in == 0) {
        return -EIO;
    }
    now++;
    for (i = 0; i < count; i += 8) {
        uint32_t blk = (uint32_t)(lba + i) / 8;

        __builtin_memcpy(&n, from + i * 512u, 4);
        for (c = 1; c < 8; c++) {
            check(__builtin_memcmp(from + i * 512u, from + (i + c) * 512u, 4) == 0,
                  "a write has parts of two states of a block");
        }
        check(n >= medium[blk] && n <= want[blk], "an older state of a block written over a newer");
        for (c = medium[blk] + 1; c <= n; c++) {
            if (changes[c].blk == blk) {
                judge(c, at);
                changes[c].answered = now;
                changes[c].durable = lasts ? now : 0;
            }
        }
        medium[blk] = n;
    }
    return 0;
}

/** The flush that says of a disk that is not write-through that it keeps a
 * cache; the stand-in for the block layer does not call it. */
static int medium_flush(block_device_t *d, struct block_request *r)
{
    (void)d;
    (void)r;
    return 0;
}

static block_device_t disk = {.sector_size = 512,
                              .sector_count = BLOCKS * 8u,
                              .flags = BLOCK_FAULT_SAFE,
                              .read = medium_read,
                              .write = medium_write};

/** A block request, made by the device's own read or write. */
int block_request(block_device_t *device, int write, uint64_t lba, uint32_t count, void *data)
{
    return write ? device->write(device, lba, count, data) : device->read(device, lba, count, data);
}

/** Whether `blk` is written last. */
static int is_last(void *arg, uint64_t blk)
{
    (void)arg;
    return kind_of((uint32_t)blk) == LAST;
}

/** Whether `blk`, written last, may name the blocks of `owner`. */
static int names(void *arg, uint64_t blk, uint64_t owner)
{
    (void)arg;
    return owner_of((uint32_t)blk) == owner ? BCACHE_NAMES_NEW : 0;
}

/** The one owner that `blk` names. */
static int owners(void *arg, uint64_t blk, uint64_t *first, uint64_t *count)
{
    (void)arg;
    *first = owner_of((uint32_t)blk);
    *count = 1;
    return 1;
}

/** Mark `b` as its class asks; a block written last is a `first` with
 * `first` set. */
static void mark(struct bbuf *b, uint32_t blk, int first)
{
    switch (kind_of(blk)) {
    case FIRST:
        bcache_dirty_ordered(b, BCACHE_ORDER_FIRST);
        break;
    case AFTER:
        bcache_dirty_ordered(b, BCACHE_ORDER_AFTER);
        break;
    case ENTRY:
        bcache_dirty_entry(b);
        break;
    case LAST:
        if (first) {
            bcache_dirty_ordered(b, BCACHE_ORDER_FIRST);
        } else {
            bcache_dirty(b);
        }
        break;
    case POINTER:
        bcache_dirty_pointer(b, owner_of(blk), level_of(blk));
        break;
    case DATA:
        bcache_dirty_owned(b, owner_of(blk));
        break;
    default:
        bcache_dirty(b);
    }
}

/** Change a block that nobody holds, one in two of those that may carry orders
 * after one or two others. */
static void change(void)
{
    uint32_t blk = roll(BLOCKS), i;
    enum kind kind = kind_of(blk);
    struct change *c = &changes[numbers + 1u];
    struct bbuf *b;

    if (numbers == CHANGES || bcache_busy(&disk, blk)) {
        return;
    }
    __builtin_memset(c, 0, sizeof(*c));
    c->blk = blk;
    if ((kind == ENTRY || kind == LAST) && roll(2)) {
        c->orders = 1 + (int)roll(2);
    }
    for (i = 0; i < (uint32_t)c->orders; i++) {
        do {
            c->after[i] = 60 + roll(80);
        } while (c->after[i] == blk);
        check(bcache_order_after(&disk, c->after[i]) == 0, "an order is kept");
    }
    b = bcache_get(&disk, blk);
    if (c->orders) {
        check(bcache_change(b) == 0, "a change takes its orders");
    }
    c->first = kind == FIRST || (kind == LAST && b->order != BCACHE_ORDER_AFTER && roll(4) == 0);
    want[blk] = ++numbers;
    for (i = 0; i < 8; i++) {
        __builtin_memcpy(b->data + i * 512u, &want[blk], 4);
    }
    mark(b, blk, c->first);
    bcache_order_end();
    if (in_turn && roll(4) == 0) {
        other = b;
    } else {
        bcache_release(b);
    }
}

/** A turn of the other process, at a wait of the first one for the disk. It has
 * none while the cache is small, since a miss of its own might then wait for
 * what the first one holds. */
static void turn_other(void)
{
    uint32_t i;

    if (in_turn || bcache_capacity() < 1000 || roll(2)) {
        return;
    }
    in_turn = 1;
    current_proc = &proc_b;
    if (other) {
        bcache_release(other);
        other = 0;
    } else {
        for (i = roll(5); i > 0 && !other; i--) {
            change();
        }
    }
    current_proc = &proc_a;
    in_turn = 0;
}

/** The disk's next answer, of `n` writes out. */
static int answers(int n, int wait)
{
    if (!wait) {
        return roll(4) == 0 ? (int)roll((uint32_t)n) : -1;
    }
    turn_other();
    return (int)roll((uint32_t)n);
}

/** Whether the pool has room for one more. */
static int room(int n)
{
    (void)n;
    return roll(8) != 0;
}

/** A wait for a buffer, which the other process has. */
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

/** Have the cache write by one of its ways: 0, or the call's -errno. */
static int call(void)
{
    struct bbuf *b;
    uint32_t i;

    switch (roll(8)) {
    case 0:
    case 1:
        return bcache_sync(&disk);
    case 2:
        return bcache_sync_unflushed(&disk);
    case 3:
        return bcache_writeback(&disk, bcache_marks());
    case 4:
        return bcache_sync_owned(&disk, 1 + roll(OWNERS));
    case 5:
        return bcache_sync_block(&disk, roll(BLOCKS));
    case 6:
        return bcache_sync_block_ordered(&disk, roll(BLOCKS));
    default:
        for (i = 0; i < 20; i++) {
            b = bcache_get(&disk, roll(BLOCKS));
            if (b) {
                bcache_release(b);
            }
        }
        return 0;
    }
}

/** A round: some changes and a call that may fail, a few times, and a sync
 * after them that does not and leaves nothing. */
static void a_round(void)
{
    static const uint32_t disks[3] = {0, BLOCK_WRITE_THROUGH, 0};
    uint32_t i, k, kind = roll(3), calls = 1 + roll(3);

    bcache_sync_last(&disk, 0, 0, 0);
    (void)bcache_drop(&disk);
    disk.flags = BLOCK_FAULT_SAFE | disks[kind];
    disk.flush = kind == 2 ? medium_flush : 0;
    keeps = kind != 0;
    disk.max_sectors = 8u << roll(6);
    numbers = now = 0;
    __builtin_memset(want, 0, sizeof(want));
    __builtin_memset(medium, 0, sizeof(medium));
    bcache_set_limit(limits[roll(3)]);
    bcache_sync_last(&disk, is_last, names, 0);
    bcache_sync_owners(&disk, owners);
    blockmax_answers = roll(4) ? answers : 0;
    blockmax_room = roll(2) ? room : 0;
    blockmax_longest = roll(4) == 0 ? 8u << roll(4) : 0;
    while (calls-- > 0) {
        for (i = 0, k = 1 + roll(roll(6) ? 60 : 300); i < k; i++) {
            change();
        }
        fail_in = roll(4) == 0 ? 1 + (int)roll(20) : 0;
        blockmax_flush_rc = roll(12) == 0 ? -EIO : 0;
        (void)call();
        flushes_note();
        check(blockmax_out == 0, "a call returns with a write out");
        fail_in = blockmax_flush_rc = 0;
        disk.flags &= ~(uint32_t)(BLOCK_WRITE_FAILED | BLOCK_WRITES_HALTED);
    }
    if (other) {
        current_proc = &proc_b;
        bcache_release(other);
        other = 0;
        current_proc = &proc_a;
    }
    k = numbers;
    check(bcache_sync(&disk) == 0 && bcache_flush(&disk) == 0, "a sync without a failure");
    flushes_note();
    for (i = 1; i <= k; i++) {
        check(!keeps || changes[i].durable, "a sync leaves a change off the medium");
        check(medium[changes[i].blk] >= i, "a sync leaves a change unwritten");
    }
}

int main(int argc, char **argv)
{
    uint32_t rounds = 1500, seeds = 6;

    proc_a.pid = 9;
    proc_b.pid = 10;
    blockmax_sending = sending;
    if (argc == 4 && argv[1][1] == 'm') {
        seed = (uint32_t)atoi(argv[2]);
        rounds = (uint32_t)atoi(argv[3]);
        seeds = 1;
    }
    while (seeds-- > 0 && fails == 0) {
        state = seed * 7919u + 1u;
        for (round_no = 1; round_no <= rounds && fails == 0; round_no++) {
            a_round();
        }
        seed++;
    }
    if (fails == 0) {
        printf("bcache_order_hosttest: OK\n");
    }
    return fails > 255 ? 255 : fails;
}
