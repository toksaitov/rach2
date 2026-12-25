#ifndef _SLEEPLOCK_H_
#define _SLEEPLOCK_H_

/*
 * The sleeping lock of a mount or a file: one holder, or any number that
 * share it to read, who may sleep while they hold it, a list of waiters, none
 * of which others keep waiting for long, and a record of the longest hold of
 * one holder that crossed a disk wait.
 *
 * A sleeping lock keeps what must stay unchanged across a sleep, such as a
 * file's block map while its blocks are read; it is held across the sleep,
 * and every other caller that wants it waits. Its state changes by atomic
 * operations, so that a take and a give with no one waiting pass no spinlock.
 */

#include "../lib/kint.h"
#include "../lib/spinlock.h"
#include "../proc/wait_queue.h"

struct sleep_lock;

/*
 * The longest hold across a disk wait of one kind of lock, such as every
 * mount's lock or every inode's, and who held it. A hold crossed a disk
 * wait when its holder finished a wait in the block layer while it held
 * the lock (`disk_waits` in process.h). The kinds are listed from
 * `sleep_lock_records`, each once, from the first lock initialised with it.
 */
struct sleep_lock_record {
    const char *kind;      /* the name a listing shows */
    uint32_t crossings;    /* holds that crossed a disk wait, modulo 2^32 */
    uint32_t longest_us;   /* the longest of them, in microseconds */
    uint32_t longest_pid;  /* its holder's thread ID */
    char longest_comm[16]; /* its holder's name, NUL-padded */
    /* The waits for the kind's locks and how they were served, counted while
     * `sleep_lock_stat` is on, modulo 2^32 (`sleep_count_wait`). */
    volatile unsigned int waits;  /* waits that ended, with the lock or killed */
    volatile unsigned int asked;  /* those whose waiter asked for the handoff */
    volatile unsigned int killed; /* those that SIGKILL ended */
    /* The most wakes of one first waiter past its patience and before it
     * asked; the most takes between an asking and its waiter's own take; and
     * the most takes by others during one wait. */
    volatile unsigned int most_late;
    volatile unsigned int most_after;
    volatile unsigned int most_passed;
    struct sleep_lock_record *next;
    int listed; /* nonzero once on the list */
#ifdef RACH2_LOCKDEP
    struct lockdep_key key; /* the checker's class of the kind's locks */
#endif
};

/* kernel.lock_stat: nonzero while the holds of the sleeping locks are
 * timed for their records, as Linux's lock_stat sysctl turns its record of
 * lock holds on (kernel/locking/lockdep.c); 0 at boot, since a stamp costs
 * each take a read of the clock. A hold counts only when this was on at its
 * take. */
extern int sleep_lock_stat;

/* A record with nothing counted yet, of the kind named `kind`. */
#ifdef RACH2_LOCKDEP
#define SLEEP_LOCK_RECORD(kind) {(kind), 0, 0, 0, {0}, 0, 0, 0, 0, 0, 0, 0, 0, {0}}
#else
#define SLEEP_LOCK_RECORD(kind) {(kind), 0, 0, 0, {0}, 0, 0, 0, 0, 0, 0, 0, 0}
#endif

/* A lock that counts in its holder's `file_locks` (process.h): a node's
 * lock and a mount's allocator lock, under which reclaim must not enter a
 * file system. */
#define SLEEP_LOCK_FILE 1

/* A mount namespace lock, counted in its holder's `ns_locks`. */
#define SLEEP_LOCK_NS 2

/* The states of a lock (`state` in `struct sleep_lock`), a bit for a lock
 * held by one, one for waiters listed, and above them the count of those that
 * share it, each SLEEP_LOCK_SHARE: free, held with no waiter, let go with
 * waiters listed and so there for the first thread that takes it, and held
 * with waiters, which makes the last give take the list's lock. A lock that is
 * shared is never held by one as well. */
#define SLEEP_LOCK_FREE   0u
#define SLEEP_LOCK_HELD   1u
#define SLEEP_LOCK_OPEN   2u
#define SLEEP_LOCK_QUEUED 3u
#define SLEEP_LOCK_SHARE  4u
/* The bits of a state in which nobody can take the lock alone. */
#define SLEEP_LOCK_BUSY   (~SLEEP_LOCK_OPEN)

/*
 * A waiter of `lock`, on its own stack, on the lock's list from the time it
 * finds the lock held until it has the lock or leaves. It sleeps on a queue
 * of its own, so that a give wakes the first waiter alone. Another thread
 * touches the record under the list's lock only, and the waiter takes that
 * lock once more before it returns (`sleep_turn`), so none touches it after.
 * It begins with the lock, which a host test's hook on the wait reads to name
 * the lock waited on (tests/host/ext2_hosttest.c `wait_kind`).
 */
struct sleep_waiter {
    struct sleep_lock *lock;
    struct sleep_waiter *next;     /* the waiter after it, or NULL */
    struct sleep_waiter *prev;     /* the waiter before it, or NULL */
    volatile unsigned int granted; /* 1 once it is handed the lock or let in, off the list */
    int shared;                    /* it asks to share the lock (`sleep_lock_share`) */
    int handoff;                   /* it asks for the next give to hand it the lock */
    uint32_t asked_us;             /* when it was filed, by `timer_now_us` */
    int killable;                  /* SIGKILL ends the wait (`sleep_lock_take_killable`) */
    uint64_t until;                /* the tick that ends it (`sleep_lock_take_until`), or 0 */
    unsigned int filed_takes;      /* the lock's `takes` when it was filed */
    unsigned int asked_takes;      /* and when it asked for the handoff */
    unsigned int late;             /* its wakes past its patience, before it asked */
    wait_queue_t wq;               /* where it alone sleeps */
};

/*
 * One lock. `holder` is the holder's thread ID, 0 for a holder before the first
 * process, and -1 when the lock is free or its new holder has not yet run;
 * `depth` counts the holder's takes. A taker that finds `state` free makes it
 * held by one compare-and-exchange and has the lock. Any other files a record
 * (`struct sleep_waiter`, on its own stack) at the end of the list from `first`
 * to `last`, under `wait_lock`. The last give of a hold lets the lock go and
 * wakes the first waiter, and the first thread to look, that waiter or one that
 * runs already, takes it: a thread that gives the lock back and asks again may
 * have it before a waiter that must first be scheduled. The first waiter, once
 * it has waited 4 ms and found the lock taken again, asks for the next give to
 * hand it over (`passed` until it runs), so that others cannot keep it waiting.
 * A killed taker takes its record off the list (`sleep_lock_take_killable`),
 * which needs no memory. A hold lasts from the first take to the last give.
 * Those that share the lock (`sleep_lock_share`) are only counted, in `state`:
 * the lock does not know who they are, so none of them may take it again, in
 * either way. One that comes while others share the lock waits behind a listed
 * waiter, so that readers that keep coming do not keep out a taker that wants
 * the lock alone; a lock that stands free it takes as any thread does. When a
 * waiter that asks to share the lock is the first and nobody holds the lock
 * alone, all listed waiters that ask to share it are let in at once. A hold
 * taken while `sleep_lock_stat` is on is `timed`: `taken_waits` and `taken_at`
 * are its start, by the holder's `disk_waits` and by `arch_cycles` where
 * `timer_cycles_agree` says the processors' counters can time it
 * (`taken_by_cycles`), and by `timer_now_us` elsewhere. Any other hold reads
 * neither, as Linux's mutex_lock reads no clock. `owner` and `owner_cpu` are
 * the holder's record and the processor it took the lock on, which a waiter
 * compares with what that processor runs, to spin while the holder runs
 * (`sched_spin_on`). The holder alone writes `holder`, `depth`, `owner`,
 * `owner_cpu` and the stamps; `state` changes by atomic operations, between
 * free and held without `wait_lock`, and under it whenever a waiter is listed
 * or being filed.
 */
struct sleep_lock {
    int holder;
    int depth;
    const struct process *volatile owner; /* the holder's record, NULL with none */
    volatile int owner_cpu;
    volatile unsigned int state; /* SLEEP_LOCK_FREE and the bits above */
    volatile int passed;         /* handed to a waiter that has yet to run */
    struct spinlock wait_lock;   /* the list's, taken with interrupts off */
    struct sleep_waiter *first;  /* the waiter the next give wakes, or NULL */
    struct sleep_waiter *last;   /* the waiter that asked last, or NULL */
    uint64_t taken_at;
    int taken_by_cycles;
    int timed; /* the hold is stamped, for its record */
    uint32_t taken_waits;
    volatile unsigned int takes;      /* the timed takes, modulo 2^32 */
    int flags;                        /* SLEEP_LOCK_FILE, SLEEP_LOCK_NS or 0 */
    struct sleep_lock_record *record; /* its kind's, or NULL */
#ifdef RACH2_LOCKDEP
    struct lockdep_map dep; /* its class: its kind's, for the checker */
    int dep_tried;          /* the hold came from `sleep_lock_try`, unseen */
#endif
};

/* Take the next sleeping lock the calling thread takes at subclass `n` of
 * its class, for the checker: a rename's second directory and the nodes
 * under its two, of one class with the first, as Linux's
 * `inode_lock_nested` names them (include/linux/fs.h). Nothing without the
 * checker. */
#ifdef RACH2_LOCKDEP
#define sleep_lock_subclass(n)                    \
    do {                                          \
        if (current_proc) {                       \
            current_proc->lockdep_subclass = (n); \
        }                                         \
    } while (0)
#else
#define sleep_lock_subclass(n) ((void)0)
#endif

/** Make `l` a free lock of the kind `record`, which may be NULL for a lock
 * whose holds are not recorded, with `flags` SLEEP_LOCK_FILE, SLEEP_LOCK_NS
 * or 0. The record is listed the first time a lock names it. */
void sleep_lock_init(struct sleep_lock *l, struct sleep_lock_record *record, int flags);

/**
 * Take `l`, spinning while its holder runs on another processor and
 * sleeping otherwise until the lock is let go; a signal does not end the
 * wait, since a waiter that retried without sleeping would never let the
 * holder run. The holder takes it again without a wait.
 * From a context that may sleep unless the caller holds `l` already.
 */
void sleep_lock_take(struct sleep_lock *l);

/**
 * `sleep_lock_take` whose wait SIGKILL ends, pending for the calling thread
 * or its process, as Linux's `mutex_lock_killable`: 0 with `l` held, or
 * -EINTR without it. A killed waiter takes its record off the lock's list,
 * so the waiters behind it keep their places, as Linux's killed waiter
 * leaves its mutex's list (kernel/locking/mutex.c:630-699); one that the
 * lock was let go to as it left passes it on and holds nothing. Leaving
 * needs no memory, so every killed waiter leaves at once. A take by the
 * holder, or with no process, never ends early. The caller tests SIGKILL
 * itself after a take that needed no wait.
 */
int sleep_lock_take_killable(struct sleep_lock *l);

/**
 * `sleep_lock_take` whose wait ends at the tick `until`, not 0: 0 with `l`
 * held, or -ETIMEDOUT without it, at once for a tick that has passed, so that
 * the take is then a try. A waiter that leaves does as a killed one of
 * `sleep_lock_take_killable`, and is counted with those.
 */
int sleep_lock_take_until(struct sleep_lock *l, uint64_t until);

/**
 * Take `l` only when nobody holds it, without a wait: 1 with `l` held, a
 * lock let go with waiters listed among them, or 0 when anyone holds it,
 * the caller too, or a give has handed it to a waiter. For a caller that
 * may not sleep or may not wait for the lock, such as reclaim, which a
 * holder of any lock may enter. The lock checker does not see the hold,
 * which orders nothing: its holder neither sleeps nor waits for another
 * lock until it gives it back. Any context but an interrupt; the hold ends
 * with `sleep_lock_give`.
 */
int sleep_lock_try(struct sleep_lock *l);

/**
 * `sleep_lock_try` for a caller that sleeps and takes other locks with `l`
 * held, by the order that a holder of `l` keeps: the lock checker sees the
 * hold, and the take, which waited for nobody, adds no order.
 */
int sleep_lock_try_seen(struct sleep_lock *l);

/**
 * Give back one take of `l`. The last wakes the first waiter, and when
 * the hold was timed (`sleep_lock_stat`) and crossed a disk wait, counts it
 * in the lock's record and keeps it there if it was the longest. Panics
 * when the caller does not hold `l`.
 */
void sleep_lock_give(struct sleep_lock *l);

/**
 * Take `l` together with any others that share it, as Linux's `down_read` takes
 * an inode's `i_rwsem` for a lookup or a listing: what the lock covers then
 * stays unchanged, and the caller changes none of it. Waits, as
 * `sleep_lock_take` does, while one thread holds `l` alone, or others share it
 * and a waiter is listed. The thread that holds `l` alone takes it once more by
 * depth, as `sleep_lock_take` does, so that a lookup under a change of the
 * directory needs no other way in. A thread that shares `l` neither shares it
 * again nor takes it, since a waiter between the two would wait for it for
 * ever. Counted in `file_locks` and `ns_locks` as a hold; its time is not
 * recorded.
 */
void sleep_lock_share(struct sleep_lock *l);

/** Give back one `sleep_lock_share` of `l` by the same thread. The last of
 * those that share it lets it go to the waiters. */
void sleep_lock_unshare(struct sleep_lock *l);

/** Whether the calling thread holds `l` alone; a thread that shares it does
 * not. */
int sleep_lock_held(const struct sleep_lock *l);

/** Panic with `message` unless the calling thread holds `l` alone. A change
 * that must be made under the lock calls it first, so that a caller without the
 * lock is found on its first change, not by a race. */
void sleep_lock_assert(const struct sleep_lock *l, const char *message);

/** The first record of the kinds of lock, in the order they were first
 * initialised; each links to the next by `next`, the last to NULL. */
const struct sleep_lock_record *sleep_lock_records(void);

#endif
