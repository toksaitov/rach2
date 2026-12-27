/*
 * vfs_ns.c: the mount namespaces' trees in the one mount table, the ids of
 * the live namespaces that see each mount (`ns_seen` in vfs.h), and the copy
 * of a tree that a new namespace takes.
 *
 * Each mount namespace has an id, the lowest free when it was made (proc/
 * ns.h), and each mount the set of the ids that see it, which grows with the
 * highest of them, so that the namespaces are bounded by memory, as on
 * Linux, and by the users' max_mnt_namespaces. A mount is seen by the one
 * namespace it was made or copied in, or by none once hidden; the memfd
 * mount, which no walk reaches, by all. The end of a namespace takes its id
 * from every mount before the id can be given again. A mount no id sees is
 * let go of once nothing holds it (`vfs_reap_detached` in vfs.c).
 */

#include "vfs_tree.h"
#include "../lib/kerrno.h"
#include "../proc/ns.h"
#include "../proc/process.h"
#include "../proc/wait_queue.h"
#include "../mm/kheap.h"
#include "pathbuf.h"
#include "walkseq.h"

/* The remount under way, 1 from its first check to its store of the
 * flags (`vfs_mntns_hold`), 0 when none is; where another remount waits for
 * it to end. Under the tree lock; a zeroed queue needs no init. */
static uint32_t remounts;
static wait_queue_t remounts_wq;

/** The id of the caller's mount namespace. */
static uint32_t caller_id(void)
{
    return proc_mntns(current_proc)->id;
}

int vfs_mount_seen(const struct vfs_mount *m)
{
    return idset_has(&m->ns_seen, caller_id());
}

int vfs_mount_unseen(const struct vfs_mount *m)
{
    return *(volatile const uint32_t *)&m->ns_seen.count == 0;
}

int vfs_mount_ns_id(const struct vfs_mount *m)
{
    uint32_t i = 0;

    if (vfs_mount_unseen(m)) {
        return -1;
    }
    while (!idset_has(&m->ns_seen, i)) {
        i++;
    }
    return (int)i;
}

/** Have the namespace of id `add` see `m` and that of id `del` see it no more,
 * VFS_NO_VIEW being neither, in one hold of the table's lock, so that a reader
 * with that lock finds one of the two views. 0, or -ENOMEM with nothing
 * changed, which a call that adds nothing never gives. Under the tree lock. */
static int seen_change(struct vfs_mount *m, uint32_t add, uint32_t del)
{
    uint32_t flags = vfs_table_lock();
    int rc = add != VFS_NO_VIEW ? idset_add(&m->ns_seen, add) : 0;

    if (rc == 0 && del != VFS_NO_VIEW) {
        idset_del(&m->ns_seen, del);
    }
    vfs_table_unlock(flags);
    return rc;
}

void vfs_mount_unsee(struct vfs_mount *m)
{
    int id = vfs_mount_ns_id(m);

    vfs_mount_leave(m, 0);
    if (id < 0) {
        return;
    }
    vfs_seq_begin();
    (void)seen_change(m, VFS_NO_VIEW, (uint32_t)id);
    vfs_seq_end();
    mntns_touch((uint32_t)id);
}

int vfs_mount_view_move(struct vfs_mount *m, uint32_t id)
{
    int was = vfs_mount_ns_id(m), rc = 0;

    if (was >= 0 && (uint32_t)was == id) {
        return 0;
    }
    vfs_seq_begin();
    rc = seen_change(m, id, was >= 0 ? (uint32_t)was : VFS_NO_VIEW);
    vfs_seq_end();
    return rc;
}

int vfs_mount_detached(const struct vfs_mount *m)
{
    uint32_t flags = vfs_table_lock(); /* an unmount may take the last view */
    int id = vfs_mount_ns_id(m);

    vfs_table_unlock(flags);
    return id >= 0 && mntns_id_detached((uint32_t)id);
}

void vfs_tree_closed(struct mntns *ns)
{
    ns_put(&ns->c);
}

int vfs_mount_view_new(struct vfs_mount *m)
{
    return vfs_mount_view_add(m, caller_id());
}

int vfs_mount_view_add(struct vfs_mount *m, uint32_t id)
{
    return seen_change(m, id, VFS_NO_VIEW);
}

void vfs_mount_view_free(struct vfs_mount *m)
{
    idset_free(&m->ns_seen);
}

/** The wait condition of a remount: no other remount is under way. */
static int no_remounts(void *arg)
{
    (void)arg;
    return *(const volatile uint32_t *)&remounts == 0;
}

/** A caller with no process, as at boot, does not wait. */
void vfs_mntns_hold(void)
{
    vfs_tree_lock();
    while (current_proc && remounts != 0) {
        vfs_tree_unlock();
        wq_wait_event_nointr(&remounts_wq, no_remounts, NULL);
        vfs_tree_lock();
    }
    remounts++;
    vfs_tree_unlock();
}

void vfs_mntns_release(void)
{
    int last;

    vfs_tree_lock();
    last = --remounts == 0;
    vfs_tree_unlock();
    if (last) {
        wq_wake_all(&remounts_wq);
    }
}

/* What `vfs_mntns_copy` knows of a mount's parent (`parent_at`). */
#define COPY_NO_PARENT (-1) /* none: the root of the namespace */
#define COPY_LEFT_OUT  (-2) /* one that is not copied: left out too */

/**
 * The parent of `m`, of the `n` mounts of `orig`, for the copy: its index
 * there when it is copied too, COPY_NO_PARENT when `m` has none, and
 * COPY_LEFT_OUT for one that is not copied, being made or unmounted, under
 * which nothing is copied.
 */
static int parent_at(const struct vfs_mount *m, struct vfs_mount *const *orig, int n)
{
    int j;

    if (!m->parent) {
        return COPY_NO_PARENT;
    }
    for (j = 0; j < n; j++) {
        if (orig[j] == m->parent) {
            return j;
        }
    }
    return COPY_LEFT_OUT;
}

/**
 * The copy of the mount `c` for the mount namespace of id `to`, under
 * `parent`, active: a peer of `c` when `c` is shared or, with `less`, for a
 * namespace of another user namespace, one that only receives from it and
 * that cannot be taken off there. NULL when the heap has no room. No process
 * is in the copy's namespace yet.
 */
static struct vfs_mount *copy_made(struct vfs_mount *c, struct vfs_mount *parent, uint32_t to,
                                   int less)
{
    struct vfs_spot at;
    struct vfs_mount *m;

    at.at.mnt = parent;
    at.at.node = c->covered;
    at.on = c->on;
    m = vfs_mount_clone(c, &at, vfs_text_copy(c->covered_path), to);
    if (!m) {
        return NULL;
    }
    m->copy_of = c;
    m->origin = c->origin ? c->origin : c;
    if (less) {
        m->locked = 1;
        if (m->group) {
            m->master = m->group;
            m->group = 0;
        }
    }
    m->state = VFS_ACTIVE;
    return m;
}

/**
 * A mount is copied once the mount it is on has been, and of those ready
 * the one made first goes first, so that the copies are made, and listed
 * by /proc/PID/mountinfo, in their originals' order, and the root, which a
 * new root of the boot (`vfs_root_over_image`) gives a later `seq` than the
 * mounts on it, before them. A mount being made or unmounted is not
 * copied, nor anything on it, as Linux's copy under `namespace_sem` finds
 * it either before or after.
 */
int vfs_mntns_copy(uint32_t from, uint32_t to, int less)
{
    int i, n = vfs_mount_slots();
    struct vfs_mount **orig, **made;
    int *up, rc = 0;

    orig = kzalloc((uint32_t)n * (2u * sizeof(*orig) + sizeof(*up)));
    if (!orig) {
        return -ENOMEM;
    }
    made = orig + n;
    up = (int *)(void *)(made + n);
    for (i = 0; i < n; i++) {
        struct vfs_mount *m = vfs_mount_at(i);

        if (!m || !idset_has(&m->ns_seen, from)) {
            continue;
        }
        if (m == vfs_memfd_mount()) {
            rc = vfs_mount_view_add(m, to);
        } else if (m->state == VFS_ACTIVE) {
            orig[i] = m;
        }
    }
    for (i = 0; i < n; i++) {
        up[i] = orig[i] ? parent_at(orig[i], orig, n) : COPY_LEFT_OUT;
    }
    while (rc == 0) {
        int best = -1;

        for (i = 0; i < n; i++) {
            if (orig[i] && !made[i] && up[i] != COPY_LEFT_OUT && (up[i] < 0 || made[up[i]]) &&
                (best < 0 || orig[i]->seq < orig[best]->seq)) {
                best = i;
            }
        }
        if (best < 0) {
            break;
        }
        made[best] = copy_made(orig[best], up[best] < 0 ? NULL : made[up[best]], to, less);
        rc = made[best] ? 0 : -ENOMEM;
    }
    kfree(orig);
    return rc;
}

/** The copy that the namespace of id `id` made of `m`, with a reference that
 * `vfs_desc_drop` gives back, or NULL when the namespace sees `m` itself or
 * has no copy of it. A record freed and made again at the address of `m` while
 * a copy of the old one lives is no concern: `m` is held by the place that
 * asks. Under the tree lock. */
static struct vfs_mount *copy_in(const struct vfs_mount *m, uint32_t id)
{
    int i;

    if (!m || idset_has(&m->ns_seen, id)) {
        return NULL;
    }
    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *c = vfs_mount_at(i);

        if (c && c->copy_of == m && c->state == VFS_ACTIVE && idset_has(&c->ns_seen, id)) {
            vfs_mount_get(c);
            return c;
        }
    }
    return NULL;
}

/** `copy_in` of the machine's root, which a process with a NULL root has: the
 * top of the tree that the copy is in, since a pivot_root in the first
 * namespace may have made another mount the root after the copy was made. Under
 * the tree lock. */
static struct vfs_mount *root_copy_in(uint32_t id)
{
    struct vfs_mount *c = copy_in(vfs_root_mount(), id), *top = c;

    while (top && top->parent) {
        top = top->parent;
    }
    if (top != c) {
        vfs_mount_get(top);
        (void)vfs_mount_put(c); /* the namespace sees it, so it stays */
    }
    return top;
}

/**
 * A root of NULL is the machine's root, which a new namespace sees through its
 * copy (`root_copy_in`). A working directory of NULL, in /dev or /proc or none,
 * is kept by its path alone, which the new namespace's walk reads the same way.
 * The directories of `p` are its own alone, but a pivot_root or a move of a
 * mount in the namespace it leaves may have found it there and change them yet,
 * so both are held across the look at the table and stored only while the
 * record's count stands.
 */
void vfs_mntns_moved(process_t *p)
{
    uint32_t id = proc_mntns(p)->id, since;
    struct vfs_dirs_new to = {NULL, NULL, NULL, NULL, NULL};
    struct vfs_ref old_root, old_cwd, root, cwd;
    int rc;

    to.since = &since;
    do {
        since = fs_dirs_read(p->fs, NULL, NULL);
        (void)proc_dir_hold(p, 1, &old_root);
        (void)proc_dir_hold(p, 0, &old_cwd);
        cwd.node = old_cwd.node;
        vfs_tree_lock();
        root.mnt = old_root.mnt ? copy_in(old_root.mnt, id) : root_copy_in(id);
        root.node = old_root.mnt || !root.mnt ? old_root.node : root.mnt->root;
        cwd.mnt = copy_in(old_cwd.mnt, id);
        vfs_tree_unlock();
        to.root = root.mnt ? &root : NULL;
        to.cwd = cwd.mnt ? &cwd : NULL;
        rc = vfs_dirs_store(p->fs, &to, NULL);
        if (root.mnt) {
            vfs_desc_drop(root.mnt);
        }
        if (cwd.mnt) {
            vfs_desc_drop(cwd.mnt);
        }
        if (old_root.mnt) {
            vfs_desc_close(old_root.mnt, old_root.node, NULL);
        }
        if (old_cwd.mnt) {
            vfs_desc_close(old_cwd.mnt, old_cwd.node, NULL);
        }
    } while (rc == -EAGAIN);
}

/** The mount a process that joins the namespace of id `id` has its root on,
 * with a reference that `vfs_desc_drop` gives back, or NULL
 * (`vfs_mntns_joined`). Under the tree lock. */
static struct vfs_mount *root_of(uint32_t id)
{
    struct vfs_mount *top = NULL, *over;
    int i;

    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *m = vfs_mount_at(i);

        if (m && m->state == VFS_ACTIVE && m != vfs_memfd_mount() && !m->parent &&
            idset_has(&m->ns_seen, id)) {
            top = m;
        }
    }
    for (over = top; over; top = over ? over : top) {
        over = NULL;
        for (i = 0; i < vfs_mount_slots(); i++) {
            struct vfs_mount *m = vfs_mount_at(i);

            if (m && m->state == VFS_ACTIVE && m->parent == top && m->covered &&
                m->covered == top->root && idset_has(&m->ns_seen, id)) {
                over = m;
            }
        }
    }
    if (top) {
        vfs_mount_get(top);
    }
    return top;
}

/**
 * The root is the namespace's own, whatever root its processes have, as
 * Linux starts from `mnt_ns->root` (`mntns_install`, fs/namespace.c in
 * 6.12): the mount it sees that has no parent, the machine's root, the copy
 * the namespace made of it, or the one a pivot_root put there; the memfd mount,
 * which every namespace sees and no walk reaches, is none. A mount stacked on
 * that root is crossed, the one placed last at the end, as the walk crosses
 * them.
 */
void vfs_mntns_joined(process_t *p)
{
    struct vfs_dirs_new to = {"/", NULL, NULL, NULL, NULL};
    struct vfs_ref top;

    vfs_mounts_changed();
    vfs_tree_lock();
    top.mnt = root_of(proc_mntns(p)->id);
    vfs_tree_unlock();
    if (!top.mnt) {
        return;
    }
    top.node = top.mnt->root;
    to.cwd = &top;
    to.root = &top;
    (void)vfs_dirs_store(p->fs, &to, NULL);
    vfs_desc_drop(top.mnt);
}

/**
 * The end of the mount namespace `id`, in one change of what paths name, as
 * Linux takes all of a namespace's mounts by one `umount_tree` (`put_mnt_ns`,
 * fs/namespace.c): its mounts leave their peer groups, so that nothing is
 * passed on from them, and the id is taken from every mount, which a namespace
 * made later takes afresh. Those that it alone saw are detached then, and the
 * reaper unmounts each once it is free (`vfs_reap_detached`); none of them
 * keeps the one it is on (`loose`). A namespace no mount is seen by, as a
 * detached tree's is once move_mount(2) has taken the tree, ends after one look
 * at the table.
 */
void vfs_mntns_gone(uint32_t id)
{
    int i, had = 0;

    vfs_tree_lock();
    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *m = vfs_mount_at(i);

        if (m && idset_has(&m->ns_seen, id)) {
            if (!had) {
                vfs_seq_begin();
            }
            had = 1;
            vfs_mount_leave(m, 0);
            (void)seen_change(m, VFS_NO_VIEW, id);
            m->loose = vfs_mount_unseen(m);
        }
    }
    if (had) {
        vfs_seq_end();
    }
    vfs_tree_unlock();
    if (had) {
        vfs_reap_detached();
    }
}
