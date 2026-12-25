/* The cgroup2 core files and process migration permission checks. */

#include "cgroup2.h"

#include "../vfs.h"
#include "../krffs.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstd.h"
#include "../../lib/refcount.h"
#include "../../mm/psi.h"
#include "../../proc/controllers/controllers.h"
#include "../../proc/ns.h"
#include "../../proc/process.h"
#include "../../proc/sched.h"
#include "../../proc/tgroup.h"
#include "../../syscall_internal.h"
#include "../../timer.h"

/* A slice of generated text. skip counts bytes before the read's offset. */
struct read_text {
    char *buf;
    uint32_t left;
    uint32_t used;
    uint64_t skip;
};

/** Append the requested part of a string to a read. */
static void text_put(struct read_text *out, const char *s)
{
    uint32_t n = (uint32_t)k_strlen(s);

    if (out->skip >= n) {
        out->skip -= n;
        return;
    }
    s += (uint32_t)out->skip;
    n -= (uint32_t)out->skip;
    out->skip = 0;
    if (n > out->left) {
        n = out->left;
    }
    k_memcpy(out->buf + out->used, s, n);
    out->used += n;
    out->left -= n;
}

/** Append an unsigned decimal value followed by a newline. */
static void text_num(struct read_text *out, uint64_t n)
{
    char buf[22];
    size_t i = sizeof(buf);
    uint64_t rem;

    buf[--i] = 0;
    buf[--i] = '\n';
    do {
        n = tick_div64(n, 10u, &rem);
        buf[--i] = (char)('0' + rem);
    } while (n);
    text_put(out, buf + i);
}

/** Generate a process or thread view using the reader's PID namespace: every
 * thread in the group's count, or every process that has one there, so that
 * the view is empty only once the group can be removed. The list's lock keeps
 * the group of every thread on it: a thread moves under that lock, and gives
 * its group back once it has left the list. */
static void members(struct read_text *out, const struct cgroup *group, int threads)
{
    struct process *p;
    uint32_t id, flags = tasklist_read_lock();
    int in;

    proc_for_each(p)
    {
        if (!out->left) {
            break;
        }
        if (threads) {
            in = cgroup_counted(p) && cgroup_member(p) == group;
        } else {
            in = signal_process_target(p) && cgroup_counts_process(group, p);
        }
        id = in ? pid_seen(p->pid) : 0;
        if (id) {
            text_num(out, id);
        }
    }
    tasklist_read_unlock(flags);
}

/** Generate the space-separated names in a controller mask. */
static void controller_names(struct read_text *out, unsigned int mask)
{
    unsigned int i;
    const char *sep = "";

    for (i = 0; mask; i++, mask >>= 1) {
        if (mask & 1u) {
            text_put(out, sep);
            text_put(out, cgroup_controller_at(i)->name);
            sep = " ";
        }
    }
    if (*sep) {
        text_put(out, "\n");
    }
}

/** Read the runtime charged to the group, including its descendants. */
static uint64_t usage_usec(const struct cgroup *group)
{
    return tick_div64(cgroup_cpu_ns(group), 1000u, NULL);
}

/** The lines of a pressure file, a group's of its record, which stays while
 * the caller holds the group, and the machine's at the root. */
static void pressure_put(struct read_text *out, const struct cgroup *group, int res)
{
    char text[PSI_TEXT_MAX];

    (void)psi_text(group->parent ? group->psi : NULL, res, text);
    text_put(out, text);
}

int32_t cgroup2_read_control(struct cgroup_node *node, void *buf, uint32_t count, uint64_t offset)
{
    struct cgroup *group = node->group;
    struct read_text out;
    uint32_t periods, throttled;
    uint64_t throttled_usec;

    out.buf = buf;
    out.left = count;
    out.used = 0;
    out.skip = offset;

    switch (node->file) {
    case CG2_PROCS:
    case CG2_THREADS:
        members(&out, group, node->file == CG2_THREADS);
        break;
    case CG2_CONTROLLERS:
        controller_names(&out, cgroup_available(group));
        break;
    case CG2_SUBTREE:
        controller_names(&out, group->subtree);
        break;
    case CG2_TYPE:
        text_put(&out, "domain\n");
        break;
    case CG2_EVENTS:
        text_put(&out, group->populated ? "populated 1\n" : "populated 0\n");
        text_put(&out, group->frozen ? "frozen 1\n" : "frozen 0\n");
        break;
    case CG2_STAT:
        text_put(&out, "nr_descendants ");
        text_num(&out, group->descendants);
        text_put(&out, "nr_dying_descendants ");
        text_num(&out, group->dying);
        break;
    case CG2_CPU_STAT:
        text_put(&out, "usage_usec ");
        text_num(&out, usage_usec(group));
        if (cpu_bandwidth_stat(group, &periods, &throttled, &throttled_usec) == 0) {
            text_put(&out, "nr_periods ");
            text_num(&out, periods);
            text_put(&out, "nr_throttled ");
            text_num(&out, throttled);
            text_put(&out, "throttled_usec ");
            text_num(&out, throttled_usec);
            text_put(&out, "nr_bursts 0\nburst_usec 0\n"); /* no cpu.max.burst */
        }
        break;
    case CG2_IO_PRESSURE:
    case CG2_MEM_PRESSURE:
    case CG2_CPU_PRESSURE:
        /* PSI_IO, PSI_MEM and PSI_CPU in the files' order. */
        pressure_put(&out, group, (int)(node->file - CG2_IO_PRESSURE));
        break;
    default:
        return -EINVAL;
    }
    return (int32_t)out.used;
}

/** Check write access to an actual cgroup.procs inode. */
static int may_write_procs(struct vfs_mount *mnt, struct cgroup *group)
{
    struct vfs_stat st;

    cgroup2_attrs(&group->nodes[CG2_PROCS], &st);
    return vfs_may_access(mnt, &group->nodes[CG2_PROCS], &st, CRED_W, 0);
}

int cgroup2_may_move(struct vfs_mount *mnt, struct cgroup *source, struct cgroup *dst)
{
    struct cgroup *base = cgroup_ns_root(current_proc);
    struct cgroup *common = cgroup_common(source, dst);
    int rc;

    if (cgroup2_nsdelegate() && !cgroup_contains(base, common)) {
        return -ENOENT;
    }
    rc = may_write_procs(mnt, dst);
    return rc ? rc : may_write_procs(mnt, common);
}

/** Check the delegated user's authority over each live thread of a process. */
static int may_manage(const struct process *target)
{
    const struct process *t;
    const struct cred *c;
    uint32_t uid = current_fsuid();

    if (proc_privileged(current_proc)) {
        return 1;
    }
    rcu_read_lock();
    tgroup_for_each(t, target->tg)
    {
        c = proc_cred(t);
        if (cgroup_live(t) && uid != c->ruid && uid != c->suid) {
            break;
        }
    }
    rcu_read_unlock();
    return t == NULL;
}

/** The live thread a write of `id` to the membership file `node` names, the
 * caller for 0: the thread itself for a file of threads, and a live thread of
 * its process for one of processes; with a reference the caller drops, as
 * Linux's cgroup_procs_write_start gives one, or NULL. */
static struct process *migrated(const struct cgroup_node *node, uint32_t id)
{
    struct process *p;

    rcu_read_lock();
    p = id ? proc_named(id) : current_proc;
    if (p && node->file == CG2_PROCS) {
        p = cgroup_live_thread(p);
    }
    if (p && (!cgroup_live(p) || !ref_get_live(&p->refs))) {
        p = NULL;
    }
    rcu_read_unlock();
    return p;
}

/** Whether `id` names a user's thread that has ended or begun to end and is
 * not yet reaped. */
static int ending(uint32_t id)
{
    const struct process *p;
    int rc;

    rcu_read_lock();
    p = proc_named(id);
    rc = p && p->state != PROC_UNUSED && !proc_is_kthread(p);
    rcu_read_unlock();
    return rc;
}

/** Move the process of `p`, or check a thread write within its domain, for a
 * write to `node`. The caller holds `p`. */
static int migrate_thread(struct vfs_mount *mnt, struct cgroup_node *node, struct process *p)
{
    struct cgroup *source = cgroup_member(p), *dst = node->group;
    int rc = cgroup2_may_move(mnt, source, dst);

    if (rc) {
        return rc;
    }
    if (!may_manage(p)) {
        return -EACCES;
    }
    if (node->file == CG2_THREADS) {
        return source == dst ? 0 : -EOPNOTSUPP;
    }
    return cgroup_move(dst, p);
}

/** Resolve the process or the thread the `len` bytes at `buf` name, and move
 * it (`migrate_thread`), while no thread of it is made or begins to end. An
 * ending thread, or a process with no other, stays where it is and the write
 * succeeds, since the lists may show it still, as on Linux, whose
 * cgroup_migrate_add_task passes over such a task. Under `cgroup_mutex`. */
static int migrate(struct vfs_mount *mnt, struct cgroup_node *node, const char *buf, uint32_t len)
{
    struct process *p;
    long long id;
    int rc = -ESRCH;

    if (k_strtoll(buf, len, &id) || id < 0 || id >= PID_MAX_LIMIT) {
        return -EINVAL;
    }
    cgroup_attach_lock();
    p = migrated(node, (uint32_t)id);
    if (p) {
        rc = migrate_thread(mnt, node, p);
        proc_ref_put(p);
    } else if (ending((uint32_t)id)) {
        rc = 0;
    }
    cgroup_attach_unlock();
    return rc;
}

/** Return the controller bit for a name, or zero for an unknown name. */
static unsigned int controller_bit(const char *s, size_t len)
{
    const struct cgroup_controller *c;
    unsigned int i;

    for (i = 0; (c = cgroup_controller_at(i)) != NULL; i++) {
        if (c->name && cgroup_name_eq(c->name, s, len)) {
            return 1u << i;
        }
    }
    return 0;
}

/** Return whether a byte separates control words. */
static int word_space(char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r');
}

/** Whether a child of `group` bears the name of a file of controller `c`. */
static int child_bears_file(const struct cgroup *group, const struct cgroup_controller *c)
{
    const struct cgroup *g;
    unsigned int f;

    for (g = group->children; g; g = g->next) {
        for (f = 0; f < c->file_count; f++) {
            if (cgroup_name_eq(c->files[f].name, g->name, k_strlen(g->name))) {
                return 1;
            }
        }
    }
    return 0;
}

/**
 * Whether a child of a child of `group` bears the name of a file of a
 * controller of the mask `added`, which enabling them in `group` would show in
 * that child beside it, as Linux's `cgroup_apply_control` fails with EEXIST
 * when kernfs finds the name taken. A name a visible file bears is refused at
 * the mkdir already.
 */
static int subtree_names_taken(const struct cgroup *group, unsigned int added)
{
    const struct cgroup_controller *c;
    const struct cgroup *child;
    unsigned int i;

    for (i = 0; added && (c = cgroup_controller_at(i)) != NULL; i++) {
        for (child = group->children; ((added >> i) & 1u) && child; child = child->next) {
            if (child_bears_file(child, c)) {
                return 1;
            }
        }
    }
    return 0;
}

/** Validate each subtree control operation and commit the final mask once:
 * -EINVAL for a word of no controller, -EEXIST when an available controller
 * enabled would show a file under the name of a group (`subtree_names_taken`),
 * or as `cgroup_set_subtree`. */
static int subtree_write(struct cgroup *group, const char *s)
{
    const char *name;
    unsigned int mask = group->subtree;
    unsigned int bit;
    char op;

    while (*s) {
        while (word_space(*s)) {
            s++;
        }
        if (!*s) {
            break;
        }
        op = *s++;
        if (op != '+' && op != '-') {
            return -EINVAL;
        }
        name = s;
        while (*s && !word_space(*s)) {
            s++;
        }
        bit = controller_bit(name, (size_t)(s - name));
        if (!bit) {
            return -EINVAL;
        }
        if (op == '+') {
            mask |= bit;
        } else {
            mask &= ~bit;
        }
    }
    if (!(mask & ~cgroup_available(group)) && subtree_names_taken(group, mask & ~group->subtree)) {
        return -EEXIST;
    }
    return cgroup_set_subtree(group, mask);
}

/** Find the live representative of a process in the subtree, if any. */
static struct process *kill_target(struct cgroup *group, struct process *p)
{
    p = signal_process_target(p);
    if (p) {
        p = cgroup_live_thread(p);
    }
    return p && cgroup_contains(group, cgroup_member(p)) ? p : NULL;
}

/** Kill every live process in the subtree after checking permission. */
static int kill_subtree(struct cgroup *group, const char *buf, uint32_t len)
{
    struct process *p, *t;
    long long value;
    uint32_t flags;
    int rc = 0;

    if (k_strtoll(buf, len, &value) || value != 1) {
        return -EINVAL;
    }
    flags = tasklist_read_lock();
    proc_for_each(p)
    {
        t = kill_target(group, p);
        if (t && !may_manage(t)) {
            rc = -EACCES;
            break;
        }
    }
    if (rc == 0) {
        proc_for_each(p)
        {
            t = kill_target(group, p);
            if (t) {
                signal_post(t, SIGKILL);
            }
        }
    }
    tasklist_read_unlock(flags);
    return rc;
}

/** `cgroup2_write_control` to a group in the tree, under `cgroup_mutex`. */
static int write_locked(struct vfs_mount *mnt, struct cgroup_node *node, const char *buf,
                        uint32_t count)
{
    switch (node->file) {
    case CG2_PROCS:
    case CG2_THREADS:
        return migrate(mnt, node, buf, count);
    case CG2_SUBTREE:
        return subtree_write(node->group, buf);
    case CG2_KILL:
        return kill_subtree(node->group, buf, count);
    default:
        return -EINVAL;
    }
}

int32_t cgroup2_write_control(struct vfs_mount *mnt, struct cgroup_node *node, const char *buf,
                              uint32_t count)
{
    int rc;

    cgroup_lock();
    rc = node->group->removed ? -ENODEV : write_locked(mnt, node, buf, count);
    cgroup_unlock();
    return rc ? rc : (int32_t)count;
}
