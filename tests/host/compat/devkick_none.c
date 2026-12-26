/* The words that a device table or a value of /sys changed (fs/sysfs_dev.h) for
 * a host test, which has no kueventd to look at the tables and no watches. */
#include "../../../rach2/sys/fs/sysfs_dev.h"

/** Nothing: no thread waits for it. */
void sysfs_dev_kick(void)
{}

/** Nothing: no watch waits for it. */
void sysfs_notify(int node, int key, int attr)
{
    (void)node;
    (void)key;
    (void)attr;
}
