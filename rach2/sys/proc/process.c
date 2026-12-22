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
#include "sched.h"
#include "smp.h"
#include "tgroup.h"
#include "ptrace.h"
#include "seccomp.h"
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
 * and at the end of each: a lookup without a lock that finds nothing while
 * it was odd, or that sees it changed, walks again. */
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
/* The timer list: the records with an active timed wait or a real alarm.
 * Its lock comes after the run queues' lock, which the wakes and the switch
 * hold when they change a record's membership, as Linux's timer base lock
 * comes after the run queue's; nothing is taken under it but the list of
 * the tick's signals, below. */
static process_t *timers;
static struct spinlock timer_list_lock = SPINLOCK_INIT_NAMED("timer_list");
/* The records with signals of the tick to post (`proc_tick_signal`), and
 * whether any has some; the list's lock is the innermost of the timers'. */
static process_t *tick_post_head;
static volatile int tick_posts_due;
static struct spinlock tick_post_lock = SPINLOCK_INIT_NAMED("tick_post");
static uint32_t work_count[4];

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
    bkl_assert_held();
    return spin_lock_irqsave(&tasklist_lock);
}

void tasklist_write_unlock(uint32_t flags)
{
    spin_unlock_irqrestore(&tasklist_lock, flags);
}

/** Panic, in a kernel with the lock-order checker, unless the caller holds
 * the big lock or the list lock, under one of which the indexes are read. */
static void index_assert_held(void)
{
#ifdef RACH2_LOCKDEP
    if (!bkl_held()) {
        lockdep_assert_held(&tasklist_lock);
    }
#endif
}

/** Begin or end a move of records between chains of the pid index, under
 * the list lock as a writer (`pid_seq`). */
static void pid_move(void)
{
    k_barrier();
    pid_seq++;
    k_barrier();
}

/** Replace `*w` with `value` if it holds `old`, in one locked operation, a
 * full barrier: the value `*w` held. A host test has the compiler's own. */
static unsigned int ref_cmpxchg(volatile unsigned int *w, unsigned int old, unsigned int value)
{
#ifdef RACH2_HOSTTEST
    return __sync_val_compare_and_swap(w, old, value);
#else
    return arch_atomic_cmpxchg(w, old, value);
#endif
}

/** Add `delta` to the count `*w`, which no writer changes but by these
 * operations: the count it held before. */
static unsigned int ref_add(volatile unsigned int *w, unsigned int delta)
{
    unsigned int old;

    do {
        old = *w;
    } while (ref_cmpxchg(w, old, old + delta) != old);
    return old;
}

/** Read one process-index work counter. */
uint32_t proc_work_count(unsigned int index)
{
    return index < 4 ? work_count[index] : 0;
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

/** Take `p` out of the chain at `head`, by its links of `index`. */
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
    l->next = NULL;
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

void proc_set_parent(process_t *p, uint32_t ppid)
{
    uint32_t flags = tasklist_write_lock();

    key_remove(p, KEY_PARENT);
    p->parent_pid = ppid;
    key_insert(p, KEY_PARENT);
    tasklist_write_unlock(flags);
}

void proc_set_tracer(process_t *p, uint32_t tgid)
{
    uint32_t flags = tasklist_write_lock();

    key_remove(p, KEY_TRACER);
    p->tracer = tgid;
    key_insert(p, KEY_TRACER);
    tasklist_write_unlock(flags);
}

process_t *proc_children(uint32_t ppid)
{
    index_assert_held();
    return ppid != 0 && pid_capacity != 0 ? *key_head(ppid, KEY_PARENT) : NULL;
}

process_t *proc_tracees(uint32_t tgid)
{
    index_assert_held();
    return tgid != 0 && pid_capacity != 0 ? *key_head(tgid, KEY_TRACER) : NULL;
}

void proc_set_group(process_t *p, uint32_t sid, uint32_t pgid)
{
    uint32_t flags = tasklist_write_lock();

    group_remove(p);
    p->sid = sid;
    p->pgid = pgid;
    group_insert(p);
    tasklist_write_unlock(flags);
}

int proc_group_held(uint32_t id, int sessions, int unused, const process_t *gone)
{
    const process_t *p;

    index_assert_held();
    if (!pid_capacity) {
        return 0;
    }
    for (p = pgid_table[id & (pid_capacity - 1)]; p; p = p->pgid_next) {
        if (p->pgid == id && p != gone && (unused || p->state != PROC_UNUSED)) {
            return 1;
        }
    }
    for (p = sessions ? sid_table[id & (pid_capacity - 1)] : NULL; p; p = p->sid_next) {
        if (p->sid == id && p != gone && (unused || p->state != PROC_UNUSED)) {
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
 * still walk it (`get_process_ref`). */
static int pid_reserve(void)
{
    process_t **table, **old;
    process_t *p, *next;
    struct pid_index *index_new, *index_old = pid_index;
    uint32_t flags, i, old_capacity = pid_capacity;
    uint32_t capacity = pid_capacity != 0 ? pid_capacity * 2 : 64;
    int index;

    if (pid_records < pid_capacity) {
        return 0;
    }
    if (capacity <= pid_capacity ||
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
    pid_move();
    old = pid_table;
    pid_table = table;
    pgid_table = table + capacity;
    sid_table = table + 2 * capacity;
    ppid_table = table + 3 * capacity;
    tracer_table = table + 4 * capacity;
    pid_capacity = capacity;
    for (p = proc_list; p; p = p->next) {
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
 * same PID namespace, with the `serial` and `pidfd_told` of each id's
 * lifetime, with the big lock held and interrupts masked during the
 * exchange, as Linux 6.12.115's de_thread exchanges the whole PID objects
 * (fs/exec.c:1112). Neither allocation nor namespace counts change. */
void proc_exchange_pids(process_t *a, process_t *b)
{
    uint32_t pid = a->pid;
    uint64_t serial = a->serial;
    uint32_t told = a->pidfd_told;
    uint32_t flags = tasklist_write_lock();
    process_t *led = key_of(a, KEY_PARENT) != 0 ? a : key_of(b, KEY_PARENT) != 0 ? b : NULL;
    uint32_t i;

    pid_move();
    pid_remove(a);
    pid_remove(b);
    a->pid = b->pid;
    b->pid = pid;
    a->serial = b->serial;
    b->serial = serial;
    a->pidfd_told = b->pidfd_told;
    b->pidfd_told = told;
    for (i = 0; i < NS_LEVELS; i++) {
        pid = a->nspid[i];
        a->nspid[i] = b->nspid[i];
        b->nspid[i] = pid;
    }
    pid_insert(a);
    pid_insert(b);
    if (led != NULL && key_of(led, KEY_PARENT) == 0) {
        key_hand(led, led == a ? b : a);
    }
    pid_move();
    tasklist_write_unlock(flags);
}

/** Release one user's count, deleting its bucket entry at the last record. */
static void user_put(struct proc_user_count *u)
{
    struct proc_user_count **link;

    if (!u || --u->records != 0) {
        return;
    }
    link = &user_table[u->uid & (USER_BUCKETS - 1)];
    while (*link != u) {
        work_count[1]++;
        link = &(*link)->next;
    }
    work_count[1]++;
    *link = u->next;
    kfree(u);
}

/** Move a record to the new real user, allocating its count if needed. */
int proc_set_ruid(process_t *p, uint32_t uid)
{
    struct proc_user_count *u;
    uint32_t slot = uid & (USER_BUCKETS - 1);

    if (p->user_count && p->ruid == uid) {
        return 0;
    }
    for (u = user_table[slot]; u; u = u->next) {
        work_count[1]++;
        if (u->uid == uid) {
            break;
        }
    }
    if (!u) {
        u = kzalloc(sizeof(*u));
        if (!u) {
            return -1;
        }
        u->uid = uid;
        u->next = user_table[slot];
        user_table[slot] = u;
    }
    u->records++;
    user_put(p->user_count);
    p->user_count = u;
    p->ruid = uid;
    return 0;
}

/** Read the number of records charged to this record's real user. */
uint32_t proc_user_records(const process_t *p)
{
    work_count[1]++;
    return p->user_count ? p->user_count->records : 0;
}

/** Keep on the timer list only the records with active timed waits or real
 * alarms. The caller holds `timer_list_lock`. */
static void timer_update_locked(process_t *p)
{
    int active;

    if (p->state == PROC_BLOCKED && p == current_proc) {
        p->wakeup_cpu = arch_cpu_id();
    }
    if (p->state == PROC_BLOCKED && p->wakeup_tick != 0 && p->wakeup_cpu == arch_cpu_id()) {
        if (p->wakeup_ns != 0) {
            timer_wake_at(p->wakeup_ns);
        } else {
            timer_wake_tick(p->wakeup_tick);
        }
    }
    if (p->alarm_tick != 0 && !p->alarm_due && p->alarm_cpu == arch_cpu_id()) {
        if (p->alarm_fine) {
            timer_wake_at((int64_t)p->alarm_tick);
        } else {
            timer_wake_tick(p->alarm_tick);
        }
    }
    active =
        p->state != PROC_UNUSED && (p->alarm_tick || (p->state == PROC_BLOCKED && p->wakeup_tick));

    if (active == p->timer_linked) {
        return;
    }
    if (active) {
        p->timer_next = timers;
        p->timer_prev = NULL;
        if (timers) {
            timers->timer_prev = p;
        }
        timers = p;
    } else {
        if (p->timer_prev) {
            p->timer_prev->timer_next = p->timer_next;
        } else {
            timers = p->timer_next;
        }
        if (p->timer_next) {
            p->timer_next->timer_prev = p->timer_prev;
        }
        p->timer_next = p->timer_prev = NULL;
    }
    p->timer_linked = active;
}

void proc_timer_update(process_t *p)
{
    uint32_t flags = spin_lock_irqsave(&timer_list_lock);

    timer_update_locked(p);
    spin_unlock_irqrestore(&timer_list_lock, flags);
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

/** Set `p`'s real-time timer as `proc_alarm_set` does, and return whether
 * the tick had marked a SIGALRM of the old setting that no holder of the big
 * lock has posted yet, which this takes off the list of the tick's signals.
 * The caller holds the big lock and no spinlock. */
static int alarm_set(process_t *p, uint64_t tick, uint64_t interval, int fine)
{
    uint32_t flags = spin_lock_irqsave(&timer_list_lock);
    int marked = p->alarm_due;

    p->alarm_tick = tick;
    p->alarm_fine = fine;
    p->alarm_cpu = arch_cpu_id();
    p->alarm_interval = tick != 0 ? interval : 0;
    if (marked) {
        p->alarm_due = 0;
        spin_lock(&tick_post_lock);
        p->tick_sigs &= ~(1u << SIGALRM);
        if (!p->tick_sigs) {
            (void)tick_post_unlink(p);
        }
        spin_unlock(&tick_post_lock);
    }
    timer_update_locked(p);
    spin_unlock_irqrestore(&timer_list_lock, flags);
    return marked;
}

void proc_alarm_set(process_t *p, uint64_t tick, uint64_t interval)
{
    if (alarm_set(p, tick, interval, 0)) {
        signal_post(p, SIGALRM);
    }
}

void proc_alarm_set_ns(process_t *p, uint64_t ns, uint64_t interval)
{
    uint64_t now = (uint64_t)rtc_monotonic_ns();
    uint64_t top = (uint64_t)0x7FFFFFFFu << 32 | 0xFFFFFFFFu;
    uint64_t due = ns == 0 ? 0 : ns > top - now ? top : now + ns;

    if (alarm_set(p, due, interval, 1)) {
        signal_post(p, SIGALRM);
    }
}

uint64_t proc_alarm_read_ns(const process_t *p, uint64_t *interval)
{
    uint32_t flags = spin_lock_irqsave(&timer_list_lock);
    uint64_t now = p->alarm_fine ? (uint64_t)rtc_monotonic_ns() : tick_count();
    uint64_t left = !p->alarm_due && p->alarm_tick > now ? p->alarm_tick - now : 0;

    *interval = p->alarm_interval;
    if (!p->alarm_fine) {
        left *= TICK_NS;
        *interval *= TICK_NS;
    }
    if (!p->alarm_due && p->alarm_tick != 0 && left == 0) {
        left = 1000;
    }
    spin_unlock_irqrestore(&timer_list_lock, flags);
    return left;
}

uint64_t proc_alarm_due_tick(const process_t *p)
{
    uint32_t flags = spin_lock_irqsave(&timer_list_lock);
    uint64_t tick = p->alarm_due ? 0 : p->alarm_tick;

    if (tick != 0 && p->alarm_fine) {
        tick = tick_div64(tick + TICK_NS - 1u, TICK_NS, NULL);
    }
    spin_unlock_irqrestore(&timer_list_lock, flags);
    return tick;
}

/** The next expiry after `now` of a periodic alarm due at `due`, with
 * all three in ticks or monotonic nanoseconds: `due` plus whole intervals, so
 * that a SIGALRM taken late does not move the timer off its grid, as
 * Linux's `hrtimer_forward` steps from the old expiry
 * (kernel/time/hrtimer.c:1046-1078, from kernel/signal.c:654-662). The
 * intervals passed are counted by one division, as `hrtimer_forward`
 * counts its overruns with `ktime_divns` (:1062-1066), so a SIGALRM taken
 * long after `due` costs no more than one taken at once: the caller holds
 * `timer_list_lock` with interrupts off. The count's product is at most
 * `now - due`, and the last interval is added as `ktime_add_safe` adds it
 * (:1075 and :347-359), the sum held at the largest tick instead of
 * wrapping. */
static uint64_t alarm_next(uint64_t due, uint64_t interval, uint64_t now)
{
    uint64_t next;

    if (now >= due && now - due >= interval) {
        due += tick_div64(now - due, interval, 0) * interval;
    }
    next = due + interval;
    if (next < due) {
        next = ~(uint64_t)0;
    }
    return next != 0 ? next : 1u;
}

/** Stop `p`'s real-time timer once the SIGALRM the tick marked is posted,
 * as Linux's `it_real_fn` sends SIGALRM and leaves the timer stopped
 * (kernel/time/itimer.c:156-166): a periodic one keeps its interval and
 * the time it was due at, from which `proc_alarm_taken` runs it again.
 * The caller holds the big lock and no spinlock. */
static void alarm_stop(process_t *p)
{
    uint32_t flags = spin_lock_irqsave(&timer_list_lock);

    p->alarm_due = 0;
    p->alarm_last = p->alarm_tick;
    p->alarm_tick = 0;
    timer_update_locked(p);
    spin_unlock_irqrestore(&timer_list_lock, flags);
}

void proc_alarm_take(process_t *to, const process_t *from)
{
    uint32_t flags = spin_lock_irqsave(&timer_list_lock);

    to->alarm_tick = from->alarm_tick;
    to->alarm_cpu = from->alarm_cpu;
    to->alarm_interval = from->alarm_interval;
    to->alarm_last = from->alarm_last;
    to->alarm_fine = from->alarm_fine;
    timer_update_locked(to);
    spin_unlock_irqrestore(&timer_list_lock, flags);
}

void proc_alarm_taken(process_t *p)
{
    uint32_t flags = spin_lock_irqsave(&timer_list_lock);

    if (p->alarm_tick == 0 && p->alarm_interval != 0) {
        p->alarm_tick = alarm_next(p->alarm_last, p->alarm_interval,
                                   p->alarm_fine ? (uint64_t)rtc_monotonic_ns() : tick_count());
        if (p->alarm_fine && p->alarm_tick > (uint64_t)0x7FFFFFFFFFFFFFFFull) {
            p->alarm_tick = (uint64_t)0x7FFFFFFFFFFFFFFFull;
        }
        p->alarm_cpu = arch_cpu_id();
        timer_update_locked(p);
    }
    spin_unlock_irqrestore(&timer_list_lock, flags);
}

/** The interrupts are off while the records change, since a tick on this
 * processor may raise a soft limit inside the caller's hold of the big lock
 * (`rttime_expire`). */
void proc_rlimit_store(process_t *p, int slot, unsigned long cur, unsigned long max)
{
    uint32_t flags = kirq_save();
    process_t *t;

    for (t = proc_list; t; t = t->next) {
        if (t->tg == p->tg) {
            t->rlim[slot].cur = cur;
            t->rlim[slot].max = max;
        }
    }
    kirq_restore(flags);
}

/* The time by which a passed soft RLIMIT_RTTIME moves on, in microseconds. */
#define RTTIME_AGAIN_US 1000000ul

/**
 * Send `p`, which the tick marked as past its RLIMIT_RTTIME, its signal, as
 * Linux's check_thread_timers does at the thread's return to user mode
 * (kernel/time/posix-cpu-timers.c:941-960, 6.12.115): SIGKILL at the hard
 * limit, else SIGXCPU at the soft one, which then moves on by a second for
 * the whole process, so that the signal comes again each second and
 * getrlimit shows the limit moved, past the hard one too. Both go to the
 * process. The count is read here and not at the mark, so a thread that has
 * slept since gets none. The caller holds the big lock and no spinlock.
 */
static void rttime_expire(process_t *p)
{
    uint32_t flags = kirq_save();
    const struct proc_rlimit *limit = &p->rlim[RLIM_RTTIME];
    uint64_t ran = (uint64_t)p->rt_ticks * TICK_US;
    unsigned long soft = limit->cur, hard = limit->max;
    int signo = 0;

    if (soft != RLIM_INFINITY && hard != RLIM_INFINITY && ran >= hard) {
        signo = SIGKILL;
    } else if (soft != RLIM_INFINITY && ran >= soft) {
        signo = SIGXCPU;
        soft = soft < RLIM_INFINITY - RTTIME_AGAIN_US ? soft + RTTIME_AGAIN_US : RLIM_INFINITY - 1u;
        proc_rlimit_store(p, RLIM_RTTIME, soft, hard);
    }
    kirq_restore(flags);
    if (signo != 0) {
        signal_post(p, signo);
    }
}

/**
 * Post the signals `sigs` of the tick to `p`, SIGVTALRM and SIGPROF as
 * they come, the one its RLIMIT_RTTIME asks for in place of SIGXCPU
 * (`rttime_expire`), and SIGALRM followed by the stop of its timer
 * (`alarm_stop`), as the tick would have posted them had it held the big
 * lock. A periodic timer runs again only once a SIGALRM is taken
 * (`proc_alarm_taken`), so while its SIGALRM is pending no tick marks
 * another, and getitimer reports no time left with the interval, as Linux
 * does. The caller holds the big lock, under which a record is freed, and
 * no spinlock.
 */
static void tick_signals_send(process_t *p, uint32_t sigs)
{
    if (sigs & (1u << SIGVTALRM)) {
        signal_post(p, SIGVTALRM);
    }
    if (sigs & (1u << SIGPROF)) {
        signal_post(p, SIGPROF);
    }
    if (sigs & (1u << SIGXCPU)) {
        rttime_expire(p);
    }
    if (sigs & (1u << SIGALRM)) {
        signal_post(p, SIGALRM);
        alarm_stop(p);
    }
}

void proc_tick_signals_post(void)
{
    while (tick_posts_due) {
        uint32_t flags = spin_lock_irqsave(&tick_post_lock);
        process_t *p = tick_post_head;
        uint32_t sigs = p ? tick_post_unlink(p) : 0;

        spin_unlock_irqrestore(&tick_post_lock, flags);
        if (!p) {
            return;
        }
        tick_signals_send(p, sigs);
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

uint32_t proc_dead_threads;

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

/* The `serial` of the last record made. */
static uint64_t last_serial;

/* The last credential identity given out (`proc_cred_commit`), and the
 * lock that serialises the count, since threads commit without the big
 * lock's help on 32-bit processors, where the 64-bit increment is two. */
static uint64_t last_cred_id;
static struct spinlock cred_id_lock = SPINLOCK_INIT_NAMED("cred_id");

void proc_cred_commit(process_t *p)
{
    uint32_t flags = spin_lock_irqsave(&cred_id_lock);

    p->cred_id = ++last_cred_id;
    spin_unlock_irqrestore(&cred_id_lock, flags);
}

/** Move `a[root]` down the heap of the first `n` entries of `a` until no
 * child is greater. */
static void groups_sift(uint32_t *a, uint32_t root, uint32_t n)
{
    for (;;) {
        uint32_t big = root, child = 2u * root + 1u, t;

        if (child < n && a[child] > a[big]) {
            big = child;
        }
        if (child + 1u < n && a[child + 1u] > a[big]) {
            big = child + 1u;
        }
        if (big == root) {
            return;
        }
        t = a[root];
        a[root] = a[big];
        a[big] = t;
        root = big;
    }
}

struct group_list *proc_groups_alloc(uint32_t n)
{
    struct group_list *list;

    if (n > NGROUPS_MAX) {
        return NULL;
    }
    list = kmalloc(offsetof(struct group_list, gid) + (n ? n : 1u) * sizeof(uint32_t));
    if (list) {
        list->refs = 1;
        list->n = n;
    }
    return list;
}

void proc_groups_sort(struct group_list *list)
{
    uint32_t *a = list->gid;
    uint32_t i, t;

    /* A heap sort, as Linux's groups_sort, which takes no memory and has
     * no worst case past n log n under the big lock. */
    for (i = list->n / 2u; i > 0; i--) {
        groups_sift(a, i - 1u, list->n);
    }
    for (i = list->n; i > 1; i--) {
        t = a[0];
        a[0] = a[i - 1u];
        a[i - 1u] = t;
        groups_sift(a, 0, i - 1u);
    }
}

struct group_list *proc_groups_get(struct group_list *list)
{
    if (list) {
        (void)ref_add(&list->refs, 1u);
    }
    return list;
}

void proc_groups_put(struct group_list *list)
{
    if (list && ref_add(&list->refs, ~0u) == 1u) {
        kfree(list);
    }
}

void proc_groups_set(process_t *p, struct group_list *list)
{
    struct group_list *old = p->group_list;

    p->group_list = list;
    p->ngroups = list ? list->n : 0;
    p->groups = list && list->n ? list->gid : NULL;
    proc_groups_put(old);
}

int pid_max = PID_MAX_LIMIT;

uint32_t proc_last_pid(void)
{
    return last_pid;
}

void proc_set_last_pid(uint32_t pid)
{
    last_pid = pid;
    next_pid = pid + 1u;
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
static uint32_t _sleeps_cut_short = 0;

uint32_t process_sleeps_cut_short(void)
{
    return _sleeps_cut_short;
}

void process_count_sleep_cut_short(void)
{
    ++_sleeps_cut_short;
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
 * held, as alloc_pid turns the IDR's -ENOSPC. The caller holds the big
 * kernel lock.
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
        if (get_process(candidate) == NULL && !proc_group_held(candidate, 1, 1, NULL)) {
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
 * the boot that holds pid 1, such as the DRM commit worker a display
 * driver starts at its bind, takes the next free pid here, as nothing finds
 * a kernel thread by its pid. `alloc_process` skips any pid that is still
 * live, so a self-test's record that outlived its test would push init to
 * the next free number and not collide with it.
 */
void proc_reclaim_boot_pids(void)
{
    process_t *p = get_process(1);
    uint32_t flags;

    if (p && p->tgid == 1 && !p->page_dir && !p->space_root) {
        flags = tasklist_write_lock();
        pid_move();
        pid_remove(p);
        group_remove(p);
        next_pid = 2;
        if (pid_next(&p->pid) != 0) {
            k_panic("process: no pid for a boot thread that holds pid 1");
        }
        p->tgid = p->pid;
        p->sid = p->pid;
        p->pgid = p->pid;
        pid_insert(p);
        group_insert(p);
        pid_move();
        tasklist_write_unlock(flags);
    }
    next_pid = 1;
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
    p->rlim[RLIM_RTTIME].cur = p->rlim[RLIM_RTTIME].max = RLIM_INFINITY;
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

/** Put the new record `p` at the end of the list and in the indexes, with
 * the list's reference, and count it as a fork. */
static void proc_publish(process_t *p)
{
    uint32_t flags;

    p->refs = 1;
    flags = tasklist_write_lock();
    p->prev = proc_tail;
    p->next = NULL;
    if (proc_tail) {
        proc_tail->next = p;
    } else {
        proc_list = p;
    }
    proc_tail = p;
    pid_insert(p);
    group_insert(p);
    chain_append(&p->tg->threads, p, KEY_GROUP);
    pid_records++;
    tasklist_write_unlock(flags);
    process_count_fork();
}

/** Allocate a standalone record or an unfinished child of parent.
 * thread and share_fs reuse the parent's group and directories, and are
 * ignored without a parent. The child has no files yet; a standalone record
 * has stdio. NULL on allocation failure, with no record published. The
 * caller holds the big kernel lock. The pid is `pid_next`'s, and when
 * every id is in use the result is NULL with `*error` -EAGAIN; any other
 * failure sets it to -ENOMEM. fork gives the child the parent's session
 * and process group in place of its own (`proc_set_group`).
 */
static process_t *process_alloc(const process_t *parent, int thread, int share_fs, int32_t *error)
{
    process_t *p;
    struct tgroup *group = NULL;
    struct fs_struct *dirs = NULL;
    uint32_t tgid = 0, ruid = 0, pid = 0;
    int fd;

    bkl_assert_held();
    *error = pid_reserve() != 0 ? -ENOMEM : pid_next(&pid);
    if (*error != 0) {
        return NULL;
    }
    *error = -ENOMEM;
    p = kmalloc(sizeof(*p));
    if (!p) {
        return NULL;
    }
    if (parent) {
        group = thread ? parent->tg : NULL;
        tgid = parent->tgid;
        dirs = share_fs ? parent->fs : NULL;
        ruid = parent->ruid;
    }
    k_memset(p, 0, sizeof(*p));
    p->start_ticks = tick_count();
    p->fpu = fpu_area_alloc();
    if (!p->fpu) {
        kfree(p);
        return NULL;
    }
    p->tg = group ? group : tgroup_new(p);
    if (!p->tg) {
        fpu_area_free(p->fpu);
        kfree(p);
        return NULL;
    }
    if (group) {
        tgroup_get(group);
    }
    p->sigacts = p->tg->action;
    p->pid = pid;
    p->serial = ++last_serial;
    proc_cred_commit(p);
    p->tgid = group ? tgid : p->pid;
    p->state = parent ? PROC_UNUSED : PROC_READY;
    p->sid = p->pid;
    p->pgid = p->pid;
    p->pgrp_serial = p->tg->serial;
    process_limits(p);
    p->waiter.proc = p;
    p->cpu = (int)arch_cpu_id();
    p->affinity = ~(uint64_t)0;
    p->timer_slack_ns = PROC_TIMER_SLACK_NS;
    p->default_timer_slack_ns = PROC_TIMER_SLACK_NS;

    p->fs = dirs ? dirs : fs_new();
    if (!p->fs) {
        tgroup_put(p->tg);
        fpu_area_free(p->fpu);
        kfree(p);
        return NULL;
    }
    if (dirs) {
        dirs->refs++;
    }
    if (!parent) {
        fd_table_t *fds = fd_table_new();

        if (fds) {
            fd_table_join(fds, p);
        }
        if (!p->fds || fd_init_stdio(p->fds, tty_console_vhangups()) != 0) {
            goto fail_parts;
        }
    }
    if (proc_set_ruid(p, ruid) != 0) {
        goto fail_parts;
    }
    proc_publish(p);
    *error = 0;
    return p;

fail_parts:
    if (p->fds) {
        for (fd = FD_STDIN; fd <= FD_STDERR; fd++) {
            fd_free(p->fds, fd);
        }
        fd_table_delete(p->fds);
    }
    if (--p->fs->refs == 0) {
        kfree(p->fs);
    }
    tgroup_put(p->tg);
    fpu_area_free(p->fpu);
    kfree(p);
    return NULL;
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

/** Free the record `head` is in, a grace period after its last reference
 * went (`proc_ref_put`), with its floating-point area and its holds on its
 * supplementary groups and its thread group, which a holder of a reference
 * may read. */
static void proc_free_rcu(struct rcu_head *head)
{
    process_t *p = (process_t *)(void *)((char *)head - offsetof(process_t, rcu));

    proc_groups_put(p->group_list);
    tgroup_put(p->tg);
    fpu_area_free(p->fpu);
    kfree(p);
}

void proc_ref_get(process_t *p)
{
    (void)ref_add(&p->refs, 1u);
}

void proc_ref_put(process_t *p)
{
    if (ref_add(&p->refs, ~0u) == 1u) {
        call_rcu(&p->rcu, proc_free_rcu);
    }
}

void free_process(process_t *proc)
{
    uint32_t flags;

    if (!proc) {
        return;
    }
    bkl_assert_held();
    proc->state = PROC_UNUSED;
    proc_timer_update(proc);
    flags = spin_lock_irqsave(&tick_post_lock);
    (void)tick_post_unlink(proc);
    spin_unlock_irqrestore(&tick_post_lock, flags);
    flags = tasklist_write_lock();
    pid_remove(proc);
    group_remove(proc);
    key_remove(proc, KEY_PARENT);
    key_remove(proc, KEY_TRACER);
    if (proc->tg && proc->group_link.prev != NULL) {
        chain_unlink(&proc->tg->threads, proc, KEY_GROUP);
    }
    tasklist_write_unlock(flags);
    if (proc->tg) {
        pidfd_id_gone(proc);
    }
    user_put(proc->user_count);
    sched_forget(proc);
    proc_hook_release(proc);
    flags = tasklist_write_lock();
    pid_records--;
    if (proc->prev) {
        proc->prev->next = proc->next;
    } else {
        proc_list = proc->next;
    }
    if (proc->next) {
        proc->next->prev = proc->prev;
    } else {
        proc_tail = proc->prev;
    }
    tasklist_write_unlock(flags);
    if (proc == proc_idle) {
        proc_idle = NULL;
    }
    if (proc->fds && fd_table_put(proc)) {
        fd_table_delete(proc->fds);
    }
    kfree(proc->fd_held);
    proc->fd_held = NULL;
    if (proc->fs && --proc->fs->refs == 0) {
        kfree(proc->fs->cwd_long);
        kfree(proc->fs);
    }
    seccomp_release(proc);
    ns_release(proc);
    kfree(proc->exec_ws);
    path_bufs_free(proc);
    smp_record_quiesce();
    proc_ref_put(proc);
}

/* The sleepers one hold of the run queues' lock wakes, at most, before it
 * lets the lock go and walks the list again. */
#define WAKE_BATCH 16

/* The reasons a pass wakes a timed sleeper for (`timer_pass`): its tick, a
 * setting of the real-time clock (`rt_steps`), or its time of the monotonic
 * clock (`wakeup_ns`). */
#define PASS_TICK 1
#define PASS_TIME 2

/**
 * Whether the pass for the reasons `why`, at the tick `now`, the real-time
 * clock's step count `steps` and the monotonic clock's reading `clock`, is
 * to wake `p`, whose time of the monotonic clock the caller read as `ns`.
 * The caller holds the run queues' lock, which a waker takes to make a
 * sleeper ready, but a sleeper whose condition comes true leaves its wait
 * without it and may start another, so the test is made at the collection
 * and again at the wake (`timer_wake`).
 */
static int timer_due(const process_t *p, int64_t ns, int why, uint64_t now, uint32_t steps,
                     int64_t clock)
{
    if (p->state != PROC_BLOCKED || p->wakeup_tick == 0) {
        return 0;
    }
    if ((why & PASS_TICK) &&
        (now >= p->wakeup_tick || (p->rt_steps != 0 && p->rt_steps != steps))) {
        return 1;
    }
    return (why & PASS_TIME) && ns != 0 && clock >= ns;
}

/**
 * Wake `p`, which `timer_due` found due at the collection, if it is due
 * still: as `sched_wake_due_locked` at its tick, recording the expiry
 * (`waketime_expire`); at its time of the monotonic clock, recording the
 * lateness read at the wake, and not taken from the pass's one reading,
 * which it shares with the sleepers before `p` (`waketime_expire_late`); and
 * at a setting of the real-time clock, with no record, the wait then
 * counting its tick again from the clock as set. A sleep whose time of the
 * monotonic clock has come, with no step of real time since it was counted,
 * is marked expired (`wakeup_fired`), the step count read after the clock,
 * whatever woke it, so that a step after the wake does not revive it. The
 * test is made again here, next to the clear of `wakeup_tick`, since `p`
 * may have left the wait collected and started another since, whose
 * deadline the clear would otherwise take; Linux's timer callback never
 * reaches a sleeper's next sleep, which waits for it (`hrtimer_cancel` in
 * `do_nanosleep`, kernel/time/hrtimer.c:2096, 1501-1512). The time is read
 * once, and the record is the time tested: a new wait sets its time and
 * clears the record only under the run queues' lock (`proc_wait_set`), and
 * accepts a record only of its own time, so no pass marks expired a wait
 * whose time it did not test. Returns the processor to interrupt, or -1.
 * The caller holds the run queues' lock.
 */
static int timer_wake(process_t *p, int why, uint64_t now, uint32_t steps, int64_t clock)
{
    int64_t ns = p->wakeup_ns, late;

    if (!timer_due(p, ns, why, now, steps, clock)) {
        return -1;
    }
    late = ns != 0 ? rtc_monotonic_ns() - ns : -1;
    if (late >= 0 && (p->rt_steps == 0 || p->rt_steps == rtc_step_count())) {
        p->wakeup_fired = ns;
    }
    if (now >= p->wakeup_tick) {
        return sched_wake_due_locked(p, now);
    }
    if (late >= 0) {
        waketime_expire_late(p, late);
    }
    return sched_wake_time_locked(p);
}

/** Expire or rearm an alarm under the timer-list lock, comparing fine
 * alarms with the monotonic clock and coarse ones with the tick count. */
static void alarm_pass(process_t *p, uint64_t now, int64_t clock)
{
    uint64_t alarm_now = p->alarm_fine ? (uint64_t)clock : now;

    if (p->alarm_tick == 0 || p->alarm_due) {
        return;
    }
    if (alarm_now >= p->alarm_tick) {
        p->alarm_due = 1;
        proc_tick_signal(p, SIGALRM);
    } else if (p->alarm_cpu == arch_cpu_id()) {
        if (p->alarm_fine) {
            timer_wake_at((int64_t)p->alarm_tick);
        } else {
            timer_wake_tick(p->alarm_tick);
        }
    }
}

/**
 * A pass over the timer list for the reasons `why`, at the tick `now`. It
 * runs without the big lock, in three steps under the run queues' lock, as
 * Linux's timer base expires its timers under its own lock and wakes each
 * sleeper through `try_to_wake_up` (kernel/time/timer.c:1772-1789,
 * 2389-2410): the records due are collected under the timer list's lock,
 * which is let go, and then each is woken (`timer_wake`), its state and
 * deadline tested under the run queues' lock, so a wait queue's waker and
 * the pass do not both make one ready, and marked woken, as a wait queue's
 * wake marks it, so that the current thread's slice gives way to it
 * (`sched_tick`). The run queues' lock is held across the three, so that no
 * record collected is freed before its wake: `free_process` takes that lock
 * (`sched_forget`) before it frees. A sleeper with a time of the monotonic
 * clock still to come has the interrupt between ticks armed for it again
 * (`timer_wake_at`), however far, since a processor keeps only the earliest
 * time asked of it. At the tick, a real-time timer that is due is marked
 * for a holder of the big lock (`proc_tick_signal`), since a signal is
 * posted under it, and stays due until then; `alarm_due` keeps the next
 * passes from marking it again. The interrupts the wakes ask for go out
 * after the lock. The clocks are read once a pass; the clock decides a
 * time, not the tick count, which runs behind it by up to half a tick.
 */
static void timer_pass(int why, uint64_t now)
{
    uint32_t steps = rtc_step_count();
    int64_t clock = rtc_monotonic_ns();
    process_t *due[WAKE_BATCH];
    process_t *p;
    int n, i;

    do {
        uint32_t flags = sched_lock_take();
        uint64_t kicks = 0;

        n = 0;
        spin_lock(&timer_list_lock);
        work_count[3]++;
        for (p = timers; p; p = p->timer_next) {
            work_count[2]++;
            if (timer_due(p, p->wakeup_ns, why, now, steps, clock)) {
                if (n == WAKE_BATCH) {
                    break;
                }
                due[n++] = p;
            } else if (p->state == PROC_BLOCKED && p->wakeup_tick != 0 &&
                       p->wakeup_cpu == arch_cpu_id()) {
                if (p->wakeup_ns != 0) {
                    timer_wake_at(p->wakeup_ns);
                } else {
                    timer_wake_tick(p->wakeup_tick);
                }
            }
            alarm_pass(p, now, clock);
        }
        spin_unlock(&timer_list_lock);
        for (i = 0; i < n; i++) {
            int kick = timer_wake(due[i], why, now, steps, clock);

            if (kick >= 0) {
                kicks |= (uint64_t)1 << kick;
            }
        }
        sched_lock_give(flags);
        sched_kick_cpus(kicks);
    } while (n == WAKE_BATCH);
}

/**
 * The timed sleepers are nanosleep, poll with a deadline and a wait-queue
 * wait with one, such as the kernel's ping. `signal_post` makes a blocked
 * process ready too: a nanosleep it wakes then ends with -EINTR if it runs
 * again before its deadline tick and the process acts on SIGALRM, and
 * returns 0 if it first runs at that tick or later; a wait that goes on
 * arms its deadline again. The tick count is 64 bits wide and does not wrap,
 * so a deadline is compared with it as it stands. A sleep to an absolute
 * time of real time is woken at the first tick after a setting of the clock
 * (`rt_steps`), and counts its tick again from the clock as set. A sleep
 * with a time of the monotonic clock (`wakeup_ns`) is woken once the clock
 * reaches it, and has the interrupt between ticks armed for it again. The
 * pass is `timer_pass`'s.
 */
void proc_wake_sleepers(uint64_t now)
{
    timer_pass(PASS_TICK | PASS_TIME, now);
}

/**
 * A sleeper woken here is made ready as the tick makes one, and finds its
 * time come when it runs (`sleep_until`, syscall.c). One whose time is
 * still ahead, since the interrupt came a few counts early or was armed for
 * another's time, has its time armed again. The pass is `timer_pass`'s, for
 * the times alone, and reads the clock itself.
 */
void proc_wake_due(void)
{
    timer_pass(PASS_TIME, tick_count());
}

int64_t proc_wait_set(uint64_t tick, int64_t ns, uint32_t steps, int fresh)
{
    uint32_t flags = sched_lock_take();
    int64_t fired;

    current_proc->wakeup_tick = tick;
    current_proc->wakeup_ns = ns;
    current_proc->rt_steps = steps;
    if (fresh) {
        current_proc->wakeup_fired = 0;
    }
    fired = current_proc->wakeup_fired;
    sched_lock_give(flags);
    return fired;
}

uint64_t proc_alarm_at(uint64_t now, uint64_t ticks)
{
    uint64_t at = now + ticks;

    return at != 0 ? at : 1u;
}

/* The last thread group's `serial`. */
static uint64_t tgroup_serials;

struct tgroup *tgroup_new(struct process *leader)
{
    struct tgroup *tg = kzalloc(sizeof(*tg));

    if (tg) {
        tg->refs = 1;
        tg->live = 1;
        tg->leader = leader;
        tg->serial = ++tgroup_serials;
        spin_lock_init(&tg->cpu_lock, "tg->cpu_lock");
        wait_queue_init(&tg->chld);
        wait_queue_init(&tg->gone);
        wait_queue_init(&tg->sigfd);
    }
    return tg;
}

void tgroup_get(struct tgroup *tg)
{
    (void)ref_add(&tg->refs, 1u);
}

/** An epoll registration of a signalfd keeps a record on the signalfd
 * queue of the group that added it, which may outlast the group, so the
 * records are taken off before the group goes (`wq_wake_free`), as
 * Linux's `signalfd_cleanup` (fs/signalfd.c:36-39). */
void tgroup_put(struct tgroup *tg)
{
    if (tg && ref_add(&tg->refs, ~0u) == 1u) {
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
    for (t = tg->threads; t; t = t->group_link.next) {
        *user += t->utime;
        *sys += t->stime;
    }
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

    *minor = tg->min_flt;
    *major = tg->maj_flt;
    for (t = tg->threads; t; t = t->group_link.next) {
        *minor += t->min_flt;
        *major += t->maj_flt;
    }
}

void proc_switches(const process_t *p, unsigned long *voluntary, unsigned long *involuntary)
{
    const struct tgroup *tg = p->tg;
    const process_t *t;

    *voluntary = tg->nvcsw;
    *involuntary = tg->nivcsw;
    for (t = tg->threads; t; t = t->group_link.next) {
        *voluntary += t->nvcsw;
        *involuntary += t->nivcsw;
    }
}

void proc_thread_fold(process_t *t)
{
    struct tgroup *tg = t->tg;
    uint32_t irq = ptimer_times_lock();

    tg->utime += t->utime;
    tg->stime += t->stime;
    t->utime = 0;
    t->stime = 0;
    ptimer_times_unlock(irq);
    tg->min_flt += t->min_flt;
    tg->maj_flt += t->maj_flt;
    tg->nvcsw += t->nvcsw;
    tg->nivcsw += t->nivcsw;
}

process_t *get_process(uint32_t pid)
{
    process_t *p;

    index_assert_held();
    if (!pid_capacity) {
        return NULL;
    }
    for (p = pid_table[pid & (pid_capacity - 1)]; p; p = p->pid_next) {
        work_count[0]++;
        if (p->pid == pid) {
            return p;
        }
    }
    return NULL;
}

/**
 * The walk without a lock: a writer that inserts a record sets its link
 * before the bucket's head, and one that removes a record leaves the
 * record's own link, so a walk that is on a record that leaves goes on along
 * its old chain, and the record stays in the heap until the walk's read
 * section ends (`proc_ref_put`). A growth or an exchange of ids moves
 * records between chains, which may take a walk off the chain it began on;
 * it marks `pid_seq`, and a walk that found nothing then walks again. A
 * record found is taken only while its count is above 0, as Linux's
 * get_task_struct is taken only on a task still in the pid's list.
 */
process_t *get_process_ref(uint32_t pid)
{
    const struct pid_index *index;
    process_t *p;
    uint32_t seq;
    unsigned int refs;

    rcu_read_lock();
    for (;;) {
        seq = pid_seq;
        k_barrier();
        index = pid_index;
        p = NULL;
        if (index != NULL && (seq & 1u) == 0) {
            for (p = index->pid[pid & (index->capacity - 1)]; p != NULL; p = p->pid_next) {
                if (p->pid == pid) {
                    break;
                }
            }
        }
        k_barrier();
        if (p != NULL || ((seq & 1u) == 0 && seq == pid_seq)) {
            break;
        }
    }
    while (p != NULL) {
        refs = p->refs;
        if (refs == 0) {
            p = NULL;
        } else if (ref_cmpxchg(&p->refs, refs, refs + 1u) == refs) {
            break;
        }
    }
    rcu_read_unlock();
    return p;
}

int proc_tid_gone(const process_t *t)
{
    return !t || t->state == PROC_UNUSED ||
           (t->state == PROC_ZOMBIE && t->pid != t->tgid && !(t->ptrace & PT_TRACED));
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
 * (kernel/exit.c:687, 747).
 */
void reparent_children(uint32_t dead_pid)
{
    process_t *dead = get_process(dead_pid);
    process_t *namespace_init = NULL;
    process_t *subreaper = proc_subreaper(dead_pid);
    process_t *p;
    uint32_t reaper = dead != NULL ? ns_reaper(dead) : 0;

    if (init_pid != 0 && dead_pid != init_pid) {
        namespace_init = get_process(init_pid);
    }
    if (reaper != 0 && reaper != dead_pid) {
        namespace_init = get_process(reaper);
    }
    for (p = proc_list; p; p = p->next) {
        process_t *init = namespace_init;

        if (p->parent_pid != dead_pid) {
            continue;
        }
        if (subreaper != NULL) {
            init = subreaper;
        }
        if (init != NULL) {
            proc_set_parent(p, init->pid);
            if (p->pid == p->tgid) {
                p->tg->no_child_signal = 0;
            }
            if (p->state == PROC_ZOMBIE && p->pid == p->tgid && p->tg->live == 0) {
                struct k_siginfo info;

                proc_child_info(p, init, &info);
                signal_post_info(init, SIGCHLD, &info);
                wq_wake_all(&init->tg->chld);
            }
        }
        if (p->pdeath_signal != 0 && p->state != PROC_ZOMBIE) {
            signal_post(p, (int)p->pdeath_signal);
        }
        if (init != NULL && p->pid == p->tgid) {
            pgrp_orphan_signal(p, dead, NULL);
        }
    }
    if (dead != NULL) {
        pgrp_orphan_signal(dead, get_process(dead->parent_pid), dead);
    }
}

/**
 * The rest of `comm` is cleared since prctl's PR_GET_NAME and a core file's
 * prpsinfo copy all of it: a shorter name must leave nothing of a longer one
 * behind it.
 */
void proc_set_comm(process_t *p, const char *path)
{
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
    k_memset(p->comm, 0, sizeof(p->comm));
    for (i = 0; i < (int)sizeof(p->comm) - 1 && base[i]; i++) {
        p->comm[i] = base[i];
    }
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
    sched_make_ready(p);
    kirq_restore(flags);
    return p;
}

void proc_child_info(const process_t *child, const process_t *receiver, struct k_siginfo *info)
{
    uint32_t status = (uint32_t)child->exit_code;

    k_memset(info, 0, sizeof(*info));
    info->pid = pid_seen_by(receiver, child->pid);
    info->uid = ns_uid_from_kernel(proc_userns(receiver), child->ruid);
    if ((status & 0x7Fu) == 0) {
        info->code = CLD_EXITED;
        info->status = (int32_t)((status >> 8) & 0xFFu);
    } else {
        info->code = (status & 0x80u) ? CLD_DUMPED : CLD_KILLED;
        info->status = (int32_t)(status & 0x7Fu);
    }
}
