/* The lifetime and attributes of nodes named by a FUSE daemon. */

#include "fusefs.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../proc/ns.h"

/** Return 1 when two terminated names match. */
static int same_name(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** Tell the daemon that this kernel has given up its references to an ID. */
static void forget(struct fuse_fs *fs, uint64_t id, uint64_t count)
{
    if (count && fuse_forget(fs->conn, id, count) == -ENOMEM) {
        fuse_conn_abort(fs->conn);
    }
}

/** Allocate a node and add it to the mount's table of held identities. */
static struct fuse_node *node_new(struct fuse_fs *fs, uint64_t id, uint32_t type)
{
    struct fuse_node *n = kzalloc(sizeof(*n));

    if (!n) {
        return NULL;
    }
    n->fs = fs;
    n->id = id;
    n->type = type;
    n->refs = 1;
    n->next = fs->nodes;
    n->link = &fs->nodes;
    if (n->next) {
        n->next->link = &n->next;
    }
    fs->nodes = n;
    return n;
}

struct fuse_node *fuse_root(struct fuse_fs *fs)
{
    return node_new(fs, FUSE_ROOT, FUSE_MODE_DIR);
}

void fuse_hold(struct vfs_mount *mnt, void *node)
{
    struct fuse_node *n = node;
    (void)mnt;
    n->refs++;
}

void fuse_put(struct vfs_mount *mnt, void *node)
{
    struct fuse_node *n = node;

    (void)mnt;
    while (n && --n->refs == 0) {
        struct fuse_node *parent = n->parent;

        *n->link = n->next;
        if (n->next) {
            n->next->link = n->link;
        }
        fuse_made_drop(n);
        forget(n->fs, n->id, n->lookups);
        kfree(n);
        n = parent;
    }
}

/** Update a held directory's path component, guarding against an invalid
 * daemon reply introducing a loop in the parent references. */
static int set_parent(struct vfs_mount *mnt, struct fuse_node *node, struct fuse_node *parent,
                      const char *name)
{
    struct fuse_node *p, *old = node->parent;

    for (p = parent; p; p = p->parent) {
        if (p == node) {
            return -EIO;
        }
    }
    if (parent) {
        fuse_hold(mnt, parent);
        k_strncpy(node->name, name, sizeof(node->name));
    }
    node->parent = parent;
    fuse_put(mnt, old);
    return 0;
}

/** Validate an inode type before using the daemon's attributes in the VFS. */
static int type_valid(uint32_t type)
{
    return type == 0010000u || type == 0020000u || type == FUSE_MODE_DIR || type == 0060000u ||
           type == FUSE_MODE_REG || type == FUSE_MODE_LINK || type == 0140000u;
}

/** Convert a LOOKUP or creation reply into one live node and wire hold. */
static int take_entry(struct vfs_mount *mnt, struct fuse_node *dir, const char *name,
                      const struct fuse_entry_out *out, void **node)
{
    struct fuse_fs *fs = mnt->priv;
    struct fuse_node *n;
    uint32_t type = out->attr.mode & FUSE_MODE_TYPE;
    int rc = 0;

    if (!out->nodeid) {
        return -ENOENT;
    }
    for (n = fs->nodes; n && n->id != out->nodeid; n = n->next) {
    }
    if (!type_valid(type) ||
        (n && (n->type != type || (n->id != FUSE_ROOT && n->generation != out->generation)))) {
        rc = -EIO;
    } else if (!n && !(n = node_new(fs, out->nodeid, type))) {
        rc = -ENOMEM;
    } else {
        if (n->lookups || n->id == FUSE_ROOT) {
            fuse_hold(mnt, n);
        }
        n->lookups++;
        n->generation = out->generation;
        if (type == FUSE_MODE_DIR && n->id != FUSE_ROOT && !same_name(name, "..")) {
            rc = set_parent(mnt, n, dir, name);
        }
        if (rc == 0 && node) {
            *node = n;
        } else {
            fuse_put(mnt, n);
        }
        return rc;
    }
    forget(fs, out->nodeid, 1);
    return rc;
}

/** Send a name operation, whose input `args` gives, that returns a newly
 * held entry. A reply of a daemon before 7.9 ends early and leaves the rest
 * of the entry 0. */
static int entry_call(struct vfs_mount *mnt, struct fuse_node *dir, uint32_t op,
                      const struct fuse_args *args, const char *name, void **node)
{
    struct fuse_entry_out out;
    struct fuse_args call = *args;
    struct fuse_conn *fc = dir->fs->conn;
    int rc = fuse_permission(dir->fs);

    if (rc == 0) {
        rc = fuse_conn_ready(fc);
    }
    if (rc != 0) {
        return rc;
    }
    k_memset(&out, 0, sizeof(out));
    call.out = &out;
    call.min = fuse_conn_minor(fc) < 9 ? FUSE_COMPAT_ENTRY_SIZE : sizeof(out);
    call.max = call.min;
    rc = fuse_call(fc, op, dir->id, &call);
    return rc < 0 ? rc : take_entry(mnt, dir, name, &out, node);
}

int fuse_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    struct fuse_node *d = dir ? dir : mnt->root;
    struct fuse_args args = {0};

    args.in = name;
    args.len = (uint32_t)k_strlen(name) + 1;
    return entry_call(mnt, d, FUSE_LOOKUP, &args, name, node);
}

/** Convert the attribute reply to the VFS format, checking its type, size
 * and subsecond times. An unmapped ID stays outside the caller's identity. */
static int import_attr(struct fuse_node *n, const struct fuse_attr *attr, struct vfs_stat *st)
{
    struct userns *ns = fuse_conn_userns(n->fs->conn);

    if ((attr->mode & FUSE_MODE_TYPE) != n->type || attr->size > 0x7fffffffffffffffull ||
        attr->atime_nsec >= 1000000000u || attr->mtime_nsec >= 1000000000u ||
        attr->ctime_nsec >= 1000000000u) {
        return -EIO;
    }
    k_memset(st, 0, sizeof(*st));
    st->mode = attr->mode & 0177777u;
    st->nlink = attr->nlink;
    st->uid = (uint32_t)ns_uid_to_kernel(ns, attr->uid);
    st->gid = (uint32_t)ns_gid_to_kernel(ns, attr->gid);
    st->ino = attr->ino;
    st->size = attr->size;
    st->blocks = attr->blocks;
    st->blocks_known = 1;
    st->rdev = attr->rdev;
    st->atime_sec = (int64_t)attr->atime;
    st->mtime_sec = (int64_t)attr->mtime;
    st->ctime_sec = (int64_t)attr->ctime;
    st->atime_nsec = attr->atime_nsec;
    st->mtime_nsec = attr->mtime_nsec;
    st->ctime_nsec = attr->ctime_nsec;
    return 0;
}

/** Get or set attributes. The old reply ends at the device number. */
static int attr_call(struct fuse_node *n, uint32_t op, const void *in, uint32_t len,
                     struct vfs_stat *st)
{
    struct fuse_args args = {0};
    struct fuse_attr_out out;
    struct fuse_conn *fc = n->fs->conn;
    int rc = fuse_conn_ready(fc);

    if (rc != 0) {
        return rc;
    }
    args.in = in;
    args.len = op == FUSE_GETATTR && fuse_conn_minor(fc) < 9 ? 0 : len;
    args.out = &out;
    args.min = fuse_conn_minor(fc) < 9 ? FUSE_COMPAT_ATTR_SIZE : sizeof(out);
    args.max = args.min;
    rc = fuse_call(fc, op, n->id, &args);
    return rc < 0 ? rc : import_attr(n, &out.attr, st);
}

int fuse_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    struct fuse_node *n = node ? node : mnt->root;
    uint64_t in[2] = {0, 0};
    int rc = fuse_permission(n->fs);

    return rc ? rc : attr_call(n, FUSE_GETATTR, in, sizeof(in), st);
}

/** Translate the selected VFS attributes to FUSE validity bits and IDs. */
static void export_attr(struct fuse_setattr_in *in, const struct vfs_stat *st, int what,
                        struct userns *ns)
{
    if (what & VFS_SET_MODE) {
        in->valid |= FUSE_ATTR_MODE;
        in->mode = st->mode;
    }
    if (what & VFS_SET_UID) {
        in->valid |= FUSE_ATTR_UID;
        in->uid = ns_uid_from_kernel(ns, st->uid);
    }
    if (what & VFS_SET_GID) {
        in->valid |= FUSE_ATTR_GID;
        in->gid = ns_gid_from_kernel(ns, st->gid);
    }
    if (what & VFS_SET_SIZE) {
        in->valid |= FUSE_ATTR_SIZE;
        in->size = st->size;
    }
    if (what & VFS_SET_ATIME) {
        in->valid |= FUSE_ATTR_ATIME;
        in->atime = (uint64_t)st->atime_sec;
        in->atime_nsec = (uint32_t)st->atime_nsec;
    }
    if (what & VFS_SET_MTIME) {
        in->valid |= FUSE_ATTR_MTIME;
        in->mtime = (uint64_t)st->mtime_sec;
        in->mtime_nsec = (uint32_t)st->mtime_nsec;
    }
    if (what & VFS_SET_CTIME) {
        in->valid |= FUSE_ATTR_CTIME;
        in->ctime = (uint64_t)st->ctime_sec;
        in->ctime_nsec = (uint32_t)st->ctime_nsec;
    }
}

int fuse_set_attrs(struct fuse_node *n, struct fuse_file *f, int what, const struct vfs_stat *st)
{
    struct fuse_setattr_in in;
    struct vfs_stat after;
    int rc = fuse_permission(n->fs);

    if (rc != 0) {
        return rc;
    }
    if (what & VFS_SET_FLAGS) {
        return -EOPNOTSUPP;
    }
    k_memset(&in, 0, sizeof(in));
    export_attr(&in, st, what, fuse_conn_userns(n->fs->conn));
    if (f) {
        in.valid |= FUSE_ATTR_FH;
        in.fh = f->fh;
    }
    return attr_call(n, FUSE_SETATTR, &in, sizeof(in), &after);
}

int fuse_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    return fuse_set_attrs(node ? node : mnt->root, NULL, what, st);
}

int fuse_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    const struct fuse_node *n = node;
    uint32_t at = cap;

    if (at < 2) {
        return -ENAMETOOLONG;
    }
    buf[--at] = '\0';
    for (; n && n != mnt->root; n = n->parent) {
        uint32_t len = (uint32_t)k_strlen(n->name);

        if (at <= len) {
            return -ENAMETOOLONG;
        }
        at -= len;
        k_memcpy(buf + at, n->name, len);
        buf[--at] = '/';
    }
    if (!n) {
        return -ENOENT;
    }
    if (at == cap - 1) {
        buf[--at] = '/';
    }
    k_memmove(buf, buf + at, cap - at);
    return 0;
}

int fuse_mknod(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, uint32_t rdev,
               void **node)
{
    struct fuse_node *d = dir ? dir : mnt->root;
    struct fuse_args args = {0};
    uint32_t in[4] = {0, 0, 0, 0};
    int rc = fuse_conn_ready(d->fs->conn);

    if (rc != 0) {
        return rc;
    }
    in[0] = mode;
    in[1] = rdev;
    args.in = in;
    args.len = fuse_conn_minor(d->fs->conn) < 12 ? 8u : sizeof(in);
    args.data = name;
    args.data_len = (uint32_t)k_strlen(name) + 1;
    return entry_call(mnt, d, FUSE_MKNOD, &args, name, node);
}

/** Make and open a regular file with CREATE, keeping the daemon's handle on
 * the new node for the open that follows (`fuse_made_keep`). 0 with the
 * node held in `*node`, or a negative errno, ENOSYS when the daemon has no
 * CREATE. */
static int create_open(struct vfs_mount *mnt, struct fuse_node *d, const char *name, uint32_t mode,
                       void **node)
{
    struct fuse_args args = {0};
    struct fuse_create_in in;
    struct {
        struct fuse_entry_out entry;
        struct fuse_open_out open;
    } out;
    void *made;
    int rc;

    k_memset(&in, 0, sizeof(in));
    in.flags = FUSE_CREATE_ACCESS | FUSE_CREATE_NEW;
    in.mode = (mode & 07777u) | FUSE_MODE_REG;
    args.in = &in;
    args.len = sizeof(in);
    args.data = name;
    args.data_len = (uint32_t)k_strlen(name) + 1;
    args.out = &out;
    args.min = sizeof(out);
    args.max = sizeof(out);
    rc = fuse_call(d->fs->conn, FUSE_CREATE, d->id, &args);
    if (rc < 0) {
        return rc;
    }
    rc = take_entry(mnt, d, name, &out.entry, &made);
    if (rc < 0) {
        fuse_release_unheld(d->fs, out.entry.nodeid, out.open.fh);
        return rc;
    }
    rc = fuse_made_keep(made, out.open.fh, out.open.flags);
    if (rc < 0) {
        fuse_put(mnt, made);
        return rc;
    }
    *node = made;
    return 0;
}

/**
 * Make a regular file with CREATE, which opens it too, as Linux does when
 * an open makes a file; once the daemon has answered ENOSYS, or before
 * minor 12, with MKNOD, as Linux falls back in `fuse_create_open`. A
 * mknod(2) of a regular file comes here as well, and the handle no open
 * takes is released with the node.
 */
int fuse_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, void **node)
{
    struct fuse_node *d = dir ? dir : mnt->root;
    int rc = fuse_permission(d->fs);

    if (rc == 0) {
        rc = fuse_conn_ready(d->fs->conn);
    }
    if (rc == 0 && !d->fs->no_create && fuse_conn_minor(d->fs->conn) >= 12) {
        rc = create_open(mnt, d, name, mode, node);
        if (rc != -ENOSYS) {
            return rc;
        }
    }
    if (rc != 0 && rc != -ENOSYS) {
        return rc;
    }
    d->fs->no_create = 1;
    return fuse_mknod(mnt, dir, name, (mode & 07777u) | FUSE_MODE_REG, 0, node);
}

int fuse_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode)
{
    struct fuse_node *d = dir ? dir : mnt->root;
    struct fuse_args args = {0};
    uint32_t in[2] = {0, 0};

    in[0] = mode & 07777u;
    args.in = in;
    args.len = sizeof(in);
    args.data = name;
    args.data_len = (uint32_t)k_strlen(name) + 1;
    return entry_call(mnt, d, FUSE_MKDIR, &args, name, NULL);
}

int fuse_symlink(struct vfs_mount *mnt, void *dir, const char *name, const char *target)
{
    struct fuse_node *d = dir ? dir : mnt->root;
    struct fuse_args args = {0};

    args.in = name;
    args.len = (uint32_t)k_strlen(name) + 1;
    args.data = target;
    args.data_len = (uint32_t)k_strlen(target) + 1;
    return entry_call(mnt, d, FUSE_SYMLINK, &args, name, NULL);
}

int fuse_link(struct vfs_mount *mnt, void *dir, const char *name, void *node)
{
    struct fuse_node *d = dir ? dir : mnt->root;
    struct fuse_node *n = node;
    struct fuse_args args = {0};

    args.in = &n->id;
    args.len = sizeof(n->id);
    args.data = name;
    args.data_len = (uint32_t)k_strlen(name) + 1;
    return entry_call(mnt, d, FUSE_LINK, &args, name, NULL);
}

int fuse_readlink(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct fuse_node *n = node;
    struct fuse_args args = {0};
    int rc = fuse_permission(mnt->priv);
    int i;

    if (rc != 0 || !cap) {
        return rc ? rc : -ENAMETOOLONG;
    }
    args.out = buf;
    args.min = 1;
    args.max = cap - 1;
    rc = fuse_call(n->fs->conn, FUSE_READLINK, n->id, &args);
    if (rc >= 0) {
        for (i = 0; i < rc; i++) {
            if (!buf[i]) {
                return -EIO;
            }
        }
        buf[rc] = '\0';
    }
    return rc;
}

/** Find a held directory by its current parent and name. */
static struct fuse_node *find_dir(struct fuse_node *dir, const char *name)
{
    struct fuse_node *n;

    for (n = dir->fs->nodes; n; n = n->next) {
        if (n->parent == dir && same_name(n->name, name)) {
            return n;
        }
    }
    return NULL;
}

/** Remove one name and detach a directory's held path on success. */
static int remove_name(struct vfs_mount *mnt, struct fuse_node *dir, const char *name, uint32_t op)
{
    struct fuse_args args = {0};
    struct fuse_node *n;
    int rc = fuse_permission(dir->fs);

    if (rc != 0) {
        return rc;
    }
    args.in = name;
    args.len = (uint32_t)k_strlen(name) + 1;
    rc = fuse_call(dir->fs->conn, op, dir->id, &args);
    if (rc == 0 && op == FUSE_RMDIR) {
        n = find_dir(dir, name);
        if (n) {
            set_parent(mnt, n, NULL, NULL);
        }
    }
    return rc;
}

int fuse_unlink(struct vfs_mount *mnt, void *dir, const char *name)
{
    return remove_name(mnt, dir ? dir : mnt->root, name, FUSE_UNLINK);
}

int fuse_rmdir(struct vfs_mount *mnt, void *dir, const char *name)
{
    return remove_name(mnt, dir ? dir : mnt->root, name, FUSE_RMDIR);
}

/** Update held directory paths after the daemon has committed a rename. */
static void rename_paths(struct vfs_mount *mnt, struct fuse_node *old, const char *from,
                         struct fuse_node *newdir, const char *to, uint32_t flags)
{
    struct fuse_node *moved = find_dir(old, from);
    struct fuse_node *over = find_dir(newdir, to);

    if (moved == over) {
        return;
    }
    if (over) {
        set_parent(mnt, over, NULL, NULL);
    }
    if (moved) {
        set_parent(mnt, moved, newdir, to);
    }
    if (over && (flags & VFS_RENAME_EXCHANGE)) {
        set_parent(mnt, over, old, from);
    }
}

int fuse_rename_flags(struct vfs_mount *mnt, void *old, const char *from, void *newdir,
                      const char *to, uint32_t flags)
{
    struct fuse_node *d = old ? old : mnt->root;
    struct fuse_node *target = newdir ? newdir : mnt->root;
    char names[2 * (VFS_NAME_MAX + 1)];
    struct fuse_args args = {0};
    struct {
        uint64_t dir;
        uint32_t flags, padding;
    } in;
    uint32_t first = (uint32_t)k_strlen(from) + 1;
    uint32_t second = (uint32_t)k_strlen(to) + 1;
    int rc = fuse_permission(d->fs);

    if (rc != 0) {
        return rc;
    }
    rc = fuse_conn_ready(d->fs->conn);
    if (rc != 0 || (flags && fuse_conn_minor(d->fs->conn) < 23)) {
        return rc ? rc : -EINVAL;
    }
    in.dir = target->id;
    in.flags = flags;
    in.padding = 0;
    k_memcpy(names, from, first);
    k_memcpy(names + first, to, second);
    args.in = &in;
    args.len = flags ? sizeof(in) : sizeof(in.dir);
    args.data = names;
    args.data_len = first + second;
    rc = fuse_call(d->fs->conn, flags ? FUSE_RENAME2 : FUSE_RENAME, d->id, &args);
    if (rc == 0) {
        rename_paths(mnt, d, from, target, to, flags);
    }
    return rc;
}

int fuse_rename(struct vfs_mount *mnt, void *old, const char *from, void *newdir, const char *to)
{
    return fuse_rename_flags(mnt, old, from, newdir, to, 0);
}
