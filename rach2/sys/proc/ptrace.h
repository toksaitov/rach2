#ifndef _PTRACE_H_
#define _PTRACE_H_

#include "../lib/kint.h"
#include "../lib/ksignal.h"
#include "../irq.h"
#include "process.h"

/*
 * ptrace(2): one process, the tracer, stops, reads, changes and resumes the
 * threads of another, its tracees, as GDB and strace do. See
 * ptrace.Readme.md.
 */

/* The PT_ flags of a thread's `ptrace`. */
#define PT_TRACED    0x01u  /* a tracer has it */
#define PT_SEIZED    0x02u  /* the tracer attached with PTRACE_SEIZE */
#define PT_SYSCALL   0x04u  /* it stops at each system call's entry and exit */
#define PT_STEP      0x08u  /* the kernel set TF for PTRACE_SINGLESTEP */
#define PT_INTERRUPT 0x10u  /* PTRACE_INTERRUPT, or a change of its group stop, requests a stop */
#define PT_START     0x20u  /* a seized thread's first stop is still to come */
#define PT_LISTEN    0x40u  /* PTRACE_LISTEN keeps it in its group stop until that changes */
#define PT_NOINFO    0x80u  /* its ptrace stop, a group stop not seized, has no siginfo */
#define PT_FROZEN    0x100u /* a tracer's request owns the stop, even across a sleep */
#define PT_PRIV      0x200u /* the attach was made with CAP_SYS_PTRACE */

/* The events of a stop, in bits 16-23 of its wait status, and the option bit
 * that enables each, 1 << event. */
#define PTRACE_EVENT_FORK       1
#define PTRACE_EVENT_VFORK      2
#define PTRACE_EVENT_CLONE      3
#define PTRACE_EVENT_EXEC       4
#define PTRACE_EVENT_VFORK_DONE 5
#define PTRACE_EVENT_EXIT       6
#define PTRACE_EVENT_SECCOMP    7
#define PTRACE_EVENT_STOP       128

/**
 * ptrace(2) takes the request, the pid, an address and a datum; the pid is
 * named in the caller's PID namespace. PTRACE_TRACEME makes the caller's parent
 * its tracer, PTRACE_ATTACH and PTRACE_SEIZE make the caller's process the
 * tracer of the thread `pid`, PTRACE_KILL sends a tracee SIGKILL, and
 * PTRACE_INTERRUPT requests a stop of a seized tracee. The other requests need
 * the tracee in a ptrace stop: the reads and writes of its memory, the resumes
 * (PTRACE_CONT, PTRACE_SYSCALL, PTRACE_SINGLESTEP, PTRACE_DETACH and
 * PTRACE_LISTEN), the options, the event message, the siginfo, the register
 * sets, and the architecture's requests (`arch_ptrace`). A read of memory
 * stores the word at the datum's address. 0 or the request's result; -ESRCH for
 * a thread that does not exist or has ended, that the caller's process does not
 * trace, or whose stop the request cannot take; -EPERM for
 * an attach the caller may not make; -EIO or -EINVAL for a signal, an option or
 * a stop the request does not take.
 */
long sys_ptrace(isr_params_t *params);

/**
 * The stops a traced thread makes as it returns to user mode, before any
 * signal: the first stop of a child a seized tracee's clone attached to its
 * tracer (`ptrace_fork_attach`), and the stop PTRACE_INTERRUPT or a change
 * of the group stop asked for, each PTRACE_EVENT_STOP with SIGTRAP, or with
 * the stop signal while its process is stopped, as Linux reports them. A
 * pending SIGKILL ends them.
 */
void ptrace_return_stops(void);

/**
 * A signal-delivery stop for `signo`, which the current thread has taken off
 * its pending sets with `*info`: a traced thread stops for its tracer, which
 * may change the signal, or its siginfo, or give none. A signal other than
 * the siginfo's si_signo, `signo` unless PTRACE_SETSIGINFO gave another,
 * gets an SI_USER siginfo from the tracer, as Linux's ptrace_signal gives
 * it, and one the thread blocks
 * is posted to it again. Returns the signal to act on, 0 for none; SIGKILL
 * and an untraced thread's signal pass.
 */
int ptrace_signal_stop(int signo, struct k_siginfo *info);

/**
 * The stop a traced thread makes when its process stops: it is reported as a
 * stop with the stop signal, PTRACE_EVENT_STOP when the tracer seized it, and
 * the tracer may resume the thread while the process stays stopped. The
 * report answers a stop asked for meanwhile; one asked for during the stop,
 * by a change of the group stop or PTRACE_INTERRUPT, is made as the thread
 * leaves it. Returns 1 when it took the stop, 0 for an untraced thread, one
 * that has reported this stop (`stop_seen`), or a stop a SIGCONT has ended
 * by now.
 */
int ptrace_group_stop(void);

/**
 * Tell the seized tracees among the threads of `tg` that its group stop has
 * begun, or that a SIGCONT came, whether or not it ended a stop, as Linux's
 * JOBCTL_TRAP_NOTIFY tells them: each makes a new
 * PTRACE_EVENT_STOP, at once when PTRACE_LISTEN keeps it in its stop, else
 * when its tracer next resumes it, or as it returns to user mode. The
 * caller holds the process list stable and the signal state locked.
 */
void ptrace_group_change(struct tgroup *tg);

/** The event stop `event` with `msg` for PTRACE_GETEVENTMSG, when the current
 * thread is traced and its options include the event. */
void ptrace_event(int event, uint32_t msg);

/**
 * The stop at the entry, or with `leaving` the exit, of system call `nr`, when
 * the current thread's tracer asked for them with PTRACE_SYSCALL: SIGTRAP,
 * with 0x80 added under PTRACE_O_TRACESYSGOOD. `tf` is the thread's trap
 * frame, and orig_nr is `nr` during the stop. At the entry the result
 * register is -ENOSYS during the stop, as on Linux, and both stay as the tracer
 * leaves them: the dispatcher runs the call orig_nr then names, or none for -1,
 * with the result register its result. A thread SIGKILL was sent during the
 * entry stop gets -1, so the call does not run, as Linux skips it. A single
 * step over the call stops at its exit with TRAP_TRACE, before the next
 * user instruction, without the TRACESYSGOOD bit. A signal the tracer
 * resumes the thread with is posted to it: from a system call stop with
 * SI_KERNEL, as Linux's ptrace_report_syscall posts it with send_sig's
 * private siginfo, and from the step's stop with the tracer's IDs, as a
 * signal-delivery stop gives another signal.
 */
void ptrace_syscall_stop(isr_params_t *tf, uint32_t nr, int leaving);

/**
 * Attach the child `child` the current thread makes with the clone flags
 * `flags` to its tracer, when the options include the event this clone is;
 * the child then stops first. The caller holds the list lock to write and the
 * signal state's, so that a tracer that ends or detaches finds the child or
 * is not given it. Returns the event to report, 0 for none.
 */
int ptrace_fork_attach(process_t *child, uint32_t flags);

/** The stop a traced thread makes after its execve, whose thread id was
 * `old_tid` before: PTRACE_EVENT_EXEC with the options, else a SIGTRAP when
 * the tracer did not attach with PTRACE_SEIZE, and else none. */
void ptrace_exec(uint32_t old_tid);

/** Tell the tracer of `p` of its end, the thread's, or, for a leader whose
 * process has ended, the process's: a SIGCHLD with the siginfo
 * `proc_child_info` gives the tracer, CLD_EXITED with the exit code or
 * CLD_KILLED or CLD_DUMPED with the signal, and a wake of its wait. A
 * zero-signal child sends no SIGCHLD to a tracer that is its real parent. */
void ptrace_exit_notify(process_t *p);

/** Wake the waits of the process that traces `p`, if one does: `p`, which is
 * PROC_UNUSED, goes and no wait reports it, the leader whose place an execve
 * takes. A wait that slept for it alone then finds nothing and answers
 * -ECHILD, as after the __wake_up_parent in Linux's de_thread. */
void ptrace_dropped(const process_t *p);

/** The tracer's wait has reported the end of the process `t` leads, whose
 * parent is another process: `t` is let go, and its parent is told of the
 * end and may reap it. The caller, a thread of the tracer, keeps `t` by a
 * reference. */
void ptrace_exit_release(process_t *t);

/** Detach the tracees of the process `tgid`, which is ending; with
 * PTRACE_O_EXITKILL they are sent SIGKILL. The parent of a tracee whose
 * process has ended, the tracer's wait not having reported it, is told of
 * the end, as `ptrace_exit_release` tells it. */
void ptrace_tracer_gone(uint32_t tgid);

/** Whether `t`, the calling thread, has a tracer that attached without
 * privilege (PT_PRIV): one that may not act with the ids and capabilities an
 * execve would give `t`. As in Linux's `ptracer_capable`, the credentials of
 * the attach decide, those of `t` itself for PTRACE_TRACEME, and not the
 * tracer's own now: a user's tracer that runs a set-user-ID program is root for
 * a while and the user's again after it, still the tracer. A thread that no
 * process traces has nothing to fear. */
int ptrace_tracer_unsafe(const process_t *t);

#endif /* _PTRACE_H_ */
