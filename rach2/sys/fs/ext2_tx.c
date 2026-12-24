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

/**
 * Open the handle `tx`, on the caller's stack until `ext2_tx_end`, for changes
 * of at most `blocks` blocks of metadata of `em` and releases of `revokes`
 * more, as `ext4_journal_start` does. The blocks are counted once each however
 * often they change: the inode's table block, the directory's blocks and their
 * index, a bitmap and a descriptor for each group, the superblock. Inside
 * another handle of the caller's on the same mount it joins that one, whose
 * room its opener reckoned for both.
 *
 * It may wait for a commit, and the commit for every open handle. So the caller
 * has its nodes' locks already and takes no other node's before the end, holds
 * no buffer, no group's lock and neither `em->batch` nor `em->super`, and
 * brings in no page of a user's buffer inside it. 0; -ENOSPC for more than a
 * transaction holds; or the error that aborted the journal.
 */
int ext2_tx_begin(struct ext2_mount *em, struct ext2_tx *tx, uint32_t blocks, uint32_t revokes)
{
    int rc;

    tx->em = 0;
    tx->joined = 0;
    if (!em->journal) {
        return 0;
    }
    if (!current_proc) {
        return -EPERM;
    }
    tx->joined = tx_open(em);
    if (tx->joined) {
        return 0;
    }
    rc = jbd2_start(em->journal, &tx->handle, blocks, revokes);
    if (rc == 0) {
        tx->em = em;
        tx->outer = current_proc->fs_tx;
        current_proc->fs_tx = tx;
    }
    return rc;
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

/** Close `tx`, which `ext2_tx_begin` opened with 0; one that joined another
 * leaves that open. The changes made in it reach the disk together or not at
 * all, at a commit this does not wait for (`ext2_tx_wait`). */
void ext2_tx_end(struct ext2_tx *tx)
{
    if (tx->em) {
        current_proc->fs_tx = tx->outer;
        tx->em = 0;
        jbd2_stop(&tx->handle);
    }
}

/**
 * Leave to change the bytes [`at`, `at` + `len`) of the held buffer `b`, blocks
 * of `em`'s metadata, asked before the first byte changes. With `fresh` the
 * block was allocated in this handle and what it holds is nobody's. 0, also
 * without a journal, or -errno with nothing to be changed: -EIO with no handle
 * open, -ENOMEM, or the error that aborted the journal.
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
        rc = jbd2_access(&tx->handle, b, at, take, fresh);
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
 * is cleared. The caller holds no buffer. 0, also without a journal, or -errno.
 */
int ext2_tx_forget(struct ext2_mount *em, ext2_blk_t blk)
{
    struct ext2_tx *tx;

    if (!em->journal) {
        return 0;
    }
    tx = tx_need(em, "the release of a block");
    return tx ? jbd2_forget(&tx->handle, blk) : -EIO;
}

/** The `len` bytes of file `n` from `from` on, new to blocks that the caller's
 * handle gives the file, are on the disk before that handle's commit, so that
 * no stop leaves the file with what another had there. They are in the cache
 * already, or in a mapped page. 0, also without a journal, or -errno. */
int ext2_tx_data(struct ext2_mount *em, const struct ext2_node *n, uint64_t from, uint64_t len)
{
    struct ext2_tx *tx;

    if (!em->journal || len == 0) {
        return 0;
    }
    tx = tx_need(em, "new data");
    return tx ? jbd2_data_add(&tx->handle, n->ino, from, from + len - 1) : -EIO;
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

/** Wait until the change that `ext2_tx_note` put down as `tid` is on the
 * medium, asking for its commit. The caller has no handle and no buffer. 0,
 * also without a journal, or the error that aborted it. */
int ext2_tx_wait(struct ext2_mount *em, uint32_t tid)
{
    return em->journal ? jbd2_commit_wait(em->journal, tid) : 0;
}
