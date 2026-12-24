/**
 * Check what `proc/futex.c` reads of a thread that may end while it works,
 * the robust futexes a thread's end releases, a wait's deadline, which
 * interrupted calls are restarted, and the bucket locks: a requeued
 * waiter's own unqueue, a wake's last store and a word that is not there
 * under a bucket's lock; and the name of a word in a shared mapping.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: rach2/sys/tick.c rach2/sys/proc/pi_mutex.c rach2/sys/lib/rbtree.c
 * host-deps: tests/host/compat/mmap_lock_host.c
 * host-cflags: -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast
 * host-cflags: -DTICK_HZ=1000
 *
 * The source is included whole, to reach its lists of waiters. User memory
 * is a byte array, and a user address is an offset into it. A copy out to
 * user memory may sleep while its page is brought in, and the model's copy
 * can end the thread that `get_robust_list` names and free its record then,
 * as another process's wait may: the head that thread's list had must still
 * be the one reported, which AddressSanitizer checks by the freed record.
 *
 * The model's fault for a write, which `copy_to_user` takes first, can stand
 * for a sleep in which a waiter runs: with interrupts on, it sets
 * FUTEX_WAITERS in the word a row names, as that waiter would before it
 * sleeps. A thread that ends holding that robust futex must leave the word
 * with FUTEX_WAITERS and FUTEX_OWNER_DIED, and wake the waiter; so must one
 * whose word a thread on another processor changes between the release's
 * load and its compare-and-exchange, which the model's exchange can do with
 * interrupts off, so that the release reads the word again. Of the futex
 * it was taking or giving back, one with no owner must have a waiter woken
 * and be left 0, unless it is a priority-inheritance futex.
 *
 * A fault can also stand for a sleep of some ticks, which a wait's deadline,
 * fixed when the call begins, must count. The model's wait ends at once,
 * noting the tick and the time of the monotonic clock it was armed for. The
 * monotonic clock is the tick count in TICK_NS steps and a place within the
 * tick a row may set. A step row may set the real-time clock
 * in the wait or in the word's read, as another processor would; the
 * setting wakes the wait at the next tick, which the model takes as now,
 * and a wait whose condition does not see the setting sleeps on to the tick
 * it was armed for.
 *
 * A thread's end clears its CLONE_CHILD_CLEARTID word only when another
 * thread uses its address space, which a hold on the record, as a
 * /proc/PID/mem descriptor has, does not count as.
 *
 * A word is read and exchanged under a bucket's lock without a fault; the
 * model can hold one word's page away until a fault brings it in, as a page
 * never touched would be, and the call must let its locks go, bring the
 * page in and start again. The model's spinlocks trap when taken twice and
 * note a second lock taken below the first one's address. No call here takes
 * the big lock, which the model does not have.
 */
#include "proc/futex.c"

extern void *calloc(unsigned long count, unsigned long size);
extern void free(void *ptr);
extern int printf(const char *format, ...);

static process_t self;
struct percpu cpu_table[NR_CPUS] = {{.current = &self}};
volatile uint64_t kernel_ticks;

/** The tick count as the kernel reads it whole: the model's `kernel_ticks`. */
uint64_t tick_count(void)
{
    return kernel_ticks;
}
volatile uint32_t kernel_uptime_seconds;
volatile uint32_t kernel_second_ticks;
static uint8_t user[1024];

/* A tick the timer has raised and the boot processor has not yet counted,
 * which the pending row sets. */
static uint32_t tick_pending;

/** The tick count as the clocks count it: `kernel_ticks` and a pending
 * tick. */
uint64_t rtc_ticks_now(void)
{
    return kernel_ticks + tick_pending;
}

/* The real-time clock's step count and its time in seconds, which the
 * step rows move (`model_step`); and, for the lag rows, whether the clocks
 * go on with the tick from tick 2000, and how far behind it they fall. */
static uint32_t rt_steps = 1u;
static int64_t rt_sec = 100;
static int rt_ticking;
static int64_t rt_lag_ns;
/* The monotonic clock's place within the tick, which the phase row sets;
 * and whether the interrupt between ticks ends a wait of the lag rows at
 * its time of the monotonic clock (`wakeup_ns`), not at its tick. */
static uint32_t mono_phase_ns;
static int fine_wakes;

/** The monotonic clock in nanoseconds: the tick count in TICK_NS steps and
 * the place within the tick, `rt_lag_ns` behind once the tick has passed
 * 2000 in the lag rows, as a clock read between ticks can be behind the
 * tick count. */
static int64_t model_mono_ns(void)
{
    int64_t ns = (int64_t)kernel_ticks * TICK_NS + mono_phase_ns;

    if (rt_ticking && ns > 2000LL * TICK_NS) {
        ns -= rt_lag_ns;
    }
    return ns;
}

/** `rtc_monotonic` as nanoseconds since boot: the model's clock. */
int64_t rtc_monotonic_ns(void)
{
    return model_mono_ns();
}

/** The model's monotonic clock in seconds and nanoseconds. */
void rtc_monotonic(int64_t *seconds, int64_t *nanoseconds)
{
    int64_t ns = model_mono_ns();

    *seconds = ns / 1000000000;
    *nanoseconds = ns % 1000000000;
}

/** The real-time clock's step count (`rtc_step_count`). */
uint32_t rtc_step_count(void)
{
    return rt_steps;
}

/** The tick's counts as one reading, with interrupts off as the kernel's
 * reads them, which on the host's one thread is all one reading needs. */
void tick_now(uint32_t *seconds, uint32_t *second_ticks, uint64_t *ticks)
{
    uint32_t flags = kirq_save();

    *seconds = kernel_uptime_seconds;
    *second_ticks = kernel_second_ticks;
    *ticks = kernel_ticks;
    kirq_restore(flags);
}

/* Thread 5 while it has not ended, and the thread the next copy out ends. */
static process_t *named;
static void (*pi_wait_step)(void);
static int pi_wait_errno;
static process_t *ends_at_copy;
/* The word whose waiter sets FUTEX_WAITERS in the next fault for a write. */
static uint32_t waiters_at;
/* The address whose next fault takes `slow_ticks` ticks, and the tick the
 * last wait was armed for and the step count it kept for the tick's wake. */
static uint32_t slow_at, slow_ticks;
static uint64_t armed;
static int64_t armed_ns;
static uint32_t armed_steps;
/* The seconds a setting of the real-time clock moves it by in the next
 * wait, or in the next fault at `step_at`; 0 for none. With `step_after_fire`,
 * the next wait of the lag rows reaches its time of the monotonic clock, the
 * timer's pass records the expiry (`wakeup_fired`), and the clock is then
 * set by that many seconds before the thread runs; with `fire_late` too,
 * the pass tests the time before the setting and holds its record
 * (`late_fired`) until the thread ends its timed wait, as a pass on another
 * processor that holds the thread's own lock between its test and its
 * record does. */
static int64_t step_in_wait, step_in_fault, step_after_fire, late_fired;
static int fire_late;
static uint32_t step_at;
static struct futex_q waiter;
static struct futex_sleeper waiter_s; /* the model's waiter's sleep */
static int masked, failures, wakes, waits, cmpxchgs;
/* The interrupts the wakes asked for that went out, and those that went
 * out while a bucket's lock was held. */
static int wakes_held;
/* The address space of the model's thread, which every row has but the
 * one that gives it another. */
static struct mm self_mm;
/* The word whose page is not there until a fault for it, and the faults
 * that brought it in. */
static uint32_t absent_at;
static int absent_faults;
/* The lock taken last, and the second locks taken out of address order. */
static int nested_misordered;
static struct spinlock *last_taken;
/* The region every address of the model is in, or NULL for none, and the
 * number of the pages it maps. */
static vma_t *region;
static uint64_t region_id;
/* What the next look for a thread by its number does before it, once, as the
 * thread's end on another processor may. */
static void (*named_step)(void);
/* The blocks of the heap that are in use. */
static int heap_blocks;
/* The word a thread on another processor sets FUTEX_WAITERS in, once, between
 * a load and the compare-and-exchange after it, whatever the interrupts. */
static uint32_t raced_at;

/** Count and print a failure when `c` is false. */
#define CHECK(c, detail)                              \
    do {                                              \
        if (!(c)) {                                   \
            printf("futex-test: fail: %s\n", detail); \
            failures++;                               \
        }                                             \
    } while (0)

/** A setting of the real-time clock `sec` seconds on from where it is, as
 * `rtc_set_realtime` makes on another processor: the step count moves. */
static void model_step(int64_t sec)
{
    rt_sec += sec;
    rt_steps++;
}

/** Whether [addr, addr + len) lies in the model's user memory. */
static int in_user(uint32_t addr, uint32_t len)
{
    return addr != 0 && addr <= sizeof(user) && len <= sizeof(user) - addr;
}

/** The word at user address `addr`. */
static uint32_t word_at(uint32_t addr)
{
    uint32_t w;

    k_memcpy(&w, user + addr, sizeof(w));
    return w;
}

/** Store `w` at user address `addr`. */
static void word_set(uint32_t addr, uint32_t w)
{
    k_memcpy(user + addr, &w, sizeof(w));
}

/** Store `w` at user address `addr` as a long, a word of the robust list. */
static void long_set(uint32_t addr, unsigned long w)
{
    k_memcpy(user + addr, &w, sizeof(w));
}

/** A user span is valid when it lies in the model's user area. */
int user_span_ok(uintptr_t addr, size_t len)
{
    return in_user((uint32_t)addr, (uint32_t)len);
}

/** Bring a range in; a fault for a write taken with interrupts on is a
 * sleep in which the waiter on the word at `waiters_at` sets its bit, and
 * one at `slow_at` a sleep of `slow_ticks` ticks. The page of `absent_at`
 * is there after it. */
int vm_prefault_range(uintptr_t addr, uintptr_t len, int write)
{
    if (!in_user(addr, len)) {
        return 0;
    }
    if (absent_at != 0 && absent_at == addr) {
        absent_at = 0;
        absent_faults++;
    }
    if (write && !masked && waiters_at != 0 && waiters_at == addr) {
        word_set(addr, word_at(addr) | FUTEX_WAITERS);
        waiters_at = 0;
    }
    if (!masked && slow_at != 0 && slow_at == addr) {
        kernel_ticks += slow_ticks;
        slow_at = 0;
    }
    if (step_in_fault != 0 && step_at == addr) {
        model_step(step_in_fault);
        step_in_fault = 0;
    }
    return 1;
}

/**
 * Copy `n` bytes from user address `src` through the model's prefault; 0, or
 * -EFAULT outside user memory.
 */
int copy_from_user(void *dst, const void __user *src, size_t n)
{
    uint32_t at = (uint32_t)(unsigned long)src;

    if (!vm_prefault_range(at, n, 0)) {
        return -EFAULT;
    }
    k_memcpy(dst, user + at, n);
    return 0;
}

/** Copy out, ending the thread `ends_at_copy` first, once, as a sleep for
 * the page could let it end and be reaped. */
int copy_to_user(void __user *dst, const void *src, size_t n)
{
    uint32_t at = (uint32_t)(unsigned long)dst;

    if (ends_at_copy) {
        if (named == ends_at_copy) {
            named = NULL;
        }
        free(ends_at_copy);
        ends_at_copy = NULL;
    }
    if (!vm_prefault_range(at, n, 1)) {
        return -EFAULT;
    }
    k_memcpy(user + at, src, n);
    return 0;
}

/** Whether the word at `addr` may be reached without a fault: aligned, in
 * user memory, and not the word whose page is away. */
static int word_there(uintptr_t addr)
{
    return (addr & 3u) == 0 && in_user((uint32_t)addr, 4) && (absent_at == 0 || absent_at != addr);
}

/** The word at `src`, as one load reads it, or -EFAULT where it is not
 * there; nothing is brought in. */
int get_user_u32_nofault(uint32_t *val, uintptr_t src)
{
    if (!word_there(src)) {
        return -EFAULT;
    }
    *val = word_at((uint32_t)src);
    return 0;
}

/** The word at `dst` exchanged when it holds `old`, as one
 * compare-and-exchange, or -EFAULT where it is not there; counted. */
int cmpxchg_user_u32_nofault(uintptr_t dst, uint32_t old, uint32_t value, uint32_t *prev)
{
    if (!word_there(dst)) {
        return -EFAULT;
    }
    cmpxchgs++;
    if (raced_at != 0 && raced_at == dst) {
        word_set((uint32_t)dst, word_at((uint32_t)dst) | FUTEX_WAITERS);
        raced_at = 0;
    }
    *prev = word_at((uint32_t)dst);
    if (*prev == old) {
        word_set((uint32_t)dst, value);
    }
    return 0;
}

/** Mask interrupts; whether they were masked before. */
uint32_t kirq_save(void)
{
    uint32_t prior = (uint32_t)masked;

    masked = 1;
    return prior;
}

/** Mask interrupts again or not, as `flags` from `kirq_save` says. */
void kirq_restore(uint32_t flags)
{
    masked = (int)flags;
}

/** Take `lock`, trapping when it is held, which on the machine would spin
 * for ever. */
static void host_spin_take(struct spinlock *lock)
{
    if (lock->locked) {
        __builtin_trap();
    }
    lock->locked = 1;
    last_taken = lock;
}

/** Take `lock`. */
void spin_lock(struct spinlock *lock)
{
    host_spin_take(lock);
}

/** Take `lock` as the second of its class, which must lie above the first,
 * the lock taken last and still held. */
void spin_lock_nested(struct spinlock *lock, unsigned int subclass)
{
    (void)subclass;
    if (!last_taken || !last_taken->locked || last_taken >= lock) {
        nested_misordered++;
    }
    host_spin_take(lock);
}

/** Take `lock` if it is free; whether it was. */
int spin_trylock(struct spinlock *lock)
{
    if (lock->locked) {
        return 0;
    }
    host_spin_take(lock);
    return 1;
}

/** Give `lock` back. */
void spin_unlock(struct spinlock *lock)
{
    lock->locked = 0;
}

/** Mask interrupts and take `lock`; whether they were masked before. */
uint32_t spin_lock_irqsave(struct spinlock *lock)
{
    uint32_t flags = kirq_save();

    host_spin_take(lock);
    return flags;
}

/** Give `lock` back and put the interrupt mask back as `flags` says. */
void spin_unlock_irqrestore(struct spinlock *lock, uint32_t flags)
{
    spin_unlock(lock);
    kirq_restore(flags);
}

/** Whether every bucket's lock is free, as each call must leave it. */
static int hb_all_free(void)
{
    int i;

    for (i = 0; i < FUTEX_BUCKETS; i++) {
        if (_futex_hb[i].lock.locked) {
            return 0;
        }
    }
    return 1;
}

/** The one thread besides the caller, pid 5, while it has not ended. */
process_t *get_process(uint32_t pid)
{
    process_t *p;

    if (pid == self.pid && pid != 0) {
        return &self;
    }
    for (p = named; p; p = p->next) {
        if (p->pid == pid) {
            return p;
        }
    }
    return NULL;
}

/** The thread the caller names `pid`; in the model its PID namespace is
 * the first, so the thread with kernel id `pid`. */
process_t *proc_named(uint32_t pid)
{
    return get_process(pid);
}

/** `proc_named` with a reference, which the model does not count. */
process_t *proc_named_ref(uint32_t pid)
{
    if (named_step) {
        void (*step)(void) = named_step;

        named_step = NULL;
        step();
    }
    return proc_named(pid);
}

/** The model's records stay for a whole row. */
void proc_ref_get(process_t *p)
{
    (void)p;
}

/** The model's records stay for a whole row. */
void proc_ref_put(process_t *p)
{
    (void)p;
}

/** PID namespaces are the initial namespace in this model. */
uint32_t pid_seen_by(const process_t *viewer, uint32_t kid)
{
    (void)viewer;
    return kid;
}

/** Priority changes need no processor interrupt in this model. */
void sched_priority_changed(process_t *p)
{
    (void)p;
}

/** The exchange behind `sched_mb`, the barrier between a stored priority and
 * the look at the PI states: one thread here, so a plain swap. */
unsigned int arch_atomic_xchg(volatile unsigned int *p, unsigned int value)
{
    unsigned int was = *p;

    *p = value;
    return was;
}

/* The thread whose lowest inherited priority a PI row watches, or NULL. */
static process_t *prio_watch;
static unsigned int prio_watch_low;

/** Give `p` its inherited priority, which this model keeps on no queue, and
 * note the lowest one `prio_watch` gets. */
void sched_set_inherited(process_t *p, unsigned int prio)
{
    if (p == prio_watch && prio < prio_watch_low) {
        prio_watch_low = prio;
    }
    p->pi_priority = (uint8_t)prio;
}

/** Move the lag rows' clocks on until the monotonic clock reads `ns`. */
static void model_reach(int64_t ns)
{
    ns += rt_lag_ns;
    kernel_ticks = (uint64_t)(ns / TICK_NS);
    mono_phase_ns = (uint32_t)(ns % TICK_NS);
}

/** A wait that ends at its deadline, noting the tick and the time it was
 * armed for. In the lag rows the clocks go on to its tick, or with
 * `fine_wakes` to its time, and with `step_after_fire` to its time, where
 * the timer's wake records the expiry, and the clock is then set. */
int wq_wait_event(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    waits++;
    armed = current_proc->wakeup_tick;
    armed_ns = current_proc->wakeup_ns;
    armed_steps = current_proc->rt_steps;
    if (step_after_fire != 0 && rt_ticking && armed_ns != 0 && !cond(arg)) {
        model_reach(armed_ns);
        if (fire_late) {
            late_fired = armed_ns;
        } else {
            current_proc->wakeup_fired = armed_ns;
        }
        model_step(step_after_fire);
        step_after_fire = 0;
    } else if (step_in_wait != 0) {
        model_step(step_in_wait);
        step_in_wait = 0;
        if (!cond(arg)) {
            kernel_ticks = armed;
        }
    } else if (rt_ticking && !cond(arg)) {
        if (fine_wakes && armed_ns != 0) {
            model_reach(armed_ns);
        } else {
            kernel_ticks = armed;
        }
    }
    if (pi_wait_step) {
        void (*step)(void) = pi_wait_step;

        pi_wait_step = NULL;
        step();
    }
    return pi_wait_errno;
}

/** Set the thread's timed wait as the kernel does, under no lock, since the
 * model has one processor and no timer pass runs beside the thread, and
 * return the expiry record. A record a pass still holds (`late_fired`) is
 * stored first, as the pass that holds the thread's own lock stores it
 * before the change can take that lock. */
int64_t proc_wait_set(uint64_t tick, int64_t ns, uint32_t steps, int fresh)
{
    if (late_fired != 0) {
        current_proc->wakeup_fired = late_fired;
        late_fired = 0;
    }
    current_proc->wakeup_tick = tick;
    current_proc->wakeup_ns = ns;
    current_proc->rt_steps = steps;
    if (fresh) {
        current_proc->wakeup_fired = 0;
    }
    return current_proc->wakeup_fired;
}

/** A wait on no queue, which the model takes as `wq_wait_event`. */
int wq_wait_self(wq_cond_fn cond, void *arg, const char *name)
{
    (void)name;
    return wq_wait_event(NULL, cond, arg);
}

/** The model completes a futex owner's exit before its waiter resumes. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    return wq_wait_event(wq, cond, arg);
}

/** Count a wake of a waiter's queue; the PI exit queue, which every
 * thread's end wakes for the PI waiters of its futexes, is not counted. */
void wq_wake_all(wait_queue_t *wq)
{
    if (wq != &pi_exit_queue) {
        wakes++;
    }
}

/** List the thread of a waiter taken off under a bucket's lock, or given a
 * mutex under the mutex's. */
void sched_wake_list_add(struct wake_list *l, process_t *p)
{
    CHECK(last_taken && masked, "a waiter is taken off under a lock");
    if (l->last) {
        l->last->wake_next = p;
    } else {
        l->first = p;
    }
    l->last = p;
    p->wake_next = WAKE_LIST_END;
}

/** Count the wakes of the threads of `l`, and those made under a bucket's
 * lock. */
void sched_wake_list(const struct wake_list *l)
{
    process_t *p = l->first, *next;

    for (; p != NULL && p != WAKE_LIST_END; p = next) {
        next = p->wake_next;
        p->wake_next = NULL;
        wakes++;
        wakes_held += !hb_all_free();
    }
}

/** The wall clock: 100 s, or where a step row set it; for the lag rows, on
 * with the monotonic clock from tick 2000. */
void get_current_time(int64_t *seconds, int64_t *nanoseconds)
{
    int64_t ns = rt_ticking ? model_mono_ns() - 2000LL * TICK_NS : 0;

    *seconds = rt_sec + ns / 1000000000;
    *nanoseconds = ns % 1000000000;
    if (*nanoseconds < 0) {
        *nanoseconds += 1000000000;
        (*seconds)--;
    }
}

/** The monotonic time at which the model's wall clock reaches `sec` and
 * `nsec`: the monotonic clock now, on by the time from the wall clock now. */
void rtc_mono_of_real(int64_t sec, int32_t nsec, int64_t *mono_sec, int32_t *mono_nsec)
{
    int64_t now, now_ns, ns;

    get_current_time(&now, &now_ns);
    ns = model_mono_ns() + (sec - now) * 1000000000 + (nsec - now_ns);
    *mono_sec = ns / 1000000000;
    *mono_nsec = (int32_t)(ns % 1000000000);
    if (*mono_nsec < 0) {
        *mono_nsec += 1000000000;
        (*mono_sec)--;
    }
}

/** The model's one region, or NULL. */
vma_t *vm_find(vm_space_t *vm, uintptr_t addr)
{
    (void)vm;
    (void)addr;
    return region;
}

/** The number of the pages that the model's region maps. */
uint64_t filemap_id(const struct vm_file *f)
{
    (void)f;
    return region_id;
}

/** Whether [addr, addr + len) is user memory: the model's. */
int user_range_ok(uintptr_t addr, size_t len)
{
    return in_user(addr, len);
}

/** Every call here is a native program's, whose robust list is the
 * native one. */
int in_compat_syscall(void)
{
    return 0;
}

/** futex_waitv's vector or a PI state, from the host's heap. */
void *kmalloc(size_t size)
{
    heap_blocks++;
    return calloc(1, size);
}

/** Give back what `kmalloc` returned. */
void kfree(void *p)
{
    heap_blocks -= p != NULL;
    free(p);
}

/** The name of the caller's private word at `uaddr`. */
static struct futex_key key_of(uint32_t uaddr)
{
    struct futex_key key;

    (void)futex_key(uaddr, 0, &key);
    return key;
}

/** The bucket of the caller's private word at `uaddr`. */
static struct futex_hb *bucket_of(uint32_t uaddr)
{
    struct futex_key key = key_of(uaddr);

    return futex_hash(&key);
}

/** File the model's waiter on the word at `uaddr`, as a sleeping FUTEX_WAIT
 * files itself; the caller's address space names it. */
static void waiter_file(uint32_t uaddr)
{
    k_memset(&waiter, 0, sizeof(waiter));
    k_memset(&waiter_s, 0, sizeof(waiter_s));
    waiter.key = key_of(uaddr);
    waiter.bitset = FUTEX_MATCH_ANY;
    waiter.s = &waiter_s;
    waiter.task = &self;
    futex_queue(&waiter, bucket_of(uaddr));
    wakes = wakes_held = 0;
}

/** Take the model's waiter off its list when no wake did. */
static void waiter_unfile(void)
{
    (void)futex_unqueue_q(&waiter);
}

/**
 * Give the caller a robust list at user address 64: its head, three longs,
 * names the entry at 256 as the list's one when `listed`, and the entry at
 * 128 as the one being taken or given back when `pending`, with
 * `pending_bits` in its low bit. A futex word is 16 bytes past its entry.
 */
static void robust_list_set(int listed, int pending, uint32_t pending_bits)
{
    const uint32_t w = (uint32_t)sizeof(long);

    long_set(64, listed ? 256u : 64u);
    long_set(64 + w, 16u);
    long_set(64 + 2 * w, pending ? 128u | pending_bits : 0u);
    long_set(256, 64u);
    self.robust_list = 64;
    self.robust_len = 3 * w;
}

/**
 * A thread that ends holding a robust futex on its list, while a waiter
 * sets FUTEX_WAITERS in the sleep the fault for the write stands for: the
 * word ends with the waiters bit and FUTEX_OWNER_DIED, and the waiter is
 * woken, and the list is forgotten.
 */
static void owner_released(void)
{
    robust_list_set(1, 0, 0);
    word_set(272, 42u);
    waiters_at = 272;
    waiter_file(272);
    proc_thread_gone(&self);
    CHECK(word_at(272) == (FUTEX_WAITERS | FUTEX_OWNER_DIED),
          "the word keeps the waiters bit a waiter set during the fault");
    CHECK(waiter.woken && wakes == 1, "and the waiter is woken");
    CHECK(wakes_held == 0, "and is made after the bucket's lock is let go");
    CHECK(self.robust_list == 0, "and the thread's list is forgotten");
    if (!waiter.woken) {
        waiter_unfile();
    }
    waiters_at = 0;
}

/**
 * A thread that ends holding a robust futex on its list, while a thread on
 * another processor sets FUTEX_WAITERS between the release's load of the
 * word and its write, with interrupts off: the compare-and-exchange finds
 * the word changed, the release reads it again, and the word ends with the
 * waiters bit and FUTEX_OWNER_DIED, and the waiter is woken.
 */
static void owner_raced(void)
{
    robust_list_set(1, 0, 0);
    word_set(272, 42u);
    raced_at = 272;
    cmpxchgs = 0;
    waiter_file(272);
    proc_thread_gone(&self);
    CHECK(word_at(272) == (FUTEX_WAITERS | FUTEX_OWNER_DIED) && cmpxchgs == 2,
          "a release that a store from another processor raced reads the word again");
    CHECK(waiter.woken && wakes == 1, "and wakes the waiter whose bit it kept");
    if (!waiter.woken) {
        waiter_unfile();
    }
    raced_at = 0;
}

/**
 * The futex a thread was taking or giving back when it ended, the head's
 * pending entry: with no owner in its word, a wake is owed and one waiter
 * is woken with the word left 0; not when it is a priority-inheritance
 * futex, and not when another thread owns it. One the thread owns is
 * released as a listed one is.
 */
static void pending_released(void)
{
    static const struct {
        uint32_t bits;
        uint32_t word;
        uint32_t after;
        int woken;
        const char *what;
    } rows[] = {
        {0u, 0u, 0u, 1, "an unlock the thread stored and did not wake wakes a waiter"},
        {1u, 0u, 0u, 0, "an ownerless priority-inheritance futex wakes no one"},
        {0u, 77u | FUTEX_WAITERS, 77u | FUTEX_WAITERS, 0, "another thread's futex is left"},
        {0u, 42u | FUTEX_WAITERS, FUTEX_WAITERS | FUTEX_OWNER_DIED, 1,
         "a futex the thread holds is released"},
    };
    unsigned int i;

    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        robust_list_set(0, 1, rows[i].bits);
        word_set(144, rows[i].word);
        waiter_file(144);
        proc_thread_gone(&self);
        CHECK(waiter.woken == rows[i].woken && wakes == rows[i].woken, rows[i].what);
        CHECK(word_at(144) == rows[i].after, "and the word is as it should be after");
        if (!waiter.woken) {
            waiter_unfile();
        }
    }
}

/**
 * A thread's end clears the word CLONE_CHILD_CLEARTID named, and wakes its
 * waiter, only when another thread runs in the address space: by the count
 * of its users, not of the holds on its record, which a /proc/PID/mem
 * descriptor adds to.
 */
static void child_tid_cleared(void)
{
    struct mm space;

    k_memset(&space, 0, sizeof(space));
    space.users = 1;
    space.holds = 2;
    self.mm = &space;
    self.clear_child_tid = 700;
    word_set(700, 42u);
    waiter_file(700);
    proc_thread_gone(&self);
    CHECK(word_at(700) == 42u && wakes == 0 && self.clear_child_tid == 0,
          "a thread alone in an address space a descriptor holds leaves its word");
    waiter_unfile();
    space.users = 2;
    self.clear_child_tid = 700;
    waiter_file(700);
    proc_thread_gone(&self);
    CHECK(word_at(700) == 0 && waiter.woken && wakes == 1,
          "a thread that shares its address space clears the word and wakes the waiter");
    if (!waiter.woken) {
        waiter_unfile();
    }
    self.mm = &self_mm;
}

/** Wait on the word at 600, which holds 7, for `sec` s and `nsec` ns from
 * tick `now`, while bringing the word's page in takes `fault` ticks. */
static int32_t timed_wait(uint32_t now, int32_t sec, int32_t nsec, uint32_t fault)
{
    isr_params_t p;
    struct kernel_timespec ts;

    ts.tv_sec = sec;
    ts.tv_nsec = nsec;
    k_memcpy(user + 608, &ts, sizeof(ts));
    word_set(600, 7u);
    kernel_ticks = now;
    absent_at = 600;
    slow_at = 600;
    slow_ticks = fault;
    waits = 0;
    armed = 0;
    k_memset(&p, 0, sizeof(p));
    p.ebx = 600;
    p.ecx = FUTEX_WAIT | FUTEX_PRIVATE_FLAG;
    p.edx = 7;
    p.esi = 608;
    return sys_futex(&p);
}

/**
 * A wait's deadline is fixed when the call begins: a wait of one tick whose
 * page is not there and takes 50 ticks to come in has passed its deadline
 * and ends without sleeping, and a wait of a second from tick 2000 sleeps
 * until a second and a tick later, 2001 + TICK_HZ, whatever the fault took,
 * or until the monotonic clock is a second on from its reading at the call,
 * as Linux's futex_init_timeout fixes the hrtimer's time
 * (kernel/futex/syscalls.c:175-186), by the interrupt between ticks. A wait
 * of a millisecond from half a tick into tick 2000 is armed for that time,
 * 2000.5 ticks and a millisecond, not for whole ticks. A relative timeout
 * of LLONG_MAX seconds and 999999999 ns, which a 64-bit long can give, from
 * a clock a nanosecond into its tick, ends at its tick alone, saturated, as
 * Linux's timespec64_to_ktime and ktime_add_safe saturate it at KTIME_MAX,
 * and adding it to the clock does not overflow.
 */
static void deadline_fixed(void)
{
    isr_params_t p;
    struct kernel_timespec ts;

    CHECK(timed_wait(1000, 0, (int32_t)TICK_NS, 50) == -ETIMEDOUT && waits == 0,
          "a deadline a fault outlasted ends the wait without a sleep");
    CHECK(timed_wait(2000, 1, 0, 50) == -ETIMEDOUT && waits == 1 && armed == 2001u + TICK_HZ &&
              armed_ns == 2000LL * TICK_NS + 1000000000,
          "a wait of a second from tick 2000 sleeps until a second and a tick later");
    mono_phase_ns = TICK_NS / 2u;
    CHECK(timed_wait(2000, 0, 1000000, 0) == -ETIMEDOUT && waits == 1 &&
              armed == 2001u + MS_TO_TICKS(1) &&
              armed_ns == 2000LL * TICK_NS + TICK_NS / 2 + 1000000,
          "a wait of a millisecond is armed for a millisecond after its call");
    mono_phase_ns = 0;
    tick_pending = 1;
    CHECK(timed_wait(2000, 1, 0, 0) == -ETIMEDOUT && waits == 1 && armed == 2002u + TICK_HZ,
          "a wait of a second begun while tick 2001 is pending sleeps until a second and a "
          "tick past the clock's 2001");
    tick_pending = 0;

    if (sizeof(long) > 4u) {
        ts.tv_sec = (long)(~0ul >> 1);
        ts.tv_nsec = 999999999;
        k_memcpy(user + 608, &ts, sizeof(ts));
        word_set(600, 7u);
        kernel_ticks = 3000;
        mono_phase_ns = 1;
        waits = 0;
        armed = 0;
        armed_ns = -1;
        k_memset(&p, 0, sizeof(p));
        p.ebx = 600;
        p.ecx = FUTEX_WAIT | FUTEX_PRIVATE_FLAG;
        p.edx = 7;
        p.esi = 608;
        CHECK(sys_futex(&p) == -ETIMEDOUT && waits == 1 && armed_ns == 0 &&
                  armed == 3001u + (((uint64_t)1 << 40) + 1u) * TICK_HZ,
              "a relative timeout of LLONG_MAX seconds saturates and ends at its tick alone");
        mono_phase_ns = 0;
    }
}

/**
 * How a futex wait a signal interrupted is filed for its restart: one with
 * no timeout keeps the dispatcher's ERESTARTSYS, and a timed one stands for
 * ERESTART_RESTARTBLOCK with its word, value, deadline tick and time of
 * the monotonic clock in the restart block, whose resumption sleeps on to
 * that same time, and ends at once from that time on.
 */
static void restarts(void)
{
    isr_params_t p;

    pi_wait_errno = -EINTR;
    self.restart_kind = RESTART_SYS;
    self.restart.fn = NULL;
    word_set(600, 7u);
    k_memset(&p, 0, sizeof(p));
    p.ebx = 600;
    p.ecx = FUTEX_WAIT | FUTEX_PRIVATE_FLAG;
    p.edx = 7;
    CHECK(sys_futex(&p) == -EINTR && self.restart_kind == RESTART_SYS && !self.restart.fn,
          "a wait with no timeout keeps ERESTARTSYS");
    slow_ticks = 0;
    CHECK(timed_wait(3000, 1, 0, 0) == -EINTR && self.restart_kind == RESTART_BLOCK &&
              self.restart.fn == futex_wait_restart && self.restart.uaddr == 600 &&
              self.restart.val == 7 && self.restart.tick == 3001u + TICK_HZ,
          "a timed wait files its word, value and deadline for restart_syscall");
    pi_wait_errno = 0;
    kernel_ticks = 3000u + TICK_HZ / 2u;
    waits = 0;
    armed = 0;
    armed_ns = 0;
    CHECK(futex_wait_restart(&p) == -ETIMEDOUT && waits == 1 && armed == 3001u + TICK_HZ &&
              armed_ns == 3000LL * TICK_NS + 1000000000 && !self.restart.fn,
          "the resumed wait sleeps to the first deadline and clears the block");
    kernel_ticks = 2999u + TICK_HZ;
    self.restart.fn = futex_wait_restart;
    waits = 0;
    armed = 0;
    CHECK(futex_wait_restart(&p) == -ETIMEDOUT && waits == 1 && armed == 3001u + TICK_HZ,
          "a wait resumed one tick before its time still sleeps to it");
    kernel_ticks = 3000u + TICK_HZ;
    self.restart.fn = futex_wait_restart;
    waits = 0;
    CHECK(futex_wait_restart(&p) == -ETIMEDOUT && waits == 0,
          "a wait resumed at its time ends without a sleep");
    kernel_ticks = 3001u + TICK_HZ;
    self.restart.fn = futex_wait_restart;
    waits = 0;
    CHECK(futex_wait_restart(&p) == -ETIMEDOUT && waits == 0,
          "a wait resumed at its deadline's tick ends without a sleep");
}

/** Wait with FUTEX_WAIT_BITSET and FUTEX_CLOCK_REALTIME on the word at 600,
 * which holds 7, from tick `now` until `at` s of real time. */
static int32_t rt_wait(uint32_t now, int32_t at)
{
    isr_params_t p;
    struct kernel_timespec ts;

    ts.tv_sec = at;
    ts.tv_nsec = 0;
    k_memcpy(user + 608, &ts, sizeof(ts));
    word_set(600, 7u);
    kernel_ticks = now;
    waits = 0;
    armed = 0;
    armed_steps = 0;
    k_memset(&p, 0, sizeof(p));
    p.ebx = 600;
    p.ecx = FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME;
    p.edx = 7;
    p.esi = 608;
    p.ebp = FUTEX_MATCH_ANY;
    return sys_futex(&p);
}

/**
 * A futex wait to a time of real time follows a setting of the clock, as
 * Linux's clock_was_set retriggers its hrtimer (kernel/futex/core.c:143-145,
 * kernel/time/hrtimer.c:951-987). The wait keeps the step count it counted
 * its tick at, for the tick's wake. A step back of a second during the wait
 * counts the tick again and sleeps on to it, a second later; a step forward
 * past the time ends it with ETIMEDOUT without a second sleep. A step during
 * the fault that brings the word's page in, between the deadline and the
 * queueing of the waiter, is counted before the sleep: back, from a time
 * already past, the wait sleeps to the time; forward, past the time, it
 * ends without a sleep. A wait on real time that a signal cut short files
 * the time, and its restart counts the tick from the clock as set then, not
 * from the tick it was first given. `realtime_lag` has the rows of a clock
 * that lags its tick.
 */
static void realtime_steps(void)
{
    isr_params_t p;

    rt_sec = 100;
    step_in_wait = -1;
    CHECK(rt_wait(2000, 101) == -ETIMEDOUT && waits == 2 && armed == 2001u + 2u * TICK_HZ,
          "a step back during a wait on real time sleeps on to the time");
    CHECK(armed_steps == rt_steps, "the wait keeps the step count for the tick's wake");
    rt_sec = 100;
    step_in_wait = 2;
    CHECK(rt_wait(2000, 101) == -ETIMEDOUT && waits == 1 && armed == 2001u + TICK_HZ &&
              armed_steps == rt_steps - 1u,
          "a step forward past the time ends a wait on real time");
    rt_sec = 100;
    step_at = 600;
    absent_at = 600;
    step_in_fault = -2;
    CHECK(rt_wait(2000, 99) == -ETIMEDOUT && waits == 1 && armed == 2001u + TICK_HZ,
          "a step back before the waiter is queued puts a time past ahead again");
    rt_sec = 100;
    absent_at = 600;
    step_in_fault = 2;
    CHECK(rt_wait(2000, 101) == -ETIMEDOUT && waits == 0,
          "a step forward before the waiter is queued ends the wait without a sleep");
    step_at = 0;

    rt_sec = 100;
    pi_wait_errno = -EINTR;
    CHECK(rt_wait(3000, 101) == -EINTR && self.restart_kind == RESTART_BLOCK &&
              self.restart.fn == futex_wait_restart && self.restart.sec == 101 &&
              self.restart.nsec == 0 && (self.restart.flags & FUTEX_CLOCK_REALTIME),
          "a wait on real time files its time for restart_syscall");
    pi_wait_errno = 0;
    model_step(-1);
    kernel_ticks = 3500;
    waits = 0;
    armed = 0;
    k_memset(&p, 0, sizeof(p));
    CHECK(futex_wait_restart(&p) == -ETIMEDOUT && waits == 1 && armed == 3501u + 2u * TICK_HZ &&
              !self.restart.fn,
          "the resumed wait on real time counts its tick from the clock as set");
    rt_sec = 100;
}

/**
 * A wait on real time whose tick comes while the clock read then is still
 * short of the time counts again and sleeps on, since Linux's hrtimer never
 * expires before its clock reaches its time; where the interrupt between
 * ticks comes, it ends the wait in one sleep, when the monotonic clock
 * reaches the time real time reaches it at; and a step back of the clock
 * after that wake, before the thread runs, leaves it ended, as Linux's
 * hrtimer_wakeup clears the sleeper's task and futex_wait returns
 * -ETIMEDOUT, also when the pass tested the time before the step and
 * recorded the expiry after it.
 */
static void realtime_lag(void)
{
    rt_sec = 100;
    rt_ticking = 1;
    rt_lag_ns = 3 * TICK_NS / 2;
    CHECK(rt_wait(2000, 101) == -ETIMEDOUT && waits == 2 && armed == 2003u + TICK_HZ,
          "a wait whose tick comes before the clock reaches its time sleeps on to it");
    fine_wakes = 1;
    CHECK(rt_wait(2000, 101) == -ETIMEDOUT && waits == 1 &&
              armed_ns == 2000LL * TICK_NS + 1000000000 &&
              model_mono_ns() == 2000LL * TICK_NS + 1000000000,
          "the interrupt between ticks ends it once the clock reaches its time");
    fine_wakes = 0;
    step_after_fire = -1;
    CHECK(rt_wait(2000, 101) == -ETIMEDOUT && waits == 1 &&
              model_mono_ns() == 2000LL * TICK_NS + 1000000000,
          "a step back after the timer ended the wait at its time leaves it ended");
    rt_sec = 100;
    step_after_fire = -1;
    fire_late = 1;
    CHECK(rt_wait(2000, 101) == -ETIMEDOUT && waits == 1 && late_fired == 0 &&
              model_mono_ns() == 2000LL * TICK_NS + 1000000000,
          "a step back between the pass's test of the time and its record leaves the "
          "wait ended");
    fire_late = 0;
    step_after_fire = 0;
    rt_ticking = 0;
    rt_lag_ns = 0;
    mono_phase_ns = 0;
}

/**
 * get_robust_list reads the head of thread 5's list before it copies
 * anything out: the first copy ends the thread and frees its record, and the
 * head and the length must still arrive.
 */
static void robust_head_read(void)
{
    isr_params_t p;
    process_t *t = calloc(1, sizeof(*t));

    if (!t) {
        CHECK(0, "the model has a record for thread 5");
        return;
    }
    t->pid = t->tgid = 5;
    t->state = PROC_RUNNING;
    t->robust_list = 0x40;
    named = t;
    ends_at_copy = t;
    k_memset(&p, 0, sizeof(p));
    p.ebx = 5;
    p.ecx = 512;
    p.edx = 520;
    CHECK(sys_get_robust_list(&p) == 0, "get_robust_list of another thread succeeds");
    CHECK(word_at(512) == 0x40, "the head reported is the one the thread had");
    CHECK(word_at(520) == 3 * sizeof(long), "and the length is the head's, three longs");
    CHECK(named == NULL, "the thread ended during the copy");
    if (ends_at_copy) {
        free(ends_at_copy);
        ends_at_copy = NULL;
    }
}

/**
 * A requeue moves a waiter to the second futex's bucket under both buckets'
 * locks, the lower first, and the waiter's own unqueue then finds it there,
 * as Linux's futex_unqueue follows lock_ptr. A wake takes a waiter off,
 * wakes its sleeper and clears its bucket last, so its unqueue finds a wake
 * took it off.
 */
static void bucket_rows(void)
{
    isr_params_t p;

    waiter_file(300);
    k_memset(&p, 0, sizeof(p));
    p.ebx = 300;
    p.ecx = FUTEX_REQUEUE | FUTEX_PRIVATE_FLAG;
    p.edx = 0;
    p.esi = 1;
    p.edi = 304;
    nested_misordered = 0;
    CHECK(bucket_of(300) != bucket_of(304), "the two words hash to two buckets");
    CHECK(sys_futex(&p) == 1 && !waiter.woken && waiter.key.at == 304 &&
              waiter.hb == bucket_of(304),
          "a requeue moves the waiter to the second futex's bucket");
    CHECK(nested_misordered == 0, "and takes the two buckets' locks in address order");
    CHECK(futex_unqueue_q(&waiter) == 1 && waiter.hb == NULL && bucket_of(304)->head == NULL,
          "the waiter's unqueue takes it off the bucket it was moved to");
    waiter_file(400);
    p.ebx = 400;
    p.ecx = FUTEX_WAKE | FUTEX_PRIVATE_FLAG;
    p.edx = 1;
    CHECK(sys_futex(&p) == 1 && waiter.woken && waiter_s.woken && waiter.hb == NULL && wakes == 1,
          "a wake marks the waiter and its sleeper and clears its bucket");
    CHECK(futex_unqueue_q(&waiter) == 0, "and the waiter's unqueue finds a wake took it off");
    CHECK(hb_all_free() && !masked, "every bucket's lock is free and interrupts are on after");
}

/**
 * A word that is not there under its bucket's lock: the call lets its locks
 * go, brings the page in and starts again, as Linux's callers of
 * futex_get_value_locked do. A wait on a word that differs is then EAGAIN
 * with no waiter left filed, and FUTEX_WAKE_OP changes its second word once
 * and wakes the first word's waiter.
 */
static void fault_rows(void)
{
    isr_params_t p;

    word_set(500, 3u);
    absent_at = 500;
    absent_faults = 0;
    k_memset(&p, 0, sizeof(p));
    p.ebx = 500;
    p.ecx = FUTEX_WAIT | FUTEX_PRIVATE_FLAG;
    p.edx = 7;
    CHECK(sys_futex(&p) == -EAGAIN && absent_faults == 1 && bucket_of(500)->head == NULL,
          "a wait whose word was not there brings it in, compares it and files nothing");
    word_set(504, 1u);
    absent_at = 504;
    absent_faults = 0;
    waiter_file(500);
    p.ecx = FUTEX_WAKE_OP | FUTEX_PRIVATE_FLAG;
    p.edx = 1;
    p.esi = 1;
    p.edi = 504;
    p.ebp = ((uint32_t)FUTEX_OP_ADD << 28) | ((uint32_t)FUTEX_OP_CMP_EQ << 24) | (2u << 12) | 1u;
    CHECK(sys_futex(&p) == 1 && word_at(504) == 3u && absent_faults == 1 && waiter.woken,
          "FUTEX_WAKE_OP brings its second word in, changes it once and wakes the first");
    if (!waiter.woken) {
        waiter_unfile();
    }
    CHECK(hb_all_free() && !masked, "every bucket's lock is free and interrupts are on after");
    absent_at = 0;
}

/**
 * A word in a shared mapping is named by the number of the pages mapped and its
 * byte in them, whatever its address, unless it is private; and one in a shared
 * mapping of no file's pages is EFAULT, which bringing it in does not change.
 */
static void name_rows(void)
{
    struct futex_key a, b;
    isr_params_t p;
    vma_t r;

    k_memset(&r, 0, sizeof(r));
    r.type = VM_SHARED;
    r.start = 0;
    r.pgoff = 0x100001u;
    region = &r;
    region_id = 9;
    CHECK(futex_key(520, 1, &a) == 0 && a.object == 9 &&
              a.at == (((uint64_t)0x100001u << PAGE_SHIFT) + 520 + FUTEX_AT_OBJECT),
          "a word in a shared mapping is named by its pages' number and its byte");
    r.start = 256;
    CHECK(futex_key(776, 1, &b) == 0 && futex_match(&a, &b),
          "another mapping of the same pages gives the same name");
    CHECK(futex_key(776, 0, &b) == 0 && !futex_match(&a, &b) && b.at == 776,
          "a private word is named by its address there too");
    region_id = 0;
    k_memset(&p, 0, sizeof(p));
    p.ebx = 520;
    p.ecx = FUTEX_WAIT;
    p.edx = word_at(520);
    CHECK(sys_futex(&p) == -EFAULT, "a wait in a shared mapping of a device is EFAULT");
    p.ecx = FUTEX_WAKE;
    CHECK(sys_futex(&p) == -EFAULT, "and so is a wake");
    region = NULL;
    CHECK(hb_all_free() && !masked, "every bucket's lock is free and interrupts are on after");
}

/** No process here runs another program. */
int proc_exec_read_lock(const struct process *t)
{
    (void)t;
    return 0;
}

/** Nothing was taken. */
void proc_exec_read_unlock(const struct process *t)
{
    (void)t;
}

/** Run the rows; 0 when every check passed, 1 otherwise. */
int main(void)
{
    self.pid = self.tgid = 42;
    self.state = PROC_RUNNING;
    self.mm = &self_mm;
    robust_head_read();
    owner_released();
    owner_raced();
    pending_released();
    child_tid_cleared();
    deadline_fixed();
    restarts();
    realtime_steps();
    realtime_lag();
    bucket_rows();
    fault_rows();
    name_rows();
    if (failures) {
        return 1;
    }
    printf("futex-test: pass: the robust head, the robust release, the child's word, the "
           "deadline, the restarts, the steps of real time, the bucket locks and the names\n");
    return 0;
}
