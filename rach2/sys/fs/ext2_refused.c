/*
 * ext2_refused.c: what ext2, ext3 and ext4 do when the disk refuses a write of
 * a file's data: the file loses those bytes and hears of it, and the volume
 * goes on.
 */

#include "ext2_internal.h"
#include "jbd2.h"

/*
 * The cache sets such data aside (`bcache_refusals`). A block that overwrote
 * bytes of the file itself keeps those on the disk. A new block has another
 * file's old bytes there, so it is missing (`bcache_missing`), and no name of
 * it as a written block may reach the disk:
 *
 *   - With a tree the commit logs its extent as unwritten
 *     (`ext2_refused_image`), and the file keeps the block.
 *   - Without a journal the cache writes the block that has its pointer with a
 *     0 there (`names_hide`).
 *   - A pointer on a volume with a journal is logged as it is, as on Linux,
 *     since the log cannot tell a block of pointers from another, and a pointer
 *     has no unwritten state. A stop before the next commit shows the old
 *     bytes.
 *
 * Then a work takes the names out for good (`ext2_refused_settle`), so that a
 * read finds zeros and the cache may give the bytes up.
 */

/** The record of the mount that `work` is in. */
static struct ext2_mount *mount_of(struct work *work)
{
    struct ext2_refused *r =
        (struct ext2_refused *)(void *)((char *)work - offsetof(struct ext2_refused, work));

    return (struct ext2_mount *)(void *)((char *)r - offsetof(struct ext2_mount, refused));
}

/** The places a block's number moves for the number of its first sector. */
static uint32_t sector_shift(const struct ext2_mount *em)
{
    return em->block_shift - 9;
}

int ext2_refused_missing(const struct ext2_mount *em, uint32_t ino, int refused, uint64_t *blk,
                         uint32_t *count)
{
    uint32_t shift = sector_shift(em);
    uint64_t lba = *blk << shift, n = (uint64_t)*count << shift;

    if (!bcache_missing(em->dev, ino, refused, &lba, &n)) {
        return 0;
    }
    *blk = lba >> shift;
    *count = (uint32_t)(n >> shift);
    return *count != 0;
}

/* ---- the names on their way to the disk ---- */

/** Put 0 for each of the `n` pointers at `p` whose block is missing. 1 when
 * that changed one, or 0. */
static int pointers_hide(const struct ext2_mount *em, uint8_t *p, uint32_t n)
{
    uint32_t i, k;
    int changed = 0;

    for (i = 0; i < n; i = k) {
        ext2_blk_t first = ext2_le32(p + i * 4), at = first;
        uint32_t count;

        for (k = i + 1; first != 0 && k < n && k - i < 16 && ext2_le32(p + k * 4) == first + k - i;
             k++) {
        }
        count = k - i;
        if (first == 0 || !ext2_refused_missing(em, 0, 0, &at, &count)) {
            continue;
        }
        i += (uint32_t)(at - first);
        k_memset(p + i * 4, 0, count * 4);
        k = i + count;
        changed = 1;
    }
    return changed;
}

/** Whether the inode at `raw` is a regular file with a tree, for `tree` 1, or
 * with pointers, for 0. */
static int slot_is(const struct ext2_mount *em, const uint8_t *raw, int tree)
{
    int has = (ext2_le32(raw + 32) & EXT4_EXTENTS_FL) && (em->incompat & EXT4_INCOMPAT_EXTENTS);

    return (ext2_le16(raw) & S_IFMT_) == S_IFREG_ && has == tree;
}

/* The byte of an inode where its pointers or the root of its tree begin. */
#define SLOT_MAP 40u

/** The `names` of `bcache_refusals` for mount `arg`, which has no journal: the
 * pointers in a block of the lowest level, and those that the inodes of a table
 * block have themselves. */
static int names_hide(void *arg, uint64_t blk, int level, uint8_t *data)
{
    const struct ext2_mount *em = arg;
    uint32_t at;
    int changed = 0;

    (void)blk;
    if (level == 1) {
        return pointers_hide(em, data, em->block_size / 4);
    }
    for (at = 0; at < em->block_size; at += em->inode_size) {
        if (slot_is(em, data + at, 0)) {
            changed |= pointers_hide(em, data + at + SLOT_MAP, EXT2_NDIR);
        }
    }
    return changed;
}

/** The first inode of the table that block `blk` of the volume is in, with its
 * place in that block's group, or 0 for a block outside every table. With
 * `flex_bg` a table lies in its own group or in one before it. */
static uint32_t table_first(const struct ext2_mount *em, ext2_blk_t blk)
{
    const struct jbd2_run *zone = jbd2_table_find(&em->zones, blk);
    uint32_t most = ext2_inode_table_blocks(em), bit, i, from;

    if (!zone || blk - zone->phys >= zone->count || zone->block != EXT2_ZONE_TABLE ||
        blk < em->first_data) {
        return 0;
    }
    from = ext2_group_of(em, blk, &bit);
    for (i = 0; i < em->groups; i++) {
        uint32_t g = from + i < em->groups ? from + i : from + i - em->groups;
        ext2_blk_t table = ext2_gd_place(em, g, EXT2_INODE_TABLE);

        if (blk >= table && blk - table < most) {
            return g * em->ipg + (uint32_t)(blk - table) * (em->block_size / em->inode_size) + 1;
        }
    }
    return 0;
}

int ext2_refused_image(void *arg, uint64_t blk, uint8_t *data)
{
    struct ext2_mount *em = arg;
    struct ext2_meta m;
    int changed = 0;
    uint32_t at;

    if (!(em->incompat & EXT4_INCOMPAT_EXTENTS) || bcache_refused(em->dev, 0) == 0) {
        return 0;
    }
    m.ino = table_first(em, blk);
    if (m.ino == 0) {
        changed = ext4_extent_hide(em, data, 0);
    }
    m.em = em;
    m.data = data;
    for (at = 0; m.ino != 0 && at < em->block_size; at += em->inode_size, m.ino++) {
        if (slot_is(em, data + at, 1) && ext4_extent_hide(em, data + at + SLOT_MAP, 1)) {
            ext4_inode_seal(&m);
            changed = 1;
        }
    }
    if (changed) {
        /* The work has the block logged again, whoever writes the data. */
        (void)work_queue(work_shared, &em->refused.work);
    }
    return changed;
}

/* ---- the files ---- */

void ext2_refused_tell(struct ext2_mount *em)
{
    uint32_t ino = 1;

    while (ino != 0 && bcache_refused(em->dev, 0) != 0) {
        struct ext2_node *n = 0;
        int rc = 0;

        mutex_lock(&em->refused.telling);
        ino = bcache_refused_untold(em->dev);
        n = ino != 0 ? ext2_node_try(em, ino, &rc) : 0;
        if (ino != 0 && (n || rc != -ESTALE)) {
            klog(KLOG_ERR, "ext2", "inode %d: the disk refused a write of its data: lost",
                 (int)ino);
            vfs_ino_err_set(em->mnt, ino, -EIO);
        }
        mutex_unlock(&em->refused.telling);
        if (n) {
            ext2_put(em->mnt, n);
        }
    }
}

int ext2_refused_of(const struct ext2_mount *em, uint32_t ino)
{
    return bcache_refused(em->dev, 0) != 0 && bcache_refused_file(em->dev, ino - 1) == ino;
}

/** Make the `count` blocks of `n` from `index` on, one run that lacks its data,
 * unwritten in its tree, or take them out of its map of pointers, as many as
 * one handle does: how many, or -errno. */
static int blocks_out(struct ext2_mount *em, struct ext2_node *n, uint32_t index, uint32_t count)
{
    struct ext2_run run;
    struct ext2_tx tx;
    int rc, err, tries = 0;

    if (!ext4_has_tree(em, n)) {
        return ext2_blocks_lose(em, n, index, count);
    }
    do {
        rc = ext2_tx_begin(em, &tx, EXT2_MAP_ROOM + EXT2_STORE_ROOM, 0);
        if (rc != 0) {
            return rc;
        }
        rc = ext4_extent_map(em, n, index, count, EXT4_MAP_ZERO, &run);
        err = n->fenced ? 0 : ext2_inode_store(em, n);
        ext2_tx_note(em, n, 1);
        ext2_tx_end(&tx);
        rc = rc != 0 ? rc : err;
    } while (ext2_space_again(em, rc, &tries));
    return rc != 0 ? rc : (int)run.count;
}

/** `blocks_out` of all of `n`'s blocks that lack the data the disk refused. The
 * caller holds the node's lock or is the gate's owner. 0 or -errno. */
static int file_out(struct ext2_mount *em, struct ext2_node *n)
{
    uint32_t index = 0;
    int rc = ext2_fresh_end(em, n);

    if (rc == 0 && ext2_writeback_holds(em, n)) {
        rc = ext2_writeback_drain(em);
    }
    while (rc == 0) {
        struct ext2_run run;
        ext2_blk_t at;
        uint32_t count;

        rc = ext2_map_find(em, n, index, 0xFFFFFFFFu - index, &run);
        if (rc != 0 || run.count == 0) {
            rc = rc == -EFBIG ? 0 : rc;
            break;
        }
        at = run.phys;
        count = run.count;
        if ((run.state & (EXT2_RUN_HOLE | EXT2_RUN_UNWRITTEN)) ||
            !ext2_refused_missing(em, n->ino, 1, &at, &count)) {
            index += run.count;
        } else {
            index += (uint32_t)(at - run.phys);
            rc = blocks_out(em, n, index, count);
            index += rc > 0 ? (uint32_t)rc : 0;
            rc = rc > 0 ? 0 : rc == 0 ? -EIO : rc;
        }
        sched_service_point();
    }
    return rc;
}

/** `file_out` of inode `ino` for the work or the gate's owner. A file that has
 * gone, or whose node may not be stored, has nothing to take out, and neither
 * has one that lost bytes in blocks it had. */
static int inode_out(struct ext2_mount *em, uint32_t ino, int owner)
{
    uint64_t lba = 0, all = em->blocks << sector_shift(em);
    struct ext2_node *n;
    int rc = 0;

    if (!bcache_missing(em->dev, ino, 1, &lba, &all)) {
        return 0;
    }
    n = ext2_node_try(em, ino, &rc);
    if (!n) {
        return rc == -ESTALE ? 0 : rc;
    }
    if (!owner) {
        ext2_em_enter_node(em, n);
    }
    if (ext2_writes(em) && !n->fenced && (n->mode & S_IFMT_) == S_IFREG_) {
        rc = file_out(em, n);
    }
    if (!owner) {
        ext2_em_finish_node(em, n);
    }
    ext2_put(em->mnt, n);
    return rc;
}

int ext2_refused_relog(struct ext2_mount *em, struct jbd2 *j)
{
    int rounds, rc = 0;

    /* A block that a commit under way has is found once that has ended. */
    for (rounds = 0; rc == 0 && rounds < 3 && *(volatile uint32_t *)&j->nkept != 0; rounds++) {
        uint64_t blk;

        while (rc == 0 && jbd2_kept(j, &blk)) {
            struct ext2_tx tx;
            struct bbuf *b;
            uint32_t at = (uint32_t)(blk << em->block_shift) & (em->cache_bytes - 1);

            rc = ext2_tx_begin(em, &tx, 1, 0);
            if (rc != 0) {
                break;
            }
            b = ext2_cache_get(em, (blk << em->block_shift) >> em->cache_shift, 0, &rc);
            if (b) {
                rc = ext2_tx_access(em, b, at, em->block_size, 0);
                if (rc == 0) {
                    (void)ext2_tx_dirty(em, b, at, em->block_size);
                }
                bcache_release(b);
            }
            ext2_tx_end(&tx);
        }
        rc = rc != 0 ? rc : ext2_commit_all(em);
    }
    return rc;
}

/** Put on the medium that no name leads to the data refused so far: with a
 * journal the newest commit, since one under way may have the names as they
 * were, and without one the table blocks of the files, of which an older image
 * may. 0 or -errno. */
static int names_out(struct ext2_mount *em)
{
    struct jbd2 *j;
    uint32_t ino = 0;
    int rc = 0;

    if (em->log.used) {
        j = ext2_journal_hold(em);
        if (j) {
            rc = ext2_commit_all(em);
            ext2_journal_let(em);
        }
        return rc;
    }
    while (rc == 0 && (ino = bcache_refused_file(em->dev, ino)) != 0) {
        rc = bcache_sync_block(em->dev, ext2_inode_offset(em, ino) >> em->cache_shift);
    }
    return rc;
}

int ext2_refused_settle(struct ext2_mount *em, int owner)
{
    struct jbd2 *j;
    uint64_t upto;
    uint32_t ino = 0;
    int rc = 0;

    ext2_refused_tell(em);
    if (!ext2_writes(em)) {
        return 0;
    }
    if (bcache_refused(em->dev, &upto) != 0) {
        while (rc == 0 && (ino = bcache_refused_file(em->dev, ino)) != 0) {
            rc = inode_out(em, ino, owner);
        }
        rc = rc == 0 ? names_out(em) : rc;
        while (rc == 0 && (ino = bcache_refused_file(em->dev, ino)) != 0) {
            bcache_refused_end(em->dev, ino, upto);
        }
    }
    j = rc == 0 && em->log.used ? ext2_journal_hold(em) : 0;
    if (j) {
        rc = ext2_refused_relog(em, j);
        ext2_journal_let(em);
    }
    return rc;
}

/* ---- the work ---- */

/* How long the work waits before it tries again what found no memory or no
 * block, or before it looks again at data that waits for its write. */
#define REFUSED_AGAIN_NS ((int64_t)1000 * 1000 * 1000)

/** The work of a mount: `ext2_refused_settle`, until nothing is left. */
static void refused_work(struct work *work)
{
    struct ext2_mount *em = mount_of(work);
    int rc;

    current_proc->in_syscall = 1;
    rc = ext2_refused_settle(em, 0);
    if (rc != 0 && rc != -ENOMEM && rc != -ENOSPC) {
        (void)ext2_writeback_error(em, rc);
    }
    if (ext2_writes(em) && bcache_refused(em->dev, 0) != 0) {
        (void)work_delay(work_shared, work, REFUSED_AGAIN_NS);
    }
    current_proc->in_syscall = 0;
}

/** The `refusal` of `bcache_refusals` for mount `arg`: the work is started, and
 * a mount that has failed otherwise loses no more than it has. */
static int refused_note(void *arg)
{
    struct ext2_mount *em = arg;

    if (ext2_failed(em)) {
        return 0;
    }
    (void)work_queue(work_shared, &em->refused.work);
    return 1;
}

void ext2_refused_init(struct ext2_mount *em)
{
    work_init(&em->refused.work, refused_work);
    mutex_init(&em->refused.telling, "ext2_telling");
}

void ext2_refused_begin(struct ext2_mount *em)
{
    int rc = bcache_refusals(em->dev, refused_note, em->log.used ? 0 : names_hide, em);

    em->refused.on = rc == 0;
    if (rc != 0) {
        klog(KLOG_WARN, "ext2", "no memory: a refused write of a file's data stops the mount");
    }
}

void ext2_refused_rest(struct ext2_mount *em)
{
    (void)work_cancel_wait(&em->refused.work);
}

void ext2_refused_end(struct ext2_mount *em)
{
    if (em->refused.on) {
        (void)bcache_refusals(em->dev, 0, 0, 0);
        em->refused.on = 0;
    }
    ext2_refused_rest(em);
}
