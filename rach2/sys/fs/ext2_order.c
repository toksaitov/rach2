/*
 * ext2_order.c: the order in which ext2's changes of names reach the disk on a
 * volume without a journal: new directories, removals, and the names that a
 * sync owes. With a journal the handle of the operation keeps its changes
 * together, and the calls here that keep an order do nothing.
 */

#include "ext2_internal.h"

/** Whether changes of names wait in the cache in the order this file keeps: on
 * a mount that writes back a volume without a journal. A strict mount writes
 * each change before the next, and a journal's commit has all the changes of an
 * operation or none (`ext2_tx_begin`), with those of every operation before
 * it. */
static int cache_orders(const struct ext2_mount *em)
{
    return !em->journal && !ext2_em_strict(em);
}

/**
 * Order a block of the volume after its write at the cache: the caller's
 * operation's later changes of inode tables and directories reach the
 * device only after block `blk` as it stands now (`bcache_order_after`),
 * and on a disk with a volatile cache the medium too. The operation does
 * not wait. When the cache keeps no more orders for the caller, or has no
 * memory for one, the block is written now, with what it waits for before
 * it (`bcache_sync_block_ordered`), and the disk's cache flushed, since the
 * later changes then keep no wait that would flush before them; that gives
 * the same order. 0, or the write's -errno, with the block still dirty, or
 * the flush's.
 */
static int order_after(struct ext2_mount *em, uint64_t blk)
{
    int rc = bcache_order_after(em->dev, blk);

    if (rc == 0) {
        return 0;
    }
    rc = bcache_sync_block_ordered(em->dev, blk);
    return rc != 0 ? rc : bcache_flush(em->dev);
}

/**
 * `order_after` for inode `ino`'s part of the table block that holds it
 * (`bcache_order_slot`): the operation's later changes wait for that part
 * alone. When the cache keeps no more orders for the caller, the part is
 * written now with the blocks it names before it (`bcache_sync_slot`), or
 * the whole block where the part cannot be written alone, and the disk's
 * cache flushed. 0, or the write's -errno, or the flush's.
 */
static int inode_order(struct ext2_mount *em, uint32_t ino)
{
    uint64_t blk = ext2_inode_offset(em, ino) >> em->cache_shift;
    int rc = bcache_order_slot(em->dev, blk, ino);

    if (rc == 0) {
        return 0;
    }
    rc = bcache_sync_slot(em->dev, blk, ino);
    if (rc == 1) {
        rc = bcache_sync_block_ordered(em->dev, blk);
    }
    return rc != 0 ? rc : bcache_flush(em->dev);
}

/**
 * Keep in order the change of bytes [off, off + len) of the volume, a
 * directory's entries, on a mount that writes back, as `how` says. A strict
 * mount wrote the bytes through already, and a journal has them in the caller's
 * handle. 0; -EROFS without a write once a
 * write on the device has failed, as a strict mount's next write is, so
 * that an operation in progress stops there; or a write's -errno, with the
 * block still dirty. Each failure is a failed write of the device, as is a
 * strict mount's of the entry itself, after which the mount writes nothing
 * more (`ext2_failed`): a caller that undoes in memory a count it raised and
 * stored before the entry changed leaves the cache, which a later sync may
 * write, with the raised count, which the names do not exceed.
 *
 * DIR_NOW writes the block to the device, after the blocks it waits for
 * (`bcache_sync_block_ordered`), as Linux's `ext2_handle_dirsync` writes a
 * directory's pages after every change of its entries (fs/ext2/dir.c:440-447,
 * called at 470, 557, 611 and 650 in Linux 6.12.115). The removal of an
 * inode's last name takes it where the free changes a block that carries no
 * order (`ext2_free_follows`), so that the name is on the device before the
 * inode is freed, gives up its blocks or is given to another file. The write
 * stays in the disk's own cache, and the operation's later changes of inode
 * tables and directories are ordered after it, so that the disk is flushed
 * before one of them is written and a loss of power never leaves the name on an
 * inode already cleared. `fsync`, `sync` and an unmount flush the rest. The
 * removal of any other name the device has takes DIR_ORDER (`removal_keep`):
 * only the inode's lower count or its free follows it, in its table block,
 * which carries orders.
 *
 * A name added takes DIR_ORDER when the operation's next step depends on
 * it in another block, as a rename's removal of the old name does, and
 * DIR_SURE when that step changes the same block: the cache writes the newest
 * state of a block in the place of an older one, and asks for no flush between
 * two writes of one block, while a disk may keep some of its sectors and lose
 * the others with its power. It takes DIR_BACK when it is
 * the last step that matters, as in a create: the entry then waits for the
 * inode it names (`order_after` in `ext2_inode_commit`), and nothing waits for
 * the entry. So a create returns without a write of the device, as on
 * Linux's ext4 driver, which Debian's kernel mounts ext2 with; Linux's own
 * ext2 waits for the directory there.
 */
int ext2_dir_commit(struct ext2_mount *em, uint64_t off, uint32_t len, int how)
{
    uint64_t blk = off >> em->cache_shift;
    uint64_t end = (off + len - 1) >> em->cache_shift;
    int rc = 0;

    if (!cache_orders(em)) {
        return 0;
    }
    if (em->dev->flags & BLOCK_WRITE_FAILED) {
        return -EROFS;
    }
    for (; rc == 0 && how != DIR_BACK && blk <= end; blk++) {
        rc = how == DIR_NOW || how == DIR_SURE ? bcache_sync_block_ordered(em->dev, blk) : 0;
        rc = rc == 0 && how != DIR_SURE ? order_after(em, blk) : rc;
    }
    return rc == 0 && how == DIR_SURE ? bcache_flush(em->dev) : rc;
}

/*
 * The names a removal leaves. An old name goes to the device at once (DIR_NOW)
 * or by any later write of its block (`removal_keep`), so the names that stay
 * must be on the medium before it, each directory of their paths included, or
 * a stop between leaves a file or a directory with no path to it. A rename to
 * another directory may put the new name below directories whose own names are
 * in the cache still, so a mount that writes back keeps a record of each
 * directory from its `mkdir` until the medium has its name (`struct
 * ext2_newdir`), and the removal of the old name is ordered after each on the
 * new path (`ext2_path_commit`), and a directory's new name too, so that the
 * check never meets one below a directory with no path, which it could not
 * choose against the old. Of a file with several names the mount keeps the mark
 * of the last `link` alone, and the removal of one first writes the directory
 * blocks dirty since before it (`ext2_links_commit`), which finds none once
 * they are written.
 */

/** Where the record of directory `ino` hangs in its chain, or the chain's
 * end. The caller holds `em->newdir_lock`. */
static struct ext2_newdir **newdir_link(struct ext2_mount *em, uint32_t ino)
{
    struct ext2_newdir **link = &em->newdirs[ino & (EXT2_NEWDIR_HASH - 1u)];

    while (*link && (*link)->ino != ino) {
        link = &(*link)->next;
    }
    return link;
}

/** Give back to the heap the records of the list `e`, off their chains. */
static void newdirs_reap(struct ext2_newdir *e)
{
    while (e) {
        struct ext2_newdir *next = e->next;

        kfree(e);
        e = next;
    }
}

/**
 * Drop the record of every directory whose name is on the medium, and of all
 * with `all`. A directory's path was in place before any name below it, so
 * one mark tells for every record, with no look at the directories above:
 * the mark of the oldest directory block the medium lacks
 * (`bcache_entry_pending`), read first, since it only grows. When it lacks
 * none, that holds for the marks counted before the look alone: another
 * processor may give a name or keep back a removal between the look and the
 * lock. The next sweep comes once the records left have doubled, so that each
 * costs a constant share of the sweeps. A record of removals kept back goes by
 * the same mark.
 */
static void newdirs_sweep(struct ext2_mount *em, int all)
{
    struct ext2_newdir *gone = 0;
    uint64_t blk, counted = bcache_marks();
    uint64_t pending = all ? 0 : bcache_entry_pending(em->dev, ~(uint64_t)0, &blk);
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    uint32_t i;

    pending = pending != 0 ? pending : counted + 1;
    for (i = 0; i < EXT2_NEWDIR_HASH; i++) {
        struct ext2_newdir **link = &em->newdirs[i];

        while (*link) {
            struct ext2_newdir *e = *link;
            uint64_t at = e->at > e->cut_at ? e->at : e->cut_at;

            if (all || (!e->cutting && at != ~(uint64_t)0 && at < pending)) {
                *link = e->next;
                e->next = gone;
                gone = e;
                em->newdir_count--;
            } else {
                link = &e->next;
            }
        }
    }
    em->newdir_sweep =
        em->newdir_count < EXT2_NEWDIR_SWEEP / 2 ? EXT2_NEWDIR_SWEEP : em->newdir_count * 2;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    newdirs_reap(gone);
}

/** Free the records of the mount's new directories, at its unmount. */
void ext2_newdirs_free(struct ext2_mount *em)
{
    newdirs_sweep(em, 1);
}

/** Record directory `ino`, which has no record: with `at` ~0 a new one, not
 * named yet, whose name `ext2_newdir_named` notes once it is written, and with
 * 0 one whose name the medium has. Nothing on a strict mount, which writes each
 * name through, and with a journal. 0, or -ENOMEM. */
int ext2_newdir_add(struct ext2_mount *em, uint32_t ino, uint64_t at)
{
    struct ext2_newdir *e, **link;
    uint32_t flags;
    int full;

    if (!cache_orders(em)) {
        return 0;
    }
    e = kzalloc(sizeof(*e));
    if (!e) {
        return -ENOMEM;
    }
    e->ino = ino;
    e->at = at;
    flags = spin_lock_irqsave(&em->newdir_lock);
    link = &em->newdirs[ino & (EXT2_NEWDIR_HASH - 1u)];
    e->next = *link;
    *link = e;
    full = ++em->newdir_count >= em->newdir_sweep;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    if (full) {
        newdirs_sweep(em, 0);
    }
    return 0;
}

/** Note that directory `ino`, when it has a record, is now named in directory
 * `dir` by an entry in the cache block `blk`, just written there, or there
 * still when a rename has failed. A renamed directory with no record needs
 * none: its old path is on the medium and goes after the new one. */
void ext2_newdir_named(struct ext2_mount *em, uint32_t ino, uint32_t dir, uint64_t blk)
{
    uint64_t at = bcache_marks();
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    struct ext2_newdir *e = *newdir_link(em, ino);

    if (e) {
        e->dir = dir;
        e->blk = (uint32_t)blk;
        e->at = at;
    }
    spin_unlock_irqrestore(&em->newdir_lock, flags);
}

/*
 * The removals kept back. The removal of a name of a file that keeps another,
 * and of the last name of a file or a directory whose free may follow it
 * (`ext2_free_follows`), waits in the cache, its block written once for all the
 * names removed from it, where a write for each made a tree slow to remove.
 * The inode's lower count, or its free, waits for the block
 * (`ext2_dir_commit`), so no stop leaves a count below the names or a name on a
 * freed inode. A power cut may leave the name, on its file whole or its
 * directory empty, as ext4 on Linux may until its journal commits; what follows
 * on the name's absence otherwise finds it on the device, as if each removal
 * had been written at its call: the free of any other inode and the fsync of
 * any file, by the records of all directories (`ext2_removals_commit`), and the
 * removal of its directory and a name added to it, by the directory's record
 * (`ext2_removal_settle`, `ext2_removal_order`).
 */

/** The cache block of the removals kept back from directory `ino`, or 0. It
 * may have been written since. */
static uint32_t removal_block(struct ext2_mount *em, uint32_t ino)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    const struct ext2_newdir *e = *newdir_link(em, ino);
    uint32_t blk = e && e->cut_at != 0 ? e->cut : 0;

    spin_unlock_irqrestore(&em->newdir_lock, flags);
    return blk;
}

/** The mark of the last removal kept back from directory `ino` when they are
 * in the cache block `blk` and not yet written on account of one, or 0. */
static uint64_t removal_unwritten(struct ext2_mount *em, uint32_t ino, uint64_t blk)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    const struct ext2_newdir *e = *newdir_link(em, ino);
    uint64_t at = e && e->cut == blk && e->cut_at != e->cut_written ? e->cut_at : 0;

    spin_unlock_irqrestore(&em->newdir_lock, flags);
    return at;
}

/** Note in the record of directory `ino`, when it has one still, that its
 * removals kept back by the mark `at` are written; another processor may have
 * noted a later mark. */
static void removal_written(struct ext2_mount *em, uint32_t ino, uint64_t at)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    struct ext2_newdir *e = *newdir_link(em, ino);

    if (e && at > e->cut_written) {
        e->cut_written = at;
    }
    spin_unlock_irqrestore(&em->newdir_lock, flags);
}

/** Write the removals kept back from directory `ino`, whose lock the caller
 * holds, unless they are written: their block may hold names given since,
 * which must not go ahead of those given before them. 0, or -errno. */
int ext2_removal_settle(struct ext2_mount *em, uint32_t ino)
{
    uint32_t blk = removal_block(em, ino);
    uint64_t at = blk != 0 ? removal_unwritten(em, ino, blk) : 0;
    int rc = at != 0 ? bcache_sync_block_ordered(em->dev, blk) : 0;

    if (at != 0 && rc == 0) {
        removal_written(em, ino, at);
    }
    return rc;
}

/**
 * Record that a removal about to be made in the cache block `blk` of
 * directory `d`, whose lock the caller holds, is kept back, until
 * `removal_kept` gives its mark. A directory keeps back those of one block,
 * so that `ext2_removal_order` has one to name: those of another are written
 * first. 1, 0 with no memory for the record, when the removal must be
 * written at its call, or the write's -errno.
 */
static int removal_keep(struct ext2_mount *em, const struct ext2_node *d, uint64_t blk)
{
    struct ext2_newdir *e;
    uint32_t flags, other = removal_block(em, d->ino);
    int rc = other != 0 && other != blk ? ext2_removal_settle(em, d->ino) : 0;

    while (rc == 0) {
        flags = spin_lock_irqsave(&em->newdir_lock);
        e = *newdir_link(em, d->ino);
        if (e) {
            e->cut = (uint32_t)blk;
            e->cutting = 1;
        }
        spin_unlock_irqrestore(&em->newdir_lock, flags);
        if (e) {
            return 1;
        }
        rc = ext2_newdir_add(em, d->ino, 0);
    }
    return rc == -ENOMEM ? 0 : rc;
}

/** Note that the removal `removal_keep` recorded for directory `d` is in the
 * cache, or has failed, and count it for `ext2_removals_commit` in the same
 * hold of the lock. */
static void removal_kept(struct ext2_mount *em, const struct ext2_node *d)
{
    uint64_t at = bcache_marks();
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    struct ext2_newdir *e = *newdir_link(em, d->ino);

    if (e) {
        e->cut_at = at;
        e->cutting = 0;
    }
    em->removed++;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
}

/** The directory of the least number above `after` in the chain `bucket` with
 * removals kept back that no `ext2_removals_commit` has written, with their
 * block in `*blk` and the mark of the last in `*at`, or 0 for none. */
static uint32_t removal_next(struct ext2_mount *em, uint32_t bucket, uint32_t after, uint32_t *blk,
                             uint64_t *at)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock), ino = 0;
    const struct ext2_newdir *e;

    for (e = em->newdirs[bucket]; e; e = e->next) {
        if (e->cut_at != 0 && e->cut_at != e->cut_written && e->ino > after &&
            (ino == 0 || e->ino < ino)) {
            ino = e->ino;
            *blk = e->cut;
            *at = e->cut_at;
        }
    }
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    return ino;
}

/**
 * Write every removal kept back on the mount, by the records of the
 * directories, each block after what it waits for, and leave them in the
 * disk's cache: before an inode is freed whose free may not follow them
 * (`ext2_free_follows`), one of whose names may be among them, and before an
 * fsync, so that what was removed before it is gone once it returns. No other
 * directory block goes, since the names of a tree just made may be thousands
 * and wait for as many inodes. Each directory is written once, however fast
 * others remove names from it meanwhile. A removal is counted with its record
 * marked, so all those counted before the walk are written after it, and one
 * that another processor counts during it is left to the next call, whichever
 * mark it has. 0, or -errno.
 */
int ext2_removals_commit(struct ext2_mount *em)
{
    uint64_t upto, at = 0;
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    uint32_t i, ino, blk = 0;
    int rc = 0, todo;

    upto = em->removed;
    todo = upto != em->removed_written;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    for (i = 0; rc == 0 && todo && i < EXT2_NEWDIR_HASH; i++) {
        for (ino = 0; rc == 0 && (ino = removal_next(em, i, ino, &blk, &at)) != 0;) {
            rc = bcache_sync_block_ordered(em->dev, blk);
            if (rc == 0) {
                removal_written(em, ino, at);
            }
        }
    }
    flags = spin_lock_irqsave(&em->newdir_lock);
    if (rc == 0 && upto > em->removed_written) {
        em->removed_written = upto;
    }
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    return rc;
}

/**
 * Put the removals kept back from directory `d`, whose lock the caller holds,
 * before an entry about to be written at byte `off` of the volume. In another
 * block of `d` the entry goes after them, since it may give a removed name
 * again, and a stop between the two would leave both. In their own block they
 * are written first: what waits for them, a free or an fsync, would later
 * write the block for their sake, and with it the new name, long before the
 * names given ahead of that one: a branch on a commit the device has not. The
 * caller holds no buffer. 0, or -errno.
 */
int ext2_removal_order(struct ext2_mount *em, const struct ext2_node *d, uint64_t off)
{
    uint64_t own = off >> em->cache_shift;
    uint32_t blk = removal_block(em, d->ino);
    uint64_t at;
    int rc;

    if (blk == 0) {
        return 0;
    }
    if (blk != own) {
        return order_after(em, blk);
    }
    at = removal_unwritten(em, d->ino, own);
    if (at == 0) {
        return 0;
    }
    rc = bcache_sync_block_ordered(em->dev, own);
    if (rc == 0) {
        removal_written(em, d->ino, at);
    }
    return rc;
}

/** Drop the record of directory `ino`, which is freed, so that the next
 * directory of its number starts with none. */
void ext2_newdir_drop(struct ext2_mount *em, uint32_t ino)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    struct ext2_newdir **link = newdir_link(em, ino), *e = *link;

    if (e) {
        *link = e->next;
        e->next = 0;
        em->newdir_count--;
    }
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    newdirs_reap(e);
}

/**
 * Order after the names of the directories on the path of directory `d`, `d`
 * itself first, the operation's later changes: for the rename of a file, the
 * removal of its name outside `d`, once it has one in `d`; for a directory's,
 * its new name in `d` and all that follows. The records
 * give the path as far up as the medium may lack it, so no directory is read
 * and no lock of one is taken. Orders past those the cache keeps are writes
 * (`order_after`). 0, or -errno.
 */
int ext2_path_commit(struct ext2_mount *em, const struct ext2_node *d)
{
    uint32_t ino = d->ino;
    int depth, rc = 0;

    if (!cache_orders(em)) {
        return 0;
    }
    for (depth = 0; rc == 0 && depth < PATH_DEPTH; depth++) {
        uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
        const struct ext2_newdir *e = *newdir_link(em, ino);
        uint32_t blk = e ? e->blk : 0;

        ino = e ? e->dir : 0;
        spin_unlock_irqrestore(&em->newdir_lock, flags);
        if (ino == 0) {
            break;
        }
        bcache_entry_waited(em->dev, blk);
        rc = order_after(em, blk);
    }
    return rc;
}

/** Note in the mount's `linked_at` that a `link` was just written. The count is
 * read before the lock, under which nothing calls the cache, so a call on
 * another processor may have stored a later one, which stays. */
void ext2_link_mark(struct ext2_mount *em)
{
    uint64_t at = bcache_marks();
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);

    if (at > em->linked_at) {
        em->linked_at = at;
    }
    spin_unlock_irqrestore(&em->newdir_lock, flags);
}

/**
 * Put on the medium the names that `n`, whose lock the caller holds, keeps
 * when the caller removes one of several, before that removal: every
 * directory block dirty since before the last `link` on the mount, each
 * after what it waits for, then the disk flushed. Those blocks hold the names
 * of `n` and of each directory above them, since a later rename of one takes
 * its new path to the medium itself. Nothing for a file with one name, or
 * when the medium has the blocks. 0, or -errno.
 */
int ext2_links_commit(struct ext2_mount *em, const struct ext2_node *n)
{
    uint64_t upto, blk;
    uint32_t flags;
    int rc = 0;

    if (!cache_orders(em) || (n->mode & S_IFMT_) == S_IFDIR_ || n->nlink < 2) {
        return 0;
    }
    flags = spin_lock_irqsave(&em->newdir_lock);
    upto = em->linked_at;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    while (rc == 0 && upto != 0 && bcache_entry_pending(em->dev, upto, &blk) != 0) {
        if (blk == ~(uint64_t)0) {
            return bcache_flush(em->dev); /* covers every write before it: all of them */
        }
        rc = bcache_sync_block_ordered(em->dev, blk);
    }
    return rc;
}

/*
 * The names a last name's removal waits for. The removal reaches the device
 * before its call returns, and a new name else waits in the cache half a
 * minute, so that a power cut left neither a file copied and removed nor its
 * copy, and after a `git gc` neither the branch's file nor the packed one it
 * went to. So every name given before that is the only one the medium could
 * find a file's bytes by goes first, with its path, its inode and the bytes
 * written to the file so far (`names_commit`). So does every file closed since
 * the last such removal, since bytes may follow a name that is there already
 * (`ext2_closed_note`). Linux's ext4 keeps the names in this order by its
 * journal, and leaves the bytes for later.
 *
 * Such a name is a symbolic link's, or a regular file's that has no other name
 * known to be on the medium (`name_only`): its first, and each more until
 * `names_commit` has put those before it there. The name of a directory, a
 * socket, a pipe or a device node keeps no bytes and waits for the flusher,
 * but for the directories on the path of a name that does. So does a second
 * name of a file whose first is on the medium: `ext2_links_commit` writes it
 * before the first may go.
 */

/** Whether the removal of the last name of `n`, whose lock the caller holds,
 * takes bytes from the medium: it is a symbolic link, or a regular file but for
 * an empty one the medium cannot hold bytes of either, made in this node's life
 * and never written, or read from an inode the device has as it is. */
static int name_keeps_bytes(struct ext2_mount *em, const struct ext2_node *n)
{
    uint32_t type = n->mode & S_IFMT_;

    if (type != S_IFREG_) {
        return type == S_IFLNK_;
    }
    return n->size != 0 || n->data_changes > 1 ||
           (!n->made_here &&
            bcache_dirtied(em->dev, ext2_inode_offset(em, n->ino) >> em->cache_shift) != 0);
}

/**
 * Note the name of `n` just written in directory `d`, in the cache blocks
 * `blk` to `end`, when a later removal of a file's last name is to wait for it
 * (`names_commit`): in those blocks and in each that names a directory of its
 * path the medium may lack (`bcache_entry_only`), up to the root. A block with
 * the note already does not end the walk, since the call that gave it may be on
 * another processor and not yet have reached the blocks above. While the medium
 * may lack a name of a file whose node has left memory, every file counts as
 * that one. With a journal the commits keep this volume's names in their order,
 * and the name counts only for a removal on another volume (`vfs_given`). The
 * caller holds the locks of `d` and `n`, and a mount that writes back.
 */
static void name_only(struct ext2_mount *em, const struct ext2_node *d, struct ext2_node *n,
                      uint64_t blk, uint64_t end)
{
    uint32_t type = n->mode & S_IFMT_, ino = d->ino, flags;
    int depth, noted, first = n->nlink == 1;
    uint64_t at;

    if (type != S_IFREG_ && type != S_IFLNK_) {
        return;
    }
    if (em->journal) {
        n->made_here |= first;
        vfs_given(em->mnt, n->ino);
        return;
    }
    flags = spin_lock_irqsave(&em->newdir_lock);
    noted = !first && type == S_IFREG_ && n->named_at <= em->only_sure &&
            em->only_lost <= em->only_sure;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    if (noted) {
        return;
    }
    n->made_here |= first;
    n->named_at = bcache_marks();
    for (; blk <= end; blk++) {
        (void)bcache_entry_only(em->dev, blk);
    }
    for (depth = 0; depth < PATH_DEPTH; depth++) {
        const struct ext2_newdir *e;

        flags = spin_lock_irqsave(&em->newdir_lock);
        e = *newdir_link(em, ino);
        blk = e ? e->blk : 0;
        ino = e ? e->dir : 0;
        spin_unlock_irqrestore(&em->newdir_lock, flags);
        if (ino == 0) {
            break;
        }
        (void)bcache_entry_only(em->dev, blk);
    }
    at = bcache_marks();
    flags = spin_lock_irqsave(&em->newdir_lock);
    em->only_at = at > em->only_at ? at : em->only_at;
    em->only_names++;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    vfs_given(em->mnt, n->ino);
}

/** Note that node `n` leaves memory, and with it the mark of its file's names,
 * none of which the medium may have yet (`name_only`). */
void ext2_name_lost(struct ext2_mount *em, const struct ext2_node *n)
{
    if (n->named_at != 0 && !n->unlinked && (n->mode & S_IFMT_) == S_IFREG_) {
        uint32_t flags = spin_lock_irqsave(&em->newdir_lock);

        if (n->named_at > em->only_sure && n->named_at > em->only_lost) {
            em->only_lost = n->named_at;
        }
        spin_unlock_irqrestore(&em->newdir_lock, flags);
    }
}

/**
 * List file `n`, which a description is letting go, for the next removal of a
 * name (`names_commit`), when its bytes have changed since the last close that
 * listed it and no `fsync` has covered them. The batch holds none of them any
 * more (`ext2_writeback_close`). The fields are read without the file's lock:
 * a write that races the close belongs to another description, whose own close
 * lists the file, unless this one already has, with that write. A removal on
 * another volume is to wait for the file too (`vfs_given`), by a program of
 * this close's session, whoever listed it. With a journal that is all: the
 * commit of a removal on this volume has the bytes of the blocks new to its
 * files first.
 */
void ext2_closed_note(struct ext2_mount *em, struct ext2_node *n)
{
    uint32_t changes = n->data_changes;
    struct ext2_closed *e = 0;
    uint64_t at;
    uint32_t flags;
    int i;

    if (ext2_em_strict(em) || (n->mode & S_IFMT_) != S_IFREG_ || n->unlinked ||
        changes == n->data_synced) {
        return;
    }
    if (em->journal || changes == n->data_closed) {
        vfs_given(em->mnt, n->ino);
        return;
    }
    at = bcache_marks();
    flags = spin_lock_irqsave(&em->newdir_lock);
    for (i = 0; i < EXT2_CLOSED && (!e || em->closed[i].ino != 0); i++) {
        if (em->closed[i].ino == n->ino || (!e && em->closed[i].ino == 0)) {
            e = &em->closed[i];
        }
    }
    if (e) {
        e->ino = n->ino;
        e->at = at;
    } else {
        em->closed_over = at;
    }
    n->data_closed = changes; /* listed by now, for another close that reads it */
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    vfs_given(em->mnt, n->ino);
}

/** Copy the files listed with bytes the medium may lack to `list`, of
 * EXT2_CLOSED, and the mark of the last that had no place to `*over`. Whether
 * there is one. */
static int closed_look(struct ext2_mount *em, struct ext2_closed *list, uint64_t *over)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    int i, any;

    k_memcpy(list, em->closed, sizeof(em->closed));
    *over = em->closed_over;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    any = *over != 0;
    for (i = 0; i < EXT2_CLOSED; i++) {
        any |= list[i].ino != 0;
    }
    return any;
}

/** Take the files `closed_look` gave, now on the medium, off the list, but for
 * one closed again since. */
static void closed_forget(struct ext2_mount *em, const struct ext2_closed *list, uint64_t over)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    int i;

    for (i = 0; i < EXT2_CLOSED; i++) {
        if (em->closed[i].ino == list[i].ino && em->closed[i].at == list[i].at) {
            em->closed[i].ino = 0;
        }
    }
    if (em->closed_over == over) {
        em->closed_over = 0;
    }
    spin_unlock_irqrestore(&em->newdir_lock, flags);
}

/**
 * Write to the device what file `ino` left dirty at its last close: its part
 * of its inode's table block, with the bitmaps and the new blocks that part
 * names before it, then the bytes it changed or added inside a block it had,
 * which no inode waits for. No lock of the file is held: a write that races
 * this lands on either side. The caller flushes. 0; 1 when the part cannot go
 * alone (`bcache_sync_slot`) and the caller writes the whole device; or
 * -errno.
 */
static int closed_write(struct ext2_mount *em, uint32_t ino)
{
    int rc = bcache_sync_slot(em->dev, ext2_inode_offset(em, ino) >> em->cache_shift, ino);

    return rc != 0 ? rc : bcache_sync_owned(em->dev, ino);
}

/** Write to the device the files `closed_look` gave but `ino`, each alone, or
 * the whole device as a sync does when one had no place in the list or cannot
 * go alone. The caller flushes. 0, or -errno, -EIO when the disk refused bytes
 * of one of them, which may be the copy of what the caller removes. */
static int closed_commit(struct ext2_mount *em, const struct ext2_closed *list, uint64_t over,
                         uint32_t ino)
{
    int i, rc = over != 0;

    for (i = 0; rc == 0 && i < EXT2_CLOSED; i++) {
        if (list[i].ino != 0 && list[i].ino != ino) {
            rc = closed_write(em, list[i].ino);
        }
    }
    rc = rc == 1 ? bcache_sync(em->dev) : rc;
    for (i = 0; rc == 0 && i < EXT2_CLOSED; i++) {
        if (list[i].ino != 0 && list[i].ino != ino && ext2_refused_of(em, list[i].ino)) {
            rc = -EIO;
        }
    }
    return rc;
}

/**
 * Put on the medium what the removal of the last name of file `ino` waits for:
 * the files closed since the last such removal, with their bytes
 * (`ext2_closed_note`), and the names given so far (`name_only`), but for
 * those in the cache block `blk` of the removal itself, which go with it in
 * one write. Nothing once the medium has them, which the count of the names
 * tells and not their marks: a name whose block gets its note only after this
 * has looked for it may have the mark of one written here. The caller holds
 * the lock of the directory `blk` is of, so that nobody else changes the
 * block, and no buffer. 0, or -errno.
 */
static int names_commit(struct ext2_mount *em, uint64_t blk, uint32_t ino)
{
    struct ext2_closed list[EXT2_CLOSED];
    uint64_t over, upto, names;
    int closed = closed_look(em, list, &over);
    int clean, done, rc = 0;
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);

    upto = em->only_at;
    names = em->only_names;
    done = names == em->only_clean || (names == em->only_done && em->only_but == blk);
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    if (done && !closed) {
        return 0;
    }
    clean = bcache_dirtied(em->dev, blk) == 0;
    if (closed || bcache_only_pending(em->dev, upto, blk)) {
        rc = ext2_writeback_drain(em);
        rc = rc == 0 && closed ? closed_commit(em, list, over, ino) : rc;
        rc = rc != 0 ? rc : bcache_sync_only(em->dev, upto, blk); /* which flushes */
    }
    if (rc == 0) {
        closed_forget(em, list, over);
        flags = spin_lock_irqsave(&em->newdir_lock);
        if (clean) {
            em->only_sure = upto > em->only_sure ? upto : em->only_sure;
            em->only_clean = names > em->only_clean ? names : em->only_clean;
        }
        em->only_done = names;
        em->only_but = blk;
        spin_unlock_irqrestore(&em->newdir_lock, flags);
    }
    return rc;
}

/** The `give` of `vfs_ops`: what a removal of a last name on this mount would
 * wait for, the names given and the files closed so far (`names_commit`), but
 * for the names in no block of the removal's own. With a journal it is a sync
 * of the volume, whose commit has every name so far and which also writes the
 * bytes that went over a file's older ones, which no commit waits for. */
int ext2_give(struct vfs_mount *mnt)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    int rc;

    if (em->journal) {
        return ext2_sync(mnt);
    }
    rc = names_commit(em, ~(uint64_t)0, 0);
    ext2_refused_tell(em);
    return rc;
}

/**
 * Note in directory `d` the entry just written there for `n`, bytes
 * [off, off + len) of the volume, when the entry is the only name of a new
 * inode, kept back (DIR_BACK), in one cache block that holds one block of
 * the volume alone, on a mount that writes back: `n` among the last
 * EXT2_NAMED such entries, with their cache block and the count of marks at
 * which it last went dirty (`bcache_dirtied`). An entry in another block,
 * or after a write or an image of the block, which give it a new count,
 * starts the notes again. Any other entry clears them, so that no entry of
 * `d` names a noted inode but its noted one: `n` had no name before it,
 * and any later name in `d` would have cleared the note. A rename's new
 * name in the same directory (DIR_MOVE) leaves them, since the removal of
 * the old name that follows in the same call consumes or clears them
 * (`ext2_name_unwritten`); an entry naming a noted inode in its noted block,
 * which keeps its count, went in after the note and so is not on the
 * device either. See `ext2_name_unwritten`. The caller holds the directory's
 * lock, which alone dirties the block.
 */
static void name_note(struct ext2_mount *em, struct ext2_node *d, const struct ext2_node *n,
                      uint64_t off, uint32_t len, int how)
{
    uint64_t blk = off >> em->cache_shift;
    uint64_t dirtied;
    int i;

    if (how == DIR_MOVE) {
        return;
    }
    if (how != DIR_BACK || n->nlink != 1 || ext2_em_strict(em) ||
        em->block_size != em->cache_bytes || (off + len - 1) >> em->cache_shift != blk) {
        d->named_dirtied = 0;
        return;
    }
    dirtied = bcache_dirtied(em->dev, blk);
    if (dirtied == 0 || d->named_dirtied != dirtied || d->named_blk != (uint32_t)blk) {
        k_memset(d->named_ino, 0, sizeof(d->named_ino));
        d->named_blk = (uint32_t)blk;
        d->named_dirtied = dirtied;
    }
    for (i = 0; i < EXT2_NAMED - 1 && d->named_ino[i] != 0; i++) {
    }
    k_memmove(d->named_ino + 1, d->named_ino, (uint32_t)i * sizeof(d->named_ino[0]));
    d->named_ino[0] = n->ino;
}

/**
 * Whether the removal just made from directory `d`, in the cache block of
 * byte `off` of the volume, of the entry that names `gone` may stay in the
 * cache: `d`'s notes tell of that name (`name_note`), and the block keeps
 * the count of marks it had when the names went in, so neither a write nor
 * an image of it (`bcache_change`, which gives the block a new count) has
 * taken the name since, and the device has never had it. The caller passes
 * the node only when this was its one name before the operation: an unlink's
 * inode then has no name on the device, so its count may fall and it may go
 * without a write first; a rename over a file has written the new name
 * there already; and a rename to a free name of the same directory put the
 * new name in this block, which the device has not had since the old name
 * went in, so that neither name is there. The block goes with the next
 * write-back, as a create's entry does. The note serves once, and a removal
 * of a name not noted, or of one whose node is NULL, clears them all. NULL
 * for `gone` is no. The caller holds the directory's lock and `gone`'s.
 */
int ext2_name_unwritten(struct ext2_mount *em, struct ext2_node *d, const struct ext2_node *gone,
                        uint64_t off)
{
    uint64_t dirtied = d->named_dirtied;
    int i;

    for (i = 0; gone != 0 && dirtied != 0 && i < EXT2_NAMED && d->named_ino[i] != gone->ino; i++) {
    }
    if (gone == 0 || dirtied == 0 || i == EXT2_NAMED) {
        d->named_dirtied = 0;
        return 0;
    }
    d->named_ino[i] = 0;
    return d->named_blk == off >> em->cache_shift &&
           bcache_dirtied(em->dev, d->named_blk) == dirtied;
}

/** Whether `ext2_name_unwritten` may answer yes for the removal of a name of
 * `n` from `d`, with the notes left as they are: a write of the block between
 * this look and the removal has it answer no. */
int ext2_name_noted(struct ext2_mount *em, const struct ext2_node *d, const struct ext2_node *n)
{
    int i;

    for (i = 0; i < EXT2_NAMED && d->named_ino[i] != n->ino; i++) {
    }
    return i < EXT2_NAMED && d->named_dirtied != 0 &&
           bcache_dirtied(em->dev, d->named_blk) == d->named_dirtied;
}

/** The `removal_takes` of `vfs_ops`: whether the name of file `node` in
 * directory `dir`, both locked, is its last, and its removal takes bytes the
 * device may have. A file made and removed in turn takes none. */
int ext2_removal_takes(struct vfs_mount *mnt, void *dir, void *node)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    const struct ext2_node *n = node;

    return n->nlink == 1 && name_keeps_bytes(em, n) &&
           !ext2_name_noted(em, dir ? dir : mnt->root, n);
}

/**
 * Whether the free of `n`, a file or a directory about to lose its last name,
 * may follow the removal of that name in the cache: what it changes is then
 * its part of the inode table, which takes the operation's orders, and the
 * bitmaps and descriptors, which go after that part (`bit_turn`), so nothing
 * gives its inode or a block of it to another file before the name is off the
 * medium. A pointer block and an attribute block take no order, so a file
 * with either has the removal written at its call.
 */
int ext2_free_follows(const struct ext2_mount *em, const struct ext2_node *n)
{
    if (ext2_em_strict(em) || n->file_acl != 0) {
        return 0;
    }
    return ext2_fast_link(em, n) || (n->block[EXT2_NDIR] == 0 && n->block[EXT2_NDIR + 1] == 0 &&
                                     n->block[EXT2_NDIR + 2] == 0);
}

/**
 * Keep the change of bytes [off, off + len) of the volume, an entry just
 * written that names `n`, as `how` says (`ext2_dir_commit`), and on a mount
 * that writes back list its block among those `n`'s next `fsync` writes
 * (`ext2_node_share`), so that the `fsync` puts the name on the device, as
 * Linux's ext2 does before the name's call returns (`ext2_handle_dirsync` from
 * `ext2_add_link`, fs/ext2/dir.c:440-447 and 557 in Linux 6.12.115). The entry
 * waits in the cache for `n`'s table block, and the `fsync` writes the blocks
 * that wait for it (`bcache_sync_waiting`), but a table block written before
 * the change, by the flusher or by an order the cache had no room for, leaves
 * the entry no wait to be found by; the list finds it either way, and a list
 * that overflows makes the `fsync` write the whole device. With a journal the
 * entry is in the caller's handle, whose transaction `n`'s `fsync` waits for
 * once the caller has noted it (`ext2_tx_note`). 0, or as `ext2_dir_commit`.
 */
int ext2_name_commit(struct ext2_mount *em, struct ext2_node *d, struct ext2_node *n, uint64_t off,
                     uint32_t len, int how)
{
    uint64_t blk = off >> em->cache_shift;
    uint64_t end = (off + len - 1) >> em->cache_shift;
    int rc;

    if (em->journal) {
        d->named_dirtied = 0;
        if (!ext2_em_strict(em)) {
            name_only(em, d, n, blk, end);
        }
        return 0;
    }
    if (!ext2_em_strict(em)) {
        for (; blk <= end; blk++) {
            ext2_node_share(em, n, (uint32_t)blk);
        }
    }
    rc = ext2_dir_commit(em, off, len, how == DIR_MOVE ? DIR_BACK : how);
    if (how != DIR_BACK) {
        bcache_entry_waited(em->dev, end);
    }
    name_note(em, d, n, off, len, rc == 0 ? how : DIR_NOW);
    if (!ext2_em_strict(em)) {
        name_only(em, d, n, off >> em->cache_shift, end);
    }
    if (rc == 0 && (n->mode & S_IFMT_) == S_IFDIR_) {
        ext2_newdir_named(em, n->ino, d->ino, off >> em->cache_shift);
    }
    return rc;
}

/**
 * Order after inode `n`'s part of the table block that holds it, which the
 * caller has just stored, the steps of the operation that depend on it, on
 * a mount that writes back (`inode_order`), as Linux's `ext2_handle_dirsync`
 * follows a directory's pages with `sync_inode_metadata` (fs/ext2/dir.c:
 * 440-447 in Linux 6.12.115): a grown directory's new pointer, size and
 * `i_blocks` before a name in the new block, a cleared index flag before
 * the entries change, a new inode before the entry that names it, so that
 * no stop leaves an entry naming a zeroed inode, and a count raised for a
 * new name, a link's, a rename's or a new directory's parent's, before the
 * name, so that a stop leaves a count above the names and never below,
 * which a later removal of a name would take to 0 while another still
 * names the inode. The cache writes the table block after the dirty blocks
 * it may name (`bcache_sync_last`, `table_names`): the shared blocks
 * dirtied before its last mark that are no `after` and no directory's
 * entries, such as bitmaps, descriptors and pointer blocks, and the blocks
 * of a regular file beside it in the table block that allocated or freed
 * since its last write; and those changes wait for it in turn. The order
 * is on `n`'s part alone, so a step after it waits for the blocks `n`
 * names and the shared ones, and not for those of a file beside it, whose
 * part a write for the step may leave as the device holds it
 * (`bcache_sync_slot`). A strict mount wrote the inode through already, and a
 * journal has it in the caller's handle.
 *
 * A file the file-write batch holds was not stored into the table block
 * (`ext2_writeback_keeps`), so the batch is drained first, which encodes the
 * node as memory has it into the block, its raised count among it, and puts
 * the blocks the batch's pointers name in the cache before the block. Else a
 * link of a file with a buffered write and an open description would order
 * the name after the old count, and a stop between would leave two names
 * and a count of one. The caller holds `n`'s lock, under which alone `n`
 * joins the batch, so it stays out of it until the order is kept. 0;
 * -EROFS without a write once a write on the device has failed; the
 * drain's -errno; or a write's, with the block still dirty.
 */
int ext2_inode_commit(struct ext2_mount *em, const struct ext2_node *n)
{
    int rc;

    if (!cache_orders(em)) {
        return 0;
    }
    if (em->dev->flags & BLOCK_WRITE_FAILED) {
        return -EROFS;
    }
    if (ext2_writeback_holds(em, n)) {
        rc = ext2_writeback_drain(em);
        if (rc != 0) {
            return rc;
        }
    }
    return inode_order(em, n->ino);
}

/* What takes an entry out of a directory: the `len` bytes `raw` at byte `off`
 * of the volume, which leave `room` bytes for a name there. */
struct ext2_removal {
    uint64_t off;
    uint32_t len, room;
    uint8_t raw[4];
};

/** Make directory `d` ready for the removal of the entry `sc` at its byte
 * `at`, whose predecessor in its block is at `prev_at`, and give in `*r` what
 * makes it: the first in its block has its inode cleared, and any other is
 * merged into its predecessor's record. 0, or -errno. */
static int removal_ready(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint32_t prev_at,
                         const struct ext2_scan *sc, struct ext2_removal *r)
{
    int first = at % em->block_size == 0;
    uint32_t cursor = prev_at;
    struct ext2_scan ps;
    int rc = ext2_dir_settle(em, d);

    if (rc != 0) {
        return rc;
    }
    ext2_dir_changed(d);
    k_memset(r->raw, 0, sizeof(r->raw));
    r->len = first ? 4 : 2;
    r->room = sc->rec_len;
    if (!first) {
        rc = ext2_dir_scan(em, d, &cursor, &ps);
        if (rc <= 0) {
            return rc < 0 ? rc : ext2_dir_damaged(em, d->ino, "an entry's predecessor is gone");
        }
        LE16_PUT(r->raw, ps.rec_len + sc->rec_len);
        r->room += ext2_dirent_room(&ps);
    }
    rc = ext2_dir_block_at(em, d, first ? at : prev_at, &r->off);
    r->off += first ? 0 : 4;
    return rc;
}

/** Write the removal `r` of the entry at byte `at` of `d`, with WRITE_THROUGH.
 * 0, or -errno. */
static int removal_write(struct ext2_mount *em, struct ext2_node *d, uint32_t at,
                         const struct ext2_removal *r)
{
    ext2_dir_hint_removed(em, d, at, r->room);
    return ext2_dir_write(em, d, r->off, r->raw, r->len);
}

/** Put on the medium what the removal `r` of the last name of `gone` waits for
 * (`names_commit`), or nothing for a NULL `gone`, a file that keeps another
 * name or one without bytes. 0, or -errno. */
static int removal_first(struct ext2_mount *em, const struct ext2_node *gone,
                         const struct ext2_removal *r)
{
    if (!gone || gone->nlink != 1 || !name_keeps_bytes(em, gone)) {
        return 0;
    }
    return names_commit(em, r->off >> em->cache_shift, gone->ino);
}

/**
 * Remove the entry `sc` at byte `at` of `d`, whose predecessor in its block is
 * at `prev_at`, in the cache alone, when the device has never had it: `gone`,
 * which it names, is among `d`'s notes (`ext2_name_noted`), and no write of the
 * block came since (`ext2_write_unnamed`, which looks and writes under one hold
 * of the block). Nothing waits for the removal then. 0; 1 with nothing removed,
 * when the device may have the name; or -errno.
 */
int ext2_dir_remove_unhad(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint32_t prev_at,
                          const struct ext2_scan *sc, const struct ext2_node *gone)
{
    struct ext2_removal r;
    int rc = 1;

    if (ext2_name_noted(em, d, gone)) {
        rc = removal_ready(em, d, at, prev_at, sc, &r);
        rc = rc == 0 ? ext2_write_unnamed(em, r.off, r.raw, r.len, d->named_dirtied) : rc;
    }
    if (rc != 0) {
        return rc;
    }
    ext2_dir_hint_removed(em, d, at, r.room);
    (void)ext2_name_unwritten(em, d, gone, r.off);
    return ext2_dir_commit(em, r.off, r.len, DIR_BACK);
}

/**
 * Remove the entry `sc` at byte `at` of `d`, whose predecessor in its block is
 * at `prev_at` (`removal_ready`), kept in the cache when `ext2_name_unwritten`
 * proves the device never had it. `gone` is the node if this was its only name
 * before the operation, or NULL to require the removal on the device. An
 * unlink's, with a count of 1 still, whose name the device may have, goes
 * after the names it waits for (`removal_first`), and in the cache only when
 * no write of the block came since `ext2_name_noted` answered
 * (`ext2_dir_remove_unhad`). 0, or -errno.
 */
int ext2_dir_remove_at(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint32_t prev_at,
                       const struct ext2_scan *sc, struct ext2_node *gone)
{
    struct ext2_removal r;
    int rc = 1;

    if (gone && gone->nlink == 1) {
        rc = ext2_dir_remove_unhad(em, d, at, prev_at, sc, gone);
    }
    if (rc != 1) {
        return rc;
    }
    rc = removal_ready(em, d, at, prev_at, sc, &r);
    rc = rc == 0 ? removal_first(em, gone, &r) : rc;
    rc = rc == 0 ? removal_write(em, d, at, &r) : rc;
    if (rc != 0) {
        return rc;
    }
    return ext2_dir_commit(em, r.off, r.len,
                           ext2_name_unwritten(em, d, gone, r.off) ? DIR_BACK : DIR_NOW);
}

/** Remove an entry as `ext2_dir_remove_at` does that names a file with other
 * names, or one whose free may follow (`ext2_free_follows`), after what the
 * removal of a last name waits for (`removal_first`), and keep the removal back
 * in the cache, with the operation's later changes ordered after it
 * (`removal_keep`), or write it at once without memory for that. 0, or -errno.
 * */
int ext2_dir_remove_kept(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint32_t prev_at,
                         const struct ext2_scan *sc, const struct ext2_node *gone)
{
    struct ext2_removal r;
    int rc = removal_ready(em, d, at, prev_at, sc, &r);
    int kept;

    rc = rc == 0 ? removal_first(em, gone, &r) : rc;
    kept = rc == 0 ? removal_keep(em, d, r.off >> em->cache_shift) : rc;
    if (kept < 0) {
        return kept;
    }
    rc = removal_write(em, d, at, &r);
    if (rc == 0) {
        (void)ext2_name_unwritten(em, d, 0, r.off);
        rc = ext2_dir_commit(em, r.off, r.len, kept ? DIR_ORDER : DIR_NOW);
    }
    if (kept) {
        removal_kept(em, d);
    }
    return rc;
}

/**
 * Put every older change on the medium, of whatever file, before a rename
 * over a file writes the name of `n`, whose bytes no `fsync` has put there:
 * the batch drained, the device's dirty buffers written and the disk's cache
 * flushed, as `sync` does, which counts as `n`'s own `fsync`. `git commit`
 * syncs neither the commit nor the branch it then renames over the old one,
 * and a power cut within the half minute that the rest waited in memory left
 * the branch naming a commit the disk did not have. The flush covers the
 * raised count of `n`, so the entry needs none of its own. The writes go
 * under the rename's locks, as all of a strict mount do, whose drained batch
 * leaves nothing older behind. 0, or -errno, -EIO when the disk refused bytes
 * of `n`, so that the file whose name it would take stays.
 */
static int older_commit(struct ext2_mount *em, struct ext2_node *n)
{
    int rc = ext2_writeback_drain(em);

    if (rc == 0 && !ext2_em_strict(em)) {
        rc = bcache_sync(em->dev);
        rc = rc != 0 ? rc : bcache_flush(em->dev);
    }
    if (rc == 0 && ext2_refused_of(em, n->ino)) {
        return -EIO;
    }
    if (rc == 0) {
        n->data_synced = n->data_changes;
    }
    return rc;
}

/**
 * Point the entry `sc` of `d`, at byte `off` of the volume
 * (`ext2_dir_block_at`), at node `n` in place of the inode it names, for a
 * rename over a file: the inode number and the file type, 0 on a volume without
 * the filetype feature, go in one write of the entry's 8-byte header, as
 * Linux's `ext2_set_link` sets both and commits them as one chunk
 * (fs/ext2/dir.c:463-465 in Linux 6.12.115), so that no stop on a strict mount
 * leaves the entry naming `n` with the old type, which e2fsck calls a fault
 * when a link is renamed over a regular file. The name and the record's length
 * stay, and so the block's summary holds. On a mount that writes back the entry
 * waits for `n`'s inode (`ext2_name_settle`) and is on the device when the call
 * returns, before the old inode loses its count. It is so there ahead of every
 * older change still in memory, and those go first when `n` has changes of its
 * own that no `fsync` covered (`older_commit`). A program that synced `n`, as
 * an editor does, has said what its name depends on, and waits for nothing
 * else. With a journal the entry waits for nothing and nothing for it: its
 * commit comes after those of all older changes, and has the bytes of the
 * blocks new to `n` first. The caller holds the locks of `d` and `n`. 0, or
 * -errno, with the entry as it was when an older change could not be written.
 */
int ext2_dir_replace(struct ext2_mount *em, struct ext2_node *d, uint64_t off,
                     const struct ext2_scan *sc, struct ext2_node *n)
{
    uint8_t raw[8];
    int rc = ext2_name_settle(em, d, n);

    if (rc == 0 && !em->journal && n->data_changes != n->data_synced) {
        rc = older_commit(em, n);
    }
    if (rc != 0) {
        return rc;
    }
    ext2_dir_changed(d);
    LE32_PUT(raw, n->ino);
    LE16_PUT(raw + 4, sc->rec_len);
    raw[6] = (uint8_t)sc->name_len;
    raw[7] = (em->incompat & EXT2_INCOMPAT_FILETYPE) ? (uint8_t)ext2_ftype_of(n->mode) : 0;
    rc = ext2_dir_write(em, d, off, raw, 8);
    rc = rc == 0 ? ext2_dir_commit(em, off, 8, DIR_NOW) : rc;
    if (rc == 0 && !ext2_em_strict(em)) {
        name_only(em, d, n, off >> em->cache_shift, off >> em->cache_shift);
    }
    return rc;
}
