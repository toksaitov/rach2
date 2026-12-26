/*
 * ext2_seek.c: where a file on ext2, ext3 or ext4 has its data and its holes.
 */

#include "ext2_internal.h"

/**
 * The `seek_extent` of `vfs_ops`, by the map that reads go by
 * (`ext2_map_find`), so that a hole is what `ext2_read` gives zeros for without
 * a block: one with no block, one that `fallocate` left unwritten, as Linux's
 * `iomap_seek_data_iter` passes over an unwritten one with no page in memory,
 * and what lies past the largest size a file may have (`ext2_size_limit`). A
 * fresh block, whose data may still be in the cache, is data. The node's lock
 * is held from the first look to the last, as Linux holds the inode's
 * (`ext4_llseek`), so that a write falls before the answer or after it. 0,
 * -ENXIO, -EIO for a fenced node, or the errors of `ext2_map`.
 */
int ext2_seek_extent(struct vfs_mount *mnt, void *handle, int hole, uint64_t from, uint64_t *at)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = ((struct ext2_handle *)handle)->node;
    uint64_t end, pos = from;
    uint32_t steps = 0;
    int rc, found = 0;

    ext2_em_enter_node(em, n);
    end = ext2_size_limit(em, n);
    end = n->size < end ? n->size : end;
    rc = n->fenced ? -EIO : from >= n->size ? -ENXIO : 0;
    while (rc == 0 && !found && pos < end) {
        uint32_t index = (uint32_t)(pos >> em->block_shift);
        uint64_t left = ((end - 1u) >> em->block_shift) - index + 1u;
        struct ext2_run run;

        rc = ext2_map_find(em, n, index, left < 0xFFFFFFFFu ? (uint32_t)left : 0xFFFFFFFFu, &run);
        if (rc == 0) {
            found = ((run.state & (EXT2_RUN_HOLE | EXT2_RUN_UNWRITTEN)) != 0) == (hole != 0);
        }
        if (rc == 0 && !found) {
            pos = ((uint64_t)index + run.count) << em->block_shift;
        }
        if (++steps % EXT2_SERVICE_BLOCKS == 0) {
            sched_service_point();
        }
    }
    ext2_em_finish_node(em, n);
    if (rc == 0 && !found) {
        rc = hole ? 0 : -ENXIO;
        pos = from > end ? from : end; /* the hole that the end is */
    }
    if (rc == 0) {
        *at = pos;
    }
    return rc;
}
