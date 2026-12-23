/**
 * Check the deadlines `poll`, `ppoll`, `select` and `pselect6` wait to.
 *
 * host-cflags: -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast
 * host-deps: rach2/sys/tick.c
 * host-deps: tests/host/compat/kheap_host.c
 * host-deps: tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/bkl_held.c
 * host-deps: tests/host/compat/atomic_host.c
 *
 * The system call exports and the poll core's other exports are made private
 * before the source is included, so at -O1, which the host suite and the
 * scripts that build this test use, the native compiler removes every path
 * but the conversions, comparisons and wait this test calls. The enrollment
 * row forces a wake after a record is linked and before the next scan: the
 * wake calls the record's function, which leaves it on its queue, as
 * wait_queue.c does, and marks the poll woken. An unrelated wake must not
 * leave a poll asleep without its record.
 * The `enrollment` argument runs that row alone.
 *
 * A poll's record takes a wake of the kinds its events ask for (POLL_KINDS),
 * or a hangup, and passes over any other.
 *
 * A wait ends at the first tick at or after its end, measured from where in
 * the tick in progress it began, so a timeout of three ticks begun as tick
 * 1000 starts ends at 1003: `poll`'s milliseconds, `ppoll`'s and `pselect6`'s
 * seconds and nanoseconds alike. A `ppoll` of 2.1 ticks rounds up to three;
 * a `ppoll` and a `select` of 1 s and a little more end at the tick after
 * 1000 + TICK_HZ, so seconds count TICK_HZ ticks and a part of a tick rounds
 * up; and a `poll` of 1 ms, a `select` of 1 us and a `ppoll` of 1 ns end at
 * 1001. Begun four tenths into the tick, a `ppoll` of a tenth of a tick ends
 * at 1001 and one of seven tenths at 1002, and a `poll` of a tick at 1002. A
 * zero timeout ends at once, a tick the timer has reached and not yet raised
 * notwithstanding, and a negative or null one has no deadline. The
 * longest `ppoll` timeout of the i686, begun nine tenths into a tick just
 * short of 2^32 ticks, ends 2^31 s and a tick later, past them, and is not
 * reached at the tick it began. A deadline is reached at its tick and not the
 * tick before.
 *
 * A wait also lasts until time since boot has advanced by its timeout. After
 * a lost tick the clock keeps a reading ahead of the count, here eight tenths
 * of a tick past tick 1000. A `poll` of two ticks from there has its deadline
 * tick at 1002, where the clock is short of its end, so the deadline moves to
 * 1003, where it has passed; a `ppoll` of a tick and a half does the same.
 * Without a lost tick, a timeout has passed at its deadline tick, and a
 * `ppoll` of 2^40 seconds, which the tick cuts, ends at its tick alone.
 *
 * A wait that sleeps arms the thread's timer for its end and its slack, as
 * Linux's hrtimer, and ends when it fires: the model's sleep runs the clock
 * to the time armed, or to the deadline tick where none is, as the timer's
 * pass would. A `poll` and an epoll wait of 1 ms, begun a tenth into tick
 * 1000, end 1.05 ms later, where by the tick they ended 3.6 ms later. The
 * slack is Linux's select_estimate_accuracy: the thread's 50 us at a short
 * timeout, a thousandth of a 10 s one, a two-hundredth at a positive nice,
 * at most 100 ms, at least a larger timer slack, and none with a zero timer
 * slack, which a real-time thread has, as does an ordinary child of a
 * real-time parent with reset-on-fork: its 1 ms wait ends at its time, not
 * 1 us later. A real-time thread given a slack takes it as any other does.
 * A zero timeout neither sleeps nor arms the timer, a wait without one
 * never arms it, and a signal or a ready descriptor ends a timed wait at
 * once, its timer cleared. The `hrtimer` argument runs these rows alone.
 */
#include "isr.h"
struct isr_params;
static long sys_poll(struct isr_params *params);
static long sys_ppoll(struct isr_params *params);
static long sys__newselect(struct isr_params *params);
static long sys_select(struct isr_params *params);
static long sys_pselect6(struct isr_params *params);
struct fd_entry;
struct wait_queue;
static short poll_fd(struct fd_entry *e, short events, struct wait_queue **wq);
static short poll_fd_held(struct fd_entry *e, short events, struct wait_queue **wq);
struct poll_deadline;
static int poll_wait(int (*scan)(void *ctx, struct wait_queue **wqs),
                     uint32_t (*kinds)(void *ctx, uint32_t i), void *ctx, uint32_t n,
                     struct poll_deadline *d, const char *wchan);
static int poll_wait_queue(struct wait_queue *wq, int (*ready)(void *ctx), void *ctx,
                           struct poll_deadline *d, const char *wchan);
static int32_t poll_mask_set(uintptr_t umask, uint32_t size);
static int32_t poll_mask_done(int32_t ret);
#include "io/poll.c"

extern int printf(const char *format, ...);
extern int strcmp(const char *a, const char *b);
extern int dprintf(int fd, const char *format, ...);

volatile uint64_t kernel_ticks;

/* The processors' records, which `current_proc` reads when a wait writes
 * back its time left; no thread runs in the model. */
struct percpu cpu_table[NR_CPUS];

/** Set the `n` bytes at `dst` to `value`. */
void *k_memset(void *dst, int value, size_t n)
{
    unsigned char *d = dst;

    while (n-- > 0) {
        *d++ = (unsigned char)value;
    }
    return dst;
}

/** Copy `n` bytes to user memory, the host's own in the model; 0. */
int copy_to_user(void __user *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = src;

    while (n-- > 0) {
        *d++ = *s++;
    }
    return 0;
}

/** The tick count as the kernel reads it whole: the model's `kernel_ticks`. */
uint64_t tick_count(void)
{
    return kernel_ticks;
}
static uint32_t phase_now_ns;

/* A tick the timer has reached and not yet raised, which `rtc_tick_phase`
 * counts and `tick_count` does not: 0 or 1. */
static uint32_t pending_now;

/* When not 0, the reading in nanoseconds the clock keeps after a lost tick
 * put the tick count behind it, which it reads until the count passes. */
static int64_t mono_held_ns;

/** The tick count and the place within the tick, as the deadlines read them. */
void rtc_tick_phase(uint64_t *ticks, uint32_t *phase_ns)
{
    *ticks = kernel_ticks + pending_now;
    *phase_ns = phase_now_ns;
}

/** Time since boot, TICK_NS for each tick of the count from 0 and the place
 * within the tick, or the held reading while it is later. The count of the
 * 2^40 s row is past nanoseconds in 64 bits, so seconds are kept apart. */
void rtc_monotonic(int64_t *seconds, int64_t *nanoseconds)
{
    int64_t sec = (int64_t)(kernel_ticks / TICK_HZ);
    int64_t ns = (int64_t)(kernel_ticks % TICK_HZ * TICK_NS) + phase_now_ns;
    int64_t held_sec = mono_held_ns / 1000000000, held_ns = mono_held_ns % 1000000000;

    if (held_sec > sec || (held_sec == sec && held_ns > ns)) {
        sec = held_sec;
        ns = held_ns;
    }
    *seconds = sec;
    *nanoseconds = ns;
}

/** The uptime's seconds and ticks, which count from tick 0, and the count. */
void tick_now(uint32_t *seconds, uint32_t *second_ticks, uint64_t *ticks)
{
    *seconds = (uint32_t)(kernel_ticks / TICK_HZ);
    *second_ticks = (uint32_t)(kernel_ticks % TICK_HZ);
    *ticks = kernel_ticks;
}
static int failures;

#define CHECK(c, detail)                                          \
    do {                                                          \
        if (!(c)) {                                               \
            dprintf(2, "poll-deadline-test: fail: %s\n", detail); \
            failures++;                                           \
        }                                                         \
    } while (0)

/** The deadline tick of a `poll` of `ms` milliseconds, or 0, with `*set`
 * whether it has one. */
static uint64_t ms_tick(int ms, int *set)
{
    struct poll_deadline d;

    poll_ms_deadline(ms, &d);
    *set = d.set;
    return d.set ? d.tick : 0;
}

/** The deadline tick of a `ppoll` of `ts`, or 0, with `*set` whether it has
 * one. */
static uint64_t ts_tick(const struct poll_timespec *ts, int *set)
{
    struct poll_deadline d;

    ts_deadline(ts, &d);
    *set = d.set;
    return d.set ? d.tick : 0;
}

/** The deadline tick of a `select` of `tv`, or 0, with `*set` whether it has
 * one. */
static uint64_t tv_tick(struct poll_timeval *tv, int *set)
{
    struct poll_deadline d;

    tv_deadline(tv, &d);
    *set = d.set;
    return d.set ? d.tick : 0;
}

/* The milliseconds and the nanoseconds of `n` ticks. */
#define TICKS_MS(n) ((int)((n) * (1000u / TICK_HZ)))
#define TICKS_NS(n) ((long)((n) * TICK_NS))

/** The rows of a clock that a lost tick put ahead of the count, and of one
 * that is not. */
static void held_clock(void)
{
    struct poll_deadline d;
    struct poll_timespec ts;

    kernel_ticks = 1000;
    phase_now_ns = 0;
    mono_held_ns = 1000LL * TICK_NS + TICKS_NS(8) / 10;
    poll_ms_deadline(TICKS_MS(2), &d);
    CHECK(d.tick == 1002, "a poll of two ticks from a clock 0.8 tick ahead of tick 1000 has its "
                          "deadline tick at 1002");
    kernel_ticks = 1002;
    CHECK(!deadline_passed(&d) && d.tick == 1003,
          "where the clock is short of its end, and the deadline moves to 1003");
    kernel_ticks = 1003;
    CHECK(deadline_passed(&d), "where it has passed");
    kernel_ticks = 1000;
    ts.tv_sec = 0;
    ts.tv_nsec = TICKS_NS(3) / 2;
    ts_deadline(&ts, &d);
    kernel_ticks = 1002;
    CHECK(d.tick == 1002 && !deadline_passed(&d) && d.tick == 1003,
          "a ppoll of a tick and a half from there moves to 1003 as well");
    mono_held_ns = 0;
    kernel_ticks = 1000;
    poll_ms_deadline(TICKS_MS(3), &d);
    kernel_ticks = 1003;
    CHECK(d.tick == 1003 && deadline_passed(&d),
          "without a lost tick a poll of three ticks from tick 1000 has passed at 1003");
    kernel_ticks = 1000;
    ts.tv_sec = (long)((int64_t)1 << 40);
    ts.tv_nsec = 999999999;
    ts_deadline(&ts, &d);
    kernel_ticks = d.tick;
    CHECK(deadline_passed(&d), "a ppoll of 2^40 s, which the tick cuts, ends at its tick alone");
}

/** The rows of a zero timeout begun while a tick is pending, which must be
 * reached and passed at once, as a wait that does not sleep. */
static void pending_tick(void)
{
    struct poll_deadline d;
    struct poll_timespec ts;
    struct poll_timeval tv;

    kernel_ticks = 1000;
    phase_now_ns = 0;
    mono_held_ns = 0;
    pending_now = 1;
    poll_ms_deadline(0, &d);
    CHECK(d.tick == 1000 && deadline_reached(d.tick) && deadline_passed(&d),
          "a zero poll timeout begun with a tick pending ends at once");
    ts.tv_sec = 0;
    ts.tv_nsec = 0;
    ts_deadline(&ts, &d);
    CHECK(d.tick == 1000 && deadline_reached(d.tick) && deadline_passed(&d),
          "a zero ppoll timeout begun with a tick pending ends at once");
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    tv_deadline(&tv, &d);
    CHECK(d.tick == 1000 && deadline_reached(d.tick) && deadline_passed(&d),
          "a zero select timeout begun with a tick pending ends at once");
    poll_ms_deadline(1, &d);
    CHECK(d.tick == 1002, "a poll of 1 ms begun with a tick pending ends at the tick after it");
    pending_now = 0;
}

/** Take `lock` with interrupts off: one thread, so nothing waits. */
uint32_t spin_lock_irqsave(struct spinlock *lock)
{
    lock->locked = 1;
    return 0;
}

/** Give `lock` back. */
void spin_unlock_irqrestore(struct spinlock *lock, uint32_t flags)
{
    (void)flags;
    lock->locked = 0;
}

static process_t waiter;
static wait_queue_t watched;
static int filing_wake, invalid_sleeps, scans;
static uint32_t filing_kind;

/** Take a model spinlock; one processor can never wait for itself. */
void spin_lock(struct spinlock *lock)
{
    if (lock->locked) {
        __builtin_trap();
    }
    lock->locked = 1;
}

/** Release a model spinlock. */
void spin_unlock(struct spinlock *lock)
{
    lock->locked = 0;
}

/* Nonzero while a row has a signal pending for the waiter. */
static int signal_now;

/** Whether the row has a signal pending; none in the enrollment row. */
int signal_pending(void)
{
    return signal_now;
}

/* The times `proc_wait_set` armed and how often it was called with one. */
static int64_t armed_ns;
static int arms, disarms;

/** Set the waiter's timed wait as process.c does, recording each arming
 * and each end of a timed wait; no pass races it in the model. */
int64_t proc_wait_set(uint64_t tick, int64_t ns, uint32_t steps, int fresh)
{
    (void)steps;
    (void)fresh;
    current_proc->wakeup_tick = tick;
    current_proc->wakeup_ns = ns;
    if (ns != 0) {
        armed_ns = ns;
        arms++;
    } else {
        disarms++;
    }
    return 0;
}

/** `rtc_monotonic` as nanoseconds since boot. */
int64_t rtc_monotonic_ns(void)
{
    int64_t sec, ns;

    rtc_monotonic(&sec, &ns);
    return sec * 1000000000LL + ns;
}

/** Set the model's clock to `ns` since boot, the tick count with it. */
static void clock_at(int64_t ns)
{
    kernel_ticks = (uint64_t)(ns / TICK_NS);
    phase_now_ns = (uint32_t)(ns % TICK_NS);
}

/* Nonzero while a row's sleep runs the clock to the waiter's timer; the
 * sleeps it made; and, when not 0, what it does at its first sleep: 1
 * posts a signal, 2 makes the watched descriptor ready. */
static int timed_row, timed_sleeps, timed_event;
static int timed_ready;

/** Make `p` ready if it is blocked, as wait_queue.c does: 1 when it was. */
int wq_ready_deferred(process_t *p, uint64_t *cpus)
{
    (void)cpus;
    if (p->state != PROC_BLOCKED) {
        return 0;
    }
    p->state = PROC_READY;
    return 1;
}

/** File a record, then force one other processor's unrelated wake, which
 * calls the record's function and leaves it filed. */
void wq_poll_add(wait_queue_t *wq, struct wq_waiter *w)
{
    uint64_t cpus = 0;

    w->next = wq->head;
    wq->head = w;
    if (filing_wake) {
        filing_wake = 0;
        if (filing_kind & WQ_ROOM) {
            wq->wakes[1]++;
        }
        (void)w->func(w, filing_kind, 0, &cpus);
    }
}

/** Supply input after recording a sleep whose enrollment was lost. In a
 * timed row, run the clock to the time the waiter's timer is armed for, or
 * to its deadline tick where none is, as the timer's pass wakes it, or
 * deliver the row's event at once. */
void schedule(void)
{
    invalid_sleeps += current_proc->state == PROC_BLOCKED && watched.head == NULL;
    if (timed_row && current_proc->state == PROC_BLOCKED) {
        timed_sleeps++;
        if (timed_event == 1) {
            current_proc->sig_woken = 1;
            signal_now = 1;
        } else if (timed_event == 2) {
            timed_ready = 1;
        } else if (current_proc->wakeup_ns != 0) {
            clock_at(current_proc->wakeup_ns);
        } else if (current_proc->wakeup_tick != 0) {
            clock_at((int64_t)current_proc->wakeup_tick * TICK_NS);
        }
        timed_event = 0;
        current_proc->wakeup_tick = 0;
    }
    current_proc->state = PROC_READY;
}

/** No model wait idles; record one as an invalid sleep and end it. */
void idle_wait_irq_off(void)
{
    invalid_sleeps++;
    current_proc->state = PROC_READY;
}

/** Remove a poll record when a scan, wake or completed wait withdraws it. */
void wq_poll_remove(wait_queue_t *wq, struct wq_waiter *w)
{
    struct wq_waiter **link;

    if (!wq) {
        return;
    }
    for (link = &wq->head; *link; link = &(*link)->next) {
        if (*link == w) {
            *link = w->next;
            w->next = NULL;
            break;
        }
    }
}

/** No input at the first two scans; input arrives before the next. */
static int enrollment_scan(void *ctx, struct wait_queue **wqs)
{
    (void)ctx;
    wqs[0] = &watched;
    return ++scans >= 3;
}

/** Nothing ready until a row's event makes the watched descriptor so. */
static int timed_scan(void *ctx, struct wait_queue **wqs)
{
    (void)ctx;
    wqs[0] = &watched;
    return timed_ready;
}

/** Whether the watched queue's one record says ready, for
 * `poll_wait_queue`. */
static int timed_queue_ready(void *ctx)
{
    (void)ctx;
    return timed_ready;
}

/** Begin a timed row a tenth into tick 1000, with the waiter running at
 * the default slack and policy and nothing armed. */
static void timed_begin(void)
{
    current_proc = &waiter;
    waiter.state = PROC_RUNNING;
    waiter.wakeup_tick = 0;
    waiter.wakeup_ns = 0;
    waiter.sig_woken = 0;
    waiter.timer_slack_ns = PROC_TIMER_SLACK_NS;
    waiter.nice = 0;
    waiter.sched_policy = 0;
    watched.head = NULL;
    signal_now = 0;
    timed_row = 1;
    timed_sleeps = timed_event = timed_ready = 0;
    arms = disarms = 0;
    armed_ns = 0;
    mono_held_ns = 0;
    pending_now = 0;
    kernel_ticks = 1000;
    phase_now_ns = TICKS_NS(1) / 10;
}

/** The slack of a wait with `left` nanoseconds to go, at nice `nice` with
 * the policy `policy` and the timer slack `slack`. */
static uint64_t slack_of(int64_t left, int nice, int policy, uint64_t slack)
{
    current_proc = &waiter;
    waiter.nice = nice;
    waiter.sched_policy = (uint8_t)policy;
    waiter.timer_slack_ns = slack;
    return poll_slack(left);
}

/** The rows of the slack a timed wait's timer takes. */
static void slack_rows(void)
{
    CHECK(slack_of(1000000, 0, 0, PROC_TIMER_SLACK_NS) == 50000,
          "a wait of 1 ms takes the thread's slack of 50 us");
    CHECK(slack_of(10000000000LL, 0, 0, PROC_TIMER_SLACK_NS) == 10000000,
          "a wait of 10 s takes a thousandth, 10 ms");
    CHECK(slack_of(10000000000LL, 1, 0, PROC_TIMER_SLACK_NS) == 50000000,
          "and a two-hundredth, 50 ms, at nice 1");
    CHECK(slack_of(1000000000000LL, 0, 0, PROC_TIMER_SLACK_NS) == 100000000,
          "a wait of 1000 s takes at most 100 ms");
    CHECK(slack_of(1000000, 0, 0, 1000000) == 1000000,
          "a timer slack of 1 ms is more than a 1 ms wait's thousandth, and is taken");
    CHECK(slack_of(-5, 0, 0, PROC_TIMER_SLACK_NS) == 50000,
          "a wait whose end has passed takes the timer slack");
    CHECK(slack_of(10000000000LL, 0, SCHED_FIFO, 0) == 0 &&
              slack_of(10000000000LL, 0, SCHED_DEADLINE, 0) == 0,
          "a real-time or deadline thread, whose timer slack is zero, takes none");
    CHECK(slack_of(10000000000LL, 0, SCHED_FIFO, PROC_TIMER_SLACK_NS) == 10000000 &&
              slack_of(10000000000LL, 1, SCHED_RR, PROC_TIMER_SLACK_NS) == 50000000 &&
              slack_of(1000000, 0, SCHED_DEADLINE, PROC_TIMER_SLACK_NS) == 50000,
          "a real-time or deadline thread with a timer slack takes it as an ordinary one");
    CHECK(slack_of(1000000, 0, 0, 0) == 0 && slack_of(10000000000LL, 1, 0, 0) == 0,
          "an ordinary thread with a zero timer slack takes none");
}

/** The rows of the timer a timed wait arms, and of its slack. */
static void hrtimer(void)
{
    struct poll_deadline d;
    struct poll_timespec ts;
    int64_t begun;
    int rc;

    slack_rows();
    timed_begin();
    begun = rtc_monotonic_ns();
    poll_ms_deadline(1, &d);
    rc = poll_wait(timed_scan, NULL, NULL, 1, &d, "hrtimer");
    CHECK(rc == 0 && timed_sleeps == 1, "a poll of 1 ms ends at its timeout after one sleep");
    CHECK(arms == 1 && armed_ns == begun + 1000000 + 50000,
          "its timer is armed for its end and the slack of 50 us");
    CHECK(rtc_monotonic_ns() - begun == 1050000,
          "and it ends 1.05 ms after it began, not at the next tick, 3.6 ms after");
    CHECK(disarms == 1 && waiter.wakeup_ns == 0 && waiter.wakeup_tick == 0 && !watched.head,
          "it ends with its timer cleared and no record filed");

    timed_begin();
    begun = rtc_monotonic_ns();
    poll_ms_deadline(1, &d);
    rc = poll_wait_queue(&watched, timed_queue_ready, NULL, &d, "ep_poll");
    CHECK(rc == 0 && timed_sleeps == 1 && rtc_monotonic_ns() - begun == 1050000,
          "an epoll wait of 1 ms ends 1.05 ms after it began");
    CHECK(disarms == 1 && waiter.wakeup_ns == 0 && !watched.head,
          "with its timer cleared and its record off the queue");

    timed_begin();
    begun = rtc_monotonic_ns();
    ts.tv_sec = 0;
    ts.tv_nsec = 2500000;
    ts_deadline(&ts, &d);
    rc = poll_wait(timed_scan, NULL, NULL, 1, &d, "hrtimer");
    CHECK(rc == 0 && rtc_monotonic_ns() - begun == 2550000,
          "a ppoll of 2.5 ms ends 2.55 ms after it began");

    timed_begin();
    poll_ms_deadline(0, &d);
    rc = poll_wait(timed_scan, NULL, NULL, 1, &d, "hrtimer");
    CHECK(rc == 0 && timed_sleeps == 0 && arms == 0,
          "a zero timeout ends at once, without a sleep or a timer");

    timed_begin();
    d.set = 0;
    timed_event = 2;
    rc = poll_wait(timed_scan, NULL, NULL, 1, &d, "hrtimer");
    CHECK(rc == 1 && arms == 0 && disarms == 0 && kernel_ticks == 1000,
          "a wait without a timeout arms no timer and ends at the descriptor's readiness");

    timed_begin();
    poll_ms_deadline(1000, &d);
    timed_event = 2;
    rc = poll_wait(timed_scan, NULL, NULL, 1, &d, "hrtimer");
    CHECK(rc == 1 && arms == 1 && disarms == 1 && kernel_ticks == 1000,
          "a ready descriptor ends a timed wait at once, its timer cleared");

    timed_begin();
    poll_ms_deadline(1000, &d);
    timed_event = 1;
    rc = poll_wait(timed_scan, NULL, NULL, 1, &d, "hrtimer");
    CHECK(rc == -EINTR && disarms == 1 && waiter.wakeup_ns == 0 && kernel_ticks == 1000,
          "a signal ends a timed wait at once, its timer cleared");

    timed_begin();
    poll_ms_deadline(1000, &d);
    timed_event = 1;
    rc = poll_wait_queue(&watched, timed_queue_ready, NULL, &d, "ep_poll");
    CHECK(rc == -EINTR && disarms == 1 && kernel_ticks == 1000, "and a timed epoll wait as well");
    timed_row = 0;
    signal_now = 0;
    waiter.sig_woken = 0;
    phase_now_ns = 0;
}

/** An unrelated filing wake cannot leave the next input without a waiter. */
static void enrollment(void)
{
    struct poll_deadline d;
    int kind;

    for (kind = 0; kind < 2; kind++) {
        current_proc = &waiter;
        waiter.state = PROC_RUNNING;
        watched.head = NULL;
        watched.wakes[1] = 0;
        filing_wake = 1;
        filing_kind = kind ? WQ_ROOM : 0;
        invalid_sleeps = scans = 0;
        d.set = 0;
        CHECK(poll_wait(enrollment_scan, NULL, NULL, 1, &d, "enrollment") == 1,
              "a data arrival after an unrelated filing wake completes the wait");
        CHECK(!invalid_sleeps, "no sleep after an unrelated wake removed the record");
        CHECK(!watched.head, "the completed wait withdraws its queue records");
        CHECK(waiter.state == PROC_RUNNING && !waiter.wakeup_tick,
              "the completed wait is running with no timer wake");
        CHECK(!waiter.wakeup_ns, "a wait without a timeout arms no timer");
    }
}

/** Run every check; 0 when each passes, 1 otherwise. */
/** Whether a wake of the kinds `woken` marks the waiter through a record
 * for the kinds `asked`. */
static int kind_marks(uint32_t asked, uint32_t woken)
{
    struct wq_waiter rec;
    uint64_t cpus = 0;

    current_proc = &waiter;
    waiter.state = PROC_RUNNING;
    waiter.poll_woken = 0;
    poll_rec_init(&rec, 0, asked);
    (void)rec.func(&rec, woken, 0, &cpus);
    return waiter.poll_woken != 0;
}

/** The rows of the kinds a poll's record takes (`POLL_KINDS`). */
static void kind_rows(void)
{
    CHECK(!kind_marks(POLL_KINDS(POLLIN), WQ_ROOM), "a poll for input passes over a wake of room");
    CHECK(kind_marks(POLL_KINDS(POLLIN), WQ_DATA) && kind_marks(POLL_KINDS(POLLIN), WQ_HANGUP),
          "and is woken by input and by a hangup");
    CHECK(!kind_marks(POLL_KINDS(POLLOUT), WQ_DATA), "a poll for room passes over a wake of input");
    CHECK(kind_marks(POLL_KINDS(POLLOUT), WQ_ROOM) && kind_marks(POLL_KINDS(POLLOUT), WQ_HANGUP),
          "and is woken by room and by a hangup");
    CHECK(kind_marks(POLL_KINDS(0), WQ_HANGUP), "a poll for no event is woken by a hangup");
    CHECK(kind_marks(POLL_KINDS(POLLIN), WQ_DATA | WQ_ROOM), "one kind of a wake's two is enough");
    CHECK(kind_marks(0, WQ_ROOM) && kind_marks(0, WQ_DATA) && !kind_marks(0, WQ_FREE),
          "a record for no kind takes each wake but its queue's end");
    waiter.poll_woken = 0;
}

int main(int argc, char **argv)
{
    struct poll_timespec ts;
    struct poll_timeval tv;
    int has = -1;

    if (argc == 2 && strcmp(argv[1], "enrollment") == 0) {
        enrollment();
        printf("poll-enrollment-test: %d failures\n", failures);
        return failures != 0;
    }
    if (argc == 2 && strcmp(argv[1], "hrtimer") == 0) {
        hrtimer();
        printf("poll-hrtimer-test: %d failures\n", failures);
        return failures != 0;
    }
    enrollment();
    kind_rows();
    hrtimer();
    kernel_ticks = 1000;
    CHECK(ms_tick(TICKS_MS(3), &has) == 1003 && has == 1,
          "a poll of three ticks from tick 1000 ends at 1003");
    CHECK(ms_tick(1, &has) == 1001, "a poll of 1 ms from tick 1000 ends at 1001");
    phase_now_ns = TICKS_NS(4) / 10;
    CHECK(ms_tick(TICKS_MS(1), &has) == 1002,
          "a poll of a tick begun four tenths into a tick ends two ticks later");
    ts.tv_sec = 0;
    ts.tv_nsec = TICKS_NS(1) / 10;
    CHECK(ts_tick(&ts, &has) == 1001,
          "a ppoll of a tenth of a tick begun four tenths into a tick ends at the next");
    ts.tv_nsec = TICKS_NS(7) / 10;
    CHECK(ts_tick(&ts, &has) == 1002, "and one of seven tenths at the tick after");
    phase_now_ns = 0;
    CHECK(ms_tick(0, &has) == 1000 && has == 1, "a zero poll timeout ends at once");
    CHECK(ms_tick(-1, &has) == 0 && has == 0, "a negative poll timeout has no deadline");
    ts.tv_sec = 0;
    ts.tv_nsec = TICKS_NS(3);
    CHECK(ts_tick(&ts, &has) == 1003 && has == 1,
          "a ppoll of three ticks from tick 1000 ends at 1003");
    ts.tv_nsec = TICKS_NS(21) / 10;
    CHECK(ts_tick(&ts, &has) == 1003, "a ppoll of 2.1 ticks rounds up to three");
    ts.tv_nsec = 1;
    CHECK(ts_tick(&ts, &has) == 1001, "a ppoll of 1 ns from tick 1000 ends at 1001");
    ts.tv_sec = 1;
    ts.tv_nsec = 1;
    CHECK(ts_tick(&ts, &has) == 1001u + TICK_HZ,
          "a ppoll of 1 s and 1 ns from tick 1000 ends a second and a tick later");
    ts.tv_sec = 0;
    ts.tv_nsec = 0;
    CHECK(ts_tick(&ts, &has) == 1000 && has == 1, "a zero ppoll timeout ends at once");
    tv.tv_sec = 0;
    tv.tv_usec = 1;
    CHECK(tv_tick(&tv, &has) == 1001 && has == 1, "a select of 1 us from tick 1000 ends at 1001");
    tv.tv_sec = 1;
    tv.tv_usec = 1;
    CHECK(tv_tick(&tv, &has) == 1001u + TICK_HZ,
          "a select of 1 s and 1 us from tick 1000 ends a second and a tick later");
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    CHECK(tv_tick(&tv, &has) == 1000 && has == 1, "a zero select timeout ends at once");
    CHECK(!deadline_reached(1001), "a deadline one tick ahead is not reached");
    CHECK(deadline_reached(1000) && deadline_reached(999),
          "a deadline at the tick or behind it is");
    has = -1;
    CHECK(ts_tick(NULL, &has) == 0 && has == 0, "a null ppoll timeout has no deadline");
    ts.tv_sec = 0x7FFFFFFF;
    ts.tv_nsec = 999999999;
    kernel_ticks = 0xFFFFFFF0u;
    phase_now_ns = TICKS_NS(9) / 10;
    CHECK(ts_tick(&ts, &has) - kernel_ticks == 0x7FFFFFFFull * TICK_HZ + TICK_HZ + 1u,
          "the longest ppoll timeout of the i686 ends 2^31 s and a tick later, past 2^32 ticks");
    CHECK(!deadline_reached(ts_tick(&ts, &has)),
          "and its deadline is not reached at the tick it began");
    held_clock();
    pending_tick();
    if (failures) {
        return 1;
    }
    printf("poll-deadline-test: pass: poll, ppoll and select deadlines\n");
    return 0;
}
