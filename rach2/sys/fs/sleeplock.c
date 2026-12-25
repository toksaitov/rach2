/*
 * The sleeping lock of a mount or a file, and the record of its longest hold
 * across a disk wait (sleeplock.h).
 */

#include "sleeplock.h"

#include "../arch/arch.h"
#include "../lib/kerrno.h"
#include "../lib/ksignal.h"
#include "../lib/kstring.h"
#include "../panic.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/tgroup.h"
#include "../timer.h"

/* The kinds of lock, in the order a lock first named each, and the lock of
 * the list and of the records' counts. */
static struct sleep_lock_record *records;
static struct spinlock records_lock = SPINLOCK_INIT_NAMED("sleep_lock_records");

int sleep_lock_stat;

#ifdef RACH2_LOCKDEP
/* The checker's class of the locks of no kind. */
static struct lockdep_key unrecorded_key;
#endif

/* The checker's notes of a take and a give, from the caller of the function
 * that makes them. */
#define DEP_CALLER ((uintptr_t)(const char *)__builtin_return_address(0))

/* How long the first waiter lets others take a freed lock before it asks for
 * the next give to hand it over, in microseconds: the 4 ms of Linux's rwsem
 * (RWSEM_WAIT_TIMEOUT, kernel/locking/rwsem.c), whose `i_rwsem` a node's
 * lock stands for. */
#define SLEEP_LOCK_PATIENCE_US 4000u

/* How long a waiter spins on a lock that others share, in microseconds: the
 * most that Linux's rwsem spins on its readers. */
#define SLEEP_LOCK_BLIND_US 25u

/** The calling thread's ID, 0 before the first process runs. */
static int sleep_caller(void)
{
    return current_proc ? (int)current_proc->pid : 0;
}

/** Whether the calling thread has SIGKILL pending, its own or its
 * process's; 0 with no process. */
static int sleep_killed(void)
{
    return current_proc &&
           ((current_proc->sig_pending | current_proc->tg->pending) & KSIG_BIT(SIGKILL)) != 0;
}

/** Whether the wait of `w` is to end without its lock: its take is killable
 * and SIGKILL is pending, or its tick has come. */
static int sleep_leaves(const struct sleep_waiter *w)
{
    return (w->killable && sleep_killed()) || (w->until != 0 && tick_count() >= w->until);
}

/** Whether `w` is due to ask for the handoff: the first waiter, once it has
 * waited SLEEP_LOCK_PATIENCE_US, until it has asked. One that asks to share the
 * lock is let in as soon as it is first and needs none. Who is first is read
 * without the list's lock, as a hint; `sleep_turn` decides under it. */
static int sleep_should_ask(const struct sleep_waiter *w)
{
    const volatile struct sleep_lock *l = w->lock;

    return !w->handoff && !w->shared && l->first == w &&
           timer_now_us() - w->asked_us >= SLEEP_LOCK_PATIENCE_US;
}

/** Whether a filed waiter `w` may take its lock as it stands: when nobody has
 * it, and `w` wants it alone, since one that asks to share it is let in by
 * another (`sleep_admit`). Read without the list's lock as a hint, under it to
 * decide. */
static int sleep_lets(const struct sleep_waiter *w)
{
    return !w->shared && !(((const volatile struct sleep_lock *)w->lock)->state & SLEEP_LOCK_BUSY);
}

/**
 * Whether the waiter `arg`, a `struct sleep_waiter`, has something to do
 * (`sleep_turn`): the lock was handed to it or is there for it, it is due to
 * ask for the handoff, or it is to leave (`sleep_leaves`), which
 * `wq_wait_event_killable` and a deadline need of the condition. It is the
 * condition of its sleep, which goes on through every wake that finds it
 * false: a first waiter woken by a give and too late for the lock would
 * otherwise sleep again without asking, however long it has waited.
 */
static int sleep_may_turn(void *arg)
{
    const struct sleep_waiter *w = arg;

    return w->granted || sleep_lets(w) || sleep_should_ask(w) || sleep_leaves(w);
}

/** Raise `*most` to `n` when it is below, with no lock, since the locks of a
 * kind share its record. */
static void sleep_raise(volatile unsigned int *most, unsigned int n)
{
    unsigned int was = *most;

    while (was < n) {
        unsigned int now = arch_atomic_cmpxchg(most, was, n);

        if (now == was) {
            return;
        }
        was = now;
    }
}

/** Add 1 to `*count`, with no lock. */
static void sleep_count(volatile unsigned int *count)
{
    unsigned int was;

    do {
        was = *count;
    } while (arch_atomic_cmpxchg(count, was, was + 1u) != was);
}

/** Count the wait of `w` that has ended with `rc`, 1 with the lock or
 * -EINTR, in its lock's record, before the waiter takes its place as the
 * holder. The take that a holder had not yet counted when `w` asked for the
 * handoff counts among those after the asking, which are at most 1 for it. */
static void sleep_count_wait(const struct sleep_waiter *w, int rc)
{
    struct sleep_lock_record *r = w->lock->record;

    if (!r || !*(volatile int *)&sleep_lock_stat) {
        return;
    }
    sleep_count(&r->waits);
    if (w->handoff) {
        sleep_count(&r->asked);
    }
    if (rc < 0) {
        sleep_count(&r->killed);
        return;
    }
    sleep_raise(&r->most_passed, w->lock->takes - w->filed_takes);
    if (w->handoff) {
        sleep_raise(&r->most_after, w->lock->takes - w->asked_takes);
    }
}

/** Count a wake that a give makes of the first waiter `w`, which sleeps and
 * has not asked for the handoff, when `w` is past its patience: at once, not
 * at the end of its wait, so that a waiter that is never served shows. Under
 * the list's lock. */
static void sleep_count_late(struct sleep_waiter *w)
{
    struct sleep_lock_record *r = w->lock->record;

    if (r && *(volatile int *)&sleep_lock_stat && wq_active(&w->wq) &&
        timer_now_us() - w->asked_us >= SLEEP_LOCK_PATIENCE_US) {
        sleep_raise(&r->most_late, ++w->late);
    }
}

/** Wake `w` if it sleeps, under the list's lock. The atomic exchange that
 * let the lock go, before the call, is a full barrier, and the waiter passes
 * one between its filing on its queue and its test (`wq_wait`): either
 * its test sees the lock let go or this read sees it on the queue. */
static void sleep_wake(struct sleep_waiter *w)
{
    if (wq_active(&w->wq)) {
        wq_wake_all(&w->wq);
    }
}

/** Add `add` to the state of `l` and take the bits `drop` out of it, while
 * others that share the lock may come and go; the state it leaves. */
static unsigned int sleep_state(struct sleep_lock *l, unsigned int add, unsigned int drop)
{
    unsigned int was;

    do {
        was = l->state;
    } while (arch_atomic_cmpxchg(&l->state, was, (was + add) & ~drop) != was);
    return (was + add) & ~drop;
}

/** Take `w` off its lock's list, under the list's lock. The caller sets the
 * lock's state, which says whether a waiter is listed. */
static void sleep_unlist(struct sleep_waiter *w)
{
    struct sleep_lock *l = w->lock;

    if (w->prev) {
        w->prev->next = w->next;
    } else {
        l->first = w->next;
    }
    if (w->next) {
        w->next->prev = w->prev;
    } else {
        l->last = w->prev;
    }
}

/** Let every listed waiter of `l` that asks to share it in, in front of those
 * between them that want it alone, as Linux's `rwsem_mark_wake` does once a
 * reader is first (kernel/locking/rwsem.c), under the list's lock. Nobody else
 * has the lock alone, but the caller may be giving it up. A waiter let in stays
 * until it has the list's lock (`sleep_turn`), so its record is there to
 * wake. */
static void sleep_admit(struct sleep_lock *l)
{
    struct sleep_waiter *w, *next, *in = 0;
    unsigned int add = 0;

    for (w = l->first; w; w = next) {
        next = w->next;
        if (w->shared) {
            sleep_unlist(w);
            w->next = in;
            in = w;
            add += SLEEP_LOCK_SHARE;
        }
    }
    (void)sleep_state(l, add, SLEEP_LOCK_HELD | (l->first ? 0u : SLEEP_LOCK_OPEN));
    for (w = in; w; w = w->next) {
        (void)arch_atomic_xchg(&w->granted, 1u);
        sleep_wake(w);
    }
}

/**
 * Let `l` go with waiters listed, or with none when a killed waiter it was
 * handed to was the last, under the list's lock. When the first waiter asks to
 * share the lock, all that do are let in (`sleep_admit`). One that wants it
 * alone is handed the lock when it asked for that; otherwise the lock stands
 * free, the first waiter is woken and stays listed, and whoever runs first
 * takes it, as Linux's rwsem and mutex leave a freed lock to be taken until the
 * first waiter asks for the handoff (`rwsem_try_write_lock`,
 * `__mutex_unlock_slowpath`). A lock handed to a waiter that sleeps is nobody's
 * to use until the scheduler has run that waiter: with more ready threads than
 * processors, a lock always handed on made every fault on a page of a shared
 * library a sleep, for as long as programs kept starting. Nobody shares the
 * lock at the call.
 */
static void sleep_pass(struct sleep_lock *l)
{
    struct sleep_waiter *w = l->first;

    if (!w) {
        (void)arch_atomic_xchg(&l->state, SLEEP_LOCK_FREE);
        return;
    }
    if (w->shared) {
        sleep_admit(l);
        return;
    }
    if (w->handoff) {
        sleep_unlist(w);
        l->passed = 1;
        (void)arch_atomic_xchg(&l->state, l->first ? SLEEP_LOCK_QUEUED : SLEEP_LOCK_HELD);
        (void)arch_atomic_xchg(&w->granted, 1u);
    } else {
        (void)arch_atomic_xchg(&l->state, SLEEP_LOCK_OPEN);
        sleep_count_late(w);
    }
    sleep_wake(w);
}

/** Put the state of `l` right after a killed waiter has left its list, under
 * the list's lock: no bit for waiters once there are none, the lock let go to
 * the rest when nobody has it, and those that ask to share it let in when
 * others share it and one of them is now first. */
static void sleep_settle(struct sleep_lock *l)
{
    if (!l->first) {
        (void)sleep_state(l, 0, SLEEP_LOCK_OPEN);
    } else if (!(l->state & SLEEP_LOCK_BUSY)) {
        sleep_pass(l);
    } else if (l->first->shared && !(l->state & SLEEP_LOCK_HELD)) {
        sleep_admit(l);
    }
}

/**
 * File `w` at the end of its lock's list, for a taker that found the lock
 * taken: 0 once filed, 1 when the lock was let go meanwhile, or stands free for
 * its waiters, and the caller took it instead, or -EINTR, with nothing filed,
 * when it is to leave at once (`sleep_leaves`). One that asks to share the
 * lock while others share it goes behind a listed waiter, so that no stream of
 * them keeps the waiter out; a lock that stands free it takes as any other
 * does. The state becomes queued before the record is filed, both under the
 * list's lock, so that a give that finds the state held finds no waiter, and
 * one that finds it queued takes the list's lock after the filing.
 */
static int sleep_enqueue(struct sleep_waiter *w)
{
    struct sleep_lock *l = w->lock;
    uint32_t irq = spin_lock_irqsave(&l->wait_lock);
    unsigned int s, to, waits;

    for (;;) {
        s = l->state;
        waits = w->shared && !l->first ? (s & SLEEP_LOCK_HELD) : (s & SLEEP_LOCK_BUSY);
        if (waits) {
            if (sleep_leaves(w)) {
                spin_unlock_irqrestore(&l->wait_lock, irq);
                return -EINTR;
            }
            to = s | SLEEP_LOCK_OPEN;
        } else {
            to = w->shared ? s + SLEEP_LOCK_SHARE : s | SLEEP_LOCK_HELD;
        }
        if (s == to || arch_atomic_cmpxchg(&l->state, s, to) == s) {
            break;
        }
    }
    if (!waits) {
        spin_unlock_irqrestore(&l->wait_lock, irq);
        return 1;
    }
    w->asked_us = timer_now_us();
    w->filed_takes = l->takes;
    w->late = 0;
    wait_queue_init(&w->wq);
    w->next = 0;
    w->prev = l->last;
    if (l->last) {
        l->last->next = w;
    } else {
        l->first = w;
    }
    l->last = w;
    spin_unlock_irqrestore(&l->wait_lock, irq);
    return 0;
}

/**
 * What the filed waiter `w` finds when it looks at its lock: 1 with the
 * lock its own, handed to it or taken free; -EINTR when it is to leave
 * (`sleep_leaves`), `w` off the list and the lock, if it was handed
 * or stood free to it, passed to the waiter behind; or 0 when another has
 * the lock, and `w` waits on. The first waiter, once it has waited
 * SLEEP_LOCK_PATIENCE_US, then asks for the handoff, as Linux's first waiter
 * sets RWSEM_FLAG_HANDOFF: it asks as it runs, so the lock handed to it
 * seldom waits for the scheduler, and no thread that takes the lock again and
 * again keeps it from a waiter for longer. One that asked to share the lock
 * never leaves. Nothing is allocated, so a leave cannot fail.
 */
static int sleep_turn(struct sleep_waiter *w)
{
    struct sleep_lock *l = w->lock;
    uint32_t irq = spin_lock_irqsave(&l->wait_lock);
    int rc = 0;

    if (sleep_leaves(w)) {
        rc = -EINTR;
        if (!w->granted) {
            sleep_unlist(w);
        } else {
            l->passed = 0;
            (void)sleep_state(l, 0, SLEEP_LOCK_HELD);
        }
        sleep_settle(l);
    } else if (w->granted) {
        rc = 1;
    } else if (sleep_lets(w)) {
        sleep_unlist(w);
        (void)arch_atomic_xchg(&l->state, l->first ? SLEEP_LOCK_QUEUED : SLEEP_LOCK_HELD);
        rc = 1;
    } else if (sleep_should_ask(w)) {
        w->asked_takes = l->takes;
        w->handoff = 1;
    }
    spin_unlock_irqrestore(&l->wait_lock, irq);
    return rc;
}

void sleep_lock_init(struct sleep_lock *l, struct sleep_lock_record *record, int flags)
{
    struct sleep_lock_record **pp;
    uint32_t irq;

#ifdef RACH2_LOCKDEP
    lockdep_init_map(&l->dep, record ? record->kind : "sleep_lock",
                     record ? &record->key : &unrecorded_key);
    l->dep_tried = 0;
#endif
    l->holder = -1;
    l->depth = 0;
    l->owner = 0;
    l->owner_cpu = 0;
    l->state = SLEEP_LOCK_FREE;
    spin_lock_init(&l->wait_lock, "sleep_lock_wait");
    l->first = 0;
    l->last = 0;
    l->taken_at = 0;
    l->taken_by_cycles = 0;
    l->timed = 0;
    l->taken_waits = 0;
    l->takes = 0;
    l->passed = 0;
    l->flags = flags;
    l->record = record;
    if (!record || *(volatile int *)&record->listed) {
        return; /* once listed a record stays, and only its first lock lists it */
    }
    irq = spin_lock_irqsave(&records_lock);
    if (!record->listed) {
        pp = &records;
        while (*pp) {
            pp = &(*pp)->next;
        }
        record->next = 0;
        record->listed = 1;
        *pp = record;
    }
    spin_unlock_irqrestore(&records_lock, irq);
}

/**
 * Spin while the holder of `w`'s lock runs (`sched_spin_on`), as Linux's
 * mutex_optimistic_spin spins on a mutex's owner before it sleeps
 * (kernel/locking/mutex.c:350-385, 613): a hold is often shorter than a sleep
 * and a wake, and the wake of a halted processor costs an interprocessor
 * interrupt, which under a hypervisor is an exit for the sender and an
 * injection for the receiver. A lock with no holder named was taken this
 * moment, which is waited for the same way, or handed to a waiter that has yet
 * to run (`passed`), which may be long. Those that share the lock are not
 * known, so whether they run is not either: a waiter spins on them for
 * SLEEP_LOCK_BLIND_US at most, as Linux's rwsem bounds the spin on its readers
 * (`rwsem_rspin_threshold`). Returns 1 when the caller should look at the lock
 * (`sleep_turn`), 0 when it should sleep. The holder's fields are read as
 * hints, which only the holder writes.
 */
static int sleep_spin(struct sleep_waiter *w)
{
    const volatile struct sleep_lock *l = w->lock;
    const struct process *owner;

    while (!sleep_may_turn(w)) {
        owner = l->owner;
        if (l->state >= SLEEP_LOCK_SHARE && timer_now_us() - w->asked_us >= SLEEP_LOCK_BLIND_US) {
            return 0;
        }
        if (l->holder == -1) {
            if (l->passed || !sched_spin_on(0, -1)) {
                return 0;
            }
        } else if (!owner || !sched_spin_on(owner, l->owner_cpu)) {
            return 0;
        }
    }
    return 1;
}

/** Make the caller, thread `me`, the holder of `l`, which it has just been
 * given or taken free, with one take. */
static void sleep_own(struct sleep_lock *l, int me)
{
    l->passed = 0;
    l->holder = me;
    l->owner = current_proc;
    l->owner_cpu = arch_cpu_id();
    if ((l->flags & SLEEP_LOCK_NS) && current_proc) {
        current_proc->ns_locks++;
    }
    l->depth = 1;
    l->timed = *(volatile int *)&sleep_lock_stat != 0;
    if (l->timed) {
        l->taken_by_cycles = timer_cycles_agree();
        l->taken_at = l->taken_by_cycles ? arch_cycles() : timer_now_us();
        l->taken_waits = current_proc ? current_proc->disk_waits : 0;
        l->takes++;
    }
    if ((l->flags & SLEEP_LOCK_FILE) && current_proc) {
        current_proc->file_locks++;
    }
}

/** File `w` and wait until it has its lock, 1, or leaves, -EINTR: spinning
 * while the holder runs and sleeping otherwise, with a look at the lock after
 * each (`sleep_turn`). A tick of `w` wakes the sleep by the thread's timer
 * (`wakeup_tick`). */
static int sleep_wait(struct sleep_waiter *w)
{
    int rc = sleep_enqueue(w);

    while (rc == 0) {
        if (!sleep_spin(w)) {
            if (w->killable) {
                (void)wq_wait_event_killable(&w->wq, sleep_may_turn, w, "__mutex_lock");
            } else {
                if (w->until != 0 && current_proc) {
                    current_proc->wakeup_tick = w->until;
                }
                (void)wq_wait_event_nointr(&w->wq, sleep_may_turn, w);
                if (w->until != 0 && current_proc) {
                    current_proc->wakeup_tick = 0;
                }
            }
        }
        rc = sleep_turn(w);
        if (rc != 0) {
            sleep_count_wait(w, rc);
        }
    }
    return rc;
}

/** Tell the checker, which knows no difference between a hold and a share,
 * that the caller asks for `l` at `caller`. */
static void sleep_note(struct sleep_lock *l, uintptr_t caller)
{
#ifdef RACH2_LOCKDEP
    lockdep_acquire(&l->dep, current_proc ? current_proc->lockdep_subclass : 0, LOCKDEP_SLEEPING,
                    caller);
    if (current_proc) {
        current_proc->lockdep_subclass = 0;
    }
#endif
    (void)l;
    (void)caller;
}

/**
 * Take `l` for `sleep_lock_take` or, `killable`, for
 * `sleep_lock_take_killable`, or until the tick `until`, not 0, for
 * `sleep_lock_take_until`, the checker told of the take at `caller`. A
 * take of a free lock is one compare-and-exchange of `state` and passes no
 * spinlock. A take of a held one waits on the lock's list (`sleep_wait`). Only
 * the holder writes `holder` and `depth`, so a thread that reads itself as
 * the holder is the holder, and the holder fields are its own until its last
 * give. 0 with `l` held, or -EINTR without it.
 */
static int sleep_take(struct sleep_lock *l, int killable, uint64_t until, uintptr_t caller)
{
    int me = sleep_caller();
    struct sleep_waiter w;
    int rc;

    (void)caller;
    if (l->holder == me && l->depth > 0) {
        l->depth++;
        return 0;
    }
    sleep_note(l, caller);
    w.lock = l;
    w.granted = 0;
    w.shared = 0;
    w.handoff = 0;
    w.killable = killable && current_proc;
    w.until = until;
    rc = arch_atomic_cmpxchg(&l->state, SLEEP_LOCK_FREE, SLEEP_LOCK_HELD) == SLEEP_LOCK_FREE
             ? 1
             : sleep_wait(&w);
    if (rc < 0) {
#ifdef RACH2_LOCKDEP
        lockdep_release(&l->dep, caller);
#endif
        return -EINTR;
    }
    sleep_own(l, me);
    return 0;
}

void sleep_lock_take(struct sleep_lock *l)
{
    (void)sleep_take(l, 0, 0, DEP_CALLER);
}

int sleep_lock_take_killable(struct sleep_lock *l)
{
    return sleep_take(l, 1, 0, DEP_CALLER);
}

int sleep_lock_take_until(struct sleep_lock *l, uint64_t until)
{
    return sleep_take(l, 0, until, DEP_CALLER) == 0 ? 0 : -ETIMEDOUT;
}

/** A lock with no holder and no waiter, whoever shares it, is shared by one
 * exchange of `state`, retried when another's changed it meanwhile. */
void sleep_lock_share(struct sleep_lock *l)
{
    struct sleep_waiter w;
    unsigned int s;

    if (sleep_lock_held(l)) {
        l->depth++;
        return;
    }
    sleep_note(l, DEP_CALLER);
    for (s = l->state; !(s & SLEEP_LOCK_QUEUED); s = l->state) {
        if (arch_atomic_cmpxchg(&l->state, s, s + SLEEP_LOCK_SHARE) == s) {
            break;
        }
    }
    if (s & SLEEP_LOCK_QUEUED) {
        w.lock = l;
        w.granted = 0;
        w.shared = 1;
        w.handoff = 0;
        w.killable = 0;
        w.until = 0;
        (void)sleep_wait(&w);
    }
    if (current_proc) {
        current_proc->file_locks += (l->flags & SLEEP_LOCK_FILE) != 0;
        current_proc->ns_locks += (l->flags & SLEEP_LOCK_NS) != 0;
    }
}

/** The last of those that share `l`, when a waiter is listed, leaves under
 * the list's lock, so that the lock never stands free with its first waiter
 * asleep and nobody about to wake it. */
void sleep_lock_unshare(struct sleep_lock *l)
{
    unsigned int s;
    uint32_t irq;

    if (sleep_lock_held(l)) {
        sleep_lock_give(l);
        return;
    }
    if (l->state < SLEEP_LOCK_SHARE) {
        k_panic("sleeplock: a give of a lock that nobody shares");
    }
    if (current_proc) {
        current_proc->file_locks -= (l->flags & SLEEP_LOCK_FILE) != 0;
        current_proc->ns_locks -= (l->flags & SLEEP_LOCK_NS) != 0;
    }
#ifdef RACH2_LOCKDEP
    lockdep_release(&l->dep, DEP_CALLER);
#endif
    for (s = l->state; s != (SLEEP_LOCK_SHARE | SLEEP_LOCK_OPEN); s = l->state) {
        if (arch_atomic_cmpxchg(&l->state, s, s - SLEEP_LOCK_SHARE) == s) {
            return;
        }
    }
    irq = spin_lock_irqsave(&l->wait_lock);
    if (sleep_state(l, 0u - SLEEP_LOCK_SHARE, 0) == SLEEP_LOCK_OPEN) {
        sleep_pass(l);
    }
    spin_unlock_irqrestore(&l->wait_lock, irq);
}

int sleep_lock_try(struct sleep_lock *l)
{
    unsigned int s = arch_atomic_cmpxchg(&l->state, SLEEP_LOCK_FREE, SLEEP_LOCK_HELD);

    if (s == SLEEP_LOCK_OPEN) {
        uint32_t irq = spin_lock_irqsave(&l->wait_lock);

        s = arch_atomic_cmpxchg(&l->state, SLEEP_LOCK_OPEN, SLEEP_LOCK_QUEUED);
        spin_unlock_irqrestore(&l->wait_lock, irq);
        if (s != SLEEP_LOCK_OPEN) {
            return 0;
        }
    } else if (s != SLEEP_LOCK_FREE) {
        return 0;
    }
#ifdef RACH2_LOCKDEP
    l->dep_tried = 1;
#endif
    sleep_own(l, sleep_caller());
    return 1;
}

int sleep_lock_try_seen(struct sleep_lock *l)
{
    int held = sleep_lock_try(l);

#ifdef RACH2_LOCKDEP
    if (held) {
        l->dep_tried = 0;
        lockdep_acquire(&l->dep, 0, LOCKDEP_SLEEP_TRY, DEP_CALLER);
    }
#endif
    return held;
}

/** Count the hold of `l` that is ending in its record when it was timed
 * and its holder finished a disk wait during it, under the records' lock,
 * since every lock of a kind shares its record. A hold stamped by the
 * processor's counter is converted from cycles here, the one place it is
 * read, and one stamped by the clock is read from it, so that every
 * machine times its holds, as Linux's lock_stat times a hold by
 * local_clock, which falls back from the TSC where it cannot be trusted
 * (kernel/locking/lockdep.c:246-249, 350). A counter read below the stamp
 * reads 0. Its microseconds are kept in 32 bits, so a hold longer than 71
 * minutes reads short. The holder calls it before it gives `l` up. */
static void sleep_record_hold(const struct sleep_lock *l)
{
    struct sleep_lock_record *r = l->record;
    uint32_t held, irq;
    uint64_t now;

    if (!l->timed || !r || !current_proc || current_proc->disk_waits == l->taken_waits) {
        return;
    }
    if (l->taken_by_cycles) {
        now = arch_cycles();
        held = now > l->taken_at ? (uint32_t)timer_cycles_us(now - l->taken_at) : 0;
    } else {
        held = timer_now_us() - (uint32_t)l->taken_at;
    }
    irq = spin_lock_irqsave(&records_lock);
    r->crossings++;
    if (held > r->longest_us) {
        r->longest_us = held;
        r->longest_pid = current_proc->pid;
        k_memcpy(r->longest_comm, current_proc->comm, sizeof(r->longest_comm));
    }
    spin_unlock_irqrestore(&records_lock, irq);
}

/**
 * The last give frees the holder fields, then makes a held lock free by
 * one compare-and-exchange of `state`, as Linux's `__mutex_unlock_fast`
 * frees a mutex by one atomic operation, and otherwise lets the lock go to
 * its waiters (`sleep_pass`), as Linux's __mutex_unlock_slowpath wakes the
 * first waiter it finds on the lock's list (kernel/locking/mutex.c:937-956).
 */
void sleep_lock_give(struct sleep_lock *l)
{
    uint32_t irq;

    if (!sleep_lock_held(l)) {
        k_panic("sleeplock: a give by a thread that does not hold the lock");
    }
    if (l->depth > 1) {
        l->depth--;
        return;
    }
    sleep_record_hold(l);
    if ((l->flags & SLEEP_LOCK_FILE) && current_proc) {
        current_proc->file_locks--;
    }
    l->depth = 0;
    l->owner = 0;
    l->holder = -1;
    if ((l->flags & SLEEP_LOCK_NS) && current_proc) {
        current_proc->ns_locks--;
    }
#ifdef RACH2_LOCKDEP
    if (l->dep_tried) {
        l->dep_tried = 0;
    } else {
        lockdep_release(&l->dep, DEP_CALLER);
    }
#endif
    if (arch_atomic_cmpxchg(&l->state, SLEEP_LOCK_HELD, SLEEP_LOCK_FREE) != SLEEP_LOCK_HELD) {
        irq = spin_lock_irqsave(&l->wait_lock);
        sleep_pass(l);
        spin_unlock_irqrestore(&l->wait_lock, irq);
    }
}

int sleep_lock_held(const struct sleep_lock *l)
{
    return l->depth > 0 && l->holder == sleep_caller();
}

void sleep_lock_assert(const struct sleep_lock *l, const char *message)
{
    if (!sleep_lock_held(l)) {
        k_panic(message);
    }
}

const struct sleep_lock_record *sleep_lock_records(void)
{
    return records;
}
