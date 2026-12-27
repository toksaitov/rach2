/* The walk sequence; the contract is in walkseq.h. */
#include "walkseq.h"

#include "bcache.h"
#include "dcache.h"
#include "debugfs.h"
#include "vfs.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/spinlock.h"
#include "../timer.h"
#include "../mm/usercopy.h"
#include "../proc/process.h"
#include "../proc/wait_queue.h"

/* The sequence and the count of changes under way, which change under
 * `seq_lock` and are read without it (`seq_load`), as Linux reads
 * `mount_lock` and `rename_lock`; the waiters of `vfs_seq_wait` on `seq_wq`,
 * which a zeroed queue serves. */
static struct spinlock seq_lock = SPINLOCK_INIT_NAMED("walkseq");
static uint64_t seq_now;
static uint32_t seq_active;
static wait_queue_t seq_wq;

/* The sequences of the places, of the renames, of the others and of the tables
 * of /sys and /dev, each with the count of its changes under way, which a
 * change moves too when its kind has the sequence's bit, `1 << i`, under
 * `seq_lock` as well. */
struct part_seq {
    uint64_t now;
    uint32_t active;
};

#define PART_PLACES  0 /* WALK_PLACES's */
#define PART_RENAMES 1 /* WALK_RENAME's */
#define PART_OTHERS  2 /* WALK_OTHERS's */
#define PART_TABLES  3 /* WALK_TABLES's, which moves the places' too */
#define WALK_PARTS   4

static struct part_seq parts[WALK_PARTS];

/** The sequence `at`, read without its lock. An i686 reads its halves
 * apart, the high one again after the low one, since a store of it may come
 * between. */
static uint64_t seq_load(const uint64_t *at)
{
#if defined(__x86_64__)
    return *(volatile const uint64_t *)at;
#else
    const volatile uint32_t *half = (const volatile uint32_t *)(const void *)at;
    uint32_t low, high;

    do {
        high = half[1];
        low = half[0];
    } while (half[1] != high);
    return (uint64_t)high << 32 | low;
#endif
}

/** Move the sequence `at` by one, under `seq_lock`. On i686 the high half is
 * stored first, so that no reader finds a value the sequence has had. */
static void seq_step(uint64_t *at)
{
#if defined(__x86_64__)
    *(volatile uint64_t *)at = *at + 1;
#else
    volatile uint32_t *half = (volatile uint32_t *)(void *)at;
    uint64_t next = *at + 1;

    half[1] = (uint32_t)(next >> 32);
    half[0] = (uint32_t)next;
#endif
}

/** The sequence `s` into `*now`, before what it guards is read: 1, or 0 with
 * a change under way. */
static int part_read(const struct part_seq *s, uint64_t *now)
{
    int calm;

    *now = seq_load(&s->now);
    calm = *(const volatile uint32_t *)&s->active == 0;
    k_barrier();
    return calm;
}

/** Whether no change of `s` has begun since it read `now`. */
static int part_still(const struct part_seq *s, uint64_t now)
{
    k_barrier();
    return *(const volatile uint32_t *)&s->active == 0 && seq_load(&s->now) == now;
}

/** Count a change of `s` that begins, under `seq_lock`. */
static void part_enter(struct part_seq *s)
{
    *(volatile uint32_t *)&s->active = s->active + 1;
    seq_step(&s->now);
}

/** Count a change of `s` that ends, under `seq_lock`. */
static void part_leave(struct part_seq *s)
{
    seq_step(&s->now);
    *(volatile uint32_t *)&s->active = s->active - 1;
}

/** Count a change of `kind` that begins, under `seq_lock`. A count goes up
 * before its sequence moves, and both before anything the change stores,
 * which x86 keeps in order. */
static void seq_enter(int kind)
{
    int i;

    *(volatile uint32_t *)&seq_active = seq_active + 1;
    seq_step(&seq_now);
    for (i = 0; i < WALK_PARTS; i++) {
        if (kind & (1 << i)) {
            part_enter(&parts[i]);
        }
    }
}

/** Begin a change, for a thread or for the walk gate, which holds one for
 * a test (`gate_store`). */
static void seq_begin(int kind)
{
    uint32_t flags = spin_lock_irqsave(&seq_lock);

    seq_enter(kind);
    spin_unlock_irqrestore(&seq_lock, flags);
}

/** End a change `seq_begin` began, and wake the waiters, each of which
 * tests whether the changes left under way are its own (`seq_calm`). A
 * sequence moves before its count goes down, so that a reader that finds
 * none under way finds the move too. */
static void seq_end(int kind)
{
    uint32_t flags = spin_lock_irqsave(&seq_lock);
    int i;

    for (i = 0; i < WALK_PARTS; i++) {
        if (kind & (1 << i)) {
            part_leave(&parts[i]);
        }
    }
    seq_step(&seq_now);
    *(volatile uint32_t *)&seq_active = seq_active - 1;
    spin_unlock_irqrestore(&seq_lock, flags);
    wq_wake(&seq_wq, 0);
}

/** Count a change the calling thread has begun as its own. */
static void own_begun(void)
{
    if (current_proc) {
        current_proc->walk_tokens++;
        current_proc->walk_moves++;
    }
}

void vfs_seq_begin_as(int kind)
{
    seq_begin(kind);
    own_begun();
}

void vfs_seq_begin(void)
{
    vfs_seq_begin_as(WALK_PLACES);
}

/** Run the write-back a file system put off to the end of the calling thread's
 * changes, or of its hold of a file's lock (`fs_writeback` in process.h), so
 * that no walk of a path and nobody at that lock waits for the disk. Sleeps. */
static void seq_writeback(void)
{
    block_device_t *dev = (block_device_t *)current_proc->fs_writeback;

    current_proc->fs_writeback = NULL;
    (void)bcache_balance(dev);
}

/** Pay what the calling thread owes (`fs_writeback`) once nothing it is inside
 * puts it off. May sleep. */
static void writeback_owed(void)
{
    if (current_proc->fs_writeback && current_proc->walk_tokens == 0 &&
        current_proc->fs_put_off == 0) {
        seq_writeback();
    }
}

void writeback_put_off(int by)
{
    if (!current_proc) {
        return;
    }
    current_proc->fs_put_off += (uint32_t)by;
    if (by < 0) {
        writeback_owed();
    }
}

/** May sleep (`seq_writeback`). */
void vfs_seq_end_as(int kind)
{
    if (current_proc && current_proc->walk_tokens > 0) {
        current_proc->walk_tokens--;
        current_proc->walk_moves++;
    }
    seq_end(kind);
    if (current_proc) {
        writeback_owed();
    }
}

void vfs_seq_end(void)
{
    vfs_seq_end_as(WALK_PLACES);
}

void vfs_seq_dir_moved(void)
{
    uint32_t flags = spin_lock_irqsave(&seq_lock);

    seq_step(&parts[PART_RENAMES].now);
    seq_step(&seq_now);
    spin_unlock_irqrestore(&seq_lock, flags);
    if (current_proc) {
        current_proc->walk_moves++;
    }
}

int vfs_seq_mine(void)
{
    return current_proc && current_proc->walk_tokens > 0;
}

/** The changes under way the thread `p` has begun itself; 0 for none. */
static uint32_t own_tokens(const process_t *p)
{
    return p ? p->walk_tokens : 0;
}

/** The moves of the sequence the thread `p`'s own changes made; 0 for
 * none. */
static uint64_t own_moves(const process_t *p)
{
    return p ? p->walk_moves : 0;
}

int vfs_seq_read(uint64_t *seq)
{
    uint32_t mine = own_tokens(current_proc);
    uint64_t now = seq_load(&seq_now);
    int calm = *(volatile uint32_t *)&seq_active == mine;

    k_barrier();
    *seq = now - own_moves(current_proc);
    return calm;
}

int vfs_seq_still(uint64_t seq)
{
    k_barrier();
    return *(volatile uint32_t *)&seq_active == own_tokens(current_proc) &&
           seq_load(&seq_now) - own_moves(current_proc) == seq;
}

int vfs_seq_begin_if(uint64_t seq, int kind)
{
    uint32_t mine = own_tokens(current_proc);
    uint64_t moves = own_moves(current_proc);
    uint32_t flags = spin_lock_irqsave(&seq_lock);
    int still = seq_active == mine && seq_now - moves == seq;

    if (still) {
        seq_enter(kind);
    }
    spin_unlock_irqrestore(&seq_lock, flags);
    if (still) {
        own_begun();
    }
    return still;
}

int vfs_tables_read(uint64_t *seq)
{
    return part_read(&parts[PART_TABLES], seq);
}

int vfs_tables_still(uint64_t seq)
{
    return part_still(&parts[PART_TABLES], seq);
}

void walk_count_begin(struct walk_count *c)
{
    *(volatile uint32_t *)&c->active = c->active + 1;
    *(volatile uint32_t *)&c->moves = c->moves + 1;
}

void walk_count_end(struct walk_count *c)
{
    *(volatile uint32_t *)&c->moves = c->moves + 1;
    *(volatile uint32_t *)&c->active = c->active - 1;
}

int walk_count_read(const struct walk_count *c, uint32_t *moves)
{
    int calm;

    *moves = *(const volatile uint32_t *)&c->moves;
    calm = *(const volatile uint32_t *)&c->active == 0;
    k_barrier();
    return calm;
}

int walk_count_still(const struct walk_count *c, uint32_t moves)
{
    k_barrier();
    return *(const volatile uint32_t *)&c->active == 0 &&
           *(const volatile uint32_t *)&c->moves == moves;
}

/** Empty `s`, for a walk that asks as `ask` says. */
static void seen_clear(struct walk_seen *s, int ask)
{
    s->seq = 0;
    s->ask = ask;
    s->own = NULL;
    s->own_moves = 0;
    s->others_read = 0;
    s->raced = 0;
    s->full = 0;
    s->named = 0;
    s->names_now = 0;
    s->dir_mode = 0;
    s->dir_uid = 0;
    s->n = 0;
}

int walk_seen_begin(struct walk_seen *s, const struct walk_count *own)
{
    int calm;

    seen_clear(s, WALK_ASK_PATH);
    s->own = own;
    if (!part_read(&parts[PART_RENAMES], &s->renames)) {
        s->renames = ~(uint64_t)0;
    }
    calm = part_read(&parts[PART_PLACES], &s->places);
    calm = (!own || walk_count_read(own, &s->own_moves)) && calm;
    s->raced = !calm;
    return calm && own_tokens(current_proc) == 0;
}

int walk_seen_begin_all(struct walk_seen *s)
{
    seen_clear(s, current_proc ? WALK_ASK_ALL : WALK_ASK_NONE);
    return !current_proc || vfs_seq_read(&s->seq);
}

int walk_seen_others(struct walk_seen *s)
{
    if (s->ask == WALK_ASK_PATH && !s->others_read) {
        s->others_read = part_read(&parts[PART_OTHERS], &s->others);
        s->raced |= !s->others_read;
        return s->others_read;
    }
    return 1;
}

/** `walk_seen_places_still` of a walk that asks the counts of its path. */
static __inline__ int path_places_still(const struct walk_seen *s)
{
    return part_still(&parts[PART_PLACES], s->places) &&
           (!s->own || walk_count_still(s->own, s->own_moves));
}

int walk_seen_places_still(const struct walk_seen *s)
{
    if (s->ask != WALK_ASK_PATH) {
        return s->ask == WALK_ASK_NONE || vfs_seq_still(s->seq);
    }
    return path_places_still(s);
}

int walk_seen_above_still(const struct walk_seen *s)
{
    return walk_seen_places_still(s) &&
           (s->ask != WALK_ASK_PATH || part_still(&parts[PART_RENAMES], s->renames));
}

/* A wait of `vfs_seq_wait`: the thread, and the sequence at which too many
 * changes have passed it by. */
struct seq_waiter {
    const process_t *p;
    uint64_t past;
};

/** The wait condition of `vfs_seq_wait`: no change is under way but those
 * the waiting thread has begun itself, whose tokens are counted there, since
 * the condition may be tested by the thread that wakes it; or too many have
 * passed. */
static int seq_calm(void *arg)
{
    const struct seq_waiter *w = arg;
    uint32_t flags = spin_lock_irqsave(&seq_lock);
    int calm = seq_active == own_tokens(w->p) || seq_now >= w->past;

    spin_unlock_irqrestore(&seq_lock, flags);
    return calm;
}

void vfs_seq_wait(uint64_t *seq)
{
    struct seq_waiter w;

    w.p = current_proc;
    w.past = seq_load(&seq_now) + 2 * SEQ_PASSED;
    while (!vfs_seq_read(seq) && current_proc) {
        walk_gate(WALK_GATE_WAIT);
        if (seq_load(&seq_now) >= w.past) {
            vfs_seq_lost(SEQ_TURNS);
            w.past = seq_load(&seq_now) + 2 * SEQ_PASSED;
        }
        wq_wait_event_nointr(&seq_wq, seq_calm, &w);
    }
}

void vfs_stamp_set(uint64_t seq, int on)
{
    if (current_proc) {
        current_proc->walk_stamp = seq;
        current_proc->walk_stamp_on = on;
        current_proc->walk_stamp_named = 0;
    }
}

void walk_seen_stamp(const struct walk_seen *s)
{
    vfs_stamp_set(s->seq, s->ask != WALK_ASK_NONE);
    if (current_proc) {
        current_proc->walk_stamp_named = s->named;
        current_proc->walk_stamp_names = s->names_now;
    }
}

void vfs_stamp_init(struct vfs_stamp *st, uint64_t seq, int on)
{
    st->seq = seq;
    st->on = on;
    st->named = 0;
    st->renames = 0;
    st->path = NULL;
    st->also = NULL;
}

void vfs_stamp_get(struct vfs_stamp *st)
{
    vfs_stamp_init(st, current_proc ? current_proc->walk_stamp : 0,
                   current_proc ? current_proc->walk_stamp_on : 0);
    if (current_proc) {
        st->named = current_proc->walk_stamp_named;
        st->renames = current_proc->walk_stamp_names;
    }
}

/** A change under way elsewhere is no reason for a 0 here: the stamp then
 * does not hold (`vfs_stamp_still`), and a call that needs it goes again. */
int walk_seen_still(struct walk_seen *s)
{
    s->named = part_read(&parts[PART_RENAMES], &s->names_now);
    if (s->ask != WALK_ASK_PATH) {
        return walk_seen_places_still(s);
    }
    (void)vfs_seq_read(&s->seq);
    return path_places_still(s) && dcache_seen_still(s) &&
           (!s->others_read || part_still(&parts[PART_OTHERS], s->others));
}

int walk_seen_calm(struct walk_seen *s)
{
    return vfs_seq_still(s->seq) || walk_seen_still(s);
}

int walk_seen_raced(struct walk_seen *s)
{
    return s->raced || !walk_seen_still(s);
}

/* The tick, its low half, until which the changes of names wait, or 0
 * (`seq_crowded`), the thread that lost last, whose call ends the wait, and
 * where they sleep (`vfs_seq_give_way`). A store lost to another only shortens
 * that. */
static volatile uint32_t crowd_until;
static const process_t *volatile crowd_by;
static wait_queue_t crowd_wq;

void vfs_seq_lost(uint32_t times)
{
    const process_t *was = crowd_by;

    if (times >= SEQ_TURNS) {
        crowd_until = ((uint32_t)kernel_ticks + MS_TO_TICKS(SEQ_CROWD_MS)) | 1;
        crowd_by = current_proc;
        if (was && was != current_proc) {
            wq_wake_all(&crowd_wq);
        }
        if (current_proc) {
            current_proc->walk_crowd = 1;
        }
    }
}

void vfs_seq_lost_end(void)
{
    current_proc->walk_crowd = 0;
    if (crowd_by == current_proc) {
        crowd_by = NULL;
        crowd_until = 0;
        wq_wake_all(&crowd_wq);
    }
}

/** Whether a walk that lost too often keeps the changes of names back. */
static int seq_crowded(void)
{
    uint32_t until = crowd_until;

    if (until && (int32_t)(until - (uint32_t)kernel_ticks) <= 0) {
        crowd_until = until = 0;
    }
    return until != 0;
}

/* A change of a name that waits: the thread that kept it back when it came, and
 * the tick at which it goes on in any case. */
struct crowd_waiter {
    const process_t *by;
    uint64_t until;
};

/** The wait condition of `vfs_seq_give_way`: the call that kept the change back
 * has ended, or another keeps the changes back now, or the time is over. */
static int crowd_over(void *arg)
{
    const struct crowd_waiter *w = arg;

    return crowd_by != w->by || !seq_crowded() || tick_count() >= w->until;
}

void vfs_seq_give_way(void)
{
    struct crowd_waiter w;

    w.by = crowd_by;
    if (current_proc && w.by && seq_crowded()) {
        w.until = tick_count() + MS_TO_TICKS(SEQ_CROWD_MS);
        current_proc->wakeup_tick = w.until;
        (void)wq_wait_event_nointr(&crowd_wq, crowd_over, &w);
        current_proc->wakeup_tick = 0;
    }
}

/** Note that a stamp of the calling thread no longer holds, for the walk
 * gate, for its next walk (`vfs_stamp_failed`) and for the changes that made
 * it lose (`vfs_seq_lost`): 0. */
static int stamp_moved(void)
{
    if (current_proc) {
        current_proc->walk_moved = 1;
        vfs_seq_lost(++current_proc->walk_lost);
    }
    walk_gate(WALK_GATE_RETRY);
    return 0;
}

/** Note that a stamp of the calling thread held, which ends its losses in a
 * row: 1. */
static int stamp_held(void)
{
    if (current_proc && current_proc->walk_lost) {
        current_proc->walk_lost = 0;
    }
    return 1;
}

int vfs_stamp_failed(void)
{
    int moved = current_proc && current_proc->walk_moved;

    if (moved) {
        current_proc->walk_moved = 0;
    }
    return moved;
}

int vfs_stamp_holds(const struct vfs_stamp *st)
{
    if (st->path) {
        return walk_seen_still(st->path) && (!st->also || walk_seen_still(st->also));
    }
    return !st->on || vfs_seq_still(st->seq);
}

int vfs_stamp_named(const struct vfs_stamp *st)
{
    return st->named && part_still(&parts[PART_RENAMES], st->renames);
}

int vfs_stamp_still(const struct vfs_stamp *st)
{
    if (vfs_stamp_holds(st)) {
        return stamp_held();
    }
    if (st->path) {
        walk_gate(WALK_GATE_RETRY);
        return 0;
    }
    return stamp_moved();
}

int vfs_consume_still(void)
{
    return !current_proc || !current_proc->walk_consume ||
           vfs_stamp_still(current_proc->walk_consume);
}

int vfs_stamp_begin_as(const struct vfs_stamp *st, int kind)
{
    if (!st->on) {
        vfs_seq_begin_as(kind);
        return 1;
    }
    return vfs_seq_begin_if(st->seq, kind) ? stamp_held() : stamp_moved();
}

int vfs_stamp_begin(const struct vfs_stamp *st)
{
    return vfs_stamp_begin_as(st, WALK_PLACES);
}

/*
 * The walk gate, /sys/kernel/debug/vfs/walk_gate. The thread `walk_gate_pid`
 * counts each WALK_GATE_ event it reaches, and the first time it reaches
 * `gate_stop` sleeps there until a write of `release`, so that a test can
 * change the tree at a known point of a walk and then let it go on; all
 * under `gate_lock`. `gate_stop` is -1 once that stop is used. The gate
 * also holds up to GATE_TOKENS changes open for a test (`gate_tokens`),
 * arms one fault of a type's hand-back for a thread (`gate_fault`), and
 * one failed read of the block cache for a thread (`gate_ioerr`).
 */
#define GATE_TOKENS 2

static struct spinlock gate_lock = SPINLOCK_INIT_NAMED("walkgate");
int walk_gate_pid;
static int gate_stop = -1;
static int gate_released;
static int gate_waiting;
static int gate_tokens;
static int gate_fault;
static int gate_ioerr;
static uint32_t gate_count[WALK_GATE_EVENTS];
static wait_queue_t gate_wq;

/* The events' names, in the order of their numbers. */
static const char *const gate_names[WALK_GATE_EVENTS] = {
    "full", "unlocked", "miss", "lookup", "restart", "handoff", "retry", "wait",
    "load", "read",     "link", "effect", "dotdot",  "follow",  "done",  "cached"};

/** The wait condition of `walk_gate`: the stop is released. */
static int gate_open(void *arg)
{
    (void)arg;
    return gate_released;
}

int walk_gate_armed(void)
{
    int pid = *(volatile int *)&walk_gate_pid;

    return pid && current_proc && pid == (int)current_proc->pid;
}

void walk_gate(int event)
{
    uint32_t flags;
    int stop;

    if (!walk_gate_pid || !current_proc || event < 0 || event >= WALK_GATE_EVENTS) {
        return;
    }
    flags = spin_lock_irqsave(&gate_lock);
    stop = walk_gate_pid == (int)current_proc->pid;
    if (stop) {
        gate_count[event]++;
        stop = event == gate_stop;
    }
    if (stop) {
        gate_stop = -1;
        gate_waiting = 1;
    }
    spin_unlock_irqrestore(&gate_lock, flags);
    if (stop) {
        (void)wq_wait_event_as(&gate_wq, gate_open, NULL, "walk_gate");
        flags = spin_lock_irqsave(&gate_lock);
        gate_waiting = 0;
        spin_unlock_irqrestore(&gate_lock, flags);
    }
}

/** Whether the thread number `*armed` is the calling thread's, which this
 * disarms: the step of `walk_gate_fault` and `walk_gate_ioerr`. */
static int gate_once(int *armed)
{
    uint32_t flags;
    int hit;

    if (!*armed || !current_proc) {
        return 0;
    }
    flags = spin_lock_irqsave(&gate_lock);
    hit = *armed == (int)current_proc->pid;
    if (hit) {
        *armed = 0;
    }
    spin_unlock_irqrestore(&gate_lock, flags);
    return hit;
}

int walk_gate_fault(void)
{
    return gate_once(&gate_fault);
}

int walk_gate_ioerr(void)
{
    return gate_once(&gate_ioerr);
}

/** The block cache's check before a read from a device: the walk gate's
 * WALK_GATE_READ, and the failure `ioerr` arms (`walk_gate_ioerr`). */
static int gate_read_check(void)
{
    walk_gate(WALK_GATE_READ);
    return walk_gate_ioerr();
}

/* A line of the gate's text being made: `len` counts every byte, and those
 * past `cap` are not stored. */
struct gate_text {
    char *buf;
    uint32_t cap;
    uint32_t len;
};

/** Add the string `s` to `t`. */
static void gate_str(struct gate_text *t, const char *s)
{
    while (*s) {
        if (t->len < t->cap) {
            t->buf[t->len] = *s;
        }
        t->len++;
        s++;
    }
}

/** Add ` NAME N` to `t`, with `n` in decimal. */
static void gate_num(struct gate_text *t, const char *name, uint32_t n)
{
    char digits[12];
    int i = (int)sizeof(digits) - 1;

    digits[i] = '\0';
    do {
        digits[--i] = (char)('0' + n % 10u);
        n /= 10u;
    } while (n != 0);
    gate_str(t, " ");
    gate_str(t, name);
    gate_str(t, " ");
    gate_str(t, digits + i);
}

/** The gate's state as one line: `pid P stop E waiting W`, the count of
 * each event by its name, E being `-` once the stop is used or released,
 * and `tokens T active A`, the changes the gate holds open and all those under
 * way. */
static int32_t gate_show(void *data, char *buf, uint32_t cap)
{
    struct gate_text t;
    uint32_t flags = spin_lock_irqsave(&gate_lock);
    uint32_t count[WALK_GATE_EVENTS];
    int pid = walk_gate_pid, stop = gate_stop, waiting = gate_waiting, tokens = gate_tokens;
    uint32_t active;
    int i;

    for (i = 0; i < WALK_GATE_EVENTS; i++) {
        count[i] = gate_count[i];
    }
    spin_unlock_irqrestore(&gate_lock, flags);
    flags = spin_lock_irqsave(&seq_lock);
    active = seq_active;
    spin_unlock_irqrestore(&seq_lock, flags);
    (void)data;
    t.buf = buf;
    t.cap = cap;
    t.len = 0;
    gate_num(&t, "pid", (uint32_t)pid);
    gate_str(&t, " stop ");
    gate_str(&t, stop < 0 ? "-" : gate_names[stop]);
    gate_num(&t, "waiting", (uint32_t)waiting);
    for (i = 0; i < WALK_GATE_EVENTS; i++) {
        gate_num(&t, gate_names[i], count[i]);
    }
    gate_num(&t, "tokens", (uint32_t)tokens);
    gate_num(&t, "active", active);
    gate_str(&t, "\n");
    return (int32_t)t.len;
}

/**
 * Begin a change the gate holds open, with `open` set, or end the last it
 * holds: 0, or -EBUSY past GATE_TOKENS and -ENOENT with none to end. A
 * test holds changes open so to show that a walk takes no snapshot while
 * one is under way, nor while one of two overlapping is.
 */
static int gate_token(int open)
{
    uint32_t flags = spin_lock_irqsave(&gate_lock);
    int ok = open ? gate_tokens < GATE_TOKENS : gate_tokens > 0;

    if (ok) {
        gate_tokens += open ? 1 : -1;
    }
    spin_unlock_irqrestore(&gate_lock, flags);
    if (!ok) {
        return open ? -EBUSY : -ENOENT;
    }
    if (open) {
        seq_begin(WALK_PLACES);
    } else {
        seq_end(WALK_PLACES);
    }
    return 0;
}

/**
 * Move every sequence by 2^32 with no change under way, for a test that a
 * stamp or a walk that read one before compares unequal, as it would not in
 * 32 bits: a sequence only grows, so this takes no value back.
 */
static void gate_advance(void)
{
    const uint64_t wide = (uint64_t)0x10000u * 0x10000u;
    uint32_t flags = spin_lock_irqsave(&seq_lock);
    int i;

    seq_now += wide;
    for (i = 0; i < WALK_PARTS; i++) {
        parts[i].now += wide;
    }
    spin_unlock_irqrestore(&seq_lock, flags);
}

/** Let a thread stopped at the gate go on, and stop no more: `off` clears
 * the gate as well, its fault and the changes it holds open, `release`
 * keeps its counts. */
static void gate_let_go(int off)
{
    uint32_t flags = spin_lock_irqsave(&gate_lock);

    gate_released = 1;
    gate_stop = -1;
    if (off) {
        walk_gate_pid = 0;
        gate_fault = 0;
        gate_ioerr = 0;
    }
    spin_unlock_irqrestore(&gate_lock, flags);
    wq_wake(&gate_wq, 0);
    while (off && gate_token(0) == 0) {
    }
}

/** The thread number in `line` from `*i` on, and `*i` past it; 0 for
 * none. */
static uint32_t gate_pid_at(const char *line, uint32_t *i)
{
    uint32_t pid = 0;

    while (line[*i] >= '0' && line[*i] <= '9' && pid < 100000000u) {
        pid = pid * 10u + (uint32_t)(line[(*i)++] - '0');
    }
    return pid;
}

/** Whether the string `s` is the word `w`. */
static int gate_word(const char *s, const char *w)
{
    while (*w && *s == *w) {
        s++;
        w++;
    }
    return *s == '\0' && *w == '\0';
}

/** Whether `line` begins with the word `w` and a space. */
static int gate_verb(const char *line, const char *w)
{
    while (*w && *line == *w) {
        line++;
        w++;
    }
    return *w == '\0' && *line == ' ';
}

/** `fault PID` or `ioerr PID` of `line`, `n` bytes, into `*armed`: 0, or
 * -EINVAL. */
static int gate_once_text(const char *line, uint32_t n, int *armed)
{
    uint32_t i = 6, pid = gate_pid_at(line, &i);
    uint32_t flags;

    if (pid == 0 || i != n) {
        return -EINVAL;
    }
    flags = spin_lock_irqsave(&gate_lock);
    *armed = (int)pid;
    spin_unlock_irqrestore(&gate_lock, flags);
    return 0;
}

/**
 * Leave the next walk of the calling process's root, when the root is on a
 * disk, to read the disk: the dirty blocks of every mount written
 * (`vfs_sync_all`), the names of the file system the root lies on forgotten
 * (`vfs_root_forget_names`), which puts back the nodes only they held, and
 * every clean block the cache holds for no one given back. A test's way to
 * make a lookup cold, as Linux's `echo 3 > /proc/sys/vm/drop_caches` does.
 * May sleep.
 */
static void gate_cold(void)
{
    uint32_t written = 0;

    (void)vfs_sync_all(NULL);
    vfs_root_forget_names();
    (void)bcache_shrink(0xFFFFFFFFu, 0, &written);
}

/** `arm PID EVENT` of `line`, `n` bytes: 0, or -EINVAL. */
static int gate_arm_text(const char *line, uint32_t n)
{
    uint32_t i = 4, pid = gate_pid_at(line, &i);
    uint32_t flags;
    int ev = 0;

    if (pid == 0 || i >= n || line[i] != ' ') {
        return -EINVAL;
    }
    while (ev < WALK_GATE_EVENTS && !gate_word(line + i + 1, gate_names[ev])) {
        ev++;
    }
    if (ev == WALK_GATE_EVENTS && gate_word(line + i + 1, "count")) {
        ev = -1;
    } else if (ev == WALK_GATE_EVENTS) {
        return -EINVAL;
    }
    flags = spin_lock_irqsave(&gate_lock);
    for (i = 0; i < WALK_GATE_EVENTS; i++) {
        gate_count[i] = 0;
    }
    walk_gate_pid = (int)pid;
    gate_stop = ev;
    gate_released = 0;
    spin_unlock_irqrestore(&gate_lock, flags);
    return 0;
}

/**
 * A write to the gate: `arm PID EVENT` counts the events of the thread PID
 * from zero and stops it the first time it reaches EVENT, one of the names
 * of `gate_names`, or nowhere for "count"; `release` lets it go on; `off`
 * lets it go, stops counting and ends the changes the gate holds; `begin`
 * and `end` begin and end a change the gate holds (`gate_token`);
 * `advance` moves the sequences by 2^32 (`gate_advance`); `fault PID` arms
 * one fault of a hand-back for the thread PID (`walk_gate_fault`); `ioerr
 * PID` one failed read of the block cache for it (`walk_gate_ioerr`); and
 * `cold` leaves the next walk to read the disk (`gate_cold`). `len`, or
 * -EINVAL for another text, `gate_token`'s error, or -EFAULT.
 */
static int32_t gate_store(void *data, const char __user *ubuf, uint32_t len)
{
    char line[40];
    uint32_t n = len;
    int rc = -EINVAL;

    (void)data;
    if (len == 0 || len >= sizeof(line)) {
        return -EINVAL;
    }
    if (copy_from_user(line, ubuf, len) != 0) {
        return -EFAULT;
    }
    if (line[n - 1] == '\n') {
        n--;
    }
    line[n] = '\0';
    if (gate_word(line, "release") || gate_word(line, "off")) {
        gate_let_go(line[0] == 'o');
        rc = 0;
    } else if (gate_word(line, "begin") || gate_word(line, "end")) {
        rc = gate_token(line[0] == 'b');
    } else if (gate_word(line, "advance")) {
        gate_advance();
        rc = 0;
    } else if (gate_word(line, "cold")) {
        gate_cold();
        rc = 0;
    } else if (gate_verb(line, "fault")) {
        rc = gate_once_text(line, n, &gate_fault);
    } else if (gate_verb(line, "ioerr")) {
        rc = gate_once_text(line, n, &gate_ioerr);
    } else if (gate_verb(line, "arm")) {
        rc = gate_arm_text(line, n);
    }
    return rc != 0 ? rc : (int32_t)len;
}

static const struct debugfs_text_ops gate_ops = {gate_show, gate_store};

void walk_gate_init(void)
{
    if (debugfs_create_text("vfs/walk_gate", 0600u, &gate_ops, NULL) != 0) {
        klog(KLOG_WARN, "vfs", "debugfs: walk_gate not registered");
        return;
    }
    bcache_set_read_check(gate_read_check);
}
