/* A file-system model without the VFS name cache. */
#include "fs/dcache.h"
#include "lib/kerrno.h"

/** The model has no cached name for any node, so return -ENOENT. */
int dcache_name_of(const struct vfs_mount *mnt, const void *dir, const void *node, char *name,
                   uint32_t cap)
{
    (void)mnt;
    (void)dir;
    (void)node;
    (void)name;
    (void)cap;
    return -ENOENT;
}

/** The model has no names to forget on `mnt`. */
void dcache_forget_mount(struct vfs_mount *mnt)
{
    (void)mnt;
}
