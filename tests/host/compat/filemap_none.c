/* The calls a file system makes for a file's mapped pages (mm/filemap.h), for a
 * host test in which no program maps a file. */
#include "mm/filemap.h"

/** No page has a store the file lacks: 0. */
int filemap_disk_stores(const struct vfs_mount *mnt, uint64_t ino)
{
    (void)mnt;
    (void)ino;
    return 0;
}

/** No page to write: 0. */
int filemap_write_file(const struct vfs_mount *mnt, uint64_t ino)
{
    (void)mnt;
    (void)ino;
    return 0;
}
