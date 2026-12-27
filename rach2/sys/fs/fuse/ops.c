/* The operations the VFS calls on a FUSE mount, each under the lock of the
 * mount's connection, around the bodies that fusefs.h declares. */

#include "fusefs.h"

#include "../../proc/refusal.h"

/** Take the lock of the connection that serves `mnt`, and return it for
 * `fuse_conn_leave`. */
static struct fuse_conn *enter(const struct vfs_mount *mnt)
{
    struct fuse_conn *fc = ((const struct fuse_fs *)mnt->priv)->conn;

    fuse_conn_enter(fc);
    return fc;
}

/** Look a component up, holding the node. */
static int op_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_lookup(mnt, dir, name, node);

    fuse_conn_leave(fc);
    return rc;
}

/** The node's attributes. A call whose request to the daemon is refused memory
 * waits for reclaim here, with the connection let go, and asks again
 * (`refusal_wait`), as Linux's waits in the allocator: many who ask take a
 * failure for a file without the property they ask for. A page fault, which
 * waits by itself (`mem_oom_fault`), does not. */
static int op_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    uint64_t since = 0;
    int rc;

    do {
        struct fuse_conn *fc = enter(mnt);

        rc = fuse_getattr(mnt, node, st);
        fuse_conn_leave(fc);
    } while (rc == -ENOMEM && current_proc && !current_proc->in_fault && refusal_wait(&since));
    return rc;
}

/** Set the attributes `what` names. */
static int op_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_setattr(mnt, node, what, st);

    fuse_conn_leave(fc);
    return rc;
}

/** Open a node. */
static int op_open(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_open(mnt, node, flags, handle);

    fuse_conn_leave(fc);
    return rc;
}

/** Read through a handle. */
static int32_t op_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count,
                       uint64_t offset)
{
    struct fuse_conn *fc = enter(mnt);
    int32_t rc = fuse_read(mnt, handle, buf, count, offset);

    fuse_conn_leave(fc);
    return rc;
}

/** Write through a handle. */
static int32_t op_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                        uint64_t offset)
{
    struct fuse_conn *fc = enter(mnt);
    int32_t rc = fuse_write(mnt, handle, buf, count, offset);

    fuse_conn_leave(fc);
    return rc;
}

/** Append a vector through a handle. */
static int32_t op_append(struct vfs_mount *mnt, void *handle, const struct kernel_iovec *iov,
                         int count, uint64_t *end)
{
    struct fuse_conn *fc = enter(mnt);
    int32_t rc = fuse_append(mnt, handle, iov, count, end);

    fuse_conn_leave(fc);
    return rc;
}

/** Set a file's length through a handle. */
static int op_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_truncate(mnt, handle, size, stamp_times);

    fuse_conn_leave(fc);
    return rc;
}

/** Put a file's data and attributes on the daemon's medium. */
static int op_fsync(struct vfs_mount *mnt, void *handle)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_fsync(mnt, handle);

    fuse_conn_leave(fc);
    return rc;
}

/** Put a file's data on the daemon's medium. */
static int op_fdatasync(struct vfs_mount *mnt, void *handle)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_fdatasync(mnt, handle);

    fuse_conn_leave(fc);
    return rc;
}

/** Send the daemon a range of a file's data. */
static int op_write_range(struct vfs_mount *mnt, void *handle, uint64_t from, uint64_t end)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_write_range(mnt, handle, from, end);

    fuse_conn_leave(fc);
    return rc;
}

/** Tell the handle of a write-back that failed. */
static int op_data_error(struct vfs_mount *mnt, void *handle)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_wb_tell(handle);

    fuse_conn_leave(fc);
    return rc;
}

/** Tell the daemon of a close. */
static int op_flush(struct vfs_mount *mnt, void *handle, const void *owner)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_flush(mnt, handle, owner);

    fuse_conn_leave(fc);
    return rc;
}

/** Whether a handle may be mapped. */
static int op_map(struct vfs_mount *mnt, void *handle, int shared, uint32_t prot)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_map(mnt, handle, shared, prot);

    fuse_conn_leave(fc);
    return rc;
}

/** Reserve or clear a range of a file. */
static int op_fallocate(struct vfs_mount *mnt, void *handle, uint32_t mode, uint64_t offset,
                        uint64_t len)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_fallocate(mnt, handle, mode, offset, len);

    fuse_conn_leave(fc);
    return rc;
}

/** The next entry of a directory. */
static int op_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor, struct vfs_dirent *ent)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_readdir(mnt, handle, cursor, ent);

    fuse_conn_leave(fc);
    return rc;
}

/** Make a regular file. */
static int op_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, void **node)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_create(mnt, dir, name, mode, node);

    fuse_conn_leave(fc);
    return rc;
}

/** Make a regular file for an open. */
static int op_create_open(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode,
                          int flags, void **node)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_create_open(mnt, dir, name, mode, flags, node);

    fuse_conn_leave(fc);
    return rc;
}

/** Make a node of another type. */
static int op_mknod(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode,
                    uint32_t rdev, void **node)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_mknod(mnt, dir, name, mode, rdev, node);

    fuse_conn_leave(fc);
    return rc;
}

/** Make a directory. */
static int op_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_mkdir(mnt, dir, name, mode);

    fuse_conn_leave(fc);
    return rc;
}

/** Make a symbolic link. */
static int op_symlink(struct vfs_mount *mnt, void *dir, const char *name, const char *target)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_symlink(mnt, dir, name, target);

    fuse_conn_leave(fc);
    return rc;
}

/** Give a node another name. */
static int op_link(struct vfs_mount *mnt, void *dir, const char *name, void *node)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_link(mnt, dir, name, node);

    fuse_conn_leave(fc);
    return rc;
}

/** Remove a name that is no directory's. */
static int op_unlink(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_unlink(mnt, dir, name);

    fuse_conn_leave(fc);
    return rc;
}

/** Remove a directory. */
static int op_rmdir(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_rmdir(mnt, dir, name);

    fuse_conn_leave(fc);
    return rc;
}

/** Move a name. */
static int op_rename(struct vfs_mount *mnt, void *old, const char *from, void *newdir,
                     const char *to)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_rename(mnt, old, from, newdir, to);

    fuse_conn_leave(fc);
    return rc;
}

/** Move a name with a flag of renameat2(2). */
static int op_rename_flags(struct vfs_mount *mnt, void *old, const char *from, void *newdir,
                           const char *to, uint32_t flags)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_rename_flags(mnt, old, from, newdir, to, flags);

    fuse_conn_leave(fc);
    return rc;
}

/** The target of a symbolic link. */
static int op_readlink(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_readlink(mnt, node, buf, cap);

    fuse_conn_leave(fc);
    return rc;
}

/** The path of a held directory. */
static int op_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_path(mnt, node, buf, cap);

    fuse_conn_leave(fc);
    return rc;
}

/** The daemon's statistics. */
static int op_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_statfs(mnt, st);

    fuse_conn_leave(fc);
    return rc;
}

/** Write back and sync the mount. */
static int op_sync(struct vfs_mount *mnt)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_sync(mnt);

    fuse_conn_leave(fc);
    return rc;
}

/** An extended attribute call. */
static int op_xattr(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg)
{
    struct fuse_conn *fc = enter(mnt);
    int rc = fuse_xattr(mnt, node, arg);

    fuse_conn_leave(fc);
    return rc;
}

/** Release a handle. */
static void op_release(struct vfs_mount *mnt, void *handle)
{
    struct fuse_conn *fc = enter(mnt);

    fuse_release(mnt, handle);
    fuse_conn_leave(fc);
}

/** Judge access by a node's ACL. A caller that may not block is answered
 * without the lock, whose wait would be a sleep. */
static int op_check_acl(struct vfs_mount *mnt, void *node, int want, int use_real)
{
    struct fuse_conn *fc;
    int rc;

    if (want & VFS_MAY_NOT_BLOCK) {
        return fuse_check_acl(mnt, node, want, use_real);
    }
    fc = enter(mnt);
    rc = fuse_check_acl(mnt, node, want, use_real);
    fuse_conn_leave(fc);
    return rc;
}

void fuse_ops_fill(struct vfs_ops *ops)
{
    ops->hold = fuse_hold;
    ops->hold_unless_gone = fuse_hold_unless_gone;
    ops->put = fuse_put;
    ops->put_unless_last = fuse_put_unless_last;
    ops->walk_attrs = fuse_walk_attrs;
    ops->handle_node = fuse_handle_node;
    ops->open_cut = fuse_open_cut;
    ops->release = op_release;
    ops->check_acl = op_check_acl;
    ops->lookup = op_lookup;
    ops->getattr = op_getattr;
    ops->setattr = op_setattr;
    ops->open = op_open;
    ops->read = op_read;
    ops->write = op_write;
    ops->append = op_append;
    ops->truncate = op_truncate;
    ops->fsync = op_fsync;
    ops->fdatasync = op_fdatasync;
    ops->flush = op_flush;
    ops->map = op_map;
    ops->fallocate = op_fallocate;
    ops->readdir = op_readdir;
    ops->create = op_create;
    ops->create_open = op_create_open;
    ops->mknod = op_mknod;
    ops->mkdir = op_mkdir;
    ops->symlink = op_symlink;
    ops->link = op_link;
    ops->unlink = op_unlink;
    ops->rmdir = op_rmdir;
    ops->rename = op_rename;
    ops->rename_flags = op_rename_flags;
    ops->readlink = op_readlink;
    ops->path = op_path;
    ops->statfs = op_statfs;
    ops->sync = op_sync;
    ops->xattr = op_xattr;
    ops->known_ino = fuse_known_ino;
    ops->write_range = op_write_range;
    ops->data_error = op_data_error;
}
