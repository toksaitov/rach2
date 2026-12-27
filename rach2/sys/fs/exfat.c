/*
 * exfat.c: the exFAT file system, read and written through the buffer cache;
 * the contract is in exfat.h and exfat.Readme.md.
 */

#include "exfat.h"

#include "../mm/kheap.h"

#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/rcu.h"
#include "../lib/refcount.h"
#include "../lib/spinlock.h"
#include "bcache.h"
#include "fatchange.h"
#include "fatcommon.h"
#include "refused.h"
#include "../panic.h"
#include "../proc/process.h"
#include "sleeplock.h"
#include "walkseq.h"

#define EX_S_IFDIR 0040000u
#define EX_S_IFREG 0100000u

#define ATTR_READ_ONLY 0x0001u
#define ATTR_DIRECTORY 0x0010u

#define FLAG_ALLOC_POSSIBLE 0x01u
#define FLAG_NO_FAT_CHAIN   0x02u

#define EX_EOC 0xFFFFFFFFu
#define EX_BAD 0xFFFFFFF7u

/* The largest offset a 64-bit seek can hand a write; the format allows it. */
#define EX_FILE_LIMIT (((uint64_t)0x7FFFFFFFu << 32) | 0xFFFFFFFFu)

#define UPCASE_HELD 16384u /* a stored table up to this size is kept per mount */
#define UPCASE_LOW  2048u  /* code points whose mapping is kept, walked once */

/*
 * The locks of a volume, in the order they are taken, as Linux's exFAT has
 * `i_rwsem`, `s_lock` and `bitmap_lock` (fs/exfat/exfat_fs.h in 6.12):
 *
 *   a file's `write`       one write or truncation of the file at a time
 *   the mount's namespace  every change of the volume, a file's bytes, the FAT
 *     lock                 and the bitmap among them, with what the mount keeps
 *                          of these: the free count, the hint, `bitmap_walk`
 *   `names`                the sets of the directories: held by a change of
 *                          them to its end, and by a lookup, a listing and a
 *                          path, which take it without the namespace lock; with
 *                          the mount's buffers of them, `setbuf`, `setsave` and
 *                          `dir_bytes`, and the frozen directories
 *   a buffer of the cache  the bytes of one block
 *   `lock`                 a spinlock: the list of nodes, the last put, and the
 *                          fields of a node that a caller without the namespace
 *                          lock reads
 *
 * A read of a file takes `lock` alone, for its lengths and first cluster, and
 * goes again when the file was cut meanwhile (`cuts`), since the clusters it
 * read may have been another file's by then.
 */

struct ex_mount;

/* A file or directory in memory, from the heap, on its mount's list. A node on
 * the stack, with a chain and no hold, names a set's directory. */
struct ex_node {
    struct rcu_head rcu;  /* first, for `node_free` */
    struct ex_node *next; /* the mount's list of nodes in memory */
    struct ex_mount *em;
    volatile unsigned int refs; /* the holds (refcount.h); a node on the list has one */
    struct sleep_lock write;    /* `ex_lock_write` */
    int is_dir;
    uint32_t dir_cluster; /* the directory holding the set; 0 for the root */
    uint32_t index;       /* the set's file entry, an index in that directory, or a
                             number of the node's own once a file's set is gone
                             (INDEX_GONE) */
    uint32_t parent;      /* a directory's parent directory, 0 for the root */
    uint32_t first;       /* first cluster; 0 for a file with no clusters */
    uint64_t length;      /* DataLength */
    uint64_t valid;       /* ValidDataLength; bytes past it read as zeros */
    int nofat;            /* the chain is contiguous and the FAT is not read */
    uint32_t cuts;        /* the truncations that shortened the file, modulo 2^32 */
    uint16_t attr;
    uint32_t ctime, mtime, atime; /* the timestamp fields as stored */
    /* The 10 ms counts and the UTC offsets, as stored. */
    uint8_t c10, m10, coff, moff, aoff;
    int unlinked;       /* the set is gone; the clusters go at the last put */
    struct ex_node *up; /* of a directory with no set, the one it was in, held for its `..` */
    int scanned;        /* a directory read to its end and found with no unknown critical entry */
    /* Where `chain_at` last stopped: an index in the chain and its cluster,
     * a cluster of 0 for no hint. */
    uint32_t hint_index;
    uint32_t hint_cluster;
};

#define EXFAT_FROZEN 16 /* the frozen directories a mount remembers */

/* A mounted volume, from the heap, at `mnt->priv`. */
struct ex_mount {
    struct rcu_head rcu; /* first, for `node_free` */
    block_device_t *dev;
    struct vfs_mount *mnt;
    struct sleep_lock names;
    struct spinlock lock;
    uint32_t spc_shift; /* log2 of the sectors in a cluster */
    /* FatOffset, FatLength and ClusterHeapOffset in sectors, ClusterCount,
     * the root directory's first cluster, and the active FAT, 0 or 1. */
    uint32_t fat_offset, fat_length, heap_offset, clusters, root, active_fat;
    uint64_t volume_length;   /* in sectors */
    uint32_t uid, gid, umask; /* the mount's options */
    int writable;
    const char *readonly_why; /* what has the volume read only, or NULL */
    /* The allocation bitmap's first cluster and length in bytes. */
    uint32_t bitmap_first;
    uint64_t bitmap_length;
    struct ex_node bitmap_walk; /* the hints of the last walk of the bitmap's chain */
    /* The up-case table's first cluster and length in bytes. */
    uint32_t upcase_first;
    uint64_t upcase_length;
    /* 0: the stored form held here and walked; 1: uncompressed, indexed
     * through the cache; 2: compressed and larger than held, streamed
     * through the cache from its beginning for every unit. */
    int upcase_form;
    uint8_t upcase_stored[UPCASE_HELD];
    /* The mappings of the first UPCASE_LOW code points, read once at mount
     * by one walk of the table, since a name is hashed at every set a
     * lookup passes and a walk per character is the cost of that scan. */
    int upcase_low_held;
    uint16_t upcase_low[UPCASE_LOW];
    int free_known; /* `free_clusters` has been counted from the bitmap */
    uint32_t free_clusters;
    /* The cluster a first-fit search starts at. */
    uint32_t alloc_hint;
    int dirty_set; /* VolumeDirty is on the disk for this mount */
    /* The first clusters of the frozen directories, `nfrozen` of them. */
    uint32_t frozen[EXFAT_FROZEN];
    int nfrozen;
    uint8_t setbuf[256 * 32]; /* one set, other writers' up to 255 secondaries */
    /* The caller's set while a growth publishes the directory, `dir_grow`. */
    uint8_t setsave[256 * 32];
    uint8_t kept[BLOCK_SECTOR_SIZE]; /* the entries `set_publish` replaces */
    struct fat_change change;        /* the entries a change of names writes */
    struct ex_node *nodes;           /* the nodes in memory, from the heap */
    uint32_t gone;                   /* the files removed, modulo 2^32 */
    uint32_t freeing; /* the removed nodes let go of whose clusters are not free yet */
    /* The last cache block a directory entry was read from, kept so a scan
     * of a directory costs a cache get per block and not per 32 bytes; a
     * write of any byte of the block empties it. A write of a file's bytes does
     * that without `names`, and may miss a block being read: it changes no
     * directory's part of it. */
    int dir_block_held;
    uint64_t dir_block;
    uint8_t dir_bytes[BCACHE_BLOCK_BYTES];
};

/* The bit of `index` that no entry's index has: a directory is at most 256 MiB,
 * 2^23 entries. */
#define INDEX_GONE 0x80000000u

/* The records of the two kinds of lock (sleeplock.h). */
static struct sleep_lock_record write_record = SLEEP_LOCK_RECORD("exfat write");
static struct sleep_lock_record names_record = SLEEP_LOCK_RECORD("exfat names");

/** Free a node, or a mount's record, a grace period after nothing leads to it:
 * a walk may still read either (`ex_walk_attrs`). */
static void node_free(struct rcu_head *head)
{
    kfree(head);
}

/** Take `n` off the mount's list of nodes, if it is on it. Under `lock`. */
static void node_out(struct ex_mount *em, const struct ex_node *n)
{
    struct ex_node **link = &em->nodes;

    while (*link && *link != n) {
        link = &(*link)->next;
    }
    if (*link) {
        *link = n->next;
    }
}

/** Free every node of the mount and its record, with nobody on it. */
static void mount_free(struct ex_mount *em)
{
    while (em->nodes) {
        struct ex_node *n = em->nodes;

        em->nodes = n->next;
        call_rcu(&n->rcu, node_free);
    }
    call_rcu(&em->rcu, node_free);
}

/** The little-endian 16-bit field at `p`. */
static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

/** The little-endian 32-bit field at `p`. */
static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/** The little-endian 64-bit field at `p`. */
static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

/** The driver's record of mount `mnt`. */
static struct ex_mount *em_of(struct vfs_mount *mnt)
{
    return mnt->priv;
}

/** The bytes of one cluster. */
static uint32_t cluster_bytes(const struct ex_mount *em)
{
    return BLOCK_SECTOR_SIZE << em->spc_shift;
}

/** The byte offset on the device of cluster `c` of the heap. */
static uint64_t cluster_offset(const struct ex_mount *em, uint32_t c)
{
    return ((uint64_t)em->heap_offset + ((uint64_t)(c - 2) << em->spc_shift)) * BLOCK_SECTOR_SIZE;
}

/** The clusters `bytes` take, rounded up, by shift: the kernel has no 64-bit
 * division. */
static uint64_t clusters_of(const struct ex_mount *em, uint64_t bytes)
{
    uint32_t shift = 9 + em->spc_shift;

    return (bytes >> shift) + ((bytes & (((uint64_t)1 << shift) - 1)) != 0 ? 1 : 0);
}

/** Whether `c` is a cluster of the heap, 2 to ClusterCount + 1. */
static int in_heap(const struct ex_mount *em, uint32_t c)
{
    return c >= 2 && c < em->clusters + 2;
}

/* ---- the cache ---- */

/** Copy `len` bytes at byte offset `off` of the device into `dst`, through
 * the cache a block at a time; 0, or -EIO. */
static int ex_read_bytes(struct ex_mount *em, uint64_t off, void *dst, uint32_t len)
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
        b = bcache_get(em->dev, blk);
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

/** The entry of cluster `c` in the active FAT, into `*next`; 0, or -EIO. */
static int fat_next(struct ex_mount *em, uint32_t c, uint32_t *next)
{
    uint8_t raw[4];
    uint64_t off =
        ((uint64_t)em->fat_offset + (uint64_t)em->active_fat * em->fat_length) * BLOCK_SECTOR_SIZE +
        (uint64_t)c * 4;
    int rc = ex_read_bytes(em, off, raw, 4);

    if (rc != 0) {
        return rc;
    }
    *next = le32(raw);
    return 0;
}

/* Where a file's bytes are, as one moment had it: its first cluster, whether
 * its chain is contiguous, its two lengths, and its count of `cuts`. */
struct ex_reach {
    uint32_t first;
    int nofat;
    uint64_t length;
    uint64_t valid;
    uint32_t cuts;
};

/** The place of the last walk of the FAT chain of `n` into `*i` and `*c`, when
 * it is not past `index`: 0, or -EAGAIN when the file was cut since it had
 * `cuts`. */
static int hint_get(struct ex_mount *em, const struct ex_node *n, uint32_t cuts, uint32_t index,
                    uint32_t *i, uint32_t *c)
{
    uint32_t flags = spin_lock_irqsave(&em->lock);
    int rc = n->cuts == cuts ? 0 : -EAGAIN;

    if (rc == 0 && n->hint_cluster && n->hint_index <= index) {
        *c = n->hint_cluster;
        *i = n->hint_index;
    }
    spin_unlock_irqrestore(&em->lock, flags);
    return rc;
}

/** Leave the place `i`, the cluster `c`, of a walk of the chain that `n` had at
 * `cuts`, for the next. */
static void hint_set(struct ex_mount *em, struct ex_node *n, uint32_t cuts, uint32_t i, uint32_t c)
{
    uint32_t flags = spin_lock_irqsave(&em->lock);

    if (n->cuts == cuts) {
        n->hint_index = i;
        n->hint_cluster = c;
    }
    spin_unlock_irqrestore(&em->lock, flags);
}

/**
 * Cluster `index` of the chain `r` of node `n`, into `*cluster`: `r->first +
 * index` for a contiguous chain, and through the FAT otherwise, from `n`'s last
 * position when that lies at or before `index`. `n` may be NULL; for a FAT
 * chain it is given the new position. 0, -ENXIO past the chain's end, -EAGAIN
 * when the file has been cut since `r` was read, or -EIO for an index past the
 * volume's clusters, a chain that leaves the heap, a bad or free entry, or a
 * cluster that names itself. A longer loop within a file's length repeats its
 * clusters; the dirty-volume check is what finds it, as on FAT32.
 */
static int chain_from(struct ex_mount *em, struct ex_node *n, const struct ex_reach *r,
                      uint32_t index, uint32_t *cluster)
{
    uint32_t c = r->first;
    uint32_t i = 0;
    uint32_t steps = 0;

    if (index >= em->clusters) {
        return -EIO;
    }
    if (r->nofat) {
        uint64_t have = clusters_of(em, r->length);

        if (index >= have) {
            return -ENXIO;
        }
        if (!in_heap(em, r->first + index)) {
            return -EIO;
        }
        *cluster = r->first + index;
        return 0;
    }
    if (n && hint_get(em, n, r->cuts, index, &i, &c) != 0) {
        return -EAGAIN;
    }
    while (i < index) {
        uint32_t next;
        int rc = fat_next(em, c, &next);

        if (rc != 0) {
            return rc;
        }
        if (next == EX_EOC) {
            return -ENXIO;
        }
        if (next == EX_BAD || !in_heap(em, next) || next == c) {
            return -EIO;
        }
        if (++steps > em->clusters) {
            return -EIO;
        }
        c = next;
        i++;
    }
    if (n) {
        hint_set(em, n, r->cuts, index, c);
    }
    *cluster = c;
    return 0;
}

/** `chain_from` of the chain from `first`, `length` bytes long when it is
 * contiguous (`nofat`), for a caller whose locks keep the chain of `n` from
 * being cut: a directory's, the bitmap's, or a file's under the namespace
 * lock. */
static int chain_at(struct ex_mount *em, struct ex_node *n, uint32_t first, int nofat,
                    uint64_t length, uint32_t index, uint32_t *cluster)
{
    struct ex_reach r;

    r.first = first;
    r.nofat = nofat;
    r.length = length;
    r.valid = length;
    r.cuts = n ? n->cuts : 0;
    return chain_from(em, n, &r, index, cluster);
}

/* ---- the nodes in memory ---- */

/** A new node from the heap with one hold, for `node_add`, or NULL when the
 * heap has no room. */
static struct ex_node *node_new(struct ex_mount *em)
{
    struct ex_node *n = kzalloc(sizeof(*n));

    if (n) {
        n->em = em;
        n->refs = 1;
        sleep_lock_init(&n->write, &write_record, 0);
    }
    return n;
}

/** Put `n`, whose fields are set, on the mount's list. The caller holds `names`
 * from its look for a node of the same set, so that a file has one. */
static void node_add(struct ex_mount *em, struct ex_node *n)
{
    uint32_t flags = spin_lock_irqsave(&em->lock);

    n->next = em->nodes;
    em->nodes = n;
    spin_unlock_irqrestore(&em->lock, flags);
}

/** The node in memory of the directory whose first cluster is `first`, or of
 * the file whose set is entry `index` of the directory at `dir_cluster`; NULL
 * when there is none. An unlinked node is not found. Under `lock`. */
static struct ex_node *find_locked(struct ex_mount *em, int is_dir, uint32_t dir_cluster,
                                   uint32_t index, uint32_t first)
{
    struct ex_node *n;

    for (n = em->nodes; n; n = n->next) {
        if (n->is_dir == is_dir && !n->unlinked &&
            (is_dir ? n->first == first : (n->dir_cluster == dir_cluster && n->index == index))) {
            break;
        }
    }
    return n;
}

/** The node `find_locked` finds, held once more, or NULL. */
static struct ex_node *node_find(struct ex_mount *em, int is_dir, uint32_t dir_cluster,
                                 uint32_t index, uint32_t first)
{
    uint32_t flags = spin_lock_irqsave(&em->lock);
    struct ex_node *n = find_locked(em, is_dir, dir_cluster, index, first);

    if (n) {
        ref_get(&n->refs);
    }
    spin_unlock_irqrestore(&em->lock, flags);
    return n;
}

/** Tell the VFS that the file whose set was entry `index` of the directory at
 * `dir_cluster` has entry `to_index` of `to_cluster` (`vfs_ino_renumber`).
 * Under `lock`, in the hold that moves the node. */
static void file_renumbered(struct ex_mount *em, uint32_t dir_cluster, uint32_t index,
                            uint32_t to_cluster, uint32_t to_index)
{
    vfs_ino_renumber(em->mnt, fat_inode(0, 0, dir_cluster, index),
                     fat_inode(0, 0, to_cluster, to_index), 0);
}

/** Whether a node is in memory for the set that has just been retired, of a
 * directory at `first` or of a file at `index` of `dir_cluster`: 1 with the
 * node unlinked, whose last put frees the clusters, and with a directory's
 * parent `up` held by it; or 0, for the caller to free them. A file takes
 * another `index`, since its inode number would else be that of the next file
 * with the entry, and its watches and errors go with it, also with no node, so
 * that they are not that file's. Under `names`, which keeps a lookup from
 * making the node anew. */
static int node_unlinks(struct ex_mount *em, int is_dir, uint32_t dir_cluster, uint32_t index,
                        uint32_t first, struct ex_node *up)
{
    uint32_t flags = spin_lock_irqsave(&em->lock);
    struct ex_node *n = find_locked(em, is_dir, dir_cluster, index, first);
    uint32_t gone = INDEX_GONE | (em->gone & ~INDEX_GONE);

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
        em->gone++;
        file_renumbered(em, dir_cluster, index, dir_cluster, gone);
    }
    spin_unlock_irqrestore(&em->lock, flags);
    if (!n) {
        vfs_ino_forget(em->mnt, fat_inode(is_dir, first, dir_cluster, is_dir ? index : gone));
    }
    return n != 0;
}

/** The `hold` of `vfs_ops`: one more hold on `node`. */
static void ex_hold(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    ref_get(&((struct ex_node *)node)->refs);
}

/** The `hold_unless_gone` of `vfs_ops`. */
static int ex_hold_unless_gone(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return ref_get_live(&((struct ex_node *)node)->refs);
}

/** The `put_unless_last` of `vfs_ops`. */
static int ex_put_unless_last(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return ref_put_unless_last(&((struct ex_node *)node)->refs);
}

static int free_chain(struct ex_mount *em, uint32_t first, int nofat, uint64_t length);
static int write_boot_state(struct ex_mount *em, int dirty);
static int ex_check_volume(struct ex_mount *em);

/** Drop a hold on `n` and take the node off the list with the last, in one step
 * under `lock`, so that a node there is always held: whether it was the last.
 * One whose clusters are to be freed counts in `freeing` until they are
 * (`chain_freed`), so that `removed_held` misses none. */
static int node_leaves(struct ex_mount *em, struct ex_node *n)
{
    uint32_t flags = spin_lock_irqsave(&em->lock);
    int last = ref_put(&n->refs);

    if (last) {
        node_out(em, n);
        em->freeing += n->unlinked && n->first != 0;
    }
    spin_unlock_irqrestore(&em->lock, flags);
    return last;
}

/** The clusters of a node that `node_leaves` counted are free. */
static void chain_freed(struct ex_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->lock);

    em->freeing--;
    spin_unlock_irqrestore(&em->lock, flags);
}

/** Whether a removed file or directory is still held, whose last put frees its
 * clusters, or is at that. */
static int removed_held(struct ex_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->lock);
    const struct ex_node *n = em->nodes;
    int held;

    while (n && !n->unlinked) {
        n = n->next;
    }
    held = n != 0 || em->freeing != 0;
    spin_unlock_irqrestore(&em->lock, flags);
    return held;
}

/**
 * The `put` of `vfs_ops`: drop a hold on `node`, and free it with the last,
 * giving back the hold a removed directory has on its parent, which may be the
 * last of that one too. The watches and errors of an unlinked node end then,
 * before the clusters, the first of which is a directory's number, can be
 * another's.
 *
 * An unlinked node's clusters are freed at its last put, under the mount's
 * namespace lock. Its set went at the unlink, so a crash before this leaves
 * the clusters lost, for the dirty-volume check to count.
 */
static void ex_put(struct vfs_mount *mnt, void *node)
{
    struct ex_node *n = node;

    while (n && !ref_put_unless_last(&n->refs)) {
        struct ex_mount *em = n->em;
        struct ex_node *up;

        if (!node_leaves(em, n)) {
            return;
        }
        up = n->up; /* a removal could set it until the node left */
        if (n->unlinked) {
            vfs_ino_forget(mnt, fat_inode(n->is_dir, n->first, n->dir_cluster, n->index));
        }
        if (n->unlinked && n->first != 0) {
            vfs_ns_lock(mnt);
            free_chain(em, n->first, n->nofat, n->length);
            chain_freed(em);
            vfs_ns_unlock(mnt);
        }
        call_rcu(&n->rcu, node_free);
        n = up;
    }
}

/* ---- the system objects ---- */

/**
 * Copy `len` bytes at offset `off` of a system object into `dst`: the
 * allocation bitmap or the up-case table, from cluster `first`, whose
 * clusters the FAT chains, since their entries have no flags and so no
 * NoFatChain. `walk` keeps the position in the chain between calls, or is
 * NULL. 0, or -EIO.
 */
static int object_read(struct ex_mount *em, uint32_t first, struct ex_node *walk, uint64_t off,
                       void *dst, uint32_t len)
{
    uint8_t *out = dst;
    uint32_t cbytes = cluster_bytes(em);

    while (len > 0) {
        uint32_t in = (uint32_t)(off & (cbytes - 1));
        uint32_t take = cbytes - in;
        uint32_t c;
        int rc;

        if (take > len) {
            take = len;
        }
        rc = chain_at(em, walk, first, 0, 0, (uint32_t)(off >> (9 + em->spc_shift)), &c);
        if (rc != 0) {
            return rc == -ENXIO ? -EIO : rc;
        }
        rc = ex_read_bytes(em, cluster_offset(em, c) + in, out, take);
        if (rc != 0) {
            return rc;
        }
        out += take;
        off += take;
        len -= take;
    }
    return 0;
}

/* ---- the up-case table ---- */

/* A reader of the stored up-case table, a unit at a time, from the mount's
 * held copy or through the cache, a chunk of 512 bytes at a time. */
struct upcase_reader {
    struct ex_mount *em;
    uint64_t at; /* the chunk's offset in the table */
    uint32_t have, pos;
    uint8_t chunk[512];
};

/** The next unit of the stored table, into `*w`: 1 with a unit, 0 at the
 * table's end, or -EIO. */
static int upcase_next(struct upcase_reader *r, uint16_t *w)
{
    if (r->pos + 2 > r->have) {
        uint64_t next = r->at + r->have;
        uint32_t take;

        if (next + 2 > r->em->upcase_length) {
            return 0;
        }
        take = r->em->upcase_length - next < sizeof(r->chunk)
                   ? (uint32_t)(r->em->upcase_length - next)
                   : (uint32_t)sizeof(r->chunk);
        if (r->em->upcase_form == 0) {
            k_memcpy(r->chunk, r->em->upcase_stored + next, take);
        } else {
            int rc = object_read(r->em, r->em->upcase_first, 0, next, r->chunk, take);

            if (rc != 0) {
                return rc;
            }
        }
        r->at = next;
        r->have = take;
        r->pos = 0;
    }
    *w = le16(r->chunk + r->pos);
    r->pos += 2;
    return 1;
}

/**
 * The mapping of `unit`, into `*out`, by a walk of the stored table from its
 * start: a 0xFFFF followed by a count is that many identity mappings, and
 * any other unit maps the next code point. A unit the table does not reach,
 * which the check at mount excludes, maps to itself, as does one whose part
 * of the table cannot be read. Always 0.
 */
static int upcase_walk(struct ex_mount *em, uint16_t unit, uint16_t *out)
{
    struct upcase_reader r;
    uint32_t u = 0;

    k_memset(&r, 0, sizeof(r));
    r.em = em;
    for (;;) {
        uint16_t w;
        int rc = upcase_next(&r, &w);

        if (rc <= 0) {
            break;
        }
        if (w == 0xFFFF) {
            uint16_t run;

            rc = upcase_next(&r, &run);
            if (rc <= 0) {
                break;
            }
            if (unit < u + run) {
                *out = unit;
                return 0;
            }
            u += run;
        } else {
            if (u == unit) {
                *out = w;
                return 0;
            }
            u++;
        }
    }
    *out = unit;
    return 0;
}

/**
 * Read the mappings of the code points below `UPCASE_LOW` into the mount's
 * record, by one walk of the stored table from its start, and mark them
 * held. A table that ends before them maps the rest to themselves, and in
 * the uncompressed form a 0xFFFF is a mapping and not a run. 0, or -EIO.
 */
static int upcase_fill_low(struct ex_mount *em)
{
    struct upcase_reader r;
    uint32_t u = 0;

    k_memset(&r, 0, sizeof(r));
    r.em = em;
    while (u < UPCASE_LOW) {
        uint16_t w;
        int rc = upcase_next(&r, &w);

        if (rc < 0) {
            return rc;
        }
        if (rc == 0) {
            break;
        }
        if (w == 0xFFFF && em->upcase_form != 1) {
            uint16_t run;

            rc = upcase_next(&r, &run);
            if (rc < 0) {
                return rc;
            }
            if (rc == 0) {
                break;
            }
            while (run-- > 0 && u < UPCASE_LOW) {
                em->upcase_low[u] = (uint16_t)u;
                u++;
            }
        } else {
            em->upcase_low[u] = w;
            u++;
        }
    }
    while (u < UPCASE_LOW) {
        em->upcase_low[u] = (uint16_t)u;
        u++;
    }
    em->upcase_low_held = 1;
    return 0;
}

/**
 * The up-case mapping of `unit` in the volume's table, into `*out`: from the
 * mappings held since the mount below `UPCASE_LOW`, by index into an
 * uncompressed table, or by a walk of a compressed one. 0, or -EIO.
 */
static int ex_upcase(struct ex_mount *em, uint16_t unit, uint16_t *out)
{
    if (em->upcase_low_held && unit < UPCASE_LOW) {
        *out = em->upcase_low[unit];
        return 0;
    }
    if (em->upcase_form == 1) {
        uint8_t raw[2];
        int rc = object_read(em, em->upcase_first, 0, (uint64_t)unit * 2, raw, 2);

        if (rc != 0) {
            return rc;
        }
        *out = le16(raw);
        return 0;
    }
    return upcase_walk(em, unit, out);
}

/** The NameHash of the `n` units at `units`, each up-cased, into `*hash`, as
 * the specification computes it; 0, or -EIO. */
static int name_hash(struct ex_mount *em, const uint16_t *units, uint32_t n, uint16_t *hash)
{
    uint16_t sum = 0;
    uint32_t i;

    for (i = 0; i < n; i++) {
        uint16_t u;
        int rc = ex_upcase(em, units[i], &u);

        if (rc != 0) {
            return rc;
        }
        sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + (u & 0xFF));
        sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + (u >> 8));
    }
    *hash = sum;
    return 0;
}

/* ---- directories and sets ---- */

/**
 * Entry `index` of directory `d`, 32 bytes into `raw`, read through the
 * directory's chain from the mount's copy of the entry's cache block, which
 * a scan reads once per block. 1 with `raw` filled, 0 past the chain's end
 * or for a directory with no cluster, or -EIO.
 */
static int dir_entry(struct ex_mount *em, struct ex_node *d, uint32_t index, uint8_t *raw)
{
    uint32_t per = cluster_bytes(em) / 32;
    uint32_t c;
    uint64_t off, blk;
    int rc;

    if (d->first == 0) {
        return 0;
    }
    rc = chain_at(em, d, d->first, d->nofat, d->length, index / per, &c);
    if (rc == -ENXIO) {
        return 0;
    }
    if (rc != 0) {
        return rc;
    }
    off = cluster_offset(em, c) + (uint64_t)(index % per) * 32;
    blk = off / BCACHE_BLOCK_BYTES;
    if (!em->dir_block_held || em->dir_block != blk) {
        struct bbuf *b = bcache_get(em->dev, blk);

        if (!b) {
            return -EIO;
        }
        k_memcpy(em->dir_bytes, b->data, b->bytes);
        bcache_release(b);
        em->dir_block = blk;
        em->dir_block_held = 1;
    }
    k_memcpy(raw, em->dir_bytes + off % BCACHE_BLOCK_BYTES, 32);
    return 1;
}

/*
 * One entry set as `set_read` reads it: its file and stream entries, the
 * `count` units of its name, and, for a set passed over, why, with
 * `checksum_only` when the set checksum is its one fault.
 */
struct ex_set {
    uint32_t index;   /* of the file entry */
    uint32_t entries; /* the whole set */
    const char *why;  /* why the set was passed over, or NULL */
    int checksum_only;
    uint8_t file[32];
    uint8_t stream[32];
    uint16_t units[255];
    uint32_t count;
};

/** The SetChecksum of the `count` entries at `entries`, over every byte but
 * the file entry's own checksum field, bytes 2 and 3. */
static uint16_t set_checksum(const uint8_t *entries, uint32_t count)
{
    uint16_t sum = 0;
    uint32_t i;

    for (i = 0; i < count * 32; i++) {
        if (i == 2 || i == 3) {
            continue;
        }
        sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + entries[i]);
    }
    return sum;
}

/**
 * Read the set of directory `d` whose file entry is entry `index`, already
 * read into `raw`, and check its invariants.
 *
 * Returns 1 with `set` filled when every invariant holds; 0 when the set is
 * passed over, with `set->why` naming the first fault and the record
 * `exfat: set skipped: WHY`, and `set->checksum_only` when the checksum is
 * the only one, which is what a stop inside a straddling change leaves and
 * the dirty-volume check repairs; or -EIO. A set passed over with a stream
 * still has its file and stream entries and its name in `set`. The set is
 * streamed entry by entry, so a set with the format's 255 secondaries costs
 * no more memory than one with two.
 */
static int set_read(struct ex_mount *em, struct ex_node *d, uint32_t index, const uint8_t *raw,
                    struct ex_set *set)
{
    uint32_t secondaries = raw[1];
    uint32_t k, got = 0, names = 0, nlen = 0, want_names = 0;
    uint16_t sum = 0, stored_sum = le16(raw + 2);
    uint8_t stream[32];
    uint16_t hash;
    const char *why = 0;
    int have_stream = 0;
    int rc;

    set->why = 0;
    set->checksum_only = 0;
    set->index = index;
    set->entries = secondaries + 1;
    set->count = 0;
    if (secondaries < 2) {
        why = "SecondaryCount";
    }
    for (k = 0; k <= secondaries && !why; k++) {
        uint8_t e[32];
        uint32_t b;

        if (k == 0) {
            k_memcpy(e, raw, 32);
        } else {
            rc = dir_entry(em, d, index + k, e);
            if (rc < 0) {
                return rc;
            }
            if (rc == 0) {
                why = "a set past the directory's end";
                break;
            }
        }
        for (b = 0; b < 32; b++) {
            if (k == 0 && (b == 2 || b == 3)) {
                continue;
            }
            sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + e[b]);
        }
        if (k == 0) {
            continue;
        }
        /* Every entry of a set after its primary is an in-use secondary. */
        if ((e[0] & 0xC0) != 0xC0) {
            why = "an entry of the set that is not an in-use secondary";
            break;
        }
        if (k == 1) {
            if (e[0] != 0xC0) {
                why = "no stream extension second";
                break;
            }
            k_memcpy(stream, e, 32);
            have_stream = 1;
            nlen = e[3];
            want_names = (nlen + 14) / 15;
            if (nlen == 0 || nlen > FAT_NAME_UNITS) {
                why = "NameLength";
                break;
            }
            if (e[1] & 0xFC) {
                why = "reserved GeneralSecondaryFlags bits";
                break;
            }
            continue;
        }
        /* ceil(NameLength / 15) name entries, then benign secondaries. */
        if (names < want_names) {
            uint32_t m;

            if (e[0] != 0xC1) {
                why = "name entries not consecutive after the stream";
                break;
            }
            names++;
            for (m = 0; m < 15; m++) {
                uint16_t u = le16(e + 2 + m * 2);

                if (got < nlen) {
                    set->units[got++] = u;
                } else if (u != 0) {
                    why = "units past NameLength";
                    break;
                }
            }
        } else if (!(e[0] & 0x20)) {
            why = "a critical secondary after the name";
            break;
        }
    }
    if (!why && (!have_stream || got != nlen)) {
        why = "NameLength";
    }
    if (!why) {
        uint64_t length = le64(stream + 24), valid = le64(stream + 8);
        uint32_t first = le32(stream + 20);

        if (valid > length) {
            why = "ValidDataLength past DataLength";
        } else if ((le16(raw + 4) & ATTR_DIRECTORY) && (valid != length || length > 0x10000000u)) {
            why = "a directory's lengths"; /* equal, and at most 256 MiB */
        } else if ((stream[1] & FLAG_NO_FAT_CHAIN) && length == 0) {
            why = "NoFatChain with no length";
        } else if (!(stream[1] & FLAG_ALLOC_POSSIBLE)) {
            why = "AllocationPossible clear";
        } else if (length != 0 && !in_heap(em, first)) {
            why = "a first cluster outside the heap";
        } else if (length == 0 && first != 0) {
            why = "a cluster with no length";
        } else if ((stream[1] & FLAG_NO_FAT_CHAIN) && length != 0 &&
                   (uint64_t)first - 2 + clusters_of(em, length) > em->clusters) {
            why = "a contiguous run past the heap";
        }
        if (!why) {
            rc = name_hash(em, set->units, nlen, &hash);
            if (rc != 0) {
                return rc;
            }
            if (hash != le16(stream + 4)) {
                why = "the name hash";
            }
        }
    }
    if (!why && sum != stored_sum) {
        why = "the set checksum";
        set->checksum_only = 1;
    }
    if (have_stream) {
        k_memcpy(set->file, raw, 32);
        k_memcpy(set->stream, stream, 32);
        set->count = nlen;
    }
    if (!why) {
        return 1;
    }
    set->why = why;
    klog(KLOG_WARN, "exfat", "set skipped: %s (entry %d of directory cluster %d)", why, (int)index,
         (int)d->first);
    return 0;
}

/**
 * The next valid set of `d` at or after entry `*cursor`: 1 with the set and
 * the cursor past it, 0 at the directory's end, or -EIO. Entries not in
 * use, primaries other than a file entry, and a set that fails its
 * invariants are passed over, the last as one unit, so that nothing inside
 * it is read as a primary entry of its own; a set is not split across a
 * call.
 */
static int dir_scan(struct ex_mount *em, struct ex_node *d, uint32_t *cursor, struct ex_set *set)
{
    for (;;) {
        uint8_t raw[32];
        int rc = dir_entry(em, d, *cursor, raw);

        if (rc <= 0) {
            return rc;
        }
        if (raw[0] == 0x00) {
            return 0;
        }
        if (raw[0] != 0x85) {
            (*cursor)++;
            continue;
        }
        rc = set_read(em, d, *cursor, raw, set);
        if (rc < 0) {
            return rc;
        }
        if (rc == 0) {
            *cursor += raw[1] >= 2 ? (uint32_t)raw[1] + 1 : 1;
            continue;
        }
        *cursor += set->entries;
        return 1;
    }
}

/**
 * The node, held, of set `set` of directory `d`: the one in memory, or a new
 * one filled from the set's file and stream entries, whose parent is `d`.
 * NULL when the heap has no room.
 */
static struct ex_node *node_for(struct ex_mount *em, struct ex_node *d, const struct ex_set *set)
{
    const uint8_t *st = set->stream;
    int is_dir = (le16(set->file + 4) & ATTR_DIRECTORY) != 0;
    uint32_t first = le32(st + 20);
    uint32_t dir_cluster = d->first == em->root ? 0 : d->first;
    struct ex_node *n = node_find(em, is_dir, dir_cluster, set->index, first);

    if (n) {
        return n;
    }
    n = node_new(em);
    if (!n) {
        return 0;
    }
    n->is_dir = is_dir;
    n->dir_cluster = dir_cluster;
    n->index = set->index;
    n->parent = dir_cluster;
    n->first = first;
    n->length = le64(st + 24);
    n->valid = le64(st + 8);
    n->nofat = (st[1] & FLAG_NO_FAT_CHAIN) != 0;
    n->attr = le16(set->file + 4);
    n->ctime = le32(set->file + 8);
    n->mtime = le32(set->file + 12);
    n->atime = le32(set->file + 16);
    n->c10 = set->file[20];
    n->m10 = set->file[21];
    n->coff = set->file[22];
    n->moff = set->file[23];
    n->aoff = set->file[24];
    node_add(em, n);
    return n;
}

/* ---- the operations ---- */

/**
 * Find the directory whose first cluster is `first` by a walk of the tree
 * from `root`, for a parent whose node has been put, and give its node back
 * held in `*out`. The walk descends at most 32 levels. 0, -ENOENT when no
 * directory it reaches has that cluster, -ENOMEM, or -EIO.
 */
static int find_dir(struct ex_mount *em, struct ex_node *root, uint32_t first, struct ex_node **out)
{
    uint32_t stack_first[32], stack_cursor[32];
    uint64_t stack_length[32];
    uint8_t stack_nofat[32];
    int depth = 1;

    stack_first[0] = root->first;
    stack_cursor[0] = 0;
    stack_length[0] = 0;
    stack_nofat[0] = 0;
    while (depth > 0) {
        struct ex_node d;
        struct ex_set set;
        int rc;

        k_memset(&d, 0, sizeof(d));
        d.is_dir = 1;
        d.first = stack_first[depth - 1];
        d.length = stack_length[depth - 1];
        d.nofat = stack_nofat[depth - 1];
        rc = dir_scan(em, &d, &stack_cursor[depth - 1], &set);
        if (rc < 0) {
            return rc;
        }
        if (rc == 0) {
            depth--;
            continue;
        }
        if (le16(set.file + 4) & ATTR_DIRECTORY) {
            uint32_t sub = le32(set.stream + 20);

            if (sub == first) {
                struct ex_node *n = node_for(em, &d, &set);

                if (!n) {
                    return -ENOMEM;
                }
                *out = n;
                return 0;
            }
            if (depth < 32 && sub != 0) {
                stack_first[depth] = sub;
                stack_cursor[depth] = 0;
                stack_length[depth] = le64(set.stream + 24);
                stack_nofat[depth] = (set.stream[1] & FLAG_NO_FAT_CHAIN) != 0;
                depth++;
            }
        }
    }
    return -ENOENT;
}

/** Whether the `n` units at `a` and at `b` up-case alike, into `*same`; 0,
 * or -EIO. */
static int units_match(struct ex_mount *em, const uint16_t *a, const uint16_t *b, uint32_t n,
                       int *same)
{
    uint32_t i;

    for (i = 0; i < n; i++) {
        uint16_t ua = 0, ub = 0;
        int rc = ex_upcase(em, a[i], &ua);

        if (rc == 0) {
            rc = ex_upcase(em, b[i], &ub);
        }
        if (rc != 0) {
            return rc;
        }
        if (ua != ub) {
            *same = 0;
            return 0;
        }
    }
    *same = 1;
    return 0;
}

/** The directory `d` is in, held, into `*node`, by what its node remembers, or
 * by `find_dir` when that one's node is gone from memory: the root for the root
 * itself. 0, -ENOENT, -ENOMEM, or -EIO. Under `names`. */
static int lookup_up(struct ex_mount *em, struct ex_node *d, void **node)
{
    struct ex_node *up = d->up;
    int rc = 0;

    if (!up && (d->first == em->root || d->parent == 0)) {
        up = em->mnt->root;
    }
    if (up) {
        ref_get(&up->refs);
    } else {
        up = node_find(em, 1, 0, 0, d->parent);
    }
    if (!up) {
        rc = find_dir(em, em->mnt->root, d->parent, &up);
    }
    if (rc == 0) {
        *node = up;
    }
    return rc;
}

static int find_set(struct ex_mount *em, struct ex_node *d, const char *name, struct ex_set *set);

/** `ex_lookup` of a name that is neither `.` nor `..`, under `names`. */
static int lookup_name(struct ex_mount *em, struct ex_node *d, const char *name, void **node)
{
    struct ex_set set;
    int rc = d->unlinked ? 0 : find_set(em, d, name, &set);

    if (rc <= 0) {
        return rc < 0 ? rc : -ENOENT;
    }
    *node = node_for(em, d, &set);
    if (!*node) {
        klog(KLOG_WARN, "exfat", "lookup: kernel heap allocation failed");
        return -ENOMEM;
    }
    return 0;
}

/**
 * The `lookup` of `vfs_ops`: `name` in directory `dir`, the root for NULL.
 *
 * exFAT directories have no `.` and `..` entries: `.` is `dir` itself, and
 * `..` is the directory this one was found in, or was in when it was removed
 * (`lookup_up`). Any other name is `find_set`'s; a name FAT cannot store, and
 * any in a removed directory, is -ENOENT. 0 with the node held, -ENOENT,
 * -ENAMETOOLONG, -ENOMEM, or -EIO.
 */
static int ex_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    struct ex_mount *em = em_of(mnt);
    struct ex_node *d = dir ? dir : mnt->root;
    int rc;

    if (name[0] == '.' && name[1] == '\0') {
        ref_get(&d->refs);
        *node = d;
        return 0;
    }
    sleep_lock_take(&em->names);
    if (name[0] == '.' && name[1] == '.' && name[2] == '\0') {
        rc = lookup_up(em, d, node);
    } else {
        rc = lookup_name(em, d, name, node);
    }
    sleep_lock_give(&em->names);
    return rc;
}

/**
 * The epoch second of an exFAT timestamp `ts`, with the nanoseconds of its
 * 10 ms count `inc` in `*nsec`: the same bit fields as a DOS date and time,
 * the 10 ms count, which past 199 counts as 0, and the UTC offset `off` when
 * its valid bit is set; without one the field is reported as if it were UTC.
 */
static int64_t ex_epoch(uint32_t ts, uint8_t inc, uint8_t off, int64_t *nsec)
{
    int64_t sec = fat_epoch((uint16_t)(ts >> 16), (uint16_t)(ts & 0xFFFF));
    uint32_t tenth = inc > 199 ? 0 : inc;

    sec += tenth / 100;
    *nsec = (int64_t)(tenth % 100) * 10000000;
    if (off & 0x80) {
        int units = off & 0x7F;

        if (units >= 64) {
            units -= 128; /* a signed seven-bit count of quarter hours */
        }
        sec -= (int64_t)units * 15 * 60;
    }
    return sec;
}

/** The mode of `n`: 0777 less the mount's umask, without the write bits for the
 * read-only attribute. */
static uint32_t node_mode(const struct ex_node *n)
{
    uint32_t mode = (n->is_dir ? EX_S_IFDIR : EX_S_IFREG) | (0777u & ~n->em->umask);

    return (n->attr & ATTR_READ_ONLY) ? mode & ~0222u : mode;
}

/**
 * The `getattr` of `vfs_ops`: the mode from the mount's umask and the
 * read-only attribute, the mount's owner, one link, DataLength as the size,
 * the inode number of `fat_inode`, and the three times, the access time
 * without a 10 ms count. The entry's creation time is the change time too, and
 * the time the file was made unless its date is 0, as the root has it. Always
 * 0.
 */
static int ex_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    struct ex_mount *em = em_of(mnt);
    const struct ex_node *n = node;
    uint32_t flags;

    k_memset(st, 0, sizeof(*st));
    st->uid = em->uid;
    st->gid = em->gid;
    st->nlink = n->unlinked ? 0 : 1;
    flags = spin_lock_irqsave(&em->lock);
    st->mode = node_mode(n);
    st->size = n->length;
    st->ino = fat_inode(n->is_dir, n->first, n->dir_cluster, n->index);
    st->mtime_sec = ex_epoch(n->mtime, n->m10, n->moff, &st->mtime_nsec);
    st->ctime_sec = ex_epoch(n->ctime, n->c10, n->coff, &st->ctime_nsec);
    st->btime_sec = st->ctime_sec;
    st->btime_nsec = st->ctime_nsec;
    st->btime_known = (n->ctime >> 16) != 0;
    st->atime_sec = ex_epoch(n->atime, 0, n->aoff, &st->atime_nsec);
    spin_unlock_irqrestore(&em->lock, flags);
    return 0;
}

/** The `walk_attrs` of `vfs_ops`: the mode follows from one field. */
static void ex_walk_attrs(void *node, struct vfs_stat *st)
{
    const struct ex_node *n = node;

    st->mode = node_mode(n);
    st->uid = n->em->uid;
    st->gid = n->em->gid;
    st->flags = 0;
    st->flags_known = 0;
}

/** The `open` of `vfs_ops`: the handle is the node, held once more; `flags`
 * is not read. Always 0. */
static int ex_open(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    (void)flags;
    ex_hold(mnt, node);
    *handle = node;
    return 0;
}

/** The `release` of `vfs_ops`: the hold `ex_open` took is put. */
static void ex_release(struct vfs_mount *mnt, void *handle)
{
    ex_put(mnt, handle);
}

/** What `n` has now, into `r`. */
static void node_reach(const struct ex_node *n, struct ex_reach *r)
{
    uint32_t flags = spin_lock_irqsave(&n->em->lock);

    r->first = n->first;
    r->nofat = n->nofat;
    r->length = n->length;
    r->valid = n->valid;
    r->cuts = n->cuts;
    spin_unlock_irqrestore(&n->em->lock, flags);
}

/** Read up to `count` bytes at `offset` of the file `n`, which reaches as far
 * as `r` says, into `out`: the bytes read, 0 at the end, or a negative errno
 * when nothing was. What it leaves in `out` is the file's only when the file
 * was not cut meanwhile (`ex_read`). */
static int32_t read_reach(struct ex_mount *em, struct ex_node *n, const struct ex_reach *r,
                          uint8_t *out, uint32_t count, uint64_t offset)
{
    uint32_t cbytes = cluster_bytes(em);
    uint32_t done = 0;

    if (offset >= r->length) {
        return 0;
    }
    if (count > r->length - offset) {
        count = (uint32_t)(r->length - offset);
    }
    while (done < count) {
        uint64_t at = offset + done;
        uint32_t in = (uint32_t)(at & (cbytes - 1));
        uint32_t take = cbytes - in;
        uint32_t c;
        int rc;

        if (take > count - done) {
            take = count - done;
        }
        if (at >= r->valid) {
            k_memset(out + done, 0, take);
            done += take;
            continue;
        }
        if (at + take > r->valid) {
            take = (uint32_t)(r->valid - at);
        }
        rc = chain_from(em, n, r, (uint32_t)(at >> (9 + em->spc_shift)), &c);
        if (rc != 0) {
            return done ? (int32_t)done : -EIO;
        }
        rc = ex_read_bytes(em, cluster_offset(em, c) + in, out + done, take);
        if (rc != 0) {
            return done ? (int32_t)done : rc;
        }
        done += take;
    }
    return (int32_t)done;
}

/**
 * The `read` of `vfs_ops`: up to `count` bytes at `offset`, ending at
 * DataLength. Bytes within ValidDataLength come from the chain; bytes past
 * it read as zeros, whatever the disk has, which is what the specification
 * says of a file whose tail was never written. Returns the bytes read, the
 * count read before a fault of the chain or the device, -EIO when nothing
 * was, or -EISDIR.
 *
 * It keeps no truncation waiting: a file that was cut while it was read is read
 * again from what is left of it, since a cluster the cut freed may have had
 * another file's bytes by the time it was copied. Linux's truncation waits for
 * the pages under read instead (`truncate_pagecache`, before
 * `__exfat_truncate`).
 */
static int32_t ex_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count,
                       uint64_t offset)
{
    struct ex_mount *em = em_of(mnt);
    struct ex_node *n = handle;
    struct ex_reach r;
    int32_t got;

    if (n->is_dir) {
        return -EISDIR;
    }
    do {
        node_reach(n, &r);
        got = read_reach(em, n, &r, buf, count, offset);
    } while (*(const volatile uint32_t *)&n->cuts != r.cuts);
    return got;
}

/**
 * The `uncache` of `vfs_ops`: drop from the buffer cache the clean blocks of
 * bytes [`offset`, `offset` + `len`) of the regular file `handle` within
 * its ValidDataLength, after an O_DIRECT read or write, so that the file's
 * data stays in memory no longer than the call, as Linux's exFAT reads and
 * writes O_DIRECT around the page cache (`exfat_direct_IO`). A block that is
 * dirty or held stays, and so does one that also holds another file or the
 * FAT, which a later read brings back. A chain that ends early, or that a
 * truncation cuts meanwhile, leaves the rest cached.
 */
static void ex_uncache(struct vfs_mount *mnt, void *handle, uint64_t offset, uint64_t len)
{
    struct ex_mount *em = em_of(mnt);
    struct ex_node *n = handle;
    uint32_t cbytes = cluster_bytes(em);
    uint64_t at, end, blk, first;
    struct ex_reach r;

    if (n->is_dir || len == 0) {
        return;
    }
    node_reach(n, &r);
    end = len > r.valid || offset > r.valid - len ? r.valid : offset + len;
    for (at = offset; at < end;) {
        uint32_t in = (uint32_t)(at & (cbytes - 1));
        uint32_t take = cbytes - in;
        uint32_t c;

        if (take > end - at) {
            take = (uint32_t)(end - at);
        }
        if (chain_from(em, n, &r, (uint32_t)(at >> (9 + em->spc_shift)), &c) != 0) {
            break;
        }
        first = cluster_offset(em, c) + in;
        for (blk = first / BCACHE_BLOCK_BYTES; blk * BCACHE_BLOCK_BYTES < first + take; blk++) {
            bcache_forget(em->dev, blk);
        }
        at += take;
    }
}

/**
 * The `readdir` of `vfs_ops`: the next set of directory `handle` at
 * `*cursor`, an entry index, with its name in UTF-8. A name whose UTF-8 form
 * does not fit the kernel's component is listed by its first 60 units,
 * without splitting a surrogate pair, and cannot be reached by a path; a
 * name that cannot be converted is listed as `?`. 1 with `ent` filled, 0 at
 * the end, -ENOTDIR, -ENOENT for a directory that was removed, or -EIO.
 */
static int ex_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor, struct vfs_dirent *ent)
{
    struct ex_mount *em = em_of(mnt);
    struct ex_node *d = handle;
    struct ex_set set;
    int rc;

    if (!d->is_dir) {
        return -ENOTDIR;
    }
    sleep_lock_take(&em->names);
    rc = d->unlinked ? -ENOENT : dir_scan(em, d, cursor, &set);
    sleep_lock_give(&em->names);
    if (rc <= 0) {
        return rc;
    }
    rc = fat_units_utf8(set.units, set.count, ent->name, sizeof(ent->name));
    if (rc == -ENAMETOOLONG) {
        uint32_t keep = 60;

        if (set.units[keep - 1] >= 0xD800 && set.units[keep - 1] < 0xDC00) {
            keep--;
        }
        rc = fat_units_utf8(set.units, keep, ent->name, sizeof(ent->name));
    }
    if (rc != 0) {
        k_strncpy(ent->name, "?", sizeof(ent->name));
        ent->name[sizeof(ent->name) - 1] = '\0';
    }
    ent->is_dir = (le16(set.file + 4) & ATTR_DIRECTORY) != 0;
    ent->type = ent->is_dir ? VFS_DT_DIR : VFS_DT_REG;
    ent->ino = fat_inode(ent->is_dir, le32(set.stream + 20), d->first == em->root ? 0 : d->first,
                         set.index);
    return 1;
}

/** Count the allocation bitmap's clear bits into `free_clusters` and mark
 * the count known; 0, or -EIO. Under the namespace lock, as allocation and
 * freeing, which keep the count from then on. */
K_NOINLINE static int count_free(struct ex_mount *em)
{
    uint32_t c = 0, free_count = 0;

    while (c < em->clusters) {
        uint8_t raw[512];
        uint32_t take = (em->clusters - c + 7) / 8;
        uint32_t i;
        int rc;

        if (take > sizeof(raw)) {
            take = sizeof(raw);
        }
        rc = object_read(em, em->bitmap_first, &em->bitmap_walk, c / 8, raw, take);
        if (rc != 0) {
            return rc;
        }
        for (i = 0; i < take * 8 && c < em->clusters; i++, c++) {
            if (!(raw[i / 8] & (1u << (i % 8)))) {
                free_count++;
            }
        }
    }
    em->free_clusters = free_count;
    k_barrier(); /* `ex_statfs` reads the two without a lock */
    em->free_known = 1;
    return 0;
}

/** The `statfs` of `vfs_ops`: clusters as the blocks, and the free count,
 * counted from the bitmap at the first call that needs it; 0, or -EIO. */
static int ex_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    struct ex_mount *em = em_of(mnt);

    if (!*(volatile int *)&em->free_known) {
        int rc;

        vfs_ns_lock(mnt);
        rc = em->free_known ? 0 : count_free(em);
        vfs_ns_unlock(mnt);
        if (rc != 0) {
            return rc;
        }
    }
    k_barrier();
    st->magic = 0x2011BAB0u; /* EXFAT_SUPER_MAGIC, what Linux reports */
    st->bsize = cluster_bytes(em);
    st->blocks = em->clusters;
    st->bfree = em->free_clusters;
    st->namelen = VFS_NAME_MAX;
    return 0;
}

/** The `unmount` of `vfs_ops`: every node in memory and the mount's record
 * freed. */
static void ex_unmount(struct vfs_mount *mnt)
{
    struct ex_mount *em = em_of(mnt);

    refused_end(em->dev);
    mnt->priv = 0;
    mnt->root = 0;
    mount_free(em);
}

/* ---- the constructor ---- */

/** Log `exfat: refused: FIELD` and return -EINVAL, which fails the mount on
 * `field`. */
static int refused(const char *field)
{
    klog(KLOG_WARN, "exfat", "refused: %s", field);
    return -EINVAL;
}

/**
 * The result for a volume that is not exFAT at all: -EINVAL, with no record.
 *
 * A mount is how a program tests whether a volume is of a type, and the
 * installer tries every partition of every removable disk with this type to
 * find the one with its image. A record for each partition that was never
 * exFAT would put `exfat: refused: BootChecksum` in front of a person
 * installing a machine. The fields that only say "not this file system",
 * the name, the jump and the boot signature, end the mount here, as
 * `exfat_boot_sector` tests them; a volume whose boot sector is exFAT's and
 * that breaks a rule is still logged through `refused`.
 */
static int not_exfat(void)
{
    return -EINVAL;
}

/** 1 when the boot sector `b` has exFAT's FileSystemName, jump and boot
 * signature, else 0. */
static int exfat_boot_sector(const uint8_t *b)
{
    uint32_t i;

    for (i = 0; i < 8; i++) {
        if (b[3 + i] != (uint8_t)"EXFAT   "[i]) {
            return 0;
        }
    }
    return b[0] == 0xEB && b[1] == 0x76 && b[2] == 0x90 && le16(b + 510) == 0xAA55;
}

/** The boot checksum of the region at sector `first`, into `*sum`: the
 * rotate-and-add sum over its eleven sectors, skipping VolumeFlags and
 * PercentInUse. 0, or -EIO. */
K_NOINLINE static int boot_checksum(struct ex_mount *em, uint64_t first, uint32_t *sum)
{
    uint32_t s = 0;
    uint32_t sec, i;

    for (sec = 0; sec < 11; sec++) {
        uint8_t raw[512];
        int rc = ex_read_bytes(em, (first + sec) * BLOCK_SECTOR_SIZE, raw, sizeof(raw));

        if (rc != 0) {
            return rc;
        }
        for (i = 0; i < sizeof(raw); i++) {
            if (sec == 0 && (i == 106 || i == 107 || i == 112)) {
                continue;
            }
            s = ((s & 1) ? 0x80000000u : 0) + (s >> 1) + raw[i];
        }
    }
    *sum = s;
    return 0;
}

/**
 * The boot checksum stored in sector `n`, into `*sum`: every 32-bit word of
 * the sector repeats it. A sector whose words differ is not a checksum
 * sector, and gives its first word with the top bit flipped, so that a sum
 * equal to that word does not match. 0, or -EIO.
 */
K_NOINLINE static int checksum_sector(struct ex_mount *em, uint64_t n, uint32_t *sum)
{
    uint8_t raw[512];
    uint32_t i;
    int rc = ex_read_bytes(em, n * BLOCK_SECTOR_SIZE, raw, sizeof(raw));

    if (rc != 0) {
        return rc;
    }
    *sum = le32(raw);
    for (i = 4; i < sizeof(raw); i += 4) {
        if (le32(raw + i) != *sum) {
            *sum ^= 0x80000000u;
            return 0;
        }
    }
    return 0;
}

/**
 * Check the up-case table from its stored bytes: the checksum over them, the
 * runs expanding to exactly 65536 mappings with no zero-length, truncated or
 * overlong run, and the 128 mappings the specification requires. Sets the
 * table's form, with the stored bytes held when they fit, and reads the
 * mappings below `UPCASE_LOW` into the mount's record. 0 with the checksum
 * in `*sum`, -1 for a table that breaks a rule or whose low mappings cannot
 * be read, or -EIO.
 */
K_NOINLINE static int upcase_check(struct ex_mount *em, uint32_t *sum)
{
    uint64_t at = 0;
    uint32_t s = 0, u = 0, markers = 0, m;
    int have_pending = 0;

    if (em->upcase_length < 2 || em->upcase_length > 131072 || (em->upcase_length & 1)) {
        return -1;
    }
    while (at < em->upcase_length) {
        uint8_t chunk[512];
        uint32_t take = em->upcase_length - at < sizeof(chunk) ? (uint32_t)(em->upcase_length - at)
                                                               : (uint32_t)sizeof(chunk);
        uint32_t i;
        int rc = object_read(em, em->upcase_first, 0, at, chunk, take);

        if (rc != 0) {
            return rc;
        }
        if (em->upcase_length <= UPCASE_HELD) {
            k_memcpy(em->upcase_stored + at, chunk, take);
        }
        for (i = 0; i < take; i++) {
            s = ((s & 1) ? 0x80000000u : 0) + (s >> 1) + chunk[i];
        }
        for (i = 0; i + 1 < take; i += 2) {
            uint16_t w = le16(chunk + i);

            if (have_pending) {
                if (w == 0 || u + w > 65536) {
                    return -1; /* a zero-length run, or one past the end */
                }
                u += w;
                have_pending = 0;
            } else if (w == 0xFFFF) {
                have_pending = 1;
                markers++;
            } else {
                if (u >= 65536) {
                    return -1;
                }
                u++;
            }
        }
        at += take;
    }
    if (have_pending) {
        u++; /* a 0xFFFF as the last unit maps U+FFFF to itself */
    }
    if (u != 65536) {
        return -1; /* a truncated run, or a table short or long of the units */
    }
    if (have_pending) {
        markers--; /* the last unit was a mapping after all */
    }
    /* Uncompressed is 65536 units and no run marker; the rest are walked. */
    em->upcase_form = em->upcase_length <= UPCASE_HELD
                          ? 0
                          : (em->upcase_length == 131072 && markers == 0 ? 1 : 2);
    if (upcase_fill_low(em) != 0) {
        return -1;
    }
    /* The first 128 code points map to themselves, but a to z to A to Z. */
    for (m = 0; m < 128; m++) {
        uint16_t got;

        if (ex_upcase(em, (uint16_t)m, &got) != 0 ||
            got != (m >= 'a' && m <= 'z' ? (uint16_t)(m - 32) : (uint16_t)m)) {
            return -1;
        }
    }
    *sum = s;
    return 0;
}

/**
 * The constructor's work on the record `em`, which `ex_mount` frees, with
 * every node, when this fails: the boot regions and the boot sector's
 * fields, the root's bitmap and up-case table, and, for a writable mount of
 * a dirty volume, the check; then the root node, and VolumeDirty set on the
 * disk for a writable mount. Returns 0 with `mnt->priv` and `mnt->root` set,
 * or the errors `vfs_exfat_type` lists in exfat.h.
 *
 * Both boot regions are read and checked before any field is trusted. When
 * both fail their checksums, the volume is refused as not exFAT when neither
 * boot sector is exFAT's; as `BytesPerSectorShift` when the main one is and
 * gives sectors of 1 to 4 KiB, whose regions the checksums over 512-byte
 * sectors cannot match; and otherwise as `BootChecksum`. When the main
 * region fails its checksum, the backup's fields describe the volume, with
 * the main's VolumeFlags and PercentInUse, since by the specification the
 * backup's are stale. VolumeDirty stays set on the disk for the writable life
 * of the mount, as Linux's driver keeps it; the clean unmount clears it last.
 */
static int ex_mount_on(struct ex_mount *em, struct vfs_mount *mnt, block_device_t *dev,
                       uint32_t flags, const char *options)
{
    uint8_t b[512], b2[512];
    uint32_t main_sum = 0, backup_sum = 0, stored_main = 0, stored_backup = 0;
    uint32_t rev;
    uint32_t i, per;
    uint64_t heap_end;
    int main_ok, backup_ok, agree = 1;
    const char *readonly_why = 0;
    struct ex_node *root;
    uint32_t c, steps = 0;
    uint32_t upcase_sum_stored = 0;
    int have_bitmap = 0, have_upcase = 0, second_bitmap = 0;
    int rc;

    em->dev = dev;
    rc = fat_parse_options(options, &em->uid, &em->gid, &em->umask);
    if (rc != 0) {
        return rc;
    }
    rc = ex_read_bytes(em, 0, b, sizeof(b));
    if (rc == 0) {
        rc = ex_read_bytes(em, 12 * BLOCK_SECTOR_SIZE, b2, sizeof(b2));
    }
    if (rc == 0) {
        rc = boot_checksum(em, 0, &main_sum);
    }
    if (rc == 0) {
        rc = boot_checksum(em, 12, &backup_sum);
    }
    if (rc == 0) {
        rc = checksum_sector(em, 11, &stored_main);
    }
    if (rc == 0) {
        rc = checksum_sector(em, 23, &stored_backup);
    }
    if (rc != 0) {
        return rc;
    }
    main_ok = main_sum == stored_main;
    backup_ok = backup_sum == stored_backup;
    for (i = 0; i < 512; i++) {
        if (i == 106 || i == 107 || i == 112) {
            continue;
        }
        if (b[i] != b2[i]) {
            agree = 0;
            break;
        }
    }
    if (!main_ok && !backup_ok) {
        if (!exfat_boot_sector(b) && !exfat_boot_sector(b2)) {
            return not_exfat();
        }
        if (exfat_boot_sector(b) && b[108] > 9 && b[108] <= 12) {
            return refused("BytesPerSectorShift");
        }
        return refused("BootChecksum");
    }
    if (!main_ok) {
        readonly_why = "the main boot region fails its checksum; read from the backup";
        for (i = 0; i < 512; i++) {
            if (i != 106 && i != 107 && i != 112) {
                b[i] = b2[i];
            }
        }
    } else if (!backup_ok) {
        readonly_why = "the backup boot region fails its checksum";
    } else if (!agree) {
        readonly_why = "the two boot regions disagree";
    }
    if (!exfat_boot_sector(b)) {
        return not_exfat();
    }
    for (i = 11; i < 64; i++) {
        if (b[i] != 0) {
            return refused("MustBeZero");
        }
    }
    if (b[108] != 9) {
        return refused("BytesPerSectorShift"); /* a valid exFAT this kernel does not read */
    }
    em->spc_shift = b[109];
    if (em->spc_shift > 16) {
        return refused("SectorsPerClusterShift"); /* a cluster past 32 MiB */
    }
    if (b[110] != 1 && b[110] != 2) {
        return refused("NumberOfFats");
    }
    rev = le16(b + 104);
    if (rev != 0x0100) {
        return refused("FileSystemRevision");
    }
    em->volume_length = le64(b + 72);
    em->fat_offset = le32(b + 80);
    em->fat_length = le32(b + 84);
    em->heap_offset = le32(b + 88);
    em->clusters = le32(b + 92);
    em->root = le32(b + 96);
    em->active_fat = le16(b + 106) & 1;
    if (em->volume_length > dev->sector_count || em->volume_length < 2048) {
        return refused("VolumeLength"); /* at least 1 MiB by the specification */
    }
    if (em->fat_offset < 24 || em->fat_offset >= em->volume_length) {
        return refused("FatOffset");
    }
    if (em->clusters == 0 || em->clusters > 0xFFFFFFF5u) {
        return refused("ClusterCount");
    }
    if ((uint64_t)em->fat_length * BLOCK_SECTOR_SIZE < ((uint64_t)em->clusters + 2) * 4) {
        return refused("FatLength");
    }
    if ((uint64_t)em->fat_offset + (uint64_t)em->fat_length * b[110] > em->heap_offset) {
        return refused("ClusterHeapOffset");
    }
    heap_end = (uint64_t)em->heap_offset + ((uint64_t)em->clusters << em->spc_shift);
    if (heap_end > em->volume_length) {
        return refused("ClusterCount");
    }
    if (!in_heap(em, em->root)) {
        return refused("FirstClusterOfRootDirectory");
    }
    if (em->active_fat >= b[110]) {
        return refused("VolumeFlags");
    }
    if (!readonly_why && b[110] == 2) {
        readonly_why = "two FATs (TexFAT)";
    } else if (!readonly_why && (le16(b + 106) & 4)) {
        readonly_why = "MediaFailure is set";
    }
    per = cluster_bytes(em) / 32;
    c = em->root;
    for (;;) {
        uint32_t k;
        uint32_t next;
        int end = 0;

        if (!in_heap(em, c) || steps++ >= em->clusters) {
            return refused("the root's chain");
        }
        for (k = 0; k < per && !end; k++) {
            uint8_t e[32];

            rc = ex_read_bytes(em, cluster_offset(em, c) + (uint64_t)k * 32, e, 32);
            if (rc != 0) {
                return rc;
            }
            if (e[0] == 0x00) {
                end = 1;
            } else if (e[0] == 0x81) {
                if ((e[1] & 1) != em->active_fat) {
                    second_bitmap = 1; /* the other FAT's, which only TexFAT has */
                } else if (have_bitmap) {
                    return refused("a second allocation bitmap of the active FAT");
                } else {
                    have_bitmap = 1;
                    em->bitmap_first = le32(e + 20);
                    em->bitmap_length = le64(e + 24);
                }
            } else if (e[0] == 0x82) {
                if (have_upcase) {
                    return refused("a second up-case table");
                }
                have_upcase = 1;
                em->upcase_first = le32(e + 20);
                em->upcase_length = le64(e + 24);
                upcase_sum_stored = le32(e + 4);
            }
        }
        if (end) {
            break;
        }
        rc = fat_next(em, c, &next);
        if (rc != 0) {
            return rc;
        }
        if (next == EX_EOC) {
            break;
        }
        c = next;
    }
    if (!have_bitmap) {
        return refused("the root has no allocation bitmap");
    }
    if (!have_upcase) {
        return refused("the root has no up-case table");
    }
    if (!in_heap(em, em->bitmap_first) || em->bitmap_length < ((uint64_t)em->clusters + 7) / 8 ||
        (uint64_t)em->bitmap_first - 2 + clusters_of(em, em->bitmap_length) > em->clusters) {
        return refused("the allocation bitmap's extent");
    }
    if (!in_heap(em, em->upcase_first) ||
        (uint64_t)em->upcase_first - 2 + clusters_of(em, em->upcase_length) > em->clusters) {
        return refused("the up-case table's extent");
    }
    {
        uint32_t sum;

        rc = upcase_check(em, &sum);
        if (rc == -EIO) {
            return -EIO;
        }
        if (rc != 0) {
            return refused("the up-case table's runs");
        }
        if (sum != upcase_sum_stored) {
            return refused("the up-case table's checksum");
        }
    }
    if (second_bitmap && !readonly_why) {
        readonly_why = "a second allocation bitmap";
    }
    em->writable = (flags & VFS_MS_RDONLY) == 0;
    em->readonly_why = readonly_why;
    if (readonly_why) {
        klog(KLOG_WARN, "exfat", "mounted read-only: %s", readonly_why);
        em->writable = 0;
        mnt->flags |= VFS_MS_RDONLY;
    }
    klog(KLOG_INFO, "exfat", "up-case table: %s",
         em->upcase_form == 0   ? "held"
         : em->upcase_form == 1 ? "uncompressed, indexed through the cache"
                                : "streamed through the cache");
    em->mnt = mnt;
    em->alloc_hint = 2;
    if (em->writable && (le16(b + 106) & 2)) { /* VolumeDirty */
        if (ex_check_volume(em) != 0) {
            em->writable = 0;
            mnt->flags |= VFS_MS_RDONLY;
        }
    }
    root = node_new(em);
    if (!root) {
        return -ENOMEM;
    }
    root->is_dir = 1;
    root->first = em->root;
    root->length = 0; /* the root's chain is followed to its end */
    node_add(em, root);
    if (em->writable) {
        rc = write_boot_state(em, 1);
        if (rc != 0) {
            return rc;
        }
        em->dirty_set = 1;
    }
    mnt->priv = em;
    mnt->root = root;
    mnt->names_after_call = 1; /* a walk elsewhere does not wait for this device */
    return 0;
}

/** Emit the volume's ownership and permission-mask options. */
static void ex_options(const struct vfs_mount *mnt, vfs_option_emit emit, void *out)
{
    const struct ex_mount *em = mnt->priv;

    if (em->uid != 0) {
        emit(out, "uid", em->uid, VFS_OPT_DEC);
    }
    if (em->gid != 0) {
        emit(out, "gid", em->gid, VFS_OPT_DEC);
    }
    emit(out, "fmask", em->umask, VFS_OPT_OCT3);
    emit(out, "dmask", em->umask, VFS_OPT_OCT3);
}

/** The constructor of `vfs_exfat_type`, whose contract is in exfat.h: the
 * record from the heap, given to `ex_mount_on` and freed with every node it
 * took when that fails. */
static int ex_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags, const char *options)
{
    struct ex_mount *em = kzalloc(sizeof(*em));
    int rc;

    if (!em) {
        return -ENOMEM;
    }
    spin_lock_init(&em->lock, "exfat");
    sleep_lock_init(&em->names, &names_record, SLEEP_LOCK_FILE);
    rc = ex_mount_on(em, mnt, dev, flags, options);
    if (rc != 0) {
        mount_free(em);
    } else {
        mnt->show_options = ex_options;
        if (em->writable) {
            refused_begin(dev);
        }
    }
    return rc;
}

/* ---- writing ----
 *
 * The order of writes is exfat.Readme.md's: a cluster's bitmap bit is set
 * and its chain written before any entry refers to it; data is written
 * and synced before a length is published; a set is unpublished before its
 * clusters are freed, and the clusters of a node a description holds go
 * at its last put. A set is made by the in-use bit of its file entry,
 * written last with the checksum over the whole, and unmade by clearing
 * that bit first; a change to the file and stream entries is one sector
 * write when they share a sector, and every set this driver makes has them
 * in one. Directory entries, a join of a chain and the boot sector's state
 * are written through with `bcache_write_beside`; the bits and FAT entries of
 * clusters allocated or freed together are set in the cache and reach the
 * disk at the barrier that comes before anything refers to them.
 */

/** Panic unless the calling process holds the mount's namespace lock, which
 * every change to the volume is made under. */
static void assert_locked(struct vfs_mount *mnt)
{
    int me = current_proc ? (int)current_proc->pid : 0;

    if (mnt->ns.holder != me || mnt->ns.depth == 0) {
        k_panic("exfat: a mutation outside the mount's lock");
    }
}

/** Take the mount's namespace lock for an operation the VFS calls unlocked:
 * 0 with the lock held, or -EROFS, with it let go, on a read-only mount. */
static int begin_write(struct vfs_mount *mnt, struct ex_mount *em)
{
    vfs_ns_lock(mnt);
    if (!em->writable || (mnt->flags & VFS_MS_RDONLY)) {
        vfs_ns_unlock(mnt);
        return -EROFS;
    }
    return 0;
}

/** The disk refused data of the file whose first cluster is `first`, which is
 * told so by its next `fsync`: the `tell` of `refused_settle` on the mount
 * `arg`. A file with no node has only the file system's error. Under the
 * namespace lock, so that the file keeps its number. */
static void file_lost(void *arg, uint32_t first)
{
    struct ex_mount *em = arg;
    uint32_t flags = spin_lock_irqsave(&em->lock);
    const struct ex_node *n = em->nodes;
    uint64_t ino = 0;

    while (n && (n->is_dir || n->first != first)) {
        n = n->next;
    }
    if (n) {
        ino = fat_inode(0, 0, n->dir_cluster, n->index);
    }
    spin_unlock_irqrestore(&em->lock, flags);
    if (n) {
        vfs_ino_err_set(em->mnt, ino, -EIO);
    } else {
        vfs_sb_err_set(em->mnt, -EIO);
    }
}

/**
 * Write back everything dirty on the volume's device and then flush the
 * device's own cache: the point in the order of writes where what came
 * before must be on the medium before what comes after. A disk whose driver
 * flushes its cache after each write, as the ATA, AHCI and NVMe drivers do
 * for a write sent without `BLOCK_REQ_NOFLUSH`, has nothing more to flush; a
 * USB stick is sent SYNCHRONIZE CACHE. A file's data that the disk refuses is
 * that file's error and no failure here. 0, or the first failure's -errno.
 */
static int sync_disk(struct ex_mount *em)
{
    int rc = bcache_sync(em->dev);

    refused_settle(em->dev, 0, file_lost, em);
    return rc != 0 ? rc : bcache_flush(em->dev);
}

/** The owner of a dirty data block of the file whose first cluster is `first`:
 * `first`, or `FAT_OWNER_SHARED` when a block can hold two clusters. */
static uint32_t file_owner(const struct ex_mount *em, uint32_t first)
{
    if (cluster_bytes(em) < BCACHE_BLOCK_BYTES || em->heap_offset % BCACHE_BLOCK_SECTORS != 0) {
        return FAT_OWNER_SHARED;
    }
    return first;
}

/** Give the device the dirty blocks of the file `n`, whose first cluster is or
 * will be `first`, and then the shared blocks, among them every bit and FAT
 * entry set in the cache, without a flush. Other files' dirty blocks stay
 * dirty; `first` 0 is a file with none. 0; or -EIO when the disk refused data
 * of the file, which its next `fsync` on each description also reports, or the
 * -errno of a failure of the volume. */
static int write_file(struct ex_mount *em, const struct ex_node *n, uint32_t first)
{
    int rc = first != 0 ? bcache_sync_owned(em->dev, file_owner(em, first)) : 0;

    if (rc == 0) {
        rc = bcache_sync_owned(em->dev, FAT_OWNER_SHARED);
    }
    if (refused_settle(em->dev, first, file_lost, em)) {
        vfs_ino_err_set(em->mnt, fat_inode(0, 0, n->dir_cluster, n->index), -EIO);
        rc = rc != 0 ? rc : -EIO;
    }
    return rc;
}

/** The barrier of one file: `write_file`, and then a flush of the device. 0, or
 * the first failure's -errno. */
static int sync_file(struct ex_mount *em, const struct ex_node *n, uint32_t first)
{
    int rc = write_file(em, n, first);

    return rc != 0 ? rc : bcache_flush(em->dev);
}

/**
 * Copy `len` bytes from `src`, or zeros for NULL, to byte offset `off` of the
 * device through the cache: each block written through to the device for an
 * `owner` of `FAT_THROUGH`, or left dirty for that owner. A whole block is
 * not read first, since its bytes are all replaced and a blank buffer's zeros
 * are the zero fill. A write to the block of the mount's directory copy
 * empties the copy. The bytes are data in one cluster of the file whose first
 * cluster is `file`, or the volume's own for 0. 0, or -errno.
 */
static int store_bytes(struct ex_mount *em, uint64_t off, const void *src, uint32_t len,
                       uint32_t owner, uint32_t file)
{
    uint32_t cbytes = cluster_bytes(em);
    uint64_t from = off - ((uint32_t)(off - cluster_offset(em, 2)) & (cbytes - 1));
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
        b = take == BCACHE_BLOCK_BYTES ? bcache_get_blank(em->dev, blk) : bcache_get(em->dev, blk);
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
        if (em->dir_block_held && em->dir_block == blk) {
            em->dir_block_held = 0;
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

/** `store_bytes` for the volume's own bytes: the FAT, the bitmap, a directory
 * or the boot sector. */
static int ex_write_bytes(struct ex_mount *em, uint64_t off, const void *src, uint32_t len,
                          uint32_t owner)
{
    return store_bytes(em, off, src, len, owner, 0);
}

/** `store_bytes` for data of the file whose first cluster is or will be `file`:
 * `len` bytes at offset `in` of its cluster `c`, left dirty in the cache. */
static int ex_write_file(struct ex_mount *em, uint32_t c, uint32_t in, const void *src,
                         uint32_t len, uint32_t file)
{
    return store_bytes(em, cluster_offset(em, c) + in, src, len, file_owner(em, file), file);
}

/** Set the active FAT's entry of cluster `c` to `value`: written through
 * with `through`, or, for one of a run whose caller syncs before anything
 * refers to it, set in the cache. 0, or -errno. */
static int fat_set(struct ex_mount *em, uint32_t c, uint32_t value, int through)
{
    uint8_t raw[4];
    uint64_t off =
        ((uint64_t)em->fat_offset + (uint64_t)em->active_fat * em->fat_length) * BLOCK_SECTOR_SIZE +
        (uint64_t)c * 4;

    raw[0] = (uint8_t)value;
    raw[1] = (uint8_t)(value >> 8);
    raw[2] = (uint8_t)(value >> 16);
    raw[3] = (uint8_t)(value >> 24);
    return ex_write_bytes(em, off, raw, 4, through ? FAT_THROUGH : FAT_OWNER_SHARED);
}

/** Set the bitmap bit of cluster `c` to `on`, found through the bitmap's
 * chain, written through or set in the cache as `fat_set` is; 0, or -errno. */
static int bit_set(struct ex_mount *em, uint32_t c, int on, int through)
{
    uint8_t byte;
    uint32_t cl;
    uint64_t at = (uint64_t)(c - 2) / 8;
    int rc = chain_at(em, &em->bitmap_walk, em->bitmap_first, 0, 0,
                      (uint32_t)(at >> (9 + em->spc_shift)), &cl);

    if (rc != 0) {
        return rc == -ENXIO ? -EIO : rc;
    }
    rc = ex_read_bytes(em, cluster_offset(em, cl) + (at & (cluster_bytes(em) - 1)), &byte, 1);
    if (rc != 0) {
        return rc;
    }
    if (on) {
        byte |= (uint8_t)(1u << ((c - 2) % 8));
    } else {
        byte &= (uint8_t)~(1u << ((c - 2) % 8));
    }
    return ex_write_bytes(em, cluster_offset(em, cl) + (at & (cluster_bytes(em) - 1)), &byte, 1,
                          through ? FAT_THROUGH : FAT_OWNER_SHARED);
}

/** Take one free cluster, first-fit from the hint with one wrap, into
 * `*out`: its bit set in the cache, the free count lowered and the hint
 * moved past it. 0, -ENOSPC, or -errno. */
static int alloc_cluster(struct ex_mount *em, uint32_t *out)
{
    uint32_t start, c, tried = 0;
    int rc;

    if (!em->free_known) {
        rc = count_free(em);
        if (rc != 0) {
            return rc;
        }
    }
    if (em->free_clusters == 0) {
        return -ENOSPC;
    }
    start = fat_hint_start(em->alloc_hint, em->clusters);
    c = start;
    while (tried < em->clusters) {
        uint8_t byte;

        rc = object_read(em, em->bitmap_first, &em->bitmap_walk, (uint64_t)(c - 2) / 8, &byte, 1);
        if (rc != 0) {
            return rc;
        }
        if (!(byte & (1u << ((c - 2) % 8)))) {
            rc = bit_set(em, c, 1, 0);
            if (rc != 0) {
                return rc;
            }
            em->free_clusters--;
            em->alloc_hint = fat_hint_next(c, em->clusters);
            *out = c;
            return 0;
        }
        tried++;
        c = fat_hint_next(c, em->clusters);
    }
    return -ENOSPC;
}

/**
 * Free the chain from `first`: the clusters of `length` bytes for a
 * contiguous chain (`nofat`), and the FAT chain to its end otherwise. A
 * flush comes first: what unpublished the chain went through the cache to
 * the device, and a stick with a cache of its own puts it on the medium
 * there, before a cluster is freed. Each cluster's bit, and for a FAT chain
 * its entry, are cleared in the cache and reach the disk in runs at the
 * `sync_disk` at the end rather than one write each; the free count and the
 * hint follow. 0, or -errno.
 */
static int free_chain(struct ex_mount *em, uint32_t first, int nofat, uint64_t length)
{
    uint32_t c = first;
    uint32_t steps = 0;
    uint64_t have = nofat ? clusters_of(em, length) : 0;
    int rc;

    rc = bcache_flush(em->dev);
    if (rc != 0) {
        return rc;
    }
    while (in_heap(em, c) && steps < em->clusters) {
        uint32_t next = 0;

        if (nofat) {
            if (steps >= have) {
                break;
            }
            next = c + 1;
        } else {
            rc = fat_next(em, c, &next);
            if (rc != 0) {
                return rc;
            }
        }
        rc = bit_set(em, c, 0, 0);
        if (rc == 0 && !nofat) {
            rc = fat_set(em, c, 0, 0);
        }
        if (rc != 0) {
            return rc;
        }
        if (em->free_known) {
            em->free_clusters++;
        }
        if (c < em->alloc_hint) {
            em->alloc_hint = c;
        }
        steps++;
        if (!nofat && (next == EX_EOC || next == c)) {
            break;
        }
        c = next;
    }
    return steps > 0 ? sync_disk(em) : 0;
}

/** Whether `n` clusters are free, by the free count, counted from the bitmap
 * once: 0, -ENOSPC, or -EIO. A caller decides ENOSPC with it before any
 * write, the conversion of a contiguous chain included. */
static int room_for(struct ex_mount *em, uint32_t n)
{
    if (!em->free_known) {
        int rc = count_free(em);

        if (rc != 0) {
            return rc;
        }
    }
    return em->free_clusters < n ? -ENOSPC : 0;
}

/**
 * Take a run of `n` clusters, chained through the FAT, ended and joined to
 * nothing, its first and last clusters in `*first` and `*last`. `zero` 1
 * fills them with zeros in the cache, tagged for the file whose first cluster
 * is `file`, or for the run's first when `file` is 0, 2 writes the zeros
 * through, and 0 leaves their bytes. ENOSPC is decided before any write,
 * and a failure gives back what was taken. The run's bits and FAT entries
 * are set in the cache: a caller that writes its data first syncs before it
 * joins the run, and a run whose zeros are written through, a directory's,
 * is joined at once, so its sync is here. 0, -ENOSPC, or -errno.
 */
static int alloc_run(struct ex_mount *em, uint32_t n, int zero, uint32_t file, uint32_t *first,
                     uint32_t *last)
{
    uint32_t cbytes = cluster_bytes(em);
    uint32_t prev = 0, i;
    int rc = 0;

    *first = 0;
    *last = 0;
    if (!em->free_known) {
        rc = count_free(em);
        if (rc != 0) {
            return rc;
        }
    }
    if (em->free_clusters < n) {
        return -ENOSPC;
    }
    for (i = 0; i < n; i++) {
        uint32_t c;

        rc = alloc_cluster(em, &c);
        if (rc != 0) {
            break;
        }
        if (zero) {
            uint32_t of = file != 0 ? file : (prev != 0 ? *first : c);

            rc = zero == 2 ? ex_write_bytes(em, cluster_offset(em, c), 0, cbytes, FAT_THROUGH)
                           : ex_write_file(em, c, 0, 0, cbytes, of);
        }
        if (rc == 0) {
            rc = fat_set(em, c, EX_EOC, 0);
        }
        if (rc == 0 && prev != 0) {
            rc = fat_set(em, prev, c, 0);
        }
        if (rc != 0) {
            bit_set(em, c, 0, 0);
            em->free_clusters++;
            break;
        }
        if (prev == 0) {
            *first = c;
        }
        prev = c;
    }
    if (rc != 0 && *first != 0) {
        free_chain(em, *first, 0, 0);
        *first = 0;
    }
    if (rc == 0 && zero == 2) {
        rc = sync_disk(em);
        if (rc != 0) {
            free_chain(em, *first, 0, 0);
            *first = 0;
        }
    }
    *last = prev;
    return rc;
}

/** Write the contiguous chain of `length` bytes from `first` into the FAT,
 * each entry naming the next and the last ended, and sync it, so that it is
 * on the disk before NoFatChain is cleared and the chain grown; 0, or
 * -errno. */
static int chain_into_fat(struct ex_mount *em, uint32_t first, uint64_t length)
{
    uint64_t n = clusters_of(em, length), i;

    for (i = 0; i < n; i++) {
        uint32_t next = i + 1 < n ? (uint32_t)(first + i + 1) : EX_EOC;
        int rc = fat_set(em, (uint32_t)(first + i), next, 0);

        if (rc != 0) {
            return rc;
        }
    }
    return sync_disk(em);
}

/* ---- directory entries and sets ---- */

/** Write `count` entries from `raw` at entry `index` of directory `d`,
 * through its chain, each cluster's part written through to the device; 0,
 * or -errno. */
static int dir_write(struct ex_mount *em, struct ex_node *d, uint32_t index, const uint8_t *raw,
                     uint32_t count)
{
    uint32_t per = cluster_bytes(em) / 32;

    while (count > 0) {
        uint32_t c;
        uint32_t take = per - index % per;
        int rc = chain_at(em, d, d->first, d->nofat, d->length, index / per, &c);

        if (rc != 0) {
            return rc == -ENXIO ? -EIO : rc;
        }
        if (take > count) {
            take = count;
        }
        rc = ex_write_bytes(em, cluster_offset(em, c) + (uint64_t)(index % per) * 32, raw,
                            take * 32, FAT_THROUGH);
        if (rc != 0) {
            return rc;
        }
        raw += take * 32;
        index += take;
        count -= take;
    }
    return 0;
}

/** The present as an exFAT timestamp, with its 10 ms count in `*tenth`. */
static uint32_t ex_stamp_now(uint8_t *tenth)
{
    uint16_t date, time;

    fat_now(&date, &time, tenth);
    return ((uint32_t)date << 16) | time;
}

static int node_publish(struct ex_mount *em, struct ex_node *n);

/** Read the set at entry `index` of `d` into the mount's buffer, with its
 * entry count, SecondaryCount + 1 as stored, in `*count`; 0, or -EIO. */
static int set_load(struct ex_mount *em, struct ex_node *d, uint32_t index, uint32_t *count)
{
    uint32_t k, n;
    int rc = dir_entry(em, d, index, em->setbuf);

    if (rc <= 0) {
        return rc == 0 ? -EIO : rc;
    }
    n = (uint32_t)em->setbuf[1] + 1;
    if (n > 256) {
        return -EIO;
    }
    for (k = 1; k < n; k++) {
        rc = dir_entry(em, d, index + k, em->setbuf + k * 32);
        if (rc <= 0) {
            return rc == 0 ? -EIO : rc;
        }
    }
    *count = n;
    return 0;
}

/** Store the SetChecksum of the set in the mount's buffer, `count` entries, as
 * published, in its file entry, whose in-use bit is set. */
static void set_seal(struct ex_mount *em, uint32_t count)
{
    uint16_t sum;

    em->setbuf[0] |= 0x80;
    sum = set_checksum(em->setbuf, count);
    em->setbuf[2] = (uint8_t)sum;
    em->setbuf[3] = (uint8_t)(sum >> 8);
}

/**
 * Write the set in the mount's buffer, `count` entries, to entry `index` of
 * `d`: the entries past the file entry's sector first, from the last, and
 * then, in one write, those in that sector, whose file entry has the
 * checksum and, with `publish`, the in-use bit. The checksum is computed
 * over the set as published, so an inactive file entry written now matches
 * once its in-use bit is set. 0, or -errno.
 *
 * The file and stream entries share a sector in every set this driver
 * makes; on one that straddles, the stream's sector goes first and the file
 * entry's last, the state between being a checksum the check repairs. When
 * the set reaches past the file entry's sector, a flush comes before that
 * sector: a drive that holds writes may put sectors on the medium in any
 * order, so without it the file entry could land first, a published set
 * whose secondaries were never written.
 */
static int set_store(struct ex_mount *em, struct ex_node *d, uint32_t index, uint32_t count,
                     int publish)
{
    uint32_t per_sector = BLOCK_SECTOR_SIZE / 32;
    uint32_t file_sector = index / per_sector;
    uint32_t k;
    int spilled = 0;
    int rc;

    set_seal(em, count);
    if (!publish) {
        em->setbuf[0] &= 0x7F;
    }
    for (k = count; k-- > 1;) {
        if ((index + k) / per_sector != file_sector) {
            rc = dir_write(em, d, index + k, em->setbuf + k * 32, 1);
            if (rc != 0) {
                return rc;
            }
            spilled = 1;
        }
    }
    if (spilled) {
        rc = bcache_flush(em->dev);
        if (rc != 0) {
            return rc;
        }
    }
    for (k = 1; k < count && (index + k) / per_sector == file_sector; k++) {
    }
    return dir_write(em, d, index, em->setbuf, k);
}

/**
 * `node_publish`, under `names`: write node `n`'s lengths, first cluster,
 * flags, attributes and times into its file and stream entries, the set
 * published, by `set_load` and `set_store`. The root, which has no set, and an
 * unlinked node, whose set is gone and whose clusters are its holders' until
 * its last put, write nothing. The directory holding the set is found in memory
 * or by `find_dir`. 0, or -errno.
 */
static int publish_set(struct ex_mount *em, struct ex_node *n)
{
    struct ex_node d;
    uint32_t count;
    uint8_t *f, *st;
    int rc;

    if (n->is_dir && n->first == em->root) {
        return 0; /* the root has no entry */
    }
    if (n->unlinked) {
        return 0;
    }
    k_memset(&d, 0, sizeof(d));
    d.is_dir = 1;
    d.first = n->dir_cluster == 0 ? em->root : n->dir_cluster;
    if (n->dir_cluster != 0) {
        struct ex_node *pd = node_find(em, 1, 0, 0, n->dir_cluster);

        if (pd) {
            d.nofat = pd->nofat;
            d.length = pd->length;
        } else {
            rc = find_dir(em, em->mnt->root, n->dir_cluster, &pd);
            if (rc != 0) {
                return rc;
            }
            d.nofat = pd->nofat;
            d.length = pd->length;
        }
        ex_put(em->mnt, pd);
    }
    rc = set_load(em, &d, n->index, &count);
    if (rc != 0) {
        return rc;
    }
    f = em->setbuf;
    st = em->setbuf + 32;
    f[4] = (uint8_t)n->attr;
    f[5] = (uint8_t)(n->attr >> 8);
    f[8] = (uint8_t)n->ctime;
    f[9] = (uint8_t)(n->ctime >> 8);
    f[10] = (uint8_t)(n->ctime >> 16);
    f[11] = (uint8_t)(n->ctime >> 24);
    f[12] = (uint8_t)n->mtime;
    f[13] = (uint8_t)(n->mtime >> 8);
    f[14] = (uint8_t)(n->mtime >> 16);
    f[15] = (uint8_t)(n->mtime >> 24);
    f[16] = (uint8_t)n->atime;
    f[17] = (uint8_t)(n->atime >> 8);
    f[18] = (uint8_t)(n->atime >> 16);
    f[19] = (uint8_t)(n->atime >> 24);
    f[20] = n->c10;
    f[21] = n->m10;
    f[22] = n->coff;
    f[23] = n->moff;
    f[24] = n->aoff;
    st[1] = (uint8_t)(FLAG_ALLOC_POSSIBLE | (n->nofat ? FLAG_NO_FAT_CHAIN : 0));
    {
        uint64_t v = n->valid, l = n->length;
        uint32_t i;

        for (i = 0; i < 8; i++) {
            st[8 + i] = (uint8_t)(v >> (8 * i));
            st[24 + i] = (uint8_t)(l >> (8 * i));
        }
        st[20] = (uint8_t)n->first;
        st[21] = (uint8_t)(n->first >> 8);
        st[22] = (uint8_t)(n->first >> 16);
        st[23] = (uint8_t)(n->first >> 24);
    }
    return set_store(em, &d, n->index, count, 1);
}

/** Publish what `n` has in its set (`publish_set`). The caller holds the
 * namespace lock; this takes `names`, so that a lookup never makes a node from
 * the set as it was once this one has gone. */
static int node_publish(struct ex_mount *em, struct ex_node *n)
{
    int rc;

    sleep_lock_take(&em->names);
    rc = publish_set(em, n);
    sleep_lock_give(&em->names);
    return rc;
}

/** Give `n` the lengths `length` and `valid`, no smaller than it has, and with
 * `first` not 0 its first cluster, once its bytes are on the disk that far. */
static void node_grow(struct ex_node *n, uint32_t first, uint64_t length, uint64_t valid)
{
    uint32_t flags = spin_lock_irqsave(&n->em->lock);

    if (first != 0) {
        n->first = first;
    }
    n->length = length;
    n->valid = valid;
    spin_unlock_irqrestore(&n->em->lock, flags);
}

/** Give `n` the length `length`, no larger than it has, of which `keep`
 * clusters stay, before any cluster is freed: no read begun before gives a byte
 * of what follows (`ex_read`). */
static void node_cut(struct ex_node *n, uint64_t length, uint64_t keep)
{
    uint32_t flags = spin_lock_irqsave(&n->em->lock);

    n->length = length;
    if (n->valid > length) {
        n->valid = length;
    }
    if (keep == 0) {
        n->first = 0;
        n->nofat = 0;
    }
    if (n->hint_index >= keep) {
        n->hint_cluster = 0;
    }
    n->cuts++;
    spin_unlock_irqrestore(&n->em->lock, flags);
}

/**
 * Whether directory `d` is frozen: 1 when it holds a critical entry this
 * driver does not know, 0 when not, or -EIO. The directory is read to its
 * end before its first change in a mount; one found frozen is recorded as
 * `exfat: directory cluster C frozen` and remembered, up to `EXFAT_FROZEN`
 * directories, and one found clean is marked `scanned` and not read again.
 * Every change in a frozen directory is -EROFS.
 */
static int dir_frozen(struct ex_mount *em, struct ex_node *d)
{
    int i;
    uint32_t idx = 0;

    for (i = 0; i < em->nfrozen; i++) {
        if (em->frozen[i] == d->first) {
            return 1;
        }
    }
    if (d->scanned) {
        return 0;
    }
    for (;;) {
        uint8_t raw[32];
        int rc = dir_entry(em, d, idx, raw);
        int bad = 0;

        if (rc < 0) {
            return rc;
        }
        if (rc == 0 || raw[0] == 0x00) {
            break;
        }
        if (raw[0] & 0x80) {
            if (!(raw[0] & 0x40)) {
                /* a primary: critical when bit 5 is clear */
                bad = !(raw[0] & 0x20) && raw[0] != 0x81 && raw[0] != 0x82 && raw[0] != 0x83 &&
                      raw[0] != 0x85;
            } else {
                bad = !(raw[0] & 0x20) && raw[0] != 0xC0 && raw[0] != 0xC1;
            }
        }
        if (bad) {
            klog(KLOG_WARN, "exfat", "directory cluster %d frozen: critical entry 0x%x at %d",
                 (int)d->first, raw[0], (int)idx);
            if (em->nfrozen < EXFAT_FROZEN) {
                em->frozen[em->nfrozen++] = d->first;
            }
            return 1;
        }
        idx++;
    }
    d->scanned = 1;
    return 0;
}

#define DIR_MAX_BYTES 0x10000000u /* 256 MiB, the format's limit on a directory */

/**
 * Grow directory `d` by one cluster, zeroed and chained, and publish its new
 * length; the root, which has no length, is grown by its chain alone. A
 * contiguous directory another writer made has its run written into the FAT
 * and its flag cleared first, so that the chain can be followed. A join
 * whose write fails may still be in the cache, and a later sync would write
 * it, so the new cluster is freed only once the tail's end is written again;
 * otherwise it stays allocated, a surplus tail the dirty-volume check frees,
 * or lost, which it counts, when the end set in the cache reaches the disk
 * later. 0, -ENOSPC for a directory that would pass 256 MiB, or -errno.
 */
static int dir_grow_publish(struct ex_mount *em, struct ex_node *d)
{
    uint32_t tail, newc, unused;
    uint64_t have = clusters_of(em, d->length);
    int rc;

    if (d->first == em->root) {
        uint32_t c = d->first, steps = 0, next;

        for (;;) {
            if (fat_next(em, c, &next) != 0) {
                return -EIO;
            }
            if (next == EX_EOC || ++steps > em->clusters) {
                break;
            }
            c = next;
        }
        have = steps + 1;
    }
    if ((have + 1) * cluster_bytes(em) > DIR_MAX_BYTES) {
        return -ENOSPC; /* a directory past what the format can name */
    }

    if (d->nofat) {
        rc = chain_into_fat(em, d->first, d->length);
        if (rc != 0) {
            return rc;
        }
        d->nofat = 0;
        rc = node_publish(em, d);
        if (rc != 0) {
            return rc;
        }
    }
    if (d->first == em->root) {
        /* The root's chain is followed to its end: no length to keep. */
        uint32_t c = d->first, steps = 0, next;

        for (;;) {
            rc = fat_next(em, c, &next);
            if (rc != 0) {
                return rc;
            }
            if (next == EX_EOC || ++steps > em->clusters) {
                break;
            }
            c = next;
        }
        tail = c;
    } else {
        rc = chain_at(em, d, d->first, 0, 0, (uint32_t)(have - 1), &tail);
        if (rc != 0) {
            return rc == -ENXIO ? -EIO : rc;
        }
    }
    rc = alloc_run(em, 1, 2, 0, &newc, &unused);
    if (rc != 0) {
        return rc;
    }
    rc = fat_set(em, tail, newc, 1);
    if (rc != 0) {
        if (fat_set(em, tail, EX_EOC, 1) == 0) {
            free_chain(em, newc, 0, 0);
        }
        return rc;
    }
    if (d->first != em->root) {
        uint64_t length = d->length + cluster_bytes(em);

        node_grow(d, 0, length, length);
        rc = node_publish(em, d);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

/**
 * Grow `d` by `dir_grow_publish`, the set in `em->setbuf` kept, and return
 * what that does. A create or a rename builds its set there before it looks
 * for the slots, and the growth publishes the directory's new length through
 * the same buffer; without the copy the caller would store the directory's
 * own set in the slots meant for the new one, losing the file and naming the
 * directory inside itself.
 */
static int dir_grow(struct ex_mount *em, struct ex_node *d)
{
    int rc;

    k_memcpy(em->setsave, em->setbuf, sizeof(em->setbuf));
    rc = dir_grow_publish(em, d);
    k_memcpy(em->setbuf, em->setsave, sizeof(em->setbuf));
    return rc;
}

/**
 * Find `count` free entries in a row in `d`, the first in `*index`, growing
 * the directory when its chain ends first, whether or not the end marker
 * was seen, so that the run lies in clusters the directory has. A run that
 * would put its file entry in a sector's last slot starts in the next
 * sector, so the file and stream entries share a sector. When that slot is
 * the end marker, an unused file entry (0x05) is written into it, since a
 * scan stops at the marker and a set past it would be unseen; the zeros
 * past the new set are the marker then. A slot an earlier run filled is
 * passed, not written again. 0, or -errno.
 */
static int free_slots(struct ex_mount *em, struct ex_node *d, uint32_t count, uint32_t *index)
{
    uint32_t per_sector = BLOCK_SECTOR_SIZE / 32;
    uint32_t i = 0, run = 0, run_start = 0;
    int end_seen = 0;
    uint8_t raw[32];

    raw[0] = 0;
    for (;;) {
        int rc = dir_entry(em, d, i, raw);

        if (rc < 0) {
            return rc;
        }
        if (rc == 0) {
            rc = dir_grow(em, d);
            if (rc != 0) {
                return rc;
            }
            continue;
        }
        if (raw[0] == 0x00) {
            end_seen = 1; /* every entry from here on is free */
        }
        if (end_seen || !(raw[0] & 0x80)) {
            if (run == 0) {
                if (i % per_sector == per_sector - 1) {
                    if (raw[0] == 0x00) {
                        uint8_t filler[32];

                        k_memset(filler, 0, sizeof(filler));
                        filler[0] = 0x05;
                        rc = dir_write(em, d, i, filler, 1);
                        if (rc != 0) {
                            return rc;
                        }
                    }
                    i++;
                    continue;
                }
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
}

/**
 * Build in the mount's buffer the set of a new file or directory `name`:
 * the file entry, its three times the present with each UTC offset valid
 * and zero; the stream, with `first` and with `length` as both lengths; and
 * the name entries. The entry count in `*count`; 0, -EINVAL for a name FAT
 * cannot store, -ENAMETOOLONG, or -EIO.
 */
static int set_build(struct ex_mount *em, const char *name, int is_dir, uint32_t first,
                     uint64_t length, uint32_t *count)
{
    uint16_t units[FAT_NAME_UNITS];
    uint32_t n, k, i, entries;
    uint16_t hash;
    uint8_t *f = em->setbuf, *st = em->setbuf + 32;
    uint8_t tenth;
    uint32_t now;
    int rc = fat_name_units(name, units, &n);

    if (rc != 0) {
        return rc;
    }
    rc = name_hash(em, units, n, &hash);
    if (rc != 0) {
        return rc;
    }
    entries = 2 + (n + 14) / 15;
    k_memset(em->setbuf, 0, entries * 32);
    now = ex_stamp_now(&tenth);
    f[0] = 0x85;
    f[1] = (uint8_t)(entries - 1);
    f[4] = (uint8_t)(is_dir ? ATTR_DIRECTORY : 0x20);
    for (i = 0; i < 4; i++) {
        f[8 + i] = f[12 + i] = f[16 + i] = (uint8_t)(now >> (8 * i));
    }
    f[20] = f[21] = tenth;
    f[22] = f[23] = f[24] = 0x80; /* UTC, the offset valid and zero */
    st[0] = 0xC0;
    st[1] = FLAG_ALLOC_POSSIBLE;
    st[3] = (uint8_t)n;
    st[4] = (uint8_t)hash;
    st[5] = (uint8_t)(hash >> 8);
    for (i = 0; i < 8; i++) {
        st[8 + i] = st[24 + i] = (uint8_t)(length >> (8 * i));
    }
    st[20] = (uint8_t)first;
    st[21] = (uint8_t)(first >> 8);
    st[22] = (uint8_t)(first >> 16);
    st[23] = (uint8_t)(first >> 24);
    for (i = 0; i < (n + 14) / 15; i++) {
        uint8_t *ne = em->setbuf + (2 + i) * 32;

        ne[0] = 0xC1;
        for (k = 0; k < 15 && i * 15 + k < n; k++) {
            ne[2 + k * 2] = (uint8_t)units[i * 15 + k];
            ne[3 + k * 2] = (uint8_t)(units[i * 15 + k] >> 8);
        }
    }
    *count = entries;
    return 0;
}

/** Find the set named `name` in `d`: the name is converted to UTF-16 and
 * hashed, and compared with each set of the same length and hash by its
 * up-cased units. 1 with it in `set`, 0 when there is none or FAT cannot store
 * the name, -ENAMETOOLONG, or -EIO. Under `names`. */
static int find_set(struct ex_mount *em, struct ex_node *d, const char *name, struct ex_set *set)
{
    uint16_t units[FAT_NAME_UNITS];
    uint32_t n, cursor = 0;
    uint16_t hash;
    int rc = fat_name_units(name, units, &n);

    if (rc != 0) {
        return rc == -EINVAL ? 0 : rc;
    }
    rc = name_hash(em, units, n, &hash);
    if (rc != 0) {
        return rc;
    }
    for (;;) {
        int same;

        rc = dir_scan(em, d, &cursor, set);
        if (rc <= 0) {
            return rc;
        }
        if (set->count != n || le16(set->stream + 4) != hash) {
            continue;
        }
        rc = units_match(em, set->units, units, n, &same);
        if (rc != 0) {
            return rc;
        }
        if (same) {
            return 1;
        }
    }
}

/** The byte offset on the volume of entry `index` of `d` in `*off`: 0, or
 * -errno. */
static int entry_offset(struct ex_mount *em, struct ex_node *d, uint32_t index, uint64_t *off)
{
    uint32_t per = cluster_bytes(em) / 32;
    uint32_t c;
    int rc = chain_at(em, d, d->first, d->nofat, d->length, index / per, &c);

    if (rc != 0) {
        return rc == -ENXIO ? -EIO : rc;
    }
    *off = cluster_offset(em, c) + (uint64_t)(index % per) * 32;
    return 0;
}

/** Start the change of names in `em->change` (fatchange.h). */
static struct fat_change *change_begin(struct ex_mount *em)
{
    fat_change_begin(&em->change, em->dev, "exfat");
    return &em->change;
}

/** Add the `count` entries from `index` of `d`, in one sector, to the change
 * `c`. 0, or -errno. */
static int change_add_entries(struct ex_mount *em, struct fat_change *c, struct ex_node *d,
                              uint32_t index, uint32_t count)
{
    uint64_t off;
    int rc = entry_offset(em, d, index, &off);

    return rc != 0 ? rc : fat_change_add(c, off, count * 32);
}

/** Add the file entry at `index` of `d` to the change `c`, to be in use with
 * `use` and out of use without it, which unpublishes its set. 0, or -errno. */
static int change_add_use(struct ex_mount *em, struct fat_change *c, struct ex_node *d,
                          uint32_t index, int use)
{
    int rc = change_add_entries(em, c, d, index, 1);

    if (rc == 0) {
        c->s[c->n - 1].now[0] = use ? 0x85 : 0x05;
    }
    return rc;
}

/** `fat_change_write` of `c`, which empties the mount's directory copy. */
static int change_write(struct ex_mount *em, struct fat_change *c, int durable)
{
    int rc = fat_change_write(c, durable);

    em->dir_block_held = 0;
    return rc;
}

/**
 * Unpublish the set of `count` entries at entry `index` of `d`: its file
 * entry is written inactive. When a secondary lies in another sector, a flush
 * comes after that, before `secondaries_retire`: a drive that holds writes may
 * put sectors on the medium in any order, so without it a secondary's change
 * could land first, under a file entry still in use. 0, or -errno with the set
 * as it was.
 */
static int set_retire(struct ex_mount *em, struct ex_node *d, uint32_t index, uint32_t count)
{
    uint32_t per_sector = BLOCK_SECTOR_SIZE / 32;
    struct fat_change *c = change_begin(em);
    int rc = change_add_use(em, c, d, index, 0);

    return rc != 0 ? rc
                   : change_write(em, c, (index + count - 1) / per_sector != index / per_sector);
}

/** Write the secondaries of the set of `count` entries at `index` of `d`
 * inactive, once its file entry is so on the medium. 0, or -errno with some of
 * them left, which name nothing and which readers pass over. */
static int secondaries_retire(struct ex_mount *em, struct ex_node *d, uint32_t index,
                              uint32_t count)
{
    uint32_t k;

    for (k = 1; k < count; k++) {
        uint8_t raw[32];
        int rc = dir_entry(em, d, index + k, raw);

        if (rc <= 0) {
            return rc == 0 ? -EIO : rc;
        }
        raw[0] &= 0x7F;
        rc = dir_write(em, d, index + k, raw, 1);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

/** Write the set in the mount's buffer, `count` entries, published to entry
 * `index` of `d` (`set_store`). 0, or -errno with the entries of the file
 * entry's sector as they were, so that what was published there still is and
 * the new set is not; `*stuck` is then whether the medium may have it all the
 * same. */
static int set_publish(struct ex_mount *em, struct ex_node *d, uint32_t index, uint32_t count,
                       int *stuck)
{
    uint32_t per_sector = BLOCK_SECTOR_SIZE / 32;
    uint32_t n = per_sector - index % per_sector;
    uint64_t off;
    int rc = entry_offset(em, d, index, &off);

    *stuck = 0;
    if (n > count) {
        n = count;
    }
    if (rc == 0) {
        rc = ex_read_bytes(em, off, em->kept, n * 32);
    }
    if (rc != 0) {
        return rc;
    }
    rc = set_store(em, d, index, count, 1);
    if (rc != 0) {
        *stuck = fat_put_back(em->dev, "exfat", off, em->kept, n * 32) != 0;
        em->dir_block_held = 0;
    }
    return rc;
}

/** `set_publish` of a new set in free entries. After a failure its secondaries
 * are out of use too, when they could be written. */
static int set_add(struct ex_mount *em, struct ex_node *d, uint32_t index, uint32_t count,
                   int *stuck)
{
    int rc = set_publish(em, d, index, count, stuck);

    if (rc != 0) {
        (void)secondaries_retire(em, d, index, count);
    }
    return rc;
}

/** Whether a change may be made in directory `d`: 0, -ENOENT when it was
 * removed, -EROFS when it is frozen, or -EIO. */
static int dir_changes(struct ex_mount *em, struct ex_node *d)
{
    int rc = d->unlinked ? -ENOENT : dir_frozen(em, d);

    return rc > 0 ? -EROFS : rc;
}

/** Begin a change of the names in `d` on `mnt`, whose namespace lock the VFS
 * holds: 0 with `names` held, for `names_end`, or with nothing held -EROFS on a
 * read-only mount, or `dir_changes`'s error. */
static int names_begin(struct vfs_mount *mnt, struct ex_mount *em, struct ex_node *d)
{
    int rc;

    if (!em->writable || (mnt->flags & VFS_MS_RDONLY)) {
        return -EROFS;
    }
    assert_locked(mnt);
    sleep_lock_take(&em->names);
    rc = dir_changes(em, d);
    if (rc != 0) {
        sleep_lock_give(&em->names);
    }
    return rc;
}

/** End the change `names_begin` began, and pass on its answer `rc`. */
static int names_end(struct ex_mount *em, int rc)
{
    sleep_lock_give(&em->names);
    return rc;
}

/** A node for the reads of the directory that `set` names, in `sub`. */
static void dir_of_set(const struct ex_set *set, struct ex_node *sub)
{
    k_memset(sub, 0, sizeof(*sub));
    sub->is_dir = 1;
    sub->first = le32(set->stream + 20);
    sub->length = le64(set->stream + 24);
    sub->nofat = (set->stream[1] & FLAG_NO_FAT_CHAIN) != 0;
}

/** Whether `d` holds an in-use file entry, into `*has`; 0, or -EIO. */
static int dir_has_entries(struct ex_mount *em, struct ex_node *d, int *has)
{
    uint32_t i = 0;

    for (;;) {
        uint8_t raw[32];
        int rc = dir_entry(em, d, i, raw);

        if (rc < 0) {
            return rc;
        }
        if (rc == 0 || raw[0] == 0x00) {
            *has = 0;
            return 0;
        }
        if (raw[0] == 0x85) {
            *has = 1;
            return 0;
        }
        i++;
    }
}

/* ---- the mutating operations ---- */

/** `ex_create` in `d`, under `names`. A set whose node the heap has no room for
 * is taken out of use again. */
static int create_in(struct ex_mount *em, struct ex_node *d, const char *name, void **node)
{
    struct ex_set set;
    uint32_t count, index;
    struct ex_node *n;
    int stuck, rc = find_set(em, d, name, &set);

    if (rc < 0) {
        return rc;
    }
    if (rc == 1) {
        return -EEXIST;
    }
    rc = set_build(em, name, 0, 0, 0, &count);
    if (rc != 0) {
        return rc;
    }
    rc = free_slots(em, d, count, &index);
    if (rc != 0) {
        return rc;
    }
    rc = set_add(em, d, index, count, &stuck);
    if (rc != 0) {
        return rc;
    }
    k_memcpy(set.file, em->setbuf, 32);
    k_memcpy(set.stream, em->setbuf + 32, 32);
    set.index = index;
    set.entries = count;
    n = node_for(em, d, &set);
    if (!n) {
        if (set_retire(em, d, index, count) == 0) {
            (void)secondaries_retire(em, d, index, count);
        }
        return -ENOMEM;
    }
    *node = n;
    return 0;
}

/**
 * The `create` of `vfs_ops`: a new empty file `name` in `dir`, the root for
 * NULL, its set built, given room and published. `mode` is not kept, since
 * the mode comes from the mount. The caller holds the mount's namespace
 * lock. 0 with the node held, -EEXIST, -EROFS, -ENOSPC, -EINVAL for a name
 * FAT cannot store, -ENAMETOOLONG, -ENOENT in a removed directory, -ENOMEM, or
 * -EIO.
 */
static int ex_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, void **node)
{
    struct ex_mount *em = em_of(mnt);
    struct ex_node *d = dir ? dir : mnt->root;
    int rc = names_begin(mnt, em, d);

    (void)mode;
    return rc != 0 ? rc : names_end(em, create_in(em, d, name, node));
}

/**
 * `ex_mkdir` in `d`, under `names`: a new directory `name`. Its one cluster is
 * taken, zeroed through and ended first, and the set naming it written last, so
 * a crash between leaves the cluster lost and names nothing. A failure frees
 * the cluster, unless the medium may have the set, whose directory it then
 * stays.
 */
static int mkdir_in(struct ex_mount *em, struct ex_node *d, const char *name)
{
    struct ex_set set;
    uint32_t count, index = 0, c, unused;
    int stuck, rc = find_set(em, d, name, &set);

    if (rc < 0) {
        return rc;
    }
    if (rc == 1) {
        return -EEXIST;
    }
    rc = alloc_run(em, 1, 2, 0, &c, &unused);
    if (rc != 0) {
        return rc;
    }
    rc = set_build(em, name, 1, c, cluster_bytes(em), &count);
    if (rc == 0) {
        rc = free_slots(em, d, count, &index);
    }
    if (rc != 0) {
        free_chain(em, c, 0, 0);
        return rc;
    }
    rc = set_add(em, d, index, count, &stuck);
    if (rc != 0 && !stuck) {
        free_chain(em, c, 0, 0);
    }
    return rc;
}

/** The `mkdir` of `vfs_ops`: a new directory `name` in `dir`, the root for
 * NULL. `mode` is not kept. The caller holds the mount's namespace lock. 0, or
 * the errors of `ex_create`. */
static int ex_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode)
{
    struct ex_mount *em = em_of(mnt);
    struct ex_node *d = dir ? dir : mnt->root;
    int rc = names_begin(mnt, em, d);

    (void)mode;
    return rc != 0 ? rc : names_end(em, mkdir_in(em, d, name));
}

/** Let go of the clusters that the stream of the set `set`, found in `d`, named
 * until now: they are freed, or left for the last put of the node in memory,
 * which is marked unlinked. 0, or -errno. */
static int stream_goes(struct ex_mount *em, struct ex_node *d, const struct ex_set *set)
{
    uint32_t dir_cluster = d->first == em->root ? 0 : d->first;
    int is_dir = (le16(set->file + 4) & ATTR_DIRECTORY) != 0;
    uint32_t first = le32(set->stream + 20);

    if (node_unlinks(em, is_dir, dir_cluster, set->index, first, d) || !first) {
        return 0;
    }
    return free_chain(em, first, (set->stream[1] & FLAG_NO_FAT_CHAIN) != 0, le64(set->stream + 24));
}

/**
 * Clear what is left of set `set` of `d`, which `set_retire` or a rename has
 * unpublished: its secondaries, and its clusters. A vendor
 * allocation's are freed at once, since they go with the set whoever wrote
 * it and nothing else would ever free them, and the stream's go as
 * `stream_goes` says. A step that fails leaves entries that name nothing or
 * clusters that nothing names, and the others are done all the same, the mark
 * above all: a node without it would store its lengths where its entries were,
 * which may be another file's by then. 0, or the first -errno.
 */
static int set_clear(struct ex_mount *em, struct ex_node *d, const struct ex_set *set)
{
    int rc, first_rc = secondaries_retire(em, d, set->index, set->entries);
    uint32_t k;

    for (k = 2; k < set->entries; k++) {
        uint8_t e[32];

        rc = dir_entry(em, d, set->index + k, e);
        if (rc == 0) {
            break;
        }
        if (rc > 0) {
            rc = (e[0] & 0x7F) == 0x61 && (e[1] & FLAG_ALLOC_POSSIBLE) && le32(e + 20) != 0
                     ? free_chain(em, le32(e + 20), (e[1] & FLAG_NO_FAT_CHAIN) != 0, le64(e + 24))
                     : 0;
        }
        if (first_rc == 0) {
            first_rc = rc;
        }
    }
    rc = stream_goes(em, d, set);
    return first_rc != 0 ? first_rc : rc;
}

/** `ex_unlink` in `d`, under `names`. */
static int unlink_in(struct ex_mount *em, struct ex_node *d, const char *name)
{
    struct ex_set set;
    int rc = find_set(em, d, name, &set);

    if (rc <= 0) {
        return rc < 0 ? rc : -ENOENT;
    }
    if (le16(set.file + 4) & ATTR_DIRECTORY) {
        return -EISDIR;
    }
    rc = set_retire(em, d, set.index, set.entries);
    return rc != 0 ? rc : set_clear(em, d, &set);
}

/**
 * The `unlink` of `vfs_ops`: the file `name` in `dir`, the root for NULL,
 * unpublished by `set_retire` and its clusters freed by `set_clear`. The
 * caller holds the mount's namespace lock. 0, -ENOENT, -EISDIR, -EROFS, or
 * -errno.
 */
static int ex_unlink(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct ex_mount *em = em_of(mnt);
    struct ex_node *d = dir ? dir : mnt->root;
    int rc = names_begin(mnt, em, d);

    return rc != 0 ? rc : names_end(em, unlink_in(em, d, name));
}

/** `ex_rmdir` in `d`, under `names`. */
static int rmdir_in(struct ex_mount *em, struct ex_node *d, const char *name)
{
    struct ex_set set;
    struct ex_node sub;
    int has, rc = find_set(em, d, name, &set);

    if (rc <= 0) {
        return rc < 0 ? rc : -ENOENT;
    }
    if (!(le16(set.file + 4) & ATTR_DIRECTORY)) {
        return -ENOTDIR;
    }
    dir_of_set(&set, &sub);
    rc = dir_has_entries(em, &sub, &has);
    if (rc != 0) {
        return rc;
    }
    if (has) {
        return -ENOTEMPTY;
    }
    rc = dir_changes(em, &sub);
    if (rc == 0) {
        rc = set_retire(em, d, set.index, set.entries);
    }
    return rc != 0 ? rc : set_clear(em, d, &set);
}

/**
 * The `rmdir` of `vfs_ops`: the directory `name` in `dir`, the root for
 * NULL, unpublished and its clusters freed as `ex_unlink` does a file's, at the
 * last put of one that a description or a working directory holds. -ENOTEMPTY
 * for one with an in-use file entry, and -EROFS for a frozen one. The caller
 * holds the mount's namespace lock. 0, -ENOENT, -ENOTDIR, or -errno.
 */
static int ex_rmdir(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct ex_mount *em = em_of(mnt);
    struct ex_node *d = dir ? dir : mnt->root;
    int rc = names_begin(mnt, em, d);

    return rc != 0 ? rc : names_end(em, rmdir_in(em, d, name));
}

/** Whether the directory whose first cluster is `dir`, 0 for the root, is
 * the directory at `anc` or lies under it, climbing by the parents the nodes
 * remember and by `find_dir` for a node not in memory: 1, 0, or `find_dir`'s
 * -errno. */
static int is_under(struct ex_mount *em, uint32_t dir, uint32_t anc)
{
    uint32_t steps = 0;

    while (dir != 0 && steps++ < em->clusters) {
        struct ex_node *n;
        uint32_t parent;

        if (dir == anc) {
            return 1;
        }
        n = node_find(em, 1, 0, 0, dir);
        if (!n) {
            int rc = find_dir(em, em->mnt->root, dir, &n);

            if (rc != 0) {
                return rc;
            }
        }
        parent = n->parent;
        ex_put(em->mnt, n);
        dir = parent;
    }
    return 0;
}

/** Whether a rename may rewrite the set `src` in place as a new set of
 * `count` entries with a name of `nlen` units: the counts agree, and the
 * file and stream entries and the name entries of both names lie in one
 * sector, which `set_store` writes at once. Otherwise its separate
 * secondary writes could leave a name entry where the other name has a
 * benign secondary, or the new name under the old hash, faults the
 * dirty-volume check cannot repair. */
static int fits_in_place(const struct ex_set *src, uint32_t count, uint32_t nlen)
{
    uint32_t per_sector = BLOCK_SECTOR_SIZE / 32, sector = src->index / per_sector;
    uint32_t old_last = src->index + 1 + (src->count + 14) / 15;
    uint32_t new_last = src->index + 1 + (nlen + 14) / 15;

    return count == src->entries && old_last / per_sector == sector &&
           new_last / per_sector == sector;
}

/**
 * Build in the mount's buffer the set a rename of `src`, in directory `d`,
 * to `name` writes: the source's file and stream entries with the new
 * name's length and hash, the new name entries, and the source's benign
 * secondaries. Nothing is written to the directory. The entry count in
 * `*count`; 0, -ENAMETOOLONG for a name whose entries would take the set
 * past the format's 256, -EINVAL for a name FAT cannot store, or -EIO.
 */
static int rename_build(struct ex_mount *em, struct ex_node *d, const struct ex_set *src,
                        const char *name, int is_dir, uint32_t *count)
{
    uint8_t stream[32];
    uint32_t k, n, src_names = 2 + (src->count + 14) / 15;
    int rc = set_build(em, name, is_dir, 0, 0, &n);

    if (rc != 0) {
        return rc;
    }
    k_memcpy(stream, src->stream, 32);
    stream[3] = em->setbuf[32 + 3];
    stream[4] = em->setbuf[32 + 4];
    stream[5] = em->setbuf[32 + 5];
    k_memcpy(em->setbuf, src->file, 32);
    k_memcpy(em->setbuf + 32, stream, 32);
    for (k = src_names; k < src->entries && n < 256; k++) {
        rc = dir_entry(em, d, src->index + k, em->setbuf + n * 32);
        if (rc <= 0) {
            return rc == 0 ? -EIO : rc;
        }
        n++;
    }
    if (k < src->entries) {
        return -ENAMETOOLONG;
    }
    em->setbuf[1] = (uint8_t)(n - 1);
    *count = n;
    return 0;
}

/** Whether a rename of `src` over `dst` may give the set `dst` the file of
 * `src` by its file and stream entries alone: neither set has a secondary past
 * its name, which would stay with the wrong file. */
static int replaces_in_place(const struct ex_set *src, const struct ex_set *dst)
{
    return src->entries == 2 + (src->count + 14) / 15 && dst->entries == 2 + (dst->count + 14) / 15;
}

/* A rename that gives the file another set. */
struct ex_move {
    struct ex_node *od, *nd;        /* the old directory and the new one */
    const struct ex_set *src, *dst; /* the source's set in `od`, and the replaced one in `nd`
                                       or NULL */
    struct ex_node *node;           /* the source's node, held by the caller, or NULL */
    int is_dir;                     /* whether the source is a directory */
    uint32_t index;                 /* the set that is to name the file, in `nd` */
    uint32_t count;                 /* its entries when it is a new one, or 0 for the set
                                       `dst`, which keeps its name */
};

/** Find room in `nd` for the new set of the rename `m`, which is in `setbuf`,
 * and write it there with its file entry inactive. 0; -EIO when the room found
 * lies inside the destination's set; or -errno. */
static int move_place(struct ex_mount *em, struct ex_move *m)
{
    int rc = free_slots(em, m->nd, m->count, &m->index);

    if (rc != 0) {
        return rc;
    }
    if (m->dst && m->dst->index >= m->index && m->dst->index < m->index + m->count) {
        return -EIO;
    }
    rc = set_store(em, m->nd, m->index, m->count, 0);
    if (rc != 0) {
        (void)secondaries_retire(em, m->nd, m->index, m->count);
    }
    return rc;
}

/** Add to the change `c` the file and stream entries of the set that the rename
 * `m` replaces, with the source's file under the name they have: its spelling,
 * its hash and its name entries stay. They are one place, or, in a set that
 * another writer made across two sectors, the stream entry's and then the file
 * entry's: between the two the set names the new file with a wrong checksum
 * alone, which the dirty-volume check writes again. 0, or -errno. */
static int change_add_replaced(struct ex_mount *em, struct fat_change *c, const struct ex_move *m)
{
    uint32_t per_sector = BLOCK_SECTOR_SIZE / 32, index = m->dst->index, count;
    int apart = index % per_sector == per_sector - 1;
    int rc = set_load(em, m->nd, index, &count);

    if (rc == 0 && apart) {
        rc = change_add_entries(em, c, m->nd, index + 1, 1);
    }
    if (rc == 0) {
        rc = change_add_entries(em, c, m->nd, index, apart ? 1 : 2);
    }
    if (rc != 0) {
        return rc;
    }
    k_memcpy(em->setbuf, m->src->file, 32);
    em->setbuf[1] = (uint8_t)(count - 1);
    k_memcpy(em->setbuf + 32, m->src->stream, 32);
    k_memcpy(em->setbuf + 32 + 3, m->dst->stream + 3, 3);
    set_seal(em, count);
    if (apart) {
        k_memcpy(c->s[c->n - 2].now, em->setbuf + 32, 32);
    }
    k_memcpy(c->s[c->n - 1].now, em->setbuf, apart ? 32 : 64);
    return 0;
}

/** Move the source's node to the set the rename `m` gave its file, and a file's
 * watches with it, also with no node, and tell the walks (`vfs_seq_dir_moved`)
 * of a directory that was in another one, also one with no node, since a `..`
 * from below finds it by its cluster (`lookup_up`). Under `names`. */
static void node_moves(struct ex_mount *em, const struct ex_move *m)
{
    uint32_t dir_cluster = m->nd->first == em->root ? 0 : m->nd->first;
    struct ex_node *n = m->node;
    uint32_t flags = spin_lock_irqsave(&em->lock);

    if (n) {
        n->dir_cluster = dir_cluster;
        n->index = m->index;
        if (m->is_dir) {
            n->parent = dir_cluster;
        }
    }
    if (!m->is_dir) {
        file_renumbered(em, m->od->first == em->root ? 0 : m->od->first, m->src->index, dir_cluster,
                        m->index);
    }
    spin_unlock_irqrestore(&em->lock, flags);
    if (m->is_dir && m->od->first != m->nd->first) {
        vfs_seq_dir_moved();
    }
}

/**
 * Make the rename `m`: take the source's file entry out of use, and then give
 * the file its new name, by the replaced set's entries (`change_add_replaced`),
 * so that a stop finds that name with the old file or with the new one, or by
 * the file entry of the new set, which `move_place` wrote; a replaced set that
 * could not be kept is taken out of use just before that. Each is on the medium
 * before the next, and the last before the rename returns, since until then the
 * medium may have no name for the file. A step that fails has them all put back
 * (`fat_change_write`), and both files keep their names and their bytes. Then
 * the node moves, and what the replaced set named and the source's secondaries
 * go; what fails there is answered, with the rename done. 0, or the first
 * -errno.
 */
static int rename_moves(struct ex_mount *em, const struct ex_move *m)
{
    struct fat_change *c = change_begin(em);
    int late, rc = change_add_use(em, c, m->od, m->src->index, 0);

    if (rc == 0 && m->dst && m->count) {
        rc = change_add_use(em, c, m->nd, m->dst->index, 0);
    }
    if (rc == 0) {
        rc = m->count ? change_add_use(em, c, m->nd, m->index, 1) : change_add_replaced(em, c, m);
    }
    if (rc == 0) {
        rc = change_write(em, c, 1);
    }
    if (rc != 0) {
        if (m->count) {
            (void)secondaries_retire(em, m->nd, m->index, m->count);
        }
        return rc;
    }
    if (m->dst) {
        rc = m->count ? set_clear(em, m->nd, m->dst) : stream_goes(em, m->nd, m->dst);
    }
    node_moves(em, m);
    late = secondaries_retire(em, m->od, m->src->index, m->src->entries);
    return rc != 0 ? rc : late;
}

/**
 * `ex_rename` of `oldname` in `od` to `newname` in `nd`, under `names`.
 *
 * A destination of the same kind is replaced, a directory only when it is
 * empty, and a rename to another spelling of the
 * source's own name changes nothing. A rename within one directory, to a
 * name no other set has and with as many entries as before, whose file,
 * stream and name entries lie in one sector (`fits_in_place`), rewrites
 * those entries in one write by `set_store`. One over a destination gives the
 * destination's set the source's file (`replaces_in_place`). Any other finds
 * room first, so that -ENOSPC changes nothing, and makes a set there. In both
 * the source's set goes first (`rename_moves`), and a replaced destination's
 * clusters wait for its holders as on an unlink. A crash between the source's
 * retirement and the publication leaves the chain with no name, as lost
 * clusters, where the other order could leave two names on one chain.
 *
 * A new set has the source's file and stream entries, so the times, the
 * chain and the flags stay, and its benign secondaries, a vendor allocation
 * among them, after the new name entries; a new name that would take the
 * set past the format's 256 entries is -ENAMETOOLONG before any write. A
 * node in memory moves to the new place, and is held through the writes,
 * which sleep, so that a last close meanwhile cannot free it.
 *
 * Returns 0, -ENOENT, -ENOTDIR, -EISDIR, -ENOTEMPTY, -EROFS for a frozen
 * directory, -EINVAL for a directory moved below
 * itself or a name FAT cannot store, -ENAMETOOLONG, -ENOSPC, -EIO when the
 * room found lies inside the destination's set, or -errno.
 */
static int rename_in(struct ex_mount *em, struct ex_node *od, const char *oldname,
                     struct ex_node *nd, const char *newname)
{
    uint32_t od_cluster = od->first == em->root ? 0 : od->first;
    uint32_t nd_cluster = nd->first == em->root ? 0 : nd->first;
    struct ex_set src, dst;
    struct ex_move m;
    int is_dir, dst_exists, stuck, rc = dir_changes(em, nd);

    if (rc != 0) {
        return rc;
    }
    rc = find_set(em, od, oldname, &src);
    if (rc < 0) {
        return rc;
    }
    if (rc == 0) {
        return -ENOENT;
    }
    is_dir = (le16(src.file + 4) & ATTR_DIRECTORY) != 0;
    rc = find_set(em, nd, newname, &dst);
    if (rc < 0) {
        return rc;
    }
    dst_exists = rc == 1;
    if (dst_exists) {
        int dst_dir = (le16(dst.file + 4) & ATTR_DIRECTORY) != 0;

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
            struct ex_node sub;
            int has;

            dir_of_set(&dst, &sub);
            rc = dir_has_entries(em, &sub, &has);
            if (rc != 0) {
                return rc;
            }
            if (has) {
                return -ENOTEMPTY;
            }
            rc = dir_changes(em, &sub);
            if (rc != 0) {
                return rc;
            }
        }
    }
    if (is_dir) {
        struct ex_node sub;

        dir_of_set(&src, &sub);
        rc = dir_changes(em, &sub);
        if (rc != 0) {
            return rc;
        }
        if (od_cluster != nd_cluster) {
            rc = is_under(em, nd_cluster, sub.first);
            if (rc < 0) {
                return rc;
            }
            if (rc) {
                return -EINVAL;
            }
        }
    }
    m.od = od;
    m.nd = nd;
    m.src = &src;
    m.dst = dst_exists ? &dst : NULL;
    m.node = node_find(em, is_dir, od_cluster, src.index, le32(src.stream + 20));
    m.is_dir = is_dir;
    m.count = 0;
    if (dst_exists && replaces_in_place(&src, &dst)) {
        m.index = dst.index;
        rc = 0;
    } else {
        rc = rename_build(em, od, &src, newname, is_dir, &m.count);
        if (rc == 0 && od_cluster == nd_cluster && !dst_exists &&
            fits_in_place(&src, m.count, em->setbuf[32 + 3])) {
            rc = set_publish(em, od, src.index, m.count, &stuck);
            goto out;
        }
        if (rc == 0) {
            rc = move_place(em, &m);
        }
    }
    if (rc == 0) {
        rc = rename_moves(em, &m);
    }
out:
    if (m.node) {
        ex_put(em->mnt, m.node);
    }
    return rc;
}

/** The `rename` of `vfs_ops`: `oldname` in `olddir` to `newname` in `newdir`,
 * either directory NULL for the root. The caller holds the mount's namespace
 * lock. -EROFS for a read-only mount, or `rename_in`'s answer. */
static int ex_rename(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                     const char *newname)
{
    struct ex_mount *em = em_of(mnt);
    struct ex_node *od = olddir ? olddir : mnt->root;
    int rc = names_begin(mnt, em, od);

    if (rc != 0) {
        return rc;
    }
    return names_end(em, rename_in(em, od, oldname, newdir ? newdir : mnt->root, newname));
}

/** Copy `count` bytes from `buf`, or zeros for NULL, to offset `off` of
 * node `n`'s data, through its chain, into the cache for a later sync of
 * the file whose first cluster is `file`; 0, or -errno. */
static int put_file_bytes(struct ex_mount *em, struct ex_node *n, uint32_t file, uint64_t off,
                          const uint8_t *buf, uint32_t count)
{
    uint32_t cbytes = cluster_bytes(em);

    while (count > 0) {
        uint32_t in = (uint32_t)(off & (cbytes - 1));
        uint32_t take = cbytes - in;
        uint32_t c;
        int rc;

        if (take > count) {
            take = count;
        }
        rc = chain_at(em, n, n->first, n->nofat, n->length, (uint32_t)(off >> (9 + em->spc_shift)),
                      &c);
        if (rc != 0) {
            return rc == -ENXIO ? -EIO : rc;
        }
        rc = ex_write_file(em, c, in, buf, take, file);
        if (rc != 0) {
            return rc;
        }
        if (buf) {
            buf += take;
        }
        off += take;
        count -= take;
    }
    return 0;
}

/** Make node `n`'s chain one the FAT describes, for a file about to grow: a
 * contiguous run is written into the FAT and synced, and NoFatChain cleared
 * and published; a file with no clusters has the flag cleared in memory
 * alone. 0, or -errno. */
static int chain_convert(struct ex_mount *em, struct ex_node *n)
{
    int rc;

    if (!n->nofat || n->first == 0) {
        n->nofat = 0;
        return 0;
    }
    rc = chain_into_fat(em, n->first, n->length);
    if (rc != 0) {
        return rc;
    }
    n->nofat = 0;
    return node_publish(em, n);
}

/** Set node `n`'s modification time to the present, with its UTC offset
 * valid and zero. */
static void stamp_mtime(struct ex_node *n)
{
    uint8_t tenth;
    uint32_t now = ex_stamp_now(&tenth);
    uint32_t flags = spin_lock_irqsave(&n->em->lock);

    n->mtime = now;
    n->m10 = tenth;
    n->moff = 0x80;
    spin_unlock_irqrestore(&n->em->lock, flags);
}

/** Zero the gap a write at `offset` leaves past `n`'s valid length, as far as
 * the file's `held` bytes of clusters reach, into the chain from `file`, in
 * pieces of 1 GiB, since the gap can be longer than a 32-bit count. */
static int zero_gap(struct ex_mount *em, struct ex_node *n, uint32_t file, uint64_t held,
                    uint64_t offset)
{
    uint64_t gap_end = held < offset ? held : offset;
    uint64_t at = n->valid;

    while (at < gap_end) {
        uint64_t left = gap_end - at;
        uint32_t piece = left > 0x40000000u ? 0x40000000u : (uint32_t)left;
        int rc = put_file_bytes(em, n, file, at, 0, piece);

        if (rc != 0) {
            return rc;
        }
        at += piece;
    }
    return 0;
}

/**
 * The `write` of `vfs_ops`: `count` bytes from `buf` at `offset`, under the
 * mount's namespace lock, which this takes.
 *
 * The clusters the write needs past the file's are counted against the free
 * count before anything is written, a demand for more clusters than the
 * volume has being -ENOSPC before the count is cut to 32 bits; then a
 * contiguous file's run is put into the FAT, and a new run taken and zeroed
 * in the cache. A write that begins past ValidDataLength first zeroes the
 * gap within the file's old clusters, the part inside the last of them
 * included, in pieces of 1 GiB, since the gap can be longer than a 32-bit
 * count; the new run's zeros are its own fill. The bytes go into the cache,
 * and `sync_file` puts them and the zeros on the disk; then the run is
 * joined to the chain with one FAT entry and a flush, and the new lengths
 * and modification time published. When the disk refuses some of the bytes,
 * the run is freed and the lengths stay as they were.
 *
 * When the join's write or its flush fails, the old tail is ended again
 * and the run freed, since a failed write through leaves the join dirty in
 * the cache (`bcache_write`) for a later sync to put on the disk; the end
 * reaches the medium at the flush `free_chain` begins with, before a
 * cluster is freed. A tail whose end is not written keeps the run, as a
 * surplus tail the dirty-volume check frees, or lost clusters it counts
 * when the end set in the cache reaches the disk later, rather than a chain
 * that runs into free clusters; so does a publication that fails. The node's
 * place in its chain stays good, since a write changes no cluster the chain
 * had, and the next append walks from there.
 *
 * Returns `count`, -EISDIR, -EFBIG past the format's limit of 2^63 - 1
 * bytes, -EROFS, -ENOSPC, or -errno.
 */
static int32_t ex_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                        uint64_t offset)
{
    struct ex_mount *em = em_of(mnt);
    struct ex_node *n = handle;
    uint32_t cbytes = cluster_bytes(em);
    uint64_t have, needed, end;
    uint32_t run_first = 0, run_last = 0, tail = 0, file;
    int joined = 0;
    struct ex_node run; /* the walk over the new run */
    int rc;

    if (n->is_dir) {
        return -EISDIR;
    }
    if (count == 0) {
        return 0;
    }
    if (offset > EX_FILE_LIMIT || count > EX_FILE_LIMIT - offset) {
        klog(KLOG_WARN, "exfat", "write: offset past the format's limit");
        return -EFBIG;
    }
    rc = begin_write(mnt, em);
    if (rc != 0) {
        return rc;
    }
    assert_locked(mnt);
    end = offset + count;
    have = clusters_of(em, n->length);
    needed = clusters_of(em, end);
    if (needed > have) {
        uint64_t want = needed - have;

        if (want > (uint64_t)em->clusters) {
            rc = -ENOSPC;
            goto out;
        }
        rc = room_for(em, (uint32_t)want);
        if (rc == 0) {
            rc = chain_convert(em, n);
        }
        if (rc == 0) {
            rc = alloc_run(em, (uint32_t)want, 1, have > 0 ? n->first : 0, &run_first, &run_last);
        }
        if (rc != 0) {
            goto out;
        }
    }
    k_memset(&run, 0, sizeof(run));
    run.first = run_first;
    run.length = (uint64_t)(needed - have) * cbytes;
    file = have > 0 ? n->first : run_first;
    rc = zero_gap(em, n, file, have * cbytes, offset);
    if (rc != 0) {
        goto undo;
    }
    if (offset < have * cbytes) {
        uint64_t room = have * cbytes - offset; /* up to 2^32 at the limit */
        uint32_t part = room > count ? count : (uint32_t)room;

        rc = put_file_bytes(em, n, file, offset, buf, part);
        if (rc == 0 && part < count) {
            rc = put_file_bytes(em, &run, file, offset + part - have * cbytes,
                                (const uint8_t *)buf + part, count - part);
        }
    } else {
        rc = put_file_bytes(em, &run, file, offset - have * cbytes, buf, count);
    }
    if (rc != 0) {
        goto undo;
    }
    rc = sync_file(em, n, file);
    if (rc != 0) {
        goto undo;
    }
    if (run_first != 0 && have > 0) {
        rc = chain_at(em, n, n->first, 0, 0, (uint32_t)(have - 1), &tail);
        if (rc == 0) {
            joined = 1;
            rc = fat_set(em, tail, run_first, 1);
        }
        if (rc == 0) {
            rc = bcache_flush(em->dev);
        }
        if (rc != 0) {
            goto undo;
        }
    }
    node_grow(n, have == 0 ? run_first : 0, end > n->length ? end : n->length,
              end > n->valid ? end : n->valid);
    stamp_mtime(n);
    rc = node_publish(em, n);
    if (rc != 0) {
        goto out;
    }
    vfs_ns_unlock(mnt);
    return (int32_t)count;
undo:
    if (joined && fat_set(em, tail, EX_EOC, 1) != 0) {
        goto out;
    }
    if (run_first != 0) {
        free_chain(em, run_first, 0, 0);
    }
out:
    vfs_ns_unlock(mnt);
    return rc;
}

/**
 * Join the run from `run_first` to the tail of `n`'s `have` clusters and
 * flush the join. On a failure the run is freed, after the tail is ended
 * again once the join's write was tried, since a failed write leaves the
 * join dirty in the cache for a later sync; when the end's write fails too,
 * as every write through does on a device whose write or flush failed
 * (`bcache_write`), the join may yet reach the medium, and the run stays
 * allocated, a surplus tail, as a failed `ex_write` leaves it. 0 or -errno.
 */
static int join_run(struct ex_mount *em, struct ex_node *n, uint64_t have, uint32_t run_first)
{
    uint32_t tail;
    int rc = chain_at(em, n, n->first, 0, 0, (uint32_t)(have - 1), &tail);

    if (rc == 0) {
        rc = fat_set(em, tail, run_first, 1);
        if (rc == 0) {
            rc = bcache_flush(em->dev);
        }
        if (rc != 0 && fat_set(em, tail, EX_EOC, 1) != 0) {
            return rc;
        }
    }
    if (rc != 0) {
        free_chain(em, run_first, 0, 0);
    }
    return rc;
}

/**
 * The `truncate` of `vfs_ops`: the file's length made `size`, under the
 * mount's namespace lock, which this takes; both directions set the
 * modification time.
 *
 * A growth takes the clusters it needs past the file's, unzeroed, since
 * ValidDataLength stays where it was and the new range reads as zeros;
 * syncs the run's bits and FAT entries; joins the run to the chain with a
 * flush before the length that counts on it, so a crash cannot leave a
 * chain shorter than its length (`join_run`); and publishes the length. A
 * shrink publishes the shorter lengths, ValidDataLength lowered to `size`
 * when it was past it, and flushes, so that a drive that keeps writes
 * pending cannot free the tail under lengths that still cover it; then it
 * ends the kept chain and frees the rest.
 *
 * Returns 0, -EISDIR, -EFBIG past 2^63 - 1 bytes, -EROFS, -ENOSPC, or
 * -errno.
 */
static int ex_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times)
{
    struct ex_mount *em = em_of(mnt);
    struct ex_node *n = handle;
    uint32_t cbytes = cluster_bytes(em);
    uint64_t have, keep;
    int rc;

    (void)stamp_times;
    if (n->is_dir) {
        return -EISDIR;
    }
    if (size > EX_FILE_LIMIT) {
        klog(KLOG_WARN, "exfat", "truncate: size past the format's limit");
        return -EFBIG;
    }
    rc = begin_write(mnt, em);
    if (rc != 0) {
        return rc;
    }
    assert_locked(mnt);
    have = clusters_of(em, n->length);
    keep = clusters_of(em, size);
    if (size > n->length) {
        uint32_t run_first = 0, run_last = 0;

        if (keep > have) {
            uint64_t want = keep - have;

            if (want > (uint64_t)em->clusters) {
                rc = -ENOSPC;
                goto out;
            }
            rc = room_for(em, (uint32_t)want);
            if (rc == 0) {
                rc = chain_convert(em, n);
            }
            if (rc == 0) {
                rc = alloc_run(em, (uint32_t)want, 0, 0, &run_first, &run_last);
            }
            if (rc != 0) {
                goto out;
            }
            rc = sync_file(em, n, 0);
            if (rc != 0) {
                free_chain(em, run_first, 0, 0);
                goto out;
            }
            if (have > 0) {
                rc = join_run(em, n, have, run_first);
                if (rc != 0) {
                    goto out;
                }
            }
        }
        node_grow(n, have == 0 ? run_first : 0, size, n->valid);
        stamp_mtime(n);
        rc = node_publish(em, n);
        goto out;
    }
    {
        uint32_t cut_first = 0, tail = 0;
        int was_nofat = n->nofat;

        if (keep < have) {
            if (keep > 0) {
                rc = chain_at(em, n, n->first, n->nofat, n->length, (uint32_t)keep, &cut_first);
                if (rc == 0 && !n->nofat) {
                    rc = chain_at(em, n, n->first, 0, 0, (uint32_t)(keep - 1), &tail);
                }
                if (rc != 0) {
                    goto out;
                }
            } else {
                cut_first = n->first;
            }
        }
        node_cut(n, size, keep);
        stamp_mtime(n);
        rc = node_publish(em, n);
        if (rc == 0) {
            rc = bcache_flush(em->dev);
        }
        if (rc != 0) {
            goto out;
        }
        if (keep < have) {
            if (keep > 0 && !was_nofat) {
                rc = fat_set(em, tail, EX_EOC, 1);
                if (rc != 0) {
                    goto out;
                }
            }
            rc = free_chain(em, cut_first, was_nofat, was_nofat ? (have - keep) * cbytes : 0);
        }
    }
out:
    vfs_ns_unlock(mnt);
    return rc;
}

/**
 * The `setattr` of `vfs_ops`: the mode's write bits, kept as the read-only
 * attribute, and the access and modification times; the root, which has no
 * set, changes nothing. A change of owner, group or any other attribute,
 * and a mode that `fat_mode_change` refuses, is -EPERM. A time is
 * a DOS stamp with its UTC offset valid and zero; the stamp counts two
 * seconds, so the modification time's odd second goes in its 10 ms count,
 * whose range of 0 to 199 is for that, and the access time, which has no
 * such count, drops it. Takes the mount's namespace lock. 0, -EPERM,
 * -EROFS, or -errno.
 */
static int ex_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    struct ex_mount *em = em_of(mnt);
    struct ex_node *n = node;
    int read_only = -1;
    uint32_t flags;
    int rc;

    if (((what & VFS_SET_UID) && st->uid != em->uid) ||
        ((what & VFS_SET_GID) && st->gid != em->gid) ||
        (what & ~(VFS_SET_MODE | VFS_SET_ATIME | VFS_SET_MTIME | VFS_SET_CTIME | VFS_SET_UID |
                  VFS_SET_GID))) {
        return -EPERM;
    }
    if (!(what & (VFS_SET_MODE | VFS_SET_ATIME | VFS_SET_MTIME))) {
        return 0; /* no separately stored change time */
    }
    if (what & VFS_SET_MODE) {
        rc = fat_mode_change(em->umask, st->mode, &read_only);
        if (rc != 0) {
            return rc;
        }
    }
    if (n->is_dir && n->first == em->root) {
        return 0;
    }
    rc = begin_write(mnt, em);
    if (rc != 0) {
        return rc;
    }
    assert_locked(mnt);
    flags = spin_lock_irqsave(&em->lock);
    if ((what & VFS_SET_MODE) && read_only == 0) {
        n->attr = (uint16_t)(n->attr & ~ATTR_READ_ONLY);
    } else if ((what & VFS_SET_MODE) && read_only == 1) {
        n->attr |= ATTR_READ_ONLY;
    }
    if (what & VFS_SET_ATIME) {
        uint16_t date, time;

        fat_stamp(st->atime_sec, &date, &time);
        n->atime = ((uint32_t)date << 16) | time;
        n->aoff = 0x80;
    }
    if (what & VFS_SET_MTIME) {
        uint16_t date, time;

        fat_stamp(st->mtime_sec, &date, &time);
        n->mtime = ((uint32_t)date << 16) | time;
        n->m10 = (uint8_t)((uint32_t)st->mtime_nsec / 10000000u % 100u);
        if (fat_epoch(date, time) == st->mtime_sec - 1) {
            n->m10 = (uint8_t)(n->m10 + 100);
        }
        n->moff = 0x80;
    }
    spin_unlock_irqrestore(&em->lock, flags);
    rc = node_publish(em, n);
    vfs_ns_unlock(mnt);
    return rc;
}

/** The `fsync` of `vfs_ops`: the file's dirty blocks and the shared ones
 * written back and flushed under the mount's namespace lock, other files'
 * left dirty; its set was written through by the change that made it. 0, or
 * -errno. */
static int ex_fsync(struct vfs_mount *mnt, void *handle)
{
    struct ex_node *n = handle;
    int rc;

    vfs_ns_lock(mnt);
    rc = sync_file(em_of(mnt), n, n->first);
    vfs_ns_unlock(mnt);
    return rc;
}

/** The `write_data` of `vfs_ops`: `ex_fsync` without the flush. */
static int ex_write_data(struct vfs_mount *mnt, void *handle)
{
    struct ex_node *n = handle;
    int rc;

    vfs_ns_lock(mnt);
    rc = write_file(em_of(mnt), n, n->first);
    vfs_ns_unlock(mnt);
    return rc;
}

/**
 * Write the main boot sector's PercentInUse and then its VolumeFlags through,
 * VolumeDirty set by `dirty`; the backup region is never written, and the
 * boot checksum skips these bytes. The percent goes first, so that the write
 * which clears the dirty bit is the last of the two, and a stop between them
 * leaves the volume dirty with a percent that is already right; it is 0xFF
 * while the free count is not known. 0, or -errno.
 */
static int write_boot_state(struct ex_mount *em, int dirty)
{
    uint8_t flags[2], percent;
    uint32_t used = em->free_known ? em->clusters - em->free_clusters : 0;
    int rc;

    if (em->free_known) {
        uint32_t u = used, c = em->clusters;

        while (c > 42949672u) { /* so that u * 100 stays inside 32 bits */
            c >>= 1;
            u >>= 1;
        }
        percent = c ? (uint8_t)(u * 100u / c) : 0;
    } else {
        percent = 0xFF; /* the specification's "not known" */
    }
    rc = ex_write_bytes(em, 112, &percent, 1, FAT_THROUGH);
    if (rc != 0) {
        return rc;
    }
    flags[0] = (uint8_t)((em->active_fat & 1) | (dirty ? 2 : 0));
    flags[1] = 0;
    return ex_write_bytes(em, 106, flags, 2, FAT_THROUGH);
}

/** The `sync` of `vfs_ops`: on a writable mount that set VolumeDirty,
 * `sync_disk` and then the percent in use written, the bit left set; under
 * the mount's namespace lock. A read-only mount returns 0 without writing
 * metadata. Otherwise 0, or -errno. */
static int ex_sync(struct vfs_mount *mnt)
{
    struct ex_mount *em = em_of(mnt);
    int rc;

    if (!em->writable || (mnt->flags & VFS_MS_RDONLY)) {
        return 0;
    }
    vfs_ns_lock(mnt);
    if (!em->dirty_set) {
        vfs_ns_unlock(mnt);
        return 0;
    }
    rc = sync_disk(em);
    if (rc == 0) {
        rc = write_boot_state(em, 1);
    }
    vfs_ns_unlock(mnt);
    return rc;
}

/** Set VolumeDirty again after a failure to leave the volume clean, all of
 * whose changes the sync before put on the medium. When that fails too the type
 * takes no more changes, which the mark would not cover. */
static void mark_again(struct ex_mount *em)
{
    if (write_boot_state(em, 1) == 0) {
        em->dirty_set = 1;
    } else {
        em->writable = 0;
        refused_end(em->dev);
    }
}

/** The `prepare_unmount` of `vfs_ops`, the clean unmount of a mount that set
 * VolumeDirty: every dirty buffer written, the percent in use, then the
 * dirty bit cleared last. A failure leaves the volume marked dirty and the
 * mount where it was. 0, or -errno. */
static int ex_prepare_unmount(struct vfs_mount *mnt)
{
    struct ex_mount *em = em_of(mnt);
    int rc;

    if (!em->writable || (mnt->flags & VFS_MS_RDONLY) || !em->dirty_set) {
        return 0;
    }
    rc = sync_disk(em);
    if (rc != 0) {
        return rc;
    }
    em->dirty_set = 0;
    rc = write_boot_state(em, 0);
    if (rc != 0) {
        mark_again(em);
    }
    return rc;
}

/**
 * Make the writable mount read-only, with no writer left and its namespace lock
 * held: everything written, the volume marked clean as an unmount leaves it,
 * and the disk flushed. A removed file or directory that is still held
 * prevents it, since its last put frees its clusters: -EBUSY, as on Linux
 * (`s_remove_count`, fs/namespace.c). 0, or -errno with the mount as it was, or
 * with nothing more written to it (`mark_again`).
 */
static int become_readonly(struct vfs_mount *mnt, struct ex_mount *em)
{
    int rc = removed_held(em) ? -EBUSY : ex_prepare_unmount(mnt);

    if (rc == 0) {
        rc = bcache_flush(em->dev);
        if (rc != 0) {
            mark_again(em);
        }
    }
    if (rc == 0) {
        em->writable = 0;
        refused_end(em->dev);
    }
    return rc;
}

/**
 * Make the read-only mount writable, with its namespace lock held, as a mount
 * to write is made: a volume marked dirty is checked first, and stays read-only
 * when the check finds it bad or when it has something the driver does not
 * write (`readonly_why`), -EROFS, or when the check has no memory, -ENOMEM. The
 * free clusters are counted anew, since a tool may have repaired the volume
 * meanwhile. VolumeDirty is on the medium before the first change. 0, or -errno
 * with the mount read-only.
 */
static int become_writable(struct ex_mount *em)
{
    uint8_t flags = 0;
    int rc;

    if (em->readonly_why) {
        klog(KLOG_WARN, "exfat", "remount: stays read-only: %s", em->readonly_why);
        return -EROFS;
    }
    rc = ex_read_bytes(em, 106, &flags, 1);
    em->free_known = 0;
    if (rc == 0 && (flags & 2)) { /* VolumeDirty */
        rc = ex_check_volume(em);
        rc = rc > 0 ? -EROFS : rc;
    }
    if (rc == 0) {
        rc = write_boot_state(em, 1);
    }
    if (rc == 0) {
        rc = bcache_flush(em->dev);
    }
    if (rc == 0) {
        em->dirty_set = 1;
        em->writable = 1;
        refused_begin(em->dev);
    }
    return rc;
}

/** The `remount` of `vfs_ops`: the mount made read-only or writable, by
 * VFS_MS_RDONLY in `flags`. One that stays writable is synced, as Linux syncs a
 * file system at each remount. -EINVAL, before anything changes, for an option
 * that is unknown or not as the mount has it, as Linux's `exfat_reconfigure`
 * answers. */
static int ex_remount(struct vfs_mount *mnt, uint32_t flags, const char *options)
{
    struct ex_mount *em = em_of(mnt);
    int rc = fat_options_kept(options, em->uid, em->gid, em->umask), writes;

    if (rc != 0) {
        return rc;
    }
    vfs_ns_lock(mnt);
    writes = em->writable && !(mnt->flags & VFS_MS_RDONLY);
    if (!(flags & VFS_MS_RDONLY)) {
        rc = writes ? ex_sync(mnt) : become_writable(em);
    } else if (writes) {
        rc = become_readonly(mnt, em);
    }
    vfs_ns_unlock(mnt);
    return rc;
}

/* ---- the check of a dirty volume at mount ----
 *
 * A volume whose dirty bit is set was written by something that did not
 * unmount it. Before a writable mount is published the tree is walked
 * under the walk bitmap the FAT32, exFAT and ext2 checks share, one walk at
 * a time, seeded with the root's chain, the bitmap's and the up-case
 * table's; every set the tree reaches is checked as the reader checks it
 * and its chain marked.
 * Three states this driver's own order leaves behind a crash are repaired,
 * each a metadata write, in an order a second crash cannot make worse: a
 * set failing only its checksum has it rewritten, orphan secondaries are
 * written inactive, and a surplus tail is detached at the last cluster the
 * length justifies and then freed. A cluster allocated that nothing
 * reaches is counted and left. Anything else mounts read-only with the
 * first fault named.
 */

#define CHECK_DEPTH   32   /* levels of directories, the root's included */
#define CHECK_TAILS   16   /* surplus tails recorded for the repair */
#define CHECK_SETS    16   /* checksum-only sets recorded for the rewrite */
#define CHECK_ORPHANS 64   /* orphan secondaries recorded, per volume */
#define CHECK_NAMES   4096 /* names in the directories on the walk's path */

/*
 * The walk's state: the first fault, or NULL; the repairs made and the lost
 * clusters; and the repairs to make once the tree is walked: for a surplus
 * tail, the cluster before it and its first; for a checksum-only set and an
 * orphan secondary, the first cluster, length and NoFatChain flag of its
 * directory and its entry index there.
 */
struct check_state {
    struct ex_mount *em;
    const char *why;
    int repaired;
    uint32_t lost;
    int ntails;
    uint32_t tail_prev[CHECK_TAILS], tail_first[CHECK_TAILS];
    int nsets;
    uint32_t set_dir[CHECK_SETS], set_index[CHECK_SETS];
    uint64_t set_dir_length[CHECK_SETS];
    uint8_t set_dir_nofat[CHECK_SETS];
    int norphans;
    uint32_t orphan_dir[CHECK_ORPHANS], orphan_index[CHECK_ORPHANS];
    uint64_t orphan_dir_length[CHECK_ORPHANS];
    uint8_t orphan_dir_nofat[CHECK_ORPHANS];
};

/* The name hashes on the walk's path and the entry index of each, a segment
 * for each directory; static, since one walk runs at a time. */
static uint16_t check_hashes[CHECK_NAMES];
static uint32_t check_hash_index[CHECK_NAMES];

/** Mark cluster `c` in the walk bitmap: 0, or -1 with `w->why` set for a
 * cluster outside the heap, one marked already, or one whose bitmap bit is
 * clear or cannot be read. */
static int check_mark(struct check_state *w, uint32_t c)
{
    uint8_t byte;
    int rc;

    if (!in_heap(w->em, c)) {
        w->why = "a chain outside the heap";
        return -1;
    }
    if (fat_walk_test_set(c)) {
        w->why = "a cluster reached twice";
        return -1;
    }
    rc = object_read(w->em, w->em->bitmap_first, &w->em->bitmap_walk, (uint64_t)(c - 2) / 8, &byte,
                     1);
    if (rc != 0) {
        w->why = "an unreadable bitmap";
        return -1;
    }
    if (!(byte & (1u << ((c - 2) % 8)))) {
        w->why = "a reached cluster whose bitmap bit is clear";
        return -1;
    }
    return 0;
}

/**
 * Mark the chain of `length` bytes from `first`, contiguous with `nofat` and
 * through the FAT otherwise; a FAT chain of length 0, the root's, is
 * followed to its end. A FAT chain longer than its length is recorded as a
 * surplus tail and walked to its end; one shorter, or one that leaves the
 * heap, loops or ends in a free or bad entry, is a fault. The cluster count,
 * or -1 with `w->why` set.
 */
static long check_chain(struct check_state *w, uint32_t first, int nofat, uint64_t length)
{
    struct ex_mount *em = w->em;
    uint64_t need = clusters_of(em, length);
    uint32_t c = first, prev = 0;
    long count = 0;

    if (nofat) {
        uint64_t i;

        for (i = 0; i < need; i++) {
            if (check_mark(w, (uint32_t)(first + i)) != 0) {
                return -1;
            }
        }
        return (long)need;
    }
    while (c != EX_EOC) {
        uint32_t next;

        if (check_mark(w, c) != 0) {
            return -1;
        }
        count++;
        /* The root's chain has no length: followed to its end, no surplus. */
        if (length != 0 && (uint64_t)count == need + 1) {
            if (w->ntails == CHECK_TAILS) {
                w->why = "more surplus tails than the walk repairs";
                return -1;
            }
            w->tail_prev[w->ntails] = prev;
            w->tail_first[w->ntails] = c;
            w->ntails++;
        }
        if (fat_next(em, c, &next) != 0) {
            w->why = "an unreadable FAT";
            return -1;
        }
        if (next == EX_BAD || next == 0) {
            w->why = "a chain ending in a free or bad entry";
            return -1;
        }
        if (next != EX_EOC && !in_heap(em, next)) {
            w->why = "a chain outside the heap";
            return -1;
        }
        if ((uint32_t)count > em->clusters) {
            w->why = "a loop";
            return -1;
        }
        prev = c;
        c = next;
    }
    if (length != 0 && (uint64_t)count < need) {
        w->why = "a stream shorter than its length";
        return -1;
    }
    return count;
}

/**
 * Walk directory `d` from entry `*resume`: its sets checked as the reader
 * checks them, their chains and vendor allocations marked, orphans and
 * checksum-only sets recorded, and each name compared with those before it
 * in the directory, the `*nnames` hashes in `check_hashes` from `base`. A
 * set whose checksum alone fails is read again with its checksum taken as
 * right, since it is about to be rewritten, and its name counts against the
 * others. 1 with a subdirectory in `*sub`, `*sub_length` and `*sub_nofat` to
 * descend into and `*resume` past it, 0 at the end, -1 with `w->why` set for
 * a fault.
 */
static int check_dir(struct check_state *w, struct ex_node *d, uint32_t *resume, uint32_t *sub,
                     uint64_t *sub_length, int *sub_nofat, uint32_t base, uint32_t *nnames)
{
    struct ex_mount *em = w->em;
    uint32_t i = *resume;
    int is_root = d->first == em->root;

    for (;;) {
        uint8_t raw[32];
        struct ex_set set;
        int rc = dir_entry(em, d, i, raw);
        uint32_t k;

        if (rc < 0) {
            w->why = "an unreadable directory";
            return -1;
        }
        if (rc == 0 || raw[0] == 0x00) {
            *resume = i;
            return 0;
        }
        if (!(raw[0] & 0x80)) {
            i++;
            continue;
        }
        if (raw[0] & 0x40) {
            /* An in-use secondary outside a set: an orphan. */
            if (w->norphans == CHECK_ORPHANS) {
                w->why = "more orphan secondaries than the walk repairs";
                return -1;
            }
            w->orphan_dir[w->norphans] = d->first;
            w->orphan_index[w->norphans] = i;
            w->orphan_dir_length[w->norphans] = d->length;
            w->orphan_dir_nofat[w->norphans] = (uint8_t)d->nofat;
            w->norphans++;
            i++;
            continue;
        }
        if (raw[0] == 0x81 || raw[0] == 0x82 || raw[0] == 0x83 || raw[0] == 0xA0 ||
            raw[0] == 0xA1) {
            /* The bitmap, up-case table and label belong to the root alone. */
            if (!is_root && raw[0] != 0xA0 && raw[0] != 0xA1) {
                w->why = "a root-only critical entry in a subdirectory";
                return -1;
            }
            i++;
            continue;
        }
        if (raw[0] != 0x85) {
            w->why = "a critical entry this driver does not know";
            return -1;
        }
        rc = set_read(em, d, i, raw, &set);
        if (rc < 0) {
            w->why = "an unreadable set";
            return -1;
        }
        if (rc == 0) {
            if (!set.checksum_only) {
                w->why = set.why;
                return -1;
            }
            if (w->nsets == CHECK_SETS) {
                w->why = "more sets to rewrite than the walk repairs";
                return -1;
            }
            w->set_dir[w->nsets] = d->first;
            w->set_index[w->nsets] = i;
            w->set_dir_length[w->nsets] = d->length;
            w->set_dir_nofat[w->nsets] = (uint8_t)d->nofat;
            w->nsets++;
            set.checksum_only = 0;
            rc = set_load(em, d, i, &k);
            if (rc != 0) {
                w->why = "an unreadable set";
                return -1;
            }
            k_memcpy(set.file, em->setbuf, 32);
            k_memcpy(set.stream, em->setbuf + 32, 32);
            set.entries = k;
            set.count = set.stream[3];
            for (k = 0; k < set.count; k++) {
                set.units[k] = le16(em->setbuf + (2 + k / 15) * 32 + 2 + (k % 15) * 2);
            }
        }
        /* Two names that up-case alike in one directory are one name. */
        {
            uint16_t hash = le16(set.stream + 4);
            uint32_t m;

            for (m = base; m < base + *nnames; m++) {
                if (check_hashes[m] == hash) {
                    struct ex_set other;
                    uint8_t oraw[32];
                    int same = 0;

                    rc = dir_entry(em, d, check_hash_index[m], oraw);
                    if (rc == 1) {
                        int got = set_read(em, d, check_hash_index[m], oraw, &other);

                        if ((got == 1 || (got == 0 && other.checksum_only)) &&
                            other.count == set.count) {
                            rc = units_match(em, other.units, set.units, set.count, &same);
                        }
                    }
                    if (rc < 0) {
                        w->why = "an unreadable set";
                        return -1;
                    }
                    if (same) {
                        w->why = "two names that up-case alike in one directory";
                        return -1;
                    }
                }
            }
            if (base + *nnames == CHECK_NAMES) {
                w->why = "a directory larger than the walk compares";
                return -1;
            }
            check_hashes[base + *nnames] = hash;
            check_hash_index[base + *nnames] = i;
            (*nnames)++;
        }
        {
            uint32_t first = le32(set.stream + 20);
            uint64_t length = le64(set.stream + 24);
            int nofat = (set.stream[1] & FLAG_NO_FAT_CHAIN) != 0;
            int is_dir = (le16(set.file + 4) & ATTR_DIRECTORY) != 0;

            for (k = 2; k < set.entries; k++) {
                uint8_t ve[32];

                if (dir_entry(em, d, i + k, ve) != 1) {
                    w->why = "an unreadable set";
                    return -1;
                }
                if (ve[0] == 0xE1 && (ve[1] & FLAG_ALLOC_POSSIBLE) && le32(ve + 20) != 0) {
                    if (check_chain(w, le32(ve + 20), (ve[1] & FLAG_NO_FAT_CHAIN) != 0,
                                    le64(ve + 24)) < 0) {
                        return -1;
                    }
                }
            }
            if (is_dir) {
                if (first == 0) {
                    w->why = "a directory with no cluster";
                    return -1;
                }
                if (check_chain(w, first, nofat, length) < 0) {
                    return -1;
                }
                *resume = i + set.entries;
                *sub = first;
                *sub_length = length;
                *sub_nofat = nofat;
                return 1;
            }
            if (first != 0 && check_chain(w, first, nofat, length) < 0) {
                return -1;
            }
        }
        i += set.entries;
    }
}

/**
 * Check the dirty volume before a writable mount is published, as the
 * section above says, under the shared walk bitmap, which it gives back.
 *
 * The system objects' chains are marked first, then the tree is walked, a
 * subdirectory's names taking the segment of `check_hashes` after its
 * parent's, so that the parent's stand when the walk returns to it. Once the
 * whole tree is walked come the repairs: checksums first, then orphans, then
 * the surplus tails, each ended before it is freed. Last, the bitmap is
 * compared with the walk: a bit set that nothing reached is lost and left,
 * and the tails just freed are marked and free, which is right; the free
 * count is recounted from the bitmap.
 *
 * Returns 0 when the volume is consistent or was repaired, 1 when it must be
 * read-only, a fault of the device among the reasons, or -ENOMEM when the heap
 * cannot give the walk's bitmap, the last two with a record of why.
 */
K_NOINLINE static int ex_check_volume(struct ex_mount *em)
{
    struct check_state w;
    uint32_t stack_first[CHECK_DEPTH], stack_resume[CHECK_DEPTH], stack_names[CHECK_DEPTH],
        stack_base[CHECK_DEPTH];
    uint64_t stack_length[CHECK_DEPTH];
    uint8_t stack_nofat[CHECK_DEPTH];
    int depth = 0, i, rc = 0;
    uint32_t c;
    uint64_t allocated = 0;

    k_memset(&w, 0, sizeof(w));
    w.em = em;
    if (fat_walk_acquire(em->clusters) != 0) {
        klog(KLOG_WARN, "exfat", "check: no memory for the walk's %d KiB bitmap; read-only",
             (int)(fat_walk_bytes(em->clusters) / 1024));
        return -ENOMEM;
    }
    klog(KLOG_INFO, "exfat", "check: the volume was not unmounted cleanly; checking");
    if (check_chain(&w, em->root, 0, 0) < 0 ||
        check_chain(&w, em->bitmap_first, 0, em->bitmap_length) < 0 ||
        check_chain(&w, em->upcase_first, 0, em->upcase_length) < 0) {
        goto done;
    }
    stack_first[0] = em->root;
    stack_resume[0] = 0;
    stack_length[0] = 0;
    stack_nofat[0] = 0;
    stack_names[0] = 0;
    stack_base[0] = 0;
    depth = 1;
    while (depth > 0) {
        struct ex_node d;
        uint32_t sub = 0;
        uint64_t sub_length = 0;
        int sub_nofat = 0, got;

        k_memset(&d, 0, sizeof(d));
        d.is_dir = 1;
        d.first = stack_first[depth - 1];
        d.length = stack_length[depth - 1];
        d.nofat = stack_nofat[depth - 1];
        got = check_dir(&w, &d, &stack_resume[depth - 1], &sub, &sub_length, &sub_nofat,
                        stack_base[depth - 1], &stack_names[depth - 1]);
        if (got < 0) {
            goto done;
        }
        if (got == 0) {
            depth--;
            continue;
        }
        if (depth == CHECK_DEPTH) {
            w.why = "a directory tree deeper than the walk";
            goto done;
        }
        stack_first[depth] = sub;
        stack_resume[depth] = 0;
        stack_length[depth] = sub_length;
        stack_nofat[depth] = sub_nofat;
        stack_base[depth] = stack_base[depth - 1] + stack_names[depth - 1];
        stack_names[depth] = 0;
        depth++;
    }
    for (i = 0; i < w.nsets; i++) {
        struct ex_node d;
        uint32_t count;

        k_memset(&d, 0, sizeof(d));
        d.is_dir = 1;
        d.first = w.set_dir[i];
        d.length = w.set_dir_length[i];
        d.nofat = w.set_dir_nofat[i];
        rc = set_load(em, &d, w.set_index[i], &count);
        if (rc == 0) {
            rc = set_store(em, &d, w.set_index[i], count, 1);
        }
        if (rc != 0) {
            w.why = "a repair write failed";
            goto done;
        }
        w.repaired++;
        klog(KLOG_WARN, "exfat", "check: a set's checksum rewritten");
    }
    for (i = 0; i < w.norphans; i++) {
        struct ex_node d;
        uint8_t raw[32];

        k_memset(&d, 0, sizeof(d));
        d.is_dir = 1;
        d.first = w.orphan_dir[i];
        d.length = w.orphan_dir_length[i];
        d.nofat = w.orphan_dir_nofat[i];
        rc = dir_entry(em, &d, w.orphan_index[i], raw);
        if (rc == 1) {
            raw[0] &= 0x7F;
            rc = dir_write(em, &d, w.orphan_index[i], raw, 1);
        }
        if (rc != 1 && rc != 0) {
            w.why = "a repair write failed";
            goto done;
        }
        w.repaired++;
    }
    if (w.norphans) {
        klog(KLOG_WARN, "exfat", "check: %d orphan secondaries freed", w.norphans);
    }
    for (i = 0; i < w.ntails; i++) {
        rc = fat_set(em, w.tail_prev[i], EX_EOC, 1);
        if (rc == 0) {
            rc = free_chain(em, w.tail_first[i], 0, 0);
        }
        if (rc != 0) {
            w.why = "a repair write failed";
            goto done;
        }
        w.repaired++;
        klog(KLOG_WARN, "exfat", "check: surplus tail freed");
    }
    for (c = 2; c < em->clusters + 2; c++) {
        uint8_t byte;

        rc = object_read(em, em->bitmap_first, &em->bitmap_walk, (uint64_t)(c - 2) / 8, &byte, 1);
        if (rc != 0) {
            w.why = "an unreadable bitmap";
            goto done;
        }
        if (byte & (1u << ((c - 2) % 8))) {
            allocated++;
            if (!fat_walk_marked(c)) {
                w.lost++;
            }
        }
    }
    em->free_clusters = em->clusters - (uint32_t)allocated;
    em->free_known = 1;
    if (w.lost) {
        klog(KLOG_WARN, "exfat", "check: %d lost cluster(s) left for a host tool", (int)w.lost);
    }
    klog(KLOG_INFO, "exfat", "check: consistent, %d repair(s)", w.repaired);
    rc = 0;
done:
    fat_walk_release();
    if (w.why) {
        klog(KLOG_WARN, "exfat", "check: %s; read-only", w.why);
        return 1;
    }
    return rc;
}

/** `ex_path` of the directory at `cluster`, under `names`. */
static int path_of(struct ex_mount *em, uint32_t cluster, char *buf, uint32_t cap)
{
    struct vfs_mount *mnt = em->mnt;
    char rev[VFS_NAME_MAX * 2 + 2];
    uint32_t len = 0, steps = 0;

    if (cap < 2) {
        return -ENAMETOOLONG;
    }
    buf[0] = '\0';
    while (cluster != em->root && steps++ < 64) {
        struct ex_node *cur = node_find(em, 1, 0, 0, cluster);
        struct ex_node parent;
        struct ex_set set;
        uint32_t cursor = 0, parent_cluster;
        int rc, found = 0;

        if (!cur) {
            rc = find_dir(em, mnt->root, cluster, &cur);
            if (rc != 0) {
                return rc;
            }
        }
        parent_cluster = cur->parent;
        ex_put(mnt, cur);
        k_memset(&parent, 0, sizeof(parent));
        parent.is_dir = 1;
        parent.first = parent_cluster == 0 ? em->root : parent_cluster;
        if (parent_cluster != 0) {
            struct ex_node *pn = node_find(em, 1, 0, 0, parent_cluster);

            if (!pn) {
                rc = find_dir(em, mnt->root, parent_cluster, &pn);
                if (rc != 0) {
                    return rc;
                }
            }
            parent.nofat = pn->nofat;
            parent.length = pn->length;
            ex_put(mnt, pn);
        }
        for (;;) {
            rc = dir_scan(em, &parent, &cursor, &set);
            if (rc <= 0) {
                break;
            }
            if ((le16(set.file + 4) & ATTR_DIRECTORY) && le32(set.stream + 20) == cluster) {
                found = 1;
                break;
            }
        }
        if (rc < 0) {
            return rc;
        }
        if (!found) {
            return -ENOENT;
        }
        rc = fat_units_utf8(set.units, set.count, rev, sizeof(rev));
        if (rc != 0) {
            return rc;
        }
        {
            uint32_t l = (uint32_t)k_strlen(rev);

            if (len + l + 1 >= cap) {
                return -ENAMETOOLONG;
            }
            k_memmove(buf + 1 + l, buf, len + 1);
            buf[0] = '/';
            k_memcpy(buf + 1, rev, l);
            len += l + 1;
        }
        cluster = parent_cluster == 0 ? em->root : parent_cluster;
    }
    if (cluster != em->root) {
        return -ENAMETOOLONG;
    }
    if (len == 0) {
        buf[0] = '/';
        buf[1] = '\0';
    }
    return 0;
}

/**
 * The `path` of `vfs_ops`: the path of directory `node` within the mount,
 * from the parents the nodes remember, or `find_dir` finds, and the names
 * in their sets, up to the root. A directory more than 64 levels below
 * the root has no path here and is -ENAMETOOLONG, as a path longer than
 * `cap` is. 0, -ENAMETOOLONG, -ENOENT, for a directory that was removed too,
 * -ENOMEM, or -EIO.
 */
static int ex_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct ex_mount *em = em_of(mnt);
    const struct ex_node *n = node;
    int rc;

    sleep_lock_take(&em->names);
    rc = n->unlinked ? -ENOENT : path_of(em, n->first, buf, cap);
    sleep_lock_give(&em->names);
    return rc;
}

/** The `lock_write` of `vfs_ops`: one write or truncation of the file at a
 * time, with no other lock held, since its caller may wait for a page of the
 * program's. */
static void ex_lock_write(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    sleep_lock_take(&((struct ex_node *)node)->write);
}

/** The `unlock_write` of `vfs_ops`. */
static void ex_unlock_write(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    sleep_lock_give(&((struct ex_node *)node)->write);
}

/** The `dir_removed` of `vfs_ops`. */
static int ex_dir_removed(const void *dir)
{
    return ((const struct ex_node *)dir)->unlinked;
}

static const struct vfs_ops exfat_ops = {
    ex_lookup,
    0, /* lookup_rest */
    ex_hold,
    ex_put,
    ex_getattr,
    ex_setattr,
    ex_open,
    ex_release,
    ex_read,
    ex_write,
    ex_truncate,
    ex_fsync,
    ex_readdir,
    0, /* iterate */
    ex_create,
    ex_unlink,
    ex_mkdir,
    ex_rmdir,
    ex_rename,
    0, /* link */
    0, /* readlink */
    ex_statfs,
    ex_sync,
    ex_prepare_unmount,
    0, /* abort_unmount */
    ex_unmount,
    ex_path,
    0, /* symlink */
    0, /* mknod */
    0, /* pin: a hold keeps a node */
    0, /* unpin */
    ex_remount,
    0, /* fallocate */
    0, /* fdatasync */
    0, /* lock_node */
    0, /* unlock_node */
    0, /* shutdown */
    0, /* xattr */
    0, /* cachestat */
    ex_put_unless_last,
    0, /* readlink_cached */
    0, /* read_frames */
    0, /* handle_node */
    0, /* writeback */
    ex_lock_write,
    ex_unlock_write,
    0,          /* rename_flags */
    0,          /* tmpfile */
    ex_uncache, /* uncache */
    0,          /* phase */
    0,          /* data_at */
    0,          /* check_acl */
    ex_walk_attrs,
    0, /* unlink_absent */
    0, /* flush */
    0, /* map */
    0, /* umount_begin */
    0, /* open_cut */
    0, /* create_open */
    0, /* bmap */
    0, /* node_lock */
    0, /* lookup_rcu */
    ex_hold_unless_gone,
    ex_dir_removed,
    0, /* lookup_name */
    0, /* give */
    0, /* removal_takes */
    0, /* append */
    0, /* seek_extent */
    ex_write_data,
    0, /* known_ino */
    0, /* write_range */
    0, /* data_error */
    0, /* by_number */
};

const struct vfs_type vfs_exfat_type = {"exfat", ex_mount, &exfat_ops,        0, VFS_NAMES_ASKED,
                                        0,       0,        VFS_DIRECT_SECTOR, 0, 0};
