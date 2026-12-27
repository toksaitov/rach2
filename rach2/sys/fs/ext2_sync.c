/*
 * ext2_sync.c: what makes ext2's changes durable: the sync of a mount, the
 * lists of the blocks files share, and fsync and fdatasync.
 */

#include "ext2_internal.h"
#include "../mm/filemap.h"
#include "jbd2.h"

/**
 * Empty every node's list of shared blocks for a write of the whole device
 * that starts now, which puts all of them on the device: a list left behind
 * would make the next `fsync` beside its node write that file for nothing
 * (`table_unsynced`). The node keeps `unlisted` and a list lost with its
 * node `device_lost` until `ext2_device_write_end`, so that an `fsync`
 * meanwhile does not take their blocks for written. A pending batch keeps the
 * lists, since what they name may be in its images and not yet in the cache.
 * Only the nodes on `em->listed` have a list or a mark to change. Takes
 * `em->table_lock`, under which a node leaves the table with its list
 * (`ext2_node_drop`), and `em->share_lock`.
 */
void ext2_device_write_begin(struct ext2_mount *em)
{
    struct ext2_node *n, *next;
    uint32_t flags = ext2_table_lock(em);

    spin_lock(&em->share_lock);
    em->device_writes++;
    if (!ext2_batch_pending(em)) {
        for (n = em->listed; n; n = next) {
            next = n->listed_next;
            n->unlisted |= n->nshared || n->shared_over;
            n->nshared = n->shared_over = 0;
            ext2_node_relist(em, n);
        }
        em->device_lost |= em->shared_lost;
        em->shared_lost = 0;
    }
    spin_unlock(&em->share_lock);
    ext2_table_unlock(em, flags);
}

/**
 * End a write of the whole device. The last one ending has put what the
 * lists named on the device, or failed, which leaves the mount read-only,
 * so that every later `fsync` writes the device and reports the failure.
 * Takes the locks `ext2_device_write_begin` does.
 */
void ext2_device_write_end(struct ext2_mount *em)
{
    struct ext2_node *n, *next;
    uint32_t flags = ext2_table_lock(em);

    spin_lock(&em->share_lock);
    if (--em->device_writes == 0) {
        for (n = em->listed; n; n = next) {
            next = n->listed_next;
            n->unlisted = 0;
            n->lost_list &= em->shared_lost;
            ext2_node_relist(em, n);
        }
        em->device_lost = 0;
    }
    spin_unlock(&em->share_lock);
    ext2_table_unlock(em, flags);
}

/**
 * Write the device's dirty buffers and flush the disk's cache, with no lock
 * of the mount held, as `vfs_sync_all` does, so that a disk that takes
 * seconds holds up no other call on the mount; a change made meanwhile is
 * the next sync's. A failure is recorded as the batch's error. 0, or
 * -errno.
 */
int ext2_em_write_out(struct vfs_mount *mnt)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    int rc;

    ext2_device_write_begin(em);
    rc = bcache_sync(em->dev);
    if (rc == 0) {
        rc = block_flush(em->dev);
    }
    ext2_device_write_end(em);
    if (rc != 0) {
        rc = ext2_writeback_error(em, rc);
    }
    return rc;
}

/** Whether what the block cache has of the inode of `n` is behind the node: a
 * change of it is not stored, or the file has fresh blocks or a size that wait
 * for its data (ext2_fresh.c). */
int ext2_node_behind(const struct ext2_node *n)
{
    return n->unstored || n->fresh;
}

/** Whether node `n` owes a store: it is behind (`ext2_node_behind`), or it is
 * fenced (`n->fenced`), whose store is refused, so that a sync, the valid bit
 * and a remount's check count it as one that failed. */
int ext2_node_owes(const struct ext2_node *n)
{
    return ext2_node_behind(n) || n->fenced;
}

/** Store the inode of `n`, on a volume with a journal in a handle of its own
 * and after its fresh blocks (`ext2_fresh_end`). 0 or -errno, with the mark
 * kept. */
static int node_store(struct ext2_mount *em, struct ext2_node *n)
{
    struct ext2_tx tx;
    int rc = ext2_fresh_end(em, n);

    if (rc != 0 || (!n->unstored && !n->fenced)) {
        return rc;
    }
    rc = ext2_tx_begin(em, &tx, 2, 0);
    if (rc == 0) {
        rc = ext2_inode_store(em, n);
        ext2_tx_note(em, n, 1);
        ext2_tx_end(&tx);
    }
    return rc;
}

/**
 * Store node `n`, which the caller holds, when it has its mark
 * (`n->unstored`) and the mount still writes, under the node's lock and
 * inside admission (`ext2_em_enter_node`), as Linux's syncfs runs under
 * `s_umount` taken shared (fs/sync.c:159-161) and a remount takes it
 * exclusive (fs/namespace.c:3131): admission is that gate here, so no remount
 * runs between the store's sleeps, and no writer the remount let in after
 * can have its newer image overwritten by this older one, or its mark
 * cleared. The caller is not the gate's owner (`node_store_owned`) and holds
 * no file lock. 0, or the store's -errno, which was reported where it arose
 * (`ext2_inode_write`) or is a device's, with the mark kept.
 */
int ext2_node_write_marked(struct ext2_mount *em, struct ext2_node *n)
{
    int rc = 0;

    if (!ext2_node_owes(n)) {
        return 0;
    }
    ext2_em_enter_node(em, n);
    if (ext2_node_owes(n) && ext2_writes(em)) {
        rc = node_store(em, n);
    }
    ext2_em_finish_node(em, n);
    return rc;
}

/**
 * Store node `n`, which the caller holds, when it has its mark, for the
 * gate's owner: a remount or a shutdown that closed admission and waited out
 * every writer (`ext2_em_close`, `ext2_em_close_until`), as the holder of
 * Linux's `s_umount` taken exclusive. No node changes then but one that its
 * last holder ends, which a settle does not take, so the store takes no node
 * lock: a writer asleep at the gate may hold it. 0, or the store's -errno, as
 * `ext2_node_write_marked` says.
 */
static int node_store_owned(struct ext2_mount *em, struct ext2_node *n)
{
    return ext2_node_owes(n) ? node_store(em, n) : 0;
}

/* The nodes `marked_next` passes in one hold of `em->table_lock`, under which
 * interrupts are off and no lookup goes on. */
#define NODES_A_STEP 256

/**
 * The next node on the mount's list after `at`, or the first for a NULL `at`,
 * that owes a store (`ext2_node_owes`), held for the caller, or NULL. One whose
 * last put left it on `em->reap` is live again (`ext2_node_take_owed`), since
 * nobody may store it there before the mount is open. `at`, which the caller
 * holds, keeps the place in the list and is put here. A long list is passed in
 * steps, each ending at a node held in the same way, a linked one, whose put
 * drains nothing, as Linux's walks of `s_inodes` hold an inode to let
 * `s_inode_list_lock` go (fs/drop_caches.c:19). The caller holds no file lock.
 */
static struct ext2_node *marked_next(struct ext2_mount *em, struct ext2_node *at)
{
    struct ext2_node *n;
    int owes;

    do {
        uint32_t flags = ext2_table_lock(em);
        int passed = 0;

        owes = 0;
        for (n = at ? at->next : em->nodes; n; n = n->next) {
            owes = ext2_node_owes(n) ? ext2_node_take_owed(em, n) : 0;
            if (owes || (++passed >= NODES_A_STEP && !n->unlinked && ext2_node_hold_live(n))) {
                break;
            }
        }
        ext2_table_unlock(em, flags);
        if (owes == NODE_REVIVED) {
            ext2_em_leave(em);
        }
        if (at) {
            ext2_put(em->mnt, at);
        }
        at = n;
    } while (n && !owes);
    return n;
}

/**
 * Store every node of the mount that has its mark, as Linux's
 * `sync_filesystem` writes every dirty inode (fs/sync.c) and an unmount
 * syncs before it evicts (fs/super.c:618-640): each held across its store,
 * inside admission (`ext2_node_write_marked`), or by the gate's owner, which
 * `owner` names, without the node's lock (`node_store_owned`), and until the
 * next is held (`marked_next`), so that the walk of the list survives the
 * sleeps and a node's last put. The walk goes on past a failure. A file whose
 * fresh blocks stay untold, as when a node of its tree cannot be read, has the
 * failure in its own error sequence (`vfs_ino_err_set`), so that syncfs(2) and
 * the file's syncs report it, as Linux's ext4 has one of its `writepages`; but
 * not one refused memory, which has lost nothing and keeps its mark for the
 * next pass. The caller holds no file lock and the mount writes. 0, or the
 * first failure's -errno, reported where it arose.
 */
int ext2_nodes_settle(struct ext2_mount *em, int owner)
{
    struct ext2_node *n = 0;
    int rc = 0;

    while ((n = marked_next(em, n)) != 0) {
        int err = owner ? node_store_owned(em, n) : ext2_node_write_marked(em, n);

        if (err != 0 && err != -ENOMEM && n->fresh) {
            vfs_ino_err_set(em->mnt, n->ino, err);
        }
        if (err != 0 && rc == 0) {
            rc = err;
        }
    }
    return rc;
}

/**
 * Make the kept frees (`ext2_late_free`) for a sync or the mount's writeback,
 * those whose first is as old as the tick `before`, or every one with `before`
 * ~0. Both come from outside admission and are counted as a writer meanwhile,
 * so that a remount or a shutdown waits for the frees under way
 * (`ext2_em_close`): it would find none kept, write the valid bit and refuse
 * their clears, and the blocks would stay taken on a volume marked clean. With
 * the gate closed the call makes none and does not wait, since the gate's owner
 * makes them in its own sync or drops them (`ext2_late_drop`). 1 after a free,
 * 0 with none made, or the -errno of a failed device.
 */
static int late_free_admitted(struct ext2_mount *em, uint64_t before)
{
    int rc;

    if (!ext2_em_admit(em)) {
        return 0;
    }
    rc = ext2_late_old(em, before);
    ext2_em_leave(em);
    return rc;
}

/* ---- a sync on a volume with a journal ---- */

/**
 * The `data` of `jbd2_ops`, which a commit of the journal of mount `arg` calls
 * for each file it has new data of: file `file`'s dirty blocks of the cache are
 * on the device when it returns, without the disk's flush. A store through a
 * shared mapping takes its block when the page is written to the file
 * (mm/filemap.c), so the data of a block that a transaction took is in the
 * cache by then, and no page is looked at here. All of the file's go, not the
 * bytes from `first` to `last` alone, since the cache knows a block's file and
 * not its place there; a buffer with blocks of several files goes with each of
 * them (`ext2_data_mark`). What went dirty after the mark `upto` stays: a file
 * replaced after its transaction closed gives its number to the next one made,
 * whose data that commit does not wait for, as Linux's does not. Takes no lock
 * of a node. 0 or -errno.
 */
int ext2_commit_data(void *arg, uint64_t file, uint64_t first, uint64_t last, uint64_t upto)
{
    struct ext2_mount *em = arg;

    (void)first;
    (void)last;
    return bcache_sync_owned_upto(em->dev, file, upto);
}

/** The newest transaction of `j` that a change made before now can be in: the
 * running one, or without one the one that commits, or the last committed. */
static uint32_t journal_newest(struct jbd2 *j)
{
    uint32_t flags = spin_lock_irqsave(&j->lock);
    uint32_t tid = j->running ? j->running->tid : j->committing ? j->committing->tid : j->done_tid;

    spin_unlock_irqrestore(&j->lock, flags);
    return tid;
}

/** Commit all that has changed on the volume of `em`, whose journal is open and
 * stays so, by the caller's admission or its hold (`ext2_journal_hold`), and
 * wait. The caller has no handle and no buffer. 0, or the error that aborted
 * the journal. */
int ext2_commit_all(struct ext2_mount *em)
{
    return ext2_tx_wait(em, journal_newest(em->journal));
}

/** Whether the commit of transaction `tid` is still to flush the disk, and so
 * puts what the device has answered by now on the medium too: it has blocks to
 * log and none of them has been sent. */
static int commit_flushes(struct jbd2 *j, uint32_t tid)
{
    uint32_t flags = spin_lock_irqsave(&j->lock);
    const struct jbd2_tx *tx = j->running && j->running->tid == tid         ? j->running
                               : j->committing && j->committing->tid == tid ? j->committing
                                                                            : 0;
    int will = tx && tx->nblocks > 0 && tx->state < JBD2_TX_LOGGING;

    spin_unlock_irqrestore(&j->lock, flags);
    return will;
}

/** The newest transaction of the journal of `em` (`journal_newest`), or 0 with
 * none open. */
static uint32_t mount_newest(struct ext2_mount *em)
{
    struct jbd2 *j = ext2_journal_hold(em);
    uint32_t tid = j ? journal_newest(j) : 0;

    if (j) {
        ext2_journal_let(em);
    }
    return tid;
}

/**
 * The transaction an `fsync` of `n` waits for, or an `fdatasync` with
 * `data_only`: the last that changed the inode, or its size or map
 * (`ext2_tx_note`). A node keeps no such note from before it was loaded, nor a
 * directory one of its names, so either waits for all there is, and a file has
 * its note from then on, as Linux's `ext4_iget` gives an inode the running
 * transaction's ID. The journal is not held while the node's lock is waited
 * for: a change that comes between has a note of its own.
 */
static uint32_t node_tid(struct ext2_mount *em, struct ext2_node *n, int data_only)
{
    uint32_t tid = data_only ? n->datasync_tid : n->sync_tid;

    if ((n->mode & S_IFMT_) != S_IFREG_) {
        return mount_newest(em);
    }
    if (tid == 0) {
        tid = mount_newest(em);
        ext2_node_lock(n);
        n->sync_tid = n->sync_tid ? n->sync_tid : tid;
        n->datasync_tid = n->datasync_tid ? n->datasync_tid : tid;
        tid = data_only ? n->datasync_tid : n->sync_tid;
        ext2_node_unlock(n);
    }
    return tid;
}

/**
 * Put what node `n` of a volume with a journal has changed on the medium, as
 * Linux's `ext4_sync_file`: its data goes to the device, then the transaction
 * is waited for that has its inode, or for `data_only` its size and map
 * (`node_tid`). A write over blocks the file had changes neither, and its bytes
 * wait all the same: the disk is flushed here when no commit does that after
 * them, which the journal of a volume on a loop device over this file stands
 * on. The mapped pages of the file are in the cache already (`vfs_fsync`'s
 * callers). The caller has no handle and no buffer; it may hold `n`'s lock,
 * since no commit takes one. Once the journal has ended, with the mount's
 * writing, everything is on the medium. A mount that a failed write stopped can
 * tell the volume no fresh block, so a file that has some is -EIO each time.
 * What the log has otherwise than the cache, since the disk refused data, is
 * logged whole before the return (`ext2_refused_relog`); the refusal itself is
 * no error here. 0, or the error that aborted the journal, or -errno.
 */
int ext2_node_commit(struct ext2_mount *em, struct ext2_node *n, int data_only)
{
    uint32_t tid = node_tid(em, n, data_only);
    struct jbd2 *j = ext2_journal_hold(em);
    int rc, flushes;

    if (!j) {
        return em->mnt->write_error;
    }
    rc = *(const volatile int *)&j->error;
    if (rc == 0 && n->fresh && !ext2_writes(em)) {
        rc = -EIO;
    }
    if (rc == 0 && (n->mode & S_IFMT_) == S_IFREG_) {
        rc = ext2_commit_data(em, n->ino, 0, ~(uint64_t)0, ~(uint64_t)0);
    }
    flushes = commit_flushes(j, tid);
    if (rc == 0) {
        rc = ext2_tx_wait(em, tid);
    }
    rc = rc == 0 ? ext2_refused_relog(em, j) : rc;
    if (rc == 0 && !flushes) {
        rc = bcache_flush(em->dev);
    }
    ext2_journal_let(em);
    return rc;
}

/** `ext2_node_commit` for a call that changed the data of `n` on a strict
 * mount, under the node's lock: -EIO too when the disk refused some of it,
 * which is no failure of the mount. */
int ext2_node_commit_strict(struct ext2_mount *em, struct ext2_node *n)
{
    int rc = ext2_node_commit(em, n, 0);

    return rc == 0 && ext2_refused_of(em, n->ino) ? -EIO : rc;
}

/**
 * The work of `sync` on a volume with a journal: the final puts left on
 * `em->reap` done, every marked node stored, as `ext2_sync_volume` says of
 * `owner` and `*settle`, the files' data and what older commits left written to
 * the device, and then all that has changed committed. The data goes first so
 * that the commit, which other writers wait for, has little of it left. The
 * superblock's counts are written at the unmount alone, since the journal's own
 * mark says that the volume needs its recovery. The journal is held from the
 * stores on, which wait for admission: one that has ended meanwhile, with the
 * mount's writing, left everything on the medium. A mount that a failed write
 * stopped with fresh blocks left is -EIO (`ext2_node_commit`). 0 or -errno.
 */
static int sync_logged(struct ext2_mount *em, int *settle, int owner)
{
    struct jbd2 *j;
    int rc, flushes;

    ext2_em_reap(em);
    if (ext2_writes(em)) {
        *settle = ext2_nodes_settle(em, owner);
    }
    j = ext2_journal_hold(em);
    if (!j) {
        return em->mnt->write_error;
    }
    rc = *(const volatile int *)&j->error;
    if (rc == 0 && em->fresh && !ext2_writes(em)) {
        rc = -EIO;
    }
    if (rc == 0) {
        rc = bcache_sync_unflushed(em->dev);
    }
    flushes = commit_flushes(j, journal_newest(j));
    if (rc == 0) {
        rc = ext2_commit_all(em);
    }
    rc = rc == 0 ? ext2_refused_relog(em, j) : rc;
    if (rc == 0 && !flushes) {
        rc = bcache_flush(em->dev);
    }
    ext2_journal_let(em);
    return rc;
}

/**
 * Give the pages of `n` that a store through a shared mapping has changed their
 * blocks and put their bytes in the cache, each in a handle of its own that
 * names them for its commit, before a rename puts `n`'s name in place of
 * another file's: the commit that has the name then has the bytes first, as
 * Linux's `ext4_alloc_da_blocks` sees to. Waits for no write of them; without
 * such a page, and on a volume without a journal, it returns at once. The
 * caller may hold `n`'s lock, as a rename does, which each write takes again.
 * It has no handle and is not admitted yet (`ext2_em_admit`), since each write
 * is, and would wait at the gate of a remount that waits for the caller. 0, or
 * the error of the first page that could not be written, which the file's next
 * `fsync` reports as well.
 */
int ext2_data_place(struct ext2_mount *em, struct ext2_node *n)
{
    if (!em->journal || !filemap_disk_stores(em->mnt, n->ino)) {
        return 0;
    }
    return filemap_write_file(em->mnt, n->ino);
}

/**
 * The work of `sync`: the batch drained, the final puts left on `em->reap`
 * done, the kept frees made (`late_free_admitted`) and every marked node
 * stored (`ext2_nodes_settle`) on a mount that writes, both by the gate's owner
 * when `owner` is set, which is not admitted again (`ext2_late_free`), and,
 * on one that keeps its state, the superblock's free counts and state
 * left dirty under `em->super`, then the device's dirty buffers written and
 * the disk's cache flushed with no lock held (`ext2_em_write_out`). The
 * caller holds no file lock. Returns the result of the writes, with a
 * failure recorded as the batch's error and for the descriptions' syncs to
 * report (`ext2_writeback_error`), and the settle's into `*settle`: a store
 * that failed was reported where it arose or is a device's, so it fails no
 * write and records nothing more, and its node keeps its mark for the next
 * sync. The valid bit is written only after a settle that left none
 * (`finish_writes`).
 *
 * The superblock is noted only on a mount that keeps its state
 * (`ext2_keeps_state`). A sync is outside admission, so a remount read-only
 * can finish while it sleeps on block 0; the mode is asked again under
 * `em->super`, under which that remount ends it, as Linux orders
 * `sync_filesystem` and a remount by `s_umount`. A mount made read-only or
 * stopped meanwhile keeps its superblock as it was written, and no write is
 * refused. On a volume with a journal `sync_logged` does all of this. A file
 * whose data the disk refused has its error by the return, which is not the
 * sync's (`ext2_refused_tell`).
 */
int ext2_sync_volume(struct vfs_mount *mnt, int *settle, int owner)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    int rc;

    *settle = 0;
    if (em->log.used || em->journal) {
        rc = sync_logged(em, settle, owner);
        ext2_refused_tell(em);
        return rc != 0 ? ext2_writeback_error(em, rc) : 0;
    }
    rc = ext2_writeback_drain(em);
    ext2_em_reap(em);
    if (rc == 0) {
        rc = owner ? ext2_late_free(em) : late_free_admitted(em, ~(uint64_t)0);
        rc = rc < 0 ? rc : 0;
    }
    if (rc == 0 && ext2_writes(em)) {
        *settle = ext2_nodes_settle(em, owner);
    }
    if (rc == 0 && ext2_keeps_state(em)) {
        ext2_volume_fetch(em, 0);
        ext2_super_lock(em);
        if (ext2_keeps_state(em)) {
            rc = ext2_sb_note(em);
        }
        ext2_super_unlock(em);
    }
    rc = rc != 0 ? ext2_writeback_error(em, rc) : ext2_em_write_out(mnt);
    ext2_refused_tell(em);
    return rc;
}

/**
 * `ext2_sync_volume`, by the gate's owner when `owner` is set: the result of
 * its writes alone. A store that failed was reported where it arose or is a
 * device's, and its node keeps its mark, which withholds the valid bit
 * (`finish_writes`), so it fails no sync and no unmount, as Linux's
 * `generic_shutdown_super` ignores `sync_filesystem` (fs/super.c:618) and the
 * writeback drops a `write_inode` failure (fs/fs-writeback.c:2028).
 */
int ext2_sync_by(struct vfs_mount *mnt, int owner)
{
    int settle;

    return ext2_sync_volume(mnt, &settle, owner);
}

/** The `sync` of `vfs_ops`: `ext2_sync_by` a caller that does not own the gate.
 * */
int ext2_sync(struct vfs_mount *mnt)
{
    return ext2_sync_by(mnt, 0);
}

/**
 * The `writeback` of `vfs_ops`: the file-write batch drained into the cache
 * once its first byte is as old as `before`, as
 * Linux's flusher writes an inode's pages back once the inode has been
 * dirty for `dirty_expire_centisecs` (`wb_check_old_data_flush`,
 * fs/fs-writeback.c), and the kept frees made once the first is as old
 * (`late_free_admitted`). The drain writes only what the cache must free for
 * its copies (`bcache_reserve`), and the cache's write-back of the rest is
 * the flusher's. A mount that a fault made read-only (`ext2_mark_error`)
 * drains the writes it accepted before, as Linux's flusher writes the dirty
 * pages of a file system made read-only; one that does not write
 * (`ext2_writes`), a failed one among them, waits for a sync, which tries
 * the device again. The batch's age and the mount's mode are read without
 * their locks, a look that the next turn corrects. Files being written on a
 * volume with a journal have their data written and their blocks told at every
 * turn, whatever `before` is (`ext2_fresh_turn`), since no commit does the
 * first. 1 after a drain, 0 when there was nothing old enough, or the drain's
 * -errno, recorded as the batch's error.
 */
int ext2_writeback_old(struct vfs_mount *mnt, uint64_t before)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    int rc;

    if (ext2_writes(em)) {
        (void)late_free_admitted(em, before);
        ext2_fresh_turn(em);
    }
    if (!ext2_writes(em) || !ext2_batch_pending(em) || em->wb->born > before) {
        return 0;
    }
    rc = ext2_writeback_drain(em);
    return rc == 0 ? 1 : rc;
}

/** On a mount that writes back, write the device's dirty buffers in runs,
 * without the disk's flush, once they pass the dirty limit
 * (`bcache_dirty_level`), as Linux's `balance_dirty_pages` holds a writer
 * back there while its dirty pages are written; below it the flusher does
 * the writing (writeback.h). Only a process that has itself written
 * EXT2_BALANCE_SHARE bytes since it last did so pays, as Linux throttles
 * each task by its own rate: a drain runs on whoever comes next, and a
 * program that exits or logs a line would otherwise write what others
 * dirtied, for seconds. Inside a change of names (`vfs_seq_mine`) the
 * write-back is put off to the change's end (`vfs_seq_end`), since
 * every walk of a path waits while one is under way, and a stat of another
 * process waited seconds; ext2's own operations on names run before their
 * change begins (`names_after_call`). It is put off too while the thread holds
 * a file's lock that others wait for (`writeback_put_off`). Inside a handle
 * nothing is written, since a commit would wait for it. The operation that
 * called it is done in the cache, so a failed write is not its failure; the
 * cache records it against the device, as it records an eviction's. */
void ext2_em_balance(struct ext2_mount *em)
{
    if (ext2_em_strict(em) || !current_proc || current_proc->fs_tx) {
        return;
    }
    if (bcache_dirty_level() < 2) {
        current_proc->fs_written = 0;
    } else if (current_proc->fs_written >= EXT2_BALANCE_SHARE) {
        current_proc->fs_written = 0;
        if (vfs_seq_mine() || current_proc->fs_put_off != 0) {
            current_proc->fs_writeback = em->dev;
        } else {
            (void)bcache_balance(em->dev);
        }
    }
}

/** List shared block `block` among those `n`'s next `fsync` writes, or
 * mark the list overflowed when it is full, under `em->share_lock`, since
 * an `fsync` takes the list without `n`'s lock. The caller lists a block
 * before the store that names it, so that an `fsync` that finds no list
 * finds no such store either. */
void ext2_node_share(struct ext2_mount *em, struct ext2_node *n, uint32_t block)
{
    uint32_t flags = spin_lock_irqsave(&em->share_lock);
    int i;

    for (i = 0; i < n->nshared && n->shared[i] != block; i++) {
    }
    if (i < n->nshared) {
    } else if (n->nshared == EXT2_NODE_SHARED) {
        n->shared_over = 1;
    } else {
        n->shared[n->nshared++] = block;
    }
    ext2_node_relist(em, n);
    spin_unlock_irqrestore(&em->share_lock, flags);
}

/** List for `n` the bitmap at byte `bitmap` of group `g`'s descriptor, 0
 * for blocks and 4 for inodes, and the block of that descriptor. */
void ext2_node_share_group(struct ext2_mount *em, struct ext2_node *n, uint32_t g, uint32_t bitmap)
{
    ext2_node_share(em, n, (uint32_t)ext2_gd_place(em, g, (int)bitmap));
    ext2_node_share(em, n, (uint32_t)(ext2_gd_at(em, g) >> em->cache_shift));
}

/* The rounds an `fsync` makes before it writes the whole device instead,
 * each over a node of its table block, the batch or a wait for the cache:
 * twice the most a block holds, since another process may list blocks for a
 * node already written. */
#define EXT2_TABLE_TRIES 64

/**
 * Write the shared blocks listed for `n`, then its own data and pointer
 * blocks (`bcache_sync_owned`), with no lock held. The list is taken and
 * emptied in one step, so a block dirtied for `n` during the writes is the
 * next call's, and a failure leaves `n`'s next `fsync` the whole device.
 * `n->writing` shows the blocks to other callers until they are written:
 * they wait for it (`node_writes_wait`) before they count on them, and find
 * a failure recorded when they wake. The list and the count change under
 * `em->share_lock`. The caller has drained the batch; while another writer has
 * filled it since, the list stays, since the blocks it stands for may be in
 * the images, and a table block drained after them would find no list and not
 * wait for them (`table_names`). 0, or -errno.
 */
static int node_blocks_write(struct ext2_mount *em, struct ext2_node *n)
{
    uint32_t shared[EXT2_NODE_SHARED];
    uint32_t flags = spin_lock_irqsave(&em->share_lock);
    int count = n->nshared;
    int i, rc = 0, last;

    k_memcpy(shared, n->shared, sizeof(shared));
    if (!ext2_batch_pending(em)) {
        n->nshared = 0;
        ext2_node_relist(em, n);
    }
    n->writing++;
    spin_unlock_irqrestore(&em->share_lock, flags);
    for (i = 0; rc == 0 && i < count; i++) {
        rc = bcache_sync_block(em->dev, shared[i]);
    }
    if (rc == 0) {
        rc = bcache_sync_owned(em->dev, n->ino);
    }
    flags = spin_lock_irqsave(&em->share_lock);
    if (rc != 0) {
        n->shared_over = 1;
        ext2_node_relist(em, n);
    }
    last = --n->writing == 0;
    spin_unlock_irqrestore(&em->share_lock, flags);
    if (rc != 0) {
        rc = ext2_writeback_error(em, rc);
    }
    if (last) {
        wq_wake_all(&em->node_wq);
    }
    return rc;
}

/** The wait condition of `node_writes_wait`, read as one word. */
static int node_not_writing(void *arg)
{
    return ((const volatile struct ext2_node *)arg)->writing == 0;
}

/** Wait for the `node_blocks_write` under way of `n`, which the caller
 * holds. No lock is held: such a write waits only for the disk. */
static void node_writes_wait(struct ext2_mount *em, struct ext2_node *n)
{
    while (!node_not_writing(n)) {
        wq_wait_event_nointr(&em->node_wq, node_not_writing, n);
    }
}

/**
 * A node with an inode in the same block of the cache as inode `ino`'s, or
 * of `ino` itself, whose shared blocks are listed or not yet written, or
 * NULL; held for the caller, in the step that finds it under
 * `em->table_lock`. A write of that block puts its inode on the device,
 * pointers and all, so what the inode depends on must go first. A node whose
 * last hold has gone is left out: its inode is going, and the cache looks at
 * its lists itself (`table_names`); a failed one has no inode. The lists are
 * read under `em->share_lock`.
 */
static struct ext2_node *table_unsynced(struct ext2_mount *em, uint32_t ino)
{
    uint64_t table = ext2_inode_offset(em, ino) >> em->cache_shift;
    uint32_t reach = em->cache_bytes / em->inode_size - 1;
    uint32_t first = (ino - 1) / em->ipg * em->ipg + 1;
    uint32_t last = first + em->ipg - 1;
    struct ext2_node *found = 0;
    uint32_t i, flags;

    first = ino - first > reach ? ino - reach : first;
    last = last > ino + reach ? ino + reach : last;
    last = last > em->inodes ? em->inodes : last;
    flags = ext2_table_lock(em);
    for (i = first; i <= last && !found; i++) {
        struct ext2_node *m = ext2_node_find(em, i);
        int listed;

        if (!m || (m->state != N_LIVE && m->state != N_LOADING) ||
            ext2_inode_offset(em, i) >> em->cache_shift != table) {
            continue;
        }
        spin_lock(&em->share_lock);
        listed = m->nshared || m->shared_over || m->writing || m->unlisted;
        spin_unlock(&em->share_lock);
        if (listed && ext2_node_hold_live(m)) {
            found = m;
        }
    }
    ext2_table_unlock(em, flags);
    return found;
}

/**
 * Empty the batch and wait out another call's write of `n`'s list, until
 * neither slept. A later writer can fill the batch again; the table
 * buffer's dependency check orders any pointers it publishes. A mount's
 * failure stops the call. A list that keeps
 * being written, or a batch that keeps being filled, past EXT2_TABLE_TRIES
 * sets `*whole`. 0, or -errno.
 */
static int node_write_ready(struct ext2_mount *em, struct ext2_node *n, int *whole)
{
    int tries, rc;

    for (tries = 0; tries < EXT2_TABLE_TRIES; tries++) {
        if (em->mnt->write_error) {
            return em->mnt->write_error;
        }
        if (ext2_batch_pending(em)) {
            rc = ext2_writeback_drain(em);
            if (rc != 0) {
                return rc;
            }
        } else if (!node_not_writing(n)) {
            node_writes_wait(em, n);
        } else {
            return 0;
        }
    }
    *whole = 1;
    return 0;
}

/**
 * Put on the device what the inodes in `n`'s table block depend on, before
 * that block is written, with a hold on each node: its shared and own
 * blocks are written here, or, while another call writes them, waited for.
 *
 * A round that writes starts over, as one that waits for another call's
 * writes does, until the batch is empty, no neighbour has a list and the cache
 * finds nothing that `table` waits for (`bcache_sync_block_ready`). That call
 * may itself wait for a holder of `table` or of a block on its way, and end
 * the rounds with no look at the neighbours after the wait. Writers can change
 * `table` in that wait, and after the last round too, which is safe:
 * `bcache_sync_block` asks for what the block waits for again, with the buffer
 * held until its write ends. A failure on the mount, here or in a call this one
 * waited for, is returned first: the block would publish a pointer to what
 * failed.
 *
 * A neighbour's block is tagged only when it is a regular file's, so
 * another kind of file sets `*whole`. So do a list that overflowed, a list
 * lost with its node or still going to a write of the whole device, whose
 * blocks only such a write of our own finds and waits for (bcache.h), and a
 * table block that keeps being dirtied past EXT2_TABLE_TRIES. Such a write
 * puts the table blocks last and takes no pointer from the batch's images
 * (`ext2_inode_write`), so it needs no round of its own. 0, or -errno.
 */
static int table_write_ready(struct ext2_mount *em, struct ext2_node *n, uint64_t table, int *whole)
{
    int tries, rc;

    for (tries = 0; tries < EXT2_TABLE_TRIES; tries++) {
        struct ext2_node *m;
        uint32_t flags;
        int lost, writing;

        if (em->mnt->write_error) {
            return em->mnt->write_error;
        }
        if (ext2_batch_pending(em)) {
            rc = ext2_writeback_drain(em);
            if (rc != 0) {
                return rc;
            }
            continue;
        }
        flags = spin_lock_irqsave(&em->share_lock);
        lost = em->shared_lost || em->device_lost;
        spin_unlock_irqrestore(&em->share_lock, flags);
        if (lost) {
            break;
        }
        m = table_unsynced(em, n->ino);
        if (!m) {
            rc = bcache_sync_block_ready(em->dev, table);
            if (rc <= 0) {
                return rc;
            }
            continue;
        }
        flags = spin_lock_irqsave(&em->share_lock);
        lost = m->shared_over || m->unlisted;
        writing = m->writing;
        spin_unlock_irqrestore(&em->share_lock, flags);
        if (lost || (m->mode & S_IFMT_) != S_IFREG_) {
            ext2_put(em->mnt, m);
            break;
        }
        rc = 0;
        if (writing) {
            node_writes_wait(em, m);
        } else {
            rc = node_blocks_write(em, m);
        }
        ext2_put(em->mnt, m);
        if (rc != 0) {
            return rc;
        }
    }
    *whole = 1;
    return 0;
}

/**
 * Write `n`'s part of its inode's table block `table` (`bcache_sync_slot`),
 * or, where the block cannot go so, the neighbours' blocks
 * (`table_write_ready`) and then the whole block, and then the directory
 * blocks whose waits on the table block the write met
 * (`bcache_sync_waiting`). When `table_write_ready` sets `*whole`, nothing
 * more is written here and the caller writes the whole device. No lock is
 * held. 0, or -errno.
 */
static int node_table_write(struct ext2_mount *em, struct ext2_node *n, uint64_t table, int *whole)
{
    int rc = bcache_sync_slot(em->dev, table, n->ino);

    if (rc == 1) {
        rc = table_write_ready(em, n, table, whole);
        if (rc == 0 && !*whole) {
            rc = bcache_sync_block(em->dev, table);
        }
    }
    if (rc == 0 && !*whole) {
        rc = bcache_sync_waiting(em->dev, table);
    }
    return rc;
}

/** Whether an `fsync` of `n` must write the whole device: a list that
 * overflowed or whose write failed, or one lost with its node or to a write
 * of the whole device under way. Called under `em->share_lock`. */
static int node_wants_device(const struct ext2_mount *em, const struct ext2_node *n)
{
    return n->shared_over || n->unlisted || em->shared_lost || em->device_lost;
}

/**
 * Write what regular file `n` left dirty, with no lock held, and flush the
 * disk's cache: its shared blocks and its own (`node_blocks_write`), then
 * its inode's table block, which `data_only` leaves out unless a field but
 * the times changed (`n->dirty_meta`) or another call's write of that block
 * is under way. A bitmap's or descriptor's bit is so on the device before a
 * pointer to its block, as a strict mount orders them; a bitmap a free
 * dirtied `after` waits for the `first` pointers and inodes marked before
 * it, and a table block for the blocks it names (`bcache_sync_block`).
 * The directory blocks that took a name for the file since its last
 * `fsync` are on its list (`ext2_name_commit`), each written after the part of
 * the table block it waits for (`bcache_order_slot`), so that a file made,
 * linked or renamed keeps its new name after the call, as Linux's ext2
 * writes a name before its call returns; a list that overflowed writes the
 * whole device instead. The directory blocks whose waits on the table
 * block the write met go after it (`bcache_sync_waiting`), so that a
 * neighbour made there whose inode went with it has its name too.
 *
 * Another call's write of `n`'s list is waited for first, so that this one
 * returns with those blocks on the device (`node_write_ready`), and once more
 * after this call's own, since the other may have taken the list in between;
 * one that failed, or a list that went to a write of the whole device
 * meanwhile, makes it the whole device's here too. The table block holds other
 * inodes as they are in memory, and a neighbour's inode may name blocks the
 * device lacks, such as those of a file being copied. So the block goes out in
 * part (`bcache_sync_slot`): `n`'s inode as memory has it, each neighbour that
 * may name such a block (`table_names`) as the device has it, and the rest as
 * memory has them, which name only blocks on the device. The block stays dirty
 * for its whole write later, and the call writes none of the neighbours'
 * blocks. Where it cannot go so, as while an older image of it waits for its
 * write, the neighbours' blocks go first (`table_write_ready`) and then the
 * whole block. Either way a stop after the call finds no neighbour's pointer to
 * a block that is free or unwritten, and after a failure no table block goes
 * out.
 *
 * A list that overflowed, or went with its node or to a write of the whole
 * device under way, makes it the whole device's `bcache_sync`, as a table
 * block's neighbours may. A failure is recorded as the batch's error and
 * leaves the next call the whole device. Writers go on meanwhile. The
 * lists and dirty marks are taken under `em->share_lock`; a completed inode
 * store sets its mark after dirtying the table buffer. The cache checks
 * dependencies under its write lock and holds each buffer across that check
 * and its write. A writer dirties and lists a block before storing a pointer
 * to it, so a concurrent store either precedes the table write and has its
 * dependencies checked, or waits for the held buffer. The table block may have
 * gone without a pointer whose data the disk refused (`bcache_refusals`), so
 * the next `fdatasync` writes it again when there is or was such data. 0, or
 * -errno.
 */
static int node_write_out(struct vfs_mount *mnt, struct ext2_node *n, int data_only)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    uint64_t table = ext2_inode_offset(em, n->ino) >> em->cache_shift, before, after;
    int whole = 0, with_table, device, rc, lacks = bcache_refused(em->dev, &before) != 0;
    uint32_t flags;

    rc = node_write_ready(em, n, &whole);
    flags = spin_lock_irqsave(&em->share_lock);
    whole |= node_wants_device(em, n);
    with_table = !data_only || n->dirty_meta || n->table_writing;
    if (with_table) {
        n->dirty_meta = 0;
        n->table_writing++;
    }
    spin_unlock_irqrestore(&em->share_lock, flags);
    if (rc == 0 && !whole) {
        rc = node_blocks_write(em, n);
    }
    if (rc == 0 && !whole) {
        node_writes_wait(em, n);
        flags = spin_lock_irqsave(&em->share_lock);
        whole = node_wants_device(em, n);
        spin_unlock_irqrestore(&em->share_lock, flags);
    }
    if (rc == 0 && !whole && with_table) {
        rc = node_table_write(em, n, table, &whole);
    }
    device = rc == 0 && whole;
    if (device) {
        ext2_device_write_begin(em);
        rc = bcache_sync(em->dev);
    }
    if (rc == 0) {
        rc = block_flush(em->dev);
    }
    if (device) {
        ext2_device_write_end(em);
    }
    lacks |= bcache_refused(em->dev, &after) != 0 || after != before;
    flags = spin_lock_irqsave(&em->share_lock);
    if (with_table) {
        n->table_writing--;
        n->dirty_meta |= lacks;
    }
    if (rc != 0) {
        n->shared_over = 1;
        n->dirty_meta |= with_table;
        ext2_node_relist(em, n);
    }
    spin_unlock_irqrestore(&em->share_lock, flags);
    if (rc != 0) {
        rc = ext2_writeback_error(em, rc);
    }
    return rc;
}

/**
 * The body of `fsync` and `fdatasync`: the batch drained under `em->batch`,
 * the node stored when it has its mark (`ext2_node_write_marked`), as
 * Linux's `generic_buffers_fsync` writes a dirty inode
 * (`sync_inode_metadata`, fs/buffer.c:607), its failure returned as it
 * stands, since it was reported where it arose or is a device's, then a
 * regular file's blocks written as `node_write_out` says, `data_only` for
 * `fdatasync`, after the names removed before the call that are kept back on
 * the mount (`ext2_removals_commit`), which its flush so covers. Any other
 * file, a mount that is not writable, and the sync of a whole mount (a NULL
 * `handle`) write the device's dirty buffers instead (`ext2_em_write_out`): a
 * directory's entries are not tagged as its own. A failure is recorded as the
 * batch's error
 * and returned, and an EIO of a file's fsync is also reported to the mount's
 * policy (`ext2_mark_error`), so that errors=panic stops the kernel, as Linux's
 * `ext2_fsync` reports one to `ext2_error` (fs/ext2/file.c:161); a failure
 * of an earlier write-back, which the mount records, `vfs_fsync` reports
 * once to each description. The call takes the node's lock and admission
 * only for the store of the inode (`ext2_node_write_marked`), and none for
 * the writes of its blocks, as Linux's takes none (`ext2_fsync` and
 * `generic_buffers_fsync`, fs/ext2/file.c:153-163 and fs/buffer.c:595-622 in
 * 6.12.115): a write that races them lands on either side, since a writer
 * dirties a block before it lists it, as Linux's `mark_buffer_dirty_inode`
 * does. The look at the neighbours in
 * the node's table block takes the node table's lock (`table_unsynced`). A
 * success notes the changes of the file it covers, those counted before it
 * began (`n->data_synced`). On a volume with a journal the writes of any file
 * and the wait for its commit are `ext2_node_commit`'s. A file with fresh
 * blocks has its data written before they are told to the volume, so that the
 * commit that has them, which others wait for too, has little of it left.
 */
static int file_write_out(struct vfs_mount *mnt, void *handle, int data_only)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = handle;
    uint32_t changes = n ? *(const volatile uint32_t *)&n->data_changes : 0;
    int rc;

    rc = ext2_writeback_drain(em);
    if (rc == 0 && n && n->fresh && ext2_writes(em)) {
        rc = ext2_commit_data(em, n->ino, 0, ~(uint64_t)0, ~(uint64_t)0);
    }
    if (rc != 0) {
        rc = ext2_writeback_error(em, rc);
    } else if (n && ext2_writes(em) && (rc = ext2_node_write_marked(em, n)) != 0) {
        return rc;
    } else if (em->log.used || em->journal) {
        rc = n ? ext2_node_commit(em, n, data_only) : ext2_sync(mnt);
        rc = rc != 0 ? ext2_writeback_error(em, rc) : 0;
    } else if (!n || (n->mode & S_IFMT_) != S_IFREG_ || !ext2_admits(em)) {
        rc = ext2_em_write_out(mnt);
    } else {
        rc = ext2_removals_commit(em);
        rc = rc != 0 ? rc : node_write_out(mnt, n, data_only);
    }
    if (rc == -EIO && n) {
        klog(KLOG_WARN, "ext2", "fsync: a write of the device failed");
        ext2_mark_error(em);
    }
    if (rc == 0 && n && !ext2_refused_of(em, n->ino)) {
        n->data_synced = changes;
    }
    return rc;
}

/** `file_write_out`, with the error of each file whose data the disk refused
 * set before it returns, for `vfs_fsync`'s caller to report
 * (`ext2_refused_tell`): it is no error of the call, which others share. */
static int file_sync(struct vfs_mount *mnt, void *handle, int data_only)
{
    int rc = file_write_out(mnt, handle, data_only);

    ext2_refused_tell(ext2_em_of(mnt));
    return rc;
}

/** The `fsync` of `vfs_ops`: `file_sync` of the file and its inode. */
int ext2_fsync(struct vfs_mount *mnt, void *handle)
{
    return file_sync(mnt, handle, 0);
}

/** The `fdatasync` of `vfs_ops`: `file_sync` that leaves out an inode whose
 * times alone changed. */
int ext2_fdatasync(struct vfs_mount *mnt, void *handle)
{
    return file_sync(mnt, handle, 1);
}

/**
 * The `write_data` of `vfs_ops`: the dirty blocks of file `n` written to the
 * device, which has answered them at the return, with no commit and no flush.
 * Fresh blocks are then told to the volume in the running transaction
 * (`ext2_fresh_write`), so that the commit of a later `fsync`, this file's or
 * another's, has them and waits for no data. On a volume without a journal the
 * cache writes the bitmaps that a pointer block waits for before it
 * (`bcache_dirty_pointer`), and the inode and the list of shared blocks stay
 * for an `fsync` or the write-back. The blocks of a directory or a symbolic
 * link are the volume's and not a file's data, as on Linux, and stay. A mount
 * that does not write is an `fdatasync`'s, which tries the device again. The
 * caller holds no lock and no handle. Data the disk refuses is the file's error
 * (`ext2_refused_tell`). 0, or -errno, recorded as the batch's error.
 */
int ext2_write_data(struct vfs_mount *mnt, struct ext2_node *n)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    int rc;

    if ((n->mode & S_IFMT_) != S_IFREG_) {
        return 0;
    }
    if (!ext2_writes(em)) {
        return file_sync(mnt, n, 1);
    }
    rc = ext2_writeback_drain(em);
    if (rc == 0) {
        if (n->fresh) {
            ext2_fresh_write(em, n);
        }
        rc = ext2_commit_data(em, n->ino, 0, ~(uint64_t)0, ~(uint64_t)0);
    }
    ext2_refused_tell(em);
    return rc != 0 ? ext2_writeback_error(em, rc) : 0;
}
