/*
 * ext2_tx.c: the driver's handles on the journal of its volume, which a thread
 * keeps in its record, so that whatever writes a block finds the one open. On
 * a volume without a journal every call here does nothing.
 */

#include "ext2_internal.h"
#include "jbd2.h"

/** The caller's open handle on mount `em`, or NULL. A thread has one handle a
 * mount, and may have one on the volume that holds a loop device's file inside
 * one on the volume above it. */
static struct ext2_tx *tx_open(const struct ext2_mount *em)
{
    struct ext2_tx *tx = current_proc ? current_proc->fs_tx : 0;

    while (tx && tx->em != em) {
        tx = tx->outer;
    }
    return tx;
}

/** The caller's open handle on `em` for `what`, which changes the volume: a
 * change outside one is a defect of the caller's operation, since no commit
 * would hold it together with the rest, and is refused with a record. */
static struct ext2_tx *tx_need(const struct ext2_mount *em, const char *what)
{
    struct ext2_tx *tx = tx_open(em);

    if (!tx) {
        klog(KLOG_WARN, "ext2", "%s with no handle open: refused", what);
    }
    return tx;
}

/** Whether a call of the journal that answered `rc` is made again: after
 * -ENOMEM, once memory was waited for (`ext2_memory_wait`), since an operation
 * that ends half made in its handle would be committed so, and the last put of
 * a file, which stores it, has nobody to tell. */
static int tx_again(const struct ext2_mount *em, int rc)
{
    return rc == -ENOMEM && ext2_memory_wait(em);
}

/** Open the handle of `tx`, which is closed, and make it the thread's. It
 * counts in `file_locks`, so that a miss inside it writes back for no volume
 * that stands on this one: such a write opens a handle here and may wait for
 * the commit that waits for this one. 0 or the answer of `jbd2_start`, with it
 * closed. */
static int tx_start(struct ext2_mount *em, struct ext2_tx *tx, uint32_t blocks, uint32_t revokes)
{
    int rc;

    do {
        rc = jbd2_start(em->journal, &tx->handle, blocks, revokes);
    } while (tx_again(em, rc));
    if (rc == 0) {
        tx->em = em;
        tx->outer = current_proc->fs_tx;
        current_proc->fs_tx = tx;
        current_proc->file_locks++;
    }
    return rc;
}

/** Close the handle of `tx`, the thread's last one opened. The thread has none
 * on this mount from before the journal gives it up, so that nothing joins one
 * that is closed. */
static void tx_stop(struct ext2_tx *tx)
{
    current_proc->fs_tx = tx->outer;
    tx->em = 0;
    jbd2_stop(&tx->handle);
    current_proc->file_locks--;
}

/**
 * Open the handle `tx`, on the caller's stack until `ext2_tx_end`, for changes
 * of at most `blocks` blocks of metadata of `em` and releases of `revokes`
 * more, as `ext4_journal_start` does. The blocks are counted once each however
 * often they change: the inode's table block, the directory's blocks and their
 * index, a bitmap and a descriptor for each group, the superblock. Inside
 * another handle of the caller's on the same mount it joins that one, whose
 * room its opener reckoned for both.
 *
 * It may wait for memory (`tx_again`) and for a commit, and the commit for
 * every open handle. So the caller has its nodes' locks already and takes no
 * other node's before the end, holds no buffer, no group's lock and neither
 * `em->batch` nor `em->super`, and brings in no page of a user's buffer inside
 * it. 0; -ENOSPC for more than a
 * transaction holds; or the error that aborted the journal.
 */
int ext2_tx_begin(struct ext2_mount *em, struct ext2_tx *tx, uint32_t blocks, uint32_t revokes)
{
    tx->em = 0;
    tx->joined = 0;
    tx->joins = 0;
    if (!em->journal) {
        return 0;
    }
    if (!current_proc) {
        return -EPERM;
    }
    tx->joined = tx_open(em);
    if (tx->joined) {
        tx->joined->joins++;
        return 0;
    }
    return tx_start(em, tx, blocks, revokes);
}

/** Whether a transaction of `em`'s journal that has nothing else holds `blocks`
 * changed blocks and `revokes` releases, so that a handle can be opened with
 * that room (`ext2_tx_begin`): 1, also without a journal, or 0. What it holds
 * may shrink afterwards, when another volume with a journal is mounted. */
int ext2_tx_holds(struct ext2_mount *em, uint32_t blocks, uint32_t revokes)
{
    struct jbd2 *j = em->journal;
    uint32_t flags, most;

    if (!j) {
        return 1;
    }
    flags = spin_lock_irqsave(&j->lock);
    most = j->most;
    spin_unlock_irqrestore(&j->lock, flags);
    return jbd2_tx_cost(j, blocks, revokes) <= most;
}

/**
 * Room for `blocks` more blocks and `revokes` more releases in the caller's
 * open handle on `em`, never by a wait. 0, also without a journal; 1 when there
 * is none, for a caller that then ends its handle where the volume is whole and
 * opens the next, as a truncation does with its file on the orphan list; or
 * -errno.
 */
int ext2_tx_more(struct ext2_mount *em, uint32_t blocks, uint32_t revokes)
{
    struct ext2_tx *tx;

    if (!em->journal) {
        return 0;
    }
    tx = tx_need(em, "more room");
    return tx ? jbd2_extend(&tx->handle, blocks, revokes) : -EIO;
}

/**
 * Room for `blocks` blocks and `revokes` releases in all in the caller's open
 * handle on `em`, what it has left among them. 0 when it has that or gets it
 * without a wait, also without a journal. 1 when it had to be ended and opened
 * again with that room, in the same `ext2_tx`, so that its opener ends it as
 * before: the changes so far may then be on the disk without those that follow,
 * and an inode's next change is noted again (`ext2_tx_note`).
 *
 * So at each call the volume is whole, as in a long release with the file on
 * the orphan list and its inode stored, and the caller holds nothing that
 * `ext2_tx_begin` forbids. A handle that another call has joined, or that has
 * one on another mount inside it, is never opened again, since its opener's
 * changes belong together: without the room that is a defect of the caller,
 * refused with -EIO and a record, and the handle stays as it was. Any other
 * error, the one that aborted the journal, -ENOSPC for more than a transaction
 * holds or -ENOMEM on a device that is lost, closes a handle that is not
 * shared: `ext2_tx_end` then does nothing, and every later change is refused.
 */
int ext2_tx_room(struct ext2_mount *em, uint32_t blocks, uint32_t revokes)
{
    struct ext2_tx *tx;
    uint32_t more, more_revokes;
    int rc = 0, sync;

    if (!em->journal) {
        return 0;
    }
    tx = tx_need(em, "room for more");
    if (!tx) {
        return -EIO;
    }
    more = blocks > tx->handle.blocks ? blocks - tx->handle.blocks : 0;
    more_revokes = revokes > tx->handle.revokes ? revokes - tx->handle.revokes : 0;
    if ((more | more_revokes) != 0) {
        rc = jbd2_extend(&tx->handle, more, more_revokes);
    }
    if (rc == 0) {
        return 0;
    }
    if (tx->joins != 0 || current_proc->fs_tx != tx) {
        if (rc > 0) {
            klog(KLOG_WARN, "ext2", "no room for %lu blocks in a handle that others share: refused",
                 (unsigned long)blocks);
            rc = -EIO;
        }
        return rc;
    }
    sync = tx->handle.sync;
    tx_stop(tx);
    if (rc < 0) {
        return rc;
    }
    rc = tx_start(em, tx, blocks, revokes);
    if (rc != 0) {
        return rc;
    }
    tx->handle.sync = sync;
    return 1;
}

/** Close `tx`, which `ext2_tx_begin` opened with 0; one that joined another
 * leaves that open. The changes made in it reach the disk together or not at
 * all, at a commit this does not wait for (`ext2_tx_wait`). The last put of a
 * file inside a handle is left for after it, as under a file lock: the unlock
 * of the caller's node ends the file, and a caller without a node's lock calls
 * `ext2_em_reap` and `dcache_drain` itself. */
void ext2_tx_end(struct ext2_tx *tx)
{
    if (tx->joined) {
        tx->joined->joins--;
        tx->joined = 0;
    }
    if (tx->em) {
        tx_stop(tx);
    }
}

/**
 * Leave to change the bytes [`at`, `at` + `len`) of the held buffer `b`, blocks
 * of `em`'s metadata, asked before the first byte changes. With `fresh` the
 * block was allocated in this handle and what it holds is nobody's. Memory that
 * is short is waited for (`tx_again`). 0, also without a journal, or -errno
 * with nothing to be changed: -EIO with no handle open, or the error that
 * aborted the journal.
 */
int ext2_tx_access(struct ext2_mount *em, struct bbuf *b, uint32_t at, uint32_t len, int fresh)
{
    struct ext2_tx *tx;
    int rc = 0;

    if (!em->journal) {
        return 0;
    }
    tx = tx_need(em, "a change of a block");
    if (!tx) {
        return -EIO;
    }
    while (rc == 0 && len > 0) {
        uint32_t take = em->block_size - (at & (em->block_size - 1));

        if (take > len) {
            take = len;
        }
        do {
            rc = jbd2_access(&tx->handle, b, at, take, fresh);
        } while (tx_again(em, rc));
        at += take;
        len -= take;
    }
    return rc;
}

/** The change `ext2_tx_access` gave leave for is made, in the same hold of
 * `b`: 1 when the journal has it, which then says when the block may go to its
 * place, so that the caller marks nothing dirty; 0 without a journal, for the
 * caller to mark it. */
int ext2_tx_dirty(struct ext2_mount *em, struct bbuf *b, uint32_t at, uint32_t len)
{
    struct ext2_tx *tx;

    if (!em->journal) {
        return 0;
    }
    tx = tx_open(em);
    while (tx && len > 0) {
        uint32_t take = em->block_size - (at & (em->block_size - 1));

        if (take > len) {
            take = len;
        }
        jbd2_dirty(&tx->handle, b, at, take);
        at += take;
        len -= take;
    }
    return 1;
}

/**
 * Block `blk`, which held metadata, is released in the caller's handle: a
 * directory's block, a pointer block, a block of an extent tree or of
 * attributes, the target of a long symbolic link. No older image of it reaches
 * the volume after this, by a write in place or by a replay, so that a file may
 * have the block for data, which no journal keeps. Asked before the block's bit
 * is cleared. The caller holds no buffer.
 *
 * The number may come from a damaged pointer. One of the volume's own tables,
 * or past its end (`ext2_data_block_ok`), is not forgotten, as Linux's
 * `ext4_free_blocks` judges a number before `ext4_forget`: the changes other
 * files have there would be lost, from this transaction and from a replay of
 * older ones. The free that follows refuses it and reports it. 0, also then and
 * without a journal, or -errno.
 */
int ext2_tx_forget(struct ext2_mount *em, ext2_blk_t blk)
{
    struct ext2_tx *tx;
    int rc;

    if (!em->journal) {
        return 0;
    }
    tx = tx_need(em, "the release of a block");
    if (!tx) {
        return -EIO;
    }
    if (!ext2_data_block_ok(em, blk)) {
        return 0;
    }
    do {
        rc = jbd2_forget(&tx->handle, blk);
    } while (tx_again(em, rc));
    return rc;
}

/** Block `blk`, which the caller's handle took from the allocator, goes back to
 * it in the same handle (`jbd2_untake`): it needs no room, so that it cannot be
 * refused for a commit that waits. Asked before the block's bit is cleared. The
 * caller holds no buffer. 0, also without a journal, or -errno. */
int ext2_tx_untake(struct ext2_mount *em, ext2_blk_t blk)
{
    struct ext2_tx *tx;

    if (!em->journal) {
        return 0;
    }
    tx = tx_need(em, "the return of a block");
    return tx ? jbd2_untake(&tx->handle, blk) : -EIO;
}

/** The `len` bytes of file `n` from `from` on, in blocks or below a size that
 * the caller's handle gives the file, are on the disk before that handle's
 * commit, so that no stop leaves the file with what stood there before them.
 * They are in the cache by the end of the handle, or in a mapped page. 0, also
 * without a journal, or -errno. */
int ext2_tx_data(struct ext2_mount *em, const struct ext2_node *n, uint64_t from, uint64_t len)
{
    struct ext2_tx *tx;
    int rc;

    if (!em->journal || len == 0) {
        return 0;
    }
    tx = tx_need(em, "new data");
    if (!tx) {
        return -EIO;
    }
    do {
        rc = jbd2_data_add(&tx->handle, n->ino, from, from + len - 1);
    } while (tx_again(em, rc));
    return rc;
}

/** Leave unwritten what is dirty of regular file `n`, which is removed and has
 * no holder, as Linux's `ext4_evict_inode` drops the file's pages; nothing
 * without a journal. The transaction that commits keeps what it waits for
 * (`jbd2_data_due`), since the removal is in a later one, and a stop between
 * the two brings the file back. That goes by the inode's number, which a new
 * file may have at once: of a file made after that transaction nothing is due,
 * and what was dirty before it was made is the older file's. The caller has no
 * buffer, and has not given the file's blocks back yet. */
void ext2_tx_data_drop(struct ext2_mount *em, const struct ext2_node *n)
{
    uint64_t since = 0, closed_at;
    uint32_t tid;

    if (!em->journal) {
        return;
    }
    if (jbd2_data_due(em->journal, n->ino, &tid, &closed_at)) {
        if (n->made_tid == 0 || !jbd2_tid_before(tid, n->made_tid)) {
            return;
        }
        since = n->made_at;
    }
    bcache_drop_owned(em->dev, n->ino, since);
}

/**
 * Leave unwritten what the cache has dirty of the `count` blocks from `blk`
 * on, data of regular file `n`, which the caller's handle takes out of the
 * file: a truncation, a punched hole or the end of a removed file. Linux drops
 * the pages there (`truncate_pagecache` in `ext4_setattr`,
 * `truncate_pagecache_range` in `ext4_punch_hole`, fs/ext4/inode.c). Nothing
 * without a journal.
 *
 * The handle's transaction has the file without the blocks, so its commit
 * needs none of their data, and an older one has its data on the disk, but for
 * the one that commits now: it may name the blocks, and a stop after its commit
 * brings them back, so it gets what was dirty of the file when it closed
 * (`jbd2_data_due`, as Linux's `jbd2_journal_begin_ordered_truncate`). What
 * went dirty later it does not write (`ext2_commit_data`), and that goes. So
 * this is asked inside the handle and not before it: a transaction that was
 * closing then could name the data and commit before the blocks leave the
 * file. Called before the blocks go back to the allocator. The caller holds no
 * buffer.
 */
void ext2_tx_data_cut(struct ext2_mount *em, const struct ext2_node *n, ext2_blk_t blk,
                      uint32_t count)
{
    uint64_t since = 0;
    uint32_t tid;

    if (!em->journal || (n->mode & S_IFMT_) != S_IFREG_) {
        return;
    }
    (void)jbd2_data_due(em->journal, n->ino, &tid, &since);
    bcache_drop_range(em->dev, n->ino, blk << (em->block_shift - 9),
                      (uint64_t)count << (em->block_shift - 9), since);
}

/** Note in `n` that the caller's handle has changed its inode, for an `fsync`
 * to wait for; with `data` in a way `fdatasync` waits for too, the size or the
 * map and not a time alone, as Linux's `ext4_update_inode_fsync_trans`. The
 * caller has `n`'s lock. */
void ext2_tx_note(struct ext2_mount *em, struct ext2_node *n, int data)
{
    struct ext2_tx *tx = em->journal ? tx_open(em) : 0;

    if (tx) {
        n->sync_tid = tx->handle.tx->tid;
        if (data) {
            n->datasync_tid = n->sync_tid;
        }
    }
}

/** The ID of the transaction that the caller's open handle on `em` is in, for
 * what waits for its commit; 0 without such a handle. */
uint32_t ext2_tx_tid(const struct ext2_mount *em)
{
    struct ext2_tx *tx = em->journal ? tx_open(em) : 0;

    return tx ? tx->handle.tx->tid : 0;
}

/** Wait until the change that `ext2_tx_note` put down as `tid` is on the
 * medium, asking for its commit. The caller has no handle and no buffer. 0,
 * also without a journal, or the error that aborted it. */
int ext2_tx_wait(struct ext2_mount *em, uint32_t tid)
{
    return em->journal ? jbd2_commit_wait(em->journal, tid) : 0;
}
