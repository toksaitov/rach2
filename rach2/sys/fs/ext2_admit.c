/*
 * ext2_admit.c: the entry of a call into ext2: its admission, which a
 * remount and an unmount close, and the operations table.
 */

#include "ext2_internal.h"

/** The wait condition of `em_enter`: admission is open on the mount `arg`,
 * read as one word. */
static int em_admitting(void *arg)
{
    return !((const volatile struct ext2_mount *)arg)->closing;
}

/** Count a writer in `em->writers` unless a remount keeps writers out,
 * under `em->admit_lock`: 1 when counted, 0 when `closing` is set. */
int ext2_em_admit(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->admit_lock);
    int in = !em->closing;

    if (in) {
        em->writers++;
    }
    spin_unlock_irqrestore(&em->admit_lock, flags);
    return in;
}

/**
 * Admit a writer to the mount, sleeping while a remount keeps writers out
 * (`em->closing`), and count it in `em->writers` until its `ext2_em_leave`. The
 * caller checks once admitted whether the mount is still writable, since
 * the remount it waited for may have made it read-only.
 *
 * It may hold node locks while it waits, so an admitted writer takes no lock
 * beyond those it held when it was admitted, but a dying inode's and that of an
 * inode it makes, which it has before another can find the inode (`new_ready`
 * in ext2_names.c): the remount waits for every admitted writer, and one that
 * slept on a lock held by a writer that waits here would never end. A removal
 * may find the lock of its inode free and take it, and waits for one that is
 * not outside admission (`admit_remove`). A change of one file, which not every
 * caller locks, is admitted by `ext2_em_enter_node`, and so is the store of a
 * last close (`node_closed_store`), which a caller with a file lock leaves for
 * later: an admitted writer puts a node only while it holds such a lock. The
 * count and the gate change under `em->admit_lock`.
 */
static void em_enter(struct ext2_mount *em)
{
    while (!ext2_em_admit(em)) {
        wq_wait_event_nointr(&em->node_wq, em_admitting, em);
    }
}

/** Take node `n`'s lock, which the caller may hold already, and admit a
 * writer of it, in that order (`em_enter`). */
void ext2_em_enter_node(struct ext2_mount *em, struct ext2_node *n)
{
    ext2_node_lock(n);
    em_enter(em);
}

/** End a writer `em_enter` admitted, or a final put, waking a remount that
 * waits for the last, or for the final puts under way (`ext2_em_hold`). */
void ext2_em_leave(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->admit_lock);
    int last = --em->writers == 0 || em->holding;

    last = last && em->closing;

    spin_unlock_irqrestore(&em->admit_lock, flags);
    if (last) {
        wq_wake_all(&em->node_wq);
    }
}

/** Close the gate of the mount `em` (`em->closing`) when it is open: 1 when
 * this call closed it, 0 when a remount had it closed already. */
static int em_gate_close(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->admit_lock);
    int closed = !em->closing;

    em->closing = 1;
    spin_unlock_irqrestore(&em->admit_lock, flags);
    return closed;
}

/** The writers admitted to the mount `em`, read under `em->admit_lock`. */
static uint32_t em_writers(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->admit_lock);
    uint32_t writers = em->writers;

    spin_unlock_irqrestore(&em->admit_lock, flags);
    return writers;
}

/** The wait condition of `ext2_em_close`: no writer is left on the mount `arg`,
 * or a dying node waits on its list for a caller free to reap it, each read
 * as one word. */
static int em_settled(void *arg)
{
    const volatile struct ext2_mount *em = arg;

    return em->writers == 0 || em->reap_count != 0;
}

/** The wait condition of `ext2_em_hold`: every final put under way on the mount
 * `arg` has ended, its writers being the dying nodes held on `reap`. Both
 * counts are of one hold of `em->admit_lock`: a put held back between two reads
 * would hide one under way. */
static int em_held(void *arg)
{
    struct ext2_mount *em = arg;
    uint32_t flags = spin_lock_irqsave(&em->admit_lock);
    int held = em->writers == em->reap_count;

    spin_unlock_irqrestore(&em->admit_lock, flags);
    return held;
}

/**
 * Hold back every final put of the closed mount `em` until `ext2_em_open`, for
 * a check of the volume, which reads the bitmaps and counts a free would
 * change, and for the end of the mount's writes (`finish_writes`), after which
 * a free or a store would find the journal gone or the volume marked clean: a
 * last put from now on leaves its node on `em->reap`, counted as a writer, and
 * no caller reaps the list (`node_last`, `ext2_em_reap`); then wait for the
 * final puts under way to end. The caller has closed the mount
 * (`ext2_em_close`) and holds no file lock. As Linux's remount runs its check
 * with no inode evicted, since `s_umount` keeps eviction out.
 */
void ext2_em_hold(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->admit_lock);

    em->holding = 1;
    spin_unlock_irqrestore(&em->admit_lock, flags);
    while (!em_held(em)) {
        wq_wait_event_nointr(&em->node_wq, em_held, em);
    }
}

/** The wait condition of `node_outlive` while the gate's owner holds the final
 * puts back: the hold has ended on the mount `arg`, read as one word. */
int ext2_em_unheld(void *arg)
{
    return !((const volatile struct ext2_mount *)arg)->holding;
}

/**
 * Close the mount to new writers for a remount and wait for those inside
 * and for every final put, reaping what is left on the mount's list, since
 * the thread that left a node there may do nothing more on this mount: first
 * as any caller does, with the gate open, which stores what last closes left
 * there, and then the dying nodes. A last close that comes later waits on the
 * list for `ext2_em_open`, its node live and marked, which a remount that
 * settles the nodes stores (`ext2_nodes_settle`). The caller holds no file
 * lock, and a later remount waits for this one's `ext2_em_open`.
 */
void ext2_em_close(struct ext2_mount *em)
{
    ext2_em_reap(em);
    while (!em_gate_close(em)) {
        wq_wait_event_nointr(&em->node_wq, em_admitting, em);
    }
    ext2_em_reap(em);
    while (em_writers(em)) {
        wq_wait_event_nointr(&em->node_wq, em_settled, em);
        ext2_em_reap(em);
    }
}

/** The wait condition of a shutdown's first wait: no remount keeps the
 * mount `arg` closed, or its deadline has come. */
static int em_open_by(void *arg)
{
    const struct em_deadline *d = arg;

    return !d->em->closing || tick_count() >= d->deadline;
}

/** The wait condition of a shutdown's second wait: `em_settled`, or the
 * deadline has come. */
static int em_settled_by(void *arg)
{
    const struct em_deadline *d = arg;

    return em_settled(d->em) || tick_count() >= d->deadline;
}

/** Sleep on the mount's queue until `cond(d)`, with the timer armed for
 * `d->deadline` before each wait, since a signal's wake disarms it. */
void ext2_em_wait_until(struct em_deadline *d, wq_cond_fn cond)
{
    if (current_proc) {
        current_proc->wakeup_tick = d->deadline != 0 ? d->deadline : 1u;
    }
    (void)wq_wait_event_nointr(&d->em->node_wq, cond, d);
    if (current_proc) {
        current_proc->wakeup_tick = 0;
    }
}

/**
 * Close the mount to new writers for good, for a power off, and wait until
 * the tick `deadline` for a remount under way and then for the writers
 * inside and every final put, as `ext2_em_close` does. It stores no last close
 * left on the list, which would wait for a node's lock past the deadline: the
 * node is live and marked, so the shutdown's sync stores it. Admission is
 * never opened again: a writer that comes later sleeps at the gate until the
 * machine stops. 0 when no writer is left, or -EBUSY at the deadline, with the
 * mount closed only when no remount was still under way. The caller holds
 * no file lock.
 */
int ext2_em_close_until(struct ext2_mount *em, uint64_t deadline)
{
    struct em_deadline d;

    d.em = em;
    d.deadline = deadline;
    while (!em_gate_close(em)) {
        if (tick_count() >= deadline) {
            return -EBUSY;
        }
        ext2_em_wait_until(&d, em_open_by);
    }
    ext2_em_reap(em);
    while (em_writers(em) && tick_count() < deadline) {
        ext2_em_wait_until(&d, em_settled_by);
        ext2_em_reap(em);
    }
    return em_writers(em) ? -EBUSY : 0;
}

/** Let writers in again after `ext2_em_close`, and end a hold of the final puts
 * (`ext2_em_hold`), whose nodes the caller then reaps, with those of the last
 * closes made meanwhile. */
void ext2_em_open(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->admit_lock);
    int opened = em->closing;

    em->closing = 0;
    em->holding = 0;
    spin_unlock_irqrestore(&em->admit_lock, flags);
    if (opened) {
        wq_wake_all(&em->node_wq);
    }
}

/** The `lock_node` of `vfs_ops`: take the lock of the held node `node`
 * (`ext2_node_lock`). */
static void ext2_lock_node(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    ext2_node_lock(node);
}

/** The `node_lock` of `vfs_ops`: the sleeping lock `ext2_node_lock` takes
 * for the held node `node`. */
static struct sleep_lock *ext2_node_lock_of(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return &((struct ext2_node *)node)->lock;
}

/** The `unlock_node` of `vfs_ops`: give back a take of `ext2_node_lock`. The
 * last file lock a system call held is where the final puts it made under them
 * are done (`ext2_em_reap`). */
static void ext2_unlock_node(struct vfs_mount *mnt, void *node)
{
    ext2_node_unlock(node);
    ext2_em_reap(ext2_em_of(mnt));
}

/** The `lock_write` of `vfs_ops`: take the write lock of the held node
 * `node`, which a writer of the file holds across its whole call while it
 * lets the node's lock go around a fault on its buffer. */
static void ext2_lock_write(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    sleep_lock_take(&((struct ext2_node *)node)->write_lock);
}

/** The `unlock_write` of `vfs_ops`: give back a take of `ext2_lock_write`. */
static void ext2_unlock_write(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    sleep_lock_give(&((struct ext2_node *)node)->write_lock);
}

/* ---- admission ---- */

/** End an operation `em_enter` admitted, with the final puts it left. */
static void em_finish(struct ext2_mount *em)
{
    ext2_em_leave(em);
    ext2_em_reap(em);
}

/** End an operation `ext2_em_enter_node` admitted, with the lock it took. */
void ext2_em_finish_node(struct ext2_mount *em, struct ext2_node *n)
{
    ext2_em_leave(em);
    ext2_node_unlock(n);
    ext2_em_reap(em);
}

/**
 * Admit an operation on names to mount `em`, which runs under the directories'
 * locks the VFS took, as Linux's ext2 runs under the directories' `i_rwsem`
 * (fs/namei.c:4121, 4482 and 4615; `lock_rename`, 3250-3258).
 */
static void names_begin(struct ext2_mount *em)
{
    bcache_order_end();
    em_enter(em);
}

/** End an operation `names_begin` admitted, with the final puts it left. The
 * operation counts as a block written by the caller for the balance
 * (`ext2_em_balance`), since the blocks it dirtied, and the images the cache
 * kept of them (`bcache_change`), wait in the cache as a file's writes do. */
static void names_end(struct ext2_mount *em)
{
    bcache_order_end();
    if (current_proc) {
        current_proc->fs_written += em->block_size;
    }
    ext2_em_balance(em);
    em_finish(em);
}

/** Whether a change of names or attributes that answered `rc` is made once
 * more: it found no room on a volume with a journal, where files have blocks
 * ahead, which they give back now (`ext2_ahead_call`), or a block freed since
 * the last commit is held back (`ext2_held_any`). That commit is waited for the
 * first time, which `*tries` counts, as Linux's `ext4_should_retry_alloc` has
 * it. The caller holds the locks of its nodes, which no commit takes. */
int ext2_space_again(struct ext2_mount *em, int rc, int *tries)
{
    int back, held;

    if (rc != -ENOSPC || !em->journal || *tries > 0) {
        return 0;
    }
    back = ext2_ahead_call(em);
    held = ext2_held_any(em);
    *tries += back || held;
    return held ? ext2_commit_all(em) == 0 : back;
}

/** The `setattr` of `vfs_ops`: `ext2_setattr`, admitted under the node's
 * lock. */
static int admit_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    int rc;

    ext2_em_enter_node(ext2_em_of(mnt), node);
    rc = ext2_setattr(mnt, node, what, st);
    ext2_em_finish_node(ext2_em_of(mnt), node);
    return rc;
}

/** The `write` of `vfs_ops`: `ext2_file_write`, admitted under the node's lock.
 * */
static int32_t admit_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                           uint64_t offset)
{
    struct ext2_handle *h = handle;
    int32_t rc;

    ext2_em_enter_node(ext2_em_of(mnt), h->node);
    rc = ext2_file_write(mnt, h->node, buf, count, offset);
    ext2_em_finish_node(ext2_em_of(mnt), h->node);
    return rc;
}

/** The `truncate` of `vfs_ops`: `ext2_truncate`, admitted under the node's
 * lock. */
static int admit_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times)
{
    struct ext2_handle *h = handle;
    int rc;

    ext2_em_enter_node(ext2_em_of(mnt), h->node);
    rc = ext2_truncate(mnt, h->node, size, stamp_times);
    ext2_em_finish_node(ext2_em_of(mnt), h->node);
    return rc;
}

/** The `create` of `vfs_ops`: `ext2_create`, admitted (`names_begin`). */
static int admit_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode,
                        void **node)
{
    int tries = 0, rc;

    names_begin(ext2_em_of(mnt));
    do {
        rc = ext2_create(mnt, dir, name, mode, node);
    } while (ext2_space_again(ext2_em_of(mnt), rc, &tries));
    names_end(ext2_em_of(mnt));
    return rc;
}

/** The `tmpfile` of `vfs_ops`: `ext2_tmpfile`, admitted (`names_begin`). */
static int admit_tmpfile(struct vfs_mount *mnt, void *dir, uint32_t mode, int linkable, void **node)
{
    int tries = 0, rc;

    names_begin(ext2_em_of(mnt));
    do {
        rc = ext2_tmpfile(mnt, dir, mode, linkable, node);
    } while (ext2_space_again(ext2_em_of(mnt), rc, &tries));
    names_end(ext2_em_of(mnt));
    return rc;
}

/**
 * Run `remove`, `ext2_unlink` or `ext2_rmdir`, admitted (`names_begin`). The
 * VFS locks the inode of the name first, and an overlay does not
 * (`ovl_remove_real`). When another process has that lock, `remove` answers 1
 * with the node, which is locked here once the call has left admission, below
 * the directory's lock as `vfs_child_lock` takes it. Then the call is admitted
 * again and `remove` begins anew, since a remount may have come between.
 */
static int admit_remove(struct vfs_mount *mnt, void *dir, const char *name,
                        int (*remove)(struct vfs_mount *mnt, void *dir, const char *name,
                                      struct ext2_node **held))
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *child = 0;
    int rc;

    names_begin(em);
    while ((rc = remove(mnt, dir, name, &child)) > 0) {
        ext2_em_leave(em);
        sleep_lock_subclass(2);
        ext2_node_lock(child);
        sleep_lock_subclass(0);
        em_enter(em);
    }
    if (child) {
        ext2_child_give(em, child);
    }
    names_end(em);
    return rc;
}

/** The `unlink` of `vfs_ops`: `ext2_unlink`, admitted. */
static int admit_unlink(struct vfs_mount *mnt, void *dir, const char *name)
{
    return admit_remove(mnt, dir, name, ext2_unlink);
}

/** Answer unlink for a name already found absent with the directory
 * locked. Keep the write admission and strict batch drain of ext2_unlink.
 * The directory remains locked and no new write is charged. */
static int admit_unlink_absent(struct vfs_mount *mnt)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    int rc;

    names_begin(em);
    rc = ext2_assert_writable(mnt, em);
    em_finish(em);
    return rc == 0 ? -ENOENT : rc;
}

/** The `mkdir` of `vfs_ops`: `ext2_mkdir`, admitted (`names_begin`). */
static int admit_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode)
{
    int tries = 0, rc;

    names_begin(ext2_em_of(mnt));
    do {
        rc = ext2_mkdir(mnt, dir, name, mode);
    } while (ext2_space_again(ext2_em_of(mnt), rc, &tries));
    names_end(ext2_em_of(mnt));
    return rc;
}

/** The `rmdir` of `vfs_ops`: `ext2_rmdir`, admitted. */
static int admit_rmdir(struct vfs_mount *mnt, void *dir, const char *name)
{
    return admit_remove(mnt, dir, name, ext2_rmdir);
}

/** The `rename` of `vfs_ops`: `ext2_rename`, admitted (`names_begin`). */
static int admit_rename(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                        const char *newname)
{
    int tries = 0, rc = ext2_rename_place(mnt, olddir, oldname, newdir, newname, 0);

    if (rc != 0) {
        return rc;
    }
    names_begin(ext2_em_of(mnt));
    do {
        rc = ext2_rename(mnt, olddir, oldname, newdir, newname);
    } while (ext2_space_again(ext2_em_of(mnt), rc, &tries));
    names_end(ext2_em_of(mnt));
    return rc;
}

/** The `rename_flags` of `vfs_ops`: `ext2_rename_flags`, admitted
 * (`names_begin`). */
static int admit_rename_flags(struct vfs_mount *mnt, void *olddir, const char *oldname,
                              void *newdir, const char *newname, uint32_t flags)
{
    int tries = 0, rc = ext2_rename_place(mnt, olddir, oldname, newdir, newname, flags);

    if (rc != 0) {
        return rc;
    }
    names_begin(ext2_em_of(mnt));
    do {
        rc = ext2_rename_flags(mnt, olddir, oldname, newdir, newname, flags);
    } while (ext2_space_again(ext2_em_of(mnt), rc, &tries));
    names_end(ext2_em_of(mnt));
    return rc;
}

/** The `link` of `vfs_ops`: `ext2_link`, admitted (`names_begin`), after the
 * file's fresh blocks, so that no commit has the name without its data. It
 * fails when they are not told (`ext2_fresh_place`). */
static int admit_link(struct vfs_mount *mnt, void *dir, const char *name, void *node)
{
    int tries = 0, rc = ext2_fresh_place(ext2_em_of(mnt), node);

    if (rc != 0) {
        return rc;
    }
    names_begin(ext2_em_of(mnt));
    do {
        rc = ext2_link(mnt, dir, name, node);
    } while (ext2_space_again(ext2_em_of(mnt), rc, &tries));
    names_end(ext2_em_of(mnt));
    return rc;
}

/** The `symlink` of `vfs_ops`: `ext2_symlink`, admitted (`names_begin`). */
static int admit_symlink(struct vfs_mount *mnt, void *dir, const char *name, const char *target)
{
    int tries = 0, rc;

    names_begin(ext2_em_of(mnt));
    do {
        rc = ext2_symlink(mnt, dir, name, target);
    } while (ext2_space_again(ext2_em_of(mnt), rc, &tries));
    names_end(ext2_em_of(mnt));
    return rc;
}

/** The `mknod` of `vfs_ops`: `ext2_mknod`, admitted (`names_begin`). */
static int admit_mknod(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode,
                       uint32_t rdev, void **node)
{
    int tries = 0, rc;

    names_begin(ext2_em_of(mnt));
    do {
        rc = ext2_mknod(mnt, dir, name, mode, rdev, node);
    } while (ext2_space_again(ext2_em_of(mnt), rc, &tries));
    names_end(ext2_em_of(mnt));
    return rc;
}

/** The `fallocate` of `vfs_ops`: `ext2_fallocate`, admitted under the node's
 * lock. */
static int admit_fallocate(struct vfs_mount *mnt, void *handle, uint32_t mode, uint64_t offset,
                           uint64_t length)
{
    struct ext2_handle *h = handle;
    int rc;

    ext2_em_enter_node(ext2_em_of(mnt), h->node);
    rc = ext2_fallocate(mnt, h->node, mode, offset, length);
    ext2_em_finish_node(ext2_em_of(mnt), h->node);
    return rc;
}

/** The `uncache` of `vfs_ops`: `ext2_uncache` of the handle's node,
 * admitted. */
static void admit_uncache(struct vfs_mount *mnt, void *handle, uint64_t offset, uint64_t len)
{
    struct ext2_handle *h = handle;

    ext2_em_enter_node(ext2_em_of(mnt), h->node);
    ext2_uncache(mnt, h->node, offset, len);
    ext2_em_finish_node(ext2_em_of(mnt), h->node);
}

/** The `data_at` of `vfs_ops`: `ext2_data_at` of the handle's node,
 * admitted. */
static uint64_t admit_data_at(struct vfs_mount *mnt, void *handle, uint64_t offset, uint64_t end)
{
    struct ext2_handle *h = handle;
    uint64_t at;

    ext2_em_enter_node(ext2_em_of(mnt), h->node);
    at = ext2_data_at(mnt, h->node, offset, end);
    ext2_em_finish_node(ext2_em_of(mnt), h->node);
    return at;
}

/** The `bmap` of `vfs_ops`: block `index` of `node` through
 * `ext2_map_find`, admitted, with the block size, for swapon(2). An unwritten
 * block is one too, since swap reads what it wrote there and nothing else, so
 * that a file made by fallocate(2) serves, as Linux's
 * `iomap_swapfile_activate` has it. The file's fresh blocks are told to the
 * volume first, since no store of it comes after the swap has them. What the
 * cache still has to write of the block goes out before the answer, which is
 * that write's error if it fails: fallocate(2) leaves the cache alone, and the
 * bytes of the file that had the block before would land on what swap writes
 * there. A file whose data the disk refused gives -EIO until that data is given
 * up, which may take the block out of the file. */
static int admit_bmap(struct vfs_mount *mnt, void *node, uint32_t index, uint64_t *block,
                      uint32_t *size)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_run run;
    int rc;

    ext2_em_enter_node(em, node);
    rc = ext2_writes(em) ? ext2_fresh_end(em, node) : 0;
    rc = rc == 0 && ext2_refused_of(em, ((struct ext2_node *)node)->ino) ? -EIO : rc;
    rc = rc == 0 ? ext2_map_find(em, node, index, 1, &run) : rc;
    *block = rc == 0 ? run.phys : 0;
    if (*block != 0) {
        uint64_t blk = (*block << em->block_shift) >> em->cache_shift;

        rc = bcache_state(em->dev, blk) == 2 ? bcache_sync_block(em->dev, blk) : 0;
    }
    ext2_em_finish_node(em, node);
    *size = em->block_size;
    return rc;
}

/** The `read` of `vfs_ops`, on the node held by the open handle. */
static int32_t open_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count,
                         uint64_t offset)
{
    struct ext2_handle *h = handle;

    return ext2_read(mnt, h->node, buf, count, offset);
}

/** The `fsync` of `vfs_ops`, on the node held by the open handle. */
static int open_fsync(struct vfs_mount *mnt, void *handle)
{
    struct ext2_handle *h = handle;

    return ext2_fsync(mnt, h ? h->node : 0);
}

/** The `fdatasync` of `vfs_ops`, on the node held by the open handle. */
static int open_fdatasync(struct vfs_mount *mnt, void *handle)
{
    struct ext2_handle *h = handle;

    return ext2_fdatasync(mnt, h ? h->node : 0);
}

/** The `write_data` of `vfs_ops`, on the node held by the open handle. */
static int open_write_data(struct vfs_mount *mnt, void *handle)
{
    return ext2_write_data(mnt, ((struct ext2_handle *)handle)->node);
}

/** The `read_frames` of `vfs_ops`, on the node held by the open handle. */
static int32_t open_read_frames(struct vfs_mount *mnt, void *handle, uint32_t first, uint32_t count,
                                const uintptr_t *frames, const struct block_frames_done *done)
{
    struct ext2_handle *h = handle;

    return ext2_read_frames(mnt, h->node, first, count, frames, done);
}

/** The `handle_node` of `vfs_ops`: the node the open handle holds. */
static void *open_node(void *handle)
{
    return ((struct ext2_handle *)handle)->node;
}

/** The `dir_removed` of `vfs_ops`: the mark `ext2_rmdir` leaves. */
static int ext2_dir_removed(const void *dir)
{
    return *(const volatile int *)&((const struct ext2_node *)dir)->unlinked;
}

static const struct vfs_ops ext2_ops = {
    ext2_lookup,
    0, /* lookup_rest */
    ext2_hold,
    ext2_put,
    ext2_getattr,
    admit_setattr,
    ext2_open,
    ext2_release,
    open_read,
    admit_write,
    admit_truncate,
    open_fsync,
    ext2_readdir,
    ext2_iterate,
    admit_create,
    admit_unlink,
    admit_mkdir,
    admit_rmdir,
    admit_rename,
    admit_link,
    ext2_readlink,
    ext2_statfs,
    ext2_sync,
    ext2_prepare_unmount,
    ext2_abort_unmount, /* abort_unmount */
    ext2_unmount,
    ext2_path,
    admit_symlink,
    admit_mknod,
    0, /* pin: a hold keeps a node */
    0, /* unpin */
    ext2_remount,
    admit_fallocate,
    open_fdatasync,
    ext2_lock_node,
    ext2_unlock_node,
    ext2_shutdown,
    ext2_xattr,
    ext2_cachestat,
    ext2_put_unless_last,
    ext2_readlink_cached,
    open_read_frames,
    open_node,
    ext2_writeback_old,
    ext2_lock_write,
    ext2_unlock_write,
    admit_rename_flags,
    admit_tmpfile,
    admit_uncache,
    0, /* phase */
    admit_data_at,
    ext2_check_acl,
    ext2_walk_attrs,
    admit_unlink_absent,
    0, /* flush */
    0, /* map */
    0, /* umount_begin */
    0, /* open_cut */
    0, /* create_open */
    admit_bmap,
    ext2_node_lock_of,
    0, /* lookup_rcu */
    ext2_hold_unless_gone,
    ext2_dir_removed,
    0, /* lookup_name */
    ext2_give,
    ext2_removal_takes,
    0, /* append */
    ext2_seek_extent,
    open_write_data,
    0, /* known_ino */
    0, /* write_range */
    0, /* data_error */
    ext2_by_number,
};

const struct vfs_type vfs_ext2_type = {"ext2", ext2_mount, &ext2_ops,         0, 1,
                                       1,      1,          VFS_DIRECT_SECTOR, 0, 1};
const struct vfs_type vfs_ext3_type = {"ext3", ext2_mount, &ext2_ops,         0, 1,
                                       1,      1,          VFS_DIRECT_SECTOR, 0, 1};
const struct vfs_type vfs_ext4_type = {"ext4", ext2_mount, &ext2_ops,         0, 1,
                                       1,      1,          VFS_DIRECT_SECTOR, 0, 1};
