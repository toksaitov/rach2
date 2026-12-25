/*
 * ext2_alloc.c: ext2's allocators: the block and inode bitmaps, the group
 * descriptors and the free counts that change with them.
 */

#include "ext2_internal.h"
#include "jbd2.h"

/** Hold the block of the primary table that has group `g`'s descriptor, to
 * change it in the caller's handle, and point `*gd` at it there. 0, or the
 * errors of `ext2_meta_get`. */
static int gd_get(struct ext2_mount *em, uint32_t g, struct ext2_meta *m, uint8_t **gd)
{
    uint64_t at = ext2_gd_at(em, g);
    int rc = ext2_meta_get(em, META_DESC, g, at >> em->block_shift, META_CHANGE, m);

    if (rc == 0) {
        *gd = m->data + ((uint32_t)at & (em->block_size - 1));
    }
    return rc;
}

/** Write the primary descriptor of group `g`, with a journal in the caller's
 * handle and otherwise in the way `how` says; the backup tables are not
 * written. The caller holds the group's lock, so that no other change of its
 * bytes comes between their copy and their write. 0, or -errno. */
static int gd_write(struct ext2_mount *em, uint32_t g, int how)
{
    uint32_t len = ext2_gd_bytes(em);
    struct ext2_meta m;
    uint8_t *gd;
    int rc;

    ext2_assert_group_locked(em, g);
    if (!em->journal) {
        return ext2_write_bytes(em, ext2_gd_at(em, g), ext2_gd(em, g), len,
                                how | WRITE_KIND(READ_DESC));
    }
    rc = gd_get(em, g, &m, &gd);
    if (rc == 0) {
        k_memcpy(gd, ext2_gd(em, g), len);
        rc = ext2_meta_put(&m, 1);
    }
    return rc;
}

/** Have the caller's handle take the block of group `g`'s descriptor before a
 * bit of the group changes, so that the store of the counts after it needs no
 * read, no room and no memory that could fail it. 0, also without a journal, or
 * the errors of `ext2_meta_get`. */
static int gd_ready(struct ext2_mount *em, uint32_t g)
{
    struct ext2_meta m;
    uint8_t *gd;
    int rc = em->journal ? gd_get(em, g, &m, &gd) : 0;

    if (em->journal && rc == 0) {
        rc = ext2_meta_put(&m, 0);
    }
    return rc;
}

/** The block of the cache that holds group `g`'s descriptor. */
static uint32_t gd_cache_block(const struct ext2_mount *em, uint32_t g)
{
    return (uint32_t)(ext2_gd_at(em, g) >> BCACHE_BLOCK_SHIFT);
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

/* ---- the blocks freed in transactions that have not committed ---- */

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

/** The chain of `em->held` that group `g` is in. */
static struct ext2_held **held_chain(struct ext2_mount *em, uint32_t g)
{
    return &em->held[g & (EXT2_HELD_CHAINS - 1)];
}

/** Note block `bit` of group `g` in the record of transaction `tid`: 1, or 0
 * when there is no such record. The caller holds `em->held_lock`. */
static int held_note(struct ext2_mount *em, uint32_t g, uint32_t tid, uint32_t bit)
{
    struct ext2_held *h = *held_chain(em, g);

    while (h && (h->group != g || h->tid != tid)) {
        h = h->next;
    }
    if (!h) {
        return 0;
    }
    if (!(h->bits[bit / 8] & (1u << (bit % 8)))) {
        h->bits[bit / 8] = (uint8_t)(h->bits[bit / 8] | (1u << (bit % 8)));
        h->count++;
        em->held_count++;
    }
    return 1;
}

/** An empty record for group `g` and transaction `tid`, or NULL with no
 * memory. */
static struct ext2_held *held_make(const struct ext2_mount *em, uint32_t g, uint32_t tid)
{
    struct ext2_held *h = kzalloc(sizeof(*h));

    if (!h) {
        return 0;
    }
    h->bits = kzalloc((em->bpg + 31) / 32 * 4);
    if (!h->bits) {
        kfree(h);
        return 0;
    }
    h->group = g;
    h->tid = tid;
    return h;
}

/**
 * Hold back block `bit` of group `g`, whose bit the caller's handle is about to
 * clear, from every allocation until the handle's transaction has committed, as
 * Linux's `ext4_mb_free_metadata` does: until then a stop brings back the file
 * that had the block, and a new file's data goes to its blocks before the
 * commit that names them. Without memory for the note nothing is given out
 * until that commit (`em->held_all`), so that a free never fails here. The
 * caller holds the group's lock, which keeps a second record of the group and
 * the transaction from being made meanwhile.
 */
static void held_add(struct ext2_mount *em, uint32_t g, uint32_t bit)
{
    uint32_t tid = ext2_tx_tid(em), flags;
    struct ext2_held *h, **chain = held_chain(em, g);
    int noted;

    flags = spin_lock_irqsave(&em->held_lock);
    noted = held_note(em, g, tid, bit);
    spin_unlock_irqrestore(&em->held_lock, flags);
    if (noted) {
        return;
    }
    h = held_make(em, g, tid);
    flags = spin_lock_irqsave(&em->held_lock);
    if (h) {
        h->next = *chain;
        *chain = h;
        (void)held_note(em, g, tid, bit);
    } else {
        em->held_all = 1;
        em->held_all_tid = tid;
    }
    spin_unlock_irqrestore(&em->held_lock, flags);
}

/** The first block of group `g` at or after bit `from` and before `count` that
 * is not held back (`held_add`), or `count`. */
static uint32_t held_pass(struct ext2_mount *em, uint32_t g, uint32_t from, uint32_t count)
{
    uint32_t flags = spin_lock_irqsave(&em->held_lock), at = em->held_all ? count : from, was;
    const struct ext2_held *h;

    do {
        was = at;
        for (h = em->held_count ? *held_chain(em, g) : 0; h && at < count; h = h->next) {
            if (h->group == g) {
                at = first_clear(h->bits, at, count);
            }
        }
    } while (at != was && at < count);
    spin_unlock_irqrestore(&em->held_lock, flags);
    return at;
}

/** Whether a commit would give blocks back to the allocators, for a caller
 * that met -ENOSPC. Read without the lock: the answer is a hint. */
int ext2_held_any(const struct ext2_mount *em)
{
    return *(const volatile uint32_t *)&em->held_count != 0 ||
           *(const volatile int *)&em->held_all != 0;
}

/** Forget the blocks held back for transaction `tid` and those before it, or
 * for every one with `all`. */
static void held_forget(struct ext2_mount *em, int all, uint32_t tid)
{
    struct ext2_held *gone = 0, **link, *h;
    uint32_t flags = spin_lock_irqsave(&em->held_lock);
    int i;

    for (i = 0; i < EXT2_HELD_CHAINS; i++) {
        link = &em->held[i];
        while ((h = *link) != 0) {
            if (!all && jbd2_tid_before(tid, h->tid)) {
                link = &h->next;
                continue;
            }
            *link = h->next;
            em->held_count -= h->count;
            h->next = gone;
            gone = h;
        }
    }
    if (all || !jbd2_tid_before(tid, em->held_all_tid)) {
        em->held_all = 0;
    }
    spin_unlock_irqrestore(&em->held_lock, flags);
    while (gone) {
        h = gone;
        gone = h->next;
        kfree(h->bits);
        kfree(h);
    }
}

/** Transaction `tid` has committed: the blocks freed in it and in those before
 * it may be given out. The caller holds no lock. */
void ext2_held_drop(struct ext2_mount *em, uint32_t tid)
{
    held_forget(em, 0, tid);
}

/** The journal has ended, or was never open: nothing is held back any more. */
void ext2_held_end(struct ext2_mount *em)
{
    held_forget(em, 1, 0);
}

/* ---- the bitmaps ---- */

/**
 * The first clear bit at or after `from` and before `count` of the bitmap
 * in block `bitmap_block`, into `*out`, or `count` when every one is set. The
 * bitmap is searched in the cache's buffer, as Linux's `ext2_new_inode`
 * searches it, when that can be shared (`ext2_block_share`), and otherwise
 * read 64 bytes at a time. The caller holds the group's lock. 0, or the errors
 * of the read primitive, a failed read reported (READ_BITMAP).
 */
static int bits_first_clear(struct ext2_mount *em, ext2_blk_t bitmap_block, uint32_t from,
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

/** Whether nobody has written the bitmap of group `g` that `which` names, so
 * that its block holds anything. On a volume with checksums mke2fs only marks
 * the bitmaps of a group it puts nothing in, and the first use makes them
 * (`bitmap_make`). */
static int bitmap_unmade(const struct ext2_mount *em, uint32_t g, int which)
{
    uint32_t flag = which == EXT2_BLOCK_BITMAP ? EXT2_GD_BLOCK_UNINIT : EXT2_GD_INODE_UNINIT;

    return em->csum.on && (ext2_le16(ext2_gd(em, g) + EXT2_GD_FLAGS) & flag) != 0;
}

/** `bits_first_clear` of the bitmap of group `g` that `which` names and nobody
 * has written: every inode is free, and every block that is none of the
 * volume's own (`em->zones`). */
static uint32_t unmade_first_clear(const struct ext2_mount *em, uint32_t g, int which,
                                   uint32_t from, uint32_t count)
{
    ext2_blk_t first = ext2_group_first(em, g), end;
    const struct jbd2_run *zone;

    while (which == EXT2_BLOCK_BITMAP && from < count) {
        zone = jbd2_table_find(&em->zones, first + from);
        end = zone ? zone->phys + zone->count : 0;
        if (end <= first + from) {
            break;
        }
        from = end - first < count ? (uint32_t)(end - first) : count;
    }
    return from < count ? from : count;
}

/** Whether bits `from` to before `to` of the bitmap in block `bitmap_block`
 * are all set: 1 or 0, or the errors of `bits_first_clear`. */
static int bits_set(struct ext2_mount *em, ext2_blk_t bitmap_block, uint32_t from, uint32_t to)
{
    uint32_t clear;
    int rc = bits_first_clear(em, bitmap_block, from, to, &clear);

    return rc != 0 ? rc : clear >= to;
}

/** The last run of the volume's own blocks (`em->zones`) that group `g` has
 * before its bit `*end`, whichever group's table it is, since with `flex_bg` a
 * group has the tables of its neighbours, or none: 1 with the run's bits from
 * `*from` to before `*end`, or 0 for none. */
static int own_run(const struct ext2_mount *em, uint32_t g, uint32_t *from, uint32_t *end)
{
    ext2_blk_t first = ext2_group_first(em, g), at = first + *end;
    const struct jbd2_run *zone = *end > 0 ? jbd2_table_find(&em->zones, at - 1) : 0;

    if (!zone || zone->phys + zone->count <= first) {
        return 0;
    }
    *from = zone->phys > first ? (uint32_t)(zone->phys - first) : 0;
    if (zone->phys + zone->count < at) {
        *end = (uint32_t)(zone->phys + zone->count - first);
    }
    return 1;
}

/** Whether the block bitmap `bitmap` of group `g` marks used each block of that
 * group that is the volume's own (`own_run`). 1 or 0, or the errors of
 * `bits_first_clear`. */
static int tables_marked(struct ext2_mount *em, uint32_t g, ext2_blk_t bitmap)
{
    uint32_t from, end = ext2_group_blocks(em, g);
    int rc = 1;

    for (; rc == 1 && own_run(em, g, &from, &end); end = from) {
        rc = bits_set(em, bitmap, from, end);
    }
    return rc;
}

/**
 * Check group `g`'s block bitmap once a mount, at its first read, as Linux's
 * `read_block_bitmap` checks one it reads (fs/ext2/balloc.c:85-120): it must
 * mark used what the group holds of the volume's own (`tables_marked`). One
 * that does not is logged as `ext2: group G: block bitmap B does not mark
 * the group's tables used`, reported to the mount's policy
 * (`ext2_mark_error`), and used still, as Linux goes on with it
 * (fs/ext2/balloc.c:155-163); the allocators refuse a block of those tables
 * all the same (`ext2_block_refused`). The group's state
 * (EXT2_GROUP_CHECKED) records the check once it has read the bits; one
 * read that fails is checked again at the next. The caller holds the
 * group's lock and no buffer. 0, or the errors of the read primitive.
 */
static int bitmap_check(struct ext2_mount *em, uint32_t g)
{
    uint8_t *state = ext2_gd_state(em, g);
    ext2_blk_t bitmap = ext2_gd_place(em, g, EXT2_BLOCK_BITMAP);
    int rc;

    if (*state & EXT2_GROUP_CHECKED) {
        return 0;
    }
    rc = tables_marked(em, g, bitmap);
    if (rc < 0) {
        return rc;
    }
    *state |= EXT2_GROUP_CHECKED;
    if (rc == 0) {
        klog(KLOG_WARN, "ext2", "group %d: block bitmap %lu does not mark the group's tables used",
             (int)g, (unsigned long)bitmap);
        ext2_mark_error(em);
    }
    return 0;
}

/**
 * Give up the bitmap of group `g` that `which` names, whose damage was logged,
 * as Linux's `ext4_mark_group_bitmap_corrupted` does: what the group says is
 * free leaves the mount's counts, and until the volume is read again nothing is
 * allocated there and nothing freed (`bitmap_of`). Reported to the mount's
 * policy. The caller holds the group's lock and no buffer. -EUCLEAN.
 */
static int bitmap_spoil(struct ext2_mount *em, uint32_t g, int which)
{
    const uint8_t *gd = ext2_gd(em, g);

    if (which == EXT2_BLOCK_BITMAP) {
        ext2_count_blocks(em, -(int)ext2_gd_count(gd, EXT2_GD_FREE_BLOCKS), 0);
        *ext2_gd_state(em, g) |= EXT2_GROUP_BAD_BLOCKS;
    } else {
        ext2_count_inodes(em, -(int)ext2_gd_count(gd, EXT2_GD_FREE_INODES));
        *ext2_gd_state(em, g) |= EXT2_GROUP_BAD_INODES;
    }
    ext2_mark_error(em);
    return -EUCLEAN;
}

/** Check the checksum of group `g`'s bitmap in block `bitmap`, which `which`
 * names, once for each time the block comes from the disk (`ext2_meta_sound`).
 * 0; -EUCLEAN for a wrong one, reported (`bitmap_spoil`); or the errors of
 * `ext2_meta_get`. The caller holds the group's lock and no buffer. */
static int bitmap_sum_check(struct ext2_mount *em, uint32_t g, int which, ext2_blk_t bitmap)
{
    int kind = which == EXT2_BLOCK_BITMAP ? META_BLOCK_BITMAP : META_INODE_BITMAP;
    const uint8_t *bits;
    struct bbuf *buf = ext2_block_share(em, READ_BITMAP, bitmap, &bits);
    struct ext2_meta m;
    int rc, sound = 0;

    if (buf) {
        sound = ext2_meta_sound(em, buf, (uint32_t)(bits - buf->data), kind);
        bcache_unshare(buf);
    }
    if (sound) {
        return 0;
    }
    rc = ext2_meta_get(em, kind, g, bitmap, META_READ, &m);
    if (rc == 0) {
        rc = ext2_meta_put(&m, 0);
    }
    return rc == -EUCLEAN ? bitmap_spoil(em, g, which) : rc;
}

/**
 * The bitmap of group `g` that `which` names, EXT2_BLOCK_BITMAP or
 * EXT2_INODE_BITMAP, into `*block`, or 0 for one that nobody has written
 * (`bitmap_unmade`), once it has passed its checks (`bitmap_sum_check`,
 * `bitmap_check`). 0, -EUCLEAN for a damaged one, or the errors of those
 * checks. The caller holds the group's lock.
 */
static int bitmap_of(struct ext2_mount *em, uint32_t g, int which, ext2_blk_t *block)
{
    uint32_t bad = which == EXT2_BLOCK_BITMAP ? EXT2_GROUP_BAD_BLOCKS : EXT2_GROUP_BAD_INODES;
    int rc = 0;

    *block = 0;
    if (*ext2_gd_state(em, g) & bad) {
        return -EUCLEAN;
    }
    if (bitmap_unmade(em, g, which)) {
        return 0;
    }
    *block = ext2_gd_place(em, g, which);
    if (em->csum.on) {
        rc = bitmap_sum_check(em, g, which, *block);
    }
    return rc == 0 && which == EXT2_BLOCK_BITMAP ? bitmap_check(em, g) : rc;
}

/**
 * The first clear bit at or after `from` and before `count` of group `g`'s
 * bitmap that `which` names (`bitmap_of`), into `*out`, or `count` when
 * every one is set (`bits_first_clear`). A block that is held back until the
 * commit of its free (`held_add`) counts as set, here, where every search for a
 * free block passes. 0, or the errors of the read primitive. The caller holds
 * the group's lock.
 */
int ext2_bit_first_clear(struct ext2_mount *em, uint32_t g, int which, uint32_t from,
                         uint32_t count, uint32_t *out)
{
    ext2_blk_t bitmap;
    uint32_t at;
    int rc = bitmap_of(em, g, which, &bitmap);

    while (rc == 0) {
        if (bitmap == 0) {
            at = unmade_first_clear(em, g, which, from, count);
        } else {
            rc = bits_first_clear(em, bitmap, from, count, &at);
        }
        if (rc != 0) {
            break;
        }
        *out = at;
        if (!em->journal || which != EXT2_BLOCK_BITMAP || at >= count) {
            break;
        }
        from = held_pass(em, g, at, count);
        if (from == at) {
            break;
        }
    }
    return rc;
}

/** `bit_write` on a volume with a journal, in the caller's handle: the block of
 * the bitmap is held from the look at the bit to its change. */
static int bit_change(struct ext2_mount *em, uint32_t g, int which, ext2_blk_t bitmap,
                      uint32_t index, int value)
{
    struct ext2_meta m;
    uint32_t bit = 1u << (index % 8);
    uint8_t *byte;
    int rc = ext2_meta_get(em, which == EXT2_BLOCK_BITMAP ? META_BLOCK_BITMAP : META_INODE_BITMAP,
                           g, bitmap, META_CHANGE, &m);

    if (rc != 0) {
        return rc;
    }
    byte = m.data + index / 8;
    if (!value && !(*byte & bit)) {
        rc = ext2_meta_put(&m, 0);
        return rc != 0 ? rc : 1;
    }
    *byte = (uint8_t)(value ? *byte | bit : *byte & ~bit);
    return ext2_meta_put(&m, 1);
}

/** Set bit `index` of group `g`'s bitmap that `which` names (`bitmap_of`) to
 * `value`, written in the way `how` says; 0, 1 with nothing written when a bit
 * to clear is clear already, which only damage gives and the caller reports, or
 * the errors of the read primitive (READ_BITMAP). A bitmap that nobody has
 * written has no bit to clear, and is made before one is set (`bitmap_make`).
 * With a journal the caller stores the group's descriptor after it, in the same
 * handle, since that has the bitmap's checksum. The caller holds the group's
 * lock, so that no other change of the byte comes between its read and its
 * write. */
static int bit_write(struct ext2_mount *em, uint32_t g, int which, uint32_t index, int value,
                     int how)
{
    ext2_blk_t bitmap;
    uint64_t at;
    uint8_t byte;
    int rc = bitmap_of(em, g, which, &bitmap);

    if (rc != 0) {
        return rc;
    }
    if (bitmap == 0) {
        return value ? -EIO : 1;
    }
    if (em->journal) {
        return bit_change(em, g, which, bitmap, index, value);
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
 * read. A failed device is -errno. With a journal a block is held back first,
 * by every free there is (`held_add`). The caller holds the group's lock.
 */
static int bit_clear(struct ext2_mount *em, uint32_t g, int which, uint32_t index, int how)
{
    int rc;

    if (em->journal && which == EXT2_BLOCK_BITMAP) {
        held_add(em, g, index);
    }
    rc = bit_write(em, g, which, index, 0, how);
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

/** Count one more free block or inode of group `g`, whose bit was just cleared,
 * in the count `which`, EXT2_GD_FREE_BLOCKS or EXT2_GD_FREE_INODES: 1, or 0
 * with the count as it was and reported to the mount's policy, when that is all
 * the group has already. Such a count was wrong before the free, and with one
 * past the size the volume would be refused at its next mount. The caller holds
 * the group's lock. */
static int gd_count_freed(struct ext2_mount *em, uint32_t g, int which)
{
    uint32_t count = ext2_gd_count(ext2_gd(em, g), which), most = em->ipg;

    if (which == EXT2_GD_FREE_BLOCKS) {
        most = ext2_group_blocks(em, g);
    } else if (em->inodes - g * em->ipg < most) {
        most = em->inodes - g * em->ipg;
    }
    if (count >= most) {
        klog(KLOG_WARN, "ext2", "group %d: its free count is wrong: run e2fsck", (int)g);
        ext2_mark_error(em);
        return 0;
    }
    ext2_gd_count_set(ext2_gd(em, g), which, count + 1);
    return 1;
}

/** Whether group `g`'s bitmap that `which` names is damaged or cannot be read,
 * for a free, which then leaves what it would clear taken: 1 once that was
 * reported (`bitmap_of`, `ext2_read_reclaim`), and 0 otherwise. The caller
 * holds the group's lock. */
static int bitmap_reclaim(struct ext2_mount *em, uint32_t g, int which)
{
    ext2_blk_t bitmap;
    uint8_t byte;
    int rc = bitmap_of(em, g, which, &bitmap);

    if (rc == 0 && bitmap != 0) {
        rc = ext2_read_reclaim(em, READ_BITMAP, 0, (uint64_t)bitmap * em->block_size, &byte, 1);
    }
    return rc != 0;
}

/** Make group `g` ready for a free in its bitmap that `which` names: 0; 1 when
 * the bitmap (`bitmap_reclaim`) or, with a journal, the block of the group's
 * descriptor (`gd_ready`) cannot be read, which was reported and leaves what
 * the free would clear taken; or the -errno of a failed device or of the
 * journal. The caller holds the group's lock. */
static int free_ready(struct ext2_mount *em, uint32_t g, int which)
{
    int rc = gd_ready(em, g);

    if (rc == 0) {
        return bitmap_reclaim(em, g, which);
    }
    return rc == -EIO && !ext2_failed(em) ? 1 : rc;
}

/** The cache block of group `g`'s bitmap that `which` names that holds bit
 * `index`. */
static uint32_t bitmap_cache_block(struct ext2_mount *em, uint32_t g, int which, uint32_t index)
{
    uint64_t at = ext2_gd_place(em, g, which) * em->block_size;

    return (uint32_t)((at + index / 8) >> BCACHE_BLOCK_SHIFT);
}

/**
 * The cache block of group `g`'s bitmap that `which` names, EXT2_BLOCK_BITMAP
 * or EXT2_INODE_BITMAP, that holds bit `index`, when a change of that bit to
 * `value` must wait for the block's write, and 0 when it may be made now.
 *
 * A free's cleared bit goes `after` what named the inode or block, the
 * zeroed inode or the cleared pointer, which are `first`, so that nothing
 * on the disk names an inode or a block whose bit is clear; an
 * allocation's set bit goes before what names the new inode or block, the
 * inode table block, which the cache writes after every shared block
 * dirtied before it but an `after` one (`bcache_sync_last`), or a file's
 * pointer block, which waits for those shared blocks too
 * (`bcache_dirty_pointer`). One block holds both, and the cache keeps one
 * image of it, so a bitmap with a set bit not yet on the device cannot be
 * marked `after`, and one marked `after` cannot take a set bit: what names
 * the new one would go before it. So under the group's lock, which alone
 * changes its bitmaps, a dirty bitmap holds sets alone, with no place, or
 * clears alone, `after`, and a change of the other kind waits until the
 * block is written, by `bcache_sync_block`, which writes an `after` behind
 * the `first` blocks it follows; but for a set that takes back a free's
 * clear the device has not had, which the device holds set still
 * (`freed_take`). The file-write batch's drain keeps the
 * same rule when it copies its image of a block bitmap into the cache
 * (`ext2_bitmap_turn`). A strict mount writes each change through, in
 * order, and never waits here, and neither does one with a journal, whose
 * transactions keep what belongs together. The caller holds the group's lock.
 */
static uint32_t bit_turn(struct ext2_mount *em, uint32_t g, int which, uint32_t index, int value)
{
    uint32_t blk = bitmap_cache_block(em, g, which, index);
    int order;

    if (em->journal || ext2_em_strict(em)) {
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

/* ---- the first use of a group ---- */

/** Set the bits from `from` to before `to` of `bits`. */
static void bits_fill(uint8_t *bits, uint32_t from, uint32_t to)
{
    while (from < to && from % 8 != 0) {
        bits[from / 8] = (uint8_t)(bits[from / 8] | (1u << (from % 8)));
        from++;
    }
    if (from < to) {
        k_memset(bits + from / 8, 0xFF, (to - from) / 8);
    }
    for (from = to - to % 8 > from ? to - to % 8 : from; from < to; from++) {
        bits[from / 8] = (uint8_t)(bits[from / 8] | (1u << (from % 8)));
    }
}

/** Set the bits of the volume's own blocks (`own_run`) in `bits`, the block
 * bitmap of group `g`, and return the number of the group's other blocks. */
static uint32_t own_fill(const struct ext2_mount *em, uint32_t g, uint8_t *bits)
{
    uint32_t from, end = ext2_group_blocks(em, g), free = end;

    for (; own_run(em, g, &from, &end); end = from) {
        bits_fill(bits, from, end);
        free -= end - from;
    }
    return free;
}

/**
 * Make the bitmap of group `g` that `which` names and nobody has written, in
 * the caller's handle, before the first bit is set in it, as Linux's
 * `ext4_init_block_bitmap` and `ext4_init_inode_bitmap` do: the volume's own
 * blocks are used, and so is every bit behind the group's end. The descriptor
 * loses the mark, and what it says is free is counted anew, since only then the
 * bitmap judges it. The handle has the descriptor's block already (`gd_ready`).
 * The caller holds the group's lock. 0, or -errno with nothing changed unless
 * the journal has failed.
 */
static int bitmap_make(struct ext2_mount *em, uint32_t g, int which)
{
    int blocks = which == EXT2_BLOCK_BITMAP;
    int count = blocks ? EXT2_GD_FREE_BLOCKS : EXT2_GD_FREE_INODES;
    uint32_t free = em->ipg, end = blocks ? ext2_group_blocks(em, g) : em->ipg;
    uint8_t *gd = ext2_gd(em, g);
    struct ext2_meta m;
    int more, rc = ext2_meta_get(em, blocks ? META_BLOCK_BITMAP : META_INODE_BITMAP, g,
                                 ext2_gd_place(em, g, which), META_NEW, &m);

    if (rc != 0) {
        return rc;
    }
    if (blocks) {
        free = own_fill(em, g, m.data);
    } else {
        ext2_gd_count_set(gd, EXT2_GD_UNUSED, em->ipg);
    }
    bits_fill(m.data, end, em->block_size * 8);
    (void)ext2_meta_put(&m, 1);
    more = (int)free - (int)ext2_gd_count(gd, count);
    ext2_gd_count_set(gd, count, free);
    LE16_PUT(gd + EXT2_GD_FLAGS, ext2_le16(gd + EXT2_GD_FLAGS) &
                                     ~(blocks ? EXT2_GD_BLOCK_UNINIT : EXT2_GD_INODE_UNINIT));
    if (blocks) {
        ext2_count_blocks(em, more, 0);
    } else {
        ext2_count_inodes(em, more);
    }
    return ext2_gd_store(em, g);
}

/** The inodes of group `g` up to the last one that was ever used: what the
 * slots behind them hold is nobody's, and may be anything. Without checksums a
 * volume does not say, and all count as used, whose table mke2fs zeroed. */
static uint32_t inodes_used(const struct ext2_mount *em, uint32_t g)
{
    if (!em->csum.on) {
        return em->ipg;
    }
    return bitmap_unmade(em, g, EXT2_INODE_BITMAP)
               ? 0
               : em->ipg - ext2_gd_count(ext2_gd(em, g), EXT2_GD_UNUSED);
}

/** Whether inode `i` of group `g`, free in its bitmap, lies more than a block
 * of the table behind the inodes used (`inodes_used`). The inodes of a group
 * are taken in their order, so one so far is met only when the bitmap and the
 * descriptor contradict each other. */
static int inode_far(const struct ext2_mount *em, uint32_t g, uint32_t i)
{
    uint32_t per = em->block_size / em->inode_size;

    return i / per > (inodes_used(em, g) + per - 1) / per;
}

/**
 * Make group `g` ready to give out its inode `i`, in the caller's handle: both
 * its bitmaps made where nobody has written them, the one of blocks since the
 * inode table is in use from now on, as Linux's `__ext4_new_inode` does; and
 * the block of the table with the inode zeroed when it is the first one used
 * there, so that no inode before the last one used has what the disk held
 * before. The handle has the descriptor's block already (`gd_ready`). The
 * caller holds the group's lock. 0, or -errno with the inode not taken.
 */
static int inode_open(struct ext2_mount *em, uint32_t g, uint32_t i)
{
    uint32_t per = em->block_size / em->inode_size, ino = g * em->ipg + i + 1;
    uint32_t used = inodes_used(em, g);
    struct ext2_meta m;
    int rc = 0;

    if (bitmap_unmade(em, g, EXT2_BLOCK_BITMAP)) {
        rc = bitmap_make(em, g, EXT2_BLOCK_BITMAP);
    }
    if (rc == 0 && bitmap_unmade(em, g, EXT2_INODE_BITMAP)) {
        rc = bitmap_make(em, g, EXT2_INODE_BITMAP);
    }
    if (rc == 0 && i - i % per >= used) {
        rc = ext2_meta_get(em, META_INODE, ino, ext2_inode_offset(em, ino) >> em->block_shift,
                           META_NEW, &m);
        if (rc == 0) {
            rc = ext2_meta_put(&m, 1);
        }
    }
    return rc;
}

/* ---- blocks and inodes taken and given back ---- */

/** Whether the caller may take the blocks the superblock reserves: a
 * process holding CAP_SYS_RESOURCE, as Linux's ext2_has_free_blocks asks. */
int ext2_may_use_reserved(void)
{
    return current_proc && proc_capable(current_proc, CAP_SYS_RESOURCE);
}

/** The free blocks of the volume that only a node of an extent tree may take:
 * one of fifty, and 4,096 at most, as Linux's `ext4_calculate_resv_clusters`
 * has it. A file whose blocks `fallocate` reserved may need a node when they
 * are written, and so may one that a hole is punched in, and neither has a
 * block to give for it. 0 on a volume without such trees. */
uint32_t ext2_node_spare(const struct ext2_mount *em)
{
    if (!(em->incompat & EXT4_INCOMPAT_EXTENTS)) {
        return 0;
    }
    return em->blocks < 4096 * 50 ? (uint32_t)em->blocks / 50 : 4096;
}

/** Whether the volume has `need` free blocks for the caller: past those the
 * superblock reserves, for one that is not privileged, and past those kept for
 * nodes. A `node` may be any. */
static int blocks_there(struct ext2_mount *em, uint64_t need, int node)
{
    uint64_t kept = node ? 0 : ext2_node_spare(em);

    if (!node && !ext2_may_use_reserved()) {
        kept += em->r_blocks;
    }
    return ext2_free_blocks(em) >= need + kept;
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
    ext2_blk_t b = ext2_group_first(em, g) + bit;
    int rc;

    if (ext2_data_block_ok(em, b)) {
        return 0;
    }
    rc = gd_ready(em, g);
    if (rc == 0) {
        rc = bit_put(em, g, EXT2_BLOCK_BITMAP, bit, 1);
    }
    if (rc == 0 && em->journal) {
        rc = ext2_gd_store(em, g);
    }
    if (rc != 0) {
        return rc;
    }
    klog(KLOG_WARN, "ext2", "block %lu is free in its bitmap but holds the volume's tables",
         (unsigned long)b);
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
 * stopped them and found a block all the same. With a journal the
 * descriptor's block joins the caller's handle before the bit does, and a plan
 * ends with the bit, since the store of the counts then finds its block in the
 * cache or waits for it. A group that nobody has used gets its bitmap first
 * (`bitmap_make`). -ENOSPC when the group has none, -EUCLEAN when its bitmap is
 * damaged (`bitmap_of`), -EROFS, 1 with
 * nothing taken and the bitmap's cache block in `*turn` when the bit must wait
 * for that block's write (`bit_turn`), or -errno. The caller holds the group's
 * lock.
 */
static int group_take_block(struct ext2_mount *em, uint32_t g, uint32_t from, uint32_t count,
                            uint32_t *bit, uint32_t *turn)
{
    uint8_t *gd = ext2_gd(em, g);
    uint32_t i;
    int rc;

    if (ext2_gd_count(gd, EXT2_GD_FREE_BLOCKS) == 0) {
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
    rc = gd_ready(em, g);
    if (rc == 0 && bitmap_unmade(em, g, EXT2_BLOCK_BITMAP)) {
        rc = bitmap_make(em, g, EXT2_BLOCK_BITMAP);
    }
    if (rc == 0) {
        rc = bit_put(em, g, EXT2_BLOCK_BITMAP, i, 1);
    }
    if (rc != 0) {
        return rc;
    }
    if (em->journal) {
        (void)ext2_plan_end(em);
    }
    ext2_gd_count_set(gd, EXT2_GD_FREE_BLOCKS, ext2_gd_count(gd, EXT2_GD_FREE_BLOCKS) - 1);
    rc = ext2_gd_store(em, g);
    if (rc != 0) {
        return rc;
    }
    ext2_count_blocks(em, -1, ext2_group_first(em, g) + i + 1);
    *bit = i;
    return 0;
}

/**
 * Allocate one block into `*out`, first-fit from `hint`: every group from
 * the hint's on, wrapping, and last the part of the hint's group before the
 * hint. The bit is set and the group's count lowered before the block is
 * returned, so that no pointer ever names a free block, and the block after
 * it becomes the mount's hint. 0, -ENOSPC when none is free for the caller or
 * the `node` of an extent tree it wants (`blocks_there`), -EROFS once a fault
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
static int block_alloc(struct ext2_mount *em, ext2_blk_t hint, int node, uint32_t *out)
{
    uint32_t g0, g, tried, turn = 0;
    uint32_t start_in;

    if (!ext2_allocates(em)) {
        return -EROFS;
    }
    if (!blocks_there(em, 1, node)) {
        return -ENOSPC;
    }
    if (hint < em->first_data || hint >= em->blocks) {
        hint = em->first_data;
    }
    g0 = ext2_group_of(em, hint, &start_in);
    for (tried = 0; tried <= em->groups;) {
        uint32_t i, count, from;
        int rc;

        g = (g0 + tried) % em->groups;
        count = ext2_group_blocks(em, g);
        from = tried == 0 ? start_in : 0;
        if (tried == em->groups) {
            count = start_in < count ? start_in : count;
        }
        if (ext2_gd_count(ext2_gd(em, g), EXT2_GD_FREE_BLOCKS) == 0) {
            tried++;
            continue;
        }
        ext2_group_lock(em, g);
        rc = group_take_block(em, g, from, count, &i, &turn);
        ext2_group_unlock(em, g);
        if (rc == 0) {
            return ext2_blk32(ext2_group_first(em, g) + i, out);
        }
        if (rc == 1) {
            rc = bcache_sync_block(em->dev, turn);
            if (rc != 0) {
                return rc;
            }
            continue;
        }
        if (rc != -ENOSPC && rc != -EUCLEAN) {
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
static void block_free_refused(struct ext2_mount *em, ext2_blk_t b, int cleared)
{
    klog(KLOG_WARN, "ext2", "free of block %lu, %s", (unsigned long)b,
         cleared ? "whose bit is clear" : "which is out of range");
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
 * or again at the clear, left taken (`free_ready`, `bit_clear`), the
 * read reported. 0, -EIO for a block out of range, or the -errno of a
 * failed device or of the journal.
 */
static int block_free(struct ext2_mount *em, ext2_blk_t b)
{
    int how = ext2_em_strict(em) ? WRITE_THROUGH : WRITE_AFTER;
    uint32_t g, i;
    int rc, freed = 0;

    if (!ext2_data_block_ok(em, b)) {
        block_free_refused(em, b, 0);
        return -EIO;
    }
    g = ext2_group_of(em, b, &i);
    if (ext2_group_held(em, g)) {
        ext2_group_lock(em, g);
    } else {
        rc = bit_lock(em, g, EXT2_BLOCK_BITMAP, i, 0);
        if (rc != 0) {
            return rc;
        }
    }
    rc = free_ready(em, g, EXT2_BLOCK_BITMAP);
    if (rc != 0) {
        ext2_group_unlock(em, g);
        return rc < 0 ? rc : 0;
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
        freed = gd_count_freed(em, g, EXT2_GD_FREE_BLOCKS);
        rc = gd_write_freed(em, g, how);
    }
    if (rc == 0) {
        ext2_count_blocks(em, freed, 0);
    }
    ext2_group_unlock(em, g);
    return rc;
}

/**
 * Note that inode `ino` of group `g` was freed, its bit just cleared in the
 * cache, for `freed_take`, with the count of marks at which the bitmap's
 * cache block last went dirty (`bcache_dirtied`). A block clean already,
 * written since the clear, is not noted. The caller holds the group's lock,
 * which alone dirties the block, on a mount that writes back.
 */
static void freed_note(struct ext2_mount *em, uint32_t g, uint32_t ino)
{
    uint32_t blk = bitmap_cache_block(em, g, EXT2_INODE_BITMAP, (ino - 1) % em->ipg);
    uint64_t dirtied = bcache_dirtied(em->dev, blk);
    uint32_t flags;

    if (dirtied == 0) {
        return;
    }
    flags = spin_lock_irqsave(&em->count_lock);
    em->freed[em->freed_next].ino = ino;
    em->freed[em->freed_next].dirtied = dirtied;
    em->freed_next = (em->freed_next + 1) % EXT2_FREED;
    spin_unlock_irqrestore(&em->count_lock, flags);
}

/**
 * Count, for `turn_settle`, the bit of inode `ino` of group `g` just cleared
 * in the cache, in its bitmap's cache block, which was clean before the
 * clear when `fresh` is set. A clear into a clean block starts the block's
 * note, and one into a block whose note has kept the block's count of
 * marks adds to it; a block whose count changed, written since, or whose
 * note is lost has none, and keeps its turn (`bit_turn`). Only on a volume
 * whose block is the cache's, where the cache block holds this bitmap
 * alone. The caller holds the group's lock, which alone dirties the block,
 * on a mount that writes back.
 */
static void turn_note(struct ext2_mount *em, uint32_t g, uint32_t ino, int fresh)
{
    uint32_t blk = bitmap_cache_block(em, g, EXT2_INODE_BITMAP, (ino - 1) % em->ipg);
    uint64_t dirtied = bcache_dirtied(em->dev, blk);
    uint32_t flags, k;

    if (em->block_size != BCACHE_BLOCK_BYTES) {
        return;
    }
    flags = spin_lock_irqsave(&em->count_lock);
    for (k = 0; k < EXT2_FREED && em->turns[k].blk != blk; k++) {
    }
    if (k < EXT2_FREED && !fresh && dirtied != 0 && em->turns[k].dirtied == dirtied) {
        em->turns[k].clears++;
    } else if (k < EXT2_FREED) {
        em->turns[k].blk = 0;
    }
    if (fresh && dirtied != 0) {
        if (k == EXT2_FREED) {
            k = em->turn_next;
            em->turn_next = (k + 1) % EXT2_FREED;
        }
        em->turns[k].blk = blk;
        em->turns[k].dirtied = dirtied;
        em->turns[k].clears = 1;
    }
    spin_unlock_irqrestore(&em->count_lock, flags);
}

/**
 * Mark clean the inode bitmap's cache block `blk`, without a write, once an
 * allocation has set again the last of the bits a free cleared in it since
 * it went dirty (`turn_note`, `freed_take`): the block then holds what the
 * device holds, since the clears were the only changes a bitmap marked
 * `after` takes (`bit_turn`), so a set may go into it with no write first,
 * as into any clean block (`bcache_settle`). A file made after a lock file
 * that a free gave back to the next lock so writes no bitmap. The caller
 * holds the group's lock, which alone dirties the block.
 */
static void turn_settle(struct ext2_mount *em, uint32_t blk)
{
    uint64_t dirtied = bcache_dirtied(em->dev, blk);
    uint32_t flags, k;
    struct bbuf *b;
    int last = 0;

    if (dirtied == 0) {
        return;
    }
    flags = spin_lock_irqsave(&em->count_lock);
    for (k = 0; k < EXT2_FREED; k++) {
        struct ext2_turn *t = &em->turns[k];

        if (t->blk == blk && t->dirtied == dirtied && t->clears > 0) {
            t->clears--;
            last = t->clears == 0;
            break;
        }
    }
    spin_unlock_irqrestore(&em->count_lock, flags);
    if (!last) {
        return;
    }
    b = bcache_get(em->dev, blk);
    if (b) {
        (void)bcache_settle(b, dirtied);
        bcache_release(b);
    }
}

/**
 * Find for an allocation in group `g`, whose inode bitmap's cache block
 * `blk` holds a free's cleared bits (`bit_turn`), an inode that a free
 * cleared in it and that the device still holds taken: noted by
 * `freed_note` with the count the block has now, so not written since, and
 * neither taken again nor held by the hash. A set of its bit needs no write
 * of the block first: the device has the bit set, as it had before the
 * free, and every later write of the block carries it set. A write of the
 * block after this look leaves it clean, where a set may go as any set
 * goes, since only the group's lock dirties it. Into `*i` the inode's index
 * in the group: 1 with its note dropped, or 0. The caller holds the
 * group's lock.
 */
static int freed_take(struct ext2_mount *em, uint32_t g, uint32_t blk, uint32_t *i)
{
    uint64_t dirtied = bcache_dirtied(em->dev, blk);
    uint32_t flags, k, ino = 0, at, clear;

    if (dirtied == 0) {
        return 0;
    }
    flags = spin_lock_irqsave(&em->count_lock);
    for (k = 0; k < EXT2_FREED && ino == 0; k++) {
        struct ext2_freed *f = &em->freed[k];

        if (f->ino != 0 && (f->ino - 1) / em->ipg == g && f->dirtied == dirtied) {
            ino = f->ino;
            f->ino = 0;
        }
    }
    spin_unlock_irqrestore(&em->count_lock, flags);
    if (ino == 0) {
        return 0;
    }
    at = (ino - 1) % em->ipg;
    if (ext2_bit_first_clear(em, g, EXT2_INODE_BITMAP, at, at + 1, &clear) != 0 || clear != at ||
        ext2_node_there(em, ino)) {
        return 0;
    }
    *i = at;
    return 1;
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
 * Take a free inode of group `g` for `n`, as `ext2_inode_alloc` says: the
 * first whose bit is clear at or after `s_first_ino` and that the hash does
 * not hold, or one whose free the device has not had (`freed_take`).
 * -ENOSPC when the group has none, -EUCLEAN when its bitmap is damaged
 * (`bitmap_spoil`), -EAGAIN under a plan, 1 with nothing
 * changed and the bitmap's cache block in `*turn` when its bit must wait
 * for that block's write (`bit_turn`), or -errno. The caller holds the
 * group's lock.
 */
static int group_take_inode(struct ext2_mount *em, uint32_t g, int is_dir, struct ext2_node *n,
                            uint32_t *turn)
{
    uint8_t *gd = ext2_gd(em, g);
    uint32_t base = g * em->ipg, from = 0, limit = em->ipg, i, back;
    int rc;

    if (ext2_gd_count(gd, EXT2_GD_FREE_INODES) == 0) {
        return -ENOSPC;
    }
    if (base + 1 < em->first_ino) {
        from = em->first_ino - 1 - base;
    }
    if (em->inodes - base < limit) {
        limit = em->inodes - base;
    }
    do {
        rc = group_find_inode(em, g, from, limit, &i);
        if (rc != 0) {
            return rc;
        }
        if (i >= limit) {
            return -ENOSPC;
        }
        *turn = bit_turn(em, g, EXT2_INODE_BITMAP, i, 1);
        if (*turn != 0 && !freed_take(em, g, *turn, &i)) {
            return 1;
        }
        back = *turn;
        *turn = 0;
        rc = em->journal ? gd_ready(em, g) : ext2_plan_has(em, gd_cache_block(em, g));
        if (rc == 0 && inode_far(em, g, i)) {
            klog(KLOG_WARN, "ext2", "group %d: inode %d is free among those never used", (int)g,
                 (int)(base + i + 1));
            rc = bitmap_spoil(em, g, EXT2_INODE_BITMAP);
        }
        if (rc != 0) {
            return rc;
        }
        from = i + 1;
    } while (!ext2_node_publish(em, n, base + i + 1));
    (void)ext2_plan_end(em);
    ext2_node_share_group(em, n, g, 4);
    rc = inode_open(em, g, i);
    if (rc == 0) {
        rc = bit_write(em, g, EXT2_INODE_BITMAP, i, 1, WRITE_UNFLUSHED);
    }
    if (rc != 0) {
        return rc;
    }
    if (i >= inodes_used(em, g)) {
        ext2_gd_count_set(gd, EXT2_GD_UNUSED, em->ipg - i - 1);
    }
    if (back != 0) {
        turn_settle(em, back);
    }
    ext2_gd_count_set(gd, EXT2_GD_FREE_INODES, ext2_gd_count(gd, EXT2_GD_FREE_INODES) - 1);
    if (is_dir) {
        ext2_gd_count_set(gd, EXT2_GD_DIRS, ext2_gd_count(gd, EXT2_GD_DIRS) + 1);
    }
    rc = ext2_gd_store(em, g);
    if (rc != 0) {
        return rc;
    }
    ext2_count_inodes(em, -1);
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
 * writes the inode initialised and names it, in that order. On a strict mount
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
        int rc = -ENOSPC;

        if (ext2_gd_count(ext2_gd(em, g), EXT2_GD_FREE_INODES) != 0 &&
            (uint64_t)g * em->ipg < em->inodes) {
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
        if (rc == -EUCLEAN && !ext2_allocates(em)) {
            return -EROFS;
        }
        if (rc != -ENOSPC && rc != -EUCLEAN) {
            return rc;
        }
        tried++;
    }
    return -ENOSPC;
}

/** Clear the bit of inode `ino` and raise its group's free count, lowering
 * the directory count for `was_dir`, once the inode itself was written
 * freed, under the group's lock. A reserved inode, one past the count, and
 * one whose bit is clear already are refused as Linux's `ext2_free_inode`
 * refuses them (fs/ext2/ialloc.c:129-147): logged and reported to the
 * mount's policy (`ext2_mark_error`), with nothing freed or counted; one
 * whose bitmap cannot be read, at the look or again at the clear, is left
 * taken (`free_ready`, `bit_clear`), as Linux's `ext2_free_inode`
 * returns when `read_inode_bitmap` fails. On a mount that writes back the
 * cleared bit goes `after` the zeroed inode, which the caller dirtied
 * `first`, and a bitmap holding a set bit not yet on the device is written
 * first, with no lock held (`bit_turn`); the free is noted for an
 * allocation that takes the inode back (`freed_note`). With a journal the bit
 * and the inode are in one transaction, and the inode may be taken again at
 * once: whatever the next one writes under its number commits with it. 0, or
 * the -errno of a failed device or of the journal. */
int ext2_inode_bit_free(struct ext2_mount *em, uint32_t ino, int was_dir)
{
    uint32_t g = (ino - 1) / em->ipg;
    uint32_t i = (ino - 1) % em->ipg;
    uint8_t *gd;
    int rc, fresh, freed = 0, noted = !em->journal && !ext2_em_strict(em);

    if (ino < em->first_ino || ino > em->inodes) {
        klog(KLOG_WARN, "ext2", "free of inode %d, which is reserved or past the count", (int)ino);
        ext2_mark_error(em);
        return 0;
    }
    gd = ext2_gd(em, g);
    rc = bit_lock(em, g, EXT2_INODE_BITMAP, i, 0);
    if (rc != 0) {
        return rc;
    }
    rc = free_ready(em, g, EXT2_INODE_BITMAP);
    if (rc != 0) {
        ext2_group_unlock(em, g);
        return rc < 0 ? rc : 0;
    }
    fresh = noted && bcache_order(em->dev, bitmap_cache_block(em, g, EXT2_INODE_BITMAP, i)) == -1;
    rc = bit_clear(em, g, EXT2_INODE_BITMAP, i, ext2_em_strict(em) ? WRITE_THROUGH : WRITE_AFTER);
    if (rc == 0 && noted) {
        freed_note(em, g, ino);
        turn_note(em, g, ino, fresh);
    }
    if (rc > 0) {
        ext2_group_unlock(em, g);
        if (rc == 1) {
            klog(KLOG_WARN, "ext2", "free of inode %d, whose bit is clear", (int)ino);
            ext2_mark_error(em);
        }
        return 0;
    }
    if (rc == 0) {
        uint32_t dirs = ext2_gd_count(gd, EXT2_GD_DIRS);

        freed = gd_count_freed(em, g, EXT2_GD_FREE_INODES);
        if (was_dir && dirs > 0) {
            ext2_gd_count_set(gd, EXT2_GD_DIRS, dirs - 1);
        }
        rc = gd_write_freed(em, g, WRITE_THROUGH);
    }
    if (rc == 0) {
        ext2_count_inodes(em, freed);
    }
    ext2_group_unlock(em, g);
    return rc;
}

/**
 * `ext2_attr_release` of block `b` on a volume with a journal, in the caller's
 * handle: the count lowered and the block's checksum made anew, or the block
 * freed for the last inode that names it. The caller holds the lock of the
 * block's group. 0, also for a block that is damaged or cannot be read, which
 * is reported and left as it is, or -errno.
 */
static int attr_let_logged(struct ext2_mount *em, uint32_t ino, ext2_blk_t b)
{
    struct ext2_meta m;
    uint32_t refs = 0;
    int rc = ext2_meta_get(em, META_ATTR, ino, b, META_READ, &m);

    if (rc == 0) {
        refs = ext2_le32(m.data + 4);
        if (ext2_le32(m.data) != EXT2_XATTR_MAGIC || ext2_le32(m.data + 8) != 1) {
            rc = -EUCLEAN;
        }
        (void)ext2_meta_put(&m, 0);
    }
    if (rc == -EUCLEAN || rc == -EIO) {
        klog(KLOG_WARN, "ext2", "inode %d: attribute block %lu %s", (int)ino, (unsigned long)b,
             rc == -EIO ? "cannot be read" : "has no valid header");
        ext2_mark_error(em);
        return 0;
    }
    if (rc == 0 && refs > 1) {
        rc = ext2_meta_get(em, META_ATTR, ino, b, META_CHANGE, &m);
        if (rc == 0) {
            LE32_PUT(m.data + 4, refs - 1);
            rc = ext2_meta_put(&m, 1);
        }
    } else if (rc == 0) {
        rc = ext2_tx_forget(em, b);
        rc = rc == 0 ? block_free(em, b) : rc;
    }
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
 * which the write reported (READ_ATTR_FREE), is left as it is. A journal keeps
 * all of that order by itself (`attr_let_logged`). 0, or the -errno of a failed
 * device.
 */
int ext2_attr_release(struct ext2_mount *em, uint32_t ino, ext2_blk_t b)
{
    uint64_t at = b * em->block_size;
    uint8_t raw[12];
    uint32_t refs, g, i;
    int rc;

    if (ext2_zone_check(em, ino, "attribute block", b) != 0) {
        return 0;
    }
    g = ext2_group_of(em, b, &i);
    if (em->journal) {
        ext2_group_lock(em, g);
        rc = attr_let_logged(em, ino, b);
        ext2_group_unlock(em, g);
        return rc;
    }
    for (;;) {
        rc = bit_lock(em, g, EXT2_BLOCK_BITMAP, i, 0);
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
        klog(KLOG_WARN, "ext2", "inode %d: attribute block %lu has no valid header", (int)ino,
             (unsigned long)b);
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
void ext2_group_fetch(struct ext2_mount *em, ext2_blk_t hint)
{
    uint32_t g, bit;

    if (hint < em->first_data || hint >= em->blocks) {
        hint = em->first_data;
    }
    g = ext2_group_of(em, hint, &bit);
    if (!bitmap_unmade(em, g, EXT2_BLOCK_BITMAP)) {
        ext2_block_fetch(em, ext2_gd_place(em, g, EXT2_BLOCK_BITMAP) * em->block_size);
    }
    ext2_gd_fetch(em, g);
}

/**
 * Give back block `b`, which the caller's operation took and nothing names,
 * as the rollback of that operation in memory, as Linux's `ext2_alloc_branch`
 * frees the blocks of a branch it could not splice (fs/ext2/inode.c:549-555):
 * the group's bitmap and descriptor block fetched with no lock held, then
 * the block freed under the group's lock (`block_free`). A free that fails,
 * or that a mount that writes nothing cannot make, leaves a lost block for
 * e2fsck, logged as `ext2: block B: not freed after its operation failed`. With
 * a journal the block may have been written as metadata in the caller's handle,
 * so the journal forgets it first (`ext2_tx_forget`), or it stays taken;
 * a fault it met was reported where it arose, by the reader, the write
 * funnel (`ext2_write_owned`) or `block_free_refused`, and a failed write is
 * recorded as one. The caller holds no group's lock.
 */
void ext2_block_unwind(struct ext2_mount *em, uint32_t b)
{
    int rc = -EROFS;

    if (ext2_writes(em)) {
        rc = ext2_tx_more(em, 0, 1);
        if (rc == 0) {
            rc = ext2_tx_forget(em, b);
        }
        if (rc == 0) {
            ext2_group_fetch(em, b);
            rc = block_free(em, b);
        }
    }
    if (rc != 0) {
        klog(KLOG_WARN, "ext2", "block %d: not freed after its operation failed", (int)b);
    }
}

/**
 * Allocate one block from `hint` into `*out`, for the `node` of an extent tree
 * or anything else, by `block_alloc`, whose groups'
 * locks wait on the disk only for a block evicted again since its fetch.
 * The hint's group is fetched first with no lock held, and a search that
 * meets another bitmap the cache lacks lets its lock go, fetches it and
 * starts again, PLAN_TRIES times before it reads under the lock. An ENOSPC
 * makes the kept frees (`ext2_late_free`) and searches again. The caller
 * holds the lock of the inode it allocates for and no group's lock. 0, or
 * the errors of `block_alloc`.
 */
static int block_find(struct ext2_mount *em, ext2_blk_t hint, int node, uint32_t *out)
{
    uint64_t missed;
    int tries, rc;

    ext2_group_fetch(em, hint);
    for (tries = 0;; tries++) {
        ext2_plan_begin(em, tries);
        rc = block_alloc(em, hint, node, out);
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

/** Allocate one block from `hint` into `*out` (`block_find`). */
int ext2_alloc_block(struct ext2_mount *em, ext2_blk_t hint, uint32_t *out)
{
    return block_find(em, hint, 0, out);
}

/** `ext2_alloc_block` for a node of an extent tree, which may also be one of
 * the blocks kept for that (`ext2_node_spare`). */
int ext2_alloc_node(struct ext2_mount *em, ext2_blk_t hint, uint32_t *out)
{
    return block_find(em, hint, 1, out);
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
 * so that a free sees no read error. 0, or the -errno of a failed device or of
 * the journal.
 */
static int punch_free_now(struct ext2_mount *em, struct ext2_node *n, struct punch_list *list)
{
    int rc = 0, i;

    while (list->count > 0) {
        uint32_t g, bit, first = list->blocks[0];
        int freed = 0, cleared = 0, left = 0, skip, err;

        if (!ext2_data_block_ok(em, first)) {
            block_free_refused(em, first, 0);
            list->blocks[0] = list->blocks[--list->count];
            continue;
        }
        g = ext2_group_of(em, first, &bit);
        ext2_group_fetch(em, first);
        err = bit_lock(em, g, EXT2_BLOCK_BITMAP, bit, 0);
        if (err != 0) {
            return rc != 0 ? rc : err;
        }
        skip = free_ready(em, g, EXT2_BLOCK_BITMAP);
        if (skip < 0) {
            ext2_group_unlock(em, g);
            return rc != 0 ? rc : skip;
        }
        for (i = 0; i < list->count; i++) {
            uint32_t b = list->blocks[i];

            if (!ext2_data_block_ok(em, b) || ext2_group_of(em, b, &bit) != g) {
                list->blocks[left++] = b;
                continue;
            }
            if (skip) {
                continue;
            }
            err = bit_clear(em, g, EXT2_BLOCK_BITMAP, bit, WRITE_AFTER);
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
            freed += gd_count_freed(em, g, EXT2_GD_FREE_BLOCKS);
            cleared = 1;
        }
        list->count = left;
        if (cleared) {
            err = gd_write_freed(em, g, WRITE_AFTER);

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
 * Keep the frees of `list` for `ext2_late_free`, their bits set and the
 * free counts unchanged meanwhile. A free's cleared bit turns its bitmap's
 * block `after`, and the next allocation in it waits for the block's write
 * behind every `first` block and a flush (`bit_turn`); Nix writes a byte
 * into each lock file after it removes the name, so each store path it adds
 * frees a block in the group it allocates from. Kept are the frees of a
 * mount that writes back and allocates (`ext2_allocates`) and has no journal,
 * where a block's bit goes in the transaction of its pointer, of a list the
 * room left holds, while the volume has more than EXT2_LATE_ROOM free
 * blocks past the reserved ones. 1 with the list emptied, -1 when the list
 * would fit an empty room, or 0.
 */
static int late_keep(struct ext2_mount *em, struct punch_list *list)
{
    uint32_t flags, i;
    int kept = 0;

    if (em->journal || ext2_em_strict(em) || !ext2_allocates(em) || list->count > EXT2_LATE) {
        return 0;
    }
    flags = spin_lock_irqsave(&em->count_lock);
    if (em->free_blocks > em->r_blocks + EXT2_LATE_ROOM) {
        kept = -1;
    }
    if (kept && em->lates + (uint32_t)list->count <= EXT2_LATE) {
        if (em->lates == 0) {
            em->late_born = tick_count();
        }
        for (i = 0; i < (uint32_t)list->count; i++) {
            em->late[em->lates++] = list->blocks[i];
        }
        list->count = 0;
        kept = 1;
    }
    spin_unlock_irqrestore(&em->count_lock, flags);
    return kept;
}

/**
 * Make the frees `late_keep` kept, as `punch_free_now` makes a list's: the
 * pointers that named the blocks were stored cleared, `first`, before the
 * frees were kept, so the clears go `after` them or after what the device
 * holds already. A free made late leaves its block taken meanwhile, which a
 * stop leaves taken on the device, as e2fsck allows; it never lets a block
 * be taken while a pointer names it. Made by a sync, by the mount's
 * writeback once the first is old (`ext2_late_old`), when a free finds no
 * room, and before an ENOSPC. A mount that no longer allocates, stopped by
 * a fault or read-only, drops them, taken, as `ext2_late_drop` does. The
 * caller holds no group's lock. 1 after a free, 0 with none kept, or the
 * -errno of a failed device, whose blocks stay taken.
 */
int ext2_late_free(struct ext2_mount *em)
{
    uint32_t blocks[EXT2_LATE];
    struct punch_list list;
    uint32_t flags;
    int rc;

    flags = spin_lock_irqsave(&em->count_lock);
    list.count = (int)em->lates;
    k_memcpy(blocks, em->late, em->lates * sizeof(uint32_t));
    em->lates = 0;
    spin_unlock_irqrestore(&em->count_lock, flags);
    if (list.count == 0 || !ext2_allocates(em)) {
        return 0;
    }
    list.blocks = blocks;
    list.cap = EXT2_LATE;
    rc = punch_free_now(em, NULL, &list);
    return rc != 0 ? rc : 1;
}

/** Drop the kept frees (`ext2_late_free`), their blocks left taken, before
 * the check of a remount writable reads the bitmaps: the check counts a
 * block nothing names lost and leaves it to e2fsck. */
void ext2_late_drop(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock);

    em->lates = 0;
    spin_unlock_irqrestore(&em->count_lock, flags);
}

/** Make the kept frees (`ext2_late_free`) once the first is as old as the
 * tick `before`, for a sync or the mount's writeback, which is admitted as a
 * writer (`late_free_admitted`) and holds no lock. 1 after a free, 0 with
 * none as old, or the -errno of `ext2_late_free`. */
int ext2_late_old(struct ext2_mount *em, uint64_t before)
{
    uint32_t flags = spin_lock_irqsave(&em->count_lock);
    int old = em->lates != 0 && em->late_born <= before;

    spin_unlock_irqrestore(&em->count_lock, flags);
    return old ? ext2_late_free(em) : 0;
}

/**
 * Whether the caller may take `need` blocks (`blocks_there`), for a decision of
 * ENOSPC before any block
 * is taken: when they do not, the kept frees are made (`ext2_late_free`)
 * and the count read again. The caller holds no group's lock.
 */
int ext2_blocks_fit(struct ext2_mount *em, uint64_t need)
{
    int tries;

    for (tries = 0; tries < 2; tries++) {
        if (need == 0 || blocks_there(em, need, 0)) {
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
 * `first`: kept for later when the room allows (`late_keep`), the kept ones
 * made first when it is full, and otherwise freed now (`punch_free_now`).
 * The list is emptied. The caller holds `n`'s lock and no group's lock. 0,
 * or the -errno of a failed device.
 */
int ext2_punch_free(struct ext2_mount *em, struct ext2_node *n, struct punch_list *list)
{
    int kept = late_keep(em, list);

    if (kept < 0 && ext2_late_free(em) >= 0) {
        kept = late_keep(em, list);
    }
    return kept > 0 ? 0 : punch_free_now(em, n, list);
}

/**
 * Release the `count` blocks from `blk` on, which nothing names any more in the
 * caller's handle: the one release of a file's, a directory's and a map's
 * blocks. With `meta` they held metadata, and the journal forgets them first
 * (`ext2_tx_forget`). `n` is the inode they belonged to, or NULL. With a
 * journal no allocator gives a released block out again before the handle's
 * transaction has committed (`held_add`), since until then a stop brings back
 * the file that had it; without one the order is the cache's
 * (`ext2_punch_free`). The caller
 * holds no group's lock and no buffer. 0 or -errno.
 */
int ext2_block_free(struct ext2_mount *em, struct ext2_node *n, ext2_blk_t blk, uint32_t count,
                    int meta)
{
    uint32_t some[16];
    struct punch_list list;
    int rc = 0;

    list.blocks = some;
    list.cap = 16;
    while (rc == 0 && count > 0) {
        list.count = 0;
        while (rc == 0 && count > 0 && list.count < list.cap) {
            rc = meta ? ext2_tx_forget(em, blk) : 0;
            if (rc == 0) {
                rc = ext2_blk32(blk, &some[list.count]);
            }
            if (rc == 0) {
                list.count++;
                blk++;
                count--;
            }
        }
        if (list.count > 0) {
            int err = ext2_punch_free(em, n, &list);

            rc = rc != 0 ? rc : err;
        }
    }
    return rc;
}

/** Fetch the block of the volume that holds group `g`'s descriptor, which
 * `ext2_gd_store` writes in part and so reads first. */
void ext2_gd_fetch(struct ext2_mount *em, uint32_t g)
{
    ext2_block_fetch(em, ext2_gd_at(em, g));
}
