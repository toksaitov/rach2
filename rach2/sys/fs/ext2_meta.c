/*
 * ext2_meta.c: the blocks of an ext2 volume through the cache: a plan's reads,
 * the read of each kind of block with its checks, and the writes by owner.
 */

#include "ext2_internal.h"
#include "../lib/kirq.h"
#include "../mm/pressure.h"

/**
 * Begin a plan on mount `em`, try `tries` of PLAN_TRIES: until
 * `ext2_plan_end`, the caller's reads of a block the cache lacks or another
 * holds answer -EAGAIN (`volume_get`), for it to fetch with its locks
 * let go. The last try, and a caller with no process, reads as any caller
 * does. The mark is the thread's (`fs_plan` in process.h), so that plans in
 * two groups of one mount run at once.
 */
void ext2_plan_begin(struct ext2_mount *em, int tries)
{
    if (current_proc) {
        current_proc->fs_plan = tries < PLAN_TRIES ? em : 0;
        current_proc->fs_missed = 0;
    }
}

/** End the caller's plan; returns the block its last -EAGAIN asked for. */
uint64_t ext2_plan_end(struct ext2_mount *em)
{
    (void)em;
    if (!current_proc) {
        return 0;
    }
    current_proc->fs_plan = 0;
    return current_proc->fs_missed;
}

/** Whether the caller plans on mount `em`. */
static int planning(const struct ext2_mount *em)
{
    return current_proc && current_proc->fs_plan == em;
}

/** Whether the planner must give block `blk` back to fetch it with
 * its locks let go: the cache lacks it, or another process holds it, a
 * sync or an fsync writing it among them, whose request the get would wait
 * out under the lock. */
static int plan_lacks(struct ext2_mount *em, uint64_t blk)
{
    return !bcache_ready(em->dev, blk);
}

/** Whether `dev` failed a write or is gone. */
static int device_lost(const block_device_t *dev)
{
    return (dev->flags & (BLOCK_GONE | BLOCK_WRITE_FAILED)) != 0;
}

/** Whether the mount's device failed a write or is gone, which no wait for
 * a buffer ends. */
int ext2_device_lost(const struct ext2_mount *em)
{
    return device_lost(em->dev);
}

/** `ext2_memory_wait` for a request on `dev`, which may have no mount yet. */
static int memory_wait_on(const block_device_t *dev)
{
    if (!kirq_enabled() || device_lost(dev)) {
        return 0;
    }
    if (current_proc && !current_proc->reclaiming) {
        mem_balance();
    }
    sched_give_way();
    return 1;
}

/**
 * Give reclaim and the holders of memory a turn after a refusal, for a request
 * on `em` that the caller makes again, since its operation can neither fail
 * there nor go on without: Linux asks its allocator for such memory with
 * __GFP_NOFAIL. A caller that is itself reclaiming does not enter reclaim
 * again. The caller's locks are kept, and it holds no spinlock. 1, or 0 at once
 * where no wait may be made, with interrupts off, or would help nobody, once
 * the device has failed or gone.
 */
int ext2_memory_wait(const struct ext2_mount *em)
{
    return memory_wait_on(em->dev);
}

/* The tables a mount keeps may take this part of the frames and of the heap. */
#define EXT2_TABLE_SHARE 4

/** Whether the descriptors in memory and the map of the volume's own blocks,
 * which grow with the volume, stay within their share of the machine
 * (EXT2_TABLE_SHARE). */
static int tables_fit(const struct ext2_mount *em)
{
    uint32_t pages = em->groups / EXT2_GD_PAGE + em->zones.pages;

    return pages <= frame_total_count() / EXT2_TABLE_SHARE &&
           pages <= kheap_region_pages() / EXT2_TABLE_SHARE;
}

/**
 * Whether a mount, or a remount to write, asks again for the memory that a step
 * of it was refused, which answered `rc`: after -ENOMEM, once reclaim has had a
 * turn (`ext2_memory_wait`), since the heap refuses a page at the reserve
 * without reclaiming, while the caches still hold frames, where Linux's
 * allocator reclaims first. 0 for another `rc`, for a caller that is being
 * ended, where no wait may be made or would help, and for a volume whose tables
 * need more than their share of the machine, which reclaim may never give.
 */
int ext2_mount_again(const struct ext2_mount *em, int rc)
{
    return rc == -ENOMEM && tables_fit(em) && !ext2_write_killed() && ext2_memory_wait(em);
}

/** The record of a mount of `dev`, all zeros but the device, asked for until
 * the heap has it, as the memory that the mount needs after it is
 * (`ext2_mount_again`), or NULL. */
struct ext2_mount *ext2_mount_record(block_device_t *dev)
{
    struct ext2_mount *em;

    do {
        em = kzalloc(sizeof(*em));
    } while (!em && !ext2_write_killed() && memory_wait_on(dev));
    if (em) {
        em->dev = dev;
    }
    return em;
}

/** `size` bytes of zeros for a mount, asked for until the heap has them
 * (`ext2_mount_again`), or NULL. */
void *ext2_mount_zalloc(const struct ext2_mount *em, uint32_t size)
{
    void *p;

    do {
        p = kzalloc(size);
    } while (!p && ext2_mount_again(em, -ENOMEM));
    return p;
}

struct bbuf *ext2_cache_get(struct ext2_mount *em, uint64_t blk, int blank, int *rc)
{
    struct bbuf *b;

    do {
        b = bcache_get_status(em->dev, blk, blank, rc);
        if (b || *rc != -ENOMEM) {
            return b;
        }
    } while (ext2_memory_wait(em));
    *rc = ext2_device_lost(em) ? -EIO : -ENOMEM;
    return 0;
}

/**
 * Cache block `blk` of the volume, held, as `ext2_cache_get` gives it. While
 * the caller plans (`ext2_plan_begin`), a block the cache lacks or another
 * holds is not waited for: NULL with `*rc` -EAGAIN and the block in the
 * thread's `fs_missed`, for it to fetch with its locks let go. NULL with -EIO
 * for a failed read, or -ENOMEM for a cache with no buffer to give a caller
 * that may not sleep. Only the read primitive calls it (`ext2_block_get`,
 * `ext2_read_bytes`).
 */
static struct bbuf *volume_get(struct ext2_mount *em, uint64_t blk, int *rc)
{
    if (planning(em) && plan_lacks(em, blk)) {
        current_proc->fs_missed = blk;
        *rc = -EAGAIN;
        return 0;
    }
    return ext2_cache_get(em, blk, 0, rc);
}

/** Whether the batch has all of cache block `blk`: where the volume's blocks
 * are smaller it may have a part, and the rest is still to be read. */
static int batch_has(struct ext2_mount *em, uint64_t blk)
{
    return em->block_size == em->cache_bytes && ext2_writeback_has(em, (uint32_t)blk);
}

/** Whether a plan may go on to write a block it read none of: -EAGAIN with
 * cache block `blk` in the thread's `fs_missed`, under a plan, when neither the
 * cache nor the batch has it or another process holds it in the cache, and 0
 * otherwise. */
int ext2_plan_has(struct ext2_mount *em, uint64_t blk)
{
    if (planning(em) && plan_lacks(em, blk) && (!batch_has(em, blk) || bcache_busy(em->dev, blk))) {
        current_proc->fs_missed = blk;
        return -EAGAIN;
    }
    return 0;
}

/** Bring cache block `blk` into the cache when neither it nor the batch has
 * it, or wait until the hold another process has on it ends, sleeping on the
 * disk and, for a buffer, on reclaim (`ext2_cache_get`); the caller holds no
 * buffer, no group's lock and not `em->batch`. A failed read is left for the
 * caller's own read to meet. */
void ext2_volume_fetch(struct ext2_mount *em, uint64_t blk)
{
    struct bbuf *b;
    int rc;

    if (bcache_ready(em->dev, blk)) {
        return;
    }
    bcache_wait_unheld(em->dev, blk);
    if (batch_has(em, blk) || bcache_cached(em->dev, blk)) {
        return;
    }
    b = ext2_cache_get(em, blk, 0, &rc);
    if (b) {
        bcache_release(b);
    }
}

/*
 * What the read primitive does for each kind of block it reads (READ_ in
 * ext2_internal.h): the name of the block in a record, whether the block
 * must lie in the data zone before it is read, which is refused, logged and
 * reported otherwise (`ext2_zone_check`), and whether a failed read is
 * logged and reported to the mount's policy (`ext2_mark_error`). The Linux
 * line each row follows is in ext2.Readme.md's kind table. -EAGAIN under a
 * plan is no failure and passes unreported for every kind.
 */
static const struct read_rule {
    const char *what;
    int zone;
    int report;
} read_rules[READ_KINDS] = {

    {"block", 0, 0},            /* READ_QUIET */
    {"block", 0, 0},            /* READ_DATA */
    {"table block", 0, 1},      /* READ_SLOT */
    {"bitmap block", 0, 1},     /* READ_BITMAP */
    {"descriptor block", 0, 1}, /* READ_DESC */
    {"superblock", 0, 1},       /* READ_SUPER */
    {"pointer block", 1, 0},    /* READ_MAP */
    {"pointer block", 1, 1},    /* READ_RECLAIM */
    {"attribute block", 1, 0},  /* READ_ATTR */
    {"attribute block", 1, 1},  /* READ_ATTR_FREE */
};

/**
 * Refuse block `b`, which inode `ino` names as `what`, when it may not be that
 * inode's (`ext2_run_ok`): logged as `ext2: inode N: WHAT B is out of
 * range`, reported to the mount's policy (`ext2_mark_error`) and -EIO, as
 * Linux's `ext2_error` reports a block outside the data zone. 0 for a block
 * that may hold data. The caller holds no buffer.
 */
int ext2_zone_check(struct ext2_mount *em, uint32_t ino, const char *what, ext2_blk_t b)
{
    if (ext2_run_ok(em, ino, b, 1)) {
        return 0;
    }
    klog(KLOG_WARN, "ext2", "inode %d: %s %llu is out of range", (int)ino, what, (uint64_t)b);
    ext2_mark_error(em);
    return -EIO;
}

/** The rule of `kind` before a read of block `b` of inode `ino`: 0, or
 * -EIO reported for a block outside the data zone. */
static int read_before(struct ext2_mount *em, int kind, uint32_t ino, ext2_blk_t b)
{
    return read_rules[kind].zone ? ext2_zone_check(em, ino, read_rules[kind].what, b) : 0;
}

/** The rule of `kind` after a read of block `b` of inode `ino`, or of no
 * inode at 0, that failed with `rc`: an -EIO logged and reported when the
 * kind reports one; -EAGAIN never. Returns `rc`. The caller holds no
 * buffer. */
static int read_failed(struct ext2_mount *em, int kind, uint32_t ino, ext2_blk_t b, int rc)
{
    if (rc != -EIO || !read_rules[kind].report) {
        return rc;
    }
    if (ino != 0) {
        klog(KLOG_WARN, "ext2", "inode %d: %s %llu cannot be read", (int)ino, read_rules[kind].what,
             (uint64_t)b);
    } else {
        klog(KLOG_WARN, "ext2", "%s %llu cannot be read", read_rules[kind].what, (uint64_t)b);
    }
    ext2_mark_error(em);
    return rc;
}

/**
 * The cache's block that holds block `b` of the volume, held, read as a block
 * of kind `kind` of inode `ino`, or of no inode at 0: the kind's rules before
 * and after the read (`read_rules`), then `volume_get`. NULL with `*rc` set:
 * -EIO for a block refused, one past the device or a failed read, or -EAGAIN
 * under a plan.
 */
struct bbuf *ext2_block_get(struct ext2_mount *em, int kind, uint32_t ino, ext2_blk_t b, int *rc)
{
    uint64_t off = (uint64_t)b << em->block_shift;
    struct bbuf *buf;

    *rc = read_before(em, kind, ino, b);
    if (*rc != 0) {
        return 0;
    }
    buf = volume_get(em, off >> em->cache_shift, rc);
    if (buf && ((uint32_t)off & (em->cache_bytes - 1)) + em->block_size > buf->bytes) {
        bcache_release(buf);
        buf = 0;
        *rc = -EIO;
    }
    if (!buf) {
        (void)read_failed(em, kind, ino, b, *rc);
    }
    return buf;
}

/**
 * Share cache block `blk` of the volume, which the caller reads as a block of
 * kind `kind`, with other readers (`bcache_share`): the buffer, also one that a
 * write-out holds, whose end so is not waited for, or NULL for one that the
 * cache cannot share. A bitmap that is written out is not shared with a plan,
 * whose caller goes on to change it, and would wait the write out under the
 * group's lock.
 */
static struct bbuf *cache_share(struct ext2_mount *em, int kind, uint64_t blk)
{
    struct bbuf *b = bcache_share(em->dev, blk);

    if (b && b->writing && kind == READ_BITMAP && planning(em)) {
        bcache_unshare(b);
        return 0;
    }
    return b;
}

/**
 * Share block `b` of the volume, of kind `kind`, with other readers and point
 * `*data` at its bytes in the cache: the buffer, which `bcache_unshare` gives
 * back under the rules of `bcache_share`, or NULL for a block to be read by
 * `ext2_read_bytes`, since it cannot be shared (`cache_share`) or the batch has
 * an image of it. The caller has the lock that keeps the block's bytes, so no
 * image is made of it meanwhile.
 */
struct bbuf *ext2_block_share(struct ext2_mount *em, int kind, ext2_blk_t b, const uint8_t **data)
{
    uint64_t off = (uint64_t)b * em->block_size;
    uint32_t in = (uint32_t)off & (em->cache_bytes - 1);
    struct bbuf *buf;

    if (ext2_writeback_has(em, (uint32_t)b)) {
        return 0;
    }
    buf = cache_share(em, kind, off >> em->cache_shift);
    if (buf && in + em->block_size > buf->bytes) {
        bcache_unshare(buf);
        return 0;
    }
    if (buf) {
        *data = buf->data + in;
    }
    return buf;
}

/**
 * The read primitive: copy `len` bytes at byte offset `off` of the volume
 * into `dst`, read as a block of kind `kind` of inode `ino`, or of no inode
 * at 0, under the kind's rules (`read_rules`), one of its blocks at a time,
 * from the batch's image of a block when it has one, since the batch's
 * writes are not in the cache yet, and else from the block's buffer, shared
 * with other readers when it can be (`cache_share`) and held otherwise. The
 * offset is 64 bits, so the volume's size is
 * the block layer's business and not this reader's. 0, -EIO, or -EAGAIN for
 * a block the cache lacks, or such a bitmap, under a plan (`volume_get`).
 */
int ext2_read_bytes(struct ext2_mount *em, int kind, uint32_t ino, uint64_t off, void *dst,
                    uint32_t len)
{
    uint8_t *out = dst;
    ext2_blk_t block = off >> em->block_shift;
    int rc = read_before(em, kind, ino, block);

    if (rc != 0) {
        return rc;
    }
    while (len > 0) {
        uint64_t blk = off >> em->cache_shift;
        uint32_t in = (uint32_t)off & (em->cache_bytes - 1);
        uint32_t take = em->block_size - ((uint32_t)off & (em->block_size - 1));
        struct bbuf *b;

        if (take > len) {
            take = len;
        }
        if (!ext2_writeback_copy(em, off, out, take, 0)) {
            int shared = (b = cache_share(em, kind, blk)) != 0, whole;

            if (!shared) {
                b = volume_get(em, blk, &rc);
            }
            if (!b) {
                return read_failed(em, kind, ino, block, rc);
            }
            whole = in + take <= b->bytes;
            if (whole) {
                k_memcpy(out, b->data + in, take);
            }
            if (shared) {
                bcache_unshare(b);
            } else {
                bcache_release(b);
            }
            if (!whole) {
                return read_failed(em, kind, ino, block, -EIO);
            }
        }
        out += take;
        off += take;
        len -= take;
    }
    return 0;
}

/**
 * The reclaim reader: `ext2_read_bytes` of a block a free walks, of kind
 * READ_RECLAIM, READ_ATTR_FREE or READ_BITMAP, each of which reports a block
 * it refuses and a failed read. 0; 1 for a block refused or unread, already
 * reported, which the caller abandons, and goes on past, as Linux's
 * `ext2_free_branches` and `ext2_xattr_delete_inode` go on past one
 * (fs/ext2/inode.c:1146-1156, xattr.c:832-853), so that the rest of the
 * file and its inode are still freed; or -EAGAIN under a plan. A reclaimer
 * never sees a read error.
 */
int ext2_read_reclaim(struct ext2_mount *em, int kind, uint32_t ino, uint64_t off, void *dst,
                      uint32_t len)
{
    int rc = ext2_read_bytes(em, kind, ino, off, dst, len);

    return rc == -EIO ? 1 : rc;
}

/* ---- the structural blocks ---- */

/** Whether `g`, which is not 0, is a power of `base`, 1 included. */
static int is_power(uint32_t g, uint32_t base)
{
    while (g % base == 0) {
        g /= base;
    }
    return g == 1;
}

/** Whether group `g` keeps a copy of the superblock and the descriptors: group
 * 0 always; with `sparse_super2` the two the superblock names; with
 * `sparse_super`, group 1 and the powers of 3, 5 and 7, each power of one base
 * alone, so 15 has none; and with neither every group. */
int ext2_has_super(const struct ext2_mount *em, uint32_t g)
{
    if (g == 0) {
        return 1;
    }
    if (em->compat & EXT2_COMPAT_SPARSE_SUPER2) {
        return g == em->backup[0] || g == em->backup[1];
    }
    if (!(em->ro_compat & EXT2_RO_SPARSE_SUPER) || g == 1) {
        return 1;
    }
    return is_power(g, 3) || is_power(g, 5) || is_power(g, 7);
}

/** The blocks of the descriptor table, which follows each superblock copy. */
uint32_t ext2_gd_blocks(const struct ext2_mount *em)
{
    uint32_t per = em->block_size / em->desc_size;

    return (em->groups + per - 1) / per;
}

/** The blocks of a group's inode table. */
uint32_t ext2_inode_table_blocks(const struct ext2_mount *em)
{
    return (em->ipg * em->inode_size + em->block_size - 1) / em->block_size;
}

/* ---- the group descriptors in memory ---- */

int ext2_gds_make(struct ext2_mount *em)
{
    uint32_t pages = (em->groups + EXT2_GD_PAGE - 1) / EXT2_GD_PAGE, i;

    ext2_gds_free(em);
    em->gd = ext2_mount_zalloc(em, (pages + 1) * (uint32_t)sizeof(em->gd[0])); /* a NULL ends it */
    for (i = 0; em->gd && i < pages; i++) {
        em->gd[i] = ext2_mount_zalloc(em, sizeof(struct ext2_gd_page));
        if (!em->gd[i]) {
            ext2_gds_free(em);
        }
    }
    return em->gd ? 0 : -ENOMEM;
}

void ext2_gds_free(struct ext2_mount *em)
{
    uint32_t i;

    for (i = 0; em->gd && em->gd[i]; i++) {
        kfree(em->gd[i]);
    }
    kfree(em->gd);
    em->gd = 0;
}

uint8_t *ext2_gd(const struct ext2_mount *em, uint32_t g)
{
    return em->gd[g / EXT2_GD_PAGE]->raw[g % EXT2_GD_PAGE];
}

uint8_t *ext2_gd_state(const struct ext2_mount *em, uint32_t g)
{
    return &em->gd[g / EXT2_GD_PAGE]->state[g % EXT2_GD_PAGE];
}

ext2_blk_t ext2_gd_place(const struct ext2_mount *em, uint32_t g, int which)
{
    const uint8_t *gd = ext2_gd(em, g) + which;

    return ext2_le32(gd) | (ext2_blk_t)ext2_le32(gd + 32) << 32;
}

/** Where the high half of the count `which` of a descriptor stands. */
static int gd_high(int which)
{
    return which == EXT2_GD_UNUSED ? 50 : which + 32;
}

uint32_t ext2_gd_count(const uint8_t *gd, int which)
{
    return ext2_le16(gd + which) | ext2_le16(gd + gd_high(which)) << 16;
}

void ext2_gd_count_set(uint8_t *gd, int which, uint32_t count)
{
    uint8_t *high = gd + gd_high(which);

    LE16_PUT(gd + which, count);
    LE16_PUT(high, count >> 16);
}

/** The bytes of a descriptor that memory has: what this driver knows of one, or
 * all of a shorter one. */
uint32_t ext2_gd_bytes(const struct ext2_mount *em)
{
    return em->desc_size < EXT2_GD_BYTES ? em->desc_size : EXT2_GD_BYTES;
}

uint64_t ext2_gd_at(const struct ext2_mount *em, uint32_t g)
{
    return (uint64_t)(em->first_data + 1) * em->block_size + (uint64_t)g * em->desc_size;
}

/* ---- the groups ---- */

uint32_t ext2_group_of(const struct ext2_mount *em, ext2_blk_t blk, uint32_t *bit)
{
    ext2_blk_t at = blk - em->first_data;
    uint32_t g = 0;
    int i;

    if (at <= 0xFFFFFFFFu) {
        *bit = (uint32_t)at % em->bpg;
        return (uint32_t)at / em->bpg;
    }
    /* A long division, since i686 has none of 64 bits here. The groups are
     * fewer than 2^32. */
    for (i = 31; i >= 0; i--) {
        if (at >> i >= em->bpg) {
            at -= (ext2_blk_t)em->bpg << i;
            g |= (uint32_t)1 << i;
        }
    }
    *bit = (uint32_t)at;
    return g;
}

ext2_blk_t ext2_group_first(const struct ext2_mount *em, uint32_t g)
{
    return em->first_data + (ext2_blk_t)g * em->bpg;
}

/** The blocks of group `g`, of which the last group may have fewer. */
uint32_t ext2_group_blocks(const struct ext2_mount *em, uint32_t g)
{
    ext2_blk_t left = em->blocks - ext2_group_first(em, g);

    return left < em->bpg ? (uint32_t)left : em->bpg;
}

/* ---- the map of the volume's own blocks ---- */

/**
 * Add the `count` blocks from `first` on, which the caller has found inside the
 * volume, to `t`, a map of the volume's own (`em->zones`) or what goes into it,
 * as those of inode `ino` or EXT2_ZONE_TABLE. A run that goes on where the last
 * one added ended joins it, so the caller adds what lies together one after the
 * other. Until `ext2_zones_settle` the map answers nothing. A page the heap
 * refuses is asked for again (`ext2_mount_again`), and those the map has taken
 * stay in it meanwhile. 0, -EFBIG for more runs than the map may have, or
 * -ENOMEM.
 */
int ext2_zone_add(const struct ext2_mount *em, struct jbd2_table *t, ext2_blk_t first,
                  uint32_t count, uint32_t ino)
{
    struct jbd2_run *last = t->count != 0 ? jbd2_table_at(t, t->count - 1) : 0;
    struct jbd2_run run;
    int rc;

    if (last && last->block == ino && last->phys + last->count == first &&
        last->count <= 0xFFFFFFFFu - count) {
        last->count += count;
        return 0;
    }
    run.phys = first;
    run.block = ino;
    run.count = count;
    do {
        rc = jbd2_table_add(t, &run, EXT2_ZONE_PAGES);
    } while (ext2_mount_again(em, rc));
    return rc;
}

/**
 * Make the map `t` ready for `ext2_run_ok`: sorted, and neighbours of one owner
 * joined. 0, or -EUCLEAN, logged, for a block that is in two of its runs, and
 * then `t` is of no more use.
 */
int ext2_zones_settle(struct jbd2_table *t)
{
    struct jbd2_run *last = 0, run;
    uint32_t i, kept = 0;

    jbd2_table_sort(t);
    for (i = 0; i < t->count; i++) {
        run = *jbd2_table_at(t, i);
        if (last && run.phys - last->phys < last->count) {
            klog(KLOG_WARN, "ext2", "block %llu is in two of the volume's own tables",
                 (uint64_t)run.phys);
            return -EUCLEAN;
        }
        if (last && last->block == run.block && last->phys + last->count == run.phys &&
            last->count <= 0xFFFFFFFFu - run.count) {
            last->count += run.count;
            continue;
        }
        last = jbd2_table_at(t, kept++);
        *last = run;
    }
    t->count = kept;
    return 0;
}

/**
 * Whether every block of the run of `count` from `blk` on, at least one, may be
 * inode `ino`'s: inside the volume, past the boot block, and none of the
 * volume's own (`em->zones`) but those that are that inode's, the journal's or
 * the orphan file's, as Linux's `ext4_inode_block_valid` judges. An `ino` of 0
 * is nobody's.
 */
int ext2_run_ok(const struct ext2_mount *em, uint32_t ino, ext2_blk_t blk, uint32_t count)
{
    const struct jbd2_run *zone;
    ext2_blk_t end = blk + count;

    /* Block 0 is the boot block, or has the superblock at 4 KiB blocks. */
    if (blk < em->first_data || blk == 0 || count == 0 || blk >= em->blocks ||
        count > em->blocks - blk) {
        return 0;
    }
    while (end > blk && (zone = jbd2_table_find(&em->zones, end - 1)) != 0 &&
           zone->phys + zone->count > blk) {
        if (ino == 0 || zone->block != ino) {
            return 0;
        }
        end = zone->phys;
    }
    return 1;
}

/** Whether the blocks of a run may hold data of a file that is nothing special
 * to the volume (`ext2_run_ok`). */
int ext2_data_run_ok(const struct ext2_mount *em, ext2_blk_t blk, uint32_t count)
{
    return ext2_run_ok(em, 0, blk, count);
}

/** Whether block `b` may hold data (`ext2_data_run_ok`). */
int ext2_data_block_ok(const struct ext2_mount *em, ext2_blk_t b)
{
    return ext2_data_run_ok(em, b, 1);
}

/** Whether what `ext2_write_owned` writes for `owner` is a file's data, which
 * no journal keeps: a block of a file, neither one of pointers nor one of
 * attributes. */
static int file_data(uint32_t owner, int level, int kind)
{
    return owner != 0 && level == 0 && (kind == READ_DATA || kind == READ_QUIET);
}

/** Mark to be written the volume's blocks that hold the bytes [`at`, `at` +
 * `len`) of the held buffer `b`, data of file `owner` on a volume with a
 * journal: those alone, since another block of the buffer may be another
 * file's, whose commit looks for its own mark, or the journal's. `fresh` says
 * that the blocks are new to the file or unwritten so far (`bcache_data`). */
void ext2_data_mark(const struct ext2_mount *em, struct bbuf *b, uint32_t at, uint32_t len,
                    uint32_t owner, int fresh)
{
    uint32_t mask = em->block_size - 1, first = at & ~mask;

    len = ((at + len + mask) & ~mask) - first;
    bcache_dirty_part(b, first, len, owner);
    if (owner) {
        bcache_data(b, first, len, owner, fresh);
    }
}

/**
 * Write through or mark dirty the held buffer `b`, just changed by
 * `ext2_write_owned` for `owner`, as the way `sync` (WRITE_WAY's bits), the
 * pointer level `level` and the kind `kind` of its request say. On a mount
 * that writes back no way writes here: WRITE_DURABLE too leaves `b` dirty,
 * for `durable_write` once it is let go. 0, or the -errno of a write through.
 */
static int write_mark(struct ext2_mount *em, struct bbuf *b, uint32_t owner, int sync, int level,
                      int kind)
{
    if ((sync == WRITE_DURABLE || sync == WRITE_THROUGH) && ext2_em_strict(em)) {
        return bcache_write(b);
    }
    if (sync == WRITE_UNFLUSHED && ext2_em_strict(em)) {
        return bcache_write_unflushed(b);
    }
    if (sync == WRITE_FIRST || sync == WRITE_AFTER) {
        bcache_dirty_ordered(b, sync == WRITE_FIRST ? BCACHE_ORDER_FIRST : BCACHE_ORDER_AFTER);
        if (b->owner != owner) {
            bcache_dirty_owned(b, owner);
        }
    } else if (level) {
        bcache_dirty_pointer(b, owner, level);
    } else if (owner == 0 && kind == READ_DATA) {
        if (b->owner) {
            bcache_dirty_owned(b, 0);
        }
        bcache_dirty_entry(b);
    } else if (owner || b->owner) {
        bcache_dirty_owned(b, owner);
    } else {
        bcache_dirty(b);
    }
    return 0;
}

/** `write_mark` for a request `sync` with all its bits, on a volume without a
 * journal, whose buffers are blocks of the volume: the cache hears first whose
 * data the block is, or that it is none. */
static int write_told(struct ext2_mount *em, struct bbuf *b, uint32_t owner, int sync)
{
    int level = (sync >> 4) & 15, kind = (sync >> 8) & 15, rc;

    if (owner && level == 0) {
        bcache_data(b, 0, b->bytes, file_data(owner, level, kind) ? owner : 0,
                    (sync & WRITE_FRESH) != 0);
    }
    rc = write_mark(em, b, owner, sync & WRITE_WAY, level, kind);
    if (sync & WRITE_AFTER_NAMES) {
        bcache_after_names(b);
    }
    return rc;
}

/**
 * Put the cache block `blk`, which a WRITE_DURABLE on a mount that writes back
 * has just left dirty, on the medium: written after everything it waits for
 * (`bcache_sync_block`), then the disk flushed. A `bcache_write` of the held
 * buffer would not do: it writes the whole block ahead of its waits and leaves
 * it clean, and a block of an inode table holds other inodes, whose bits and
 * first blocks may be in the cache still and whose names wait for it. The
 * caller holds no buffer. 0, -EROFS after a failed write of the device, as
 * `bcache_write` answers, or the -errno of the write or the flush.
 */
static int durable_write(struct ext2_mount *em, uint64_t blk)
{
    int rc;

    if (em->dev->flags & BLOCK_WRITE_FAILED) {
        return -EROFS;
    }
    rc = bcache_sync_block(em->dev, blk);
    return rc == 0 ? bcache_flush(em->dev) : rc;
}

/** The bits of `bbuf.checked` for `len` bytes from byte `at` of a buffer. */
static uint32_t checked_sectors(uint32_t at, uint32_t len)
{
    uint32_t first = at / BLOCK_SECTOR_SIZE;

    return ((2u << ((at + len - 1) / BLOCK_SECTOR_SIZE - first)) - 1u) << first;
}

/** Whether a write of kind `kind` past `ext2_meta_put`, on a volume with a
 * journal, would leave a block's checksum as it was: such a block has the sum
 * of its old bytes, and the next to read it finds it damaged. The rows of
 * `meta_rules` with a seal, but for the directories, whose kind the target of a
 * symbolic link has too, and the nodes of extent trees and the orphan file,
 * which have that of the pointer blocks: nobody writes those here. With
 * `uninit_bg` the descriptors alone have a sum. */
static int write_unsealed(const struct ext2_mount *em, int kind)
{
    static const uint8_t sealed[READ_KINDS] = {0, 0, 1, 1, 1, 1, 0, 0, 1, 1};

    return em->journal && (em->csum.on ? sealed[kind] : em->csum.old && kind == READ_DESC);
}

/* The bytes `write_run` has yet to write: `left` from `src`, then zeros. */
struct write_bytes {
    const uint8_t *src;
    uint32_t left;
};

/** Move the next `len` bytes of `from` to `to`. */
static void bytes_take(struct write_bytes *from, uint8_t *to, uint32_t len)
{
    uint32_t n = from->left < len ? from->left : len;

    if (n > 0) {
        k_memcpy(to, from->src, n);
        from->src += n;
        from->left -= n;
    }
    k_memset(to + n, 0, len - n);
}

/**
 * Write the next `len` bytes of `from` to byte offset `off` of the volume,
 * the way `sync` says (WRITE_THROUGH and the rest), or left
 * dirty with 0, tagged as a block of inode `owner` alone when that is nonzero
 * (`bcache_dirty_owned`), for a data or pointer block of a file, and as shared
 * otherwise, which clears a tag a freed block kept. A pointer block that gains
 * a pointer has its level added to `sync` (`WRITE_LEVEL`), so that it is not
 * written before what it names. A whole block is not read first, since nothing
 * of it survives. A block the file-write batch has an image of gets the bytes
 * in its image too, in the same step as the buffer, so that the drain, which
 * copies the image over the cache's block, keeps them: an inode stored into a
 * table block the batch holds, a bit beside the batch's reservations, a
 * descriptor or the superblock's counts. The buffer is held across both copies,
 * as the batch holds it to list an image and the drain to copy one over the
 * block, so a reader that holds the buffer or copies under the batch's spinlock
 * sees each write whole; the cache's write lock keeps the marks and writes
 * (bcache.h). A block of an inode table, or of a directory's entries or a
 * symlink's target, waits from the change on for the orders the caller's
 * operation keeps (`bcache_change`, `bcache_order_after`), or, when the heap
 * has no memory for its waits, is changed once those orders are met on the
 * medium (`bcache_order_meet`), so that no operation on names fails between two
 * of its steps for that; and a directory's block is marked as entries
 * (`bcache_dirty_entry`), which only an order waits for. This is the write
 * funnel: a mount that does not write (`ext2_writes`), read-only outside the
 * check and the opening of a writable mount or remount, or failed, writes
 * nothing: -EROFS, logged as `ext2: write refused: the mount is read-only:
 * block B`. A part of a block the cache lacks is read first, the only read a
 * write makes, under the kind `sync` names (`WRITE_KIND`): a failed read is
 * logged and reported as the read primitive's of that kind is (`read_failed`),
 * and -EIO. Its zone was checked by the read of the same block that gave the
 * caller what it writes. A cache with no buffer to give is waited for
 * (`ext2_cache_get`), so that memory short fails no write, and is -ENOMEM,
 * unreported, only for a caller that may not sleep.
 *
 * On a volume with a journal the change is made in the caller's handle: leave
 * is asked before the first byte (`ext2_tx_access`), and the block goes to its
 * place after the commit, whatever `sync` says of an order. A file's data
 * (`file_data`) goes by the cache alone, and the caller has the commit wait for
 * it (`ext2_tx_data`). A block with a checksum is refused with -EIO and a
 * record (`write_unsealed`): it goes by `ext2_meta_get` and `ext2_meta_put`. 0,
 * or -errno.
 */
static int write_run(struct ext2_mount *em, uint32_t owner, uint64_t off, struct write_bytes *from,
                     uint32_t len, int sync)
{
    int level = (sync >> 4) & 15, kind = (sync >> 8) & 15, rc = 0;
    int logged = em->journal && !file_data(owner, level, kind);
    int durable = (sync & WRITE_WAY) == WRITE_DURABLE && !logged && !ext2_em_strict(em);

    if (!ext2_writes(em)) {
        klog(KLOG_WARN, "ext2", "write refused: the mount is read-only: block %llu",
             off >> em->block_shift);
        return -EROFS;
    }
    if (write_unsealed(em, kind)) {
        klog(KLOG_CRIT, "ext2", "block %llu is written without its checksum: refused",
             off >> em->block_shift);
        return -EIO;
    }
    while (rc == 0 && len > 0) {
        uint64_t blk = off >> em->cache_shift;
        uint32_t at = (uint32_t)off & (em->cache_bytes - 1);
        uint32_t take = em->cache_bytes - at;
        struct bbuf *b;

        if (take > len) {
            take = len;
        }
        b = ext2_cache_get(em, blk, take == em->cache_bytes, &rc);
        if (!b) {
            if (take < em->cache_bytes) {
                (void)read_failed(em, kind, 0, off >> em->block_shift, rc);
            }
            break;
        }
        if (at + take > b->bytes) {
            bcache_release(b);
            rc = -EIO;
            break;
        }
        if (logged) {
            rc = ext2_tx_access(em, b, at, take, 0);
        } else if (owner == 0 && (kind == READ_SLOT || kind == READ_DATA) && level == 0) {
            rc = bcache_change(b);
            if (rc == -ENOMEM) {
                bcache_release(b);
                rc = bcache_order_meet(em->dev);
                continue;
            }
        }
        if (rc != 0) {
            bcache_release(b);
            break;
        }
        bytes_take(from, b->data + at, take);
        b->checked &= ~checked_sectors(at, take);
        (void)ext2_writeback_copy(em, off, b->data + at, take, 1);
        if (logged) {
            (void)ext2_tx_dirty(em, b, at, take);
        } else if (em->journal) {
            ext2_data_mark(em, b, at, take, owner, (sync & WRITE_FRESH) != 0);
        } else {
            rc = write_told(em, b, owner, sync);
        }
        bcache_release(b);
        if (rc == 0 && durable) {
            rc = durable_write(em, blk);
        }
        off += take;
        len -= take;
    }
    return rc;
}

/** Whether the device has had no name put into the held directory block `b`
 * that a removal is about to take out: with `dirtied` 0, none of its names
 * (`bcache_entry_unwritten`), and else none put in since the block went dirty
 * at that count of marks (`bcache_dirtied`). */
static int name_unhad(const struct bbuf *b, uint64_t dirtied)
{
    return dirtied ? bcache_dirtied(b->dev, b->blk) == dirtied : bcache_entry_unwritten(b);
}

/**
 * Write the `len` bytes `src` at byte `off` of the volume, in one block of a
 * directory, which take a name out, when the device has not had it
 * (`name_unhad`): the look and the write are under one hold of the block, so
 * that no write of it comes between. The look comes before the caller's orders
 * go into the block, which a clean one would keep, and again after, since they
 * may leave an image that holds a name. 0; 1 with nothing written, when the
 * device may have the name, the block cannot be read, or a journal keeps the
 * names of an operation together; or -errno.
 */
int ext2_write_unnamed(struct ext2_mount *em, uint64_t off, const void *src, uint32_t len,
                       uint64_t dirtied)
{
    uint64_t blk = off >> em->cache_shift;
    uint32_t at = (uint32_t)off & (em->cache_bytes - 1);
    struct bbuf *b;
    int rc = 0;

    if (!ext2_writes(em) || ext2_em_strict(em) || em->journal) {
        return 1;
    }
    b = ext2_cache_get(em, blk, 0, &rc);
    if (!b) {
        return 1;
    }
    rc = at + len > b->bytes || !name_unhad(b, dirtied) ? 1 : bcache_change(b);
    if (rc == -ENOMEM || (rc == 0 && !name_unhad(b, dirtied))) {
        rc = 1;
    }
    if (rc == 0) {
        k_memcpy(b->data + at, src, len);
        (void)ext2_writeback_copy(em, off, b->data + at, len, 1);
        rc = write_mark(em, b, 0, WRITE_THROUGH, 0, READ_DATA);
    }
    bcache_release(b);
    return rc;
}

/** Write `len` bytes from `src`, or zeros for NULL, to byte offset `off` of
 * the volume for inode `owner`, or 0, the way `sync` says (`write_run`). */
int ext2_write_owned(struct ext2_mount *em, uint32_t owner, uint64_t off, const void *src,
                     uint32_t len, int sync)
{
    struct write_bytes from;

    from.src = src;
    from.left = src ? len : 0;
    return write_run(em, owner, off, &from, len, sync);
}

/**
 * Write the block at byte `off` of the volume, which no one file owns, whole:
 * the `len` bytes at `head`, at most a block's, and zeros behind them, the way
 * `sync` says (`write_run`). They go in while the buffer is held once, so that
 * no write of it by another program takes the zeros without the head to the
 * device, where a pointer may name the block already.
 */
int ext2_write_headed(struct ext2_mount *em, uint64_t off, const void *head, uint32_t len, int sync)
{
    struct write_bytes from;

    from.src = head;
    from.left = len;
    return write_run(em, 0, off, &from, em->block_size, sync);
}

/** `ext2_write_owned` of a block no one file owns: an inode table, a bitmap, a
 * descriptor, the superblock, a directory's entries. */
int ext2_write_bytes(struct ext2_mount *em, uint64_t off, const void *src, uint32_t len, int sync)
{
    return ext2_write_owned(em, 0, off, src, len, sync);
}

/* ---- one load and one store for each kind of block ---- */

/*
 * What the load and the store of each kind do (META_ in ext2_internal.h): the
 * rules of the read primitive it is read under; the check of its content, 0 or
 * -errno with the damage logged, made once for each time the block comes from
 * the disk, which whoever holds the block reports; and what is written into it
 * before it goes to the disk, its checksum. NULL is none. A check reads the
 * block at `m->data` alone, calls nothing that takes a buffer, and ends without
 * help from the disk's numbers.
 */
static const struct meta_rule {
    int read;
    int (*check)(const struct ext2_meta *m);
    void (*seal)(struct ext2_meta *m);
} meta_rules[META_KINDS] = {

    {READ_SUPER, 0, ext4_super_seal}, /* META_SUPER */
    {READ_DESC, 0, ext4_desc_seal},   /* META_DESC */
    /* META_BLOCK_BITMAP */
    {READ_BITMAP, ext4_bitmap_check, ext4_bitmap_seal},
    /* META_INODE_BITMAP */
    {READ_BITMAP, ext4_bitmap_check, ext4_bitmap_seal},
    {READ_SLOT, 0, ext4_inode_seal}, /* META_INODE */
    /* META_DIR */
    {READ_DATA, ext2_dir_check, ext2_dir_seal},
    /* META_ATTR */
    {READ_ATTR, ext4_attr_check, ext4_attr_seal},
    {READ_MAP, 0, 0}, /* META_POINTERS */
    /* META_EXTENT */
    {READ_MAP, ext4_extent_check, ext4_extent_seal},
    /* META_ORPHAN */
    {READ_MAP, ext2_orphan_check, ext2_orphan_seal},
    {READ_DATA, 0, 0}, /* META_LINK */
};

/* Beside the sectors, `bbuf.checked` has the kind each block of the buffer was
 * checked as, 4 bits for each KiB from bit 16 on, in those of its first. The
 * bits these leave have the owner (`checked_owner`). */
#define CHECKED_KIND_SHIFT(at) (16u + (at) / 1024u * 4u)

/** The bits of `bbuf.checked` that say as whose the block at byte `at` was
 * checked: of a directory's or a tree's on a volume with checksums, which begin
 * with the inode's number, the low 20 bits of `ino` for a block of 4 KiB, 8 for
 * one of 2 KiB and 2 for one of 1 KiB, and none of any other. */
static uint32_t checked_owner(const struct ext2_mount *em, uint32_t at, int kind, uint32_t ino)
{
    uint32_t i = at >> em->block_shift;

    if (!em->csum.on || (kind != META_DIR && kind != META_EXTENT)) {
        return 0;
    }
    if (em->block_size == 1024) {
        return (ino & 3u) << (8 + i * 2);
    }
    if (em->block_size == 2048) {
        return (ino & 15u) << (8 + i * 4) | (ino >> 4 & 15u) << (20 + i * 8);
    }
    return (ino & 0xFFu) << 8 | (ino >> 8 & 0xFFFu) << 20;
}

/** Whether the volume's block at byte `at` of `b`, held or shared, was checked
 * as one of kind `kind` that inode `ino` has since its bytes came from the disk
 * or from another writer. On a damaged volume one block may stand in two maps,
 * and what is sound as one kind says nothing of another, nor a checksum that is
 * one file's of the next, which would change and free the first one's blocks
 * through it. */
int ext2_meta_sound(const struct ext2_mount *em, const struct bbuf *b, uint32_t at, int kind,
                    uint32_t ino)
{
    uint32_t bits = checked_sectors(at, em->block_size), shift = CHECKED_KIND_SHIFT(at);

    return (b->checked & bits) == bits && ((b->checked >> shift) & 15u) == (uint32_t)kind &&
           (b->checked & checked_owner(em, at, kind, ~0u)) == checked_owner(em, at, kind, ino);
}

/** Note that the block of `m` is sound as one of its kind and its inode's
 * (`ext2_meta_sound`).
 * One of the journal's map or of the orphan file's is not noted: it may name
 * blocks that no other inode may (`ext2_run_ok`). */
static void meta_checked_set(struct ext2_meta *m)
{
    uint32_t shift = CHECKED_KIND_SHIFT(m->at);
    uint32_t owners = checked_owner(m->em, m->at, m->kind, ~0u);

    if (m->kind == META_EXTENT && (m->ino == m->em->journal_ino || m->ino == m->em->orphan_ino)) {
        return;
    }
    m->b->checked = (m->b->checked & ~(15u << shift | owners)) | (uint32_t)m->kind << shift |
                    checked_owner(m->em, m->at, m->kind, m->ino) |
                    checked_sectors(m->at, m->em->block_size);
}

/** Make the block of `m`, held, ready for its use: sound, by its kind's check
 * when it was not checked as that kind for that inode (`ext2_meta_sound`), and
 * with the journal's leave when the caller changes it. 0 or -errno. */
static int meta_ready(struct ext2_meta *m)
{
    const struct meta_rule *rule = &meta_rules[m->kind];
    uint32_t size = m->em->block_size;
    int rc = 0;

    if (m->at + size > m->b->bytes) {
        return -EIO;
    }
    if (m->use != META_NEW && !ext2_meta_sound(m->em, m->b, m->at, m->kind, m->ino)) {
        rc = rule->check ? rule->check(m) : 0;
    }
    if (rc == 0 && m->use != META_READ) {
        rc = ext2_tx_access(m->em, m->b, m->at, size, m->use == META_NEW);
    }
    if (rc == 0 && m->use != META_READ && !m->em->journal && rule->read != READ_BITMAP) {
        rc = bcache_change(m->b);
    }
    if (rc == 0) {
        meta_checked_set(m);
    }
    return rc;
}

/** The work of `ext2_meta_get_node`, for a block of the inode, or of the group
 * for a bitmap, whose number and generation the caller has put in `m`. */
static int meta_hold(struct ext2_mount *em, int kind, ext2_blk_t blk, int use, struct ext2_meta *m)
{
    uint32_t ino = m->ino;
    uint64_t off = (uint64_t)blk << em->block_shift;
    uint64_t cached = off >> em->cache_shift;
    int read = meta_rules[kind].read, rc = 0;

    m->b = 0;
    if (use != META_READ && !ext2_writes(em)) {
        klog(KLOG_WARN, "ext2", "write refused: the mount is read-only: block %llu", (uint64_t)blk);
        return -EROFS;
    }
    if (ext2_writeback_has(em, (uint32_t)blk)) {
        klog(KLOG_WARN, "ext2", "block %llu is in the write batch", (uint64_t)blk);
        return -EIO;
    }
    m->em = em;
    m->kind = kind;
    m->use = use;
    m->blk = blk;
    m->at = (uint32_t)off & (em->cache_bytes - 1);
    if (use == META_NEW) {
        m->b = ext2_cache_get(em, cached, em->block_size == em->cache_bytes, &rc);
    } else {
        rc = read_before(em, read, ino, blk);
        if (rc == 0) {
            m->b = volume_get(em, cached, &rc);
            if (!m->b) {
                (void)read_failed(em, read, ino, blk, rc);
            }
        }
    }
    if (!m->b) {
        return rc;
    }
    m->data = m->b->data + m->at;
    rc = meta_ready(m);
    if (rc != 0) {
        bcache_release(m->b);
        m->b = 0;
        return rc;
    }
    if (use == META_NEW) {
        k_memset(m->data, 0, em->block_size);
    }
    return 0;
}

/**
 * Hold block `blk` of the volume, metadata of kind `kind` that belongs to inode
 * `n`, for `use`, into `m`: read and checked by its kind's rules
 * (`meta_rules`), or zeroed for META_NEW, and for a change with the leave of
 * the caller's handle (`ext2_tx_access`), so that the caller may store in
 * `m->data` at once. `ext2_meta_put` gives it back.
 *
 * The holds are the cache's: at most BCACHE_HOLD_MAX buffers, each of a higher
 * block than those held already, and two blocks of 1 KiB may lie in one buffer.
 * So whoever needs two blocks copies one and puts it back. No handle is opened
 * and no commit waited for with a block held.
 *
 * A mount without a journal keeps images of table blocks, bitmaps, descriptors
 * and pointer blocks in its file-write batch, which `ext2_read_bytes` and
 * `ext2_write_owned` see and this does not: there it serves the other kinds,
 * and answers -EIO for a block with such an image. 0; -EROFS for a change on a
 * mount that does not write; -EIO for a failed read or damage, reported by the
 * kind's rules; -EAGAIN under a plan (`ext2_plan_begin`); or -errno.
 */
int ext2_meta_get_node(struct ext2_mount *em, int kind, const struct ext2_node *n, ext2_blk_t blk,
                       int use, struct ext2_meta *m)
{
    m->ino = n->ino;
    m->generation = n->generation;
    return meta_hold(em, kind, blk, use, m);
}

/** `ext2_meta_get_node` of a block that no inode's generation is needed for:
 * `ino` is the inode it belongs to, a bitmap's group, or 0. A block of a
 * directory or of an extent tree is refused with -EIO and a record, since the
 * checksum of either begins with the generation. */
int ext2_meta_get(struct ext2_mount *em, int kind, uint32_t ino, ext2_blk_t blk, int use,
                  struct ext2_meta *m)
{
    if (kind == META_DIR || kind == META_EXTENT) {
        klog(KLOG_WARN, "ext2", "block %llu of kind %d is asked for without its node: refused",
             (uint64_t)blk, kind);
        m->b = 0;
        return -EIO;
    }
    m->ino = ino;
    m->generation = 0;
    return meta_hold(em, kind, blk, use, m);
}

/**
 * Give back the block of `m`. With `changed` its checksum is made and it goes
 * to the disk with the caller's transaction (`ext2_tx_dirty`), or on a mount
 * without a journal as `ext2_write_bytes` would write it with WRITE_THROUGH.
 * While a volume's journal is not open, before its start and after its end, the
 * block alone is left dirty for the caller to sync (`sb_put`): the rest of its
 * buffer may be the journal's, which is written past the cache. A block taken
 * for META_CHANGE and not changed is given back with 0. 0, or the -errno of a
 * write through.
 */
int ext2_meta_put(struct ext2_meta *m, int changed)
{
    struct ext2_mount *em = m->em;
    int rc = 0;

    if (changed) {
        if (meta_rules[m->kind].seal) {
            meta_rules[m->kind].seal(m);
        }
        if (em->log.used && !em->journal) {
            ext2_data_mark(em, m->b, m->at, em->block_size, 0, 0);
        } else if (!ext2_tx_dirty(em, m->b, m->at, em->block_size)) {
            rc = write_mark(em, m->b, 0, WRITE_THROUGH, 0, meta_rules[m->kind].read);
        }
    }
    bcache_release(m->b);
    m->b = 0;
    return rc;
}
