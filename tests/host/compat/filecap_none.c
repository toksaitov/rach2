/* Files without capabilities, for a host test that links a kernel file whose
 * calls read, check or drop them (rach2/sys/proc/filecap.h). */

#include "proc/filecap.h"

/** No attribute is a file's capabilities. */
int filecap_named(const char *name)
{
    (void)name;
    return 0;
}

/** No attribute's value reaches the check. */
int filecap_check(const void *value, uint32_t size)
{
    (void)value;
    (void)size;
    return 0;
}

/** No file has any to drop. */
int filecap_kill(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    (void)node;
    return 0;
}
