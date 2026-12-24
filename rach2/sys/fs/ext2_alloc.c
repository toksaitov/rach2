/*
 * ext2_alloc.c: ext2's allocators: the block and inode bitmaps, the group
 * descriptors and the free counts that change with them.
 */

#include "ext2_internal.h"

/** Write the primary descriptor of group `g` in the way `how` says; the
 * backup tables are not written. The caller holds the group's lock, so that
 * no other change of its 32 bytes comes between their copy and their
 * write. 0, or -errno. */
static int gd_write(struct ext2_mount *em, uint32_t g, int how)
{
    uint64_t at = (uint64_t)(em->first_data + 1) * em->block_size + (uint64_t)g * 32;

    ext2_assert_group_locked(em, g);
    return ext2_write_bytes(em, at, em->gd + g * 32, 32, how | WRITE_KIND(READ_DESC));
}

/** The block of the cache that holds group `g`'s descriptor. */
static uint32_t gd_cache_block(const struct ext2_mount *em, uint32_t g)
{
    return (uint32_t)(((uint64_t)(em->first_data + 1) * em->block_size + (uint64_t)g * 32) >>
                      BCACHE_BLOCK_SHIFT);
}

/**
 * `gd_write` with WRITE_THROUGH. While the batch holds blocks the descriptor
 * counts them taken and the cache's bitmap does not yet show them: a stop
 * then leaves a free count below the bitmap's, which the mount's check
 * recounts and e2fsck repairs.
 */
int ext2_gd_store(struct ext2_mount *em, uint32_t g)
{
    return gd_write(em, g, WRITE_THROUGH);
}

/** The first clear bit of `bits`, the bytes of a block, at or after `from` and
 * before `count`, or `count` when every one is set. Words with every bit set
 * are passed over whole, as Linux's `find_next_zero_bit` does. */
static uint32_t first_clear(const uint8_t *bits, uint32_t from, uint32_t count)
{
    uint32_t i = from;

    while (i < count) {
        if (i % 32 == 0 && ext2_le32(bits + i / 8) == 0xFFFFFFFFu) {
            i += 32;
        } else if ((bits[i / 8] >> (i % 8)) & 1u) {
            i++;
        } else {
            return i;
        }
    }
    return count;
}

/**
 * The first clear bit at or after `from` and before `count` of the bitmap
 * in block `bitmap_block`, into `*out`, or `count` when every one is set. The
 * bitmap is searched in the cache's buffer, as Linux's `ext2_new_inode`
 * searches it, when that can be shared (`ext2_block_share`), and otherwise
 * read 64 bytes at a time. The caller holds the group's lock. 0, or the errors
 * of the read primitive, a failed read reported (READ_BITMAP).
 */
static int bits_first_clear(struct ext2_mount *em, uint32_t bitmap_block, uint32_t from,
                            uint32_t count, uint32_t *out)
{
    uint8_t chunk[64];
    const uint8_t *bits;
    struct bbuf *buf = ext2_block_share(em, READ_BITMAP, bitmap_block, &bits);
    uint32_t i = from;

    if (buf) {
        *out = first_clear(bits, from, count);
        bcache_unshare(buf);
        return 0;
    }
    while (i < count) {
        uint32_t first = i / 8;
        uint32_t take = (count - 1) / 8 - first + 1;
        int rc;

        if (take > sizeof(chunk)) {
            take = sizeof(chunk);
        }
        rc = ext2_read_bytes(em, READ_BITMAP, 0, (uint64_t)bitmap_block * em->block_size + first,
                             chunk, take);
        if (rc != 0) {
            return rc;
        }
        for (; i < count && i / 8 < first + take; i++) {
            uint8_t b = chunk[i / 8 - first];

            if (b == 0xFFu) {
                i |= 7u;
            } else if (!((b >> (i % 8)) & 1u)) {
                *out = i;
                return 0;
            }
        }
    }
    *out = count;
    return 0;
}

/** Whether bits `from` to before `to` of the bitmap in block `bitmap_block`
 * are all set: 1 or 0, or the errors of `bits_first_clear`. */
static int bits_set(struct ext2_mount *em, uint32_t bitmap_block, uint32_t from, uint32_t to)
{
    uint32_t clear;
    int rc = bits_first_clear(em, bitmap_block, from, to, &clear);

    return rc != 0 ? rc : clear >= to;
}

/**
 * Check group `g`'s block bitmap once a mount, at its first read, as Linux's
 * `read_block_bitmap` checks one it reads (fs/ext2/balloc.c:85-120): it must
 * mark used the group's block bitmap, inode bitmap and inode table. One
 * that does not is logged as `ext2: group G: block bitmap B does not mark
 * the group's tables used`, reported to the mount's policy
 * (`ext2_mark_error`), and used still, as Linux goes on with it
 * (fs/ext2/balloc.c:155-163); the allocators refuse a block of those tables
 * all the same (`ext2_block_refused`). The group's byte after the
 * descriptors (`em->gd`) records the check once it has read the bits; one
 * read that fails is checked again at the next. The caller holds the
 * group's lock and no buffer. 0, or the errors of the read primitive.
 */
static int bitmap_check(struct ext2_mount *em, uint32_t g)
{
    uint8_t *done = em->gd + em->groups * 32 + g;
    const uint8_t *gd = em->gd + g * 32;
    uint32_t base = em->first_data + g * em->bpg;
    uint32_t bitmap = ext2_le32(gd + 0), table = ext2_le32(gd + 8) - base;
    int rc;

    if (*done) {
        return 0;
    }
    rc = bits_set(em, bitmap, bitmap - base, bitmap - base + 1);
    if (rc == 1) {
        rc = bits_set(em, bitmap, ext2_le32(gd + 4) - base, ext2_le32(gd + 4) - base + 1);
    }
    if (rc == 1) {
        rc = bits_set(em, bitmap, table, table + ext2_inode_table_blocks(em));
    }
    if (rc < 0) {
        return rc;
    }
    *done = 1;
    if (rc == 0) {
        klog(KLOG_WARN, "ext2", "group %d: block bitmap %d does not mark the group's tables used",
             (int)g, (int)bitmap);
        ext2_mark_error(em);
    }
    return 0;
}

/**
 * The bitmap of group `g` that `which` names, EXT2_BLOCK_BITMAP or
 * EXT2_INODE_BITMAP, into `*block`, once a block bitmap has passed its check
 * (`bitmap_check`). 0, or the errors of that check. The caller holds the
 * group's lock.
 */
static int bitmap_of(struct ext2_mount *em, uint32_t g, int which, uint32_t *block)
{
    *block = ext2_le32(em->gd + g * 32 + which);
    return which == EXT2_BLOCK_BITMAP ? bitmap_check(em, g) : 0;
}

/**
 * The first clear bit at or after `from` and before `count` of group `g`'s
 * bitmap that `which` names (`bitmap_of`), into `*out`, or `count` when
 * every one is set (`bits_first_clear`). 0, or the errors of the read
 * primitive. The caller holds the group's lock.
 */
int ext2_bit_first_clear(struct ext2_mount *em, uint32_t g, int which, uint32_t from,
                         uint32_t count, uint32_t *out)
{
    uint32_t bitmap;
    int rc = bitmap_of(em, g, which, &bitmap);

    return rc != 0 ? rc : bits_first_clear(em, bitmap, from, count, out);
}

/** Set bit `index` of group `g`'s bitmap that `which` names (`bitmap_of`)
 * to `value`, written in the way `how` says; 0, 1 with nothing written when
 * a bit to clear is clear already, which only damage gives and the caller
 * reports, or the errors of the read primitive (READ_BITMAP). The caller
 * holds the group's lock, so that no other change of the byte comes between
 * its read and its write. */
static int bit_write(struct ext2_mount *em, uint32_t g, int which, uint32_t index, int value,
                     int how)
{
    uint32_t bitmap;
    uint64_t at;
    uint8_t byte;
    int rc = bitmap_of(em, g, which, &bitmap);

    if (rc != 0) {
        return rc;
    }
    at = (uint64_t)bitmap * em->block_size + index / 8;
    rc = ext2_read_bytes(em, READ_BITMAP, 0, at, &byte, 1);
    if (rc != 0) {
        return rc;
    }
    if (!value && !(byte & (1u << (index % 8)))) {
        return 1;
    }
    if (value) {
        byte = (uint8_t)(byte | (1u << (index % 8)));
    } else {
        byte = (uint8_t)(byte & ~(1u << (index % 8)));
    }
    return ext2_write_bytes(em, at, &byte, 1, how | WRITE_KIND(READ_BITMAP));
}

/** `bit_write` with WRITE_THROUGH. */
static int bit_put(struct ext2_mount *em, uint32_t g, int which, uint32_t index, int value)
{
    return bit_write(em, g, which, index, value, WRITE_THROUGH);
}

/**
 * Clear bit `index` of group `g`'s bitmap that `which` names, for a free, as
 * `bit_write` does in the way `how` says: 0, 1 when the bit was clear
 * already, or 2 when the bitmap could not be read again after the free's
 * look at it (`bitmap_reclaim`), by the read of the byte or by the write's
 * own (`ext2_write_owned`), each of which reported it (READ_BITMAP): what
 * the bit covers stays taken and the free goes on, as one whose look found
 * the bitmap unread does, as Linux's `ext2_free_blocks` keeps its bitmap's
 * buffer through the free (fs/ext2/balloc.c:521) and so meets no second
 * read. A failed device is -errno. The caller holds the group's lock.
 */
static int bit_clear(struct ext2_mount *em, uint32_t g, int which, uint32_t index, int how)
{
    int rc = bit_write(em, g, which, index, 0, how);

    return rc == -EIO && !ext2_failed(em) ? 2 : rc;
}

/** Write group `g`'s descriptor for a free, as `gd_write` does in the way
 * `how` says: a descriptor block that cannot be read again, which the write
 * reported (READ_DESC), leaves the count raised in memory, which the group's
 * next write takes to the disk, and is no failure of the free. 0, or the
 * -errno of a failed device. The caller holds the group's lock. */
static int gd_write_freed(struct ext2_mount *em, uint32_t g, int how)
{
    int rc = gd_write(em, g, how);

    return rc == -EIO && !ext2_failed(em) ? 0 : rc;
}

/** Whether group `g`'s bitmap that `which` names cannot be read, for a free,
 * which then leaves what it would clear taken: 1 once the reclaim reader has
 * reported it (`ext2_read_reclaim`), and 0 otherwise. The caller holds the
 * group's lock. */
static int bitmap_reclaim(struct ext2_mount *em, uint32_t g, int which)
{
    uint32_t bitmap;
    uint8_t byte;
    int rc = bitmap_of(em, g, which, &bitmap);

    if (rc == 0) {
        rc = ext2_read_reclaim(em, READ_BITMAP, 0, (uint64_t)bitmap * em->block_size, &byte, 1);
    }
    return rc != 0;
}

/** The cache block of group `g`'s bitmap that `which` names that holds bit
 * `index`. */
static uint32_t bitmap_cache_block(struct ext2_mount *em, uint32_t g, int which, uint32_t index)
{
    uint64_t at = (uint64_t)ext2_le32(em->gd + g * 32 + which) * em->block_size;

    return (uint32_t)((at + index / 8) >> BCACHE_BLOCK_SHIFT);
}

/**
 * The cache block of group `g`'s bitmap that `which` names, EXT2_BLOCK_BITMAP
 * or EXT2_INODE_BITMAP, that holds bit `index`, when a change of that bit to
 * `value` must wait for the block's write, and 0 when it may be made now.
 *
 * A free's cleared bit goes `after` what named the inode or block, the zeroed
 * inode or the cleared pointer, which are `first`, so that nothing on the disk
 * names an inode or a block whose bit is clear, and has no place once the
 * medium has that inode or pointer (`ext2_late_settled`); an allocation's set
 * bit goes before what names the new inode or block, the inode table block,
 * which the cache writes after every shared block dirtied before it but an
 * `after` one (`bcache_sync_last`), or a file's pointer block, which waits for
 * those shared blocks too (`bcache_dirty_pointer`). One block holds both, and
 * the cache keeps one image of it, so a bitmap with a set bit not yet on the
 * device cannot be marked `after`, and one marked `after` cannot take a set
 * bit: what names the new one would go before it. So under the group's lock,
 * which alone changes its bitmaps, a dirty bitmap holds sets and clears with
 * no place, or clears alone, `after`, and a set in the second, or an `after`
 * clear in the first, waits until the block is written, by
 * `bcache_sync_block`, which writes an `after` behind the `first` blocks it
 * follows. The mount keeps most frees until the medium has what they follow
 * (`late_keep`), so that few bitmaps hold an `after` clear. The file-write
 * batch's drain keeps the same rule when it copies its image of a block bitmap
 * into the cache (`ext2_bitmap_turn`). A strict mount writes each change
 * through, in order, and never waits here. The caller holds the group's lock.
 */
static uint32_t bit_turn(struct ext2_mount *em, uint32_t g, int which, uint32_t index, int value)
{
    uint32_t blk = bitmap_cache_block(em, g, which, index);
    int order;

    if (ext2_em_strict(em)) {
        return 0;
    }
    order = bcache_order(em->dev, blk);
    if (order == -1 || order == (value ? 0 : BCACHE_ORDER_AFTER)) {
        return 0;
    }
    return blk;
}

/**
 * Take group `g`'s lock for a change of its bitmap that `which` names at bit
 * `index` to `value`, once the bitmap's block holds no change of the other
 * kind (`bit_turn`): such a block is written first, with the lock let go,
 * and looked at again. The caller holds no group's lock. 0 with the lock
 * taken, or the -errno of the write without it.
 */
static int bit_lock(struct ext2_mount *em, uint32_t g, int which, uint32_t index, int value)
{
    uint32_t turn;
    int rc;

    ext2_group_lock(em, g);
    while ((turn = bit_turn(em, g, which, index, value)) != 0) {
        ext2_group_unlock(em, g);
        rc = bcache_sync_block(em->dev, turn);
        if (rc != 0) {
            return rc;
        }
        ext2_group_lock(em, g);
    }
    return 0;
}

/**
 * Write group `g`'s block bitmap's block first when it holds a free's
 * cleared bits and the file-write batch's drain is about to copy into it
 * its image, which has set bits (`bit_turn`), and take the group's lock,
 * which the caller holds until the copy is in the cache. A strict mount
 * syncs each stage of the drain and never waits here. The caller holds
 * `em->batch` and no group's lock. 0 with the lock held, or the -errno of
 * the write without it.
 */
int ext2_bitmap_turn(struct ext2_mount *em, uint32_t g)
{
    return bit_lock(em, g, EXT2_BLOCK_BITMAP, 0, 1);
}

/** Whether the caller may take the blocks the superblock reserves: a
 * process holding CAP_SYS_RESOURCE, as Linux's ext2_has_free_blocks asks. */
int ext2_may_use_reserved(void)
{
    return current_proc && proc_capable(current_proc, CAP_SYS_RESOURCE);
}

/**
 * Refuse block `b`, bit `bit` of group `g`'s block bitmap, which that
 * bitmap calls free, when it may not hold data (`ext2_data_block_ok`): a
 * superblock, a descriptor table, a bitmap or an inode table, as Linux's
 * `ext2_new_blocks` refuses a block in the system zone
 * (fs/ext2/balloc.c:1377-1392). The bit is set, so that no search offers
 * the block again, the counts are left as they are, and the fault is
 * logged and reported (`ext2_mark_error`). 1 when the block was refused, 0
 * when it may hold data, or the bit's -errno. The caller holds the lock of
 * the bitmap's group and no buffer.
 */
int ext2_block_refused(struct ext2_mount *em, uint32_t g, uint32_t bit)
{
    uint32_t b = em->first_data + g * em->bpg + bit;
    int rc;

    if (ext2_data_block_ok(em, b)) {
        return 0;
    }
    rc = bit_put(em, g, EXT2_BLOCK_BITMAP, bit, 1);
    if (rc != 0) {
        return rc;
    }
    klog(KLOG_WARN, "ext2", "block %d is free in its bitmap but holds the volume's tables", (int)b);
    ext2_mark_error(em);
    return 1;
}

/**
 * Take the first free block of group `g` at or after bit `from` and before
 * bit `count` of its block bitmap, into `*bit`: the bit set, the
 * group's count lowered and written, and the free count lowered with the
 * hint after it. A clear bit on a block that may not hold data is refused
 * (`ext2_block_refused`) and the search goes on past it, unless the fault
 * stopped the mount's allocations (`ext2_allocates`), which is asked again
 * before the bit is set, since the bitmap's check (`bitmap_check`) may have
 * stopped them and found a block all the same. -ENOSPC when the group has
 * none, -EROFS, 1 with nothing taken and the bitmap's cache block in
 * `*turn` when the bit must wait for that block's write (`bit_turn`), or
 * -errno. The caller holds the group's lock.
 */
static int group_take_block(struct ext2_mount *em, uint32_t g, uint32_t from, uint32_t count,
                            uint32_t *bit, uint32_t *turn)
{
    uint8_t *gd = em->gd + g * 32;
    uint32_t i;
    int rc;

    if (ext2_le16(gd + 12) == 0) {
        return -ENOSPC;
    }
    for (;;) {
        rc = ext2_bit_first_clear(em, g, EXT2_BLOCK_BITMAP, from, count, &i);
        if (rc != 0) {
            return rc;
        }
        if (i >= count) {
            return -ENOSPC;
        }
        rc = ext2_block_refused(em, g, i);
        if (rc == 0) {
            break;
        }
        if (rc < 0) {
            return rc;
        }
        if (!ext2_allocates(em)) {
            return -EROFS;
        }
        from = i + 1;
    }
    if (!ext2_allocates(em)) {
        return -EROFS;
    }
    *turn = bit_turn(em, g, EXT2_BLOCK_BITMAP, i, 1);
    if (*turn != 0) {
        return 1;
    }
    rc = bit_put(em, g, EXT2_BLOCK_BITMAP, i, 1);
    if (rc != 0) {
        return rc;
    }
    LE16_PUT(gd + 12, ext2_le16(gd + 12) - 1);
    rc = ext2_gd_store(em, g);
    if (rc != 0) {
        return rc;
    }
    ext2_count_blocks(em, -1, em->first_data + g * em->bpg + i + 1);
    *bit = i;
    return 0;
}

/**
 * Allocate one block into `*out`, first-fit from `hint`: every group from
 * the hint's on, wrapping, and last the part of the hint's group before the
 * hint. The bit is set and the group's count lowered before the block is
 * returned, so that no pointer ever names a free block, and the block after
 * it becomes the mount's hint. 0, -ENOSPC when none is free or only the
 * reserved blocks are and the caller is not privileged, -EROFS once a fault
 * stopped the mount's allocations (`ext2_allocates`), or -errno. Each
 * group is searched and changed under its lock, one at a time, as Linux's
 * `ext2_new_blocks` sets a bit under `sb_bgl_lock`; the free count read
 * first is a hint, as Linux's counter is. Under a plan (`ext2_volume_get`) a
 * bitmap the cache lacks is -EAGAIN, met before the first change, since
 * every read of the search and of the chosen bit's byte comes before its
 * write. A bitmap holding a free's cleared bits not yet on the device is
 * written first, with no lock held, and the group searched again
 * (`bit_turn`), so that what names the new block waits for its bit. The
 * caller holds no group's lock.
 */
static int block_alloc(struct ext2_mount *em, uint32_t hint, uint32_t *out)
{
    uint32_t g0, g, tried, turn = 0;
    uint32_t start_in;
    uint64_t free;

    if (!ext2_allocates(em)) {
        return -EROFS;
    }
    free = ext2_free_blocks(em);
    if (free == 0 || (!ext2_may_use_reserved() && free <= em->r_blocks)) {
        return -ENOSPC;
    }
    if (hint < em->first_data || hint >= em->blocks) {
        hint = em->first_data;
    }
    g0 = (hint - em->first_data) / em->bpg;
    start_in = (hint - em->first_data) % em->bpg;
    for (tried = 0; tried <= em->groups;) {
        uint32_t i, count, base, from;
        uint8_t *gd;
        int rc;

        g = (g0 + tried) % em->groups;
        gd = em->gd + g * 32;
        base = em->first_data + g * em->bpg;
        count = em->blocks - base < em->bpg ? em->blocks - base : em->bpg;
        from = tried == 0 ? start_in : 0;
        if (tried == em->groups) {
            count = start_in < count ? start_in : count;
        }
        if (ext2_le16(gd + 12) == 0) {
            tried++;
            continue;
        }
        ext2_group_lock(em, g);
        rc = group_take_block(em, g, from, count, &i, &turn);
        ext2_group_unlock(em, g);
        if (rc == 0) {
            *out = base + i;
            return 0;
        }
        if (rc == 1) {
            rc = bcache_sync_block(em->dev, turn);
            if (rc != 0) {
                return rc;
            }
            continue;
        }
        if (rc != -ENOSPC) {
            return rc;
        }
        tried++;
    }
    return -ENOSPC;
}

/** Report a free of block `b` that only damage asks for, as Linux's
 * `ext2_free_blocks` reports one to `ext2_error` (fs/ext2/balloc.c:498-547):
 * a block outside the data zone, or one whose bit is clear already with
 * `cleared`. Logged and reported to the mount's policy (`ext2_mark_error`);
 * the caller frees nothing and counts nothing for it. The caller holds no
 * buffer. */
static void block_free_refused(struct ext2_mount *em, uint32_t b, int cleared)
{
    if (cleared) {
        klog(KLOG_WARN, "ext2", "free of block %d, whose bit is clear", (int)b);
    } else {
        klog(KLOG_WARN, "ext2", "free of block %d, which is out of range", (int)b);
    }
    ext2_mark_error(em);
}

/**
 * Free block `b`: its bit cleared and its group's count raised, under the
 * group's lock, which the caller may hold already, written through on a
 * strict mount and on one that writes back dirtied `after`, so that they
 * reach the device after the inode or pointer that named the block, which
 * the caller cleared `first` or wrote. A bitmap holding a set bit not yet
 * on the device is written first (`bit_turn`), with no lock held, by this
 * call when the caller holds no group's lock (`bit_lock`) and by a caller
 * that holds it before it took it (`ext2_attr_release`). A block that may
 * not hold data, or whose bit is clear already, is refused
 * (`block_free_refused`), and one whose bitmap cannot be read, at the look
 * or again at the clear, left taken (`bitmap_reclaim`, `bit_clear`), the
 * read reported. 0, -EIO for a block out of range, or the -errno of a
 * failed device.
 */
static int block_free(struct ext2_mount *em, uint32_t b)
{
    int how = ext2_em_strict(em) ? WRITE_THROUGH : WRITE_AFTER;
    uint32_t g, i;
    uint8_t *gd;
    int rc;

    if (!ext2_data_block_ok(em, b)) {
        block_free_refused(em, b, 0);
        return -EIO;
    }
    g = (b - em->first_data) / em->bpg;
    i = (b - em->first_data) % em->bpg;
    gd = em->gd + g * 32;
    if (ext2_group_held(em, g)) {
        ext2_group_lock(em, g);
    } else {
        rc = bit_lock(em, g, EXT2_BLOCK_BITMAP, i, 0);
        if (rc != 0) {
            return rc;
        }
    }
    if (bitmap_reclaim(em, g, EXT2_BLOCK_BITMAP)) {
        ext2_group_unlock(em, g);
        return 0;
    }
    rc = bit_clear(em, g, EXT2_BLOCK_BITMAP, i, how);
    if (rc > 0) {
        if (rc == 1) {
            block_free_refused(em, b, 1);
        }
        ext2_group_unlock(em, g);
        return 0;
    }
    if (rc == 0) {
        LE16_PUT(gd + 12, ext2_le16(gd + 12) + 1);
        rc = gd_write_freed(em, g, how);
    }
    if (rc == 0) {
        ext2_count_blocks(em, 1, 0);
    }
    ext2_group_unlock(em, g);
    return rc;
}

/** The kept frees of `em` (`ext2_late_free`) whose bits the bitmaps that
 * `which` names hold. */
static struct ext2_late *late_of(struct ext2_mount *em, int which)
{
    return which == EXT2_INODE_BITMAP ? &em->late_inodes : &em->late_blocks;
}

/** Add to `l`, whose ring has room, the free of `at`, kept at the count of
 * marks `mark`. The caller holds the mount's `count_lock`. */
static void late_push(struct ext2_late *l, uint32_t at, uint64_t mark)
{
    struct ext2_kept *k = &l->kept[(l->first + l->count) % EXT2_LATE];

    k->at = at;
    k->mark = (uint32_t)mark;
    l->count++;
}

/**
 * Give the new node `n` the inode freed last, when it is of group `g`, its
 * free is kept and no allocation has taken one back since: its bit is set
 * still and its slot stored zeroed, so the next lock file or journal takes the
 * number with no change of a bitmap. Only the last one, since a table block
 * with an inode taken back waits, as it did, for the directories that lost
 * the old names, and a file synced from it would write them all after a
 * large removal. A number that the hash holds, whose node is going or was
 * looked up by a stale name, is kept again; the ring has a place for each
 * group's lock. 1 with `n` published under the number, or 0. The caller holds
 * the group's lock.
 */
static int late_back(struct ext2_mount *em, uint32_t g, struct ext2_node *n)
{
    struct ext2_late *l = &em->late_inodes;
    uint64_t mark = bcache_marks();
    uint32_t flags = spin_lock_irqsave(&em->count_lock);
    uint32_t ino = 0;

    if (l->fresh && l->count > 0) {
        ino = l->kept[(l->first + l->count - 1) % EXT2_LATE].at;
        if ((ino - 1) / em->ipg == g) {
            l->count--;
            l->fresh = 0;
        } else {
            ino = 0;
        }
    }
    spin_unlock_irqrestore(&em->count_lock, flags);
    if (ino == 0 || ext2_node_publish(em, n, ino)) {
        return ino != 0;
    }
    flags = spin_lock_irqsave(&em->count_lock);
    late_push(l, ino, mark);
    spin_unlock_irqrestore(&em->count_lock, flags);
    return 0;
}

/** The first inode of group `g` at or after bit `from` and before `limit`
 * whose bit is clear and whose number no node in memory has, into `*i`:
 * `limit` when there is none. 0, or as `ext2_bit_first_clear`. */
static int group_find_inode(struct ext2_mount *em, uint32_t g, uint32_t from, uint32_t limit,
                            uint32_t *i)
{
    int rc;

    for (;;) {
        rc = ext2_bit_first_clear(em, g, EXT2_INODE_BITMAP, from, limit, i);
        if (rc != 0 || *i >= limit || !ext2_node_there(em, g * em->ipg + *i + 1)) {
            return rc;
        }
        from = *i + 1;
    }
}

/**
 * Find a free inode of group `g` for `n`, the first whose bit is clear at or
 * after `s_first_ino` and that the hash does not hold, and publish `n` under
 * it: its index in the group into `*i`. 0, or as `group_take_inode`. The
 * caller holds the group's lock.
 */
static int group_publish_inode(struct ext2_mount *em, uint32_t g, struct ext2_node *n, uint32_t *i,
                               uint32_t *turn)
{
    uint32_t base = g * em->ipg, from = 0, limit = em->ipg;
    int rc;

    if (base + 1 < em->first_ino) {
        from = em->first_ino - 1 - base;
    }
    if (em->inodes - base < limit) {
        limit = em->inodes - base;
    }
    do {
        rc = group_find_inode(em, g, from, limit, i);
        if (rc != 0) {
            return rc;
        }
        if (*i >= limit) {
            return -ENOSPC;
        }
        *turn = bit_turn(em, g, EXT2_INODE_BITMAP, *i, 1);
        if (*turn != 0) {
            return 1;
        }
        from = *i + 1;
    } while (!ext2_node_publish(em, n, base + *i + 1));
    return 0;
}

/**
 * Take a free inode of group `g` for `n`, as `ext2_inode_alloc` says: the one
 * freed last, whose bit is set still (`late_back`), or the first whose bit is
 * clear (`group_publish_inode`).
 * -ENOSPC when the group has none, -EAGAIN under a plan, 1 with nothing
 * changed and the bitmap's cache block in `*turn` when its bit must wait
 * for that block's write (`bit_turn`), or -errno. The caller holds the
 * group's lock.
 */
static int group_take_inode(struct ext2_mount *em, uint32_t g, int is_dir, struct ext2_node *n,
                            uint32_t *turn)
{
    uint8_t *gd = em->gd + g * 32;
    uint32_t i = 0;
    int back, rc;

    if (ext2_le16(gd + 14) == 0) {
        return -ENOSPC;
    }
    rc = ext2_plan_has(em, gd_cache_block(em, g));
    if (rc != 0) {
        return rc;
    }
    back = late_back(em, g, n);
    if (!back) {
        rc = group_publish_inode(em, g, n, &i, turn);
        if (rc != 0) {
            return rc;
        }
    }
    (void)ext2_plan_end(em);
    ext2_node_share_group(em, n, g, 4);
    if (!back) {
        rc = bit_write(em, g, EXT2_INODE_BITMAP, i, 1, WRITE_UNFLUSHED);
        if (rc != 0) {
            return rc;
        }
        LE16_PUT(gd + 14, ext2_le16(gd + 14) - 1);
    }
    if (is_dir) {
        LE16_PUT(gd + 16, ext2_le16(gd + 16) + 1);
    }
    if (!back || is_dir) {
        rc = ext2_gd_store(em, g);
        if (rc != 0) {
            return rc;
        }
    }
    if (!back) {
        ext2_count_inodes(em, -1);
    }
    return 0;
}

/**
 * Allocate an inode for the new node `n` of `ext2_node_make`, in the group of
 * inode `parent_ino` when it has one free, else in the next group that has,
 * wrapping; an inode below `s_first_ino` is never given, and neither is one in
 * the hash, whose bit may be clear while it dies, so that nothing here waits
 * for a node; one that a lookup of a stale name put there since the search
 * looked is passed over too (`ext2_node_publish`). `n` is published under the
 * number in one step with the search, before the bit is set and the counts
 * lowered, the group's directory count raised for `is_dir`, and the caller
 * writes the inode initialised and names it, in that order; the inode freed
 * last has its bit set and is counted taken already, when its free is kept
 * (`late_back`). On a strict mount
 * the bit and the counts have no order between them, so the bitmap's write
 * leaves the disk's cache to the flush of the descriptor's, which puts both on
 * the medium before the inode is written. On a mount that writes back, a bitmap
 * holding a free's cleared bit not yet on the device is written first, with no
 * lock held, and the group searched again (`bit_turn`), so that the table block
 * that names the new inode waits for its bit. Under a plan (`ext2_volume_get`)
 * a bitmap or descriptor block the cache lacks is -EAGAIN, met before `n` is
 * published and anything changes; from there the plan is over, so a block
 * evicted meanwhile is read under the locks. Each group is searched and changed
 * under its lock, one at a time, as Linux's `ext2_new_inode` sets the bit under
 * `sb_bgl_lock`. 0, -ENOSPC, -EROFS once a fault stopped the mount's
 * allocations (`ext2_allocates`), or -errno, with `n->ino` nonzero when `n` was
 * published. The caller holds no group's lock.
 */
int ext2_inode_alloc(struct ext2_mount *em, uint32_t parent_ino, int is_dir, struct ext2_node *n)
{
    uint32_t g0 = (parent_ino - 1) / em->ipg;
    uint32_t tried;

    if (!ext2_allocates(em)) {
        return -EROFS;
    }
    if (ext2_free_inodes(em) == 0) {
        return -ENOSPC;
    }
    for (tried = 0; tried < em->groups;) {
        uint32_t g = (g0 + tried) % em->groups, turn = 0;
        uint8_t *gd = em->gd + g * 32;
        int rc = -ENOSPC;

        if (ext2_le16(gd + 14) != 0 && g * em->ipg < em->inodes) {
            ext2_group_lock(em, g);
            rc = group_take_inode(em, g, is_dir, n, &turn);
            ext2_group_unlock(em, g);
        }
        if (rc == 1) {
            rc = bcache_sync_block(em->dev, turn);
            if (rc != 0) {
                return rc;
            }
            continue;
        }
        if (rc != -ENOSPC) {
            return rc;
        }
        tried++;
    }
    return -ENOSPC;
}

/** Lower group `g`'s count of directories in memory, for one that goes. The
 * caller holds the group's lock and stores the descriptor. */
static void group_dir_less(struct ext2_mount *em, uint32_t g)
{
    uint8_t *gd = em->gd + g * 32;

    if (ext2_le16(gd + 16) > 0) {
        LE16_PUT(gd + 16, ext2_le16(gd + 16) - 1);
    }
}

/**
 * Clear the bit of inode `ino`, past the reserved ones, and raise its group's
 * free count, lowering the directory count for `was_dir`, under the group's
 * lock. One whose bit is clear already is refused as Linux's
 * `ext2_free_inode` refuses it (fs/ext2/ialloc.c:129-147): logged and
 * reported to the mount's policy (`ext2_mark_error`), with nothing freed or
 * counted; one whose bitmap cannot be read, at the look or again at the
 * clear, is left taken (`bitmap_reclaim`, `bit_clear`), as Linux's
 * `ext2_free_inode` returns when `read_inode_bitmap` fails. On a mount that
 * writes back the cleared bit goes `after` the zeroed inode, which the caller
 * dirtied `first`, and a bitmap holding a set bit not yet on the device is
 * written first, with no lock held (`bit_turn`); with `settled` the medium
 * has the zeroed inode, and the bit has no place and waits for nothing. 0, or
 * the -errno of a failed device.
 */
static int inode_free_now(struct ext2_mount *em, uint32_t ino, int was_dir, int settled)
{
    uint32_t g = (ino - 1) / em->ipg;
    uint32_t i = (ino - 1) % em->ipg;
    uint8_t *gd = em->gd + g * 32;
    int how = settled || ext2_em_strict(em) ? WRITE_THROUGH : WRITE_AFTER;
    int rc;

    if (settled) {
        ext2_group_lock(em, g);
    } else {
        rc = bit_lock(em, g, EXT2_INODE_BITMAP, i, 0);
        if (rc != 0) {
            return rc;
        }
    }
    if (bitmap_reclaim(em, g, EXT2_INODE_BITMAP)) {
        ext2_group_unlock(em, g);
        return 0;
    }
    rc = bit_clear(em, g, EXT2_INODE_BITMAP, i, how);
    if (rc > 0) {
        ext2_group_unlock(em, g);
        if (rc == 1) {
            klog(KLOG_WARN, "ext2", "free of inode %d, whose bit is clear", (int)ino);
            ext2_mark_error(em);
        }
        return 0;
    }
    if (rc == 0) {
        LE16_PUT(gd + 14, ext2_le16(gd + 14) + 1);
        if (was_dir) {
            group_dir_less(em, g);
        }
        rc = gd_write_freed(em, g, WRITE_THROUGH);
    }
    if (rc == 0) {
        ext2_count_inodes(em, 1);
    }
    ext2_group_unlock(em, g);
    return rc;
}

/**
 * Drop inode `ino`'s reference to its extended-attribute block `b`, once the
 * inode was written freed: the block is freed when the reference count in
 * its header is 1, and the count lowered otherwise, as Linux's
 * `ext2_xattr_delete_inode` does, so that a block several inodes share
 * stays until the last of them goes. A block out of range, one that cannot
 * be read (`ext2_read_reclaim`), and one whose header lacks the magic
 * number or a length of one block are reported and left as they are, for
 * e2fsck, and the inode's free goes on, as Linux's `ext2_xattr_delete_inode`
 * reports each and goes on (fs/ext2/xattr.c:832-853). The count is read
 * and written under the lock of the block's group, which the free takes
 * again, so that two inodes that share the block and go at once each count
 * once, as Linux holds the block's buffer lock for it, and the bitmap is
 * written first when it holds a set bit not yet on the device, before the
 * lock is taken (`bit_lock`), since the free's cleared bit goes `after` the
 * zeroed inode (`block_free`). On a mount that writes back the lowered count
 * goes `after` that inode too, so that no stop leaves a count below the
 * inodes that name the block. The last of them writes a count still in the
 * cache before it frees the block, with no lock held, since the next owner
 * of the block would find it dirty as an `after`, which no pointer to it
 * waits for. A block that cannot be read again for the write of the count,
 * which the write reported (READ_ATTR_FREE), is left as it is. 0, or the
 * -errno of a failed device.
 */
int ext2_attr_release(struct ext2_mount *em, uint32_t ino, uint32_t b)
{
    uint64_t at = (uint64_t)b * em->block_size;
    uint8_t raw[12];
    uint32_t refs, g;
    int rc;

    if (ext2_zone_check(em, ino, "attribute block", b) != 0) {
        return 0;
    }
    g = (b - em->first_data) / em->bpg;
    for (;;) {
        rc = bit_lock(em, g, EXT2_BLOCK_BITMAP, (b - em->first_data) % em->bpg, 0);
        if (rc != 0) {
            return rc;
        }
        rc = ext2_read_reclaim(em, READ_ATTR_FREE, ino, at, raw, sizeof(raw));
        if (rc != 0 || ext2_le32(raw + 4) > 1 ||
            bcache_order(em->dev, at >> BCACHE_BLOCK_SHIFT) != BCACHE_ORDER_AFTER) {
            break;
        }
        ext2_group_unlock(em, g);
        rc = bcache_sync_block(em->dev, at >> BCACHE_BLOCK_SHIFT);
        if (rc != 0) {
            return rc;
        }
    }
    if (rc == 1) {
        rc = 0;
    } else if (rc == 0 && (ext2_le32(raw) != EXT2_XATTR_MAGIC || ext2_le32(raw + 8) != 1)) {
        klog(KLOG_WARN, "ext2", "inode %d: attribute block %d has no valid header", (int)ino,
             (int)b);
        ext2_mark_error(em);
    } else if (rc == 0 && ext2_le32(raw + 4) > 1) {
        refs = ext2_le32(raw + 4);
        LE32_PUT(raw + 4, refs - 1);
        rc = ext2_write_bytes(em, at + 4, raw + 4, 4,
                              (ext2_em_strict(em) ? WRITE_THROUGH : WRITE_AFTER) |
                                  WRITE_KIND(READ_ATTR_FREE));
        if (rc == -EIO && !ext2_failed(em)) {
            rc = 0;
        }
    } else if (rc == 0) {
        rc = block_free(em, b);
    }
    ext2_group_unlock(em, g);
    return rc;
}

/**
 * Bring into the cache, with no group's lock held, the bitmap block and the
 * descriptor block of the group that holds block `hint`, which an
 * allocation from that hint reads first.
 */
void ext2_group_fetch(struct ext2_mount *em, uint32_t hint)
{
    uint32_t g;

    if (hint < em->first_data || hint >= em->blocks) {
        hint = em->first_data;
    }
    g = (hint - em->first_data) / em->bpg;
    ext2_volume_fetch(em, ext2_le32(em->gd + g * 32));
    ext2_volume_fetch(em, em->first_data + 1 + (g * 32) / BCACHE_BLOCK_BYTES);
}

/**
 * Give back block `b`, which the caller's operation took and nothing names,
 * as the rollback of that operation in memory, as Linux's `ext2_alloc_branch`
 * frees the blocks of a branch it could not splice (fs/ext2/inode.c:549-555):
 * the group's bitmap and descriptor block fetched with no lock held, then
 * the block freed under the group's lock (`block_free`). A free that fails,
 * or that a mount that writes nothing cannot make, leaves a lost block for
 * e2fsck, logged as `ext2: block B: not freed after its operation failed`;
 * a fault it met was reported where it arose, by the reader, the write
 * funnel (`ext2_write_owned`) or `block_free_refused`, and a failed write is
 * recorded as one. The caller holds no group's lock.
 */
void ext2_block_unwind(struct ext2_mount *em, uint32_t b)
{
    int rc = -EROFS;

    if (ext2_writes(em)) {
        ext2_group_fetch(em, b);
        rc = block_free(em, b);
    }
    if (rc != 0) {
        klog(KLOG_WARN, "ext2", "block %d: not freed after its operation failed", (int)b);
    }
}

/**
 * Allocate one block from `hint` into `*out` by `block_alloc`, whose groups'
 * locks wait on the disk only for a block evicted again since its fetch.
 * The hint's group is fetched first with no lock held, and a search that
 * meets another bitmap the cache lacks lets its lock go, fetches it and
 * starts again, PLAN_TRIES times before it reads under the lock. An ENOSPC
 * makes the kept frees (`ext2_late_free`) and searches again. The caller
 * holds the lock of the node it allocates for and no group's lock. 0, or
 * the errors of `block_alloc`.
 */
int ext2_alloc_block(struct ext2_mount *em, uint32_t hint, uint32_t *out)
{
    uint32_t missed;
    int tries, rc;

    ext2_group_fetch(em, hint);
    for (tries = 0;; tries++) {
        ext2_plan_begin(em, tries);
        rc = block_alloc(em, hint, out);
        missed = ext2_plan_end(em);
        if (rc == -ENOSPC && ext2_late_free(em) > 0) {
            continue;
        }
        if (rc != -EAGAIN) {
            return rc;
        }
        ext2_volume_fetch(em, missed);
    }
}

/**
 * Free the `list->count` blocks of `list`, whose pointers in `n` are
 * cleared, a group at a time: the group's bitmap and descriptor block
 * fetched with no lock held, then under the group's lock each bit cleared and
 * the counts raised, the bitmap and descriptor dirtied `after`, so that they
 * reach the device after every pointer and inode dirtied `first`, and
 * listed among `n`'s shared blocks, when `n` is given. A bitmap holding a
 * set bit not yet on
 * the device is written first, with no lock held (`bit_lock`). The list is
 * emptied. A block that may not hold data, or whose bit is clear already,
 * is skipped and reported
 * (`block_free_refused`), as Linux's `ext2_free_blocks` skips it, and so is
 * every block of a group whose bitmap cannot be read, which the reclaim
 * reader reports (`ext2_read_reclaim`) and which stay taken, as Linux's
 * `ext2_free_blocks` goes on past a group whose `read_block_bitmap` fails
 * (fs/ext2/balloc.c:522): the file's other blocks and its inode are still
 * freed. A bitmap or descriptor block that cannot be read again after that
 * look, at a clear or at the descriptor's write, reported there, leaves the
 * block taken or its count in memory alone (`bit_clear`, `gd_write_freed`),
 * so that a free sees no read error. With `settled` the medium has the
 * cleared pointers, and the bits have no place and wait for nothing. 0, or
 * the -errno of a failed device.
 */
static int punch_free_now(struct ext2_mount *em, struct ext2_node *n, struct punch_list *list,
                          int settled)
{
    int how = settled ? WRITE_THROUGH : WRITE_AFTER;
    int rc = 0, i;

    while (list->count > 0) {
        uint32_t g, first = list->blocks[0];
        uint8_t *gd;
        int freed = 0, left = 0, skip, err;

        if (!ext2_data_block_ok(em, first)) {
            block_free_refused(em, first, 0);
            list->blocks[0] = list->blocks[--list->count];
            continue;
        }
        g = (first - em->first_data) / em->bpg;
        gd = em->gd + g * 32;
        ext2_group_fetch(em, first);
        if (settled) {
            ext2_group_lock(em, g);
        } else {
            err = bit_lock(em, g, EXT2_BLOCK_BITMAP, (first - em->first_data) % em->bpg, 0);
            if (err != 0) {
                return rc != 0 ? rc : err;
            }
        }
        skip = bitmap_reclaim(em, g, EXT2_BLOCK_BITMAP);
        for (i = 0; i < list->count; i++) {
            uint32_t b = list->blocks[i];

            if (!ext2_data_block_ok(em, b) || (b - em->first_data) / em->bpg != g) {
                list->blocks[left++] = b;
                continue;
            }
            if (skip) {
                continue;
            }
            err = bit_clear(em, g, EXT2_BLOCK_BITMAP, (b - em->first_data) % em->bpg, how);
            if (err == 1) {
                block_free_refused(em, b, 1);
            }
            if (err > 0) {
                continue;
            }
            if (err != 0) {
                rc = rc != 0 ? rc : err;
                continue;
            }
            LE16_PUT(gd + 12, ext2_le16(gd + 12) + 1);
            freed++;
        }
        list->count = left;
        if (freed) {
            err = gd_write_freed(em, g, how);
            rc = rc != 0 ? rc : err;
            ext2_count_blocks(em, freed, 0);
            if (n) {
                ext2_node_share_group(em, n, g, 0);
            }
        }
        ext2_group_unlock(em, g);
    }
    return rc;
}

/**
 * Keep for `ext2_late_free` the frees of the `count` blocks or inodes of `at`,
 * whose bits the bitmaps that `which` names hold, the bits set and the free
 * counts unchanged meanwhile: what named each was stored cleared, `first`,
 * before the call. A free's cleared bit turns its bitmap's block `after`, and
 * the next allocation in it waits for the block's write behind every `first`
 * block and a flush (`bit_turn`), so a program that removes files and makes
 * others in turn, as one that builds a directory anew does, would wait for the
 * disk at every turn. Linux's ext4 gives out no number again either before its
 * free is on the disk: a block once the journal has committed the free
 * (fs/ext4/mballoc.c:3994), an inode of a volume with no journal a minute
 * later (`recently_deleted`, fs/ext4/ialloc.c:672). Kept are the frees of a
 * mount that writes back and allocates (`ext2_allocates`), while more than
 * EXT2_LATE_ROOM blocks past the reserved ones, or inodes, are free. The ring
 * keeps a place for each group's lock (`late_back`). 1 when they are kept, -1
 * when the ring is full and would take them once its frees are made, but not
 * for a list as long as `ext2_punch` gives for each part of a large file, or 0.
 */
static int late_keep(struct ext2_mount *em, int which, const uint32_t *at, uint32_t count)
{
    struct ext2_late *l = late_of(em, which);
    uint64_t mark = bcache_marks(), free, least;
    uint32_t flags, i;
    int kept = 0;

    if (ext2_em_strict(em) || !ext2_allocates(em) || !l->kept) {
        return 0;
    }
    flags = spin_lock_irqsave(&em->count_lock);
    free = which == EXT2_INODE_BITMAP ? em->free_inodes : em->free_blocks;
    least = EXT2_LATE_ROOM + (which == EXT2_INODE_BITMAP ? 0 : (uint64_t)em->r_blocks);
    if (free > least && l->count + count > EXT2_LATE - EXT2_GROUP_LOCKS) {
        kept = count < EXT2_LATE / 8 ? -1 : 0;
    } else if (free > least) {
        for (i = 0; i < count; i++) {
            late_push(l, at[i], mark);
        }
        l->fresh = 1;
        kept = 1;
    }
    spin_unlock_irqrestore(&em->count_lock, flags);
    return kept;
}

/** Whether the free `l` keeps longest was kept at or before the count of
 * marks `since`; no free is half the counts of 32 bits younger than a count
 * a caller has read. The caller holds the mount's `count_lock`. */
static int late_old(const struct ext2_late *l, uint64_t since)
{
    return l->count > 0 && (uint32_t)since - l->kept[l->first].mark < 0x80000000u;
}

/** Take from the kept frees whose bits the bitmaps that `which` names hold
 * the oldest, `most` at most, that were kept at or before the count of marks
 * `since`, into `at`: how many. The caller makes them or leaves what they
 * free taken. */
static int late_take(struct ext2_mount *em, int which, uint64_t since, uint32_t *at, int most)
{
    struct ext2_late *l = late_of(em, which);
    uint32_t flags = spin_lock_irqsave(&em->count_lock);
    int n = 0;

    while (n < most && late_old(l, since)) {
        at[n++] = l->kept[l->first].at;
        l->first = (l->first + 1) % EXT2_LATE;
        l->count--;
    }
    spin_unlock_irqrestore(&em->count_lock, flags);
    return n;
}

/* The kept frees `late_make` makes in one step, on its stack. */
#define LATE_STEP 64

/** Make the frees kept at or before the count of marks `since`, blocks and
 * then inodes, as `punch_free_now` and `inode_free_now` do with `settled`.
 * The answer and the locks are those of `ext2_late_free`. */
static int late_make(struct ext2_mount *em, uint64_t since, int settled)
{
    uint32_t at[LATE_STEP];
    struct punch_list list;
    int rc = 0, made = 0, n, i, err;

    if (!ext2_allocates(em)) {
        ext2_late_drop(em);
        return 0;
    }
    while ((n = late_take(em, EXT2_BLOCK_BITMAP, since, at, LATE_STEP)) > 0) {
        list.blocks = at;
        list.count = list.cap = n;
        err = punch_free_now(em, NULL, &list, settled);
        rc = rc != 0 ? rc : err;
        made = 1;
    }
    while ((n = late_take(em, EXT2_INODE_BITMAP, since, at, LATE_STEP)) > 0) {
        for (i = 0; i < n; i++) {
            err = inode_free_now(em, at[i], 0, settled);
            rc = rc != 0 ? rc : err;
        }
        made = 1;
    }
    return rc != 0 ? rc : made;
}

/**
 * Make the frees `late_keep` kept, as `punch_free_now` makes a list's and
 * `inode_free_now` an inode's: what named the blocks and inodes was stored
 * cleared, `first`, before the frees were kept, so the clears go `after` that
 * or after what the device holds already. A free made late leaves its block or
 * inode taken meanwhile, which a stop leaves taken on the device, as e2fsck
 * allows; it never lets one be taken while something names it. Made so by a
 * sync, when a free finds no room, and before an ENOSPC; the mount's
 * writeback makes them by `ext2_late_settled`. A mount that no longer
 * allocates, stopped by a fault or read-only, drops them, taken, as
 * `ext2_late_drop` does. The caller holds no group's lock. 1 after a free, 0
 * with none kept, or the -errno of a failed device, whose blocks and inodes
 * stay taken.
 */
int ext2_late_free(struct ext2_mount *em)
{
    return late_make(em, bcache_marks(), 0);
}

/** Drop the kept frees (`ext2_late_free`), their blocks and inodes left
 * taken, before the check of a remount writable reads the bitmaps: the check
 * counts a block nothing names lost and leaves it to e2fsck. */
void ext2_late_drop(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock);

    em->late_blocks.count = em->late_inodes.count = 0;
    spin_unlock_irqrestore(&em->count_lock, flags);
}

/** Whether a free was kept at or before the count of marks `since`, for the
 * mount's writeback. */
int ext2_late_due(struct ext2_mount *em, uint64_t since)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock);
    int due = late_old(&em->late_blocks, since) || late_old(&em->late_inodes, since);

    spin_unlock_irqrestore(&em->count_lock, flags);
    return due;
}

/**
 * Make the frees kept at or before the count of marks `since`, for the
 * mount's writeback, once every buffer that went dirty by then is on the
 * medium: nothing there names a block or an inode of them any more, so their
 * clears have no place in the order, and an allocation's set may go into the
 * same bitmap with no write first (`bit_turn`). The caller is admitted as a
 * writer and holds no lock. As `ext2_late_free`.
 */
int ext2_late_settled(struct ext2_mount *em, uint64_t since)
{
    return late_make(em, since, 1);
}

/** Give a mount that becomes writable the rings of its kept frees
 * (`late_keep`). Without the memory for one its frees are made at once. */
void ext2_late_init(struct ext2_mount *em)
{
    uint32_t pages = EXT2_LATE * sizeof(struct ext2_kept) / PAGE_SIZE;

    em->late_blocks.kept = kalloc_pages_try(pages, 0);
    em->late_inodes.kept = kalloc_pages_try(pages, 0);
}

/** Give back the rings of `ext2_late_init`, with what they keep. */
void ext2_late_end(struct ext2_mount *em)
{
    uint32_t pages = EXT2_LATE * sizeof(struct ext2_kept) / PAGE_SIZE;

    ext2_late_drop(em);
    if (em->late_blocks.kept) {
        kfree_pages(em->late_blocks.kept, pages);
    }
    if (em->late_inodes.kept) {
        kfree_pages(em->late_inodes.kept, pages);
    }
    em->late_blocks.kept = em->late_inodes.kept = NULL;
}

/** Keep the frees of `late_keep`'s `count` blocks or inodes of `at`, the kept
 * ones made first when they leave no room: whether they are kept. The caller
 * holds no group's lock. */
static int late_room(struct ext2_mount *em, int which, const uint32_t *at, uint32_t count)
{
    int kept = late_keep(em, which, at, count);

    if (kept < 0 && ext2_late_free(em) >= 0) {
        kept = late_keep(em, which, at, count);
    }
    return kept > 0;
}

/**
 * Free inode `ino`, a directory's when `was_dir` is set, once the inode
 * itself was written freed: kept for later when the room allows
 * (`late_room`), with the group's count of directories lowered now, and
 * otherwise now (`inode_free_now`). A reserved inode and one past the count
 * are refused as Linux's `ext2_free_inode` refuses them
 * (fs/ext2/ialloc.c:129-133): logged and reported to the mount's policy
 * (`ext2_mark_error`), with nothing freed or counted. The caller holds no
 * group's lock. 0, or the -errno of a failed device.
 */
int ext2_inode_bit_free(struct ext2_mount *em, uint32_t ino, int was_dir)
{
    uint32_t g = (ino - 1) / em->ipg;
    int rc = 0;

    if (ino < em->first_ino || ino > em->inodes) {
        klog(KLOG_WARN, "ext2", "free of inode %d, which is reserved or past the count", (int)ino);
        ext2_mark_error(em);
        return 0;
    }
    if (!late_room(em, EXT2_INODE_BITMAP, &ino, 1)) {
        return inode_free_now(em, ino, was_dir, 0);
    }
    if (was_dir) {
        ext2_group_lock(em, g);
        group_dir_less(em, g);
        rc = gd_write_freed(em, g, WRITE_THROUGH);
        ext2_group_unlock(em, g);
    }
    return rc;
}

/**
 * Whether `need` blocks fit the free count, less the reserved blocks for a
 * caller that is not privileged, for a decision of ENOSPC before any block
 * is taken: when they do not, the kept frees are made (`ext2_late_free`)
 * and the count read again. The caller holds no group's lock.
 */
int ext2_blocks_fit(struct ext2_mount *em, uint64_t need)
{
    int tries;

    for (tries = 0; tries < 2; tries++) {
        uint64_t free = ext2_free_blocks(em);

        if (need <= free && (ext2_may_use_reserved() || need == 0 || free - need >= em->r_blocks)) {
            return 1;
        }
        if (tries == 0 && ext2_late_free(em) <= 0) {
            break;
        }
    }
    return 0;
}

/**
 * Free the blocks of `list`, whose pointers in `n` are cleared and stored
 * `first`: kept for later when the room allows (`late_room`), and otherwise
 * freed now (`punch_free_now`). The list is emptied. The caller holds `n`'s
 * lock and no group's lock. 0, or the -errno of a failed device.
 */
int ext2_punch_free(struct ext2_mount *em, struct ext2_node *n, struct punch_list *list)
{
    if (late_room(em, EXT2_BLOCK_BITMAP, list->blocks, (uint32_t)list->count)) {
        list->count = 0;
        return 0;
    }
    return punch_free_now(em, n, list, 0);
}

/** Fetch the block of the volume that holds group `g`'s descriptor, which
 * `ext2_gd_store` writes in part and so reads first. */
void ext2_gd_fetch(struct ext2_mount *em, uint32_t g)
{
    ext2_block_fetch(em, (uint64_t)(em->first_data + 1) * em->block_size + (uint64_t)g * 32);
}
