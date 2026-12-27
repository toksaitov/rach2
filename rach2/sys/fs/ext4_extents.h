/*
 * ext4_extents.h: the extent tree's part of a node, which ext2_internal.h takes
 * in, and the calls of ext4_extents.c: the block map (ext2_map.c) has them for
 * a file with a tree, and the metadata's rules (ext2_meta.c) for its blocks.
 */
#ifndef _EXT4_EXTENTS_H_
#define _EXT4_EXTENTS_H_

#include "../lib/kint.h"

struct ext2_meta;
struct ext2_mount;
struct ext2_node;
struct ext2_run;

/* The bit of `i_flags` of a file whose `i_block` is the root of an extent tree,
 * and the volume's incompatible feature. */
#define EXT4_EXTENTS_FL       0x00080000u
#define EXT4_INCOMPAT_EXTENTS 0x0040u

/* One more of the ways that `ext4_extent_map` takes beside those of `ext2_map`:
 * EXT2_MAP_RESERVE, and written blocks become unwritten too. */
#define EXT4_MAP_ZERO 4

/* The run of a regular file found last in its extent tree, which answers the
 * next look inside it without the tree (ext4_extents.c). `count` 0 is none, and
 * so is a run found in another `epoch` than the mount's (`dir_check_epoch`),
 * since a remount has read the volume again meanwhile. A change of the file
 * sets it with the node lock held alone; those that share the lock read and set
 * it by `turns`, which is odd while one of them sets the rest. */
struct ext4_extent_cache {
    uint64_t phys;  /* its first block on the volume, or 0 for a hole */
    uint32_t index; /* its first block in the file */
    uint32_t count;
    int state; /* EXT2_RUN_HOLE, EXT2_RUN_UNWRITTEN or 0 */
    uint32_t epoch;
    volatile unsigned int turns;
};

/** Whether the blocks of `n` are mapped by an extent tree. The flag alone does
 * not say so on a volume without the feature, whose files have pointers. */
int ext4_has_tree(const struct ext2_mount *em, const struct ext2_node *n);

/** The largest size of a file with a tree: 2^32 - 1 blocks, and without the
 * feature `huge_file` as many as the 32 bits of `i_blocks` count, as Linux's
 * `ext4_max_size` has it. */
uint64_t ext4_extent_limit(const struct ext2_mount *em);

/** Give the new inode `n`, which has no block, an empty tree and the flag that
 * says so, before its first store: a regular file, a directory or a symbolic
 * link too long for the inode, on a volume with the feature `extent`. */
void ext4_extent_init(struct ext2_node *n);

/** `ext2_map_find` of a file with a tree. */
int ext4_extent_find(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                     uint32_t most, struct ext2_run *run);

/** Whether the leaf for block `index` of `n`, a file with a tree, has no room
 * for `more` entries, so that they could need another node: 1, 0 or -errno. 0
 * for a tree whose root is its leaf, which has no other to begin behind. The
 * caller holds `n`'s lock. */
int ext4_extent_full(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                     uint32_t more);

/** `ext2_map` of a file with a tree. What it takes begins, where that is free,
 * beside the blocks before it. An error leaves the tree as it was, unless it
 * fenced the node and aborted the journal. */
int ext4_extent_map(struct ext2_mount *em, struct ext2_node *n, uint32_t index, uint32_t most,
                    int how, struct ext2_run *run);

/** Make the whole unwritten extent of `n` that has block `index` a written one
 * with zeros in it, which takes no block for the tree: for a write into it that
 * finds none for the pieces it would make of it, as Linux's ext4 zeroes such an
 * extent. The caller holds `n`'s lock and no handle. 1; 0 with nothing changed
 * when the block is in no such extent, or in one that reaches past the end of
 * the file, behind which no block is written; or -errno. */
int ext4_extent_fill(struct ext2_mount *em, struct ext2_node *n, uint32_t index);

/** `ext2_unmap` of a file with a tree, for any range. */
int ext4_extent_unmap(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t to);

/** The same for the blocks [`from`, `*to`) of a regular file that are unwritten
 * and that nothing was put into, which others may have at once
 * (EXT2_FREE_UNUSED). They go from the last one back, and after an error `*to`
 * is the end of those that `n` still has. The caller holds `n`'s lock, or the
 * mount's gate. */
int ext4_extent_trim(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t *to);

/** Move all that `n` has from its block `from` on by `by` blocks, and the
 * file's size with it: `down`, over a range before `from` that the caller has
 * released, or up, which leaves a hole. In one handle, unless the file has more
 * nodes than a transaction holds (ext4_extents.c). The caller holds `n`'s lock
 * and no handle. 0; -EINVAL for a block moved past the last a file may have; or
 * -errno, with the file as it was, unless it takes more than one handle. */
int ext4_extent_shift(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t by,
                      int down);

/** Release the blocks [`from`, `to`) of `n`, not none, and move all that it has
 * behind them down to their place, and the file's size with it: both in one
 * handle, unless a transaction does not hold so many nodes. The caller holds
 * `n`'s lock and no handle. 0; -ENOSPC when a cut inside an extent finds no
 * block for the tree, with nothing moved; or -errno. */
int ext4_extent_collapse(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t to);

/** Make unwritten, in the node `p` that is on its way into the log, the blocks
 * whose data is missing (`ext2_refused_missing`), with the checksum of a block
 * made anew. `root` says that `p` is the root in an inode, whose sum is the
 * caller's; any other bytes than those of a sound leaf stay. A leaf with room
 * for one piece more has the rest of the extent unwritten too. One with none
 * ends the extent before those blocks, which are then marked in the bitmap and
 * in no tree, or has all of it unwritten when it begins with them. 1 when that
 * changed the node, or 0. */
int ext4_extent_hide(const struct ext2_mount *em, uint8_t *p, int root);

/** The check and the checksum of a tree's block, for the row META_EXTENT of
 * `meta_rules`. The check gives -EUCLEAN for damage, which it logs; whoever
 * loads the block reports it, once it holds no buffer. */
int ext4_extent_check(const struct ext2_meta *m);
void ext4_extent_seal(struct ext2_meta *m);

#endif
