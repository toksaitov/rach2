/* Layer resolution, inode references, and overlay mount operations. */

#include "overlay.h"

#include "../../component.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../proc/process.h"
#include "../ext2.h"
#include "../tmpfs.h"

#define OVERLAY_MAGIC 0x794c7630u

/** Compare two terminated path components. */
static int equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** Take another hold on a live overlay inode. */
static void ovl_hold(struct vfs_mount *mnt, void *node)
{
    struct ovl_node *n = node;

    (void)mnt;
    n->refs++;
}

void ovl_forget(struct ovl_node *node)
{
    if (node->prev) {
        *node->prev = node->next;
        if (node->next) {
            node->next->prev = node->prev;
        }
        node->prev = NULL;
        node->next = NULL;
    }
}

void ovl_put_real(struct vfs_mount *layer, void *node)
{
    struct vfs_ref r;

    if (node) {
        r.mnt = layer;
        r.node = node;
        vfs_ref_put(&r);
    }
}

void ovl_put(struct vfs_mount *mnt, void *node)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_node *n = node;
    struct ovl_node *parent;
    unsigned i;

    while (n && --n->refs == 0) {
        ovl_forget(n);
        parent = n->parent;
        if (n == mnt->root) {
            mnt->root = NULL;
        }
        for (i = 0; i < fs->layers; i++) {
            ovl_put_real(fs->layer[i].mnt, n->real[i]);
        }
        kfree(n);
        n = parent;
    }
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
    rc = layer->type->ops->lookup(ovl_base(layer), dir, name, node);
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
    struct vfs_xattr arg;
    char value;
    int rc;

    arg.op = VFS_XATTR_GET;
    arg.name = ovl_opaque_name(fs);
    arg.value = &value;
    arg.size = 1;
    arg.flags = 0;
    rc = vfs_xattr(fs->layer[level].mnt, dir, &arg);
    if (rc == -ENODATA || rc == -EOPNOTSUPP || rc == -ERANGE) {
        return 0;
    }
    return rc < 0 ? rc : rc == 1 && value == 'y';
}

/** Select the visible node and those directories which merge below it. */
static int gather(struct ovl_fs *fs, const struct ovl_node *dir, struct ovl_node *n)
{
    struct vfs_stat st;
    int rc, found = 0;
    unsigned i;

    for (i = dir->first; i < fs->layers; i++) {
        rc = ovl_child(fs->layer[i].mnt, dir->real[i], n->name, &n->real[i], &st);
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
        if (ovl_whiteout(&st)) {
            ovl_put_real(fs->layer[i].mnt, n->real[i]);
            n->real[i] = NULL;
            break;
        }
        if (!found) {
            n->first = i;
            found = 1;
            if ((st.mode & OVL_TYPE) != OVL_DIR) {
                break;
            }
        } else if ((st.mode & OVL_TYPE) != OVL_DIR) {
            ovl_put_real(fs->layer[i].mnt, n->real[i]);
            n->real[i] = NULL;
            break;
        }
        rc = ovl_opaque(fs, i, n->real[i]);
        if (rc < 0) {
            return rc;
        }
        if (rc) {
            break;
        }
    }
    return found ? 0 : -ENOENT;
}

/** Resolve one child while the overlay namespace lock is held. */
static int lookup_locked(struct vfs_mount *mnt, void *dir, const char *name, void **result)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_node *parent = dir ? dir : mnt->root;
    struct ovl_node *n;
    int rc;

    if (equal(name, ".") || equal(name, "..")) {
        n = name[1] && parent->parent ? parent->parent : parent;
        ovl_hold(mnt, n);
        *result = n;
        return 0;
    }
    for (n = fs->nodes; n; n = n->next) {
        if (n->parent == parent && equal(n->name, name)) {
            ovl_hold(mnt, n);
            *result = n;
            return 0;
        }
    }
    n = kzalloc(sizeof(*n));
    if (!n) {
        return -ENOMEM;
    }
    n->refs = 1;
    n->parent = parent;
    ovl_hold(mnt, parent);
    k_memcpy(n->name, name, k_strlen(name) + 1);
    rc = gather(fs, parent, n);
    if (rc) {
        ovl_put(mnt, n);
        return rc;
    }
    n->next = fs->nodes;
    n->prev = &fs->nodes;
    if (n->next) {
        n->next->prev = &n->next;
    }
    fs->nodes = n;
    *result = n;
    return 0;
}

int ovl_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **result)
{
    int rc;

    vfs_ns_lock(mnt);
    rc = lookup_locked(mnt, dir, name, result);
    vfs_ns_unlock(mnt);
    return rc;
}

/** Return the visible inode's metadata, with its layer encoded in st_ino. */
static int ovl_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_node *n = node;
    unsigned i = n->first;
    int rc = vfs_getattr(fs->layer[i].mnt, n->real[i], st);

    if (!rc) {
        st->ino |= (uint64_t)i << 56;
    }
    return rc;
}

/** Delegate an ACL check to the backing inode which supplies the mode. */
static int ovl_check_acl(struct vfs_mount *mnt, void *node, int want, int use_real)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_node *n = node;
    struct vfs_mount *real = ovl_base(fs->layer[n->first].mnt);

    if (!real->sb_posixacl || !real->type->ops->check_acl) {
        return -EAGAIN;
    }
    return real->type->ops->check_acl(real, n->real[n->first], want, use_real);
}

/** Open the visible backing inode, copying it up first for a write open. */
static int ovl_open(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_node *n = node;
    struct ovl_file *f;
    int rc;

    f = kzalloc(sizeof(*f));
    if (!f) {
        return -ENOMEM;
    }
    vfs_ns_lock(mnt);
    rc = (flags & (3 | 01000)) ? ovl_copy_up(mnt, n) : 0;
    if (!rc) {
        f->node = n;
        f->layer = n->first;
        f->real_mount = fs->layer[f->layer].mnt;
        rc = vfs_open_node(f->real_mount, n->real[f->layer], flags, &f->real_handle);
    }
    vfs_ns_unlock(mnt);
    if (rc) {
        kfree(f);
        return rc;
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

/** Close the backing handle that the open took. */
static void ovl_release(struct vfs_mount *mnt, void *handle)
{
    struct ovl_file *f = handle;

    ovl_dir_reset(mnt->priv, f);
    vfs_release(f->real_mount, f->real_handle);
    kfree(f);
}

/** Read from the open's own backing file. */
static int32_t ovl_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count,
                        uint64_t offset)
{
    struct ovl_file *f = handle;

    (void)mnt;
    return vfs_read(f->real_mount, f->real_handle, buf, count, offset);
}

int overlay_map_upper(const struct vfs_mount *mnt, const void *handle)
{
    const struct ovl_file *f = handle;

    return mnt->type == &vfs_overlay_type && f && f->layer == 0;
}

/** Write data through a previously copied-up handle under the backing locks. */
static int32_t ovl_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                         uint64_t offset)
{
    struct ovl_file *f = handle;
    struct vfs_ref upper;
    int32_t rc;

    if (!overlay_map_upper(mnt, handle)) {
        return -EROFS;
    }
    upper.mnt = f->real_mount;
    upper.node = f->node->real[0];
    vfs_write_lock(&upper);
    vfs_node_lock(&upper);
    rc = vfs_write(upper.mnt, f->real_handle, buf, count, offset);
    vfs_node_unlock(&upper);
    vfs_write_unlock(&upper);
    return rc;
}

/** Resize an upper file under its backing locks. */
static int ovl_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp)
{
    struct ovl_file *f = handle;
    struct vfs_ref upper;
    int rc;

    if (!overlay_map_upper(mnt, handle)) {
        return -EROFS;
    }
    upper.mnt = f->real_mount;
    upper.node = f->node->real[0];
    vfs_write_lock(&upper);
    vfs_node_lock(&upper);
    rc = vfs_truncate(upper.mnt, f->real_handle, size, stamp);
    vfs_node_unlock(&upper);
    vfs_write_unlock(&upper);
    return rc;
}

/** Sync the backing file of this open. */
static int ovl_fsync(struct vfs_mount *mnt, void *handle)
{
    struct ovl_file *f = handle;
    struct vfs_ref ref;
    uint32_t seen = 0;
    int rc;

    (void)mnt;
    ref.mnt = f->real_mount;
    ref.node = f->node->real[f->layer];
    vfs_node_lock(&ref);
    rc = vfs_fsync(ref.mnt, f->real_handle, &seen);
    vfs_node_unlock(&ref);
    return rc;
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
    struct ovl_fs *fs = mnt->priv;
    struct ovl_node *n = node;
    struct vfs_ref upper;
    int rc;

    vfs_ns_lock(mnt);
    rc = ovl_copy_up(mnt, n);
    if (!rc) {
        upper.mnt = fs->work.mnt;
        upper.node = n->real[0];
        vfs_node_lock(&upper);
        rc = vfs_setattr(upper.mnt, upper.node, what, st);
        vfs_node_unlock(&upper);
    }
    vfs_ns_unlock(mnt);
    return rc;
}

/** List only the extended attributes of the visible inode. */
static int ovl_list(const struct vfs_ref *real, const struct vfs_xattr *arg)
{
    struct vfs_xattr list = {VFS_XATTR_LIST, NULL, NULL, 0, 0};
    char *names, *p, *end;
    uint32_t len, used = 0;
    int rc;

    rc = vfs_xattr(real->mnt, real->node, &list);
    if (rc <= 0) {
        return rc;
    }
    list.size = (uint32_t)rc;
    names = list.value = kmalloc(list.size);
    if (!names) {
        return -ENOMEM;
    }
    rc = vfs_xattr(real->mnt, real->node, &list);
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

/** Access the visible inode's attributes, keeping layer metadata private. */
static int ovl_xattr(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_node *n = node;
    struct vfs_ref real;
    int rc = 0;

    if (arg->name && ovl_private_attr(arg->name)) {
        return arg->op == VFS_XATTR_GET ? -ENODATA : -EPERM;
    }
    vfs_ns_lock(mnt);
    if (arg->op >= VFS_XATTR_SET) {
        rc = ovl_copy_up(mnt, n);
    }
    if (!rc) {
        real.mnt = fs->layer[n->first].mnt;
        real.node = n->real[n->first];
        if (arg->op == VFS_XATTR_LIST) {
            rc = ovl_list(&real, arg);
        } else {
            rc = vfs_xattr(real.mnt, real.node, arg);
        }
    }
    vfs_ns_unlock(mnt);
    return rc;
}

/** Read the target of the visible backing link. */
static int ovl_readlink(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_node *n = node;
    struct vfs_mount *real = ovl_base(fs->layer[n->first].mnt);

    return real->type->ops->readlink(real, n->real[n->first], buf, cap);
}

/** Build the path relative to the overlay's root while the name is live. */
static int ovl_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct ovl_node *n = node;
    uint32_t end = cap, len;

    if (cap < 2) {
        return -ENAMETOOLONG;
    }
    buf[--end] = 0;
    while (n != mnt->root) {
        if (!n->prev) {
            return -ENOENT;
        }
        len = (uint32_t)k_strlen(n->name);
        if (len >= end) {
            return -ENAMETOOLONG;
        }
        end -= len;
        k_memcpy(buf + end, n->name, len);
        buf[--end] = '/';
        n = n->parent;
    }
    if (end == cap - 1) {
        buf[--end] = '/';
    }
    k_memmove(buf, buf + end, cap - end);
    return 0;
}

/** Report an overlay's storage through the top writable or readable layer. */
static int ovl_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    const struct ovl_fs *fs = mnt->priv;
    int rc = vfs_statfs(fs->layer[fs->layer[0].mnt ? 0 : 1].mnt, st);

    if (!rc) {
        st->magic = OVERLAY_MAGIC;
    }
    return rc;
}

/** Drop a layer's pinned directory and its independent mount reference. */
static void drop_layer(struct vfs_ref *ref)
{
    struct vfs_mount *real = ref->mnt;

    if (real) {
        vfs_ref_put(ref);
        vfs_mount_put(real);
    }
}

/** End an overlay after the VFS has drained its nodes and descriptions. */
static void ovl_unmount(struct vfs_mount *mnt)
{
    struct ovl_fs *fs = mnt->priv;
    unsigned i;

    if (mnt->root) {
        ovl_put(mnt, mnt->root);
    }
    for (i = 0; i < fs->layers; i++) {
        drop_layer(&fs->layer[i]);
    }
    drop_layer(&fs->work);
    kfree(fs);
}

/** Resolve and pin a directory of a backing type with stable node handles. */
static int take_layer(struct vfs_mount *mnt, const char *path, struct vfs_ref *ref, int write)
{
    struct vfs_stat st;
    struct vfs_mount *real;
    int rc = vfs_resolve(NULL, path, 0, ref, NULL, 0);

    if (rc) {
        return rc;
    }
    real = ref->mnt;
    if (real->type != &vfs_ext2_type && real->type != &vfs_tmpfs_type) {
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
    return value && equal(value, "off") &&
           (equal(key, "index") || equal(key, "redirect_dir") || equal(key, "metacopy") ||
            equal(key, "xino"));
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
        if (equal(arg, "lowerdir") && value && !*lower) {
            *lower = value;
        } else if (equal(arg, "upperdir") && value && !*upper) {
            *upper = value;
        } else if (equal(arg, "workdir") && value && !*work) {
            *work = value;
        } else if (equal(arg, "userxattr") && !value) {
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

    root = kzalloc(sizeof(*root));
    if (!root) {
        return -ENOMEM;
    }
    mnt->root = root;
    root->refs = 1;
    root->first = fs->layer[0].mnt ? 0 : 1;
    for (i = root->first; i < fs->layers; i++) {
        vfs_ref_hold(&fs->layer[i]);
        root->real[i] = fs->layer[i].node;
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
        mnt->root = NULL;
        mnt->priv = NULL;
        return rc;
    }
    mnt->max_bytes = fs->layer[fs->layer[0].mnt ? 0 : 1].mnt->max_bytes;
    mnt->sb_posixacl = 1;
    mnt->names_after_call = 1;
    return 0;
}

static struct vfs_ops ovl_ops;

const struct vfs_type vfs_overlay_type = {"overlay", ovl_mount, &ovl_ops,        1,    1, 0, 0, 0,
                                          0,         0,         VFS_DIRECT_NONE, NULL, 0, 1};

struct vfs_mount *ovl_base(struct vfs_mount *mnt)
{
    return mnt->bind_of ? mnt->bind_of : mnt;
}

/** Register the overlay mount type. */
void overlay_start(void)
{
    ovl_ops.lookup = ovl_lookup;
    ovl_ops.hold = ovl_hold;
    ovl_ops.put = ovl_put;
    ovl_ops.getattr = ovl_getattr;
    ovl_ops.open = ovl_open;
    ovl_ops.release = ovl_release;
    ovl_ops.read = ovl_read;
    ovl_ops.write = ovl_write;
    ovl_ops.truncate = ovl_truncate;
    ovl_ops.setattr = ovl_setattr;
    ovl_ops.fsync = ovl_fsync;
    ovl_ops.sync = ovl_sync;
    ovl_ops.xattr = ovl_xattr;
    ovl_ops.readlink = ovl_readlink;
    ovl_ops.statfs = ovl_statfs;
    ovl_ops.unmount = ovl_unmount;
    ovl_ops.path = ovl_path;
    ovl_ops.check_acl = ovl_check_acl;
    ovl_ops.handle_node = ovl_handle_node;
    ovl_names_ops(&ovl_ops);
    (void)vfs_register_type(&vfs_overlay_type);
}
