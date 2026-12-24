/* The table of the disks (block/disk.h) for a host test of a file system: every
 * device is on one disk, which stays in the machine unless the test says
 * otherwise through `disks_one`. */
#include "../../../rach2/sys/block/disk.h"

struct disk disks_one;

/** Nothing: one thread looks at the table. */
uint32_t disks_lock(void)
{
    return 0;
}

/** Nothing, as `disks_lock`. */
void disks_unlock(uint32_t flags)
{
    (void)flags;
}

/** The one disk. */
struct disk *disk_of(block_device_t *dev)
{
    (void)dev;
    return &disks_one;
}
