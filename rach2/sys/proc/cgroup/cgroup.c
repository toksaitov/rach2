/* The unified cgroup tree, controller state and process membership. */

#include "tree.h"

#include "../../component.h"
#include "../../fs/cgroup2/cgroup2.h"
#include "../../fs/procfs.h"
#include "../../fs/synthfs.h"
#include "../../lib/kerrno.h"
#include "../../lib/kirq.h"
#include "../../lib/kstring.h"
#include "../../lib/refcount.h"
#include "../../mm/kheap.h"
#include "../../mm/psi.h"
#include "../../panic.h"
#include "../proc_hooks.h"
#include "../process.h"
#include "../sched.h"
#include "../tgroup.h"

static struct cgroup root;
static uint64_t next_ino = 2;
static const struct cgroup_controller *controllers[CGROUP_CONTROLLERS];
static unsigned int controller_count;
static struct cgroup *(*namespace_root)(const struct process *);
static void (*population_notify)(struct cgroup *);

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
    return thread && thread->cgroups ? thread->cgroups->group : &root;
}

struct cgroup *cgroup_parent(const struct cgroup *group)
{
    return group->parent;
}

void cgroup_get(struct cgroup *group)
{
    uint32_t flags;

    if (group != &root) {
        flags = kirq_save();
        group->refs++;
        kirq_restore(flags);
    }
}

/* The groups with references to drop late. */
static struct cgroup *late_groups;

void cgroup_put_late(struct cgroup *group)
{
    uint32_t flags;

    if (group == &root) {
        return;
    }
    flags = kirq_save();
    if (group->late++ == 0) {
        group->late_next = late_groups;
        late_groups = group;
    }
    kirq_restore(flags);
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

/** Drop `count` references to `group`, and return whether the last one
 * went. */
static int refs_drop(struct cgroup *group, uint32_t count)
{
    uint32_t flags, left;

    if (group == &root) {
        return 0;
    }
    flags = kirq_save();
    group->refs -= count;
    left = group->refs;
    kirq_restore(flags);
    return left == 0;
}

/** Drop `count` references to `group`, and free it with the last, dropping
 * its own reference to its parent in turn. */
static void refs_put(struct cgroup *group, uint32_t count)
{
    while (refs_drop(group, count)) {
        struct cgroup *parent = group->parent;
        unsigned int i;
        struct cgroup *ancestor;

        for (ancestor = parent; ancestor; ancestor = ancestor->parent) {
            ancestor->dying--;
        }
        for (i = controller_count; i != 0; i--) {
            state_drop(group, i - 1);
        }
        psi_group_free(group->psi);
        kfree(group->nodes);
        kfree(group);
        group = parent;
        count = 1;
    }
}

void cgroup_put(struct cgroup *group)
{
    while (late_groups) {
        uint32_t flags = kirq_save();
        struct cgroup *late = late_groups;
        uint32_t count = late->late;

        late_groups = late->late_next;
        late->late = 0;
        kirq_restore(flags);
        refs_put(late, count);
    }
    refs_put(group, 1);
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
    group->psi = psi_group_new();
    if (!group->psi) {
        kfree(group);
        return -ENOMEM;
    }
    for (i = 0; i < controller_count; i++) {
        rc = state_make(group, i);
        if (rc) {
            while (i != 0) {
                state_drop(group, --i);
            }
            psi_group_free(group->psi);
            kfree(group);
            return rc;
        }
    }
    group->ino = next_ino++;
    group->refs = 1;
    cgroup_get(parent);
    group->next = parent->children;
    parent->children = group;
    *out = group;
    for (; parent; parent = parent->parent) {
        parent->descendants++;
    }
    return 0;
}

int cgroup_remove(struct cgroup *group)
{
    struct cgroup **link, *parent;

    if (!group->parent || group->threads || group->children) {
        return -EBUSY;
    }
    if (group->removed) {
        return -ENOENT;
    }
    link = &group->parent->children;
    while (*link != group) {
        link = &(*link)->next;
    }
    *link = group->next;
    group->removed = 1;
    for (parent = group->parent; parent; parent = parent->parent) {
        parent->descendants--;
        parent->dying++;
    }
    cgroup_put(group);
    return 0;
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

/** Apply a population change up to, excluding, the common ancestor. */
static void population_add(struct cgroup *group, struct cgroup *stop, int n)
{
    for (; group != stop && group != &root; group = group->parent) {
        unsigned int old = group->populated;

        group->populated += n;
        if ((old == 0) != (group->populated == 0) && population_notify) {
            population_notify(group);
        }
    }
}

int cgroup_live(const struct process *thread)
{
    return thread->state != PROC_UNUSED && thread->state != PROC_ZOMBIE && !thread->exit_begun &&
           !proc_is_kthread(thread) && thread->pid != 0;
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

/** Replace a thread's membership while the scheduler cannot charge it. */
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

/** Move and count every live thread of the process in one domain. */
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
 * caller holds. */
static int move_process(struct cgroup *to, struct process *thread)
{
    struct cgroup *from = cgroup_member(thread), *common;
    unsigned int i, n;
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
    n = move_threads(from, to, thread);
    common = cgroup_common(from, to);
    population_add(from, common, -(int)n);
    population_add(to, common, (int)n);
    for (i = 0; i < controller_count; i++) {
        if (controllers[i]->attach) {
            controllers[i]->attach(from, to, thread);
        }
    }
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
    if (dst->parent && dst->subtree) {
        return -EBUSY;
    }
    cgroup_get(dst);
    membership_set(child, dst);
    return 0;
}

/** Undo admission of the first n controllers in reverse order. */
static void cancel_fork(struct cgroup *group, struct process *child, unsigned int n)
{
    while (n != 0) {
        const struct cgroup_controller *c = controllers[--n];

        if (c->cancel_fork) {
            c->cancel_fork(group, child);
        }
    }
}

/** Reserve the inherited group and ask each controller for admission. */
static int group_can_fork(struct process *parent, struct process *child, uint32_t flags)
{
    struct cgroup *group = cgroup_member(child->cgroups ? child : parent);
    unsigned int i;

    (void)flags;
    if (!child->cgroups) {
        cgroup_get(group);
        membership_set(child, group);
    }
    for (i = 0; i < controller_count; i++) {
        const struct cgroup_controller *c = controllers[i];
        int rc = c->can_fork ? c->can_fork(group, child) : 0;

        if (rc) {
            cancel_fork(group, child, i);
            return rc;
        }
    }
    return 0;
}

/** Cancel a successful admission. Release drops the membership reference. */
static void group_cancel_fork(struct process *parent, struct process *child, uint32_t flags)
{
    (void)parent;
    (void)flags;
    cancel_fork(cgroup_member(child), child, controller_count);
}

/** Publish a new thread's membership before making it runnable. */
static void group_fork(struct process *parent, struct process *child, uint32_t flags)
{
    struct cgroup *group = cgroup_member(child);
    unsigned int i;

    (void)parent;
    (void)flags;
    if (group != &root) {
        group->threads++;
        population_add(group, &root, 1);
    }
    for (i = 0; i < controller_count; i++) {
        if (controllers[i]->fork) {
            controllers[i]->fork(group, child);
        }
    }
}

/** Uncount the exiting thread, retaining its group until it is reaped. */
static void group_exit(struct process *thread)
{
    struct cgroup *group = cgroup_member(thread);
    unsigned int i;

    for (i = 0; i < controller_count; i++) {
        if (controllers[i]->exit) {
            controllers[i]->exit(group, thread);
        }
    }
    if (group != &root) {
        group->threads--;
        population_add(group, &root, -1);
    }
}

/** Release the group on reaping a thread or discarding a failed fork. */
static void group_release(struct process *thread)
{
    struct cgroup *group = cgroup_member(thread);

    if (thread->cgroups) {
        membership_set(thread, NULL);
        cgroup_put(group);
    }
}

/** Account runtime to the thread's group and every ancestor. */
static void group_charge_time(struct process *thread, uint64_t ns)
{
    struct cgroup *group = cgroup_member(thread);
    struct cgroup *p;
    unsigned int i;

    for (p = group; p; p = p->parent) {
        p->cpu_ns += ns;
    }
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
    int rc;

    if (!path) {
        return -ENOMEM;
    }
    if (p->pid == p->tgid) {
        thread = cgroup_live_thread_ref(p);
    }
    rc = cgroup_path(cgroup_member(thread ? thread : p), cgroup_ns_root(current_proc), path, 4096);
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
    root.css.group = &root;
    root.ino = 1;
    if (proc_hooks_register(&hooks) || proc_file_register(&membership_file)) {
        k_panic("cgroup: cannot register process interfaces");
    }
    cgroup2_start();
}
