/*
 * The scheduler: each processor's run queue and its selection, the idle
 * wait, and the timer's accounting of busy and idle ticks and of the load.
 */
#ifndef _SCHED_H_
#define _SCHED_H_

#include "process.h"
#include "../arch/arch.h"

/* The scheduling policies, Linux's numbers. FIFO and RR run by their
 * real-time priority, above every other thread; OTHER, BATCH and IDLE take
 * their turns among the ordinary threads, and so does DEADLINE, which has
 * no class of its own (syscall_proc.c). EXT is defined so that a call about
 * it answers as a Linux without sched_ext does. */
#define SCHED_OTHER    0
#define SCHED_FIFO     1
#define SCHED_RR       2
#define SCHED_BATCH    3
#define SCHED_IDLE     5
#define SCHED_DEADLINE 6
#define SCHED_EXT      7

/** Effective real-time priority, including a PI futex's donation. */
static __inline__ unsigned int sched_priority(const process_t *p)
{
    return p->pi_priority > p->rt_priority ? p->pi_priority : p->rt_priority;
}

/** Refresh a ready entry after its priority changes, and ask the thread
 * that should give way to switch: the current thread of a queued one's
 * processor when the queued one now outranks it, or a running one when a
 * queued thread now outranks it. */
void sched_priority_changed(process_t *p);

/**
 * Give `p` the policy `policy`, the real-time priority `rt_priority`, the
 * inherited priority `pi_priority` and the nice value `nice`, and move it
 * between the classes' queues as `sched_priority_changed` does, all under
 * the thread's lock and the run queues' (`sched_thread_lock`), as Linux
 * changes a task's policy and priority under its `pi_lock` and its run
 * queue's lock (__sched_setscheduler, set_user_nice and
 * rt_mutex_setprio, kernel/sched/syscalls.c and core.c): a selection on
 * another processor, which takes the queues', never finds a thread whose
 * class has changed while it is still on the other class's queue. A
 * thread on a fair queue that enters or leaves SCHED_IDLE leaves the queue
 * under its old policy and comes back under its new one, so that the
 * queues' counts of SCHED_IDLE threads stay right. Every change of these
 * four fields of a thread the scheduler may see is made so: by this call,
 * which is given all four, or by `sched_set_nice`, `sched_set_inherited` and
 * `sched_change`, which take what they keep from the thread in the same hold.
 */
void sched_set_priority(process_t *p, int policy, unsigned int rt_priority,
                        unsigned int pi_priority, int32_t nice);

/** Give `p` the nice value `nice`, as `sched_set_priority` does. */
void sched_set_nice(process_t *p, int32_t nice);

/** Give `p` the inherited priority `prio`, as `sched_set_priority` does, but
 * with the thread's own lock, `pi_lock`, held by the caller and interrupts off.
 * One it has already changes nothing, and the thread keeps its place on its
 * queue, as Linux's rt_mutex_setprio leaves it. */
void sched_set_inherited(process_t *p, unsigned int prio);

/* What a scheduling call stores in a thread (`sched_change`). */
struct sched_change {
    int policy;           /* SCHED_, one that runs here */
    int from;             /* the policy the call's checks read, -1 for any */
    int reset;            /* SCHED_RESET_ON_FORK */
    int keep;             /* the parameters stay, only `reset` is stored */
    uint32_t rt_priority; /* of SCHED_FIFO and SCHED_RR, else 0 */
    int32_t nice;         /* an ordinary policy's, with its slice */
    uint32_t slice;       /* nanoseconds, 0 for the default */
};

/**
 * Store `to` in `p` in one hold of the thread's lock and the run queues', as
 * Linux's __sched_setscheduler does: the flag, and unless they are kept the
 * policy, its parameters and the timer slack, none under a real-time policy
 * and the default again on a return from one (__setscheduler_params). The
 * thread moves to the queue of its new class as with `sched_set_priority`.
 * Returns 0, with nothing stored, when the thread no longer has the policy
 * `from`, for which the caller judges again as Linux's goes back to
 * `recheck`, and 1 otherwise. Takes no other lock.
 */
int sched_change(process_t *p, const struct sched_change *to);

/** Initialize empty ready lists before any process is made ready, with the
 * scheduler off and the next selection allowed to prefer a woken process,
 * and mark the boot's current process, process 0, as on its processor. */
void init_sched(void);

/** Turn the scheduler on or off; while it is off, schedule() returns at
 * once, so nothing switches processes. Turning it on kicks every other
 * started processor, so that one idle meanwhile selects again. */
void sched_enable(void);
void sched_disable(void);

/** Nonzero while the scheduler is on. */
int sched_is_enabled(void);

/**
 * Switch to the highest-priority eligible real-time thread, or, ahead of it
 * while the fair server's turn lasts and without one, the ordinary thread
 * EEVDF picks on this processor's fair queue (fair.h). With no candidate,
 * it continues the current process if that can run; otherwise it pulls an
 * ordinary thread from a busier processor or switches to its idle task.
 *
 * The current process leaves when it is not RUNNING; when its affinity no
 * longer has this processor, made ready on a processor it has; and when a
 * suspend to idle holds it, made ready where it is. Returns at once while
 * the scheduler is off or there is no current process, and, before the
 * idle tasks exist, when nothing else may run. After a switch the call
 * returns in the calling process once a later switch comes back to it,
 * with its interrupt flag as it was. The caller holds the big lock, which
 * stays held across the switch.
 */
void schedule(void);

/**
 * Make `p`, a new thread, ready to run: an ordinary thread on the
 * fair queue of the processor Linux's select_task_rq_fair gives it
 * (`fair_select_cpu`), a new one placed as wake_up_new_task places it, a
 * real-time one on the list of the processor it last ran on, or of one its
 * affinity has. A process still current on its processor, woken before its
 * switch away, stays there, and one whose dequeue EEVDF delayed is
 * requeued where it is. A real-time `p` that does not outrank the
 * real-time thread running there, or that thread may run nowhere else, goes
 * instead to the processor it may run on whose highest real-time priority,
 * of its current thread and its queue, is lowest, when it outranks every
 * thread there. Its processor is kicked so that it selects now rather than
 * at its tick when it is idle, halted in place with `p` current, or runs a
 * thread `p` outranks, or runs an ordinary thread that EEVDF would preempt
 * for ordinary `p` (`fair_wake_preempt`). The thread there has its
 * `need_resched` set, once, so that the interrupt switches it in user mode
 * and a call on that processor switches at its exit; a kernel thread is
 * sent no kick and
 * switches at its next sleep or service point. An idle target records its
 * reschedule request for the idle loop, which checks it before halting.
 * The state is not tested. A thread that has run, blocked or stopped,
 * which several may race for, is made ready the same way by
 * `sched_wake_blocked`, `sched_wake_stopped`, `sched_wake_signal` or
 * `sched_wake_due`, which test the state under the thread's lock, so that
 * one of them makes it ready: two that queued it, the second when it was
 * ready already, could leave it on one processor's queue and counted on
 * another's.
 */
void sched_make_ready(process_t *p);

/**
 * Turn interrupts off and take the lock of `p` and then the run queues', for
 * a change of what a wake or a selection reads of a thread: its policy, its
 * priorities, its affinity, its groups. What changes under both locks is
 * still under either, as Linux's task_rq_lock has it
 * (kernel/sched/core.c:578-592 and 744 of 6.18.67). The caller holds no
 * thread's lock. Returns the flags `sched_thread_unlock` restores.
 */
uint32_t sched_thread_lock(process_t *p);

/** Let the two locks of `sched_thread_lock` go and restore the interrupt
 * flag `flags`. */
void sched_thread_unlock(process_t *p, uint32_t flags);

/** Whether the current thread's yield would select it again, read without
 * the run queues' lock, so that sched_yield returns at once. Any context
 * with a current thread; the answer may be stale by the return. */
int sched_yield_alone(void);

/**
 * Make `p` ready as `sched_make_ready` does, and mark it woken, if it is
 * blocked; a thread in any other state is left as it is. This is a wait
 * queue's wake, and a child's exit's wake of its parent. The state is
 * tested under the thread's own lock, as Linux's `try_to_wake_up` tests it
 * under the task's `pi_lock` (kernel/sched/core.c:4191-4193), so that of two
 * wakers on two queues of one poller, or a queue's and a signal's or a
 * deadline's, one makes it ready; a wake that finds the thread not blocked
 * takes no lock of the run queues. Returns the processor to interrupt, which
 * the caller passes to `smp_kick`, or to `sched_kick_cpus` in a set, once it
 * has let its own spinlocks go, or -1 when none needs it. The caller holds
 * no spinlock that comes after the threads' own. Interrupts may be on or
 * off.
 */
int sched_wake_blocked(process_t *p);

/**
 * Make `p` ready as `sched_make_ready` does if it is stopped, testing the
 * state under the thread's own lock, as Linux's `signal_wake_up_state` wakes
 * a TASK_WAKEKILL sleeper through `try_to_wake_up`'s test: a SIGKILL posted
 * without the big lock may end a stop at the same moment as a holder of it,
 * a SIGCONT, an attach or a tracer's request, and one of them makes the
 * thread ready. A thread in any other state is left as it is. Interrupts may
 * be on or off; the caller holds no spinlock that comes after the threads'
 * own.
 */
void sched_wake_stopped(process_t *p);

/** Turn interrupts off and take the run queues' lock, for a caller that
 * reads the queues or changes a setting that they use. A record on a queue
 * is not freed meanwhile: `free_process` takes the lock before it frees.
 * Returns the flags `sched_lock_give` restores. */
uint32_t sched_lock_take(void);

/** Let the run queues' lock go and restore the interrupt flag `flags`. */
void sched_lock_give(uint32_t flags);

/**
 * Make `p` ready, clearing its deadline, if it is blocked, as a signal or
 * `PTRACE_INTERRUPT` wakes it, or interrupt the processor it runs on, so
 * that its return to user mode takes the work the caller marked: Linux's
 * `signal_wake_up_state` wakes through `try_to_wake_up`'s test and kicks
 * a thread that was not asleep (`kick_process`, kernel/signal.c:759-773,
 * kernel/sched/core.c). Without the kick a thread running user code on
 * another processor took the signal only at its next entry to the kernel,
 * and a call it made then, such as a read of a pipe, ended with EINTR. The
 * test and the clearing are under the thread's own lock, as
 * `sched_wake_blocked`'s; a wait that goes on arms its own deadline again.
 * A thread found not blocked is looked for on its processor under no lock of
 * the queues, as kick_process looks for it: one that is switched to
 * meanwhile reads the work itself before it returns to user mode.
 * The thread is marked woken, as `sched_wake_blocked` marks it, so that the
 * current thread's slice gives way to it (`sched_tick`). The interrupt is
 * sent before this returns, so the caller holds no spinlock. Interrupts
 * may be on or off.
 */
void sched_wake_signal(process_t *p);

/**
 * Make `p` ready, recording its expiry (`waketime_expire`) and clearing its
 * deadline, if it is blocked with a deadline at or before the tick `now`,
 * as Linux's `hrtimer_wakeup` wakes a sleeper through `wake_up_process`
 * (kernel/time/hrtimer.c:1981-1992). The test is under the thread's own lock,
 * as `sched_wake_blocked`'s, and the thread is marked woken as there. The
 * interrupt is sent before this returns, so the caller holds no spinlock.
 */
void sched_wake_due(process_t *p, uint64_t now);

/** `sched_wake_due` for a caller that holds the lock of `p` (`pi_lock`), as
 * the thread's timer does (`sleep_wake`, process.c): the processor to
 * interrupt, which the caller passes to `sched_kick_cpus` once it has let the
 * lock go, or -1. */
int sched_wake_due_locked(process_t *p, uint64_t now);

/** Make `p` ready, clearing its deadline, and mark it woken, if it is
 * blocked with a deadline, for a timed wait whose end has come by another
 * measure than its tick: its time of the monotonic clock, `late` nanoseconds
 * ago, which is recorded (`waketime_expire_late`), or, with `late` -1, a
 * setting of the real-time clock that its wait must count again from
 * (`rt_steps`). The caller holds the lock of `p` (`pi_lock`) and passes the
 * processor returned, or -1, to `sched_kick_cpus` once it has let it go. */
int sched_wake_time_locked(process_t *p, int64_t late);

/** `smp_kick` each processor whose bit is set in `cpus`: the interrupts a
 * waker's `sched_wake_blocked` calls asked for, sent after its locks. */
void sched_kick_cpus(uint64_t cpus);

/* Threads to wake once a lock is let go, first come first, each held by a
 * reference and linked by its `wake_next`, as Linux's struct wake_q_head
 * (include/linux/sched/wake_q.h). A zeroed one is empty. */
struct wake_list {
    process_t *first, *last;
};

/* The end of a list of wakes in `wake_next`, which tells its last thread from
 * one that is on no list. */
#define WAKE_LIST_END ((process_t *)1)

/**
 * Put the blocked thread `p` at the end of `l`, with a reference to it, once
 * the caller has changed what `p` waits for: the wake, whenever
 * `sched_wake_list` makes it, then finds the change made. A thread on another
 * waker's list stays there alone, and that waker's wake, which is still to
 * come, serves for both, as in Linux's wake_q_add. The caller keeps `p` until
 * this returns and guards `l`. Interrupts may be on or off.
 */
void sched_wake_list_add(struct wake_list *l, process_t *p);

/**
 * Wake every thread of `l` as `sched_wake_blocked` does, the interrupts sent
 * after each few wakes, and drop the references, as Linux's wake_up_q. A thread
 * may meanwhile have left the wait it was listed in, and even sleep in
 * another one, whose loop tests its condition again and sleeps on. The
 * caller holds no spinlock and leaves the interrupts on where it can, since
 * the list has no bound.
 */
void sched_wake_list(const struct wake_list *l);

/**
 * Bind `p` to the processors of `mask`, of which one is started at least,
 * as sched_setaffinity(2) asks. A ready process on the queue of a processor
 * outside the set moves to one inside it. A running process leaves before
 * this returns: the caller switches now, and a remote process is asked to
 * switch and waited for without signals ending the wait. A newer mask
 * permitting its current processor also ends the wait. The big lock is
 * held on entry and return; the call may sleep and the target may end
 * meanwhile, so its caller must not use `p` afterwards without a new lookup.
 */
void sched_set_affinity(process_t *p, uint64_t mask);

/**
 * The body of each processor's idle task, which does not return: switch to
 * whatever its queues have to run, or a busier processor's fair queue
 * gives, and with nothing, wait for an interrupt with the big lock let go
 * (`idle_wait_irq_off`), which stops the tick until the next event.
 * Entered holding no big lock, which the idle task never holds but to drain
 * the loopback backlog.
 */
void sched_idle_loop(void);

/**
 * Mark this processor's idle task awake when an interrupt ends its halt:
 * from then until it switches to a thread or halts again it runs with
 * interrupts off, and a wake needs no interrupt to reach it, since its
 * selection comes next. A kick then turns `idle_poll` to CPU_POLL_KICKED
 * and sends none (`smp_kick`), as Linux's idle task keeps its polling bit
 * set outside the halt itself while it is current (kernel/sched/idle.c:257,
 * 282-290). The switch to a thread clears the mark under the run queues'
 * lock, and the next halt clears it first and, when a kick came, lets a
 * pending interrupt in and does not halt (`idle_halt`). From the interrupt
 * that ended the halt, with interrupts off; a thread halted in place is not
 * marked.
 */
void sched_idle_awake(void);

/**
 * The tail of a switch, run by the incoming thread on its own stack with
 * interrupts off: where `schedule` returns past `switch_context`, at a
 * forked child's first return (`ret_from_fork`, isr_handler.s) and at a
 * kernel thread's first entry (`setup_process_stack`). It clears the
 * outgoing thread's `on_cpu`, drops the processor's reference to one that
 * has ended (`proc_task_dead`), and takes the big lock at the incoming
 * thread's own depth.
 */
void schedule_tail(void);

/** Leave the processor for good at the end of the current thread, which
 * `proc_exit_cleanup` has ended: the next thread's tail drops the reference
 * that the call took (`schedule_tail`), as after Linux's do_task_dead. */
void __attribute__((noreturn)) proc_task_dead(void);

/** A full memory barrier: no load or store of this processor moves across
 * it, as Linux's smp_mb. A waker that stores its condition and then reads a
 * sleeper's state passes one between, as a sleeper does between its state
 * and its test (`sched_set_current_state`). */
static __inline__ void sched_mb(void)
{
    volatile unsigned int fence = 0;

    (void)arch_atomic_xchg(&fence, 0u);
}

/**
 * Set the current thread's state to `state`, PROC_BLOCKED before a sleep,
 * with a full barrier after the store, as Linux's
 * set_current_state (include/linux/sched.h:190-195). A sleep sets it, and
 * files itself on its queue, before it tests its condition: a waker that
 * changes the condition after the test finds the thread blocked and makes
 * it ready, and `schedule` then keeps it running.
 */
static __inline__ void sched_set_current_state(proc_state_t state)
{
    current_proc->state = state;
    sched_mb();
}

/**
 * Set the current thread's state to `state`, PROC_STOPPED or PROC_ZOMBIE,
 * under the thread's own lock, with a full barrier after, as Linux's
 * set_special_state (include/linux/sched.h:252-267 of 6.18.67). A thread may
 * leave its wait by itself while a waker that found it blocked is still to
 * make it ready. A sleep that is made ready so tests its condition again,
 * but a tracer that has been told of a stop must find the thread stopped,
 * and nothing marks an ended thread ended a second time. The waker holds the
 * lock until it is done, so it never stores over these states. The caller
 * holds no spinlock that comes after the threads' own.
 */
void sched_set_special_state(proc_state_t state);

/** Wait until thread `p` is on no processor: the switch away from it has
 * saved its registers, so they may be read or another processor may run it.
 * Returns at once for a thread that is not running. */
void sched_wait_off_cpu(const process_t *p);

/**
 * From an interrupt handler: switch this processor now, unless it runs its
 * idle task, which selects once the handler returns, a process inside a
 * system call or a fault, which is asked to switch at the call's exit or
 * the fault's end (`sched_take_preempt`), a kernel thread
 * (`no_tick_switch`), which is asked to switch at its next sleep or
 * service point, or a thread inside klog.
 */
void sched_preempt(void);

/** From the end of the periodic tick's handler alone, with interrupts off:
 * count the tick against the current thread's slice and ask for a switch
 * (`need_resched`), which `sched_irq_exit` takes, when the slice has run
 * out or a queued thread should run first (sched.c). */
void sched_tick(void);

/** From an interrupt, with interrupts off: ask this processor's current
 * thread to switch (`need_resched`), unless it is the idle task, as the
 * soft-lockup timer's queued function asks (watchdog.c). */
void sched_resched_local(void);

/** From the end of a device's interrupt, or of the timer's interrupt
 * between ticks, with interrupts off: switch this processor as
 * `sched_preempt` does when a wake or a priority change asked it to
 * (`need_resched`). */
void sched_irq_exit(void);

/* Linux's RR_TIMESLICE, the default slice of a SCHED_RR thread. */
#define SCHED_RR_TIMESLICE_MS 100

/** /proc/sys/kernel/sched_rr_timeslice_ms: the value read, and a write,
 * of which one at or below 0 restores the default. */
int sched_rr_timeslice_ms(void);
void sched_set_rr_timeslice_ms(int ms);

/** A SCHED_RR thread's slice in nanoseconds, a whole number of ticks. */
uint64_t sched_rr_slice_ns(void);

/** The slice sched_rr_get_interval reports for `p`, in nanoseconds. Takes
 * the run queues' lock. */
uint64_t sched_rr_interval_ns(const process_t *p);

/** The slice sched_getattr reports for the ordinary thread `p`, in
 * nanoseconds: its entity's, as Linux's get_params reads se.slice, which
 * the base slice renews at each deadline and placement unless the thread
 * asked for its own; before the thread has an entity, the slice it asked
 * for or the base slice. The caller holds the run queues' lock. */
uint64_t sched_slice_ns(const process_t *p);

/*
 * What /sys/kernel/debug/sched/debug shows of processor `c`'s run queue, the
 * members of Linux's struct rq it prints (kernel/sched/debug.c:950-990):
 * the threads queued or running there, the idle task left out; the
 * switches; the threads in an uninterruptible sleep that last ran there;
 * the running thread's pid, 0 for the idle task; the monotonic and task
 * clocks at its last update, in ns; the real-time threads queued or
 * running there; and the counts Linux keeps while kernel.sched_schedstats
 * is 1: sched_yield calls, selections, selections of the idle task, and
 * wakes made on the processor, `ttwu_local` those that placed the thread
 * on it.
 */
struct sched_rq_debug {
    unsigned int nr_running;
    uint64_t nr_switches;
    unsigned int nr_uninterruptible;
    int curr_pid;
    uint64_t clock, clock_task;
    unsigned int rt_nr_running;
    unsigned int yld_count, sched_count, sched_goidle, ttwu_count, ttwu_local;
};

/** Fill `out` for processor `c` under the run queues' lock, which the
 * caller holds (`sched_lock_take`). */
void sched_rq_debug(int c, struct sched_rq_debug *out);

/** Count a sched_yield call in the caller's processor's `yld_count`, as
 * Linux's do_sched_yield does, while kernel.sched_schedstats is 1. */
void sched_note_yield(void);

/** /sys/kernel/debug/sched/fair_server/cpuN/runtime and period: processor
 * `c`'s fair server's budget and period in nanoseconds, and a write of
 * both, -EINVAL unless the runtime is at most the period and the period is
 * from 100 us to 2^22 us, -EBUSY for a processor not online or when the
 * servers would take more than the real-time runtime's share of the online
 * processors. */
void sched_fair_server(int c, uint64_t *runtime, uint64_t *period);
int sched_set_fair_server(int c, uint64_t runtime, uint64_t period);

/** /proc/sys/kernel/sched_rt_period_us and sched_rt_runtime_us: the values
 * read, and a write of both, -EINVAL unless the period is at least 1 and
 * the runtime is -1 or between 0 and the period, -EBUSY when the runtime's
 * share of the online processors would be less than the fair servers'.
 * Nothing is throttled by them; the fair server keeps ordinary threads
 * their share. */
void sched_rt_bandwidth(int *period_us, int *runtime_us);
int sched_set_rt_bandwidth(int period_us, int runtime_us);

/** Arm the slice event 0.1 ms after the next moment that changes what this
 * processor should run, the current ordinary thread's deadline or the fair
 * server's turn, in place of the one armed before, or none when there is no
 * such moment, or request selection once it has passed. Interrupts are off;
 * no scheduler lock is held. */
void sched_slice_rearm(void);

/** Take the switch an interrupt asked for (`need_resched`), if one did;
 * `schedule` clears the request at its selection. Called with interrupts
 * off, at a call's exit, a fault's end and from `sched_service_point`. */
void sched_take_preempt(void);

/** Inside a long system call, between two of its pieces, or in a kernel
 * thread, between two completed works, with nothing half done: take the
 * switch the tick asked for without waiting for the call's exit or the
 * thread's sleep. A process is still inside its call when it runs again. */
void sched_service_point(void);

/**
 * Give way inside a long walk, between two bounded batches of its work, as
 * Linux's cond_resched: the service point (`sched_service_point`), which
 * lets a processor that has claimed the big lock have it and takes the
 * switch the tick asked for, when interrupts are on outside an interrupt
 * handler; nothing otherwise, as Linux's __cond_resched tests
 * irqs_disabled (kernel/sched/core.c:7287-7292). Every spinlock is taken
 * with interrupts off (lib/spinlock.h), so interrupts on means no spinlock
 * is held. The caller holds no pointer that another thread could free or
 * change while the big lock is let go.
 */
void sched_give_way(void);

/** Remove `p` from its ready list before it is freed. */
void sched_forget(process_t *p);

/** Make `p` this processor's current process without a switch, as the
 * debug shell's process 0 takes back the processor a program it ran ended
 * on, whichever that is: off any ready list, running, and placed on this
 * processor. */
void sched_adopt(process_t *p);

/** Take `p`, this processor's current process, off the scheduler without a
 * switch, as process 0 gives the processor to the program the debug shell
 * enters: off any ready list, no longer the fair class's current, and not
 * running here: `sched_adopt` undone. */
void sched_disown(process_t *p);

/** With `hold` set, add each queued thread's wait so far to its `run_delay`
 * and count no wait until called with `hold` clear, which starts each
 * queued thread's wait again: a suspend to idle's bounds, as Linux's frozen
 * tasks leave their run queues and their sched_info stops. */
void sched_hold_waits(int hold);

/** Give `child`, a thread fork or clone has just made from `parent` and
 * placed on `child->cpu`, its scheduling group and its fair entity, once
 * the fork can no longer fail and before the child is made ready. The big
 * lock is held; sched_lock is not. */
void sched_fork(process_t *child, process_t *parent);

/** Read selection attempts (index 0) or ready entries examined (1), modulo
 * 2^32. Other indices return zero. The caller holds the big lock. */
uint32_t sched_work_count(unsigned int index);

/*
 * The idle wait, and the two counters it feeds.
 *
 * Each processor's idle task waits here when nothing is ready, and so does a
 * process whose wait polls in place, or that blocked before the idle tasks
 * existed and had nothing to switch to. A tick cannot be classified by
 * looking at `current_proc`, which in the second case names a process that is
 * not running. What says so is a marker set around the halt and sampled by
 * the timer before any wakeup can change state.
 *
 * Every idle wait in the kernel goes through one of these two, and the style
 * check (tests/cases/host/style.sh) fails on a `sti; hlt`, or a call of
 * `arch_idle_masked`, anywhere else: a site added later left unmarked would
 * report its idle time as busy, and nothing would say so.
 * They differ only in the interrupt flag they leave behind, which the callers
 * do not agree on: a wait that must re-check a condition with interrupts off
 * needs the `cli`, and one that returns to ordinary work does not.
 */

/** Wait for an interrupt, with the big lock let go, and return with
 * interrupts off, as `sti; hlt; cli` does. The caller enters with them off,
 * having tested its condition. When the loopback backlog has datagrams, they
 * are delivered instead and the call returns without the wait. */
void idle_wait_irq_off(void);

/** Wait for an interrupt, with the big lock let go, and return with the
 * interrupt flag as it was, which is set for every caller, as `sti; hlt`
 * leaves it. The caller tests its condition again in a loop, since a wake
 * that comes between its test and the halt ends no wait. */
void idle_wait_irq_on(void);

/** Nonzero when every processor online is halted in an idle wait, as each
 * marks itself for the tick (`idle_wait_irq_off`, `idle_wait_irq_on`). Read
 * by the loopback backlog's timer (network/ip/ip.c), with interrupts off. */
int sched_all_idle(void);

/**
 * Pause once while `owner`, the holder of a sleeping lock the running
 * thread waits for, is processor `cpu`'s current thread and runs there: the
 * processor is not halted in an idle wait and the hypervisor has not
 * preempted it (`arch_cpu_preempted`). With `owner` NULL, the lock is
 * passing to a waiter ahead, and only the caller's own state counts.
 * Returns 1 after the pause, and 0 at once, for the caller to sleep
 * instead, when the owner does not run so, when the caller needs a switch,
 * or when its big lock may hold up the owner or another processor
 * (`bkl_spin_ok`). `owner` is compared, never read, so an owner that has
 * since given the lock up and exited does no harm. Interrupts on.
 */
int sched_spin_on(const process_t *owner, int cpu);

/** The processor whose current thread is `owner` and that is not halted in
 * an idle wait, or -1 when none is: where a sleeping lock's holder runs,
 * for a waiter whose note of the holder's processor is stale. `owner` is
 * compared, never read. Interrupts on or off. */
int sched_running_cpu(const process_t *owner);

/** Nonzero when no interrupt switches the running thread off its processor,
 * since it is a kernel thread or inside a system call or a fault
 * (`sched_preempt`): the processor stays its own until it sleeps or reaches
 * a service point, as Linux's preempt_disable keeps it for a spin on a
 * sleeping lock's owner. */
int sched_spin_pinned(void);

/** Ticks that found a processor parked in an idle wait, and those that did
 * not, summed over the processors in 64 bits; each processor's own are in
 * its record (percpu.h). Counted rather than timed: each processor counts
 * every tick of its own clock since it started, a lost one with the next
 * (`sched_account_tick`). */
uint64_t sched_idle_ticks(void);
uint64_t sched_busy_ticks(void);

/** The switches from one thread to another on every processor since boot,
 * the idle task's among them, for /proc/stat's `ctxt`, as Linux sums each
 * run queue's `nr_switches` (`nr_context_switches`, kernel/sched/core.c).
 * Each processor counts its own; a 64-bit count is two loads on the i686,
 * which are read with no lock, as Linux reads them. */
uint64_t sched_switches(void);

/** Processor `c`'s ticks in user mode, busy, idle and stolen by the
 * hypervisor, which are neither busy nor idle, as one reading. Its own tick
 * changes them within its `ticks_seq`, which is odd meanwhile, so a reader
 * on any processor reads them again until the count is even and has not
 * moved: on the i686 a 64-bit count is two loads. */
void sched_cpu_ticks(int c, uint64_t *user, uint64_t *busy, uint64_t *idle, uint64_t *steal);

/** Count the ticks of this processor's clock it has not counted yet as idle,
 * busy or stolen, so that the three add up to the uptime since it started,
 * and charge each busy one to the current process as user time
 * when `user` is set and as system time when it is not, and to its
 * process's virtual, profiling and POSIX CPU-time timers, whose signals it
 * leaves for a holder of the big lock to post; with the cycle account on
 * (`sched_cycle_account`), a tick found in user mode that was due, at `due`
 * on the monotonic clock, before the processor's last return to user mode
 * is charged as system time, and `due` is 0 when the timer keeps no such
 * time. Called by each processor's timer tick alone, without the big lock
 * and with interrupts off. */
void sched_account_tick(int user, int64_t due);

/* Nonzero for the cycle account, `rach2.cycleaccount` on the command line:
 * each entry from user mode and each return to it reads the cycle count
 * (`entry_cycles`, `user_cycles`), so that a tick held while interrupts
 * were off is charged where it was due (`sched_account_tick`), and each
 * system call's time counts in debugfs's calls (`callstat_call`). Off, a tick
 * is charged to the mode it finds, as Linux's tick accounting does, and the
 * entry and return read no clock. Set once at boot. */
extern int sched_cycle_account;

/** Start this processor's counts at the clock's time now: an application
 * processor's, as it comes online, before its first tick. */
void sched_account_start(void);

/** Record that this processor, now online, shares its last-level cache
 * with the processors of `shared` and its core with those of `core`, its
 * SMT siblings, a bit each, and they with it, and scale the fair class's
 * base slice to the processors online. Called by each application
 * processor as it comes online; the boot processor learns its peers from
 * theirs. */
void sched_cache_join(uint64_t shared, uint64_t core);

/** Fold the threads running or ready to run into the load averages when five
 * seconds and a tick have passed (`sched_loadavg`), and return the ticks until
 * the next time. Called by the load's timer alone; it takes no lock. */
uint32_t sched_load_tick(void);

/** The load averages over one, five and fifteen minutes into `avg`, in
 * fixed point with SCHED_LOAD_SHIFT bits of fraction, as Linux keeps them. */
#define SCHED_LOAD_SHIFT 11
void sched_loadavg(uint32_t avg[3]);

/** The processes running or ready to run, the idle process aside, and all
 * the processes, threads counted, into `*active` and `*total`. */
void sched_task_counts(uint32_t *active, uint32_t *total);

/** The threads running or ready on every processor, the idle tasks and the
 * threads whose sleep EEVDF delays left out, as PSI counts TSK_RUNNING. Read
 * without the run queues' lock, a change on another processor may leave a
 * thread off; under it, the count is exact. Any context. */
unsigned int sched_nr_runnable(void);

/** Call `fn` for each thread that is queued on a processor or runs there, the
 * idle tasks left out and the threads whose sleep EEVDF delays among them, so
 * that a look at the threads with work costs nothing for those that sleep.
 * `fn` runs under the run queues' lock, which is let go between two
 * processors: a thread that moves meanwhile is met twice or not at all. */
void sched_each_active(void (*fn)(struct process *p));

#endif
