/*
 * ext2_fresh.c: the fresh blocks of a file on ext4, which a write took and
 * whose data may not be on the disk yet, so that no commit waits for it.
 */

#include "ext2_internal.h"
#include "jbd2.h"

/*
 * A write to a file with an extent tree takes its blocks as unwritten ones, in
 * its own handle, and puts its data into the cache. Until the data is on the
 * disk the volume says that the blocks read as zeros and that the file has its
 * older size, both true after a stop. So the handle's commit need not wait for
 * the data, and an `fsync` does not wait for what another program copies.
 * Linux's ext4 orders its writes the same way (`ext4_should_dioread_nolock`).
 *
 * In memory the file is whole at once: its fresh blocks are kept here, and
 * whoever looks one up finds a written block (`ext2_fresh_see`). They are told
 * to the volume in one of two ways:
 *
 *   ext2_fresh_end   all of them, in handles that name the data to the commit,
 *                    as a write to a file with pointers does: at a close, a
 *                    rename, a link, a cut, a sync and an fsync
 *   ext2_fresh_write those of a file still being written, once their data is
 *                    written, which no commit then waits for: at each turn of
 *                    the flusher and at a sync_file_range
 *
 * They are told from the first on, and the size on the volume goes up with
 * them, so that no written block stands behind it and a stop between two
 * commits leaves the file shorter and not with zeros for its data.
 *
 * No block has to be had for this. An extent with a fresh block has no others
 * (`fresh_fits`) but those taken ahead, which the first way gives back before
 * it, so the whole of it is marked written where it stands. Only the second way
 * may mark a part of one, which can split a node of the tree. It falls back on
 * the first when the volume has no block for that, the leaf no room, or the
 * note none for what is left of a run on both sides (`fresh_splits`).
 *
 * The tree gets no node while the volume lacks a part of the file, but for the
 * block its root moves into. A new leaf could begin behind the size there, and
 * e2fsck takes such a tree for damaged once it has two levels of index blocks.
 * So a write whose blocks would find their leaf full has the file told the
 * first way, and goes to its commit with its data, the leaf and the size
 * (`fresh_fits`); and so has the second way when the rest of an extent would
 * need the leaf (`fresh_splits`).
 *
 * A file that grows by small writes gets blocks ahead of them, behind its end,
 * so that most of its writes find their blocks there and change nothing on the
 * volume (`ext2_ahead_most`). To the volume they are unwritten blocks behind
 * the size, as `fallocate` leaves them, and a stop leaves them so.
 */

/** Give `n`, whose lock the caller holds, a note of fresh blocks, with none in
 * it: 1, or 0 with no memory. */
static int fresh_open(struct ext2_mount *em, struct ext2_node *n)
{
    struct ext2_fresh *f = kzalloc(sizeof(*f));
    uint32_t flags;

    if (!f) {
        return 0;
    }
    f->node = n;
    f->size = n->size;
    flags = spin_lock_irqsave(&em->fresh_lock);
    f->serial = ++em->fresh_serial;
    f->turn = em->fresh_turn;
    f->next = em->fresh;
    f->link = &em->fresh;
    if (f->next) {
        f->next->link = &f->next;
    }
    em->fresh = f;
    n->fresh = f;
    spin_unlock_irqrestore(&em->fresh_lock, flags);
    return 1;
}

/** Forget the fresh blocks of `n`: they are told to the volume, or the file is
 * gone. The caller holds `n`'s lock or its last hold. */
void ext2_fresh_drop(struct ext2_mount *em, struct ext2_node *n)
{
    struct ext2_fresh *f = n->fresh;
    uint32_t flags;

    if (!f) {
        return;
    }
    flags = spin_lock_irqsave(&em->fresh_lock);
    *f->link = f->next;
    if (f->next) {
        f->next->link = f->link;
    }
    n->fresh = 0;
    spin_unlock_irqrestore(&em->fresh_lock, flags);
    kfree(f);
}

/** The first run of `f` that ends behind block `index`, or `f->count`. */
static uint32_t fresh_find(const struct ext2_fresh *f, uint32_t index)
{
    uint32_t i = 0;

    while (i < f->count && index >= f->run[i].first && index - f->run[i].first >= f->run[i].count) {
        i++;
    }
    return i;
}

/** Tell the fresh blocks of `n` in `run`, an unwritten one of the file from
 * block `index` on, as the written ones they are to every reader: `run` ends
 * where they do, or before the first of them. The caller holds `n`'s lock. */
void ext2_fresh_see(const struct ext2_node *n, uint32_t index, struct ext2_run *run)
{
    const struct ext2_fresh *f = n->fresh;
    uint32_t i, left;

    if (!f || !(run->state & EXT2_RUN_UNWRITTEN)) {
        return;
    }
    i = fresh_find(f, index);
    if (i == f->count) {
        return;
    }
    if (index >= f->run[i].first) {
        left = f->run[i].count - (index - f->run[i].first);
        run->state &= ~EXT2_RUN_UNWRITTEN;
    } else {
        left = f->run[i].first - index;
    }
    run->count = run->count < left ? run->count : left;
}

/** Whether block `index` of `n` is an unwritten one that is not fresh, which
 * `fallocate` left or a write that a stop cut short; also when its map cannot
 * be read. */
static int fresh_beside(struct ext2_mount *em, const struct ext2_node *n, uint32_t index)
{
    struct ext2_run run;

    return ext2_map_find(em, n, index, 1, &run) != 0 || (run.state & EXT2_RUN_UNWRITTEN);
}

/**
 * Whether what a write gives `n` in its holes among the blocks [`index`, `end`)
 * may be fresh, with the number of those holes in `*holes`. It may not when an
 * unwritten block that is not fresh is one of them or stands beside them, whose
 * extent the new ones could join, nor when the note has no room for a run in
 * each hole, nor when the leaf for one has no room for its extent, or cannot be
 * read. A hole may take several extents, so `piece_map` asks for each again.
 */
static int fresh_fits(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                      uint32_t end, uint32_t *holes)
{
    uint32_t at = index;

    *holes = 0;
    while (at < end) {
        struct ext2_run run;

        if (ext2_map_find(em, n, at, end - at, &run) != 0 || run.count == 0 ||
            (run.state & EXT2_RUN_UNWRITTEN)) {
            return 0;
        }
        if (run.state & EXT2_RUN_HOLE) {
            if (ext4_extent_full(em, n, at, 1) != 0) {
                return 0;
            }
            ++*holes;
        }
        at += run.count;
    }
    return *holes == 0 ||
           ((n->fresh ? n->fresh->count : 0) + *holes <= EXT2_FRESH_RUNS &&
            (index == 0 || !fresh_beside(em, n, index - 1)) && !fresh_beside(em, n, end));
}

/**
 * Get ready to write the `len` bytes of `n` at `at`, 1 at least: 1 when the
 * blocks they get may be fresh and the file's size may wait with them, for
 * which its note is open. 0 when blocks and size go to the commit with their
 * data, as on a volume without extents and on a strict mount: the file has no
 * fresh blocks then, since those it had are told to the volume here. Or the
 * -errno of that. The caller holds `n`'s lock up to the end of the write and
 * has no handle.
 */
int ext2_fresh_ready(struct ext2_mount *em, struct ext2_node *n, uint64_t at, uint32_t len)
{
    uint32_t end = (uint32_t)((at + len - 1) >> em->block_shift) + 1, holes;

    if (!ext4_has_tree(em, n)) {
        return 0;
    }
    if (ext2_em_strict(em) || !fresh_fits(em, n, (uint32_t)(at >> em->block_shift), end, &holes)) {
        return ext2_fresh_end(em, n);
    }
    if (n->fresh) {
        return 1;
    }
    return (holes != 0 || at + len > n->size) && fresh_open(em, n);
}

/** Note the `count` blocks of `n` from `index` on as fresh, which none of them
 * is: taken unwritten in the caller's handle, or ahead, their data in the
 * cache. `ext2_fresh_ready` found room for them. The caller holds `n`'s lock.
 */
void ext2_fresh_add(struct ext2_node *n, uint32_t index, uint32_t count)
{
    struct ext2_fresh *f = n->fresh;
    uint32_t i = fresh_find(f, index);
    int before = i > 0 && f->run[i - 1].first + f->run[i - 1].count == index;
    int behind = i < f->count && index + count == f->run[i].first;

    f->grown = (index == f->tail ? f->grown : 0) + count;
    f->tail = index + count;
    if (before) {
        f->run[i - 1].count += count;
        if (behind) {
            f->run[i - 1].count += f->run[i].count;
            f->count--;
            k_memmove(&f->run[i], &f->run[i + 1], (f->count - i) * sizeof(f->run[0]));
        }
    } else if (behind) {
        f->run[i].first = index;
        f->run[i].count += count;
    } else {
        k_memmove(&f->run[i + 1], &f->run[i], (f->count - i) * sizeof(f->run[0]));
        f->run[i].first = index;
        f->run[i].count = count;
        f->count++;
    }
}

/** Blocks [`from`, `to`) are fresh no more. 1; or 0 with nothing changed when
 * they lie inside a run and the note has no room for what is left of it on both
 * sides. */
static int fresh_out(struct ext2_fresh *f, uint32_t from, uint32_t to)
{
    uint32_t i = fresh_find(f, from);

    while (i < f->count && f->run[i].first < to) {
        struct ext2_fresh_run *r = &f->run[i];
        uint32_t end = r->first + r->count;

        if (r->first < from && end > to) {
            if (f->count == EXT2_FRESH_RUNS) {
                return 0;
            }
            k_memmove(r + 1, r, (f->count - i) * sizeof(*r));
            f->count++;
            r->count = from - r->first;
            r[1].first = to;
            r[1].count = end - to;
            return 1;
        }
        if (r->first < from) {
            r->count = from - r->first;
            i++;
        } else if (end > to) {
            r->first = to;
            r->count = end - to;
        } else {
            f->count--;
            k_memmove(r, r + 1, (f->count - i) * sizeof(*r));
        }
    }
    return 1;
}

/** The blocks of `n` from `from` on leave the file, and its size on the disk is
 * no larger than the one in memory. A turn of the flusher that wrote their data
 * marks nothing after this (`f->serial`), since the file may get others in
 * their place. The caller holds `n`'s lock. */
void ext2_fresh_cut(struct ext2_mount *em, struct ext2_node *n, uint32_t from)
{
    struct ext2_fresh *f = n->fresh;
    uint32_t flags;

    if (!f) {
        return;
    }
    (void)fresh_out(f, from, 0xFFFFFFFFu);
    k_memset(&f->ahead, 0, sizeof(f->ahead));
    if (f->size > n->size) {
        ext2_node_dirty(n);
        f->size = n->size;
    }
    flags = spin_lock_irqsave(&em->fresh_lock);
    f->serial = ++em->fresh_serial;
    spin_unlock_irqrestore(&em->fresh_lock, flags);
}

/* ---- the blocks taken ahead ---- */

/* The blocks that a file must have got one after the other before it gets any
 * ahead, the most it has at once, and the part they may be of the free blocks
 * that its writer may take, so that none are taken where the last blocks are
 * given out. */
#define AHEAD_FROM  16u
#define AHEAD_MOST  256u
#define AHEAD_SHARE 1024u

/**
 * How many blocks a write at the end of `n` takes behind the `need` it lacks
 * from block `index` on: as many as the file got in one row so far, up to
 * AHEAD_MOST and to the volume's AHEAD_SHARE, so that a file gives back no more
 * than it has. None for a file of fewer than AHEAD_FROM, which would pay more
 * for the give-back than it gained; for a write that is no small part of them;
 * nor for a file that has blocks behind there, whose extent they could join.
 * The caller holds `n`'s lock and its note is open.
 */
uint32_t ext2_ahead_most(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                         uint32_t need)
{
    const struct ext2_fresh *f = n->fresh;
    uint32_t most = f->grown < AHEAD_MOST ? f->grown : AHEAD_MOST, all;
    uint64_t share = ext2_blocks_spare(em, 0) / AHEAD_SHARE;
    struct ext2_run run;

    most = most < share ? most : (uint32_t)share;
    if (index != f->tail || f->grown < AHEAD_FROM || need > most / 4) {
        return 0;
    }
    all = need + most + 1;
    if (index > 0xFFFFFFFFu - all || ext2_map_find(em, n, index, all, &run) != 0 ||
        !(run.state & EXT2_RUN_HOLE) || run.count < all) {
        return 0;
    }
    return most;
}

/** Note the `count` blocks at `phys`, which `n` has behind its last from
 * `index` on, as taken ahead; 0 for the place alone. The caller holds `n`'s
 * lock and gives the file the size that ends before them. */
void ext2_ahead_keep(struct ext2_node *n, uint32_t index, ext2_blk_t phys, uint32_t count)
{
    struct ext2_ahead *a = &n->fresh->ahead;

    a->phys = phys;
    a->first = index;
    a->count = count;
    n->fresh->idle = 0;
}

/**
 * How many of the `len` bytes that a write has for `n` from byte `at` on go
 * behind the file's end into its last block and those taken ahead, so that the
 * volume need not change for them. 0 when the write is not at the end or there
 * is no such block, and when it needs more than the last block and none was
 * taken ahead or the note has no room for them. The caller holds `n`'s lock.
 */
uint32_t ext2_ahead_reach(const struct ext2_mount *em, const struct ext2_node *n, uint64_t at,
                          uint32_t len)
{
    const struct ext2_fresh *f = n->fresh;
    uint64_t end, room;

    if (!f || f->ahead.phys == 0 || at != n->size || ext2_em_strict(em)) {
        return 0;
    }
    end = (uint64_t)f->ahead.first << em->block_shift;
    if (at > end || end - at >= em->block_size) {
        return 0;
    }
    if (len > end - at && f->count == EXT2_FRESH_RUNS &&
        f->run[f->count - 1].first + f->run[f->count - 1].count != f->ahead.first) {
        return 0;
    }
    room = end - at + ((uint64_t)f->ahead.count << em->block_shift);
    if (len <= room) {
        return len;
    }
    return f->ahead.count > 0 ? (uint32_t)room : 0;
}

/** The first `count` blocks taken ahead for `n` have data in the cache now:
 * they are fresh. The caller holds `n`'s lock. */
void ext2_ahead_use(struct ext2_node *n, uint32_t count)
{
    struct ext2_ahead *a = &n->fresh->ahead;

    ext2_fresh_add(n, a->first, count);
    a->first += count;
    a->phys += count;
    a->count -= count;
    n->fresh->idle = 0;
}

/**
 * Give back the blocks taken ahead for `n`, in handles of their own. The caller
 * holds `n`'s lock, or the mount's gate, is admitted and has no handle. 0, also
 * with none; or -errno, after which those left are still noted, for the next
 * call to give back, unless the node is fenced.
 */
int ext2_ahead_back(struct ext2_mount *em, struct ext2_node *n)
{
    struct ext2_ahead was;
    uint32_t end;
    int rc;

    if (!n->fresh) {
        return 0;
    }
    was = n->fresh->ahead;
    end = was.first + was.count;
    k_memset(&n->fresh->ahead, 0, sizeof(n->fresh->ahead));
    rc = was.count > 0 ? ext4_extent_trim(em, n, was.first, &end) : 0;
    if (rc != 0 && end > was.first && !n->fenced) {
        ext2_ahead_keep(n, was.first, was.phys, end - was.first);
    }
    return rc;
}

/** The next file with blocks ahead that the call-back of number `call` has not
 * had, held for the caller, or NULL. Their count is read without the file's
 * lock and may be an old one. */
static struct ext2_node *ahead_next(struct ext2_mount *em, uint32_t call)
{
    uint32_t flags = spin_lock_irqsave(&em->fresh_lock);
    struct ext2_node *n = 0;
    struct ext2_fresh *f;

    for (f = em->fresh; f && !n; f = f->next) {
        if ((int32_t)(call - f->call) > 0 && *(volatile uint32_t *)&f->ahead.count > 0) {
            f->call = call;
            n = ext2_node_hold_live(f->node) ? f->node : 0;
        }
    }
    spin_unlock_irqrestore(&em->fresh_lock, flags);
    return n;
}

/**
 * Have the files of the mount give back what they have ahead, for a caller that
 * found no block: 1 when some came back, which it may take at once, or 0. A
 * file whose lock another thread has is passed over, since the caller holds
 * locks of files or directories, one at least, and may wait for no other. It is
 * admitted and has no handle.
 */
int ext2_ahead_call(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->fresh_lock), call = ++em->fresh_call;
    struct ext2_node *n;
    int back = 0;

    spin_unlock_irqrestore(&em->fresh_lock, flags);
    while ((n = ahead_next(em, call)) != 0) {
        int mine = sleep_lock_held(&n->lock);

        if (mine || sleep_lock_try_seen(&n->lock)) {
            int some = n->fresh && n->fresh->ahead.count > 0 && !n->fenced;

            back |= some && ext2_ahead_back(em, n) == 0;
            if (!mine) {
                ext2_node_unlock(n);
            }
        }
        ext2_put(em->mnt, n);
    }
    return back;
}

/* ---- the fresh blocks told to the volume ---- */

/* The room of one change of the map with the inode's store. */
#define FRESH_ROOM (EXT2_MAP_ROOM + EXT2_STORE_ROOM)

/** Have the size of `n` on the volume be `size` at the next store, unless it is
 * larger. */
static void fresh_reach(struct ext2_node *n, uint64_t size)
{
    if (n->fresh->size < size) {
        ext2_node_dirty(n);
        n->fresh->size = size;
    }
}

/** Ask whether the leaf and the note of `n` have room for what is left when the
 * blocks [`index`, `stop`) of its run `i` are marked. An extent that keeps
 * blocks beside those, of the run or taken ahead, becomes up to three. In a
 * full note a run that begins before those marked must end with them, in one
 * extent. 0; -ENOSPC when the leaf has no room, or a part of the run would be
 * left on both sides, for which `fresh_out` has none; or -errno. */
static int fresh_splits(struct ext2_mount *em, const struct ext2_node *n, uint32_t i,
                        uint32_t index, uint32_t stop)
{
    const struct ext2_fresh *f = n->fresh;
    const struct ext2_fresh_run *r = &f->run[i];
    uint32_t end = r->first + r->count;
    struct ext2_run run;
    int rc;

    if (r->first < index || end > stop || (f->ahead.count > 0 && f->ahead.first == end)) {
        rc = ext4_extent_full(em, n, index, 2);
        if (rc != 0) {
            return rc > 0 ? -ENOSPC : rc;
        }
    }
    if (r->first == index || f->count < EXT2_FRESH_RUNS) {
        return 0;
    }
    if (end > stop) {
        return -ENOSPC;
    }
    rc = ext2_map_find(em, n, index, stop - index, &run);
    return rc == 0 && run.count < stop - index ? -ENOSPC : rc;
}

/**
 * Mark written the fresh blocks of `n` among the `count` from `index` on, in
 * the caller's handle, and store the inode after each extent with a size that
 * covers it, up to `size`, so that the handle may end between two
 * (`ext2_tx_room`) and leave the volume whole. No block is passed over, since
 * the size that covers a later one would cover it too. 0; -ENOSPC when the
 * volume has no block for the split of an extent, or its leaf or the note no
 * room for it (`fresh_splits`); or -errno. After an error the blocks marked so
 * far are no longer fresh, and the size covers those alone.
 */
static int fresh_mark(struct ext2_mount *em, struct ext2_node *n, uint32_t index, uint32_t count,
                      uint64_t size)
{
    uint32_t end = index + count;
    uint64_t reached;
    int rc = 0;

    while (rc == 0) {
        struct ext2_fresh *f = n->fresh;
        uint32_t i = fresh_find(f, index), stop;
        struct ext2_run run;

        if (i == f->count || f->run[i].first >= end) {
            break;
        }
        index = index > f->run[i].first ? index : f->run[i].first;
        stop = f->run[i].first + f->run[i].count;
        stop = stop < end ? stop : end;
        rc = fresh_splits(em, n, i, index, stop);
        rc = rc == 0 ? ext2_map(em, n, index, stop - index, EXT2_MAP_WRITTEN, &run) : rc;
        if (rc == 0 && (run.count == 0 || run.count > stop - index)) {
            rc = -EIO;
        }
        if (rc == 0) {
            (void)fresh_out(f, index, index + run.count);
            index += run.count;
            reached = (uint64_t)index << em->block_shift;
            fresh_reach(n, reached < size ? reached : size);
            rc = ext2_inode_store(em, n);
            ext2_tx_note(em, n, 1);
        }
        if (rc == 0) {
            rc = ext2_tx_room(em, FRESH_ROOM, 0);
            rc = rc == 1 ? 0 : rc;
        }
    }
    return rc;
}

/** Give the inode of `n` the size `size` on the disk, unless it has a larger
 * one there, in the caller's handle, and forget the note once nothing is left
 * to tell and no block is ahead. 0 or -errno. */
static int fresh_size(struct ext2_mount *em, struct ext2_node *n, uint64_t size)
{
    struct ext2_fresh *f = n->fresh;
    int rc;

    fresh_reach(n, size);
    rc = ext2_inode_store(em, n);
    if (rc == 0 && f->count == 0 && f->size >= n->size && f->ahead.count == 0) {
        ext2_fresh_drop(em, n);
    }
    return rc;
}

/**
 * Tell the volume all the fresh blocks of `n` and its size, once those taken
 * ahead are given back. The first handle with a fresh block names the file's
 * data, all of it, so the commit of that one, which comes before those of any
 * others, has it on the disk first. The caller holds `n`'s lock, or the mount's
 * gate, is admitted and has no handle. 0, also with nothing to tell; or -errno,
 * with what is not told still fresh.
 */
int ext2_fresh_end(struct ext2_mount *em, struct ext2_node *n)
{
    struct ext2_tx tx;
    int rc;

    if (!n->fresh) {
        return 0;
    }
    if (n->fenced) {
        return -EIO;
    }
    rc = ext2_ahead_back(em, n);
    rc = rc == 0 ? ext2_tx_begin(em, &tx, FRESH_ROOM, 0) : rc;
    if (rc != 0) {
        return rc;
    }
    rc = ext2_tx_data(em, n, 0, n->size);
    rc = rc == 0 ? fresh_mark(em, n, 0, 0xFFFFFFFFu, n->size) : rc;
    rc = rc == 0 ? fresh_size(em, n, n->size) : rc;
    ext2_tx_end(&tx);
    return rc;
}

/** `ext2_fresh_end` for a caller that is not admitted yet and holds no handle,
 * before it names `n` anew, which it does not after an error: the name could be
 * on the disk without the data. The caller may hold `n`'s lock. 0, also on a
 * mount that does not write, where no name changes; or -errno. */
int ext2_fresh_place(struct ext2_mount *em, struct ext2_node *n)
{
    int rc = 0;

    if (n->fresh) {
        ext2_em_enter_node(em, n);
        rc = ext2_writes(em) ? ext2_fresh_end(em, n) : 0;
        ext2_em_finish_node(em, n);
    }
    return rc;
}

/**
 * Tell the volume the fresh blocks of `n` at a close, as `ext2_fresh_end` does.
 * A file without a name that can get none has nobody to read it after a stop,
 * so its blocks stay fresh. So do those of a file whose closer holds a file's
 * lock, or comes while a remount has the gate closed: the last put, the next
 * sync or the flusher tells them.
 */
void ext2_fresh_close(struct ext2_mount *em, struct ext2_node *n)
{
    if (!n->fresh || (n->unlinked && !n->linkable) || ext2_file_locks_held()) {
        return;
    }
    ext2_node_lock(n);
    if (!ext2_em_admit(em)) {
        ext2_node_unlock(n);
        return;
    }
    if (ext2_writes(em) && ext2_fresh_end(em, n) != 0) {
        klog(KLOG_WARN, "ext2", "inode %d: its new blocks are not marked at its close",
             (int)n->ino);
    }
    ext2_em_finish_node(em, n);
}

/* ---- the flusher's turn ---- */

/* The longest wait of the flusher for a file that is being written, in
 * milliseconds. The next turn tries the file again. */
#define FRESH_WAIT_MS 1000

/** The lock of `n` for the flusher, inside admission: 1, or 0 without either
 * when the wait took too long or a remount has the gate closed. */
static int fresh_enter(struct ext2_mount *em, struct ext2_node *n)
{
    if (sleep_lock_take_until(&n->lock, tick_count() + MS_TO_TICKS(FRESH_WAIT_MS)) != 0) {
        return 0;
    }
    if (ext2_em_admit(em)) {
        return 1;
    }
    ext2_node_unlock(n);
    return 0;
}

/** Mark written the fresh blocks that `n` had when `seen` was copied, whose
 * data is on the disk since, in handles that name no data, and give the inode
 * the size of then. The caller holds `n`'s lock and is admitted. 0 or -errno.
 */
static int fresh_mark_seen(struct ext2_mount *em, struct ext2_node *n,
                           const struct ext2_fresh *seen, uint64_t size)
{
    struct ext2_tx tx;
    int rc = ext2_tx_begin(em, &tx, FRESH_ROOM, 0);
    uint32_t i;

    if (rc != 0) {
        return rc;
    }
    for (i = 0; rc == 0 && i < seen->count; i++) {
        rc = fresh_mark(em, n, seen->run[i].first, seen->run[i].count, size);
    }
    rc = rc == 0 ? fresh_size(em, n, size) : rc;
    ext2_tx_end(&tx);
    return rc;
}

/**
 * Write the data of file `n` that is in the cache now and then tell the volume
 * the blocks that had it, as Linux's ext4 marks an extent written once its
 * write has ended. The file's writer goes on meanwhile: the data goes out with
 * no lock held, and what is written after the look is the next call's. The
 * caller holds `n`, no lock and no handle, and is not admitted. Nothing is done
 * while the file's lock stays taken for FRESH_WAIT_MS or a remount has the gate
 * closed, and no failure is told here: the blocks stay fresh, and the data's is
 * recorded where it arose.
 * Without a block for the split of an extent, or room for it in the leaf and in
 * the note, all of the file's is told, with the commit waiting for it. A file
 * that did not grow since the turn before gives back the blocks it has ahead.
 */
void ext2_fresh_write(struct ext2_mount *em, struct ext2_node *n)
{
    struct ext2_fresh seen;
    uint64_t size;
    int rc, there;

    if (!fresh_enter(em, n)) {
        return;
    }
    size = n->size;
    there = n->fresh && !n->fenced && ext2_writes(em) &&
            (!n->fresh->idle || ext2_ahead_back(em, n) == 0);
    if (there) {
        n->fresh->idle = 1;
        there = !n->unlinked || n->linkable;
        seen = *n->fresh;
    }
    ext2_em_finish_node(em, n);
    if (!there || ext2_commit_data(em, n->ino, 0, ~(uint64_t)0, ~(uint64_t)0) != 0 ||
        !fresh_enter(em, n)) {
        return;
    }
    if (n->fresh && n->fresh->serial == seen.serial && !n->fenced && ext2_writes(em)) {
        rc = fresh_mark_seen(em, n, &seen, size);
        if (rc == -ENOSPC) {
            rc = ext2_fresh_end(em, n);
        }
        if (rc != 0) {
            klog(KLOG_WARN, "ext2", "inode %d: its new blocks are not marked: %d", (int)n->ino, rc);
        }
    }
    ext2_em_finish_node(em, n);
}

/** The next file with fresh blocks that turn `turn` has not had, held for the
 * caller, or NULL. */
static struct ext2_node *fresh_next(struct ext2_mount *em, uint32_t turn)
{
    uint32_t flags = spin_lock_irqsave(&em->fresh_lock);
    struct ext2_node *n = 0;
    struct ext2_fresh *f;

    for (f = em->fresh; f && !n; f = f->next) {
        if (f->turn != turn) {
            f->turn = turn;
            n = ext2_node_hold_live(f->node) ? f->node : 0;
        }
    }
    spin_unlock_irqrestore(&em->fresh_lock, flags);
    return n;
}

/**
 * The flusher's turn on the mount: each file with fresh blocks has its data
 * written and the blocks told to the volume (`ext2_fresh_write`), so that a
 * stop takes back a file that stays open by no more than a turn and a commit.
 * A file that gets its first fresh block meanwhile is the next turn's. The
 * caller holds no lock and is not admitted.
 */
void ext2_fresh_turn(struct ext2_mount *em)
{
    struct ext2_node *n;
    uint32_t flags, turn;

    flags = spin_lock_irqsave(&em->fresh_lock);
    turn = ++em->fresh_turn;
    spin_unlock_irqrestore(&em->fresh_lock, flags);
    while (ext2_writes(em) && (n = fresh_next(em, turn)) != 0) {
        ext2_fresh_write(em, n);
        ext2_put(em->mnt, n);
    }
}
