/*
 * ext2_super.c: an ext2 volume's superblock and its mount: the options, the
 * counts of free blocks and inodes, the policy for errors, statfs, remount,
 * shutdown and unmount.
 */

#include "ext2_internal.h"
#include "dcache.h"

/** Change the free block count by `delta` and, when `hint` is not 0, make it
 * the allocation hint, under `em->count_lock`. The caller holds the lock of
 * the group whose descriptor changed with the count. */
void ext2_count_blocks(struct ext2_mount *em, int delta, uint32_t hint)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock);

    em->free_blocks += (uint64_t)(int64_t)delta;
    if (hint != 0) {
        em->alloc_hint = hint;
    }
    spin_unlock_irqrestore(&em->count_lock, flags);
}

/** Change the free inode count by `delta`, under `em->count_lock`. */
void ext2_count_inodes(struct ext2_mount *em, int delta)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock);

    em->free_inodes += (uint64_t)(int64_t)delta;
    spin_unlock_irqrestore(&em->count_lock, flags);
}

/** The free block count, read whole under `em->count_lock`: a hint for a
 * caller without the lock of every group, as Linux's free counters are. */
uint64_t ext2_free_blocks(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock);
    uint64_t v = em->free_blocks;

    spin_unlock_irqrestore(&em->count_lock, flags);
    return v;
}

/** The free inode count, read as `ext2_free_blocks` reads its own. */
uint64_t ext2_free_inodes(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock);
    uint64_t v = em->free_inodes;

    spin_unlock_irqrestore(&em->count_lock, flags);
    return v;
}

/** The block after the last one given out, where a search starts. */
uint32_t ext2_alloc_hint(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock);
    uint32_t v = em->alloc_hint;

    spin_unlock_irqrestore(&em->count_lock, flags);
    return v;
}

/** The generation of a new inode, each one once, as Linux takes
 * `s_next_generation` under `s_next_gen_lock` (fs/ext2/ialloc.c). */
uint32_t ext2_generation_next(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock);
    uint32_t v = em->next_generation++;

    spin_unlock_irqrestore(&em->count_lock, flags);
    return v;
}

/** Set the bits `set` and clear the bits `clear` of `s_state` in memory, in
 * one step; returns the new state. The caller that writes it holds
 * `em->super` (`sb_write`). */
uint32_t ext2_state_change(struct ext2_mount *em, uint32_t set, uint32_t clear)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock);
    uint32_t v;

    em->state = (em->state | set) & ~clear;
    v = em->state;
    spin_unlock_irqrestore(&em->count_lock, flags);
    return v;
}

/** Add the bits `bits` to the feature word `word`, `em->compat` or
 * `em->ro_compat`, in one step; returns the new word. Bits are only ever
 * added while mounted, so a write of an older value is overtaken by the
 * write of the newer one that follows it. */
uint32_t ext2_feature_add(struct ext2_mount *em, uint32_t *word, uint32_t bits)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock);
    uint32_t v;

    *word |= bits;
    v = *word;
    spin_unlock_irqrestore(&em->count_lock, flags);
    return v;
}

/** The blocks the volume's own structures take: those before the first
 * group, each superblock copy and descriptor table, and each group's two
 * bitmaps and inode table, as Linux's ext2 counts them. */
static uint32_t overhead_blocks(const struct ext2_mount *em)
{
    uint32_t n = em->first_data + em->groups * (2 + ext2_inode_table_blocks(em));
    uint32_t g;

    for (g = 0; g < em->groups; g++) {
        if (ext2_has_super(em, g)) {
            n += 1 + ext2_gd_blocks(em);
        }
    }
    return n;
}

/**
 * The `statfs` of `vfs_ops`: the volume's size, free and reserved blocks and
 * inodes, the kept frees among the free (`ext2_late_free`), read as one
 * word with no lock. The size leaves out the blocks of the volume's own
 * structures (`overhead_blocks`), as Linux's ext2 does under its default
 * `bsddf`, so `df` counts as used only what files and directories take, as
 * `du` does. Always 0.
 */
int ext2_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    uint32_t overhead = overhead_blocks(em);

    st->magic = EXT2_SUPER_MAGIC;
    st->bsize = em->block_size;
    st->blocks = em->blocks > overhead ? em->blocks - overhead : 0;
    st->bfree = ext2_free_blocks(em) + em->lates;
    st->reserved = em->r_blocks;
    st->files = em->inodes;
    st->ffree = ext2_free_inodes(em);
    st->namelen = EXT2_NAME_MAX;
    return 0;
}

/**
 * The end of a writable mount's writes, for an unmount and, with `readonly`
 * set, a remount read-only: `ext2_sync_volume`, by the gate's owner when
 * `owner` is set, as a remount and a shutdown are, which leaves no final put
 * undone and stores every marked node, and then, on a mount that keeps its
 * superblock's state (`ext2_keeps_state`), the valid bit set again when this
 * mount cleared it, the error bit is clear and no marked node failed its store,
 * and the state written to the medium under `em->super`. A store that failed
 * was reported where it arose, so it fails neither the unmount nor the remount:
 * the node's change is lost with it, as Linux loses a dirty inode whose write
 * fails, and the error bit has the next mount check the volume. With
 * `readonly`, the mode goes from EXT2_MODE_RW to EXT2_MODE_RO under the same
 * hold of `em->super`, so that a sync sees the mount writable before the write
 * of the state or read-only after it (`ext2_sync`); a mount a fault stopped
 * meanwhile stays stopped, so that only a remount writable ends the stop. 0, or
 * -errno; a failed write of the state clears the valid bit again and is
 * recorded as the batch's error.
 *
 * A fault a reader meets while the state is on its way to the disk sets
 * the error bit under `em->count_lock` before it waits for `em->super`
 * (`ext2_mark_error`), and must reach the disk, as Linux's `ext2_error`
 * writes the bit while a remount syncs, before SB_RDONLY is set. So the
 * state is written again, without the valid bit, while it changed during
 * the write before, and the mode becomes EXT2_MODE_RO in the same step
 * under `em->count_lock` as the look that found it unchanged: a bit set
 * before that step is on the disk, and one set after it was met on a mount
 * that no longer writes.
 */
static int finish_writes(struct vfs_mount *mnt, int readonly, int owner)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    int settle, rc = ext2_sync_volume(mnt, &settle, owner);
    uint32_t state, flags;
    int again;

    if (rc != 0 || em->mode != EXT2_MODE_RW) {
        return rc;
    }
    ext2_super_lock(em);
    if (ext2_keeps_state(em)) {
        if (em->valid_cleared && !(em->state & EXT2_ERROR_FS) && settle == 0) {
            (void)ext2_state_change(em, EXT2_VALID_FS, 0);
        }
        do {
            flags = spin_lock_irqsave(&em->count_lock);
            state = em->state;
            spin_unlock_irqrestore(&em->count_lock, flags);
            rc = ext2_sb_store(em);
            if (rc != 0) {
                break;
            }
            flags = spin_lock_irqsave(&em->count_lock);
            again = em->state != state;
            if (again) {
                em->state &= ~EXT2_VALID_FS;
            } else if (readonly) {
                em->mode = EXT2_MODE_RO;
            }
            spin_unlock_irqrestore(&em->count_lock, flags);
        } while (again);
        if (rc != 0) {
            (void)ext2_state_change(em, 0, EXT2_VALID_FS);
            rc = ext2_writeback_error(em, rc);
        } else {
            em->valid_cleared = 0;
        }
    }
    if (rc == 0 && readonly && em->mode == EXT2_MODE_RW) {
        flags = spin_lock_irqsave(&em->count_lock);
        em->mode = EXT2_MODE_RO;
        spin_unlock_irqrestore(&em->count_lock, flags);
    }
    ext2_super_unlock(em);
    return rc;
}

/** The `prepare_unmount` of `vfs_ops`: `finish_writes` by a caller that does
 * not own the gate, the mount left writable for `ext2_abort_unmount`. 0, or
 * -errno. */
int ext2_prepare_unmount(struct vfs_mount *mnt)
{
    return finish_writes(mnt, 0, 0);
}

/**
 * The `abort_unmount` of `vfs_ops`: on a mount that keeps its superblock's
 * state (`ext2_keeps_state`), the only one whose valid bit
 * `ext2_prepare_unmount` set, that bit is cleared again in the superblock,
 * through the write funnel (`ext2_write_bytes`), and the device synced and
 * flushed, since the unmount is not happening. A failure is recorded as the
 * batch's error. The state is written under `em->super`, and the sync and
 * the flush run with no lock held.
 */
void ext2_abort_unmount(struct vfs_mount *mnt)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    uint8_t raw[2];
    int rc;

    if (!ext2_keeps_state(em)) {
        return;
    }
    ext2_volume_fetch(em, 0);
    ext2_super_lock(em);
    LE16_PUT(raw, ext2_state_change(em, 0, EXT2_VALID_FS));
    em->valid_cleared = 1;
    rc = ext2_write_bytes(em, 1024 + 58, raw, 2, WRITE_KIND(READ_SUPER));
    ext2_super_unlock(em);
    if (rc == 0) {
        rc = bcache_sync(em->dev);
    }
    if (rc == 0) {
        rc = block_flush(em->dev);
    }
    if (rc != 0) {
        (void)ext2_writeback_error(em, rc);
    }
}

/** Whether the text from `key` to `end` is exactly `word`. */
static int option_is(const char *key, const char *end, const char *word)
{
    while (key < end && *word && *key == *word) {
        key++;
        word++;
    }
    return key == end && *word == '\0';
}

/**
 * Read `errors=` of `options`, mount(2)'s data or NULL, into `*errors`,
 * left as it is when the option is absent, as Linux's `parse_options`
 * overrides the disk's s_errors (fs/ext2/super.c:523-532); the last one
 * given counts, and other options are ignored. 0, or -EINVAL with the
 * record `ext2: refused: errors=` for a value other than `continue`,
 * `remount-ro` and `panic`.
 */
static int errors_option(const char *options, int *errors)
{
    const char *p = options ? options : "";

    while (*p) {
        const char *key = p, *value, *end;

        while (*p && *p != ',') {
            p++;
        }
        end = p;
        if (*p == ',') {
            p++;
        }
        if (end - key < 7 || !option_is(key, key + 7, "errors=")) {
            continue;
        }
        value = key + 7;
        if (option_is(value, end, "continue")) {
            *errors = EXT2_ERRORS_CONTINUE;
        } else if (option_is(value, end, "remount-ro")) {
            *errors = EXT2_ERRORS_RO;
        } else if (option_is(value, end, "panic")) {
            *errors = EXT2_ERRORS_PANIC;
        } else {
            klog(KLOG_WARN, "ext2", "refused: errors=");
            return -EINVAL;
        }
    }
    return 0;
}

/** The number of an inode in memory that has no name left and is freed at its
 * last put, or 0 when the mount has none. */
static uint32_t nodes_unlinked(struct ext2_mount *em)
{
    uint32_t flags = ext2_table_lock(em);
    const struct ext2_node *n = em->nodes;
    uint32_t ino;

    while (n && !n->unlinked) {
        n = n->next;
    }
    ino = n ? n->ino : 0;
    ext2_table_unlock(em, flags);
    return ino;
}

/**
 * Make a writable mount read-only, its admission closed and no writer left:
 * the volume synced and its valid bit set, as an unmount leaves it, and the
 * mount read-only from the write of its state on (`finish_writes`). A node
 * removed while still open prevents it, since its inode is freed at its
 * last put and a read-only mount frees nothing: -EBUSY, as on Linux for such
 * a file. The scan comes after the writers went, so that it sees what they
 * unlinked. 0, or -errno.
 */
static int remount_readonly(struct vfs_mount *mnt, struct ext2_mount *em)
{
    return nodes_unlinked(em) ? -EBUSY : finish_writes(mnt, 1, 1);
}

/**
 * Refuse a check of the volume while a node of the mount, live or held back,
 * owes a store (`ext2_node_owes`): the check reads the disk, which lacks the
 * node's change, and would count the blocks it names lost. Logged as `ext2:
 * remount: inode N: not stored before the check`. 0, or -EIO.
 */
static int nodes_unstored(struct ext2_mount *em)
{
    uint32_t flags = ext2_table_lock(em);
    const struct ext2_node *n = em->nodes;
    uint32_t ino;

    while (n && !ext2_node_owes(n)) {
        n = n->next;
    }
    ino = n ? n->ino : 0;
    ext2_table_unlock(em, flags);
    if (ino) {
        klog(KLOG_WARN, "ext2", "remount: inode %d: not stored before the check", (int)ino);
    }
    return ino ? -EIO : 0;
}

/**
 * Make a read-only mount writable, or one a fault stopped (EXT2_MODE_STOPPED),
 * whose operations under way `ext2_em_close` waited for: the only way a stop
 * ends. The writes the batch accepted before the fault (`ext2_mark_error`) are
 * drained, the final puts left on the list reaped, the kept frees dropped with
 * their blocks taken (`ext2_late_drop`), and every marked node stored
 * (`ext2_nodes_settle`), a directory whose growth failed to store it among
 * them, with the mount writing for the purpose (`em->opening`), whether it was
 * stopped or read-only after a remount whose settle failed; then the final puts
 * are held back (`ext2_em_hold`), and a node still marked refuses the check
 * (`nodes_unstored`), so that the check reads the volume the nodes leave; a
 * volume whose valid bit is clear or whose error bit is set is checked as a
 * writable mount checks it. Forget the mount's cached names after the check,
 * which may have cleared a name even if a later repair failed. Set up the batch
 * when the mount has none, clear the valid bit on the medium, and set the mode
 * to EXT2_MODE_RW under `em->super`. A check that stops sets EXT2_MODE_RO and
 * the VFS's read-only flag under `em->super` instead, as a mount whose check
 * stops does (`mount_mode`), before the caller lets the held final puts go: a
 * stopped mount would free their inodes and blocks (`ext2_writes`) on a volume
 * the check found faulty. 0, -EROFS for a volume whose features keep it
 * read-only (`em->readonly_why`), a failed mount (`ext2_failed`) or a check
 * that stopped, -ENOMEM for a batch the heap cannot give, the drain's or a
 * marked node's store's -errno, -EIO for a node still marked, or -errno.
 *
 * The check holds no lock: admission is closed (`ext2_em_close`), the mount
 * admits no change and allocates nothing, and the final puts are held back
 * until the caller opens the mount again (`ext2_em_hold`), so no writer,
 * allocation or free of an inode changes what it reads. The batch is set up
 * under `em->batch`, and the state written under `em->super`.
 */
static int remount_writable(struct ext2_mount *em)
{
    int rc = 0;

    if (em->readonly_why || ext2_failed(em)) {
        return -EROFS;
    }
    em->opening = 1;
    rc = ext2_writeback_drain(em);
    ext2_em_reap(em);
    ext2_late_drop(em);
    if (rc == 0) {
        rc = ext2_nodes_settle(em, 1);
    }
    if (rc == 0) {
        ext2_em_hold(em);
        rc = nodes_unstored(em);
    }
    if (rc == 0 && (!(em->state & EXT2_VALID_FS) || (em->state & EXT2_ERROR_FS))) {
        rc = ext2_check_volume(em);
        vfs_seq_begin();
        dcache_forget_mount(em->mnt);
        vfs_seq_end();
        if (rc > 0) {
            ext2_super_lock(em);
            em->mode = EXT2_MODE_RO;
            (void)vfs_mount_stop(em->mnt, 0);
            ext2_super_unlock(em);
            rc = -EROFS;
        }
    }
    ext2_batch_lock(em);
    if (rc == 0 && !em->wb) {
        rc = ext2_writeback_init(em);
    } else if (rc == 0) {
        (void)ext2_state_change(em, 0, EXT2_VALID_FS);
        rc = ext2_sb_store(em);
    }
    if (rc == 0) {
        em->valid_cleared = 1;
        ext2_super_lock(em);
        em->mode = EXT2_MODE_RW;
        ext2_super_unlock(em);
    }
    em->opening = 0;
    ext2_batch_unlock(em);
    return rc;
}

/**
 * Give the closed mount `em` the `sync` and `dirsync` of `flags`, for a
 * remount once its change of mode has succeeded. A mount that writes
 * (`ext2_writes`) and becomes strict (`ext2_em_strict`) first writes out
 * everything pending, by the gate's owner with the final puts held back
 * (`ext2_em_hold`, `ext2_sync_by`), as Linux's `ext2_remount` syncs the file
 * system before it changes the flags (fs/ext2/super.c:1334): a strict mount
 * writes each change through in the caller's order, and its first write of a
 * bitmap holding a free's cleared bit `after`, or of a table block holding a
 * new inode whose bit is still dirty, would reach the device before the blocks
 * the order of writing back had it wait for. The flags change in one step
 * beside the read-only flag that a fault sets (`vfs_mount_flags_set`), before
 * admission opens, so that every writer let in after the remount sees them. The
 * caller has closed the mount (`ext2_em_close`) and holds no file lock. 0, or
 * the sync's -errno, with the flags as they were.
 */
static int remount_strictness(struct vfs_mount *mnt, struct ext2_mount *em, uint32_t flags)
{
    int rc;

    if ((flags & (VFS_MS_SYNCHRONOUS | VFS_MS_DIRSYNC)) && !ext2_em_strict(em) && ext2_writes(em)) {
        ext2_em_hold(em);
        rc = ext2_sync_by(mnt, 1);
        if (rc != 0) {
            return rc;
        }
    }
    vfs_mount_flags_set(mnt, VFS_MS_SYNCHRONOUS | VFS_MS_DIRSYNC, flags);
    return 0;
}

/**
 * The `remount` of `vfs_ops`: make the mount read-only or writable, by
 * VFS_MS_RDONLY in `flags`, give it the `sync` and `dirsync` of `flags`
 * (`remount_strictness`), and take `errors=` of `options`
 * (`errors_option`) once that succeeds, as Linux's `ext2_remount` sets the
 * options it parsed at its end; a remount that keeps the mount as it is
 * changes only the policy, and other options are ignored. -EINVAL for a
 * bad `errors=`, before anything changes. The final puts a check held back
 * are reaped once the mount is open again, and the last closes that found the
 * gate closed stored. Admission is closed first, so
 * that no writer is inside while the mount changes and new ones wait
 * (`ext2_em_close`), and so is a second remount, which then reads the policy
 * this one left: a remount without `errors=` keeps the policy in force
 * when it ends, as Linux's `ext2_remount` starts from the options under
 * `s_umount` (fs/ext2/super.c:1336). A failed write, or a fault under
 * EXT2_ERRORS_RO, that makes the mount read-only is no remount: it sets the
 * flags at once and waits for nobody (`ext2_writeback_error`,
 * `ext2_mark_error`).
 *
 * The change goes by the mode. Toward read-only, only EXT2_MODE_RW does
 * work (`remount_readonly`); a mount read-only, stopped or failed takes the
 * options and nothing else, as Linux's `ext2_remount` returns early for a
 * file system already SB_RDONLY (fs/ext2/super.c:1352), so a stopped mount
 * stays stopped. Toward writable, EXT2_MODE_RO and EXT2_MODE_STOPPED both
 * go through `remount_writable` and its check, the one exit from a stop; a
 * check that stops refuses it with -EROFS and leaves the mount EXT2_MODE_RO,
 * so that the final puts it held back free nothing.
 */
int ext2_remount(struct vfs_mount *mnt, uint32_t flags, const char *options)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    int errors = 0;
    int rc = errors_option(options, &errors);

    if (rc != 0) {
        return rc;
    }
    ext2_em_close(em);
    if (flags & VFS_MS_RDONLY) {
        if (em->mode == EXT2_MODE_RW && !ext2_failed(em)) {
            rc = remount_readonly(mnt, em);
        }
    } else if (em->mode != EXT2_MODE_RW) {
        rc = remount_writable(em);
    } else if (ext2_failed(em)) {
        rc = -EROFS;
    }
    if (rc == 0) {
        rc = remount_strictness(mnt, em, flags);
    }
    if (rc == 0 && errors != 0) {
        em->errors = errors;
    }
    ext2_em_open(em);
    ext2_em_reap(em);
    return rc;
}

/* How long a shutdown waits for the last put of a removed file, in
   milliseconds: a call that has just removed the name lets its hold go well
   within it, and a process that has the file open may never. */
#define LAST_PUT_MS 100

/** The wait condition of `removed_wait`: no removed inode is left on the
 * mount `arg` names, or one waits on its list for a caller free to reap it,
 * or the deadline has come. */
static int em_removed_by(void *arg)
{
    const struct em_deadline *d = arg;

    return !nodes_unlinked(d->em) || ((const volatile struct ext2_mount *)d->em)->reap_count != 0 ||
           tick_count() >= d->deadline;
}

/**
 * Wait until every removed inode of the mount `em`, closed by
 * `ext2_em_close_until`, is freed, but no longer than LAST_PUT_MS or the tick
 * `deadline`: an unlink is no writer any more while its caller, or a walk that
 * found the name just before, still holds the inode, and the last writer to
 * leave is what wakes the shutdown. Each last put wakes the mount's queue, its
 * node off the table by then (`node_free`). Without a process to sleep it
 * only looks. The number of an inode that a file still has open, or 0. The
 * caller holds no file lock.
 */
static uint32_t removed_wait(struct ext2_mount *em, uint64_t deadline)
{
    struct em_deadline d;
    uint64_t soon = tick_count() + MS_TO_TICKS(LAST_PUT_MS);
    uint32_t ino;

    d.em = em;
    d.deadline = soon < deadline ? soon : deadline;
    while ((ino = nodes_unlinked(em)) != 0 && current_proc && tick_count() < d.deadline) {
        ext2_em_wait_until(&d, em_removed_by);
        ext2_em_reap(em);
    }
    return ino;
}

/**
 * The `shutdown` of `vfs_ops`, for each writable mount at a power off, the root
 * last (`kernel_shutdown`): admission closed for good and the writers inside
 * waited for until the tick `deadline` (`ext2_em_close_until`), then
 * `ext2_prepare_unmount`, in the remount's order, so that no writer changes the
 * volume once its valid bit is written.
 *
 * At the deadline nothing more is done and -EBUSY returned: a writer still
 * inside may hold a node lock, `em->batch`, a group's lock or a buffer, and
 * waits on a disk that may never answer, so a sync could wait for ever. The
 * valid bit stays clear on the medium, where a writable mount put it, and the
 * next mount checks the volume. A removed file still open (`removed_wait`),
 * whose inode only its last put frees, is -EBUSY too, after a sync: marked
 * valid, the volume would keep that inode for good.
 */
int ext2_shutdown(struct vfs_mount *mnt, uint64_t deadline)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    uint32_t ino;
    int rc;

    if (ext2_em_close_until(em, deadline) != 0) {
        klog(KLOG_WARN, "ext2", "shutdown: %d writers still inside; the volume stays unclean",
             (int)em->writers);
        return -EBUSY;
    }
    ino = ext2_writes(em) ? removed_wait(em, deadline) : 0;
    if (ino) {
        klog(KLOG_WARN, "ext2", "shutdown: inode %d removed but open; the volume stays unclean",
             (int)ino);
        rc = ext2_sync_by(mnt, 1);
        return rc != 0 ? rc : -EBUSY;
    }
    return finish_writes(mnt, 0, 1);
}

/**
 * Whether `blk`, a block of the cache, is in the inode table of its group:
 * the cache writes one only after the blocks it names (`bcache_sync_last`,
 * `table_names`), and a sync writes them last, since an inode names blocks
 * and a failed write of one must leave no pointer to it on the device. A
 * table outside its group, which mke2fs does not make without `flex_bg`,
 * keeps the device's order.
 */
static int block_in_table(void *arg, uint64_t blk)
{
    const struct ext2_mount *em = arg;
    uint64_t table;
    uint32_t g;

    if (blk < em->first_data || blk >= em->blocks) {
        return 0;
    }
    g = ((uint32_t)blk - em->first_data) / em->bpg;
    if (g >= em->groups) {
        return 0;
    }
    table = ext2_le32(em->gd + g * 32 + 8);
    return blk >= table &&
           blk < table + ((uint64_t)em->ipg * em->inode_size + BCACHE_BLOCK_BYTES - 1) /
                             BCACHE_BLOCK_BYTES;
}

/** Whether node `m` has blocks listed or under write that the device may
 * lack, so that its table block waits for them (`table_names`). The caller
 * holds `em->share_lock`. */
static int table_listed(const struct ext2_node *m)
{
    return m->nshared || m->shared_over || m->writing || m->unlisted;
}

/**
 * Whether the table block `blk` may name a block tagged `owner`, a data or
 * pointer block of inode `owner` (`ext2_write_owned`): 0 when that inode is not
 * in it. BCACHE_NAMES_NEW when the device may lack the block: its node has
 * allocated or freed since its blocks were last written, by the test
 * `table_unsynced` makes, or, while a list was lost, is not in memory, had its
 * last close (`closed`) or was loaded again since (`lost_list`). The cache
 * writes such a block before the table block, as it does every shared block
 * dirtied before it. BCACHE_NAMES_OLD otherwise: a block a file overwrote in
 * place is named on the device already, and one an `fsync` took off the list
 * has been written, but perhaps not flushed, which the cache knows. Runs under
 * the cache's walks, under its write lock or its spinlock, so it looks the node
 * up under `em->table_lock`, under which a node leaves the hash before it is
 * freed (`ext2_node_drop`), reads its lists under `em->share_lock` inside it,
 * and sleeps nowhere.
 */
static int table_names(void *arg, uint64_t blk, uint64_t owner)
{
    struct ext2_mount *em = arg;
    struct ext2_node *m;
    uint32_t flags;
    int names;

    if (owner == 0) {
        return BCACHE_NAMES_NEW;
    }
    if (owner > em->inodes || ext2_inode_offset(em, (uint32_t)owner) >> BCACHE_BLOCK_SHIFT != blk) {
        return 0;
    }
    flags = ext2_table_lock(em);
    m = ext2_node_find(em, (uint32_t)owner);
    spin_lock(&em->share_lock);
    names = (m && table_listed(m)) ||
            ((!m || m->lost_list || m->closed) && (em->shared_lost || em->device_lost));
    spin_unlock(&em->share_lock);
    ext2_table_unlock(em, flags);
    return names ? BCACHE_NAMES_NEW : BCACHE_NAMES_OLD;
}

/**
 * The inodes whose slots lie in the table block `blk` (`block_in_table`),
 * from `*first` on, `*count` of them: the only owners `table_names` may say
 * the block names, which bound the cache's look for what it waits for
 * (`bcache_sync_owners`). 1, or 0 for a block outside every table. The
 * cache asks only on a volume of 4 KiB blocks, where its block is the
 * volume's, and the call reads only what the mount fixed.
 */
static int table_owners(void *arg, uint64_t blk, uint64_t *first, uint64_t *count)
{
    const struct ext2_mount *em = arg;
    uint64_t per = BCACHE_BLOCK_BYTES / em->inode_size, at;
    uint32_t g;

    if (!block_in_table(arg, blk)) {
        return 0;
    }
    g = ((uint32_t)blk - em->first_data) / em->bpg;
    at = (blk - ext2_le32(em->gd + g * 32 + 8)) * per;
    *first = (uint64_t)g * em->ipg + at + 1;
    *count = at + per <= em->ipg ? per : em->ipg - at;
    return 1;
}

/** The `unmount` of `vfs_ops`: the mount's nodes, batch, descriptors and
 * record freed; a batch still pending on a removed device is recorded as a
 * failure first. The mount is asked whether the device has gone, since a
 * pulled stick's own device says so before its view does (`usbdisk_left`). */
void ext2_unmount(struct vfs_mount *mnt)
{
    struct ext2_mount *em = ext2_em_of(mnt);

    bcache_sync_last(em->dev, 0, 0, 0);
    if (vfs_mount_gone(mnt) && em->wb && em->wb->count) {
        (void)ext2_writeback_error(em, -EIO);
    }
    ext2_nodes_free(em);
    ext2_newdirs_free(em);
    ext2_held_end(em);
    mnt->priv = 0;
    ext2_writeback_free(em->wb);
    kfree(em->gd);
    kfree(em);
}

/**
 * Whether the mount puts each metadata write, and each stage of a file's
 * write, on the medium before the next, in the order this driver keeps, as
 * a mount with `sync` or `dirsync` requires. Any other mount writes back as
 * Linux's ext2 does: what an operation changes stays dirty in the buffer
 * cache, and reaches the disk, in no promised order, at `sync`, `fsync`,
 * `syncfs`, unmount, the periodic sync of `update` and the cache's eviction;
 * a stop of the kernel or of the power before then can leave the volume in
 * a state the order does not promise, which `e2fsck` repairs.
 */
int ext2_em_strict(const struct ext2_mount *em)
{
    return em->mnt && (em->mnt->flags & (VFS_MS_SYNCHRONOUS | VFS_MS_DIRSYNC)) != 0;
}

/** A barrier of the order: `bcache_sync` of the mount's device on a strict
 * mount, and nothing on one that writes back, whose order is `sync`'s. 0,
 * or -errno. */
int ext2_em_sync(struct ext2_mount *em)
{
    return ext2_em_strict(em) ? bcache_sync(em->dev) : 0;
}

/**
 * Whether the mount's write of a device failed: its `write_error`, which
 * `vfs_device_failed` and `ext2_writeback_error` set without calling the
 * mode's transitions, or its device's mark of a failed or removed write.
 * Such a mount is FAILED whatever its mode: it admits nothing, allocates
 * nothing and writes nothing more until it is unmounted.
 */
int ext2_failed(const struct ext2_mount *em)
{
    return em->mnt->write_error || (em->dev->flags & (BLOCK_GONE | BLOCK_WRITE_FAILED));
}

/** Whether the mount admits a new change of the volume: EXT2_MODE_RW and
 * not failed, as Linux's VFS admits one only without SB_RDONLY. */
int ext2_admits(const struct ext2_mount *em)
{
    return em->mode == EXT2_MODE_RW && !ext2_failed(em);
}

/** Whether the mount gives out blocks and inodes: as `ext2_admits`, so that
 * an operation under way on a stopped mount that needs one gives up and
 * rolls back as at ENOSPC. */
int ext2_allocates(const struct ext2_mount *em)
{
    return em->mode == EXT2_MODE_RW && !ext2_failed(em);
}

/** Whether the mount writes, to finish, roll back, reclaim or drain what is
 * under way: EXT2_MODE_RW and EXT2_MODE_STOPPED, as Linux's ext2 writes
 * under SB_RDONLY (fs/ext2/inode.c:71-111), and EXT2_MODE_RO only while it
 * opens (`em->opening`); never once failed. */
int ext2_writes(const struct ext2_mount *em)
{
    if (ext2_failed(em)) {
        return 0;
    }
    return em->mode != EXT2_MODE_RO || em->opening;
}

/** Whether the mount writes its superblock's state, the valid bit and the
 * counts: EXT2_MODE_RW and not failed, as Linux's `ext2_sync_super` and
 * `ext2_error` write it only without SB_RDONLY (fs/ext2/super.c:57, 155). */
int ext2_keeps_state(const struct ext2_mount *em)
{
    return em->mode == EXT2_MODE_RW && !ext2_failed(em);
}

/**
 * Whether a change of attributes or of the namespace may be made: 0, -EROFS
 * on a mount that admits none (`ext2_admits`), or the drain's -errno. A
 * strict mount drains the batch first, so that the change's writes through
 * reach the medium after the file data and pointers an inode it stores
 * names. A mount that writes
 * back does not: `ext2_write_bytes` keeps the batch's images current, and
 * `ext2_punch` drains a batch that holds the file it frees. The caller holds
 * the node lock the change needs.
 */
int ext2_assert_writable(struct vfs_mount *mnt, struct ext2_mount *em)
{
    int rc = 0;

    if (ext2_em_strict(em)) {
        rc = ext2_writeback_drain(em);
    }
    (void)mnt;
    if (rc == 0 && !ext2_admits(em)) {
        rc = -EROFS;
    }
    return rc;
}

static int sb_write(struct ext2_mount *em, int sync);

/**
 * Report a fault of the volume met at run time, once the caller has logged
 * it, as Linux's `ext2_error` does (fs/ext2/super.c:49-80), each time it is
 * met, whatever the state was before. The error bit is set in memory under
 * `em->count_lock`, then, on a writable mount, the superblock written to
 * the medium under `em->super`. A failed read of the superblock's block in
 * that write is logged here, keeps the bit in memory for the next store and
 * is reported to no policy (READ_QUIET), so that the report never calls
 * itself again, as Linux's `ext2_sync_super` writes the buffer it keeps and
 * reads nothing. A remount read-only that is writing the
 * state meanwhile writes it again with the bit before it lets the mount
 * stop writing (`finish_writes`), as Linux's bit, set under `s_lock`,
 * reaches the disk while a remount syncs; a mount that does not keep its
 * state (`ext2_keeps_state`) keeps the bit in memory alone, which a remount
 * writable writes. Then the mount's policy (`em->errors`):
 * EXT2_ERRORS_CONTINUE goes on; EXT2_ERRORS_RO moves EXT2_MODE_RW to
 * EXT2_MODE_STOPPED and sets the VFS's read-only flag in the same hold of
 * `em->super`, waiting for nobody, as Linux sets SB_RDONLY: no new operation
 * is admitted and no block or inode is allocated, while the operations under
 * way, the caller's among them, write what finishes or rolls back their
 * changes (`ext2_writes`), and only a remount writable, which waits for them
 * and checks the volume, ends the stop (`remount_writable`); the batch's
 * writes accepted before are drained by the flusher, a sync or that
 * remount; and EXT2_ERRORS_PANIC stops the kernel, on any mount. The caller
 * holds no buffer.
 */
void ext2_mark_error(struct ext2_mount *em)
{
    int stop;

    (void)ext2_state_change(em, EXT2_ERROR_FS, 0);
    ext2_super_lock(em);
    if (ext2_keeps_state(em) && sb_write(em, WRITE_DURABLE | WRITE_KIND(READ_QUIET)) != 0) {
        klog(KLOG_WARN, "ext2", "superblock cannot be stored: the error stays in memory");
    }
    stop = em->mode == EXT2_MODE_RW && em->errors == EXT2_ERRORS_RO;
    if (stop) {
        em->mode = EXT2_MODE_STOPPED;
        (void)vfs_mount_stop(em->mnt, 0);
    }
    ext2_super_unlock(em);
    if (em->errors == EXT2_ERRORS_PANIC) {
        k_panic("ext2: panic from previous error");
    }
    if (stop) {
        klog(KLOG_CRIT, "ext2", "error: remounting read-only");
    }
}

/** Hold the superblock's block for `use`, on a volume with a journal in the
 * caller's handle, and point `*sb` at its fields. 0, or the errors of
 * `ext2_meta_get`. */
int ext2_super_get(struct ext2_mount *em, int use, struct ext2_meta *m, uint8_t **sb)
{
    int rc = ext2_meta_get(em, META_SUPER, 0, 1024u >> em->block_shift, use, m);

    if (rc == 0) {
        *sb = m->data + (1024u & (em->block_size - 1));
    }
    return rc;
}

/** Write the superblock's free counts and its state as `ext2_write_bytes` does
 * with `sync`, whose `WRITE_KIND` names the rule of a failed read of the
 * block, under `em->super`, read in one step under `em->count_lock` after it
 * is taken, so that the last write carries the latest values; 0, or -errno. */
static int sb_write(struct ext2_mount *em, int sync)
{
    uint8_t raw[8], state[2];
    uint32_t flags;
    int rc;

    ext2_super_lock(em);
    flags = spin_lock_irqsave(&em->count_lock);
    LE32_PUT(raw, (uint32_t)em->free_blocks);
    LE32_PUT(raw + 4, (uint32_t)em->free_inodes);
    LE16_PUT(state, em->state);
    spin_unlock_irqrestore(&em->count_lock, flags);
    rc = ext2_write_bytes(em, 1024 + 12, raw, 8, sync);
    if (rc == 0) {
        rc = ext2_write_bytes(em, 1024 + 58, state, 2, sync);
    }
    ext2_super_unlock(em);
    return rc;
}

/** Write the superblock's free counts and its state to the medium, on any
 * mount; 0, or -errno. */
int ext2_sb_store(struct ext2_mount *em)
{
    return sb_write(em, WRITE_DURABLE | WRITE_KIND(READ_SUPER));
}

/** Leave the superblock's free counts and its state dirty in the cache, for
 * the sync that follows; 0, or -errno. */
int ext2_sb_note(struct ext2_mount *em)
{
    return sb_write(em, WRITE_KIND(READ_SUPER));
}

/* ---- the mount ---- */

/**
 * The largest regular file a volume with `1 << block_shift`-byte blocks
 * can hold, Linux's `s_maxbytes` for ext2 (`ext2_max_size`,
 * fs/ext2/super.c:730): the direct, single, double and triple pointers'
 * reach, unless a dense file that large, its pointer blocks counted, would
 * pass the 32-bit `i_blocks` count of 512-byte units; then the most data
 * blocks that, with the pointer blocks they need, fit that count. Linux's
 * cap at MAX_LFS_FILESIZE never binds for blocks of 4 KiB or less, whose
 * limit is under 2 TiB. The divisions are of 32-bit values, which the kernel
 * makes without libgcc.
 */
uint64_t ext2_file_limit(uint32_t block_shift)
{
    uint32_t ppb = (uint32_t)1 << (block_shift - 2);
    uint32_t upper = 0xFFFFFFFFu >> (block_shift - 9);
    uint32_t meta = 1 + (1 + ppb) + (1 + ppb + ppb * ppb);
    uint64_t res = EXT2_NDIR + (uint64_t)ppb + (uint64_t)ppb * ppb + (uint64_t)ppb * ppb * ppb;

    if (res + meta > upper) {
        res = upper;
        upper -= EXT2_NDIR + ppb;
        meta = 1;
        if (upper < ppb * ppb) {
            meta += 1 + (upper + ppb - 1) / ppb;
        } else {
            meta += 1 + ppb;
            upper -= ppb * ppb;
            meta += 1 + (upper + ppb - 1) / ppb + (upper + ppb * ppb - 1) / (ppb * ppb);
        }
        res -= meta;
    }
    return res << block_shift;
}

/** Take the superblock `sb`'s state into `em`, and its s_errors as the
 * error policy unless `errors=` set one: an unknown value is remount-ro, as
 * Linux's `ext2_fill_super` takes it (fs/ext2/super.c:898-903). */
static void state_take(struct ext2_mount *em, const uint8_t *sb)
{
    uint32_t v = ext2_le16(sb + 60);

    em->state = ext2_le16(sb + 58);
    em->disk_errors = v == EXT2_ERRORS_PANIC || v == EXT2_ERRORS_CONTINUE ? (int)v : EXT2_ERRORS_RO;
    if (em->errors == 0) {
        em->errors = em->disk_errors;
    }
}

/** Log `ext2: refused: FIELD` and return -EINVAL, which fails the mount on
 * `field`. */
static int refuse(const char *field)
{
    klog(KLOG_WARN, "ext2", "refused: %s", field);
    return -EINVAL;
}

/**
 * Set the mode of the mount `mnt` of `em`, asked for with `flags`, once the
 * volume is read: read-only when `flags` or the features ask it, the
 * latter by the reason `readonly_why`, which is logged, or when the check
 * of a volume not cleanly unmounted stops (`ext2_check_volume`), and
 * writable otherwise. A mount the driver makes read-only has VFS_MS_RDONLY
 * set in `mnt->flags`. 0, or the check's -errno.
 */
static int mount_mode(struct ext2_mount *em, struct vfs_mount *mnt, uint32_t flags,
                      const char *readonly_why)
{
    int writable = !readonly_why && !(flags & VFS_MS_RDONLY);
    int rc;

    if (writable && (!(em->state & EXT2_VALID_FS) || (em->state & EXT2_ERROR_FS))) {
        rc = ext2_check_volume(em);
        if (rc < 0) {
            return rc;
        }
        writable = rc == 0;
    }
    em->mode = writable ? EXT2_MODE_RW : EXT2_MODE_RO;
    em->readonly_why = readonly_why;
    if (readonly_why) {
        klog(KLOG_WARN, "ext2", "mounted read-only: %s", readonly_why);
    }
    if (!writable) {
        mnt->flags |= VFS_MS_RDONLY;
    }
    return 0;
}

/**
 * The constructor's work on the record `em`, which `ext2_mount` frees, with
 * its nodes, batch and descriptors, when this fails: the volume checked
 * field by field before anything is published, the superblock's magic,
 * revision, sizes and counts, the features against the three sets, the
 * descriptors against the volume, and the root inode; then, for a writable
 * mount, the check of a volume not cleanly unmounted, which leaves the mount
 * read-only when it stops (`ext2_check_volume`), and the batch. Returns
 * 0 with `mnt->priv` and `mnt->root` set and the record `ext2: mounted:
 * ...`, or the errors `vfs_ext2_type` lists in ext2.h.
 *
 * A group count whose descriptor table, 32 bytes a group, would overflow
 * the size asked of the heap or not fit the volume fails the mount, since the
 * product would wrap and the checks after it read past what was allocated.
 * Each group's two bitmaps and inode table must lie in that group, past its
 * superblock copy and descriptors when it has them, and apart from each
 * other; that is where `ext2_data_block_ok` looks for them.
 */
static int ext2_mount_on(struct ext2_mount *em, struct vfs_mount *mnt, block_device_t *dev,
                         uint32_t flags)
{
    uint8_t sb[1024];
    uint32_t log_size, rev, unknown;
    const char *readonly_why = 0;
    struct ext2_node *root;
    uint32_t g;
    int rc;

    em->dev = dev;
    em->mnt = mnt;
    em->next_generation = ext2_now_seconds() << 8;
    rc = ext2_read_bytes(em, READ_QUIET, 0, 1024, sb, sizeof(sb));
    if (rc != 0) {
        return rc;
    }
    if (ext2_le16(sb + 56) != EXT2_SUPER_MAGIC) {
        return refuse("magic");
    }
    rev = ext2_le32(sb + 76);
    if (rev > 1) {
        return refuse("revision");
    }
    log_size = ext2_le32(sb + 24);
    if (log_size > 2) {
        return refuse("block size");
    }
    em->block_size = 1024u << log_size;
    em->block_shift = 10 + log_size;
    em->file_limit = ext2_file_limit(em->block_shift);
    mnt->max_bytes = em->file_limit;
    em->inodes = ext2_le32(sb + 0);
    em->blocks = ext2_le32(sb + 4);
    em->r_blocks = ext2_le32(sb + 8);
    em->first_data = ext2_le32(sb + 20);
    em->bpg = ext2_le32(sb + 32);
    em->ipg = ext2_le32(sb + 40);
    state_take(em, sb);
    if (rev == 0) {
        em->inode_size = 128;
        em->first_ino = 11;
        em->compat = em->incompat = em->ro_compat = 0;
    } else {
        em->first_ino = ext2_le32(sb + 84);
        em->inode_size = ext2_le16(sb + 88);
        em->compat = ext2_le32(sb + 92);
        em->incompat = ext2_le32(sb + 96);
        em->ro_compat = ext2_le32(sb + 100);
        ext4_hash_seed_read(&em->hash, sb);
        if (em->compat & EXT2_COMPAT_RESIZE_INODE) {
            em->reserved_gdt = ext2_le16(sb + 206);
        }
    }
    if (em->inode_size != 128 && em->inode_size != 256) {
        return refuse("inode size");
    }
    if (em->first_data != (log_size == 0 ? 1u : 0u)) {
        return refuse("first data block");
    }
    if (em->blocks == 0 || em->bpg == 0 || em->ipg == 0 || em->inodes == 0 ||
        em->bpg > em->block_size * 8 || em->ipg > em->block_size * 8 || em->first_ino < 2 ||
        em->first_ino > em->inodes) {
        return refuse("counts");
    }
    if ((uint64_t)em->blocks * em->block_size > dev->sector_count * (uint64_t)dev->sector_size) {
        return refuse("block count past the device");
    }
    em->groups = (em->blocks - em->first_data + em->bpg - 1) / em->bpg;
    if ((uint64_t)em->groups * em->ipg < em->inodes) {
        return refuse("inodes past the groups");
    }
    if ((uint64_t)em->first_data + 1 + ext2_gd_blocks(em) + em->reserved_gdt > em->blocks) {
        return refuse("descriptor table past the volume");
    }
    unknown = em->incompat & ~EXT2_INCOMPAT_FILETYPE;
    if (unknown != 0) {
        klog(KLOG_WARN, "ext2", "refused: incompatible feature 0x%x", (int)unknown);
        return -EINVAL;
    }
    /* A new large inode covers every extra field, or more where the
     * superblock wants more; with `extra_isize` every inode has at least
     * the superblock's minimum. */
    if (em->inode_size > EXT2_GOOD_OLD) {
        uint32_t room = em->inode_size - EXT2_GOOD_OLD;
        uint32_t min = (em->ro_compat & EXT2_RO_EXTRA_ISIZE) ? ext2_le16(sb + 348) : 0;
        uint32_t want = (em->ro_compat & EXT2_RO_EXTRA_ISIZE) ? ext2_le16(sb + 350) : 0;

        em->new_extra = EXT2_EXTRA_NEW;
        if (want > em->new_extra && !(want & 3u) && want <= room) {
            em->new_extra = want;
        }
        if ((min & 3u) || min > room) {
            readonly_why = "the minimum extra inode size does not fit the inode";
        } else if (min > em->new_extra) {
            em->new_extra = min;
        }
    }
    unknown = em->ro_compat & ~(EXT2_RO_SPARSE_SUPER | EXT2_RO_LARGE_FILE | EXT2_RO_EXTRA_ISIZE);
    if (unknown != 0) {
        readonly_why = "unknown read-only-compatible feature";
    } else if (!readonly_why && em->block_size != 4096) {
        readonly_why = "a block size below 4096 cannot be written in order";
    }
    if (em->groups == 0 || em->groups > 0xFFFFFFFFu / 33 || em->blocks <= em->first_data ||
        (em->groups * 32 + em->block_size - 1) / em->block_size > em->blocks - em->first_data - 1) {
        klog(KLOG_WARN, "ext2", "refused: %d groups do not fit a table on %d blocks",
             (int)em->groups, (int)em->blocks);
        return -EINVAL;
    }
    em->gd = kzalloc(em->groups * 33); /* and a byte per group (`bitmap_check`) */
    if (!em->gd) {
        return -ENOMEM;
    }
    rc = ext2_read_bytes(em, READ_QUIET, 0, (uint64_t)(em->first_data + 1) * em->block_size, em->gd,
                         em->groups * 32);
    if (rc != 0) {
        return rc;
    }
    em->free_blocks = 0;
    em->free_inodes = 0;
    for (g = 0; g < em->groups; g++) {
        const uint8_t *gd = em->gd + g * 32;
        uint32_t bb = ext2_le32(gd + 0), ib = ext2_le32(gd + 4), it = ext2_le32(gd + 8);
        uint32_t lo = em->first_data + g * em->bpg;
        uint32_t hi = lo + em->bpg;
        uint32_t tables = ext2_inode_table_blocks(em);

        if (hi > em->blocks) {
            hi = em->blocks;
        }
        if (ext2_has_super(em, g)) {
            lo += 1 + ext2_gd_blocks(em);
        }
        if (bb < lo || bb >= hi || ib < lo || ib >= hi || it < lo || tables == 0 ||
            (uint64_t)it + tables > hi || bb == ib || (bb >= it && bb < it + tables) ||
            (ib >= it && ib < it + tables)) {
            klog(KLOG_WARN, "ext2",
                 "refused: group %d: bitmaps at %d and %d, table at %d, "
                 "in blocks %d to %d",
                 (int)g, (int)bb, (int)ib, (int)it, (int)lo, (int)hi);
            return -EINVAL;
        }
        /* Against the group's own size: the last group is often short. */
        if (ext2_le16(gd + 12) > hi - (em->first_data + g * em->bpg) ||
            ext2_le16(gd + 14) > (g == em->groups - 1 ? em->inodes - g * em->ipg : em->ipg)) {
            return refuse("group free count");
        }
        em->free_blocks += ext2_le16(gd + 12);
        em->free_inodes += ext2_le16(gd + 14);
    }
    root = ext2_node_for(em, EXT2_ROOT_INO, &rc);
    if (!root) {
        return rc == -ESTALE ? refuse("the root inode is freed") : rc;
    }
    if ((root->mode & S_IFMT_) != S_IFDIR_) {
        ext2_node_drop(em, root); /* not ext2_put: the mount is not on `mnt` yet */
        return refuse("root inode");
    }
    rc = mount_mode(em, mnt, flags, readonly_why);
    if (rc != 0) {
        ext2_node_drop(em, root);
        return rc;
    }
    em->alloc_hint = em->first_data;
    if (em->mode == EXT2_MODE_RW) {
        rc = ext2_writeback_init(em);
        if (rc != 0) {
            ext2_node_drop(em, root);
            return rc;
        }
        em->valid_cleared = 1;
    }
    mnt->priv = em;
    mnt->root = root;
    mnt->sb_renames = em->journal ? VFS_RENAMES_WHOLE : VFS_RENAMES_PLAIN;
    klog(KLOG_INFO, "ext2", "mounted: %d blocks of %d, %d inodes, %d groups%s", (int)em->blocks,
         (int)em->block_size, (int)em->inodes, (int)em->groups,
         em->mode == EXT2_MODE_RW ? "" : ", read-only");
    return 0;
}

/** Emit the active ext2 error policy. */
static void ext2_options(const struct vfs_mount *mnt, vfs_option_emit emit, void *out)
{
    const struct ext2_mount *em = mnt->priv;

    if (em->errors == EXT2_ERRORS_CONTINUE) {
        emit(out, "errors=continue", 0, VFS_OPT_WORD);
    } else if (em->errors == EXT2_ERRORS_PANIC) {
        emit(out, "errors=panic", 0, VFS_OPT_WORD);
    } else if (em->disk_errors != EXT2_ERRORS_RO) {
        emit(out, "errors=remount-ro", 0, VFS_OPT_WORD);
    }
}

/** The constructor of `vfs_ext2_type`, whose contract is in ext2.h: the
 * record from the heap, its policy set by `errors=` of `options` when they
 * have it (`errors_option`), given to `ext2_mount_on` and freed, with its
 * nodes, batch and descriptors, when that fails. */
int ext2_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags, const char *options)
{
    struct ext2_mount *em = kzalloc(sizeof(*em));
    int rc;

    if (!em) {
        return -ENOMEM;
    }
#ifdef RACH2_LOCKDEP
    em->lockdep_depth = block_depth(dev);
#endif
    ext2_em_locks_init(em);
    rc = errors_option(options, &em->errors);
    if (rc == 0) {
        rc = ext2_mount_on(em, mnt, dev, flags);
    }
    if (rc != 0) {
        ext2_nodes_free(em);
        ext2_writeback_free(em->wb);
        kfree(em->gd);
        kfree(em);
    } else {
        mnt->show_options = ext2_options;
        /* A rename's or a removal's write of its directory waits for the
         * disk with the directories locked; no other walk waits for it. */
        mnt->names_after_call = 1;
        if (em->block_size == BCACHE_BLOCK_BYTES) {
            bcache_sync_last(dev, block_in_table, table_names, em);
            bcache_sync_owners(dev, table_owners);
            bcache_sync_slots(dev, em->inode_size);
        }
    }
    return rc;
}
