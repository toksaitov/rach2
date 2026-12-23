/*
 * process.c: indexed process records, their list lock and references, user
 * counts, active timers and reparenting.
 */
#include "process.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../fs/fd.h"
#include "../fs/pathbuf.h"
#include "../panic.h"
#include "../mm/kheap.h"
#include "../lib/kirq.h"
#include "../lib/spinlock.h"
#include "../lib/lockdep.h"
#include "../lib/refcount.h"
#include "../lib/rbtree.h"
#include "sched.h"
#include "smp.h"
#include "tgroup.h"
#include "ptrace.h"
#include "seccomp.h"
#include "../hrtimer.h"
#include "../rtc.h"
#include "../timer.h"
#include "ns.h"
#include "../tty/tty.h"
#include "../io/timerfd.h"
#include "pidfd.h"
#include "proc_hooks.h"

process_t *proc_list;
process_t *proc_idle;
static process_t *proc_tail; /* the last record of proc_list */

/* The pid hash doubles before its load exceeds one record per bucket. The
 * hashes by process group and by session have as many buckets and come in
 * the same allocation, after it: they keep the ids that groups and
 * sessions hold, as Linux's struct pid keeps its tasks by type, so that
 * neither the allocator nor setsid walks every record. The hashes by parent
 * and by tracer follow them, and keep each chain in the order its records
 * took their key, so that a wait looks at its own children and tracees
 * alone, as Linux's do_wait walks `children` and `ptraced`
 * (kernel/exit.c:1488-1530), and not at every record of the system. */
static process_t **pid_table;
static process_t **pgid_table;
static process_t **sid_table;
static process_t **ppid_table;
static process_t **tracer_table;
static uint32_t pid_capacity, pid_records;

/* The five hashes' one allocation, whose header the lookup without a lock
 * reads (`get_process_ref`): the `pid_table` and `pid_capacity` of the
 * same growth in one pointer, so that a reader never pairs a table with
 * another's width. A growth frees the old one a grace period later. */
struct pid_index {
    struct rcu_head rcu; /* first, so that the callback's head is the block */
    process_t **pid;
    uint32_t capacity;
};
static struct pid_index *volatile pid_index;

/* Odd while a writer moves records of the pid index from one chain to
 * another, by a growth or an exchange of ids, and counted up at the start
 * and at the end of each: a lookup without a lock begins once it is even, and
 * walks again when it found nothing and the count has changed
 * (`pid_walk_begin`, `pid_walk_again`). Between the two a writer looks nothing
 * up and takes no lock, since a lookup that waits for the end may hold it. */
static volatile uint32_t pid_seq;

/* The list lock (process.h). */
static struct spinlock tasklist_lock = SPINLOCK_INIT_NAMED("tasklist_lock");
#define USER_BUCKETS 256
struct proc_user_count {
    uint32_t uid;
    uint32_t records; /* allocated records, including forks in build and zombies */
    struct proc_user_count *next;
};
static struct proc_user_count *user_table[USER_BUCKETS];
/* Guards the table and every count in it, as Linux's uidhash_lock
 * (kernel/user.c). */
static struct spinlock user_lock = SPINLOCK_INIT_NAMED("user_lock");
/* The lock of every record's real-time timer (`alarm_end` and what goes with
 * it), which the timer's function takes. Under it are taken the lock of a
 * processor's tree of timers and that of the tick's signals, below. */
static struct spinlock alarm_lock = SPINLOCK_INIT_NAMED("alarm");
/* The records with signals of the tick to post (`proc_tick_signal`), and
 * whether any has some; no other lock is taken under the list's. */
static process_t *tick_post_head;
static volatile int tick_posts_due;
static struct spinlock tick_post_lock = SPINLOCK_INIT_NAMED("tick_post");
static uint32_t work_count[2];

uint32_t tasklist_read_lock(void)
{
    return spin_lock_irqsave(&tasklist_lock);
}

void tasklist_read_unlock(uint32_t flags)
{
    spin_unlock_irqrestore(&tasklist_lock, flags);
}

uint32_t tasklist_write_lock(void)
{
    return spin_lock_irqsave(&tasklist_lock);
}

void tasklist_write_unlock(uint32_t flags)
{
    spin_unlock_irqrestore(&tasklist_lock, flags);
}

/* The caller of the function this stands in, for the lock-order checker. */
#define INDEX_CALLER ((uintptr_t)(const char *)__builtin_return_address(0))

/** Begin or end a move of records between chains of the pid index, under
 * the list lock as a writer (`pid_seq`). */
static void pid_move(void)
{
    k_barrier();
    pid_seq++;
    k_barrier();
}

/** Read one process-index work counter. */
uint32_t proc_work_count(unsigned int index)
{
    return index < 2 ? work_count[index] : 0;
}

/** Remove an indexed record before changing its pid or freeing it. */
static void pid_remove(process_t *p)
{
    process_t **link = &pid_table[p->pid & (pid_capacity - 1)];

    while (*link != p) {
        work_count[0]++;
        link = &(*link)->pid_next;
    }
    work_count[0]++;
    *link = p->pid_next;
}

/** Insert a record in an allocated pid bucket. */
static void pid_insert(process_t *p)
{
    uint32_t slot = p->pid & (pid_capacity - 1);

    p->pid_next = pid_table[slot];
    k_barrier();
    pid_table[slot] = p;
}

/** The number of `p` in its PID namespace of level `level`: the kernel's id
 * at 0, which is the first namespace's. */
static uint32_t level_number(const process_t *p, uint32_t level)
{
    return level == 0 ? p->pid : p->nspid[level];
}

/** The record whose place in a tree of level `level` is `n`. */
static process_t *order_record(struct rb_node *n, uint32_t level)
{
    return rb_entry(n - level, process_t, pid_order);
}

process_t *pid_order_from(const struct pidns *ns, uint32_t nr)
{
    struct rb_node *n = ns->pids.rb_node;
    process_t *best = NULL;

    lockdep_assert_held(&tasklist_lock);
    while (n) {
        process_t *p = order_record(n, ns->level);

        if (level_number(p, ns->level) >= nr) {
            best = p;
            n = n->rb_left;
        } else {
            n = n->rb_right;
        }
    }
    return best;
}

process_t *pid_order_next(const struct pidns *ns, const process_t *p)
{
    struct rb_node *n = rb_next(&p->pid_order[ns->level]);

    lockdep_assert_held(&tasklist_lock);
    return n ? order_record(n, ns->level) : NULL;
}

void pid_order_add(struct pidns *ns, process_t *p)
{
    struct rb_node **link = &ns->pids.rb_node, *parent = NULL;
    uint32_t nr = level_number(p, ns->level);

    while (*link) {
        parent = *link;
        link = nr < level_number(order_record(parent, ns->level), ns->level) ? &parent->rb_left
                                                                             : &parent->rb_right;
    }
    rb_link_node(&p->pid_order[ns->level], parent, link);
    rb_insert_color(&p->pid_order[ns->level], &ns->pids);
}

void pid_order_del(struct pidns *ns, process_t *p)
{
    rb_erase(&p->pid_order[ns->level], &ns->pids);
}

/** Insert a record in the buckets of its process group and its session. */
static void group_insert(process_t *p)
{
    uint32_t g = p->pgid & (pid_capacity - 1);
    uint32_t s = p->sid & (pid_capacity - 1);

    p->pgid_next = pgid_table[g];
    pgid_table[g] = p;
    p->sid_next = sid_table[s];
    sid_table[s] = p;
}

/** Remove an indexed record before changing its group or session or
 * freeing it. */
static void group_remove(process_t *p)
{
    process_t **link = &pgid_table[p->pgid & (pid_capacity - 1)];

    while (*link != p) {
        link = &(*link)->pgid_next;
    }
    *link = p->pgid_next;
    link = &sid_table[p->sid & (pid_capacity - 1)];
    while (*link != p) {
        link = &(*link)->sid_next;
    }
    *link = p->sid_next;
}

/* The indexes by key, by parent and by tracer, and the list of each
 * process's threads, which shares their chains' code. */
#define KEY_PARENT 0
#define KEY_TRACER 1
#define KEY_GROUP  2

/** The key of `p` in the index `index`: its tracer, or the parent of a
 * process's leader, since a wait looks for leaders alone among its
 * children, as Linux's `children` list holds leaders alone. */
static uint32_t key_of(const process_t *p, int index)
{
    if (index == KEY_TRACER) {
        return p->tracer;
    }
    return p->pid == p->tgid ? p->parent_pid : 0;
}

/** The links of `p` in the index `index`. */
static struct proc_link *key_link(process_t *p, int index)
{
    if (index == KEY_GROUP) {
        return &p->group_link;
    }
    return index == KEY_TRACER ? &p->tracer_link : &p->ppid_link;
}

/** The head of the chain of `key` in the index `index`. */
static process_t **key_head(uint32_t key, int index)
{
    process_t **table = index == KEY_TRACER ? tracer_table : ppid_table;

    return &table[key & (pid_capacity - 1)];
}

/** Put `p` at the end of the chain at `head`, by its links of `index`. A
 * record in a chain has a back link; one in none has NULL there. */
static void chain_append(process_t **head, process_t *p, int index)
{
    struct proc_link *l = key_link(p, index);

    l->next = NULL;
    if (*head == NULL) {
        l->prev = p;
        *head = p;
        return;
    }
    l->prev = key_link(*head, index)->prev;
    k_barrier(); /* a walk under RCU finds the record whole */
    key_link(l->prev, index)->next = p;
    key_link(*head, index)->prev = p;
}

/** Put `p` at the end of its key's chain in the index `index`; a record
 * whose key is 0 is in no chain. */
static void key_insert(process_t *p, int index)
{
    uint32_t key = key_of(p, index);
    struct proc_link *l = key_link(p, index);

    l->next = NULL;
    l->prev = NULL;
    if (key != 0) {
        chain_append(key_head(key, index), p, index);
    }
}

/** Take `p` out of the chain at `head`, by its links of `index`. Its link to
 * the next record stays, for a walk under RCU that stands on it. */
static void chain_unlink(process_t **head, process_t *p, int index)
{
    struct proc_link *l = key_link(p, index);

    if (*head == p) {
        *head = l->next;
    } else {
        key_link(l->prev, index)->next = l->next;
    }
    if (l->next) {
        key_link(l->next, index)->prev = l->prev;
    } else if (*head) {
        key_link(*head, index)->prev = l->prev;
    }
    l->prev = NULL;
}

/** Take `p` out of its key's chain in the index `index`, before its key
 * changes or it is freed. */
static void key_remove(process_t *p, int index)
{
    uint32_t key = key_of(p, index);

    if (key != 0) {
        chain_unlink(key_head(key, index), p, index);
    }
}

/** Give the thread `to` the place the leader `from` had in the index by
 * parent, once the two have exchanged their ids and `to` leads, as Linux
 * 6.12.115's de_thread moves the leader's place in its parent's `children`
 * to the thread (`list_replace_init`, fs/exec.c:1123); `to` is in no chain
 * of that index. */
static void key_hand(process_t *from, process_t *to)
{
    uint32_t key = from->parent_pid;
    struct proc_link *f = key_link(from, KEY_PARENT);
    struct proc_link *t = key_link(to, KEY_PARENT);
    process_t **head;

    if (key == 0 || to->parent_pid != key) {
        if (key != 0) {
            chain_unlink(key_head(key, KEY_PARENT), from, KEY_PARENT);
        }
        key_insert(to, KEY_PARENT);
        return;
    }
    head = key_head(key, KEY_PARENT);
    t->next = f->next;
    t->prev = f->prev == from ? to : f->prev;
    if (*head == from) {
        *head = to;
    } else {
        key_link(f->prev, KEY_PARENT)->next = to;
    }
    if (f->next) {
        key_link(f->next, KEY_PARENT)->prev = to;
    } else {
        key_link(*head, KEY_PARENT)->prev = to;
    }
    f->next = NULL;
    f->prev = NULL;
}

/** `proc_set_parent` for a caller that holds the list lock. */
static void set_parent(process_t *p, uint32_t ppid)
{
    key_remove(p, KEY_PARENT);
    p->parent_pid = ppid;
    key_insert(p, KEY_PARENT);
}

void proc_set_parent(process_t *p, uint32_t ppid)
{
    uint32_t flags = tasklist_write_lock();

    set_parent(p, ppid);
    tasklist_write_unlock(flags);
}

void proc_share_parent(process_t *p, const process_t *with)
{
    uint32_t flags = tasklist_write_lock();

    set_parent(p, with->parent_pid);
    tasklist_write_unlock(flags);
}

void proc_set_tracer_locked(process_t *p, uint32_t tgid)
{
    lockdep_assert_held(&tasklist_lock);
    key_remove(p, KEY_TRACER);
    p->tracer = tgid;
    key_insert(p, KEY_TRACER);
}

void proc_set_tracer(process_t *p, uint32_t tgid)
{
    uint32_t flags = tasklist_write_lock();

    proc_set_tracer_locked(p, tgid);
    tasklist_write_unlock(flags);
}

process_t *proc_children(uint32_t ppid)
{
    lockdep_assert_held_at(&tasklist_lock, INDEX_CALLER);
    return ppid != 0 && pid_capacity != 0 ? *key_head(ppid, KEY_PARENT) : NULL;
}

process_t *proc_tracees(uint32_t tgid)
{
    lockdep_assert_held_at(&tasklist_lock, INDEX_CALLER);
    return tgid != 0 && pid_capacity != 0 ? *key_head(tgid, KEY_TRACER) : NULL;
}

uint32_t proc_records(void)
{
    return *(volatile uint32_t *)&pid_records;
}

void proc_share_group(process_t *p, const process_t *with)
{
    uint32_t flags = tasklist_write_lock();

    group_remove(p);
    p->sid = with->sid;
    p->pgid = with->pgid;
    p->pgrp_serial = with->pgrp_serial;
    group_insert(p);
    if (p->tg != with->tg) {
        p->tg->tty_detached = with->tg->tty_detached;
    }
    tasklist_write_unlock(flags);
}

void proc_set_group_all(struct tgroup *tg, uint32_t sid, uint32_t pgid, uint64_t serial)
{
    process_t *t;

    lockdep_assert_held(&tasklist_lock);
    tgroup_for_each(t, tg)
    {
        group_remove(t);
        t->sid = sid;
        t->pgid = pgid;
        t->pgrp_serial = serial;
        group_insert(t);
    }
}

process_t *proc_group_member(uint32_t pgid, const process_t *after)
{
    process_t *p = NULL;

    lockdep_assert_held_at(&tasklist_lock, INDEX_CALLER);
    if (after) {
        p = after->pgid_next;
    } else if (pid_capacity) {
        p = pgid_table[pgid & (pid_capacity - 1)];
    }
    while (p && p->pgid != pgid) {
        p = p->pgid_next;
    }
    return p;
}

int proc_group_held(uint32_t id, int sessions, int unused)
{
    const process_t *p;

    lockdep_assert_held_at(&tasklist_lock, INDEX_CALLER);
    if (!pid_capacity) {
        return 0;
    }
    for (p = pgid_table[id & (pid_capacity - 1)]; p; p = p->pgid_next) {
        if (p->pgid == id && (unused || p->state != PROC_UNUSED)) {
            return 1;
        }
    }
    for (p = sessions ? sid_table[id & (pid_capacity - 1)] : NULL; p; p = p->sid_next) {
        if (p->sid == id && (unused || p->state != PROC_UNUSED)) {
            return 1;
        }
    }
    return 0;
}

/** Free a pid index a growth replaced, a grace period after it: its `rcu`
 * is its first member, so `head` is the block. */
static void pid_index_free(struct rcu_head *head)
{
    kfree(head);
}

/** Grow the pid index for one more record; -1 leaves the old index intact.
 * The chains by parent and by tracer move whole, in their order. The old
 * index is freed a grace period later, since a lookup without a lock may
 * still walk it (`get_process_ref`). Another growth meanwhile, which has
 * made the index as large, leaves nothing to do. */
static int pid_reserve(void)
{
    process_t **table, **old;
    process_t *p, *next;
    struct pid_index *index_new, *index_old;
    uint32_t flags, i, old_capacity = *(volatile uint32_t *)&pid_capacity;
    uint32_t capacity = old_capacity != 0 ? old_capacity * 2 : 64;
    int index;

    if (proc_records() < old_capacity) {
        return 0;
    }
    if (capacity <= old_capacity ||
        capacity > (uint32_t)((~(size_t)0 - sizeof(*index_new)) / (5 * sizeof(*table)))) {
        return -1;
    }
    index_new = kzalloc(sizeof(*index_new) + 5 * capacity * sizeof(*table));
    if (!index_new) {
        return -1;
    }
    table = (process_t **)(index_new + 1);
    index_new->pid = table;
    index_new->capacity = capacity;
    flags = tasklist_write_lock();
    if (pid_capacity >= capacity) {
        tasklist_write_unlock(flags);
        kfree(index_new);
        return 0;
    }
    index_old = pid_index;
    pid_move();
    old = pid_table;
    pid_table = table;
    pgid_table = table + capacity;
    sid_table = table + 2 * capacity;
    ppid_table = table + 3 * capacity;
    tracer_table = table + 4 * capacity;
    pid_capacity = capacity;
    proc_for_each(p)
    {
        work_count[0]++;
        pid_insert(p);
        group_insert(p);
    }
    for (index = KEY_PARENT; old && index <= KEY_TRACER; index++) {
        for (i = 0; i < old_capacity; i++) {
            for (p = old[(3u + (uint32_t)index) * old_capacity + i]; p; p = next) {
                next = key_link(p, index)->next;
                key_insert(p, index);
            }
        }
    }
    pid_index = index_new;
    pid_move();
    tasklist_write_unlock(flags);
    if (index_old) {
        call_rcu(&index_old->rcu, pid_index_free);
    }
    return 0;
}

/** Exchange the kernel and namespace thread ids of `a` and `b` from the
 * same PID namespace, with the `serial` of each id's lifetime, and the
 * leader's place with them, in one hold of the list lock, as Linux
 * 6.12.115's de_thread exchanges the whole PID objects and the leaders
 * (fs/exec.c:1112-1139). Neither allocation nor namespace counts change. The
 * report of a stop or a continue, which the leader's record keeps, moves in
 * the same hold: a parent that looked between the two found a leader with
 * nothing to report, and nobody woke it again. The signal lock, which whoever
 * writes the report holds, is taken before the move begins (`pid_seq`). */
void proc_exchange_pids(process_t *a, process_t *b)
{
    uint32_t pid = a->pid;
    uint64_t serial = a->serial;
    uint32_t flags = tasklist_write_lock(), irq = signal_state_lock();
    process_t *led = key_of(a, KEY_PARENT) != 0 ? a : key_of(b, KEY_PARENT) != 0 ? b : NULL;
    struct pidns *ns;
    uint32_t i;

    pid_move();
    for (ns = proc_pidns(a); ns; ns = ns->parent) {
        pid_order_del(ns, a);
        pid_order_del(ns, b);
    }
    pid_remove(a);
    pid_remove(b);
    a->pid = b->pid;
    b->pid = pid;
    a->serial = b->serial;
    b->serial = serial;
    for (i = 0; i < NS_LEVELS; i++) {
        pid = a->nspid[i];
        a->nspid[i] = b->nspid[i];
        b->nspid[i] = pid;
    }
    pid_insert(a);
    pid_insert(b);
    for (ns = proc_pidns(a); ns; ns = ns->parent) {
        pid_order_add(ns, a);
        pid_order_add(ns, b);
    }
    if (led != NULL && key_of(led, KEY_PARENT) == 0) {
        key_hand(led, led == a ? b : a);
    }
    if (a->tg == b->tg && a->tg->leader == b) {
        a->tg->leader = a;
        a->jc_status = b->jc_status;
        k_barrier(); /* `proc_pid_gone` reads the state first */
        b->state = PROC_UNUSED;
    }
    pid_move();
    signal_state_unlock(irq);
    tasklist_write_unlock(flags);
}

/** Drop one record from the count `u`, NULL for none: the count to free when
 * that was its last, off its bucket, or NULL. The caller holds
 * `user_lock`. */
static struct proc_user_count *user_drop(struct proc_user_count *u)
{
    struct proc_user_count **link;

    if (!u || --u->records != 0) {
        return NULL;
    }
    link = &user_table[u->uid & (USER_BUCKETS - 1)];
    while (*link != u) {
        work_count[1]++;
        link = &(*link)->next;
    }
    work_count[1]++;
    *link = u->next;
    return u;
}

/** Release one user's count, deleting its bucket entry at the last record. */
static void user_put(struct proc_user_count *u)
{
    uint32_t flags = spin_lock_irqsave(&user_lock);

    u = user_drop(u);
    spin_unlock_irqrestore(&user_lock, flags);
    kfree(u);
}

/** Move a record to the new real user, allocating its count if needed. The
 * new count is made before the lock is taken, and freed when the user has
 * one, as Linux's alloc_uid makes it (kernel/user.c). */
int proc_charge_user(process_t *p, uint32_t uid)
{
    struct proc_user_count *u, *fresh, *gone;
    uint32_t flags, slot = uid & (USER_BUCKETS - 1);

    if (p->user_count && p->user_count->uid == uid) {
        return 0;
    }
    fresh = kzalloc(sizeof(*fresh));
    if (!fresh) {
        return -1;
    }
    flags = spin_lock_irqsave(&user_lock);
    for (u = user_table[slot]; u; u = u->next) {
        work_count[1]++;
        if (u->uid == uid) {
            break;
        }
    }
    if (!u) {
        u = fresh;
        fresh = NULL;
        u->uid = uid;
        u->next = user_table[slot];
        user_table[slot] = u;
    }
    u->records++;
    gone = user_drop(p->user_count);
    p->user_count = u;
    spin_unlock_irqrestore(&user_lock, flags);
    kfree(fresh);
    kfree(gone);
    return 0;
}

/** Read the number of records charged to this record's real user. */
uint32_t proc_user_records(const process_t *p)
{
    uint32_t n, flags = spin_lock_irqsave(&user_lock);

    work_count[1]++;
    n = p->user_count ? p->user_count->records : 0;
    spin_unlock_irqrestore(&user_lock, flags);
    return n;
}

/* A tick from this one on is past what nanoseconds since boot hold. */
#define SLEEP_TICKS_MAX ((uint64_t)1 << 41)

/**
 * Start `p`'s timer for the end of its timed wait on this processor: its time
 * of the monotonic clock (`wakeup_ns`), or its tick (`timer_tick_at`) when it
 * has none. A wait whose time comes after its tick, as a poll's does by its
 * slack, may end at any interrupt of the timer from that tick on and asks
 * for one of its own only at its time, as Linux's schedule_hrtimeout_range
 * has it. Where only ticks interrupt, the tick meant may come a little before
 * its computed time, so any from half a tick before it on may end the wait.
 * `again`, for a timer that ran before the wait's end, leaves it that end
 * alone; its caller holds the thread's own lock, and the switch away, which
 * starts the timer under the run queues' lock, may do so at the same moment
 * for the same end: the timer goes into one processor's tree at a time.
 */
static void sleep_timer_start(process_t *p, int again)
{
    int64_t ns = p->wakeup_ns, from = ns;

    if (ns == 0) {
        ns = from = timer_tick_at(p->wakeup_tick);
    } else if (!again && p->wakeup_tick < SLEEP_TICKS_MAX &&
               (int64_t)(p->wakeup_tick * TICK_NS) < ns) {
        from = (int64_t)(p->wakeup_tick * TICK_NS);
    }
    if (!timer_wakes_between()) {
        from -= TICK_NS / 2;
    }
    hrtimer_start_range(&p->sleep_timer, from, ns - from);
}

void proc_timer_update(process_t *p)
{
    if (p->state == PROC_BLOCKED && p->wakeup_tick != 0) {
        p->sleep_timed = 1;
        sleep_timer_start(p, 0);
    } else if (p->sleep_timed) {
        p->sleep_timed = 0;
        (void)hrtimer_try_to_cancel(&p->sleep_timer);
    }
}

/**
 * Wake `p` if it is in a timed wait whose end has come: its tick, its time of
 * the monotonic clock, or a step of real time it must count again from; start
 * its timer again if the end is still to come. Returns the processor to
 * interrupt, or -1. The caller holds the lock of `p` (`pi_lock`).
 *
 * A timer's function that waited for the lock may find another wait than the
 * one it was started for, since the thread may have left that one and begun
 * the next, so the deadline tested is the one the thread has now. Linux's
 * callback never reaches a sleeper's next sleep, which waits for it
 * (`hrtimer_cancel` in `do_nanosleep`, kernel/time/hrtimer.c:2096, 1501-1512).
 *
 * A wait whose time of the monotonic clock has come, with no step of real
 * time since it was counted, is marked expired (`wakeup_fired`), the step
 * count read after the clock, whatever woke it, so that a step after the wake
 * does not revive it. The time is read once, and the record is the time
 * tested: a new wait sets its time and clears the record only under the
 * thread's lock (`proc_wait_set`), and accepts a record only of its own time.
 */
static int sleep_wake(process_t *p)
{
    int64_t ns = p->wakeup_ns, late;
    uint64_t now;
    int stepped;

    if (p->state != PROC_BLOCKED || p->wakeup_tick == 0) {
        return -1;
    }
    late = ns != 0 ? rtc_monotonic_ns() - ns : -1;
    stepped = p->rt_steps != 0 && p->rt_steps != rtc_step_count();
    if (late >= 0 && !stepped) {
        p->wakeup_fired = ns;
    }
    now = tick_count();
    if (now >= p->wakeup_tick) {
        return sched_wake_due_locked(p, now);
    }
    if (late < 0 && !stepped) {
        sleep_timer_start(p, 1);
        return -1;
    }
    return sched_wake_time_locked(p, late);
}

/** The function of a thread's timer: end its timed wait, as Linux's
 * hrtimer_wakeup and process_timeout do. The record stays while it runs, since
 * `proc_free_parts` waits for it. */
static void sleep_timer_run(struct hrtimer *timer)
{
    process_t *p = (process_t *)(void *)((char *)timer - offsetof(process_t, sleep_timer));
    uint32_t flags = spin_lock_irqsave(&p->pi_lock);
    int kick = sleep_wake(p);

    spin_unlock_irqrestore(&p->pi_lock, flags);
    if (kick >= 0) {
        sched_kick_cpus((uint64_t)1 << kick);
    }
}

/* The step count of real time that `proc_clock_look` last walked for. */
static volatile uint32_t steps_seen = 1;

/** The count is stored before the walk, so that a step during it brings
 * another. A wait sets `rt_steps`, marks its thread blocked and reads the count
 * once more before it gives up the processor, so one that the walk passed
 * before it was blocked finds the count moved on itself. */
void proc_clock_look(void)
{
    uint32_t steps = rtc_step_count(), flags, held;
    uint64_t kicks = 0;
    process_t *p;
    int kick;

    if (steps_seen == steps) {
        return;
    }
    steps_seen = steps;
    flags = tasklist_read_lock();
    for (p = proc_list; p; p = p->next) {
        if (p->rt_steps == 0 || p->rt_steps == steps) {
            continue;
        }
        held = spin_lock_irqsave(&p->pi_lock);
        kick = sleep_wake(p);
        spin_unlock_irqrestore(&p->pi_lock, held);
        if (kick >= 0) {
            kicks |= (uint64_t)1 << kick;
        }
    }
    tasklist_read_unlock(flags);
    sched_kick_cpus(kicks);
}

/** Take `p` off the list of the tick's signals and return the signals it
 * had waiting; the caller holds `tick_post_lock`. */
static uint32_t tick_post_unlink(process_t *p)
{
    process_t **link = &tick_post_head;
    uint32_t sigs = p->tick_sigs;

    if (!p->tick_post_linked) {
        return 0;
    }
    while (*link && *link != p) {
        link = &(*link)->tick_post_next;
    }
    if (*link) {
        *link = p->tick_post_next;
    }
    p->tick_post_next = NULL;
    p->tick_post_linked = 0;
    p->tick_sigs = 0;
    if (!tick_post_head) {
        tick_posts_due = 0;
    }
    return sigs;
}

void proc_tick_signal(process_t *p, int signo)
{
    uint32_t flags = spin_lock_irqsave(&tick_post_lock);

    if (!p->tick_post_linked) {
        p->tick_post_next = tick_post_head;
        tick_post_head = p;
        p->tick_post_linked = 1;
    }
    p->tick_sigs |= 1u << signo;
    proc_work_set(p, WORK_SIGNAL);
    tick_posts_due = 1;
    spin_unlock_irqrestore(&tick_post_lock, flags);
}

int proc_tick_signals_due(void)
{
    return tick_posts_due;
}

/* The latest time a real-time timer waits for, the last the clock counts. */
#define ALARM_END_MAX (((uint64_t)1 << 63) - 1u)

/** Have `p`'s real-time timer due at `end`, or stopped for 0. `alarm_lock` is
 * held. A function of the timer that is running then waits for that lock and
 * finds the time given here. */
static void alarm_start(process_t *p, uint64_t end)
{
    p->alarm_end = end;
    if (end != 0) {
        hrtimer_start(&p->alarm_timer, (int64_t)end);
    } else {
        (void)hrtimer_try_to_cancel(&p->alarm_timer);
    }
}

/** The function of a process's real-time timer: mark its SIGALRM for a holder
 * of the big lock (`proc_tick_signal`), since a signal is posted under that
 * lock. The timer counts as due (`alarm_due`) until it is posted. A timer set
 * anew or stopped while its function waited for the lock is taken as it is
 * now. The record stays while this runs, since `proc_free_parts` waits
 * for it. */
static void alarm_run(struct hrtimer *timer)
{
    process_t *p = (process_t *)(void *)((char *)timer - offsetof(process_t, alarm_timer));
    uint32_t flags = spin_lock_irqsave(&alarm_lock);

    if (p->alarm_end != 0 && !p->alarm_due) {
        if ((uint64_t)rtc_monotonic_ns() >= p->alarm_end) {
            p->alarm_due = 1;
            proc_tick_signal(p, SIGALRM);
        } else {
            alarm_start(p, p->alarm_end);
        }
    }
    spin_unlock_irqrestore(&alarm_lock, flags);
}

/** Take back the SIGALRM that `p`'s timer marked and no holder of the big lock
 * has posted yet; whether there was one. `alarm_lock` is held. */
static int alarm_unmark(process_t *p)
{
    if (!p->alarm_due) {
        return 0;
    }
    p->alarm_due = 0;
    spin_lock(&tick_post_lock);
    p->tick_sigs &= ~(1u << SIGALRM);
    if (!p->tick_sigs) {
        (void)tick_post_unlink(p);
    }
    spin_unlock(&tick_post_lock);
    return 1;
}

void proc_alarm_set_ns(process_t *p, uint64_t ns, uint64_t interval)
{
    uint64_t now = (uint64_t)rtc_monotonic_ns();
    uint32_t flags = spin_lock_irqsave(&alarm_lock);
    int marked = alarm_unmark(p);

    p->alarm_interval = ns != 0 ? interval : 0;
    alarm_start(p, ns == 0 ? 0 : ns > ALARM_END_MAX - now ? ALARM_END_MAX : now + ns);
    spin_unlock_irqrestore(&alarm_lock, flags);
    if (marked) {
        signal_post(p, SIGALRM);
    }
}

uint64_t proc_alarm_read_ns(const process_t *p, uint64_t *interval)
{
    uint32_t flags = spin_lock_irqsave(&alarm_lock);
    uint64_t now = (uint64_t)rtc_monotonic_ns(), left = 0;

    if (p->alarm_end != 0 && !p->alarm_due) {
        left = p->alarm_end > now ? p->alarm_end - now : 1000u;
    }
    *interval = p->alarm_interval;
    spin_unlock_irqrestore(&alarm_lock, flags);
    return left;
}

/** The first expiry after `now` of a periodic timer that was due at `due`:
 * `due` plus whole intervals, so that a SIGALRM taken late does not move the
 * timer off its grid, as Linux's `hrtimer_forward` steps from the old expiry
 * (kernel/time/hrtimer.c:1046-1078, from kernel/signal.c:654-662). The
 * intervals passed are counted by one division, as `hrtimer_forward` counts
 * its overruns with `ktime_divns` (:1062-1066), so a SIGALRM taken long after
 * `due` costs no more than one taken at once. No sum of two times wraps, and
 * one past the clock's last time is held there, as `ktime_add_safe` holds it
 * (:1075 and :347-359). */
static uint64_t alarm_next(uint64_t due, uint64_t interval, uint64_t now)
{
    if (now >= due && now - due >= interval) {
        due += tick_div64(now - due, interval, 0) * interval;
    }
    return due + interval > ALARM_END_MAX ? ALARM_END_MAX : due + interval;
}

/** Stop `p`'s real-time timer once the SIGALRM it marked is posted, as
 * Linux's `it_real_fn` sends SIGALRM and leaves the timer stopped
 * (kernel/time/itimer.c:156-166): a periodic one keeps its interval and
 * the time it was due at, from which `proc_alarm_taken` runs it again.
 * The caller holds the big lock and no spinlock. */
static void alarm_stop(process_t *p)
{
    uint32_t flags = spin_lock_irqsave(&alarm_lock);

    p->alarm_due = 0;
    p->alarm_last = p->alarm_end;
    alarm_start(p, 0);
    spin_unlock_irqrestore(&alarm_lock, flags);
}

void proc_alarm_take(process_t *to, process_t *from)
{
    uint32_t flags = spin_lock_irqsave(&alarm_lock);
    uint64_t end = from->alarm_end;

    (void)alarm_unmark(from);
    alarm_start(from, 0);
    to->alarm_interval = from->alarm_interval;
    to->alarm_last = from->alarm_last;
    alarm_start(to, end);
    spin_unlock_irqrestore(&alarm_lock, flags);
}

void proc_alarm_taken(process_t *p)
{
    uint32_t flags = spin_lock_irqsave(&alarm_lock);

    if (p->alarm_end == 0 && p->alarm_interval != 0) {
        alarm_start(p, alarm_next(p->alarm_last, p->alarm_interval, (uint64_t)rtc_monotonic_ns()));
    }
    spin_unlock_irqrestore(&alarm_lock, flags);
}

/**
 * Post the signals `sigs` of the tick to `p`, SIGVTALRM and SIGPROF as
 * they come and SIGALRM followed by the stop of its timer (`alarm_stop`),
 * as the tick and the timer would have posted them had they held the big
 * lock. A periodic timer runs again only once a SIGALRM is taken
 * (`proc_alarm_taken`), so while its SIGALRM is pending it marks no other,
 * and getitimer reports no time left with the interval, as Linux does. The
 * caller holds the big lock, a reference to `p` unless it is the current
 * thread, and no spinlock.
 */
static void tick_signals_send(process_t *p, uint32_t sigs)
{
    if (sigs & (1u << SIGVTALRM)) {
        signal_post(p, SIGVTALRM);
    }
    if (sigs & (1u << SIGPROF)) {
        signal_post(p, SIGPROF);
    }
    if (sigs & (1u << SIGALRM)) {
        signal_post(p, SIGALRM);
        alarm_stop(p);
    }
}

/** A record leaves the list before its parts go (`proc_free_parts`), so one
 * on it has a reference to take another from. */
void proc_tick_signals_post(void)
{
    while (tick_posts_due) {
        uint32_t flags = spin_lock_irqsave(&tick_post_lock);
        process_t *p = tick_post_head;
        uint32_t sigs = 0;

        if (p) {
            proc_ref_get(p);
            sigs = tick_post_unlink(p);
        }
        spin_unlock_irqrestore(&tick_post_lock, flags);
        if (!p) {
            return;
        }
        tick_signals_send(p, sigs);
        proc_ref_put(p);
    }
}

void proc_tick_signals_own(void)
{
    process_t *p = current_proc;
    uint32_t flags, sigs;

    if (!p || !p->tick_sigs) {
        return;
    }
    flags = spin_lock_irqsave(&tick_post_lock);
    sigs = tick_post_unlink(p);
    spin_unlock_irqrestore(&tick_post_lock, flags);
    tick_signals_send(p, sigs);
}

struct percpu cpu_table[NR_CPUS];

int proc_in_syscall(void)
{
    return current_proc != NULL && current_proc->in_syscall != 0;
}

/* The pid of init, owned by kernel.c; reparent_children adopts orphans onto
 * it. */
extern volatile uint32_t init_pid;

/* The next pid `alloc_process` tries, and the last it gave out. */
static uint32_t next_pid = 0;
static uint32_t last_pid;

/* The `serial` of the last record made, and that of the last thread group,
 * both under the list lock. */
static uint64_t last_serial;
static uint64_t tgroup_serials;

int pid_max = PID_MAX_LIMIT;

uint32_t proc_last_pid(void)
{
    return last_pid;
}

void proc_set_last_pid(uint32_t pid)
{
    uint32_t flags = tasklist_write_lock();

    last_pid = pid;
    next_pid = pid + 1u;
    tasklist_write_unlock(flags);
}

/**
 * The layout is checked at boot in every build, for the kernel TinyCC
 * builds, since that compiler cannot check it at build time.
 */
void init_proc(void)
{
    if (arch_context_check() != 0) {
        k_panic("process: the record's layout is not what the context switch reads");
    }
    proc_list = NULL;
    proc_tail = NULL;
    proc_idle = NULL;
    next_pid = 0;
    current_proc = NULL;
}

/* The running total /proc/stat reports; see process.h. */
static uint32_t _forks_since_boot = 0;

uint32_t process_forks_since_boot(void)
{
    return _forks_since_boot;
}

/* The sleeps a signal ended before their deadline; see process.h. */
static volatile unsigned int _sleeps_cut_short;

uint32_t process_sleeps_cut_short(void)
{
    return _sleeps_cut_short;
}

void process_count_sleep_cut_short(void)
{
    unsigned int old;

    do {
        old = _sleeps_cut_short;
    } while (arch_atomic_cmpxchg(&_sleeps_cut_short, old, old + 1u) != old);
}

void process_count_fork(void)
{
    ++_forks_since_boot;
}

/**
 * Give out the next pid for a new record in `*pid`: the first from
 * `next_pid` up that no record has as its id, its group or its session,
 * below `pid_max`, then from RESERVED_PIDS, or from 1 before the cursor
 * has passed it, as Linux 6.12's alloc_pid takes its number by
 * idr_alloc_cyclic (kernel/pid.c), so that the pids in use stay unique.
 * The ids held are at most three for each record, so a free one comes
 * within that many tries but one when the range has room; one lap of the
 * range ends the search when it has none. 0, or -EAGAIN when every id is
 * held, as alloc_pid turns the IDR's -ENOSPC. The caller holds the list lock
 * to write.
 */
static int32_t pid_next(uint32_t *pid)
{
    uint32_t max = (uint32_t)pid_max;
    uint32_t min = next_pid > RESERVED_PIDS ? RESERVED_PIDS : 1u;
    uint32_t candidate = next_pid;
    uint32_t tries;

    for (tries = 0; tries <= max - min; tries++, candidate++) {
        if (candidate >= max) {
            candidate = min;
        }
        if (get_process(candidate) == NULL && !proc_group_held(candidate, 1, 1)) {
            next_pid = candidate + 1u;
            last_pid = candidate;
            *pid = candidate;
            return 0;
        }
    }
    return -EAGAIN;
}

/**
 * `next_pid` starts at 0 and the boot self-tests spawn processes before init
 * exists, but init must be pid 1: `kill(1, ...)` is how BusyBox's `halt`,
 * `poweroff` and `reboot` ask for a shutdown. A kernel thread made during
 * the boot that holds pid 1, such as one of a queue a display driver's bind
 * starts, takes the next free pid here, as nothing finds a kernel thread by
 * its pid. `alloc_process` skips any pid that is still live, so a self-test's
 * record that outlived its test would push init to the next free number and
 * not collide with it. The new number is chosen before the move begins, since
 * the choice looks records up (`pid_walk_begin`).
 */
void proc_reclaim_boot_pids(void)
{
    uint32_t pid, flags = tasklist_write_lock();
    process_t *p = get_process(1);

    if (p && p->tgid == 1 && !p->page_dir && !p->space_root) {
        next_pid = 2;
        if (pid_next(&pid) != 0) {
            k_panic("process: no pid for a boot thread that holds pid 1");
        }
        pid_move();
        pid_order_del(&init_pidns, p);
        pid_remove(p);
        group_remove(p);
        p->pid = pid;
        p->tgid = p->pid;
        p->sid = p->pid;
        p->pgid = p->pid;
        pid_insert(p);
        pid_order_add(&init_pidns, p);
        group_insert(p);
        pid_move();
    }
    next_pid = 1;
    tasklist_write_unlock(flags);
}

/** Give a new record the resource limits every process starts with. */
static void process_limits(process_t *p)
{
    p->rlim[RLIM_NPROC].cur = p->rlim[RLIM_NPROC].max = PROC_COUNT_POLICY;
    p->rlim[RLIM_NOFILE].cur = FD_TABLE_LIMIT;
    p->rlim[RLIM_NOFILE].max = FD_NOFILE_HARD;
    p->rlim[RLIM_AS].cur = p->rlim[RLIM_AS].max = RLIM_INFINITY;
    p->rlim[RLIM_STACK].cur = RLIM_STACK_DEFAULT;
    p->rlim[RLIM_STACK].max = RLIM_INFINITY;
    p->rlim[RLIM_CORE].cur = 0;
    p->rlim[RLIM_CORE].max = RLIM_INFINITY;
    p->rlim[RLIM_FSIZE].cur = p->rlim[RLIM_FSIZE].max = RLIM_INFINITY;
    p->rlim[RLIM_MEMLOCK].cur = p->rlim[RLIM_MEMLOCK].max = RLIM_MEMLOCK_DEFAULT;
    p->rlim[RLIM_NICE].cur = p->rlim[RLIM_NICE].max = 0;
    p->rlim[RLIM_RTPRIO].cur = p->rlim[RLIM_RTPRIO].max = 0;
}

/** New directories, at / with umask 022 and one reference, or NULL. */
static struct fs_struct *fs_new(void)
{
    struct fs_struct *fs = kzalloc(sizeof(*fs));

    if (fs) {
        spin_lock_init(&fs->lock, "fs->lock");
        fs->refs = 1;
        fs->cwd[0] = '/';
        fs->umask = 022;
    }
    return fs;
}

/** Give the new record `p`, of a process of its own unless its `tgid` is
 * set, the next pid (`pid_next`), and put it at the end of the list and in
 * the indexes, with the list's reference, counted as a fork, in one hold of
 * the list lock, so that nobody else is given the pid. 0, or -EAGAIN when
 * every id is held, with `p` on no list. */
static int32_t proc_publish(process_t *p)
{
    uint32_t irq, flags = tasklist_write_lock();
    int32_t rc = pid_next(&p->pid);

    if (rc != 0) {
        tasklist_write_unlock(flags);
        return rc;
    }
    p->refs = 1;
    p->serial = ++last_serial;
    if (p->tgid == 0) {
        p->tgid = p->pid;
        p->tg->serial = ++tgroup_serials;
    }
    p->sid = p->pid;
    p->pgid = p->pid;
    p->pgrp_serial = p->tg->serial;
    p->prev = proc_tail;
    p->next = NULL;
    k_barrier(); /* a walk under RCU finds the record whole */
    if (proc_tail) {
        proc_tail->next = p;
    } else {
        proc_list = p;
    }
    proc_tail = p;
    pid_insert(p);
    pid_order_add(&init_pidns, p);
    group_insert(p);
    irq = signal_state_lock();
    chain_append(&p->tg->threads, p, KEY_GROUP);
    signal_state_unlock(irq);
    pid_records++;
    process_count_fork();
    tasklist_write_unlock(flags);
    return 0;
}

/** Free the record `p`, which is on no list, with the parts it has. */
static void process_unmake(process_t *p)
{
    int fd;

    if (p->fds) {
        for (fd = FD_STDIN; fd <= FD_STDERR; fd++) {
            fd_free(p->fds, fd);
        }
        fd_table_delete(p->fds);
    }
    if (p->fs && ref_put(&p->fs->refs)) {
        kfree(p->fs);
    }
    user_put(p->user_count);
    cred_put(p->cred);
    tgroup_put(p->tg);
    fpu_area_free(p->fpu);
    kfree(p);
}

/** Give the empty record `p` its floating-point area, thread group,
 * credentials and directories, shared with `parent` or its own as
 * `process_alloc` says: 0, or -ENOMEM, with what it was given in `p`. */
static int process_parts(process_t *p, const process_t *parent, int thread, int share_fs)
{
    p->fpu = fpu_area_alloc();
    if (!p->fpu) {
        return -ENOMEM;
    }
    if (parent && thread) {
        tgroup_get(parent->tg);
        p->tg = parent->tg;
        p->cred = cred_get(parent->cred);
    } else {
        p->tg = tgroup_new(p);
        p->cred = parent ? cred_copy(parent->cred) : cred_get(&init_cred);
    }
    if (parent && share_fs) {
        ref_get(&parent->fs->refs);
        p->fs = parent->fs;
    } else if (!parent) {
        p->fs = fs_new();
    }
    return p->tg && p->cred && (p->fs || parent) ? 0 : -ENOMEM;
}

/** Give the standalone record `p` a table of descriptors with stdio: 0 or
 * -ENOMEM. */
static int process_stdio(process_t *p)
{
    fd_table_t *fds = fd_table_new();

    if (fds) {
        fd_table_join(fds, p);
    }
    return p->fds && fd_init_stdio(p->fds, tty_console_vhangups()) == 0 ? 0 : -ENOMEM;
}

/** Allocate a standalone record or an unfinished child of parent.
 * thread and share_fs reuse the parent's group and credentials, and its
 * directories, and are ignored without a parent; a child that is no thread
 * has a copy of the credentials, as Linux's copy_creds makes one, and a
 * standalone record the kernel's. The child has no files yet, and no
 * directories unless it shares them (`fork_fs`); a standalone record has
 * stdio. NULL on allocation failure, with no record published. The
 * pid is `pid_next`'s, and when
 * every id is in use the result is NULL with `*error` -EAGAIN; any other
 * failure sets it to -ENOMEM. fork gives the child the parent's session
 * and process group in place of its own (`proc_share_group`).
 */
static process_t *process_alloc(const process_t *parent, int thread, int share_fs, int32_t *error)
{
    process_t *p;

    *error = -ENOMEM;
    p = pid_reserve() == 0 ? kzalloc(sizeof(*p)) : NULL;
    if (!p) {
        return NULL;
    }
    if (process_parts(p, parent, thread, share_fs) != 0) {
        process_unmake(p);
        return NULL;
    }
    spin_lock_init(&p->alloc_lock, "alloc_lock");
    spin_lock_init(&p->pi_lock, "p->pi_lock");
    hrtimer_init(&p->sleep_timer, sleep_timer_run);
    hrtimer_init(&p->alarm_timer, alarm_run);
    p->start_ticks = tick_count();
    p->sigacts = p->tg->action;
    p->tgid = parent && thread ? parent->tgid : 0;
    p->state = parent ? PROC_UNUSED : PROC_READY;
    process_limits(p);
    p->waiter.proc = p;
    p->cpu = (int)arch_cpu_id();
    p->affinity = ~(uint64_t)0;
    p->timer_slack_ns = PROC_TIMER_SLACK_NS;
    p->default_timer_slack_ns = PROC_TIMER_SLACK_NS;
    if ((!parent && process_stdio(p) != 0) || proc_charge_user(p, p->cred->ruid) != 0) {
        process_unmake(p);
        return NULL;
    }
    *error = proc_publish(p);
    if (*error != 0) {
        process_unmake(p);
        return NULL;
    }
    return p;
}

/** Allocate a standalone record with its own group, directories and stdio. */
process_t *alloc_process(void)
{
    int32_t error;

    return process_alloc(NULL, 0, 0, &error);
}

/** Allocate an unfinished child, sharing the parts its flags select. */
process_t *alloc_process_fork(const process_t *parent, int thread, int share_fs, int32_t *error)
{
    return process_alloc(parent, thread, share_fs, error);
}

/* The records whose last reference has gone and which wait for the end of a
 * grace period, each with its kernel stack, and the forks that wait until
 * fewer do (`proc_ended_wait`). */
static volatile unsigned int ended;
static wait_queue_t ended_room;

/** Add `delta` to `ended`, by a full barrier, and return what it was. */
static unsigned int ended_add(int delta)
{
    unsigned int old;

    do {
        old = ended;
    } while (arch_atomic_cmpxchg(&ended, old, old + (unsigned int)delta) != old);
    return old;
}

/** The records that may wait before a fork does: a quarter of the heap's
 * region, where one takes less than twice its stack's pages. */
static unsigned int ended_most(void)
{
    return kheap_region_pages() / (4u * 2u * (KERNEL_STACK_SIZE / PAGE_SIZE));
}

/** Whether a fork need not wait any more. */
static int ended_few(void *arg)
{
    (void)arg;
    return ended <= ended_most();
}

void proc_ended_wait(void)
{
    if (!ended_few(NULL)) {
        (void)wq_wait_event_nointr(&ended_room, ended_few, NULL);
    }
}

/** Free the record `head` is in, a grace period after its last reference
 * went (`proc_ref_put`), with its kernel stack, its floating-point area and
 * its holds on its credentials, its PID namespace and its thread group,
 * which a holder of a reference may read. */
static void proc_free_rcu(struct rcu_head *head)
{
    process_t *p = (process_t *)(void *)((char *)head - offsetof(process_t, rcu));

    ns_release(p);
    cred_put(p->cred);
    tgroup_put(p->tg);
    fpu_area_free(p->fpu);
    kstack_free(p->kernel_stack);
    kfree(p);
    if (ended_add(-1) == ended_most() + 1u) {
        wq_wake_all(&ended_room);
    }
}

void proc_ref_get(process_t *p)
{
    ref_get(&p->refs);
}

void proc_ref_put(process_t *p)
{
    if (p != NULL && ref_put(&p->refs)) {
        (void)ended_add(1);
        call_rcu(&p->rcu, proc_free_rcu);
    }
}

/** The numbers a group or a session still has as its ID are kept before the
 * record leaves the pid index, so that a lookup without a lock finds the one
 * or the other (`pid_seen_by`). */
void proc_unlist(process_t *p)
{
    uint32_t irq;

    p->state = PROC_UNUSED;
    ns_ids_release(p);
    k_barrier();
    pid_remove(p);
    pid_order_del(&init_pidns, p);
    group_remove(p);
    key_remove(p, KEY_PARENT);
    key_remove(p, KEY_TRACER);
    if (p->tg && p->group_link.prev != NULL) {
        irq = signal_state_lock();
        chain_unlink(&p->tg->threads, p, KEY_GROUP);
        signal_state_unlock(irq);
    }
    pid_records--;
    if (p->prev) {
        p->prev->next = p->next;
    } else {
        proc_list = p->next;
    }
    if (p->next) {
        p->next->prev = p->prev;
    } else {
        proc_tail = p->prev;
    }
    if (p->tg) {
        pidfd_notify(p);
    }
}

void proc_free_parts(process_t *p)
{
    struct fs_struct *fs;
    uint32_t flags;

    (void)hrtimer_cancel(&p->sleep_timer);
    (void)hrtimer_cancel(&p->alarm_timer);
    flags = spin_lock_irqsave(&tick_post_lock);
    (void)tick_post_unlink(p);
    spin_unlock_irqrestore(&tick_post_lock, flags);
    user_put(p->user_count);
    sched_forget(p);
    proc_hook_release(p);
    if (p == proc_idle) {
        proc_idle = NULL;
    }
    if (fd_table_put(p)) {
        fd_table_drop(p);
    }
    kfree(p->fd_held);
    p->fd_held = NULL;
    flags = task_lock(p);
    fs = p->fs;
    p->fs = NULL;
    task_unlock(p, flags);
    if (fs && ref_put(&fs->refs)) {
        kfree(fs->cwd_long);
        kfree(fs);
    }
    seccomp_release(p);
    ns_exit(p);
    kfree(p->exec_ws);
    path_bufs_free(p);
    proc_ref_put(p);
}

void free_process(process_t *proc)
{
    uint32_t flags;

    if (!proc) {
        return;
    }
    flags = tasklist_write_lock();
    proc_unlist(proc);
    tasklist_write_unlock(flags);
    proc_free_parts(proc);
}

int64_t proc_wait_set(uint64_t tick, int64_t ns, uint32_t steps, int fresh)
{
    process_t *self = current_proc;
    uint32_t flags = spin_lock_irqsave(&self->pi_lock);
    int64_t fired;

    self->wakeup_tick = tick;
    self->wakeup_ns = ns;
    self->rt_steps = steps;
    if (fresh) {
        self->wakeup_fired = 0;
    }
    fired = self->wakeup_fired;
    spin_unlock_irqrestore(&self->pi_lock, flags);
    return fired;
}

struct tgroup *tgroup_new(struct process *leader)
{
    struct tgroup *tg = kzalloc(sizeof(*tg));

    if (tg) {
        tg->refs = 1;
        tg->live = 1;
        tg->leader = leader;
        spin_lock_init(&tg->cpu_lock, "tg->cpu_lock");
        spin_lock_init(&tg->pidfd_lock, "tg->pidfd_lock");
        mutex_init(&tg->cred_guard_mutex, "cred_guard_mutex");
        rwsem_init(&tg->exec_update_lock, "exec_update_lock");
        wait_queue_init(&tg->chld);
        wait_queue_init(&tg->gone);
        wait_queue_init(&tg->sigfd);
    }
    return tg;
}

int proc_exec_read_lock(const struct process *t)
{
    return down_read_killable(&t->tg->exec_update_lock);
}

void proc_exec_read_unlock(const struct process *t)
{
    up_read(&t->tg->exec_update_lock);
}

void tgroup_get(struct tgroup *tg)
{
    ref_get(&tg->refs);
}

/** An epoll registration of a signalfd keeps a record on the signalfd
 * queue of the group that added it, which may outlast the group, so the
 * records are taken off before the group goes (`wq_wake_free`), as
 * Linux's `signalfd_cleanup` (fs/signalfd.c:36-39). */
void tgroup_put(struct tgroup *tg)
{
    if (tg && ref_put(&tg->refs)) {
        wq_wake_free(&tg->sigfd);
        kfree(tg);
    }
}

void proc_cpu_time(const process_t *p, uint64_t *user, uint64_t *sys)
{
    tgroup_cpu_time(p->tg, user, sys);
}

void thread_cpu_time(const process_t *t, uint64_t *user, uint64_t *sys)
{
    uint32_t irq = ptimer_times_lock();

    *user = t->utime;
    *sys = t->stime;
    ptimer_times_unlock(irq);
}

void tgroup_cpu_time_locked(const struct tgroup *tg, uint64_t *user, uint64_t *sys)
{
    const process_t *t;

    *user = tg->utime;
    *sys = tg->stime;
    rcu_read_lock();
    tgroup_for_each(t, tg)
    {
        *user += t->utime;
        *sys += t->stime;
    }
    rcu_read_unlock();
}

void tgroup_cpu_time(const struct tgroup *tg, uint64_t *user, uint64_t *sys)
{
    uint32_t irq = ptimer_times_lock();

    tgroup_cpu_time_locked(tg, user, sys);
    ptimer_times_unlock(irq);
}

void proc_faults(const process_t *p, unsigned long *minor, unsigned long *major)
{
    const struct tgroup *tg = p->tg;
    const process_t *t;
    uint32_t irq = ptimer_times_lock();

    *minor = tg->min_flt;
    *major = tg->maj_flt;
    rcu_read_lock();
    tgroup_for_each(t, tg)
    {
        *minor += t->min_flt;
        *major += t->maj_flt;
    }
    rcu_read_unlock();
    ptimer_times_unlock(irq);
}

void proc_switches(const process_t *p, unsigned long *voluntary, unsigned long *involuntary)
{
    const struct tgroup *tg = p->tg;
    const process_t *t;
    uint32_t irq = ptimer_times_lock();

    *voluntary = tg->nvcsw;
    *involuntary = tg->nivcsw;
    rcu_read_lock();
    tgroup_for_each(t, tg)
    {
        *voluntary += t->nvcsw;
        *involuntary += t->nivcsw;
    }
    rcu_read_unlock();
    ptimer_times_unlock(irq);
}

void proc_children_usage(const struct tgroup *tg, struct child_usage *u)
{
    uint32_t irq = ptimer_times_lock();

    u->utime = tg->cutime;
    u->stime = tg->cstime;
    u->min_flt = tg->cmin_flt;
    u->maj_flt = tg->cmaj_flt;
    u->nvcsw = tg->cnvcsw;
    u->nivcsw = tg->cnivcsw;
    u->maxrss_kb = tg->cmaxrss_kb;
    ptimer_times_unlock(irq);
}

void proc_children_add(struct tgroup *tg, const struct child_usage *u)
{
    uint32_t irq = ptimer_times_lock();

    tg->cutime += u->utime;
    tg->cstime += u->stime;
    tg->cmin_flt += u->min_flt;
    tg->cmaj_flt += u->maj_flt;
    tg->cnvcsw += u->nvcsw;
    tg->cnivcsw += u->nivcsw;
    if (u->maxrss_kb > tg->cmaxrss_kb) {
        tg->cmaxrss_kb = u->maxrss_kb;
    }
    ptimer_times_unlock(irq);
}

void proc_thread_fold(process_t *t)
{
    struct tgroup *tg = t->tg;
    uint32_t irq = ptimer_times_lock();

    tg->utime += t->utime;
    tg->stime += t->stime;
    tg->min_flt += t->min_flt;
    tg->maj_flt += t->maj_flt;
    tg->nvcsw += t->nvcsw;
    tg->nivcsw += t->nivcsw;
    t->utime = t->stime = 0;
    t->min_flt = t->maj_flt = 0;
    t->nvcsw = t->nivcsw = 0;
    ptimer_times_unlock(irq);
}

uint32_t pid_walk_begin(void)
{
    uint32_t mark;

    do {
        mark = pid_seq;
    } while ((mark & 1u) != 0);
    k_barrier();
    return mark;
}

int pid_walk_again(uint32_t mark)
{
    k_barrier();
    return pid_seq != mark;
}

/**
 * The walk without a lock: a writer that inserts a record sets its link
 * before the bucket's head, and one that removes a record leaves the
 * record's own link, so a walk that is on a record that leaves goes on along
 * its old chain, and the record stays in the heap until the walk's read
 * section ends (`proc_ref_put`). A growth or an exchange of ids moves
 * records between chains, which may take a walk off the chain it began on;
 * it marks `pid_seq`, and a walk that found nothing then walks again.
 */
process_t *get_process(uint32_t pid)
{
    const struct pid_index *index;
    process_t *p;
    uint32_t mark;

    lockdep_assert_rcu_or_held(&tasklist_lock, INDEX_CALLER);
    do {
        mark = pid_walk_begin();
        index = pid_index;
        p = index != NULL ? index->pid[pid & (index->capacity - 1)] : NULL;
        for (; p != NULL; p = p->pid_next) {
            work_count[0]++;
            if (p->pid == pid) {
                return p;
            }
        }
    } while (pid_walk_again(mark));
    return NULL;
}

/** A record found is taken only while its count is above 0, as Linux's
 * get_task_struct is taken only on a task still in the pid's list. One whose
 * count has gone left the index before, so the id is looked up again: another
 * thread's execve may have given it to that thread (`proc_exchange_pids`). */
process_t *get_process_ref(uint32_t pid)
{
    process_t *p;

    rcu_read_lock();
    do {
        p = get_process(pid);
    } while (p != NULL && !ref_get_live(&p->refs));
    rcu_read_unlock();
    return p;
}

int proc_tid_gone(const process_t *t)
{
    return !t || t->state == PROC_UNUSED;
}

int proc_pid_gone(const process_t *t)
{
    if (!t || t->state != PROC_UNUSED) {
        return !t;
    }
    k_barrier(); /* `proc_exchange_pids` writes the leader first */
    return !t->exit_begun || t->tg->live == 0 || t->tg->leader == t;
}

process_t *get_process_now(uint32_t pid)
{
    process_t *p;
    uint32_t mark;

    do {
        mark = pid_walk_begin();
        p = get_process(pid);
        if (proc_tid_gone(p)) {
            p = NULL;
        }
    } while (pid_walk_again(mark));
    return p;
}

int proc_is_kthread(const process_t *p)
{
    return p->state != PROC_UNUSED && p->state != PROC_ZOMBIE && p->space_root == 0 &&
           (p->kthread_entry != NULL || !p->in_syscall);
}

isr_params_t *proc_user_frame(const process_t *t)
{
    return (isr_params_t *)(t->kernel_stack - sizeof(isr_params_t));
}

/** Whether `p` is an init: the system's, or the first process of a PID
 * namespace below the first, whose number there is 1. */
static int proc_is_init(const process_t *p)
{
    const struct pidns *ns = proc_pidns(p);

    return p->pid == init_pid || (ns != &init_pidns && p->nspid[ns->level] == 1);
}

/**
 * The nearest ancestor of the ending process `dead_pid`, going up by
 * parent, that is a child subreaper and has a thread that has not ended;
 * NULL for none. The walk stops at the first init it meets, the ending
 * process included, so that it does not leave the ending process's PID
 * namespace, as Linux's stops at that namespace's init.
 */
static process_t *proc_subreaper(uint32_t dead_pid)
{
    process_t *a = get_process(dead_pid);

    while (a != NULL && a->parent_pid != 0 && !proc_is_init(a)) {
        a = get_process(a->parent_pid);
        if (a != NULL && !proc_is_init(a) && a->tg->child_subreaper && a->tg->live != 0) {
            return a;
        }
    }
    return NULL;
}

/** Give the process that `p` leads, a child of a process that ends, to
 * `init`, every thread of it, and tell `init` of it when it has ended. The
 * caller holds the list lock to write. */
static void child_adopt(process_t *p, process_t *init)
{
    struct k_siginfo info;
    process_t *t;

    tgroup_for_each(t, p->tg)
    {
        set_parent(t, init->pid);
    }
    p->tg->no_child_signal = 0;
    if (proc_ended(p)) {
        proc_child_info(p, init, &info);
        signal_post_info(init, SIGCHLD, &info);
        wq_wake_all(&init->tg->chld);
    }
}

/** Whether the end of the process `dead` has signals to post that need the
 * big lock (`sig_post_needs_bkl`): a parent-death signal, whose number is the
 * child's choice, or the SIGHUP and SIGCONT of a process group left orphaned.
 * The caller holds the list lock. */
static int reparent_needs_bkl(const process_t *dead)
{
    const process_t *p, *t;

    for (p = proc_children(dead->tgid); p; p = p->ppid_link.next) {
        if (p->parent_pid != dead->tgid) {
            continue;
        }
        tgroup_for_each(t, p->tg)
        {
            if (t->pdeath_signal != 0) {
                return 1;
            }
        }
        if (pgrp_may_orphan(p, dead)) {
            return 1;
        }
    }
    return pgrp_may_orphan(dead, get_process(dead->parent_pid));
}

/**
 * A child left with a dead parent's pid would never be matched in `do_wait`,
 * and its frames, page directory and record would leak. Each child goes to
 * the nearest child subreaper above the dead parent (`proc_subreaper`), and
 * with none to the init of the dead parent's PID namespace. A child whose
 * threads have all ended has no exit to come that would tell its new
 * parent, so that parent is sent SIGCHLD now and its wait woken. When the
 * system's init itself is ending, no other init is left to adopt the
 * children. The parent-death signals are posted after the adoption, so that
 * a handler that asks for its parent finds the new one, as on Linux. A
 * process group that the end leaves orphaned with a member stopped, a
 * child's or the ending process's own, is sent SIGHUP and SIGCONT
 * (`pgrp_orphan_signal`), as Linux 6.12.115's exit_notify sends them, for
 * each child from reparent_leader and then for its own group
 * (kernel/exit.c:687, 747). The children are the chain of the index by
 * parent, and the list lock is held to write throughout, as exit_notify
 * holds `tasklist_lock`. The big lock comes before that, so whether a signal
 * needs it is asked first (`reparent_needs_bkl`), and without it no group is
 * judged: one stopped since then was stopped after this end.
 */
void reparent_children(uint32_t dead_pid)
{
    uint32_t reaper, flags = tasklist_write_lock();
    process_t *dead = get_process(dead_pid);
    process_t *init, *p, *t, *next;
    int big = dead != NULL && reparent_needs_bkl(dead);

    if (big) {
        tasklist_write_unlock(flags);
        bkl_enter();
        flags = tasklist_write_lock();
    }
    init = proc_subreaper(dead_pid);
    reaper = dead != NULL ? ns_reaper(dead) : 0;
    if (init == NULL && reaper != 0 && reaper != dead_pid) {
        init = get_process(reaper);
    } else if (init == NULL && init_pid != 0 && dead_pid != init_pid) {
        init = get_process(init_pid);
    }
    for (p = proc_children(dead_pid); p; p = next) {
        next = p->ppid_link.next;
        if (p->parent_pid != dead_pid) {
            continue;
        }
        if (init != NULL) {
            child_adopt(p, init);
        }
        tgroup_for_each(t, p->tg)
        {
            if (t->pdeath_signal != 0 && t->state != PROC_ZOMBIE) {
                signal_post(t, (int)t->pdeath_signal);
            }
        }
        if (big && init != NULL) {
            pgrp_orphan_signal(p, dead, NULL);
        }
    }
    if (big) {
        pgrp_orphan_signal(dead, get_process(dead->parent_pid), dead);
    }
    tasklist_write_unlock(flags);
    if (big) {
        bkl_exit();
    }
}

/**
 * The rest of `comm` is cleared since prctl's PR_GET_NAME and a core file's
 * prpsinfo copy all of it: a shorter name must leave nothing of a longer one
 * behind it. The name is made beside the record and copied into it whole,
 * since `ps` and the like read it under no lock and must not find it empty.
 */
void proc_set_comm(process_t *p, const char *path)
{
    char comm[sizeof(p->comm)];
    const char *base;
    const char *q;
    int i;

    if (!p || !path) {
        return;
    }
    base = path;
    for (q = path; *q; q++) {
        if (*q == '/') {
            base = q + 1;
        }
    }
    k_memset(comm, 0, sizeof(comm));
    for (i = 0; i < (int)sizeof(comm) - 1 && base[i]; i++) {
        comm[i] = base[i];
    }
    k_memcpy(p->comm, comm, sizeof(comm));
}

/** A kernel thread's first code after its first switch: the switch's tail,
 * which takes the big lock at the thread's depth, then its entry. */
static void kthread_start(void)
{
    schedule_tail();
    current_proc->kthread_entry();
}

/**
 * The architecture lays the stack out as its `switch_context` finds it
 * (`arch_context_init`), returning first to `kthread_start`, which runs the
 * switch's tail and then `entry_point`. The thread begins holding the big
 * lock once, as a forked child does: the tail takes it at that depth.
 *
 * The thread defers the tick's switch to its sleeps and service points
 * (`no_tick_switch`), as a Linux kernel thread does without
 * CONFIG_PREEMPTION: an interrupt in the middle of its work would otherwise
 * switch it with state that only the big lock guards half changed, and the
 * switch lets the lock go.
 */
void setup_process_stack(process_t *proc, void (*entry_point)(void))
{
    proc->no_tick_switch = 1;
    proc->bkl_depth = 1;
    proc->bkl_frames = 0;
    proc->kthread_entry = entry_point;
    arch_context_init(proc, kthread_start);
}

process_t *kthread_create(const char *name, void (*entry)(void))
{
    return kthread_create_data(name, entry, NULL);
}

process_t *kthread_create_data(const char *name, void (*entry)(void), void *data)
{
    process_t *p;
    uintptr_t base;
    uint32_t flags = kirq_save();

    base = kstack_alloc();
    p = base ? alloc_process() : NULL;
    if (!p) {
        if (base) {
            kstack_free(base + KERNEL_STACK_SIZE);
        }
        kirq_restore(flags);
        return NULL;
    }
    p->kernel_stack = base + KERNEL_STACK_SIZE;
    p->space_root = 0;
    p->page_dir = NULL;
    p->parent_pid = 0;
    proc_set_comm(p, name);
    setup_process_stack(p, entry);
    p->kthread_data = data;
    sched_make_ready(p);
    kirq_restore(flags);
    return p;
}

void proc_child_info(const process_t *child, const process_t *receiver, struct k_siginfo *info)
{
    uint32_t status = (uint32_t)child->exit_code;

    k_memset(info, 0, sizeof(*info));
    info->pid = pid_seen_by(receiver, child->pid);
    info->uid = ns_uid_from_kernel(proc_userns(receiver), proc_ruid(child));
    if ((status & 0x7Fu) == 0) {
        info->code = CLD_EXITED;
        info->status = (int32_t)((status >> 8) & 0xFFu);
    } else {
        info->code = (status & 0x80u) ? CLD_DUMPED : CLD_KILLED;
        info->status = (int32_t)(status & 0x7Fu);
    }
}
