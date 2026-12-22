/**
 * rttimeprobe: RLIMIT_RTTIME, the time a real-time thread may run without a
 * sleep, and the signals that end a thread which passes it.
 *
 * The limit reads unlimited at first, takes a soft value up to the hard one,
 * is shown in /proc/self/limits and passes to a child, and a child without
 * root may lower its hard value and not raise it. Then one child after
 * another spins:
 *
 * At SCHED_FIFO with a soft limit of 100 ms and a hard one of 2.5 s, giving
 * up the processor at each turn, a child gets SIGXCPU three times, at 0.1,
 * 1.1 and 2.1 s of the kernel's count, and then SIGKILL. The kernel moves
 * the soft limit on by a second at each, past the hard one at the last, and
 * the handler reads it. The number of signals before the kill shows their
 * times by that count alone: a signal every 0.8 s would come four times, and
 * one every 1.2 s twice. No signal comes before the monotonic clock has gone
 * as far as the ticks counted, less two.
 *
 * With both limits at 100 ms, SIGKILL comes and no SIGXCPU.
 *
 * At SCHED_RR with both limits at 200 ms, a child that sleeps a millisecond
 * after each 20 ms of its processor time runs for 600 ms in all and ends by
 * itself, since each sleep clears the count.
 *
 * At SCHED_OTHER with both limits at 100 ms, a child that never sleeps runs
 * for 400 ms, ends by itself, and finds its limits as they were.
 *
 * The probe sets no time limit: a kernel that never ends a child leaves it
 * spinning until the case's own bound. It runs on Linux too, whose answers
 * it holds. Needs root. Writes etude's report records (probe_report.h), an
 * assertion for each check in the order of `assertion_id`. Prints
 * "RTTIMEPROBE OK" and exits 0, or "RTTIMEPROBE FAIL: " and the reason and
 * exits 1.
 */

#include "probe.h"
#include "probe_args.h"
#include "probe_report.h"

#if defined __x86_64__
#define SYS_SCHED_SETSCHEDULER 144
#else
#define SYS_SCHED_SETSCHEDULER 156
#endif

#define RLIMIT_RTTIME 15
#define UNLIMITED     (~0ULL)

#define SCHED_OTHER 0
#define SCHED_FIFO  1
#define SCHED_RR    2

#define CLOCK_MONOTONIC         1
#define CLOCK_THREAD_CPUTIME_ID 3

#define EPERM  1
#define EINTR  4
#define EINVAL 22

#define SIGKILL     9
#define SIGXCPU     24
#define SA_SIGINFO  0x4
#define SA_RESTORER 0x04000000
#define SI_KERNEL   0x80

/* The kernel's tick in microseconds, 250 a second here and on Debian. */
#define TICK_US 4000ul

/** The limit prlimit64 reads and writes, of 64-bit fields on both. */
struct rlimit64 {
    unsigned long long cur;
    unsigned long long max;
};

/** The kernel's sigaction: a mask of 64 bits. */
struct k_sigaction {
    void (*handler)(int, const int *, void *);
    unsigned long flags;
    void (*restorer)(void);
    unsigned int mask[2];
};

/* What a child leaves for the probe, in memory both map: the SIGXCPUs its
 * handler has taken, for the first eight the soft limit read in the handler,
 * the siginfo's code and the microseconds since the child became real-time,
 * and the processor time of a child that ended by itself. */
#define SIGNALS_KEPT 8
struct seen {
    volatile unsigned int signals;
    volatile unsigned long long soft[SIGNALS_KEPT];
    volatile int code[SIGNALS_KEPT];
    volatile unsigned long after[SIGNALS_KEPT];
    volatile unsigned long ran;
};
static struct seen *seen;

/* The monotonic clock in microseconds when the child became real-time. */
static unsigned long began;

/* The one child alive, for failure cleanup; 0 in the child and after reap. */
static long child_pid;

/* The assertions, a check each, in the order the probe makes them. */
static const char *const assertion_id[] = {"limit", "inherit", "signals",
                                           "kill",  "sleep",   "ordinary"};

PROBE_RT_RESTORER(rttime_restorer);
extern void rttime_restorer(void);

/** End the calling process with `status`; it does not return. */
static void sys_exit(int status)
{
    syscall1(SYS_EXIT, status);
    __builtin_unreachable();
}

/** Write `s` to standard output. */
static void say(const char *s)
{
    long n = 0;

    while (s[n]) {
        n++;
    }
    syscall3(SYS_WRITE, 1, (long)s, n);
}

/** Wait for the child to end and return its status. */
static int reap(void)
{
    int status = 0;
    long r;

    do {
        r = syscall3(SYS_WAITPID, child_pid, (long)&status, 0);
    } while (r == -EINTR);
    child_pid = 0;
    return r < 0 ? -1 : status;
}

/** Print "RTTIMEPROBE FAIL: " and `why`, end the report at the assertion
 * that `why` fails, end the child and exit 1. */
static void fail(const char *why)
{
    say("RTTIMEPROBE FAIL: ");
    say(why);
    say("\n");
    report_stop(why);
    if (child_pid > 0) {
        syscall2(SYS_KILL, child_pid, SIGKILL);
        (void)reap();
    }
    sys_exit(1);
}

/** The clock `id` in microseconds, which wraps with a long. */
static unsigned long clock_us(long id)
{
    long ts[2] = {0, 0};

    syscall2(SYS_CLOCK_GETTIME, id, (long)ts);
    return (unsigned long)ts[0] * 1000000ul + (unsigned long)ts[1] / 1000ul;
}

/** Set the caller's RLIMIT_RTTIME; 0, or a negated errno. */
static long limit_set(unsigned long long cur, unsigned long long max)
{
    struct rlimit64 r;

    r.cur = cur;
    r.max = max;
    return syscall4(SYS_PRLIMIT64, 0, RLIMIT_RTTIME, (long)&r, 0);
}

/** Whether the caller's RLIMIT_RTTIME reads as `cur` and `max`. */
static int limit_is(unsigned long long cur, unsigned long long max)
{
    struct rlimit64 r;

    r.cur = r.max = 7;
    return syscall4(SYS_PRLIMIT64, 0, RLIMIT_RTTIME, 0, (long)&r) == 0 && r.cur == cur &&
           r.max == max;
}

/** Whether /proc/self/limits has the line `want`. */
static int limits_show(const char *want)
{
    static char text[4096];
    long fd = syscall3(SYS_OPEN, (long)"/proc/self/limits", 0, 0);
    long n = 0, got, i, k;

    if (fd < 0) {
        return 0;
    }
    while (n < (long)sizeof(text) - 1 &&
           (got = syscall3(SYS_READ, fd, (long)text + n, (long)sizeof(text) - 1 - n)) > 0) {
        n += got;
    }
    syscall1(SYS_CLOSE, fd);
    for (i = 0; i < n; i++) {
        for (k = 0; want[k] != '\0' && i + k < n && text[i + k] == want[k]; k++) {
        }
        if (want[k] == '\0' && (i == 0 || text[i - 1] == '\n')) {
            return 1;
        }
    }
    return 0;
}

/** SIGXCPU's handler: keep the soft limit as the kernel left it, the
 * siginfo's code and the time since the child became real-time. */
static void on_xcpu(int signo, const int *info, void *context)
{
    struct rlimit64 r;
    unsigned int n = seen->signals;

    (void)signo;
    (void)context;
    r.cur = r.max = 0;
    syscall4(SYS_PRLIMIT64, 0, RLIMIT_RTTIME, 0, (long)&r);
    if (n < SIGNALS_KEPT) {
        seen->soft[n] = r.cur;
        seen->code[n] = info[2];
        seen->after[n] = clock_us(CLOCK_MONOTONIC) - began;
    }
    seen->signals = n + 1;
}

/**
 * Fork a child that takes SIGXCPU by `on_xcpu`, with the limits `cur` and
 * `max` and `policy` at the priority 1, or 0 for SCHED_OTHER. Returns 1 in
 * the child, once it has the policy, and 0 in the probe.
 */
static int spinner(unsigned long long cur, unsigned long long max, int policy)
{
    struct k_sigaction ka;
    int priority = policy == SCHED_OTHER ? 0 : 1;
    unsigned char *b = (unsigned char *)seen;
    unsigned int i;
    long pid;

    for (i = 0; i < sizeof(*seen); i++) {
        b[i] = 0;
    }
    pid = syscall0(SYS_FORK);
    if (pid < 0) {
        fail("fork");
    }
    if (pid > 0) {
        child_pid = pid;
        return 0;
    }
    ka.handler = on_xcpu;
    ka.flags = SA_SIGINFO | SA_RESTORER;
    ka.restorer = rttime_restorer;
    ka.mask[0] = ka.mask[1] = 0;
    began = clock_us(CLOCK_MONOTONIC);
    if (syscall4(SYS_RT_SIGACTION, SIGXCPU, (long)&ka, 0, 8) != 0 || limit_set(cur, max) != 0 ||
        syscall3(SYS_SCHED_SETSCHEDULER, 0, policy, (long)&priority) != 0) {
        sys_exit(2);
    }
    return 1;
}

/** Spin until the thread has had `us` more microseconds of processor time. */
static void spin(unsigned long us)
{
    unsigned long from = clock_us(CLOCK_THREAD_CPUTIME_ID);

    while (clock_us(CLOCK_THREAD_CPUTIME_ID) - from < us) {
    }
}

/** The limit's values, its refusals and its line in /proc/self/limits. */
static void run_limit(void)
{
    if (!limit_is(UNLIMITED, UNLIMITED)) {
        fail("RLIMIT_RTTIME does not read as unlimited, Linux's default");
    }
    if (limit_set(200001, 200000) != -EINVAL || !limit_is(UNLIMITED, UNLIMITED)) {
        fail("a soft limit above the hard one was not refused with EINVAL");
    }
    if (limit_set(200000, 300000) != 0 || !limit_is(200000, 300000)) {
        fail("limits of 200000 and 300000 do not read back");
    }
    if (!limits_show("Max realtime timeout      200000               300000               us")) {
        fail("/proc/self/limits does not show the limits set");
    }
    report_held();
}

/** The checks of a child without root that inherited the limits 200000 and
 * 300000: 0, or the step that went wrong. */
static int unprivileged(void)
{
    if (!limit_is(200000, 300000)) {
        return 1;
    }
    if (syscall3(SYS_SETRESUID, probe_id(1000), probe_id(1000), probe_id(1000)) != 0) {
        return 2;
    }
    if (limit_set(200000, 300001) != -EPERM || !limit_is(200000, 300000)) {
        return 3;
    }
    return limit_set(200000, 200000) != 0 || !limit_is(200000, 200000) ? 4 : 0;
}

/** A child has its parent's limits, and without root may only lower the
 * hard one; root sets both back. */
static void run_inherit(void)
{
    long pid = syscall0(SYS_FORK);

    if (pid < 0) {
        fail("fork");
    }
    if (pid == 0) {
        sys_exit(unprivileged());
    }
    child_pid = pid;
    if (reap() != 0) {
        fail("a child without root did not inherit the limits, or could raise the hard one or not "
             "lower it");
    }
    if (limit_set(UNLIMITED, UNLIMITED) != 0) {
        fail("root could not raise the hard limit");
    }
    report_held();
}

/** SIGXCPU at the soft limit and each second after it, and SIGKILL at the
 * hard one, for a thread that yields and never sleeps. */
static void run_signals(void)
{
    unsigned int i;
    int status;

    if (spinner(100000, 2500000, SCHED_FIFO)) {
        for (;;) {
            syscall0(SYS_SCHED_YIELD);
        }
    }
    status = reap();
    if (status != SIGKILL) {
        fail("a real-time thread past its hard limit was not ended by SIGKILL");
    }
    if (seen->signals != 3) {
        fail("SIGXCPU did not come three times, at 0.1, 1.1 and 2.1 s, before SIGKILL at 2.5 s");
    }
    for (i = 0; i < 3; i++) {
        if (seen->soft[i] != 1100000ull + i * 1000000ull) {
            fail("the soft limit did not move on by a second at each SIGXCPU");
        }
        if (seen->code[i] != SI_KERNEL) {
            fail("SIGXCPU's siginfo did not say SI_KERNEL");
        }
        if (seen->after[i] < 100000ul + i * 1000000ul - 2 * TICK_US) {
            fail("SIGXCPU came before its time");
        }
    }
    report_held();
}

/** SIGKILL alone where the soft limit is the hard one. */
static void run_kill(void)
{
    if (spinner(100000, 100000, SCHED_RR)) {
        for (;;) {
        }
    }
    if (reap() != SIGKILL) {
        fail("a real-time thread with equal limits was not ended by SIGKILL");
    }
    if (seen->signals != 0) {
        fail("a real-time thread with equal limits got SIGXCPU");
    }
    report_held();
}

/** A sleep clears the count: 30 turns of 20 ms under a limit of 200 ms. */
static void run_sleep(void)
{
    const long nap[2] = {0, 1000000L};
    int i;

    if (spinner(200000, 200000, SCHED_RR)) {
        for (i = 0; i < 30; i++) {
            spin(20000);
            /* interval: the sleep tested, a millisecond after each turn */
            syscall2(SYS_NANOSLEEP, (long)nap, 0);
        }
        seen->ran = clock_us(CLOCK_THREAD_CPUTIME_ID);
        sys_exit(limit_is(200000, 200000) ? 0 : 3);
    }
    if (reap() != 0 || seen->signals != 0) {
        fail("a real-time thread that sleeps after each 20 ms did not outlive a limit of 200 ms");
    }
    if (seen->ran < 600000ul) {
        fail("the thread that sleeps did not run for 600 ms");
    }
    report_held();
}

/** An ordinary thread runs past the limits untouched. */
static void run_ordinary(void)
{
    if (spinner(100000, 100000, SCHED_OTHER)) {
        spin(400000);
        seen->ran = clock_us(CLOCK_THREAD_CPUTIME_ID);
        sys_exit(limit_is(100000, 100000) ? 0 : 3);
    }
    if (reap() != 0 || seen->signals != 0) {
        fail("an ordinary thread did not outlive RLIMIT_RTTIME, or its limits changed");
    }
    if (seen->ran < 400000ul) {
        fail("the ordinary thread did not run for 400 ms");
    }
    report_held();
}

void probe_main(unsigned long *sp);

PROBE_SP_ENTRY;

/** The probe: the checks in order. */
void probe_main(unsigned long *sp)
{
    unsigned int i;
    long map;

    probe_args((int)sp[0], (char **)(sp + 1));
    report_begin(report_case((char **)(sp + 1) + sp[0] + 1, "guest.default.rttimeprobe"));
    for (i = 0; i < sizeof(assertion_id) / sizeof(assertion_id[0]); i++) {
        report_plan(assertion_id[i]);
    }
    if (syscall0(SYS_GETUID) != 0) {
        fail("the probe needs root");
    }
    map = probe_mmap(0, 4096, 3, 0x21, -1, 0);
    if (sys_failed(map)) {
        fail("mmap of the page the children write");
    }
    seen = (struct seen *)map;
    run_limit();
    run_inherit();
    run_signals();
    run_kill();
    run_sleep();
    run_ordinary();
    report_end();
    say("RTTIMEPROBE OK\n");
    sys_exit(0);
}
