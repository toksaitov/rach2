/* The record the shared kernel keeps for each processor, and `current_proc`. */
#ifndef _PERCPU_H_
#define _PERCPU_H_

#include "../arch/arch.h"
#include "../lib/lockdep.h"

struct process;
struct page_dir;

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

struct bkl_mem_hold {
    const char *first;   /* first named scope, or NULL if none ran */
    const char *last;    /* last named scope, or NULL if none ran */
    const char *active;  /* scope under way, NULL outside memory work */
    const char *longest; /* longest uninterrupted interval's scope */
    uint64_t since;      /* cycle count when the active interval began */
    uint64_t span;       /* cycles in the longest interval */
    uint64_t inside;     /* cycles in named scopes in this hold */
};

/*
 * What the shared kernel keeps for each processor: the process it runs and
 * its idle task, the page directory it translates through, its depth in the
 * big lock, whether it is started and whether it is halted in an idle wait, the
 * requests other processors left it, and the ticks that found it idle, in
 * user mode and in the kernel, which /proc/stat reports. The architecture
 * keeps a record of its own for the rest, a processor's descriptor tables
 * and stacks among them.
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
 * compare-and-exchange, `idle_poll`.
 */
struct percpu {
    struct process *current;               /* the process this processor runs */
    struct process *idle;                  /* what it runs when nothing else is ready */
    struct process *switch_prev;           /* the thread a switch here left, for its tail */
    uint64_t slice_event;                  /* the end of the slice begun, for its tail to arm */
    int slice_due;                         /* or whether that has come */
    uint32_t bkl_frames;                   /* `bkl_frames` while it has no current thread */
    struct page_dir *space;                /* the page directory it translates through */
    int bkl_depth;                         /* entries the big lock covers; >0: it holds it */
    int net_depth;                         /* the network's brackets, nested; >0: it is in one */
    int net_alone;                         /* 1: the outermost is `net_lock`'s (network/net.h) */
    int net_link_depth;                    /* its takes of `net_link_lock`, nested */
    volatile int online;                   /* started, and taking work */
    volatile unsigned int admit;           /* CPU_STARTING, ADMITTED or REFUSED */
    volatile int idle_wait;                /* halted in an idle wait, for a tick to see */
    volatile unsigned int idle_poll;       /* CPU_POLL_: polling or awake, or kicked */
    uint32_t idle_poll_us;                 /* the poll's length now, 0 to IDLE_POLL_MAX_US */
    volatile int in_nmi;                   /* NMIs it is handling, nested */
    volatile unsigned int tlb_request;     /* drop the translations from `tlb_page` */
    volatile uintptr_t tlb_page;           /* a user page, or CPU_TLB_ALL */
    volatile uintptr_t tlb_end;            /* the end of the pages from `tlb_page` */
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
    struct bkl_mem_hold bkl_mem[3];     /* intervals of each BKL_MEM_ kind in this hold */
    uint64_t bkl_steal_ns;              /* the host's steal time at the take, ns */
    uint64_t bkl_tick_seen;             /* cycle count at the take or the hold's last tick */
    uint64_t bkl_tick_gap;              /* the hold's longest cycles between those */
    uint64_t bkl_run_cycles;            /* the counter's cycles as the hold first */
    uint32_t bkl_run_epoch;             /* entered memory work, their epoch */
    int bkl_run_ok;                     /* (platform_pmu_cycles), and whether read */
    uint64_t bkl_spin_cycles;           /* the counter's cycles the hold spun for spinlocks */
    uint64_t bkl_spin_tsc;              /* the cycle count it spun for them */
    int bkl_spinning;                   /* 1 inside a counted spin (`bkl_spin_begin`) */
    uint64_t bkl_mark_at;               /* cycle count as the take began its hold's marks */
    uint64_t bkl_marked;                /* and as it ended them (`bkl_mark_hold`) */
    uint64_t bkl_since;                 /* cycle count when it last took the big lock */
    uint64_t bkl_irq;                   /* its `irq_cycles` then */
    uint32_t bkl_vector;                /* the vector of the entry that holds it, or 0 */
    int32_t bkl_nr;                     /* its system call, -1 or BKL_NR_* (smp.h) */
    uint64_t bkl_waited;                /* cycles the hold under way waited for the lock */
    int bkl_ioctl;                      /* its ioctl request's slot plus one, or 0 */
    int32_t bkl_slept;                  /* a switch take's system call or -1 (`bkl_take_as`) */
    uint32_t bkl_trace_tid;             /* thread that took the hold, before any switch */
    const struct process *bkl_taker;    /* and its record, or NULL for none: a switch ends
                                         * the hold after `current` moved on */
    int bkl_unfiltered;                 /* its hold is not the thread bkl/calls counts alone */
    volatile uint32_t wake_bkl_start;   /* current lock wait's clock, microseconds */
    volatile uint32_t wake_bkl_waiting; /* published after start, cleared under the lock */
    uint32_t wake_bkl_total;            /* completed lock waits, microseconds modulo 2^32 */
    uint32_t wake_irq_start;            /* latest serviced timer interrupt, at its entry */
    uint32_t wake_irq_locked;           /* the same interrupt at its router's end */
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
