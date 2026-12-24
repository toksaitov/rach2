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

/** Keep every change off the boot root from now on, for the shutdown, by its
 * namespace lock, tried once, since scheduling is off, and never given back: 1,
 * or 0 when another process is inside a change. */
int krffs_root_keep(void);

#endif /* _KRFFSMOUNT_H_ */
