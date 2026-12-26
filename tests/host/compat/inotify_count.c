/* What a file system tells inotify (io/inotify.h), counted for a host test that
 * has no watch: `host_watched` says whether its mount has one, and
 * `host_watch_ends` and `host_watch_ended` have the count of `inotify_gone`
 * and the number it was called with last. */
#include "io/inotify.h"

int host_watched;
unsigned int host_watch_ends;
uint64_t host_watch_ended;

/** Whether the mount has a watch: what the row says. */
int inotify_mount_watched(const struct vfs_mount *mnt)
{
    (void)mnt;
    return host_watched;
}

/** Count an end of the watches of the file `ino`. */
void inotify_gone(struct vfs_mount *mnt, uint64_t ino)
{
    (void)mnt;
    host_watch_ends++;
    host_watch_ended = ino;
}

/** Nobody hears of the event. */
void inotify_file(struct vfs_mount *mnt, uint64_t ino, uint32_t mask)
{
    (void)mnt;
    (void)ino;
    (void)mask;
}
