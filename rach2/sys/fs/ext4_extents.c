/**
 * ext4_extents.c: the map of a file as a tree of extents, for the inodes
 * that have one in place of block pointers.
 */
#include "ext2_internal.h"
#include "crc32c.h"

/*
 * A node of the tree lies in the inode, the root, or in a block of its own. It
 * has a header of 12 bytes and then room for entries of 12 bytes, all numbers
 * little-endian:
 *
 *   header: magic 16 bits, entries 16, room for them 16, height above the
 *           leaves 16, a generation nobody uses 32
 *   extent: first block in the file 32, blocks 16, first block on the volume 16
 *           (the high bits) and 32 (the low)
 *   index:  first block of the file that the child maps 32, the child's block
 *           on the volume 32 (the low bits) and 16 (the high), unused 16
 *
 * A length of up to 0x8000 is that of blocks written; a longer one is that of
 * unwritten ones and 0x8000. A block's checksum stands behind the last entry it
 * has room for.
 */
#define TREE_MAGIC     0xF30Au
#define TREE_ENTRY     12u /* the bytes of an entry, and of the header */
#define TREE_ROOT_ROOM 4u  /* the entries `i_block` has room for */
#define TREE_DEPTH     5   /* the most levels under the root */
#define TREE_WRITTEN   0x8000u
/* The first block past those a file may have: the length of a file of 2^32
 * blocks does not fit where Linux keeps it. */
#define TREE_END       0xFFFFFFFFu

/* An extent of a leaf. */
struct tree_extent {
    uint32_t index; /* its first block in the file */
    uint32_t count; /* its blocks, or 0 for no extent */
    ext2_blk_t phys;
    int unwritten;
};

/* A node on the way from the root to a leaf, as the walk found it. */
struct tree_step {
    ext2_blk_t blk; /* its block, or 0 for the root */
    uint32_t count; /* its entries */
    uint32_t room;
    uint32_t at;    /* the entry the way goes on through; in the leaf, how many
                     * extents begin at or before the block looked for */
    uint32_t first; /* the first block of the file its parent says it maps */
};

/* The way to the leaf that has a block of the file, or would. */
struct tree_path {
    int depth;    /* the leaf's place in `step` */
    uint32_t end; /* the first block of the file past what that leaf may map, or,
                   * when the walk could not go on, the last node it reached */
    struct tree_step step[TREE_DEPTH + 1];
    struct tree_extent here;          /* the leaf's last extent that begins at or before
                                       * the block */
    struct tree_extent before, after; /* its neighbours in the leaf */
};

int ext4_has_tree(const struct ext2_mount *em, const struct ext2_node *n)
{
    return (n->flags & EXT4_EXTENTS_FL) && (em->incompat & EXT4_INCOMPAT_EXTENTS);
}

uint64_t ext4_extent_limit(const struct ext2_mount *em)
{
    uint32_t most = 0xFFFFFFFFu;

    if (!(em->ro_compat & EXT2_RO_HUGE_FILE)) {
        most >>= em->block_shift - 9;
    }
    return (uint64_t)most << em->block_shift;
}

/* ---- the bytes of a node ---- */

/** The entries of node `p`, and the room it has for them. */
static uint32_t tree_count(const uint8_t *p)
{
    return ext2_le16(p + 2);
}

/** See `tree_count`. */
static uint32_t tree_room(const uint8_t *p)
{
    return ext2_le16(p + 4);
}

/** The height of node `p` above the leaves. */
static uint32_t tree_height(const uint8_t *p)
{
    return ext2_le16(p + 6);
}

/** The first block of the file that entry `i` of node `p` maps. */
static uint32_t tree_key(const uint8_t *p, uint32_t i)
{
    return ext2_le32(p + (i + 1) * TREE_ENTRY);
}

/** The block of the child that entry `i` of node `p` names. */
static ext2_blk_t tree_child(const uint8_t *p, uint32_t i)
{
    const uint8_t *e = p + (i + 1) * TREE_ENTRY;

    return ext2_le32(e + 4) | (ext2_blk_t)ext2_le16(e + 8) << 32;
}

/** Extent `i` of the leaf `p`, into `e`. */
static void tree_extent_get(const uint8_t *p, uint32_t i, struct tree_extent *e)
{
    const uint8_t *raw = p + (i + 1) * TREE_ENTRY;
    uint32_t len = ext2_le16(raw + 4);

    e->index = ext2_le32(raw);
    e->unwritten = len > TREE_WRITTEN;
    e->count = e->unwritten ? len - TREE_WRITTEN : len;
    e->phys = ext2_le32(raw + 8) | (ext2_blk_t)ext2_le16(raw + 6) << 32;
}

/** How many entries of node `p` begin at or before block `index` of the
 * file. */
static uint32_t tree_upto(const uint8_t *p, uint32_t index)
{
    uint32_t low = 0, high = tree_count(p);

    while (low < high) {
        uint32_t mid = low + (high - low) / 2;

        if (tree_key(p, mid) <= index) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return low;
}

/* ---- the checks ---- */

/** The entries a block of a tree has room for at most. */
static uint32_t tree_block_room(const struct ext2_mount *em)
{
    return (em->block_size - TREE_ENTRY) / TREE_ENTRY;
}

/** What is wrong with the header of node `p`, which has room for `most` entries
 * at most, or NULL. With it sound no entry it counts lies outside the node. */
static const char *tree_head_fault(const uint8_t *p, uint32_t most)
{
    if (ext2_le16(p) != TREE_MAGIC) {
        return "no magic number";
    }
    if (tree_room(p) == 0 || tree_room(p) > most) {
        return "a room that is not its own";
    }
    if (tree_count(p) > tree_room(p)) {
        return "more entries than room";
    }
    if (tree_height(p) > TREE_DEPTH) {
        return "too many levels";
    }
    if (tree_count(p) == 0 && tree_height(p) > 0) {
        return "no child";
    }
    return 0;
}

/** What is wrong with the entries of node `p` of inode `ino`'s tree, whose
 * header is sound, or NULL: each begins behind the one before it, and what it
 * names may be that inode's. */
static const char *tree_entries_fault(const struct ext2_mount *em, uint32_t ino, const uint8_t *p)
{
    uint32_t i, count = tree_count(p);
    uint64_t free = 0; /* the first block of the file no entry so far maps */

    for (i = 0; i < count; i++) {
        struct tree_extent e;

        if (tree_height(p) > 0) {
            e.index = tree_key(p, i);
            e.count = 1;
            e.phys = tree_child(p, i);
        } else {
            tree_extent_get(p, i, &e);
        }
        if (e.count == 0) {
            return "an extent of no block";
        }
        if (e.index < free) {
            return "entries out of order";
        }
        free = (uint64_t)e.index + e.count;
        if (free > TREE_END) {
            return "blocks past a file's end";
        }
        if (!ext2_run_ok(em, ino, e.phys, e.count)) {
            return "a block out of range";
        }
    }
    return 0;
}

/** The checksum of the tree's block `m`, up to where it stands itself. */
static uint32_t tree_sum(const struct ext2_meta *m)
{
    uint8_t le[8];

    LE32_PUT(le, m->ino);
    LE32_PUT(le + 4, m->generation);
    return crc32c(crc32c(m->em->csum.seed, le, sizeof(le)), m->data,
                  (tree_room(m->data) + 1) * TREE_ENTRY);
}

int ext4_extent_check(const struct ext2_meta *m)
{
    const uint8_t *p = m->data;
    const char *why = tree_head_fault(p, tree_block_room(m->em));

    if (!why && m->em->csum.on && ext2_le32(p + (tree_room(p) + 1) * TREE_ENTRY) != tree_sum(m)) {
        why = "a bad checksum";
    }
    if (!why) {
        why = tree_entries_fault(m->em, m->ino, p);
    }
    if (why) {
        klog(KLOG_WARN, "ext2", "inode %d: extent block %llu has %s", (int)m->ino, (uint64_t)m->blk,
             why);
        return -EUCLEAN;
    }
    return 0;
}

void ext4_extent_seal(struct ext2_meta *m)
{
    if (m->em->csum.on) {
        uint32_t sum = tree_sum(m);

        LE32_PUT(m->data + (tree_room(m->data) + 1) * TREE_ENTRY, sum);
    }
}

/* ---- the walk ---- */

/** Hold block `blk` of the tree of `n` for `use`, as `ext2_meta_get_node`
 * does, with the damage its check found reported. 0 or -errno. */
static int tree_get(struct ext2_mount *em, const struct ext2_node *n, ext2_blk_t blk, int use,
                    struct ext2_meta *m)
{
    int rc = ext2_meta_get_node(em, META_EXTENT, n, blk, use, m);

    if (rc == -EUCLEAN) {
        ext2_mark_error(em);
        rc = -EIO;
    }
    return rc;
}

/** What is wrong with node `p` as the child of an entry that maps the file from
 * block `first` up to `end`, at `height` above the leaves, or NULL. Its header
 * is judged again at each visit, whatever was found when the block was read:
 * on a damaged volume another file may have it too. */
static const char *tree_child_fault(const struct ext2_mount *em, const uint8_t *p, uint32_t first,
                                    uint32_t end, uint32_t height)
{
    const char *why = tree_head_fault(p, tree_block_room(em));
    uint32_t count;

    if (why) {
        return why;
    }
    if (tree_height(p) != height) {
        return "a level that is not its parent's less one";
    }
    count = tree_count(p);
    if (count > 0) {
        struct tree_extent e;

        if (tree_key(p, 0) != first) {
            return "a first block that is not its parent's";
        }
        e.index = tree_key(p, count - 1);
        e.count = 1;
        if (height == 0) {
            tree_extent_get(p, count - 1, &e);
        }
        if (e.index >= end || e.count > end - e.index) {
            return "blocks that its neighbour maps";
        }
    }
    return 0;
}

/** Set `path`'s end of the way in the leaf `p`, for block `index`. */
static void tree_leaf(struct tree_path *path, const uint8_t *p, uint32_t index)
{
    uint32_t at = tree_upto(p, index);

    path->step[path->depth].at = at;
    path->before.count = path->here.count = path->after.count = 0;
    if (at > 1) {
        tree_extent_get(p, at - 2, &path->before);
    }
    if (at > 0) {
        tree_extent_get(p, at - 1, &path->here);
    }
    if (at < tree_count(p)) {
        tree_extent_get(p, at, &path->after);
    }
}

/**
 * Find the way from the root of `n`'s tree to the leaf that has block `index`
 * of the file, or that would have it, into `path`, each node on it checked. A
 * block before all the tree has leads to its first leaf. One block is held at a
 * time. 0; -EIO for damage, logged and reported, or a failed read; -EAGAIN
 * under a plan, with the blocks `path->end` ends in the reach of the one that
 * is missing; or -errno.
 */
static int tree_find(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                     struct tree_path *path)
{
    const uint8_t *p = (const uint8_t *)n->block;
    const char *why = tree_head_fault(p, TREE_ROOT_ROOM);
    struct ext2_meta m;
    ext2_blk_t blk = 0;
    int level = 0, rc;

    path->end = TREE_END;
    path->depth = why ? 0 : (int)tree_height(p);
    if (!why) {
        why = tree_entries_fault(em, n->ino, p);
    }
    while (!why) {
        struct tree_step *step = &path->step[level];
        uint32_t at;

        step->blk = blk;
        step->count = tree_count(p);
        step->room = tree_room(p);
        if (level == path->depth) {
            tree_leaf(path, p, index);
            break;
        }
        at = tree_upto(p, index);
        at -= at > 0;
        step->at = at;
        step[1].first = tree_key(p, at);
        if (at + 1 < step->count) {
            path->end = tree_key(p, at + 1);
        }
        blk = tree_child(p, at);
        if (level++ > 0) {
            (void)ext2_meta_put(&m, 0);
        }
        rc = tree_get(em, n, blk, META_READ, &m);
        if (rc != 0) {
            return rc;
        }
        p = m.data;
        why = tree_child_fault(em, p, step[1].first, path->end, (uint32_t)(path->depth - level));
    }
    if (level > 0) {
        (void)ext2_meta_put(&m, 0);
    }
    if (why) {
        klog(KLOG_WARN, "ext2", "inode %d: extent node %llu of level %d has %s", (int)n->ino,
             (uint64_t)blk, level, why);
        ext2_mark_error(em);
        return -EIO;
    }
    return 0;
}

/** Fill `run` with the blocks from `index` on, `most` at most, of the run
 * `found`, which has that block. */
static void run_from(const struct ext4_extent_cache *found, uint32_t index, uint32_t most,
                     struct ext2_run *run)
{
    uint32_t in = index - found->index, left = found->count - in;

    run->phys = found->state & EXT2_RUN_HOLE ? 0 : found->phys + in;
    run->count = most < left ? most : left;
    run->state = found->state;
}

/** Copy the run kept of `n` to `*kept`: 1, or 0 when another reader that shares
 * `n`'s lock sets it meanwhile, with nothing in `*kept` to go by. */
static int run_kept(const struct ext2_node *n, struct ext4_extent_cache *kept)
{
    unsigned int turns = n->extent.turns;

    k_barrier();
    *kept = n->extent;
    k_barrier();
    return !(turns & 1u) && n->extent.turns == turns;
}

/** Keep the run `found` of the regular file `n` for the next look, unless
 * another reader that shares `n`'s lock keeps one at this moment. */
static void run_keep(struct ext2_node *n, const struct ext4_extent_cache *found)
{
    unsigned int turns = n->extent.turns;

    if ((turns & 1u) || arch_atomic_cmpxchg(&n->extent.turns, turns, turns + 1u) != turns) {
        return;
    }
    k_barrier();
    n->extent.phys = found->phys;
    n->extent.index = found->index;
    n->extent.count = found->count;
    n->extent.state = found->state;
    n->extent.epoch = found->epoch;
    k_barrier();
    n->extent.turns = turns + 2u;
}

/**
 * The run of a regular file is kept in its node, for the next look: a write or
 * a read of a file goes on where the last one ended. Nothing is kept of a
 * directory, whose readers look in many places.
 */
int ext4_extent_find(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                     uint32_t most, struct ext2_run *run)
{
    struct ext4_extent_cache found;
    uint32_t epoch = em->dir_check_epoch;
    struct tree_path path;
    int rc, kept = run_kept(n, &found);

    if (index == TREE_END) {
        run->count = 0;
        return -EFBIG;
    }
    if (kept && index - found.index < found.count && found.epoch == epoch) {
        run_from(&found, index, most, run);
        return 0;
    }
    rc = tree_find(em, n, index, &path);
    if (rc != 0) {
        run->count = rc == -EAGAIN && path.end > index ? path.end - index : 0;
        return rc;
    }
    if (path.here.count != 0 && index - path.here.index < path.here.count) {
        found.phys = path.here.phys;
        found.index = path.here.index;
        found.count = path.here.count;
        found.state = path.here.unwritten ? EXT2_RUN_UNWRITTEN : 0;
    } else {
        found.phys = 0;
        found.index = path.here.count != 0 ? path.here.index + path.here.count : index;
        found.count = (path.after.count != 0 ? path.after.index : path.end) - found.index;
        found.state = EXT2_RUN_HOLE;
    }
    found.epoch = epoch;
    run_from(&found, index, most, run);
    if ((n->mode & S_IFMT_) == S_IFREG_) {
        /* What is kept is no part of the file, which `const` speaks of. */
        run_keep((struct ext2_node *)(uintptr_t)n, &found);
    }
    return 0;
}

int ext4_extent_full(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                     uint32_t more)
{
    struct tree_path path;
    int rc = tree_find(em, n, index, &path);

    if (rc != 0 || path.depth == 0) {
        return rc;
    }
    return path.step[path.depth].room - path.step[path.depth].count < more;
}

/* ---- the change of a tree ---- */

/* What a change makes of a node's entries: `count` new ones, as their bytes, in
 * place of the `drop` old ones from entry `at` on. */
struct tree_edit {
    uint32_t at, drop, count;
    uint8_t put[3 * TREE_ENTRY];
};

/* A change of a tree, from the leaf that `path` leads to up to the root. */
struct tree_change {
    struct ext2_mount *em;
    struct ext2_node *n;
    struct tree_path path;
    struct tree_edit edit; /* of the leaf, and then of the node above, in turn */
    uint32_t fresh;        /* the new blocks for nodes that are not used yet */
    ext2_blk_t blk[TREE_DEPTH + 1];
    uint8_t *copy; /* room for a node as it was, or NULL when none splits */
    int gone;      /* the nodes that the change left without an entry */
    ext2_blk_t dead[TREE_DEPTH];
};

/** Store the extent `e` as the 12 bytes of a leaf's entry at `raw`. */
static void tree_extent_put(uint8_t *raw, const struct tree_extent *e)
{
    LE32_PUT(raw, e->index);
    LE16_PUT(raw + 4, e->unwritten ? e->count + TREE_WRITTEN : e->count);
    LE16_PUT(raw + 6, (uint32_t)(e->phys >> 32));
    LE32_PUT(raw + 8, (uint32_t)e->phys);
}

/** Store at `raw` the entry of an index for the child in block `blk`, which
 * maps the file from block `first` on. */
static void tree_index_put(uint8_t *raw, uint32_t first, ext2_blk_t blk)
{
    LE32_PUT(raw, first);
    LE32_PUT(raw + 4, (uint32_t)blk);
    LE16_PUT(raw + 8, (uint32_t)(blk >> 32));
    LE16_PUT(raw + 10, 0);
}

/** The most blocks of one extent. */
static uint32_t tree_longest(int unwritten)
{
    return unwritten ? TREE_WRITTEN - 1 : TREE_WRITTEN;
}

/** `ext4_extent_hide` for the first missing stretch of extent `*i` of the leaf
 * `p`, with `*i` moved to the piece that ends with it, so that the next look is
 * at what follows. 1 when there was one, or 0. */
static int extent_hide(const struct ext2_mount *em, uint8_t *p, uint32_t *i)
{
    uint8_t *raw = p + (*i + 1) * TREE_ENTRY;
    struct tree_extent e, put[3];
    uint32_t count, in, k, n = 0, all = tree_count(p), room = tree_room(p) - all;
    ext2_blk_t at;

    tree_extent_get(p, *i, &e);
    at = e.phys;
    count = e.count;
    if (e.unwritten || !ext2_refused_missing(em, 0, 0, &at, &count)) {
        return 0;
    }
    in = (uint32_t)(at - e.phys);
    count = count < tree_longest(1) ? count : tree_longest(1);
    if ((uint32_t)(in > 0) + (in + count < e.count) > room) {
        /* The bytes before the stretch may be ones a sync has answered for. */
        if (in > 0 && room == 0) {
            e.count = in;
            tree_extent_put(raw, &e);
            return 1;
        }
        count = e.count - in < tree_longest(1) ? e.count - in : tree_longest(1);
        e.count = in + count;
    }
    if (in > 0) {
        put[n] = e;
        put[n++].count = in;
        ++*i;
    }
    put[n].index = e.index + in;
    put[n].count = count;
    put[n].phys = e.phys + in;
    put[n++].unwritten = 1;
    if (in + count < e.count) {
        put[n].index = e.index + in + count;
        put[n].count = e.count - in - count;
        put[n].phys = e.phys + in + count;
        put[n++].unwritten = 0;
    }
    k_memmove(raw + n * TREE_ENTRY, raw + TREE_ENTRY,
              (size_t)(p + (all + 1) * TREE_ENTRY - (raw + TREE_ENTRY)));
    for (k = 0; k < n; k++) {
        tree_extent_put(raw + k * TREE_ENTRY, &put[k]);
    }
    LE16_PUT(p + 2, all + n - 1);
    return 1;
}

/* The sum of a leaf begins with its inode's number and generation, which the
 * bytes do not have. A CRC is linear, so the sum changes by the difference of
 * the two CRCs from 0, whatever it begins with. */
int ext4_extent_hide(const struct ext2_mount *em, uint8_t *p, int root)
{
    uint32_t most = root ? TREE_ROOT_ROOM : tree_block_room(em), i, size, was = 0;
    int changed = 0;

    if (tree_head_fault(p, most) || tree_height(p) != 0 || tree_entries_fault(em, 0, p)) {
        return 0;
    }
    size = (tree_room(p) + 1) * TREE_ENTRY;
    if (!root && em->csum.on) {
        was = crc32c(0, p, size);
    }
    for (i = 0; i < tree_count(p); i++) {
        changed |= extent_hide(em, p, &i);
    }
    if (changed && !root && em->csum.on) {
        LE32_PUT(p + size, ext2_le32(p + size) ^ was ^ crc32c(0, p, size));
    }
    return changed;
}

/** Whether extent `b` goes on where `a` ends, in the file and on the volume, in
 * the same state, and one extent has room for both; `a` then is that one. */
static int tree_join(struct tree_extent *a, const struct tree_extent *b)
{
    if (a->count == 0 || b->count == 0 || a->unwritten != b->unwritten ||
        a->index + a->count != b->index || a->phys + a->count != b->phys ||
        a->count + b->count > tree_longest(a->unwritten)) {
        return 0;
    }
    a->count += b->count;
    return 1;
}

/** Make the change `c` of the leaf: the `count` extents of `put` in place of
 * the extent the way led to, with `drop`, or else behind it. The first and the
 * last of `put` are joined with their neighbours where they go on. */
static void tree_edit_make(struct tree_change *c, struct tree_extent *put, uint32_t count,
                           uint32_t drop)
{
    struct tree_edit *e = &c->edit;
    struct tree_extent left = drop ? c->path.before : c->path.here;
    uint32_t i;

    e->at = c->path.step[c->path.depth].at - drop;
    e->drop = drop;
    e->count = count;
    if (count > 0 && tree_join(&left, &put[0])) {
        put[0] = left;
        e->at--;
        e->drop++;
    }
    if (count > 0 && tree_join(&put[count - 1], &c->path.after)) {
        e->drop++;
    }
    for (i = 0; i < count; i++) {
        tree_extent_put(e->put + i * TREE_ENTRY, &put[i]);
    }
}

/** How many blocks for new nodes the change `c` takes: one for each node that
 * its entries overflow, which splits, and one when the root's do, which then
 * moves into a block and gets a level more. `*top` is the highest level it
 * reaches: a parent hears of a split, of a new first block and of an empty
 * node. */
static uint32_t tree_wants(const struct tree_change *c, int *top)
{
    uint32_t at = c->edit.at, drop = c->edit.drop, put = c->edit.count, want = 0;
    int level = c->path.depth;

    for (;; level--) {
        const struct tree_step *step = &c->path.step[level];
        uint32_t left = step->count - drop + put;

        want += left > step->room;
        if (level == 0 || (at != 0 && left <= step->room)) {
            break;
        }
        put = left == 0 ? 0 : left > step->room ? 2 : 1;
        drop = 1;
        at = step[-1].at;
    }
    *top = level;
    return want;
}

/** Give back what `tree_prepare` had, for a change that is not made. */
static void tree_unprepare(struct tree_change *c)
{
    while (c->fresh > 0) {
        ext2_block_unwind(c->em, c->blk[--c->fresh]);
    }
    kfree(c->copy);
}

/** Have the leave of the caller's handle for block `blk` of the tree. */
static int tree_leave(struct tree_change *c, ext2_blk_t blk, int use)
{
    struct ext2_meta m;
    int rc = tree_get(c->em, c->n, blk, use, &m);

    return rc != 0 ? rc : ext2_meta_put(&m, 0);
}

/** The node on the way of `c` that is one of the `count` blocks from `blk` on,
 * or 0. */
static ext2_blk_t tree_way_has(const struct tree_change *c, ext2_blk_t blk, uint32_t count)
{
    int level;

    for (level = 1; level <= c->path.depth; level++) {
        ext2_blk_t node = c->path.step[level].blk;

        if (node >= blk && node - blk < count) {
            return node;
        }
    }
    return 0;
}

/** See that the allocator did not give a node on the way of `c` among the
 * `count` blocks from `blk` on, as it does when a damaged bitmap has that node
 * free: the change would be made in a node that it had emptied, or the node
 * overwritten with data. 0; or -EIO, reported. The node's bit is set by then,
 * as it should have been, and the caller does not give that block back. */
static int tree_given(const struct tree_change *c, ext2_blk_t blk, uint32_t count)
{
    ext2_blk_t node = tree_way_has(c, blk, count);

    if (node == 0) {
        return 0;
    }
    klog(KLOG_WARN, "ext2", "inode %d: extent block %llu is free in the bitmap", (int)c->n->ino,
         (uint64_t)node);
    ext2_mark_error(c->em);
    return -EIO;
}

/** Take a block for a new node of the change `c`, from `hint` on. 0; -EIO for
 * one that is on the way already (`tree_given`); or -errno. */
static int tree_block_take(struct tree_change *c, ext2_blk_t hint)
{
    ext2_blk_t *blk = &c->blk[c->fresh];
    int rc = ext2_alloc_node(c->em, hint, blk);

    rc = rc == 0 ? tree_given(c, *blk, 1) : rc;
    c->fresh += rc == 0;
    return rc;
}

/** Have all that the change `c` needs before its first byte changes: the blocks
 * of its new nodes, from `hint` on, the handle's leave for every block it
 * writes, which keeps the block in the cache, and all that the store of the
 * inode needs, whose root leads to those blocks. 0; -EFBIG for a tree of too
 * many levels or more nodes than `i_blocks` can count; or -errno, with nothing
 * changed and nothing kept.
 */
static int tree_prepare(struct tree_change *c, ext2_blk_t hint)
{
    const struct tree_path *path = &c->path;
    uint32_t want, i;
    int level, top, rc = 0;

    c->fresh = 0;
    c->gone = 0;
    c->copy = 0;
    want = tree_wants(c, &top);
    if (want > (uint32_t)(path->depth - top) && path->depth == TREE_DEPTH) {
        return -EFBIG;
    }
    if (want > ext2_node_blocks_room(c->em, c->n)) {
        return -EFBIG;
    }
    if (want > 0) {
        c->copy = kmalloc(c->em->block_size);
        rc = c->copy ? 0 : -ENOMEM;
    }
    rc = rc == 0 ? ext2_inode_ready(c->em, c->n, c->n->size) : rc;
    for (level = path->depth; rc == 0 && level > 0 && level >= top; level--) {
        rc = tree_leave(c, path->step[level].blk, META_CHANGE);
    }
    while (rc == 0 && c->fresh < want) {
        rc = tree_block_take(c, hint);
    }
    for (i = 0; rc == 0 && i < want; i++) {
        rc = tree_leave(c, c->blk[i], META_NEW);
    }
    if (rc != 0) {
        tree_unprepare(c);
    }
    return rc;
}

/** Make the edit `e` of node `p`, which has room for it. */
static void tree_splice(uint8_t *p, const struct tree_edit *e)
{
    uint8_t *at = p + (e->at + 1) * TREE_ENTRY;
    uint32_t count = tree_count(p);

    k_memmove(at + e->count * TREE_ENTRY, at + e->drop * TREE_ENTRY,
              (count - e->at - e->drop) * TREE_ENTRY);
    k_memcpy(at, e->put, e->count * TREE_ENTRY);
    LE16_PUT(p + 2, count - e->drop + e->count);
}

/** Put into node `p` the entries [`from`, `to`) of those that the node in
 * `c->copy` has once the edit of `c` is made. */
static void tree_fill(const struct tree_change *c, uint8_t *p, uint32_t from, uint32_t to)
{
    const struct tree_edit *e = &c->edit;
    uint32_t i;

    for (i = from; i < to; i++) {
        const uint8_t *raw = c->copy + (i + 1) * TREE_ENTRY;

        if (i >= e->at + e->count) {
            raw = c->copy + (i - e->count + e->drop + 1) * TREE_ENTRY;
        } else if (i >= e->at) {
            raw = e->put + (i - e->at) * TREE_ENTRY;
        }
        k_memcpy(p + (i - from + 1) * TREE_ENTRY, raw, TREE_ENTRY);
    }
    LE16_PUT(p + 2, to - from);
}

/** Make a node of the next new block of `c`, `height` above the leaves, with
 * the entries [`from`, `to`) as `tree_fill` has them, and put its entry for the
 * node above at `raw`. 0 or -errno. */
static int tree_node_new(struct tree_change *c, uint32_t height, uint32_t from, uint32_t to,
                         uint8_t *raw)
{
    ext2_blk_t blk = c->blk[--c->fresh];
    struct ext2_meta m;
    int rc = tree_get(c->em, c->n, blk, META_NEW, &m);

    if (rc != 0) {
        return rc;
    }
    LE16_PUT(m.data, TREE_MAGIC);
    LE16_PUT(m.data + 4, tree_block_room(c->em));
    LE16_PUT(m.data + 6, height);
    tree_fill(c, m.data, from, to);
    tree_index_put(raw, tree_key(m.data, 0), blk);
    return ext2_meta_put(&m, 1);
}

/**
 * Make the edit of `c` in the node at `level` of its way, below the root, and
 * turn it into what the node above has to change. A node its entries overflow
 * keeps the first of them, and a new one behind it gets the rest: half, or at
 * the node's end as few as can be, so that a file written in order fills its
 * nodes. 0; 1 when the node above has nothing to change; or -errno.
 */
static int tree_node_change(struct tree_change *c, int level)
{
    const struct tree_step *step = &c->path.step[level];
    struct tree_edit *e = &c->edit;
    uint32_t left = step->count - e->drop + e->count, cut = left, first, height;
    uint8_t entry[2 * TREE_ENTRY];
    struct ext2_meta m;
    int rc;

    if (left == 0) {
        c->dead[c->gone++] = step->blk;
        e->at = step[-1].at;
        e->drop = 1;
        e->count = 0;
        return 0;
    }
    rc = tree_get(c->em, c->n, step->blk, META_CHANGE, &m);
    if (rc != 0) {
        return rc;
    }
    if (left <= step->room) {
        tree_splice(m.data, e);
    } else {
        cut = left / 2;
        if (e->at + e->drop == step->count) {
            cut = left - 1 < step->room ? left - 1 : step->room;
        }
        k_memcpy(c->copy, m.data, c->em->block_size);
        tree_fill(c, m.data, 0, cut);
    }
    first = tree_key(m.data, 0);
    height = tree_height(m.data);
    tree_index_put(entry, first, step->blk);
    rc = ext2_meta_put(&m, 1);
    if (rc == 0 && cut < left) {
        rc = tree_node_new(c, height, cut, left, entry + TREE_ENTRY);
    }
    if (rc != 0) {
        return rc;
    }
    if (cut == left && first == step->first) {
        return 1;
    }
    e->at = step[-1].at;
    e->drop = 1;
    e->count = cut < left ? 2 : 1;
    k_memcpy(e->put, entry, e->count * TREE_ENTRY);
    return 0;
}

/** Make the edit of `c` in the root. One that its entries overflow moves into a
 * new block, a level lower, and names that block alone. 0 or -errno. */
static int tree_root_change(struct tree_change *c)
{
    uint8_t *p = (uint8_t *)c->n->block, entry[TREE_ENTRY];
    uint32_t left = tree_count(p) - c->edit.drop + c->edit.count;
    int rc;

    ext2_node_dirty(c->n);
    if (left <= tree_room(p)) {
        tree_splice(p, &c->edit);
        if (left == 0) {
            LE16_PUT(p + 6, 0);
        }
        return 0;
    }
    k_memcpy(c->copy, p, sizeof(c->n->block));
    rc = tree_node_new(c, tree_height(p), 0, left, entry);
    if (rc == 0) {
        LE16_PUT(p + 2, 1);
        LE16_PUT(p + 6, tree_height(p) + 1);
        k_memcpy(p + TREE_ENTRY, entry, TREE_ENTRY);
    }
    return rc;
}

/** End a change of `n`'s tree that failed with `rc` after its first byte: the
 * caller's handle would commit the half that is made. Returns `rc`. */
static int tree_half(struct ext2_mount *em, struct ext2_node *n, int rc)
{
    klog(KLOG_CRIT, "ext2", "inode %d: a change of its extent tree stopped half way: %d",
         (int)n->ino, rc);
    n->fenced = 1;
    jbd2_abort(em->journal, rc);
    return rc;
}

/**
 * Make the change `c` of a tree in the caller's handle, from the leaf up, with
 * new nodes from `hint` on, and release the nodes it leaves empty. The inode is
 * the caller's to store. Before the first byte changes all that may be wanting
 * is had (`tree_prepare`), so what fails after it is the journal alone: the
 * handle would commit half a change, so the journal is aborted and the node
 * fenced. 0; or -errno, with the tree as it was unless the node is fenced or
 * the release of an empty node failed, whose block then stays taken.
 */
static int tree_change(struct tree_change *c, ext2_blk_t hint)
{
    uint32_t sectors = c->em->block_size / 512, fresh;
    int rc = tree_prepare(c, hint), level;

    if (rc != 0) {
        return rc;
    }
    fresh = c->fresh;
    c->n->extent.count = 0;
    for (level = c->path.depth; rc == 0 && level > 0; level--) {
        rc = tree_node_change(c, level);
    }
    if (rc == 0) {
        rc = tree_root_change(c);
    }
    kfree(c->copy);
    if (rc < 0) {
        return tree_half(c->em, c->n, rc);
    }
    ext2_node_blocks_add(c->n, fresh * sectors);
    rc = 0;
    for (level = 0; level < c->gone; level++) {
        int err = ext2_block_free(c->em, c->n, c->dead[level], 1, EXT2_FREE_META);

        ext2_node_blocks_sub(c->n, sectors);
        rc = rc != 0 ? rc : err;
    }
    return rc;
}

/** Begin a change of `n`'s tree at block `index`: its way found. */
static int tree_start(struct tree_change *c, struct ext2_mount *em, struct ext2_node *n,
                      uint32_t index)
{
    c->em = em;
    c->n = n;
    return tree_find(em, n, index, &c->path);
}

/** Keep the extent `e` of the regular file `n` for the next look-up. */
static void tree_keep(const struct ext2_mount *em, struct ext2_node *n, const struct tree_extent *e)
{
    if ((n->mode & S_IFMT_) == S_IFREG_) {
        n->extent.phys = e->phys;
        n->extent.index = e->index;
        n->extent.count = e->count;
        n->extent.state = e->unwritten ? EXT2_RUN_UNWRITTEN : 0;
        n->extent.epoch = em->dir_check_epoch;
    }
}

/** Have the leave of the caller's handle for block `blk`, a new one of the
 * directory `n`, before the tree names it. The caller then holds it for its
 * names, which only an aborted journal refuses. 0 or -errno. */
static int tree_leave_names(struct ext2_mount *em, const struct ext2_node *n, ext2_blk_t blk)
{
    struct ext2_meta m;
    int rc = ext2_meta_get_node(em, META_DIR, n, blk, META_NEW, &m);

    return rc != 0 ? rc : ext2_meta_put(&m, 0);
}

/** Take blocks for the hole of `n` that `run` has from block `index` on, one
 * run in one group, and beside the blocks before it where that is free. A
 * directory gets one block, with the handle's leave for it. */
static int tree_take(struct ext2_mount *em, struct ext2_node *n, uint32_t index, int unwritten,
                     struct ext2_run *run)
{
    uint32_t most = run->count, room = ext2_node_blocks_room(em, n);
    ext2_blk_t goal = 0, first = 0;
    struct tree_change c;
    struct tree_extent e;
    int rc = tree_start(&c, em, n, index), names = (n->mode & S_IFMT_) == S_IFDIR_, got;

    if (rc != 0) {
        return rc;
    }
    if (c.path.here.count != 0) {
        goal = c.path.here.phys + (index - c.path.here.index);
    }
    if (goal == 0 || goal >= em->blocks) {
        goal = ext2_alloc_hint(em);
    }
    most = most < tree_longest(unwritten) ? most : tree_longest(unwritten);
    most = most < room ? most : room;
    most = names && most > 1 ? 1 : most;
    if (most == 0) {
        return -EFBIG;
    }
    got = ext2_alloc_run(em, goal, 0, most, &first);
    if (got < 0) {
        return got;
    }
    e.index = index;
    e.count = (uint32_t)got;
    e.phys = first;
    e.unwritten = unwritten;
    tree_edit_make(&c, &e, 1, 0);
    ext2_node_blocks_add(n, (uint32_t)got * (em->block_size / 512));
    rc = tree_given(&c, first, (uint32_t)got);
    rc = rc == 0 && names ? tree_leave_names(em, n, first) : rc;
    rc = rc == 0 ? tree_change(&c, first + (uint32_t)got) : rc;
    if (rc != 0) {
        ext2_node_blocks_sub(n, (uint32_t)got * (em->block_size / 512));
        while (got-- > 0) {
            if (tree_way_has(&c, first + (uint32_t)got, 1) == 0) {
                ext2_block_unwind(em, first + (uint32_t)got);
            }
        }
        return rc;
    }
    tree_keep(em, n, &e);
    run->phys = first;
    run->count = (uint32_t)got;
    run->state = EXT2_RUN_NEW | (unwritten ? EXT2_RUN_UNWRITTEN : 0);
    return 0;
}

/** Make the blocks of `run`, which one extent of `n` has from block `index` on,
 * unwritten or written, as many of them as one call can. The extent becomes up
 * to three. */
static int tree_mark(struct ext2_mount *em, struct ext2_node *n, uint32_t index, int unwritten,
                     struct ext2_run *run)
{
    struct tree_extent put[3], was;
    uint32_t count = run->count, in, i = 0, made;
    struct tree_change c;
    int rc = tree_start(&c, em, n, index);

    if (rc != 0) {
        return rc;
    }
    was = c.path.here;
    in = index - was.index;
    count = count < tree_longest(unwritten) ? count : tree_longest(unwritten);
    if (in > 0) {
        put[i] = was;
        put[i++].count = in;
    }
    made = i;
    put[i].index = index;
    put[i].count = count;
    put[i].phys = was.phys + in;
    put[i++].unwritten = unwritten;
    if (in + count < was.count) {
        put[i].index = index + count;
        put[i].count = was.count - in - count;
        put[i].phys = was.phys + in + count;
        put[i++].unwritten = was.unwritten;
    }
    tree_edit_make(&c, put, i, 1);
    rc = tree_change(&c, ext2_alloc_hint(em));
    if (rc == 0) {
        tree_keep(em, n, &put[made]);
        run->count = count;
        run->state = unwritten ? EXT2_RUN_UNWRITTEN : 0;
    }
    return rc;
}

int ext4_extent_map(struct ext2_mount *em, struct ext2_node *n, uint32_t index, uint32_t most,
                    int how, struct ext2_run *run)
{
    int rc = ext4_extent_find(em, n, index, most, run);

    if (rc != 0 || how == EXT2_MAP_FIND) {
        return rc;
    }
    if (!em->journal) {
        return -EROFS;
    }
    if (run->state & EXT2_RUN_HOLE) {
        return how == EXT2_MAP_WRITTEN ? 0 : tree_take(em, n, index, how != EXT2_MAP_TAKE, run);
    }
    if (run->state & EXT2_RUN_UNWRITTEN ? how == EXT2_MAP_WRITTEN : how == EXT4_MAP_ZERO) {
        return tree_mark(em, n, index, how == EXT4_MAP_ZERO, run);
    }
    return 0;
}

/* The bytes of zeros that `ext4_extent_fill` puts into the cache at once. */
#define FILL_BYTES ((uint32_t)1 << 20)

/** Zero the blocks of `n` that its extent `e` has, in the cache, with no handle
 * open: nobody reads them there before the tree has them as written. 0, -EINTR
 * for a killed caller, or -errno. */
static int fill_zero(struct ext2_mount *em, struct ext2_node *n, const struct tree_extent *e)
{
    uint32_t most = FILL_BYTES >> em->block_shift, at = 0;
    int rc = 0;

    while (rc == 0 && at < e->count) {
        uint32_t take = e->count - at < most ? e->count - at : most;

        if (n->fenced || !ext2_admits(em) || ext2_write_killed()) {
            return n->fenced ? -EIO : !ext2_admits(em) ? -EROFS : -EINTR;
        }
        rc = ext2_write_owned(em, n->ino, (e->phys + at) << em->block_shift, 0,
                              take << em->block_shift, WRITE_KIND(READ_DATA) | WRITE_FRESH);
        at += take;
        ext2_em_balance(em);
        sched_service_point();
    }
    return rc;
}

int ext4_extent_fill(struct ext2_mount *em, struct ext2_node *n, uint32_t index)
{
    uint64_t end = (n->size + em->block_size - 1) >> em->block_shift;
    struct tree_extent e;
    struct tree_path path;
    struct ext2_run run;
    struct ext2_tx tx;
    int rc, err;

    ext2_assert_node_locked(n);
    if (!em->journal || !ext4_has_tree(em, n) || (n->fresh && n->fresh->count > 0)) {
        return 0;
    }
    rc = tree_find(em, n, index, &path);
    e = path.here;
    if (rc != 0 || e.count == 0 || !e.unwritten || index - e.index >= e.count ||
        (uint64_t)e.index + e.count > end) {
        return rc;
    }
    rc = fill_zero(em, n, &e);
    rc = rc == 0 ? ext2_tx_begin(em, &tx, EXT2_MAP_ROOM + 2, 0) : rc;
    if (rc != 0) {
        return rc;
    }
    rc = ext2_tx_data(em, n, (uint64_t)e.index << em->block_shift,
                      (uint64_t)e.count << em->block_shift);
    rc = rc == 0 ? ext4_extent_map(em, n, e.index, e.count, EXT2_MAP_WRITTEN, &run) : rc;
    err = n->fenced ? 0 : ext2_inode_store(em, n);
    ext2_tx_note(em, n, 1);
    ext2_tx_end(&tx);
    rc = rc != 0 ? rc : err;
    return rc != 0 ? rc : 1;
}

/* ---- the release ---- */

/*
 * A release goes from the end of its range in rounds, each a change of one leaf
 * after which the tree is whole and the inode stored. A round changes at most
 *
 *    5  the leaf and the nodes above it
 *   10  the bitmap and the descriptor's block for each node left empty
 *   16  the same for UNMAP_RUNS runs, each in one group
 *    2  the inode's table block and the superblock, for a report of damage
 *
 * and the first, which may cut an extent in two and split nodes for that, 5 old
 * nodes, 5 new ones with 10 blocks for theirs, 2 for the run's and those 2. The
 * blocks of a directory and of a link are metadata, which the journal forgets
 * one by one, as it does the 5 nodes.
 */
#define UNMAP_RUNS    8
#define UNMAP_ROOM    33
#define UNMAP_META    115u
#define UNMAP_REVOKES (UNMAP_META + 5)

/* The runs of the volume that a round releases, `sum` blocks. */
struct tree_freed {
    struct ext2_run run[UNMAP_RUNS];
    int count;
    uint32_t sum;
    int how; /* what they are, as `ext2_block_free` is told */
};

/** Add to `f` the `count` blocks from `phys` on, all in one group. */
static void freed_add(struct tree_freed *f, ext2_blk_t phys, uint32_t count)
{
    f->run[f->count].phys = phys;
    f->run[f->count++].count = count;
    f->sum += count;
}

/** The first of the `count` blocks that end before block `end` of the volume
 * which is in the group of the last. */
static ext2_blk_t freed_from(const struct ext2_mount *em, ext2_blk_t end, uint32_t count)
{
    uint32_t in;

    (void)ext2_group_of(em, end - 1, &in);
    return in < count - 1 ? end - 1 - in : end - count;
}

/** Add to the change `c`, which takes the extent its way led to out of a leaf,
 * the extents before it in that leaf, each whole and in one group, back to
 * block `from` of the file and as many as the round has room for. `*to` becomes
 * the first block of the file released. 0 or -errno. */
static int tree_cut_more(struct tree_change *c, uint32_t from, uint32_t *to, struct tree_freed *f)
{
    const uint8_t *p = (const uint8_t *)c->n->block;
    struct ext2_meta m;

    if (c->path.depth > 0) {
        int rc = tree_get(c->em, c->n, c->path.step[c->path.depth].blk, META_READ, &m);

        if (rc != 0) {
            return rc;
        }
        p = m.data;
    }
    while (c->edit.at > 0 && f->count < UNMAP_RUNS) {
        struct tree_extent e;

        tree_extent_get(p, c->edit.at - 1, &e);
        if (e.index < from || freed_from(c->em, e.phys + e.count, e.count) != e.phys ||
            (f->how == EXT2_FREE_META && f->sum + e.count > UNMAP_META)) {
            break;
        }
        freed_add(f, e.phys, e.count);
        *to = e.index;
        c->edit.at--;
        c->edit.drop++;
    }
    return c->path.depth > 0 ? ext2_meta_put(&m, 0) : 0;
}

/** Take out the leaf that the way of `c` led to, which has no entry: nothing
 * here leaves one, but Linux reads a file that has. `*to` goes down to the
 * first block that the leaf would have mapped, or to `from`. 0, or -errno with
 * `*to` as it was. */
static int tree_cut_empty(struct tree_change *c, uint32_t from, uint32_t *to)
{
    uint32_t first = c->path.step[c->path.depth].first;
    int rc;

    first = first > from && first < *to ? first : from;
    tree_edit_make(c, 0, 0, 0);
    rc = tree_change(c, 0);
    if (rc == 0) {
        *to = first;
    }
    return rc;
}

/** Release the last blocks that `n` has in [`from`, `*to`), as many as one
 * round does, and bring `*to` down to the first of them, or to `from` when
 * there are none left. With `unused` they are blocks of a regular file that
 * nothing was put into. 0, or -errno with `*to` at the end of what `n` still
 * has there. */
static int tree_cut(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t *to,
                    int unused)
{
    struct tree_extent was, put[2];
    uint32_t last, end, first, i = 0;
    struct tree_change c;
    struct tree_freed f;
    int rc = tree_start(&c, em, n, *to - 1), err, k;
    ext2_blk_t stop;

    if (rc != 0) {
        return rc;
    }
    if (c.path.depth > 0 && c.path.step[c.path.depth].count == 0) {
        return tree_cut_empty(&c, from, to);
    }
    was = c.path.here;
    last = was.index + was.count;
    if (was.count == 0 || last <= from) {
        *to = from;
        return 0;
    }
    f.count = 0;
    f.sum = 0;
    f.how = unused ? EXT2_FREE_UNUSED : (n->mode & S_IFMT_) != S_IFREG_ ? EXT2_FREE_META : 0;
    end = last < *to ? last : *to;
    first = was.index > from ? was.index : from;
    if (f.how == EXT2_FREE_META && end - first > UNMAP_META) {
        first = end - UNMAP_META;
    }
    stop = was.phys + (end - was.index);
    first = end - (uint32_t)(stop - freed_from(em, stop, end - first));
    freed_add(&f, was.phys + (first - was.index), end - first);
    if (first > was.index) {
        put[i] = was;
        put[i++].count = first - was.index;
    }
    if (*to < last) {
        put[i] = was;
        put[i].index = end;
        put[i].phys = stop;
        put[i++].count = last - end;
    }
    tree_edit_make(&c, put, i, 1);
    rc = i == 0 ? tree_cut_more(&c, from, &first, &f) : 0;
    rc = rc == 0 ? tree_change(&c, ext2_alloc_hint(em)) : rc;
    if (rc != 0) {
        return rc;
    }
    *to = first;
    for (k = 0; k < f.count; k++) {
        ext2_blk_t phys = f.run[k].phys;

        block_settle(em->dev, phys << (em->block_shift - 9),
                     (uint64_t)f.run[k].count << (em->block_shift - 9));
        err = ext2_block_free(em, n, phys, f.run[k].count, f.how);
        rc = rc != 0 ? rc : err;
    }
    ext2_node_blocks_sub(n, f.sum * (em->block_size / 512));
    return rc;
}

/** Take the one node under the root of `n`'s tree into the root when its
 * entries fit there, and release it. 1 when it did, 0 when there is nothing to
 * take, or -errno. */
static int tree_narrow(struct ext2_mount *em, struct ext2_node *n)
{
    uint8_t *p = (uint8_t *)n->block;
    ext2_blk_t blk = tree_child(p, 0);
    struct ext2_meta m;
    uint32_t count;
    int rc;

    if (tree_height(p) == 0 || tree_count(p) != 1) {
        return 0;
    }
    rc = ext2_inode_ready(em, n, n->size);
    rc = rc == 0 ? tree_get(em, n, blk, META_READ, &m) : rc;
    if (rc != 0) {
        return rc;
    }
    count = tree_count(m.data);
    if (count > tree_room(p) ||
        tree_child_fault(em, m.data, tree_key(p, 0), TREE_END, tree_height(p) - 1)) {
        return ext2_meta_put(&m, 0); /* damage is the next look-up's to report */
    }
    ext2_node_dirty(n);
    k_memcpy(p + TREE_ENTRY, m.data + TREE_ENTRY, count * TREE_ENTRY);
    LE16_PUT(p + 2, count);
    LE16_PUT(p + 6, tree_height(m.data));
    (void)ext2_meta_put(&m, 0);
    ext2_node_blocks_sub(n, em->block_size / 512);
    rc = ext2_block_free(em, n, blk, 1, EXT2_FREE_META);
    return rc != 0 ? rc : 1;
}

/** Release what `n` has in [`from`, `*to`), which is not empty, in the caller's
 * handle, which is opened again between two rounds when it has no room for the
 * next. `unused` and `*to` are as `tree_cut` has them. Only the look for the
 * range's end judges the root, which `tree_narrow` trusts. 0 or -errno. */
static int unmap_rounds(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t *to,
                        int unused)
{
    int rc = 0, err;

    while (rc == 0) {
        rc = n->fenced || (em->dev->flags & BLOCK_WRITE_FAILED)
                 ? -EIO
                 : ext2_tx_room(em, UNMAP_ROOM, UNMAP_REVOKES);
        if (rc < 0) {
            break;
        }
        if (from < *to) {
            rc = tree_cut(em, n, from, to, unused);
        } else {
            do {
                rc = tree_narrow(em, n);
            } while (rc > 0);
            rc = rc == 0 ? 1 : rc; /* the last round */
        }
        err = n->fenced ? 0 : ext2_inode_store(em, n);
        rc = rc < 0 || err == 0 ? rc : err;
        sched_service_point();
    }
    return rc < 0 ? rc : 0;
}

/** `ext4_extent_unmap`, and with `unused` `ext4_extent_trim`, with `*to` as
 * `tree_cut` leaves it. */
static int tree_unmap(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t *to,
                      int unused)
{
    struct ext2_tx tx;
    int rc;

    if (!em->journal) {
        return -EROFS;
    }
    if (from >= *to) {
        return 0;
    }
    rc = ext2_tx_begin(em, &tx, UNMAP_ROOM, UNMAP_REVOKES);
    if (rc != 0) {
        return rc;
    }
    rc = unmap_rounds(em, n, from, to, unused);
    ext2_tx_end(&tx);
    if (rc == 0) {
        ext2_em_balance(em);
    }
    return rc;
}

int ext4_extent_unmap(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t to)
{
    ext2_assert_node_locked(n);
    return tree_unmap(em, n, from, &to, 0);
}

int ext4_extent_trim(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t *to)
{
    return tree_unmap(em, n, from, to, 1);
}

/* ---- the move of a file's end ---- */

/*
 * A range taken out of a file, or put into it, moves all that the file has
 * behind the range: each extent there begins at another block of the file, and
 * with the first extent of a leaf the entries above it that lead there. The
 * leaves are gone over in an order that keeps the tree sound after each one:
 * from the range on when the extents move down, and from the end when they move
 * up. The nodes are counted first, and one handle has them all, with the
 * release of a range taken out, when a transaction holds so many: a stop then
 * leaves the file as it was or as it was to be. A file with more is moved in
 * rounds, and a stop between two leaves a hole as long as the range at another
 * place than the caller asked for, as it does on Linux, and loses no block.
 */
#define SHIFT_BESIDE 2 /* the inode and the superblock, beside the nodes */
#define SHIFT_ROOM   (TREE_DEPTH + SHIFT_BESIDE) /* for a leaf and the nodes above it */

/* What a walk over the leaves does with each. */
#define SHIFT_LOOK  0 /* read and check it */
#define SHIFT_LEAVE 1 /* and have the handle's leave to change it */
#define SHIFT_MAKE  2 /* and change it */

/* A move of all that `n` has from its block `from` on, by `by` blocks. */
struct tree_shift {
    struct ext2_mount *em;
    struct ext2_node *n;
    uint32_t from, by;
    int down;
    uint32_t at;    /* a block of the file that the next leaf maps */
    int over;       /* there is no next leaf */
    int whole;      /* the handle has the room for every node of the move */
    uint32_t nodes; /* the nodes a SHIFT_LOOK went over */
    uint32_t early; /* those of them on the way of a leaf that begins before `from` */
    uint32_t runs;  /* and the extents in such leaves */
};

/** Move the entries [`i`, `end`) of node `p` that begin at `s->from` or
 * behind it. */
static void shift_entries(const struct tree_shift *s, uint8_t *p, uint32_t i, uint32_t end)
{
    for (; i < end; i++) {
        uint32_t key = tree_key(p, i);

        if (key >= s->from) {
            LE32_PUT(p + (i + 1) * TREE_ENTRY, s->down ? key - s->by : key + s->by);
        }
    }
}

/** The highest level that changes with the leaf of `path`: a node's entry on
 * the way moves when the first block below it does. */
static int shift_top(const struct tree_shift *s, const struct tree_path *path)
{
    int level = path->depth;

    while (level > 0 && path->step[level].first >= s->from) {
        if (path->step[--level].at != 0) {
            break;
        }
    }
    return level;
}

/** Set `s` to the leaf after that of `path`, in the order of the move, or to
 * its end. */
static void shift_next(struct tree_shift *s, const struct tree_path *path)
{
    int level = path->depth;

    if (s->down) {
        s->at = path->end;
        s->over = path->end == TREE_END;
        return;
    }
    while (level > 0 && path->step[level - 1].at == 0) {
        level--;
    }
    s->over = level == 0 || path->step[path->depth].first <= s->from;
    s->at = s->over ? 0 : path->step[path->depth].first - 1;
}

/** Have the handle's leave for every node of `path`, which keeps those in the
 * cache that only lead to a leaf too, so that no read is left to fail between
 * two changes; or with `make` change the leaf and what changes above it. 0 or
 * -errno. */
static int shift_leaf(const struct tree_shift *s, const struct tree_path *path, int make)
{
    int level = path->depth, top = make ? shift_top(s, path) : 1, rc = 0;

    for (; rc == 0 && level >= top; level--) {
        const struct tree_step *step = &path->step[level];
        uint32_t i = level == path->depth ? 0 : step->at;
        uint32_t end = level == path->depth ? step->count : i + 1;
        struct ext2_meta m;

        if (level > 0) {
            rc = tree_get(s->em, s->n, step->blk, META_CHANGE, &m);
            if (rc == 0) {
                if (make) {
                    shift_entries(s, m.data, i, end);
                }
                rc = ext2_meta_put(&m, make);
            }
        } else if (make) {
            ext2_node_dirty(s->n);
            shift_entries(s, (uint8_t *)s->n->block, i, end);
        }
    }
    return rc;
}

/** The nodes of `path` that are not on the way of the leaf before it, whose
 * blocks are in `seen`, and are there after this. */
static uint32_t shift_fresh(const struct tree_path *path, ext2_blk_t *seen)
{
    uint32_t fresh = 0;
    int level;

    for (level = 1; level <= path->depth; level++) {
        fresh += path->step[level].blk != seen[level];
        seen[level] = path->step[level].blk;
    }
    return fresh;
}

/** Go over the next leaves of `s`, `*leaves` at most, and do `what` with each
 * (SHIFT_). `*leaves` becomes the number done. A SHIFT_LOOK counts what it goes
 * over in `s`. A SHIFT_LEAVE asks for the room of each leaf but the first,
 * which the caller's handle has, unless it has that of all (`s->whole`). 0; 1
 * when the handle has no room for more; or -errno. */
static int shift_walk(struct tree_shift *s, uint32_t *leaves, int what)
{
    ext2_blk_t seen[TREE_DEPTH + 1] = {0, 0, 0, 0, 0, 0};
    uint32_t most = *leaves, fresh;
    struct tree_path path;
    int rc = 0;

    for (*leaves = 0; *leaves < most && !s->over; ++*leaves) {
        rc = tree_find(s->em, s->n, s->at, &path);
        if (rc == 0 && what != SHIFT_MAKE) {
            fresh = shift_fresh(&path, seen);
            if (what == SHIFT_LEAVE) {
                rc = *leaves > 0 && !s->whole ? ext2_tx_more(s->em, fresh, 0) : 0;
            } else {
                s->nodes += fresh;
                if (path.step[path.depth].first < s->from) {
                    s->early = s->nodes;
                    s->runs += path.step[path.depth].count;
                }
            }
        }
        if (rc == 0 && what != SHIFT_LOOK) {
            rc = shift_leaf(s, &path, what == SHIFT_MAKE);
        }
        if (rc != 0) {
            break;
        }
        shift_next(s, &path);
        sched_service_point();
    }
    return rc;
}

/** Move the leaves of `s` that the caller's handle has room for, all of them or
 * none, and store the inode, whose size changes by `s->by` blocks with the
 * first leaf that moves up or the last that moves down. 0 or -errno. */
static int shift_round(struct tree_shift *s)
{
    uint64_t bytes = (uint64_t)s->by << s->em->block_shift;
    struct tree_shift ahead = *s;
    uint32_t leaves = ~0u;
    int first = !s->down && s->at == TREE_END - 1;
    int rc = ext2_inode_ready(s->em, s->n, s->n->size + (first ? bytes : 0));

    rc = rc == 0 ? shift_walk(&ahead, &leaves, SHIFT_LEAVE) : rc;
    if (rc < 0) {
        return rc;
    }
    s->n->extent.count = 0;
    rc = shift_walk(s, &leaves, SHIFT_MAKE);
    if (s->down ? s->over : first) {
        ext2_node_size_set(s->n, s->down ? s->n->size - bytes : s->n->size + bytes);
    }
    ext2_stamp(s->n, T_MTIME | T_CTIME);
    rc = rc == 0 ? ext2_inode_store(s->em, s->n) : rc;
    ext2_tx_note(s->em, s->n, 1);
    return rc == 0 ? 0 : tree_half(s->em, s->n, rc);
}

/** Cut the extent of `n` that goes across its block `at` in two there, in the
 * caller's handle. 0 or -errno. */
static int tree_part(struct ext2_mount *em, struct ext2_node *n, uint32_t at)
{
    struct tree_extent put[2];
    struct tree_change c;
    int rc = tree_start(&c, em, n, at);
    uint32_t in;

    if (rc != 0 || c.path.here.count == 0) {
        return rc;
    }
    in = at - c.path.here.index;
    if (in == 0 || in >= c.path.here.count) {
        return 0;
    }
    put[0] = put[1] = c.path.here;
    put[0].count = in;
    put[1].index = at;
    put[1].count -= in;
    put[1].phys += in;
    tree_edit_make(&c, put, 2, 1);
    return tree_change(&c, ext2_alloc_hint(em));
}

/** The block of the file behind all that the tree has, whose last leaf `path`
 * leads to. A disk may have one without an extent, whose first block then is
 * the last number in the tree. */
static uint32_t tree_tail(const struct tree_path *path)
{
    if (path->here.count != 0) {
        return path->here.index + path->here.count;
    }
    return path->depth > 0 ? path->step[path->depth].first + 1 : 0;
}

/** See that what `n` has can move up by `by` blocks from its block `from` on:
 * no number of the tree passes the last block a file may have, and an extent
 * begins at `from` or none goes across it. In handles of its own. 0; -EINVAL;
 * or -errno. */
static int shift_part(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t by)
{
    struct tree_path path;
    struct ext2_tx tx;
    int rc = tree_find(em, n, TREE_END - 1, &path), err;

    if (rc != 0) {
        return rc;
    }
    if (by > TREE_END - tree_tail(&path)) {
        return -EINVAL;
    }
    rc = ext2_tx_begin(em, &tx, EXT2_MAP_ROOM + 2, 0);
    if (rc != 0) {
        return rc;
    }
    rc = tree_part(em, n, from);
    err = n->fenced ? 0 : ext2_inode_store(em, n);
    ext2_tx_end(&tx);
    return rc != 0 ? rc : err;
}

/** Set `s` to the move of what `n` has from block `from` on by `by` blocks,
 * which begins with the leaf of that block when it goes `down`, and with the
 * last one when it goes up. */
static void shift_begin(struct tree_shift *s, struct ext2_mount *em, struct ext2_node *n,
                        uint32_t from, uint32_t by, int down)
{
    k_memset(s, 0, sizeof(*s));
    s->em = em;
    s->n = n;
    s->from = from;
    s->by = by;
    s->down = down;
    s->at = down ? from : TREE_END - 1;
}

/** Read and check all leaves of the move `s`, before the first is changed, and
 * take their number of nodes from the walk: the room that a handle for the
 * whole move needs, or that of one leaf when no transaction holds so much, into
 * `*room`. 0 or -errno. */
static int shift_look(struct tree_shift *s, uint32_t *room)
{
    struct tree_shift look = *s;
    uint32_t leaves = ~0u;
    int rc = shift_walk(&look, &leaves, SHIFT_LOOK);

    s->whole = ext2_tx_holds(s->em, look.nodes + SHIFT_BESIDE, 0);
    *room = s->whole ? look.nodes + SHIFT_BESIDE : SHIFT_ROOM;
    return rc;
}

/** Make the move `s` in the caller's handle, which is opened again with `room`
 * blocks where it has fewer left and gets no more (`shift_look`). 0 or
 * -errno. */
static int shift_rounds(struct tree_shift *s, uint32_t room)
{
    int rc = 0;

    while (rc >= 0 && !s->over) {
        rc = s->n->fenced || (s->em->dev->flags & BLOCK_WRITE_FAILED)
                 ? -EIO
                 : ext2_tx_room(s->em, room, 0);
        rc = rc < 0 ? rc : shift_round(s);
    }
    return rc;
}

int ext4_extent_shift(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t by,
                      int down)
{
    struct tree_shift s;
    struct ext2_tx tx;
    uint32_t room = 0;
    int rc;

    ext2_assert_node_locked(n);
    if (!em->journal) {
        return -EROFS;
    }
    rc = down ? 0 : shift_part(em, n, from, by);
    shift_begin(&s, em, n, from, by, down);
    rc = rc == 0 ? shift_look(&s, &room) : rc;
    rc = rc == 0 ? ext2_tx_begin(em, &tx, room, 0) : rc;
    if (rc == -ENOSPC && s.whole) { /* a transaction holds less by now */
        s.whole = 0;
        room = SHIFT_ROOM;
        rc = ext2_tx_begin(em, &tx, room, 0);
    }
    if (rc != 0) {
        return rc;
    }
    rc = shift_rounds(&s, room);
    ext2_tx_end(&tx);
    ext2_em_balance(em);
    return rc;
}

/** Open `tx` for the release of the blocks before `look->from` that the walk
 * `look` went over and for the move behind them: with the room for both, when a
 * transaction holds that, so that no commit comes between. The release changes
 * the nodes on its way, a bitmap and a descriptor for each group of what it
 * frees and of the nodes that a cut inside an extent adds, and each of its
 * rounds asks for UNMAP_ROOM. 0 or -errno. */
static int collapse_begin(struct ext2_mount *em, struct ext2_tx *tx, const struct tree_shift *look)
{
    uint32_t added = TREE_DEPTH + 1, places = look->runs + look->early + added, groups, last;
    uint32_t blocks, revokes = look->early + UNMAP_REVOKES;
    int rc;

    groups = ext2_group_of(em, em->blocks - 1, &last) + 1;
    places = places < groups ? places : groups;
    blocks = look->nodes + added + 2 * places + SHIFT_BESIDE + UNMAP_ROOM;
    rc = ext2_tx_holds(em, blocks, revokes) ? ext2_tx_begin(em, tx, blocks, revokes) : -ENOSPC;
    return rc == -ENOSPC ? ext2_tx_begin(em, tx, UNMAP_ROOM, UNMAP_REVOKES) : rc;
}

int ext4_extent_collapse(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t to)
{
    uint32_t leaves = ~0u, room = 0, end = to;
    struct tree_shift s, look;
    struct ext2_tx tx;
    int rc;

    ext2_assert_node_locked(n);
    if (!em->journal) {
        return -EROFS;
    }
    shift_begin(&look, em, n, to, to - from, 1);
    look.at = from;
    rc = shift_walk(&look, &leaves, SHIFT_LOOK);
    rc = rc == 0 ? collapse_begin(em, &tx, &look) : rc;
    if (rc != 0) {
        return rc;
    }
    rc = unmap_rounds(em, n, from, &end, 0);
    shift_begin(&s, em, n, to, to - from, 1);
    rc = rc == 0 ? shift_look(&s, &room) : rc;
    rc = rc == 0 ? shift_rounds(&s, room) : rc;
    ext2_tx_end(&tx);
    ext2_em_balance(em);
    return rc;
}

void ext4_extent_init(struct ext2_node *n)
{
    uint8_t *p = (uint8_t *)n->block;

    ext2_node_dirty(n);
    k_memset(p, 0, sizeof(n->block));
    LE16_PUT(p, TREE_MAGIC);
    LE16_PUT(p + 4, TREE_ROOT_ROOM);
    n->flags |= EXT4_EXTENTS_FL;
}
