/*
 * ext2_dir.c: ext2's directories: lookups, listings and paths, entries added
 * and removed, and the operations that change names.
 */

#include "ext2_internal.h"
#include "dcache.h"

/* ---- directories ---- */

/* One entry read at a byte position of a directory. */
struct ext2_scan {
    uint32_t ino;
    uint32_t rec_len;
    uint32_t name_len;
    uint32_t type;
    char name[EXT2_NAME_MAX + 1];
    int unread; /* the scan failed at a read of the directory's block */
};

/* How a scan may have a block's bytes at hand, bits of a window's `how`. */
#define WINDOW_SHARE 1 /* in the cache, shared: the scan's caller never sleeps */
#define WINDOW_COPY  2 /* in a copy of the block, from the heap */

/* One block of a directory, for a scan that reads its entries: the block is
 * looked up once and not twice for each entry. */
struct ext2_window {
    const uint8_t *data; /* the block's bytes, or NULL for a scan that reads each
                          * entry through the cache */
    int64_t index;       /* its block of the directory, or -1 for none */
    struct bbuf *shared; /* the buffer `data` is in, or NULL for the copy */
    uint8_t *copy;       /* a page for copies, or NULL */
    int how;             /* the WINDOW_ bits */
    int unread;          /* the last scan failed at a read of the directory's block */
};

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
 * `dir_hint_removed`). */
struct ext2_dir_hint {
    uint32_t names[DIR_HINT_BITS / 32];
    uint16_t room;
    volatile uint32_t mark; /* its worth, and the check's epoch it was made in */
};

/* Where a new entry goes in a directory, as `dir_find_room` found it. */
struct ext2_room {
    uint32_t need;          /* the length of the new entry's record */
    int found;              /* 0 when no entry has room and the directory grows */
    uint32_t at;            /* the byte offset of the entry with the room */
    struct ext2_scan entry; /* that entry */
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
static void dir_changed(struct ext2_node *d)
{
    ext2_assert_node_locked(d);
    d->dir_version++;
}

/** Make `w` a window that has no block yet, for a scan that may have one as
 * `how` says. */
static void window_open(struct ext2_window *w, int how)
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
static void window_close(struct ext2_window *w)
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
    uint32_t b = 0;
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
static int dir_scan_in(struct ext2_mount *em, const struct ext2_node *d, struct ext2_window *w,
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

/** `dir_scan_in` for one entry, with no block kept at hand after it. */
static int dir_scan(struct ext2_mount *em, const struct ext2_node *d, uint32_t *cursor,
                    struct ext2_scan *sc)
{
    struct ext2_window w;
    int got;

    window_open(&w, WINDOW_SHARE);
    got = dir_scan_in(em, d, &w, cursor, sc, 0);
    window_close(&w);
    return got;
}

/** Refuse directory inode `ino`, damaged as `why` says: logged, reported to
 * the mount's policy (`ext2_mark_error`) and -EIO. The caller holds no
 * buffer. */
static int dir_damaged(struct ext2_mount *em, uint32_t ino, const char *why)
{
    klog(KLOG_WARN, "ext2", "directory %d: %s", (int)ino, why);
    ext2_mark_error(em);
    return -EIO;
}

/** Whether the strings `a` and `b` are equal. */
static int names_equal(const char *a, const char *b)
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
static uint32_t dirent_room(const struct ext2_scan *sc)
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

/** FNV-1a of the name as compared by `names_equal`, folded for the filter. */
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
    uint32_t room = dirent_room(sc);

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
static void dir_hint_removed(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint32_t room)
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
        int got = dir_scan_in(em, d, w, &cursor, sc, 0);

        if (got <= 0) {
            if (hint && dir_hint_take(hint, &mark)) {
                hint->mark = HINT_NONE;
            }
            return got;
        }
        if (m->name && sc->ino != 0 && names_equal(sc->name, m->name)) {
            m->at = here;
            m->prev = prev;
            return 1;
        }
        most = dirent_room(sc) > most ? dirent_room(sc) : most;
        if (room && !room->found && dirent_room(sc) >= room->need) {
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
                window_open(&w, WINDOW_SHARE | WINDOW_COPY);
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
        window_close(&w);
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
    got = d->dir_version == version ? dir_scan(em, d, &cursor, &sc) : 0;
    ext2_dir_unshare(d);
    return got <= 0 ? got : sc.ino == ino && names_equal(sc.name, name);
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
 * with `*unread` set for a failed read of a block (`dir_scan_in`). Without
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
        int got = dir_scan_in(em, d, w, cursor, &sc, 0);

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
        got = dir_scan(em, d, &at, &sc);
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
    window_open(&w, 0);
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
    window_open(&w, WINDOW_COPY);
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
    window_close(&w);
    return rc;
}

/** Refuse symbolic link `n`, damaged as `why` says: logged, reported to the
 * mount's policy (`ext2_mark_error`) and -EIO. The caller holds no buffer. */
static int link_damaged(struct ext2_mount *em, const struct ext2_node *n, const char *why)
{
    klog(KLOG_WARN, "ext2", "symbolic link %d: %s", (int)n->ino, why);
    ext2_mark_error(em);
    return -EIO;
}

/** The first `len` bytes, fewer than EXT2_FAST_LINK, that the pointer words
 * of the fast link `n` hold, into `buf`. */
static void fast_words(const struct ext2_node *n, char *buf, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++) {
        buf[i] = (char)((n->block[i / 4] >> ((i % 4) * 8)) & 0xFFu);
    }
}

/**
 * The target of symbolic link `n` into `buf`, as `ext2_readlink` gives it,
 * for a caller that holds `n`'s lock. A size of a block or more, a fast link
 * of 60 bytes or more, and a long link without its block are damage, refused
 * by `link_damaged`.
 */
static int link_target(struct ext2_mount *em, const struct ext2_node *n, char *buf, uint32_t cap)
{
    uint32_t len;

    if (n->size >= em->block_size) {
        return link_damaged(em, n, "its size is a block or more");
    }
    len = (uint32_t)n->size;
    if (len + 1 > cap) {
        return -ENAMETOOLONG;
    }
    if (n->fast_target) {
        if (len >= EXT2_FAST_LINK) {
            /* the pointer words hold at most 59 bytes */
            return link_damaged(em, n, "a fast link of 60 bytes or more");
        }
        fast_words(n, buf, len);
    } else {
        int rc;

        if (n->block[0] == 0) {
            return link_damaged(em, n, "a long link without its block");
        }
        rc = ext2_read_data(em, n, 0, buf, len, 0);
        if (rc != 0) {
            return rc;
        }
    }
    buf[len] = '\0';
    return (int)len;
}

/** Leave the target `text` of the link `n`, of `len` bytes, with the node for
 * `ext2_readlink_cached`, unless it is there or the heap has no room. The
 * caller holds the node lock. */
static void link_text_keep(struct ext2_node *n, const char *text, uint32_t len)
{
    char *kept = n->link_text ? NULL : kmalloc(len + 1);

    if (kept) {
        k_memcpy(kept, text, len);
        kept[len] = '\0';
        rcu_assign_pointer(n->link_text, kept);
    }
}

/**
 * The `readlink` of `vfs_ops`: a symbolic link's target, from the inode's
 * pointer words when it is shorter than sixty bytes and the inode has no
 * blocks, from its first block otherwise, with a terminating NUL. Returns
 * the length; -ENAMETOOLONG when `cap` cannot hold it; -EINVAL for a node
 * that is not a link; or -EIO for a size of a block or more, a link of 60
 * bytes or more without blocks, a long link without its block, or a failed
 * read, or for a fenced link (`n->fenced`), found under the lock. Takes the
 * link's lock (`link_target`), as a read does, and leaves a target it read
 * from a block with the node (`link_text_keep`).
 */
int ext2_readlink(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct ext2_node *n = node;
    int rc;

    if ((n->mode & S_IFMT_) != S_IFLNK_) {
        return -EINVAL;
    }
    ext2_node_lock(n);
    rc = n->fenced ? -EIO : link_target(ext2_em_of(mnt), n, buf, cap);
    if (rc >= 0 && !n->fast_target) {
        link_text_keep(n, buf, (uint32_t)rc);
    }
    ext2_node_unlock(n);
    return rc;
}

/**
 * The `readlink_cached` of `vfs_ops`: the target of a fast link, which the
 * inode's pointer words hold, as Linux's ext2 points `i_link` at them
 * (fs/ext2/inode.c:1488-1491, namei.c:186-190), or of another link whose
 * target a read has left with the node (`link_text`), as Linux's walk under
 * RCU reads one from the page cache (`page_get_link`, fs/namei.c:5357); -1
 * for any other node or a `cap` too small. Whether the link is fast is
 * `fast_target`, decided when the inode was read or the link made, since
 * `ext2_fast_link` reads `blocks` and `file_acl`, which a setxattr changes in
 * two stores under the big lock that this walk does not take. A link's mode,
 * size and target do not change while the node is there, so this takes no
 * lock and reads nothing but the node, which an RCU read section keeps. A
 * fenced link (`n->fenced`) is -1, which sends the caller to
 * `ext2_readlink`, which refuses it.
 */
int ext2_readlink_cached(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    const struct ext2_node *n = node;
    const char *text = rcu_dereference(char, n->link_text);
    uint32_t len = (uint32_t)n->size;

    (void)mnt;
    if (n->fenced || (!text && (!n->fast_target || n->size >= EXT2_FAST_LINK)) ||
        n->size + 1 > cap) {
        return -1;
    }
    if (text) {
        k_memcpy(buf, text, len);
    } else {
        fast_words(n, buf, len);
    }
    buf[len] = '\0';
    return (int)len;
}

/* One directory of the bounded walk for a regular file's current name. */
struct ext2_path_level {
    uint32_t ino, cursor, length;
};

/**
 * The entry of directory `d`, whose lock the caller holds, that names inode
 * `ino` by a name other than `.` and `..`, into `sc`: 1, 0 when it has none,
 * or -EIO. The directory lock protects the scan. Give back the big lock
 * hold the caller brought, as the name operations do, and copy each
 * directory block once so that a long scan leaves the other CPUs free.
 */
static int dir_name_of(struct ext2_mount *em, const struct ext2_node *d, uint32_t ino,
                       struct ext2_scan *sc)
{
    struct ext2_window w;
    uint32_t cursor = 0;
    int big = bkl_held();
    int got;

    if (big) {
        bkl_exit();
    }
    window_open(&w, WINDOW_SHARE | WINDOW_COPY);
    while ((got = dir_scan_in(em, d, &w, &cursor, sc, ino)) > 0) {
        if (sc->ino == ino && !names_equal(sc->name, ".") && !names_equal(sc->name, "..")) {
            break;
        }
    }
    window_close(&w);
    if (big) {
        bkl_enter();
    }
    return got;
}

/**
 * The name of directory `child` in `d`, a live directory whose lock the
 * caller holds, on `mnt`, its mount's base, into `sc`: from the name cache
 * when it has the name, which is a current one, and otherwise from `d`'s
 * entries. 1, 0 when `d` has none naming it, or -EIO. The cache spares a
 * read of every entry of a large parent, which a walk to the root of each
 * directory of a Nix sandbox's chroot would read at every `*at` call.
 */
static int dir_name_in(struct vfs_mount *mnt, struct ext2_mount *em, const struct ext2_node *d,
                       const struct ext2_node *child, struct ext2_scan *sc)
{
    int len = dcache_name_of(mnt, d, child, sc->name, sizeof(sc->name));

    if (len < 0) {
        return dir_name_of(em, d, child->ino, sc);
    }
    sc->ino = child->ino;
    sc->name_len = (uint32_t)len;
    return 1;
}

/** Whether node `d`, whose lock the caller holds, is a directory with a
 * name, whose entries may be read: one freed and given to another file
 * after a walk read its number is not. */
static int dir_live(const struct ext2_node *d)
{
    return (d->mode & S_IFMT_) == S_IFDIR_ && !d->unlinked;
}

/**
 * One step of the walk for a file's name: the next entry of directory
 * inode `ino` after byte `*cursor`, into `sc`, read under the directory's
 * lock with the node held, and whether the inode it names is a directory,
 * into `*is_dir`. 1, 0 at the directory's end, or -errno. The lock is let
 * go before the next step, so the walk holds one directory at a time, and a
 * directory freed since its number was read has no entries (`dir_live`),
 * as one given to another file has not.
 */
static int path_step(struct ext2_mount *em, uint32_t ino, uint32_t *cursor, struct ext2_scan *sc,
                     int *is_dir)
{
    int got;
    struct ext2_node *d;

    *is_dir = 0;
    d = ext2_node_for(em, ino, &got);
    if (!d) {
        return got == -ESTALE ? 0 : got;
    }
    ext2_node_lock(d);
    got = dir_live(d) ? dir_scan(em, d, cursor, sc) : 0;
    if (got > 0 && sc->ino != 0) {
        if (em->incompat & EXT2_INCOMPAT_FILETYPE) {
            *is_dir = sc->type == EXT2_FT_DIR;
        } else {
            struct ext2_node child;

            got = ext2_inode_load(em, sc->ino, &child);
            got = got == -ESTALE ? ext2_stale(em, sc->ino) : got != 0 ? got : 1;
            *is_dir = got == 1 && (child.mode & S_IFMT_) == S_IFDIR_;
        }
    }
    ext2_node_unlock(d);
    ext2_put(em->mnt, d);
    return got;
}

/** Find one live name of `wanted` below the root. Directories have no hard
 * links except . and .., which are not descended. The stack is on the heap,
 * bounded by the path capacity, and no recursive kernel stack is used; the
 * walk holds one directory's lock at a time (`path_step`). */
static int ext2_file_path(struct ext2_mount *em, uint32_t wanted, char *buf, uint32_t cap)
{
    struct ext2_path_level *levels;
    struct ext2_scan sc;
    uint32_t depth = 0, limit = cap / 2;
    int rc = -ENOENT, clipped = 0;

    if (limit == 0) {
        return -ENAMETOOLONG;
    }
    if (limit > PATH_DEPTH) {
        limit = PATH_DEPTH;
    }
    levels = kmalloc(limit * sizeof(*levels));
    if (!levels) {
        return -ENOMEM;
    }
    k_memset(levels, 0, limit * sizeof(*levels));
    levels[0].ino = EXT2_ROOT_INO;
    buf[0] = '\0';
    for (;;) {
        struct ext2_path_level *at = &levels[depth];
        uint32_t length = at->length;
        int got, is_dir;

        got = path_step(em, at->ino, &at->cursor, &sc, &is_dir);
        if (got < 0) {
            rc = got;
            break;
        }
        if (got == 0) {
            if (depth == 0) {
                rc = clipped ? -ENAMETOOLONG : -ENOENT;
                break;
            }
            depth--;
            continue;
        }
        if (sc.ino == 0 || names_equal(sc.name, ".") || names_equal(sc.name, "..")) {
            continue;
        }
        if (sc.ino == wanted) {
            if (length + sc.name_len + 1 >= cap) {
                rc = -ENAMETOOLONG;
                break;
            }
            buf[length] = '/';
            k_memcpy(buf + length + 1, sc.name, sc.name_len);
            buf[length + sc.name_len + 1] = '\0';
            rc = 0;
            break;
        }
        if (!is_dir) {
            continue;
        }
        if (length + sc.name_len + 1 >= cap || depth + 1 == limit) {
            clipped = 1;
            continue;
        }
        buf[length] = '/';
        k_memcpy(buf + length + 1, sc.name, sc.name_len);
        buf[length + sc.name_len + 1] = '\0';
        depth++;
        levels[depth].ino = sc.ino;
        levels[depth].cursor = 0;
        levels[depth].length = length + sc.name_len + 1;
    }
    kfree(levels);
    return rc;
}

/**
 * The parent of directory `cur`, held, into `*parent`, by its `..` entry,
 * read under `cur`'s lock; the node is had with the lock let go, as a
 * lookup has it, and the caller checks under the parent's own lock that it
 * is a directory still. 0, -ENOENT for a removed directory or one whose
 * parent was freed after the entry was read, -EIO for a live directory
 * without `..`, which is damage (`dir_damaged`), or -errno.
 */
static int dir_parent(struct ext2_mount *em, struct ext2_node *cur, struct ext2_node **parent)
{
    struct ext2_scan sc;
    uint32_t cursor = 0;
    int rc = 0, gone;

    ext2_node_lock(cur);
    while (!cur->unlinked) {
        rc = dir_scan(em, cur, &cursor, &sc);
        if (rc <= 0 || (sc.ino != 0 && names_equal(sc.name, ".."))) {
            break;
        }
    }
    gone = cur->unlinked;
    ext2_node_unlock(cur);
    if (rc == 0 && !gone) {
        return dir_damaged(em, cur->ino, "it has no '..'");
    }
    if (rc == 1) {
        *parent = ext2_node_for(em, sc.ino, &rc);
        if (rc == -ESTALE) {
            rc = -ENOENT;
        }
    } else if (rc == 0) {
        rc = -ENOENT;
    }
    return rc;
}

/**
 * The path of file `n`, not a directory, by the directory that last named
 * it (`parent_hint`): that directory's path and the name it has for the
 * file now, under its lock, as Linux gives the name an open was made by.
 * -ENOENT when there is no hint or the directory no longer names the file,
 * which the caller answers with the walk of the volume (`ext2_file_path`);
 * else as `ext2_path`.
 */
static int file_path_hinted(struct vfs_mount *mnt, const struct ext2_node *n, char *buf,
                            uint32_t cap)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    uint32_t dir = n->parent_hint;
    struct ext2_node *d;
    struct ext2_scan sc;
    uint32_t len;
    int rc;

    if (dir == 0) {
        return -ENOENT;
    }
    d = ext2_node_for(em, dir, &rc);
    if (!d) {
        return rc == -ESTALE ? -ENOENT : rc;
    }
    ext2_node_lock(d);
    rc = dir_live(d) ? dir_name_of(em, d, n->ino, &sc) : 0;
    ext2_node_unlock(d);
    if (rc == 1) {
        rc = ext2_path(mnt, d, buf, cap);
    } else if (rc == 0) {
        rc = -ENOENT;
    }
    ext2_put(mnt, d);
    if (rc != 0) {
        return rc;
    }
    len = buf[1] == '\0' ? 0 : (uint32_t)k_strlen(buf); /* the root is "/" */
    if (len + sc.name_len + 1 >= cap) {
        return -ENAMETOOLONG;
    }
    buf[len] = '/';
    k_memcpy(buf + len + 1, sc.name, sc.name_len);
    buf[len + sc.name_len + 1] = '\0';
    return 0;
}

/* The longest path a directory's node keeps, with its zero. */
#define PATH_KEPT  512u
/* Whose kept path a walk ended at (`dir_path_walk`). */
#define PATH_ABOVE 1
#define PATH_OWN   2

/* A walk from a directory to the root for its path (`dir_path_walk`). */
struct path_walk {
    uint64_t moves; /* the count of the directories' moves when it began */
    uint32_t epoch; /* the check's epoch then */
    int kept;       /* whether a kept path may end it; after it, whose did, or 0 */
    char *buf;      /* the path of the part walked, `len` bytes and a zero */
    uint32_t cap, len;
};

/** The renames of directories begun and ended on the mount. */
static uint64_t dir_moves(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    uint64_t moves = em->dir_moves;

    spin_unlock_irqrestore(&em->newdir_lock, flags);
    return moves;
}

/** Count the beginning or the end of a rename of a directory, whose locks
 * the caller holds, so that no path kept before either is used after it. */
static void dir_moved(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);

    em->dir_moves++;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
}

/** Put the path that directory `d` keeps in front of what the walk `w` has,
 * when it was found at the walk's count of moves and epoch: 1, or 0 when `d`
 * keeps none or has lost its name, or the whole would pass `w->cap`. */
static int path_recall(struct ext2_node *d, struct path_walk *w)
{
    int kept;

    ext2_node_lock(d);
    kept = d->path && d->path_moves == w->moves && d->path_epoch == w->epoch && !d->unlinked;
    if (kept) {
        uint32_t front = (uint32_t)k_strlen(d->path);

        kept = w->len + front < w->cap;
        if (kept) {
            k_memmove(w->buf + front, w->buf, w->len + 1);
            k_memcpy(w->buf, d->path, front);
            w->len += front;
        }
    }
    ext2_node_unlock(d);
    return kept;
}

/** Have directory `d` keep the path that the walk `w` found for it; nothing
 * for one that PATH_KEPT does not hold, or when the heap has no room. */
static void path_keep(struct ext2_node *d, const struct path_walk *w)
{
    char *path = w->len < PATH_KEPT ? kmalloc(w->len + 1) : 0;

    if (!path) {
        return;
    }
    k_memcpy(path, w->buf, w->len + 1);
    ext2_node_lock(d);
    kfree(d->path);
    d->path = path;
    d->path_moves = w->moves;
    d->path_epoch = w->epoch;
    ext2_node_unlock(d);
}

/**
 * The path of directory `n` for `ext2_path`, by its `..` entry and the
 * parent's entry that names it, up to the root, or, when `w->kept` is set, up
 * to the first directory whose kept path holds for `w`. `w->kept` then says
 * whose it was: 0, PATH_ABOVE or, for `n` itself, PATH_OWN. 0 with the path
 * in `w`, empty for the root, or as `ext2_path`.
 */
static int dir_path_walk(struct vfs_mount *mnt, struct ext2_node *n, struct path_walk *w)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *cur = n;
    int recall = w->kept;
    int depth, rc = 0;

    w->kept = 0;
    w->len = 0;
    w->buf[0] = '\0';
    for (depth = 0; cur->ino != EXT2_ROOT_INO && depth < PATH_DEPTH; depth++) {
        struct ext2_node *parent = 0;
        struct ext2_scan sc;

        if (recall && path_recall(cur, w)) {
            w->kept = cur == n ? PATH_OWN : PATH_ABOVE;
            break;
        }
        rc = dir_parent(em, cur, &parent);
        if (rc == 0) {
            ext2_node_lock(parent);
            rc = dir_live(parent) ? dir_name_in(mnt, em, parent, cur, &sc) : 0;
            ext2_node_unlock(parent);
        }
        if (cur != n) {
            ext2_put(mnt, cur);
        }
        cur = parent;
        if (rc <= 0) {
            rc = rc < 0 ? rc : -ENOENT;
            break;
        }
        rc = 0;
        if (w->len + sc.name_len + 1 >= w->cap) {
            rc = -ENAMETOOLONG;
            break;
        }
        k_memmove(w->buf + sc.name_len + 1, w->buf, w->len + 1);
        w->buf[0] = '/';
        k_memcpy(w->buf + 1, sc.name, sc.name_len);
        w->len += sc.name_len + 1;
    }
    if (cur && cur != n) {
        ext2_put(mnt, cur);
    }
    return rc == 0 && depth == PATH_DEPTH ? -ENAMETOOLONG : rc;
}

/**
 * The `path` of `vfs_ops`: a regular file is found in the directory that
 * last named it, and otherwise by the bounded directory walk above. A
 * directory finds the parent by its `..` entry and the name by the parent's
 * entry that names the child's inode, up to the root, with one directory's
 * lock held at a time and each node on the way held (`dir_path_walk`).
 *
 * Every call that names a file by a directory's descriptor asks for that
 * directory's path, so the directory keeps the answer, and a walk stops at
 * the first directory on its way that has one. Only a rename of a directory
 * changes the path of a live one, and each counts its beginning and its end
 * (`dir_moved`): a path is kept only when the count stood still during its
 * walk, and used only while the count is the same. A walk that used one while
 * the count moved is made again without, since the names it read below could
 * be newer than those above. 0; -ENAMETOOLONG past `cap` or PATH_DEPTH
 * levels; -ENOENT without a live name; -ENOMEM for the walk's stack; or the
 * directory reader's error.
 */
int ext2_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = node;
    struct path_walk w;
    int rc;

    if ((n->mode & S_IFMT_) != S_IFDIR_) {
        if (!n->nlink) {
            return -ENOENT;
        }
        rc = file_path_hinted(mnt, n, buf, cap);
        return rc == -ENOENT ? ext2_file_path(em, n->ino, buf, cap) : rc;
    }
    w.moves = dir_moves(em);
    w.epoch = em->dir_check_epoch;
    w.kept = !(w.epoch & 1u);
    w.buf = buf;
    w.cap = cap;
    rc = dir_path_walk(mnt, n, &w);
    if (w.moves != dir_moves(em) || w.epoch != em->dir_check_epoch) {
        if (w.kept) {
            w.kept = 0;
            rc = dir_path_walk(mnt, n, &w);
        }
    } else if (rc == 0 && w.len != 0 && w.kept != PATH_OWN && !(w.epoch & 1u)) {
        path_keep(n, &w);
    }
    if (rc == 0 && w.len == 0) {
        buf[0] = '/';
        buf[1] = '\0';
    }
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
static int dir_find(struct ext2_mount *em, struct ext2_node *d, const char *name, uint32_t *at,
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
 * reads for the place where `dir_add` puts an entry of `name_len` bytes, into
 * `room`, as Linux's `ext2_add_link` finds a double and the room in one loop
 * (fs/ext2/dir.c:501-545): the first empty record with room, whole, or the
 * first entry with room behind its name. The search starts at the block the
 * last entry went into and wraps around to it, so a directory that grows at
 * its end is not read whole for each name added to it; a block before that
 * one still takes a name before the directory grows. 1 when the name is
 * there; 0 when not, with `room` true until an entry of `d` changes; or
 * -errno. The caller holds the directory's lock, and keeps it to the entry.
 */
static int dir_find_room(struct ext2_mount *em, struct ext2_node *d, const char *name,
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
 * (`dir_damaged`), as Linux's `ext2_find_entry` reports a size past the
 * blocks (fs/ext2/dir.c:384), or the errors of `ext2_block_at`. */
static int dir_block_at(struct ext2_mount *em, const struct ext2_node *d, uint32_t at,
                        uint64_t *off)
{
    uint32_t b;
    int rc = ext2_block_at(em, d, at / em->block_size, &b);

    if (rc != 0) {
        return rc;
    }
    if (b == 0) {
        return dir_damaged(em, d->ino, "a hole inside its size");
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

/* How `dir_commit` keeps a change of a directory's entries in order. */
#define DIR_BACK  0 /* written back, with no order: nothing after it waits */
#define DIR_ORDER 1 /* the operation's later changes reach the device after it */
#define DIR_NOW   2 /* on the device before the call returns */
/* A rename's new name in the old one's directory: kept as DIR_BACK, with the
 * directory's notes left as they are (`name_note`), so that the removal of
 * the old name can still be proven unwritten (`rename_file`). */
#define DIR_MOVE  3

/**
 * Order a block of the volume after its write at the cache: the caller's
 * operation's later changes of inode tables and directories reach the
 * device only after block `blk` as it stands now (`bcache_order_after`),
 * and on a disk with a volatile cache the medium too. The operation does
 * not wait. When the cache keeps no more orders for the caller, or has no
 * memory for one, the block is written now, with what it waits for before
 * it (`bcache_sync_block_ordered`), and the disk's cache flushed, since the
 * later changes then keep no wait that would flush before them; that gives
 * the same order. 0, or the write's -errno, with the block still dirty, or
 * the flush's.
 */
static int order_after(struct ext2_mount *em, uint64_t blk)
{
    int rc = bcache_order_after(em->dev, blk);

    if (rc == 0) {
        return 0;
    }
    rc = bcache_sync_block_ordered(em->dev, blk);
    return rc != 0 ? rc : bcache_flush(em->dev);
}

/**
 * `order_after` for inode `ino`'s part of the table block that holds it
 * (`bcache_order_slot`): the operation's later changes wait for that part
 * alone. When the cache keeps no more orders for the caller, the part is
 * written now with the blocks it names before it (`bcache_sync_slot`), or
 * the whole block where the part cannot be written alone, and the disk's
 * cache flushed. 0, or the write's -errno, or the flush's.
 */
static int inode_order(struct ext2_mount *em, uint32_t ino)
{
    uint64_t blk = ext2_inode_offset(em, ino) >> BCACHE_BLOCK_SHIFT;
    int rc = bcache_order_slot(em->dev, blk, ino);

    if (rc == 0) {
        return 0;
    }
    rc = bcache_sync_slot(em->dev, blk, ino);
    if (rc == 1) {
        rc = bcache_sync_block_ordered(em->dev, blk);
    }
    return rc != 0 ? rc : bcache_flush(em->dev);
}

/**
 * Keep in order the change of bytes [off, off + len) of the volume, a
 * directory's entries, on a mount that writes back, as `how` says. A strict
 * mount wrote the bytes through already. 0; -EROFS without a write once a
 * write on the device has failed, as a strict mount's next write is, so
 * that an operation in progress stops there; or a write's -errno, with the
 * block still dirty. Each failure is a failed write of the device, as is a
 * strict mount's of the entry itself, after which the mount writes nothing
 * more (`ext2_failed`): a caller that undoes in memory a count it raised and
 * stored before the entry changed leaves the cache, which a later sync may
 * write, with the raised count, which the names do not exceed.
 *
 * DIR_NOW writes the block to the device, after the blocks it waits for
 * (`bcache_sync_block_ordered`), as Linux's `ext2_handle_dirsync` writes a
 * directory's pages after every change of its entries (fs/ext2/dir.c:440-447,
 * called at 470, 557, 611 and 650 in Linux 6.12.115). The removal of an
 * inode's last name takes it where the free changes a block that carries no
 * order (`free_follows`), so that the name is on the device before the inode
 * is freed, gives up its blocks or is given to another file. The write
 * stays in the disk's own cache, and the operation's later changes of inode
 * tables and directories are ordered after it, so that the disk is flushed
 * before one of them is written and a loss of power never leaves the name on
 * an inode already cleared. `fsync`, `sync` and an unmount flush the rest. The
 * removal of any other name the device has takes DIR_ORDER (`removal_keep`):
 * only the inode's lower count or its free follows it, in its table block,
 * which carries orders.
 *
 * A name added takes DIR_ORDER when the operation's next step depends on
 * it, as a rename's removal of the old name does, and DIR_BACK when it is
 * the last step that matters, as in a create: the entry then waits for the
 * inode it names (`order_after` in `inode_commit`), and nothing waits for
 * the entry. So a create returns without a write of the device, as on
 * Linux's ext4 driver, which Debian's kernel mounts ext2 with; Linux's own
 * ext2 waits for the directory there.
 */
static int dir_commit(struct ext2_mount *em, uint64_t off, uint32_t len, int how)
{
    uint64_t blk = off >> BCACHE_BLOCK_SHIFT;
    uint64_t end = (off + len - 1) >> BCACHE_BLOCK_SHIFT;
    int rc = 0;

    if (ext2_em_strict(em)) {
        return 0;
    }
    if (em->dev->flags & BLOCK_WRITE_FAILED) {
        return -EROFS;
    }
    for (; rc == 0 && how != DIR_BACK && blk <= end; blk++) {
        rc = how == DIR_NOW ? bcache_sync_block_ordered(em->dev, blk) : 0;
        rc = rc == 0 ? order_after(em, blk) : rc;
    }
    return rc;
}

/*
 * The names a removal leaves. An old name goes to the device at once (DIR_NOW)
 * or by any later write of its block (`removal_keep`), so the names that stay
 * must be on the medium before it, each directory of their paths included, or
 * a stop between leaves a file or a directory with no path to it. A rename to
 * another directory may put the new name below directories whose own names are
 * in the cache still, so a mount that writes back keeps a record of each
 * directory from its `mkdir` until the medium has its name (`struct
 * ext2_newdir`), and the removal of the old name is ordered after each on the
 * new path (`path_commit`), and a directory's new name too, so that the check
 * never meets one below a directory with no path, which it could not choose
 * against the old. Of a file with several names the mount keeps the mark of
 * the last `link` alone, and the removal of one first writes the directory
 * blocks dirty since before it (`links_commit`), which finds none once they
 * are written.
 */

/** Where the record of directory `ino` hangs in its chain, or the chain's
 * end. The caller holds `em->newdir_lock`. */
static struct ext2_newdir **newdir_link(struct ext2_mount *em, uint32_t ino)
{
    struct ext2_newdir **link = &em->newdirs[ino & (EXT2_NEWDIR_HASH - 1u)];

    while (*link && (*link)->ino != ino) {
        link = &(*link)->next;
    }
    return link;
}

/** Give back to the heap the records of the list `e`, off their chains. */
static void newdirs_reap(struct ext2_newdir *e)
{
    while (e) {
        struct ext2_newdir *next = e->next;

        kfree(e);
        e = next;
    }
}

/**
 * Drop the record of every directory whose name is on the medium, and of all
 * with `all`. A directory's path was in place before any name below it, so
 * one mark tells for every record, with no look at the directories above:
 * the mark of the oldest directory block the medium lacks
 * (`bcache_entry_pending`), read first, since it only grows. The next sweep
 * comes once the records left have doubled, so that each costs a constant
 * share of the sweeps. A record of removals kept back goes by the same mark.
 */
static void newdirs_sweep(struct ext2_mount *em, int all)
{
    struct ext2_newdir *gone = 0;
    uint64_t blk, pending = all ? 0 : bcache_entry_pending(em->dev, ~(uint64_t)0, &blk);
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    uint32_t i;

    for (i = 0; i < EXT2_NEWDIR_HASH; i++) {
        struct ext2_newdir **link = &em->newdirs[i];

        while (*link) {
            struct ext2_newdir *e = *link;
            uint64_t at = e->at > e->cut_at ? e->at : e->cut_at;

            if (all || (!e->cutting && at != ~(uint64_t)0 && (pending == 0 || at < pending))) {
                *link = e->next;
                e->next = gone;
                gone = e;
                em->newdir_count--;
            } else {
                link = &e->next;
            }
        }
    }
    em->newdir_sweep =
        em->newdir_count < EXT2_NEWDIR_SWEEP / 2 ? EXT2_NEWDIR_SWEEP : em->newdir_count * 2;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    newdirs_reap(gone);
}

/** Free the records of the mount's new directories, at its unmount. */
void ext2_newdirs_free(struct ext2_mount *em)
{
    newdirs_sweep(em, 1);
}

/** Record directory `ino`, which has no record: with `at` ~0 a new one, not
 * named yet, whose name `newdir_named` notes once it is written, and with 0
 * one whose name the medium has. Nothing on a strict mount, which writes each
 * name through. 0, or -ENOMEM. */
static int newdir_add(struct ext2_mount *em, uint32_t ino, uint64_t at)
{
    struct ext2_newdir *e, **link;
    uint32_t flags;
    int full;

    if (ext2_em_strict(em)) {
        return 0;
    }
    e = kzalloc(sizeof(*e));
    if (!e) {
        return -ENOMEM;
    }
    e->ino = ino;
    e->at = at;
    flags = spin_lock_irqsave(&em->newdir_lock);
    link = &em->newdirs[ino & (EXT2_NEWDIR_HASH - 1u)];
    e->next = *link;
    *link = e;
    full = ++em->newdir_count >= em->newdir_sweep;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    if (full) {
        newdirs_sweep(em, 0);
    }
    return 0;
}

/** Note that directory `ino`, when it has a record, is now named in directory
 * `dir` by an entry in the cache block `blk`, just written there. A renamed
 * directory with no record needs none: its old path is on the medium and goes
 * after the new one. */
static void newdir_named(struct ext2_mount *em, uint32_t ino, uint32_t dir, uint64_t blk)
{
    uint64_t at = bcache_marks();
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    struct ext2_newdir *e = *newdir_link(em, ino);

    if (e) {
        e->dir = dir;
        e->blk = (uint32_t)blk;
        e->at = at;
    }
    spin_unlock_irqrestore(&em->newdir_lock, flags);
}

/*
 * The removals kept back. The removal of a name of a file that keeps another,
 * and of the last name of a file or a directory whose free may follow it
 * (`free_follows`), waits in the cache, its block written once for all the
 * names removed from it, where a write for each made a tree slow to remove.
 * The inode's lower count, or its free, waits for the block (`dir_commit`),
 * so no stop leaves a count below the names or a name on a freed inode. A
 * power cut may leave the name, on its file whole or its directory empty, as
 * ext4 on Linux may until its journal commits; what follows on the name's
 * absence otherwise finds it on the device, as if each removal had been
 * written at its call: the free of any other inode and the fsync of any file,
 * by the records of all directories (`ext2_removals_commit`), and the removal
 * of its directory and a name added to it, by the directory's record
 * (`removal_settle`, `removal_order`).
 */

/** The cache block of the removals kept back from directory `ino`, or 0. It
 * may have been written since. */
static uint32_t removal_block(struct ext2_mount *em, uint32_t ino)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    const struct ext2_newdir *e = *newdir_link(em, ino);
    uint32_t blk = e && e->cut_at != 0 ? e->cut : 0;

    spin_unlock_irqrestore(&em->newdir_lock, flags);
    return blk;
}

/** The mark of the last removal kept back from directory `ino` when they are
 * in the cache block `blk` and not yet written on account of one, or 0. */
static uint64_t removal_unwritten(struct ext2_mount *em, uint32_t ino, uint64_t blk)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    const struct ext2_newdir *e = *newdir_link(em, ino);
    uint64_t at = e && e->cut == blk && e->cut_at != e->cut_written ? e->cut_at : 0;

    spin_unlock_irqrestore(&em->newdir_lock, flags);
    return at;
}

/** Note in the record of directory `ino`, when it has one still, that its
 * removals kept back by the mark `at` are written; another processor may have
 * noted a later mark. */
static void removal_written(struct ext2_mount *em, uint32_t ino, uint64_t at)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    struct ext2_newdir *e = *newdir_link(em, ino);

    if (e && at > e->cut_written) {
        e->cut_written = at;
    }
    spin_unlock_irqrestore(&em->newdir_lock, flags);
}

/** Write the removals kept back from directory `ino`, whose lock the caller
 * holds, unless they are written: their block may hold names given since,
 * which must not go ahead of those given before them. 0, or -errno. */
static int removal_settle(struct ext2_mount *em, uint32_t ino)
{
    uint32_t blk = removal_block(em, ino);
    uint64_t at = blk != 0 ? removal_unwritten(em, ino, blk) : 0;
    int rc = at != 0 ? bcache_sync_block_ordered(em->dev, blk) : 0;

    if (at != 0 && rc == 0) {
        removal_written(em, ino, at);
    }
    return rc;
}

/**
 * Record that a removal about to be made in the cache block `blk` of
 * directory `d`, whose lock the caller holds, is kept back, until
 * `removal_kept` gives its mark. A directory keeps back those of one block,
 * so that `removal_order` has one to name: those of another are written
 * first. 1, 0 with no memory for the record, when the removal must be
 * written at its call, or the write's -errno.
 */
static int removal_keep(struct ext2_mount *em, const struct ext2_node *d, uint64_t blk)
{
    struct ext2_newdir *e;
    uint32_t flags, other = removal_block(em, d->ino);
    int rc = other != 0 && other != blk ? removal_settle(em, d->ino) : 0;

    while (rc == 0) {
        flags = spin_lock_irqsave(&em->newdir_lock);
        e = *newdir_link(em, d->ino);
        if (e) {
            e->cut = (uint32_t)blk;
            e->cutting = 1;
        }
        spin_unlock_irqrestore(&em->newdir_lock, flags);
        if (e) {
            return 1;
        }
        rc = newdir_add(em, d->ino, 0);
    }
    return rc == -ENOMEM ? 0 : rc;
}

/** Note that the removal `removal_keep` recorded for directory `d` is in the
 * cache, or has failed, and count it for `ext2_removals_commit` in the same
 * hold of the lock. */
static void removal_kept(struct ext2_mount *em, const struct ext2_node *d)
{
    uint64_t at = bcache_marks();
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    struct ext2_newdir *e = *newdir_link(em, d->ino);

    if (e) {
        e->cut_at = at;
        e->cutting = 0;
    }
    em->removed++;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
}

/** The directory of the least number above `after` in the chain `bucket` with
 * removals kept back that no `ext2_removals_commit` has written, with their
 * block in `*blk` and the mark of the last in `*at`, or 0 for none. */
static uint32_t removal_next(struct ext2_mount *em, uint32_t bucket, uint32_t after, uint32_t *blk,
                             uint64_t *at)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock), ino = 0;
    const struct ext2_newdir *e;

    for (e = em->newdirs[bucket]; e; e = e->next) {
        if (e->cut_at != 0 && e->cut_at != e->cut_written && e->ino > after &&
            (ino == 0 || e->ino < ino)) {
            ino = e->ino;
            *blk = e->cut;
            *at = e->cut_at;
        }
    }
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    return ino;
}

/**
 * Write every removal kept back on the mount, by the records of the
 * directories, each block after what it waits for, and leave them in the
 * disk's cache: before an inode is freed whose free may not follow them
 * (`free_follows`), one of whose names may be among them, and before an
 * fsync, so that what was removed before it is gone once it returns. No other
 * directory block goes, since the names of a tree just made may be thousands
 * and wait for as many inodes. Each directory is written once, however fast
 * others remove names from it meanwhile. A removal is counted with its record
 * marked, so all those counted before the walk are written after it, and one
 * that another processor counts during it is left to the next call, whichever
 * mark it has. 0, or -errno.
 */
int ext2_removals_commit(struct ext2_mount *em)
{
    uint64_t upto, at = 0;
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    uint32_t i, ino, blk = 0;
    int rc = 0, todo;

    upto = em->removed;
    todo = upto != em->removed_written;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    for (i = 0; rc == 0 && todo && i < EXT2_NEWDIR_HASH; i++) {
        for (ino = 0; rc == 0 && (ino = removal_next(em, i, ino, &blk, &at)) != 0;) {
            rc = bcache_sync_block_ordered(em->dev, blk);
            if (rc == 0) {
                removal_written(em, ino, at);
            }
        }
    }
    flags = spin_lock_irqsave(&em->newdir_lock);
    if (rc == 0 && upto > em->removed_written) {
        em->removed_written = upto;
    }
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    return rc;
}

/**
 * Put the removals kept back from directory `d`, whose lock the caller holds,
 * before an entry about to be written at byte `off` of the volume. In another
 * block of `d` the entry goes after them, since it may give a removed name
 * again, and a stop between the two would leave both. In their own block they
 * are written first: what waits for them, a free or an fsync, would later
 * write the block for their sake, and with it the new name, long before the
 * names given ahead of that one: a branch on a commit the device has not. The
 * caller holds no buffer. 0, or -errno.
 */
static int removal_order(struct ext2_mount *em, const struct ext2_node *d, uint64_t off)
{
    uint64_t own = off >> BCACHE_BLOCK_SHIFT;
    uint32_t blk = removal_block(em, d->ino);
    uint64_t at;
    int rc;

    if (blk == 0) {
        return 0;
    }
    if (blk != own) {
        return order_after(em, blk);
    }
    at = removal_unwritten(em, d->ino, own);
    if (at == 0) {
        return 0;
    }
    rc = bcache_sync_block_ordered(em->dev, own);
    if (rc == 0) {
        removal_written(em, d->ino, at);
    }
    return rc;
}

/** Drop the record of directory `ino`, which is freed, so that the next
 * directory of its number starts with none. */
void ext2_newdir_drop(struct ext2_mount *em, uint32_t ino)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    struct ext2_newdir **link = newdir_link(em, ino), *e = *link;

    if (e) {
        *link = e->next;
        e->next = 0;
        em->newdir_count--;
    }
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    newdirs_reap(e);
}

/**
 * Order after the names of the directories on the path of directory `d`, `d`
 * itself first, the operation's later changes: for the rename of a file, the
 * removal of its name outside `d`, once it has one in `d`; for a directory's,
 * its new name in `d` and all that follows. The records
 * give the path as far up as the medium may lack it, so no directory is read
 * and no lock of one is taken. Orders past those the cache keeps are writes
 * (`order_after`). 0, or -errno.
 */
static int path_commit(struct ext2_mount *em, const struct ext2_node *d)
{
    uint32_t ino = d->ino;
    int depth, rc = 0;

    if (ext2_em_strict(em)) {
        return 0;
    }
    for (depth = 0; rc == 0 && depth < PATH_DEPTH; depth++) {
        uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
        const struct ext2_newdir *e = *newdir_link(em, ino);
        uint32_t blk = e ? e->blk : 0;

        ino = e ? e->dir : 0;
        spin_unlock_irqrestore(&em->newdir_lock, flags);
        if (ino == 0) {
            break;
        }
        bcache_entry_waited(em->dev, blk);
        rc = order_after(em, blk);
    }
    return rc;
}

/** Note in `*last`, the mount's `linked_at` or `only_at`, that a name was just
 * written. The count is read before the lock, under which nothing calls the
 * cache, so a call on another processor may have stored a later one, which
 * stays. */
static void name_mark(struct ext2_mount *em, uint64_t *last)
{
    uint64_t at = bcache_marks();
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);

    if (at > *last) {
        *last = at;
    }
    spin_unlock_irqrestore(&em->newdir_lock, flags);
}

/**
 * Put on the medium the names that `n`, whose lock the caller holds, keeps
 * when the caller removes one of several, before that removal: every
 * directory block dirty since before the last `link` on the mount, each
 * after what it waits for, then the disk flushed. Those blocks hold the names
 * of `n` and of each directory above them, since a later rename of one takes
 * its new path to the medium itself. Nothing for a file with one name, or
 * when the medium has the blocks. 0, or -errno.
 */
static int links_commit(struct ext2_mount *em, const struct ext2_node *n)
{
    uint64_t upto, blk;
    uint32_t flags;
    int rc = 0;

    if (ext2_em_strict(em) || (n->mode & S_IFMT_) == S_IFDIR_ || n->nlink < 2) {
        return 0;
    }
    flags = spin_lock_irqsave(&em->newdir_lock);
    upto = em->linked_at;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    while (rc == 0 && upto != 0 && bcache_entry_pending(em->dev, upto, &blk) != 0) {
        if (blk == ~(uint64_t)0) {
            return bcache_flush(em->dev); /* covers every write before it: all of them */
        }
        rc = bcache_sync_block_ordered(em->dev, blk);
    }
    return rc;
}

/*
 * The names a last name's removal waits for. The removal reaches the device
 * before its call returns, and a new name else waits in the cache half a
 * minute, so that a power cut left neither a file copied and removed nor its
 * copy, and after a `git gc` neither the branch's file nor the packed one it
 * went to. So every name given before that is the only one the medium could
 * find a file's bytes by goes first, with its path, its inode and the bytes
 * written to the file so far (`names_commit`). So does every file closed since
 * the last such removal, since bytes may follow a name that is there already
 * (`ext2_closed_note`). Linux's ext4 keeps the names in this order by its
 * journal, and leaves the bytes for later.
 *
 * Such a name is a symbolic link's, or a regular file's that has no other name
 * known to be on the medium (`name_only`): its first, and each more until
 * `names_commit` has put those before it there. The name of a directory, a
 * socket, a pipe or a device node keeps no bytes and waits for the flusher,
 * but for the directories on the path of a name that does. So does a second
 * name of a file whose first is on the medium: `links_commit` writes it before
 * the first may go.
 */

/** Whether the removal of the last name of `n`, whose lock the caller holds,
 * takes bytes from the medium: it is a symbolic link, or a regular file but for
 * an empty one the medium cannot hold bytes of either, made in this node's life
 * and never written, or read from an inode the device has as it is. */
static int name_keeps_bytes(struct ext2_mount *em, const struct ext2_node *n)
{
    uint32_t type = n->mode & S_IFMT_;

    if (type != S_IFREG_) {
        return type == S_IFLNK_;
    }
    return n->size != 0 || n->data_changes > 1 ||
           (!n->made_here &&
            bcache_dirtied(em->dev, ext2_inode_offset(em, n->ino) >> BCACHE_BLOCK_SHIFT) != 0);
}

/**
 * Note the name of `n` just written in directory `d`, in the cache blocks
 * `blk` to `end`, when a later removal of a file's last name is to wait for it
 * (`names_commit`): in those blocks and in each that names a directory of its
 * path the medium may lack (`bcache_entry_only`), up to the first with the note
 * already, since the path above that one had it before. While the medium may
 * lack a name of a file whose node has left memory, every file counts as that
 * one. The caller holds the locks of `d` and `n`, and a mount that writes back.
 */
static void name_only(struct ext2_mount *em, const struct ext2_node *d, struct ext2_node *n,
                      uint64_t blk, uint64_t end)
{
    uint32_t type = n->mode & S_IFMT_, ino = d->ino, flags;
    int depth, noted, first = n->nlink == 1;

    if (type != S_IFREG_ && type != S_IFLNK_) {
        return;
    }
    flags = spin_lock_irqsave(&em->newdir_lock);
    noted = !first && type == S_IFREG_ && n->named_at <= em->only_sure &&
            em->only_lost <= em->only_sure;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    if (noted) {
        return;
    }
    n->made_here |= first;
    n->named_at = bcache_marks();
    for (; blk <= end; blk++) {
        noted = bcache_entry_only(em->dev, blk);
    }
    for (depth = 0; !noted && depth < PATH_DEPTH; depth++) {
        const struct ext2_newdir *e;

        flags = spin_lock_irqsave(&em->newdir_lock);
        e = *newdir_link(em, ino);
        blk = e ? e->blk : 0;
        ino = e ? e->dir : 0;
        spin_unlock_irqrestore(&em->newdir_lock, flags);
        if (ino == 0) {
            break;
        }
        noted = bcache_entry_only(em->dev, blk);
    }
    name_mark(em, &em->only_at);
    vfs_given(em->mnt);
}

/** Note that node `n` leaves memory, and with it the mark of its file's names,
 * none of which the medium may have yet (`name_only`). */
void ext2_name_lost(struct ext2_mount *em, const struct ext2_node *n)
{
    if (n->named_at != 0 && !n->unlinked && (n->mode & S_IFMT_) == S_IFREG_) {
        uint32_t flags = spin_lock_irqsave(&em->newdir_lock);

        if (n->named_at > em->only_sure && n->named_at > em->only_lost) {
            em->only_lost = n->named_at;
        }
        spin_unlock_irqrestore(&em->newdir_lock, flags);
    }
}

/**
 * List file `n`, which a description is letting go, for the next removal of a
 * name (`names_commit`), when its bytes have changed since the last close that
 * listed it and no `fsync` has covered them. The batch holds none of them any
 * more (`ext2_writeback_close`). The fields are read without the file's lock:
 * a write that races the close belongs to another description, whose own close
 * lists the file, unless this one already has, with that write. A removal on
 * another volume is to wait for the file too (`vfs_given`), by a program of
 * this close's session, whoever listed it.
 */
void ext2_closed_note(struct ext2_mount *em, struct ext2_node *n)
{
    uint32_t changes = n->data_changes;
    struct ext2_closed *e = 0;
    uint64_t at;
    uint32_t flags;
    int i;

    if (ext2_em_strict(em) || (n->mode & S_IFMT_) != S_IFREG_ || n->unlinked ||
        changes == n->data_synced) {
        return;
    }
    if (changes == n->data_closed) {
        vfs_given(em->mnt);
        return;
    }
    at = bcache_marks();
    flags = spin_lock_irqsave(&em->newdir_lock);
    for (i = 0; i < EXT2_CLOSED && (!e || em->closed[i].ino != 0); i++) {
        if (em->closed[i].ino == n->ino || (!e && em->closed[i].ino == 0)) {
            e = &em->closed[i];
        }
    }
    if (e) {
        e->ino = n->ino;
        e->at = at;
    } else {
        em->closed_over = at;
    }
    n->data_closed = changes; /* listed by now, for another close that reads it */
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    vfs_given(em->mnt);
}

/** Copy the files listed with bytes the medium may lack to `list`, of
 * EXT2_CLOSED, and the mark of the last that had no place to `*over`. Whether
 * there is one. */
static int closed_look(struct ext2_mount *em, struct ext2_closed *list, uint64_t *over)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    int i, any;

    k_memcpy(list, em->closed, sizeof(em->closed));
    *over = em->closed_over;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    any = *over != 0;
    for (i = 0; i < EXT2_CLOSED; i++) {
        any |= list[i].ino != 0;
    }
    return any;
}

/** Take the files `closed_look` gave, now on the medium, off the list, but for
 * one closed again since. */
static void closed_forget(struct ext2_mount *em, const struct ext2_closed *list, uint64_t over)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    int i;

    for (i = 0; i < EXT2_CLOSED; i++) {
        if (em->closed[i].ino == list[i].ino && em->closed[i].at == list[i].at) {
            em->closed[i].ino = 0;
        }
    }
    if (em->closed_over == over) {
        em->closed_over = 0;
    }
    spin_unlock_irqrestore(&em->newdir_lock, flags);
}

/**
 * Write to the device what file `ino` left dirty at its last close: its part
 * of its inode's table block, with the bitmaps and the new blocks that part
 * names before it, then the bytes it changed or added inside a block it had,
 * which no inode waits for. No lock of the file is held: a write that races
 * this lands on either side. The caller flushes. 0; 1 when the part cannot go
 * alone (`bcache_sync_slot`) and the caller writes the whole device; or
 * -errno.
 */
static int closed_write(struct ext2_mount *em, uint32_t ino)
{
    int rc = bcache_sync_slot(em->dev, ext2_inode_offset(em, ino) >> BCACHE_BLOCK_SHIFT, ino);

    return rc != 0 ? rc : bcache_sync_owned(em->dev, ino);
}

/** Write to the device the files `closed_look` gave but `ino`, each alone, or
 * the whole device as a sync does when one had no place in the list or cannot
 * go alone. The caller flushes. 0, or -errno. */
static int closed_commit(struct ext2_mount *em, const struct ext2_closed *list, uint64_t over,
                         uint32_t ino)
{
    int i, rc = over != 0;

    for (i = 0; rc == 0 && i < EXT2_CLOSED; i++) {
        if (list[i].ino != 0 && list[i].ino != ino) {
            rc = closed_write(em, list[i].ino);
        }
    }
    return rc == 1 ? bcache_sync(em->dev) : rc;
}

/**
 * Put on the medium what the removal of the last name of file `ino` waits for:
 * the files closed since the last such removal, with their bytes
 * (`ext2_closed_note`), and the names given so far (`name_only`), but for
 * those in the cache block `blk` of the removal itself, which go with it in
 * one write. Nothing once the medium has them. The caller holds the lock of
 * the directory `blk` is of, so that nobody else changes the block, and no
 * buffer. 0, or -errno.
 */
static int names_commit(struct ext2_mount *em, uint64_t blk, uint32_t ino)
{
    struct ext2_closed list[EXT2_CLOSED];
    uint64_t over, upto;
    int closed = closed_look(em, list, &over);
    int clean, done, rc = 0;
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);

    upto = em->only_at;
    done = upto <= em->only_sure || (upto <= em->only_done && em->only_but == blk);
    spin_unlock_irqrestore(&em->newdir_lock, flags);
    if (done && !closed) {
        return 0;
    }
    clean = bcache_dirtied(em->dev, blk) == 0;
    if (closed || bcache_only_pending(em->dev, upto, blk)) {
        rc = ext2_writeback_drain(em);
        rc = rc == 0 && closed ? closed_commit(em, list, over, ino) : rc;
        rc = rc != 0 ? rc : bcache_sync_only(em->dev, upto, blk); /* which flushes */
    }
    if (rc == 0) {
        closed_forget(em, list, over);
        flags = spin_lock_irqsave(&em->newdir_lock);
        if (clean && upto > em->only_sure) {
            em->only_sure = upto;
        }
        em->only_done = upto;
        em->only_but = blk;
        spin_unlock_irqrestore(&em->newdir_lock, flags);
    }
    return rc;
}

/** The `give` of `vfs_ops`: what a removal of a last name on this mount would
 * wait for, the names given and the files closed so far (`names_commit`), but
 * for the names in no block of the removal's own. */
int ext2_give(struct vfs_mount *mnt)
{
    return names_commit(ext2_em_of(mnt), ~(uint64_t)0, 0);
}

/**
 * Note in directory `d` the entry just written there for `n`, bytes
 * [off, off + len) of the volume, when the entry is the only name of a new
 * inode, kept back (DIR_BACK), in one cache block that holds one block of
 * the volume alone, on a mount that writes back: `n` among the last
 * EXT2_NAMED such entries, with their cache block and the count of marks at
 * which it last went dirty (`bcache_dirtied`). An entry in another block,
 * or after a write or an image of the block, which give it a new count,
 * starts the notes again. Any other entry clears them, so that no entry of
 * `d` names a noted inode but its noted one: `n` had no name before it,
 * and any later name in `d` would have cleared the note. A rename's new
 * name in the same directory (DIR_MOVE) leaves them, since the removal of
 * the old name that follows in the same call consumes or clears them
 * (`name_unwritten`); an entry naming a noted inode in its noted block,
 * which keeps its count, went in after the note and so is not on the
 * device either. See `name_unwritten`. The caller holds the directory's
 * lock, which alone dirties the block.
 */
static void name_note(struct ext2_mount *em, struct ext2_node *d, const struct ext2_node *n,
                      uint64_t off, uint32_t len, int how)
{
    uint64_t blk = off >> BCACHE_BLOCK_SHIFT;
    uint64_t dirtied;
    int i;

    if (how == DIR_MOVE) {
        return;
    }
    if (how != DIR_BACK || n->nlink != 1 || ext2_em_strict(em) ||
        em->block_size != BCACHE_BLOCK_BYTES || (off + len - 1) >> BCACHE_BLOCK_SHIFT != blk) {
        d->named_dirtied = 0;
        return;
    }
    dirtied = bcache_dirtied(em->dev, blk);
    if (dirtied == 0 || d->named_dirtied != dirtied || d->named_blk != (uint32_t)blk) {
        k_memset(d->named_ino, 0, sizeof(d->named_ino));
        d->named_blk = (uint32_t)blk;
        d->named_dirtied = dirtied;
    }
    for (i = 0; i < EXT2_NAMED - 1 && d->named_ino[i] != 0; i++) {
    }
    k_memmove(d->named_ino + 1, d->named_ino, (uint32_t)i * sizeof(d->named_ino[0]));
    d->named_ino[0] = n->ino;
}

/**
 * Whether the removal just made from directory `d`, in the cache block of
 * byte `off` of the volume, of the entry that names `gone` may stay in the
 * cache: `d`'s notes tell of that name (`name_note`), and the block keeps
 * the count of marks it had when the names went in, so neither a write nor
 * an image of it (`bcache_change`, which gives the block a new count) has
 * taken the name since, and the device has never had it. The caller passes
 * the node only when this was its one name before the operation: an unlink's
 * inode then has no name on the device, so its count may fall and it may go
 * without a write first; a rename over a file has written the new name
 * there already; and a rename to a free name of the same directory put the
 * new name in this block, which the device has not had since the old name
 * went in, so that neither name is there. The block goes with the next
 * write-back, as a create's entry does. The note serves once, and a removal
 * of a name not noted, or of one whose node is NULL, clears them all. NULL
 * for `gone` is no. The caller holds the directory's lock and `gone`'s.
 */
static int name_unwritten(struct ext2_mount *em, struct ext2_node *d, const struct ext2_node *gone,
                          uint64_t off)
{
    uint64_t dirtied = d->named_dirtied;
    int i;

    for (i = 0; gone != 0 && dirtied != 0 && i < EXT2_NAMED && d->named_ino[i] != gone->ino; i++) {
    }
    if (gone == 0 || dirtied == 0 || i == EXT2_NAMED) {
        d->named_dirtied = 0;
        return 0;
    }
    d->named_ino[i] = 0;
    return d->named_blk == off >> BCACHE_BLOCK_SHIFT &&
           bcache_dirtied(em->dev, d->named_blk) == dirtied;
}

/** Whether `name_unwritten` may answer yes for the removal of a name of `n`
 * from `d`, with the notes left as they are: a write of the block between
 * this look and the removal has it answer no. */
static int name_noted(struct ext2_mount *em, const struct ext2_node *d, const struct ext2_node *n)
{
    int i;

    for (i = 0; i < EXT2_NAMED && d->named_ino[i] != n->ino; i++) {
    }
    return i < EXT2_NAMED && d->named_dirtied != 0 &&
           bcache_dirtied(em->dev, d->named_blk) == d->named_dirtied;
}

/** The `removal_takes` of `vfs_ops`: whether the name of file `node` in
 * directory `dir`, both locked, is its last, and its removal takes bytes the
 * device may have. A file made and removed in turn takes none. */
int ext2_removal_takes(struct vfs_mount *mnt, void *dir, void *node)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    const struct ext2_node *n = node;

    return n->nlink == 1 && name_keeps_bytes(em, n) && !name_noted(em, dir ? dir : mnt->root, n);
}

/**
 * Whether the free of `n`, a file or a directory about to lose its last name,
 * may follow the removal of that name in the cache: what it changes is then
 * its part of the inode table, which takes the operation's orders, and the
 * bitmaps and descriptors, which go after that part (`bit_turn`), so nothing
 * gives its inode or a block of it to another file before the name is off the
 * medium. A pointer block and an attribute block take no order, so a file
 * with either has the removal written at its call.
 */
static int free_follows(const struct ext2_mount *em, const struct ext2_node *n)
{
    if (ext2_em_strict(em) || n->file_acl != 0) {
        return 0;
    }
    return ext2_fast_link(em, n) || (n->block[EXT2_NDIR] == 0 && n->block[EXT2_NDIR + 1] == 0 &&
                                     n->block[EXT2_NDIR + 2] == 0);
}

/**
 * Keep the change of bytes [off, off + len) of the volume, an entry just
 * written that names `n`, as `how` says (`dir_commit`), and on a mount that
 * writes back list its block among those `n`'s next `fsync` writes
 * (`ext2_node_share`), so that the `fsync` puts the name on the device, as
 * Linux's ext2 does before the name's call returns (`ext2_handle_dirsync`
 * from `ext2_add_link`, fs/ext2/dir.c:440-447 and 557 in Linux 6.12.115).
 * The entry waits in the cache for `n`'s table block, and the `fsync`
 * writes the blocks that wait for it (`bcache_sync_waiting`), but a table
 * block written before the change, by the flusher or by an order the cache
 * had no room for, leaves the entry no wait to be found by; the list finds
 * it either way, and a list that overflows makes the `fsync` write the
 * whole device. 0, or as `dir_commit`.
 */
static int name_commit(struct ext2_mount *em, struct ext2_node *d, struct ext2_node *n,
                       uint64_t off, uint32_t len, int how)
{
    uint64_t blk = off >> BCACHE_BLOCK_SHIFT;
    uint64_t end = (off + len - 1) >> BCACHE_BLOCK_SHIFT;
    int rc;

    if (!ext2_em_strict(em)) {
        for (; blk <= end; blk++) {
            ext2_node_share(em, n, (uint32_t)blk);
        }
    }
    rc = dir_commit(em, off, len, how == DIR_MOVE ? DIR_BACK : how);
    if (how != DIR_BACK) {
        bcache_entry_waited(em->dev, end);
    }
    name_note(em, d, n, off, len, rc == 0 ? how : DIR_NOW);
    if (!ext2_em_strict(em)) {
        name_only(em, d, n, off >> BCACHE_BLOCK_SHIFT, end);
    }
    if (rc == 0 && (n->mode & S_IFMT_) == S_IFDIR_) {
        newdir_named(em, n->ino, d->ino, off >> BCACHE_BLOCK_SHIFT);
    }
    return rc;
}

/**
 * Order after inode `n`'s part of the table block that holds it, which the
 * caller has just stored, the steps of the operation that depend on it, on
 * a mount that writes back (`inode_order`), as Linux's `ext2_handle_dirsync`
 * follows a directory's pages with `sync_inode_metadata` (fs/ext2/dir.c:
 * 440-447 in Linux 6.12.115): a grown directory's new pointer, size and
 * `i_blocks` before a name in the new block, a cleared index flag before
 * the entries change, a new inode before the entry that names it, so that
 * no stop leaves an entry naming a zeroed inode, and a count raised for a
 * new name, a link's, a rename's or a new directory's parent's, before the
 * name, so that a stop leaves a count above the names and never below,
 * which a later removal of a name would take to 0 while another still
 * names the inode. The cache writes the table block after the dirty blocks
 * it may name (`bcache_sync_last`, `table_names`): the shared blocks
 * dirtied before its last mark that are no `after` and no directory's
 * entries, such as bitmaps, descriptors and pointer blocks, and the blocks
 * of a regular file beside it in the table block that allocated or freed
 * since its last write; and those changes wait for it in turn. The order
 * is on `n`'s part alone, so a step after it waits for the blocks `n`
 * names and the shared ones, and not for those of a file beside it, whose
 * part a write for the step may leave as the device holds it
 * (`bcache_sync_slot`). A strict mount wrote the inode through already.
 *
 * A file the file-write batch holds was not stored into the table block
 * (`ext2_writeback_keeps`), so the batch is drained first, which encodes the
 * node as memory has it into the block, its raised count among it, and puts
 * the blocks the batch's pointers name in the cache before the block. Else a
 * link of a file with a buffered write and an open description would order
 * the name after the old count, and a stop between would leave two names
 * and a count of one. The caller holds `n`'s lock, under which alone `n`
 * joins the batch, so it stays out of it until the order is kept. 0;
 * -EROFS without a write once a write on the device has failed; the
 * drain's -errno; or a write's, with the block still dirty.
 */
static int inode_commit(struct ext2_mount *em, const struct ext2_node *n)
{
    int rc;

    if (ext2_em_strict(em)) {
        return 0;
    }
    if (em->dev->flags & BLOCK_WRITE_FAILED) {
        return -EROFS;
    }
    if (ext2_writeback_holds(em, n)) {
        rc = ext2_writeback_drain(em);
        if (rc != 0) {
            return rc;
        }
    }
    return inode_order(em, n->ino);
}

/**
 * Write the new block at byte `off` of the volume, a directory's or a
 * symlink's target's, zeroed, with `head`, its first `len` bytes, over the
 * zeros, and on a mount that writes back keep it before what names it, as
 * `how` says (`dir_commit`): DIR_ORDER when the inode names it, whose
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
static int shared_block_new(struct ext2_mount *em, uint64_t off, const void *head, uint32_t len,
                            int how)
{
    int rc = ext2_write_bytes(em, off, 0, em->block_size, 0);

    if (rc == 0) {
        rc = ext2_write_bytes(em, off, head, len, WRITE_THROUGH | WRITE_KIND(READ_DATA));
    }
    if (rc == 0) {
        rc = dir_commit(em, off, em->block_size, how);
    }
    return rc;
}

/**
 * Note that the directory block at byte `off` of the volume, which
 * `shared_block_new` has just made, holds no name, so that the removal of one
 * put in before its first write is known to take nothing from the device
 * (`dir_remove_new`). `.` and `..` are no names here: no unlink removes them.
 * A cache block of several blocks of the volume gets no note.
 */
static void dir_block_note(struct ext2_mount *em, uint64_t off)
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
 * (`inode_commit`). Every change of a directory's entries comes here first, so
 * a fenced directory (`d->fenced`), whose blocks cannot be trusted, is -EIO
 * here before any entry is written. 0, or -errno, with the entries untouched.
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
static int dir_settle(struct ext2_mount *em, struct ext2_node *d)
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
        rc = inode_commit(em, d);
    }
    if (rc != 0) {
        EXT2_NODE_SET(d, flags, d->flags | (indexed ? EXT2_INDEX_FL : 0));
        return rc;
    }
    return 0;
}

/**
 * Keep before an entry of directory `d` that is about to name `n` what it
 * depends on: `d`'s inode (`dir_settle`) and, on a mount that writes back,
 * `n`'s, stored first when it has changed past its last store
 * (`inode_commit`), so that no stop leaves the name on a zeroed inode or on
 * one with a count below its names. Both writers of a name come here before
 * they change the entry, `dir_add` and `dir_replace`, whatever the
 * operation: a new inode may wait in the cache still when a later operation
 * gives it another name, as a directory made and then renamed does, whose
 * rename changes nothing in its inode. The caller holds both locks. 0, or
 * -errno with the entries untouched.
 */
static int name_settle(struct ext2_mount *em, struct ext2_node *d, struct ext2_node *n)
{
    int rc = dir_settle(em, d);

    if (rc == 0 && n->unstored) {
        rc = ext2_inode_store(em, n);
    }
    return rc == 0 ? inode_commit(em, n) : rc;
}

/**
 * Add `name` naming node `n` of file type `ftype` to directory `d` in a new
 * block at its end, for `dir_add`, which found no room:
 * the block allocated and written with one empty entry spanning it
 * (`shared_block_new`), chained with `i_blocks` and covered by the size in one
 * store of the inode, and the entry written last. On a mount that writes back
 * the entry waits in the cache for the inode (`dir_settle`), and what the
 * caller's next step orders after the entry waits for both, so that a name
 * that step depends on, such as a rename's new one before the old goes, is
 * reachable on the device when it is; `how` keeps the entry as `dir_commit`
 * says. A failure there
 * leaves an empty block and no name, so that a caller that frees the inode it
 * would have named frees one with no name, and leaves the directory marked
 * (`ext2_node_dirty`), so that the next change of its entries, which may put
 * a name in that block, stores and writes the inode first. On a mount that
 * writes back the order on the empty block ends with the call, so the
 * directory keeps the block (`growth_block`) and its next store of the
 * inode, by whichever path, writes the block and flushes the disk first. A
 * failure before the size, of the block's write or of `ext2_map_alloc`'s
 * store of a new indirect block, leaves the pointer in memory past the
 * size, where no entry is looked for, with `i_blocks` raised under the mark
 * its change set (`ext2_node_blocks_add`), and the next growth maps the
 * same block and writes it again. Linux writes the inode after the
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
    rc = shared_block_new(em, off, head, 8, index < EXT2_NDIR ? DIR_ORDER : DIR_NOW);
    if (rc != 0) {
        return rc;
    }
    dir_block_note(em, off);
    ext2_node_size_set(d, d->size + em->block_size);
    ext2_stamp(d, T_MTIME | T_CTIME);
    rc = dir_settle(em, d);
    if (rc != 0) {
        if (!ext2_em_strict(em)) {
            d->growth_block = b;
        }
        return rc;
    }
    d->add_from = index << em->block_shift;
    (void)dir_hints(em, d);
    dir_forget(em, d, d->add_from);
    rc = removal_order(em, d, off);
    if (rc == 0) {
        rc = dirent_write(em, off, n->ino, em->block_size, name, name_len, ftype);
    }
    return rc == 0 ? name_commit(em, d, n, off, dirent_len(name_len), how) : rc;
}

/** The byte of the volume of byte `at` of directory `d` into `*off`, for an
 * entry about to be written there, after the removals kept back from `d`
 * (`removal_order`). 0, or -errno. */
static int entry_place(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint64_t *off)
{
    int rc = dir_block_at(em, d, at, off);

    return rc == 0 ? removal_order(em, d, *off) : rc;
}

/**
 * Add `name` naming node `n`, whose mode is set, to directory `d`: in the
 * entry `room` that `dir_find_room` found for it, whole when it is empty and
 * else split; or, when it found none, in a new block (`dir_grow`). With `room`
 * NULL the place is looked for here, for a rename, which may have removed an
 * entry of `d` since its search for the name. The entry itself is the last
 * write, and on a mount that writes back is kept as `how` says and listed for
 * `n`'s `fsync` (`name_commit`). 0,
 * -ENOENT for a removed directory, -ENAMETOOLONG, -EFBIG for a directory
 * that would pass 4 GiB less a block, -ENOSPC, decided before any block is
 * taken for the block and the pointer blocks its index can need, or -errno.
 */
static int dir_add(struct ext2_mount *em, struct ext2_node *d, const char *name,
                   struct ext2_node *n, int how, const struct ext2_room *room)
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
    rc = name_settle(em, d, n);
    if (rc != 0) {
        return rc;
    }
    dir_changed(d);
    if (!room) {
        rc = dir_find_room(em, d, NULL, name_len, &here);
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
        used = dirent_encode(entry, n->ino, dirent_room(sc), name, name_len,
                             (em->incompat & EXT2_INCOMPAT_FILETYPE) ? ftype : 0);
        rc = dirent_split(em, off, sc, entry, used);
    }
    return rc == 0 ? name_commit(em, d, n, off, sc->rec_len, how) : rc;
}

/**
 * Remove the entry `sc` at byte `at` of `d`, as `dir_remove_at` does, in the
 * cache alone, when it stands in a block the device has had no name in
 * (`ext2_write_unnamed`). The device then holds after each later write what
 * it would hold had the name never been made, so the removal waits for
 * nothing and nothing waits for it: neither the other names of the file, one
 * of which the device has or has not as before, nor the file's count, which
 * may fall at once. No change of another block waits for a name in that
 * block (`name_commit`, `path_commit`), so none reaches the device on the
 * strength of the one removed. `gone` is as for `dir_remove_at`. 0; 1 with
 * nothing removed, for `dir_remove_at`, after `links_commit` for a file; or
 * -errno.
 */
static int dir_remove_new(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint32_t prev_at,
                          const struct ext2_scan *sc, struct ext2_node *gone)
{
    int first = at % em->block_size == 0;
    uint8_t raw[4] = {0, 0, 0, 0};
    uint32_t cursor = prev_at, len = first ? 4 : 2, room = sc->rec_len;
    struct ext2_scan ps;
    uint64_t off;
    int rc;

    if (dir_block_at(em, d, first ? at : prev_at, &off) != 0 ||
        !bcache_entry_noted(em->dev, off >> BCACHE_BLOCK_SHIFT)) {
        return 1;
    }
    if (!first) {
        if (dir_scan(em, d, &cursor, &ps) <= 0) {
            return 1;
        }
        LE16_PUT(raw, ps.rec_len + sc->rec_len);
        room += dirent_room(&ps);
        off += 4;
    }
    rc = dir_settle(em, d);
    if (rc != 0) {
        return rc;
    }
    dir_changed(d);
    rc = ext2_write_unnamed(em, off, raw, len, 0);
    if (rc != 0) {
        return rc;
    }
    dir_hint_removed(em, d, at, room);
    (void)name_unwritten(em, d, gone, off);
    return dir_commit(em, off, len, DIR_BACK);
}

/* What takes an entry out of a directory: the `len` bytes `raw` at byte `off`
 * of the volume, which leave `room` bytes for a name there. */
struct ext2_removal {
    uint64_t off;
    uint32_t len, room;
    uint8_t raw[4];
};

/** Make directory `d` ready for the removal of the entry `sc` at its byte
 * `at`, whose predecessor in its block is at `prev_at`, and give in `*r` what
 * makes it: the first in its block has its inode cleared, and any other is
 * merged into its predecessor's record. 0, or -errno. */
static int removal_ready(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint32_t prev_at,
                         const struct ext2_scan *sc, struct ext2_removal *r)
{
    int first = at % em->block_size == 0;
    uint32_t cursor = prev_at;
    struct ext2_scan ps;
    int rc = dir_settle(em, d);

    if (rc != 0) {
        return rc;
    }
    dir_changed(d);
    k_memset(r->raw, 0, sizeof(r->raw));
    r->len = first ? 4 : 2;
    r->room = sc->rec_len;
    if (!first) {
        rc = dir_scan(em, d, &cursor, &ps);
        if (rc <= 0) {
            return rc < 0 ? rc : dir_damaged(em, d->ino, "an entry's predecessor is gone");
        }
        LE16_PUT(r->raw, ps.rec_len + sc->rec_len);
        r->room += dirent_room(&ps);
    }
    rc = dir_block_at(em, d, first ? at : prev_at, &r->off);
    r->off += first ? 0 : 4;
    return rc;
}

/** Write the removal `r` of the entry at byte `at` of `d`, with WRITE_THROUGH.
 * 0, or -errno. */
static int removal_write(struct ext2_mount *em, struct ext2_node *d, uint32_t at,
                         const struct ext2_removal *r)
{
    dir_hint_removed(em, d, at, r->room);
    return ext2_write_bytes(em, r->off, r->raw, r->len, WRITE_THROUGH | WRITE_KIND(READ_DATA));
}

/** Put on the medium what the removal `r` of the last name of `gone` waits for
 * (`names_commit`), or nothing for a NULL `gone`, a file that keeps another
 * name or one without bytes. 0, or -errno. */
static int removal_first(struct ext2_mount *em, const struct ext2_node *gone,
                         const struct ext2_removal *r)
{
    if (!gone || gone->nlink != 1 || !name_keeps_bytes(em, gone)) {
        return 0;
    }
    return names_commit(em, r->off >> BCACHE_BLOCK_SHIFT, gone->ino);
}

/**
 * Remove the entry `sc` at byte `at` of `d`, whose predecessor in its block is
 * at `prev_at` (`removal_ready`), kept in the cache when `name_unwritten`
 * proves the device never had it. `gone` is the node if this was its only name
 * before the operation, or NULL to require the removal on the device. An
 * unlink's, with a count of 1 still, whose name the device may have, goes
 * after the names it waits for (`removal_first`), and in the cache only when
 * no write of the block came since `name_noted` answered. 0, or -errno.
 */
static int dir_remove_at(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint32_t prev_at,
                         const struct ext2_scan *sc, struct ext2_node *gone)
{
    struct ext2_removal r;
    int rc = removal_ready(em, d, at, prev_at, sc, &r);

    if (rc != 0) {
        return rc;
    }
    rc = 1;
    if (gone && gone->nlink == 1 && name_noted(em, d, gone)) {
        rc = ext2_write_unnamed(em, r.off, r.raw, r.len, d->named_dirtied);
        if (rc == 0) {
            dir_hint_removed(em, d, at, r.room);
        }
    }
    if (rc == 1) {
        rc = removal_first(em, gone, &r);
        rc = rc == 0 ? removal_write(em, d, at, &r) : rc;
    }

    if (rc != 0) {
        return rc;
    }
    return dir_commit(em, r.off, r.len, name_unwritten(em, d, gone, r.off) ? DIR_BACK : DIR_NOW);
}

/** Remove an entry as `dir_remove_at` does that names a file with other
 * names, or one whose free may follow (`free_follows`), after what the removal
 * of a last name waits for (`removal_first`), and keep the removal back in the
 * cache, with the operation's later changes ordered after it (`removal_keep`),
 * or write it at once without memory for that. 0, or -errno. */
static int dir_remove_kept(struct ext2_mount *em, struct ext2_node *d, uint32_t at,
                           uint32_t prev_at, const struct ext2_scan *sc,
                           const struct ext2_node *gone)
{
    struct ext2_removal r;
    int rc = removal_ready(em, d, at, prev_at, sc, &r);
    int kept;

    rc = rc == 0 ? removal_first(em, gone, &r) : rc;
    kept = rc == 0 ? removal_keep(em, d, r.off >> BCACHE_BLOCK_SHIFT) : rc;
    if (kept < 0) {
        return kept;
    }
    rc = removal_write(em, d, at, &r);
    if (rc == 0) {
        (void)name_unwritten(em, d, 0, r.off);
        rc = dir_commit(em, r.off, r.len, kept ? DIR_ORDER : DIR_NOW);
    }
    if (kept) {
        removal_kept(em, d);
    }
    return rc;
}

/**
 * Put every older change on the medium, of whatever file, before a rename
 * over a file writes the name of `n`, whose bytes no `fsync` has put there:
 * the batch drained, the device's dirty buffers written and the disk's cache
 * flushed, as `sync` does, which counts as `n`'s own `fsync`. `git commit`
 * syncs neither the commit nor the branch it then renames over the old one,
 * and a power cut within the half minute that the rest waited in memory left
 * the branch naming a commit the disk did not have. The flush covers the
 * raised count of `n`, so the entry needs none of its own. The writes go
 * under the rename's locks, as all of a strict mount do, whose drained batch
 * leaves nothing older behind. 0, or -errno.
 */
static int older_commit(struct ext2_mount *em, struct ext2_node *n)
{
    int rc = ext2_writeback_drain(em);

    if (rc == 0 && !ext2_em_strict(em)) {
        rc = bcache_sync(em->dev);
        rc = rc != 0 ? rc : bcache_flush(em->dev);
    }
    if (rc == 0) {
        n->data_synced = n->data_changes;
    }
    return rc;
}

/**
 * Point the entry `sc` at byte `at` of `d` at node `n` in place of the inode
 * it names, for a rename over a file: the inode number and the file type, 0
 * on a volume without the filetype feature, go in one write of the entry's
 * 8-byte header, as Linux's `ext2_set_link` sets both and commits them as
 * one chunk (fs/ext2/dir.c:463-465 in Linux 6.12.115), so that no stop on a
 * strict mount leaves the entry naming `n` with the old type, which e2fsck
 * calls a fault when a link is renamed over a regular file. The name and the
 * record's length stay, and so the block's summary holds. On a mount that
 * writes back the entry waits for `n`'s inode (`name_settle`) and is on the
 * device when the call returns, before the old inode loses its count. It is so
 * there ahead of every older change still in memory, and those go first when
 * `n` has changes of its own that no `fsync` covered (`older_commit`). A
 * program that synced `n`, as an editor does, has said what its name depends
 * on, and waits for nothing else. The caller holds the locks of `d` and `n`.
 * 0, or -errno, with the entry as it was when an older change could not be
 * written.
 */
static int dir_replace(struct ext2_mount *em, struct ext2_node *d, uint32_t at,
                       const struct ext2_scan *sc, struct ext2_node *n)
{
    uint64_t off;
    uint8_t raw[8];
    int rc = dir_block_at(em, d, at, &off);

    if (rc == 0) {
        rc = name_settle(em, d, n);
    }
    if (rc == 0 && n->data_changes != n->data_synced) {
        rc = older_commit(em, n);
    }
    if (rc != 0) {
        return rc;
    }
    dir_changed(d);
    LE32_PUT(raw, n->ino);
    LE16_PUT(raw + 4, sc->rec_len);
    raw[6] = (uint8_t)sc->name_len;
    raw[7] = (em->incompat & EXT2_INCOMPAT_FILETYPE) ? (uint8_t)ext2_ftype_of(n->mode) : 0;
    rc = ext2_write_bytes(em, off, raw, 8, WRITE_THROUGH | WRITE_KIND(READ_DATA));
    rc = rc == 0 ? dir_commit(em, off, 8, DIR_NOW) : rc;
    if (rc == 0 && !ext2_em_strict(em)) {
        name_only(em, d, n, off >> BCACHE_BLOCK_SHIFT, off >> BCACHE_BLOCK_SHIFT);
    }
    return rc;
}

/** Whether directory `d` has nothing but `.` and `..`, into `*empty`; 0, or
 * -EIO. */
static int dir_is_empty(struct ext2_mount *em, const struct ext2_node *d, int *empty)
{
    uint32_t cursor = 0;
    struct ext2_scan sc;

    *empty = 1;
    for (;;) {
        int got = dir_scan(em, d, &cursor, &sc);

        if (got < 0) {
            return got;
        }
        if (got == 0) {
            return 0;
        }
        if (sc.ino != 0 && !names_equal(sc.name, ".") && !names_equal(sc.name, "..")) {
            *empty = 0;
            return 0;
        }
    }
}

/** Make the `..` entry of directory `d` name `parent`, with WRITE_THROUGH; 0,
 * -EIO for a directory without one, which is damage (`dir_damaged`), or
 * -errno. */
static int dir_set_dotdot(struct ext2_mount *em, struct ext2_node *d, uint32_t parent)
{
    uint32_t cursor = 0;
    struct ext2_scan sc;
    uint8_t raw[4];
    uint64_t off;
    int rc;

    for (;;) {
        uint32_t here = cursor;
        int got = dir_scan(em, d, &cursor, &sc);

        if (got <= 0) {
            return got < 0 ? got : dir_damaged(em, d->ino, "it has no '..'");
        }
        if (sc.ino != 0 && names_equal(sc.name, "..")) {
            rc = dir_block_at(em, d, here, &off);
            if (rc == 0) {
                rc = dir_settle(em, d);
            }
            if (rc != 0) {
                return rc;
            }
            dir_changed(d);
            dir_forget(em, d, here);
            LE32_PUT(raw, parent);
            rc = ext2_write_bytes(em, off, raw, 4, WRITE_THROUGH | WRITE_KIND(READ_DATA));
            return rc == 0 ? dir_commit(em, off, 4, DIR_ORDER) : rc;
        }
    }
}

/**
 * Whether directory inode `ino` is `ancestor` or below it, into `*below`,
 * by the `..` entries from `ino` up to the root: 0, -ELOOP past PATH_DEPTH
 * levels, -EIO for a directory without `..` or for a freed inode one names,
 * which are damage (`dir_damaged`, `ext2_stale`), or -errno.
 *
 * The caller holds the mount's rename lock, under which no directory
 * changes its parent, and may hold the locks of directories on the way;
 * so the walk reads copies of the inodes and takes no node lock, since one
 * of an ancestor would come after its descendant's, and no big lock. Each
 * read of an inode or of an entry's head copies from the block's buffer
 * while it holds it, or from the batch's image under the batch's spinlock
 * (`ext2_read_bytes`), as each write through the cache copies into both
 * while it holds the buffer (`ext2_write_owned`); so a `..` read while
 * another call adds or removes a name beside it, under that directory's
 * lock alone, is whole, its record length before the change or after.
 */
static int is_below(struct ext2_mount *em, uint32_t ino, uint32_t ancestor, int *below)
{
    int depth;

    *below = 0;
    for (depth = 0; depth < PATH_DEPTH; depth++) {
        struct ext2_node cur;
        struct ext2_scan sc;
        uint32_t cursor = 0;
        int rc;

        if (ino == ancestor) {
            *below = 1;
            return 0;
        }
        if (ino == EXT2_ROOT_INO) {
            return 0;
        }
        rc = ext2_inode_load(em, ino, &cur);
        if (rc != 0) {
            return rc == -ESTALE ? ext2_stale(em, ino) : rc;
        }
        for (;;) {
            int got = dir_scan(em, &cur, &cursor, &sc);

            if (got < 0) {
                return got;
            }
            if (got == 0) {
                return dir_damaged(em, ino, "it has no '..'");
            }
            if (sc.ino != 0 && names_equal(sc.name, "..")) {
                break;
            }
        }
        ino = sc.ino;
    }
    return -ELOOP;
}

/**
 * A new inode of mode `mode` in the directory `dir`, allocated, written
 * initialised and held once in a new node, whose lock the caller has, into
 * `*out`; the caller names it. Its owner is the caller's effective uid, and
 * its group the caller's effective gid, or the directory's when the
 * directory is setgid, which then passes the bit on to a new directory, as
 * Linux's `inode_init_owner` does. Its link count is 2 for a directory and 1
 * otherwise.
 *
 * With `store` the inode is written whole over zeros; without, its slot is
 * written zeroed, for a caller that stores the inode once it has the rest,
 * and the node keeps its mark (`ext2_node_dirty`) until then.
 * Either way the slot's old bytes are gone, since a freed inode's slot
 * keeps what it had and the encoder writes only the fields this driver
 * keeps. The node is made before a group's lock, whose holder should not
 * wait on the heap, and is published N_LOADING under it, so that no gap
 * lets another caller see the number with no node; it goes N_LIVE once
 * written. The parent's group's inode bitmap and descriptor are fetched
 * before the lock, and a search that meets another group's that the cache
 * lacks, or a block another process holds, lets the lock go, fetches it or
 * waits for it and starts again, PLAN_TRIES times before it reads under
 * the lock, so that the holder waits on the disk only for a block evicted
 * again.
 * The new inode is locked before it is published, at subclass 4, below the
 * published nodes the VFS holds, and the caller keeps the lock until the
 * inode has a directory entry, as Linux's `insert_inode_locked` puts an inode
 * in the hash I_NEW (fs/inode.c:1802). So the caller, an admitted writer,
 * never waits for it: a sync that found the inode first could hold the lock
 * and sleep at the gate of a remount that waits for the caller
 * (`em_enter_node`).
 * 0, -ENOSPC, -ENOMEM, or -errno; a failure frees the inode.
 */
static int inode_new(struct ext2_mount *em, const struct ext2_node *dir, uint32_t mode, int store,
                     struct ext2_node **out)
{
    uint32_t parent_ino = dir->ino;
    int is_dir = (mode & S_IFMT_) == S_IFDIR_;
    struct ext2_node *n = ext2_node_make(em);
    uint32_t missed;
    int tries, rc;

    if (!n) {
        klog(KLOG_WARN, "ext2", "node: no memory");
        return -ENOMEM;
    }
    sleep_lock_subclass(4);
    ext2_node_lock(n);
    sleep_lock_subclass(0);
    ext2_block_fetch(em, (uint64_t)ext2_le32(em->gd + (parent_ino - 1) / em->ipg * 32 + 4) *
                             em->block_size);
    ext2_gd_fetch(em, (parent_ino - 1) / em->ipg);
    for (tries = 0;; tries++) {
        ext2_plan_begin(em, tries);
        rc = ext2_inode_alloc(em, parent_ino, is_dir, n);
        missed = ext2_plan_end(em);
        if (rc != -EAGAIN) {
            break;
        }
        ext2_volume_fetch(em, missed);
    }
    if (rc != 0) {
        ext2_node_unlock(n);
        if (n->ino != 0) {
            ext2_node_settle(em, n, rc);
        } else {
            kfree(n);
        }
        return rc;
    }
    EXT2_NODE_SET(n, uid, current_proc ? current_fsuid() : 0);
    EXT2_NODE_SET(n, gid, current_proc ? current_fsgid() : 0);
    if (dir->mode & S_ISGID_) {
        EXT2_NODE_SET(n, gid, dir->gid);
        if ((mode & S_IFMT_) == S_IFDIR_) {
            mode |= S_ISGID_;
        }
    }
    EXT2_NODE_SET(n, mode, mode);
    ext2_node_nlink_set(n, (mode & S_IFMT_) == S_IFDIR_ ? 2 : 1);
    EXT2_NODE_SET(n, extra_isize, em->new_extra);
    ext2_stamp(n, T_ATIME | T_MTIME | T_CTIME);
    if (ext2_extra_has(n, EXT2_CRTIME + 4)) {
        EXT2_NODE_SET(n, crtime,
                      ext2_time_fit(n, EXT2_CRTIME_EXTRA + 4, n->ctime.sec, n->ctime.nsec));
    }
    EXT2_NODE_SET(n, generation, ext2_generation_next(em));
    rc = store ? ext2_inode_write(em, n, 1, WRITE_THROUGH)
               : ext2_write_bytes(em, ext2_inode_offset(em, n->ino), 0, em->inode_size,
                                  WRITE_THROUGH | WRITE_KIND(READ_SLOT));
    if (rc != 0) {
        ext2_inode_bit_free(em, n->ino, is_dir);
        ext2_node_unlock(n);
        ext2_node_settle(em, n, rc);
        return rc;
    }
    ext2_node_settle(em, n, 0);
    *out = n;
    return 0;
}

/**
 * `inode_new` of mode `mode`, the type's bits among them, fitted first to
 * the default ACL of `dir`, whose lock the caller holds, or less the umask
 * where it has none (`ext2_acl_inherit`), with the ACLs the new inode takes
 * into `acls`, which the caller stores (`ext2_acl_init`). On a failure
 * `acls` is empty.
 */
static int inode_new_acl(struct ext2_mount *em, struct ext2_node *dir, uint32_t mode, int store,
                         struct ext2_node **out, struct posix_acl_new *acls)
{
    int rc = ext2_acl_inherit(em, dir, &mode, acls);

    if (rc == 0) {
        rc = inode_new(em, dir, mode, store, out);
    }
    if (rc != 0) {
        posix_acl_new_free(acls);
    }
    return rc;
}

/**
 * The node of inode `ino`, which an entry of a directory whose lock the
 * caller holds names, held and locked, into `*out`: the one node every
 * holder of the inode shares (`ext2_node_for`), never a copy, so that a change
 * made here is the one an open file sees. The VFS locks the node of the
 * name in unlink, rmdir and rename before it calls the type, and this takes
 * that lock again by depth. An overlay that removes a name here does not
 * (`ovl_remove_real`), and this takes it below the directory's, as
 * `vfs_child_lock` does. 0, or the errors of `ext2_node_for`, a freed
 * inode reported as damage (`ext2_stale`), since the caller holds the lock
 * of the directory that names it, or -EIO with nothing held for a fenced
 * node (`c->fenced`), whose entry stays and whose inode is neither stored
 * nor freed, for e2fsck.
 */
static int child_take(struct ext2_mount *em, uint32_t ino, struct ext2_node **out)
{
    int rc;
    struct ext2_node *c = ext2_node_for(em, ino, &rc);

    if (!c) {
        return rc == -ESTALE ? ext2_stale(em, ino) : rc;
    }
    sleep_lock_subclass(2);
    ext2_node_lock(c);
    sleep_lock_subclass(0);
    if (c->fenced) {
        ext2_node_unlock(c);
        ext2_put(em->mnt, c);
        return -EIO;
    }
    *out = c;
    return 0;
}

/** Give back the lock and the hold of a node `child_take` gave. */
static void child_give(struct ext2_mount *em, struct ext2_node *c)
{
    ext2_node_unlock(c);
    ext2_put(em->mnt, c);
}

/**
 * Give up the new inode `n` an operation on names made and could not name,
 * before any entry names it: its link count 0 and `unlinked` set in memory,
 * which no store needs, since nothing names it, and its lock and the
 * caller's hold, the only one, given back (`child_give`). Its last put then
 * frees it (`node_free`), at once or, under the caller's file locks, at the
 * end of the operation, as Linux's `out_fail` drops the count and lets
 * `iput` free the inode (fs/ext2/namei.c:157-266). A free that fails is
 * logged there and leaves an orphan for e2fsck; the reader reported the
 * fault it met, and a failed write is recorded as one.
 */
static void inode_abandon(struct ext2_mount *em, struct ext2_node *n)
{
    ext2_node_nlink_set(n, 0);
    n->unlinked = 1;
    child_give(em, n);
}

/**
 * Mark node `c`, whose lock the caller holds and whose link count is 0,
 * as having no name, with its change time set: freed at once when the
 * caller's is its only hold (`ext2_node_claim`), since nothing else can reach
 * it, and otherwise stored with its count of 0, for e2fsck to read it as
 * deleted after a crash, and freed at its last put. 0, or -errno.
 */
static int child_unlinked(struct ext2_mount *em, struct ext2_node *c)
{
    ext2_stamp(c, T_CTIME);
    c->unlinked = 1;
    return ext2_node_claim(c) ? ext2_release_inode(em, c) : ext2_inode_store(em, c);
}

/**
 * Lower the link count of node `c`, whose lock the caller holds and one of
 * whose names a change of an entry on the device has just removed: the
 * inode freed, or stored with its count of 0, when no name is left
 * (`child_unlinked`), and otherwise stored with its change time. The
 * operation has happened once the entry is gone, so nothing here fails it,
 * as Linux's `ext2_unlink` answers for the entry alone (fs/ext2/namei.c:
 * 284-287): a store that fails keeps the node's mark, which its next store
 * settles, at its last put at the latest, and a free that fails is made
 * again at the last put, which logs one that fails there. Either failure
 * was reported where it arose or is a device's. An inode with no name left
 * goes once the removals of its other names are written, which may have been
 * kept back (`ext2_removals_commit`), but where `follows` says that its table
 * block waits for them all and its free for that (`free_follows`).
 */
static void child_drop_link(struct ext2_mount *em, struct ext2_node *c, int follows)
{
    if (c->nlink > 0) {
        ext2_node_nlink_set(c, c->nlink - 1);
    }
    if (c->nlink == 0) {
        if (!follows) {
            (void)ext2_removals_commit(em);
        }
        (void)child_unlinked(em, c);
    } else {
        ext2_stamp(c, T_CTIME);
        (void)ext2_inode_store(em, c);
    }
}

/**
 * Lower the link count of directory `d`, one of whose subdirectories a
 * change of an entry on the device has just removed or moved away, when
 * `lose` is set and the count is above 2, and store `d` with its times. The
 * entry is gone, so a failed store fails nothing: it keeps `d`'s mark, which
 * its next store settles, at its last put at the latest; the failure was
 * reported where it arose or is a device's.
 */
static void dir_lose_parent(struct ext2_mount *em, struct ext2_node *d, int lose)
{
    if (lose && d->nlink > 2) {
        ext2_node_nlink_set(d, d->nlink - 1);
    }
    ext2_stamp(d, T_MTIME | T_CTIME);
    (void)ext2_inode_store(em, d);
}

/**
 * The `create` of `vfs_ops`: a new regular file `name` in `dir`, the root for
 * NULL, with the permission bits of `mode`: the inode allocated and written
 * whole, then the ACLs it takes from `dir` (`inode_new_acl`), then the entry
 * that names it, then the directory's times into the
 * cache. On a mount that writes back the entry's block waits in the cache
 * for the inode's (`inode_commit`), and the call writes nothing to the
 * device unless the directory grows through a pointer block (`dir_grow`). A
 * failure to add the entry frees the inode (`inode_abandon`); a failure to
 * store the times is not the call's, since the entry is there, and is not
 * reported again: a
 * failed read of the table block was reported as it was met (READ_SLOT). The
 * batch is drained first. The caller holds the directory's lock, and the new
 * node's is held until it is named. 0 with the node held, -ENOENT for a removed
 * directory, -EEXIST, -ENAMETOOLONG, -EROFS, -ENOSPC, -ENOMEM, or -errno.
 */
int ext2_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, void **node)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct posix_acl_new acls;
    struct ext2_node *n;
    struct ext2_room room;
    int rc;

    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    if (d->unlinked) {
        return -ENOENT;
    }
    if (k_strlen(name) > EXT2_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    rc = dir_find_room(em, d, name, (uint32_t)k_strlen(name), &room);
    if (rc < 0) {
        return rc;
    }
    if (rc == 1) {
        return -EEXIST;
    }
    rc = inode_new_acl(em, d, S_IFREG_ | (mode & 07777u), 1, &n, &acls);
    if (rc != 0) {
        return rc;
    }
    rc = ext2_acl_init(mnt, n, &acls);
    if (rc == 0) {
        rc = dir_add(em, d, name, n, DIR_BACK, &room);
    }
    bcache_order_end();
    if (rc != 0) {
        inode_abandon(em, n);
        return rc;
    }
    ext2_stamp(d, T_MTIME | T_CTIME);
    (void)ext2_inode_times_later(em, d);
    n->parent_hint = d->ino;
    ext2_node_unlock(n);
    *node = n;
    return 0;
}

/**
 * The `tmpfile` of `vfs_ops`: a new regular file with no name on the volume
 * of `dir`, the root for NULL, as O_TMPFILE makes it and Linux's
 * `ext2_tmpfile` does: the inode allocated and written whole, then its link
 * count dropped to 0 and stored, then the ACLs it takes from `dir`
 * (`inode_new_acl`), so that it is freed at its last put, or
 * after a crash by e2fsck, which finds an inode in use that no entry names.
 * No entry names it, so nothing is ordered after its table block
 * (`inode_commit`) until `ext2_link` gives it a name.
 * A `linkable` file may be named by `ext2_link`, once. The caller holds the
 * directory's lock. 0 with the node held, -ENOENT for a removed directory,
 * -EROFS, -ENOSPC, -ENOMEM, or -errno.
 */
int ext2_tmpfile(struct vfs_mount *mnt, void *dir, uint32_t mode, int linkable, void **node)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct posix_acl_new acls;
    struct ext2_node *n;
    int rc;

    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    if (d->unlinked) {
        return -ENOENT;
    }
    rc = inode_new_acl(em, d, S_IFREG_ | (mode & 07777u), 1, &n, &acls);
    if (rc != 0) {
        return rc;
    }
    ext2_node_nlink_set(n, 0);
    n->unlinked = 1;
    rc = ext2_inode_store(em, n);
    if (rc == 0) {
        rc = ext2_acl_init(mnt, n, &acls);
    } else {
        posix_acl_new_free(&acls);
    }
    if (rc != 0) {
        inode_abandon(em, n);
        return rc;
    }
    n->linkable = linkable;
    ext2_node_unlock(n);
    *node = n;
    return 0;
}

/**
 * The `mknod` of `vfs_ops`: a FIFO, a socket or a device node `name` in
 * `dir`, in the order `create` keeps: the inode's bit, then the ACLs it takes
 * from `dir` (`inode_new_acl`) and the inode written whole, then the entry
 * that names it, which on a mount that writes back
 * waits in the cache for the inode, then the directory's times. A
 * device's number is where Linux keeps it: the old encoding, a byte each of
 * major and minor, in the first pointer word when both fit, and the new
 * encoding in the second word otherwise, with the first zero. The caller
 * holds the directory's lock. 0 with the node held, -EINVAL for another
 * kind, or the errors of `ext2_create`.
 */
int ext2_mknod(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, uint32_t rdev,
               void **node)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct posix_acl_new acls;
    struct ext2_node *n;
    struct ext2_room room;
    uint32_t type = mode & S_IFMT_;
    int rc;

    if (type != S_IFIFO_ && type != S_IFSOCK_ && type != S_IFCHR_ && type != S_IFBLK_) {
        return -EINVAL;
    }
    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    if (d->unlinked) {
        return -ENOENT;
    }
    if (k_strlen(name) > EXT2_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    rc = dir_find_room(em, d, name, (uint32_t)k_strlen(name), &room);
    if (rc < 0) {
        return rc;
    }
    if (rc == 1) {
        return -EEXIST;
    }
    rc = inode_new_acl(em, d, type | (mode & 07777u), 0, &n, &acls);
    if (rc != 0) {
        return rc;
    }
    if (type == S_IFCHR_ || type == S_IFBLK_) {
        uint32_t major = (rdev >> 8) & 0xFFFu;
        uint32_t minor = (rdev & 0xFFu) | ((rdev >> 12) & 0xFFF00u);

        if (major < 256 && minor < 256) {
            EXT2_NODE_SET(n, block[0], (major << 8) | minor);
        } else {
            EXT2_NODE_SET(n, block[1], (minor & 0xFFu) | (major << 8) | ((minor & 0xFFF00u) << 12));
        }
    }
    rc = ext2_acl_init(mnt, n, &acls);
    if (rc == 0) {
        rc = ext2_inode_store(em, n);
    }
    if (rc == 0) {
        rc = dir_add(em, d, name, n, DIR_BACK, &room);
    }
    bcache_order_end();
    if (rc != 0) {
        inode_abandon(em, n);
        return rc;
    }
    ext2_stamp(d, T_MTIME | T_CTIME);
    (void)ext2_inode_times_later(em, d);
    n->parent_hint = d->ino;
    ext2_node_unlock(n);
    *node = n;
    return 0;
}

/**
 * The `unlink` of `vfs_ops`: the entry `name` in `dir` removed, then the
 * directory's times, then the inode's link count lowered, on the node every
 * holder shares, under its lock (`child_take`). The inode goes with its last
 * name when nothing else holds it, and at the last put otherwise, its count
 * of zero stored meanwhile, so that after a crash e2fsck and the check read
 * it as deleted (`child_unlinked`). A name in a directory block the device
 * has had no name in goes in the cache alone (`dir_remove_new`). For any
 * other, a file with other names loses this one after those are on the
 * medium (`links_commit`), and a last name, whose file has bytes, after every
 * name given before that is the only one of a file there (`names_commit`),
 * unless the device never had it (`name_noted`). The removal is kept back in
 * the cache (`removal_keep`), the last name's too where the free may follow it
 * (`free_follows`), but for a file whose lower count the file-write batch
 * would store later with no order after it. Once the entry is gone the
 * call has happened, and a failed store of the times or of the count fails
 * nothing (`child_drop_link`); that of a count to follow a removal kept back
 * has the removal put on the medium instead. The batch is drained first. The
 * caller holds the directory's lock. 0, -ENOENT, -EISDIR, -EROFS, or -errno.
 */
int ext2_unlink(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct ext2_node *n = 0, *gone;
    struct ext2_scan sc;
    uint32_t at, prev;
    int rc, keep = 0;

    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    rc = dir_find(em, d, name, &at, &prev, &sc);
    if (rc < 0) {
        return rc;
    }
    if (rc == 0) {
        return -ENOENT;
    }
    rc = child_take(em, sc.ino, &n);
    if (rc != 0) {
        return rc;
    }
    gone = n->nlink == 1 ? n : NULL;
    rc = (n->mode & S_IFMT_) == S_IFDIR_ ? -EISDIR : dir_remove_new(em, d, at, prev, &sc, gone);
    if (rc == 1) {
        rc = links_commit(em, n);
        keep = (gone ? free_follows(em, n) && !name_noted(em, d, n) : !ext2_em_strict(em)) &&
               !ext2_writeback_keeps(em, n);
        if (rc == 0) {
            rc = keep ? dir_remove_kept(em, d, at, prev, &sc, gone)
                      : dir_remove_at(em, d, at, prev, &sc, gone);
        }
    }
    if (rc == 0) {
        ext2_stamp(d, T_MTIME | T_CTIME);
        (void)ext2_inode_times_later(em, d);
        child_drop_link(em, n, keep);
        if (keep && n->unstored && removal_settle(em, d->ino) == 0) {
            (void)bcache_flush(em->dev);
        }
    }
    child_give(em, n);
    return rc;
}

/**
 * The `mkdir` of `vfs_ops`: a new directory `name` in `dir`, with the
 * permission bits of `mode` and the ACLs it takes from `dir`, stored first
 * (`inode_new_acl`). Its block is written with `.` and `..`, then the
 * parent's raised count, then its inode with a count of two, and the
 * parent's entry last; a stop before the inode leaves a set bit with nothing
 * behind it. On a mount that writes back the same order is kept in the
 * cache, without a write before the call returns: the new inode waits for
 * the block, the parent's entry for the inode (`shared_block_new`,
 * `inode_commit`), where Linux's `ext2_make_empty` writes both
 * (fs/ext2/dir.c:650 in Linux 6.12.115), and the new inode for the parent's
 * raised count, since e2fsck counts its `..` once it is live, named or not;
 * Linux writes that count after the entry (`ext2_mkdir` raises it before
 * `ext2_add_link`, whose `ext2_handle_dirsync` ends in
 * `sync_inode_metadata`). So a stop leaves the count above the names rather
 * than below them.
 * A failure frees the new inode (`inode_abandon`), and lowers the parent's
 * count again in memory when the entry was not written, which the parent's
 * mark has its next store write. The batch is drained first. The caller
 * holds the parent's lock, and the new directory's is held until it is
 * named. 0, -ENOENT for a removed parent, -EEXIST, -EMLINK at 65000 links,
 * -ENAMETOOLONG, -EROFS, -ENOSPC, -ENOMEM, or -errno.
 */
int ext2_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct posix_acl_new acls;
    struct ext2_node *n;
    struct ext2_room room;
    uint32_t b = 0;
    uint8_t head[24];
    int rc, fresh;

    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    if (d->unlinked) {
        return -ENOENT;
    }
    if (k_strlen(name) > EXT2_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    rc = dir_find_room(em, d, name, (uint32_t)k_strlen(name), &room);
    if (rc < 0) {
        return rc;
    }
    if (rc == 1) {
        return -EEXIST;
    }
    if (d->nlink >= 65000) {
        return -EMLINK;
    }
    rc = inode_new_acl(em, d, S_IFDIR_ | (mode & 07777u), 0, &n, &acls);
    if (rc != 0) {
        return rc;
    }
    rc = ext2_acl_init(mnt, n, &acls);
    if (rc == 0) {
        rc = ext2_map_alloc(em, n, 0, &b, &fresh);
    }
    if (rc == 0) {
        dir_changed(n);
        k_memset(head, 0, sizeof(head));
        LE32_PUT(head, n->ino);
        LE16_PUT(head + 4, 12);
        head[6] = 1;
        head[7] = (em->incompat & EXT2_INCOMPAT_FILETYPE) ? 2 : 0;
        head[8] = '.';
        LE32_PUT(head + 12, d->ino);
        LE16_PUT(head + 16, em->block_size - 12);
        head[18] = 2;
        head[19] = head[7];
        head[20] = '.';
        head[21] = '.';
        rc = shared_block_new(em, (uint64_t)b * em->block_size, head, 24, DIR_ORDER);
    }
    if (rc == 0) {
        dir_block_note(em, (uint64_t)b * em->block_size);
        ext2_node_nlink_set(d, d->nlink + 1);
        ext2_stamp(d, T_MTIME | T_CTIME);
        rc = ext2_inode_store(em, d);
        if (rc == 0) {
            rc = inode_commit(em, d);
        }
        if (rc == 0) {
            ext2_node_size_set(n, em->block_size);
            rc = ext2_inode_store(em, n);
        }
        if (rc == 0) {
            rc = newdir_add(em, n->ino, ~(uint64_t)0);
        }
        if (rc == 0) {
            rc = dir_add(em, d, name, n, DIR_BACK, &room);
        }
        if (rc != 0) {
            ext2_node_nlink_set(d, d->nlink - 1);
        }
    }
    bcache_order_end();
    if (rc != 0) {
        inode_abandon(em, n);
        return rc;
    }
    ext2_node_unlock(n);
    ext2_node_unhold(em, n);
    return 0;
}

/**
 * Whether the removals kept back from the empty directory `c`, whose lock the
 * caller holds, need no write before it goes (`bcache_moot_ready`): on a volume
 * whose blocks are the cache's, since a smaller one shares its buffer with
 * others, and for a directory whose free may follow its name (`free_follows`).
 */
static int removal_moot(struct ext2_mount *em, const struct ext2_node *c)
{
    uint32_t blk = removal_block(em, c->ino);

    return blk != 0 && em->block_size == BCACHE_BLOCK_BYTES && free_follows(em, c) &&
           bcache_moot_ready(em->dev, blk);
}

/**
 * Leave the removals kept back from the directory `c`, which has just lost its
 * name, unwritten (`removal_moot`, `bcache_moot`): what waits for them goes
 * after its inode, stored here with a link count of 0, by which e2fsck and the
 * check at a mount pass its entries over. So a stop leaves the directory with
 * every name removed from it, in its place or with no name of its own, and each
 * file there with its count; or neither the directory nor its entries. The
 * removals are written when that cannot be done. The caller holds the lock of
 * `c`.
 */
static void removal_drop(struct ext2_mount *em, struct ext2_node *c)
{
    if (ext2_inode_store(em, c) != 0 ||
        !bcache_moot(em->dev, removal_block(em, c->ino),
                     ext2_inode_offset(em, c->ino) >> BCACHE_BLOCK_SHIFT)) {
        (void)removal_settle(em, c->ino);
    }
}

/**
 * The `rmdir` of `vfs_ops`: the empty directory `name` in `dir` removed: the
 * entry, then the parent's count lowered, then the inode freed. The
 * directory's own lock is held from the check that it is empty until it is
 * marked as having no name, with a link count of 0, so that no entry is
 * added to it meanwhile (`dir_add`) and a mount on it is refused after
 * (`vfs_cover_lock`). One that a working directory or an open description
 * holds keeps its inode and its blocks until its last put, as an open file
 * does; nothing can be added to it, and a listing of it is -ENOENT, as on
 * Linux. Once the entry is gone the call has happened, and a failed store
 * of the parent or the free of the inode fails nothing (`dir_lose_parent`,
 * `child_unlinked`). A name the device has never had goes in the cache
 * alone (`dir_remove_new`), and the removal of any other is kept back there
 * where the free may follow it (`free_follows`). The removals kept back from
 * the directory itself are written first, but where they need not be at all
 * (`removal_moot`): its block then goes with it unwritten (`removal_drop`), as
 * Linux's `ext4_forget` drops the dirty mark of a directory's block that is
 * freed (fs/ext4/ext4_jbd2.c:268-294 in Linux 6.18). The batch is drained
 * first. The caller holds the parent's lock. 0, -ENOENT, -ENOTDIR, -ENOTEMPTY,
 * -EROFS, or -errno.
 */
int ext2_rmdir(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct ext2_node *c = 0;
    struct ext2_scan sc;
    uint32_t at, prev;
    int rc, empty = 0, keep = 0, moot = 0;

    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    rc = dir_find(em, d, name, &at, &prev, &sc);
    if (rc < 0) {
        return rc;
    }
    if (rc == 0) {
        return -ENOENT;
    }
    rc = child_take(em, sc.ino, &c);
    if (rc != 0) {
        return rc;
    }
    rc = (c->mode & S_IFMT_) != S_IFDIR_ ? -ENOTDIR : dir_is_empty(em, c, &empty);
    if (rc == 0 && !empty) {
        rc = -ENOTEMPTY;
    }
    if (rc == 0) {
        moot = removal_moot(em, c);
        rc = moot ? 0 : removal_settle(em, c->ino);
    }
    if (rc == 0) {
        rc = dir_remove_new(em, d, at, prev, &sc, 0);
        keep = rc == 1 && free_follows(em, c);
    }
    if (rc == 1) {
        rc = keep ? dir_remove_kept(em, d, at, prev, &sc, 0)
                  : dir_remove_at(em, d, at, prev, &sc, 0);
    }
    if (rc == 0) {
        ext2_node_nlink_set(c, 0);
        c->unlinked = 1;
        dir_lose_parent(em, d, 1);
        if (moot) {
            removal_drop(em, c);
        }
        (void)child_unlinked(em, c);
        if (keep && (d->unstored || c->unstored) && removal_settle(em, d->ino) == 0) {
            (void)bcache_flush(em->dev);
        }
    }
    child_give(em, c);
    return rc;
}

/**
 * The name `name` in directory `d` for the file `n`, for `ext2_link`, whose
 * caller holds both locks: the count raised and stored, then the name
 * written, then the directory's times, whose failed store, once the name is
 * there, fails nothing and keeps the directory's mark. A file with no name
 * that `ext2_tmpfile` made linkable takes its first name here and stops
 * being linkable, as Linux's `vfs_link` clears I_LINKABLE. 0, -ENOENT for a
 * file with no name left otherwise, -EMLINK, -EEXIST, or -errno.
 */
static int link_add(struct ext2_mount *em, struct ext2_node *d, const char *name,
                    struct ext2_node *n)
{
    struct ext2_room room;
    int first = n->linkable && n->nlink == 0;
    int rc;

    if ((n->unlinked || n->nlink == 0) && !first) {
        return -ENOENT;
    }
    if (n->nlink >= 65000) {
        return -EMLINK;
    }
    rc = dir_find_room(em, d, name, (uint32_t)k_strlen(name), &room);
    if (rc < 0) {
        return rc;
    }
    if (rc == 1) {
        return -EEXIST;
    }
    ext2_node_nlink_set(n, n->nlink + 1);
    n->unlinked = 0;
    ext2_stamp(n, T_CTIME);
    rc = ext2_inode_store(em, n);
    if (rc != 0) {
        ext2_node_nlink_set(n, n->nlink - 1);
        n->unlinked = n->nlink == 0;
        return rc;
    }
    rc = dir_add(em, d, name, n, DIR_BACK, &room);
    bcache_order_end();
    if (rc != 0) {
        ext2_node_nlink_set(n, n->nlink - 1);
        n->unlinked = n->nlink == 0;
        return rc;
    }
    if (!first) {
        name_mark(em, &em->linked_at);
    }
    n->linkable = 0;
    ext2_stamp(d, T_MTIME | T_CTIME);
    (void)ext2_inode_times_later(em, d);
    return 0;
}

/**
 * The `link` of `vfs_ops`: a new name `name` in `dir` for the file `node`:
 * the count raised first, after a drain of the batch when it holds the
 * file, then the name written, which on a mount that writes back waits in
 * the cache for the count (`inode_commit`), so that a stop between
 * leaves a count one too high, which is a count repair; then the
 * directory's times. A failure to write the name lowers the count again in
 * memory, which the file's mark has its next store write.
 * The batch is drained first. The caller holds the directory's lock and
 * the file's, which this takes again. 0, -EPERM for a directory, -ENOENT
 * for a removed directory or a file with no name left, -EMLINK at 65000
 * links, -ENAMETOOLONG, -EEXIST, -EROFS, -ENOSPC, or -errno.
 */
int ext2_link(struct vfs_mount *mnt, void *dir, const char *name, void *node)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct ext2_node *n = node;
    int rc;

    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    if ((n->mode & S_IFMT_) == S_IFDIR_) {
        return -EPERM;
    }
    if (d->unlinked) {
        return -ENOENT;
    }
    if (k_strlen(name) > EXT2_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    ext2_node_lock(n);
    rc = link_add(em, d, name, n);
    if (rc == 0) {
        n->parent_hint = d->ino;
    }
    ext2_node_unlock(n);
    return rc;
}

/**
 * The `symlink` of `vfs_ops`: a link `name` in `dir` to `target`. A target
 * shorter than 60 bytes is kept in the inode's pointer words, and a longer one
 * in a block of its own, written first (`shared_block_new`); then the inode,
 * then the entry, then the directory's times. On a mount that writes back the
 * inode waits in the cache for the target's block and the entry for the inode
 * (`inode_commit`). A failure to add the entry frees the inode; a failure to
 * store the times is not the call's, since the entry names the inode, as in
 * `ext2_create`. The batch is drained first. The caller holds the directory's
 * lock, and the link's is held until it is named. 0, -ENOENT for a removed
 * directory, -ENAMETOOLONG for a name past 255 bytes or for a target that is
 * empty or of a block or more, -EEXIST, -EROFS, -ENOSPC, -ENOMEM, or -errno.
 */
int ext2_symlink(struct vfs_mount *mnt, void *dir, const char *name, const char *target)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *d = dir ? dir : mnt->root;
    struct ext2_node *n;
    struct ext2_room room;
    uint32_t tlen = (uint32_t)k_strlen(target);
    int rc;

    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(d);
    if (d->unlinked) {
        return -ENOENT;
    }
    if (k_strlen(name) > EXT2_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    if (tlen == 0 || tlen >= em->block_size) {
        return -ENAMETOOLONG;
    }
    rc = dir_find_room(em, d, name, (uint32_t)k_strlen(name), &room);
    if (rc < 0) {
        return rc;
    }
    if (rc == 1) {
        return -EEXIST;
    }
    rc = inode_new(em, d, S_IFLNK_ | 0777u, 0, &n);
    if (rc != 0) {
        return rc;
    }
    if (tlen < EXT2_FAST_LINK) {
        uint32_t i;

        for (i = 0; i < tlen; i++) {
            EXT2_NODE_SET(n, block[i / 4],
                          n->block[i / 4] | (uint32_t)(uint8_t)target[i] << ((i % 4) * 8));
        }
        n->fast_target = 1;
    } else {
        uint32_t b;
        int fresh;

        rc = ext2_map_alloc(em, n, 0, &b, &fresh);
        if (rc == 0) {
            rc = shared_block_new(em, (uint64_t)b * em->block_size, target, tlen, DIR_ORDER);
        }
    }
    if (rc == 0) {
        ext2_node_size_set(n, tlen);
        rc = ext2_inode_store(em, n);
    }
    if (rc == 0) {
        rc = dir_add(em, d, name, n, DIR_BACK, &room);
    }
    bcache_order_end();
    if (rc != 0) {
        inode_abandon(em, n);
        return rc;
    }
    ext2_stamp(d, T_MTIME | T_CTIME);
    (void)ext2_inode_times_later(em, d);
    ext2_node_unlock(n);
    ext2_node_unhold(em, n);
    return 0;
}

/**
 * Whether the rename of node `n` from directory `od` over `victim` in
 * directory `nd`, `victim` NULL for a new name, may go on, decided before
 * either node's lock is taken: 0; -EISDIR or -ENOTDIR for a directory and
 * a file; -EINVAL for a directory moved below itself; -ENOTEMPTY for a
 * victim directory above `od`, which holds it; or the errors of `is_below`.
 *
 * The VFS leaves a node unlocked in the last two cases, since a directory
 * above the other one would be locked after its descendant, so they are
 * found here first, by walks up `..` under the mount's rename lock. A
 * file's or a directory's type does not change while it is held.
 */
static int rename_check(struct ext2_mount *em, struct ext2_node *od, struct ext2_node *nd,
                        struct ext2_node *n, struct ext2_node *victim)
{
    int is_dir = (n->mode & S_IFMT_) == S_IFDIR_;
    int below, rc;

    if (victim) {
        int victim_dir = (victim->mode & S_IFMT_) == S_IFDIR_;

        if (victim_dir && !is_dir) {
            return -EISDIR;
        }
        if (!victim_dir && is_dir) {
            return -ENOTDIR;
        }
    }
    if (!is_dir || od == nd) {
        return 0;
    }
    rc = is_below(em, nd->ino, n->ino, &below);
    if (rc != 0 || below) {
        return rc != 0 ? rc : -EINVAL;
    }
    if (victim) {
        rc = is_below(em, od->ino, victim->ino, &below);
        if (rc != 0 || below) {
            return rc != 0 ? rc : -ENOTEMPTY;
        }
    }
    return 0;
}

/* The two names of one `ext2_rename`, each with its directory. */
struct ext2_rename_names {
    struct ext2_mount *em;
    struct ext2_node *od;
    const char *oldname;
    struct ext2_node *nd;
    const char *newname;
};

/**
 * The rename of directory `n` from `r->oldname` in `r->od` to `r->newname`
 * in `r->nd`, over the empty directory `victim` at `nsc`, `nat` and `nprev`
 * when it is not NULL, for `ext2_rename`, whose caller holds every lock:
 * `n`'s change time stored, as Linux's `ext2_rename` marks the moved inode,
 * the victim removed as rmdir removes it, the new parent's count lowered
 * for the victim's `..`, then the new entry, after the whole path to it
 * (`path_commit`), then, when the parents differ, the new parent's count
 * raised and ordered before what follows (`inode_commit`) and `..`
 * rewritten, then the old entry removed and the old parent's count lowered
 * when the parents differ. So a stop leaves no count below its names, and
 * of two names both in the tree from the root, where the check at the next
 * mount keeps the one its `..` bears out (`check_extra`). The new entry waits
 * for `n`'s part of the table block (`name_settle`), which the store has just
 * changed, so the disk is flushed before the entry: a removal of the same
 * name by an operation before, from another block of `nd`, which may still
 * be in the disk's own cache, is on the medium first. Else a loss of power
 * could leave both entries, and a lookup find the old one and `n` no more. A
 * file's rename has this from its raised count. Within one parent the
 * count falls by one, for the victim; between two, the new parent's is
 * unchanged with a victim and the old parent's falls by one, as Linux's
 * `ext2_rename` leaves `new_dir` with a target and drops `old_dir`
 * (fs/ext2/namei.c:354-396). A failed store of a count or of times after an
 * entry change is on the device fails nothing: the node keeps its mark, which
 * its next store settles. 0, -ENOENT, -EMLINK when the parents differ, there is
 * no victim and the new parent's count would pass 65000, as Linux tests it only
 * when the new name is no directory (fs/namei.c:5090-5093), or -errno.
 */
static int rename_dir(const struct ext2_rename_names *r, struct ext2_node *n,
                      struct ext2_node *victim, const struct ext2_scan *nsc, uint32_t nat,
                      uint32_t nprev)
{
    struct ext2_mount *em = r->em;
    struct ext2_node *od = r->od;
    struct ext2_node *nd = r->nd;
    struct ext2_scan osc;
    uint32_t oat, oprev;
    int rc;

    if (od != nd && !victim && nd->nlink >= 65000) {
        return -EMLINK;
    }
    ext2_stamp(n, T_CTIME);
    rc = ext2_inode_store(em, n);
    if (rc != 0) {
        return rc;
    }
    if (victim) {
        rc = removal_settle(em, victim->ino);
        rc = rc != 0 ? rc : dir_remove_at(em, nd, nat, nprev, nsc, 0);
        if (rc != 0) {
            return rc;
        }
        ext2_node_nlink_set(victim, 0);
        victim->unlinked = 1;
        dir_lose_parent(em, nd, 1);
        (void)child_unlinked(em, victim);
    }
    rc = od != nd ? path_commit(em, nd) : 0;
    if (rc == 0) {
        rc = dir_add(em, nd, r->newname, n, DIR_ORDER, NULL);
    }
    if (rc != 0) {
        return rc;
    }
    if (od != nd) {
        ext2_node_nlink_set(nd, nd->nlink + 1);
        ext2_stamp(nd, T_MTIME | T_CTIME);
        rc = ext2_inode_store(em, nd);
        if (rc == 0) {
            rc = inode_commit(em, nd);
        }
        if (rc == 0) {
            rc = dir_set_dotdot(em, n, nd->ino);
        }
        if (rc != 0) {
            ext2_node_nlink_set(nd, nd->nlink - 1);
            return rc;
        }
    }
    rc = dir_find(em, od, r->oldname, &oat, &oprev, &osc);
    if (rc <= 0) {
        return rc < 0 ? rc : -ENOENT;
    }
    rc = dir_remove_at(em, od, oat, oprev, &osc, 0);
    if (rc == 0) {
        dir_lose_parent(em, od, od != nd);
    }
    return rc;
}

/**
 * Order the operation's later changes after the block of directory `d` that
 * its last entry went into (`add_from`), as DIR_ORDER would have at the add
 * (`dir_commit`): for a rename's new name added with DIR_MOVE, before the
 * removal of an old name in another block. 0, or -errno.
 */
static int moved_order(struct ext2_mount *em, struct ext2_node *d)
{
    uint64_t off;
    int rc = dir_block_at(em, d, d->add_from, &off);

    return rc != 0 ? rc : dir_commit(em, off, 1, DIR_ORDER);
}

/**
 * The rename of file `n` from `r->oldname` in `r->od` to `r->newname` in
 * `r->nd`, over the file `victim` whose entry is `nsc` at `nat` when it is
 * not NULL, for `ext2_rename`, whose caller holds every lock: the count
 * raised and stored, the new entry written (`dir_add`) or the victim's
 * pointed at `n` (`dir_replace`) after it, the victim's count lowered as
 * unlink lowers it, the old entry removed and the count lowered again. The
 * old entry goes after the whole path of the new one (`path_commit`), and a
 * victim with other names loses this one after those (`links_commit`). A
 * rename to a free name of the same directory adds the new entry with no
 * order (DIR_MOVE): when it went into the old entry's block, the removal of
 * a name the device never had stays in the cache as an unlink's does
 * (`name_unwritten`), and the block's one write takes both changes; else
 * the new entry is ordered before the removal, as for a move between
 * directories. A failed store of a count or of times after an entry change
 * is on the device fails nothing: the node keeps its mark, which its next
 * store settles, so a rename whose entries both changed succeeds. 0,
 * -ENOENT, or -errno.
 */
static int rename_file(const struct ext2_rename_names *r, struct ext2_node *n,
                       struct ext2_node *victim, const struct ext2_scan *nsc, uint32_t nat)
{
    struct ext2_mount *em = r->em;
    struct ext2_node *od = r->od;
    struct ext2_node *nd = r->nd;
    struct ext2_scan osc;
    uint32_t oat, oprev;
    int move = !victim && od == nd;
    int together, rc;

    rc = victim ? links_commit(em, victim) : 0;
    if (rc != 0) {
        return rc;
    }
    ext2_node_nlink_set(n, n->nlink + 1);
    ext2_stamp(n, T_CTIME);
    rc = ext2_inode_store(em, n);
    if (rc != 0) {
        ext2_node_nlink_set(n, n->nlink - 1);
        return rc;
    }
    rc = victim ? dir_replace(em, nd, nat, nsc, n)
                : dir_add(em, nd, r->newname, n, move ? DIR_MOVE : DIR_ORDER, NULL);
    if (rc != 0) {
        ext2_node_nlink_set(n, n->nlink - 1);
        return rc;
    }
    if (victim) {
        child_drop_link(em, victim, 0);
    }
    rc = od != nd ? path_commit(em, nd) : 0;
    if (rc != 0) {
        return rc;
    }
    rc = dir_find(em, od, r->oldname, &oat, &oprev, &osc);
    if (rc <= 0) {
        return rc < 0 ? rc : -ENOENT;
    }
    together = move && oat >> em->block_shift == nd->add_from >> em->block_shift;
    if (move && !together) {
        rc = moved_order(em, nd);
        if (rc != 0) {
            return rc;
        }
    }
    rc = dir_remove_at(em, od, oat, oprev, &osc,
                       (victim || together) && od == nd && n->nlink == 2 ? n : NULL);
    if (rc != 0) {
        return rc;
    }
    ext2_node_nlink_set(n, n->nlink - 1);
    (void)ext2_inode_store(em, n);
    ext2_stamp(od, T_MTIME | T_CTIME);
    (void)ext2_inode_store(em, od);
    if (od != nd) {
        EXT2_NODE_SET(nd, mtime,
                      ext2_time_fit(nd, EXT2_MTIME_EXTRA + 4, od->mtime.sec, od->mtime.nsec));
        EXT2_NODE_SET(nd, ctime,
                      ext2_time_fit(nd, EXT2_CTIME_EXTRA + 4, od->mtime.sec, od->mtime.nsec));
        (void)ext2_inode_store(em, nd);
    }
    return 0;
}

/**
 * The `rename` of `vfs_ops`: `oldname` in `olddir` to `newname` in `newdir`,
 * either directory NULL for the root. The batch is drained first. The
 * caller holds both directories' locks, and for a move between two of them
 * the mount's rename lock, under which no directory changes its parent.
 *
 * The source's and the victim's nodes are those every holder shares, had
 * with the directories' locks held, so that each is the inode its entry
 * names. The cases the VFS leaves unlocked are refused first
 * (`rename_check`); then both are locked, the lower inode number first,
 * which takes again the locks the VFS took, and a victim directory is
 * checked empty under its own lock.
 *
 * A file: the count raised, the new entry written, the old entry removed,
 * the count lowered, so that the file has a name at every stop. A
 * destination file is replaced by rewriting its entry to the source's
 * inode, after which the victim loses a count and goes as an unlink's does.
 * A directory moves by a new entry, the new parent's count raised, its `..`
 * rewritten, the old entry removed and the old parent's count lowered; a
 * destination directory must be empty and goes first, as rmdir's does. The
 * old entry is found again before it is removed, since a removal in the
 * same directory may have moved it. Two names of one file change nothing.
 *
 * Returns 0; -ENOENT for a missing source or a removed destination
 * directory, which takes no entry; -EISDIR, -ENOTDIR, -ENOTEMPTY; -EINVAL
 * for a directory moved below itself, found by a walk up `..` before any
 * write; -EMLINK; -ENAMETOOLONG; -EROFS; -ENOSPC; -EIO, with nothing
 * written, when either directory, the inode moved or the one it replaces is
 * fenced (`n->fenced`); or -errno.
 */
int ext2_rename(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                const char *newname)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *od = olddir ? olddir : mnt->root;
    struct ext2_node *nd = newdir ? newdir : mnt->root;
    struct ext2_node *n, *victim = 0, *first, *second;
    struct ext2_rename_names names;
    struct ext2_scan osc, nsc;
    uint32_t oat, oprev, nat = 0, nprev = 0;
    int rc, have_new;

    names.em = em;
    names.od = od;
    names.oldname = oldname;
    names.nd = nd;
    names.newname = newname;
    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        return rc;
    }
    ext2_assert_node_locked(od);
    ext2_assert_node_locked(nd);
    if (od != nd) {
        sleep_lock_assert(&mnt->rename, "ext2: a move between directories outside the rename lock");
    }
    if (k_strlen(newname) > EXT2_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    if (nd->unlinked) {
        return -ENOENT;
    }
    if (od->fenced || nd->fenced) {
        return -EIO;
    }
    rc = dir_find(em, od, oldname, &oat, &oprev, &osc);
    if (rc <= 0) {
        return rc < 0 ? rc : -ENOENT;
    }
    have_new = dir_find(em, nd, newname, &nat, &nprev, &nsc);
    if (have_new < 0) {
        return have_new;
    }
    if (have_new && nsc.ino == osc.ino) {
        return 0;
    }
    n = ext2_node_for(em, osc.ino, &rc);
    if (!n) {
        return rc == -ESTALE ? ext2_stale(em, osc.ino) : rc;
    }
    if (have_new) {
        victim = ext2_node_for(em, nsc.ino, &rc);
        if (!victim) {
            ext2_put(mnt, n);
            return rc == -ESTALE ? ext2_stale(em, nsc.ino) : rc;
        }
    }
    rc = rename_check(em, od, nd, n, victim);
    if (rc == 0) {
        first = victim && victim->ino < n->ino ? victim : n;
        second = first == n ? victim : n;
        ext2_node_lock(first);
        if (second) {
            ext2_node_lock(second);
        }
        if (n->fenced || (victim && victim->fenced)) {
            rc = -EIO;
        } else if (victim && (victim->mode & S_IFMT_) == S_IFDIR_) {
            int empty;

            rc = dir_is_empty(em, victim, &empty);
            if (rc == 0 && !empty) {
                rc = -ENOTEMPTY;
            }
        }
        if (rc == 0 && (n->mode & S_IFMT_) == S_IFDIR_) {
            dir_moved(em);
            rc = rename_dir(&names, n, victim, &nsc, nat, nprev);
            dir_moved(em);
        } else if (rc == 0) {
            rc = rename_file(&names, n, victim, &nsc, nat);
            if (rc == 0) {
                n->parent_hint = nd->ino;
            }
        }
        if (second) {
            ext2_node_unlock(second);
        }
        ext2_node_unlock(first);
    }
    if (victim) {
        ext2_put(mnt, victim);
    }
    ext2_put(mnt, n);
    return rc;
}
