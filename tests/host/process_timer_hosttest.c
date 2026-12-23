/**
 * Check the timers of `proc/process.c`: the alarms' pass (`proc_alarm_pass`),
 * the signals of the tick it leaves for a holder of the big lock
 * (`proc_tick_signal`, `proc_tick_signals_post`, `proc_tick_signals_own`),
 * `proc_alarm_set`, `proc_alarm_taken`, `proc_alarm_due_tick` and
 * `proc_alarm_at`; and the timer of each sleeping thread
 * (`proc_timer_update`), its function, the end of a timed wait
 * (`proc_wait_set`) and a step of real time (`proc_clock_look`).
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/spinlock_host.c
 * host-deps: rach2/sys/proc/proc_hooks.c
 * host-deps: tests/host/compat/hrtimer_host.c
 * host-cflags: -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast
 *
 * The functions `process.c` exports that the tick does not use are made
 * private before the source is included, so at -O1, which the host suite and
 * the scripts that build this test use, the native compiler discards them and
 * compiles only the functions under test; the globals stay external.
 * `signal_post` is a model that counts each signal sent to each process and,
 * unlike the kernel's, does not wake a blocked one; the run queues are a
 * model whose wake makes a blocked process ready, and the takes of the
 * threads' own locks are counted. The threads' timers are
 * compat/hrtimer_host.c's, which run when a row makes a pass.
 *
 * The list has a blocked process ahead of a running one, each with a timer.
 * At its tick a due timer is marked, not posted: the pass runs without the
 * big lock, and a later pass marks it no second time. The post, under the
 * lock, sends SIGALRM to its process, blocked or running, and stops the
 * timer, which keeps its interval and posts nothing more until a SIGALRM is
 * taken; the take runs it again at the first tick of its interval's grid
 * after then, counted from the tick it was due, an interval of one tick
 * included, and a second take moves nothing. A timer with no interval is
 * left disarmed; a timer not yet due is not marked. A marked or stopped
 * timer reports no due tick, so no time left, as Linux's timer is inactive
 * once it has sent SIGALRM until the signal is taken. A setting made
 * between the mark and the post posts the marked SIGALRM, once, as Linux
 * sends it at expiry. A thread's own return posts its SIGVTALRM and SIGPROF
 * and takes it off the list. The count is 64 bits wide: a timer armed again
 * across 2^32 ticks is due at 2^32, and `proc_alarm_at` gives a tick past 2^32
 * whole. A pass on another processor marks an alarm that is due and arms no
 * event of the processor that owns it.
 *
 * A sleeper is made runnable at its deadline tick and not before, under the
 * thread's own lock, and its timer is not started any more; a blocked process
 * with no deadline and a running one with a deadline have no timer. A thread
 * that a signal wakes has its timer stopped, and a function of it that ran
 * already and waited for the lock wakes neither a later wait without a deadline
 * nor one whose deadline is still to come, for which it starts the timer.
 *
 * A sleep with a time of the monotonic clock (`wakeup_ns`) ends at that time,
 * before its deadline tick, and is marked expired. One whose time is later than
 * its tick, by a poll's slack, may end from the tick on and asks for an
 * interrupt only at its time. A timer that runs before its tick is counted
 * starts again. Where only ticks interrupt, the tick meant ends the sleep
 * though it comes a little before its computed time.
 *
 * A step of real time wakes the sleeps counted on it (`rt_steps`), for them to
 * count again, and no other, also a thread that is marked blocked and has not
 * switched away yet; and without a new step nothing is walked.
 *
 * A thread that starts a new wait between the test of its time and the record
 * of the expiry is not marked expired, since the record is the time tested. A
 * step of the clock between the two, which lets the thread leave its wait,
 * finds the function holding the thread's lock, and the end of the wait,
 * which takes that lock, reads the expiry recorded, so the wait ends at its
 * time.
 */
#include "lib/kint.h"
#include "compat/waketime_none.h"
struct process;
static int proc_in_syscall(void);
static void init_proc(void);
static void proc_reclaim_boot_pids(void);
static uint32_t process_forks_since_boot(void);
static uint32_t process_sleeps_cut_short(void);
static void process_count_sleep_cut_short(void);
static void process_count_fork(void);
static struct process *alloc_process(void);
static struct process *alloc_process_fork(const struct process *parent, int thread, int share_fs,
                                          int32_t *error);
static void free_process(struct process *proc);
static struct process *get_process(uint32_t pid);
static void reparent_children(uint32_t dead_pid);
static void proc_set_comm(struct process *p, const char *path);
static void setup_process_stack(struct process *proc, void (*entry_point)(void));
static struct process *kthread_create(const char *name, void (*entry)(void));
static struct process *kthread_create_data(const char *name, void (*entry)(void), void *data);
struct tgroup;
static struct tgroup *tgroup_new(struct process *leader);
static void tgroup_put(struct tgroup *tg);
static void proc_cpu_time(const struct process *p, uint64_t *user, uint64_t *sys);
static void proc_exchange_pids(struct process *a, struct process *b);
static int proc_set_ruid(struct process *p, uint32_t uid);
static uint32_t proc_user_records(const struct process *p);
static uint32_t proc_work_count(unsigned int index);
static void proc_alarm_take(struct process *to, const struct process *from);
static struct process *get_process_ref(uint32_t pid);
static void proc_ref_get(struct process *p);
static void proc_ref_put(struct process *p);
static void tgroup_get(struct tgroup *tg);
struct group_list;
static struct group_list *proc_groups_alloc(uint32_t n);
static void proc_groups_sort(struct group_list *list);
static void proc_groups_set(struct process *p, struct group_list *list);
static struct group_list *proc_groups_get(struct group_list *list);
static void proc_groups_put(struct group_list *list);
#include "proc/process.c"
#include "compat/hrtimer_host.h"
#include "ns_first.h"

volatile uint64_t kernel_ticks;

extern int printf(const char *format, ...);
extern int dprintf(int fd, const char *format, ...);

/** The single-threaded timer model has no hardware interrupts. */
uint32_t kirq_save(void)
{
    return 0;
}

/** Restore the model's unchanged interrupt state. */
void kirq_restore(uint32_t flags)
{
    (void)flags;
}

/** No tick runs here, so the CPU times are read without `timer_lock`. */
uint32_t ptimer_times_lock(void)
{
    return 0;
}

/** Let go of nothing: `ptimer_times_lock` took nothing. */
void ptimer_times_unlock(uint32_t irq)
{
    (void)irq;
}

static int failures;
static process_t sleeper, runner, follower;
static process_t crowd[20];
static int sleeper_posts, runner_posts, follower_posts, vtalrm_posts, prof_posts;
static int thread_takes;

#define CHECK(c, detail)                                          \
    do {                                                          \
        if (!(c)) {                                               \
            dprintf(2, "process-timer-test: fail: %s\n", detail); \
            failures++;                                           \
        }                                                         \
    } while (0)

/** The tick count as the post reads it. */
uint64_t tick_count(void)
{
    return kernel_ticks;
}

/** `n` divided by `d`, with the remainder in `*rem` when it is not NULL:
 * the host's division, which the kernel's `tick_div64` gives. */
uint64_t tick_div64(uint64_t n, uint64_t d, uint64_t *rem)
{
    if (rem) {
        *rem = n % d;
    }
    return n / d;
}

/* A thread that leaves its wait and starts another, to the tick
 * `restart_tick` and the time `restart_ns`, 0 for none, just before a
 * thread's own lock is taken next: what one does whose timer's function
 * waits for that lock. */
static process_t *restart;
static uint64_t restart_tick;
static int64_t restart_ns;

extern void (*host_spin_hook)(struct spinlock *lock);

/** Another processor's work just before `lock` is taken (`host_spin_hook`):
 * when it is a thread's own lock, count the take and start the new wait of
 * `restart`. */
static void thread_lock_first(struct spinlock *lock)
{
    int i, own = lock == &sleeper.pi_lock || lock == &runner.pi_lock || lock == &follower.pi_lock;

    for (i = 0; i < 20; i++) {
        own |= lock == &crowd[i].pi_lock;
    }
    if (!own) {
        return;
    }
    thread_takes++;
    if (restart) {
        restart->wakeup_tick = restart_tick;
        restart->wakeup_ns = restart_ns;
        proc_timer_update(restart);
        restart = NULL;
    }
}

/** The tick's wake, which tests the record again as the kernel's does under
 * the run queues' lock too, makes a due sleeper ready and stops its timer, as
 * `sched_ready_locked` does, and marks it woken; there is one
 * processor and no queue, so no interrupt is asked for. */
int sched_wake_due_locked(process_t *p, uint64_t now)
{
    if (p->state != PROC_BLOCKED || p->wakeup_tick == 0 || now < p->wakeup_tick) {
        return -1;
    }
    p->wakeup_tick = 0;
    p->woken = 1;
    p->state = PROC_READY;
    proc_timer_update(p);
    return -1;
}

/** The wake of a timed sleeper at its time or at a setting of the clock,
 * as the kernel's: ready, its timer stopped, marked woken, its deadline
 * cleared. */
int sched_wake_time_locked(process_t *p, int64_t late)
{
    (void)late;
    if (p->state != PROC_BLOCKED || p->wakeup_tick == 0) {
        return -1;
    }
    p->wakeup_tick = 0;
    p->woken = 1;
    p->state = PROC_READY;
    proc_timer_update(p);
    return -1;
}

/* The model's monotonic clock, in nanoseconds since boot, and the time the
 * interrupt between ticks was last armed for, with how often it was. */
static int64_t clock_ns;
static int64_t wake_ns;
static int wake_arms;

/** The model's monotonic clock. */
int64_t rtc_monotonic_ns(void)
{
    return clock_ns;
}

/** Note the time the interrupt between ticks is armed for. */
void timer_wake_at(int64_t ns)
{
    wake_ns = ns;
    wake_arms++;
}

/** The time a tick is counted at in the model. */
int64_t timer_tick_at(uint64_t tick)
{
    return (int64_t)(tick * TICK_NS);
}

/* Whether the model's timer interrupts between ticks. */
static int between = 1;

/** Whether the model's timer interrupts between ticks. */
int timer_wakes_between(void)
{
    return between;
}

/* The real-time clock's step count, which the step row moves. */
static uint32_t step_count = 1;

/* A record whose thread starts a new wait at the step count's reading this
 * many readings on, at `restart_ns` and the tick `restart_tick`, clearing
 * its expiry record, as a thread would that left its wait while the timer's
 * function held its lock, did the kernel not keep it waiting. */
static process_t *rearm;
static int rearm_reads;

/* The clock is stepped just after the step count's reading this many
 * readings on, and whether the sleeper's own lock was held then. */
static int step_reads, step_held;

/** The model's step count of the real-time clock (`rtc_step_count`). */
uint32_t rtc_step_count(void)
{
    if (rearm && --rearm_reads == 0) {
        rearm->wakeup_tick = restart_tick;
        rearm->wakeup_ns = restart_ns;
        rearm->wakeup_fired = 0;
        rearm = NULL;
    }
    if (step_reads > 0 && --step_reads == 0) {
        step_held = sleeper.pi_lock.locked != 0;
        return step_count++;
    }
    return step_count;
}

/** No processor to interrupt in the model. */
void sched_kick_cpus(uint64_t cpus)
{
    (void)cpus;
}

/** The model of `signal_post`: count each signal, for each process. */
void signal_post(process_t *target, int signo)
{
    if (signo == SIGALRM && target == &sleeper) {
        sleeper_posts++;
    }
    if (signo == SIGALRM && target == &follower) {
        follower_posts++;
    }
    if (signo == SIGALRM && target == &runner) {
        runner_posts++;
    }
    if (signo == SIGVTALRM) {
        vtalrm_posts++;
    }
    if (signo == SIGPROF) {
        prof_posts++;
    }
}

/** A tick at `now`, on the clock too: the threads' timers and the alarms'
 * pass without the big lock, and the post under it. */
static void tick_at(uint64_t now)
{
    kernel_ticks = now;
    clock_ns = (int64_t)(now * TICK_NS);
    (void)hrtimers_pass();
    proc_alarm_pass(now);
    proc_tick_signals_post();
}

/** Have `p` block with the deadline tick `tick` and the time `ns`, each 0 for
 * none, as the switch away leaves it. */
static void block_on(process_t *p, uint64_t tick, int64_t ns)
{
    p->state = PROC_BLOCKED;
    p->woken = 0;
    p->wakeup_fired = 0;
    p->wakeup_tick = tick;
    p->wakeup_ns = ns;
    proc_timer_update(p);
}

/** Have `p` run, its wait over, with no timer. */
static void unblock(process_t *p)
{
    p->state = PROC_RUNNING;
    p->wakeup_tick = 0;
    p->wakeup_ns = 0;
    p->wakeup_fired = 0;
    p->rt_steps = 0;
    proc_timer_update(p);
}

/** A due real-time timer is marked by the pass and posted by a holder,
 * which stops it. */
static void alarm_rows(void)
{
    proc_list = &sleeper;
    sleeper.next = &runner;
    sleeper.state = PROC_BLOCKED;
    sleeper.wakeup_tick = 1200;
    runner.state = PROC_RUNNING;
    proc_alarm_set(&sleeper, 1004, 10);
    proc_alarm_set(&runner, 1004, 25);
    tick_at(1003);
    CHECK(sleeper_posts == 0 && runner_posts == 0 && runner.alarm_tick == 1004 &&
              !proc_tick_signals_due(),
          "a timer not yet due is not marked");
    CHECK(proc_alarm_due_tick(&runner) == 1004, "an armed timer reports its due tick");
    kernel_ticks = 1004;
    proc_alarm_pass(1004);
    CHECK(runner_posts == 0 && sleeper_posts == 0 && runner.alarm_due && sleeper.alarm_due &&
              (runner.tick_sigs & (1u << SIGALRM)) && proc_tick_signals_due(),
          "a due timer is marked for a holder of the big lock, not posted");
    CHECK(runner.alarm_tick == 1004 && sleeper.alarm_tick == 1004,
          "and is not armed again before its post");
    CHECK(proc_alarm_due_tick(&runner) == 0,
          "a marked timer reports no time left, as Linux's inactive timer does");
    kernel_ticks = 1005;
    proc_alarm_pass(1005);
    proc_tick_signals_post();
    CHECK(runner_posts == 1, "the post sends SIGALRM to a process that is running");
    CHECK(sleeper_posts == 1, "and to one that is asleep, once though two passes saw it due");
    CHECK(runner.alarm_tick == 0 && runner.alarm_interval == 25 && runner.alarm_last == 1004 &&
              sleeper.alarm_tick == 0 && sleeper.alarm_interval == 10 && !runner.alarm_due &&
              !runner.timer_linked && !proc_tick_signals_due(),
          "and then stops each, keeping its interval and the tick it was due");
    CHECK(proc_alarm_due_tick(&runner) == 0,
          "a stopped timer reports no time left, as Linux's does until its SIGALRM is taken");
}

/** A stopped timer runs again on its grid when its SIGALRM is taken, a
 * single alarm stays disarmed, and a setting between the mark and the post
 * posts the mark; after `alarm_rows`. */
static void alarm_take_rows(void)
{
    tick_at(1040);
    CHECK(runner_posts == 1 && sleeper_posts == 1,
          "a stopped timer posts nothing more while its SIGALRM is not taken");
    proc_alarm_taken(&runner);
    proc_alarm_taken(&sleeper);
    CHECK(runner.alarm_tick == 1054 && sleeper.alarm_tick == 1044 && runner.timer_linked,
          "a SIGALRM taken runs each again at the first tick of its grid after then");
    proc_alarm_taken(&runner);
    CHECK(runner.alarm_tick == 1054, "and a second taken while it runs moves nothing");

    proc_alarm_set(&runner, 1100, 0);
    proc_alarm_set(&sleeper, 0, 0);
    tick_at(1100);
    CHECK(runner_posts == 2 && runner.alarm_tick == 0 && !runner.timer_linked,
          "a single alarm posts once and leaves the timer disarmed");
    tick_at(1101);
    CHECK(runner_posts == 2, "and posts nothing after");

    proc_alarm_set(&runner, 1110, 3);
    kernel_ticks = 1110;
    proc_alarm_pass(1110);
    kernel_ticks = 1117;
    proc_tick_signals_post();
    proc_alarm_taken(&runner);
    CHECK(runner_posts == 3 && runner.alarm_tick == 1119,
          "a SIGALRM taken seven ticks late runs the timer at the next tick of its grid");

    proc_alarm_set(&runner, 1130, 5);
    kernel_ticks = 1130;
    proc_alarm_pass(1130);
    proc_alarm_set(&runner, 1150, 0);
    CHECK(runner_posts == 4 && runner.alarm_tick == 1150 && !runner.tick_sigs &&
              !runner.tick_post_linked,
          "a setting made between the mark and the post posts the marked SIGALRM");
    proc_tick_signals_post();
    CHECK(runner_posts == 4, "and the post sends no second");
    proc_alarm_set(&runner, 0, 0);
}

/** A thread's own return posts its signals of the CPU timers. */
static void own_rows(void)
{
    cpu_table[0].current = &runner;
    proc_tick_signal(&runner, SIGVTALRM);
    proc_tick_signal(&runner, SIGPROF);
    proc_tick_signal(&runner, SIGVTALRM);
    CHECK(runner.tick_post_linked && proc_tick_signals_due(),
          "a CPU timer's signal waits on the list");
    proc_tick_signals_own();
    CHECK(vtalrm_posts == 1 && prof_posts == 1 && !runner.tick_post_linked && !runner.tick_sigs &&
              !proc_tick_signals_due(),
          "the thread's own return posts each signal once and leaves the list");
    cpu_table[0].current = NULL;
}

/** Sleepers wake at their deadline, and only blocked ones. */
static void sleeper_rows(void)
{
    block_on(&sleeper, 1200, 0);
    tick_at(1199);
    CHECK(sleeper.state == PROC_BLOCKED && sleeper.wakeup_tick == 1200,
          "a sleeper is not woken before its deadline");
    thread_takes = 0;
    tick_at(1200);
    CHECK(sleeper.state == PROC_READY && sleeper.wakeup_tick == 0 && sleeper.woken &&
              thread_takes == 1,
          "and is made runnable and marked woken at its deadline tick, under the lock");
    CHECK(hrtimer_left(&sleeper.sleep_timer) == -1 && !sleeper.sleep_timed,
          "and has no timer any more");

    block_on(&sleeper, 0, 0);
    CHECK(hrtimer_left(&sleeper.sleep_timer) == -1,
          "a blocked process with no deadline has no timer");
    tick_at(1300);
    CHECK(sleeper.state == PROC_BLOCKED, "and is not made runnable");
    runner.wakeup_tick = 1301;
    proc_timer_update(&runner);
    CHECK(hrtimer_left(&runner.sleep_timer) == -1, "nor has a running one with a deadline");
    tick_at(1301);
    CHECK(runner.state == PROC_RUNNING && runner.wakeup_tick == 1301,
          "which is left as it is whatever its wakeup tick says");
    runner.wakeup_tick = 0;

    block_on(&sleeper, 1400, 0);
    proc_alarm_set(&sleeper, 1400, 1);
    proc_alarm_set(&runner, 1400, 0);
    tick_at(1400);
    CHECK(sleeper.state == PROC_READY && sleeper_posts == 2 && runner_posts == 5,
          "a tick that wakes a sleeper still marks its alarm and a later process's");
    proc_alarm_taken(&sleeper);
    CHECK(sleeper.alarm_tick == 1401, "an interval of one tick runs again at the next tick");
    proc_alarm_set(&sleeper, 0, 0);
}

/** A thread woken before its deadline has its timer stopped, and a function
 * that ran already touches no later wait that is not due. */
static void stop_rows(void)
{
    int64_t later = 1520 * (int64_t)TICK_NS;

    clock_ns = 1500 * (int64_t)TICK_NS;
    kernel_ticks = 1500;
    block_on(&sleeper, 1510, 0);
    CHECK(sleeper.sleep_timed && hrtimer_left(&sleeper.sleep_timer) == 10 * (int64_t)TICK_NS,
          "a wait of ten ticks starts its timer for the tenth");
    sleeper.wakeup_tick = 0;
    sleeper.state = PROC_READY;
    proc_timer_update(&sleeper);
    CHECK(!sleeper.sleep_timed && hrtimer_left(&sleeper.sleep_timer) == -1,
          "a wake by a signal stops it");

    block_on(&sleeper, 0, 0);
    sleep_timer_run(&sleeper.sleep_timer);
    CHECK(sleeper.state == PROC_BLOCKED && hrtimer_left(&sleeper.sleep_timer) == -1,
          "a late function leaves a next wait without a deadline asleep");
    block_on(&sleeper, 0, 1490 * (int64_t)TICK_NS);
    sleep_timer_run(&sleeper.sleep_timer);
    CHECK(sleeper.state == PROC_BLOCKED && sleeper.wakeup_fired == 0,
          "and records no expiry for one whose tick a signal cleared");

    block_on(&sleeper, 1510, 0);
    restart = &sleeper;
    restart_tick = 1522;
    restart_ns = later;
    tick_at(1510);
    CHECK(restart == NULL && sleeper.state == PROC_BLOCKED && sleeper.wakeup_tick == 1522 &&
              !sleeper.woken && sleeper.wakeup_fired == 0,
          "a late function leaves a next wait asleep whose end is still to come");
    CHECK(hrtimer_left(&sleeper.sleep_timer) == 10 * (int64_t)TICK_NS,
          "and has the timer run at that wait's own time");
    tick_at(1520);
    CHECK(sleeper.state == PROC_READY && sleeper.woken && sleeper.wakeup_fired == later,
          "which ends it");
    unblock(&sleeper);
}

/** Timers and sleepers across 2^32 ticks, and `proc_alarm_at`. */
static void wide_rows(void)
{
    block_on(&sleeper, 0x100000005ull, 0);
    proc_alarm_set(&runner, 0xFFFFFFFEu, 2);
    tick_at(0xFFFFFFFEu);
    proc_alarm_taken(&runner);
    CHECK(runner_posts == 6 && runner.alarm_tick == 0x100000000ull,
          "a timer armed again across 2^32 ticks is due at 2^32");
    tick_at(0xFFFFFFFFu);
    CHECK(runner_posts == 6 && sleeper.state == PROC_BLOCKED,
          "a timer and a sleeper due past 2^32 ticks wait for them");
    tick_at(0x100000005ull);
    CHECK(runner_posts == 7 && sleeper.state == PROC_READY, "and are served after");

    CHECK(proc_alarm_at(1000, 25) == 1025, "an alarm 25 ticks after tick 1000 is due at 1025");
    CHECK(proc_alarm_at(0xFFFFFFFFu, 1) == 0x100000000ull, "an alarm past 2^32 ticks is due whole");
}

/** Many sleepers due at one tick, and an alarm of the same. */
static void crowd_rows(void)
{
    int i, woken;

    proc_alarm_set(&runner, 0, 0);
    follower.state = PROC_RUNNING;
    proc_alarm_set(&follower, 1600, 0);
    clock_ns = 1599 * (int64_t)TICK_NS;
    for (i = 0; i < 20; i++) {
        block_on(&crowd[i], 1600, 0);
    }
    tick_at(1600);
    for (i = 0, woken = 0; i < 20; i++) {
        woken += crowd[i].state == PROC_READY && !crowd[i].sleep_timed;
    }
    CHECK(woken == 20, "twenty sleepers due at one tick are all woken by it");
    CHECK(follower_posts == 1 && !follower.timer_linked, "and an alarm of that tick is posted");
}

/** A sleep to a time of real time waits while the clock is not stepped; a step
 * wakes it before its deadline and leaves a sleep on time since boot asleep. */
static void step_rows(void)
{
    tick_at(1999);
    sleeper.rt_steps = step_count;
    block_on(&sleeper, 9000, 0);
    block_on(&runner, 9000, 0);
    proc_clock_look();
    tick_at(2000);
    CHECK(sleeper.state == PROC_BLOCKED && sleeper.wakeup_tick == 9000,
          "a sleep to a time of real time waits while the clock is not set");
    step_count = 2;
    thread_takes = 0;
    proc_clock_look();
    CHECK(thread_takes == 1, "a step looks at the sleeps on real time alone");
    CHECK(sleeper.state == PROC_READY && sleeper.wakeup_tick == 0 && !sleeper.sleep_timed &&
              sleeper.wakeup_fired == 0,
          "a setting of the clock wakes it before its deadline, not expired");
    CHECK(runner.state == PROC_BLOCKED && runner.wakeup_tick == 9000 && runner.sleep_timed,
          "and leaves a sleep on time since boot asleep");

    thread_takes = 0;
    block_on(&sleeper, 9000, 0);
    proc_clock_look();
    CHECK(thread_takes == 0 && sleeper.state == PROC_BLOCKED, "a second look finds no new step");
    unblock(&sleeper);

    sleeper.state = PROC_BLOCKED;
    sleeper.wakeup_tick = 9000;
    sleeper.rt_steps = step_count++;
    proc_clock_look();
    CHECK(sleeper.state == PROC_READY,
          "a step wakes a thread that is marked blocked and has not switched away yet");
    sleeper.rt_steps = step_count - 1;
    block_on(&sleeper, 9000, 1990 * (int64_t)TICK_NS);
    CHECK(hrtimers_pass() == 1 && sleeper.state == PROC_READY && sleeper.wakeup_fired == 0,
          "a sleep whose time comes after a step it has not seen is not marked expired");
    unblock(&sleeper);
    unblock(&runner);
}

/** A sleep with a time ends at it, before its deadline tick. */
static void between_rows(void)
{
    int64_t t = 3001 * (int64_t)TICK_NS + (int64_t)TICK_NS / 4;

    tick_at(2998);
    block_on(&sleeper, 3003, t);
    CHECK(sleeper.sleep_timer.soft == t && sleeper.sleep_timer.expires == t,
          "a sleep with a time has its timer run at that time");
    clock_ns = t - 1;
    CHECK(hrtimers_pass() == 0 && sleeper.state == PROC_BLOCKED, "and not before");
    kernel_ticks = 3001;
    clock_ns = t;
    CHECK(hrtimers_pass() == 1 && sleeper.state == PROC_READY && sleeper.wakeup_tick == 0 &&
              sleeper.woken && sleeper.wakeup_fired == t,
          "which makes it ready, woken and expired, before its deadline tick");

    t = 3012 * (int64_t)TICK_NS + (int64_t)TICK_NS / 4;
    block_on(&sleeper, 3010, t);
    CHECK(sleeper.sleep_timer.soft == 3010 * (int64_t)TICK_NS && sleeper.sleep_timer.expires == t,
          "a time after the tick, a poll's slack, lets the timer run from the tick on");
    tick_at(3009);
    CHECK(sleeper.state == PROC_BLOCKED, "but not at the tick before");
    tick_at(3010);
    CHECK(sleeper.state == PROC_READY && sleeper.wakeup_fired == 0,
          "an interrupt at the tick ends the sleep, short of its time");

    block_on(&sleeper, 3020, 0);
    kernel_ticks = 3019;
    clock_ns = 3020 * (int64_t)TICK_NS;
    CHECK(hrtimers_pass() == 1 && sleeper.state == PROC_BLOCKED && sleeper.sleep_timer.queued,
          "a timer that runs before its tick is counted starts again");
    kernel_ticks = 3020;
    CHECK(hrtimers_pass() == 1 && sleeper.state == PROC_READY, "and ends the sleep once it is");

    t = 3032 * (int64_t)TICK_NS + (int64_t)TICK_NS / 4;
    block_on(&sleeper, 3030, t);
    clock_ns = 3030 * (int64_t)TICK_NS;
    CHECK(hrtimers_pass() == 1 && sleeper.state == PROC_BLOCKED && sleeper.sleep_timer.soft == t &&
              sleeper.sleep_timer.expires == t,
          "one with a time then waits for that time alone");
    unblock(&sleeper);
}

/** Where only ticks interrupt, a sleep ends at the tick meant. */
static void tick_only_rows(void)
{
    between = 0;
    tick_at(3035);
    block_on(&sleeper, 3040, 0);
    tick_at(3039);
    CHECK(sleeper.state == PROC_BLOCKED, "with ticks alone a sleep does not end a tick early");
    kernel_ticks = 3040;
    clock_ns = 3040 * (int64_t)TICK_NS - 1000;
    CHECK(hrtimers_pass() == 1 && sleeper.state == PROC_READY,
          "a tick a little before its computed time ends the sleep to it");

    block_on(&sleeper, 3042, 3040 * (int64_t)TICK_NS + (int64_t)TICK_NS / 4);
    tick_at(3040);
    CHECK(sleeper.state == PROC_BLOCKED, "a tick before a sleep's time leaves it asleep");
    tick_at(3041);
    CHECK(sleeper.state == PROC_READY, "and the first after its time ends it");
    between = 1;
    unblock(&sleeper);
}

/** A new wait started between the test of a sleeper's time and the record of
 * the expiry is not marked expired: the record is the time tested, which the
 * new wait does not accept as its own. The sleep is on real time, so the
 * function reads the step count after its reading of the clock; that reading
 * moves the sleeper to the new wait. */
static void rearm_rows(void)
{
    int64_t t = 5001 * (int64_t)TICK_NS + (int64_t)TICK_NS / 4;
    int64_t later = 5099 * (int64_t)TICK_NS + (int64_t)TICK_NS / 4;

    tick_at(5000);
    sleeper.rt_steps = step_count;
    block_on(&sleeper, 5003, t);
    rearm = &sleeper;
    rearm_reads = 1;
    restart_tick = 5101;
    restart_ns = later;
    clock_ns = t + 1000;
    (void)hrtimers_pass();
    CHECK(rearm == NULL, "the new wait starts between the test and the record");
    CHECK(sleeper.wakeup_ns == later && sleeper.wakeup_fired != later,
          "a new wait started after the test is not marked expired");
    CHECK(sleeper.wakeup_fired == 0 || sleeper.wakeup_fired == t,
          "the record names only the time tested");
    unblock(&sleeper);
}

/** A step of the clock back after the test of a sleeper's time and the reading
 * of the step count, and before the record of the expiry, lets the thread
 * leave its wait; the thread's end of the wait takes the thread's own lock,
 * which the timer's function holds until its record is made, and reads that
 * record, the wait's own time, so the wait ends expired and does not count its
 * time again from the stepped clock. */
static void late_record_rows(void)
{
    int64_t t = 6001 * (int64_t)TICK_NS + (int64_t)TICK_NS / 4;
    int64_t fired;

    tick_at(6000);
    sleeper.rt_steps = step_count;
    block_on(&sleeper, 6003, t);
    step_reads = 1;
    step_held = 0;
    clock_ns = t + 1000;
    (void)hrtimers_pass();
    CHECK(step_reads == 0 && step_held && sleeper.rt_steps != step_count,
          "the clock is stepped after the test, while the thread's lock is held");
    CHECK(sleeper.state == PROC_READY && sleeper.wakeup_fired == t,
          "the timer ends the wait and records the time it tested");
    cpu_table[0].current = &sleeper;
    fired = proc_wait_set(0, 0, 0, 0);
    cpu_table[0].current = NULL;
    CHECK(fired == t && !sleeper.pi_lock.locked,
          "the end of the wait reads the expiry recorded across the step, so the wait ends");
    CHECK(sleeper.wakeup_tick == 0 && sleeper.wakeup_ns == 0 && sleeper.rt_steps == 0,
          "the end of the wait clears its time");
    unblock(&sleeper);
}

/** A pass on another processor marks a due alarm but arms no event of the
 * alarm's own processor. */
static void event_owner_rows(void)
{
    clock_ns = 0;
    proc_alarm_set_ns(&runner, 10000000, 0);
    runner.alarm_cpu = 1;
    wake_arms = 0;
    clock_ns = 9000000;
    proc_alarm_pass(kernel_ticks);
    CHECK(wake_arms == 0 && !runner.alarm_due,
          "a remote pass does not copy a future event onto this processor");
    runner.alarm_cpu = 0;
    proc_alarm_pass(kernel_ticks);
    CHECK(wake_arms == 1 && wake_ns == 10000000, "the owning processor arms its event again");
    runner.alarm_cpu = 1;
    clock_ns = 10000000;
    proc_alarm_pass(kernel_ticks);
    CHECK(runner.alarm_due, "a remote processor can still expire the alarm once its time comes");
    proc_alarm_set(&runner, 0, 0);
}

/** Fine alarms expire and retain their grid without advancing a coarse tick. */
static void fine_alarm_rows(void)
{
    uint64_t interval;

    runner.state = PROC_RUNNING;
    sleeper.state = PROC_RUNNING;
    clock_ns = 10000000;
    proc_alarm_set_ns(&runner, 500000, 500000);
    CHECK(runner.alarm_fine && wake_ns == 10500000, "a fine alarm arms its own event");
    clock_ns = 10200000;
    CHECK(proc_alarm_read_ns(&runner, &interval) == 300000 && interval == 500000,
          "a fine alarm reports sub-tick time and interval");
    clock_ns = 10499999;
    proc_alarm_pass(kernel_ticks);
    CHECK(!runner.alarm_due && runner_posts == 0, "a fine alarm never expires early");
    clock_ns = 10500000;
    CHECK(proc_alarm_read_ns(&runner, &interval) == 1000,
          "a callback still pending reports one microsecond as Linux does");
    proc_alarm_pass(kernel_ticks);
    CHECK(proc_alarm_read_ns(&runner, &interval) == 0,
          "an expiry already collected reports zero time left");
    CHECK(runner.alarm_due && kernel_ticks == 0, "its expiry needs no coarse tick");
    proc_tick_signals_post();
    CHECK(runner_posts == 1 && runner.alarm_tick == 0 && runner.alarm_interval == 500000,
          "posting stops a fine periodic alarm until its signal is taken");
    clock_ns = 12200000;
    proc_alarm_taken(&runner);
    CHECK(runner.alarm_tick == 12500000 && wake_ns == 12500000,
          "late signal consumption preserves the half-millisecond grid");
    proc_alarm_take(&sleeper, &runner);
    CHECK(sleeper.alarm_fine && sleeper.alarm_tick == runner.alarm_tick &&
              sleeper.alarm_interval == runner.alarm_interval,
          "exec transfers a fine timer with its units");
    proc_alarm_set(&runner, 0, 0);
    proc_alarm_set(&sleeper, 0, 0);
    runner_posts = 0;
    clock_ns = 0;
}

/** Run every check; 0 when each passes, 1 otherwise. */
int main(int argc, char **argv)
{
    int i;

    host_spin_hook = thread_lock_first;
    hrtimer_init(&sleeper.sleep_timer, sleep_timer_run);
    hrtimer_init(&runner.sleep_timer, sleep_timer_run);
    hrtimer_init(&follower.sleep_timer, sleep_timer_run);
    for (i = 0; i < 20; i++) {
        hrtimer_init(&crowd[i].sleep_timer, sleep_timer_run);
    }
    if (argc == 2 && __builtin_strcmp(argv[1], "--fine-alarm") == 0) {
        fine_alarm_rows();
        printf("process-timer-test: fine alarm: %s\n", failures ? "fail" : "pass");
        return failures != 0;
    }
    if (argc == 2 && __builtin_strcmp(argv[1], "--event-owner") == 0) {
        event_owner_rows();
        printf("process-timer-test: event owner: %s\n", failures ? "fail" : "pass");
        return failures != 0;
    }
    fine_alarm_rows();
    alarm_rows();
    alarm_take_rows();
    own_rows();
    sleeper_rows();
    stop_rows();
    wide_rows();
    crowd_rows();
    step_rows();
    between_rows();
    tick_only_rows();
    rearm_rows();
    late_record_rows();
    event_owner_rows();
    if (failures) {
        return 1;
    }
    printf("process-timer-test: pass: the alarms and the sleepers' timers\n");
    return 0;
}

/** Whole-tick arming is checked by the timer's model; these rows check the
 * list's expiry. */
void timer_wake_tick(uint64_t tick)
{
    (void)tick;
}
