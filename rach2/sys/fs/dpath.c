/* The path by which the caller sees a place that something holds. */
#include "dpath.h"
#include "pathbuf.h"
#include "vfs.h"
#include "walkseq.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/rcu.h"
#include "../mm/kheap.h"
#include "../proc/process.h"

/* How often a path is made again beside changes of what paths name. */
#define DPATH_TRIES 8

/** The length of `front`, the path of a directory, as a front of the paths
 * below it, which begin with a slash of their own: 0 for "/". */
static uint32_t front_len(const char *front)
{
    uint32_t len = (uint32_t)k_strlen(front);

    return len == 1 ? 0 : len;
}

/** Take `front`, the path of a directory, off the front of `path`, which
 * becomes "/" for the directory itself: 1, or 0 with `path` as it was for a
 * place that is not at or below it. */
static int front_cut(char *path, const char *front)
{
    uint32_t len = front_len(front), i;

    for (i = 0; i < len; i++) {
        if (path[i] != front[i]) {
            return 0;
        }
    }
    if (path[len] != '/' && path[len] != '\0') {
        return 0;
    }
    k_memmove(path, path + len, k_strlen(path + len) + 1);
    if (path[0] == '\0') {
        path[0] = '/';
        path[1] = '\0';
    }
    return 1;
}

/** `vfs_node_path` of the held place `at`, with its mount entered, and with the
 * namespace lock on a type that has no lock for each file. A directory of
 * /dev, /proc or /sys is named by its table, but for the root of its mount, of
 * which each open has a node of its own. DPATH_OUTSIDE for a directory that
 * has left the tree its bind shows, whose path is then "/", as Linux's
 * `prepend_path` gives it. `out` is a path page. */
static int held_path(const struct vfs_ref *at, char *out)
{
    struct vfs_mount *mnt = at->mnt, *base = mnt->bind_of;
    void *node = at->node;
    int locked, rc = vfs_enter_held(mnt);

    if (rc != 0) {
        return rc;
    }
    if (vfs_synth_vpath(mnt, node)) {
        if (!vfs_synth_is_root(mnt, node)) {
            rc = vfs_table_path(at, out);
            vfs_leave(mnt);
            return rc;
        }
        node = mnt->root;
    }
    locked = !vfs_file_locked(mnt) && !vfs_served(mnt);
    if (locked) {
        vfs_ns_lock(mnt);
    }
    rc = vfs_node_path(mnt, node, out, VFS_PATH_MAX);
    if (rc == -ENOENT && base && base->type->ops->path && !vfs_dir_removed(mnt, node)) {
        rc = base->type->ops->path(base, node, out, VFS_PATH_MAX);
        if (rc == 0) {
            k_memcpy(out, "/", 2);
            rc = DPATH_OUTSIDE;
        }
    }
    if (locked) {
        vfs_ns_unlock(mnt);
    }
    vfs_leave(mnt);
    return rc;
}

/** The caller's root into `*root`, held for `root_drop`, and its path from the
 * root of the mount table into `path`, a path page: "" for a root that has
 * none, below which nothing is. A root that was removed has the path of its
 * chroot. 0, or an error with nothing held. */
static int root_take(struct vfs_ref *root, char *path)
{
    int rc = 0;

    if (!current_proc || proc_dir_hold(current_proc, 1, root) != 0) {
        root->mnt = NULL;
    }
    if (!root->mnt) {
        k_memcpy(path, "/", 2);
        return 0;
    }
    rc = held_path(root, path);
    if (rc == -ENOENT && vfs_dir_removed(root->mnt, root->node)) {
        rc = proc_root_name_of(current_proc, path, VFS_PATH_MAX);
    }
    if (rc == -ENOENT || rc == DPATH_OUTSIDE) {
        path[0] = '\0';
        rc = 0;
    }
    if (rc != 0) {
        vfs_desc_close(root->mnt, root->node, NULL);
    }
    return rc;
}

/** Give back what `root_take` held. */
static void root_drop(const struct vfs_ref *root)
{
    if (root->mnt) {
        vfs_desc_close(root->mnt, root->node, NULL);
    }
}

/** The mount that `m` is on, or NULL for the top of a tree of mounts. One of
 * the boot's mounts that an unmount took from view is a top, though its record
 * keeps the parent (`on_parent`). In a read section of RCU. */
static const struct vfs_mount *mount_above(const struct vfs_mount *m)
{
    return m->loose && !m->on_parent ? NULL : rcu_dereference(const struct vfs_mount, m->parent);
}

/**
 * The place is below the root when the mounts above its own lead to the root's,
 * as Linux's `prepend_path` climbs (fs/d_path.c in 6.12), and are on that one
 * at or below the root: a mount over a directory above the root leads past it.
 */
int dpath_seen(struct vfs_mount *mnt, char *path)
{
    const struct vfs_mount *m, *up, *last = NULL, *top;
    struct vfs_ref root;
    char *front = kmalloc(VFS_PATH_MAX);
    int rc = front ? root_take(&root, front) : -ENOMEM;
    int below;

    if (rc != 0) {
        kfree(front);
        return rc;
    }
    top = root.mnt ? root.mnt : vfs_root_mount();
    rcu_read_lock(); /* a move gives a mount another place */
    for (m = mnt; m != top && (up = mount_above(m)) != NULL; m = up) {
        last = m;
    }
    below =
        m == top && front[0] != '\0' &&
        (!last || k_strlen(rcu_dereference(const char, last->covered_path)) >= front_len(front)) &&
        front_cut(path, front);
    if (!below) {
        while ((up = mount_above(m)) != NULL) {
            m = up;
        }
        (void)front_cut(path, rcu_dereference(const char, m->covered_path));
    }
    rcu_read_unlock();
    root_drop(&root);
    kfree(front);
    return below ? 0 : DPATH_OUTSIDE;
}

/**
 * A type has no name for a directory in the middle of its rename, so a try that
 * a rename or a change of the mounts came beside is made again, once the rename
 * of a directory that is under way on the file system has ended, as Linux's
 * `prepend_path` begins again when `rename_lock` has moved. A caller with the
 * lock of a file or a mount, which that rename may wait for, does not wait.
 */
int dpath_dir(const struct vfs_ref *dir, char *out)
{
    struct walk_seen seen;
    int calm, tries, rc;

    for (tries = 1;; tries++) {
        vfs_places_look();
        calm = walk_seen_begin(&seen, NULL);
        rc = held_path(dir, out);
        if (rc == 0) {
            rc = dpath_seen(dir->mnt, out);
        }
        if ((calm && walk_seen_above_still(&seen)) || rc == -ENOMEM || tries == DPATH_TRIES) {
            return rc;
        }
        if (!vfs_ns_held_by_caller()) {
            vfs_rename_settle(dir->mnt);
        }
    }
}
