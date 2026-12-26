/*
 * ext2_orphan.c: the files a mount must end after a stop, in both forms ext4
 * has: the list through the inodes and the orphan file.
 */

#include "ext2_internal.h"
#include "crc32c.h"

/* The superblock's fields for the orphans, from its start, and an inode's
 * deletion time, which on the list has the next inode's number. */
#define SB_JOURNAL_INO 224
#define SB_LAST_ORPHAN 232
#define SB_ORPHAN_FILE 640
#define INODE_DTIME    20

/* A block of the orphan file ends with its magic and its checksum. */
#define ORPHAN_MAGIC 0x0B10CA04u
#define ORPHAN_TAIL  8u

/* The room of a cut's first handle, which stores the inode, and of its last,
 * which takes the note back: the inode's table block, and the superblock, where
 * the store of a file of 2 GiB sets `large_file`. */
#define CUT_BLOCKS     2
#define CUT_END_BLOCKS (2 + EXT2_ORPHAN_ROOM)

static struct sleep_lock_record orphan_record = SLEEP_LOCK_RECORD("ext2 orphans");
#ifdef RACH2_LOCKDEP
static struct lockdep_key orphan_layer[BLOCK_MAX_DEPTH];
#endif

/* What `ext2_orphan_end` did, for its records. */
struct orphan_tally {
    uint32_t removed, cut, bad;
};

void ext2_orphans_init(struct ext2_mount *em)
{
    sleep_lock_init(&em->orphans.lock, &orphan_record, SLEEP_LOCK_FILE);
#ifdef RACH2_LOCKDEP
    ext2_lock_layer(&em->orphans.lock, em->lockdep_depth, orphan_layer);
#endif
    spin_lock_init(&em->orphans.look, "ext2 orphans");
}

/* ---- the orphans in memory ---- */

/** The orphan `ino` of `all`, or NULL; none has the number 0. The caller holds
 * `all->look`. */
static struct ext2_orphan *orphan_find(const struct ext2_orphans *all, uint32_t ino)
{
    struct ext2_orphan *o = all->chains[ino & (EXT2_ORPHAN_CHAINS - 1)];

    while (o && o->ino != ino) {
        o = o->chain;
    }
    return o;
}

/** `orphan_find` under `all->look`. The note stays while the caller holds what
 * keeps it: `all->lock` for one on the list, its file's lock for any. */
static struct ext2_orphan *orphan_look(struct ext2_orphans *all, uint32_t ino)
{
    uint32_t flags = spin_lock_irqsave(&all->look);
    struct ext2_orphan *o = orphan_find(all, ino);

    spin_unlock_irqrestore(&all->look, flags);
    return o;
}

/** Put `o` in its chain. The caller holds `all->lock` for one on the list. */
static void orphan_keep(struct ext2_orphans *all, struct ext2_orphan *o)
{
    struct ext2_orphan **chain = &all->chains[o->ino & (EXT2_ORPHAN_CHAINS - 1)];
    uint32_t flags = spin_lock_irqsave(&all->look);

    o->chain = *chain;
    *chain = o;
    all->noted++;
    spin_unlock_irqrestore(&all->look, flags);
}

/** Take `o` out of its chain and free it. The caller holds `all->lock` for one
 * on the list. */
static void orphan_drop(struct ext2_orphans *all, struct ext2_orphan *o)
{
    struct ext2_orphan **link = &all->chains[o->ino & (EXT2_ORPHAN_CHAINS - 1)];
    uint32_t flags = spin_lock_irqsave(&all->look);

    while (*link != o) {
        link = &(*link)->chain;
    }
    *link = o->chain;
    all->noted--;
    spin_unlock_irqrestore(&all->look, flags);
    kfree(o);
}

int ext2_orphan_noted(struct ext2_mount *em, uint32_t ino)
{
    struct ext2_orphans *all = &em->orphans;
    uint32_t flags = spin_lock_irqsave(&all->look);
    int noted = orphan_find(all, ino) != 0;

    spin_unlock_irqrestore(&all->look, flags);
    return noted;
}

uint32_t ext2_orphan_next(struct ext2_mount *em, uint32_t ino)
{
    struct ext2_orphans *all = &em->orphans;
    const struct ext2_orphan *o;
    uint32_t next = 0, flags;

    if (*(volatile uint32_t *)&all->noted == 0) {
        return 0;
    }
    flags = spin_lock_irqsave(&all->look);
    o = orphan_find(all, ino);
    if (o) {
        next = o->next;
    }
    spin_unlock_irqrestore(&all->look, flags);
    return next;
}

int ext2_orphan_ending(const struct ext2_mount *em, uint32_t ino)
{
    return em->journal && ino != 0 && em->orphans.ending == ino;
}

/* ---- the list on the volume ---- */

/** Hold the superblock's block for `use` and point `*sb` at its fields. 0, or
 * the errors of `ext2_meta_get`. */
static int orphan_super_get(struct ext2_mount *em, int use, struct ext2_meta *m, uint8_t **sb)
{
    int rc = ext2_meta_get(em, META_SUPER, 0, 1024u >> em->block_shift, use, m);

    if (rc == 0) {
        *sb = m->data + (1024u & (em->block_size - 1));
    }
    return rc;
}

/** Make `ino` the head of the list, or 0 to empty it, in the caller's handle
 * and under the orphans' lock. 0, or -errno with the head as it was. */
static int orphan_head_put(struct ext2_mount *em, uint32_t ino)
{
    struct ext2_meta m;
    uint8_t *sb;
    int rc = orphan_super_get(em, META_CHANGE, &m, &sb);

    if (rc != 0) {
        return rc;
    }
    LE32_PUT(sb + SB_LAST_ORPHAN, ino);
    rc = ext2_meta_put(&m, 1);
    if (rc == 0) {
        em->orphans.head = ino;
    }
    return rc;
}

/**
 * Make `next` the number after inode `ino` on the list, in its `i_dtime` and,
 * for a neighbour the mount has a note of, in `o`, both in one hold of the
 * table block, so that a store of that inode by another thread has either the
 * old number and is overwritten here, or the new one (`ext2_orphan_next`). In
 * the caller's handle and under the orphans' lock. 0 or -errno with nothing
 * changed.
 */
static int orphan_next_put(struct ext2_mount *em, uint32_t ino, struct ext2_orphan *o,
                           uint32_t next)
{
    struct ext2_meta m;
    uint64_t at;
    uint32_t flags;
    int rc = ext2_slot_at(em, READ_SLOT, ino, &at);

    if (rc == 0) {
        rc = ext2_meta_get(em, META_INODE, ino, at >> em->block_shift, META_CHANGE, &m);
    }
    if (rc != 0) {
        return rc;
    }
    LE32_PUT(m.data + ((uint32_t)at & (em->block_size - 1)) + INODE_DTIME, next);
    if (o) {
        flags = spin_lock_irqsave(&em->orphans.look);
        o->next = next;
        spin_unlock_irqrestore(&em->orphans.look, flags);
    }
    return ext2_meta_put(&m, 1);
}

/** Put `o` at the head of the list: its own `i_dtime` first, which alone
 * changes nothing of the list, then the superblock. 0 or -errno. */
static int orphan_list_add(struct ext2_mount *em, struct ext2_orphan *o)
{
    struct ext2_orphans *all = &em->orphans;
    struct ext2_orphan *after = orphan_look(all, all->head);
    int rc = orphan_next_put(em, o->ino, 0, all->head);

    o->next = all->head;
    if (rc == 0) {
        rc = orphan_head_put(em, o->ino);
    }
    if (rc == 0 && after) {
        after->before = o;
    }
    return rc;
}

/** Take `o` off the list: what named it names the one after it. Its own
 * `i_dtime` is the caller's to store. 0 or -errno with nothing changed. */
static int orphan_list_del(struct ext2_mount *em, const struct ext2_orphan *o)
{
    struct ext2_orphan *after = orphan_look(&em->orphans, o->next);
    int rc = o->before ? orphan_next_put(em, o->before->ino, o->before, o->next)
                       : orphan_head_put(em, o->next);

    if (rc == 0 && after) {
        after->before = o->before;
    }
    return rc;
}

/* ---- the orphan file ---- */

/** The checksum of the block of the orphan file at `m`: over its number on the
 * volume and its entries, from the seed of the file's inode. */
static uint32_t orphan_block_sum(const struct ext2_meta *m)
{
    const struct ext2_mount *em = m->em;
    uint8_t blk[8];
    uint32_t sum;

    LE32_PUT(blk, (uint32_t)m->blk);
    LE32_PUT(blk + 4, (uint32_t)(m->blk >> 32));
    sum = crc32c(em->orphans.seed, blk, sizeof(blk));
    return crc32c(sum, m->data, em->block_size - ORPHAN_TAIL);
}

int ext2_orphan_check(const struct ext2_meta *m)
{
    const uint8_t *tail = m->data + m->em->block_size - ORPHAN_TAIL;

    if (ext2_le32(tail) != ORPHAN_MAGIC) {
        klog(KLOG_WARN, "ext2", "orphan file: block %llu: bad magic", (uint64_t)m->blk);
        return -EIO;
    }
    if (m->em->csum.on && ext2_le32(tail + 4) != orphan_block_sum(m)) {
        klog(KLOG_WARN, "ext2", "orphan file: block %llu: bad checksum", (uint64_t)m->blk);
        return -EIO;
    }
    return 0;
}

void ext2_orphan_seal(struct ext2_meta *m)
{
    if (m->em->csum.on) {
        uint32_t sum = orphan_block_sum(m);

        LE32_PUT(m->data + m->em->block_size - 4, sum);
    }
}

/** Hold block `i` of the orphan file for `use`. A block that cannot be read or
 * is damaged is reported to the mount's policy. 0 or -errno. */
static int orphan_block_get(struct ext2_mount *em, uint32_t i, int use, struct ext2_meta *m)
{
    struct ext2_orphans *all = &em->orphans;
    int rc = ext2_meta_get(em, META_ORPHAN, all->file_ino, all->blocks[i], use, m);

    if (rc == -EIO) {
        klog(KLOG_WARN, "ext2", "orphan file: block %llu cannot be used", (uint64_t)all->blocks[i]);
        ext2_mark_error(em);
    }
    return rc;
}

/** The first place at or after `from` of the held block `m` whose number is 0,
 * or with `taken` one that is not; the count of places when there is none. */
static uint32_t orphan_place(const struct ext2_meta *m, uint32_t from, int taken)
{
    uint32_t per = m->em->orphans.per;

    while (from < per && (ext2_le32(m->data + from * 4) != 0) != taken) {
        from++;
    }
    return from;
}

/** Take a free place of the orphan file off its block's count, looked for from
 * the block of the running processor on, so that processors change blocks of
 * their own and short-lived orphans one block, as in Linux's
 * `ext4_orphan_file_add`. The block's number in the file, or `all->count` when
 * no block has a place. */
static uint32_t orphan_room_take(struct ext2_orphans *all)
{
    uint32_t flags = spin_lock_irqsave(&all->look);
    uint32_t i = all->count != 0 ? (uint32_t)arch_cpu_id() % all->count : 0, tried;

    for (tried = 0; tried < all->count && all->room[i] == 0; tried++) {
        i = i + 1 < all->count ? i + 1 : 0;
    }
    if (tried == all->count) {
        i = all->count;
    } else {
        all->room[i]--;
    }
    spin_unlock_irqrestore(&all->look, flags);
    return i;
}

/** Count a place of block `i` of the orphan file as free. */
static void orphan_room_give(struct ext2_orphans *all, uint32_t i)
{
    uint32_t flags = spin_lock_irqsave(&all->look);

    all->room[i]++;
    spin_unlock_irqrestore(&all->look, flags);
}

/** Put `o` in a free place of the orphan file. 0; 1 when the file is full, or
 * there is none, for the list to take it; or -errno. A block without the place
 * its count promised, which is reported, is not looked at again for it. */
static int orphan_file_add(struct ext2_mount *em, struct ext2_orphan *o)
{
    struct ext2_orphans *all = &em->orphans;
    struct ext2_meta m;
    uint32_t i = orphan_room_take(all), place;
    int rc;

    if (i == all->count) {
        return 1;
    }
    rc = orphan_block_get(em, i, META_CHANGE, &m);
    if (rc != 0) {
        orphan_room_give(all, i);
        return rc;
    }
    place = orphan_place(&m, 0, 0);
    if (place == all->per) {
        (void)ext2_meta_put(&m, 0);
        klog(KLOG_WARN, "ext2", "orphan file: block %llu is full, with a place counted free",
             (uint64_t)all->blocks[i]);
        ext2_mark_error(em);
        return -EIO;
    }
    LE32_PUT(m.data + place * 4, o->ino);
    rc = ext2_meta_put(&m, 1);
    if (rc != 0) {
        orphan_room_give(all, i);
        return rc;
    }
    o->slot = i * all->per + place + 1;
    return 0;
}

/** Free the place of `o` in the orphan file. 0 or -errno. */
static int orphan_file_del(struct ext2_mount *em, const struct ext2_orphan *o)
{
    struct ext2_orphans *all = &em->orphans;
    struct ext2_meta m;
    uint32_t i = (o->slot - 1) / all->per;
    int rc = orphan_block_get(em, i, META_CHANGE, &m);

    if (rc != 0) {
        return rc;
    }
    LE32_PUT(m.data + (o->slot - 1) % all->per * 4, 0);
    rc = ext2_meta_put(&m, 1);
    if (rc == 0) {
        orphan_room_give(all, i);
    }
    return rc;
}

int ext2_orphan_file_empty(struct ext2_mount *em)
{
    struct ext2_orphans *all = &em->orphans;
    uint32_t flags = spin_lock_irqsave(&all->look);
    uint32_t i;

    for (i = 0; i < all->count && all->room[i] == all->per; i++) {
    }
    i = i == all->count;
    spin_unlock_irqrestore(&all->look, flags);
    return (int)i;
}

/* ---- the orphans at work ---- */

/**
 * Note on the volume, in the caller's handle, that `n` is to be ended at the
 * next mount if this one stops: a file whose last name is gone and which is
 * open still, or one whose truncation takes several handles. Called before the
 * handle that takes the name or begins the truncation ends. A second call for
 * one noted already does nothing. The orphan file has it, or the list when that
 * is full or the volume has none.
 *
 * The caller has `n`'s lock, room for EXT2_ORPHAN_ROOM blocks beside `n`'s
 * table block, and no buffer. 0, also without a journal, where the check of the
 * volume finds such files, and for a fenced node, which stays for e2fsck; or
 * -errno with no note, after which the caller stores `n` before its handle
 * ends, since its `i_dtime` may have changed. Memory for the note is waited for
 * (`ext2_memory_wait`), since a caller that has taken the last name goes on
 * without it: -ENOMEM is for a device that has failed or gone.
 */
int ext2_orphan_add(struct ext2_mount *em, struct ext2_node *n)
{
    struct ext2_orphans *all = &em->orphans;
    struct ext2_orphan *o;
    int rc;

    if (!em->journal || n->fenced || ext2_orphan_noted(em, n->ino)) {
        return 0;
    }
    do {
        o = kzalloc(sizeof(*o));
    } while (!o && ext2_memory_wait(em));
    if (!o) {
        return -ENOMEM;
    }
    o->ino = n->ino;
    rc = orphan_file_add(em, o);
    if (rc == 0) {
        orphan_keep(all, o);
    } else if (rc > 0) {
        sleep_lock_take(&all->lock);
        rc = orphan_list_add(em, o);
        if (rc == 0) {
            orphan_keep(all, o);
        }
        sleep_lock_give(&all->lock);
    }
    if (rc != 0) {
        ext2_node_dirty(n);
        kfree(o);
    }
    return rc;
}

/**
 * Take the note of `ext2_orphan_add` back, in the handle that ends the file's
 * truncation, frees its inode or gives it a name again. The caller stores or
 * frees the inode in that handle after this call, which marks the node, since
 * the inode of one that was on the list still has the next one's number. The
 * end of a truncation leaves the note of a file without a link, whose last put
 * needs it. Nothing for a file with no note. The caller has `n`'s lock, room
 * for EXT2_ORPHAN_ROOM blocks and no buffer. 0, or -errno with the note as it
 * was.
 */
int ext2_orphan_del(struct ext2_mount *em, struct ext2_node *n)
{
    struct ext2_orphans *all = &em->orphans;
    struct ext2_orphan *o = em->journal ? orphan_look(all, n->ino) : NULL;
    int rc;

    if (!o) {
        return 0;
    }
    if (o->slot) {
        rc = orphan_file_del(em, o);
        if (rc == 0) {
            orphan_drop(all, o);
        }
        return rc;
    }
    sleep_lock_take(&all->lock);
    rc = orphan_list_del(em, o);
    ext2_node_dirty(n);
    if (rc == 0) {
        orphan_drop(all, o);
    }
    sleep_lock_give(&all->lock);
    return rc;
}

/** Zero the bytes past the end of the regular file `n` in its last block, which
 * a growth would otherwise read back, in the caller's handle. 0 or -errno. */
static int orphan_tail_zero(struct ext2_mount *em, struct ext2_node *n)
{
    uint32_t in = (uint32_t)n->size & (em->block_size - 1);

    if (in == 0 || (n->mode & S_IFMT_) != S_IFREG_) {
        return 0;
    }
    return ext2_bytes_zero(em, n, n->size, em->block_size - in);
}

int ext2_orphan_cut(struct ext2_mount *em, struct ext2_node *n)
{
    uint64_t keep = n->size >> em->block_shift;
    struct ext2_tx tx;
    int rc = ext2_tx_begin(em, &tx, CUT_BLOCKS, 0);

    if (rc != 0) {
        return rc;
    }
    if (keep < 0xFFFFFFFFu) {
        rc = orphan_tail_zero(em, n);
    }
    keep += ((uint32_t)n->size & (em->block_size - 1)) != 0;
    ext2_tx_end(&tx);
    if (rc == 0 && keep < 0xFFFFFFFFu) {
        rc = ext2_unmap(em, n, (uint32_t)keep, 0xFFFFFFFFu);
    }
    if (rc != 0 || n->nlink == 0) {
        return rc;
    }
    rc = ext2_tx_begin(em, &tx, CUT_END_BLOCKS, 0);
    if (rc == 0) {
        rc = ext2_orphan_del(em, n);
        if (rc == 0) {
            rc = ext2_inode_store(em, n);
        }
        ext2_tx_end(&tx);
    }
    return rc;
}

/* ---- the orphans at a mount ---- */

void ext2_orphan_close(struct ext2_mount *em)
{
    struct ext2_orphans *all = &em->orphans;
    uint32_t i;

    sleep_lock_take(&all->lock);
    for (i = 0; i < EXT2_ORPHAN_CHAINS; i++) {
        while (all->chains[i]) {
            orphan_drop(all, all->chains[i]);
        }
    }
    if (all->blocks) {
        kfree_pages(all->blocks, 1);
    }
    kfree(all->room);
    all->blocks = 0;
    all->room = 0;
    all->count = 0;
    all->file_ino = 0;
    all->journal_ino = 0;
    all->head = 0;
    sleep_lock_give(&all->lock);
}

/** Whether block `blk` is among the first `n` of `blocks`. */
static int orphan_block_twice(const uint64_t *blocks, uint32_t n, uint64_t blk)
{
    while (n > 0 && blocks[n - 1] != blk) {
        n--;
    }
    return n > 0;
}

/** Find the blocks of the orphan file, whose inode is `n`, on the volume: each
 * there, written, and no other's place too. 0; -EIO, logged; or -errno. */
static int orphan_file_map(struct ext2_mount *em, struct ext2_node *n)
{
    struct ext2_orphans *all = &em->orphans;
    struct ext2_run run;
    uint32_t i = 0, k;
    int rc;

    while (i < all->count) {
        rc = ext2_map(em, n, i, all->count - i, EXT2_MAP_FIND, &run);
        if (rc != 0) {
            return rc;
        }
        if ((run.state & (EXT2_RUN_HOLE | EXT2_RUN_UNWRITTEN)) || run.count == 0) {
            klog(KLOG_WARN, "ext2", "orphan file: block %d of the file is not there", (int)i);
            return -EIO;
        }
        for (k = 0; k < run.count && i < all->count; k++, i++) {
            if (orphan_block_twice(all->blocks, i, run.phys + k)) {
                klog(KLOG_WARN, "ext2", "orphan file: block %llu is in it twice",
                     (uint64_t)run.phys + k);
                return -EIO;
            }
            all->blocks[i] = run.phys + k;
        }
    }
    return 0;
}

/** Judge the inode `n` of the orphan file, find its blocks, and count the free
 * places of each. 0; -EIO, logged; or -errno. */
static int orphan_file_load(struct ext2_mount *em, struct ext2_node *n)
{
    struct ext2_orphans *all = &em->orphans;
    uint8_t le[8];
    uint32_t i, place;
    int rc;

    if ((n->mode & S_IFMT_) != S_IFREG_ || n->nlink == 0 ||
        ((uint32_t)n->size & (em->block_size - 1)) != 0 ||
        n->size > (uint64_t)EXT2_ORPHAN_FILE_MOST << em->block_shift) {
        klog(KLOG_WARN, "ext2", "orphan file: inode %d is not one", (int)n->ino);
        return -EIO;
    }
    LE32_PUT(le, n->ino);
    LE32_PUT(le + 4, n->generation);
    all->seed = crc32c(em->csum.seed, le, sizeof(le));
    all->file_ino = n->ino;
    all->per = (em->block_size - ORPHAN_TAIL) / 4;
    all->count = (uint32_t)(n->size >> em->block_shift);
    if (all->count == 0) {
        return 0;
    }
    all->blocks = kalloc_pages(1, 0);
    all->room = kzalloc(all->count * sizeof(*all->room));
    if (!all->blocks || !all->room) {
        return -ENOMEM;
    }
    rc = orphan_file_map(em, n);
    for (i = 0; rc == 0 && i < all->count; i++) {
        struct ext2_meta m;

        rc = orphan_block_get(em, i, META_READ, &m);
        if (rc == 0) {
            for (place = orphan_place(&m, 0, 0); place < all->per;
                 place = orphan_place(&m, place + 1, 0)) {
                all->room[i]++;
            }
            rc = ext2_meta_put(&m, 0);
        }
    }
    return rc;
}

/** One try of `ext2_orphan_open`, which gives back what it took when it
 * fails. */
static int orphans_load(struct ext2_mount *em)
{
    struct ext2_orphans *all = &em->orphans;
    struct ext2_node *n;
    struct ext2_meta m;
    uint8_t *sb;
    uint32_t file;
    int rc;

    ext2_orphan_close(em);
    rc = orphan_super_get(em, META_READ, &m, &sb);
    if (rc != 0) {
        return rc;
    }
    all->head = ext2_le32(sb + SB_LAST_ORPHAN);
    all->journal_ino = ext2_le32(sb + SB_JOURNAL_INO);
    file = ext2_le32(sb + SB_ORPHAN_FILE);
    (void)ext2_meta_put(&m, 0);
    if (!(em->compat & EXT2_COMPAT_ORPHAN_FILE)) {
        return 0;
    }
    n = ext2_node_make(em);
    if (!n) {
        ext2_orphan_close(em);
        return -ENOMEM;
    }
    ext2_node_lock(n);
    rc = ext2_inode_check_load(em, file, n);
    if (rc == 0) {
        rc = orphan_file_load(em, n);
    }
    ext2_node_unlock(n);
    kfree(n);
    if (rc != 0) {
        ext2_orphan_close(em);
    }
    if (rc == -EIO) {
        ext2_mark_error(em);
    }
    return rc;
}

int ext2_orphan_open(struct ext2_mount *em)
{
    int rc;

    do {
        rc = orphans_load(em);
    } while (ext2_mount_again(em, rc));
    return rc;
}

/** Whether inode `ino` is taken in its group's bitmap, into `*taken`. 0 or
 * -errno. */
static int orphan_taken(struct ext2_mount *em, uint32_t ino, int *taken)
{
    uint32_t g = (ino - 1) / em->ipg, i = (ino - 1) % em->ipg, clear = i;
    int rc;

    ext2_group_lock(em, g);
    rc = ext2_bit_first_clear(em, g, EXT2_INODE_BITMAP, i, i + 1, &clear);
    ext2_group_unlock(em, g);
    *taken = clear != i;
    return rc;
}

/** Read the number after inode `ino` on the list into `*next`. 0 or -errno. */
static int orphan_next_read(struct ext2_mount *em, uint32_t ino, uint32_t *next)
{
    uint8_t raw[4];
    uint64_t at;
    int rc = ext2_slot_at(em, READ_SLOT, ino, &at);

    if (rc == 0) {
        rc = ext2_read_bytes(em, READ_SLOT, ino, at + INODE_DTIME, raw, sizeof(raw));
    }
    if (rc == 0) {
        *next = ext2_le32(raw);
    }
    return rc;
}

/** The error that has stopped every write of the mount while its orphans are
 * ended, the journal's, or 0. */
static int orphans_stopped(const struct ext2_mount *em)
{
    int error = *(const volatile int *)&em->journal->error;

    return error != 0 ? error : ext2_failed(em) ? -EIO : 0;
}

/** Report that the volume names inode `ino` as an orphan and it is none, for
 * the reason `why`; the first one alone, since a damaged file may name
 * thousands. Returns 1. */
static int orphan_bad(struct ext2_mount *em, uint32_t ino, const char *why,
                      struct orphan_tally *tally)
{
    if (tally->bad++ == 0) {
        klog(KLOG_WARN, "ext2", "orphan inode %u: %s", (unsigned)ino, why);
        ext2_mark_error(em);
    }
    return 1;
}

/**
 * Judge what the volume says of the orphan `o` before its inode is loaded,
 * whose number comes from the disk: a file's inode, neither the journal's nor
 * the orphan file's, taken in its bitmap, and on the list with a next one
 * inside the count, which goes in `o`. 0; 1 for no orphan, reported; or -errno.
 */
static int orphan_judge(struct ext2_mount *em, struct ext2_orphan *o, struct orphan_tally *tally)
{
    const struct ext2_orphans *all = &em->orphans;
    int taken, rc;

    if (o->ino < em->first_ino || o->ino > em->inodes || o->ino == all->journal_ino ||
        o->ino == all->file_ino) {
        return orphan_bad(em, o->ino, "not a file's number", tally);
    }
    rc = orphan_taken(em, o->ino, &taken);
    if (rc == 0 && !taken) {
        return orphan_bad(em, o->ino, "free in its bitmap", tally);
    }
    if (rc == 0 && !o->slot) {
        rc = orphan_next_read(em, o->ino, &o->next);
        if (rc == 0 && o->next > em->inodes) {
            return orphan_bad(em, o->ino, "the one after it is past the count", tally);
        }
    }
    return rc == -EIO ? orphan_bad(em, o->ino, "cannot be read", tally) : rc;
}

/** End the loaded orphan `n`, whose hold this gives back: free it, or cut it to
 * its size. 0; 1 for one that is no orphan or could not be ended, reported; or
 * -errno, among them the error that has stopped the journal, which says nothing
 * of the orphan. */
static int orphan_finish(struct ext2_mount *em, struct ext2_node *n, struct orphan_tally *tally)
{
    uint32_t ino = n->ino, type = n->mode & S_IFMT_, *done = &tally->cut;
    int rc = 0;

    ext2_node_lock(n);
    if (n->nlink == 0) {
        ext2_node_unlinked_set(n, 1);
        done = &tally->removed;
    } else if (type == S_IFREG_ || type == S_IFDIR_ ||
               (type == S_IFLNK_ && !ext2_fast_link(em, n))) {
        rc = ext2_orphan_cut(em, n);
    } else {
        rc = orphan_bad(em, ino, "has links and nothing to cut", tally);
    }
    ext2_node_unlock(n);
    ext2_put(em->mnt, n);
    if (rc == 0 && ext2_orphan_noted(em, ino)) {
        rc = -EIO;
    }
    if (rc < 0 && rc != -ENOMEM) {
        rc = orphans_stopped(em);
        rc = rc != 0 ? rc : orphan_bad(em, ino, "could not be ended", tally);
    }
    *done += rc == 0;
    return rc;
}

/** End inode `ino`, which the volume names as an orphan, at the head of the
 * list for a `slot` of 0 and otherwise at that place of the orphan file. The
 * mount has a note of it meanwhile, as of any at work, which the last change
 * takes back. 0; 1 when it is still noted on the volume, reported; or
 * -errno. */
static int orphan_end(struct ext2_mount *em, uint32_t ino, uint32_t slot,
                      struct orphan_tally *tally)
{
    struct ext2_orphans *all = &em->orphans;
    struct ext2_orphan *o = kzalloc(sizeof(*o));
    struct ext2_node *n;
    int rc;

    if (!o) {
        return -ENOMEM;
    }
    o->ino = ino;
    o->slot = slot;
    rc = orphan_judge(em, o, tally);
    if (rc != 0) {
        kfree(o);
        return rc;
    }
    sleep_lock_take(&all->lock);
    orphan_keep(all, o);
    sleep_lock_give(&all->lock);
    all->ending = ino;
    n = ext2_node_for(em, ino, &rc);
    all->ending = 0;
    if (n) {
        rc = orphan_finish(em, n, tally);
    } else if (rc != -ENOMEM) {
        rc = orphan_bad(em, ino, "is no file", tally);
    }
    sleep_lock_take(&all->lock);
    o = orphan_look(all, ino);
    if (o) {
        orphan_drop(all, o);
    }
    sleep_lock_give(&all->lock);
    return rc;
}

/** Empty the list, in a handle of its own. 0 or -errno. */
static int orphan_list_empty(struct ext2_mount *em)
{
    struct ext2_tx tx;
    int rc = ext2_tx_begin(em, &tx, 1, 0);

    if (rc == 0) {
        sleep_lock_take(&em->orphans.lock);
        rc = orphan_head_put(em, 0);
        sleep_lock_give(&em->orphans.lock);
        ext2_tx_end(&tx);
    }
    return rc;
}

/** End the list, always at its head, which `ext2_orphan_del` moves on. An inode
 * that was ended is free or has an `i_dtime` of 0, so a list that comes back to
 * one ends there, whatever the disk says. 0 or -errno. */
static int orphan_list_end(struct ext2_mount *em, struct orphan_tally *tally)
{
    int rc = 0;

    while (rc == 0 && em->orphans.head != 0) {
        rc = orphan_end(em, em->orphans.head, 0, tally);
    }
    return rc > 0 ? orphan_list_empty(em) : rc;
}

/** End what block `i` of the orphan file names. 0 or -errno. */
static int orphan_block_end(struct ext2_mount *em, uint32_t i, struct orphan_tally *tally)
{
    const struct ext2_orphans *all = &em->orphans;
    uint32_t place, ino;
    int rc = 0;

    for (place = 0; rc >= 0 && place < all->per && all->room[i] < all->per; place++) {
        struct ext2_meta m;

        rc = orphan_block_get(em, i, META_READ, &m);
        if (rc != 0) {
            break;
        }
        place = orphan_place(&m, place, 1);
        ino = place < all->per ? ext2_le32(m.data + place * 4) : 0;
        (void)ext2_meta_put(&m, 0);
        if (ino != 0) {
            rc = orphan_end(em, ino, i * all->per + place + 1, tally);
        }
    }
    return rc < 0 ? rc : 0;
}

int ext2_orphan_end(struct ext2_mount *em)
{
    struct ext2_orphans *all = &em->orphans;
    struct orphan_tally tally = {0, 0, 0};
    uint32_t i;
    int rc;

    if (!em->journal) {
        return 0;
    }
    if (em->state & EXT2_ERROR_FS) {
        if (all->head == 0) {
            return 0;
        }
        klog(KLOG_WARN, "ext2", "orphans: left to e2fsck, since the volume has errors");
        return orphan_list_empty(em);
    }
    rc = orphan_list_end(em, &tally);
    for (i = 0; rc == 0 && i < all->count; i++) {
        rc = orphan_block_end(em, i, &tally);
    }
    if (tally.removed || tally.cut || tally.bad) {
        klog(KLOG_INFO, "ext2", "orphans: %u removed, %u cut to their size, %u bad",
             (unsigned)tally.removed, (unsigned)tally.cut, (unsigned)tally.bad);
    }
    return rc != 0 ? rc : orphans_stopped(em);
}
