/*
 * ext2_names.c: the operations on ext2's names: create, mknod, unlink, mkdir,
 * rmdir, link, rename, and symbolic links made and read.
 */

#include "ext2_internal.h"

/** Refuse symbolic link `n`, damaged as `why` says: logged, reported to the
 * mount's policy (`ext2_mark_error`) and -EIO. The caller holds no buffer. */
static int link_damaged(struct ext2_mount *em, const struct ext2_node *n, const char *why)
{
    klog(KLOG_WARN, "ext2", "symbolic link %d: %s", (int)n->ino, why);
    ext2_mark_error(em);
    return -EIO;
}

/** The first `len` bytes, fewer than EXT2_FAST_LINK, that the pointer words
 * of the fast link `n` hold, into `buf`. */
static void fast_words(const struct ext2_node *n, char *buf, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++) {
        buf[i] = (char)((n->block[i / 4] >> ((i % 4) * 8)) & 0xFFu);
    }
}

/**
 * The target of symbolic link `n` into `buf`, as `ext2_readlink` gives it,
 * for a caller that holds `n`'s lock. A size of a block or more, a fast link
 * of 60 bytes or more, and a long link without its block are damage, refused
 * by `link_damaged`.
 */
static int link_target(struct ext2_mount *em, const struct ext2_node *n, char *buf, uint32_t cap)
{
    uint32_t len;

    if (n->size >= em->block_size) {
        return link_damaged(em, n, "its size is a block or more");
    }
    len = (uint32_t)n->size;
    if (len + 1 > cap) {
        return -ENAMETOOLONG;
    }
    if (n->fast_target) {
        if (len >= EXT2_FAST_LINK) {
            /* the pointer words hold at most 59 bytes */
            return link_damaged(em, n, "a fast link of 60 bytes or more");
        }
        fast_words(n, buf, len);
    } else {
        int rc;

        if (n->block[0] == 0) {
            return link_damaged(em, n, "a long link without its block");
        }
        rc = ext2_read_data(em, n, 0, buf, len, 0);
        if (rc != 0) {
            return rc;
        }
    }
    buf[len] = '\0';
    return (int)len;
}

/** Leave the target `text` of the link `n`, of `len` bytes, with the node for
 * `ext2_readlink_cached`, unless it is there or the heap has no room. The
 * caller holds the node lock. */
static void link_text_keep(struct ext2_node *n, const char *text, uint32_t len)
{
    char *kept = n->link_text ? NULL : kmalloc(len + 1);

    if (kept) {
        k_memcpy(kept, text, len);
        kept[len] = '\0';
        rcu_assign_pointer(n->link_text, kept);
    }
}

/**
 * The `readlink` of `vfs_ops`: a symbolic link's target, from the inode's
 * pointer words when it is shorter than sixty bytes and the inode has no
 * blocks, from its first block otherwise, with a terminating NUL. Returns
 * the length; -ENAMETOOLONG when `cap` cannot hold it; -EINVAL for a node
 * that is not a link; or -EIO for a size of a block or more, a link of 60
 * bytes or more without blocks, a long link without its block, or a failed
 * read, or for a fenced link (`n->fenced`), found under the lock. Takes the
 * link's lock (`link_target`), as a read does, and leaves a target it read
 * from a block with the node (`link_text_keep`).
 */
int ext2_readlink(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct ext2_node *n = node;
    int rc;

    if ((n->mode & S_IFMT_) != S_IFLNK_) {
        return -EINVAL;
    }
    ext2_node_lock(n);
    rc = n->fenced ? -EIO : link_target(ext2_em_of(mnt), n, buf, cap);
    if (rc >= 0 && !n->fast_target) {
        link_text_keep(n, buf, (uint32_t)rc);
    }
    ext2_node_unlock(n);
    return rc;
}

/**
 * The `readlink_cached` of `vfs_ops`: the target of a fast link, which the
 * inode's pointer words hold, as Linux's ext2 points `i_link` at them
 * (fs/ext2/inode.c:1488-1491, namei.c:186-190), or of another link whose
 * target a read has left with the node (`link_text`), as Linux's walk under
 * RCU reads one from the page cache (`page_get_link`, fs/namei.c:5357); -1
 * for any other node or a `cap` too small. Whether the link is fast is
 * `fast_target`, decided when the inode was read or the link made, since
 * `ext2_fast_link` reads `blocks` and `file_acl`, which a setxattr changes in
 * two stores under the node's lock, which this walk does not take. A link's
 * mode, size and target do not change while the node is there, so this takes no
 * lock and reads nothing but the node, which an RCU read section keeps. A
 * fenced link (`n->fenced`) is -1, which sends the caller to `ext2_readlink`,
 * which refuses it.
 */
int ext2_readlink_cached(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    const struct ext2_node *n = node;
    const char *text = rcu_dereference(char, n->link_text);
    uint32_t len = (uint32_t)n->size;

    (void)mnt;
    if (n->fenced || (!text && (!n->fast_target || n->size >= EXT2_FAST_LINK)) ||
        n->size + 1 > cap) {
        return -1;
    }
    if (text) {
        k_memcpy(buf, text, len);
    } else {
        fast_words(n, buf, len);
    }
    buf[len] = '\0';
    return (int)len;
}

/**
 * Whether directory inode `ino` is `ancestor` or below it, into `*below`,
 * by the `..` entries from `ino` up to the root: 0, -ELOOP past PATH_DEPTH
 * levels, -EIO for a directory without `..` or for a freed inode one names,
 * which are damage (`ext2_dir_damaged`, `ext2_stale`), or -errno.
 *
 * The caller holds the mount's rename lock, under which no directory
 * changes its parent, and may hold the locks of directories on the way;
 * so the walk reads copies of the inodes and takes no node lock, since one
 * of an ancestor would come after its descendant's. Each read of an inode or of
 * an entry's head copies from the block's buffer while it holds it, or from the
 * batch's image under the batch's spinlock (`ext2_read_bytes`), as each write
 * through the cache copies into both while it holds the buffer
 * (`ext2_write_owned`); so a `..` read while another call adds or removes a
 * name beside it, under that directory's lock alone, is whole, its record
 * length before the change or after.
 */
static int is_below(struct ext2_mount *em, uint32_t ino, uint32_t ancestor, int *below)
{
    int depth;

    *below = 0;
    for (depth = 0; depth < PATH_DEPTH; depth++) {
        struct ext2_node cur;
        struct ext2_scan sc;
        uint32_t cursor = 0;
        int rc;

        if (ino == ancestor) {
            *below = 1;
            return 0;
        }
        if (ino == EXT2_ROOT_INO) {
            return 0;
        }
        rc = ext2_inode_load(em, ino, &cur);
        if (rc != 0) {
            return rc == -ESTALE ? ext2_stale(em, ino) : rc;
        }
        for (;;) {
            int got = ext2_dir_scan(em, &cur, &cursor, &sc);

            if (got < 0) {
                return got;
            }
            if (got == 0) {
                return ext2_dir_damaged(em, ino, "it has no '..'");
            }
            if (sc.ino != 0 && ext2_names_equal(sc.name, "..")) {
                break;
            }
        }
        ino = sc.ino;
    }
    return -ELOOP;
}

/**
 * A new inode of mode `mode` in the directory `dir`, allocated, written
 * initialised and held once in a new node, whose lock the caller has, into
 * `*out`; the caller names it. Its owner is the caller's effective uid, and
 * its group the caller's effective gid, or the directory's when the
 * directory is setgid, which then passes the bit on to a new directory, as
 * Linux's `inode_init_owner` does. Its link count is 2 for a directory and 1
 * otherwise.
 *
 * With `store` the inode is written whole over zeros; without, its slot is
 * written zeroed, for a caller that stores the inode once it has the rest,
 * and the node keeps its mark (`ext2_node_dirty`) until then.
 * Either way the slot's old bytes are gone, since a freed inode's slot
 * keeps what it had and the encoder writes only the fields this driver
 * keeps. The node is made before a group's lock, whose holder should not
 * wait on the heap, and is published N_LOADING under it, so that no gap
 * lets another caller see the number with no node; it goes N_LIVE once
 * written. The parent's group's inode bitmap and descriptor are fetched
 * before the lock, and a search that meets another group's that the cache
 * lacks, or a block another process holds, lets the lock go, fetches it or
 * waits for it and starts again, PLAN_TRIES times before it reads under
 * the lock, so that the holder waits on the disk only for a block evicted
 * again.
 * The new inode is locked before it is published, at subclass 4, below the
 * published nodes the VFS holds, and the caller keeps the lock until the
 * inode has a directory entry, as Linux's `insert_inode_locked` puts an inode
 * in the hash I_NEW (fs/inode.c:1802). So the caller, an admitted writer,
 * never waits for it: a sync that found the inode first could hold the lock
 * and sleep at the gate of a remount that waits for the caller
 * (`ext2_em_enter_node`).
 * 0, -ENOSPC, -ENOMEM, or -errno; a failure frees the inode.
 */
static int inode_new(struct ext2_mount *em, const struct ext2_node *dir, uint32_t mode, int store,
                     struct ext2_node **out)
{
    uint32_t parent_ino = dir->ino;
    int is_dir = (mode & S_IFMT_) == S_IFDIR_;
    struct ext2_node *n = ext2_node_make(em);
    uint32_t missed;
    int tries, rc;

    if (!n) {
        klog(KLOG_WARN, "ext2", "node: no memory");
        return -ENOMEM;
    }
    sleep_lock_subclass(4);
    ext2_node_lock(n);
    sleep_lock_subclass(0);
    ext2_block_fetch(em, (uint64_t)ext2_le32(em->gd + (parent_ino - 1) / em->ipg * 32 + 4) *
                             em->block_size);
    ext2_gd_fetch(em, (parent_ino - 1) / em->ipg);
    for (tries = 0;; tries++) {
        ext2_plan_begin(em, tries);
        rc = ext2_inode_alloc(em, parent_ino, is_dir, n);
        missed = ext2_plan_end(em);
        if (rc != -EAGAIN) {
            break;
        }
        ext2_volume_fetch(em, missed);
    }
    if (rc != 0) {
        ext2_node_unlock(n);
        if (n->ino != 0) {
            ext2_node_settle(em, n, rc);
        } else {
            kfree(n);
        }
        return rc;
    }
    EXT2_NODE_SET(n, uid, current_proc ? current_fsuid() : 0);
    EXT2_NODE_SET(n, gid, current_proc ? current_fsgid() : 0);
    if (dir->mode & S_ISGID_) {
        EXT2_NODE_SET(n, gid, dir->gid);
        if ((mode & S_IFMT_) == S_IFDIR_) {
            mode |= S_ISGID_;
        }
    }
    EXT2_NODE_SET(n, mode, mode);
    ext2_node_nlink_set(n, (mode & S_IFMT_) == S_IFDIR_ ? 2 : 1);
    EXT2_NODE_SET(n, extra_isize, em->new_extra);
    ext2_stamp(n, T_ATIME | T_MTIME | T_CTIME);
    if (ext2_extra_has(n, EXT2_CRTIME + 4)) {
        EXT2_NODE_SET(n, crtime,
                      ext2_time_fit(n, EXT2_CRTIME_EXTRA + 4, n->ctime.sec, n->ctime.nsec));
    }
    EXT2_NODE_SET(n, generation, ext2_generation_next(em));
    rc = store ? ext2_inode_write(em, n, 1, WRITE_THROUGH)
               : ext2_write_bytes(em, ext2_inode_offset(em, n->ino), 0, em->inode_size,
                                  WRITE_THROUGH | WRITE_KIND(READ_SLOT));
    if (rc != 0) {
        ext2_inode_bit_free(em, n->ino, is_dir);
        ext2_node_unlock(n);
        ext2_node_settle(em, n, rc);
        return rc;
    }
    ext2_node_settle(em, n, 0);
    *out = n;
    return 0;
}

/**
 * `inode_new` of mode `mode`, the type's bits among them, fitted first to
 * the default ACL of `dir`, whose lock the caller holds, or less the umask
 * where it has none (`ext2_acl_inherit`), with the ACLs the new inode takes
 * into `acls`, which the caller stores (`ext2_acl_init`). On a failure
 * `acls` is empty.
 */
static int inode_new_acl(struct ext2_mount *em, struct ext2_node *dir, uint32_t mode, int store,
                         struct ext2_node **out, struct posix_acl_new *acls)
{
    int rc = ext2_acl_inherit(em, dir, &mode, acls);

    if (rc == 0) {
        rc = inode_new(em, dir, mode, store, out);
    }
    if (rc != 0) {
        posix_acl_new_free(acls);
    }
    return rc;
}

/**
 * The node of inode `ino`, which an entry of a directory whose lock the
 * caller holds names, held and locked, into `*out`: the one node every
 * holder of the inode shares (`ext2_node_for`), never a copy, so that a change
 * made here is the one an open file sees. The VFS locks the node of the
 * name in unlink, rmdir and rename before it calls the type, and this takes
 * that lock again by depth. An overlay that removes a name here does not
 * (`ovl_remove_real`), and this takes it below the directory's, as
 * `vfs_child_lock` does. 0, or the errors of `ext2_node_for`, a freed
 * inode reported as damage (`ext2_stale`), since the caller holds the lock
 * of the directory that names it, or -EIO with nothing held for a fenced
 * node (`c->fenced`), whose entry stays and whose inode is neither stored
 * nor freed, for e2fsck.
 */
static int child_take(struct ext2_mount *em, uint32_t ino, struct ext2_node **out)
{
    int rc;
    struct ext2_node *c = ext2_node_for(em, ino, &rc);

    if (!c) {
        return rc == -ESTALE ? ext2_stale(em, ino) : rc;
    }
    sleep_lock_subclass(2);
    ext2_node_lock(c);
    sleep_lock_subclass(0);
    if (c->fenced) {
        ext2_node_unlock(c);
        ext2_put(em->mnt, c);
        return -EIO;
    }
    *out = c;
    return 0;
}

/** Give back the lock and the hold of a node `child_take` gave. */
static void child_give(struct ext2_mount *em, struct ext2_node *c)
{
    ext2_node_unlock(c);
    ext2_put(em->mnt, c);
}

/**
 * Give up the new inode `n` an operation on names made and could not name,
 * before any entry names it: its link count 0 and `unlinked` set in memory,
 * which no store needs, since nothing names it, and its lock and the
 * caller's hold, the only one, given back (`child_give`). Its last put then
 * frees it (`node_free`), at once or, under the caller's file locks, at the
 * end of the operation, as Linux's `out_fail` drops the count and lets
 * `iput` free the inode (fs/ext2/namei.c:157-266). A free that fails is
 * logged there and leaves an orphan for e2fsck; the reader reported the
 * fault it met, and a failed write is recorded as one.
 */
static void inode_abandon(struct ext2_mount *em, struct ext2_node *n)
{
    ext2_node_nlink_set(n, 0);
    n->unlinked = 1;
    child_give(em, n);
}

/**
 * Mark node `c`, whose lock the caller holds and whose link count is 0,
 * as having no name, with its change time set: freed at once when the
 * caller's is its only hold (`ext2_node_claim`), since nothing else can reach
 * it, and otherwise stored with its count of 0, for e2fsck to read it as
 * deleted after a crash, and freed at its last put. 0, or -errno.
 */
static int child_unlinked(struct ext2_mount *em, struct ext2_node *c)
{
    ext2_stamp(c, T_CTIME);
    c->unlinked = 1;
    return ext2_node_claim(c) ? ext2_release_inode(em, c) : ext2_inode_store(em, c);
}

/**
 * Lower the link count of node `c`, whose lock the caller holds and one of
 * whose names a change of an entry on the device has just removed: the
 * inode freed, or stored with its count of 0, when no name is left
 * (`child_unlinked`), and otherwise stored with its change time. The
 * operation has happened once the entry is gone, so nothing here fails it,
 * as Linux's `ext2_unlink` answers for the entry alone (fs/ext2/namei.c:
 * 284-287): a store that fails keeps the node's mark, which its next store
 * settles, at its last put at the latest, and a free that fails is made
 * again at the last put, which logs one that fails there. Either failure
 * was reported where it arose or is a device's. An inode with no name left
 * goes once the removals of its other names are written, which may have been
 * kept back (`ext2_removals_commit`), but where `follows` says that its table
 * block waits for them all and its free for that (`ext2_free_follows`).
 */
static void child_drop_link(struct ext2_mount *em, struct ext2_node *c, int follows)
{
    if (c->nlink > 0) {
        ext2_node_nlink_set(c, c->nlink - 1);
    }
    if (c->nlink == 0) {
        if (!follows) {
            (void)ext2_removals_commit(em);
        }
        (void)child_unlinked(em, c);
    } else {
        ext2_stamp(c, T_CTIME);
        (void)ext2_inode_store(em, c);
    }
}

/**
 * Lower the link count of directory `d`, one of whose subdirectories a
 * change of an entry on the device has just removed or moved away, when
 * `lose` is set and the count is above 2, and store `d` with its times. The
 * entry is gone, so a failed store fails nothing: it keeps `d`'s mark, which
 * its next store settles, at its last put at the latest; the failure was
 * reported where it arose or is a device's.
 */
static void dir_lose_parent(struct ext2_mount *em, struct ext2_node *d, int lose)
{
    if (lose && d->nlink > 2) {
        ext2_node_nlink_set(d, d->nlink - 1);
    }
    ext2_stamp(d, T_MTIME | T_CTIME);
    (void)ext2_inode_store(em, d);
}

/**
 * The `create` of `vfs_ops`: a new regular file `name` in `dir`, the root for
 * NULL, with the permission bits of `mode`: the inode allocated and written
 * whole, then the ACLs it takes from `dir` (`inode_new_acl`), then the entry
 * that names it, then the directory's times into the
 * cache. On a mount that writes back the entry's block waits in the cache
 * for the inode's (`ext2_inode_commit`), and the call writes nothing to the
 * device unless the directory grows through a pointer block (`dir_grow`). A
 * failure to add the entry frees the inode (`inode_abandon`); a failure to
 * store the times is not the call's, since the entry is there, and is not
 * reported again: a
 * failed read of the table block was reported as it was met (READ_SLOT). The
 * batch is drained first. The caller holds the directory's lock, and the new
 * node's is held until it is named. 0 with the node held, -ENOENT for a removed
 * directory, -EEXIST, -ENAMETOOLONG, -EROFS, -ENOSPC, -ENOMEM, or -errno.
 */
int ext2_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, void **node)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct posix_acl_new acls;
    struct ext2_node *n;
    struct ext2_room room;
    int rc;

    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    if (d->unlinked) {
        return -ENOENT;
    }
    if (k_strlen(name) > EXT2_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    rc = ext2_dir_find_room(em, d, name, (uint32_t)k_strlen(name), &room);
    if (rc < 0) {
        return rc;
    }
    if (rc == 1) {
        return -EEXIST;
    }
    rc = inode_new_acl(em, d, S_IFREG_ | (mode & 07777u), 1, &n, &acls);
    if (rc != 0) {
        return rc;
    }
    rc = ext2_acl_init(mnt, n, &acls);
    if (rc == 0) {
        rc = ext2_dir_add(em, d, name, n, DIR_BACK, &room);
    }
    bcache_order_end();
    if (rc != 0) {
        inode_abandon(em, n);
        return rc;
    }
    ext2_stamp(d, T_MTIME | T_CTIME);
    (void)ext2_inode_times_later(em, d);
    n->parent_hint = d->ino;
    ext2_node_unlock(n);
    *node = n;
    return 0;
}

/**
 * The `tmpfile` of `vfs_ops`: a new regular file with no name on the volume
 * of `dir`, the root for NULL, as O_TMPFILE makes it and Linux's
 * `ext2_tmpfile` does: the inode allocated and written whole, then its link
 * count dropped to 0 and stored, then the ACLs it takes from `dir`
 * (`inode_new_acl`), so that it is freed at its last put, or
 * after a crash by e2fsck, which finds an inode in use that no entry names.
 * No entry names it, so nothing is ordered after its table block
 * (`ext2_inode_commit`) until `ext2_link` gives it a name.
 * A `linkable` file may be named by `ext2_link`, once. The caller holds the
 * directory's lock. 0 with the node held, -ENOENT for a removed directory,
 * -EROFS, -ENOSPC, -ENOMEM, or -errno.
 */
int ext2_tmpfile(struct vfs_mount *mnt, void *dir, uint32_t mode, int linkable, void **node)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct posix_acl_new acls;
    struct ext2_node *n;
    int rc;

    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    if (d->unlinked) {
        return -ENOENT;
    }
    rc = inode_new_acl(em, d, S_IFREG_ | (mode & 07777u), 1, &n, &acls);
    if (rc != 0) {
        return rc;
    }
    ext2_node_nlink_set(n, 0);
    n->unlinked = 1;
    rc = ext2_inode_store(em, n);
    if (rc == 0) {
        rc = ext2_acl_init(mnt, n, &acls);
    } else {
        posix_acl_new_free(&acls);
    }
    if (rc != 0) {
        inode_abandon(em, n);
        return rc;
    }
    n->linkable = linkable;
    ext2_node_unlock(n);
    *node = n;
    return 0;
}

/**
 * The `mknod` of `vfs_ops`: a FIFO, a socket or a device node `name` in
 * `dir`, in the order `create` keeps: the inode's bit, then the ACLs it takes
 * from `dir` (`inode_new_acl`) and the inode written whole, then the entry
 * that names it, which on a mount that writes back
 * waits in the cache for the inode, then the directory's times. A
 * device's number is where Linux keeps it: the old encoding, a byte each of
 * major and minor, in the first pointer word when both fit, and the new
 * encoding in the second word otherwise, with the first zero. The caller
 * holds the directory's lock. 0 with the node held, -EINVAL for another
 * kind, or the errors of `ext2_create`.
 */
int ext2_mknod(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, uint32_t rdev,
               void **node)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct posix_acl_new acls;
    struct ext2_node *n;
    struct ext2_room room;
    uint32_t type = mode & S_IFMT_;
    int rc;

    if (type != S_IFIFO_ && type != S_IFSOCK_ && type != S_IFCHR_ && type != S_IFBLK_) {
        return -EINVAL;
    }
    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    if (d->unlinked) {
        return -ENOENT;
    }
    if (k_strlen(name) > EXT2_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    rc = ext2_dir_find_room(em, d, name, (uint32_t)k_strlen(name), &room);
    if (rc < 0) {
        return rc;
    }
    if (rc == 1) {
        return -EEXIST;
    }
    rc = inode_new_acl(em, d, type | (mode & 07777u), 0, &n, &acls);
    if (rc != 0) {
        return rc;
    }
    if (type == S_IFCHR_ || type == S_IFBLK_) {
        uint32_t major = (rdev >> 8) & 0xFFFu;
        uint32_t minor = (rdev & 0xFFu) | ((rdev >> 12) & 0xFFF00u);

        if (major < 256 && minor < 256) {
            EXT2_NODE_SET(n, block[0], (major << 8) | minor);
        } else {
            EXT2_NODE_SET(n, block[1], (minor & 0xFFu) | (major << 8) | ((minor & 0xFFF00u) << 12));
        }
    }
    rc = ext2_acl_init(mnt, n, &acls);
    if (rc == 0) {
        rc = ext2_inode_store(em, n);
    }
    if (rc == 0) {
        rc = ext2_dir_add(em, d, name, n, DIR_BACK, &room);
    }
    bcache_order_end();
    if (rc != 0) {
        inode_abandon(em, n);
        return rc;
    }
    ext2_stamp(d, T_MTIME | T_CTIME);
    (void)ext2_inode_times_later(em, d);
    n->parent_hint = d->ino;
    ext2_node_unlock(n);
    *node = n;
    return 0;
}

/**
 * The `unlink` of `vfs_ops`: the entry `name` in `dir` removed, then the
 * directory's times, then the inode's link count lowered, on the node every
 * holder shares, under its lock (`child_take`). The inode goes with its last
 * name when nothing else holds it, and at the last put otherwise, its count
 * of zero stored meanwhile, so that after a crash e2fsck and the check read
 * it as deleted (`child_unlinked`). A name in a directory block the device
 * has had no name in goes in the cache alone (`ext2_dir_remove_new`). For any
 * other, a file with other names loses this one after those are on the
 * medium (`ext2_links_commit`), and a last name, whose file has bytes, after
 * every name given before that is the only one of a file there
 * (`names_commit`), unless the device never had it (`ext2_name_noted`). The
 * removal is kept back in the cache (`removal_keep`), the last name's too where
 * the free may follow it (`ext2_free_follows`), but for a file whose lower
 * count the file-write batch would store later with no order after it. Once the
 * entry is gone the call has happened, and a failed store of the times or of
 * the count fails nothing (`child_drop_link`); that of a count to follow a
 * removal kept back has the removal put on the medium instead. The batch is
 * drained first. The caller holds the directory's lock. 0, -ENOENT, -EISDIR,
 * -EROFS, or -errno.
 */
int ext2_unlink(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct ext2_node *n = 0, *gone;
    struct ext2_scan sc;
    uint32_t at, prev;
    int rc, keep = 0;

    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    rc = ext2_dir_find(em, d, name, &at, &prev, &sc);
    if (rc < 0) {
        return rc;
    }
    if (rc == 0) {
        return -ENOENT;
    }
    rc = child_take(em, sc.ino, &n);
    if (rc != 0) {
        return rc;
    }
    gone = n->nlink == 1 ? n : NULL;
    rc =
        (n->mode & S_IFMT_) == S_IFDIR_ ? -EISDIR : ext2_dir_remove_new(em, d, at, prev, &sc, gone);
    if (rc == 1) {
        rc = ext2_links_commit(em, n);
        keep =
            (gone ? ext2_free_follows(em, n) && !ext2_name_noted(em, d, n) : !ext2_em_strict(em)) &&
            !ext2_writeback_keeps(em, n);
        if (rc == 0) {
            rc = keep ? ext2_dir_remove_kept(em, d, at, prev, &sc, gone)
                      : ext2_dir_remove_at(em, d, at, prev, &sc, gone);
        }
    }
    if (rc == 0) {
        ext2_stamp(d, T_MTIME | T_CTIME);
        (void)ext2_inode_times_later(em, d);
        child_drop_link(em, n, keep);
        if (keep && n->unstored && ext2_removal_settle(em, d->ino) == 0) {
            (void)bcache_flush(em->dev);
        }
    }
    child_give(em, n);
    return rc;
}

/**
 * The `mkdir` of `vfs_ops`: a new directory `name` in `dir`, with the
 * permission bits of `mode` and the ACLs it takes from `dir`, stored first
 * (`inode_new_acl`). Its block is written with `.` and `..`, then the
 * parent's raised count, then its inode with a count of two, and the
 * parent's entry last; a stop before the inode leaves a set bit with nothing
 * behind it. On a mount that writes back the same order is kept in the
 * cache, without a write before the call returns: the new inode waits for
 * the block, the parent's entry for the inode (`ext2_shared_block_new`,
 * `ext2_inode_commit`), where Linux's `ext2_make_empty` writes both
 * (fs/ext2/dir.c:650 in Linux 6.12.115), and the new inode for the parent's
 * raised count, since e2fsck counts its `..` once it is live, named or not;
 * Linux writes that count after the entry (`ext2_mkdir` raises it before
 * `ext2_add_link`, whose `ext2_handle_dirsync` ends in
 * `sync_inode_metadata`). So a stop leaves the count above the names rather
 * than below them.
 * A failure frees the new inode (`inode_abandon`), and lowers the parent's
 * count again in memory when the entry was not written, which the parent's
 * mark has its next store write. The batch is drained first. The caller
 * holds the parent's lock, and the new directory's is held until it is
 * named. 0, -ENOENT for a removed parent, -EEXIST, -EMLINK at 65000 links,
 * -ENAMETOOLONG, -EROFS, -ENOSPC, -ENOMEM, or -errno.
 */
int ext2_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct posix_acl_new acls;
    struct ext2_node *n;
    struct ext2_room room;
    uint32_t b = 0;
    uint8_t head[24];
    int rc, fresh;

    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    if (d->unlinked) {
        return -ENOENT;
    }
    if (k_strlen(name) > EXT2_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    rc = ext2_dir_find_room(em, d, name, (uint32_t)k_strlen(name), &room);
    if (rc < 0) {
        return rc;
    }
    if (rc == 1) {
        return -EEXIST;
    }
    if (d->nlink >= 65000) {
        return -EMLINK;
    }
    rc = inode_new_acl(em, d, S_IFDIR_ | (mode & 07777u), 0, &n, &acls);
    if (rc != 0) {
        return rc;
    }
    rc = ext2_acl_init(mnt, n, &acls);
    if (rc == 0) {
        rc = ext2_map_alloc(em, n, 0, &b, &fresh);
    }
    if (rc == 0) {
        ext2_dir_changed(n);
        k_memset(head, 0, sizeof(head));
        LE32_PUT(head, n->ino);
        LE16_PUT(head + 4, 12);
        head[6] = 1;
        head[7] = (em->incompat & EXT2_INCOMPAT_FILETYPE) ? 2 : 0;
        head[8] = '.';
        LE32_PUT(head + 12, d->ino);
        LE16_PUT(head + 16, em->block_size - 12);
        head[18] = 2;
        head[19] = head[7];
        head[20] = '.';
        head[21] = '.';
        rc = ext2_shared_block_new(em, (uint64_t)b * em->block_size, head, 24, DIR_ORDER);
    }
    if (rc == 0) {
        ext2_dir_block_note(em, (uint64_t)b * em->block_size);
        ext2_node_nlink_set(d, d->nlink + 1);
        ext2_stamp(d, T_MTIME | T_CTIME);
        rc = ext2_inode_store(em, d);
        if (rc == 0) {
            rc = ext2_inode_commit(em, d);
        }
        if (rc == 0) {
            ext2_node_size_set(n, em->block_size);
            rc = ext2_inode_store(em, n);
        }
        if (rc == 0) {
            rc = ext2_newdir_add(em, n->ino, ~(uint64_t)0);
        }
        if (rc == 0) {
            rc = ext2_dir_add(em, d, name, n, DIR_BACK, &room);
        }
        if (rc != 0) {
            ext2_node_nlink_set(d, d->nlink - 1);
        }
    }
    bcache_order_end();
    if (rc != 0) {
        inode_abandon(em, n);
        return rc;
    }
    ext2_node_unlock(n);
    ext2_node_unhold(em, n);
    return 0;
}

/**
 * The `rmdir` of `vfs_ops`: the empty directory `name` in `dir` removed: the
 * entry, then the parent's count lowered, then the inode freed. The
 * directory's own lock is held from the check that it is empty until it is
 * marked as having no name, with a link count of 0, so that no entry is
 * added to it meanwhile (`ext2_dir_add`) and a mount on it is refused after
 * (`vfs_cover_lock`). One that a working directory or an open description
 * holds keeps its inode and its blocks until its last put, as an open file
 * does; nothing can be added to it, and a listing of it is -ENOENT, as on
 * Linux. Once the entry is gone the call has happened, and a failed store
 * of the parent or the free of the inode fails nothing (`dir_lose_parent`,
 * `child_unlinked`). A name the device has never had goes in the cache
 * alone (`ext2_dir_remove_new`), and the removal of any other is kept back
 * there where the free may follow it (`ext2_free_follows`), once the removals
 * kept back from the directory itself are written. The batch is drained first.
 * The caller holds the parent's lock. 0, -ENOENT, -ENOTDIR, -ENOTEMPTY, -EROFS,
 * or -errno.
 */
int ext2_rmdir(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct ext2_node *c = 0;
    struct ext2_scan sc;
    uint32_t at, prev;
    int rc, empty = 0, keep = 0;

    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    rc = ext2_dir_find(em, d, name, &at, &prev, &sc);
    if (rc < 0) {
        return rc;
    }
    if (rc == 0) {
        return -ENOENT;
    }
    rc = child_take(em, sc.ino, &c);
    if (rc != 0) {
        return rc;
    }
    rc = (c->mode & S_IFMT_) != S_IFDIR_ ? -ENOTDIR : ext2_dir_is_empty(em, c, &empty);
    if (rc == 0 && !empty) {
        rc = -ENOTEMPTY;
    }
    if (rc == 0) {
        rc = ext2_removal_settle(em, c->ino);
    }
    if (rc == 0) {
        rc = ext2_dir_remove_new(em, d, at, prev, &sc, 0);
        keep = rc == 1 && ext2_free_follows(em, c);
    }
    if (rc == 1) {
        rc = keep ? ext2_dir_remove_kept(em, d, at, prev, &sc, 0)
                  : ext2_dir_remove_at(em, d, at, prev, &sc, 0);
    }
    if (rc == 0) {
        ext2_node_nlink_set(c, 0);
        c->unlinked = 1;
        dir_lose_parent(em, d, 1);
        (void)child_unlinked(em, c);
        if (keep && (d->unstored || c->unstored) && ext2_removal_settle(em, d->ino) == 0) {
            (void)bcache_flush(em->dev);
        }
    }
    child_give(em, c);
    return rc;
}

/**
 * The name `name` in directory `d` for the file `n`, for `ext2_link`, whose
 * caller holds both locks: the count raised and stored, then the name
 * written, then the directory's times, whose failed store, once the name is
 * there, fails nothing and keeps the directory's mark. A file with no name
 * that `ext2_tmpfile` made linkable takes its first name here and stops
 * being linkable, as Linux's `vfs_link` clears I_LINKABLE. 0, -ENOENT for a
 * file with no name left otherwise, -EMLINK, -EEXIST, or -errno.
 */
static int link_add(struct ext2_mount *em, struct ext2_node *d, const char *name,
                    struct ext2_node *n)
{
    struct ext2_room room;
    int first = n->linkable && n->nlink == 0;
    int rc;

    if ((n->unlinked || n->nlink == 0) && !first) {
        return -ENOENT;
    }
    if (n->nlink >= 65000) {
        return -EMLINK;
    }
    rc = ext2_dir_find_room(em, d, name, (uint32_t)k_strlen(name), &room);
    if (rc < 0) {
        return rc;
    }
    if (rc == 1) {
        return -EEXIST;
    }
    ext2_node_nlink_set(n, n->nlink + 1);
    n->unlinked = 0;
    ext2_stamp(n, T_CTIME);
    rc = ext2_inode_store(em, n);
    if (rc != 0) {
        ext2_node_nlink_set(n, n->nlink - 1);
        n->unlinked = n->nlink == 0;
        return rc;
    }
    rc = ext2_dir_add(em, d, name, n, DIR_BACK, &room);
    bcache_order_end();
    if (rc != 0) {
        ext2_node_nlink_set(n, n->nlink - 1);
        n->unlinked = n->nlink == 0;
        return rc;
    }
    if (!first) {
        ext2_name_mark(em, &em->linked_at);
    }
    n->linkable = 0;
    ext2_stamp(d, T_MTIME | T_CTIME);
    (void)ext2_inode_times_later(em, d);
    return 0;
}

/**
 * The `link` of `vfs_ops`: a new name `name` in `dir` for the file `node`:
 * the count raised first, after a drain of the batch when it holds the
 * file, then the name written, which on a mount that writes back waits in
 * the cache for the count (`ext2_inode_commit`), so that a stop between
 * leaves a count one too high, which is a count repair; then the
 * directory's times. A failure to write the name lowers the count again in
 * memory, which the file's mark has its next store write.
 * The batch is drained first. The caller holds the directory's lock and
 * the file's, which this takes again. 0, -EPERM for a directory, -ENOENT
 * for a removed directory or a file with no name left, -EMLINK at 65000
 * links, -ENAMETOOLONG, -EEXIST, -EROFS, -ENOSPC, or -errno.
 */
int ext2_link(struct vfs_mount *mnt, void *dir, const char *name, void *node)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct ext2_node *n = node;
    int rc;

    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    if ((n->mode & S_IFMT_) == S_IFDIR_) {
        return -EPERM;
    }
    if (d->unlinked) {
        return -ENOENT;
    }
    if (k_strlen(name) > EXT2_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    ext2_node_lock(n);
    rc = link_add(em, d, name, n);
    if (rc == 0) {
        n->parent_hint = d->ino;
    }
    ext2_node_unlock(n);
    return rc;
}

/**
 * The `symlink` of `vfs_ops`: a link `name` in `dir` to `target`. A target
 * shorter than 60 bytes is kept in the inode's pointer words, and a longer one
 * in a block of its own, written first (`ext2_shared_block_new`); then the
 * inode, then the entry, then the directory's times. On a mount that writes
 * back the inode waits in the cache for the target's block and the entry for
 * the inode (`ext2_inode_commit`). A failure to add the entry frees the inode;
 * a failure to store the times is not the call's, since the entry names the
 * inode, as in `ext2_create`. The batch is drained first. The caller holds the
 * directory's lock, and the link's is held until it is named. 0, -ENOENT for a
 * removed directory, -ENAMETOOLONG for a name past 255 bytes or for a target
 * that is empty or of a block or more, -EEXIST, -EROFS, -ENOSPC, -ENOMEM, or
 * -errno.
 */
int ext2_symlink(struct vfs_mount *mnt, void *dir, const char *name, const char *target)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct ext2_node *n;
    struct ext2_room room;
    uint32_t tlen = (uint32_t)k_strlen(target);
    int rc;

    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    if (d->unlinked) {
        return -ENOENT;
    }
    if (k_strlen(name) > EXT2_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    if (tlen == 0 || tlen >= em->block_size) {
        return -ENAMETOOLONG;
    }
    rc = ext2_dir_find_room(em, d, name, (uint32_t)k_strlen(name), &room);
    if (rc < 0) {
        return rc;
    }
    if (rc == 1) {
        return -EEXIST;
    }
    rc = inode_new(em, d, S_IFLNK_ | 0777u, 0, &n);
    if (rc != 0) {
        return rc;
    }
    if (tlen < EXT2_FAST_LINK) {
        uint32_t i;

        for (i = 0; i < tlen; i++) {
            EXT2_NODE_SET(n, block[i / 4],
                          n->block[i / 4] | (uint32_t)(uint8_t)target[i] << ((i % 4) * 8));
        }
        n->fast_target = 1;
    } else {
        uint32_t b;
        int fresh;

        rc = ext2_map_alloc(em, n, 0, &b, &fresh);
        if (rc == 0) {
            rc = ext2_shared_block_new(em, (uint64_t)b * em->block_size, target, tlen, DIR_ORDER);
        }
    }
    if (rc == 0) {
        ext2_node_size_set(n, tlen);
        rc = ext2_inode_store(em, n);
    }
    if (rc == 0) {
        rc = ext2_dir_add(em, d, name, n, DIR_BACK, &room);
    }
    bcache_order_end();
    if (rc != 0) {
        inode_abandon(em, n);
        return rc;
    }
    ext2_stamp(d, T_MTIME | T_CTIME);
    (void)ext2_inode_times_later(em, d);
    ext2_node_unlock(n);
    ext2_node_unhold(em, n);
    return 0;
}

/**
 * Whether the rename of node `n` from directory `od` over `victim` in
 * directory `nd`, `victim` NULL for a new name, may go on, decided before
 * either node's lock is taken: 0; -EISDIR or -ENOTDIR for a directory and
 * a file; -EINVAL for a directory moved below itself; -ENOTEMPTY for a
 * victim directory above `od`, which holds it; or the errors of `is_below`.
 *
 * The VFS leaves a node unlocked in the last two cases, since a directory
 * above the other one would be locked after its descendant, so they are
 * found here first, by walks up `..` under the mount's rename lock. A
 * file's or a directory's type does not change while it is held.
 */
static int rename_check(struct ext2_mount *em, struct ext2_node *od, struct ext2_node *nd,
                        struct ext2_node *n, struct ext2_node *victim)
{
    int is_dir = (n->mode & S_IFMT_) == S_IFDIR_;
    int below, rc;

    if (victim) {
        int victim_dir = (victim->mode & S_IFMT_) == S_IFDIR_;

        if (victim_dir && !is_dir) {
            return -EISDIR;
        }
        if (!victim_dir && is_dir) {
            return -ENOTDIR;
        }
    }
    if (!is_dir || od == nd) {
        return 0;
    }
    rc = is_below(em, nd->ino, n->ino, &below);
    if (rc != 0 || below) {
        return rc != 0 ? rc : -EINVAL;
    }
    if (victim) {
        rc = is_below(em, od->ino, victim->ino, &below);
        if (rc != 0 || below) {
            return rc != 0 ? rc : -ENOTEMPTY;
        }
    }
    return 0;
}

/* The two names of one `ext2_rename`, each with its directory. */
struct ext2_rename_names {
    struct ext2_mount *em;
    struct ext2_node *od;
    const char *oldname;
    struct ext2_node *nd;
    const char *newname;
};

/**
 * The rename of directory `n` from `r->oldname` in `r->od` to `r->newname`
 * in `r->nd`, over the empty directory `victim` at `nsc`, `nat` and `nprev`
 * when it is not NULL, for `ext2_rename`, whose caller holds every lock:
 * `n`'s change time stored, as Linux's `ext2_rename` marks the moved inode,
 * the victim removed as rmdir removes it, the new parent's count lowered
 * for the victim's `..`, then the new entry, after the whole path to it
 * (`ext2_path_commit`), then, when the parents differ, the new parent's count
 * raised and ordered before what follows (`ext2_inode_commit`) and `..`
 * rewritten, then the old entry removed and the old parent's count lowered
 * when the parents differ. So a stop leaves no count below its names, and
 * of two names both in the tree from the root, where the check at the next
 * mount keeps the one its `..` bears out (`check_extra`). The new entry waits
 * for `n`'s part of the table block (`ext2_name_settle`), which the store has
 * just changed, so the disk is flushed before the entry: a removal of the same
 * name by an operation before, from another block of `nd`, which may still be
 * in the disk's own cache, is on the medium first. Else a loss of power could
 * leave both entries, and a lookup find the old one and `n` no more. A file's
 * rename has this from its raised count. Within one parent the count falls by
 * one, for the victim; between two, the new parent's is unchanged with a victim
 * and the old parent's falls by one, as Linux's `ext2_rename` leaves `new_dir`
 * with a target and drops `old_dir` (fs/ext2/namei.c:354-396). A failed store
 * of a count or of times after an entry change is on the device fails nothing:
 * the node keeps its mark, which its next store settles. 0, -ENOENT, -EMLINK
 * when the parents differ, there is no victim and the new parent's count would
 * pass 65000, as Linux tests it only when the new name is no directory
 * (fs/namei.c:5090-5093), or -errno.
 */
static int rename_dir(const struct ext2_rename_names *r, struct ext2_node *n,
                      struct ext2_node *victim, const struct ext2_scan *nsc, uint32_t nat,
                      uint32_t nprev)
{
    struct ext2_mount *em = r->em;
    struct ext2_node *od = r->od;
    struct ext2_node *nd = r->nd;
    struct ext2_scan osc;
    uint32_t oat, oprev;
    int rc;

    if (od != nd && !victim && nd->nlink >= 65000) {
        return -EMLINK;
    }
    ext2_stamp(n, T_CTIME);
    rc = ext2_inode_store(em, n);
    if (rc != 0) {
        return rc;
    }
    if (victim) {
        rc = ext2_removal_settle(em, victim->ino);
        rc = rc != 0 ? rc : ext2_dir_remove_at(em, nd, nat, nprev, nsc, 0);
        if (rc != 0) {
            return rc;
        }
        ext2_node_nlink_set(victim, 0);
        victim->unlinked = 1;
        dir_lose_parent(em, nd, 1);
        (void)child_unlinked(em, victim);
    }
    rc = od != nd ? ext2_path_commit(em, nd) : 0;
    if (rc == 0) {
        rc = ext2_dir_add(em, nd, r->newname, n, DIR_ORDER, NULL);
    }
    if (rc != 0) {
        return rc;
    }
    if (od != nd) {
        ext2_node_nlink_set(nd, nd->nlink + 1);
        ext2_stamp(nd, T_MTIME | T_CTIME);
        rc = ext2_inode_store(em, nd);
        if (rc == 0) {
            rc = ext2_inode_commit(em, nd);
        }
        if (rc == 0) {
            rc = ext2_dir_set_dotdot(em, n, nd->ino);
        }
        if (rc != 0) {
            ext2_node_nlink_set(nd, nd->nlink - 1);
            return rc;
        }
    }
    rc = ext2_dir_find(em, od, r->oldname, &oat, &oprev, &osc);
    if (rc <= 0) {
        return rc < 0 ? rc : -ENOENT;
    }
    rc = ext2_dir_remove_at(em, od, oat, oprev, &osc, 0);
    if (rc == 0) {
        dir_lose_parent(em, od, od != nd);
    }
    return rc;
}

/**
 * Order the operation's later changes after the block of directory `d` that
 * its last entry went into (`add_from`), as DIR_ORDER would have at the add
 * (`ext2_dir_commit`): for a rename's new name added with DIR_MOVE, before the
 * removal of an old name in another block. 0, or -errno.
 */
static int moved_order(struct ext2_mount *em, struct ext2_node *d)
{
    uint64_t off;
    int rc = ext2_dir_block_at(em, d, d->add_from, &off);

    return rc != 0 ? rc : ext2_dir_commit(em, off, 1, DIR_ORDER);
}

/**
 * The rename of file `n` from `r->oldname` in `r->od` to `r->newname` in
 * `r->nd`, over the file `victim` whose entry is `nsc` at `nat` when it is
 * not NULL, for `ext2_rename`, whose caller holds every lock: the count
 * raised and stored, the new entry written (`ext2_dir_add`) or the victim's
 * pointed at `n` (`ext2_dir_replace`) after it, the victim's count lowered as
 * unlink lowers it, the old entry removed and the count lowered again. The
 * old entry goes after the whole path of the new one (`ext2_path_commit`), and
 * a victim with other names loses this one after those (`ext2_links_commit`). A
 * rename to a free name of the same directory adds the new entry with no order
 * (DIR_MOVE): when it went into the old entry's block, the removal of a name
 * the device never had stays in the cache as an unlink's does
 * (`ext2_name_unwritten`), and the block's one write takes both changes; else
 * the new entry is ordered before the removal, as for a move between
 * directories. A failed store of a count or of times after an entry change is
 * on the device fails nothing: the node keeps its mark, which its next store
 * settles, so a rename whose entries both changed succeeds. 0,
 * -ENOENT, or -errno.
 */
static int rename_file(const struct ext2_rename_names *r, struct ext2_node *n,
                       struct ext2_node *victim, const struct ext2_scan *nsc, uint32_t nat)
{
    struct ext2_mount *em = r->em;
    struct ext2_node *od = r->od;
    struct ext2_node *nd = r->nd;
    struct ext2_scan osc;
    uint32_t oat, oprev;
    int move = !victim && od == nd;
    int together, rc;

    rc = victim ? ext2_links_commit(em, victim) : 0;
    if (rc != 0) {
        return rc;
    }
    ext2_node_nlink_set(n, n->nlink + 1);
    ext2_stamp(n, T_CTIME);
    rc = ext2_inode_store(em, n);
    if (rc != 0) {
        ext2_node_nlink_set(n, n->nlink - 1);
        return rc;
    }
    rc = victim ? ext2_dir_replace(em, nd, nat, nsc, n)
                : ext2_dir_add(em, nd, r->newname, n, move ? DIR_MOVE : DIR_ORDER, NULL);
    if (rc != 0) {
        ext2_node_nlink_set(n, n->nlink - 1);
        return rc;
    }
    if (victim) {
        child_drop_link(em, victim, 0);
    }
    rc = od != nd ? ext2_path_commit(em, nd) : 0;
    if (rc != 0) {
        return rc;
    }
    rc = ext2_dir_find(em, od, r->oldname, &oat, &oprev, &osc);
    if (rc <= 0) {
        return rc < 0 ? rc : -ENOENT;
    }
    together = move && oat >> em->block_shift == nd->add_from >> em->block_shift;
    if (move && !together) {
        rc = moved_order(em, nd);
        if (rc != 0) {
            return rc;
        }
    }
    rc = ext2_dir_remove_at(em, od, oat, oprev, &osc,
                            (victim || together) && od == nd && n->nlink == 2 ? n : NULL);
    if (rc != 0) {
        return rc;
    }
    ext2_node_nlink_set(n, n->nlink - 1);
    (void)ext2_inode_store(em, n);
    ext2_stamp(od, T_MTIME | T_CTIME);
    (void)ext2_inode_store(em, od);
    if (od != nd) {
        EXT2_NODE_SET(nd, mtime,
                      ext2_time_fit(nd, EXT2_MTIME_EXTRA + 4, od->mtime.sec, od->mtime.nsec));
        EXT2_NODE_SET(nd, ctime,
                      ext2_time_fit(nd, EXT2_CTIME_EXTRA + 4, od->mtime.sec, od->mtime.nsec));
        (void)ext2_inode_store(em, nd);
    }
    return 0;
}

/**
 * The `rename` of `vfs_ops`: `oldname` in `olddir` to `newname` in `newdir`,
 * either directory NULL for the root. The batch is drained first. The
 * caller holds both directories' locks, and for a move between two of them
 * the mount's rename lock, under which no directory changes its parent.
 *
 * The source's and the victim's nodes are those every holder shares, had
 * with the directories' locks held, so that each is the inode its entry
 * names. The cases the VFS leaves unlocked are refused first
 * (`rename_check`); then both are locked, the lower inode number first,
 * which takes again the locks the VFS took, and a victim directory is
 * checked empty under its own lock.
 *
 * A file: the count raised, the new entry written, the old entry removed,
 * the count lowered, so that the file has a name at every stop. A
 * destination file is replaced by rewriting its entry to the source's
 * inode, after which the victim loses a count and goes as an unlink's does.
 * A directory moves by a new entry, the new parent's count raised, its `..`
 * rewritten, the old entry removed and the old parent's count lowered; a
 * destination directory must be empty and goes first, as rmdir's does. The
 * old entry is found again before it is removed, since a removal in the
 * same directory may have moved it. Two names of one file change nothing.
 *
 * Returns 0; -ENOENT for a missing source or a removed destination
 * directory, which takes no entry; -EISDIR, -ENOTDIR, -ENOTEMPTY; -EINVAL
 * for a directory moved below itself, found by a walk up `..` before any
 * write; -EMLINK; -ENAMETOOLONG; -EROFS; -ENOSPC; -EIO, with nothing
 * written, when either directory, the inode moved or the one it replaces is
 * fenced (`n->fenced`); or -errno.
 */
int ext2_rename(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                const char *newname)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *od = olddir ? olddir : mnt->root;
    struct ext2_node *nd = newdir ? newdir : mnt->root;
    struct ext2_node *n, *victim = 0, *first, *second;
    struct ext2_rename_names names;
    struct ext2_scan osc, nsc;
    uint32_t oat, oprev, nat = 0, nprev = 0;
    int rc, have_new;

    names.em = em;
    names.od = od;
    names.oldname = oldname;
    names.nd = nd;
    names.newname = newname;
    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(od);
    ext2_assert_node_locked(nd);
    if (od != nd) {
        sleep_lock_assert(&mnt->rename, "ext2: a move between directories outside the rename lock");
    }
    if (k_strlen(newname) > EXT2_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    if (nd->unlinked) {
        return -ENOENT;
    }
    if (od->fenced || nd->fenced) {
        return -EIO;
    }
    rc = ext2_dir_find(em, od, oldname, &oat, &oprev, &osc);
    if (rc <= 0) {
        return rc < 0 ? rc : -ENOENT;
    }
    have_new = ext2_dir_find(em, nd, newname, &nat, &nprev, &nsc);
    if (have_new < 0) {
        return have_new;
    }
    if (have_new && nsc.ino == osc.ino) {
        return 0;
    }
    n = ext2_node_for(em, osc.ino, &rc);
    if (!n) {
        return rc == -ESTALE ? ext2_stale(em, osc.ino) : rc;
    }
    if (have_new) {
        victim = ext2_node_for(em, nsc.ino, &rc);
        if (!victim) {
            ext2_put(mnt, n);
            return rc == -ESTALE ? ext2_stale(em, nsc.ino) : rc;
        }
    }
    rc = rename_check(em, od, nd, n, victim);
    if (rc == 0) {
        first = victim && victim->ino < n->ino ? victim : n;
        second = first == n ? victim : n;
        ext2_node_lock(first);
        if (second) {
            ext2_node_lock(second);
        }
        if (n->fenced || (victim && victim->fenced)) {
            rc = -EIO;
        } else if (victim && (victim->mode & S_IFMT_) == S_IFDIR_) {
            int empty;

            rc = ext2_dir_is_empty(em, victim, &empty);
            if (rc == 0 && !empty) {
                rc = -ENOTEMPTY;
            }
        }
        if (rc == 0 && (n->mode & S_IFMT_) == S_IFDIR_) {
            ext2_dir_moved(em);
            rc = rename_dir(&names, n, victim, &nsc, nat, nprev);
            ext2_dir_moved(em);
        } else if (rc == 0) {
            rc = rename_file(&names, n, victim, &nsc, nat);
            if (rc == 0) {
                n->parent_hint = nd->ino;
            }
        }
        if (second) {
            ext2_node_unlock(second);
        }
        ext2_node_unlock(first);
    }
    if (victim) {
        ext2_put(mnt, victim);
    }
    ext2_put(mnt, n);
    return rc;
}
