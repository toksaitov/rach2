/* The call a file system makes to have the pages of its files forgotten
 * (mm/filecache.h), for a host test whose files have no pages in memory. */
#include "mm/filecache.h"

/** No page to forget. */
void filecache_forget_mount(const struct vfs_mount *mnt)
{
    (void)mnt;
}
