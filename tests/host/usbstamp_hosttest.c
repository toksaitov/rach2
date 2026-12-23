/**
 * Drive the production USB recorder and scheduler with explicit event order.
 *
 * host-deps: tests/host/compat/rcu_none.c rach2/sys/lib/rbtree.c
 * host-deps: rach2/sys/proc/fair.c rach2/sys/proc/fair_group.c
 * host-deps: rach2/sys/proc/pelt.c rach2/sys/proc/balance.c
 * host-deps: rach2/sys/proc/autogroup.c tests/host/compat/kheap_host.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: rach2/sys/proc/proc_hooks.c tests/host/compat/psi_none.c
 * host-deps: tests/host/compat/tasklist_none.c
 *
 * The clock, interrupt mask and CPU switch are substituted. An optional
 * argument emits one record for the USB suite's own AWK checker.
 */
#include <stdarg.h>
#include "compat/waketime_none.h"

#include "usb/stamp.c"
#include "proc/sched.c"

extern int printf(const char *format, ...);
#ifndef _WIN32
extern int dprintf(int fd, const char *format, ...);
#else
extern int _write(int fd, const void *bytes, unsigned size);
#endif
extern int vsnprintf(char *out, size_t size, const char *format, va_list args);
extern int strcmp(const char *a, const char *b);
extern char *strstr(const char *text, const char *part);

process_t *proc_list;
struct percpu cpu_table[NR_CPUS];
process_t *proc_idle;
volatile uint64_t kernel_ticks;

/** A spin's pause, which the host does not need. */
void arch_relax(void)
{}
/* pid 10, running, and pid 11, the console reader. */
static process_t processes[2];
/* The time `timer_now_us` returns, in microseconds; the modelled EFLAGS, with
 * 0x200 (IF) set while interrupts are enabled. */
static uint32_t clock_us, irq_flags;
/* The records `klog` has taken since `begin`, and the text of the last. */
static unsigned records;
static char record[512];
static int failures;

/** Preserve the diagnostic stream with the native CRT on each host. */
static void failed_check(const char *detail)
{
#ifdef _WIN32
    static const char prefix[] = "usbstamp-test: failed: ";
    unsigned size = 0;
    while (detail[size])
        size++;
    _write(2, prefix, sizeof(prefix) - 1);
    _write(2, detail, size);
    _write(2, "\n", 1);
#else
    dprintf(2, "usbstamp-test: failed: %s\n", detail);
#endif
}

#define CHECK(condition, detail)  \
    do {                          \
        if (!(condition)) {       \
            failed_check(detail); \
            failures++;           \
        }                         \
    } while (0)

/** Substitute an explicit clock; the test does not wait. */
uint32_t timer_now_us(void)
{
    return clock_us;
}

/** Read the explicit clock as the monotonic clock, for the run queue's
 * waits, which no row judges. */
void rtc_monotonic(int64_t *sec, int64_t *ns)
{
    *sec = clock_us / 1000000u;
    *ns = (int64_t)(clock_us % 1000000u) * 1000;
}

/** The explicit clock in nanoseconds, from which the scheduler accounts
 * a processor's time. */
int64_t rtc_monotonic_ns(void)
{
    return (int64_t)clock_us * 1000;
}

/** No hypervisor takes time from this model. */
uint64_t arch_steal_ns(void)
{
    return 0;
}

/** Divide with the host's 64-bit division, which the kernel lacks. */
uint64_t tick_div(uint64_t n, uint32_t d, uint32_t *rem)
{
    if (rem) {
        *rem = (uint32_t)(n % d);
    }
    return n / d;
}

/** Divide with the host's 64-bit division, for any divisor. */
uint64_t tick_div64(uint64_t n, uint64_t d, uint64_t *rem)
{
    if (rem) {
        *rem = n % d;
    }
    return n / d;
}

/** Tick accounting's held ticks are checked by sched_hosttest; no counter
 * reading is timed here. */
int64_t timer_cycles_when(uint64_t cycles, uint64_t at, int64_t now)
{
    (void)cycles;
    (void)at;
    (void)now;
    return 0;
}

/** No thread of these rows ends. */
void proc_ref_put(process_t *p)
{
    (void)p;
}

/** Timer list membership is checked by process_timer_hosttest. */
void proc_timer_update(process_t *p)
{
    (void)p;
}

/** No process here arms a timer of processor time. */
void proc_tick_signal(process_t *p, int signo)
{
    (void)p;
    (void)signo;
}

/** Model interrupt masking around the diagnostic snapshot. */
uint32_t kirq_save(void)
{
    uint32_t flags = irq_flags;

    irq_flags = 0;
    return flags;
}

/** Restore the mask that `kirq_save` returned. */
void kirq_restore(uint32_t flags)
{
    irq_flags = flags;
}

/** Whether the model's interrupt flag is set. */
int kirq_enabled(void)
{
    return irq_flags != 0;
}

/** Nothing runs in an interrupt here. */
int in_interrupt(void)
{
    return 0;
}

/** Return at once: no row waits for an interrupt. */
void arch_idle_masked(void)
{}

/** Nothing: the host model has no lockup detector. */
void watchdog_sched(void)
{}

/** Never inside klog here: no row logs from a thread a tick switches. */
int klog_inside(void)
{
    return 0;
}

/** 0: the model's counter is not measured, so an idle wait does not poll. */
uint32_t timer_calibrate(void)
{
    return 0;
}

/** 0: the model's idle waits do not poll, the other reason they do not. */
int arch_idle_poll(void)
{
    return 0;
}

/** Nothing: the model has no tick to stop. */
void timer_idle_exit(void)
{}

/** The recorder's model retains its periodic timer. */
int timer_idle_enter(void)
{
    return 0;
}

/** No devices are serviced by the recorder's model. */
void timer_idle_work(void)
{}

/** No published device service target waits in this model. */
void timer_service_ipi(void)
{}

/** The recorder programs no event hardware. */
void timer_wake_at(int64_t ns)
{
    (void)ns;
}

/** Nor any for a slice's end. */
void timer_slice_at(int64_t ns)
{
    (void)ns;
}

/** This model has no event between periodic ticks. */
int timer_wakes_between(void)
{
    return 0;
}

/** The recorder has no deferred timer hardware change. */
int timer_idle_pending(void)
{
    return 0;
}

/** The recorder keeps its periodic timer without a hardware write. */
void timer_idle_retain(void)
{}

/** The model counts one four-millisecond scheduler tick. */
uint32_t timer_tick_period(void)
{
    return 1;
}

/** The periodic model keeps no one-shot tick expiry. */
int64_t timer_tick_due(void)
{
    return 0;
}

/** No processor of this model has hypervisor steal time. */
uint64_t arch_cpu_steal_ns(int cpu)
{
    (void)cpu;
    return 0;
}

/** 0: no interrupt waits; only an idle wait's poll asks, which none
 * runs. */
int arch_irq_waiting(void)
{
    return 0;
}

/** 0: no row reads the cycle counter but an idle wait's poll, which none
 * runs. */
uint64_t arch_cycles(void)
{
    return 0;
}

/** Format the record into `record` as the suite receives it, and count it. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    va_list args;

    (void)level;
    CHECK(strcmp(subsystem, "usb") == 0, "record subsystem");
    va_start(args, format);
    vsnprintf(record, sizeof(record), format, args);
    va_end(args);
    records++;
}

/** Mask interrupts: with one processor the run queues' lock is the mask. */
uint32_t spin_lock_irqsave(struct spinlock *lock)
{
    (void)lock;
    return kirq_save();
}

/** Restore the mask that `spin_lock_irqsave` returned. */
void spin_unlock_irqrestore(struct spinlock *lock, uint32_t flags)
{
    (void)lock;
    kirq_restore(flags);
}

/** Do nothing: one processor takes no lock. */
void spin_lock(struct spinlock *lock)
{
    (void)lock;
}

/** Do nothing, as `spin_lock` does. */
void spin_unlock(struct spinlock *lock)
{
    (void)lock;
}

/** Return depth 0: the model has no big kernel lock to let go. */
int bkl_drop(void)
{
    return 0;
}

/** Do nothing: no big kernel lock was let go. */
void bkl_take(int depth)
{
    (void)depth;
}

/** No other processor holds the model's big lock. */
int bkl_try_enter(void)
{
    return 1;
}

/** The model keeps no big-lock state. */
void bkl_exit(void)
{}

/** Nothing: there is no big lock. */
void bkl_yield(void)
{}

/** 1: there is no big lock to hold up a lock's holder. */
int bkl_spin_ok(int cpu)
{
    (void)cpu;
    return 1;
}

/** 0: no hypervisor takes a processor away. */
int arch_cpu_preempted(int cpu)
{
    (void)cpu;
    return 0;
}

/** Do nothing: there is no other processor to wake. */
void smp_kick(int cpu)
{
    (void)cpu;
}

/** Do nothing, as `smp_kick`. */
void smp_kick_many(uint64_t cpus)
{
    (void)cpus;
}

/** Do nothing: the idle task's loop does not run here. */
void arch_irq_disable(void)
{}

/** Do nothing: no idle wait runs here, nor opens its interrupt window. */
void arch_irq_enable(void)
{}

/** Do nothing: no process here arms a timer of processor time. */
void signal_post(process_t *target, int signo)
{
    (void)target;
    (void)signo;
}

/** Return 1: no suspend to idle holds the processes here. */
int suspend_lets_run(const struct process *p)
{
    (void)p;
    return 1;
}

/** Do nothing: no process here has a POSIX timer on processor time. */
void ptimer_cpu_tick(struct process *p, int user)
{
    (void)p;
    (void)user;
}

/** No floating-point instruction is needed by the host switch model. */
void fpu_save(void *area)
{
    (void)area;
}

/** No floating-point instruction is needed by the host switch model. */
void fpu_restore(const void *area)
{
    (void)area;
}

/** No rseq area is registered in the host switch model. */
void rseq_preempt(process_t *p)
{
    (void)p;
}

/** No rseq area is registered in the host switch model. */
void rseq_migrate(process_t *p)
{
    (void)p;
}

/** The recorder's model never waits for a remote affinity change. */
void wait_queue_init(wait_queue_t *wq)
{
    (void)wq;
}

/** No remote affinity waiter is present in the recorder's model. */
void wq_wake_all(wait_queue_t *wq)
{
    (void)wq;
}

/** Refuse an unexpected remote affinity wait in this single-CPU model. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    CHECK(cond(arg), "unexpected remote affinity wait");
    return 0;
}

/** No process registers for the sync-core barrier in the host model. */
void membarrier_switch(const struct process *p)
{
    (void)p;
}

/** No debug register is set in the host switch model. */
void arch_debug_switch(const struct process *next)
{
    (void)next;
}

/**
 * Check that the dispatch is atomic: interrupts are masked and `current_proc`
 * is already `next`. The host stays on its own stack and returns.
 */
void switch_context(process_t *old, process_t *next)
{
    (void)old;
    CHECK(!irq_flags && current_proc == next, "dispatch is atomic");
}

/** Return 0: these rows have no loopback packets. */
int ip_loop_pending(void)
{
    return 0;
}

/** Do nothing: these rows have no loopback packets. */
int ip_loop_drain_from(int from)
{
    (void)from;
    return 0;
}

/**
 * Arm one blocked reader, pid 11, beside one running process, pid 10, and
 * deliver one keystroke to it at 32000 us: a pump that entered at 1000 us and
 * drained at 31000 us, run by an interrupt when `msi` is nonzero. The reader
 * is woken but not yet dispatched, and no record has been taken.
 */
static void begin(int msi)
{
    unsigned i;
    unsigned char *bytes = (unsigned char *)processes;

    for (i = 0; i < sizeof(processes); i++) {
        bytes[i] = 0;
    }
    processes[0].pid = 10;
    processes[0].state = PROC_RUNNING;
    processes[0].next = &processes[1];
    processes[1].pid = 11;
    processes[1].state = PROC_BLOCKED;
    processes[1].prev = &processes[0];
    processes[0].affinity = processes[1].affinity = ~(uint64_t)0;
    cpu_table[0].online = 1;
    current_proc = proc_list = processes;
    init_sched();
    sched_enable();
    usb_stamp_init(1);
    usb_stamp_wait(11);
    usb_stamp_pump(1000, 31000, msi, 1);
    clock_us = 32000;
    usb_stamp_wake();
    sched_make_ready(&processes[1]);
    processes[1].woken = 1;
    records = 0;
    record[0] = '\0';
}

/**
 * Dispatch the reader through the scheduler unless it already runs, add a
 * pump and 65536 bytes of work after the dispatch, and read at 112000 us
 * with interrupts enabled; the read must leave them enabled.
 */
static void finish(void)
{
    if (current_proc->pid != 11) {
        schedule();
    }
    usb_stamp_pump(40000, 41000, 0, 0);
    usb_stamp_work(65536);
    clock_us = 112000;
    irq_flags = 0x200;
    usb_stamp_read();
    CHECK(irq_flags == 0x200, "read restores interrupts");
}

/** One processor: nothing to answer. */
void smp_service(void)
{}

/** One processor. */
int smp_cpu_count(void)
{
    return 1;
}

/** The signal state's lock, under which autogroup.c moves a thread; one
 * thread runs here. */
uint32_t signal_state_lock(void)
{
    return 0;
}

/** As `signal_state_lock`. */
void signal_state_unlock(uint32_t flags)
{
    (void)flags;
}

/** Privileged: no row here sets an autogroup's nice value. */
int cred_privileged(void)
{
    return 1;
}

/** Any nice value is allowed, as `cred_privileged` says. */
int proc_nice_allowed(const process_t *p, int32_t nice)
{
    (void)p;
    (void)nice;
    return 1;
}

/** Neither modelled process is a kernel thread. */
int proc_is_kthread(const process_t *p)
{
    (void)p;
    return 0;
}

/** No row lists a thread for a later wake. */
uintptr_t arch_atomic_cmpxchg_ptr(volatile uintptr_t *p, uintptr_t old, uintptr_t value)
{
    (void)p;
    (void)value;
    CHECK(0, "no list of wakes is made");
    return old;
}

/** So none is held by such a list. */
void proc_ref_get(process_t *p)
{
    (void)p;
    CHECK(0, "no list of wakes is made");
}

/** Store `value` at `p` and return what was there: one thread. */
unsigned int arch_atomic_xchg(volatile unsigned int *p, unsigned int value)
{
    unsigned int old = *p;

    *p = value;
    return old;
}

/** Nothing: there is no big lock. */
void bkl_take_as(int depth, int key)
{
    (void)depth;
    (void)key;
}

/** No thread is counted alone in `bkl/calls` here: nothing to note. */
void bkl_note_switch(const struct process *old, const struct process *next, int yielded)
{
    (void)old;
    (void)next;
    (void)yielded;
}

/** The scheduler trace is off in this fixture. */
void bkl_trace_sched(unsigned int kind, uint32_t tid, uint32_t prev)
{
    (void)kind;
    (void)tid;
    (void)prev;
}

/** Set `*done` and wake `wq`'s sleepers, as the kernel's does under the
 * queues' lock. */
void wq_complete(wait_queue_t *wq, volatile int *done)
{
    *done = 1;
    wq_wake_all(wq);
}

/**
 * With no argument, run every row and print the result. With a mode (spin,
 * timer, random, pump, work or undispatched), run that one case and print
 * its record for `tests/system/checkers/usblatency.awk`, the checker of the
 * guest rows; the exit status is 1 when a row of the case failed.
 */
int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "spin";
    int random = strcmp(mode, "random") == 0;

    begin(strcmp(mode, "timer") != 0);
    if (random) {
        usb_stamp_pump(40000, 41000, 0, 0);
        usb_stamp_work(4096);
        current_proc->in_syscall = 1;
        sched_preempt();
        sched_service_point();
    } else if (strcmp(mode, "pump") == 0) {
        usb_stamp_pump(40000, 41000, 0, 0);
    } else if (strcmp(mode, "work") == 0) {
        usb_stamp_work(4352);
    }
    if (strcmp(mode, "undispatched") == 0) {
        clock_us = 112000;
        usb_stamp_read();
    } else {
        finish();
    }
    CHECK(records == 1, "slow read remains recorded");
    if (argc > 1) {
        printf("usb: %s\n", record);
        return failures != 0;
    }
    CHECK(strstr(record, "entry -30000, wake 1000, read 81000") != 0, "diagnostic times");
    CHECK(strstr(record, "tracked 1, dispatch 1, pumps 0, work 0") != 0, "dispatch freezes counts");
    usb_stamp_read();
    CHECK(records == 1, "read consumes the record");
    begin(1);
    usb_stamp_dispatch(12);
    usb_stamp_work(256);
    CHECK(!stamp.dispatched && stamp.work == 256, "another process cannot freeze counts");
    usb_stamp_work(0xffffffffu);
    CHECK(stamp.work == 0xffffffffu, "work count saturates");
    usb_stamp_init(0);
    usb_stamp_pump(1, 2, 1, 1);
    usb_stamp_wake();
    usb_stamp_read();
    CHECK(records == 0, "disabled recorder is silent");
    begin(1);
    usb_stamp_pump(1, 2, 0, 0);
    usb_stamp_wake();
    usb_stamp_read();
    CHECK(records == 0, "a pump without an event invalidates the record");
    begin(1);
    schedule();
    usb_stamp_pump(50000, 51000, 0, 1);
    clock_us = 52000;
    usb_stamp_wake();
    clock_us = 112000;
    irq_flags = 0x200;
    usb_stamp_read();
    CHECK(records == 1 && strstr(record, "msi 1, entry -30000, wake 1000, read 81000") != 0 &&
              strstr(record, "tracked 1, dispatch 1") != 0,
          "a code after the dispatch leaves the keystroke's record");
    if (!failures) {
        printf("usbstamp-test: result: pass\n");
    }
    return failures != 0;
}
