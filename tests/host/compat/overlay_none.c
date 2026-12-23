/* The overlay's side of the VFS for host fixtures with no overlay mount. */

#include "fs/overlay/overlay.h"

/* No mount of a fixture is of this type. */
const struct vfs_type vfs_overlay_type = {"overlay", 0, 0, 0, 1, 0, 0, 0, 0, 0, VFS_DIRECT_NONE, 0};

/** Report that the model's file is outside the overlay upper layer. */
int overlay_map_upper(const struct vfs_mount *mnt, const void *handle)
{
    (void)mnt;
    (void)handle;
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
