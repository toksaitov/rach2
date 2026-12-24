/* FUSE passthrough: files whose reads and writes go straight to a backing
 * file the daemon registered, as Linux's fs/fuse/passthrough.c. */

#include "device.h"
#include "fusefs.h"

#include "../fd.h"
#include "../overlay/overlay.h"
#include "../../lib/kerrno.h"
#include "../../lib/refcount.h"
#include "../../mm/kheap.h"
#include "../../proc/process.h"
#include "../../proc/smp.h"

/* The largest identity before the next wraps to 1, as Linux's
 * `idr_alloc_cyclic` gives them. */
#define FUSE_BACKING_ID_MOST 0x7fffffff

/* A file the daemon registered with FUSE_DEV_IOC_BACKING_OPEN. */
struct fuse_backing {
    struct fuse_backing *next; /* the table's, while registered */
    int32_t id;
    /* One for the table while registered, and one for each file and node
     * that passes through to it. */
    volatile unsigned int refs;
    struct open_file *ofd; /* the daemon's description, held */
};

/* A connection's backing files (`fuse_conn_backing`), by identity, under the
 * connection's lock, as the uses of one that a node counts are. No call of
 * the backing file's own file system runs under that lock. */
struct fuse_backing_table {
    struct fuse_backing *first;
    int32_t last; /* the identity given last */
};

/** Give up one reference to `b`; the last gives back its description,
 * which may sleep, with the lock of `fc`, NULL for none, let go. */
static void backing_put(struct fuse_conn *fc, struct fuse_backing *b)
{
    int depth;

    if (ref_put(&b->refs)) {
        depth = fc ? fuse_conn_pause(fc) : 0;
        fd_ofd_unref(b->ofd);
        kfree(b);
        if (fc) {
            fuse_conn_resume(fc, depth);
        }
    }
}

/** Take the big lock for a call on a file of `mnt`, a type whose reads or,
 * for `writes`, writes still need it: whether it was taken, for
 * `backing_unlock`. */
static int backing_lock(const struct vfs_mount *mnt, int writes)
{
    const struct vfs_type *type = vfs_mount_base(mnt)->type;

    if (writes ? type->writes_unlocked : type->reads_unlocked) {
        return 0;
    }
    bkl_enter();
    return 1;
}

/** Give back the big lock `backing_lock` took when `taken` says so. */
static void backing_unlock(int taken)
{
    if (taken) {
        bkl_exit();
    }
}

/** The backing file `id` of `fc` with a reference taken, or NULL. */
static struct fuse_backing *backing_get(struct fuse_conn *fc, int32_t id)
{
    struct fuse_backing_table *t = *fuse_conn_backing(fc);
    struct fuse_backing *b;

    for (b = t ? t->first : NULL; b && b->id != id; b = b->next) {
    }
    if (b) {
        ref_get(&b->refs);
    }
    return b;
}

/** Whether `fc` takes backing files from this caller: a connection with
 * passthrough, and CAP_SYS_ADMIN in the first user namespace, as Linux asks
 * until the files show in lsof. 0 or -EPERM. */
static int backing_allowed(struct fuse_conn *fc)
{
    return fuse_conn_stack_depth(fc) && current_proc && proc_privileged(current_proc) ? 0 : -EPERM;
}

uint32_t fuse_stack_depth(const struct vfs_mount *mnt)
{
    const struct vfs_mount *base = vfs_mount_base(mnt);
    uint32_t depth = 0, d;
    unsigned i;

    if (fuse_mount_is(base)) {
        return fuse_conn_stack_depth(((const struct fuse_fs *)base->priv)->conn);
    }
    if (base->type == &vfs_overlay_type) {
        const struct ovl_fs *fs = base->priv;

        for (i = 0; i < fs->layers; i++) {
            if (fs->layer[i].mnt && (d = fuse_stack_depth(fs->layer[i].mnt)) > depth) {
                depth = d;
            }
        }
        return depth + 1;
    }
    return 0;
}

/** Give `b` the next free identity of `t` after the last, wrapping to 1, as
 * Linux's `idr_alloc_cyclic` does, and put it in the table. 0, or -ENOSPC
 * when every identity is taken. */
static int backing_insert(struct fuse_backing_table *t, struct fuse_backing *b)
{
    int32_t id = t->last;
    uint32_t tries;

    for (tries = 0; tries < (uint32_t)FUSE_BACKING_ID_MOST; tries++) {
        struct fuse_backing *o;

        id = id >= FUSE_BACKING_ID_MOST ? 1 : id + 1;
        for (o = t->first; o && o->id != id; o = o->next) {
        }
        if (!o) {
            b->id = id;
            b->next = t->first;
            t->first = b;
            t->last = id;
            return 0;
        }
    }
    return -ENOSPC;
}

/** Put `b` in the table of `fc`, made here for its first: its identity, or
 * a negative errno with `b` in no table. */
static int backing_register(struct fuse_conn *fc, struct fuse_backing *b)
{
    void **slot = fuse_conn_backing(fc);
    int rc;

    fuse_conn_enter(fc);
    if (!*slot) {
        *slot = kzalloc(sizeof(struct fuse_backing_table));
    }
    rc = *slot ? backing_insert(*slot, b) : -ENOMEM;
    if (rc == 0) {
        rc = b->id;
    }
    fuse_conn_leave(fc);
    return rc;
}

/** The attributes of the file open as `e` into `*st`: 0 or an errno. */
static int backing_stat(const fd_entry_t *e, struct vfs_stat *st)
{
    int big = backing_lock(e->ofd->vmnt, 0);
    int rc = vfs_getattr(e->ofd->vmnt, e->ofd->vnode, st);

    backing_unlock(big);
    return rc;
}

int fuse_backing_open(struct fuse_conn *fc, const struct fuse_backing_map *map)
{
    struct fuse_backing *b;
    struct vfs_stat st;
    fd_entry_t *e;
    int rc = backing_allowed(fc);

    if (rc != 0) {
        return rc;
    }
    if (map->flags || map->padding) {
        return -EINVAL;
    }
    e = map->fd >= 0 ? fd_get(current_proc->fds, map->fd) : NULL;
    if (!e) {
        return -EBADF;
    }
    if (!e->ofd || !e->ofd->vmnt || !e->ofd->vnode || backing_stat(e, &st) != 0) {
        return -EINVAL;
    }
    if ((st.mode & FUSE_MODE_TYPE) != FUSE_MODE_REG) {
        return (st.mode & FUSE_MODE_TYPE) == FUSE_MODE_DIR ? -EISDIR : -EINVAL;
    }
    if (fuse_stack_depth(e->ofd->vmnt) >= fuse_conn_stack_depth(fc)) {
        return -ELOOP;
    }
    b = kzalloc(sizeof(*b));
    if (!b) {
        return -ENOMEM;
    }
    b->refs = 1;
    b->ofd = e->ofd;
    fd_ofd_ref(b->ofd);
    rc = backing_register(fc, b);
    if (rc < 0) {
        backing_put(NULL, b);
    }
    return rc;
}

int fuse_backing_close(struct fuse_conn *fc, int32_t id)
{
    struct fuse_backing_table *t;
    struct fuse_backing **at, *b = NULL;
    int rc = backing_allowed(fc);

    if (rc != 0) {
        return rc;
    }
    if (id <= 0) {
        return -EINVAL;
    }
    fuse_conn_enter(fc);
    t = *fuse_conn_backing(fc);
    for (at = t ? &t->first : NULL; at && *at && (*at)->id != id; at = &(*at)->next) {
    }
    if (at && (b = *at) != NULL) {
        *at = b->next;
        b->next = NULL;
    }
    fuse_conn_leave(fc);
    if (!b) {
        return -ENOENT;
    }
    backing_put(NULL, b);
    return 0;
}

void fuse_backing_table_free(void *table)
{
    struct fuse_backing_table *t = table;

    while (t && t->first) {
        struct fuse_backing *b = t->first;

        t->first = b->next;
        backing_put(NULL, b);
    }
    kfree(t);
}

/** Count one open of `n` through `b` less, the last of which takes the node
 * out of passthrough, and give that open's reference back. */
static void backing_leave(struct fuse_node *n, struct fuse_backing *b)
{
    if (--n->backing_opens == 0) {
        n->backing = NULL;
        backing_put(n->fs->conn, b);
    }
    backing_put(n->fs->conn, b);
}

/** Pass the file `f` through to the backing file `f->backing_id` names, as
 * Linux's `fuse_file_passthrough_open`: one backing file for every open of
 * the node, and no open of it through the cache. The node is in passthrough
 * before the backing file is opened, with the connection's lock let go, so
 * that no other open settles another mode meanwhile. 0, or a negative errno
 * with nothing taken. */
static int passthrough_open(struct fuse_file *f)
{
    struct fuse_node *n = f->node;
    struct fuse_conn *fc = n->fs->conn;
    struct fuse_backing *b;
    int rc, big, depth;

    if (f->backing_id <= 0) {
        return -EINVAL;
    }
    b = backing_get(fc, f->backing_id);
    if (!b) {
        return -ENOENT;
    }
    if ((n->backing && n->backing != b) || n->cached_opens) {
        backing_put(fc, b);
        return -EBUSY;
    }
    if (!n->backing) {
        n->backing = b;
        ref_get(&b->refs);
    }
    n->backing_opens++;
    depth = fuse_conn_pause(fc);
    big = backing_lock(b->ofd->vmnt, 0);
    rc = vfs_open_node(b->ofd->vmnt, b->ofd->vnode, (int)f->flags, &f->backing_handle);
    backing_unlock(big);
    fuse_conn_resume(fc, depth);
    if (rc != 0) {
        backing_leave(n, b);
        return rc;
    }
    f->backing = b;
    return 0;
}

int fuse_file_io_open(struct fuse_file *f)
{
    struct fuse_node *n = f->node;
    int pass = (f->daemon_flags & FUSE_OPEN_PASSTHROUGH) != 0;

    if (f->no_release || n->type != FUSE_MODE_REG) {
        return 0;
    }
    if (n->backing && !pass) {
        return -EIO;
    }
    if ((f->daemon_flags & FUSE_OPEN_DIRECT) && !pass) {
        return 0;
    }
    if (pass) {
        return passthrough_open(f) == 0 ? 0 : -EIO;
    }
    n->cached_opens++;
    f->cached = 1;
    return 0;
}

void fuse_file_io_release(struct fuse_file *f)
{
    struct fuse_node *n = f->node;
    struct fuse_conn *fc = n->fs->conn;
    struct fuse_backing *b = f->backing;
    int big, depth;

    if (f->cached) {
        n->cached_opens--;
        f->cached = 0;
    }
    if (!b) {
        return;
    }
    depth = fuse_conn_pause(fc);
    big = b->ofd->vmnt && !vfs_mount_base(b->ofd->vmnt)->type->ends_unlocked;
    if (big) {
        bkl_enter();
    }
    vfs_release(b->ofd->vmnt, f->backing_handle);
    backing_unlock(big);
    fuse_conn_resume(fc, depth);
    f->backing = NULL;
    f->backing_handle = NULL;
    backing_leave(n, b);
}

struct open_file *fuse_map_backing(const fd_entry_t *e)
{
    const struct fuse_file *f;

    if (!e->ofd || !e->ofd->vmnt || !e->ofd->fhandle ||
        !fuse_mount_is(vfs_mount_base(e->ofd->vmnt))) {
        return NULL;
    }
    f = e->ofd->fhandle;
    return f->node->type == FUSE_MODE_REG && f->backing ? f->backing->ofd : NULL;
}

int32_t fuse_backing_read(struct fuse_file *f, void *buf, uint32_t count, uint64_t offset)
{
    struct fuse_conn *fc = f->node->fs->conn;
    int depth = fuse_conn_pause(fc);
    int big = backing_lock(f->backing->ofd->vmnt, 0);
    int32_t rc = vfs_read(f->backing->ofd->vmnt, f->backing_handle, buf, count, offset);

    backing_unlock(big);
    fuse_conn_resume(fc, depth);
    return rc;
}

int32_t fuse_backing_write(struct fuse_file *f, const void *buf, uint32_t count, uint64_t offset)
{
    struct fuse_node *n = f->node;
    struct fuse_conn *fc = n->fs->conn;
    struct vfs_ref file;
    int32_t rc;
    int big, depth;

    file.mnt = f->backing->ofd->vmnt;
    file.node = f->backing->ofd->vnode;
    depth = fuse_conn_pause(fc);
    big = backing_lock(file.mnt, 1);
    vfs_write_lock(&file);
    vfs_node_lock(&file);
    rc = vfs_write(file.mnt, f->backing_handle, buf, count, offset);
    vfs_node_unlock(&file);
    vfs_write_unlock(&file);
    backing_unlock(big);
    fuse_conn_resume(fc, depth);
    if (rc > 0) {
        if (offset + (uint32_t)rc > n->attr.size) {
            n->attr.size = offset + (uint32_t)rc;
        }
        fuse_cache_drop(n, offset, offset + (uint32_t)rc);
        fuse_attr_changed(n);
    }
    return rc;
}
