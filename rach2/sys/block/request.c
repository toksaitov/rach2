/*
 * request.c: the one entry every transfer takes, and the requests behind it.
 *
 * A fault-safe device is called directly. A device that runs the transfer in
 * its caller, `BLOCK_CALLER_SYNC`, is called directly too and takes no
 * request. A sleeping device is given a request allocated for the transfer,
 * with a buffer of its own, a frame of the DMA pool for a transfer of a page
 * or less and heap pages for a larger one, since the device is given a
 * physical address: a write is copied into the buffer before `submit` and a
 * read is copied out after, so a completion that arrives after the caller
 * gave up lands in memory nothing else owns. A request is held by its caller
 * and by its device, and is freed when both have let go: a request given up
 * on is quarantined with its buffer until the device answers late. The device
 * may still carry out a write it holds so, in any order with a newer one, and
 * no command takes it back: until the answer, `write_held` refuses the writes
 * that share a sector with it. A request whose driver has given its device up
 * and cannot stop it ends for its caller and is the device's for good
 * (`block_request_lost`).
 *
 * At most `rach2.blockpool=N` requests, sixteen unless set, are live at once,
 * and a caller that finds the limit reached waits; running out is not an
 * error. Nor is memory short: a request the heap cannot hold is asked again
 * at half the size, and one of a page with a buffer that the heap or the DMA
 * pool refuses takes the one request kept back for it, or waits until that
 * one is free, as Linux's mempools keep writeback going. A transfer that
 * failed answers `EIO`. The deadline of a request starts when it is
 * taken, not when its caller began to wait, or when its driver sends it, on a
 * device whose driver says so (`sender`). A request past its deadline is
 * still waited for: the deadline is a period, and only a request unanswered
 * through a bounded number of periods in a row is given up, a number that
 * begins again once when its device was reset for it.
 *
 * Two rules keep a waiter from waiting for ever on requests that only a late
 * answer could free. Failure is per device, where a device is the one whose
 * `submit` answers, a stick and not each of its partition views: a device
 * whose requests are all quarantined is stalled, and its waiters and later
 * callers get `EIO` until it answers something late. And no device may hold
 * more than half of the limit, rounded down and at least one, so a stalled
 * device leaves the other half to the healthy ones; at `rach2.blockpool=1`
 * the half is the whole pool. A waiter that finds every live request
 * quarantined gets `EIO` too.
 *
 * The pool's list, counts and kept buffers are under `req_lock`, a spinlock
 * taken with interrupts off, which a submit takes and a completion takes from
 * the interrupt. A caller sleeps for its answer on a queue of its own, as
 * Linux's `submit_bio_wait` sleeps on a completion on its stack that only that
 * bio's end completes (block/bio.c:1453-1481), and only that request's answer
 * or quarantine wakes it. A read started without a waiter
 * (`block_read_frames_async`) has no caller asleep: its answer, or its
 * quarantine by the tick, calls its completion and lets go of it for the
 * caller, as Linux's `bio_endio` calls `bi_end_io`. The writes of a set
 * (writes.h) wake their one caller, on the set's queue. A caller waiting for
 * room in the pool joins the pool's list of waiters and sleeps on a queue of
 * its own; every answer, freed request and quarantine gives the room it makes
 * to the first callers on the list that may take it and wakes those alone, as
 * Linux's wait for a tag sleeps exclusively and is woken in turn
 * (lib/sbitmap.c), so that a slot neither wakes hundreds of waiters nor goes to
 * whichever of them runs first. Every driver serializes on locks of its own, as
 * Linux's do (block.h).
 */

#include "../idle_timer.h"
#include "../lib/kirq.h"
#include "../lib/spinlock.h"
#include "../arch/arch.h"
#include "../fs/bcache.h"
#include "block.h"
#include "writes.h"

#include "../cmdline.h"
#include "../klog.h"
#include "../kio.h"
#include "../lib/kerrno.h"
#include "../latency.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../mm/kmap.h"
#include "../mm/paging.h"
#include "../mm/pressure.h"
#include "../mm/psi.h"
#include "../panic.h"
#include "../timer.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/wait_queue.h"

/* Policy: how many requests may be live at once unless `rach2.blockpool`
 * says otherwise, and the most the option accepts. The limit is what the
 * stall rules divide between devices; it is not a table. */
#define REQ_LIMIT             16
/* The deadline's period, thirty seconds of ticks; how many periods in a row a
 * request is waited for before it is given up, two minutes in all, and as many
 * again after a reset of its device; and the most seconds
 * `rach2.blockdeadline=S` may set the period to. The deadline answers a caller
 * whose device has gone and does not judge a slow one: an emulated disk on a
 * loaded host can take more than one period to answer a write. The lag device
 * sets a single period of five seconds of its own, to test a device that never
 * answers; `rach2.blockdeadline` lets a test see a late answer without waiting
 * thirty seconds. */
#define REQ_DEFAULT_DEADLINE  MS_TO_TICKS(30000)
#define REQ_DEFAULT_DEADLINES 4u
#define REQ_DEADLINE_MAX_S    600u
static uint32_t default_deadline = REQ_DEFAULT_DEADLINE;

/* The sectors of one piece of a volatile write, 128 KiB, and how long after
 * a read of its disk, in microseconds, the write is sent in such pieces
 * (`volatile_most`). */
#define VOLATILE_SHORT 256u
#define READ_RECENT_US 100000u

/* The pool's lock: the list of live requests and every field the pool
 * keeps on one, the counts and the clock below, the kept buffers, each
 * device's `stalled` and `stats`, and each request's `waiter`. Taken with
 * interrupts off, inside a driver's own lock when a completion comes from
 * under it, and before the heap's and the drivers' counters' (block.c) and
 * a request's own queue's, which its caller's wake takes under it; a wake
 * of `pool_wq` comes after it is given back. */
static struct spinlock req_lock = SPINLOCK_INIT_NAMED("block_req_lock");
static struct block_request *reqs; /* every live request */
static uint32_t live;              /* how many are on the list */
static uint32_t next_generation;   /* rising; see req_new */
static wait_queue_t pool_wq;       /* the waiters for the reserved request and for a settle:
                                      woken on any completion, freed request or quarantine */

/* A caller waiting for room in the pool (`req_take`): on the pool's list
 * of waiters, in the order the callers came, on its own stack, asleep on
 * its own queue until `turn_give` gives it a turn or wakes it to look. A
 * turn holds room in the pool and in the device's share for it alone. The
 * list, each waiter's `turn` and the counts below are under `req_lock`. */
struct pool_waiter {
    struct pool_waiter *prev, *next;
    block_device_t *owner; /* the device that answers, `block_submitter` */
    wait_queue_t wq;
    int turn; /* WAITER_WAITING, WAITER_TURN or WAITER_LOOK */
};
#define WAITER_WAITING                                                                         \
    0                 /* no turn: counted in its owner's `pool_waiting` and in `waiting_total` \
                       */
#define WAITER_TURN 1 /* room held for it: in its owner's `pool_turns` and in `turns_out` */
#define WAITER_LOOK 2 /* woken, with no turn, to see its device stalled or nothing in flight */
static struct pool_waiter *waiters_head, *waiters_tail;
static uint32_t turns_out;                  /* the turns given and not yet taken */
static uint32_t waiting_total;              /* the waiters with no turn, of every device */
static uint32_t stalled_count;              /* the devices whose `stalled` is set */
static volatile uint32_t req_ticks;         /* the deadlines' clock, in ticks */
static uint32_t req_seen;                   /* `kernel_ticks` at the last tick's call */
static volatile uint32_t quarantined_count; /* changed under the lock, read without it */
static uint32_t overlap_count;              /* completions with another request in flight */
/* Cumulative, for /proc/disk: quarantines made, callers released with EIO
 * by a deadline or a stalled device, and the tick of the last release, so a
 * test can require two callers to have been released on one tick. */
static uint32_t quarantine_total;
static uint32_t release_total;
static uint32_t release_tick;
static uint32_t pool_size; /* the limit: REQ_LIMIT, or rach2.blockpool=N */

/* The line of a caller that waits for room, at most one in each
 * WAIT_LOG_WINDOW of the deadlines' clock, as Linux's printk_ratelimited
 * holds back a message and counts what it held (lib/ratelimit.c): a disk
 * at its share under a load of faults makes thousands of waits a minute,
 * and a line for each went to the consoles, the network's among them,
 * under the console's lock. The line stands for every wait since the last
 * one and gives the pool's state, from which a reader tells a disk that
 * answers slowly from one that does not answer. A read started without a
 * waiter is not counted, since its wait is not logged. */
#define WAIT_LOG_WINDOW MS_TO_TICKS(5000)
static int wait_logged;           /* a wait line has been written */
static uint32_t wait_log_tick;    /* the deadlines' clock at the last line */
static uint32_t wait_waits;       /* waits begun since the last line */
static uint32_t wait_longest_us;  /* the longest wait ended since then */
static uint32_t wait_log_answers; /* `answer_total` at the last line */
static uint32_t answer_total;     /* answers to live requests, late ones too */

/* What a wait line says, chosen under `req_lock` (`wait_log_due`) and
 * written after it is let go (`wait_log`). */
struct wait_line {
    const char *why;
    uint32_t waits, answers;  /* since the last line, this wait among them */
    uint32_t ms;              /* since the last line, or since the boot */
    uint32_t longest_ms;      /* the longest wait for room that ended */
    uint32_t held, in_flight; /* the waiter's device's requests */
    uint32_t oldest_ms;       /* the age of the oldest of them in flight */
};

/* The flag of `req_take`'s `how` for a caller that does not wait for its
 * answer. */
#define REQ_TAKE_QUIET 2

/* A read started without a waiter (`done_ended`): its completion is the
 * answer's to call; the tick has claimed it, quarantining the read; the
 * tick has called it. */
#define REQ_END_NONE    0
#define REQ_END_CLAIMED 1
#define REQ_END_CALLED  2
static uint32_t device_cap; /* the most requests one device may hold */

/* Buffers of REQ_KEEP_PAGES heap pages that freed requests left, kept
 * mapped for the next request of more than a page and at most that many,
 * up to REQ_KEEP of them, in `kept_bufs[0..keep_count)`. A buffer mapped
 * for each request and unmapped after it, which flushes every processor's
 * TLB, costs more than the transfer itself under a hypervisor; Linux reads
 * into the page cache's own pages and maps none, and its mempools keep
 * freed elements in the same way (mm/mempool.c:560-561). Reclaim takes the
 * kept buffers back (`req_keep_shrink`). The list is under `req_lock`, as
 * the list of live requests is. */
#define REQ_KEEP_PAGES 32u
#define REQ_KEEP       4u
static void *kept_bufs[REQ_KEEP];
static uint32_t keep_count;
static uint32_t req_keep_shrink(struct mem_shrinker *s, uint32_t want, int may_sleep);
static struct mem_shrinker keep_shrinker =
    MEM_SHRINKER_INIT("request", req_keep_shrink, NULL, NULL);

/* The request kept back for a transfer of a page or less with a buffer, a
 * flush among them, when the heap or the DMA pool refuses one: its record
 * and its frame, taken at the first request (`reserve_make`), as Linux's
 * mempools keep elements back so that a write-back is never refused for
 * memory (mm/mempool.c). A sleeping caller that finds it in use waits for
 * its request to end, so that memory short makes a write wait and never
 * fail. `reserve_busy` while a request uses it. Under `req_lock`. */
static struct block_request *reserve_rec;
static uint8_t *reserve_page;
static int reserve_busy;

/** The deadlines' clock as it stands now: `req_ticks` and the ticks
 * `kernel_ticks` has counted since the tick's last call, which another
 * processor counts when the boot processor's tick is late. */
static uint32_t req_clock(void)
{
    return req_ticks + ((uint32_t)kernel_ticks - req_seen);
}

/** Whether `count` sectors at `lba`, at least one, lie on `device`, whose
 * size is read whole (`block_sectors`), since a disk may change size while
 * it is in use. */
static int in_range(block_device_t *device, uint64_t lba, uint64_t count)
{
    uint64_t size = device ? block_sectors(device) : 0;

    return count != 0 && lba < size && count <= size - lba;
}

/**
 * `req_lock` held. Count toward `disk-wait-ticks` the ticks request `r`,
 * leaving flight now, spent in flight since `block_request_tick` last
 * counted: from the later of `taken_tick` and that call to the clock now,
 * which the next call, finding it no longer in flight, would leave out.
 */
static void req_count_rest(const struct block_request *r)
{
    uint32_t from = (int32_t)(r->taken_tick - req_ticks) > 0 ? r->taken_tick : req_ticks;
    uint32_t now = req_clock();

    if ((int32_t)(now - from) > 0) {
        block_count_wait_ticks(now - from);
    }
}

/** Take `req_lock` with interrupts off and return the state `pool_unlock`
 * puts back. */
static uint32_t pool_lock(void)
{
    return spin_lock_irqsave(&req_lock);
}

/** Give `req_lock` back and put back the interrupt state `pool_lock`
 * returned. */
static void pool_unlock(uint32_t flags)
{
    spin_unlock_irqrestore(&req_lock, flags);
}

/**
 * The share of each device, half of the limit, is stored before the limit:
 * a caller from the USB pump may read both between the two stores, and a
 * limit with no share would refuse it.
 */
void block_request_init(void)
{
    char value[8];
    uint32_t n = REQ_LIMIT;
    uint32_t cap;
    int i;

    if (pool_size) {
        return;
    }
    if (kcmdline_value("rach2.blockpool", value, sizeof(value))) {
        uint32_t asked = 0;

        for (i = 0; value[i] >= '0' && value[i] <= '9'; i++) {
            asked = asked * 10u + (uint32_t)(value[i] - '0');
        }
        if (i == 0 || value[i] != '\0' || asked == 0 || asked > REQ_LIMIT) {
            klog(KLOG_WARN, "block", "rach2.blockpool: not a count of 1 to %d; ignored", REQ_LIMIT);
        } else {
            n = asked;
            klog(KLOG_INFO, "block", "request pool: %d slots", (int)n);
        }
    }
    if (kcmdline_value("rach2.blockdeadline", value, sizeof(value))) {
        uint32_t asked = 0;

        for (i = 0; value[i] >= '0' && value[i] <= '9'; i++) {
            asked = asked * 10u + (uint32_t)(value[i] - '0');
        }
        if (i == 0 || value[i] != '\0' || asked == 0 || asked > REQ_DEADLINE_MAX_S) {
            klog(KLOG_WARN, "block", "rach2.blockdeadline: not a count of 1 to %d seconds; ignored",
                 (int)REQ_DEADLINE_MAX_S);
        } else {
            default_deadline = asked * TICK_HZ;
            klog(KLOG_INFO, "block", "request deadline: %d s a period", (int)asked);
        }
    }
    cap = n / 2;
    if (cap == 0) {
        cap = 1;
    }
    mem_shrinker_register(&keep_shrinker);
    device_cap = cap;
    pool_size = n;
}

/** `req_lock` held. Whether `r` is on the list of live requests. */
static int req_is_live(const struct block_request *r)
{
    const struct block_request *p;

    for (p = reqs; p; p = p->next) {
        if (p == r) {
            return 1;
        }
    }
    return 0;
}

/** `req_lock` held. A kept buffer, or NULL when none is kept. */
static void *keep_take(void)
{
    return keep_count ? kept_bufs[--keep_count] : NULL;
}

/**
 * Reclaim the request pool's kept buffers until `want` frames came back.
 * Only kswapd calls this with `may_sleep`. The pool's lock is let go for each
 * buffer's free, since the heap has its own.
 */
static uint32_t req_keep_shrink(struct mem_shrinker *s, uint32_t want, int may_sleep)
{
    uint32_t pages = 0;

    (void)s;
    if (!may_sleep) {
        return 0;
    }
    while (pages < want) {
        uint32_t flags = pool_lock();
        void *buf = keep_take();

        pool_unlock(flags);
        if (!buf) {
            break;
        }
        kfree_pages(buf, REQ_KEEP_PAGES);
        pages += REQ_KEEP_PAGES;
    }
    return pages;
}

/** `req_lock` held. Take `r` off the list and give its page and record back:
 * a buffer of REQ_KEEP_PAGES to the kept ones while they are fewer than
 * REQ_KEEP, and the reserved request to the pool. */
static void req_drop(struct block_request *r)
{
    struct block_request **link;

    for (link = &reqs; *link != r; link = &(*link)->next) {
    }
    *link = r->next;
    live--;
    if (r == reserve_rec) {
        reserve_busy = 0;
        return;
    }
    if (r->frames) {
        uint32_t i, n = (r->count + BLOCK_REQ_SECTORS - 1) / BLOCK_REQ_SECTORS;

        for (i = 0; i < n; i++) {
            free_frame(r->frames[i]); /* the request's reference */
        }
        kfree(r->frames);
    } else if (r->pages == REQ_KEEP_PAGES && keep_count < REQ_KEEP) {
        kept_bufs[keep_count++] = r->page;
    } else if (r->pages > 1) {
        kfree_pages(r->page, r->pages);
    } else {
        free_kernel_frame(r->page);
    }
    kfree(r);
}

/**
 * `req_lock` held. One holder lets go: the caller when it has read the
 * answer or given up, the device when it has answered. The last one out
 * frees the request.
 */
static void req_let_go(struct block_request *r, int caller)
{
    if (caller) {
        r->held_by_caller = 0;
    } else {
        r->held_by_device = 0;
    }
    if (!r->held_by_caller && !r->held_by_device) {
        req_drop(r);
    }
}

/**
 * `req_lock` held. Take `r`, which its device has for good, off the list, so
 * that it counts against no limit; its record and its buffer, or its references
 * on its frames, are never given back, since the device stays their holder. The
 * reserved request goes the same way, and the next caller makes another
 * (`reserve_make`).
 */
static void req_lose(struct block_request *r)
{
    struct block_request **link;

    for (link = &reqs; *link != r; link = &(*link)->next) {
    }
    *link = r->next;
    live--;
    if (r == reserve_rec) {
        reserve_rec = NULL;
        reserve_page = NULL;
        reserve_busy = 0;
    }
}

/**
 * `req_lock` held. How many requests `owner` holds: in flight or quarantined.
 *
 * `owner` is the device a request is accounted to, `block_submitter` of the
 * device the request named: a stick's partition views share the stick's
 * share of the limit and its stall, since it is the stick that answers.
 */
static uint32_t device_held(const block_device_t *owner)
{
    const struct block_request *r;
    uint32_t held = 0;

    for (r = reqs; r; r = r->next) {
        if (r->owner == owner &&
            (r->state == BLOCK_REQ_IN_FLIGHT || r->state == BLOCK_REQ_QUARANTINED)) {
            held++;
        }
    }
    return held;
}

/** `req_lock` held. How many of `owner`'s requests are still in flight. */
static uint32_t device_in_flight(const block_device_t *owner)
{
    const struct block_request *r;
    uint32_t n = 0;

    for (r = reqs; r; r = r->next) {
        if (r->owner == owner && r->state == BLOCK_REQ_IN_FLIGHT) {
            n++;
        }
    }
    return n;
}

/**
 * `req_lock` held. Whether no request is in flight or answered and not yet
 * freed: every live request is quarantined, and nothing but a late answer
 * can free one.
 */
static int nothing_pending(void)
{
    const struct block_request *r;

    for (r = reqs; r; r = r->next) {
        if (r->state == BLOCK_REQ_IN_FLIGHT || r->state == BLOCK_REQ_DONE) {
            return 0;
        }
    }
    return 1;
}

/** Take the reserved request (`reserve_rec`) while the pool has none: at
 * its first request, since the boot sets the pool up before the heap
 * (`block_request_init`), and at each later one until the heap gives it.
 * `req_lock` not held. */
static void reserve_make(void)
{
    struct block_request *rec = kzalloc(sizeof(*rec));
    uint8_t *page = rec ? alloc_kernel_frame() : NULL;
    uint32_t flags = pool_lock();

    if (rec && page && !reserve_rec) { /* two first callers make one */
        reserve_rec = rec;
        reserve_page = page;
        rec = NULL;
        page = NULL;
    }
    pool_unlock(flags);
    if (rec) {
        kfree(rec);
    }
    if (page) {
        free_kernel_frame(page);
    }
}

/** `req_lock` held. Put the fresh request `r` on the list, held by its
 * caller and its device. */
static void req_link(struct block_request *r)
{
    r->held_by_caller = 1;
    r->held_by_device = 1;
    r->next = reqs;
    reqs = r;
    live++;
}

/** Whether a request for `count` sectors, into `frames` when not NULL, may
 * take the reserved request (`reserve_rec`): one of a page or less with a
 * buffer, when the pool has one. */
static int reserve_fits(uint32_t count, const uintptr_t *frames)
{
    return reserve_rec && !frames && count <= BLOCK_REQ_SECTORS;
}

/** `req_lock` held. The reserved request, fresh on the list for `count`
 * sectors, when it fits (`reserve_fits`) and no request uses it; else
 * NULL. */
static struct block_request *reserve_take(uint32_t count, const uintptr_t *frames)
{
    struct block_request *r = reserve_rec;

    if (!reserve_fits(count, frames) || reserve_busy) {
        return NULL;
    }
    k_memset(r, 0, sizeof(*r));
    r->page = reserve_page;
    r->pages = 1;
    reserve_busy = 1;
    req_link(r);
    return r;
}

/**
 * `req_lock` held. A fresh request on the list for `count` sectors, held by
 * its caller and its device, or NULL when the heap or the DMA pool has no
 * room for one. A transfer of a page or less takes a frame of the DMA pool,
 * below `HARD_MEMORY_LIMIT`, whose address every device can reach; a larger
 * one takes heap pages, which the devices that describe a buffer page by page
 * take: AHCI and NVMe, up to 2048 sectors, and USB mass storage, up to 1024.
 * One of REQ_KEEP_PAGES or fewer takes a kept buffer of REQ_KEEP_PAGES, or a
 * new one of that size, and only when the heap has none its own length.
 * One of a page or less with a buffer that the heap or the pool refuses
 * takes the reserved request when it is free (`reserve_take`).
 *
 * A read into page frames, `frames` not NULL, takes no buffer: the request
 * keeps a copy of the list, with a reference on each frame, which
 * `req_drop` gives back.
 *
 * The caller sets the generation, which rises with every request and is what
 * a late completion is matched against. It is 32 bits and wraps; a wrong
 * match would need a quarantined request still live after 4 billion others.
 */
static struct block_request *req_new(uint32_t count, const uintptr_t *frames)
{
    struct block_request *r = kzalloc(sizeof(*r));
    uint32_t pages = (count * BLOCK_SECTOR_SIZE + PAGE_SIZE - 1) / PAGE_SIZE, i;

    if (!r) {
        return reserve_take(count, frames);
    }
    if (frames) {
        r->frames = kmalloc(pages * sizeof(*r->frames));
        if (!r->frames) {
            kfree(r);
            return NULL;
        }
        for (i = 0; i < pages; i++) {
            r->frames[i] = frames[i];
            frame_ref(frames[i]);
        }
        pages = 0;
    } else if (pages <= 1) {
        r->page = (uint8_t *)alloc_kernel_frame();
        pages = 1;
    } else if (pages <= REQ_KEEP_PAGES) {
        r->page = keep_take();
        if (!r->page) {
            r->page = kalloc_pages_try(REQ_KEEP_PAGES, 0);
        }
        if (r->page) {
            pages = REQ_KEEP_PAGES;
        } else {
            r->page = kalloc_pages_try(pages, 0);
        }
    } else {
        r->page = kalloc_pages_try(pages, 0); /* the caller halves and asks again */
    }
    if (!r->page && !r->frames) {
        kfree(r);
        return reserve_take(count, frames);
    }
    r->pages = pages;
    req_link(r);
    return r;
}

/** `req_lock` held. Whether a request of `owner` fits now for a caller that
 * holds `mine` turns, 0 or 1: the pool and the owner's share each have room
 * past the requests held and the turns given to the others. */
static int turn_room(const block_device_t *owner, uint32_t mine)
{
    return live + turns_out - mine < pool_size &&
           device_held(owner) + owner->pool_turns - mine < device_cap;
}

/** `req_lock` held. Whether only a late answer could make room: requests are
 * live, none is in flight or answered (`nothing_pending`), and no turn is
 * out, whose holder takes a request or passes the turn on. */
static int pool_idle(void)
{
    return live > 0 && turns_out == 0 && nothing_pending();
}

/** `req_lock` held. Put `w`, a caller for `owner`, at the end of the list
 * with no turn. */
static void waiter_join(struct pool_waiter *w, block_device_t *owner)
{
    w->owner = owner;
    w->turn = WAITER_WAITING;
    w->next = NULL;
    w->prev = waiters_tail;
    if (waiters_tail) {
        waiters_tail->next = w;
    } else {
        waiters_head = w;
    }
    waiters_tail = w;
    owner->pool_waiting++;
    waiting_total++;
}

/** `req_lock` held. Take `w` off the list, and the turn it holds, which the
 * caller passes on with `turn_give` unless the request it took uses it. */
static void waiter_leave(struct pool_waiter *w)
{
    if (w->prev) {
        w->prev->next = w->next;
    } else {
        waiters_head = w->next;
    }
    if (w->next) {
        w->next->prev = w->prev;
    } else {
        waiters_tail = w->prev;
    }
    if (w->turn == WAITER_WAITING) {
        w->owner->pool_waiting--;
        waiting_total--;
    } else if (w->turn == WAITER_TURN) {
        w->owner->pool_turns--;
        turns_out--;
    }
}

/* How many devices whose share is full `turn_give` remembers in one pass. */
#define TURN_FULL 4

/**
 * `req_lock` held. Give a turn to each caller on the list, first come first,
 * that the pool and its device's share have room for, and wake each, adding
 * the processor to interrupt to `*cpus` for the caller's `sched_kick_cpus`
 * once the lock is given back (`wq_wake_all_deferred`). A caller whose
 * device's share is full is passed over for one behind it whose device has
 * room. Wake to look, with no turn, every caller whose device is stalled,
 * and every other caller with no room when only a late answer could make
 * room (`pool_idle`). The wake is under the lock because the queue is on
 * the caller's stack, and the caller leaves the list under it.
 */
static void turn_give(uint64_t *cpus)
{
    const block_device_t *full[TURN_FULL];
    struct pool_waiter *w;
    uint32_t nfull = 0, i, left = waiting_total;
    int idle;

    if (!left) {
        return;
    }
    idle = pool_idle();
    for (w = waiters_head; w && left; w = w->next) {
        if (w->turn != WAITER_WAITING) {
            continue;
        }
        if (live + turns_out >= pool_size && !idle && !stalled_count) {
            break; /* no room, and no caller to wake to look */
        }
        for (i = 0; i < nfull && full[i] != w->owner; i++) {
        }
        if (w->owner->stalled) {
            w->turn = WAITER_LOOK;
        } else if (i == nfull && live + turns_out < pool_size && turn_room(w->owner, 0)) {
            w->turn = WAITER_TURN;
            w->owner->pool_turns++;
            turns_out++;
        } else if (idle) {
            w->turn = WAITER_LOOK;
        } else {
            if (i == nfull && nfull < TURN_FULL && live + turns_out < pool_size) {
                full[nfull++] = w->owner;       /* a pass only lowers its room */
                left -= w->owner->pool_waiting; /* this caller and its device's after it */
            }
            continue;
        }
        w->owner->pool_waiting--;
        waiting_total--;
        left--;
        wq_wake_all_deferred(&w->wq, cpus);
    }
}

/** What a caller on the list wakes on: a turn, or a look (`turn_give`).
 * `arg` is its `struct pool_waiter`. */
static int waiter_woken(void *arg)
{
    const struct pool_waiter *w = arg;
    uint32_t flags = pool_lock();
    int woken = w->turn != WAITER_WAITING;

    pool_unlock(flags);
    return woken;
}

/** Wake the waiters for room after a completion, a freed request or a
 * quarantine: the callers on the list that room now allows (`turn_give`),
 * and every waiter on `pool_wq`. `req_lock` not held. */
static void pool_wake(void)
{
    uint64_t cpus = 0;
    uint32_t flags = pool_lock();

    turn_give(&cpus);
    pool_unlock(flags);
    sched_kick_cpus(cpus);
    wq_wake_all(&pool_wq);
}

/** What a waiter for the reserved request wakes on (`reserve_take`): the
 * request free, its device stalled, or nothing left in flight that could
 * free one. `arg` is the owner. */
static int reserve_ready(void *arg)
{
    block_device_t *owner = arg;
    uint32_t flags = pool_lock();
    int ready = owner->stalled || nothing_pending() || !reserve_busy;

    pool_unlock(flags);
    return ready;
}

/**
 * `req_lock` held. Count a wait for room on `owner`'s behalf, for the
 * reason `why`, and choose whether its line is due: the first wait, and
 * the first one WAIT_LOG_WINDOW or more after the last line. Fills `line`
 * and starts the count again when it is; returns whether it is.
 */
static int wait_log_due(const block_device_t *owner, const char *why, struct wait_line *line)
{
    const struct block_request *r;
    uint32_t now = req_clock(), ticks = now - wait_log_tick, us = timer_now_us();

    wait_waits++;
    if (wait_logged && ticks < WAIT_LOG_WINDOW) {
        return 0;
    }
    line->why = why;
    line->waits = wait_waits;
    line->answers = answer_total - wait_log_answers;
    line->ms = ticks / TICK_HZ * 1000u + ticks % TICK_HZ * 1000u / TICK_HZ;
    line->longest_ms = wait_longest_us / 1000u;
    line->held = 0;
    line->in_flight = 0;
    line->oldest_ms = 0;
    for (r = reqs; r; r = r->next) {
        if (r->owner != owner) {
            continue;
        }
        if (r->state == BLOCK_REQ_IN_FLIGHT) {
            line->held++;
            line->in_flight++;
            if ((us - r->taken_us) / 1000u > line->oldest_ms) {
                line->oldest_ms = (us - r->taken_us) / 1000u;
            }
        } else if (r->state == BLOCK_REQ_QUARANTINED) {
            line->held++;
        }
    }
    wait_logged = 1;
    wait_log_tick = now;
    wait_waits = 0;
    wait_longest_us = 0;
    wait_log_answers = answer_total;
    return 1;
}

/** Write the wait line `wait_log_due` chose, with `req_lock` let go, since
 * klog writes its consoles. */
static void wait_log(const struct wait_line *line)
{
    klog(KLOG_INFO, "block",
         "request pool: waiting for a slot: %s; %u waits and %u answers in %u ms, the longest "
         "wait %u ms; the device holds %u, %u in flight, the oldest taken %u ms ago",
         line->why, (unsigned)line->waits, (unsigned)line->answers, (unsigned)line->ms,
         (unsigned)line->longest_ms, (unsigned)line->held, (unsigned)line->in_flight,
         (unsigned)line->oldest_ms);
}

/** The deadline's period for `device`, in ticks. */
static uint32_t req_period(const block_device_t *device)
{
    return device->deadline_ticks ? device->deadline_ticks : default_deadline;
}

/** How many periods in a row `device` is waited for before a request is
 * given up. */
static uint32_t req_periods(const block_device_t *device)
{
    return device->deadline_limit ? device->deadline_limit : REQ_DEFAULT_DEADLINES;
}

/** `req_lock` held. Take `w` off the list when it is on it (`*queued`),
 * and pass on the turn it held. */
static void waiter_out(struct pool_waiter *w, int *queued, uint64_t *cpus)
{
    if (*queued) {
        waiter_leave(w);
        turn_give(cpus);
        *queued = 0;
    }
}

/** `req_lock` held. Make `w`, a caller for `owner` with no room, wait for a
 * turn: at the end of the list when it is new (`*queued` clear), or, woken
 * to look or given a turn whose room has gone, in the same place; then give
 * the turns that room allows. */
static void waiter_wait(struct pool_waiter *w, block_device_t *owner, int *queued, uint64_t *cpus)
{
    if (!*queued) {
        waiter_join(w, owner);
        *queued = 1;
    } else if (w->turn != WAITER_WAITING) {
        if (w->turn == WAITER_TURN) {
            owner->pool_turns--;
            turns_out--;
        }
        w->turn = WAITER_WAITING;
        owner->pool_waiting++;
        waiting_total++;
    }
    turn_give(cpus);
}

/**
 * `req_lock` held. Whether a caller for `owner` may take a request now: the
 * pool and the device's share have room past the requests held and the
 * turns given to others (`*room`, and `*share_taken` when the share is
 * full), and the caller holds a turn (`mine`), does not wait (`wait` clear),
 * or is not on the list (`queued` clear) with no caller of its device
 * waiting for a turn before it.
 */
static int take_allowed(const block_device_t *owner, uint32_t mine, int wait, int queued,
                        int *share_taken, int *room)
{
    *share_taken = device_held(owner) + owner->pool_turns - mine >= device_cap;
    *room = !*share_taken && live + turns_out - mine < pool_size;
    return *room && (mine || !wait || (!queued && owner->pool_waiting == 0));
}

/** `req_lock` held. Make `r`, just taken, a transfer of `count` sectors at
 * `lba` on `device`, accounted to `owner`, a write when `write` is 1. Its
 * deadline starts now, and again when its driver sends it (`sender`). */
static void req_start(struct block_request *r, block_device_t *device, block_device_t *owner,
                      int write, uint64_t lba, uint32_t count)
{
    r->device = device;
    r->owner = owner;
    r->write = write;
    r->lba = lba;
    r->owner_lba = block_submitter_lba(device, lba);
    r->refused = 0;
    r->count = count;
    r->status = -EIO;
    r->state = BLOCK_REQ_IN_FLIGHT;
    r->generation = ++next_generation;
    r->taken_tick = req_clock();
    r->deadline = r->taken_tick + req_period(device);
    r->overdue = 0;
    r->unsent = owner->sender != NULL;
    r->periods = 0;
    r->late = 0;
    r->again = 0;
    r->renewed = 0;
    r->taken_us = timer_now_us();
    r->flags = 0;
    if (!write) {
        owner->read_us = r->taken_us;
    }
}

/** Why a caller waits for room, for the log: no memory with the reserved
 * request in use (`starved`), callers of its device before it although
 * there is room (`room`), its device's share full (`share_taken`), or the
 * pool full. */
static const char *wait_why(int starved, int room, int share_taken)
{
    return starved       ? "no memory, and the reserved request is in use"
           : room        ? "callers of the device that came before it are waiting"
           : share_taken ? "the device holds its share"
                         : "the pool is full";
}

/**
 * A request to submit, taken for `device` and accounted to its submitter, or
 * NULL.
 *
 * A caller that may sleep passes `why`, and sleeps until a request is its
 * to take: on the pool's list of waiters, after the callers of its device
 * that came before it, until a turn holds room for it (`turn_give`), or for
 * the reserved request when there is no memory for one of a page or less
 * with a buffer (`reserve_take`); NULL then means the device is stalled,
 * the limit is reached with nothing in flight, so only a late answer could
 * free one, or there is no memory for a larger request or one into frames,
 * and `*why` is `-ENOMEM` for no memory and `-EIO` otherwise. A caller that
 * cannot sleep passes NULL, and NULL means no request now. A read into page
 * frames names them in `frames`, and NULL takes a buffer. `how` is 1 for a
 * write and 0 for a read, with REQ_TAKE_QUIET for a read started without a
 * waiter, whose wait for room is the pool's ordinary pace and is not
 * logged, as Linux's wait for a tag is not (block/blk-mq-tag.c). Any other
 * wait is counted for the wait line, which is written at most once in five
 * seconds (`wait_log_due`).
 */
static struct block_request *req_take(block_device_t *device, int how, uint64_t lba, uint32_t count,
                                      const uintptr_t *frames, int *why)
{
    block_device_t *owner = block_submitter(device);
    int waited = 0, wait = why != NULL, queued = 0, logged;
    uint32_t wait_from = timer_now_us();
    struct pool_waiter w;
    struct wait_line line;

    if (why) {
        *why = -EIO;
    }

    block_request_init();
    if (!reserve_rec) {
        reserve_make();
    }
    wait_queue_init(&w.wq);
    w.turn = WAITER_WAITING;
    for (;;) {
        uint32_t flags = pool_lock();
        struct block_request *r = NULL;
        uint32_t mine = queued && w.turn == WAITER_TURN;
        int share_taken, room, starved = 0;
        uint64_t cpus = 0;

        if (owner->stalled) {
            waiter_out(&w, &queued, &cpus);
            if (waited) {
                release_total++;
                release_tick = req_ticks;
            }
            pool_unlock(flags);
            sched_kick_cpus(cpus);
            klog(KLOG_WARN, "block", "device stalled: %s",
                 waited ? "waiter released with EIO" : "request refused");
            return NULL;
        }
        if (take_allowed(owner, mine, wait, queued, &share_taken, &room)) {
            r = req_new(count, frames);
            starved = !r && reserve_fits(count, frames);
            if (!r && !starved) {
                waiter_out(&w, &queued, &cpus);
                pool_unlock(flags);
                sched_kick_cpus(cpus);
                if (why) {
                    *why = -ENOMEM; /* the caller asks again at half the size */
                }
                return NULL;
            }
        }
        if (r) {
            if (queued) {
                waiter_leave(&w); /* its turn's room is the request's now */
            }
            req_start(r, device, owner, how & 1, lba, count);
            if (waited) {
                latency_span(LAT_DISK_WAIT, wait_from, r->taken_us);
                if (!(how & REQ_TAKE_QUIET) && r->taken_us - wait_from > wait_longest_us) {
                    wait_longest_us = r->taken_us - wait_from;
                }
            }
            pool_unlock(flags);
            return r;
        }
        if (!wait) {
            pool_unlock(flags);
            return NULL;
        }
        if (pool_idle()) {
            waiter_out(&w, &queued, &cpus);
            pool_unlock(flags);
            sched_kick_cpus(cpus);
            klog(KLOG_WARN, "block", "request pool stalled: %d quarantined, waiter released",
                 (int)quarantined_count);
            return NULL;
        }
        if (starved) {
            waiter_out(&w, &queued, &cpus); /* it waits for the reserved request */
        } else {
            waiter_wait(&w, owner, &queued, &cpus);
        }
        logged = !waited && !(how & REQ_TAKE_QUIET) &&
                 wait_log_due(owner, wait_why(starved, room, share_taken), &line);
        pool_unlock(flags);
        sched_kick_cpus(cpus);
        if (logged) {
            wait_log(&line);
        }
        waited = 1;
        if (starved) {
            wq_wait_event_nointr(&pool_wq, reserve_ready, owner);
        } else {
            wq_wait_event_nointr(&w.wq, waiter_woken, &w);
        }
    }
}

/**
 * `req_lock` held. The device refused `submit`, so it never held the
 * request: the caller alone lets go and the request is freed.
 */
static void req_refused(struct block_request *r)
{
    r->held_by_device = 0;
    req_let_go(r, 1);
}

/** The wait condition of a request's caller: `arg` is no longer in flight. */
static int req_done(void *arg)
{
    const struct block_request *r = arg;
    return r->state != BLOCK_REQ_IN_FLIGHT;
}

/**
 * `req_lock` held. Wake `r`'s caller if it sleeps for the answer, adding the
 * processor to interrupt to `*cpus`, which the waker passes to
 * `sched_kick_cpus` once the lock is given back (`wq_wake_all_deferred`).
 * The wake is under the lock because the queue is on the caller's stack,
 * and the caller takes it back under the lock before it returns.
 */
static void req_wake_caller(struct block_request *r, uint64_t *cpus)
{
    if (r->waiter) {
        wq_wake_all_deferred(r->waiter, cpus);
    }
}

/**
 * Sleep until `r` is no longer in flight, and count the wait the caller
 * finished, which a file lock held across it records (fs/sleeplock.h). The
 * sleep is a wait for a disk to pressure stall information (psi.h), as
 * Linux's io_schedule marks one.
 *
 * The caller sleeps on a queue on its own stack, as `submit_bio_wait`
 * declares its completion on its stack (block/bio.c:1471-1478), so that
 * only `r`'s answer or quarantine wakes it and no other caller's does. The
 * queue is published in `r->waiter` under `req_lock` before the sleep and
 * taken back under it after, and the waker wakes it under the same lock
 * (`req_wake_caller`), so the waker is done with the queue before it goes.
 * An answer before the queue is published is seen by the condition.
 */
static void req_wait(struct block_request *r)
{
    wait_queue_t done;
    uint32_t flags;
    int io;

    wait_queue_init(&done);
    flags = pool_lock();
    r->waiter = &done;
    pool_unlock(flags);
    io = psi_io_enter();
    while (!req_done(r)) {
        wq_wait_event_nointr(&done, req_done, r);
    }
    psi_io_leave(io);
    flags = pool_lock();
    r->waiter = NULL;
    pool_unlock(flags);
    current_proc->disk_waits++;
}

/**
 * One request of at most the device's `max_sectors` on a sleeping device.
 *
 * Sleeps until the completion, or until the request has passed its deadline
 * as many times as the device's periods allow. A signal does not end the
 * wait: the device owns the buffer until it answers, so the wait is the
 * uninterruptible kind, bounded by those periods instead. A quarantined
 * request is left to the late completion to free, and its caller gets
 * `-EIO`. A read's bytes are copied out with interrupts on, once the device
 * has answered and let the buffer go: up to a mebibyte, too long to hold the
 * machine's interrupts for. Returns -ENOMEM when the heap had no buffer for
 * the request, which the caller may retry smaller.
 */
static int req_run_one(block_device_t *device, int write, uint64_t lba, uint32_t count,
                       uint8_t *buffer, uint32_t req_flags)
{
    int why;
    struct block_request *r = req_take(device, write, lba, count, NULL, &why);
    uint32_t flags;
    int status;

    if (!r) {
        return why;
    }
    r->flags = req_flags;
    if (write) {
        k_memcpy(r->page, buffer, count * BLOCK_SECTOR_SIZE);
    }
    if (device->submit(device, r) != 0) {
        flags = pool_lock();
        req_refused(r);
        pool_unlock(flags);
        pool_wake();
        return -EIO;
    }
    req_wait(r);
    flags = pool_lock();
    if (r->state == BLOCK_REQ_QUARANTINED) {
        release_total++;
        release_tick = req_ticks;
        req_let_go(r, 1);
        pool_unlock(flags);
        return -EIO;
    }
    status = r->status;
    pool_unlock(flags);
    if (status == 0 && !write) {
        k_memcpy(buffer, r->page, count * BLOCK_SECTOR_SIZE);
    }
    flags = pool_lock();
    req_let_go(r, 1);
    pool_unlock(flags);
    pool_wake();
    return status;
}

int block_request(block_device_t *device, int write, uint64_t lba, uint32_t count, void *buffer)
{
    return block_request_flags(device, write, lba, count, buffer, 0);
}

static int transfer(block_device_t *device, int write, uint64_t lba, uint32_t count, void *buffer,
                    uint32_t req_flags);

/* Count a transfer of `count` sectors that took `us` microseconds in the
 * statistics of `s`, as Linux counts one in /proc/diskstats. */
static void count_transfer(struct block_stats *s, int write, uint32_t count, uint32_t us)
{
    uint32_t ms = us / 1000u;

    if (write) {
        s->writes++;
        s->write_sectors += count;
        s->write_ms += ms;
    } else {
        s->reads++;
        s->read_sectors += count;
        s->read_ms += ms;
    }
    s->busy_ms += ms;
}

/** Add `delta`, 1 or -1, to the requests in progress on `device` and on
 * `disk` under it, when that is another device. */
static void count_in_flight(block_device_t *device, block_device_t *disk, int delta)
{
    uint32_t flags = pool_lock();

    device->stats.in_flight += (uint32_t)delta;
    if (disk && disk != device) {
        disk->stats.in_flight += (uint32_t)delta;
    }
    pool_unlock(flags);
}

/** In a kernel the tests boot, stop at a write or a discard of a sector that a
 * journal keeps from its place (`bcache_journal_check`): the buffer cache has
 * left it out of its writes, and this looks at whatever comes to the disk. */
static void journal_asked(block_device_t *device, uint64_t lba, uint64_t count)
{
#if defined(RACH2_LOCKDEP) || defined(RACH2_HARNESS)
    bcache_journal_check(device, lba, count);
#else
    (void)device;
    (void)lba;
    (void)count;
#endif
}

/**
 * What a write of `req_flags` that `device` has answered owes for the writes
 * before it. One without `BLOCK_REQ_NOFLUSH` puts them on the medium too, so on
 * a disk that lost some from its cache it ends with `-EIO`, once for each view
 * (`block_restart_told`), as the flush it stands for does. A disk with no
 * `flush` answers no request before it is on the medium.
 */
static int writes_lost(block_device_t *device, uint32_t req_flags)
{
    const block_device_t *disk = block_submitter(device);

    if ((req_flags & (BLOCK_REQ_NOFLUSH | BLOCK_REQ_VOLATILE)) || !disk || !disk->flush ||
        !(disk->flags & BLOCK_WRITE_THROUGH)) {
        return 0;
    }
    return block_restart_told(device);
}

int block_request_flags(block_device_t *device, int write, uint64_t lba, uint32_t count,
                        void *buffer, uint32_t req_flags)
{
    block_device_t *disk = device ? block_physical(device) : 0;
    uint32_t start = timer_now_us();
    uint32_t flags;
    int rc;

    if (!device) {
        return -EIO;
    }
    if (write) {
        journal_asked(device, lba, count);
    }
    count_in_flight(device, disk, 1);
    rc = transfer(device, write, lba, count, buffer, req_flags);
    count_in_flight(device, disk, -1);
    if (rc == 0 && write) {
        rc = writes_lost(device, req_flags);
    }
    if (rc == 0) {
        uint32_t us = timer_now_us() - start;

        flags = pool_lock();
        count_transfer(&device->stats, write, count, us);
        if (disk && disk != device) {
            count_transfer(&disk->stats, write, count, us);
        }
        pool_unlock(flags);
    }
    return rc;
}

/**
 * One read of at most the device's `max_sectors` into the page frames
 * `frames`, on a device with `BLOCK_FRAMES`, as `req_run_one` runs a
 * request with a buffer and with no copy after it: the device fills the
 * frames themselves. A request given up on keeps its reference on each
 * frame until the late answer, so that the answer lands in pages the caller
 * has let go of but nothing else has taken. -ENOMEM when the heap had no
 * room for the request's list, which the caller may retry smaller.
 */
static int req_run_frames(block_device_t *device, uint64_t lba, uint32_t count,
                          const uintptr_t *frames)
{
    int why;
    struct block_request *r = req_take(device, 0, lba, count, frames, &why);
    uint32_t flags;
    int status;

    if (!r) {
        return why;
    }
    if (device->submit(device, r) != 0) {
        flags = pool_lock();
        req_refused(r);
        pool_unlock(flags);
        pool_wake();
        return -EIO;
    }
    req_wait(r);
    flags = pool_lock();
    if (r->state == BLOCK_REQ_QUARANTINED) {
        release_total++;
        release_tick = req_ticks;
        req_let_go(r, 1);
        pool_unlock(flags);
        return -EIO;
    }
    status = r->status;
    req_let_go(r, 1);
    pool_unlock(flags);
    pool_wake();
    return status;
}

/* The sectors from `lba` of `device` that `frame_sectors` reads. */
struct frame_sectors {
    block_device_t *device;
    uint64_t lba;
};

/** Read whole sectors of a `struct frame_sectors` into one frame, a
 * `kmap_read_fn`: `n`, or the request's error. */
static int32_t frame_sectors(void *ctx, uint8_t *to, uint32_t n, uint32_t done)
{
    const struct frame_sectors *s = (const struct frame_sectors *)ctx;
    int rc =
        block_request(s->device, 0, s->lba + done / BLOCK_SECTOR_SIZE, n / BLOCK_SECTOR_SIZE, to);

    return rc == 0 ? (int32_t)n : rc < 0 ? rc : -EIO;
}

/**
 * Read `count` sectors at `lba` of `device` into `frames` through a buffer,
 * for a device the frames cannot be given to: a buffer of the heap for up
 * to REQ_KEEP_PAGES pages at a time, whose bytes are copied into the frames,
 * or straight into each frame (`kmap_read`) when the heap has none. 0, or the
 * first error.
 */
static int read_frames_copied(block_device_t *device, uint64_t lba, uint32_t count,
                              const uintptr_t *frames)
{
    uint32_t pages = (count + BLOCK_REQ_SECTORS - 1) / BLOCK_REQ_SECTORS;
    uint32_t most = pages < REQ_KEEP_PAGES ? pages : REQ_KEEP_PAGES, i, done = 0;
    uint8_t *buf = most > 1 ? kalloc_pages_try(most, 0) : NULL;
    struct frame_sectors s;
    uint8_t *page;
    int32_t got;
    int rc = 0;

    s.device = device;
    while (rc == 0 && done < count) {
        uint32_t chunk = count - done, n, flags;

        if (buf && chunk > most * BLOCK_REQ_SECTORS) {
            chunk = most * BLOCK_REQ_SECTORS;
        } else if (!buf && chunk > BLOCK_REQ_SECTORS) {
            chunk = BLOCK_REQ_SECTORS;
        }
        n = (chunk + BLOCK_REQ_SECTORS - 1) / BLOCK_REQ_SECTORS;
        if (!buf) {
            s.lba = lba + done;
            got = kmap_read(frames[done / BLOCK_REQ_SECTORS], chunk * BLOCK_SECTOR_SIZE,
                            frame_sectors, &s);
            rc = got < 0 ? got : 0;
            done += chunk;
            continue;
        }
        rc = block_request(device, 0, lba + done, chunk, buf);
        for (i = 0; rc == 0 && i < n; i++) {
            uint32_t bytes = (chunk - i * BLOCK_REQ_SECTORS) * BLOCK_SECTOR_SIZE;

            page = kmap_cpu(frames[done / BLOCK_REQ_SECTORS + i], &flags);
            k_memcpy(page, buf + i * PAGE_SIZE, bytes < PAGE_SIZE ? bytes : PAGE_SIZE);
            kunmap_cpu(page, flags);
        }
        done += chunk;
    }
    if (buf) {
        kfree_pages(buf, most);
    }
    return rc;
}

int block_read_frames(block_device_t *device, uint64_t lba, uint32_t count, const uintptr_t *frames)
{
    block_device_t *disk = device ? block_physical(device) : 0;
    uint32_t start = timer_now_us(), most, done = 0, flags;
    int rc = 0;

    if (!in_range(device, lba, count)) {
        return -EIO;
    }
    if (!(block_flags(device) & BLOCK_FRAMES) || !device->submit ||
        (device->flags & BLOCK_CALLER_SYNC) || !kirq_enabled() || !current_proc ||
        !current_proc->in_syscall) {
        return read_frames_copied(device, lba, count, frames);
    }
    /* Whole pages a request, so that each starts on a frame of its own. */
    most = block_max_sectors(device) & ~(BLOCK_REQ_SECTORS - 1u);
    if (most == 0) {
        most = BLOCK_REQ_SECTORS;
    }
    count_in_flight(device, disk, 1);
    while (done < count) {
        uint32_t chunk = count - done > most ? most : count - done;

        rc = req_run_frames(device, lba + done, chunk, frames + done / BLOCK_REQ_SECTORS);
        if (rc == -ENOMEM && chunk > BLOCK_REQ_SECTORS) {
            most = (chunk / 2) & ~(BLOCK_REQ_SECTORS - 1u);
            most = most < BLOCK_REQ_SECTORS ? BLOCK_REQ_SECTORS : most;
            continue;
        }
        if (rc == -ENOMEM) { /* no list even for a page: through a buffer */
            rc = read_frames_copied(device, lba + done, chunk, frames + done / BLOCK_REQ_SECTORS);
        }
        if (rc != 0) {
            break;
        }
        done += chunk;
    }
    count_in_flight(device, disk, -1);
    if (rc == 0) {
        uint32_t us = timer_now_us() - start;

        flags = pool_lock();
        count_transfer(&device->stats, 0, count, us);
        if (disk && disk != device) {
            count_transfer(&disk->stats, 0, count, us);
        }
        pool_unlock(flags);
    }
    return rc;
}

/**
 * `req_lock` not held. End the read `r` started without a waiter, answered
 * or, when `quarantined`, quarantined: count it as `block_read_frames`
 * counts a read, call its completion for its frames, and let go of it for
 * its caller, so that its frames stay the request's until the completion
 * has run. A quarantined one ends with `-EIO`, even when its late answer
 * has come since the tick claimed it, and stays the device's until then.
 */
static void req_end_async(struct block_request *r, int quarantined)
{
    block_device_t *disk = block_physical(r->device);
    uint32_t flags = pool_lock(), us = timer_now_us() - r->taken_us;
    int status = quarantined ? -EIO : r->status;

    if (quarantined) {
        release_total++;
        release_tick = req_ticks;
    }
    r->device->stats.in_flight--;
    if (disk && disk != r->device) {
        disk->stats.in_flight--;
    }
    if (status == 0) {
        count_transfer(&r->device->stats, 0, r->count, us);
        if (disk && disk != r->device) {
            count_transfer(&disk->stats, 0, r->count, us);
        }
    }
    pool_unlock(flags);
    r->done_fn(r->done_arg, r->done_index, r->frames,
               (r->count + BLOCK_REQ_SECTORS - 1) / BLOCK_REQ_SECTORS, status);
    flags = pool_lock();
    req_let_go(r, 1);
    pool_unlock(flags);
}

/**
 * Submit one request of the read `block_read_frames_async` starts: `count`
 * sectors at `lba` into `frames`, whose first is frame `index` of the
 * caller's, with `done`'s completion. 0, -ENOMEM when the heap had no room
 * for the request's list, which the caller may ask again smaller, or -EIO.
 */
static int frames_async_one(block_device_t *device, uint64_t lba, uint32_t count,
                            const uintptr_t *frames, const struct block_frames_done *done,
                            uint32_t index)
{
    struct block_request *r;
    uint32_t flags;
    int why;

    r = req_take(device, REQ_TAKE_QUIET, lba, count, frames, &why);
    if (!r) {
        return why;
    }
    flags = pool_lock();
    r->done_fn = done->fn;
    r->done_arg = done->arg;
    r->done_index = done->index + index;
    pool_unlock(flags);
    count_in_flight(device, block_physical(device), 1);
    if (device->submit(device, r) != 0) {
        count_in_flight(device, block_physical(device), -1);
        flags = pool_lock();
        req_refused(r);
        pool_unlock(flags);
        pool_wake();
        return -EIO;
    }
    return 0;
}

int block_read_frames_async(block_device_t *device, uint64_t lba, uint32_t count,
                            const uintptr_t *frames, const struct block_frames_done *done)
{
    uint32_t most, started = 0;
    int rc = -EIO;

    if (!in_range(device, lba, count)) {
        return -EIO;
    }
    if (!(block_flags(device) & BLOCK_FRAMES) || !device->submit ||
        (device->flags & BLOCK_CALLER_SYNC) || !kirq_enabled() || !current_proc ||
        !current_proc->in_syscall) {
        return -EAGAIN;
    }
    most = block_max_sectors(device) & ~(BLOCK_REQ_SECTORS - 1u);
    if (most == 0) {
        most = BLOCK_REQ_SECTORS;
    }
    while (started < count) {
        uint32_t chunk = count - started > most ? most : count - started;

        rc = frames_async_one(device, lba + started, chunk, frames + started / BLOCK_REQ_SECTORS,
                              done, started / BLOCK_REQ_SECTORS);
        if (rc == -ENOMEM && chunk > BLOCK_REQ_SECTORS) {
            most = (chunk / 2) & ~(BLOCK_REQ_SECTORS - 1u);
            most = most < BLOCK_REQ_SECTORS ? BLOCK_REQ_SECTORS : most;
            continue;
        }
        if (rc != 0) {
            break;
        }
        started += chunk;
    }
    if (started == 0) {
        return rc == -ENOMEM ? -EAGAIN : rc; /* the caller reads it with a wait */
    }
    return (int)started;
}

/* The sectors `block_settle` waits for the reads of, as the device that
 * answers for them numbers them (`block_submitter_lba`). */
struct settle_span {
    block_device_t *owner;
    uint64_t lba, count;
};

/** Whether no read started without a waiter on the device of `arg`, a
 * `struct settle_span`, is in flight over its sectors. Both ranges are in
 * the answering device's numbers, whichever views named them: a request's
 * `lba` changes to the disk's in a partition's submit, so its `owner_lba`,
 * fixed before the submit, is compared. */
static int settle_clear(void *arg)
{
    const struct settle_span *s = arg;
    const struct block_request *r;
    uint32_t flags = pool_lock();
    int clear = 1;

    for (r = reqs; r && clear; r = r->next) {
        clear = !(r->done_fn && r->state == BLOCK_REQ_IN_FLIGHT && r->owner == s->owner &&
                  r->owner_lba < s->lba + s->count && s->lba < r->owner_lba + r->count);
    }
    pool_unlock(flags);
    return clear;
}

void block_settle(block_device_t *device, uint64_t lba, uint64_t count)
{
    struct settle_span s;

    s.owner = block_submitter(device);
    s.lba = block_submitter_lba(device, lba);
    s.count = count;
    while (!settle_clear(&s)) {
        wq_wait_event_nointr(&pool_wq, settle_clear, &s);
    }
}

/**
 * Whether the disk that answers for `device` still has a write, a discard or a
 * write of zeroes that was given up on and shares a sector with the `count` at
 * `lba`. A disk with many commands runs them in any order, so a newer write of
 * those sectors could be answered first and then lie under the older bytes.
 * Linux aborts such a command, or resets the controller, before it sends
 * another (drivers/scsi/scsi_error.c, nvme_timeout); here the newer write fails
 * until the older is answered. The look comes before the request is taken and
 * suffices there: whoever writes a sector again does so once the older write
 * has ended for its caller, and the count was raised before that.
 */
static int write_held(block_device_t *device, uint64_t lba, uint64_t count)
{
    const block_device_t *owner = block_submitter(device);
    struct block_request *r;
    uint32_t flags;
    int logged = 0;

    if (quarantined_count == 0) {
        return 0;
    }
    lba = block_submitter_lba(device, lba);
    flags = pool_lock();
    for (r = reqs; r; r = r->next) {
        if (r->state == BLOCK_REQ_QUARANTINED && r->owner == owner && r->write &&
            !(r->flags & BLOCK_REQ_FLUSH) && r->owner_lba < lba + count &&
            lba < r->owner_lba + r->count) {
            logged = !r->refused;
            r->refused = 1;
            break;
        }
    }
    pool_unlock(flags);
    if (logged) {
        klog(KLOG_WARN, "block", "write refused: the disk may still write its sectors");
    }
    return r != NULL;
}

/* ---- several writes at once ---- */

int block_writes_open(struct block_writes *set, block_device_t *device)
{
    k_memset(set, 0, sizeof(*set));
    set->device = device;
    wait_queue_init(&set->wq);
    return device->submit && !(block_flags(device) & BLOCK_FAULT_SAFE) &&
           !(device->flags & BLOCK_CALLER_SYNC) && kirq_enabled() && current_proc &&
           current_proc->in_syscall;
}

int block_writes_begin(struct block_writes *set, uint64_t lba, uint32_t count, uint8_t **data)
{
    struct block_request *r;
    int place = 0, why = -EAGAIN;

    if (!in_range(set->device, lba, count) || write_held(set->device, lba, count)) {
        return -EIO;
    }
    if (set->n == BLOCK_WRITES_MOST) {
        return -EAGAIN;
    }
    r = req_take(set->device, 1, lba, count, NULL, set->n ? NULL : &why);
    if (!r) {
        return why;
    }
    while (set->out[place]) {
        place++;
    }
    set->out[place] = r;
    set->n++;
    *data = r->page;
    return place;
}

/* The set's queue is the request's from before the submit, since the answer may
 * come within it. */
int block_writes_send(struct block_writes *set, int place, uint32_t req_flags)
{
    struct block_request *r = set->out[place];
    block_device_t *device = set->device, *disk = block_physical(device);
    uint32_t flags;

    journal_asked(device, r->lba, r->count);
    flags = pool_lock();
    r->flags = req_flags;
    r->waiter = &set->wq;
    pool_unlock(flags);
    count_in_flight(device, disk, 1);
    if (device->submit(device, r) == 0) {
        return 0;
    }
    count_in_flight(device, disk, -1);
    flags = pool_lock();
    r->waiter = NULL;
    req_refused(r);
    pool_unlock(flags);
    pool_wake();
    set->out[place] = NULL;
    set->n--;
    return -EIO;
}

/** The place of a write of `set` that is no longer in flight, or -1. */
static int writes_answered(const struct block_writes *set)
{
    int i;

    for (i = 0; i < BLOCK_WRITES_MOST; i++) {
        if (set->out[i] && req_done(set->out[i])) {
            return i;
        }
    }
    return -1;
}

/** What a caller with writes out sleeps for. `arg` is its set. */
static int writes_ready(void *arg)
{
    return writes_answered(arg) >= 0;
}

/* The sleep is a wait for a disk, as `req_wait`'s is, and the write is counted
 * as `block_request_flags` counts one. */
int block_writes_end(struct block_writes *set, int wait, int *status)
{
    block_device_t *device = set->device, *disk = block_physical(device);
    int place = writes_answered(set);
    struct block_request *r;
    uint32_t flags, us, req_flags;

    if (place < 0 && wait && set->n > 0) {
        int io = psi_io_enter();

        while ((place = writes_answered(set)) < 0) {
            wq_wait_event_nointr(&set->wq, writes_ready, set);
        }
        psi_io_leave(io);
        current_proc->disk_waits++;
    }
    if (place < 0) {
        return -1;
    }
    r = set->out[place];
    set->out[place] = NULL;
    set->n--;
    count_in_flight(device, disk, -1);
    flags = pool_lock();
    r->waiter = NULL;
    us = timer_now_us() - r->taken_us;
    *status = r->state == BLOCK_REQ_DONE ? r->status : -EIO;
    req_flags = r->flags;
    if (r->state == BLOCK_REQ_QUARANTINED) {
        release_total++;
        release_tick = req_ticks;
    } else if (*status == 0) {
        count_transfer(&device->stats, 1, r->count, us);
        if (disk && disk != device) {
            count_transfer(&disk->stats, 1, r->count, us);
        }
    }
    req_let_go(r, 1);
    pool_unlock(flags);
    pool_wake();
    if (*status == 0) {
        *status = writes_lost(device, req_flags);
    }
    return place;
}

/**
 * Whether a caller outside a system call may still call a device that sleeps
 * its caller (`BLOCK_CALLER_SYNC`): only the boot, before the scheduler is
 * on, when no other context runs, so that nothing the device's chain waits
 * for can be held by another and nothing in it sleeps. It reaches the device
 * below by the same rules as any caller that cannot sleep. That is how the
 * boot mounts a root from an image file and loads /sbin/init from it
 * (`rach2.rootimage=`).
 */
static int caller_sync_in_place(void)
{
    return !sched_is_enabled();
}

/**
 * The transfer of a device that sleeps its caller and answers in the same
 * call, `BLOCK_CALLER_SYNC`, which is called directly and takes no request.
 * On a `BLOCK_WRITE_THROUGH` one, a write without `BLOCK_REQ_NOFLUSH` is
 * followed by the device's flush in the same call.
 */
static int transfer_caller_sync(block_device_t *device, int write, uint64_t lba, uint32_t count,
                                void *buffer, uint32_t req_flags)
{
    int rc;

    if (!kirq_enabled() || !current_proc || !current_proc->in_syscall) {
        if (!caller_sync_in_place()) {
            k_panic("block: a sleeping device was reached outside syscall context");
        }
    } else {
        current_proc->disk_waits++; /* the device sleeps the caller in the call */
    }
    if (!write) {
        return device->read ? device->read(device, lba, count, buffer) : -EIO;
    }
    rc = device->write ? device->write(device, lba, count, buffer) : -EIO;
    if (rc == 0 && (device->flags & BLOCK_WRITE_THROUGH) && !(req_flags & BLOCK_REQ_NOFLUSH)) {
        rc = device->flush(device, 0);
    }
    return rc;
}

/**
 * The most sectors the next request of a write of `req_flags` to `device`
 * may carry, of `most`: VOLATILE_SHORT for a volatile write to a disk that
 * runs one command at a time (`one_at_a_time`) while the disk that
 * answers for `device` has had a read in the last READ_RECENT_US, as Linux's
 * writeback throttling lowers the depth of background writes while reads
 * wait (block/blk-wbt.c), and `most` otherwise. Such a disk makes a read
 * wait for the whole write before it: 17 ms for swap's 1 MiB at 60 MB/s,
 * about 2 ms for 128 KiB. In case 3's guest so throttled, with one command
 * at a time, the sshd-auth of a login lived 4.6 s at the median, 3.4 s of
 * it in 590 such reads. A disk with queued commands runs the read beside
 * the write, and the write keeps its length.
 */
static uint32_t volatile_most(block_device_t *device, uint32_t req_flags, uint32_t most)
{
    block_device_t *owner = block_submitter(device);
    uint32_t flags, since;

    if (!(req_flags & BLOCK_REQ_VOLATILE) || most <= VOLATILE_SHORT || !owner->one_at_a_time) {
        return most;
    }
    flags = pool_lock();
    since = timer_now_us() - owner->read_us;
    pool_unlock(flags);
    return since < READ_RECENT_US ? VOLATILE_SHORT : most;
}

/**
 * The transfer of a `BLOCK_FAULT_SAFE` device, whose vtable moves the data in
 * the call from any context, in calls of at most its `max_sectors`. A volatile
 * write goes through `write_cached` where the device has one.
 */
static int transfer_fault_safe(block_device_t *device, int write, uint64_t lba, uint32_t count,
                               uint8_t *bytes, uint32_t req_flags)
{
    uint32_t most = block_max_sectors(device);
    int cached = write && (req_flags & BLOCK_REQ_VOLATILE) && device->write_cached;

    while (count > 0) {
        uint32_t chunk = count > most ? most : count;
        int rc = cached  ? device->write_cached(device, lba, chunk, bytes)
                 : write ? device->write(device, lba, chunk, bytes)
                         : device->read(device, lba, chunk, bytes);

        if (rc != 0) {
            return rc;
        }
        lba += chunk;
        bytes += chunk * BLOCK_SECTOR_SIZE;
        count -= chunk;
    }
    return 0;
}

/**
 * `block_request_flags` without the counting: choose the path by the
 * device's flags. A device that sleeps its caller and answers in the same
 * call takes no request, since the device under it takes one while it
 * waits, and two requests for one transfer can fill the pool with callers
 * waiting on each other. A caller outside a system call, such as a page
 * fault with interrupts off, polls a `BLOCK_POLLABLE` device; any other
 * sleeping device reached there stops the kernel.
 */
static int transfer(block_device_t *device, int write, uint64_t lba, uint32_t count, void *buffer,
                    uint32_t req_flags)
{
    uint8_t *bytes = buffer;
    uint32_t most;

    if (!in_range(device, lba, count) || (write && write_held(device, lba, count))) {
        return -EIO;
    }
    if (block_flags(device) & BLOCK_FAULT_SAFE) {
        return transfer_fault_safe(device, write, lba, count, bytes, req_flags);
    }
    if (req_flags & BLOCK_REQ_VOLATILE) {
        req_flags |= BLOCK_REQ_NOFLUSH;
    }
    if (device->flags & BLOCK_CALLER_SYNC) {
        return transfer_caller_sync(device, write, lba, count, buffer, req_flags);
    }
    if (!device->submit) {
        return -EIO;
    }
    if (!kirq_enabled() || !current_proc || !current_proc->in_syscall) {
        if (block_flags(device) & BLOCK_POLLABLE) {
            if (write) {
                return device->write(device, lba, count, buffer);
            }
            return device->read(device, lba, count, buffer);
        }
        k_panic("block: a sleeping device was reached outside syscall context");
    }
    most = block_max_sectors(device);
    while (count > 0) {
        uint32_t piece = write ? volatile_most(device, req_flags, most) : most;
        uint32_t chunk = count > piece ? piece : count;
        int rc = req_run_one(device, write, lba, chunk, bytes, req_flags);

        if (rc == -ENOMEM && chunk > BLOCK_REQ_SECTORS) {
            most = chunk / 2 < BLOCK_REQ_SECTORS ? BLOCK_REQ_SECTORS : chunk / 2;
            continue;
        }
        if (rc != 0) {
            return rc;
        }
        lba += chunk;
        bytes += chunk * BLOCK_SECTOR_SIZE;
        count -= chunk;
    }
    return 0;
}

/**
 * `block_flush` on `device`, the submitter. A caller outside a system call,
 * such as a page fault writing through the page cache with interrupts off,
 * flushes a `BLOCK_POLLABLE` disk by polling.
 */
static int flush_device(block_device_t *device)
{
    struct block_request *r;
    uint32_t flags;
    int status;

    if (block_flush_skips(device)) {
        return 0; /* every write it answered was flushed before the answer */
    }
    if (!kirq_enabled() || !current_proc || !current_proc->in_syscall) {
        if ((block_flags(device) & BLOCK_POLLABLE) ||
            ((device->flags & BLOCK_CALLER_SYNC) && caller_sync_in_place())) {
            return device->flush(device, 0);
        }
        k_panic("block: a sleeping device was reached outside syscall context");
    }
    if (device->flags & BLOCK_CALLER_SYNC) {
        current_proc->disk_waits++;
        return device->flush(device, 0); /* answers in this call, no request */
    }
    r = req_take(device, 1, 0, 1, NULL, &status);
    if (!r) {
        return status;
    }
    r->flags = BLOCK_REQ_FLUSH;
    if (device->flush(device, r) != 0) {
        flags = pool_lock();
        req_refused(r);
        pool_unlock(flags);
        pool_wake();
        return -EIO;
    }
    req_wait(r);
    flags = pool_lock();
    if (r->state == BLOCK_REQ_QUARANTINED) {
        release_total++;
        release_tick = req_ticks;
        req_let_go(r, 1);
        pool_unlock(flags);
        return -EIO;
    }
    status = r->status;
    req_let_go(r, 1);
    pool_unlock(flags);
    pool_wake();
    return status;
}

int block_flush(block_device_t *device)
{
    block_device_t *disk = block_submitter(device);
    int rc = 0, told;

    if (!disk || !disk->flush) {
        return 0; /* nothing of its own to flush */
    }
    if (!block_flush_skips(disk)) {
        rc = flush_device(disk);
    }
    told = block_restart_told(device); /* after it, for a restart in the flush */
    return rc != 0 ? rc : told;
}

/**
 * One discard or write of zeroes of `count` sectors at `lba` of `device`,
 * the submitter, as `flag` says (`BLOCK_REQ_DISCARD` or `BLOCK_REQ_ZEROES`):
 * a request of a page, whose buffer the device does not touch, taken and
 * waited for as a flush is (`flush_device`). Returns 0 or a negative errno.
 */
static int discard_one(block_device_t *device, uint64_t lba, uint32_t count, uint32_t flag)
{
    struct block_request *r;
    uint32_t flags;
    int status;

    r = req_take(device, 1, lba, 1, NULL, &status);
    if (!r) {
        return status;
    }
    r->count = count;
    r->flags = flag;
    if (device->submit(device, r) != 0) {
        flags = pool_lock();
        req_refused(r);
        pool_unlock(flags);
        pool_wake();
        return -EIO;
    }
    req_wait(r);
    flags = pool_lock();
    if (r->state == BLOCK_REQ_QUARANTINED) {
        release_total++;
        release_tick = req_ticks;
        req_let_go(r, 1);
        pool_unlock(flags);
        return -EIO;
    }
    status = r->status;
    req_let_go(r, 1);
    pool_unlock(flags);
    pool_wake();
    return status;
}

/**
 * Write zeroes over `count` sectors at `lba` of `device` with ordinary
 * writes, as Linux's `__blkdev_issue_zero_pages` does on a device that
 * cannot write zeroes itself: a zeroed buffer of up to 32 pages, from the
 * heap, or a page when the heap has no run that long, written again and
 * again, the last write durable.
 */
static int zero_pages(block_device_t *device, uint64_t lba, uint64_t count)
{
    uint32_t pages = count >= 256u ? 32u : (uint32_t)((count + 7u) / 8u);
    uint8_t *buf = kalloc_pages_try(pages, 0);
    int rc = 0;

    if (!buf) {
        pages = 1;
        buf = kalloc_pages_try(1, 0);
        if (!buf) {
            return -ENOMEM;
        }
    }
    k_memset(buf, 0, pages * PAGE_SIZE);
    while (count > 0 && rc == 0) {
        uint32_t n = count > pages * 8u ? pages * 8u : (uint32_t)count;

        rc = block_request_flags(device, 1, lba, n, buf, count > n ? BLOCK_REQ_NOFLUSH : 0);
        lba += n;
        count -= n;
    }
    kfree_pages(buf, pages);
    return rc;
}

int block_discard(block_device_t *device, uint64_t lba, uint64_t count, int zeroes)
{
    block_device_t *dev = block_submitter(device);
    uint32_t most;
    int rc;

    if (!device || !dev || count == 0) {
        return count == 0 ? 0 : -EIO;
    }
    if (!in_range(device, lba, count) || write_held(device, lba, count)) {
        return -EIO;
    }
    journal_asked(device, lba, count);
    most = zeroes ? dev->max_zeroes : dev->max_discard;
    if (!dev->submit || most == 0 || (block_flags(dev) & BLOCK_FAULT_SAFE)) {
        if (zeroes) {
            return zero_pages(device, lba, count);
        }
        return -EOPNOTSUPP;
    }
    if (!kirq_enabled() || !current_proc || !current_proc->in_syscall) {
        return -EOPNOTSUPP;
    }
    lba = block_submitter_lba(device, lba);
    while (count > 0) {
        uint32_t n = count > most ? most : (uint32_t)count;

        rc = discard_one(dev, lba, n, zeroes ? BLOCK_REQ_ZEROES : BLOCK_REQ_DISCARD);
        if (rc == -EOPNOTSUPP && zeroes) {
            return zero_pages(dev, lba, count); /* the device refused it after all */
        }
        if (rc != 0) {
            return rc;
        }
        lba += n;
        count -= n;
    }
    return 0;
}

struct block_request *block_request_begin(block_device_t *device, uint64_t lba, uint32_t count,
                                          uint32_t *generation)
{
    struct block_request *r;
    uint32_t flags;

    if (!device || !device->submit || count > block_max_sectors(device) ||
        !in_range(device, lba, count)) {
        return NULL;
    }
    r = req_take(device, 0, lba, count, NULL, NULL);
    if (!r) {
        return NULL;
    }
    *generation = r->generation;
    if (device->submit(device, r) != 0) {
        flags = pool_lock();
        req_refused(r);
        pool_unlock(flags);
        pool_wake();
        return NULL;
    }
    return r;
}

int block_request_ended(struct block_request *r, uint32_t generation, void *buffer, int *status)
{
    uint32_t flags = pool_lock();

    if (r->state == BLOCK_REQ_IN_FLIGHT && r->generation == generation) {
        pool_unlock(flags);
        return 0;
    }
    if (r->state != BLOCK_REQ_DONE || r->generation != generation) {
        req_let_go(r, 1);
        pool_unlock(flags);
        *status = -EIO;
        return 1;
    }
    *status = r->status;
    if (r->status == 0) {
        k_memcpy(buffer, r->page, r->count * BLOCK_SECTOR_SIZE);
    }
    req_let_go(r, 1);
    pool_unlock(flags);
    pool_wake();
    return 1;
}

/**
 * End `request`, of generation `generation`, with `status` for its caller. The
 * device lets go of it, or with `lost` keeps it for good (`req_lose`).
 *
 * A request freed since the device captured its address is not on the list,
 * and one made since at the same address has a generation of its own: the
 * completion is stale either way. A late answer to a quarantined request
 * clears its device's stall. A completion that finds another request in
 * flight is counted for `disk-overlaps`, which a test reads to show that one
 * device's queue did not wait on another's. An answer wakes its own caller
 * alone (`req_wake_caller`), and the waiters for room in the pool. The late
 * answer to a read started without a waiter calls no completion: the tick
 * claimed that call when it quarantined the read, and the caller's hold,
 * which the call lets go, keeps the request until then. A lost request that was
 * quarantined clears the stall too, since its driver answers for the device at
 * once from then on.
 */
static void request_end(struct block_request *request, uint32_t generation, int status, int lost)
{
    uint32_t flags = pool_lock();
    int answered = 0, async;
    uint32_t overdue;
    uint64_t cpus = 0;

    if (!request || !req_is_live(request) || request->generation != generation) {
        pool_unlock(flags);
        klog(KLOG_WARN, "block", "completion dropped: stale generation");
        return;
    }
    answer_total++;
    if (request->state == BLOCK_REQ_QUARANTINED) {
        quarantined_count--;
        if (request->owner->stalled) {
            request->owner->stalled = 0;
            stalled_count--;
            answered = 1;
        }
        request->state = BLOCK_REQ_DONE;
        if (lost) {
            req_lose(request);
        } else {
            req_let_go(request, 0);
        }
        pool_unlock(flags);
        if (!lost) {
            klog(KLOG_INFO, "block", "late completion: quarantined slot freed");
        }
        if (answered && !lost) {
            klog(KLOG_INFO, "block", "device answered: stall cleared");
        }
        pool_wake();
        return;
    }
    if (request->state != BLOCK_REQ_IN_FLIGHT) {
        pool_unlock(flags);
        return;
    }
    request->status = status;
    request->state = BLOCK_REQ_DONE;
    req_wake_caller(request, &cpus);
    req_count_rest(request);
    latency_span(LAT_DISK, request->taken_us, timer_now_us());
    {
        const struct block_request *r;

        for (r = reqs; r; r = r->next) {
            if (r != request && r->state == BLOCK_REQ_IN_FLIGHT) {
                overlap_count++;
                break;
            }
        }
    }
    overdue = request->overdue;
    async = request->done_fn != NULL;
    if (lost) {
        req_lose(request);
    } else {
        req_let_go(request, 0);
    }
    pool_unlock(flags);
    sched_kick_cpus(cpus);
    if (async) {
        req_end_async(request, 0); /* the caller's hold keeps it */
    }
    if (overdue && !lost) {
        klog(KLOG_INFO, "block", "late answer: taken after %d deadlines", (int)overdue);
    }
    pool_wake();
}

void block_request_complete(struct block_request *request, uint32_t generation, int status)
{
    request_end(request, generation, status, 0);
}

void block_request_lost(struct block_request *request, uint32_t generation)
{
    request_end(request, generation, -EIO, 1);
}

int block_device_holds(block_device_t *device)
{
    uint32_t flags = pool_lock();
    const struct block_request *r;
    int held = 0;

    for (r = reqs; r; r = r->next) {
        if (r->device == device &&
            (r->state == BLOCK_REQ_IN_FLIGHT || r->state == BLOCK_REQ_QUARANTINED ||
             (r->done_fn && r->held_by_caller))) {
            held++;
        }
    }
    pool_unlock(flags);
    return held;
}

/**
 * `req_lock` held. A device holding requests with none of them in flight has
 * stopped answering: it is marked stalled, once, so its waiters are
 * released and its later callers refused until a late answer clears it.
 * Returns how many devices were marked by this tick.
 */
static int mark_stalled(void)
{
    const struct block_request *r;
    int marked = 0;

    for (r = reqs; r; r = r->next) {
        block_device_t *owner = r->owner;

        if (r->state != BLOCK_REQ_QUARANTINED || owner->stalled) {
            continue;
        }
        if (device_in_flight(owner) == 0) {
            owner->stalled = 1;
            stalled_count++;
            marked++;
        }
    }
    return marked;
}

uint32_t block_overlaps(void)
{
    return overlap_count;
}

uint32_t block_in_flight(void)
{
    uint32_t flags = pool_lock();
    const struct block_request *r;
    uint32_t n = 0;

    for (r = reqs; r; r = r->next) {
        if (r->state == BLOCK_REQ_IN_FLIGHT) {
            n++;
        }
    }
    pool_unlock(flags);
    return n;
}

uint32_t block_quarantines(void)
{
    return quarantine_total;
}

uint32_t block_releases(void)
{
    return release_total;
}

uint32_t block_release_tick(void)
{
    return release_tick;
}

/**
 * `req_lock` held. Whether `r` waits in its driver's queue behind a request
 * that is out and still waited for. Behind one that was given up on it does
 * not, so that it ends too when the driver never gets to it.
 */
static int behind_another(const struct block_request *r)
{
    const struct block_request *other;

    if (!r->unsent) {
        return 0;
    }
    for (other = reqs; other; other = other->next) {
        if (other->state == BLOCK_REQ_IN_FLIGHT && !other->unsent &&
            other->owner->sender == r->owner->sender) {
            return 1;
        }
    }
    return 0;
}

/** `req_lock` held. Whether a period of `r`'s deadline is over, in which case
 * it is counted, the next begins now, and a device with a `late` is to be told,
 * counted in `*late`. A request given up on has periods too, until its answer.
 * One that waits behind another has none, and is looked at a period later. */
static int period_over(struct block_request *r, int *late)
{
    if ((int32_t)(req_ticks - r->deadline) < 0) {
        return 0;
    }
    r->deadline = req_ticks + req_period(r->device);
    if (behind_another(r)) {
        return 0;
    }
    r->periods++;
    if (r->owner->late) {
        r->late = 1;
        ++*late;
    }
    return 1;
}

/**
 * Begin the periods of each request in flight on `device` again, which was just
 * reset and has the commands anew, or has yet to get them: a request has all of
 * them once more, however long the reset took, and gets them so once, so that
 * it still ends when the device answers nothing.
 */
static void renew(const block_device_t *device)
{
    struct block_request *r;
    uint32_t flags = pool_lock();

    for (r = reqs; r; r = r->next) {
        if (r->owner == device && r->state == BLOCK_REQ_IN_FLIGHT && !r->renewed) {
            r->renewed = 1;
            r->overdue = 0;
            r->deadline = req_clock() + req_period(r->device);
        }
    }
    pool_unlock(flags);
}

/**
 * Tell each device a request of which has just passed a period unanswered, once
 * for all of its requests (`late` in block.h). The pool's lock is let go for
 * the call, in which the device may complete requests, so the list is read
 * again after it. From the tick, with interrupts off.
 */
static void tell_late(void)
{
    for (;;) {
        block_device_t *device = NULL;
        struct block_request *r;
        uint32_t flags = pool_lock();

        for (r = reqs; r; r = r->next) {
            if (r->late && (!device || r->owner == device)) {
                device = r->owner;
                r->late = 0;
            }
        }
        pool_unlock(flags);
        if (!device) {
            return;
        }
        if (device->late(device)) {
            renew(device);
        }
    }
}

/**
 * Give up on each request in flight whose last period is over: it is
 * quarantined, and its caller, or its completion, is told. From the tick, with
 * interrupts off, once the devices have been told of the period (`tell_late`),
 * so that one that answers a request then, or is reset for it, is in time.
 */
static void give_up(void)
{
    struct block_request *r;
    uint32_t flags = pool_lock();
    int quarantined = 0;
    int stalled = 0;
    uint64_t cpus = 0;

    for (r = reqs; r; r = r->next) {
        if (r->state != BLOCK_REQ_IN_FLIGHT || r->overdue < req_periods(r->device)) {
            continue;
        }
        r->state = BLOCK_REQ_QUARANTINED;
        if (r->done_fn) {
            r->done_ended = REQ_END_CLAIMED; /* a late answer may come at once */
        }
        req_wake_caller(r, &cpus);
        quarantined_count++;
        quarantine_total++;
        quarantined++;
    }
    if (quarantined) {
        stalled = mark_stalled();
    }
    pool_unlock(flags);
    sched_kick_cpus(cpus);
    if (!quarantined) {
        return;
    }
    klog(KLOG_WARN, "block", "request deadline: %d slots quarantined", quarantined);
    if (stalled) {
        klog(KLOG_WARN, "block", "device stalled: every slot it holds is past its deadline");
    }
    for (;;) {
        flags = pool_lock();
        for (r = reqs; r; r = r->next) {
            if (r->done_ended == REQ_END_CLAIMED) {
                r->done_ended = REQ_END_CALLED;
                break;
            }
        }
        pool_unlock(flags);
        if (!r) {
            break;
        }
        req_end_async(r, 1);
    }
    pool_wake();
}

/**
 * Every tick a request spends in flight is counted as a wait tick, whether a
 * caller sleeps for it or the USB pump left it running, here or, for the ticks
 * since the last call, at its completion (`req_count_rest`); the suites bound
 * that count on every device. A request quarantined keeps its generation, so
 * the late completion still matches it. The clock advances by the ticks counted
 * since the last call, not by one a call: a late interrupt of the boot
 * processor's tick counts several ticks (`timer_own_work`, kernel.c). A
 * request taken between two calls counts only the ticks since it was taken,
 * read from the clock as `req_clock` gives it then. The clock of a guest that
 * stood, or whose host slept, moves on by minutes in one call, in which the
 * device could not answer: a request's next period begins at the call that
 * finds the last one over, so that such a call takes one period of it and not
 * all.
 */
void block_request_tick(void)
{
    struct block_request *r;
    uint32_t flags = pool_lock();
    uint32_t now = (uint32_t)kernel_ticks, passed = now - req_seen;
    int overdue = 0;
    int late = 0;
    int last = 0;

    req_seen = now;
    req_ticks += passed;
    for (r = reqs; r; r = r->next) {
        if (r->state == BLOCK_REQ_QUARANTINED) {
            (void)period_over(r, &late);
        }
        if (r->state != BLOCK_REQ_IN_FLIGHT) {
            continue;
        }
        block_count_wait_ticks(req_ticks - r->taken_tick < passed ? req_ticks - r->taken_tick
                                                                  : passed);
        if (!period_over(r, &late)) {
            continue;
        }
        r->overdue++;
        if (r->overdue < req_periods(r->device)) {
            overdue++;
        } else {
            last++;
        }
    }
    pool_unlock(flags);
    if (overdue) {
        klog(KLOG_WARN, "block", "request overdue: %d past a deadline, still waited for", overdue);
    }
    if (late) {
        tell_late();
    }
    if (last) {
        give_up();
    }
}

/** Begin the periods of `request` now, `unsent` or not. */
static void begin_periods(struct block_request *request, int unsent)
{
    uint32_t flags = pool_lock();

    request->unsent = unsent;
    request->overdue = 0;
    request->deadline = req_clock() + req_period(request->device);
    pool_unlock(flags);
}

void block_request_sent(struct block_request *request)
{
    begin_periods(request, 0);
}

void block_request_returned(struct block_request *request)
{
    begin_periods(request, request->owner->sender != NULL);
}

/** Return the next service deadline for the stopped idle tick. */
uint32_t block_request_idle_ticks(void)
{
    struct block_request *r;
    uint32_t wait = TICK_HZ, flags = pool_lock();
    uint32_t now = req_clock();

    for (r = reqs; r; r = r->next) {
        if (r->state == BLOCK_REQ_IN_FLIGHT) {
            IDLE_TIMER_MIN(wait, r->deadline, now);
        }
    }
    pool_unlock(flags);
    return wait;
}
