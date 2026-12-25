/* Read-copy update: readers without locks, and frees after a grace period. */
#ifndef _RCU_H_
#define _RCU_H_

#include "kdef.h"
#include "kint.h"
#include "lockdep.h"

/*
 * A minimal RCU after Linux's Tree RCU without CONFIG_PREEMPT_RCU, reduced
 * to what Rach2 needs (rcu.Readme.md). A reader walks a structure that an
 * updater may change under it, inside rcu_read_lock and rcu_read_unlock; the
 * updater publishes the new version, then frees the old one only after a
 * grace period, once every processor has passed a quiescent state, a point
 * at which it can be in no read section: a call of `schedule`, a service
 * point of a long loop, an idle wait, or a tick that finds it in user mode.
 *
 * A thread in the kernel is switched only where it sleeps or reaches a
 * service point, never by an interrupt, as a Linux kernel without
 * CONFIG_PREEMPTION, so a read section is a section in which preemption is
 * off already: rcu_read_lock and rcu_read_unlock stop the compiler from
 * moving the reader's accesses out of it and emit nothing. A reader must not
 * sleep, reach a service point or enter an idle wait inside one, which the
 * lock-order checker's kernel reports, as it does a lookup that needs one
 * outside (lockdep.h).
 */
#ifdef RACH2_LOCKDEP
#define rcu_read_lock()      \
    do {                     \
        lockdep_rcu_enter(); \
        k_barrier();         \
    } while (0)
#define rcu_read_unlock()    \
    do {                     \
        k_barrier();         \
        lockdep_rcu_leave(); \
    } while (0)
#else
#define rcu_read_lock()   k_barrier()
#define rcu_read_unlock() k_barrier()
#endif

/*
 * The pointer `p` to a `type`, read once in a read section, and the store of
 * `v` in `p` after all that was stored in what it points to, Linux's
 * `rcu_dereference` and `rcu_assign_pointer`: x86 keeps loads and stores in
 * their order, so only the compiler is held.
 */
#define rcu_dereference(type, p) (*(type *volatile const *)&(p))
#define rcu_assign_pointer(p, v) \
    do {                         \
        k_barrier();             \
        (p) = (v);               \
    } while (0)

/*
 * The record a structure freed after a grace period embeds, Linux's
 * `struct rcu_head`: `call_rcu` links it on its processor's list, and that
 * processor calls `func` with it once a grace period that began after the
 * call has ended.
 */
struct rcu_head {
    struct rcu_head *next;
    void (*func)(struct rcu_head *head);
};

/**
 * Call `func(head)` once a grace period has passed after this call, on this
 * processor: in its thread for them, or, when more than 10,000 wait there, in
 * a thread that queued one, at its return to user mode (`rcu_relieve`). Either
 * is process context with no lock held; `func` must not sleep. Callbacks queued
 * on one processor run in the order they were queued. May be called with
 * interrupts off, from an interrupt, and under any spinlock that the
 * scheduler's locks are taken under; it allocates nothing.
 */
void call_rcu(struct rcu_head *head, void (*func)(struct rcu_head *head));

/**
 * `call_rcu` for a callback that a sleeper waits for: its grace period
 * begins as soon as the one under way ends, where `call_rcu` leaves the
 * start to the next tick, so that the callbacks of one tick share a grace
 * period and a wakeup. May be called where `call_rcu` may.
 */
void call_rcu_hurry(struct rcu_head *head, void (*func)(struct rcu_head *head));

/**
 * Wait until a grace period has passed: every read section that had begun
 * on another processor when the call began has ended. Sleeps; the caller
 * holds no spinlock and is in no read section. Returns at once while one
 * processor alone is online, where the caller's own quiescent state is the
 * grace period, as Linux's `rcu_blocking_is_gp`.
 */
void synchronize_rcu(void);

/**
 * Run a batch of the callbacks of the caller's processor whose grace period
 * has ended, or, with none ready and more than 20,000 queued there, wait for
 * a grace period: the work of a return to user mode (WORK_RCU) of a thread
 * that queued a callback while more than 10,000 waited. So a program that
 * makes and removes files, or processes, faster than the processor's thread
 * frees them frees them itself, as Linux's softirq does in the time of the
 * thread it interrupts. The caller holds no lock; it may sleep.
 */
void rcu_relieve(void);

/** A quiescent state of the running processor: from `schedule` and from a
 * service point, with interrupts off. */
void rcu_qs(void);

/** The tick of the running processor, `user` when it came in user mode,
 * which is then a quiescent state, as Linux's `rcu_sched_clock_irq`. */
void rcu_tick(int user);

/** The idle task's halt begins and ends on the running processor, with
 * interrupts off: the processor is in an extended quiescent state between
 * the two, through which no grace period waits for it, though its tick may
 * be stopped. Nothing but the halt comes between them, since a read section
 * there would hold no grace period; an interrupt leaves the state while it
 * runs (`rcu_irq_enter`). */
void rcu_idle_enter(void);
void rcu_idle_exit(void);

/**
 * An interrupt begins on the running processor, with interrupts off. One
 * that comes in the idle task's halt ends the extended quiescent state, so
 * that a grace period waits for the read sections of its handlers, as
 * Linux's `ct_irq_enter` does (kernel/context_tracking.c). Returns whether
 * it did, for `rcu_irq_exit`: 0 for an interrupt of anything else, one
 * nested in another among them.
 */
int rcu_irq_enter(void);

/** The interrupt ends, with interrupts off and no read section open: the
 * halt it came in goes on, or is about to end, in the extended quiescent
 * state when `was`, the return of its `rcu_irq_enter`, says so. */
void rcu_irq_exit(int was);

/** Set up the processors' lists and start the grace-period thread and a
 * thread for each processor online, once all are and the scheduler runs. A
 * callback queued before waits for them. */
void rcu_init(void);

/*
 * The steps of the grace-period thread's loop, which the host tests drive
 * themselves: `rcu_gp_begin` moves the callbacks queued on every processor
 * to its list of the grace period it begins and records each online
 * processor's quiescent-state count, 0 when nothing was queued and no grace
 * period began; `rcu_gp_ended` says whether every processor that was online
 * at the beginning has since passed a quiescent state, been idle or gone
 * offline; `rcu_gp_finish` ends the grace period and gives its callbacks to
 * their processors' threads, or runs them itself in a host test, each
 * processor's in their order.
 */
int rcu_gp_begin(void);
int rcu_gp_ended(void);
void rcu_gp_finish(void);

/** The grace periods ended since the boot. */
uint32_t rcu_gp_completed(void);

/** Sample the system-wide count of queued callbacks that have yet to return. */
uint32_t rcu_callbacks_pending(void);

#endif /* _RCU_H_ */
