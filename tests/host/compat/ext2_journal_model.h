/* The journal of a mounted ext2 volume for a host test that has a model of one:
 * the test clears the volume's `has_journal`, mounts it, and gives the mount
 * the model. */
#ifndef _EXT2_JOURNAL_MODEL_H_
#define _EXT2_JOURNAL_MODEL_H_

#include "../../../rach2/sys/fs/ext2_internal.h"

/**
 * Give the mount `em` the model `j` as its open journal, or take it away with
 * 0, for a row on a volume without one or before the unmount: `em->journal`,
 * and the mark `em->log.used`, without which blocks of 1 KiB are written
 * through (`ext2_em_strict`). A store of the superblock that waits for its
 * thread is called off with the model, as at a journal's end, and left to the
 * unmount's.
 */
static inline void ext2_journal_model(struct ext2_mount *em, struct jbd2 *j)
{
    if (!j) {
        (void)work_cancel_wait(&em->log.error_work);
    }
    em->journal = j;
    em->log.used = j != 0;
}

#endif
