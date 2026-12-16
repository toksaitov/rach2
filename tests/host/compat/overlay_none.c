/* Overlay mapping stub for host fixtures with no overlay mount. */

#include "fs/overlay/overlay.h"

/** Report that the model's file is outside the overlay upper layer. */
int overlay_map_upper(const struct vfs_mount *mnt, const void *handle)
{
    (void)mnt;
    (void)handle;
    return 0;
}
