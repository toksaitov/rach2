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
    uint32_t at; /* the entry the way goes on through; in the leaf, how many
                  * extents begin at or before the block looked for */
};

/* The way to the leaf that has a block of the file, or would. */
struct tree_path {
    int depth;    /* the leaf's place in `step` */
    uint32_t end; /* the first block of the file past what that leaf may map, or,
                   * when the walk could not go on, the last node it reached */
    struct tree_step step[TREE_DEPTH + 1];
    struct tree_extent here; /* the leaf's last extent that begins at or before
                              * the block */
    uint32_t next;           /* where the one after it begins, or `end` */
};

int ext4_has_tree(const struct ext2_mount *em, const struct ext2_node *n)
{
    return (n->flags & EXT4_EXTENTS_FL) && (em->incompat & EXT4_INCOMPAT_EXTENTS);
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

/** What is wrong with the entries of node `p`, whose header is sound, or NULL:
 * each begins behind the one before it, and what it names may hold data. */
static const char *tree_entries_fault(const struct ext2_mount *em, const uint8_t *p)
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
        if (!ext2_data_run_ok(em, e.phys, e.count)) {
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
        why = tree_entries_fault(m->em, p);
    }
    if (why) {
        klog(KLOG_WARN, "ext2", "inode %d: extent block %lu has %s", (int)m->ino,
             (unsigned long)m->blk, why);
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
    path->here.count = 0;
    if (at > 0) {
        tree_extent_get(p, at - 1, &path->here);
    }
    path->next = at < tree_count(p) ? tree_key(p, at) : path->end;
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
    uint32_t first = 0;
    int level = 0, rc;

    path->end = TREE_END;
    path->depth = why ? 0 : (int)tree_height(p);
    if (!why) {
        why = tree_entries_fault(em, p);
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
        first = tree_key(p, at);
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
        why = tree_child_fault(em, p, first, path->end, (uint32_t)(path->depth - level));
    }
    if (level > 0) {
        (void)ext2_meta_put(&m, 0);
    }
    if (why) {
        klog(KLOG_WARN, "ext2", "inode %d: extent node %lu of level %d has %s", (int)n->ino,
             (unsigned long)blk, level, why);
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

/**
 * The run of a regular file is kept in its node, for the next look: a write or
 * a read of a file goes on where the last one ended. A directory's readers
 * share its lock, so nothing of theirs is kept.
 */
int ext4_extent_find(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                     uint32_t most, struct ext2_run *run)
{
    struct ext4_extent_cache found = n->extent;
    struct tree_path path;
    int rc;

    if (index == TREE_END) {
        run->count = 0;
        return -EFBIG;
    }
    if (index - found.index < found.count) {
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
        found.count = path.next - found.index;
        found.state = EXT2_RUN_HOLE;
    }
    run_from(&found, index, most, run);
    if ((n->mode & S_IFMT_) == S_IFREG_) {
        /* What is kept is no part of the file, which `const` speaks of. */
        ((struct ext2_node *)(uintptr_t)n)->extent = found;
    }
    return 0;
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
