/*
 * ext2_batch.c: ext2's file-write batch: private images of the blocks writes
 * change, planned and committed without I/O and drained to the cache stage by
 * stage.
 */

#include "ext2_internal.h"
#include "../lib/ksignal.h"

/** Give back a write batch and every buffer page it holds; NULL is nothing. */
void ext2_writeback_free(struct ext2_writeback *wb)
{
    int i;

    if (!wb) {
        return;
    }
    for (i = 0; i < EXT2_WB_DATA + EXT2_WB_META; i++) {
        if (wb->slot[i]) {
            kfree_pages(wb->slot[i], 1);
        }
    }
    kfree(wb);
}

/** The cache's block that holds block `block` of the volume. */
static uint64_t cache_block(const struct ext2_mount *em, uint32_t block)
{
    return ((uint64_t)block << em->block_shift) >> em->cache_shift;
}

/** Where block `block` of the volume begins in its block of the cache. */
static uint32_t cache_at(const struct ext2_mount *em, uint32_t block)
{
    return (uint32_t)((uint64_t)block << em->block_shift) & (em->cache_bytes - 1);
}

/** The batch's image of the volume's block `block`, metadata or data, or NULL;
 * the cache is neither read nor changed. The caller holds `em->batch` or
 * `wb->lock`, which keep the lists. */
static struct ext2_image *writeback_find(struct ext2_writeback *wb, uint32_t block)
{
    int i;

    for (i = 0; i < wb->metas; i++) {
        if (wb->meta[i].block == block) {
            return &wb->meta[i];
        }
    }
    for (i = 0; i < wb->datas; i++) {
        if (wb->data[i].block == block) {
            return &wb->data[i];
        }
    }
    return 0;
}

/** Whether the batch has an image of the volume's block `block`: 0 for none, 1
 * for an image the batch has not changed, 2 for one it has, looked up under
 * `wb->lock`. A caller without `em->batch` learns what was so at the look. */
int ext2_writeback_has(struct ext2_mount *em, uint32_t block)
{
    struct ext2_writeback *wb = em->wb;
    struct ext2_image *im;
    uint32_t flags;
    int has = 0;

    if (!wb) {
        return 0;
    }
    flags = spin_lock_irqsave(&wb->lock);
    im = writeback_find(wb, block);
    if (im) {
        has = im->dirty ? 2 : 1;
    }
    spin_unlock_irqrestore(&wb->lock, flags);
    return has;
}

/**
 * Copy the `len` bytes at byte `off` of the volume from the batch's image of
 * their block into `buf`, or from `buf` into the images of the blocks they lie
 * in when `into` is set, in one step under `wb->lock`, so that a drain that
 * empties the lists or a plan that gives back its images does not reuse the
 * page under the copy. Bytes to be read lie in one block. Returns 1, or 0 when
 * the batch has no image of any of it. The bytes copied are kept by the
 * caller's own lock: a node's, a group's or `em->super`.
 */
int ext2_writeback_copy(struct ext2_mount *em, uint64_t off, void *buf, uint32_t len, int into)
{
    struct ext2_writeback *wb = em->wb;
    uint32_t mask = em->block_size - 1, flags;
    uint8_t *bytes = buf;
    int had = 0;

    if (!wb) {
        return 0;
    }
    flags = spin_lock_irqsave(&wb->lock);
    while (len > 0) {
        uint32_t at = (uint32_t)off & mask, take = em->block_size - at;
        struct ext2_image *im = writeback_find(wb, (uint32_t)(off >> em->block_shift));

        take = take < len ? take : len;
        if (im && into) {
            k_memcpy(im->data + at, bytes, take);
        } else if (im) {
            k_memcpy(bytes, im->data + at, take);
        }
        had |= im != 0;
        off += take;
        bytes += take;
        len -= take;
    }
    spin_unlock_irqrestore(&wb->lock, flags);
    return had;
}

/**
 * `ext2_writeback_copy` out of the image of block `block`, from its byte `at`
 * on, into `dst`, a buffer a file is read into, which may be the caller's
 * memory: `*len` is the bytes to copy, which lie in the block, and then those
 * copied, fewer when a page of `dst` is not there
 * (`copy_to_buffer`), since nothing comes in under a spinlock. Returns 1,
 * or 0 when the batch has no image of the block.
 */
int ext2_writeback_give(struct ext2_mount *em, uint32_t block, uint32_t at, uint8_t *dst,
                        uint32_t *len)
{
    struct ext2_writeback *wb = em->wb;
    const struct ext2_image *im;
    uint32_t flags;

    if (!wb) {
        return 0;
    }
    flags = spin_lock_irqsave(&wb->lock);
    im = writeback_find(wb, block);
    if (im) {
        *len -= (uint32_t)copy_to_buffer(dst, im->data + at, *len, BUFFER_NOFAULT);
    }
    spin_unlock_irqrestore(&wb->lock, flags);
    return im != 0;
}

/** Whether the batch holds inodes, which every commit adds and only a
 * drain takes out, read as one word: a caller without `em->batch` learns
 * what was so at the look. */
int ext2_batch_pending(const struct ext2_mount *em)
{
    const volatile struct ext2_writeback *wb = em->wb;

    return wb && wb->count != 0;
}

/** Whether the file-write batch holds node `n`, whose pending pieces may
 * name blocks a free of `n` would give up, read without the batch's locks:
 * the caller holds `n`'s lock, under which alone `n` joins the batch, so a
 * 1 holds until a drain. The array and count are also stable under
 * `wb->lock` or `em->batch`. */
int ext2_writeback_holds(const struct ext2_mount *em, const struct ext2_node *n)
{
    int i;

    for (i = 0; em->wb && i < em->wb->count; i++) {
        if (em->wb->nodes[i] == n) {
            return 1;
        }
    }
    return 0;
}

/**
 * Whether a drain still to come stores inode `n`, on a mount that writes
 * back. A drain under way has encoded its nodes and may be asleep over a
 * buffer, so it is waited for, under `em->batch`, and the answer holds until
 * the caller sleeps.
 */
int ext2_writeback_keeps(struct ext2_mount *em, const struct ext2_node *n)
{
    int kept;

    if (ext2_em_strict(em) || !ext2_writeback_holds(em, n)) {
        return 0;
    }
    ext2_batch_lock(em);
    kept = ext2_writeback_holds(em, n);
    ext2_batch_unlock(em);
    return kept;
}

/** List image `im`, whose page is filled, as block `block`'s at stage
 * `stage`, raising the count `*count` of its list, under `wb->lock`. The
 * caller holds `em->batch`. */
static void writeback_list(struct ext2_writeback *wb, struct ext2_image *im, uint32_t block,
                           int stage, int *count)
{
    uint32_t flags = spin_lock_irqsave(&wb->lock);

    im->block = block;
    im->stage = stage;
    (*count)++;
    spin_unlock_irqrestore(&wb->lock, flags);
}

/**
 * The batch's image of metadata block `block` at stage `stage`, the one it
 * has, with `*fresh` clear; or a new one in the next free page, not yet
 * marked changed or listed, with `*fresh` set. NULL with `*rc` set: -EIO for
 * an image the batch has at another stage, which only crossed maps give and
 * which is logged and reported to the mount's policy (`ext2_mark_error`),
 * and -ENOMEM for a full table.
 */
static struct ext2_image *meta_find(struct ext2_mount *em, uint32_t block, int stage, int *fresh,
                                    int *rc)
{
    struct ext2_writeback *wb = em->wb;
    struct ext2_image *im;
    int i;

    *fresh = 0;
    for (i = 0; i < wb->metas; i++) {
        im = &wb->meta[i];
        if (im->block == block) {
            if (im->stage != stage) {
                klog(KLOG_WARN, "ext2", "block %llu is named at two levels of the files' maps",
                     (uint64_t)block);
                ext2_mark_error(em);
                *rc = -EIO;
                return 0;
            }
            return im;
        }
    }
    if (wb->metas == EXT2_WB_META) {
        *rc = -ENOMEM;
        return 0;
    }
    im = &wb->meta[wb->metas];
    im->data = wb->slot[EXT2_WB_DATA + wb->metas];
    im->dirty = 0;
    im->owner = 0;
    *fresh = 1;
    return im;
}

/**
 * The batch's image of the volume's metadata block `block` at stage `stage`
 * (`meta_find`), a new one a copy of what the cache has of it, read as a block
 * of kind `kind` of inode `ino` (`ext2_block_get`), listed before the cache's
 * buffer goes, so that a write through the cache to the block from then on
 * finds the image (`ext2_write_owned`). NULL with `*rc` set: the errors of
 * `meta_find`, -EIO for a block the kind refuses or a failed read, each
 * reported as the kind says, and -EAGAIN for a block the cache lacks under
 * a plan. A piece that fails gives back the new images it took
 * (`writeback_try`); an image the batch had is not changed here.
 */
static struct ext2_image *writeback_meta(struct ext2_mount *em, int kind, uint32_t ino,
                                         uint32_t block, int stage, int *rc)
{
    struct ext2_image *im;
    struct bbuf *b;
    int fresh;

    im = meta_find(em, block, stage, &fresh, rc);
    if (!im || !fresh) {
        return im;
    }
    b = ext2_block_get(em, kind, ino, block, rc);
    if (!b) {
        return 0;
    }
    k_memcpy(im->data, b->data + cache_at(em, block), em->block_size);
    writeback_list(em->wb, im, block, stage, &em->wb->metas);
    bcache_release(b);
    return im;
}

/** The batch's image of metadata block `block` at stage `stage`, a block
 * the piece has just reserved: a new one zeroed and listed (`meta_find`),
 * or the one the batch has. NULL with `*rc` set, as `meta_find` says. */
static struct ext2_image *writeback_blank(struct ext2_mount *em, uint32_t block, int stage, int *rc)
{
    struct ext2_image *im;
    int fresh;

    im = meta_find(em, block, stage, &fresh, rc);
    if (im && fresh) {
        k_memset(im->data, 0, em->block_size);
        writeback_list(em->wb, im, block, stage, &em->wb->metas);
    }
    return im;
}

/* A block chosen for a piece and not yet taken: its number, group and bit,
 * and the batch's images of its bitmap and descriptor blocks. */
struct ext2_reservation {
    uint32_t block, group, bit;
    struct ext2_image *bitmap, *descriptor;
};

/*
 * What a piece of a write needs before it is committed: the blocks it
 * reserves, `allocs` of them; the images of the `paths` pointer blocks on its
 * path, with the byte offset of the slot in each and the block each slot is
 * to name; the images of its inode's table block and, when the file reaches
 * 2 GiB, the superblock; the inode's pointer at the top of the path, its
 * index and value; the data block, `fresh` when new, and its image; and the
 * inode's place in the batch's table, `count` for a new one; and the
 * `nlocked` groups whose locks it took for its reservations.
 */
struct ext2_write_plan {
    struct ext2_reservation reservations[4];
    struct ext2_image *parents[3], *table, *feature, *data;
    uint32_t slots[3], children[3];
    uint32_t root, root_slot, block;
    uint32_t locked[4];
    int paths, fresh, allocs, node_index, nlocked;
    /* The data image is new and zeroed in place of the block's bytes, which
     * the piece replaces whole, so nothing short of the piece may stay. */
    int blank;
};

/**
 * Take group `g`'s lock for the plan unless the plan holds it: 1 when it
 * took it, as the last of `plan->locked`, and 0 when the plan held it. The
 * second and later are told to the checker at subclasses 1 to 3: the plan
 * holds `em->batch`, so no other holds several groups' locks to wait on.
 */
static int plan_group_lock(struct ext2_mount *em, struct ext2_write_plan *plan, uint32_t g)
{
    if (ext2_group_held(em, g)) {
        return 0;
    }
    if (plan->nlocked != 0) {
        sleep_lock_subclass(plan->nlocked);
    }
    ext2_group_lock(em, g);
    plan->locked[plan->nlocked++] = g;
    return 1;
}

/** Give back every group's lock the plan took, the last first. */
static void plan_groups_unlock(struct ext2_mount *em, struct ext2_write_plan *plan)
{
    while (plan->nlocked > 0) {
        ext2_group_unlock(em, plan->locked[--plan->nlocked]);
    }
}

/**
 * Reserve for the plan the first free block of group `g` from bit `from`
 * to before bit `end` that the plan has not chosen, as `writeback_reserve`
 * says. 0, -ENOSPC when the group has none, or -errno. The caller holds the
 * group's lock.
 */
static int reserve_in(struct ext2_mount *em, struct ext2_write_plan *plan, uint32_t g,
                      uint32_t from, uint32_t end)
{
    struct ext2_reservation *list = plan->reservations, *r = &list[plan->allocs];
    uint32_t bit, block;
    int i, rc;

    if (ext2_gd_count(ext2_gd(em, g), EXT2_GD_FREE_BLOCKS) == 0) {
        return -ENOSPC;
    }
    for (bit = from; bit < end; bit++) {
        rc = ext2_bit_first_clear(em, g, EXT2_BLOCK_BITMAP, bit, end, &bit);
        if (rc != 0) {
            return rc;
        }
        if (bit >= end) {
            break;
        }
        block = (uint32_t)ext2_group_first(em, g) + bit;
        for (i = 0; i < plan->allocs && list[i].block != block; i++) {
        }
        if (i != plan->allocs) {
            continue;
        }
        rc = ext2_block_refused(em, g, bit);
        if (rc > 0) {
            rc = ext2_allocates(em) ? 0 : -EROFS;
            if (rc == 0) {
                continue;
            }
        }
        if (rc < 0) {
            return rc;
        }
        r->bitmap = writeback_meta(
            em, READ_BITMAP, 0, (uint32_t)ext2_gd_place(em, g, EXT2_BLOCK_BITMAP), WB_ALLOC, &rc);
        if (!r->bitmap) {
            return rc;
        }
        r->descriptor = writeback_meta(
            em, READ_DESC, 0, (uint32_t)(ext2_gd_at(em, g) >> em->block_shift), WB_ALLOC, &rc);
        if (!r->descriptor) {
            return rc;
        }
        r->block = block;
        r->group = g;
        r->bit = bit;
        return 0;
    }
    return -ENOSPC;
}

/**
 * Choose a free block for the piece being planned, the next of the
 * `plan->allocs` reservations, first-fit from the hint as `run_alloc`
 * searches, passing over the blocks the piece has chosen already, and take
 * the images of its bitmap and descriptor blocks. Each group is searched
 * under its lock, which the plan keeps for a group it reserves in until its
 * commit sets the bit (`writeback_try`), and gives back for one it does not.
 * The free count already excludes the blocks of committed pieces but not
 * this piece's reservations, so those are subtracted before another block
 * is admitted, against the reserved blocks for a caller that is not
 * privileged. A clear bit on a block that may not hold data is refused
 * (`ext2_block_refused`) and the search goes on past it, unless the fault
 * stopped the mount's allocations. 0, -ENOSPC, -EROFS on a mount that
 * allocates nothing (`ext2_allocates`), or the errors of `writeback_meta`.
 */
static int writeback_reserve(struct ext2_mount *em, struct ext2_write_plan *plan)
{
    ext2_blk_t start = ext2_alloc_hint(em);
    uint64_t free = ext2_free_blocks(em);
    uint32_t g0, in, tried, g;
    int count = plan->allocs, rc;

    if (!ext2_allocates(em)) {
        return -EROFS;
    }
    if (free <= (uint32_t)count ||
        (!ext2_may_use_reserved() && free - (uint32_t)count <= em->r_blocks)) {
        return -ENOSPC;
    }
    if (start >= em->blocks) {
        start = em->first_data;
    }
    g0 = ext2_group_of(em, start, &in);
    for (tried = 0; tried <= em->groups; tried++) {
        uint32_t from, end;
        int took;

        g = (g0 + tried) % em->groups;
        if (ext2_gd_count(ext2_gd(em, g), EXT2_GD_FREE_BLOCKS) == 0) {
            continue;
        }
        from = tried == 0 ? in : 0;
        end = ext2_group_blocks(em, g);
        if (tried == em->groups && end > in) {
            end = in;
        }
        took = plan_group_lock(em, plan, g);
        rc = reserve_in(em, plan, g, from, end);
        if (rc != -ENOSPC) {
            return rc;
        }
        if (took) {
            ext2_group_unlock(em, g);
            plan->nlocked--;
        }
    }
    return -ENOSPC;
}

/**
 * Plan the pointer path and the data block of data index `index` of `n`
 * into `plan`: the image of each pointer block on the path, a missing one
 * reserved and blank, and a missing data block reserved, nothing yet taken.
 * 0, -EIO for a block out of range, reported
 * (`ext2_zone_check`, READ_MAP), or the errors of `writeback_reserve` and
 * `writeback_meta`.
 */
static int writeback_plan_map(struct ext2_mount *em, struct ext2_node *n, uint32_t index,
                              struct ext2_write_plan *plan)
{
    uint32_t rest = index, per = em->block_size / 4, div, block;
    int depth = (int)ext2_pointer_levels(em, index), level, rc = 0;

    plan->root_slot = depth ? EXT2_NDIR + depth - 1 : index;
    plan->root = n->block[plan->root_slot];
    if (depth) {
        rest -= EXT2_NDIR;
        if (depth >= 2) {
            rest -= per;
        }
        if (depth == 3) {
            rest -= per * per;
        }
    }
    block = plan->root;
    for (level = depth; level > 0; level--) {
        struct ext2_image *parent;
        int blank = block == 0;

        if (blank) {
            rc = writeback_reserve(em, plan);
            if (rc != 0) {
                return rc;
            }
            block = plan->reservations[plan->allocs++].block;
            if (plan->paths == 0) {
                plan->root = block;
            } else {
                plan->children[plan->paths - 1] = block;
            }
        }
        parent = blank ? writeback_blank(em, block, WB_LEAF + level - 1, &rc)
                       : writeback_meta(em, READ_MAP, n->ino, block, WB_LEAF + level - 1, &rc);
        if (!parent) {
            return rc;
        }
        parent->owner = n->ino;
        div = level == 3 ? per * per : (level == 2 ? per : 1u);
        plan->slots[plan->paths] = (rest / div) * 4;
        plan->parents[plan->paths] = parent;
        block = ext2_le32(parent->data + plan->slots[plan->paths]);
        plan->children[plan->paths++] = block;
        rest %= div;
    }
    if (block == 0) {
        rc = writeback_reserve(em, plan);
        if (rc != 0) {
            return rc;
        }
        block = plan->reservations[plan->allocs++].block;
        plan->fresh = 1;
        if (plan->paths) {
            plan->children[plan->paths - 1] = block;
        } else {
            plan->root = block;
        }
    } else if (ext2_zone_check(em, n->ino, "block", block) != 0) {
        return -EIO;
    }
    plan->block = block;
    return 0;
}

/**
 * Plan a piece of `len` bytes at `offset` of `n`: its place in the batch's
 * inode table, -ENOMEM when that is full; the image of its inode's table
 * block, found through the slot getter (`ext2_slot_at`); the superblock's
 * image when the file reaches 2 GiB without `large_file`; and the block
 * mapping, by `writeback_plan_map`.
 */
static int writeback_plan(struct ext2_mount *em, struct ext2_node *n, uint64_t offset, uint32_t len,
                          struct ext2_write_plan *plan)
{
    struct ext2_writeback *wb = em->wb;
    uint64_t at;
    int rc = 0;

    for (plan->node_index = 0; plan->node_index < wb->count; plan->node_index++) {
        if (wb->nodes[plan->node_index] == n) {
            break;
        }
    }
    if (plan->node_index == wb->count && wb->count == EXT2_WB_NODES) {
        return -ENOMEM;
    }
    rc = ext2_slot_at(em, READ_SLOT, n->ino, &at);
    if (rc != 0) {
        return rc;
    }
    plan->table =
        writeback_meta(em, READ_SLOT, n->ino, (uint32_t)(at >> em->block_shift), WB_INODE, &rc);
    if (!plan->table) {
        return rc;
    }
    if (offset + len >= 0x80000000u && !(em->ro_compat & EXT2_RO_LARGE_FILE)) {
        plan->feature =
            writeback_meta(em, READ_SUPER, 0, 1024u >> em->block_shift, WB_FEATURE, &rc);
        if (!plan->feature) {
            return rc;
        }
    }
    rc = writeback_plan_map(em, n, (uint32_t)(offset >> em->block_shift), plan);
    return rc == 0 && (uint32_t)plan->allocs > ext2_node_blocks_room(em, n) ? -EFBIG : rc;
}

/** The batch's image of the plan's data block, a block of inode `owner`:
 * the one it has, or a new one, zeroed for a new block or one the piece of
 * `len` bytes writes whole, and a copy of the cache's block otherwise. 0,
 * -ENOMEM when the table is full, -EIO, or -EAGAIN under a plan
 * (`ext2_block_get`). */
static int writeback_prepare_data(struct ext2_mount *em, uint32_t owner, uint32_t len,
                                  struct ext2_write_plan *plan)
{
    struct ext2_writeback *wb = em->wb;
    struct ext2_image *data;
    int i, rc;

    for (i = 0; i < wb->datas && wb->data[i].block != plan->block; i++) {
    }
    if (i == wb->datas) {
        struct bbuf *b;

        if (i == EXT2_WB_DATA) {
            return -ENOMEM;
        }
        data = &wb->data[i];
        data->data = wb->slot[i];
        data->dirty = 0;
        data->fresh = 0;
        if (!plan->fresh && len != em->block_size) {
            b = ext2_block_get(em, READ_DATA, owner, plan->block, &rc);
            if (!b) {
                return rc;
            }
            k_memcpy(wb->slot[i], b->data + cache_at(em, plan->block), em->block_size);
            writeback_list(wb, data, plan->block, WB_DATA, &wb->datas);
            bcache_release(b);
        } else {
            k_memset(wb->slot[i], 0, em->block_size);
            writeback_list(wb, data, plan->block, WB_DATA, &wb->datas);
            plan->blank = !plan->fresh;
        }
    }
    plan->data = &wb->data[i];
    plan->data->owner = owner;
    plan->data->fresh |= plan->fresh;
    return 0;
}

/**
 * Copy the bytes of the planned piece at `offset`, `len` at `src`, into its
 * data image and return how many the piece then has, the last step that can
 * fail. `src` may be the caller's memory, of which a page may have gone:
 * the copy ends there (`copy_from_buffer`), and the piece is the bytes before
 * it, as the write_end of Linux's `generic_perform_write` takes the bytes
 * its copy moved (mm/filemap.c). 0 when there are none, or when the image is
 * blank and would lose the block's bytes after them; the image is then as
 * it was, or one the caller gives back.
 */
static uint32_t writeback_take(const struct ext2_mount *em, const struct ext2_write_plan *plan,
                               uint64_t offset, const uint8_t *src, uint32_t len)
{
    uint8_t *to = plan->data->data + ((uint32_t)offset & (em->block_size - 1));
    uint32_t left = (uint32_t)copy_from_buffer(to, src, len, BUFFER_NOFAULT);

    return left != 0 && plan->blank ? 0 : len - left;
}

/**
 * Commit a planned piece, with no I/O and nothing that can fail: the reserved
 * blocks taken in their bitmap and descriptor images and in the free count, the
 * pointer path and the inode's pointers and `i_blocks` set, the superblock's
 * `large_file` flag set in its image, and in memory by the drain alone, the
 * inode held by the batch, the data image, which has the piece's `len` bytes
 * (`writeback_take`), marked changed, and the size and times raised. Reads see
 * the piece at once, since `ext2_read_bytes` looks in the images first. The
 * bitmaps, descriptors and superblock it changes are listed among `n`'s shared
 * blocks (`ext2_node_share`), after the batch counts the inode, so that whoever
 * finds the list under `em->share_lock` finds the batch pending too, and leaves
 * the list until the drain has put what it stands for in the cache
 * (`node_blocks_write`, `ext2_device_write_begin`). The caller holds
 * `em->batch` and the locks of the reservations' groups.
 */
static void writeback_commit(struct ext2_mount *em, struct ext2_node *n, uint64_t offset,
                             uint32_t len, struct ext2_write_plan *plan)
{
    struct ext2_writeback *wb = em->wb;
    int i;

    if (plan->node_index == wb->count) {
        uint32_t flags = spin_lock_irqsave(&wb->lock);

        wb->nodes[plan->node_index] = n;
        wb->count++;
        spin_unlock_irqrestore(&wb->lock, flags);
        ext2_node_ref(n, 1);
    }
    for (i = 0; i < plan->allocs; i++) {
        struct ext2_reservation *r = &plan->reservations[i];
        uint8_t *gd = ext2_gd(em, r->group);

        r->bitmap->data[r->bit / 8] |= (uint8_t)(1u << (r->bit % 8));
        r->bitmap->dirty = 1;
        ext2_gd_count_set(gd, EXT2_GD_FREE_BLOCKS, ext2_gd_count(gd, EXT2_GD_FREE_BLOCKS) - 1);
        k_memcpy(r->descriptor->data + (ext2_gd_at(em, r->group) & (em->block_size - 1)), gd,
                 ext2_gd_bytes(em));
        r->descriptor->dirty = 1;
        ext2_node_share_group(em, n, r->group, 0);
        ext2_count_blocks(em, -1, r->block + 1);
    }
    for (i = 0; i < plan->paths; i++) {
        if (ext2_le32(plan->parents[i]->data + plan->slots[i]) != plan->children[i]) {
            LE32_PUT(plan->parents[i]->data + plan->slots[i], plan->children[i]);
            plan->parents[i]->dirty = 1;
        }
    }
    if (plan->feature) {
        ext2_node_share(em, n, 0);
        LE32_PUT(plan->feature->data + (1024u & (em->block_size - 1)) + 100,
                 em->ro_compat | EXT2_RO_LARGE_FILE);
        plan->feature->dirty = 1;
    }
    n->block[plan->root_slot] = plan->root;
    ext2_node_blocks_batch(n, n->blocks + (uint32_t)plan->allocs * (em->block_size / 512));
    plan->data->dirty = 1;
    if (offset + len > n->size) {
        ext2_node_size_batch(n, offset + len);
    }
    ext2_stamp_batch(n, T_MTIME | T_CTIME);
    n->data_changes++;
    plan->table->dirty = 1;
    if (wb->bytes == 0) {
        wb->born = tick_count();
    }
    wb->bytes += len;
    if (current_proc) {
        current_proc->fs_written += len;
    }
}

/**
 * Bring into the cache, with no lock but `n`'s held, what the plan of the
 * piece of `len` bytes at `offset` of `n` reads: the inode's table block, the
 * pointer path, the data block of a partial write, the hint's group's bitmap
 * and descriptor block, and the superblock when the file reaches 2 GiB
 * without `large_file`. A hint only: what is evicted again before the plan
 * costs it a restart.
 */
static void writeback_fetch(struct ext2_mount *em, struct ext2_node *n, uint64_t offset,
                            uint32_t len)
{
    ext2_blk_t block = 0;

    ext2_volume_fetch(em, ext2_inode_offset(em, n->ino) >> em->cache_shift);
    if (ext2_block_at(em, n, (uint32_t)(offset >> em->block_shift), &block) == 0 && block != 0 &&
        len != em->cache_bytes) {
        ext2_volume_fetch(em, cache_block(em, (uint32_t)block));
    }
    ext2_group_fetch(em, ext2_alloc_hint(em));
    if (offset + len >= 0x80000000u && !(em->ro_compat & EXT2_RO_LARGE_FILE)) {
        ext2_volume_fetch(em, 0);
    }
}

/**
 * Plan, prepare and commit one piece, as `ext2_writeback_fit` says, under
 * `em->batch`, the plan taking the locks of the groups it reserves in and
 * giving them back after the commit or the failure. A failure gives back the
 * images the piece took before it returns, in the same step as the plan:
 * once the lock goes, other writers change the tables and the counts. A
 * piece the batch has no room left for, in its bytes or its tables, is
 * -ENOMEM, which only a batch that holds something gives, since an empty
 * one takes any one piece. The bytes committed, fewer than `len` when a
 * later page of the caller's is not there (`writeback_take`), or -errno,
 * -EAGAIN for a block the cache lacks under a plan and -EFAULT for no byte.
 */
static int32_t writeback_try(struct ext2_mount *em, struct ext2_node *n, uint64_t offset,
                             const uint8_t *src, uint32_t len)
{
    struct ext2_writeback *wb = em->wb;
    struct ext2_write_plan plan;
    int old_metas = wb->metas, old_datas = wb->datas;
    uint32_t flags, took;
    int rc;

    ext2_assert_batch_locked(em);
    k_memset(&plan, 0, sizeof(plan));
    if (len > EXT2_WB_BYTES - wb->bytes) {
        return -ENOMEM;
    }
    rc = writeback_plan(em, n, offset, len, &plan);
    if (rc != 0) {
        goto fail;
    }
    rc = writeback_prepare_data(em, n->ino, len, &plan);
    if (rc != 0) {
        goto fail;
    }
    if (em->dev->flags & (BLOCK_GONE | BLOCK_WRITE_FAILED)) {
        rc = -EIO;
        goto fail;
    }
    if (!ext2_admits(em)) {
        rc = -EROFS;
        goto fail;
    }
    took = writeback_take(em, &plan, offset, src, len);
    if (took == 0) {
        rc = -EFAULT;
        goto fail;
    }
    writeback_commit(em, n, offset, took, &plan);
    plan_groups_unlock(em, &plan);
    return (int32_t)took;
fail:
    flags = spin_lock_irqsave(&wb->lock);
    wb->metas = old_metas;
    wb->datas = old_datas;
    spin_unlock_irqrestore(&wb->lock, flags);
    plan_groups_unlock(em, &plan);
    return rc;
}

/**
 * Record a failure `rc` of the batch: the first one's errno kept for the
 * mount's life, the error bit set in memory, the mount made read-only, its
 * `write_error` set when it has none, and the failure recorded for each
 * description's next fsync and syncfs to report (`vfs_wb_err_set`). An open
 * journal is aborted, so that no later commit has what the failure left out;
 * without one the next sync tries again what the disk refused before. A
 * memory refusal alone is returned without recording a failure. Returns `rc`.
 */
int ext2_writeback_error(struct ext2_mount *em, int rc)
{
    struct ext2_writeback *wb = em->wb;
    struct jbd2 *j;

    if (rc == -ENOMEM && !(em->dev->flags & (BLOCK_GONE | BLOCK_WRITE_FAILED))) {
        return rc;
    }
    if (wb) {
        uint32_t flags = spin_lock_irqsave(&wb->lock);

        if (!wb->error) {
            wb->error = rc;
        }
        spin_unlock_irqrestore(&wb->lock, flags);
    }
    (void)ext2_state_change(em, EXT2_ERROR_FS, 0);
    if (vfs_mount_stop(em->mnt, rc)) {
        klog(KLOG_WARN, "ext2", "writeback: error %d: remounting read-only", -rc);
    }
    vfs_wb_err_set(em->mnt, rc);
    bcache_refused_again(em->dev);
    j = ext2_journal_try(em);
    if (j) {
        jbd2_abort(j, rc);
        ext2_journal_let(em);
    }
    return rc;
}

/** The batch's changed images at or past the stage a drain is at: the
 * buffers a drain takes from the cache. */
static uint32_t writeback_dirty(const struct ext2_writeback *wb)
{
    uint32_t n = 0;
    int i;

    for (i = 0; i < wb->datas; i++) {
        n += wb->data[i].dirty && wb->data[i].stage >= wb->stage;
    }
    for (i = 0; i < wb->metas; i++) {
        n += wb->meta[i].dirty && wb->meta[i].stage >= wb->stage;
    }
    return n;
}

/** Mark dirty the held buffer `b` that a drain copied image `im` into: a
 * pointer block at the level its stage is for, a block of its file, or a
 * shared block, which clears a tag a freed block kept. A buffer of several
 * blocks has no level, since the others' bytes are no pointers: a journal
 * orders the writes of such a volume. Whose data a block has goes with it
 * (`bcache_data`). */
static void drain_mark(const struct ext2_mount *em, struct bbuf *b, const struct ext2_image *im)
{
    if (em->block_size == em->cache_bytes && im->stage >= WB_LEAF && im->stage < WB_FEATURE) {
        bcache_dirty_pointer(b, im->owner, im->stage - WB_LEAF + 1);
    } else if (im->owner || b->owner) {
        bcache_dirty_owned(b, im->owner);
    } else {
        bcache_dirty(b);
    }
    if (im->stage == WB_DATA && im->owner) {
        bcache_data(b, cache_at(em, im->block), em->block_size, im->owner, im->fresh);
    }
}

/** The group whose block bitmap is the block of the image `im` of the
 * allocation stage, or `em->groups` for an image of another block, such as
 * a descriptor block. A group's bitmap lies in the group, as the mount
 * checks. */
static uint32_t drain_bitmap_group(const struct ext2_mount *em, const struct ext2_image *im)
{
    uint32_t g, bit;

    if (im->stage != WB_ALLOC || im->block < em->first_data || im->block >= em->blocks) {
        return em->groups;
    }
    g = ext2_group_of(em, im->block, &bit);
    return ext2_gd_place(em, g, EXT2_BLOCK_BITMAP) == im->block ? g : em->groups;
}

/** Whether SIGKILL may end the calling thread's write: it has a process
 * and runs no loop device's transfer (`device_io`), whose write is the
 * device's, which the cache above it owes and a refusal would fail, making
 * that file system read-only. */
static int write_killable(void)
{
    return current_proc && current_proc->device_io == 0;
}

/** Whether the calling thread has SIGKILL pending in its own set, where a
 * signal that ends its process puts one for every thread (`sig_group_end`):
 * Linux's `fatal_signal_pending`, which the core file's writer reads too
 * (`core_file_put`). 0 for a caller `write_killable` refuses. */
int ext2_write_killed(void)
{
    return write_killable() && (current_proc->sig_pending & KSIG_BIT(SIGKILL)) != 0;
}

/**
 * Take `em->batch` for a writer, which SIGKILL ends: in the lock's line
 * (`ext2_batch_lock_killable`), and pending once the lock is held, since a
 * take that finds the lock free waits for nothing. A caller
 * `write_killable` refuses waits as `ext2_batch_lock` does. 0 with the lock
 * held, or -EINTR without it.
 */
static int batch_take(struct ext2_mount *em)
{
    if (!write_killable()) {
        ext2_batch_lock(em);
        return 0;
    }
    if (ext2_batch_lock_killable(em) != 0) {
        return -EINTR;
    }
    if (ext2_write_killed()) {
        ext2_batch_unlock(em);
        return -EINTR;
    }
    return 0;
}

/** Whether another process holds in the cache a block the drain will copy
 * into, a changed image at or past the drain's stage, as a sync or an
 * fsync does while it writes the block; the first such block goes in
 * `*blk`. The caller holds `em->batch`. */
static int drain_busy(struct ext2_mount *em, uint32_t *blk)
{
    struct ext2_writeback *wb = em->wb;
    const struct ext2_image *im;
    int i;

    for (i = 0; i < wb->datas + wb->metas; i++) {
        im = i < wb->datas ? &wb->data[i] : &wb->meta[i - wb->datas];
        if (im->dirty && im->stage >= wb->stage &&
            bcache_busy(em->dev, cache_block(em, im->block))) {
            *blk = (uint32_t)cache_block(em, im->block);
            return 1;
        }
    }
    return 0;
}

/**
 * Take `em->batch` for a drain once no other process holds a block it will
 * copy into, waiting for each such block with the lock let go, PLAN_TRIES
 * times before the drain waits under it; a strict mount takes it at once.
 * A `killable` caller, a writer waiting for room, gives up at SIGKILL
 * (`ext2_write_killed`): in the lock's line and once it holds the lock
 * (`batch_take`), so after `bcache_reserve`'s writes too, and in the wait
 * for a held block (`bcache_wait_unheld_killable`). 0 with the lock held,
 * the batch emptied by another meanwhile or not, or -EINTR without it.
 */
static int drain_lock(struct ext2_mount *em, int killable)
{
    uint32_t busy;
    int tries, rc;

    for (tries = 0;; tries++) {
        if (!killable) {
            ext2_batch_lock(em);
        } else if ((rc = batch_take(em)) != 0) {
            return rc;
        }
        if (!em->wb->count || ext2_em_strict(em) || tries >= PLAN_TRIES || !drain_busy(em, &busy)) {
            return 0;
        }
        ext2_batch_unlock(em);
        if (!killable || !write_killable()) {
            bcache_wait_unheld(em->dev, busy);
        } else if (bcache_wait_unheld_killable(em->dev, busy) != 0) {
            return -EINTR;
        }
    }
}

/** Publish the changed inodes of table image `im` after its cache buffer
 * is dirtied. The caller holds `em->batch` and that buffer. Other stages
 * have no inode marks; a failed drain retains the unpublished bits. */
static void drain_inode_marks(struct ext2_mount *em, const struct ext2_image *im)
{
    struct ext2_writeback *wb = em->wb;
    int i;

    if (im->stage != WB_INODE) {
        return;
    }
    for (i = 0; i < wb->count; i++) {
        struct ext2_node *n = wb->nodes[i];

        if ((wb->inode_dirty & (1u << i)) &&
            ext2_inode_offset(em, n->ino) >> em->block_shift == im->block) {
            ext2_node_meta_dirty(em, n);
            wb->inode_dirty &= ~(1u << i);
        }
    }
}

/** The cache's buffer for a drain to copy the image of block `block` into,
 * held, which is read first when the block is a part of it; NULL with `*rc`
 * set, as `ext2_cache_get` gives it, or -EIO for a block past the device. */
static struct bbuf *drain_buffer(struct ext2_mount *em, uint32_t block, int *rc)
{
    struct bbuf *b =
        ext2_cache_get(em, cache_block(em, block), em->block_size == em->cache_bytes, rc);

    if (b && cache_at(em, block) + em->block_size > b->bytes) {
        bcache_release(b);
        *rc = -EIO;
        return 0;
    }
    return b;
}

/**
 * Write the batch out, stage by stage, under `em->batch`, which the caller
 * holds and keeps: the inodes encoded into their table images, then each
 * stage's changed images copied into the cache, from the allocation bitmaps
 * and descriptors through the data, the pointer blocks and the superblock to
 * the inode tables, a file's data and pointer blocks tagged as its own and
 * each pointer block marked at its level after the blocks below it, so that
 * the cache writes it after them (`bcache_dirty_pointer`). A block bitmap
 * is copied under its group's lock, once a free's cleared bits in the
 * cache's block are on the device (`ext2_bitmap_turn`), so that the set bits
 * of the image are not marked `after`, behind the pointer and table blocks
 * that name their blocks. The `large_file` flag is set in memory after its
 * stage, once block 0 in the cache has it, as `large_file_flag` sets it: a
 * file the batch does not hold is stored with no wait for a flag that only an
 * image has. No buffer is held
 * across a sync, which may reach a backing file. Changed inode fields are
 * kept in `inode_dirty`, a bit per node, across a failed drain; each mark is
 * published under `em->share_lock` only after its table image is dirty in
 * the cache.
 *
 * On a mount that writes back the copies are all the work, since the caller
 * made the cache's room and waited out others' holds of the blocks
 * (`drain_enter`); so the lock waits on the disk only for what others took
 * meanwhile. Every EXT2_SERVICE_BLOCKS copies the drain offers the processor,
 * with no buffer held: the point is the one where the next `ext2_cache_get` may
 * sleep, and `em->batch` keeps the batch while others run. A cache refusal
 * waits for reclaim and retries the same image. A strict mount holds the lock
 * across its ordered writes, as its option asks: each stage is synced and
 * flushed before the next enters the cache, so that a sync or an eviction can
 * write only a stage whose dependencies are on the medium.
 *
 * At the end the batch is emptied and its inodes, whose holds the caller
 * puts with the lock let go (`drain_release`), go in `held`, their number
 * in `*held_count`, 0 when the batch was empty. A failure keeps the images
 * and the stage, so that the next drain resumes there, and is recorded by
 * `ext2_writeback_error`. 0, or -errno.
 */
static int drain_stages(struct ext2_mount *em, struct ext2_node **held, int *held_count)
{
    struct ext2_writeback *wb = em->wb;
    uint32_t copied = 0, flags;
    int i, count, rc;

    *held_count = 0;
    if (!wb->count) {
        return 0;
    }
    for (i = 0; i < wb->count; i++) {
        struct ext2_node *n = wb->nodes[i];
        uint64_t at = ext2_inode_offset(em, n->ino);
        struct ext2_image *im = writeback_find(wb, (uint32_t)(at >> em->block_shift));

        if (ext2_inode_encode(em, n, im->data + ((uint32_t)at & (em->block_size - 1)),
                              em->inode_size > EXT2_GOOD_OLD ? EXT2_LARGE : EXT2_GOOD_OLD)) {
            wb->inode_dirty |= 1u << i;
        }
    }
    for (; wb->stage <= WB_INODE; wb->stage++) {
        struct ext2_image *images = wb->stage == WB_DATA ? wb->data : wb->meta;
        int wrote = 0;

        count = wb->stage == WB_DATA ? wb->datas : wb->metas;
        rc = ext2_em_sync(em);
        if (rc != 0) {
            goto fail;
        }
        for (i = 0; i < count; i++) {
            struct ext2_image *im = &images[i];
            uint32_t g = em->groups;
            struct bbuf *b;

            if (!im->dirty || im->stage != wb->stage) {
                continue;
            }
            if (wb->stage == WB_ALLOC && (g = drain_bitmap_group(em, im)) != em->groups) {
                rc = ext2_bitmap_turn(em, g);
                if (rc != 0) {
                    goto fail;
                }
            }
            b = drain_buffer(em, im->block, &rc);
            if (!b) {
                if (g != em->groups) {
                    ext2_group_unlock(em, g);
                }
                goto fail;
            }
            k_memcpy(b->data + cache_at(em, im->block), im->data, em->block_size);
            drain_mark(em, b, im);
            drain_inode_marks(em, im);
            bcache_release(b);
            if (g != em->groups) {
                ext2_group_unlock(em, g);
            }
            wrote = 1;
            if (++copied % EXT2_SERVICE_BLOCKS == 0) {
                sched_service_point();
            }
        }
        if (wrote) {
            rc = ext2_em_sync(em);
            if (rc == 0 && ext2_em_strict(em)) {
                rc = block_flush(em->dev);
            }
            if (rc != 0) {
                goto fail;
            }
            if (wb->stage == WB_FEATURE) {
                (void)ext2_feature_add(em, &em->ro_compat, EXT2_RO_LARGE_FILE);
            }
        }
    }
    for (i = 0; i < wb->count; i++) {
        held[i] = wb->nodes[i];
    }
    *held_count = wb->count;
    flags = spin_lock_irqsave(&wb->lock);
    wb->count = wb->datas = wb->metas = 0;
    spin_unlock_irqrestore(&wb->lock, flags);
    wb->bytes = 0;
    wb->stage = 0;
    return 0;
fail:
    return ext2_writeback_error(em, rc);
}

/** Put the `count` holds a drain took off the batch's inodes `held` and
 * balance the cache (`ext2_em_balance`), with `em->batch` let go, since a
 * last put may free an inode. Nothing for a count of 0. */
static void drain_release(struct ext2_mount *em, struct ext2_node **held, int count)
{
    int i;

    for (i = 0; i < count; i++) {
        ext2_put(em->mnt, held[i]);
    }
    if (count) {
        ext2_em_balance(em);
    }
}

/**
 * Make ready for a drain and take `em->batch` for it: a removed device
 * fails at once, recorded (`ext2_writeback_error`); a `killable` caller
 * with SIGKILL pending gives up before any write; on a mount that writes
 * back the cache first writes dirty victims with no lock taken until it can
 * give a buffer for each copy without a write (`bcache_reserve`); and the
 * lock is taken as `drain_lock` says, `killable` or not. 0 with the lock
 * held, or -EIO or -EINTR without it.
 */
static int drain_enter(struct ext2_mount *em, int killable)
{
    if (em->dev->flags & BLOCK_GONE) {
        return ext2_writeback_error(em, -EIO);
    }
    if (killable && ext2_write_killed()) {
        return -EINTR;
    }
    if (!ext2_em_strict(em)) {
        (void)bcache_reserve(em->dev, writeback_dirty(em->wb));
    }
    return drain_lock(em, killable);
}

/**
 * Write the batch out (`drain_stages`), its inodes' holds put and the cache
 * balanced after the lock goes (`drain_release`). A removed device fails at
 * once, also with nothing in the batch. The caller holds no `em->batch`. When
 * `node` is given, the batch must still hold it after taking the lock. 0, or
 * -errno.
 */
static int writeback_drain(struct ext2_mount *em, const struct ext2_node *node)
{
    struct ext2_node *held[EXT2_WB_NODES];
    int count, rc;

    if (!(em->dev->flags & BLOCK_GONE) && !ext2_batch_pending(em)) {
        return 0;
    }
    rc = drain_enter(em, 0);
    if (rc != 0) {
        return rc;
    }
    if (node && !ext2_writeback_holds(em, node)) {
        ext2_batch_unlock(em);
        return 0;
    }
    rc = drain_stages(em, held, &count);
    ext2_batch_unlock(em);
    drain_release(em, held, count);
    return rc;
}

/** Drain the mount's file-write batch. Returns 0 or a negative errno. */
int ext2_writeback_drain(struct ext2_mount *em)
{
    return writeback_drain(em, NULL);
}

/** Drain a batch that holds `node` when an open description releases it.
 * The description keeps the node alive. The membership check takes only
 * the lists' spinlock, so an unrelated batch need not finish first.
 * A removed device still reports its error. */
void ext2_writeback_close(struct ext2_mount *em, const struct ext2_node *node)
{
    struct ext2_writeback *wb = em->wb;
    uint32_t flags;
    int held = 0;

    if (wb && ext2_batch_pending(em)) {
        flags = spin_lock_irqsave(&wb->lock);
        held = ext2_writeback_holds(em, node);
        spin_unlock_irqrestore(&wb->lock, flags);
    }
    if (held || (em->dev->flags & BLOCK_GONE)) {
        (void)writeback_drain(em, node);
    }
}

/**
 * Whether the write of `count` bytes at `offset` of `n` may join the batch:
 * 1 for an overwrite of blocks the file has inside its size, or an append
 * that starts at the size on a block boundary or in a last block the file
 * has; 0 for any other write, which drains the batch first and after each
 * block; or the errors of `ext2_block_at`.
 */
int ext2_writeback_contiguous(struct ext2_mount *em, struct ext2_node *n, uint64_t offset,
                              uint32_t count)
{
    uint32_t first, last, i;
    ext2_blk_t block;
    int rc;

    if (offset > n->size || (offset < n->size && count > n->size - offset)) {
        return 0;
    }
    if (offset == n->size && !((uint32_t)offset & (em->block_size - 1))) {
        return 1;
    }
    first = (uint32_t)(offset >> em->block_shift);
    last = offset == n->size ? first : (uint32_t)((offset + count - 1) >> em->block_shift);
    for (i = first; i <= last; i++) {
        rc = ext2_block_at(em, n, i, &block);
        if (rc != 0) {
            return rc;
        }
        if (!block) {
            return 0;
        }
    }
    return 1;
}

/* One step of the walk below: a block pointer, its level (0 for a data
 * block), and the first and last data indexes, both included and counted
 * from the start of its subtree, that the step covers. */
struct writeback_step {
    uint32_t block;
    int level;
    uint32_t first;
    uint32_t last;
};

/**
 * Add to `*need` the blocks `n` lacks under `step`. An absent subtree needs
 * its data blocks and every pointer block covering the range, each counted
 * once by dividing both ends of the range at each level, also when the
 * range crosses a leaf or a higher boundary. A present pointer block is read,
 * the batch's accepted allocations included, and its children counted. 0,
 * or -EIO, with the error bit set and a record, for a block out of range.
 */
static int writeback_missing(struct ext2_mount *em, const struct ext2_node *n,
                             const struct writeback_step *step, uint64_t *need)
{
    uint32_t per = em->block_size / 4;
    uint32_t block = step->block;
    uint32_t first = step->first;
    uint32_t last = step->last;
    int level = step->level;
    uint32_t span = 1, i;
    int depth;

    if (block == 0) {
        *need += last - first + 1;
        while (level-- > 0) {
            first /= per;
            last /= per;
            *need += last - first + 1;
        }
        return 0;
    }
    if (level == 0) {
        return ext2_zone_check(em, n->ino, "block", block);
    }
    for (depth = 1; depth < level; depth++) {
        span *= per;
    }
    for (i = first / span; i <= last / span; i++) {
        uint8_t raw[4];
        uint32_t begin = i == first / span ? first % span : 0;
        uint32_t end = i == last / span ? last % span : span - 1;
        int rc;

        rc = ext2_read_bytes(em, READ_MAP, n->ino,
                             (uint64_t)block * em->block_size + (uint64_t)i * 4, raw, 4);
        if (rc == 0) {
            struct writeback_step under;

            under.block = ext2_le32(raw);
            under.level = level - 1;
            under.first = begin;
            under.last = end;
            rc = writeback_missing(em, n, &under, need);
        }
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

/** Whether the blocks the write of `count` bytes at `offset` of `n` lacks,
 * data and pointer blocks, fit the free count, less the reserved blocks for
 * a caller that is not privileged (`ext2_blocks_fit`): 0, -ENOSPC, or the
 * errors of `writeback_missing`. */
int ext2_writeback_space(struct ext2_mount *em, struct ext2_node *n, uint64_t offset,
                         uint32_t count)
{
    uint32_t first = (uint32_t)(offset >> em->block_shift);
    uint32_t last = (uint32_t)((offset + count - 1) >> em->block_shift);
    uint32_t base = 0, span = 1, slot;
    uint64_t need = 0;
    int level = 0;

    for (slot = 0; slot < EXT2_NDIR + 3 && base <= last; slot++) {
        if (slot >= EXT2_NDIR) {
            span *= em->block_size / 4;
            level++;
        }
        if (first < base + span) {
            uint32_t begin = first > base ? first - base : 0;
            uint32_t end = last < base + span ? last - base : span - 1;
            struct writeback_step step;
            int rc;

            step.block = n->block[slot];
            step.level = level;
            step.first = begin;
            step.last = end;
            rc = writeback_missing(em, n, &step, &need);

            if (rc != 0) {
                return rc;
            }
            if (!ext2_blocks_fit(em, need)) {
                return -ENOSPC;
            }
        }
        base += span;
    }
    return 0;
}

/**
 * Accept one piece of a write, `len` bytes from `src` at `offset` of `n`
 * within one block: planned, its data image prepared, and committed. No
 * image readers see changes until every read and reservation has
 * succeeded, and a piece that fails gives back the images it took. A
 * removed device or one that failed a write is -EIO, and a mount made
 * read-only, by a failed write or a fault, -EROFS. A caller with SIGKILL
 * pending is -EINTR, with nothing committed, when the signal is seen before
 * anything is tried, in the line for `em->batch` or once it is held
 * (`batch_take`), or before the piece is tried after a drain. `src` may be
 * a user buffer, of which nothing is brought in under these locks: the
 * piece ends at a page that is not there, and is -EFAULT with nothing
 * committed when that is the first (`writeback_try`).
 *
 * What the plan reads is fetched first with `em->batch` let go
 * (`writeback_fetch`). Under its locks the plan reads only what the cache
 * has and nobody holds; a block it lacks or another holds gives the piece
 * back, lets the locks go, fetches the block or waits for it and starts
 * again, and after PLAN_TRIES such starts the plan reads under the locks,
 * one request.
 *
 * A piece the batch has no room for waits for one drain, as Linux's writer
 * waits in `balance_dirty_pages` (mm/page-writeback.c) and is never refused
 * for dirty memory. The drain and the piece's next try run under one hold of
 * `em->batch`, the plan reading under it, so that no other writer fills the
 * batch between them: the piece then goes into a batch that is empty, which
 * takes any one piece, and is never refused for room. So a writer that finds
 * the batch full progresses after one drain however many others write, and
 * -ENOMEM, which only a full batch gives, never comes back. The wait ends at
 * SIGKILL, as Linux's sleep there is TASK_KILLABLE and
 * `generic_perform_write` checks `fatal_signal_pending` after it: in each of
 * the drain's waits, for a buffer another holds or in the lock's line, and
 * once it holds the lock (`drain_lock`), the drain left to another writer,
 * and after the drain, before the piece is tried, so that a killed writer
 * lets its node's lock go without committing the waiting piece. A drain
 * under way, this writer's or another's, runs to its end, since one stopped
 * midway would be a failure the mount records. The caller holds `n`'s lock
 * and not `em->batch`. The bytes committed, or -errno: `writeback_try`'s
 * or the drain's.
 */
int32_t ext2_writeback_fit(struct ext2_mount *em, struct ext2_node *n, uint64_t offset,
                           const uint8_t *src, uint32_t len)
{
    struct ext2_node *held[EXT2_WB_NODES];
    uint64_t missed;
    int32_t rc;
    int tries, count;

    if (ext2_write_killed()) {
        return -EINTR;
    }
    writeback_fetch(em, n, offset, len);
    for (tries = 0;; tries++) {
        rc = batch_take(em);
        if (rc != 0) {
            return rc;
        }
        ext2_plan_begin(em, tries);
        rc = writeback_try(em, n, offset, src, len);
        missed = ext2_plan_end(em);
        ext2_batch_unlock(em);
        if (rc == -ENOMEM) {
            break;
        }
        if (rc != -EAGAIN) {
            return rc;
        }
        ext2_volume_fetch(em, missed);
    }
    rc = drain_enter(em, 1);
    if (rc != 0) {
        return rc;
    }
    rc = drain_stages(em, held, &count);
    if (rc == 0 && ext2_write_killed()) {
        rc = -EINTR;
    } else if (rc == 0) {
        ext2_plan_begin(em, PLAN_TRIES);
        rc = writeback_try(em, n, offset, src, len);
        (void)ext2_plan_end(em);
    }
    ext2_batch_unlock(em);
    drain_release(em, held, count);
    return rc;
}

/** Drain the batch after a piece when the write is `synchronous` or the
 * batch's bytes, images or inodes have run out. 0 or the drain's error. */
int ext2_writeback_room(struct ext2_mount *em, int synchronous)
{
    const struct ext2_writeback *wb = em->wb;

    if (synchronous || wb->bytes >= EXT2_WB_BYTES || wb->datas == EXT2_WB_DATA ||
        wb->metas == EXT2_WB_META || wb->count == EXT2_WB_NODES) {
        return ext2_writeback_drain(em);
    }
    return 0;
}

/**
 * Set up the file-write batch and clear the superblock's valid bit on the
 * medium, before the mount is published or made writable.
 *
 * Each buffer is one page of the heap, which is one cache block, so no
 * buffer needs pages next to another's. The heap refuses a page at the
 * reserve without reclaiming, and the batch takes EXT2_WB_DATA + EXT2_WB_META
 * of them in a row, so a refused page is asked for again once reclaim has had
 * a turn (`ext2_mount_again`), as Linux's allocator reclaims before it refuses
 * a page: on a machine of 32 MiB a mount failed here with the caches holding
 * 168 frames. A mount that cannot have them all, its caller being ended or the
 * device lost, fails with ENOMEM, gives back what it took and leaves `em->wb`
 * NULL, so that a later remount sets the batch up again. 0, -ENOMEM, or the
 * error of `ext2_sb_store`, after which the batch stays.
 */
int ext2_writeback_init(struct ext2_mount *em)
{
    struct ext2_writeback *wb = ext2_mount_zalloc(em, sizeof(*wb));
    int i;

    if (!wb) {
        return -ENOMEM;
    }
    spin_lock_init(&wb->lock, "ext2 batch lists");
    for (i = 0; i < EXT2_WB_DATA + EXT2_WB_META; i++) {
        do {
            wb->slot[i] = kalloc_pages(1, 0);
        } while (!wb->slot[i] && ext2_mount_again(em, -ENOMEM));
        if (!wb->slot[i]) {
            ext2_writeback_free(wb);
            return -ENOMEM;
        }
    }
    em->wb = wb;
    (void)ext2_state_change(em, 0, EXT2_VALID_FS);
    return ext2_sb_store(em);
}
