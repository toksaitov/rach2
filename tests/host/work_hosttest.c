/**
 * Check `sys/proc/work.c`, the queues of work that may sleep, included whole
 * with `sys/hrtimer.c`, whose processors are the test's threads too.
 *
 * host-deps: rach2/sys/lib/rbtree.c tests/host/compat/host_threads.c
 * host-deps: tests/host/compat/kirq_none.c
 * host-cflags: -pthread -DRACH2_HOST_CPU
 *
 * Each thread of a queue is a host thread and a processor of its own, and so
 * is each caller. The timers are the kernel's, over a clock the test sets; the
 * test makes their passes (`clock_to`). The spinlocks wait, and a wait queue
 * is a list of threads that sleep, of which `wq_wake_first` wakes one, so that
 * a wake that work.c leaves out leaves a row waiting for ever.
 *
 * The rows check what work.h promises: the order of an ordered queue, one work
 * at a time; a work queued while it runs, which runs once more and in no other
 * thread meanwhile; works that sleep, beside which others run, up to the most
 * threads a queue has; a time given, moved, brought forward and taken back; a
 * stop that waits, also of a work that starts itself again; a work that frees
 * its record or uses it for another, whose timer may be in its tree still or
 * its function late for the lock; a flush, which waits for what was queued
 * before it alone; calls that would wait for themselves; no memory for a
 * thread; a work that leaves the big lock held; and works queued before the
 * threads run.
 *
 * The last rows run four callers at once, which queue, delay and stop works
 * they share and works of their own, whose records they free after the stop. No
 * work may run in two threads at once, each must run after its last queueing,
 * and AddressSanitizer reports a record read after it was freed.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "host_threads.h"

/* Each thread is a processor of its own (`arch_cpu_id`). */
#define host_cpu (*host_cpu_word())
#include "../../rach2/sys/hrtimer.c"
#include "../../rach2/sys/proc/work.c"

/* The host's own, whose headers define the kernel's integer types too. */
void *calloc(size_t n, size_t size);
void free(void *p);
int sched_yield(void);

#define CALLERS 4
#define SHARED  6
#define ROUNDS  20000

static int fails;

#define CHECK(ok, what)                           \
    do {                                          \
        if (!(ok)) {                              \
            printf("work: FAILED: %s\n", (what)); \
            fails++;                              \
        }                                         \
    } while (0)

/* ---- the kernel around it ---- */

struct percpu cpu_table[NR_CPUS];
static process_t boot; /* the test's own thread */
static unsigned int cpus = 1;
static int64_t clock_ns = 1000;
static int memory_gone, stacks_gone, scheduler_off;
static int made_without_lock, nice_given;
static int logged;
static char last_log[160];

/** The word that holds the number of the processor the thread is. */
unsigned int *host_cpu_word(void)
{
    static __thread unsigned int number;

    return &number;
}

/** `*p`, read as another thread may write it. */
static int look(const int *p)
{
    return __atomic_load_n(p, __ATOMIC_SEQ_CST);
}

int64_t rtc_monotonic_ns(void)
{
    return __atomic_load_n(&clock_ns, __ATOMIC_SEQ_CST);
}

/** Nothing: the test makes the passes. */
void timer_queue_at(int64_t soft, int64_t ns)
{
    (void)soft;
    (void)ns;
}

void smp_service(void)
{}

void arch_relax(void)
{
    sched_yield();
}

void arch_irq_enable(void)
{}

int kirq_enabled(void)
{
    return 1;
}

/* The function of a timer on its way to `work_lock` (`late_pass`): whether the
 * thread runs one that is to be late, whether it stands there, and whether the
 * work's record is gone meanwhile, which it may not be. */
static __thread int late;
static int standing, record_gone;

void spin_lock(struct spinlock *lock)
{
    int i;

    if (late && lock == &work_lock) {
        __atomic_store_n(&standing, 1, __ATOMIC_SEQ_CST);
        for (i = 0; i < 5000 && !look(&record_gone); i++) {
            sched_yield();
        }
    }
    while (__atomic_exchange_n(&lock->locked, 1u, __ATOMIC_ACQUIRE) != 0) {
        sched_yield();
    }
}

void spin_unlock(struct spinlock *lock)
{
    __atomic_store_n(&lock->locked, 0u, __ATOMIC_RELEASE);
}

uint32_t spin_lock_irqsave(struct spinlock *lock)
{
    spin_lock(lock);
    return 0;
}

void spin_unlock_irqrestore(struct spinlock *lock, uint32_t flags)
{
    (void)flags;
    spin_unlock(lock);
}

/** The big lock is a count of the thread's holds: nothing here rests on it. */
void bkl_enter(void)
{
    this_cpu()->bkl_depth++;
}

void bkl_exit(void)
{
    this_cpu()->bkl_depth--;
}

int bkl_held(void)
{
    return this_cpu()->bkl_depth > 0;
}

int sched_is_enabled(void)
{
    return !look(&scheduler_off);
}

void sched_service_point(void)
{
    sched_yield();
}

void sched_set_priority(process_t *p, int policy, unsigned int rt, unsigned int pi, int32_t nice)
{
    (void)p;
    (void)policy;
    (void)rt;
    (void)pi;
    __atomic_store_n(&nice_given, (int)nice, __ATOMIC_SEQ_CST);
}

void *kzalloc(size_t size)
{
    return memory_gone ? NULL : calloc(1, size);
}

void kfree(void *p)
{
    free(p);
}

void klog(int level, const char *subsystem, const char *format, ...)
{
    va_list args;

    (void)level;
    (void)subsystem;
    va_start(args, format);
    vsnprintf(last_log, sizeof(last_log), format, args);
    va_end(args);
    __atomic_add_fetch(&logged, 1, __ATOMIC_SEQ_CST);
}

/** Whether one line was logged since the last call, with `words` in it. */
static int logged_once(const char *words)
{
    return __atomic_exchange_n(&logged, 0, __ATOMIC_SEQ_CST) == 1 && strstr(last_log, words);
}

/** Be the processor of the record `p` and run it. */
static void *thread_main(void *p)
{
    process_t *me = p;

    host_cpu = (unsigned int)me->cpu;
    current_proc = me;
    this_cpu()->bkl_depth = 1;
    me->kthread_entry();
    return NULL;
}

process_t *kthread_create_data(const char *name, void (*entry)(void), void *data)
{
    process_t *p = stacks_gone ? NULL : calloc(1, sizeof(*p));

    (void)name;
    made_without_lock |= !bkl_held();
    if (p) {
        p->cpu = (int)__atomic_fetch_add(&cpus, 1u, __ATOMIC_SEQ_CST);
        p->kthread_entry = entry;
        p->kthread_data = data;
        CHECK(p->cpu < NR_CPUS && host_thread_go(thread_main, p) == 0, "a thread is made");
    }
    return p;
}

/* ---- the wait queue: its list, and the sleeps on it ---- */

static struct spinlock lists; /* over every queue's list */
static int asleep[NR_CPUS];   /* the processors whose threads sleep */

void wait_queue_init(wait_queue_t *wq)
{
    wq->head = NULL;
}

/** Take the current thread off `wq` if it is there. */
static void leave(wait_queue_t *wq)
{
    struct wq_waiter **link;

    spin_lock(&lists);
    for (link = &wq->head; *link; link = &(*link)->next) {
        if (*link == &current_proc->waiter) {
            *link = current_proc->waiter.next;
            break;
        }
    }
    spin_unlock(&lists);
}

/** Sleep on `wq` until `cond(arg)`. */
static int wait_until(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    process_t *me = current_proc;
    struct wq_waiter **link;

    for (;;) {
        spin_lock(&lists);
        for (link = &wq->head; *link; link = &(*link)->next) {
        }
        me->waiter.proc = me;
        me->waiter.next = NULL;
        *link = &me->waiter;
        me->woken = 0;
        spin_unlock(&lists);
        if (cond(arg)) {
            leave(wq);
            return 0;
        }
        __atomic_store_n(&asleep[me->cpu], 1, __ATOMIC_SEQ_CST);
        host_park(&me->woken);
        __atomic_store_n(&asleep[me->cpu], 0, __ATOMIC_SEQ_CST);
    }
}

int wq_wait_event_idle(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    return wait_until(wq, cond, arg);
}

int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    return wait_until(wq, cond, arg);
}

/** Take the first sleeper off `wq` and wake it: whether there was one. */
static int wake_one(wait_queue_t *wq)
{
    struct wq_waiter *w;

    spin_lock(&lists);
    w = wq->head;
    if (w) {
        wq->head = w->next;
        host_unpark(&w->proc->woken);
    }
    spin_unlock(&lists);
    return w != NULL;
}

void wq_wake_first(wait_queue_t *wq, void (*fn)(struct process *first, void *arg), void *arg)
{
    (void)fn;
    (void)arg;
    (void)wake_one(wq);
}

void wq_wake_all(wait_queue_t *wq)
{
    while (wake_one(wq)) {
    }
}

/* ---- the works of the rows ---- */

/* A work that counts its runs and waits at its gate. */
struct probe {
    struct work work;
    int id;
    int shut;   /* a run waits while it is set */
    int runs;   /* how many have ended */
    int inside; /* whether one is under way */
};

static int twice;     /* a work ran in two threads at once */
static int order[32]; /* the numbers of the works in the order they ended */
static int ended_works;

/** Wait until `*p` is `value`. */
static void until(const int *p, int value)
{
    while (look(p) != value) {
        sched_yield();
    }
}

/** The run of a probe. */
static void probe_run(struct work *work)
{
    struct probe *p = rb_entry(work, struct probe, work);

    if (__atomic_exchange_n(&p->inside, 1, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&twice, 1, __ATOMIC_SEQ_CST);
    }
    until(&p->shut, 0);
    order[__atomic_fetch_add(&ended_works, 1, __ATOMIC_SEQ_CST) % 32] = p->id;
    __atomic_store_n(&p->inside, 0, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&p->runs, 1, __ATOMIC_SEQ_CST);
}

/** Make `n` probes with open gates, numbered from 0. */
static void probes(struct probe *p, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        memset(&p[i], 0, sizeof(p[i]));
        p[i].id = i;
        work_init(&p[i].work, probe_run);
    }
}

/** Open the gate of `p`. */
static void open_gate(struct probe *p)
{
    __atomic_store_n(&p->shut, 0, __ATOMIC_SEQ_CST);
}

/** Queue `p`, with its gate shut, on `q` and wait until it stands there. */
static void hold(struct workq *q, struct probe *p)
{
    p->shut = 1;
    CHECK(work_queue(q, &p->work) == 1, "a work is queued");
    until(&p->inside, 1);
}

/** Wait until a thread of `q` sleeps, so that the next work must wake it. */
static void rest(struct workq *q)
{
    int resting;

    do {
        spin_lock(&lists);
        resting = q->wait.head && look(&asleep[q->wait.head->proc->cpu]);
        spin_unlock(&lists);
        sched_yield();
    } while (!resting);
}

/** Set the clock to `ns` and run what is due on every processor, as the
 * caller's thread. */
static void clock_to(int64_t ns)
{
    unsigned int me = host_cpu, c, n = __atomic_load_n(&cpus, __ATOMIC_SEQ_CST);

    __atomic_store_n(&clock_ns, ns, __ATOMIC_SEQ_CST);
    for (c = 0; c < n; c++) {
        host_cpu = c;
        hrtimer_run();
    }
    host_cpu = me;
}

/** Before the first program: a work waits for the threads, and no call waits
 * for a work. Then the threads start. */
static void early_rows(void)
{
    static struct probe p[2];
    static struct work kept = WORK_INIT(probe_run);
    struct workq *q = workq_create("early", WORKQ_ORDERED | WORKQ_HIGH);

    probes(p, 2);
    CHECK(kept.fn == probe_run && work_cancel_wait(&kept) == 0, "a work in the image");
    CHECK(q && q->threads == 0 && shared.threads == 0, "no thread before the first program");
    CHECK(work_queue(q, &p[0].work) == 1 && work_queue(q, &p[0].work) == 0,
          "a work is queued once");
    CHECK(work_flush(q) == -EDEADLK && logged_once("early"), "a flush then is refused");
    CHECK(work_queue(work_shared, &p[1].work) == 1 && work_cancel_wait(&p[1].work) == 1,
          "a stop does not wait");
    bkl_enter();
    work_threads_start();
    bkl_exit();
    until(&p[0].runs, 1);
    CHECK(shared.threads == 1 && look(&nice_given) == -20, "each queue has a thread, of its nice");
    CHECK(work_flush(work_shared) == 0 && p[1].runs == 0, "the work stopped does not run");
}

/** An ordered queue, and a work queued while it runs. */
static void order_rows(void)
{
    static struct probe p[6];
    struct workq *q = workq_create("ordered", WORKQ_ORDERED);
    int i, same = 1;

    probes(p, 6);
    hold(q, &p[0]);
    ended_works = 0;
    for (i = 5; i > 0; i--) {
        CHECK(work_queue(q, &p[i].work) == 1, "a work behind another");
    }
    CHECK(work_queue(q, &p[0].work) == 1 && work_queue(q, &p[0].work) == 0,
          "a work is queued once more while it runs");
    CHECK(work_queue(work_shared, &p[3].work) == 0 && p[3].work.queue == q,
          "a work that waits stays on its queue");
    CHECK(work_pending(&p[2].work), "a work on its queue waits");
    CHECK(work_cancel(&p[2].work) == 1 && work_cancel(&p[2].work) == 0, "a work is taken off");
    CHECK(!work_pending(&p[2].work), "and waits no more");
    CHECK(work_cancel(&p[0].work) == 1 && work_queue(q, &p[0].work) == 1, "also the last");
    open_gate(&p[0]);
    CHECK(work_flush(q) == 0, "a flush");
    {
        static const int expected[] = {0, 5, 4, 3, 1, 0};

        for (i = 0; i < 6; i++) {
            same &= order[i] == expected[i];
        }
    }
    CHECK(same && ended_works == 6, "the works run one by one in the order queued");
    CHECK(q->threads == 1 && p[2].runs == 0, "in one thread, without the one taken off");
}

/** The works of a queue that is not ordered: beside each other, but none beside
 * itself. */
static void beside_rows(void)
{
    static struct probe p[WORKQ_THREADS], q[3];
    unsigned int i;

    probes(p, WORKQ_THREADS);
    probes(q, 3);
    hold(work_shared, &p[0]);
    CHECK(work_queue(work_shared, &p[0].work) == 1, "it is queued while it runs");
    CHECK(work_queue(work_shared, &q[0].work) == 1, "and another behind it");
    until(&q[0].runs, 1);
    CHECK(p[0].runs == 0 && p[0].work.state == WORK_THREAD, "which passes it, in another thread");
    for (i = 1; i < WORKQ_THREADS; i++) {
        hold(work_shared, &p[i]);
    }
    CHECK(work_queue(work_shared, &q[1].work) == 1, "a work with every thread asleep");
    CHECK(shared.threads == WORKQ_THREADS && shared.free == 0 && q[1].runs == 0 &&
              q[1].work.state == WORK_THREAD,
          "waits");
    open_gate(&p[3]);
    until(&q[1].runs, 1);
    for (i = 0; i < WORKQ_THREADS; i++) {
        open_gate(&p[i]);
    }
    CHECK(work_flush(work_shared) == 0 && p[0].runs == 2 && p[1].runs == 1, "all run in the end");
    CHECK(shared.threads == WORKQ_THREADS && shared.free == WORKQ_THREADS, "and the threads stay");
}

/** A time given to a work. */
static void time_rows(void)
{
    static struct probe p[2];
    struct workq *q = workq_create("timed", WORKQ_ORDERED);

    probes(p, 2);
    clock_to(10000);
    CHECK(work_delay(q, &p[0].work, 5000) == 1, "a time is given");
    clock_to(14999);
    CHECK(work_flush(q) == 0 && p[0].runs == 0, "the work does not run before it");
    CHECK(work_delay(q, &p[0].work, 5000) == 0, "the time is moved");
    work_timer_event(&p[0].work.timer);
    CHECK(p[0].work.state == WORK_TIME, "also when the first is just passing");
    clock_to(15000);
    CHECK(work_flush(q) == 0 && p[0].runs == 0, "away from the first");
    rest(q);
    clock_to(19999);
    CHECK(work_flush(q) == 0 && p[0].runs == 1, "the work runs at the second");
    rest(q);
    CHECK(work_delay(q, &p[0].work, 5000) == 1 && work_queue(q, &p[0].work) == 1,
          "a work that waits for its time is brought forward");
    CHECK(!hrtimer_queued(&p[0].work.timer), "and its timer stopped");
    CHECK(work_flush(q) == 0 && p[0].runs == 2, "and runs at once");
    clock_to(30000);
    CHECK(work_flush(q) == 0 && p[0].runs == 2, "but not again at the time");
    rest(q);
    CHECK(work_delay(q, &p[0].work, 0) == 1 && work_flush(q) == 0 && p[0].runs == 3,
          "no time is at once");
    CHECK(work_delay(q, &p[0].work, 100) == 1 && work_pending(&p[0].work) &&
              work_cancel(&p[0].work) == 1,
          "it waits for its time, and is stopped");
    CHECK(!hrtimer_queued(&p[0].work.timer), "with its timer");
    work_timer_event(&p[0].work.timer);
    clock_to(31000);
    CHECK(work_flush(q) == 0 && p[0].runs == 3, "and does not run");
    hold(q, &p[1]);
    CHECK(work_queue(q, &p[0].work) == 1 && work_delay(q, &p[0].work, 100) == 0,
          "a work on the queue is given a time");
    CHECK(p[0].work.state == WORK_TIME && q->first == NULL, "and leaves the queue");
    CHECK(work_delay(work_shared, &p[1].work, 100) == 1 && p[1].work.queue == q,
          "one that runs keeps its queue");
    open_gate(&p[1]);
    clock_to(32000);
    CHECK(work_flush(q) == 0 && p[0].runs == 4 && p[1].runs == 2, "both run at their times");
}

/* What a helper does while the test waits: once a caller sleeps on `ended`, it
 * opens `gate`, after it has had `then` run on `queue` behind a shut gate and
 * queued it once more. */
struct helper {
    struct work work;
    struct probe *gate, *then;
    struct workq *queue;
};

/** The run of a helper. */
static void helper_run(struct work *work)
{
    struct helper *h = rb_entry(work, struct helper, work);
    uint32_t flags;
    unsigned int asleep;

    do {
        flags = spin_lock_irqsave(&work_lock);
        asleep = waiting;
        spin_unlock_irqrestore(&work_lock, flags);
        sched_yield();
    } while (!asleep);
    if (h->then) {
        hold(h->queue, h->then);
        CHECK(work_queue(h->queue, &h->then->work) == 1, "works are queued during a flush");
    }
    open_gate(h->gate);
}

/* A work that queues itself again at each run, at once or after a time, the
 * third time when a stop waits for it. */
struct again {
    struct work work;
    int runs, ns;
};

/** Whether a stop waits for `work`. */
static int held_back(const struct work *work)
{
    uint32_t flags = spin_lock_irqsave(&work_lock);
    int held = work->held != 0;

    spin_unlock_irqrestore(&work_lock, flags);
    return held;
}

/** The run of `struct again`. */
static void again_run(struct work *work)
{
    struct again *a = rb_entry(work, struct again, work);

    if (__atomic_add_fetch(&a->runs, 1, __ATOMIC_SEQ_CST) == 3) {
        while (!held_back(work)) {
            sched_yield();
        }
    }
    if (a->ns) {
        (void)work_delay(work_shared, work, a->ns);
    } else {
        (void)work_queue(work_shared, work);
    }
}

/** Stops and flushes that wait. */
static void wait_rows(void)
{
    static struct probe p[3];
    static struct helper h;
    static struct again a;
    struct workq *q = workq_create("waits", WORKQ_ORDERED), *beside = workq_create("beside", 0);
    int i, runs;

    probes(p, 3);
    work_init(&h.work, helper_run);
    hold(q, &p[0]);
    h.gate = &p[0];
    CHECK(work_queue(q, &p[0].work) == 1 && work_queue(work_shared, &h.work) == 1, "a helper");
    CHECK(work_cancel_wait(&p[0].work) == 1 && p[0].runs == 1 && !p[0].inside,
          "a stop waits for the run, and takes the next one off");
    CHECK(work_flush(q) == 0 && p[0].runs == 1 && work_cancel_wait(&p[0].work) == 0, "for good");
    hold(q, &p[0]);
    CHECK(work_queue(q, &p[1].work) == 1 && work_queue(work_shared, &h.work) == 1, "a helper");
    CHECK(work_flush(q) == 0 && p[0].runs == 2 && p[1].runs == 1,
          "a flush waits for a work that runs and one that waits");
    hold(beside, &p[0]);
    h.then = &p[2];
    h.queue = beside;
    CHECK(work_queue(work_shared, &h.work) == 1, "a helper");
    CHECK(work_flush(beside) == 0 && p[0].runs == 3 && p[2].runs == 0 && p[2].inside,
          "and for none queued after it");
    open_gate(&p[2]);
    CHECK(work_flush(beside) == 0 && p[2].runs == 2 && waiting == 0, "nobody waits in the end");
    for (i = 0; i < 2; i++) {
        memset(&a, 0, sizeof(a));
        a.ns = i * 10;
        work_init(&a.work, again_run);
        CHECK(work_queue(work_shared, &a.work) == 1, "a work that starts itself again");
        while (look(&a.runs) < 3) {
            clock_to(clock_ns + 10);
        }
        (void)work_cancel_wait(&a.work);
        runs = look(&a.runs);
        clock_to(clock_ns + 1000);
        CHECK(work_flush(work_shared) == 0 && a.runs == runs, "is stopped too");
        CHECK(work_queue(work_shared, &a.work) == 1, "and may be started once more");
        (void)work_cancel_wait(&a.work);
    }
}

/* A work that calls what it may not, and one that keeps the big lock. */
static int answers[2], ran_wrong;
static struct workq *wrong_queue;

/** Wait for itself, and leave the big lock held. */
static void wrong_run(struct work *work)
{
    answers[0] = work_flush(wrong_queue);
    CHECK(logged_once("flush"), "which is logged");
    answers[1] = work_cancel_wait(work);
    CHECK(logged_once("cancel"), "which is logged");
    bkl_enter();
    __atomic_store_n(&ran_wrong, 1, __ATOMIC_SEQ_CST);
}

/** Free its own record. */
static void free_run(struct work *work)
{
    kfree(work);
    __atomic_store_n(&record_gone, 1, __ATOMIC_SEQ_CST);
}

/** Run the timers of the processor `arg` with their functions late for the
 * lock. */
static void *late_pass(void *arg)
{
    process_t me;

    memset(&me, 0, sizeof(me));
    host_cpu = (unsigned int)(size_t)arg;
    current_proc = &me;
    late = 1;
    hrtimer_run();
    late = 0;
    __atomic_store_n(&standing, 0, __ATOMIC_SEQ_CST);
    return NULL;
}

/** Give a new work of `q` a time on a processor of its own, and return the work
 * once the time has come and its timer's function stands before the lock. */
static struct work *late_work(struct workq *q)
{
    struct work *work = kzalloc(sizeof(*work));
    unsigned int me = host_cpu;

    work_init(work, free_run);
    record_gone = 0;
    host_cpu = __atomic_fetch_add(&cpus, 1u, __ATOMIC_SEQ_CST);
    CHECK(work_delay(q, work, 50) == 1, "a work with a time");
    __atomic_add_fetch(&clock_ns, 50, __ATOMIC_SEQ_CST);
    CHECK(host_thread_go(late_pass, (void *)(size_t)host_cpu) == 0, "a pass");
    host_cpu = me;
    until(&standing, 1);
    return work;
}

static int reused; /* the second work in the memory has run */

/** The second work in the memory of `reuse_run`'s. */
static void reused_run(struct work *work)
{
    (void)work;
    __atomic_store_n(&reused, 1, __ATOMIC_SEQ_CST);
}

/** Make its record another work's, and wait for that one. */
static void reuse_run(struct work *work)
{
    work_init(work, reused_run);
    CHECK(work_queue(work_shared, work) == 1, "a second work in the memory of the first");
    until(&reused, 1);
}

/** What a work may do to its record and may not do to itself. */
static void own_rows(void)
{
    struct workq *q = workq_create("own", WORKQ_ORDERED);
    static struct probe p;
    static struct work twin;
    struct work wrong, *gone;
    int i;

    wrong_queue = q;
    work_init(&wrong, wrong_run);
    CHECK(work_queue(q, &wrong) == 1 && work_flush(q) == 0 && ran_wrong, "a work runs");
    CHECK(answers[0] == -EDEADLK, "a flush of its own queue is refused");
    CHECK(answers[1] == 0, "and it does not wait for its own end");
    CHECK(logged_once("the big lock held"), "a lock left held is logged");
    probes(&p, 1);
    CHECK(work_queue(q, &p.work) == 1 && work_flush(q) == 0 && p.runs == 1, "and given back");
    for (i = 0; i < 3; i++) {
        gone = kzalloc(sizeof(*gone));
        work_init(gone, free_run);
        CHECK(i == 0 || work_delay(q, gone, 50) == 1, "a work that frees its record");
        CHECK(i == 2 || work_queue(q, gone) == 1, "is queued, once ahead of its time");
        clock_to(clock_ns + (i == 2 ? 50 : 0));
        CHECK(work_flush(q) == 0, "runs");
        clock_to(clock_ns + 1000);
    }
    gone = late_work(q);
    CHECK(work_queue(q, gone) == 1 && work_flush(q) == 0 && record_gone,
          "a work waits for its late timer before it frees its record");
    until(&standing, 0);
    gone = late_work(q);
    CHECK(work_cancel_wait(gone) == 1, "and so does a stop");
    free_run(gone);
    until(&standing, 0);
    work_init(&twin, reuse_run);
    CHECK(work_queue(work_shared, &twin) == 1, "a work that uses its record again");
    until(&reused, 1);
    CHECK(work_flush(work_shared) == 0, "which runs beside it");
}

/** No memory, and the scheduler off. */
static void short_rows(void)
{
    static struct probe p[3];
    struct workq *q;

    probes(p, 3);
    memory_gone = 1;
    CHECK(workq_create("none", 0) == NULL, "no memory for a queue");
    memory_gone = 0;
    stacks_gone = 1;
    q = queues;
    CHECK(workq_create("none", 0) == NULL && queues == q && logged_once("none"),
          "or for its first thread");
    stacks_gone = 0;
    q = workq_create("short", 0);
    stacks_gone = 1;
    hold(q, &p[0]);
    CHECK(logged_once("short") && q->threads == 1 && q->free == 0, "or for one more");
    CHECK(work_queue(q, &p[1].work) == 1 && work_queue(q, &p[2].work) == 1, "the works wait");
    open_gate(&p[0]);
    CHECK(work_flush(q) == 0 && p[2].runs == 1 && !look(&logged), "for the thread there is");
    stacks_gone = 0;
    hold(q, &p[0]);
    CHECK(q->threads == 2 && q->free == 1, "which gets another when it can");
    scheduler_off = 1;
    CHECK(work_flush(q) == -EDEADLK && logged_once("short"), "nothing is flushed at the end");
    CHECK(work_cancel_wait(&p[0].work) == 0 && p[0].inside, "and a stop does not wait");
    scheduler_off = 0;
    open_gate(&p[0]);
    CHECK(work_flush(q) == 0, "the end");
}

/* ---- four callers at once ---- */

/* A work that all queue: how often it was asked for, and what its last run
 * saw. */
struct wanted {
    struct work work;
    int asked, seen, inside;
};

/* A work of one caller, stopped and freed by it. */
struct private
{
    struct work work;
    int touched;
};

static struct wanted wanted[SHARED];
static struct workq *busy[2];

/** Note a run beside another of the same work, and what was asked so far. */
static void wanted_run(struct work *work)
{
    struct wanted *w = rb_entry(work, struct wanted, work);

    if (__atomic_exchange_n(&w->inside, 1, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&twice, 1, __ATOMIC_SEQ_CST);
    }
    __atomic_store_n(&w->seen, look(&w->asked), __ATOMIC_SEQ_CST);
    if (look(&w->asked) % 16 == 0) {
        sched_yield();
    }
    __atomic_store_n(&w->inside, 0, __ATOMIC_SEQ_CST);
}

/** Write to the record. */
static void private_run(struct work *work)
{
    struct private *p = rb_entry(work, struct private, work);

    __atomic_add_fetch(&p->touched, 1, __ATOMIC_SEQ_CST);
    sched_yield();
    __atomic_add_fetch(&p->touched, 1, __ATOMIC_SEQ_CST);
}

/** The next of a row of numbers from `*state`. */
static unsigned int next_random(unsigned int *state)
{
    *state = *state * 1103515245u + 12345u;
    return *state >> 16;
}

/** One caller. */
static void *caller(void *arg)
{
    unsigned int state = (unsigned int)(size_t)arg + 1u, i;
    process_t me;

    memset(&me, 0, sizeof(me));
    host_cpu = __atomic_fetch_add(&cpus, 1u, __ATOMIC_SEQ_CST);
    current_proc = &me;
    for (i = 0; i < ROUNDS; i++) {
        struct wanted *w = &wanted[next_random(&state) % SHARED];
        struct workq *q = busy[next_random(&state) % 2];
        struct private *p = kzalloc(sizeof(*p));

        __atomic_add_fetch(&w->asked, 1, __ATOMIC_SEQ_CST);
        switch (next_random(&state) % 8) {
        case 0:
            (void)work_cancel_wait(&w->work);
            break;
        case 1:
            (void)work_cancel(&w->work);
            break;
        case 2:
        case 3:
            (void)work_delay(q, &w->work, next_random(&state) % 40);
            break;
        default:
            (void)work_queue(q, &w->work);
            break;
        }
        work_init(&p->work, private_run);
        (void)work_delay(q, &p->work, next_random(&state) % 8);
        __atomic_add_fetch(&clock_ns, 3, __ATOMIC_SEQ_CST);
        hrtimer_run();
        if (next_random(&state) % 4 == 0) {
            (void)work_queue(busy[0], &p->work);
        }
        (void)work_cancel_wait(&p->work);
        CHECK(p->touched % 2 == 0, "a work stopped is not under way");
        kfree(p);
        if (i % 512 == 0) {
            CHECK(work_flush(q) == 0, "a flush beside the others");
        }
    }
    current_proc = NULL;
    return NULL;
}

/** Four callers beside each other, then each work once more. */
static void caller_rows(void)
{
    void *args[CALLERS];
    int i, lost = 0;

    busy[0] = work_shared;
    busy[1] = workq_create("busy", WORKQ_ORDERED);
    for (i = 0; i < SHARED; i++) {
        work_init(&wanted[i].work, wanted_run);
    }
    for (i = 0; i < CALLERS; i++) {
        args[i] = (void *)(size_t)i;
    }
    CHECK(host_threads_run(CALLERS, caller, args) == 0, "four threads");
    for (i = 0; i < SHARED; i++) {
        __atomic_add_fetch(&wanted[i].asked, 1, __ATOMIC_SEQ_CST);
        (void)work_queue(busy[1], &wanted[i].work);
    }
    CHECK(work_flush(busy[0]) == 0 && work_flush(busy[1]) == 0, "all is flushed");
    for (i = 0; i < SHARED; i++) {
        lost += wanted[i].seen != wanted[i].asked || wanted[i].work.state != WORK_NOTHING;
    }
    CHECK(lost == 0, "every work ran after it was queued last");
    CHECK(waiting == 0 && shared.free == shared.threads, "and nobody waits or runs");
}

/** Run the rows: 0 when every check passes, 1 otherwise. */
int main(void)
{
    current_proc = &boot;
    hrtimer_setup();
    early_rows();
    order_rows();
    beside_rows();
    time_rows();
    wait_rows();
    own_rows();
    short_rows();
    caller_rows();
    CHECK(!twice, "no work runs in two threads at once");
    CHECK(!made_without_lock, "a thread is made under the big lock");
    CHECK(!look(&logged), "nothing else is logged");
    if (fails) {
        printf("work_hosttest: %d check(s) failed\n", fails);
        return 1;
    }
    printf("work_hosttest: all checks passed\n");
    return 0;
}
