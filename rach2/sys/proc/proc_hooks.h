/*
 * proc_hooks.h: the hooks that the parts keeping threads in groups, the
 * cgroup hierarchy and its controllers, register to follow each thread from
 * its fork to its release and to be charged its run time and memory.
 */
#ifndef _PROC_HOOKS_H_
#define _PROC_HOOKS_H_

#include "../lib/kint.h"

struct process;

/*
 * One part's hooks, as Linux's cgroup subsystems have them. Each member may
 * be NULL, and each is called for every thread, the parts in the order
 * they registered.
 *
 * can_fork: whether `child`, which a fork of `parent` with clone's `flags`
 *   has built but not started, may be made: 0, or -errno, EAGAIN for a
 *   limit of processes, which fails the fork. It may sleep.
 * cancel_fork: the fork that can_fork let through failed after all; undo
 *   what can_fork did.
 * fork: the fork succeeds; called before the child joins the scheduler
 *   (sched_fork), so that a group of run queues the child joins here is the
 *   one it starts in. It cannot fail.
 * exec: the thread `p` has replaced its image, with its new credentials
 *   and namespaces set.
 * exit: the thread `p` ends, after it leaves its autogroup and before it
 *   becomes a zombie (`proc_exit_cleanup`), as Linux's do_exit calls
 *   cgroup_exit.
 * release: the record of `p` is freed (`proc_free_parts`), in process
 *   context with no spinlock held, with or without the big lock. This comes
 *   for every record, whether its thread ran or its fork failed before
 *   can_fork or after it, so the hook reads its own state in the record
 *   (`cgroups` in process.h) to know what to undo.
 * charge_time: `p` ran `ns` nanoseconds more on its processor's task clock,
 *   charged as the scheduler adds them to its `se.sum_exec_runtime`. The
 *   run queues' lock is held with interrupts off, so the hook may not sleep
 *   or take a lock held anywhere while that lock is taken.
 * charge_memory: `p` takes `pages` pages, or gives back -`pages` when it is
 *   negative: 0, or -ENOMEM when its group has no room, which fails the
 *   allocation. Giving back always succeeds.
 */
struct proc_hooks {
    const char *name;
    int (*can_fork)(struct process *parent, struct process *child, uint32_t flags);
    void (*cancel_fork)(struct process *parent, struct process *child, uint32_t flags);
    void (*fork)(struct process *parent, struct process *child, uint32_t flags);
    void (*exec)(struct process *p);
    void (*exit)(struct process *p);
    void (*release)(struct process *p);
    void (*charge_time)(struct process *p, uint64_t ns);
    int (*charge_memory)(struct process *p, long pages);
};

/* The parts that may register hooks. */
#define PROC_HOOKS_MAX 8

/**
 * Add `hooks`, which stays in use for the life of the kernel, after those
 * already registered. Only a part's start calls this, at boot before the
 * first fork (component.h), so the list takes no lock. Returns 0, -EINVAL
 * for NULL or a set already registered, or -ENOSPC past PROC_HOOKS_MAX.
 */
int proc_hooks_register(const struct proc_hooks *hooks);

/**
 * Ask each part's can_fork about `child`. Returns 0, or the first refusal,
 * with cancel_fork already called for the parts that had let the child
 * through; the caller then calls nothing more but `proc_hook_release`,
 * through `free_process`.
 */
int proc_hook_can_fork(struct process *parent, struct process *child, uint32_t flags);

/** Undo every part's can_fork for a fork that failed after they all let it
 * through. */
void proc_hook_cancel_fork(struct process *parent, struct process *child, uint32_t flags);

/** Tell each part that the fork of `child` succeeds. */
void proc_hook_fork(struct process *parent, struct process *child, uint32_t flags);

/** Tell each part that `p` has replaced its image. */
void proc_hook_exec(struct process *p);

/** Tell each part that the thread `p` ends. */
void proc_hook_exit(struct process *p);

/** Tell each part that the record of `p` is freed. */
void proc_hook_release(struct process *p);

/** Charge `p` the `ns` nanoseconds it ran; the run queues' lock is held. */
void proc_hook_charge_time(struct process *p, uint64_t ns);

/**
 * Charge `p` `pages` pages taken, or give back -`pages`. Returns 0, or the
 * first refusal, with what the parts before it took given back.
 */
int proc_hook_charge_memory(struct process *p, long pages);

#endif
