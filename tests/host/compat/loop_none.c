/* No file in a standalone file-system fixture is attached to a loop device. */
#include "../../../rach2/sys/block/loop.h"

/** Report that the fixture's node has no loop attachment. */
int loop_backs(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    (void)node;
    return 0;
}
