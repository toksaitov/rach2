/*
 * jbd2_commit_hosttest.c: the commit of a journal, rach2/sys/fs/jbd2_commit.c,
 * and its checkpoint, rach2/sys/fs/jbd2_checkpoint.c, over the real handles and
 * the real replay.
 *
 * host-tools: mke2fs e2fsck
 * host-deps: rach2/sys/fs/jbd2_commit.c rach2/sys/fs/jbd2_checkpoint.c
 * host-deps: rach2/sys/fs/jbd2_tx.c rach2/sys/fs/jbd2_revoke.c
 * host-deps: rach2/sys/fs/jbd2_recover.c rach2/sys/fs/crc32c.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/fiber_host.c
 * host-deps: tests/host/compat/fixdir_host.c tests/host/compat/command_host.c
 * host-deps: tools/etude/capture.c tools/etude/posix/exec.c
 * host-deps: tools/etude/posix/keeper.c tools/etude/posix/process.c
 * host-cflags: -I tools/etude/include
 *
 * The volumes are mke2fs's, so that their journals lie in several runs. The
 * rows change the last 64 KiB of one, which nothing uses, through a cache of 16
 * buffers. Its disk keeps what was written since the last flush apart.
 *
 * The judge is a loss of power at each write and each flush. Some part of what
 * waits for a flush reaches the medium, `jbd2_recover` replays the journal
 * there, and on many of the cuts `e2fsck -E journal_only` replays a copy. Both
 * must leave what the last transaction in the log left, and that may not be
 * older than the last one the journal has called committed.
 *
 * The journal's thread and the processes beside it are fibers. One sleeps until
 * its queue is woken, so a wake that is missing leaves everybody asleep, which
 * ends the test. A seed chooses who goes on.
 *
 * Without an argument every row runs. `-r NAME` runs the one of that name, and
 * `-m SEED N` runs N rounds of the random load alone.
 */
#include "../../rach2/sys/fs/jbd2.h"
#include "../../rach2/sys/fs/crc32c.h"
#include "../../rach2/sys/fs/jbd2_commit.h"
#include "../../rach2/sys/klog.h"
#include "../../rach2/sys/lib/kdef.h"
#include "../../rach2/sys/lib/kerrno.h"
#include "../../rach2/sys/proc/process.h"
#include "../../rach2/sys/proc/sched.h"
#include "command_host.h"
#include "fiber_host.h"
#include "fixdir_host.h"

extern int printf(const char *fmt, ...);
extern int fflush(void *f);
extern void _exit(int status);
extern int atoi(const char *s);
extern int strcmp(const char *a, const char *b);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern void *memset(void *s, int c, unsigned long n);
extern void *memcpy(void *to, const void *from, unsigned long n);
extern void *calloc(unsigned long count, unsigned long size);
extern void free(void *p);
extern void *fopen(const char *path, const char *mode);
extern int fseek(void *f, long off, int whence);
extern unsigned long fread(void *buf, unsigned long size, unsigned long n, void *f);
extern unsigned long fwrite(const void *buf, unsigned long size, unsigned long n, void *f);
extern int fclose(void *f);

extern long kheap_host_blocks;
extern unsigned long kheap_host_largest;
extern long kheap_host_pages_left;
extern int host_spin_held;

static int fails;
static const char *row = "";

/** End a test that cannot go on. Not by `exit`: it is called on the stack of a
 * fiber too, on which the leak checker's own end hangs. */
static void stop(void)
{
    fflush(NULL);
    _exit(1);
}

/* Count and print a failed check of the row, in the words of a printf. */
#define CHECK(cond, ...)                           \
    do {                                           \
        if (!(cond)) {                             \
            printf("  FAIL: %s: ", row);           \
            printf(__VA_ARGS__);                   \
            printf(" (line %d)\n", (int)__LINE__); \
            fflush(NULL);                          \
            if (++fails > 20) {                    \
                stop();                            \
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

/** The number of `n` bytes at `p`, the highest first. */
static uint64_t big(const uint8_t *p, int n)
{
    uint64_t v = 0;

    while (n-- > 0) {
        v = v << 8 | *p++;
    }
    return v;
}

/** Store `v` at `p` in 4 bytes, the highest first. */
static void big_put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/** The number of `n` bytes at `p`, the lowest first. */
static uint64_t little(const uint8_t *p, int n)
{
    uint64_t v = 0;

    while (n-- > 0) {
        v = v << 8 | p[n];
    }
    return v;
}

/** `n` bytes of zeros; without them the program ends. */
static void *memory(unsigned long n)
{
    void *p = calloc(1, n);

    if (!p) {
        printf("  FAIL: no memory\n");
        stop();
    }
    return p;
}

struct vol;
static struct vol *V;                       /* the volume a row is about */
static struct jbd2 *journal(struct vol *v); /* its journal, or NULL */

/* ---- the processes ---- */

/* The fibers: a journal's thread each in the first, others in the rest, and the
 * row's own process, which is none of them. */
#define THREADS  8
#define FIRST    THREADS
#define ROW      FIBERS
#define TICKS_5S 500u /* a tick is a hundredth of a second here */

struct percpu cpu_table[NR_CPUS];
static process_t procs[FIBERS + 1];

/* What a process sleeps on, or NULL while it may go on. */
static struct {
    wait_queue_t *on;
    int woken;
} sleeps[FIBERS + 1];

static uint64_t now = 1000;
static uint32_t jumps;      /* the times everybody slept, and one for so
                             * long */
static int threads_run = 1; /* the kernel's threads run (`work_threads_run`) */
static int scheduler = 1;
static int closing;    /* the row's process closes a journal */
static int faults;     /* the row has the disk or a caller fail, so errors are
                        * logged */
static uint32_t rooms; /* the sleeps for a checkpoint */

/* A queue: the fiber of its number runs its work. */
struct workq {
    struct work *work;
};
static struct workq queues[THREADS];

/** The process that runs now. */
static int self(void)
{
    return fiber_running() < 0 ? ROW : fiber_running();
}

/** Let a fiber that may go on do so until it waits or yields: 0 when all of
 * them sleep and no time wakes one. */
static int step(void)
{
    int ready[FIBERS], n = 0, i;
    uint64_t soonest = 0;

    CHECK(host_spin_held == 0, "a sleep under a spinlock");
    now += roll(3) == 0;
    for (i = 0; i < FIBERS; i++) {
        if (!fiber_live(i)) {
            continue;
        }
        if (sleeps[i].on && !sleeps[i].woken && procs[i].wakeup_tick != 0 &&
            procs[i].wakeup_tick <= now) {
            sleeps[i].woken = 1;
        }
        if (!sleeps[i].on || sleeps[i].woken) {
            ready[n++] = i;
        } else if (procs[i].wakeup_tick != 0 && (soonest == 0 || procs[i].wakeup_tick < soonest)) {
            soonest = procs[i].wakeup_tick;
        }
    }
    if (n == 0 && soonest != 0) {
        now = soonest;
        return ++jumps < 100000; /* a thread that wakes for nothing is no help */
    }
    if (n == 0) {
        return 0;
    }
    i = ready[roll((uint32_t)n)];
    cpu_table[0].current = &procs[i];
    (void)fiber_resume(i);
    cpu_table[0].current = &procs[ROW];
    return 1;
}

/** Give the others a turn. */
static void yield(void)
{
    CHECK(host_spin_held == 0, "a turn for others under a spinlock");
    if (fiber_running() >= 0) {
        fiber_yield();
    } else if (scheduler) {
        (void)step();
    }
}

/** Sleep on `wq` until `cond(arg)`, which is looked at again only once the
 * queue was woken, or the process's time has come. */
static void sleep_until(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    int me = self();
    uint32_t steps = 0;

    while (!cond(arg)) {
        sleeps[me].on = wq;
        sleeps[me].woken = 0;
        while (!sleeps[me].woken) {
            if (me != ROW) {
                fiber_yield();
            } else if (!step() || ++steps > 1000000) {
                printf("  FAIL: %s: %s\n", row,
                       steps > 1000000 ? "no end of a wait" : "everybody sleeps");
                stop();
            }
        }
        sleeps[me].on = 0;
    }
}

/** Run fibers until all but the journals' threads have returned. */
static void run_all(void)
{
    int i, live = 1;

    while (live) {
        for (live = 0, i = FIRST; i < FIBERS; i++) {
            live |= fiber_live(i);
        }
        if (live && !step()) {
            printf("  FAIL: %s: everybody sleeps\n", row);
            stop();
        }
    }
}

/** Start a process that runs `fn`. */
static void process(void (*fn)(void))
{
    int i = FIRST;

    while (fiber_live(i)) {
        i++;
    }
    memset(&sleeps[i], 0, sizeof(sleeps[i]));
    procs[i].in_syscall = 1;
    cpu_table[0].current = &procs[i];
    (void)fiber_start(i, fn);
    cpu_table[0].current = &procs[ROW];
}

int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    rooms += V && journal(V) && wq == &journal(V)->room_wq && journal(V)->asked_room != 0;
    sleep_until(wq, cond, arg);
    return 0;
}

int wq_wait_event_idle(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    CHECK(current_proc->in_syscall == 0, "a thread without work inside a call");
    sleep_until(wq, cond, arg);
    return 0;
}

void wait_queue_init(wait_queue_t *wq)
{
    memset(wq, 0, sizeof(*wq));
}

int wq_active(const wait_queue_t *wq)
{
    (void)wq;
    return 1;
}

/** Wake those who sleep on `wq`. */
static void wake(const wait_queue_t *wq)
{
    int i;

    for (i = 0; i <= FIBERS; i++) {
        sleeps[i].woken |= sleeps[i].on == wq;
    }
}

void wq_wake_all_deferred(wait_queue_t *wq, uint64_t *cpus)
{
    (void)cpus;
    wake(wq);
}

void sched_kick_cpus(uint64_t cpus)
{
    (void)cpus;
}

void sched_service_point(void)
{
    yield();
}

int sched_is_enabled(void)
{
    return scheduler;
}

uint64_t tick_count(void)
{
    return now;
}

uint64_t tick_centisecs(uint32_t hundredths)
{
    return hundredths;
}

/* The clock is set back now and then. */
void rtc_realtime(int64_t *seconds, int64_t *nanoseconds)
{
    *seconds = 0x123456789 + (int64_t)(now / 100) - (roll(4) == 0 ? 50 : 0);
    *nanoseconds = 999999999;
}

void klog(int level, const char *subsystem, const char *format, ...)
{
    CHECK(faults || level > KLOG_ERR, "an error logged: %s: %s", subsystem, format);
}

void work_init_key(struct work *work, void (*fn)(struct work *work), const char *name,
                   const struct lockdep_key *key)
{
    (void)name;
    (void)key;
    memset(work, 0, sizeof(*work));
    work->fn = fn;
}

struct workq *workq_create(const char *name, unsigned int flags)
{
    static int made;

    CHECK(strcmp(name, "jbd2") == 0 && flags == WORKQ_ORDERED && made < THREADS, "a queue %s",
          name);
    return kheap_host_largest ? NULL : &queues[made++];
}

int work_threads_run(void)
{
    return threads_run;
}

/** The thread of a queue, which has a work. */
static void thread(void)
{
    struct workq *q = &queues[fiber_running()];

    q->work->fn(q->work);
    CHECK(current_proc->file_locks == 0, "a journal's thread ends with a lock");
    q->work = 0;
}

/** Start the threads of the queues that have a work. */
static void threads_start(void)
{
    int i;

    threads_run = 1;
    for (i = 0; i < THREADS; i++) {
        if (queues[i].work && !fiber_live(i)) {
            memset(&sleeps[i], 0, sizeof(sleeps[i]));
            memset(&procs[i], 0, sizeof(procs[i]));
            cpu_table[0].current = &procs[i];
            (void)fiber_start(i, thread);
            cpu_table[0].current = &procs[ROW];
        }
    }
}

int work_queue(struct workq *queue, struct work *work)
{
    CHECK(!queue->work, "a queue with two journals");
    queue->work = work;
    if (threads_run) {
        threads_start();
    }
    return 1;
}

int work_cancel_wait(struct work *work)
{
    int i, waited = 0;

    for (i = 0; i < THREADS; i++) {
        if (queues[i].work == work && !fiber_live(i)) {
            queues[i].work = 0;
            waited = 1;
        }
        while (scheduler && queues[i].work == work) {
            if (!step()) {
                printf("  FAIL: %s: a journal's thread does not end\n", row);
                stop();
            }
        }
    }
    return waited;
}

/* ---- a volume ---- */

#define SECTOR  512u
#define BUFFERS 16u
#define REGION  (BUFFERS * BCACHE_BLOCK_BYTES) /* what the rows change */
#define BLOCKS  (REGION / 1024u)               /* the most blocks it has */
#define TIDS    256u
#define RUNS    4u /* the extents an inode has room for */

/* What a block of the region is for. */
enum use { FREE, META, DATA };

struct content {
    enum use use[BLOCKS];
    uint8_t bytes[REGION];
};

/* The flushes, by what they follow. */
enum flush { FLUSH_NONE, FLUSH_LOG, FLUSH_COMMIT, FLUSH_PLACES, FLUSH_TAIL };

struct vol {
    block_device_t dev; /* first, so that a device is its volume */
    struct jbd2 *j;
    struct jbd2_log log;
    uint32_t size;     /* of a block */
    uint32_t sectors;  /* of the volume */
    uint32_t region;   /* the region's first sector on the disk */
    uint64_t first;    /* and its first block, as the journal has it */
    struct vol *under; /* the volume with the file this one is in, or NULL */

    /* The disk. `medium` is what a cut leaves for certain, `bytes` what a read
     * sees, `waits` the request that wrote a sector since the last flush. */
    uint8_t *bytes, *medium;
    uint32_t *waits, *waiting, nwaiting;
    uint32_t requests;
    uint32_t events;
    uint32_t fail_at;  /* the event that fails, from 1, or 0 */
    int fail_on;       /* and all after it */
    uint32_t abort_at; /* the event at whose end another process aborts, or 0 */
    uint32_t notes;    /* the writes of the superblock after an abort */
    uint32_t last;     /* what the log got last: JBD2_COMMIT, JBD2_SUPER_V2,
                        * 0 */
    enum flush lies;   /* the flush that puts nothing out */
    uint64_t seconds;  /* the last commit's time */

    /* The cache. */
    struct bbuf bufs[BUFFERS];
    uint8_t memory[BUFFERS][BCACHE_BLOCK_BYTES];
    uint32_t dirt[BUFFERS]; /* the dirty sectors of each */
    int cached[BUFFERS];
    wait_queue_t held; /* who waits for a buffer */
    uint64_t marks;
    int halted;
    void (*wrote)(void *arg, struct bbuf *b, uint32_t sectors, uint64_t version, int rc);
    void *arg;

    /* What the calls of the file system have left there. */
    struct content *live, *truth; /* now, and after transaction tid % TIDS */
    uint32_t live_tid;            /* the last that changed `live` */
    uint32_t free_tid[BLOCKS];    /* the transaction that freed a block */
    int busy[BLOCKS];             /* a process is about to change it */
    uint32_t committed;
    int aborted;
    int judged;        /* the power is lost at its events */
    uint32_t cut_from; /* from this one on */
};

static struct content truths[2][TIDS]; /* `truth` of two volumes at once */

/* How often the power is lost. */
static uint32_t cut_every = 1; /* one event of so many */
static uint32_t cut_modes = 1; /* each in so many ways */
static uint32_t check_every;   /* and e2fsck replays one cut of so many, 0
                                * none */
static uint32_t cuts, checks, commits;
static int expecting;  /* the row wants the judge to find something */
static uint32_t found; /* which it has so often */

/* A fault the judge has found, in the words of a printf. */
#define FAULT(cond, ...)              \
    do {                              \
        if (!(cond) && expecting) {   \
            found++;                  \
        } else {                      \
            CHECK(cond, __VA_ARGS__); \
        }                             \
    } while (0)

/** The journal of `v`, or NULL. */
static struct jbd2 *journal(struct vol *v)
{
    return v->j;
}

/** The volume on `dev`. */
static struct vol *vol_of(const block_device_t *dev)
{
    return (struct vol *)(void *)(uintptr_t)dev;
}

/** The blocks of the region. */
static uint32_t region_blocks(const struct vol *v)
{
    return REGION / v->size;
}

/** The sector on the disk of block `blk` as the journal has it. */
static uint32_t sector_of(const struct vol *v, uint64_t blk)
{
    return blk >= v->first && blk - v->first < region_blocks(v)
               ? v->region + (uint32_t)(blk - v->first) * (v->size / SECTOR)
               : (uint32_t)blk * (v->size / SECTOR);
}

/* ---- the loss of power ---- */

/* The sectors a cut and the replay after it have changed on the medium. */
static struct {
    uint32_t sector;
    uint8_t was[SECTOR];
} undo[16384];
static uint32_t undone;

/** Store a sector on the medium until `medium_back`. */
static void medium_put(struct vol *v, uint32_t sector, const uint8_t *from)
{
    CHECK(undone < sizeof(undo) / sizeof(undo[0]), "a cut that changes too much");
    undo[undone].sector = sector;
    memcpy(undo[undone++].was, v->medium + sector * SECTOR, SECTOR);
    memcpy(v->medium + sector * SECTOR, from, SECTOR);
}

/** Take back what `medium_put` stored. */
static void medium_back(struct vol *v)
{
    while (undone > 0) {
        undone--;
        memcpy(v->medium + undo[undone].sector * SECTOR, undo[undone].was, SECTOR);
    }
}

/** Read the medium, as struct jbd2_volume asks. */
static int replay_read(void *arg, uint64_t blk, uint32_t count, uint8_t *to)
{
    const struct vol *v = arg;

    memcpy(to, v->medium + (uint64_t)sector_of(v, blk) * SECTOR, (uint64_t)count * v->size);
    return 0;
}

/** Write a block there. */
static int replay_write(void *arg, uint64_t blk, const uint8_t *from)
{
    struct vol *v = arg;
    uint32_t at = sector_of(v, blk), i;
    uint64_t super;

    (void)jbd2_log_block(&v->log, 0, &super);
    FAULT(at >= v->region || blk == super, "a replay writes block %llu", blk);
    for (i = 0; i < v->size / SECTOR; i++) {
        medium_put(v, at + i, from + i * SECTOR);
    }
    return 0;
}

/** Flush it, which has nothing to do. */
static int replay_flush(void *arg)
{
    (void)arg;
    return 0;
}

/** Whether each block in use holds on `image` what `c` has. */
static int region_is(const struct vol *v, const uint8_t *image, const struct content *c,
                     uint32_t *blk)
{
    const uint8_t *at = image + (uint64_t)v->region * SECTOR;

    for (*blk = 0; *blk < region_blocks(v); ++*blk) {
        if (c->use[*blk] != FREE &&
            memcmp(at + *blk * v->size, c->bytes + *blk * v->size, v->size) != 0) {
            return 0;
        }
    }
    return 1;
}

/** What transaction `tid` left. */
static const struct content *truth_of(const struct vol *v, uint32_t tid)
{
    return tid == v->live_tid ? v->live : &v->truth[tid % TIDS];
}

/** Read `n` bytes of the file at `path` from `at` on, or write them. */
static void file_move(const char *path, int write, uint8_t *bytes, unsigned long at,
                      unsigned long n)
{
    void *f = fopen(path, write ? "wb" : "rb");

    if (!f || fseek(f, (long)at, 0) != 0 ||
        (write ? fwrite(bytes, 1, n, f) : fread(bytes, 1, n, f)) != n || fclose(f) != 0) {
        printf("  FAIL: %s cannot be moved\n", path);
        stop();
    }
}

/** Have e2fsck replay the journal of the image it was given, and compare the
 * region with ours, which is on the medium. */
static void check_judge(const struct vol *v)
{
    static uint8_t theirs[REGION];
    const char *path = fix_path("cut.img");
    const char *argv[] = {host_tool_path("e2fsck"), "-y", "-E", "journal_only", path, NULL};
    int rc = host_command(argv, fix_path("e2fsck.out"), fix_path("e2fsck.err"), NULL, 0);

    checks++;
    FAULT(rc == 0 || rc == 1, "e2fsck ends with %d", rc);
    file_move(path, 0, theirs, (unsigned long)v->region * SECTOR, REGION);
    FAULT(memcmp(theirs, v->medium + (uint64_t)v->region * SECTOR, REGION) == 0,
          "e2fsck's replay leaves another volume");
}

/**
 * Lose the power: of the sectors that wait for a flush some reach the medium,
 * by `mode` none, those of the last request, a throw for each request, one for
 * each sector, or all. Then judge what a replay makes of it.
 */
static void cut(struct vol *v, uint32_t mode)
{
    struct jbd2_recovery out;
    struct jbd2_volume vol;
    uint32_t i, s, blk, end, salt = roll(1u << 30) | 1u;
    int rc, go, check = check_every != 0 && roll(check_every) == 0;

    cuts++;
    for (i = 0; i < v->nwaiting; i++) {
        s = v->waiting[i];
        go = mode == 0   ? 0
             : mode == 1 ? v->waits[s] == v->requests
             : mode == 2 ? (int)((v->waits[s] * salt) >> 7 & 1u)
             : mode == 3 ? (int)roll(2)
                         : 1;
        if (go) {
            medium_put(v, s, v->bytes + (uint64_t)s * SECTOR);
        }
    }
    if (check) {
        file_move(fix_path("cut.img"), 1, v->medium, 0, (unsigned long)v->sectors * SECTOR);
    }
    vol.arg = v;
    vol.read = replay_read;
    vol.write = replay_write;
    vol.flush = replay_flush;
    vol.first = v->size == 1024;
    vol.blocks = v->dev.sector_count / (v->size / SECTOR);
    vol.block_size = v->size;
    vol.pages = 1024;
    rc = jbd2_recover(&vol, &v->log, JBD2_REPLAY, &out);
    end = out.sequence - 2; /* one ID is passed over, which the log may hold */
    FAULT(rc == 0, "a cut leaves a journal that is refused: %d, %s", rc, out.why);
    if (rc == 0) {
        FAULT(!jbd2_tid_before(end, v->committed) && !jbd2_tid_before(v->live_tid, end),
              "a cut leaves transaction %u, with %u committed and %u begun", end, v->committed,
              v->live_tid);
        FAULT(region_is(v, v->medium, truth_of(v, end), &blk),
              "a cut after transaction %u leaves other bytes in block %u", end, blk);
        if (check) {
            check_judge(v);
        }
    }
    medium_back(v);
}

/** An event has passed: lose the power as often as the row wants. */
static void event_over(struct vol *v)
{
    uint32_t i;

    if (v->events == v->abort_at && !v->j->error) {
        jbd2_abort(v->j, -EIO);
    }
    if (!v->judged || v->events < v->cut_from || roll(cut_every) != 0) {
        return;
    }
    for (i = 0; i < cut_modes; i++) {
        cut(v, cut_modes >= 5 ? i : roll(5));
    }
}

/* ---- the disk ---- */

/** Whether the event that begins now fails. */
static int event_fails(struct vol *v)
{
    v->events++;
    return v->fail_at != 0 && (v->events == v->fail_at || (v->fail_on && v->events > v->fail_at));
}

/** One sector reaches the disk's cache. An older one there may have gone on to
 * the medium before. */
static void sector_put(struct vol *v, uint32_t s, const uint8_t *from)
{
    if (v->waits[s] == 0) {
        v->waiting[v->nwaiting++] = s;
    } else if (roll(2)) {
        memcpy(v->medium + (uint64_t)s * SECTOR, v->bytes + (uint64_t)s * SECTOR, SECTOR);
    }
    v->waits[s] = v->requests;
    memcpy(v->bytes + (uint64_t)s * SECTOR, from, SECTOR);
}

static int start(struct vol *v, struct jbd2_handle *h, uint32_t blocks, uint32_t revokes);
static int change(struct vol *v, struct jbd2_handle *h, uint32_t blk, int fresh);

/** A write to a volume in a file changes that file's volume: its size, or where
 * a block lies. */
static int under_write(struct vol *under)
{
    struct jbd2_handle h;
    int rc = start(under, &h, 1, 0);

    if (rc == 0) {
        rc = change(under, &h, roll(4), 0);
        jbd2_stop(&h);
    }
    return rc;
}

/* The process whose write ends only once the row's own waits for a buffer, or
 * -1. */
static int slow = -1;

/** Write the sectors of `mask`, a bit each, from sector `s` on, or all `n`. */
static int disk_write(struct vol *v, uint32_t s, uint32_t n, uint32_t mask, const uint8_t *from)
{
    int failed = event_fails(v);
    uint32_t i;

    CHECK(current_proc->in_syscall, "a write by a thread that is in no call");
    CHECK(s + n <= v->sectors, "a write of %u at %u", n, s);
    v->requests++;
    for (i = 0; i < n; i++) {
        if ((n > 32 || (mask >> i & 1u)) && !(failed && roll(2))) {
            sector_put(v, s + i, from + i * SECTOR);
        }
    }
    event_over(v);
    yield();
    while (self() == slow && sleeps[ROW].on != &v->held) {
        yield();
    }
    if (v->under && !failed) {
        return under_write(v->under);
    }
    return failed ? -EIO : 0;
}

int block_request(block_device_t *dev, int write, uint64_t lba, uint32_t n, void *buf)
{
    const struct vol *v = vol_of(dev);

    CHECK(!write && lba + n <= v->sectors, "a request past the cache");
    memcpy(buf, v->bytes + lba * SECTOR, n * SECTOR);
    return 0;
}

/* The log is written past the cache. */
int block_request_flags(block_device_t *dev, int write, uint64_t lba, uint32_t n, void *buf,
                        uint32_t flags)
{
    struct vol *v = vol_of(dev);
    uint32_t per = v->size / SECTOR, i;
    const uint8_t *p = buf;
    uint64_t super, sec;

    CHECK(write && flags == BLOCK_REQ_NOFLUSH && lba % per == 0 && n % per == 0 && n > 0,
          "a request of %u at %llu", n, lba);
    for (i = 0; i < n / per; i++) {
        CHECK(jbd2_log_holds(&v->log, lba / per + i), "block %llu is not the log's", lba / per + i);
    }
    for (i = 0; i < n / per; i++) {
        /* A copied block that begins as a record does is escaped. */
        CHECK(big(p + i * v->size, 4) != JBD2_MAGIC || big(p + 4, 4) == JBD2_SUPER_V2 ||
                  (v->j->committing && big(p + i * v->size + 8, 4) == v->j->committing->tid),
              "a block in the log that passes for a record");
    }
    (void)jbd2_log_block(&v->log, 0, &super);
    v->last = lba == super * per ? JBD2_SUPER_V2 : 0;
    CHECK(!v->j->error || (v->last != 0 && v->notes++ == 0),
          "a write to the log after an abort, or its error noted twice");
    CHECK(v->last == 0 || (n == per && big(p, 4) == JBD2_MAGIC && big(p + 4, 4) == JBD2_SUPER_V2),
          "no superblock in the superblock's place");
    if (big(p, 4) == JBD2_MAGIC && big(p + 4, 4) == JBD2_COMMIT) {
        v->last = JBD2_COMMIT;
        sec = big(p + JBD2_C_SEC, 8);
        CHECK(n == per && sec >= v->seconds && big(p + JBD2_C_SEC + 8, 4) < 1000000000,
              "a commit block's time falls");
        v->seconds = sec;
    }
    return disk_write(v, (uint32_t)lba, n, 0xffffffffu, buf);
}

/* The flush of the disk itself, which no halt of the cache's writes stops. */
int block_flush(block_device_t *dev)
{
    struct vol *v = vol_of(dev);
    enum flush kind = v->j->committing ? (v->last == JBD2_COMMIT ? FLUSH_COMMIT : FLUSH_LOG)
                                       : (v->last == JBD2_SUPER_V2 ? FLUSH_TAIL : FLUSH_PLACES);
    int rc = event_fails(v) ? -EIO : 0;
    uint32_t i, s;

    CHECK(current_proc->in_syscall, "a flush by a thread that is in no call");
    if (rc == 0 && kind != v->lies) {
        for (i = 0; i < v->nwaiting; i++) {
            s = v->waiting[i];
            memcpy(v->medium + (uint64_t)s * SECTOR, v->bytes + (uint64_t)s * SECTOR, SECTOR);
            v->waits[s] = 0;
        }
        v->nwaiting = 0;
    }
    v->last = 0;
    event_over(v);
    yield();
    return rc == 0 && v->under ? jbd2_sync(v->under->j) : rc;
}

int bcache_flush(block_device_t *dev)
{
    return vol_of(dev)->halted ? -EIO : block_flush(dev);
}

/* ---- the cache ---- */

/** The buffer of block `blk` of the device, which is one of the region's. */
static uint32_t buffer_at(const struct vol *v, uint64_t blk)
{
    return (uint32_t)(blk - v->first / (BCACHE_BLOCK_BYTES / v->size));
}

/** The buffer of block `blk` of the region, and its place there in `*at`. */
static uint32_t buffer_of(const struct vol *v, uint32_t blk, uint32_t *at)
{
    uint32_t per = BCACHE_BLOCK_BYTES / v->size;

    *at = blk % per * v->size;
    return blk / per;
}

/** The sectors of a range, a bit each. */
static uint32_t sectors(uint32_t at, uint32_t len)
{
    CHECK(at % SECTOR == 0 && len % SECTOR == 0 && at + len <= BCACHE_BLOCK_BYTES,
          "a range of %u at %u, not of whole sectors", len, at);
    return ((1u << (len / SECTOR)) - 1u) << (at / SECTOR);
}

int bcache_cached(block_device_t *dev, uint64_t blk)
{
    const struct vol *v = vol_of(dev);

    return buffer_at(v, blk) < BUFFERS && v->cached[buffer_at(v, blk)];
}

/** Whether nobody holds the buffer. */
static int buffer_free(void *b)
{
    return ((const struct bbuf *)b)->holder == -1;
}

struct bbuf *bcache_get(block_device_t *dev, uint64_t blk)
{
    struct vol *v = vol_of(dev);
    uint32_t n = buffer_at(v, blk);
    struct bbuf *b = &v->bufs[n];

    CHECK(n < BUFFERS, "a get of buffer %llu", blk);
    CHECK((self() >= FIRST && !closing) || current_proc->file_locks > 0,
          "a commit that may write back a volume in a file of this one");
    CHECK(b->holder != self(), "a buffer taken twice");
    sleep_until(&v->held, buffer_free, b);
    if (!v->cached[n]) {
        memcpy(v->memory[n], v->bytes + (uint64_t)v->region * SECTOR + n * BCACHE_BLOCK_BYTES,
               BCACHE_BLOCK_BYTES);
        v->cached[n] = 1;
    }
    b->holder = self();
    return b;
}

void bcache_release(struct bbuf *b)
{
    CHECK(b->holder == self(), "a release of a buffer held by %d", b->holder);
    b->holder = -1;
    wake(&vol_of(b->dev)->held);
}

/** Write to its place what the held buffer `b` may write, and tell the
 * journal: 0 or the disk's error. */
static int buffer_write(struct vol *v, struct bbuf *b)
{
    uint32_t n = (uint32_t)(b - v->bufs), go = v->dirt[n] & ~b->kept;
    uint64_t version = v->marks;
    int rc;

    rc = disk_write(v, v->region + n * (BCACHE_BLOCK_BYTES / SECTOR), BCACHE_BLOCK_BYTES / SECTOR,
                    go, v->memory[n]);
    if (rc == 0) {
        v->dirt[n] &= ~go;
    }
    if (v->wrote) {
        v->wrote(v->arg, b, go, version, rc);
    }
    return rc;
}

int bcache_write_unflushed(struct bbuf *b)
{
    struct vol *v = vol_of(b->dev);
    uint32_t n = (uint32_t)(b - v->bufs), go = v->dirt[n] & ~b->kept;

    CHECK(b->holder == self(), "a write of a buffer without it");
    if (go == 0 || v->halted) {
        return v->halted ? -EIO : v->dirt[n] ? -EBUSY : 0;
    }
    CHECK(!v->j->error, "a write in place after an abort");
    return buffer_write(v, b);
}

/* The cache has several writes on the disk at once, which end in any order: a
 * window of the list is written from a random place in it on, and when one of
 * them fails, the rest of the window ends all the same. */
int bcache_write_blocks(block_device_t *dev, const uint64_t *blk, uint32_t n)
{
    static uint32_t order = 1; /* of its own, so that the cuts stay where they are */
    struct vol *v = vol_of(dev);
    uint32_t i, k, most, from;
    int rc = 0;

    CHECK(!v->j->error, "a list written in place after an abort");
    for (i = 1; i < n; i++) {
        CHECK(blk[i - 1] < blk[i], "a list whose numbers do not rise");
    }
    for (i = 0; i < n && rc == 0; i += most) {
        order = order * 1664525u + 1013904223u;
        most = 1 + (order >> 8) % 6;
        most = most < n - i ? most : n - i;
        from = (order >> 16) % most;
        for (k = 0; k < most; k++) {
            uint64_t at = blk[i + (from + k) % most];
            struct bbuf *b;
            int failed = 0;

            if (!bcache_cached(dev, at)) {
                continue;
            }
            b = bcache_get(dev, at);
            if (v->dirt[buffer_at(v, at)] & ~b->kept) {
                failed = buffer_write(v, b);
            }
            bcache_release(b);
            rc = rc != 0 ? rc : failed;
        }
    }
    return rc;
}

void bcache_journal_hold(struct bbuf *b, uint32_t at, uint32_t len)
{
    struct vol *v = vol_of(b->dev);

    CHECK(b->holder == self(), "a hold of sectors without the buffer");
    b->kept |= sectors(at, len);
    v->dirt[b - v->bufs] |= sectors(at, len);
    v->marks++;
}

uint64_t bcache_journal_let(struct bbuf *b, uint32_t at, uint32_t len)
{
    struct vol *v = vol_of(b->dev);

    CHECK(b->holder == self(), "sectors let go without the buffer");
    b->kept &= ~sectors(at, len);
    v->dirt[b - v->bufs] |= sectors(at, len);
    return ++v->marks;
}

void bcache_journal_drop(struct bbuf *b, uint32_t at, uint32_t len)
{
    CHECK(b->holder == self(), "a drop of sectors without the buffer");
    b->kept &= ~sectors(at, len);
    vol_of(b->dev)->dirt[b - vol_of(b->dev)->bufs] &= ~sectors(at, len);
}

static int no_journal; /* the device has one */

int bcache_journal(block_device_t *dev,
                   void (*wrote)(void *arg, struct bbuf *b, uint32_t sectors, uint64_t version,
                                 int rc),
                   void *arg)
{
    struct vol *v = vol_of(dev);
    uint32_t i;

    for (i = 0; i < BUFFERS && !wrote; i++) {
        CHECK(!v->bufs[i].journal && v->bufs[i].kept == 0,
              "buffer %u has a record, or sectors kept, without a journal", i);
    }
    if (no_journal) {
        return -EBUSY;
    }
    v->wrote = wrote;
    v->arg = arg;
    return 0;
}

void bcache_halt_writes(block_device_t *dev)
{
    vol_of(dev)->halted = 1;
}

static uint32_t share = 1000; /* the buffers a journal may keep */

uint32_t bcache_journal_share(void)
{
    return share;
}

/** The cache's count of marks, another at each look. */
uint64_t bcache_marks(void)
{
    static uint64_t marks;

    return ++marks;
}

/* ---- what the journal asks of the file system ---- */

/** The data of file `file`, which is block `file` of the region. */
static int ops_data(void *arg, uint64_t file, uint64_t first, uint64_t last, uint64_t upto)
{
    struct vol *v = arg;
    uint32_t at, n = buffer_of(v, (uint32_t)file, &at);
    struct bbuf *b;
    int rc;

    CHECK(first == 0 && last == v->size - 1, "a range that no file asked for");
    CHECK(upto != 0 && upto == v->j->committing->closed_at, "data up to another mark");
    b = bcache_get(&v->dev, v->first / (BCACHE_BLOCK_BYTES / v->size) + n);
    rc = bcache_write_unflushed(b);
    bcache_release(b);
    return rc == -EBUSY ? 0 : rc;
}

static int refuses; /* why the file system of the row refuses changes, or 0 */

/** Whether it does. */
static int ops_stopped(void *arg)
{
    (void)arg;
    return refuses;
}

/** Transaction `tid` is said to be on the medium. */
static void ops_committed(void *arg, uint32_t tid)
{
    struct vol *v = arg;

    CHECK(tid == v->committed + 1, "transaction %u committed after %u", tid, v->committed);
    CHECK(v->j->done_tid == tid - 1, "a waiter woken before the blocks are free");
    v->committed = tid;
    commits++;
    event_over(v);
}

/** The journal is aborted. */
static void ops_aborted(void *arg, int error)
{
    struct vol *v = arg;

    CHECK(!v->aborted && error < 0 && v->j->error == error, "aborted with %d", error);
    v->aborted = error;
}

static const struct jbd2_ops ops = {ops_data, ops_stopped, ops_committed, ops_aborted, 0};

/* ---- its volumes ---- */

/* The kinds of journal. */
static const struct format {
    const char *name;
    uint32_t size;        /* of a block */
    const char *features; /* of the volume, for mke2fs */
    int version;
    uint32_t compat, incompat; /* the journal's features before the mount */
    int sums;                  /* the volume has checksums */
    uint32_t high;             /* the high half of the numbers of the region's
                                * blocks */
} formats[] = {
    {"4 KiB", 4096, "^metadata_csum,^64bit", 2, 0, 0, 0, 0},
    {"1 KiB, version 1", 1024, "^metadata_csum,^64bit", 1, 0, 0, 0, 0},
    {"1 KiB, checksum 1", 1024, "^metadata_csum,^64bit", 2, JBD2_COMPAT_CHECKSUM, 0, 0, 0},
    {"2 KiB, checksum 1, 64 bits", 2048, "^metadata_csum,64bit", 2, JBD2_COMPAT_CHECKSUM,
     JBD2_INCOMPAT_64BIT, 0, 0},
    {"1 KiB, checksum 2", 1024, "metadata_csum,^64bit", 2, 0, JBD2_INCOMPAT_CSUM_V2, 0, 0},
    {"2 KiB, checksum 2, 64 bits", 2048, "metadata_csum,64bit", 2, 0,
     JBD2_INCOMPAT_CSUM_V2 | JBD2_INCOMPAT_64BIT, 0, 0},
    {"1 KiB, checksum 3", 1024, "metadata_csum,^64bit", 2, 0, 0, 1, 0},
    {"4 KiB, checksum 3, 64 bits", 4096, "metadata_csum,64bit", 2, 0, JBD2_INCOMPAT_64BIT, 1, 0},
    {"4 KiB, blocks past 2^32", 4096, "metadata_csum,64bit", 2, 0, 0, 1, 7},
};
#define FORMATS       (sizeof(formats) / sizeof(formats[0]))
#define VOLUME_BLOCKS 3072u

static uint32_t first_tid = 7; /* of the next journal `mount` makes */

/** The volume that mke2fs makes for `f`, with needs_recovery set. */
static const uint8_t *image_of(const struct format *f)
{
    static uint8_t *images[FORMATS];
    const char *path = fix_path("made.img");
    char block[8], text[8], journal[16];
    const char *argv[] = {host_tool_path("mke2fs"),
                          "-q",
                          "-F",
                          "-t",
                          "ext4",
                          "-b",
                          block,
                          "-O",
                          f->features,
                          "-J",
                          journal,
                          "-E",
                          "lazy_itable_init=0,lazy_journal_init=0",
                          path,
                          text,
                          NULL};
    uint8_t *image = images[f - formats];
    uint32_t sum, i;

    if (image) {
        return image;
    }
    fix_format(block, sizeof(block), "%u", f->size);
    fix_format(text, sizeof(text), "%u", VOLUME_BLOCKS);
    fix_format(journal, sizeof(journal), "size=%u", f->size / 1024);
    CHECK(host_command(argv, fix_path("mke2fs.out"), fix_path("mke2fs.err"), NULL, 0) == 0,
          "%s: mke2fs", f->name);
    image = images[f - formats] = memory(VOLUME_BLOCKS * f->size);
    file_move(path, 0, image, 0, VOLUME_BLOCKS * f->size);
    image[1024 + 96] |= 4;
    if (little(image + 1024 + 100, 4) & 0x400) {
        sum = crc32c(~0u, image + 1024, 1020);
        for (i = 0; i < 4; i++) {
            image[1024 + 1020 + i] = (uint8_t)(sum >> 8 * i);
        }
    }
    return image;
}

/** Find a run of the journal in the inode at `arg`, as struct jbd2_inode
 * asks. */
static int inode_map(void *arg, uint32_t block, uint64_t *phys, uint32_t *count)
{
    const uint8_t *e = (const uint8_t *)arg + 40;
    uint32_t n = (uint32_t)little(e + 2, 2), from, len;

    CHECK(little(e, 2) == 0xf30a && little(e + 6, 2) == 0 && n <= RUNS, "the journal's extents");
    for (e += 12; n > 0; n--, e += 12) {
        from = (uint32_t)little(e, 4);
        len = (uint32_t)little(e + 4, 2);
        if (block >= from && block - from < len) {
            *phys = little(e + 8, 4) + (block - from);
            *count = *count < len - (block - from) ? *count : len - (block - from);
            return 0;
        }
    }
    return JBD2_MAP_HOLE;
}

/** Open the log of `v`, whose journal is inode 8 of the first table. */
static void log_open(struct vol *v, const uint8_t *image)
{
    const uint8_t *group = image + (v->size == 1024 ? 2048 : v->size);
    const uint8_t *inode = image + little(group + 8, 4) * v->size + 7 * little(image + 1112, 2);
    struct jbd2_volume vol;
    struct jbd2_inode ino;
    const char *why = "";

    memset(&vol, 0, sizeof(vol));
    vol.first = v->size == 1024;
    vol.blocks = VOLUME_BLOCKS;
    vol.block_size = v->size;
    vol.pages = 1024;
    memset(&ino, 0, sizeof(ino));
    ino.arg = (void *)(uintptr_t)inode;
    ino.map = inode_map;
    ino.mode = (uint32_t)little(inode, 2);
    ino.links = (uint32_t)little(inode + 26, 2);
    ino.flags = (uint32_t)little(inode + 32, 4);
    ino.size = little(inode + 4, 4);
    CHECK(jbd2_log_open(&v->log, &vol, &ino, &why) == 0, "the journal's inode: %s", why);
}

/** The journal's superblock on `disk`, one of the two of `v`. */
static uint8_t *super_at(const struct vol *v, uint8_t *disk)
{
    uint64_t phys = 0;

    (void)jbd2_log_block(&v->log, 0, &phys);
    return disk + phys * v->size;
}

/** A volume of the kind `f`, not mounted, whose first `meta` blocks hold
 * metadata that is in its place. */
static struct vol *volume(const struct format *f, uint32_t meta)
{
    struct vol *v = memory(sizeof(*v));
    const uint8_t *image = image_of(f);
    uint32_t bytes = VOLUME_BLOCKS * f->size, i;
    struct jbd2_super super;
    const char *why = "";
    uint8_t *raw;

    v->size = f->size;
    v->sectors = bytes / SECTOR;
    v->region = v->sectors - REGION / SECTOR;
    v->first = (uint64_t)f->high << 32 | (VOLUME_BLOCKS - region_blocks(v));
    v->dev.sector_size = SECTOR;
    v->dev.sector_count = ((uint64_t)f->high << 32 | VOLUME_BLOCKS) * (v->size / SECTOR);
    v->bytes = memory(bytes);
    v->medium = memory(bytes);
    v->waits = memory(v->sectors * sizeof(uint32_t));
    v->waiting = memory(v->sectors * sizeof(uint32_t));
    v->live = memory(sizeof(*v->live));
    v->truth = truths[V != 0];
    v->judged = 1;
    memcpy(v->bytes, image, bytes);
    log_open(v, image);
    raw = super_at(v, v->bytes);
    for (i = 0; i < 16; i++) {
        raw[JBD2_S_UUID + i] = (uint8_t)(17 * i + 3);
    }
    if (f->version == 1) {
        big_put(raw + 4, JBD2_SUPER_V1);
        memset(raw + 36, 0, 1024 - 36);
    }
    big_put(raw + JBD2_S_COMPAT, f->compat);
    big_put(raw + JBD2_S_INCOMPAT, f->incompat);
    raw[JBD2_S_CHECKSUM_TY] = f->incompat & JBD2_INCOMPAT_CSUM_V2 ? JBD2_CRC32C_CHKSUM : 0;
    memset(&super, 0, sizeof(super));
    super.tail = f->incompat & JBD2_INCOMPAT_CSUM_V2 ? 4 : 0;
    jbd2_super_tail(raw, &super, first_tid, 0);
    CHECK(jbd2_super_read(raw, v->size, v->log.blocks, &super, &why) == 0, "%s: %s", f->name, why);
    for (i = 0; i < REGION; i++) {
        v->bytes[(uint64_t)v->region * SECTOR + i] = (uint8_t)roll(256);
    }
    for (i = 0; i < meta; i++) {
        v->live->use[i] = META;
        memcpy(v->live->bytes + i * v->size, v->bytes + (uint64_t)v->region * SECTOR + i * v->size,
               v->size);
    }
    memcpy(v->medium, v->bytes, bytes);
    v->live_tid = v->committed = first_tid - 1;
    for (i = 0; i < BLOCKS; i++) {
        v->free_tid[i] = v->committed;
    }
    for (i = 0; i < BUFFERS; i++) {
        v->bufs[i].dev = &v->dev;
        v->bufs[i].blk = v->first / (BCACHE_BLOCK_BYTES / v->size) + i;
        v->bufs[i].data = v->memory[i];
        v->bufs[i].holder = -1;
    }
    return v;
}

/** Open its journal. */
static int mount(struct vol *v, const struct format *f)
{
    struct jbd2_setup setup;

    memset(&setup, 0, sizeof(setup));
    setup.dev = &v->dev;
    setup.log = &v->log;
    setup.ops = &ops;
    setup.arg = v;
    setup.block_size = v->size;
    setup.sequence = v->committed + 1;
    setup.share = share;
    setup.sums = f->sums;
    return jbd2_open(&setup, &v->j);
}

/** Give the memory of `v` back. */
static void volume_free(struct vol *v)
{
    free(v->bytes);
    free(v->medium);
    free(v->waits);
    free(v->waiting);
    free(v->live);
    free(v);
}

/** Mount a volume of the kind `f`, with `V` for it. Its log goes on `left`
 * blocks before its end, as after others that came and went; 0 for its
 * start. */
static void begin(const struct format *f, uint32_t meta, uint32_t left)
{
    int rc;

    V = volume(f, meta);
    rc = mount(V, f);
    CHECK(rc == 0, "%s: no journal opens: %d", f->name, rc);
    if (left != 0) {
        V->j->head = V->j->tail = V->j->last - left;
    }
}

static long heap_kept; /* the records of the threads, which stay */

/** Close the journal of `V`, and look at what it leaves. */
static int end(void)
{
    uint32_t i, blk;
    uint8_t *super;
    int rc;

    super = super_at(V, V->medium);
    closing = 1;
    rc = jbd2_close(V->j);
    closing = 0;
    CHECK(current_proc->file_locks == 0, "a close leaves its caller a lock");
    CHECK(rc == V->aborted, "a close with %d, aborted with %d", rc, V->aborted);
    V->j = 0;
    CHECK(kheap_host_blocks == heap_kept, "%ld pieces of the heap lost",
          kheap_host_blocks - heap_kept);
    if (rc == 0) {
        for (i = 0; i < BUFFERS; i++) {
            CHECK(V->dirt[i] == 0, "buffer %u is not in its place after a close", i);
        }
        CHECK(big(super + JBD2_S_START, 4) == 0 && big(super + JBD2_S_ERRNO, 4) == 0 &&
                  big(super + JBD2_S_SEQUENCE, 4) == V->live_tid + 1,
              "a closed journal is not empty: it starts at %llu with %llu",
              big(super + JBD2_S_START, 4), big(super + JBD2_S_SEQUENCE, 4));
        CHECK(V->nwaiting == 0, "a close without its last flush");
        CHECK(region_is(V, V->medium, V->live, &blk), "block %u is not in its place", blk);
    } else {
        CHECK(V->halted, "a volume written in place after an abort");
        CHECK(V->fail_on || (int32_t)big(super + JBD2_S_ERRNO, 4) == rc,
              "the abort is not in the journal's superblock");
    }
    volume_free(V);
    V = 0;
    return rc;
}

/* ---- the calls of a file system ---- */

/** A block of new bytes, unlike any before; one in four begins as a record of
 * the journal does. */
static void fill(uint8_t *p, uint32_t n)
{
    static uint32_t stamp;
    uint32_t i;

    stamp++;
    for (i = 0; i < n; i++) {
        p[i] = (uint8_t)(stamp * 31u + (i % 4u == 0 ? stamp >> 8 : i / 7u));
    }
    if (n >= 8 && stamp % 4 == 0) {
        big_put(p, JBD2_MAGIC);
        big_put(p + 4, 1 + stamp / 4 % 5); /* and what follows is no ID */
    }
}

/** Open a handle. */
static int start(struct vol *v, struct jbd2_handle *h, uint32_t blocks, uint32_t revokes)
{
    int rc = jbd2_start(v->j, h, blocks, revokes);

    CHECK(rc == 0 || (faults && rc == v->aborted), "a handle refused with %d", rc);
    if (rc == 0 && h->tx->tid != v->live_tid) {
        CHECK(h->tx->tid == v->live_tid + 1, "transaction %u after %u", h->tx->tid, v->live_tid);
        v->truth[v->live_tid % TIDS] = *v->live;
        v->live_tid = h->tx->tid;
    }
    return rc;
}

/** Change block `blk` of metadata in `h`, or with `fresh` make it. */
static int change(struct vol *v, struct jbd2_handle *h, uint32_t blk, int fresh)
{
    uint32_t at, n = buffer_of(v, blk, &at), from, len;
    struct bbuf *b = bcache_get(&v->dev, v->bufs[n].blk);
    int rc;

    from = fresh || roll(3) == 0 ? 0 : roll(v->size - 1);
    len = fresh ? v->size : 1 + roll(v->size - from);
    rc = jbd2_access(h, b, at + from, len, fresh);
    CHECK(rc == 0 || (faults && rc == v->aborted), "a change refused with %d", rc);
    if (rc == 0) {
        fill(v->memory[n] + at + from, len);
        jbd2_dirty(h, b, at + from, len);
        v->live->use[blk] = META;
        memcpy(v->live->bytes + blk * v->size, v->memory[n] + at, v->size);
    }
    bcache_release(b);
    return rc;
}

/** Free block `blk` in `h`. */
static int release(struct vol *v, struct jbd2_handle *h, uint32_t blk)
{
    int rc = v->live->use[blk] == META ? jbd2_forget(h, v->first + blk) : 0;

    CHECK(rc == 0 || (faults && rc == v->aborted), "a release refused with %d", rc);
    if (rc == 0) {
        v->live->use[blk] = FREE;
        v->free_tid[blk] = h->tx->tid;
    }
    return rc;
}

/** Give block `blk` to a file, which has the block's number, with new bytes. */
static void give_file(struct vol *v, struct jbd2_handle *h, uint32_t blk)
{
    uint32_t at, n = buffer_of(v, blk, &at);
    struct bbuf *b = bcache_get(&v->dev, v->bufs[n].blk);

    fill(v->memory[n] + at, v->size);
    v->dirt[n] |= sectors(at, v->size);
    v->marks++;
    CHECK(jbd2_data_add(h, blk, 0, v->size - 1) == 0, "no range for a file");
    v->live->use[blk] = DATA;
    memcpy(v->live->bytes + blk * v->size, v->memory[n] + at, v->size);
    bcache_release(b);
}

/** Whether an allocator may give block `blk` out. */
static int may_give(const struct vol *v, uint32_t blk)
{
    return v->live->use[blk] == FREE && !jbd2_tid_before(v->committed, v->free_tid[blk]);
}

/** Wait for the commit of `tid`. */
static int commit_wait(struct vol *v, uint32_t tid)
{
    uint32_t was = jumps;
    int rc = jbd2_commit_wait(v->j, tid);

    CHECK(jumps == was, "a commit asked for comes by its age only");
    CHECK(rc == 0 ? !jbd2_tid_before(v->committed, tid) : faults && rc == v->aborted,
          "a wait for transaction %u ends with %d and %u committed", tid, rc, v->committed);
    return rc;
}

/** Whether the room asked for is there, or an abort. */
static int room_answered(void *arg)
{
    return ((const struct vol *)arg)->j->asked_room == 0;
}

/** Have all of the log emptied, as a start does that finds no room. */
static void room_ask(struct vol *v)
{
    struct jbd2 *j = v->j;
    uint32_t turns = 0;

    while (!j->error && j->free < j->last - j->first && turns++ < 100) {
        j->asked_room = j->last - j->first;
        wake(&j->commit_wq);
        if (!jbd2_turn_here(j)) {
            sleep_until(&j->room_wq, room_answered, v);
        }
    }
    CHECK(j->error || turns <= 100, "a log that never gets empty");
}

/* ---- the rows ---- */

/**
 * Some transactions that have everything between them: blocks changed, made and
 * freed, a block of a file and one changed again while it waits for its place,
 * a block that was metadata and becomes a file's, the end of the log, and an
 * emptied one. After an error each call fails and nothing waits.
 */
static void scene(void)
{
    struct vol *v = V;
    struct jbd2_handle h;
    uint32_t i, k;

    for (k = 0; k < 4 && start(v, &h, 8, 4) == 0; k++) {
        for (i = 0; i < 3; i++) {
            (void)change(v, &h, i, 0);
        }
        if (k == 0) {
            (void)change(v, &h, 5, 1);
            give_file(v, &h, 6);
        } else if (k == 1) {
            (void)release(v, &h, 3);
            (void)release(v, &h, 5);
        } else if (k == 2 && !v->aborted) {
            give_file(v, &h, 5); /* the log still has it as metadata */
            (void)change(v, &h, 3, 1);
            (void)release(v, &h, 6);
        }
        i = h.tx->tid;
        jbd2_stop(&h);
        if (k < 3) {
            (void)commit_wait(v, i);
        }
    }
    room_ask(v);
    if (start(v, &h, 2, 1) == 0) {
        (void)change(v, &h, 0, 0);
        (void)release(v, &h, 2);
        jbd2_stop(&h);
    }
    CHECK(jbd2_sync(v->j) == v->aborted, "a sync without the abort's error");
    if (start(v, &h, 2, 1) == 0) {
        (void)change(v, &h, 1, 0);
        jbd2_stop(&h);
    }
}

/** Each kind of journal, with the power lost at each event in every way, the
 * end of the log at another block of a transaction, and e2fsck beside our own
 * replay. */
static void format_rows(void)
{
    uint32_t i;

    for (i = 0; i < FORMATS; i++) {
        row = formats[i].name;
        cut_modes = 5;
        check_every = formats[i].high ? 0 : 6;
        begin(&formats[i], 5, i);
        scene();
        (void)end();
    }
    cut_modes = 1;
    check_every = 0;
}

/** A transaction of more blocks than a descriptor names and more revokes than a
 * block holds, with a run of 64 pages to write it from and with one. */
static void large_row(void)
{
    struct jbd2_handle h;
    uint32_t i, narrow;

    row = "large";
    cut_modes = 5;
    check_every = 4;
    for (narrow = 0; narrow < 2; narrow++) {
        kheap_host_largest = narrow ? 4096 : 0;
        begin(&formats[6], 63, 100);
        kheap_host_largest = 0;
        CHECK((((struct jbd2_commit *)V->j->commit)->run_pages == 1) == narrow,
              "void: runs of %u pages", ((struct jbd2_commit *)V->j->commit)->run_pages);
        (void)start(V, &h, 64, 0);
        for (i = 0; i < 64; i++) {
            (void)change(V, &h, i, i == 63);
        }
        jbd2_stop(&h);
        (void)jbd2_sync(V->j);
        (void)start(V, &h, 20, 400);
        for (i = 0; i < 300; i++) {
            CHECK(jbd2_forget(&h, 100 + i) == 0, "a release refused"); /* none
                                                                        * is in
                                                                        * the
                                                                        * log */
        }
        for (i = 20; i < 40; i++) {
            (void)release(V, &h, i);
        }
        jbd2_stop(&h);
        (void)jbd2_sync(V->j);
        (void)start(V, &h, 20, 0);
        for (i = 20; i < 40; i++) {
            give_file(V, &h, i);
        }
        jbd2_stop(&h);
        (void)end();
    }
    cut_modes = 1;
    check_every = 0;
}

/** Each flush of a commit and of a checkpoint put nothing out, one kind at a
 * time: the judge must see it, and nothing when all of them do their work. */
static void flush_rows(void)
{
    static const char *const names[] = {"every flush", "no flush before the commit block",
                                        "no flush after the commit block",
                                        "no flush before the tail", "no flush after the tail"};
    struct jbd2_handle h;
    uint32_t kind, i, k, full;

    faults = 1;
    threads_run = 0; /* so that only a full log is emptied */
    for (kind = FLUSH_NONE; kind <= FLUSH_TAIL; kind++) {
        row = names[kind];
        expecting = 1;
        found = 0;
        cut_modes = 5;
        full = kind != FLUSH_LOG && kind != FLUSH_COMMIT;
        begin(&formats[1], 64, 0);
        V->lies = (enum flush)kind;
        for (k = 0; k < (full ? 24 : 3); k++) {
            V->judged = !full || V->j->free < 120;
            (void)start(V, &h, 64, 0);
            for (i = 0; i < 56; i++) {
                (void)change(V, &h, i, 0);
            }
            if (k < 8) {
                (void)change(V, &h, 56 + k, 0); /* the last copy of it */
            }
            jbd2_stop(&h);
            (void)jbd2_sync(V->j);
        }
        CHECK(!full || V->j->head < 600, "void: the log did not go round");
        V->lies = FLUSH_NONE;
        cut_modes = 1;
        (void)end();
        expecting = 0;
        CHECK((found == 0) == (kind == FLUSH_NONE), "the judge found %u faults", found);
    }
    threads_run = 1;
    faults = 0;
}

/** Each write and each flush of `scene` fails, once or from then on, or passes
 * and another process aborts the journal there. Every wait ends, the volume is
 * what the last commit left, and no memory is lost. */
static void fail_rows(void)
{
    static const struct {
        uint32_t format;
        int how; /* 0 once, 1 from then on, 2 an abort */
    } kinds[] = {{0, 0}, {6, 0}, {2, 1}, {0, 2}, {6, 2}};
    static const char *const hows[] = {"a failed write", "failed writes", "an abort beside"};
    uint32_t i, at, events, good;

    for (i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        row = hows[kinds[i].how];
        cut_modes = 2;
        dice = 77;
        begin(&formats[kinds[i].format], 5, 6);
        scene();
        events = V->events;
        (void)end();
        faults = 1;
        for (at = 1, good = 0; good < 2 && at < 2 * events; at++) {
            begin(&formats[kinds[i].format], 5, 6);
            V->cut_from = at;
            V->fail_at = kinds[i].how == 2 ? 0 : at;
            V->fail_on = kinds[i].how == 1;
            V->abort_at = kinds[i].how == 2 ? at : 0;
            scene();
            good = end() == 0 ? good + 1 : 0;
        }
        CHECK(at > events && good == 2, "void: %u events failed, a run has %u", at, events);
        faults = 0;
    }
    cut_modes = 1;
}

static uint32_t ended; /* the processes of `abort_row` that have */

/** Waits for the commit of the transaction that runs. */
static void abort_commit(void)
{
    CHECK(commit_wait(V, V->live_tid) == -EIO, "no error for a commit that never comes");
    ended++;
}

static uint32_t abort_blocks; /* that `abort_room` asks for */

/** Waits for more room than its transaction or the log has beside the handle
 * that is open. */
static void abort_room(void)
{
    struct jbd2_handle h;

    CHECK(start(V, &h, abort_blocks, 0) == -EIO, "a handle after an abort");
    ended++;
}

/** Has a handle open, is refused in the middle of its call, and ends it when
 * the others, who are not to wait for that, have gone. */
static void abort_handle(void)
{
    struct jbd2_handle h;
    uint32_t i;

    (void)start(V, &h, 100, 0);
    (void)change(V, &h, 0, 0);
    while (!V->j->error) {
        yield();
    }
    CHECK(change(V, &h, 1, 0) == -EIO, "a change after an abort");
    CHECK(V->j->asked_room == 0, "room asked for after an abort");
    for (i = 0; i < 1000 && ended < 2; i++) {
        yield();
    }
    CHECK(ended == 2, "those who wait sleep on after an abort");
    jbd2_stop(&h);
    ended++;
}

/** An abort beside a handle, a commit that waits for it, a wait for the commit
 * and one for room. */
static void abort_row(void)
{
    struct jbd2_handle h;
    uint32_t i, k;

    row = "abort";
    faults = 1;
    for (i = 0; i < 20; i++) {
        ended = 0;
        begin(&formats[1], 5, 0);
        V->j->free = i % 2 ? 200 : V->j->free; /* as if older ones had the
                                                * rest */
        abort_blocks = i % 2 ? 120 : 200;
        process(abort_handle);
        process(abort_commit);
        process(abort_room);
        while (step() && roll(30) != 0) {
        }
        jbd2_abort(V->j, -EIO);
        jbd2_abort(V->j, -ENOMEM); /* the first error stays */
        run_all();
        CHECK(ended == 3 && V->aborted == -EIO, "%u of 3 processes ended", ended);
        (void)end();
    }

    /* An idle thread wakes, notes the error, and then sleeps for good. */
    begin(&formats[1], 5, 0);
    (void)start(V, &h, 1, 0);
    (void)change(V, &h, 0, 0);
    jbd2_stop(&h);
    (void)step(); /* the thread learns when it is to commit */
    k = jumps;
    jbd2_abort(V->j, -EIO);
    for (i = 0; i < 100 && step(); i++) {
    }
    CHECK(V->halted && jumps == k && i < 100, "the thread sleeps on after an abort, or never does");
    (void)end();
    faults = 0;
}

/** The cache writes a buffer whose blocks wait for their places, and the disk
 * is slow (`slow`). */
static void drop_write(void)
{
    struct bbuf *b = bcache_get(&V->dev, V->bufs[0].blk);

    slow = self();
    CHECK(bcache_write_unflushed(b) == 0, "a write that was out before the abort fails");
    slow = -1;
    bcache_release(b);
}

/** An abort and a close while a write of committed blocks is out, which takes
 * their records off the list that the close goes over as it ends. */
static void drop_row(void)
{
    struct jbd2_handle h;
    uint32_t i;

    row = "drop";
    faults = 1;
    for (i = 0; i < 8; i++) {
        begin(&formats[1], 5, 0); /* four blocks in the buffer */
        (void)start(V, &h, 5, 0);
        (void)change(V, &h, 4, 0);
        (void)change(V, &h, i % 4, 0);
        (void)change(V, &h, (i + 1) % 4, 0);
        jbd2_stop(&h);
        CHECK(jbd2_sync(V->j) == 0 && V->bufs[0].journal && V->j->placing,
              "void: no block waits for its place");
        process(drop_write);
        while (slow < 0 && step()) {
        }
        CHECK(V->bufs[0].holder != -1 && V->bufs[0].journal, "void: the write is not out");
        jbd2_abort(V->j, -EIO);
        CHECK(end() == -EIO, "a close after an abort");
    }
    faults = 0;
}

/** A transaction commits by itself 5 seconds after its first handle, and not
 * before; the next one 5 seconds after its own. */
static void time_row(void)
{
    struct jbd2_handle h;
    uint64_t born;
    uint32_t k, tid;

    row = "time";
    begin(&formats[0], 5, 0);
    for (k = 0; k < 3; k++) {
        now += k * 1000;
        born = now;
        (void)start(V, &h, 1, 0);
        (void)change(V, &h, k, 0);
        tid = h.tx->tid;
        jbd2_stop(&h);
        while (V->j->running && step()) {
            CHECK(now - born < TICKS_5S + 20, "no commit after 5 s");
        }
        CHECK(now - born >= TICKS_5S, "a commit after %llu hundredths", now - born);
        (void)commit_wait(V, tid);
    }
    jbd2_commit_ask(V->j, tid + 1); /* which no handle has begun */
    CHECK(V->j->asked_tid == tid && jbd2_commit_wait(V->j, tid + 5) == 0,
          "a wait for a transaction that was never begun");
    (void)end();
}

/** A write of older bytes that ends after a younger transaction's commit marks
 * nothing, nor does one of a part of the block. */
static void late_row(void)
{
    struct jbd2_handle h;
    struct jbd2_block *jb;
    struct bbuf *b;
    uint64_t old;
    uint32_t k;

    row = "late";
    threads_run = 0;
    begin(&formats[1], 5, 0);
    b = &V->bufs[0];
    for (k = 0, old = 0; k < 2; k++) {
        old = V->marks;
        (void)start(V, &h, 1, 0);
        (void)change(V, &h, 1, 0);
        jbd2_stop(&h);
        (void)jbd2_sync(V->j);
    }
    jb = b->journal;
    CHECK(jb && jb->place_tx && jb->version > old, "void: no block waits for its place");
    old = jb->version;
    V->wrote(V->arg, b, 0xff, old - 1, 0);
    CHECK(b->journal == jb && jb->place_tx, "an old write marks newer bytes");
    V->wrote(V->arg, b, 0xff & ~sectors(1024, 512), old, 0);
    CHECK(b->journal == jb && jb->place_tx, "half of a block marks all of it");
    V->wrote(V->arg, b, sectors(2048, 1024), old, -EIO);
    CHECK(!V->j->error && b->journal == jb, "another block's failure counts");
    V->wrote(V->arg, b, sectors(1024, 1024), old, 0);
    CHECK(!b->journal, "a block in its place keeps its record");
    (void)start(V, &h, 1, 0);
    (void)change(V, &h, 1, 0);
    jbd2_stop(&h);
    (void)jbd2_sync(V->j);
    faults = 1;
    V->wrote(V->arg, b, sectors(1024, 1024), V->marks, -EIO);
    CHECK(V->j->error == -EIO && b->journal, "a block that cannot be put in its place");
    V->judged = 0; /* the first of them never went there */
    (void)end();
    faults = 0;
    threads_run = 1;
}

/** The file system refuses changes from the middle of a handle on, whose half
 * is not committed: the journal is aborted, and the log gets nothing. */
static void refuse_row(void)
{
    struct jbd2_handle h;
    uint32_t was;

    row = "refuse";
    faults = 1;
    begin(&formats[4], 5, 0);
    (void)start(V, &h, 1, 0);
    (void)change(V, &h, 1, 0);
    jbd2_stop(&h);
    CHECK(jbd2_sync(V->j) == 0, "a commit refused");
    was = commits;
    (void)start(V, &h, 2, 0);
    (void)change(V, &h, 1, 0);
    refuses = -EROFS;
    jbd2_stop(&h);
    CHECK(jbd2_sync(V->j) == -EROFS && V->aborted == -EROFS, "half a change is committed");
    CHECK(commits == was, "a commit of a file system that refuses changes");
    V->judged = 0;
    (void)end();
    refuses = 0;
    faults = 0;
}

/** The head goes round a log that ends at the last number of 32 bits, at each
 * place that the blocks of a small commit may have about the end. The numbers
 * between are of blocks that nothing reads, and the last ones of the real
 * log's. */
static void wrap_row(void)
{
    struct jbd2_handle h;
    struct jbd2_run run;
    uint32_t k, last = 0xffffffffu, real;
    uint64_t phys = 0;

    row = "wrap";
    for (k = 1; k <= 4; k++) {
        begin(&formats[0], 5, 0);
        V->judged = 0;
        real = V->log.blocks;
        (void)jbd2_log_block(&V->log, real - 1, &phys);
        run.block = real;
        run.count = last - real;
        run.phys = phys - (last - 1 - real);
        CHECK(jbd2_table_add(&V->log.by_block, &run, 1024) == 0, "no room for a run");
        V->log.blocks = V->j->last = last;
        V->j->free = last - V->j->first;
        V->j->head = V->j->tail = last - k;
        (void)start(V, &h, 1, 0);
        (void)change(V, &h, 1, 0);
        jbd2_stop(&h);
        CHECK(jbd2_sync(V->j) == 0, "a commit refused");
        CHECK(V->j->head == (k > 3 ? last - 1 : V->j->first + 3 - k),
              "%u blocks before the end, 3 blocks end at %u", k, V->j->head);
        (void)end();
    }
}

/** What `jbd2_open` refuses, each piece of memory it may lack, the features it
 * sets, and a journal that is closed and opened again. */
static void open_row(void)
{
    const struct format *f = &formats[1];
    struct jbd2_handle h;
    struct vol *v = volume(f, 5);
    uint8_t *super = super_at(v, v->bytes);
    int rc = 0, i;

    row = "open";
    faults = 1;
    v->judged = 0;
    big_put(super + JBD2_S_START, 1);
    CHECK(mount(v, f) == -EUCLEAN, "a log that was not replayed opens");
    big_put(super + JBD2_S_START, 0);
    v->size = 8192;
    CHECK(mount(v, f) == -EOPNOTSUPP, "blocks of 8 KiB");
    v->size = 1024;
    no_journal = 1;
    CHECK(mount(v, f) == -EBUSY, "a device that has a journal");
    no_journal = 0;
    for (i = 0; i < 9; i++) {
        kheap_host_pages_left = i;
        rc = mount(v, f);
        if (rc == 0) {
            break;
        }
        CHECK(rc == -ENOMEM && !v->j && kheap_host_blocks == heap_kept,
              "an open with %d pages: %d, %ld pieces lost", i, rc, kheap_host_blocks - heap_kept);
    }
    kheap_host_pages_left = -1;
    CHECK(rc == 0 && i == 3, "%d pages do not do", i);
    kheap_host_largest = 4096; /* no memory for another queue */
    V = v;
    v = volume(f, 0);
    CHECK(mount(v, f) == -ENOMEM && !v->j, "a journal without a thread");
    kheap_host_largest = 1;
    CHECK(mount(v, f) == -ENOMEM && !v->j, "a journal without a record");
    kheap_host_largest = 0;
    jbd2_log_close(&v->log);
    volume_free(v);
    v = V;
    big_put(super + JBD2_S_ERRNO, 5); /* as an earlier mount left it */
    faults = 0;
    CHECK(v->events == 0, "an open writes");
    CHECK(jbd2_close(v->j) == 0 && v->events == 0, "a close of a journal nobody used writes");

    log_open(v, image_of(f));
    CHECK(mount(v, f) == 0, "no second journal");
    v->judged = 1;
    V = v;
    (void)start(V, &h, 1, 0);
    (void)change(V, &h, 1, 0);
    jbd2_stop(&h);
    (void)jbd2_sync(V->j);
    super = super_at(V, V->medium);
    CHECK(big(super + 4, 4) == JBD2_SUPER_V2 && big(super + JBD2_S_NR_USERS, 4) == 1 &&
              big(super + JBD2_S_INCOMPAT, 4) == JBD2_INCOMPAT_REVOKE &&
              big(super + JBD2_S_ERRNO, 4) == 0 && big(super + JBD2_S_START, 4) == 1,
          "the first commit leaves another superblock");
    (void)end();
}

/** Before the first program no thread runs, and whoever waits commits; the
 * threads then take the journal over. With the scheduler off nobody can end a
 * call that is under way. */
static void boot_row(void)
{
    struct jbd2_handle h;
    uint32_t k;

    row = "boot";
    threads_run = 0;
    begin(&formats[6], 5, 9);
    scene();
    threads_start();
    scene();
    (void)end();

    faults = 1;
    for (k = 0; k < 2; k++) {
        begin(&formats[6], 5, 0);
        (void)start(V, &h, 1, 0);
        (void)change(V, &h, 0, 0);
        if (k == 0) {
            jbd2_stop(&h);
        }
        threads_run = scheduler = 0;
        CHECK(jbd2_sync(V->j) == (k == 0 ? 0 : -EIO), "a sync with the scheduler off");
        threads_run = scheduler = 1;
        if (k != 0) {
            jbd2_stop(&h);
        }
        (void)end();
    }
    begin(&formats[6], 5, 0);
    (void)start(V, &h, 1, 0);
    (void)change(V, &h, 0, 0);
    jbd2_stop(&h);
    jbd2_commit_ask(V->j, V->live_tid);
    while (!V->j->committing) {
        (void)step();
    }
    threads_run = scheduler = 0;
    k = (uint32_t)jbd2_close(V->j);
    CHECK((int)k == -EIO && V->aborted == -EIO, "a close in the middle of a commit: %d", (int)k);
    threads_run = scheduler = 1; /* the thread goes on, and the record is
                                  * there */
    (void)end();
    faults = 0;
}

static struct jbd2 *kept; /* the record of `off_row`, which nobody frees */

/** The scheduler goes off while the thread sleeps between two turns, and comes
 * back after the journal was closed. The close is a clean one, and the thread
 * goes on in a record that is there and does nothing: the volume is gone. */
static void off_row(void)
{
    struct jbd2_handle h;
    uint32_t i, busy = 1;

    row = "off";
    begin(&formats[6], 5, 0);
    (void)start(V, &h, 1, 0);
    (void)change(V, &h, 0, 0);
    jbd2_stop(&h);
    kept = V->j;
    threads_run = scheduler = 0;
    heap_kept += 2; /* the two parts of the record */
    CHECK(end() == 0, "a close beside a sleeping thread");
    threads_run = scheduler = 1;
    while (busy && step()) {
        for (i = busy = 0; i < THREADS; i++) {
            busy += queues[i].work != 0;
        }
    }
    CHECK(!busy && !((struct jbd2_commit *)kept->commit)->serving,
          "the thread of a closed journal does not end");
}

/* ---- the random load ---- */

static uint32_t calls; /* each process of the load makes */
static int loading;    /* the processes that still make some */

/** One change in the open handle `h`. */
static void load_step(struct vol *v, struct jbd2_handle *h)
{
    uint32_t blk = roll(region_blocks(v)), what = roll(10);

    if (v->busy[blk]) {
        return;
    }
    v->busy[blk] = 1;
    if (what < 5 && v->live->use[blk] == META && h->blocks != 0) {
        (void)change(v, h, blk, 0);
    } else if (what < 7 && h->blocks != 0 && may_give(v, blk)) {
        (void)change(v, h, blk, 1);
    } else if (what < 8 && may_give(v, blk)) {
        give_file(v, h, blk);
    } else if (v->live->use[blk] == META ? h->revokes != 0 : v->live->use[blk] == DATA) {
        (void)release(v, h, blk);
    }
    v->busy[blk] = 0;
}

/** A process that makes `calls` calls. */
static void load_process(void)
{
    struct jbd2_handle h;
    struct vol *v = V;
    uint32_t i, n, k, most = region_blocks(v) / 2, tid;

    most = most < v->j->most - 10 ? most : v->j->most - 10;
    for (i = 0; i < calls && !v->aborted; i++) {
        n = 1 + roll(roll(4) == 0 ? most : 8);
        if (start(v, &h, n, roll(5)) != 0) {
            break;
        }
        for (k = 0; k < 2 * n; k++) {
            load_step(v, &h);
            if (roll(4) == 0) {
                yield();
            }
        }
        tid = h.tx->tid;
        h.sync = roll(8) == 0;
        jbd2_stop(&h);
        if (roll(3) != 0) {
            (void)commit_wait(v, tid);
        }
    }
    loading--;
}

/** The cache writes buffers when it likes, and gives clean ones up. */
static void load_flusher(void)
{
    struct vol *v = V;
    struct bbuf *b;
    uint32_t n;

    while (loading > 0) {
        n = roll(BUFFERS);
        b = bcache_get(&v->dev, v->bufs[n].blk);
        if (roll(3) == 0) {
            (void)bcache_write_unflushed(b);
        } else if (!b->journal && v->dirt[n] == 0) {
            v->cached[n] = 0;
            memset(v->memory[n], 0xee, BCACHE_BLOCK_BYTES);
        }
        bcache_release(b);
        yield();
    }
}

/** `rounds` journals, each with four processes at work beside the cache. */
static void load(uint32_t rounds, int failing)
{
    uint32_t i, tight;

    row = failing ? "load, a failed write" : "load";
    faults = failing;
    calls = 40;
    cut_every = 6;
    while (rounds-- > 0) {
        first_tid = roll(4) == 0 ? ~0u - roll(60) : 1 + roll(1000);
        tight = roll(2);
        share = 60 + roll(tight ? 60 : 500);
        check_every = 40;
        begin(&formats[roll(FORMATS - 1)], 5, roll(60));
        V->fail_at = failing ? 1 + roll(1500) : 0;
        if (tight) { /* as if transactions that nobody can place had the rest */
            V->j->free = 2 * V->j->most + 10;
        }
        loading = 4;
        for (i = 0; i < 4; i++) {
            process(load_process);
        }
        process(load_flusher);
        run_all();
        (void)end();
    }
    first_tid = 7;
    share = 1000;
    cut_every = 1;
    check_every = 0;
    faults = 0;
}

/** The random load, without a failure and with one in each journal. */
static void load_rows(void)
{
    load(20, 0);
    load(20, 1);
    CHECK(rooms > 0, "void: nobody waited for room in the log");
}

/** A volume in a file of another: each write of the one is a call on the other,
 * and each flush a sync of it, by the outer one's thread and by its callers.
 * The waits go inwards only, or somebody sleeps for ever. */
static void stacked_row(void)
{
    struct vol *inner;
    uint32_t i, k;

    row = "stacked";
    calls = 25;
    cut_every = 5;
    for (k = 0; k < 6; k++) {
        threads_run = k != 5;
        begin(&formats[k % 2 ? 4 : 1], 8, 20);
        inner = V;
        begin(&formats[6], 8, 20);
        V->judged = 0;
        V->under = inner;
        CHECK(((struct jbd2_commit *)V->j->commit)->thread !=
                  ((struct jbd2_commit *)inner->j->commit)->thread,
              "two journals with one thread");
        if (threads_run) {
            loading = 3;
            for (i = 0; i < 3; i++) {
                process(load_process);
            }
            process(load_flusher);
            run_all();
        } else {
            scene();
        }
        /* The inner one's records are not lost: they are its own. */
        heap_kept = -1;
        i = (uint32_t)jbd2_close(V->j);
        CHECK(i == 0 && region_is(V, V->bytes, V->live, &i), "the outer volume is not whole");
        volume_free(V);
        V = inner;
        (void)jbd2_sync(V->j);
        heap_kept = 2;
        (void)end();
    }
    threads_run = 1;
    cut_every = 1;
}

/* The rows, which `-r NAME` runs one of. */
static const struct {
    const char *name;
    void (*fn)(void);
} rows[] = {
    {"abort", abort_row},   {"time", time_row},      {"late", late_row},
    {"open", open_row},     {"boot", boot_row},      {"stacked", stacked_row},
    {"large", large_row},   {"flushes", flush_rows}, {"formats", format_rows},
    {"refuse", refuse_row}, {"wrap", wrap_row},      {"failures", fail_rows},
    {"load", load_rows},    {"drop", drop_row},      {"off", off_row}, /* the last */
};

int main(int argc, char **argv)
{
    uint32_t i;

    host_command_server();
    cpu_table[0].current = &procs[ROW];
    procs[ROW].in_syscall = 1;
    row = "first";
    begin(&formats[0], 5, 0);
    heap_kept = 1; /* the first thread's record */
    (void)end();
    if (argc == 4 && strcmp(argv[1], "-m") == 0) {
        dice = (uint32_t)atoi(argv[2]) * 2654435761u | 1u;
        load((uint32_t)atoi(argv[3]), 0);
        load((uint32_t)atoi(argv[3]), 1);
    } else {
        for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
            if (argc != 3 || strcmp(argv[2], rows[i].name) == 0) {
                dice = 1;
                rows[i].fn();
            }
        }
    }
    printf("jbd2_commit: %u commits, %u cuts, %u of them by e2fsck too, %d failed\n", commits, cuts,
           checks, fails);
    if (fails == 0) {
        fix_passed();
    }
    return fails != 0;
}
