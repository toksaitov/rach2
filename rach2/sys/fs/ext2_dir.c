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

/**
 * Move `w` to block `index` of directory `d`: shared in the cache when it is
 * there and the scan may, or else copied when it may, from the heap's page,
 * whose want leaves the scan to read each entry through the cache. 0, or
 * -EIO, with `w->unread` set when the read failed (`ext2_read_data`).
 */
static int window_move(struct ext2_mount *em, const struct ext2_node *d, struct ext2_window *w,
                       uint32_t index)
{
    ext2_blk_t b = 0;
    int rc;

    window_leave(w);
    if (w->how & WINDOW_SHARE) {
        rc = ext2_block_at(em, d, index, &b);
        if (rc != 0) {
            return rc;
        }
        w->shared = b ? ext2_block_share(em, READ_DATA, b, &w->data) : 0;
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
 * Point `*head` at the entry header at `at` in directory `d`: into window
 * `w` when it has the block and the header fits in it, or else into `raw`. A
 * header in the window also has its name there once its lengths have been
 * checked. 0, or -EIO, with `w->unread` set when the read failed
 * (`ext2_read_data`).
 */
static int dir_header(struct ext2_mount *em, const struct ext2_node *d, struct ext2_window *w,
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
    rc = dir_header(em, d, w, at, raw, &head);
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

/**
 * The entry of directory `d` at the position `*pos` of its listing, 0 for the
 * first, and the position moved past it: 1 with `sc` filled, 0 at the end, or
 * -EIO as `ext2_dir_scan_in` answers. A position stays good while names come
 * and go: a listing that goes on from one gives every name that was there all
 * the time once. Without an index it is a byte of the directory.
 */
int ext2_dir_next(struct ext2_mount *em, const struct ext2_node *d, uint64_t *pos,
                  struct ext2_scan *sc)
{
    uint32_t at = (uint32_t)*pos;
    int got;

    if (*pos >= d->size) {
        return 0;
    }
    got = ext2_dir_scan(em, d, &at, sc);
    *pos = at;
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
static uint32_t dirent_len(uint32_t name_len)
{
    return (8 + name_len + 3) & ~3u;
}

/** The space in an entry that can hold a new name. */
uint32_t ext2_dirent_room(const struct ext2_scan *sc)
{
    return sc->rec_len - (sc->ino == 0 ? 0 : dirent_len(sc->name_len));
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
static void dir_forget(struct ext2_mount *em, struct ext2_node *d, uint32_t at)
{
    uint32_t index = at >> em->block_shift;

    if (index < d->dir_hints_count) {
        d->dir_hints[index].mark = HINT_NONE;
    }
}

/** FNV-1a of the name as compared by `ext2_names_equal`, folded for the filter.
 * */
static uint32_t dir_hash(const char *name)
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
    uint32_t hash = dir_hash(name);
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
    uint32_t cursor = start, prev = start, most = 0, mark;
    int fill = hint && dir_hint_worth(hint, m->epoch) != HINT_EXACT;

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
            m->prev = prev;
            return 1;
        }
        most = ext2_dirent_room(sc) > most ? ext2_dirent_room(sc) : most;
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
        prev = here;
    } while (cursor - start < em->block_size);
    if (fill) {
        dir_hint_fill(em, hint, &fresh, m->epoch);
    } else if (hint && sleep_lock_held(&d->lock)) {
        hint->room = (uint16_t)most;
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
 * Search `d` for the name in `m`, and for the first entry with room for the
 * new one `m->room` asks for, starting at block offset `start` and wrapping
 * to it. Return what `dir_find_block` does. Skip only blocks whose complete
 * scan rules both out, and none during a check. A search for room alone ends
 * with it. The caller holds the directory lock, and shares it at most when it
 * asks for no room.
 */
static int dir_search(struct ext2_mount *em, struct ext2_node *d, uint32_t start,
                      struct ext2_match *m)
{
    struct ext2_window w;
    uint32_t epoch = em->dir_check_epoch;
    uint32_t count = epoch & 1u ? 0 : dir_hints(em, d);
    uint32_t limit = (uint32_t)d->size, cursor = start;
    int opened = 0, rc = 0;

    m->epoch = epoch;
    m->hash = count && m->name ? dir_hash(m->name) : 0;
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

    ext2_dir_share(d);
    got = d->dir_version == version ? ext2_dir_scan(em, d, &cursor, &sc) : 0;
    ext2_dir_unshare(d);
    return got <= 0 ? got : sc.ino == ino && ext2_names_equal(sc.name, name);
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
 * lookup.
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
        ext2_dir_share(d);
        rc = d->fenced ? -EIO : dir_lookup(em, d, name, &ino, &at);
        version = d->dir_version;
        if (rc > 0 && ino == d->ino) {
            ext2_node_ref(d, 1);
            ext2_dir_unshare(d);
            *node = d;
            return 0;
        }
        if (rc <= 0 || !held) {
            ext2_dir_unshare(d);
        }
        if (rc <= 0) {
            return rc < 0 ? rc : -ENOENT;
        }
        kept = held || sleep_lock_held(&d->lock);
        n = ext2_node_for(em, ino, &rc);
        if (held) {
            ext2_dir_unshare(d);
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
static int dir_realign(struct ext2_mount *em, struct ext2_node *d, uint32_t *cursor, int *unread)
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
 * Begin to list directory `h` at `*cursor`, a byte offset, under a share of its
 * lock, which `list_end` gives back whatever this returns: 0; -ENOENT for a
 * directory removed while held; or -EIO, for a fenced one (`fenced`), or with
 * `*unread` set for a block that cannot be read. A change of the directory
 * since the handle's last entry, or a seek, realigns the cursor from its
 * block's start (`dir_realign`).
 */
static int list_begin(struct ext2_mount *em, struct ext2_dir_handle *h, uint32_t *cursor,
                      int *unread)
{
    struct ext2_node *d = h->file.node;

    *unread = 0;
    ext2_dir_share(d);
    if (d->fenced || d->unlinked) {
        return d->fenced ? -EIO : -ENOENT;
    }
    if (h->dir_version != d->dir_version || h->cursor != *cursor) {
        return dir_realign(em, d, cursor, unread);
    }
    return 0;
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
    ext2_dir_unshare(d);
}

/**
 * The `readdir` of `vfs_ops`: the next entry with an inode of directory
 * `handle` at `*cursor`, a byte offset, `.` and `..` included. Its type comes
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
        rc = dir_next(em, d, &w, cursor, ent, &unread);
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

        rc = dir_next(em, d, &w, &next, &ent, &unread);
        if (rc <= 0) {
            break;
        }
        rc = 0;
        if (put(arg, &ent, next)) {
            break;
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
    struct ext2_match m;
    int got;

    m.name = name;
    m.room = 0;
    got = dir_search(em, d, 0, &m);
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
 * still takes a name before the directory grows. 1 when the name is there; 0
 * when not, with `room` true until an entry of `d` changes; or
 * -errno. The caller holds the directory's lock, and keeps it to the entry.
 */
int ext2_dir_find_room(struct ext2_mount *em, struct ext2_node *d, const char *name,
                       uint32_t name_len, struct ext2_room *room)
{
    struct ext2_match m;

    m.name = name;
    m.room = room;
    room->need = dirent_len(name_len);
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
    uint32_t len = dirent_len(name_len);

    k_memset(raw, 0, len);
    LE32_PUT(raw, ino);
    LE16_PUT(raw + 4, rec_len);
    raw[6] = (uint8_t)name_len;
    raw[7] = (uint8_t)type;
    k_memcpy(raw + 8, name, name_len);
    return len;
}

/** Write the entry naming `ino`, with the record length `rec_len`, at byte
 * `off` of the volume with WRITE_THROUGH; its type byte is `ftype` when the
 * volume has the filetype feature and 0 otherwise. 0, or -errno. */
static int dirent_write(struct ext2_mount *em, uint64_t off, uint32_t ino, uint32_t rec_len,
                        const char *name, uint32_t name_len, uint32_t ftype)
{
    uint8_t raw[8 + EXT2_NAME_MAX + 4]; /* the header, the name and its padding */
    uint32_t type = (em->incompat & EXT2_INCOMPAT_FILETYPE) ? ftype : 0;
    uint32_t len = dirent_encode(raw, ino, rec_len, name, name_len, type);

    return ext2_write_bytes(em, off, raw, len, WRITE_THROUGH | WRITE_KIND(READ_DATA));
}

/**
 * Split the entry `old` at `off` for the new entry `entry`, of `len` bytes
 * with the rest of `old`'s record, which goes behind `old`'s name. 0, or
 * -errno.
 *
 * A sector is the unit the disk writes whole, so when the two headers and
 * the new name lie in one, one write does both. Otherwise the new entry
 * is written into the slack behind the old name first, where the old
 * record still covers it, and then the old header is shortened to end
 * where the new one begins; a stop between the two leaves the old entry
 * spanning its record and the new one unreachable, which is the volume as
 * it was.
 */
static int dirent_split(struct ext2_mount *em, uint64_t off, const struct ext2_scan *old,
                        const uint8_t *entry, uint32_t len)
{
    uint8_t pair[2 * (8 + EXT2_NAME_MAX + 4)];
    uint32_t used = dirent_len(old->name_len);
    int rc;

    if ((off >> 9) == ((off + used + len - 1) >> 9)) {
        dirent_encode(pair, old->ino, used, old->name, old->name_len, old->type);
        k_memcpy(pair + used, entry, len);
        return ext2_write_bytes(em, off, pair, used + len, WRITE_THROUGH | WRITE_KIND(READ_DATA));
    }
    rc = ext2_write_bytes(em, off + used, entry, len, WRITE_THROUGH | WRITE_KIND(READ_DATA));
    if (rc != 0) {
        return rc;
    }
    used = dirent_encode(pair, old->ino, used, old->name, old->name_len, old->type);
    return ext2_write_bytes(em, off, pair, used, WRITE_THROUGH | WRITE_KIND(READ_DATA));
}

/**
 * Write the new block at byte `off` of the volume, a directory's or a
 * symlink's target's, zeroed, with `head`, its first `len` bytes, over the
 * zeros, and on a mount that writes back keep it before what names it, as
 * `how` says (`ext2_dir_commit`): DIR_ORDER when the inode names it, whose
 * table block the operation changes next, and DIR_NOW when a pointer block
 * does, since a pointer block's rules (`bcache_dirty_pointer`) do not wait
 * for a directory's entries and the block is in place there already. The
 * zeros take no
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
    int rc = ext2_write_bytes(em, off, 0, em->block_size, 0);

    if (rc == 0) {
        rc = ext2_write_bytes(em, off, head, len, WRITE_THROUGH | WRITE_KIND(READ_DATA));
    }
    if (rc == 0) {
        rc = ext2_dir_commit(em, off, em->block_size, how);
    }
    return rc;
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
    if (em->block_size == BCACHE_BLOCK_BYTES) {
        bcache_entry_new(em->dev, off >> BCACHE_BLOCK_SHIFT);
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
 * This driver keeps the linear entries only, which an index leaves readable
 * as they are: the index root lies in the slack of `..`, and each index
 * block is one empty entry spanning it. An index left set over changed
 * entries would be stale, so the flag goes, as Linux's ext2 drops it on
 * every change (fs/ext2/dir.c:468, 555 and 609 in Linux 6.12.115), and
 * e2fsck -D builds the index again. Storing the inode first means that no
 * stop leaves a changed directory marked indexed.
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
    int indexed = (d->flags & EXT2_INDEX_FL) != 0;
    int rc;

    if (d->fenced) {
        return -EIO;
    }
    if (!indexed && !d->unstored) {
        return 0;
    }
    EXT2_NODE_SET(d, flags, d->flags & ~EXT2_INDEX_FL);
    rc = ext2_inode_store(em, d);
    if (rc == 0) {
        rc = ext2_inode_commit(em, d);
    }
    if (rc != 0) {
        EXT2_NODE_SET(d, flags, d->flags | (indexed ? EXT2_INDEX_FL : 0));
        return rc;
    }
    return 0;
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
 * Add `name` naming node `n` of file type `ftype` to directory `d` in a new
 * block at its end, for `ext2_dir_add`, which found no room:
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
                    struct ext2_node *n, uint32_t ftype, int how)
{
    uint32_t name_len = (uint32_t)k_strlen(name);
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
    LE32_PUT(head, 0);
    LE16_PUT(head + 4, em->block_size);
    head[6] = 0;
    head[7] = 0;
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
    dir_forget(em, d, d->add_from);
    rc = ext2_removal_order(em, d, off);
    if (rc == 0) {
        rc = dirent_write(em, off, n->ino, em->block_size, name, name_len, ftype);
    }
    return rc == 0 ? ext2_name_commit(em, d, n, off, dirent_len(name_len), how) : rc;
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
 * and else split; or, when it found none, in a new block (`dir_grow`). With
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
    uint32_t name_len = (uint32_t)k_strlen(name), ftype = ext2_ftype_of(n->mode);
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
    if (!room) {
        rc = ext2_dir_find_room(em, d, NULL, name_len, &here);
        if (rc != 0) {
            return rc;
        }
        room = &here;
    }
    if (!room->found) {
        return dir_grow(em, d, name, n, ftype, how);
    }
    sc = &room->entry;
    rc = entry_place(em, d, room->at, &off);
    if (rc != 0) {
        return rc;
    }
    d->add_from = room->at & ~(em->block_size - 1u);
    dir_hint_added(em, d, room->at, name);
    if (sc->ino == 0) {
        rc = dirent_write(em, off, n->ino, sc->rec_len, name, name_len, ftype);
    } else {
        used = dirent_encode(entry, n->ino, ext2_dirent_room(sc), name, name_len,
                             (em->incompat & EXT2_INCOMPAT_FILETYPE) ? ftype : 0);
        rc = dirent_split(em, off, sc, entry, used);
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
 * file; or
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

    if (ext2_dir_block_at(em, d, first ? at : prev_at, &off) != 0 ||
        !bcache_entry_noted(em->dev, off >> BCACHE_BLOCK_SHIFT)) {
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

/** Make the `..` entry of directory `d` name `parent`, with WRITE_THROUGH; 0,
 * -EIO for a directory without one, which is damage (`ext2_dir_damaged`), or
 * -errno. */
int ext2_dir_set_dotdot(struct ext2_mount *em, struct ext2_node *d, uint32_t parent)
{
    uint32_t cursor = 0;
    struct ext2_scan sc;
    uint8_t raw[4];
    uint64_t off;
    int rc;

    for (;;) {
        uint32_t here = cursor;
        int got = ext2_dir_scan(em, d, &cursor, &sc);

        if (got <= 0) {
            return got < 0 ? got : ext2_dir_damaged(em, d->ino, "it has no '..'");
        }
        if (sc.ino != 0 && ext2_names_equal(sc.name, "..")) {
            rc = ext2_dir_block_at(em, d, here, &off);
            if (rc == 0) {
                rc = ext2_dir_settle(em, d);
            }
            if (rc != 0) {
                return rc;
            }
            ext2_dir_changed(d);
            dir_forget(em, d, here);
            LE32_PUT(raw, parent);
            rc = ext2_write_bytes(em, off, raw, 4, WRITE_THROUGH | WRITE_KIND(READ_DATA));
            return rc == 0 ? ext2_dir_commit(em, off, 4, DIR_ORDER) : rc;
        }
    }
}
