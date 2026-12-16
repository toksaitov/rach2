/* Connection records in the fusectl file system. */

#ifndef _FUSE_CONTROL_H_
#define _FUSE_CONTROL_H_

struct fuse_ctl;
struct fuse_fs;
struct vfs_mount;

/** Register fusectl and its place under /sys. */
int fuse_control_register(void);

/** Publish a connection for the mount until fuse_control_remove. */
int fuse_control_add(struct vfs_mount *mnt, struct fuse_fs *fs);

/** Withdraw a connection's directory. Held control files may outlive it. */
void fuse_control_remove(struct fuse_ctl *ctl);

#endif /* _FUSE_CONTROL_H_ */
