/**
 * Check `sys/hrtimer.c`, the timers of the kernel's parts, included whole.
 *
 * host-deps: rach2/sys/lib/rbtree.c tests/host/compat/host_threads.c
 * host-deps: tests/host/compat/kirq_none.c
 * host-cflags: -pthread -DRACH2_HOST_CPU
 *
 * The clock and the processor's number are the test's. The rows of one
 * thread check that a pass runs what is due in the order of the times, and
 * the timers of one time in the order of their starts; that the processor's
 * interrupt is asked for the first time still to come, and for none when the
 * tree is empty; that a function may start its own timer again, which for a
 * time already past waits for the next pass, start another that is earlier
 * than every other, and free its record; what a stop answers for a timer
 * that waits, that was never started and that is running; and that a timer
 * started on another processor moves to its tree, but not while its function
 * runs.
 *
 * The last rows run four processors as threads, with locks of the test's
 * own that wait. Each passes over its tree again and again beside starts of
 * shared timers by all of them. No timer's function may run on two
 * processors at once, and once all have stopped, each timer must have run
 * after its last start. Each thread also hands records with a started timer
 * to the next one, which stops the timer and frees the record: a function
 * that still ran would touch freed memory, which AddressSanitizer reports.
 */
#include <stdio.h>
#include <string.h>

#include "host_threads.h"

/* Each thread is a processor of its own, so the number that the kernel's
 * `arch_cpu_id` reads in a host test is a word of the thread's. */
#define host_cpu (*host_cpu_word())
#include "../../rach2/sys/hrtimer.c"

/* The host's own, whose headers define the kernel's integer types too. */
void *malloc(size_t size);
void free(void *p);
int sched_yield(void);

#define CPUS   4
#define SHARED 6
#define ROUNDS 60000

static int fails;

#define CHECK(ok, what)                              \
    do {                                             \
        if (!(ok)) {                                 \
            printf("hrtimer: FAILED: %s\n", (what)); \
            fails++;                                 \
        }                                            \
    } while (0)

static int64_t clock_ns = 1000;
static int64_t asked[CPUS];  /* what each processor last asked of its timer */
static int64_t softly[CPUS]; /* from when it takes any other interrupt */
static unsigned int asks[CPUS];

/** The word that holds the number of the processor the thread is. */
unsigned int *host_cpu_word(void)
{
    static __thread unsigned int number;

    return &number;
}

int64_t rtc_monotonic_ns(void)
{
    return __atomic_load_n(&clock_ns, __ATOMIC_SEQ_CST);
}

void timer_queue_at(int64_t soft, int64_t ns)
{
    asked[host_cpu] = ns;
    softly[host_cpu] = soft;
    asks[host_cpu]++;
}

void smp_service(void)
{}

void arch_relax(void)
{
    sched_yield();
}

void spin_lock(struct spinlock *lock)
{
    while (__atomic_exchange_n(&lock->locked, 1u, __ATOMIC_ACQUIRE) != 0) {
        sched_yield();
    }
}

void spin_unlock(struct spinlock *lock)
{
    __atomic_store_n(&lock->locked, 0u, __ATOMIC_RELEASE);
}

/* A timer that notes its runs in `order`. */
struct noted {
    struct hrtimer timer;
    int id;
};

static int order[16];
static int ran;

/** Note the run in `order`. */
static void note(struct hrtimer *timer)
{
    order[ran++] = rb_entry(timer, struct noted, timer)->id;
}

/** Whether the runs since the last call were those of `ids`, in order. */
static int ran_were(const int *ids, int n)
{
    int same = ran == n && memcmp(order, ids, (size_t)n * sizeof(*ids)) == 0;

    ran = 0;
    return same;
}

/** The order of the runs, and what each start and pass asks for. */
static void order_rows(void)
{
    static const int64_t at[] = {5000, 3000, 9000, 3000, 7000};
    static const int due[] = {1, 3, 0}, rest[] = {4, 2};
    struct noted t[5];
    int i;

    for (i = 0; i < 5; i++) {
        t[i].id = i;
        hrtimer_init(&t[i].timer, note);
        CHECK(!hrtimer_active(&t[i].timer), "a new timer is not started");
        hrtimer_start(&t[i].timer, at[i]);
        CHECK(asked[0] == (i == 0 ? 5000 : 3000), "a start asks for the first time alone");
    }
    CHECK(asks[0] == 2, "a start of a later timer asks for nothing");
    hrtimer_run();
    CHECK(ran == 0 && asked[0] == 3000, "a pass before the first time runs none");
    clock_ns = 5000;
    hrtimer_run();
    CHECK(ran_were(due, 3), "a pass runs what is due, by time and then by start");
    CHECK(asked[0] == 7000, "a pass asks for the next time");
    CHECK(!hrtimer_active(&t[0].timer) && hrtimer_active(&t[4].timer), "a timer runs once");
    CHECK(!hrtimer_queued(&t[0].timer) && hrtimer_queued(&t[4].timer), "and waits no more");
    hrtimer_start(&t[4].timer, 9000);
    hrtimer_start(&t[2].timer, 8000);
    hrtimer_start(&t[4].timer, 6000);
    clock_ns = 9000;
    hrtimer_run();
    CHECK(ran_were(rest, 2) && asked[0] == 0, "a start again replaces the time, and an empty "
                                              "tree asks for no interrupt");
    hrtimer_start(&t[0].timer, -5);
    CHECK(asked[0] == 1, "a time before the boot is the first there is");
    CHECK(hrtimer_cancel(&t[0].timer) == 1 && hrtimer_cancel(&t[0].timer) == 0, "a stop");
    CHECK(hrtimer_try_to_cancel(&t[1].timer) == 0, "a stop of a timer that has run");
    hrtimer_run();
    CHECK(ran == 0 && asked[0] == 0, "a stopped timer does not run");
}

/** Timers that may be late: what they ask for, and when they run. */
static void slack_rows(void)
{
    static const int first[] = {0}, both[] = {2, 1};
    struct noted t[3];
    int i;

    for (i = 0; i < 3; i++) {
        t[i].id = i;
        hrtimer_init(&t[i].timer, note);
    }
    clock_ns = 10000;
    hrtimer_start_range(&t[0].timer, 11000, 4000);
    CHECK(asked[0] == 15000 && softly[0] == 11000, "a timer that may be late asks for its latest");
    hrtimer_start_range(&t[1].timer, 11500, 8000);
    CHECK(asked[0] == 15000, "one that may be later still asks for nothing");
    clock_ns = 10999;
    hrtimer_run();
    CHECK(ran == 0 && asked[0] == 15000 && softly[0] == 11000, "neither runs before its time");
    clock_ns = 11000;
    hrtimer_run();
    CHECK(ran_were(first, 1) && asked[0] == 19500 && softly[0] == 11500,
          "an interrupt at its time runs it early in its slack");
    hrtimer_start(&t[2].timer, 12000);
    CHECK(asked[0] == 12000 && softly[0] == 12000, "an exact timer comes before its latest");
    clock_ns = 12000;
    hrtimer_run();
    CHECK(ran_were(both, 2) && asked[0] == 0, "whose interrupt serves both");
}

static int again_runs;
static struct noted early;

/** Start itself for a time already past, and a timer earlier than the rest. */
static void again(struct hrtimer *timer)
{
    again_runs++;
    CHECK(hrtimer_try_to_cancel(timer) == -1 && hrtimer_active(timer),
          "a stop within the function");
    CHECK(!hrtimer_queued(timer), "a timer whose function runs does not wait");
    hrtimer_start(timer, clock_ns - 500);
    CHECK(hrtimer_queued(timer), "until the function starts it");
    hrtimer_start(&early.timer, clock_ns + 10);
}

/** Free the record its timer is in. */
static void run_and_free(struct hrtimer *timer)
{
    free(rb_entry(timer, struct noted, timer));
    ran++;
}

/** Another processor starts the timer while its function runs here. */
static void elsewhere(struct hrtimer *timer)
{
    ran++;
    host_cpu = 1;
    hrtimer_start(timer, clock_ns + 100);
    host_cpu = 0;
}

/** Functions that start and stop timers, their own among them. */
static void function_rows(void)
{
    struct noted t, *gone = malloc(sizeof(*gone));
    unsigned int before;

    clock_ns = 20000;
    hrtimer_init(&t.timer, again);
    hrtimer_init(&early.timer, note);
    hrtimer_start(&t.timer, 20000);
    before = asks[0];
    hrtimer_run();
    CHECK(again_runs == 1, "a timer started again for a past time waits for the next pass");
    CHECK(asked[0] == 20001 && asks[0] == before + 1, "a pass asks once, for what it started");
    clock_ns = 20001;
    hrtimer_run();
    CHECK(again_runs == 2 && asked[0] == 20002, "the next pass runs it");
    CHECK(hrtimer_cancel(&t.timer) == 1, "a stop of a timer that starts itself");
    hrtimer_run();
    CHECK(asked[0] == 20011, "the timer that a function started waits");
    CHECK(hrtimer_cancel(&early.timer) == 1, "and is stopped");
    hrtimer_init(&gone->timer, run_and_free);
    hrtimer_start(&gone->timer, 20001);
    ran = 0;
    hrtimer_run();
    CHECK(ran == 1, "a function that frees its record");
    ran = 0;
    hrtimer_init(&t.timer, elsewhere);
    hrtimer_start(&t.timer, 20001);
    before = asks[1];
    hrtimer_run();
    CHECK(ran == 1 && asked[0] == 20101 && asks[1] == before,
          "a start from elsewhere while the function runs stays with its processor");
    host_cpu = 1;
    hrtimer_start(&t.timer, 20050);
    CHECK(asked[1] == 20050, "a start from elsewhere moves a timer that waits");
    host_cpu = 0;
    clock_ns = 30000;
    ran = 0;
    hrtimer_run();
    CHECK(ran == 0 && asked[0] == 0, "it has left the first tree");
    host_cpu = 1;
    CHECK(hrtimer_cancel(&t.timer) == 1, "and is in the second");
    host_cpu = 0;
}

/* A timer that every processor starts: how often a start was asked for, the
 * count its last run saw, and whether it runs now. */
struct shared {
    struct hrtimer timer;
    unsigned int starts, seen;
    int inside;
};

/* A record handed to the next processor, which stops and frees it. */
struct handed {
    struct hrtimer timer;
    unsigned int touched;
};

static struct shared shared[SHARED];
static struct handed *slot[CPUS];
static int twice, live;

/** Keep a function running for `n` turns, for others to meet it. */
static void pause_a_little(unsigned int n)
{
    volatile unsigned int i;

    for (i = 0; i < n; i++) {
    }
}

/** Note a run beside another of the same timer, and the starts so far. */
static void shared_fn(struct hrtimer *timer)
{
    struct shared *s = rb_entry(timer, struct shared, timer);

    if (__atomic_exchange_n(&s->inside, 1, __ATOMIC_SEQ_CST) != 0) {
        __atomic_store_n(&twice, 1, __ATOMIC_SEQ_CST);
    }
    __atomic_store_n(&s->seen, __atomic_load_n(&s->starts, __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST);
    pause_a_little(60);
    __atomic_store_n(&s->inside, 0, __ATOMIC_SEQ_CST);
}

/** Write to the record for a while. */
static void handed_fn(struct hrtimer *timer)
{
    volatile unsigned int *touched = &rb_entry(timer, struct handed, timer)->touched;
    int i;

    for (i = 0; i < 20; i++) {
        (*touched)++;
        pause_a_little(5);
    }
}

/** The next of a row of numbers from `*state`. */
static unsigned int next_random(unsigned int *state)
{
    *state = *state * 1103515245u + 12345u;
    return *state >> 16;
}

/** One processor: its starts, its passes, and the records of the one before
 * it, which it stops and frees. */
static void *processor(void *arg)
{
    unsigned int me = (unsigned int)(size_t)arg, state = me + 1u, i;

    host_cpu = me;
    for (i = 0; i < ROUNDS; i++) {
        int64_t now = __atomic_add_fetch(&clock_ns, 3, __ATOMIC_SEQ_CST);
        struct shared *s = &shared[next_random(&state) % SHARED];
        struct handed *h;

        __atomic_add_fetch(&s->starts, 1u, __ATOMIC_SEQ_CST);
        hrtimer_start(&s->timer, now + next_random(&state) % 40u);
        hrtimer_run();
        h = malloc(sizeof(*h));
        h->touched = 0;
        hrtimer_init(&h->timer, handed_fn);
        hrtimer_start(&h->timer, now + next_random(&state) % 8u);
        h = __atomic_exchange_n(&slot[(me + 1u) % CPUS], h, __ATOMIC_SEQ_CST);
        if (h) {
            (void)hrtimer_cancel(&h->timer);
            free(h);
        }
        hrtimer_run();
        h = __atomic_exchange_n(&slot[me], NULL, __ATOMIC_SEQ_CST);
        if (h) {
            (void)hrtimer_cancel(&h->timer);
            free(h);
        }
    }
    /* The trees are emptied once nobody starts a timer any more. */
    __atomic_sub_fetch(&live, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&live, __ATOMIC_SEQ_CST) != 0) {
        sched_yield();
    }
    __atomic_add_fetch(&clock_ns, 1000, __ATOMIC_SEQ_CST);
    hrtimer_run();
    return NULL;
}

/** Four processors at once. */
static void processor_rows(void)
{
    void *args[CPUS];
    int i, lost = 0;

    for (i = 0; i < SHARED; i++) {
        hrtimer_init(&shared[i].timer, shared_fn);
    }
    for (i = 0; i < CPUS; i++) {
        args[i] = (void *)(size_t)i;
    }
    live = CPUS;
    CHECK(host_threads_run(CPUS, processor, args) == 0, "four threads");
    for (i = 0; i < SHARED; i++) {
        lost += shared[i].seen != shared[i].starts || hrtimer_active(&shared[i].timer);
    }
    for (i = 0; i < CPUS; i++) {
        if (slot[i]) {
            (void)hrtimer_cancel(&slot[i]->timer);
            free(slot[i]);
        }
        CHECK(bases[i].timers.rb_root.rb_node == NULL && bases[i].timers.rb_leftmost == NULL,
              "every tree is empty at the end");
    }
    CHECK(!twice, "no timer runs on two processors at once");
    CHECK(lost == 0, "every timer ran after its last start");
}

/** Run the rows: 0 when every check passes, 1 otherwise. */
int main(void)
{
    hrtimer_setup();
    order_rows();
    slack_rows();
    function_rows();
    processor_rows();
    if (fails) {
        printf("hrtimer_hosttest: %d check(s) failed\n", fails);
        return 1;
    }
    printf("hrtimer_hosttest: all checks passed\n");
    return 0;
}
