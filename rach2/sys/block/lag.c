/*
 * lag.c: the sleeping test device.
 *
 * `rach2.blocklag=N` wraps disk 0 in a device whose requests complete N
 * hundredths of a second later, by the timer's ticks. It has no polled
 * calls and no cache, so it keeps none of the disk's fault-safe, pollable
 * and write-through flags, and every transfer and sync on it takes a
 * request. Only the partition views and the mounts on them use the wrapper;
 * the whole-disk window keeps the real device. The sleeping path is tested
 * on it with a device that answers and with one that does not: with N above
 * the deadline it is a device that never answers in time, which tests the
 * quarantine with the driver unchanged. `rach2.blockfail=N` makes the Nth
 * write through the wrapper fail with EIO, so a test can see a mount go
 * read-only.
 * `rach2.blockdead=P` builds the view of MBR partition P, read from the disk
 * when the wrapper is installed, over a second device that accepts every
 * request and answers none, so a device that stalls has a healthy neighbour
 * on the same pool.
 * The wrapper has a `flush` too, answered after the lag with nothing under it
 * to flush, so a sync takes a request of the pool as a stick's flush does.
 * Its control file, /sys/kernel/debug/block/lag (lagctl.c), changes the lag,
 * holds the answers and fails the transfers it chooses while the system
 * runs.
 * Its queue, its clock and its counts are under `lag_lock`, and the transfer it
 * runs at submit calls the disk's polled functions, which take the disk's own
 * locks.
 */

#include "../idle_timer.h"
#include "block.h"

#include "../lib/kstring.h"

#include "../cmdline.h"
#include "../lib/spinlock.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../timer.h"

/* Enough for every slot of the pool and the duplicate each completion
 * leaves behind. */
#define LAG_QUEUE 48

/* Convert the options' hundredths only after multiplying by the rate. */
#define LAG_TICKS(n) ((uint32_t)tick_centisecs(n))

struct lag_entry {
    struct block_request *request;
    uint32_t generation;
    uint32_t due;
    int status;
    int delivered;
    int flush; /* a flush, recorded when answered */
    int used;
    int ready; /* the transfer has run; the tick may deliver */
    /* A read lands here at submit and is copied into the request's page
     * only when the completion is delivered, so a kernel that copied out
     * before the completion would read the 0xEE the page was filled with. */
    uint8_t staged[BLOCK_REQ_SECTORS * BLOCK_SECTOR_SIZE];
};

/* The queue, `lag_ticks`, `lag_seen`, `lag_delay`, `lag_held`,
 * `lag_completions`, `writes_seen` and `reads_seen`, taken with interrupts
 * off by a submit and by the tick; an answer is delivered under it, the
 * request pool's lock nesting inside. */
static struct spinlock lag_lock = SPINLOCK_INIT_NAMED("block_lag_lock");
static block_device_t lag_device;
static block_device_t *lag_backing;
static struct lag_entry queue[LAG_QUEUE];
static uint32_t lag_ticks; /* the lag clock, in ticks */
static uint32_t lag_seen;  /* `kernel_ticks` at the last tick's call */
static uint32_t lag_delay;
static int lag_held;             /* explicit completion control for kernel test fixtures */
static uint32_t lag_completions; /* answers delivered after their lag, for /proc/disk */
static uint32_t lag_hundredths;  /* the lag as the option or the control file gave it */
static uint32_t fail_write_at;   /* rach2.blockfail=N: the Nth write answers EIO */
static uint32_t writes_seen;
static uint32_t reads_seen;
static block_lag_fail_fn lag_fail; /* the control file's choice, or NULL */
static block_device_t dead_device; /* rach2.blockdead=P: the partition's own device */
static uint64_t dead_start;        /* where that partition starts, or 0 for none */
static int dead_set;

/** The lag clock as it stands now: `lag_ticks` and the ticks `kernel_ticks` has
 * counted since the tick's last call, which another processor counts when the
 * boot processor's tick is late; `lag_ticks` alone while a fixture holds the
 * queue, since the tick then does not advance it. `lag_lock` is held, which the
 * tick takes to change both. */
static uint32_t lag_clock(void)
{
    return lag_held ? lag_ticks : lag_ticks + ((uint32_t)kernel_ticks - lag_seen);
}

/** Make the claimed slot `e` the tick's to deliver, `lag_delay` from now,
 * with the answer `status`. */
static void lag_ready(struct lag_entry *e, int status)
{
    uint32_t flags = spin_lock_irqsave(&lag_lock);

    e->status = status;
    e->due = lag_clock() + lag_delay;
    e->ready = 1;
    spin_unlock_irqrestore(&lag_lock, flags);
}

/**
 * Claim a free slot for `request` before anything runs for it.
 *
 * The claim comes first because a transfer can sleep in the driver under
 * it, and a second caller entering meanwhile would otherwise find the same
 * slot free, take it, and one of the two requests would never be answered.
 * A claimed slot is not the tick's to deliver until `ready` is set.
 */
static struct lag_entry *lag_claim(struct block_request *request, int flush)
{
    uint32_t flags = spin_lock_irqsave(&lag_lock);
    int i;

    for (i = 0; i < LAG_QUEUE; i++) {
        if (!queue[i].used) {
            queue[i].used = 1;
            queue[i].ready = 0;
            queue[i].status = 0;
            queue[i].request = request;
            queue[i].generation = request->generation;
            queue[i].delivered = 0;
            queue[i].flush = flush;
            spin_unlock_irqrestore(&lag_lock, flags);
            return &queue[i];
        }
    }
    spin_unlock_irqrestore(&lag_lock, flags);
    return NULL;
}

/** Hold a flush, to be answered after the lag: nothing under it to flush. */
static int lag_flush(block_device_t *device, struct block_request *request)
{
    struct lag_entry *e = lag_claim(request, 1);

    (void)device;
    if (!e) {
        return -EIO;
    }
    lag_ready(e, 0);
    return 0;
}

/** The never-answering device: every request is accepted and none ends. */
static int dead_submit(block_device_t *device, struct block_request *request)
{
    (void)device;
    (void)request;
    return 0;
}

/**
 * Run the transfer now, in the caller's context, which the driver under it
 * may put to sleep, and hold back only the answer. The timer must not touch
 * the disk: a polled ATA read inside the tick handler waits on a clock that
 * cannot advance there. A read's page is filled with 0xEE until the answer
 * is delivered, and the bytes wait in the slot. A transfer the boot option
 * or the control file fails moves nothing and is answered with EIO after
 * the lag, a read's page left full of 0xEE.
 */
static int lag_submit(block_device_t *device, struct block_request *request)
{
    struct lag_entry *e = lag_claim(request, 0);
    uint32_t flags;
    int fail = 0, status;

    (void)device;
    if (!e) {
        return -EIO;
    }
    flags = spin_lock_irqsave(&lag_lock);
    if (request->write) {
        fail = ++writes_seen == fail_write_at && fail_write_at != 0;
    } else {
        reads_seen++;
    }
    spin_unlock_irqrestore(&lag_lock, flags);
    if (!fail && lag_fail) {
        fail = lag_fail(request->write);
    }
    if (!request->write) {
        k_memset(request->page, 0xEE, request->count * BLOCK_SECTOR_SIZE);
    }
    if (fail) {
        status = -EIO; /* the boot option's write, or the control file's choice */
    } else if (request->write) {
        status = lag_backing->write(lag_backing, request->lba, request->count, request->page);
    } else {
        status = lag_backing->read(lag_backing, request->lba, request->count, e->staged);
    }
    lag_ready(e, status);
    return 0;
}

/**
 * Deliver one answer, retaining its address and generation for a duplicate.
 * The duplicate never reads the request, whose memory may have been reused.
 * `lag_lock` is held, and the backing transfer has returned.
 */
static void lag_deliver(struct lag_entry *e)
{
    struct block_request *r = e->request;

    if (e->delivered) {
        e->used = 0;
        block_request_complete(r, e->generation, -EIO);
        return;
    }
    e->delivered = 1;
    e->due = lag_clock() + LAG_TICKS(2u);
    lag_completions++;
    if (e->flush) {
        klog(KLOG_INFO, "block", "lag: flush answered");
    } else if (!r->write && e->status == 0) {
        k_memcpy(r->page, e->staged, r->count * BLOCK_SECTOR_SIZE);
    }
    block_request_complete(r, e->generation, e->status);
}

int block_lag_hold(int hold)
{
    uint32_t flags = spin_lock_irqsave(&lag_lock);

    if (!lag_backing) {
        spin_unlock_irqrestore(&lag_lock, flags);
        return -ENODEV;
    }
    lag_held = hold != 0;
    spin_unlock_irqrestore(&lag_lock, flags);
    return 0;
}

int block_lag_answer(uint32_t generation, int duplicate)
{
    uint32_t flags = spin_lock_irqsave(&lag_lock);
    int i;

    if (!lag_held) {
        spin_unlock_irqrestore(&lag_lock, flags);
        return -EPERM;
    }
    for (i = 0; i < LAG_QUEUE; i++) {
        struct lag_entry *e = &queue[i];

        if (e->used && e->generation == generation) {
            if (!e->ready || e->delivered != (duplicate != 0)) {
                spin_unlock_irqrestore(&lag_lock, flags);
                return -EAGAIN;
            }
            lag_deliver(e);
            spin_unlock_irqrestore(&lag_lock, flags);
            return 0;
        }
    }
    spin_unlock_irqrestore(&lag_lock, flags);
    return -ENOENT;
}

/**
 * Deliver ready answers at their due tick, and error duplicates two ticks
 * later. The lag clock advances by the ticks counted since the last call,
 * since a late interrupt of the boot processor's tick counts several
 * (`timer_own_work`, kernel.c). Explicitly held fixtures use
 * `block_lag_answer` instead; timer ticks then change neither the lag clock
 * nor its queue.
 */
void block_lag_tick(void)
{
    uint32_t flags = spin_lock_irqsave(&lag_lock);
    uint32_t now = (uint32_t)kernel_ticks, passed = now - lag_seen;
    int i;

    lag_seen = now;
    if (lag_backing && !lag_held) {
        lag_ticks += passed;
        for (i = 0; i < LAG_QUEUE; i++) {
            struct lag_entry *e = &queue[i];

            if (e->used && e->ready && (int32_t)(lag_ticks - e->due) >= 0) {
                lag_deliver(e);
            }
        }
    }
    spin_unlock_irqrestore(&lag_lock, flags);
}

void block_lag_set_fail(block_lag_fail_fn fail)
{
    lag_fail = fail;
}

int block_lag_set_delay(uint32_t hundredths)
{
    uint32_t flags;

    if (hundredths == 0 || hundredths > 1000000u) {
        return -EINVAL;
    }
    flags = spin_lock_irqsave(&lag_lock);
    if (!lag_backing) {
        spin_unlock_irqrestore(&lag_lock, flags);
        return -ENODEV;
    }
    lag_hundredths = hundredths;
    lag_delay = LAG_TICKS(hundredths);
    spin_unlock_irqrestore(&lag_lock, flags);
    return 0;
}

int block_lag_stats(struct block_lag_stats *s)
{
    uint32_t flags = spin_lock_irqsave(&lag_lock);
    int i;

    k_memset(s, 0, sizeof(*s));
    if (!lag_backing) {
        spin_unlock_irqrestore(&lag_lock, flags);
        return -ENODEV;
    }
    s->delay = lag_hundredths;
    s->held = lag_held;
    s->reads = reads_seen;
    s->writes = writes_seen;
    s->completions = lag_completions;
    for (i = 0; i < LAG_QUEUE; i++) {
        if (queue[i].used && !queue[i].delivered) {
            s->waiting++;
        }
    }
    spin_unlock_irqrestore(&lag_lock, flags);
    return 0;
}

uint32_t block_lag_completions(void)
{
    uint32_t flags = spin_lock_irqsave(&lag_lock);
    uint32_t n = lag_completions;

    spin_unlock_irqrestore(&lag_lock, flags);
    return n;
}

block_device_t *block_lag_backing(block_device_t *dev)
{
    return dev == &lag_device || (dead_set && dev == &dead_device) ? lag_backing : 0;
}

block_device_t *block_lag_partition_backing(block_device_t *backing, uint64_t start_lba)
{
    if (dead_set && backing == &lag_device && start_lba == dead_start) {
        return &dead_device;
    }
    return backing;
}

/**
 * Read the boot option `name` as a whole decimal number from 1 to a million
 * ticks, periods or writes, into `*out`; 1 when it was, 0 when it is absent
 * or refused. A value with anything after its digits, or past the bound, is
 * refused, since the lag's and the deadline's arithmetic is signed and a
 * value near the top of the range would answer or expire a request as it
 * was made.
 */
static int lag_knob(const char *name, uint32_t *out)
{
    char value[16];
    uint32_t n = 0;
    int i;

    if (!kcmdline_value(name, value, sizeof(value))) {
        return 0;
    }
    for (i = 0; value[i] >= '0' && value[i] <= '9'; i++) {
        n = n * 10u + (uint32_t)(value[i] - '0');
        if (n > 1000000u) {
            break;
        }
    }
    if (i == 0 || value[i] != '\0' || n == 0 || n > 1000000u) {
        klog(KLOG_WARN, "block", "lag: %s: not a count from 1 to 1000000", name);
        return 0;
    }
    *out = n;
    return 1;
}

/**
 * Return the lag wrapper for `backing`, installing it on the first call
 * that finds `rach2.blocklag` set to a count of hundredths of a second.
 *
 * There is one wrapper, over the device of the call that installed it. A
 * later call returns the wrapper when `backing` is that device and `backing`
 * itself for any other, so a second disk keeps its own device. Without the
 * option, or with a value `lag_knob` refuses, `backing` is returned.
 * The wrapper's deadline is one period of five seconds, since its tests are
 * of a device that never answers; a test of the deadline's boundary sets the
 * period with `rach2.lagdeadline=T` hundredths of a second and the count
 * with `rach2.lagperiods=N`.
 */
block_device_t *block_lag_wrap(block_device_t *backing)
{
    char value[16];
    uint32_t n, delay;

    if (lag_backing) {
        return backing == lag_backing ? &lag_device : backing;
    }
    if (!lag_knob("rach2.blocklag", &n)) {
        return backing;
    }
    lag_backing = backing;
    delay = n;
    lag_hundredths = n;
    lag_delay = LAG_TICKS(n);
    if (lag_knob("rach2.blockfail", &fail_write_at)) {
        klog(KLOG_INFO, "block", "lag: write %u fails", (unsigned)fail_write_at);
    }
    if (kcmdline_value("rach2.blockdead", value, sizeof(value))) {
        uint8_t table[BLOCK_SECTOR_SIZE];
        unsigned p =
            value[0] >= '1' && value[0] <= '4' && value[1] == '\0' ? (unsigned)(value[0] - '0') : 0;

        if (p == 0 || backing->read(backing, 0, 1, table) != 0) {
            klog(KLOG_WARN, "block", "rach2.blockdead: not an MBR entry of 1 to 4; ignored");
        } else {
            const uint8_t *e = table + 446 + 16 * (p - 1);

            dead_start = (uint64_t)e[8] | ((uint64_t)e[9] << 8) | ((uint64_t)e[10] << 16) |
                         ((uint64_t)e[11] << 24);
            dead_set = 1;
            klog(KLOG_INFO, "block", "lag: partition %d never answers", (int)p);
        }
    }
    lag_device = *backing;
    lag_device.flags = backing->flags & BLOCK_READ_ONLY;
    lag_device.max_sectors = 0; /* a page, the staging it copies through */
    lag_device.deadline_ticks =
        LAG_TICKS(500u);           /* five seconds, the lag its rows are set against */
    lag_device.deadline_limit = 1; /* one period: its rows test a device that never answers */
    if (lag_knob("rach2.lagdeadline", &n)) {
        lag_device.deadline_ticks = LAG_TICKS(n);
    }
    if (lag_knob("rach2.lagperiods", &n)) {
        lag_device.deadline_limit = n;
    }
    lag_device.read = 0;
    lag_device.write = 0;
    lag_device.submit = lag_submit;
    lag_device.flush = lag_flush;
    lag_device.late = NULL; /* the backing's looks at a drvdata of its own */
    if (dead_set) {
        dead_device = lag_device;
        dead_device.submit = dead_submit;
        dead_device.flush = dead_submit;
        dead_device.drvdata = &dead_device;
    }
    lag_device.drvdata = &lag_device;
    klog(KLOG_INFO, "block", "lag: %d hundredths of a second behind the boot disk", (int)delay);
    return &lag_device;
}

/** Return the next service deadline for the stopped idle tick. */
uint32_t block_lag_idle_ticks(void)
{
    uint32_t wait = TICK_HZ, flags = spin_lock_irqsave(&lag_lock);
    uint32_t now = lag_clock();
    int i;

    if (lag_backing && !lag_held) {
        for (i = 0; i < LAG_QUEUE; i++) {
            if (queue[i].used && queue[i].ready) {
                IDLE_TIMER_MIN(wait, queue[i].due, now);
            }
        }
    }
    spin_unlock_irqrestore(&lag_lock, flags);
    return wait;
}
