/*
 * ext2.c: the locks of a mount of ext2 and the numbers of its records, which
 * the driver's other files share; the contract is in ext2.h and ext2.Readme.md.
 */

#include "ext2_internal.h"

/* The kinds of a mount's locks, as `sleep_lock_records` lists them. */
static struct sleep_lock_record batch_record = SLEEP_LOCK_RECORD("ext2 batch");
static struct sleep_lock_record group_record = SLEEP_LOCK_RECORD("ext2 group");
static struct sleep_lock_record super_record = SLEEP_LOCK_RECORD("ext2 super");

#ifdef RACH2_LOCKDEP
static struct lockdep_key batch_layer[BLOCK_MAX_DEPTH];

static struct lockdep_key group_layer[BLOCK_MAX_DEPTH];
static struct lockdep_key super_layer[BLOCK_MAX_DEPTH];

/**
 * Give the locks of a mounted ext2 volume the classes for its backing
 * depth. Loop I/O can take locks on the volume below while holding locks
 * on the volume above. Keep each layer's internal order in the graph,
 * and keep the edges between layers. The lock has not been published.
 */
void ext2_lock_layer(struct sleep_lock *lock, int depth, const struct lockdep_key *keys)
{
    if (depth > 0 && depth <= BLOCK_MAX_DEPTH) {
        lockdep_init_map(&lock->dep, lock->record->kind, &keys[depth - 1]);
    }
}
#endif

/* ---- little-endian fields ---- */

/** The little-endian 16-bit field at `p`. */
uint32_t ext2_le16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

/** The little-endian 32-bit field at `p`. */
uint32_t ext2_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/** The driver's record of mount `mnt`. */
struct ext2_mount *ext2_em_of(struct vfs_mount *mnt)
{
    return mnt->priv;
}

/* ---- the locks ---- */

/** Make the mount's locks free, its queue empty and admission open, before
 * anything else uses the record. */
void ext2_em_locks_init(struct ext2_mount *em)
{
    int i;

    sleep_lock_init(&em->batch, &batch_record, SLEEP_LOCK_FILE);
#ifdef RACH2_LOCKDEP
    ext2_lock_layer(&em->batch, em->lockdep_depth, batch_layer);
#endif
    for (i = 0; i < EXT2_GROUP_LOCKS; i++) {
        sleep_lock_init(&em->group_locks[i], &group_record, SLEEP_LOCK_FILE);
#ifdef RACH2_LOCKDEP
        ext2_lock_layer(&em->group_locks[i], em->lockdep_depth, group_layer);
#endif
    }
    sleep_lock_init(&em->super, &super_record, SLEEP_LOCK_FILE);
#ifdef RACH2_LOCKDEP
    ext2_lock_layer(&em->super, em->lockdep_depth, super_layer);
#endif
    ext2_orphans_init(em);
    ext2_log_init(em);
    ext2_refused_init(em);
    spin_lock_init(&em->count_lock, "ext2 counts");
    spin_lock_init(&em->held_lock, "ext2 held blocks");
    spin_lock_init(&em->fresh_lock, "ext2 fresh blocks");
    spin_lock_init(&em->admit_lock, "ext2 admission");
    spin_lock_init(&em->table_lock, "ext2 node table");
    spin_lock_init(&em->share_lock, "ext2 shared lists");
    spin_lock_init(&em->newdir_lock, "ext2 new names");
    em->newdir_sweep = EXT2_NEWDIR_SWEEP;
    wait_queue_init(&em->node_wq);
    em->reap = 0;
    em->reap_count = 0;
    em->writers = 0;
    em->closing = 0;
    em->holding = 0;
}

/** Whether the caller holds a node's lock or an allocator's, of any mount,
 * under which it may not free an inode or wait for one. */
int ext2_file_locks_held(void)
{
    return current_proc && current_proc->file_locks > 0;
}

/**
 * Take the lock of node `n`, which covers its attributes, its block map and
 * a directory's entries, sleeping while another process holds it; the
 * holder takes it again by depth. The caller holds `n`, and takes no node
 * lock after `em->batch` and none against the order in ext2.Readme.md.
 */
void ext2_node_lock(struct ext2_node *n)
{
    sleep_lock_take(&n->lock);
}

/** Give back one take of `n`'s lock, as `ext2_node_lock` took it. */
void ext2_node_unlock(struct ext2_node *n)
{
    sleep_lock_give(&n->lock);
}

/** Take the lock of node `n` together with any others that do
 * (`sleep_lock_share`): for a lookup and a listing of a directory, as Linux
 * takes its `i_rwsem`, and for a read of a file's blocks into frames
 * (`ext2_read_frames`), as Linux takes the mapping's `invalidate_lock`. The
 * caller changes nothing the lock covers but the summaries of a directory's
 * blocks (`dir_hint_fill`) and the run kept of a file (`ext4_extent_find`), and
 * takes the lock in no other way before `ext2_node_unlock_shared`; the holder
 * of the lock may call it too. */
void ext2_node_lock_shared(struct ext2_node *n)
{
    sleep_lock_share(&n->lock);
}

/** Give back one `ext2_node_lock_shared` of `n`. */
void ext2_node_unlock_shared(struct ext2_node *n)
{
    sleep_lock_unshare(&n->lock);
}

/** Panic unless the caller may change node `n`: it holds `n`'s lock. */
void ext2_assert_node_locked(const struct ext2_node *n)
{
    sleep_lock_assert(&n->lock, "ext2: a change of an inode outside its lock");
}

/**
 * Take `em->batch`, which covers the file-write batch: its images' bytes,
 * its stage, a piece's plan and commit and a drain. Sleeps while another
 * process holds it; the holder takes it again by depth. Taken after every
 * node lock the caller needs and before any group's lock or `em->super`,
 * and held across a disk wait only for one block evicted after its fetch,
 * or held by another's write PLAN_TRIES times over, for the blocks a piece
 * reads right after the drain it waited for (`ext2_writeback_fit`), or by a
 * strict mount for its ordered writes.
 */
void ext2_batch_lock(struct ext2_mount *em)
{
    sleep_lock_take(&em->batch);
}

/** `ext2_batch_lock` whose wait in the lock's line SIGKILL ends
 * (`sleep_lock_take_killable`): 0 with `em->batch` held, or -EINTR without
 * it. */
int ext2_batch_lock_killable(struct ext2_mount *em)
{
    return sleep_lock_take_killable(&em->batch);
}

/** Give back one take of `em->batch`, as `ext2_batch_lock` took it. */
void ext2_batch_unlock(struct ext2_mount *em)
{
    sleep_lock_give(&em->batch);
}

/** Panic unless the caller holds `em->batch`. */
void ext2_assert_batch_locked(struct ext2_mount *em)
{
    sleep_lock_assert(&em->batch, "ext2: a change of the batch outside em->batch");
}

/** The lock of group `g`, which it shares with the groups whose numbers have
 * the same low bits. */
static struct sleep_lock *group_lock_of(struct ext2_mount *em, uint32_t g)
{
    return &em->group_locks[g & (EXT2_GROUP_LOCKS - 1)];
}

/**
 * Take the lock of group `g`, which covers its block and inode bitmaps and
 * its descriptor in `em->gd`, sleeping while another process holds it; the
 * holder takes it again by depth, as a group that hashes to a lock it holds
 * does. A caller holds one group's lock at a time, but for a batch's plan,
 * which holds `em->batch` too and tells the checker the second and later
 * at subclasses (`writeback_reserve`). Taken after `em->batch` and before
 * `em->super`.
 */
void ext2_group_lock(struct ext2_mount *em, uint32_t g)
{
    sleep_lock_take(group_lock_of(em, g));
}

/** Give back one take of group `g`'s lock, as `ext2_group_lock` took it. */
void ext2_group_unlock(struct ext2_mount *em, uint32_t g)
{
    sleep_lock_give(group_lock_of(em, g));
}

/** Whether the caller holds group `g`'s lock. */
int ext2_group_held(struct ext2_mount *em, uint32_t g)
{
    return sleep_lock_held(group_lock_of(em, g));
}

/** Panic unless the caller holds group `g`'s lock. */
void ext2_assert_group_locked(struct ext2_mount *em, uint32_t g)
{
    sleep_lock_assert(group_lock_of(em, g), "ext2: a change of a group outside its lock");
}

/** Take `em->super`, which orders the writes of the superblock's counts,
 * state and features, as Linux's `s_lock` does; the last of the locks that
 * sleep. */
void ext2_super_lock(struct ext2_mount *em)
{
    sleep_lock_take(&em->super);
}

/** Give back one take of `em->super`. */
void ext2_super_unlock(struct ext2_mount *em)
{
    sleep_lock_give(&em->super);
}
