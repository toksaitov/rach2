/*
 * smp.h: the processors past the first, and the one lock for the kernel.
 *
 * Every entry to the kernel, a system call, a fault or an interrupt, takes
 * the big lock (`bkl_enter`), and every return from one gives it back
 * (`bkl_exit`). A processor that holds it may take it again: an interrupt
 * in the middle of a system call nests inside it. The lock is free when the
 * processor returns to user mode or waits idle (`bkl_drop`, `bkl_take`), so
 * user code runs on every processor at once, and kernel code on one at a
 * time, as Linux 2.0 and FreeBSD's Giant began. The context switch lets the
 * lock go: each thread keeps its own depth, and the switch's tail takes the
 * lock back at the incoming thread's depth (`schedule_tail`, sched.c), a
 * hold counted as a take after a switch, not under the thread's entry.
 *
 * The interprocessor interrupts are taken without the lock: a TLB request
 * or a page directory to give up, which one sender at a time sends and
 * waits for, the stop, which a panic or a power off sends, and a kick that
 * ends an idle wait. A request is a word in the target's record and an
 * interrupt that has it look; a processor that waits with interrupts off,
 * for the big lock or for a spinlock, looks itself (`smp_service`).
 */
#ifndef _SMP_H_
#define _SMP_H_

#include "percpu.h"
#include "../lib/kuser.h"

struct page_dir;

/** Take the big lock on an entry to the kernel, or once more when this
 * processor holds it. While it spins, with interrupts off, it answers this
 * processor's requests (`smp_service`). Never under a spinlock. */
void bkl_enter(void);

/** Take the big lock, for a kernel thread that does not hold it and has
 * interrupts on: they stay on while it waits, so that the wait, however long,
 * holds up nothing else on this processor, and are off on return. The thread
 * claims its turn as `bkl_enter` does. No statistic counts the wait, which
 * takes in the interrupts served meanwhile. */
void bkl_enter_open(void);

/** Nonzero when the running thread holds the big lock: this processor's
 * depth, which goes with the thread across a switch. Any context. */
int bkl_held(void);

/** Whether the running thread may spin while processor `cpu`'s thread holds
 * a sleeping lock it waits for, or with `cpu` -1 while the lock passes to a
 * waiter ahead: 1 without the big lock; with it, 0 once another processor
 * claims the big lock or `cpu` waits for it. Interrupts on. */
int bkl_spin_ok(int cpu);

/** Take the big lock as `bkl_enter` does when it is free or this processor
 * holds it, and return 1; return 0 at once, taking nothing, when another
 * processor holds it or waits for its turn. Interrupts are off. */
int bkl_try_enter(void);

/**
 * Let a processor that has claimed the big lock have it, and take it back at
 * the same depth; nothing when none has. `sched_service_point` calls it in
 * a long call on a processor with no switch to make, and the mouse's
 * command runs between their waits, since a thread that never sleeps and
 * never returns to user mode would keep the lock across them. Interrupts are
 * off.
 */
void bkl_yield(void);

/** Give back what `bkl_enter` took, the lock itself on the outermost; a
 * panic when this processor does not hold it. */
void bkl_exit(void);

/**
 * Lend the big lock this processor holds to processor `cpu`, when `cpu`
 * waits for it while it runs `thread`, and wait until it gives the lock
 * back at its outermost exit or drop: for a holder that cannot sleep or let
 * the lock go, as a page-cache fill with interrupts off cannot, and that
 * waits for what `thread` holds while an interrupt there waits for the lock.
 * The lock goes to `cpu` alone and comes back to this processor alone, its
 * depth here unchanged, so the borrower runs inside this hold as a handler
 * of an interrupt taken here would. Returns 1 when the lock was lent and is
 * back, and 0 when nothing was lent: this processor does not hold it, or
 * `cpu` is this one, does not wait for it, or runs another thread.
 * Interrupts are off, and the caller holds no spinlock the borrower may take.
 */
int bkl_lend(int cpu, const struct process *thread);

/**
 * Record that the router of the entry under way took the big lock, for
 * `locked` 1, or ran its handlers without it, for 0, which `isr_leave` reads
 * back with `bkl_frame_pop`. The record is the current thread's, a bit for
 * each frame on its kernel stack, since an entry that sleeps may return on
 * another processor and other threads' entries come and go here meanwhile;
 * a processor with no current thread keeps its own. Interrupts are off, as
 * they are at every entry and return.
 */
void bkl_frame_push(int locked);

/** Take back the record of the newest frame, 1 when its router took the
 * big lock. Interrupts are off. */
int bkl_frame_pop(void);

/** The record of the newest frame, as `bkl_frame_pop` would return it,
 * left in place. Interrupts are off. */
int bkl_frame_top(void);

/** Let go of the big lock whatever the depth, before a switch, an idle wait
 * or a run of a guest, and return the depth for `bkl_take`. Interrupts are
 * off. */
int bkl_drop(void);

/** Take the big lock again at `depth`, as `bkl_drop` returned it, the hold
 * charged to the entry the thread is in (`bkl_entry_push`). Interrupts are
 * off. */
void bkl_take(int depth);

/** `bkl_take` with the hold charged to `key`: BKL_KEY_SWITCH for a thread's
 * take after its switch (`schedule_tail`), BKL_KEY_IDLE for one after an idle
 * wait, so that bkl/calls tells those holds apart. A switch take by a
 * thread in a system call also charges the call's slept row; a kernel thread
 * marked in a call (`flusher_main`) charges none, since it has no call. */
void bkl_take_as(int depth, int key);

/**
 * Let go of the big lock across a step that needs nothing it guards, where
 * the caller could sleep, and return the depth for `bkl_resume`; 0, with
 * nothing let go, for a caller that does not hold the lock, has interrupts
 * off or is in an interrupt, where `sched_give_way` gives nothing away
 * either. To the code around it the step is a sleep.
 */
int bkl_pause(void);

/** Take the big lock again at `depth`, as `bkl_pause` returned it. */
void bkl_resume(int depth);

/** The processors started and taking work, the boot processor counted. */
int smp_cpu_count(void);

/**
 * Whether this processor may write what the big lock guards from where it
 * runs: it has begun a panic, which stopped the others; or it is not in an
 * NMI and holds the big lock or is the only processor started. klog keeps
 * a record made elsewhere for a processor that may (klog.c).
 */
int smp_serialized(void);

/** Read the sum and longest big-lock acquisition in microseconds
 * elapsed since boot, and the outer holds completed during that longest
 * wait, modulo 2^32. The caller holds the big lock. Wait times are zero
 * without a calibrated invariant TSC. */
void smp_wait_stats(uint64_t *total_us, uint64_t *max_us, uint32_t *holds);

/* The last outer holds completed during the longest big-lock acquisition. */
#define BKL_WAIT_HOLDS 32u

/* The system call numbers a hold's record gives a take with no entry of its
 * own, beside -1 for an entry that is no system call: a thread's take after
 * an idle wait, `take 0` in bkl/calls, and after its switch, `take 1`. Such
 * a take's vector is 0. */
#define BKL_NR_IDLE   (-2)
#define BKL_NR_SWITCH (-3)

/** Read retained hold `index`, below the smaller of BKL_WAIT_HOLDS and
 * smp_wait_stats's holds, oldest first. Return its full time in microseconds
 * and entry, as smp_hold_stats does. A hold may begin before the wait.
 * The caller holds the big lock. */
void smp_wait_hold(unsigned int index, uint64_t *held_us, uint32_t *vector, int32_t *nr);

/** Count the entry by `vector`, the system call `nr` or -1 for none, and,
 * when it took the big lock itself (`locked`) as the outermost entry, name
 * it for the hold it began, by its vector and number. An interrupt's or an
 * exception's call is counted here, on this processor's own counts, with or
 * without the lock. Interrupts are off. */
void bkl_note_entry(uint32_t vector, int32_t nr, int locked);

/** Read the longest hold of the big lock since boot, from its take to its
 * give-back or drop, in microseconds, with its entry's vector (0 for none)
 * and system call number: -1 for none, BKL_NR_IDLE or BKL_NR_SWITCH for a
 * take after an idle wait or a switch. The caller holds the big lock. The
 * time is zero without a calibrated invariant TSC. */
void smp_hold_stats(uint64_t *max_us, uint32_t *vector, int32_t *nr);

/* The kinds of memory work whose holds of the big lock are measured:
 * reclaim, swap, and memory.high's reclaim for a group, which is reclaim
 * too and is also measured apart. */
#define BKL_MEM_RECLAIM 0
#define BKL_MEM_SWAP    1
#define BKL_MEM_HIGH    2
#define BKL_MEM_KINDS   3

/** Set the running thread's reclaim or swap scope, named by a static
 * string or NULL. Returns the previous scope, which the caller restores.
 * A hold that overlaps this scope counts even if the scope ends before
 * the lock is released, or the lock is taken again after a sleep. Once
 * bkl/long has been written, the first scope a hold enters, or the take
 * inside one, reads the processor's cycle count, which bounds the time
 * the processor ran in the rest of the hold (`platform_pmu_cycles`). */
const char *bkl_mem_scope(int kind, const char *site);

/** How long, in microseconds, the calling processor has held the big lock
 * since it last took it: 0 when it does not hold it, or without a
 * calibrated invariant TSC. Any context. */
uint32_t bkl_hold_us(void);

/* What `bkl_spin_begin` read as a spinlock's wait began. */
struct bkl_spin {
    uint64_t tsc;    /* the cycle count, 0 when the wait is not counted */
    uint64_t cycles; /* the processor's counter (`platform_pmu_cycles`) */
    uint32_t epoch;  /* and its epoch */
    int pmu;         /* whether the counter was read */
};

/** Begin counting a spinlock's wait into the big lock's hold under way on
 * this processor, when the hold is in reclaim or swap work and the wait
 * is not inside another counted one; `bkl_spin_end` ends it. The spin's
 * cycles are left out of the hold's running time (`hold_run`) and its
 * time is reported apart, since they are the holder's of the spinlock
 * and, under a hypervisor, the time that holder's processor did not run.
 * Any context, interrupts on or off. */
void bkl_spin_begin(struct bkl_spin *s);

/** End the count `bkl_spin_begin` began in `s`. */
void bkl_spin_end(const struct bkl_spin *s);

/** End a background memory worker's outer hold between batches, then
 * give other threads a turn and restore the lock at the former depth.
 * The caller holds no lock other than the big lock. */
void bkl_mem_break(void);

struct bkl_mem_stats {
    uint64_t holds, max_us, span_us;
    uint64_t steal_us;    /* the host's steal time in the longest hold */
    uint64_t gap_us;      /* its longest stretch without a tick */
    uint64_t irq_us;      /* its processor's time in interrupt handlers */
    uint64_t run_us;      /* the most a hold ran in the work, by `hold_run` */
    uint64_t run_held_us; /* that hold's whole length */
    const char *run_site; /* and its last named site */
    const char *run_from; /* and its first */
    uint64_t run_spin_us; /* the counter's time it spun for spinlocks, not in run_us */
    uint64_t spin_us;     /* the most any hold of the work spun for them */
    uint64_t over;        /* the holds whose running time reached BKL_LONG_US */
    uint64_t run_acq_us;  /* the run hold's take: from the lock to its marks */
    uint64_t run_mark_us; /* and the marks (`bkl_mark_hold`) */
    const char *site, *longest;
    uint32_t vector;
    int32_t nr;
};

/** Return the number and longest duration (us) of completed outer holds
 * overlapping work of `kind`, the last named site, the longest interval's
 * site and duration in that hold, the host's steal time in it, its
 * longest stretch without a tick and its processor's time in interrupt
 * handlers, and the vector and system call of the entry; and the hold in
 * which the processor can have run longest in the work, the lesser of the
 * hold's time in named scopes and the bound of `bkl_tick_hold`, with its
 * length and site. The caller holds the big lock.
 * Times are zero without a clock calibrated for cycle measurements. */
void bkl_mem_stats(int kind, struct bkl_mem_stats *stats);

/* The keys of the holds by entry (`smp_entry_hold`): a system call's number
 * below `BKL_ENTRY_SYSCALLS`, then each interrupt vector's, then the system
 * calls numbered past the first range, the takes after an idle wait and the
 * takes after a switch. */
#define BKL_ENTRY_SYSCALLS 512
#define BKL_KEY_BIGCALL    (BKL_ENTRY_SYSCALLS + 256)
#define BKL_KEY_IDLE       (BKL_KEY_BIGCALL + 1)
#define BKL_KEY_SWITCH     (BKL_KEY_IDLE + 1)
#define BKL_ENTRY_KEYS     (BKL_KEY_SWITCH + 1)

/** Read the holds of the big lock that entry `key` took since boot, the
 * boot processor's start-up left out: their sum in microseconds and their
 * number. A hold counts under the entry that took the lock, or under the
 * entry its thread is in for a take made without one (`bkl_entry_push`), up
 * to the thread's next switch, idle wait or return to user mode. The caller
 * holds the big lock. */
void smp_entry_hold(int key, uint64_t *held_us, uint32_t *holds);

/* The instruction a hold's sample keeps, and the return addresses above it. */
#define BKL_SAMPLE_PCS 8

/** Sample a hold of the big lock from an interrupt that found this processor
 * holding it: when the hold is the oldest any interrupt has found, keep `pc`,
 * the instruction the interrupt stopped, and the return addresses of the
 * frames from `fp`, its frame pointer, and keep the first sample past each
 * of the marks into each hold, for the longest hold's record. A hold that keeps
 * interrupts off is sampled only when it turns them on. */
void bkl_hold_sample(uintptr_t pc, uintptr_t fp);

/** Read the oldest hold an interrupt has found, in microseconds since its
 * take, and the instruction it stopped with its callers, 0 past the last.
 * The caller holds the big lock. */
void smp_hold_sample(uint64_t *age_us, uintptr_t pc[BKL_SAMPLE_PCS]);

/* The marks a hold is sampled past: 1, 2, 4, 8 and 16 s. */
#define BKL_SAMPLE_MARKS 5

/** Read the longest hold's first sample past mark `mark`, 2^mark seconds,
 * its age in microseconds and its instruction with callers, all 0 when no
 * interrupt came that late. The caller holds the big lock. */
void smp_hold_early(int mark, uint64_t *age_us, uintptr_t pc[BKL_SAMPLE_PCS]);

/* The ioctl requests the call counts (`smp_calls_show`) keep apart, the
 * slots of the profile of kernel time under the big lock, and the frames a
 * profile's sample keeps: the instruction and three callers. */
#define BKL_IOCTL_SLOTS    256
#define BKL_PROFILE_SLOTS  16384
#define BKL_PROFILE_FRAMES 4

/* The profile's key for an ioctl, which keeps its request beside it; the
 * keys below it are those of `smp_entry_hold`. */
#define BKL_PROFILE_IOCTL BKL_ENTRY_KEYS

/* A process's entry as `bkl_entry_push` replaced it. */
struct bkl_entry_saved {
    uint32_t entry;
    uint32_t cmd;
};

/** Mark the current process, if any, as in the entry by `vector`, the system
 * call `nr` for 0x80 and -1 otherwise, which `bkl_profile_sample` keys its
 * samples by, and keep the entry it was in at `saved`. `ioctl` set marks the
 * call as ioctl request `cmd`, of either ABI. A router calls it before its
 * handlers and `bkl_entry_pop` after them, on the same process, which keeps
 * the mark while it sleeps and gets it back on any processor. */
void bkl_entry_push(struct bkl_entry_saved *saved, uint32_t vector, int32_t nr, int ioctl,
                    uint32_t cmd);

/** Put back the entry `bkl_entry_push` replaced. */
void bkl_entry_pop(const struct bkl_entry_saved *saved);

/**
 * The entry key of the system call thread `p` is in the body of, which ran
 * without the big lock and so pushed no entry (`isr_syscall`), from its
 * number (`orig_nr`) and frame: BKL_PROFILE_IOCTL for an ioctl of either
 * ABI, with its request in `cmd`, else the call's key, `cmd` 0. Defined by
 * the architecture (arch/x86/isr.c).
 */
int isr_call_entry(const struct process *p, uint32_t *cmd);

/** Return the slot of ioctl request `cmd` plus one, for `smp_call_end`, 0
 * when every slot holds another request, and charge the hold under way on
 * this processor to the request as well as to the call when the processor
 * holds the big lock as the call's outermost entry. A slot is claimed by a
 * compare-and-exchange, so any processor may call it, with or without the
 * lock. Interrupts are off. */
int bkl_note_ioctl(uint32_t cmd);

/** Count the system call `nr` that ends now on this processor's counts,
 * which a read of bkl/calls sums, and, for `ioctl` above 0, the same under
 * that request's slot: with the cycle account on (`sched_cycle_account`),
 * its time too, from `start`, the cycle count before its entry chose the
 * big lock, to now, which includes any wait for the lock and its sleeps; a
 * `start` of 0 counts the call alone. Interrupts are off. */
void smp_call_end(uint32_t nr, int ioctl, uint64_t start);

/** Count a sample of the kernel's time from the tick, which found this
 * processor in kernel mode at `pc`, with the frame pointer `fp`, which gives
 * its callers, in the current process's entry (`bkl_entry_push`): in the
 * profile's first mode only when the interrupted code holds the big lock,
 * and in its whole-kernel mode always (`smp_profile_store`). The tick calls
 * it before it takes the lock, for any kernel-mode frame but an idle halt;
 * the table has a spinlock of its own. Interrupts are off. */
void bkl_profile_sample(uintptr_t pc, uintptr_t fp);

/** Sample from the tick a hold of the big lock that the code it stopped at
 * `pc`, with the frame pointer `fp`, has under way: note the stretch since
 * the hold's take or its last tick, the longest of which shows a hold that
 * ran with interrupts off or whose processor the host did not run, and,
 * for a hold of 16 ms or more, keep the sample in bkl/long's ring and
 * count it in the long holds' profile. The tick calls it on every tick,
 * before it takes the lock. Interrupts are off. */
void bkl_tick_hold(uintptr_t pc, uintptr_t fp);

/** Write the call counts as debugfs's `bkl/calls` shows them, as far as `cap`
 * bytes at `buf` go, and return the whole text's length: for each system call,
 * entry vector, kernel thread and ioctl request with any count, the calls,
 * their time from entry to return, the holds of the big lock charged to it,
 * and their time and their waits for the lock, in microseconds, and a kernel
 * thread's name. The caller holds the big lock. */
int32_t smp_calls_show(void *data, char *buf, uint32_t cap);

/**
 * Zero the call counts, keeping the requests in their slots, and choose
 * the thread they count from now on: the thread whose ID is TID for a
 * write of `thread TID`, each thread named NAME for `thread NAME`, a name
 * of up to 15 bytes that is not all digits, and every thread for any other
 * write; a name of digits alone is a TID, and -EINVAL past 2147483647.
 * `len`, or -EINVAL for a `thread` write with no name or one too long. The
 * caller holds the big lock, under which holds are counted, and the hold
 * under way, begun before the zeroing, counts in none. Takes the run
 * queues' lock, under which switches are noted; the processors' call
 * tallies, which count without either lock, start again at their next
 * count in a new generation.
 */
int32_t smp_calls_store(void *data, const char __user *buf, uint32_t len);

/**
 * Note a switch from `old`, this processor's current thread, to `next` for
 * bkl/calls when `old` is the thread it counts alone (`smp_calls_store`):
 * one that leaves `old` ready under the thread switched to, as a yield's
 * for `yielded` and as a preemption's otherwise, and a sleep under the
 * system call `old` sleeps in, and its ioctl request. Called by `schedule`
 * with the run queues' lock held and interrupts off, before `next` is made
 * current; nothing while no thread is chosen.
 */
void bkl_note_switch(const struct process *old, const struct process *next, int yielded);

/** Write debugfs's bkl/long, the latest interrupt sample of each of the
 * last 32 holds sampled at 16 ms or older, with the host's steal time and
 * the longest stretch without a tick in each so far, then the profile of
 * the ticks that found such a hold (`bkl_tick_hold`). `buf` and `cap` are
 * as for smp_calls_show; a NULL buffer snapshots both for the output call.
 * The caller holds the big lock. */
int32_t smp_long_show(void *data, char *buf, uint32_t cap);

/** Zero the long-hold ring and its profile, and arm the cycle bound of the
 * holds in memory work (`bkl_mem_scope`); `len`. The caller holds the big
 * lock. */
int32_t smp_long_store(void *data, const char __user *buf, uint32_t len);

/* The scheduler's events in bkl/trace. */
#define BKL_TRACE_WAKE   1
#define BKL_TRACE_SELECT 2
#define BKL_TRACE_RUN    3

/** Record a scheduler event for `tid` with interrupts off. On selection,
 * `prev` names the outgoing thread. */
void bkl_trace_sched(unsigned int kind, uint32_t tid, uint32_t prev);

/** Copy the stopped binary trace, or return -EBUSY while recording.
 * `buf` and `cap` are as for smp_calls_show. The big lock is held. */
int32_t smp_trace_show(void *data, char *buf, uint32_t cap);

/** Start, stop or clear the trace as debugfs(5) describes. Return `len`
 * or -errno. The big lock is held. */
int32_t smp_trace_store(void *data, const char __user *buf, uint32_t len);

/** Write the profile as debugfs's `bkl/profile` shows it: the samples, those
 * a full table lost, and for each entry, instruction and three callers
 * sampled, its count. No tick samples while the text is written, so that
 * the slots' counts and `lost` sum to `samples`. */
int32_t smp_profile_show(void *data, char *buf, uint32_t cap);

/** Zero the profile and choose its mode, and return `len`: whole-kernel
 * sampling, every tick in kernel mode, for a write that begins with
 * `kernel`, of the one thread whose ID follows it after a space, if one
 * does, and samples under the big lock alone for anything else. A thread
 * ID above 2147483647, or one cut off by the 24 bytes read, fails with
 * -EINVAL and changes nothing. No tick samples while the table and its
 * totals are zeroed. */
int32_t smp_profile_store(void *data, const char __user *buf, uint32_t len);

/** Count a sample of the kernel that the second counter's NMI took at `pc`,
 * 0 for one that came in user mode, with the frame pointer `fp`. */
void smp_nmi_sample(uintptr_t pc, uintptr_t fp);

/** Count a spinlock's wait of `cycles` for the callers of the frame at
 * `fp`. Interrupts may be on. */
void smp_spin_note(uintptr_t fp, uint64_t cycles);

/** Start or stop that counter on this processor when a write of `bkl/nmi`
 * has asked for it since the last tick. Interrupts are off. */
void smp_nmi_tick(void);

/** Show and set `bkl/nmi`: `cycles N` or `instr N` samples the kernel every
 * N of them on every processor and clears the table, `off` stops. */
int32_t smp_nmi_show(void *data, char *buf, uint32_t cap);
int32_t smp_nmi_store(void *data, const char __user *buf, uint32_t len);

/* The rows of the tick's counts (`bkl_tick_charge`, debugfs's `bkl/tick`):
 * the parts of a tick in the order it runs them. `CLOCK` and `ACCOUNT` run
 * without the big lock, the second on every processor and the first on the one
 * whose tick makes the clock's pass, and so do the services with locks of their
 * own, `HDA` to `VBLANK`: `BLOCK_LAG` and `BLOCK_REQUEST` on the boot
 * processor's ticks, the wake of the log's readers in `SPEAKER` on every tick,
 * and the others by their timers. `LOCK` is the tick's try for the big lock, or
 * its wait, and the rows after it run under the lock: the signals of the tick
 * posted, the timers of the load average, the pressure and free memory, `LOAD`,
 * and the other services, `NETDEV` to `KLOG`, most by a timer of each. `REARM`,
 * the boot processor's question to those without one when they are next due,
 * takes no big lock. `NESTED` counts the ticks whose locked part ran inside a
 * hold the interrupted code already had, with that part's time, which the rows
 * count too: such time is the interrupted hold's, not vector 32's.
 *
 * The rows from `INTERRUPT` count the local timer's interrupts whole and by
 * their parts outside the lock, on every processor, and overlap the rows of
 * the tick: `INTERRUPT` from the router's entry to its handler's end,
 * `STALE` one that served nothing, `ENTER` the part before the handler,
 * `SLICE_END` the handler of a slice's end alone, `SERVICE` the run of the
 * boot processor's services by their timer, `SCHED` the tick's step of the
 * scheduler, `COUNT`, `VDSO` and `GAP` the three parts of the clock's pass,
 * whoever makes it, each of which reads the reference counter, and `QUEUE` the
 * pass over the processor's timers (`timer_queue_pass`). */
enum bkl_tick_row {
    BKL_TICK_CLOCK,
    BKL_TICK_ACCOUNT,
    BKL_TICK_HDA,
    BKL_TICK_BLOCK_LAG,
    BKL_TICK_BLOCK_REQUEST,
    BKL_TICK_SPEAKER,
    BKL_TICK_I915,
    BKL_TICK_VKMS,
    BKL_TICK_VBLANK,
    BKL_TICK_USB,
    BKL_TICK_LOCK,
    BKL_TICK_SIGNALS,
    BKL_TICK_LOAD,
    BKL_TICK_NETDEV,
    BKL_TICK_NETCONSOLE,
    BKL_TICK_ATH9K,
    BKL_TICK_TCP,
    BKL_TICK_IP_FRAG,
    BKL_TICK_IP6,
    BKL_TICK_NETLINK,
    BKL_TICK_IP_LOOP,
    BKL_TICK_INPUT,
    BKL_TICK_PLATFORM,
    BKL_TICK_CONSOLE,
    BKL_TICK_KLOG,
    BKL_TICK_REARM,
    BKL_TICK_NESTED,
    BKL_TICK_INTERRUPT,
    BKL_TICK_STALE,
    BKL_TICK_ENTER,
    BKL_TICK_SLICE_END,
    BKL_TICK_SERVICE,
    BKL_TICK_SCHED,
    BKL_TICK_COUNT,
    BKL_TICK_VDSO,
    BKL_TICK_GAP,
    BKL_TICK_QUEUE,
    BKL_TICK_ROWS
};

/** Charge the cycles from `start` to now to this processor's row `row` of
 * the tick's counts and return now, the next part's start. Interrupts are
 * off; no lock is needed, since each processor keeps its own rows. */
uint64_t bkl_tick_charge(int row, uint64_t start);

/** Write the tick's counts as debugfs's `bkl/tick` shows them: for each row,
 * its calls, their time in TSC cycles and in microseconds, and the longest
 * in microseconds, summed over the processors, each one's rows read whole
 * inside its sequence count. The caller holds the big lock. */
int32_t smp_tick_show(void *data, char *buf, uint32_t cap);

/** Zero the tick's counts: each processor zeroes its own rows at its next
 * charge, and a read counts them as zero until then; `len`. The caller
 * holds the big lock. */
int32_t smp_tick_store(void *data, const char __user *buf, uint32_t len);

/** Answer the requests other processors left this one: stop for good, drop
 * a translation or every one, give up a page directory for the kernel's,
 * or run a function (`smp_call`). Called with interrupts off. */
void smp_service(void);

/** The interprocessor interrupt's handler, which the platform runs without
 * the big lock: it answers the requests in this processor's record
 * (`smp_service`), and reads the watched TSC's span where the tick kicked
 * this processor for it (`vclock_watch_cpu`). An interrupt sent only to
 * end an idle halt finds no request. */
void smp_ipi(void);

/** End an idle wait on processor `cpu`, unless it is this one or not
 * online, so that it selects from its run queue now rather than at its
 * tick: a wait that polls before its halt, or an idle task awake after
 * its halt (`sched_idle_awake`), sees its `idle_poll` turn to
 * CPU_POLL_KICKED and needs no interrupt, as Linux sends none to a
 * processor that polls its flags; any other gets an interprocessor
 * interrupt. */
void smp_kick(int cpu);

/** End the idle waits of the set `cpus`, bit N for processor N, as
 * `smp_kick` ends one, with as few messages as the platform allows
 * (`platform_cpu_ipi_many`): one for each x2APIC cluster, where a kick of
 * each was a write of the command register, which exits under KVM. */
void smp_kick_many(uint64_t cpus);

/**
 * Drop the translations of the user pages [`start`, `end`), or every user
 * translation when `start` is CPU_TLB_ALL, on each other processor that
 * translates through `dir`, with one request to each, and wait until each
 * has; a processor whose current thread has no address space is marked to
 * load `dir` again at its next switch instead. One sender at a time sends
 * requests (smp.c), with interrupts off while it waits. The caller need
 * not hold the big lock; it has changed the pages' entries, and frees a
 * frame they named only after this returns.
 */
void smp_tlb_shootdown(const struct page_dir *dir, uintptr_t start, uintptr_t end);

/**
 * Drop every user translation on each other processor that translates
 * through one of the `n` spaces of `dirs`, or on every other processor
 * online when `n` is -1, with one request to each and one wait for them
 * all, as Linux's arch_tlbbatch_flush flushes the processors a batch of
 * unmaps gathered (arch/x86/mm/tlb.c); `smp_tlb_shootdown` says which are
 * asked and which marked instead. Reclaim calls it for its batch of unmaps
 * with the big lock let go (`lru_shrink`), so that the wait for a
 * processor the host does not run holds no other.
 */
void smp_tlb_shootdown_spaces(const struct page_dir *const *dirs, int n);

/**
 * Wait until no TLB shootdown is reading the processors' current threads:
 * `free_process` calls it once the record has left every processor and
 * before the record is freed, since a shootdown reads another processor's
 * `current` without the big lock that the free holds, and a record it read
 * just before its processor switched away is read again in the same scan,
 * as Linux's flush_tlb_mm_range reads only state of each processor's own
 * (arch/x86/mm/tlb.c). Taking `ipi_lock`, which the scan holds throughout,
 * is enough: a scan that begins after reads the processor's new thread.
 */
void smp_record_quiesce(void);

/**
 * Drop the translations of the kernel pages [`start`, `end`), or every
 * translation when `start` is CPU_TLB_ALL or the range is longer than 33
 * pages, on each other processor online, and wait until each has, as
 * Linux's `flush_tlb_kernel_range` (arch/x86/mm/tlb.c:998, 1109-1125). The
 * caller has changed the entries and
 * dropped its own translations, and frees a frame they named only after
 * this returns. A processor reads kernel memory without the big lock, at
 * its switches and idle waits among others, so the flush is made at once,
 * not at its next take of the lock. Any context but an NMI; interrupts are
 * off while it waits, and the caller may hold spinlocks, since a processor
 * that spins for one answers requests.
 */
void smp_kernel_flush(uintptr_t start, uintptr_t end);

/** The shootdowns since boot that had at least one other processor drop its
 * translations, the interrupts they sent, and the processors that the
 * hypervisor had preempted and flushes itself before they run again, which
 * no interrupt is sent to, modulo 2^32: `which` 0, 1 and 2, in `/proc/stat`
 * `tlb_shootdowns`, `tlb_shootdown_ipis` and `tlb_shootdown_deferred`. */
uint32_t smp_tlb_count(int which);

/* The kinds of interprocessor interrupt a processor sends: a wake of an
 * idle wait (`smp_kick`), a drop of user translations (`smp_tlb_shootdown`)
 * or of kernel ones (`smp_kernel_flush`), a barrier, a release of a page
 * directory, a call and a stop. */
#define SMP_IPI_KICK       0
#define SMP_IPI_TLB        1
#define SMP_IPI_KERNEL_TLB 2
#define SMP_IPI_BARRIER    3
#define SMP_IPI_SPACE      4
#define SMP_IPI_CALL       5
#define SMP_IPI_STOP       6
#define SMP_IPI_KINDS      7

/** The interprocessor interrupts of `kind` processor `cpu` has sent since
 * boot, modulo 2^32, which debugfs's `exits` prints (arch/x86/exits.c). */
uint32_t smp_ipi_count(int cpu, int kind);

/** The name of `kind`, as `exits` prints it. */
const char *smp_ipi_name(int kind);

/* A barrier request's kinds: a full memory barrier, or one and a
 * serializing instruction. */
#define SMP_BARRIER      1u
#define SMP_BARRIER_SYNC 2u

/**
 * Have each other processor started in `cpus`, a bit for each, pass a full
 * memory barrier, and a serializing instruction as well with `sync_core`,
 * and wait until each has, for membarrier(2). One in user mode passes them
 * in the interrupt, and one in the kernel, which waits for the big lock,
 * while it waits. The caller holds the big lock.
 */
void smp_barrier(uint64_t cpus, int sync_core);

/**
 * Run `fn(arg)` on processor `cpu`, with interrupts off there, and wait
 * until it has returned, as Linux's smp_call_function_single with `wait`
 * (kernel/smp.c:630-690). On this processor `fn` runs at once; on a
 * processor that is not online it does not run. Another processor runs it
 * in the interprocessor interrupt, or in a wait with interrupts off, which
 * answers requests: `fn` neither sleeps, nor takes the big lock or a
 * spinlock its caller may hold, nor allocates or frees memory, since it may
 * run where the heap has let one of its locks go to wait for another. Any
 * context but an NMI; interrupts are off while the caller waits.
 */
void smp_call(int cpu, void (*fn)(void *), void *arg);

/**
 * Note that a kernel mapping changed, after the caller dropped its own
 * translation of it: every other processor drops all of its translations
 * before this returns (`smp_kernel_flush`).
 */
void smp_kernel_mapping_changed(void);

/**
 * Have every other processor that still translates through `dir`, which no
 * thread uses any more, load the kernel's directory, and wait until each
 * has: `dir` is about to be freed. Only an idle task or a kernel thread can
 * be running there, since a switch to a thread with no address space keeps
 * the directory loaded, as Linux's lazy TLB mode does, which spares a
 * process that blocks and wakes two loads of CR3 and the flushes they cause.
 */
void smp_space_release(const struct page_dir *dir);

/**
 * Stop every other processor for good, for a panic and a power off, and
 * wait, a second at most and 10 ms more for a processor sent an NMI, until
 * each has taken the stop, so that none is still writing the log or the
 * screen when the caller does. A processor sent the NMI takes the stop in
 * the NMI's handler (`watchdog_nmi`, `smp_stop_nmi`).
 */
void smp_stop_others(void);

/**
 * Take a stop `smp_stop_others` asked of this processor, from its NMI
 * handler: it leaves VMX or SVM operation (`k_panic_hook`), marks the
 * processor stopped and halts, and does not return when one was asked. 0
 * when none was, and the NMI is some other one.
 */
int smp_stop_nmi(void);

/** Make the boot processor's idle task and start the others the firmware
 * lists, as many as `maxcpus=` allows, the boot one counted; a panic when
 * the heap has no room for the boot processor's idle task. A processor
 * that does not start or come online is reported and left out. */
void smp_start(void);

#endif /* _SMP_H_ */
