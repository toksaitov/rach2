/* The journal of a mounted ext2 volume for a host test that has a model of one:
 * the test clears the volume's `has_journal`, mounts it, and gives the mount
 * the model. */
#ifndef _EXT2_JOURNAL_MODEL_H_
#define _EXT2_JOURNAL_MODEL_H_

#include "../../../rach2/sys/fs/ext2_internal.h"

/**
 * Give the mount `em` the model `j` as its open journal, or take it away with
 * 0, for a row on a volume without one or before the unmount: `em->journal`,
 * and the mark `em->log.used`. The cache keeps the volume in the blocks that a
 * mount in that state has (`cache_fit`), once what it holds is written; where
 * that cannot be, as after a failed write, they stay as they are. A store of
 * the superblock that waits for its thread is called off with the model, as at
 * a journal's end, and left to the unmount's.
 */
static inline void ext2_journal_model(struct ext2_mount *em, struct jbd2 *j)
{
    uint32_t want = j ? BCACHE_BLOCK_BYTES : em->block_size;

    if (!j) {
        (void)work_cancel_wait(&em->log.error_work);
    }
    em->journal = j;
    em->log.used = j != 0;
    if (em->cache_bytes != want && bcache_sync(em->dev) == 0 &&
        bcache_set_block(em->dev, want) == 0) {
        em->cache_bytes = want;
        em->cache_shift = j ? 9 + BCACHE_BLOCK_PLACES : em->block_shift;
    }
}

#endif
