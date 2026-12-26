/*
 * vfs_seek.c: where a file has its data and its holes, for lseek(2) with
 * SEEK_DATA and SEEK_HOLE.
 */

#include "vfs.h"
#include "../lib/kerrno.h"
#include "../mm/filemap.h"
#include "fd.h"

/* A store through a shared mapping marks its page and leaves the file as it is
 * until a write-back (filemap.c), where Linux gives the page its block at the
 * fault (`ext4_page_mkwrite`). A type's map would show a hole under such a page
 * and a copy would lose the bytes, so the pages are written to the file first,
 * as fallocate(2) writes them before it punches a hole. */
int vfs_seek_extent(const struct open_file *ofd, int hole, uint64_t from, uint64_t *at)
{
    struct vfs_mount *mnt = ofd->vmnt, *base = mnt->bind_of ? mnt->bind_of : mnt;
    struct vfs_stat st;
    int rc = vfs_getattr(mnt, ofd->vnode, &st);

    if (rc != 0) {
        return rc;
    }
    if (from >= st.size) {
        return -ENXIO;
    }
    *at = hole ? st.size : from;
    if (!mnt->type->ops->seek_extent || vfs_mount_gone(mnt) ||
        (filemap_disk_stores(mnt, ofd->ino) && filemap_write_file(mnt, ofd->ino) != 0)) {
        return 0;
    }
    return mnt->type->ops->seek_extent(base, ofd->fhandle, hole, from, at);
}
