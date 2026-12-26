/*
 * freezer.c: cgroup.freeze, which keeps every thread of a group and the
 * groups below it out of user mode until the group is thawed, and the
 * frozen state cgroup.events reports, as Linux's kernel/cgroup/freezer.c.
 */

#include "controllers.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstd.h"
#include "../cgroup/tree.h"
#include "../process.h"
#include "../tgroup.h"
#include "../wait_queue.h"

/* A group's freeze. A write holds `cgroup_mutex` and `css_set_lock`, which
 * also keeps each thread's `cgroup_freeze` and `cgroup_parked`. */
struct freezer_state {
    uint32_t freeze;    /* cgroup.freeze as written */
    uint32_t effective; /* this group or one above it is frozen */
};

static const struct cgroup_controller freezer_controller;

/* The threads parked in a frozen group (`freezer_park`). */
static wait_queue_t freeze_wq;

/** A group's state. */
static struct freezer_state *freezer_of(const struct cgroup *group)
{
    return cgroup_state(group, &freezer_controller);
}

/** The next group after `g` in a walk of the groups at and below `top`,
 * each before its children, or NULL at the end. Under `cgroup_mutex`. */
static struct cgroup *walk_next(struct cgroup *g, const struct cgroup *top)
{
    if (g->children) {
        return g->children;
    }
    for (; g != top; g = g->parent) {
        if (g->next) {
            return g->next;
        }
    }
    return NULL;
}

/** Whether a thread counts as frozen: parked in the freezer, or stopped,
 * as Linux's do_signal_stop enters the frozen state too. */
static int thread_frozen(const struct process *t)
{
    return t->cgroup_parked || t->state == PROC_STOPPED;
}

/** Whether `group` is frozen now: frozen by its own freeze or one above
 * it, and each live thread at or below it frozen, but `gone`, which is
 * ending. An empty frozen group is frozen. Under `css_set_lock`. */
static int frozen_now(struct cgroup *group, const struct process *gone)
{
    const struct process *t;
    uint32_t flags;
    int frozen = 1;

    if (!freezer_of(group)->effective) {
        return 0;
    }
    flags = tasklist_read_lock();
    proc_for_each(t)
    {
        if (t != gone && cgroup_live(t) && !thread_frozen(t) &&
            cgroup_contains(group, cgroup_member(t))) {
            frozen = 0;
            break;
        }
    }
    tasklist_read_unlock(flags);
    return frozen;
}

/** Set cgroup.events' frozen of `group` from what it is now, and note the
 * change for the watchers of the file. Under `css_set_lock`. */
static void refresh(struct cgroup *group, const struct process *gone)
{
    unsigned int frozen = (unsigned int)frozen_now(group, gone);

    if (frozen != group->frozen) {
        group->frozen = frozen;
        cgroup_events_mark(group, CGROUP_TELL_EVENTS);
    }
}

/** `refresh` at `group` and each group above it but the root. Under
 * `css_set_lock`. */
static void refresh_up(struct cgroup *group, const struct process *gone)
{
    for (; cgroup_parent(group); group = cgroup_parent(group)) {
        refresh(group, gone);
    }
}

/** Give `t` its group's freeze: a thread newly frozen is sent to the park,
 * and the return is nonzero for one thawed, whose park the caller wakes. */
static int thread_set(struct process *t, struct cgroup *group)
{
    uint8_t want = (uint8_t)(freezer_of(group)->effective != 0);

    if (t->cgroup_freeze == want) {
        return 0;
    }
    t->cgroup_freeze = want;
    if (want) {
        signal_park_kick(t);
        return 0;
    }
    return 1;
}

/** Start a group frozen when its parent is, as Linux's cgroup_create
 * inherits the parent's freeze; an empty frozen group is frozen. */
static int freezer_online(struct cgroup *group, void *state)
{
    struct freezer_state *s = state;
    struct cgroup *parent = cgroup_parent(group);

    s->effective = parent && freezer_of(parent)->effective;
    group->frozen = s->effective;
    return 0;
}

/** Give a new thread its group's freeze, which it takes at its first
 * return to user mode, as a clone into a frozen group does on Linux. */
static void freezer_fork(struct cgroup *group, struct process *child)
{
    child->cgroup_parked = 0;
    child->cgroup_freeze = (uint8_t)(freezer_of(group)->effective != 0);
}

/** An ending thread may leave its group frozen. */
static void freezer_exit(struct cgroup *group, struct process *thread)
{
    refresh_up(group, thread);
}

/** Give the live threads of a migrated process the new group's freeze, as
 * Linux's cgroup_freezer_migrate_task, and judge both groups again. */
static void freezer_attach(struct cgroup *from, struct cgroup *to, struct process *thread)
{
    struct process *t;
    int thawed = 0;

    rcu_read_lock();
    tgroup_for_each(t, thread->tg)
    {
        if (cgroup_live(t)) {
            thawed |= thread_set(t, to);
        }
    }
    rcu_read_unlock();
    if (thawed) {
        wq_wake_all(&freeze_wq);
    }
    refresh_up(from, NULL);
    refresh_up(to, NULL);
}

/** The end of a frozen thread's wait: a thaw, or a SIGKILL. */
static int thaw_due(void *arg)
{
    return !((const struct process *)arg)->cgroup_freeze || signal_kill_pending();
}

/** Count the caller as parked, or no longer, and judge its groups again,
 * but at a SIGKILL that lets it go, which its end judges. */
static void park_count(int parked)
{
    int judged = parked || !signal_kill_pending();
    uint32_t flags = css_set_lock_take();

    current_proc->cgroup_parked = (uint8_t)parked;
    if (judged) {
        refresh_up(cgroup_member(current_proc), NULL);
    }
    css_set_lock_give(flags);
    cgroup_events_tell();
}

/**
 * The park of a thread in a frozen group, as Linux's do_freezer_trap: wait for
 * the thaw or a SIGKILL, with the thread counted frozen meanwhile. Returns 1
 * when it waited. At the thread's return to user mode, with no lock held.
 */
int freezer_park(void)
{
    struct process *self = current_proc;

    if (!self->cgroup_freeze) {
        return 0;
    }
    park_count(1);
    (void)wq_wait_event_killable(&freeze_wq, thaw_due, self, "do_freezer_trap");
    park_count(0);
    return 1;
}

/** cgroup.freeze. */
static int32_t freeze_read(struct cgroup *group, void *state, void *buf, uint32_t count,
                           uint64_t offset)
{
    struct ctl_text t;

    (void)group;
    ctl_text_init(&t, buf, count, offset);
    ctl_num(&t, ((struct freezer_state *)state)->freeze);
    ctl_put(&t, "\n");
    return (int32_t)t.used;
}

/** Give the groups at and below `group` the freeze in effect, and each live
 * thread there its group's, with `cgroup_mutex` held. Nonzero when a thread
 * was thawed. */
static int freeze_spread(struct cgroup *group)
{
    struct cgroup *g;
    struct process *t;
    uint32_t flags = css_set_lock_take(), list;
    int thawed = 0;

    for (g = group; g; g = walk_next(g, group)) {
        freezer_of(g)->effective = freezer_of(g)->freeze || freezer_of(cgroup_parent(g))->effective;
    }
    list = tasklist_read_lock();
    proc_for_each(t)
    {
        if (cgroup_live(t) && cgroup_contains(group, cgroup_member(t))) {
            thawed |= thread_set(t, cgroup_member(t));
        }
    }
    tasklist_read_unlock(list);
    css_set_lock_give(flags);
    return thawed;
}

/**
 * Set cgroup.freeze, 0 or 1, as Linux's cgroup_freeze: the groups at and
 * below this one take the freeze in effect, each live thread there is
 * sent to the park or let out of it, and each group's frozen state is
 * judged again, in a hold of `css_set_lock` for each group; a group goes on
 * to frozen as its last thread parks. The root cannot be frozen.
 */
static int32_t freeze_write(struct cgroup *group, void *state, const void *buf, uint32_t count)
{
    struct freezer_state *s = state;
    struct cgroup *g;
    long long v;
    uint32_t flags;

    if (!cgroup_parent(group) || k_strtoll(buf, count, &v) || v < 0 || v > 1) {
        return -EINVAL;
    }
    cgroup_lock();
    if (group->removed) {
        cgroup_unlock();
        return -ENODEV;
    }
    s->freeze = (uint32_t)v;
    if (freeze_spread(group)) {
        wq_wake_all(&freeze_wq);
    }
    for (g = group; g; g = walk_next(g, group)) {
        flags = css_set_lock_take();
        refresh(g, NULL);
        css_set_lock_give(flags);
    }
    flags = css_set_lock_take();
    refresh_up(cgroup_parent(group), NULL);
    css_set_lock_give(flags);
    cgroup_unlock();
    cgroup_events_tell();
    return (int32_t)count;
}

static const struct cgroup_file freezer_files[] = {
    {"cgroup.freeze", 0644, freeze_read, freeze_write},
};

static const struct cgroup_controller freezer_controller = {
    NULL,           freezer_files, 1,    sizeof(struct freezer_state),
    freezer_online, NULL,          NULL, NULL,
    freezer_fork,   freezer_exit,  NULL, freezer_attach,
    NULL,           NULL};

int freezer_register(void)
{
    wait_queue_init_named(&freeze_wq, "freeze_wq");
    return cgroup_register(&freezer_controller);
}
