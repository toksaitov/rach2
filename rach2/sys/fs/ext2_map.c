/*
 * ext2_map.c: the block map of an ext2 file: the look-up through its pointer
 * blocks, its growth, its release from the end, and fallocate.
 */

#include "ext2_internal.h"

/* ---- block mapping ---- */

/**
 * Block `index` of `n`'s data, into `*out`: 0 for a hole, or the pointer
 * through the direct, indirect, double and triple levels, each pointer block
 * checked before it is read. 0, -EFBIG past the triple indirect's reach, or
 * -EIO, with the error bit set and a record for a block out of range.
 */
int ext2_block_at(struct ext2_mount *em, const struct ext2_node *n, uint32_t index, uint32_t *out)
{
    uint32_t per = em->block_size / 4;
    uint32_t b;
    int level;

    if (index < EXT2_NDIR) {
        b = n->block[index];
    } else {
        uint32_t span = per;
        uint32_t rest;

        index -= EXT2_NDIR;
        for (level = 1; level <= 3; level++) {
            if (index < span) {
                break;
            }
            index -= span;
            span *= per;
        }
        if (level > 3) {
            return -EFBIG;
        }
        b = n->block[EXT2_NDIR + level - 1];
        rest = index;
        while (level > 0 && b != 0) {
            uint32_t div = 1;
            uint8_t ptr[4];
            int i, rc;

            for (i = 1; i < level; i++) {
                div *= per;
            }
            rc = ext2_read_bytes(em, READ_MAP, n->ino,
                                 (uint64_t)b * em->block_size + (uint64_t)(rest / div) * 4, ptr, 4);
            if (rc != 0) {
                return rc;
            }
            b = ext2_le32(ptr);
            rest %= div;
            level--;
        }
    }
    if (b != 0 && ext2_zone_check(em, n->ino, "block", b) != 0) {
        return -EIO;
    }
    *out = b;
    return 0;
}

/** The pointer blocks data index `index` can need at most: none for a
 * direct block, one per level of indirection above them. */
uint32_t ext2_pointer_levels(const struct ext2_mount *em, uint32_t index)
{
    uint32_t per = em->block_size / 4;

    if (index < EXT2_NDIR) {
        return 0;
    }
    index -= EXT2_NDIR;
    if (index < per) {
        return 1;
    }
    if (index < per + per * per) {
        return 2;
    }
    return 3;
}

/* ---- the block map, written ---- */

/* The blocks a free of a file collects before it frees them, and the
 * collection when the heap has no room for that many. */
#define PUNCH_BLOCKS 512
#define PUNCH_SMALL  16
/* The pointer slots one walk reads between service points: the list fills
 * by blocks freed, and a sparse tree reads many empty slots for each. */
#define PUNCH_VISITS 1024

/* What a round may change under a journal: pointer blocks, block groups, each
 * with a bitmap and a descriptor, and the blocks of metadata it releases, whose
 * revokes fit in one block of the log. The handle has room for these, the
 * inode's table block and the superblock, which a store of the inode or a
 * report of damage may change. */
#define PUNCH_SLOTS   24
#define PUNCH_GROUPS  16
#define PUNCH_REVOKES 120
#define PUNCH_ROOM    (2 + PUNCH_SLOTS + 2 * PUNCH_GROUPS)

/* `punch_level`'s answer when the list is full, or the room of the round's
 * handle: the walk stops, the blocks listed are freed, and it starts again
 * from the end. */
#define PUNCH_FULL  1
/* `punch_level`'s and `punch_refused`'s answer when the slot at `slot_at`
 * could not be cleared, since its pointer block could not be read again:
 * the level above detaches the branch that holds it (`punch_refused`). It
 * never leaves `punch_from`, since a slot in the inode is cleared in memory. */
#define PUNCH_STUCK 2

/* One walk of `punch_level`: the file `n` of `em` cut from data index `keep`
 * on, its blocks going into `list`. */
struct punch_walk {
    struct ext2_mount *em;
    struct ext2_node *n;
    uint32_t keep;
    struct punch_list *list;
    uint32_t visits; /* slots read since the last service point */
    int meta;        /* the file's own blocks are metadata: a directory, a link */
    /* Under a journal, what this round has changed. The walk goes from the end
     * and never comes back to a pointer block, so the last one changed at each
     * level tells whether the next is new. */
    uint64_t last[3];
    uint32_t slots, revokes, ngroups;
    uint32_t groups[PUNCH_GROUPS];
};

/** Whether block of `level` in the walk is one the journal forgets before its
 * release (`ext2_tx_forget`). */
static int punch_meta(const struct punch_walk *w, int level)
{
    return level > 0 || w->meta;
}

/** Whether the round's handle has room to clear the pointer at byte `slot_at`,
 * of `level`, or in the inode for 0, and to release the block `b` it names,
 * or none for 0; what it takes is counted. Always without a journal. */
static int punch_fits(struct punch_walk *w, uint64_t slot_at, int level, uint32_t b)
{
    struct ext2_mount *em = w->em;
    uint64_t at = slot_at >> em->block_shift;
    uint32_t g = b != 0 ? (b - em->first_data) / em->bpg : 0, i = 0;
    int slot = slot_at != 0 && w->last[level] != at;

    if (!em->journal) {
        return 1;
    }
    while (i < w->ngroups && w->groups[i] != g) {
        i++;
    }
    if (w->slots + (uint32_t)slot > PUNCH_SLOTS || (b != 0 && i == PUNCH_GROUPS) ||
        (b != 0 && punch_meta(w, level) && w->revokes == PUNCH_REVOKES)) {
        return 0;
    }
    if (slot) {
        w->last[level] = at;
        w->slots++;
    }
    if (b != 0 && i == w->ngroups) {
        w->groups[w->ngroups++] = g;
    }
    w->revokes += b != 0 && punch_meta(w, level);
    return 1;
}

/** Clear the pointer at byte `slot_at` of a pointer block of inode `ino`,
 * dirtied `first`: 0, PUNCH_STUCK when the block cannot be read again for the
 * clear on a mount that has not failed, which the write funnel reported
 * (READ_RECLAIM), or -errno. */
static int punch_clear(struct ext2_mount *em, uint32_t ino, uint64_t slot_at)
{
    uint8_t zero[4] = {0, 0, 0, 0};
    int rc = ext2_write_owned(em, ino, slot_at, zero, 4, WRITE_FIRST | WRITE_KIND(READ_RECLAIM));

    return rc == -EIO && !ext2_failed(em) ? PUNCH_STUCK : rc;
}

/**
 * Abandon the pointer block at `*slot` of walk `w`, which lies outside the
 * data zone or cannot be read, as the reclaim reader reported
 * (`ext2_read_reclaim`), or below which a slot could not be cleared
 * (PUNCH_STUCK). When the walk frees all it covers (`whole`), its pointer is
 * cleared at `slot_at`, dirtied `first`, or for 0 in the inode in memory,
 * with the block and what is below it not yet freed left taken, as Linux's
 * `ext2_free_branches` clears the slot before it reads the branch and goes on
 * (fs/ext2/inode.c:1145-1156), so that the rest of the file and its inode
 * can still be freed, and `*emptied` is set. A branch detached so may leave a
 * block taken, never a pointer. A block whose range the walk keeps in part
 * stays, -EIO, since the truncate cannot answer 0 over a pointer past `keep`.
 * A slot whose own block cannot be read again for the clear, reported
 * (READ_RECLAIM), is PUNCH_STUCK, for the level above to detach. 0,
 * PUNCH_STUCK, or -errno.
 */
static int punch_refused(struct punch_walk *w, uint32_t *slot, uint64_t slot_at, int level,
                         int whole, int *emptied)
{
    int rc;

    if (!whole) {
        return -EIO;
    }
    if (!punch_fits(w, slot_at, level, 0)) {
        return PUNCH_FULL;
    }
    rc = slot_at != 0 ? punch_clear(w->em, w->n->ino, slot_at) : 0;
    if (rc != 0) {
        return rc;
    }
    ext2_node_slot_set(w->n, slot, slot_at, 0);
    *emptied = 1;
    return 0;
}

/**
 * Clear the pointers of `n`'s blocks from data index `keep` on below the
 * pointer `*slot`, of `level` (0 for a data block) and covering the data from
 * index `base`, from the end, and list each block whose pointer is cleared in
 * `list`. A pointer is cleared at `slot_at` on the volume, dirtied `first`, or
 * for 0 in the inode in memory, which the caller stores; a pointer block whose
 * children are all gone goes the same way. No bit changes here. `*emptied` says
 * whether the pointer is now 0, and `n->blocks` is kept current, each change
 * marking the node (`ext2_node_slot_set`, `ext2_node_blocks_sub`). A slot's
 * read may sleep, so a service point before it asks nothing more of the walk:
 * every removal so far is whole, and the listed blocks stay taken until the
 * round frees them. A pointer block is read by the reclaim reader
 * (`ext2_read_reclaim`), and one out of range or that cannot be read, which it
 * reports, is abandoned (`punch_refused`) and the walk goes on. A pointer block
 * that cannot be read again to clear a slot in it, which the write funnel
 * reports (READ_RECLAIM), cannot lose that slot, so the walk detaches the block
 * itself one level up: the child's PUNCH_STUCK has this level abandon its own
 * block (`punch_refused`), which climbs until a clear succeeds, at the inode at
 * the latest, whose slots are cleared in memory. So a truncate answers 0 only
 * when no pointer at or past `keep` is reachable from the inode. A journal
 * forgets a block of metadata (`punch_meta`) once its pointer is gone, since a
 * block it has forgotten may not stay in the map; one it cannot forget for want
 * of memory stays taken, a lost block. 0, PUNCH_FULL when the list or the
 * round's handle has no room for the next block, PUNCH_STUCK, or -errno.
 */
static int punch_level(struct punch_walk *w, uint32_t *slot, uint64_t slot_at, int level,
                       uint32_t base, int *emptied)
{
    struct ext2_mount *em = w->em;
    struct ext2_node *n = w->n;
    struct punch_list *list = w->list;
    uint32_t keep = w->keep;
    uint32_t b = *slot;
    uint32_t per = em->block_size / 4;
    uint32_t span = 1;
    uint32_t sectors = em->block_size / 512;
    int i, rc;

    *emptied = 0;
    if (b == 0) {
        *emptied = 1;
        return 0;
    }
    for (i = 0; i < level; i++) {
        span *= per;
    }
    if (level > 0) {
        int all_gone = 1;
        uint32_t k;

        for (k = per; k > 0; k--) {
            uint32_t child_base = base + (k - 1) * (span / per);
            uint8_t ptr[4];
            uint32_t child;
            uint64_t at = (uint64_t)b * em->block_size + (uint64_t)(k - 1) * 4;
            int gone;

            if (child_base + span / per <= keep) {
                all_gone = 0;
                break; /* everything below this slot stays */
            }
            if (++w->visits >= PUNCH_VISITS) {
                w->visits = 0;
                sched_service_point();
            }
            rc = ext2_read_reclaim(em, READ_RECLAIM, n->ino, at, ptr, 4);
            if (rc == 1) {
                return punch_refused(w, slot, slot_at, level, base >= keep, emptied);
            }
            if (rc != 0) {
                return rc;
            }
            child = ext2_le32(ptr);
            if (child == 0) {
                continue;
            }
            rc = punch_level(w, &child, at, level - 1, child_base, &gone);
            if (rc == PUNCH_STUCK) {
                return punch_refused(w, slot, slot_at, level, base >= keep, emptied);
            }
            if (rc != 0) {
                return rc;
            }
            if (!gone) {
                all_gone = 0;
                break;
            }
        }
        if (!all_gone) {
            return 0;
        }
    }
    if (list->count == list->cap || !punch_fits(w, slot_at, level, b)) {
        return PUNCH_FULL;
    }
    rc = slot_at != 0 ? punch_clear(em, n->ino, slot_at) : 0;
    if (rc != 0) {
        return rc;
    }
    ext2_node_slot_set(n, slot, slot_at, 0);
    ext2_node_blocks_sub(n, sectors);
    rc = punch_meta(w, level) ? ext2_tx_forget(em, b) : 0;
    if (rc != 0) {
        return rc;
    }
    list->blocks[list->count++] = b;
    *emptied = 1;
    return 0;
}

/** Clear `n`'s pointers from data index `keep` on by `punch_level`, listing
 * their blocks: the triple, double and single indirect trees first, then the
 * direct blocks from the last. 0, PUNCH_FULL, or -errno. */
static int punch_from(struct ext2_mount *em, struct ext2_node *n, uint32_t keep,
                      struct punch_list *list)
{
    uint32_t per = em->block_size / 4;
    struct punch_walk w;
    int level, i, rc, gone;

    k_memset(&w, 0, sizeof(w));
    w.em = em;
    w.n = n;
    w.keep = keep;
    w.list = list;
    w.meta = (n->mode & S_IFMT_) != S_IFREG_;
    for (level = 3; level >= 1; level--) {
        uint32_t lbase = EXT2_NDIR, lspan = per;
        int l;

        for (l = 1; l < level; l++) {
            lbase += lspan;
            lspan *= per;
        }
        if (lbase + lspan > keep && n->block[EXT2_NDIR + level - 1] != 0) {
            rc = punch_level(&w, &n->block[EXT2_NDIR + level - 1], 0, level, lbase, &gone);
            if (rc != 0) {
                return rc;
            }
        }
    }
    for (i = (int)EXT2_NDIR - 1; i >= (int)keep && i >= 0; i--) {
        if (n->block[i] != 0) {
            rc = punch_level(&w, &n->block[i], 0, 0, (uint32_t)i, &gone);
            if (rc != 0) {
                return rc;
            }
        }
    }
    return 0;
}

/** Wait for the reads started without a wait (`ext2_read_frames`) that are
 * still in flight over the blocks of `list`, from the lowest to the
 * highest, before they go back to the allocator, since such a read holds
 * no lock of the file's. */
static void punch_settle(struct ext2_mount *em, const struct punch_list *list)
{
    uint32_t lo = 0xFFFFFFFFu, hi = 0;
    int i;

    for (i = 0; i < list->count; i++) {
        lo = list->blocks[i] < lo ? list->blocks[i] : lo;
        hi = list->blocks[i] > hi ? list->blocks[i] : hi;
    }
    if (list->count > 0) {
        block_settle(em->dev, ((uint64_t)lo << em->block_shift) >> 9,
                     ((uint64_t)(hi - lo + 1u) << em->block_shift) >> 9);
    }
}

/**
 * Free the blocks of `n` from data index `keep` on, in two phases a round,
 * under `n`'s lock. First up to PUNCH_BLOCKS pointers are cleared from the
 * end and the inode stored, all dirtied `first`, their blocks collected on
 * the caller's stack; then those blocks are freed a group at a time with
 * their bitmaps and descriptors dirtied `after`, or a few kept for a later
 * free (`ext2_punch_free`). The cache
 * writes every `first` block before any `after` one, whichever path writes
 * (bcache.h), so no pointer on the disk names a block whose bit is clear;
 * two punches of two files keep that by the same two classes and share
 * nothing else. A strict mount syncs between the phases and after the last.
 * Freed one by one and written through, a shrink would cost three requests
 * a block.
 *
 * A batch that holds `n` is drained first, so that no block is freed while a
 * pending piece names it, and a round's blocks are freed only once no read of
 * them started without a wait is still in flight (`punch_settle`). A failure
 * still frees what its round listed, in the same order, once the inode is
 * stored and a strict mount's sync has put the pointers on the medium;
 * otherwise the blocks stay taken, lost blocks for e2fsck, and the free counts
 * stay exact. A failed store of the inode leaves its pointers cleared in memory
 * under its mark, which the next store writes, and the blocks they named taken
 * with no field naming them: the store reported its failure where it arose or
 * is a device's (`ext2_inode_write`), so the mount's error bit or its failure
 * has the next writable mount check the volume. A device that failed a write is
 * -EIO and not written to again: the blocks go to the cache first and would
 * reach the device at the sync that ends the round, past the check a write
 * through makes. A round ends at a service point, since a file of gigabytes in
 * the cache frees with no sleep and what is ready on the processor waits for
 * it; a device that failed meanwhile stops the next round. A fenced node
 * (`n->fenced`) is -EIO before anything is read, since its pointers cannot be
 * trusted; a release and a truncate refuse it first, and this serves any
 * later caller. The caller holds `n`'s lock and not `em->batch`. 0, or
 * -errno.
 *
 * With a journal the caller has noted the file as an orphan in a handle that
 * has ended, and has none open. Each round asks for its room (`ext2_tx_room`),
 * which may end the handle here and open the next: a stop between two rounds
 * leaves the file whole and shorter, and the next mount goes on. A round then
 * also ends when it has changed what it has room for (`punch_fits`). In a
 * handle of the caller's a release that this has room for is done, and any
 * other is refused before its next round.
 */
int ext2_punch(struct ext2_mount *em, struct ext2_node *n, uint32_t keep)
{
    uint32_t small[PUNCH_SMALL];
    struct punch_list list;
    struct ext2_tx tx;
    int rc, err;

    ext2_assert_node_locked(n);
    if (n->fenced || (em->dev->flags & BLOCK_WRITE_FAILED)) {
        return -EIO;
    }
    if (ext2_writeback_holds(em, n)) {
        rc = ext2_writeback_drain(em);
        if (rc != 0) {
            return rc;
        }
    }
    list.blocks = kmalloc(PUNCH_BLOCKS * sizeof(uint32_t));
    list.cap = list.blocks ? PUNCH_BLOCKS : PUNCH_SMALL;
    if (!list.blocks) {
        list.blocks = small;
    }
    rc = ext2_tx_begin(em, &tx, PUNCH_ROOM, PUNCH_REVOKES);
    do {
        list.count = 0;
        rc = rc == 0 || rc == PUNCH_FULL ? ext2_tx_room(em, PUNCH_ROOM, PUNCH_REVOKES) : rc;
        if (rc < 0) {
            break;
        }
        rc = punch_from(em, n, keep, &list);
        if (list.count == 0 && rc != PUNCH_FULL) {
            break;
        }
        err = em->dev->flags & BLOCK_WRITE_FAILED ? -EIO : ext2_inode_write(em, n, 0, WRITE_FIRST);
        if (err == 0) {
            err = ext2_em_sync(em);
        }
        if (err == 0) {
            punch_settle(em, &list);
            err = ext2_punch_free(em, n, &list);
        }
        if (err == 0) {
            err = ext2_em_sync(em);
        }
        if (err != 0 && rc >= 0) {
            rc = err;
        }
        sched_service_point();
        if (rc == PUNCH_FULL && (em->dev->flags & BLOCK_WRITE_FAILED)) {
            rc = -EIO;
        }
    } while (rc == PUNCH_FULL);
    ext2_tx_end(&tx);
    if (list.blocks != small) {
        kfree(list.blocks);
    }
    if (rc == 0) {
        ext2_em_balance(em);
    }
    return rc;
}

/** Point the slot at byte `slot_at` of a pointer block of `owner`'s tree,
 * at `level` there, to block `b`, as `ext2_map_alloc` does. 0, or -errno. */
static int map_point(struct ext2_mount *em, uint32_t owner, uint64_t slot_at, uint32_t b, int level)
{
    uint8_t raw[4];

    LE32_PUT(raw, b);
    return ext2_write_owned(em, owner, slot_at, raw, 4,
                            WRITE_LEVEL(level) | WRITE_THROUGH | WRITE_KIND(READ_MAP));
}

/**
 * Write block `b`, just allocated in `owner`'s tree for a pointer block at
 * `level` or, at 0, a data block, zeroed before anything points at it. On a
 * strict mount the zeros are written through. On a mount that writes back
 * they are written to the device now, without the disk's flush, so that
 * they are there before the pointer to the block whatever the order of
 * writing back. They take no `after` mark: a block freed and taken again
 * cannot be overwritten on the medium while an old pointer there still
 * names it, since the allocator sets no bit in a bitmap block that holds a
 * free's cleared bits not yet on the device, and writes that block first
 * (`bit_turn`), behind the pointers and inodes the free cleared
 * (`ext2_punch`), which are `first`, with the disk's flush between when one
 * of them was answered without it (bcache.h). 0; -EROFS without a write
 * once a write on the device has failed; or -errno.
 */
static int map_zero(struct ext2_mount *em, uint32_t owner, uint32_t b, int level)
{
    uint64_t off = (uint64_t)b * em->block_size;
    uint64_t blk;
    int rc;

    if (ext2_em_strict(em)) {
        return ext2_write_owned(em, owner, off, 0, em->block_size,
                                WRITE_LEVEL(level) | WRITE_THROUGH);
    }
    if (em->dev->flags & BLOCK_WRITE_FAILED) {
        return -EROFS;
    }
    rc = ext2_write_owned(em, owner, off, 0, em->block_size, level ? WRITE_KIND(READ_MAP) : 0);
    for (blk = off >> BCACHE_BLOCK_SHIFT;
         rc == 0 && blk <= (off + em->block_size - 1) >> BCACHE_BLOCK_SHIFT; blk++) {
        rc = bcache_sync_block(em->dev, blk);
    }
    return rc;
}

/**
 * A new pointer block at `level` of `n`'s tree for the missing pointer
 * `*slot`, which lies in a pointer block at byte `slot_at` of the volume
 * or, for 0, in the inode, for `ext2_map_alloc`: the block allocated from
 * `hint` and its zeros written (`map_zero`), `n->blocks` raised, and the
 * pointer written, or set in the inode and the inode stored, then `*slot`
 * set. A failure before anything names the block takes `n->blocks` back and
 * frees it (`ext2_block_unwind`); a failed store of the inode leaves the
 * pointer in memory, where the mark has the next store write it, as it
 * names a block that is taken and zeroed. Each change of `n` marks it, its
 * rollback too (`ext2_node_blocks_add`, `ext2_node_slot_set`), so that a
 * store that cleared the mark leaves no later change unmarked. The caller
 * holds `n`'s lock. 0, or -errno.
 */
static int map_branch(struct ext2_mount *em, struct ext2_node *n, uint32_t *slot, uint64_t slot_at,
                      int level, uint32_t hint)
{
    uint32_t owner = (n->mode & S_IFMT_) == S_IFREG_ ? n->ino : 0;
    uint32_t b;
    int rc = ext2_alloc_block(em, hint, &b);

    if (rc != 0) {
        return rc;
    }
    ext2_node_share_group(em, n, (b - em->first_data) / em->bpg, 0);
    rc = map_zero(em, owner, b, level);
    if (rc != 0) {
        ext2_block_unwind(em, b);
        return rc;
    }
    ext2_node_blocks_add(n, em->block_size / 512);
    if (slot_at != 0) {
        rc = map_point(em, owner, slot_at, b, level + 1);
        if (rc != 0) {
            ext2_node_blocks_sub(n, em->block_size / 512);
            ext2_block_unwind(em, b);
            return rc;
        }
    }
    ext2_node_slot_set(n, slot, slot_at, b);
    return slot_at != 0 ? 0 : ext2_inode_store(em, n);
}

/**
 * The block for data index `index` of `n`, allocated when missing, into
 * `*out`, with `*fresh` set for a new data block. A missing pointer block is
 * allocated and its zeros written before the pointer to it (`map_zero`), so
 * that the pointer cannot reach the disk over what the block held before;
 * an inode that has that pointer is stored at once. So is a new data block
 * that a pointer block names; one the inode names directly is the caller's
 * to write, before it stores the inode. A data block's pointer is
 * written after the block is in the bitmap, and a pointer block's after the
 * block's zeros. Each pointer block is marked at its level (`WRITE_LEVEL`),
 * so that a mount that writes back keeps that order too. A directory's
 * blocks are shared, as its entries are, and a regular file's are its own.
 * `n->blocks` and the inode's own pointers change in memory, each change
 * marking the node, after a store of a new indirect pointer that cleared the
 * mark too (`ext2_node_blocks_add`, `ext2_node_slot_set`); the caller
 * stores the inode with them,
 * and holds `n`'s lock and not `em->batch`. A block taken that a failure
 * leaves unnamed is freed again and `n->blocks` lowered, in memory and with
 * no store (`map_branch`). 0,
 * -EFBIG past the triple indirect's reach, -ENOSPC, -EIO for a block out of
 * range, reported (`ext2_zone_check`), or -errno.
 */
int ext2_map_alloc(struct ext2_mount *em, struct ext2_node *n, uint32_t index, uint32_t *out,
                   int *fresh)
{
    uint32_t per = em->block_size / 4;
    uint32_t sectors = em->block_size / 512;
    uint32_t *slot;
    uint32_t held;        /* a slot's value, read from its pointer block */
    uint64_t slot_at = 0; /* 0: the slot is in the inode */
    uint32_t hint = ext2_alloc_hint(em);
    uint32_t owner = (n->mode & S_IFMT_) == S_IFREG_ ? n->ino : 0;
    int level, rc;

    *fresh = 0;
    if (index < EXT2_NDIR) {
        slot = &n->block[index];
    } else {
        uint32_t span = per;
        uint32_t rest;

        index -= EXT2_NDIR;
        for (level = 1; level <= 3; level++) {
            if (index < span) {
                break;
            }
            index -= span;
            span *= per;
        }
        if (level > 3) {
            return -EFBIG;
        }
        slot = &n->block[EXT2_NDIR + level - 1];
        rest = index;
        while (level > 0) {
            uint32_t div = 1;
            uint8_t ptr[4];
            int i;

            for (i = 1; i < level; i++) {
                div *= per;
            }
            if (*slot == 0) {
                rc = map_branch(em, n, slot, slot_at, level, hint);
                if (rc != 0) {
                    return rc;
                }
                hint = *slot + 1;
            }
            slot_at = (uint64_t)*slot * em->block_size + (uint64_t)(rest / div) * 4;
            rc = ext2_read_bytes(em, READ_MAP, n->ino, slot_at, ptr, 4);
            if (rc != 0) {
                return rc;
            }
            held = ext2_le32(ptr);
            slot = &held;
            rest %= div;
            level--;
        }
    }
    if (*slot == 0) {
        uint32_t b;

        rc = ext2_alloc_block(em, hint, &b);
        if (rc != 0) {
            return rc;
        }
        ext2_node_share_group(em, n, (b - em->first_data) / em->bpg, 0);
        ext2_node_blocks_add(n, sectors);
        if (slot_at != 0) {
            rc = map_zero(em, owner, b, 0);
            if (rc == 0) {
                rc = map_point(em, owner, slot_at, b, 1);
            }
            if (rc != 0) {
                ext2_node_blocks_sub(n, sectors);
                ext2_block_unwind(em, b);
                return rc;
            }
        }
        ext2_node_slot_set(n, slot, slot_at, b);
        *fresh = 1;
    } else if (ext2_zone_check(em, n->ino, "block", *slot) != 0) {
        return -EIO;
    }
    *out = *slot;
    return 0;
}

/**
 * The `fallocate` of `vfs_ops`: ext2 keeps no block reserved ahead of its
 * data, so each hole in the range is given a block by a write of zeros, a
 * block the file has is written only past its size, and without
 * FALLOC_FL_KEEP_SIZE the size grows to the range's end; with it the range
 * stops at the size. A punched hole and any other mode are -EOPNOTSUPP, as
 * Linux's ext2 returns for every mode. A growth past the caller's
 * RLIMIT_FSIZE is -EFBIG with SIGXFSZ (`vfs_newsize_ok`), judged once the
 * mode is taken, as ext4_fallocate judges it; with FALLOC_FL_KEEP_SIZE the
 * file does not grow and the limit is not asked. The node's lock is held
 * from that check on, so that the size and the map do not change between
 * the look at a block and its write. 0, -ENODEV for a file that is not
 * regular, -EFBIG, -ENOMEM, or the errors of `ext2_write`.
 */
int ext2_fallocate(struct vfs_mount *mnt, void *handle, uint32_t mode, uint64_t offset,
                   uint64_t len)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = handle;
    uint64_t at = offset, end = offset + len;
    uint8_t *zero;
    int rc = 0;

    if (mode & ~0x01u) {
        return -EOPNOTSUPP;
    }
    if ((n->mode & S_IFMT_) != S_IFREG_) {
        return -ENODEV;
    }
    zero = kzalloc(em->block_size);
    if (!zero) {
        return -ENOMEM;
    }
    ext2_node_lock(n);
    if (!(mode & 0x01u)) {
        rc = vfs_newsize_ok(n->size, end);
    }
    if (rc == 0 && end > em->file_limit) {
        rc = ext2_past_limit(em, "fallocate", offset);
    }
    if ((mode & 0x01u) && end > n->size) {
        end = n->size;
    }
    while (at < end && rc == 0) {
        uint32_t take = em->block_size - ((uint32_t)at & (em->block_size - 1));
        uint64_t from = at;
        uint32_t b = 0;

        if (take > end - at) {
            take = (uint32_t)(end - at);
        }
        rc = ext2_block_at(em, n, (uint32_t)(at >> em->block_shift), &b);
        if (b != 0 && from < n->size) {
            from = n->size;
        }
        if (rc == 0 && from < at + take) {
            int32_t w = ext2_write(mnt, handle, zero, (uint32_t)(at + take - from), from);

            rc = w < 0 ? (int)w : 0;
        }
        at += take;
    }
    ext2_node_unlock(n);
    kfree(zero);
    return rc;
}

/* ---- the map of a file, by pointers or by extents ---- */

/**
 * The run of `n`'s blocks that begins at its block `index`, at most `most`
 * long, into `run`; a shorter one than the file has is no sign that it ends
 * there. `how` says what is done where the file has no block (EXT2_MAP_): with
 * EXT2_MAP_TAKE and EXT2_MAP_RESERVE blocks are taken and the file's map
 * changed, in the caller's handle, with `n->blocks` raised and the inode left
 * for the caller to store (`ext2_inode_store`). For blocks it took,
 * EXT2_RUN_NEW, the caller writes the whole of each, zeros where it has no
 * data, and says so by `ext2_tx_data` before its handle ends. EXT2_MAP_WRITTEN
 * is called when the run's data is on the disk.
 *
 * Whoever reads a file by its map gives zeros for a run without a block and for
 * an unwritten one, and never reads the disk there.
 *
 * The caller holds `n`'s lock, alone for any `how` but EXT2_MAP_FIND. A file
 * with pointers has no unwritten blocks, so EXT2_MAP_RESERVE and
 * EXT2_MAP_WRITTEN are -EOPNOTSUPP there. 0; -EFBIG past the map's reach;
 * -ENOSPC; -EAGAIN under a plan; or -errno.
 */
int ext2_map(struct ext2_mount *em, struct ext2_node *n, uint32_t index, uint32_t most, int how,
             struct ext2_run *run)
{
    uint32_t b, next;
    int fresh = 0, rc;

    if (how != EXT2_MAP_FIND && how != EXT2_MAP_TAKE) {
        return -EOPNOTSUPP;
    }
    if (how == EXT2_MAP_TAKE) {
        rc = ext2_map_alloc(em, n, index, &b, &fresh);
    } else {
        rc = ext2_block_at(em, n, index, &b);
    }
    if (rc != 0) {
        return rc;
    }
    run->phys = b;
    run->count = 1;
    run->state = (b == 0 ? EXT2_RUN_HOLE : 0) | (fresh ? EXT2_RUN_NEW : 0);
    while (!fresh && run->count < most && index + run->count > index) {
        if (ext2_block_at(em, n, index + run->count, &next) != 0 ||
            next != (b == 0 ? 0 : b + run->count)) {
            break;
        }
        run->count++;
    }
    return 0;
}

/**
 * Take the blocks [`from`, `to`) out of `n`'s map and release them, `to` of ~0
 * for the file's end, in handles of its own, one after the other. So the caller
 * has none open, and has noted the file as an orphan in one that ended. It
 * holds `n`'s lock, has set the size or knows the range to be inside it, and
 * has waited for data of a transaction that commits, whose commit names the
 * blocks. A file with pointers gives up blocks from its end alone, so any other
 * range is -EOPNOTSUPP there, as `fallocate` answers for a hole. 0 or -errno.
 */
int ext2_unmap(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t to)
{
    return to == 0xFFFFFFFFu ? ext2_punch(em, n, from) : -EOPNOTSUPP;
}
