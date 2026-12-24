/* ext4_csum.h: the checksums' part of a mount, which ext2_internal.h takes
 * in. */
#ifndef _EXT4_CSUM_H_
#define _EXT4_CSUM_H_

#include "../lib/kint.h"

/* What the checksums of a mount's metadata begin with (ext4_csum.c). */
struct ext4_csum_seed {
    int on;        /* the volume has `metadata_csum` */
    uint32_t seed; /* the sum of its UUID, or the superblock's own seed */
};

#endif
