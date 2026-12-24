/* exit.c: the end of a thread, and of a process with its last thread. */
#include "process.h"
#include "pidfd.h"
#include "ptrace.h"
#include "sched.h"
#include "autogroup.h"
#include "proc_hooks.h"
#include "smp.h"
#include "tgroup.h"
#include "../fs/vfs.h"
#include "../mm/mm.h"
#include "../mm/paging.h"
#include "../io/timerfd.h"
#include "../ipc/sysv.h"
#include "../lib/kirq.h"
#include "../lib/rcu.h"
#include "../syscall.h"
#include "../../kernel.h"
#include "ns.h"

/** Tell the parent of the process `leader` leads, whose last thread has
 * ended, of the end: a SIGCHLD, unless it asked for none, and a wake of its
 * wait and of itself. The parent stays while the read section lasts. */
static void exit_tell_parent(process_t *leader)
{
    process_t *parent;
    struct k_siginfo info;

    rcu_read_lock();
    parent = get_process(leader->parent_pid);
    if (parent) {
        proc_child_info(leader, parent, &info);
        if (proc_child_signal(leader, parent)) {
            signal_post_info(parent, SIGCHLD, &info);
        }
        wq_wake_all(&parent->tg->chld);
        if (parent->state == PROC_BLOCKED) {
            int kick = sched_wake_blocked(parent);

            if (kick >= 0) {
                smp_kick(kick);
            }
        }
    }
    rcu_read_unlock();
}

/** Tell whoever waits for the end of the process `leader` leads, which has
 * ended whole (`proc_ended`): the tracer first when a process other than the
 * parent traces the leader, whose wait reports the end and then lets the
 * parent know (`ptrace_exit_release`), and otherwise the parent; and the
 * pollers of its pidfds, as Linux's do_notify_parent calls do_notify_pidfd.
 * The caller holds the list lock. */
static void exit_tell_end(process_t *leader)
{
    if ((leader->ptrace & PT_TRACED) && leader->tracer != leader->parent_pid) {
        ptrace_exit_notify(leader);
    } else {
        exit_tell_parent(leader);
    }
    pidfd_notify(leader);
}

/** The part of `proc_release` under the list lock: `p` leaves the list with
 * its id, its counts left to the process first, a leader's too, since a reader
 * of the process's CPU clock may hold it past its reaping, as Linux's
 * __exit_signal adds every thread's; and when it was the last thread beside a
 * leader that ended before it, the process has now ended whole and its end is
 * told. */
static void release_unlist(process_t *p)
{
    process_t *leader = p->tg->leader;

    proc_thread_fold(p);
    proc_unlist(p);
    if (p != leader && proc_ended(leader)) {
        exit_tell_end(leader);
    }
}

void proc_release(process_t *p)
{
    uint32_t flags = tasklist_write_lock();

    release_unlist(p);
    tasklist_write_unlock(flags);
    proc_free_parts(p);
}

/**
 * Publish the end of the current thread `self` and tell whom it concerns, in
 * one hold of the list lock, as Linux 6.12.115's exit_notify does
 * (kernel/exit.c:726-776): the tracer of a traced thread; for a leader whose
 * other threads have all gone, whoever waits for the process
 * (`exit_tell_end`); for a leader whose threads have not, nobody yet, since
 * the last of them to go tells of it (`release_unlist`). A thread that does
 * not lead its process and is not traced is no zombie: no wait reports it,
 * so it takes itself off the list and frees its record, as exit_notify gives
 * such a thread to release_task. An execve or a core that waits for the
 * other threads is woken once the thread's state says that it has ended.
 *
 * The record can be reaped from the moment it is a zombie, while the thread
 * still runs on its stack, so the processor takes a reference to it before,
 * which the thread's last switch drops (`proc_task_dead`). Linux gives each
 * task that reference at its fork (kernel/fork.c, dup_task_struct).
 */
static void exit_notify(process_t *self)
{
    struct tgroup *tg = self->tg;
    uint32_t flags;
    int release = 0;

    proc_ref_get(self);
    flags = tasklist_write_lock();
    ptimer_thread_exit(self);
    if (proc_ended(self)) {
        exit_tell_end(self);
    } else if (self->ptrace & PT_TRACED) {
        ptrace_exit_notify(self);
        pidfd_notify(self);
    } else if (self == tg->leader) {
        pidfd_notify(self);
    } else {
        release_unlist(self);
        release = 1;
    }
    wq_wake_all(&tg->gone);
    tasklist_write_unlock(flags);
    if (release) {
        proc_free_parts(self);
    }
}

/** Take the current thread off the count of its process `tg` and return
 * whether it was the last. */
static int exit_uncount(struct tgroup *tg)
{
    uint32_t flags = signal_state_lock();
    int last = --tg->live == 0;

    signal_state_unlock(flags);
    return last;
}

/** Let go of the big lock whatever the depth, for a thread that returns to
 * none of the callers that took it. */
static void exit_drop_bkl(void)
{
    uint32_t flags = kirq_save();

    (void)bkl_drop();
    kirq_restore(flags);
}

/**
 * A close or a working-directory release can wait for a mount lock, and a
 * wait returns with the process RUNNING, so a ZOMBIE published before those
 * calls would show waitpid a cleanup not yet done, and be lost when the
 * wait returned. The releases that may sleep therefore come first.
 * `in_syscall` is set before them, so an interrupt only asks for a switch
 * (`sched_preempt`), also on the exception and signal-delivery paths, which
 * run outside a system call.
 *
 * The thread goes through its end without the big lock, as Linux's do_exit goes
 * through it without a lock of the whole kernel, and each part takes what it
 * needs. The big lock is taken by a part alone, and only where there is
 * something it guards: a file or an object whose release needs it (`fd_end`,
 * `vfs_dirs_put`), datagrams on the loopback backlog, and a session's terminals
 * (`proc_session_end`).
 *
 * The thread's own part comes first: its robust futexes and the word
 * CLONE_CHILD_CLEARTID names, which are in its address space; then the
 * address space, whose last user frees the memory and lets go of the
 * program's file, as Linux's exit_mm does before the zombie can be reaped,
 * and the processor goes on in the kernel's directory; then its descriptor
 * table and directories, and a parent waiting in vfork. A descriptor table
 * another process shares keeps its record locks, which it owns (`lock.h`),
 * and the release of a table by its last sharer drops them.
 *
 * What closing the descriptors put on the loopback backlog, a FIN or a reset,
 * is delivered before a waiter is told of the end, since this thread
 * reaches no system call's exit: on Linux the close by exit_files in
 * do_exit (kernel/exit.c:949 in 6.12.115) runs the softirq on its
 * local_bh_enable, before exit_notify tells the parent (966), so a parent
 * whose wait has returned finds the socket's end in the peer.
 *
 * The last thread of an init that ran under the debug shell ends every other
 * user process first (`proc_end_others`), while it can still sleep: it is
 * known to be the last only from here on, whichever way each thread ended.
 *
 * The rest follows do_exit's order. The last thread deletes the process's
 * POSIX timers, applies its semaphore adjustments and gives up its session's
 * terminals (`proc_session_end`), as disassociate_ctty comes after exit_fs.
 * Each thread lets go of its namespaces (`ns_exit`), leaves its session's
 * scheduling group for the root group, the last letting the group go
 * (`autogroup_exit`), and tells the parts that follow processes in groups
 * (`proc_hook_exit`), as do_exit calls exit_task_namespaces,
 * sched_autogroup_exit_task and cgroup_exit. The last then detaches the
 * process's tracees, ends the rest of a PID namespace whose init it is, gives
 * the children to init, and gives the process its status, the group's when
 * exit_group or a fatal signal ended it and the leader's own otherwise.
 * Which thread is the last is settled once, where it leaves the count, since
 * the releases after that may sleep and another may leave it meanwhile.
 *
 * Each thread keeps the group's status once a group exit has begun, as
 * Linux 6.12.115's wait_task_zombie selects it (kernel/exit.c:1241-1242),
 * even if a signal began the group exit while this cleanup slept.
 */
int proc_exit_cleanup(int32_t status)
{
    process_t *self = current_proc;
    struct tgroup *tg = self->tg;
    process_t *leader = tg->leader;
    uint32_t flags;
    int last;

    self->in_syscall = 1;
    exit_drop_bkl();
    proc_thread_gone(self);
    mm_drop(self);
    proc_files_put(self);
    flags = kirq_save();
    if (self->work & WORK_LOOP) {
        syscall_loop_drain();
    }
    kirq_restore(flags);
    vfs_call_end();
    proc_fs_put(self);
    proc_vfork_release(self);
    self->exit_code = tg->exiting ? tg->exit_code : status;
    last = exit_uncount(tg);
    if (last && debug_shell_is_home && self->tgid == init_pid) {
        proc_end_others();
    }
    if (last) {
        ptimer_delete_all(tg);
        sysv_exit(tg);
        proc_session_end();
    }
    ns_exit(self);
    autogroup_exit(self);
    proc_hook_exit(self);
    if (last) {
        ptrace_tracer_gone(self->tgid);
        ns_reaper_gone(leader);
        reparent_children(self->tgid);
        if (tg->exiting) {
            leader->exit_code = tg->exit_code;
        }
    }
    exit_notify(self);
    return last;
}
