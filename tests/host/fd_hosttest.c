/**
 * fd_hosttest.c: the descriptor tables and open file descriptions of
 * rach2/sys/fs/fd.c, and the process allocation of rach2/sys/proc/process.c
 * that makes a table, with the boot's numbering that leaves pid 1 to init.
 *
 * host-deps: tests/host/compat/hrtimer_host.c
 * host-deps: tests/host/compat/vfs_name_none.c
 * host-deps: rach2/sys/fs/fd.c rach2/sys/lib/kstring.c
 * host-deps: rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/spinlock_host.c
 * host-deps: rach2/sys/lib/rcu.c rach2/sys/lib/rbtree.c
 * host-deps: tests/host/compat/host_threads.c
 * host-deps: rach2/sys/proc/proc_hooks.c
 * host-deps: rach2/sys/proc/cred.c
 * host-cflags: -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast
 * host-cflags: -pthread
 *
 * The heap counts the allocations live in `allocations`; a row that sets
 * `fail_after` to N lets N more succeed and fails every one after. The
 * namespace lock of the model completes a pending move of a node, as a
 * writer that held the lock would, when a description's owner takes it. A
 * handle read before that wait would still name the old node, though
 * `fd_ofd_repoint` has updated the description. The row of the status flags
 * runs two host threads on one description at once.
 *
 * The atomic exchanges are the test's, over the compiler's builtins, so
 * that the rows of a lookup or a call's end racing another sharer's close,
 * dup2 or growth can act as that sharer just before or just after the
 * exchange that sets or clears a hold (`race_before`, `race_after`). The
 * grace periods are the real ones of rach2/sys/lib/rcu.c, run by `grace`.
 *
 * No row makes a kernel thread, so the functions of process.c that do are
 * private here, for the compiler to discard.
 */
struct process;
static void setup_process_stack(struct process *proc, void (*entry_point)(void));
static struct process *kthread_create(const char *name, void (*entry)(void));
static struct process *kthread_create_data(const char *name, void (*entry)(void), void *data);
#include "fs/vfs.h"
#include "io/inotify.h"
#include "compat/waketime_none.h"
#include "lib/kerrno.h"
#include "mm/kheap.h"
#include "proc/process.c"
#include "ns_first.h"
#include "host_threads.h"

extern void *calloc(unsigned long count, unsigned long size);
extern void free(void *ptr);
extern int printf(const char *format, ...);
extern void exit(int status);
volatile uint32_t init_pid;
volatile uint64_t kernel_ticks;

/** Whether an end leaves a process group orphaned: never in the model. */
int pgrp_may_orphan(const process_t *member, const process_t *parent)
{
    (void)member;
    (void)parent;
    return 0;
}

/** Signal an orphaned process group: none is left orphaned in the model. */
void pgrp_orphan_signal(const process_t *member, const process_t *parent, const process_t *ignored)
{
    (void)member;
    (void)parent;
    (void)ignored;
}

/** The console's count of vhangups: none in the model. */
uint32_t tty_console_vhangups(void)
{
    return 0;
}

/** The tick count as the kernel reads it whole: the model's `kernel_ticks`. */
uint64_t tick_count(void)
{
    return kernel_ticks;
}

/** `n` divided by `d`, with the remainder in `*rem` when it is not NULL:
 * the host's division, which the kernel's `tick_div64` gives. */
uint64_t tick_div64(uint64_t n, uint64_t d, uint64_t *rem)
{
    if (rem) {
        *rem = n % d;
    }
    return n / d;
}

/** Nothing: no sleeper here has a time between ticks to arm. */
void timer_wake_at(int64_t ns)
{
    (void)ns;
}

/** 0: no sleeper here has a time between ticks to reach. */
int64_t rtc_monotonic_ns(void)
{
    return 0;
}

/** The real-time clock's step count, which no row moves (`rtc_step_count`). */
uint32_t rtc_step_count(void)
{
    return 1u;
}

const struct vfs_type vfs_krffs_type = {0, 0, 0, 1, 0, 0};
static const struct vfs_type other_type = {0, 0, 0, 1, 0, 0};
static const struct vfs_type plain_type = {0, 0, 0, 0, 0, 0};
static const struct vfs_type unlocked_type = {
    .name = "unlocked", .reads_unlocked = 1, .ends_unlocked = 1};
static struct open_file *reader;
static int old_node, new_node;
static int pending, depth, waits, fails;
static int fail_after = -1;
static int allocations;

/** Record a failed invariant without hiding later checks. */
static void check(int ok, const char *what)
{
    if (!ok) {
        printf("fd_hosttest: fail: %s\n", what);
        fails++;
    }
}

/* The description both threads of `status_flags_row` change, and the
 * changes each saw lost. */
static struct open_file status_ofd;
static volatile int status_lost[2];

/** One thread of `status_flags_row`: set and clear its own bit of the
 * status flags, OFD_NONBLOCK or OFD_APPEND, and count each change the other
 * thread's change undid. */
static void *status_rounds(void *arg)
{
    int me = (int)(uintptr_t)arg;
    uint32_t bit = me ? OFD_APPEND : OFD_NONBLOCK;
    int i;

    for (i = 0; i < 1000000; i++) {
        fd_ofd_status_set(&status_ofd, bit, bit);
        status_lost[me] += !(*(volatile uint32_t *)&status_ofd.status_flags & bit);
        fd_ofd_status_set(&status_ofd, bit, 0u);
        status_lost[me] += (*(volatile uint32_t *)&status_ofd.status_flags & bit) != 0;
    }
    return NULL;
}

/**
 * F_SETFL runs without the big lock beside FIONBIO and mq_setattr, so each
 * change of a description's status flags is one atomic step
 * (`fd_ofd_status_set`): two threads that change one bit each of one
 * description lose none of their changes, which two plain stores would.
 */
static void status_flags_row(void)
{
    static void *const args[2] = {(void *)0, (void *)1};

    if (host_threads_run(2, status_rounds, args) != 0) {
        check(0, "both threads of the status flags' row start and are joined");
        return;
    }
    check(status_lost[0] == 0 && status_lost[1] == 0 && status_ofd.status_flags == 0,
          "two threads change a description's status flags without losing a change");
}

/* What a race row does as the other sharer at the next exchange, before
 * or after it; each runs once. */
static void (*race_before)(void);
static void (*race_after)(void);

unsigned int arch_atomic_xchg(volatile unsigned int *p, unsigned int value);
unsigned int arch_atomic_cmpxchg(volatile unsigned int *p, unsigned int old, unsigned int value);

/** Take the race row's actions for this exchange, so that each runs once
 * and none runs inside another. */
static void race_take(void (**before)(void), void (**after)(void))
{
    *before = race_before;
    *after = race_after;
    race_before = 0;
    race_after = 0;
}

/** Store `value` at `*p` and return what was there, as one full barrier,
 * running a race row's other sharer first or after. */
unsigned int arch_atomic_xchg(volatile unsigned int *p, unsigned int value)
{
    void (*before)(void), (*after)(void);
    unsigned int was;

    race_take(&before, &after);
    if (before) {
        before();
    }
    was = __atomic_exchange_n(p, value, __ATOMIC_SEQ_CST);
    if (after) {
        after();
    }
    return was;
}

/** Store `value` at `*p` if `*p` is `old`, and return what was there,
 * running a race row's other sharer first or after. */
unsigned int arch_atomic_cmpxchg(volatile unsigned int *p, unsigned int old, unsigned int value)
{
    void (*before)(void), (*after)(void);

    race_take(&before, &after);
    if (before) {
        before();
    }
    __atomic_compare_exchange_n(p, &old, value, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    if (after) {
        after();
    }
    return old;
}

/* What a race row does as the other sharer at the next allocation, before
 * it; it runs once. */
static void (*alloc_before)(void);

/** Zeroed host memory, counted in `allocations`, or NULL once `fail_after`
 *  has counted down to 0. */
void *kzalloc(size_t size)
{
    void (*before)(void) = alloc_before;
    void *ptr;

    alloc_before = 0;
    if (before) {
        before();
    }
    if (fail_after == 0) {
        return 0;
    }
    if (fail_after > 0) {
        fail_after--;
    }
    ptr = calloc(1, size);
    if (ptr) {
        allocations++;
    }
    return ptr;
}

/** Free what `kzalloc` gave, and count it. */
void kfree(void *ptr)
{
    if (ptr) {
        allocations--;
    }
    free(ptr);
}

/** Use the same failure counter for process and descriptor allocations. */
void *kmalloc(size_t size)
{
    return kzalloc(size);
}

/** Supply the process allocator's floating-point area from the same
 * counted allocations. */
void *fpu_area_alloc(void)
{
    return kzalloc(512);
}

/** No record of these rows has a kernel stack. */
void kstack_free(uintptr_t top)
{
    (void)top;
}

/** Release the area `fpu_area_alloc` gave. */
void fpu_area_free(void *area)
{
    kfree(area);
}

/** No process of the rows sleeps, so no timer asks for a tick's time. */
int64_t timer_tick_at(uint64_t tick)
{
    (void)tick;
    return 0;
}

/** The same: no timer is started. */
int timer_wakes_between(void)
{
    return 1;
}

/** A timed wake makes a due blocked process ready, as `sched_wake_due`. */
int sched_wake_due_locked(process_t *p, uint64_t now)
{
    if (p->state != PROC_BLOCKED || p->wakeup_tick == 0 || now < p->wakeup_tick) {
        return -1;
    }
    p->wakeup_tick = 0;
    p->state = PROC_READY;
    return -1;
}

/** A wake at a sleep's time makes a blocked process with a deadline ready,
 * as `sched_wake_time_locked`. */
int sched_wake_time_locked(process_t *p, int64_t late)
{
    (void)late;
    if (p->state != PROC_BLOCKED || p->wakeup_tick == 0) {
        return -1;
    }
    p->wakeup_tick = 0;
    p->state = PROC_READY;
    return -1;
}

/** No processor to interrupt in the model. */
void sched_kick_cpus(uint64_t cpus)
{
    (void)cpus;
}

/** These processes never enter the scheduler. */
void sched_forget(process_t *p)
{
    (void)p;
}

/** These process fixtures allocate no virtual memory. */
void vm_free(vm_space_t *vm)
{
    (void)vm;
}

/** These process fixtures copy no path. */
void path_bufs_free(process_t *p)
{
    (void)p;
}

/** These process fixtures have no seccomp filter. */
void seccomp_release(process_t *p)
{
    (void)p;
}

/** No row reparents a child, so a signal fails the test. */
void signal_post(process_t *p, int signo)
{
    (void)p;
    (void)signo;
    check(0, "unexpected signal");
}

/** `signal_post`, without the information. */
void signal_post_info(process_t *p, int signo, const struct k_siginfo *info)
{
    (void)info;
    signal_post(p, signo);
}

/** The CPU time no row reads is summed without an interrupt to mask. */
uint32_t kirq_save(void)
{
    return 0;
}

/** Restore nothing: `kirq_save` masked nothing. */
void kirq_restore(uint32_t flags)
{
    (void)flags;
}

/** The signal state's lock, which nothing contends in the model. */
uint32_t signal_state_lock(void)
{
    return 0;
}

/** Let go of nothing: `signal_state_lock` took nothing. */
void signal_state_unlock(uint32_t flags)
{
    (void)flags;
}

/** No tick runs here, so the CPU times are read without `timer_lock`. */
uint32_t ptimer_times_lock(void)
{
    return 0;
}

/** Let go of nothing: `ptimer_times_lock` took nothing. */
void ptimer_times_unlock(uint32_t irq)
{
    (void)irq;
}

/** No row switches to a process, so the context is never laid out. */
void arch_context_init(struct process *proc, void (*entry)(void))
{
    (void)proc;
    (void)entry;
}

/** No row switches to a process, so the check of a context passes. */
int arch_context_check(void)
{
    return 0;
}

/** No row takes a lock. */
int lock_any(void)
{
    return 0;
}

/** No description has a lock to drop. */
void lock_ofd_gone(const struct open_file *ofd)
{
    (void)ofd;
}

/** The count of inotify watches, which fd.c reads at a close: none. */
int inotify_watches;

/** fd.c reports a description's close to inotify, and no row watches. */
void inotify_desc(struct open_file *ofd, uint32_t mask)
{
    (void)ofd;
    (void)mask;
}

/* The events the watches of a watched file system ask for, of any file. */
static uint32_t watches_want;

/** Whether a watch may want one of the events `mask` of `ofd`: when its file
 * system is watched and the watches ask for one, as inotify.c answers. */
int inotify_desc_wanted(const struct open_file *ofd, uint32_t mask)
{
    return ofd->vmnt && vfs_mount_base(ofd->vmnt)->inotify_watched != 0 &&
           (watches_want & mask) != 0;
}

/* The times the big lock was taken. */
static int big_takes;

/** Take the big lock, which one thread need not wait for: count it. */
void bkl_enter(void)
{
    big_takes++;
}

/** Release the big lock. */
void bkl_exit(void)
{}

/** Whether this processor holds the big lock: never, as the rows read it. */
int bkl_held(void)
{
    return 0;
}

/** End the test with a failure: no row reaches a panic. */
void k_panic(const char *message)
{
    printf("fd_hosttest: fail: unexpected panic: %s\n", message);
    exit(1);
}

/** Make `wq` empty; no process sleeps on it. */
void wait_queue_init(wait_queue_t *wq)
{
    wq->head = 0;
}

/**
 * The wait for a busy description: check that it starts busy with no
 * namespace lock held, end the other operation that holds it, as that
 * operation would while the caller sleeps, and count the wait. Returns 0.
 */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    check(!cond(arg), "description wait starts busy");
    check(depth == 0, "the description wait holds no namespace lock");
    ((struct open_file *)arg)->busy = 0;
    check(cond(arg), "description wait ends idle");
    waits++;
    return 0;
}

/** A heap so large that no fork waits for ended records. */
uint32_t kheap_region_pages(void)
{
    return 0xFFFFFFFFu;
}

/** Check that a wake follows the description's release, once the rows of
 * the description have one. */
void wq_wake_all(wait_queue_t *wq)
{
    (void)wq;
    check(!reader || !reader->busy, "wake follows description release");
}

/** Report a sleeper as possible, so that the give always reaches the
 * checked wake, as it did before it learned to skip an empty queue. */
int wq_active(const wait_queue_t *wq)
{
    (void)wq;
    return 1;
}

/** No row opens a pidfd, so a freed record has none to wake. */
void pidfd_notify(const process_t *p)
{
    (void)p;
}

/** No row files a record with a wake function on a thread group's queue,
 * so a freed group has none to tell. */
void wq_wake_free(wait_queue_t *wq)
{
    (void)wq;
}

/**
 * Take the namespace lock, counted in `depth`. A move of the node that is
 * pending is completed first with `fd_ofd_repoint`, as another writer that
 * held the lock would complete it, and counted as a wait.
 */
void vfs_ns_lock(struct vfs_mount *mnt)
{
    if (pending) {
        check(reader->busy, "the description lock precedes the namespace lock");
        fd_ofd_repoint(mnt, &old_node, &new_node);
        pending = 0;
        waits++;
    }
    depth++;
}

/** Check release order at the outer namespace lock. */
void vfs_ns_unlock(struct vfs_mount *mnt)
{
    (void)mnt;
    check(depth > 0, "namespace unlock is balanced");
    if (depth == 1) {
        check(reader->busy, "the namespace lock is let go before the description lock");
    }
    depth--;
}

/** Not reached: no description here has a detached tree of mounts. */
void vfs_tree_closed(struct mntns *ns)
{
    (void)ns;
}

/** A file system's close, which has nothing to release. */
void vfs_desc_close(struct vfs_mount *mnt, void *node, void *handle)
{
    (void)mnt;
    (void)node;
    (void)handle;
}

/** An operation of the root's adapter, which takes `handle` by value and
 *  the namespace lock again, recursively: the handle and the description's
 *  node must both be the node after its move. */
static void operation(struct vfs_mount *mnt, void *handle)
{
    vfs_ns_lock(mnt);
    check(handle == &new_node, "operation receives relocated handle");
    check(reader->vnode == &new_node, "relocation updates held node");
    vfs_ns_unlock(mnt);
}

/** The allocations live beside the ended description fd.c keeps for the
 * processor with its count record: a new description takes that one, or
 * makes both records, and its end leaves it there. */
static int allocations_held(void)
{
    struct open_file *ofd = fd_ofd_new();
    int held = allocations - 2;

    fd_ofd_unref(ofd);
    return held;
}

/** Fail each standard-description allocation and require a reusable table.
 * The description `kept` leaves fd.c none to use again meanwhile. */
static void stdio_allocations(void)
{
    fd_table_t table = {0};
    int fail, i, j;

    check(fd_init_stdio(0, 0) == -1, "stdio rejects a missing table");
    check(fd_init_stdio(&table, 0) == -1, "stdio rejects an unallocated table");
    /* Each description and its count record. */
    for (fail = 0; fail < 6; fail++) {
        struct open_file *kept = fd_ofd_new();

        check(fd_table_init(&table) == 0, "stdio table allocation");
        fail_after = fail;
        check(fd_init_stdio(&table, 0) == -1, "stdio reports allocation failure");
        fail_after = -1;
        fd_ofd_unref(kept);
        check(allocations_held() == 1, "stdio releases partial allocations");
        for (i = FD_STDIN; i <= FD_STDERR; i++) {
            fd_entry_t *e = fd_slot(&table, i);

            check(e->type == FD_TYPE_NONE && !e->ofd && !e->flags,
                  "stdio failure leaves an empty table");
            fd_free(&table, i);
        }
        check(fd_init_stdio(&table, 0) == 0, "stdio retry succeeds");
        check(allocations == 7, "stdio allocates three descriptions and their count records");
        for (i = FD_STDIN; i <= FD_STDERR; i++) {
            fd_entry_t *e = fd_slot(&table, i);

            check(e->type == FD_TYPE_CONSOLE && e->ofd, "stdio descriptor has a description");
            check(e->flags == (FD_FLAG_READ | FD_FLAG_WRITE),
                  "each stdio descriptor is open for reading and writing");
            if (!e->ofd) {
                continue;
            }
            check(e->ofd->refcount == 1 && !e->ofd->offset && !e->ofd->raw_offset &&
                      !e->ofd->status_flags,
                  "stdio description starts cleared");
            for (j = FD_STDIN; j < i; j++) {
                check(e->ofd != fd_slot(&table, j)->ofd, "stdio descriptions are separate");
            }
        }
        for (i = FD_STDIN; i <= FD_STDERR; i++) {
            fd_free(&table, i);
        }
        fd_table_free(&table);
        check(allocations_held() == 0, "stdio final close releases every allocation");
    }
}

static void grace(void);

/** Release a fixture process and its standard descriptions, and run the
 * grace periods after which the record and what it kept are freed
 * (`proc_ref_put`). */
static void close_process(process_t *p)
{
    int i;

    for (i = FD_STDIN; i <= FD_STDERR; i++) {
        fd_free(p->fds, i);
    }
    free_process(p);
    grace();
}

/**
 * The boot's numbering: a kernel thread made before init, pid 1 as the DRM
 * commit worker takes it when a display driver binds, moves to the next
 * free pid when the numbering starts again, so that init is pid 1, which
 * BusyBox's reboot signals; a record with an address space at pid 1 keeps
 * it.
 */
static void boot_pids(void)
{
    process_t *idle = alloc_process();
    process_t *worker = alloc_process();
    process_t *init;
    uint32_t moved;

    check(idle && worker && idle->pid == 0 && worker->pid == 1,
          "the boot's first records take pids 0 and 1");
    if (!idle || !worker) {
        return;
    }
    proc_reclaim_boot_pids();
    moved = worker->pid;
    init = alloc_process();
    check(init && init->pid == 1 && get_process(1) == init,
          "init is pid 1 after the numbering starts again");
    check(moved > 1 && worker->tgid == moved && worker->pgid == moved && worker->sid == moved &&
              get_process(moved) == worker,
          "the kernel thread that held pid 1 has the next free one");
    if (init) {
        init->space_root = 1;
        proc_reclaim_boot_pids();
        check(init->pid == 1 && get_process(1) == init,
              "a record with an address space keeps pid 1");
        init->space_root = 0;
        close_process(init);
    }
    close_process(worker);
    close_process(idle);
}

/** Fail each process allocation before the record can enter the live list,
 * with no ended description for fd.c to use again. */
static void process_allocations(void)
{
    process_t *keeper = alloc_process();
    int fail, held = allocations_held();
    uint32_t forks = process_forks_since_boot();

    check(keeper != NULL, "initial process allocation");
    for (fail = 0; fail < 12; fail++) {
        struct open_file *kept = fd_ofd_new();
        process_t *p;

        fail_after = fail;
        p = alloc_process();
        fail_after = -1;
        fd_ofd_unref(kept);
        check(!p, "process reports standard-description allocation failure");
        check(proc_list == keeper && proc_tail == keeper && !keeper->next,
              "failed process is not published");
        check(process_forks_since_boot() == forks, "failed process is not counted");
        check(allocations_held() == held, "failed process releases every allocation");
        if (p) {
            close_process(p);
            forks = process_forks_since_boot();
        }
    }
    close_process(keeper);
    /* The pid index lives as long as the kernel: the rows after this one
     * count from it. */
    check(!proc_list && !proc_tail && allocations_held() == 1,
          "process cleanup releases all storage");
    allocations--;
}

/** A thread allocation shares the records it keeps and makes no stdio.
 * Failures before publication leave the parent's references and live-thread
 * count unchanged; freeing an unfinished child releases only its reference. */
static void child_allocations(void)
{
    process_t *parent = alloc_process();
    process_t *child;
    int before = allocations, fail;
    int32_t error = 0;
    uint32_t forks = process_forks_since_boot();

    check(parent != NULL, "parent for child allocation");
    if (!parent) {
        return;
    }
    for (fail = 0; fail < 2; fail++) {
        fail_after = fail;
        child = alloc_process_fork(parent, 1, 1, &error);
        fail_after = -1;
        check(!child && allocations == before && error == -ENOMEM,
              "failed child frees its allocations");
        check(parent->tg->refs == 1 && parent->tg->live == 1 && parent->fs->refs == 1,
              "failed child keeps parent reference counts");
        check(process_forks_since_boot() == forks, "failed child is not counted");
    }
    child = alloc_process_fork(parent, 1, 1, &error);
    check(child != NULL, "child allocation");
    if (child) {
        check(child->state == PROC_UNUSED && !child->fds, "child starts unfinished without stdio");
        check(child->tg == parent->tg && child->tgid == parent->tgid && child->fs == parent->fs,
              "thread directly shares its group and directories");
        check(allocations == before + 2 && parent->tg->refs == 2 && parent->tg->live == 1,
              "only the record and floating-point area are allocated");
        free_process(child);
        check(allocations == before + 2 && parent->tg->refs == 2,
              "a freed record and its hold on its group stay until a grace period has passed");
        grace();
        check(allocations == before && parent->tg->refs == 1 && parent->fs->refs == 1,
              "unfinished thread releases its references");
    }
    close_process(parent);
}

/**
 * Two processes that share one table, as clone with CLONE_FILES makes them,
 * the second with a soft RLIMIT_NOFILE of 4: the second is held to 4 when it
 * takes a descriptor, and the first, whose limit is the default, takes one
 * past it, the second's limit not lowering the first's.
 */
static void shared_limits(void)
{
    process_t *first = alloc_process();
    process_t *second = alloc_process();
    int i;

    check(first && second, "two processes for a shared table");
    if (!first || !second) {
        return;
    }
    for (i = FD_STDIN; i <= FD_STDERR; i++) {
        fd_free(second->fds, i);
    }
    fd_table_delete(second->fds);
    second->fds = 0;
    check(fd_table_share(first->fds, second) == 0 && second->fds == first->fds,
          "the table is shared");
    second->rlim[RLIM_NOFILE].cur = 4;
    current_proc = second;
    check(fd_limit(second->fds) == 4 && fd_alloc(second->fds) == 3,
          "the process with a limit of 4 takes descriptor 3");
    check(fd_alloc(second->fds) == -EMFILE && !fd_can_alloc(second->fds),
          "the process with a limit of 4 is held to it in the shared table");
    current_proc = first;
    check(fd_limit(first->fds) == FD_TABLE_LIMIT && fd_alloc(first->fds) == 4,
          "a sharer keeps its own limit and takes descriptor 4");
    current_proc = 0;
    fd_free(first->fds, 3);
    fd_free(first->fds, 4);
    free_process(second);
    check(first->fds->refs == 1 && first->fds->sharers == first && !first->fd_sharer_next,
          "a sharer that goes leaves the table and its list of sharers");
    close_process(first);
    check(!proc_list && allocations_held() == 0, "the shared table's cleanup releases all storage");
}

/**
 * A descriptor of a shared table: a reservation is no descriptor to a
 * lookup, a copy, a listing or a close until it is published; a close of a
 * descriptor that another sharer's call holds marks it closing, which no
 * lookup or second close passes. The closer keeps a hold through its
 * cleanup, so the last call to give up a hold claims the release.
 */
static void shared_closes(void)
{
    process_t *first = alloc_process();
    process_t *second = alloc_process();
    struct open_file *ofd;
    fd_entry_t copy, *claimed = 0;
    int i, fd;

    check(fd_close_claim(NULL, 0, &claimed) == -EBADF, "a missing table has no descriptor");
    check(first && second, "two processes for the closes");
    if (!first || !second) {
        return;
    }
    for (i = FD_STDIN; i <= FD_STDERR; i++) {
        fd_free(second->fds, i);
    }
    fd_table_delete(second->fds);
    second->fds = 0;
    check(fd_table_share(first->fds, second) == 0, "the table is shared for the closes");
    current_proc = second;
    fd = fd_alloc(second->fds);
    check(fd == 3, "the second sharer reserves descriptor 3");
    if (fd != 3) {
        return;
    }
    fd_slot(second->fds, fd)->type = FD_TYPE_CONSOLE;
    ofd = fd_slot(second->fds, fd)->ofd;
    current_proc = first;
    check(!fd_get(first->fds, fd) && fd_peek(first, fd, &copy, 0) == -EBADF &&
              fd_next_open(first, fd) == -1 && fd_close_claim(first->fds, fd, &claimed) == -EBADF,
          "a reservation is no descriptor until it is published");
    fd_install(second->fds, fd);
    check(fd_peek(first, fd, &copy, FD_PEEK_REF) == 0 && copy.ofd == ofd && ofd->refcount == 2 &&
              fd_next_open(first, 0) == FD_STDIN && fd_next_open(first, fd) == fd,
          "a published descriptor is found, and a copy holds its description");
    fd_ofd_unref(copy.ofd);
    check(fd_close_claim(first->fds, fd, &claimed) == 0 && claimed == fd_slot(first->fds, fd) &&
              (fd_slot(first->fds, fd)->flags & (FD_FLAG_CLOSING | FD_FLAG_RELEASING)) ==
                  FD_FLAG_CLOSING,
          "a close of a descriptor another sharer's call holds marks it closing");
    check(!fd_get(first->fds, fd) && fd_close_claim(first->fds, fd, &claimed) == -EBADF &&
              fd_peek(first, fd, &copy, 0) == -EBADF,
          "no lookup, copy or second close passes a closing descriptor");
    current_proc = second;
    check(fd_holds_claim(0, &claimed) == -1 && second->fd_holding == 0,
          "the closer still holds the entry when the other call ends");
    current_proc = first;
    check(fd_holds_claim(0, &claimed) == fd && claimed == fd_slot(first->fds, fd) &&
              (claimed->flags & FD_FLAG_RELEASING),
          "the closer claims the release after dropping its hold");
    check(ofd->refcount == 1 && fd_ofd_unref_unless_last(ofd) == 0,
          "the claimed descriptor holds the description's last reference");
    fd_ofd_unref(ofd);
    fd_free_after(first->fds, fd, fd_slot(first->fds, fd));
    check(fd_holds_claim(0, &claimed) == -1 && fd_alloc(first->fds) == fd,
          "a released slot is free for the next open");
    current_proc = 0;
    fd_free(first->fds, fd);
    check(!first->fds->lock.locked, "every call lets the table's lock go");
    free_process(second);
    close_process(first);
    check(!proc_list && allocations_held() == 0, "the closes leave nothing allocated");
}

/**
 * The end of the calls in `shared_dup2` after the dup2 of `first` replaced
 * `held`, descriptor `fd` that the call of `second` holds, with `spare`,
 * both on description `ofd`: the holder's call releases what it kept, and a
 * close of the copy leads the number back to the slot's own entry.
 */
static void dup2_calls_end(process_t *first, process_t *second, int fd, fd_entry_t *held,
                           fd_entry_t *spare, struct open_file *ofd)
{
    fd_entry_t *claimed = 0;
    fd_table_t *table = 0;

    current_proc = second;
    check(fd_slot(second->fds, fd) == held && second->fd_gone,
          "the holder's call still reads what it held through the number");
    check(fd_holds_claim(0, &claimed) == -1 && second->fd_holding == 0,
          "the holder's call holds no descriptor of the number any more");
    check(fd_gone_claim(&table, &claimed) == fd && claimed == held && table == first->fds &&
              (held->flags & FD_FLAG_RELEASING) && !second->fd_gone,
          "the end of the holder's call claims the release of what it kept");
    check(fd_ofd_unref_unless_last(ofd) == 1, "the kept entry's reference goes");
    fd_free_after(table, fd, held);
    check(held->type == FD_TYPE_NONE && !held->ofd && !fd_gone_entry(first->fds, 0) &&
              fd_table_entry(first->fds, fd) == spare && fd_gone_claim(&table, &claimed) == -1,
          "the kept entry is cleared and the number keeps its new entry");
    current_proc = first;
    check(fd_close_claim(first->fds, fd, &claimed) == 1 && claimed == spare &&
              fd_ofd_unref_unless_last(ofd) == 0,
          "a close of the new entry claims it with the description's last reference");
    fd_ofd_unref(ofd);
    fd_free_after(first->fds, fd, spare);
    check(fd_table_entry(first->fds, fd) == held && !first->fds->spares && !first->fds->gone,
          "the number leads back to the slot's own entry, and the new one is freed");
}

/**
 * A dup2 onto a descriptor another sharer's call holds, as Linux's do_dup2
 * replaces a file another thread's call still uses: the number leads at
 * once to a new entry holding the copy, the held entry stays where the call
 * reads it, closing, and is released at the end of the last call that keeps
 * it, the dup2's and the holder's; once the new entry is closed too, the
 * number leads back to the slot's own entry.
 */
static void shared_dup2(void)
{
    process_t *first = alloc_process();
    process_t *second = alloc_process();
    fd_entry_t *held, *spare, *was = 0, *claimed = 0;
    fd_table_t *table = 0;
    struct open_file *ofd;
    fd_entry_t copy;
    int i, fd;

    check(first && second, "two processes for the dup2");
    if (!first || !second) {
        return;
    }
    for (i = FD_STDIN; i <= FD_STDERR; i++) {
        fd_free(second->fds, i);
    }
    fd_table_delete(second->fds);
    second->fds = 0;
    check(fd_table_share(first->fds, second) == 0, "the table is shared for the dup2");
    current_proc = first;
    fd = fd_alloc(first->fds);
    check(fd == 3, "the first sharer opens descriptor 3");
    if (fd != 3) {
        return;
    }
    held = fd_slot(first->fds, fd);
    held->type = FD_TYPE_CONSOLE;
    ofd = held->ofd;
    fd_install(first->fds, fd);
    check(fd_holds_claim(0, &claimed) == -1, "the open's call ends");
    current_proc = second;
    check(fd_get(second->fds, fd) == held, "the second sharer's call holds the descriptor");
    current_proc = first;
    k_memset(&copy, 0, sizeof(copy));
    copy.type = FD_TYPE_CONSOLE;
    copy.ofd = ofd;
    fd_ofd_ref(ofd);
    check(fd_dup_swap(first->fds, fd, &copy, &was) == 0 && was == held &&
              (held->flags & (FD_FLAG_CLOSING | FD_FLAG_RELEASING)) == FD_FLAG_CLOSING,
          "a dup2 onto it keeps it, closing, and puts the copy in its place");
    spare = fd_table_entry(first->fds, fd);
    check(spare != held && !spare->pending && spare->type == FD_TYPE_CONSOLE && spare->ofd == ofd &&
              fd_slot(first->fds, fd) == spare && fd_in_table(first->fds, spare) &&
              fd_gone_entry(first->fds, 0) == held && !fd_gone_entry(first->fds, 1),
          "the number leads to a new entry of the table that holds the copy");
    check(fd_holds_claim(0, &claimed) == -1 && fd_gone_claim(&table, &claimed) == -1 &&
              !first->fd_gone,
          "the end of the dup2's call releases nothing the holder keeps");
    dup2_calls_end(first, second, fd, held, spare, ofd);
    current_proc = 0;
    check(!first->fds->lock.locked, "every call lets the table's lock go");
    free_process(second);
    close_process(first);
    check(!proc_list && allocations_held() == 0, "the dup2 leaves nothing allocated");
}

/**
 * A dup2 onto an open descriptor of a shared table that no call holds, as
 * Linux's do_dup2 swaps the file in the slot and closes the old one after:
 * a lookup by the other sharer finds the copy as soon as the dup2 has put it
 * in, before the old entry's release, and never an empty or reserved slot;
 * the dup2's own call then claims that release.
 */
static void shared_dup2_open(void)
{
    process_t *first = alloc_process();
    process_t *second = alloc_process();
    fd_entry_t *old, *was = 0, *claimed = 0;
    fd_table_t *table = 0;
    struct open_file *ofd;
    fd_entry_t copy;
    int i, fd;

    check(first && second, "two processes for the dup2 onto an open descriptor");
    if (!first || !second) {
        return;
    }
    for (i = FD_STDIN; i <= FD_STDERR; i++) {
        fd_free(second->fds, i);
    }
    fd_table_delete(second->fds);
    second->fds = 0;
    check(fd_table_share(first->fds, second) == 0, "the table is shared");
    current_proc = first;
    fd = fd_alloc(first->fds);
    check(fd == 3, "the first sharer opens descriptor 3");
    if (fd != 3) {
        return;
    }
    old = fd_slot(first->fds, fd);
    old->type = FD_TYPE_CONSOLE;
    ofd = old->ofd;
    fd_install(first->fds, fd);
    check(fd_holds_claim(0, &claimed) == -1, "the open's call ends");
    k_memset(&copy, 0, sizeof(copy));
    copy.type = FD_TYPE_CONSOLE;
    copy.ofd = ofd;
    fd_ofd_ref(ofd);
    check(fd_dup_swap(first->fds, fd, &copy, &was) == 0 && was == old &&
              (old->flags & (FD_FLAG_CLOSING | FD_FLAG_RELEASING)) == FD_FLAG_CLOSING,
          "a dup2 onto it keeps it, closing, and puts the copy in its place");
    current_proc = second;
    check(fd_get(second->fds, fd) == fd_table_entry(first->fds, fd) &&
              fd_get(second->fds, fd) != old && fd_get(second->fds, fd)->ofd == ofd,
          "the other sharer finds the copy before the old entry is released");
    check(fd_holds_claim(0, &claimed) == -1, "the other sharer's call ends");
    current_proc = first;
    check(fd_gone_claim(&table, &claimed) == fd && claimed == old && table == first->fds &&
              (old->flags & FD_FLAG_RELEASING) && !first->fd_gone,
          "the dup2's call claims the release of the old entry");
    check(fd_ofd_unref_unless_last(ofd) == 1, "the old entry's reference goes");
    fd_free_after(table, fd, old);
    check(old->type == FD_TYPE_NONE && !fd_gone_entry(first->fds, 0) &&
              fd_table_entry(first->fds, fd) != old,
          "the old entry is cleared and the number keeps the copy");
    check(fd_free(first->fds, fd) == 0 && fd_table_entry(first->fds, fd) == old &&
              !first->fds->spares && !first->fds->gone,
          "a close of the copy leads the number back to the slot's own entry");
    current_proc = 0;
    check(!first->fds->lock.locked, "every call lets the table's lock go");
    free_process(second);
    close_process(first);
    check(!proc_list && allocations_held() == 0,
          "the dup2 onto an open descriptor leaves nothing allocated");
}

/* The two sharers of the race rows, the descriptor the second looks up,
 * what the first's close returned, and the dup2's copy and old entry. */
static process_t *race_first, *race_second;
static int race_fd, race_closed;
static fd_entry_t *race_was;

/** The first sharer closes the race's descriptor and ends a deferred close. */
static void race_close(void)
{
    fd_entry_t *claimed = 0;

    current_proc = race_first;
    race_closed = fd_close_claim(race_first->fds, race_fd, &claimed);
    if (race_closed == 0) {
        check(fd_holds_claim(0, &claimed) == -1, "the other call still holds the closing entry");
    }
    current_proc = race_second;
}

/** The first sharer puts a copy of the race's descriptor in its place by
 * dup2, as `shared_dup2` does. */
static void race_dup2(void)
{
    fd_entry_t *home = fd_table_entry(race_first->fds, race_fd), copy;

    current_proc = race_first;
    k_memset(&copy, 0, sizeof(copy));
    copy.type = FD_TYPE_CONSOLE;
    copy.ofd = home->ofd;
    fd_ofd_ref(home->ofd);
    check(fd_dup_swap(race_first->fds, race_fd, &copy, &race_was) == 0 && race_was == home,
          "the other sharer's dup2 replaces the descriptor");
    current_proc = race_second;
}

/** The first sharer grows the table to 600 descriptors, past the 512 the
 * second's hold map covers. */
static void race_grow(void)
{
    current_proc = race_first;
    check(fd_table_reach(race_first->fds, 599) == 0, "the other sharer grows the table");
    current_proc = race_second;
}

/** The first sharer grows the table to 2048 descriptors, past the 1024
 * the second's map covers after `race_grow`. */
static void race_grow_more(void)
{
    current_proc = race_first;
    check(fd_table_reach(race_first->fds, 2047) == 0, "the other sharer grows the table again");
    current_proc = race_second;
}

/** Run grace periods until the callbacks queued are run. */
static void grace(void)
{
    while (rcu_gp_begin()) {
        check(rcu_gp_ended(), "no processor of the model holds a grace period");
        rcu_gp_finish();
    }
}

/** Two processes that share one table, `race_first` and `race_second`, and
 * descriptor `race_fd` open on the console, held by no call; 0, or -1. */
static int race_setup(void)
{
    fd_entry_t *claimed = 0;
    int i;

    race_first = alloc_process();
    race_second = alloc_process();
    if (!race_first || !race_second) {
        return -1;
    }
    for (i = FD_STDIN; i <= FD_STDERR; i++) {
        fd_free(race_second->fds, i);
    }
    fd_table_delete(race_second->fds);
    race_second->fds = 0;
    if (fd_table_share(race_first->fds, race_second) != 0) {
        return -1;
    }
    current_proc = race_first;
    race_fd = fd_alloc(race_first->fds);
    if (race_fd < 0) {
        return -1;
    }
    fd_slot(race_first->fds, race_fd)->type = FD_TYPE_CONSOLE;
    fd_install(race_first->fds, race_fd);
    check(fd_holds_claim(0, &claimed) == -1, "the opener's call holds nothing past its end");
    current_proc = race_second;
    return 0;
}

/** The first sharer releases the race's descriptor, which a close
 * claimed, and opens a new one that no call holds, as the second sharer
 * goes on. */
static void race_reopen(void)
{
    fd_entry_t *claimed = 0;

    current_proc = race_first;
    fd_free(race_first->fds, race_fd);
    race_fd = fd_alloc(race_first->fds);
    fd_slot(race_first->fds, race_fd)->type = FD_TYPE_CONSOLE;
    fd_install(race_first->fds, race_fd);
    check(fd_holds_claim(0, &claimed) == -1, "the new descriptor is held by no call");
    current_proc = race_second;
}

/** Release the race's descriptor if it is still open, then both
 * processes, and require nothing left allocated. */
static void race_teardown(const char *what)
{
    current_proc = 0;
    if (fd_table_entry(race_first->fds, race_fd)->type != FD_TYPE_NONE) {
        fd_free(race_first->fds, race_fd);
    }
    free_process(race_second);
    close_process(race_first);
    grace();
    check(!proc_list && allocations_held() == 0, what);
}

/**
 * A lookup in a shared table takes no lock (`fd_get`): it finds the slot
 * open, holds it and finds it open again. A close by the other sharer
 * between the first look and the hold finds no hold and releases the
 * descriptor at once, so the second look must find it closing and the
 * lookup fail; one after the lookup finds the hold and leaves the release
 * to the end of the lookup's call. A lookup with no second look would give
 * the call an entry being released, and one with no hold would let the
 * close release what the call uses. The end of the call clears the hold
 * and then reads the slot: a close before the clear leaves the release to
 * the call's end, and one after it releases at once.
 */
static void lookup_races_close(void)
{
    fd_entry_t *e, *claimed = 0;

    check(race_setup() == 0, "two sharers for the lookup and the close");
    race_closed = -2;
    race_before = race_close;
    e = fd_get(race_second->fds, race_fd);
    check(race_closed == 1 && !e,
          "a close before the lookup's hold releases at once, and the lookup fails");
    current_proc = race_first;
    check(!fd_held_elsewhere(race_first->fds, race_fd),
          "the lookup that failed holds the number no more, though its call goes on");
    current_proc = race_second;
    check(fd_holds_claim(0, &claimed) == -1 && race_second->fd_holding == 0,
          "the failed lookup's call has nothing to release");
    current_proc = race_first;
    check(fd_slot(race_first->fds, race_fd)->flags & FD_FLAG_RELEASING,
          "the close is the one that releases");
    race_reopen();
    e = fd_get(race_second->fds, race_fd);
    check(e == fd_slot(race_second->fds, race_fd), "an open descriptor is found");
    race_close();
    check(race_closed == 0 && fd_get(race_second->fds, race_fd) == 0,
          "a close after the lookup leaves the release to the lookup's call");
    check(fd_holds_claim(0, &claimed) == race_fd && claimed == e && (e->flags & FD_FLAG_RELEASING),
          "the lookup's call claims the release at its end");
    race_reopen();
    check(fd_get(race_second->fds, race_fd) != 0, "the descriptor is held again");
    race_closed = -2;
    race_before = race_close;
    check(fd_holds_claim(0, &claimed) == race_fd && race_closed == 0,
          "a close just before the call's end clears the hold leaves the release to it");
    race_reopen();
    check(fd_get(race_second->fds, race_fd) != 0, "the descriptor is held once more");
    race_closed = -2;
    race_after = race_close;
    check(fd_holds_claim(0, &claimed) == -1 && race_closed == 1,
          "a close just after the call's end clears the hold releases at once");
    check(!race_first->fds->lock.locked, "the table's lock is free after the lookups");
    race_teardown("the lookup and the close leave nothing allocated");
}

/** The first sharer gets the number `fd`, which the second gave back while
 * its call goes on, opens the console on it, and closes it. */
static void number_reused(int fd, const char *what)
{
    fd_entry_t *claimed = 0;

    current_proc = race_first;
    check(fd_alloc(race_first->fds) == fd, "the first sharer gets the number given back");
    fd_slot(race_first->fds, fd)->type = FD_TYPE_CONSOLE;
    fd_install(race_first->fds, fd);
    check(fd_holds_claim(0, &claimed) == -1, "the open's call ends");
    check(fd_close_claim(race_first->fds, fd, &claimed) == 1, what);
    fd_free(race_first->fds, fd);
    current_proc = race_second;
}

/**
 * A call that gives a number back and goes on holds it no more, so that the
 * close of the sharer that gets the number next releases the descriptor at
 * once: after a reservation given back (`fd_free`), as by an open that
 * fails or begins again, and after a descriptor the call had looked up and
 * then closed itself (`fd_free_after`).
 */
static void numbers_given_back(void)
{
    fd_entry_t *claimed = 0;
    int fd;

    check(race_setup() == 0, "two sharers for the numbers given back");
    fd = fd_alloc(race_second->fds);
    check(fd > race_fd && fd_free(race_second->fds, fd) == 0,
          "the second sharer reserves a number and gives it back");
    number_reused(fd, "a close is not left to a call that gave the number back");
    check(fd_get(race_second->fds, race_fd) != 0 &&
              fd_close_claim(race_second->fds, race_fd, &claimed) == 1,
          "a call's own hold does not keep it from releasing what it closes");
    fd_ofd_unref(claimed->ofd);
    fd_free_after(race_second->fds, race_fd, claimed);
    number_reused(race_fd, "a close is not left to a call that closed the number's last file");
    check(fd_holds_claim(0, &claimed) == -1 && race_second->fd_holding == 0,
          "the second sharer's call has nothing to release");
    check(!race_first->fds->lock.locked, "the table's lock is free after the numbers");
    race_teardown("the numbers given back leave nothing allocated");
}

extern void (*host_spin_hook)(struct spinlock *lock);

/* How often a call took the table's lock since a row cleared the count, and
 * what the rule of `fd_close_take` answers. */
static int table_takes, leaves_first;

/** Count a take of the raced table's lock. */
static void count_takes(struct spinlock *lock)
{
    table_takes += lock == &race_first->fds->lock;
}

/** The rule a row gives `fd_close_take`, asked under the table's lock. */
static int leaves_rule(const fd_entry_t *e)
{
    check(race_first->fds->lock.locked && (e->flags & FD_FLAG_RELEASING),
          "the rule is asked of a claimed entry under the table's lock");
    return leaves_first;
}

/**
 * An open takes the table's lock once, to reserve its number, and a close
 * once, when the rule lets the entry leave its slot first: the entry is then
 * the caller's copy and the number free. A refused entry and one another
 * sharer's call holds stay in their slots, as `fd_close_claim` leaves them.
 */
static void open_and_close_take_the_lock_twice(void)
{
    fd_entry_t *claimed = 0, taken;
    struct open_file *ofd;
    int fd;

    check(race_setup() == 0, "two sharers for the takes of the lock");
    current_proc = race_first;
    host_spin_hook = count_takes;
    table_takes = 0;
    fd = fd_alloc(race_first->fds);
    check(fd > race_fd && table_takes == 1, "a reservation takes the table's lock once");
    ofd = fd_slot(race_first->fds, fd)->ofd;
    fd_slot(race_first->fds, fd)->type = FD_TYPE_CONSOLE;
    fd_install(race_first->fds, fd);
    check(table_takes == 1 && fd_next_open(race_second, fd) == fd,
          "a publication takes no lock, and the other sharer finds the descriptor");
    leaves_first = 0;
    table_takes = 0;
    check(fd_close_take(race_first->fds, fd, leaves_rule, &taken, &claimed) == 1 &&
              claimed == fd_slot(race_first->fds, fd) && claimed->ofd == ofd,
          "an entry the rule refuses is claimed in its slot");
    claimed->flags = 0;
    leaves_first = 1;
    table_takes = 0;
    check(fd_close_take(race_first->fds, fd, leaves_rule, &taken, &claimed) == 2 &&
              table_takes == 1 && claimed == &taken && taken.ofd == ofd &&
              taken.type == FD_TYPE_CONSOLE && ofd->refcount == 1,
          "a close takes the lock once and has the entry with its description");
    check(!fd_slot(race_first->fds, fd)->ofd && fd_holds_claim(0, &claimed) == -1 &&
              fd_alloc(race_second->fds) == fd,
          "the number is free before the description ends");
    fd_ofd_unref(taken.ofd);
    fd_free(race_second->fds, fd);
    current_proc = race_second;
    check(fd_get(race_second->fds, race_fd) != 0, "the second sharer's call holds a descriptor");
    current_proc = race_first;
    check(fd_close_take(race_first->fds, race_fd, leaves_rule, &taken, &claimed) == 0 &&
              claimed == fd_slot(race_first->fds, race_fd) && claimed->ofd &&
              fd_close_take(race_first->fds, race_fd, leaves_rule, &taken, &claimed) == -EBADF,
          "an entry another call holds stays in its slot, closing");
    check(fd_holds_claim(0, &claimed) == -1, "the close ends before the other call");
    current_proc = race_second;
    check(fd_holds_claim(0, &claimed) == race_fd, "the other call releases it");
    fd_ofd_unref(claimed->ofd);
    fd_free_after(race_second->fds, race_fd, claimed);
    host_spin_hook = 0;
    race_teardown("the takes of the lock leave nothing allocated");
}

/**
 * A dup2 by the other sharer between a lookup's first look and its hold
 * marks the old entry closing and gives the number a spare, so the second
 * look sends the lookup to the lock, which finds the copy, and the old
 * entry is the dup2's to release. A dup2 just after the hold finds it and
 * moves it to the old entry, which the lookup's call keeps until it ends
 * and then releases; the second look sends the lookup to the lock, which
 * finds the copy. A lookup that passed a dup2 by without its second look
 * would give the call the old entry with no hold on it, which the dup2's
 * call would release under it.
 */
static void lookup_races_dup2(void)
{
    fd_entry_t *e, *home, *claimed = 0;
    fd_table_t *table = 0;

    check(race_setup() == 0, "two sharers for the lookup and the dup2");
    home = fd_table_entry(race_first->fds, race_fd);
    race_before = race_dup2;
    e = fd_get(race_second->fds, race_fd);
    check(e && e != home && e == fd_table_entry(race_first->fds, race_fd) && !race_second->fd_gone,
          "a dup2 before the lookup's hold leads the lookup to the copy");
    check(fd_holds_claim(0, &claimed) == -1 && fd_gone_claim(&table, &claimed) == -1,
          "the lookup's call keeps nothing of the old entry");
    current_proc = race_first;
    check(fd_holds_claim(0, &claimed) == -1 && fd_gone_claim(&table, &claimed) == race_fd &&
              claimed == home,
          "the dup2's call releases the old entry");
    fd_ofd_unref(home->ofd);
    fd_free_after(table, race_fd, home);
    check(fd_free(race_first->fds, race_fd) == 0 &&
              fd_table_entry(race_first->fds, race_fd) == home,
          "a close of the copy leads the number back to the slot");
    race_reopen();

    race_after = race_dup2;
    e = fd_get(race_second->fds, race_fd);
    check(e && e != home && e == fd_table_entry(race_first->fds, race_fd) && race_second->fd_gone &&
              fd_slot(race_second->fds, race_fd) == e,
          "a dup2 just after the hold leads the lookup to the copy and keeps the old entry");
    current_proc = race_first;
    check(fd_holds_claim(0, &claimed) == -1 && fd_gone_claim(&table, &claimed) == -1,
          "the dup2's call does not release what the lookup's call keeps");
    current_proc = race_second;
    check(fd_holds_claim(0, &claimed) == -1 && fd_gone_claim(&table, &claimed) == race_fd &&
              claimed == home,
          "the lookup's call releases the old entry at its end");
    fd_ofd_unref(home->ofd);
    fd_free_after(table, race_fd, home);
    check(!race_first->fds->lock.locked, "the table's lock is free after the dup2s");
    race_teardown("the lookup and the dup2 leave nothing allocated");
}

/** The second sharer's lookup sets its hold on the race's descriptor
 * without the lock, as `hold_set` does, its first look made. */
static void race_late_hold(void)
{
    race_second->fd_holding = race_fd / 32 + 1;
    __atomic_fetch_or(&race_second->fd_held->bits[race_fd / 32], 1u << (race_fd % 32),
                      __ATOMIC_SEQ_CST);
}

/**
 * A lookup whose hold lands after a dup2 by the other sharer counted the
 * holds, while the dup2 takes its records from the heap, has found the
 * entry open at its first look and finds the dup2's mark at its second, so
 * it redoes the look under the lock and finds the copy. The dup2 moves only
 * the holds it counted: it leaves the late bit for the copy and keeps the
 * old entry for its own call, which releases it. A dup2 that moved every
 * hold it found at a second reading would give the late hold the record it
 * took for its own and dereference NULL for that.
 */
static void lookup_holds_during_dup2(void)
{
    fd_entry_t *e, *home, *claimed = 0;
    fd_table_t *table = 0;

    check(race_setup() == 0, "two sharers for the late hold and the dup2");
    home = fd_table_entry(race_first->fds, race_fd);
    alloc_before = race_late_hold;
    race_dup2();
    check(!alloc_before && !race_second->fd_gone,
          "a hold set after the dup2's count moves to no kept entry");
    e = fd_get(race_second->fds, race_fd);
    check(e && e != home && e == fd_table_entry(race_first->fds, race_fd),
          "the late lookup, sent to the lock by the mark, finds the copy");
    check(fd_holds_claim(0, &claimed) == -1 && fd_gone_claim(&table, &claimed) == -1,
          "the late lookup's call releases nothing at its end");
    current_proc = race_first;
    check(fd_holds_claim(0, &claimed) == -1 && fd_gone_claim(&table, &claimed) == race_fd &&
              claimed == home,
          "the dup2's call releases the old entry");
    fd_ofd_unref(home->ofd);
    fd_free_after(table, race_fd, home);
    check(!race_first->fds->lock.locked, "the table's lock is free after the late hold");
    race_teardown("the late hold and the dup2 leave nothing allocated");
}

/**
 * A growth past the second sharer's hold map, by the first sharer between
 * the second's look and its hold, replaces the map: the hold lands in the
 * old map, which the growth marked stale before it copied it, so the
 * lookup sets it again in the new map, where the first sharer's close then
 * finds it. The old map is freed only after a grace period, since the
 * lookup wrote it after the growth; a map freed at once would be written
 * after its free. A call's end racing a growth the same way clears the
 * hold in both maps, so a close after it releases at once.
 */
static void lookup_races_growth(void)
{
    struct fd_hold_map *old;
    fd_entry_t *claimed = 0;
    int before;

    check(race_setup() == 0, "two sharers for the lookup and the growth");
    old = race_second->fd_held;
    race_before = race_grow;
    check(fd_get(race_second->fds, race_fd) == fd_slot(race_first->fds, race_fd),
          "the lookup finds the descriptor across the growth");
    check(race_second->fd_held != old && race_second->fd_held->words >= 600 / 32 && old->stale,
          "the growth replaced the lookup's map");
    before = allocations;
    race_close();
    check(race_closed == 0, "the close finds the hold in the new map");
    check(fd_holds_claim(0, &claimed) == race_fd, "the lookup's call claims the release");
    race_reopen();
    check(allocations == before, "the old maps stay until a grace period has passed");
    grace();
    check(allocations == before - 2, "the grace period frees both sharers' old maps");

    current_proc = race_second;
    check(fd_get(race_second->fds, race_fd) != 0, "the second sharer holds the descriptor");
    old = race_second->fd_held;
    race_first->rlim[RLIM_NOFILE].cur = 4096;
    race_before = race_grow_more;
    check(fd_holds_claim(0, &claimed) == -1, "the call's end across a growth claims nothing");
    check(race_second->fd_held != old && old->stale &&
              !(race_second->fd_held->bits[race_fd / 32] & (1u << (race_fd % 32))),
          "the call's end clears the hold in the map the growth made too");
    race_close();
    check(race_closed == 1, "a close after the call's end releases at once");
    race_teardown("the lookup and the growth leave nothing allocated");
}

/**
 * A growth adds a chunk as large as the table and moves no entry, so the
 * address of an entry stays its slot's: chunk k > 0 holds the entries from
 * FD_TABLE_FIRST << (k - 1), each chunk contiguous.
 */
static void table_chunks(void)
{
    fd_table_t table;
    fd_entry_t *first;
    int fd, k;

    check(fd_table_init(&table) == 0, "a table for the chunks");
    fd = fd_alloc(&table);
    check(fd == 0, "the first descriptor");
    if (fd != 0) {
        return;
    }
    fd_slot(&table, fd)->type = FD_TYPE_CONSOLE;
    fd_install(&table, fd);
    first = fd_slot(&table, fd);
    check(fd_table_reach(&table, 100) == 0 && fd_table_cap(&table) == 128,
          "a reach of 100 grows the table to 128");
    check(fd_slot(&table, 0) == first && fd_get(&table, 0) == first,
          "a growth leaves an entry where it was");
    for (k = 1; k < 4; k++) {
        int start = FD_TABLE_FIRST << (k - 1);

        check(fd_slot(&table, 2 * start - 1) == fd_slot(&table, start) + start - 1 &&
                  table.chunks[k] == fd_slot(&table, start),
              "each chunk holds as many entries as those before it, in order");
    }
    check(!table.chunks[4] && !table.lock.locked, "no chunk past the last, and the lock is free");
    fd_free(&table, fd);
    fd_table_free(&table);
    check(allocations_held() == 0, "the chunks leave nothing allocated");
}

/**
 * Which descriptor of a description is the last is decided in one step on
 * the count: a reference that is not the last is dropped, and the last is
 * left for its holder to release the description's objects and then drop.
 */
static void description_last(void)
{
    struct open_file *ofd = fd_ofd_new();

    check(ofd != 0, "a description for the last reference");
    if (!ofd) {
        return;
    }
    fd_ofd_ref(ofd);
    check(fd_ofd_unref_unless_last(ofd) == 1 && ofd->refcount == 1,
          "a reference that is not the last is dropped");
    check(fd_ofd_unref_unless_last(ofd) == 0 && ofd->refcount == 1,
          "the last is left for its holder");
    fd_ofd_unref(ofd);
    check(allocations_held() == 0, "the last reference frees the description");
}

/**
 * A remount read-only is refused while a description holds a write
 * reservation through what it makes read-only, EBUSY: a base counts those
 * through any bind of it, a bind only its own, as Linux's
 * sb_prepare_remount_readonly counts every mount of the superblock and
 * mnt_make_readonly one mount. Once begun, a reservation for writing through
 * it is EROFS, and so is a second remount, EBUSY, until it ends; a writer
 * through a read-only base is EROFS after it. A remount of the base's own
 * flag alone (MS_BIND) counts and holds off only the writers through the
 * base, as Linux's mnt_make_readonly of that one mount, and once the base
 * alone is read-only a writer through a bind is admitted.
 */
static void remount_writers(void)
{
    struct vfs_mount base = {0}, bind = {0}, bind2 = {0};
    struct open_file *w = fd_ofd_new(), *n = fd_ofd_new();
    struct vfs_ref ref, ref2;
    int node;

    check(w && n, "descriptions for the remount rows");
    if (!w || !n) {
        fd_ofd_unref(w);
        fd_ofd_unref(n);
        return;
    }
    bind.bind_of = &base;
    bind2.bind_of = &base;
    ref.mnt = &bind;
    ref.node = &node;
    ref2.mnt = &bind2;
    ref2.node = &node;
    check(fd_ofd_access(w, &ref, 1) == 0,
          "a description reserves a file for writing through a bind");
    check(fd_mount_readonly_begin(&base, 0) == -EBUSY && !base.readonly_pending,
          "the base's remount read-only is refused while it lives");
    check(fd_mount_readonly_begin(&bind2, 0) == 0 && bind2.readonly_pending,
          "another bind's is not, since no description writes through it");
    check(fd_ofd_access(n, &ref2, 1) == -EROFS && n->access == 0,
          "a writer through that bind is refused while its remount runs");
    fd_mount_readonly_end(&bind2);
    check(fd_ofd_access(n, &ref2, 1) == 0, "and admitted after it ends");
    check(fd_mount_readonly_begin(&base, 1) == 0 && base.readonly_pending == 2,
          "the base's own flag goes read-only alone while a bind of it writes");
    fd_ofd_access_drop(n);
    check(fd_ofd_access(n, &ref2, 1) == 0, "and a writer through a bind is admitted meanwhile");
    ref2.mnt = &base;
    check(fd_ofd_access(n, &ref2, 1) == -EROFS, "but not one through the base");
    ref2.mnt = &bind2;
    fd_mount_readonly_end(&base);
    base.mnt_rdonly = 1;
    check(fd_ofd_access(n, &ref2, 1) == 0, "a bind writes over a base read-only alone");
    ref2.mnt = &base;
    check(fd_ofd_access(n, &ref2, 1) == -EROFS, "and the base itself does not");
    ref2.mnt = &bind2;
    base.mnt_rdonly = 0;
    check(fd_ofd_access(w, &ref2, 1) == 0 && bind.writers == 0 && bind2.writers == 2 &&
              base.writers == 0 && base.fs_writers == 2,
          "a reservation asked again through another bind counts through that one alone, and once "
          "for the file system");
    check(fd_mount_readonly_begin(&bind, 1) == 0 && fd_mount_readonly_begin(&bind2, 1) == -EBUSY,
          "so the first bind may go read-only and the other may not");
    fd_mount_readonly_end(&bind);
    fd_ofd_access_drop(n);
    fd_ofd_access_drop(w);
    check(bind2.writers == 0 && base.writers == 0 && base.fs_writers == 0,
          "and neither a mount nor the file system keeps a writer after the drops");
    check(fd_mount_readonly_begin(&base, 0) == 0 && fd_mount_readonly_begin(&base, 0) == -EBUSY,
          "with no writer the base's remount begins, and a second one is refused");
    check(fd_ofd_access(n, &ref, 1) == -EROFS, "a writer through a bind of the base is refused");
    base.flags = VFS_MS_RDONLY;
    fd_mount_readonly_end(&base);
    check(fd_ofd_access(n, &ref, 1) == -EROFS && fd_ofd_access(n, &ref, 2) == 0,
          "and through the read-only base after, while an executable reservation is not");
    fd_ofd_unref(w);
    fd_ofd_unref(n);
    check(allocations_held() == 0, "the remount rows free their descriptions");
}

/**
 * A swap file's reservation (3) keeps writers out of its file, ETXTBSY, as
 * an executable one does, and counts as a writer of its mount, as Linux's
 * swapon holds its file open for writing: it is EROFS through a read-only
 * bind and through a bind of a base that a remount is making read-only,
 * and while it lives a remount read-only of its bind or its base is EBUSY,
 * though the base's own flag alone may go read-only. Once it is dropped,
 * and under an executable reservation of the same file, the base's remount
 * begins.
 */
static void swap_reservations(void)
{
    struct vfs_mount base = {0}, bind = {0};
    struct open_file *s = fd_ofd_new(), *n = fd_ofd_new();
    struct vfs_ref ref;
    int node;

    check(s && n, "descriptions for the swap rows");
    if (!s || !n) {
        fd_ofd_unref(s);
        fd_ofd_unref(n);
        return;
    }
    bind.bind_of = &base;
    ref.mnt = &bind;
    ref.node = &node;
    bind.flags = VFS_MS_RDONLY;
    check(fd_ofd_access(s, &ref, 3) == -EROFS && s->access == 0 && !s->access_writes,
          "a swap file through a read-only bind is refused");
    bind.flags = 0;
    check(fd_mount_readonly_begin(&base, 0) == 0, "the base's remount read-only begins");
    check(fd_ofd_access(s, &ref, 3) == -EROFS && s->access == 0,
          "and a swap file through a bind of it is refused while it runs");
    fd_mount_readonly_end(&base);
    check(fd_ofd_access(s, &ref, 3) == 0 && s->access == 2 && s->access_writes,
          "and admitted after it ends");
    check(fd_ofd_access(n, &ref, 1) == -ETXTBSY && n->access == 0,
          "a writer of the swap file is refused");
    check(fd_mount_readonly_begin(&bind, 0) == -EBUSY && !bind.readonly_pending,
          "the bind's remount read-only is refused while swap is on");
    check(fd_mount_readonly_begin(&base, 0) == -EBUSY && !base.readonly_pending,
          "and so is the base's");
    check(fd_mount_readonly_begin(&base, 1) == 0 && base.readonly_pending == 2,
          "but the base's own flag alone goes read-only");
    fd_mount_readonly_end(&base);
    fd_ofd_access_drop(s);
    check(s->access == 0 && !s->access_writes, "swapoff's drop clears the reservation");
    check(fd_ofd_access(s, &ref, 2) == 0 && !s->access_writes &&
              fd_mount_readonly_begin(&base, 0) == 0,
          "and an executable reservation holds off no remount");
    fd_mount_readonly_end(&base);
    fd_ofd_unref(s);
    fd_ofd_unref(n);
    check(allocations_held() == 0, "the swap rows free their descriptions");
}

/**
 * Copy a table with a slot another thread's open has reserved and one
 * descriptor that is open: the reservation is free in the copy, and the open
 * descriptor is there with the description it shares.
 */
static void table_copies(void)
{
    fd_table_t table;
    fd_table_t *copy;
    int reserved, open;

    check(fd_table_init(&table) == 0, "table allocation for the copy");
    reserved = fd_alloc(&table);
    open = fd_alloc(&table);
    check(reserved >= 0 && open >= 0, "a reservation and an open descriptor");
    if (reserved < 0 || open < 0) {
        return;
    }
    fd_slot(&table, open)->type = FD_TYPE_CONSOLE;
    fd_install(&table, open);
    copy = fd_table_dup(&table);
    check(copy != NULL, "table copy allocation");
    if (copy) {
        check(fd_slot(copy, reserved)->type == FD_TYPE_NONE && !fd_slot(copy, reserved)->ofd,
              "a reserved slot is free in the copy");
        check(fd_slot(copy, open)->type == FD_TYPE_CONSOLE &&
                  fd_slot(copy, open)->ofd == fd_slot(&table, open)->ofd,
              "an open descriptor is in the copy");
        check(fd_alloc(copy) == reserved, "the copy allocates the reserved slot");
        fd_free(copy, reserved);
        k_memset(fd_slot(copy, open), 0, sizeof((*fd_slot(copy, open))));
        fd_table_delete(copy);
    }
    fd_free(&table, reserved);
    fd_free(&table, open);
    fd_table_free(&table);
    check(allocations_held() == 0, "table copy releases every allocation");
}

static fd_table_t *socket_table; /* the table that `table_takes_socket` copies */
static struct socket *socket_held;
static int socket_refs, socket_ref_unlocked;

/** Count the references a copy takes, and those it takes without the lock of
 * the table it copies. */
void socket_ref(struct socket *sock)
{
    socket_held = sock;
    socket_refs++;
    if (!socket_table || !socket_table->lock.locked) {
        socket_ref_unlocked++;
    }
}

/**
 * Fork's copy of a table with one socket: the copy takes the socket's
 * reference before it lets go of the table's lock, since a sharer's close may
 * free the socket right after, and so does `fd_peek` with a reference.
 */
static void table_takes_socket(void)
{
    static process_t owner;
    static int object;
    fd_table_t table;
    fd_table_t *copy;
    fd_entry_t seen;
    int fd, rc;

    check(fd_table_init(&table) == 0 && (fd = fd_alloc(&table)) >= 0,
          "a table with one descriptor");
    fd_slot(&table, fd)->type = FD_TYPE_SOCKET;
    fd_slot(&table, fd)->sock = (struct socket *)&object;
    fd_install(&table, fd);
    socket_table = &table;
    copy = fd_table_copy(&table);
    socket_table = NULL;
    check(copy != NULL && socket_refs == 1 && socket_held == (struct socket *)&object,
          "the copy takes one reference to the socket");
    check(socket_ref_unlocked == 0, "and takes it under the table's lock");
    socket_table = &table;
    owner.fds = &table;
    rc = fd_peek(&owner, fd, &seen, FD_PEEK_REF);
    socket_table = NULL;
    check(rc == 0 && socket_refs == 2 && socket_ref_unlocked == 0,
          "and so does the copy of one descriptor");
    fd_ofd_unref(seen.ofd);
    if (copy) {
        fd_ofd_unref(fd_slot(copy, fd)->ofd);
        k_memset(fd_slot(copy, fd), 0, sizeof(*fd_slot(copy, fd)));
        fd_table_delete(copy);
    }
    fd_free(&table, fd);
    fd_table_free(&table);
    check(allocations_held() == 0, "the copy with a socket releases every allocation");
}

/**
 * A descriptor the heap has no room for is ENOMEM, whether its description
 * or the table's growth fails, and leaves its slot free; a minimum at the
 * limit is EMFILE. The growth a dup2 needs is ENOMEM when the heap has no
 * room, and a destination outside the limit is EBADF.
 */
static void allocation_errors(void)
{
    struct open_file *kept = fd_ofd_new(); /* leaves fd.c none to use again */
    fd_table_t table;
    int i, fd;

    check(fd_table_init(&table) == 0, "a table for the allocation errors");
    fail_after = 0;
    fd = fd_alloc(&table);
    fail_after = -1;
    fd_ofd_unref(kept);
    check(fd == -ENOMEM && allocations_held() == 1 && fd_slot(&table, 0)->type == FD_TYPE_NONE &&
              !fd_slot(&table, 0)->ofd,
          "a description the heap has no room for is ENOMEM and leaves the slot free");
    for (i = 0; i < FD_TABLE_FIRST; i++) {
        check(fd_alloc(&table) == i, "the first entries are taken in order");
    }
    fail_after = 0;
    fd = fd_alloc(&table);
    fail_after = -1;
    check(fd == -ENOMEM && fd_table_cap(&table) == FD_TABLE_FIRST,
          "a description the heap has no room for in a full table is ENOMEM");
    i = allocations;
    fail_after = 2; /* the description's record and its spare count */
    fd = fd_alloc(&table);
    fail_after = -1;
    check(fd == -ENOMEM && fd_table_cap(&table) == FD_TABLE_FIRST && allocations_held() == i,
          "a table the heap has no room to grow is ENOMEM and frees the description");
    check(fd_alloc(&table) == FD_TABLE_FIRST && fd_table_cap(&table) == 2 * FD_TABLE_FIRST,
          "a growth adds a chunk as large as the table");
    check(fd_alloc_from(&table, fd_nr_open) == -EMFILE, "a minimum at the limit is EMFILE");
    fail_after = 0;
    fd = fd_table_reach(&table, FD_TABLE_LIMIT - 1);
    fail_after = -1;
    check(fd == -ENOMEM && fd_table_cap(&table) == 2 * FD_TABLE_FIRST,
          "a dup2 past the end of a table the heap cannot grow is ENOMEM");
    check(fd_table_reach(&table, fd_nr_open) == -EBADF && fd_table_reach(&table, -1) == -EBADF,
          "a dup2 destination outside the limit is EBADF");
    for (i = 0; i <= FD_TABLE_FIRST; i++) {
        fd_free(&table, i);
    }
    fd_table_free(&table);
    check(allocations_held() == 0, "the allocation errors leave nothing allocated");
}

/**
 * Every description of a node holds it, one whose release is under way only
 * while another reference keeps it, and a description of another node or
 * one released holds nothing.
 */
static void description_holders(void)
{
    struct vfs_mount mnt = {0};
    struct open_file *a = fd_ofd_new();
    struct open_file *b = fd_ofd_new();
    struct open_file *other = fd_ofd_new();
    int node, elsewhere;

    check(a && b && other, "three descriptions");
    if (!a || !b || !other) {
        return;
    }
    mnt.type = &plain_type;
    a->vmnt = b->vmnt = other->vmnt = &mnt;
    a->vnode = b->vnode = &node;
    other->vnode = &elsewhere;
    check(fd_ofd_holders(&mnt, &node, NULL) == 2, "every description of the node holds it");
    check(fd_ofd_holders(&mnt, &node, a) == 1, "a description that is going does not");
    fd_ofd_ref(a);
    check(fd_ofd_holders(&mnt, &node, a) == 2, "one that another reference keeps does");
    fd_ofd_unref(a);
    fd_ofd_unref(a);
    fd_ofd_unref(b);
    fd_ofd_unref(other);
    check(fd_ofd_holders(&mnt, &node, NULL) == 0 && allocations_held() == 0,
          "released descriptions hold nothing");
}

/**
 * The last end of a description on a type that reads without the big lock
 * takes the lock for inotify only when a watch may want its close: not for a
 * watch on another file system, as Linux's fsnotify_sb_has_watchers asks of
 * the file's super block (include/linux/fsnotify.h:34-37, 81), nor for one
 * on its own that asks for other events, the close of a writer among them.
 */
static void description_watch(void)
{
    struct vfs_mount quiet = {0}, watched = {0};
    struct open_file *a = fd_ofd_new();
    struct open_file *b = fd_ofd_new();
    struct open_file *c = fd_ofd_new();
    int takes;

    check(a && b && c, "three descriptions");
    if (!a || !b || !c) {
        return;
    }
    quiet.type = &unlocked_type;
    watched.type = &unlocked_type;
    watched.inotify_watched = 1;
    a->vmnt = &quiet;
    a->watch_flags = OFD_WATCH_OPEN;
    b->vmnt = &watched;
    b->watch_flags = OFD_WATCH_OPEN;
    c->vmnt = &watched;
    c->watch_flags = OFD_WATCH_OPEN | OFD_WATCH_WRITE;
    takes = big_takes;
    watches_want = IN_CLOSE_WRITE | IN_CLOSE_NOWRITE;
    fd_ofd_unref(a);
    check(big_takes == takes,
          "a description ends without the big lock while only another file system is watched");
    watches_want = IN_CLOSE_WRITE;
    fd_ofd_unref(b);
    check(big_takes == takes, "and one no watch asks the close of");
    fd_ofd_unref(c);
    check(big_takes == takes + 1, "and one whose close a watch may want takes it");
    watches_want = 0;
    check(allocations_held() == 0, "and all three are freed");
}

/** The mount a bind shows, or the mount itself, as vfs.c's: the remount
 * rows alone make binds, of a base that is no bind. */
const struct vfs_mount *vfs_mount_base(const struct vfs_mount *m)
{
    return m->bind_of ? m->bind_of : m;
}

/** vfs.c's: a bind's own flags, or a base's with its own read-only flag. */
uint32_t vfs_mount_flags(const struct vfs_mount *m)
{
    if (m->bind_of) {
        return m->flags;
    }
    return (m->flags & ~VFS_MS_RDONLY) | (m->mnt_rdonly ? VFS_MS_RDONLY : 0);
}

/** vfs.c's: the base's VFS_MS_RDONLY, the file system's state. */
int vfs_sb_rdonly(const struct vfs_mount *m)
{
    return (vfs_mount_base(m)->flags & VFS_MS_RDONLY) != 0;
}

/** vfs.c's: the mount's own flag or its file system's. */
int vfs_mount_rdonly(const struct vfs_mount *m)
{
    return (vfs_mount_flags(m) & VFS_MS_RDONLY) || vfs_sb_rdonly(m);
}

/** vfs.c's: the type's unpin of `token`, nothing for NULL, which every
 * description of the rows has. */
void vfs_unpin(struct vfs_mount *mnt, void *token)
{
    if (token) {
        mnt->type->ops->unpin(mnt, token);
    }
}

/** One thread runs here, so a sleeping lock is always free. */
void rwsem_init_key(struct rwsem *s, const char *name, const struct lockdep_key *key)
{
    (void)s;
    (void)name;
    (void)key;
}

/** Free, as every lock here. */
void mutex_init_key(struct mutex *m, const char *name, const struct lockdep_key *key)
{
    (void)m;
    (void)name;
    (void)key;
}

/** Free, as every lock here. */
int down_read_killable(struct rwsem *s)
{
    (void)s;
    return 0;
}

/** Nothing was taken. */
void up_read(struct rwsem *s)
{
    (void)s;
}

/**
 * Run the rows of the functions above, then those of the description lock
 * and the namespace lock on one description:
 *
 * - on the KRFFS root's type the description lock comes first, as Linux's
 *   f_pos_lock comes before i_rwsem, and the namespace lock after it
 *   completes a pending move, which updates the description's node and
 *   handle, so an operation that reads the handle after the locks gets the
 *   moved node; the namespace lock is let go before the description lock;
 * - a description another operation holds is waited for with no namespace
 *   lock held, and a wake follows its release;
 * - on another type whose descriptions take the namespace lock, a move
 *   updates the node and leaves the handle, an open record of the type's
 *   own;
 * - a type that needs no serialising takes no namespace lock, and a
 *   description with no mount takes only its own lock.
 *
 * Returns 0 when every check passed and 1 otherwise.
 */
int main(void)
{
    fd_table_t table;
    struct vfs_mount mnt = {0};
    int fd;

    stdio_allocations();
    boot_pids();
    process_allocations();
    child_allocations();
    shared_limits();
    table_copies();
    table_takes_socket();
    allocation_errors();
    description_holders();
    description_watch();
    shared_closes();
    lookup_races_close();
    numbers_given_back();
    open_and_close_take_the_lock_twice();
    lookup_races_dup2();
    lookup_holds_during_dup2();
    lookup_races_growth();
    shared_dup2();
    shared_dup2_open();
    table_chunks();
    description_last();
    remount_writers();
    swap_reservations();
    status_flags_row();
    if (fd_table_init(&table) != 0 || (fd = fd_alloc(&table)) < 0) {
        return 1;
    }
    reader = fd_slot(&table, fd)->ofd;
    mnt.type = &vfs_krffs_type;
    reader->vmnt = &mnt;
    reader->vnode = &old_node;
    reader->fhandle = &old_node;
    pending = 1;
    fd_ofd_lock(reader);
    operation(reader->vmnt, reader->fhandle);
    fd_ofd_unlock(reader);
    check(waits == 1 && !pending && depth == 0, "relocation wait completed");

    reader->busy = 1;
    fd_ofd_lock(reader);
    fd_ofd_unlock(reader);
    check(waits == 2 && depth == 0, "shared description wait completed");

    mnt.type = &other_type;
    reader->vnode = &old_node;
    reader->fhandle = &old_node;
    fd_ofd_repoint(&mnt, &old_node, &new_node);
    check(reader->vnode == &new_node && reader->fhandle == &old_node,
          "mounted open handle remains stable during node relocation");
    fd_ofd_lock(reader);
    check(depth == 1, "other mounted types take the namespace lock after the description lock");
    fd_ofd_unlock(reader);
    mnt.type = &plain_type;
    fd_ofd_lock(reader);
    check(depth == 0, "a file system that needs no serialising takes no namespace lock");
    fd_ofd_unlock(reader);
    reader->vmnt = 0;
    fd_ofd_lock(reader);
    fd_ofd_unlock(reader);
    check(depth == 0 && !reader->busy, "raw description lock is balanced");
    fd_free(&table, fd);
    fd_table_free(&table);
    if (!fails) {
        printf("fd_hosttest: pass: stdio allocation, description ordering, shared limits, "
               "shared closes, chunks, allocation errors and open descriptions\n");
    }
    return fails != 0;
}
