/*
 * memory.c: the memory controller, which charges each group the user frames
 * its processes are given and the slots of swap its pages take, has a group at
 * its memory.max give pages of files back and send others to swap, and ends a
 * victim inside the group once neither has room, as Linux's mm/memcontrol.c.
 */

#include "controllers.h"

#include "../../fs/cgroup2/cgroup2.h"
#include "../../lib/kerrno.h"
#include "../../lib/kirq.h"
#include "../../lib/spinlock.h"
#include "../../mm/filemap.h"
#include "../../mm/kheap.h"
#include "../../mm/lru.h"
#include "../../mm/paging.h"
#include "../../mm/pressure.h"
#include "../../mm/zswap.h"
#include "../../arch/arch.h"
#include "../../klog.h"
#include "../../timer.h"
#include "../process.h"
#include "../sched.h"
#include "../percpu.h"
#include "../tgroup.h"
#include "../wait_queue.h"

/* The most groups that may have memory records at once; ids are 1 to
 * MEMCG_IDS - 1, and fit the frame allocator's 16-bit charges. */
#define MEMCG_IDS 16384u

/* The pages a reclaim at a group's memory.max asks for: those of a refused
 * fault, SWAP_CLUSTER_MAX, and for a write of the limit what the charge is over
 * it and RECLAIM_BATCH more, up to RECLAIM_MOST; and how long the reclaims that
 * find nothing wait for pages that a short wait gives (`mem_reclaim_busy`), a
 * second, as the machine's own before a victim (OOM_STALL_TICKS). */
#define FAULT_PAGES   32u
#define RECLAIM_BATCH 256u
#define RECLAIM_MOST  65536u
#define BUSY_TICKS    TICK_HZ

/* MAX_RECLAIM_RETRIES (mm/internal.h): the reclaims that find nothing, after
 * the first such one, before a process sleeps for its group's memory.high or a
 * victim is ended for its memory.max. */
#define RECLAIM_RETRIES 16

/* The rounds a reclaim at a memory.max goes on for, at most, in which something
 * moved each time and the charge never fell below what it had been: twice the
 * frames the swap writer's ring holds, each of which a round may wait for. Only
 * a frame whose slot's writes fail, beside others whose do not, takes so
 * many. */
#define ROUNDS_MOST 4096u

/* The compressed pages, at most, that a reclaim looks at for each MEM_POOLED
 * frames that it asks of a group's lists: 8 for each. */
#define POOLED_MOST (8u * MEM_POOLED)

/* Linux's memory.high penalty (mm/memcontrol.c): the overage's fixed
 * point, the scaling of its square into ticks, the charge batch a
 * process's own share is counted against, the longest sleep, two seconds,
 * and the shortest worth taking, a hundredth of a second; and the pages each
 * reclaim after the first asks for, SWAP_CLUSTER_MAX. */
#define DELAY_PRECISION_SHIFT 20
#define DELAY_SCALING_SHIFT   14
#define CHARGE_BATCH          64u
#define HIGH_DELAY_MOST       (2u * TICK_HZ)
#define HIGH_DELAY_LEAST      (TICK_HZ / 100u)
#define HIGH_RETRY_PAGES      32u

/* memory.events, in the order the file gives them, then the counts of
 * memory.swap.events. */
#define EV_LOW            0
#define EV_HIGH           1
#define EV_MAX            2
#define EV_OOM            3
#define EV_OOM_KILL       4
#define EV_OOM_GROUP_KILL 5
#define EV_FILE           6 /* the events of memory.events */
#define EV_SWAP_HIGH      6
#define EV_SWAP_MAX       7
#define EV_SWAP_FAIL      8
#define EV_COUNT          9

/* The bits of a record's `changed`: memory.events, memory.events.local,
 * memory.swap.events. */
#define CH_EVENTS 0x1u
#define CH_LOCAL  0x2u
#define CH_SWAP   0x4u

/* The counts and limits `value_read` and `limit_write` name. */
#define V_CURRENT      0
#define V_PEAK         1
#define V_MAX          2
#define V_HIGH         3
#define V_LOW          4
#define V_MIN          5
#define V_SWAP_CURRENT 6
#define V_SWAP_PEAK    7
#define V_SWAP_MAX     8
#define V_SWAP_HIGH    9
#define V_ZSWAP_MAX    10

/*
 * A group's charge, which outlives the group while frames or slots of swap are
 * charged to it, as a removed memory cgroup lingers in Linux. Counts and limits
 * are in pages. `memcg_lock` covers the counts and the events, which a charge
 * changes, and the stores of the limits, which a charge reads under it and
 * which i686 stores a half at a time, and `group`'s clearing, so that a group
 * is there while a charge reads it. `oom_group` and `pool_only` are one word
 * each, and the rest stays as the record was made.
 */
struct memcg {
    struct memcg *parent;
    struct cgroup *group; /* NULL once the group is gone */
    uint64_t usage;       /* frames charged here and below */
    uint64_t peak;
    uint64_t swap; /* slots of swap charged here and below */
    uint64_t swap_peak;
    int swap_refused;    /* a page was refused a slot since `swap` was last below
                          * `swap_max`: the next is not tried (`swap_full`) */
    uint64_t pool;       /* of `usage`, the pool's pages for them (zswap.h) */
    uint64_t pool_bytes; /* the bytes in the pool, here and below */
    uint64_t own_bytes;  /* of them, those of pages charged here */
    uint64_t pooled;     /* the slots whose pages the pool holds */
    uint64_t counts[MEM_SWAP_COUNTS];
    uint64_t max, high, low, min; /* CTL_MAX for none, and the three below */
    uint64_t swap_max, swap_high, zswap_max;
    uint64_t events[EV_COUNT]; /* here and below */
    uint64_t local[EV_COUNT];  /* here alone */
    uint32_t oom_group;
    uint32_t pool_only; /* memory.zswap.writeback is 0 here */
    uint16_t id;
    /* Where the walk of its frames in mapped files' pages goes on, which
     * `filemap_scan_group` moves. */
    struct filemap_hand hand;
    /* The CH_ bits of the files whose counts changed since their watchers
     * were last told, and the next record on `changed_list` while any is
     * set; under `memcg_lock`. A record on the list is not freed. */
    uint8_t changed;
    struct memcg *changed_next;
};

/* A group's state: its record. */
struct memory_state {
    struct memcg *rec;
};

static const struct cgroup_controller memory_controller;

/* The records by id, the id the next search for a free one starts at, and
 * the records of removed groups not yet freed. */
static struct memcg **ids;
static struct memcg *root_rec; /* the root's, which never goes */
static uint32_t next_id = 1;
static uint32_t dead;
/* memory.events, memory.events.local and memory.swap.events, whose watchers a
 * change wakes. */
static const struct cgroup_file *events_file, *local_file, *swap_events_file;
/* Set once a group was given a memory.swap.max, and never cleared: until then
 * every page has room in swap and none asks (`mc_swap_room`). */
static int swap_bounded;
/* Set in the same way once a memory.zswap.writeback was 0 (`mc_pool_only`). */
static int pool_bounded;
static struct spinlock memcg_lock = SPINLOCK_INIT_NAMED("memcg_lock");
/* The records whose events changed, under `memcg_lock` and read without it
 * as a hint, and the queue of the thread that tells their watchers when a
 * charge changed them (`notify_main`). */
static struct memcg *volatile changed_list;
static wait_queue_t notify_wq;

/*
 * The pages a processor has charged ahead to one record, Linux's struct
 * memcg_stock_pcp (mm/memcontrol.c:1771): a charge to that record takes from
 * them and an uncharge puts back, with no lock another processor wants, and
 * `memcg_lock` is taken once for CHARGE_BATCH pages. A record's `usage` has
 * the stocks in it, so it is up to CHARGE_BATCH pages for each processor
 * above what the group's frames come to. Whoever refuses a charge, ends a
 * victim or reads memory.current gives the stocks back first
 * (`stocks_drain`). `m` is NULL while `pages` is 0, and the pages keep its
 * record. `lock` is taken with interrupts off, before `memcg_lock`.
 */
struct memcg_stock {
    struct spinlock lock;
    uint32_t pages;
    struct memcg *m;
    char rest[64]; /* no line of the next one's */
};
static struct memcg_stock stocks[NR_CPUS];

/** A live group's record. */
static struct memcg *rec_of(const struct cgroup *group)
{
    return ((struct memory_state *)cgroup_state(group, &memory_controller))->rec;
}

/** Bytes for a count of pages. */
static uint64_t bytes(uint64_t pages)
{
    return pages == CTL_MAX ? CTL_MAX : pages * PAGE_SIZE;
}

/** Mark the files of `m` that the CH_ bits `bits` name as changed, for
 * `events_flush`. Hold `memcg_lock`. */
static void mark_changed(struct memcg *m, uint8_t bits)
{
    if (!m->changed) {
        m->changed_next = changed_list;
        changed_list = m;
    }
    m->changed |= bits;
}

/** Count `ev` at `m` and each record above it but the root's, as Linux's
 * memcg_memory_event, and at `m` alone in memory.events.local, which has none
 * of memory.swap.events, and mark each file that changed. Hold `memcg_lock`. */
static void event(struct memcg *m, int ev)
{
    int swap = ev >= EV_FILE;

    m->local[ev]++;
    if (!swap) {
        mark_changed(m, CH_LOCAL);
    }
    for (; m && m->parent; m = m->parent) {
        m->events[ev]++;
        mark_changed(m, swap ? CH_SWAP : CH_EVENTS);
    }
}

/** Wake the thread that tells the watchers of changed events, after a
 * charge that may have changed some; called with no lock of the
 * controller's held. */
static void events_kick(void)
{
    if (changed_list) {
        wq_wake_all(&notify_wq);
    }
}

/** Take `pages` off `m` and each record above it. Hold `memcg_lock`. */
static void sub(struct memcg *m, uint64_t pages)
{
    for (; m; m = m->parent) {
        m->usage -= m->usage >= pages ? pages : m->usage;
    }
}

/** Give the stock `s`, whose lock is held, back to its record. Hold
 * `memcg_lock`. */
static void stock_give(struct memcg_stock *s)
{
    sub(s->m, s->pages);
    s->m = NULL;
    s->pages = 0;
}

/** Give every processor's stock back, so that each record's `usage` is what
 * its frames come to, but for charges under way, as Linux's drain_all_stock.
 * Called with no lock of the controller's held. */
static void stocks_drain(void)
{
    uint32_t c, flags;

    for (c = 0; c < NR_CPUS; c++) {
        struct memcg_stock *s = &stocks[c];

        if (*(const volatile uint32_t *)&s->pages != 0) {
            flags = spin_lock_irqsave(&s->lock);
            spin_lock(&memcg_lock);
            stock_give(s);
            spin_unlock(&memcg_lock);
            spin_unlock_irqrestore(&s->lock, flags);
        }
    }
}

/** Free the records of removed groups that hold no charge. Each leaves the
 * table of ids under `memcg_lock`, under which alone an id is looked up. */
static void reap(void)
{
    uint32_t i, flags;

    for (i = 1; dead && i < MEMCG_IDS; i++) {
        struct memcg *m;

        flags = spin_lock_irqsave(&memcg_lock);
        m = ids[i];
        if (m && !m->group && m->usage == 0 && m->swap == 0 && !m->changed) {
            ids[i] = NULL;
            dead--;
        } else {
            m = NULL;
        }
        spin_unlock_irqrestore(&memcg_lock, flags);
        kfree(m);
    }
}

/** The first record at or above `m` whose group has the controller and
 * would pass memory.max with `pages` more, or NULL. Hold `memcg_lock`, which
 * keeps each group while it is asked for its controllers: a charge that a
 * change of cgroup.subtree_control meets is judged as before it or after. */
static struct memcg *over_limit(struct memcg *m, uint64_t pages)
{
    for (; m; m = m->parent) {
        if (m->group && m->max != CTL_MAX && m->usage + pages > m->max &&
            cgroup_enabled(m->group, &memory_controller)) {
            return m;
        }
    }
    return NULL;
}

/** Add `pages` to `m` and each record above it. Hold `memcg_lock`. */
static void add(struct memcg *m, uint64_t pages)
{
    for (; m; m = m->parent) {
        m->usage += pages;
        if (m->usage > m->peak) {
            m->peak = m->usage;
        }
    }
}

/** Whether `m` or a record above it is past its memory.high or its
 * memory.swap.high. Hold `memcg_lock`. */
static int over_high(const struct memcg *m)
{
    for (; m; m = m->parent) {
        if (m->group && (m->usage > m->high || m->swap > m->swap_high)) {
            return 1;
        }
    }
    return 0;
}

/**
 * Count `pages` that `m` was just charged against the caller's charge
 * batch: a charge the batch's pages left over (`memcg_stock`) cover is not
 * judged, and one they do not takes a new batch, of CHARGE_BATCH pages or
 * the charge when that is more, which gives the caller the batch to
 * reclaim and its penalty at its return to user mode when `m` or a record
 * above it is past its memory.high or memory.swap.high, as Linux's try_charge
 * charges a batch ahead into its per-processor stock and sets
 * memcg_nr_pages_over_high (`mc_high_delay`). Hold `memcg_lock`.
 */
static void high_batch(struct memcg *m, uint32_t pages)
{
    struct process *p = current_proc;
    uint32_t batch;

    if (p->memcg_stock >= pages) {
        p->memcg_stock -= pages;
        return;
    }
    batch = pages > CHARGE_BATCH ? pages : CHARGE_BATCH;
    p->memcg_stock += batch - pages;
    if (over_high(m)) {
        p->memcg_high += batch;
        proc_work_set(p, WORK_MEMHIGH);
    }
}

/** The record the running thread's charges go to. */
static struct memcg *charged_rec(void)
{
    struct memcg *m = *(struct memcg *const volatile *)&current_proc->memcg;

    return m ? m : root_rec;
}

/** Charge `pages` to `m` by way of the stock `s`, whose lock is held: from
 * what it has, or with a batch charged ahead, whose rest it keeps. Returns 1,
 * or 0 when a limit has no room for the batch. Hold `memcg_lock`. */
static int stock_charge(struct memcg_stock *s, struct memcg *m, uint32_t pages)
{
    if (s->m != m || s->pages < pages) {
        uint32_t batch = pages > CHARGE_BATCH ? pages : CHARGE_BATCH;

        if (over_limit(m, batch)) {
            return 0;
        }
        add(m, batch);
        if (pages >= CHARGE_BATCH) {
            return 1;
        }
        if (s->m != m) {
            stock_give(s);
        }
        s->m = m;
        s->pages += batch;
    }
    s->pages -= pages;
    if (s->pages == 0) {
        s->m = NULL;
    }
    return 1;
}

/** Whether the calling thread's charges go past a limit that refuses them, as
 * those of a loop device's transfer do that `mem_limit_room` let past. */
static int past_limit(void)
{
    return current_proc->limit_past == LIMIT_PASS;
}

/**
 * `charge` of mem_charge_ops (pressure.h). A charge that the processor's
 * stock and the thread's own batch (`high_batch`) both cover takes no lock
 * but the stock's, as Linux's consume_stock. Any other goes by way of the
 * stock under `memcg_lock` (`stock_charge`), and one that a limit has no
 * batch's room for is judged by itself, once every stock is given back, as
 * Linux's try_charge_memcg drains them before it refuses (mm/memcontrol.c).
 * The caller's record is read from its own process record: a move to another
 * group replaces it under `memcg_lock` (`memory_attach`) before the old
 * group can go, and a stock keeps the record it is of.
 */
static int mc_charge(uint32_t pages)
{
    struct memcg_stock *s;
    struct memcg *m, *over;
    uint32_t flags;
    int id, done;

    if (!current_proc || proc_is_kthread(current_proc) || !ids) {
        return 0;
    }
    flags = kirq_save();
    s = &stocks[arch_cpu_id()];
    spin_lock(&s->lock);
    m = charged_rec();
    if (s->m == m && s->pages > pages && current_proc->memcg_stock >= pages) {
        s->pages -= pages;
        current_proc->memcg_stock -= pages;
        id = m->id;
        spin_unlock(&s->lock);
        kirq_restore(flags);
        return id;
    }
    spin_lock(&memcg_lock);
    m = charged_rec();
    done = stock_charge(s, m, pages);
    if (done) {
        high_batch(m, pages);
    }
    id = m->id;
    spin_unlock(&memcg_lock);
    spin_unlock(&s->lock);
    kirq_restore(flags);
    if (done) {
        return id;
    }
    stocks_drain();
    flags = spin_lock_irqsave(&memcg_lock);
    m = charged_rec();
    over = over_limit(m, pages);
    if (over && !past_limit()) {
        event(over, EV_MAX);
        id = -1;
    } else {
        add(m, pages);
        id = m->id;
        high_batch(m, pages);
    }
    spin_unlock_irqrestore(&memcg_lock, flags);
    events_kick();
    return id;
}

/** `charge_to` of mem_charge_ops, judged as `mc_charge` judges a charge that
 * its stock does not cover. The frames charged to `id` keep its record. */
static int mc_charge_to(int id, uint32_t pages)
{
    struct memcg *m, *over = NULL;
    uint32_t flags;
    int pass;

    for (pass = 0; pass < 2; pass++) {
        if (pass != 0) {
            stocks_drain();
        }
        flags = spin_lock_irqsave(&memcg_lock);
        m = id > 0 && (uint32_t)id < MEMCG_IDS ? ids[id] : NULL;
        over = over_limit(m, pages);
        if (!over) {
            add(m, pages);
        } else if (pass != 0) {
            event(over, EV_MAX);
        }
        spin_unlock_irqrestore(&memcg_lock, flags);
        if (!over) {
            return 0;
        }
    }
    events_kick();
    return -1;
}

/** The record of the id `id`, or NULL. Hold `memcg_lock`. */
static struct memcg *rec_at(int id)
{
    return ids && id > 0 && (uint32_t)id < MEMCG_IDS ? ids[id] : NULL;
}

/** `charge_swapin` of mem_charge_ops, as Linux's
 * mem_cgroup_swapin_charge_folio: the slot keeps the record of `id`. */
static int mc_charge_swapin(int id)
{
    struct memcg *m;
    uint32_t flags;
    int own, forced = proc_is_kthread(current_proc) || current_proc->swapoff;

    flags = spin_lock_irqsave(&memcg_lock);
    m = rec_at(id);
    forced = forced || (m && over_limit(m, 1) && past_limit());
    if (m && forced) {
        add(m, 1);
    }
    own = !m || !m->group || m == charged_rec();
    spin_unlock_irqrestore(&memcg_lock, flags);
    if (forced) {
        return m ? id : 0;
    }
    return own ? mc_charge(1) : mc_charge_to(id, 1) == 0 ? id : -1;
}

/** `uncharge` of mem_charge_ops: the pages go to the processor's stock when
 * it is the record's or empty, and what it then has past CHARGE_BATCH back to
 * the record, but for half a batch, so that a charge and an uncharge in turn
 * do not each take `memcg_lock`. A removed group's go to its record, which
 * nobody charges again. */
static void mc_uncharge(int id, uint32_t pages)
{
    uint32_t flags = kirq_save(), all;
    struct memcg_stock *s = &stocks[arch_cpu_id()];
    struct memcg *m;

    spin_lock(&s->lock);
    all = s->pages + pages;
    if (s->m && s->m->id == id && all <= CHARGE_BATCH) {
        s->pages = all;
    } else {
        spin_lock(&memcg_lock);
        m = id > 0 && (uint32_t)id < MEMCG_IDS ? ids[id] : NULL;
        if (m && m->group && (!s->m || s->m == m)) {
            s->m = m;
            s->pages = all <= CHARGE_BATCH ? all : CHARGE_BATCH / 2u;
            sub(m, all - s->pages);
        } else {
            sub(m, pages);
        }
        spin_unlock(&memcg_lock);
    }
    spin_unlock(&s->lock);
    kirq_restore(flags);
}

/** Whether the record of the id `group` is the group `arg`'s or one below
 * it. The caller holds `arg`, which keeps its record; `memcg_lock` keeps the
 * others while they are read (`reap`). Any context but an interrupt. */
static int in_group(int group, const void *arg)
{
    const struct memcg *top = rec_of((const struct cgroup *)arg), *m;
    uint32_t flags = spin_lock_irqsave(&memcg_lock);
    int in = 0;

    m = group > 0 && (uint32_t)group < MEMCG_IDS ? ids[group] : NULL;
    for (; m && !in; m = m->parent) {
        in = m == top;
    }
    spin_unlock_irqrestore(&memcg_lock, flags);
    return in;
}

/** `group_of` of mem_charge_ops: the id of `p`'s record. */
static int mc_group_of(const struct process *p)
{
    return rec_of(cgroup_member(p))->id;
}

/* ---- the charge of swap ---- */

/**
 * Whether `m` or a record above it is at its memory.swap.max. With `tried`, as
 * reclaim asks before it takes a page, only one of 0, or one that has refused a
 * page since it was reached, so that memory.swap.events counts each time a
 * group comes to its limit, as it does on Linux, whose reclaim takes a batch of
 * pages before it asks. Hold `memcg_lock`.
 */
static int swap_full(const struct memcg *m, int tried)
{
    for (; m; m = m->parent) {
        if (m->group && m->swap >= m->swap_max && (!tried || m->swap_max == 0 || m->swap_refused) &&
            cgroup_enabled(m->group, &memory_controller)) {
            return 1;
        }
    }
    return 0;
}

/** `swap_charge` of mem_charge_ops, as Linux's __mem_cgroup_try_charge_swap: a
 * page of a removed group is charged to its record all the same, and so to the
 * groups above it. */
static int mc_swap_charge(int id)
{
    uint32_t flags = spin_lock_irqsave(&memcg_lock);
    struct memcg *m = rec_at(id);
    int rc = swap_full(m, 0) ? -1 : 0;

    for (; m; m = m->parent) {
        if (rc != 0) {
            m->swap_refused = m->swap >= m->swap_max;
        } else if (++m->swap > m->swap_peak) {
            m->swap_peak = m->swap;
        }
    }
    spin_unlock_irqrestore(&memcg_lock, flags);
    return rc;
}

/** `swap_uncharge` of mem_charge_ops. */
static void mc_swap_uncharge(int id)
{
    uint32_t flags = spin_lock_irqsave(&memcg_lock);
    struct memcg *m;

    for (m = rec_at(id); m; m = m->parent) {
        m->swap -= m->swap != 0;
        m->swap_refused = 0;
    }
    spin_unlock_irqrestore(&memcg_lock, flags);
}

/** `swap_refused` of mem_charge_ops: `fail`, and `max` with it for a limit, as
 * Linux counts both. */
static void mc_swap_refused(int id, int limit)
{
    uint32_t flags = spin_lock_irqsave(&memcg_lock);
    struct memcg *m = rec_at(id);

    if (m && limit) {
        event(m, EV_SWAP_MAX);
    }
    if (m) {
        event(m, EV_SWAP_FAIL);
    }
    spin_unlock_irqrestore(&memcg_lock, flags);
    events_kick();
}

/** `swap_room` of mem_charge_ops. */
static int mc_swap_room(int id)
{
    uint32_t flags;
    int room;

    if (!swap_bounded) {
        return 1;
    }
    flags = spin_lock_irqsave(&memcg_lock);
    room = !swap_full(rec_at(id), 1);
    spin_unlock_irqrestore(&memcg_lock, flags);
    return room;
}

/** `swap_count` of mem_charge_ops, at the record of `id` and those above it. */
static void mc_swap_count(int id, int what, int32_t n)
{
    uint32_t flags = spin_lock_irqsave(&memcg_lock);
    struct memcg *m;

    for (m = rec_at(id); m; m = m->parent) {
        m->counts[what] += (uint64_t)(int64_t)n;
    }
    spin_unlock_irqrestore(&memcg_lock, flags);
}

/** The pages that `n` bytes in the pool are charged as. */
static uint64_t pool_pages(uint64_t n)
{
    return (n + PAGE_SIZE - 1) / PAGE_SIZE;
}

/** `pool_charge` of mem_charge_ops: the bytes are rounded up to pages once, in
 * the record of `id`, whose change those above it are charged too, so that a
 * record's charge stays the sum of those below it. */
static void mc_pool_charge(int id, int32_t pages, int32_t len)
{
    uint32_t flags = spin_lock_irqsave(&memcg_lock);
    struct memcg *m = rec_at(id), *up;
    uint64_t was, now;

    if (m) {
        was = pool_pages(m->own_bytes);
        m->own_bytes += (uint64_t)(int64_t)len;
        now = pool_pages(m->own_bytes);
        for (up = m; up; up = up->parent) {
            up->pooled += (uint64_t)(int64_t)pages;
            up->pool_bytes += (uint64_t)(int64_t)len;
            up->pool += now - was;
        }
        if (now > was) {
            add(m, now - was);
        } else {
            sub(m, was - now);
        }
    }
    spin_unlock_irqrestore(&memcg_lock, flags);
}

/** `pool_room` of mem_charge_ops, as Linux's obj_cgroup_may_zswap: whether the
 * bytes in the pool, in whole pages, are below memory.zswap.max in the group
 * and in each above it. */
static int mc_pool_room(int id)
{
    uint32_t flags = spin_lock_irqsave(&memcg_lock);
    const struct memcg *m;
    int room = 1;

    for (m = rec_at(id); m && room >= 0; m = m->parent) {
        if (!m->group || !cgroup_enabled(m->group, &memory_controller)) {
            continue;
        }
        if (m->zswap_max == 0) {
            room = -1;
        } else if (m->pool_bytes / PAGE_SIZE >= m->zswap_max) {
            room = 0;
        }
    }
    spin_unlock_irqrestore(&memcg_lock, flags);
    return room;
}

/** `pool_only` of mem_charge_ops: a memory.zswap.writeback of 0 holds for the
 * groups below it too, and the root's for the whole machine. */
static int mc_pool_only(int id)
{
    uint32_t flags;
    const struct memcg *m;
    int only = 0;

    if (!pool_bounded || !zswap_enabled()) {
        return 0;
    }
    flags = spin_lock_irqsave(&memcg_lock);
    m = rec_at(id);
    for (m = m ? m : root_rec; m && !only; m = m->parent) {
        only = m->pool_only != 0;
    }
    spin_unlock_irqrestore(&memcg_lock, flags);
    return only;
}

/** The compressed pages of `m` that a reclaim looks at for each MEM_POOLED
 * frames asked of the page lists, POOLED_MOST at most: twice the memory that
 * the pool takes for each page outside it, as Linux's zswap_shrinker_count
 * counts that memory and no pages, so that those that compress well are looked
 * at less, and DEFAULT_SEEKS doubles it. Hold `memcg_lock`. */
static uint32_t pooled_looks(const struct memcg *m)
{
    uint64_t looks = m->pool * 2u * MEM_POOLED;

    if (looks == 0) {
        return 0;
    }
    if (m->usage <= m->pool || m->usage - m->pool <= looks / POOLED_MOST) {
        return POOLED_MOST;
    }
    return (uint32_t)tick_div64(looks, (uint32_t)(m->usage - m->pool), NULL);
}

/**
 * Tell the watchers of each events file whose counts changed since they were
 * last told (`mark_changed`), an inotify modification each, as Linux's
 * cgroup_file_notify. A record's group is held while its watchers are told,
 * with a reference taken under `memcg_lock`, as Linux's css_tryget takes one;
 * a group whose last reference went is passed over. The caller has no lock of
 * the controller's.
 */
static void events_flush(void)
{
    struct memcg *m;
    struct cgroup *group;
    uint32_t flags;
    uint8_t bits;

    for (;;) {
        group = NULL;
        bits = 0;
        flags = spin_lock_irqsave(&memcg_lock);
        m = changed_list;
        if (m) {
            changed_list = m->changed_next;
            bits = m->changed;
            m->changed = 0;
            group = m->group && cgroup_get_live(m->group) ? m->group : NULL;
        }
        spin_unlock_irqrestore(&memcg_lock, flags);
        if (!m) {
            return;
        }
        if (group && (bits & CH_EVENTS)) {
            cgroup2_file_changed(group, events_file);
        }
        if (group && (bits & CH_LOCAL)) {
            cgroup2_file_changed(group, local_file);
        }
        if (group && (bits & CH_SWAP)) {
            cgroup2_file_changed(group, swap_events_file);
        }
        if (group) {
            cgroup_put(group);
        }
    }
}

/** Whether a record waits for `events_flush`, read without the lock: the
 * wake after each mark (`events_kick`) makes the thread look again. */
static int notify_due(void *arg)
{
    (void)arg;
    return changed_list != NULL;
}

/** The thread that tells the watchers of the events that charges count, as
 * Linux defers cgroup_file_notify's work to kernfs_notify_workfn. */
static void notify_main(void)
{
    arch_irq_enable();
    for (;;) {
        (void)wq_wait_event_idle(&notify_wq, notify_due, NULL);
        events_flush();
    }
}

/** The first record at or above `m` that `pages` more would put over its limit
 * now that every stock is given back, or NULL. The caller holds the group of
 * `m`, which keeps those above it and their records. */
static struct memcg *no_room(struct memcg *m, uint64_t pages)
{
    struct memcg *over;
    uint32_t flags;

    stocks_drain();
    flags = spin_lock_irqsave(&memcg_lock);
    over = over_limit(m, pages);
    spin_unlock_irqrestore(&memcg_lock, flags);
    return over;
}

/**
 * End a victim inside the group of `over`, whose limit `pages` more would pass,
 * as Linux's mem_cgroup_out_of_memory, or all of its processes with
 * memory.oom.group. The caller holds the group or one below it, which keeps
 * the record. Returns 0 when none may be
 * ended, else 1, also while an earlier victim is still exiting or another
 * thread chooses one (`mem_oom_begin`), or when the pages fit once the choice
 * is the caller's, as Linux looks at the margin again under oom_lock.
 */
static int group_oom(struct memcg *over, uint64_t pages)
{
    uint32_t flags;
    unsigned int killed = 0;
    int rc, id = 0;

    if (!mem_oom_begin(in_group, over->group)) {
        return 1;
    }
    if (!no_room(over, pages)) {
        mem_oom_end();
        return 1;
    }
    if (over->oom_group) {
        killed = mem_oom_kill_all_in(OOM_MEMORY_MAX, in_group, over->group);
        rc = killed != 0;
    } else {
        rc = mem_oom_kill_in(OOM_MEMORY_MAX, in_group, over->group, &id);
    }
    mem_oom_end();
    flags = spin_lock_irqsave(&memcg_lock);
    if (rc) {
        event(over, EV_OOM);
    }
    if (killed) {
        event(over, EV_OOM_GROUP_KILL);
    }
    while (killed) {
        event(over, EV_OOM_KILL);
        killed--;
    }
    if (id > 0 && ids[id]) {
        event(ids[id], EV_OOM_KILL);
    }
    spin_unlock_irqrestore(&memcg_lock, flags);
    events_flush();
    return rc;
}

/* What `reclaim_until` makes room for. */
#define FOR_LIMIT  0 /* a write of memory.max */
#define FOR_CALL   1 /* a call that was refused a page */
#define FOR_CHARGE 2 /* a refused fault, whose pages are charged at once */

/**
 * Take pages back from the group of the first record at or above `m` that
 * `pages` more would put over its limit, whichever group below it they are
 * charged to, until they fit each (`mem_reclaim_in_whole`), as Linux's
 * try_charge_memcg reclaims before it ends a victim and memory_max_write before
 * the write returns; `why` is one of the FOR_ values, and FOR_CHARGE charges
 * the pages to `m` as soon as they fit, so that no other thread takes the room.
 * Pages of files are given back, and the others sent to swap while an area and
 * the group's memory.swap.max have room (`swap_full`), so a runaway goes on
 * until one of them is full.
 *
 * Returns NULL once they fit, however few pages each reclaim found, or the
 * record still over its limit when a signal came, SIGKILL for a fault or a
 * call, or nothing is left to take: RECLAIM_RETRIES reclaims and one more
 * found nothing, as many as Linux makes, or ROUNDS_MOST in a row brought the
 * charge no lower than before. Each comes a tick after one that found nothing.
 * Meanwhile the pages that no scan can find reach their lists: those in the
 * faults of the group's other threads, and those another reclaim has taken off
 * to judge. Four threads that share eight pages have them all there at times,
 * and on a busy machine for longer than a few ticks.
 *
 * The caller holds the group of `m`, which keeps the groups above it and their
 * records.
 */
static struct memcg *reclaim_until(struct memcg *m, uint32_t pages, int why)
{
    uint64_t until = tick_count() + BUSY_TICKS, short_by, least = CTL_MAX;
    struct mem_target t;
    struct memcg *over;
    uint32_t flags, want = FAULT_PAGES, rounds = 0;
    int retries = RECLAIM_RETRIES;

    t.in = in_group;
    for (;;) {
        stocks_drain();
        flags = spin_lock_irqsave(&memcg_lock);
        over = over_limit(m, pages);
        short_by = over ? over->usage + pages - over->max : 0;
        t.arg = over ? over->group : NULL;
        t.files = over && swap_full(over, 1);
        t.pooled = over ? pooled_looks(over) : 0;
        if (!over && why == FOR_CHARGE) {
            add(m, pages);
            high_batch(m, pages);
        }
        spin_unlock_irqrestore(&memcg_lock, flags);
        if (!over) {
            return NULL;
        }
        if (why == FOR_LIMIT ? signal_pending() : signal_kill_pending()) {
            return over;
        }
        if (!lru_anon_reclaimable()) {
            t.files = 1; /* no area takes pages, or none has a free slot */
        }
        if (why == FOR_LIMIT) {
            want = short_by < RECLAIM_MOST ? (uint32_t)short_by + RECLAIM_BATCH : RECLAIM_MOST;
        }
        if (short_by < least) {
            least = short_by;
            rounds = 0;
        } else if (++rounds > ROUNDS_MOST) {
            return over;
        }
        t.hand = &over->hand;
        if (mem_reclaim_in_whole(&t, want, until) == 0) {
            if (retries-- == 0) {
                return over;
            }
            mem_reclaim_turn();
        }
    }
}

/** The group of the record `id`, or with none there, or for 0, the calling
 * process's, with a reference for the caller. */
static struct cgroup *limited_group(int id)
{
    struct cgroup *group = NULL;
    struct memcg *m;
    uint32_t flags;

    if (id > 0) {
        flags = spin_lock_irqsave(&memcg_lock);
        m = rec_at(id);
        group = m && m->group && cgroup_get_live(m->group) ? m->group : NULL;
        spin_unlock_irqrestore(&memcg_lock, flags);
    }
    return group ? group : cgroup_member_get(current_proc);
}

/** `oom` of mem_charge_ops: a fault or a call refused for a group's limit takes
 * pages back from the group until its `pages` fit, and ends a victim inside it
 * only when there are none left to take (`reclaim_until`); one with no victim
 * to end waits and tries again, as Linux's does. When the caller `stands`, the
 * pages that are left do it no good, and a victim is ended at once. The group
 * `limited`, or the caller's, is held meanwhile, since another thread may move
 * the caller out of it: a fault's pages stay charged to the group it was in, as
 * Linux's do. */
static int mc_oom(int limited, uint32_t pages, int *id, int stands)
{
    struct cgroup *group;
    struct memcg *over, *m;
    int rc = MEM_LIMIT_NONE;

    if (!ids) {
        return MEM_LIMIT_NONE;
    }
    group = limited_group(limited);
    m = rec_of(group);
    over = no_room(m, pages);
    if (over) {
        if (!stands) {
            over = reclaim_until(m, pages, id ? FOR_CHARGE : FOR_CALL);
        }
        rc = over ? MEM_LIMIT_WAIT : MEM_LIMIT_ROOM;
        if (over && !signal_kill_pending()) {
            (void)group_oom(over, pages);
        } else if (!over && id) {
            *id = m->id;
        }
        events_flush();
    }
    cgroup_put(group);
    return rc;
}

/** Whether the record `m` is protected: it and each record above it but
 * the root's have memory.low set and are within it, as Linux's effective
 * protection is nothing below a group that has none (without
 * memory_recursiveprot). `memcg_lock` is held. */
static int low_protected(const struct memcg *m)
{
    int any = 0;

    for (; m && m->parent; m = m->parent) {
        if (!m->group || m->low == 0 || m->usage > m->low ||
            !cgroup_enabled(m->group, &memory_controller)) {
            return 0;
        }
        any = 1;
    }
    return any;
}

/** `protected` of mem_charge_ops, under `memcg_lock`, which keeps a record's
 * group while it is read. */
static int mc_protected(int id)
{
    uint32_t flags;
    int kept;

    if (id <= 0 || (uint32_t)id >= MEMCG_IDS || !ids) {
        return 0;
    }
    flags = spin_lock_irqsave(&memcg_lock);
    kept = ids[id] && low_protected(ids[id]);
    spin_unlock_irqrestore(&memcg_lock, flags);
    return kept;
}

/** `low_breached` of mem_charge_ops: count `low` at each protected group,
 * as Linux's shrink_node_memcgs counts MEMCG_LOW for each group it
 * reclaims below its protection. */
static void mc_low_breached(void)
{
    uint32_t i, flags;

    if (!ids) {
        return;
    }
    flags = spin_lock_irqsave(&memcg_lock);
    for (i = 1; i < MEMCG_IDS; i++) {
        if (ids[i] && low_protected(ids[i])) {
            event(ids[i], EV_LOW);
        }
    }
    spin_unlock_irqrestore(&memcg_lock, flags);
    events_flush();
}

/** Linux's calculate_overage: how far `usage` is past `high`, in units of
 * 2^-DELAY_PRECISION_SHIFT of `high`, 0 when it is not past. */
static uint64_t overage_of(uint64_t usage, uint64_t high)
{
    uint64_t over;

    if (high == CTL_MAX || usage <= high) {
        return 0;
    }
    over = tick_div64((usage - high) << DELAY_PRECISION_SHIFT, high ? high : 1u, NULL);
    return over > (1ull << 24) ? 1ull << 24 : over;
}

/**
 * Reclaim `want` pages for `m` and for each record above it but the root's
 * that is past its memory.high, from the frames charged inside its group
 * (`mem_reclaim_in`), counting `high` at each, as Linux's reclaim_high.
 * Returns the frames freed. The caller holds the group of `m`, which keeps
 * those above it and their records.
 */
static uint32_t reclaim_high(struct memcg *m, uint32_t want)
{
    struct mem_target t;
    uint32_t got = 0, flags;
    int over;

    t.in = in_group;
    t.files = 0;
    for (; m && m->parent; m = m->parent) {
        flags = spin_lock_irqsave(&memcg_lock);
        over = m->group && m->high != CTL_MAX && m->usage > m->high;
        if (over) {
            event(m, EV_HIGH);
            t.pooled = pooled_looks(m);
        }
        spin_unlock_irqrestore(&memcg_lock, flags);
        if (over) {
            t.arg = m->group;
            t.hand = &m->hand;
            got += mem_reclaim_in(&t, want);
        }
    }
    events_flush();
    return got;
}

/** The largest overage of `m` and the records above it past their memory.high,
 * Linux's mem_find_max_overage. */
static uint64_t high_overage(const struct memcg *m)
{
    uint64_t worst = 0, over;
    uint32_t flags = spin_lock_irqsave(&memcg_lock);

    for (; m; m = m->parent) {
        over = m->group ? overage_of(m->usage, m->high) : 0;
        worst = over > worst ? over : worst;
    }
    spin_unlock_irqrestore(&memcg_lock, flags);
    return worst;
}

/** The largest overage of `m` and the records above it past their
 * memory.swap.high, with `high` of memory.swap.events counted at each that is
 * past it, as Linux's swap_find_max_overage. The caller tells the watchers
 * (`events_flush`). */
static uint64_t swap_overage(struct memcg *m)
{
    uint64_t worst = 0, over;
    uint32_t flags = spin_lock_irqsave(&memcg_lock);

    for (; m; m = m->parent) {
        over = m->group ? overage_of(m->swap, m->swap_high) : 0;
        if (over) {
            event(m, EV_SWAP_HIGH);
        }
        worst = over > worst ? over : worst;
    }
    spin_unlock_irqrestore(&memcg_lock, flags);
    return worst;
}

/** Linux's calculate_high_delay for `pages` with the largest overage
 * `worst`: its square scaled into ticks, times the pages' share of a charge
 * batch. */
static uint64_t high_penalty(uint64_t worst, uint32_t pages)
{
    uint64_t ticks = (worst * worst * TICK_HZ) >> (DELAY_PRECISION_SHIFT + DELAY_SCALING_SHIFT);

    return tick_div64(ticks * pages, CHARGE_BATCH, NULL);
}

/**
 * `high_delay` of mem_charge_ops, Linux's mem_cgroup_handle_over_high:
 * reclaim the caller's `pages` from its group and each above it past its
 * memory.high, and go on reclaiming SWAP_CLUSTER_MAX pages at a time while
 * the penalty is worth a sleep and the reclaim frees frames, or until
 * sixteen reclaims in a row have freed none; then give the penalty, or 0
 * when it is a hundredth of a second or less, or the caller is to die. The
 * penalty is the one for the worst overage past a memory.high and the one for
 * the worst past a memory.swap.high, two seconds together at most; for the
 * swap nothing is reclaimed.
 * Other threads run between two reclaims, and within
 * one, so the caller's group is held meanwhile, which keeps it and those
 * above it, and their records, though the caller moves to another.
 */
static uint32_t mc_high_delay(uint32_t pages)
{
    struct cgroup *group;
    struct memcg *m;
    uint32_t ask = pages, got;
    uint64_t ticks;
    int retries = RECLAIM_RETRIES;

    if (!ids) {
        return 0;
    }
    group = cgroup_member_get(current_proc);
    m = rec_of(group);
    for (;;) {
        if (signal_kill_pending()) {
            ticks = 0;
            break;
        }
        stocks_drain();
        got = reclaim_high(m, ask);
        ticks = high_penalty(high_overage(m), pages) + high_penalty(swap_overage(m), pages);
        if (ticks <= HIGH_DELAY_LEAST) {
            ticks = 0;
            break;
        }
        if (got == 0 && retries-- == 0) {
            break;
        }
        ask = HIGH_RETRY_PAGES;
        sched_give_way();
    }
    events_flush();
    cgroup_put(group);
    return ticks > HIGH_DELAY_MOST ? HIGH_DELAY_MOST : (uint32_t)ticks;
}

static const struct mem_charge_ops charge_ops = {
    mc_charge,        mc_charge_to,    mc_charge_swapin, mc_uncharge,   mc_oom,
    mc_group_of,      mc_protected,    mc_low_breached,  mc_high_delay, mc_swap_charge,
    mc_swap_uncharge, mc_swap_refused, mc_swap_room,     mc_swap_count, mc_pool_charge,
    mc_pool_room,     mc_pool_only};

/** Give a new group a record and an id. Returns 0 or -ENOSPC when every
 * id is taken. */
static int memory_online(struct cgroup *group, void *state)
{
    struct memcg *m;
    uint32_t i, flags;

    reap();
    m = kzalloc(sizeof(*m));
    if (!m) {
        return -ENOMEM;
    }
    m->group = group;
    m->parent = cgroup_parent(group) ? rec_of(cgroup_parent(group)) : NULL;
    m->max = m->high = m->swap_max = m->swap_high = m->zswap_max = CTL_MAX;
    flags = spin_lock_irqsave(&memcg_lock);
    for (i = 0; i < MEMCG_IDS - 1u && ids[next_id]; i++) {
        next_id = next_id + 1u < MEMCG_IDS ? next_id + 1u : 1u;
    }
    if (!ids[next_id]) {
        m->id = (uint16_t)next_id;
        ids[next_id] = m;
        next_id = next_id + 1u < MEMCG_IDS ? next_id + 1u : 1u;
    }
    spin_unlock_irqrestore(&memcg_lock, flags);
    if (!m->id) {
        kfree(m);
        return -ENOSPC;
    }
    ((struct memory_state *)state)->rec = m;
    if (!m->parent) {
        for (i = 0; i < NR_CPUS; i++) {
            spin_lock_init(&stocks[i].lock, "memcg_stock");
        }
        root_rec = m;
    }
    return 0;
}

/** Give a new thread, which does not run yet, its group's record to charge. */
static void memory_fork(struct cgroup *group, struct process *child)
{
    child->memcg = rec_of(group);
}

/** Have each thread of `thread`'s process that moved to `to` charge its
 * record from now on. The caller holds its references on the group they left
 * until this returns. */
static void memory_attach(struct cgroup *from, struct cgroup *to, struct process *thread)
{
    uint32_t flags = spin_lock_irqsave(&memcg_lock);
    struct process *p;

    (void)from;
    rcu_read_lock();
    tgroup_for_each(p, thread->tg)
    {
        if (cgroup_member(p) == to) {
            p->memcg = rec_of(to);
        }
    }
    rcu_read_unlock();
    spin_unlock_irqrestore(&memcg_lock, flags);
}

/** Let a removed group's record go once nothing is charged to it. */
static void memory_offline(struct cgroup *group, void *state)
{
    struct memcg *m = ((struct memory_state *)state)->rec;
    uint32_t flags = spin_lock_irqsave(&memcg_lock);

    (void)group;
    m->group = NULL;
    dead++;
    spin_unlock_irqrestore(&memcg_lock, flags);
    stocks_drain();
    reap();
}

/** Append a count of pages as bytes and a newline. */
static void put_bytes(struct ctl_text *t, uint64_t pages)
{
    ctl_max(t, bytes(pages));
}

/** The place of the count or limit `which` names in `m`. */
static uint64_t *value_of(struct memcg *m, int which)
{
    switch (which) {
    case V_CURRENT:
        return &m->usage;
    case V_PEAK:
        return &m->peak;
    case V_MAX:
        return &m->max;
    case V_HIGH:
        return &m->high;
    case V_LOW:
        return &m->low;
    case V_MIN:
        return &m->min;
    case V_SWAP_CURRENT:
        return &m->swap;
    case V_SWAP_PEAK:
        return &m->swap_peak;
    case V_SWAP_MAX:
        return &m->swap_max;
    case V_SWAP_HIGH:
        return &m->swap_high;
    default:
        return &m->zswap_max;
    }
}

/** Read one of the record's counts or limits, which `which` names. */
static int32_t value_read(struct cgroup *group, void *buf, uint32_t count, uint64_t offset,
                          int which)
{
    struct ctl_text t;
    uint64_t v;
    uint32_t flags;

    if (which == V_CURRENT) {
        stocks_drain();
    }
    flags = spin_lock_irqsave(&memcg_lock);
    v = *value_of(rec_of(group), which);
    spin_unlock_irqrestore(&memcg_lock, flags);
    ctl_text_init(&t, buf, count, offset);
    put_bytes(&t, v);
    return (int32_t)t.used;
}

/** memory.current. */
static int32_t current_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    (void)s;
    return value_read(g, buf, n, off, V_CURRENT);
}

/** memory.peak. */
static int32_t peak_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    (void)s;
    return value_read(g, buf, n, off, V_PEAK);
}

/** memory.max. */
static int32_t max_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    (void)s;
    return value_read(g, buf, n, off, V_MAX);
}

/** memory.high. */
static int32_t high_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    (void)s;
    return value_read(g, buf, n, off, V_HIGH);
}

/** memory.low. */
static int32_t low_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    (void)s;
    return value_read(g, buf, n, off, V_LOW);
}

/** memory.min. */
static int32_t min_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    (void)s;
    return value_read(g, buf, n, off, V_MIN);
}

/** memory.swap.max. */
static int32_t swap_max_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    (void)s;
    return value_read(g, buf, n, off, V_SWAP_MAX);
}

/** memory.swap.high. */
static int32_t swap_high_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    (void)s;
    return value_read(g, buf, n, off, V_SWAP_HIGH);
}

/** memory.swap.current. */
static int32_t swap_current_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    (void)s;
    return value_read(g, buf, n, off, V_SWAP_CURRENT);
}

/** memory.swap.peak. */
static int32_t swap_peak_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    (void)s;
    return value_read(g, buf, n, off, V_SWAP_PEAK);
}

/** memory.zswap.max. */
static int32_t zswap_max_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    (void)s;
    return value_read(g, buf, n, off, V_ZSWAP_MAX);
}

/** memory.zswap.current: the bytes of the group's pages in the pool, as they
 * lie there. */
static int32_t zswap_current_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    struct ctl_text t;
    uint32_t flags = spin_lock_irqsave(&memcg_lock);
    uint64_t v = rec_of(g)->pool_bytes;

    (void)s;
    spin_unlock_irqrestore(&memcg_lock, flags);
    ctl_text_init(&t, buf, n, off);
    ctl_max(&t, v);
    return (int32_t)t.used;
}

/**
 * Read a size as Linux's memparse with "max": a decimal number with an
 * optional K, M, G or T, or "max", and at most one newline; in pages,
 * rounded down. 0 with the count in `*out`, or -EINVAL. "max" is matched
 * whole first, as Linux's page_counter_memparse compares it, so "maxK" is
 * no size.
 */
static int parse_pages(const char *s, uint32_t len, uint64_t *out)
{
    uint64_t v;
    uint32_t shift = 0;
    char c;

    if (len != 0 && s[len - 1] == '\n') {
        len--;
    }
    if (len == 3 && s[0] == 'm' && s[1] == 'a' && s[2] == 'x') {
        *out = CTL_MAX;
        return 0;
    }
    c = len > 1 ? s[len - 1] : 0;
    if (c == 'K' || c == 'k') {
        shift = 10;
    } else if (c == 'M' || c == 'm') {
        shift = 20;
    } else if (c == 'G' || c == 'g') {
        shift = 30;
    } else if (c == 'T' || c == 't') {
        shift = 40;
    }
    if (shift) {
        len--;
    }
    /* ctl_parse_max takes "max" and a newline itself; neither is a number. */
    if (len == 0 || s[len - 1] == '\n' || s[0] == 'm' || ctl_parse_max(s, len, &v)) {
        return -EINVAL;
    }
    if (v == CTL_MAX) {
        *out = CTL_MAX;
        return 0;
    }
    if (shift && v > (CTL_MAX >> shift)) {
        v = CTL_MAX;
    } else {
        v <<= shift;
    }
    *out = v == CTL_MAX ? CTL_MAX : tick_div64(v, PAGE_SIZE, NULL);
    return 0;
}

/** Store a limit `which` names from a write of `buf`. Returns the count
 * written or -EINVAL; the root has no limits. */
static int32_t limit_write(struct cgroup *group, const char *buf, uint32_t count, int which)
{
    uint64_t v;
    uint32_t flags;

    if (!cgroup_parent(group) || parse_pages(buf, count, &v)) {
        return -EINVAL;
    }
    flags = spin_lock_irqsave(&memcg_lock);
    *value_of(rec_of(group), which) = v;
    spin_unlock_irqrestore(&memcg_lock, flags);
    return (int32_t)count;
}

/**
 * Set memory.max. A limit below the present charge takes the group's pages
 * back, of files and to swap, and then ends victims inside it, one at a time,
 * each after the last has exited, until the charge fits, no victim is left to
 * end or a signal comes for the writer, as Linux's memory_max_write loops, so
 * that a group whose processes no longer fault does not stay above its limit.
 * The open file holds the group.
 */
static int32_t max_write(struct cgroup *g, void *s, const void *buf, uint32_t n)
{
    struct memcg *over;
    int32_t rc = limit_write(g, buf, n, V_MAX);

    (void)s;
    if (rc < 0) {
        return rc;
    }
    for (;;) {
        over = reclaim_until(rec_of(g), 0, FOR_LIMIT);
        if (!over || signal_pending() || !group_oom(over, 0)) {
            break;
        }
        current_proc->sched_yielded = 1;
        schedule();
    }
    return rc;
}

/** Set memory.high. */
static int32_t high_write(struct cgroup *g, void *s, const void *buf, uint32_t n)
{
    (void)s;
    return limit_write(g, buf, n, V_HIGH);
}

/** Set memory.low. */
static int32_t low_write(struct cgroup *g, void *s, const void *buf, uint32_t n)
{
    (void)s;
    return limit_write(g, buf, n, V_LOW);
}

/** Set memory.min. */
static int32_t min_write(struct cgroup *g, void *s, const void *buf, uint32_t n)
{
    (void)s;
    return limit_write(g, buf, n, V_MIN);
}

/** Set memory.swap.max. Pages in swap past a lower limit stay there until they
 * are read back or freed, as on Linux. */
static int32_t swap_max_write(struct cgroup *g, void *s, const void *buf, uint32_t n)
{
    int32_t rc;

    (void)s;
    rc = limit_write(g, buf, n, V_SWAP_MAX);
    if (rc >= 0) {
        swap_bounded = 1;
    }
    return rc;
}

/** Set memory.swap.high: past it the group's processes sleep at their charges
 * (`mc_high_delay`), and no page is refused a slot. */
static int32_t swap_high_write(struct cgroup *g, void *s, const void *buf, uint32_t n)
{
    (void)s;
    return limit_write(g, buf, n, V_SWAP_HIGH);
}

/** Set memory.zswap.max: past it the group's oldest pages in the pool go to the
 * area, one for each that comes. */
static int32_t zswap_max_write(struct cgroup *g, void *s, const void *buf, uint32_t n)
{
    (void)s;
    return limit_write(g, buf, n, V_ZSWAP_MAX);
}

/** memory.zswap.writeback: the group's own, whatever holds above it. */
static int32_t zswap_writeback_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    struct ctl_text t;

    (void)s;
    ctl_text_init(&t, buf, n, off);
    ctl_put(&t, rec_of(g)->pool_only ? "0\n" : "1\n");
    return (int32_t)t.used;
}

/** Whether `c` is a space as Linux's isspace has it. */
static int is_space(char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r') || (unsigned char)c == 0xA0;
}

/** Set memory.zswap.writeback to 0, with which no page of the group or of those
 * below it goes from memory or the pool to an area (`mc_pool_only`), or to 1.
 * The number is read as Linux's kstrtoint reads it, without the white space
 * around it. */
static int32_t zswap_writeback_write(struct cgroup *g, void *s, const void *buf, uint32_t n)
{
    const char *text = buf;
    uint32_t len = 0;
    long long v;
    int rc;

    (void)s;
    if (n == 0) {
        return 0;
    }
    while (len < n && text[len]) {
        len++;
    }
    for (; len > 0 && is_space(*text); text++) {
        len--;
    }
    while (len > 0 && is_space(text[len - 1u])) {
        len--;
    }
    rc = k_strtoll(text, len, &v);
    if (rc != 0) {
        return rc;
    }
    if (v < 0 || v > 1) {
        return v < -0x80000000ll || v > 0x7FFFFFFFll ? -ERANGE : -EINVAL;
    }
    pool_bounded |= v == 0;
    rec_of(g)->pool_only = v == 0;
    return (int32_t)n;
}

/** memory.events, or with `local` memory.events.local. */
static int32_t events_text(struct cgroup *group, void *buf, uint32_t count, uint64_t offset,
                           int local)
{
    static const char *const names[EV_FILE] = {"low", "high",     "max",
                                               "oom", "oom_kill", "oom_group_kill"};
    struct memcg *m = rec_of(group);
    uint64_t v[EV_FILE];
    struct ctl_text t;
    uint32_t i, flags = spin_lock_irqsave(&memcg_lock);

    for (i = 0; i < EV_FILE; i++) {
        v[i] = local ? m->local[i] : m->events[i];
    }
    spin_unlock_irqrestore(&memcg_lock, flags);
    ctl_text_init(&t, buf, count, offset);
    for (i = 0; i < EV_FILE; i++) {
        ctl_pair(&t, names[i], v[i]);
    }
    return (int32_t)t.used;
}

/** memory.swap.events. */
static int32_t swap_events_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    const struct memcg *m = rec_of(g);
    uint32_t flags = spin_lock_irqsave(&memcg_lock);
    uint64_t high = m->events[EV_SWAP_HIGH], max = m->events[EV_SWAP_MAX];
    uint64_t fail = m->events[EV_SWAP_FAIL];
    struct ctl_text t;

    (void)s;
    spin_unlock_irqrestore(&memcg_lock, flags);
    ctl_text_init(&t, buf, n, off);
    ctl_pair(&t, "high", high);
    ctl_pair(&t, "max", max);
    ctl_pair(&t, "fail", fail);
    return (int32_t)t.used;
}

/** memory.events. */
static int32_t events_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    (void)s;
    return events_text(g, buf, n, off, 0);
}

/** memory.events.local. */
static int32_t local_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    (void)s;
    return events_text(g, buf, n, off, 1);
}

/** memory.oom.group. */
static int32_t oom_group_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    struct ctl_text t;

    (void)s;
    ctl_text_init(&t, buf, n, off);
    ctl_put(&t, rec_of(g)->oom_group ? "1\n" : "0\n");
    return (int32_t)t.used;
}

/** Set memory.oom.group, 0 or 1. */
static int32_t oom_group_write(struct cgroup *g, void *s, const void *buf, uint32_t n)
{
    uint64_t v;

    (void)s;
    if (!cgroup_parent(g) || ctl_parse_max(buf, n, &v) || v > 1) {
        return -EINVAL;
    }
    rec_of(g)->oom_group = (uint32_t)v;
    return (int32_t)n;
}

/** memory.stat: every charged frame but the pool's is anonymous and active.
 * No page of zeros passes swap by, and no huge page goes there whole, so those
 * counts of Linux's are 0. */
static int32_t stat_read(struct cgroup *g, void *s, void *buf, uint32_t n, uint64_t off)
{
    static const char *const zero[] = {"file",
                                       "kernel",
                                       "kernel_stack",
                                       "pagetables",
                                       "sock",
                                       "shmem",
                                       "file_mapped",
                                       "file_dirty",
                                       "file_writeback",
                                       "inactive_anon",
                                       "inactive_file",
                                       "active_file",
                                       "unevictable",
                                       "swpin_zero",
                                       "swpout_zero",
                                       "thp_swpout",
                                       "thp_swpout_fallback"};
    static const char *const counted[MEM_SWAP_COUNTS] = {"swapcached", "pswpin",  "pswpout",
                                                         "zswpin",     "zswpout", "zswpwb"};
    const struct memcg *m = rec_of(g);
    struct memcg now;
    struct ctl_text t;
    uint32_t i, flags;

    (void)s;
    stocks_drain();
    flags = spin_lock_irqsave(&memcg_lock);
    now = *m;
    spin_unlock_irqrestore(&memcg_lock, flags);
    ctl_text_init(&t, buf, n, off);
    ctl_pair(&t, "anon", bytes(now.usage - now.pool));
    for (i = 0; i < sizeof(zero) / sizeof(zero[0]); i++) {
        ctl_pair(&t, zero[i], 0);
    }
    ctl_pair(&t, "active_anon", bytes(now.usage - now.pool));
    ctl_pair(&t, "zswap", now.pool_bytes);
    ctl_pair(&t, "zswapped", bytes(now.pooled));
    for (i = 0; i < MEM_SWAP_COUNTS; i++) {
        ctl_pair(&t, counted[i], i == MEM_SWAP_CACHED ? bytes(now.counts[i]) : now.counts[i]);
    }
    return (int32_t)t.used;
}

/* The files; memory_files[1], [2] and [11] are memory.events,
 * memory.events.local and memory.swap.events, which `events_flush` names. */
static const struct cgroup_file memory_files[] = {
    {"memory.current", 0444, current_read, NULL},
    {"memory.events", 0444, events_read, NULL},
    {"memory.events.local", 0444, local_read, NULL},
    {"memory.high", 0644, high_read, high_write},
    {"memory.low", 0644, low_read, low_write},
    {"memory.max", 0644, max_read, max_write},
    {"memory.min", 0644, min_read, min_write},
    {"memory.oom.group", 0644, oom_group_read, oom_group_write},
    {"memory.peak", 0444, peak_read, NULL},
    {"memory.stat", 0444, stat_read, NULL},
    {"memory.swap.current", 0444, swap_current_read, NULL},
    {"memory.swap.events", 0444, swap_events_read, NULL},
    {"memory.swap.high", 0644, swap_high_read, swap_high_write},
    {"memory.swap.max", 0644, swap_max_read, swap_max_write},
    {"memory.swap.peak", 0444, swap_peak_read, NULL},
    {"memory.zswap.current", 0444, zswap_current_read, NULL},
    {"memory.zswap.max", 0644, zswap_max_read, zswap_max_write},
    {"memory.zswap.writeback", 0644, zswap_writeback_read, zswap_writeback_write},
};

static const struct cgroup_controller memory_controller = {"memory",
                                                           memory_files,
                                                           sizeof(memory_files) /
                                                               sizeof(memory_files[0]),
                                                           sizeof(struct memory_state),
                                                           memory_online,
                                                           memory_offline,
                                                           NULL,
                                                           NULL,
                                                           memory_fork,
                                                           NULL,
                                                           NULL,
                                                           memory_attach,
                                                           NULL,
                                                           NULL};

int memory_register(void)
{
    int rc;

    ids = kzalloc(MEMCG_IDS * sizeof(*ids));
    if (!ids) {
        return -ENOMEM;
    }
    events_file = &memory_files[1];
    local_file = &memory_files[2];
    swap_events_file = &memory_files[11];
    wait_queue_init_named(&notify_wq, "memcg_notify_wq");
    if (!kthread_create("memcg_notify", notify_main)) {
        klog(KLOG_ERR, "memcg", "notify: refused: no record or stack for its thread");
    }
    rc = cgroup_register(&memory_controller);
    return rc ? rc : mem_charge_register(&charge_ops);
}
