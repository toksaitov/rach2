/* ext4_htree.h: the indexed directories' part of a mount, which ext2_internal.h
 * takes in. */
#ifndef _EXT4_HTREE_H_
#define _EXT4_HTREE_H_

#include "../lib/kint.h"

/* What a mount's indexed directories hash their names by (ext4_hash.c). */
struct ext4_hash_seed {
    uint32_t word[4]; /* the superblock's `s_hash_seed` */
};

#endif
