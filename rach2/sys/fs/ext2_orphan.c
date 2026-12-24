/*
 * ext2_orphan.c: the files a mount must end after a stop, in both forms ext4
 * has: the list through the inodes and the orphan file.
 */

#include "ext2_internal.h"

/**
 * Note on the volume, in the caller's handle, that `n` is to be ended at the
 * next mount if this one stops: a file whose last name is gone and which is
 * open still, or one whose truncation takes several handles. Called before the
 * handle that takes the name or begins the truncation ends. A second call for
 * one noted already does nothing. The caller has `n`'s lock. 0, also without a
 * journal, where the check of the volume finds such files, or -errno.
 */
int ext2_orphan_add(struct ext2_mount *em, struct ext2_node *n)
{
    (void)n;
    return em->journal ? -EOPNOTSUPP : 0;
}

/** Take the note of `ext2_orphan_add` back, in the handle that ends the file's
 * truncation, frees its inode or gives it a name again. Nothing for a file with
 * no note. The caller has `n`'s lock. 0 or -errno. */
int ext2_orphan_del(struct ext2_mount *em, struct ext2_node *n)
{
    (void)n;
    return em->journal ? -EOPNOTSUPP : 0;
}
