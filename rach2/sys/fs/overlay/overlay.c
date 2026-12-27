/* Layer resolution, inode references, and overlay mount operations. */

#include "overlay.h"

#include "../../component.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../proc/process.h"
#include "../ext2.h"
#include "../fd.h"
#include "../tmpfs.h"

#define OVERLAY_MAGIC 0x794c7630u

/* The flags of an open that changes the file or may: the access mode, whose 0
 * reads, and O_TRUNC. */
#define OPEN_WRITES (3 | 01000)

void ovl_put_real(struct vfs_mount *layer, void *node)
{
    struct vfs_ref r;

    if (!node) {
        return;
    }
    r.mnt = layer;
    r.node = node;
    vfs_ref_put(&r);
}

/** Look `name` up in the directory `dir` of a layer whose type finds names in
 * an RCU read section, and hold the node found: 0, -ENOENT, or -EAGAIN for a
 * lookup under the layer's locks. Nothing but this overlay renames in its
 * layers, so a name that moves does not hide from it. */
static int child_rcu(struct vfs_mount *layer, void *dir, const char *name, void **node)
{
    const struct vfs_ops *ops = layer->type->ops;
    int rc = -EAGAIN;

    if (ops->lookup_rcu && !ovl_dots(name)) {
        rcu_read_lock();
        rc = ops->lookup_rcu(ovl_base(layer), dir, name, node);
        if (rc == 0 && !ops->hold_unless_gone(ovl_base(layer), *node)) {
            rc = -EAGAIN;
        }
        rcu_read_unlock();
    }
    return rc;
}

int ovl_child(struct vfs_mount *layer, void *dir, const char *name, void **node,
              struct vfs_stat *st)
{
    int rc;

    if (!dir) {
        return -ENOENT;
    }
    if (vfs_mount_gone(layer)) {
        return -EIO;
    }
    rc = child_rcu(layer, dir, name, node);
    if (rc == -EAGAIN) {
        rc = layer->type->ops->lookup(ovl_base(layer), dir, name, node);
    }
    if (rc == 0 && st) {
        rc = vfs_getattr(layer, *node, st);
        if (rc) {
            ovl_put_real(layer, *node);
            *node = NULL;
        }
    }
    return rc;
}

int ovl_whiteout(const struct vfs_stat *st)
{
    return (st->mode & OVL_TYPE) == OVL_CHR && st->rdev == 0;
}

const char *ovl_opaque_name(const struct ovl_fs *fs)
{
    return fs->userxattr ? "user.overlay.opaque" : "trusted.overlay.opaque";
}

int ovl_opaque(const struct ovl_fs *fs, unsigned level, void *dir)
{
    struct vfs_mount *layer = fs->layer[level].mnt;
    struct vfs_xattr arg;
    char value;
    int rc;

    arg.op = VFS_XATTR_GET;
    arg.name = ovl_opaque_name(fs);
    arg.value = &value;
    arg.size = 1;
    arg.flags = 0;
    rc = vfs_xattr(layer, dir, &arg);
    if (rc == -ENODATA || rc == -EOPNOTSUPP || rc == -ERANGE) {
        return 0;
    }
    return rc < 0 ? rc : rc == 1 && value == 'y';
}

/** Select the visible node of `n` and those directories which merge below it.
 * Under `fs->tree`, in which no change of the layers runs. */
static int gather(struct ovl_fs *fs, const struct ovl_node *dir, struct ovl_node *n)
{
    struct vfs_stat st;
    void *real;
    int rc, found = 0;
    unsigned i;

    for (i = dir->first; i < dir->end; i++) {
        rc = ovl_child(fs->layer[i].mnt, dir->real[i], n->name, &real, &st);
        if (rc == -ENOENT) {
            rc = ovl_pending_at(fs, i, dir->real[i], n->name);
            if (rc < 0) {
                return rc;
            }
            if (rc) {
                break;
            }
            continue;
        }
        if (rc) {
            return rc;
        }
        if (ovl_whiteout(&st) || (found && (st.mode & OVL_TYPE) != OVL_DIR)) {
            ovl_put_real(fs->layer[i].mnt, real);
            break;
        }
        ovl_real_set(n, i, real);
        ovl_put_real(fs->layer[i].mnt, real); /* the node keeps it */
        if (!found) {
            n->first = i;
            found = 1;
        }
        if ((st.mode & OVL_TYPE) != OVL_DIR) {
            break;
        }
        rc = ovl_opaque(fs, i, real);
        if (rc < 0) {
            return rc;
        }
        if (rc) {
            break;
        }
    }
    return found ? 0 : -ENOENT;
}

/* A name in the table is found under its spinlock alone. For any other the
 * layers are asked under `fs->tree`, so that a change of them that is under
 * way ends first, and the table is asked again then, since the change may have
 * put the name there. */
int ovl_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **result)
{
    struct ovl_node *parent = dir ? dir : mnt->root;
    struct ovl_node *n;

    if (ovl_dots(name)) {
        if (name[1]) {
            parent = ovl_node_up(parent);
        } else {
            ovl_hold(mnt, parent);
        }
        *result = parent;
        return 0;
    }
    n = ovl_node_find(parent, name);
    if (n) {
        *result = n;
        return 0;
    }
    n = ovl_node_new(mnt->priv, parent, name);
    return n ? ovl_lookup_into(mnt, n, result) : -ENOMEM;
}

int ovl_lookup_into(struct vfs_mount *mnt, struct ovl_node *fresh, void **result)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_node *parent = fresh->parent, *n;
    int rc = 0;

    down_read(&fs->tree);
    n = ovl_node_find(parent, fresh->name);
    if (!n) {
        rc = gather(fs, parent, fresh);
        n = rc ? NULL : ovl_node_add(fresh);
    }
    up_read(&fs->tree);
    if (n != fresh) {
        ovl_put(mnt, fresh);
    }
    if (!rc) {
        *result = n;
    }
    return rc;
}

/** The base mount of the layer that shows `n`, with its node there in
 * `*real`, both read with no lock, in an RCU read section or with a hold. */
static struct vfs_mount *shown(const struct ovl_node *n, void **real)
{
    unsigned i = n->first;

    k_barrier(); /* `first` before the node it names (`copy_one`) */
    *real = n->real[i];
    return ovl_base(n->fs->layer[i].mnt);
}

/** Return the visible inode's metadata, with its layer encoded in st_ino. A
 * removed directory has no link, though one of a lower layer keeps its own. */
static int ovl_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    const struct ovl_node *n = node;
    unsigned i = n->first;
    int rc;

    k_barrier();
    rc = vfs_getattr(n->fs->layer[i].mnt, n->real[i], st);
    if (!rc) {
        st->ino |= (uint64_t)i << 56;
        if ((st->mode & OVL_TYPE) == OVL_DIR && mnt->type->ops->dir_removed(n)) {
            st->nlink = 0;
        }
    }
    return rc;
}

/** The `walk_attrs` of the overlay: those of the visible inode. */
static void ovl_walk_attrs(void *node, struct vfs_stat *st)
{
    void *real;
    const struct vfs_mount *layer = shown(node, &real);

    layer->type->ops->walk_attrs(real, st);
}

/** Delegate an ACL check to the backing inode which supplies the mode. */
static int ovl_check_acl(struct vfs_mount *mnt, void *node, int want, int use_real)
{
    void *at;
    struct vfs_mount *real = shown(node, &at);

    (void)mnt;
    if (!real->sb_posixacl || !real->type->ops->check_acl) {
        return -EAGAIN;
    }
    return real->type->ops->check_acl(real, at, want, use_real);
}

/** Open the backing inode that shows `n`, by the open's `flags`, for `f`. */
static int open_real(struct ovl_file *f, struct ovl_node *n, int flags)
{
    struct open_file *real = &f->real;
    struct vfs_stat st;
    int rc;

    f->node = n;
    f->layer = n->first;
    k_barrier(); /* `first` before the node it names (`copy_one`) */
    real->refcount = 1;
    real->vmnt = n->fs->layer[f->layer].mnt;
    real->vnode = n->real[f->layer];
    real->ra.prev_pos = ~(uint64_t)0;
    vfs_wb_err_sample(real->vmnt, &real->wb_seen, &real->sb_seen);
    f->behind.type = FD_TYPE_FILE;
    f->behind.flags = FD_FLAG_READ;
    f->behind.ofd = real;
    rc = vfs_getattr(real->vmnt, real->vnode, &st);
    real->ino = rc ? 0 : st.ino;
    real->ino_seen = vfs_ino_err_sample(real->vmnt, real->ino);
    return rc ? rc : vfs_open_node(real->vmnt, real->vnode, flags, &real->fhandle);
}

/** Count `f` as a writer of the upper inode `upper` and of its mount until its
 * release, as the open of the upper file in Linux's `ovl_open_realfile` does:
 * 0; -ETXTBSY for a file that a program runs from; -EROFS through a mount that
 * is read-only or becomes so; or -ENOMEM. */
static int writer_take(struct ovl_file *f, const struct vfs_ref *upper)
{
    f->writer = fd_ofd_new();
    return f->writer ? fd_ofd_access(f->writer, upper, 1) : -ENOMEM;
}

/** Open the visible backing inode, copying it up first for a write open, under
 * the file's own lock (`ovl_copy_up`), so that the copy of a long file holds up
 * those alone that want that file changed. Such a handle keeps the hold of the
 * copy-up, but not its count, which ends here. */
static int ovl_open(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    struct ovl_node *n = node;
    struct ovl_file *f = kzalloc(sizeof(*f));
    struct vfs_ref upper;
    int rc = 0;

    if (!f) {
        return -ENOMEM;
    }
    if (flags & OPEN_WRITES) {
        rc = ovl_copy_up(mnt, n, &upper);
        f->writes = rc == 0;
    }
    if (!rc && (flags & 3) != 0 && (flags & 3) != 3) {
        rc = writer_take(f, &upper);
    }
    if (!rc) {
        rc = open_real(f, n, flags);
    }
    if (rc) {
        fd_ofd_unref(f->writer);
        if (f->writes) {
            ovl_change_end(&upper);
        }
        kfree(f);
        return rc;
    }
    if (f->writes) {
        fd_mount_write_end(upper.mnt); /* the copy is whole, and `writer` counts */
    }
    *handle = f;
    return 0;
}

/** Return the held inode belonging to a file description. */
static void *ovl_handle_node(void *handle)
{
    struct ovl_file *f = handle;

    return f->node;
}

/** Close the backing handle that the open took, and with one that wrote the
 * hold on the inode. */
static void ovl_release(struct vfs_mount *mnt, void *handle)
{
    struct ovl_file *f = handle;

    ovl_dir_reset(mnt->priv, f);
    vfs_release(f->real.vmnt, f->real.fhandle);
    fd_ofd_unref(f->writer);
    if (f->writes) {
        ovl_put_real(f->real.vmnt, f->real.vnode);
    }
    kfree(f);
}

/** Read from the open's own backing file. */
static int32_t ovl_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count,
                        uint64_t offset)
{
    struct ovl_file *f = handle;

    (void)mnt;
    return vfs_read(f->real.vmnt, f->real.fhandle, buf, count, offset);
}

/** The `seek_extent` of the overlay: the open's own backing file has the holes,
 * as in Linux's `ovl_llseek`. */
static int ovl_seek_extent(struct vfs_mount *mnt, void *handle, int hole, uint64_t from,
                           uint64_t *at)
{
    const struct ovl_file *f = handle;

    (void)mnt;
    return vfs_seek_extent(&f->real, hole, from, at);
}

int overlay_upper(const struct vfs_mount *mnt, const void *handle)
{
    const struct ovl_file *f = handle;

    return mnt->type == &vfs_overlay_type && f && f->layer == 0;
}

int overlay_map_upper(const struct vfs_mount *mnt, const void *handle)
{
    const struct ovl_file *f = handle;

    return overlay_upper(mnt, handle) && ext2_drives(f->real.vmnt->type);
}

struct vfs_mount *overlay_upper_mount(const struct vfs_mount *mnt)
{
    const struct ovl_fs *fs = mnt->type == &vfs_overlay_type ? mnt->priv : NULL;

    return fs ? fs->layer[0].mnt : NULL;
}

struct fd_entry *overlay_behind(const struct vfs_mount *mnt, void *handle)
{
    struct ovl_file *f = handle;

    return mnt->type == &vfs_overlay_type && f ? &f->behind : NULL;
}

int overlay_shown(const struct vfs_mount *mnt, const void *node, struct vfs_ref *real)
{
    if (mnt->type != &vfs_overlay_type) {
        return 0;
    }
    real->mnt = shown(node, &real->node);
    return 1;
}

/** The upper inode of `node` in `*upper`, for the `lock_write` and
 * `unlock_write` of `vfs_ops`. The caller has the file open for writing, by
 * which it has that inode. */
static void write_ref(const struct vfs_mount *mnt, const void *node, struct vfs_ref *upper)
{
    const struct ovl_fs *fs = mnt->priv;

    upper->mnt = fs->work.mnt;
    upper->node = ((const struct ovl_node *)node)->real[0];
}

/** The `lock_write` of the overlay: the write lock of the upper inode, which
 * the file's other names share, so that a write that appends through one of
 * them never lands inside another's. */
static void ovl_lock_write(struct vfs_mount *mnt, void *node)
{
    struct vfs_ref upper;

    write_ref(mnt, node, &upper);
    vfs_write_lock(&upper);
}

/** The `unlock_write` of the overlay. */
static void ovl_unlock_write(struct vfs_mount *mnt, void *node)
{
    struct vfs_ref upper;

    write_ref(mnt, node, &upper);
    vfs_write_unlock(&upper);
}

/** Write data through a previously copied-up handle under the backing inode's
 * node lock. Its write lock is the VFS's to take, before the overlay's locks
 * (`ovl_lock_write`): a write-back of a mapping comes here without it. */
static int32_t ovl_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                         uint64_t offset)
{
    struct ovl_file *f = handle;
    struct vfs_ref upper;
    int32_t rc;

    if (!overlay_upper(mnt, handle)) {
        return -EROFS;
    }
    upper.mnt = f->real.vmnt;
    upper.node = f->real.vnode;
    vfs_node_lock(&upper);
    rc = vfs_write(upper.mnt, f->real.fhandle, buf, count, offset);
    vfs_node_unlock(&upper);
    return rc;
}

/** Resize an upper file under its backing inode's node lock, as `ovl_write`. */
static int ovl_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp)
{
    struct ovl_file *f = handle;
    struct vfs_ref upper;
    int rc;

    if (!overlay_upper(mnt, handle)) {
        return -EROFS;
    }
    upper.mnt = f->real.vmnt;
    upper.node = f->real.vnode;
    vfs_node_lock(&upper);
    rc = vfs_truncate(upper.mnt, f->real.fhandle, size, stamp);
    vfs_node_unlock(&upper);
    return rc;
}

/** Sync the backing file of this open, with no lock of the file's, as the
 * layers' own fsync is called, so that a write does not wait for the disk. A
 * write-back error of the backing file system, or of the backing file alone, is
 * told once to each open, by the cursors of the backing description. */
static int ovl_fsync(struct vfs_mount *mnt, void *handle)
{
    struct open_file *real = &((struct ovl_file *)handle)->real;
    int rc = vfs_fsync(real->vmnt, real->fhandle, &real->wb_seen);
    int kept = vfs_ino_err_check(real->vmnt, real->ino, &real->ino_seen);

    (void)mnt;
    return vfs_sync_told(rc, kept);
}

/** Write the backing file's data for sync_file_range(2), as `ovl_fsync` syncs
 * it. */
static int ovl_write_data(struct vfs_mount *mnt, void *handle)
{
    const struct open_file *real = &((struct ovl_file *)handle)->real;

    (void)mnt;
    return vfs_write_data(real->vmnt, real->fhandle, 0, ~(uint64_t)0);
}

/** Sync the backing file system that holds all changes to the overlay. */
static int ovl_sync(struct vfs_mount *mnt)
{
    struct ovl_fs *fs = mnt->priv;
    struct vfs_mount *upper = fs->layer[0].mnt;

    if (!upper) {
        return 0;
    }
    if (vfs_mount_gone(upper)) {
        return -EIO;
    }
    return upper->type->ops->sync ? upper->type->ops->sync(ovl_base(upper)) : 0;
}

/** Copy up before changing attributes through the overlay. */
static int ovl_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    struct ovl_node *n = node;
    struct vfs_ref upper;
    int rc;

    vfs_ns_lock(mnt);
    rc = ovl_copy_up(mnt, n, &upper);
    if (!rc) {
        vfs_node_lock(&upper);
        rc = vfs_setattr(upper.mnt, upper.node, what, st);
        vfs_node_unlock(&upper);
        ovl_change_end(&upper);
    }
    vfs_ns_unlock(mnt);
    return rc;
}

/** The list of all the extended attributes of the inode `real` into a new
 * buffer `*names`, which the caller frees: its bytes, 0 with no buffer for
 * none, or a negative errno. It is read again when it has grown since its
 * length was asked for, since no lock keeps the two together. */
static int real_list(const struct vfs_ref *real, char **names)
{
    struct vfs_xattr list = {VFS_XATTR_LIST, NULL, NULL, 0, 0};
    int rc;

    do {
        kfree(list.value);
        list.value = NULL;
        list.size = 0;
        rc = vfs_xattr(real->mnt, real->node, &list);
        if (rc <= 0) {
            break;
        }
        list.size = (uint32_t)rc;
        list.value = kmalloc(list.size);
        rc = list.value ? vfs_xattr(real->mnt, real->node, &list) : -ENOMEM;
    } while (rc == -ERANGE);
    *names = list.value;
    return rc;
}

/** List only the extended attributes of the visible inode. */
static int ovl_list(const struct vfs_ref *real, const struct vfs_xattr *arg)
{
    char *names, *p, *end;
    uint32_t len, used = 0;
    int rc = real_list(real, &names);

    if (rc >= 0) {
        end = names + rc;
        rc = 0;
        for (p = names; p < end; p += len) {
            len = (uint32_t)k_strlen(p) + 1;
            if (ovl_private_attr(p)) {
                continue;
            }
            if (arg->size) {
                if (len > arg->size - used) {
                    rc = -ERANGE;
                    break;
                }
                k_memcpy((char *)arg->value + used, p, len);
            }
            used += len;
        }
    }
    kfree(names);
    return rc < 0 ? rc : (int)used;
}

/** Read an attribute of the visible inode, or list them, under the layer's own
 * lock of them alone. */
static int get_xattr(const struct ovl_node *n, struct vfs_xattr *arg)
{
    struct vfs_ref real;

    real.mnt = shown(n, &real.node);
    return arg->op == VFS_XATTR_LIST ? ovl_list(&real, arg) : vfs_xattr(real.mnt, real.node, arg);
}

/** Access the visible inode's attributes, keeping layer metadata private. A
 * change is made in the upper layer, under the lock of the inode there. */
static int ovl_xattr(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg)
{
    struct ovl_node *n = node;
    struct vfs_ref upper;
    int rc;

    if (arg->name && ovl_private_attr(arg->name)) {
        return arg->op == VFS_XATTR_GET ? -ENODATA : -EPERM;
    }
    if (arg->op < VFS_XATTR_SET) {
        return get_xattr(n, arg);
    }
    vfs_ns_lock(mnt);
    rc = ovl_copy_up(mnt, n, &upper);
    if (!rc) {
        vfs_node_lock(&upper);
        rc = vfs_xattr(upper.mnt, upper.node, arg);
        vfs_node_unlock(&upper);
        ovl_change_end(&upper);
    }
    vfs_ns_unlock(mnt);
    return rc;
}

/** Read the target of the visible backing link. */
static int ovl_readlink(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    void *at;
    struct vfs_mount *real = shown(node, &at);

    (void)mnt;
    return real->type->ops->readlink(real, at, buf, cap);
}

/** The `readlink_cached` of the overlay: that of the visible backing link. */
static int ovl_readlink_cached(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    void *at;
    struct vfs_mount *real = shown(node, &at);

    (void)mnt;
    return real->type->ops->readlink_cached(real, at, buf, cap);
}

/** Report an overlay's storage through the top writable or readable layer. */
static int ovl_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    const struct ovl_fs *fs = mnt->priv;
    struct vfs_mount *layer = fs->layer[fs->layer[0].mnt ? 0 : 1].mnt;
    int rc = vfs_statfs(layer, st);

    if (!rc) {
        st->magic = OVERLAY_MAGIC;
    }
    return rc;
}

/** Drop a layer's pinned directory and its independent mount reference. The
 * caller's record of the two stays as it is, for a walk that still reads it. */
static void drop_layer(struct vfs_ref ref)
{
    struct vfs_mount *real = ref.mnt;

    if (real) {
        vfs_ref_put(&ref);
        vfs_mount_put(real);
    }
}

/** Free an overlay's record a grace period after its unmount. */
static void fs_free(struct rcu_head *head)
{
    kfree(head);
}

/** End an overlay after the VFS has drained its nodes and descriptions. A walk
 * without a hold may still read the record and the layers' mounts, which go
 * a grace period later. */
static void ovl_unmount(struct vfs_mount *mnt)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_node *root = mnt->root;
    unsigned i;

    mnt->root = NULL;
    ovl_put(mnt, root);
    for (i = 0; i < fs->layers; i++) {
        drop_layer(fs->layer[i]);
    }
    drop_layer(fs->work);
    call_rcu(&fs->rcu, fs_free);
}

/** Resolve the path of a layer, a relative one from the working directory, as
 * Linux's `ovl_mount_dir` does. 0 or a negative errno. */
static int find_layer(const char *path, struct vfs_ref *ref)
{
    struct vfs_ref cwd;
    int rc = path[0] == '/' ? 1 : vfs_resolve_cwd(&cwd);

    if (rc) {
        return rc < 0 ? rc : vfs_resolve(NULL, path, 0, ref, NULL, 0);
    }
    rc = vfs_resolve(&cwd, path, 0, ref, NULL, 0);
    vfs_ref_release(&cwd);
    return rc;
}

/** Resolve and pin a directory of a backing type with stable node handles. */
static int take_layer(struct vfs_mount *mnt, const char *path, struct vfs_ref *ref, int write)
{
    struct vfs_stat st;
    struct vfs_mount *real;
    int rc = find_layer(path, ref);

    if (rc) {
        return rc;
    }
    real = ref->mnt;
    if (!ext2_drives(real->type) && real->type != &vfs_tmpfs_type) {
        rc = -EOPNOTSUPP;
    } else if (write && vfs_mount_rdonly(real)) {
        rc = -EROFS;
    } else {
        rc = vfs_getattr(real, ref->node, &st);
        if (!rc && (st.mode & OVL_TYPE) != OVL_DIR) {
            rc = -ENOTDIR;
        }
    }
    if (rc) {
        vfs_ref_release(ref);
    } else {
        vfs_mount_get(real);
        vfs_leave(real);
        mnt->flags |= vfs_mount_flags(real) & (VFS_MS_NOSUID | VFS_MS_NODEV | VFS_MS_NOEXEC);
    }
    return rc;
}

/** Resolve the colon-separated lower directories in precedence order. */
static int take_lowers(struct vfs_mount *mnt, char *paths)
{
    struct ovl_fs *fs = mnt->priv;
    char *end;
    int rc;

    for (;;) {
        end = paths;
        while (*end && *end != ':') {
            end++;
        }
        if (end == paths || fs->layers == OVL_LAYERS) {
            return -EINVAL;
        }
        if (*end) {
            *end++ = 0;
        } else {
            end = NULL;
        }
        rc = take_layer(mnt, paths, &fs->layer[fs->layers], 0);
        if (rc) {
            return rc;
        }
        fs->layers++;
        if (!end) {
            return 0;
        }
        paths = end;
    }
}

/** Test a compatibility option whose supported value is off. */
static int mount_switch_off(const char *key, const char *value)
{
    return value && ovl_equal(value, "off") &&
           (ovl_equal(key, "index") || ovl_equal(key, "redirect_dir") ||
            ovl_equal(key, "metacopy") || ovl_equal(key, "xino"));
}

/** Split mount data into the layer paths and supported overlay switches. */
static int mount_options(struct ovl_fs *fs, char *text, char **lower, char **upper, char **work)
{
    char *arg, *value;

    while (text && *text) {
        arg = text;
        while (*text && *text != ',') {
            text++;
        }
        if (*text) {
            *text++ = 0;
        }
        value = arg;
        while (*value && *value != '=') {
            value++;
        }
        if (*value) {
            *value++ = 0;
        } else {
            value = NULL;
        }
        if (ovl_equal(arg, "lowerdir") && value && !*lower) {
            *lower = value;
        } else if (ovl_equal(arg, "upperdir") && value && !*upper) {
            *upper = value;
        } else if (ovl_equal(arg, "workdir") && value && !*work) {
            *work = value;
        } else if (ovl_equal(arg, "userxattr") && !value) {
            fs->userxattr = 1;
        } else if (!mount_switch_off(arg, value)) {
            return -EINVAL;
        }
    }
    return *lower && (!!*upper == !!*work) ? 0 : -EINVAL;
}

/** Test whether one pinned backing directory contains another. */
static int layer_contains(const struct vfs_ref *ancestor, const struct vfs_ref *child)
{
    struct vfs_ref at = *child;
    void *parent = NULL;
    unsigned steps;
    int rc = -ELOOP;

    if (ovl_base(ancestor->mnt) != ovl_base(child->mnt)) {
        return 0;
    }
    vfs_ref_hold(&at);
    for (steps = 0; steps < VFS_PATH_MAX; steps++) {
        if (at.node == ancestor->node) {
            rc = 1;
            break;
        }
        rc = ovl_child(at.mnt, at.node, "..", &parent, NULL);
        if (rc) {
            break;
        }
        if (parent == at.node) {
            ovl_put_real(at.mnt, parent);
            break;
        }
        ovl_put_real(at.mnt, at.node);
        at.node = parent;
        rc = -ELOOP;
    }
    vfs_ref_put(&at);
    return rc;
}

/** Refuse work and upper trees that contain one another or a lower tree. */
static int layer_layout(const struct ovl_fs *fs)
{
    const struct vfs_ref *upper = &fs->layer[0], *work = &fs->work;
    unsigned i;
    int rc;

    if (upper->mnt != work->mnt) {
        return -EINVAL;
    }
    for (i = 0; i < fs->layers; i++) {
        const struct vfs_ref *other = i ? &fs->layer[i] : work;

        rc = layer_contains(upper, other);
        if (!rc) {
            rc = layer_contains(other, upper);
        }
        if (!rc && i) {
            rc = layer_contains(work, other);
            if (!rc) {
                rc = layer_contains(other, work);
            }
        }
        if (rc) {
            return rc < 0 ? rc : -EINVAL;
        }
    }
    return 0;
}

/** Hold a directory tuple for the root, stopping at an opaque layer. */
static int mount_root(struct vfs_mount *mnt)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_node *root;
    unsigned i;
    int rc;

    root = ovl_node_new(fs, NULL, "");
    if (!root) {
        return -ENOMEM;
    }
    mnt->root = root;
    root->first = fs->layer[0].mnt ? 0 : 1;
    for (i = root->first; i < fs->layers; i++) {
        ovl_real_set(root, i, fs->layer[i].node);
        rc = ovl_opaque(fs, i, root->real[i]);
        if (rc) {
            return rc < 0 ? rc : 0;
        }
    }
    return 0;
}

/** Resolve and pin the layers in the mounting process's namespace. */
static int ovl_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags,
                     const char *options)
{
    struct ovl_fs *fs;
    char *text, *lower = NULL, *upper = NULL, *work = NULL;
    int rc;

    (void)dev;
    if (!options || !current_proc || !proc_privileged(current_proc) ||
        !proc_capable(current_proc, CAP_DAC_OVERRIDE)) {
        return options ? -EPERM : -EINVAL;
    }
    fs = kzalloc(sizeof(*fs));
    text = kmalloc(k_strlen(options) + 1);
    if (!fs || !text) {
        kfree(fs);
        kfree(text);
        return -ENOMEM;
    }
    fs->layers = 1;
    rwsem_init(&fs->tree, "overlay tree");
    spin_lock_init(&fs->lock, "overlay names");
    mnt->priv = fs;
    k_memcpy(text, options, k_strlen(options) + 1);
    rc = mount_options(fs, text, &lower, &upper, &work);
    if (!rc && !upper && !(flags & VFS_MS_RDONLY)) {
        rc = -EINVAL;
    }
    if (!rc) {
        rc = take_lowers(mnt, lower);
    }
    if (!rc && upper) {
        rc = take_layer(mnt, upper, &fs->layer[0], 1);
        if (!rc) {
            rc = take_layer(mnt, work, &fs->work, 1);
        }
        if (!rc) {
            rc = layer_layout(fs);
        }
    }
    if (!rc) {
        rc = mount_root(mnt);
    }
    kfree(text);
    if (rc) {
        ovl_unmount(mnt);
        mnt->priv = NULL;
        return rc;
    }
    mnt->max_bytes = fs->layer[fs->layer[0].mnt ? 0 : 1].mnt->max_bytes;
    mnt->sb_posixacl = 1;
    mnt->names_after_call = 1;
    return 0;
}

static struct vfs_ops ovl_ops;

/* A change of names, of attributes or of a file's bytes takes the mount's
 * namespace lock, a copy up the file's `copying`, and the steps that change the
 * layers' names `fs->tree`. */
const struct vfs_type vfs_overlay_type = {"overlay", ovl_mount, &ovl_ops,        1,    1,
                                          0,         0,         VFS_DIRECT_NONE, NULL, 1};

struct vfs_mount *ovl_base(struct vfs_mount *mnt)
{
    return mnt->bind_of ? mnt->bind_of : mnt;
}

/** Register the overlay mount type. */
void overlay_start(void)
{
    ovl_ops.lookup = ovl_lookup;
    ovl_ops.getattr = ovl_getattr;
    ovl_ops.open = ovl_open;
    ovl_ops.release = ovl_release;
    ovl_ops.read = ovl_read;
    ovl_ops.seek_extent = ovl_seek_extent;
    ovl_ops.write = ovl_write;
    ovl_ops.lock_write = ovl_lock_write;
    ovl_ops.unlock_write = ovl_unlock_write;
    ovl_ops.truncate = ovl_truncate;
    ovl_ops.setattr = ovl_setattr;
    ovl_ops.fsync = ovl_fsync;
    ovl_ops.write_data = ovl_write_data;
    ovl_ops.sync = ovl_sync;
    ovl_ops.xattr = ovl_xattr;
    ovl_ops.readlink = ovl_readlink;
    ovl_ops.readlink_cached = ovl_readlink_cached;
    ovl_ops.statfs = ovl_statfs;
    ovl_ops.unmount = ovl_unmount;
    ovl_ops.check_acl = ovl_check_acl;
    ovl_ops.walk_attrs = ovl_walk_attrs;
    ovl_ops.handle_node = ovl_handle_node;
    ovl_node_ops(&ovl_ops);
    ovl_names_ops(&ovl_ops);
    ovl_listing_ops(&ovl_ops);
    (void)vfs_register_type(&vfs_overlay_type);
}
