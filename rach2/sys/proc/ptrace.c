/*
 * ptrace.c: process tracing, as GDB and strace use it. See ptrace.Readme.md.
 */

#include "ptrace.h"

#include "ns.h"
#include "pidfd.h"
#include "refusal.h"
#include "sched.h"
#include "sigframe.h"
#include "tgroup.h"
#include "../fs/krffs.h"
#include "../fs/vfs.h"
#include "../lib/kerrno.h"
#include "../lib/kirq.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../mm/mm.h"
#include "../mm/paging.h"
#include "../mm/usercopy.h"
#include "../syscall.h"
#include "../syscall_internal.h"

/* The requests. */
#define PTRACE_TRACEME          0
#define PTRACE_PEEKTEXT         1
#define PTRACE_PEEKDATA         2
#define PTRACE_POKETEXT         4
#define PTRACE_POKEDATA         5
#define PTRACE_CONT             7
#define PTRACE_KILL             8
#define PTRACE_SINGLESTEP       9
#define PTRACE_ATTACH           16
#define PTRACE_DETACH           17
#define PTRACE_SYSCALL          24
#define PTRACE_SETOPTIONS       0x4200
#define PTRACE_GETEVENTMSG      0x4201
#define PTRACE_GETSIGINFO       0x4202
#define PTRACE_SETSIGINFO       0x4203
#define PTRACE_GETREGSET        0x4204
#define PTRACE_SETREGSET        0x4205
#define PTRACE_SEIZE            0x4206
#define PTRACE_INTERRUPT        0x4207
#define PTRACE_LISTEN           0x4208
#define PTRACE_GET_SYSCALL_INFO 0x420E

/* The event message of a system call stop, at its entry and at its exit. */
#define PTRACE_EVENTMSG_SYSCALL_ENTRY 1u
#define PTRACE_EVENTMSG_SYSCALL_EXIT  2u

/* The options: an event's bit is 1 << the event, and the rest. */
#define PTRACE_O_TRACESYSGOOD 0x00000001u
#define PTRACE_O_TRACEEXEC    0x00000010u
#define PTRACE_O_EXITKILL     0x00100000u
#define PTRACE_O_MASK         0x001000FFu

/* In place of a signal for `ptrace_detach`. */
#define PTRACE_KEEP (-1)

/** Whether `t` has SIGKILL pending, with the signal state locked. */
static int kill_pending(const process_t *t)
{
    return ((t->sig_pending | t->tg->pending) & KSIG_BIT(SIGKILL)) != 0;
}

/**
 * Stop the current thread for its tracer with the wait status `status` until
 * the tracer resumes it, or SIGKILL ends the stop, and return the signal the
 * resume gave, 0 for none or after SIGKILL.
 *
 * The tracer's wait reports the stop once; a SIGCHLD and a wake of the tracer's
 * child queue tell it of the stop. `info` is the siginfo PTRACE_GETSIGINFO
 * reads; NULL, for a group stop of a thread not seized, leaves the stop without
 * one, and the request fails with -EINVAL, as Linux's do_jobctl_trap passes
 * ptrace_stop no siginfo. A thread its tracer has let go before the stop is
 * made does not stop, and gets the low byte of the stop's own code back with
 * `info`, as from Linux's ptrace_stop: the signal of a signal's stop, and at a
 * system call's with PTRACE_O_TRACESYSGOOD a number that no signal has. A
 * thread whose tracer is ending stops, and the tracer's end resumes it
 * (`ptrace_tracer_gone`). A signal sent during the stop marks no stopped thread
 * (`sig_wants`), so the thread looks for one at the stop's end
 * (`signal_recalc`), as Linux 6.18.67's ptrace_stop does
 * (kernel/signal.c:2578-2583).
 *
 * The stop takes only the signal state's lock and those the tracer's notice
 * takes, as Linux's ptrace_stop runs under the thread's siglock
 * (kernel/signal.c:2233-2382): it holds the tracer by a reference, and
 * publishes the stop under the signal state's lock only while the thread is
 * still traced by that tracer, which a detach clears under the same lock before
 * it looks for a stop to end (`ptrace_detach`), so that a stop either is seen
 * and ended there or is not made. A pending SIGKILL prevents publication, as in
 * Linux's ptrace_stop (kernel/signal.c:2140-2147).
 */
static int ptrace_stop(uint32_t status, const struct k_siginfo *info)
{
    process_t *self = current_proc;
    uint32_t tpid = self->tracer;
    process_t *tracer = get_process_ref(tpid);
    struct k_siginfo chld;
    uint32_t irq, flags;
    int sig;

    /* A tracer reads and writes them only while the thread is stopped. */
    if (info) {
        self->ptrace_info = *info;
        self->ptrace_info_signo = (int32_t)((status >> 8) & 0x7F);
    } else {
        k_memset(&self->ptrace_info, 0, sizeof(self->ptrace_info));
    }
    irq = kirq_save();
    flags = signal_state_lock();
    if (tracer == NULL || !(self->ptrace & PT_TRACED) || self->tracer != tpid) {
        signal_state_unlock(flags);
        kirq_restore(irq);
        sig = (int)((status >> 8) & 0xFF);
        goto out;
    }
    if (kill_pending(self)) {
        signal_state_unlock(flags);
        kirq_restore(irq);
        sig = 0;
        goto out;
    }
    self->ptrace &= ~PT_LISTEN;
    if (info) {
        self->ptrace &= ~PT_NOINFO;
    } else {
        self->ptrace |= PT_NOINFO;
    }
    self->ptrace_signo = 0;
    self->ptrace_reported = 0;
    self->ptrace_status = status;
    sched_set_special_state(PROC_STOPPED);
    signal_state_unlock(flags);
    k_memset(&chld, 0, sizeof(chld));
    chld.code = CLD_TRAPPED;
    chld.pid = pid_seen_by(tracer, self->pid);
    rcu_read_lock();
    chld.uid = ns_uid_from_kernel(proc_userns(tracer), proc_ruid(self));
    rcu_read_unlock();
    chld.status = (int32_t)((status >> 8) & 0xFF);
    signal_post_info(tracer, SIGCHLD, &chld);
    wq_wake_all(&tracer->tg->chld);

    for (;;) {
        flags = signal_state_lock();
        if (!(self->ptrace & PT_FROZEN) && (self->ptrace_status == 0 || kill_pending(self))) {
            sig = self->ptrace_status == 0 ? self->ptrace_signo : 0;
            self->ptrace_status = 0;
            self->state = PROC_RUNNING;
            signal_recalc();
            signal_state_unlock(flags);
            break;
        }
        sched_set_special_state(PROC_STOPPED);
        signal_state_unlock(flags);
        schedule();
        if (current_proc->state == PROC_STOPPED) {
            idle_wait_irq_off();
        }
    }
    kirq_restore(irq);
out:
    if (tracer) {
        proc_ref_put(tracer);
    }
    return sig;
}

/**
 * Stop the current thread for its tracer with the wait status `status`, for
 * a stop that no signal makes, with the siginfo Linux 6.12's
 * ptrace_do_notify gives it (kernel/signal.c): the stop's signal, the code
 * of the status's bits 8-23, `SIGTRAP | event << 8` for an event stop, and
 * the thread's own ID and real user ID as its namespaces see them, in a
 * union kept whole (`siginfo_pack`), where SIL_KILL places them: a plain
 * system call stop's code, SIGTRAP, is a fault's TRAP_UNK, so that a
 * native siginfo copies them as Linux copies its union whole, and the i386
 * one reads the union as a fault's address. Returns what `ptrace_stop`
 * returns.
 */
static int ptrace_notify(uint32_t status)
{
    process_t *self = current_proc;
    struct k_siginfo info;

    k_memset(&info, 0, sizeof(info));
    info.code = (int32_t)((status >> 8) & 0xFFFFu);
    info.pid = pid_seen_by(self, self->pid);
    info.uid = ns_uid_from_kernel(proc_userns(self), proc_ruid(self));
    siginfo_pack(&info, SIL_KILL);
    return ptrace_stop(status, &info);
}

/** The flags are read again after each stop, since the tracer may request
 * another while the thread is stopped; a pending SIGKILL ends the loop, so
 * that signal delivery can end the thread. */
void ptrace_return_stops(void)
{
    process_t *self = current_proc;
    uint32_t signo, flags;

    for (;;) {
        flags = signal_state_lock();
        if (!(self->ptrace & PT_TRACED) || !(self->ptrace & (PT_START | PT_INTERRUPT)) ||
            kill_pending(self)) {
            signal_state_unlock(flags);
            return;
        }
        signo = self->tg->stop ? self->tg->stop : SIGTRAP;
        self->ptrace &= ~(PT_START | PT_INTERRUPT);
        signal_state_unlock(flags);
        (void)ptrace_notify(((uint32_t)PTRACE_EVENT_STOP << 16) | (signo << 8) | 0x7F);
    }
}

/**
 * Fill `info` as the siginfo of a signal the current thread's tracer gave it
 * on resuming it: SI_USER, with the tracer's process ID and real user ID as
 * the thread's namespaces see them, 0 for a tracer that has gone.
 */
static void tracer_info(struct k_siginfo *info)
{
    process_t *self = current_proc;
    const process_t *tracer;

    k_memset(info, 0, sizeof(*info));
    info->code = SI_USER;
    rcu_read_lock();
    tracer = self->tracer ? get_process(self->tracer) : NULL;
    if (tracer) {
        info->pid = pid_seen_by(self, self->tracer);
        info->uid = ns_uid_from_kernel(proc_userns(self), proc_ruid(tracer));
    }
    rcu_read_unlock();
}

int ptrace_signal_stop(int signo, struct k_siginfo *info)
{
    process_t *self = current_proc;
    int sig;

    if (!(self->ptrace & PT_TRACED) || signo == SIGKILL) {
        return signo;
    }
    sig = ptrace_stop(((uint32_t)signo << 8) | 0x7F, info);
    if (sig <= 0 || sig > KSIG_MAX) {
        return 0;
    }
    if (sig == self->ptrace_info_signo) {
        *info = self->ptrace_info;
    } else {
        tracer_info(info);
    }
    if (self->sig_blocked & KSIG_BIT(sig)) {
        signal_post_thread(self, sig, info);
        return 0;
    }
    return sig;
}

int ptrace_group_stop(void)
{
    process_t *self = current_proc;
    uint32_t status, flags;
    int seized;

    flags = signal_state_lock();
    if (!(self->ptrace & PT_TRACED) || self->stop_seen || self->tg->stop == 0) {
        signal_state_unlock(flags);
        return 0;
    }
    self->stop_seen = 1;
    self->ptrace &= ~PT_INTERRUPT;
    seized = (self->ptrace & PT_SEIZED) != 0;
    status = (self->tg->stop << 8) | 0x7F;
    signal_state_unlock(flags);
    if (seized) {
        (void)ptrace_notify(status | (uint32_t)PTRACE_EVENT_STOP << 16);
    } else {
        (void)ptrace_stop(status, NULL);
    }
    ptrace_return_stops();
    return 1;
}

/**
 * Mark signal work for the thread `t`, which has a stop to take: one its
 * tracer requested (`PT_INTERRUPT`), or its process's, which a detach
 * leaves it owing, and wake it if it sleeps or interrupt the processor it
 * runs on (`sched_wake_signal`), as Linux 6.12's ptrace_signal_wake_up
 * sets TIF_SIGPENDING before signal_wake_up_state's wake or kick
 * (include/linux/sched/signal.h, kernel/signal.c:759-773). A
 * wait that ends on that flag (WQ_SIGFLAG) asks `signal_pending`, which answers
 * yes for the request, only once it is set; a wake without it finds the wait's
 * condition false and sleeps again. The work's barrier comes between the flag
 * and the read of the state, which a sleeper sets before it tests the flag. The
 * signal state is locked.
 */
static void ptrace_signal_wake(process_t *t)
{
    t->sig_woken = 1;
    proc_work_set(t, WORK_SIGNAL);
    if (t->state == PROC_BLOCKED || t != current_proc) {
        sched_wake_signal(t);
    }
}

/**
 * Request a new PTRACE_EVENT_STOP of the seized thread `t`, and wake it if
 * it sleeps, as Linux's ptrace_trap_notify does. A thread that
 * PTRACE_LISTEN keeps in its stop is let out of it at once, so that it
 * makes the new one. The signal state is locked. A frozen stop is left
 * for the request to release.
 */
static void ptrace_restop(process_t *t)
{
    t->ptrace |= PT_INTERRUPT;
    ptrace_signal_wake(t);
    if ((t->ptrace & PT_LISTEN) && !(t->ptrace & PT_FROZEN) && t->ptrace_status != 0) {
        t->ptrace &= ~PT_LISTEN;
        t->ptrace_signo = 0;
        t->ptrace_status = 0;
        sched_wake_stopped(t);
    }
}

void ptrace_group_change(struct tgroup *tg)
{
    process_t *t;

    tgroup_for_each(t, tg)
    {
        if ((t->ptrace & (PT_TRACED | PT_SEIZED)) == (PT_TRACED | PT_SEIZED)) {
            ptrace_restop(t);
        }
    }
}

/**
 * The tracing flags of the current thread, 0 when it is not traced, and in
 * `*opts` the options its tracer set, both of one moment: a detach clears them
 * in one hold of the signal state's lock, where Linux has them in one word. A
 * stop that took the flags from before a detach and the options from after it
 * would be a plain SIGTRAP, and that signal, posted to a thread nobody traces
 * any more, ends its process.
 */
static uint32_t ptrace_look(uint32_t *opts)
{
    const process_t *self = current_proc;
    uint32_t flags, pt;

    *opts = 0;
    if (!(self->ptrace & PT_TRACED)) {
        return 0;
    }
    flags = signal_state_lock();
    pt = self->ptrace;
    *opts = self->ptrace_opts;
    signal_state_unlock(flags);
    return pt;
}

void ptrace_event(int event, uint32_t msg)
{
    process_t *self = current_proc;

    if (!(self->ptrace & PT_TRACED) || !(self->ptrace_opts & (1u << event))) {
        return;
    }
    self->ptrace_msg = msg;
    (void)ptrace_notify(((uint32_t)event << 16) | ((uint32_t)SIGTRAP << 8) | 0x7F);
}

void ptrace_syscall_stop(isr_params_t *tf, uint32_t nr, int leaving)
{
    process_t *self = current_proc;
    uint32_t opts, pt = ptrace_look(&opts), signo = SIGTRAP;
    struct k_siginfo info;
    int stepping = leaving && (pt & PT_STEP);
    int sig;

    if (!(pt & PT_TRACED) || (!(pt & PT_SYSCALL) && !stepping)) {
        return;
    }
    k_memset(&info, 0, sizeof(info));
    if (stepping) {
        info.code = TRAP_TRACE;
        info.addr = FRAME_PC(tf);
    } else if (opts & PTRACE_O_TRACESYSGOOD) {
        signo |= 0x80u;
    }
    if (!leaving) {
        self->orig_nr = (int32_t)nr;
        SC_RET(tf) = (unsigned long)-ENOSYS;
    }
    if (!stepping) {
        self->ptrace_msg = leaving ? PTRACE_EVENTMSG_SYSCALL_EXIT : PTRACE_EVENTMSG_SYSCALL_ENTRY;
    }
    sig = stepping ? ptrace_stop((signo << 8) | 0x7F, &info) : ptrace_notify((signo << 8) | 0x7F);
    if (!stepping) {
        self->ptrace_msg = 0;
    }
    if (!leaving) {
        uint32_t flags = signal_state_lock();

        if (kill_pending(self)) {
            self->orig_nr = -1;
        }
        signal_state_unlock(flags);
    }
    if (sig > 0 && sig <= KSIG_MAX) {
        if (stepping) {
            tracer_info(&info);
        } else {
            k_memset(&info, 0, sizeof(info));
            info.code = SI_KERNEL;
        }
        signal_post_thread(self, sig, &info);
    }
}

int ptrace_fork_attach(process_t *child, uint32_t flags)
{
    process_t *self = current_proc;
    int event;

    if (!(self->ptrace & PT_TRACED) || (flags & 0x00800000u)) { /* CLONE_UNTRACED */
        return 0;
    }
    if (flags & 0x00004000u) { /* CLONE_VFORK */
        event = PTRACE_EVENT_VFORK;
    } else if ((flags & 0xFFu) != SIGCHLD) {
        event = PTRACE_EVENT_CLONE;
    } else {
        event = PTRACE_EVENT_FORK;
    }
    if (!(self->ptrace_opts & (1u << event))) {
        return 0;
    }
    child->ptrace = self->ptrace & (PT_TRACED | PT_SEIZED | PT_PRIV);
    proc_set_tracer(child, self->tracer);
    child->ptrace_opts = self->ptrace_opts;
    if (child->ptrace & PT_SEIZED) {
        child->ptrace |= PT_START;
    } else {
        child->sig_pending |= KSIG_BIT(SIGSTOP);
        k_memset(&child->sig_info[SIGSTOP], 0, sizeof(child->sig_info[SIGSTOP]));
        child->sig_info[SIGSTOP].code = SI_USER;
    }
    return event;
}

void ptrace_exec(uint32_t old_tid)
{
    uint32_t opts, pt = ptrace_look(&opts);
    struct k_siginfo info;

    if (opts & PTRACE_O_TRACEEXEC) {
        ptrace_event(PTRACE_EVENT_EXEC, old_tid);
    } else if ((pt & (PT_TRACED | PT_SEIZED)) == PT_TRACED) {
        k_memset(&info, 0, sizeof(info));
        info.code = SI_USER;
        signal_post_thread(current_proc, SIGTRAP, &info);
    }
}

void ptrace_exit_notify(process_t *p)
{
    process_t *tracer;
    struct k_siginfo info;

    rcu_read_lock();
    tracer = get_process(p->tracer);
    if ((p->ptrace & PT_TRACED) && tracer != NULL) {
        proc_child_info(p, tracer, &info);
        if (!proc_ended(p) || p->parent_pid != p->tracer || proc_child_signal(p, tracer)) {
            signal_post_info(tracer, SIGCHLD, &info);
        }
        wq_wake_all(&tracer->tg->chld);
    }
    rcu_read_unlock();
}

void ptrace_dropped(const process_t *p)
{
    const process_t *tracer;

    rcu_read_lock();
    tracer = (p->ptrace & PT_TRACED) ? get_process(p->tracer) : NULL;
    if (tracer != NULL) {
        wq_wake_all(&tracer->tg->chld);
    }
    rcu_read_unlock();
}

/**
 * Tell the parent of the process `t` leads, which has ended and which its
 * tracer has let go, of the end, as the process's last thread tells the
 * parent of a process no other process traces: a SIGCHLD, and a wake of its
 * wait, which passed the process over while it was traced.
 */
static void ptrace_parent_notify(process_t *t)
{
    process_t *parent;
    struct k_siginfo info;

    rcu_read_lock();
    parent = get_process(t->parent_pid);
    if (parent != NULL) {
        proc_child_info(t, parent, &info);
        if (proc_child_signal(t, parent)) {
            signal_post_info(parent, SIGCHLD, &info);
        }
        wq_wake_all(&parent->tg->chld);
    }
    rcu_read_unlock();
}

/** Whether the process `tgid` traces the thread `t`, whose end no wait has
 * taken. The caller holds the list lock, as a tracing link changes under
 * it. */
static int ptrace_traces(uint32_t tgid, const process_t *t)
{
    return t->state != PROC_UNUSED && (t->ptrace & PT_TRACED) && t->tracer == tgid;
}

/**
 * Take `t` from its tracer, as PTRACE_DETACH, a tracer's end and its wait's
 * report of a process's end do: the step flag the kernel set and the debug
 * registers go, at the tracee's next switch or return to user mode
 * (WORK_DEBUGREG), and a thread in a ptrace stop resumes with `sig`, or for
 * PTRACE_KEEP with what the stop left: nothing once the tracer's wait has
 * reported it, and else its own code, as Linux's `exit_code` stays until
 * wait_task_stopped clears it (kernel/exit.c:1366). A thread that ended while
 * traced, which its tracer's wait would have freed, is freed here
 * (`proc_release`). A process that has ended whole, which its parent's wait
 * passed over while another process traced it, is left to the parent, which is
 * told of the end (`ptrace_parent_notify`); a parent that is the tracer is
 * ending itself, and the process goes to init with its other children
 * (`reparent_children`). All of it is one hold of the list lock and the signal
 * state's, as Linux's __ptrace_detach runs under `tasklist_lock`, so that a
 * wait finds the thread traced or let go and nothing between. A live thread
 * whose process is stopped owes the stop again, and is marked and woken to take
 * it, as Linux 6.12.115's __ptrace_unlink sets JOBCTL_STOP_PENDING and calls
 * ptrace_signal_wake_up (kernel/ptrace.c): a thread its tracer resumed during
 * the stop may sleep in a wait that ends only on its signal-work flag, which
 * nothing else would set.
 *
 * The caller keeps `t` by a reference. A thread that another thread of the
 * caller's process has let go or whose end it has taken meanwhile (`wait_done`)
 * is left.
 */
static void ptrace_detach(process_t *t, int sig)
{
    uint32_t list = tasklist_write_lock();
    uint32_t flags = signal_state_lock();
    uint32_t tracer = current_proc->tgid;
    int release;

    if (!ptrace_traces(tracer, t)) {
        signal_state_unlock(flags);
        tasklist_write_unlock(list);
        return;
    }
    if (t->ptrace & PT_STEP) {
        arch_ptrace_step(t, 0);
    }
    proc_set_tracer(t, 0);
    t->ptrace = 0;
    t->ptrace_opts = 0;
    t->stop_seen = 0;
    k_memset(t->debugreg, 0, sizeof(t->debugreg));
    proc_work_set(t, WORK_DEBUGREG);
    if (t->state == PROC_ZOMBIE) {
        release = t->pid != t->tgid;
        if (release) {
            t->state = PROC_UNUSED;
        }
        signal_state_unlock(flags);
        if (proc_ended(t) && t->parent_pid != tracer) {
            ptrace_parent_notify(t);
        }
        tasklist_write_unlock(list);
        if (release) {
            proc_release(t);
        }
        return;
    }
    if (t->ptrace_status != 0) {
        if (sig == PTRACE_KEEP) {
            sig = t->ptrace_reported ? 0 : (int)((t->ptrace_status >> 8) & 0xFF);
        }
        t->ptrace_signo = sig;
        t->ptrace_status = 0;
        sched_wake_stopped(t);
    }
    if (t->tg->stop && !t->exit_begun) {
        ptrace_signal_wake(t);
    }
    signal_state_unlock(flags);
    tasklist_write_unlock(list);
}

void ptrace_exit_release(process_t *t)
{
    ptrace_detach(t, 0);
}

/** The first tracee of the process `tgid`, with a reference, or NULL. */
static process_t *first_tracee(uint32_t tgid)
{
    process_t *t;
    uint32_t flags = tasklist_read_lock();

    for (t = proc_tracees(tgid); t; t = t->tracer_link.next) {
        if (ptrace_traces(tgid, t)) {
            proc_ref_get(t);
            break;
        }
    }
    tasklist_read_unlock(flags);
    return t;
}

/** A detach takes the tracee off the chain, so the first is each time the
 * next. */
void ptrace_tracer_gone(uint32_t tgid)
{
    process_t *t;
    struct k_siginfo info;

    k_memset(&info, 0, sizeof(info));
    info.code = SI_KERNEL;
    while ((t = first_tracee(tgid)) != NULL) {
        if (t->ptrace_opts & PTRACE_O_EXITKILL) {
            signal_post_thread(t, SIGKILL, &info);
        }
        ptrace_detach(t, PTRACE_KEEP);
        proc_ref_put(t);
    }
}

/** Resume the stopped thread `t` with the signal `sig`, stepping one
 * instruction with `step` and stopping at system calls with `syscalls`, and
 * clear PT_LISTEN. The signal state is locked and releasing the request's
 * hold makes the tracee runnable. 0, or -EIO for a signal past KSIG_MAX. */
static int ptrace_resume(process_t *t, unsigned long sig, int step, int syscalls)
{
    if (sig > KSIG_MAX) {
        return -EIO;
    }
    if (step) {
        arch_ptrace_step(t, 1);
        t->ptrace |= PT_STEP;
        proc_work_set(t, WORK_SIGNAL | WORK_TRACE);
    } else if (t->ptrace & PT_STEP) {
        arch_ptrace_step(t, 0);
        t->ptrace &= ~PT_STEP;
    }
    if (syscalls) {
        t->ptrace |= PT_SYSCALL;
        proc_work_set(t, WORK_SIGNAL | WORK_TRACE);
    } else {
        t->ptrace &= ~PT_SYSCALL;
    }
    t->ptrace &= ~PT_LISTEN;
    t->ptrace_signo = (int32_t)sig;
    t->ptrace_status = 0;
    return 0;
}

/**
 * PTRACE_LISTEN: keep the seized thread `t`, stopped in a group stop's
 * PTRACE_EVENT_STOP, in its stop, as a stopped process is kept, until the
 * group stop begins again or ends (`ptrace_group_change`), when it makes a
 * new PTRACE_EVENT_STOP; at once, when such a change came before the
 * request. Any other stop, or a thread not seized, is -EIO, as on Linux.
 * The signal state is locked.
 */
static int ptrace_listen(process_t *t)
{
    if (!(t->ptrace & PT_SEIZED) || (t->ptrace_status >> 16) != PTRACE_EVENT_STOP) {
        return -EIO;
    }
    if (t->ptrace & PT_INTERRUPT) {
        return ptrace_resume(t, 0, 0, (t->ptrace & PT_SYSCALL) != 0);
    }
    t->ptrace |= PT_LISTEN;
    return 0;
}

/**
 * Let the thread `t`, which a tracer has just attached to, out of the park
 * in which its process's stop keeps an untraced thread (`sig_park`): it goes
 * back through `deliver_signals`, where it makes the stop a ptrace stop,
 * reported as a group stop is, while its process stays stopped, as Linux's
 * attach makes a stopped task trap. A thread that is not parked is left.
 */
static void ptrace_unpark(process_t *t)
{
    sched_wake_stopped(t);
}

/**
 * Whether every live thread of the thread group `tg` holds CAP_SYS_PTRACE
 * or, when `covered` is not NULL, is permitted each capability that thread is
 * (`cred_caps_cover`). A process traces as a whole, since each of its threads
 * may make the tracer's requests, so it is as privileged as its least
 * privileged live thread; a leader that has ended keeps its record and its
 * credentials, and does not count. A group with no live thread is not
 * privileged. The caller holds the list lock.
 */
static int group_privileged_locked(const struct tgroup *tg, const process_t *covered)
{
    const process_t *t;
    int privileged = 0;

    tgroup_for_each(t, tg)
    {
        if (t->state != PROC_ZOMBIE && t->state != PROC_UNUSED) {
            privileged = proc_capable(t, CAP_SYS_PTRACE) ||
                         (covered && cred_caps_cover(proc_cred(t), proc_cred(covered), 0));
            if (!privileged) {
                break;
            }
        }
    }
    return privileged;
}

/** `group_privileged_locked` in a hold of the list lock of its own. */
static int group_privileged(const struct tgroup *tg, const process_t *covered)
{
    uint32_t flags = tasklist_read_lock();
    int privileged = group_privileged_locked(tg, covered);

    tasklist_read_unlock(flags);
    return privileged;
}

/** The marks are read in one hold of the list lock, which a detach and the
 * tracer's end change them under (`ptrace_detach`), so that no thread just let
 * go is taken for one whose tracer has no rights. */
int ptrace_tracer_unsafe(const process_t *t)
{
    uint32_t flags = tasklist_read_lock();
    int unsafe = (t->ptrace & (PT_TRACED | PT_PRIV)) == PT_TRACED;

    tasklist_read_unlock(flags);
    return unsafe;
}

/** Make the caller's process the tracer of `t`, which it may trace, with the
 * options `opts`, and with the PT_ flags `how`, PT_SEIZED and PT_PRIV: 0, or
 * -EPERM when `t` has ended or got a tracer meanwhile. */
static int ptrace_take(process_t *t, uint32_t how, uint32_t opts)
{
    uint32_t list = tasklist_write_lock();
    uint32_t flags = signal_state_lock();
    int rc = -EPERM;

    if (t->state != PROC_ZOMBIE && t->state != PROC_UNUSED && !(t->ptrace & PT_TRACED)) {
        proc_set_tracer(t, current_proc->tgid);
        t->ptrace_opts = opts;
        t->ptrace_exit_seen = 0;
        t->ptrace = PT_TRACED | how;
        proc_work_set(t, WORK_SIGNAL);
        rc = 0;
    }
    signal_state_unlock(flags);
    tasklist_write_unlock(list);
    return rc;
}

/**
 * PTRACE_ATTACH and PTRACE_SEIZE: make the caller's process `t`'s tracer. The
 * caller's process needs privilege (`group_privileged`), or the caller its real
 * user ID equal to each of `t`'s three user IDs and its real group ID to each
 * of `t`'s three group IDs, `t` dumpable and `t` permitted no capability the
 * caller's permitted set lacks (`proc_cred_covers`), as Linux's
 * `__ptrace_may_access` and `cap_ptrace_access_check` require when the caller
 * lacks CAP_SYS_PTRACE: a root thread that gave up its capabilities may not
 * trace one that has them. No caller may attach to a thread of its own
 * process, a thread with no address space, or a thread already traced or
 * ended. ATTACH sends the thread SIGSTOP; SEIZE takes the options in `opts` and
 * stops nothing.
 *
 * An exec sets the ids of its new image according to the privilege its thread's
 * tracer had here, which PT_PRIV keeps (`exec_ids` in syscall_proc.c), so the
 * attach waits for one in `t`'s process to end, as Linux's does
 * (`cred_guard_mutex`), and then judges what `t` runs. The thread is found
 * alive and untraced, and becomes the caller's, in one hold of the list lock
 * and the signal state's, since it may end meanwhile. 0, -EPERM, -EINVAL for an
 * option SEIZE does not have, or -EINTR for a signal in the wait, after which
 * the call starts again.
 */
static int ptrace_attach(process_t *t, int seize, unsigned long opts)
{
    struct mutex *guard = &t->tg->cred_guard_mutex;
    struct k_siginfo info;
    int privileged, rc;

    if (t->tg == current_proc->tg) {
        return -EPERM;
    }
    if (mutex_lock_interruptible(guard) != 0) {
        current_proc->restart_kind = RESTART_NOINTR;
        return -EINTR;
    }
    privileged = group_privileged(current_proc->tg, NULL);
    if (t->mm == NULL || (t->ptrace & PT_TRACED) ||
        (!privileged && (!proc_cred_covers(t, 0) || !proc_dumpable(t)))) {
        rc = -EPERM;
    } else if (seize && (opts & ~(unsigned long)PTRACE_O_MASK)) {
        rc = -EINVAL;
    } else {
        rc = ptrace_take(t, (seize ? PT_SEIZED : 0u) | (privileged ? PT_PRIV : 0u),
                         seize ? (uint32_t)opts : 0);
    }
    mutex_unlock(guard);
    if (rc != 0) {
        return rc;
    }
    if (!seize) {
        k_memset(&info, 0, sizeof(info));
        info.code = SI_USER;
        info.pid = pid_seen_by(t, current_proc->tgid);
        rcu_read_lock();
        info.uid = ns_uid_from_kernel(proc_userns(t), current_proc->cred->ruid);
        rcu_read_unlock();
        signal_post_thread(t, SIGSTOP, &info);
    }
    ptrace_unpark(t);
    return 0;
}

/**
 * PTRACE_TRACEME: make the caller's parent its tracer. A caller permitted a
 * capability that a live thread of its parent's process is not may make that
 * process its tracer only when the thread holds CAP_SYS_PTRACE
 * (`group_privileged`), as Linux's `cap_ptrace_traceme` does not let a parent
 * whose capabilities are fewer trace. The attach is privileged when the caller
 * is (PT_PRIV), whose credentials Linux's `ptrace_link` keeps. 0, or -EPERM for
 * that, for a caller already traced, or for a parent that has gone. A parent
 * whose last thread has begun to end may have let go of its tracees already
 * (`ptrace_tracer_gone`), and would never reap one more, so the caller is then
 * left untraced with the result 0, as Linux's ptrace_traceme leaves it for a
 * parent with PF_EXITING. The parent is judged and becomes the tracer in one
 * hold of the list lock, which its end waits for, and which an attach by
 * another process takes (`ptrace_take`), so that one of the two finds the
 * caller traced, as Linux tests `current->ptrace` under `tasklist_lock`.
 */
static int ptrace_traceme(void)
{
    process_t *self = current_proc;
    process_t *parent = get_process_ref(self->parent_pid);
    uint32_t list, flags;
    int rc = 0;

    if (parent == NULL || !group_privileged(parent->tg, self)) {
        proc_ref_put(parent);
        return -EPERM;
    }
    list = tasklist_write_lock();
    flags = signal_state_lock();
    if (self->ptrace & PT_TRACED) {
        rc = -EPERM;
    } else if (parent->tg->live != 0) {
        proc_set_tracer(self, parent->tgid);
        self->ptrace_opts = 0;
        self->ptrace_exit_seen = 0;
        self->ptrace = PT_TRACED | (proc_capable(self, CAP_SYS_PTRACE) ? PT_PRIV : 0u);
        proc_work_set(self, WORK_SIGNAL);
    }
    signal_state_unlock(flags);
    tasklist_write_unlock(list);
    proc_ref_put(parent);
    return rc;
}

/** Whether `t`, which the caller holds, is still its tracee under kernel
 * id `pid`, one that has ended and that no wait has taken among them. The list
 * and signal locks are held, in that order. */
static int ptrace_linked(const process_t *t, uint32_t pid)
{
    return t->pid == pid && t->state != PROC_UNUSED && (t->ptrace & PT_TRACED) &&
           t->tracer == current_proc->tgid;
}

/** `ptrace_linked` for a tracee that has not ended. */
static int ptrace_ours(const process_t *t, uint32_t pid)
{
    return ptrace_linked(t, pid) && t->state != PROC_ZOMBIE;
}

/** Take `t`'s stop for this request, like Linux 6.12's
 * ptrace_freeze_traced. The signal lock is held. A listening stop is
 * available only to INTERRUPT and KILL. Another request, a resume, or a
 * pending SIGKILL can prevent the hold. */
static int ptrace_freeze(process_t *t)
{
    if (t->ptrace_status == 0 || t->state != PROC_STOPPED ||
        (t->ptrace & (PT_FROZEN | PT_LISTEN)) || kill_pending(t)) {
        return 0;
    }
    t->ptrace |= PT_FROZEN;
    return 1;
}

/** End a request's hold on `t`. Make it runnable for a resume, a fatal
 * signal held pending, or a group change during PTRACE_LISTEN. */
static void ptrace_unfreeze(process_t *t)
{
    uint32_t flags = signal_state_lock();

    t->ptrace &= ~PT_FROZEN;
    if (t->ptrace_status == 0 || kill_pending(t)) {
        sched_wake_stopped(t);
    } else if ((t->ptrace & (PT_LISTEN | PT_INTERRUPT)) == (PT_LISTEN | PT_INTERRUPT)) {
        ptrace_restop(t);
    }
    signal_state_unlock(flags);
}

/**
 * PTRACE_PEEKTEXT and friends: read the `len` bytes at `addr` of the stopped
 * thread `t`'s memory into `word`, or with `write` write them there: a word
 * of the caller's ABI, 4 bytes for an i386 tracer on x86-64, forced as
 * Linux's ptrace_access_vm forces it (`paging_access`), which holds the
 * address space too (`proc_get_mm`). The frozen thread keeps it meanwhile: a
 * SIGKILL ends the thread only once the request lets its stop go.
 *
 * A caller without CAP_SYS_PTRACE (`proc_capable`) gets -EIO, as from
 * Linux's `ptrace_access_vm`, for an address space that is not dumpable:
 * one that an exec of an image the caller may not read or with ids the
 * caller lacks, a change of the thread's ids, or PR_SET_DUMPABLE made so
 * after the attach. 0, or -EIO; a page that was refused memory has the call
 * wait for reclaim and run again first, with the tracee's stop let go
 * (`call_refused_as`). A word stored in part is stored whole by the next run.
 */
static int32_t tracee_memory(process_t *t, uintptr_t addr, void *word, uint32_t len, int write)
{
    struct mm *mm = proc_get_mm(t);
    int32_t rc = -EIO;

    if (mm && (proc_capable(current_proc, CAP_SYS_PTRACE) || mm->dumpable)) {
        rc = paging_access(mm, addr, word, len,
                           PAGING_ACCESS_FORCE | (write ? PAGING_ACCESS_WRITE : 0));
    }
    mm_put(mm);
    return rc == -ENOMEM ? call_refused_as(-EIO) : rc;
}

/** PTRACE_GETSIGINFO and PTRACE_SETSIGINFO: the siginfo of the frozen stop
 * of `t`, as the 128-byte `siginfo_t` at `data`, in the tracer's
 * layout, the i386 one for an i386 tracer on x86-64 whatever the tracee
 * runs, as Linux's `compat_ptrace_request` has it, with its own si_signo:
 * the stop's, or the one PTRACE_SETSIGINFO gave, by whose layout it read
 * the rest, as Linux keeps last_siginfo whole. 0, -EFAULT, -EINVAL for
 * a stop that has no siginfo (`PT_NOINFO`), as Linux's ptrace_getsiginfo
 * and ptrace_setsiginfo refuse a stop without last_siginfo. PTRACE_SETSIGINFO
 * copies and reads its siginfo before it looks for one to replace, so that
 * a bad pointer is -EFAULT, and a code of a layout Linux does not know with
 * bytes past the kept union -E2BIG (`siginfo_from_caller`), at any stop,
 * as Linux's copy_siginfo_from_user runs before ptrace_setsiginfo; a
 * native siginfo of a known layout is read only as far as the kept union,
 * so its extension may lie on a page the tracer cannot read. */
static int siginfo_access(process_t *t, uintptr_t data, int set)
{
    uint8_t buf[SIGINFO_SIZE];
    struct k_siginfo info;
    int32_t signo;
    int32_t rc;

    if (!set) {
        if (t->ptrace & PT_NOINFO) {
            return -EINVAL;
        }
        siginfo_to_caller(buf, t->ptrace_info_signo, &t->ptrace_info);
        return copy_to_user((void __user *)data, buf, sizeof(buf)) == 0 ? 0 : -EFAULT;
    }
    rc = siginfo_from_caller(data, 0, &signo, &info);
    if (rc != 0) {
        return rc;
    }
    if (t->ptrace & PT_NOINFO) {
        return -EINVAL;
    }
    t->ptrace_info = info;
    t->ptrace_info_signo = signo;
    return 0;
}

/**
 * PTRACE_GETREGSET and PTRACE_SETREGSET: the register set `type` of frozen
 * thread `t`, to or from the buffer the `struct iovec` at `data` names,
 * as Linux's `ptrace_regset` moves it: the iovec in the tracer's layout,
 * two 32-bit words from an i386 tracer on x86-64, and the set in the
 * layout of the tracee's code, which on x86-64 is i386's while it runs
 * 32-bit code (`arch_regset_size`). The length must be a multiple of the
 * set's unit; it is cut to the set's size, and the iovec's length becomes
 * the bytes moved. The set goes through the heap, since an XSAVE image is
 * larger than a frame of the kernel's stack should be. 0, or -EFAULT,
 * -EINVAL, -ENOMEM, or the architecture's error.
 */
static long regset_access(process_t *t, unsigned long type, uintptr_t data, int set)
{
    struct kernel_iovec iov;
    uint32_t unit = 1;
    uint32_t len;
    uint8_t *buf;
    long size;
    long rc = 0;
    int compat = in_compat_syscall();
    uint32_t iov32[2];

    if (compat) {
        if (copy_from_user(iov32, (const void __user *)data, sizeof(iov32)) != 0) {
            return -EFAULT;
        }
        iov.iov_base = iov32[0];
        iov.iov_len = iov32[1];
    } else if (copy_from_user(&iov, (const void __user *)data, sizeof(iov)) != 0) {
        return -EFAULT;
    }
    size = arch_regset_size(t, type, &unit);
    if (size < 0) {
        return size;
    }
    if (iov.iov_len % unit != 0) {
        return -EINVAL;
    }
    len = iov.iov_len < (unsigned long)size ? (uint32_t)iov.iov_len : (uint32_t)size;
    buf = kmalloc((size_t)size);
    if (!buf) {
        return -ENOMEM;
    }
    if (!set) {
        arch_regset_get(t, type, buf);
        if (copy_to_user((void __user *)iov.iov_base, buf, len) != 0) {
            rc = -EFAULT;
        }
    } else if (copy_from_user(buf, (const void __user *)iov.iov_base, len) != 0) {
        rc = -EFAULT;
    } else {
        rc = arch_regset_set(t, type, buf, len);
    }
    kfree(buf);
    iov.iov_len = len;
    iov32[1] = len;
    if (rc == 0 && compat &&
        copy_to_user((void __user *)(data + sizeof(iov32[0])), &iov32[1], sizeof(iov32[1])) != 0) {
        rc = -EFAULT;
    } else if (rc == 0 && !compat &&
               copy_to_user((void __user *)(data + sizeof(iov.iov_base)), &iov.iov_len,
                            sizeof(iov.iov_len)) != 0) {
        rc = -EFAULT;
    }
    return rc;
}

/* What PTRACE_GET_SYSCALL_INFO reports, Linux's `struct
 * ptrace_syscall_info`, 88 bytes with its padding: the kind of stop, the
 * architecture, the instruction and stack pointers, then by the kind the
 * call's number and arguments, its result, or both and the data of the
 * seccomp filter's SECCOMP_RET_TRACE. */
struct syscall_info {
    uint8_t op;
    uint8_t pad[3];
    uint32_t arch;
    uint64_t instruction_pointer;
    uint64_t stack_pointer;
    uint64_t nr;      /* entry.nr, seccomp.nr; exit.rval at the same place */
    uint64_t args[6]; /* entry.args, seccomp.args; exit.is_error in args[0] */
    uint32_t ret_data;
    uint32_t pad2;
};

#define PTRACE_SYSCALL_INFO_NONE    0
#define PTRACE_SYSCALL_INFO_ENTRY   1
#define PTRACE_SYSCALL_INFO_EXIT    2
#define PTRACE_SYSCALL_INFO_SECCOMP 3

/* The sizes Linux returns for each kind: up to the union, through the
 * arguments, through `is_error`, through `ret_data`. */
#define SYSCALL_INFO_NONE_SIZE    24u
#define SYSCALL_INFO_ENTRY_SIZE   80u
#define SYSCALL_INFO_EXIT_SIZE    33u
#define SYSCALL_INFO_SECCOMP_SIZE 84u

/**
 * PTRACE_GET_SYSCALL_INFO: describe the stop of `t` into the `size` bytes
 * at the caller's `data`, as Linux's `ptrace_get_syscall_info`. The kind
 * comes from the stop: a system call stop reported as SIGTRAP | 0x80, that
 * is with PTRACE_O_TRACESYSGOOD, at the entry or the exit by its event
 * message, or a PTRACE_EVENT_SECCOMP stop; any other stop is
 * PTRACE_SYSCALL_INFO_NONE. The architecture is the call's, i386's for one
 * by `int $0x80` on x86-64 (SC_AUDIT_ARCH). An exit's result is an error
 * when it is -4095 to -1, taken in 32 bits for an i386 call, and is
 * otherwise the result register as it is. Returns the
 * size of the whole description, of which at most `size` bytes are
 * written, or -EFAULT.
 */
static long syscall_info(const process_t *t, uintptr_t size, uintptr_t data)
{
    const isr_params_t *tf = proc_user_frame(t);
    struct syscall_info info;
    uint32_t code = (t->ptrace_status >> 8) & 0xFFFFu, actual = SYSCALL_INFO_NONE_SIZE;
    long rval;

    k_memset(&info, 0, sizeof(info));
    info.op = PTRACE_SYSCALL_INFO_NONE;
    info.arch = SC_AUDIT_ARCH(tf);
    info.instruction_pointer = FRAME_PC(tf);
    info.stack_pointer = FRAME_SP(tf);
    if (code == ((uint32_t)SIGTRAP | 0x80u) && t->ptrace_msg == PTRACE_EVENTMSG_SYSCALL_EXIT) {
        info.op = PTRACE_SYSCALL_INFO_EXIT;
        rval = (long)SC_RET(tf);
        if (SC_COMPAT(tf)) {
            rval = (long)(int32_t)rval;
        }
        info.args[0] = rval < 0 && rval >= -4095;
        info.nr = info.args[0] ? (uint64_t)rval : (uint64_t)SC_RET(tf);
        actual = SYSCALL_INFO_EXIT_SIZE;
    } else if ((code == ((uint32_t)SIGTRAP | 0x80u) &&
                t->ptrace_msg == PTRACE_EVENTMSG_SYSCALL_ENTRY) ||
               code == ((uint32_t)SIGTRAP | ((uint32_t)PTRACE_EVENT_SECCOMP << 8))) {
        info.op = code == ((uint32_t)SIGTRAP | 0x80u) ? PTRACE_SYSCALL_INFO_ENTRY
                                                      : PTRACE_SYSCALL_INFO_SECCOMP;
        info.nr = (uint64_t)(int64_t)t->orig_nr;
        info.args[0] = SC_ARG(tf, 0);
        info.args[1] = SC_ARG(tf, 1);
        info.args[2] = SC_ARG(tf, 2);
        info.args[3] = SC_ARG(tf, 3);
        info.args[4] = SC_ARG(tf, 4);
        info.args[5] = SC_ARG(tf, 5);
        actual = SYSCALL_INFO_ENTRY_SIZE;
        if (info.op == PTRACE_SYSCALL_INFO_SECCOMP) {
            info.ret_data = t->ptrace_msg;
            actual = SYSCALL_INFO_SECCOMP_SIZE;
        }
    }
    if (size > actual) {
        size = actual;
    }
    if (copy_to_user((void __user *)data, &info, size) != 0) {
        return -EFAULT;
    }
    return (long)actual;
}

/**
 * Serve `request` with the stop of `t` held. The tracee stays off CPU
 * across copies and faults. A word of memory or of the event message is the
 * tracer's, 4 bytes for an i386 tracer on x86-64, whose word moves the low
 * half of `data`, as Linux's `compat_ptrace_request` moves it.
 */
static long ptrace_stopped(process_t *t, long request, uintptr_t addr, unsigned long data)
{
    unsigned long word = 0;
    uint32_t wlen = (uint32_t)sizeof(word);
    uint32_t flags;
    int32_t rc;

    if (in_compat_syscall()) {
        wlen = 4u;
    }
    switch (request) {
    case PTRACE_PEEKTEXT:
    case PTRACE_PEEKDATA:
        rc = tracee_memory(t, addr, &word, wlen, 0);
        if (rc == 0 && copy_to_user((void __user *)data, &word, wlen) != 0) {
            rc = -EFAULT;
        }
        return rc;
    case PTRACE_POKETEXT:
    case PTRACE_POKEDATA:
        return tracee_memory(t, addr, &data, wlen, 1);
    case PTRACE_CONT:
    case PTRACE_SYSCALL:
    case PTRACE_SINGLESTEP:
    case PTRACE_LISTEN:
        flags = signal_state_lock();
        rc = request == PTRACE_LISTEN
                 ? ptrace_listen(t)
                 : ptrace_resume(t, data, request == PTRACE_SINGLESTEP, request == PTRACE_SYSCALL);
        signal_state_unlock(flags);
        return rc;
    case PTRACE_SETOPTIONS:
        if (data & ~(unsigned long)PTRACE_O_MASK) {
            return -EINVAL;
        }
        flags = signal_state_lock();
        t->ptrace_opts = (uint32_t)data;
        signal_state_unlock(flags);
        return 0;
    case PTRACE_GETEVENTMSG:
        word = t->ptrace_msg;
        return copy_to_user((void __user *)data, &word, wlen) == 0 ? 0 : -EFAULT;
    case PTRACE_GETSIGINFO:
    case PTRACE_SETSIGINFO:
        return siginfo_access(t, data, request == PTRACE_SETSIGINFO);
    case PTRACE_GETREGSET:
    case PTRACE_SETREGSET:
        return regset_access(t, addr, data, request == PTRACE_SETREGSET);
    case PTRACE_GET_SYSCALL_INFO:
        return syscall_info(t, addr, data);
    default:
        return arch_ptrace(t, request, addr, data);
    }
}

/** Serve an infrequent tracing-link request or KILL for the thread `t`, NULL
 * for none, which the caller holds. */
static long ptrace_link(process_t *t, long request, unsigned long data)
{
    struct k_siginfo info;
    uint32_t flags;

    if (!t || t->state == PROC_UNUSED || t->state == PROC_ZOMBIE) {
        return -ESRCH;
    }
    if (request == PTRACE_ATTACH || request == PTRACE_SEIZE) {
        return ptrace_attach(t, request == PTRACE_SEIZE, data);
    }
    flags = signal_state_lock();
    if (!ptrace_ours(t, t->pid) || (request == PTRACE_DETACH && !ptrace_freeze(t))) {
        signal_state_unlock(flags);
        return -ESRCH;
    }
    signal_state_unlock(flags);
    if (request == PTRACE_KILL) {
        k_memset(&info, 0, sizeof(info));
        info.code = SI_KERNEL;
        signal_post_thread(t, SIGKILL, &info);
        return 0;
    }
    if (data > KSIG_MAX) {
        ptrace_unfreeze(t);
        return -EIO;
    }
    ptrace_detach(t, (int)data);
    return 0;
}

/** `ptrace_link` for the thread `pid` in the caller's PID namespace, and
 * PTRACE_TRACEME. */
static long ptrace_link_request(long request, uint32_t pid, unsigned long data)
{
    process_t *t;
    long rc;

    if (request == PTRACE_TRACEME) {
        return ptrace_traceme();
    }
    t = proc_named_ref(pid);
    rc = ptrace_link(t, request, data);
    proc_ref_put(t);
    return rc;
}

/** Find the caller's `pid` and hold its record, returning its kernel id
 * in `kid`. The first PID namespace can use the RCU index directly. A
 * nested namespace translates process IDs under the list lock. */
static process_t *ptrace_lookup(uint32_t pid, uint32_t *kid)
{
    process_t *t;
    uint32_t flags;

    if (pid == 0) {
        return NULL;
    }
    if (proc_pidns(current_proc) == &init_pidns) {
        *kid = pid;
        return get_process_ref(pid);
    }
    flags = tasklist_read_lock();
    proc_for_each(t)
    {
        if (t->state != PROC_UNUSED && pid_seen_by(current_proc, t->pid) == pid) {
            *kid = t->pid;
            proc_ref_get(t);
            break;
        }
    }
    tasklist_read_unlock(flags);
    return t;
}

/** Request a seized tracee's next stop, with its signal state locked: 0, also
 * for one that has ended, which makes none, or -EIO for one not seized. */
static long ptrace_interrupt(process_t *t)
{
    if (!(t->ptrace & PT_SEIZED)) {
        return -EIO;
    }
    if (t->state == PROC_ZOMBIE) {
        return 0;
    }
    if (t->ptrace_status == 0) {
        t->ptrace |= PT_INTERRUPT;
        ptrace_signal_wake(t);
    } else if (t->ptrace & PT_LISTEN) {
        ptrace_restop(t);
    }
    return 0;
}

/** Serve a ptrace request with the same arguments in both ABIs. */
static long ptrace_request(long request, uint32_t pid, uintptr_t addr, unsigned long data)
{
    process_t *t;
    uint32_t kid, list_flags, sig_flags;
    long rc = -ESRCH;
    int frozen = 0;

    if (!current_proc) {
        return -ESRCH;
    }
    if (request == PTRACE_TRACEME || request == PTRACE_ATTACH || request == PTRACE_SEIZE ||
        request == PTRACE_DETACH || request == PTRACE_KILL) {
        return ptrace_link_request(request, pid, data);
    }
    t = ptrace_lookup(pid, &kid);
    if (!t) {
        return -ESRCH;
    }
    list_flags = tasklist_read_lock();
    sig_flags = signal_state_lock();
    if (request == PTRACE_INTERRUPT) {
        rc = ptrace_linked(t, kid) ? ptrace_interrupt(t) : -ESRCH;
    } else {
        frozen = ptrace_ours(t, kid) && ptrace_freeze(t);
    }
    signal_state_unlock(sig_flags);
    tasklist_read_unlock(list_flags);
    if (frozen) {
        sched_wait_off_cpu(t);
        rc = ptrace_stopped(t, request, addr, data);
        ptrace_unfreeze(t);
    }
    proc_ref_put(t);
    return rc;
}

long sys_ptrace(isr_params_t *params)
{
    return ptrace_request((long)SC_ARG(params, 0), (uint32_t)SC_ARG(params, 1), SC_ARG(params, 2),
                          SC_ARG(params, 3));
}
