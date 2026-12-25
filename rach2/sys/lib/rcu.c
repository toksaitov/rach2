/* Read-copy update's grace periods and callbacks (rcu.h, rcu.Readme.md). */
#include "rcu.h"
#include "kirq.h"
#include "spinlock.h"
#include "../arch/arch.h"
#include "../proc/percpu.h"
#ifndef RACH2_HOSTTEST
#include "kstring.h"
#include "../panic.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/smp.h"
#include "../proc/wait_queue.h"
#include "../rtc.h"
#include "../timer.h"
#endif

/*
 * A processor's quiescent-state count, alone in 64 bytes so that two
 * processors' counts never share a cache line. Only its own processor
 * writes it, with interrupts off, by an exchange that is a full barrier, so
 * the reads of a read section that follows cannot pass the write; the
 * grace-period thread reads it. It goes up by 2 at each quiescent state and
 * by 1 as the idle task's halt begins and again as it ends, and so too around
 * an interrupt that comes in the halt, so it is odd while the processor is
 * halted and runs nothing, as Linux's count of a processor's extended
 * quiescent states marks one (`rcu_watching_snap_in_eqs`,
 * kernel/rcu/tree.c:306).
 */
union rcu_count {
    volatile unsigned int seq;
    char line[64];
};

static union rcu_count rcu_counts[NR_CPUS];

/* The callbacks one batch runs at most; the number waiting on a processor
 * past which its batches have no limit but RCU_BATCH_NS, and the number at
 * which the limit is back: Linux's `blimit`, `qhimark` and `qlowmark`
 * (kernel/rcu/tree.c:416-422). Past RCU_QOVLD, its `qovld`, where Linux
 * presses every processor for a quiescent state, a thread that queues one
 * more waits for the grace period. A batch of a long list runs one part in
 * 1 << RCU_DIVISOR of it at least, Linux's `rcu_divisor`. */
#define RCU_BLIMIT   10u
#define RCU_QHIMARK  10000u
#define RCU_QOVLD    (2u * RCU_QHIMARK)
#define RCU_QLOWMARK 100u
#define RCU_DIVISOR  7

/* How long a batch of more than RCU_TIMED callbacks runs at most, in
 * nanoseconds, looked at every 32nd: Linux's `rcu_resched_ns`. */
#define RCU_BATCH_NS 3000000
#define RCU_TIMED    100u

/* Callbacks in the order they were queued. */
struct rcu_list {
    struct rcu_head *head, *last;
    unsigned int count;
};

/*
 * A processor's callbacks: `next`, queued since the grace period under way
 * began, which wait for the next one to begin, `wait`, those of the grace
 * period under way, and `done`, those whose grace period has ended, as
 * Linux's RCU_NEXT_TAIL, RCU_WAIT_TAIL and RCU_DONE_TAIL segments. `lock`
 * guards the lists, `queued`, `most` and `running`: `call_rcu` takes it on
 * its own processor, the grace-period thread on each in turn, and whoever
 * runs a batch.
 */
struct rcu_cpu {
    struct spinlock lock;
    struct rcu_list next, wait, done;
    unsigned int queued; /* on the lists, or in the batch that runs */
    unsigned int most;   /* RCU_BLIMIT, or RCU_QHIMARK past that many */
    int running;         /* a batch runs, whose callbacks are off `done` */
    /* The grace-period thread's alone: the count the grace period began
     * with, and whether it still waits for the processor. */
    unsigned int snap;
    int watched;
#ifndef RACH2_HOSTTEST
    wait_queue_t wq; /* the processor's thread, while `done` is empty */
#endif
} __attribute__((aligned(64)));

static struct rcu_cpu rcu_cpus[NR_CPUS];

/* The grace periods ended, which only the grace-period thread counts. */
static volatile uint32_t gp_done;

/** A full barrier: a locked exchange, as `mb_here` in proc/membarrier.c. */
static void rcu_mb(void)
{
    volatile unsigned int word = 0;

    (void)arch_atomic_xchg(&word, 0);
}

/** Add `n` to the running processor's count with interrupts off: no
 * interrupt on this processor comes between the read and the exchange. */
static void count_add(unsigned int n)
{
    volatile unsigned int *seq = &rcu_counts[arch_cpu_id()].seq;

    (void)arch_atomic_xchg(seq, *seq + n);
}

void rcu_qs(void)
{
    lockdep_rcu_quiet((uintptr_t)(const char *)__builtin_return_address(0));
    count_add(2u);
}

void rcu_tick(int user)
{
    if (user) {
        count_add(2u);
    }
}

void rcu_idle_enter(void)
{
    count_add(1u);
}

void rcu_idle_exit(void)
{
    count_add(1u);
}

int rcu_irq_enter(void)
{
    if ((rcu_counts[arch_cpu_id()].seq & 1u) == 0) {
        return 0;
    }
    count_add(1u);
    return 1;
}

void rcu_irq_exit(int was)
{
    if (was) {
        count_add(1u);
    }
}

uint32_t rcu_gp_completed(void)
{
    return gp_done;
}

/** The sum over the processors, each read without its lock. A callback
 * counts until its batch has ended, so a sum of 0 says that all have
 * returned. */
uint32_t rcu_callbacks_pending(void)
{
    uint32_t n = 0;
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        n += *(volatile unsigned int *)&rcu_cpus[c].queued;
    }
    return n;
}

/** Append the callbacks of `from` to `to` and leave `from` empty. */
static void list_join(struct rcu_list *to, struct rcu_list *from)
{
    if (!from->head) {
        return;
    }
    if (to->head) {
        to->last->next = from->head;
    } else {
        to->head = from->head;
    }
    to->last = from->last;
    to->count += from->count;
    from->head = NULL;
    from->last = NULL;
    from->count = 0;
}

#ifndef RACH2_HOSTTEST
static void gp_kick(int hurry, int many);
#else
/** The host tests run the grace periods themselves. */
static void gp_kick(int hurry, int many)
{
    (void)hurry;
    (void)many;
}
#endif

/**
 * Queue `head` on the running processor with `func` to call, and wake the
 * grace-period thread, at once with `hurry`. The callback that makes the
 * processor's more than RCU_QHIMARK takes the limit off its batches and
 * hurries the grace period, as Linux's `call_rcu_core` does
 * (kernel/rcu/tree.c:3024-3037).
 */
static void callback_queue(struct rcu_head *head, void (*func)(struct rcu_head *head), int hurry)
{
    struct rcu_cpu *c = &rcu_cpus[arch_cpu_id()];
    struct rcu_list one;
    int many = 0;
    uint32_t flags;

    head->func = func;
    head->next = NULL;
    one.head = head;
    one.last = head;
    one.count = 1;
    flags = spin_lock_irqsave(&c->lock);
    list_join(&c->next, &one);
    c->queued++;
    if (c->queued > RCU_QHIMARK) {
        hurry |= c->most != RCU_QHIMARK;
        c->most = RCU_QHIMARK;
        many = c->done.head != NULL || c->queued > RCU_QOVLD;
    }
    spin_unlock_irqrestore(&c->lock, flags);
    gp_kick(hurry, many);
}

void call_rcu(struct rcu_head *head, void (*func)(struct rcu_head *head))
{
    callback_queue(head, func, 0);
}

void call_rcu_hurry(struct rcu_head *head, void (*func)(struct rcu_head *head))
{
    callback_queue(head, func, 1);
}

/**
 * The callbacks move under each processor's lock, so an updater's stores
 * before its `call_rcu`, the unlinking of what the callback frees among
 * them, are seen by every read below; the barrier keeps the counts' reads
 * after them, as Linux orders the start of a grace period after the
 * callbacks it covers (`rcu_gp_init`, kernel/rcu/tree.c:1800).
 */
int rcu_gp_begin(void)
{
    int c, any = 0;

    for (c = 0; c < NR_CPUS; c++) {
        struct rcu_cpu *r = &rcu_cpus[c];
        uint32_t flags = spin_lock_irqsave(&r->lock);

        any |= r->next.head != NULL;
        list_join(&r->wait, &r->next);
        spin_unlock_irqrestore(&r->lock, flags);
    }
    if (!any) {
        return 0;
    }
    rcu_mb();
    for (c = 0; c < NR_CPUS; c++) {
        rcu_cpus[c].watched = cpu_table[c].online != 0;
        rcu_cpus[c].snap = rcu_counts[c].seq;
    }
    return 1;
}

/**
 * A processor has passed a quiescent state once its count has moved from
 * the grace period's first reading, or when that reading was odd, made in
 * an idle wait, in which it can be in no read section; one that has gone
 * offline is waited for no more, as Linux's `rcutree_report_cpu_dead`
 * takes a processor out of the grace periods (kernel/rcu/tree.c:5207).
 * The exchange that moved the count is a full barrier on that processor,
 * so its read sections before it have ended for every reader of the
 * count.
 */
int rcu_gp_ended(void)
{
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        struct rcu_cpu *r = &rcu_cpus[c];

        if (!r->watched) {
            continue;
        }
        if (!cpu_table[c].online || (r->snap & 1u) || rcu_counts[c].seq != r->snap) {
            r->watched = 0;
            continue;
        }
        return 0;
    }
    return 1;
}

/** Whether a batch has run until `until`, a time of the monotonic clock, or
 * has no such limit, 0. A host test has no clock. */
static int batch_late(int64_t until)
{
#ifdef RACH2_HOSTTEST
    (void)until;
    return 0;
#else
    return until != 0 && rtc_monotonic_ns() >= until;
#endif
}

/** The time at which a batch that begins now is late. */
static int64_t batch_until(void)
{
#ifdef RACH2_HOSTTEST
    return 0;
#else
    return rtc_monotonic_ns() + RCU_BATCH_NS;
#endif
}

/**
 * Run a batch of the callbacks of `r` whose grace period has ended, Linux's
 * `rcu_do_batch` (kernel/rcu/tree.c:2528): `most` of them, or more of a long
 * list, for RCU_BATCH_NS at most, in process context with no lock held. The
 * rest goes back before those that came meanwhile, and a second caller
 * leaves at once, so that they run in their order. It does not sleep.
 */
static void batch_run(struct rcu_cpu *r)
{
    struct rcu_list mine;
    unsigned int most, ran = 0;
    int64_t until = 0;
    uint32_t flags = spin_lock_irqsave(&r->lock);

    if (r->running || !r->done.head) {
        spin_unlock_irqrestore(&r->lock, flags);
        return;
    }
    mine = r->done;
    r->done.head = NULL;
    r->done.last = NULL;
    r->done.count = 0;
    r->running = 1;
    most = mine.count >> RCU_DIVISOR;
    most = most > r->most ? most : r->most;
    spin_unlock_irqrestore(&r->lock, flags);
    if (most > RCU_TIMED) {
        until = batch_until();
    }
    while (mine.head && ran < most && (ran % 32u != 31u || !batch_late(until))) {
        struct rcu_head *h = mine.head;

        mine.head = h->next;
        h->func(h);
        ran++;
    }
    mine.count -= ran;
    flags = spin_lock_irqsave(&r->lock);
    if (mine.head) {
        list_join(&mine, &r->done);
        r->done = mine;
    }
    r->running = 0;
    r->queued -= ran;
    if (r->queued <= RCU_QLOWMARK) {
        r->most = RCU_BLIMIT;
    }
    spin_unlock_irqrestore(&r->lock, flags);
}

/** Have the callbacks run that a grace period has just given `r`: by its
 * processor's thread, or here in a host test, which has none. */
static void batch_start(struct rcu_cpu *r)
{
#ifndef RACH2_HOSTTEST
    wq_wake(&r->wq, 0);
#else
    while (r->done.head) {
        batch_run(r);
    }
#endif
}

/**
 * The callbacks of a processor that went offline go to the caller's, so that
 * none is lost, as Linux moves such a processor's callbacks to a live one
 * (`rcutree_migrate_callbacks`, kernel/rcu/tree.c:5248). A processor that had
 * none in the grace period is not woken, so that an idle one stays in its
 * halt. The barrier orders the frees after the counts' reads that ended the
 * grace period.
 */
void rcu_gp_finish(void)
{
    int c;

    rcu_mb();
    gp_done++;
    for (c = 0; c < NR_CPUS; c++) {
        struct rcu_cpu *r = &rcu_cpus[c];
        struct rcu_list ended;
        uint32_t flags = spin_lock_irqsave(&r->lock);
        int ready;

        ended = r->wait;
        r->wait.head = NULL;
        r->wait.last = NULL;
        r->wait.count = 0;
        if (!cpu_table[c].online) {
            list_join(&r->done, &ended);
            ended = r->done;
            r->done.head = NULL;
            r->done.last = NULL;
            r->done.count = 0;
            r->queued -= ended.count;
            spin_unlock(&r->lock);
            r = &rcu_cpus[arch_cpu_id()];
            spin_lock(&r->lock);
            r->queued += ended.count;
        }
        ready = ended.head != NULL;
        list_join(&r->done, &ended);
        spin_unlock_irqrestore(&r->lock, flags);
        if (ready) {
            batch_start(r);
        }
    }
}

#ifndef RACH2_HOSTTEST

/* The grace-period thread, and the queue it sleeps on for callbacks and
 * for the ticks of a grace period under way. */
static process_t *gp_thread;
static wait_queue_t gp_wait;

/* 1 while the thread sleeps, or is about to, with no callback queued: the
 * first `call_rcu` then takes it back to 0 and wakes the thread. */
static volatile unsigned int gp_asleep;

/* Set by `call_rcu_hurry`, for the thread to begin its next grace period
 * without waiting for the tick. */
static volatile unsigned int gp_hurry;

/** Wake the grace-period thread for a callback just queued: always with
 * `hurry`, and otherwise for the first one after it went to sleep. It finds
 * every later callback itself, since it looks at the lists again before it
 * sleeps. With `many` on the processor the thread that queued one more sees
 * to them at its return to user mode (`rcu_relieve`).
 * The grace-period thread stores `gp_asleep` and the caller its callback,
 * each with a full barrier before it looks at the other's, so that one of the
 * two sees the other's. */
static void gp_kick(int hurry, int many)
{
    if (!gp_thread) {
        return;
    }
    if (many) {
        proc_work_set(current_proc, WORK_RCU);
    }
    if (hurry) {
        (void)arch_atomic_xchg(&gp_hurry, 1);
    } else {
        rcu_mb();
    }
    if (hurry || (gp_asleep && arch_atomic_xchg(&gp_asleep, 0))) {
        wq_wake(&gp_wait, 0);
    }
}

/** Whether a callback waits on some processor for a grace period to begin;
 * read without the locks, since `call_rcu` wakes the thread after its
 * callback is on its list. */
static int gp_wanted(void *arg)
{
    int c;

    (void)arg;
    for (c = 0; c < NR_CPUS; c++) {
        if (*(struct rcu_head *const volatile *)&rcu_cpus[c].next.head) {
            return 1;
        }
    }
    return 0;
}

/** Whether the tick `*arg` has come. */
static int gp_tick_due(void *arg)
{
    return tick_count() >= *(const uint64_t *)arg;
}

/** Whether the tick `*arg` has come or a callback does not wait for it. */
static int gp_begin_due(void *arg)
{
    return gp_hurry || gp_tick_due(arg);
}

/** Sleep until the next tick, or until `due` says otherwise, `gp_tick_due` or
 * `gp_begin_due`. */
static void gp_sleep_tick(wq_cond_fn due)
{
    uint64_t next;
    uint32_t flags = kirq_save();

    next = tick_count() + 1u;
    current_proc->wakeup_tick = next;
    kirq_restore(flags);
    (void)wq_wait_event_idle(&gp_wait, due, &next);
    current_proc->wakeup_tick = 0;
}

/**
 * The grace-period thread, Linux's `rcu_gp_kthread` (kernel/rcu/tree.c:2229):
 * sleep until a callback is queued, begin a grace period at the next tick,
 * look at each tick whether it has ended, and give its callbacks to their
 * processors' threads. The wait for the tick gathers the callbacks of a
 * program that makes and removes files, one or two a call, which would
 * otherwise wake the thread for each, as Linux's `call_rcu` leaves the start
 * of a grace period to the tick (`rcu_sched_clock_irq`,
 * kernel/rcu/tree.c:2654); a callback of `call_rcu_hurry` ends the wait. Its
 * own sleeps are its processor's quiescent states, and so is the point just
 * after it begins a grace period: the thread is in no read section, and no
 * other thread can be in one on its processor, since none is switched out
 * inside one. With one processor online, or the others idle, the grace period
 * then ends at once, as Linux's `rcu_blocking_is_gp` takes the caller's own
 * context for the grace period on one processor.
 */
static void gp_main(void)
{
    uint32_t flags;

    arch_irq_enable();
    for (;;) {
        (void)arch_atomic_xchg(&gp_asleep, 1);
        (void)wq_wait_event_idle(&gp_wait, gp_wanted, NULL);
        gp_asleep = 0;
        gp_sleep_tick(gp_begin_due);
        (void)arch_atomic_xchg(&gp_hurry, 0);
        if (!rcu_gp_begin()) {
            continue;
        }
        flags = kirq_save();
        rcu_qs();
        kirq_restore(flags);
        while (!rcu_gp_ended()) {
            gp_sleep_tick(gp_tick_due);
        }
        rcu_gp_finish();
    }
}

/** Whether callbacks of the processor `arg` are ready to run. */
static int batch_ready(void *arg)
{
    return *(struct rcu_head *const volatile *)&((struct rcu_cpu *)arg)->done.head != NULL;
}

/**
 * A processor's own thread, which runs the callbacks queued there, as Linux's
 * `rcuc/N` does where its softirq does not (`rcu_cpu_kthread`,
 * kernel/rcu/tree.c). It lets others in after each batch.
 */
static void batch_main(void)
{
    struct rcu_cpu *r = current_proc->kthread_data;

    arch_irq_enable();
    for (;;) {
        (void)wq_wait_event_idle(&r->wq, batch_ready, r);
        while (batch_ready(r)) {
            batch_run(r);
            sched_service_point();
        }
    }
}

/* A `synchronize_rcu` under way: the callback marks it done and wakes the
 * caller, whose stack holds it. */
struct rcu_sync {
    struct rcu_head head; /* first, so that the callback's head is the record */
    wait_queue_t wq;
    volatile int done;
};

/** The callback of `synchronize_rcu`: `wq_complete` lets go of the record
 * before its caller can return. */
static void sync_done(struct rcu_head *head)
{
    struct rcu_sync *s = (struct rcu_sync *)head;

    wq_complete(&s->wq, &s->done);
}

/** Whether the grace period of `synchronize_rcu`'s record `arg` has ended. */
static int sync_ended(void *arg)
{
    return ((const struct rcu_sync *)arg)->done;
}

/** Sleep until a callback of the caller's own has run, and with it those that
 * its processor had queued before, as Linux's `wait_rcu_gp`. */
static void sync_wait(void)
{
    struct rcu_sync s;

    k_memset(&s, 0, sizeof(s));
    wait_queue_init(&s.wq);
    call_rcu_hurry(&s.head, sync_done);
    (void)wq_wait_event_nointr(&s.wq, sync_ended, &s);
}

/** A grace period is a callback's. Before the thread starts only the boot
 * processor runs. */
void synchronize_rcu(void)
{
    if (gp_thread && smp_cpu_count() >= 2) {
        sync_wait();
    }
}

/**
 * What the batch leaves wakes the processor's thread, which may have found
 * `done` empty while the batch ran and gone to sleep. The wait is for a grace
 * period that comes late, as when the host of a virtual machine holds a
 * processor back: no batch can free anything then, and the kernel's heap,
 * whose size has a bound here, would fill.
 */
void rcu_relieve(void)
{
    struct rcu_cpu *r = &rcu_cpus[arch_cpu_id()];

    if (!batch_ready(r) && r->queued > RCU_QOVLD) {
        sync_wait();
        return;
    }
    batch_run(r);
    if (batch_ready(r)) {
        wq_wake(&r->wq, 0);
    }
}

#endif /* !RACH2_HOSTTEST */

/** The threads are made ready before the first program runs; a boot that
 * cannot make them stops, since no callback would ever run. */
void rcu_init(void)
{
    int c;
#ifndef RACH2_HOSTTEST
    char name[] = "rcuc/00";
#endif

    for (c = 0; c < NR_CPUS; c++) {
        spin_lock_init(&rcu_cpus[c].lock, "rcu_cpu->lock");
        rcu_cpus[c].most = RCU_BLIMIT;
    }
#ifndef RACH2_HOSTTEST
    for (c = 0; c < NR_CPUS; c++) {
        wait_queue_init(&rcu_cpus[c].wq);
        if (!cpu_table[c].online) {
            continue;
        }
        name[5] = (char)(c < 10 ? '0' + c : '0' + c / 10);
        name[6] = (char)(c < 10 ? 0 : '0' + c % 10);
        if (!kthread_create_on_cpu(name, batch_main, &rcu_cpus[c], c)) {
            k_panic("rcu: rcuc: no record or stack for a processor's thread");
        }
    }
    wait_queue_init(&gp_wait);
    gp_thread = kthread_create("rcu_sched", gp_main);
    if (!gp_thread) {
        k_panic("rcu: rcu_sched: no record or stack for it");
    }
#endif
}
