/*
 * ext2_super.c: an ext2 volume's superblock and its mount: the options, the
 * counts of free blocks and inodes, the policy for errors, statfs, remount,
 * shutdown and unmount.
 */

#include "ext2_internal.h"
#include "../block/disk.h"
#include "../mm/filecache.h"
#include "dcache.h"
#include "extsuper.h"

/* Fields of the superblock beside those of extsuper.h, by their offsets. */
#define SB_LOG_CLUSTER   28
#define SB_RESERVED_GDT  206
#define SB_JOURNAL_INO   224
#define SB_DESC_SIZE     254
#define SB_BLOCKS_HIGH   336
#define SB_RESERVED_HIGH 340
#define SB_FREE_HIGH     344
#define SB_BACKUPS       588
#define SB_ORPHAN_INO    640

/* The features a volume without a journal may not have to be written, and those
 * whose volumes this driver writes with one beside ext3's. */
#define EXT4_INCOMPAT \
    (EXT4_INCOMPAT_EXTENTS | EXT2_INCOMPAT_64BIT | EXT2_INCOMPAT_FLEX_BG | EXT2_INCOMPAT_CSUM_SEED)
#define EXT4_RO_COMPAT \
    (EXT2_RO_HUGE_FILE | EXT2_RO_UNINIT_BG | EXT2_RO_DIR_NLINK | EXT2_RO_METADATA_CSUM)

/** Change the free block count by `delta` and, when `hint` is not 0, make it
 * the allocation hint, under `em->count_lock`. The caller holds the lock of
 * the group whose descriptor changed with the count. */
void ext2_count_blocks(struct ext2_mount *em, int delta, ext2_blk_t hint)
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
ext2_blk_t ext2_alloc_hint(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock);
    ext2_blk_t v = em->alloc_hint;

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

/** Add the bits `bits` to the feature word `word`, `em->compat`,
 * `em->incompat` or `em->ro_compat`, in one step; returns the new word. Bits
 * are only ever added while writers are in, so a write of an older value is
 * overtaken by the write of the newer one that follows it. */
uint32_t ext2_feature_add(struct ext2_mount *em, uint32_t *word, uint32_t bits)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock);
    uint32_t v;

    *word |= bits;
    v = *word;
    spin_unlock_irqrestore(&em->count_lock, flags);
    return v;
}

/** Take the bits `bits` from the feature word `word`, as `ext2_feature_add`
 * adds them, on a mount with no writer; returns the new word. */
uint32_t ext2_feature_drop(struct ext2_mount *em, uint32_t *word, uint32_t bits)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock);
    uint32_t v;

    *word &= ~bits;
    v = *word;
    spin_unlock_irqrestore(&em->count_lock, flags);
    return v;
}

/**
 * The `statfs` of `vfs_ops`: the volume's size, free and reserved blocks and
 * inodes, those kept for the nodes of extent trees among the reserved
 * (`ext2_node_spare`) and the kept frees among the free (`ext2_late_free`),
 * read as one word with no lock. The size leaves out the blocks of the volume's
 * own structures (`em->overhead`), as Linux does under its default `bsddf`, so
 * `df` counts as used only what files and directories take, as `du` does.
 * Always 0.
 */
int ext2_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    struct ext2_mount *em = ext2_em_of(mnt);

    st->magic = EXT2_SUPER_MAGIC;
    st->bsize = em->block_size;
    st->blocks = em->blocks > em->overhead ? em->blocks - em->overhead : 0;
    st->bfree = (ext2_free_blocks(em) + em->lates) << em->cluster_shift;
    st->reserved = em->r_blocks + ext2_node_spare(em);
    st->files = em->inodes;
    st->ffree = ext2_free_inodes(em);
    st->namelen = EXT2_NAME_MAX;
    return 0;
}

/* The rounds the end of the mount's writes makes for data the disk refuses. */
#define FINISH_ROUNDS 4

/**
 * `ext2_sync_volume` for the end of the mount's writes, with what the disk
 * refuses of files' data given up (`ext2_refused_settle`) and the changes that
 * makes synced in turn, until nothing is left. The work that does so otherwise
 * rests when it returns, but for the gate's owner, whose gate keeps it out.
 * What the rounds leave is a failure of the volume. 0 or -errno.
 */
static int sync_settled(struct vfs_mount *mnt, int *settle, int owner)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    int rc = ext2_sync_volume(mnt, settle, owner), i, again = 0;

    for (i = 0; rc == 0 && bcache_refused(em->dev, 0) != 0; i++) {
        rc = i < FINISH_ROUNDS ? ext2_refused_settle(em, owner) : -EIO;
        rc = rc != 0 ? ext2_writeback_error(em, rc) : ext2_sync_volume(mnt, &again, owner);
        *settle = *settle != 0 || rc != 0 ? *settle : again;
    }
    if (!owner) {
        ext2_refused_rest(em);
    }
    return rc;
}

/**
 * `finish_writes` on a volume with a journal: everything synced, then the
 * journal's last commit and its end, and only then the marks of a volume in use
 * cleared and the mount read-only, also for an unmount (`ext2_log_end`). A
 * node whose store failed leaves the error bit, and orphans that are still
 * open stay on the volume for the next mount. 0, or the error after which the
 * volume is left to a replay and the mount has failed.
 */
static int finish_logged(struct vfs_mount *mnt, int owner)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    int settle, rc = sync_settled(mnt, &settle, owner);

    if (rc != 0 || em->mode != EXT2_MODE_RW) {
        return rc;
    }
    if (settle != 0) {
        (void)ext2_state_change(em, EXT2_ERROR_FS, 0);
    }
    rc = ext2_log_end(em);
    return rc != 0 ? ext2_writeback_error(em, rc) : 0;
}

/**
 * The end of a writable mount's writes, for an unmount and, with `readonly`
 * set, a remount read-only, on a volume with a journal by `finish_logged` and
 * else as follows: `sync_settled`, by the gate's owner when `owner` is set,
 * as a remount and a shutdown are, which holds the final puts back from here on
 * (`ext2_em_hold`) and stores every marked node, and then, on a mount that
 * keeps its superblock's state (`ext2_keeps_state`), the valid bit set again
 * when this mount cleared it, the error bit is clear and no marked node failed
 * its store, and the state written to the medium under `em->super`. A store
 * that failed was reported where it arose, so it fails neither the unmount nor
 * the remount: the node's change is lost with it, as Linux loses a dirty inode
 * whose write fails, and the error bit has the next mount check the volume.
 * With `readonly`, the mode goes from EXT2_MODE_RW to EXT2_MODE_RO under the
 * same hold of `em->super`, so that a sync sees the mount writable before the
 * write of the state or read-only after it (`ext2_sync`); a mount a fault
 * stopped meanwhile stays stopped, so that only a remount writable ends the
 * stop. 0, or -errno; a failed write of the state clears the valid bit again
 * and is recorded as the batch's error.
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
    uint32_t state, flags;
    int settle, rc, again;

    if (owner) {
        ext2_em_hold(em);
    }
    if (em->log.used) {
        return finish_logged(mnt, owner);
    }
    rc = sync_settled(mnt, &settle, owner);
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
 * not own the gate. The mount is left writable for `ext2_abort_unmount`, but
 * for one with a journal, which only reads from here on, all it had on the
 * medium. 0, or -errno. */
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

/* What the options of a mount or a remount say. */
struct ext2_asked {
    int errors; /* EXT2_ERRORS_, or 0 for none given */
    int noload; /* `noload`, or `norecovery`, its other name */
};

/** Read the option of the text from `key` to `end` into `asked`: 0, or
 * -EINVAL, logged, for a value that is not taken. */
static int option_read(const char *key, const char *end, struct ext2_asked *asked)
{
    if (option_is(key, end, "noload") || option_is(key, end, "norecovery")) {
        asked->noload = 1;
    } else if (end - key >= 7 && option_is(key, key + 7, "errors=")) {
        if (option_is(key + 7, end, "continue")) {
            asked->errors = EXT2_ERRORS_CONTINUE;
        } else if (option_is(key + 7, end, "remount-ro")) {
            asked->errors = EXT2_ERRORS_RO;
        } else if (option_is(key + 7, end, "panic")) {
            asked->errors = EXT2_ERRORS_PANIC;
        } else {
            klog(KLOG_WARN, "ext2", "refused: errors=");
            return -EINVAL;
        }
    } else if (end - key >= 5 && option_is(key, key + 5, "data=") &&
               !option_is(key + 5, end, "ordered")) {
        klog(KLOG_WARN, "ext2", "refused: %s: only data=ordered is kept",
             option_is(key + 5, end, "journal")     ? "data=journal"
             : option_is(key + 5, end, "writeback") ? "data=writeback"
                                                    : "data=");
        return -EINVAL;
    }
    return 0;
}

/**
 * Read `options`, mount(2)'s data or NULL, into `asked`: `errors=`, which
 * overrides the disk's s_errors as in Linux's `parse_options`
 * (fs/ext2/super.c:523-532), `noload`, and `data=`, of which `ordered` alone is
 * taken; the last one given counts, and other options are ignored. 0, or
 * -EINVAL, logged.
 */
static int options_read(const char *options, struct ext2_asked *asked)
{
    const char *p = options ? options : "";
    int rc = 0;

    asked->errors = asked->noload = 0;
    while (rc == 0 && *p) {
        const char *key = p;

        while (*p && *p != ',') {
            p++;
        }
        rc = option_read(key, p, asked);
        if (*p == ',') {
            p++;
        }
    }
    return rc;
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
 * Refuse to make a mount write that has something left to write or to free, a
 * stopped one or one read-only with a removed file still open, once `e2fsck`
 * has checked the volume since the mount read it (`last_check`): what is left
 * is of the volume as it was. The check has freed a removed file's blocks, for
 * one, and the last put would free them again, from whoever has them by then.
 * The superblock is read past the cache, before anything is written. A stopped
 * mount is EXT2_MODE_RO from here on, so that no last put frees anything. 0;
 * -EUCLEAN, logged; or the read's -errno.
 */
static int checked_since(struct ext2_mount *em)
{
    uint8_t raw[4];
    int rc;

    if (em->mode != EXT2_MODE_STOPPED && nodes_unlinked(em) == 0) {
        return 0;
    }
    bcache_forget(em->dev, 1024 >> em->cache_shift);
    rc = ext2_read_bytes(em, READ_QUIET, 0, 1024 + 64, raw, sizeof(raw));
    if (rc == 0 && ext2_le32(raw) != em->last_check) {
        klog(KLOG_WARN, "ext2", "remount: the volume was checked since it was stopped: unmount it");
        ext2_super_lock(em);
        em->mode = EXT2_MODE_RO;
        ext2_super_unlock(em);
        rc = -EUCLEAN;
    }
    return rc;
}

static int volume_again(struct ext2_mount *em, const char **why);
static int mode_logged(struct ext2_mount *em, int writable, const char **why);

/** Log why a remount to write leaves the volume read-only. -EROFS. */
static int stays_readonly(const char *why)
{
    klog(KLOG_WARN, "ext2", "remount: stays read-only: %s", why);
    return -EROFS;
}

/**
 * `remount_writable` on a volume with a journal: what e2fsck may have changed
 * on the read-only mount is read again (`volume_again`), the journal found and
 * made empty, and the mount opened as a new one is (`mode_logged`). A mount
 * whose journal was aborted has failed (`ext2_failed`), and an unmount alone
 * ends that, as in Linux. 0; -EROFS, with the reason logged, for a volume that
 * is to be read only; or -errno.
 */
static int remount_logged(struct ext2_mount *em)
{
    const char *why = 0;
    uint32_t flags;
    int rc;

    if (em->readonly_why || ext2_failed(em)) {
        return -EROFS;
    }
    rc = volume_again(em, &why);
    if (rc == 0) {
        rc = ext2_log_load(em, JBD2_WIPE);
    }
    if (rc == 0) {
        rc = mode_logged(em, 1, &why);
    }
    if (rc == 0) {
        flags = spin_lock_irqsave(&em->count_lock);
        em->mode = EXT2_MODE_RW;
        spin_unlock_irqrestore(&em->count_lock, flags);
    }
    return rc > 0 ? stays_readonly(why) : rc;
}

/**
 * Make a read-only mount writable, or one a fault stopped (EXT2_MODE_STOPPED),
 * whose operations under way `ext2_em_close` waited for: the only way a stop
 * ends, but for one of a volume checked meanwhile (`checked_since`). The writes
 * the batch accepted before the fault (`ext2_mark_error`) are drained, the
 * final puts left on the list reaped, the kept frees dropped with their blocks
 * taken (`ext2_late_drop`), every marked node stored (`ext2_nodes_settle`), a
 * directory whose growth failed to store it among them, and the names of data
 * the disk refused taken out (`ext2_refused_settle`), with the mount writing
 * for the purpose (`em->opening`), whether it was stopped or read-only after a
 * remount whose settle failed; then the final puts are held back
 * (`ext2_em_hold`), and a node still marked refuses the check
 * (`nodes_unstored`), so that the check reads the volume the nodes leave. The
 * volume is then read again (`volume_again`), since `e2fsck` may have repaired
 * it: a mount that wrote what it kept from before would undo that. A volume
 * whose valid bit is clear or whose error bit is set is checked as a
 * writable mount checks it. Forget the mount's cached names after the check,
 * which may have cleared a name even if a later repair failed. Set up the batch
 * when the mount has none, clear the valid bit on the medium, and set the mode
 * to EXT2_MODE_RW under `em->super`. A check that stops sets EXT2_MODE_RO and
 * the VFS's read-only flag under `em->super` instead, as a mount whose check
 * stops does (`mount_mode`), before the caller lets the held final puts go: a
 * stopped mount would free their inodes and blocks (`ext2_writes`) on a volume
 * the check found faulty. 0, -EROFS for a volume whose features keep it
 * read-only (`em->readonly_why`), a failed mount (`ext2_failed`), one damaged
 * since or a check that stopped, -EUCLEAN for a volume that changed under what
 * the mount has in use, -ENOMEM for a batch the heap cannot give, the drain's
 * or a marked node's store's -errno, -EIO for a node still marked, or -errno.
 *
 * The check holds no lock: admission is closed (`ext2_em_close`), the mount
 * admits no change and allocates nothing, and the final puts are held back
 * until the caller opens the mount again (`ext2_em_hold`), so no writer,
 * allocation or free of an inode changes what it reads. The batch is set up
 * under `em->batch`, and the state written under `em->super`. A volume with a
 * journal goes by `remount_logged` instead.
 */
static int remount_writable(struct ext2_mount *em)
{
    const char *why = 0;
    int rc;

    if (em->log.used) {
        return remount_logged(em);
    }
    if (em->readonly_why || ext2_failed(em)) {
        return -EROFS;
    }
    rc = checked_since(em);
    if (rc != 0) {
        return rc;
    }
    em->opening = 1;
    rc = ext2_writeback_drain(em);
    ext2_em_reap(em);
    ext2_late_drop(em);
    if (rc == 0) {
        rc = ext2_nodes_settle(em, 1);
    }
    if (rc == 0) {
        rc = ext2_refused_settle(em, 1);
    }
    if (rc == 0) {
        ext2_em_hold(em);
        rc = nodes_unstored(em);
    }
    if (rc == 0) {
        rc = volume_again(em, &why);
        rc = rc > 0 ? stays_readonly(why) : rc;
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
 * (`options_read`) once that succeeds, as Linux's `ext2_remount` sets the
 * options it parsed at its end; a remount that keeps the mount as it is
 * changes only the policy, and other options are ignored, `noload` too, which
 * counts at a mount. -EINVAL for a bad option, before anything changes. The
 * final puts a check held back are reaped once the mount is open again, and the
 * last closes that found the gate closed stored. Admission is closed first, so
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
    struct ext2_asked asked;
    int rc = options_read(options, &asked);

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
    if (rc == 0 && asked.errors != 0) {
        em->errors = asked.errors;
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
 * valid, the volume would keep that inode for good. With a journal the volume
 * has a note of it, and the next mount frees it: a last put that comes while
 * the journal closes, or later, frees nothing (`finish_writes`).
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
    if (ino && em->log.used) {
        klog(KLOG_INFO, "ext2", "shutdown: inode %d removed but open: left to the next mount",
             (int)ino);
    } else if (ino) {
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
    uint32_t bit;

    if (blk < em->first_data || blk >= em->blocks) {
        return 0;
    }
    table = ext2_gd_place(em, ext2_group_of(em, blk, &bit), EXT2_INODE_TABLE);
    return blk >= table && blk < table + ext2_inode_table_blocks(em);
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
    if (owner > em->inodes || ext2_inode_offset(em, (uint32_t)owner) >> em->cache_shift != blk) {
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
 * cache asks only on a volume without a journal, where its block is the
 * volume's (`cache_fit`), and the call reads only what the mount fixed.
 */
static int table_owners(void *arg, uint64_t blk, uint64_t *first, uint64_t *count)
{
    const struct ext2_mount *em = arg;
    uint64_t per = em->cache_bytes / em->inode_size, at;
    uint32_t g, bit;

    if (!block_in_table(arg, blk)) {
        return 0;
    }
    g = ext2_group_of(em, blk, &bit);
    at = (blk - ext2_gd_place(em, g, EXT2_INODE_TABLE)) * per;
    *first = (uint64_t)g * em->ipg + at + 1;
    *count = at + per <= em->ipg ? per : em->ipg - at;
    return 1;
}

/** Give back the record `em` with all it has: its journal, nodes, orphans,
 * batch and descriptors. */
static void record_free(struct ext2_mount *em)
{
    ext2_log_drop(em);
    ext2_nodes_free(em);
    ext2_newdirs_free(em);
    ext2_orphan_close(em);
    ext2_held_end(em);
    ext2_writeback_free(em->wb);
    ext2_gds_free(em);
    jbd2_table_free(&em->zones);
    kfree(em);
}

/** The `unmount` of `vfs_ops`: the mount's record freed with all it has; a
 * batch still pending on a removed device is recorded as a failure first. The
 * mount is asked whether the device has gone, since a pulled stick's own device
 * says so before its view does (`usbdisk_left`). A journal that is open still,
 * since `ext2_prepare_unmount` failed or was not asked, is left to a replay
 * (`ext2_log_drop`). */
void ext2_unmount(struct vfs_mount *mnt)
{
    struct ext2_mount *em = ext2_em_of(mnt);

    ext2_refused_end(em);
    bcache_sync_last(em->dev, 0, 0, 0);
    if (vfs_mount_gone(mnt) && em->wb && em->wb->count) {
        (void)ext2_writeback_error(em, -EIO);
    }
    mnt->priv = 0;
    record_free(em);
}

/**
 * Whether the mount gives the device each metadata write, and each stage of a
 * file's write, before the next, in the order this driver keeps, as a mount
 * with `sync` or `dirsync` requires. A write-through disk has each on its
 * medium then; a USB stick answers from its own cache and may lose one and
 * keep a later one when it is pulled, since only the stages of a drain and
 * the superblock's state are flushed there, as Linux's ext2 flushes none of
 * these writes (`sync_dirty_buffer`).
 *
 * Any other mount writes back as Linux's ext2 does: what an operation changes
 * stays dirty in the buffer cache, and reaches the disk, in no promised order,
 * at `sync`, `fsync`, `syncfs`, unmount, the periodic sync of `update` and the
 * cache's eviction; a stop of the kernel or of the power before then can leave
 * the volume in a state the order does not promise, which `e2fsck` repairs.
 */
int ext2_em_strict(const struct ext2_mount *em)
{
    return em->mnt && (em->mnt->flags & (VFS_MS_SYNCHRONOUS | VFS_MS_DIRSYNC)) != 0;
}

/** A barrier of the order: `bcache_sync` of the mount's device on a strict
 * mount, which leaves a disk that is not write-through its cache
 * (`ext2_em_strict`), and nothing on a mount that writes back, whose order is
 * `sync`'s. 0, or -errno. */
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
 * opens (`em->opening`); never once failed. A stopped mount with a journal
 * writes nothing: what is under way there is not committed, and the replay
 * finds the volume as the last commit left it. */
int ext2_writes(const struct ext2_mount *em)
{
    if (ext2_failed(em)) {
        return 0;
    }
    if (em->mode == EXT2_MODE_STOPPED && em->log.used) {
        return em->opening;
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
 * `ext2_mark_error` on a volume with a journal, as Linux's `ext4_handle_error`:
 * the error bit is in memory already, and nothing is waited for, since the
 * caller may hold a buffer or have a handle open. EXT2_ERRORS_CONTINUE has the
 * superblock stored in a handle of its own by a thread. EXT2_ERRORS_RO aborts
 * the journal, so that no change under way reaches the volume; its error goes
 * into the journal's superblock, and the next mount puts it into the volume's.
 * EXT2_ERRORS_PANIC stops the kernel, the bit stored past the journal first
 * (`ext2_log_panic`). With no journal open the bit stays in memory for the
 * store at its end, if one is under way.
 */
static void mark_error_logged(struct ext2_mount *em)
{
    struct jbd2 *j = ext2_journal_try(em);
    uint32_t flags = spin_lock_irqsave(&em->count_lock);
    int stop = em->mode == EXT2_MODE_RW && em->errors == EXT2_ERRORS_RO;

    if (stop) {
        em->mode = EXT2_MODE_STOPPED;
    }
    spin_unlock_irqrestore(&em->count_lock, flags);
    if (em->errors == EXT2_ERRORS_PANIC) {
        if (j) {
            ext2_log_panic(em, j);
        }
        k_panic("ext2: panic from previous error");
    }
    if (stop) {
        (void)vfs_mount_stop(em->mnt, 0);
        klog(KLOG_CRIT, "ext2", "error: remounting read-only");
    }
    if (j && stop) {
        jbd2_abort(j, -EIO);
    } else if (j) {
        (void)work_queue(work_shared, &em->log.error_work);
    }
    if (j) {
        ext2_journal_let(em);
    }
}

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
 * holds no buffer. On a volume with a journal `mark_error_logged` does it.
 */
void ext2_mark_error(struct ext2_mount *em)
{
    int stop;

    (void)ext2_state_change(em, EXT2_ERROR_FS, 0);
    if (em->log.used) {
        mark_error_logged(em);
        return;
    }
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

/**
 * Store what the mount keeps of the superblock of a volume with a journal, the
 * free counts, the state and the features, in one hold of its block: in the
 * caller's handle, or with no journal open on the medium, the disk flushed. The
 * other fields stay as the block has them, the head of the list of orphans
 * among them, which changes under such a hold (ext2_orphan.c). 0 or -errno.
 */
static int sb_put(struct ext2_mount *em)
{
    struct ext2_meta m;
    uint32_t flags;
    uint8_t *sb;
    int rc = ext2_super_get(em, META_CHANGE, &m, &sb);

    if (rc != 0) {
        return rc;
    }
    flags = spin_lock_irqsave(&em->count_lock);
    LE32_PUT(sb + 12, (uint32_t)em->free_blocks);
    if (em->incompat & EXT2_INCOMPAT_64BIT) {
        LE32_PUT(sb + SB_FREE_HIGH, (uint32_t)(em->free_blocks >> 32));
    }
    LE32_PUT(sb + 16, (uint32_t)em->free_inodes);
    LE16_PUT(sb + 58, em->state);
    em->state_stored = em->state;
    LE32_PUT(sb + EXTSUPER_COMPAT, em->compat);
    LE32_PUT(sb + EXTSUPER_INCOMPAT, em->incompat);
    LE32_PUT(sb + EXTSUPER_RO_COMPAT, em->ro_compat);
    spin_unlock_irqrestore(&em->count_lock, flags);
    rc = ext2_meta_put(&m, 1);
    if (rc == 0 && !em->journal) {
        rc = bcache_sync(em->dev);
        rc = rc == 0 ? bcache_flush(em->dev) : rc;
    }
    return rc;
}

/** Write the superblock's free counts and its state as `ext2_write_bytes` does
 * with `sync`, whose `WRITE_KIND` names the rule of a failed read of the
 * block, under `em->super`, read in one step under `em->count_lock` after it
 * is taken, so that the last write carries the latest values. With
 * WRITE_DURABLE the state is on the medium when it returns: a strict mount's
 * write through may still be in the cache of a USB stick, which is flushed, as
 * Linux's `ext4_commit_super` writes the block with REQ_FUA
 * (fs/ext4/super.c:6274 in 6.18). 0, or -errno. */
static int sb_write(struct ext2_mount *em, int sync)
{
    uint8_t raw[8], state[2];
    uint32_t flags, stored;
    int rc;

    ext2_super_lock(em);
    flags = spin_lock_irqsave(&em->count_lock);
    LE32_PUT(raw, (uint32_t)em->free_blocks);
    LE32_PUT(raw + 4, (uint32_t)em->free_inodes);
    stored = em->state;
    spin_unlock_irqrestore(&em->count_lock, flags);
    LE16_PUT(state, stored);
    rc = ext2_write_bytes(em, 1024 + 12, raw, 8, sync);
    if (rc == 0) {
        rc = ext2_write_bytes(em, 1024 + 58, state, 2, sync);
    }
    if (rc == 0) {
        em->state_stored = stored;
    }
    if (rc == 0 && (sync & WRITE_WAY) == WRITE_DURABLE && ext2_em_strict(em)) {
        rc = bcache_flush(em->dev);
    }
    ext2_super_unlock(em);
    return rc;
}

/** Write the superblock's free counts and its state to the medium, on any
 * mount, or while a journal is open into the caller's handle; 0, or -errno. */
int ext2_sb_store(struct ext2_mount *em)
{
    return em->log.used ? sb_put(em) : sb_write(em, WRITE_DURABLE | WRITE_KIND(READ_SUPER));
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
 * can hold by its pointers, Linux's `s_maxbytes` for ext2 (`ext2_max_size`,
 * fs/ext2/super.c:730): the direct, single, double and triple pointers'
 * reach, unless a dense file that large, its pointer blocks counted, would
 * pass the 32-bit `i_blocks` count of 512-byte units, which is no bound where
 * it is `huge`, by the feature `huge_file`; then the most data
 * blocks that, with the pointer blocks they need, fit that count. Linux's
 * cap at MAX_LFS_FILESIZE never binds for blocks of 4 KiB or less, whose
 * limit is under 2 TiB. The divisions are of 32-bit values, which the kernel
 * makes without libgcc.
 */
uint64_t ext2_file_limit(uint32_t block_shift, int huge)
{
    uint32_t ppb = (uint32_t)1 << (block_shift - 2);
    uint32_t upper = 0xFFFFFFFFu >> (block_shift - 9);
    uint32_t meta = 1 + (1 + ppb) + (1 + ppb + ppb * ppb);
    uint64_t res = EXT2_NDIR + (uint64_t)ppb + (uint64_t)ppb * ppb + (uint64_t)ppb * ppb * ppb;

    if (!huge && res + meta > upper) {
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

/** Whether the volume of `em` is on a disk that stays in the machine, whose
 * superblock may ask for a panic: a stick, or an image behind a loop device,
 * may come from anybody, and its owner must not stop the kernel with it. */
static int disk_stays(const struct ext2_mount *em)
{
    uint32_t flags = disks_lock();
    const struct disk *d = disk_of(em->dev);
    int stays = d && !d->removable;

    disks_unlock(flags);
    return stays;
}

/** Take the superblock `sb`'s state into `em`, and its s_errors as the
 * error policy unless `errors=` set one: an unknown value is remount-ro, as
 * Linux's `ext2_fill_super` takes it (fs/ext2/super.c:898-903), and so is a
 * panic asked for by a disk that may go (`disk_stays`). */
static void state_take(struct ext2_mount *em, const uint8_t *sb)
{
    uint32_t v = ext2_le16(sb + 60);

    em->state = em->state_stored = ext2_le16(sb + 58);
    em->last_check = ext2_le32(sb + 64);
    em->disk_errors = v == EXT2_ERRORS_CONTINUE || (v == EXT2_ERRORS_PANIC && disk_stays(em))
                          ? (int)v
                          : EXT2_ERRORS_RO;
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

/** The names of the features `incompat` and `ro_compat` of the superblock `sb`
 * into `names`. */
static void features_name(const uint8_t *sb, uint32_t incompat, uint32_t ro_compat,
                          char names[EXTSUPER_FEATURES_MAX])
{
    uint8_t only[EXTSUPER_RO_COMPAT + 4];

    k_memcpy(only, sb, sizeof(only));
    LE32_PUT(only + EXTSUPER_COMPAT, 0);
    LE32_PUT(only + EXTSUPER_INCOMPAT, incompat);
    LE32_PUT(only + EXTSUPER_RO_COMPAT, ro_compat);
    extsuper_features(only, names);
}

/** Refuse a volume with features that the type it is mounted as lacks, or for
 * ext4 this kernel, the bits `incompat` and `ro_compat` of the superblock `sb`,
 * logged by their names. Returns -EINVAL. */
static int refuse_features(const struct ext2_mount *em, const uint8_t *sb, uint32_t incompat,
                           uint32_t ro_compat)
{
    const struct vfs_type *type = em->mnt->type;
    char names[EXTSUPER_FEATURES_MAX];

    features_name(sb, incompat, ro_compat, names);
    klog(KLOG_WARN, "ext2", "refused: %s: %s",
         type == &vfs_ext2_type   ? "features ext2 lacks"
         : type == &vfs_ext3_type ? "features ext3 lacks"
                                  : "features not supported",
         names);
    return -EINVAL;
}

/** Give `reason`, damage that e2fsck is to mend, as the one for which the
 * volume of `em` is only read, and put the error in the mount's state, for
 * `error_keep`. A volume that is only read for another reason, such as a
 * feature that is not known, is not to be written and gets no error. */
static void damage_note(struct ext2_mount *em, const char **why, const char *reason)
{
    if (!*why) {
        (void)ext2_state_change(em, EXT2_ERROR_FS, 0);
    }
    *why = reason;
}

/** Whether `rc`, for which a file of the volume's own cannot be used, says that
 * it is damaged or does not read, and not that it is of a kind this driver
 * lacks or that memory is short. */
static int says_damage(int rc)
{
    return rc == -EUCLEAN || rc == -EBADMSG || rc == -EIO || rc == -ESTALE;
}

/** Take the numbers and the features of the superblock `sb` into `em` as they
 * stand, none judged but the block size. The high halves of the block counts,
 * and a descriptor of another size than 32 bytes, come with `64bit` alone. */
static void numbers_take(struct ext2_mount *em, const uint8_t *sb)
{
    uint32_t log_size = ext2_le32(sb + 24);

    em->block_size = 1024u << log_size;
    em->block_shift = 10 + log_size;
    em->inodes = ext2_le32(sb + 0);
    em->blocks = ext2_le32(sb + 4);
    em->r_blocks = ext2_le32(sb + 8);
    em->first_data = ext2_le32(sb + 20);
    em->bpg = ext2_le32(sb + 32);
    em->ipg = ext2_le32(sb + 40);
    em->inode_size = 128;
    em->first_ino = EXT2_FIRST_INO;
    em->desc_size = 32;
    em->compat = em->incompat = em->ro_compat = 0;
    em->reserved_gdt = em->cluster_shift = em->journal_ino = em->orphan_ino = 0;
    if (ext2_le32(sb + 76) != 0) { /* s_rev_level */
        em->first_ino = ext2_le32(sb + 84);
        em->inode_size = ext2_le16(sb + 88);
        em->compat = ext2_le32(sb + EXTSUPER_COMPAT);
        em->incompat = ext2_le32(sb + EXTSUPER_INCOMPAT);
        em->ro_compat = ext2_le32(sb + EXTSUPER_RO_COMPAT);
        ext4_hash_seed_read(&em->hash, sb);
    }
    if (em->compat & EXT2_COMPAT_RESIZE_INODE) {
        em->reserved_gdt = ext2_le16(sb + SB_RESERVED_GDT);
    }
    if (em->compat & EXT2_COMPAT_HAS_JOURNAL) {
        em->journal_ino = ext2_le32(sb + SB_JOURNAL_INO);
    }
    if (em->compat & EXT2_COMPAT_ORPHAN_FILE) {
        em->orphan_ino = ext2_le32(sb + SB_ORPHAN_INO);
    }
    em->backup[0] = ext2_le32(sb + SB_BACKUPS);
    em->backup[1] = ext2_le32(sb + SB_BACKUPS + 4);
    if (em->incompat & EXT2_INCOMPAT_64BIT) {
        em->blocks |= (ext2_blk_t)ext2_le32(sb + SB_BLOCKS_HIGH) << 32;
        em->r_blocks |= (ext2_blk_t)ext2_le32(sb + SB_RESERVED_HIGH) << 32;
        em->desc_size = ext2_le16(sb + SB_DESC_SIZE);
    }
    if (em->ro_compat & EXT2_RO_BIGALLOC) {
        em->cluster_shift = ext2_le32(sb + SB_LOG_CLUSTER) - log_size;
    }
    em->file_limit = ext2_file_limit(em->block_shift, (em->ro_compat & EXT2_RO_HUGE_FILE) != 0);
}

/**
 * Judge the numbers `numbers_take` took, each against the others and the
 * device, and count the groups: no product or sum of them passes its type after
 * this. 0, or -EINVAL, logged.
 */
static int numbers_judge(struct ext2_mount *em)
{
    uint32_t bit;

    if (em->inode_size != 128 && em->inode_size != 256) {
        return refuse("inode size");
    }
    if ((em->incompat & EXT2_INCOMPAT_64BIT) &&
        (em->desc_size < EXT2_GD_BYTES || em->desc_size > 1024 ||
         (em->desc_size & (em->desc_size - 1)) != 0)) {
        return refuse("descriptor size");
    }
    if (em->cluster_shift > 16) {
        return refuse("cluster size");
    }
    if (em->first_data != (em->block_size == 1024 ? 1u : 0u)) {
        return refuse("first data block");
    }
    if (em->blocks <= em->first_data || em->bpg == 0 || em->ipg == 0 || em->inodes == 0 ||
        em->bpg > (em->block_size * 8) << em->cluster_shift || em->ipg > em->block_size * 8 ||
        em->first_ino < EXT2_FIRST_INO || em->first_ino > em->inodes) {
        return refuse("counts");
    }
    if (em->blocks > (em->dev->sector_count * (uint64_t)em->dev->sector_size) >> em->block_shift) {
        return refuse("block count past the device");
    }
    if (em->blocks - em->first_data > (uint64_t)EXT2_GROUPS_MOST * em->bpg) {
        return refuse("more groups than this kernel keeps");
    }
    em->groups = ext2_group_of(em, em->blocks - 1, &bit) + 1;
    if ((uint64_t)em->groups * em->ipg != em->inodes) {
        return refuse("inodes other than the groups have");
    }
    if (em->reserved_gdt > em->block_size / 4 ||
        (uint64_t)em->first_data + 1 + ext2_gd_blocks(em) + em->reserved_gdt > em->blocks) {
        return refuse("descriptor table past the volume");
    }
    if (em->r_blocks > em->blocks) {
        em->r_blocks = em->blocks;
    }
    return 0;
}

/** Take the sizes, the counts, the features and the checksums' seed of the
 * superblock `sb` into `em`, each checked. 0, or -EINVAL, logged. */
static int geometry_take(struct ext2_mount *em, const uint8_t *sb)
{
    const char *wrong;

    if (ext2_le16(sb + 56) != EXT2_SUPER_MAGIC) {
        return refuse("magic");
    }
    if (ext2_le32(sb + 76) > 1) {
        return refuse("revision");
    }
    if (ext2_le32(sb + 24) > 2) {
        return refuse("block size");
    }
    numbers_take(em, sb);
    wrong = ext4_csum_take(em, sb);
    return wrong ? refuse(wrong) : numbers_judge(em);
}

/** Why a volume without a journal, or one whose journal the mount passes by, is
 * only read, or NULL. `ext4` says that it has a feature of ext4. */
static const char *plain_why(const struct ext2_mount *em, int logged, int ext4)
{
    if (logged) {
        return em->log.noload
                   ? "noload"
                   : "it has a journal, which ext2 does not write: mount it as ext3 or ext4";
    }
    return ext4 ? "ext4 without a journal is not written" : 0;
}

/**
 * Judge the features of the superblock `sb` for the type of the mount, asked
 * for with `flags`, and set whether it goes by the volume's journal
 * (`em->log.used`). As in Linux, ext3 is a volume with a journal, and a type is
 * refused a volume with features it lacks, but may read one with those that a
 * reader need not know, which are logged by name; and `noload` alone does not
 * hide that a journal waits for its replay (`jbd2_mount_choice`). A volume with
 * `uninit_bg` beside `metadata_csum` is only read, since the two ask for
 * different sums in the same bytes; e2fsck takes the older one off. `*why` is a
 * reason for which the volume is only read, or left as it is. 0, or -EINVAL,
 * logged.
 */
static int features_judge(struct ext2_mount *em, const uint8_t *sb, uint32_t flags,
                          const char **why)
{
    int plain = em->mnt->type == &vfs_ext2_type, third = em->mnt->type == &vfs_ext3_type;
    int logged = (em->compat & EXT2_COMPAT_HAS_JOURNAL) != 0;
    uint32_t incompat =
        em->incompat & ~(EXT2_INCOMPAT_FILETYPE | (plain ? 0u : EXT2_INCOMPAT_RECOVER) |
                         (plain || third ? 0u : (uint32_t)EXT4_INCOMPAT));
    uint32_t ro_compat = em->ro_compat & ~((uint32_t)EXTSUPER_RO_EXT2 |
                                           (logged && !plain ? EXT2_RO_ORPHAN_PRESENT : 0u) |
                                           (plain || third ? 0u : (uint32_t)EXT4_RO_COMPAT));
    int ext4 = (em->incompat & EXT4_INCOMPAT) || (em->ro_compat & EXT4_RO_COMPAT);
    char names[EXTSUPER_FEATURES_MAX];

    if (em->csum.on) {
        ro_compat |= em->ro_compat & EXT2_RO_UNINIT_BG;
    }
    if (incompat != 0) {
        return refuse_features(em, sb, incompat, 0);
    }
    if (ro_compat != 0 && (plain || third) && !(flags & VFS_MS_RDONLY)) {
        return refuse_features(em, sb, 0, ro_compat);
    }
    if (!logged && third) {
        return refuse("ext3 without a journal");
    }
    if (!logged && (em->incompat & EXT2_INCOMPAT_RECOVER)) {
        return refuse("a journal to replay and no journal");
    }
    if (em->log.noload && jbd2_mount_choice((em->incompat & EXT2_INCOMPAT_RECOVER) != 0,
                                            (flags & VFS_MS_RDONLY) != 0, 0, 1) < 0) {
        return refuse("noload without ro, and a journal to replay");
    }
    em->log.used = logged && !plain && !em->log.noload;
    if (ro_compat != 0) {
        features_name(sb, 0, ro_compat, names);
        klog(KLOG_WARN, "ext2", "features that are read and not written: %s", names);
        *why = "a feature that is read and not written";
    } else {
        *why = em->log.used ? 0 : plain_why(em, logged, ext4);
    }
    return 0;
}

/** Take the extra bytes of a new inode from the superblock `sb`: a new large
 * inode covers every extra field, or more where the superblock wants more; with
 * `extra_isize` every inode has at least the superblock's minimum. One that
 * does not fit is a reason, in `*why`, to only read the volume. */
static void extra_take(struct ext2_mount *em, const uint8_t *sb, const char **why)
{
    uint32_t room = em->inode_size - EXT2_GOOD_OLD, min = 0, want = 0;

    if (room == 0) {
        return;
    }
    if (em->ro_compat & EXT2_RO_EXTRA_ISIZE) {
        min = ext2_le16(sb + 348);
        want = ext2_le16(sb + 350);
    }
    em->new_extra = EXT2_EXTRA_NEW;
    if (want > em->new_extra && !(want & 3u) && want <= room) {
        em->new_extra = want;
    }
    if ((min & 3u) || min > room) {
        *why = "the minimum extra inode size does not fit the inode";
    } else if (min > em->new_extra) {
        em->new_extra = min;
    }
}

/**
 * Judge the descriptor of group `g`, read into memory. Its two bitmaps and its
 * inode table must lie inside the volume, and without `flex_bg` in that group;
 * that nothing else of the volume's own lies there is found once the map of all
 * is made (`ext2_zones_settle`). Its counts are against the group's own size,
 * since the last group is often short. 0, or -EINVAL, logged.
 */
static int group_judge(const struct ext2_mount *em, uint32_t g)
{
    const uint8_t *gd = ext2_gd(em, g);
    ext2_blk_t bb = ext2_gd_place(em, g, EXT2_BLOCK_BITMAP);
    ext2_blk_t ib = ext2_gd_place(em, g, EXT2_INODE_BITMAP);
    ext2_blk_t it = ext2_gd_place(em, g, EXT2_INODE_TABLE);
    ext2_blk_t lo = em->first_data + 1, hi = em->blocks;
    uint32_t tables = ext2_inode_table_blocks(em);

    if (!(em->incompat & EXT2_INCOMPAT_FLEX_BG)) {
        lo = ext2_group_first(em, g);
        hi = lo + ext2_group_blocks(em, g);
    }
    if (bb < lo || bb >= hi || ib < lo || ib >= hi || it < lo || it >= hi || tables > hi - it) {
        klog(KLOG_WARN, "ext2",
             "refused: group %d: bitmaps at %llu and %llu, table at %llu, "
             "in blocks %llu to %llu",
             (int)g, (uint64_t)bb, (uint64_t)ib, (uint64_t)it, (uint64_t)lo, (uint64_t)hi);
        return -EINVAL;
    }
    if (ext2_gd_count(gd, EXT2_GD_FREE_BLOCKS) > ext2_group_blocks(em, g) ||
        ext2_gd_count(gd, EXT2_GD_FREE_INODES) > em->ipg ||
        (ext4_groups_summed(&em->csum) && ext2_gd_count(gd, EXT2_GD_UNUSED) > em->ipg)) {
        return refuse("group free count");
    }
    return 0;
}

/**
 * Take the descriptor `raw` of group `g`, as the disk has it, into memory and
 * judge it. One with a bad checksum, or one that says that nobody has written a
 * bitmap of the first group, which always has files, is a reason, in `*why`, to
 * only read the volume, as Linux refuses such a volume for writing. 0, or
 * -EINVAL, logged.
 */
static int group_take(struct ext2_mount *em, uint32_t g, const uint8_t *raw, const char **why)
{
    k_memcpy(ext2_gd(em, g), raw, ext2_gd_bytes(em));
    if (!ext4_desc_sound(em, g, raw)) {
        klog(KLOG_WARN, "ext2", "group %d: its descriptor has a bad checksum", (int)g);
        damage_note(em, why, "a group descriptor is damaged: run e2fsck");
    } else if (g == 0 && ext4_groups_summed(&em->csum) &&
               (ext2_le16(raw + EXT2_GD_FLAGS) & (EXT2_GD_INODE_UNINIT | EXT2_GD_BLOCK_UNINIT))) {
        klog(KLOG_WARN, "ext2", "group 0: its bitmaps are marked as never written");
        damage_note(em, why, "a group descriptor is damaged: run e2fsck");
    }
    em->free_blocks += ext2_gd_count(ext2_gd(em, g), EXT2_GD_FREE_BLOCKS);
    em->free_inodes += ext2_gd_count(ext2_gd(em, g), EXT2_GD_FREE_INODES);
    return group_judge(em, g);
}

/**
 * Make the map of the volume's own blocks from the descriptors: each copy of
 * the superblock with the descriptors behind it and the blocks kept for more of
 * them, and each group's bitmaps and inode table; and count what `statfs`
 * leaves out, as Linux's ext2 and ext4 each do. The blocks of the journal and
 * of the orphan file come later (`zones_inodes`), since their inodes are read
 * by this map. What lies together on the volume, a group's tables or with
 * `flex_bg` those of one kind, is added in that order, so that it is one run.
 * 0, -EINVAL, logged, or -ENOMEM.
 */
static int zones_make(struct ext2_mount *em)
{
    static const int kinds[3] = {EXT2_BLOCK_BITMAP, EXT2_INODE_BITMAP, EXT2_INODE_TABLE};
    uint32_t base = 1 + ext2_gd_blocks(em), tables = ext2_inode_table_blocks(em), g, k, i;
    int flex = (em->incompat & EXT2_INCOMPAT_FLEX_BG) != 0, rc = 0;

    jbd2_table_free(&em->zones);
    em->overhead = em->first_data + (uint64_t)em->groups * (2 + tables);
    for (g = 0; g < em->groups && rc == 0; g++) {
        if (!ext2_has_super(em, g)) {
            continue;
        }
        em->overhead += base + (em->mnt->type == &vfs_ext2_type ? 0 : em->reserved_gdt);
        rc = ext2_zone_add(em, &em->zones, ext2_group_first(em, g), base, EXT2_ZONE_TABLE);
        if (rc == 0 && em->reserved_gdt != 0) {
            rc = ext2_zone_add(em, &em->zones, ext2_group_first(em, g) + base, em->reserved_gdt,
                               EXT2_RESIZE_INO);
        }
    }
    for (i = 0; i < 3 * em->groups && rc == 0; i++) {
        g = flex ? i % em->groups : i / 3;
        k = flex ? i / em->groups : i % 3;
        rc = ext2_zone_add(em, &em->zones, ext2_gd_place(em, g, kinds[k]), k == 2 ? tables : 1,
                           EXT2_ZONE_TABLE);
    }
    if (rc == 0) {
        rc = ext2_zones_settle(&em->zones);
    }
    if (rc == -EFBIG) {
        return refuse("its tables lie in too many places");
    }
    return rc == -EUCLEAN ? refuse("two tables in one block") : rc;
}

/**
 * Read the group descriptors into memory, a block of them at a time, judge each
 * and sum their free counts, and make the map of the volume's own blocks. All
 * are read at the mount, since that map has the tables of all. 0, with a reason
 * to only read the volume in `*why` or as it was, or -errno.
 */
static int groups_read(struct ext2_mount *em, const char **why)
{
    uint32_t per = em->block_size / em->desc_size, g;
    uint8_t *raw = ext2_mount_zalloc(em, em->block_size);
    int rc = raw ? ext2_gds_make(em) : -ENOMEM;

    em->free_blocks = em->free_inodes = 0;
    for (g = 0; rc == 0 && g < em->groups; g++) {
        if (g % per == 0) {
            rc = ext2_read_bytes(em, READ_QUIET, 0, ext2_gd_at(em, g), raw, em->block_size);
        }
        if (rc == 0) {
            rc = group_take(em, g, raw + g % per * em->desc_size, why);
        }
    }
    kfree(raw);
    return rc != 0 ? rc : zones_make(em);
}

/** Find the blocks of inode `ino`, the journal's or the orphan file's, into the
 * empty map `own`, and their number into `*blocks`. They are kept from the
 * volume's own map meanwhile, which each step asks. 0; -EUCLEAN for an inode
 * that is no such file, with a hole, a block twice or one of the volume's own;
 * or -errno. */
static int zone_inode(struct ext2_mount *em, uint32_t ino, struct jbd2_table *own, uint32_t *blocks)
{
    struct ext2_node *n;
    struct ext2_run run;
    uint32_t at = 0, count = 0;
    int rc;

    do {
        n = ext2_node_make(em);
    } while (!n && ext2_mount_again(em, -ENOMEM));
    if (!n) {
        return -ENOMEM;
    }
    ext2_node_lock(n);
    rc = ino == EXT2_ROOT_INO || ino == EXT2_RESIZE_INO ? -EUCLEAN
                                                        : ext2_inode_check_load(em, ino, n);
    if (rc == 0 && ((n->mode & S_IFMT_) != S_IFREG_ || n->size > ext2_size_limit(em, n))) {
        rc = -EUCLEAN;
    }
    if (rc == 0) {
        count = (uint32_t)((n->size + em->block_size - 1) >> em->block_shift);
    }
    while (rc == 0 && at < count) {
        rc = ext2_map_find(em, n, at, count - at, &run);
        if (rc == 0 && (run.state & (EXT2_RUN_HOLE | EXT2_RUN_UNWRITTEN))) {
            rc = -EUCLEAN;
        }
        if (rc == 0 && !ext2_data_run_ok(em, run.phys, run.count)) {
            rc = -EUCLEAN;
        }
        if (rc == 0) {
            rc = ext2_zone_add(em, own, run.phys, run.count, ino);
            at += run.count;
        }
    }
    if (rc == 0) {
        rc = ext2_zones_settle(own);
    }
    ext2_node_unlock(n);
    kfree(n);
    *blocks = at;
    return rc;
}

/** Add the blocks of inode `ino`, the journal's or the orphan file's, to the
 * map of the volume's own, and their number to `*blocks`. 0, or the errors of
 * `zone_inode`, with the map as it was. */
static int zone_join(struct ext2_mount *em, uint32_t ino, uint32_t *blocks)
{
    uint32_t was = em->zones.count, i;
    struct jbd2_table own;
    int rc;

    k_memset(&own, 0, sizeof(own));
    rc = zone_inode(em, ino, &own, blocks);
    for (i = 0; rc == 0 && i < own.count; i++) {
        const struct jbd2_run *run = jbd2_table_at(&own, i);

        rc = ext2_zone_add(em, &em->zones, run->phys, run->count, ino);
    }
    jbd2_table_free(&own);
    if (rc != 0) {
        em->zones.count = was;
        return rc;
    }
    return ext2_zones_settle(&em->zones);
}

/**
 * Add the blocks of the journal and of the orphan file to the map, once the
 * journal is replayed and before any other inode is read. With one of them
 * damaged, or with a block of the other, the volume is only read, by the reason
 * in `*why`, where nothing leads a write to its blocks. 0 or -ENOMEM.
 */
static int zones_inodes(struct ext2_mount *em, const char **why)
{
    uint32_t inos[2], blocks, i;
    const char *reason;
    int rc = 0;

    inos[0] = em->journal_ino;
    inos[1] = em->orphan_ino;
    for (i = 0; i < 2 && rc == 0; i++) {
        if (inos[i] == 0) {
            continue;
        }
        rc = zone_join(em, inos[i], &blocks);
        if (rc == 0 && i == 0 && em->mnt->type != &vfs_ext2_type) {
            em->overhead += blocks;
        }
        if (rc != 0 && rc != -ENOMEM) {
            klog(KLOG_WARN, "ext2", "inode %d: the blocks of the %s cannot be found (%d)",
                 (int)inos[i], i == 0 ? "journal" : "orphan file", rc);
            reason =
                i == 0 ? "its journal cannot be used" : "its orphan file is damaged: run e2fsck";
            if (says_damage(rc)) {
                damage_note(em, why, reason);
            }
            *why = reason;
            rc = 0;
        }
    }
    return rc;
}

/**
 * Have the cache keep a volume without a journal in the volume's own blocks, as
 * Linux's ext2 does with every volume (`sb_set_blocksize`): a buffer then has
 * one block, and the order the cache keeps between buffers is one between
 * blocks. A volume with a journal, which orders its writes itself, has the
 * buffers of 4 KiB it was read in. 0, or -errno, logged.
 */
static int cache_fit(struct ext2_mount *em)
{
    int rc;

    if (em->log.used || em->block_size == em->cache_bytes) {
        return 0;
    }
    rc = bcache_set_block(em->dev, em->block_size);
    if (rc != 0) {
        klog(KLOG_WARN, "ext2", "refused: the cache of the device is in use (%d)", rc);
        return rc;
    }
    em->cache_bytes = em->block_size;
    em->cache_shift = em->block_shift;
    return 0;
}

/** Have the cache keep the volume of `em` in the blocks it had (`cache_fit`),
 * after its buffers were dropped, which ends that, and the volume could not be
 * read again: the mount goes on reading by the keys of its own size. Nobody
 * holds a buffer of it and none is dirty, so this does not fail. */
static void cache_restore(struct ext2_mount *em)
{
    int rc = bcache_set_block(em->dev, em->cache_bytes);

    if (rc != 0) {
        klog(KLOG_CRIT, "ext2", "remount: the cache's blocks are not %d bytes again (%d)",
             (int)em->cache_bytes, rc);
        ext2_mark_error(em);
    }
}

/**
 * Read the superblock and the group descriptors into `em`, for a mount asked
 * for with `flags`, each field checked before anything uses it. It may be asked
 * again, after a replay. 0, with a reason for which the volume is only read in
 * `*why`, or NULL; or -errno, and -EINVAL for what is damaged or not supported,
 * logged.
 */
static int volume_read(struct ext2_mount *em, uint32_t flags, const char **why)
{
    uint8_t sb[1024];
    int rc;

    em->cache_bytes = BCACHE_BLOCK_BYTES;
    em->cache_shift = 9 + BCACHE_BLOCK_PLACES; /* sectors of 512 bytes */
    rc = ext2_read_bytes(em, READ_QUIET, 0, 1024, sb, sizeof(sb));
    *why = 0;
    if (rc == 0) {
        rc = geometry_take(em, sb);
    }
    if (rc == 0) {
        state_take(em, sb);
        rc = features_judge(em, sb, flags, why);
    }
    if (rc == 0) {
        rc = cache_fit(em);
    }
    if (rc == 0) {
        extra_take(em, sb, why);
        rc = groups_read(em, why);
    }
    return rc;
}

/** Whether `a` and `b`, two readings of one volume, have the same sizes, the
 * same tables and the same blocks for them. */
static int volume_same(const struct ext2_mount *a, const struct ext2_mount *b)
{
    uint32_t g, i;

    if (a->blocks != b->blocks || a->inodes != b->inodes || a->block_size != b->block_size ||
        a->bpg != b->bpg || a->ipg != b->ipg || a->inode_size != b->inode_size ||
        a->first_ino != b->first_ino || a->first_data != b->first_data ||
        a->desc_size != b->desc_size || a->journal_ino != b->journal_ino ||
        a->orphan_ino != b->orphan_ino || a->log.used != b->log.used) {
        return 0;
    }
    for (g = 0; g < a->groups; g++) {
        for (i = EXT2_BLOCK_BITMAP; i <= EXT2_INODE_TABLE; i += 4) {
            if (ext2_gd_place(a, g, (int)i) != ext2_gd_place(b, g, (int)i)) {
                return 0;
            }
        }
    }
    return jbd2_table_same(&a->zones, &b->zones);
}

/** Free `em`, a record that only reads a volume (`volume_again`). */
static void reading_free(struct ext2_mount *em)
{
    ext2_gds_free(em);
    jbd2_table_free(&em->zones);
    kfree(em);
}

/** Set the largest size a file of the volume `em` may have, by the features it
 * has, for the VFS (`mnt->max_bytes`). */
static void most_bytes_set(struct ext2_mount *em)
{
    em->mnt->max_bytes =
        em->incompat & EXT4_INCOMPAT_EXTENTS ? ext4_extent_limit(em) : em->file_limit;
}

/** Take over what `now`, a later reading of the volume of `em`, may have that
 * `em` has not (`volume_again`): the counts and the superblock's fields in one
 * step under `em->count_lock`, since `statfs` reads them, and each descriptor
 * under its group's lock with the group's state, which has no bitmap checked or
 * damaged, so that each is judged by what the disk has now. An error that the
 * mount met while it only read is not on the disk and stays in the state,
 * unless e2fsck has checked the volume since; one that was there is e2fsck's to
 * clear. No writer is in. */
static void volume_take(struct ext2_mount *em, const struct ext2_mount *now)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock), g;
    uint32_t met = em->state & ~em->state_stored & EXT2_ERROR_FS;

    em->state = now->state | (now->last_check == em->last_check ? met : 0);
    em->state_stored = now->state;
    em->last_check = now->last_check;
    em->compat = now->compat;
    em->incompat = now->incompat;
    em->ro_compat = now->ro_compat;
    em->free_blocks = now->free_blocks;
    em->free_inodes = now->free_inodes;
    em->r_blocks = now->r_blocks;
    em->overhead = now->overhead;
    em->new_extra = now->new_extra;
    em->file_limit = now->file_limit;
    em->hash = now->hash;
    em->csum = now->csum;
    spin_unlock_irqrestore(&em->count_lock, flags);
    for (g = 0; g < em->groups; g++) {
        ext2_group_lock(em, g);
        k_memcpy(ext2_gd(em, g), ext2_gd(now, g), ext2_gd_bytes(em));
        *ext2_gd_state(em, g) = *ext2_gd_state(now, g);
        ext2_group_unlock(em, g);
    }
    most_bytes_set(em);
}

/**
 * Read again what the volume has of its state, its features and its free
 * counts, for a mount that has only read it and is to write: somebody may have
 * run `e2fsck` meanwhile on the file under its loop device, the one way to a
 * mounted volume, and what the mount wrote from memory would undo the repair.
 * The cache drops what it has of the volume first, and the pages of its files
 * and its names are forgotten, since each may be older than the disk; what the
 * inodes in memory keep of blocks expires with the epoch. An inode in use that
 * is another on the disk by now refuses the remount (`ext2_nodes_same`), where
 * Linux writes the old one back. The volume is read into a record of its own,
 * and what may differ copied from it (`volume_take`), since readers use the one
 * there is, whose tables stand where they stood. The gate is closed
 * (`ext2_em_close`), and the mount has nothing left to write. 0; 1, with a
 * reason to go on reading only in `*why`; -EUCLEAN, logged, for another volume
 * than the one that was mounted, or one with a journal to replay, which cannot
 * be done under the nodes in memory; or -errno. But for 0 the mount is as it
 * was.
 */
static int volume_again(struct ext2_mount *em, const char **why)
{
    struct ext2_mount *now = ext2_mount_zalloc(em, sizeof(*now));
    int rc;

    if (!now) {
        return -ENOMEM;
    }
#ifdef RACH2_LOCKDEP
    now->lockdep_depth = em->lockdep_depth;
#endif
    ext2_em_locks_init(now);
    now->dev = em->dev;
    now->mnt = em->mnt;
    now->errors = em->errors;
    (void)arch_atomic_xchg(&em->dir_check_epoch, em->dir_check_epoch + 1u);
    rc = bcache_sync(em->dev);
    if (rc == 0) {
        (void)bcache_drop(em->dev);
        filecache_forget_mount(em->mnt);
        vfs_seq_begin();
        dcache_forget_mount(em->mnt);
        vfs_seq_end();
        rc = volume_read(now, 0, why);
        if (now->cache_bytes != em->cache_bytes) {
            cache_restore(em);
        }
    }
    if (rc == 0) {
        rc = zones_inodes(now, why);
    }
    if (rc == 0 && (!volume_same(em, now) || (now->incompat & EXT2_INCOMPAT_RECOVER))) {
        klog(KLOG_WARN, "ext2", "remount: the volume changed since it was mounted");
        rc = -EUCLEAN;
    }
    if (rc == 0 && *why) {
        rc = 1;
    }
    if (rc == 0) {
        rc = ext2_nodes_same(em);
    }
    if (rc == 0) {
        volume_take(em, now);
    }
    (void)arch_atomic_xchg(&em->dir_check_epoch, em->dir_check_epoch + 1u);
    reading_free(now);
    return rc;
}

/**
 * Do about the journal of the volume just read into `em` what Linux does at a
 * mount asked for with `flags` (`jbd2_mount_choice`): a journal that is not
 * empty is replayed, for a read-only mount too, and the volume then read again
 * from the disk alone, since what the cache has of it is older, and refused
 * when the replay moved the journal (`ext2_log_again`). The superblock keeps
 * the errors it had before the replay (`ext2_log_load`). The damage that the
 * reading before the replay met does not stay in the state, since a cut in the
 * writes that the replay makes again leaves such. A journal that cannot
 * be used is a reason to only read the volume, in `*why`, unless it holds
 * changes that the volume lacks. 0; -EROFS, logged, for one to replay on a
 * device that takes no write; or -errno.
 */
static int journal_mount(struct ext2_mount *em, uint32_t flags, const char **why)
{
    int how = jbd2_mount_choice((em->incompat & EXT2_INCOMPAT_RECOVER) != 0,
                                (flags & VFS_MS_RDONLY) || *why,
                                (em->dev->flags & BLOCK_READ_ONLY) != 0, 0);
    int rc, given;

    if (how == -EROFS) {
        klog(KLOG_WARN, "ext2",
             "refused: a journal to replay on a device that takes no write: try ro,noload");
    }
    if (how <= 0) {
        return how;
    }
    rc = ext2_log_load(em, how);
    if (how != JBD2_REPLAY) {
        if (says_damage(rc)) {
            damage_note(em, why, "its journal cannot be used");
        }
        *why = rc != 0 ? "its journal cannot be used" : *why;
        return rc == -ENOMEM ? rc : 0;
    }
    if (rc != 0) {
        return rc;
    }
    given = bcache_drop(em->dev);
    if (given != 0) {
        klog(KLOG_WARN, "ext2", "journal: %d blocks another wrote during the replay are lost",
             given);
    }
    rc = volume_read(em, flags, why);
    return rc == 0 && em->log.used ? ext2_log_again(em) : rc;
}

/** Log a volume whose superblock asks for another order of its files' data than
 * the one there is: Linux takes the default mode of tune2fs(8) from it. */
static void data_mode_note(struct ext2_mount *em)
{
    struct ext2_meta m;
    uint8_t *sb;
    uint32_t mode;

    if (ext2_super_get(em, META_READ, &m, &sb) != 0) {
        return;
    }
    mode = ext2_le32(sb + 256) & 0x60u; /* s_default_mount_opts, EXT4_DEFM_JMODE */
    (void)ext2_meta_put(&m, 0);
    if (mode == 0x20u || mode == 0x60u) {
        klog(KLOG_INFO, "ext2", "the superblock asks for data=%s: mounted data=ordered",
             mode == 0x20u ? "journal" : "writeback");
    }
}

/** Judge the orphan file of a volume with a journal that is mounted to be read
 * and has no reason yet to be only read: it is refused for a damaged one, as a
 * mount to write is and as Linux's is (`ext4_init_orphan_info`). `noload` does
 * not come here, and is the way to read such a volume. 0, or the errors of
 * `ext2_orphan_open`. */
static int orphans_judge(struct ext2_mount *em)
{
    int rc = ext2_orphan_open(em);

    ext2_orphan_close(em);
    if (rc == -EIO) {
        klog(KLOG_WARN, "ext2",
             "refused: its orphan file is damaged: run e2fsck, or read it with ro,noload");
    }
    return rc;
}

/**
 * Bring a volume with a journal, which `ext2_log_load` has made empty where
 * that was due, to the mode it is mounted in: with `writable` the journal
 * opened, the orphans ended and the marks set (`ext2_log_begin`), and else,
 * after a replay, the marks cleared, and the orphan file judged where `*why` is
 * NULL (`orphans_judge`). The volume is not checked, since a replay leaves it
 * whole. One with an error is written all the same, as in Linux, and one whose
 * valid bit is clear, which a journal never needs, is left to `e2fsck`. No
 * writer is in. 0 for a mount that may write now; 1 for one that only reads,
 * with a reason in `*why` when it was to write; or -errno.
 */
static int mode_logged(struct ext2_mount *em, int writable, const char **why)
{
    int rc = 1, left;

    data_mode_note(em);
    if ((em->state & EXT2_ERROR_FS) || em->log.error != 0) {
        klog(KLOG_WARN, "ext2", "the volume has errors: run e2fsck");
    }
    if (writable && !(em->state & EXT2_VALID_FS)) {
        *why = "it was not unmounted before it had its journal: run e2fsck";
    } else if (writable) {
        em->opening = 1;
        rc = ext2_log_begin(em, why);
        em->opening = 0;
    }
    if (rc > 0 && (em->incompat & EXT2_INCOMPAT_RECOVER)) {
        left = ext2_log_leave(em);
        rc = left != 0 ? left : rc;
    }
    if (rc > 0 && !*why) {
        left = orphans_judge(em);
        rc = left != 0 ? left : rc;
    }
    return rc;
}

/** `mode_logged` for a volume without a journal: with `writable` one not
 * cleanly unmounted is checked, and unless that stops (`ext2_check_volume`) the
 * batch set up. The same answers. */
static int mode_plain(struct ext2_mount *em, int writable)
{
    int rc = writable ? 0 : 1;

    if (writable && (!(em->state & EXT2_VALID_FS) || (em->state & EXT2_ERROR_FS))) {
        rc = ext2_check_volume(em);
    }
    if (rc == 0) {
        em->opening = 1;
        rc = ext2_writeback_init(em);
        em->opening = 0;
        em->valid_cleared = rc == 0;
    }
    return rc;
}

/** Put on the medium the error that the reading of a volume with a journal met,
 * for a mount that was to write and only reads because of it (`damage_note`),
 * and for one that is refused, as Linux's `ext4_handle_error` does on every
 * device that takes a write. init and bootctl send a volume to e2fsck by this
 * bit, and `e2fsck -p` passes over one that says it is clean. When the store
 * fails, the mount goes on as it would. */
static void error_keep(struct ext2_mount *em)
{
    int rc = 0;

    if ((em->state & ~em->state_stored & EXT2_ERROR_FS) && !(em->dev->flags & BLOCK_READ_ONLY)) {
        em->opening = 1;
        rc = ext2_sb_store(em);
        em->opening = 0;
    }
    if (rc != 0) {
        klog(KLOG_WARN, "ext2", "superblock cannot be stored: the error stays in memory");
    }
}

/**
 * Set the mode of the mount `mnt` of `em`, asked for with `flags`, once the
 * volume is read: read-only when `flags` or the volume ask it, the latter by
 * the reason `why`, which is logged, or when its opening finds a reason, and
 * writable otherwise. A mount the driver makes read-only has VFS_MS_RDONLY
 * set in `mnt->flags`. That one, and one refused here, leave the damage that
 * made it so on the medium (`error_keep`). 0 or -errno.
 */
static int mount_mode(struct ext2_mount *em, struct vfs_mount *mnt, uint32_t flags, const char *why)
{
    int writable = !why && !(flags & VFS_MS_RDONLY);
    int rc;

    em->readonly_why = why;
    rc = em->log.used ? mode_logged(em, writable, &why) : mode_plain(em, writable);
    if (rc < 0) {
        if (em->log.used) {
            error_keep(em);
        }
        return rc;
    }
    em->mode = rc == 0 ? EXT2_MODE_RW : EXT2_MODE_RO;
    if (why) {
        klog(KLOG_WARN, "ext2", "mounted read-only: %s", why);
    }
    if (rc != 0) {
        mnt->flags |= VFS_MS_RDONLY;
        if (em->log.used && !(flags & VFS_MS_RDONLY)) {
            error_keep(em);
        }
    }
    return 0;
}

/**
 * The constructor's work on the record `em`, which `ext2_mount` frees, with all
 * it has, when this fails: the volume read and checked (`volume_read`), its
 * journal replayed where that is due (`journal_mount`), the root inode loaded,
 * and the mode set, for a writable mount with the check of a volume not cleanly
 * unmounted or the opening of its journal (`mount_mode`). Returns 0 with
 * `mnt->priv` and `mnt->root` set and the record `ext2: mounted: ...`, or the
 * errors `vfs_ext2_type` lists in ext2.h.
 */
static int ext2_mount_on(struct ext2_mount *em, struct vfs_mount *mnt, block_device_t *dev,
                         uint32_t flags)
{
    const char *why;
    struct ext2_node *root;
    int rc;

    em->dev = dev;
    em->mnt = mnt;
    em->next_generation = ext2_now_seconds() << 8;
    if (dev->flags & BLOCK_READ_ONLY) {
        flags |= VFS_MS_RDONLY;
    }
    rc = volume_read(em, flags, &why);
    if (rc == 0 && em->log.used) {
        rc = journal_mount(em, flags, &why);
    }
    if (rc == 0) {
        rc = zones_inodes(em, &why);
    }
    if (rc != 0) {
        return rc;
    }
    most_bytes_set(em);
    em->alloc_hint = em->first_data;
    do {
        root = ext2_node_for(em, EXT2_ROOT_INO, &rc);
    } while (!root && ext2_mount_again(em, rc));
    if (!root) {
        return rc == -ESTALE ? refuse("the root inode is freed") : rc;
    }
    if ((root->mode & S_IFMT_) != S_IFDIR_) {
        ext2_node_drop(em, root); /* not ext2_put: the mount is not on `mnt` yet */
        return refuse("root inode");
    }
    mnt->priv = em; /* the last put of an orphan asks for it */
    rc = mount_mode(em, mnt, flags, why);
    if (rc != 0) {
        mnt->priv = 0;
        ext2_node_drop(em, root);
        return rc;
    }
    mnt->root = root;
    mnt->sb_renames = em->log.used ? VFS_RENAMES_WHOLE : VFS_RENAMES_PLAIN;
    klog(KLOG_INFO, "ext2", "mounted: %llu blocks of %d, %d inodes, %d groups%s",
         (uint64_t)em->blocks, (int)em->block_size, (int)em->inodes, (int)em->groups,
         em->mode != EXT2_MODE_RW ? ", read-only" : "");
    return 0;
}

/** Emit the active error policy, and `norecovery`, as Linux names `noload`. */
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
    if (em->log.noload) {
        emit(out, "norecovery", 0, VFS_OPT_WORD);
    }
}

/** The constructor of `vfs_ext2_type`, `vfs_ext3_type` and `vfs_ext4_type`,
 * whose contract is in ext2.h: the record from the heap, with what `options`
 * say (`options_read`), given to `ext2_mount_on` and freed with all it has when
 * that fails. The orders the cache keeps between the blocks of a volume are for
 * one without a journal, whose commits are whole or absent. */
int ext2_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags, const char *options)
{
    struct ext2_mount *em = kzalloc(sizeof(*em));
    struct ext2_asked asked;
    int rc;

    if (!em) {
        return -ENOMEM;
    }
#ifdef RACH2_LOCKDEP
    em->lockdep_depth = block_depth(dev);
#endif
    ext2_em_locks_init(em);
    em->dev = dev;
    em->mnt = mnt;
    rc = options_read(options, &asked);
    if (rc == 0) {
        em->errors = asked.errors;
        em->log.noload = asked.noload;
        rc = ext2_mount_on(em, mnt, dev, flags);
    }
    if (rc != 0) {
        record_free(em);
    } else {
        mnt->show_options = ext2_options;
        mnt->sb_posixacl = 1; /* as Linux without `noacl` */
        /* A rename's or a removal's write of its directory waits for the
         * disk with the directories locked; no other walk waits for it. */
        mnt->names_after_call = 1;
        if (!em->log.used) {
            bcache_sync_last(dev, block_in_table, table_names, em);
            bcache_sync_owners(dev, table_owners);
            bcache_sync_slots(dev, em->inode_size);
        }
        ext2_refused_begin(em);
    }
    return rc;
}
