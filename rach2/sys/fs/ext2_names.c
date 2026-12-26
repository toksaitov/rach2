/*
 * ext2_names.c: the operations on ext2's names: create, mknod, unlink, mkdir,
 * rmdir, link, rename, and symbolic links made and read.
 */

#include "ext2_internal.h"
#include "ext4_htree.h"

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

/* An inode that an operation makes for a new name, from `new_ready` on. */
struct ext2_new {
    struct ext2_node *n; /* its node, locked, held once and in no hash yet */
    uint32_t mode;       /* its type and permission bits, less the umask */
    struct posix_acl_new acls;
    struct ext2_tx tx; /* the operation's handle, from `new_begin` to `new_end` */
};

/*
 * The most blocks each operation changes, which its handle asks room for on a
 * volume with a journal; none releases a block of metadata. Each block counts
 * once, however often it changes.
 */
#define NAME_ROOM (EXT2_DIR_ADD_ROOM + 1) /* a name in a directory, and the directory's inode */
#define NEW_ROOM \
    (4 + EXT2_ORPHAN_ROOM) /* a new inode, its group's bitmaps and descriptor, its note */
#define ACLS_ROOM 4        /* its attribute block, with bitmap and descriptor, and the superblock */
#define DATA_ROOM 3        /* its first block, with bitmap and descriptor */
#define LOSE_ROOM (1 + EXT2_ORPHAN_ROOM) /* an inode that loses or gets a name, and its note */
#define EDIT_ROOM 2 /* an entry changed in place or removed, and the directory's inode */

#define CREATE_ROOM   (NAME_ROOM + NEW_ROOM + ACLS_ROOM)
#define MKDIR_ROOM    (CREATE_ROOM + DATA_ROOM)
#define SYMLINK_ROOM  (NAME_ROOM + NEW_ROOM + DATA_ROOM)
#define TMPFILE_ROOM  (NEW_ROOM + ACLS_ROOM)
#define LINK_ROOM     (NAME_ROOM + LOSE_ROOM)
#define UNLINK_ROOM   (EDIT_ROOM + LOSE_ROOM)
#define RENAME_ROOM   (NAME_ROOM + EDIT_ROOM + 2 + LOSE_ROOM) /* 2: the inode moved, its `..` */
#define WHITEOUT_ROOM (NEW_ROOM + ACLS_ROOM)                  /* beside RENAME_ROOM */
#define EXCHANGE_ROOM (2 * EDIT_ROOM + 4) /* 4: each inode moved, and its `..` */

/* The two largest are within what a mount asks the cache for, with the two
 * descriptors and the commit block of a log with blocks of 1 KiB. */
typedef char names_fit_a_call
    [RENAME_ROOM + WHITEOUT_ROOM + 3 <= EXT2_LOG_CALL && MKDIR_ROOM + 3 <= EXT2_LOG_CALL ? 1 : -1];

/**
 * End the handle `tx` of a change of names in directory `d`, whose lock the
 * caller holds, with `d` stored if it is not yet: one that grew for a name a
 * later step then failed to give has new blocks, which the commit would mark as
 * taken and leave to nobody. On a strict mount it waits until the change is on
 * the medium, which is safe under the nodes' locks, since a commit takes none.
 * A commit that fails stops the mount and is no answer of the call, whose
 * change is made by then, as Linux's `ext4_unlink` leaves the answer of
 * `ext4_journal_stop`.
 */
static void names_tx_end(struct ext2_mount *em, struct ext2_tx *tx, struct ext2_node *d)
{
    int waits = tx->em != 0 && ext2_em_strict(em);

    if (tx->em && ext2_node_owes(d)) {
        (void)ext2_inode_store(em, d);
    }
    if (waits) {
        ext2_tx_note(em, d, 1);
    }
    ext2_tx_end(tx);
    if (waits) {
        (void)ext2_tx_wait(em, d->datasync_tid);
    }
}

/** Read the table block of node `n`, on a volume with a journal and before the
 * handle that will store `n`, so that a block the disk does not give stops the
 * operation with nothing changed, as the reservation of an inode does in Linux
 * (`ext4_reserve_inode_write`); a store that met it would leave the commit half
 * of the change. 0, or -errno. */
static int slot_ready(struct ext2_mount *em, const struct ext2_node *n)
{
    uint8_t mode[2];

    return em->journal ? ext2_read_bytes(em, READ_SLOT, n->ino, ext2_inode_offset(em, n->ino), mode,
                                         sizeof(mode))
                       : 0;
}

/** Store node `n`, whose lock the caller holds, after a change of its names,
 * and note the caller's handle for its `fsync`. A store that fails keeps the
 * node's mark, which its next store settles, at its last put at the latest. */
static void name_store(struct ext2_mount *em, struct ext2_node *n)
{
    (void)ext2_inode_store(em, n);
    ext2_tx_note(em, n, 0);
}

/**
 * Get ready to make an inode of mode `mode`, the type's bits among them, in
 * the directory `dir`, whose lock the caller holds, into `*w`: the ACLs it
 * takes from `dir` and its mode fitted to them, or less the umask
 * (`ext2_acl_inherit`); its node, locked; and what its allocation reads,
 * fetched. All of it is before the caller's handle, which waits for no node's
 * lock and for no read of the disk it can spare.
 *
 * The node is locked at subclass 4, below the published nodes the VFS holds,
 * and before anyone can find it, so nobody can hold its lock, and the caller
 * keeps it until the inode has a directory entry, as Linux's
 * `insert_inode_locked` puts an inode in the hash I_NEW (fs/inode.c:1802). So
 * the caller, an admitted writer, never waits for it: a sync that found the
 * inode first could hold the lock and sleep at the gate of a remount that
 * waits for the caller (`ext2_em_enter_node`). 0, for `new_make` or `new_drop`
 * to go on; or -ENOMEM or an error of the ACL's read, with nothing in `*w`.
 */
static int new_ready(struct ext2_mount *em, struct ext2_node *dir, uint32_t mode,
                     struct ext2_new *w)
{
    uint32_t g = (dir->ino - 1) / em->ipg;
    int rc;

    w->mode = mode;
    rc = ext2_acl_inherit(em, dir, &w->mode, &w->acls);
    w->n = rc == 0 ? ext2_node_make(em) : 0;
    if (rc == 0 && !w->n) {
        klog(KLOG_WARN, "ext2", "node: no memory");
        rc = -ENOMEM;
    }
    if (rc != 0) {
        posix_acl_new_free(&w->acls);
        return rc;
    }
    sleep_lock_subclass(4);
    ext2_node_lock(w->n);
    sleep_lock_subclass(0);
    ext2_block_fetch(em, ext2_gd_place(em, g, EXT2_INODE_BITMAP) * em->block_size);
    ext2_gd_fetch(em, g);
    return 0;
}

/** Give up what `new_ready` left in `*w`, which no inode was made for. */
static void new_drop(struct ext2_new *w)
{
    posix_acl_new_free(&w->acls);
    ext2_node_unlock(w->n);
    kfree(w->n);
    w->n = 0;
}

/** Give the new inode `n`, which will have blocks, an empty extent tree on a
 * volume of ext4, as Linux's `__ext4_new_inode` does. */
static void new_tree(const struct ext2_mount *em, struct ext2_node *n)
{
    if (em->journal && (em->incompat & EXT4_INCOMPAT_EXTENTS)) {
        ext4_extent_init(n);
    }
}

/**
 * Make the inode that `new_ready` left in `*w`, in the directory `dir`:
 * allocated and written initialised, in the caller's handle on a volume with a
 * journal. The caller stores its ACLs (`ext2_acl_init`) and names it. Its owner
 * is the caller's effective uid, and its group the caller's effective gid, or
 * the directory's when the directory is setgid, which then passes the bit on to
 * a new directory, as Linux's `inode_init_owner` does. Its link count is 2 for
 * a directory and 1 otherwise.
 *
 * With `store` the inode is written whole over zeros; without, its slot is
 * written zeroed, for a caller that stores the inode once it has the rest,
 * and the node keeps its mark (`ext2_node_dirty`) until then.
 * Either way the slot's old bytes are gone, since a freed inode's slot
 * keeps what it had and the encoder writes only the fields this driver
 * keeps. The node is made before a group's lock, whose holder should not
 * wait on the heap, and is published N_LOADING under it, so that no gap
 * lets another caller see the number with no node; it goes N_LIVE once
 * written. The parent's group's inode bitmap and descriptor were fetched
 * before the lock, and a search that meets another group's that the cache
 * lacks, or a block another process holds, lets the lock go, fetches it or
 * waits for it and starts again, PLAN_TRIES times before it reads under
 * the lock, so that the holder waits on the disk only for a block evicted
 * again. 0, -ENOSPC, -ENOMEM, or -errno; a failure frees the inode and leaves
 * nothing in `*w`.
 */
static int new_make(struct ext2_mount *em, const struct ext2_node *dir, int store,
                    struct ext2_new *w)
{
    int is_dir = (w->mode & S_IFMT_) == S_IFDIR_;
    struct ext2_node *n = w->n;
    uint64_t missed;
    int tries, rc;

    for (tries = 0;; tries++) {
        ext2_plan_begin(em, tries);
        rc = ext2_inode_alloc(em, dir->ino, is_dir, n);
        missed = ext2_plan_end(em);
        if (rc != -EAGAIN) {
            break;
        }
        ext2_volume_fetch(em, missed);
    }
    if (rc != 0 && n->ino == 0) {
        new_drop(w);
        return rc;
    }
    if (rc == 0) {
        EXT2_NODE_SET(n, uid, current_proc ? current_fsuid() : 0);
        EXT2_NODE_SET(n, gid, current_proc ? current_fsgid() : 0);
        if (dir->mode & S_ISGID_) {
            EXT2_NODE_SET(n, gid, dir->gid);
            w->mode |= is_dir ? S_ISGID_ : 0;
        }
        EXT2_NODE_SET(n, mode, w->mode);
        ext2_node_nlink_set(n, is_dir ? 2 : 1);
        EXT2_NODE_SET(n, extra_isize, em->new_extra);
        n->acl_absent = 1;
        ext2_stamp(n, T_ATIME | T_MTIME | T_CTIME);
        if (ext2_extra_has(n, EXT2_CRTIME + 4)) {
            EXT2_NODE_SET(n, crtime,
                          ext2_time_fit(n, EXT2_CRTIME_EXTRA + 4, n->ctime.sec, n->ctime.nsec));
        }
        EXT2_NODE_SET(n, generation, ext2_generation_next(em));
        if (is_dir || (w->mode & S_IFMT_) == S_IFREG_) {
            new_tree(em, n);
        }
        rc = store ? ext2_inode_write(em, n, 1, WRITE_THROUGH)
                   : ext2_slot_clear(em, n->ino, 0, WRITE_THROUGH);
        if (rc != 0) {
            ext2_inode_bit_free(em, n->ino, is_dir);
        }
    }
    if (rc != 0) {
        posix_acl_new_free(&w->acls);
        ext2_node_unlock(n);
        w->n = 0;
    }
    ext2_node_settle(em, n, rc);
    return rc;
}

/** `new_ready`, then the handle `w->tx` with room for `room` blocks, then
 * `new_make`: 0 with the inode made and the handle open, for `new_end`; or
 * -errno with neither. */
static int new_begin(struct ext2_mount *em, struct ext2_node *dir, uint32_t mode, int store,
                     uint32_t room, struct ext2_new *w)
{
    int rc = new_ready(em, dir, mode, w);

    if (rc != 0) {
        return rc;
    }
    rc = ext2_tx_begin(em, &w->tx, room, 0);
    if (rc != 0) {
        new_drop(w);
        return rc;
    }
    rc = new_make(em, dir, store, w);
    if (rc != 0) {
        ext2_tx_end(&w->tx);
    }
    return rc;
}

/**
 * Give up the new inode `n`, whose lock the caller holds and which an operation
 * on names made and could not name, before any entry names it: its link count 0
 * and `unlinked` set in memory, which no store needs without a journal, since
 * nothing names it. Its last put frees it (`node_free`), as Linux's `out_fail`
 * drops the count and lets `iput` free the inode (fs/ext2/namei.c:157-266). A
 * free that fails is logged there and leaves an orphan for e2fsck; the reader
 * reported the fault it met, and a failed write is recorded as one. With a
 * journal the last put comes after the caller's handle, and a stop may come
 * between them, so the inode is noted as an orphan and stored in the handle, as
 * `ext4_create` does (fs/ext4/namei.c:2788).
 */
static void new_abandon(struct ext2_mount *em, struct ext2_node *n)
{
    ext2_node_nlink_set(n, 0);
    ext2_node_unlinked_set(n, 1);
    if (em->journal) {
        (void)ext2_orphan_add(em, n);
        name_store(em, n);
    }
}

/**
 * End the operation in directory `d` that made the inode of `*w` with `rc` for
 * its answer: the inode given up when that is an error (`new_abandon`), the
 * handle ended, and the node's lock let go. With an error the caller's hold,
 * the only one, goes too, which frees the inode at once or, under the caller's
 * file locks, at the end of the operation. Returns `rc`.
 */
static int new_end(struct ext2_mount *em, struct ext2_node *d, struct ext2_new *w, int rc)
{
    struct ext2_node *n = w->n;

    if (rc != 0) {
        new_abandon(em, n);
    } else {
        ext2_tx_note(em, n, 1);
    }
    names_tx_end(em, &w->tx, d);
    ext2_node_unlock(n);
    if (rc != 0) {
        ext2_put(em->mnt, n);
    }
    return rc;
}

/** Give back the lock and the hold of a node that `child_take` gave, or that
 * `admit_remove` locked. */
void ext2_child_give(struct ext2_mount *em, struct ext2_node *c)
{
    ext2_node_unlock(c);
    ext2_put(em->mnt, c);
}

/**
 * The node of inode `ino`, which an entry of a directory whose lock the
 * caller holds names, held and locked, into `*out`: the one node every
 * holder of the inode shares (`ext2_node_for`), never a copy, so that a change
 * made here is the one an open file sees. The VFS locks the node of the
 * name in unlink, rmdir and rename before it calls the type, and this takes
 * that lock again by depth. An overlay that removes a name here does not
 * (`ovl_remove_real`), and this takes the lock when it is free. The caller is
 * admitted, so a lock another process has is not waited for (`em_enter`): the
 * answer is then 1 with the node held in `*held`, for `admit_remove` to lock
 * and to ask again. It passes the node it locked in `*held`, and the lock and
 * the hold it has on that one are given back here, so that a node nobody else
 * uses has one hold, the caller's (`ext2_node_claim`). The caller has no handle
 * open yet, since a commit waits for every open one and another holder of this
 * lock may wait for the commit. 0, 1, or the errors of `ext2_node_for`, a freed
 * inode reported as damage (`ext2_stale`), since the caller holds the lock
 * of the directory that names it, or -EIO with nothing held for a fenced
 * node (`c->fenced`), whose entry stays and whose inode is neither stored
 * nor freed, for e2fsck.
 */
static int child_take(struct ext2_mount *em, uint32_t ino, struct ext2_node **held,
                      struct ext2_node **out)
{
    int rc, mine;
    struct ext2_node *c = ext2_node_for(em, ino, &rc), *locked = *held;

    if (!c) {
        return rc == -ESTALE ? ext2_stale(em, ino) : rc;
    }
    mine = sleep_lock_held(&c->lock);
    if (mine) {
        ext2_node_lock(c);
    } else {
        mine = sleep_lock_try_seen(&c->lock);
    }
    *held = mine ? 0 : c;
    if (locked) {
        ext2_child_give(em, locked);
    }
    if (!mine) {
        return 1;
    }
    if (c->fenced) {
        ext2_node_unlock(c);
        ext2_put(em->mnt, c);
        return -EIO;
    }
    *out = c;
    return 0;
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
    ext2_node_unlinked_set(c, 1);
    return ext2_node_claim(c) ? ext2_release_inode(em, c) : ext2_inode_store(em, c);
}

/**
 * Put the removal of a name of directory `d`, whose lock the caller holds, on
 * the medium when a store that was to follow it `failed`, on a mount that
 * writes back: the node keeps its mark, and its next store comes when the
 * operation and its orders have ended, so that a lower count or a cleared inode
 * could otherwise reach the medium ahead of the removal. One kept back is
 * written first (`ext2_removal_settle`). A failure here is a failed write's or
 * flush's, after which the mount writes nothing.
 */
static void removal_secure(struct ext2_mount *em, const struct ext2_node *d, int failed)
{
    if (failed && !ext2_em_strict(em) && ext2_removal_settle(em, d->ino) == 0) {
        (void)bcache_flush(em->dev);
    }
}

/**
 * Lower the link count of node `c`, whose lock the caller holds and one of
 * whose names a change of an entry on the device has just removed: the
 * inode freed, or stored with its count of 0, when no name is left
 * (`child_unlinked`), and otherwise stored with its change time. The
 * operation has happened once the entry is gone, so nothing here fails it,
 * as Linux's `ext2_unlink` answers for the entry alone (fs/ext2/namei.c:
 * 284-287): a store that fails keeps the node's mark, which its next store
 * settles, at its last put at the latest, and for which the caller puts the
 * removal on the medium (`removal_secure`), and a free that fails is made
 * again at the last put, which logs one that fails there. Either failure
 * was reported where it arose or is a device's. An inode with no name left
 * goes once the removals of its other names are written, which may have been
 * kept back (`ext2_removals_commit`), but where `follows` says that its table
 * block waits for them all and its free for that (`ext2_free_follows`).
 *
 * The store of a file the file-write batch holds is left to a drain
 * (`ext2_writeback_keeps`), which may come once the operation and its orders
 * have ended, so that the lower count could reach the medium ahead of the
 * removal. The batch is therefore drained first, and the store here follows the
 * removal as any other does; `c`'s lock keeps it out of the batch until then.
 * When that drain fails the disk is flushed, which puts the removal on the
 * medium: for such a file it is on the device by now.
 */
static void child_drop_link(struct ext2_mount *em, struct ext2_node *c, int follows)
{
    if (ext2_writeback_keeps(em, c) && ext2_writeback_drain(em) != 0) {
        (void)bcache_flush(em->dev);
    }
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

/* The most links of an inode, as Linux's EXT4_LINK_MAX. */
#define LINK_MOST 65000u

/** Whether directory `d` takes no more subdirectories: it has as many links as
 * an inode may, unless the volume has `dir_nlink` and `d` is indexed, when a
 * count of 1 stands for more than that, as Linux's EXT4_DIR_LINK_MAX says. */
static int dir_full(const struct ext2_mount *em, const struct ext2_node *d)
{
    return d->nlink >= LINK_MOST &&
           !((em->ro_compat & EXT2_RO_DIR_NLINK) && (d->flags & EXT2_INDEX_FL));
}

/** Raise the link count of directory `d`, which is not full (`dir_full`), for
 * the `..` of a new subdirectory. A count past the most becomes 1 and stays so,
 * as in Linux's `ext4_inc_count`: nobody counts such a directory any more. */
static void dir_gains(struct ext2_node *d)
{
    ext2_node_nlink_set(d, d->nlink == 1 || d->nlink >= LINK_MOST ? 1 : d->nlink + 1);
}

/** Lower the link count of directory `d`, which has lost a subdirectory. It
 * stays above 1, and a count of 1 stays, as in Linux's `ext4_dec_count`. */
static void dir_loses(struct ext2_node *d)
{
    if (d->nlink > 2) {
        ext2_node_nlink_set(d, d->nlink - 1);
    }
}

/**
 * Lower the link count of directory `d`, one of whose subdirectories a
 * change of an entry on the device has just removed or moved away, when
 * `lose` is set (`dir_loses`), and store `d` with its times. The
 * entry is gone, so a failed store fails nothing: it keeps `d`'s mark, which
 * its next store settles, at its last put at the latest; the failure was
 * reported where it arose or is a device's.
 */
static void dir_lose_parent(struct ext2_mount *em, struct ext2_node *d, int lose)
{
    if (lose) {
        dir_loses(d);
    }
    ext2_stamp(d, T_MTIME | T_CTIME);
    (void)ext2_inode_store(em, d);
}

/**
 * Take a name from node `n`, whose lock the caller holds and whose entry is
 * gone in the caller's handle, on a volume with a journal: a directory's count
 * becomes 0, and any other's falls by one. An inode with no name left is noted
 * as an orphan in the same handle, so that a stop before its last put leaves it
 * to the next mount. That put frees it, in handles of its own and under no
 * directory's lock (`ext2_release_inode`). A note that fails is reported where
 * it arose and leaves a deleted inode for e2fsck.
 */
static void name_lost(struct ext2_mount *em, struct ext2_node *n)
{
    int is_dir = (n->mode & S_IFMT_) == S_IFDIR_;

    ext2_node_nlink_set(n, is_dir || n->nlink == 0 ? 0 : n->nlink - 1);
    ext2_stamp(n, T_CTIME);
    if (n->nlink == 0) {
        ext2_node_unlinked_set(n, 1);
        (void)ext2_orphan_add(em, n);
    }
    name_store(em, n);
}

/**
 * Remove the entry `sc` at byte `at` of `d`, whose predecessor is at `prev`,
 * and with it a name of `n`, on a volume with a journal, in one handle: the
 * entry, the directory's times and, for a directory `n`, its count, and `n`'s
 * own (`name_lost`). For `ext2_unlink` and `ext2_rmdir`, which hold both locks
 * and have made their checks. 0, or -errno with nothing changed.
 */
static int remove_logged(struct ext2_mount *em, struct ext2_node *d, struct ext2_node *n,
                         uint32_t at, uint32_t prev, const struct ext2_scan *sc)
{
    struct ext2_tx tx;
    int rc = slot_ready(em, d);

    rc = rc == 0 ? slot_ready(em, n) : rc;
    rc = rc == 0 ? ext2_tx_begin(em, &tx, UNLINK_ROOM, 0) : rc;
    if (rc != 0) {
        return rc;
    }
    rc = ext2_dir_remove_at(em, d, at, prev, sc, 0);
    if (rc == 0) {
        dir_lose_parent(em, d, (n->mode & S_IFMT_) == S_IFDIR_);
        name_lost(em, n);
    }
    names_tx_end(em, &tx, d);
    return rc;
}

/**
 * Look in directory `d`, whose lock the caller holds, for a place for the new
 * name `name` into `*room` (`ext2_dir_find_room`), and get ready to store `d`
 * (`slot_ready`). 0; -EROFS, -ENOENT for a
 * removed directory, -ENAMETOOLONG, -EEXIST, or -errno.
 */
static int name_room(struct vfs_mount *mnt, struct ext2_node *d, const char *name,
                     struct ext2_room *room)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    int rc = ext2_assert_writable(mnt, em);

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
    rc = ext2_dir_find_room(em, d, name, (uint32_t)k_strlen(name), room);
    return rc == 1 ? -EEXIST : rc == 0 ? slot_ready(em, d) : rc;
}

/** Store the times of directory `d` in the cache, after an entry of it has
 * named a new inode. The entry is there, so a failure fails nothing. */
static void dir_named(struct ext2_mount *em, struct ext2_node *d)
{
    ext2_stamp(d, T_MTIME | T_CTIME);
    (void)ext2_inode_times_later(em, d);
}

/**
 * The `create` of `vfs_ops`: a new regular file `name` in `dir`, the root for
 * NULL, with the permission bits of `mode`: the inode allocated and written
 * whole (`new_begin`), then the ACLs it takes from `dir`, then the entry
 * that names it, then the directory's times into the
 * cache. On a mount that writes back the entry's block waits in the cache
 * for the inode's (`ext2_inode_commit`), and the call writes nothing to the
 * device unless the directory grows through a pointer block (`dir_grow`). With
 * a journal all of it is in one handle. A
 * failure to add the entry frees the inode (`new_end`); a failure to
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
    struct ext2_room room;
    struct ext2_new w;
    int rc;

    rc = name_room(mnt, d, name, &room);
    if (rc != 0) {
        return rc;
    }
    rc = new_begin(em, d, S_IFREG_ | (mode & 07777u), 1, CREATE_ROOM, &w);
    if (rc != 0) {
        return rc;
    }
    rc = ext2_acl_init(mnt, w.n, &w.acls);
    if (rc == 0) {
        rc = ext2_dir_add(em, d, name, w.n, DIR_BACK, &room);
    }
    bcache_order_end();
    if (rc == 0) {
        dir_named(em, d);
        w.n->parent_hint = d->ino;
        *node = w.n;
    }
    return new_end(em, d, &w, rc);
}

/**
 * The `tmpfile` of `vfs_ops`: a new regular file with no name on the volume
 * of `dir`, the root for NULL, as O_TMPFILE makes it and Linux's
 * `ext2_tmpfile` does: the inode allocated and written whole, then its link
 * count dropped to 0 and stored, then the ACLs it takes from `dir`,
 * so that it is freed at its last put, or
 * after a crash by e2fsck, which finds an inode in use that no entry names.
 * With a journal the handle that makes it notes it as an orphan, which the next
 * mount ends. No entry names it, so nothing is ordered after its table block
 * (`ext2_inode_commit`) until `ext2_link` gives it a name.
 * A `linkable` file may be named by `ext2_link`, once. The caller holds the
 * directory's lock. 0 with the node held, -ENOENT for a removed directory,
 * -EROFS, -ENOSPC, -ENOMEM, or -errno.
 */
int ext2_tmpfile(struct vfs_mount *mnt, void *dir, uint32_t mode, int linkable, void **node)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct ext2_new w;
    int rc;

    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    if (d->unlinked) {
        return -ENOENT;
    }
    rc = new_begin(em, d, S_IFREG_ | (mode & 07777u), 1, TMPFILE_ROOM, &w);
    if (rc != 0) {
        return rc;
    }
    ext2_node_nlink_set(w.n, 0);
    ext2_node_unlinked_set(w.n, 1);
    rc = ext2_orphan_add(em, w.n);
    if (rc == 0) {
        rc = ext2_inode_store(em, w.n);
    }
    if (rc == 0) {
        rc = ext2_acl_init(mnt, w.n, &w.acls);
    } else {
        posix_acl_new_free(&w.acls);
    }
    if (rc == 0) {
        w.n->linkable = linkable;
        *node = w.n;
    }
    return new_end(em, d, &w, rc);
}

/**
 * The `mknod` of `vfs_ops`: a FIFO, a socket or a device node `name` in
 * `dir`, in the order `create` keeps: the inode's bit, then the ACLs it takes
 * from `dir` and the inode written whole, then the entry
 * that names it, which on a mount that writes back
 * waits in the cache for the inode, then the directory's times; with a journal
 * in one handle. A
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
    struct ext2_room room;
    struct ext2_new w;
    uint32_t type = mode & S_IFMT_;
    int rc;

    if (type != S_IFIFO_ && type != S_IFSOCK_ && type != S_IFCHR_ && type != S_IFBLK_) {
        return -EINVAL;
    }
    rc = name_room(mnt, d, name, &room);
    if (rc != 0) {
        return rc;
    }
    rc = new_begin(em, d, type | (mode & 07777u), 0, CREATE_ROOM, &w);
    if (rc != 0) {
        return rc;
    }
    if (type == S_IFCHR_ || type == S_IFBLK_) {
        uint32_t major = (rdev >> 8) & 0xFFFu;
        uint32_t minor = (rdev & 0xFFu) | ((rdev >> 12) & 0xFFF00u);

        if (major < 256 && minor < 256) {
            EXT2_NODE_SET(w.n, block[0], (major << 8) | minor);
        } else {
            EXT2_NODE_SET(w.n, block[1],
                          (minor & 0xFFu) | (major << 8) | ((minor & 0xFFF00u) << 12));
        }
    }
    rc = ext2_acl_init(mnt, w.n, &w.acls);
    if (rc == 0) {
        rc = ext2_inode_store(em, w.n);
    }
    if (rc == 0) {
        rc = ext2_dir_add(em, d, name, w.n, DIR_BACK, &room);
    }
    bcache_order_end();
    if (rc == 0) {
        dir_named(em, d);
        w.n->parent_hint = d->ino;
        *node = w.n;
    }
    return new_end(em, d, &w, rc);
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
 * the free may follow it (`ext2_free_follows`), but for a file the file-write
 * batch holds, which is drained before the count falls. Once the entry is gone
 * the call has happened, and a failed store of the times or of the count fails
 * nothing (`child_drop_link`); that of the count has the removal put on the
 * medium (`removal_secure`). A strict mount drains the batch first. With a
 * journal none of this order is needed: `remove_logged` makes all the changes
 * in one handle, and the inode goes at its last put. The caller holds the
 * directory's lock. 0, 1 with nothing changed and the inode's node in `*held`
 * for the caller to lock (`child_take`), -ENOENT, -EISDIR, -EROFS, or -errno.
 */
int ext2_unlink(struct vfs_mount *mnt, void *dir, const char *name, struct ext2_node **held)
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
    rc = child_take(em, sc.ino, held, &n);
    if (rc != 0) {
        return rc;
    }
    if (em->journal) {
        rc = (n->mode & S_IFMT_) == S_IFDIR_ ? -EISDIR : remove_logged(em, d, n, at, prev, &sc);
        ext2_child_give(em, n);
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
        removal_secure(em, d, n->unstored);
    }
    ext2_child_give(em, n);
    return rc;
}

/** Give the new directory `n`, whose parent is inode `parent`, its first block
 * with `.` and `..` on a volume without a journal, where the cache writes the
 * block before the inode that will name it (DIR_ORDER). The caller sets the
 * size. 0 or -errno. */
static int first_block(struct ext2_mount *em, struct ext2_node *n, uint32_t parent)
{
    uint32_t b;
    uint8_t head[24];
    int fresh, rc = ext2_map_alloc(em, n, 0, &b, &fresh);

    if (rc != 0) {
        return rc;
    }
    ext2_dir_changed(n);
    k_memset(head, 0, sizeof(head));
    LE32_PUT(head, n->ino);
    LE16_PUT(head + 4, 12);
    head[6] = 1;
    head[7] = (em->incompat & EXT2_INCOMPAT_FILETYPE) ? 2 : 0;
    head[8] = '.';
    LE32_PUT(head + 12, parent);
    LE16_PUT(head + 16, em->block_size - 12);
    head[18] = 2;
    head[19] = head[7];
    head[20] = '.';
    head[21] = '.';
    rc = ext2_shared_block_new(em, (uint64_t)b * em->block_size, head, 24, DIR_ORDER);
    if (rc == 0) {
        ext2_dir_block_note(em, (uint64_t)b * em->block_size);
    }
    return rc;
}

/**
 * The `mkdir` of `vfs_ops`: a new directory `name` in `dir`, with the
 * permission bits of `mode` and the ACLs it takes from `dir`, stored first
 * (`ext2_acl_init`). Its block is written with `.` and `..`, then the
 * parent's raised count, then its inode with a count of two, and the
 * parent's entry last; a stop before the inode leaves a set bit with nothing
 * behind it. On a mount that writes back the same order is kept in the
 * cache, without a write before the call returns: the new inode waits for
 * the block, the parent's entry for the inode (`first_block`,
 * `ext2_inode_commit`), where Linux's `ext2_make_empty` writes both
 * (fs/ext2/dir.c:650 in Linux 6.12.115), and the new inode for the parent's
 * raised count, since e2fsck counts its `..` once it is live, named or not;
 * Linux writes that count after the entry (`ext2_mkdir` raises it before
 * `ext2_add_link`, whose `ext2_handle_dirsync` ends in
 * `sync_inode_metadata`). So a stop leaves the count above the names rather
 * than below them. With a journal the block is a directory's as any other,
 * with its checksum (`ext2_dir_make`).
 * A failure frees the new inode (`new_end`), and lowers the parent's
 * count again in memory when the entry was not written, which the parent's
 * mark has its next store write, with a journal at the end of the same handle
 * (`names_tx_end`). The batch is drained first. The
 * caller holds the parent's lock, and the new directory's is held until it is
 * named. 0, -ENOENT for a removed parent, -EEXIST, -EMLINK for a parent with
 * 65000 links (`dir_full`), -ENAMETOOLONG, -EROFS, -ENOSPC, -ENOMEM, or -errno.
 */
int ext2_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct ext2_room room;
    struct ext2_new w;
    uint32_t links;
    int rc;

    rc = name_room(mnt, d, name, &room);
    if (rc != 0) {
        return rc;
    }
    if (dir_full(em, d)) {
        return -EMLINK;
    }
    rc = new_begin(em, d, S_IFDIR_ | (mode & 07777u), 0, MKDIR_ROOM, &w);
    if (rc != 0) {
        return rc;
    }
    rc = ext2_acl_init(mnt, w.n, &w.acls);
    if (rc == 0) {
        rc = em->journal ? ext2_dir_make(em, w.n, d->ino) : first_block(em, w.n, d->ino);
    }
    if (rc == 0) {
        links = d->nlink;
        dir_gains(d);
        ext2_stamp(d, T_MTIME | T_CTIME);
        rc = ext2_inode_store(em, d);
        if (rc == 0) {
            rc = ext2_inode_commit(em, d);
        }
        if (rc == 0) {
            ext2_node_size_set(w.n, em->block_size);
            rc = ext2_inode_store(em, w.n);
        }
        if (rc == 0) {
            rc = ext2_newdir_add(em, w.n->ino, ~(uint64_t)0);
        }
        if (rc == 0) {
            rc = ext2_dir_add(em, d, name, w.n, DIR_BACK, &room);
        }
        if (rc != 0) {
            ext2_node_nlink_set(d, links);
        }
    }
    bcache_order_end();
    rc = new_end(em, d, &w, rc);
    if (rc == 0) {
        ext2_node_unhold(em, w.n);
    }
    return rc;
}

/**
 * Whether directory `n`, whose lock the caller holds, may lose the name an
 * rmdir or a rename over it takes: 0; -ENOTEMPTY; -EIO for one that a failed
 * rename left with two names, since the removal of one would free it under the
 * other; or the errors of `ext2_dir_is_empty`. The count of an empty directory
 * tells of the second name (`rename_twice`), and is believed on a volume marked
 * for a check alone, where e2fsck takes one name away.
 */
static int dir_removable(struct ext2_mount *em, const struct ext2_node *n)
{
    int empty, rc = ext2_dir_is_empty(em, n, &empty);

    if (rc != 0 || !empty) {
        return rc != 0 ? rc : -ENOTEMPTY;
    }
    return n->nlink > 2 && (em->state & EXT2_ERROR_FS) ? -EIO : 0;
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
 * `child_unlinked`, `removal_secure`). A name the device has never had goes in
 * the cache alone (`ext2_dir_remove_new`), and the removal of any other is kept
 * back there where the free may follow it (`ext2_free_follows`), once the
 * removals kept back from the directory itself are written. A strict mount
 * drains the batch first. With a journal `remove_logged` makes the changes in
 * one handle, and the inode goes at its last put. The caller holds the parent's
 * lock. 0, 1 with nothing changed and the directory's node in `*held` for the
 * caller to lock (`child_take`), -ENOENT, -ENOTDIR, -ENOTEMPTY, -EROFS, -EIO
 * for a directory with two names (`dir_removable`), or -errno.
 */
int ext2_rmdir(struct vfs_mount *mnt, void *dir, const char *name, struct ext2_node **held)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct ext2_node *c = 0;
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
    rc = child_take(em, sc.ino, held, &c);
    if (rc != 0) {
        return rc;
    }
    rc = (c->mode & S_IFMT_) != S_IFDIR_ ? -ENOTDIR : dir_removable(em, c);
    if (rc == 0 && em->journal) {
        rc = remove_logged(em, d, c, at, prev, &sc);
        ext2_child_give(em, c);
        return rc;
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
        ext2_node_unlinked_set(c, 1);
        dir_lose_parent(em, d, 1);
        (void)child_unlinked(em, c);
        removal_secure(em, d, d->unstored || c->unstored);
    }
    ext2_child_give(em, c);
    return rc;
}

/**
 * Give file `n` the name `name` in directory `d`, whose locks `ext2_link` holds
 * and where it has found the place `room` for it, in its handle: the count
 * raised and stored, then the name written, then the directory's times, whose
 * failed store, once the name is there, fails nothing and keeps the directory's
 * mark. A file with no name that `ext2_tmpfile` made linkable is an orphan no
 * more and stops being linkable, as Linux's `vfs_link` clears I_LINKABLE. A
 * failure to write the name lowers the count again in memory, which the file's
 * mark has its next store write, and with a journal in the same handle, whose
 * commit takes what the handle leaves. 0, or -errno.
 */
static int link_add(struct ext2_mount *em, struct ext2_node *d, const char *name,
                    struct ext2_node *n, const struct ext2_room *room)
{
    int first = n->nlink == 0;
    int rc;

    ext2_node_nlink_set(n, n->nlink + 1);
    ext2_node_unlinked_set(n, 0);
    ext2_stamp(n, T_CTIME);
    rc = first ? ext2_orphan_del(em, n) : 0;
    if (rc == 0) {
        rc = ext2_inode_store(em, n);
    }
    if (rc == 0) {
        rc = ext2_dir_add(em, d, name, n, DIR_BACK, room);
        bcache_order_end();
    }
    if (rc != 0) {
        ext2_node_nlink_set(n, n->nlink - 1);
        ext2_node_unlinked_set(n, first);
        if (em->journal) {
            if (first) {
                (void)ext2_orphan_add(em, n);
            }
            name_store(em, n);
        }
        return rc;
    }
    if (!first) {
        ext2_link_mark(em);
    }
    n->linkable = 0;
    n->parent_hint = d->ino;
    ext2_tx_note(em, n, 0);
    dir_named(em, d);
    return 0;
}

/**
 * The `link` of `vfs_ops`: a new name `name` in `dir` for the file `node`: the
 * count raised first, after a drain of the batch when it holds the file, then
 * the name written, which on a mount that writes back waits in the cache for
 * the count (`ext2_inode_commit`), so that a stop between leaves a count one
 * too high, which is a count repair; then the directory's times (`link_add`),
 * with a journal in one handle. The batch is drained first. The first name of a
 * file made without one takes the file's note as an orphan away, so whatever a
 * failed truncation left past its end is cut before (`ext2_orphan_cut`). The
 * caller holds the directory's lock and the file's, which this takes again,
 * before the handle. 0, -EPERM for a directory, -ENOENT for a removed directory
 * or a file with no name left, -EMLINK at 65000 links, -ENAMETOOLONG, -EEXIST,
 * -EROFS, -ENOSPC, or -errno.
 */
int ext2_link(struct vfs_mount *mnt, void *dir, const char *name, void *node)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct ext2_node *n = node;
    struct ext2_room room;
    struct ext2_tx tx;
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
    if ((n->unlinked || n->nlink == 0) && !(n->linkable && n->nlink == 0)) {
        rc = -ENOENT;
    } else if (n->nlink >= LINK_MOST) {
        rc = -EMLINK;
    } else {
        rc = name_room(mnt, d, name, &room);
    }
    if (rc == 0 && em->journal && n->nlink == 0) {
        rc = ext2_orphan_cut(em, n);
    }
    rc = rc == 0 ? slot_ready(em, n) : rc;
    if (rc == 0) {
        rc = ext2_tx_begin(em, &tx, LINK_ROOM, 0);
    }
    if (rc == 0) {
        rc = link_add(em, d, name, n, &room);
        names_tx_end(em, &tx, d);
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
 * the inode (`ext2_inode_commit`), and with a journal all of it is in one
 * handle, whose transaction logs the target's block as metadata, as Linux's
 * `ext4_init_symlink_block` does. A failure to add the entry frees the inode;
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
    struct ext2_room room;
    struct ext2_new w;
    uint32_t tlen = (uint32_t)k_strlen(target);
    int rc;

    if (tlen == 0 || tlen >= em->block_size) {
        return -ENAMETOOLONG;
    }
    rc = name_room(mnt, d, name, &room);
    if (rc != 0) {
        return rc;
    }
    rc = new_begin(em, d, S_IFLNK_ | 0777u, 0, SYMLINK_ROOM, &w);
    if (rc != 0) {
        return rc;
    }
    if (tlen < EXT2_FAST_LINK) {
        uint32_t i;

        for (i = 0; i < tlen; i++) {
            EXT2_NODE_SET(w.n, block[i / 4],
                          w.n->block[i / 4] | (uint32_t)(uint8_t)target[i] << ((i % 4) * 8));
        }
        w.n->fast_target = 1;
    } else {
        struct ext2_run run;

        new_tree(em, w.n);
        rc = ext2_map(em, w.n, 0, 1, EXT2_MAP_TAKE, &run);
        if (rc == 0) {
            rc = ext2_shared_block_new(em, run.phys * em->block_size, target, tlen, DIR_ORDER);
        }
    }
    if (rc == 0) {
        ext2_node_size_set(w.n, tlen);
        rc = ext2_inode_store(em, w.n);
    }
    if (rc == 0) {
        rc = ext2_dir_add(em, d, name, w.n, DIR_BACK, &room);
    }
    bcache_order_end();
    if (rc == 0) {
        dir_named(em, d);
    }
    rc = new_end(em, d, &w, rc);
    if (rc == 0) {
        ext2_node_unhold(em, w.n);
    }
    return rc;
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

/* The two names of one rename, each with its directory, and what
 * `rename_find` found under them. */
struct ext2_rename_names {
    struct ext2_mount *em;
    struct ext2_node *od;
    const char *oldname;
    struct ext2_node *nd;
    const char *newname;
    struct ext2_node *n;       /* the node the old name names, held */
    struct ext2_node *victim;  /* and the new one's, held, or NULL for a free name */
    struct ext2_scan osc, nsc; /* their entries */
    uint32_t oat, oprev;       /* the bytes of their directories where these are */
    uint32_t nat, nprev;
    uint64_t ooff, noff; /* and the bytes of the volume, asked before a name changes, so
                          * that what takes a change back asks no map */
};

/** Report to the mount's policy that a rename which failed left inode `ino` as
 * `what` says, with two names, with a wrong parent or without a name, so that a
 * check of the volume mends it. */
static void rename_left(struct ext2_mount *em, uint32_t ino, const char *what)
{
    klog(KLOG_CRIT, "ext2", "inode %d: a failed rename left it %s", (int)ino, what);
    ext2_mark_error(em);
}

/** Whether node `n` is a directory. */
static int is_dir_node(const struct ext2_node *n)
{
    return (n->mode & S_IFMT_) == S_IFDIR_;
}

/** Report that a rename which failed left `n` with both names (`rename_left`),
 * once its count is raised for the second, in the caller's handle where there
 * is a journal, so that a removal of one leaves a file to the other, and a
 * directory has neither removed (`dir_removable`). */
static void rename_twice(struct ext2_mount *em, struct ext2_node *n)
{
    if (is_dir_node(n)) {
        dir_gains(n);
    } else {
        ext2_node_nlink_set(n, n->nlink + 1);
    }
    name_store(em, n);
    rename_left(em, n->ino, "with two names");
}

/**
 * Take back the new name that `rename_dir` gave directory `n`, after a failure
 * to take the old one, which stands where `rename_find` found it: `..` names
 * the old parent again when it was pointed at the new one, which `dots` tells,
 * then the new entry goes, after the old one and its path
 * (`ext2_path_commit`), and then the new parent's count falls, which was raised
 * for `n` when the parents differ. A failure here leaves both names and the
 * higher count, and is reported (`rename_twice`). The victim of the rename is
 * gone and stays so.
 */
static void rename_dir_back(const struct ext2_rename_names *r, struct ext2_node *n,
                            struct ext2_dots *dots)
{
    struct ext2_mount *em = r->em;
    struct ext2_scan sc;
    uint32_t at, prev;
    int rc;

    ext2_newdir_named(em, n->ino, r->od->ino, r->ooff >> em->cache_shift);
    rc = ext2_path_commit(em, n);
    if (rc == 0 && dots->off != 0) {
        rc = ext2_dir_set_dotdot(em, n, r->od->ino, dots);
    }
    if (rc == 0) {
        at = r->nd->add_from;
        rc = ext2_dir_find_from(em, r->nd, r->newname, &at, &prev, &sc);
        rc = rc > 0 ? ext2_dir_remove_at(em, r->nd, at, prev, &sc, 0) : -EIO;
    }
    if (rc != 0) {
        rename_twice(em, n);
        return;
    }
    dir_lose_parent(em, r->nd, r->od != r->nd);
    removal_secure(em, r->nd, r->nd->unstored);
}

/**
 * Before the old name of the rename `r` within one directory, at byte `oat` of
 * it, goes: put the new one, at byte `nat`, on the medium when both are in one
 * block (DIR_SURE), or else order its block before what follows, as DIR_ORDER
 * would have at the add (`ext2_dir_commit`), which DIR_MOVE does not. A disk
 * may write some of a block's sectors and not the others when its power goes,
 * and could so leave neither of the two names that one write changes, or two
 * writes with no flush between. A name in another directory has its order from
 * its writer. 0, or -errno.
 */
static int moved_first(const struct ext2_rename_names *r, uint32_t nat, uint32_t oat)
{
    int together = nat >> r->em->block_shift == oat >> r->em->block_shift;
    uint64_t off;
    int rc;

    if (r->od != r->nd) {
        return 0;
    }
    rc = ext2_dir_block_at(r->em, r->nd, nat, &off);
    return rc != 0 ? rc : ext2_dir_commit(r->em, off, 1, together ? DIR_SURE : DIR_ORDER);
}

/**
 * The rename of directory `n` from `r->oldname` in `r->od` to `r->newname` in
 * `r->nd`, over the empty directory `victim` at `nsc`, `nat` and `nprev` when
 * it is not NULL, for `ext2_rename`, whose caller holds every lock: `n`'s
 * change time stored, as Linux's `ext2_rename` marks the moved inode, the
 * victim removed as rmdir removes it, the new parent's count lowered for the
 * victim's `..`, then the new entry, after the whole path to it
 * (`ext2_path_commit`), then, when the parents differ, the new parent's count
 * raised and ordered before what follows (`ext2_inode_commit`) and `..`
 * rewritten, then the old entry removed and the old parent's count lowered when
 * the parents differ. So a stop leaves no count below its names, and of two
 * names both in the tree from the root, where the check at the next mount keeps
 * the one its `..` bears out (`check_extra`). The new entry waits for `n`'s
 * part of the table block (`ext2_name_settle`), which the store has just
 * changed, so the disk is flushed before the entry: a removal of the same name
 * by an operation before, from another block of `nd`, which may still be in the
 * disk's own cache, is on the medium first. Else a loss of power could leave
 * both entries, and a lookup find the old one and `n` no more. A file's rename
 * has this from its raised count. Within one parent the count falls by one, for
 * the victim; between two, the new parent's is unchanged with a victim and the
 * old parent's falls by one, as Linux's `ext2_rename` leaves `new_dir` with a
 * target and drops `old_dir` (fs/ext2/namei.c:354-396). A failed store of a
 * count or of times after an entry change is on the device fails nothing: the
 * node keeps its mark, which its next store settles, and the change goes on the
 * medium (`removal_secure`). Memory short fails nothing once the new entry is
 * written (`write_run`); a block that cannot be read may, and the new name is
 * then taken back (`rename_dir_back`). 0, -ENOENT, -EMLINK when the parents
 * differ, there is no victim and the new parent's count would pass 65000, as
 * Linux tests it only when the new name is no directory (fs/namei.c:5090-5093),
 * or -errno.
 */
static int rename_dir(const struct ext2_rename_names *r, struct ext2_node *n,
                      struct ext2_node *victim, const struct ext2_scan *nsc, uint32_t nat,
                      uint32_t nprev)
{
    struct ext2_mount *em = r->em;
    struct ext2_node *od = r->od;
    struct ext2_node *nd = r->nd;
    struct ext2_scan osc;
    struct ext2_dots dots = {0, 0};
    uint32_t oat = r->oat, oprev;
    int rc;

    if (od != nd && !victim && dir_full(em, nd)) {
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
        ext2_node_unlinked_set(victim, 1);
        dir_lose_parent(em, nd, 1);
        (void)child_unlinked(em, victim);
        removal_secure(em, nd, nd->unstored || victim->unstored);
    }
    rc = od != nd ? ext2_path_commit(em, nd) : 0;
    if (rc == 0) {
        rc = ext2_dir_add(em, nd, r->newname, n, od == nd ? DIR_MOVE : DIR_ORDER, NULL);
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
            rc = ext2_dir_set_dotdot(em, n, nd->ino, &dots);
        }
    }
    if (rc == 0) {
        rc = ext2_dir_find_from(em, od, r->oldname, &oat, &oprev, &osc);
        rc = rc > 0 ? moved_first(r, nd->add_from, oat) : rc < 0 ? rc : -ENOENT;
        rc = rc == 0 ? ext2_dir_remove_at(em, od, oat, oprev, &osc, 0) : rc;
    }
    if (rc != 0) {
        rename_dir_back(r, n, &dots);
        return rc;
    }
    dir_lose_parent(em, od, od != nd);
    removal_secure(em, od, od->unstored);
    return 0;
}

/**
 * Take the old name of `n`, the entry `osc` at `oat` behind the one at `oprev`,
 * out of the directory it was renamed in to a free name. In the new name's
 * block it goes with that in one write when the device has never had it
 * (`ext2_dir_remove_unhad`), since a part of that write takes no name from the
 * device; else the new name goes first (`moved_first`). 0, or -errno.
 */
static int moved_remove(const struct ext2_rename_names *r, struct ext2_node *n, uint32_t oat,
                        uint32_t oprev, const struct ext2_scan *osc)
{
    struct ext2_mount *em = r->em;
    struct ext2_node *d = r->nd;
    int together = oat >> em->block_shift == d->add_from >> em->block_shift;
    int rc = 1;

    if (together && n->nlink == 2) {
        rc = ext2_dir_remove_unhad(em, d, oat, oprev, osc, n);
    }
    if (rc != 1) {
        return rc;
    }
    rc = moved_first(r, d->add_from, oat);
    return rc == 0 ? ext2_dir_remove_at(em, d, oat, oprev, osc, NULL) : rc;
}

/**
 * The second half of `rename_file`, once `n` has its new name, which took the
 * place of `victim`'s when that is not NULL: the old name removed, after the
 * whole path of the new one (`ext2_path_commit`, `moved_remove`), the count
 * lowered and the times stored. `had` says whether the device may have had the
 * old name before the rename. 0; or -errno with both names there and a count
 * for both.
 */
static int rename_file_old(const struct ext2_rename_names *r, struct ext2_node *n,
                           const struct ext2_node *victim, int had)
{
    struct ext2_mount *em = r->em;
    struct ext2_node *od = r->od;
    struct ext2_node *nd = r->nd;
    struct ext2_scan osc;
    uint32_t oat = r->oat, oprev;
    int rc;

    rc = od != nd ? ext2_path_commit(em, nd) : 0;
    if (rc != 0) {
        return rc;
    }
    rc = ext2_dir_find_from(em, od, r->oldname, &oat, &oprev, &osc);
    if (rc <= 0) {
        return rc < 0 ? rc : -ENOENT;
    }
    if (!victim && od == nd) {
        rc = moved_remove(r, n, oat, oprev, &osc);
    } else {
        rc = victim && had ? moved_first(r, r->nat, oat) : 0;
        rc = rc == 0 ? ext2_dir_remove_at(em, od, oat, oprev, &osc,
                                          od == nd && n->nlink == 2 ? n : NULL)
                     : rc;
    }
    if (rc != 0) {
        return rc;
    }
    ext2_node_nlink_set(n, n->nlink - 1);
    (void)ext2_inode_store(em, n);
    removal_secure(em, od, n->unstored);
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
 * The rename of file `n` from `r->oldname` in `r->od` to `r->newname` in
 * `r->nd`, over the file `victim` whose entry is `r->nsc` when it is not NULL,
 * for `ext2_rename`, whose caller holds every lock: the count raised and
 * stored, the new entry written (`ext2_dir_add`) or the victim's pointed at `n`
 * (`ext2_dir_replace`) after it, the victim's count lowered as unlink lowers
 * it, the old entry removed and the count lowered again. The old entry goes
 * after the whole path of the new one (`ext2_path_commit`), and a victim with
 * other names loses this one after those (`ext2_links_commit`). A rename to a
 * free name of the same directory adds the new entry with no order (DIR_MOVE):
 * when it went into the old entry's block, the removal of a name the device
 * never had stays in the cache as an unlink's does (`ext2_dir_remove_unhad`),
 * and the block's one write takes both changes; else the new entry, or a
 * victim's pointed at `n`, goes before the removal, by a write of the block and
 * a flush when both are in one, or by an order (`moved_first`). A failed store
 * of a count or of times after an entry change is on the device fails nothing:
 * the node keeps its mark, which its next store settles, and for a count the
 * change goes on the medium (`removal_secure`), so a rename whose entries both
 * changed succeeds. One that cannot take the old name leaves both, as a `link`
 * does, and notes the new one as a link's (`ext2_link_mark`), so that the old
 * one is not removed before the medium has it. 0, -ENOENT, or -errno.
 */
static int rename_file(const struct ext2_rename_names *r, struct ext2_node *n,
                       struct ext2_node *victim)
{
    struct ext2_mount *em = r->em;
    struct ext2_node *nd = r->nd;
    int move = !victim && r->od == nd;
    int had = n->nlink != 1 || !ext2_name_noted(em, r->od, n);
    int rc;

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
    rc = victim ? ext2_dir_replace(em, nd, r->noff, &r->nsc, n)
                : ext2_dir_add(em, nd, r->newname, n, move ? DIR_MOVE : DIR_ORDER, NULL);
    if (rc != 0) {
        ext2_node_nlink_set(n, n->nlink - 1);
        return rc;
    }
    if (victim) {
        child_drop_link(em, victim, 0);
        removal_secure(em, nd, victim->unstored);
    }
    rc = rename_file_old(r, n, victim, had);
    if (rc != 0) {
        ext2_link_mark(em);
    }
    return rc;
}

/**
 * Take back the new name of `r->n`, which `rename_entries` gave it in the
 * caller's handle, after a failure to take the old one: the entry points at the
 * victim again or goes. The blocks it changes are the handle's already, so only
 * damage can stop it, or for a name that was free a block of the directory's
 * map that cannot be read. Then both names stay (`rename_twice`).
 */
static void rename_back(const struct ext2_rename_names *r)
{
    struct ext2_scan sc;
    uint32_t at, prev;
    int rc;

    if (r->victim) {
        rc = ext2_dir_replace(r->em, r->nd, r->noff, &r->nsc, r->victim);
    } else {
        at = r->nd->add_from;
        rc = ext2_dir_find_from(r->em, r->nd, r->newname, &at, &prev, &sc);
        rc = rc > 0 ? ext2_dir_remove_at(r->em, r->nd, at, prev, &sc, 0) : -EIO;
    }
    if (rc != 0) {
        rename_twice(r->em, r->n);
    }
}

/**
 * Change the entries of the rename `r` on a volume with a journal, in the
 * caller's handle: `..` of a directory that `moves` to another one, the new
 * name, added or taken from the victim, and the old one, removed or, for
 * `device`, pointed at that inode. The old entry is found again, since the new
 * one may have gone into its record. 0; or -errno with the entries as they
 * were.
 */
static int rename_entries(const struct ext2_rename_names *r, int moves, struct ext2_node *device)
{
    struct ext2_mount *em = r->em;
    struct ext2_dots dots = {0, 0};
    struct ext2_scan sc;
    uint32_t at, prev;
    uint64_t off;
    int rc = moves ? ext2_dir_set_dotdot(em, r->n, r->nd->ino, &dots) : 0;

    if (rc != 0) {
        return rc;
    }
    rc = r->victim ? ext2_dir_replace(em, r->nd, r->noff, &r->nsc, r->n)
                   : ext2_dir_add(em, r->nd, r->newname, r->n, DIR_BACK, NULL);
    if (rc == 0) {
        at = r->oat;
        rc = ext2_dir_find_from(em, r->od, r->oldname, &at, &prev, &sc);
        if (rc > 0 && device) {
            rc = ext2_dir_block_at(em, r->od, at, &off);
            rc = rc == 0 ? ext2_dir_replace(em, r->od, off, &sc, device) : rc;
        } else if (rc > 0) {
            rc = ext2_dir_remove_at(em, r->od, at, prev, &sc, 0);
        } else {
            rc = rc < 0 ? rc : ext2_dir_damaged(em, r->od->ino, "a renamed entry is gone");
        }
        if (rc != 0) {
            rename_back(r);
        }
    }
    if (rc != 0 && moves && ext2_dir_set_dotdot(em, r->n, r->od->ino, &dots) != 0) {
        rename_left(em, r->n->ino, "with a wrong '..'");
    }
    return rc;
}

/** The inodes of the rename `r`, whose entries have changed in the caller's
 * handle: the victim loses its name (`name_lost`), a directory's old parent
 * loses a subdirectory, and the new one gains it but for a victim's, as Linux's
 * `ext4_rename` counts them; and the times of all. */
static void rename_inodes(const struct ext2_rename_names *r)
{
    struct ext2_mount *em = r->em;
    int is_dir = is_dir_node(r->n), moves = is_dir && r->od != r->nd;

    if (r->victim) {
        name_lost(em, r->victim);
    }
    ext2_stamp(r->n, T_CTIME);
    name_store(em, r->n);
    if (moves && !r->victim) {
        dir_gains(r->nd);
    }
    dir_lose_parent(em, r->od, moves || (is_dir && r->victim));
    if (r->od != r->nd) {
        dir_lose_parent(em, r->nd, 0);
    }
}

/** `slot_ready` for the inodes of the rename or the exchange `r`. */
static int rename_ready(const struct ext2_rename_names *r)
{
    int rc = slot_ready(r->em, r->od);

    rc = rc == 0 && r->nd != r->od ? slot_ready(r->em, r->nd) : rc;
    rc = rc == 0 ? slot_ready(r->em, r->n) : rc;
    return rc == 0 && r->victim ? slot_ready(r->em, r->victim) : rc;
}

/**
 * The rename `r` on a volume with a journal, whose locks are all held, in one
 * handle, after Linux's `ext4_rename` (fs/ext4/namei.c:3768): the entries first
 * (`rename_entries`), since a full directory or volume stops them, then the
 * inodes (`rename_inodes`). With `whiteout` the old name goes to a new
 * character device of number 0:0 and mode 0 in the same handle, so that no stop
 * finds the name missing. The commit has all of it or nothing, so neither the
 * raised count of `rename_file` nor its orders are needed, and a directory
 * replaced keeps its name until the new one has it. 0, -EMLINK, or -errno with
 * nothing changed.
 */
static int rename_logged(const struct ext2_rename_names *r, int whiteout)
{
    struct ext2_mount *em = r->em;
    int moves = is_dir_node(r->n) && r->od != r->nd;
    struct ext2_new w;
    int rc;

    if (moves && !r->victim && dir_full(em, r->nd)) {
        return -EMLINK;
    }
    rc = rename_ready(r);
    if (rc != 0) {
        return rc;
    }
    if (!whiteout) {
        w.n = 0;
        rc = ext2_tx_begin(em, &w.tx, RENAME_ROOM, 0);
    } else {
        rc = new_begin(em, r->od, S_IFCHR_, 1, RENAME_ROOM + WHITEOUT_ROOM, &w);
    }
    if (rc != 0) {
        return rc;
    }
    rc = w.n ? ext2_acl_init(em->mnt, w.n, &w.acls) : 0;
    if (rc == 0) {
        rc = rename_entries(r, moves, w.n);
    }
    if (rc == 0) {
        rename_inodes(r);
    }
    if (!w.n) {
        names_tx_end(em, &w.tx, r->nd);
        return rc;
    }
    rc = new_end(em, r->nd, &w, rc);
    if (rc == 0) {
        ext2_node_unhold(em, w.n);
    }
    return rc;
}

/** Step `step` of the exchange `r`, or with `back` its undoing: 0 and 1 point
 * the `..` of either directory at its new parent, when the parents differ, at
 * `dots[step]`, and 2 and 3 the entry of either name at the other's inode. 0 or
 * -errno. */
static int exchange_step(const struct ext2_rename_names *r, struct ext2_dots *dots, int step,
                         int back)
{
    struct ext2_node *moved = step == 0 ? r->n : r->victim;
    struct ext2_node *to = (step == 0) != back ? r->nd : r->od;

    if (step >= 2) {
        return step == 2
                   ? ext2_dir_replace(r->em, r->nd, r->noff, &r->nsc, back ? r->victim : r->n)
                   : ext2_dir_replace(r->em, r->od, r->ooff, &r->osc, back ? r->n : r->victim);
    }
    if (r->od == r->nd || !is_dir_node(moved)) {
        return 0;
    }
    return ext2_dir_set_dotdot(r->em, moved, to->ino, &dots[step]);
}

/** Undo the steps of the exchange `r` before `step`, which failed, the last one
 * first. The blocks are the handle's and their places known, so that a stopped
 * journal or damage alone stops it, which is reported (`rename_left`): a wrong
 * `..`, or both names left to `r->n` (`rename_twice`) and none to the victim,
 * which keeps its count, so that e2fsck gives it a name in lost+found. */
static void exchange_back(const struct ext2_rename_names *r, struct ext2_dots *dots, int step)
{
    while (step-- > 0) {
        if (exchange_step(r, dots, step, 1) == 0) {
            continue;
        }
        if (step < 2) {
            rename_left(r->em, (step == 0 ? r->n : r->victim)->ino, "with a wrong '..'");
        } else {
            rename_twice(r->em, r->n);
            rename_left(r->em, r->victim->ino, "without a name");
        }
    }
}

/**
 * Point the entries of the exchange `r` at each other's inodes, in the caller's
 * handle, and `..` of each directory at its new parent when the parents differ
 * (`exchange_step`). 0; or -errno with everything pointed back
 * (`exchange_back`).
 */
static int exchange_entries(const struct ext2_rename_names *r)
{
    struct ext2_dots dots[2] = {{0, 0}, {0, 0}};
    int step, rc = 0;

    for (step = 0; step < 4; step++) {
        rc = exchange_step(r, dots, step, 0);
        if (rc != 0) {
            exchange_back(r, dots, step);
            break;
        }
    }
    return rc;
}

/**
 * Swap the inodes that the two names of `r` name, for RENAME_EXCHANGE on a
 * volume with a journal, in one handle, as Linux's `ext4_cross_rename`
 * (fs/ext4/namei.c:4032): the entries (`exchange_entries`), then the count of
 * each directory that gave a subdirectory for something else and of the one
 * that got it, and the times of all four. The caller holds every lock. 0,
 * -EMLINK for a parent that would have too many links (`dir_full`), or -errno
 * with nothing changed.
 */
static int exchange_logged(const struct ext2_rename_names *r)
{
    struct ext2_mount *em = r->em;
    struct ext2_node *gains = 0, *loses = 0;
    struct ext2_tx tx;
    int rc;

    if (r->od != r->nd && is_dir_node(r->n) != is_dir_node(r->victim)) {
        gains = is_dir_node(r->n) ? r->nd : r->od;
        loses = gains == r->nd ? r->od : r->nd;
        if (dir_full(em, gains)) {
            return -EMLINK;
        }
    }
    rc = rename_ready(r);
    rc = rc == 0 ? ext2_tx_begin(em, &tx, EXCHANGE_ROOM, 0) : rc;
    if (rc != 0) {
        return rc;
    }
    rc = exchange_entries(r);
    if (rc == 0) {
        if (gains) {
            dir_gains(gains);
        }
        ext2_stamp(r->n, T_CTIME);
        ext2_stamp(r->victim, T_CTIME);
        name_store(em, r->n);
        name_store(em, r->victim);
        dir_lose_parent(em, r->od, loses == r->od);
        if (r->od != r->nd) {
            dir_lose_parent(em, r->nd, loses == r->nd);
        }
    }
    names_tx_end(em, &tx, r->nd);
    return rc;
}

/**
 * Find what the two names of a rename name, for `rename_by`, into `*r`, whose
 * `n` and `victim` it holds, `n` NULL when there is nothing to do: the names
 * are two of one file. The caller holds both directories' locks, and for a move
 * between two of them the mount's rename lock, under which no directory changes
 * its parent. 0, or an error of `rename_by` with nothing held.
 */
static int rename_find(struct vfs_mount *mnt, struct ext2_rename_names *r)
{
    struct ext2_mount *em = r->em;
    int have_new, rc = ext2_assert_writable(mnt, em);

    r->n = r->victim = 0;
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(r->od);
    ext2_assert_node_locked(r->nd);
    if (r->od != r->nd) {
        sleep_lock_assert(&mnt->rename, "ext2: a move between directories outside the rename lock");
    }
    if (k_strlen(r->newname) > EXT2_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    if (r->nd->unlinked) {
        return -ENOENT;
    }
    if (r->od->fenced || r->nd->fenced) {
        return -EIO;
    }
    rc = ext2_dir_find(em, r->od, r->oldname, &r->oat, &r->oprev, &r->osc);
    if (rc <= 0) {
        return rc < 0 ? rc : -ENOENT;
    }
    r->nat = r->nprev = 0;
    r->noff = 0;
    have_new = ext2_dir_find(em, r->nd, r->newname, &r->nat, &r->nprev, &r->nsc);
    if (have_new < 0) {
        return have_new;
    }
    if (have_new && r->nsc.ino == r->osc.ino) {
        return 0;
    }
    rc = ext2_dir_block_at(em, r->od, r->oat, &r->ooff);
    if (rc == 0 && have_new) {
        rc = ext2_dir_block_at(em, r->nd, r->nat, &r->noff);
    }
    if (rc != 0) {
        return rc;
    }
    r->n = ext2_node_for(em, r->osc.ino, &rc);
    if (!r->n) {
        return rc == -ESTALE ? ext2_stale(em, r->osc.ino) : rc;
    }
    if (have_new) {
        r->victim = ext2_node_for(em, r->nsc.ino, &rc);
        if (!r->victim) {
            ext2_put(mnt, r->n);
            return rc == -ESTALE ? ext2_stale(em, r->nsc.ino) : rc;
        }
    }
    return 0;
}

/** Whether the exchange `r` may go on, decided before either node's lock is
 * taken, as `rename_check` decides a rename: 0; -ENOENT without a new name;
 * -EINVAL for a directory that would go below itself; or the errors of
 * `is_below`. */
static int exchange_check(const struct ext2_rename_names *r)
{
    int below = 0, rc = 0;

    if (!r->victim) {
        return -ENOENT;
    }
    if (r->od == r->nd) {
        return 0;
    }
    if (is_dir_node(r->n)) {
        rc = is_below(r->em, r->nd->ino, r->n->ino, &below);
    }
    if (rc == 0 && !below && is_dir_node(r->victim)) {
        rc = is_below(r->em, r->od->ino, r->victim->ino, &below);
    }
    return rc != 0 ? rc : below ? -EINVAL : 0;
}

/** The rename `r`, or with VFS_RENAME_EXCHANGE in `flags` the exchange, once
 * the locks of both nodes are held (`rename_by`). 0, or -errno. */
static int rename_locked(const struct ext2_rename_names *r, uint32_t flags)
{
    struct ext2_node *n = r->n, *victim = r->victim;
    int swap = (flags & VFS_RENAME_EXCHANGE) != 0, dirs, rc = 0;

    if (n->fenced || (victim && victim->fenced)) {
        return -EIO;
    }
    if (!swap && victim && is_dir_node(victim)) {
        rc = dir_removable(r->em, victim);
        if (rc != 0) {
            return rc;
        }
    }
    dirs = is_dir_node(n) || (swap && is_dir_node(victim));
    if (dirs) {
        ext2_dir_moved(r->em);
    }
    if (swap) {
        rc = exchange_logged(r);
    } else if (r->em->journal) {
        rc = rename_logged(r, (flags & VFS_RENAME_WHITEOUT) != 0);
    } else if (is_dir_node(n)) {
        rc = rename_dir(r, n, victim, &r->nsc, r->nat, r->nprev);
    } else {
        rc = rename_file(r, n, victim);
    }
    if (dirs) {
        ext2_dir_moved(r->em);
    }
    if (rc == 0 && !is_dir_node(n)) {
        n->parent_hint = r->nd->ino;
    }
    if (rc == 0 && swap && !is_dir_node(victim)) {
        victim->parent_hint = r->od->ino;
    }
    return rc;
}

/**
 * The rename of `ext2_rename`, or with `flags` that of `ext2_rename_flags`: the
 * nodes found, the cases the VFS leaves unlocked refused, both nodes locked,
 * the lower inode number first, which takes again the locks the VFS took, and
 * then the change (`rename_locked`), whose handle so opens after the last
 * node's lock. 0, or -errno.
 */
static int rename_by(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                     const char *newname, uint32_t flags)
{
    struct ext2_node *first, *second;
    struct ext2_rename_names r;
    int rc;

    r.em = ext2_em_of(mnt);
    r.od = olddir ? olddir : mnt->root;
    r.oldname = oldname;
    r.nd = newdir ? newdir : mnt->root;
    r.newname = newname;
    rc = rename_find(mnt, &r);
    if (rc != 0 || !r.n) {
        return rc;
    }
    rc = flags & VFS_RENAME_EXCHANGE ? exchange_check(&r)
                                     : rename_check(r.em, r.od, r.nd, r.n, r.victim);
    if (rc == 0) {
        first = r.victim && r.victim->ino < r.n->ino ? r.victim : r.n;
        second = first == r.n ? r.victim : r.n;
        ext2_node_lock(first);
        if (second) {
            ext2_node_lock(second);
        }
        rc = rename_locked(&r, flags);
        if (second) {
            ext2_node_unlock(second);
        }
        ext2_node_unlock(first);
    }
    if (r.victim) {
        ext2_put(mnt, r.victim);
    }
    ext2_put(mnt, r.n);
    return rc;
}

/**
 * Before a rename on a volume with a journal: have the file's data go to the
 * disk before a commit has the new name. Its fresh blocks are told to the
 * volume (`ext2_fresh_place`), and where the file is to replace another, its
 * pages get their blocks first, where stores through a mapping have none yet
 * (`ext2_data_place`), as Linux's `ext4_rename` sees to for both. With
 * VFS_RENAME_EXCHANGE in `flags` both files get a new name, so the fresh blocks
 * of both are told. The caller holds the locks `ext2_rename` wants, under which
 * neither name changes, and is not admitted yet.
 *
 * 0; or -errno when the blocks of a file are not told, with which the rename
 * fails before a name changes. Linux's goes on there, and a stop may then leave
 * neither the old file nor the new one. After any other failure the rename goes
 * on, as Linux's does: it looks the names up again itself, and a page that
 * could not be written is reported by the file's next `fsync`.
 */
int ext2_rename_place(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                      const char *newname, uint32_t flags)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    int swap = (flags & VFS_RENAME_EXCHANGE) != 0, rc = 0;
    void *n, *other = 0;

    if (!em->journal || k_strlen(newname) > EXT2_NAME_MAX) {
        return 0;
    }
    if (ext2_lookup(mnt, newdir, newname, &other) != 0) {
        other = 0;
    }
    if ((other || em->fresh) && ext2_lookup(mnt, olddir, oldname, &n) == 0) {
        if (other && !swap && n != other && (((struct ext2_node *)n)->mode & S_IFMT_) == S_IFREG_) {
            (void)ext2_data_place(em, n);
        }
        rc = ext2_fresh_place(em, n);
        ext2_put(mnt, n);
    }
    if (other) {
        rc = rc == 0 && swap ? ext2_fresh_place(em, other) : rc;
        ext2_put(mnt, other);
    }
    return rc;
}

/**
 * The `rename` of `vfs_ops`: `oldname` in `olddir` to `newname` in `newdir`,
 * either directory NULL for the root (`rename_by`). The batch is drained first.
 * The caller holds both directories' locks, and for a move between two of them
 * the mount's rename lock, under which no directory changes its parent.
 *
 * The source's and the victim's nodes are those every holder shares, had
 * with the directories' locks held, so that each is the inode its entry
 * names. The cases the VFS leaves unlocked are refused first
 * (`rename_check`); then both are locked, and a victim directory is
 * checked empty under its own lock. With a journal `rename_logged` does the
 * rest in one handle; without one it is done in an order that every stop may
 * cut.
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
 * fenced (`n->fenced`), or that one is a directory with two names
 * (`dir_removable`); or -errno.
 */
int ext2_rename(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                const char *newname)
{
    return rename_by(mnt, olddir, oldname, newdir, newname, 0);
}

/**
 * The `rename_flags` of `vfs_ops`: VFS_RENAME_EXCHANGE swaps what two names
 * name (`exchange_logged`), and VFS_RENAME_WHITEOUT renames and leaves a
 * whiteout at the old name (`rename_logged`), each in one handle. Without a
 * journal a stop could leave half of either, so both are -EINVAL there, before
 * anything is read, as Linux's ext2 answers them, and the mount says so before
 * it is asked (VFS_RENAMES_PLAIN). The caller holds the locks `ext2_rename`
 * wants. -EINVAL for any other flag, or for a directory that an exchange would
 * put below itself; -ENOENT for an exchange with a missing name; or as
 * `ext2_rename`.
 */
int ext2_rename_flags(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                      const char *newname, uint32_t flags)
{
    uint32_t whole = flags & (VFS_RENAME_EXCHANGE | VFS_RENAME_WHITEOUT);

    if (!ext2_em_of(mnt)->journal ||
        (whole != VFS_RENAME_EXCHANGE && whole != VFS_RENAME_WHITEOUT) ||
        (flags & ~whole & ~(whole == VFS_RENAME_WHITEOUT ? VFS_RENAME_NOREPLACE : 0u))) {
        return -EINVAL;
    }
    return rename_by(mnt, olddir, oldname, newdir, newname, flags);
}
