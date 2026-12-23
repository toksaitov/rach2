/* Merged directory streams and updates to the upper namespace. */

#include "overlay.h"

#include "../posixacl.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../proc/process.h"

/** Name an attribute that protects a whiteout during a backing change. */
static const char *pending_attr(const struct ovl_fs *fs)
{
    return fs->userxattr ? "user.overlay.rach2.whiteout" : "trusted.overlay.rach2.whiteout";
}

/** Read a directory's pending whiteout into a VFS_NAME_MAX + 1 byte buffer. */
static int get_pending(const struct ovl_fs *fs, unsigned level, void *dir, char *name)
{
    struct vfs_xattr arg = {VFS_XATTR_GET, NULL, NULL, VFS_NAME_MAX, 0};
    int rc, i;

    name[0] = 0;
    if (!dir || fs->layer[level].mnt->type->ops->rename_flags) {
        return 0;
    }
    arg.name = pending_attr(fs);
    arg.value = name;
    rc = vfs_xattr(fs->layer[level].mnt, dir, &arg);
    if (rc == -ENODATA || rc == -EOPNOTSUPP) {
        return 0;
    }
    if (rc < 0) {
        return rc;
    }
    if (rc == 0 || (name[0] == '.' && (rc == 1 || (rc == 2 && name[1] == '.')))) {
        return -EIO;
    }
    for (i = 0; i < rc; i++) {
        if (name[i] == '/' || !name[i]) {
            return -EIO;
        }
    }
    name[rc] = 0;
    return 0;
}

int ovl_pending_at(const struct ovl_fs *fs, unsigned level, void *dir, const char *name)
{
    char pending[VFS_NAME_MAX + 1];
    const char *at = pending;
    int rc = get_pending(fs, level, dir, pending);

    if (rc) {
        return rc;
    }
    while (*name && *name == *at) {
        name++;
        at++;
    }
    return *name == *at;
}

/** Return a directory record's visibility when read from level i. */
static int visible(const struct ovl_fs *fs, const struct ovl_node *dir, unsigned i,
                   const struct vfs_dirent *ent)
{
    struct vfs_stat st;
    void *node = NULL;
    unsigned j;
    int rc;

    if (ent->type == VFS_DT_OF(OVL_CHR) || ent->type == VFS_DT_UNKNOWN) {
        rc = ovl_child(fs->layer[i].mnt, dir->real[i], ent->name, &node, &st);
        if (rc) {
            return rc == -ENOENT ? 0 : rc;
        }
        ovl_put_real(fs->layer[i].mnt, node);
        if (ovl_whiteout(&st)) {
            return 0;
        }
    }
    for (j = dir->first; j < i; j++) {
        rc = ovl_child(fs->layer[j].mnt, dir->real[j], ent->name, &node, NULL);
        if (!rc) {
            ovl_put_real(fs->layer[j].mnt, node);
            return 0;
        }
        if (rc != -ENOENT) {
            return rc;
        }
        rc = ovl_pending_at(fs, j, dir->real[j], ent->name);
        if (rc) {
            return rc < 0 ? rc : 0;
        }
    }
    return 1;
}

/** Reset or discard a directory stream's current backing handle. */
void ovl_dir_reset(const struct ovl_fs *fs, struct ovl_file *f)
{
    if (f->dir_handle) {
        vfs_release(fs->layer[f->dir_level].mnt, f->dir_handle);
        f->dir_handle = NULL;
    }
    f->dir_level = f->node->first;
    f->dir_cursor = 0;
    f->dir_pos = 0;
}

/** The next record of the layer the stream `f` stands in, whose directory
 * there is `node`, opened when the stream has no handle on it: 1, 0 at its
 * end, or a negative errno. */
static int layer_next(const struct ovl_fs *fs, struct ovl_file *f, void *node,
                      struct vfs_dirent *ent)
{
    struct vfs_mount *real = fs->layer[f->dir_level].mnt;
    int rc = 0, entered = ovl_layer_enter(real);

    if (!f->dir_handle) {
        rc = vfs_open_node(real, node, 0, &f->dir_handle);
    }
    if (!rc) {
        rc = vfs_readdir(real, f->dir_handle, &f->dir_cursor, ent);
    }
    ovl_layer_leave(real, entered);
    return rc;
}

/** Advance a stream to the next name whose layer wins the lookup. */
static int dir_next(const struct ovl_fs *fs, struct ovl_file *f, struct vfs_dirent *ent)
{
    void *node;
    int rc;

    while (f->dir_level < f->node->end) {
        node = f->node->real[f->dir_level];
        rc = node ? layer_next(fs, f, node, ent) : 0;
        if (rc < 0) {
            return rc;
        }
        if (rc == 0) {
            if (f->dir_handle) {
                vfs_release(fs->layer[f->dir_level].mnt, f->dir_handle);
                f->dir_handle = NULL;
            }
            f->dir_cursor = 0;
            f->dir_level++;
        } else if (!ovl_dots(ent->name)) {
            rc = visible(fs, f->node, f->dir_level, ent);
            if (rc) {
                ent->ino |= (uint64_t)f->dir_level << 56;
                return rc;
            }
        }
    }
    return 0;
}

/** The entry of the directory at `*cursor`: 0 is ".", 1 is "..", and each
 * name shown follows. The stream `f` goes on from its last place, or for one
 * before that from the start. 1, 0 at the end, or a negative errno. The caller
 * holds `fs->tree` to read. */
static int entry_at(const struct ovl_fs *fs, struct ovl_file *f, uint32_t *cursor,
                    struct vfs_dirent *ent)
{
    const struct ovl_node *n;
    struct vfs_stat st;
    int rc;

    if (*cursor < f->dir_pos || *cursor == 0) {
        ovl_dir_reset(fs, f);
    }
    if (*cursor < 2) {
        n = *cursor && f->node->parent ? f->node->parent : f->node;
        rc = vfs_getattr(fs->layer[n->first].mnt, n->real[n->first], &st);
        if (!rc) {
            k_memcpy(ent->name, *cursor ? ".." : ".", *cursor ? 3 : 2);
            ent->ino = st.ino | (uint64_t)n->first << 56;
            ent->type = VFS_DT_DIR;
            ent->is_dir = 1;
            f->dir_pos = ++*cursor;
            rc = 1;
        }
        return rc;
    }
    if (f->dir_pos < 2) {
        f->dir_pos = 2;
    }
    do {
        rc = dir_next(fs, f, ent);
        if (rc <= 0) {
            return rc;
        }
    } while (f->dir_pos++ < *cursor);
    *cursor = f->dir_pos;
    return rc;
}

/** The entry of a merged directory at the cursor. The description's lock keeps
 * the stream to one reader, and `fs->tree` keeps what the layers show still
 * for the length of a record. */
static int ovl_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor,
                       struct vfs_dirent *ent)
{
    struct ovl_fs *fs = mnt->priv;
    int rc;

    down_read(&fs->tree);
    rc = entry_at(fs, handle, cursor, ent);
    up_read(&fs->tree);
    return rc;
}

/* A listing in one call (`ovl_iterate`): the stream, and the caller's cursor
 * and function. */
struct listing {
    struct ovl_file *f;
    uint32_t *cursor;
    vfs_dirent_put put;
    void *arg;
    int ended; /* the function refused an entry */
};

/** The `vfs_dirent_put` of a layer's directory whose names no layer above can
 * hide: give the caller's function the entry, or end the layer's listing
 * before one that may be a whiteout, which takes a look at its inode
 * (`visible`), or that the function refuses. */
static int pass_entry(void *arg, const struct vfs_dirent *ent, uint32_t next)
{
    struct listing *l = arg;
    struct ovl_file *f = l->f;
    struct vfs_dirent out;

    (void)next;
    if (ovl_dots(ent->name)) {
        return 0;
    }
    if (ent->type == VFS_DT_OF(OVL_CHR) || ent->type == VFS_DT_UNKNOWN) {
        return 1;
    }
    out = *ent;
    out.ino |= (uint64_t)f->dir_level << 56;
    l->ended = l->put(l->arg, &out, f->dir_pos + 1);
    if (!l->ended) {
        *l->cursor = ++f->dir_pos;
    }
    return l->ended;
}

/** Give the entries of the first layer that shows the directory, from the
 * stream's place on, in one call of that layer: 0 at their end or where
 * `pass_entry` ended them, or a negative errno. */
static int first_layer(const struct ovl_fs *fs, struct listing *l)
{
    struct ovl_file *f = l->f;
    struct vfs_mount *real = fs->layer[f->dir_level].mnt;
    int rc = 0, entered = ovl_layer_enter(real);

    if (!f->dir_handle) {
        rc = vfs_open_node(real, f->node->real[f->dir_level], 0, &f->dir_handle);
    }
    if (!rc) {
        rc = vfs_iterate(real, f->dir_handle, &f->dir_cursor, pass_entry, l);
    }
    ovl_layer_leave(real, entered);
    return rc;
}

/** Give the entry at the caller's cursor by a look at each layer above it: 1,
 * 0 at the end or when the caller's function refused it, or a negative errno.
 * After a refusal the stream is back before the entry, so that the next call
 * finds its place without reading the directory from the start again. */
static int one_entry(const struct ovl_fs *fs, struct listing *l)
{
    struct ovl_file *f = l->f;
    struct vfs_dirent ent;
    unsigned level = f->dir_level;
    uint32_t at = f->dir_cursor, pos = f->dir_pos, next = *l->cursor;
    int rc;

    k_memset(&ent, 0, sizeof(ent));
    rc = entry_at(fs, f, &next, &ent);
    if (rc <= 0) {
        return rc;
    }
    l->ended = l->put(l->arg, &ent, next);
    if (!l->ended) {
        *l->cursor = next;
        return 1;
    }
    if (pos == *l->cursor && pos >= 2) {
        if (f->dir_level != level && f->dir_handle) {
            vfs_release(fs->layer[f->dir_level].mnt, f->dir_handle);
            f->dir_handle = NULL;
        }
        f->dir_level = level;
        f->dir_cursor = at;
        f->dir_pos = pos;
    }
    return 0;
}

/** The `iterate` of `vfs_ops`: the entries `ovl_readdir` would give one by
 * one, in one hold of `fs->tree`. Those of the first layer that shows the
 * directory, which are all of most directories, come in one call of that
 * layer, as Linux's `ovl_iterate` hands a directory of one layer to it
 * (fs/overlayfs/readdir.c). */
static int ovl_iterate(struct vfs_mount *mnt, void *handle, uint32_t *cursor, vfs_dirent_put put,
                       void *arg)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_file *f = handle;
    struct listing l;
    int rc;

    l.f = f;
    l.cursor = cursor;
    l.put = put;
    l.arg = arg;
    l.ended = 0;
    down_read(&fs->tree);
    do {
        rc = 0;
        if (*cursor >= 2 && *cursor == f->dir_pos && f->dir_level == f->node->first) {
            rc = first_layer(fs, &l);
        }
        if (rc == 0 && !l.ended) {
            rc = one_entry(fs, &l);
        }
    } while (rc > 0);
    up_read(&fs->tree);
    return rc;
}

/** Return whether the underlying layers have an entry at this name. */
static int lower_present(const struct ovl_fs *fs, const struct ovl_node *dir, const char *name)
{
    struct vfs_stat st;
    void *node = NULL;
    int rc;
    unsigned i;

    for (i = 1; i < dir->end; i++) {
        rc = ovl_child(fs->layer[i].mnt, dir->real[i], name, &node, &st);
        if (!rc) {
            ovl_put_real(fs->layer[i].mnt, node);
            return !ovl_whiteout(&st);
        }
        if (rc != -ENOENT) {
            return rc;
        }
        rc = ovl_pending_at(fs, i, dir->real[i], name);
        if (rc) {
            return rc < 0 ? rc : 0;
        }
    }
    return 0;
}

/** Hold the target only when its upper entry is a whiteout. */
static int target_whiteout(const struct ovl_fs *fs, const struct ovl_node *dir, const char *name,
                           void **node)
{
    struct vfs_stat st;
    int rc = ovl_child(fs->layer[0].mnt, dir->real[0], name, node, &st);

    if (rc == -ENOENT) {
        return 0;
    }
    if (rc) {
        return rc;
    }
    if (ovl_whiteout(&st)) {
        return 1;
    }
    ovl_put_real(fs->layer[0].mnt, *node);
    *node = NULL;
    return -EEXIST;
}

/** Keep lower directory entries out of a newly made upper directory. */
static int set_opaque(struct ovl_fs *fs, void *node)
{
    char value = 'y';
    struct vfs_xattr arg = {VFS_XATTR_SET, NULL, NULL, 1, 0};

    arg.name = ovl_opaque_name(fs);
    arg.value = &value;

    return vfs_xattr(fs->work.mnt, node, &arg);
}

/** Make an entry in an upper directory that already exists. */
static int make_upper(const struct vfs_ref *dir, const char *name, uint32_t mode, uint32_t rdev,
                      const char *target)
{
    void *node = NULL;
    uint32_t type = mode & OVL_TYPE;
    int rc;

    vfs_node_lock(dir);
    if (type == OVL_DIR) {
        rc = vfs_mkdir(dir->mnt, dir->node, name, mode);
    } else if (type == OVL_LINK) {
        rc = vfs_symlink(dir->mnt, dir->node, name, target);
    } else if (type == OVL_REG) {
        rc = vfs_create(dir->mnt, dir->node, name, mode, &node);
    } else {
        rc = vfs_mknod(dir->mnt, dir->node, name, mode, rdev, &node);
    }
    vfs_node_unlock(dir);
    ovl_put_real(dir->mnt, node);
    return rc;
}

/** Set or clear a pending whiteout under the overlay name lock. */
static int set_pending(const struct ovl_fs *fs, void *dir, const char *name)
{
    struct vfs_xattr arg;
    char value[VFS_NAME_MAX + 1];

    arg.op = name ? VFS_XATTR_SET : VFS_XATTR_REMOVE;
    arg.name = pending_attr(fs);
    arg.value = value;
    arg.size = name ? (uint32_t)k_strlen(name) : 0;
    arg.flags = 0;
    if (name) {
        k_memcpy(value, name, arg.size);
    }
    return vfs_xattr(fs->work.mnt, dir, &arg);
}

/** Convert a pending whiteout to a device entry if the name is absent. */
static int settle_pending(const struct ovl_fs *fs, void *dir)
{
    struct vfs_ref upper;
    char name[VFS_NAME_MAX + 1];
    void *node;
    int rc = get_pending(fs, 0, dir, name);

    if (rc || !name[0]) {
        return rc;
    }
    upper.mnt = fs->work.mnt;
    upper.node = dir;
    rc = ovl_child(upper.mnt, dir, name, &node, NULL);
    if (rc == -ENOENT) {
        rc = make_upper(&upper, name, OVL_CHR, 0, NULL);
    } else if (!rc) {
        ovl_put_real(upper.mnt, node);
    }
    return rc ? rc : set_pending(fs, dir, NULL);
}

/** Reserve the pending slot before changing a whiteout or the name above it. */
static int mark_pending(const struct ovl_fs *fs, void *dir, const char *name)
{
    int rc = settle_pending(fs, dir);

    return rc ? rc : set_pending(fs, dir, name);
}

/** Move a directory over a whiteout without exposing the lower name. */
static int move_over_whiteout(struct ovl_fs *fs, const struct vfs_ref *dir, const char *name,
                              void *from, const char *oldname)
{
    int rc;

    if (dir->mnt->type->ops->rename_flags) {
        struct vfs_ref olddir;

        olddir.mnt = dir->mnt;
        olddir.node = from;
        rc = ovl_move(fs, from, oldname, dir->node, name, VFS_RENAME_EXCHANGE);
        if (!rc) {
            (void)ovl_remove_real(&olddir, oldname, 0);
        }
        return rc;
    }
    rc = mark_pending(fs, dir->node, name);
    if (!rc) {
        rc = ovl_remove_real(dir, name, 0);
        if (!rc) {
            rc = ovl_move(fs, from, oldname, dir->node, name, 0);
        }
        (void)settle_pending(fs, dir->node);
    }
    return rc;
}

/** Publish a staged inode over a whiteout and dispose of the work entry. */
static int replace_whiteout(struct ovl_fs *fs, const struct vfs_ref *dir, const char *name,
                            const char *temp, uint32_t mode, void *node)
{
    int rc;

    if ((mode & OVL_TYPE) == OVL_DIR) {
        rc = move_over_whiteout(fs, dir, name, fs->work.node, temp);
    } else {
        rc = ovl_move(fs, fs->work.node, temp, dir->node, name, 0);
    }
    if (rc) {
        ovl_unstage(fs, temp, mode, node);
    } else {
        ovl_put_real(fs->work.mnt, node);
    }
    return rc;
}

struct ovl_create {
    const char *name;
    uint32_t mode, rdev;
    const char *target;
};

#define OVL_SGID 02000u

/** The default ACL of upper directory `dir` into `a`, empty for none or for
 * a file system that keeps none. 0, or -errno. */
static int default_acl(struct ovl_fs *fs, void *dir, struct posix_acl *a)
{
    struct vfs_xattr arg = {VFS_XATTR_GET, POSIX_ACL_DEFAULT_NAME, NULL, 0, 0};
    int rc;

    a->count = 0;
    a->e = NULL;
    rc = vfs_xattr(fs->work.mnt, dir, &arg);
    if (rc == -ENODATA || rc == -EOPNOTSUPP || rc == 0) {
        return 0;
    }
    if (rc < 0) {
        return rc;
    }
    arg.size = (uint32_t)rc;
    arg.value = kmalloc(arg.size);
    if (!arg.value) {
        return -ENOMEM;
    }
    rc = vfs_xattr(fs->work.mnt, dir, &arg);
    if (rc >= 0) {
        rc = posix_acl_from_xattr(arg.value, (uint32_t)rc, a);
    }
    kfree(arg.value);
    return rc;
}

/** Set the ACL `a` under the attribute `name` of the staged `node`, whose
 * lock the caller holds; nothing for an empty one. 0, or -errno. */
static int stage_acl(struct ovl_fs *fs, void *node, const char *name, const struct posix_acl *a)
{
    struct vfs_xattr arg = {VFS_XATTR_SET, NULL, NULL, 0, 0};
    int rc;

    if (!a->count) {
        return 0;
    }
    arg.name = name;
    arg.size = (uint32_t)posix_acl_to_xattr(a, NULL, 0);
    arg.value = kmalloc(arg.size);
    if (!arg.value) {
        return -ENOMEM;
    }
    rc = posix_acl_to_xattr(a, arg.value, arg.size);
    if (rc >= 0) {
        rc = vfs_xattr(fs->work.mnt, node, &arg);
    }
    kfree(arg.value);
    return rc < 0 ? rc : 0;
}

/**
 * Give `stage`, made in the work directory with `mode`, which no umask has
 * touched, for a name in upper directory `dir`, what a creation in `dir`
 * itself gives a new inode, as Linux's `ovl_create_over_whiteout` gives its
 * temporary file: the ACLs `dir`'s default ACL gives, with the mode they
 * fit, or without one the mode less the umask (`posix_acl_inherit`); and
 * the caller's group, or the group of a setgid `dir`, which passes the bit
 * on to a directory, as `inode_init_owner` gives them. A symbolic link
 * takes the group alone. Nothing the work directory gave stays: its ACLs
 * are gone (`ovl_stage`), and the mode and the group are set whole.
 * 0, or -errno.
 */
static int stage_inherit(struct ovl_fs *fs, void *dir, void *stage, uint32_t mode)
{
    struct vfs_ref ref;
    struct vfs_stat parent, st;
    struct posix_acl_new acls;
    uint32_t type = mode & OVL_TYPE, m = mode;
    int what = VFS_SET_GID, rc;

    ref.mnt = fs->work.mnt;
    ref.node = stage;
    k_memset(&st, 0, sizeof(st));
    rc = vfs_getattr(ref.mnt, dir, &parent);
    if (!rc) {
        rc = vfs_getattr(ref.mnt, stage, &st);
    }
    acls.access.count = 0;
    acls.access.e = NULL;
    acls.dflt.count = 0;
    acls.dflt.e = NULL;
    if (!rc && type != OVL_LINK) {
        rc = default_acl(fs, dir, &acls.dflt);
        if (!rc) {
            rc = posix_acl_inherit(&acls, &m);
        }
        what |= VFS_SET_MODE;
    }
    vfs_node_lock(&ref);
    if (!rc) {
        rc = stage_acl(fs, stage, POSIX_ACL_ACCESS_NAME, &acls.access);
    }
    if (!rc) {
        rc = stage_acl(fs, stage, POSIX_ACL_DEFAULT_NAME, &acls.dflt);
    }
    if (!rc) {
        st.mode = (st.mode & ~07777u) | (m & 07777u);
        st.gid = current_proc ? current_fsgid() : 0u;
        if (parent.mode & OVL_SGID) {
            st.gid = parent.gid;
            if (type == OVL_DIR) {
                st.mode |= OVL_SGID;
            }
        }
        rc = vfs_setattr(ref.mnt, stage, what, &st);
    }
    vfs_node_unlock(&ref);
    posix_acl_new_free(&acls);
    return rc;
}

/** Make the entry `make` in the upper directory of `dir`, in place where the
 * name has nothing there, and otherwise over its whiteout, staged first.
 * Under `fs->tree`, held to write. */
static int make_over(struct ovl_fs *fs, struct ovl_node *dir, const struct ovl_create *make)
{
    struct vfs_ref upper;
    void *whiteout = NULL, *stage = NULL;
    char temp[OVL_TEMP_LEN];
    const char *name = make->name;
    uint32_t mode = make->mode;
    int rc;

    upper.mnt = fs->work.mnt;
    upper.node = dir->real[0];
    rc = target_whiteout(fs, dir, name, &whiteout);
    if (rc == 0) {
        if ((mode & OVL_TYPE) == OVL_DIR) {
            rc = ovl_pending_at(fs, 0, upper.node, name);
        }
        if (rc == 1) {
            rc = settle_pending(fs, upper.node);
            if (!rc) {
                rc = target_whiteout(fs, dir, name, &whiteout);
            }
        }
        if (rc == 0) {
            rc = make_upper(&upper, name, mode, make->rdev, make->target);
        }
    }
    if (rc == 1) {
        rc = ovl_stage(fs, temp, mode, make->rdev, make->target, &stage);
        if (!rc) {
            rc = stage_inherit(fs, upper.node, stage, mode);
            if (!rc && (mode & OVL_TYPE) == OVL_DIR) {
                rc = set_opaque(fs, stage);
            }
            if (rc) {
                ovl_unstage(fs, temp, mode, stage);
            }
        }
        if (!rc) {
            rc = replace_whiteout(fs, &upper, name, temp, mode, stage);
        }
        ovl_put_real(fs->work.mnt, whiteout);
    }
    return rc;
}

/** Create an entry, preserving a lower name's suppression on failure. */
static int make_entry(struct vfs_mount *mnt, void *parent, const struct ovl_create *make,
                      void **result)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_node *dir = parent ? parent : mnt->root;
    void *found;
    int rc;

    rc = ovl_lookup(mnt, dir, make->name, &found);
    if (!rc) {
        ovl_put(mnt, found);
        return -EEXIST;
    }
    if (rc != -ENOENT) {
        return rc;
    }
    rc = ovl_copy_up(mnt, dir);
    if (rc) {
        return rc;
    }
    down_write(&fs->tree);
    rc = make_over(fs, dir, make);
    up_write(&fs->tree);
    if (!rc && result) {
        if ((make->mode & OVL_TYPE) == OVL_CHR && make->rdev == 0) {
            *result = NULL;
        } else {
            rc = ovl_lookup(mnt, dir, make->name, result);
        }
    }
    return rc;
}

/** Create a regular file in the merged namespace and return its node held. */
static int create_file(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode,
                       void **node)
{
    struct ovl_create make;

    make.name = name;
    make.mode = mode | OVL_REG;
    make.rdev = 0;
    make.target = NULL;
    return make_entry(mnt, dir, &make, node);
}

/** Create a directory in the upper layer. */
static int make_dir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode)
{
    struct ovl_create make;

    make.name = name;
    make.mode = mode | OVL_DIR;
    make.rdev = 0;
    make.target = NULL;
    return make_entry(mnt, dir, &make, NULL);
}

/** Create a symbolic link in the upper layer. */
static int make_link(struct vfs_mount *mnt, void *dir, const char *name, const char *target)
{
    struct ovl_create make;

    make.name = name;
    make.mode = OVL_LINK | 0777;
    make.rdev = 0;
    make.target = target;
    return make_entry(mnt, dir, &make, NULL);
}

/** Create a special file or whiteout in the upper layer. */
static int make_node(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode,
                     uint32_t rdev, void **node)
{
    struct ovl_create make;

    make.name = name;
    make.mode = mode;
    make.rdev = rdev;
    make.target = NULL;
    return make_entry(mnt, dir, &make, node);
}

/** Check a directory for any visible entry besides dot and dot-dot. */
static int empty_dir(struct ovl_fs *fs, struct ovl_node *node)
{
    struct ovl_file f;
    struct vfs_dirent ent;
    int rc;

    k_memset(&f, 0, sizeof(f));
    f.node = node;
    f.dir_level = node->first;
    rc = dir_next(fs, &f, &ent);
    ovl_dir_reset(fs, &f);
    return rc > 0 ? -ENOTEMPTY : rc;
}

/** Hide a lower name by renaming a staged whiteout into the upper layer. */
static int hide_lower(struct ovl_fs *fs, const struct vfs_ref *dir, const char *name, int exchange)
{
    char temp[OVL_TEMP_LEN];
    void *node = NULL;
    int rc = ovl_stage(fs, temp, OVL_CHR, 0, NULL, &node);

    if (!rc) {
        rc = ovl_move(fs, fs->work.node, temp, dir->node, name, exchange ? VFS_RENAME_EXCHANGE : 0);
        if (rc) {
            ovl_unstage(fs, temp, OVL_CHR, node);
        } else {
            if (exchange) {
                ovl_unstage(fs, temp, OVL_DIR, NULL);
            }
            ovl_put_real(fs->work.mnt, node);
        }
    }
    return rc;
}

/** Discard only whiteouts from a directory known empty in the merged view,
 * which merges with no lower one from then on. Under `fs->tree`, held to
 * write. */
static int purge_whiteouts(struct ovl_fs *fs, struct ovl_node *node)
{
    struct vfs_ref upper;
    struct vfs_dirent ent;
    struct vfs_stat st;
    uint32_t cursor = 0;
    void *handle, *child;
    int rc, opaque = 0;

    upper.mnt = fs->work.mnt;
    upper.node = node->real[0];
    rc = vfs_open_node(upper.mnt, upper.node, 0, &handle);
    if (rc) {
        return rc;
    }
    while ((rc = vfs_readdir(upper.mnt, handle, &cursor, &ent)) > 0) {
        if (ent.name[0] == '.' && (!ent.name[1] || (ent.name[1] == '.' && !ent.name[2]))) {
            continue;
        }
        rc = ovl_child(upper.mnt, upper.node, ent.name, &child, &st);
        if (rc) {
            break;
        }
        ovl_put_real(upper.mnt, child);
        if (!ovl_whiteout(&st)) {
            rc = -ENOTEMPTY;
            break;
        }
        if (!opaque) {
            rc = set_opaque(fs, upper.node);
            if (rc) {
                break;
            }
            node->end = 1;
            opaque = 1;
        }
        rc = ovl_remove_real(&upper, ent.name, 0);
        if (rc) {
            break;
        }
    }
    vfs_release(upper.mnt, handle);
    return rc;
}

/** Remove an upper directory and keep its lower namesake hidden. */
static int hide_dir(struct ovl_fs *fs, const struct vfs_ref *dir, const char *name)
{
    int rc;

    if (dir->mnt->type->ops->rename_flags) {
        return hide_lower(fs, dir, name, 1);
    }
    rc = mark_pending(fs, dir->node, name);
    if (!rc) {
        rc = ovl_remove_real(dir, name, 1);
        (void)settle_pending(fs, dir->node);
    }
    return rc;
}

/** Take the name `name` of `n` out of the upper directory of `dir`, without
 * exposing a lower name that it covered. Under `fs->tree`, held to write. */
static int remove_name(struct ovl_fs *fs, struct ovl_node *dir, const char *name,
                       struct ovl_node *n, int directory)
{
    struct vfs_ref upper;
    int lower, rc = directory && n->real[0] ? purge_whiteouts(fs, n) : 0;

    if (rc) {
        return rc;
    }
    lower = lower_present(fs, dir, name);
    upper.mnt = fs->work.mnt;
    upper.node = dir->real[0];
    if (lower < 0) {
        return lower;
    }
    if (!lower) {
        return ovl_remove_real(&upper, name, directory);
    }
    return directory && n->real[0] ? hide_dir(fs, &upper, name) : hide_lower(fs, &upper, name, 0);
}

/** Remove an entry from the merged namespace. */
static int remove_entry(struct vfs_mount *mnt, void *parent, const char *name, int directory)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_node *dir = parent ? parent : mnt->root;
    struct ovl_node *n;
    struct vfs_stat st;
    void *found;
    int rc;

    rc = ovl_lookup(mnt, dir, name, &found);
    if (rc) {
        return rc;
    }
    n = found;
    rc = mnt->type->ops->getattr(mnt, n, &st);
    if (!rc && ((st.mode & OVL_TYPE) == OVL_DIR) != directory) {
        rc = directory ? -ENOTDIR : -EISDIR;
    }
    if (!rc && directory) {
        rc = empty_dir(fs, n);
    }
    if (!rc) {
        rc = ovl_copy_up(mnt, dir);
    }
    if (!rc) {
        down_write(&fs->tree);
        rc = remove_name(fs, dir, name, n, directory);
        if (!rc) {
            ovl_forget(n);
        }
        up_write(&fs->tree);
    }
    ovl_put(mnt, n);
    return rc;
}

/** Unlink a non-directory name in the merged namespace. */
static int unlink_file(struct vfs_mount *mnt, void *dir, const char *name)
{
    return remove_entry(mnt, dir, name, 0);
}

/** Remove an empty merged directory. */
static int remove_dir(struct vfs_mount *mnt, void *dir, const char *name)
{
    return remove_entry(mnt, dir, name, 1);
}

/** Create a second name for a copied-up file. */
static int link_file(struct vfs_mount *mnt, void *parent, const char *name, void *node)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_node *dir = parent ? parent : mnt->root;
    struct ovl_node *n = node;
    struct vfs_ref upper;
    void *found, *whiteout = NULL;
    char temp[OVL_TEMP_LEN];
    int rc;

    rc = ovl_lookup(mnt, dir, name, &found);
    if (!rc) {
        ovl_put(mnt, found);
        return -EEXIST;
    }
    if (rc != -ENOENT) {
        return rc;
    }
    rc = ovl_copy_up(mnt, n);
    if (!rc) {
        rc = ovl_copy_up(mnt, dir);
    }
    if (rc) {
        return rc;
    }
    upper.mnt = fs->work.mnt;
    upper.node = dir->real[0];
    down_write(&fs->tree);
    rc = target_whiteout(fs, dir, name, &whiteout);
    if (!rc) {
        rc = ovl_link_real(&upper, name, n->real[0]);
    } else if (rc == 1) {
        rc = ovl_stage_link(fs, temp, n->real[0]);
        if (!rc) {
            rc = ovl_move(fs, fs->work.node, temp, upper.node, name, 0);
            if (rc) {
                ovl_unstage(fs, temp, OVL_REG, NULL);
            }
        }
        ovl_put_real(fs->work.mnt, whiteout);
    }
    up_write(&fs->tree);
    return rc;
}

/** Check a replacement, returning 1 when both names name the same inode. */
static int rename_target(struct vfs_mount *mnt, const struct vfs_stat *src, struct ovl_node *old)
{
    struct vfs_stat dst;
    int rc = mnt->type->ops->getattr(mnt, old, &dst);
    int directory = (src->mode & OVL_TYPE) == OVL_DIR;

    if (rc) {
        return rc;
    }
    if (src->ino == dst.ino) {
        return 1;
    }
    if (directory != ((dst.mode & OVL_TYPE) == OVL_DIR)) {
        return directory ? -ENOTDIR : -EISDIR;
    }
    return directory ? empty_dir(mnt->priv, old) : 0;
}

/** Return whether the destination sits below the directory being moved. */
static int below(const struct ovl_node *dir, const struct ovl_node *node)
{
    while (dir && dir != node) {
        dir = dir->parent;
    }
    return dir != NULL;
}

/* A rename under way. */
struct ovl_rename {
    struct ovl_node *node;
    struct ovl_node *to;  /* the directory it goes to */
    char *name;           /* its name there, from the heap, the node's own once it has moved */
    struct ovl_node *old; /* what it replaces, or NULL */
    int whiteout;         /* its old name hides a lower one */
    int directory;
};

/** Move the upper entry of the renamed node to its new place. Under
 * `fs->tree`, held to write. */
static int move_upper(struct ovl_fs *fs, const struct ovl_rename *r)
{
    const struct ovl_node *n = r->node;
    struct vfs_ref dest;
    void *from = n->parent->real[0], *target;
    int pending, rc;

    dest.mnt = fs->work.mnt;
    dest.node = r->to->real[0];
    if (r->directory) {
        rc = target_whiteout(fs, r->to, r->name, &target);
        if (rc == 1) {
            ovl_put_real(dest.mnt, target);
            return move_over_whiteout(fs, &dest, r->name, from, n->name);
        }
        if (rc && rc != -EEXIST) {
            return rc;
        }
    }
    pending = r->whiteout && !dest.mnt->type->ops->rename_flags;
    if (pending) {
        rc = mark_pending(fs, from, n->name);
        if (rc) {
            return rc;
        }
    }
    rc = ovl_move(fs, from, n->name, dest.node, r->name,
                  r->whiteout && !pending ? VFS_RENAME_WHITEOUT : 0);
    if (pending) {
        (void)settle_pending(fs, from);
    }
    return rc;
}

/** Copy up the source and the destination directory, then rename in the upper
 * layer and in the table. */
static int move_node(struct vfs_mount *mnt, const struct ovl_rename *r)
{
    struct ovl_fs *fs = mnt->priv;
    int rc = ovl_copy_up(mnt, r->node);

    if (!rc) {
        rc = ovl_copy_up(mnt, r->to);
    }
    if (rc) {
        return rc;
    }
    down_write(&fs->tree);
    rc = move_upper(fs, r);
    if (!rc) {
        if (r->old) {
            ovl_forget(r->old);
        }
        ovl_node_move(r->node, r->to, r->name);
    }
    up_write(&fs->tree);
    return rc;
}

/** Make the upper directory a rename moves ready for its new name: opaque over
 * a lower namesake there, and the empty directory it replaces, if any, without
 * its whiteouts. */
static int clear_target(struct ovl_fs *fs, const struct ovl_rename *r)
{
    int rc;

    down_write(&fs->tree);
    rc = lower_present(fs, r->to, r->name);
    if (rc > 0) {
        rc = set_opaque(fs, r->node->real[0]);
    }
    if (!rc && r->old && r->old->real[0]) {
        rc = purge_whiteouts(fs, r->old);
    }
    up_write(&fs->tree);
    return rc;
}

/** Find what the rename of `oldname` in `from` to `newname` in `r->to` moves
 * and replaces, held, and check that it may: 0, 1 when both names are of one
 * inode and nothing is to be done, or a negative errno. */
static int rename_check(struct vfs_mount *mnt, struct ovl_node *from, const char *oldname,
                        const char *newname, struct ovl_rename *r)
{
    struct ovl_fs *fs = mnt->priv;
    struct vfs_stat src;
    void *found;
    int rc = ovl_lookup(mnt, from, oldname, &found);

    if (rc) {
        return rc;
    }
    r->node = found;
    rc = mnt->type->ops->getattr(mnt, r->node, &src);
    if (rc) {
        return rc;
    }
    r->directory = (src.mode & OVL_TYPE) == OVL_DIR;
    if (r->directory && below(r->to, r->node)) {
        return -EINVAL;
    }
    rc = ovl_lookup(mnt, r->to, newname, &found);
    if (!rc) {
        r->old = found;
        rc = rename_target(mnt, &src, r->old);
    } else if (rc == -ENOENT) {
        rc = 0;
    }
    if (rc) {
        return rc;
    }
    r->whiteout = lower_present(fs, from, oldname);
    if (r->whiteout < 0) {
        return r->whiteout;
    }
    return r->directory && r->whiteout ? -EXDEV : 0;
}

/** Move an upper name, leaving a native whiteout if it covered a lower one. */
static int rename_entry(struct vfs_mount *mnt, void *oldparent, const char *oldname,
                        void *newparent, const char *newname)
{
    uint32_t len = (uint32_t)k_strlen(newname) + 1u;
    struct ovl_rename r;
    int rc;

    k_memset(&r, 0, sizeof(r));
    r.to = newparent ? newparent : mnt->root;
    rc = rename_check(mnt, oldparent ? oldparent : mnt->root, oldname, newname, &r);
    if (!rc) {
        r.name = kmalloc(len);
        rc = r.name ? 0 : -ENOMEM;
    }
    if (!rc) {
        k_memcpy(r.name, newname, len);
        rc = r.directory ? clear_target(mnt->priv, &r) : 0;
        if (!rc) {
            rc = move_node(mnt, &r);
        }
        if (rc) {
            kfree(r.name);
        }
    }
    ovl_put(mnt, r.old);
    ovl_put(mnt, r.node);
    return rc < 0 ? rc : 0;
}

/** Install the directory and namespace operations on the overlay type. */
void ovl_names_ops(struct vfs_ops *ops)
{
    ops->readdir = ovl_readdir;
    ops->iterate = ovl_iterate;
    ops->create = create_file;
    ops->mkdir = make_dir;
    ops->symlink = make_link;
    ops->mknod = make_node;
    ops->unlink = unlink_file;
    ops->rmdir = remove_dir;
    ops->link = link_file;
    ops->rename = rename_entry;
}
