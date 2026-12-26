/*
 * KRFFS as a mounted file system: the VFS type of a volume that mount(2)
 * places, and that of the boot root.
 *
 * The format is in krffs.c, which addresses nodes by their offset from the
 * first byte of the region and reaches the medium through a backend. A volume's
 * backend is here, over a block device through the buffer cache; the boot
 * root's is the mapped image or the page cache, and krffs.c has its region.
 */

#include "krffsmount.h"

#include "../klog.h"
#include "../proc/process.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/rcu.h"
#include "../lib/refcount.h"
#include "../mm/kheap.h"
#include "../io/inotify.h"
#include "../mm/pagecache.h"
#include "../block/block.h"
#include "bcache.h"
#include "krffs.h"
#include "pathbuf.h"
#include "refused.h"
#include "sleeplock.h"
#include "vfs.h"

/*
 * What a mount keeps in memory, and its locks.
 *
 * A node of the medium that somebody holds has one record here, a `struct
 * krffs_inode`, which is the node the VFS has: it stays at one address while a
 * write that grows the file moves its node, and says where the node is now. A
 * node nobody holds has none. The locks, in the order they are taken, as
 * ext2 has them:
 *
 *   `write` of a file      one write or truncation of the file at a time; the
 *                          VFS takes it (`lock_write`)
 *   the namespace lock     every change of the volume: a file's bytes, its
 *                          room, the free nodes, the names and the attributes,
 *                          so that the medium has them in one order
 *   `ring`                 the headers of the nodes. A change takes it alone
 *                          for each header it stores, or, when it makes or
 *                          removes a name, from its first look at the names to
 *                          its end; a lookup, a listing, a path, a stat and the
 *                          count of the free bytes share it
 *   a buffer, or the page  the bytes of one block
 *   cache's lock
 *   `lock`                 a spinlock: the list of records, the last put, and
 *                          the mode and owner a walk reads
 *
 * A read of a file shares `ring` for the file's place and length alone, copies
 * the bytes with no lock, and goes again when the file moved or was cut
 * meanwhile (`changes`), since the room it read may have been another file's
 * by then.
 */

struct krffs_volume;

struct krffs_inode {
    struct rcu_head rcu;      /* first, for `memory_free` */
    struct krffs_inode *next; /* the volume's list of records */
    struct krffs_volume *vol;
    volatile unsigned int refs; /* the holds (refcount.h); a record on the list has one */
    struct sleep_lock write;    /* `kv_lock_write` */
    /* Where the node is now, KRFFS_NO_NODE once it was freed; changed under
     * `ring` held alone and `lock`. */
    uint64_t offset;
    uint32_t changes; /* the moves and the cuts, modulo 2^32, changed with `offset` */
    uint32_t file;    /* the number the cache has for the file's data (refused.h) */
    /* The opens and the pins, under `lock`: those keep a directory from
     * rmdir(2), which the hold of a walk that passes does not. */
    unsigned int kept;
    int nameless; /* its name was removed while it was held: the last put frees the node */
    /* The number of a file of the boot root whose name was removed: no other
     * node takes it before the last put (`number_apart`). */
    uint64_t ino;
    int gone; /* the node was freed, a directory's by an rmdir */
    /* What `kv_walk_attrs` answers, the mode with its type bits, under
     * `lock`. */
    uint32_t mode, uid, gid;
};

/* A mounted volume, allocated at mount and freed at unmount, or the boot root,
 * which stays. */
struct krffs_volume {
    struct rcu_head rcu; /* first, for `memory_free` */
    block_device_t *dev; /* NULL for the boot root */
    struct vfs_mount *mnt;
    krffs_mount_t *fs;    /* the region: `region`, or the boot root's (krffs.c) */
    krffs_mount_t region; /* a volume's, which is the whole device */
    int writable;         /* set at mount; VFS_MS_RDONLY in mnt->flags stops writes later */
    struct sleep_lock ring;
    struct spinlock lock;
    struct krffs_inode *nodes; /* the records, one per node held */
    uint32_t files;            /* the last `file` given, under `lock` */
    /* The file a write or truncation under the namespace lock is for, whose
     * record tags the blocks the backend dirties meanwhile; NULL otherwise. */
    struct krffs_inode *writer;
    int stored; /* it has stored data since the last sync point */
    int lost;   /* the disk refused some of that data */
};

/* The records of the two kinds of lock (sleeplock.h). */
static struct sleep_lock_record write_record = SLEEP_LOCK_RECORD("krffs write");
static struct sleep_lock_record ring_record = SLEEP_LOCK_RECORD("krffs ring");

/** The volume of the mount `mnt`. */
static struct krffs_volume *vol_of(struct vfs_mount *mnt)
{
    return (struct krffs_volume *)mnt->priv;
}

/** Whether `vol` is the boot root, which has no device of its own here. */
static int is_boot_root(const struct krffs_volume *vol)
{
    return vol->dev == NULL;
}

/* ---- the records of the nodes ---- */

/** Free a record or a volume a grace period after nothing leads to it: a walk
 * without a hold may still read either (`kv_walk_attrs`). */
static void memory_free(struct rcu_head *head)
{
    kfree(head);
}

/** The record of the node at `at`, or NULL. Under `lock`. */
static struct krffs_inode *find_locked(const struct krffs_volume *vol, uint64_t at)
{
    struct krffs_inode *n;

    for (n = vol->nodes; n && n->offset != at; n = n->next) {
    }
    return n;
}

/** The record of the node at `at`, held once more, or NULL when nobody holds
 * the node. The caller has `ring`, so that the node stays at `at`. */
static struct krffs_inode *inode_find(struct krffs_volume *vol, uint64_t at)
{
    uint32_t flags = spin_lock_irqsave(&vol->lock);
    struct krffs_inode *n = find_locked(vol, at);

    if (n) {
        ref_get(&n->refs);
    }
    spin_unlock_irqrestore(&vol->lock, flags);
    return n;
}

/** Give `n` the mode and the owner of `head`, its node's header, as one
 * change. The root directory's mode is the format's, 0755, not the node's,
 * which has the dirty flag. */
static void inode_attrs(struct krffs_inode *n, const krffs_node_t *head)
{
    uint32_t mode = n->offset == 0 ? KRFFS_S_IFDIR | 0755u
                                   : krffs_mode_type(head->mode) | (head->mode & 07777u);
    uint32_t flags = spin_lock_irqsave(&n->vol->lock);

    n->mode = mode;
    n->uid = head->uid;
    n->gid = head->gid;
    spin_unlock_irqrestore(&n->vol->lock, flags);
}

/** Put the new record `n` on the list, or free it when the node has one that
 * another lookup made meanwhile: the one that stands, held for the caller. */
static struct krffs_inode *inode_add(struct krffs_volume *vol, struct krffs_inode *n)
{
    uint32_t flags = spin_lock_irqsave(&vol->lock);
    struct krffs_inode *other = find_locked(vol, n->offset);

    if (other) {
        ref_get(&other->refs);
    } else {
        vol->files += vol->files == ~0u ? 2u : 1u; /* never 0, which is no file */
        n->file = vol->files;
        n->next = vol->nodes;
        vol->nodes = n;
    }
    spin_unlock_irqrestore(&vol->lock, flags);
    if (!other) {
        return n;
    }
    kfree(n);
    return other;
}

/** Make `n`, cleared memory that this takes over, the record of the node at
 * `at`, unless it has one, and give the one that stands, held, into `*node`: 0,
 * or -EIO for a header that cannot be read. Under `ring`, shared or alone. */
static int inode_fill(struct krffs_volume *vol, uint64_t at, struct krffs_inode *n, void **node)
{
    krffs_node_t head;

    if (krffs_head(vol->fs, at, &head) != 0) {
        kfree(n);
        return -EIO;
    }
    n->vol = vol;
    n->refs = 1;
    n->offset = at;
    sleep_lock_init(&n->write, &write_record, 0);
    inode_attrs(n, &head);
    *node = inode_add(vol, n);
    return 0;
}

/** The record of the node at `at`, made when it has none, held, into `*node`:
 * 0, -ENOMEM, or -EIO for a header that cannot be read. Under `ring`, shared
 * or alone. */
static int inode_for(struct krffs_volume *vol, uint64_t at, void **node)
{
    struct krffs_inode *n = inode_find(vol, at);

    if (n) {
        *node = n;
        return 0;
    }
    n = kzalloc(sizeof(*n));
    return n ? inode_fill(vol, at, n, node) : -ENOMEM;
}

/** Take the record `n` off the list. Under `lock`. */
static void off_list_locked(struct krffs_volume *vol, const struct krffs_inode *n)
{
    struct krffs_inode **link;

    for (link = &vol->nodes; *link != n; link = &(*link)->next) {
    }
    *link = n->next;
}

/** Drop a hold of `n`: whether it was the last. The last takes the record of a
 * node with a name off the list in one step under `lock`, so that a record a
 * name leads to is always held. One without a name stays, for `kv_put` to take
 * off once the watches of its number have ended (`number_apart`). */
static int inode_leaves(struct krffs_volume *vol, struct krffs_inode *n)
{
    uint32_t flags = spin_lock_irqsave(&vol->lock);
    int last = ref_put(&n->refs);

    if (last && !n->nameless) {
        off_list_locked(vol, n);
    }
    spin_unlock_irqrestore(&vol->lock, flags);
    return last;
}

/** Count `by`, 1 or -1, more opens and pins of `n`. */
static void inode_kept(struct krffs_inode *n, int by)
{
    uint32_t flags = spin_lock_irqsave(&n->vol->lock);

    n->kept += (unsigned int)by;
    spin_unlock_irqrestore(&n->vol->lock, flags);
}

/** The name of `n`, whose number was `ino`, is off the medium: its last put
 * frees the node. */
static void inode_unnamed(struct krffs_inode *n, uint64_t ino)
{
    uint32_t flags = spin_lock_irqsave(&n->vol->lock);

    n->nameless = 1;
    n->ino = ino;
    spin_unlock_irqrestore(&n->vol->lock, flags);
}

/** The node of `n` was freed, and its place may be another's: no call finds
 * anything through the record from here on. Under `ring` held alone. */
static void inode_goes(struct krffs_inode *n)
{
    uint32_t flags = spin_lock_irqsave(&n->vol->lock);

    n->offset = KRFFS_NO_NODE;
    n->changes++;
    n->gone = 1;
    spin_unlock_irqrestore(&n->vol->lock, flags);
}

/*
 * The block backend: the region's bytes, through the buffer cache.
 *
 * The offsets are from the start of the volume, which is the start of the
 * device the mount was given, so a partition window needs no arithmetic here.
 * A store across a block edge holds two buffers in increasing block order.
 */

/**
 * Copy `size` bytes at `offset` of the volume `ctx` into `buffer`, a cache
 * block at a time. 0, or -1 for a block the cache cannot give or bytes past
 * the end of the device. May sleep in the cache.
 */
static int volume_read(void *ctx, uint64_t offset, void *buffer, uint32_t size)
{
    struct krffs_volume *vol = ctx;
    uint8_t *out = buffer;

    while (size > 0) {
        uint64_t block = offset / BCACHE_BLOCK_BYTES;
        uint32_t within = (uint32_t)(offset % BCACHE_BLOCK_BYTES);
        uint32_t take = BCACHE_BLOCK_BYTES - within;
        struct bbuf *b;

        if (take > size) {
            take = size;
        }
        b = bcache_get(vol->dev, block);
        if (!b) {
            return -1;
        }
        if (within + take > b->bytes ||
            (!vol->fs->halted && (vol->dev->flags & BLOCK_WRITES_HALTED))) {
            bcache_release(b);
            return -1;
        }
        k_memcpy(out, b->data + within, take);
        bcache_release(b);
        out += take;
        offset += take;
        size -= take;
    }
    return 0;
}

/** The buffer cache's owner of the blocks a file's operations dirty: its
 * record, which follows the node through every move. */
static uint64_t owner_of(const struct krffs_inode *n)
{
    return (uint64_t)(uintptr_t)n;
}

/** Say whose the bytes of the held `b` are, of which `n` from `at` on were just
 * stored by the file `vol->writer`: the whole sectors its node has there for
 * data are the file's, and any other of the `n`, one with a byte of a header in
 * it among them, the volume's own. */
static void volume_mark(struct krffs_volume *vol, struct bbuf *b, uint32_t at, uint32_t n)
{
    const uint32_t mask = BLOCK_SECTOR_SIZE - 1u;
    uint64_t base = b->blk * BCACHE_BLOCK_BYTES, end = vol->fs->data_end;
    uint32_t from = b->bytes, to = 0;

    if (end > base && vol->fs->data < base + b->bytes) {
        from = vol->fs->data > base ? ((uint32_t)(vol->fs->data - base) + mask) & ~mask : 0;
        to = end - base < b->bytes ? (uint32_t)(end - base) & ~mask : b->bytes;
    }
    if (at < from || at + n > to) {
        refused_none(b, at, n);
    }
    if (from < to) {
        bcache_data(b, from, to - from, vol->writer->file, 0);
        vol->stored = 1;
    }
}

/** Copy into a held, checked range and tag its block for file writeback. */
static void volume_store(struct krffs_volume *vol, struct bbuf *b, uint32_t at, const uint8_t *src,
                         uint32_t n)
{
    k_memcpy(b->data + at, src, n);
    if (vol->writer) {
        volume_mark(vol, b, at, n);
        bcache_dirty_owned(b, owner_of(vol->writer));
    } else {
        bcache_dirty(b);
    }
}

/**
 * Store a field or one unit of file data in the volume's buffer cache.
 * The core cuts payload writes at block boundaries. A header, field or
 * internal copy fits in one block's worth of bytes but may cross an edge.
 * Take both blocks in ascending order and check the short final block
 * before changing either. Return 0 or -1 with no part of the store made.
 */
static int volume_write(void *ctx, uint64_t offset, const void *buffer, uint32_t size)
{
    struct krffs_volume *vol = ctx;
    uint64_t block = offset / BCACHE_BLOCK_BYTES;
    uint32_t at = (uint32_t)(offset % BCACHE_BLOCK_BYTES);
    uint32_t first = BCACHE_BLOCK_BYTES - at;
    struct bbuf *b, *next = NULL;
    int rc = -1;

    if (!vol->writable || vol->fs->halted || size > BCACHE_BLOCK_BYTES) {
        return -1;
    }
    if (!size) {
        return 0;
    }
    if (first > size) {
        first = size;
    }
    b = bcache_get(vol->dev, block);
    if (!b) {
        return -1;
    }
    if (first < size) {
        next = bcache_get(vol->dev, block + 1);
    }
    if (!(vol->dev->flags & BLOCK_WRITES_HALTED) && at + first <= b->bytes &&
        (first == size || (next && size - first <= next->bytes))) {
        volume_store(vol, b, at, buffer, first);
        if (next) {
            volume_store(vol, next, 0, (const uint8_t *)buffer + first, size - first);
        }
        rc = 0;
    }
    if (next) {
        bcache_release(next);
    }
    bcache_release(b);
    return rc;
}

/** The disk refused data of the file `file`, which is told so by its next
 * `fsync`: the `tell` of `refused_settle` on the volume `arg`. A file nobody
 * holds has only the file system's error. Under the namespace lock, so that the
 * file keeps its place. */
static void file_lost(void *arg, uint32_t file)
{
    struct krffs_volume *vol = arg;
    uint32_t flags = spin_lock_irqsave(&vol->lock);
    const struct krffs_inode *n = vol->nodes;
    uint64_t at = 0;

    while (n && n->file != file) {
        n = n->next;
    }
    if (n) {
        at = n->offset;
    }
    spin_unlock_irqrestore(&vol->lock, flags);
    if (n) {
        vfs_ino_err_set(vol->mnt, at + 1, -EIO);
    } else {
        vfs_sb_err_set(vol->mnt, -EIO);
    }
}

/** Give up the data of files that the disk refused so far, and have the files
 * told: whether some was of `n`, which may be NULL for no file. */
static int volume_settle(struct krffs_volume *vol, const struct krffs_inode *n)
{
    int lost = refused_settle(vol->dev, n ? n->file : 0, file_lost, vol);

    if (lost) {
        file_lost(vol, n->file);
    }
    return lost;
}

/**
 * The format's sync point: the cache's dirty buffers to the device, and then
 * the device's own cache to the medium; 0, or -1 if either fails, or if the
 * disk refused data that the write or truncation under way has stored since the
 * last, which so gives no length or type that counts the data. A stick
 * answers a write as soon as it has taken it, so a volume whole on the wire
 * is not yet whole on the medium, and the order this file system's protocol
 * rests on would be an order the medium never saw.
 */
static int volume_sync(void *ctx)
{
    struct krffs_volume *vol = ctx;
    int lost;

    if (bcache_sync_unflushed(vol->dev) != 0) {
        return -1;
    }
    lost = volume_settle(vol, vol->writer) && vol->stored;
    vol->stored = 0;
    vol->lost |= lost;
    return bcache_flush(vol->dev) == 0 && !lost ? 0 : -1;
}

/**
 * The core halted the volume (`krffs_halt`): every mount that shows it
 * turns read-only (`vfs_mount_halted`), so that an open for writing, a
 * creation or a link is refused with -EROFS before it reaches the core.
 * The cache writes none of a volume's blocks after this
 * (`bcache_halt_writes`), for a sync, an eviction or the flusher, so the
 * medium keeps what the last sync point wrote, the dirty flag the mount set
 * among it, and the unmount drops what is left dirty: a loss, recorded as EIO
 * for each description's next fsync and syncfs (`vfs_wb_err_set`), since the
 * cache reports no failed write for it. The boot root's disk takes no write
 * then either (`krffs_disk_write` in kernel.c), and its page cache records
 * each page it could not write (`page_failed`).
 */
static void kv_halted(krffs_mount_t *fs)
{
    struct krffs_volume *vol = fs->owner;

    if (!is_boot_root(vol)) {
        bcache_halt_writes(vol->dev);
        vfs_wb_err_set(vol->mnt, -EIO);
    }
    vfs_mount_halted(vol->mnt);
}

/** The number of the node at `at` of `vol`, whose header is `head`, as
 * `kv_getattr` says. */
static uint64_t node_number(const struct krffs_volume *vol, const krffs_node_t *head, uint64_t at)
{
    return is_boot_root(vol) ? krffs_node_ino(head) : at + 1;
}

/** Tell the VFS that the name of a file of `vol` that nobody holds, whose
 * number is `ino`, goes: its links change, and its watches and what is kept of
 * its errors end. Those of a file somebody holds end with the last put
 * (`kv_put`). Under `ring` held alone. */
static void name_goes(struct krffs_volume *vol, uint64_t ino)
{
    if (inotify_mount_watched(vol->mnt)) {
        inotify_file(vol->mnt, ino, IN_ATTRIB);
    }
    vfs_ino_forget(vol->mnt, ino);
}

/** Whether a file of `vol` whose name was removed has the number `ino`. */
static int number_held(struct krffs_volume *vol, uint64_t ino)
{
    uint32_t flags = spin_lock_irqsave(&vol->lock);
    const struct krffs_inode *n;

    for (n = vol->nodes; n && !(n->nameless && n->ino == ino); n = n->next) {
    }
    spin_unlock_irqrestore(&vol->lock, flags);
    return n != NULL;
}

/** Give the node at `at` of the boot root `vol`, just made or renamed, a number
 * of its own when a file whose name was removed still has the one its name
 * gives: that file is another to stat(2) and to inotify until its last put.
 * 0, or -EIO for a header that cannot be read or stored. Under `ring` held
 * alone, before a lookup can find the node. */
static int number_apart(struct krffs_volume *vol, uint64_t at)
{
    krffs_node_t head;

    while (krffs_head(vol->fs, at, &head) == 0) {
        if (!number_held(vol, krffs_node_ino(&head))) {
            return 0;
        }
        if (krffs_next_id_at(vol->fs, at) != 0) {
            break;
        }
    }
    return -EIO;
}

/** The volume's `on_move`: the node at `from` is at `to` now, or was cut, and
 * its record says so before its old room can be another's (`kv_read`). On a
 * volume the VFS hears that its number, the place, is another
 * (`vfs_ino_renumber`). Under `ring` held alone, which `kv_getattr` shares to
 * read the place. */
static void kv_moved(krffs_mount_t *fs, uint64_t from, uint64_t to)
{
    struct krffs_volume *vol = fs->owner;
    uint32_t flags = spin_lock_irqsave(&vol->lock);
    struct krffs_inode *n = find_locked(vol, from);

    if (n) {
        n->offset = to;
        n->changes++;
    }
    spin_unlock_irqrestore(&vol->lock, flags);
    if (from != to && !is_boot_root(vol)) {
        vfs_ino_renumber(vol->mnt, from + 1, to + 1, 0);
    }
}

/** The volume's `ring`: take the lock of the headers alone, or give it back. */
static void kv_ring(krffs_mount_t *fs, int take)
{
    struct krffs_volume *vol = fs->owner;

    if (take) {
        sleep_lock_take(&vol->ring);
    } else {
        sleep_lock_give(&vol->ring);
    }
}

/** Free the node at `offset`, whose last holder went, under the namespace lock.
 * A failed writeback during it blocks later requests, including other cache
 * victims. */
static int kv_reap(struct krffs_volume *vol, uint64_t offset)
{
    int rc;

    if (is_boot_root(vol)) {
        return krffs_root_reap(offset);
    }
    bcache_recovering(vol->dev, 1);
    rc = krffs_reap_at(vol->fs, offset);
    bcache_recovering(vol->dev, 0);
    return rc;
}

/** The `hold` operation: one more hold of the record. */
static void kv_hold(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    ref_get(&((struct krffs_inode *)node)->refs);
}

/** The `hold_unless_gone` of `vfs_ops`. */
static int kv_hold_unless_gone(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return ref_get_live(&((struct krffs_inode *)node)->refs);
}

/** The `put_unless_last` of `vfs_ops`. */
static int kv_put_unless_last(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return ref_put_unless_last(&((struct krffs_inode *)node)->refs);
}

/**
 * The `put` operation: drop a hold, and with the last one free the record, and
 * the node too when its name was removed meanwhile and the mount is still
 * writable. On a read-only mount the node stays, without a name, for a later
 * repair (`krffs_repair_at` or `fsck.krffs`). Takes the namespace lock to free
 * the node, so the caller does not have `ring`. Nothing finds the node by then,
 * with no name and no record, and nothing moves it. The watches and the errors
 * of a node without a name end before its number can be another's: before its
 * place is free on a volume, and before the record is off the list on the boot
 * root.
 */
static void kv_put(struct vfs_mount *mnt, void *node)
{
    struct krffs_inode *n = node;
    struct krffs_volume *vol = n->vol;
    uint32_t flags;

    (void)mnt;
    if (ref_put_unless_last(&n->refs) || !inode_leaves(vol, n)) {
        return;
    }
    if (n->nameless) {
        vfs_ino_forget(vol->mnt, is_boot_root(vol) ? n->ino : n->offset + 1);
        flags = spin_lock_irqsave(&vol->lock);
        off_list_locked(vol, n);
        spin_unlock_irqrestore(&vol->lock, flags);
    }
    if (n->nameless && vol->writable && !(vol->mnt->flags & VFS_MS_RDONLY)) {
        vfs_ns_lock(vol->mnt);
        (void)kv_reap(vol, n->offset);
        vfs_ns_unlock(vol->mnt);
    }
    call_rcu(&n->rcu, memory_free);
}

/**
 * Whether the mount takes no change: mounted read-only, made read-only by a
 * failed write, or halted by the core (`krffs_halt`), which refuses every
 * write until the next mount, as Linux's ext4 turns read-only after an error.
 */
static int refuses_writes(struct krffs_volume *vol, struct vfs_mount *mnt)
{
    return !vol->writable || (mnt->flags & VFS_MS_RDONLY) || vol->fs->halted;
}

/**
 * The namespace lock and the writable check for write, truncate and setattr;
 * the changes of a name arrive locked (`names_begin`). Returns 0 with the lock
 * held, or -EROFS with it released. Decided under the lock, so a writer queued
 * behind one whose write failed finds the mount as it now is and not as it was.
 */
static int begin_write(struct vfs_mount *mnt)
{
    vfs_ns_lock(mnt);
    if (refuses_writes(vol_of(mnt), mnt)) {
        vfs_ns_unlock(mnt);
        return -EROFS;
    }
    return 0;
}

/** Begin a change of the names in `d` on `mnt`, whose namespace lock the VFS
 * holds: 0 with `ring` held alone, for `names_end`, so that no lookup sees a
 * step of the change or finds a node the change is about to free; or with
 * nothing held -EROFS on a mount that takes no change and -ENOENT for a
 * directory that was removed. */
static int names_begin(struct vfs_mount *mnt, const struct krffs_inode *d)
{
    struct krffs_volume *vol = vol_of(mnt);

    if (refuses_writes(vol, mnt)) {
        return -EROFS;
    }
    sleep_lock_assert(&mnt->ns, "krffs: a change of a name outside the mount's lock");
    if (d->gone) {
        return -ENOENT;
    }
    sleep_lock_take(&vol->ring);
    return 0;
}

/** End the change `names_begin` began, and pass on its answer `rc`. */
static int names_end(struct vfs_mount *mnt, int rc)
{
    sleep_lock_give(&vol_of(mnt)->ring);
    return rc;
}

/**
 * The path of `dir` within the volume with `name` joined to it, under `ring`.
 *
 * The core makes and renames by path, which is what the ring is searched by;
 * the mount table hands out a directory and a name, so they are put back
 * together here. 0, -EIO when the directory's path cannot be read, or
 * -ENAMETOOLONG when the path does not fit in `cap` bytes or the directory's
 * path cannot be made.
 */
static int join(const struct krffs_inode *dir, const char *name, char *path, uint32_t cap)
{
    uint32_t dlen;
    uint32_t nlen;
    int rc = krffs_node_path_at(dir->vol->fs, dir->offset, path, cap);

    if (rc != 0) {
        return rc == -EIO ? -EIO : -ENAMETOOLONG;
    }
    dlen = (uint32_t)k_strlen(path);
    nlen = (uint32_t)k_strlen(name);
    if (dlen == 0 || path[dlen - 1] != '/') {
        if (dlen + 1 >= cap) {
            return -ENAMETOOLONG;
        }
        path[dlen++] = '/';
    }
    if (dlen + nlen + 1 > cap) {
        return -ENAMETOOLONG;
    }
    k_memcpy(path + dlen, name, nlen + 1);
    return 0;
}

/* A write inside one block is whole or not at all: the block is read before
 * a byte is copied (`volume_write`). */
static const krffs_backend_t volume_backend = {volume_read, volume_write, volume_sync,
                                               BCACHE_BLOCK_BYTES};

/* The operations. */

/**
 * The node `name` names in the directory `dir`, held: `dir` itself for `.`, its
 * parent for `..`, the root's parent being the root, and otherwise its child;
 * -ENOENT, for any name of a directory that was removed too; -EIO for a read
 * that failed before the node was found, never taken for a name that is not
 * there; or -ENOMEM.
 */
static int kv_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    struct krffs_volume *vol = vol_of(mnt);
    struct krffs_inode *d = dir ? dir : mnt->root;
    uint64_t found = 0;
    int rc = 0;

    if (name[0] == '.' && name[1] == '\0') {
        kv_hold(mnt, d);
        *node = d;
        return 0;
    }
    sleep_lock_share(&vol->ring);
    if (d->gone) {
        rc = -ENOENT;
    } else if (name[0] == '.' && name[1] == '.' && name[2] == '\0') {
        found = krffs_parent_offset_err(vol->fs, d->offset, &rc);
        if (found == KRFFS_NO_NODE) {
            found = 0;
        }
    } else {
        found = krffs_child_at_err(vol->fs, d->offset, name, &rc);
    }
    if (rc == 0) {
        rc = inode_for(vol, found, node);
    }
    sleep_lock_unshare(&vol->ring);
    return rc;
}

/** The header of the node of `n` and its place in `*at`, as one moment had
 * them: 0, -ENOENT once the node was freed, or -EIO. */
static int read_head(struct krffs_inode *n, krffs_node_t *head, uint64_t *at)
{
    int rc = -ENOENT;

    sleep_lock_share(&n->vol->ring);
    if (!n->gone) {
        *at = n->offset;
        rc = krffs_head(n->vol->fs, n->offset, head) == 0 ? 0 : -EIO;
        if (rc == 0 && n->offset == 0) {
            head->mode = KRFFS_S_IFDIR | 0755u; /* the stored one has the dirty flag */
        }
    }
    sleep_lock_unshare(&n->vol->ring);
    return rc;
}

/**
 * The attributes of `node` from its header; -ENOENT for a directory that was
 * removed, or -EIO when the header cannot be read.
 *
 * The root directory's mode is the format's, S_IFDIR and 0755, not the
 * node's, since the root node keeps the dirty flag in the same field. On a
 * volume a directory has two links and any other node one, and the inode number
 * is the offset plus one, unique at any moment, so a node that moves gets a new
 * number. On the boot root every node has one link, and the number is
 * `krffs_node_ino`'s, which stays when the node moves.
 */
static int kv_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    struct krffs_inode *n = node;
    int root = is_boot_root(n->vol);
    krffs_node_t head;
    uint64_t at;
    int rc = read_head(n, &head, &at);

    (void)mnt;
    if (rc != 0) {
        return rc;
    }
    k_memset(st, 0, sizeof(*st));
    st->mode = krffs_mode_type(head.mode) | (head.mode & 07777u);
    st->nlink = !root && KRFFS_IS_DIR(head.mode) ? 2 : 1;
    st->uid = head.uid;
    st->gid = head.gid;
    st->ino = node_number(n->vol, &head, at);
    st->size = head.data_size;
    st->atime_sec = head.access_time.seconds;
    st->atime_nsec = head.access_time.nanoseconds;
    st->mtime_sec = head.modification_time.seconds;
    st->mtime_nsec = head.modification_time.nanoseconds;
    st->ctime_sec = head.attribute_change_time.seconds;
    st->ctime_nsec = head.attribute_change_time.nanoseconds;
    return 0;
}

/** The `walk_attrs` of `vfs_ops`: the mode and the owner as one change left
 * them, from the record. */
static void kv_walk_attrs(void *node, struct vfs_stat *st)
{
    const struct krffs_inode *n = node;
    uint32_t flags = spin_lock_irqsave(&n->vol->lock);

    st->mode = n->mode;
    st->uid = n->uid;
    st->gid = n->gid;
    spin_unlock_irqrestore(&n->vol->lock, flags);
    st->flags = 0;
    st->flags_known = 0;
}

/**
 * The `open` operation: the handle is the node, held once more and counted
 * among what keeps a directory (`kept`). -ENOENT for a directory that was
 * removed. Under `ring`, so that an rmdir finds the open or the open finds the
 * directory gone.
 */
static int kv_open(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    struct krffs_inode *n = node;
    int gone;

    (void)flags;
    sleep_lock_share(&n->vol->ring);
    gone = n->gone;
    if (!gone) {
        kv_hold(mnt, n);
        inode_kept(n, 1);
        *handle = n;
    }
    sleep_lock_unshare(&n->vol->ring);
    return gone ? -ENOENT : 0;
}

/** The `release` operation: what `kv_open` counted, given back. */
static void kv_release(struct vfs_mount *mnt, void *handle)
{
    if (handle) {
        inode_kept(handle, -1);
        kv_put(mnt, handle);
    }
}

/** The `pin` of `vfs_ops`, for an O_PATH description and for a bind, which open
 * nothing and keep a directory as an open does: `kv_open`'s, the record in
 * `*token`. */
static int kv_pin(struct vfs_mount *mnt, void *node, void **token)
{
    return kv_open(mnt, node, 0, token);
}

/** The `unpin` of `vfs_ops`. */
static void kv_unpin(struct vfs_mount *mnt, void *token)
{
    kv_release(mnt, token);
}

/** The `phase` of `vfs_ops`: where in a sector of the medium the first
 * data byte of the file `handle` lies, from the volume's own phase and the
 * node's offset now. */
static uint32_t kv_phase_of(struct vfs_mount *mnt, void *node, void *handle)
{
    const struct krffs_inode *n = handle;
    uint32_t phase;

    (void)mnt;
    (void)node;
    sleep_lock_share(&n->vol->ring);
    phase = krffs_file_phase(n->vol->fs, n->offset);
    sleep_lock_unshare(&n->vol->ring);
    return phase;
}

/**
 * Read a file: the bytes read, 0 at an offset past 4 GiB or the end of the
 * file, or -EIO.
 *
 * It keeps no write waiting: a file that moved or was cut while its bytes were
 * copied is read again where it is now, since its old room may have had another
 * file's bytes by then.
 */
static int32_t kv_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count,
                       uint64_t offset)
{
    struct krffs_inode *n = handle;
    struct krffs_volume *vol = n->vol;
    uint32_t seen;
    uint64_t at;
    int got;

    (void)mnt;
    if (offset > 0xFFFFFFFFull) {
        return 0;
    }
    do {
        sleep_lock_share(&vol->ring);
        at = n->offset;
        seen = n->changes;
        got = krffs_reach_at(vol->fs, at, count, (uint32_t)offset);
        sleep_lock_unshare(&vol->ring);
        if (got > 0 && krffs_bytes_at(vol->fs, at, buf, (uint32_t)got, (uint32_t)offset) != 0) {
            got = -1;
        }
    } while (*(const volatile uint32_t *)&n->changes != seen);
    return got < 0 ? -EIO : (int32_t)got;
}

/** The `iterate` of `vfs_ops`: the entries of the directory `handle` from
 * `*cursor` on, in one hold of `ring`, shared with other readers. 0 at the end
 * or when `put` ended the listing, -ENOENT for a directory that was removed,
 * -ENOTDIR for a node that is no directory, or -EIO for a header that cannot be
 * read.
 *
 * The cursor is an entry's offset plus one, so a removal between two calls
 * renumbers no entry. Every call walks the ring from its start, since the node
 * at the cursor may be gone and its room another file's bytes. A node with no
 * name, unlinked while it is held, is left out, and so is a copy that is not
 * the file's node.
 */
static int kv_iterate(struct vfs_mount *mnt, void *handle, uint32_t *cursor, vfs_dirent_put put,
                      void *arg)
{
    struct krffs_inode *d = handle;
    krffs_mount_t *fs = d->vol->fs;
    int root = is_boot_root(d->vol);
    uint64_t dir_id = KRFFS_ROOT_ID;
    uint64_t scan = 0;
    uint64_t steps = 0;
    struct vfs_dirent ent;
    krffs_node_t head;
    int rc;

    (void)mnt;
    sleep_lock_share(&d->vol->ring);
    rc = d->gone ? -ENOENT : 0;
    if (rc == 0 && d->offset != 0) {
        rc = krffs_head(fs, d->offset, &head) != 0 ? -EIO : KRFFS_IS_DIR(head.mode) ? 0 : -ENOTDIR;
        dir_id = head.id;
    }
    while (rc == 0) {
        if (krffs_head(fs, scan, &head) != 0) {
            rc = -EIO;
            break;
        }
        if (scan >= *cursor && head.type == KRFFS_RESERVED_NODE && head.parent_id == dir_id &&
            head.name[0] != '\0' && !krffs_hidden(fs, scan)) {
            k_memset(&ent, 0, sizeof(ent));
            k_strncpy(ent.name, (const char *)head.name, sizeof(ent.name));
            ent.name[sizeof(ent.name) - 1] = '\0';
            ent.ino = root ? krffs_node_ino(&head) : scan + 1;
            ent.is_dir = KRFFS_IS_DIR(head.mode) ? 1 : 0;
            ent.type = (int)VFS_DT_OF(krffs_mode_type(head.mode));
            if (put(arg, &ent, (uint32_t)scan + 1)) {
                break;
            }
            *cursor = (uint32_t)scan + 1;
        }
        scan = krffs_next_offset(fs, scan, &head);
        if (scan == 0 || ++steps >= krffs_max_steps(fs)) {
            break;
        }
    }
    sleep_lock_unshare(&d->vol->ring);
    return rc;
}

/* The one entry a `kv_readdir` takes. */
struct one_entry {
    struct vfs_dirent *ent;
    int taken;
};

/** The `vfs_dirent_put` of `kv_readdir`: take the first entry, and end the
 * listing at the second. */
static int take_one(void *arg, const struct vfs_dirent *ent, uint32_t next)
{
    struct one_entry *one = arg;

    (void)next;
    if (one->taken) {
        return 1;
    }
    *one->ent = *ent;
    one->taken = 1;
    return 0;
}

/** The `readdir` of `vfs_ops`, for a caller that wants one entry: 1 with `ent`
 * filled, 0 at the end, or `kv_iterate`'s error. */
static int kv_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor, struct vfs_dirent *ent)
{
    struct one_entry one;
    int rc;

    one.ent = ent;
    one.taken = 0;
    rc = kv_iterate(mnt, handle, cursor, take_one, &one);
    return rc != 0 ? rc : one.taken;
}

/** After a write or a truncation of the boot root, whose dirty pages the page
 * cache holds: let the writer write some back when they pass their limit
 * (`pc_balance_dirty`), as Linux's `generic_perform_write` calls
 * `balance_dirty_pages_ratelimited`. The buffer cache holds back a volume's
 * writer itself. */
static void root_throttle(const struct krffs_volume *vol)
{
    if (is_boot_root(vol)) {
        (void)pc_balance_dirty();
    }
}

/** A write or truncation of `n` begins, under the namespace lock. */
static void writer_begins(struct krffs_volume *vol, struct krffs_inode *n)
{
    vol->writer = n;
    vol->stored = 0;
    vol->lost = 0;
}

/** The end of what `writer_begins` began: whether the disk refused data that it
 * stored. */
static int writer_ends(struct krffs_volume *vol)
{
    vol->writer = NULL;
    return vol->lost;
}

/**
 * Write a file under the namespace lock: the bytes written; -EROFS on a mount
 * that takes no change; -EFBIG for a write that would reach past 4 GiB; -ENOSPC
 * when the file could not grow; or -EIO. The node may move, which its record
 * follows, a failure after it included (`kv_moved`). Data the disk refused is
 * -EIO though the core counts what a reader sees: the file has its old length
 * and place, and the mount goes on.
 */
static int32_t kv_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                        uint64_t offset)
{
    struct krffs_inode *n = handle;
    struct krffs_volume *vol = n->vol;
    uint64_t at;
    int written;
    int rc = begin_write(mnt);

    if (rc != 0) {
        return rc;
    }
    if (offset > 0xFFFFFFFFull || offset + count > 0xFFFFFFFFull) {
        vfs_ns_unlock(mnt);
        return -EFBIG;
    }
    at = n->offset;
    writer_begins(vol, n);
    written = krffs_write_at(vol->fs, &at, buf, count, (uint32_t)offset);
    if (writer_ends(vol)) {
        written = KRFFS_EIO;
    }
    vfs_ns_unlock(mnt);
    root_throttle(vol);
    if (written == KRFFS_ENOSPACE) {
        return -ENOSPC;
    }
    return written < 0 ? -EIO : (int32_t)written;
}

/**
 * Truncate a file under the namespace lock: 0; -EROFS on a mount that takes no
 * change; -EFBIG for a size of 4 GiB or more; -ENOSPC when the file could not
 * grow; or -EIO. The node may move, as in `kv_write`.
 */
static int kv_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times)
{
    struct krffs_inode *n = handle;
    struct krffs_volume *vol = n->vol;
    int rc = begin_write(mnt);

    if (rc != 0) {
        return rc;
    }
    if (size > 0xFFFFFFFFull) {
        vfs_ns_unlock(mnt);
        return -EFBIG;
    }
    writer_begins(vol, n);
    rc = krffs_resize_node_at(vol->fs, n->offset, (uint32_t)size, NULL, stamp_times);
    if (writer_ends(vol)) {
        rc = KRFFS_EIO;
    }
    vfs_ns_unlock(mnt);
    root_throttle(vol);
    if (rc == KRFFS_ENOSPACE) {
        return -ENOSPC;
    }
    return rc == 0 ? 0 : -EIO;
}

/** The `lock_write` operation: one write or truncation of the file at a time,
 * with no other lock held, since its caller may wait for a page of the
 * program's. */
static void kv_lock_write(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    sleep_lock_take(&((struct krffs_inode *)node)->write);
}

/** The `unlock_write` operation. */
static void kv_unlock_write(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    sleep_lock_give(&((struct krffs_inode *)node)->write);
}

/** Write the cache blocks that hold bytes `at` to `at + len - 1` of the
 * volume, whatever their tags; 0 or the first write's -errno. */
static int sync_bytes(struct krffs_volume *vol, uint64_t at, uint64_t len)
{
    uint64_t blk;
    int rc = 0;

    for (blk = at / BCACHE_BLOCK_BYTES; rc == 0 && blk <= (at + len - 1) / BCACHE_BLOCK_BYTES;
         blk++) {
        rc = bcache_sync_block(vol->dev, blk);
    }
    return rc;
}

/**
 * Write the backward link a resize of the node at `at` may have left dirty:
 * that of the node after the free node that follows it, which a shrink and a
 * grow with a surplus fix after their last sync point. Nothing when the next
 * node is not free, since every change of the ring between them ends at a
 * sync point. 0, -EIO for a header that cannot be read, or the write's
 * -errno.
 */
static int sync_link_after(struct krffs_volume *vol, uint64_t at)
{
    krffs_node_t head;
    uint64_t next;

    if (krffs_head(vol->fs, at, &head) != 0) {
        return -EIO;
    }
    next = krffs_next_offset(vol->fs, at, &head);
    if (next == 0) {
        return 0;
    }
    if (krffs_head(vol->fs, next, &head) != 0) {
        return -EIO;
    }
    if (head.type != KRFFS_FREE_NODE) {
        return 0;
    }
    return sync_bytes(vol, krffs_next_offset(vol->fs, next, &head) + KRFFS_FIELD_PREVIOUS,
                      sizeof(head.previous_node_size));
}

/**
 * Write what a file left dirty, under the namespace lock: the blocks its
 * writes and truncations dirtied, then the blocks of its header, then the
 * backward link its last resize fixed. The caller, `vfs_fsync`, flushes the
 * device after.
 *
 * Every write of the core that changes the ring or stores data ends at a
 * sync point, which writes the whole device, so what an operation leaves
 * dirty is header fields: the file's length, size and times, and the
 * backward link of the node after a shrunk one. The header and the link are
 * written by their offsets, whatever tags their blocks have: a change of
 * mode, owner or times dirties the header outside a write, a neighbour's
 * write or truncate retags a block, and a file closed and opened again has
 * a new record and so a new tag. A NULL handle, a sync of the whole volume,
 * and a mount a failed write made read-only write every dirty buffer of the
 * device, since a sync point that failed leaves blocks of any file dirty,
 * the failed one too.
 *
 * The boot root's page cache has no write of one file, so every dirty page is
 * written, and the writes the flusher or reclaim has in flight are waited for
 * (`pc_sync_wait`), a failure of which is recorded as it happens
 * (`page_failed`).
 *
 * Returns 0 or the writeback's -errno, with the buffers that failed still
 * dirty; -EIO for data of the file that the disk refused, which the next
 * `fsync` of each description also reports, and for a file of a mount the core
 * halted, since the file may be in no directory. Data of other files is
 * theirs to report (`volume_settle`).
 */
static int kv_fsync(struct vfs_mount *mnt, void *handle)
{
    struct krffs_volume *vol = vol_of(mnt);
    struct krffs_inode *n = handle;
    int rc;

    vfs_ns_lock(mnt);
    if (n && vol->fs->halted) {
        rc = -EIO;
    } else if (is_boot_root(vol)) {
        rc = pc_sync_wait() == 0 ? 0 : -EIO;
    } else if (!n || !vol->writable || (mnt->flags & VFS_MS_RDONLY)) {
        rc = bcache_sync(vol->dev);
        (void)volume_settle(vol, NULL);
    } else {
        rc = bcache_sync_owned(vol->dev, owner_of(n));
        if (rc == 0) {
            rc = sync_bytes(vol, n->offset, sizeof(krffs_node_t));
        }
        if (rc == 0) {
            rc = sync_link_after(vol, n->offset);
        }
        if (volume_settle(vol, n) && rc == 0) {
            rc = -EIO;
        }
    }
    vfs_ns_unlock(mnt);
    return rc;
}

/**
 * The errno of a creation that failed in the core: -ENOSPC for a volume with
 * no room; -EINVAL for a directory whose identifier another directory has
 * (`KRFFS_ETAKEN`), the answer for a name the file system cannot hold; and
 * -EIO for a read, a write or a sync of the medium that failed, which a
 * device removed during the creation causes. A path the core could not use
 * is -EIO too: the directory the name goes in is held, so only a failed
 * read loses it.
 */
static int made_errno(int rc)
{
    if (rc == KRFFS_ETAKEN) {
        return -EINVAL;
    }
    return rc == KRFFS_ENOSPACE ? -ENOSPC : -EIO;
}

/** The owner a node is made with: the caller's file-system user id, which
 * the core writes before the node's name, and root's when there is no
 * caller. */
static uint32_t maker_uid(void)
{
    return current_proc ? current_fsuid() : 0;
}

/**
 * The group a node made in `d` has, in `*gid`, and the set-group-ID bit a
 * directory made there takes, in `*bit`, as Linux's `inode_init_owner` gives
 * them: a set-group-ID directory's group and its bit, or else the caller's
 * file-system group id, root's when there is no caller, and no bit. The root
 * directory's mode is the format's, which has no set-group-ID bit. Under the
 * namespace lock.
 */
static void maker_gid(const struct krffs_inode *d, uint32_t *gid, uint32_t *bit)
{
    *bit = d->mode & 02000u;
    *gid = *bit ? d->gid : current_proc ? current_fsgid() : 0;
}

/**
 * Make the node `name` in `d` with the type bits and the permission bits of
 * `mode`, already masked by the caller's umask, owned by the caller, and with
 * `made` not NULL give its place. Under `ring` held alone.
 *
 * On a volume the mode and the owner are on the medium before the name. The
 * boot root makes the node root's, with 0644, or 0755 for a directory, and
 * stores the owner and the mode after the name, as a change of them does, and
 * another id where a removed file has the number (`number_apart`).
 *
 * A name that is already there answers -EEXIST. The core would answer
 * success, which would make this a creation of somebody else's file: its
 * mode, its owner and the caller's O_EXCL all belong to the open that finds
 * it. Otherwise 0, -ENAMETOOLONG for a path that does not fit, `made_errno`'s
 * answer for a creation that failed in the core, or -EIO when the new node
 * cannot be found or its owner or its id stored.
 */
static int add_node(struct krffs_inode *d, const char *name, uint32_t mode, uint64_t *made)
{
    struct krffs_volume *vol = d->vol;
    int root = is_boot_root(vol);
    uint32_t type = mode & KRFFS_S_IFMT;
    char path[256];
    krffs_attrs_t set;
    uint64_t at;
    uint32_t gid, bit;
    int rc = join(d, name, path, sizeof(path));

    if (rc != 0) {
        return rc;
    }
    if (krffs_child_at_err(vol->fs, d->offset, name, &rc) != KRFFS_NO_NODE) {
        return -EEXIST;
    }
    if (rc == -EIO) {
        return rc;
    }
    maker_gid(d, &gid, &bit);
    set.uid = maker_uid();
    set.gid = gid;
    set.mode = (uint16_t)(mode & 07777u);
    if (type == KRFFS_S_IFDIR) {
        set.mode |= (uint16_t)bit;
        rc = root ? krffs_mkdir_at(vol->fs, path, 0755, 0, 0)
                  : krffs_mkdir_at(vol->fs, path, set.mode, set.uid, set.gid);
    } else if (type == KRFFS_S_IFREG) {
        rc = root ? krffs_create_at(vol->fs, path)
                  : krffs_create_node_at(vol->fs, path, set.mode, set.uid, set.gid);
    } else {
        rc = root ? krffs_create_node_at(vol->fs, path, (uint16_t)(type | set.mode), 0, 0)
                  : krffs_create_node_at(vol->fs, path, (uint16_t)(type | set.mode), set.uid,
                                         set.gid);
    }
    if (rc != 0) {
        return made_errno(rc);
    }
    if (!root && !made) {
        return 0;
    }
    at = krffs_child_at(vol->fs, d->offset, name);
    if (at == KRFFS_NO_NODE ||
        (root && (krffs_set_new_owner(vol->fs, at, &set) != 0 || number_apart(vol, at) != 0))) {
        return -EIO;
    }
    if (made) {
        *made = at;
    }
    return 0;
}

/** Make a node as `add_node` does, and with `node` not NULL give its record,
 * held. The record's memory is had before the name is made, so that -ENOMEM
 * has made nothing and the call may run again. Under `ring` held alone. */
static int make_node(struct krffs_inode *d, const char *name, uint32_t mode, void **node)
{
    struct krffs_inode *room = node ? kzalloc(sizeof(*room)) : NULL;
    uint64_t at = 0;
    int rc;

    if (node && !room) {
        return -ENOMEM;
    }
    rc = add_node(d, name, mode, node ? &at : NULL);
    if (rc == 0 && node) {
        return inode_fill(d->vol, at, room, node);
    }
    kfree(room);
    return rc;
}

/** Create the regular file `name` in `dir`, made by `make_node`, with its
 * errors, and those of `names_begin`. */
static int kv_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, void **node)
{
    struct krffs_inode *d = dir ? dir : mnt->root;
    int rc = names_begin(mnt, d);

    return rc != 0 ? rc : names_end(mnt, make_node(d, name, KRFFS_S_IFREG | (mode & 07777u), node));
}

/**
 * A FIFO or a socket `name` in `dir`, made as `kv_create` makes a file, with
 * its type bits on the medium before its name. A device node has a number the
 * format has no field for, and answers -EPERM, or -EROFS on a mount that takes
 * no change.
 */
static int kv_mknod(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode,
                    uint32_t rdev, void **node)
{
    struct krffs_inode *d = dir ? dir : mnt->root;
    uint32_t type = mode & KRFFS_S_IFMT;
    int rc;

    (void)rdev;
    if (type != KRFFS_S_IFIFO && type != KRFFS_S_IFSOCK) {
        return refuses_writes(vol_of(mnt), mnt) ? -EROFS : -EPERM;
    }
    rc = names_begin(mnt, d);
    return rc != 0 ? rc : names_end(mnt, make_node(d, name, type | (mode & 07777u), node));
}

/** `kv_unlink` in `d`, under `ring` held alone. A file that somebody holds
 * comes back in `*held`, held, for the caller to put once `ring` is free. */
static int unlink_in(struct krffs_inode *d, const char *name, struct krffs_inode **held)
{
    struct krffs_volume *vol = d->vol;
    krffs_node_t head;
    int rc;
    uint64_t at = krffs_child_at_err(vol->fs, d->offset, name, &rc);

    if (at == KRFFS_NO_NODE) {
        return rc;
    }
    if (krffs_head(vol->fs, at, &head) != 0) {
        return -EIO;
    }
    if (KRFFS_IS_DIR(head.mode)) {
        return -EISDIR;
    }
    *held = inode_find(vol, at);
    krffs_stamp_parent(vol->fs, at);
    if (!*held) {
        name_goes(vol, node_number(vol, &head, at));
        return krffs_remove_at(vol->fs, at) == 0 ? 0 : -EIO;
    }
    if (krffs_orphan_at(vol->fs, at) != 0) {
        return -EIO;
    }
    inode_unnamed(*held, node_number(vol, &head, at));
    return 0;
}

/**
 * Remove `name` from `dir`.
 *
 * A name taken off a file somebody holds leaves the node, which keeps that
 * holder's file alive, and the last put frees it (`kv_put`); the node of any
 * other file is freed here. 0, `names_begin`'s errors, -ENOENT for a missing
 * name, -EISDIR for a directory, or -EIO for a name the core does not remove.
 */
static int kv_unlink(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct krffs_inode *d = dir ? dir : mnt->root;
    struct krffs_inode *held = NULL;
    int rc = names_begin(mnt, d);

    if (rc != 0) {
        return rc;
    }
    rc = names_end(mnt, unlink_in(d, name, &held));
    if (held) {
        kv_put(mnt, held);
    }
    return rc;
}

/**
 * A directory `name` in `dir`, made by `make_node`; in a set-group-ID directory
 * it takes the bit as well as the group. Its errors are `kv_create`'s, -EINVAL
 * among them for a name whose directory identifier another directory has.
 */
static int kv_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode)
{
    struct krffs_inode *d = dir ? dir : mnt->root;
    int rc = names_begin(mnt, d);

    return rc != 0 ? rc : names_end(mnt, make_node(d, name, KRFFS_S_IFDIR | (mode & 07777u), NULL));
}

/** Whether the directory of the record `n` is in use: a description has it, an
 * O_PATH one or one in flight on a socket among them, a bind shows it, or it is
 * a process's working directory or root (`proc_dir_held`), through any mount of
 * the volume. The hold of a walk that passes is no use. */
static int dir_in_use(struct vfs_mount *mnt, const struct krffs_inode *n)
{
    return n->kept > 0 || proc_dir_held(mnt, n, 0) || proc_dir_held(mnt, n, 1);
}

/** `kv_rmdir` in `d`, under `ring` held alone, with `*held` as in
 * `unlink_in`. */
static int rmdir_in(struct vfs_mount *mnt, struct krffs_inode *d, const char *name,
                    struct krffs_inode **held)
{
    struct krffs_volume *vol = d->vol;
    char path[256];
    krffs_node_t head;
    uint64_t at;
    int rc = join(d, name, path, sizeof(path));

    if (rc != 0) {
        return rc;
    }
    at = krffs_child_at_err(vol->fs, d->offset, name, &rc);
    if (at == KRFFS_NO_NODE) {
        return rc;
    }
    if (krffs_head(vol->fs, at, &head) != 0) {
        return -EIO;
    }
    if (!KRFFS_IS_DIR(head.mode)) {
        return -ENOTDIR;
    }
    *held = inode_find(vol, at);
    if (*held && dir_in_use(mnt, *held)) {
        return -EBUSY;
    }
    if (krffs_rmdir_at(vol->fs, path) != 0) {
        return -ENOTEMPTY;
    }
    if (*held) {
        inode_goes(*held);
    }
    inotify_gone(mnt, node_number(vol, &head, at));
    return 0;
}

/**
 * Remove the directory `name` from `dir`: -ENOENT for a name that is not there,
 * -ENOTDIR for one that is not a directory, then -EBUSY and -ENOTEMPTY.
 *
 * A directory in use (`dir_in_use`) stays, with -EBUSY: this file system has no
 * name for a directory nobody can reach. One that only a walk holds goes, and
 * the walk finds nothing in it (`gone`). Otherwise 0, `names_begin`'s errors,
 * -ENAMETOOLONG, -EIO for a header that cannot be read, or -ENOTEMPTY for any
 * removal that fails in the core.
 */
static int kv_rmdir(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct krffs_inode *d = dir ? dir : mnt->root;
    struct krffs_inode *held = NULL;
    int rc = names_begin(mnt, d);

    if (rc != 0) {
        return rc;
    }
    rc = names_end(mnt, rmdir_in(mnt, d, name, &held));
    if (held) {
        kv_put(mnt, held);
    }
    return rc;
}

/** The `dir_removed` of `vfs_ops`. */
static int kv_dir_removed(const void *dir)
{
    return ((const struct krffs_inode *)dir)->gone;
}

/* A rename's destination, for `kv_held`. */
struct held_node {
    struct krffs_volume *vol;
    struct krffs_inode *n; /* the record, held, once it was found */
    uint64_t ino;          /* the node's number */
};

/** Whether somebody holds the node at `offset`, for `krffs_rename_err`, with
 * its record held in `arg` when somebody does. Nothing refuses the rename any
 * more, so that inotify hears of a replaced file nobody holds here
 * (`name_goes`). */
static int kv_held(void *arg, uint64_t offset)
{
    struct held_node *h = arg;
    krffs_node_t head;

    h->n = inode_find(h->vol, offset);
    if (krffs_head(h->vol->fs, offset, &head) == 0) {
        h->ino = node_number(h->vol, &head, offset);
        if (!h->n) {
            name_goes(h->vol, h->ino);
        }
    }
    return h->n != NULL;
}

/** Give the file of the boot root `vol` that had the number `was` and is `name`
 * in `d` now the number of its new name (`krffs_node_ino`), or one of its own
 * where a removed file has that (`number_apart`), and tell the VFS: 0 or -EIO.
 * Under `ring` held alone. */
static int root_renumbered(struct krffs_volume *vol, uint64_t was, const struct krffs_inode *d,
                           const char *name)
{
    krffs_node_t head;
    int rc;
    uint64_t at = krffs_child_at_err(vol->fs, d->offset, name, &rc);

    if (at == KRFFS_NO_NODE || number_apart(vol, at) != 0 || krffs_head(vol->fs, at, &head) != 0) {
        return -EIO;
    }
    if (inotify_mount_watched(vol->mnt) || vol->mnt->ino_errs) {
        vfs_ino_renumber(vol->mnt, was, krffs_node_ino(&head), 0);
    }
    return 0;
}

/** `kv_rename` from `od` to `nd`, under `ring` held alone, with `*held` as in
 * `unlink_in`, for the destination. */
static int rename_in(struct krffs_inode *od, const char *oldname, struct krffs_inode *nd,
                     const char *newname, struct krffs_inode **held)
{
    struct krffs_volume *vol = od->vol;
    struct held_node to_go;
    char from[256];
    char to[256];
    krffs_node_t head;
    uint64_t orphaned;
    uint64_t src;
    uint64_t dst;
    uint64_t was;
    int rc = join(od, oldname, from, sizeof(from));

    if (rc == 0) {
        rc = join(nd, newname, to, sizeof(to));
    }
    if (rc != 0) {
        return rc;
    }
    src = krffs_child_at_err(vol->fs, od->offset, oldname, &rc);
    if (src == KRFFS_NO_NODE) {
        return rc;
    }
    if (krffs_head(vol->fs, src, &head) != 0) {
        return -EIO;
    }
    if (KRFFS_IS_DIR(head.mode)) {
        return -EPERM;
    }
    was = node_number(vol, &head, src);
    dst = krffs_child_at_err(vol->fs, nd->offset, newname, &rc);
    if (dst == KRFFS_NO_NODE && rc == -EIO) {
        return rc;
    }
    if (dst != KRFFS_NO_NODE && dst != src) {
        if (krffs_head(vol->fs, dst, &head) != 0) {
            return -EIO;
        }
        if (KRFFS_IS_DIR(head.mode)) {
            return -EISDIR;
        }
    }
    to_go.vol = vol;
    to_go.n = NULL;
    to_go.ino = 0;
    rc = krffs_rename_err(vol->fs, from, to, kv_held, &to_go, &orphaned);
    *held = to_go.n;
    if (orphaned != KRFFS_NO_NODE) {
        inode_unnamed(to_go.n, to_go.ino);
    }
    if (rc != 0) {
        return -EIO;
    }
    return is_boot_root(vol) && dst != src ? root_renumbered(vol, was, nd, newname) : 0;
}

/**
 * Rename `oldname` in `olddir` to `newname` in `newdir`: -ENOENT for a source
 * that is not there, -EPERM for a source that is a directory, whose children
 * refer to it by an identifier made from its name, and -EISDIR for a
 * destination that is one.
 *
 * A rename over a file somebody holds removes it as surely as an unlink
 * does, so the core takes the name off it and keeps the node for the holder
 * (`kv_held`, asked of the destination the core itself found), only once
 * nothing can refuse the rename, and its last put frees it. A rename to the
 * name the file has already does nothing. Otherwise 0, `names_begin`'s errors,
 * -ENAMETOOLONG, or -EIO for a header that cannot be read or a rename that
 * failed in the core.
 */
static int kv_rename(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                     const char *newname)
{
    struct krffs_inode *od = olddir ? olddir : mnt->root;
    struct krffs_inode *nd = newdir ? newdir : mnt->root;
    struct krffs_inode *held = NULL;
    int rc = nd->gone ? -ENOENT : names_begin(mnt, od);

    if (rc != 0) {
        return rc;
    }
    rc = names_end(mnt, rename_in(od, oldname, nd, newname, &held));
    if (held) {
        kv_put(mnt, held);
    }
    return rc;
}

/**
 * The attributes the format keeps: the permission bits, the owner and the
 * times, under the namespace lock, with a new change time, in one hold of
 * `ring`, so that a stat finds all of a change or none. The type field of the
 * mode is the node's kind and is not changed. The root directory's attributes
 * are the format's on a volume, and a call for it answers 0 and changes
 * nothing; the boot root's stores its owner alone, with the change time.
 * Returns 0, -EROFS on a mount that takes no change, -ENOENT for a directory
 * that was removed, or -EIO for a header that cannot be read or a medium that
 * fails; no placement of the header is refused. `krffs_set_attrs_at` says what
 * a failed call leaves on a volume, and `krffs_store_attrs_at` on the boot
 * root.
 */
static int kv_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    struct krffs_inode *n = node;
    struct krffs_volume *vol = n->vol;
    int root = is_boot_root(vol);
    krffs_attrs_t set;
    krffs_node_t head;
    int which = 0;
    int rc = begin_write(mnt);

    if (rc != 0) {
        return rc;
    }
    if (n->offset == 0) {
        what = root ? what & ~(VFS_SET_MODE | VFS_SET_ATIME | VFS_SET_MTIME) : 0;
    }
    if (n->gone || what == 0) {
        rc = n->gone ? -ENOENT : 0;
        vfs_ns_unlock(mnt);
        return rc;
    }
    which |= (what & VFS_SET_MODE) ? KRFFS_SET_MODE : 0;
    which |= (what & VFS_SET_UID) ? KRFFS_SET_UID : 0;
    which |= (what & VFS_SET_GID) ? KRFFS_SET_GID : 0;
    which |= (what & VFS_SET_ATIME) ? KRFFS_SET_ATIME : 0;
    which |= (what & VFS_SET_MTIME) ? KRFFS_SET_MTIME : 0;
    set.mode = (uint16_t)st->mode;
    set.uid = st->uid;
    set.gid = st->gid;
    set.atime.seconds = st->atime_sec;
    set.atime.nanoseconds = st->atime_nsec;
    set.mtime.seconds = st->mtime_sec;
    set.mtime.nanoseconds = st->mtime_nsec;
    sleep_lock_take(&vol->ring);
    rc = root ? krffs_store_attrs_at(vol->fs, n->offset, which, &set)
              : krffs_set_attrs_at(vol->fs, n->offset, which, &set);
    if (krffs_head(vol->fs, n->offset, &head) == 0) {
        inode_attrs(n, &head);
    }
    sleep_lock_give(&vol->ring);
    vfs_ns_unlock(mnt);
    return rc == 0 ? 0 : -EIO;
}

/** The volume's size and free bytes in 1 KiB blocks, the magic number,
 * KRFFS_FILE_SYSTEM_MAGIC or the boot root's "KRFF", and the longest name;
 * always 0. */
static int kv_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    struct krffs_volume *vol = vol_of(mnt);

    st->magic = is_boot_root(vol) ? 0x4B524646u : KRFFS_FILE_SYSTEM_MAGIC;
    st->bsize = 1024;
    st->blocks = vol->fs->size / 1024u;
    sleep_lock_share(&vol->ring);
    st->bfree = krffs_free_at(vol->fs) / 1024u;
    sleep_lock_unshare(&vol->ring);
    st->namelen = KRFFS_FILE_NAME_BUFFER_SIZE - 1;
    return 0;
}

/** Write every dirty buffer of the volume under the namespace lock, even after
 * a write failure, but none once the core halted it (`kv_halted`): -EIO. The
 * boot root's pages are written without that lock, which a writer may keep for
 * long: 0, or -EIO when a page's write or a flush failed during the wait. */
static int kv_sync(struct vfs_mount *mnt)
{
    if (is_boot_root(vol_of(mnt))) {
        return pc_sync_wait() == 0 ? 0 : -EIO;
    }
    return kv_fsync(mnt, NULL);
}

/**
 * The unmount that wrote the clean flag is not happening after all.
 *
 * The flag says a volume nobody is writing, and this one is still mounted
 * and writable. It goes back on; a volume where that write or its flush
 * fails is one no check would repair after a stop, so the mount takes no
 * more writes.
 */
static void kv_abort_unmount(struct vfs_mount *mnt)
{
    struct krffs_volume *vol = vol_of(mnt);

    if (is_boot_root(vol) || refuses_writes(vol, mnt)) {
        return;
    }
    if (krffs_set_dirty(vol->fs, 1) != 0 || bcache_sync(vol->dev) != 0 ||
        bcache_flush(vol->dev) != 0) {
        klog(KLOG_WARN, "krffs",
             "unmount: the volume would not take its dirty flag back: read-only");
        (void)vfs_mount_stop(mnt, 0);
    }
}

/**
 * Flush the volume, then clear and flush its dirty flag.
 *
 * Earlier writes must reach the medium before the cleared flag can.
 * A mount made read-only, with stale backward links, whose repair left
 * repeated names unsearched, or with an open file that lost its name, as
 * at a shutdown, keeps its dirty flag.
 * If the clear fails, the flag may already be on the device, and the mount
 * takes no more writes. The boot root is only written out: the shutdown clears
 * its flag (`krffs_disk_mark_clean` in kernel.c). Returns 0, the sync's -errno,
 * or -EIO.
 */
static int kv_prepare_unmount(struct vfs_mount *mnt)
{
    struct krffs_volume *vol = vol_of(mnt);
    int rc = kv_sync(mnt);

    if (rc != 0 || is_boot_root(vol) || !vol->writable || (mnt->flags & VFS_MS_RDONLY)) {
        return rc;
    }
    if (bcache_flush(vol->dev) != 0) {
        return -EIO;
    }
    if (vol->fs->halted) {
        klog(KLOG_WARN, "krffs", "unmount: a moved file's copy was not withdrawn; repair owed");
        return 0;
    }
    if (vol->fs->stale_links) {
        klog(KLOG_WARN, "krffs", "unmount: backward link repair owed");
        return 0;
    }
    if (vol->fs->check_owed) {
        klog(KLOG_WARN, "krffs", "unmount: a check is owed");
        return 0;
    }
    if (vol->fs->orphans != 0) {
        klog(KLOG_WARN, "krffs", "unmount: nodes without a name; the next mount frees them");
        return 0;
    }
    if (krffs_set_dirty(vol->fs, 0) != 0) {
        (void)vfs_mount_stop(mnt, 0);
        klog(KLOG_WARN, "krffs", "unmount: clean flag write failed: read-only");
        return -EIO;
    }
    return 0;
}

/** Free the volume and the records left, a grace period on: a walk of another
 * mount's names may still read either (`kv_walk_attrs`). */
static void volume_free(struct krffs_volume *vol)
{
    struct krffs_inode *n = vol->nodes;

    while (n) {
        struct krffs_inode *next = n->next;

        call_rcu(&n->rcu, memory_free);
        n = next;
    }
    call_rcu(&vol->rcu, memory_free);
}

/** Free what the mount kept in memory, the root directory's record among it,
 * after the unmount has written everything back. The boot root's stays, for the
 * page cache's writes and the shutdown, which ask it. */
static void kv_unmount(struct vfs_mount *mnt)
{
    struct krffs_volume *vol = vol_of(mnt);

    if (is_boot_root(vol)) {
        return;
    }
    refused_end(vol->dev);
    mnt->priv = NULL;
    mnt->root = NULL;
    volume_free(vol);
}

/** The canonical path of `node` within the volume; 0, -ENOENT for a node whose
 * name was removed, -EIO for a read that fails, or -ENAMETOOLONG for any other
 * path the core cannot make. */
static int kv_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct krffs_inode *n = node;
    int rc = -ENOENT;

    (void)mnt;
    sleep_lock_share(&n->vol->ring);
    if (!n->gone && !n->nameless) {
        rc = krffs_node_path_at(n->vol->fs, n->offset, buf, cap);
        rc = rc == 0 || rc == -EIO ? rc : -ENAMETOOLONG;
    }
    sleep_lock_unshare(&n->vol->ring);
    return rc;
}

static const struct vfs_ops krffs_volume_ops = {
    kv_lookup,
    0, /* lookup_rest */
    kv_hold,
    kv_put,
    kv_getattr,
    kv_setattr,
    kv_open,
    kv_release,
    kv_read,
    kv_write,
    kv_truncate,
    kv_fsync,
    kv_readdir,
    kv_iterate,
    kv_create,
    kv_unlink,
    kv_mkdir,
    kv_rmdir,
    kv_rename,
    0, /* link: KRFFS has none */
    0, /* readlink: KRFFS has none */
    kv_statfs,
    kv_sync,
    kv_prepare_unmount,
    kv_abort_unmount,
    kv_unmount,
    kv_path,
    0, /* symlink */
    kv_mknod,
    kv_pin,
    kv_unpin,
    0, /* remount */
    0, /* fallocate */
    0, /* fdatasync */
    0, /* lock_node */
    0, /* unlock_node */
    0, /* shutdown */
    0, /* xattr */
    0, /* cachestat */
    kv_put_unless_last,
    0, /* readlink_cached */
    0, /* read_frames */
    0, /* handle_node: the handle is the node */
    0, /* writeback */
    kv_lock_write,
    kv_unlock_write,
    0, /* rename_flags */
    0, /* tmpfile */
    0, /* uncache */
    kv_phase_of,
    0, /* data_at */
    0, /* check_acl */
    kv_walk_attrs,
    0, /* unlink_absent */
    0, /* flush */
    0, /* map */
    0, /* umount_begin */
    0, /* open_cut */
    0, /* create_open */
    0, /* bmap */
    0, /* node_lock */
    0, /* lookup_rcu */
    kv_hold_unless_gone,
    kv_dir_removed,
    0, /* lookup_name */
    0, /* give */
    0, /* removal_takes */
    0, /* append */
    0, /* seek_extent */
    0, /* write_data */
    0, /* known_ino */
    0, /* write_range */
    0, /* data_error */
};

/** A volume in memory for the mount `mnt` of the region `fs`, or of its own
 * with NULL, on `dev`, with the core's calls to it set and no record yet; NULL
 * for want of memory. */
static struct krffs_volume *volume_new(struct vfs_mount *mnt, block_device_t *dev,
                                       krffs_mount_t *fs)
{
    struct krffs_volume *vol = kzalloc(sizeof(*vol));

    if (!vol) {
        return NULL;
    }
    vol->dev = dev;
    vol->mnt = mnt;
    vol->fs = fs ? fs : &vol->region;
    vol->fs->owner = vol;
    vol->fs->on_halt = kv_halted;
    vol->fs->on_move = kv_moved;
    vol->fs->ring = kv_ring;
    sleep_lock_init(&vol->ring, &ring_record, SLEEP_LOCK_FILE);
    spin_lock_init(&vol->lock, "krffs nodes");
    return vol;
}

/** Give the mount `mnt` its private state, `vol`, and its root directory's
 * record: 0, -ENOMEM or -EIO. */
static int volume_begins(struct vfs_mount *mnt, struct krffs_volume *vol)
{
    int rc;

    sleep_lock_share(&vol->ring);
    rc = inode_for(vol, 0, &mnt->root);
    sleep_lock_unshare(&vol->ring);
    if (rc == 0) {
        mnt->priv = vol;
        mnt->names_after_call = 1;
    }
    return rc;
}

/**
 * Repair the dirty volume of the writable mount `mnt` (`krffs_repair_at`),
 * and make the mount read-only when the search for repeated names was left
 * unfinished, since a write could act on one of two nodes of one name.
 * 0, or -1 when the repair failed and the mount is refused.
 */
static int kv_repair(struct krffs_volume *vol, struct vfs_mount *mnt)
{
    uint32_t links = 0;
    uint32_t orphans = 0;
    uint32_t doubles = 0;
    int rc;

    klog(KLOG_WARN, "krffs", "check: the volume was not unmounted cleanly");
    bcache_recovering(vol->dev, 1);
    rc = krffs_repair_at(vol->fs, &links, &orphans, &doubles);
    bcache_recovering(vol->dev, 0);
    if (rc != 0) {
        klog(KLOG_ERR, "krffs", "mount: refused: the volume cannot be repaired here");
        return -1;
    }
    klog(KLOG_WARN, "krffs",
         "check: repaired: %d backward link(s), %d orphan(s), %d repeated name(s)", (int)links,
         (int)orphans, (int)doubles);
    if (vol->fs->check_owed) {
        klog(KLOG_WARN, "krffs", "check: left unfinished; mounted read-only; run fsck.krffs");
        vol->writable = 0;
        vfs_mount_flags_set(mnt, VFS_MS_RDONLY, VFS_MS_RDONLY);
    }
    return 0;
}

/** Read the first node of `vol`, a volume being mounted, into `*root`: 0, -EIO,
 * or -EINVAL for one that is no KRFFS root, with the reason logged. */
static int volume_first_node(struct krffs_volume *vol, krffs_node_t *root)
{
    if (krffs_head(vol->fs, 0, root) != 0) {
        klog(KLOG_ERR, "krffs", "mount: refused: the first node cannot be read");
        return -EIO;
    }
    if (root->magic != KRFFS_FILE_SYSTEM_MAGIC) {
        klog(KLOG_ERR, "krffs", "mount: refused: magic 0x%X, expected 0x%X", root->magic,
             KRFFS_FILE_SYSTEM_MAGIC);
        return -EINVAL;
    }
    if (root->type != KRFFS_ROOT_NODE) {
        klog(KLOG_ERR, "krffs", "mount: refused: the first node is type %d, not the root",
             root->type);
        return -EINVAL;
    }
    return 0;
}

/**
 * Mount the KRFFS volume on `dev`.
 *
 * The region is the whole device, since the format records no size of its
 * own: the ring tiles what it was made in, and a device larger than the image
 * fails the chain check rather than mounting short. Every failed mount logs
 * which rule the volume broke.
 *
 * A writable mount of a volume left dirty repairs it first. The backward
 * links are what a stop leaves wrong, and once they are repaired the chain
 * must pass the strict check; a writable mount then sets the dirty flag. A
 * read-only mount does not repair, and its walkers never read a backward
 * link, so its chain need only be walkable. The grain is the cache's block,
 * what the cache puts on the medium at a time, so a write of a field whose
 * changed bytes fall in two blocks fails rather than reach the medium in two
 * pieces. The sector is what the device writes whole: a block reaches it as
 * several sectors, and a stop can fall between them, so a size that
 * publishes a change to the chain is held to one sector.
 *
 * Returns 0; -EINVAL for a volume smaller than two headers, one whose first
 * node lacks the magic number or the root type, or a malformed ring; -EFBIG
 * for a volume of 4 GiB or more; -ENOMEM; or -EIO for a failed header
 * read, repair or dirty flag update. Refusal drops the private buffers
 * before giving up the device claim.
 */
static int krffs_volume_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags,
                              const char *options)
{
    struct krffs_volume *vol;
    uint64_t bytes;
    krffs_node_t root;
    int rc;

    (void)options;
    bytes = dev->sector_count * (uint64_t)dev->sector_size;
    if (bytes < sizeof(krffs_node_t) * 2) {
        klog(KLOG_ERR, "krffs", "mount: refused: the volume is too small");
        return -EINVAL;
    }
    if (bytes > 0xFFFFFFFFull) {
        klog(KLOG_ERR, "krffs", "mount: refused: the volume is larger than four gibibytes");
        return -EFBIG;
    }

    vol = volume_new(mnt, dev, NULL);
    if (!vol) {
        return -ENOMEM;
    }
    vol->region.backend = &volume_backend;
    vol->region.ctx = vol;
    vol->region.size = (uint32_t)bytes;
    vol->region.grain = BCACHE_BLOCK_BYTES;
    vol->region.sector = dev->sector_size;
    vol->region.sector_phase = dev->sector_phase;

    rc = volume_first_node(vol, &root);
    if (rc != 0) {
        goto refused;
    }
    vol->writable = !(flags & VFS_MS_RDONLY) && !(dev->flags & BLOCK_READ_ONLY);
    rc = krffs_chain_walk(vol->fs, vol->writable && (root.mode & KRFFS_MODE_DIRTY)
                                       ? KRFFS_WALK_RECOVERY
                                       : KRFFS_WALK_FORWARD);
    if (rc != 1) {
        klog(KLOG_ERR, "krffs", "mount: refused: %s",
             rc < 0 ? "the node chain cannot be read" : "the node chain is malformed");
        goto refused;
    }

    if (!vol->writable) {
        vfs_mount_flags_set(mnt, VFS_MS_RDONLY, VFS_MS_RDONLY);
        if (root.mode & KRFFS_MODE_DIRTY) {
            klog(KLOG_WARN, "krffs", "mount: a check is owed and this mount is read-only");
        }
    } else if ((root.mode & KRFFS_MODE_DIRTY) && kv_repair(vol, mnt) != 0) {
        rc = -EIO;
        goto refused;
    }

    rc = vol->writable ? krffs_chain_walk(vol->fs, KRFFS_WALK_LINKS) : 1;
    if (rc != 1) {
        klog(KLOG_ERR, "krffs", "mount: refused: %s",
             rc < 0 ? "the node chain cannot be read" : "the node chain is malformed");
        goto refused;
    }
    rc = volume_begins(mnt, vol);
    if (rc == 0 && vol->writable && krffs_set_dirty(vol->fs, 1) != 0) {
        klog(KLOG_ERR, "krffs", "mount: refused: the volume cannot be written");
        rc = -EIO;
    }
    if (rc != 0) {
        goto refused;
    }
    klog(KLOG_INFO, "krffs", "mount: %d bytes, %s", (int)vol->fs->size,
         vol->writable ? "read-write" : "read-only");
    if (vol->writable) {
        refused_begin(dev);
    }
    return 0;

refused:
    if (vol->writable) {
        /* The constructor still owns the writable device claim. */
        (void)bcache_drop(dev);
    }
    mnt->priv = NULL;
    mnt->root = NULL;
    volume_free(vol);
    return rc < 0 ? rc : -EINVAL;
}

/* The boot root's volume, NULL before its mount. */
static struct krffs_volume *root_volume;

/** Record `rc`, a failed write of a page of the boot root or a failed flush of
 * the disk's cache after its writes, among the root's write-back errors
 * (`vfs_wb_err_set`) for each description's next fsync and syncfs to report, as
 * the buffer cache records a failed block write of a mount's device
 * (`vfs_device_failed`): the root is on no mount's device. The page cache
 * keeps a page whose write failed dirty for a later write that may succeed;
 * after a failed flush the pages are clean and the next sync flushes again
 * without writing them. It calls this from any context (`pc_on_failure`), a
 * page fault's eviction among them. */
static void page_failed(int rc)
{
    vfs_wb_err_set(root_volume->mnt, rc);
}

/** The `krffs_throttle` of the boot root. */
static void throttle(void)
{
    (void)pc_balance_dirty();
}

/** Mount the boot root, whose region the boot brought up (`init_krffs`,
 * `init_krffs_disk_root`): 0, -ENOENT when it did not, -ENOMEM, or -EIO for a
 * root node that cannot be read. */
static int boot_root_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags,
                           const char *options)
{
    krffs_mount_t *fs = krffs_root_region();
    struct krffs_volume *vol;
    int rc;

    (void)dev;
    (void)flags;
    (void)options;
    if (!fs) {
        return -ENOENT;
    }
    vol = volume_new(mnt, NULL, fs);
    if (!vol) {
        return -ENOMEM;
    }
    vol->writable = 1;
    rc = volume_begins(mnt, vol);
    if (rc != 0) {
        volume_free(vol);
        return rc;
    }
    if (fs->halted) {
        vfs_mount_flags_set(mnt, VFS_MS_RDONLY, VFS_MS_RDONLY);
    }
    root_volume = vol;
    pc_on_failure(page_failed);
    krffs_throttle = throttle;
    return 0;
}

int krffs_root_keep(uint64_t until)
{
    return !root_volume || vfs_ns_keep_until(root_volume->mnt, until) == 0;
}

const struct vfs_type vfs_krffs_volume_type = {
    "krffs", krffs_volume_mount, &krffs_volume_ops, 0, VFS_NAMES_ASKED, 0, 0, VFS_DIRECT_ANY, 0, 0};
const struct vfs_type vfs_krffs_type = {
    "krffs", boot_root_mount, &krffs_volume_ops, 0, VFS_NAMES_ASKED, 0, 0, VFS_DIRECT_ANY, 0, 0};
