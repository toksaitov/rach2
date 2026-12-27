/*
 * ext2_dir.c: the entries of an ext2 directory: the scan with its
 * summaries, the listing, and an entry added, removed and changed.
 */

#include "ext2_internal.h"

/* ---- directories ---- */

#define DIR_HINT_FIRST  2u
#define DIR_HINT_LAST   256u
#define DIR_HINT_BITS   1024u
#define DIR_HINT_HASHES 3u

/* What a block's summary is worth, the low bits of its `mark` (`struct
 * ext2_dir_hint`, `dir_hint_worth`). */
#define HINT_NONE  0 /* nothing: the block is read */
#define HINT_LOOSE 1 /* true, with names removed since its scan in the filter */
#define HINT_EXACT 2 /* true, and the filter has the block's names alone */
#define HINT_WORTH 3 /* the bits */
#define HINT_EPOCH 2 /* the shift of the check's epoch above them */
#define HINT_TAKEN 4 /* a scan is storing it: an odd epoch, in which none is used */

/* A block's summary: a filter of its names, and a space for a new record no
 * entry of the block exceeds. A complete scan makes it (`dir_hint_fill`), and
 * each change of an entry keeps it true (`dir_hint_added`,
 * `ext2_dir_hint_removed`). */
struct ext2_dir_hint {
    uint32_t names[DIR_HINT_BITS / 32];
    uint16_t room;
    volatile uint32_t mark; /* its worth, and the check's epoch it was made in */
};

/* A name search's input and the entry and offsets returned on a match. */
struct ext2_match {
    const char *name;       /* the name looked for, or NULL for room alone */
    struct ext2_room *room; /* the place of a new entry looked for too, or NULL */
    uint32_t hash;
    uint32_t epoch; /* the check's epoch when the search began */
    uint32_t at;
    uint32_t prev;
    struct ext2_scan entry;
};

/** Advance the directory's entry version before a write that may change
 * cached bytes even when it returns an error. The caller holds its lock. */
void ext2_dir_changed(struct ext2_node *d)
{
    ext2_assert_node_locked(d);
    d->dir_version++;
}

/** Make `w` a window that has no block yet, for a scan that may have one as
 * `how` says. */
void ext2_window_open(struct ext2_window *w, int how)
{
    w->data = 0;
    w->index = -1;
    w->shared = 0;
    w->copy = 0;
    w->how = how;
}

/** Leave the window's block, with its share given back: whatever may sleep
 * comes after this. */
static void window_leave(struct ext2_window *w)
{
    if (w->shared) {
        bcache_unshare(w->shared);
        w->shared = 0;
    }
    w->data = 0;
    w->index = -1;
}

/** Leave the window's block and free its copy. */
void ext2_window_close(struct ext2_window *w)
{
    window_leave(w);
    kfree(w->copy);
    w->copy = 0;
}

/** Share block `index` of directory `d` in the cache with `w`, when it is
 * there. On a volume with checksums `*sound` says whether the block is known to
 * have the right one, and is set when the cache knows it of the block shared;
 * one it does not know is not shared. 0, or -errno. */
static int window_share(struct ext2_mount *em, const struct ext2_node *d, struct ext2_window *w,
                        uint32_t index, int *sound)
{
    ext2_blk_t b = 0;
    int rc = ext2_block_at(em, d, index, &b);

    if (rc != 0 || b == 0) {
        return rc;
    }
    w->shared = ext2_block_share(em, READ_DATA, b, &w->data);
    if (w->shared && !*sound) {
        *sound =
            ext2_meta_sound(em, w->shared, (uint32_t)(w->data - w->shared->data), META_DIR, d->ino);
        if (!*sound) {
            window_leave(w);
        }
    }
    return 0;
}

/**
 * Move `w` to block `index` of directory `d`: shared in the cache when it is
 * there and the scan may, or else copied when it may, from the heap's page,
 * whose want leaves the scan to read each entry through the cache. On a volume
 * with checksums a block that nobody has checked since it was read is held once
 * for that (`ext2_dir_hold`). 0, or -EIO, with `w->unread` set when the read
 * failed (`ext2_read_data`).
 */
static int window_move(struct ext2_mount *em, const struct ext2_node *d, struct ext2_window *w,
                       uint32_t index)
{
    struct ext2_meta m;
    int rc = 0, sound = !em->csum.on;

    window_leave(w);
    if (w->how & WINDOW_SHARE) {
        rc = window_share(em, d, w, index, &sound);
    }
    if (rc == 0 && !sound) {
        rc = ext2_dir_hold(em, d, index, META_READ, &m);
        if (rc == 0) {
            rc = ext2_meta_put(&m, 0);
            sound = 1;
        }
        if (rc == 0 && (w->how & WINDOW_SHARE)) {
            rc = window_share(em, d, w, index, &sound);
        }
    }
    if (rc != 0) {
        return rc;
    }
    if (!w->shared && (w->how & WINDOW_COPY)) {
        if (!w->copy) {
            w->copy = kmalloc(em->block_size);
        }
        if (!w->copy) {
            w->how &= ~WINDOW_COPY;
            return 0;
        }
        rc = ext2_read_data(em, d, (uint64_t)index << em->block_shift, w->copy, em->block_size,
                            &w->unread);
        if (rc != 0) {
            return rc;
        }
        w->data = w->copy;
    }
    w->index = w->data ? (int64_t)index : -1;
    return 0;
}

/**
 * Point `*head` at the entry header at `at` in directory `d`, or at the eight
 * bytes there of its index: into window `w` when it has the block and they fit
 * in it, or else into `raw`. A header in the window also has its name there
 * once its lengths have been checked. 0, or -EIO, with `w->unread` set when the
 * read failed (`ext2_read_data`).
 */
int ext2_dir_word(struct ext2_mount *em, const struct ext2_node *d, struct ext2_window *w,
                  uint32_t at, uint8_t raw[8], const uint8_t **head)
{
    int64_t index = (int64_t)(at >> em->block_shift);
    uint32_t in = at & (em->block_size - 1);
    int rc;

    if (w->index != index) {
        rc = window_move(em, d, w, (uint32_t)index);
        if (rc != 0) {
            return rc;
        }
    }
    if (w->data && in + 8 <= em->block_size) {
        *head = w->data + in;
        return 0;
    }
    window_leave(w);
    *head = raw;
    return ext2_read_data(em, d, at, raw, 8, &w->unread);
}

/**
 * The entry at byte `*cursor` of directory `d`, the cursor moved past it: 1
 * with `sc` filled, 0 at the directory's end, or -EIO. A malformed entry, a
 * `rec_len` below 8 or not a multiple of 4, a record past its block or the
 * directory's size, a name past its record or an inode past the count, and
 * a directory whose size is not a whole number of blocks, as Linux's
 * `ext2_check_folio` refuses them (fs/ext2/dir.c:110-180), are -EIO with
 * the error bit set and a record; a failed read of the directory's block
 * is -EIO with `sc->unread` set and no report, which only a listing makes
 * (`ext2_readdir`). An entry with inode 0 is
 * returned with that inode and no name, and the caller skips it. Window `w`
 * keeps the entry's block at hand for the next one, and the caller must not
 * write that block while it scans, nor sleep while the window may be a share
 * (WINDOW_SHARE) until it leaves the block (`window_leave`), as this does
 * before it returns an error. When `wanted` is nonzero the caller needs a name
 * only for that inode, so the other names need not be copied.
 */
int ext2_dir_scan_in(struct ext2_mount *em, const struct ext2_node *d, struct ext2_window *w,
                     uint32_t *cursor, struct ext2_scan *sc, uint32_t wanted)
{
    uint8_t raw[8];
    const uint8_t *head;
    uint32_t at = *cursor;
    uint32_t in;
    int rc;

    w->unread = 0;
    sc->unread = 0;
    if (at >= d->size) {
        return 0;
    }
    if (d->size & (em->block_size - 1)) {
        klog(KLOG_WARN, "ext2", "directory %d: size %d is not a whole number of blocks",
             (int)d->ino, (int)d->size);
        ext2_mark_error(em);
        return -EIO;
    }
    in = at & (em->block_size - 1);
    rc = ext2_dir_word(em, d, w, at, raw, &head);
    if (rc != 0) {
        sc->unread = w->unread;
        return rc;
    }
    sc->ino = ext2_le32(head);
    sc->rec_len = ext2_le16(head + 4);
    sc->name_len = head[6];
    sc->type = head[7];
    if (sc->rec_len < 8 || sc->rec_len % 4 != 0 || in + sc->rec_len > em->block_size ||
        (uint64_t)at + sc->rec_len > d->size || sc->name_len + 8 > sc->rec_len ||
        sc->ino > em->inodes) {
        window_leave(w);
        klog(KLOG_WARN, "ext2", "directory %d: entry at %d is malformed", (int)d->ino, (int)at);
        ext2_mark_error(em);
        return -EIO;
    }
    if (sc->ino != 0) {
        if (head == raw) {
            rc = ext2_read_data(em, d, at + 8, sc->name, sc->name_len, &sc->unread);
            if (rc != 0) {
                return rc;
            }
        } else if (wanted == 0 || sc->ino == wanted) {
            k_memcpy(sc->name, head + 8, sc->name_len);
        }
    } else {
        sc->name_len = 0;
    }
    sc->name[sc->name_len] = '\0';
    *cursor = at + sc->rec_len;
    return 1;
}

/** `ext2_dir_scan_in` for one entry, with no block kept at hand after it. */
int ext2_dir_scan(struct ext2_mount *em, const struct ext2_node *d, uint32_t *cursor,
                  struct ext2_scan *sc)
{
    struct ext2_window w;
    int got;

    ext2_window_open(&w, WINDOW_SHARE);
    got = ext2_dir_scan_in(em, d, &w, cursor, sc, 0);
    ext2_window_close(&w);
    return got;
}

/** Refuse directory inode `ino`, damaged as `why` says: logged, reported to
 * the mount's policy (`ext2_mark_error`) and -EIO. The caller holds no
 * buffer. */
int ext2_dir_damaged(struct ext2_mount *em, uint32_t ino, const char *why)
{
    klog(KLOG_WARN, "ext2", "directory %d: %s", (int)ino, why);
    ext2_mark_error(em);
    return -EIO;
}

/** Whether the strings `a` and `b` are equal. */
int ext2_names_equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** The record length of an entry with a name of `name_len` bytes: the
 * 8-byte header and the name, rounded up to 4. */
uint32_t ext2_dirent_len(uint32_t name_len)
{
    return (8 + name_len + 3) & ~3u;
}

/** The space in an entry that can hold a new name: none in the tail of a block
 * of names, an empty record that has the block's checksum (`ext2_dir_seal`). */
uint32_t ext2_dirent_room(const struct ext2_scan *sc)
{
    if (sc->ino == 0) {
        return sc->type == EXT2_FT_TAIL && sc->rec_len == EXT2_TAIL ? 0 : sc->rec_len;
    }
    return sc->rec_len - ext2_dirent_len(sc->name_len);
}

/** Prepare the summaries of `d` under its lock, if the directory is large
 * enough and the heap has room, and return how many there are: at most the
 * first DIR_HINT_LAST blocks have one. Those that share the lock may make the
 * first array at once, of which one stays; a larger one is made only by a
 * caller that holds the lock alone, since the others read the old one. */
static uint32_t dir_hints(struct ext2_mount *em, struct ext2_node *d)
{
    uint32_t blocks = (uint32_t)(d->size >> em->block_shift);
    uint32_t count = d->dir_hints_count, had = count;
    struct ext2_dir_hint *h;

    if (blocks < DIR_HINT_FIRST || (d->size & (em->block_size - 1))) {
        return 0;
    }
    if (count >= blocks || count == DIR_HINT_LAST || (count && !sleep_lock_held(&d->lock))) {
        return count;
    }
    count = count ? count : DIR_HINT_FIRST;
    while (count < blocks && count < DIR_HINT_LAST) {
        count *= 2;
    }
    h = kmalloc(count * sizeof(*h));
    if (!h) {
        return had;
    }
    k_memset(h, 0, count * sizeof(*h));
    if (had) {
        k_memcpy(h, d->dir_hints, had * sizeof(*h));
        kfree(d->dir_hints);
        d->dir_hints = h;
    } else if (arch_atomic_cmpxchg_ptr((volatile uintptr_t *)&d->dir_hints, 0, (uintptr_t)h) != 0) {
        kfree(h);
        return d->dir_hints_count;
    }
    d->dir_hints_count = count;
    return count;
}

/** What the summary `h` is worth, a HINT_ value, in the check's epoch `epoch`:
 * nothing when it was made in another, since a check's repairs change blocks
 * outside the directory lock, or when there is none. */
static uint32_t dir_hint_worth(const struct ext2_dir_hint *h, uint32_t epoch)
{
    uint32_t mark = h ? h->mark : HINT_NONE;

    k_barrier();
    return (mark ^ (epoch << HINT_EPOCH)) <= HINT_WORTH ? mark & HINT_WORTH : HINT_NONE;
}

/** Take the summary `h` from the others that share the directory's lock, to
 * change it as a whole: 1 with its mark in `*was`, or 0 when another has it. */
static int dir_hint_take(struct ext2_dir_hint *h, uint32_t *was)
{
    *was = h->mark;
    return !(*was & HINT_TAKEN) && arch_atomic_cmpxchg(&h->mark, *was, HINT_TAKEN) == *was;
}

/** Make `h` the summary `fresh`, of a complete scan that began in the check's
 * epoch `epoch`, while others that share the directory's lock may read `h`. No
 * name of the directory changes meanwhile, so each word they read, the old one
 * or the new one, has the bits of every name of the block. A check since the
 * scan began, which repairs blocks without the lock, leaves `h` as it is, since
 * it may be of a scan after the check. The mark goes last. */
static void dir_hint_fill(const struct ext2_mount *em, struct ext2_dir_hint *h,
                          const struct ext2_dir_hint *fresh, uint32_t epoch)
{
    uint32_t mark;

    if (!dir_hint_take(h, &mark)) {
        return;
    }
    if (em->dir_check_epoch == epoch) {
        k_memcpy(h->names, fresh->names, sizeof(h->names));
        h->room = fresh->room;
        mark = epoch << HINT_EPOCH | HINT_EXACT;
    }
    k_barrier();
    h->mark = mark;
}

/** Forget the summary of the block at `at` before its bytes can change.
 * The caller holds the directory lock alone, including on the write's error
 * path. */
void ext2_dir_forget(struct ext2_mount *em, struct ext2_node *d, uint32_t at)
{
    uint32_t index = at >> em->block_shift;

    if (index < d->dir_hints_count) {
        d->dir_hints[index].mark = HINT_NONE;
    }
}

/** FNV-1a of the name as compared by `ext2_names_equal`, folded for the filter.
 * */
uint32_t ext2_name_sum(const char *name)
{
    uint32_t hash = 2166136261u;

    while (*name) {
        hash = (hash ^ (uint8_t)*name++) * 16777619u;
    }
    return hash ^ (hash >> 16);
}

/** Whether all three bits for `hash` are present. A match still needs a
 * scan of the entries, since unrelated names can set the same bits. */
static int dir_maybe_name(const struct ext2_dir_hint *h, uint32_t hash)
{
    unsigned int i;

    for (i = 0; i < DIR_HINT_HASHES; i++, hash >>= 10) {
        uint32_t bit = hash & (DIR_HINT_BITS - 1);

        if (!(h->names[bit / 32] & (1u << (bit % 32)))) {
            return 0;
        }
    }
    return 1;
}

/** Put `name` in the filter of a summary. */
static void dir_hint_name(struct ext2_dir_hint *h, const char *name)
{
    uint32_t hash = ext2_name_sum(name);
    unsigned int i;

    for (i = 0; i < DIR_HINT_HASHES; i++, hash >>= 10) {
        uint32_t bit = hash & (DIR_HINT_BITS - 1);

        h->names[bit / 32] |= 1u << (bit % 32);
    }
}

/** Include one entry in a summary that is still being built. */
static void dir_hint_entry(struct ext2_dir_hint *h, const struct ext2_scan *sc)
{
    uint32_t room = ext2_dirent_room(sc);

    if (room > h->room) {
        h->room = room;
    }
    if (sc->ino != 0) {
        dir_hint_name(h, sc->name);
    }
}

/** The summary of the block of `d` at `at`, or NULL when it has none, of
 * whatever epoch. The caller holds the directory lock alone. */
static struct ext2_dir_hint *dir_hint_of(struct ext2_mount *em, struct ext2_node *d, uint32_t at)
{
    uint32_t index = at >> em->block_shift;

    return index < d->dir_hints_count && (d->dir_hints[index].mark & HINT_WORTH)
               ? &d->dir_hints[index]
               : 0;
}

/** Keep the summary of the block at `at` true of `name`, which the caller is
 * about to write there: the name goes in the filter, and the block's space,
 * which only falls, stays a bound. So it holds when the write fails as well.
 * The caller holds the directory lock. */
static void dir_hint_added(struct ext2_mount *em, struct ext2_node *d, uint32_t at,
                           const char *name)
{
    struct ext2_dir_hint *h = dir_hint_of(em, d, at);

    if (h) {
        dir_hint_name(h, name);
    }
}

/** Keep the summary of the block at `at` true of the removal the caller is
 * about to write there, which leaves an entry with `room` bytes for a new
 * record: the space rises to that, and the filter keeps the name until the
 * next scan it sends to the block. The caller holds the directory lock. */
void ext2_dir_hint_removed(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint32_t room)
{
    struct ext2_dir_hint *h = dir_hint_of(em, d, at);

    if (h) {
        h->mark = (h->mark & ~(uint32_t)HINT_WORTH) | HINT_LOOSE;
        if (room > h->room) {
            h->room = (uint16_t)room;
        }
    }
}

/* The records that a search goes past, in the block that its window has. */
struct dir_skip {
    const char *name; /* not one with this name, of */
    uint32_t len;     /* so many bytes, 0 for none, */
    uint32_t need;    /* nor one with so much room, 0 for none */
    uint32_t prev;    /* the byte of the last record gone past, */
    uint32_t most;    /* and the most room in any of them */
};

/**
 * Go past records in the block of the window `w`, from byte `at` of the
 * directory on, and return the byte of the first that the search `s` has to
 * look at: one that may have its name or has the room it needs, one of no
 * inode, or one that `ext2_dir_scan_in` would refuse and then reports; or the
 * block's end. A search reads half a block's records on the way to a name, so
 * they are judged here in one loop, without a copy of each, as in Linux's
 * `ext4_search_dir` (fs/ext4/namei.c:1501).
 */
static uint32_t dir_skip(const struct ext2_mount *em, const struct ext2_window *w, uint32_t at,
                         struct dir_skip *s)
{
    uint32_t in = at & (em->block_size - 1), start = at - in, ino, len, room, i;
    const uint8_t *p;

    while (in + 8 <= em->block_size) {
        p = w->data + in;
        ino = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
        len = (uint32_t)p[4] | (uint32_t)p[5] << 8;
        if (ino == 0 || ino > em->inodes || len % 4 || in + len > em->block_size ||
            p[6] + 8u > len) {
            break;
        }
        room = len - ((p[6] + 11u) & ~3u);
        if (s->need && room >= s->need) {
            break;
        }
        if (p[6] == s->len) {
            for (i = s->len; i > 0 && p[7 + i] == (uint8_t)s->name[i - 1]; i--) {
            }
            if (i == 0) {
                break;
            }
        }
        s->most = room > s->most ? room : s->most;
        s->prev = start + in;
        in += len;
    }
    return start + in;
}

/** Search the block at `start` under the directory's lock. Return 1 with
 * the matching entry and its predecessor in `m`, 0 when absent, or -EIO.
 * Only a scan that reaches the end of the block can fill a summary, which
 * one that is not exact is replaced by; a scan that ends before leaves it. */
static int dir_find_block(struct ext2_mount *em, const struct ext2_node *d, struct ext2_window *w,
                          struct ext2_dir_hint *hint, uint32_t start, struct ext2_match *m)
{
    struct ext2_scan *sc = &m->entry;
    struct ext2_room *room = m->room;
    struct ext2_dir_hint fresh;
    uint32_t cursor = start, mark;
    int fill = hint && dir_hint_worth(hint, m->epoch) != HINT_EXACT;
    struct dir_skip skip;

    skip.name = m->name;
    skip.len = m->name ? (uint32_t)k_strlen(m->name) : 0;
    skip.prev = start;
    skip.most = 0;

    if (fill) {
        k_memset(&fresh, 0, sizeof(fresh));
    }
    do {
        uint32_t here = cursor;
        int got = ext2_dir_scan_in(em, d, w, &cursor, sc, 0);

        if (got <= 0) {
            if (hint && dir_hint_take(hint, &mark)) {
                hint->mark = HINT_NONE;
            }
            return got;
        }
        if (m->name && sc->ino != 0 && ext2_names_equal(sc->name, m->name)) {
            m->at = here;
            m->prev = skip.prev;
            return 1;
        }
        skip.most = ext2_dirent_room(sc) > skip.most ? ext2_dirent_room(sc) : skip.most;
        if (room && !room->found && ext2_dirent_room(sc) >= room->need) {
            room->found = 1;
            room->at = here;
            room->entry = *sc;
            if (!m->name) {
                return 0;
            }
        }
        if (fill) {
            dir_hint_entry(&fresh, sc);
        }
        skip.prev = here;
        if (!fill && w->data && cursor - start < em->block_size) {
            skip.need = room && !room->found ? room->need : 0;
            cursor = dir_skip(em, w, cursor, &skip);
        }
    } while (cursor - start < em->block_size);
    if (fill) {
        dir_hint_fill(em, hint, &fresh, m->epoch);
    } else if (hint && sleep_lock_held(&d->lock)) {
        hint->room = (uint16_t)skip.most;
    }
    return 0;
}

/** Whether the search `m` has to read a block with the summary `hint`, or
 * with none for NULL: the name may be there, or it is the first whose space
 * may hold the new entry. */
static int dir_block_wanted(const struct ext2_dir_hint *hint, const struct ext2_match *m)
{
    int none = dir_hint_worth(hint, m->epoch) == HINT_NONE;

    if (m->name && (none || dir_maybe_name(hint, m->hash))) {
        return 1;
    }
    return m->room && !m->room->found && (none || hint->room >= m->room->need);
}

/**
 * Search the indexed directory `d` for the name in `m`, as `dir_search` does,
 * in the blocks its index gives: the first that may have the name's hash, and
 * those after it whose names go on with that hash. The room `m->room` asks for
 * is looked for in the first alone, since a search finds the name from there
 * on. `.` and `..` are in the root. Return what `dir_find_block` does, or
 * EXT4_HTREE_DAMAGED, with `m` as it came, for an index that cannot be used.
 */
static int dir_search_index(struct ext2_mount *em, struct ext2_node *d, struct ext2_match *m)
{
    struct ext4_htree_way way;
    struct ext2_window w;
    struct ext2_room *room = m->room;
    uint32_t from, len = (uint32_t)k_strlen(m->name);
    int rc;

    ext2_window_open(&w, WINDOW_SHARE | WINDOW_COPY);
    if (ext2_names_equal(m->name, ".") || ext2_names_equal(m->name, "..")) {
        rc = dir_find_block(em, d, &w, 0, 0, m);
        ext2_window_close(&w);
        return rc;
    }
    rc = ext4_htree_find(&way, em, d, &w, m->name, len);
    while (rc == 0) {
        rc = dir_find_block(em, d, &w, 0, way.leaf << em->block_shift, m);
        if (m->room && m->room->found) {
            m->room->found = EXT2_ROOM_HASHED;
        }
        m->room = 0;
        if (rc != 0) {
            break;
        }
        rc = ext4_htree_next(&way, &from);
        if (rc != 1 || (from & ~1u) != way.hash.major) {
            rc = rc == 1 ? 0 : rc;
            break;
        }
        rc = 0;
    }
    ext2_window_close(&w);
    m->room = room;
    if (rc == EXT4_HTREE_DAMAGED && room) {
        room->found = 0;
    }
    return rc;
}

/**
 * Search `d` for the name in `m`, and for the first entry with room for the
 * new one `m->room` asks for, starting at block offset `start` and wrapping
 * to it. Return what `dir_find_block` does. Skip only blocks whose complete
 * scan rules both out, and none during a check. A search for room alone ends
 * with it. A name is looked for through the directory's index when it has one
 * that can be used (`dir_search_index`). The caller holds the directory lock,
 * and shares it at most when it asks for no room.
 */
static int dir_search(struct ext2_mount *em, struct ext2_node *d, uint32_t start,
                      struct ext2_match *m)
{
    struct ext2_window w;
    uint32_t epoch = em->dir_check_epoch, count, limit = (uint32_t)d->size, cursor = start;
    int opened = 0, rc = 0;

    m->epoch = epoch;
    if (m->name && ext4_dir_indexed(em, d)) {
        rc = dir_search_index(em, d, m);
        if (rc != EXT4_HTREE_DAMAGED) {
            return rc;
        }
        rc = 0;
    }
    count = epoch & 1u ? 0 : dir_hints(em, d);
    m->hash = count && m->name ? ext2_name_sum(m->name) : 0;
    do {
        for (; cursor < limit; cursor += em->block_size) {
            uint32_t index = cursor >> em->block_shift;
            struct ext2_dir_hint *hint = index < count ? &d->dir_hints[index] : 0;

            if (!dir_block_wanted(hint, m)) {
                if (!m->name && m->room->found) {
                    break;
                }
                continue;
            }
            if (!opened) {
                ext2_window_open(&w, WINDOW_SHARE | WINDOW_COPY);
                opened = 1;
            }
            rc = dir_find_block(em, d, &w, hint, cursor, m);
            if (rc != 0) {
                break;
            }
        }
        cursor = 0;
        limit = start;
        start = 0;
    } while (limit && rc == 0);
    if (opened) {
        ext2_window_close(&w);
    }
    return rc;
}

/**
 * Find `name` in directory `d`, whose lock the caller holds, for a lookup:
 * 1 with the inode it names in `*ino` and the entry's byte in `*at`, 0 when
 * it is absent, or -EIO.
 *
 * The lookup starts at the block where the last lookup in
 * the same directory found its name (`lookup_from`) and wraps around to it,
 * as Linux's ext2 does (fs/ext2/dir.c:356-395): `ls` and `find` look up the
 * names of a directory in the order it lists them, so each is found near
 * the one before, and a directory of n names is listed in time proportional
 * to n and not to n squared. A block starts an entry whatever was written
 * since, since no entry crosses one. Lookups that share the lock may each
 * store the place, so it is read once.
 */
static int dir_lookup(struct ext2_mount *em, struct ext2_node *d, const char *name, uint32_t *ino,
                      uint32_t *at)
{
    uint32_t start = 0, from = *(volatile uint32_t *)&d->lookup_from;
    struct ext2_match m;
    int rc;

    if (((uint64_t)from << em->block_shift) < d->size) {
        start = from << em->block_shift;
    }
    m.name = name;
    m.room = 0;
    rc = dir_search(em, d, start, &m);
    if (rc > 0) {
        *at = m.at;
        *ino = m.entry.ino;
        d->lookup_from = m.at >> em->block_shift;
    }
    return rc;
}

/** Whether the entry at byte `at` of directory `d` still names inode `ino`
 * as `name`, read under `d`'s lock: 1, 0, or -EIO. A changed `version`
 * returns 0 before parsing an offset that a removed record may cover. */
static int dir_names_at(struct ext2_mount *em, struct ext2_node *d, uint32_t at, const char *name,
                        uint32_t ino, uint64_t version)
{
    struct ext2_scan sc;
    uint32_t cursor = at;
    int got;

    ext2_node_lock_shared(d);
    got = d->dir_version == version ? ext2_dir_scan(em, d, &cursor, &sc) : 0;
    ext2_node_unlock_shared(d);
    return got <= 0 ? got : sc.ino == ino && ext2_names_equal(sc.name, name);
}

/**
 * The lookup of `name` in the removed directory `d`, whose lock the caller
 * holds: 0 for `..`, with the directory it was in held in `*node`, removed
 * since or not (`d->up`), as Linux's walk takes it from the dentry and reads no
 * entry (fs/namei.c:2064); or -ENOENT for any other name, since nothing is left
 * there.
 */
static int removed_lookup(const struct ext2_node *d, const char *name, void **node)
{
    if (!d->up || !ext2_names_equal(name, "..")) {
        return -ENOENT;
    }
    ext2_node_ref(d->up, 1);
    *node = d->up;
    return 0;
}

/**
 * The `lookup` of `vfs_ops`: `name` in directory `dir`, the mount's root when
 * it is NULL. 0 with the node held, not locked; -ENOTDIR, -ENOENT, -ENOMEM,
 * or -EIO.
 *
 * The entry is found under the directory's lock, which lookups and listings
 * share and the caller may hold already. The first try has the node with the
 * lock let go, so that the read of a cold inode holds up no change of the
 * directory and a second lookup of the name waits on the load itself
 * (`ext2_node_for`); the entry is then read again under the lock, and any
 * change of the directory meanwhile, since it may have removed or moved the
 * name and freed its inode or given it to another file, sends the lookup to a
 * second try. That one holds the lock from the search until it has the node, as
 * Linux's lookup holds the directory's `i_rwsem` across `ext2_lookup` and
 * `ext2_iget` (fs/namei.c:1761, fs/ext2/namei.c:71), so changes of other names
 * in a busy directory cannot send it round for ever. A freed inode the first
 * try finds sends it to the second too; one found with the lock held is damage,
 * reported as Linux's `ext2_lookup` reports `deleted inode referenced`
 * (`ext2_stale`). The node table's locks, which `ext2_node_for` takes, come
 * after a node's lock, and the load takes no node lock. A fenced directory
 * (`d->fenced`) is -EIO, found under its lock, as Linux's bad inode answers a
 * lookup. A removed directory has no entry left but `.` and `..`
 * (`removed_lookup`).
 */
int ext2_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct ext2_node *n;
    uint32_t ino = 0, at = 0;
    uint64_t version;
    int rc, kept, held;

    if ((d->mode & S_IFMT_) != S_IFDIR_) {
        return -ENOTDIR;
    }
    if (name[0] == '.' && name[1] == '\0') {
        ext2_node_ref(d, 1);
        *node = d;
        return 0;
    }
    for (held = 0;; held = 1) {
        ext2_node_lock_shared(d);
        if (d->unlinked && !d->fenced) {
            rc = removed_lookup(d, name, node);
            ext2_node_unlock_shared(d);
            return rc;
        }
        rc = d->fenced ? -EIO : dir_lookup(em, d, name, &ino, &at);
        version = d->dir_version;
        if (rc > 0 && ino == d->ino) {
            ext2_node_ref(d, 1);
            ext2_node_unlock_shared(d);
            *node = d;
            return 0;
        }
        if (rc <= 0 || !held) {
            ext2_node_unlock_shared(d);
        }
        if (rc <= 0) {
            return rc < 0 ? rc : -ENOENT;
        }
        kept = held || sleep_lock_held(&d->lock);
        n = ext2_node_for(em, ino, &rc);
        if (held) {
            ext2_node_unlock_shared(d);
        }
        if (!n && rc == -ESTALE && !kept) {
            continue;
        }
        if (!n) {
            return rc == -ESTALE ? ext2_stale(em, ino) : rc;
        }
        rc = kept ? 1 : dir_names_at(em, d, at, name, ino, version);
        if (rc == 1) {
            n->parent_hint = d->ino;
            *node = n;
            return 0;
        }
        ext2_put(mnt, n);
        if (rc < 0) {
            return rc;
        }
    }
}

/**
 * The getdents64 type of the file-type byte a directory entry stores under
 * the filetype feature: regular file, directory, character and block
 * device, FIFO, socket and symbolic link are 1 through 7 on disk, and 0 or a
 * value past EXT2_FT_MAX is VFS_DT_UNKNOWN.
 */
static int ext2_dtype(uint32_t ft)
{
    static const unsigned char dt[EXT2_FT_MAX + 1] = {0, 8, 4, 2, 6, 1, 12, 10};

    return ft <= EXT2_FT_MAX ? dt[ft] : VFS_DT_UNKNOWN;
}

/**
 * The entry after byte `*cursor` of directory `d` that names an inode, for
 * `ext2_readdir`, whose caller holds `d`'s lock: 1 with `ent` filled and the
 * cursor past it, 0 at the end, -ENOENT for a removed directory, or -EIO,
 * with `*unread` set for a failed read of a block (`ext2_dir_scan_in`). Without
 * the filetype feature an entry's inode is loaded for its type, which sleeps,
 * so window `w` may copy the block and not share it, and an inode that is
 * freed is reported (`ext2_stale`).
 */
static int dir_next(struct ext2_mount *em, struct ext2_node *d, struct ext2_window *w,
                    uint32_t *cursor, struct vfs_dirent *ent, int *unread)
{
    if (d->unlinked) {
        return -ENOENT;
    }
    for (;;) {
        struct ext2_scan sc;
        int got = ext2_dir_scan_in(em, d, w, cursor, &sc, 0);

        if (got <= 0) {
            *unread = sc.unread;
            return got;
        }
        if (sc.ino == 0) {
            continue;
        }
        /* name_len bytes and the NUL, as Linux's dir_emit, fs/ext2/dir.c:311 */
        k_memcpy(ent->name, sc.name, sc.name_len + 1);
        ent->ino = sc.ino;
        if (em->incompat & EXT2_INCOMPAT_FILETYPE) {
            ent->is_dir = sc.type == EXT2_FT_DIR;
            ent->type = ext2_dtype(sc.type);
        } else {
            struct ext2_node probe;
            int rc = ext2_inode_load(em, sc.ino, &probe);

            if (rc != 0) {
                return rc == -ESTALE ? ext2_stale(em, sc.ino) : rc;
            }
            ent->is_dir = (probe.mode & S_IFMT_) == S_IFDIR_;
            ent->type = (int)VFS_DT_OF(probe.mode);
        }
        return 1;
    }
}

/**
 * Move `*cursor` to the first current record boundary at or after it, from
 * the start of its block, under `d`'s lock. Returns 0 or -EIO, with
 * `*unread` set for a failed read of a block. A removal can merge the saved
 * offset into a name written later in that space; only the block's current
 * boundaries may be parsed as headers.
 */
int ext2_dir_realign(struct ext2_mount *em, struct ext2_node *d, uint32_t *cursor, int *unread)
{
    uint32_t at = *cursor & ~(em->block_size - 1u);
    struct ext2_scan sc;
    int got;

    if (*cursor >= d->size) {
        return 0;
    }
    while (at < *cursor) {
        got = ext2_dir_scan(em, d, &at, &sc);
        if (got < 0) {
            *unread = sc.unread;
            return got;
        }
        if (got == 0) {
            break;
        }
    }
    *cursor = at;
    return 0;
}

/**
 * Begin to list directory `h` at `*cursor`, under a share of its lock, which
 * `list_end` gives back whatever this returns: 0; -ENOENT for a directory
 * removed while held; -EIO, for a fenced one (`fenced`), or with `*unread` set
 * for a block that cannot be read; or -ENOMEM. The cursor is a byte offset, or
 * in a listing in the order of the hashes a position of that (`h->list`,
 * `ext4_list_begin`). A change of the directory since the handle's last entry,
 * or a seek, realigns a byte offset from its block's start
 * (`ext2_dir_realign`).
 */
static int list_begin(struct ext2_mount *em, struct ext2_dir_handle *h, uint32_t *cursor,
                      int *unread)
{
    struct ext2_node *d = h->file.node;
    int rc;

    *unread = 0;
    ext2_node_lock_shared(d);
    if (d->fenced || d->unlinked) {
        return d->fenced ? -EIO : -ENOENT;
    }
    rc = ext4_list_begin(em, h, *cursor);
    if (rc != 0 || h->list) {
        return rc;
    }
    if (h->dir_version != d->dir_version || h->cursor != *cursor) {
        return ext2_dir_realign(em, d, cursor, unread);
    }
    return 0;
}

/** The next entry of the listing of `h` at `*cursor`, as `dir_next` gives it,
 * in the order of the hashes when `h->list` says so. One of those counts as
 * given when `ext4_list_take` has its name. */
static int list_next(struct ext2_mount *em, struct ext2_dir_handle *h, struct ext2_window *w,
                     uint32_t *cursor, struct vfs_dirent *ent, int *unread)
{
    uint32_t at, next;
    int rc;

    if (!h->list) {
        return dir_next(em, h->file.node, w, cursor, ent, unread);
    }
    w->unread = 0;
    rc = ext4_list_next(em, h, w, &at, &next);
    if (rc != 1) {
        *unread = w->unread;
        return rc;
    }
    rc = dir_next(em, h->file.node, w, &at, ent, unread);
    if (rc == 1) {
        *cursor = next;
    }
    return rc;
}

/** End what `list_begin` began with the listing at `cursor` and its result
 * `rc`. A block that could not be read, as `unread` says, is logged and
 * reported to the mount's policy (`ext2_mark_error`), as Linux's `ext2_readdir`
 * reports a bad page (fs/ext2/dir.c:282); a lookup's failed read is not, as
 * Linux's is not. */
static void list_end(struct ext2_mount *em, struct ext2_dir_handle *h, uint32_t cursor, int rc,
                     int unread)
{
    struct ext2_node *d = h->file.node;

    if (rc == -EIO && unread) {
        klog(KLOG_WARN, "ext2", "directory %d: a block cannot be read", (int)d->ino);
        ext2_mark_error(em);
    }
    if (rc >= 0) {
        h->dir_version = d->dir_version;
        h->cursor = cursor;
    }
    ext2_node_unlock_shared(d);
}

/**
 * The `readdir` of `vfs_ops`: the next entry with an inode of directory
 * `handle` at `*cursor` (`list_begin`), `.` and `..` included. Its type comes
 * from the entry's file-type byte when the volume has the filetype feature,
 * and from the inode's mode otherwise, which costs a read of the inode. 1
 * with `ent` filled, 0 at the end, -ENOTDIR, or the errors of `list_begin`.
 */
int ext2_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor, struct vfs_dirent *ent)
{
    struct ext2_dir_handle *h = handle;
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = ((struct ext2_handle *)handle)->node;
    struct ext2_window w;
    int rc, unread;

    if ((d->mode & S_IFMT_) != S_IFDIR_) {
        return -ENOTDIR;
    }
    ext2_window_open(&w, 0);
    rc = list_begin(em, h, cursor, &unread);
    if (rc == 0) {
        rc = list_next(em, h, &w, cursor, ent, &unread);
        if (rc == 1 && h->list) {
            ext4_list_take(h->list, ent->name);
        }
    }
    list_end(em, h, *cursor, rc, unread);
    return rc;
}

/** The `iterate` of `vfs_ops`: the entries `ext2_readdir` would give one by
 * one, under one share of the directory's lock, as Linux's `iterate_dir` holds
 * the `i_rwsem` shared for a whole call (fs/readdir.c:101), and with one copy
 * of each block. 0, or `ext2_readdir`'s errors. */
int ext2_iterate(struct vfs_mount *mnt, void *handle, uint32_t *cursor, vfs_dirent_put put,
                 void *arg)
{
    struct ext2_dir_handle *h = handle;
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = ((struct ext2_handle *)handle)->node;
    struct ext2_window w;
    struct vfs_dirent ent;
    int rc, unread;

    if ((d->mode & S_IFMT_) != S_IFDIR_) {
        return -ENOTDIR;
    }
    ext2_window_open(&w, WINDOW_COPY);
    rc = list_begin(em, h, cursor, &unread);
    while (rc == 0) {
        uint32_t next = *cursor;

        rc = list_next(em, h, &w, &next, &ent, &unread);
        if (rc <= 0) {
            break;
        }
        rc = 0;
        if (put(arg, &ent, next)) {
            break;
        }
        if (h->list) {
            ext4_list_take(h->list, ent.name);
        }
        *cursor = next;
    }
    list_end(em, h, *cursor, rc, unread);
    ext2_window_close(&w);
    return rc;
}

/* ---- directories, written ---- */

/** The file-type byte of an entry for an inode of mode `mode`, 1 to 7, or 0
 * for a kind the format has no type for. */
uint32_t ext2_ftype_of(uint32_t mode)
{
    switch (mode & S_IFMT_) {
    case S_IFREG_:
        return 1;
    case S_IFDIR_:
        return 2;
    case S_IFCHR_:
        return 3;
    case S_IFBLK_:
        return 4;
    case S_IFIFO_:
        return 5;
    case S_IFSOCK_:
        return 6;
    case S_IFLNK_:
        return 7;
    default:
        return 0;
    }
}

/** Find `name` in `d`: 1 with the entry in `sc`, its position in `*at` and
 * its predecessor's in the same block in `*prev_at`, or the position itself
 * when it is first in its block; 0 when absent, or -EIO. */
int ext2_dir_find(struct ext2_mount *em, struct ext2_node *d, const char *name, uint32_t *at,
                  uint32_t *prev_at, struct ext2_scan *sc)
{
    *at = 0;
    return ext2_dir_find_from(em, d, name, at, prev_at, sc);
}

/** `ext2_dir_find` for a caller that has found or written `name` at byte `*at`
 * under the lock it holds still. The block of that byte is read first, and no
 * other when the name is there, since another may be unreadable by then, the
 * root of an index among them, which has no names of its own. A name that a
 * split of the block has moved since is found through the index, and one of a
 * directory without an index from that block on, around to it. */
int ext2_dir_find_from(struct ext2_mount *em, struct ext2_node *d, const char *name, uint32_t *at,
                       uint32_t *prev_at, struct ext2_scan *sc)
{
    uint32_t start = *at < d->size ? *at & ~(em->block_size - 1u) : 0;
    struct ext2_window w;
    struct ext2_match m;
    int got = 0;

    m.name = name;
    m.room = 0;
    if (start != 0 && ext4_dir_indexed(em, d)) {
        ext2_window_open(&w, WINDOW_SHARE | WINDOW_COPY);
        got = dir_find_block(em, d, &w, 0, start, &m);
        ext2_window_close(&w);
    }
    if (got <= 0) {
        got = dir_search(em, d, start, &m);
    }
    if (got > 0) {
        *at = m.at;
        *prev_at = m.prev;
        *sc = m.entry;
    }
    return got;
}

/**
 * Look in `d` for `name`, or for no name when it is NULL, and in the same
 * reads for the place where `ext2_dir_add` puts an entry of `name_len` bytes,
 * into `room`, as Linux's `ext2_add_link` finds a double and the room in one
 * loop (fs/ext2/dir.c:501-545): the first empty record with room, whole, or the
 * first entry with room behind its name. The search starts at the block the
 * last entry went into and wraps around to it, so a directory that grows at its
 * end is not read whole for each name added to it; a block before that one
 * still takes a name before the directory grows. In an indexed directory the
 * place is in the one block where its index looks for the name first
 * (EXT2_ROOM_HASHED), or there is none. 1 when the name is there; 0
 * when not, with `room` true until an entry of `d` changes; or
 * -errno. The caller holds the directory's lock, and keeps it to the entry.
 */
int ext2_dir_find_room(struct ext2_mount *em, struct ext2_node *d, const char *name,
                       uint32_t name_len, struct ext2_room *room)
{
    struct ext2_match m;

    m.name = name;
    m.room = room;
    room->need = ext2_dirent_len(name_len);
    room->found = 0;
    return dir_search(em, d, d->add_from < d->size ? d->add_from : 0, &m);
}

/** The byte offset on the volume of byte `at` of directory `d`, through its
 * map, into `*off`; 0, -EIO for a hole inside the size, which is damage
 * (`ext2_dir_damaged`), as Linux's `ext2_find_entry` reports a size past the
 * blocks (fs/ext2/dir.c:384), or the errors of `ext2_block_at`. */
int ext2_dir_block_at(struct ext2_mount *em, const struct ext2_node *d, uint32_t at, uint64_t *off)
{
    ext2_blk_t b;
    int rc = ext2_block_at(em, d, at / em->block_size, &b);

    if (rc != 0) {
        return rc;
    }
    if (b == 0) {
        return ext2_dir_damaged(em, d->ino, "a hole inside its size");
    }
    *off = (uint64_t)b * em->block_size + at % em->block_size;
    return 0;
}

/** Encode the entry naming `ino`, its header, name and padding, at `raw`,
 * with the record length `rec_len` and the type byte `type` as the volume
 * keeps it; returns the entry's own length. */
static uint32_t dirent_encode(uint8_t *raw, uint32_t ino, uint32_t rec_len, const char *name,
                              uint32_t name_len, uint32_t type)
{
    uint32_t len = ext2_dirent_len(name_len);

    k_memset(raw, 0, len);
    LE32_PUT(raw, ino);
    LE16_PUT(raw + 4, rec_len);
    raw[6] = (uint8_t)name_len;
    raw[7] = (uint8_t)type;
    k_memcpy(raw + 8, name, name_len);
    return len;
}

/** Hold block `index` of directory `d` for `use`, as `ext2_meta_get_node` does,
 * into `m`. One that cannot be read, or whose checksum is wrong, is reported to
 * the mount's policy. 0, or -errno with nothing held. */
int ext2_dir_hold(struct ext2_mount *em, const struct ext2_node *d, uint32_t index, int use,
                  struct ext2_meta *m)
{
    uint64_t off;
    int rc = ext2_dir_block_at(em, d, index << em->block_shift, &off);

    if (rc != 0) {
        return rc;
    }
    rc = ext2_meta_get_node(em, META_DIR, d, off >> em->block_shift, use, m);
    if (rc == -EIO) {
        rc = ext2_dir_damaged(em, d->ino, "a block of it cannot be used");
    }
    return rc;
}

/** Write the `len` bytes at `raw` to byte `off` of the volume, inside one block
 * of directory `d`: on a volume with a journal in the caller's handle, with the
 * block's checksum, and without one with WRITE_THROUGH. 0, or -errno. */
int ext2_dir_write(struct ext2_mount *em, const struct ext2_node *d, uint64_t off, const void *raw,
                   uint32_t len)
{
    struct ext2_meta m;
    int rc;

    if (!em->journal) {
        return ext2_write_bytes(em, off, raw, len, WRITE_THROUGH | WRITE_KIND(READ_DATA));
    }
    rc = ext2_meta_get_node(em, META_DIR, d, off >> em->block_shift, META_CHANGE, &m);
    if (rc != 0) {
        return rc == -EIO ? ext2_dir_damaged(em, d->ino, "a block of it cannot be used") : rc;
    }
    k_memcpy(m.data + ((uint32_t)off & (em->block_size - 1)), raw, len);
    return ext2_meta_put(&m, 1);
}

/** Take a block for the missing block `index` of directory `d` in the caller's
 * handle on a volume with a journal, hold it into `m`, and raise `d->blocks`.
 * 0, or -errno with the block given back, though the inode has to be stored.
 * One that a pointer block names cannot be, and stops the journal; one of a
 * tree is refused after it is taken by a stopped journal alone. */
static int dir_take(struct ext2_mount *em, struct ext2_node *d, uint32_t index, struct ext2_meta *m)
{
    struct ext2_run run;
    uint32_t b = 0;
    int rc, fresh = 0, tree = ext4_has_tree(em, d);

    if (tree) {
        rc = ext2_map(em, d, index, 1, EXT2_MAP_TAKE, &run);
        fresh = (run.state & EXT2_RUN_NEW) != 0;
    } else {
        rc = ext2_map_alloc(em, d, index, &b, &fresh);
        run.phys = b;
    }
    if (rc == 0 && !fresh) {
        return ext2_dir_damaged(em, d->ino, "it has a block past its size");
    }
    if (rc != 0) {
        return rc;
    }
    rc = ext2_meta_get_node(em, META_DIR, d, run.phys, META_NEW, m);
    if (rc == 0) {
        return 0;
    }
    if (!tree && index < EXT2_NDIR) {
        ext2_node_slot_set(d, &d->block[index], 0, 0);
        ext2_node_blocks_sub(d, em->block_size / 512);
        ext2_block_unwind(em, b);
        return rc;
    }
    klog(KLOG_CRIT, "ext2", "directory %d: a new block cannot be filled", (int)d->ino);
    jbd2_abort(em->journal, rc);
    return rc;
}

/**
 * Put `image`, a whole block, behind the last block of directory `d`, whose
 * index of it goes to `*index`, and store the inode with the new size, all in
 * the caller's handle on a volume with a journal. The leave to change the
 * inode's block is asked first, so that once the block is taken and held
 * (`dir_take`) nothing fails but the journal. The caller holds the directory's
 * lock alone. 0; -EFBIG for a directory that would pass 4 GiB less a block;
 * -ENOSPC; or -errno, with the directory as it was or the journal stopped.
 */
int ext2_dir_append(struct ext2_mount *em, struct ext2_node *d, const uint8_t *image,
                    uint32_t *index)
{
    struct ext2_meta m;
    int rc;

    if (d->size + em->block_size > 0xFFFFFFFFu) {
        return -EFBIG;
    }
    rc = ext2_inode_store(em, d);
    if (rc != 0) {
        return rc;
    }
    *index = (uint32_t)(d->size >> em->block_shift);
    rc = dir_take(em, d, *index, &m);
    if (rc != 0) {
        (void)ext2_inode_store(em, d);
        return rc;
    }
    k_memcpy(m.data, image, em->block_size);
    rc = ext2_meta_put(&m, 1);
    if (rc == 0) {
        ext2_dir_forget(em, d, *index << em->block_shift);
        ext2_node_size_set(d, d->size + em->block_size);
        rc = ext2_inode_store(em, d);
    }
    return rc;
}

/** Make the first block of the new directory `n`, whose parent is inode
 * `parent`, with `.` and `..`, in the caller's handle on a volume with a
 * journal. 0, or the errors of `ext2_dir_append` and -ENOMEM. */
int ext2_dir_make(struct ext2_mount *em, struct ext2_node *n, uint32_t parent)
{
    uint32_t type = em->incompat & EXT2_INCOMPAT_FILETYPE ? EXT2_FT_DIR : 0, index;
    uint8_t *block = kzalloc(em->block_size);
    int rc;

    if (!block) {
        return -ENOMEM;
    }
    dirent_encode(block, n->ino, ext2_dirent_len(1), ".", 1, type);
    dirent_encode(block + ext2_dirent_len(1), parent, 0, "..", 2, type);
    ext2_dir_block_end(em, block, ext2_dirent_len(1));
    rc = ext2_dir_append(em, n, block, &index);
    kfree(block);
    return rc;
}

/** Write the entry `name` of directory `d`, naming `n`, with the record length
 * `rec_len`, at byte `off` of the volume (`ext2_dir_write`); its type byte is
 * that of `n`'s mode when the volume has the filetype feature and 0 otherwise.
 * 0, or -errno. */
static int dirent_write(struct ext2_mount *em, const struct ext2_node *d, uint64_t off,
                        const struct ext2_node *n, uint32_t rec_len, const char *name)
{
    uint8_t raw[8 + EXT2_NAME_MAX + 4]; /* the header, the name and its padding */
    uint32_t type = (em->incompat & EXT2_INCOMPAT_FILETYPE) ? ext2_ftype_of(n->mode) : 0;
    uint32_t len = dirent_encode(raw, n->ino, rec_len, name, (uint32_t)k_strlen(name), type);

    return ext2_dir_write(em, d, off, raw, len);
}

/**
 * Split the entry `old` of directory `d` at `off` for the new entry `entry`, of
 * `len` bytes with the rest of `old`'s record, which goes behind `old`'s name.
 * 0, or -errno.
 *
 * A sector is the unit the disk writes whole, so when the two headers and
 * the new name lie in one, one write does both; and so does one on a volume
 * with a journal, whose commit is whole. Otherwise the new entry
 * is written into the slack behind the old name first, where the old
 * record still covers it, and then the old header is shortened to end
 * where the new one begins; a stop between the two leaves the old entry
 * spanning its record and the new one unreachable, which is the volume as
 * it was.
 */
static int dirent_split(struct ext2_mount *em, const struct ext2_node *d, uint64_t off,
                        const struct ext2_scan *old, const uint8_t *entry, uint32_t len)
{
    uint8_t pair[2 * (8 + EXT2_NAME_MAX + 4)];
    uint32_t used = ext2_dirent_len(old->name_len);
    int rc;

    if (em->journal || (off >> 9) == ((off + used + len - 1) >> 9)) {
        dirent_encode(pair, old->ino, used, old->name, old->name_len, old->type);
        k_memcpy(pair + used, entry, len);
        return ext2_dir_write(em, d, off, pair, used + len);
    }
    rc = ext2_dir_write(em, d, off + used, entry, len);
    if (rc != 0) {
        return rc;
    }
    used = dirent_encode(pair, old->ino, used, old->name, old->name_len, old->type);
    return ext2_dir_write(em, d, off, pair, used);
}

/**
 * Write the new block at byte `off` of the volume, a directory's or a
 * symlink's target's, `head`, its first `len` bytes, and zeros behind it, and
 * on a mount that writes back keep it before what names it, as `how` says
 * (`ext2_dir_commit`): DIR_ORDER when the inode names it, whose table block
 * the operation changes next, and DIR_NOW when a pointer block does, since a
 * pointer block's rules (`bcache_dirty_pointer`) do not wait for a directory's
 * entries. That pointer may be on the device by now, over the empty entry
 * `map_zero` has written there, so the block changes in one step
 * (`ext2_write_headed`) and no stop leaves it zeros alone. The write takes no
 * `after` mark: a block freed and taken again cannot be overwritten on the
 * medium while an old pointer there still names it, since the allocator
 * sets no bit in a bitmap block that holds a free's cleared bits not yet
 * on the device, and writes that block first (`bit_turn`), behind the
 * free's cleared pointers and inodes, which are `first`, with the disk's
 * flush between when one of them was answered without it (bcache.h). 0, or
 * -errno.
 */
int ext2_shared_block_new(struct ext2_mount *em, uint64_t off, const void *head, uint32_t len,
                          int how)
{
    int rc = ext2_write_headed(em, off, head, len, WRITE_THROUGH | WRITE_KIND(READ_DATA));

    return rc != 0 ? rc : ext2_dir_commit(em, off, em->block_size, how);
}

/** Encode at `head` the first 8 bytes of a directory's block without a name,
 * one empty entry that spans it. */
void ext2_dir_blank(const struct ext2_mount *em, uint8_t head[8])
{
    LE32_PUT(head, 0);
    LE16_PUT(head + 4, em->block_size);
    head[6] = 0;
    head[7] = 0;
}

/**
 * Note that the directory block at byte `off` of the volume, which
 * `ext2_shared_block_new` has just made, holds no name, so that the removal of
 * one put in before its first write is known to take nothing from the device
 * (`ext2_dir_remove_new`). `.` and `..` are no names here: no unlink removes
 * them. A cache block of several blocks of the volume gets no note.
 */
void ext2_dir_block_note(struct ext2_mount *em, uint64_t off)
{
    if (em->block_size == em->cache_bytes) {
        bcache_entry_new(em->dev, off >> em->cache_shift);
    }
}

/**
 * Make the stored inode of directory `d`, whose entries are about to change,
 * true of them before they do: when it is marked indexed, clear
 * `EXT2_INDEX_FL`, and when it has changed past its last store (its mark,
 * `ext2_node_dirty`), keep the change; then store the inode with WRITE_THROUGH
 * and, on a mount that writes back, order the entries' change after it
 * (`ext2_inode_commit`). Every change of a directory's entries comes here
 * first, so a fenced directory (`d->fenced`), whose blocks cannot be trusted,
 * is -EIO here before any entry is written. 0, or -errno, with the entries
 * untouched.
 *
 * On a volume with a journal and `dir_index` the index of a directory is kept
 * as its entries change (ext4_htree.c). Without one of them this driver keeps
 * the linear entries only, which an index leaves readable as they are: the
 * index root lies in the slack of `..`, and each index block is one empty entry
 * spanning it. An index left set over changed entries would be stale, so the
 * flag goes, as Linux's ext2 drops it on every change (fs/ext2/dir.c:468, 555
 * and 609 in Linux 6.12.115), and e2fsck -D builds the index again. Storing the
 * inode first means that no stop leaves a changed directory marked indexed. On
 * a volume with checksums the index blocks have theirs in another place than
 * blocks of names, so there the directory is damaged and -EIO, as Linux's ext4
 * refuses its inode.
 *
 * A growth whose store failed (`dir_grow`) leaves the larger size, its new
 * pointer and `i_blocks` in memory with the mark, and the empty block it
 * covers would take the next name with no store of its own: a rename
 * retried after the failure would then put its new name in a block the
 * inode on the device does not reach and remove the old one, and a stop
 * before the next store of the inode would leave the file neither. So the
 * next change stores the marked inode and writes it first, as Linux writes
 * the directory's inode after each added entry (`ext2_handle_dirsync`,
 * fs/ext2/dir.c:440-447 and 557) before rename removes the old one
 * (namei.c:390). A store that succeeded and a write of it that failed set
 * the mark again, since the device lacks what the store put in the cache.
 *
 * A failed store, such as a failed read of the inode table before any write, or
 * a failed write of it, puts the flag back in memory and keeps the mark, so
 * that the next change stores the inode again before it touches an entry; a
 * flag left cleared in memory would let that change skip the store and write
 * over the index root in the slack of `..` while the disk still marks it
 * indexed. Linux's ext2 has no such store to fail: it clears i_flags in memory
 * as it changes the entries, and writeback copies the flags to the disk later
 * (fs/ext2/dir.c:468 and fs/ext2/inode.c:1567 in Linux 6.12.115). Should the
 * failed store have reached the disk, the entries are unchanged, and the next
 * store of the inode marks it indexed again, which is still true.
 */
int ext2_dir_settle(struct ext2_mount *em, struct ext2_node *d)
{
    int indexed = (d->flags & EXT2_INDEX_FL) != 0 && !(em->journal && ext4_dir_hashed(em));
    int rc;

    if (d->fenced) {
        return -EIO;
    }
    if (indexed && em->csum.on) {
        return ext2_dir_damaged(em, d->ino, "it has an index, and the volume no feature for one");
    }
    if (!indexed && !d->unstored) {
        return 0;
    }
    if (indexed) {
        EXT2_NODE_SET(d, flags, d->flags & ~EXT2_INDEX_FL);
    }
    rc = ext2_inode_store(em, d);
    if (rc == 0) {
        rc = ext2_inode_commit(em, d);
    }
    if (rc != 0) {
        EXT2_NODE_SET(d, flags, d->flags | (indexed ? EXT2_INDEX_FL : 0));
    }
    return rc;
}

/**
 * Keep before an entry of directory `d` that is about to name `n` what it
 * depends on: `d`'s inode (`ext2_dir_settle`) and, on a mount that writes back,
 * `n`'s, stored first when it has changed past its last store
 * (`ext2_inode_commit`), so that no stop leaves the name on a zeroed inode or
 * on one with a count below its names. Both writers of a name come here before
 * they change the entry, `ext2_dir_add` and `ext2_dir_replace`, whatever the
 * operation: a new inode may wait in the cache still when a later operation
 * gives it another name, as a directory made and then renamed does, whose
 * rename changes nothing in its inode. The caller holds both locks. 0, or
 * -errno with the entries untouched.
 */
int ext2_name_settle(struct ext2_mount *em, struct ext2_node *d, struct ext2_node *n)
{
    int rc = ext2_dir_settle(em, d);

    if (rc == 0 && n->unstored) {
        rc = ext2_inode_store(em, n);
    }
    return rc == 0 ? ext2_inode_commit(em, n) : rc;
}

/**
 * Add `name` naming node `n` to directory `d` in a new block at its end, on a
 * volume without a journal, for `ext2_dir_add`, which found no room:
 * the block allocated and written with one empty entry spanning it
 * (`ext2_shared_block_new`), chained with `i_blocks` and covered by the size in
 * one store of the inode, and the entry written last. On a mount that writes
 * back the entry waits in the cache for the inode (`ext2_dir_settle`), and what
 * the caller's next step orders after the entry waits for both, so that a name
 * that step depends on, such as a rename's new one before the old goes, is
 * reachable on the device when it is; `how` keeps the entry as
 * `ext2_dir_commit` says. A failure there leaves an empty block and no name, so
 * that a caller that frees the inode it would have named frees one with no
 * name, and leaves the directory marked (`ext2_node_dirty`), so that the next
 * change of its entries, which may put a name in that block, stores and writes
 * the inode first. On a mount that writes back the order on the empty block
 * ends with the call, so the directory keeps the block (`growth_block`) and its
 * next store of the inode, by whichever path, writes the block and flushes the
 * disk first. A failure before the size, of the block's write or of
 * `ext2_map_alloc`'s store of a new indirect block, leaves the pointer in
 * memory past the size, where no entry is looked for, with `i_blocks` raised
 * under the mark its change set (`ext2_node_blocks_add`), and the next growth
 * maps the same block and writes it again. Linux writes the inode after the
 * entry (`ext2_handle_dirsync`), which puts both on the device before the next
 * step too. 0, -EFBIG for a directory that would pass 4 GiB less a block,
 * -ENOSPC, decided before any block is taken for the block and the pointer
 * blocks its index can need, or -errno.
 */
static int dir_grow(struct ext2_mount *em, struct ext2_node *d, const char *name,
                    struct ext2_node *n, int how)
{
    uint32_t len = ext2_dirent_len((uint32_t)k_strlen(name));
    uint32_t index = (uint32_t)(d->size >> em->block_shift);
    uint32_t b;
    uint64_t off;
    uint8_t head[8];
    int rc, fresh;

    if (d->size + em->block_size > 0xFFFFFFFFu) {
        return -EFBIG;
    }
    if (!ext2_blocks_fit(em, 1 + (uint64_t)ext2_pointer_levels(em, index))) {
        return -ENOSPC;
    }
    rc = ext2_map_alloc(em, d, index, &b, &fresh);
    if (rc != 0) {
        return rc;
    }
    off = (uint64_t)b * em->block_size;
    ext2_dir_blank(em, head);
    rc = ext2_shared_block_new(em, off, head, 8, index < EXT2_NDIR ? DIR_ORDER : DIR_NOW);
    if (rc != 0) {
        return rc;
    }
    ext2_dir_block_note(em, off);
    ext2_node_size_set(d, d->size + em->block_size);
    ext2_stamp(d, T_MTIME | T_CTIME);
    rc = ext2_dir_settle(em, d);
    if (rc != 0) {
        if (!ext2_em_strict(em)) {
            d->growth_block = b;
        }
        return rc;
    }
    d->add_from = index << em->block_shift;
    (void)dir_hints(em, d);
    ext2_dir_forget(em, d, d->add_from);
    rc = ext2_removal_order(em, d, off);
    if (rc == 0) {
        rc = dirent_write(em, d, off, n, em->block_size, name);
    }
    return rc == 0 ? ext2_name_commit(em, d, n, off, len, how) : rc;
}

/** Give directory `d` a block of names with nothing in it, in the caller's
 * handle on a volume with a journal, and `room` its place. 0, or the errors of
 * `ext2_dir_append` and -ENOMEM. */
static int room_append(struct ext2_mount *em, struct ext2_node *d, struct ext2_room *room)
{
    uint8_t *block = kzalloc(em->block_size);
    uint32_t index;
    int rc;

    if (!block) {
        return -ENOMEM;
    }
    ext2_dir_block_end(em, block, 0);
    rc = ext2_dir_append(em, d, block, &index);
    kfree(block);
    if (rc == 0) {
        k_memset(&room->entry, 0, sizeof(room->entry));
        room->entry.rec_len = ext2_dir_end(em);
        room->at = index << em->block_shift;
        room->found = 1;
    }
    return rc;
}

/**
 * See that directory `d` has a place for the new name `name`, in the caller's
 * handle on a volume with a journal: `*room` as the caller found it, or NULL
 * when nobody looked, and then in `here`, to which `*room` points. An indexed
 * directory takes a name only where its index looks for it, so a full block
 * there is split, one step at a time (`ext4_htree_split`); a directory whose
 * one block is full gets an index; any other one more block. An index that
 * cannot be used is given up, or the name refused (`ext4_htree_drop`). At most
 * the index goes, another is made, and both it and the leaf are split. 0;
 * -EEXIST for a name that is there; -ENOSPC; or -errno.
 */
static int room_make(struct ext2_mount *em, struct ext2_node *d, const char *name,
                     const struct ext2_room **room, struct ext2_room *here)
{
    uint32_t len = (uint32_t)k_strlen(name);
    int step, indexed, rc;

    for (step = 0; step < 6; step++) {
        indexed = ext4_dir_indexed(em, d);
        if (!*room) {
            rc = ext2_dir_find_room(em, d, indexed ? name : NULL, len, here);
            if (rc != 0) {
                return rc < 0 ? rc : -EEXIST;
            }
            *room = here;
        }
        if (indexed ? (*room)->found == EXT2_ROOM_HASHED : (*room)->found) {
            return 0;
        }
        rc = indexed ? ext4_htree_split(em, d, name, len) : ext4_htree_make(em, d);
        if (rc == EXT4_HTREE_NONE) {
            *room = here;
            return room_append(em, d, here);
        }
        rc = rc == EXT4_HTREE_DAMAGED ? ext4_htree_drop(em, d) : rc;
        if (rc != 0) {
            return rc;
        }
        *room = NULL;
    }
    return ext2_dir_damaged(em, d->ino, "its index has no room for a name");
}

/** The byte of the volume of byte `at` of directory `d` into `*off`, for an
 * entry about to be written there, after the removals kept back from `d`
 * (`ext2_removal_order`). 0, or -errno. */
static int entry_place(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint64_t *off)
{
    int rc = ext2_dir_block_at(em, d, at, off);

    return rc == 0 ? ext2_removal_order(em, d, *off) : rc;
}

/**
 * Add `name` naming node `n`, whose mode is set, to directory `d`: in the
 * entry `room` that `ext2_dir_find_room` found for it, whole when it is empty
 * and else split; or, when it found none, in a new block (`dir_grow`), or on a
 * volume with a journal where `room_make` finds or makes it, in the caller's
 * handle, which has room for EXT2_DIR_ADD_ROOM blocks and `d`'s inode. With
 * `room` NULL the place is looked for here, for a rename, which may have
 * removed an entry of `d` since its search for the name. The entry itself is
 * the last write, and on a mount that writes back is kept as `how` says and
 * listed for `n`'s `fsync` (`ext2_name_commit`). 0,
 * -ENOENT for a removed directory, -ENAMETOOLONG, -EFBIG for a directory
 * that would pass 4 GiB less a block, -ENOSPC, decided before any block is
 * taken for the block and the pointer blocks its index can need, or -errno.
 */
int ext2_dir_add(struct ext2_mount *em, struct ext2_node *d, const char *name, struct ext2_node *n,
                 int how, const struct ext2_room *room)
{
    uint32_t name_len = (uint32_t)k_strlen(name);
    const struct ext2_scan *sc;
    struct ext2_room here;
    uint8_t entry[8 + EXT2_NAME_MAX + 4];
    uint32_t used;
    uint64_t off;
    int rc;

    if (d->unlinked) {
        return -ENOENT;
    }
    if (name_len == 0 || name_len > EXT2_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    rc = ext2_name_settle(em, d, n);
    if (rc != 0) {
        return rc;
    }
    ext2_dir_changed(d);
    if (em->journal) {
        rc = room_make(em, d, name, &room, &here);
    } else if (!room) {
        rc = ext2_dir_find_room(em, d, NULL, name_len, &here);
        room = &here;
    }
    if (rc != 0) {
        return rc;
    }
    if (!room->found) {
        return dir_grow(em, d, name, n, how);
    }
    sc = &room->entry;
    rc = entry_place(em, d, room->at, &off);
    if (rc != 0) {
        return rc;
    }
    d->add_from = room->at & ~(em->block_size - 1u);
    dir_hint_added(em, d, room->at, name);
    if (sc->ino == 0) {
        rc = dirent_write(em, d, off, n, sc->rec_len, name);
    } else {
        used = dirent_encode(entry, n->ino, ext2_dirent_room(sc), name, name_len,
                             (em->incompat & EXT2_INCOMPAT_FILETYPE) ? ext2_ftype_of(n->mode) : 0);
        rc = dirent_split(em, d, off, sc, entry, used);
    }
    return rc == 0 ? ext2_name_commit(em, d, n, off, sc->rec_len, how) : rc;
}

/**
 * Remove the entry `sc` at byte `at` of `d`, as `ext2_dir_remove_at` does, in
 * the cache alone, when it stands in a block the device has had no name in
 * (`ext2_write_unnamed`). The device then holds after each later write what it
 * would hold had the name never been made, so the removal waits for nothing and
 * nothing waits for it: neither the other names of the file, one of which the
 * device has or has not as before, nor the file's count, which may fall at
 * once. No change of another block waits for a name in that block
 * (`ext2_name_commit`, `ext2_path_commit`), so none reaches the device on the
 * strength of the one removed. `gone` is as for `ext2_dir_remove_at`. 0; 1 with
 * nothing removed, for `ext2_dir_remove_at`, after `ext2_links_commit` for a
 * file, always on a volume with a journal, whose commits need no order; or
 * -errno.
 */
int ext2_dir_remove_new(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint32_t prev_at,
                        const struct ext2_scan *sc, struct ext2_node *gone)
{
    int first = at % em->block_size == 0;
    uint8_t raw[4] = {0, 0, 0, 0};
    uint32_t cursor = prev_at, len = first ? 4 : 2, room = sc->rec_len;
    struct ext2_scan ps;
    uint64_t off;
    int rc;

    if (em->journal || ext2_dir_block_at(em, d, first ? at : prev_at, &off) != 0 ||
        !bcache_entry_noted(em->dev, off >> em->cache_shift)) {
        return 1;
    }
    if (!first) {
        if (ext2_dir_scan(em, d, &cursor, &ps) <= 0) {
            return 1;
        }
        LE16_PUT(raw, ps.rec_len + sc->rec_len);
        room += ext2_dirent_room(&ps);
        off += 4;
    }
    rc = ext2_dir_settle(em, d);
    if (rc != 0) {
        return rc;
    }
    ext2_dir_changed(d);
    rc = ext2_write_unnamed(em, off, raw, len, 0);
    if (rc != 0) {
        return rc;
    }
    ext2_dir_hint_removed(em, d, at, room);
    (void)ext2_name_unwritten(em, d, gone, off);
    return ext2_dir_commit(em, off, len, DIR_BACK);
}

/** Whether directory `d` has nothing but `.` and `..`, into `*empty`; 0, or
 * -EIO. */
int ext2_dir_is_empty(struct ext2_mount *em, const struct ext2_node *d, int *empty)
{
    uint32_t cursor = 0;
    struct ext2_scan sc;

    *empty = 1;
    for (;;) {
        int got = ext2_dir_scan(em, d, &cursor, &sc);

        if (got < 0) {
            return got;
        }
        if (got == 0) {
            return 0;
        }
        if (sc.ino != 0 && !ext2_names_equal(sc.name, ".") && !ext2_names_equal(sc.name, "..")) {
            *empty = 0;
            return 0;
        }
    }
}

/** Find the `..` entry of directory `d` into `*dots`. 0, -EIO for a directory
 * without one, which is damage (`ext2_dir_damaged`), or -errno. */
static int dotdot_find(struct ext2_mount *em, const struct ext2_node *d, struct ext2_dots *dots)
{
    uint32_t cursor = 0;
    struct ext2_scan sc;

    for (;;) {
        int got;

        dots->at = cursor;
        got = ext2_dir_scan(em, d, &cursor, &sc);
        if (got <= 0) {
            return got < 0 ? got : ext2_dir_damaged(em, d->ino, "it has no '..'");
        }
        if (sc.ino != 0 && ext2_names_equal(sc.name, "..")) {
            return ext2_dir_block_at(em, d, dots->at, &dots->off);
        }
    }
}

/** Make the `..` entry of directory `d` name `parent`, with WRITE_THROUGH. The
 * first call, with `dots->off` 0, looks for it into `*dots`, so that the call
 * that points it back asks nothing of the map of `d`, which may not be readable
 * by then: in the same handle that one fails for a stopped journal alone.
 * `dots->off` stays 0 when the first call fails before it writes. The caller
 * holds `d`'s lock from the first call to the last. 0, the errors of
 * `dotdot_find`, or -errno. */
int ext2_dir_set_dotdot(struct ext2_mount *em, struct ext2_node *d, uint32_t parent,
                        struct ext2_dots *dots)
{
    uint8_t raw[4];
    int first = dots->off == 0, rc = first ? dotdot_find(em, d, dots) : 0;

    if (rc == 0) {
        rc = ext2_dir_settle(em, d);
    }
    if (rc != 0) {
        dots->off = first ? 0 : dots->off;
        return rc;
    }
    ext2_dir_changed(d);
    ext2_dir_forget(em, d, dots->at);
    LE32_PUT(raw, parent);
    rc = ext2_dir_write(em, d, dots->off, raw, 4);
    return rc == 0 ? ext2_dir_commit(em, dots->off, 4, DIR_ORDER) : rc;
}
