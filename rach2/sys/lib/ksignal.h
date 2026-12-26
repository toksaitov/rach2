#ifndef _KSIGNAL_H_
#define _KSIGNAL_H_

#include "kint.h"

/*
 * Linux's signals, whose numbers and flags are the same on i386 and x86-64:
 * the numbers, the kernel-side sigaction, and the default-action classes.
 * The delivery (disposition, pending and blocked masks, the signal frame on
 * the user stack at the return to user mode, and rt_sigreturn) is in
 * syscall_proc.c, the sigframe.c of each architecture and the interrupt
 * return path. Signals are 1..64, each with one pending bit; a real-time
 * signal is not queued.
 */
#define SIGHUP    1
#define SIGINT    2 /* terminal interrupt (CTRL+C) */
#define SIGQUIT   3
#define SIGILL    4
#define SIGTRAP   5
#define SIGABRT   6 /* abort() */
#define SIGBUS    7
#define SIGFPE    8
#define SIGKILL   9 /* uncatchable kill */
#define SIGUSR1   10
#define SIGSEGV   11 /* invalid memory reference */
#define SIGUSR2   12
#define SIGPIPE   13
#define SIGALRM   14
#define SIGTERM   15 /* termination */
#define SIGSTKFLT 16
#define SIGCHLD   17 /* child stopped or exited */
#define SIGCONT   18
#define SIGSTOP   19 /* uncatchable stop */
#define SIGTSTP   20
#define SIGTTIN   21
#define SIGTTOU   22
#define SIGURG    23
#define SIGXCPU   24
#define SIGXFSZ   25
#define SIGVTALRM 26
#define SIGPROF   27
#define SIGWINCH  28
#define SIGIO     29
#define SIGPWR    30
#define SIGSYS    31

#define KSIG_MAX 64 /* signals 1..64 are deliverable */

/* Disposition sentinels stored where a handler address goes. */
#define KSIG_DFL 0u /* default action */
#define KSIG_IGN 1u /* ignore */

/* sa_flags bits (Linux's values). The kernel honors SA_SIGINFO, SA_ONSTACK,
 * SA_RESTORER, SA_RESTART, SA_NODEFER and SA_RESETHAND; SA_NOCLDSTOP and
 * SA_NOCLDWAIT are stored and have no effect. */
#define SA_NOCLDSTOP 0x00000001u
#define SA_SIGINFO   0x00000004u
#define SA_RESTORER  0x04000000u
#define SA_ONSTACK   0x08000000u
#define SA_RESTART   0x10000000u
#define SA_NODEFER   0x40000000u
#define SA_RESETHAND 0x80000000u
/* The mark Linux's x86-64 kernel keeps on an action installed by an i386
 * call, so that its handler gets the i386 frame (arch/x86_64/sigframe32.c),
 * as Linux's `sigaction_compat_abi` sets it: a 64-bit call clears it, and
 * no call reports it. Only the x86-64 kernel sets it. */
#define SA_IA32_ABI  0x02000000u

/* si_code values (Linux). */
#define SI_USER        0
#define SI_KERNEL      0x80
/* SIGSYS's code for a call a seccomp filter trapped, Linux's SYS_SECCOMP,
 * a name the system call numbers have here. */
#define SIGSYS_SECCOMP 1
#define SI_QUEUE       (-1)
#define SI_MESGQ       (-3)
#define SI_TKILL       (-6)
#define SI_TIMER       (-2)
/* The code of a signal F_SETSIG chose, for one whose codes above 0 have
 * meanings of their own. */
#define SI_SIGIO       (-5)
#define ILL_ILLOPN     2
#define FPE_INTDIV     1
#define FPE_FLTDIV     3
#define FPE_FLTOVF     4
#define FPE_FLTUND     5
#define FPE_FLTRES     6
#define FPE_FLTINV     7
#define SEGV_MAPERR    1
#define SEGV_ACCERR    2
#define SEGV_BNDERR    3
#define SEGV_PKUERR    4
#define BUS_ADRALN     1
#define BUS_MCEERR_AR  4
#define BUS_MCEERR_AO  5
#define TRAP_BRKPT     1
#define TRAP_TRACE     2
#define TRAP_HWBKPT    4
#define TRAP_PERF      6
#define CLD_EXITED     1
#define CLD_KILLED     2
#define CLD_DUMPED     3
#define CLD_TRAPPED    4
#define CLD_STOPPED    5
#define CLD_CONTINUED  6

/* The bytes of Linux's union __sifields, a siginfo's fields after si_code:
 * 32 on x86-64 and 20 on i386. */
#define SIGINFO_UNION_SIZE (sizeof(uintptr_t) == 8 ? 32 : 20)

/*
 * What the kernel keeps with a pending signal for the `siginfo_t` its
 * handler receives: `si_code`, the sender's pid and uid, a child's status,
 * a fault's address, the word a timer or a queued signal carries
 * (`si_value`, which on i386 is where a child's status is, and is kept in
 * `status` as well), `si_errno`, which only SIGSYS from a seccomp filter
 * sets, the protection key of a fault one refused, and the whole union of
 * one a program gave. One record per signal number, like the pending bit:
 * the first instance's record stays until the signal is delivered.
 */
struct k_siginfo {
    int32_t code;
    uint32_t pid;
    uint32_t uid;
    int32_t status;
    uintptr_t addr;
    uintptr_t value;
    int32_t err;
    uint32_t pkey;      /* the protection key of a SIGSEGV with SEGV_PKUERR */
    uint32_t timer_gen; /* a POSIX timer's SI_TIMER signal: the setting it
                         * was posted for (`ptimer_rearm`), as Linux's
                         * si_sys_private, which no user writes or reads;
                         * 0 for every other signal */
    uint32_t timer_key; /* a POSIX timer's SI_TIMER signal: the timer that
                         * posted it (`key`), whose later expirations add to
                         * it while it is pending; 0 for every other signal */
    uint32_t packed;    /* nonzero when `fields` holds the union whole */
    /* The union of the siginfo in the native layout, as Linux's
     * kernel_siginfo keeps it, for a siginfo a program gave and for that of
     * a ptrace stop no signal makes, whose union has the thread's pid and
     * uid whatever its code says (siginfo.c). The outputs read it by the
     * layout of the signal and code; the members above are read from it. */
    uint8_t fields[SIGINFO_UNION_SIZE];
};

/*
 * The kernel-side sigaction as musl's rt_sigaction passes it: handler,
 * flags, the restorer trampoline (musl's __restore_rt then rt_sigreturn),
 * and an 8-byte signal mask (signals 1..64), the first three as wide as the
 * architecture's long. Byte-identical to musl's `struct k_sigaction`.
 */
struct k_sigaction {
    uintptr_t handler;
    unsigned long flags;
    uintptr_t restorer;
    uint32_t mask[2]; /* low = signals 1..32, high = 33..64 */
};

/* A 64-bit signal set: bit (signo-1) set means signo is in the set. */
#define KSIG_BIT(signo) (1ULL << ((signo) - 1))

/* The bit of a wait status that says the process left a core file. */
#define WCOREFLAG 0x80

/* Signals that can never be caught, blocked, or ignored. */
#define KSIG_UNCATCHABLE (KSIG_BIT(SIGKILL) | KSIG_BIT(SIGSTOP))

/* sigprocmask's `how`: add the set to the mask, take it out, or make it the
 * mask (SIG_BLOCK, SIG_UNBLOCK and SIG_SETMASK). */
#define KSIG_BLOCK   0
#define KSIG_UNBLOCK 1
#define KSIG_SETMASK 2

/* Default-action classes; ksig_default_action in syscall_proc.c maps a
 * signal to one. The common default is TERM; the signals of a program fault,
 * SIGQUIT, SIGABRT, SIGXCPU, SIGXFSZ and SIGSYS end the process with a core
 * file; SIGCHLD, SIGURG, SIGWINCH and SIGCONT are ignored; the job-control
 * signals SIGSTOP, SIGTSTP, SIGTTIN and SIGTTOU stop it. */
enum ksig_default {
    KSIG_DEFAULT_TERM,   /* terminate (the common case) */
    KSIG_DEFAULT_CORE,   /* terminate with a core file */
    KSIG_DEFAULT_IGNORE, /* ignore */
    KSIG_DEFAULT_STOP    /* stop (job control) */
};

#endif /* _KSIGNAL_H_ */
