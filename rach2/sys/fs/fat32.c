/*
 * fat32.c: the `vfat` type, read and written. The contract is in fat32.h
 * and fat32.Readme.md; what is here is the check of the boot sector, the
 * FAT walk, the directory reader with its long names, the nodes the VFS
 * holds, the writer with its order of writes, and the check of a volume
 * that was not unmounted cleanly.
 *
 * Everything on the volume is reached through the buffer cache in 4 KiB
 * blocks, with one buffer held at a time. A cluster is at most 32 KiB and
 * a directory entry is 32 bytes, so a read of either is a run of block
 * copies.
 */

#include "fat32.h"

#include "../mm/kheap.h"

#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/rcu.h"
#include "../lib/refcount.h"
#include "../lib/spinlock.h"
#include "../panic.h"
#include "../proc/process.h"
#include "../proc/wait_queue.h"
#include "../rtc.h"
#include "bcache.h"
#include "fat32name.h"
#include "fatchange.h"
#include "fatcommon.h"
#include "refused.h"
#include "sleeplock.h"
#include "walkseq.h"

#define FAT_S_IFDIR 0040000u
#define FAT_S_IFREG 0100000u

#define FAT_EOC_MIN      0x0FFFFFF8u
#define FAT_BAD          0x0FFFFFF7u
#define FAT_MASK         0x0FFFFFFFu
#define FAT_MAX_CLUSTERS 0x0FFFFFEEu /* so no cluster number reaches the reserved 0x0FFFFFF0 */

#define ATTR_READ_ONLY 0x01
#define ATTR_HIDDEN    0x02
#define ATTR_SYSTEM    0x04
#define ATTR_VOLUME    0x08
#define ATTR_DIRECTORY 0x10
#define ATTR_LFN       0x0F

#define LFN_MAX_ENTRIES 20 /* 20 * 13 = 260 code units, past the 255 limit */

/*
 * The locks of a volume, in the order they are taken, as Linux's vfat has
 * `i_rwsem`, `s_lock` and `fat_lock` (fs/fat/fat.h in 6.12):
 *
 *   a file's `write`       one write or truncation of the file at a time
 *   the mount's namespace  every change of the volume, a file's bytes and the
 *     lock                 FAT among them
 *   `names`                the entries of the directories: held by a change of
 *                          them to its end, and by a lookup, a listing and a
 *                          path, which take it without the namespace lock
 *   a buffer of the cache  the bytes of one block
 *   `lock`                 a spinlock: the list of nodes, the last put, and the
 *                          fields of a node that a caller without the namespace
 *                          lock reads
 *
 * A read of a file takes `lock` alone, for its size and first cluster, and
 * goes again when the file was cut meanwhile (`cuts`), since the clusters it
 * read may have been another file's by then.
 */

struct fat_mount;

struct fat_node {
    struct rcu_head rcu;   /* first, for `node_free` */
    struct fat_node *next; /* the mount's list of nodes in memory */
    struct fat_mount *fm;
    volatile unsigned int refs; /* the holds (refcount.h); a node on the list has one */
    struct sleep_lock write;    /* `fat_lock_write` */
    int is_dir;
    uint32_t dir_cluster; /* the directory holding the entry; 0 for the root */
    uint32_t index;       /* entry index in that directory, or a number of the node's own
                             once a file's entry is gone (INDEX_GONE) */
    uint32_t first;       /* first cluster; 0 for an empty file or the root */
    uint32_t size;
    uint32_t cuts; /* the truncations that shortened the file, modulo 2^32 */
    uint16_t date, time, cdate, ctime, adate;
    uint8_t ctenth; /* creation time, hundredths of a second, 0 to 199 */
    uint8_t attr;
    uint8_t name11[11]; /* the short entry's name, for rewriting the entry */
    uint8_t lower;      /* its case bits */
    /* The entry is gone but a description or a directory still holds the
     * node: the chain is freed at the last put, and no lookup finds it. */
    int unlinked;
    struct fat_node *up; /* of a directory with no entry, the one it was in, held for its `..` */
    /* The last cluster reached by a read, so a sequential read walks the
     * chain once rather than from the start on every call. */
    uint32_t hint_index;
    uint32_t hint_cluster;
};

/* A name that `prepare_name` made for a directory: checked, and either a
 * short entry alone or long entries in front of an alias no entry of the
 * directory uses. */
struct new_name {
    uint8_t name11[11];
    uint8_t lower;
    uint16_t units[FAT_NAME_UNITS];
    uint32_t count;   /* UTF-16 units, 0 for a short-only name */
    uint32_t entries; /* long entries, 0 for a short-only name */
};

struct fat_mount {
    struct rcu_head rcu; /* first, for `node_free` */
    block_device_t *dev;
    uint32_t spc;      /* sectors per cluster, a power of two to 64 */
    uint32_t reserved; /* sectors before the first FAT */
    uint32_t nfats;
    uint32_t total; /* sectors in the volume */
    uint32_t fatsz; /* sectors in one FAT */
    uint32_t root_cluster;
    uint32_t data_start;    /* the sector of cluster 2 */
    uint32_t cluster_count; /* data clusters, numbered 2 to cluster_count + 1 */
    uint32_t active_fat;    /* the FAT that is read: 0, or the one the flags name */
    uint32_t uid, gid, umask;
    int free_known; /* free_clusters has been counted and is kept current */
    uint32_t free_clusters;
    uint32_t fsinfo_sector; /* 0 when the volume has none */
    int mirrored;           /* every FAT write goes to both copies */
    int writable;
    int dirty_set;       /* the dirty flag has been written for this mount */
    uint32_t alloc_hint; /* where the next first-fit search starts */
    struct vfs_mount *mnt;
    struct sleep_lock names;
    struct spinlock lock;
    struct fat_node *nodes;          /* the nodes in memory, from the heap */
    uint32_t gone;                   /* the files removed, modulo 2^32 */
    uint32_t freeing;                /* the removed nodes let go of whose chain is not free yet */
    struct new_name nn;              /* the name a create, mkdir or rename is writing */
    uint8_t kept[BLOCK_SECTOR_SIZE]; /* the entries a rename in place replaces */
    struct fat_change change;        /* the entries a change of names writes */
};

/* The bit of `index` that no entry's index has: a directory has at most 65536
 * entries by the format. */
#define INDEX_GONE 0x80000000u

/* The records of the two kinds of lock (sleeplock.h). */
static struct sleep_lock_record write_record = SLEEP_LOCK_RECORD("fat32 write");
static struct sleep_lock_record names_record = SLEEP_LOCK_RECORD("fat32 names");

/** Free a node, or a mount's record, a grace period after nothing leads to it:
 * a walk may still read either (`fat_walk_attrs`). */
static void node_free(struct rcu_head *head)
{
    kfree(head);
}

/** Take `n` off the mount's list of nodes, if it is on it. Under `lock`, or
 * with nobody else on the mount. */
static void node_out(struct fat_mount *fm, const struct fat_node *n)
{
    struct fat_node **link = &fm->nodes;

    while (*link && *link != n) {
        link = &(*link)->next;
    }
    if (*link) {
        *link = n->next;
    }
}

/** Free every node of the mount and its record, with nobody on it. */
static void mount_free(struct fat_mount *fm)
{
    while (fm->nodes) {
        struct fat_node *n = fm->nodes;

        fm->nodes = n->next;
        call_rcu(&n->rcu, node_free);
    }
    call_rcu(&fm->rcu, node_free);
}

static int count_free(struct fat_mount *fm);
struct fat_scan;
static int dir_scan(struct fat_mount *fm, struct fat_node *dir, uint32_t first, uint32_t *cursor,
                    struct fat_scan *out);
static int names_match(const char *a, const char *b);

/* ---- little-endian fields ---- */

/** The little-endian 16-bit field at `p`. */
static uint32_t le16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

/** The little-endian 32-bit field at `p`. */
static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ---- bytes off the volume, through the cache ---- */

/**
 * Copy `len` bytes at byte offset `off` of the volume into `dst`, one cache
 * block at a time. 0, or -EIO for a block the cache cannot read or one past
 * the device's short last block.
 *
 * The volume is at most 2 TiB, since its sector count has 32 bits, and the
 * division by the block size is by a constant power of two, so the kernel
 * needs no 64-bit division here.
 */
static int fat_read_bytes(struct fat_mount *fm, uint64_t off, void *dst, uint32_t len)
{
    uint8_t *out = dst;

    while (len > 0) {
        uint64_t blk = off / BCACHE_BLOCK_BYTES;
        uint32_t in = (uint32_t)(off % BCACHE_BLOCK_BYTES);
        uint32_t take = BCACHE_BLOCK_BYTES - in;
        struct bbuf *b;

        if (take > len) {
            take = len;
        }
        b = bcache_get(fm->dev, blk);
        if (!b) {
            return -EIO;
        }
        if (in + take > b->bytes) {
            bcache_release(b);
            return -EIO;
        }
        k_memcpy(out, b->data + in, take);
        bcache_release(b);
        out += take;
        off += take;
        len -= take;
    }
    return 0;
}

/** The byte offset on the volume of data cluster `cluster`. */
static uint64_t cluster_offset(const struct fat_mount *fm, uint32_t cluster)
{
    return ((uint64_t)fm->data_start + (uint64_t)(cluster - 2) * fm->spc) * BLOCK_SECTOR_SIZE;
}

/** The bytes in one cluster. */
static uint32_t cluster_bytes(const struct fat_mount *fm)
{
    return fm->spc * BLOCK_SECTOR_SIZE;
}

/** The next cluster after `cluster`: the FAT entry masked to 28 bits, 0 at
 * the end of the chain, or a negative errno for a value no chain may hold. */
static int fat_next(struct fat_mount *fm, uint32_t cluster, uint32_t *next)
{
    uint8_t raw[4];
    uint64_t off;
    uint32_t v;
    int rc;

    off = ((uint64_t)fm->reserved + (uint64_t)fm->active_fat * fm->fatsz) * BLOCK_SECTOR_SIZE +
          (uint64_t)cluster * 4;
    rc = fat_read_bytes(fm, off, raw, 4);
    if (rc != 0) {
        return rc;
    }
    v = le32(raw) & FAT_MASK;
    if (v >= FAT_EOC_MIN) {
        *next = 0;
        return 0;
    }
    if (v == FAT_BAD || v < 2 || v >= fm->cluster_count + 2) {
        return -EIO; /* free, reserved, bad, or outside the data region */
    }
    *next = v;
    return 0;
}

/** The place of the last walk of the chain of `node` into `*i` and `*c`, when
 * it is not past `index`: 0, or -EAGAIN when the file was cut since it had
 * `cuts`. */
static int hint_get(struct fat_mount *fm, const struct fat_node *node, uint32_t cuts,
                    uint32_t index, uint32_t *i, uint32_t *c)
{
    uint32_t flags = spin_lock_irqsave(&fm->lock);
    int rc = node->cuts == cuts ? 0 : -EAGAIN;

    if (rc == 0 && node->hint_cluster && node->hint_index <= index) {
        *c = node->hint_cluster;
        *i = node->hint_index;
    }
    spin_unlock_irqrestore(&fm->lock, flags);
    return rc;
}

/** Leave the place `i`, the cluster `c`, of a walk of the chain that `node` had
 * at `cuts`, for the next. */
static void hint_set(struct fat_mount *fm, struct fat_node *node, uint32_t cuts, uint32_t i,
                     uint32_t c)
{
    uint32_t flags = spin_lock_irqsave(&fm->lock);

    if (node->cuts == cuts) {
        node->hint_index = i;
        node->hint_cluster = c;
    }
    spin_unlock_irqrestore(&fm->lock, flags);
}

/**
 * Find the cluster `index` clusters into the chain at `first`.
 *
 * The walk is bounded by the cluster count, so a loop ends in -EIO. A
 * chain that ends before the index answers -ENXIO, which a directory reads
 * as its end and a file as damage. `node`, which may be NULL, keeps the
 * place of its last walk: a walk starts there when it is not past
 * `index`, and leaves its own place there. `first` is what the node had at
 * its count of `cuts`; -EAGAIN when the file has been cut since.
 */
static int chain_from(struct fat_mount *fm, struct fat_node *node, uint32_t cuts, uint32_t first,
                      uint32_t index, uint32_t *cluster)
{
    uint32_t c = first;
    uint32_t i = 0;
    uint32_t steps = 0;

    if (index >= fm->cluster_count) {
        return -EIO;
    }
    if (node && hint_get(fm, node, cuts, index, &i, &c) != 0) {
        return -EAGAIN;
    }
    while (i < index) {
        uint32_t n;
        int rc = fat_next(fm, c, &n);
        if (rc != 0) {
            return rc;
        }
        if (n == 0) {
            return -ENXIO;
        }
        if (++steps > fm->cluster_count) {
            return -EIO;
        }
        c = n;
        i++;
    }
    if (node) {
        hint_set(fm, node, cuts, index, c);
    }
    *cluster = c;
    return 0;
}

/** `chain_from` for a caller whose locks keep the chain of `node` from being
 * cut: a directory's, or a file's under the namespace lock. */
static int chain_at(struct fat_mount *fm, struct fat_node *node, uint32_t first, uint32_t index,
                    uint32_t *cluster)
{
    return chain_from(fm, node, node ? node->cuts : 0, first, index, cluster);
}

/* ---- the nodes ---- */

/** A new node from the heap with one reference, for `node_add`, or NULL when
 * the heap has none. */
static struct fat_node *node_new(struct fat_mount *fm)
{
    struct fat_node *n = kzalloc(sizeof(*n));

    if (n) {
        n->fm = fm;
        n->refs = 1;
        sleep_lock_init(&n->write, &write_record, 0);
    }
    return n;
}

/** Put `n`, whose fields are set, on the mount's list. The caller holds `names`
 * from its look for a node of the same entry, so that a file has one. */
static void node_add(struct fat_mount *fm, struct fat_node *n)
{
    uint32_t flags = spin_lock_irqsave(&fm->lock);

    n->next = fm->nodes;
    fm->nodes = n;
    spin_unlock_irqrestore(&fm->lock, flags);
}

/** The node in memory with this identity, or NULL: a directory is known by its
 * first cluster `first`, a file by its entry `index` of the directory at
 * `dir_cluster`, and an unlinked node has no identity. Under `lock`. */
static struct fat_node *find_locked(struct fat_mount *fm, int is_dir, uint32_t dir_cluster,
                                    uint32_t index, uint32_t first)
{
    struct fat_node *n;

    for (n = fm->nodes; n; n = n->next) {
        if (n->is_dir == is_dir && !n->unlinked &&
            (is_dir ? n->first == first : (n->dir_cluster == dir_cluster && n->index == index))) {
            break;
        }
    }
    return n;
}

/** The node `find_locked` finds, held once more, or NULL. */
static struct fat_node *node_find(struct fat_mount *fm, int is_dir, uint32_t dir_cluster,
                                  uint32_t index, uint32_t first)
{
    uint32_t flags = spin_lock_irqsave(&fm->lock);
    struct fat_node *n = find_locked(fm, is_dir, dir_cluster, index, first);

    if (n) {
        ref_get(&n->refs);
    }
    spin_unlock_irqrestore(&fm->lock, flags);
    return n;
}

/** Tell the VFS that the file whose place was the entry `index` of the
 * directory at `dir_cluster` has the place `to_index` of `to_cluster`, and with
 * `swap` the file of that place the first one (`vfs_ino_renumber`). Under
 * `lock`, in the hold that moves the node. */
static void file_renumbered(struct fat_mount *fm, uint32_t dir_cluster, uint32_t index,
                            uint32_t to_cluster, uint32_t to_index, int swap)
{
    vfs_ino_renumber(fm->mnt, fat_inode(0, 0, dir_cluster, index),
                     fat_inode(0, 0, to_cluster, to_index), swap);
}

/** Whether a node is in memory for the entry that has just been freed, of a
 * directory at `first` or of a file at `index` of `dir_cluster`: 1 with the
 * node unlinked, whose last put frees the chain, and with a directory's parent
 * `up` held by it; or 0, for the caller to free the chain. A file takes another
 * `index`, since its inode number would else be that of the next file with the
 * entry, and its watches and errors go with it, so that they are not that
 * file's. Those with no node end here, before the chain can be another's. Under
 * `names`, which keeps a lookup from making the node anew. */
static int node_unlinks(struct fat_mount *fm, int is_dir, uint32_t dir_cluster, uint32_t index,
                        uint32_t first, struct fat_node *up)
{
    uint32_t flags = spin_lock_irqsave(&fm->lock);
    struct fat_node *n = find_locked(fm, is_dir, dir_cluster, index, first);
    uint32_t gone = INDEX_GONE | (fm->gone & ~INDEX_GONE);

    if (n) {
        n->unlinked = 1;
        if (is_dir) {
            ref_get(&up->refs);
            n->up = up;
        } else {
            n->index = gone;
        }
    }
    if (!is_dir) {
        fm->gone++;
        file_renumbered(fm, dir_cluster, index, dir_cluster, gone, 0);
    }
    spin_unlock_irqrestore(&fm->lock, flags);
    if (!n) {
        vfs_ino_forget(fm->mnt, fat_inode(is_dir, first, dir_cluster, is_dir ? index : gone));
    }
    return n != 0;
}

/** The `hold` operation: one more reference to the node. */
static void fat_hold(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    ref_get(&((struct fat_node *)node)->refs);
}

/** The `hold_unless_gone` of `vfs_ops`. */
static int fat_hold_unless_gone(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return ref_get_live(&((struct fat_node *)node)->refs);
}

/** The `put_unless_last` of `vfs_ops`. */
static int fat_put_unless_last(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return ref_put_unless_last(&((struct fat_node *)node)->refs);
}

/** Drop a reference to `n` and take the node off the list with the last, in one
 * step under `lock`, so that a node there is always held: whether it was the
 * last. One whose chain is to be freed counts in `freeing` until it is
 * (`chain_freed`), so that `removed_held` misses none. */
static int node_leaves(struct fat_mount *fm, struct fat_node *n)
{
    uint32_t flags = spin_lock_irqsave(&fm->lock);
    int last = ref_put(&n->refs);

    if (last) {
        node_out(fm, n);
        fm->freeing += n->unlinked && n->first != 0;
    }
    spin_unlock_irqrestore(&fm->lock, flags);
    return last;
}

/** The chain of a node that `node_leaves` counted is free. */
static void chain_freed(struct fat_mount *fm)
{
    uint32_t flags = spin_lock_irqsave(&fm->lock);

    fm->freeing--;
    spin_unlock_irqrestore(&fm->lock, flags);
}

/** Whether a removed file or directory is still held, whose last put frees its
 * clusters, or is at that. */
static int removed_held(struct fat_mount *fm)
{
    uint32_t flags = spin_lock_irqsave(&fm->lock);
    const struct fat_node *n = fm->nodes;
    int held;

    while (n && !n->unlinked) {
        n = n->next;
    }
    held = n != 0 || fm->freeing != 0;
    spin_unlock_irqrestore(&fm->lock, flags);
    return held;
}

static int free_chain(struct fat_mount *fm, uint32_t first);

/**
 * The `put` operation: drop a reference, and at the last one free the
 * node, with its chain when it is unlinked, and give back the hold a removed
 * directory has on its parent, which may be the last of that one too. The
 * watches and errors of an unlinked node end then, before the chain, whose
 * first cluster is a directory's number, can be another's.
 *
 * The entry of an unlinked file went at the unlink, so a crash before the
 * chain is freed here leaks its clusters. Takes the mount's namespace lock
 * to free the chain.
 */
static void fat_put(struct vfs_mount *mnt, void *node)
{
    struct fat_node *n = node;

    while (n && !ref_put_unless_last(&n->refs)) {
        struct fat_mount *fm = n->fm;
        struct fat_node *up;

        if (!node_leaves(fm, n)) {
            return;
        }
        up = n->up; /* a removal could set it until the node left */
        if (n->unlinked) {
            vfs_ino_forget(mnt, fat_inode(n->is_dir, n->first, n->dir_cluster, n->index));
        }
        if (n->unlinked && n->first != 0) {
            vfs_ns_lock(mnt);
            free_chain(fm, n->first);
            chain_freed(fm);
            vfs_ns_unlock(mnt);
        }
        call_rcu(&n->rcu, node_free);
        n = up;
    }
}

/* ---- directory entries ---- */

/* One 32-byte directory entry as the volume has it. */
struct fat_dirent {
    uint8_t raw[32];
};

/**
 * Copy entry `index` of the directory whose chain starts at `first` (the
 * root's chain for `first` zero) into `ent`, walking with the hint of
 * `dir`, which may be NULL. 1 with the entry copied, 0 past the end of the
 * chain, or a negative errno.
 */
static int dir_entry(struct fat_mount *fm, struct fat_node *dir, uint32_t first, uint32_t index,
                     struct fat_dirent *ent)
{
    uint32_t per_cluster = cluster_bytes(fm) / 32;
    uint32_t cluster;
    int rc;

    if (first == 0) {
        first = fm->root_cluster;
    }
    rc = chain_at(fm, dir, first, index / per_cluster, &cluster);
    if (rc == -ENXIO) {
        return 0;
    }
    if (rc != 0) {
        return rc;
    }
    return fat_read_bytes(fm, cluster_offset(fm, cluster) + (uint64_t)(index % per_cluster) * 32,
                          ent->raw, 32) == 0
               ? 1
               : -EIO;
}

/** The checksum of the short name `name11` that its long entries record. */
static uint8_t short_checksum(const uint8_t *name11)
{
    uint8_t sum = 0;
    int i;

    for (i = 0; i < 11; i++) {
        sum = (uint8_t)(((sum & 1) ? 0x80 : 0) + (sum >> 1) + name11[i]);
    }
    return sum;
}

/** Copy the 13 UTF-16 units of the long entry `raw` into `units`, in
 * order. */
static void lfn_units(const uint8_t *raw, uint16_t *units)
{
    static const int at[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    int i;

    for (i = 0; i < 13; i++) {
        units[i] = (uint16_t)le16(raw + at[i]);
    }
}

/** Write the short name of the entry `raw` to `out`, of
 * `FAT32_SHORT_UTF8` bytes, as it is shown: decoded from code page 437 and
 * lower-cased where the case bits of byte 12 say so. */
static void short_to_name(const uint8_t *raw, char *out)
{
    fat32_short_utf8(raw, raw[12], out);
}

/* The record a directory scan yields: one real entry with its name. */
struct fat_scan {
    struct fat_dirent ent; /* the short entry */
    uint32_t index;        /* its index in the directory */
    uint32_t start;        /* the index of the name's first entry: a long one, or `index` */
    char name[VFS_NAME_MAX + 1];
    char alias[FAT32_SHORT_UTF8]; /* the short name as shown, always */
};

/**
 * Find the next entry of a directory with a name, at or after entry
 * `*cursor`, skipping free entries and the volume label.
 *
 * The long name is used when its entries check: the first has the
 * last-entry flag 0x40, the ordinals count down to 1, and each has type 0,
 * a zero first-cluster field and the checksum of the short entry that
 * follows. Otherwise, and for a long name past the kernel's component
 * limit, the entry is listed and opened by its short name. The cursor moves
 * past the entry returned. 1 with `out` filled, 0 at the end, or a
 * negative errno.
 */
static int dir_scan(struct fat_mount *fm, struct fat_node *dir, uint32_t first, uint32_t *cursor,
                    struct fat_scan *out)
{
    uint16_t units[LFN_MAX_ENTRIES * 13];
    int lfn_count = 0;
    int lfn_expect = 0; /* the ordinal the next long entry must have */
    uint8_t lfn_sum = 0;
    int lfn_ok = 0;
    uint32_t lfn_start = 0;

    for (;;) {
        struct fat_dirent e;
        uint32_t idx = *cursor;
        int got = dir_entry(fm, dir, first, idx, &e);
        uint8_t attr;

        if (got <= 0) {
            return got;
        }
        (*cursor)++;
        if (e.raw[0] == 0) {
            return 0; /* a first byte of 0 ends the directory */
        }
        if (e.raw[0] == 0xE5) {
            lfn_ok = 0;
            continue; /* 0xE5 marks a free entry */
        }
        attr = e.raw[11];
        if (attr == ATTR_LFN) {
            uint8_t ord = e.raw[0];
            int seq = ord & 0x1F;

            if (ord & 0x40) {
                lfn_count = 0;
                lfn_expect = seq;
                lfn_sum = e.raw[13];
                lfn_start = idx;
                lfn_ok = (seq >= 1 && seq <= LFN_MAX_ENTRIES && (ord & 0xA0) == 0);
            } else if (!lfn_ok || seq != lfn_expect || (ord & 0xE0) != 0) {
                lfn_ok = 0;
            }
            if (lfn_ok && (e.raw[12] != 0 || le16(e.raw + 26) != 0 || e.raw[13] != lfn_sum)) {
                lfn_ok = 0;
            }
            if (lfn_ok) {
                lfn_units(e.raw, units + (uint32_t)(seq - 1) * 13);
                lfn_count++;
                lfn_expect = seq - 1;
            }
            continue;
        }
        if (attr & ATTR_VOLUME) {
            lfn_ok = 0;
            continue;
        }
        out->ent = e;
        out->index = idx;
        out->start = idx;
        short_to_name(e.raw, out->alias);
        if (lfn_ok && lfn_expect == 0 && lfn_count > 0 && short_checksum(e.raw) == lfn_sum) {
            int rc;

            out->start = lfn_start;
            rc = fat_units_utf8(units, (uint32_t)lfn_count * 13, out->name, sizeof(out->name));
            if (rc != 0) {
                short_to_name(e.raw, out->name);
            }
        } else {
            short_to_name(e.raw, out->name);
        }
        return 1;
    }
}

/** Whether two names are the same with ASCII case folded, as FAT compares
 * them; other bytes compare exactly. */
static int names_match(const char *a, const char *b)
{
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;

        if (ca >= 'A' && ca <= 'Z') {
            ca = (unsigned char)(ca + 32);
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (unsigned char)(cb + 32);
        }
        if (ca != cb) {
            return 0;
        }
    }
    return *a == *b;
}

/** The first cluster of the entry `raw`, from its two 16-bit halves. */
static uint32_t entry_first(const uint8_t *raw)
{
    return (le16(raw + 20) << 16) | le16(raw + 26);
}

/** The node for the scanned entry in the directory at `dir_cluster` (0 for
 * the root), which is no `.` or `..`: the one in memory, held once more, or a
 * new one; NULL when the heap has none. Under `names`. */
static struct fat_node *node_for(struct fat_mount *fm, uint32_t dir_cluster,
                                 const struct fat_scan *sc)
{
    int is_dir = (sc->ent.raw[11] & ATTR_DIRECTORY) ? 1 : 0;
    uint32_t first = entry_first(sc->ent.raw);
    struct fat_node *n = node_find(fm, is_dir, dir_cluster, sc->index, first);

    if (n) {
        return n;
    }
    n = node_new(fm);
    if (!n) {
        return 0;
    }
    n->is_dir = is_dir;
    n->dir_cluster = dir_cluster;
    n->index = sc->index;
    n->first = first;
    n->size = is_dir ? 0 : le32(sc->ent.raw + 28);
    n->attr = sc->ent.raw[11];
    k_memcpy(n->name11, sc->ent.raw, 11);
    n->lower = sc->ent.raw[12];
    n->ctenth = sc->ent.raw[13];
    n->ctime = (uint16_t)le16(sc->ent.raw + 14);
    n->cdate = (uint16_t)le16(sc->ent.raw + 16);
    n->adate = (uint16_t)le16(sc->ent.raw + 18);
    n->time = (uint16_t)le16(sc->ent.raw + 22);
    n->date = (uint16_t)le16(sc->ent.raw + 24);
    node_add(fm, n);
    return n;
}

/* ---- writing ----
 *
 * Metadata goes through `bcache_write_beside` and reaches the disk before the
 * call returns, in call order; data is dirtied for its file (`refused_dirty`)
 * and written back. The order of writes for each operation is the one
 * fat32.Readme.md gives: a crash between two of them may leak clusters and
 * never cross-links them, and an entry never names a cluster that is free.
 */

/** Whether the eleven bytes of two short names are the same. */
static int raw_eq(const uint8_t *a, const uint8_t *b)
{
    int i;

    for (i = 0; i < 11; i++) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

/** Store `v` at `p` as a little-endian 16-bit field. */
static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/** Store `v` at `p` as a little-endian 32-bit field. */
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/** The disk refused data of the file whose first cluster is `first`, which is
 * told so by its next `fsync`: the `tell` of `refused_settle` on the mount
 * `arg`. A file with no node has only the file system's error. Under the
 * namespace lock, so that the file keeps its number. */
static void file_lost(void *arg, uint32_t first)
{
    struct fat_mount *fm = arg;
    uint32_t flags = spin_lock_irqsave(&fm->lock);
    const struct fat_node *n = fm->nodes;
    uint64_t ino = 0;

    while (n && (n->is_dir || n->first != first)) {
        n = n->next;
    }
    if (n) {
        ino = fat_inode(0, 0, n->dir_cluster, n->index);
    }
    spin_unlock_irqrestore(&fm->lock, flags);
    if (n) {
        vfs_ino_err_set(fm->mnt, ino, -EIO);
    } else {
        vfs_sb_err_set(fm->mnt, -EIO);
    }
}

/**
 * Write back everything dirty on the volume's device and then have the
 * device put it on the medium: the point in the order of writes where what
 * came before must be on the disk before what comes after.
 *
 * A disk whose driver flushes its cache after each write, as the ATA, AHCI
 * and NVMe drivers do for a write sent without `BLOCK_REQ_NOFLUSH`, has
 * nothing more to flush; a USB stick is sent a flush. A file's data that the
 * disk refuses is that file's error and no failure here.
 */
static int sync_disk(struct fat_mount *fm)
{
    int rc = bcache_sync(fm->dev);

    refused_settle(fm->dev, 0, file_lost, fm);
    return rc != 0 ? rc : bcache_flush(fm->dev);
}

/** The owner of a dirty data block of the file whose first cluster is `first`:
 * `first`, or `FAT_OWNER_SHARED` when a block can hold two clusters. */
static uint32_t file_owner(const struct fat_mount *fm, uint32_t first)
{
    if (fm->spc < BCACHE_BLOCK_SECTORS || fm->data_start % BCACHE_BLOCK_SECTORS != 0) {
        return FAT_OWNER_SHARED;
    }
    return first;
}

/** Give the device the dirty blocks of the file `n`, whose first cluster is or
 * will be `first`, and then the shared blocks, without a flush. Other files'
 * dirty blocks stay dirty; `first` 0 is a file with none. 0; or -EIO when the
 * disk refused data of the file, which its next `fsync` on each description
 * also reports, or the negative errno of a failure of the volume. */
static int write_file(struct fat_mount *fm, const struct fat_node *n, uint32_t first)
{
    int rc = first != 0 ? bcache_sync_owned(fm->dev, file_owner(fm, first)) : 0;

    if (rc == 0) {
        rc = bcache_sync_owned(fm->dev, FAT_OWNER_SHARED);
    }
    if (refused_settle(fm->dev, first, file_lost, fm)) {
        vfs_ino_err_set(fm->mnt, fat_inode(0, 0, n->dir_cluster, n->index), -EIO);
        rc = rc != 0 ? rc : -EIO;
    }
    return rc;
}

/** The barrier of one file: `write_file`, and then the device puts what it was
 * given on the medium. 0 or a negative errno. */
static int sync_file(struct fat_mount *fm, const struct fat_node *n, uint32_t first)
{
    int rc = write_file(fm, n, first);

    return rc != 0 ? rc : bcache_flush(fm->dev);
}

/**
 * Store `len` bytes of `src`, or zeros when `src` is NULL, at byte offset
 * `off` of the volume, one cache block at a time: written through for an
 * `owner` of `FAT_THROUGH`, else dirtied for that owner. They are data in one
 * cluster of the file whose first cluster is `file`, or the volume's own for
 * 0. 0 or a negative errno.
 *
 * A whole block is taken blank rather than read, since all of its bytes
 * are replaced.
 */
static int store_bytes(struct fat_mount *fm, uint64_t off, const void *src, uint32_t len,
                       uint32_t owner, uint32_t file)
{
    uint32_t cbytes = cluster_bytes(fm);
    uint64_t from = off - ((uint32_t)(off - cluster_offset(fm, 2)) & (cbytes - 1));
    const uint8_t *in = src;

    while (len > 0) {
        uint64_t blk = off / BCACHE_BLOCK_BYTES;
        uint32_t at = (uint32_t)(off % BCACHE_BLOCK_BYTES);
        uint32_t take = BCACHE_BLOCK_BYTES - at;
        struct bbuf *b;
        int rc = 0;

        if (take > len) {
            take = len;
        }
        b = take == BCACHE_BLOCK_BYTES ? bcache_get_blank(fm->dev, blk) : bcache_get(fm->dev, blk);
        if (!b) {
            return -EIO;
        }
        if (at + take > b->bytes) {
            bcache_release(b);
            return -EIO;
        }
        if (in) {
            k_memcpy(b->data + at, in, take);
            in += take;
        } else {
            k_memset(b->data + at, 0, take);
        }
        if (file) {
            refused_dirty(b, from, cbytes, file, owner);
        } else {
            refused_none(b, at, take);
            if (owner == FAT_THROUGH) {
                rc = bcache_write_beside(b);
            } else {
                bcache_dirty_owned(b, owner);
            }
        }
        bcache_release(b);
        if (rc != 0) {
            return rc;
        }
        off += take;
        len -= take;
    }
    return 0;
}

/** `store_bytes` for the volume's own bytes: a FAT, a directory, the boot
 * sector or FSInfo. */
static int fat_put_bytes(struct fat_mount *fm, uint64_t off, const void *src, uint32_t len,
                         uint32_t owner)
{
    return store_bytes(fm, off, src, len, owner, 0);
}

/** `store_bytes` for data of the file whose first cluster is or will be `file`:
 * `len` bytes at offset `in` of its cluster `cluster`, dirtied for
 * writeback. */
static int fat_put_data(struct fat_mount *fm, uint32_t cluster, uint32_t in, const void *src,
                        uint32_t len, uint32_t file)
{
    return store_bytes(fm, cluster_offset(fm, cluster) + in, src, len, file_owner(fm, file), file);
}

/** The byte offset on the volume of the entry for `cluster` in FAT `copy`. */
static uint64_t fat_offset(const struct fat_mount *fm, uint32_t copy, uint32_t cluster)
{
    return ((uint64_t)fm->reserved + (uint64_t)copy * fm->fatsz) * BLOCK_SECTOR_SIZE +
           (uint64_t)cluster * 4;
}

/** Fill `copies` with the FATs an entry is written to, the active FAT
 * first and then the mirror when mirroring is on; the count. */
static int fat_copies(const struct fat_mount *fm, uint32_t *copies)
{
    int n = 0;

    copies[n++] = fm->active_fat;
    if (fm->mirrored && fm->nfats == 2) {
        copies[n++] = fm->active_fat == 0 ? 1 : 0;
    }
    return n;
}

/*
 * A batch of FAT entries written through one block at a time.
 *
 * A run of clusters allocated or freed together changes one FAT entry for
 * each cluster, and written through one at a time a 64 KiB append on 4 KiB
 * clusters is sixty-four synchronous writes before its data. The batch
 * sets the entries dirty in the cache and writes a block through when the
 * next entry is in another block of the same copy, and at the end; each
 * copy has its own block, since the mirror's blocks do not line up with the
 * active FAT's. A run is still whole on the disk, chained and ended, before
 * anything names it, since its batch is flushed before the caller goes on.
 */
struct fat_batch {
    int64_t blk[2]; /* the block of the last entry set in each copy, or -1 */
};

/** Start `batch` with no block in either copy. */
static void fat_batch_begin(struct fat_batch *batch)
{
    batch->blk[0] = -1;
    batch->blk[1] = -1;
}

/** Write block `blk` of the volume through from the cache. */
static int fat_flush_block(struct fat_mount *fm, uint64_t blk)
{
    struct bbuf *b = bcache_get(fm->dev, blk);
    int rc;

    if (!b) {
        return -EIO;
    }
    rc = bcache_write_beside(b);
    bcache_release(b);
    return rc;
}

/** Write through the blocks `batch` holds and empty it; 0 or the first
 * error. */
static int fat_batch_flush(struct fat_mount *fm, struct fat_batch *batch)
{
    int i;

    for (i = 0; i < 2; i++) {
        if (batch->blk[i] >= 0) {
            int rc = fat_flush_block(fm, (uint64_t)batch->blk[i]);

            batch->blk[i] = -1;
            if (rc != 0) {
                return rc;
            }
        }
    }
    return 0;
}

/** Set the FAT entry of `cluster` to `value` in every copy, keeping its
 * reserved high four bits: dirty in `batch`, or written through at once
 * when `batch` is NULL. */
static int fat_batch_set(struct fat_mount *fm, struct fat_batch *batch, uint32_t cluster,
                         uint32_t value)
{
    uint32_t copies[2];
    int ncopies = fat_copies(fm, copies);
    int i;

    for (i = 0; i < ncopies; i++) {
        uint64_t off = fat_offset(fm, copies[i], cluster);
        uint8_t raw[4];
        int rc;

        if (batch) {
            int64_t blk = (int64_t)(off / BCACHE_BLOCK_BYTES);

            if (batch->blk[i] >= 0 && batch->blk[i] != blk) {
                rc = fat_flush_block(fm, (uint64_t)batch->blk[i]);
                batch->blk[i] = -1;
                if (rc != 0) {
                    return rc;
                }
            }
            batch->blk[i] = blk;
        }
        rc = fat_read_bytes(fm, off, raw, 4);
        if (rc != 0) {
            return rc;
        }
        put32(raw, (le32(raw) & ~FAT_MASK) | (value & FAT_MASK));
        rc = fat_put_bytes(fm, off, raw, 4, batch ? FAT_OWNER_SHARED : FAT_THROUGH);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

/** Set the FAT entry of `cluster` to `value`, written through to the active
 * FAT first and then to the mirror when mirroring is on. */
static int fat_set(struct fat_mount *fm, uint32_t cluster, uint32_t value)
{
    return fat_batch_set(fm, 0, cluster, value);
}

/** Write the dirty flag in both of its places, set when `dirty` is nonzero
 * and cleared otherwise: bit 27 of FAT entry 1, in each FAT `fat_copies`
 * names, is clear on a dirty volume, and bit 0 of byte 65 of the boot
 * sector is set. */
static int fat_flag(struct fat_mount *fm, int dirty)
{
    uint8_t raw[4];
    uint8_t byte;
    int rc;

    rc = fat_read_bytes(fm, fat_offset(fm, fm->active_fat, 1), raw, 4);
    if (rc != 0) {
        return rc;
    }
    put32(raw, dirty ? (le32(raw) & ~0x08000000u) : (le32(raw) | 0x08000000u));
    rc = fat_put_bytes(fm, fat_offset(fm, fm->active_fat, 1), raw, 4, FAT_THROUGH);
    if (rc == 0 && fm->mirrored && fm->nfats == 2) {
        rc = fat_put_bytes(fm, fat_offset(fm, fm->active_fat == 0 ? 1 : 0, 1), raw, 4, FAT_THROUGH);
    }
    if (rc != 0) {
        return rc;
    }
    rc = fat_read_bytes(fm, 65, &byte, 1);
    if (rc != 0) {
        return rc;
    }
    byte = dirty ? (uint8_t)(byte | 1) : (uint8_t)(byte & ~1);
    return fat_put_bytes(fm, 65, &byte, 1, FAT_THROUGH);
}

/** Whether the volume is marked dirty in either of the places of `fat_flag`: 1,
 * 0, or -errno. */
static int volume_dirty(struct fat_mount *fm)
{
    uint8_t raw[4], byte = 0;
    int rc = fat_read_bytes(fm, fat_offset(fm, fm->active_fat, 1), raw, 4);

    if (rc == 0) {
        rc = fat_read_bytes(fm, 65, &byte, 1);
    }
    return rc != 0 ? rc : !(le32(raw) & 0x08000000u) || (byte & 1);
}

/** Set the dirty flag before the first metadata change of the mount; once
 * it is set, nothing. */
static int mark_dirty(struct fat_mount *fm)
{
    int rc;

    if (fm->dirty_set) {
        return 0;
    }
    rc = fat_flag(fm, 1);
    if (rc == 0) {
        fm->dirty_set = 1;
    }
    return rc;
}

/** Write the free count and the allocation hint to FSInfo, when the volume
 * has one and the count is known. The two are advisory: no reader trusts
 * them, and every writer keeps them current. */
static int write_fsinfo(struct fat_mount *fm)
{
    uint8_t raw[8];

    if (fm->fsinfo_sector == 0 || !fm->free_known) {
        return 0;
    }
    put32(raw, fm->free_clusters);
    put32(raw + 4, fm->alloc_hint);
    return fat_put_bytes(fm, (uint64_t)fm->fsinfo_sector * BLOCK_SECTOR_SIZE + 488, raw, 8,
                         FAT_THROUGH);
}

/** Take one free cluster, first-fit from the hint and wrapping once, and
 * mark it the end of a chain, in `batch`. -ENOSPC is decided before
 * anything is written. */
static int alloc_cluster(struct fat_mount *fm, struct fat_batch *batch, uint32_t *out)
{
    uint32_t start, c;
    uint32_t tried = 0;
    int rc;

    if (!fm->free_known) {
        rc = count_free(fm);
        if (rc != 0) {
            return rc;
        }
    }
    if (fm->free_clusters == 0) {
        return -ENOSPC;
    }
    start = fat_hint_start(fm->alloc_hint, fm->cluster_count);
    c = start;
    while (tried < fm->cluster_count) {
        uint32_t v;

        rc = fat_next(fm, c, &v);
        if (rc == -EIO) {
            uint8_t raw[4];

            rc = fat_read_bytes(fm, fat_offset(fm, fm->active_fat, c), raw, 4);
            v = rc == 0 ? (le32(raw) & FAT_MASK) : 1;
            if (rc != 0) {
                return rc;
            }
            if (v == 0) {
                rc = fat_batch_set(fm, batch, c, FAT_EOC_MIN);
                if (rc != 0) {
                    return rc;
                }
                fm->free_clusters--;
                fm->alloc_hint = fat_hint_next(c, fm->cluster_count);
                *out = c;
                return 0;
            }
        } else if (rc != 0) {
            return rc;
        }
        tried++;
        c = fat_hint_next(c, fm->cluster_count);
    }
    return -ENOSPC;
}

/**
 * Take a run of `n` clusters chained together and ended, joined to nothing,
 * with `*first` and `*last` its ends.
 *
 * `zero` 1 fills the clusters with zeros for writeback, which a file's
 * barrier makes stable before the run is joined, tagged for the file
 * whose first cluster is `file`, or for the run's first when `file` is 0;
 * `zero` 2 writes the zeros through, for a directory cluster, which is
 * joined without a sync of its own. -ENOSPC is decided before any FAT
 * sector is written, the run is on the disk whole when the call returns 0,
 * and a failure frees what was taken.
 */
static int alloc_run(struct fat_mount *fm, uint32_t n, int zero, uint32_t file, uint32_t *first,
                     uint32_t *last)
{
    uint32_t cbytes = cluster_bytes(fm);
    struct fat_batch batch;
    uint32_t prev = 0;
    uint32_t i;
    int rc = 0;

    *first = 0;
    *last = 0;
    if (!fm->free_known) {
        rc = count_free(fm);
        if (rc != 0) {
            return rc;
        }
    }
    if (fm->free_clusters < n) {
        return -ENOSPC;
    }
    fat_batch_begin(&batch);
    for (i = 0; i < n && rc == 0; i++) {
        uint32_t c;

        rc = alloc_cluster(fm, &batch, &c);
        if (rc != 0) {
            break;
        }
        if (zero) {
            uint32_t of = file != 0 ? file : (prev != 0 ? *first : c);

            rc = zero == 2 ? fat_put_bytes(fm, cluster_offset(fm, c), 0, cbytes, FAT_THROUGH)
                           : fat_put_data(fm, c, 0, 0, cbytes, of);
        }
        if (rc == 0 && prev != 0) {
            rc = fat_batch_set(fm, &batch, prev, c);
        }
        if (rc != 0) {
            fat_batch_set(fm, &batch, c, 0);
            fm->free_clusters++;
            break;
        }
        if (prev == 0) {
            *first = c;
        }
        prev = c;
    }
    if (rc == 0) {
        rc = fat_batch_flush(fm, &batch);
    } else {
        fat_batch_flush(fm, &batch);
    }
    if (rc != 0 && *first != 0) {
        free_chain(fm, *first);
        *first = 0;
    }
    *last = prev;
    return rc;
}

/**
 * Free the chain at `first` to its end; a chain that leaves the volume or
 * loops is freed as far as it was sound.
 *
 * What unpublished the chain, a shorter size, a removed entry or an ended
 * tail, has gone through the cache to the device; the flush puts it on the
 * medium before a cluster is freed, so that after a crash no name or link
 * reaches a free cluster.
 */
static int free_chain(struct fat_mount *fm, uint32_t first)
{
    struct fat_batch batch;
    uint32_t c = first;
    uint32_t steps = 0;
    int rc;

    rc = bcache_flush(fm->dev);
    if (rc != 0) {
        return rc;
    }
    fat_batch_begin(&batch);
    while (c >= 2 && c < fm->cluster_count + 2 && steps < fm->cluster_count) {
        uint32_t next;

        if (fat_next(fm, c, &next) != 0) {
            next = 0;
        }
        rc = fat_batch_set(fm, &batch, c, 0);
        if (rc != 0) {
            fat_batch_flush(fm, &batch);
            return rc;
        }
        if (fm->free_known) {
            fm->free_clusters++;
        }
        if (c < fm->alloc_hint) {
            fm->alloc_hint = c;
        }
        c = next;
        steps++;
    }
    return fat_batch_flush(fm, &batch);
}

/**
 * Undo an attempted join of the run from `run_first` to the cluster `tail`:
 * end the tail again in every FAT copy, written through, and free the run
 * only once every end is written. A join whose write failed may be in the
 * active FAT on the disk with the mirror unwritten, or in the cache, dirty,
 * and reach the medium at a later flush; so a tail that cannot be ended in
 * every copy keeps the run allocated, lost clusters a check frees, rather
 * than leave a chain that runs into free clusters.
 */
static void unjoin_run(struct fat_mount *fm, uint32_t tail, uint32_t run_first)
{
    if (fat_set(fm, tail, FAT_EOC_MIN) == 0) {
        free_chain(fm, run_first);
    }
}

/** Set the modification date and time of `n` to now; the hundredths that
 * `fat_now` also gives belong to the creation time and are dropped. */
static void stamp_mtime(struct fat_node *n)
{
    uint16_t date, time;
    uint8_t tenth;
    uint32_t flags;

    fat_now(&date, &time, &tenth);
    flags = spin_lock_irqsave(&n->fm->lock);
    n->date = date;
    n->time = time;
    spin_unlock_irqrestore(&n->fm->lock, flags);
}

/** Build the 32 bytes of the entry of `n` in `raw` from its fields. */
static void entry_of(const struct fat_node *n, uint8_t *raw)
{
    k_memset(raw, 0, 32);
    k_memcpy(raw, n->name11, 11);
    raw[11] = n->attr;
    raw[12] = n->lower;
    raw[13] = n->ctenth;
    put16(raw + 14, n->ctime);
    put16(raw + 16, n->cdate);
    put16(raw + 18, n->adate);
    put16(raw + 20, n->first >> 16);
    put16(raw + 22, n->time);
    put16(raw + 24, n->date);
    put16(raw + 26, n->first & 0xFFFFu);
    put32(raw + 28, n->size);
}

/** Find the byte offset on the volume of entry `index` of the directory at
 * `first` (the root's chain for zero): 0, or a negative errno, -EIO for an
 * index past the chain. */
static int entry_offset(struct fat_mount *fm, uint32_t first, uint32_t index, uint64_t *off)
{
    uint32_t per_cluster = cluster_bytes(fm) / 32;
    uint32_t cluster;
    int rc;

    if (first == 0) {
        first = fm->root_cluster;
    }
    rc = chain_at(fm, 0, first, index / per_cluster, &cluster);
    if (rc != 0) {
        return rc == -ENXIO ? -EIO : rc;
    }
    *off = cluster_offset(fm, cluster) + (uint64_t)(index % per_cluster) * 32;
    return 0;
}

/** Write the 32 bytes of `raw` through as entry `index` of the directory
 * at `dir_first`. */
static int write_entry_raw(struct fat_mount *fm, uint32_t dir_first, uint32_t index,
                           const uint8_t *raw)
{
    uint64_t off;
    int rc = entry_offset(fm, dir_first, index, &off);

    if (rc != 0) {
        return rc;
    }
    return fat_put_bytes(fm, off, raw, 32, FAT_THROUGH);
}

/** Rewrite the entry of `n` from its fields: the one write that publishes a
 * size, a first cluster or a time. An unlinked node has no entry, and its
 * fields stay in memory for the descriptions that still use it. Takes `names`,
 * so that a lookup never makes a node from the entry as it was once this one
 * has gone. */
static int write_node_entry(struct fat_mount *fm, struct fat_node *n)
{
    uint8_t raw[32];
    int rc = 0;

    sleep_lock_take(&fm->names);
    if (!n->unlinked) {
        entry_of(n, raw);
        rc = write_entry_raw(fm, n->dir_cluster, n->index, raw);
    }
    sleep_lock_give(&fm->names);
    return rc;
}

/**
 * Find `count` free entries in a row in the directory at `first`, and set
 * `*index` to the first.
 *
 * When there are none, the directory grows by zeroed clusters, each chained
 * after the old tail. The zeroed cluster is on the medium before the chain
 * names it, since a drive that keeps writes pending could otherwise put the
 * link first, and a crash between would leave what the cluster held before
 * as the directory's entries.
 */
static int free_slots(struct fat_mount *fm, struct fat_node *dir, uint32_t first, uint32_t count,
                      uint32_t *index)
{
    uint32_t per_cluster = cluster_bytes(fm) / 32;
    uint32_t i = 0, run = 0, run_start = 0, total;
    uint32_t chain_first = first == 0 ? fm->root_cluster : first;

    for (;;) {
        struct fat_dirent e;
        int got = dir_entry(fm, dir, first, i, &e);

        if (got < 0) {
            return got;
        }
        if (got == 0) {
            break;
        }
        if (e.raw[0] == 0 || e.raw[0] == 0xE5) {
            if (run == 0) {
                run_start = i;
            }
            run++;
            if (run == count) {
                *index = run_start;
                return 0;
            }
        } else {
            run = 0;
        }
        i++;
    }
    total = i;
    if (run == 0) {
        run_start = i;
    }
    while (total - run_start < count) {
        uint32_t tail, newc, unused;
        int rc;

        rc = chain_at(fm, 0, chain_first, (total - 1) / per_cluster, &tail);
        if (rc != 0) {
            return rc == -ENXIO ? -EIO : rc;
        }
        rc = alloc_run(fm, 1, 2, 0, &newc, &unused);
        if (rc != 0) {
            return rc;
        }
        rc = sync_disk(fm);
        if (rc != 0) {
            free_chain(fm, newc);
            return rc;
        }
        rc = fat_set(fm, tail, newc);
        if (rc != 0) {
            unjoin_run(fm, tail, newc);
            return rc;
        }
        total += per_cluster;
    }
    *index = run_start;
    return 0;
}

/** Set `*taken` to whether an entry of the directory at `first` has the
 * short name `name11`; 0 or a negative errno. */
static int alias_taken(struct fat_mount *fm, struct fat_node *dir, uint32_t first,
                       const uint8_t *name11, int *taken)
{
    uint32_t i;

    *taken = 0;
    for (i = 0;; i++) {
        struct fat_dirent e;
        int got = dir_entry(fm, dir, first, i, &e);

        if (got < 0) {
            return got;
        }
        if (got == 0 || e.raw[0] == 0) {
            return 0;
        }
        if (e.raw[0] == 0xE5 || e.raw[11] == ATTR_LFN || (e.raw[11] & ATTR_VOLUME)) {
            continue;
        }
        if (raw_eq(e.raw, name11)) {
            *taken = 1;
            return 0;
        }
    }
}

/**
 * Check `name` for the directory `dir` at `first` and fill `nn`: a short
 * entry alone when it fits, else its long entries and the lowest-numbered
 * alias that no entry of the directory has.
 *
 * @return 0, the error of `fat_name_units`, -ENOSPC when aliases 1 to
 *         999999 are all taken, or a read error.
 */
static int prepare_name(struct fat_mount *fm, struct fat_node *dir, uint32_t first,
                        const char *name, struct new_name *nn)
{
    uint32_t n;
    int rc = fat_name_units(name, nn->units, &nn->count);

    if (rc != 0) {
        return rc;
    }
    if (fat32_name_short(name, nn->name11, &nn->lower)) {
        nn->count = 0;
        nn->entries = 0;
        return 0;
    }
    nn->lower = 0;
    nn->entries = fat32_long_entries(nn->count);
    fat32_alias(nn->units, nn->count, nn->name11);
    for (n = 1; n <= 999999; n++) {
        int taken;

        fat32_alias_number(nn->name11, n);
        rc = alias_taken(fm, dir, first, nn->name11, &taken);
        if (rc != 0) {
            return rc;
        }
        if (!taken) {
            return 0;
        }
    }
    return -ENOSPC;
}

/** Write the long entries of the name `nn` from entry `index` on, highest
 * ordinal first. No reader trusts them before the short entry is behind
 * them. */
static int write_long_entries(struct fat_mount *fm, uint32_t dir_first, uint32_t index,
                              const struct new_name *nn)
{
    uint32_t ord;
    uint8_t sum = fat32_short_sum(nn->name11);
    int rc;

    for (ord = nn->entries; ord >= 1; ord--) {
        uint8_t lraw[32];

        fat32_long_entry(lraw, ord, nn->entries, sum, nn->units, nn->count);
        rc = write_entry_raw(fm, dir_first, index + (nn->entries - ord), lraw);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

/** Free entry `index` of the directory at `dir_first`: 0xE5 in its first
 * byte, the rest kept. */
static int free_entry(struct fat_mount *fm, uint32_t dir_first, uint32_t index)
{
    uint64_t off;
    uint8_t e5 = 0xE5;
    int rc = entry_offset(fm, dir_first, index, &off);

    if (rc != 0) {
        return rc;
    }
    return fat_put_bytes(fm, off, &e5, 1, FAT_THROUGH);
}

/** Free the long entries of a name, from entry `start` to the one before its
 * short entry at `index`, which is free already, so that no reader trusts them:
 * from the one nearest it back to the first. 0, or -errno. */
static int free_long_entries(struct fat_mount *fm, uint32_t dir_first, uint32_t start,
                             uint32_t index)
{
    uint32_t i;

    for (i = index; i > start; i--) {
        int rc = free_entry(fm, dir_first, i - 1);

        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

/** Start the change of names in `fm->change` (fatchange.h). */
static struct fat_change *change_begin(struct fat_mount *fm)
{
    fat_change_begin(&fm->change, fm->dev, "vfat");
    return &fm->change;
}

/** Add entry `index` of the directory at `dir_first` to the change `c`. */
static int change_add_entry(struct fat_mount *fm, struct fat_change *c, uint32_t dir_first,
                            uint32_t index)
{
    uint64_t off;
    int rc = entry_offset(fm, dir_first, index, &off);

    return rc != 0 ? rc : fat_change_add(c, off, 32);
}

/** Add the `..` of the directory whose chain starts at `first` to the change
 * `c`, to name the directory at cluster `parent`, 0 for the root. */
static int change_add_dotdot(struct fat_mount *fm, struct fat_change *c, uint32_t first,
                             uint32_t parent)
{
    int rc = fat_change_add(c, cluster_offset(fm, first) + 32, 32);

    if (rc == 0) {
        put16(c->s[c->n - 1].now + 20, parent >> 16);
        put16(c->s[c->n - 1].now + 26, parent & 0xFFFFu);
    }
    return rc;
}

/** Write the entries of the name `nn` from entry `index` on: the long ones,
 * then the short entry `raw`, which publishes it. 0, or -errno with the name
 * not there; `*stuck` is then whether the medium may have it
 * (`fat_change_write`). */
static int write_name_entries(struct fat_mount *fm, uint32_t dir_first, uint32_t index,
                              const struct new_name *nn, const uint8_t *raw, int *stuck)
{
    struct fat_change *c = change_begin(fm);
    int rc = change_add_entry(fm, c, dir_first, index + nn->entries);

    if (rc == 0) {
        k_memcpy(c->s[0].now, raw, 32);
        rc = write_long_entries(fm, dir_first, index, nn);
        if (rc == 0) {
            rc = fat_change_write(c, 0);
        }
        if (rc != 0) {
            (void)free_long_entries(fm, dir_first, index, index + nn->entries);
        }
    }
    *stuck = c->stuck;
    return rc;
}

/** Find the entry whose long name or alias is `name` in the directory at
 * `first`: 1 with `sc` filled, 0 when absent, or a negative errno. */
static int find_entry(struct fat_mount *fm, struct fat_node *dir, uint32_t first, const char *name,
                      struct fat_scan *sc)
{
    uint32_t cursor = 0;

    for (;;) {
        int got = dir_scan(fm, dir, first, &cursor, sc);

        if (got <= 0) {
            return got;
        }
        if (names_match(sc->name, name) || names_match(sc->alias, name)) {
            return 1;
        }
    }
}

/** Set `*has` to whether the directory at `first` has an entry other than
 * `.` and `..`; 0 or a negative errno. */
static int dir_has_entries(struct fat_mount *fm, uint32_t first, int *has)
{
    uint32_t i;

    *has = 0;
    for (i = 0;; i++) {
        struct fat_dirent e;
        int got = dir_entry(fm, 0, first, i, &e);

        if (got < 0) {
            return got;
        }
        if (got == 0 || e.raw[0] == 0) {
            return 0;
        }
        if (e.raw[0] == 0xE5) {
            continue;
        }
        if (raw_eq(e.raw, (const uint8_t *)".          ") ||
            raw_eq(e.raw, (const uint8_t *)"..         ")) {
            continue;
        }
        *has = 1;
        return 0;
    }
}

/* ---- the operations ---- */

/** The driver's mount behind `mnt`. */
static struct fat_mount *fm_of(struct vfs_mount *mnt)
{
    return mnt->priv;
}

/** The cluster, never 0, of the directory that the `..` of the directory at `c`
 * names, into `*parent`: 0, or -EIO for a directory without one or a read that
 * fails. Under `names`. */
static int dotdot_at(struct fat_mount *fm, uint32_t c, uint32_t *parent)
{
    struct fat_dirent e;
    int rc = fat_read_bytes(fm, cluster_offset(fm, c) + 32, e.raw, 32);

    if (rc != 0 || !raw_eq(e.raw, (const uint8_t *)"..         ")) {
        return -EIO;
    }
    *parent = entry_first(e.raw);
    if (*parent == 0) {
        *parent = fm->root_cluster;
    }
    return 0;
}

/** Find the entry of the directory at `c` in its parent, the directory at
 * `parent`: 1 with `sc` filled, 0 when there is none, or a negative errno.
 * Under `names`. */
static int dir_entry_of(struct fat_mount *fm, uint32_t parent, uint32_t c, struct fat_scan *sc)
{
    uint32_t cursor = 0;
    int got;

    do {
        got = dir_scan(fm, 0, parent, &cursor, sc);
    } while (got > 0 && (!(sc->ent.raw[11] & ATTR_DIRECTORY) || entry_first(sc->ent.raw) != c ||
                         raw_eq(sc->ent.raw, (const uint8_t *)".          ") ||
                         raw_eq(sc->ent.raw, (const uint8_t *)"..         ")));
    return got;
}

/** The cluster by which entries name the directory at `c`: 0 for the root. */
static uint32_t dir_named(const struct fat_mount *fm, uint32_t c)
{
    return c == fm->root_cluster ? 0 : c;
}

/** The node for the scanned entry `sc` as the answer of a lookup (`node_for`):
 * 0 with it in `*node`, or -ENOMEM. */
static int lookup_node(struct fat_mount *fm, uint32_t dir_cluster, const struct fat_scan *sc,
                       void **node)
{
    struct fat_node *n = node_for(fm, dir_cluster, sc);

    if (!n) {
        klog(KLOG_WARN, "vfat", "lookup: kernel heap allocation failed");
        return -ENOMEM;
    }
    *node = n;
    return 0;
}

/**
 * The directory `d` is in, held, into `*node`: what its `..` says, the root
 * for the root itself, or the one a removed directory was in. A node not in
 * memory is made from the directory's own entry, one directory further up, and
 * not from the `..`, since a node writes its attributes and times where its
 * entry is. 0; -ENOMEM; or -EIO, for a parent without an entry too. Under
 * `names`.
 */
static int lookup_up(struct vfs_mount *mnt, struct fat_node *d, void **node)
{
    struct fat_mount *fm = mnt->priv;
    struct fat_node *up = d->up ? d->up : d->first == fm->root_cluster ? d : 0;
    struct fat_scan sc;
    uint32_t c = 0, above;
    int rc = up ? 0 : dotdot_at(fm, d->first, &c);

    if (rc != 0) {
        return rc;
    }
    if (!up && c == fm->root_cluster) {
        up = mnt->root;
    }
    if (up) {
        ref_get(&up->refs);
    } else {
        up = node_find(fm, 1, 0, 0, c);
    }
    if (up) {
        *node = up;
        return 0;
    }
    rc = dotdot_at(fm, c, &above);
    if (rc == 0) {
        rc = dir_entry_of(fm, above, c, &sc);
        rc = rc > 0 ? lookup_node(fm, dir_named(fm, above), &sc, node) : rc == 0 ? -EIO : rc;
    }
    return rc;
}

/**
 * The `lookup` operation: the long name or the alias, matched as vfat on
 * Linux matches them. `.` is the directory itself, and `..` is
 * `lookup_up`'s. A directory with no entry of its own has no other name.
 */
static int fat_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    struct fat_mount *fm = fm_of(mnt);
    struct fat_node *d = dir ? dir : mnt->root;
    struct fat_scan sc;
    int rc;

    if (name[0] == '.' && name[1] == '\0') {
        ref_get(&d->refs);
        *node = d;
        return 0;
    }
    sleep_lock_take(&fm->names);
    if (name[0] == '.' && name[1] == '.' && name[2] == '\0') {
        rc = lookup_up(mnt, d, node);
    } else {
        rc = d->unlinked ? 0 : find_entry(fm, d, d->first, name, &sc);
        rc = rc > 0 ? lookup_node(fm, dir_named(fm, d->first), &sc, node) : rc == 0 ? -ENOENT : rc;
    }
    sleep_lock_give(&fm->names);
    return rc;
}

/** The mode of `n`. Every entry has 0777 less the mount's umask, as vfat on
 * Linux gives it: FAT has no execute bit, and a program on a volume runs unless
 * the mount is `noexec`. The read-only attribute takes away the write bits. */
static uint32_t node_mode(const struct fat_node *n)
{
    uint32_t mode = (n->is_dir ? FAT_S_IFDIR : FAT_S_IFREG) | (0777u & ~n->fm->umask);

    return (n->attr & ATTR_READ_ONLY) ? mode & ~0222u : mode;
}

/** The `getattr` operation, all of it as one moment had it. The entry's
 * creation time is the change time too, and the time the file was made unless
 * its date is 0, as DOS and the root have it. */
static int fat_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    struct fat_mount *fm = fm_of(mnt);
    const struct fat_node *n = node;
    uint32_t tenth, flags;

    k_memset(st, 0, sizeof(*st));
    st->uid = fm->uid;
    st->gid = fm->gid;
    st->nlink = n->unlinked ? 0 : 1;
    flags = spin_lock_irqsave(&fm->lock);
    st->mode = node_mode(n);
    st->size = n->size;
    st->ino = fat_inode(n->is_dir, n->first, n->dir_cluster, n->index);
    st->mtime_sec = fat_epoch(n->date, n->time);
    tenth = n->ctenth > 199 ? 0 : n->ctenth; /* 0 to 199 by the format */
    st->ctime_sec = fat_epoch(n->cdate, n->ctime) + tenth / 100;
    st->ctime_nsec = (int64_t)(tenth % 100) * 10000000;
    st->btime_sec = st->ctime_sec;
    st->btime_nsec = st->ctime_nsec;
    st->btime_known = n->cdate != 0;
    st->atime_sec = fat_epoch(n->adate, 0);
    spin_unlock_irqrestore(&fm->lock, flags);
    return 0;
}

/** The `walk_attrs` of `vfs_ops`: the mode follows from one byte. */
static void fat_walk_attrs(void *node, struct vfs_stat *st)
{
    const struct fat_node *n = node;

    st->mode = node_mode(n);
    st->uid = n->fm->uid;
    st->gid = n->fm->gid;
    st->flags = 0;
    st->flags_known = 0;
}

/** The `open` operation: the handle is the node, held once more. */
static int fat_open(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    (void)flags;
    fat_hold(mnt, node);
    *handle = node;
    return 0;
}

/** The `release` operation: drop the reference the open took. */
static void fat_release(struct vfs_mount *mnt, void *handle)
{
    fat_put(mnt, handle);
}

/* Where a file's bytes are, as one moment had it. */
struct fat_reach {
    uint32_t first;
    uint32_t size;
    uint32_t cuts;
};

/** What `n` has now, into `r`. */
static void node_reach(const struct fat_node *n, struct fat_reach *r)
{
    uint32_t flags = spin_lock_irqsave(&n->fm->lock);

    r->first = n->first;
    r->size = n->size;
    r->cuts = n->cuts;
    spin_unlock_irqrestore(&n->fm->lock, flags);
}

/** Read up to `count` bytes at `offset` of the file `n`, which reaches as far
 * as `r` says, into `buf`: the bytes read, 0 at the end, or a negative errno
 * when the first cannot be read. What it leaves in `buf` is the file's only
 * when the file was not cut meanwhile (`fat_read`). */
static int32_t read_reach(struct fat_mount *fm, struct fat_node *n, const struct fat_reach *r,
                          uint8_t *buf, uint32_t count, uint64_t offset)
{
    uint32_t cbytes = cluster_bytes(fm);
    uint32_t done = 0;

    if (offset >= r->size) {
        return 0;
    }
    if (count > r->size - offset) {
        count = (uint32_t)(r->size - offset);
    }
    while (done < count) {
        uint32_t at = (uint32_t)offset + done;
        uint32_t in = at % cbytes;
        uint32_t take = cbytes - in;
        uint32_t cluster;
        int rc;

        if (take > count - done) {
            take = count - done;
        }
        if (r->first == 0) {
            return -EIO;
        }
        rc = chain_from(fm, n, r->cuts, r->first, at / cbytes, &cluster);
        if (rc == -ENXIO) {
            rc = -EIO;
        }
        if (rc == 0) {
            rc = fat_read_bytes(fm, cluster_offset(fm, cluster) + in, buf + done, take);
        }
        if (rc != 0) {
            return done > 0 ? (int32_t)done : rc;
        }
        done += take;
    }
    return (int32_t)done;
}

/**
 * The `read` operation. A chain shorter than the size is -EIO, after
 * whatever was read before it.
 *
 * It keeps no truncation waiting: a file that was cut while it was read is read
 * again from what is left of it, since a cluster the cut freed may have had
 * another file's bytes by the time it was copied. Linux's truncation waits for
 * the pages under read instead (`truncate_pagecache`, before `fat_free`).
 */
static int32_t fat_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count,
                        uint64_t offset)
{
    struct fat_mount *fm = fm_of(mnt);
    struct fat_node *n = handle;
    struct fat_reach r;
    int32_t got;

    if (n->is_dir) {
        return -EISDIR;
    }
    do {
        node_reach(n, &r);
        got = read_reach(fm, n, &r, buf, count, offset);
    } while (*(const volatile uint32_t *)&n->cuts != r.cuts);
    return got;
}

/** Drop from the buffer cache the clean blocks that hold the volume's bytes
 * [`off`, `off` + `len`) (`bcache_forget`). */
static void fat_forget_bytes(struct fat_mount *fm, uint64_t off, uint32_t len)
{
    uint64_t blk;

    for (blk = off / BCACHE_BLOCK_BYTES; blk * BCACHE_BLOCK_BYTES < off + len; blk++) {
        bcache_forget(fm->dev, blk);
    }
}

/**
 * The `uncache` of `vfs_ops`: drop from the buffer cache the clean blocks of
 * bytes [`offset`, `offset` + `len`) of the regular file `handle`, after an
 * O_DIRECT read or write, so that the file's data stays in memory no longer
 * than the call, as Linux's FAT reads and writes O_DIRECT around the page
 * cache (`fat_direct_IO`). A block that is dirty or held stays, and so
 * does one that also holds the FAT or another file, which a later read
 * brings back. A chain that ends early, or that a truncation cuts meanwhile,
 * leaves the rest cached.
 */
static void fat_uncache(struct vfs_mount *mnt, void *handle, uint64_t offset, uint64_t len)
{
    struct fat_mount *fm = fm_of(mnt);
    struct fat_node *n = handle;
    uint32_t cbytes = cluster_bytes(fm);
    struct fat_reach r;
    uint64_t at, end;

    node_reach(n, &r);
    if (n->is_dir || r.first == 0 || len == 0) {
        return;
    }
    end = len > r.size || offset > r.size - len ? r.size : offset + len;
    for (at = offset; at < end;) {
        uint32_t in = (uint32_t)at % cbytes; /* a FAT32 file is below 4 GiB */
        uint32_t take = cbytes - in;
        uint32_t cluster;

        if (take > end - at) {
            take = (uint32_t)(end - at);
        }
        if (chain_from(fm, n, r.cuts, r.first, (uint32_t)at / cbytes, &cluster) != 0) {
            break;
        }
        fat_forget_bytes(fm, cluster_offset(fm, cluster) + in, take);
        at += take;
    }
}

/** The `readdir` operation: the cursor is the index of the next 32-byte
 * entry. -ENOENT for a directory that was removed, as Linux answers. */
static int fat_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor,
                       struct vfs_dirent *ent)
{
    struct fat_mount *fm = fm_of(mnt);
    struct fat_node *d = handle;
    struct fat_scan sc;
    int got;

    if (!d->is_dir) {
        return -ENOTDIR;
    }
    sleep_lock_take(&fm->names);
    got = d->unlinked ? -ENOENT : dir_scan(fm, d, d->first, cursor, &sc);
    sleep_lock_give(&fm->names);
    if (got <= 0) {
        return got;
    }
    k_strncpy(ent->name, sc.name, sizeof(ent->name));
    ent->name[sizeof(ent->name) - 1] = '\0';
    ent->is_dir = (sc.ent.raw[11] & ATTR_DIRECTORY) ? 1 : 0;
    ent->type = ent->is_dir ? VFS_DT_DIR : VFS_DT_REG;
    {
        uint32_t first = entry_first(sc.ent.raw);

        if (ent->is_dir && first == 0) {
            first = fm->root_cluster; /* a first cluster of 0 in `..` is the root */
        }
        ent->ino =
            fat_inode(ent->is_dir, first, d->first == fm->root_cluster ? 0 : d->first, sc.index);
    }
    return 1;
}

/** Count the free clusters of the active FAT into `free_clusters`, which
 * allocation and freeing keep current from then on, under the namespace lock
 * all three. */
static int count_free(struct fat_mount *fm)
{
    uint64_t off =
        ((uint64_t)fm->reserved + (uint64_t)fm->active_fat * fm->fatsz) * BLOCK_SECTOR_SIZE;
    uint32_t c = 2;
    uint32_t free_count = 0;

    while (c < fm->cluster_count + 2) {
        uint8_t raw[512];
        uint32_t i;
        int rc = fat_read_bytes(fm, off + (uint64_t)c * 4, raw, sizeof(raw));

        if (rc != 0) {
            return rc;
        }
        for (i = 0; i < 128 && c < fm->cluster_count + 2; i++, c++) {
            if ((le32(raw + i * 4) & FAT_MASK) == 0) {
                free_count++;
            }
        }
    }
    fm->free_clusters = free_count;
    k_barrier(); /* `fat_statfs` reads the two without a lock */
    fm->free_known = 1;
    return 0;
}

/** The `statfs` operation. The first call counts the free clusters, under
 * the namespace lock so that the count and a first allocation exclude each
 * other. */
static int fat_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    struct fat_mount *fm = fm_of(mnt);

    if (!*(volatile int *)&fm->free_known) {
        int rc;

        vfs_ns_lock(mnt);
        rc = fm->free_known ? 0 : count_free(fm);
        vfs_ns_unlock(mnt);
        if (rc != 0) {
            return rc;
        }
    }
    k_barrier();
    st->magic = 0x4d44u; /* MSDOS_SUPER_MAGIC, what Linux reports for vfat */
    st->bsize = cluster_bytes(fm);
    st->blocks = fm->cluster_count;
    st->bfree = fm->free_clusters;
    st->namelen = VFS_NAME_MAX;
    return 0;
}

/* ---- the write operations, under the mount's namespace lock ---- */

/** Panic unless the calling process holds the mount's namespace lock.
 *
 * Every mutation of the volume runs under the lock, which keeps two
 * writers, or a writer and a sync, from interleaving across the sleeps the
 * writes make. The check finds a caller without it on its first mutation,
 * not by a race. */
static void assert_locked(struct vfs_mount *mnt)
{
    int me = current_proc ? (int)current_proc->pid : 0;

    if (mnt->ns.holder != me || mnt->ns.depth == 0) {
        k_panic("vfat: a mutation outside the mount's lock");
    }
}

/** Begin a change of the names in `d` on `mnt`, whose namespace lock the VFS
 * holds, so that a create that waited behind another sees what that one made: 0
 * with `names` held, for `names_end`, or with nothing held -EROFS on a
 * read-only mount and -ENOENT for a directory that was removed. */
static int names_begin(struct vfs_mount *mnt, struct fat_mount *fm, const struct fat_node *d)
{
    if (!fm->writable || (mnt->flags & VFS_MS_RDONLY)) {
        return -EROFS;
    }
    assert_locked(mnt);
    if (d->unlinked) {
        return -ENOENT;
    }
    sleep_lock_take(&fm->names);
    return 0;
}

/** End the change `names_begin` began, and pass on its answer `rc`. */
static int names_end(struct fat_mount *fm, int rc)
{
    sleep_lock_give(&fm->names);
    return rc;
}

/** Whether `name` is in `d`, by long name or alias as the lookup matches:
 * 1, 0, or a negative errno. */
static int dir_has_name(struct fat_mount *fm, struct fat_node *d, const char *name)
{
    struct fat_scan sc;

    return find_entry(fm, d, d->first, name, &sc);
}

/**
 * Take the mount's namespace lock for an operation the VFS may not have
 * locked: write, truncate and setattr; the namespace operations arrive locked.
 *
 * @return 0 with the lock held, or -EROFS with it released when the mount
 *         is read-only. The test is made under the lock, so a writer
 *         queued behind one whose write failed finds the mount read-only.
 */
static int begin_write(struct vfs_mount *mnt, struct fat_mount *fm)
{
    vfs_ns_lock(mnt);
    if (!fm->writable || (mnt->flags & VFS_MS_RDONLY)) {
        vfs_ns_unlock(mnt);
        return -EROFS;
    }
    return 0;
}

/** Copy `count` bytes of `buf`, or zeros when it is NULL, into the clusters
 * of the chain of `n` from offset `off`, dirtied for writeback for the file
 * whose first cluster is `file`. The clusters must exist; -EIO when the chain
 * is shorter. */
static int put_file_bytes(struct fat_mount *fm, struct fat_node *n, uint32_t file, uint64_t off,
                          const uint8_t *buf, uint32_t count)
{
    uint32_t cbytes = cluster_bytes(fm);
    uint32_t done = 0;

    while (done < count) {
        uint32_t at = (uint32_t)(off + done);
        uint32_t in = at % cbytes;
        uint32_t take = cbytes - in;
        uint32_t cluster;
        int rc;

        if (take > count - done) {
            take = count - done;
        }
        rc = chain_at(fm, n, n->first, at / cbytes, &cluster);
        if (rc != 0) {
            return rc == -ENXIO ? -EIO : rc;
        }
        rc = fat_put_data(fm, cluster, in, buf ? buf + done : 0, take, file);
        if (rc != 0) {
            return rc;
        }
        done += take;
    }
    return 0;
}

/** Take the run that extends the chain at `first`, of `have` clusters, to
 * `needed`, zero-filled and joined to nothing, with its ends in `*run_first`
 * and `*run_last`. The caller joins it to the old tail, or publishes it as
 * the first cluster in its entry write, after its data is on the disk. */
static int extend_chain(struct fat_mount *fm, uint32_t first, uint32_t have, uint32_t needed,
                        uint32_t *run_first, uint32_t *run_last)
{
    return alloc_run(fm, needed - have, 1, have > 0 ? first : 0, run_first, run_last);
}

/** Zero the gap a write at `offset` leaves past `n`'s size, as far as the
 * file's `held` bytes of clusters reach, into the chain from `file`. */
static int zero_gap(struct fat_mount *fm, struct fat_node *n, uint32_t file, uint64_t held,
                    uint64_t offset)
{
    uint64_t gap_end = held < offset ? held : offset;

    if (gap_end <= n->size) {
        return 0;
    }
    return put_file_bytes(fm, n, file, n->size, 0, (uint32_t)(gap_end - n->size));
}

/** Give `n` the size `size`, no smaller than it has, and with `first` not 0 its
 * first cluster, once its bytes are on the disk that far. */
static void node_grow(struct fat_node *n, uint32_t first, uint32_t size)
{
    uint32_t flags = spin_lock_irqsave(&n->fm->lock);

    if (first != 0) {
        n->first = first;
    }
    n->size = size;
    spin_unlock_irqrestore(&n->fm->lock, flags);
}

/** Give `n` the size `size`, no larger than it has, of which `keep` clusters
 * stay, before any cluster is freed: no read begun before gives a byte of what
 * follows (`fat_read`). */
static void node_cut(struct fat_node *n, uint32_t size, uint32_t keep)
{
    uint32_t flags = spin_lock_irqsave(&n->fm->lock);

    n->size = size;
    if (keep == 0) {
        n->first = 0;
    }
    if (n->hint_index >= keep) {
        n->hint_cluster = 0;
    }
    n->cuts++;
    spin_unlock_irqrestore(&n->fm->lock, flags);
}

/**
 * The `write` operation, in the order of fat32.Readme.md: a new run of
 * clusters is taken joined to nothing and zero-filled, the bytes go into
 * the old clusters and the run, a gap past the old size is zeroed, the
 * data reaches the disk, the run is joined to the old tail and the join
 * flushed, and the entry is written last with the size.
 *
 * A failure before the join frees the run, that of data the disk refused among
 * them (`sync_file`), which leaves the size and the mount as they were. A join
 * whose write, in either FAT, or whose flush fails is undone by `unjoin_run`,
 * which keeps the run when the tail cannot be ended again in every copy, as
 * lost clusters a check frees, rather than leave a chain that runs into free
 * clusters. A failure of the entry write leaves the run beyond the size: a
 * surplus tail when it was joined, lost clusters when it was to be the first. A
 * file is at most 4 GiB less a byte; a write past it is -EFBIG.
 */
static int32_t fat_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                         uint64_t offset)
{
    struct fat_mount *fm = fm_of(mnt);
    struct fat_node *n = handle;
    uint32_t cbytes = cluster_bytes(fm);
    uint32_t have, needed, run_first = 0, run_last = 0, tail = 0, file;
    int joined = 0;
    struct fat_node run; /* the walk over the new run */
    uint64_t end;
    int rc;

    if (n->is_dir) {
        return -EISDIR;
    }
    if (count == 0) {
        return 0;
    }
    k_memset(&run, 0, sizeof(run));
    if (offset >= 0xFFFFFFFFu || count > 0xFFFFFFFFu - offset) {
        klog(KLOG_WARN, "vfat", "write: offset %d MiB is past the format's limit of 4 GiB",
             (int)(offset >> 20));
        return -EFBIG;
    }
    rc = begin_write(mnt, fm);
    if (rc != 0) {
        return rc;
    }
    assert_locked(mnt);
    rc = mark_dirty(fm);
    if (rc != 0) {
        goto out;
    }
    end = offset + count;
    have = n->size == 0 ? 0 : (n->size - 1) / cbytes + 1;
    needed = (uint32_t)(end - 1) / cbytes + 1;
    if (needed > have) {
        rc = extend_chain(fm, n->first, have, needed, &run_first, &run_last);
        if (rc != 0) {
            goto out;
        }
    }
    run.first = run_first;
    file = have > 0 ? n->first : run_first;
    rc = zero_gap(fm, n, file, (uint64_t)have * cbytes, offset);
    if (rc != 0) {
        goto undo;
    }
    if (offset < (uint64_t)have * cbytes) {
        uint32_t part = (uint32_t)((uint64_t)have * cbytes - offset);

        if (part > count) {
            part = count;
        }
        rc = put_file_bytes(fm, n, file, offset, buf, part);
        if (rc == 0 && part < count) {
            rc = put_file_bytes(fm, &run, file, offset + part - (uint64_t)have * cbytes,
                                (const uint8_t *)buf + part, count - part);
        }
    } else {
        rc = put_file_bytes(fm, &run, file, offset - (uint64_t)have * cbytes, buf, count);
    }
    if (rc != 0) {
        goto undo;
    }
    rc = sync_file(fm, n, file);
    if (rc != 0) {
        goto undo;
    }
    if (run_first != 0 && have > 0) {
        rc = chain_at(fm, n, n->first, have - 1, &tail);
        if (rc == 0) {
            joined = 1;
            rc = fat_set(fm, tail, run_first);
        }
        if (rc == 0) {
            rc = bcache_flush(fm->dev);
        }
        if (rc != 0) {
            goto undo;
        }
    }
    if (run_first != 0 || end > n->size) {
        node_grow(n, have == 0 ? run_first : 0, end > n->size ? (uint32_t)end : n->size);
    }
    if (run_first != 0) {
        hint_set(fm, n, n->cuts, needed - 1, run_last);
    }
    stamp_mtime(n);
    rc = write_node_entry(fm, n);
    if (rc != 0) {
        goto out;
    }
    vfs_ns_unlock(mnt);
    return (int32_t)count;
undo:
    if (joined) {
        unjoin_run(fm, tail, run_first);
    } else if (run_first != 0) {
        free_chain(fm, run_first);
    }
out:
    vfs_ns_unlock(mnt);
    return rc;
}

/**
 * Join the run from `run_first` to the tail of `n`'s `have` clusters and
 * flush the join. When the tail cannot be found the run is freed. When the
 * join's write fails in either FAT, or its flush fails, the join may be on
 * the medium in part, and `unjoin_run` frees the run only once the tail is
 * ended again in every copy; when that write fails too, as every write
 * through does on a device whose flush failed (`bcache_write`), the run
 * stays allocated, a surplus tail, as a failed `fat_write` leaves it. 0 or
 * -errno.
 */
static int join_run(struct fat_mount *fm, struct fat_node *n, uint32_t have, uint32_t run_first)
{
    uint32_t tail;
    int rc;

    rc = chain_at(fm, n, n->first, have - 1, &tail);
    if (rc != 0) {
        free_chain(fm, run_first);
        return rc;
    }
    rc = fat_set(fm, tail, run_first);
    if (rc == 0) {
        rc = bcache_flush(fm->dev);
    }
    if (rc != 0) {
        unjoin_run(fm, tail, run_first);
    }
    return rc;
}

/**
 * The `truncate` operation.
 *
 * A grow is a write of zeros: a new run is taken zeroed, a gap in the last
 * old cluster is zeroed, both reach the disk, the run is joined and the
 * join flushed, and the entry with the new size is written last. A shrink
 * writes the size first, and the first cluster 0 with it when nothing is
 * kept, flushes it, then ends the kept part of the chain and frees the
 * rest, so that no size covers a freed cluster after a crash.
 */
static int fat_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times)
{
    struct fat_mount *fm = fm_of(mnt);
    struct fat_node *n = handle;
    uint32_t cbytes = cluster_bytes(fm);
    uint32_t have, keep;
    int rc;

    (void)stamp_times;
    if (n->is_dir) {
        return -EISDIR;
    }
    if (size > 0xFFFFFFFFu) {
        klog(KLOG_WARN, "vfat", "truncate: size %d MiB is past the format's limit of 4 GiB",
             (int)(size >> 20));
        return -EFBIG;
    }
    rc = begin_write(mnt, fm);
    if (rc != 0) {
        return rc;
    }
    assert_locked(mnt);
    rc = mark_dirty(fm);
    if (rc != 0) {
        goto out;
    }
    have = n->size == 0 ? 0 : (n->size - 1) / cbytes + 1;
    keep = size == 0 ? 0 : (uint32_t)(size - 1) / cbytes + 1;
    if (size > n->size) {
        uint32_t run_first = 0, run_last = 0;

        if (keep > have) {
            rc = extend_chain(fm, n->first, have, keep, &run_first, &run_last);
            if (rc != 0) {
                goto out;
            }
        }
        if (have > 0 && n->size < (uint64_t)have * cbytes) {
            uint64_t gap_end = (uint64_t)have * cbytes < size ? (uint64_t)have * cbytes : size;

            rc = put_file_bytes(fm, n, n->first, n->size, 0, (uint32_t)(gap_end - n->size));
            if (rc == 0) {
                rc = sync_file(fm, n, n->first);
            }
            if (rc != 0) {
                if (run_first) {
                    free_chain(fm, run_first);
                }
                goto out;
            }
        }
        if (run_first != 0) {
            rc = sync_file(fm, n, have > 0 ? n->first : run_first);
            if (rc != 0) {
                free_chain(fm, run_first);
                goto out;
            }
        }
        if (run_first != 0 && have > 0) {
            rc = join_run(fm, n, have, run_first);
            if (rc != 0) {
                goto out;
            }
        }
        node_grow(n, have == 0 ? run_first : 0, (uint32_t)size);
        stamp_mtime(n);
        rc = write_node_entry(fm, n);
        goto out;
    }
    {
        uint32_t old_first = n->first;
        uint32_t cut = 0;

        node_cut(n, (uint32_t)size, keep);
        stamp_mtime(n);
        rc = write_node_entry(fm, n);
        if (rc == 0) {
            rc = bcache_flush(fm->dev);
        }
        if (rc != 0) {
            goto out;
        }
        if (keep > 0 && keep < have) {
            uint32_t last;

            rc = chain_at(fm, n, old_first, keep - 1, &last);
            if (rc == 0) {
                rc = fat_next(fm, last, &cut);
            }
            if (rc == 0) {
                rc = fat_set(fm, last, FAT_EOC_MIN);
            }
            if (rc != 0) {
                goto out;
            }
        } else if (keep == 0) {
            cut = old_first;
        }
        if (cut != 0) {
            rc = free_chain(fm, cut);
        }
    }
out:
    vfs_ns_unlock(mnt);
    return rc;
}

/** The `setattr` operation, for what the volume can store: the access and
 * modification times, and the write bits as the read-only attribute. A mode
 * that `fat_mode_change` refuses, or a change of the owner or of the group,
 * is -EPERM, as Linux's vfat answers; the root, which has no entry, takes
 * any change it allows and stores none. */
static int fat_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    struct fat_mount *fm = fm_of(mnt);
    struct fat_node *n = node;
    int read_only = -1;
    uint32_t flags;
    int rc;

    if (((what & VFS_SET_UID) && st->uid != fm->uid) ||
        ((what & VFS_SET_GID) && st->gid != fm->gid) ||
        (what & ~(VFS_SET_MODE | VFS_SET_ATIME | VFS_SET_MTIME | VFS_SET_CTIME | VFS_SET_UID |
                  VFS_SET_GID))) {
        return -EPERM;
    }
    if (!(what & (VFS_SET_MODE | VFS_SET_ATIME | VFS_SET_MTIME))) {
        return 0; /* no separately stored change time */
    }
    if (what & VFS_SET_MODE) {
        rc = fat_mode_change(fm->umask, st->mode, &read_only);
        if (rc != 0) {
            return rc;
        }
    }
    if (n->is_dir && n->first == fm->root_cluster) {
        return 0;
    }
    rc = begin_write(mnt, fm);
    if (rc != 0) {
        return rc;
    }
    assert_locked(mnt);
    rc = mark_dirty(fm);
    if (rc == 0) {
        flags = spin_lock_irqsave(&fm->lock);
        if ((what & VFS_SET_MODE) && read_only == 0) {
            n->attr = (uint8_t)(n->attr & ~ATTR_READ_ONLY);
        } else if ((what & VFS_SET_MODE) && read_only == 1) {
            n->attr |= ATTR_READ_ONLY;
        }
        if (what & VFS_SET_ATIME) {
            uint16_t unused;

            fat_stamp(st->atime_sec, &n->adate, &unused);
        }
        if (what & VFS_SET_MTIME) {
            fat_stamp(st->mtime_sec, &n->date, &n->time);
        }
        spin_unlock_irqrestore(&fm->lock, flags);
        rc = write_node_entry(fm, n);
    }
    vfs_ns_unlock(mnt);
    return rc;
}

/** The `fsync` operation: the file's dirty blocks and the shared ones written
 * back and flushed; other files' blocks stay dirty. Its entry and FAT entries
 * were written through by the change that made them. */
static int fat_fsync(struct vfs_mount *mnt, void *handle)
{
    struct fat_mount *fm = fm_of(mnt);
    struct fat_node *n = handle;
    int rc;

    vfs_ns_lock(mnt);
    rc = sync_file(fm, n, n->first);
    vfs_ns_unlock(mnt);
    return rc;
}

/** The `write_data` operation: `fat_fsync` without the flush. */
static int fat_write_data(struct vfs_mount *mnt, void *handle)
{
    struct fat_node *n = handle;
    int rc;

    vfs_ns_lock(mnt);
    rc = write_file(fm_of(mnt), n, n->first);
    vfs_ns_unlock(mnt);
    return rc;
}

/** The `sync` operation: the dirty buffers and FSInfo, when the mount has
 * written anything. The namespace lock is taken first, since the flag
 * writes of a first mutation may be in flight. */
static int fat_sync(struct vfs_mount *mnt)
{
    struct fat_mount *fm = fm_of(mnt);
    int rc;

    if (!fm->writable || (mnt->flags & VFS_MS_RDONLY)) {
        return 0;
    }
    vfs_ns_lock(mnt);
    if (!fm->dirty_set) {
        vfs_ns_unlock(mnt);
        return 0;
    }
    rc = sync_disk(fm);
    if (rc == 0) {
        rc = write_fsinfo(fm);
    }
    vfs_ns_unlock(mnt);
    return rc;
}

/** `fat_create` in `d`, under `names`. */
static int create_in(struct fat_mount *fm, struct fat_node *d, const char *name, void **node)
{
    struct fat_node *n;
    struct new_name *nn = &fm->nn;
    uint8_t raw[32];
    uint32_t index = 0;
    int rc, stuck;

    rc = dir_has_name(fm, d, name);
    if (rc != 0) {
        return rc > 0 ? -EEXIST : rc;
    }
    rc = prepare_name(fm, d, d->first, name, nn);
    if (rc != 0) {
        return rc;
    }
    n = node_new(fm);
    if (!n) {
        return -ENOMEM;
    }
    rc = mark_dirty(fm);
    if (rc == 0) {
        rc = free_slots(fm, d, d->first, nn->entries + 1, &index);
    }
    if (rc != 0) {
        kfree(n);
        return rc;
    }
    k_memcpy(n->name11, nn->name11, 11);
    n->lower = nn->lower;
    n->is_dir = 0;
    n->dir_cluster = dir_named(fm, d->first);
    n->index = index + nn->entries;
    n->first = 0;
    n->size = 0;
    n->attr = 0x20;
    fat_now(&n->cdate, &n->ctime, &n->ctenth);
    n->date = n->cdate;
    n->time = n->ctime;
    n->adate = n->cdate;
    entry_of(n, raw);
    rc = write_name_entries(fm, d->first, index, nn, raw, &stuck);
    if (rc != 0) {
        kfree(n);
        return rc;
    }
    node_add(fm, n);
    *node = n;
    return 0;
}

/** The `create` operation: a new empty file, with no cluster, in free
 * entries of `dir`. */
static int fat_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode,
                      void **node)
{
    struct fat_mount *fm = fm_of(mnt);
    struct fat_node *d = dir ? dir : mnt->root;
    int rc = names_begin(mnt, fm, d);

    (void)mode;
    return rc != 0 ? rc : names_end(fm, create_in(fm, d, name, node));
}

/** Free the short entry of the name `sc` found in the directory at `dir_first`,
 * after which the name is gone, from the medium too with `durable`. 0, or
 * -errno with the name still there. */
static int name_retire(struct fat_mount *fm, uint32_t dir_first, const struct fat_scan *sc,
                       int durable)
{
    struct fat_change *c = change_begin(fm);
    int rc = change_add_entry(fm, c, dir_first, sc->index);

    if (rc == 0) {
        c->s[0].now[0] = 0xE5;
        rc = fat_change_write(c, durable);
    }
    return rc;
}

/** Let go of what the name `sc`, found in the directory `d`, named until now:
 * its chain is freed, or left for the last put of its node in memory. 0, or
 * -errno. */
static int named_goes(struct fat_mount *fm, struct fat_node *d, const struct fat_scan *sc)
{
    uint32_t first = entry_first(sc->ent.raw);
    int is_dir = (sc->ent.raw[11] & ATTR_DIRECTORY) != 0;

    if (node_unlinks(fm, is_dir, dir_named(fm, d->first), sc->index, first, d) || !first) {
        return 0;
    }
    return free_chain(fm, first);
}

/** Clear what is left of the name `sc` found in the directory `d`, whose short
 * entry is free: its long entries, and what it named. When the entries fail the
 * rest is done all the same, since a node that is not marked unlinked would
 * store its fields where its entry was, which may be another file's by then.
 * 0, or the first -errno. */
static int name_clear(struct fat_mount *fm, struct fat_node *d, const struct fat_scan *sc)
{
    int rc = free_long_entries(fm, d->first, sc->start, sc->index);
    int late = named_goes(fm, d, sc);

    return rc != 0 ? rc : late;
}

/** `fat_unlink` in `d`, under `names`. */
static int unlink_in(struct fat_mount *fm, struct fat_node *d, const char *name)
{
    struct fat_scan sc;
    int got = find_entry(fm, d, d->first, name, &sc);
    int rc;

    if (got <= 0) {
        return got < 0 ? got : -ENOENT;
    }
    if (sc.ent.raw[11] & ATTR_DIRECTORY) {
        return -EISDIR;
    }
    rc = mark_dirty(fm);
    if (rc == 0) {
        rc = name_retire(fm, d->first, &sc, 0);
    }
    return rc != 0 ? rc : name_clear(fm, d, &sc);
}

/** The `unlink` operation: the name's entries freed, then the chain. */
static int fat_unlink(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct fat_mount *fm = fm_of(mnt);
    struct fat_node *d = dir ? dir : mnt->root;
    int rc = names_begin(mnt, fm, d);

    return rc != 0 ? rc : names_end(fm, unlink_in(fm, d, name));
}

/**
 * `fat_mkdir` in `d`, under `names`: the new cluster is taken zeroed and ended,
 * with `.` and `..`, and reaches the medium, with the parent's room for the
 * name, before the parent's entry is written last; a crash before that leaks
 * the cluster. A failure frees the cluster, unless the medium may have the
 * entry, whose directory it then stays.
 */
static int mkdir_in(struct fat_mount *fm, struct fat_node *d, const char *name)
{
    uint32_t parent_cluster = dir_named(fm, d->first);
    struct fat_node n;
    struct new_name *nn = &fm->nn;
    uint32_t c, unused, index = 0;
    uint8_t raw[64];
    int rc, stuck;

    rc = dir_has_name(fm, d, name);
    if (rc != 0) {
        return rc > 0 ? -EEXIST : rc;
    }
    k_memset(&n, 0, sizeof(n));
    rc = prepare_name(fm, d, d->first, name, nn);
    if (rc != 0) {
        return rc;
    }
    k_memcpy(n.name11, nn->name11, 11);
    n.lower = nn->lower;
    rc = mark_dirty(fm);
    if (rc != 0) {
        return rc;
    }
    rc = alloc_run(fm, 1, 2, 0, &c, &unused);
    if (rc != 0) {
        return rc;
    }
    n.is_dir = 1;
    n.attr = ATTR_DIRECTORY;
    n.first = c;
    fat_now(&n.cdate, &n.ctime, &n.ctenth);
    n.date = n.cdate;
    n.time = n.ctime;
    n.adate = n.cdate;
    entry_of(&n, raw);
    k_memcpy(raw, ".          ", 11);
    raw[12] = 0;
    entry_of(&n, raw + 32);
    k_memcpy(raw + 32, "..         ", 11);
    raw[32 + 12] = 0;
    put16(raw + 32 + 20, parent_cluster >> 16);
    put16(raw + 32 + 26, parent_cluster & 0xFFFFu);
    rc = fat_put_bytes(fm, cluster_offset(fm, c), raw, 64, FAT_THROUGH);
    if (rc == 0) {
        rc = free_slots(fm, d, d->first, nn->entries + 1, &index);
    }
    if (rc == 0) {
        rc = sync_disk(fm);
    }
    if (rc != 0) {
        free_chain(fm, c);
        return rc;
    }
    n.dir_cluster = parent_cluster;
    n.index = index + nn->entries;
    entry_of(&n, raw);
    rc = write_name_entries(fm, d->first, index, nn, raw, &stuck);
    if (rc != 0 && !stuck) {
        free_chain(fm, c);
    }
    return rc;
}

/** The `mkdir` operation. */
static int fat_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode)
{
    struct fat_mount *fm = fm_of(mnt);
    struct fat_node *d = dir ? dir : mnt->root;
    int rc = names_begin(mnt, fm, d);

    (void)mode;
    return rc != 0 ? rc : names_end(fm, mkdir_in(fm, d, name));
}

/** `fat_rmdir` in `d`, under `names`. */
static int rmdir_in(struct fat_mount *fm, struct fat_node *d, const char *name)
{
    struct fat_scan sc;
    int got = find_entry(fm, d, d->first, name, &sc);
    int has, rc;

    if (got <= 0) {
        return got < 0 ? got : -ENOENT;
    }
    if (!(sc.ent.raw[11] & ATTR_DIRECTORY)) {
        return -ENOTDIR;
    }
    rc = dir_has_entries(fm, entry_first(sc.ent.raw), &has);
    if (rc != 0) {
        return rc;
    }
    if (has) {
        return -ENOTEMPTY;
    }
    rc = mark_dirty(fm);
    if (rc == 0) {
        rc = name_retire(fm, d->first, &sc, 1);
    }
    return rc != 0 ? rc : name_clear(fm, d, &sc);
}

/** The `rmdir` operation. The name is off the medium before the clusters are
 * freed, which for a directory a node holds, as a description or a working
 * directory does, is at the node's last put. */
static int fat_rmdir(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct fat_mount *fm = fm_of(mnt);
    struct fat_node *d = dir ? dir : mnt->root;
    int rc = names_begin(mnt, fm, d);

    return rc != 0 ? rc : names_end(fm, rmdir_in(fm, d, name));
}

/** Whether the directory at cluster `dir` (0 for the root) is `anc` or lies
 * under it, by the `..` entries up to the root: 1, 0, or a negative
 * errno. */
static int is_under(struct fat_mount *fm, uint32_t dir, uint32_t anc)
{
    uint32_t steps = 0;

    while (dir != 0 && steps++ < fm->cluster_count) {
        struct fat_dirent e;

        if (dir == anc) {
            return 1;
        }
        if (dir_entry(fm, 0, dir, 1, &e) != 1 || !raw_eq(e.raw, (const uint8_t *)"..         ")) {
            return -EIO;
        }
        dir = entry_first(e.raw);
        if (dir == fm->root_cluster) {
            dir = 0;
        }
    }
    return 0;
}

/** Give the node `n`, held by the caller or NULL, the name `name11` with the
 * case bits `lower` in the entry `index` of the directory at `dir_cluster`,
 * once its file's entry is there. Under `lock`. */
static void node_moves(struct fat_node *n, const uint8_t *name11, uint8_t lower,
                       uint32_t dir_cluster, uint32_t index)
{
    if (!n) {
        return;
    }
    k_memcpy(n->name11, name11, 11);
    n->lower = lower;
    n->dir_cluster = dir_cluster;
    n->index = index;
}

/** The node in memory, held, of the file or directory of the short entry `sc`
 * of the directory at cluster `dir_cluster`, or NULL. */
static struct fat_node *scan_node(struct fat_mount *fm, uint32_t dir_cluster,
                                  const struct fat_scan *sc)
{
    return node_find(fm, (sc->ent.raw[11] & ATTR_DIRECTORY) != 0, dir_cluster, sc->index,
                     entry_first(sc->ent.raw));
}

/** Whether the entries `start` to `index` of the directory at `dir_first`, a
 * whole name, lie in one sector, so that one write gives them another name of
 * as many: a stop or a failure between two would leave the long entries of one
 * name before the short entry of the other. Their byte offset in `*off`. 0 too
 * when the directory's chain cannot be read. */
static int one_sector(struct fat_mount *fm, uint32_t dir_first, uint32_t start, uint32_t index,
                      uint64_t *off)
{
    return start / (BLOCK_SECTOR_SIZE / 32) == index / (BLOCK_SECTOR_SIZE / 32) &&
           entry_offset(fm, dir_first, start, off) == 0;
}

/** Give the file of `src`, in the directory `d`, the name `fm->nn` in the
 * entries it has, at the byte `off`, in one write, and its node `moved` or NULL
 * that name too. 0, or -errno with the old name put back. */
static int rename_here(struct fat_mount *fm, struct fat_node *d, const struct fat_scan *src,
                       struct fat_node *moved, uint64_t off)
{
    const struct new_name *nn = &fm->nn;
    uint8_t raw[BLOCK_SECTOR_SIZE];
    uint8_t sum = fat32_short_sum(nn->name11);
    uint32_t ord, flags, n = 0;
    int rc;

    for (ord = nn->entries; ord >= 1; ord--, n += 32) {
        fat32_long_entry(raw + n, ord, nn->entries, sum, nn->units, nn->count);
    }
    k_memcpy(raw + n, src->ent.raw, 32);
    k_memcpy(raw + n, nn->name11, 11);
    raw[n + 12] = nn->lower;
    rc = fat_read_bytes(fm, off, fm->kept, n + 32);
    if (rc != 0) {
        return rc;
    }
    rc = fat_put_bytes(fm, off, raw, n + 32, FAT_THROUGH);
    if (rc != 0) {
        (void)fat_put_back(fm->dev, "vfat", off, fm->kept, n + 32);
        return rc;
    }
    flags = spin_lock_irqsave(&fm->lock);
    node_moves(moved, nn->name11, nn->lower, dir_named(fm, d->first), src->index);
    spin_unlock_irqrestore(&fm->lock, flags);
    return 0;
}

/* A rename that gives the file another short entry. */
struct fat_move {
    struct fat_node *od, *nd;         /* the old directory and the new one */
    const struct fat_scan *src, *dst; /* the source's name in `od`, and the replaced one in
                                         `nd` or NULL */
    struct fat_node *node;            /* the source's node, held by the caller, or NULL */
    int climbs;                       /* whether it is a directory that changes parent */
};

/** Choose where the file of `m` goes: `*index` is the short entry in `nd` that
 * is to name it, the replaced name's, which keeps its spelling and its long
 * entries, or the last of a run found for the name `fm->nn`, whose long entries
 * are written there. The short name of that entry is left in `fm->nn`, with the
 * count of the long entries written for it. 0, or -errno with none left. */
static int move_place(struct fat_mount *fm, const struct fat_move *m, uint32_t *index)
{
    struct new_name *nn = &fm->nn;
    uint32_t start;
    int rc;

    if (m->dst) {
        k_memcpy(nn->name11, m->dst->ent.raw, 11);
        nn->lower = m->dst->ent.raw[12];
        nn->entries = 0;
        *index = m->dst->index;
        return 0;
    }
    rc = free_slots(fm, m->nd, m->nd->first, nn->entries + 1, &start);
    if (rc != 0) {
        return rc;
    }
    *index = start + nn->entries;
    rc = write_long_entries(fm, m->nd->first, start, nn);
    if (rc != 0) {
        (void)free_long_entries(fm, m->nd->first, start, *index);
    }
    return rc;
}

/** Move the source's node to the short entry `index` of `nd` that the rename
 * `m` gave its file, whose name is in `fm->nn`, and a file's watches with it,
 * also with no node. */
static void source_moves(struct fat_mount *fm, const struct fat_move *m, uint32_t index)
{
    uint32_t to = dir_named(fm, m->nd->first);
    uint32_t flags = spin_lock_irqsave(&fm->lock);

    node_moves(m->node, fm->nn.name11, fm->nn.lower, to, index);
    if (!(m->src->ent.raw[11] & ATTR_DIRECTORY)) {
        file_renumbered(fm, dir_named(fm, m->od->first), m->src->index, to, index, 0);
    }
    spin_unlock_irqrestore(&fm->lock, flags);
}

/**
 * Make the rename `m`: free the source's short entry, point the `..` of a
 * directory that changes parent at the new one, and write the file's short
 * entry in its new place (`move_place`), over the replaced name's in one write,
 * so that a stop finds that name with the old file or with the new one. Each is
 * on the medium before the next, and the last before the rename returns, since
 * until then the medium may have no name for the file. A step that fails has
 * them all put back (`fat_change_write`), and both files keep their names and
 * their bytes. Then the node moves, and what the replaced name named and the
 * source's long entries go; what fails there is answered, with the rename done.
 * 0, or the first -errno.
 */
static int rename_moves(struct fat_mount *fm, const struct fat_move *m)
{
    const struct new_name *nn = &fm->nn;
    struct fat_change *c = change_begin(fm);
    uint8_t *now;
    uint32_t index = 0;
    int late, rc = change_add_entry(fm, c, m->od->first, m->src->index);

    if (rc == 0) {
        c->s[0].now[0] = 0xE5;
        if (m->climbs) {
            rc =
                change_add_dotdot(fm, c, entry_first(m->src->ent.raw), dir_named(fm, m->nd->first));
        }
    }
    if (rc == 0) {
        rc = move_place(fm, m, &index);
    }
    if (rc != 0) {
        return rc;
    }
    rc = change_add_entry(fm, c, m->nd->first, index);
    if (rc == 0) {
        now = c->s[c->n - 1].now;
        k_memcpy(now, m->src->ent.raw, 32);
        k_memcpy(now, nn->name11, 11);
        now[12] = nn->lower;
        rc = fat_change_write(c, 1);
    }
    if (m->climbs) {
        vfs_seq_dir_moved();
    }
    if (rc != 0) {
        (void)free_long_entries(fm, m->nd->first, index - nn->entries, index);
        return rc;
    }
    if (m->dst) {
        rc = named_goes(fm, m->nd, m->dst);
    }
    source_moves(fm, m, index);
    late = free_long_entries(fm, m->od->first, m->src->start, m->src->index);
    return rc != 0 ? rc : late;
}

/**
 * `fat_rename` from `od` to `nd`, under `names`.
 *
 * In one directory, with no destination and a name of as many entries in one
 * sector, the entries are rewritten in place. Otherwise the file gets another
 * short entry (`rename_moves`), the destination's when there is one: the old
 * one is freed and flushed, and the new one is written last, so a crash between
 * leaves a chain with no name for the check and never two names on one chain.
 * The moved node is held through the writes, which sleep, so that a last close
 * meanwhile does not free it.
 */
static int rename_in(struct vfs_mount *mnt, struct fat_node *od, const char *oldname,
                     struct fat_node *nd, const char *newname)
{
    struct fat_mount *fm = fm_of(mnt);
    uint32_t od_cluster = dir_named(fm, od->first);
    uint32_t nd_cluster = dir_named(fm, nd->first);
    struct fat_scan src, dst;
    struct new_name *nn = &fm->nn;
    struct fat_move m;
    uint64_t off;
    int got, rc, is_dir, dst_exists;

    got = find_entry(fm, od, od->first, oldname, &src);
    if (got < 0) {
        return got;
    }
    if (got == 0) {
        return -ENOENT;
    }
    is_dir = (src.ent.raw[11] & ATTR_DIRECTORY) != 0;
    if (is_dir && (raw_eq(src.ent.raw, (const uint8_t *)".          ") ||
                   raw_eq(src.ent.raw, (const uint8_t *)"..         "))) {
        return -EINVAL;
    }
    got = find_entry(fm, nd, nd->first, newname, &dst);
    if (got < 0) {
        return got;
    }
    dst_exists = got == 1;
    if (dst_exists) {
        int dst_dir = (dst.ent.raw[11] & ATTR_DIRECTORY) != 0;

        if (od_cluster == nd_cluster && dst.index == src.index) {
            return 0;
        }
        if (is_dir && !dst_dir) {
            return -ENOTDIR;
        }
        if (!is_dir && dst_dir) {
            return -EISDIR;
        }
        if (dst_dir) {
            int has;

            rc = dir_has_entries(fm, entry_first(dst.ent.raw), &has);
            if (rc != 0) {
                return rc;
            }
            if (has) {
                return -ENOTEMPTY;
            }
        }
    }
    if (is_dir && od_cluster != nd_cluster) {
        rc = is_under(fm, nd_cluster, entry_first(src.ent.raw));
        if (rc < 0) {
            return rc;
        }
        if (rc) {
            return -EINVAL;
        }
    }
    rc = mark_dirty(fm);
    if (rc != 0) {
        return rc;
    }
    if (!dst_exists) {
        rc = prepare_name(fm, nd, nd->first, newname, nn);
        if (rc != 0) {
            return rc;
        }
    }
    m.od = od;
    m.nd = nd;
    m.src = &src;
    m.dst = dst_exists ? &dst : NULL;
    m.node = scan_node(fm, od_cluster, &src);
    m.climbs = is_dir && od_cluster != nd_cluster;
    if (od_cluster == nd_cluster && !dst_exists && src.index - src.start == nn->entries &&
        one_sector(fm, od->first, src.start, src.index, &off)) {
        rc = rename_here(fm, od, &src, m.node, off);
    } else {
        rc = rename_moves(fm, &m);
    }
    if (m.node) {
        fat_put(mnt, m.node);
    }
    return rc;
}

/** The `rename` operation, within one mount. */
static int fat_rename(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                      const char *newname)
{
    struct fat_mount *fm = fm_of(mnt);
    struct fat_node *od = olddir ? olddir : mnt->root;
    struct fat_node *nd = newdir ? newdir : mnt->root;
    int rc = names_begin(mnt, fm, od);

    if (rc != 0) {
        return rc;
    }
    return names_end(fm, nd->unlinked ? -ENOENT : rename_in(mnt, od, oldname, nd, newname));
}

/** Build in `raw` the short entry that keeps the name, and its case bits,
 * of the entry `name` and gives it the file of the entry `from`, whose node
 * `n`, when one is in memory, has its newest fields. */
static void entry_swapped(const struct fat_node *n, const uint8_t *from, const uint8_t *name,
                          uint8_t *raw)
{
    if (n) {
        entry_of(n, raw);
    } else {
        k_memcpy(raw, from, 32);
    }
    k_memcpy(raw, name, 11);
    raw[12] = name[12];
}

/* One name of an exchange: its directory's node and cluster, 0 for the
 * root, its short entry and the node in memory of its file, or NULL. */
struct fat_side {
    struct fat_node *dir;
    uint32_t cluster;
    struct fat_scan sc;
    struct fat_node *node;
};

/** Whether the side's file is a directory. */
static int side_is_dir(const struct fat_side *s)
{
    return (s->sc.ent.raw[11] & ATTR_DIRECTORY) != 0;
}

/** Whether an exchange of the names `a` and `b` would move a directory below
 * itself: -EINVAL when it would, 0 when not, or a walk's error. */
static int exchange_allowed(struct fat_mount *fm, const struct fat_side *a,
                            const struct fat_side *b)
{
    int rc = 0;

    if (a->cluster == b->cluster) {
        return 0;
    }
    if (side_is_dir(a)) {
        rc = is_under(fm, b->cluster, entry_first(a->sc.ent.raw));
    }
    if (rc == 0 && side_is_dir(b)) {
        rc = is_under(fm, a->cluster, entry_first(b->sc.ent.raw));
    }
    return rc < 0 ? rc : rc ? -EINVAL : 0;
}

/**
 * Write the exchange of `a` and `b`: each short entry keeps its name and takes
 * the other's file, and then a directory that changes parent has its `..`
 * rewritten, of which the walks are told (`vfs_seq_dir_moved`). A failure
 * leaves every entry as it was (`fat_change_write`), as Linux's
 * `vfat_rename_exchange` undoes a failed step. 0 or the first -errno.
 */
static int exchange_write(struct fat_mount *fm, const struct fat_side *a, const struct fat_side *b)
{
    int up = a->cluster != b->cluster && side_is_dir(a);
    int down = a->cluster != b->cluster && side_is_dir(b);
    struct fat_change *c = change_begin(fm);
    int rc = change_add_entry(fm, c, a->dir->first, a->sc.index);

    if (rc == 0) {
        rc = change_add_entry(fm, c, b->dir->first, b->sc.index);
    }
    if (rc == 0 && up) {
        rc = change_add_dotdot(fm, c, entry_first(a->sc.ent.raw), b->cluster);
    }
    if (rc == 0 && down) {
        rc = change_add_dotdot(fm, c, entry_first(b->sc.ent.raw), a->cluster);
    }
    if (rc != 0) {
        return rc;
    }
    entry_swapped(b->node, c->s[1].old, c->s[0].old, c->s[0].now);
    entry_swapped(a->node, c->s[0].old, c->s[1].old, c->s[1].now);
    rc = fat_change_write(c, 1);
    if (up || down) {
        vfs_seq_dir_moved();
    }
    return rc;
}

/** Move the node in memory of `from`'s file, if any, to the entry of `to`,
 * whose name it takes. Under `lock`. */
static void side_move(const struct fat_side *from, const struct fat_side *to)
{
    node_moves(from->node, to->sc.ent.raw, to->sc.ent.raw[12], to->cluster, to->sc.index);
}

/** Move the nodes of the exchanged `a` and `b` in one step, and each file's
 * watches with it. A directory keeps its number, and leaves the one of its
 * entry to the file that takes it. */
static void sides_move(struct fat_mount *fm, const struct fat_side *a, const struct fat_side *b)
{
    uint32_t flags = spin_lock_irqsave(&fm->lock);

    side_move(a, b);
    side_move(b, a);
    if (!side_is_dir(a)) {
        file_renumbered(fm, a->cluster, a->sc.index, b->cluster, b->sc.index, !side_is_dir(b));
    } else if (!side_is_dir(b)) {
        file_renumbered(fm, b->cluster, b->sc.index, a->cluster, a->sc.index, 0);
    }
    spin_unlock_irqrestore(&fm->lock, flags);
}

/** Find the name `name` in the directory `dir` for an exchange, into `s`: 0,
 * -ENOENT, or the scan's error. */
static int side_find(struct fat_mount *fm, struct fat_node *dir, const char *name,
                     struct fat_side *s)
{
    int got;

    s->dir = dir;
    s->cluster = dir_named(fm, dir->first);
    s->node = 0;
    got = dir->unlinked ? 0 : find_entry(fm, dir, dir->first, name, &s->sc);
    return got < 0 ? got : got == 0 ? -ENOENT : 0;
}

/** Exchange the names `a` and `b`, found but with no node yet, under `names`:
 * the rest of `fat_rename_flags`. */
static int exchange_sides(struct vfs_mount *mnt, struct fat_side *a, struct fat_side *b)
{
    struct fat_mount *fm = fm_of(mnt);
    int rc = exchange_allowed(fm, a, b);

    if (rc == 0) {
        rc = mark_dirty(fm);
    }
    if (rc != 0) {
        return rc;
    }
    a->node = scan_node(fm, a->cluster, &a->sc);
    b->node = scan_node(fm, b->cluster, &b->sc);
    rc = exchange_write(fm, a, b);
    if (rc == 0) {
        sides_move(fm, a, b);
    }
    if (a->node) {
        fat_put(mnt, a->node);
    }
    if (b->node) {
        fat_put(mnt, b->node);
    }
    return rc;
}

/**
 * The `rename_flags` operation: RENAME_EXCHANGE, as Linux's
 * `vfat_rename_exchange` makes it (fs/fat/namei_vfat.c in 6.12). Each name
 * keeps its entries and its place, and the two short entries swap the
 * files they describe: attributes, times, first cluster and size. A
 * directory that moves to the other parent has its `..` rewritten, and the
 * nodes in memory, held through the writes, take their new places and
 * names. Every entry is read before a byte changes, and a failed write
 * has what was changed undone in the cache and on the medium, with the nodes
 * left where they were (`exchange_write`). As on
 * Linux the two entries are two writes, so a crash between leaves both
 * naming one file for the check to find. -EINVAL for any other flag and for
 * a directory moved below itself; -ENOENT when either name is missing.
 */
static int fat_rename_flags(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                            const char *newname, uint32_t flags)
{
    struct fat_mount *fm = fm_of(mnt);
    struct fat_side a, b;
    int rc;

    if (flags != VFS_RENAME_EXCHANGE) {
        return -EINVAL;
    }
    b.cluster = 0;
    rc = names_begin(mnt, fm, olddir ? olddir : mnt->root);
    if (rc != 0) {
        return rc;
    }
    rc = side_find(fm, olddir ? olddir : mnt->root, oldname, &a);
    if (rc == 0) {
        rc = side_find(fm, newdir ? newdir : mnt->root, newname, &b);
    }
    if (rc == 0 && (a.cluster != b.cluster || a.sc.index != b.sc.index)) {
        rc = exchange_sides(mnt, &a, &b);
    }
    return names_end(fm, rc);
}

/**
 * The `prepare_unmount` operation, the clean unmount: every dirty buffer
 * written and flushed, FSInfo with an exact count, then the dirty flag
 * cleared in both places. A failure sets the flag again, so the volume stays
 * marked for the unmount that goes on.
 *
 * A mount that went read-only after a failed write is unmounted with the
 * volume as it is, marked dirty for the next mount's check, and no
 * metadata written.
 */
static int fat_prepare_unmount(struct vfs_mount *mnt)
{
    struct fat_mount *fm = fm_of(mnt);
    int rc;

    if (!fm->writable || (mnt->flags & VFS_MS_RDONLY)) {
        return 0;
    }
    rc = sync_disk(fm);
    if (rc == 0 && !fm->free_known && fm->fsinfo_sector != 0) {
        rc = count_free(fm);
    }
    if (rc == 0) {
        rc = write_fsinfo(fm);
    }
    if (rc == 0 && fm->dirty_set) {
        rc = fat_flag(fm, 0);
    }
    if (rc != 0 && fm->dirty_set) {
        fm->dirty_set = 0; /* for the next change, should the flag not go back now */
        (void)mark_dirty(fm);
    } else if (rc == 0) {
        fm->dirty_set = 0;
    }
    return rc;
}

/** The `unmount` operation: every node and the mount freed. */
static void fat_unmount(struct vfs_mount *mnt)
{
    struct fat_mount *fm = fm_of(mnt);

    refused_end(fm->dev);
    mnt->priv = 0;
    mnt->root = 0;
    mount_free(fm);
}

/** 0 when the `n` bytes at `a` and `b` are the same, else 1. */
static int k_memcmp_bytes(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            return 1;
        }
    }
    return 0;
}

/* ---- the check of a dirty volume at mount ----
 *
 * A volume whose dirty flag is set was written by something that did not
 * unmount it. Before the mount is published the directory tree is walked
 * with the bitmap of fatcommon.h, one bit for each cluster, shared by every
 * mount and used by one walk at a time. The four states this driver's own
 * order leaves behind a crash are found and three of them repaired, each
 * repair a metadata write in an order a second crash cannot make worse: a
 * surplus tail is ended at the size's last cluster and then freed, orphan
 * long-name entries are freed, and a lagging mirror is rewritten from the
 * active FAT. A lost cluster is reported and left. Anything else (a
 * cross-link, a loop, a chain outside the volume or shorter than its size,
 * an empty file with a chain, a wrong `.` or `..`, a name twice in one
 * directory) is a state this driver never leaves, and the volume is
 * mounted read-only with a record naming it.
 */

#define WALK_DEPTH       32   /* directory levels the walk and `fat_path` follow */
#define WALK_TAILS       16   /* surplus tails recorded for the repair after the walk */
#define WALK_DIR_ENTRIES 4096 /* entries compared for a duplicate name */

struct walk_state {
    struct fat_mount *fm;
    int repaired;    /* repairs written */
    uint32_t lost;   /* clusters marked used that nothing reaches */
    const char *why; /* what makes the volume bad, or NULL */
    /* Surplus tails found by the walk, freed only after the whole tree is
     * walked: a tail that a later entry's chain enters is a cross-link,
     * and freeing it first would destroy that entry's clusters. */
    int ntails;
    uint32_t tail_prev[WALK_TAILS];
    uint32_t tail_first[WALK_TAILS];
};

/** Walk the chain at `first`, marking its clusters; `expect` is the
 * clusters of a file's size, -1 for a directory. The count, or -1 with
 * `w->why` set for a bad chain, or for a chain under an empty file, whose
 * entry would still name a freed tail. A surplus tail, the one this
 * driver's extend leaves behind a crash, is walked and marked like the
 * rest and recorded for the repair that follows the walk. */
static long walk_chain(struct walk_state *w, uint32_t first, long expect)
{
    struct fat_mount *fm = w->fm;
    uint32_t c = first;
    uint32_t prev = 0;
    long count = 0;

    if (expect == 0) {
        w->why = "an empty file with a chain";
        return -1;
    }
    while (c != 0) {
        uint32_t next;
        int rc;

        if (c < 2 || c >= fm->cluster_count + 2) {
            w->why = "a chain outside the volume";
            return -1;
        }
        if (fat_walk_test_set(c)) {
            w->why = "a cluster reached twice";
            return -1;
        }
        count++;
        if (expect >= 0 && count == expect + 1) {
            if (w->ntails == WALK_TAILS) {
                w->why = "more surplus tails than the walk repairs";
                return -1;
            }
            w->tail_prev[w->ntails] = prev;
            w->tail_first[w->ntails] = c;
            w->ntails++;
        }
        rc = fat_next(fm, c, &next);
        if (rc != 0) {
            w->why = "a chain ending in a bad or free entry";
            return -1;
        }
        prev = c;
        c = next;
    }
    if (expect >= 0 && count < expect) {
        w->why = "a chain shorter than its size";
        return -1;
    }
    return count;
}

/**
 * Check the directory at `first`, whose parent is at `parent` (0 for the
 * root), from entry `*resume` on: its entries checked and its files'
 * chains walked.
 *
 * A subdirectory ends the call with 1, its first cluster in `*sub` and
 * `*resume` at the entry after it, so that `fat_check_volume` keeps the
 * stack. The end of the directory is 0, and a bad state -1 with `w->why`
 * set. Long entries with no short entry after them, as a crash in the
 * middle of a name leaves, are freed, last first. A duplicate name is
 * looked for among the first `WALK_DIR_ENTRIES` entries.
 */
static int walk_dir(struct walk_state *w, uint32_t first, uint32_t parent, uint32_t *resume,
                    uint32_t *sub)
{
    struct fat_mount *fm = w->fm;
    uint32_t i = *resume;
    uint32_t lfn_start = 0;
    int lfn_ok = 0, lfn_expect = 0, lfn_pending = 0;
    uint8_t lfn_sum = 0;

    *sub = 0;
    for (;; i++) {
        struct fat_dirent e;
        int got = dir_entry(fm, 0, first, i, &e);
        uint32_t fc;
        int is_dir;

        if (got < 0) {
            w->why = "an unreadable directory";
            return -1;
        }
        if (got == 0 || e.raw[0] == 0 || e.raw[0] == 0xE5) {
            if (lfn_pending) {
                uint32_t k;

                for (k = i; k > lfn_start; k--) {
                    if (free_entry(fm, first, k - 1) != 0) {
                        w->why = "a repair write failed";
                        return -1;
                    }
                }
                w->repaired++;
                klog(KLOG_WARN, "vfat", "check: orphan long-name entries freed");
            }
            lfn_ok = 0;
            lfn_pending = 0;
            if (got == 0 || e.raw[0] == 0) {
                *resume = i;
                return 0;
            }
            continue;
        }
        if (e.raw[11] == ATTR_LFN) {
            int seq = e.raw[0] & 0x1F;

            if (!lfn_pending) {
                lfn_start = i;
            }
            lfn_pending++;
            if (e.raw[0] & 0x40) {
                lfn_ok = seq >= 1 && (e.raw[0] & 0xA0) == 0;
                lfn_expect = seq;
                lfn_sum = e.raw[13];
            } else if (!lfn_ok || seq != lfn_expect || (e.raw[0] & 0xE0) != 0 ||
                       e.raw[13] != lfn_sum) {
                lfn_ok = 0;
            }
            if (lfn_ok) {
                lfn_expect = seq - 1;
            }
            continue;
        }
        if (e.raw[11] & ATTR_VOLUME) {
            lfn_ok = 0;
            lfn_pending = 0;
            continue;
        }
        if (lfn_pending && !(lfn_ok && lfn_expect == 0 && short_checksum(e.raw) == lfn_sum)) {
            uint32_t k;

            for (k = i; k > lfn_start; k--) {
                if (free_entry(fm, first, k - 1) != 0) {
                    w->why = "a repair write failed";
                    return -1;
                }
            }
            w->repaired++;
            klog(KLOG_WARN, "vfat", "check: orphan long-name entries freed");
        }
        lfn_ok = 0;
        lfn_pending = 0;
        fc = entry_first(e.raw);
        is_dir = (e.raw[11] & ATTR_DIRECTORY) != 0;
        if (raw_eq(e.raw, (const uint8_t *)".          ")) {
            if (fc != first) {
                w->why = "a directory whose . is not itself";
                return -1;
            }
            continue;
        }
        if (raw_eq(e.raw, (const uint8_t *)"..         ")) {
            if (fc != parent) {
                w->why = "a directory whose .. is not its parent";
                return -1;
            }
            continue;
        }
        {
            uint32_t k;

            if (i >= WALK_DIR_ENTRIES) {
                w->why = "a directory larger than the walk compares";
                return -1;
            }
            for (k = 0; k < i; k++) {
                struct fat_dirent o;

                if (dir_entry(fm, 0, first, k, &o) != 1) {
                    break;
                }
                if (o.raw[0] != 0xE5 && o.raw[11] != ATTR_LFN && !(o.raw[11] & ATTR_VOLUME) &&
                    raw_eq(o.raw, e.raw)) {
                    w->why = "a name twice in one directory";
                    return -1;
                }
            }
        }
        if (is_dir) {
            if (fc == 0) {
                w->why = "a directory with no cluster";
                return -1;
            }
            if (walk_chain(w, fc, -1) < 0) {
                return -1;
            }
            *resume = i + 1;
            *sub = fc;
            return 1;
        }
        if (fc != 0) {
            uint32_t cb = cluster_bytes(fm);
            long expect = (long)(le32(e.raw + 28) == 0 ? 0 : (le32(e.raw + 28) - 1) / cb + 1);

            if (walk_chain(w, fc, expect) < 0) {
                return -1;
            }
        } else if (le32(e.raw + 28) != 0) {
            w->why = "a size with no chain";
            return -1;
        }
    }
}

/** Rewrite the mirror from the active FAT where the two differ, 512 bytes
 * at a time: 1 when anything was rewritten, 0 when nothing differed, or a
 * negative errno. */
static int rewrite_mirror(struct fat_mount *fm)
{
    uint32_t other = fm->active_fat == 0 ? 1 : 0;
    uint64_t bytes = (uint64_t)fm->fatsz * BLOCK_SECTOR_SIZE;
    uint64_t at = 0;
    int differ = 0;

    while (at < bytes) {
        uint8_t a[512], b[512];
        uint32_t take = bytes - at < 512 ? (uint32_t)(bytes - at) : 512;
        int rc = fat_read_bytes(fm, fat_offset(fm, fm->active_fat, 0) + at, a, take);

        if (rc == 0) {
            rc = fat_read_bytes(fm, fat_offset(fm, other, 0) + at, b, take);
        }
        if (rc != 0) {
            return rc;
        }
        if (k_memcmp_bytes(a, b, take) != 0) {
            differ = 1;
            rc = fat_put_bytes(fm, fat_offset(fm, other, 0) + at, a, take, FAT_THROUGH);
            if (rc != 0) {
                return rc;
            }
        }
        at += take;
    }
    return differ;
}

/**
 * Check a volume that was not unmounted cleanly: the walk of the tree, the
 * repair of the surplus tails it found, the free and lost counts, and the
 * mirror. 0 with the volume consistent or repaired, 1 with it bad, or -ENOMEM
 * with no memory for the bitmap, each with a record.
 *
 * The surplus tails are repaired only after the walk has shown that
 * nothing else reaches them: the size's last cluster is ended first, then
 * the tail freed. A cluster the walk marked may since be free, since a
 * repair frees its tail. The free count the walk found is written to
 * FSInfo.
 */
static int fat_check_volume(struct fat_mount *fm)
{
    struct walk_state w;
    uint32_t stack_first[WALK_DEPTH], stack_parent[WALK_DEPTH], stack_resume[WALK_DEPTH];
    int depth = 0;
    int i;
    uint32_t c;

    k_memset(&w, 0, sizeof(w));
    w.fm = fm;
    if (fat_walk_acquire(fm->cluster_count) != 0) {
        klog(KLOG_WARN, "vfat", "check: no memory for the walk's %d KiB bitmap; read-only",
             (int)(fat_walk_bytes(fm->cluster_count) / 1024));
        return -ENOMEM;
    }
    klog(KLOG_INFO, "vfat", "check: the volume was not unmounted cleanly; checking");
    if (walk_chain(&w, fm->root_cluster, -1) < 0) {
        goto done;
    }
    stack_first[0] = fm->root_cluster;
    stack_parent[0] = 0;
    stack_resume[0] = 0;
    depth = 1;
    while (depth > 0) {
        uint32_t sub;
        int got = walk_dir(&w, stack_first[depth - 1], stack_parent[depth - 1],
                           &stack_resume[depth - 1], &sub);

        if (got < 0) {
            goto done;
        }
        if (got == 0) {
            depth--;
            continue;
        }
        if (depth == WALK_DEPTH) {
            w.why = "a directory tree deeper than the walk";
            goto done;
        }
        stack_first[depth] = sub;
        stack_parent[depth] =
            stack_first[depth - 1] == fm->root_cluster ? 0 : stack_first[depth - 1];
        stack_resume[depth] = 0;
        depth++;
    }
    for (i = 0; i < w.ntails; i++) {
        int rc = fat_set(fm, w.tail_prev[i], FAT_EOC_MIN);

        if (rc == 0) {
            rc = free_chain(fm, w.tail_first[i]);
        }
        if (rc != 0) {
            w.why = "a repair write failed";
            goto done;
        }
        w.repaired++;
        klog(KLOG_WARN, "vfat", "check: surplus tail freed");
    }
    {
        uint32_t freecount = 0;

        for (c = 2; c < fm->cluster_count + 2; c++) {
            uint32_t v;
            uint8_t raw[4];

            if (fat_read_bytes(fm, fat_offset(fm, fm->active_fat, c), raw, 4) != 0) {
                w.why = "an unreadable FAT";
                goto done;
            }
            v = le32(raw) & FAT_MASK;
            if (v == 0) {
                freecount++;
            } else if (v != FAT_BAD && !fat_walk_marked(c)) {
                w.lost++;
            }
        }
        fm->free_clusters = freecount;
        fm->free_known = 1;
        if (write_fsinfo(fm) != 0) {
            w.why = "a repair write failed";
            goto done;
        }
    }
    if (w.lost) {
        klog(KLOG_WARN, "vfat", "check: %d lost cluster(s) left for a host tool", (int)w.lost);
    }
    if (fm->mirrored && fm->nfats == 2) {
        int rc = rewrite_mirror(fm);

        if (rc < 0) {
            w.why = "a repair write failed";
            goto done;
        }
        if (rc == 1) {
            w.repaired++;
            klog(KLOG_WARN, "vfat", "check: the mirror FAT rewritten from the active one");
        }
    }
done:
    fat_walk_release();
    if (w.why) {
        klog(KLOG_WARN, "vfat", "check: %s; mounted read-only", w.why);
        return 1;
    }
    klog(KLOG_INFO, "vfat", "check: consistent, %d repair(s)", w.repaired);
    return 0;
}

/** Record that the volume is refused for `field` of its boot sector, and
 * return -EINVAL. */
static int refuse(const char *field)
{
    klog(KLOG_WARN, "vfat", "refused: %s", field);
    return -EINVAL;
}

/**
 * Mount the volume on `dev` into `fm`, which `fat_mount` allocated: the
 * options, the boot sector checked field by field, FSInfo, and the
 * dirty-volume check, before anything is published in `mnt`.
 *
 * FAT32 is recognised as Linux recognises it, by a zero 16-bit FAT size, a
 * nonzero 32-bit one, no root entries and version 0, whatever the cluster
 * count; the 65525 threshold is a rule for formatting. A dirty volume that
 * fails its check is mounted read-only. On failure the caller frees the
 * nodes taken.
 *
 * @return 0, -EINVAL for a refused field or option, -EIO, or -ENOMEM.
 */
static int fat_mount_on(struct fat_mount *fm, struct vfs_mount *mnt, block_device_t *dev,
                        uint32_t flags, const char *options)
{
    uint8_t bpb[512];
    uint32_t bytes_per_sector, total, fatsz16, fatsz, root_entries;
    uint32_t ext_flags, version;
    struct fat_node *root;
    int rc;

    fm->dev = dev;
    rc = fat_parse_options(options, &fm->uid, &fm->gid, &fm->umask);
    if (rc != 0) {
        return rc;
    }
    rc = fat_read_bytes(fm, 0, bpb, sizeof(bpb));
    if (rc != 0) {
        return rc;
    }
    if (bpb[510] != 0x55 || bpb[511] != 0xAA) {
        return refuse("boot-sector signature");
    }
    bytes_per_sector = le16(bpb + 11);
    fm->spc = bpb[13];
    fm->reserved = le16(bpb + 14);
    fm->nfats = bpb[16];
    root_entries = le16(bpb + 17);
    total = le16(bpb + 19);
    if (total == 0) {
        total = le32(bpb + 32);
    }
    fatsz16 = le16(bpb + 22);
    fatsz = le32(bpb + 36);
    ext_flags = le16(bpb + 40);
    version = le16(bpb + 42);
    fm->root_cluster = le32(bpb + 44);

    if (fatsz16 != 0 || fatsz == 0 || root_entries != 0 || version != 0) {
        return refuse("not a FAT32 volume");
    }
    if (bytes_per_sector != 512) {
        return refuse("sector size");
    }
    if (fm->spc == 0 || fm->spc > 64 || (fm->spc & (fm->spc - 1)) != 0) {
        return refuse("sectors per cluster");
    }
    if (fm->reserved == 0) {
        return refuse("reserved sectors");
    }
    if (fm->nfats != 1 && fm->nfats != 2) {
        return refuse("FAT count");
    }
    if (total == 0 || (uint64_t)total > dev->sector_count) {
        return refuse("total sectors");
    }
    if (fm->reserved >= total || fatsz > (total - fm->reserved) / fm->nfats) {
        return refuse("FAT regions");
    }
    fm->total = total;
    fm->fatsz = fatsz;
    fm->data_start = fm->reserved + fm->nfats * fatsz;
    fm->cluster_count = (total - fm->data_start) / fm->spc;
    if (fm->cluster_count == 0) {
        return refuse("data region");
    }
    if (fm->cluster_count > FAT_MAX_CLUSTERS) {
        return refuse("cluster count");
    }
    if ((uint64_t)fatsz * 128 < (uint64_t)fm->cluster_count + 2) {
        return refuse("FAT size");
    }
    if (fm->root_cluster < 2 || fm->root_cluster >= fm->cluster_count + 2) {
        return refuse("root cluster");
    }
    fm->active_fat = (ext_flags & 0x80) ? (ext_flags & 0xF) : 0; /* bit 7: mirroring off */
    if (fm->active_fat >= fm->nfats) {
        return refuse("active FAT");
    }
    fm->mirrored = (ext_flags & 0x80) == 0;
    fm->fsinfo_sector = le16(bpb + 48);
    if (fm->fsinfo_sector >= fm->reserved) {
        fm->fsinfo_sector = 0;
    }
    if (fm->fsinfo_sector != 0) {
        uint8_t fi[512];

        rc = fat_read_bytes(fm, (uint64_t)fm->fsinfo_sector * BLOCK_SECTOR_SIZE, fi, sizeof(fi));
        if (rc != 0 || le32(fi) != 0x41615252u || le32(fi + 484) != 0x61417272u) {
            fm->fsinfo_sector = 0;
        } else {
            uint32_t hint = le32(fi + 492);

            fm->alloc_hint = fat_hint_start(hint, fm->cluster_count);
        }
    }
    if (fm->alloc_hint < 2) {
        fm->alloc_hint = 2;
    }
    fm->writable = (flags & VFS_MS_RDONLY) == 0;
    rc = volume_dirty(fm);
    if (rc < 0) {
        return rc;
    }
    if (rc > 0 && fm->writable && fat_check_volume(fm) != 0) {
        fm->writable = 0;
        mnt->flags |= VFS_MS_RDONLY;
    } else if (rc > 0 && fm->writable) {
        fm->dirty_set = 1;
    }

    root = node_new(fm);
    if (!root) {
        return -ENOMEM;
    }
    root->is_dir = 1;
    root->first = fm->root_cluster;
    node_add(fm, root);
    mnt->priv = fm;
    mnt->root = root;
    return 0;
}

/**
 * Make the writable mount read-only, with no writer left and its namespace lock
 * held: everything written, the volume marked clean as an unmount leaves it,
 * and the disk flushed. A removed file or directory that is still held
 * prevents it, since its last put frees its clusters: -EBUSY, as on Linux
 * (`s_remove_count`, fs/namespace.c). 0, or -errno with the mount as it was.
 */
static int become_readonly(struct vfs_mount *mnt, struct fat_mount *fm)
{
    int rc = removed_held(fm) ? -EBUSY : fat_prepare_unmount(mnt);

    if (rc == 0) {
        rc = bcache_flush(fm->dev);
        if (rc != 0) {
            (void)mark_dirty(fm);
        }
    }
    if (rc == 0) {
        fm->writable = 0;
        refused_end(fm->dev);
    }
    return rc;
}

/**
 * Make the read-only mount writable, with its namespace lock held, as a mount
 * to write is made: a volume marked dirty is checked first, and stays read-only
 * when the check finds it bad, -EROFS, or has no memory, -ENOMEM. The free
 * clusters are counted anew, since a tool may have repaired the volume
 * meanwhile. The dirty flag is on the medium before the first change, as Linux
 * sets it at the remount (`fat_reconfigure`, fs/fat/inode.c). 0, or -errno with
 * the mount read-only.
 */
static int become_writable(struct fat_mount *fm)
{
    int rc = volume_dirty(fm);

    fm->free_known = 0;
    if (rc > 0) {
        rc = fat_check_volume(fm);
        rc = rc > 0 ? -EROFS : rc;
    }
    if (rc == 0) {
        rc = fat_flag(fm, 1);
    }
    if (rc == 0) {
        rc = bcache_flush(fm->dev);
    }
    if (rc == 0) {
        fm->dirty_set = 1;
        fm->writable = 1;
        refused_begin(fm->dev);
    }
    return rc;
}

/** The `remount` operation: the mount made read-only or writable, by
 * VFS_MS_RDONLY in `flags`. One that stays writable is synced, as Linux syncs a
 * file system at each remount. The options are ignored, as Linux's vfat ignores
 * them at a remount. */
static int fat_remount(struct vfs_mount *mnt, uint32_t flags, const char *options)
{
    struct fat_mount *fm = fm_of(mnt);
    int rc = 0, writes;

    (void)options;
    vfs_ns_lock(mnt);
    writes = fm->writable && !(mnt->flags & VFS_MS_RDONLY);
    if (!(flags & VFS_MS_RDONLY)) {
        rc = writes ? fat_sync(mnt) : become_writable(fm);
    } else if (writes) {
        rc = become_readonly(mnt, fm);
    }
    vfs_ns_unlock(mnt);
    return rc;
}

/** Emit the volume's ownership and permission-mask options. */
static void fat_options(const struct vfs_mount *mnt, vfs_option_emit emit, void *out)
{
    const struct fat_mount *fm = mnt->priv;

    if (fm->uid != 0) {
        emit(out, "uid", fm->uid, VFS_OPT_DEC);
    }
    if (fm->gid != 0) {
        emit(out, "gid", fm->gid, VFS_OPT_DEC);
    }
    emit(out, "fmask", fm->umask, VFS_OPT_OCT4);
    emit(out, "dmask", fm->umask, VFS_OPT_OCT4);
}

/** The `mount` operation of the type: a mount allocated from the heap and
 * `fat_mount_on`, which leaves nothing allocated when it fails. */
static int fat_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags,
                     const char *options)
{
    struct fat_mount *fm = kzalloc(sizeof(*fm));
    int rc;

    if (!fm) {
        return -ENOMEM;
    }
    fm->mnt = mnt;
    spin_lock_init(&fm->lock, "fat32");
    sleep_lock_init(&fm->names, &names_record, SLEEP_LOCK_FILE);
    rc = fat_mount_on(fm, mnt, dev, flags, options);
    if (rc != 0) {
        mount_free(fm);
    } else {
        mnt->show_options = fat_options;
        mnt->names_after_call = 1; /* a walk elsewhere does not wait for this device */
        if (fm->writable) {
            refused_begin(dev);
        }
    }
    return rc;
}

/** `fat_path` of the directory at `c`, under `names`. */
static int path_of(struct fat_mount *fm, uint32_t c, char *buf, uint32_t cap)
{
    uint32_t len = 0;
    int depth;

    buf[0] = '\0';
    for (depth = 0; c != fm->root_cluster && depth < WALK_DEPTH; depth++) {
        struct fat_scan sc;
        uint32_t parent, nl;
        int rc = dotdot_at(fm, c, &parent);

        if (rc != 0) {
            return rc;
        }
        rc = dir_entry_of(fm, parent, c, &sc);
        if (rc <= 0) {
            return rc < 0 ? rc : -ENOENT;
        }
        nl = (uint32_t)k_strlen(sc.name);
        if (len + nl + 1 >= cap) {
            return -ENAMETOOLONG;
        }
        k_memmove(buf + nl + 1, buf, len + 1);
        buf[0] = '/';
        k_memcpy(buf + 1, sc.name, nl);
        len += nl + 1;
        c = parent;
    }
    if (depth == WALK_DEPTH) {
        return -ENAMETOOLONG;
    }
    if (len == 0) {
        buf[0] = '/';
        buf[1] = '\0';
    }
    return 0;
}

/** The `path` operation: the path of a directory node in the mount, rebuilt
 * from the volume, the parent by the `..` entry and the name by the entry
 * in the parent whose first cluster is the child's, up to the root. A
 * directory descriptor's `*at` calls resolve against it, so they follow a
 * rename of the directory. -ENOENT for a directory that was removed, and
 * -ENAMETOOLONG past `cap` or `WALK_DEPTH` levels. */
static int fat_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct fat_mount *fm = fm_of(mnt);
    const struct fat_node *n = node;
    int rc;

    if (!n->is_dir) {
        return -ENOTDIR;
    }
    sleep_lock_take(&fm->names);
    rc = n->unlinked ? -ENOENT : path_of(fm, n->first, buf, cap);
    sleep_lock_give(&fm->names);
    return rc;
}

/** The `lock_write` operation: one write or truncation of the file at a time,
 * with no other lock held, since its caller may wait for a page of the
 * program's. */
static void fat_lock_write(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    sleep_lock_take(&((struct fat_node *)node)->write);
}

/** The `unlock_write` operation. */
static void fat_unlock_write(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    sleep_lock_give(&((struct fat_node *)node)->write);
}

/** The `dir_removed` of `vfs_ops`. */
static int fat_dir_removed(const void *dir)
{
    return ((const struct fat_node *)dir)->unlinked;
}

static const struct vfs_ops vfat_ops = {
    fat_lookup,
    0, /* lookup_rest */
    fat_hold,
    fat_put,
    fat_getattr,
    fat_setattr,
    fat_open,
    fat_release,
    fat_read,
    fat_write,
    fat_truncate,
    fat_fsync,
    fat_readdir,
    0, /* iterate */
    fat_create,
    fat_unlink,
    fat_mkdir,
    fat_rmdir,
    fat_rename,
    0, /* link */
    0, /* readlink */
    fat_statfs,
    fat_sync,
    fat_prepare_unmount,
    0, /* abort_unmount */
    fat_unmount,
    fat_path,
    0, /* symlink */
    0, /* mknod */
    0, /* pin: a hold keeps a node */
    0, /* unpin */
    fat_remount,
    0, /* fallocate */
    0, /* fdatasync */
    0, /* lock_node */
    0, /* unlock_node */
    0, /* shutdown */
    0, /* xattr */
    0, /* cachestat */
    fat_put_unless_last,
    0, /* readlink_cached */
    0, /* read_frames */
    0, /* handle_node */
    0, /* writeback */
    fat_lock_write,
    fat_unlock_write,
    fat_rename_flags, /* rename_flags */
    0,                /* tmpfile */
    fat_uncache,      /* uncache */
    0,                /* phase */
    0,                /* data_at */
    0,                /* check_acl */
    fat_walk_attrs,
    0, /* unlink_absent */
    0, /* flush */
    0, /* map */
    0, /* umount_begin */
    0, /* open_cut */
    0, /* create_open */
    0, /* bmap */
    0, /* node_lock */
    0, /* lookup_rcu */
    fat_hold_unless_gone,
    fat_dir_removed,
    0, /* lookup_name */
    0, /* give */
    0, /* removal_takes */
    0, /* append */
    0, /* seek_extent */
    fat_write_data,
    0, /* known_ino */
    0, /* write_range */
    0, /* data_error */
    0, /* by_number */
};

const struct vfs_type vfs_vfat_type = {"vfat", fat_mount, &vfat_ops,         0, VFS_NAMES_ASKED,
                                       0,      0,         VFS_DIRECT_SECTOR, 0, 0};
