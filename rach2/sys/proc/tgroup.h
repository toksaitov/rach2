/* The thread group: what the threads of one process share. */
#ifndef _TGROUP_H_
#define _TGROUP_H_

#include "../lib/spinlock.h"
#include "../lib/kint.h"
#include "../lib/ksignal.h"
#include "mutex.h"
#include "process.h"
#include "wait_queue.h"

/*
 * A thread group: the threads of one process, and what they share beside
 * the address space. Each thread is a process record of its own, with its
 * own id, registers, TLS base, blocked mask and pending signals; the group
 * has the dispositions, the signals sent to the process as a whole, and the
 * process's end.
 *
 * fork makes a new group; clone with CLONE_THREAD adds the new thread to the
 * caller's. The thread whose id is the process id, `leader`, keeps its
 * record until the whole group has ended, so the parent reaps the process
 * once, when the last thread is gone (`proc_ended`); every other thread
 * frees its own record at its end, but for a traced one, which its tracer's
 * wait frees. `refs` counts the records that point at the group, and the
 * pidfds and CPU clocks that name it.
 */
struct ktimer;
struct pidfd;

/* Signals sent to several processes while one fork builds a child. The
 * record lives on the calling thread's stack, linked under interrupts off
 * until the child starts or the fork fails, as Linux's multiprocess list. */
struct fork_pending {
    struct fork_pending *next;
    uint64_t pending; /* bit signo-1, with no siginfo, as Linux keeps it */
};

struct tgroup {
    /* Changed by atomic operations alone (`tgroup_get`, `tgroup_put`). */
    volatile unsigned int refs;
    /* Threads that have not ended; changed under the signal state's lock. */
    uint32_t live;
    struct process *leader; /* its id is the process id */
    /* Every published record of the process, oldest first, by `group_link`,
     * as Linux's `thread_head`. A record joins and leaves it under the list
     * lock and the signal state's lock, so a walk holds either, or runs
     * under RCU (`tgroup_for_each`). */
    struct process *threads;
    /* Unique for the boot, from 1: names the lifetime of the process id, so
     * that a process group given that id later is not taken for this
     * process's (`pgrp_serial` in process.h). */
    uint64_t serial;
    /* The dispositions, by signal number, index 0 unused. */
    struct k_sigaction action[KSIG_MAX + 1];
    uint64_t pending;      /* signals sent to the process, which any thread takes */
    struct ktimer *timers; /* timer_create's, in the order of their ids */
    /* Deleted POSIX timers whose expirations wait for another sender's
     * signal of their number to be taken, which posts them (`ptimer_rearm`),
     * or discarded (`ptimer_discard`, `ptimer_thread_exit`); an exec and the
     * end of the process free them all (`ptimer_delete_all`). */
    struct ktimer *timers_gone;
    /* The siginfo of each signal pending in `pending`, signal N's at N - 1. */
    struct k_siginfo info[KSIG_MAX];
    uint32_t stop;             /* the signal of a stop in effect, 0 for none */
    uint32_t exiting;          /* exit_group or a fatal signal ends every thread */
    uint32_t core_dumping;     /* its core is being written; the others park */
    int32_t exit_code;         /* the wait status the process ends with then */
    struct process *exec_task; /* the thread whose execve ends the others */
    /* Held by an exec from its look at what the new image's rights depend
     * on, the thread's tracer and its no_new_privs, until it commits or
     * fails, by an attach to a thread of the process, and by a thread that
     * gives all the others its filter, as Linux's signal->cred_guard_mutex:
     * neither comes between the choice of the rights and the image. It comes
     * before `exec_update_lock`, and every wait for it ends at a SIGKILL,
     * which the exec that holds it sends the other threads. */
    struct mutex cred_guard_mutex;
    /* Held to write while an exec gives the process its new credentials and
     * its new address space, and to read by a thread of another process
     * from its look at the credentials until it has what they allow, the
     * address space or an open file, as Linux's signal->exec_update_lock:
     * rights judged on the old program never reach into the new one. No
     * reader waits for a user's memory with it. It comes before the
     * record's lock and a descriptor table's (`proc_exec_read_lock`). */
    struct rwsem exec_update_lock;
    /* An init, which a signal left at its default does not end, as Linux's
     * SIGNAL_UNKILLABLE: the system's real init and the first process of a
     * PID namespace below the first. A forced signal at its default clears
     * it when the thread it is forced on is not traced (`signal_force`), as
     * Linux 6.12.115's force_sig_info_to_task does (kernel/signal.c:
     * 1348-1354). */
    uint32_t unkillable;
    /* The process's SEM_UNDO adjustments, one record for each set
     * (`sem_undo_of`), which its end applies (`sysv_exit`), and the lock its
     * threads take to look one up or enter it; a fork starts with none. */
    struct spinlock sem_undo_lock;
    struct sem_undo *sem_undo;
    /* A successful exec since this group was made; fork starts at 0. */
    uint16_t execed;
    /* clone with exit signal zero is reaped with __WCLONE, without SIGCHLD. */
    uint16_t no_child_signal;
    /* Exec generation of this group and of its real parent at clone. */
    uint32_t exec_generation;
    uint32_t parent_exec_generation;
    /* The OOM score adjustment /proc/<pid>/oom_score_adj reads and writes,
     * -1000 to 1000, which the choice of the process to end for its memory
     * weighs (pressure.c), and the least value a caller without privilege may
     * write there, which a privileged caller's write sets to what it wrote,
     * as Linux keeps `oom_score_adj_min`. Both start at 0, a fork passes them
     * on and an exec keeps them. */
    int16_t oom_score_adj;
    int16_t oom_score_adj_min;
    /* The user and system CPU time, in ticks, of the threads that ended. */
    uint64_t utime;
    uint64_t stime;
    wait_queue_t chld; /* threads waiting for a child to change state */
    wait_queue_t gone; /* an execve or a core waiting on the other threads */
    /* The signalfd readers and pollers of every thread, woken by each signal
     * sent to the process or to one of its threads, as Linux's
     * sighand->signalfd_wqh (`sig_notify_fd`). */
    wait_queue_t sigfd;
    /* The CPU time of the children the process has reaped, each with the
     * children it reaped, which a reap adds (`proc_children_add`) and wait4,
     * times and getrusage report (`proc_children_usage`), under `timer_lock`
     * with the other totals of the children. The group keeps it, not the
     * leader, since a traced thread's record, whose end a tracer's wait
     * reports, may outlive the leader's. */
    uint64_t cutime;
    uint64_t cstime;
    /* The page faults of the threads that ended, minor and major, and of the
     * children the process has reaped, each with the children it reaped, as
     * `utime` and `cutime` keep the CPU time (`proc_faults`). */
    unsigned long min_flt;
    unsigned long maj_flt;
    unsigned long cmin_flt;
    unsigned long cmaj_flt;
    /* Context switches of ended threads, and of reaped children with their
     * children, as the page-fault totals above. Native unsigned longs. */
    unsigned long nvcsw;
    unsigned long nivcsw;
    unsigned long cnvcsw;
    unsigned long cnivcsw;
    /* The most memory, in kilobytes, an address space of the process that
     * has ended had in use, at an exec or at the end of the process
     * (`mm_resident_peak`), and the most any reaped child reports, which
     * getrusage and wait4 give as `ru_maxrss`. */
    unsigned long maxrss_kb;
    unsigned long cmaxrss_kb;
    /* The interval timers of the process's processor time, setitimer's
     * ITIMER_VIRTUAL and ITIMER_PROF, at 0 and 1: the nanoseconds left before
     * SIGVTALRM, counted in user mode, or SIGPROF, counted in both modes, 0
     * when disarmed, and the nanoseconds to arm the timer with again, 0 for a
     * single signal, kept while disarmed, as Linux's `struct cpu_itimer` keeps
     * them; setitimer adds a tick to a first value, as Linux's set_cpu_itimer
     * does. Each tick charged takes TICK_NS off. A fork starts with both
     * disarmed and an exec keeps them, as on Linux. The tick handler of each
     * processor counts them down under `cpu_lock`, which setitimer and
     * getitimer take too. */
    uint64_t cpu_left[2];
    uint64_t cpu_interval[2];
    struct spinlock cpu_lock;
    /* Whether the process is a child subreaper, which prctl's
     * PR_SET_CHILD_SUBREAPER sets: the orphans of its descendants come to it
     * rather than to init (`reparent_children`). A fork starts at 0 and an
     * exec keeps it, as on Linux. */
    uint16_t child_subreaper;
    /* The process has left its session's controlling terminal by TIOCNOTTY
     * without leading the session, as Linux's no_tty clears signal->tty:
     * the terminal is not its controlling terminal (`tty_is_ctty`), though
     * the session keeps it. A fork passes it on, an exec keeps it and
     * setsid clears it, as on Linux. */
    uint16_t tty_detached;
    /* The foreground group of the terminal that a hangup took from the
     * session the process leads, by the serial of its id's lifetime and the
     * id, 0 for none, for `tty_hung_leader_ends`: Linux's
     * signal->tty_old_pgrp. A fork does not pass it on, and a terminal the
     * leader takes next clears it. Under `tty_mutex`. */
    uint64_t tty_old_serial;
    int tty_old_pgid;
    /* The pidfds of the process and of its threads, each open one, linked
     * through their `next` under `pidfd_lock`, which comes after the list
     * lock and before a wait queue's: an end or a reap wakes the pollers of
     * those whose id's lifetime it changed (`pidfd_notify`). */
    struct spinlock pidfd_lock;
    struct pidfd *pidfds;
    struct fork_pending *forks; /* children being built by threads of this group */
    /* The session's scheduling group, which setsid makes and a fork passes
     * on, or NULL for the root group, as Linux's signal->autogroup
     * (autogroup.h). The group keeps a reference for each group naming it. */
    struct autogroup *autogroup;
};

/** A new group with `leader` as its one thread; NULL when the heap has no
 * room. */
struct tgroup *tgroup_new(struct process *leader);

/** Keep the process of `t`, whose record the caller holds, from changing its
 * credentials and its address space by an exec until
 * `proc_exec_read_unlock`: 0, or -EINTR when a SIGKILL ends the wait, as
 * Linux's `down_read_killable` of exec_update_lock. May sleep. */
int proc_exec_read_lock(const struct process *t);

/** End what `proc_exec_read_lock` of `t` began. */
void proc_exec_read_unlock(const struct process *t);

/** Whether the process that `leader` leads has ended whole: the leader is a
 * zombie and every other thread's record has gone, as Linux asks for
 * EXIT_ZOMBIE and thread_group_empty. A traced thread that ended keeps its
 * process from this until its tracer's wait has reported it. The caller
 * holds the list lock or the signal state's, or is in a read section of
 * RCU. */
static __inline__ int proc_ended(const struct process *leader)
{
    const struct tgroup *tg = leader->tg;

    return leader->state == PROC_ZOMBIE && tg->leader == leader && tg->threads == leader &&
           leader->group_link.next == NULL;
}

/** Take one more reference to `tg`, which the caller keeps already. Any
 * context. */
void tgroup_get(struct tgroup *tg);

/** Drop a reference to `tg`; the last one frees it. A NULL `tg` is
 * ignored. Process context, with no spinlock held. */
void tgroup_put(struct tgroup *tg);

#endif /* _TGROUP_H_ */
