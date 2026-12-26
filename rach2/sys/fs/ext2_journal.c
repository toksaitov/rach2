/*
 * ext2_journal.c: the journal of a mounted volume: where it lies, its replay at
 * a mount, the marks in the superblock that ask the next mount for one, its
 * opening and its end.
 */

#include "ext2_internal.h"

/* The superblock's number of the journal's inode, 0 for a journal on a device
 * of its own. */
#define SB_JOURNAL_INO 224

/* ---- who holds the journal open ---- */

/** The wait condition of `ext2_journal_hold`: the journal of the mount `arg` is
 * not being closed, read as one word. */
static int log_settled(void *arg)
{
    return !((const volatile struct ext2_mount *)arg)->log.ending;
}

/** The wait condition of `log_take`: nobody holds the journal of the mount
 * `arg`, read as one word. */
static int log_unheld(void *arg)
{
    return ((const volatile struct ext2_mount *)arg)->log.users == 0;
}

struct jbd2 *ext2_journal_try(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->admit_lock);
    struct jbd2 *j = em->log.ending ? 0 : em->journal;

    if (j) {
        em->log.users++;
    }
    spin_unlock_irqrestore(&em->admit_lock, flags);
    return j;
}

struct jbd2 *ext2_journal_hold(struct ext2_mount *em)
{
    struct jbd2 *j;

    do {
        while (!log_settled(em)) {
            wq_wait_event_nointr(&em->node_wq, log_settled, em);
        }
        j = ext2_journal_try(em);
    } while (!j && !log_settled(em));
    return j;
}

void ext2_journal_let(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->admit_lock);
    int last = --em->log.users == 0 && em->log.ending;

    spin_unlock_irqrestore(&em->admit_lock, flags);
    if (last) {
        wq_wake_all(&em->node_wq);
    }
}

/** Take the journal from the mount to close it, once nobody holds it, or NULL
 * when none is open. Who asks for it from now on waits for `log_ended`. */
static struct jbd2 *log_take(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->admit_lock);
    struct jbd2 *j;

    em->log.ending = 1;
    spin_unlock_irqrestore(&em->admit_lock, flags);
    while (!log_unheld(em)) {
        wq_wait_event_nointr(&em->node_wq, log_unheld, em);
    }
    flags = spin_lock_irqsave(&em->admit_lock);
    j = em->journal;
    em->journal = 0;
    spin_unlock_irqrestore(&em->admit_lock, flags);
    return j;
}

/** The journal `log_take` took is closed, and the superblock says so. */
static void log_ended(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->admit_lock);

    em->log.ending = 0;
    spin_unlock_irqrestore(&em->admit_lock, flags);
    wq_wake_all(&em->node_wq);
}

/* ---- where it lies, and its replay ---- */

/* The inode that holds the journal, for the calls of `struct jbd2_inode`. */
struct log_file {
    struct ext2_mount *em;
    const struct ext2_node *n;
};

/** The `map` of `struct jbd2_inode`: the run of the file `arg` at `block`. */
static int log_map(void *arg, uint32_t block, uint64_t *phys, uint32_t *count)
{
    const struct log_file *file = arg;
    struct ext2_run run;
    int rc = ext2_map_find(file->em, file->n, block, *count, &run);

    if (rc != 0) {
        return rc;
    }
    *phys = run.phys;
    *count = run.count;
    return run.state & EXT2_RUN_HOLE        ? JBD2_MAP_HOLE
           : run.state & EXT2_RUN_UNWRITTEN ? JBD2_MAP_UNWRITTEN
                                            : 0;
}

/** The `owned` of `struct jbd2_inode`: whether a table of the volume lies in
 * the `count` blocks from `phys` on. */
static int log_owned(void *arg, uint64_t phys, uint32_t count)
{
    const struct log_file *file = arg;

    return !ext2_run_ok(file->em, file->n->ino, phys, count);
}

/** The `read` of `struct jbd2_volume`, past the cache. */
static int past_read(void *arg, uint64_t blk, uint32_t count, uint8_t *to)
{
    const struct ext2_mount *em = arg;
    uint32_t shift = em->block_shift - 9;

    return block_request(em->dev, 0, blk << shift, count << shift, to);
}

/** The `write` of `struct jbd2_volume`, past the cache. The block layer copies
 * from the buffer alone, whose type has no const. */
static int past_write(void *arg, uint64_t blk, const uint8_t *from)
{
    const struct ext2_mount *em = arg;
    uint32_t shift = em->block_shift - 9;

    return block_request_flags(em->dev, 1, blk << shift, 1u << shift, (void *)(uintptr_t)from,
                               BLOCK_REQ_NOFLUSH);
}

/** The `flush` of `struct jbd2_volume`. */
static int past_flush(void *arg)
{
    return block_flush(((const struct ext2_mount *)arg)->dev);
}

/** Note what the superblock of `em` says of errors, for `errors_put`. 0 or
 * -errno. */
static int errors_note(struct ext2_mount *em)
{
    struct ext2_meta m;
    uint8_t *sb;
    int rc = ext2_super_get(em, META_READ, &m, &sb);

    if (rc == 0) {
        em->log.error_bit = ext2_le16(sb + 58) & EXT2_ERROR_FS;
        k_memcpy(em->log.errors, sb + EXT2_SB_ERRORS, EXT2_SB_ERRORS_BYTES);
        k_memcpy(em->log.errors + EXT2_SB_ERRORS_BYTES, sb + EXT2_SB_ERRORS_MORE, 4);
        (void)ext2_meta_put(&m, 0);
    }
    return rc;
}

/**
 * Put what `errors_note` noted into the superblock `sb`, an image from the log
 * on its way to the block's place. An error is written there past the log, by
 * Linux's `ext4_commit_super` once its journal has stopped or by debugfs(8), so
 * an image may be older. Linux puts the same back into memory after the replay,
 * and stores it (`ext4_load_journal`, fs/ext4/super.c:6094 in 6.18); here no
 * write of the block is without it, so a second stop cannot lose it. An image
 * that counts as many errors or more keeps its own. One with a wrong checksum
 * is left as it is, for the mount to refuse.
 */
static void errors_put(const struct ext2_mount *em, uint8_t *sb)
{
    const uint8_t *errors = em->log.errors;

    if (!ext4_super_sound(em, sb)) {
        return;
    }
    LE16_PUT(sb + 58, ext2_le16(sb + 58) | em->log.error_bit);
    if (ext2_le32(errors) > ext2_le32(sb + EXT2_SB_ERRORS)) {
        k_memcpy(sb + EXT2_SB_ERRORS, errors, EXT2_SB_ERRORS_BYTES);
        k_memcpy(sb + EXT2_SB_ERRORS_MORE, errors + EXT2_SB_ERRORS_BYTES, 4);
    }
    ext4_super_sum(em, sb);
}

/**
 * The `write` of a replay, into the cache, as Linux's `do_one_pass` marks the
 * block dirty: a block that several transactions changed is written once, and
 * the next sync writes in the disk's order, several writes at once, and joins
 * neighbours, where a log has them in the order of its transactions. Past half
 * the cache the blocks go to the disk, so that no victim is written alone. The
 * replay reads nothing it has written, and its caller drops the cache's blocks
 * after it. The superblock keeps its errors (`errors_put`).
 */
static int replay_write(void *arg, uint64_t blk, const uint8_t *from)
{
    struct ext2_mount *em = arg;
    uint64_t at = blk << em->block_shift;
    uint32_t left = em->block_size, in, n;
    struct bbuf *b;
    int rc;

    while (left != 0) {
        in = (uint32_t)at & (BCACHE_BLOCK_BYTES - 1);
        n = BCACHE_BLOCK_BYTES - in < left ? BCACHE_BLOCK_BYTES - in : left;
        b = bcache_get_status(em->dev, at / BCACHE_BLOCK_BYTES, n == BCACHE_BLOCK_BYTES, &rc);
        if (!b) {
            return rc;
        }
        k_memcpy(b->data + in, from, n);
        if (at <= 1024 && at + n >= 2048) {
            errors_put(em, b->data + 1024);
        }
        bcache_dirty(b);
        bcache_release(b);
        from += n;
        at += n;
        left -= n;
    }
    return bcache_dirty_count() > bcache_capacity() / 2 ? bcache_sync_unflushed(em->dev) : 0;
}

/** The `flush` of a replay: what `replay_write` left in the cache, then the
 * disk's own cache. */
static int replay_flush(void *arg)
{
    block_device_t *dev = ((const struct ext2_mount *)arg)->dev;
    int rc = bcache_sync_unflushed(dev), flushed = block_flush(dev);

    return rc != 0 ? rc : flushed;
}

/** Find where the journal of `vol`, the volume of `em`, lies, into the empty
 * `*place`. 0, or -errno with the reason in `*why`. */
static int log_find(struct ext2_mount *em, const struct jbd2_volume *vol, struct jbd2_log *place,
                    const char **why)
{
    struct jbd2_inode ino;
    struct log_file file;
    struct ext2_node *n;
    struct ext2_meta m;
    uint8_t *sb;
    uint32_t number;
    int rc = ext2_super_get(em, META_READ, &m, &sb);

    *why = "its inode cannot be read";
    if (rc != 0) {
        return rc;
    }
    number = ext2_le32(sb + SB_JOURNAL_INO);
    (void)ext2_meta_put(&m, 0);
    if (number == 0) {
        *why = "it is on a device of its own";
        return -EINVAL;
    }
    if (number == EXT2_ROOT_INO || number == EXT2_RESIZE_INO || number == em->orphan_ino) {
        *why = "its inode is one the volume has for something else";
        return -EUCLEAN;
    }
    n = ext2_node_make(em);
    if (!n) {
        return -ENOMEM;
    }
    ext2_node_lock(n);
    rc = ext2_inode_check_load(em, number, n);
    if (rc == 0) {
        file.em = em;
        file.n = n;
        ino.arg = &file;
        ino.map = log_map;
        ino.owned = log_owned;
        ino.size = n->size;
        ino.mode = n->mode;
        ino.links = n->nlink;
        ino.flags = n->flags;
        rc = jbd2_log_open(place, vol, &ino, why);
    }
    ext2_node_unlock(n);
    kfree(n);
    return rc;
}

/** The volume of `em` as a replay sees it, past the cache, in `*vol`. */
static void log_volume(struct ext2_mount *em, struct jbd2_volume *vol)
{
    vol->arg = em;
    vol->read = past_read;
    vol->write = past_write;
    vol->flush = past_flush;
    vol->first = em->first_data;
    vol->blocks = em->blocks;
    vol->block_size = em->block_size;
    vol->pages = EXT2_LOG_PAGES;
}

int ext2_log_load(struct ext2_mount *em, int how)
{
    struct jbd2_recovery found;
    struct jbd2_volume vol;
    const char *why;
    int rc;

    log_volume(em, &vol);
    if (how == JBD2_REPLAY) {
        vol.write = replay_write;
        vol.flush = replay_flush;
    }
    jbd2_log_close(&em->log.place);
    do {
        rc = log_find(em, &vol, &em->log.place, &why);
    } while (ext2_mount_again(em, rc));
    if (rc == 0) {
        why = "the cache cannot be written before it";
        rc = bcache_sync(em->dev);
    }
    if (rc == 0 && how == JBD2_REPLAY) {
        why = "the superblock cannot be read";
        rc = errors_note(em);
    }
    if (rc == 0) {
        do {
            rc = jbd2_recover(&vol, &em->log.place, how, &found);
        } while (ext2_mount_again(em, rc));
        why = found.why ? found.why : "a read or a write failed";
    }
    if (rc != 0) {
        klog(KLOG_ERR, "ext2", "journal: cannot be used: %s (%d)", why, rc);
        jbd2_log_close(&em->log.place);
        return rc;
    }
    em->log.next = found.sequence;
    em->log.error = (int)found.error;
    if (how == JBD2_REPLAY) {
        klog(KLOG_INFO, "ext2", "journal: replayed: %u transactions, %u blocks, %u revoked",
             (unsigned)found.transactions, (unsigned)found.written, (unsigned)found.revoked);
    }
    if (found.error != 0) {
        klog(KLOG_WARN, "ext2", "journal: an earlier mount stopped with error %d", em->log.error);
    }
    return 0;
}

int ext2_log_again(struct ext2_mount *em)
{
    struct jbd2_volume vol;
    struct jbd2_log now;
    const char *why;
    int rc;

    log_volume(em, &vol);
    k_memset(&now, 0, sizeof(now));
    do {
        rc = log_find(em, &vol, &now, &why);
    } while (ext2_mount_again(em, rc));
    if (rc == 0 && (now.blocks != em->log.place.blocks ||
                    !jbd2_table_same(&now.by_block, &em->log.place.by_block))) {
        why = "it has other blocks";
        rc = -EUCLEAN;
    }
    jbd2_log_close(&now);
    if (rc != 0) {
        klog(KLOG_ERR, "ext2", "journal: cannot be used after its replay: %s (%d)", why, rc);
        jbd2_log_close(&em->log.place);
    }
    return rc;
}

/* ---- the marks of a volume in use ---- */

/** Put the error the journal had from an earlier mount in the volume's state,
 * for the next store of the superblock. */
static void error_take(struct ext2_mount *em)
{
    if (em->log.error != 0) {
        (void)ext2_state_change(em, EXT2_ERROR_FS, 0);
    }
}

/** Take that error out of the journal, whose log is not open yet or no more,
 * now that the volume's state has it on the medium. One that stays, since the
 * device failed, is told again by the next mount. */
static void error_clear(struct ext2_mount *em)
{
    struct jbd2_recovery found;
    struct jbd2_volume vol;

    if (em->log.error != 0) {
        log_volume(em, &vol);
        if (jbd2_recover(&vol, &em->log.place, JBD2_CLEAR, &found) == 0) {
            em->log.error = 0;
        }
    }
}

/** Mark the volume as one that a stop leaves to a replay, on the medium, before
 * the journal opens. 0 or -errno. */
static int marks_set(struct ext2_mount *em)
{
    (void)ext2_feature_add(em, &em->incompat, EXT2_INCOMPAT_RECOVER);
    if (em->compat & EXT2_COMPAT_ORPHAN_FILE) {
        (void)ext2_feature_add(em, &em->ro_compat, EXT2_RO_ORPHAN_PRESENT);
    }
    return ext2_sb_store(em);
}

/**
 * Clear the marks on the medium, `orphan_present` for an `empty` orphan file
 * alone, with the counts and the state, and end EXT2_MODE_RW. No journal is
 * open. An error met during the store sets its bit in memory
 * (`ext2_mark_error`), so the superblock is stored again until the state has
 * not changed meanwhile, and the mode ends in the same step as that look. 0 or
 * -errno.
 */
static int marks_clear(struct ext2_mount *em, int empty)
{
    int was = em->opening, again, rc;

    (void)ext2_feature_drop(em, &em->incompat, EXT2_INCOMPAT_RECOVER);
    if (empty) {
        (void)ext2_feature_drop(em, &em->ro_compat, EXT2_RO_ORPHAN_PRESENT);
    }
    em->opening = 1;
    do {
        uint32_t state = *(const volatile uint32_t *)&em->state, flags;

        rc = ext2_sb_store(em);
        flags = spin_lock_irqsave(&em->count_lock);
        again = rc == 0 && em->state != state;
        if (!again && em->mode == EXT2_MODE_RW) {
            em->mode = EXT2_MODE_RO;
        }
        spin_unlock_irqrestore(&em->count_lock, flags);
    } while (again);
    em->opening = was;
    return rc;
}

int ext2_log_leave(struct ext2_mount *em)
{
    int empty = 1, rc;

    error_take(em);
    if (em->ro_compat & EXT2_RO_ORPHAN_PRESENT) {
        empty = ext2_orphan_open(em) == 0 && ext2_orphan_file_empty(em);
    }
    rc = marks_clear(em, empty);
    if (rc == 0) {
        error_clear(em);
    }
    ext2_orphan_close(em);
    jbd2_log_close(&em->log.place);
    return rc;
}

/* ---- what the journal asks of the mount ---- */

/** The `stopped` of `struct jbd2_ops`: whether a write of the volume was
 * refused, or may have been, for a failure of the mount (`ext2_writes`), which
 * lasts until the unmount. One that another call met, such as the write of a
 * file's data in the background, refuses the rest of a change here too. */
static int log_stopped(void *arg)
{
    const struct ext2_mount *em = arg;

    return ext2_failed(em) || em->mode == EXT2_MODE_STOPPED ? -EIO : 0;
}

/** The `committed` of `struct jbd2_ops`: the blocks freed in transaction `tid`
 * may be given out. */
static void log_committed(void *arg, uint32_t tid)
{
    ext2_held_drop(arg, tid);
}

/** The `aborted` of `struct jbd2_ops`: nothing of the volume is written in its
 * place any more, so the mount has failed for good (`ext2_failed`), and an
 * unmount alone ends that. Takes spinlocks, since a failed write aborts the
 * journal under the cache's locks. */
static void log_aborted(void *arg, int error)
{
    struct ext2_mount *em = arg;
    uint32_t flags = spin_lock_irqsave(&em->count_lock);

    em->state |= EXT2_ERROR_FS;
    if (em->mode == EXT2_MODE_RW) {
        em->mode = EXT2_MODE_STOPPED;
    }
    spin_unlock_irqrestore(&em->count_lock, flags);
    if (vfs_mount_stop(em->mnt, error)) {
        klog(KLOG_CRIT, "ext2", "journal: aborted: error %d: remounting read-only", -error);
    }
    vfs_wb_err_set(em->mnt, error);
}

/** The store of `error_store`, on a mount whose journal is open. */
static void error_put(struct ext2_mount *em)
{
    struct ext2_tx tx;
    int rc = ext2_tx_begin(em, &tx, 1, 0);

    if (rc == 0) {
        rc = ext2_sb_store(em);
        ext2_tx_end(&tx);
    }
    if (rc != 0) {
        klog(KLOG_WARN, "ext2", "superblock cannot be stored: the error stays in memory");
    }
}

/** Store the superblock with its error bit in a handle of its own, for
 * `ext2_mark_error`, whose caller may hold a buffer or have a handle open. One
 * that finds the journal at its end leaves the bit to the store there. The
 * worker is marked as in a call meanwhile, since the cache may have to read the
 * superblock's block again, and a loop device sleeps its caller only there. */
static void error_store(struct work *work)
{
    struct ext2_log *log =
        (struct ext2_log *)(void *)((char *)work - offsetof(struct ext2_log, error_work));
    struct ext2_mount *em =
        (struct ext2_mount *)(void *)((char *)log - offsetof(struct ext2_mount, log));

    current_proc->in_syscall = 1;
    if (ext2_journal_try(em)) {
        error_put(em);
        ext2_journal_let(em);
    }
    current_proc->in_syscall = 0;
}

void ext2_log_panic(struct ext2_mount *em, struct jbd2 *j)
{
    uint64_t blk = 1024u >> em->block_shift;
    uint8_t *raw = kmalloc(em->block_size);
    struct ext2_meta m;
    int rc;

    jbd2_abort(j, -EIO);
    rc = raw ? past_read(em, blk, 1, raw) : -ENOMEM;
    if (rc == 0) {
        uint8_t *sb = raw + (1024u & (em->block_size - 1));

        LE16_PUT(sb + 58, ext2_le16(sb + 58) | EXT2_ERROR_FS);
        m.em = em;
        m.data = raw;
        ext4_super_seal(&m);
        rc = past_write(em, blk, raw);
    }
    if (rc == 0) {
        rc = past_flush(em);
    }
    if (rc != 0) {
        klog(KLOG_WARN, "ext2", "superblock cannot be stored: the error is lost (%d)", rc);
    }
    kfree(raw);
}

void ext2_log_init(struct ext2_mount *em)
{
    work_init(&em->log.error_work, error_store);
}

/* ---- its opening and its end ---- */

/** Open the journal at `em->log.place`, which may keep `share` buffers. 0 or
 * -errno, logged. */
static int log_open(struct ext2_mount *em, uint32_t share)
{
    static const struct jbd2_ops ops = {ext2_commit_data, log_stopped, log_committed, log_aborted,
                                        ext2_refused_image};
    struct jbd2_setup setup;
    struct jbd2 *j;
    uint32_t flags;
    int rc;

    setup.dev = em->dev;
    setup.log = &em->log.place;
    setup.ops = &ops;
    setup.arg = em;
    setup.block_size = em->block_size;
    setup.sequence = em->log.next;
    setup.share = share;
    setup.sums = em->csum.on;
    do {
        rc = jbd2_open(&setup, &j);
    } while (ext2_mount_again(em, rc));
    if (rc != 0) {
        klog(KLOG_ERR, "ext2", "journal: cannot be opened (%d)", rc);
        return rc;
    }
    flags = spin_lock_irqsave(&em->admit_lock);
    em->journal = j;
    spin_unlock_irqrestore(&em->admit_lock, flags);
    return 0;
}

/** End the orphans with the journal open. Under EXT2_ERRORS_RO a mount that
 * meets damage here does not begin to write. The answers of
 * `ext2_log_begin`. */
static int log_orphans(struct ext2_mount *em, const char **why)
{
    uint32_t state = em->state;
    int rc = ext2_orphan_end(em), end;

    ext2_em_reap(em);
    if (rc == 0 && (em->state & ~state & EXT2_ERROR_FS) && em->errors == EXT2_ERRORS_RO) {
        *why = "damage was met at the end of its orphans";
        rc = 1;
    }
    if (rc != 0) {
        end = ext2_log_end(em);
        rc = end != 0 && rc > 0 ? end : rc;
    }
    return rc;
}

int ext2_log_begin(struct ext2_mount *em, const char **why)
{
    uint32_t share = 0;
    int rc = ext2_orphan_open(em);

    error_take(em);
    if (rc == 0 && bcache_journal_room(em->dev, EXT2_LOG_CALL, &share) != 0) {
        *why = "the cache has no room for its journal";
        rc = 1;
    }
    if (rc == 0) {
        rc = marks_set(em);
    }
    if (rc == 0) {
        error_clear(em);
        rc = log_open(em, share);
        if (rc != 0) {
            (void)marks_clear(em, ext2_orphan_file_empty(em));
        }
    }
    if (rc != 0) {
        ext2_orphan_close(em);
        if (rc < 0) {
            jbd2_log_close(&em->log.place);
        }
        return rc;
    }
    return log_orphans(em, why);
}

int ext2_log_end(struct ext2_mount *em)
{
    int empty = ext2_orphan_file_empty(em);
    struct jbd2 *j = log_take(em);
    int rc = j ? jbd2_close(j) : 0;

    (void)work_cancel_wait(&em->log.error_work);
    if (rc == 0) {
        rc = marks_clear(em, empty);
    }
    ext2_orphan_close(em);
    ext2_held_end(em);
    log_ended(em);
    return rc;
}

/* The unmount has dropped the cache's blocks before this, and with them the
 * mark of a halted device, which the abort sets again. */
void ext2_log_drop(struct ext2_mount *em)
{
    struct jbd2 *j = log_take(em);

    if (j) {
        jbd2_abort(j, -EIO);
        (void)jbd2_close(j);
        (void)bcache_drop(em->dev);
    }
    (void)work_cancel_wait(&em->log.error_work);
    jbd2_log_close(&em->log.place);
}
