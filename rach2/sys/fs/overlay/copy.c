/* Stage complete upper inodes away from the merged namespace. */

#include "overlay.h"
#include "../fd.h"
#include "../posixacl.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../lib/refcount.h"
#include "../../mm/kheap.h"
#include "../../proc/process.h"

#define COPY_BYTES 16384u

/** Test the initial bytes of an attribute name. */
static int prefix(const char *name, const char *text)
{
    while (*text && *name == *text) {
        name++;
        text++;
    }
    return *text == 0;
}

int ovl_private_attr(const char *name)
{
    return prefix(name, "user.overlay.") || prefix(name, "trusted.overlay.");
}

/** Write a new temporary name from the work directory's serial. */
static void temp_name(struct ovl_fs *fs, char *name)
{
    static const char digits[] = "0123456789abcdef";
    uint32_t serial = ref_add(&fs->serial, 1u) + 1u;
    unsigned i;

    k_memcpy(name, "rach2-", 6);
    for (i = 0; i < 8; i++) {
        name[6 + i] = digits[serial >> (28 - 4 * i) & 15];
    }
    name[14] = 0;
}

int ovl_link_real(const struct vfs_ref *dir, const char *name, void *node)
{
    struct vfs_ref file;
    int rc;

    file.mnt = dir->mnt;
    file.node = node;
    vfs_node_lock(dir);
    sleep_lock_subclass(2); /* below its directory, as `vfs_child_lock` */
    vfs_node_lock(&file);
    sleep_lock_subclass(0);
    rc = vfs_link(dir->mnt, dir->node, name, node);
    vfs_node_unlock(&file);
    vfs_node_unlock(dir);
    return rc;
}

int ovl_stage_link(struct ovl_fs *fs, char *name, void *node)
{
    unsigned tries;
    int rc = -EEXIST;

    for (tries = 0; rc == -EEXIST && tries < 1024; tries++) {
        temp_name(fs, name);
        rc = ovl_link_real(&fs->work, name, node);
    }
    return rc;
}

/** Take from the work entry `node`, of type `type` and not a link, the
 * ACLs the work directory's default ACL gave it, which no layer gave: its
 * access ACL, and a directory's default ACL. An ACL that is not there, or a
 * file system that keeps none, is no failure. 0, or -errno. */
static int stage_clear(const struct vfs_ref *work, void *node, uint32_t type)
{
    struct vfs_xattr arg = {VFS_XATTR_REMOVE, POSIX_ACL_ACCESS_NAME, NULL, 0, 0};
    struct vfs_ref ref;
    int rc;

    ref.mnt = work->mnt;
    ref.node = node;
    vfs_node_lock(&ref);
    rc = vfs_xattr(work->mnt, node, &arg);
    if ((rc >= 0 || rc == -ENODATA || rc == -EOPNOTSUPP) && type == OVL_DIR) {
        arg.name = POSIX_ACL_DEFAULT_NAME;
        rc = vfs_xattr(work->mnt, node, &arg);
    }
    vfs_node_unlock(&ref);
    return rc >= 0 || rc == -ENODATA || rc == -EOPNOTSUPP ? 0 : rc;
}

/** Create a private work entry of the requested kind and return it held,
 * with none of the ACLs the work directory would give it (`stage_clear`):
 * the caller gives it the mode, the group and the ACLs it is to have. */
int ovl_stage(struct ovl_fs *fs, char *name, uint32_t mode, uint32_t rdev, const char *target,
              void **node)
{
    struct vfs_ref *work = &fs->work;
    unsigned tries;
    int rc = -EEXIST;

    vfs_node_lock(work);
    for (tries = 0; rc == -EEXIST && tries < 1024; tries++) {
        temp_name(fs, name);
        if ((mode & OVL_TYPE) == OVL_REG) {
            rc = vfs_create(work->mnt, work->node, name, mode & 07777u, node);
        } else if ((mode & OVL_TYPE) == OVL_DIR) {
            rc = vfs_mkdir(work->mnt, work->node, name, mode & 07777u);
        } else if (target) {
            rc = vfs_symlink(work->mnt, work->node, name, target);
        } else {
            rc = vfs_mknod(work->mnt, work->node, name, mode, rdev, node);
        }
    }
    if (!rc && !*node) {
        rc = ovl_child(work->mnt, work->node, name, node, NULL);
    }
    vfs_node_unlock(work);
    if (!rc && !target) {
        rc = stage_clear(work, *node, mode & OVL_TYPE);
        if (rc) {
            ovl_unstage(fs, name, mode, *node);
            *node = NULL;
        }
    }
    return rc;
}

int ovl_remove_real(const struct vfs_ref *dir, const char *name, int directory)
{
    int rc;

    vfs_node_lock(dir);
    rc = directory ? vfs_rmdir(dir->mnt, dir->node, name, NULL)
                   : vfs_unlink_name(dir->mnt, dir->node, name, 0, NULL);
    vfs_node_unlock(dir);
    return rc;
}

/** Remove a temporary work entry and release its inode reference. */
void ovl_unstage(struct ovl_fs *fs, const char *name, uint32_t mode, void *node)
{
    (void)ovl_remove_real(&fs->work, name, (mode & OVL_TYPE) == OVL_DIR);
    ovl_put_real(fs->work.mnt, node);
}

/** Rename in the upper file system under its normal directory locks. */
int ovl_move(struct ovl_fs *fs, void *from, const char *oldname, void *to, const char *newname,
             uint32_t flags)
{
    struct vfs_ref olddir, newdir;
    struct vfs_rename_hold hold;
    int rc;

    olddir.mnt = newdir.mnt = fs->work.mnt;
    olddir.node = from;
    newdir.node = to;
    rc = vfs_rename_lock(&olddir, oldname, &newdir, newname, &hold);
    if (rc) {
        return rc;
    }
    rc = vfs_rename_flags(&olddir, oldname, &newdir, newname, flags, &hold);
    vfs_rename_unlock(&hold);
    return rc;
}

/** Copy the first `size` bytes of `lower` to the staged inode `upper` through
 * kernel memory: 0 or a negative errno. No other writer knows `upper`, so its
 * write lock, which comes before the overlay's locks, is not taken. */
static int copy_bytes(const struct vfs_ref *lower, const struct vfs_ref *upper, uint64_t size)
{
    void *src, *dst;
    char *buf;
    uint64_t pos = 0;
    uint32_t chunk, done;
    int32_t got, n;
    int rc;

    buf = kmalloc(COPY_BYTES);
    if (!buf) {
        return -ENOMEM;
    }
    rc = vfs_open_node(lower->mnt, lower->node, 0, &src);
    if (rc) {
        kfree(buf);
        return rc;
    }
    rc = vfs_open_node(upper->mnt, upper->node, 1, &dst);
    if (rc) {
        vfs_release(lower->mnt, src);
        kfree(buf);
        return rc;
    }
    while (pos < size) {
        if (signal_pending()) {
            rc = -EINTR;
            break;
        }
        chunk = size - pos < COPY_BYTES ? (uint32_t)(size - pos) : COPY_BYTES;
        got = vfs_read(lower->mnt, src, buf, chunk, pos);
        if (got <= 0) {
            rc = got < 0 ? got : -EIO;
            break;
        }
        for (done = 0; done < (uint32_t)got; done += (uint32_t)n) {
            vfs_node_lock(upper);
            n = vfs_write(upper->mnt, dst, buf + done, (uint32_t)got - done, pos + done);
            vfs_node_unlock(upper);
            if (n <= 0) {
                rc = n < 0 ? n : -EIO;
                break;
            }
        }
        if (rc) {
            break;
        }
        pos += (uint32_t)got;
    }
    vfs_release(upper->mnt, dst);
    vfs_release(lower->mnt, src);
    kfree(buf);
    return rc;
}

/** Copy one attribute's full value from the visible lower inode. */
static int copy_attr(const struct vfs_ref *lower, const struct vfs_ref *upper, const char *name)
{
    struct vfs_xattr arg;
    int rc;

    arg.op = VFS_XATTR_GET;
    arg.name = name;
    arg.flags = 0;
    arg.size = 0;
    arg.value = NULL;
    rc = vfs_xattr(lower->mnt, lower->node, &arg);
    if (rc < 0) {
        return rc;
    }
    arg.size = (uint32_t)rc;
    arg.value = kmalloc(arg.size ? arg.size : 1);
    if (!arg.value) {
        return -ENOMEM;
    }
    rc = vfs_xattr(lower->mnt, lower->node, &arg);
    if (rc >= 0) {
        arg.size = (uint32_t)rc;
        arg.op = VFS_XATTR_SET;
        vfs_node_lock(upper);
        rc = vfs_xattr(upper->mnt, upper->node, &arg);
        vfs_node_unlock(upper);
    }
    kfree(arg.value);
    return rc;
}

/** Copy the visible attributes, leaving layer-format attributes private. */
static int copy_attrs(const struct vfs_ref *lower, const struct vfs_ref *upper)
{
    struct vfs_xattr arg = {VFS_XATTR_LIST, NULL, NULL, 0, 0};
    char *names, *p, *end;
    int rc = vfs_xattr(lower->mnt, lower->node, &arg);

    if (rc <= 0) {
        return rc;
    }
    arg.size = (uint32_t)rc;
    arg.value = names = kmalloc(arg.size);
    if (!names) {
        return -ENOMEM;
    }
    rc = vfs_xattr(lower->mnt, lower->node, &arg);
    if (rc >= 0) {
        end = names + rc;
        rc = 0;
        for (p = names; p < end && rc == 0; p += k_strlen(p) + 1) {
            if (!ovl_private_attr(p)) {
                rc = copy_attr(lower, upper, p);
            }
        }
    }
    kfree(names);
    return rc;
}

/** Install the source metadata and sync the inode before publication, which
 * fails for a write-back error of the upper file system that followed `*seen`,
 * sampled before the copy (`vfs_wb_err_sample`), or of the copy itself. The
 * lower inode's lock, which the read of an attribute takes, is never taken
 * under the upper one's: both may be of one file system, which orders them for
 * its own renames. */
static int finish_copy(const struct vfs_ref *lower, const struct vfs_ref *upper,
                       const struct vfs_stat *st, uint32_t *seen)
{
    void *handle;
    uint32_t type = st->mode & OVL_TYPE;
    int what = VFS_SET_ATIME | VFS_SET_MTIME;
    uint32_t own = 0; /* the inode is new, so every error of its is the copy's */
    struct vfs_stat made;
    int rc;

    vfs_node_lock(upper);
    rc = vfs_setattr(upper->mnt, upper->node, VFS_SET_UID | VFS_SET_GID, st);
    vfs_node_unlock(upper);
    if (!rc) {
        rc = copy_attrs(lower, upper);
    }
    if (!rc) {
        vfs_node_lock(upper);
        rc = vfs_setattr(upper->mnt, upper->node, what | (type == OVL_LINK ? 0 : VFS_SET_MODE), st);
        vfs_node_unlock(upper);
    }
    if (rc || (type != OVL_REG && type != OVL_DIR)) {
        return rc;
    }
    rc = vfs_open_node(upper->mnt, upper->node, 0, &handle);
    if (!rc) {
        vfs_node_lock(upper);
        rc = vfs_fsync(upper->mnt, handle, seen);
        vfs_node_unlock(upper);
        vfs_release(upper->mnt, handle);
    }
    if (!rc) {
        rc = vfs_getattr(upper->mnt, upper->node, &made);
    }
    if (!rc) {
        rc = vfs_ino_err_check(upper->mnt, made.ino, &own);
    }
    return rc;
}

/** Stage one copy and give it its final name in a single backing rename: 0 with
 * the new inode held in `*copy`, or a negative errno, -ENOENT when the name was
 * removed meanwhile. The caller holds `node->copying`, and `node` has no upper
 * inode, though its parent does. */
static int copy_one(struct ovl_fs *fs, struct ovl_node *node, struct vfs_ref *copy)
{
    struct vfs_ref lower, upper, parent;
    struct vfs_stat st;
    char name[OVL_TEMP_LEN];
    char *target = NULL;
    uint32_t seen, seen_fs;
    int rc;

    lower.mnt = fs->layer[node->first].mnt;
    lower.node = node->real[node->first];
    upper.mnt = fs->work.mnt;
    upper.node = NULL;
    rc = vfs_getattr(lower.mnt, lower.node, &st);
    if (rc) {
        return rc;
    }
    if ((st.mode & OVL_TYPE) == OVL_LINK) {
        target = kmalloc(VFS_PATH_MAX);
        if (!target) {
            return -ENOMEM;
        }
        rc = lower.mnt->type->ops->readlink(ovl_base(lower.mnt), lower.node, target,
                                            VFS_PATH_MAX - 1);
        if (rc < 0) {
            kfree(target);
            return rc;
        }
        target[rc] = 0;
    }
    rc = ovl_stage(fs, name, (st.mode & OVL_TYPE) | 0700u, st.rdev, target, &upper.node);
    kfree(target);
    if (rc) {
        return rc;
    }
    vfs_wb_err_sample(upper.mnt, &seen, &seen_fs);
    if ((st.mode & OVL_TYPE) == OVL_REG) {
        rc = copy_bytes(&lower, &upper, st.size);
    }
    if (!rc) {
        rc = finish_copy(&lower, &upper, &st, &seen);
    }
    if (!rc) {
        ovl_upper_hold(fs, node->parent, &parent);
        down_write(&fs->tree);
        rc = node->prev ? ovl_move(fs, fs->work.node, name, parent.node, node->name, 0) : -ENOENT;
        if (!rc) {
            ovl_real_set(node, 0, upper.node);
            k_barrier(); /* the node before the word that shows it */
            node->first = 0;
        }
        up_write(&fs->tree);
        vfs_ref_put(&parent);
    }
    if (rc) {
        ovl_unstage(fs, name, st.mode, upper.node);
    } else {
        *copy = upper;
    }
    return rc;
}

/** The highest of `node` and the directories above it that has no upper inode,
 * held, or NULL when `node` has one. A node that was never copied up has never
 * moved, and `fs->lock` keeps the parents of those that have. */
static struct ovl_node *topmost(struct ovl_fs *fs, struct ovl_node *node)
{
    struct ovl_node *p = NULL;
    uint32_t flags = spin_lock_irqsave(&fs->lock);

    if (!node->real[0]) {
        p = node;
        while (p->parent && !p->parent->real[0]) {
            p = p->parent;
        }
        ref_get(&p->refs);
    }
    spin_unlock_irqrestore(&fs->lock, flags);
    return p;
}

/** Copy up `node`, whose parent has an upper inode, unless another caller has
 * done so by the time this one has its lock: 1 with the new inode held in
 * `*copy`, 0 for another's copy, or a negative errno. */
static int copy_once(struct ovl_fs *fs, struct ovl_node *node, struct vfs_ref *copy)
{
    int rc = mutex_lock_killable(&node->copying);

    if (rc) {
        return rc;
    }
    if (!node->real[0]) {
        rc = node->prev ? copy_one(fs, node, copy) : -ENOENT;
        rc = rc ? rc : 1;
    }
    mutex_unlock(&node->copying);
    return rc;
}

/** The body of `ovl_copy_up`, as a writer of the upper mount. */
static int copy_path(struct vfs_mount *mnt, struct ovl_node *node, struct vfs_ref *upper)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_node *p;
    int rc, last;

    while ((p = topmost(fs, node)) != NULL) {
        last = p == node;
        rc = copy_once(fs, p, upper);
        ovl_put(mnt, p);
        if (rc < 0 || (rc && last)) {
            return rc < 0 ? rc : 0;
        }
        if (rc) {
            vfs_ref_put(upper);
        }
    }
    ovl_upper_hold(fs, node, upper);
    return 0;
}

int ovl_copy_up(struct vfs_mount *mnt, struct ovl_node *node, struct vfs_ref *upper)
{
    struct vfs_mount *real = ((struct ovl_fs *)mnt->priv)->work.mnt;
    int rc = !real || vfs_mount_rdonly(mnt) ? -EROFS : fd_mount_write_begin(real);

    if (rc == 0) {
        rc = copy_path(mnt, node, upper);
        if (rc != 0) {
            fd_mount_write_end(real);
        }
    }
    return rc;
}

void ovl_change_end(struct vfs_ref *upper)
{
    struct vfs_mount *real = upper->mnt;

    vfs_ref_put(upper);
    fd_mount_write_end(real);
}
