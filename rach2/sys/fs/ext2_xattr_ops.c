/*
 * ext2_xattr_ops.c: the extended attributes of an ext2 inode: the read, the
 * change and the list of its attribute block.
 */

#include "ext2_internal.h"

/** Read a node's external attribute block into a private checked copy, as
 * a block of kind READ_ATTR: one out of range is refused and reported, and a
 * failed read returned unreported, as Linux's `ext2_xattr_get` returns it.
 * A malformed block is logged, reported to the mount's policy
 * (`ext2_mark_error`) and -EIO, as Linux's `ext2_xattr_get` reports a bad
 * block (fs/ext2/xattr.c:229). The caller holds the node's `xattr_lock`; NULL
 * in `*out` means no block. Returns 0 or -errno. */
static int attr_read(struct ext2_mount *em, struct ext2_node *n, uint8_t **out)
{
    int rc;

    *out = NULL;
    if (!n->file_acl)
        return 0;
    *out = kmalloc(em->block_size);
    if (!*out)
        return -ENOMEM;
    rc = ext2_read_bytes(em, READ_ATTR, n->ino, (uint64_t)n->file_acl * em->block_size, *out,
                         em->block_size);
    if (!rc) {
        rc = ext2_xattr_check(*out, em->block_size);
        if (rc != 0) {
            klog(KLOG_WARN, "ext2", "inode %d: attribute block %d is malformed", (int)n->ino,
                 (int)n->file_acl);
            ext2_mark_error(em);
        }
    }
    return rc;
}

/** Enable external attributes, promoting a revision-zero superblock first.
 * The revision is read before `em->super` is taken, since a failed read is
 * reported and the report takes that lock: two calls that both find
 * revision zero write the same bytes. `em->super` serialises the feature
 * write; a stop after promotion still has a valid dynamic revision with no
 * attribute inode yet. */
static int attr_feature(struct ext2_mount *em)
{
    uint8_t raw[16], feature[4];
    int rc;

    rc = ext2_read_bytes(em, READ_SUPER, 0, 1024 + 76, raw, sizeof(raw));
    ext2_super_lock(em);
    if (!rc && ext2_le32(raw) == 0) {
        LE32_PUT(raw, 1);
        LE32_PUT(raw + 8, em->first_ino);
        LE16_PUT(raw + 12, em->inode_size);
        rc = ext2_write_bytes(em, 1024 + 76, raw, sizeof(raw),
                              WRITE_DURABLE | WRITE_KIND(READ_SUPER));
    }
    if (!rc && !(em->compat & 8u)) {
        /* EXT2_FEATURE_COMPAT_EXT_ATTR precedes i_file_acl. */
        LE32_PUT(feature, ext2_feature_add(em, &em->compat, 8u));
        rc = ext2_write_bytes(em, 1024 + 92, feature, 4, WRITE_DURABLE | WRITE_KIND(READ_SUPER));
    }
    ext2_super_unlock(em);
    return rc;
}

/** Store a private block in place, which needs no free block even on a
 * full disk. The node lock excludes its only inode's other callers. */
static int attr_inplace(struct vfs_mount *mnt, struct ext2_node *n, const uint8_t *raw)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    int rc = ext2_em_write_out(mnt);

    if (!rc)
        rc = attr_feature(em);
    if (!rc)
        rc = ext2_write_owned(em, n->ino, (uint64_t)n->file_acl * em->block_size, raw,
                              em->block_size, WRITE_DURABLE | WRITE_KIND(READ_ATTR));
    if (!rc) {
        ext2_stamp(n, T_CTIME);
        rc = ext2_inode_write(em, n, 0, WRITE_DURABLE);
    }
    return rc;
}

/**
 * Replace an inode's attribute block without changing a shared block. The
 * node is locked. Allocation and contents reach disk before the inode; the
 * old block's reference goes only after the inode is durable, on every
 * mount. A failure before the inode names the new block frees it again
 * (`ext2_block_unwind`); a failed store of the inode puts the old block and
 * `i_blocks` back in memory, where Linux's `ext2_xattr_set2` keeps the old
 * block's reference but names the new block (fs/ext2/xattr.c:781-790), and
 * frees the new one, which the store did not write: its read of the table
 * block failed before any write, and a write that reached the device's cache
 * and failed there leaves a failed mount, which writes nothing more and
 * frees nothing. Returns 0 or -errno.
 */
static int attr_replace(struct vfs_mount *mnt, struct ext2_node *n, const uint8_t *raw,
                        int nonempty, int exclusive)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    uint32_t old = n->file_acl, fresh = 0, blocks = n->blocks;
    int rc;

    if (!old && nonempty && n->blocks > 0xFFFFFFFFu - em->block_size / 512)
        return -EFBIG;
    rc = ext2_assert_writable(mnt, em);
    if (!rc)
        rc = ext2_writeback_drain(em);
    if (!rc && nonempty && exclusive)
        return attr_inplace(mnt, n, raw);
    if (!rc && nonempty)
        rc = ext2_alloc_block(em, old, &fresh);
    if (!rc)
        rc = ext2_em_write_out(mnt);
    if (!rc && nonempty)
        rc = ext2_write_owned(em, n->ino, (uint64_t)fresh * em->block_size, raw, em->block_size,
                              WRITE_DURABLE | WRITE_KIND(READ_ATTR));
    if (!rc && nonempty)
        rc = attr_feature(em);
    if (rc) {
        if (fresh)
            ext2_block_unwind(em, fresh);
        return rc;
    }
    EXT2_NODE_SET(n, file_acl, fresh);
    ext2_node_blocks_add(n, fresh != 0 ? em->block_size / 512 : 0);
    ext2_node_blocks_sub(n, old != 0 ? em->block_size / 512 : 0);
    ext2_stamp(n, T_CTIME);
    rc = ext2_inode_write(em, n, 0, WRITE_DURABLE);
    if (rc) {
        EXT2_NODE_SET(n, file_acl, old);
        EXT2_NODE_SET(n, blocks, blocks);
        if (fresh)
            ext2_block_unwind(em, fresh);
        return rc;
    }
    if (old) {
        uint32_t g = (old - em->first_data) / em->bpg;
        ext2_group_fetch(em, old);
        ext2_block_fetch(em, (uint64_t)old * em->block_size);
        rc = ext2_attr_release(em, n->ino, old);
        ext2_node_share(em, n, ext2_le32(em->gd + g * 32));
        ext2_node_share(em, n, em->first_data + 1 + (g * 32) / em->block_size);
    }
    if (!rc)
        rc = ext2_em_write_out(mnt);
    return rc;
}

int ext2_attr_get(struct ext2_mount *em, struct ext2_node *n, int index, const char *name,
                  void *value, uint32_t size)
{
    uint8_t *raw = NULL;
    int rc;

    sleep_lock_take(&n->xattr_lock);
    rc = n->fenced ? -EIO : attr_read(em, n, &raw);
    if (!rc)
        rc = ext2_xattr_read(raw, em->block_size, index, name, value, size);
    if (rc == -ENODATA && index == EXT2_XATTR_ACL_ACCESS)
        n->acl_absent = 1;
    sleep_lock_give(&n->xattr_lock);
    kfree(raw);
    return rc;
}

int ext2_attr_set(struct vfs_mount *mnt, struct ext2_node *n, int index,
                  const struct vfs_xattr *arg)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    uint8_t *raw = NULL, *out = NULL;
    int rc;

    sleep_lock_take(&n->xattr_lock);
    rc = n->fenced ? -EIO : attr_read(em, n, &raw);
    if (!rc) {
        out = kmalloc(em->block_size);
        rc = out ? ext2_xattr_edit(raw, out, em->block_size, index, arg) : -ENOMEM;
    }
    if (rc >= 0)
        rc = attr_replace(mnt, n, out, rc, raw && ext2_le32(raw + 4) == 1);
    n->acl_absent = 0;
    sleep_lock_give(&n->xattr_lock);
    kfree(raw);
    kfree(out);
    return rc;
}

/** The user attributes' names of node `n`, and with `acl` the names of its
 * POSIX ACLs, into `value` of `size` bytes (`ext2_xattr_list`). */
static int attr_list(struct ext2_mount *em, struct ext2_node *n, int flags, void *value,
                     uint32_t size)
{
    uint8_t *raw = NULL;
    int rc;

    sleep_lock_take(&n->xattr_lock);
    rc = n->fenced ? -EIO : attr_read(em, n, &raw);
    if (!rc)
        rc = ext2_xattr_list(raw, em->block_size, flags, value, size);
    sleep_lock_give(&n->xattr_lock);
    kfree(raw);
    return rc;
}

/**
 * The index under which an attribute block keeps the full name `*name`,
 * which moves past its namespace prefix. 0 for an unsupported name.
 */
static int attr_index(const char **name)
{
    static const struct {
        const char *prefix;
        int index;
    } spaces[] = {{"user.", EXT2_XATTR_USER},
                  {"trusted.", EXT2_XATTR_TRUSTED},
                  {"security.", EXT2_XATTR_SECURITY}};
    uint32_t i, at;

    for (i = 0; i < sizeof(spaces) / sizeof(spaces[0]); i++) {
        for (at = 0; spaces[i].prefix[at] && (*name)[at] == spaces[i].prefix[at]; at++) {
        }
        if (!spaces[i].prefix[at]) {
            *name += at;
            return spaces[i].index;
        }
    }
    return 0;
}

/** The GET or LIST `arg` of the attributes of node `n`, of the name index
 * `index` and the name `name` without its prefix. */
static int attr_answer(struct vfs_mount *mnt, struct ext2_node *n, int index, const char *name,
                       struct vfs_xattr *arg)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    int flags = mnt->sb_posixacl ? EXT2_XATTR_LIST_ACL : 0;

    if (arg->op == VFS_XATTR_GET)
        return ext2_attr_get(em, n, index, name, arg->value, arg->size);
    if (current_proc && proc_privileged(current_proc))
        flags |= EXT2_XATTR_LIST_TRUSTED;
    return attr_list(em, n, flags, arg->value, arg->size);
}

/** The extended attribute operation. Kernel buffers only. Regular files and
 * directories take user., security. and trusted. attributes. POSIX ACLs,
 * system.posix_acl_access and system.posix_acl_default, of every type but a
 * symbolic link where the mount keeps them (`ext2_acl_xattr`). Other names
 * return -EOPNOTSUPP. A change takes the node's lock, which its caller may
 * hold, and is admitted for shutdown; a read takes the attributes' lock alone
 * (`xattr_lock`), as Linux's `ext2_xattr_get` and `ext2_xattr_list` take
 * `xattr_sem`, so that it does not wait for a write or an fsync of the file.
 * A fenced node (`n->fenced`) is -EIO, before its attribute block is read or
 * written in place (`attr_inplace`) ahead of the store that would refuse it. */
int ext2_xattr(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg)
{
    const char *name = arg->name;
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = node;
    uint32_t type = n->mode & S_IFMT_;
    int change = arg->op >= VFS_XATTR_SET;
    int acl = arg->op != VFS_XATTR_LIST ? posix_acl_index(name) : 0;
    struct vfs_xattr edit = *arg;
    int index = 0, rc;

    if (!acl && arg->op != VFS_XATTR_LIST) {
        index = name ? attr_index(&name) : 0;
        if (!index)
            return -EOPNOTSUPP;
        if (!*name)
            return -EINVAL;
        if (type != S_IFREG_ && type != S_IFDIR_)
            return change ? -EPERM : -ENODATA;
    }
    if (!change)
        return acl ? ext2_acl_xattr(mnt, n, acl, arg) : attr_answer(mnt, n, index, name, arg);
    edit.name = name;
    ext2_em_enter_node(em, n);
    if (acl)
        rc = n->fenced ? -EIO : ext2_acl_xattr(mnt, n, acl, arg);
    else
        rc = ext2_attr_set(mnt, n, index, &edit);
    ext2_em_finish_node(em, n);
    return rc;
}
