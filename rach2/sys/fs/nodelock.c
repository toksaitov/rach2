/* The locks of a file system that locks each file on its own
 * (`vfs_type.file_locked`): a node's, a rename's and a mount's cover. */

#include "vfs.h"
#include "dcache.h"
#include "name.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../proc/process.h"

/* The record of every mount's rename lock (sleeplock.h). */
static struct sleep_lock_record rename_lock_record = SLEEP_LOCK_RECORD("rename");

/* The most `..` a rename's climb takes before it calls the tree a loop. */
#define RENAME_CLIMB_MAX 4096

/** The mount whose file system `m` shows, as `vfs_mount_base` gives it, for
 * the callers that change it. */
static struct vfs_mount *base_of(struct vfs_mount *m)
{
    return m->bind_of ? m->bind_of : m;
}

/** Put a node a lookup returned, on a type that counts holds. */
static void put_node(struct vfs_mount *mnt, void *node)
{
    if (mnt->type->ops->put) {
        mnt->type->ops->put(base_of(mnt), node);
    }
}

void vfs_rename_lock_init(struct vfs_mount *m)
{
    sleep_lock_init(&m->rename, &rename_lock_record, 0);
}

int vfs_file_locked(const struct vfs_mount *mnt)
{
    return vfs_mount_base(mnt)->type->file_locked;
}

int vfs_served(const struct vfs_mount *mnt)
{
    return vfs_mount_base(mnt)->names_after_call == VFS_NAMES_SERVED;
}

/** The node `ref` names, its mount's root for a NULL node. */
static void *ref_node(const struct vfs_ref *ref)
{
    return ref->node ? ref->node : ref->mnt->root;
}

void vfs_node_lock(const struct vfs_ref *ref)
{
    struct vfs_mount *base = base_of(ref->mnt);

    if (base->type->file_locked) {
        base->type->ops->lock_node(base, ref_node(ref));
    } else {
        vfs_ns_lock(ref->mnt);
    }
}

int vfs_node_lock_killable(const struct vfs_ref *ref)
{
    const struct vfs_mount *base = base_of(ref->mnt);

    vfs_node_lock(ref);
    return vfs_served(base) && !sleep_lock_held(&base->ns) ? -EINTR : 0;
}

/** The name cache puts what it was given back under a file lock or a namespace
 * lock once the caller holds none (`dcache_drain`), so that a removed file
 * whose last hold was a name's is freed at the end of the call that removed it:
 * an overlay's namespace lock is held over the removal in its layer. */
void vfs_node_unlock(const struct vfs_ref *ref)
{
    struct vfs_mount *base = base_of(ref->mnt);

    if (base->type->file_locked) {
        base->type->ops->unlock_node(base, ref_node(ref));
    } else {
        vfs_ns_unlock(ref->mnt);
    }
    if (current_proc && current_proc->file_locks == 0) {
        dcache_drain();
    }
}

/** The sleeping lock of the node `ref` itself, which its type gives
 * (`node_lock`), or NULL for a type that has none for each file or does not
 * give it. */
static struct sleep_lock *node_sleep_lock(const struct vfs_ref *ref)
{
    struct vfs_mount *base = base_of(ref->mnt);

    return base->type->file_locked && base->type->ops->node_lock
               ? base->type->ops->node_lock(base, ref_node(ref))
               : NULL;
}

void vfs_node_share(const struct vfs_ref *ref)
{
    struct sleep_lock *l = node_sleep_lock(ref);

    if (l) {
        sleep_lock_share(l);
    } else {
        vfs_node_lock(ref);
    }
}

void vfs_node_unshare(const struct vfs_ref *ref)
{
    struct sleep_lock *l = node_sleep_lock(ref);

    if (!l) {
        vfs_node_unlock(ref);
        return;
    }
    sleep_lock_unshare(l);
    if (current_proc && current_proc->file_locks == 0) {
        dcache_drain();
    }
}

void vfs_write_lock(const struct vfs_ref *ref)
{
    struct vfs_mount *base = base_of(ref->mnt);

    if (base->type->ops->lock_write) {
        base->type->ops->lock_write(base, ref_node(ref));
    }
}

void vfs_write_unlock(const struct vfs_ref *ref)
{
    struct vfs_mount *base = base_of(ref->mnt);

    if (base->type->ops->unlock_write) {
        base->type->ops->unlock_write(base, ref_node(ref));
    }
}

int vfs_child_lock(const struct vfs_ref *dir, const char *name, struct vfs_ref *child)
{
    struct vfs_mount *base = base_of(dir->mnt);
    void *found;
    int rc;

    child->mnt = dir->mnt;
    child->node = NULL;
    if (!base->type->file_locked) {
        return 0;
    }
    rc = dcache_lookup(base, ref_node(dir), name, &found);
    if (rc != 0) {
        return rc;
    }
    child->node = found;
    sleep_lock_subclass(2);
    vfs_node_lock(child);
    sleep_lock_subclass(0);
    return 0;
}

void vfs_child_unlock(struct vfs_ref *child)
{
    if (child->node) {
        vfs_node_unlock(child);
        put_node(child->mnt, child->node);
        child->node = NULL;
    }
}

/** The inode number of `node` of the file system `base`, into `*ino`: 0 or
 * the type's error. */
static int node_ino(struct vfs_mount *base, void *node, uint64_t *ino)
{
    struct vfs_stat st;
    int rc = base->type->ops->getattr(base, node, &st);

    if (rc == 0) {
        *ino = st.ino;
    }
    return rc;
}

/**
 * Climb from the directory `from` of `base` through `..` to the root, and
 * set in `*met` bit 1 when it passes inode `a` and bit 2 when it passes `b`,
 * `from` itself included; 0 for neither, which a number of 0 never matches.
 * Holds nothing of its own while it asks, so that only the caller's rename
 * lock keeps the tree's shape. 0, -ELOOP past RENAME_CLIMB_MAX steps, or
 * the type's error.
 */
static int climb_meets(struct vfs_mount *base, void *from, uint64_t a, uint64_t b, int *met)
{
    void *node = from;
    void *up;
    uint64_t ino = 0, upino = 0;
    int held = 0;
    int n;
    int rc = node_ino(base, node, &ino);

    *met = 0;
    for (n = 0; rc == 0; n++) {
        if (n == RENAME_CLIMB_MAX) {
            rc = -ELOOP;
            break;
        }
        *met |= (a && ino == a ? 1 : 0) | (b && ino == b ? 2 : 0);
        rc = base->type->ops->lookup(base, node, "..", &up);
        if (rc != 0) {
            break;
        }
        if (held) {
            put_node(base, node);
        }
        node = up;
        held = 1;
        rc = node_ino(base, node, &upino);
        if (rc == 0 && upino == ino) {
            break; /* the root is its own parent */
        }
        ino = upino;
    }
    if (held) {
        put_node(base, node);
    }
    return rc;
}

/** The inode number of `name` in the directory `dir` of `base`, or 0 for a
 * name it does not have or cannot look up. */
static uint64_t name_ino(struct vfs_mount *base, void *dir, const char *name)
{
    void *found;
    uint64_t ino = 0;

    if (base->type->ops->lookup(base, dir, name, &found) == 0) {
        if (node_ino(base, found, &ino) != 0) {
            ino = 0;
        }
        put_node(base, found);
    }
    return ino;
}

/* The two names of a rename, in the mount `base`. */
struct rename_names {
    struct vfs_mount *base;
    const struct vfs_ref *opar;
    const char *oleaf;
    const struct vfs_ref *npar;
    const char *nleaf;
};

/* What the rename's order was decided on: `skip`, bit 1 leaving the source's
 * node unlocked and bit 2 the target's, and the inode numbers of the two
 * names, 0 for a name not there. */
struct rename_seen {
    int skip;
    uint64_t cino, tino;
};

/**
 * The order in which the rename's two directories, inodes `oino` and
 * `nino`, lock, into `h->dir`, under the rename lock of `r->base`, and what
 * that order was decided on, into `seen`. 0 or the climb's error.
 */
static int rename_order(const struct rename_names *r, uint64_t oino, uint64_t nino,
                        struct vfs_rename_hold *h, struct rename_seen *seen)
{
    struct vfs_mount *base = r->base;
    const struct vfs_ref *opar = r->opar;
    const struct vfs_ref *npar = r->npar;
    int nup = 0;
    int oup = 0;
    int rc;

    seen->cino = name_ino(base, ref_node(opar), r->oleaf);
    seen->tino = name_ino(base, ref_node(npar), r->nleaf);
    rc = climb_meets(base, ref_node(npar), oino, seen->cino, &nup);
    if (rc == 0) {
        rc = climb_meets(base, ref_node(opar), nino, seen->tino, &oup);
    }
    if (rc != 0) {
        return rc;
    }
    seen->skip = ((nup & 2) ? 1 : 0) | ((oup & 2) ? 2 : 0);
    if ((nup & 1) || (!(oup & 1) && oino < nino)) {
        h->dir[0] = *opar;
        h->dir[1] = *npar;
    } else {
        h->dir[0] = *npar;
        h->dir[1] = *opar;
    }
    return 0;
}

/** Look `name` up in the locked directory `dir` and hold the node into
 * `out`, with its inode number in `*ino` and whether it is a directory in
 * `*isdir`; `out->node` NULL and `*ino` 0 for a name that is not there. */
static void rename_child(struct vfs_mount *base, const struct vfs_ref *dir, const char *name,
                         struct vfs_ref *out, uint64_t *ino, int *isdir)
{
    struct vfs_stat st;
    void *found;

    out->mnt = dir->mnt;
    out->node = NULL;
    *ino = 0;
    *isdir = 0;
    if (base->type->ops->lookup(base, ref_node(dir), name, &found) != 0) {
        return;
    }
    if (base->type->ops->getattr(base, found, &st) != 0) {
        put_node(base, found);
        return;
    }
    *ino = st.ino;
    *isdir = (st.mode & 0170000u) == 0040000u;
    out->node = found;
}

/**
 * Under the rename's directory locks, lock the nodes of its names that
 * `seen->skip` does not leave out, each once, into `h->child`: a directory
 * before a file, as every other call that holds a directory and a file
 * takes them, else by inode number.
 * Returns 0, or, for a rename between two directories, 1 with nothing
 * locked here when a name's node is not the one the order was decided on,
 * as when another process renamed a directory above the other one to that
 * name within its own directory meanwhile.
 */
static int rename_children(const struct rename_names *r, struct vfs_rename_hold *h,
                           const struct rename_seen *seen)
{
    struct vfs_mount *base = r->base;
    int skip = seen->skip;
    struct vfs_ref c, t, tmp;
    uint64_t c2, t2;
    int cdir, tdir;

    rename_child(base, r->opar, r->oleaf, &c, &c2, &cdir);
    rename_child(base, r->npar, r->nleaf, &t, &t2, &tdir);
    if (h->dir[1].mnt && (c2 != seen->cino || t2 != seen->tino)) {
        if (c.node) {
            put_node(base, c.node);
        }
        if (t.node) {
            put_node(base, t.node);
        }
        return 1;
    }
    if ((skip & 1) && c.node) {
        put_node(base, c.node);
        c.node = NULL;
    }
    h->from = t2 == c2 ? NULL : c.node;
    if (((skip & 2) || (c.node && t2 == c2)) && t.node) {
        put_node(base, t.node);
        t.node = NULL;
    }
    h->to = t.node;
    if (c.node && t.node && (tdir != cdir ? tdir : t2 < c2)) {
        tmp = c;
        c = t;
        t = tmp;
    }
    h->child[0] = c.node ? c : t;
    h->child[1] = c.node ? t : c;
    if (h->child[0].node) {
        sleep_lock_subclass(2);
        vfs_node_lock(&h->child[0]);
        sleep_lock_subclass(0);
    }
    if (h->child[1].node) {
        sleep_lock_subclass(3);
        vfs_node_lock(&h->child[1]);
        sleep_lock_subclass(0);
    }
    h->dirs = cdir || tdir || vfs_name_mounted(base, ref_node(r->opar), r->oleaf) ||
              vfs_name_mounted(base, ref_node(r->npar), r->nleaf);
    return 0;
}

int vfs_rename_lock(const struct vfs_ref *opar, const char *oleaf, const struct vfs_ref *npar,
                    const char *nleaf, struct vfs_rename_hold *h)
{
    struct vfs_mount *base = base_of(opar->mnt);
    uint64_t oino = 0, nino = 0;
    struct rename_names r;
    struct rename_seen seen;
    int alone = 0; /* the rename lock is taken for a rename in one directory too */
    int rc;

    r.base = base;
    r.opar = opar;
    r.oleaf = oleaf;
    r.npar = npar;
    r.nleaf = nleaf;
    for (;;) {
        k_memset(h, 0, sizeof(*h));
        h->dir[0] = *opar;
        if (!base->type->file_locked) {
            vfs_ns_lock(opar->mnt);
            rc = vfs_binds_ready(h, opar, oleaf, npar, nleaf);
            if (rc != 0) {
                vfs_ns_unlock(opar->mnt);
            }
            return rc;
        }
        rc = node_ino(base, ref_node(opar), &oino);
        if (rc == 0) {
            rc = node_ino(base, ref_node(npar), &nino);
        }
        if (rc != 0) {
            return rc;
        }
        k_memset(&seen, 0, sizeof(seen));
        if (oino != nino || alone) {
            sleep_lock_take(&base->rename);
            h->renaming = base;
            rc = oino != nino ? rename_order(&r, oino, nino, h, &seen) : 0;
            rc = rc == 0 ? vfs_binds_ready(h, opar, oleaf, npar, nleaf) : rc;
            if (rc != 0) {
                sleep_lock_give(&base->rename);
                return rc;
            }
        }
        vfs_node_lock(&h->dir[0]);
        if (h->dir[1].mnt) {
            sleep_lock_subclass(1);
            vfs_node_lock(&h->dir[1]);
            sleep_lock_subclass(0);
        }
        if (rename_children(&r, h, &seen) == 0) {
            if (!h->dirs || h->renaming) {
                return 0;
            }
            alone = 1;
        }
        vfs_rename_unlock(h);
    }
}

void vfs_rename_unlock(struct vfs_rename_hold *h)
{
    int i;

    for (i = 1; i >= 0; i--) {
        vfs_child_unlock(&h->child[i]);
    }
    if (vfs_file_locked(h->dir[0].mnt)) {
        for (i = 1; i >= 0; i--) {
            if (h->dir[i].mnt) {
                vfs_node_unlock(&h->dir[i]);
            }
        }
    }
    vfs_binds_renamed(h);
    if (h->moved) {
        (void)vfs_places_renamed(base_of(h->dir[0].mnt));
    }
    if (!vfs_file_locked(h->dir[0].mnt)) {
        vfs_node_unlock(&h->dir[0]);
    }
    if (h->renaming) {
        sleep_lock_give(&h->renaming->rename);
    }
    k_memset(h, 0, sizeof(*h));
}

int vfs_places_follow(struct vfs_mount *base, int wait)
{
    struct sleep_lock *l = base->type->file_locked ? &base->rename : &base->ns;
    int owed;

    if (!base->type->file_locked && vfs_served(base)) {
        return vfs_places_renamed(base) ? -ENOMEM : 0;
    }
    if (wait) {
        sleep_lock_take(l);
    } else if (!sleep_lock_try_seen(l)) {
        return -EBUSY;
    }
    owed = vfs_places_renamed(base);
    sleep_lock_give(l);
    return owed ? -ENOMEM : 0;
}

void vfs_rename_settle(struct vfs_mount *mnt)
{
    struct vfs_mount *base = base_of(mnt);

    if (base->type->file_locked) {
        sleep_lock_take(&base->rename);
        sleep_lock_give(&base->rename);
    } else if (!vfs_served(base)) {
        vfs_ns_lock(base);
        vfs_ns_unlock(base);
    }
    vfs_places_settle();
}

int vfs_cover_lock(const struct vfs_ref *tref)
{
    struct vfs_mount *base = base_of(tref->mnt);
    struct vfs_stat st;

    if (vfs_node_lock_killable(tref) != 0) {
        return -EINTR;
    }
    if (tref->node && vfs_dir_removed(base, tref->node)) {
        return -ENOENT;
    }
    if (!tref->node || !base->type->file_locked) {
        return 0;
    }
    return base->type->ops->getattr(base, tref->node, &st) == 0 && st.nlink == 0 ? -ENOENT : 0;
}
