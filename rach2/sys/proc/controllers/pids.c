/*
 * pids.c: the process controller, which counts the threads of each group and
 * the groups below it and refuses a fork past the limit, as Linux's
 * kernel/cgroup/pids.c.
 */

#include "controllers.h"

#include "../../fs/cgroup2/cgroup2.h"
#include "../../io/inotify.h"
#include "../../lib/kerrno.h"
#include "../cgroup/tree.h"
#include "../process.h"
#include "../tgroup.h"

/* A group's count and limit, under `css_set_lock`. */
struct pids_state {
    uint64_t count;  /* live threads here and below */
    uint64_t peak;   /* the most `count` has been */
    uint64_t max;    /* the limit, CTL_MAX for none */
    uint64_t events; /* forks refused for this group's limit or one below */
    uint64_t local;  /* forks refused for this group's limit alone */
};

static const struct cgroup_controller pids_controller;

/** A group's state. */
static struct pids_state *pids_of(const struct cgroup *group)
{
    return cgroup_state(group, &pids_controller);
}

/** One of a state's figures, whole, for a reader without the lock. */
static uint64_t figure(const uint64_t *v)
{
    uint32_t flags = css_set_lock_take();
    uint64_t n = *v;

    css_set_lock_give(flags);
    return n;
}

/** Add `n` threads, or take -`n` away, at `group` and each group above it. */
static void pids_charge(struct cgroup *group, long n)
{
    for (; group; group = cgroup_parent(group)) {
        struct pids_state *s = pids_of(group);

        if (n >= 0) {
            s->count += (uint64_t)n;
            if (s->count > s->peak) {
                s->peak = s->count;
            }
        } else {
            s->count -= s->count >= (uint64_t)-n ? (uint64_t)-n : s->count;
        }
    }
}

/** The number of live threads of the process `thread` leads, which a
 * migration moves together and which stays while it does. */
static long live_threads(const struct process *thread)
{
    const struct process *t;
    long n = 0;

    rcu_read_lock();
    tgroup_for_each(t, thread->tg)
    {
        n += cgroup_live(t) ? 1 : 0;
    }
    rcu_read_unlock();
    return n;
}

/** Start a group with no limit. */
static int pids_online(struct cgroup *group, void *state)
{
    (void)group;
    ((struct pids_state *)state)->max = CTL_MAX;
    return 0;
}

/** Count one more in `*events`, the figure of the file `what` of the group,
 * and note it for the file's watches, if there are any. */
static void count_event(struct cgroup *group, uint64_t *events, unsigned int what)
{
    ++*events;
    if (inotify_watches != 0) {
        cgroup_events_mark(group, what);
    }
}

/** Admit a new thread unless it would take a group past its limit, as
 * Linux's pids_try_charge: EAGAIN, counted in pids.events.local of the group
 * whose limit it met, and in pids.events of that group and of those above it,
 * as Linux's pids_event counts it on the unified hierarchy. */
static int pids_can_fork(struct cgroup *group, struct process *child)
{
    struct cgroup *g;

    (void)child;
    for (g = group; g; g = cgroup_parent(g)) {
        struct pids_state *s = pids_of(g);

        if (cgroup_enabled(g, &pids_controller) && s->max != CTL_MAX && s->count >= s->max) {
            break;
        }
    }
    if (g) {
        count_event(g, &pids_of(g)->local, CGROUP_TELL_PIDS_LOCAL);
        for (; cgroup_parent(g); g = cgroup_parent(g)) {
            count_event(g, &pids_of(g)->events, CGROUP_TELL_PIDS);
        }
        return -EAGAIN;
    }
    pids_charge(group, 1);
    return 0;
}

/** Give back the charge of a fork that failed after admission. */
static void pids_cancel_fork(struct cgroup *group, struct process *child)
{
    (void)child;
    pids_charge(group, -1);
}

/** Give back the charge of a thread that ends. */
static void pids_exit(struct cgroup *group, struct process *thread)
{
    (void)thread;
    pids_charge(group, -1);
}

/** Move the charges of a migrated process, whatever the new group's limit,
 * as Linux's pids_attach. */
static void pids_attach(struct cgroup *from, struct cgroup *to, struct process *thread)
{
    long n = live_threads(thread);

    pids_charge(to, n);
    pids_charge(from, -n);
}

/** pids.current. */
static int32_t current_read(struct cgroup *group, void *state, void *buf, uint32_t count,
                            uint64_t offset)
{
    struct ctl_text t;

    (void)group;
    ctl_text_init(&t, buf, count, offset);
    ctl_num(&t, figure(&((struct pids_state *)state)->count));
    ctl_put(&t, "\n");
    return (int32_t)t.used;
}

/** pids.peak. */
static int32_t peak_read(struct cgroup *group, void *state, void *buf, uint32_t count,
                         uint64_t offset)
{
    struct ctl_text t;

    (void)group;
    ctl_text_init(&t, buf, count, offset);
    ctl_num(&t, figure(&((struct pids_state *)state)->peak));
    ctl_put(&t, "\n");
    return (int32_t)t.used;
}

/** pids.max. */
static int32_t max_read(struct cgroup *group, void *state, void *buf, uint32_t count,
                        uint64_t offset)
{
    struct ctl_text t;

    (void)group;
    ctl_text_init(&t, buf, count, offset);
    ctl_max(&t, figure(&((struct pids_state *)state)->max));
    return (int32_t)t.used;
}

/** Set pids.max, "max" or a count up to PID_MAX_LIMIT, which takes effect at
 * the next fork and leaves the threads already there alone. The root has no
 * limit. */
static int32_t max_write(struct cgroup *group, void *state, const void *buf, uint32_t count)
{
    uint64_t v;
    uint32_t flags;

    if (!cgroup_parent(group) || ctl_parse_max(buf, count, &v) ||
        (v != CTL_MAX && v > PID_MAX_LIMIT)) {
        return -EINVAL;
    }
    flags = css_set_lock_take();
    ((struct pids_state *)state)->max = v;
    css_set_lock_give(flags);
    return (int32_t)count;
}

/** pids.events. */
static int32_t events_read(struct cgroup *group, void *state, void *buf, uint32_t count,
                           uint64_t offset)
{
    struct ctl_text t;

    (void)group;
    ctl_text_init(&t, buf, count, offset);
    ctl_pair(&t, "max", figure(&((struct pids_state *)state)->events));
    return (int32_t)t.used;
}

/** pids.events.local. */
static int32_t local_read(struct cgroup *group, void *state, void *buf, uint32_t count,
                          uint64_t offset)
{
    struct ctl_text t;

    (void)group;
    ctl_text_init(&t, buf, count, offset);
    ctl_pair(&t, "max", figure(&((struct pids_state *)state)->local));
    return (int32_t)t.used;
}

/* Where `pids_files` has the files of events. */
#define FILE_EVENTS 1
#define FILE_LOCAL  2

static const struct cgroup_file pids_files[] = {
    {"pids.current", 0444, current_read, NULL},    {"pids.events", 0444, events_read, NULL},
    {"pids.events.local", 0444, local_read, NULL}, {"pids.max", 0644, max_read, max_write},
    {"pids.peak", 0444, peak_read, NULL},
};

void pids_events_told(struct cgroup *group, unsigned int what)
{
    if (what & CGROUP_TELL_PIDS) {
        cgroup2_file_changed(group, &pids_files[FILE_EVENTS]);
    }
    if (what & CGROUP_TELL_PIDS_LOCAL) {
        cgroup2_file_changed(group, &pids_files[FILE_LOCAL]);
    }
}

static const struct cgroup_controller pids_controller = {"pids",
                                                         pids_files,
                                                         sizeof(pids_files) / sizeof(pids_files[0]),
                                                         sizeof(struct pids_state),
                                                         pids_online,
                                                         NULL,
                                                         pids_can_fork,
                                                         pids_cancel_fork,
                                                         NULL,
                                                         pids_exit,
                                                         NULL,
                                                         pids_attach,
                                                         NULL,
                                                         NULL};

int pids_register(void)
{
    return cgroup_register(&pids_controller);
}
