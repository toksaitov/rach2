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
 * lock back at the incoming thread's depth (`schedule_tail`, sched.c).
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

struct page_dir;

/** Take the big lock on an entry to the kernel, or once more when this
 * processor holds it. While it spins, with interrupts off, it answers this
 * processor's requests (`smp_service`). Never under a spinlock. */
void bkl_enter(void);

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
 * a long call on a processor with no switch to make, since a thread that never
 * sleeps and never returns to user mode would keep the lock. Interrupts are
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

/** Take the big lock again at `depth`, as `bkl_drop` returned it. Interrupts
 * are off. */
void bkl_take(int depth);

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
 * NMI and holds the big lock or is the only processor started. klog writes a
 * record made with interrupts off out at once only there (`klog_direct`).
 */
int smp_serialized(void);

/** Answer the requests other processors left this one: stop for good in a
 * panic, drop a translation or every one, give up a page directory for the
 * kernel's, or run a function (`smp_call`). Called with interrupts off. */
void smp_service(void);

/** The interprocessor interrupt's handler, which the platform runs without
 * the big lock: it takes a stop, answers the requests in this processor's
 * record (`smp_service`), and reads the watched TSC's span where the tick
 * kicked this processor for it (`vclock_watch_cpu`). An interrupt sent only
 * to end an idle halt finds no request. */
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
 * that does not start or come online is reported and left out. Each waits
 * with interrupts off, answering requests, until `smp_let_go`. */
void smp_start(void);

/** Let the started processors take interrupts and work: the boot calls it
 * once, when what each of them uses has been made. */
void smp_let_go(void);

#endif /* _SMP_H_ */
