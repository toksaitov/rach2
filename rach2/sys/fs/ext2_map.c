/*
 * ext2_map.c: the block map of an ext2 file: the look-up through its pointer
 * blocks, its growth, its release from the end, and fallocate; and the calls
 * that lead to the extent tree of a file that has one (ext4_extents.c).
 */

#include "ext2_internal.h"

/* ---- block mapping ---- */

/* Where the pointer to a data block of a file was found, or the walk to it
 * ended. */
struct map_slot {
    uint32_t block;   /* the pointer, or 0 */
    uint64_t slot_at; /* its byte on the volume, or 0 for one in the inode */
    int level;        /* 0 for the data block's own pointer, or the height of the
                       * pointer block that is not there */
    uint32_t left;    /* the blocks of the file from this one on whose pointers
                       * follow it there, or that are missing with it */
    ext2_blk_t hint;  /* where to look for a free block for it (`map_reach`) */
};

/** The height of the tree of pointers that block `*index` of a file's data
 * hangs in, 0 for a block the inode names and 4 past the last tree. `*index`
 * becomes its place in that tree and `*span` the blocks the tree maps. */
static int map_tree(const struct ext2_mount *em, uint32_t *index, uint32_t *span)
{
    uint32_t per = em->block_size / 4;
    int level;

    if (*index < EXT2_NDIR) {
        return 0;
    }
    *index -= EXT2_NDIR;
    *span = per;
    for (level = 1; level <= 3 && *index >= *span; level++) {
        *index -= *span;
        *span *= per;
    }
    return level;
}

/**
 * Find the pointer to block `index` of `n`'s data through the direct,
 * indirect, double and triple levels, each pointer block checked before it is
 * read, into `s`. 0; -EFBIG past the triple indirect's reach; or the read
 * primitive's -errno, with `s->left` the blocks from `index` on that the block
 * it could not read maps.
 */
static int map_look(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                    struct map_slot *s)
{
    uint32_t per = em->block_size / 4, span;

    s->slot_at = 0;
    s->level = map_tree(em, &index, &span);
    if (s->level == 0) {
        s->block = n->block[index];
        s->left = EXT2_NDIR - index;
        return 0;
    }
    if (s->level > 3) {
        return -EFBIG;
    }
    s->block = n->block[EXT2_NDIR + s->level - 1];
    s->left = span - index;
    while (s->level > 0 && s->block != 0) {
        uint8_t ptr[4];
        int rc;

        span /= per;
        s->slot_at = (uint64_t)s->block * em->block_size + (uint64_t)(index / span) * 4;
        rc = ext2_read_bytes(em, READ_MAP, n->ino, s->slot_at, ptr, 4);
        if (rc != 0) {
            return rc;
        }
        s->block = ext2_le32(ptr);
        s->level--;
        s->left = s->level > 0 ? span - index % span : per - index;
        index %= span;
    }
    return 0;
}

/** `ext2_block_at` of a file with a tree: an unwritten block is told as a hole,
 * since nobody may read what it holds. */
static int block_of_tree(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                         ext2_blk_t *out)
{
    struct ext2_run run;
    int rc = ext2_map_find(em, n, index, 1, &run);

    if (rc == 0) {
        *out = run.state & EXT2_RUN_UNWRITTEN ? 0 : run.phys;
    }
    return rc;
}

/**
 * Block `index` of `n`'s data, into `*out`: 0 for a block that reads as zeros,
 * or its number on the volume, by its pointer (`map_look`) or its extent. 0,
 * -EFBIG past the map's reach, or -EIO, with the error bit set and a record for
 * a block out of range.
 */
int ext2_block_at(struct ext2_mount *em, const struct ext2_node *n, uint32_t index, ext2_blk_t *out)
{
    struct map_slot s;
    int rc;

    if (ext4_has_tree(em, n)) {
        return block_of_tree(em, n, index, out);
    }
    rc = map_look(em, n, index, &s);
    if (rc != 0) {
        return rc;
    }
    if (s.block != 0 && ext2_zone_check(em, n->ino, "block", s.block) != 0) {
        return -EIO;
    }
    *out = s.block;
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
    uint32_t bit, g = b != 0 ? ext2_group_of(em, b, &bit) : 0, i = 0;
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

/** Clear the pointer at byte `slot_at` of a pointer block of `n`, dirtied
 * `first`. When `n` has lost its last name on a mount that writes back, the
 * removal goes to the medium before the block (WRITE_AFTER_NAMES), so that a
 * loss of power never leaves the name on a file whose pointers are gone:
 * Linux's `ext2_free_branches` clears them in memory alone and forgets the
 * block (fs/ext2/inode.c:1146-1162 in Linux 6.18.67). 0, PUNCH_STUCK when the
 * block cannot be read again for the clear on a mount that has not failed,
 * which the write funnel reported (READ_RECLAIM), or -errno. */
static int punch_clear(struct ext2_mount *em, const struct ext2_node *n, uint64_t slot_at)
{
    uint8_t zero[4] = {0, 0, 0, 0};
    int names = n->unlinked && !ext2_em_strict(em) ? WRITE_AFTER_NAMES : 0;
    int rc = ext2_write_owned(em, n->ino, slot_at, zero, 4,
                              WRITE_FIRST | WRITE_KIND(READ_RECLAIM) | names);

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
    rc = slot_at != 0 ? punch_clear(w->em, w->n, slot_at) : 0;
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
    rc = slot_at != 0 ? punch_clear(em, n, slot_at) : 0;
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
    for (i = (int)EXT2_NDIR - 1; i >= 0 && (uint32_t)i >= keep; i--) {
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
    if (ext4_has_tree(em, n)) {
        ext2_fresh_cut(em, n, keep);
        return ext4_extent_unmap(em, n, keep, 0xFFFFFFFFu);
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

/* What `ext2_blocks_lose` changes for a run of PUNCH_SMALL blocks: two pointer
 * blocks, two groups with a bitmap and a descriptor each, and the inode's
 * store. */
#define LOSE_ROOM (2 + 2 * 2 + EXT2_STORE_ROOM)

/**
 * Take the blocks of `n`, a file with pointers, from data index `index` on out
 * of it, one run of `count` or the first PUNCH_SMALL of them, so that they read
 * as zeros: the disk refused what was written there (ext2_refused.c). The
 * pointers and the blocks go in the order of `ext2_punch`. The caller holds
 * `n`'s lock or is the gate's owner, and the batch does not hold `n`. How many
 * went, or -errno.
 */
int ext2_blocks_lose(struct ext2_mount *em, struct ext2_node *n, uint32_t index, uint32_t count)
{
    uint32_t blocks[PUNCH_SMALL], i;
    struct punch_list list;
    struct ext2_tx tx;
    int rc = ext2_tx_begin(em, &tx, LOSE_ROOM, 0), err;

    if (rc != 0) {
        return rc;
    }
    list.blocks = blocks;
    list.count = 0;
    list.cap = PUNCH_SMALL;
    for (i = 0; rc == 0 && i < count && list.count < list.cap; i++) {
        struct map_slot s;

        rc = map_look(em, n, index + i, &s);
        if (rc == 0 && s.block != 0) {
            rc = s.slot_at != 0 ? punch_clear(em, n, s.slot_at) : 0;
            rc = rc == PUNCH_STUCK ? -EIO : rc;
        }
        if (rc == 0 && s.block != 0) {
            uint32_t *slot = s.slot_at != 0 ? &s.block : &n->block[index + i];

            blocks[list.count++] = s.block;
            ext2_node_slot_set(n, slot, s.slot_at, 0);
            ext2_node_blocks_sub(n, em->block_size / 512);
        }
    }
    err = ext2_inode_write(em, n, 0, WRITE_FIRST);
    err = err == 0 ? ext2_em_sync(em) : err;
    if (err == 0) {
        punch_settle(em, &list);
        err = ext2_punch_free(em, n, &list);
    }
    err = err == 0 ? ext2_em_sync(em) : err;
    ext2_tx_note(em, n, 1);
    ext2_tx_end(&tx);
    rc = rc != 0 ? rc : err;
    return rc != 0 ? rc : (int)i;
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

/** Zero block `b`, metadata of `kind` just taken for `n`, in the caller's
 * handle. 0 or -errno. */
static int map_fresh(struct ext2_mount *em, const struct ext2_node *n, uint32_t b, int kind)
{
    struct ext2_meta m;
    int rc = ext2_meta_get_node(em, kind, n, b, META_NEW, &m);

    return rc != 0 ? rc : ext2_meta_put(&m, 1);
}

/**
 * Write block `b`, just allocated in the tree of `n` for a pointer block at
 * `level` or, at 0, a data block, zeroed before anything points at it, as a
 * block of `owner`, the file or 0 for what files share. A directory's data
 * block has an empty entry over the whole of it: a stop may leave the pointer
 * with the size below it, and e2fsck reads the blocks past the size as well. On
 * a strict mount the block is written through. On a mount that writes back
 * they are written to the device now, without the disk's flush, so that
 * they are there before the pointer to the block whatever the order of
 * writing back. They take no `after` mark: a block freed and taken again
 * cannot be overwritten on the medium while an old pointer there still
 * names it, since the allocator sets no bit in a bitmap block that holds a
 * free's cleared bits not yet on the device, and writes that block first
 * (`bit_turn`), behind the pointers and inodes the free cleared
 * (`ext2_punch`), which are `first`, with the disk's flush between when one
 * of them was answered without it (bcache.h).
 *
 * On a volume with a journal the zeros of a pointer block, or of a block of a
 * directory, go in the caller's handle with the pointer to it. A file's data
 * block gets none here: its writer fills the whole of it and has the commit
 * wait for that (`ext2_map`). 0; -EROFS without a write once a write on the
 * device has failed; or -errno.
 */
static int map_zero(struct ext2_mount *em, const struct ext2_node *n, uint32_t b, int level)
{
    uint32_t owner = (n->mode & S_IFMT_) == S_IFREG_ ? n->ino : 0;
    uint64_t off = (uint64_t)b * em->block_size;
    uint64_t blk;
    uint8_t head[8];
    int rc;

    if (em->journal && level) {
        return map_fresh(em, n, b, META_POINTERS);
    }
    if (em->journal) {
        return owner ? 0 : map_fresh(em, n, b, META_DIR);
    }
    ext2_dir_blank(em, head);
    if (ext2_em_strict(em)) {
        if (level || owner) {
            return ext2_write_owned(em, owner, off, 0, em->block_size,
                                    WRITE_LEVEL(level) | WRITE_THROUGH | WRITE_FRESH);
        }
        return ext2_write_headed(em, off, head, sizeof(head), WRITE_THROUGH);
    }
    if (em->dev->flags & BLOCK_WRITE_FAILED) {
        return -EROFS;
    }
    if (level || owner) {
        rc = ext2_write_owned(em, owner, off, 0, em->block_size,
                              level ? WRITE_KIND(READ_MAP) : WRITE_FRESH);
    } else {
        rc = ext2_write_headed(em, off, head, sizeof(head), 0);
    }
    for (blk = off >> em->cache_shift;
         rc == 0 && blk <= (off + em->block_size - 1) >> em->cache_shift; blk++) {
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
 * store that cleared the mark leaves no later change unmarked. With a journal
 * the inode is left for the caller to store in the same handle. The caller
 * holds `n`'s lock. 0, or -errno.
 */
static int map_branch(struct ext2_mount *em, struct ext2_node *n, uint32_t *slot, uint64_t slot_at,
                      int level, ext2_blk_t hint)
{
    uint32_t owner = (n->mode & S_IFMT_) == S_IFREG_ ? n->ino : 0;
    uint32_t b, bit;
    int rc = ext2_alloc_block(em, hint, &b);

    if (rc != 0) {
        return rc;
    }
    ext2_node_share_group(em, n, ext2_group_of(em, b, &bit), EXT2_BLOCK_BITMAP);
    rc = map_zero(em, n, b, level);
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
    return slot_at != 0 || em->journal ? 0 : ext2_inode_store(em, n);
}

/**
 * Find the pointer to block `index` of `n`'s data as `map_look` does, making
 * each pointer block on the way that is missing (`map_branch`), into `s`, with
 * the block to look for a free one from in `s->hint`: the mount's, or the one
 * after the last block made here. 0, or the errors of `ext2_map_alloc`.
 */
static int map_reach(struct ext2_mount *em, struct ext2_node *n, uint32_t index, struct map_slot *s)
{
    uint32_t per = em->block_size / 4, span, held = 0;
    uint32_t *slot;
    int rc;

    s->hint = ext2_alloc_hint(em);
    s->slot_at = 0;
    s->level = map_tree(em, &index, &span);
    if (s->level == 0) {
        s->block = n->block[index];
        s->left = EXT2_NDIR - index;
        return 0;
    }
    if (s->level > 3) {
        return -EFBIG;
    }
    slot = &n->block[EXT2_NDIR + s->level - 1];
    while (s->level > 0) {
        uint8_t ptr[4];

        if (*slot == 0) {
            rc = ext2_node_blocks_room(em, n) == 0
                     ? -EFBIG
                     : map_branch(em, n, slot, s->slot_at, s->level, s->hint);
            if (rc != 0) {
                return rc;
            }
            s->hint = *slot + 1;
        }
        span /= per;
        s->slot_at = (uint64_t)*slot * em->block_size + (uint64_t)(index / span) * 4;
        rc = ext2_read_bytes(em, READ_MAP, n->ino, s->slot_at, ptr, 4);
        if (rc != 0) {
            return rc;
        }
        held = ext2_le32(ptr);
        slot = &held;
        s->left = per - index / span;
        index %= span;
        s->level--;
    }
    s->block = held;
    return 0;
}

/** Set the pointer of `s`, to block `index` of `n`'s data, to `b`: in the
 * inode, which the caller stores, or for one in a pointer block in `s` alone.
 */
static void map_slot_set(struct ext2_node *n, uint32_t index, struct map_slot *s, uint32_t b)
{
    if (s->slot_at == 0) {
        ext2_node_slot_set(n, &n->block[index], 0, b);
    }
    s->block = b;
}

/**
 * The block for data index `index` of `n`, a file with pointers, allocated when
 * missing, into `*out`, with `*fresh` set for a new data block. A missing
 * pointer block is allocated and its zeros written before the pointer to it
 * (`map_zero`), so that the pointer cannot reach the disk over what the block
 * held before; an inode that has that pointer is stored at once. So is a new
 * data block that a pointer block names; one the inode names directly is the
 * caller's to write, before it stores the inode. A data block's pointer is
 * written after the block is in the bitmap, and a pointer block's after the
 * block's zeros. Each pointer block is marked at its level (`WRITE_LEVEL`), so
 * that a mount that writes back keeps that order too. A directory's blocks are
 * shared, as its entries are, and a regular file's are its own. `n->blocks` and
 * the inode's own pointers change in memory, each change marking the node,
 * after a store of a new indirect pointer that cleared the mark too
 * (`ext2_node_blocks_add`, `ext2_node_slot_set`); the caller stores the inode
 * with them, and holds `n`'s lock and not `em->batch`. A block taken that a
 * failure leaves unnamed is freed again and `n->blocks` lowered, in memory and
 * with no store (`map_branch`). 0, -EFBIG past the triple indirect's reach or
 * what `i_blocks` can count, -ENOSPC, -EIO for a block out of range, reported
 * (`ext2_zone_check`), or -errno.
 */
int ext2_map_alloc(struct ext2_mount *em, struct ext2_node *n, uint32_t index, uint32_t *out,
                   int *fresh)
{
    uint32_t sectors = em->block_size / 512;
    uint32_t owner = (n->mode & S_IFMT_) == S_IFREG_ ? n->ino : 0;
    uint32_t b, bit;
    struct map_slot s;
    int rc;

    *fresh = 0;
    rc = map_reach(em, n, index, &s);
    if (rc != 0) {
        return rc;
    }
    if (s.block == 0) {
        if (ext2_node_blocks_room(em, n) == 0) {
            return -EFBIG;
        }
        rc = ext2_alloc_block(em, s.hint, &b);
        if (rc != 0) {
            return rc;
        }
        ext2_node_share_group(em, n, ext2_group_of(em, b, &bit), EXT2_BLOCK_BITMAP);
        ext2_node_blocks_add(n, sectors);
        if (s.slot_at != 0) {
            rc = map_zero(em, n, b, 0);
            if (rc == 0) {
                rc = map_point(em, owner, s.slot_at, b, 1);
            }
            if (rc != 0) {
                ext2_node_blocks_sub(n, sectors);
                ext2_block_unwind(em, b);
                return rc;
            }
        }
        map_slot_set(n, index, &s, b);
        *fresh = 1;
    } else if (ext2_zone_check(em, n->ino, "block", s.block) != 0) {
        return -EIO;
    }
    *out = s.block;
    return 0;
}

/* ---- the runs of a file with pointers ---- */

/* The pointers read or written in one step along a run. */
#define MAP_STEP 64u

/**
 * How many of the `count` pointers to `n`'s data from block `index` on, whose
 * first is `s` and which lie there one after another, are one run: each names
 * the next block of the volume, or for a hole is 0 as well. A pointer that
 * cannot be read or is out of range ends the run unreported, since the look at
 * that block itself reports it.
 */
static uint32_t map_follow(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                           const struct map_slot *s, uint32_t count)
{
    uint8_t raw[MAP_STEP * 4];
    uint32_t i, from = 0, to = 0; /* the pointers in `raw` */

    for (i = 1; i < count; i++) {
        uint32_t next;

        if (s->slot_at == 0) {
            next = n->block[index + i];
        } else {
            if (i >= to) {
                from = i;
                to = count - i < MAP_STEP ? count : i + MAP_STEP;
                if (ext2_read_bytes(em, READ_MAP, n->ino, s->slot_at + (uint64_t)from * 4, raw,
                                    (to - from) * 4) != 0) {
                    break;
                }
            }
            next = ext2_le32(raw + (i - from) * 4);
        }
        if (next != (s->block == 0 ? 0 : (ext2_blk_t)s->block + i) ||
            (next != 0 && !ext2_data_block_ok(em, next))) {
            break;
        }
    }
    return i;
}

/** `ext2_map` with EXT2_MAP_FIND, for a caller that may not change `n`. A hole
 * under a pointer block that is not there is told in one run as far as that
 * block would map, and one of a file with a tree as far as the leaf that would
 * map it. A fresh block is a written one here (`ext2_fresh_see`). */
int ext2_map_find(struct ext2_mount *em, const struct ext2_node *n, uint32_t index, uint32_t most,
                  struct ext2_run *run)
{
    struct map_slot s;
    int rc;

    if (ext4_has_tree(em, n)) {
        rc = ext4_extent_find(em, n, index, most, run);
        if (rc == 0) {
            ext2_fresh_see(n, index, run);
        }
        return rc;
    }
    rc = map_look(em, n, index, &s);
    if (rc != 0) {
        run->count = rc == -EFBIG ? 0 : s.left;
        return rc;
    }
    if (s.block != 0 && ext2_zone_check(em, n->ino, "block", s.block) != 0) {
        return -EIO;
    }
    most = most < s.left ? most : s.left;
    run->phys = s.block;
    run->state = s.block == 0 ? EXT2_RUN_HOLE : 0;
    run->count = s.level > 0 ? most : map_follow(em, n, index, &s, most);
    return 0;
}

/**
 * Add to `run`, new blocks of `n`'s data from block `index` on, up to `most`
 * more and at most MAP_STEP that follow it on the volume, or for an empty run
 * begin at the first free one after `s->hint`, and set their pointers, which
 * are missing: the first of the run is `s`, and the others lie behind it. In
 * the caller's handle on a volume with a journal. The blocks added, 0 when the
 * run cannot go on; or -errno with none added.
 */
static int map_step(struct ext2_mount *em, struct ext2_node *n, uint32_t index,
                    const struct map_slot *s, uint32_t most, struct ext2_run *run)
{
    uint8_t raw[MAP_STEP * 4];
    ext2_blk_t hint = run->count ? run->phys + run->count : s->hint;
    ext2_blk_t next = 0;
    uint32_t count, i = 0;
    int rc = ext2_alloc_run(em, hint, EXT2_ALLOC_LOW | (run->count ? EXT2_ALLOC_HERE : 0),
                            most < MAP_STEP ? most : MAP_STEP, &next);

    if (rc <= 0) {
        return rc;
    }
    count = (uint32_t)rc;
    do {
        LE32_PUT(raw + i * 4, (uint32_t)next + i);
    } while (++i < count);
    if (s->slot_at != 0) {
        rc = ext2_write_owned(em, n->ino, s->slot_at + (uint64_t)run->count * 4, raw, count * 4,
                              WRITE_LEVEL(1) | WRITE_THROUGH | WRITE_KIND(READ_MAP));
        if (rc != 0) {
            while (count > 0) {
                ext2_block_unwind(em, next + --count);
            }
            return rc;
        }
    } else {
        for (i = 0; i < count; i++) {
            ext2_node_slot_set(n, &n->block[index + run->count + i], 0, (uint32_t)next + i);
        }
    }
    ext2_node_blocks_add(n, count * (em->block_size / 512));
    run->phys = run->count ? run->phys : next;
    run->count += count;
    return (int)count;
}

/**
 * `ext2_map` with EXT2_MAP_TAKE of a file with pointers on a volume with a
 * journal, whose blocks from `index` on, `most` of them, are missing: one run
 * of new blocks, inside one pointer block and one group, so that the caller
 * knows what a call changes at most (EXT2_MAP_ROOM). Nothing is written to the
 * disk here, their contents least of all. An error after the first blocks ends
 * the run there, for the next call to meet.
 */
static int map_run(struct ext2_mount *em, struct ext2_node *n, uint32_t index, uint32_t most,
                   struct ext2_run *run)
{
    struct map_slot s;
    int rc = map_reach(em, n, index, &s);
    uint32_t room = ext2_node_blocks_room(em, n);

    run->phys = 0;
    run->count = 0;
    run->state = EXT2_RUN_NEW;
    if (rc != 0) {
        return rc;
    }
    most = most < s.left ? most : s.left;
    most = most < room ? most : room;
    if (most == 0) {
        return -EFBIG;
    }
    do {
        rc = map_step(em, n, index, &s, most - run->count, run);
    } while (rc > 0 && run->count < most);
    return run->count > 0 ? 0 : rc;
}

/* ---- the map of a file, by pointers or by extents ---- */

/**
 * The run of `n`'s blocks that begins at its block `index`, at most `most`
 * long, into `run`; a shorter one than the file has is no sign that it ends
 * there. `how` says what is done where the file has no block (EXT2_MAP_): with
 * EXT2_MAP_TAKE and EXT2_MAP_RESERVE blocks are taken and the file's map
 * changed, in the caller's handle, with `n->blocks` raised and the inode left
 * for the caller to store (`ext2_inode_store`), after an error too, which may
 * leave a new block of the map in it. For blocks it took,
 * EXT2_RUN_NEW, the caller writes the whole of each, zeros where it has no
 * data, and says so by `ext2_tx_data` before its handle ends. A directory with
 * a tree gets one block, for which its handle has the leave already, so that
 * holding it for the names fails with the journal alone. EXT2_MAP_WRITTEN
 * makes unwritten blocks written, once the run's data is on the disk, or in the
 * cache and named by `ext2_tx_data` in the same handle. It alone tells a fresh
 * block (ext2_fresh.c) as the unwritten one the volume has. One call that takes
 * or makes written changes at most EXT2_MAP_ROOM blocks beside the inode's.
 *
 * Whoever reads a file by its map gives zeros for a run without a block and for
 * an unwritten one, and never reads the disk there.
 *
 * The caller holds `n`'s lock, alone for any `how` but EXT2_MAP_FIND. A file
 * with pointers has no unwritten blocks, so EXT2_MAP_RESERVE and
 * EXT2_MAP_WRITTEN are -EOPNOTSUPP there. 0; -EFBIG past the map's reach or
 * what `i_blocks` can count; -ENOSPC; -EAGAIN under a plan, with `run->count`
 * the blocks from `index` on that the block it lacks maps, or 0 when that is
 * not known; or -errno.
 */
int ext2_map(struct ext2_mount *em, struct ext2_node *n, uint32_t index, uint32_t most, int how,
             struct ext2_run *run)
{
    uint32_t b;
    int fresh = 0, rc;

    if (ext4_has_tree(em, n)) {
        rc = ext4_extent_map(em, n, index, most, how, run);
        if (rc == 0 && how != EXT2_MAP_WRITTEN) {
            ext2_fresh_see(n, index, run);
        }
        return rc;
    }
    if (how == EXT2_MAP_FIND || (how == EXT2_MAP_TAKE && em->journal)) {
        rc = ext2_map_find(em, n, index, most, run);
        if (rc == 0 && how == EXT2_MAP_TAKE && (run->state & EXT2_RUN_HOLE)) {
            rc = map_run(em, n, index, run->count, run);
        }
        return rc;
    }
    if (how != EXT2_MAP_TAKE) {
        return -EOPNOTSUPP;
    }
    rc = ext2_map_alloc(em, n, index, &b, &fresh);
    run->phys = rc == 0 ? b : 0;
    run->count = 1;
    run->state = fresh ? EXT2_RUN_NEW : 0;
    return rc;
}

/**
 * Take the blocks [`from`, `to`) out of `n`'s map and release them, `to` of ~0
 * for the file's end, in handles of its own, one after the other. So the caller
 * has none open, and has noted the file as an orphan in one that ended. It
 * holds `n`'s lock, has set the size or knows the range to be inside it, and
 * has waited for data of a transaction that commits, whose commit names the
 * blocks. A file with pointers gives up blocks from its end alone, so any other
 * range is -EOPNOTSUPP there, as `fallocate` answers for a hole. A range inside
 * an extent may need a block for the tree. The file's fresh blocks are told to
 * the volume before a hole is made (`ext2_fresh_end`). 0; -ENOSPC; or -errno,
 * with the end of the range released as far as the handles that ended say.
 */
int ext2_unmap(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t to)
{
    int rc;

    if (to == 0xFFFFFFFFu) {
        return ext2_punch(em, n, from);
    }
    rc = ext2_fresh_end(em, n);
    if (rc != 0) {
        return rc;
    }
    return ext4_has_tree(em, n) ? ext4_extent_unmap(em, n, from, to) : -EOPNOTSUPP;
}

/* ---- fallocate ---- */

/* The modes of fallocate(2) that a file with a tree takes, one of them at most
 * or none, and the flag for a size that stays. */
#define FALLOC_KEEP_SIZE 0x01u
#define FALLOC_PUNCH     0x02u
#define FALLOC_COLLAPSE  0x08u
#define FALLOC_ZERO      0x10u
#define FALLOC_INSERT    0x20u
#define FALLOC_TREE \
    (FALLOC_KEEP_SIZE | FALLOC_PUNCH | FALLOC_COLLAPSE | FALLOC_ZERO | FALLOC_INSERT)

/** Zero the `len` bytes of `n` from `at` on, which lie in one block, in the
 * caller's handle, whose commit they go before. A block that reads as zeros
 * stays as it is, and one past the map's reach, which a size from a foreign
 * disk may lie in, is none. 0 or -errno. */
int ext2_bytes_zero(struct ext2_mount *em, struct ext2_node *n, uint64_t at, uint32_t len)
{
    uint32_t in = (uint32_t)at & (em->block_size - 1);
    struct ext2_run run;
    int rc = ext2_map(em, n, (uint32_t)(at >> em->block_shift), 1, EXT2_MAP_FIND, &run);

    if (rc != 0 || (run.state & (EXT2_RUN_HOLE | EXT2_RUN_UNWRITTEN))) {
        return rc == -EFBIG ? 0 : rc;
    }
    rc = ext2_write_owned(em, n->ino, (run.phys << em->block_shift) + in, 0, len,
                          WRITE_KIND(READ_DATA));
    return rc == 0 ? ext2_tx_data(em, n, at, len) : rc;
}

/**
 * Zero what the block that file `n` ends in has past the end, before the file
 * grows over it: the data of an append goes to the disk before the size that
 * has it, so a stop between the two leaves it there. The handle names the
 * zeros, so a commit with the larger size has them on the disk first. A volume
 * without a journal has its batch drained before the look, and the zeros are
 * listed for the file (`ext2_node_share`), whose table block then waits for
 * them; on a strict mount the barrier before the larger size has them on the
 * disk (`ext2_em_sync`). Where they stand already, as in nearly every file, it
 * costs a look at the block and no handle. The caller holds `n`'s lock and has
 * neither a handle nor `em->batch`. 0 or -errno.
 */
int ext2_tail_clear(struct ext2_mount *em, struct ext2_node *n)
{
    uint32_t in = (uint32_t)n->size & (em->block_size - 1), left = em->block_size - in, at;
    uint64_t last = n->size >> em->block_shift, off;
    struct ext2_run run;
    struct ext2_tx tx;
    struct bbuf *b;
    int rc;

    if (in == 0 || last >= 0xFFFFFFFFu) {
        return 0;
    }
    rc = em->journal ? 0 : ext2_writeback_drain(em);
    if (rc != 0) {
        return rc;
    }
    rc = ext2_map_find(em, n, (uint32_t)last, 1, &run);
    if (rc != 0 || (run.state & (EXT2_RUN_HOLE | EXT2_RUN_UNWRITTEN))) {
        return rc == -EFBIG ? 0 : rc;
    }
    off = (run.phys << em->block_shift) + in;
    b = ext2_cache_get(em, off >> em->cache_shift, 0, &rc);
    if (!b) {
        return rc;
    }
    at = (uint32_t)off & (em->cache_bytes - 1);
    while (left > 0 && b->data[at] == 0) {
        at++;
        left--;
    }
    bcache_release(b);
    if (left == 0) {
        return 0;
    }
    rc = ext2_tx_begin(em, &tx, 2, 0);
    if (rc == 0) {
        rc = ext2_bytes_zero(em, n, n->size, em->block_size - in);
        ext2_tx_end(&tx);
    }
    if (rc == 0 && !em->journal) {
        ext2_node_share(em, n, (uint32_t)(off >> em->cache_shift));
    }
    return rc;
}

/* A range of the file `n`, which has a tree, under its lock. */
struct file_range {
    struct ext2_mount *em;
    struct ext2_node *n;
    uint64_t at, end;     /* its bytes */
    uint32_t first, last; /* the blocks that lie in it whole are [first, last) */
    uint32_t to;          /* the block after the last it has a byte of */
    uint64_t grow;        /* the size to come, or 0 for one that stays */
};

/** Give the blocks [`from`, `to`) of the range's file, as `how` says
 * (EXT2_MAP_RESERVE or EXT4_MAP_ZERO), storage that reads as zeros, one run in
 * a handle. A size to come grows with each run, in its handle, as on Linux, so
 * that a stop between two leaves no block, and no leaf of the tree, behind the
 * end. 0; -EINTR for a killed caller; -EROFS; or -errno. */
static int range_take(const struct file_range *r, uint32_t from, uint32_t to, int how)
{
    int rc = 0, err, tries = 0;

    while (rc == 0 && from < to) {
        struct ext2_run run;
        struct ext2_tx tx;

        if (r->n->fenced || !ext2_admits(r->em) || ext2_write_killed()) {
            return r->n->fenced ? -EIO : !ext2_admits(r->em) ? -EROFS : -EINTR;
        }
        rc = ext2_tx_begin(r->em, &tx, EXT2_MAP_ROOM + 2, 0);
        if (rc != 0) {
            return rc;
        }
        rc = r->grow != 0 ? ext2_large_ready(r->em, r->n, r->grow) : 0;
        rc = rc == 0 ? ext4_extent_map(r->em, r->n, from, to - from, how, &run) : rc;
        if (rc == 0) {
            uint64_t size;

            from += run.count;
            size = (uint64_t)from << r->em->block_shift;
            size = size < r->grow ? size : r->grow;
            if (size > r->n->size) {
                ext2_node_size_set(r->n, size);
            }
        }
        err = r->n->fenced ? 0 : ext2_inode_store(r->em, r->n);
        ext2_tx_note(r->em, r->n, 1);
        ext2_tx_end(&tx);
        rc = rc != 0 ? rc : err;
        rc = ext2_space_again(r->em, rc, &tries) ? 0 : rc;
        ext2_em_balance(r->em);
        sched_service_point();
    }
    return rc;
}

/** Take the blocks that lie whole in the range out of the file. A hole inside
 * an extent may need a block for the tree, which a commit may give back. 0 or
 * -errno. */
static int range_drop(const struct file_range *r)
{
    int rc = 0, tries = 0;

    if (r->first < r->last) {
        do {
            rc = ext4_extent_unmap(r->em, r->n, r->first, r->last);
        } while (ext2_space_again(r->em, rc, &tries));
    }
    return rc;
}

/** Zero what the range has of blocks that do not lie in it whole, in the
 * caller's handle. 0 or -errno. */
static int range_edges(const struct file_range *r)
{
    uint64_t first = (uint64_t)r->first << r->em->block_shift;
    uint64_t last = (uint64_t)r->last << r->em->block_shift;
    int rc = 0;

    if (first > last) { /* the range lies in one block */
        return ext2_bytes_zero(r->em, r->n, r->at, (uint32_t)(r->end - r->at));
    }
    if (r->at < first) {
        rc = ext2_bytes_zero(r->em, r->n, r->at, (uint32_t)(first - r->at));
    }
    if (rc == 0 && last < r->end) {
        rc = ext2_bytes_zero(r->em, r->n, last, (uint32_t)(r->end - last));
    }
    return rc;
}

/** End a change of the range that gave `rc` with a handle of its own, the last:
 * the edges zeroed with `edges`, and the times. 0, `rc` or -errno. */
static int range_end(const struct file_range *r, int edges, int rc)
{
    struct ext2_tx tx;
    int err;

    if (r->n->fenced) {
        return rc;
    }
    err = ext2_tx_begin(r->em, &tx, 2, 0);
    if (err != 0) {
        return rc != 0 ? rc : err;
    }
    rc = rc == 0 && edges ? range_edges(r) : rc;
    ext2_stamp(r->n, T_MTIME | T_CTIME);
    err = ext2_inode_store(r->em, r->n);
    ext2_tx_note(r->em, r->n, 1);
    ext2_tx_end(&tx);
    return rc != 0 ? rc : err;
}

/** `fallocate` with no mode, or with FALLOC_FL_ZERO_RANGE for `zero`: the range
 * has storage, and with `zero` reads as zeros. The size grows as far as there
 * was room, as on Linux. 0 or -errno. */
static int range_fill(const struct file_range *r, int zero)
{
    uint32_t begin = (uint32_t)(r->at >> r->em->block_shift);
    int rc = 0;

    if (!zero || r->first != begin || r->last != r->to) {
        rc = range_take(r, begin, r->to, EXT2_MAP_RESERVE);
    }
    if (zero && rc == 0) {
        rc = range_take(r, r->first, r->last, EXT4_MAP_ZERO);
    }
    return range_end(r, zero, rc);
}

/** `fallocate` with FALLOC_FL_PUNCH_HOLE: the range reads as zeros and has no
 * block that lies in it whole. What the file has past its end stays, but for
 * the block its end is in. 0 or -errno. */
static int range_punch(struct file_range *r)
{
    uint32_t size_to = (uint32_t)((r->n->size + r->em->block_size - 1) >> r->em->block_shift);

    if (r->at >= r->n->size) {
        return 0;
    }
    if (r->end > r->n->size) {
        r->last = r->to = size_to;
        r->end = (uint64_t)size_to << r->em->block_shift;
    }
    return range_end(r, 1, range_drop(r));
}

/** `fallocate` with FALLOC_FL_COLLAPSE_RANGE: what is behind the range takes
 * its place, and the file ends so much earlier. 0; -EINVAL for a range not of
 * whole blocks or one that reaches the end; or -errno. */
static int range_collapse(const struct file_range *r)
{
    int rc, tries = 0;

    if ((((uint32_t)r->at | (uint32_t)r->end) & (r->em->block_size - 1)) != 0 ||
        r->end >= r->n->size) {
        return -EINVAL;
    }
    do {
        rc = ext4_extent_collapse(r->em, r->n, r->first, r->last);
    } while (ext2_space_again(r->em, rc, &tries));
    return rc;
}

/** `fallocate` with FALLOC_FL_INSERT_RANGE: a hole as long as the range is put
 * before what the file has at its place. 0; -EINVAL for a range not of whole
 * blocks or one that begins at the end or past it; -EFBIG; or -errno. */
static int range_insert(const struct file_range *r)
{
    uint64_t by = r->end - r->at, limit = ext2_size_limit(r->em, r->n);
    int rc, tries = 0;

    if ((((uint32_t)r->at | (uint32_t)r->end) & (r->em->block_size - 1)) != 0) {
        return -EINVAL;
    }
    if (r->n->size > limit || by > limit - r->n->size) {
        return -EFBIG;
    }
    if (r->at >= r->n->size) {
        return -EINVAL;
    }
    rc = vfs_newsize_ok(r->n->size, r->n->size + by);
    if (rc != 0) {
        return rc;
    }
    do {
        rc = ext4_extent_shift(r->em, r->n, r->first, r->last - r->first, 0);
    } while (ext2_space_again(r->em, rc, &tries));
    return rc;
}

/** `ext2_fallocate` of a file with a tree, as Linux's `ext4_fallocate`, under
 * its lock. 0 or -errno. */
static int fallocate_tree(struct ext2_mount *em, struct ext2_node *n, uint32_t mode,
                          uint64_t offset, uint64_t len)
{
    uint32_t mask = em->block_size - 1, kind = mode & ~FALLOC_KEEP_SIZE;
    struct file_range r;
    int rc;

    r.em = em;
    r.n = n;
    r.at = offset;
    r.end = offset + len;
    if (n->fenced || r.end > ext2_size_limit(em, n)) {
        return n->fenced ? -EIO : ext2_past_limit(em, n, "fallocate", offset);
    }
    r.first = (uint32_t)((r.at + mask) >> em->block_shift);
    r.last = (uint32_t)(r.end >> em->block_shift);
    r.to = (uint32_t)((r.end + mask) >> em->block_shift);
    r.grow = 0;
    rc = ext2_assert_writable(em->mnt, em);
    rc = rc == 0 ? ext2_fresh_end(em, n) : rc;
    if (rc == 0 && (kind == 0 || kind == FALLOC_ZERO)) {
        r.grow = !(mode & FALLOC_KEEP_SIZE) && r.end > n->size ? r.end : 0;
        rc = r.grow != 0 ? vfs_newsize_ok(n->size, r.end) : 0;
        rc = rc == 0 ? ext2_cut_finish(em, n, 0) : rc;
        rc = rc == 0 && r.grow != 0 ? ext2_tail_clear(em, n) : rc;
        rc = rc == 0 ? range_fill(&r, kind == FALLOC_ZERO) : rc;
    } else if (rc == 0) {
        rc = kind == FALLOC_PUNCH      ? range_punch(&r)
             : kind == FALLOC_COLLAPSE ? range_collapse(&r)
                                       : range_insert(&r);
    }
    n->data_changes++;
    if (rc == 0 && ext2_em_strict(em)) {
        rc = ext2_node_commit_strict(em, n);
    }
    return rc;
}

/**
 * The `fallocate` of `vfs_ops`. A file with a tree of extents has each mode of
 * Linux's ext4: blocks ahead of their data, also past the size, a punched hole,
 * a range zeroed, collapsed or inserted (`fallocate_tree`). Its fresh blocks
 * are told to the volume first (`ext2_fresh_end`), so that no other unwritten
 * block comes to stand in an extent of theirs.
 *
 * A file with pointers has no block reserved ahead of its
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

    if (mode & ~(ext4_has_tree(em, n) ? FALLOC_TREE : FALLOC_KEEP_SIZE)) {
        return -EOPNOTSUPP;
    }
    if ((n->mode & S_IFMT_) != S_IFREG_) {
        return -ENODEV;
    }
    if (ext4_has_tree(em, n)) {
        ext2_node_lock(n);
        rc = fallocate_tree(em, n, mode, offset, len);
        ext2_node_unlock(n);
        return rc;
    }
    zero = kzalloc(em->block_size);
    if (!zero) {
        return -ENOMEM;
    }
    ext2_node_lock(n);
    if (!(mode & FALLOC_KEEP_SIZE)) {
        rc = vfs_newsize_ok(n->size, end);
    }
    if (rc == 0 && end > ext2_size_limit(em, n)) {
        rc = ext2_past_limit(em, n, "fallocate", offset);
    }
    if ((mode & FALLOC_KEEP_SIZE) && end > n->size) {
        end = n->size;
    }
    while (at < end && rc == 0) {
        uint32_t take = em->block_size - ((uint32_t)at & (em->block_size - 1));
        uint64_t from = at;
        ext2_blk_t b = 0;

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
