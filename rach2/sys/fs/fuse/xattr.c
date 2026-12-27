/* The extended attributes of FUSE nodes, which the daemon keeps, and the
 * POSIX ACLs among them, by which the kernel judges access when the daemon
 * took FUSE_POSIX_ACL. */

#include "fusefs.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../proc/ns.h"
#include "../permission.h"
#include "../posixacl.h"

#define FUSE_XATTR_SIZE_MAX 65536u /* Linux's XATTR_SIZE_MAX */
#define FUSE_ACL_VERSION    2u     /* Linux's POSIX_ACL_XATTR_VERSION */
#define FUSE_ACL_ROOM       4096u  /* an ACL read for a check, a page */

/* One entry of an ACL in the xattr form, little-endian as x86 is. */
struct fuse_acl_entry {
    uint16_t tag, perm;
    uint32_t id;
};

/** Whether the daemon took FUSE_POSIX_ACL. */
static int acls_taken(const struct fuse_fs *fs)
{
    return (fuse_conn_flags(fs->conn, 0) & FUSE_POSIX_ACL) != 0;
}

/**
 * Ask GETXATTR for `name`, or LISTXATTR for NULL, of `n` into `value` of
 * `size` bytes: the bytes, the size the value needs when `size` is 0, or a
 * negative errno, the daemon's or EOPNOTSUPP once it has answered ENOSYS,
 * as Linux's `fuse_getxattr` and `fuse_listxattr`.
 */
static int xattr_read(struct fuse_node *n, const char *name, void *value, uint32_t size)
{
    struct fuse_fs *fs = n->fs;
    int *none = name ? &fs->no_getxattr : &fs->no_listxattr;
    struct fuse_getxattr_in in;
    struct fuse_getxattr_out out;
    struct fuse_args args = {0};
    int rc;

    if (*none) {
        return -EOPNOTSUPP;
    }
    k_memset(&in, 0, sizeof(in));
    in.size = size;
    args.in = &in;
    args.len = sizeof(in);
    if (name) {
        args.data = name;
        args.data_len = (uint32_t)k_strlen(name) + 1u;
    }
    if (size) {
        args.out = value;
        args.max = size;
    } else {
        args.out = &out;
        args.min = sizeof(out);
        args.max = sizeof(out);
    }
    rc = fuse_call(fs->conn, name ? FUSE_GETXATTR : FUSE_LISTXATTR, n->id, &args);
    if (rc == -ENOSYS) {
        *none = 1;
        return -EOPNOTSUPP;
    }
    if (rc < 0 || size) {
        return rc;
    }
    return out.size < FUSE_XATTR_SIZE_MAX ? (int)out.size : (int)FUSE_XATTR_SIZE_MAX;
}

/** Whether the `len` bytes of a list of names are each a name ending in a
 * NUL, as Linux's `fuse_verify_xattr_list` asks. */
static int list_whole(const char *list, uint32_t len)
{
    uint32_t i, start = 0;

    for (i = 0; i < len; i++) {
        if (list[i] == '\0') {
            if (i == start) {
                return 0;
            }
            start = i + 1u;
        }
    }
    return start == len;
}

/**
 * Set `name` of `n` to the `size` bytes of `value` with SETXATTR, `flags`
 * Linux's CREATE and REPLACE, or remove it with REMOVEXATTR when `value` is
 * NULL. A change expires the node's attributes, since its change time
 * moved. 0, or a negative errno, EOPNOTSUPP once the daemon has answered
 * ENOSYS.
 */
static int xattr_write(struct fuse_node *n, const char *name, const void *value, uint32_t size,
                       int flags)
{
    struct fuse_fs *fs = n->fs;
    int *none = value ? &fs->no_setxattr : &fs->no_removexattr;
    uint32_t len = (uint32_t)k_strlen(name) + 1u;
    struct fuse_setxattr_in in;
    struct fuse_args args = {0};
    char *body = NULL;
    int rc;

    if (*none) {
        return -EOPNOTSUPP;
    }
    if (value) {
        body = kmalloc(len + size);
        if (!body) {
            return -ENOMEM;
        }
        k_memcpy(body, name, len);
        k_memcpy(body + len, value, size);
        in.size = size;
        in.flags = (uint32_t)flags;
        args.in = &in;
        args.len = sizeof(in);
        args.data = body;
        args.data_len = len + size;
    } else {
        args.in = name;
        args.len = len;
    }
    rc = fuse_call(fs->conn, value ? FUSE_SETXATTR : FUSE_REMOVEXATTR, n->id, &args);
    fuse_attr_changed(n); /* after it, for a GETATTR the daemon took before */
    kfree(body);
    if (rc == -ENOSYS) {
        *none = 1;
        return -EOPNOTSUPP;
    }
    return rc < 0 ? rc : 0;
}

/**
 * Decode the ACL `v` of `size` bytes, in the xattr form with the ids of
 * the daemon's user namespace, into `a` with the kernel's ids, as Linux's
 * `posix_acl_from_xattr` reads it with the connection's namespace: 0, with
 * `a` empty for a header alone, -EIO for a value the daemon broke, an id
 * the namespace does not map among them, or -ENOMEM.
 */
static int acl_decode(struct fuse_fs *fs, const char *v, uint32_t size, struct posix_acl *a)
{
    const struct userns *ns = fuse_conn_userns(fs->conn);
    struct fuse_acl_entry e;
    uint32_t version, i;
    int64_t id;

    a->count = 0;
    a->e = NULL;
    if (size < 4u || (size - 4u) % sizeof(e)) {
        return -EIO;
    }
    k_memcpy(&version, v, sizeof(version));
    if (version != FUSE_ACL_VERSION) {
        return -EIO;
    }
    if (size == 4u) {
        return 0;
    }
    if (posix_acl_alloc(a, (size - 4u) / sizeof(e)) != 0) {
        return -ENOMEM;
    }
    for (i = 0; i < a->count; i++) {
        k_memcpy(&e, v + 4u + i * sizeof(e), sizeof(e));
        a->e[i].tag = e.tag;
        a->e[i].perm = e.perm;
        a->e[i].id = ACL_UNDEFINED_ID;
        if (e.tag == ACL_USER || e.tag == ACL_GROUP) {
            id = e.tag == ACL_USER ? ns_uid_to_kernel(ns, e.id) : ns_gid_to_kernel(ns, e.id);
            if (id < 0) {
                posix_acl_free(a);
                return -EIO;
            }
            a->e[i].id = (uint32_t)id;
        }
    }
    return 0;
}

/** Encode `a`, with the kernel's ids, into a new buffer in the xattr form
 * with the ids of the daemon's user namespace, `*size` bytes long, as
 * Linux's `posix_acl_to_xattr` writes it for the connection: the buffer,
 * which the caller frees, or NULL without memory. */
static char *acl_encode(struct fuse_fs *fs, const struct posix_acl *a, uint32_t *size)
{
    const struct userns *ns = fuse_conn_userns(fs->conn);
    uint32_t version = FUSE_ACL_VERSION, i;
    struct fuse_acl_entry e;
    char *v;

    *size = 4u + a->count * (uint32_t)sizeof(e);
    v = kmalloc(*size);
    if (!v) {
        return NULL;
    }
    k_memcpy(v, &version, sizeof(version));
    for (i = 0; i < a->count; i++) {
        e.tag = (uint16_t)a->e[i].tag;
        e.perm = (uint16_t)a->e[i].perm;
        e.id = a->e[i].tag == ACL_USER    ? ns_uid_from_kernel(ns, a->e[i].id)
               : a->e[i].tag == ACL_GROUP ? ns_gid_from_kernel(ns, a->e[i].id)
                                          : ACL_UNDEFINED_ID;
        k_memcpy(v + 4u + i * sizeof(e), &e, sizeof(e));
    }
    return v;
}

/**
 * Read the ACL `name` of `n` from the daemon into `a`, with the kernel's
 * ids: 0 with `a` empty when the node has none, or a negative errno.
 */
static int acl_read(struct fuse_node *n, const char *name, struct posix_acl *a)
{
    char *v = kmalloc(FUSE_ACL_ROOM);
    int rc;

    a->count = 0;
    a->e = NULL;
    if (!v) {
        return -ENOMEM;
    }
    rc = xattr_read(n, name, v, FUSE_ACL_ROOM);
    if (rc >= 0) {
        rc = acl_decode(n->fs, v, (uint32_t)rc, a);
    } else if (rc == -ENODATA) {
        rc = 0;
    }
    kfree(v);
    return rc;
}

/**
 * The ACL attribute call `arg` of `n`, for the ACL `index`, as Linux's
 * `fuse_get_acl` and `fuse_set_acl`: EOPNOTSUPP unless the daemon took
 * FUSE_POSIX_ACL, and on a link. A read gives the caller the ids of its
 * own namespace and a change gives the daemon those of the connection's;
 * a change is checked as any file system's (`posix_acl_take`), and the
 * daemon fits the mode to it.
 */
static int acl_xattr(struct fuse_node *n, int index, struct vfs_xattr *arg)
{
    struct posix_acl a;
    uint32_t size;
    char *v;
    int rc;

    if (!acls_taken(n->fs) || n->type == FUSE_MODE_LINK) {
        return -EOPNOTSUPP;
    }
    if (arg->op == VFS_XATTR_GET) {
        rc = acl_read(n, arg->name, &a);
        if (rc == 0) {
            rc = a.count ? posix_acl_to_xattr(&a, arg->value, arg->size) : -ENODATA;
        }
        posix_acl_free(&a);
        return rc;
    }
    rc = fuse_attr_update(n);
    if (rc == 0) {
        rc = posix_acl_take(arg, index, 1, n->attr.mode, n->attr.uid, &a);
    }
    if (rc != 0) {
        return rc > 0 ? 0 : rc;
    }
    if (!a.count) {
        return xattr_write(n, arg->name, NULL, 0, 0);
    }
    v = acl_encode(n->fs, &a, &size);
    posix_acl_free(&a);
    if (!v) {
        return -ENOMEM;
    }
    rc = xattr_write(n, arg->name, v, size, arg->flags);
    kfree(v);
    return rc;
}

int fuse_xattr(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg)
{
    struct fuse_node *n = node ? node : mnt->root;
    int index = posix_acl_index(arg->name);
    int rc = fuse_node_permission(n);

    if (rc != 0) {
        return rc;
    }
    if (index) {
        return acl_xattr(n, index, arg);
    }
    switch (arg->op) {
    case VFS_XATTR_GET:
        return xattr_read(n, arg->name, arg->value, arg->size);
    case VFS_XATTR_LIST:
        rc = xattr_read(n, NULL, arg->value, arg->size);
        return rc > 0 && arg->size && !list_whole(arg->value, (uint32_t)rc) ? -EIO : rc;
    case VFS_XATTR_SET:
        return xattr_write(n, arg->name, arg->value ? arg->value : "", arg->size, arg->flags);
    case VFS_XATTR_REMOVE:
        return xattr_write(n, arg->name, NULL, 0, 0);
    default:
        return -EINVAL;
    }
}

int fuse_check_acl(struct vfs_mount *mnt, void *node, int want, int use_real)
{
    struct fuse_node *n = node ? node : mnt->root;
    struct posix_acl a;
    int rc;

    if (!acls_taken(n->fs) || n->type == FUSE_MODE_LINK) {
        return -EAGAIN;
    }
    if (want & VFS_MAY_NOT_BLOCK) {
        return -ECHILD;
    }
    if (n->stale) {
        return -EIO;
    }
    rc = acl_read(n, POSIX_ACL_ACCESS_NAME, &a);
    if (rc == -EOPNOTSUPP) {
        return -EAGAIN;
    }
    if (rc == 0) {
        rc = a.count ? posix_acl_permission(n->attr.uid, n->attr.gid, &a, (uint32_t)want, use_real)
                     : -EAGAIN;
    }
    posix_acl_free(&a);
    return rc;
}

int fuse_may_access(struct vfs_mount *mnt, void *node, int want, int use_real)
{
    struct vfs_stat st;
    uint32_t uid;
    int rc = fuse_getattr(mnt, node, &st);

    if (rc != 0) {
        return rc;
    }
    if ((want & 1) && (st.mode & FUSE_MODE_TYPE) == FUSE_MODE_REG && !(st.mode & 0111u)) {
        return -EACCES;
    }
    uid = use_real ? current_proc->cred->ruid : current_fsuid();
    if (uid != st.uid && (st.mode & 0070u)) {
        rc = fuse_check_acl(mnt, node, want, use_real);
        if (rc == -EACCES) {
            return inode_dac_override(st.uid, st.gid, st.mode, (uint32_t)want, use_real) ? 0
                                                                                         : -EACCES;
        }
        if (rc != -EAGAIN) {
            return rc;
        }
    }
    return inode_may_access(st.uid, st.gid, st.mode, (uint32_t)want, use_real) ? 0 : -EACCES;
}
