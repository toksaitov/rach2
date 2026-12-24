/* ext2_orphan.h: the orphans' part of a mount, which ext2_internal.h takes
 * in. */
#ifndef _EXT2_ORPHAN_H_
#define _EXT2_ORPHAN_H_

#include "../lib/kint.h"

/* What a mount knows of its orphans, the inodes no name leads to whose blocks
 * the next mount frees after a stop (ext2_orphan.c). */
struct ext2_orphans {
    uint32_t file_ino; /* the inode of the orphan file, or 0: they are a list */
};

#endif
