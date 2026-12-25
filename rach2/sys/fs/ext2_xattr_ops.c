/*
 * ext2_xattr_ops.c: the extended attributes of an inode of ext2, ext3 or ext4,
 * behind its fields and in its attribute block: their read, change and list.
 */

#include "ext2_internal.h"

/* The most bytes an inode's slot has behind its first 128. */
#define INSIDE_MAX (EXT2_SLOT - EXT2_GOOD_OLD)

/* The two places of a node's attributes as they are read, under its
 * `xattr_lock`: the bytes behind its fields, and a private copy of its block,
 * NULL in `raw` while there is none, for the reader to free. */
struct attr_places {
    struct ext2_xattrs in, block;
    uint8_t slot[INSIDE_MAX];
    uint8_t *raw;
};

/** The bytes of a slot behind the fields of `n`, 0 when they are too few for
 * attributes or the inode does not say where its fields end, as one of 128
 * bytes does not. */
static uint32_t inside_room(const struct ext2_mount *em, const struct ext2_node *n)
{
    uint32_t used = EXT2_GOOD_OLD + n->extra_isize;

    return n->extra_isize != 0 && used + EXT2_XATTR_INSIDE_MIN <= em->inode_size
               ? em->inode_size - used
               : 0;
}

int ext2_attrs_inside(const struct ext2_mount *em, const struct ext2_node *n, const uint8_t *slot)
{
    uint32_t room = inside_room(em, n);

    return room != 0 && ext2_xattr_inside(slot + em->inode_size - room, room);
}

/** Begin to read the attributes of `n` into `p`: the bytes inside its inode,
 * when it has attributes there or, for a change, whenever there is room. 0;
 * -EIO for a fenced node, before anything is read through its number; or the
 * read's -errno. */
static int inside_read(struct ext2_mount *em, const struct ext2_node *n, int change,
                       struct attr_places *p)
{
    uint64_t at;
    int rc;

    p->in.b = NULL;
    p->in.bytes = inside_room(em, n);
    p->in.inside = 1;
    p->block.b = NULL;
    p->block.bytes = em->block_size;
    p->block.inside = 0;
    p->raw = NULL;
    if (n->fenced) {
        return -EIO;
    }
    if (p->in.bytes == 0 || (!n->attrs_inside && !change)) {
        return 0;
    }
    rc = ext2_slot_at(em, READ_SLOT, n->ino, &at);
    if (rc == 0) {
        rc = ext2_read_bytes(em, READ_SLOT, n->ino, at + em->inode_size - p->in.bytes, p->slot,
                             p->in.bytes);
    }
    if (rc == 0 && n->attrs_inside) {
        p->in.b = p->slot;
    }
    return rc;
}

/** Hold the attribute block `b` of `n` for `use` into `m`, on a volume with a
 * journal or checksums (`ext2_meta_get_node`), with the damage its check found
 * reported. 0 or -errno. */
static int block_hold(struct ext2_mount *em, const struct ext2_node *n, ext2_blk_t b, int use,
                      struct ext2_meta *m)
{
    int rc = ext2_meta_get_node(em, META_ATTR, n, b, use, m);

    if (rc == -EUCLEAN) {
        ext2_mark_error(em);
        rc = -EIO;
    }
    return rc;
}

/** Read the attribute block of `n`, if it has one, into a private copy in `p`,
 * as a block of kind READ_ATTR: one out of range is refused and reported, and a
 * failed read returned unreported, as Linux's `ext2_xattr_get` returns it.
 * On a volume with checksums the block's is judged, also on a mount that only
 * reads. Without a journal and checksums the read goes by the batch, which may
 * have an image of the cache's block for a neighbour. 0 or -errno. */
static int block_read(struct ext2_mount *em, const struct ext2_node *n, struct attr_places *p)
{
    struct ext2_meta m;
    int rc;

    if (!n->file_acl) {
        return 0;
    }
    p->raw = kmalloc(em->block_size);
    if (!p->raw) {
        return -ENOMEM;
    }
    if (em->journal || em->csum.on) {
        rc = block_hold(em, n, n->file_acl, META_READ, &m);
        if (rc == 0) {
            k_memcpy(p->raw, m.data, em->block_size);
            rc = ext2_meta_put(&m, 0);
        }
    } else {
        rc = ext2_read_bytes(em, READ_ATTR, n->ino, n->file_acl * em->block_size, p->raw,
                             em->block_size);
    }
    if (rc == 0) {
        p->block.b = p->raw;
    }
    return rc;
}

/** The answer `rc` of the codec for the place `at` of `n`, with a bad layout,
 * its -EIO, logged and reported to the mount's policy (`ext2_mark_error`), as
 * Linux's `ext2_xattr_get` reports a bad block (fs/ext2/xattr.c:229). */
static int place_judged(struct ext2_mount *em, const struct ext2_node *n,
                        const struct ext2_xattrs *at, int rc)
{
    if (rc != -EIO) {
        return rc;
    }
    if (at->inside) {
        klog(KLOG_WARN, "ext2", "inode %d: the attributes inside it are malformed", (int)n->ino);
    } else {
        klog(KLOG_WARN, "ext2", "inode %d: attribute block %lu is malformed", (int)n->ino,
             (unsigned long)n->file_acl);
    }
    ext2_mark_error(em);
    return rc;
}

int ext2_attr_get(struct ext2_mount *em, struct ext2_node *n, int index, const char *name,
                  void *value, uint32_t size)
{
    struct attr_places p;
    int rc;

    sleep_lock_take(&n->xattr_lock);
    rc = inside_read(em, n, 0, &p);
    if (rc == 0) {
        rc = place_judged(em, n, &p.in, ext2_xattr_read(&p.in, index, name, value, size));
    }
    if (rc == -ENODATA) {
        rc = block_read(em, n, &p);
        if (rc == 0) {
            rc = place_judged(em, n, &p.block, ext2_xattr_read(&p.block, index, name, value, size));
        }
    }
    if (rc == -ENODATA && index == EXT2_XATTR_ACL_ACCESS) {
        n->acl_absent = 1;
    }
    sleep_lock_give(&n->xattr_lock);
    kfree(p.raw);
    return rc;
}

/** The user attributes' names of node `n`, and with `acl` the names of its
 * POSIX ACLs, into `value` of `size` bytes (`ext2_xattr_list`): those inside
 * its inode, then those of its block, as Linux's `ext4_listxattr` has them. */
static int attr_list(struct ext2_mount *em, struct ext2_node *n, int flags, void *value,
                     uint32_t size)
{
    struct attr_places p;
    int rc, used = 0;

    sleep_lock_take(&n->xattr_lock);
    rc = inside_read(em, n, 0, &p);
    if (rc == 0) {
        used = place_judged(em, n, &p.in, ext2_xattr_list(&p.in, flags, value, size));
        rc = used < 0 ? used : block_read(em, n, &p);
    }
    if (rc == 0) {
        rc = place_judged(em, n, &p.block,
                          ext2_xattr_list(&p.block, flags, (uint8_t *)value + (size ? used : 0),
                                          size ? size - (uint32_t)used : 0));
    }
    if (rc >= 0) {
        rc = size && (uint32_t)rc > size - (uint32_t)used ? -ERANGE : used + rc;
    }
    sleep_lock_give(&n->xattr_lock);
    kfree(p.raw);
    return rc;
}

/* ---- a change ---- */

/* A place that a change leaves as it is, beside the codec's 0 for one that is
 * then empty and 1 for one with entries. */
#define PLACE_KEPT (-1)

/* The change of one attribute of `n`: its places as they were, and what each is
 * to hold, a block's worth from the heap for the one outside. */
struct attr_change {
    struct ext2_mount *em;
    struct ext2_node *n;
    struct attr_places was;
    int in, block; /* PLACE_KEPT, 0 or 1 */
    uint8_t slot[INSIDE_MAX];
    uint8_t *raw;
};

/**
 * Decide what the change `arg` of the entry of index `index` makes of the two
 * places of `c`. With a journal it goes where Linux's `ext4_xattr_set_handle`
 * puts it: inside the inode when it fits there and otherwise in the block, and
 * out of the place it was in; a value that is there already changes nothing.
 * Without one a value goes to the block, whose order of writes holds, and only
 * a name that is inside alone changes there. 0; 1 for nothing to do; -EEXIST or
 * -ENODATA for a name that is or is not there, against the flags of `arg`;
 * -ENOSPC for a value neither place has room for; or -EIO for a bad layout,
 * reported.
 */
static int change_plan(struct attr_change *c, int index, const struct vfs_xattr *arg)
{
    const struct ext2_xattrs *in = &c->was.in, *block = &c->was.block;
    struct vfs_xattr a = *arg;
    int gone = arg->op == VFS_XATTR_REMOVE || !arg->value, rc = -ENOSPC;
    int inner = place_judged(c->em, c->n, in, ext2_xattr_read(in, index, a.name, 0, 0));
    int outer = place_judged(c->em, c->n, block, ext2_xattr_read(block, index, a.name, 0, 0));
    int there = inner >= 0 || outer >= 0;

    if (inner == -EIO || outer == -EIO) {
        return -EIO;
    }
    if (there ? (a.flags & 1) != 0 : gone || (a.flags & 2)) {
        return there ? -EEXIST : -ENODATA;
    }
    a.flags &= ~3;
    if (!gone) {
        if (c->em->journal && there &&
            ext2_xattr_same(inner >= 0 ? in : block, index, a.name, a.value, a.size)) {
            return 1;
        }
        if (c->em->journal || (outer < 0 && inner >= 0)) {
            rc = ext2_xattr_edit(in, c->slot, index, &a);
        }
        if (rc != -ENOSPC) {
            c->in = rc;
            inner = -ENODATA;
        } else {
            rc = ext2_xattr_edit(block, c->raw, index, &a);
            c->block = rc;
            outer = -ENODATA;
        }
        if (rc < 0) {
            return rc;
        }
    }
    a.op = VFS_XATTR_REMOVE;
    if (inner >= 0) {
        c->in = ext2_xattr_edit(in, c->slot, index, &a);
    }
    if (outer >= 0) {
        c->block = ext2_xattr_edit(block, c->raw, index, &a);
    }
    return 0;
}

/** Whether `n` alone has the attribute block that `was` holds, which may then
 * change in place: its lock keeps out the only inode that names it. */
static int block_alone(const struct attr_places *was)
{
    return was->raw && ext2_le32(was->raw + 4) == 1;
}

/** Put `bytes`, as many as there is room for, behind the fields in the slot of
 * `n`: in the caller's handle, or without a journal on the disk, with what the
 * cache has of the rest of the slot, when it returns. NULL changes nothing and
 * gets the handle the leave to change the slot, so that the store of the inode
 * in it is not refused. 0 or -errno. */
static int inside_write(struct ext2_mount *em, const struct ext2_node *n, const uint8_t *bytes)
{
    uint32_t room = inside_room(em, n);
    struct ext2_meta m;
    uint64_t at;
    int rc = ext2_slot_at(em, READ_SLOT, n->ino, &at);

    if (rc != 0) {
        return rc;
    }
    at += em->inode_size - room;
    if (!em->journal) {
        return ext2_write_bytes(em, at, bytes, room, WRITE_DURABLE | WRITE_KIND(READ_SLOT));
    }
    rc = ext2_meta_get_node(em, META_INODE, n, (at - 1) >> em->block_shift, META_CHANGE, &m);
    if (rc == 0 && bytes) {
        k_memcpy(m.data + ((uint32_t)at & (em->block_size - 1)), bytes, room);
    }
    return rc == 0 ? ext2_meta_put(&m, bytes != 0) : rc;
}

/** Give `n` the attribute block `now`, or none for 0, in place of what it has,
 * with the count of its blocks and, by what `c` made of the place inside, the
 * word that says whether attributes are there; its change time is the present.
 */
static void change_note(const struct attr_change *c, ext2_blk_t now)
{
    struct ext2_node *n = c->n;
    uint32_t each = c->em->block_size / 512;
    ext2_blk_t old = n->file_acl;

    if (now != old) {
        EXT2_NODE_SET(n, file_acl, now);
        ext2_node_blocks_add(n, now != 0 ? each : 0);
        ext2_node_blocks_sub(n, old != 0 ? each : 0);
    }
    if (c->in != PLACE_KEPT) {
        n->attrs_inside = c->in;
    }
    ext2_stamp(n, T_CTIME);
}

/** Whether `n`, which has no attribute block, cannot count one more. */
static int blocks_full(const struct ext2_mount *em, const struct ext2_node *n)
{
    return !n->file_acl && ext2_node_blocks_room(em, n) == 0;
}

/* ---- a change in the caller's handle ---- */

/** Set the feature `ext_attr` in the superblock, in the caller's handle, before
 * the first inode with attributes. 0 or -errno. */
static int feature_log(struct ext2_mount *em)
{
    struct ext2_meta m;
    uint8_t *sb;
    int rc;

    if (em->compat & EXT2_COMPAT_EXT_ATTR) {
        return 0;
    }
    ext2_super_lock(em);
    rc = ext2_super_get(em, META_CHANGE, &m, &sb);
    if (rc == 0) {
        LE32_PUT(sb + 92, ext2_feature_add(em, &em->compat, EXT2_COMPAT_EXT_ATTR));
        rc = ext2_meta_put(&m, 1);
    }
    ext2_super_unlock(em);
    return rc;
}

/** Fill the attribute block `b` of `n` with `raw`, in the caller's handle, for
 * the use META_CHANGE or META_NEW. 0 or -errno. */
static int block_log(struct ext2_mount *em, const struct ext2_node *n, ext2_blk_t b,
                     const uint8_t *raw, int use)
{
    struct ext2_meta m;
    int rc = block_hold(em, n, b, use, &m);

    if (rc == 0) {
        k_memcpy(m.data, raw, em->block_size);
        rc = ext2_meta_put(&m, 1);
    }
    return rc;
}

/** Make the change `c` of the place outside in the caller's handle, and leave
 * in `*now` the block the inode is to name: the same when it is the inode's
 * alone, and else a new one or none, with the inode's reference to the old one
 * given back. 0, or -errno with nothing changed. */
static int outside_log(const struct attr_change *c, ext2_blk_t *now)
{
    struct ext2_mount *em = c->em;
    const struct ext2_node *n = c->n;
    ext2_blk_t fresh = 0;
    int rc = 0;

    if (c->block == 1 && block_alone(&c->was)) {
        return block_log(em, n, n->file_acl, c->raw, META_CHANGE);
    }
    *now = 0;
    if (c->block == 1) {
        rc = ext2_alloc_run(em, n->file_acl, 0, 1, &fresh);
        if (rc < 0) {
            return rc;
        }
        *now = fresh;
        rc = block_log(em, n, *now, c->raw, META_NEW);
    }
    if (rc == 0 && n->file_acl) {
        rc = ext2_attr_release(em, n->ino, n->file_acl);
        if (rc != 0 && *now != 0) {
            (void)ext2_tx_forget(em, *now);
        }
    }
    if (rc != 0 && *now != 0) {
        ext2_block_unwind(em, fresh);
    }
    return rc;
}

/**
 * Make the change `c` in the caller's handle, whose commit keeps its parts
 * together. What may be refused comes before what the inode names, and the
 * place inside is put back when the one outside is refused, since the handle
 * goes on and its other changes are committed. 0, or -errno with the attributes
 * as they were.
 */
static int change_log(const struct attr_change *c)
{
    struct ext2_mount *em = c->em;
    struct ext2_node *n = c->n;
    ext2_blk_t now = n->file_acl;
    int rc;

    if (!ext2_admits(em)) {
        return -EROFS;
    }
    rc = c->in == 1 || c->block == 1 ? feature_log(em) : 0;
    if (rc == 0) {
        rc = inside_write(em, n, c->in != PLACE_KEPT ? c->slot : 0);
    }
    if (rc != 0) {
        return rc;
    }
    if (c->block != PLACE_KEPT) {
        rc = outside_log(c, &now);
    }
    if (rc != 0) {
        if (c->in != PLACE_KEPT && inside_write(em, n, c->was.slot) != 0) {
            klog(KLOG_WARN, "ext2", "inode %d: a refused change of attributes stays in part",
                 (int)n->ino);
            ext2_mark_error(em);
        }
        return rc;
    }
    change_note(c, now);
    rc = ext2_inode_store(em, n);
    ext2_tx_note(em, n, 0);
    return rc;
}

/* ---- a change without a journal ---- */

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
    if (!rc && !(em->compat & EXT2_COMPAT_EXT_ATTR)) {
        /* The feature precedes i_file_acl. */
        LE32_PUT(feature, ext2_feature_add(em, &em->compat, EXT2_COMPAT_EXT_ATTR));
        rc = ext2_write_bytes(em, 1024 + 92, feature, 4, WRITE_DURABLE | WRITE_KIND(READ_SUPER));
    }
    ext2_super_unlock(em);
    return rc;
}

/** Store the inode of `c` with its attribute block `now`, and then the place
 * inside. Durable when it returns, by one write of the slot, unless the store
 * of another inode writes their block out between the two: the block is named
 * first, so that a value on its way there is then still inside too, where a
 * read finds it first. 0, or -errno with the node as it was. */
static int change_store(const struct attr_change *c, ext2_blk_t now)
{
    struct ext2_node *n = c->n;
    ext2_blk_t old = n->file_acl;
    uint64_t blocks = n->blocks;
    int inside = n->attrs_inside, rc;

    change_note(c, now);
    rc = ext2_inode_write(c->em, n, 0, c->in == PLACE_KEPT ? WRITE_DURABLE : 0);
    if (rc == 0 && c->in != PLACE_KEPT) {
        rc = inside_write(c->em, n, c->slot);
    }
    if (rc != 0) {
        EXT2_NODE_SET(n, file_acl, old);
        ext2_node_blocks_set(n, blocks);
        n->attrs_inside = inside;
    }
    return rc;
}

/** Store a private block in place, which needs no free block even on a
 * full disk, or change the place inside alone. The node lock excludes the only
 * inode's other callers. */
static int change_inplace(const struct attr_change *c)
{
    struct ext2_mount *em = c->em;
    struct ext2_node *n = c->n;
    int rc = ext2_em_write_out(em->mnt);

    if (!rc)
        rc = attr_feature(em);
    if (!rc && c->block == 1)
        rc = ext2_write_owned(em, n->ino, n->file_acl * em->block_size, c->raw, em->block_size,
                              WRITE_DURABLE | WRITE_KIND(READ_ATTR));
    return rc ? rc : change_store(c, n->file_acl);
}

/**
 * Make the change `c` on a volume without a journal, without changing a shared
 * block. The node is locked. Allocation and contents reach disk before the
 * inode; the old block's reference goes only after the inode is durable, on
 * every mount. A failure before the inode names the new block frees it again
 * (`ext2_block_unwind`); a failed store of the inode puts the old block and
 * `i_blocks` back in memory, where Linux's `ext2_xattr_set2` keeps the old
 * block's reference but names the new block (fs/ext2/xattr.c:781-790), and
 * frees the new one, which the store did not write: its read of the table
 * block failed before any write, and a write that reached the device's cache
 * and failed there leaves a failed mount, which writes nothing more and
 * frees nothing. Returns 0 or -errno.
 */
static int change_order(const struct attr_change *c)
{
    struct ext2_mount *em = c->em;
    struct ext2_node *n = c->n;
    ext2_blk_t old = n->file_acl;
    uint32_t fresh = 0;
    int rc = ext2_assert_writable(em->mnt, em);

    if (!rc)
        rc = ext2_writeback_drain(em);
    if (!rc && (c->block == PLACE_KEPT || (c->block == 1 && block_alone(&c->was))))
        return change_inplace(c);
    if (!rc && c->block)
        rc = ext2_alloc_block(em, old, &fresh);
    if (!rc)
        rc = ext2_em_write_out(em->mnt);
    if (!rc && c->block)
        rc = ext2_write_owned(em, n->ino, (uint64_t)fresh * em->block_size, c->raw, em->block_size,
                              WRITE_DURABLE | WRITE_KIND(READ_ATTR));
    if (!rc && c->block)
        rc = attr_feature(em);
    if (!rc)
        rc = change_store(c, fresh);
    if (rc) {
        if (fresh)
            ext2_block_unwind(em, fresh);
        return rc;
    }
    if (old) {
        uint32_t bit, g = ext2_group_of(em, old, &bit);
        ext2_group_fetch(em, old);
        ext2_block_fetch(em, old * em->block_size);
        rc = ext2_attr_release(em, n->ino, old);
        ext2_node_share_group(em, n, g, EXT2_BLOCK_BITMAP);
    }
    if (!rc)
        rc = ext2_em_write_out(em->mnt);
    return rc;
}

int ext2_attr_set(struct vfs_mount *mnt, struct ext2_node *n, int index,
                  const struct vfs_xattr *arg)
{
    struct attr_change c;
    int rc;

    c.em = ext2_em_of(mnt);
    c.n = n;
    c.in = PLACE_KEPT;
    c.block = PLACE_KEPT;
    c.raw = NULL;
    sleep_lock_take(&n->xattr_lock);
    rc = inside_read(c.em, n, 1, &c.was);
    if (rc == 0) {
        rc = block_read(c.em, n, &c.was);
    }
    if (rc == 0) {
        c.raw = kmalloc(c.em->block_size);
        rc = c.raw ? change_plan(&c, index, arg) : -ENOMEM;
    }
    if (rc == 0 && c.block == 1 && blocks_full(c.em, n)) {
        rc = -EFBIG;
    }
    if (rc == 0) {
        rc = c.em->journal ? change_log(&c) : change_order(&c);
        n->acl_absent = 0;
    }
    sleep_lock_give(&n->xattr_lock);
    kfree(c.was.raw);
    kfree(c.raw);
    return rc > 0 ? 0 : rc;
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

/* The most blocks of metadata a change of attributes touches: the inode's, the
 * superblock's, which gets the feature `ext_attr`, a new attribute block with
 * its bitmap and descriptor, and two for the old one. Of a block that other
 * inodes keep only the count of holders changes; but when the last of them
 * lets go between the look and the release, it is freed, in the bitmap and
 * the descriptor of a group that need not be the new one's. */
#define ATTR_ROOM 7

/** Make the change `arg` of node `n`, of its ACL `acl` when that is not 0 and
 * else of the attribute of index `index`: on a volume with a journal in one
 * handle, the ACL with the mode it changes, which a strict mount commits. What
 * it reads is fetched before the handle, which others wait for. The caller
 * holds `n`'s lock and is admitted. 0 or -errno. */
static int change_run(struct vfs_mount *mnt, struct ext2_node *n, int acl, int index,
                      struct vfs_xattr *arg)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_tx tx;
    int rc, waits;

    if (n->fenced) {
        return -EIO;
    }
    if (em->journal) {
        ext2_block_fetch(em, ext2_inode_offset(em, n->ino));
        if (n->file_acl) {
            ext2_block_fetch(em, n->file_acl * em->block_size);
        }
    }
    rc = ext2_tx_begin(em, &tx, ATTR_ROOM, 1);
    if (rc != 0) {
        return rc;
    }
    rc = acl ? ext2_acl_xattr(mnt, n, acl, arg) : ext2_attr_set(mnt, n, index, arg);
    waits = tx.em != 0 && rc == 0 && ext2_em_strict(em);
    ext2_tx_end(&tx);
    return waits ? ext2_tx_wait(em, n->sync_tid) : rc;
}

/** The extended attribute operation. Kernel buffers only. Regular files and
 * directories take user. attributes, and every type takes security. and
 * trusted. ones, as Linux's `xattr_permission` has it. POSIX ACLs,
 * system.posix_acl_access and system.posix_acl_default, of every type but a
 * symbolic link where the mount keeps them (`ext2_acl_xattr`). Other names
 * return -EOPNOTSUPP. A change takes the node's lock, which its caller may
 * hold, and is admitted for shutdown; a read takes the attributes' lock alone
 * (`xattr_lock`), as Linux's `ext2_xattr_get` and `ext2_xattr_list` take
 * `xattr_sem`, so that it does not wait for a write or an fsync of the file.
 * A fenced node (`n->fenced`) is -EIO, before its attribute block is read or
 * written in place (`change_inplace`) ahead of the store that would refuse it.
 * On a volume with a journal a change that finds no room is tried once more
 * after a commit (`ext2_space_again`). */
int ext2_xattr(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg)
{
    const char *name = arg->name;
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = node;
    uint32_t type = n->mode & S_IFMT_;
    int change = arg->op >= VFS_XATTR_SET;
    int acl = arg->op != VFS_XATTR_LIST ? posix_acl_index(name) : 0;
    struct vfs_xattr edit = *arg;
    int index = 0, tries = 0, rc;

    if (!acl && arg->op != VFS_XATTR_LIST) {
        index = name ? attr_index(&name) : 0;
        if (!index)
            return -EOPNOTSUPP;
        if (!*name)
            return -EINVAL;
        if (index == EXT2_XATTR_USER && type != S_IFREG_ && type != S_IFDIR_)
            return change ? -EPERM : -ENODATA;
    }
    if (!change)
        return acl ? ext2_acl_xattr(mnt, n, acl, arg) : attr_answer(mnt, n, index, name, arg);
    edit.name = name;
    ext2_em_enter_node(em, n);
    do {
        rc = change_run(mnt, n, acl, index, acl ? arg : &edit);
    } while (ext2_space_again(em, rc, &tries));
    ext2_em_finish_node(em, n);
    return rc;
}
