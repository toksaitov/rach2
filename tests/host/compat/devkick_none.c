/* The word that a device table changed (fs/sysfs_dev.h) for a host test, which
 * has no kueventd to look at the tables. */
#include "../../../rach2/sys/fs/sysfs_dev.h"

/** Nothing: no thread waits for it. */
void sysfs_dev_kick(void)
{}
