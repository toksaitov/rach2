/* The overlay's side of the VFS for host fixtures with no overlay mount. */

#include "fs/overlay/overlay.h"

/* No mount of a fixture is of this type. */
const struct vfs_type vfs_overlay_type = {"overlay",       0, 0, 0, 1, 0, 0, 0, 0, 0,
                                          VFS_DIRECT_NONE, 0, 0};

/** The model's file is in no overlay's upper layer. */
int overlay_upper(const struct vfs_mount *mnt, const void *handle)
{
    (void)mnt;
    (void)handle;
    return 0;
}

/** Nor in one on a disk. */
int overlay_map_upper(const struct vfs_mount *mnt, const void *handle)
{
    (void)mnt;
    (void)handle;
    return 0;
}

/** No file lies behind the model's. */
struct fd_entry *overlay_behind(const struct vfs_mount *mnt, void *handle)
{
    (void)mnt;
    (void)handle;
    return 0;
}

/** Nor behind a node of it. */
int overlay_shown(const struct vfs_mount *mnt, const void *node, struct vfs_ref *real)
{
    (void)mnt;
    (void)node;
    (void)real;
    return 0;
}

/** The name cache has no entry of an overlay. */
void overlay_name_held(void *node, int delta)
{
    (void)node;
    (void)delta;
}

/** The name cache has no node of an overlay to put. */
int overlay_put_writes_nothing(const void *node)
{
    (void)node;
    return 1;
}
