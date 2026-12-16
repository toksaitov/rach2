/* The character device transport of the FUSE request protocol. */

#ifndef _FUSE_DEVICE_H_
#define _FUSE_DEVICE_H_

#include "../../lib/kint.h"

struct fd_entry;
struct fuse_conn;
struct kernel_iovec;

/** Register /dev/fuse at boot. */
int fuse_device_register(void);

/** Whether the descriptor `e` is an open of /dev/fuse. */
int fuse_device_is(const struct fd_entry *e);

/** Get the connection of a read-write FUSE descriptor, with a reference,
 * or NULL. The caller holds the big lock and drops the result with put. */
struct fuse_conn *fuse_device_conn(int fd);

/** Take a reference to the connection of a read-write FUSE file, or NULL.
 * Call under the big lock with the file held. */
struct fuse_conn *fuse_device_entry_conn(const struct fd_entry *e);

/**
 * writev(2) of the /dev/fuse descriptor `e`: the `count` elements of `iov`,
 * an imported vector of `total` bytes, are one reply, gathered, as libfuse
 * writes a header and its body as two elements. The bytes taken, or
 * -EINVAL, -EFAULT, -ENOMEM or the reply's error, as write(2) gives them.
 * Called under the big kernel lock.
 */
int32_t fuse_device_writev(struct fd_entry *e, const struct kernel_iovec *iov, int count,
                           uint32_t total);

/**
 * readv(2) of the /dev/fuse descriptor `e`: one request, scattered across
 * the `count` elements of `iov`, of `total` bytes, in order, as Linux's
 * `fuse_dev_read` fills an iterator. The request's length or a negative
 * errno, as read(2) gives them. Called under the big kernel lock; it may
 * sleep.
 */
int32_t fuse_device_readv(struct fd_entry *e, const struct kernel_iovec *iov, int count,
                          uint32_t total);

#endif /* _FUSE_DEVICE_H_ */
