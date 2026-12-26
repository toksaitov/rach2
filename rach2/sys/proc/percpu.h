/* The record the shared kernel keeps for each processor, and `current_proc`. */
#ifndef _PERCPU_H_
#define _PERCPU_H_

#include "../arch/arch.h"
#include "../lib/lockdep.h"

struct process;
struct page_dir;
struct fown;

/* The most processors the kernel runs on. */
#define NR_CPUS 64

/* A started processor's `admit`: still starting, admitted by its own first
 * C, or refused by the boot, which gave up waiting for it (`smp_start`). */
#define CPU_STARTING 0u
#define CPU_ADMITTED 1u
#define CPU_REFUSED  2u

/* A TLB request's page that asks for every translation of user addresses
 * to be dropped. */
#define CPU_TLB_ALL ((uintptr_t)-1)

/* An idle task's `idle_poll`: not polling; polling before its halt, or
 * awake with interrupts off after an interrupt ended it
 * (`sched_idle_awake`); or kicked by a wake meanwhile, which then sent no
 * interrupt (`smp_kick`). */
#define CPU_POLL_NONE   0u
#define CPU_POLL_ON     1u
#define CPU_POLL_KICKED 2u

/* The longest an idle wait polls before it halts, in microseconds, and the
 * length a poll that grows from 0 starts at: Linux's guest_halt_poll_ns and
 * guest_halt_poll_grow_start of cpuidle-haltpoll. */
#define IDLE_POLL_MAX_US   200u
#define IDLE_POLL_START_US 50u
#define IDLE_POLL_CHECK_US 10u /* between two looks for a device's or timer's interrupt */

/*
 * What the shared kernel keeps for each processor: the process it runs and its
 * idle task, the page directory it translates through, whether it is started
 * and whether it is halted in an idle wait, the requests other processors left
 * it, and the ticks that found it idle, in user mode and in the kernel, which
 * /proc/stat reports. The architecture keeps a record of its own for the rest,
 * a processor's descriptor tables and stacks among them.
 *
 * `this_cpu()` is the running processor's record, the entry of `cpu_table`
 * that `arch_cpu_id()` gives, and `current_proc` is its process. A processor
 * changes its own `current`, `space` and depths and no other's, so code that
 * runs on a processor reads that processor's. The owner changes `current`
 * with the run queues' lock held (sched.c), and another processor that must
 * see it settled reads it under that lock. `space` changes at the switch
 * and when `smp_service` gives it up at a request whose sender waits for
 * it; another processor reads it to choose whom a shootdown interrupts
 * (proc/smp.c). Another processor writes only the requests and, by
 * compare-and-exchange, `tlb_asked` and `idle_poll`.
 */
struct percpu {
    struct process *current;               /* the process this processor runs */
    struct process *idle;                  /* what it runs when nothing else is ready */
    struct process *switch_prev;           /* the thread a switch here left, for its tail */
    uint64_t slice_event;                  /* the end of the slice begun, for its tail to arm */
    int slice_due;                         /* or whether that has come */
    struct page_dir *space;                /* the page directory it translates through */
    int net_depth;                         /* the network's brackets, nested; >0: it is in one */
    int net_alone;                         /* 1: the outermost is `net_lock`'s (network/net.h) */
    int net_link_depth;                    /* its takes of `net_link_lock`, nested */
    struct fown *net_owed;                 /* owners to signal as the brackets end (fs/fowner.h) */
    volatile int online;                   /* started, and taking work */
    volatile unsigned int admit;           /* CPU_STARTING, ADMITTED or REFUSED */
    volatile int idle_wait;                /* halted in an idle wait, for a tick to see */
    volatile unsigned int idle_poll;       /* CPU_POLL_: polling or awake, or kicked */
    uint32_t idle_poll_us;                 /* the poll's length now, 0 to IDLE_POLL_MAX_US */
    volatile int in_nmi;                   /* NMIs it is handling, nested */
    volatile unsigned int tlb_request;     /* drop the translations from `tlb_page` */
    volatile uintptr_t tlb_page;           /* a user page, or CPU_TLB_ALL */
    volatile uintptr_t tlb_end;            /* the end of the pages from `tlb_page` */
    volatile unsigned int tlb_asked;       /* drops of every translation asked of it, counted */
    volatile unsigned int tlb_done;        /* the last of those it has answered */
    volatile unsigned int stop_request;    /* stop for good */
    volatile unsigned int barrier_request; /* pass a barrier: SMP_BARRIER_ */
    volatile unsigned int stopped;         /* it took the stop: no more writes */
    const struct page_dir *volatile space_drop; /* a `space` to give up for the kernel's */
    void (*volatile call_fn)(void *);           /* a function to run here (`smp_call`) */
    void *volatile call_arg;                    /* its argument */
    volatile int space_stale;                   /* reload `space`: a shootdown skipped it */
    volatile uint32_t ticks_seq;                /* odd while its tick changes the counts */
    volatile uint64_t idle_ticks;               /* ticks that found it in an idle wait */
    volatile uint64_t busy_ticks;               /* ticks that found it running code */
    volatile uint64_t user_ticks;               /* of those, ticks that found it in user mode */
    volatile uint64_t steal_ticks;              /* ticks the hypervisor kept from it */
    volatile uint64_t switches;                 /* switches from one thread to another */
    volatile uint64_t steal_ns;                 /* the steal time its counts reach, ns */
    volatile int64_t accounted_ns;              /* the monotonic time its counts reach, ns */
    volatile uint32_t irq_seq;    /* odd while its interrupt's end adds to `irq_cycles` */
    volatile uint64_t irq_cycles; /* cycles spent in its interrupts' handlers */
    uint64_t irq_entry_cycles;    /* cycle count at the outermost interrupt's entry */
    uint32_t irq_depth;           /* interrupts under way, nested ones included */
    uint32_t sig_depth;           /* regions of `sig_irq_save` open here (syscall_proc.c) */
    int idle_short;               /* last halt ended before a scheduler period without a tick */
    volatile int tick_stopped;    /* idle span projected by sched_cpu_ticks */
    volatile uint32_t tick_stop_period; /* its scheduler period, in ticks, as it stopped */
    uint64_t user_cycles;               /* cycle count at its last return to user mode */
    uint64_t entry_cycles;              /* cycle count at its last entry from user mode */
    uint64_t idle_cycles;               /* cycle count as its last idle wait began */
    uint64_t idle_end_cycles;           /* and as its halt ended */
    int64_t tick_late_ns;               /* average delay of its tick's interrupt, ns */
    uint32_t wake_irq_start;            /* latest serviced timer interrupt, at its entry */
#ifdef RACH2_LOCKDEP
    /* The lock-order checker's (lib/lockdep.c): the spinlocks this
     * processor holds, in interrupts and out, since a spinlock is held
     * across no switch; the sleeping locks taken before it runs a process;
     * how deep it is in the checker, which takes no note of the locks
     * it takes itself; and how deep in RCU read sections, which are on one
     * processor from end to end, and where the outermost began. */
    struct lockdep_held lockdep_spin;
    struct lockdep_held lockdep_sleep;
    unsigned int lockdep_busy;
    /* The read sections of RCU it is in, and where the outermost began. */
    unsigned int lockdep_rcu;
    uintptr_t lockdep_rcu_ip;
#endif
};

extern struct percpu cpu_table[NR_CPUS];

#define this_cpu()   (&cpu_table[arch_cpu_id()])
#define current_proc (this_cpu()->current)

#endif /* _PERCPU_H_ */
