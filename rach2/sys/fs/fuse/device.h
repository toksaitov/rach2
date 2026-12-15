/* The character device transport of the FUSE request protocol. */

#ifndef _FUSE_DEVICE_H_
#define _FUSE_DEVICE_H_

struct fuse_conn;

/** Register /dev/fuse at boot. */
int fuse_device_register(void);

/** Get the connection of a read-write FUSE descriptor, with a reference,
 * or NULL. The caller holds the big lock and drops the result with put. */
struct fuse_conn *fuse_device_conn(int fd);

#endif /* _FUSE_DEVICE_H_ */
