/*
 * proc_hooks.c: the list of the parts' process hooks (proc_hooks.h) and the
 * calls that run them at fork, exec, exit, release and each charge.
 */

#include "proc_hooks.h"
#include "../lib/kerrno.h"

/* The registered sets, in the order they came; written only at boot. */
static const struct proc_hooks *hook_sets[PROC_HOOKS_MAX];
static int hook_count;

int proc_hooks_register(const struct proc_hooks *hooks)
{
    int i;

    if (!hooks) {
        return -EINVAL;
    }
    for (i = 0; i < hook_count; i++) {
        if (hook_sets[i] == hooks) {
            return -EINVAL;
        }
    }
    if (hook_count == PROC_HOOKS_MAX) {
        return -ENOSPC;
    }
    hook_sets[hook_count++] = hooks;
    return 0;
}

/** Call cancel_fork of the first `n` sets, the last first. */
static void cancel_first(int n, struct process *parent, struct process *child, uint32_t flags)
{
    while (n-- > 0) {
        if (hook_sets[n]->cancel_fork) {
            hook_sets[n]->cancel_fork(parent, child, flags);
        }
    }
}

int proc_hook_can_fork(struct process *parent, struct process *child, uint32_t flags)
{
    int i, rc;

    for (i = 0; i < hook_count; i++) {
        if (!hook_sets[i]->can_fork) {
            continue;
        }
        rc = hook_sets[i]->can_fork(parent, child, flags);
        if (rc != 0) {
            cancel_first(i, parent, child, flags);
            return rc;
        }
    }
    return 0;
}

void proc_hook_cancel_fork(struct process *parent, struct process *child, uint32_t flags)
{
    cancel_first(hook_count, parent, child, flags);
}

void proc_hook_fork(struct process *parent, struct process *child, uint32_t flags)
{
    int i;

    for (i = 0; i < hook_count; i++) {
        if (hook_sets[i]->fork) {
            hook_sets[i]->fork(parent, child, flags);
        }
    }
}

void proc_hook_exec(struct process *p)
{
    int i;

    for (i = 0; i < hook_count; i++) {
        if (hook_sets[i]->exec) {
            hook_sets[i]->exec(p);
        }
    }
}

void proc_hook_exit(struct process *p)
{
    int i;

    for (i = 0; i < hook_count; i++) {
        if (hook_sets[i]->exit) {
            hook_sets[i]->exit(p);
        }
    }
}

void proc_hook_release(struct process *p)
{
    int i;

    for (i = 0; i < hook_count; i++) {
        if (hook_sets[i]->release) {
            hook_sets[i]->release(p);
        }
    }
}

void proc_hook_charge_time(struct process *p, uint64_t ns)
{
    int i;

    for (i = 0; i < hook_count; i++) {
        if (hook_sets[i]->charge_time) {
            hook_sets[i]->charge_time(p, ns);
        }
    }
}

int proc_hook_charge_memory(struct process *p, long pages)
{
    int i, rc;

    for (i = 0; i < hook_count; i++) {
        if (!hook_sets[i]->charge_memory) {
            continue;
        }
        rc = hook_sets[i]->charge_memory(p, pages);
        if (rc != 0 && pages > 0) {
            while (i-- > 0) {
                if (hook_sets[i]->charge_memory) {
                    (void)hook_sets[i]->charge_memory(p, -pages);
                }
            }
            return rc;
        }
    }
    return 0;
}
