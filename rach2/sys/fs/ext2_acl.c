/*
 * ext2_acl.c: POSIX ACLs on ext2, as Linux's fs/ext2/acl.c keeps them over
 * the rules of fs/posix_acl.c (posixacl.c): their on-disk form, their place in
 * the attribute block, and the mode they change.
 */

#include "ext2_internal.h"
#include "permission.h"

/* The version of the on-disk form's header. */
#define ACL_DISK_VERSION 1u

/** The entries of an on-disk value of `size` bytes, as Linux's
 * `ext2_acl_count` reckons them, four short ones before the long ones, or
 * -1 for a size no such layout has. */
static int acl_disk_count(uint32_t size)
{
    size -= 4;
    if (size < 4 * 4)
        return size % 4 ? -1 : (int)(size / 4);
    return (size - 4 * 4) % 8 ? -1 : (int)((size - 4 * 4) / 8 + 4);
}

/**
 * Decode the on-disk value `v` of `size` bytes into `a`, as Linux's
 * `ext2_acl_from_disk`: a version-1 header, then four-byte entries for the
 * owner, the owning group, the mask and the others and eight-byte ones,
 * with an id, for the named users and groups, as many as `acl_disk_count`
 * gives, ending at the value's end. A value of a header alone is no ACL,
 * with `a` empty. 0, -EINVAL for a malformed value, or -ENOMEM.
 */
static int acl_from_disk(const uint8_t *v, uint32_t size, struct posix_acl *a)
{
    uint32_t i, p = 4;
    int count, rc;

    a->count = 0;
    a->e = NULL;
    if (size < 4 || ext2_le32(v) != ACL_DISK_VERSION)
        return -EINVAL;
    count = acl_disk_count(size);
    if (count <= 0)
        return count ? -EINVAL : 0;
    rc = posix_acl_alloc(a, (uint32_t)count);
    if (rc)
        return rc;
    for (i = 0; i < a->count; i++) {
        struct posix_acl_entry *e = &a->e[i];

        if (size - p < 4)
            break;
        e->tag = ext2_le16(v + p);
        e->perm = ext2_le16(v + p + 2);
        e->id = ACL_UNDEFINED_ID;
        p += 4;
        if (posix_acl_short(e->tag))
            continue;
        if ((e->tag != ACL_USER && e->tag != ACL_GROUP) || size - p < 4)
            break;
        e->id = ext2_le32(v + p);
        p += 4;
    }
    if (i != a->count || p != size) {
        posix_acl_free(a);
        return -EINVAL;
    }
    return 0;
}

/** The bytes the on-disk form of `a` takes. */
static uint32_t acl_disk_size(const struct posix_acl *a)
{
    uint32_t i, size = 4;

    for (i = 0; i < a->count; i++)
        size += posix_acl_short(a->e[i].tag) ? 4 : 8;
    return size;
}

/** Encode `a`, of valid tags, in the on-disk form into `out`, which holds
 * `acl_disk_size` bytes. */
static void acl_to_disk(const struct posix_acl *a, uint8_t *out)
{
    uint32_t i, p = 4;

    LE32_PUT(out, ACL_DISK_VERSION);
    for (i = 0; i < a->count; i++) {
        LE16_PUT(out + p, a->e[i].tag);
        LE16_PUT(out + p + 2, a->e[i].perm);
        if (posix_acl_short(a->e[i].tag)) {
            p += 4;
            continue;
        }
        LE32_PUT(out + p + 4, a->e[i].id);
        p += 8;
    }
}

/** Read the ACL of name index `index` of node `n` into `a`, empty for none,
 * as Linux's `ext2_get_acl`. 0, or the error of reading or decoding it. */
static int acl_get(struct ext2_mount *em, struct ext2_node *n, int index, struct posix_acl *a)
{
    uint8_t *v = kmalloc(em->block_size);
    int rc;

    a->count = 0;
    a->e = NULL;
    if (!v)
        return -ENOMEM;
    rc = ext2_attr_get(em, n, index, "", v, em->block_size);
    if (rc > 0)
        rc = acl_from_disk(v, (uint32_t)rc, a);
    else if (rc == -ENODATA)
        rc = 0;
    kfree(v);
    return rc;
}

/**
 * Store `a` as the ACL of name index `index` of node `n`, or remove that
 * ACL for an empty `a`, which succeeds where there is none, as Linux's
 * `__ext2_set_acl`. The caller holds `n`'s lock and is admitted. 0,
 * -ERANGE for an ACL larger than a block, or the error of the store.
 */
static int acl_set(struct vfs_mount *mnt, struct ext2_node *n, int index, const struct posix_acl *a)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct vfs_xattr arg;
    uint8_t *v = NULL;
    int rc;

    k_memset(&arg, 0, sizeof(arg));
    arg.name = "";
    arg.op = a->count ? VFS_XATTR_SET : VFS_XATTR_REMOVE;
    if (a->count) {
        arg.size = acl_disk_size(a);
        if (arg.size > em->block_size)
            return -ERANGE;
        v = kmalloc(arg.size);
        if (!v)
            return -ENOMEM;
        acl_to_disk(a, v);
        arg.value = v;
    }
    rc = ext2_attr_set(mnt, n, index, &arg);
    kfree(v);
    return rc == -ENODATA && !a->count ? 0 : rc;
}

/**
 * Store `a` as the access ACL of node `n` and its permission bits in the
 * mode, as Linux's `ext2_set_acl` with `posix_acl_update_mode`: an ACL the
 * mode says all of is removed instead, and the set-group-ID bit is cleared
 * for a caller outside the file's group without CAP_FSETID over it. The
 * caller holds `n`'s lock and is admitted. 0 or -errno.
 */
static int acl_set_access(struct vfs_mount *mnt, struct ext2_node *n, struct posix_acl *a)
{
    uint32_t mode = n->mode;
    int rc = posix_acl_update_mode(a, n->uid, n->gid, &mode);

    if (rc)
        return rc;
    rc = acl_set(mnt, n, POSIX_ACL_ACCESS, a);
    if (rc)
        return rc;
    EXT2_NODE_SET(n, mode, mode);
    ext2_stamp(n, T_CTIME);
    return ext2_inode_store(ext2_em_of(mnt), n);
}

/** The write of an ACL by setxattr or removexattr: what `posix_acl_take`
 * decides, then the store. */
static int acl_xattr_set(struct vfs_mount *mnt, struct ext2_node *n, int index,
                         const struct vfs_xattr *arg)
{
    struct posix_acl a;
    int rc = posix_acl_take(arg, index, mnt->sb_posixacl, n->mode, n->uid, &a);

    if (rc)
        return rc == 1 ? 0 : rc;
    rc = index == POSIX_ACL_ACCESS && a.count ? acl_set_access(mnt, n, &a)
                                              : acl_set(mnt, n, index, &a);
    posix_acl_free(&a);
    return rc;
}

int ext2_acl_xattr(struct vfs_mount *mnt, struct ext2_node *n, int index, struct vfs_xattr *arg)
{
    struct posix_acl a;
    int rc;

    if (arg->op >= VFS_XATTR_SET)
        return acl_xattr_set(mnt, n, index, arg);
    if (!mnt->sb_posixacl || (n->mode & S_IFMT_) == S_IFLNK_)
        return -EOPNOTSUPP;
    rc = acl_get(ext2_em_of(mnt), n, index, &a);
    if (!rc)
        rc = a.count ? posix_acl_to_xattr(&a, arg->value, arg->size) : -ENODATA;
    posix_acl_free(&a);
    return rc;
}

int ext2_check_acl(struct vfs_mount *mnt, void *node, int want, int use_real)
{
    struct ext2_node *n = node;
    struct posix_acl a;
    int rc;

    if (!n->file_acl || n->acl_absent)
        return -EAGAIN;
    if (want & VFS_MAY_NOT_BLOCK)
        return -ECHILD;
    rc = acl_get(ext2_em_of(mnt), n, POSIX_ACL_ACCESS, &a);
    if (!rc)
        rc = a.count ? posix_acl_permission(n->uid, n->gid, &a, (uint32_t)want, use_real) : -EAGAIN;
    posix_acl_free(&a);
    return rc;
}

int ext2_acl_inherit(struct ext2_mount *em, struct ext2_node *dir, uint32_t *mode,
                     struct posix_acl_new *out)
{
    int rc;

    k_memset(out, 0, sizeof(*out));
    if (!em->mnt->sb_posixacl || (*mode & S_IFMT_) == S_IFLNK_)
        return 0;
    rc = acl_get(em, dir, POSIX_ACL_DEFAULT, &out->dflt);
    return rc ? rc : posix_acl_inherit(out, mode);
}

int ext2_acl_init(struct vfs_mount *mnt, struct ext2_node *n, struct posix_acl_new *acls)
{
    int rc = 0;

    if (acls->dflt.count)
        rc = acl_set(mnt, n, POSIX_ACL_DEFAULT, &acls->dflt);
    if (!rc && acls->access.count)
        rc = acl_set(mnt, n, POSIX_ACL_ACCESS, &acls->access);
    posix_acl_new_free(acls);
    return rc;
}

int ext2_acl_chmod(struct vfs_mount *mnt, struct ext2_node *n)
{
    struct posix_acl a;
    int rc;

    if (!mnt->sb_posixacl || (n->mode & S_IFMT_) == S_IFLNK_)
        return 0;
    rc = acl_get(ext2_em_of(mnt), n, POSIX_ACL_ACCESS, &a);
    if (!rc && a.count)
        rc = posix_acl_chmod_masq(&a, n->mode);
    if (!rc && a.count)
        rc = acl_set_access(mnt, n, &a);
    posix_acl_free(&a);
    return rc;
}
