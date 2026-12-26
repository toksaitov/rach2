/* The cgroup controllers' shared helpers for their files. */
#ifndef RACH2_CONTROLLERS_H
#define RACH2_CONTROLLERS_H

#include "../../lib/kint.h"
#include "../cgroup/cgroup.h"

/* The value of a limit set to "max". */
#define CTL_MAX (~(uint64_t)0)

/* A read of generated text: the slice of it at `skip` that fits `left`. */
struct ctl_text {
    char *buf;
    uint32_t left;
    uint32_t used;
    uint64_t skip;
};

/** Start a read of `count` bytes at `offset` into the kernel buffer `buf`. */
void ctl_text_init(struct ctl_text *t, void *buf, uint32_t count, uint64_t offset);

/** Append the part of `s` the read asks for. */
void ctl_put(struct ctl_text *t, const char *s);

/** Append `n` in decimal. */
void ctl_num(struct ctl_text *t, uint64_t n);

/** Append "max" for CTL_MAX, else `n`, and a newline. */
void ctl_max(struct ctl_text *t, uint64_t n);

/** Append "KEY N\n". */
void ctl_pair(struct ctl_text *t, const char *key, uint64_t n);

/**
 * Read a limit as a cgroup file takes it: "max", or an unsigned decimal
 * number, with at most one newline after either. 0 with the value in `*out`,
 * CTL_MAX for "max", or -EINVAL.
 */
int ctl_parse_max(const char *s, uint32_t len, uint64_t *out);

/** Register the process controller (pids.c). */
int pids_register(void);

/** Tell the watches of those of the group's pids.events and pids.events.local
 * that `what` names (CGROUP_TELL_*, tree.h) that they changed. In the
 * hierarchy's thread, which holds the group. */
void pids_events_told(struct cgroup *group, unsigned int what);

/** Register the memory controller and its charges of frames (memory.c). */
int memory_register(void);

/** Register the CPU controller (cpu.c). */
int cpu_register(void);

/** The figures of cpu.max for cpu.stat, Linux's cpu_extra_stat_show: the
 * periods `group` ran in under a cap, those it ran its quota in, and the
 * time it spent throttled, in microseconds. Returns 0, or -1 when the CPU
 * controller is not enabled for the group, which then has no such lines. */
int cpu_bandwidth_stat(struct cgroup *group, uint32_t *periods, uint32_t *throttled,
                       uint64_t *throttled_usec);

/** Register cgroup.freeze (freezer.c). */
int freezer_register(void);

/** The CPU cap's park: wait out the period of a throttled thread's group.
 * Returns 1 when it waited. At a return to user mode, with no lock held. */
int cpu_park(void);

/** The freezer's park: wait for a frozen thread's thaw or SIGKILL. Returns
 * 1 when it waited. At a return to user mode, with no lock held. */
int freezer_park(void);

#endif
