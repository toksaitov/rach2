/*
 * The process record, one for each thread, and the calls that make, find,
 * signal and end processes.
 */
#ifndef _PROCESS_H_
#define _PROCESS_H_

#include "../lib/kdef.h"
#include "../lib/kint.h"
#include "../lib/ksignal.h"
#include "../lib/rbtree.h"
#include "../hrtimer.h"
#include "../lib/rcu.h"
#include "../fs/fd.h"
#include "../fs/walkseq.h"
#include "../mm/vm.h"
#include "../fpu.h"
#include "percpu.h"
#include "fair.h"
#include "cred.h"
#include "waketime.h"

/* Policy: the threads one real user may have, each thread of a process
 * counting, unless `prlimit64` or `/etc/rach2/limits` says otherwise, and
 * what `sysconf` reports; the bound on processes is memory. Root is not
 * limited. */
#define PROC_COUNT_POLICY 4096

/* The timer slack of the first thread, Linux's init_task.timer_slack_ns. */
#define PROC_TIMER_SLACK_NS 50000u

/* The states of a record. */
typedef enum {
    PROC_UNUSED,  /* No process: fork building it, or a reaper freeing it */
    PROC_READY,   /* On its processor's run queue */
    PROC_RUNNING, /* Running on a processor */
    PROC_BLOCKED, /* Asleep on a wait queue or until a tick */
    PROC_ZOMBIE,  /* Ended; the record waits for its reap */
    PROC_STOPPED, /* In a job-control or ptrace stop */
    PROC_NEW      /* Attached by its fork and not started yet, Linux's TASK_NEW:
                   * the other calls see it, and no wake makes it ready */
} proc_state_t;

/* A limit as `prlimit64` keeps it: the soft value enforced, the hard one
 * the soft may be raised to, `RLIM_INFINITY` for none. The values are
 * longs, as Linux keeps them: 32 bits on i686, where a value past them is no
 * limit, and 64 bits on x86-64. */
struct proc_rlimit {
    unsigned long cur;
    unsigned long max;
};
/* The slots of the record's `rlim`, one for each limit the kernel keeps;
 * prlimit64's resource numbers are Linux's, which differ (`rlimit_slot` in
 * syscall_proc.c). */
#define RLIM_NPROC    0
#define RLIM_NOFILE   1
#define RLIM_AS       2
#define RLIM_STACK    3
#define RLIM_CORE     4
#define RLIM_FSIZE    5
#define RLIM_MEMLOCK  6
#define RLIM_NICE     7 /* the lowest nice value as 20 less it, Linux's */
#define RLIM_RTPRIO   8 /* the highest real-time priority */
#define RLIM_COUNT    9
#define RLIM_INFINITY (~0UL)

/* RLIMIT_MEMLOCK a process starts with, soft and hard, 8 MiB, which is
 * Linux's MLOCK_LIMIT: the bytes a process without privilege may lock with
 * the mlock calls, and apart from them pin for devices. */
#define RLIM_MEMLOCK_DEFAULT 0x800000u

/* The soft RLIMIT_STACK a process starts with, 8 MiB, which is Linux's;
 * an exec that runs with ids its caller lacks lowers a larger one to it. */
#define RLIM_STACK_DEFAULT 0x800000u

/* Policy: the working directory's path is kept in the record when it fits
 * here, which nearly every path does; a longer one, up to PATH_MAX, is kept
 * in the heap (`cwd_long`). */
#define CWD_MAX 64

/*
 * The working directory, the root directory and the file-creation mask,
 * which clone with CLONE_FS shares, as Linux shares its fs_struct: every
 * thread a C library makes shares them, `refs` counting the records that do.
 * fork gives the child a copy, and exec keeps them.
 */
struct vfs_mount;

struct fs_struct {
    volatile unsigned int refs; /* refcount.h; it falls under the lock */
    /* The holds among `refs` of a caller that moves the directories of other
     * processes (`proc_fs_hold`), which `fs_users` leaves out; under the
     * lock. */
    uint32_t guests;
    /* The working directory's path, in `cwd` when it fits and in `cwd_long`
     * from the heap when it does not; `fs_cwd` reads whichever it is. */
    char cwd[CWD_MAX];
    char *cwd_long;
    /* The working directory's hold: its mount and node, the node held on a
     * type with `hold`, /dev, /proc and /sys among them, or NULL for the boot
     * root's root directory and a synthetic one entered through a descriptor
     * that keeps no mount (vfs_dirs_store). A name relative to it is walked
     * from this pair, and one relative to a NULL pair by its path. */
    struct vfs_mount *cwd_mnt;
    void *cwd_node;
    /* The root directory chroot set: its mount and held node, or NULL for
     * the root of the mount table (vfs_dirs_store). Absolute paths start there
     * and `..` stops there. */
    struct vfs_mount *root_mnt;
    void *root_node;
    /* The changes of the two directories and the path, under the lock
     * (`vfs_dirs_store`), for a walk that takes none. */
    struct walk_count dirs;
    /* The path that root had at its chroot, or NULL (vfs_dirs_store). */
    const char *root_name;
    /* Guards the members above, which any thread that shares them, or moves the
     * directories of another process, changes under it (`vfs_dirs_store`). */
    struct spinlock lock;
    /* File-creation mask (umask(2)), low 9 bits. */
    uint32_t umask;
    /* The execs in progress, by threads that share this, that apply set-id
     * bits for a caller without privilege or give back the capabilities a
     * caller gave up: while there are any, clone with CLONE_FS fails, so no
     * process outside the thread group comes to share the record before
     * those execs have their new ids (`exec_ids` in syscall_proc.c). Under
     * the lock, as Linux's. */
    int in_exec;
};

/* Policy: the pages one process's system calls may copy paths into at once
 * (fs/pathbuf.c); the deepest call takes seven. */
#define PATH_BUFS 8

/* The deepest nesting of user and of PID namespaces (ns.h), the first
 * counted as level 0. */
#define NS_LEVELS 8

/* The capabilities, as Linux numbers them, 0 to CAP_LAST_CAP: the first
 * word of each of capget's sets has 0 to 31, the second the nine above. */
#define CAP_CHOWN              0
#define CAP_DAC_OVERRIDE       1
#define CAP_DAC_READ_SEARCH    2
#define CAP_FOWNER             3
#define CAP_FSETID             4
#define CAP_KILL               5
#define CAP_SETGID             6
#define CAP_SETUID             7
#define CAP_SETPCAP            8
#define CAP_LINUX_IMMUTABLE    9
#define CAP_NET_BIND_SERVICE   10
#define CAP_NET_BROADCAST      11
#define CAP_NET_ADMIN          12
#define CAP_NET_RAW            13
#define CAP_IPC_LOCK           14
#define CAP_IPC_OWNER          15
#define CAP_SYS_MODULE         16
#define CAP_SYS_RAWIO          17
#define CAP_SYS_CHROOT         18
#define CAP_SYS_PTRACE         19
#define CAP_SYS_PACCT          20
#define CAP_SYS_ADMIN          21
#define CAP_SYS_BOOT           22
#define CAP_SYS_NICE           23
#define CAP_SYS_RESOURCE       24
#define CAP_SYS_TIME           25
#define CAP_SYS_TTY_CONFIG     26
#define CAP_MKNOD              27
#define CAP_LEASE              28
#define CAP_AUDIT_WRITE        29
#define CAP_AUDIT_CONTROL      30
#define CAP_SETFCAP            31
#define CAP_MAC_OVERRIDE       32
#define CAP_MAC_ADMIN          33
#define CAP_SYSLOG             34
#define CAP_WAKE_ALARM         35
#define CAP_BLOCK_SUSPEND      36
#define CAP_AUDIT_READ         37
#define CAP_PERFMON            38
#define CAP_BPF                39
#define CAP_CHECKPOINT_RESTORE 40
#define CAP_LAST_CAP           40
#define CAP_HIGH_WORD          0x1FFu

/* Word `w`, 0 or 1, of the set of every capability. */
#define CAP_FULL_WORD(w) ((w) == 0 ? 0xFFFFFFFFu : CAP_HIGH_WORD)

/* Linux's CAP_FS_SET in the two words: the capabilities that go by the
 * file-system user id, CAP_CHOWN, CAP_DAC_OVERRIDE, CAP_DAC_READ_SEARCH,
 * CAP_FOWNER, CAP_FSETID, CAP_LINUX_IMMUTABLE, CAP_MKNOD and
 * CAP_MAC_OVERRIDE. */
#define CAP_FS_WORD0 0x0800021Fu
#define CAP_FS_WORD1 0x1u

/* prctl's securebits (PR_GET_SECUREBITS), Linux's SECBIT_ values: an
 * image of root gains nothing for it (NOROOT); the calls that set user ids
 * leave the capabilities as they are (NO_SETUID_FIXUP); a change of every
 * user id from root keeps the permitted set (KEEP_CAPS), which each exec
 * clears; and no capability may be raised ambient (NO_CAP_AMBIENT_RAISE).
 * The bit above each locks it. */
#define SECBIT_NOROOT               0x01u
#define SECBIT_NO_SETUID_FIXUP      0x04u
#define SECBIT_KEEP_CAPS            0x10u
#define SECBIT_KEEP_CAPS_LOCKED     0x20u
#define SECBIT_NO_CAP_AMBIENT_RAISE 0x40u
#define SECBIT_ALL_BITS             0x55u
#define SECBIT_ALL_LOCKS            0xAAu

struct vfs_found;
struct vfs_mount;
struct vfs_ref;
struct vfs_stamp;
struct mm;
struct tgroup;
struct fd_gone_hold;
struct css_set;
struct cgroup;
struct mem_target;
struct unmap_batch;

/* A reclaim round's memory.low state, kept across a sleep, and the
 * thread's count of its short rounds before it may take protected
 * frames, kept across its batches (`reclaim_batch`). */
struct mem_low_state {
    uint32_t passed;  /* protected frames its round's sources passed over */
    int override;     /* the unprotected pass found too little */
    uint32_t epoch;   /* `low_epoch` (pressure.c) as `scanned` began */
    uint64_t scanned; /* entries its short rounds were let look at since */
    uint32_t busy;    /* pages its scans passed over that a short wait gives,
                       * since boot (`mem_reclaim_busy`) */
    uint32_t sent;    /* pages they sent to swap that were not yet written,
                       * since boot (`mem_reclaim_sent`) */
};

/* A record on a wait queue: one is in every process record, for the one
 * queue a process sleeps on, `poll` supplies one per watched object from an
 * array it took before it began, so entering a queue allocates nothing, and
 * an epoll registration has one on the queue of what it watches. A record
 * with `func` stays on its queue through every wake, which calls `func`, as
 * Linux's wait entry with a wake function (include/linux/wait.h:15-31);
 * one without leaves the queue at the wake, which makes `proc` ready. */
struct wq_waiter {
    struct process *proc;
    struct wq_waiter *next;
    /* Called under the queue's lock with interrupts off for each wake of
     * the kinds `kinds` (WQ_DATA and the rest, or WQ_FREE), with `nest` the
     * subclass the queue's lock is held at and `cpus` the processors to
     * interrupt once it is let go (wait_queue.h): nonzero when it woke a
     * waiter, which ends a wake's turn of the WQ_EXCLUSIVE records. */
    int (*func)(struct wq_waiter *w, uint32_t kinds, unsigned int nest, uint64_t *cpus);
    /* The queue a record with `func` is on, NULL once off it. */
    struct wait_queue *wq;
    uint32_t flags; /* WQ_EXCLUSIVE */
    /* The kinds of wake a poll's record is for, 0 for every one. */
    uint32_t kinds;
};

struct bbuf;    /* the buffer cache's buffer, bcache.h */
struct ext2_tx; /* a handle on a journal, fs/ext2_internal.h */

/* The most orders one operation of a file system keeps at once
 * (`bcache_order_after`). */
#define BCACHE_TOKENS 6

/* An order an operation of a file system asked of the buffer cache: its
 * later changes of blocks that carry orders reach the device only after
 * block `blk` of `dev` as it stood at the count of marks `k`, or only after
 * the part of it `owner` has, when `owner` is not 0 (`bcache_order_slot`).
 * `t` is the block's buffer then, kept from the heap by a count in its
 * waiters until the operation ends, or NULL when the block was on the
 * device already (bcache.h). */
struct bcache_token {
    struct bbuf *t;
    void *dev;
    uint64_t blk;
    uint64_t owner;
    uint64_t k;
};

struct isr_params;

/*
 * What a call that a signal interrupted with EINTR stands for, Linux's four
 * restart codes and plain EINTR, which `deliver_signals` acts on: with no
 * handler run, every kind but RESTART_NONE restarts the call; with a
 * handler, RESTART_SYS restarts it under SA_RESTART, RESTART_NOINTR always,
 * and the rest give the caller EINTR. RESTART_BLOCK restarts through
 * restart_syscall, which resumes the thread's restart block.
 */
#define RESTART_SYS    0 /* -ERESTARTSYS */
#define RESTART_NOINTR 1 /* -ERESTARTNOINTR */
#define RESTART_NOHAND 2 /* -ERESTARTNOHAND */
#define RESTART_BLOCK  3 /* -ERESTART_RESTARTBLOCK */
#define RESTART_NONE   4 /* -EINTR in every case */

/*
 * A call's state for restart_syscall to resume, Linux's restart_block: the
 * resuming handler and what it needs, the deadline the first call fixed
 * among it, so that the resumed call ends where the first would have. Each
 * kind of call uses the fields its handler names.
 */
struct restart_block {
    /* The handler restart_syscall runs, NULL when there is nothing to
     * resume, which Linux's do_no_restart_syscall answers with EINTR. */
    long (*fn)(struct isr_params *params);
    uint64_t tick; /* the deadline's tick, or a CPU clock's due ticks */
    /* Deadline since boot; sec -1 marks a CPU-clock sleep; both 0 for
     * a wait ended by its tick alone. A futex wait with
     * FUTEX_CLOCK_REALTIME keeps its time of real time here. */
    int64_t sec;
    int64_t nsec;
    uintptr_t uaddr; /* poll's array, or the futex word */
    uintptr_t urem;  /* where a sleep's remainder goes, or 0 */
    uint32_t val;    /* poll's count, or the value the futex word holds */
    uint32_t bitset; /* the futex wait's bitset */
    int32_t flags;   /* the futex operation's flags, or the CPU clock */
    uint8_t timed;   /* poll has a deadline */
    uint8_t wide;    /* the remainder is two 64-bit words, not two 32-bit */
};

/* A record's place in a chain of an index by key (process.c): the next
 * record, NULL for the last, and the record before it, or for the first
 * the last, so that a record goes on the end and comes off in constant
 * time. */
struct proc_link {
    struct process *next;
    struct process *prev;
};

/*
 * The record of one thread, from the heap (`alloc_process`), on `proc_list`
 * while it lives. The threads of a process share their thread group
 * (tgroup.h) and, with CLONE_VM, CLONE_FILES and CLONE_FS, the parts those
 * flags name.
 */
struct process {
    uint32_t pid;           /* Thread ID; the process ID is `tgid` */
    proc_state_t state;     /* Current state */
    cpu_regs_t regs;        /* What switch_context saves (cpu.h) */
    uintptr_t space_root;   /* Page directory physical address, or 0 */
    uintptr_t kernel_stack; /* Top of kernel stack for this process */
    uint32_t parent_pid;    /* Parent process ID; changed by proc_set_parent */
    int32_t exit_code;      /* Encoded wait status it ended with */
    fd_table_t *fds;        /* Descriptor table, shared under CLONE_FILES */
    struct fs_struct *fs;   /* Directories and umask, shared under CLONE_FS */
    /* Nonzero in a system call, exit or user-return work, which may sleep
     * but a timer never preempts; PROC_IN_CALL in a system call's body. */
    volatile uint32_t in_syscall;
    /* i686's switch.s reads `regs.esp`, `kernel_stack` and `tls_base` at
     * fixed offsets, so a new field goes at the end of the record.
     * arch/i686/context.c has the same offsets and checks them against the
     * compiler's, at build time where the compiler can and at boot
     * (`arch_context_check`, from `init_proc`). */
    uintptr_t tls_base;           /* The thread pointer (arch_tls_set) */
    struct mm *mm;                /* The address space, shared by CLONE_VM (mm/mm.h) */
    uint64_t wakeup_tick;         /* The tick a timed sleep ends at, 0 for none */
    struct wake_record wake_time; /* timed wakes through the return to user mode */
    /* Signal state: the dispositions, `sigacts[signo]` with index 0 unused,
     * which are the thread group's (`tg->action`), and this thread's 64-bit
     * pending and blocked masks (bit signo-1). */
    struct k_sigaction *sigacts;
    uint64_t sig_pending;
    uint64_t sig_blocked;
    /* The mask rt_sigtimedwait puts back when it ends, while it waits with its
     * set unblocked, or KVM_RUN, while it runs under KVM_SET_SIGNAL_MASK's
     * mask, as Linux's real_blocked; 0 otherwise. A signal it holds is not
     * fatal at its post (`sig_fatal_now`). */
    uint64_t sig_real_blocked;
    /* In a kernel thread that polls for another thread, that thread, whose
     * signals a poll of a signalfd asks for (`struct poll_for`); NULL in a
     * thread that polls for itself. Read and written by the thread alone. */
    const struct poll_for *poll_for;
    /* Set once the thread has begun to end, after its exit event, as Linux's
     * PF_EXITING: no signal sent to its process picks it to take it
     * (`sig_wants`), and no signal sent to it alone begins its process's end
     * (`sig_wants_now`). */
    uint32_t exit_begun;
    /* Program name (basename of the execve'd path, truncated, padded with
     * NULs to the end): the "comm" /proc/<pid>/stat reports and ps shows.
     * Set at execve and by prctl's PR_SET_NAME. */
    char comm[16];
    /* Session + process-group identity. A process belongs to process group
     * `pgid` within session `sid`; fork inherits both, setsid/setpgid change
     * them. The session leader has sid==pid; a group leader has pgid==pid. */
    uint32_t sid;
    uint32_t pgid;
    /* The `serial` of the thread group (`tgroup.h`) whose leader's id is
     * `pgid`, which tells this group from a later one given the same id, as
     * Linux tells them by their struct pid. */
    uint64_t pgrp_serial;
    /* Job-control status pending for the parent's wait4: 0 = none, a Linux
     * WIFSTOPPED value ((stopsig<<8)|0x7f) when stopped, or 0xffff when
     * continued. Consumed (cleared) by a matching wait4(WUNTRACED/WCONTINUED)
     * with a compare-and-exchange, since the wait does not take the signals'
     * lock, under which a stop or an exit writes it.
     * This single slot has one event: a second transition (a stop just after
     * an unreaped continue, or the reverse) supersedes the first, so a parent
     * that does not reap promptly can miss one stop or continue report. */
    uint32_t jc_status;
    /* The credentials the thread acts with, with a reference: a record that
     * never changes and that only the thread itself replaces, whole
     * (cred.h). It reads its own with no lock, and another thread reads it in
     * a read section of RCU (`proc_cred`). */
    const struct cred *cred;
    /* While an openat2 opens the path its checked walk found, the walks of
     * the open replay that walk (`vfs_replay`): VFS_REPLAY_* bits, 0 at every
     * other time. */
    uint32_t walk_replay;
    /* NO_XDEV's mount during the replay, held by the open, or NULL. */
    struct vfs_mount *walk_replay_mnt;
    /* What the replayed walk found (`vfs_replay`), kept by the open, or
     * NULL. */
    const struct vfs_found *walk_replay_found;
    /* The changes of what a path names this thread has begun and not ended
     * (`vfs_seq_begin`), and the moves of the walk sequence its own
     * beginnings and endings made, which its own walks and stamps take out
     * of the sequence, so that a thread inside its own change still checks
     * every walk against everyone else's (walkseq.h). */
    uint32_t walk_tokens;
    uint64_t walk_moves;
    /* The walk sequence the thread's last walk was checked at, and whether
     * it was (`vfs_stamp_get`): an operation that consumes the walk's answer
     * once it has slept checks it again (`vfs_stamp_still`). */
    uint64_t walk_stamp;
    uint64_t walk_stamp_names; /* the renames' sequence then (`vfs_stamp_named`) */
    int walk_stamp_on;
    int walk_stamp_named;
    int walk_moved;     /* a stamp the thread asked of no longer held (`vfs_stamp_failed`) */
    uint32_t walk_lost; /* how many of its stamps in a row no longer held (`vfs_seq_lost`) */
    int walk_crowd;     /* its call keeps the changes of names back (`vfs_seq_lost_end`) */
    /* The stamp a backend's open checks before its effects, set by the
     * call around the open and NULL otherwise (`vfs_consume_still`). */
    const struct vfs_stamp *walk_consume;
    /* The operations on mounts the thread has begun and not ended
     * (`vfs_enter`), and whether it has left detached mounts for the end of
     * its call to reap, since a thread on a mount would wait there for itself
     * (`reap_after_walks` in vfs.c). */
    int32_t mount_ops;
    int mounts_due;
    /* Set once this process has been reported for running out of mappings, so
     * the diagnostic is said once and not once per failed call; an exec
     * clears it. */
    uint32_t vma_reported;
    /* The floating-point state, saved at every switch away and loaded at
     * every switch to: an area of `fpu_area_size` bytes from
     * `fpu_area_alloc`, which the record owns. */
    uint8_t *fpu;
    /* Nonzero while a signal return builds `fpu` from the frame in place
     * (`fpu_frame_load`): the registers are not the thread's then, and a
     * switch neither saves them over the area nor loads the area. */
    int fpu_taking;
    /* The page directory `space_root` names, or NULL for none: the record
     * of it, since a directory lives in the heap and its physical address
     * says nothing about where the kernel reads it. The switch compares it
     * with the directory the processor has loaded (`switch_space` on i686,
     * `switch_context` on x86-64). */
    struct page_dir *page_dir;
    /* The list of live records, in the order they were made; the scheduler
     * walks it round-robin. */
    struct process *next;
    struct process *prev;
    /* The record this process sleeps with, see `struct wq_waiter`. */
    struct wq_waiter waiter;
    /* The workspace of the `execve` in progress, NULL outside one, which the
     * thread alone reads; `syscall_proc.c` owns its type and gives it back
     * when the call ends. */
    void *exec_ws;
    /* Interrupt handlers entered and not left on this process's stack
     * (`irq_enter` in mm/pressure.c), counted in the record, since a
     * handler that switches away is left only when the process it
     * interrupted runs again. */
    uint32_t irq_depth;
    /* The innermost interrupt or exception under way on this process's stack,
     * its vector plus one, 0 for none, which a sample of debugfs's profile
     * names (`callstat_enter`). */
    uint32_t entry_vector;
    /* The resource limits `prlimit64` keeps, by the RLIM_ slots: threads of
     * the real user, open descriptors, and in bytes the address space, the
     * stack, a core file, a file written and memory locked; soft and hard,
     * inherited by fork and exec. */
    struct proc_rlimit rlim[RLIM_COUNT];
    /* The depth of `mem_reclaim` calls the process is in: while it is above
     * 0, its own allocations, the requests a writeback needs, may take from
     * the reserve. */
    uint32_t reclaiming;
    struct mem_low_state reclaim_low;
    /* The depth of swapoff's reading back of an area's pages the thread is
     * in (`swap_area_drain`): meanwhile its frames come from above the
     * reserve, as an unprivileged process's do, and its reclaim chooses no
     * victim, so that a swapoff with no room fails with ENOMEM and leaves
     * the reserve to login and exit, as Linux's allocates without the
     * reserves and fails with ENOMEM where a page cannot be had. */
    uint32_t swapoff;
    /* A switch asked of the process while it runs, as Linux's
     * TIF_NEED_RESCHED: by an interrupt it could not take it in, being
     * inside a system call, a fault or klog, or deferring the tick's switch
     * (`no_tick_switch`); or by a wake, a priority change or an affinity
     * move that queued a thread outranking it, or a wake that queued an
     * ordinary thread to run before it (`sched_wake_preempt`), perhaps
     * from another processor, whose interrupt then switches it in user mode
     * (`isr_local_router`). A call's exit, a fault's end and a service
     * point take it (`sched_take_preempt`), and `schedule` clears it at
     * each selection, as Linux's __schedule clears TIF_NEED_RESCHED
     * (kernel/sched/core.c:6707). */
    volatile uint32_t need_resched;
    /* 1 for a kernel thread, which an interrupt does not switch: its
     * request waits in `need_resched` for the thread's next sleep or
     * service point, as Linux without CONFIG_PREEMPTION switches a kernel
     * thread only where it calls schedule or cond_resched
     * (kernel/sched/core.c:7287, kernel/entry/common.c:356). Set by
     * `setup_process_stack`; the debug shell's test threads clear it, and
     * process 0 never has it. */
    uint32_t no_tick_switch;
    /* The buffer cache's list of the buffers this process holds, kept by
     * the cache so its hold rules are checked against them alone. */
    struct bbuf *bcache_held;
    /* The orders the operation of a file system under way has asked of the
     * buffer cache, and how many (`bcache_order_after`), cleared at its end
     * (`bcache_order_end`). */
    struct bcache_token bcache_tokens[BCACHE_TOKENS];
    uint32_t bcache_ntokens;
    /* Set by a wake from a sleep: a wait queue's (`sched_wake_blocked`), its
     * deadline's (`sched_wake_due`) or a signal's (`sched_wake_signal`).
     * The scheduler may prefer the process once at its next selection, an
     * interrupt switches to it within the current thread's slice
     * (`sched_tick`), and the flag clears when the scheduler selects the
     * process or the process blocks again. */
    uint32_t woken;
    /* A counted wait's wake counter, or NULL. The thread's own lock
     * (`pi_lock`) guards its lifetime and increments when an event or
     * deadline wakes it. */
    uint64_t *wait_wakeups;
    /* The switches away from it while it was blocked or stopped, and while
     * it could still run, counted by `schedule`: /proc's
     * voluntary_ctxt_switches and nonvoluntary_ctxt_switches, and getrusage. */
    unsigned long nvcsw;
    unsigned long nivcsw;
    /* Called with `sched_out_arg` by `schedule` at each switch away from
     * the process, with `preempted` 1 for one counted in `nivcsw`, which
     * leaves it able to run, and 0 for one counted in `nvcsw`, under the
     * run queues' lock with interrupts off and before the process stops
     * being current, as Linux's preempt notifier's sched_out: a vCPU's
     * thread sets it across KVM_RUN. It must neither sleep nor fault. NULL
     * for none. */
    void (*sched_out)(void *arg, int preempted);
    void *sched_out_arg;
    /* The scheduler's statistics of /proc/<pid>/schedstat, Linux's
     * sched_info, kept by `schedule`: the nanoseconds it waited ready on a
     * run queue for a processor, which KVM's steal time also reads, and the
     * times it was switched onto one. While `run_queued` is set it waits on
     * a queue since `queued_ns`, the monotonic clock in nanoseconds. */
    uint64_t run_delay;
    uint64_t queued_ns;
    unsigned long pcount;
    uint8_t run_queued;
    /* Whether its sleep is one no signal ends (`wq_wait_event_nointr`),
     * which /proc reports as the state D and counts as blocked; a kernel
     * thread's idle wait (`wq_wait_event_idle`) is not marked. */
    uint32_t uninterruptible;
    /* Whether that sleep ends on SIGKILL (`wq_wait_event_killable`), which
     * the hung-task detector does not report. */
    uint32_t killable;
    /* What the thread stalls on now, for pressure stall information
     * (mm/psi.h): PSI_TF_MEM while it reclaims or reads back its working
     * set, PSI_TF_IO while it waits for a disk. The thread changes it, and
     * a wake or a switch its PSI_TF_READY, under psi.c's lock. */
    uint32_t psi_flags;
    /* Its place among the threads that PSI_TF_MEM or PSI_TF_IO marks, for the
     * samples of the groups, under psi.c's lock. A thread ends outside every
     * stall, so none is freed while it is there. */
    struct process *psi_next, **psi_at;
    /* What its groups' pressure counts for the thread now (psi.c,
     * `psi_group_bits`), the group whose chain it is counted in and the number
     * of the sample of the groups that counted it, or the wake, the switch or
     * the stall's start or end that did since. Under psi.c's `groups_lock`. */
    uint32_t psi_group_bits;
    uint32_t psi_group_gen;
    const struct cgroup *psi_group_in;
    /* The frames charged while the thread's group or one above it was past its
     * memory.high or memory.swap.high, since the thread last returned to user
     * mode, whose penalty that return takes (WORK_MEMHIGH,
     * `mem_high_return`); the memory controller adds, the thread clears. */
    uint32_t memcg_high;
    /* The pages left of the thread's last charge batch, which the memory
     * controller judges against memory.high only when a charge takes a new
     * batch, as Linux's per-processor stock of charged pages; the thread's
     * own charges alone change it. */
    uint32_t memcg_stock;
    /* The memory controller's record of the thread's cgroup, which the
     * thread's own charges read under the controller's lock and a move to
     * another group replaces under it; NULL for the root's. */
    struct memcg *memcg;
    /* The memory group the thread reclaims for (`mem_reclaim_in`), whose
     * frames alone its scans may take, or NULL. */
    const struct mem_target *reclaim_for;
    /* The batch of the thread's reclaim whose unmaps wait for one flush
     * (`struct unmap_batch`, paging.h), or NULL. */
    struct unmap_batch *unmap_batch;
    /* The frame allocator refused this thread a user page since its last
     * page fault began: the fault is one of memory, not of the address. */
    uint32_t frame_refused;
    /* The frames the fault under way needs, as far as a group at its
     * memory.max has refused it: 0 before the first refusal, and one more with
     * each (`mem_oom_fault`). */
    uint32_t limit_needs;
    /* Those of them that are charged and not taken yet, and the id of the
     * group they are charged to. The fault takes them (`mem_charge`) and gives
     * back what it leaves (`mem_fault_end`), so none outlives it. */
    uint32_t kept_pages;
    int kept_group;
    /* The id of the group whose limit refused the frame for a page read back
     * from swap, when it was the last refusal (`mem_charge_swapin`), else 0:
     * the calling thread need not be in it. */
    int limit_group;
    /* LIMIT_REFUSED once a memory.max has refused the thread a frame, and
     * LIMIT_PASS while its frames are charged past the limit, for the rest of a
     * loop device's transfer whose group had nothing to give back
     * (`mem_limit_room`); LIMIT_NONE otherwise. */
    uint32_t limit_past;
    /* The refusals at a memory.max in a row, each with room made after it,
     * whose faults found the registers that `refused_regs` sums: those of one
     * instruction, or one access of the kernel's, that has not come to its end
     * since. 0 for none (`user_fault_done`). */
    uint32_t refused_row;
    uint32_t refused_regs;
    /* Nonzero while the fault under way reads its page of a file alone
     * (`disk_reads_round`): one that a memory.max refused, or another of an
     * instruction in such a row. */
    uint32_t reads_alone;
    /* Nonzero while a fault of the thread's own access to user memory in the
     * kernel is not to be resolved and ends the access, as under Linux's
     * pagefault_disable (`get_user_u32_nofault`, BUFFER_NOFAULT). */
    uint32_t user_nofault;
    /* Frames the thread may still take just above the reserve while those
     * frames are kept for threads that were refused one (`mem_may_take`):
     * a refusal sets it to FRAME_TURN, and each frame so taken uses one.
     * Only the thread itself reads or writes it. */
    uint32_t frame_turn;
    /* CALL_REFUSED when a frame was refused this thread at the reserve
     * (`mem_may_take`), or none was free for its user page, or its memory
     * group's limit refused one (`mem_charge`), or the kernel heap had no short
     * run of pages for it (`mem_heap_refused`), CALL_NO_FRAME when none was
     * free for a frame of the kernel's (`mem_no_frame`), and CALL_PAGE when the
     * page was one the call was to bring in (`paging_access`, `vm_populate`),
     * whichever came last since its system call's handler last began, or 0: a
     * call that then fails with ENOMEM waits for reclaim and runs again
     * (`mem_call_wait`), and may have put the error its program is told in the
     * end above the kind (`call_refused_as`). Only the thread itself reads or
     * writes it. */
    uint32_t call_refused;
    /* The pages in a row that the kernel heap last had no run of for this
     * thread, since its last page fault or its system call's handler began
     * (`mem_heap_refused`), 0 for none: a refusal is then one of the heap's
     * addresses, which the free frames say nothing of. */
    uint32_t heap_refused;
    /* The waits for the heap that the thread's system call began with the run
     * it was refused there, since the call began: a call that gives back what
     * it had as it fails, and needs more than is free (`heap_wait`). */
    uint32_t heap_tries;
    /* A device object or a file had no page for this thread's access, or a
     * page could not be read from its file or from swap, since its last page
     * fault began (`device_fault`, `file_fault`, `share_failed`,
     * `swap_fault`): the fault raises SIGBUS. */
    uint32_t bus_fault;
    /* A device object could not give the page yet since its last page fault
     * began (`device_fault`): a fault from user mode returns, so that the
     * thread's signals are handled, and the access runs again. */
    uint32_t fault_retry;
    /* The address space a `paging_access` of PAGING_ACCESS_KILLABLE reads
     * or writes, NULL outside one: a fault it resolves there takes the
     * regions' lock again killably after letting it go. `access_killed` is
     * set when SIGKILL ended such a take, which left the lock let go. */
    struct mm *access_mm;
    uint32_t access_killed;
    /* The regions' locks this thread holds (mm.h's `mmap_read_lock`): the
     * address space, NULL in a free slot, how many holds it counts, and
     * whether they are a writer's. Only the thread itself reads or writes
     * them. */
    struct mmap_hold {
        struct mm *mm;
        uint32_t depth;
        uint32_t write;
    } mmap_holds[2];
    /* Set by the thread's last put of a mapped file (`vm_file_put`), and
     * cleared by its `mm_reap`, which waits for the release. */
    int file_put;
    /* It waits, with its registers and floating-point state saved, for the
     * core another thread of its process writes (`core_park`). */
    uint32_t core_parked;
    /* The real-time interval timer, in nanoseconds since boot: the time its
     * SIGALRM is due at, 0 while it is not running, and the time between one
     * SIGALRM and the next, 0 for a single one, as Linux's `real_timer` and
     * `it_real_incr`. A periodic timer stops once its SIGALRM is posted,
     * keeping its interval, and runs again when a SIGALRM is taken
     * (`proc_alarm_taken`), at the first point of its grid after then, counted
     * from `alarm_last`, the time it was last due at. The function of
     * `alarm_timer` posts the SIGALRM. A fork starts with all zero, since the
     * child inherits no timer; an exec keeps them. Under a spinlock of
     * process.c. */
    struct hrtimer alarm_timer;
    uint64_t alarm_end;
    uint64_t alarm_interval;
    uint64_t alarm_last;
    /* The user address set_tid_address and CLONE_CHILD_CLEARTID name, whose
     * word is cleared and woken when the thread ends and another thread
     * shares the address space; 0 for none. */
    uintptr_t clear_child_tid;
    /* The siginfo of each pending signal, kept with its pending bit. */
    struct k_siginfo sig_info[KSIG_MAX + 1];
    /* The alternate signal stack sigaltstack set: its base and size, and
     * whether one is set. Inherited by fork, cleared by execve. */
    uintptr_t altstack_sp;
    unsigned long altstack_size;
    uint32_t altstack_on;
    /* The mask rt_sigsuspend, pselect6 or ppoll replaced for its wait, with
     * `sigmask_saved`: the frame of the handler the wait ended for saves it,
     * so sigreturn puts it back, and a return to user mode with no handler
     * puts it back at once. */
    uint64_t saved_sigmask;
    uint32_t sigmask_saved;
    /* Which of Linux's restart codes the interrupted call stands for, a
     * RESTART_ value: the dispatcher sets RESTART_SYS before each call, and
     * a call that Linux restarts otherwise sets another before it returns
     * EINTR. */
    uint8_t restart_kind;
    /* Set when the dispatcher turned the call's EINTR into a restart code,
     * cleared at the next entry and by `deliver_signals`, which counts it as
     * signal work, as Linux's TIF_SIGPENDING stays set until get_signal
     * runs: a call whose signal another thread took meanwhile then restarts,
     * and a code only a tracer wrote reaches the program. */
    uint8_t restart_due;
    /* What restart_syscall resumes: Linux's restart_block. */
    struct restart_block restart;
    /* The trap number, error code and fault address of the last processor
     * exception, for the signal frame's sigcontext. */
    uint32_t trap_nr;
    uint32_t trap_err;
    uintptr_t trap_addr;
    /* The pages this process's system calls copy their paths into, and which
     * of them a call is using now, bit i for page i: taken as a call first
     * needs more at once than the record has, and kept, so that a path costs
     * no frame after the first (fs/pathbuf.c). */
    char *path_bufs[PATH_BUFS];
    struct vfs_mount *path_mount[PATH_BUFS]; /* held proc mount of each path */
    void *path_node[PATH_BUFS];              /* starting proc inode, held with its mount */
    uint32_t path_prefix[PATH_BUFS];         /* prefix length plus one, or zero for a mount */
    uint32_t paths_on_mounts;                /* number of non-NULL path_mount entries */
    uint32_t path_cwd;   /* bit i: page i's start is the working directory (`path_buf_set_cwd`) */
    uint32_t path_alone; /* bit i: page i has the name alone (`path_buf_set_alone`) */
    uint32_t path_bufs_busy;
    /* A kernel buffer the user-copy checks take as user memory while a
     * descriptor-to-descriptor copy runs it through the read and write
     * paths (`user_window_open`); `uwin_len` 0 when none is open. */
    uintptr_t uwin_base;
    uint32_t uwin_len;
    /* CPU time in ticks. The timer adds the tick it interrupts to `utime`
     * when this thread was in user mode and to `stime` when it was in the
     * kernel, and a tick of an idle wait to neither, under `timer_lock` for a
     * thread of a process (`ptimer_cpu_tick`). A fork starts both at
     * zero; an exec keeps them. The reaped children's time is the thread
     * group's (`tgroup.h`). They are 64 bits wide, so they do not wrap, and
     * the i686 writes one in two halves, so a reader of another thread's
     * takes `timer_lock` (`thread_cpu_time`, `tgroup_cpu_time`). */
    uint64_t utime;
    uint64_t stime;
    /* This record's number, from a count of all records made since boot,
     * which no other record shares, as another thread may share `pid` once
     * the ids wrap or ns_last_pid gives it out again: a POSIX timer of a
     * thread's CPU clock keeps it to know its thread (`clock_cpu_target`),
     * and so does a pidfd (`pidfd.h`), as Linux's keep the struct pid. It
     * belongs to the id's lifetime, not to the record, so an exec by a
     * thread that does not lead its process exchanges it with the ids
     * (`proc_exchange_pids`). */
    uint64_t serial;
    /* The page faults this thread took, getrusage's ru_minflt and ru_majflt:
     * each page a fault, or the kernel's own touch of user memory, backed or
     * copied for it, and of those the pages of a file mapping the file cache
     * did not hold, which were read through the file system. A fork starts
     * both at zero; an exec keeps them. */
    unsigned long min_flt;
    unsigned long maj_flt;
    /* The tick this thread was made at, which its /proc stat file gives as
     * its start time; an exec keeps it. */
    uint64_t start_ticks;
    /* The nice value `setpriority` keeps, -20 to 19; fork passes it on and
     * exec keeps it. The scheduler does not read it. */
    int32_t nice;
    /* The I/O priority `ioprio_set` keeps, its class << 13 | its level, as
     * Linux encodes it; fork passes it on and exec keeps it. No disk queue
     * reads it. */
    uint16_t ioprio;
    /* What prctl keeps. The signal posted to this process when its parent
     * exits, 0 for none: a fork does not pass it on, and it is cleared when
     * an exec or an identity call moves the effective ids and by an exec
     * that runs with ids its caller lacks. Whether the process and its
     * descendants may gain no privilege, which a fork passes on and nothing
     * clears, and under which exec ignores set-id bits. Whether the process
     * is dumpable is its address space's (`mm.h`). */
    uint32_t pdeath_signal;
    uint32_t no_new_privs;
    /* Set while a parent that made this process with CLONE_VFORK waits for
     * it to call execve or end; cleared, and the parent woken, at the one or
     * the other (`proc_vfork_release`). */
    uint32_t vfork_waiting;
    /* The thread group (tgroup.h) and its id, the leader's `pid`, which is
     * the process id getpid reports; `pid` is this thread's id. */
    struct tgroup *tg;
    uint32_t tgid;
    /* The robust futex list set_robust_list names, walked at the thread's
     * end, and its length; 0 for none. `compat_robust_list` is the list an
     * i386 call names on x86-64, of 32-bit entries, which Linux keeps beside
     * the native one, so that a thread running both kinds of code has
     * both; 0 for none, and on i686 always. */
    uintptr_t robust_list;
    uint32_t robust_len;
    uintptr_t compat_robust_list;
    /* The memory policy set_mempolicy gave the thread (mm/mempolicy.c),
     * with a reference, or NULL for the default. A fork and a new thread
     * take the caller's (`fork_ids`), an exec keeps it, and the thread's
     * end drops it (`mm_drop`). Changed under `task_lock`, which numa_maps
     * takes to read another thread's. */
    struct vm_policy *mempolicy;
    /* rseq(2) (rseq.c): the address of the area the thread registered, 0
     * for none, its length and its signature; the events that abort a
     * critical section, RSEQ_EVENT_ bits, set since a return to user mode
     * last took them; and whether the next return to user mode must look
     * at the area. A fork passes the registration on, a thread and an exec
     * start without one. The thread itself writes the first three;
     * another's membarrier(2) sets an event and then the notice, whenever
     * the thread's return takes the notice and then the events. */
    uintptr_t rseq;
    uint32_t rseq_len;
    uint32_t rseq_sig;
    volatile unsigned int rseq_event;
    volatile uint32_t rseq_notify;
    /* Base policy and real-time priority, 1 to 99 for FIFO/RR, otherwise 0.
     * Inherited priority is separate so queries and fork see the base. */
    uint8_t sched_policy;
    uint8_t sched_reset;
    uint8_t rt_priority;
    uint8_t pi_priority;
    uint8_t ready_rt;      /* the queued entry counts in its queue's rt_count */
    uint8_t sched_yielded; /* go behind its real-time peers at the next selection */
    /* 0 live, 1 releasing futexes, 2 released, Linux's futex_state; set to 1
     * under `pi_lock`, in one hold of which a PI operation asks for it and
     * makes the thread an owner (`pi_attach_owner`, futex.c). */
    uint8_t futex_exit_state;
    /* Priority inheritance (pi_mutex.h), under the thread's `pi_lock`: the
     * mutexes it owns, the first waiter of each by its priority, the highest
     * of which is `pi_priority`, and its own wait for a mutex, or NULL. */
    struct pi_mutex *pi_held;
    struct rb_root_cached pi_waiters;
    struct pi_waiter *pi_blocked;
    /* The ticks a SCHED_RR thread has run of its slice, which it keeps
     * across a preemption and a sleep, as Linux's rt.time_slice counts
     * down; 0 at fork, and again once the slice has run out
     * (`sched_tick`). */
    uint32_t rr_used;
    /* Set while a suspend to idle holds the ordinary thread off its fair
     * queue, on the scheduler's list linked by `held_next`. */
    uint8_t sched_held;
    struct process *held_next;
    /* SCHED_DEADLINE's runtime, deadline and period in nanoseconds, the
     * period never 0, and its flags SCHED_FLAG_RECLAIM and
     * SCHED_FLAG_DL_OVERRUN, as sched_setattr last set them; meaningful
     * while sched_policy is SCHED_DEADLINE. */
    uint64_t dl_runtime;
    uint64_t dl_deadline;
    uint64_t dl_period;
    uint32_t dl_flags;
    /* The slice an ordinary thread asked for in sched_setattr's
     * sched_runtime, in nanoseconds, 100000 to 100000000, or 0 for the
     * default one; sched_getattr reports it, and the scheduler, whose slice
     * is a tick, does not read it. A fork passes it on. */
    uint32_t sched_slice;
    /* The fair class's entity of an ordinary thread (fair.h), and the group
     * whose queues it joins, its autogroup's (autogroup.c) or NULL for the
     * root group. Both change under the thread's `pi_lock` and
     * `sched_lock`. */
    struct sched_entity se;
    struct task_group *sched_task_group;
    /* The group the CPU controller puts the thread's entity in, which
     * comes before its autogroup's, or NULL for none (proc/controllers/
     * cpu.c); it changes under the same two locks (`tg_set_cgroup`). */
    struct task_group *cgroup_task_group;
    /* 1 while the thread's cgroup is frozen, which the freezer sets and
     * clears under `css_set_lock` (freezer.c); 1 while its group has used
     * the CPU time cpu.max gives it in the period, set and cleared under
     * `sched_lock` (cpu.c). Either keeps the thread out of user mode, in
     * the controllers' park at its return (`deliver_signals`). Each is a
     * byte of its own, so that neither writer needs an atomic operation. */
    volatile uint8_t cgroup_freeze;
    volatile uint8_t cgroup_throttle;
    /* 1 while the thread waits in the freezer's park (freezer.c). */
    volatile uint8_t cgroup_parked;
    /* 1 once the thread's end has taken it off the count of its cgroup,
     * whose lists show it until then (`cgroup_counted`); set in the same
     * hold of `css_set_lock` as the count. */
    volatile uint8_t cgroup_left;
    /* The set of cgroups the thread is in, which proc/cgroup/ keeps through
     * its hooks (proc_hooks.h); NULL until that part sets it, as in a
     * record a fork has just built. */
    struct css_set *cgroups;
    /* Set once this thread has been through the stop in effect in its
     * process, which a tracer may then have resumed it from; cleared when
     * the process continues. */
    uint32_t stop_seen;
    /* Set as this thread takes a signal, and cleared by a SIGCONT for its
     * process, so that the stop of a signal taken before the SIGCONT is not
     * made after it (`sig_group_stop`): Linux's JOBCTL_STOP_DEQUEUED. Under
     * the signal state's lock. */
    uint32_t stop_due;
    /* ptrace (ptrace.h): the PT_ flags; the tracer's process id; the options
     * PTRACE_SETOPTIONS set; the wait status of the ptrace stop the thread is
     * in, 0 when it is in none; whether the tracer's wait reported that
     * stop; the signal the tracer resumes it with; the message
     * PTRACE_GETEVENTMSG reads; the siginfo of the stop and its si_signo,
     * the stop's or the one PTRACE_SETSIGINFO gave; the system call a
     * stop is in, -1 for none; whether the tracer has seen the process end;
     * and the debug registers DR0 to DR7 as the tracer set them, DR6 as the
     * last debug exception left it. `tracer` is changed by proc_set_tracer.
     * A stop sets `ptrace_status` and clears `ptrace_reported` under the
     * signal state's lock (`ptrace_stop`), under which the tracer's
     * wait reads them and sets `ptrace_reported`. */
    uint32_t ptrace;
    uint32_t tracer;
    uint32_t ptrace_opts;
    uint32_t ptrace_status;
    uint32_t ptrace_reported;
    int32_t ptrace_signo;
    uint32_t ptrace_msg;
    struct k_siginfo ptrace_info;
    int32_t ptrace_info_signo;
    int32_t orig_nr;
    uint32_t ptrace_exit_seen;
    uintptr_t debugreg[8];
    /* The execution domain and its flags personality(2) keeps; fork passes
     * it on and exec keeps it. */
    uint32_t persona;
    /* The descriptors of its shared table the current call has looked up
     * or reserved, which a close by another sharer leaves in place until
     * the call ends (`fd_holds_release`): a map from the heap, NULL until
     * the thread first shares a table, and as wide as the table, which
     * replaces every sharer's map with a wider one before it grows
     * (`struct fd_hold_map`, fs/fd.h). Only the thread sets and clears its
     * bits, and it does so without the table's lock. `fd_holding` is one
     * more than the highest word with a bit set, written by the thread
     * alone before it sets the bit. */
    struct fd_hold_map *volatile fd_held;
    int fd_holding;
    /* The next sharer of its descriptor table (`fd_table_t.sharers`),
     * which changes under the table's lock. */
    struct process *fd_sharer_next;
    /* The entries dup2 replaced while the current call held them, which
     * the call keeps until it ends (`fd_gone_claim`, fs/fd.c): pushed by
     * the replacing thread under the table's lock and taken off only by
     * the thread itself. NULL when there are none. */
    struct fd_gone_hold *fd_gone;
    /* Set under its table's lock by a dup2 of another sharer that found
     * the descriptor it replaces held by this thread's call when it counted
     * the holds, and cleared there when it moves them (`gone_make`,
     * fs/fd.c), so that it moves only the holds it counted. */
    int fd_dup_counted;
    /* Set by a wake of a queue a `poll_wait` of the thread has a record
     * on, and cleared by the wait before each scan, as Linux's
     * `poll_wqueues.triggered` (fs/select.c:208-258): a wait whose scan
     * found nothing sleeps only while it is clear. */
    volatile int poll_woken;
    /* The system call filters seccomp(2) installed, newest first, which the
     * thread shares with the threads and children that inherit them, and
     * the mode, SECCOMP_MODE_ (seccomp.h); a fork passes both on and an
     * exec keeps them. */
    struct seccomp_filter *seccomp;
    uint32_t seccomp_mode;
    /* The namespaces (ns.h) but the user namespace, which is the
     * credentials': its PID namespace, NULL for the first, its numbers in
     * each PID namespace it is in below the first, by level, and the set of
     * its other namespaces, NULL for the first set. A fork passes them on
     * (`ns_fork`). Below the first PID namespace, `pid_keep` is the memory,
     * taken at the fork, that keeps its numbers after it is reaped while a
     * group or a session has its ID (ns.c). */
    struct pidns *pidns;
    uint32_t nspid[NS_LEVELS];
    /* Its place in the tree of each PID namespace it is in, by level, the
     * first's at 0 (`struct pidns`), while it has a number there. */
    struct rb_node pid_order[NS_LEVELS];
    struct pid_held *pid_keep;
    struct nsset *nsset;
    /* The thread has ended and let go of `nsset` (`ns_exit`), so that no
     * reader takes the first set, which NULL stands for, for its own. */
    uint32_t ns_left;

    /* The processor whose run queue the process is on, which is the one it
     * runs on while it runs (it is that processor's `current`) and the one
     * it last ran on after; and the processors it may run on, a bit for each,
     * as sched_setaffinity(2) sets them and a fork passes them on (sched.c). */
    int cpu;
    uint64_t affinity;
    /* 1 from its selection until the switch away from it has saved its
     * registers, as Linux's `on_cpu`: set by the processor that switches to
     * it, cleared with a release store by the next thread's tail on the
     * same processor (`schedule_tail`). Its stack is in use while it is 1,
     * so no other processor runs the thread. */
    volatile unsigned int on_cpu;
    /* The thread has ended and makes its last switch (`proc_task_dead`),
     * whose tail drops the processor's reference to the record, as for
     * Linux's TASK_DEAD. */
    volatile uint32_t task_dead;
    /* What a kernel thread runs after its first switch's tail
     * (`setup_process_stack`). */
    void (*kthread_entry)(void);
    void *kthread_data; /* what `kthread_create_data` was given for it */
    /* Ready-list links, owned by sched.c; current and idle tasks are absent. */
    struct process *ready_prev, *ready_next;
    int ready_linked;
    /* Index links, owned by process.c under `tasklist_lock`: by pid,
     * by process group and by session (`proc_share_group`), and by parent
     * of a leader and by tracer (`proc_set_parent`, `proc_set_tracer`),
     * which a record whose key is 0 is not in. */
    struct process *pid_next;
    struct process *pgid_next;
    struct process *sid_next;
    struct proc_link ppid_link;
    struct proc_link tracer_link;
    struct proc_link group_link; /* in tg->threads */
    struct proc_user_count *user_count;
    /* The waits for the disk this thread has finished in the block layer,
     * modulo 2^32, which a sleeping lock compares across a hold to tell
     * whether the hold crossed one (fs/sleeplock.h); and the file locks it
     * holds, a node's and a mount's allocator lock, with its open handles on a
     * journal (fs/ext2_tx.c), under which the buffer cache and the name cache
     * must not enter a file system (fs/vfs.h's `vfs_ns_held_by_caller`); and
     * the bytes it has written to ext2 files since it last had to write the
     * cache back (`em_balance`), and the block device of a write-back it owes
     * once the changes of what a path names it is inside end, or NULL
     * (fs/walkseq.h, `vfs_seq_end`), and the holds of a file's lock that put
     * it off too (`writeback_put_off`). */
    uint32_t disk_waits;
    int file_locks;
    int ns_locks; /* distinct mount namespace locks this thread holds */
    uint32_t fs_written;
    void *fs_writeback;
    uint32_t fs_put_off;
    /* The ext2 mount whose allocator this thread plans for, or NULL: a read
     * of a block the cache lacks then answers -EAGAIN and leaves the block
     * in `fs_missed`, for the thread to fetch with its locks let go
     * (fs/ext2_meta.c's `volume_get`). Kept by the thread, so that plans in
     * two groups of one mount run at once. */
    void *fs_plan;
    uint64_t fs_missed;
    /* The handles this thread has open on the journals of ext3 and ext4
     * mounts, the innermost first, one a mount, each on the stack of the call
     * that opened it (fs/ext2_tx.c), as Linux keeps `journal_info`. */
    struct ext2_tx *fs_tx;
    /* The loop devices' transfers this thread runs in its own call
     * (block/loop.c), each a write the device owes the cache above it: while
     * above 0, a file system under the device finishes a write that a pending
     * SIGKILL would end (fs/ext2_batch.c's `ext2_write_killed`) and gives it
     * the blocks it reserves for root (fs/ext2_alloc.c's
     * `ext2_may_use_reserved`), and the name cache's deferred puts wait for
     * another caller (`dcache_drain`), as Linux's loop runs its transfers on
     * a worker that no signal reaches, that has the kernel's rights and that
     * runs none of the submitter's work. */
    uint32_t device_io;
    /* The name of the function its last sleep began in, a static string,
     * set before each block: /proc/PID/wchan gives it while the thread is
     * PROC_BLOCKED, and reads nothing from it in any other state. */
    const char *wchan;
    /* The switches the hung-task detector last saw, `nvcsw` + `nivcsw`,
     * and the tick it saw them change at (watchdog.c), as Linux's
     * last_switch_count and last_switch_time. */
    unsigned long last_switch_count;
    uint64_t last_switch_time;
    /* The mark of signal work for this thread, as Linux's TIF_SIGPENDING:
     * set, under `sig_lock`, whenever a signal it does not block, a stop or a
     * freeze waits for it. A post marks only the thread it chose; only the
     * thread itself clears the mark, when it changes its mask, takes signals
     * or ends a stop (`signal_recalc`). A wait reads it without a lock
     * (`signal_pending`). */
    uint32_t sig_woken;
    /* With `wakeup_tick` counted to an absolute time of real time, the
     * clock's step count it was counted at (`rtc_step_count`), else 0: a
     * step of the clock, by a setting or a leap second, wakes the sleep
     * (`proc_clock_look`), so that it counts its tick again. */
    uint32_t rt_steps;
    /* With `wakeup_tick`, the time of the monotonic clock in nanoseconds
     * since boot at which the sleep ends, or 0 for a sleep that ends at
     * its tick; `sleep_timer` makes it ready then. */
    int64_t wakeup_ns;
    /* The `wakeup_ns` the monotonic clock was found to have reached, by the
     * timer that woke the sleep or by the sleeper, with no step
     * of real time since `rt_steps`; 0 for none. It is the expiry of
     * Linux's hrtimer, whose callback clears the sleeper's task
     * (`hrtimer_wakeup`, kernel/time/hrtimer.c), and a wait keeps it across
     * a later step of the clock. The wait clears it before it sleeps, and
     * it changes, as do `wakeup_ns` and `rt_steps`, only under the
     * thread's own lock or by the thread itself (`proc_wait_set`). */
    int64_t wakeup_fired;
    /* How late, in nanoseconds, a nanosleep may end past the time it asks
     * for, which it then ends at, as Linux's hrtimer fires at the latest
     * expiry of its range (`hrtimer_set_expires_range_ns`); 0 under a
     * real-time or deadline policy. `default_timer_slack_ns` is what
     * PR_SET_TIMERSLACK with 0, or a return to an ordinary policy, gives
     * back: the parent's slack at fork, as Linux's copy_process sets it. */
    uint64_t timer_slack_ns;
    uint64_t default_timer_slack_ns;
    /* Nonzero while a fault from user mode runs with interrupts on; the
     * tick then leaves its switch for the fault's end, as in a system call
     * (`sched_preempt`). */
    volatile uint32_t in_fault;
    /* The work its next system call entry or return to user mode has, a
     * WORK_ bit each, as Linux's thread flags: set by whoever makes the work,
     * from any processor (`proc_work_set`), and cleared only by the thread
     * itself at that return, before it tests what each bit stands for. */
    volatile unsigned int work;
    /* The processor on whose loopback backlog its datagrams wait, for
     * WORK_LOOP: its own to change, with interrupts off (network/ip/ip.c). */
    int loop_cpu;
    /* The references that keep the record in the heap, changed by atomic
     * operations alone: one that the list holds from the record's
     * publication until `free_process`; one of the processor that runs a
     * thread which ends, from before it can be reaped until its last switch
     * is done (`proc_task_dead`); and one for each holder that
     * `get_process_ref` or `proc_ref_get` gave one. The last
     * `proc_ref_put` frees the record, its kernel stack, its floating-point
     * area and its hold on its thread group a grace period later, through
     * `rcu`, as Linux 6.12's put_task_struct and delayed_put_task_struct do.
     * A record whose count is 0 is being freed, and no lookup takes it. */
    volatile unsigned int refs;
    struct rcu_head rcu;
    /* The timer that ends this thread's timed wait, in the tree of the
     * processor it blocked on, and whether it was started for the wait and not
     * stopped since (`proc_timer_update`); under the run queues' lock. */
    struct hrtimer sleep_timer;
    int sleep_timed;
    /* The record's lock (`task_lock`), over the pointers `mm`, with
     * `space_root` and `page_dir`, `fds`, `fs` and `nsset`. */
    struct spinlock alloc_lock;
    /* The thread's own lock, Linux's `pi_lock`. A wake tests `state` and
     * makes the thread ready under it, so that of several wakes one does,
     * and it covers `wait_wakeups`, the timed wait that the thread's timer
     * ends (`wakeup_tick`, `wakeup_ns`, `rt_steps`, `wakeup_fired`), and
     * what the thread owns and waits for with priority inheritance.
     * What changes only under it and the run queues' lock both, the policy,
     * the priorities, the nice value, the slice, the affinity and the
     * groups, is still under either (`sched_thread_lock`). The thread
     * itself sets PROC_BLOCKED and PROC_RUNNING with neither, and
     * PROC_STOPPED and PROC_ZOMBIE under this one
     * (`sched_set_special_state`). It is taken with interrupts off, before
     * the run queues' lock, and never while another thread's is held. */
    struct spinlock pi_lock;
    /* The next thread on the list of wakes to come that this one is on, or
     * WAKE_LIST_END, and NULL on none (`sched_wake_list_add`), Linux's
     * `wake_q`. */
    struct process *volatile wake_next;
    /* The network namespace lent to the thread for a call (`net_ns_lend`,
     * network/driver/netdev.h), or NULL: a netlink socket's, while the thread
     * writes a request on it. Its own to read and change. */
    struct netns *net_lent;
#ifdef RACH2_LOCKDEP
    /* The sleeping locks this thread holds, which it keeps across its
     * sleeps, for the lock-order checker (lib/lockdep.c); its spinlocks are
     * its processor's (`percpu.lockdep_spin`). */
    struct lockdep_held lockdep;
    /* The subclass of the next sleeping lock this thread takes, 0 after it:
     * a rename's second directory and its children, of one class with the
     * first (`sleep_lock_subclass`). */
    unsigned int lockdep_subclass;
#endif
};

typedef struct process process_t;

/**
 * Take the record's lock of `p`, with interrupts off, and return the flags
 * for `task_unlock`. It guards the pointers from the record to what the
 * thread shares with others: its address space, descriptor table,
 * directories and set of namespaces, as Linux's task_lock guards them
 * (include/linux/sched/task.h). Whoever changes one takes it, the thread
 * itself too, and drops the old object's count after it has let the lock go,
 * since the last put may sleep. The thread reads its own pointers without
 * it. Any other reader takes it, and what it goes on to use without the lock
 * it counts under it (`proc_get_mm`). It is taken inside the process list's
 * lock and outside a descriptor table's and a `fs_struct`'s (the lock order
 * in Readme.md). An unsigned long has a pointer's width in the host tests of
 * 32-bit code too, whose uintptr_t has not.
 */
static __inline__ uint32_t task_lock(const process_t *p)
{
    return spin_lock_irqsave(&((process_t *)(unsigned long)p)->alloc_lock);
}

/** Give back the record's lock of `p`, with the flags `task_lock` gave. */
static __inline__ void task_unlock(const process_t *p, uint32_t flags)
{
    spin_unlock_irqrestore(&((process_t *)(unsigned long)p)->alloc_lock, flags);
}

/* `in_syscall` in a system call's body, from the dispatcher's entry to its
 * exit (`_syscall_handler`), by which a sample of debugfs's profile names the
 * call; other work that a timer must not preempt sets 1. */
#define PROC_IN_CALL 2u

/*
 * The bits of a thread's `work`. A bit says that what it stands for may be
 * there, never that it is: whoever makes the work first makes it (sets the
 * signal flag, the request, the record) and then sets the bit, and the
 * thread clears its bits and then tests what they stand for, so a bit set
 * between the two stays for the next return. A system call's entry tests
 * WORK_ENTRY once and a return to user mode WORK_EXIT once, as Linux's
 * entry tests its syscall work word and its exit its thread flags
 * (include/linux/entry-common.h:190-202, 326-328).
 *
 * WORK_SIGNAL: signal work, `sig_woken`, a call to restart, a mask to put
 * back, a group stop or a stop a tracer asked for (`signal_return_work`).
 * WORK_RESCHED: `need_resched`. WORK_TRACE: a tracer's PT_SYSCALL or
 * PT_STEP, whose stops a call takes. WORK_SECCOMP: a seccomp filter, which
 * judges each call. WORK_RSEQ: `rseq_notify`. WORK_LOOP: datagrams the
 * thread put on the loopback backlog, delivered at its return to user mode.
 * WORK_DEBUGREG: the processor's debug registers may not be the thread's.
 * WORK_WAKETIME: a timed wake's record to finish (waketime.h).
 * WORK_MEMHIGH: charges past memory.high to reclaim for and sleep off
 * (`memcg_high`, `mem_high_return`). WORK_RCU: a callback of RCU queued on a
 * processor that has too many, which the thread sees to (`rcu_relieve`).
 */
#define WORK_SIGNAL   0x01u
#define WORK_RESCHED  0x02u
#define WORK_TRACE    0x04u
#define WORK_SECCOMP  0x08u
#define WORK_RSEQ     0x10u
#define WORK_LOOP     0x20u
#define WORK_DEBUGREG 0x40u
#define WORK_WAKETIME 0x80u
#define WORK_MEMHIGH  0x100u
#define WORK_RCU      0x200u
#define WORK_ENTRY    (WORK_TRACE | WORK_SECCOMP)
#define WORK_EXIT                                                                      \
    (WORK_SIGNAL | WORK_RESCHED | WORK_TRACE | WORK_RSEQ | WORK_LOOP | WORK_DEBUGREG | \
     WORK_WAKETIME | WORK_MEMHIGH | WORK_RCU)

/** Set the work `bits` on thread `t`, after the work they stand for is
 * made, from any processor and in any context; a NULL `t` is no one's. A
 * full barrier. A host test, which links no arch_atomic_cmpxchg, has the
 * compiler's own atomics. */
static __inline__ void proc_work_set(process_t *t, unsigned int bits)
{
#ifndef RACH2_HOSTTEST
    unsigned int old;
#endif

    if (!t) {
        return;
    }
#ifdef RACH2_HOSTTEST
    (void)__sync_fetch_and_or(&t->work, bits);
#else
    do {
        old = t->work;
    } while (arch_atomic_cmpxchg(&t->work, old, old | bits) != old);
#endif
}

/** Clear the work `bits` of the current thread `t` and return those of them
 * that were set; a full barrier, so that the tests of the work that
 * follow see what a setter made before its bit. */
static __inline__ unsigned int proc_work_take(process_t *t, unsigned int bits)
{
#ifdef RACH2_HOSTTEST
    return __sync_fetch_and_and(&t->work, ~bits) & bits;
#else
    unsigned int old;

    do {
        old = t->work;
    } while ((old & bits) != 0 && arch_atomic_cmpxchg(&t->work, old, old & ~bits) != old);
    return old & bits;
#endif
}

/* The published records, oldest first (`proc_for_each`). */
extern process_t *proc_list;

/** Walk every published record, oldest first, each in turn in `p`, as
 * Linux's `for_each_process_thread` does: under the list lock, or in a read
 * section of RCU, which must not sleep (lib/rcu.h). A record that leaves the
 * list keeps its link to the next for a grace period, so a read section goes
 * on past it, and may pass over a record published meanwhile. What a record
 * points to has locks of its own (`task_lock`). A walk that must sleep at a
 * record holds it (`proc_ref_get`) and looks for its place again. */
#define proc_for_each(p) for ((p) = proc_list; (p) != NULL; (p) = (p)->next)

/* Process 0, the record the boot and the debug shell run as; each
 * processor's idle task (smp.c) is another record, off the list. Unlike a
 * kernel thread, process 0 takes the tick's switch (`no_tick_switch` 0),
 * for the shell's tests of preemption, which it runs. */
extern process_t *proc_idle;

/* The ids a PID namespace gives out are below `pid_max`, which
 * /proc/sys/kernel/pid_max sets from PID_MAX_MIN to PID_MAX_LIMIT, as
 * Linux 6.12's kernel/pid.c has it; the largest is kept in the positive
 * int range, since the /proc path layer has a pid as an int. An allocator
 * that has given out ids above RESERVED_PIDS starts again from it, not
 * from 1, after reaching pid_max. */
#define PID_MAX_LIMIT 2000000000
#define RESERVED_PIDS 300
#define PID_MAX_MIN   (RESERVED_PIDS + 1)
extern int pid_max;

/** The last process ID given out, 0 before the first. */
uint32_t proc_last_pid(void);

/** Make `pid` the last process ID given out, so that the next new record
 * takes the first free one above it, as a write of Linux's
 * /proc/sys/kernel/ns_last_pid in the first PID namespace sets its
 * allocator's cursor. */
void proc_set_last_pid(uint32_t pid);

/*
 * The list lock, Linux 6.12's tasklist_lock: it covers `proc_list`, the
 * pid index, the indexes by process group, by session, by parent and by
 * tracer, the tree of each PID namespace's numbers, each thread group's
 * list of its threads, and the numbers of processes: the next one, those in
 * the PID namespaces and those kept for a group or a session (ns.h). Every
 * change of them, a record's publication and its free, a change of parent,
 * tracer, group or session, and the exchange of ids at exec, is made under
 * this lock as a writer, and a walk holds it as a reader or, for the list,
 * the pid index and a group's threads, is in a read section of RCU.
 * It is held with interrupts off, for a walk or a change that does not
 * sleep. It comes before `sig_lock`, the timer
 * list's lock and the threads' own locks. Readers exclude each other as
 * writers do, so a reader must not take it again or call a function that
 * changes what it covers.
 */

/** Walk the threads of the process `group`, oldest first, each in turn in
 * `t`. The caller holds the list lock or the signal state's lock, both of
 * which a change of the list takes, as Linux's changes of `thread_head` hold
 * `tasklist_lock` and `siglock` (kernel/fork.c, copy_process; kernel/exit.c,
 * __unhash_process); or it is in a read section of RCU, as Linux's
 * `for_each_thread` may be, and may then miss a thread that joins meanwhile. */
#define tgroup_for_each(t, group) \
    for ((t) = (group)->threads; (t) != NULL; (t) = (t)->group_link.next)

/** Walk every record whose process group is `id`, a thread's as well as a
 * leader's, a record being built and a zombie, newest first, each in turn
 * in `p`, as Linux's `do_each_pid_task` walks a group's processes. The
 * caller holds the list lock. */
#define pgrp_for_each(p, id) \
    for ((p) = proc_group_member((id), NULL); (p) != NULL; (p) = proc_group_member((id), (p)))

/** Take the list lock as a reader, with interrupts off: the flags for
 * `tasklist_read_unlock`. */
uint32_t tasklist_read_lock(void);

/** Let the list lock go as a reader and put back the interrupt flag. */
void tasklist_read_unlock(uint32_t flags);

/** Take the list lock as a writer, with interrupts off: the flags for
 * `tasklist_write_unlock`. */
uint32_t tasklist_write_lock(void);

/** Let the list lock go as a writer and put back the interrupt flag. */
void tasklist_write_unlock(uint32_t flags);

/** Give the new record `p` the session and the process group that `with` has,
 * with the group's serial and, for a new process, whether it left the
 * session's terminal, keeping the index by group and by session
 * (`proc_group_held`). They are read in the hold of the list lock that sets
 * them, as Linux's copy_process joins the child to the parent's under
 * `tasklist_lock`: another thread of `with`'s process may call setpgid or
 * setsid meanwhile, and a thread given what was read before that would keep
 * the old group (`proc_set_group_all`). */
void proc_share_group(process_t *p, const process_t *with);

/** Give every thread of the process `tg` the session `sid` and the process
 * group `pgid` with the group's `serial` (`pgrp_serial`). The caller holds
 * the list lock to write, since it judged the change, so that a walk of a
 * group finds the whole process in it or none. */
void proc_set_group_all(struct tgroup *tg, uint32_t sid, uint32_t pgid, uint64_t serial);

/** The record of the process group `pgid` that follows `after` in the index
 * by group, or its first for NULL (`pgrp_for_each`); NULL when there is no
 * more. The caller holds the list lock. */
process_t *proc_group_member(uint32_t pgid, const process_t *after);

/** Make `ppid` the parent of the record `p`, keeping the index by parent
 * that a wait walks (`proc_children`). It takes the list lock. */
void proc_set_parent(process_t *p, uint32_t ppid);

/** Give the record `p` the parent that `with` has, read in the hold of the
 * list lock that sets it, as Linux's copy_process reads `real_parent` under
 * `tasklist_lock`: the parent's end moves its children to init in one hold of
 * that lock (`reparent_children`), and a number read before it would make `p`
 * the child of a process that is gone. */
void proc_share_parent(process_t *p, const process_t *with);

/** Make the process `tgid` the tracer of the record `p`, 0 for none,
 * keeping the index by tracer that a wait walks (`proc_tracees`). The caller
 * holds the list lock to write, and changes `ptrace` in the same hold. */
void proc_set_tracer(process_t *p, uint32_t tgid);

/** The first record of the chain that holds every process leader whose
 * parent is `ppid`, NULL when there is none; the chain, followed by
 * `ppid_link.next`, holds them in the order each took that parent, among
 * records of other parents, which the caller passes over. As Linux's
 * `children` list, it lets a wait look at its own children alone. `ppid` 0
 * has no chain. The caller holds the list lock, and the chain is valid until
 * it is let go or a record changes parent or is freed. */
process_t *proc_children(uint32_t ppid);

/** The first record of the chain that holds every record the process
 * `tgid` traces, as `proc_children` gives the children, followed by
 * `tracer_link.next`; Linux's `ptraced` list. */
process_t *proc_tracees(uint32_t tgid);

/** Whether a record in a state other than PROC_UNUSED, or in any when
 * `unused` is nonzero, has `id` as its process group, or as its session when
 * `sessions` is nonzero. Records still being built are PROC_UNUSED. The
 * caller holds the list lock. */
int proc_group_held(uint32_t id, int sessions, int unused);

/** The records published and not yet freed, each thread's, those being built
 * and the zombies among them, as Linux's `nr_threads` counts its tasks; a
 * count that may change as it is read. */
uint32_t proc_records(void);

/* The running process, `current_proc`, is the running processor's
 * (percpu.h). */

/** Whether this processor's current process is inside a system call; no
 * for the idle process, a kernel thread and no process at all. The ATA
 * driver's wait, reclaim's writeback and the read of a USB stick's table
 * sleep only inside a call. */
int proc_in_syscall(void);

/** Empty the process list, with no current process on this processor, and
 * panic when `arch_context_check` finds that a record the architecture's
 * assembly reads at fixed offsets, the process's on i686 and the
 * processor's on x86-64, has another layout. */
void init_proc(void);

/** Restart pid numbering at 1, for the boot that is about to start init. */
void proc_reclaim_boot_pids(void);

/** A new record from the heap, at the end of the list and READY: the next
 * pid not in use, below `pid_max`, the leader of a thread group, a session
 * and a process group of its own, the default limits, a descriptor table
 * with the standard descriptions, the working directory /, the umask 022,
 * every processor in its affinity, and this processor as its last CPU.
 * The caller builds its context, then calls sched_make_ready to enqueue it
 * or makes it current directly. NULL when the heap has no room for it or
 * one of its parts. Each record counts once
 * in `process_forks_since_boot`. */
process_t *alloc_process(void);

/** Allocate a child being built, with no descriptor table or stdio.
 * parent supplies the real uid, its group when thread is nonzero, and its
 * directories when share_fs is nonzero. A shared group gains a reference but no
 * live thread until fork_attach commits the child. The caller installs shared
 * or copied files and completes its context before making it ready;
 * free_process unwinds an unfinished record. NULL with `*error` -EAGAIN when
 * every id below `pid_max` is in use, as Linux's alloc_pid returns, or -ENOMEM
 * on allocation failure. */
process_t *alloc_process_fork(const process_t *parent, int thread, int share_fs, int32_t *error);

/** A zeroed kernel stack of KERNEL_STACK_SIZE bytes with an unmapped guard
 * page below it, returning its base, whose stack top is `base +
 * KERNEL_STACK_SIZE`; 0 when the heap has none. Defined in syscall_proc.c. */
uintptr_t kstack_alloc(void);

/** Give back the stack of `kstack_alloc` whose top is `top`, with its guard
 * page. A `top` of 0 and the boot stack's are ignored. A stack that a record
 * names goes with the record (`proc_ref_put`). Does not sleep. Defined in
 * syscall_proc.c. */
void kstack_free(uintptr_t top);

/** Take the record `p` off the list and the indexes and out of its thread
 * group, mark it PROC_UNUSED, let its ids go and wake the pollers of its
 * pidfds, as Linux's __unhash_process does. The list's reference stays, for
 * `proc_free_parts` to drop. The caller holds the list lock to write. */
void proc_unlist(process_t *p);

/** Give back what the record `p`, off the list since `proc_unlist`, still
 * has: its exec workspace and path pages, its seccomp filters, and, where its
 * thread never ran, its directories, its namespaces and its descriptor table,
 * whose descriptors were released, telling the parts that follow processes in
 * groups (`proc_hook_release`, proc_hooks.h); then drop the list's reference to
 * the record (`proc_ref_put`), whose last one frees the record, its kernel
 * stack, its floating-point area and its holds on its credentials, its PID
 * namespace and its thread group a grace period later. The thread may still be
 * running, on its way to its last switch (`proc_task_dead`), or be the caller
 * itself. The caller holds no spinlock. A thread that ended has given its
 * namespaces back already (`proc_exit_cleanup`). The record has no address
 * space (`mm_drop`). */
void proc_free_parts(process_t *p);

/** Free a record that is not a thread which ended: `proc_unlist` and
 * `proc_free_parts`. Only a holder of a reference may refer to the record
 * afterwards. A NULL `proc` is ignored. */
void free_process(process_t *proc);

/** Free the record of the thread `p`, which has ended and which no wait
 * reports any more, as Linux's release_task does: the thread leaves its
 * counts to its process (`proc_thread_fold`), and when it was the last
 * beside a leader that had ended before it, the end of the whole process is
 * told now, to the leader's tracer or its parent. The
 * caller has taken `p` off the zombies by marking it PROC_UNUSED, so that
 * nobody else frees it, and holds no spinlock. Defined in exit.c. */
void proc_release(process_t *p);

/** The record whose `pid` is `pid`, a thread's id in the kernel's
 * numbering, that of the first PID namespace; NULL for none. The caller
 * holds the list lock or is in a read section of RCU, and the record stays
 * while it does, as with Linux's find_task_by_vpid; a caller that keeps it
 * longer, or that may sleep, takes it by `get_process_ref`. A growth of the
 * pid index or an exchange of ids meanwhile hides no record. */
process_t *get_process(uint32_t pid);

/**
 * Begin a walk of the pid index, or of the records' numbers, that holds no
 * list lock, and return the mark for `pid_walk_again`, as Linux's
 * read_seqcount_begin does. It waits, without a sleep, for the end of a growth
 * of the index or of an exchange of ids that is under way. The caller is in a
 * read section of RCU or holds the list lock, and is not itself between the
 * two ends of such a move. Any context but an NMI.
 */
uint32_t pid_walk_begin(void);

/** Whether records have moved since `pid_walk_begin` gave `mark`: a walk that
 * found nothing may then have missed its record, and a number read from a
 * record may be the one it had before or after, so the caller walks again. */
int pid_walk_again(uint32_t mark);

/**
 * The record whose `pid` is `pid`, as `get_process` finds it, with a
 * reference that keeps it in the heap until `proc_ref_put`; NULL for none,
 * and for a record whose last reference has gone. It needs no lock and no
 * read section of its caller: it walks the pid index under `rcu_read_lock`, as
 * Linux 6.12's find_get_task_by_vpid does, and takes no lock and does not
 * sleep, so it may be called in any context but an NMI.
 *
 * The record may end, be reaped and leave the list while the reference is
 * held. The holder may then still read the fields that do not change after
 * the record is made, `tgid`, `serial`, `tg` and the thread group it names,
 * the floating-point area `fpu` names and the kernel stack, and may take
 * `sig_lock` and read the signal sets; `state` PROC_UNUSED says the record
 * has been freed from the list, and every other part, its address space,
 * descriptors and directories, may be gone. The id in `pid` is the
 * thread's until an exec of another thread of its process exchanges it
 * (`proc_exchange_pids`).
 */
process_t *get_process_ref(uint32_t pid);

struct pidns;
/**
 * The record with the least number at or above `nr` in the PID namespace
 * `ns`, a thread, an unfinished fork and a record being freed among them, or
 * NULL past the last; found down the tree of the namespace's numbers, as
 * Linux 6.12's find_ge_pid finds it in the IDR. So a listing goes on from the
 * number it gave last, whatever has ended since. The caller holds the list
 * lock.
 */
process_t *pid_order_from(const struct pidns *ns, uint32_t nr);

/** The record after `p` in the order of the numbers of `ns`, or NULL for the
 * last. The caller has held the lock since it found `p`. */
process_t *pid_order_next(const struct pidns *ns, const process_t *p);

/** Put `p`, whose number in `ns` was just given, in the namespace's tree, or
 * take it out before the number goes. The caller holds the list lock as a
 * writer. */
void pid_order_add(struct pidns *ns, process_t *p);
void pid_order_del(struct pidns *ns, process_t *p);

/** Take one more reference to `p`, which the caller keeps already: by a
 * reference of its own, or by the list lock while `p` is on the list. Any
 * context. */
void proc_ref_get(process_t *p);

/** Drop a reference to `p`, or none for NULL. The last one, which
 * `free_process` drops when no holder is left, queues the record's free for
 * a grace period later (`call_rcu`), after any lookup that may have found it
 * has ended. Any context but an NMI, under any lock. */
void proc_ref_put(process_t *p);

/** Wait, before a fork takes memory, until the ended records that wait for
 * their grace period hold less than a quarter of the heap. A program that
 * starts and ends threads faster than one thread frees them would otherwise
 * fill the heap with their stacks, and every allocation, its own next clone
 * among them, would fail while most of memory is free; Linux's allocator
 * sleeps there, and this heap never does. No signal ends the wait, which lasts
 * a few grace periods. The caller holds no spinlock. */
void proc_ended_wait(void);

/**
 * Whether the thread `t` no longer has its id: no record, or a free one.
 * A thread that ends, does not lead its process and is not traced lets its
 * id go at its end. An ended leader keeps its id until its parent reaps the
 * process, and an ended traced thread until its tracer's wait, as a zombie
 * keeps its pid on Linux.
 */
int proc_tid_gone(const process_t *t);

/** Whether the record `t`, which the caller found by the id of a process and
 * keeps, names no process any more, or none yet: NULL, off the list with its
 * process, or a thread that a clone still builds, whose id the clone may have
 * stored for its siblings already and which has not begun to end.
 * The old leader of a process whose place an execve of another thread has taken
 * since the lookup (`proc_exchange_pids`) still names the process, by its `tg`,
 * where Linux's kill finds the new leader by looking the id up again
 * (kernel/signal.c, kill_pid_info). It takes no lock. */
int proc_pid_gone(const process_t *t);

/**
 * The record that has the id `pid` now, or NULL when none has it or the one
 * that has it is still being built or has let it go (`proc_tid_gone`). The
 * record and its state are read between two moves of the index, so the answer
 * is never the old leader of a process that lives on under another, which
 * `get_process` may give to a caller that reads the state after it. The caller
 * is in a read section of RCU or holds the list lock.
 */
process_t *get_process_now(uint32_t pid);

/** Whether the record `p` is a kernel thread: a live record with no
 * address space that was started at a kernel entry (`setup_process_stack`),
 * marked in a call or not, or that is in no call; a user thread is without
 * one only past its mm_drop, in its exit's system call. Such a thread takes
 * no signal, as
 * Linux 6.12.115's kernel threads inherit kthreadd's SIG_IGN for every
 * signal (kernel/kthread.c:745, kernel/signal.c:518-525). */
int proc_is_kthread(const process_t *p);

/** Exchange the kernel and namespace thread ids of two threads in the
 * same PID namespace at exec, with the lifetime `serial` of each, and when
 * `b` leads the process of `a`, make `a` the leader in its place, give it the
 * report of a stop or a continue that `b` has for the parent, and take `b`,
 * which has ended, off the zombies (PROC_UNUSED), so that no wait finds the
 * process with two leaders or none, or without its report. It takes the list
 * lock and, under it, the signal lock. */
void proc_exchange_pids(process_t *a, process_t *b);

/** Charge the record of `p` to the user `uid`, before `p` takes credentials
 * with that real uid; the counts have a lock of their own, and only one
 * caller at a time may change the user of a record. Return 0, or -1 without a
 * change if a new user's count cannot be allocated. Every allocated record
 * counts until free_process, including a fork in build.
 */
int proc_charge_user(process_t *p, uint32_t uid);

/** The records charged to the user `p`'s is. */
uint32_t proc_user_records(const process_t *p);

/** Start the timer of `p`'s timed wait on this processor if `p` is blocked with
 * a deadline (`wakeup_tick`), for the end the wait has now, and stop it
 * otherwise. The switch away from a thread that blocked and every wake call it
 * under the run queues' lock. A thread that blocks where no switch can be made
 * calls it for itself, with interrupts off. */
void proc_timer_update(process_t *p);

/**
 * Set `p`'s real-time timer: its SIGALRM due `ns` nanoseconds from now, 0 to
 * disarm it, and again every `interval` nanoseconds after, 0 for one signal.
 * Returns the time the old setting had left, and its interval in `*was`, as
 * `proc_alarm_read_ns` gives them. A SIGALRM the old setting has sent stays
 * pending, and it sends none after the call. `p` is the leader of the caller's
 * process. The caller holds no spinlock; interrupts are left as they were.
 */
uint64_t proc_alarm_set_ns(process_t *p, uint64_t ns, uint64_t interval, uint64_t *was);

/** The nanoseconds left before `p`'s real-time timer is due, and in
 * `*interval` those between its signals. A timer that is disarmed, or whose
 * SIGALRM has been sent and not taken yet, has no time left, as Linux's timer
 * is inactive from the end of `it_real_fn` until the signal is taken; one whose
 * time has come but whose function has not run to its end reports one
 * microsecond, as Linux's `itimer_get_remtime` does (kernel/time/itimer.c:
 * 29-45). Any context that does not hold the timer's spinlock. */
uint64_t proc_alarm_read_ns(process_t *p, uint64_t *interval);

/**
 * Give `to` the real-time timer of `from`, as it stands, at an exec that makes
 * `to` its process's leader in place of `from`, whose record goes. The caller
 * holds no spinlock.
 */
void proc_alarm_take(process_t *to, process_t *from);

/**
 * Run `p`'s real-time timer again as a SIGALRM of its process is taken, when
 * the timer is stopped and periodic, at the first point of its grid after the
 * time now, as Linux 6.12.115's `dequeue_signal` restarts the timer that
 * `it_real_fn` left stopped (kernel/signal.c:654-662,
 * kernel/time/itimer.c:156-166). `p` is the leader, whose record holds the
 * timer. The caller holds the signals' lock, in which it took the signal.
 */
void proc_alarm_taken(process_t *p);

/** Work since boot, modulo 2^32: the entries of the pid buckets examined for
 * index 0, which may miss some of two walks made at once, and those of the uid
 * buckets for 1. */
uint32_t proc_work_count(unsigned int index);

/** The user-mode registers of the thread `t`, which is not running in user
 * mode: the frame its entry to the kernel saved at the top of its kernel
 * stack. */
isr_params_t *proc_user_frame(const process_t *t);

/* The bits of `fs_own`: the file-system user or group id was set apart from
 * the effective one. */
#define PROC_FSUID_OWN 1u
#define PROC_FSGID_OWN 2u

/* The credentials of thread `p`, which another thread reads in a read section
 * of RCU and does not use past it, as Linux's `__task_cred`. */
#define proc_cred(p) (*(const struct cred *const volatile *)&(p)->cred)

/** The file-system user id of `c`: the effective one unless setfsuid set one
 * apart. */
static __inline__ uint32_t cred_fsuid(const struct cred *c)
{
    return (c->fs_own & PROC_FSUID_OWN) ? c->fsuid : c->euid;
}

/** The file-system group id of `c`, as `cred_fsuid` gives the user id. */
static __inline__ uint32_t cred_fsgid(const struct cred *c)
{
    return (c->fs_own & PROC_FSGID_OWN) ? c->fsgid : c->egid;
}

/** Whether the kernel gid `gid` is among the supplementary groups of `c`,
 * searched by halves, as Linux's groups_search. Inline, so that the host
 * tests that compile the file access checks need no stub of it. */
static __inline__ int cred_in_groups(const struct cred *c, uint32_t gid)
{
    uint32_t lo = 0, hi = c->ngroups;

    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;

        if (c->groups[mid] == gid) {
            return 1;
        }
        if (c->groups[mid] < gid) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return 0;
}

/** Word `w` of the effective set of `c`, as `cap_eff_word` (ns.h) gives a
 * thread's: the stored set once a call has changed it (`caps_own`), and
 * before that every capability for an effective user ID of 0 and none for
 * another, which is the first user namespace's alone, since the credentials
 * of any other have a stored set from their entry (`cred_userns_set`).
 * Inline, so that the host tests that compile the callers below without ns.c
 * need no stub of it. */
static __inline__ uint32_t cred_cap_eff(const struct cred *c, uint32_t w)
{
    return c->caps_own ? c->cap_eff[w] : c->euid == 0 ? CAP_FULL_WORD(w) : 0u;
}

/** Word `w` of the permitted set of `c`, as `cred_cap_eff` gives the
 * effective one. */
static __inline__ uint32_t cred_cap_prm(const struct cred *c, uint32_t w)
{
    return c->caps_own ? c->cap_prm[w] : c->euid == 0 ? CAP_FULL_WORD(w) : 0u;
}

/**
 * Whether `a` holds, in its permitted set, or in its effective one when
 * `eff`, every capability `t` permits, both in one user namespace: what
 * Linux's `cap_ptrace_access_check` asks before it lets a caller without
 * CAP_SYS_PTRACE inspect another process, so that a thread that gave up
 * capabilities reaches no process that keeps them. `eff` is for a check by
 * the file-system ids, PTRACE_MODE_FSCREDS.
 */
static __inline__ int cred_caps_cover(const struct cred *a, const struct cred *t, int eff)
{
    uint32_t w;

    if (a->userns != t->userns) {
        return 0;
    }
    for (w = 0; w < 2; w++) {
        uint32_t held = eff ? cred_cap_eff(a, w) : cred_cap_prm(a, w);

        if (cred_cap_prm(t, w) & ~held) {
            return 0;
        }
    }
    return 1;
}

/** Whether the real, effective and saved user ids of `t` are all `uid`, and
 * its three group ids all `gid`. */
static __inline__ int cred_ids_all(const struct cred *t, uint32_t uid, uint32_t gid)
{
    return t->ruid == uid && t->euid == uid && t->suid == uid && t->rgid == gid && t->egid == gid &&
           t->sgid == gid;
}

/** Whether the credentials of thread `t` let the running thread inspect it
 * without CAP_SYS_PTRACE, as Linux's `__ptrace_may_access` asks beside
 * whether `t` is dumpable: `t`'s ids are all the caller's real ones, or, with
 * `fs`, its file-system ones, and the caller's permitted set, or with `fs`
 * its effective one, covers `t`'s (`cred_caps_cover`). The caller looks at
 * the dumpable flag after this, since a change of ids ends the flag before
 * others see the ids (`cred_commit`). */
static __inline__ int proc_cred_covers(const process_t *t, int fs)
{
    const struct cred *me = current_proc->cred, *c;
    int ok;

    rcu_read_lock();
    c = proc_cred(t);
    ok = cred_ids_all(c, fs ? cred_fsuid(me) : me->ruid, fs ? cred_fsgid(me) : me->rgid) &&
         cred_caps_cover(me, c, fs);
    rcu_read_unlock();
    return ok;
}

/** Whether thread `p` holds the capability `cap` in the first user namespace,
 * Linux's `capable` for `p`: in its effective set, with that namespace its
 * own. A process of another namespace holds capabilities only over what its
 * namespace owns (`ns_capable`, ns.h). */
static __inline__ int proc_capable(const process_t *p, uint32_t cap)
{
    const struct cred *c;
    int ok;

    rcu_read_lock();
    c = proc_cred(p);
    ok = !c->userns && (cred_cap_eff(c, cap >> 5) & (1u << (cap & 31u))) != 0;
    rcu_read_unlock();
    return ok;
}

/* Whether thread `p` has privilege where no narrower capability applies:
 * CAP_SYS_ADMIN, held in the first user namespace (`proc_capable`). */
#define proc_privileged(p) proc_capable(p, CAP_SYS_ADMIN)

/** The real user id of thread `p`, as Linux's task_uid. */
static __inline__ uint32_t proc_ruid(const process_t *p)
{
    uint32_t uid;

    rcu_read_lock();
    uid = proc_cred(p)->ruid;
    rcu_read_unlock();
    return uid;
}

/* The file-system user and group ids of the running thread. */
#define current_fsuid() cred_fsuid(current_proc->cred)
#define current_fsgid() cred_fsgid(current_proc->cred)

/* Whether [addr, addr + len) lies in the kernel buffer the thread `p` has
 * opened to the user-copy checks (`user_window_open`). A macro, so that
 * paging.c and usercopy.c, which host tests compile apart, share it. */
#define proc_window_covers(p, addr, len)                                 \
    ((p) && (p)->uwin_len != 0 && (uintptr_t)(addr) >= (p)->uwin_base && \
     (uintptr_t)(len) <= (p)->uwin_len &&                                \
     (uintptr_t)(addr) - (p)->uwin_base <= (p)->uwin_len - (uintptr_t)(len))

/** The CPU time in ticks of the whole process `p` is a thread of: every
 * thread's, those that have ended included, user and system. */
void proc_cpu_time(const process_t *p, uint64_t *user, uint64_t *sys);

/** The CPU time in ticks of the process `tg`, as `proc_cpu_time` counts it,
 * which is this for the process of its thread, read under `timer_lock`
 * (`ptimer_times_lock`), which the tick adds to the times under, so that
 * each count is whole on the i686 and a thread's time folded into the
 * group's (`proc_thread_fold`) counts once. Interrupts may be on or off;
 * never under `timer_lock` or a lock taken after it. */
void tgroup_cpu_time(const struct tgroup *tg, uint64_t *user, uint64_t *sys);

/** `tgroup_cpu_time` for a caller that holds `timer_lock`. */
void tgroup_cpu_time_locked(const struct tgroup *tg, uint64_t *user, uint64_t *sys);

/** The CPU time in ticks of the thread `t` of a process alone, read as
 * `tgroup_cpu_time` reads it. */
void thread_cpu_time(const process_t *t, uint64_t *user, uint64_t *sys);

/** The minor and major page faults of the whole process `p` is a thread of,
 * every thread's, those that have ended included, read as
 * `tgroup_cpu_time` reads the time. */
void proc_faults(const process_t *p, unsigned long *minor, unsigned long *major);

/** The voluntary and involuntary switches of the whole process `p` is a
 * thread of, including threads whose records have gone, read as
 * `tgroup_cpu_time` reads the time; both counters wrap as native unsigned
 * longs. */
void proc_switches(const process_t *p, unsigned long *voluntary, unsigned long *involuntary);

/** What processes that have ended used, each with the children it had
 * reaped: CPU time in ticks, page faults, context switches, and the most
 * memory one address space of any had in use, in kilobytes. */
struct child_usage {
    uint64_t utime;
    uint64_t stime;
    unsigned long min_flt;
    unsigned long maj_flt;
    unsigned long nvcsw;
    unsigned long nivcsw;
    unsigned long maxrss_kb;
};

/** Copy into `u` what the children the process `tg` has reaped used, in one
 * hold of `timer_lock`, under which a reap adds to it, as Linux's readers
 * take `stats_lock`. */
void proc_children_usage(const struct tgroup *tg, struct child_usage *u);

/** Add to what the reaped children of the process `tg` used what one more
 * used, `u`, as Linux's wait_task_zombie adds under `stats_lock`
 * (kernel/exit.c). The caller may be any thread of `tg`. */
void proc_children_add(struct tgroup *tg, const struct child_usage *u);

/** Add the CPU time, page faults and context switches of `t`, a thread that
 * has ended and whose record goes, to its group's totals. They move, leaving
 * `t`'s 0, under `timer_lock`, so that a reader of the process's
 * (`tgroup_cpu_time`, `proc_faults`, `proc_switches`) while `t` is still
 * listed counts them once. */
void proc_thread_fold(process_t *t);

/** Release the robust futexes the thread `p` held, then clear the word
 * CLONE_CHILD_CLEARTID names and wake a futex waiter on it, when another
 * thread shares the address space; the start of a thread's end and of its
 * execve's commit. Defined in futex.c. */
void proc_thread_gone(process_t *p);

/**
 * Send SIGHUP and then SIGCONT to the process group of `member` when the
 * change at hand leaves it orphaned with a member stopped, as Linux 6.12.115's
 * kill_orphaned_pgrp does (kernel/exit.c:379-403), since no shell is left in
 * the session to continue it. `parent` was the group's link outside it: the
 * parent of `member`, which ends (`ignored` is `member`), or the process that
 * ends and leaves `member`, its child, to another (`ignored` NULL), after
 * the child has its new parent. The link counted only when `parent` is in
 * another group of the same session. The caller holds the list lock, as
 * kill_orphaned_pgrp's holds `tasklist_lock`; called by
 * `reparent_children`. Defined in orphan.c.
 */
void pgrp_orphan_signal(const process_t *member, const process_t *parent, const process_t *ignored);

/**
 * Give every child of the process `dead_pid` to the nearest ancestor of that
 * process that is a child subreaper (prctl's PR_SET_CHILD_SUBREAPER) and has
 * not ended, short of an init; with none, to the init of the ending
 * process's PID namespace (`ns_reaper`). Post each child that has not ended
 * the parent-death signal it asked prctl for.
 * A child that has already ended is reported to its new parent with SIGCHLD
 * and a wake of the parent's wait. No child goes to the system's init when
 * there is none (`init_pid` 0, a boot that runs the debug shell alone) or
 * init itself is the one ending. A process group the end leaves orphaned
 * with a member stopped, a child's or the ending process's own, is sent
 * SIGHUP and then SIGCONT, as Linux sends them. Called from the end of a
 * process's last thread, before its record can be reaped.
 */
void reparent_children(uint32_t dead_pid);

/**
 * End the current thread, whose encoded wait status is `status`: release
 * what it holds, its address space among them, and leave it a zombie for
 * its parent or its tracer, or free its record when neither waits for it
 * (`proc_release`). Once every other thread has gone too, the parent is told
 * of the process's end, or the tracer first when another process traces the
 * leader. Returns nonzero when the process ended with this thread.
 *
 * From the return on, the parent or the tracer may reap the thread. The
 * record and the kernel stack stay for it by a reference that the call took,
 * and the caller must neither block nor let an interrupt switch it before
 * its last switch (`proc_task_dead`), and does not return to user mode.
 * A death by signal writes its core file before the call, while the address
 * space is there. Defined in exit.c.
 */
int proc_exit_cleanup(int32_t status);

/**
 * End and reap every user process but the current one, and wait until the
 * current one's other threads have ended and left their processors, for the
 * last thread of an init that hands the machine back to the debug shell. The
 * thread has left its process's count and still runs under the scheduler. The
 * caller holds no lock; may sleep. Defined in syscall_proc.c.
 */
void proc_end_others(void);

/** Give up what the end of the current process, whose last thread this is,
 * takes from its session: the framebuffer the process owns, the console its
 * session leads, hung up, and the pty slaves that session controls, each
 * after SIGHUP to its foreground group, so that a later session can claim
 * them, as Linux's disassociate_ctty does at the end of a session's leader;
 * and tell the foreground group of a terminal that was hung up before
 * (`tty_hung_leader_ends`).
 * Called before the process is a zombie; may sleep. Defined in
 * syscall_proc.c. */
void proc_session_end(void);

/** Begin the end of the current process: send every other thread SIGKILL,
 * and have the process end with the encoded wait status `code` whichever thread
 * ends last, with its core to be written by the caller first when `core` is
 * nonzero (`core_dumping`). A process already ending keeps its status, and one
 * in another thread's execve is left to it. Returns 1 when this call began the
 * end, so that of two threads that a signal ends at once one alone writes the
 * core, as Linux's coredump_wait takes the group under the siglock, and 0
 * otherwise. Defined in syscall_proc.c. */
int proc_group_exit(int32_t code, int core);

/** End the calling thread with the wait status `code`, and with the last
 * thread the process. Does not return: an init that ends under the debug
 * shell goes back to the shell, on the boot stack. Defined in
 * syscall_proc.c. */
int32_t exit_current(int32_t code);

/** Let the parent a CLONE_VFORK clone made `p` for run again, at `p`'s
 * execve or end; nothing when no parent waits. Defined in syscall_proc.c. */
void proc_vfork_release(process_t *p);

/** Drop `p`'s reference to its descriptor table and leave it none; the last
 * reference closes every descriptor and frees the table. May sleep. Defined
 * in syscall_proc.c, as are the four calls after it. */
void proc_files_put(process_t *p);

/** Give the calling thread a descriptor table of its own when it shares one:
 * a copy whose descriptors share the table's descriptions, as close_range
 * does under CLOSE_RANGE_UNSHARE; the other sharers keep the table. execve
 * makes the same copy as it commits, in storage it took before. 0, or
 * -ENOMEM. */
int32_t proc_files_unshare(void);

struct vfs_ref;
struct vfs_stat;
struct vm_file;

/**
 * The stack of a new image whose top page ends at `top`, with its mmap base
 * at `mmap_base`, when the pages its arguments took start at `bottom` and
 * the soft RLIMIT_STACK is `limit`, as execve lays it out and as the kernel
 * shell's `exec` lays out the program it starts. Defined in syscall_proc.c.
 *
 * The stack may grow to `limit`, in whole pages, which bounds the whole
 * stack as Linux's does, but never into the range below `mmap_base` where
 * anonymous mappings are placed, and always as far as `bottom`; a limit
 * changed later applies at the next exec. The region starts, at the exec,
 * 128 KiB below `bottom`, within that window, as Linux 6.12's
 * `setup_arg_pages` (fs/exec.c) expands it, so that a program's first
 * frames lie in the region and need no growth, which an accessible mapping
 * within the guard gap below them would refuse; an i386 Wine maps the
 * address space below its stack to within 128 KiB of its stack pointer.
 *
 * @return how far below its top page the stack may grow, with the page
 *         the region starts at in `*base`.
 */
uintptr_t exec_stack_span(uintptr_t top, uintptr_t mmap_base, uintptr_t bottom, unsigned long limit,
                          uintptr_t *base);

/**
 * Make `*map` a private mapping of the regular file at `ref`, whose
 * attributes are `vst`, for `elf_load_image_at` to map the program's segments
 * by, as execve does.
 * `*map`, NULL on the call, stays NULL for a file that is not regular,
 * whose segments the loader copies. The caller puts the mapping
 * (`vm_file_put`). 0, -ENOMEM or the open's error. Defined in
 * syscall_proc.c.
 */
int32_t exec_map_file(const struct vfs_ref *ref, const struct vfs_stat *vst, struct vm_file **map);

/** Give the calling thread what it shares with others as its own: with
 * `dirs` a copy of the directories and the umask, as unshare's CLONE_FS does,
 * and with `files` one of the descriptor table (`proc_files_unshare`). 0, or
 * -ENOMEM with both still shared, as Linux's unshare makes each copy before
 * it gives the caller any. */
int32_t proc_unshare(int dirs, int files);

/** Drop `p`'s reference to its directories and umask and leave it none;
 * the last reference lets go of the working directory's and the root's
 * holds. May sleep. */
void proc_fs_put(process_t *p);

/**
 * The directories and umask of `p`, with a count that keeps them for a caller
 * that changes the directories of a process other than its own: a pivot_root
 * or a moved mount. The end of `p` may let go of its own count meanwhile. NULL
 * when `p` has none any more. The caller gives them back with `proc_fs_unhold`.
 */
struct fs_struct *proc_fs_hold(const process_t *p);

/** Give back what `proc_fs_hold` returned. The last count lets go of the
 * directories, which may sleep. */
void proc_fs_unhold(struct fs_struct *fs);

/** The threads that share `fs`, as Linux counts `fs->users`: its counts less
 * those of `proc_fs_hold`. */
unsigned int fs_users(struct fs_struct *fs);

/** Wait, as the parent, until the child `pid` made with CLONE_VFORK calls
 * execve or ends, or SIGKILL is pending for the caller; no other signal ends
 * the wait. */
void proc_vfork_wait(uint32_t pid);

/** Set `p`'s `comm` to the final component of `path`, cut to 15 bytes,
 * with null bytes to the end of `comm`. Nothing for a NULL `p` or `path`. */
void proc_set_comm(process_t *p, const char *path);

/**
 * Wake every thread in a timed wait for a time of real time whose clock was
 * stepped since it counted its deadline (`rt_steps`), so that it counts again,
 * as Linux's clock_was_set moves the hrtimers of its real-time base
 * (kernel/time/hrtimer.c:951-987). Without a step since the last call it
 * returns at once. A setting of the clock calls it, and each pass of the clock,
 * for a leap second. Such a wait reads the step count after its thread is
 * marked blocked, with a full barrier between, and does not sleep if it moved
 * on. The caller holds no spinlock.
 */
void proc_clock_look(void);

/**
 * Set the current thread's timed wait: its tick `tick`, its time of the
 * monotonic clock `ns` (`wakeup_ns`) and the real-time clock's step count
 * it was counted at (`rt_steps`), each 0 for none; all 0 ends it. With
 * `fresh`, the expiry record of the waits before it (`wakeup_fired`) is
 * cleared too. The fields change under the thread's own lock, which the
 * wait's timer holds from its test of the deadline to its record of the
 * expiry (`sleep_wake`), so that it records only a deadline it tested, as
 * Linux's sleeper waits for its timer's callback to finish
 * (`hrtimer_cancel` in `do_nanosleep`) before it sleeps again. Returns the
 * expiry record as it stands after the change, read under the same lock:
 * once a wait has ended its time so, no timer records an expiry for it, so
 * a wait decides whether its time expired by this value and not by a
 * reading taken before the end, which a timer held between its test and its
 * record would leave short. The caller holds no spinlock that comes after
 * the threads' own.
 */
int64_t proc_wait_set(uint64_t tick, int64_t ns, uint32_t steps, int fresh);

/**
 * Post `signo` to the process `target` is a thread of, with a siginfo whose
 * code is SI_KERNEL, as `signal_post_info` does. Defined in syscall_proc.c,
 * as are the three calls after it.
 */
void signal_post(process_t *target, int signo);

/**
 * Set the park of the cgroup controllers: `park` runs at each return to user
 * mode of a thread whose `cgroup_freeze` or `cgroup_throttle` is set and that
 * has no SIGKILL pending, with no lock held and before any signal is taken, and
 * returns nonzero when it slept, so that the return looks again. Called once at
 * boot. Defined in syscall_proc.c, as are the two calls after it.
 */
void signal_set_park(int (*park)(void));

/**
 * Make `t` take the controllers' park soon, as a signal would: mark its
 * signal work, end an interruptible wait it sleeps in, which then restarts
 * its call after the park as after a signal with no handler, and interrupt
 * it on the processor it runs on. While `cgroup_freeze` is set, the
 * thread's interruptible waits end at once. Any context but an interrupt's.
 */
void signal_park_kick(process_t *t);

/** Whether a SIGKILL is pending for the current thread or its process. */
int signal_kill_pending(void);

/**
 * Post `signo` to the process `target` is a thread of, with the siginfo
 * `info`: unless it is ignored or the process is ending, set the process's
 * pending bit, keeping `info` when the signal was not pending already, and wake
 * `target` when it can take the signal, else another thread that can, else
 * `target`. Job control acts at once: SIGCONT ends a stop and cancels the
 * pending stop signals, SIGKILL makes the stopped threads ready, and a stop
 * signal cancels a pending SIGCONT. A process whose threads have all ended
 * takes nothing, and neither does a kernel thread (`proc_is_kthread`).
 * `target` may be a leader that has ended while other threads run: its
 * mask decides whether an ignored signal is kept, and another thread takes
 * the signal. SIGKILL also wakes a thread in execve's wait for the other
 * threads. The signal is delivered at a return to user mode
 * (`deliver_signals`).
 *
 * The caller keeps `target` by a reference (`get_process_ref`), by the list
 * lock or by a read section of RCU, as Linux's send_signal_locked runs under
 * the target's siglock alone, and may be an interrupt handler. The post takes
 * the signal state's lock, and timerfd's `timer_lock` before it for a stop
 * signal or SIGCONT, which discard signals a POSIX timer may have posted. So
 * the caller may hold the list lock, and holds no lock that comes after
 * `timer_lock`; one that has the signal state locked (`signal_state_lock`)
 * posts neither of the two kinds there.
 */
void signal_post_info(process_t *target, int signo, const struct k_siginfo *info);

/** Post one multiprocess send to `target` with `info`, as
 * signal_post_info does, and keep the signal for each new process being
 * forked by its threads. Used for kill's process-group and all-process
 * sends and the terminal's process-group sends, as Linux 6.12.115's
 * __send_signal_locked queues a PIDTYPE_PGID send on the multiprocess
 * list (kernel/signal.c:1170-1181). */
void signal_post_multi(process_t *target, int signo, const struct k_siginfo *info);

/** Select one target per process while walking proc_list under the list
 * lock: NULL for an unused record or a nonleader; otherwise the leader,
 * zombie or not, whose credentials a send's permission check reads and
 * whose mask decides whether an ignored signal is kept; signal_post_multi
 * chooses the thread that takes the signal. Linux 6.12.115's multiprocess
 * sends walk the leaders alone, a leader that has ended included, and
 * post to each (kernel/fork.c:2596-2618; kernel/signal.c:1478-1479,
 * 1635-1639).
 * Does not sleep; an interrupt handler may call it. */
process_t *signal_process_target(process_t *p);

/** Post signal `signo` to the thread `t` alone, as tkill and tgkill do,
 * with the siginfo `info`, and wake it. A thread that has ended takes
 * nothing. The caller holds what `signal_post_info` says. */
void signal_post_thread(process_t *t, int signo, const struct k_siginfo *info);

/** Mark the current thread as ending (`exit_begun`), and wake another
 * thread to take a signal pending for the process that this one could have
 * taken, as Linux 6.12.115's `exit_signals` does (kernel/signal.c:
 * 3027-3067), out of the way of a cgroup migration (`cgroup_change_begin`),
 * for which it may sleep. The exit paths call it after the thread's exit
 * event. */
void signal_exit_begin(void);

/** Post to the current thread the signal `signo` a processor exception
 * raised, with `info`. A handler that is ignored or blocked could not run,
 * so the disposition then goes back to the default and the signal is
 * unblocked: the process ends unless a handler is installed and not
 * blocked. An init that is not traced loses its protection from a signal
 * at its default then, so that it ends rather than fault again, as Linux
 * 6.12.115's `force_sig_info_to_task` clears SIGNAL_UNKILLABLE
 * (kernel/signal.c:1348-1354). */
void signal_force(int signo, const struct k_siginfo *info);

/** `signal_force` with the disposition put back to the default whatever it
 * was, for a fault that the signal's own handler would meet again, as Linux's
 * `force_fatal_sig`. */
void signal_force_default(int signo, const struct k_siginfo *info);

/** Make `mask`, less SIGKILL and SIGSTOP, the current thread's blocked mask,
 * and wake another thread to take a signal sent to the process that the new
 * mask blocks and the old did not. A thread's mask is changed by itself
 * alone, here and in `signal_force`, under the signal state's lock, so it
 * reads its own with no lock, as Linux's does. Defined in syscall_proc.c. */
void signal_set_blocked(uint64_t mask);

/** Make `mask` the current thread's `sig_real_blocked`, the mask a wait
 * for signals puts back, under `sig_lock`, since a post reads it there to
 * judge whether a signal ends the process (`sig_fatal_now`) and it is two
 * words on i686. */
void signal_set_real_blocked(uint64_t mask);

/* The signals of a thread, as /proc shows them, each a set of `KSIG_BIT`s. */
struct signal_sets {
    uint64_t pending; /* for the thread alone */
    uint64_t shared;  /* pending for its process */
    uint64_t blocked;
    uint64_t ignored; /* its process set SIG_IGN */
    uint64_t caught;  /* its process has a handler */
};

/** Read the signals of the thread `t` into `*sets` in one hold of the signal
 * state's lock, as Linux 6.12.115's task_sig reads them under siglock
 * (fs/proc/array.c:278). Defined in syscall_proc.c. */
void signal_sets_of(const process_t *t, struct signal_sets *sets);

/** The siginfo of the SIGCHLD a child's end sends to `receiver`, its parent
 * or its tracer: CLD_EXITED with the exit code, or CLD_KILLED or CLD_DUMPED
 * with the signal, from its wait status, and the child's pid and real uid as
 * the receiver's namespaces see them. */
void proc_child_info(const process_t *child, const process_t *receiver, struct k_siginfo *info);
/** Advance the group's successful-exec generation, preserving old children. */
void proc_exec_generation(process_t *parent);
/** Whether the child's end sends SIGCHLD; account for a new parent image. */
int proc_child_signal(process_t *child, const process_t *parent);

/**
 * Non-zero if the current thread, or its process, has a pending signal that
 * is neither blocked nor ignored: one that is caught, or whose default
 * action terminates or stops the process; or a stop its tracer asked for
 * with PTRACE_INTERRUPT. Blocking system call loops call it so that the
 * signal or stop is acted on. It reads only the thread's mark (`sig_woken`)
 * and answers 0 while that is clear, with any lock held. For a marked thread
 * it discards the ignored signals it finds, so it takes timerfd's `timer_lock`
 * and the signal state's lock: the caller has no region of `signal_state_lock`
 * open and holds no lock that comes after `timer_lock`.
 * It does not sleep. Defined in syscall_proc.c.
 */
int signal_pending(void);

/** Set or clear the current thread's mark of signal work (`sig_woken`) by
 * what waits for it: a signal it does not block, pending for it or for its
 * process, or a stop or a freeze to take, as Linux's recalc_sigpending. A
 * thread that slept in a stop calls it once it runs again, since a signal
 * sent meanwhile passed it over. */
void signal_recalc(void);

/** Open a region of the signal state's lock, `sig_lock`, with interrupts
 * off, for a reader or writer of the signal sets, masks, dispositions or
 * stops outside syscall_proc.c. Regions nest on one processor, and the lock
 * is taken at the outermost. Returns the flags for `signal_state_unlock`.
 * The caller holds no lock that comes after `sig_lock` (the lock order in
 * proc/Readme.md), and neither asks `signal_pending` nor posts a stop signal
 * or SIGCONT before it closes the region. */
uint32_t signal_state_lock(void);

/** Release the signal state and restore interrupts to `flags`. */
void signal_state_unlock(uint32_t flags);

/**
 * Act on the current thread's pending signals on a return to user mode through
 * the frame `tf`, and on no other return: ignore them, end or stop the process,
 * or give one handler its frame; restart a restartable system call a signal
 * interrupted when no handler runs or the handler has SA_RESTART.
 * `isr_leave_work` calls it on a return to user mode that has signal work, with
 * interrupts on and no lock held, and again while the thread's `sig_woken`
 * stays set. Defined in syscall_proc.c.
 */
struct isr_params;
void deliver_signals(struct isr_params *tf);

/**
 * Nonzero when a return to user mode through `tf` has work for
 * `deliver_signals`: the thread's signal flag set (`sig_woken`), which a signal
 * to deliver and a stop to take set, a call to restart, a mask to put back, a
 * seized thread's first stop or a stop its tracer asked for (PT_START,
 * PT_INTERRUPT). A tracer alone is no work: its system call stops are the
 * dispatcher's. `isr_leave_work` asks it, as Linux's exit to user mode acts
 * only on its work flags. Read with interrupts off and no lock: a signal posted
 * after the read interrupts the processor (`sig_wake`), and is acted on at that
 * interrupt's return. Defined in syscall_proc.c.
 */
int signal_return_work(const struct isr_params *tf);

/**
 * Save the running thread's kernel registers in `old` and resume `new_proc`
 * where its last switch left it, or at the return its first frame has
 * (`setup_process_stack`, `arch_fork_frame`). It also gives the processor
 * `new_proc`'s kernel stack for the next entry from user mode and its thread
 * pointer, and loads its page directory when the processor has another loaded.
 * `schedule` calls it with interrupts off. Defined in switch.s on i686 and in
 * context.c, with switch.s, on x86-64.
 */
extern void switch_context(process_t *old, process_t *new_proc);

/** Lay out a new thread's kernel stack for its first switch, which returns
 * into `entry_point` with interrupts off. */
void setup_process_stack(process_t *proc, void (*entry_point)(void));

/** A kernel thread named `name` that begins at `entry`, with interrupts off
 * (`setup_process_stack`), made ready; NULL when no
 * record or stack can be had. */
process_t *kthread_create(const char *name, void (*entry)(void));

/** `kthread_create` for a thread that finds `data` in its record's
 * `kthread_data`, so that one `entry` serves several threads. */
process_t *kthread_create_data(const char *name, void (*entry)(void), void *data);

/** `kthread_create_data` for a thread that runs on processor `cpu` alone, one
 * that is online, as Linux's `kthread_create_on_cpu`. */
process_t *kthread_create_on_cpu(const char *name, void (*entry)(void), void *data, int cpu);

/**
 * The records `alloc_process` has given out since boot, each thread a
 * clone made and the kernel's own at boot counted: what Linux's
 * `/proc/stat` calls `processes`, a running total and not the number alive
 * now. An exec makes no record and adds nothing.
 */
uint32_t process_forks_since_boot(void);

/**
 * The nanosleeps a signal has ended before their deadline since boot, which
 * `/proc/stat` reports as `sleeps_interrupted`. A sleep the signal cut
 * short counts, and one that ran its whole length does not, so a test can
 * tell from the count, on a machine of any speed, whether a signal ended a
 * sleep where it arrived.
 */
uint32_t process_sleeps_cut_short(void);

/** Count one sleep a signal ended before its deadline; nanosleep calls it
 * (syscall.c). */
void process_count_sleep_cut_short(void);

/** Count one process handed out; `alloc_process` calls it. */
void process_count_fork(void);

/**
 * The pid of the running thread when `addr` lies in the unmapped guard
 * page below its kernel stack, which an access there says has run out,
 * or -1. Defined in syscall_proc.c.
 */
int kstack_overrun_pid(uintptr_t addr);

/** Test switch `rach2.stackoverrun`: run a thread down its kernel stack
 * until the guard below it faults. Called once, before the first program;
 * returns at once without the switch. Defined in syscall_proc.c. */
void kstack_overrun_test(void);

#endif
