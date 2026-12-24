/**
 * Drive exit cleanup through a contended close and working-directory release.
 *
 * host-deps: rach2/sys/proc/child_signal.c tests/host/compat/bkl_held.c
 * host-deps: rach2/sys/proc/proc_hooks.c
 * host-deps: tests/host/compat/tasklist_none.c
 * host-deps: tests/host/compat/proc_children_host.c
 *
 * The file callbacks wait on a queue of the kernel's wait queue code, which
 * is included whole. The scheduler substitute releases the lock only after
 * observing the blocked waiter, then wakes it. No timer or probability
 * decides whether cleanup sleeps.
 *
 * The thread's address space must go at its end, once, after its futex words,
 * which are in it, and before its files and the publication of its death, as
 * Linux's exit_mm drops it before the zombie can be reaped. What closing the
 * files put on the loopback backlog is delivered once, with interrupts off,
 * before the directories go and the death is published.
 *
 * A process of two threads ends whole with the thread that goes last: a
 * leader that ends first stays a zombie and tells nobody, and the other
 * thread, which no wait reports, takes itself off the list, frees its record
 * and tells the parent; when the leader ends last, it tells the parent
 * itself. A traced thread tells its tracer, stays a zombie and holds back
 * the end of its process until it is released.
 *
 * Under the debug shell the last thread of init, and of no other process, ends
 * every other process, once it is known to be the last and before its own
 * process's end goes on.
 */
#define WAIT_QUEUE_HOSTTEST
#include "proc/wait_queue.c"
#include "proc/exit.c"
#include "arch/i686/mmu.h"
#define NS_FIRST_OWN_EXIT
#include "ns_first.h"
#include "proc/tgroup.h"

extern int printf(const char *format, ...);

process_t *proc_list;
static process_t child;
static process_t parent;
static struct tgroup child_group;
static struct tgroup parent_group;
struct percpu cpu_table[NR_CPUS];

/** The exchange behind `sched_mb`, the barrier the wait and its wakers
 * pass: one thread here, so a plain swap. */
unsigned int arch_atomic_xchg(volatile unsigned int *p, unsigned int value)
{
    unsigned int was = *p;

    *p = value;
    return was;
}
static int dropped;
static wait_queue_t lock_wait;
static int lock_free;
/* Whether the close of the files, and the release of the directories,
 * wait for the lock, and whether the child has a parent to notify. */
static int fd_wait;
static int cwd_wait;
static int with_parent;
static int closed;
static int cwd_released;
static int root_released;
static int adopted;
static int notified;
static int switches;
static int others_ended;
static int failures;

volatile uint32_t init_pid;
bool debug_shell_is_home;

/** Count and print a failure when `condition` is false. */
#define CHECK(condition, detail)                     \
    do {                                             \
        if (!(condition)) {                          \
            printf("exit-test: fail: %s\n", detail); \
            failures++;                              \
        }                                            \
    } while (0)

/**
 * The condition of the lock wait: whether the lock is free. The process must
 * not be a zombie yet.
 */
static int available(void *arg)
{
    CHECK(arg == &lock_wait, "the wait keeps its lock");
    CHECK(child.state != PROC_ZOMBIE, "cleanup is not yet reapable");
    return lock_free;
}

/**
 * The one switch of a lock wait: check that the child is blocked on the lock,
 * release the lock and wake the child, and return to it running.
 */
void schedule(void)
{
    CHECK(child.state == PROC_BLOCKED, "cleanup blocked before scheduling");
    CHECK(lock_wait.head == &child.waiter, "the lock has the dying waiter");
    CHECK(!notified, "the parent is not notified during cleanup");
    CHECK(child.in_syscall, "interrupt preemption stays deferred");
    switches++;
    lock_free = 1;
    wq_wake_all(&lock_wait);
    CHECK(child.state == PROC_READY, "the lock release wakes cleanup");
    child.state = PROC_RUNNING;
}

/** The parent's wake: make `p` ready and woken if it is blocked; no
 * processor needs an interrupt. */
int sched_wake_blocked(process_t *p)
{
    if (p->state == PROC_BLOCKED) {
        p->woken = 1;
        p->state = PROC_READY;
    }
    return -1;
}

/** No other processor: no row asks for an interrupt. */
void smp_kick(int cpu)
{
    (void)cpu;
}

/** Exit cleanup must not ask; a call fails the row. */
int signal_pending(void)
{
    CHECK(0, "cleanup must use an uninterruptible wait");
    return 1;
}

/** Take the lock after a wait, which `schedule` ends. */
static void wait_for_lock(void)
{
    lock_free = 0;
    CHECK(wq_wait_event_nointr(&lock_wait, available, &lock_wait) == 0, "the lock wait completes");
    CHECK(child.state == PROC_RUNNING, "the wait returns running");
    CHECK(!wq_active(&lock_wait), "the wait leaves no queued record");
}

/** Close the child's files, after a wait for the lock when `fd_wait` is set.
 * What a close sends to this machine marks the thread, whose cleanup then
 * delivers it. */
void proc_files_put(process_t *p)
{
    CHECK(p == &child, "cleanup closes the dying process's files");
    CHECK(child.state != PROC_ZOMBIE, "files close before death is published");
    if (fd_wait) {
        wait_for_lock();
    }
    closed = 1;
    p->work |= WORK_LOOP;
}

/** The end of the calls' holds on the files a KRFFS lost meanwhile: the child
 * has none. */
void vfs_call_end(void)
{}

/** The working directory and the root go together, with the record they
 * are kept in. */
void proc_fs_put(process_t *p)
{
    CHECK(p == &child && closed, "the directories are released after the files");
    CHECK(child.state != PROC_ZOMBIE, "the directories are released before death is published");
    if (cwd_wait) {
        wait_for_lock();
    }
    cwd_released = root_released = 1;
}

static int vfork_released;
static int thread_released;
static int ref_gets;

/* Whether the substitute `kirq_save` has interrupts off, and the loopback
 * drains the cleanup ran. */
static int irq_off;
static int loop_drained;

/** Turn interrupts off, as the kernel's bracket does. */
uint32_t kirq_save(void)
{
    uint32_t was = (uint32_t)!irq_off;

    irq_off = 1;
    return was;
}

/** Put interrupts back as `kirq_save` found them. */
void kirq_restore(uint32_t flags)
{
    irq_off = flags ? 0 : 1;
}

/* The times the end let go of the big lock, and whether the signal state's
 * lock is held. */
static int lock_dropped;
static int state_locked;

/** Check that the big lock goes, whatever its depth, before any part of the
 * end. */
int bkl_drop(void)
{
    CHECK(irq_off && !thread_released && !dropped, "the big lock goes first, interrupts off");
    lock_dropped++;
    return 2;
}

/** The signal state's lock, under which a process's threads are counted. */
uint32_t signal_state_lock(void)
{
    CHECK(!state_locked, "the signal state's lock is not taken twice");
    state_locked = 1;
    return 0;
}

/** Let go of the signal state's lock. */
void signal_state_unlock(uint32_t flags)
{
    (void)flags;
    state_locked = 0;
}

/** Check that the ring, which holds what closing the files sent, a FIN or a
 * reset, is delivered once, with interrupts off, after the files close and
 * before death is published. */
void syscall_loop_drain(void)
{
    child.work &= ~WORK_LOOP;
    CHECK(irq_off, "the ring is delivered with interrupts off");
    CHECK(closed && !cwd_released && child.state != PROC_ZOMBIE,
          "the ring is delivered after the files close and before death is published");
    loop_drained++;
}

static int listed;      /* the list lock is held to write */
static int tracer_told; /* the ends a tracer was told of */
static int unlisted;    /* the records taken off the list */
static int parts_freed;
static int session_ended;
static int ns_exited;

/** Take the list lock, which the caller does not hold yet. */
uint32_t tasklist_write_lock(void)
{
    CHECK(!listed, "the list lock is not taken twice");
    listed = 1;
    return 0;
}

/** Let the list lock go. */
void tasklist_write_unlock(uint32_t flags)
{
    (void)flags;
    listed = 0;
}

/** Count the end a tracer is told of. */
void ptrace_exit_notify(process_t *p)
{
    CHECK(listed && (p->ptrace & PT_TRACED) && p->state == PROC_ZOMBIE,
          "a tracer is told of a traced zombie, under the list lock");
    tracer_told++;
}

/** Check that the processor's reference is taken while no other thread can
 * reap the record, and count it. */
void proc_ref_get(process_t *p)
{
    CHECK(p == current_proc && p->state != PROC_ZOMBIE,
          "the processor's reference is taken before the thread is a zombie");
    ref_gets++;
}

/** Take `p` off its group's threads, as the real function does with the
 * list's other links. */
void proc_unlist(process_t *p)
{
    process_t **link = &p->tg->threads;

    CHECK(listed, "a record leaves the list under the list lock");
    while (*link != p) {
        link = &(*link)->group_link.next;
    }
    *link = p->group_link.next;
    p->state = PROC_UNUSED;
    unlisted++;
}

/** Count the free of a record's parts. */
void proc_free_parts(process_t *p)
{
    CHECK(!listed && p->state == PROC_UNUSED, "a record's parts go once it is off the list");
    parts_freed++;
}

/** Check that a thread's counts go to its process while it is listed. */
void proc_thread_fold(process_t *t)
{
    (void)t;
    CHECK(listed, "a thread leaves its counts while it is listed");
}

/** Check that the last thread gives up the terminals before it is a zombie
 * and while its namespaces are there. */
void proc_session_end(void)
{
    CHECK(current_proc->state != PROC_ZOMBIE && !ns_exited, "the terminals go before the death");
    session_ended++;
}

/** Check that the namespaces go before the death is published. */
void ns_exit(process_t *self)
{
    CHECK(self == current_proc && self->state != PROC_ZOMBIE,
          "the namespaces go before the death is published");
    ns_exited++;
}

/** Check that the timers aimed at the ending thread are let go of before
 * it is a zombie, and publish that state as the real function does under
 * the timers' lock, after which their signals go to its process. */
void ptimer_thread_exit(process_t *self)
{
    CHECK(self->state != PROC_ZOMBIE, "a thread's timers' notifications go before it is a zombie");
    self->state = PROC_ZOMBIE;
}

/** Check that pidfds are woken once their thread is a zombie, which a poll
 * reads. */
void pidfd_notify(const process_t *t)
{
    CHECK(listed && t->state == PROC_ZOMBIE, "a thread's pidfds are woken once it is a zombie");
}

/** Nothing: the modelled threads are in no autogroup (autogroup_hosttest
 * checks the move out at exit). */
void autogroup_exit(process_t *p)
{
    (void)p;
}

/** Count the end of every other process, which comes from a thread known to be
 * the last, whose files are gone, before the process's own end goes on. */
void proc_end_others(void)
{
    CHECK(child_group.live == 0 && closed && !session_ended && !adopted &&
              child.state != PROC_ZOMBIE,
          "init's last thread ends the others while it can still sleep");
    others_ended++;
}

/** Check that the POSIX timers deleted are the child's process's. */
void ptimer_delete_all(struct tgroup *tg)
{
    CHECK(tg == child.tg, "the process's POSIX timers are deleted at its end");
}

/** Check that the semaphore adjustments applied are the child's process's. */
void sysv_exit(struct tgroup *tg)
{
    CHECK(tg == child.tg, "the process's semaphore adjustments are applied at its end");
}

/** Check that the tracees let go are the child's process's. */
void ptrace_tracer_gone(uint32_t tgid)
{
    CHECK(tgid == child.tgid, "the process's own tracees are let go at its end");
}

/**
 * Count the release of the thread's futexes, which comes before its address
 * space and its files go.
 */
void proc_thread_gone(process_t *p)
{
    CHECK(p == &child && !closed && !dropped,
          "the thread's futexes go before its address space and its files");
    thread_released++;
}

/**
 * Count the drop of the address space, which comes after the futexes and before
 * the files.
 */
void mm_drop(struct process *p)
{
    CHECK(p == &child && thread_released == 1 && !closed,
          "the address space goes after the futex words and before the files");
    CHECK(child.state != PROC_ZOMBIE, "the address space goes before death is published");
    dropped++;
}

/**
 * Count the release of a vfork parent, which comes after the files and the
 * directories.
 */
void proc_vfork_release(process_t *p)
{
    CHECK(p == &child && closed && cwd_released, "a vfork parent runs after the files go");
    vfork_released++;
}

/** Note the adoption of the children, which comes after the cleanup. */
void reparent_children(uint32_t pid)
{
    CHECK(pid == child.pid && closed && cwd_released, "children are adopted after cleanup");
    adopted = 1;
}

/** The child's parent, or NULL when the row has none. */
process_t *get_process(uint32_t pid)
{
    CHECK(pid == child.parent_pid, "notification finds the parent");
    return with_parent ? &parent : 0;
}

/** The model's siginfo of a child's end is not read. */
void proc_child_info(const process_t *p, const process_t *receiver, struct k_siginfo *info)
{
    (void)p;
    (void)receiver;
    (void)info;
}

/**
 * Count the SIGCHLD to the parent, which must follow every cleanup and find the
 * child a zombie.
 */
void signal_post_info(process_t *target, int signo, const struct k_siginfo *info)
{
    (void)info;
    CHECK(target == &parent && signo == SIGCHLD, "the parent receives sigchld");
    CHECK(closed && cwd_released && root_released && adopted, "notification follows all cleanup");
    CHECK(child.state == PROC_ZOMBIE, "notification exposes a completed zombie");
    notified++;
}

/**
 * End the child with `status`, waiting for the lock in the close of the files
 * when `files` is set and in the release of the directories when `directory`
 * is, with a parent when `has_parent` is, and check the order and the count of
 * each step.
 */
static void run_case(int files, int directory, int has_parent, int32_t status, int quiet)
{
    fd_wait = files;
    cwd_wait = directory;
    with_parent = has_parent;
    closed = cwd_released = root_released = adopted = notified = switches = vfork_released = 0;
    thread_released = ref_gets = dropped = loop_drained = irq_off = 0;
    session_ended = ns_exited = unlisted = lock_dropped = others_ended = 0;
    child.pid = 42;
    child.tgid = 42;
    child.tg = &child_group;
    child_group.leader = &child;
    child_group.threads = &child;
    child_group.live = 1;
    child_group.exiting = 0;
    child_group.no_child_signal = quiet;
    parent.tg = &parent_group;
    child.parent_pid = 7;
    child.state = PROC_RUNNING;
    child.in_syscall = 0;
    child.exit_code = -1;
    child.waiter.proc = &child;
    child.waiter.next = 0;
    parent.state = PROC_BLOCKED;
    current_proc = &child;
    wait_queue_init(&lock_wait);

    CHECK(proc_exit_cleanup(status) == 1, "the only thread's end is the process's");

    CHECK(switches == files + directory, "every requested wait was reached");
    CHECK(lock_dropped == 1 && !state_locked, "the end lets go of the big lock once");
    CHECK(thread_released == 1, "the thread's futexes are released once");
    CHECK(ref_gets == 1, "the processor takes one reference to the record");
    CHECK(dropped == 1, "the address space goes once, at the thread's end");
    CHECK(child_group.live == 0 && !unlisted, "the process has no live thread and keeps a record");
    CHECK(session_ended == 1 && ns_exited == 1, "the terminals and the namespaces go once");
    CHECK(child.state == PROC_ZOMBIE, "cleanup ends as a zombie");
    CHECK(child.exit_code == status, "the encoded wait status is preserved");
    CHECK(child.in_syscall, "remaining teardown cannot be preempted");
    CHECK(notified == (has_parent && !quiet), "the parent is notified once");
    CHECK(vfork_released == 1, "a vfork parent is let go once");
    CHECK(others_ended == (debug_shell_is_home && init_pid == child.tgid),
          "only an init under the debug shell ends every other process");
    CHECK(loop_drained == 1 && !irq_off,
          "the loopback backlog is delivered once and interrupts are back on");
    CHECK(parent.state == (has_parent ? PROC_READY : PROC_BLOCKED),
          "a blocked parent becomes ready");
    CHECK(!wq_active(&lock_wait), "cleanup leaves no waiter");
}

static process_t thread;

/** Two threads of one process, the leader `child` and `thread`, neither
 * ended, whose releases before the publication are done. */
static void two_threads(void)
{
    with_parent = 1;
    closed = cwd_released = root_released = adopted = 1;
    notified = tracer_told = unlisted = parts_freed = 0;
    child.state = thread.state = PROC_RUNNING;
    child.ptrace = thread.ptrace = 0;
    child.tracer = thread.tracer = 0;
    child.pid = child.tgid = thread.tgid = 42;
    child.parent_pid = thread.parent_pid = 7;
    thread.pid = 43;
    thread.tg = child.tg = &child_group;
    child_group.no_child_signal = 0;
    child_group.leader = child_group.threads = &child;
    child.group_link.next = &thread;
    thread.group_link.next = 0;
}

/** Publish the end of `p` as its own thread does. */
static void end_thread(process_t *p)
{
    current_proc = p;
    exit_notify(p);
}

/** Who is told of the end of a process of two threads, and when. */
static void two_thread_rows(void)
{
    two_threads();
    end_thread(&child);
    CHECK(child.state == PROC_ZOMBIE && !unlisted && !notified,
          "a leader that ends first stays a zombie and tells nobody");
    end_thread(&thread);
    CHECK(thread.state == PROC_UNUSED && unlisted == 1 && parts_freed == 1,
          "a thread that no wait reports frees its own record");
    CHECK(notified == 1 && proc_ended(&child), "and tells the parent when it was the last");

    two_threads();
    end_thread(&thread);
    CHECK(unlisted == 1 && parts_freed == 1 && !notified, "the first of two threads tells nobody");
    end_thread(&child);
    CHECK(child.state == PROC_ZOMBIE && unlisted == 1 && notified == 1,
          "a leader that ends last tells the parent and stays a zombie");

    two_threads();
    thread.ptrace = PT_TRACED;
    thread.tracer = 99;
    end_thread(&thread);
    CHECK(thread.state == PROC_ZOMBIE && tracer_told == 1 && !unlisted,
          "a traced thread stays a zombie and tells its tracer");
    end_thread(&child);
    CHECK(!notified && !proc_ended(&child), "its record holds back the end of its process");
    thread.state = PROC_UNUSED;
    thread.ptrace = 0;
    proc_release(&thread);
    CHECK(unlisted == 1 && parts_freed == 1 && notified == 1,
          "until its release, which tells the parent");

    two_threads();
    child.ptrace = PT_TRACED;
    child.tracer = 99;
    end_thread(&child);
    CHECK(tracer_told == 1 && !notified, "a traced leader's own end is its tracer's to see");
    end_thread(&thread);
    CHECK(tracer_told == 2 && !notified, "and the whole process's end before its parent's");
}

/** Run the six cases, the ends under the debug shell of init and of another
 * process, and the rows of two threads; 0 when every check passed,
 * 1 otherwise. */
int main(void)
{
    run_case(0, 0, 1, 7 << 8, 0);
    run_case(1, 0, 1, SIGKILL, 0);
    run_case(0, 1, 1, SIGSEGV, 0);
    run_case(1, 1, 1, 0, 0);
    run_case(1, 1, 0, SIGKILL, 0);
    run_case(0, 0, 1, 0, 1);
    init_pid = 42;
    run_case(0, 0, 1, 0, 0);
    debug_shell_is_home = 1;
    run_case(0, 0, 1, 0, 0);
    init_pid = 7;
    run_case(0, 0, 1, 0, 0);
    two_thread_rows();
    if (!failures) {
        printf("exit-test: result: six cases passed, six waits completed\n");
    }
    return failures ? 1 : 0;
}
