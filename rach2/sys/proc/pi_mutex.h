/*
 * pi_mutex.h: the mutex under a futex with priority inheritance, whose owner
 * runs at the priority of its first waiter for as long as it has the mutex, as
 * Linux's rt_mutex (kernel/locking/rtmutex.c).
 *
 * A mutex has a lock of its own, `wait_lock`, over its owner and its waiters,
 * and what a thread owns and waits for is under the thread's `pi_lock`. The
 * order is `wait_lock`, then a `pi_lock`, then the run queues' lock. Two locks
 * of one kind are never held at once: a donation that must pass on, from an
 * owner that waits itself to the owner it waits for, goes one mutex at a time
 * (`pi_chain`).
 *
 * The mutex is handed over: whoever lets it go gives it to the first waiter,
 * which owns it from then on, before it runs. So a mutex with waiters always
 * has an owner, where Linux's may stand free until the woken waiter takes it.
 */
#ifndef _PI_MUTEX_H_
#define _PI_MUTEX_H_

#include "../lib/kint.h"
#include "../lib/rbtree.h"
#include "../lib/spinlock.h"

struct process;

/* A place in a tree of waiters, the highest priority first and the older
 * first among equals, as Linux's rt_waiter_node. */
struct pi_node {
    struct rb_node rb;
    unsigned int prio; /* the priority it is filed by */
};

struct pi_mutex {
    struct spinlock wait_lock;
    /* NULL for none. It changes under `wait_lock` and under the `pi_lock` of
     * the thread that stops or begins to own the mutex. */
    struct process *owner;
    struct rb_root_cached waiters; /* the `node` of each */
    /* The links of the owner's list, `pi_held`, under its `pi_lock`. */
    struct pi_mutex *held_next, **held_pprev;
};

/* The wait of one thread for a mutex, in memory that outlives the wait. */
struct pi_waiter {
    struct pi_node node; /* under the mutex's `wait_lock` */
    /* The place of the mutex's first waiter among those of every mutex its
     * owner has, `pi_waiters`, under the owner's `pi_lock`. */
    struct pi_node gift;
    struct process *task;
    struct pi_mutex *mutex;
};

/** Make `m`, which nobody else can reach yet, a mutex of `owner`, whose
 * `pi_lock` the caller holds, with no waiter. */
void pi_mutex_init_owned(struct pi_mutex *m, struct process *owner);

/** Make `w` a waiter that waits for nothing yet. */
void pi_waiter_init(struct pi_waiter *w);

/** The first waiter of `m`, or NULL, under its `wait_lock`. */
struct pi_waiter *pi_mutex_first(const struct pi_mutex *m);

/**
 * Take `m` from its owner, if it has one, and give it to its first waiter,
 * which stops waiting, and with none leave it without an owner, under its
 * `wait_lock`. The old owner loses what this mutex gave it and keeps what its
 * others give. Returns the waiter, whose thread the caller wakes, or NULL.
 */
struct pi_waiter *pi_mutex_pass(struct pi_mutex *m);

/**
 * Give `m` to `task` when it has no owner, or else file `w` as its wait and
 * donate its priority along the chain of owners that wait themselves, as
 * Linux's rt_mutex_start_proxy_lock. The caller holds `m`'s `wait_lock`, taken
 * with `flags`, which this lets go, and a count that keeps `m`. 1 when `task`
 * owns `m`; 0 when it waits, though it may have been given `m` by now; or
 * -EDEADLK, with no wait left, when `task` owned `m` already, or when the chain
 * comes back to it or is longer than PI_CHAIN_MAX.
 */
int pi_mutex_start(struct pi_mutex *m, struct pi_waiter *w, struct process *task, uint32_t flags);

/**
 * End the wait `w` for `m`, and take what it gave back from the owner and
 * along the chain. 1 when it was still waiting, or 0 when it waited no more,
 * its thread having been given the mutex. Whoever gave it is done with `w`
 * once this returns. The caller holds a count that keeps `m`.
 */
int pi_mutex_leave(struct pi_mutex *m, struct pi_waiter *w);

/** Pass on the base priority of `task`, already stored, to the owner of the
 * mutex it waits for, if any, and along the chain, as Linux's
 * rt_mutex_adjust_pi. The caller holds none of the locks above and a hold of
 * `task`. */
void pi_mutex_adjust(struct process *task);

#endif /* _PI_MUTEX_H_ */
