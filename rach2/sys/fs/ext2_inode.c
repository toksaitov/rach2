/*
 * ext2_inode.c: ext2's inodes: the nodes in memory with their holds and last
 * put, and the load, the encoding and the store of an inode in its table.
 */

#include "ext2_internal.h"
#include "ext4_csum.h"
#include "walkseq.h"
#include "../lib/kirq.h"
#include "../io/inotify.h"
#include "../mm/filemap.h"

/* The kinds of a node's locks, as `sleep_lock_records` lists them. */
static struct sleep_lock_record write_record = SLEEP_LOCK_RECORD("ext2 write");
static struct sleep_lock_record node_record = SLEEP_LOCK_RECORD("ext2 node");
static struct sleep_lock_record xattr_record = SLEEP_LOCK_RECORD("ext2 xattr");

#ifdef RACH2_LOCKDEP
static struct lockdep_key node_layer[BLOCK_MAX_DEPTH];

static struct lockdep_key xattr_layer[BLOCK_MAX_DEPTH];
#endif

/* The nodes every mount's hash has read in its searches, for /proc/stat. */
static uint32_t node_visits;

uint32_t ext2_node_visits(void)
{
    return node_visits;
}

/** Take `em->table_lock`, which keeps the mount's nodes in memory: the list
 * and the hash. Returns the flags for `ext2_table_unlock`. */
uint32_t ext2_table_lock(struct ext2_mount *em)
{
    return spin_lock_irqsave(&em->table_lock);
}

/** Give `em->table_lock` back. */
void ext2_table_unlock(struct ext2_mount *em, uint32_t flags)
{
    spin_unlock_irqrestore(&em->table_lock, flags);
}

/** The chain of the mount's hash where inode `ino` is, the hash set up
 * with its first buckets when the mount has none yet. The caller holds
 * `em->table_lock`. */
static struct ext2_node **node_chain(struct ext2_mount *em, uint32_t ino)
{
    if (!em->node_hash) {
        em->node_hash = em->node_first;
        em->node_buckets = EXT2_NODE_FIRST;
    }
    return &em->node_hash[ino & (em->node_buckets - 1u)];
}

/** Double the buckets of the mount's hash once its nodes outnumber them,
 * every node moved to the new table under `em->table_lock`; a heap with no
 * room for the table leaves the hash as it is, its chains longer. The caller
 * holds no spinlock, since the heap may sleep. */
static void node_hash_grow(struct ext2_mount *em)
{
    struct ext2_node **table, **old;
    struct ext2_node *n;
    uint32_t flags = ext2_table_lock(em);
    uint32_t size = em->node_count > em->node_buckets ? em->node_buckets * 2u : 0;

    ext2_table_unlock(em, flags);
    if (size == 0) {
        return;
    }
    table = kzalloc(size * sizeof(*table));
    if (!table) {
        return;
    }
    flags = ext2_table_lock(em);
    if (em->node_buckets >= size) {
        ext2_table_unlock(em, flags);
        kfree(table); /* another caller grew the hash meanwhile */
        return;
    }
    old = em->node_hash;
    em->node_hash = table;
    em->node_buckets = size;
    for (n = em->nodes; n; n = n->next) {
        struct ext2_node **chain = node_chain(em, n->ino);

        n->hnext = *chain;
        *chain = n;
    }
    ext2_table_unlock(em, flags);
    if (old != em->node_first) {
        kfree(old);
    }
}

/** The mount's node in memory for inode `ino`, or NULL, whatever its state.
 * The caller holds `em->table_lock`, under which the hash changes and which
 * keeps the node only until it is let go: a caller that goes on with the
 * node takes a hold on it first (`ext2_node_hold_live`, `node_look`). */
struct ext2_node *ext2_node_find(struct ext2_mount *em, uint32_t ino)
{
    struct ext2_node *n;

    lockdep_assert_held(&em->table_lock);
    if (!em->node_hash) {
        return 0;
    }
    for (n = *node_chain(em, ino); n; n = n->hnext) {
        node_visits++;
        if (n->ino == ino) {
            return n;
        }
    }
    return 0;
}

/** Whether the mount has a node in memory for inode `ino`, one that is going
 * among them: an allocation gives out no such number (`ext2_inode_alloc`). */
int ext2_node_there(struct ext2_mount *em, uint32_t ino)
{
    uint32_t flags = ext2_table_lock(em);
    int there = ext2_node_find(em, ino) != 0;

    ext2_table_unlock(em, flags);
    return there;
}

/**
 * Add `delta` to the holds of `n` in one atomic step and return the new
 * count, as Linux counts an inode's holders in `i_count`. A walk takes a hold
 * on a node a name cache entry holds and gives back one that is not the last
 * with no lock (`ext2_put_unless_last`), so every change of the count is
 * atomic. The marks beside the count in its word stay (EXT2_REF_MARKS). The
 * caller holds `n` already, or has `n->state_lock`, under which alone the
 * count reaches 0 (`node_unref_from`) and leaves it (`node_revive`), as
 * Linux's `i_lock` keeps the last count (fs/inode.c:1945).
 */
uint32_t ext2_node_ref(struct ext2_node *n, int delta)
{
    volatile unsigned int *p = (volatile unsigned int *)&n->refs;
    unsigned int old;

    do {
        old = *p;
    } while (arch_atomic_cmpxchg(p, old, old + (unsigned int)delta) != old);
    return (old + (unsigned int)delta) & EXT2_REF_HOLDS;
}

/**
 * Set the mark `bit` of EXT2_REF_MARKS in the word of the count of `n`, or
 * with `on` 0 clear it, in one atomic step, which changes the word only when
 * the mark changes. A put that read the word before the step and would lower
 * the count from that value after it then fails and reads again, whatever
 * the count has done meanwhile: the count alone may be the same again once
 * another caller has taken a hold, set a mark and given the hold back. The
 * caller holds `n`, or has `n->state_lock`.
 */
static void node_mark(struct ext2_node *n, unsigned int bit, int on)
{
    volatile unsigned int *p = (volatile unsigned int *)&n->refs;
    unsigned int old, word;

    do {
        old = *p;
        word = on ? old | bit : old & ~bit;
    } while (word != old && arch_atomic_cmpxchg(p, old, word) != old);
}

/**
 * Say that the inode of `n` has lost its last name, or with `on` 0 that it
 * has one again or is freed: `n->unlinked`, and its copy in the word of the
 * count (EXT2_REF_UNLINKED), by which every put of a removed file takes the
 * path that may free it (`ext2_put`). The caller holds `n` and its lock.
 */
void ext2_node_unlinked_set(struct ext2_node *n, int on)
{
    n->unlinked = on;
    node_mark(n, EXT2_REF_UNLINKED, on);
}

/** Take the hold of a new handle on `n`, which the caller holds, and say that
 * the file may have a record of its mappings that no put has asked for
 * (EXT2_REF_ASKED). */
void ext2_node_opened(struct ext2_node *n)
{
    ext2_node_ref(n, 1);
    node_mark(n, EXT2_REF_ASKED, 0);
}

/** Take a hold on `n`, which the caller found and need not hold, unless its
 * last hold has gone: 1, or 0 with nothing changed. The caller keeps the
 * node's memory meanwhile, by `em->table_lock` or an RCU read section, as
 * for Linux's `atomic_inc_not_zero` of a count. */
int ext2_node_hold_live(struct ext2_node *n)
{
    volatile unsigned int *p = (volatile unsigned int *)&n->refs;
    unsigned int old;

    do {
        old = *p;
        if ((old & EXT2_REF_HOLDS) == 0) {
            return 0;
        }
    } while (arch_atomic_cmpxchg(p, old, old + 1u) != old);
    return 1;
}

/** Begin a change of `n`, whose lock the caller holds, that a reader without
 * the lock must see whole (`node_wide`, `node_rights_read`): `n->seq` is odd
 * until `node_seq_end`, as Linux's `i_size_write` keeps a sequence around the
 * size of a 32-bit kernel (include/linux/fs.h:976-981). Interrupts stay off
 * while the count is odd, since a reader spins until it is even. The interrupt
 * state, for `node_seq_end`.
 */
static uint32_t node_seq_begin(struct ext2_node *n)
{
    volatile unsigned int *seq = (volatile unsigned int *)&n->seq;
    uint32_t flags = kirq_save();

    (void)arch_atomic_xchg(seq, *seq + 1u);
    return flags;
}

/** End the change `node_seq_begin` began, which answered `flags`. */
static void node_seq_end(struct ext2_node *n, uint32_t flags)
{
    volatile unsigned int *seq = (volatile unsigned int *)&n->seq;

    (void)arch_atomic_xchg(seq, *seq + 1u);
    kirq_restore(flags);
}

/** `n->seq` once it is even, for a reader without the lock, which reads again
 * when `node_seq_passed` says so. */
static uint32_t node_seq_read(const struct ext2_node *n)
{
    const volatile unsigned int *seq = (const volatile unsigned int *)&n->seq;
    unsigned int at;

    while ((at = *seq) & 1u) {
    }
    k_barrier();
    return at;
}

/** Whether a change of `n` began since `node_seq_read` answered `at`. */
static int node_seq_passed(const struct ext2_node *n, uint32_t at)
{
    k_barrier();
    return *(const volatile unsigned int *)&n->seq != at;
}

/**
 * Set the size of `n`, whose lock the caller holds, without its mark, for a
 * piece of the file-write batch, which holds the node until its drain stores
 * it: stored so that `node_wide` reads it whole without the lock, since on
 * i686 the 64-bit store is two, and a reader between them would see half of
 * each.
 */
void ext2_node_size_batch(struct ext2_node *n, uint64_t size)
{
    uint32_t flags = node_seq_begin(n);

    n->size = size;
    node_seq_end(n, flags);
}

/**
 * Set those of the mode's permission bits, the owner and the group of `n`,
 * whose lock the caller holds, that `what` selects (VFS_SET_ bits) from `st`,
 * and mark the node (`ext2_node_dirty`). A reader without the lock sees all of
 * the change or none (`node_rights_read`): a chown of a set-id program clears
 * the bit and gives the file to its new owner, and an exec that saw the old
 * mode with the new owner would run it as that owner. Linux reads the three
 * under the inode's lock there (`bprm_fill_uid`, fs/exec.c).
 */
void ext2_node_rights_set(struct ext2_node *n, int what, const struct vfs_stat *st)
{
    uint32_t flags;

    if (!(what & (VFS_SET_MODE | VFS_SET_UID | VFS_SET_GID))) {
        return;
    }
    ext2_node_dirty(n);
    flags = node_seq_begin(n);
    if (what & VFS_SET_MODE) {
        n->mode = (n->mode & S_IFMT_) | (st->mode & 07777u);
    }
    if (what & VFS_SET_UID) {
        n->uid = st->uid;
    }
    if (what & VFS_SET_GID) {
        n->gid = st->gid;
    }
    node_seq_end(n, flags);
}

/** Set the size of `n`, whose lock the caller holds, as
 * `ext2_node_size_batch` does, and mark the node (`ext2_node_dirty`). */
void ext2_node_size_set(struct ext2_node *n, uint64_t size)
{
    ext2_node_dirty(n);
    ext2_node_size_batch(n, size);
}

/** The field `wide` of `n`, its size or its blocks, read whole without its
 * lock, as Linux's `i_size_read` reads the size under the sequence
 * (include/linux/fs.h:947-956). */
static uint64_t node_wide(const struct ext2_node *n, const uint64_t *wide)
{
    uint32_t at;
    uint64_t value;

    do {
        at = node_seq_read(n);
        value = *(const volatile uint64_t *)wide;
    } while (node_seq_passed(n, at));
    return value;
}

/* The type and permission bits, the owner and the group of a node. */
struct node_rights {
    uint32_t mode, uid, gid;
};

/** Read into `r` the mode, the owner and the group of `n` as one change left
 * them (`ext2_node_rights_set`), without its lock. */
static void node_rights_read(const struct ext2_node *n, struct node_rights *r)
{
    uint32_t at;

    do {
        at = node_seq_read(n);
        r->mode = n->mode;
        r->uid = n->uid;
        r->gid = n->gid;
    } while (node_seq_passed(n, at));
}

/** A new node for `em`, zeroed, N_LOADING and held once by the caller,
 * on no list and with no number, or NULL when the heap has none. The heap
 * may sleep, so a caller that looked a number up looks again afterwards. */
struct ext2_node *ext2_node_make(struct ext2_mount *em)
{
    struct ext2_node *n = kzalloc(sizeof(*n));

    (void)em;
    if (n) {
        n->file_handle.node = n;
        n->refs = 1;
        n->state = N_LOADING;
        n->dirty_meta = 1;
        n->data_changes = 1;
        spin_lock_init(&n->state_lock, "ext2 node state");
        sleep_lock_init(&n->lock, &node_record, SLEEP_LOCK_FILE);
        sleep_lock_init(&n->write_lock, &write_record, 0);
        sleep_lock_init(&n->xattr_lock, &xattr_record, SLEEP_LOCK_FILE);
#ifdef RACH2_LOCKDEP
        ext2_lock_layer(&n->lock, em->lockdep_depth, node_layer);
        ext2_lock_layer(&n->xattr_lock, em->lockdep_depth, xattr_layer);
#endif
    }
    return n;
}

/** Put node `n` on `em->listed`, or take it off, as it has a list of shared
 * blocks or a mark of one, or none: a caller that changed `nshared`,
 * `shared_over`, `unlisted`, `lost_list` or `tabled` calls it in the same
 * hold of `em->share_lock`. A node that is in no table is on no list, since
 * its maker may free it at once (`new_begin`). */
void ext2_node_relist(struct ext2_mount *em, struct ext2_node *n)
{
    int listed = n->tabled && (n->nshared || n->shared_over || n->unlisted || n->lost_list);

    lockdep_assert_held(&em->share_lock);
    if (listed == (n->listed_link != NULL)) {
        return;
    }
    if (listed) {
        n->listed_next = em->listed;
        n->listed_link = &em->listed;
        if (em->listed) {
            em->listed->listed_link = &n->listed_next;
        }
        em->listed = n;
    } else {
        *n->listed_link = n->listed_next;
        if (n->listed_next) {
            n->listed_next->listed_link = n->listed_link;
        }
        n->listed_link = NULL;
    }
}

/** Put node `n` of `ext2_node_make` on the mount's list and in its hash under
 * the number `ino`, which no node has. The caller holds `em->table_lock` from
 * its look at the hash on, and grows the hash once it has let it go. Every
 * node a mount has in memory is on the list, so an unmount frees what is
 * left. */
static void node_insert(struct ext2_mount *em, struct ext2_node *n, uint32_t ino)
{
    struct ext2_node **chain = node_chain(em, ino);

    lockdep_assert_held(&em->table_lock);
    n->ino = ino;
    spin_lock(&em->share_lock);
    n->lost_list = em->shared_lost || em->device_lost;
    n->tabled = 1;
    ext2_node_relist(em, n);
    spin_unlock(&em->share_lock);
    n->hnext = *chain;
    *chain = n;
    n->next = em->nodes;
    if (em->nodes) {
        em->nodes->prev = n;
    }
    em->nodes = n;
    em->node_count++;
}

/** Give node `n` of `ext2_node_make` the number `ino` of a new inode and put
 * it in the table: 1, or 0 with nothing changed when the table has a node of
 * that number, one that is going among them, as Linux's `insert_inode_locked`
 * refuses one that is in use (fs/inode.c:1802). */
int ext2_node_publish(struct ext2_mount *em, struct ext2_node *n, uint32_t ino)
{
    uint32_t flags = ext2_table_lock(em);
    int taken = ext2_node_find(em, ino) != 0;

    if (!taken) {
        node_insert(em, n, ino);
    }
    ext2_table_unlock(em, flags);
    if (!taken) {
        node_hash_grow(em);
    }
    return !taken;
}

/** Free a node, with the text of a link, a grace period after it was
 * dropped (`ext2_node_drop`). */
static void node_memory_free(struct rcu_head *head)
{
    struct ext2_node *n = (struct ext2_node *)head;

    kfree(n->link_text);
    kfree(n);
}

/** Whether the inode of node `n` stays on the volume, naming blocks: a live,
 * linked one, or one its last put stored, N_DYING with its links
 * (`node_free`). The link count tells the latter from a freed inode, whose
 * `unlinked` mark is gone by then (`ext2_release_inode`). */
static int inode_stays(const struct ext2_node *n)
{
    return !n->unlinked && (n->state == N_LIVE || (n->state == N_DYING && n->nlink != 0));
}

/** Record in `em->shared_lost` that the list of shared blocks of node `n` is
 * lost, if its inode stays (`inode_stays`) and it has such a list: with the
 * node, as it leaves memory (`ext2_node_drop`), or at a last close that leaves
 * it to the name cache (`node_closed`), so that a name kept there does not put
 * off what the next `fsync` of another file puts on the device. From then on
 * `n` counts as an inode with no node while a list is lost (`n->closed`). */
static void node_list_lost(struct ext2_mount *em, struct ext2_node *n)
{
    uint32_t flags = spin_lock_irqsave(&em->share_lock);

    n->closed = 1;
    if (inode_stays(n) && (n->nshared || n->shared_over || n->unlisted)) {
        em->shared_lost = 1;
    }
    spin_unlock_irqrestore(&em->share_lock, flags);
}

/** Take node `n`, whose last hold has gone, off the mount's list and hash and
 * free it, waking a caller that waits for a node to go. The list of shared
 * blocks of an inode that stays is lost with it (`node_list_lost`), which is
 * recorded in the step that takes it from the hash. The node itself is freed a
 * grace period later, since a walk that found it in the name cache may still
 * read its mode and its owner, as Linux frees an inode by `call_rcu`
 * (fs/inode.c:399); only a holder of the node lock reads its summaries and its
 * path, which go at once. */
void ext2_node_drop(struct ext2_mount *em, struct ext2_node *n)
{
    struct ext2_node **link;
    uint32_t flags;

    ext2_name_lost(em, n);
    flags = ext2_table_lock(em);
    for (link = node_chain(em, n->ino); *link; link = &(*link)->hnext) {
        if (*link == n) {
            *link = n->hnext;
            break;
        }
    }
    node_list_lost(em, n);
    spin_lock(&em->share_lock);
    n->tabled = 0;
    ext2_node_relist(em, n);
    spin_unlock(&em->share_lock);
    if (n->prev) {
        n->prev->next = n->next;
    } else {
        em->nodes = n->next;
    }
    if (n->next) {
        n->next->prev = n->prev;
    }
    em->node_count--;
    em->nodes_gone++;
    ext2_table_unlock(em, flags);
    ext2_fresh_drop(em, n);
    kfree(n->dir_hints);
    kfree(n->path);
    call_rcu(&n->rcu, node_memory_free);
    wq_wake_all(&em->node_wq);
}

static void node_put(struct ext2_mount *em, struct ext2_node *n);

/** Drop a hold on `n` as `ext2_put` does, but end no other node that waits on
 * `em->reap`: a load that failed, a new inode's, or a hold an operation on
 * names took. */
void ext2_node_unhold(struct ext2_mount *em, struct ext2_node *n)
{
    node_put(em, n);
}

/** End the N_LOADING of node `n`, held by the caller: N_LIVE for an `rc` of
 * 0, and otherwise N_FAILED with the caller's hold dropped. Wakes every
 * caller waiting for it, as Linux's `unlock_new_inode` clears I_NEW under
 * `i_lock` and wakes. */
void ext2_node_settle(struct ext2_mount *em, struct ext2_node *n, int rc)
{
    uint32_t flags = spin_lock_irqsave(&n->state_lock);

    n->load_error = rc;
    n->state = rc == 0 ? N_LIVE : N_FAILED;
    spin_unlock_irqrestore(&n->state_lock, flags);
    wq_wake_all(&em->node_wq);
    if (rc != 0) {
        ext2_node_unhold(em, n);
    }
}

/** Free every node of the mount and its hash's table, at its unmount or a
 * mount that failed. */
void ext2_nodes_free(struct ext2_mount *em)
{
    while (em->nodes) {
        ext2_node_drop(em, em->nodes);
    }
    if (em->node_hash != em->node_first) {
        kfree(em->node_hash);
    }
    em->node_hash = 0;
    em->node_buckets = 0;
}

/* ---- inodes ---- */

/** Whether inode `n`'s extra bytes reach `end`, an offset in its slot: the
 * extra field that ends there is kept. */
int ext2_extra_has(const struct ext2_node *n, uint32_t end)
{
    return EXT2_GOOD_OLD + n->extra_isize >= end;
}

/** The time whose low word is at `raw + lo` and, where the inode's extra
 * bytes reach past `extra`, whose extra word is there. */
static struct ext2_time time_load(const struct ext2_node *n, const uint8_t *raw, uint32_t lo,
                                  uint32_t extra)
{
    struct ext2_time t;
    uint32_t word;

    t.sec = (int32_t)ext2_le32(raw + lo);
    t.nsec = 0;
    if (ext2_extra_has(n, extra + 4)) {
        word = ext2_le32(raw + extra);
        t.sec += (int64_t)(word & 3u) << 32;
        t.nsec = word >> 2;
    }
    return t;
}

/** Whether `i_blocks` of `n` counts blocks of the volume, as no driver writes
 * it before a file has 2^48 sectors, but another tool may. */
static int blocks_whole(const struct ext2_mount *em, const struct ext2_node *n)
{
    return (em->ro_compat & EXT2_RO_HUGE_FILE) && (n->flags & EXT2_HUGE_FILE_FL);
}

/** The blocks of `n`, whose flags are read, in 512-byte units, from its slot
 * `raw`: 32 bits, or with the feature `huge_file` 48. */
static uint64_t blocks_get(const struct ext2_mount *em, const struct ext2_node *n,
                           const uint8_t *raw)
{
    uint64_t blocks = ext2_le32(raw + 28);

    if (em->ro_compat & EXT2_RO_HUGE_FILE) {
        blocks |= (uint64_t)ext2_le16(raw + EXT2_BLOCKS_HIGH) << 32;
    }
    return blocks_whole(em, n) ? blocks << (em->block_shift - 9) : blocks;
}

/** Put the blocks of `n` into its slot `raw`, in the unit they were read in. */
static void blocks_put(const struct ext2_mount *em, const struct ext2_node *n, uint8_t *raw)
{
    uint64_t blocks = node_wide(n, &n->blocks);

    if (blocks_whole(em, n)) {
        blocks >>= em->block_shift - 9;
    }
    LE32_PUT(raw + 28, (uint32_t)blocks);
    if (em->ro_compat & EXT2_RO_HUGE_FILE) {
        LE16_PUT(raw + EXT2_BLOCKS_HIGH, (uint32_t)(blocks >> 32));
    }
}

/** Whether `n` is a fast symbolic link, its target in the pointer words:
 * a link whose `i_blocks` counts no block but its extended-attribute
 * block, as Linux's `ext2_inode_is_fast_symlink` decides. */
int ext2_fast_link(const struct ext2_mount *em, const struct ext2_node *n)
{
    uint32_t attr = n->file_acl ? em->block_size / 512 : 0;

    return (n->mode & S_IFMT_) == S_IFLNK_ && n->blocks == attr;
}

/** Whether inode `ino` is one of the file system's own, which no name names. */
static int ino_reserved(const struct ext2_mount *em, uint32_t ino)
{
    return ino != EXT2_ROOT_INO &&
           (ino < em->first_ino || ino == em->journal_ino || ino == em->orphan_ino);
}

/**
 * The inode slot getter: the byte offset of inode `ino`'s slot into `*at`,
 * once its number passes Linux's check for a slot of kind `kind`
 * (fs/ext2/inode.c:1322). A READ_SLOT, the slot of a file met at run time,
 * must be the root's or at least `s_first_ino`, and within the count; a
 * number below that, or that of the journal or the orphan file wherever the
 * superblock puts them, names a reserved inode no entry may name, and is
 * logged as `ext2: inode N: bad inode number`, reported to the mount's
 * policy (`ext2_mark_error`) and -EIO, as Linux's `ext2_get_inode` reports
 * it. READ_QUIET, the check's, which reads the reserved inodes too, asks
 * only that the number be within the count, and reports nothing. Every
 * read of a slot, a load's, a store's and the batch's image of its table
 * block, comes through here. 0, or -EIO.
 */
int ext2_slot_at(struct ext2_mount *em, int kind, uint32_t ino, uint64_t *at)
{
    if (ino == 0 || ino > em->inodes) {
        klog(KLOG_WARN, "ext2", "inode %d is past the count %d", (int)ino, (int)em->inodes);
    } else if (kind != READ_QUIET && ino_reserved(em, ino)) {
        klog(KLOG_WARN, "ext2", "inode %d: bad inode number", (int)ino);
    } else {
        *at = ext2_inode_offset(em, ino);
        return 0;
    }
    if (kind != READ_QUIET) {
        ext2_mark_error(em);
    }
    return -EIO;
}

/** Copy the first `len` bytes of inode `ino`'s slot into `raw`, read as a
 * slot of kind `kind`, READ_SLOT or READ_QUIET (`ext2_slot_at`). 0, or the
 * errors of the getter and the read primitive. */
static int slot_read(struct ext2_mount *em, int kind, uint32_t ino, uint8_t *raw, uint32_t len)
{
    uint64_t at;
    int rc = ext2_slot_at(em, kind, ino, &at);

    return rc != 0 ? rc : ext2_read_bytes(em, kind, ino, at, raw, len);
}

/**
 * Whether the size of the regular file `n` is damage, as Linux judges it when
 * it loads the inode: on ext3 and ext4 one past the largest that the file's map
 * may have (`ext2_size_limit`), and on ext2 one of 2^63 bytes or more
 * (`__ext4_iget`, `ext2_iget`). A file between the two opens on ext2, where it
 * reads as far as the limit and can be cut.
 */
static int size_wrong(const struct ext2_mount *em, const struct ext2_node *n)
{
    return (n->size >> 63) != 0 ||
           (em->mnt->type != &vfs_ext2_type && n->size > ext2_size_limit(em, n));
}

/**
 * Load inode `ino` into `n`, its slot read through the getter
 * (`ext2_slot_at`), as a READ_SLOT with `report` set and a READ_QUIET
 * otherwise. The whole slot is read;
 * the owner and group have their high halves at bytes 120 and 122, and a
 * regular file's size has its high word at byte 108. An `i_extra_isize`
 * that is not a multiple of 4 or passes the slot is logged and -EIO, as
 * Linux's ext4 `__ext4_iget` refuses it, and so is a slot whose checksum is
 * wrong (`ext4_inode_sound`); with `report` set both are reported
 * to the mount's policy (`ext2_mark_error`). With `report` set, the loader
 * of a file met at run time, three more are refused as Linux's
 * `ext2_get_inode` and `ext2_iget` refuse them (fs/ext2/inode.c:1348, 1436,
 * 1455): a table block that cannot be read, a live inode with no links, a
 * mode and no deletion time, and an attribute block outside the data zone,
 * each logged, reported and -EIO, and so is a regular file of a size that no
 * file has (`size_wrong`);
 * and a freed inode, one with no links and no mode or a deletion time, is
 * -ESTALE with no report, since a walk without its directory's lock may
 * meet one that was freed after it read the number, and the caller that
 * holds the lock reports it (`ext2_stale`), as Linux's `ext2_lookup` does.
 * An orphan that the mount is ending (`ext2_orphan_ending`) loads without a
 * link, whatever stands in its deletion time, which is the next orphan's
 * number. `n` may be a node on the caller's stack that nobody cleared, so what
 * a look at the file's blocks trusts in it, the run kept last and the note of
 * fresh blocks, starts empty. 0, the read's -errno, -EIO, or -ESTALE.
 */
static int inode_load(struct ext2_mount *em, uint32_t ino, struct ext2_node *n, int report)
{
    uint8_t raw[EXT2_SLOT];
    int i, rc;

    rc = slot_read(em, report ? READ_SLOT : READ_QUIET, ino, raw, em->inode_size);
    if (rc != 0) {
        return rc;
    }
    n->ino = ino;
    n->extent.count = 0;
    n->extent.turns = 0;
    n->fresh = 0;
    n->extra_isize = 0;
    if (em->inode_size > EXT2_GOOD_OLD) {
        n->extra_isize = ext2_le16(raw + EXT2_EXTRA_ISIZE);
        if ((n->extra_isize & 3u) || EXT2_GOOD_OLD + n->extra_isize > em->inode_size) {
            klog(KLOG_WARN, "ext2", "inode %d: extra size %d does not fit its %d bytes", (int)ino,
                 (int)n->extra_isize, (int)em->inode_size);
            goto damaged;
        }
    }
    if (!ext4_inode_sound(em, ino, raw)) {
        klog(KLOG_WARN, "ext2", "inode %d: its checksum is wrong", (int)ino);
        goto damaged;
    }
    n->mode = ext2_le16(raw + 0);
    n->uid = ext2_le16(raw + 2) | (ext2_le16(raw + 120) << 16);
    n->gid = ext2_le16(raw + 24) | (ext2_le16(raw + 122) << 16);
    n->size = ext2_le32(raw + 4);
    n->atime = time_load(n, raw, 8, EXT2_ATIME_EXTRA);
    n->ctime = time_load(n, raw, 12, EXT2_CTIME_EXTRA);
    n->mtime = time_load(n, raw, 16, EXT2_MTIME_EXTRA);
    n->crtime.sec = 0;
    n->crtime.nsec = 0;
    if (ext2_extra_has(n, EXT2_CRTIME + 4)) {
        n->crtime = time_load(n, raw, EXT2_CRTIME, EXT2_CRTIME_EXTRA);
    }
    n->nlink = ext2_le16(raw + 26);
    if (report && n->nlink == 0 && (n->mode == 0 || !ext2_orphan_ending(em, ino))) {
        if (n->mode == 0 || ext2_le32(raw + 20) != 0) {
            return -ESTALE;
        }
        klog(KLOG_WARN, "ext2", "inode %d has no links, mode 0%o and no deletion time", (int)ino,
             (unsigned)n->mode);
        goto damaged;
    }
    n->flags = ext2_le32(raw + 32);
    n->blocks = blocks_get(em, n, raw);
    n->file_acl = ext2_le32(raw + 104);
    if (em->incompat & EXT2_INCOMPAT_64BIT) {
        n->file_acl |= (ext2_blk_t)ext2_le16(raw + EXT2_ACL_HIGH) << 32;
    }
    n->generation = ext2_le32(raw + 100);
    if (report && n->file_acl != 0 && ext2_zone_check(em, ino, "attribute block", n->file_acl)) {
        return -EIO;
    }
    n->attrs_inside = ext2_attrs_inside(em, n, raw);
    n->acl_absent = !n->file_acl && !n->attrs_inside;
    for (i = 0; i < (int)EXT2_NBLOCKS; i++) {
        n->block[i] = ext2_le32(raw + 40 + i * 4);
    }
    n->fast_target = ext2_fast_link(em, n);
    if ((n->mode & S_IFMT_) == S_IFREG_) {
        n->size |= (uint64_t)ext2_le32(raw + 108) << 32;
        if (report && size_wrong(em, n)) {
            klog(KLOG_WARN, "ext2", "inode %d: its size is past the largest a file has", (int)ino);
            goto damaged;
        }
    }
    return 0;
damaged:
    if (report) {
        ext2_mark_error(em);
    }
    return -EIO;
}

/** `inode_load` of a file the mount meets at run time, its damage reported
 * to the mount's policy. The caller holds no buffer. 0, -ESTALE for a freed
 * inode, or -errno. */
int ext2_inode_load(struct ext2_mount *em, uint32_t ino, struct ext2_node *n)
{
    return inode_load(em, ino, n, 1);
}

/**
 * Report that a name read under its directory's lock names inode `ino`,
 * which is freed, as Linux's `ext2_lookup` reports `deleted inode
 * referenced` (fs/ext2/namei.c:73): logged, reported to the mount's policy
 * (`ext2_mark_error`) and -EIO. The caller holds no buffer.
 */
int ext2_stale(struct ext2_mount *em, uint32_t ino)
{
    klog(KLOG_WARN, "ext2", "inode %d: a name references it, freed", (int)ino);
    ext2_mark_error(em);
    return -EIO;
}

/** `inode_load` for the check of a writable mount or remount
 * (`ext2_check_volume`), which judges the volume itself, its damage not
 * reported. 0, or -errno. */
int ext2_inode_check_load(struct ext2_mount *em, uint32_t ino, struct ext2_node *n)
{
    return inode_load(em, ino, n, 0);
}

/* ---- the nodes in memory ---- */

/* What a caller that found a node on its way out waits for: a node of the
 * mount has gone since `gone` was read from `em->nodes_gone`, under the
 * `em->table_lock` that found it. */
struct node_wait {
    const struct ext2_mount *em;
    uint32_t gone;
};

/* What a look at the node table found (`node_look`). */
enum node_found {
    NODE_NONE,   /* no node has the number; the look's fresh one, if any, has it now */
    NODE_HELD,   /* a node, which the caller holds now */
    NODE_LEAVES, /* a node nobody may hold any more, which will go */
    NODE_FAILED  /* a node whose load failed, not held */
};

/* The answer of `node_look` beside what it found. */
struct node_answer {
    struct ext2_node *n;   /* NODE_HELD: the node */
    int rc;                /* NODE_FAILED: the load's -errno */
    struct node_wait wait; /* NODE_LEAVES: until it may have gone */
    int queued;            /* NODE_LEAVES: it waited on `em->reap` */
    int ending;            /* NODE_LEAVES: its last name's remover frees its inode */
};

/** The wait condition of `node_outlive`, on a `struct node_wait`. */
static int node_went(void *arg)
{
    const struct node_wait *w = arg;

    return w->em->nodes_gone != w->gone;
}

/**
 * Wait until a node that leaves, `a` of `node_look`, may have gone, after
 * which the caller looks in the hash again, as Linux's
 * `__wait_on_freeing_inode` waits for an inode in I_FREEING. A node on
 * `em->reap` that no thread is freeing is reaped here, since the thread that
 * left it may be the caller. One that a caller under a file lock cannot reap
 * is -ESTALE, as a freed inode's load is (`inode_load`), and so is one whose
 * inode the remover of its last name frees under locks of its own, for which
 * a caller under a file lock does not wait: a name read under its directory's
 * lock that names an inode with no link count is damage, which that caller
 * reports (`ext2_stale`), and one read without the lock may have gone since.
 * 0, or -ESTALE.
 */
static int node_outlive(struct ext2_mount *em, struct node_answer *a)
{
    if ((a->queued || a->ending) && ext2_file_locks_held()) {
        return -ESTALE;
    }
    if (a->queued) {
        wq_wait_event_nointr(&em->node_wq, ext2_em_unheld, em);
        ext2_em_reap(em);
    } else {
        wq_wait_event_nointr(&em->node_wq, node_went, &a->wait);
    }
    return 0;
}

/**
 * Take the dying node `n`, which its last put left on `em->reap` to be
 * stored (`node_last`) and which no thread is ending yet, back for a caller
 * that asks for its inode again: off the list, N_LIVE with its mark, which
 * the next last put settles, and held by the caller. The inode is linked, so
 * it is the same file still, and a caller under a file lock, which could not
 * reap it, has it at once. 1, after which the caller ends the count in
 * `em->writers` that `node_last` took (`ext2_em_leave`) once it holds no
 * spinlock, or 0 when a thread has taken it to end it. The caller holds
 * `em->table_lock` and `n->state_lock`.
 */
static int node_revive(struct ext2_mount *em, struct ext2_node *n)
{
    struct ext2_node **link;
    int queued;

    spin_lock(&em->admit_lock);
    queued = n->queued;
    if (queued) {
        for (link = &em->reap; *link != n; link = &(*link)->reap_next) {
        }
        *link = n->reap_next;
        em->reap_count--;
        n->queued = 0;
    }
    spin_unlock(&em->admit_lock);
    if (queued) {
        n->state = N_LIVE;
        (void)ext2_node_ref(n, 1);
    }
    return queued;
}

/**
 * Take a hold on node `n`, which the walk of a settle found owing a store
 * (`ext2_node_owes`), in one step with the look at its state: a live one, or
 * one its last put left on `em->reap` to be stored, which comes back
 * (`node_revive`). 1; NODE_REVIVED, after which the caller ends the node's
 * count in `em->writers` (`ext2_em_leave`) once it holds no spinlock; or 0 for
 * a node that is no caller's to store, among them one whose last holder ends
 * it. The caller holds `em->table_lock`.
 */
int ext2_node_take_owed(struct ext2_mount *em, struct ext2_node *n)
{
    int taken = 0;

    spin_lock(&n->state_lock);
    if (n->state == N_LIVE) {
        taken = ext2_node_hold_live(n);
    } else if (n->state == N_DYING && !n->unlinked && node_revive(em, n)) {
        taken = NODE_REVIVED;
    }
    spin_unlock(&n->state_lock);
    return taken;
}

/**
 * Look inode `ino` up in the node table and take a hold on its node, both in
 * one step, as Linux's `find_inode_fast` does under `inode_hash_lock` and the
 * inode's `i_lock` (fs/inode.c:1054): a node whose last hold has gone, or
 * whose holder frees its inode (`ext2_node_claim`), is nobody's to take. A
 * number no node has is given to `fresh`, unless it is NULL, a node of
 * `ext2_node_make` that the caller then loads, so that of two callers that
 * ask for a cold inode at once one loads it and the other finds it
 * N_LOADING, as in Linux's `iget_locked` (fs/inode.c:1437). `a` is filled as
 * `struct node_answer` says. The caller holds no spinlock.
 */
static enum node_found node_look(struct ext2_mount *em, uint32_t ino, struct ext2_node *fresh,
                                 struct node_answer *a)
{
    enum node_found found;
    int revived;
    uint32_t flags = ext2_table_lock(em);
    struct ext2_node *n = ext2_node_find(em, ino);

    if (!n) {
        if (fresh) {
            node_insert(em, fresh, ino);
        }
        ext2_table_unlock(em, flags);
        if (fresh) {
            node_hash_grow(em);
        }
        return NODE_NONE;
    }
    spin_lock(&n->state_lock);
    revived = n->state == N_DYING && !n->unlinked && node_revive(em, n);
    if (n->state == N_FAILED) {
        a->rc = n->load_error;
        found = NODE_FAILED;
    } else if (revived || (!n->ending && ext2_node_hold_live(n))) {
        a->n = n;
        found = NODE_HELD;
    } else {
        a->wait.em = em;
        a->wait.gone = em->nodes_gone;
        a->queued = n->queued;
        a->ending = n->ending;
        found = NODE_LEAVES;
    }
    spin_unlock(&n->state_lock);
    ext2_table_unlock(em, flags);
    if (revived) {
        ext2_em_leave(em);
    }
    return found;
}

/** The wait condition of `node_join`: the node `arg` is no longer loading. */
static int node_settled(void *arg)
{
    return ((const volatile struct ext2_node *)arg)->state != N_LOADING;
}

/** Wait for the load of `n`, which the caller holds and another may be
 * loading. `n`, or NULL with `*rc` the failed load's -errno and the hold
 * given back. */
static struct ext2_node *node_join(struct ext2_mount *em, struct ext2_node *n, int *rc)
{
    uint32_t flags;

    while (!node_settled(n)) {
        wq_wait_event_nointr(&em->node_wq, node_settled, n);
    }
    if (n->state == N_LIVE) {
        return n;
    }
    flags = spin_lock_irqsave(&n->state_lock);
    *rc = n->load_error;
    spin_unlock_irqrestore(&n->state_lock, flags);
    ext2_node_unhold(em, n);
    return 0;
}

/** `ext2_node_for`, and `ext2_node_try` for `wait` 0. */
static struct ext2_node *node_for(struct ext2_mount *em, uint32_t ino, int wait, int *rc)
{
    struct ext2_node *fresh = 0;
    struct node_answer a;
    enum node_found found;

    *rc = 0;
    for (;;) {
        found = node_look(em, ino, fresh, &a);
        if (found == NODE_LEAVES) {
            *rc = wait ? node_outlive(em, &a) : -ESTALE;
            if (*rc != 0) {
                break;
            }
            continue;
        }
        if (found != NODE_NONE || fresh) {
            break;
        }
        fresh = ext2_node_make(em);
        if (!fresh) {
            klog(KLOG_WARN, "ext2", "node: no memory");
            *rc = -ENOMEM;
            break;
        }
        walk_gate(WALK_GATE_LOAD);
    }
    if (*rc == 0 && found == NODE_NONE) {
        *rc = ext2_inode_load(em, ino, fresh);
        ext2_node_settle(em, fresh, *rc);
        return *rc == 0 ? fresh : 0;
    }
    kfree(fresh);
    if (found == NODE_HELD) {
        return node_join(em, a.n, rc);
    }
    if (found == NODE_FAILED) {
        *rc = a.rc;
    }
    return 0;
}

/**
 * The node for inode `ino`, held once more if the mount has it in memory and
 * loaded into a new record otherwise; NULL with `*rc` set, -ENOMEM when the
 * heap has no room, -ESTALE for a freed inode (`inode_load`, `node_outlive`),
 * which the caller reports when it read the number under its directory's lock
 * (`ext2_stale`), or the load's -errno. The record is published N_LOADING
 * before the load, which sleeps in the cache, so that a second lookup meanwhile
 * waits for it and does not make another; a node on its way out is waited for,
 * and the inode then looked up anew, but for a linked one left on `em->reap` to
 * be stored, which is taken back (`node_revive`). The caller may hold node
 * locks: the load holds none, and a node that dies holds none it needs. The
 * caller holds no spinlock.
 *
 * The walk gate's WALK_GATE_LOAD comes once the record for a cold inode is
 * made and before it is published, where a test may stop a lookup in the
 * window its directory's lock is let go without making a second lookup wait
 * for it; the search then runs again, since the stop sleeps.
 */
struct ext2_node *ext2_node_for(struct ext2_mount *em, uint32_t ino, int *rc)
{
    return node_for(em, ino, 1, rc);
}

/** `ext2_node_for` that waits for no node on its way out, whose inode is going
 * too: -ESTALE, as for one that has gone. For the gate's owner, which holds
 * such nodes back, and for a caller it may wait for. */
struct ext2_node *ext2_node_try(struct ext2_mount *em, uint32_t ino, int *rc)
{
    return node_for(em, ino, 0, rc);
}

/**
 * The `by_number` of ext2, which reads the one inode, as Linux's
 * `ext4_nfs_get_inode` does (fs/ext4/super.c), and knows no name of it. The
 * slot of an inode that is not in memory is looked at first without a report
 * (`ext2_inode_check_load`), since a handle may carry any number, that of an
 * inode freed or never used among them, and none of them is damage. A file
 * with no name that something holds open is found, as on Linux. A slot that
 * cannot be read, or whose checksum is wrong, is -ESTALE, as Linux answers.
 */
int ext2_by_number(struct vfs_mount *mnt, uint64_t ino, uint32_t gen, void **node, void **dir,
                   char *leaf)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n;
    int rc = 0;

    (void)leaf;
    *dir = NULL;
    if (ino == 0 || ino > em->inodes || ino_reserved(em, (uint32_t)ino)) {
        return -ESTALE;
    }
    if (!ext2_node_there(em, (uint32_t)ino)) {
        n = kzalloc(sizeof(*n));
        rc = n ? ext2_inode_check_load(em, (uint32_t)ino, n) : -ENOMEM;
        if (rc == 0 && (n->nlink == 0 || n->generation != gen)) {
            rc = -ESTALE;
        }
        kfree(n);
    }
    n = rc == 0 ? ext2_node_for(em, (uint32_t)ino, &rc) : NULL;
    if (n && n->generation != gen) {
        ext2_put(mnt, n);
        n = NULL;
    }
    *node = n;
    return n ? 0 : rc == -ENOMEM ? rc : -ESTALE;
}

/** The `hold` of `vfs_ops`: one more hold on `node`, which the caller or the
 * name cache holds. Takes no lock. */
void ext2_hold(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    ext2_node_ref((struct ext2_node *)node, 1);
}

/** Store the inode of `n` for its last put or close, on a volume with a journal
 * in a handle of its own, since the caller is in none, after its fresh blocks.
 * The caller holds `n`'s lock. 0 or -errno, with the mark kept. */
static int node_store_last(struct ext2_mount *em, struct ext2_node *n)
{
    struct ext2_tx tx;
    int rc = ext2_fresh_end(em, n);

    if (rc != 0 || !n->unstored) {
        return rc;
    }
    rc = ext2_tx_begin(em, &tx, EXT2_STORE_ROOM, 0);
    if (rc == 0) {
        rc = ext2_inode_store(em, n);
        ext2_tx_end(&tx);
    }
    return rc;
}

/**
 * Store the live node `n`, whose last close `node_closed` found, if it still
 * has its mark, and count its list of shared blocks lost. The closer's hold
 * kept it until now, and `node_end` gives it back. A store that fails is logged
 * as `node_free` logs one and leaves the mark for the next. Whether it failed.
 *
 * The node is live, so another caller may have its lock and wait for
 * admission. The closer is a writer as that one is, admitted once it has the
 * lock (`ext2_em_enter_node`), and no remount waits for it before; one that ran
 * meanwhile may have stored the node (`ext2_nodes_settle`), so the mark is read
 * then. Another caller may have removed the file meanwhile too, so the hold
 * goes as any other does (`node_unref`). The caller holds no file lock and is
 * not the gate's owner.
 */
static int node_closed_store(struct ext2_mount *em, struct ext2_node *n)
{
    int rc = 0;

    ext2_em_enter_node(em, n);
    if (ext2_node_behind(n) && !n->unlinked && ext2_writes(em)) {
        rc = node_store_last(em, n);
    }
    node_list_lost(em, n);
    ext2_em_leave(em);
    ext2_node_unlock(n);
    if (rc != 0) {
        klog(KLOG_WARN, "ext2", "inode %d: not stored at its last close", (int)n->ino);
    }
    return rc != 0;
}

/** Take the node `n`, whose last hold has gone, out of memory
 * (`ext2_node_drop`). The directory that `n`, a removed one, was in, whose hold
 * is now the caller's to give back, or NULL. */
static struct ext2_node *node_gone(struct ext2_mount *em, struct ext2_node *n)
{
    struct ext2_node *up = n->up;

    ext2_node_drop(em, n);
    return up;
}

/**
 * End the dying node `n` on a mount that writes (`ext2_writes`), a stopped
 * one among them: an unlinked inode is freed, as Linux's `ext2_evict_inode`
 * frees under SB_RDONLY, and a linked one with its mark (`n->unstored`)
 * stored, as Linux's `iput_final` writes a dirty inode (fs/inode.c:1861);
 * then the node is dropped. A read-only or failed mount writes nothing, so
 * an inode left there is an orphan for e2fsck, and so is one whose free
 * fails, logged as `ext2: inode N: not freed at its last put`; a store that
 * fails is logged as `ext2: inode N: not stored at its last put`. Neither is
 * reported again, as Linux's `ext2_evict_inode` ignores a failure there
 * (fs/ext2/inode.c:86-110): the reader reported the damage it met, as the
 * store does a table block it cannot write (`ext2_inode_write`), and a
 * failed write is recorded as one, so the mount's error bit or its failure
 * keeps the valid bit off the volume. Fresh blocks that the store could not
 * tell are lost to the file with the node, so their failure goes into the
 * file's error sequence (`vfs_ino_err_set`), which syncfs(2) and the next
 * description's sync report. An unlinked inode's write-back error
 * sequence goes before its bit is freed (`ext2_release_inode`), or here on
 * a mount that writes nothing, where it would otherwise stay until the
 * unmount. The caller holds no file lock, and ends the count `node_leave` took.
 * What `node_gone` answers.
 */
static struct ext2_node *node_free(struct ext2_mount *em, struct ext2_node *n)
{
    if (ext2_writes(em)) {
        int rc = 0, freed = n->unlinked;

        ext2_node_lock(n);
        if (freed) {
            rc = ext2_release_inode(em, n);
        } else if (ext2_node_behind(n)) {
            rc = node_store_last(em, n);
        }
        ext2_node_unlock(n);
        if (rc != 0) {
            klog(KLOG_WARN, "ext2", "inode %d: not %s at its last put", (int)n->ino,
                 freed ? "freed" : "stored");
        }
        if (rc != 0 && !freed && n->fresh) {
            vfs_ino_err_set(em->mnt, n->ino, rc);
        }
    } else if (n->unlinked) {
        vfs_ino_forget(em->mnt, n->ino);
    }
    return node_gone(em, n);
}

/* What the caller that dropped the last hold of a node does with it
 * (`node_last`), or the last but those that only keep its name
 * (`node_closed`). */
enum node_end {
    END_NONE,  /* nothing: another hold stays */
    END_DROP,  /* drop it at once: its inode is as the cache has it */
    END_FREE,  /* free or store its inode, then drop it (`node_free`) */
    END_STORE, /* store its inode, then give the hold back (`node_closed_store`) */
    END_QUEUED /* nothing: it is on `em->reap`, for `ext2_em_reap` */
};

/**
 * Give the node `n` to the caller, a dying one to end, END_FREE, or a live one
 * to store after its last close, END_STORE, or to `em->reap`, END_QUEUED.
 *
 * A dying node is counted as a writer without waiting, since a remount that is
 * closing the mount must see it and the caller may be a writer it waits for. A
 * caller with no file lock ends it now; any other leaves it on `em->reap`,
 * since the free takes node locks and a group's lock out of order and both
 * wait on the disk, and so does every caller while the gate's owner holds the
 * final puts back (`ext2_em_hold`). The hold is read under `em->admit_lock`
 * with the count, so that a put that finds none is one the owner waits for.
 *
 * A live node is no writer until its store is admitted (`node_closed_store`).
 * It goes on `em->reap` too while the gate is closed, for the caller that
 * opens it, since the closer may be the gate's owner. The caller has
 * `n->state_lock`.
 */
static enum node_end node_leave(struct ext2_mount *em, struct ext2_node *n)
{
    int dying = n->state == N_DYING;
    int queued;

    spin_lock(&em->admit_lock);
    em->writers += dying;
    queued = ext2_file_locks_held() || (dying ? em->holding : em->closing);
    if (queued) {
        n->queued = 1;
        n->reap_next = em->reap;
        em->reap = n;
        em->reap_count += dying;
    }
    spin_unlock(&em->admit_lock);
    if (queued) {
        return END_QUEUED;
    }
    return dying ? END_FREE : END_STORE;
}

/**
 * Whether the put that finds the word of the count of `n` at `seen` is its
 * last close: only entries of the name cache and overlays that keep a name of
 * it (`n->kept`) hold the live, linked node beside it, and of such entries, if
 * there are any, one was put there by a call that made or moved the name
 * (`n->name_made`). What the last put of a node that nothing keeps does is
 * then done now, so that a name's stay in memory does not put off what the
 * device is given: a change no store has put in the block cache is stored
 * (`node_last`), and the node's list of shared blocks counts as lost
 * (`ext2_node_drop`). The caller has `n->state_lock`.
 */
static int node_closed(const struct ext2_node *n, unsigned int seen)
{
    unsigned int idle = n->names + n->kept;

    return idle > 0 && (seen & EXT2_REF_HOLDS) == idle + 1 && (n->name_made || n->names == 0) &&
           n->state == N_LIVE && !(seen & EXT2_REF_UNLINKED);
}

/**
 * What becomes of node `n`, whose last hold has just gone, decided in the
 * same hold of `n->state_lock`, which the caller has: an unlinked inode, and
 * a live one with a change no store has put in the cache (`n->unstored`) on a
 * mount that writes, are freed or stored before the node goes, as Linux's
 * `iput_final` writes a dirty inode before it evicts it (fs/inode.c:1886), and
 * so is one with fresh blocks (`ext2_node_behind`); any other node is dropped
 * at once. A fenced node (`n->fenced`) is dropped
 * whatever `unlinked` says, since nothing may be written through it or
 * freed from what it names: an unlinked one stays allocated on the disk for
 * e2fsck, whose error bit the fence set, as Linux's `ext2_evict_inode`
 * deletes only an inode that is not bad (fs/ext2/inode.c:77). A node whose
 * load failed, or a new inode's that was never made, is not live, and its
 * mark names nothing.
 *
 * One to free or store is N_DYING, and `node_leave` says who ends it. The
 * watches of an unlinked inode end here, with its last hold, though its free
 * may wait until the caller has let go of the directory it left, whose watches
 * then hear of the removal after them (`vfs_unlink_name`).
 */
static enum node_end node_last(struct ext2_mount *em, struct ext2_node *n)
{
    if (n->unlinked) {
        inotify_gone(em->mnt, n->ino);
    }
    if (n->fenced ||
        (!n->unlinked && !(ext2_node_behind(n) && n->state == N_LIVE && ext2_writes(em)))) {
        return END_DROP;
    }
    n->state = N_DYING;
    return node_leave(em, n);
}

/**
 * Drop a hold on `n`, the word of whose count the caller has seen at `seen`,
 * with what the caller then does with the node in `*end`: 1, or 0 with nothing
 * done when the count or a mark beside it is another by now. The count reaches
 * 0 and `node_last` decides in one hold of `n->state_lock`, so that a lookup
 * finds the node held, or on its way out, and never between the two, as Linux's
 * `iput` takes `i_lock` for the last count and sets I_FREEING under it
 * (fs/inode.c:1945). The hold of a last close (`node_closed`) with an inode to
 * store stays until that is done; from then on the entries hold the node as any
 * other does. With `failed`, for the hold of a close whose store failed, no
 * other close is acted on.
 */
static int node_unref_from(struct ext2_mount *em, struct ext2_node *n, unsigned int seen,
                           int failed, enum node_end *end)
{
    volatile unsigned int *p = (volatile unsigned int *)&n->refs;
    uint32_t flags = spin_lock_irqsave(&n->state_lock);
    int closed = !failed && node_closed(n, seen);
    unsigned int left = closed ? (seen - 1u) & ~EXT2_REF_MADE : seen - 1u;

    if ((seen & EXT2_REF_HOLDS) == 0) {
        k_panic("ext2: a put of an inode that nobody holds");
    }
    if (closed && *p == seen && ext2_node_behind(n) && !n->fenced && ext2_writes(em)) {
        n->name_made = 0;
        node_mark(n, EXT2_REF_MADE, 0);
        *end = node_leave(em, n);
    } else if (arch_atomic_cmpxchg(p, seen, left) != seen) {
        spin_unlock_irqrestore(&n->state_lock, flags);
        return 0;
    } else if ((seen & EXT2_REF_HOLDS) > 1) {
        if (closed) {
            n->name_made = 0;
            node_list_lost(em, n);
        }
        *end = END_NONE;
    } else {
        *end = node_last(em, n);
    }
    spin_unlock_irqrestore(&n->state_lock, flags);
    if (*end == END_QUEUED && em->closing) {
        wq_wake_all(&em->node_wq);
    }
    return 1;
}

/**
 * Drop a hold on `n` whatever the count is, `failed` as for
 * `node_unref_from`: what the caller then does with the node (`node_end`).
 * Every put but the one with no lock comes here.
 *
 * The record of a file's shared mappings holds the node twice while it has a
 * writer, and lets it go at the put that leaves only those two
 * (`filemap_evict_unlinked`). So a removed file's count is lowered in one step
 * from the word this put looked at, which says that the file is removed
 * (EXT2_REF_UNLINKED), and looked at again when it has changed, by a put
 * beside this one, by the record's or by the call that removes the last name:
 * of any puts at the same time one finds itself the third. The batch is
 * drained before that look, since the drain sleeps.
 *
 * A record may get its writer behind the question whether there is one, and two
 * other holds be given back, which leaves the count as it was. The put
 * therefore marks the word before it asks (EXT2_REF_ASKED), in one step from
 * the word it looked at, and the open of the writer's handle takes the mark
 * away (`ext2_node_opened`): the step that lowers the count then fails, and the
 * put asks again. No other put can set the mark again meanwhile, since the
 * count is three with this put's hold and the writer's two.
 */
static enum node_end node_unref(struct ext2_mount *em, struct ext2_node *n, int failed)
{
    volatile unsigned int *p = (volatile unsigned int *)&n->refs;
    unsigned int seen, asked;
    enum node_end end;

    do {
        seen = *p;
        if ((seen & EXT2_REF_UNLINKED) && !ext2_file_locks_held() && em->wb && em->wb->count) {
            (void)ext2_writeback_drain(em);
            seen = *p;
        }
        while ((seen & EXT2_REF_UNLINKED) && (seen & EXT2_REF_HOLDS) == 3) {
            asked = seen | EXT2_REF_ASKED;
            if (arch_atomic_cmpxchg(p, seen, asked) == seen) {
                filemap_evict_unlinked(em->mnt, n->ino, n);
                seen = asked;
                break;
            }
            seen = *p;
        }
    } while (!node_unref_from(em, n, seen, failed, &end));
    return end;
}

/**
 * Do with node `n` what `end` says, and then give back the hold that this one
 * had: a removed directory's on the one it was in (`n->up`), which may be the
 * last of that one too, and so on up, as Linux's `dput` goes on with the parent
 * of a dentry it ends (fs/dcache.c); or the closer's on a node whose store
 * `node_closed_store` made. A program makes such a row of removed directories
 * as long as it likes, so this is a loop.
 *
 * The free of a node ends its count in `em->writers` only once the hold on the
 * next is given back, which counts that one if it is to be freed too: a remount
 * that waits for the writers finds the whole row freed, and not a removed
 * directory that nobody has open. It ends before the next is stored, which
 * waits at the gate that the remount has closed (`node_closed_store`).
 */
static void node_end(struct ext2_mount *em, struct ext2_node *n, enum node_end end)
{
    while (end != END_NONE && end != END_QUEUED) {
        struct ext2_node *next = n;
        int frees = end == END_FREE, failed = 0;

        if (end == END_STORE) {
            failed = node_closed_store(em, n);
        } else {
            next = frees ? node_free(em, n) : node_gone(em, n);
        }
        end = next ? node_unref(em, next, failed) : END_NONE;
        if (frees) {
            ext2_em_leave(em);
        }
        n = next;
    }
}

/** Drop a hold on `n`, and end the node with the last. */
static void node_put(struct ext2_mount *em, struct ext2_node *n)
{
    node_end(em, n, node_unref(em, n, 0));
}

/**
 * Whether the caller's hold on `n`, whose last name it has removed, is the
 * only one: then the inode is the caller's to free, and no lookup takes a
 * hold on the node from now on, which waits until the node has gone
 * (`node_look`). A walk that found the node in the name cache just before may
 * hold it a moment still, until it sees that the name has gone.
 */
int ext2_node_claim(struct ext2_node *n)
{
    uint32_t flags = spin_lock_irqsave(&n->state_lock);
    int alone = (n->refs & EXT2_REF_HOLDS) == 1;

    n->ending = alone;
    spin_unlock_irqrestore(&n->state_lock, flags);
    return alone;
}

/** Take a node off `em->reap` for the caller to end, or a live one to store,
 * or NULL when none is left for it: while the final puts are held back none is,
 * and while the gate is closed no live one, whose store waits for it. In one
 * step, so that each node has one thread that ends it. */
static struct ext2_node *reap_take(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->admit_lock);
    struct ext2_node **link = &em->reap;
    struct ext2_node *n = 0;

    if (!em->holding) {
        while (*link && em->closing && (*link)->state == N_LIVE) {
            link = &(*link)->reap_next;
        }
        n = *link;
    }
    if (n) {
        *link = n->reap_next;
        em->reap_count -= n->state == N_DYING;
        n->queued = 0;
    }
    spin_unlock_irqrestore(&em->admit_lock, flags);
    return n;
}

/**
 * Free the dying nodes `em->reap` holds and store the live ones, each after a
 * drain of the batch, so that no block is freed while an older write is
 * pending, unless the caller holds a file lock, which leaves them for the next
 * caller, or while a remount holds them back (`ext2_em_hold`) or, for the
 * live ones, has the gate closed, which reaps them once it has opened the
 * mount. Called at the end of an operation, at the last unlock of a node, at a
 * put and in `ext2_sync`, so an unmount leaves none. The first look at the list
 * takes no lock and only returns when it is empty; a node added after it is the
 * next caller's.
 */
void ext2_em_reap(struct ext2_mount *em)
{
    struct ext2_node *volatile *reap = &em->reap;
    struct ext2_node *n;

    if (!*reap || ext2_file_locks_held()) {
        return;
    }
    while (!ext2_file_locks_held() && (n = reap_take(em)) != 0) {
        if (em->wb && em->wb->count) {
            (void)ext2_writeback_drain(em);
        }
        node_end(em, n, n->state == N_LIVE ? END_STORE : END_FREE);
    }
}

/**
 * The `put` of `vfs_ops`: drop a hold on `node`, and free the node with the
 * last; it takes no lock but those of an unlinked inode's free.
 *
 * An unlinked inode keeps its blocks until its last holder goes, which is
 * what makes an open unlinked file work, and a put of one by a caller with
 * no file lock drains the batch first, so no block is freed while an older
 * write is pending. Its last put marks it N_DYING and frees it on a writable
 * mount (`node_last`, `node_free`); a crash before this leaves an orphan for
 * e2fsck. The last put of a linked inode with a change not yet stored stores
 * it the same way before the node goes, and so does the last but those that
 * only keep the inode's name in memory (`node_closed`).
 */
void ext2_put(struct vfs_mount *mnt, void *node)
{
    struct ext2_mount *em = ext2_em_of(mnt);

    if (ext2_put_unless_last(mnt, node)) {
        return;
    }
    node_put(em, node);
    ext2_em_reap(em);
}

/**
 * The `put_unless_last` of `vfs_ops`: drop a hold on `node` in one atomic
 * step when another hold stays and the inode is linked, as Linux's `iput`
 * drops a count above one without `i_lock` (fs/inode.c:1964). 1 when it did;
 * 0 with nothing changed when the caller must `put`, for the last hold, for an
 * unlinked inode's, whose put drains the batch and may free blocks, or for
 * one that may be a last close (`node_closed`): a call left a name of the
 * inode in the name cache, or an overlay keeps one.
 *
 * The three are marks in the word of the count (EXT2_REF_MARKS), so the step
 * that lowers the count is the one that finds none of them set: a caller that
 * takes a hold, sets a mark and gives the hold back between this put's look
 * and its step leaves the count as it was read, and a mark read from a field
 * of its own would pass for clear.
 */
int ext2_put_unless_last(struct vfs_mount *mnt, void *node)
{
    struct ext2_node *n = node;
    volatile unsigned int *p = (volatile unsigned int *)&n->refs;
    unsigned int old;

    (void)mnt;
    do {
        old = *p;
        if (old < 2 || old > EXT2_REF_HOLDS) {
            return 0;
        }
    } while (arch_atomic_cmpxchg(p, old, old - 1u) != old);
    return 1;
}

/** The `hold_unless_gone` of `vfs_ops`: one more hold on a node found with
 * none, unless its last has gone (`ext2_node_hold_live`). */
int ext2_hold_unless_gone(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return ext2_node_hold_live(node);
}

void ext2_name_held(void *node, int delta, int made)
{
    struct ext2_node *n = node;
    uint32_t flags = spin_lock_irqsave(&n->state_lock);

    n->names += (uint32_t)delta;
    if (made || n->names == 0) {
        n->name_made = made;
        node_mark(n, EXT2_REF_MADE, made);
    }
    spin_unlock_irqrestore(&n->state_lock, flags);
}

void ext2_kept(void *node, int delta)
{
    struct ext2_node *n = node;
    uint32_t flags = spin_lock_irqsave(&n->state_lock);

    if (delta > 0) {
        ext2_node_ref(n, 1);
    }
    n->kept += (uint32_t)delta;
    node_mark(n, EXT2_REF_KEPT, n->kept != 0);
    spin_unlock_irqrestore(&n->state_lock, flags);
}

int ext2_put_writes_nothing(const struct vfs_mount *mnt, const void *node)
{
    const struct ext2_mount *em = mnt->priv;
    const struct ext2_node *n = node;

    return !em->reap && !n->unlinked && !ext2_node_owes(n) && !n->nshared && !n->shared_over &&
           !n->unlisted;
}

/* ---- attributes ---- */

/** Read the held inode's type, permissions, owner IDs and the flags lsattr
 * sees, of which a regular file has no EXT2_PROJINHERIT_FL, for a path walk
 * and the guards of a change (`walk_attrs`), with no lock: the first three as
 * one change left them (`node_rights_read`). */
void ext2_walk_attrs(void *node, struct vfs_stat *st)
{
    const struct ext2_node *n = node;
    struct node_rights r;

    node_rights_read(n, &r);
    st->mode = r.mode;
    st->uid = r.uid;
    st->gid = r.gid;
    st->flags = n->flags & EXT2_FL_USER_VISIBLE;
    if ((st->mode & S_IFMT_) == S_IFREG_) {
        st->flags &= ~EXT2_PROJINHERIT_FL;
    }
    st->flags_known = 1;
}

/**
 * The `getattr` of `vfs_ops`: the inode's fields as the node has them, with
 * `i_blocks`, the generation, the flags lsattr sees and, where the inode has
 * room for it (`ext2_extra_has`), the time it was made, copied with no lock a
 * word at a time, as Linux's `generic_fillattr` reads the inode without its
 * lock, but for the size and the blocks (`node_wide`) and the mode with the
 * owner and group (`ext2_walk_attrs`), each read whole. A device's numbers are
 * in the old encoding in the first pointer word, major and minor a byte each,
 * or in the new one in the second when the first is zero, and `rdev` packs them
 * as the kernel does. Always 0.
 */
int ext2_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    struct ext2_node *n = node;

    (void)mnt;
    k_memset(st, 0, sizeof(*st));
    ext2_walk_attrs(n, st);
    st->nlink = n->nlink;
    st->size = node_wide(n, &n->size);
    st->ino = n->ino;
    if ((n->mode & S_IFMT_) == S_IFCHR_ || (n->mode & S_IFMT_) == S_IFBLK_) {
        uint32_t major, minor;

        if (n->block[0] != 0) {
            major = (n->block[0] >> 8) & 0xFFu;
            minor = n->block[0] & 0xFFu;
        } else {
            uint32_t v = n->block[1];

            major = (v >> 8) & 0xFFFu;
            minor = (v & 0xFFu) | ((v >> 12) & 0xFFF00u);
        }
        st->rdev = (major << 8) | (minor & 0xFFu) | ((minor & 0xFFF00u) << 12);
    }
    st->atime_sec = n->atime.sec;
    st->atime_nsec = n->atime.nsec;
    st->mtime_sec = n->mtime.sec;
    st->mtime_nsec = n->mtime.nsec;
    st->ctime_sec = n->ctime.sec;
    st->ctime_nsec = n->ctime.nsec;
    if (ext2_extra_has(n, EXT2_CRTIME + 4)) {
        st->btime_sec = n->crtime.sec;
        st->btime_nsec = n->crtime.nsec;
        st->btime_known = 1;
    }
    st->blocks = node_wide(n, &n->blocks);
    st->blocks_known = 1;
    st->generation = n->generation;
    st->generation_known = 1;
    return 0;
}

/** Clamp seconds to ext2's signed 32-bit range and return the disk bits. */
static uint32_t time_seconds(int64_t sec)
{
    if (sec < -2147483647 - 1) {
        return 0x80000000u;
    }
    if (sec > 2147483647) {
        return 0x7FFFFFFFu;
    }
    return (uint32_t)sec;
}

/** The real time in seconds, clamped to ext2's signed 32-bit range, for
 * the deletion time and the generation. */
uint32_t ext2_now_seconds(void)
{
    int64_t sec = 0, nsec = 0;

    rtc_realtime(&sec, &nsec);
    return time_seconds(sec);
}

/**
 * The time `sec` and `nsec` as inode `n` can hold it in the field whose
 * extra word ends at `extra_end`: with the extra word, seconds from 1901
 * to 2446 and the nanoseconds; without, ext2's signed 32-bit seconds and
 * no nanoseconds. Seconds past either end are clamped to it.
 */
struct ext2_time ext2_time_fit(const struct ext2_node *n, uint32_t extra_end, int64_t sec,
                               int64_t nsec)
{
    struct ext2_time t;
    int64_t max = ext2_extra_has(n, extra_end) ? EXT2_TIME_MAX_EXTRA : EXT2_TIME_MAX32;

    t.sec = sec < EXT2_TIME_MIN ? EXT2_TIME_MIN : sec > max ? max : sec;
    t.nsec = 0;
    if (ext2_extra_has(n, extra_end) && nsec > 0 && nsec < 1000000000) {
        t.nsec = (uint32_t)nsec;
    }
    return t;
}

/**
 * Mark node `n` as changed in memory past its last store (`n->unstored`),
 * as Linux's `mark_inode_dirty` marks an inode at every change
 * (fs/ext2/dir.c:92-95, fs/ext2/inode.c:603 and 1303). The primitive that
 * changes a field `inode_encode` writes calls it with the change, so that a
 * store in the middle of an operation, which clears the mark, cannot leave a
 * later change unmarked: `ext2_node_size_set`, `ext2_node_blocks_add` and
 * `ext2_node_blocks_sub`, `ext2_node_slot_set`, `ext2_node_nlink_set`,
 * `ext2_stamp` and, for any other field, `EXT2_NODE_SET`. Only the load and
 * the batch, which holds its nodes until its drain stores them, change the
 * fields without it. The caller holds `n`'s lock or has the node alone. The
 * mark keeps the node from being dropped, synced past or left behind the
 * valid bit until a store of it succeeds.
 */
void ext2_node_dirty(struct ext2_node *n)
{
    n->unstored |= EXT2_MARKED;
}

/** Set `n`'s `i_blocks` to `sectors` 512-byte units without its mark, for a
 * piece of the file-write batch, as `ext2_node_size_batch` sets the size. */
void ext2_node_blocks_batch(struct ext2_node *n, uint64_t sectors)
{
    uint32_t flags = node_seq_begin(n);

    n->blocks = sectors;
    node_seq_end(n, flags);
}

/** Set `n`'s `i_blocks` to `sectors` 512-byte units and mark the node
 * (`ext2_node_dirty`). */
void ext2_node_blocks_set(struct ext2_node *n, uint64_t sectors)
{
    ext2_node_dirty(n);
    ext2_node_blocks_batch(n, sectors);
}

/** Add `sectors` 512-byte units to `n`'s `i_blocks` and mark the node
 * (`ext2_node_dirty`). */
void ext2_node_blocks_add(struct ext2_node *n, uint32_t sectors)
{
    ext2_node_blocks_set(n, n->blocks + sectors);
}

/** Take `sectors` 512-byte units from `n`'s `i_blocks`, down to 0 at the
 * least, and mark the node (`ext2_node_dirty`). */
void ext2_node_blocks_sub(struct ext2_node *n, uint32_t sectors)
{
    ext2_node_blocks_set(n, n->blocks >= sectors ? n->blocks - sectors : 0);
}

/** How many more blocks of the volume `n`'s `i_blocks` can count, 2^31 at most:
 * its field on the disk has 32 bits, or with the feature `huge_file` 48. */
uint32_t ext2_node_blocks_room(const struct ext2_mount *em, const struct ext2_node *n)
{
    uint64_t most = em->ro_compat & EXT2_RO_HUGE_FILE ? 0xFFFFFFFFFFFFull : 0xFFFFFFFFull;
    uint64_t left = n->blocks < most ? (most - n->blocks) >> (em->block_shift - 9) : 0;

    return left < 0x80000000u ? (uint32_t)left : 0x80000000u;
}

/** Set the block pointer `*slot` of `n`'s tree to `b`: one in a pointer block
 * at byte `slot_at` of the volume is the caller's copy, which it writes there
 * itself, and one in the inode, for a `slot_at` of 0, marks the node
 * (`ext2_node_dirty`). */
void ext2_node_slot_set(struct ext2_node *n, uint32_t *slot, uint64_t slot_at, uint32_t b)
{
    if (slot_at == 0) {
        ext2_node_dirty(n);
    }
    *slot = b;
}

/** Set the link count of `n` to `nlink` and mark the node
 * (`ext2_node_dirty`). */
void ext2_node_nlink_set(struct ext2_node *n, uint32_t nlink)
{
    ext2_node_dirty(n);
    n->nlink = nlink;
}

/** Set the times of `n` that `which` selects (T_ATIME, T_MTIME, T_CTIME)
 * to the real time, as finely as the inode keeps each, and mark the node
 * (`ext2_node_dirty`). */
void ext2_stamp(struct ext2_node *n, int which)
{
    ext2_node_dirty(n);
    ext2_stamp_batch(n, which);
}

/** `ext2_stamp` without the mark, for a piece of the file-write batch,
 * which holds the node until its drain stores it. */
void ext2_stamp_batch(struct ext2_node *n, int which)
{
    int64_t sec = 0, nsec = 0;

    rtc_realtime(&sec, &nsec);
    if (which & T_ATIME) {
        n->atime = ext2_time_fit(n, EXT2_ATIME_EXTRA + 4, sec, nsec);
    }
    if (which & T_MTIME) {
        n->mtime = ext2_time_fit(n, EXT2_MTIME_EXTRA + 4, sec, nsec);
    }
    if (which & T_CTIME) {
        n->ctime = ext2_time_fit(n, EXT2_CTIME_EXTRA + 4, sec, nsec);
    }
}

/** Put time `t` into the low word at `raw + lo` and, where the extra bytes
 * of `n` reach past `extra`, the extra word there. `t` is in the range
 * `ext2_time_fit` gives. */
static void time_put(const struct ext2_node *n, uint8_t *raw, uint32_t lo, uint32_t extra,
                     struct ext2_time t)
{
    uint32_t low = (uint32_t)(uint64_t)t.sec;
    uint32_t epoch = (uint32_t)((uint64_t)(t.sec - (int32_t)low) >> 32) & 3u;

    LE32_PUT(raw + lo, low);
    if (ext2_extra_has(n, extra + 4)) {
        LE32_PUT(raw + extra, epoch | (t.nsec << 2));
    }
}

/** The byte offset on the volume of inode `ino`'s slot, found through its
 * group's descriptor. */
uint64_t ext2_inode_offset(const struct ext2_mount *em, uint32_t ino)
{
    uint32_t g = (ino - 1) / em->ipg;
    uint32_t index = (ino - 1) % em->ipg;

    return ext2_gd_place(em, g, EXT2_INODE_TABLE) * em->block_size +
           (uint64_t)index * em->inode_size;
}

/**
 * Set the superblock's `large_file` read-only-compatible flag, written
 * through. e2fsck expects it once a regular file reaches 2 GiB, and the
 * flag is set before the inode that needs it is stored, so a stop between
 * the two leaves a volume e2fsck finds no fault in. It is set in memory only
 * once block 0 in the cache has it: the write may sleep, and whoever finds it
 * in memory, without `em->super`, stores a large inode that waits for nothing
 * more than what is dirty by then. With a journal the flag goes in the caller's
 * handle, which stores the inode too. 0, or -errno.
 */
static int large_file_flag(struct ext2_mount *em)
{
    struct ext2_meta m;
    uint8_t raw[4], *sb;
    int rc;

    ext2_super_lock(em);
    LE32_PUT(raw, em->ro_compat | EXT2_RO_LARGE_FILE);
    if (em->journal) {
        rc = ext2_super_get(em, META_CHANGE, &m, &sb);
        if (rc == 0) {
            k_memcpy(sb + 100, raw, 4);
            rc = ext2_meta_put(&m, 1);
        }
    } else {
        rc = ext2_write_bytes(em, 1024 + 100, raw, 4, WRITE_THROUGH | WRITE_KIND(READ_SUPER));
    }
    if (rc == 0) {
        (void)ext2_feature_add(em, &em->ro_compat, EXT2_RO_LARGE_FILE);
    }
    ext2_super_unlock(em);
    return rc;
}

/**
 * Encode the fields of `n` this driver keeps into the inode `raw`, leaving its
 * other bytes as they are; the deletion time is cleared, or has the next
 * orphan's number for a file on that list (`ext2_orphan_next`). On a volume of
 * large inodes `raw` has EXT2_LARGE bytes or more, and the extra size and the
 * extra fields it covers are written too. A drain encodes a node that another
 * process may be changing under the node's lock, so the size and the blocks are
 * each read whole (`node_wide`), and the mode, the owner and the group as one
 * change left them (`node_rights_read`). The times are read a word at a time,
 * as Linux's `__ext2_write_inode` reads them: whoever changes them stores the
 * node again once the drain has ended (`ext2_writeback_keeps`).
 */
static void inode_encode(struct ext2_mount *em, const struct ext2_node *n, uint8_t *raw)
{
    uint64_t size = node_wide(n, &n->size);
    struct node_rights r;
    int i;

    node_rights_read(n, &r);
    if (n->fresh && n->fresh->size < size) {
        size = n->fresh->size;
    }
    LE16_PUT(raw + 0, r.mode);
    LE16_PUT(raw + 2, r.uid & 0xFFFFu);
    LE32_PUT(raw + 4, (uint32_t)size);
    time_put(n, raw, 8, EXT2_ATIME_EXTRA, n->atime);
    time_put(n, raw, 12, EXT2_CTIME_EXTRA, n->ctime);
    time_put(n, raw, 16, EXT2_MTIME_EXTRA, n->mtime);
    LE32_PUT(raw + 20, ext2_orphan_next(em, n->ino)); /* i_dtime, which a live inode has none of */
    LE16_PUT(raw + 24, r.gid & 0xFFFFu);
    LE16_PUT(raw + 26, n->nlink);
    blocks_put(em, n, raw);
    LE32_PUT(raw + 32, n->flags);
    for (i = 0; i < (int)EXT2_NBLOCKS; i++) {
        LE32_PUT(raw + 40 + i * 4, n->block[i]);
    }
    LE32_PUT(raw + 100, n->generation);
    LE32_PUT(raw + 104, (uint32_t)n->file_acl);
    if (em->incompat & EXT2_INCOMPAT_64BIT) {
        LE16_PUT(raw + EXT2_ACL_HIGH, (uint32_t)(n->file_acl >> 32));
    }
    LE16_PUT(raw + 120, (r.uid >> 16) & 0xFFFFu);
    LE16_PUT(raw + 122, (r.gid >> 16) & 0xFFFFu);
    if ((r.mode & S_IFMT_) == S_IFREG_) {
        LE32_PUT(raw + 108, (uint32_t)(size >> 32));
    }
    if (em->inode_size > EXT2_GOOD_OLD) {
        LE16_PUT(raw + EXT2_EXTRA_ISIZE, n->extra_isize);
        if (ext2_extra_has(n, EXT2_CRTIME + 4)) {
            time_put(n, raw, EXT2_CRTIME, EXT2_CRTIME_EXTRA, n->crtime);
        }
    }
}

/** Whether byte `at` of an inode slot holds one of its times: the access,
 * change and modification times, their extra words and the creation time. */
static int inode_time_byte(uint32_t at)
{
    return (at >= 8 && at < 20) || (at >= EXT2_CTIME_EXTRA && at < EXT2_CRTIME_EXTRA + 4);
}

/** Whether the bytes `len` of an inode slot changed from `was` to `now` in
 * a field other than the times and the deletion time, which the encoder
 * clears on a live inode whatever the slot had: a change that only
 * `ext2_node_dirty` makes legal. */
static int inode_field_changed(const uint8_t *was, const uint8_t *now, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++) {
        if (now[i] != was[i] && !inode_time_byte(i) && (i < 20 || i >= 24)) {
            return 1;
        }
    }
    return 0;
}

/** Set `n->dirty_meta` under `em->share_lock`, which an `fsync` clears
 * without `n`'s lock. Call after the table buffer's store attempt, so a
 * sync cannot take a completed store's mark before that store. */
void ext2_node_meta_dirty(struct ext2_mount *em, struct ext2_node *n)
{
    uint32_t flags = spin_lock_irqsave(&em->share_lock);

    n->dirty_meta = 1;
    spin_unlock_irqrestore(&em->share_lock, flags);
}

/**
 * Write a directory's new empty block `b`, every cache block of it, and
 * flush the disk, before the store of the inode that names it: a failed
 * store ended the order that kept the block ahead of the inode
 * (`dir_grow`). 0, or -errno with the block still dirty.
 */
static int growth_write(struct ext2_mount *em, uint32_t b)
{
    uint64_t off = (uint64_t)b * em->block_size, blk;
    int rc = 0;

    for (blk = off >> em->cache_shift;
         rc == 0 && blk <= (off + em->block_size - 1) >> em->cache_shift; blk++) {
        rc = bcache_sync_block(em->dev, blk);
    }
    return rc == 0 ? bcache_flush(em->dev) : rc;
}

/** `inode_encode` of `n` over the `len` bytes of its slot at `raw`; return
 * 1 when a byte other than a time's changes, else 0. The caller publishes
 * that change with `ext2_node_meta_dirty` after storing the table buffer. */
int ext2_inode_encode(struct ext2_mount *em, struct ext2_node *n, uint8_t *raw, uint32_t len)
{
    uint8_t was[EXT2_LARGE];
    uint32_t i;

    k_memcpy(was, raw, len);
    inode_encode(em, n, raw);
    for (i = 0; i < len; i++) {
        if (raw[i] != was[i] && !inode_time_byte(i)) {
            return 1;
        }
    }
    return 0;
}

/** Whether the inode of `n` with a size of `size` bytes needs the superblock's
 * `large_file` flag, which does not have it (`large_file_flag`). */
static int large_file_new(const struct ext2_mount *em, const struct ext2_node *n, uint64_t size)
{
    return (n->mode & S_IFMT_) == S_IFREG_ && size >= 0x80000000u &&
           !(em->ro_compat & EXT2_RO_LARGE_FILE);
}

/** Set the superblock's `large_file` flag when `n`, on a volume with a journal,
 * needs it for the size `size` that the caller's handle gives it: before the
 * handle's first change, since a read of the superblock that failed at the
 * store would leave the change in the handle without the inode. 0 or -errno. */
int ext2_large_ready(struct ext2_mount *em, const struct ext2_node *n, uint64_t size)
{
    return em->journal && large_file_new(em, n, size) ? large_file_flag(em) : 0;
}

/** Have all that the store of `n` with the size `size` changes, before the
 * first change of the caller's handle that the inode leads to: the leave for
 * its table block, which keeps the block in the cache, and the `large_file`
 * flag (`ext2_large_ready`). Only an aborted journal fails the store then. The
 * caller holds `n`'s lock and no buffer. 0 or -errno. */
int ext2_inode_ready(struct ext2_mount *em, const struct ext2_node *n, uint64_t size)
{
    struct ext2_meta m;
    uint64_t at;
    int rc = ext2_slot_at(em, READ_SLOT, n->ino, &at);

    rc = rc == 0 ? ext2_large_ready(em, n, size) : rc;
    if (rc == 0) {
        rc = ext2_meta_get(em, META_INODE, n->ino, at >> em->block_shift, META_CHANGE, &m);
    }
    return rc != 0 ? rc : ext2_meta_put(&m, 0);
}

/**
 * The node on the mount's list after `at`, or the first for a NULL `at`, that
 * somebody holds, held once more for the caller, or NULL. A dying node is
 * passed over: it is the inode of a removed file, which no lookup finds. `at`,
 * which the caller holds and gives back, keeps the place in the list.
 */
static struct ext2_node *node_after(struct ext2_mount *em, const struct ext2_node *at)
{
    uint32_t flags = ext2_table_lock(em);
    struct ext2_node *n = at ? at->next : em->nodes;

    while (n && !ext2_node_hold_live(n)) {
        n = n->next;
    }
    ext2_table_unlock(em, flags);
    return n;
}

/**
 * Compare each inode in memory with its slot on the volume, for a remount to
 * write that has just read the volume again (`volume_again`). One whose fields
 * differ, but for its times, was changed there by somebody else, and a store of
 * the node would put back what it was. The node of an open file cannot be
 * loaded anew, since a writer that waits for the remount may hold its lock. A
 * load under way is waited for, which may have read the slot before the cache
 * was dropped. The caller has closed the mount to writers (`ext2_em_close`), no
 * node owes a store, and it holds no file lock. 0; -EUCLEAN, logged as `ext2:
 * remount: inode N: in use and changed on the disk`; or the read's -errno.
 */
int ext2_nodes_same(struct ext2_mount *em)
{
    uint8_t was[EXT2_SLOT], now[EXT2_SLOT];
    struct ext2_node *at = 0, *n;
    int rc = 0;

    while (rc == 0 && (n = node_after(em, at)) != 0) {
        if (at) {
            ext2_put(em->mnt, at);
        }
        at = n;
        while (!node_settled(n)) {
            wq_wait_event_nointr(&em->node_wq, node_settled, n);
        }
        if (n->state != N_LIVE) {
            continue;
        }
        rc = slot_read(em, READ_QUIET, n->ino, was, em->inode_size);
        if (rc == 0) {
            k_memcpy(now, was, em->inode_size);
            inode_encode(em, n, now);
            if (inode_field_changed(was, now, em->inode_size) ||
                ext2_attrs_inside(em, n, was) != n->attrs_inside) {
                klog(KLOG_WARN, "ext2", "remount: inode %d: in use and changed on the disk",
                     (int)n->ino);
                rc = -EUCLEAN;
            }
        }
    }
    if (at) {
        ext2_put(em->mnt, at);
    }
    return rc;
}

/** The store of `n` found a field changed in memory without the mark: log it,
 * report it, and fence the node (`n->fenced`). The caller holds no buffer.
 * -EIO. */
static int inode_unmarked(struct ext2_mount *em, struct ext2_node *n)
{
    klog(KLOG_CRIT, "ext2", "inode %d: changed but not marked", (int)n->ino);
    n->fenced = 1;
    ext2_mark_error(em);
    return -EIO;
}

/** Whether what `fdatasync` keeps of an inode differs between the slots `was`
 * and `now`: its size, its flags, its blocks and their map. */
static int inode_data_changed(const uint8_t *was, const uint8_t *now)
{
    uint32_t i;

    for (i = 0; i < EXT2_GOOD_OLD; i++) {
        if (now[i] != was[i] &&
            ((i >= 4 && i < 8) || (i >= 28 && i < 100) || (i >= 108 && i < 112))) {
            return 1;
        }
    }
    return 0;
}

/** Whether any of the `len` bytes of the slots `was` and `now` differ. */
static int inode_slot_changed(const uint8_t *was, const uint8_t *now, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len && now[i] == was[i]; i++) {
    }
    return i < len;
}

/**
 * The work of `ext2_inode_write` on a volume with a journal, in the caller's
 * handle, whose room has the table block and the superblock's
 * (EXT2_STORE_ROOM). The slot is encoded, the whole of it, in the hold of its
 * block that the change is made under, since the removal of a neighbour from
 * the orphan list changes the deletion time of this inode in such a hold
 * (`ext2_orphan_next`). A slot that comes out as it was joins no transaction.
 * What an `fsync` and an `fdatasync` wait for is noted here (`ext2_tx_note`).
 * 0, or -errno.
 */
static int inode_change(struct ext2_mount *em, struct ext2_node *n, uint64_t at, int fresh,
                        int marked)
{
    uint8_t was[EXT2_SLOT], *raw;
    struct ext2_meta m;
    int rc = ext2_large_ready(em, n, n->size), changed, unmarked;

    if (rc == 0) {
        rc = ext2_meta_get(em, META_INODE, n->ino, at >> em->block_shift, META_CHANGE, &m);
    }
    if (rc != 0) {
        return rc;
    }
    raw = m.data + ((uint32_t)at & (em->block_size - 1));
    k_memcpy(was, raw, em->inode_size);
    if (fresh) {
        k_memset(raw, 0, em->inode_size);
    }
    inode_encode(em, n, raw);
    unmarked = !fresh && !marked && inode_field_changed(was, raw, em->inode_size);
    if (unmarked) {
        k_memcpy(raw, was, em->inode_size);
    }
    changed = inode_slot_changed(was, raw, em->inode_size);
    if (changed) {
        ext2_tx_note(em, n, fresh || inode_data_changed(was, raw));
    }
    rc = ext2_meta_put(&m, changed);
    n->growth_block = 0;
    return unmarked ? inode_unmarked(em, n) : rc;
}

static int inode_write(struct ext2_mount *em, struct ext2_node *n, int fresh, int how, int marked);

/**
 * Write inode `n` in the way `how` says, over the bytes its slot has, or over
 * zeros when `fresh`, for an inode just allocated: a freed inode's slot keeps
 * what it had, and the encoder writes only the fields this driver keeps. A
 * fresh inode is written over its whole slot, so that a large slot loses the
 * attributes a freed inode kept in it; any other store writes the part of the
 * slot the encoder covers. A regular file of 2 GiB or more sets `large_file`
 * first.
 *
 * An inode the file-write batch holds stays in the node on a mount that writes
 * back (`ext2_writeback_keeps`): its pointers may name blocks the batch has not
 * put in the cache yet, and the table block in the cache goes to the device
 * with any neighbour's sync. The drain encodes the node. A strict mount drains
 * the batch before any store but the batch's own (`ext2_assert_writable`). A
 * table block that cannot be read is reported to the mount's policy, as for a
 * load (READ_SLOT), whether the read or the write meets it
 * (`ext2_write_owned`). A change of a field but the times sets `n->dirty_meta`
 * after the store, even on error so a retry covers any dirty buffer left by the
 * failed write. The superblock is listed among `n`'s shared blocks when
 * `large_file` is set for it. The caller holds `n`'s lock, or has `n` alone, a
 * new inode or one freed at its last put; that keeps the slot's bytes and the
 * batch's hold on `n` from changing under the read, the batch test and the
 * write. 0, or -errno.
 *
 * The node's mark (EXT2_MARKED of `n->unstored`) is copied and traded for
 * EXT2_STORING before the encode, as Linux clears an inode's dirty bits
 * before `write_inode` (fs/fs-writeback.c:1767-1768 and 1796-1798) and holds
 * I_SYNC across it (1850 and 1884): a sync that reads the word without the
 * lock finds it nonzero throughout the store's sleeps and waits for the
 * store on the lock (`ext2_node_write_marked`), as `writeback_single_inode`
 * waits for I_SYNC (1827-1836). At the end one assignment leaves the mark of
 * a change made meanwhile and, on every failure, the mark taken, so that
 * only a store that succeeds, or one left to a drain still to come, which
 * owes it, clears the word, and the next settle stores the node again after
 * a failed one. A slot whose fields but the times and the
 * deletion time would change on a node that had no mark, and that the batch
 * does not hold, is a change made without `ext2_node_dirty`: it is logged as
 * `ext2: inode N: changed but not marked`, reported to the mount's policy
 * (`ext2_mark_error`) and -EIO before anything is written, and the node is
 * fenced (`n->fenced`): every later store of it is -EIO, a write to it is
 * refused, and it counts as one that failed for a sync, the valid bit and a
 * remount's check, until its last put drops it. The mark is not set again, so
 * that no retry writes what memory holds. A fenced node is -EIO at once.
 *
 * On a volume with a journal the store is one of the caller's handle, whatever
 * `how` says (`inode_change`).
 */
int ext2_inode_write(struct ext2_mount *em, struct ext2_node *n, int fresh, int how)
{
    int marked = n->unstored & EXT2_MARKED;
    int rc;

    n->unstored = EXT2_STORING;
    rc = inode_write(em, n, fresh, how, marked);
    n->unstored = (n->unstored & EXT2_MARKED) | (rc != 0 ? marked : 0);
    return rc;
}

/** The work of `ext2_inode_write`, for a node whose mark was `marked` before
 * the call cleared it. 0, or -errno. */
static int inode_write(struct ext2_mount *em, struct ext2_node *n, int fresh, int how, int marked)
{
    uint8_t raw[EXT2_SLOT], was[EXT2_LARGE];
    uint64_t at;
    uint32_t len = em->inode_size > EXT2_GOOD_OLD ? EXT2_LARGE : EXT2_GOOD_OLD;
    int rc, changed = fresh;

    if (n->fenced) {
        return -EIO;
    }
    rc = ext2_slot_at(em, READ_SLOT, n->ino, &at);
    if (rc != 0) {
        return rc;
    }
    if (em->journal) {
        return inode_change(em, n, at, fresh, marked);
    }
    if (fresh) {
        len = em->inode_size;
        k_memset(raw, 0, len);
        inode_encode(em, n, raw);
    } else {
        rc = ext2_read_bytes(em, READ_SLOT, n->ino, at, raw, len);
        if (rc != 0) {
            return rc;
        }
        k_memcpy(was, raw, len);
        changed = ext2_inode_encode(em, n, raw, len);
        if (changed && !marked && !ext2_writeback_holds(em, n) &&
            inode_field_changed(was, raw, len)) {
            return inode_unmarked(em, n);
        }
    }
    if (large_file_new(em, n, n->size)) {
        ext2_node_share(em, n, 0);
        rc = large_file_flag(em);
        if (rc != 0) {
            return rc;
        }
    }
    if (!fresh && ext2_writeback_keeps(em, n)) {
        return 0;
    }
    if (n->growth_block) {
        rc = growth_write(em, n->growth_block);
        if (rc != 0) {
            return rc;
        }
        n->growth_block = 0;
    }
    rc = ext2_write_bytes(em, at, raw, len, how | WRITE_KIND(READ_SLOT));
    if (changed) {
        ext2_node_meta_dirty(em, n);
    }
    return rc;
}

/** Write inode `n` as `ext2_inode_write` does with WRITE_THROUGH: the fields
 * this driver keeps, over the bytes the slot has, so that what it does not keep
 * stays as it was. */
int ext2_inode_store(struct ext2_mount *em, struct ext2_node *n)
{
    return ext2_inode_write(em, n, 0, WRITE_THROUGH);
}

/**
 * Write a directory's times into the cache, for the next sync to put on
 * the disk: after an entry is added or removed only the times are left,
 * and a crash that loses them loses nothing else, since every inode of
 * the block goes out whole with each write through of it. 0, or -errno.
 */
int ext2_inode_times_later(struct ext2_mount *em, struct ext2_node *d)
{
    return ext2_inode_write(em, d, 0, 0);
}

/** Bring byte offset `at` of the volume's block into the cache with no lock
 * held, for a caller that reads it under a group's lock; a failure is left to
 * that read. */
void ext2_block_fetch(struct ext2_mount *em, uint64_t at)
{
    ext2_volume_fetch(em, at >> em->cache_shift);
}

/** Fetch what freeing the inode of `n` reads under its groups' locks: its inode
 * bitmap and its group's descriptor, and its attribute block with that
 * block's bitmap. */
static void inode_blocks_fetch(struct ext2_mount *em, const struct ext2_node *n)
{
    uint32_t g = (n->ino - 1) / em->ipg, bit;

    ext2_block_fetch(em, ext2_gd_place(em, g, EXT2_INODE_BITMAP) * em->block_size);
    ext2_gd_fetch(em, g);
    if (n->file_acl != 0 && ext2_data_block_ok(em, n->file_acl)) {
        g = ext2_group_of(em, n->file_acl, &bit);
        ext2_block_fetch(em, n->file_acl * em->block_size);
        ext2_block_fetch(em, ext2_gd_place(em, g, EXT2_BLOCK_BITMAP) * em->block_size);
    }
}

/**
 * Write the whole slot of inode `ino`, which holds nothing any more or nothing
 * yet, zeroed with the deletion time `dtime`: on a volume with a journal in the
 * caller's handle, with the slot's checksum, and else in the way `how` says. 0,
 * or -errno.
 */
int ext2_slot_clear(struct ext2_mount *em, uint32_t ino, uint32_t dtime, int how)
{
    uint8_t raw[EXT2_SLOT];
    uint64_t at = ext2_inode_offset(em, ino);
    struct ext2_meta m;
    int rc;

    k_memset(raw, 0, sizeof(raw));
    LE32_PUT(raw + 20, dtime); /* i_dtime */
    if (!em->journal) {
        return ext2_write_bytes(em, at, raw, em->inode_size, how | WRITE_KIND(READ_SLOT));
    }
    rc = ext2_meta_get(em, META_INODE, ino, at >> em->block_shift, META_CHANGE, &m);
    if (rc == 0) {
        k_memcpy(m.data + ((uint32_t)at & (em->block_size - 1)), raw, em->inode_size);
        rc = ext2_meta_put(&m, 1);
    }
    return rc;
}

/* The room of the handle that gives an inode back: its table block, the
 * superblock, the bitmap and the descriptor of its group, the same two of its
 * attribute block's group, or that block alone, and what its note takes. */
#define RELEASE_ROOM (6 + EXT2_ORPHAN_ROOM)

/**
 * Give back inode `n`, whose blocks are freed, for `ext2_release_inode`, in the
 * caller's handle: its note as an orphan (`ext2_orphan_del`), its slot, the
 * whole of it, attributes behind its fields among them, written zeroed with its
 * deletion time, its attribute block and its bit. A stop leaves
 * all of them or none, so that no orphan is an inode already free, and no inode
 * is taken that nothing names. 0, or -errno.
 */
static int inode_give(struct ext2_mount *em, struct ext2_node *n, int was_dir)
{
    int rc = ext2_orphan_del(em, n);

    if (rc == 0) {
        rc = ext2_slot_clear(em, n->ino, ext2_now_seconds(),
                             ext2_em_strict(em) ? WRITE_THROUGH : WRITE_FIRST);
    }
    if (rc != 0) {
        return rc;
    }
    n->unstored = 0;
    inode_blocks_fetch(em, n);
    if (n->file_acl != 0) {
        rc = ext2_attr_release(em, n->ino, n->file_acl);
    }
    if (rc == 0) {
        ext2_node_unlinked_set(n, 0);
        rc = ext2_inode_bit_free(em, n->ino, was_dir);
    }
    return rc;
}

/**
 * Free inode `n`, which has no name and no holder: its write-back error
 * sequence and the watches left on it first (`vfs_ino_forget`), since nothing
 * can open the file again and the number its freed bit gives up may name the
 * next file made, whose sequence starts empty, as Linux's new inode's does
 * (fs/inode.c:209), and which nobody watches;
 * then the blocks of a regular file, a directory or a long symbolic link
 * from the end (`ext2_punch`), then its note as an orphan taken back
 * (`ext2_orphan_del`), then the inode written zeroed with its
 * deletion time, through on a strict mount and `first` on one that writes
 * back, so that it reaches the device before its cleared bit, which goes
 * `after` it (`ext2_inode_bit_free`), then its reference to its
 * extended-attribute block (`ext2_attr_release`), then its bit and counts,
 * these two under their groups' locks with the blocks they read fetched
 * first, so that a lock waits on the disk only for a block evicted again.
 * Once the slot is written zeroed the node's `unstored` mark is cleared,
 * since nothing of it is left to store, and the `unlinked` mark before the
 * bit is freed. Each step reads through the reclaim reader
 * (`ext2_read_reclaim`), which reports a damaged or unread block and leaves
 * what it holds taken, so a step returns only a failed write, after which
 * nothing further would land.
 * A fenced node (`n->fenced`) is -EIO before any step on the disk, since its
 * pointers and its attribute block may name another file's blocks.
 *
 * With a journal the blocks go in handles of their own (`ext2_punch`) and the
 * rest in the last one (`inode_give`). So the caller has none open, and the
 * handle that took the last name, or that made an inode which got none, has
 * noted it as an orphan. In a handle of the caller's either part is done only
 * when that has the room. 0, or -errno.
 */
int ext2_release_inode(struct ext2_mount *em, struct ext2_node *n)
{
    int was_dir = (n->mode & S_IFMT_) == S_IFDIR_;
    struct ext2_tx tx;
    int rc;

    vfs_ino_forget(em->mnt, n->ino);
    if (n->fenced) {
        return -EIO;
    }
    if (was_dir) {
        ext2_newdir_drop(em, n->ino);
    }
    if ((n->mode & S_IFMT_) == S_IFREG_) {
        ext2_tx_data_drop(em, n);
    }
    if ((n->mode & S_IFMT_) == S_IFREG_ || was_dir ||
        ((n->mode & S_IFMT_) == S_IFLNK_ && !ext2_fast_link(em, n))) {
        rc = ext2_punch(em, n, 0);
        if (rc != 0) {
            return rc;
        }
    }
    rc = ext2_tx_begin(em, &tx, RELEASE_ROOM, 1);
    if (rc == 0) {
        rc = ext2_tx_room(em, RELEASE_ROOM, 1);
        if (rc >= 0) {
            rc = inode_give(em, n, was_dir);
        }
        ext2_tx_end(&tx);
    }
    return rc;
}
