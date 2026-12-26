/* The unified cgroup tree, controller state and process membership. */

#include "tree.h"

#include "../../arch/arch.h"
#include "../../component.h"
#include "../../fs/cgroup2/cgroup2.h"
#include "../../fs/procfs.h"
#include "../../fs/synthfs.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../lib/rcu.h"
#include "../../lib/refcount.h"
#include "../../lib/spinlock.h"
#include "../../mm/kheap.h"
#include "../../mm/psi.h"
#include "../../panic.h"
#include "../controllers/controllers.h"
#include "../mutex.h"
#include "../proc_hooks.h"
#include "../process.h"
#include "../sched.h"
#include "../tgroup.h"
#include "../wait_queue.h"

static struct cgroup root;
static uint64_t next_ino = 2;
static const struct cgroup_controller *controllers[CGROUP_CONTROLLERS];
static unsigned int controller_count;
static struct cgroup *(*namespace_root)(const struct process *);
static void (*population_notify)(struct cgroup *);

/* The hierarchy's locks (tree.h). */
static struct mutex cgroup_mutex;
static struct rwsem cgroup_threadgroup_rwsem;
static struct spinlock css_set_lock = SPINLOCK_INIT_NAMED("css_set_lock");

/* The renames so far, twice, odd while one is under way, as Linux's seqcount.
 * Written under `css_set_lock`. */
static volatile uint32_t rename_seq;

/* The groups whose events files changed since their watchers were told, each
 * with a reference, under `css_set_lock`; and those whose last reference went,
 * under `dead_lock`, under which nothing is taken. The hierarchy's thread
 * (`work_main`) reads both without a lock as a hint. */
static struct cgroup *volatile changed_groups;
static struct cgroup *volatile dead_groups;
static struct spinlock dead_lock = SPINLOCK_INIT_NAMED("cgroup_dead");
static wait_queue_t work_wq;

void cgroup_lock(void)
{
    mutex_lock(&cgroup_mutex);
}

void cgroup_unlock(void)
{
    mutex_unlock(&cgroup_mutex);
}

void cgroup_change_begin(void)
{
    down_read(&cgroup_threadgroup_rwsem);
}

void cgroup_change_end(void)
{
    up_read(&cgroup_threadgroup_rwsem);
}

void cgroup_attach_lock(void)
{
    down_write(&cgroup_threadgroup_rwsem);
}

void cgroup_attach_unlock(void)
{
    up_write(&cgroup_threadgroup_rwsem);
}

uint32_t css_set_lock_take(void)
{
    return spin_lock_irqsave(&css_set_lock);
}

void css_set_lock_give(uint32_t flags)
{
    spin_unlock_irqrestore(&css_set_lock, flags);
}

int cgroup_name_eq(const char *name, const char *s, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++) {
        if (name[i] != s[i] || name[i] == 0) {
            return 0;
        }
    }
    return name[len] == 0;
}

struct cgroup *cgroup_root(void)
{
    return &root;
}

struct cgroup *cgroup_member(const struct process *thread)
{
    const struct css_set *set = thread ? rcu_dereference(struct css_set, thread->cgroups) : NULL;

    return set ? set->group : &root;
}

struct cgroup *cgroup_parent(const struct cgroup *group)
{
    return group->parent;
}

struct cgroup *cgroup_member_get(const struct process *thread)
{
    uint32_t flags = css_set_lock_take();
    struct cgroup *group = cgroup_member(thread);

    cgroup_get(group);
    css_set_lock_give(flags);
    return group;
}

void cgroup_get(struct cgroup *group)
{
    if (group != &root) {
        ref_get(&group->refs);
    }
}

int cgroup_get_live(struct cgroup *group)
{
    return group == &root || ref_get_live(&group->refs);
}

void cgroup_put(struct cgroup *group)
{
    uint32_t flags;

    if (group == &root || !ref_put(&group->refs)) {
        return;
    }
    flags = spin_lock_irqsave(&dead_lock);
    group->dead_next = dead_groups;
    dead_groups = group;
    spin_unlock_irqrestore(&dead_lock, flags);
    wq_wake_all(&work_wq);
}

/** Drop one controller's state for a group before freeing the group. */
static void state_drop(struct cgroup *group, unsigned int index)
{
    const struct cgroup_controller *controller = controllers[index];

    if (controller->offline) {
        controller->offline(group, group->states[index]);
    }
    kfree(group->states[index]);
    group->states[index] = NULL;
}

/** Free a group that nothing refers to, its first `states` controllers'
 * states with it. */
static void group_free(struct cgroup *group, unsigned int states)
{
    while (states != 0) {
        state_drop(group, --states);
    }
    psi_group_free(group->psi);
    kfree(group->nodes);
    kfree(group);
}

/** Free the groups whose last reference went, a grace period after they are
 * found, as Linux's css_release_work_fn and css_free_rwork_fn: each stops
 * counting as dying in those above it, and drops its reference to its
 * parent. */
static void dead_pass(void)
{
    struct cgroup *group, *next, *above;
    uint32_t flags = spin_lock_irqsave(&dead_lock);

    group = dead_groups;
    dead_groups = NULL;
    spin_unlock_irqrestore(&dead_lock, flags);
    if (!group) {
        return;
    }
    flags = css_set_lock_take();
    for (next = group; next; next = next->dead_next) {
        for (above = next->parent; above; above = above->parent) {
            above->dying--;
        }
    }
    css_set_lock_give(flags);
    synchronize_rcu();
    for (; group; group = next) {
        next = group->dead_next;
        above = group->parent;
        group_free(group, controller_count);
        cgroup_put(above);
    }
}

void cgroup_events_mark(struct cgroup *group, unsigned int what)
{
    if (!group->changed) {
        cgroup_get(group);
        group->changed_next = changed_groups;
        changed_groups = group;
    }
    group->changed |= what;
}

/** Tell the watchers of the files noted so far, whose groups are each kept by
 * the reference it was noted with. */
static void events_flush(void)
{
    struct cgroup *group;
    unsigned int what = 0;
    uint32_t flags;

    for (;;) {
        flags = css_set_lock_take();
        group = changed_groups;
        if (group) {
            changed_groups = group->changed_next;
            what = group->changed;
            group->changed = 0;
        }
        css_set_lock_give(flags);
        if (!group) {
            return;
        }
        if ((what & CGROUP_TELL_EVENTS) && population_notify) {
            population_notify(group);
        }
        pids_events_told(group, what);
        cgroup_put(group);
    }
}

void cgroup_events_tell(void)
{
    if (changed_groups) {
        wq_wake_all(&work_wq);
    }
}

/** Whether the hierarchy's thread has work, read without the locks: the wake
 * after each addition makes it look again. */
static int work_due(void *arg)
{
    (void)arg;
    return changed_groups != NULL || dead_groups != NULL;
}

/** The hierarchy's thread, as Linux's cgroup_destroy_wq and kernfs_notify's
 * work. A change it tells of has a reference to its group, and a group it
 * frees has none left. */
static void work_main(void)
{
    arch_irq_enable();
    for (;;) {
        (void)wq_wait_event_idle(&work_wq, work_due, NULL);
        events_flush();
        dead_pass();
    }
}

int cgroup_contains(const struct cgroup *ancestor, const struct cgroup *group)
{
    for (; group; group = group->parent) {
        if (group == ancestor) {
            return 1;
        }
    }
    return 0;
}

/** Return the group's distance from the unified root. */
static unsigned int depth(const struct cgroup *group)
{
    unsigned int n = 0;

    for (; group->parent; group = group->parent) {
        n++;
    }
    return n;
}

struct cgroup *cgroup_common(struct cgroup *a, struct cgroup *b)
{
    unsigned int ad = depth(a), bd = depth(b);

    while (ad > bd) {
        a = a->parent;
        ad--;
    }
    while (bd > ad) {
        b = b->parent;
        bd--;
    }
    while (a != b) {
        a = a->parent;
        b = b->parent;
    }
    return a;
}

void cgroup_register_namespace(struct cgroup *(*root_of)(const struct process *thread))
{
    namespace_root = root_of;
}

struct cgroup *cgroup_private_root(const struct process *thread)
{
    return namespace_root ? namespace_root(thread) : NULL;
}

struct cgroup *cgroup_ns_root(const struct process *thread)
{
    struct cgroup *group = cgroup_private_root(thread);

    return group ? group : &root;
}

int cgroup_path(struct cgroup *group, struct cgroup *base, char *buf, uint32_t cap)
{
    struct cgroup *common = cgroup_common(group, base);
    uint32_t start = cap;
    const char *name;
    size_t len;

    if (cap < 2) {
        return -ENAMETOOLONG;
    }
    buf[--start] = 0;
    while (group != common || base != common) {
        if (group != common) {
            name = group->name;
            group = group->parent;
        } else {
            name = "..";
            base = base->parent;
        }
        len = k_strlen(name);
        if (start <= len) {
            return -ENAMETOOLONG;
        }
        start -= (uint32_t)len;
        k_memcpy(buf + start, name, len);
        buf[--start] = '/';
    }
    if (start == cap - 1) {
        buf[--start] = '/';
    }
    k_memmove(buf, buf + start, cap - start);
    return 0;
}

const struct cgroup_controller *cgroup_controller_at(unsigned int index)
{
    return index < controller_count ? controllers[index] : NULL;
}

/** Find the index of a registered controller, or the table size. */
static unsigned int controller_index(const struct cgroup_controller *controller)
{
    unsigned int i;

    for (i = 0; i < controller_count; i++) {
        if (controllers[i] == controller) {
            break;
        }
    }
    return i;
}

void *cgroup_state(const struct cgroup *group, const struct cgroup_controller *controller)
{
    unsigned int i = controller_index(controller);

    return i < controller_count ? group->states[i] : NULL;
}

unsigned int cgroup_available(const struct cgroup *group)
{
    unsigned int i, mask = 0;

    if (group->parent) {
        return group->parent->subtree;
    }
    for (i = 0; i < controller_count; i++) {
        if (controllers[i]->name) {
            mask |= 1u << i;
        }
    }
    return mask;
}

int cgroup_enabled(const struct cgroup *group, const struct cgroup_controller *controller)
{
    unsigned int i = controller_index(controller);

    return i < controller_count && (!controller->name || ((cgroup_available(group) >> i) & 1u));
}

/** Allocate and initialize one controller's state. On failure its
 * online callback has released anything it took. */
static int state_make(struct cgroup *group, unsigned int i)
{
    const struct cgroup_controller *c = controllers[i];
    int rc;

    if (c->state_size) {
        group->states[i] = kzalloc(c->state_size);
        if (!group->states[i]) {
            return -ENOMEM;
        }
    }
    rc = c->online ? c->online(group, group->states[i]) : 0;
    if (rc) {
        kfree(group->states[i]);
        group->states[i] = NULL;
    }
    return rc;
}

int cgroup_register(const struct cgroup_controller *controller)
{
    unsigned int i;
    int rc;

    if (controller_count == CGROUP_CONTROLLERS || controller->file_count > 4096u) {
        return -ENOSPC;
    }
    for (i = 0; i < controller_count; i++) {
        const char *name = controllers[i]->name;

        if (controllers[i] == controller ||
            (name && controller->name &&
             cgroup_name_eq(name, controller->name, k_strlen(controller->name)))) {
            return -EEXIST;
        }
    }
    controllers[controller_count++] = controller;
    rc = state_make(&root, i);
    if (rc) {
        controllers[--controller_count] = NULL;
    }
    return rc;
}

void cgroup_discard(struct cgroup *group)
{
    group_free(group, controller_count);
}

int cgroup_create(struct cgroup *parent, const char *name, struct cgroup **out)
{
    struct cgroup *group;
    unsigned int i;
    int rc;

    if (parent->removed) {
        return -ENOENT;
    }
    group = kzalloc(sizeof(*group));
    if (!group) {
        return -ENOMEM;
    }
    group->css.group = group;
    group->parent = parent;
    k_memcpy(group->name, name, k_strlen(name) + 1);
    group->psi = psi_group_new(parent == &root);
    if (!group->psi) {
        kfree(group);
        return -ENOMEM;
    }
    for (i = 0; i < controller_count; i++) {
        rc = state_make(group, i);
        if (rc) {
            group_free(group, i);
            return rc;
        }
    }
    group->ino = next_ino++;
    *out = group;
    return 0;
}

void cgroup_link(struct cgroup *group)
{
    struct cgroup *parent = group->parent;
    uint32_t flags;

    group->refs = 1;
    cgroup_get(parent);
    group->next = parent->children;
    rcu_assign_pointer(parent->children, group);
    parent->subdirs++;
    flags = css_set_lock_take();
    for (; parent; parent = parent->parent) {
        parent->descendants++;
    }
    css_set_lock_give(flags);
}

int cgroup_remove(struct cgroup *group)
{
    struct cgroup **link, *parent;
    uint32_t flags;

    if (!group->parent || group->children) {
        return -EBUSY;
    }
    if (group->removed) {
        return -ENOENT;
    }
    flags = css_set_lock_take();
    if (group->threads) {
        css_set_lock_give(flags);
        return -EBUSY;
    }
    group->removed = 1;
    for (parent = group->parent; parent; parent = parent->parent) {
        parent->descendants--;
        parent->dying++;
    }
    css_set_lock_give(flags);
    flags = sched_lock_take();
    group->parent->cpu_ns += group->cpu_ns;
    group->cpu_folded = 1;
    sched_lock_give(flags);
    link = &group->parent->children;
    while (*link != group) {
        link = &(*link)->next;
    }
    rcu_assign_pointer(*link, group->next);
    group->parent->subdirs--;
    cgroup_put(group);
    return 0;
}

/** The scheduler's lock keeps a removal from giving a group's time to its
 * parent between the reads of the two: a group whose time the parent has
 * (`cpu_folded`), which may still be met on its way out of the list, is not
 * counted again. */
uint64_t cgroup_cpu_ns(const struct cgroup *group)
{
    const struct cgroup *g = group, *next;
    uint32_t irq = sched_lock_take();
    uint64_t ns = 0;

    rcu_read_lock();
    for (;;) {
        ns += g == group || !g->cpu_folded ? g->cpu_ns : 0;
        next = rcu_dereference(struct cgroup, g->children);
        while (!next && g != group) {
            next = rcu_dereference(struct cgroup, g->next);
            g = g->parent;
        }
        if (!next) {
            break;
        }
        g = next;
    }
    rcu_read_unlock();
    sched_lock_give(irq);
    return ns;
}

void cgroup_rename(struct cgroup *group, const char *name)
{
    uint32_t flags = css_set_lock_take();

    rename_seq++;
    k_barrier();
    k_memcpy(group->name, name, k_strlen(name) + 1);
    k_barrier();
    rename_seq++;
    css_set_lock_give(flags);
}

uint32_t cgroup_names_begin(void)
{
    uint32_t seq;

    while ((seq = rename_seq) & 1u) {
        arch_relax();
    }
    k_barrier();
    return seq;
}

int cgroup_names_retry(uint32_t seq)
{
    k_barrier();
    return rename_seq != seq;
}

int cgroup_set_subtree(struct cgroup *group, unsigned int mask)
{
    struct cgroup *child;
    uint32_t irq;

    if (mask & ~cgroup_available(group)) {
        return -ENOENT;
    }
    if (group->parent && group->threads && mask) {
        return -EBUSY;
    }
    for (child = group->children; child; child = child->next) {
        if (child->subtree & ~mask) {
            return -EBUSY;
        }
    }
    irq = sched_lock_take();
    group->subtree = mask;
    sched_lock_give(irq);
    return 0;
}

void cgroup_set_population_notify(void (*notify)(struct cgroup *group))
{
    population_notify = notify;
}

/** Apply a population change up to, excluding, the common ancestor. Under
 * `css_set_lock`. */
static void population_add(struct cgroup *group, struct cgroup *stop, int n)
{
    for (; group != stop && group != &root; group = group->parent) {
        unsigned int old = group->populated;

        group->populated += n;
        if ((old == 0) != (group->populated == 0)) {
            cgroup_events_mark(group, CGROUP_TELL_EVENTS);
        }
    }
}

int cgroup_counted(const struct process *thread)
{
    return thread->state != PROC_UNUSED && thread->state != PROC_ZOMBIE && !thread->cgroup_left &&
           !proc_is_kthread(thread) && thread->pid != 0;
}

int cgroup_live(const struct process *thread)
{
    return cgroup_counted(thread) && !thread->exit_begun;
}

int cgroup_counts_process(const struct cgroup *group, const struct process *p)
{
    const struct process *t;

    tgroup_for_each(t, p->tg)
    {
        if (cgroup_counted(t) && cgroup_member(t) == group) {
            return 1;
        }
    }
    return 0;
}

struct process *cgroup_live_thread(const struct process *p)
{
    struct process *t;

    rcu_read_lock();
    tgroup_for_each(t, p->tg)
    {
        if (cgroup_live(t)) {
            break;
        }
    }
    rcu_read_unlock();
    return t;
}

/** Replace a thread's membership while the scheduler cannot charge it. Under
 * `css_set_lock`. */
static void membership_set(struct process *thread, struct cgroup *group)
{
    uint32_t irq = sched_lock_take();

    thread->cgroups = group ? &group->css : NULL;
    sched_lock_give(irq);
}

/** Give every controller a chance to refuse a process migration. */
static int may_attach(struct cgroup *from, struct cgroup *to, struct process *thread)
{
    unsigned int i;

    for (i = 0; i < controller_count; i++) {
        const struct cgroup_controller *c = controllers[i];
        int rc = c->can_attach ? c->can_attach(from, to, thread) : 0;

        if (rc) {
            return rc;
        }
    }
    return 0;
}

/** Move and count every live thread of the process in one domain. Under
 * `css_set_lock`. */
static unsigned int move_threads(struct cgroup *from, struct cgroup *to,
                                 const struct process *thread)
{
    struct process *p;
    unsigned int n = 0;
    uint32_t flags = tasklist_read_lock(), irq = sched_lock_take();

    tgroup_for_each(p, thread->tg)
    {
        if (cgroup_live(p)) {
            cgroup_get(to);
            p->cgroups = &to->css;
            n++;
        }
    }
    sched_lock_give(irq);
    tasklist_read_unlock(flags);
    if (from != &root) {
        from->threads -= n;
    }
    if (to != &root) {
        to->threads += n;
    }
    return n;
}

struct process *cgroup_live_thread_ref(const struct process *p)
{
    struct process *t;

    rcu_read_lock();
    t = cgroup_live_thread(p);
    if (t && !ref_get_live(&t->refs)) {
        t = NULL;
    }
    rcu_read_unlock();
    return t;
}

/** `cgroup_move` of the process of its live thread `thread`, which the
 * caller holds. The threads, the counts and the controllers change in one
 * hold of `css_set_lock`. */
static int move_process(struct cgroup *to, struct process *thread)
{
    struct cgroup *from = cgroup_member(thread), *common;
    unsigned int i, n;
    uint32_t flags;
    int rc;

    if (to == from) {
        return 0;
    }
    if (to->removed) {
        return -ENOENT;
    }
    if (to->parent && to->subtree) {
        return -EBUSY;
    }
    rc = may_attach(from, to, thread);
    if (rc) {
        return rc;
    }
    common = cgroup_common(from, to);
    flags = css_set_lock_take();
    n = move_threads(from, to, thread);
    population_add(from, common, -(int)n);
    population_add(to, common, (int)n);
    for (i = 0; i < controller_count; i++) {
        if (controllers[i]->attach) {
            controllers[i]->attach(from, to, thread);
        }
    }
    css_set_lock_give(flags);
    cgroup_events_tell();
    while (n-- != 0) {
        cgroup_put(from);
    }
    return 0;
}

int cgroup_move(struct cgroup *to, struct process *thread)
{
    int rc = -ESRCH;

    thread = cgroup_live_thread_ref(thread);
    if (thread) {
        rc = move_process(to, thread);
        proc_ref_put(thread);
    }
    return rc;
}

int cgroup_fork_into(struct process *child, struct cgroup *dst)
{
    uint32_t flags;

    if (dst->parent && dst->subtree) {
        return -EBUSY;
    }
    cgroup_get(dst);
    flags = css_set_lock_take();
    membership_set(child, dst);
    css_set_lock_give(flags);
    return 0;
}

/** End the admission of a fork: a migration may move its process again, and
 * the tree change when the child was given a group by descriptor. */
static void fork_over(void)
{
    cgroup_change_end();
    if (mutex_held(&cgroup_mutex)) {
        cgroup_unlock();
    }
}

/** Undo admission of the first n controllers in reverse order. Under
 * `css_set_lock`. */
static void cancel_fork(struct cgroup *group, struct process *child, unsigned int n)
{
    while (n != 0) {
        const struct cgroup_controller *c = controllers[--n];

        if (c->cancel_fork) {
            c->cancel_fork(group, child);
        }
    }
}

/** Reserve the inherited group and ask each controller for admission. An
 * admitted fork keeps migrations out until `group_fork` or
 * `group_cancel_fork`. */
static int group_can_fork(struct process *parent, struct process *child, uint32_t clone_flags)
{
    struct cgroup *group;
    unsigned int i;
    uint32_t flags;
    int rc = 0;

    (void)clone_flags;
    cgroup_change_begin();
    flags = css_set_lock_take();
    group = cgroup_member(child->cgroups ? child : parent);
    if (!child->cgroups) {
        cgroup_get(group);
        membership_set(child, group);
    }
    for (i = 0; i < controller_count && rc == 0; i++) {
        const struct cgroup_controller *c = controllers[i];

        rc = c->can_fork ? c->can_fork(group, child) : 0;
    }
    if (rc) {
        cancel_fork(group, child, i - 1);
    }
    css_set_lock_give(flags);
    if (rc) {
        fork_over();
        cgroup_events_tell();
    }
    return rc;
}

/** Cancel a successful admission. Release drops the membership reference. */
static void group_cancel_fork(struct process *parent, struct process *child, uint32_t clone_flags)
{
    uint32_t flags = css_set_lock_take();

    (void)parent;
    (void)clone_flags;
    cancel_fork(cgroup_member(child), child, controller_count);
    css_set_lock_give(flags);
    fork_over();
}

/** Publish a new thread's membership before making it runnable. */
static void group_fork(struct process *parent, struct process *child, uint32_t clone_flags)
{
    uint32_t flags = css_set_lock_take();
    struct cgroup *group = cgroup_member(child);
    unsigned int i;

    (void)parent;
    (void)clone_flags;
    if (group != &root) {
        group->threads++;
        population_add(group, &root, 1);
    }
    for (i = 0; i < controller_count; i++) {
        if (controllers[i]->fork) {
            controllers[i]->fork(group, child);
        }
    }
    css_set_lock_give(flags);
    fork_over();
    cgroup_events_tell();
}

/** Uncount the exiting thread and take it out of the group's lists, in one
 * hold of `css_set_lock`, as Linux's cgroup_exit does, retaining its group
 * until it is reaped. No migration moves it since it began to end
 * (`cgroup_change_begin`). */
static void group_exit(struct process *thread)
{
    uint32_t flags = css_set_lock_take();
    struct cgroup *group = cgroup_member(thread);
    unsigned int i;

    for (i = 0; i < controller_count; i++) {
        if (controllers[i]->exit) {
            controllers[i]->exit(group, thread);
        }
    }
    thread->cgroup_left = 1;
    if (group != &root) {
        group->threads--;
        population_add(group, &root, -1);
    }
    css_set_lock_give(flags);
    cgroup_events_tell();
}

/** Release the group on reaping a thread or discarding a failed fork. */
static void group_release(struct process *thread)
{
    struct cgroup *group;
    uint32_t flags;

    if (thread->cgroups) {
        flags = css_set_lock_take();
        group = cgroup_member(thread);
        membership_set(thread, NULL);
        css_set_lock_give(flags);
        cgroup_put(group);
    }
}

/** Account runtime to the thread's group, or to the nearest one above it that
 * is not removed: a thread on its way to its end may outlive its group. */
static void group_charge_time(struct process *thread, uint64_t ns)
{
    struct cgroup *group = cgroup_member(thread);
    struct cgroup *p;
    unsigned int i;

    for (p = group; p->cpu_folded; p = p->parent) {
    }
    p->cpu_ns += ns;
    for (i = 0; i < controller_count; i++) {
        if (controllers[i]->charge_time) {
            controllers[i]->charge_time(group, thread, ns);
        }
    }
}

/** Charge memory and undo the earlier charges when a controller refuses. */
static int group_charge_memory(struct process *thread, long pages)
{
    struct cgroup *group = cgroup_member(thread);
    unsigned int i;

    for (i = 0; i < controller_count; i++) {
        const struct cgroup_controller *c = controllers[i];
        int rc = c->charge_memory ? c->charge_memory(group, thread, pages) : 0;

        if (rc && pages > 0) {
            while (i != 0) {
                c = controllers[--i];
                if (c->charge_memory) {
                    (void)c->charge_memory(group, thread, -pages);
                }
            }
            return rc;
        }
    }
    return 0;
}

static const struct proc_hooks hooks = {
    "cgroup",   group_can_fork, group_cancel_fork, group_fork,         NULL,
    group_exit, group_release,  group_charge_time, group_charge_memory};

/** Write the group's path from the reader's cgroup namespace: that of the
 * thread `p`, or for a leader of a live thread of its process. */
static int show_cgroup(struct procfs_text *t, const struct process *p)
{
    struct process *thread = NULL;
    char *path = kmalloc(4096);
    uint32_t flags;
    int rc;

    if (!path) {
        return -ENOMEM;
    }
    if (p->pid == p->tgid) {
        thread = cgroup_live_thread_ref(p);
    }
    flags = css_set_lock_take();
    rc = cgroup_path(cgroup_member(thread ? thread : p), cgroup_ns_root(current_proc), path, 4096);
    css_set_lock_give(flags);
    proc_ref_put(thread);
    if (!rc) {
        procfs_put_str(t, "0::");
        procfs_put_str(t, path);
        procfs_put_char(t, '\n');
    }
    kfree(path);
    return rc;
}

static const struct proc_file_def membership_file = {"cgroup", show_cgroup};

/** Start the single hierarchy before any controller registers. */
void cgroup_start(void)
{
    mutex_init(&cgroup_mutex, "cgroup_mutex");
    rwsem_init(&cgroup_threadgroup_rwsem, "cgroup_threadgroup_rwsem");
    wait_queue_init_named(&work_wq, "cgroup_work_wq");
    root.css.group = &root;
    root.ino = 1;
    if (proc_hooks_register(&hooks) || proc_file_register(&membership_file)) {
        k_panic("cgroup: cannot register process interfaces");
    }
    if (!kthread_create("cgroup_destroy", work_main)) {
        k_panic("cgroup: no thread for cgroup_destroy");
    }
    cgroup2_start();
}
