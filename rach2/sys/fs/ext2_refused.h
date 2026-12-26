/*
 * ext2_refused.h: a file's data that the disk refuses: its part of a mount,
 * which ext2_internal.h takes in, and the calls of ext2_refused.c.
 */
#ifndef _EXT2_REFUSED_H_
#define _EXT2_REFUSED_H_

#include "../proc/mutex.h"
#include "../proc/work.h"

struct ext2_mount;
struct ext2_node;
struct jbd2;

/* What a mount keeps for the data its disk refuses. */
struct ext2_refused {
    struct work work;     /* tells the files and gives the data up */
    struct mutex telling; /* held while a file is told, so that an fsync waits */
    int on;               /* the cache has the calls of this mount */
};

/** Make the part of the new record `em`. */
void ext2_refused_init(struct ext2_mount *em);

/** Have the loss of a file's data on the disk of the mounted `em` be that
 * file's alone (`bcache_refusals`), and end that. Without memory for it the
 * mount goes on, and any failed write stops it. The end waits for the work,
 * which may wait at the mount's gate. */
void ext2_refused_begin(struct ext2_mount *em);
void ext2_refused_end(struct ext2_mount *em);

/** Wait until the work does nothing more, once nothing is refused and nobody
 * writes. The caller has not closed the gate. */
void ext2_refused_rest(struct ext2_mount *em);

/** Give each file whose data was refused since the last call its error
 * (`vfs_ino_err_set`), after one that is being given: every fsync and syncfs
 * calls it after its writes, so that it reports what they met. The caller holds
 * no lock and no buffer. */
void ext2_refused_tell(struct ext2_mount *em);

/**
 * See to it that the volume of `em` names no new block without its data, and
 * then give up what was refused: each file told, the blocks made unwritten in a
 * file with a tree and taken out of any other, and that on the medium. By the
 * gate's owner with `owner` set, which takes no node's lock. The caller holds
 * no lock, no handle and no hold on the journal. 0, also on a mount that writes
 * no more; -ENOMEM or -ENOSPC, to be tried again; or another -errno, for the
 * caller to report.
 */
int ext2_refused_settle(struct ext2_mount *em, int owner);

/** The first stretch of blocks, among the `*count` of the volume from `*blk`
 * on, whose data is missing: the disk refused it and has other bytes there
 * (`bcache_missing`). Of file `ino` or of any for 0, and with `refused` only
 * what no write is to try again. 1 with the stretch in both, or 0. */
int ext2_refused_missing(const struct ext2_mount *em, uint32_t ino, int refused, uint64_t *blk,
                         uint32_t *count);

/** Whether the disk has refused data of inode `ino` that is not given up
 * yet. */
int ext2_refused_of(const struct ext2_mount *em, uint32_t ino);

/** Have the open journal `j` of `em` log again what its log has otherwise than
 * the cache (`jbd2_kept`), and wait for that, so that a commit before now
 * counts for data written since. The caller may hold a node's lock, and has no
 * handle. 0 or -errno. */
int ext2_refused_relog(struct ext2_mount *em, struct jbd2 *j);

/** The `image` of `jbd2_ops` for mount `arg`: a leaf of an extent tree, or a
 * block of an inode table with trees that are one node, has as unwritten what
 * lacks its data. The other names of a file's blocks, pointers, stay. */
int ext2_refused_image(void *arg, uint64_t blk, uint8_t *data);

#endif
