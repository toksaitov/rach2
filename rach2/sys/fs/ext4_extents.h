/* ext4_extents.h: the extent tree's part of a node, which ext2_internal.h takes
 * in. */
#ifndef _EXT4_EXTENTS_H_
#define _EXT4_EXTENTS_H_

#include "../lib/kint.h"

/* The run of a file's extent tree found last, which answers the next look
 * inside it without the tree (ext4_extents.c). `count` 0 is none. Under the
 * node lock. */
struct ext4_extent_cache {
    uint64_t phys;  /* its first block on the volume, or 0 for a hole */
    uint32_t index; /* its first block in the file */
    uint32_t count;
};

#endif
