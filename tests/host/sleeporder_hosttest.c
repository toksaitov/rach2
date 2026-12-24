/*
 * sleeporder_hosttest.c: the order in which the sleeping lock of
 * rach2/sys/fs/sleeplock.c serves its takers, and what a killed waiter
 * leaves, over many interleavings of threads on one and on four processors.
 *
 * host-deps: tests/host/compat/tick_none.c
 * host-deps: tests/host/compat/fiber_host.c rach2/sys/lib/kstring.c
 * host-deps: rach2/sys/lib/kctypes.c tests/host/compat/bkl_held.c
 * host-cflags: -DRACH2_HOST_CPU
 *
 * The test includes sleeplock.c and wait_queue.c whole, the latter under
 * WAIT_QUEUE_HOSTTEST, so that a waiter files itself on its queue, tests its
 * condition and sleeps again on a false one as on the machine. Each thread
 * is a fiber, and a seeded model of the scheduler chooses the processor that
 * makes the next step. A step ends at each atomic operation, each take and
 * give of a spinlock, each turn of a spin and each sleep, so the steps of
 * two processors fall in any order between those points; a store that its
 * processor holds back is not modelled. A thread leaves its processor when
 * it sleeps, and by chance while it holds the lock, as for a disk wait, or
 * rests between two takes, as at the end of its slice. The clock is a
 * variable that each step moves, by more in some seeds than in others.
 *
 * Counts judge, and no time does. After every step that leaves the list's
 * lock free the lock must be sound (`judge_lock`): its list linked both ways,
 * its state naming a waiter exactly when one is listed, at most one holder and
 * none beside those that share it, nobody but the first waiter asking for the
 * handoff, the first waiter awake when the lock stands free, since nothing
 * else would wake it, and one that asks to share the lock first in the line
 * only while another holds it alone, since the next give lets it in. A first
 * waiter that wants the lock alone must not sleep past its patience before it
 * has asked (`schedule`), and no other thread takes the lock between its asking
 * and its take. A wake that is lost leaves the model with threads and none to
 * run.
 *
 * The rows: a crowd that takes the lock again and again beside a thread that
 * asks now and then, which has the crowd's priority or a lower one; a crowd
 * that shares the lock without end beside threads that take it alone; and
 * threads killed in their waits, at the head of the line, in its middle and
 * at its tail, the first waiter also after it asked for the handoff, before
 * the give and after it, with and without waiters between them that ask to
 * share the lock. Each kill's place is counted, and a place with too
 * few kills fails, so that a change cannot leave one untried unseen.
 */
#define WAIT_QUEUE_HOSTTEST

#include "fs/sleeplock.h"

/* The lock's own call of `wait_queue_init`, by which the model learns each
 * thread's record. */
static void waiter_filed(wait_queue_t *wq);
#define wait_queue_init waiter_filed
#include "fs/sleeplock.c"
#undef wait_queue_init

#include "proc/wait_queue.c"
#include "fiber_host.h"

extern int printf(const char *fmt, ...);
extern void exit(int status);

#define THREADS    10       /* the most threads of a row */
#define SEEDS      40u      /* the runs of a row on each count of processors */
#define STEPS_MOST 4000000u /* the steps a run has to end in */
#define KILLS_MIN  50u      /* the kills each place in the line must have had */
#define PICKS_NICE 6u       /* a low priority runs in one choice of so many */

/* One thread of a row. The first five are the row's choice. */
struct actor {
    int shares;   /* it shares the lock and never takes it alone */
    int stream;   /* it takes the lock until the others are done */
    int nice;     /* it has the lower priority */
    int killable; /* it takes the lock by the killable take */
    int takes;    /* the takes, or the ends by SIGKILL, it is there for */
    process_t proc;
    struct tgroup tg;
    int on;                 /* the processor it runs on, or -1 */
    int done;               /* its fiber has returned */
    struct sleep_waiter *w; /* its record while it waits, or NULL */
    int asked;              /* its wait was seen to ask for the handoff */
    unsigned long at_ask;   /* the most takes there may be at its own */
};

/* What a row counted, over all its seeds. */
struct tally {
    unsigned long takes; /* takes of the lock */
    unsigned long waits; /* those of them that filed a record */
    unsigned long sleeps;
    unsigned long asks;   /* waits that asked for the handoff */
    unsigned long passed; /* the most takes by others in one wait */
    int together;         /* the most threads that shared the lock at once */
    unsigned long free;   /* shares of a free lock by a thread not in the line */
};

/* The places in the line a kill is aimed at. */
enum place { HEAD, ASKED, GIVEN, MIDDLE, TAIL, PLACES };
static const char *const place_names[PLACES] = {"the first waiter", "a first waiter that asked",
                                                "a waiter handed the lock",
                                                "a waiter in the middle", "the last waiter"};

struct percpu cpu_table[NR_CPUS];
unsigned int host_cpu;

static struct sleep_lock lock;
static struct actor actors[THREADS];
static int nactors, ncpus;
static struct tally tally;
static unsigned long kills[PLACES];
static uint32_t now_us;
static unsigned long lock_takes; /* takes of `lock` in this run */
static int inside;               /* threads between a take and its give */
static int sharing;              /* those between a share and its give */
static unsigned seed, run_seed;
static const char *row_name;

/** Print `what` with the row, the processors and the seed that repeat it,
 * and end the test. */
static void fail(const char *what)
{
    printf("sleeporder_hosttest: FAIL: %s, %d processors, seed %u: %s\n", row_name, ncpus, run_seed,
           what);
    exit(1);
}

void k_panic(const char *message)
{
    fail(message);
}

/** The next number of the model's generator, below `n`, at most 32768. */
static unsigned choose(unsigned n)
{
    seed = seed * 1103515245u + 12345u;
    return ((seed >> 16) & 0x7fffu) % n;
}

/** End the running thread's step, so that another processor may make one
 * before its next. Nothing outside a thread, where a row sets the lock up. */
static void step(void)
{
    if (fiber_running() >= 0) {
        fiber_yield();
    }
}

unsigned int arch_atomic_xchg(volatile unsigned int *p, unsigned int value)
{
    unsigned int was;

    step();
    was = *p;
    *p = value;
    return was;
}

unsigned int arch_atomic_cmpxchg(volatile unsigned int *p, unsigned int old, unsigned int value)
{
    unsigned int was;

    step();
    was = *p;
    if (was == old) {
        *p = value;
    }
    return was;
}

/** Take `l`, with a step at each look that finds it held. */
uint32_t spin_lock_irqsave(struct spinlock *l)
{
    step();
    while (l->locked) {
        step();
    }
    l->locked = 1;
    return 0;
}

void spin_unlock_irqrestore(struct spinlock *l, uint32_t flags)
{
    (void)flags;
    l->locked = 0;
    step();
}

uint32_t timer_now_us(void)
{
    return now_us;
}

int timer_cycles_agree(void)
{
    return 0;
}

uint64_t timer_cycles_us(uint64_t cycles)
{
    return cycles;
}

uint64_t arch_cycles(void)
{
    return now_us;
}

int signal_pending(void)
{
    return 0;
}

/** A turn of a spin for `owner`: 0 when it does not run, and by chance, as
 * when the spinner's slice ends. */
int sched_spin_on(const process_t *owner, int cpu)
{
    if (choose(32) == 0 || (owner && cpu_table[cpu].current != owner)) {
        return 0;
    }
    step();
    return 1;
}

/** Note the record that holds `wq` as the running thread's, and clear the
 * queue. */
static void waiter_filed(wait_queue_t *wq)
{
    if (fiber_running() >= 0) {
        actors[fiber_running()].w =
            (struct sleep_waiter *)((char *)wq - offsetof(struct sleep_waiter, wq));
        tally.waits++;
    }
    wait_queue_init(wq);
}

/** Take thread `a`, which runs, off its processor until it is chosen again;
 * its state says whether a wake must come first. */
static void leave_processor(struct actor *a)
{
    cpu_table[a->on].current = NULL;
    a->on = -1;
    fiber_yield();
}

/** The running thread's sleep in `wq_wait`. A first waiter that wants the
 * lock alone and has waited out its patience must have asked for the handoff,
 * or nothing bounds the takes others make before its own. */
void schedule(void)
{
    struct actor *a = &actors[fiber_running()];

    if (a->proc.state != PROC_BLOCKED) {
        return;
    }
    if (a->w == lock.first && !a->w->shared && !a->w->handoff &&
        now_us - a->w->asked_us >= SLEEP_LOCK_PATIENCE_US) {
        fail("the first waiter sleeps past its patience and has not asked for the handoff");
    }
    tally.sleeps++;
    leave_processor(a);
}

/** What must hold of the lock whenever its list's lock is free, as the
 * comment at the head of the file says. */
static void judge_lock(void)
{
    const struct sleep_waiter *w, *prev = NULL;
    int i;

    if (lock.wait_lock.locked) {
        return;
    }
    for (w = lock.first; w; prev = w, w = w->next) {
        if (w->prev != prev) {
            fail("a waiter's link back does not name the one before it");
        }
        if (w->granted) {
            fail("a waiter the lock was handed to is still listed");
        }
        if (w->handoff && w != lock.first) {
            fail("a waiter behind the first asks for the handoff");
        }
    }
    if (lock.last != prev) {
        fail("the list does not end at its last waiter");
    }
    if (((lock.state & SLEEP_LOCK_OPEN) != 0) != (lock.first != NULL)) {
        fail("the state and the list disagree on whether a thread waits");
    }
    if (inside > 1 || (inside && sharing)) {
        fail("two threads hold the lock, or one beside others that share it");
    }
    if ((int)(lock.state / SLEEP_LOCK_SHARE) < sharing) {
        fail("the state counts fewer threads than share the lock");
    }
    if (inside == 1 && !(lock.state & SLEEP_LOCK_HELD)) {
        fail("the lock stands free while a thread holds it");
    }
    if (lock.first && lock.first->shared && !(lock.state & SLEEP_LOCK_HELD)) {
        fail("the first waiter asks to share a lock that nobody holds alone");
    }
    if (lock.state != SLEEP_LOCK_OPEN) {
        return;
    }
    if (lock.first->handoff) {
        fail("the lock stands free though its first waiter asked for it");
    }
    for (i = 0; i < nactors; i++) {
        if (actors[i].w == lock.first && actors[i].on < 0 && actors[i].proc.state == PROC_BLOCKED) {
            fail("the lock stands free and its first waiter sleeps");
        }
    }
}

/** Note the first waiter's request for the handoff at the step that made
 * it. The lock is held then, and its holder's take is counted already or, if
 * no thread is seen to hold it, may be the one more take counted later; so it
 * is with each of those that share it. */
static void note_ask(void)
{
    int uncounted =
        lock.state & SLEEP_LOCK_HELD ? inside == 0 : (int)(lock.state / SLEEP_LOCK_SHARE) - sharing;
    int i;

    if (!lock.first || !lock.first->handoff) {
        return;
    }
    for (i = 0; i < nactors; i++) {
        if (actors[i].w == lock.first && !actors[i].asked) {
            actors[i].asked = 1;
            actors[i].at_ask = lock_takes + (unsigned long)uncounted;
            tally.asks++;
        }
    }
}

/** Whether a thread that is no stream has takes left. */
static int others_left(void)
{
    int i;

    for (i = 0; i < nactors; i++) {
        if (!actors[i].stream && actors[i].takes > 0) {
            return 1;
        }
    }
    return 0;
}

/** Spend up to `most` steps outside the lock's code, at each of which the
 * thread may lose its processor, in one of 8. */
static void spend(struct actor *a, unsigned most)
{
    unsigned n = 1 + choose(most);

    while (n-- > 0) {
        if (choose(8) == 0) {
            a->proc.state = PROC_READY;
            leave_processor(a);
        } else {
            step();
        }
    }
}

/** A thread's life: takes of the lock, each with a hold and a rest, a
 * stream's short and the others' long, until its count is made. One that
 * SIGKILL ends counts too, and the thread goes on as a new one. */
static void actor_main(void)
{
    struct actor *a = &actors[fiber_running()];
    unsigned long before;
    int rc;

    while (a->stream ? others_left() : a->takes > 0) {
        before = lock_takes;
        a->asked = 0;
        rc = 0;
        if (a->shares) {
            sleep_lock_share(&lock);
            tally.free += !a->w && lock.first;
        } else if (a->killable) {
            rc = sleep_lock_take_killable(&lock);
        } else {
            sleep_lock_take(&lock);
        }
        a->w = NULL;
        a->takes--;
        if (rc != 0) {
            if (rc != -EINTR || !(a->tg.pending & KSIG_BIT(SIGKILL)) || sleep_lock_held(&lock)) {
                fail("a take ended with no SIGKILL, or with the lock");
            }
            a->tg.pending = 0;
            continue;
        }
        if (a->asked && !a->shares && lock_takes > a->at_ask) {
            fail("another thread took the lock after the first waiter asked for the handoff");
        }
        if (lock_takes - before > tally.passed) {
            tally.passed = lock_takes - before;
        }
        lock_takes++;
        tally.takes++;
        *(a->shares ? &sharing : &inside) += 1;
        tally.together = sharing > tally.together ? sharing : tally.together;
        spend(a, 6);
        *(a->shares ? &sharing : &inside) -= 1;
        if (a->shares) {
            sleep_lock_unshare(&lock);
        } else {
            sleep_lock_give(&lock);
        }
        a->tg.pending = 0;
        spend(a, a->stream ? 1 : 40);
    }
}

/** Send SIGKILL to the thread at `place` in the line, which wakes it as
 * `signal_post` wakes a killable sleeper, or do nothing when the line has no
 * such thread that may be killed and was not. */
static void kill_at(enum place place)
{
    const struct sleep_waiter *w, *want = NULL;
    int i;

    if (lock.wait_lock.locked) {
        return;
    }
    w = lock.first;
    if (place == HEAD || place == ASKED) {
        want = w && w->handoff == (place == ASKED) ? w : NULL;
    } else if (place == MIDDLE) {
        want = w && w->next && w->next->next ? w->next : NULL;
    } else if (place == TAIL) {
        want = w && w->next ? lock.last : NULL;
    }
    for (i = 0; i < nactors; i++) {
        struct actor *a = &actors[i];

        if (!a->w || !a->killable || (a->tg.pending & KSIG_BIT(SIGKILL)) ||
            (place == GIVEN ? !a->w->granted : a->w != want)) {
            continue;
        }
        a->tg.pending |= KSIG_BIT(SIGKILL);
        if (a->proc.state == PROC_BLOCKED) {
            a->proc.state = PROC_READY;
        }
        kills[place]++;
        return;
    }
}

/** Give processor `cpu`, which is idle, a ready thread: any but one of the
 * lower priority, and that one when it is alone or in one choice of
 * PICKS_NICE. 0 when none is ready. */
static int pick(int cpu)
{
    int ready[THREADS], n = 0, nice, i;

    for (nice = choose(PICKS_NICE) == 0; nice < 2 && n == 0; nice++) {
        for (i = 0; i < nactors; i++) {
            if (!actors[i].done && actors[i].on < 0 && actors[i].proc.state != PROC_BLOCKED &&
                (nice || !actors[i].nice)) {
                ready[n++] = i;
            }
        }
    }
    if (n == 0) {
        return 0;
    }
    i = ready[choose((unsigned)n)];
    actors[i].on = cpu;
    actors[i].proc.state = PROC_RUNNING;
    cpu_table[cpu].current = &actors[i].proc;
    return 1;
}

/** Run the threads of `actors` on `ncpus` processors to their ends from
 * `run_seed`, with kills when `killing`, judging the lock after each step. */
static void run_model(int killing)
{
    static const uint32_t ticks[] = {20, 100, 700, 5000};
    uint32_t tick;
    unsigned long steps;
    int i, cpu, live = nactors, idle;

    seed = run_seed * 7919u + 17u;
    tick = ticks[run_seed % 4u];
    now_us = 0xffffff00u; /* it wraps early in the run */
    lock_takes = 0;
    sleep_lock_init(&lock, NULL, SLEEP_LOCK_FILE);
    for (i = 0; i < nactors; i++) {
        actors[i].proc.pid = 100 + i;
        actors[i].proc.tg = &actors[i].tg;
        actors[i].proc.waiter.proc = &actors[i].proc;
        actors[i].proc.state = PROC_READY;
        actors[i].on = -1;
    }
    for (steps = 0; live > 0; steps++) {
        if (steps == STEPS_MOST) {
            fail("the run does not end");
        }
        now_us += tick;
        if (killing && choose(12) == 0) {
            kill_at((enum place)choose(PLACES));
        }
        cpu = (int)choose((unsigned)ncpus);
        if (!cpu_table[cpu].current && !pick(cpu)) {
            for (idle = 1, i = 0; i < ncpus; i++) {
                idle &= cpu_table[i].current == NULL;
            }
            if (idle) {
                fail("every thread sleeps, and nothing is left to wake one");
            }
            continue;
        }
        for (i = 0; &actors[i].proc != cpu_table[cpu].current; i++) {
        }
        host_cpu = (unsigned)cpu;
        if (fiber_live(i) ? fiber_resume(i) : fiber_start(i, actor_main)) {
            actors[i].done = 1;
            cpu_table[cpu].current = NULL;
            live--;
        }
        note_ask();
        judge_lock();
    }
    if (lock.state != SLEEP_LOCK_FREE || lock.first || lock.last || lock.holder != -1) {
        fail("the lock is not free once every thread is done");
    }
    for (i = 0; i < nactors; i++) {
        if (actors[i].proc.file_locks != 0) {
            fail("a thread ends with a file lock counted");
        }
    }
}

/* Which threads of a row share the lock. */
enum sharers { NOBODY, STREAMS, EVERY_THIRD };

/** Run row `name` over its seeds on one and on four processors: `streams`
 * threads that take the lock without end beside `others` that take it 6
 * times each, or 18 when every third shares it, so that enough can be killed,
 * of the lower priority when `nice`; every take is killable, and kills are
 * sent, when `killing`; `sharers` says which share the lock. */
static void row(const char *name, int streams, int others, int nice, int killing,
                enum sharers sharers)
{
    int i;

    row_name = name;
    for (ncpus = 1; ncpus <= 4; ncpus += 3) {
        __builtin_memset(&tally, 0, sizeof(tally));
        for (run_seed = 1; run_seed <= SEEDS; run_seed++) {
            __builtin_memset(actors, 0, sizeof(actors));
            nactors = streams + others;
            for (i = 0; i < nactors; i++) {
                actors[i].stream = i < streams;
                actors[i].nice = i >= streams && nice;
                actors[i].shares =
                    (sharers == STREAMS && i < streams) || (sharers == EVERY_THIRD && i % 3 == 0);
                actors[i].killable = killing && !actors[i].shares;
                actors[i].takes = i < streams ? 0 : sharers == EVERY_THIRD ? 18 : 6;
            }
            run_model(killing);
        }
        printf(
            "sleeporder_hosttest: %s, %d processors: %lu takes, %lu waits, %lu sleeps, %lu asked, "
            "at most %lu takes by others in a wait, at most %d sharing\n",
            name, ncpus, tally.takes, tally.waits, tally.sleeps, tally.asks, tally.passed,
            tally.together);
        if (tally.asks == 0) {
            fail("no waiter asked for the handoff in any seed");
        }
        if ((tally.together > 1) != (sharers != NOBODY)) {
            fail("the lock was shared in a row without sharers, or never in one with them");
        }
        if (sharers == STREAMS && tally.free == 0) {
            fail("no thread shared a free lock in front of its waiters");
        }
    }
    ncpus = 4;
}

/** Print the kills of each place since the last call, and fail when one had
 * too few. */
static void judge_kills(void)
{
    int i;

    for (i = 0; i < PLACES; i++) {
        printf("sleeporder_hosttest: kills of %s: %lu\n", place_names[i], kills[i]);
        if (kills[i] < KILLS_MIN) {
            fail("a place in the line had too few kills");
        }
        kills[i] = 0;
    }
}

/** Run every row, or, given a number from 1 to 7, that row alone. */
int main(int argc, char **argv)
{
    int only = argc > 1 ? argv[1][0] - '0' : 0;

    if (only == 0 || only == 1) {
        row("one stream beside one taker", 1, 1, 0, 0, NOBODY);
    }
    if (only == 0 || only == 2) {
        row("a crowd beside one taker", 7, 1, 0, 0, NOBODY);
    }
    if (only == 0 || only == 3) {
        row("a crowd beside one taker of a lower priority", 7, 1, 1, 0, NOBODY);
    }
    if (only == 0 || only == 4) {
        row("a crowd beside three takers", 6, 3, 0, 0, NOBODY);
    }
    if (only == 0 || only == 5) {
        row("kills in the line", 2, 8, 0, 1, NOBODY);
        judge_kills();
    }
    if (only == 0 || only == 6) {
        row("a crowd that shares beside two takers", 6, 2, 0, 0, STREAMS);
    }
    if (only == 0 || only == 7) {
        row("kills in a line with sharers", 2, 8, 0, 1, EVERY_THIRD);
        judge_kills();
    }
    printf("sleeporder_hosttest: ok\n");
    return 0;
}
