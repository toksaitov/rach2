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

/* The run of a regular file found last in its extent tree, which answers the
 * next look inside it without the tree (ext4_extents.c). `count` 0 is none.
 * Under the node lock, which a look at a regular file holds alone. */
struct ext4_extent_cache {
    uint64_t phys;  /* its first block on the volume, or 0 for a hole */
    uint32_t index; /* its first block in the file */
    uint32_t count;
    int state; /* EXT2_RUN_HOLE, EXT2_RUN_UNWRITTEN or 0 */
};

/** Whether the blocks of `n` are mapped by an extent tree. The flag alone does
 * not say so on a volume without the feature, whose files have pointers. */
int ext4_has_tree(const struct ext2_mount *em, const struct ext2_node *n);

/** Give the new inode `n`, which has no block, an empty tree and the flag that
 * says so, before its first store: a regular file, a directory or a symbolic
 * link too long for the inode, on a volume with the feature `extent`. */
void ext4_extent_init(struct ext2_node *n);

/** `ext2_map_find` of a file with a tree. */
int ext4_extent_find(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                     uint32_t most, struct ext2_run *run);

/** `ext2_map` of a file with a tree. What it takes begins, where that is free,
 * beside the blocks before it. An error leaves the tree as it was, unless it
 * fenced the node and aborted the journal. */
int ext4_extent_map(struct ext2_mount *em, struct ext2_node *n, uint32_t index, uint32_t most,
                    int how, struct ext2_run *run);

/** `ext2_unmap` of a file with a tree, for any range. */
int ext4_extent_unmap(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t to);

/** The check and the checksum of a tree's block, for the row META_EXTENT of
 * `meta_rules`. The check gives -EUCLEAN for damage, which it logs; whoever
 * loads the block reports it, once it holds no buffer. */
int ext4_extent_check(const struct ext2_meta *m);
void ext4_extent_seal(struct ext2_meta *m);

#endif
