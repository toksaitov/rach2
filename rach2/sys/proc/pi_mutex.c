/*
 * pi_mutex.c: the mutex whose owner inherits its waiters' priority, by the
 * locks and the chain walk of Linux's kernel/locking/rtmutex.c (6.18.67).
 */
#include "pi_mutex.h"

#include "process.h"
#include "sched.h"
#include "../lib/kerrno.h"

/* The mutexes one walk of a chain visits at most, Linux's max_lock_depth. */
#define PI_CHAIN_MAX 1024

/** The node of a tree that `rb` is in. */
static struct pi_node *node_of(struct rb_node *rb)
{
    return rb_entry(rb, struct pi_node, rb);
}

/** File `n` in `tree` by its priority, behind its equals. */
static void node_add(struct rb_root_cached *tree, struct pi_node *n)
{
    struct rb_node **link = &tree->rb_root.rb_node, *parent = NULL;
    int first = 1;

    while (*link) {
        parent = *link;
        if (n->prio > node_of(parent)->prio) {
            link = &parent->rb_left;
        } else {
            link = &parent->rb_right;
            first = 0;
        }
    }
    rb_link_node(&n->rb, parent, link);
    if (first) {
        tree->rb_leftmost = &n->rb;
    }
    rb_insert_color(&n->rb, &tree->rb_root);
}

/** Take `n` out of `tree`, if it is in it. */
static void node_del(struct rb_root_cached *tree, struct pi_node *n)
{
    if (RB_EMPTY_NODE(&n->rb)) {
        return;
    }
    if (tree->rb_leftmost == &n->rb) {
        tree->rb_leftmost = rb_next(&n->rb);
    }
    rb_erase(&n->rb, &tree->rb_root);
    RB_CLEAR_NODE(&n->rb);
}

struct pi_waiter *pi_mutex_first(const struct pi_mutex *m)
{
    struct rb_node *rb = m->waiters.rb_leftmost;

    return rb ? rb_entry(rb, struct pi_waiter, node.rb) : NULL;
}

/** The first of what the mutexes of `task` give it, or NULL, under its
 * `pi_lock`. */
static struct pi_waiter *task_first(const process_t *task)
{
    struct rb_node *rb = task->pi_waiters.rb_leftmost;

    return rb ? rb_entry(rb, struct pi_waiter, gift.rb) : NULL;
}

/** The mutex `task` waits for, or NULL, under its `pi_lock`. */
static struct pi_mutex *task_waits_for(const process_t *task)
{
    return task->pi_blocked ? task->pi_blocked->mutex : NULL;
}

/** Give `task` the highest priority its mutexes give it now, or none, under
 * its `pi_lock`, as Linux's rt_mutex_adjust_prio. */
static void task_adjust(process_t *task)
{
    const struct pi_waiter *w = task_first(task);

    sched_set_inherited(task, w ? w->gift.prio : 0);
}

/** Put `w`, the first waiter of a mutex of `owner`, or NULL for none, among
 * what `owner` is given, under both locks. */
static void gift_add(process_t *owner, struct pi_waiter *w)
{
    if (w) {
        w->gift.prio = w->node.prio;
        node_add(&owner->pi_waiters, &w->gift);
    }
}

/** Put `m` on the list of the mutexes `owner` has, under its `pi_lock`. */
static void held_add(struct pi_mutex *m, process_t *owner)
{
    m->owner = owner;
    m->held_next = owner->pi_held;
    m->held_pprev = &owner->pi_held;
    if (m->held_next) {
        m->held_next->held_pprev = &m->held_next;
    }
    owner->pi_held = m;
}

/** Take `m` off its owner's list, under the owner's `pi_lock`. */
static void held_del(struct pi_mutex *m)
{
    *m->held_pprev = m->held_next;
    if (m->held_next) {
        m->held_next->held_pprev = m->held_pprev;
    }
    m->owner = NULL;
}

void pi_mutex_init_owned(struct pi_mutex *m, process_t *owner)
{
    spin_lock_init(&m->wait_lock, "pi_mutex");
    m->waiters.rb_root.rb_node = NULL;
    m->waiters.rb_leftmost = NULL;
    held_add(m, owner);
}

void pi_waiter_init(struct pi_waiter *w)
{
    RB_CLEAR_NODE(&w->node.rb);
    RB_CLEAR_NODE(&w->gift.rb);
    w->task = NULL;
    w->mutex = NULL;
}

/** Give `m`, which has no owner, to `task`, under its `wait_lock`. The wait of
 * `task`, if it had one, ends in the hold that makes it the owner, so that no
 * walk finds it an owner that waits for its own mutex. */
static void take(struct pi_mutex *m, process_t *task)
{
    spin_lock(&task->pi_lock);
    task->pi_blocked = NULL;
    held_add(m, task);
    gift_add(task, pi_mutex_first(m));
    task_adjust(task);
    spin_unlock(&task->pi_lock);
}

struct pi_waiter *pi_mutex_pass(struct pi_mutex *m)
{
    struct pi_waiter *w = pi_mutex_first(m);
    process_t *old = m->owner;

    if (old) {
        spin_lock(&old->pi_lock);
        held_del(m);
        if (w) {
            node_del(&old->pi_waiters, &w->gift);
            task_adjust(old);
        }
        spin_unlock(&old->pi_lock);
    }
    if (w) {
        node_del(&m->waiters, &w->node);
        take(m, w->task);
    }
    return w;
}

/**
 * Carry the priority of `task` along the chain of owners: file its wait for
 * `next` by the priority it has now, give the owner of `next` what its first
 * waiter then has, and go on with that owner if it waits too, as Linux's
 * rt_mutex_adjust_prio_chain. The caller holds no lock of the kinds above and
 * gives away its hold of `task`.
 *
 * Each step holds two locks at most and lets both go before the next, so
 * anything may have changed between two steps. A step therefore goes on only if
 * `task` still waits for `next`, whose address is compared and never followed.
 * The wait keeps the mutex: a thread leaves it under its own `pi_lock`. That
 * lock is held when the mutex's is wanted, against their order, so the mutex's
 * is only tried.
 *
 * With `w`, a wait for `m` just filed for `top`, of which `task` is the owner,
 * the walk goes on to the chain's end even where no priority changes, looking
 * for a circle, unless `m` has another owner meanwhile. -EDEADLK when the chain
 * comes back to `m` or to `top`, or is too long; else 0.
 */
static int pi_chain(process_t *task, struct pi_mutex *next, struct pi_mutex *m, struct pi_waiter *w,
                    const process_t *top)
{
    const struct pi_waiter *first = w;
    const process_t *owner = task;
    int depth, rc = 0, move = 1;

    for (depth = 0; next; depth++) {
        struct pi_waiter *wait, *was;
        struct pi_mutex *at;
        process_t *left = task;
        uint32_t flags;

        if (depth == PI_CHAIN_MAX) {
            rc = -EDEADLK;
            break;
        }
        for (;;) {
            flags = spin_lock_irqsave(&task->pi_lock);
            wait = task->pi_blocked;
            at = NULL;
            if (!wait || wait->mutex != next || (w && m->owner != owner)) {
                break;
            }
            if ((first && first != task_first(task)) || wait->node.prio == sched_priority(task)) {
                if (!w || !task_first(task)) {
                    break;
                }
                move = 0;
            }
            at = wait->mutex;
            if (spin_trylock(&at->wait_lock)) {
                break;
            }
            spin_unlock_irqrestore(&task->pi_lock, flags);
        }
        if (at && (at == m || at->owner == top)) {
            rc = -EDEADLK;
            spin_unlock(&at->wait_lock);
            at = NULL;
        }
        if (!at) {
            spin_unlock_irqrestore(&task->pi_lock, flags);
            break;
        }
        was = pi_mutex_first(at);
        if (move) {
            node_del(&at->waiters, &wait->node);
            wait->node.prio = sched_priority(task);
            node_add(&at->waiters, &wait->node);
        }
        spin_unlock(&task->pi_lock);

        /* The waiter keeps the owner: a mutex with waiters has one. */
        task = at->owner;
        proc_ref_get(task);
        spin_lock(&task->pi_lock);
        first = pi_mutex_first(at);
        if (move && (first == wait || was == wait)) {
            node_del(&task->pi_waiters, &was->gift);
            gift_add(task, pi_mutex_first(at));
            task_adjust(task);
            wait = pi_mutex_first(at);
        }
        next = task_waits_for(task);
        spin_unlock(&task->pi_lock);
        spin_unlock_irqrestore(&at->wait_lock, flags);
        proc_ref_put(left);
        if (!w && wait != first) {
            break;
        }
    }
    proc_ref_put(task);
    return rc;
}

int pi_mutex_start(struct pi_mutex *m, struct pi_waiter *w, process_t *task, uint32_t flags)
{
    struct pi_waiter *first = pi_mutex_first(m);
    process_t *owner = m->owner;
    struct pi_mutex *next;
    int rc = 0;

    if (!owner || owner == task) {
        if (!owner) {
            take(m, task);
        }
        spin_unlock_irqrestore(&m->wait_lock, flags);
        return owner ? -EDEADLK : 1;
    }
    spin_lock(&task->pi_lock);
    w->task = task;
    w->mutex = m;
    w->node.prio = sched_priority(task);
    node_add(&m->waiters, &w->node);
    task->pi_blocked = w;
    spin_unlock(&task->pi_lock);

    spin_lock(&owner->pi_lock);
    if (pi_mutex_first(m) == w) {
        if (first) {
            node_del(&owner->pi_waiters, &first->gift);
        }
        gift_add(owner, w);
        task_adjust(owner);
    }
    next = task_waits_for(owner);
    if (next) {
        proc_ref_get(owner);
    }
    spin_unlock(&owner->pi_lock);
    spin_unlock_irqrestore(&m->wait_lock, flags);
    if (next) {
        rc = pi_chain(owner, next, m, w, task);
    }
    return rc != 0 && !pi_mutex_leave(m, w) ? 1 : rc;
}

int pi_mutex_leave(struct pi_mutex *m, struct pi_waiter *w)
{
    uint32_t flags = spin_lock_irqsave(&m->wait_lock);
    struct pi_mutex *next = NULL;
    process_t *owner = m->owner;
    int first = pi_mutex_first(m) == w;

    if (RB_EMPTY_NODE(&w->node.rb)) {
        spin_unlock_irqrestore(&m->wait_lock, flags);
        return 0;
    }
    spin_lock(&w->task->pi_lock);
    node_del(&m->waiters, &w->node);
    w->task->pi_blocked = NULL;
    spin_unlock(&w->task->pi_lock);
    if (first) {
        spin_lock(&owner->pi_lock);
        node_del(&owner->pi_waiters, &w->gift);
        gift_add(owner, pi_mutex_first(m));
        task_adjust(owner);
        next = task_waits_for(owner);
        spin_unlock(&owner->pi_lock);
        if (next) {
            proc_ref_get(owner);
        }
    }
    spin_unlock_irqrestore(&m->wait_lock, flags);
    if (next) {
        (void)pi_chain(owner, next, m, NULL, w->task);
    }
    return 1;
}

void pi_mutex_adjust(process_t *task)
{
    uint32_t flags = spin_lock_irqsave(&task->pi_lock);
    struct pi_mutex *next = task_waits_for(task);

    if (next && task->pi_blocked->node.prio == sched_priority(task)) {
        next = NULL;
    }
    spin_unlock_irqrestore(&task->pi_lock, flags);
    if (next) {
        proc_ref_get(task);
        (void)pi_chain(task, next, NULL, NULL, task);
    }
}
