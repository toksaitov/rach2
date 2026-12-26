/**
 * ext4_htree.c: directories with an index of hashes, as ext3 and ext4 keep
 * them: the checksum of a directory's block, the search, the split of a full
 * block, the first index and the listing in the order of the hashes.
 *
 * The blocks of the names are those of any directory. The first block is the
 * root of the index: `.` and `..`, whose record spans the rest of the block,
 * and behind them, for who does not look there, the version of the hash and
 * the entries. An entry has the first hash of a block and its number in the
 * directory. The root's name the leaves, blocks of names, or one level of
 * index blocks that do; each of those begins with an empty record of the whole
 * block. The first entry of an index block needs no hash, and has the room for
 * entries and their count in its place. The lowest bit of an entry's hash is
 * set when the block before has names of the same hash.
 */
#include "ext2_internal.h"
#include "crc32c.h"

/* The bytes of the root, from its start: the record of `..`, the index's own
 * fields and its entries; and those of a lower index block's entries. */
#define ROOT_DOTDOT  12u
#define ROOT_INFO    24u
#define ROOT_VERSION 28u
#define ROOT_LENGTH  29u
#define ROOT_LEVELS  30u
#define ROOT_ENTRIES 32u
#define NODE_ENTRIES 8u

#define INFO_BYTES  8u /* the root's fields behind `..`, which it has the count of */
#define ENTRY       8u
#define ENTRY_BLOCK 0x0FFFFFFFu /* the bits of an entry's block number */

/* The checksum of an index block is behind its room for entries, after four
 * bytes that are 0. */
#define INDEX_TAIL 8u

#define DIRENT_LEAST 12u /* the shortest record that has a name */

/* ---- the checksum of a block ---- */

/** The bytes of a directory's block of names that records may have: all but the
 * tail of a volume with checksums. */
uint32_t ext2_dir_end(const struct ext2_mount *em)
{
    return em->block_size - (em->csum.on ? EXT2_TAIL : 0);
}

/** The entries that an index block has room for whose first is at byte `first`.
 */
static uint32_t index_limit(const struct ext2_mount *em, uint32_t first)
{
    return (em->block_size - first - (em->csum.on ? INDEX_TAIL : 0)) / ENTRY;
}

/** The byte at which the entries of the index block `data` of `size` bytes
 * begin, told by its records as Linux's `get_dx_countlimit` tells it, or 0 for
 * a block that is none. */
static uint32_t index_first(const uint8_t *data, uint32_t size)
{
    if (ext2_le16(data + 4) == size) {
        return NODE_ENTRIES;
    }
    return ext2_le16(data + 4) == ROOT_DOTDOT &&
                   ext2_le16(data + ROOT_DOTDOT + 4) == size - ROOT_DOTDOT &&
                   ext2_le32(data + ROOT_INFO) == 0 && data[ROOT_LENGTH] == INFO_BYTES
               ? ROOT_ENTRIES
               : 0;
}

/**
 * The checksum that belongs in the directory block of `m` into `*sum`, and the
 * byte of the block where it is, or 0 for a block that has no place for one. It
 * begins with the inode's number and generation, and leaves out what an index
 * block has behind its last entry. Whether it is an index block its records
 * say, and not its end, where Linux leaves the tail of the block of names that
 * it was: on a volume with checksums no record of names reaches so far.
 */
static uint32_t dir_sum(const struct ext2_meta *m, uint32_t *sum)
{
    static const uint8_t zero[4] = {0, 0, 0, 0};
    uint32_t size = m->em->block_size, tail = size - EXT2_TAIL, first, room, count, crc;
    uint8_t raw[8];

    LE32_PUT(raw, m->ino);
    LE32_PUT(raw + 4, m->generation);
    crc = crc32c(m->em->csum.seed, raw, sizeof(raw));
    first = index_first(m->data, size);
    if (first == 0) {
        *sum = crc32c(crc, m->data, tail);
        return ext2_le32(m->data + tail) == 0 &&
                       ext2_le32(m->data + tail + 4) == (EXT2_TAIL | EXT2_FT_TAIL << 24)
                   ? size - 4
                   : 0;
    }
    room = ext2_le16(m->data + first) * ENTRY;
    count = ext2_le16(m->data + first + 2) * ENTRY;
    if (count > room || first + room + INDEX_TAIL > size) {
        return 0;
    }
    crc = crc32c(crc, m->data, first + count);
    crc = crc32c(crc, m->data + first + room, 4);
    *sum = crc32c(crc, zero, 4);
    return first + room + 4;
}

/** The rule of a directory's block that comes from the disk: on a volume with
 * checksums it has a place for its own, and the right one there. What its
 * records and entries say is judged by whoever reads them, each time. 0, or
 * -EIO with a record. */
int ext2_dir_check(const struct ext2_meta *m)
{
    uint32_t at, sum = 0;

    if (!m->em->csum.on) {
        return 0;
    }
    at = dir_sum(m, &sum);
    if (at == 0 || ext2_le32(m->data + at) != sum) {
        klog(KLOG_WARN, "ext2", "directory %d: block %llu: %s", (int)m->ino, (uint64_t)m->blk,
             at == 0 ? "no place for a checksum" : "bad checksum");
        return -EIO;
    }
    return 0;
}

/** Put its checksum in a directory's block that goes to the disk. */
void ext2_dir_seal(struct ext2_meta *m)
{
    uint32_t at, sum = 0;

    if (m->em->csum.on) {
        at = dir_sum(m, &sum);
        if (at != 0) {
            LE32_PUT(m->data + at, sum);
        }
    }
}

/** Make the record at byte `last` of the new block `block` of names, whose rest
 * is zeros, reach to the end of them, and put the tail behind it on a volume
 * with checksums. */
void ext2_dir_block_end(const struct ext2_mount *em, uint8_t *block, uint32_t last)
{
    uint32_t end = ext2_dir_end(em);

    LE16_PUT(block + last + 4, end - last);
    if (em->csum.on) {
        LE16_PUT(block + end + 4, EXT2_TAIL);
        block[end + 7] = EXT2_FT_TAIL;
    }
}

/* ---- the way down an index ---- */

/** Whether the directories of the volume are kept in the order of the hashes:
 * it has the feature for it and a journal, without which this driver keeps an
 * index of no directory it changes (`ext2_dir_settle`). */
int ext4_dir_hashed(const struct ext2_mount *em)
{
    uint32_t both = EXT2_COMPAT_HAS_JOURNAL | EXT2_COMPAT_DIR_INDEX;

    return (em->compat & both) == both;
}

/** Whether directory `d` has an index, of whatever worth. */
int ext4_dir_indexed(const struct ext2_mount *em, const struct ext2_node *d)
{
    return (d->flags & EXT2_INDEX_FL) != 0 && ext4_dir_hashed(em);
}

/** Refuse the index of `way`, damaged as `why` says, with a record. The volume
 * is marked for a check, which makes the index again, but the mount's policy
 * for errors has no part in it: every name can still be read, as on Linux,
 * which warns here too. */
static int index_bad(struct ext4_htree_way *way, const char *why)
{
    klog(KLOG_WARN, "ext2", "directory %d: %s", (int)way->d->ino, why);
    (void)ext2_state_change(way->em, EXT2_ERROR_FS, 0);
    return EXT4_HTREE_DAMAGED;
}

/** Read the two words at byte `at` of block `block` of the directory. 0, or
 * -errno. */
static int way_words(struct ext4_htree_way *way, uint32_t block, uint32_t at, uint32_t word[2])
{
    uint8_t raw[8];
    const uint8_t *p;
    int rc = ext2_dir_word(way->em, way->d, way->w, (block << way->em->block_shift) + at, raw, &p);

    if (rc == 0) {
        word[0] = ext2_le32(p);
        word[1] = ext2_le32(p + 4);
    }
    return rc;
}

/** Take index block `block` for step `level` of the way, at its first entry,
 * when its count and its room are right. 0, EXT4_HTREE_DAMAGED or -errno. */
static int step_open(struct ext4_htree_way *way, uint32_t level, uint32_t block)
{
    struct ext4_htree_step *step = &way->step[level];
    uint32_t word[2];
    int rc;

    step->block = block;
    step->first = level == 0 ? ROOT_ENTRIES : NODE_ENTRIES;
    step->at = 0;
    if (level > 0) {
        rc = way_words(way, block, 0, word);
        if (rc != 0) {
            return rc;
        }
        if (word[0] != 0 || (word[1] & 0xFFFFu) != way->em->block_size) {
            return index_bad(way, "its index names a block of names for one of its own");
        }
    }
    rc = way_words(way, block, step->first, word);
    if (rc != 0) {
        return rc;
    }
    step->limit = word[0] & 0xFFFFu;
    step->count = word[0] >> 16;
    if (step->limit != index_limit(way->em, step->first) || step->count == 0 ||
        step->count > step->limit) {
        return index_bad(way, "a block of its index has a wrong count");
    }
    return 0;
}

/** Read the entry that step `level` stands at: its hash, which the first has
 * none of, and the block it names, which is neither that step's nor one above
 * it: an index block reads as an empty block of names, and a new name would be
 * written over it. 0, EXT4_HTREE_DAMAGED or -errno. */
static int step_entry(struct ext4_htree_way *way, uint32_t level, uint32_t *hash, uint32_t *block)
{
    const struct ext4_htree_step *step = &way->step[level];
    uint32_t word[2], i;
    int rc = way_words(way, step->block, step->first + step->at * ENTRY, word);

    if (rc != 0) {
        return rc;
    }
    *hash = word[0];
    *block = word[1] & ENTRY_BLOCK;
    if (*block == 0 || *block >= (uint32_t)(way->d->size >> way->em->block_shift)) {
        return index_bad(way, "its index names a block past its end");
    }
    for (i = 0; i <= level; i++) {
        if (way->step[i].block == *block) {
            return index_bad(way, "a block of its index is below itself");
        }
    }
    return 0;
}

/** Go to the last entry of `step` whose hash is not past `hash`: the block that
 * may have it first. 0 or -errno. */
static int step_seek(struct ext4_htree_way *way, struct ext4_htree_step *step, uint32_t hash)
{
    uint32_t low = 1, high = step->count, middle, word[2];
    int rc;

    while (low < high) {
        middle = low + (high - low) / 2;
        rc = way_words(way, step->block, step->first + middle * ENTRY, word);
        if (rc != 0) {
            return rc;
        }
        if (word[0] > hash) {
            high = middle;
        } else {
            low = middle + 1;
        }
    }
    step->at = low - 1;
    return 0;
}

/** Begin the way at the root, when it begins with `.` and `..` and names a hash
 * and a depth there are. 0, EXT4_HTREE_DAMAGED or -errno. */
static int way_root(struct ext4_htree_way *way)
{
    uint32_t size = way->em->block_size, a[2], b[2], c[2], info[2];
    int rc = way_words(way, 0, 0, a);

    rc = rc == 0 ? way_words(way, 0, 8, b) : rc;
    rc = rc == 0 ? way_words(way, 0, 16, c) : rc;
    rc = rc == 0 ? way_words(way, 0, ROOT_INFO, info) : rc;
    if (rc != 0) {
        return rc;
    }
    if ((a[1] & 0xFFFFFFu) != (ROOT_DOTDOT | 1u << 16) || (b[0] & 0xFFu) != '.' ||
        (c[0] & 0xFFFFFFu) != ((size - ROOT_DOTDOT) | 2u << 16) ||
        (c[1] & 0xFFFFu) != ('.' | '.' << 8)) {
        return index_bad(way, "its index does not begin with '.' and '..'");
    }
    way->version = info[1] & 0xFFu;
    way->depth = (info[1] >> 16 & 0xFFu) + 1;
    if (info[0] != 0 || (info[1] >> 8 & 0xFFu) != INFO_BYTES || (info[1] >> 24 & 1u) != 0 ||
        way->version > EXT4_HASH_TEA || way->depth > EXT4_HTREE_DEPTH) {
        return index_bad(way, "its index is of an unknown kind");
    }
    return 0;
}

/** End the way down at block `block`, one of names, where a new name would go.
 * On a volume with checksums an index block is refused here: its first record
 * spans the whole block, as no record of names does beside the tail, and the
 * name would go over its entries and leave the checksum no place. 0,
 * EXT4_HTREE_DAMAGED or -errno. */
static int way_leaf(struct ext4_htree_way *way, uint32_t block)
{
    uint32_t word[2];
    int rc = 0;

    if (way->em->csum.on) {
        rc = way_words(way, block, 0, word);
        if (rc == 0 && (word[1] & 0xFFFFu) == way->em->block_size) {
            return index_bad(way, "its index names a block of its own for one of names");
        }
    }
    way->leaf = block;
    return rc;
}

/** Go from the root to the first leaf that may have the hash `major`. 0,
 * EXT4_HTREE_DAMAGED or -errno. */
static int way_down(struct ext4_htree_way *way, uint32_t major)
{
    uint32_t level, hash = 0, block = 0;
    int rc = 0;

    way->low = 0;
    for (level = 0; level < way->depth && rc == 0; level++) {
        rc = step_open(way, level, block);
        if (rc == 0) {
            rc = step_seek(way, &way->step[level], major);
        }
        if (rc == 0) {
            rc = step_entry(way, level, &hash, &block);
        }
        if (way->step[level].at > 0) {
            way->low = hash & ~1u;
        }
    }
    way->left = (uint32_t)(way->d->size >> way->em->block_shift);
    return rc == 0 ? way_leaf(way, block) : rc;
}

/** Make `way` the way through the index of directory `d`, read through `w`, to
 * the first leaf that may have `name`, whose hash goes to `way->hash`. The
 * caller holds the directory's lock. 0; EXT4_HTREE_DAMAGED for an index that
 * cannot be used, reported, without which the directory is read as any other;
 * or -errno. */
int ext4_htree_find(struct ext4_htree_way *way, struct ext2_mount *em, const struct ext2_node *d,
                    struct ext2_window *w, const char *name, uint32_t name_len)
{
    int rc;

    way->em = em;
    way->d = d;
    way->w = w;
    rc = way_root(way);
    if (rc == 0) {
        rc = ext4_name_hash(&em->hash, way->version, name, name_len, &way->hash);
    }
    return rc == 0 ? way_down(way, way->hash.major) : rc;
}

/**
 * Take `way` on to the next leaf in the order of the hashes: 1 with the first
 * hash that leaf may have in `*from`, its lowest bit set when names of the same
 * hash are in the leaf before; 0 after the last leaf; EXT4_HTREE_DAMAGED, also
 * for an index with more leaves than the directory has blocks; or -errno.
 */
int ext4_htree_next(struct ext4_htree_way *way, uint32_t *from)
{
    uint32_t level = way->depth, block, hash;
    int rc;

    while (level > 0 && way->step[level - 1].at + 1 >= way->step[level - 1].count) {
        level--;
    }
    if (level == 0) {
        return 0;
    }
    way->step[level - 1].at++;
    rc = step_entry(way, level - 1, from, &block);
    for (; level < way->depth && rc == 0; level++) {
        rc = step_open(way, level, block);
        if (rc == 0) {
            rc = step_entry(way, level, &hash, &block);
        }
    }
    if (rc != 0) {
        return rc;
    }
    if (way->left == 0) {
        return index_bad(way, "its index has more leaves than it has blocks");
    }
    way->left--;
    way->leaf = block;
    way->low = *from & ~1u;
    return 1;
}

/* ---- the index changed ---- */

/* A name of a block that is laid out anew. */
struct split_name {
    uint32_t hash;
    uint16_t at, len; /* its record's byte in the block, and the bytes it needs */
};

/* What a split works with: the names of a block and two new images, made before
 * anything changes. `w` has copies of the blocks it reads. */
struct split {
    struct ext2_mount *em;
    struct ext2_node *d;
    struct ext2_window w;
    struct split_name *name;
    uint32_t count;
    uint8_t *low, *high; /* a block each, zeroed */
};

/** Begin a split of `d`. 0 or -ENOMEM; `split_end` ends it either way. */
static int split_begin(struct split *s, struct ext2_mount *em, struct ext2_node *d)
{
    s->em = em;
    s->d = d;
    ext2_window_open(&s->w, WINDOW_COPY);
    s->count = 0;
    s->name = kmalloc(em->block_size / DIRENT_LEAST * sizeof(*s->name));
    s->low = kzalloc(em->block_size);
    s->high = kzalloc(em->block_size);
    return s->name && s->low && s->high ? 0 : -ENOMEM;
}

/** Give back what `split_begin` took. */
static void split_end(struct split *s)
{
    ext2_window_close(&s->w);
    kfree(s->name);
    kfree(s->low);
    kfree(s->high);
}

/** Read the names of the block of byte `at` of the directory from there on,
 * with their hashes by `version`, and leave the block in the window. 0, -ENOMEM
 * for a window without a copy, or the errors of `ext2_dir_scan_in`. */
static int split_read(struct split *s, uint32_t at, uint32_t version)
{
    uint32_t mask = s->em->block_size - 1, end = (at | mask) + 1, here;
    struct ext4_name_hash hash;
    struct split_name *name;
    struct ext2_scan sc;
    int got;

    while (at < end) {
        here = at;
        got = ext2_dir_scan_in(s->em, s->d, &s->w, &at, &sc, 0);
        if (got <= 0) {
            return got < 0 ? got : -EIO;
        }
        if (sc.ino == 0) {
            continue;
        }
        if (sc.name_len == 0 || s->count == s->em->block_size / DIRENT_LEAST) {
            return ext2_dir_damaged(s->em, s->d->ino, "an entry has no name");
        }
        (void)ext4_name_hash(&s->em->hash, version, sc.name, sc.name_len, &hash);
        name = &s->name[s->count++];
        name->hash = hash.major;
        name->at = (uint16_t)(here & mask);
        name->len = (uint16_t)ext2_dirent_len(sc.name_len);
    }
    return s->w.data ? 0 : -ENOMEM;
}

/** Sort the names by their hashes, by Shell's method. */
static void split_sort(struct split *s)
{
    struct split_name *n = s->name, held;
    uint32_t gap, i, j;

    for (gap = s->count / 2; gap > 0; gap /= 2) {
        for (i = gap; i < s->count; i++) {
            held = n[i];
            for (j = i; j >= gap && n[j - gap].hash > held.hash; j -= gap) {
                n[j] = n[j - gap];
            }
            n[j] = held;
        }
    }
}

/** Lay the names from the `from`th to before the `to`th, of the block in the
 * window, one behind the other in the zeroed block `block`. */
static void split_lay(const struct split *s, uint32_t from, uint32_t to, uint8_t *block)
{
    uint32_t at = 0, last = 0;

    for (; from < to; from++) {
        const uint8_t *old = s->w.data + s->name[from].at;

        k_memcpy(block + at, old, 8u + old[6]);
        LE16_PUT(block + at + 4, s->name[from].len);
        last = at;
        at += s->name[from].len;
    }
    ext2_dir_block_end(s->em, block, last);
}

/** Ask the journal's leave to change block `index` of the directory before
 * anything changes: the buffer stays with the block until the handle ends, so
 * that `split_put` cannot fail afterwards for want of memory or of a read. 0 or
 * -errno. */
static int split_leave(const struct split *s, uint32_t index)
{
    struct ext2_meta m;
    int rc = ext2_dir_hold(s->em, s->d, index, META_CHANGE, &m);

    return rc == 0 ? ext2_meta_put(&m, 0) : rc;
}

/** Make `image` the block `index` of the directory. 0 or -errno. */
static int split_put(const struct split *s, uint32_t index, const uint8_t *image)
{
    struct ext2_meta m;
    int rc = ext2_dir_hold(s->em, s->d, index, META_CHANGE, &m);

    if (rc != 0) {
        return rc;
    }
    ext2_dir_forget(s->em, s->d, index << s->em->block_shift);
    k_memcpy(m.data, image, s->em->block_size);
    return ext2_meta_put(&m, 1);
}

/** End a change of several blocks with `rc`. One that failed with a part of
 * them changed stops the journal, since the handle's commit would put that part
 * on the disk. */
static int split_over(const struct split *s, int rc)
{
    if (rc != 0) {
        klog(KLOG_CRIT, "ext2", "directory %d: a split failed half made", (int)s->d->ino);
        jbd2_abort(s->em->journal, rc);
    }
    return rc;
}

/** Hold the index block of `step` for a change, and point `*entries` at its
 * entries, which the caller has the count of. 0 or -errno. */
static int index_hold(const struct split *s, const struct ext4_htree_step *step,
                      struct ext2_meta *m, uint8_t **entries)
{
    int rc = ext2_dir_hold(s->em, s->d, step->block, META_CHANGE, m);

    if (rc != 0) {
        return rc;
    }
    *entries = m->data + step->first;
    if (ext2_le16(*entries) != step->limit || ext2_le16(*entries + 2) != step->count) {
        (void)ext2_meta_put(m, 0);
        return ext2_dir_damaged(s->em, s->d->ino, "its index changed under its lock");
    }
    return 0;
}

/** Put an entry for `block`, whose names begin at `hash`, behind the one that
 * `step` stands at, in an index block with room for it. 0 or -errno. */
static int index_insert(const struct split *s, const struct ext4_htree_step *step, uint32_t hash,
                        uint32_t block)
{
    struct ext2_meta m;
    uint8_t *entries, *at;
    int rc = index_hold(s, step, &m, &entries);

    if (rc != 0) {
        return rc;
    }
    at = entries + (step->at + 1) * ENTRY;
    k_memmove(at + ENTRY, at, (step->count - step->at - 1) * ENTRY);
    LE32_PUT(at, hash);
    LE32_PUT(at + 4, block);
    LE16_PUT(entries + 2, step->count + 1);
    return ext2_meta_put(&m, 1);
}

/** Keep the first `count` entries of the index block of `step`, or with `below`
 * not 0 make it a root whose one entry names that block, to which all of its
 * entries went. 0 or -errno. */
static int index_cut(const struct split *s, const struct ext4_htree_step *step, uint32_t count,
                     uint32_t below)
{
    struct ext2_meta m;
    uint8_t *entries;
    int rc = index_hold(s, step, &m, &entries);

    if (rc != 0) {
        return rc;
    }
    if (below != 0) {
        LE32_PUT(entries + 4, below);
        m.data[ROOT_LEVELS] = 1;
    }
    LE16_PUT(entries + 2, count);
    return ext2_meta_put(&m, 1);
}

/**
 * Make room for an entry in the last index block of `way`, which is full: the
 * upper half of a lower block goes to a new one, which the root has room to
 * name, or all of the root's entries go one level down, where there is room for
 * three more. -ENOSPC for a full index of the most levels, as Linux answers
 * without the feature `large_dir`. 0 or -errno.
 */
static int split_index(struct split *s, struct ext4_htree_way *way)
{
    const struct ext4_htree_step *step = &way->step[way->depth - 1];
    const struct ext4_htree_step *up = way->depth > 1 ? step - 1 : 0;
    uint32_t keep = up ? step->count / 2 : 0, moved = step->count - keep, word[2], fresh = 0;
    int rc;

    if (up && up->count == up->limit) {
        klog(KLOG_WARN, "ext2", "directory %d: its index is full", (int)s->d->ino);
        return -ENOSPC;
    }
    rc = way_words(way, step->block, step->first + keep * ENTRY, word);
    if (rc != 0 || !s->w.data) {
        return rc != 0 ? rc : -ENOMEM;
    }
    k_memcpy(s->high + NODE_ENTRIES, s->w.data + step->first + keep * ENTRY, moved * ENTRY);
    LE16_PUT(s->high + 4, s->em->block_size);
    LE16_PUT(s->high + NODE_ENTRIES, index_limit(s->em, NODE_ENTRIES));
    LE16_PUT(s->high + NODE_ENTRIES + 2, moved);
    rc = split_leave(s, step->block);
    rc = rc == 0 && up ? split_leave(s, up->block) : rc;
    rc = rc == 0 ? ext2_dir_append(s->em, s->d, s->high, &fresh) : rc;
    if (rc != 0) {
        return rc;
    }
    rc = index_cut(s, step, up ? keep : 1, up ? 0 : fresh);
    rc = rc == 0 && up ? index_insert(s, up, word[0], fresh) : rc;
    return split_over(s, rc);
}

/**
 * Make room in the leaf of `way`, whose index block has room for an entry. Its
 * names move together when they take half of it at most. Otherwise the upper
 * ones by their hashes, half of the bytes, go to a new block. Either way each
 * block then has room for the longest name: at least a third of the smallest
 * block. 0 or -errno.
 */
static int split_leaf(struct split *s, struct ext4_htree_way *way)
{
    uint32_t half = s->em->block_size / 2, all = 0, moved = 0, fresh = 0, keep, hash;
    int rc = split_read(s, way->leaf << s->em->block_shift, way->version);

    if (rc != 0) {
        return rc;
    }
    split_sort(s);
    for (keep = 0; keep < s->count; keep++) {
        all += s->name[keep].len;
    }
    if (all <= half) {
        split_lay(s, 0, s->count, s->low);
        return split_put(s, way->leaf, s->low);
    }
    while (keep > 1 && moved + s->name[keep - 1].len / 2u <= half) {
        moved += s->name[--keep].len;
    }
    hash = s->name[keep].hash | (s->name[keep - 1].hash == s->name[keep].hash);
    split_lay(s, 0, keep, s->low);
    split_lay(s, keep, s->count, s->high);
    rc = split_leave(s, way->leaf);
    rc = rc == 0 ? split_leave(s, way->step[way->depth - 1].block) : rc;
    rc = rc == 0 ? ext2_dir_append(s->em, s->d, s->high, &fresh) : rc;
    if (rc != 0) {
        return rc;
    }
    rc = split_put(s, way->leaf, s->low);
    rc = rc == 0 ? index_insert(s, &way->step[way->depth - 1], hash, fresh) : rc;
    return split_over(s, rc);
}

/**
 * Take one step towards room for `name` in the leaf that the index of `d`
 * gives it, in the caller's handle: split the leaf, or first the index block
 * above it when that is full. After each step the index is whole, and the
 * caller looks for the room again. The caller holds the directory's lock alone,
 * on a volume with a journal. 0; EXT4_HTREE_DAMAGED; -ENOSPC; or -errno, with
 * the directory as it was or the journal stopped.
 */
int ext4_htree_split(struct ext2_mount *em, struct ext2_node *d, const char *name,
                     uint32_t name_len)
{
    const struct ext4_htree_step *last;
    struct ext4_htree_way way;
    struct split s;
    int rc = split_begin(&s, em, d);

    if (rc == 0) {
        rc = ext4_htree_find(&way, em, d, &s.w, name, name_len);
    }
    if (rc == 0) {
        last = &way.step[way.depth - 1];
        rc = last->count == last->limit ? split_index(&s, &way) : split_leaf(&s, &way);
    }
    split_end(&s);
    return rc;
}

/** Whether the block in the window of `s` begins with `.` and `..`, as each
 * directory made by any driver does: 1 with the byte after them in `*at`, 0, or
 * -errno. */
static int split_dots(struct split *s, uint32_t *at)
{
    struct ext2_scan sc;
    int got;

    *at = 0;
    got = ext2_dir_scan_in(s->em, s->d, &s->w, at, &sc, 0);
    if (got <= 0 || sc.ino == 0 || *at != ROOT_DOTDOT || !ext2_names_equal(sc.name, ".")) {
        return got < 0 ? got : 0;
    }
    got = ext2_dir_scan_in(s->em, s->d, &s->w, at, &sc, 0);
    if (got <= 0) {
        return got;
    }
    return sc.ino != 0 && *at < s->em->block_size && ext2_names_equal(sc.name, "..");
}

/**
 * Give directory `d`, whose one block is full, an index, in the caller's
 * handle: its names go to a second block, the only leaf yet, and the first
 * becomes the root. The caller holds the directory's lock alone, on a volume
 * with a journal. 0; EXT4_HTREE_NONE for a directory of more blocks, which
 * stays without, as Linux leaves it, for one that does not begin with `.` and
 * `..`, and for a volume whose hash is unknown; or -errno, with the directory
 * as it was or the journal stopped.
 */
int ext4_htree_make(struct ext2_mount *em, struct ext2_node *d)
{
    uint32_t at, fresh;
    struct split s;
    int rc;

    if (!ext4_dir_hashed(em) || em->hash.version > EXT4_HASH_TEA || d->size != em->block_size) {
        return EXT4_HTREE_NONE;
    }
    rc = split_begin(&s, em, d);
    if (rc == 0) {
        rc = split_dots(&s, &at);
        rc = rc == 0 ? EXT4_HTREE_NONE : rc < 0 ? rc : split_read(&s, at, em->hash.version);
    }
    if (rc == 0) {
        split_lay(&s, 0, s.count, s.high);
        k_memcpy(s.low, s.w.data, ROOT_INFO);
        LE16_PUT(s.low + ROOT_DOTDOT + 4, em->block_size - ROOT_DOTDOT);
        s.low[ROOT_VERSION] = (uint8_t)em->hash.version;
        s.low[ROOT_LENGTH] = INFO_BYTES;
        LE16_PUT(s.low + ROOT_ENTRIES, index_limit(em, ROOT_ENTRIES));
        LE16_PUT(s.low + ROOT_ENTRIES + 2, 1);
        rc = split_leave(&s, 0);
    }
    if (rc == 0) {
        rc = ext2_dir_append(em, d, s.high, &fresh);
        if (rc == 0) {
            LE32_PUT(s.low + ROOT_ENTRIES + 4, fresh);
            rc = split_put(&s, 0, s.low);
            if (rc == 0) {
                EXT2_NODE_SET(d, flags, d->flags | EXT2_INDEX_FL);
                rc = ext2_inode_store(em, d);
            }
            rc = split_over(&s, rc);
        }
    }
    split_end(&s);
    return rc;
}

/**
 * Give up the damaged index of `d`, in the caller's handle, so that its names
 * can change again and be looked for in every block, as Linux does. On a volume
 * with checksums the directory is refused instead, since its index blocks would
 * have theirs in the wrong place as blocks of names, and e2fsck makes the index
 * again. 0 or -errno.
 */
int ext4_htree_drop(struct ext2_mount *em, struct ext2_node *d)
{
    if (em->csum.on) {
        return -EIO;
    }
    klog(KLOG_WARN, "ext2", "directory %d: goes on without its index", (int)d->ino);
    EXT2_NODE_SET(d, flags, d->flags & ~EXT2_INDEX_FL);
    return ext2_inode_store(em, d);
}

/* ---- the listing ---- */

/*
 * A listing gives the names in the order of their hashes, which no split
 * changes. A name's place in it, its order, is 0 for `.`, 1 for `..` and the
 * hash and 2 for the rest. The position a program sees has to fit in a `long`
 * of 32 bits, so it is the upper 31 bits of the hash, as Linux gives a 32-bit
 * program, and names may share one. The handle therefore keeps the last name
 * given: whoever goes on from the last position goes on behind that name. A
 * seek to an older position begins with the first name that has it, so that it
 * may give a name twice and leaves none out.
 *
 * The names after a place are read a batch at a time, of a leaf or of the few
 * whose names share a hash, into the page the listing has. When there are more
 * than fit, the batch is the first of them.
 */
#define ORDER_DOTS   2u          /* the order of the first hash */
#define ORDER_END    0xFFFFFFFFu /* after every name's */
#define POSITION_END 0x7FFFFFFFu
#define BATCH        232u
#define HASH_ANY     0xFFFFFFFFu

/* What names are sorted by; when all three are equal, by their bytes. */
struct list_key {
    uint32_t order, minor;
    uint32_t sum; /* another hash, which a set of names made to share the first
                   * two does not share as well */
};

struct list_name {
    struct list_key key;
    uint32_t at; /* the byte of the directory where its entry is */
};

/* The state of a listing, in a directory's handle and as good as its lock. */
struct ext4_dir_list {
    uint32_t from;                     /* the order the batch begins at */
    uint32_t after;                    /* that of the next one, or ORDER_END */
    uint32_t count, next;              /* the batch's names, and the next to give */
    int read;                          /* there is a batch */
    int scanned;                       /* the index is damaged: every block is read */
    uint32_t hash;                     /* the EXT4_HASH_ it goes by, or HASH_ANY yet */
    int given;                         /* a name was given since the last seek: */
    struct list_key last;              /* the last one, */
    char last_name[EXT2_NAME_MAX + 1]; /* which nothing up to is given again */
    uint64_t version;                  /* the directory's when the batch was read */
    struct list_name name[BATCH];
};

/* A batch as it is read, through the window `w`. */
struct list_fill {
    struct ext2_mount *em;
    const struct ext2_node *d;
    struct ext2_window *w;
    struct ext4_dir_list *list;
    uint32_t version;     /* the EXT4_HASH_ of the directory */
    uint32_t least, most; /* the hashes of the last block's names lie between */
};

/** The position of the order `order`. */
static uint32_t list_position(uint32_t order)
{
    uint32_t half = (order - ORDER_DOTS) >> 1;

    if (order < ORDER_DOTS || order == ORDER_END) {
        return order < ORDER_DOTS ? order : POSITION_END;
    }
    return half > ORDER_DOTS ? half : ORDER_DOTS;
}

/** The first order that has the position `position`. */
static uint32_t list_order(uint32_t position)
{
    if (position >= POSITION_END) {
        return ORDER_END;
    }
    return position <= ORDER_DOTS ? position : position * 2 + ORDER_DOTS;
}

/** Below 0, 0 or above for the name `a` before, equal to or after `b`. */
static int names_compare(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

/** Below 0, 0 or above for the key `a` before, equal to or after `b`. */
static int keys_compare(const struct list_key *a, const struct list_key *b)
{
    if (a->order != b->order) {
        return a->order < b->order ? -1 : 1;
    }
    if (a->minor != b->minor) {
        return a->minor < b->minor ? -1 : 1;
    }
    return a->sum == b->sum ? 0 : a->sum < b->sum ? -1 : 1;
}

/** Whether the name `n` of the batch goes before another with `key`, `name`: 1,
 * 0 or -errno. */
static int list_before(const struct list_fill *f, const struct list_name *n,
                       const struct list_key *key, const char *name)
{
    int way = keys_compare(&n->key, key), got;
    uint32_t at = n->at;
    struct ext2_scan sc;

    if (way != 0) {
        return way < 0;
    }
    got = ext2_dir_scan(f->em, f->d, &at, &sc);
    return got <= 0 ? got : names_compare(sc.name, name) < 0;
}

/** Put the name `name` with `key`, whose entry is at byte `at`, in its place in
 * the batch. When that is full the last goes, and the next batch begins with
 * the first name left out. 0 or -errno. */
static int list_put(const struct list_fill *f, const struct list_key *key, const char *name,
                    uint32_t at)
{
    struct ext4_dir_list *list = f->list;
    uint32_t low = 0, high = list->count, middle, out;
    int before;

    while (low < high) {
        middle = low + (high - low) / 2;
        before = list_before(f, &list->name[middle], key, name);
        if (before < 0) {
            return before;
        }
        if (before) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    if (list->count == BATCH) {
        out = low == BATCH ? key->order : list->name[BATCH - 1].key.order;
        list->after = out < list->after ? out : list->after;
        if (low == BATCH) {
            return 0;
        }
        list->count--;
    }
    k_memmove(&list->name[low + 1], &list->name[low], (list->count - low) * sizeof(list->name[0]));
    list->name[low].key = *key;
    list->name[low].at = at;
    list->count++;
    return 0;
}

/** Take the names of block `block` of the directory that are to come into the
 * batch, and note between which hashes all of its names lie. 0 or -errno. */
static int list_block(struct list_fill *f, uint32_t block)
{
    struct ext4_dir_list *list = f->list;
    uint32_t at = block << f->em->block_shift, end = at + f->em->block_size, here;
    struct ext4_name_hash hash;
    struct list_key key;
    struct ext2_scan sc;
    int rc = 0;

    f->least = ORDER_END;
    f->most = 0;
    while (at < end && rc == 0) {
        here = at;
        rc = ext2_dir_scan_in(f->em, f->d, f->w, &at, &sc, 0);
        if (rc <= 0) {
            f->w->unread = sc.unread;
            return rc;
        }
        rc = 0;
        if (sc.ino == 0) {
            continue;
        }
        if (ext2_names_equal(sc.name, ".") || ext2_names_equal(sc.name, "..")) {
            key.order = sc.name[1] == '.';
            key.minor = 0;
        } else {
            (void)ext4_name_hash(&f->em->hash, f->version, sc.name, sc.name_len, &hash);
            key.order = hash.major + ORDER_DOTS;
            key.minor = hash.minor;
            f->least = hash.major < f->least ? hash.major : f->least;
            f->most = hash.major > f->most ? hash.major : f->most;
        }
        key.sum = ext2_name_sum(sc.name);
        if (key.order < list->from) {
            continue;
        }
        if (list->given && key.order == list->last.order) {
            int way = keys_compare(&key, &list->last);

            if (way < 0 || (way == 0 && names_compare(sc.name, list->last_name) <= 0)) {
                continue;
            }
        }
        rc = list_put(f, &key, sc.name, here);
    }
    return rc;
}

/** Read the batch through the index: the first leaf that has a name to come,
 * and those after it that go on with its last hash. The names of each leaf must
 * lie where the index has them and the next batch past this one, at a hash that
 * a name can have, so that a listing gives no name again and ends whatever the
 * index says. 0, EXT4_HTREE_DAMAGED or -errno. */
static int list_index(struct list_fill *f)
{
    struct ext4_dir_list *list = f->list;
    struct ext4_htree_way way;
    uint32_t hash = list->from < ORDER_DOTS ? 0 : list->from - ORDER_DOTS, low, before;
    int rc;

    way.em = f->em;
    way.d = f->d;
    way.w = f->w;
    rc = way_root(&way);
    if (rc != 0) {
        return rc;
    }
    f->version = way.version;
    rc = list->from < ORDER_DOTS ? list_block(f, 0) : 0;
    rc = rc == 0 ? way_down(&way, hash) : rc;
    while (rc == 0) {
        low = way.low;
        before = hash;
        rc = list_block(f, way.leaf);
        if (rc == 0) {
            rc = ext4_htree_next(&way, &hash);
        }
        if (rc != 0 && rc != 1) {
            return rc;
        }
        if (rc == 1 && (hash < before || hash >= EXT4_HASH_END)) {
            return index_bad(&way, "its index is out of order");
        }
        if (f->least < low || (rc == 1 && f->most >= hash)) {
            return index_bad(&way, "a name is not where its index has it");
        }
        if (rc == 0) {
            return 0;
        }
        rc = 0;
        if (!(hash & 1u) && list->count > 0) {
            hash += ORDER_DOTS;
            list->after = hash < list->after ? hash : list->after;
            break;
        }
    }
    return rc;
}

/** Read the batch that begins at `list->from`: through the index, or, without
 * one that can be used, from all the blocks, as the batches after it then are
 * too. 0 or -errno. */
static int list_read(struct list_fill *f)
{
    struct ext4_dir_list *list = f->list;
    uint32_t block, blocks = (uint32_t)(f->d->size >> f->em->block_shift);
    int rc;

    list->count = 0;
    list->next = 0;
    list->after = ORDER_END;
    f->version = list->hash == HASH_ANY ? f->em->hash.version : list->hash;
    rc = EXT4_HTREE_DAMAGED;
    if (ext4_dir_indexed(f->em, f->d) && !list->scanned) {
        rc = list_index(f);
        list->scanned = rc == EXT4_HTREE_DAMAGED;
    }
    list->hash = f->version;
    if (rc == EXT4_HTREE_DAMAGED) {
        list->count = 0;
        list->after = ORDER_END;
        rc = 0;
        for (block = 0; block < blocks && rc == 0; block++) {
            rc = list_block(f, block);
        }
    }
    list->read = rc == 0;
    list->version = f->d->dir_version;
    return rc;
}

/**
 * Bring the listing of `h` to the position `cursor`, under a share of the
 * directory's lock. Its order is chosen where it starts: that of the hashes for
 * a directory with an index, and for one of a single block, which may get an
 * index while it is listed; the bytes' for the rest, whose `h->list` is then
 * NULL. The caller sets `h->cursor` to the position that each call ends at. 0
 * or -ENOMEM.
 */
int ext4_list_begin(struct ext2_mount *em, struct ext2_dir_handle *h, uint32_t cursor)
{
    const struct ext2_node *d = h->file.node;
    struct ext4_dir_list *list = h->list;
    int fresh = !list;

    if (cursor == 0 || h->cursor == ~0u) {
        if (!ext4_dir_hashed(em) || em->hash.version > EXT4_HASH_TEA ||
            !(ext4_dir_indexed(em, d) || d->size == em->block_size)) {
            ext4_list_free(list);
            h->list = 0;
            return 0;
        }
        if (!list) {
            list = h->list = kmalloc(sizeof(*list));
            if (!list) {
                return -ENOMEM;
            }
        }
    }
    if (!list) {
        return 0;
    }
    if (fresh || cursor == 0 || h->cursor != cursor) {
        list->from = list_order(cursor);
        list->read = list->given = list->scanned = 0;
        list->hash = fresh || cursor == 0 ? HASH_ANY : list->hash;
    } else if (list->read && list->version != d->dir_version) {
        if (list->next == list->count) {
            list->from = list->after;
        } else if (list->given && list->last.order > list->from) {
            list->from = list->last.order;
        }
        list->read = 0;
    }
    return 0;
}

/** The next name of the listing of `h` in the order of the hashes, read through
 * `w`: 1 with the byte of its entry in `*at` and the position after it in
 * `*next`, 0 at the end, or -errno, with `w->unread` set for a block that could
 * not be read. The name is given once `ext4_list_take` says so. The position is
 * never 0, where a listing starts anew, though a damaged directory may have a
 * second "." to come. */
int ext4_list_next(struct ext2_mount *em, struct ext2_dir_handle *h, struct ext2_window *w,
                   uint32_t *at, uint32_t *next)
{
    struct ext4_dir_list *list = h->list;
    struct list_fill f;
    int rc;

    f.em = em;
    f.d = h->file.node;
    f.w = w;
    f.list = list;
    while (!list->read || list->next == list->count) {
        if (list->read) {
            list->from = list->after;
        }
        if (list->from == ORDER_END) {
            return 0;
        }
        rc = list_read(&f);
        if (rc != 0) {
            return rc;
        }
    }
    *at = list->name[list->next].at;
    *next = list_position(list->next + 1 < list->count ? list->name[list->next + 1].key.order
                                                       : list->after);
    *next = *next > 0 ? *next : 1;
    return 1;
}

/** Note that the name `name`, which `ext4_list_next` found, was given. */
void ext4_list_take(struct ext4_dir_list *list, const char *name)
{
    uint32_t i = 0;

    list->last = list->name[list->next++].key;
    list->given = 1;
    do {
        list->last_name[i] = name[i];
    } while (name[i++] && i < sizeof(list->last_name));
}

/** Free the listing `list` of a directory's handle, which may be NULL. */
void ext4_list_free(struct ext4_dir_list *list)
{
    kfree(list);
}
