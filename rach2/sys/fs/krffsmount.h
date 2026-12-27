#ifndef _KRFFSMOUNT_H_
#define _KRFFSMOUNT_H_

/*
 * KRFFS as mounted file systems: the type `mount(2)` places over a block
 * device, through the buffer cache, and that of the boot root, whose image is
 * in memory or behind the page cache (krffs.c).
 */

#include "../lib/kint.h"

struct vfs_type;

/* The type `krffs` of a volume. */
extern const struct vfs_type vfs_krffs_volume_type;

/* The boot root's, whose mount is -ENOENT before `init_krffs` or
 * `init_krffs_disk_root` brought its image up. */
extern const struct vfs_type vfs_krffs_type;

/** Take the namespace lock of the boot root for good, for the shutdown, waiting
 * until the tick `until` for the change or the unmount under way: whether it
 * is had, after which nobody changes the root (`vfs_ns_keep_until`). A root
 * mounted no more has nobody to change it, and the answer is 1. */
int krffs_root_keep(uint64_t until);

#endif /* _KRFFSMOUNT_H_ */
