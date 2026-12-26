/* The character device transport of the FUSE request protocol. */

#ifndef _FUSE_DEVICE_H_
#define _FUSE_DEVICE_H_

#include "../../lib/kint.h"

struct fd_entry;
struct fuse_conn;
struct kernel_iovec;
struct open_file;
struct vfs_mount;

/** Register /dev/fuse at boot. */
int fuse_device_register(void);

/** Whether the descriptor `e` is an open of /dev/fuse. */
int fuse_device_is(const struct fd_entry *e);

/** Whether `e` is an open of /dev/fuse that serves no mount yet: only then may
 * FUSE_DEV_IOC_CLONE give it another connection, and so another queue to poll.
 */
int fuse_device_unmounted(const struct fd_entry *e);

/** Get the connection of a read-write FUSE descriptor, with a reference,
 * or NULL. The caller drops the result with put. */
struct fuse_conn *fuse_device_conn(int fd);

/** Take a reference to the connection of a read-write FUSE file, or NULL.
 * Call with the file held. */
struct fuse_conn *fuse_device_entry_conn(const struct fd_entry *e);

/**
 * writev(2) of the /dev/fuse descriptor `e`: the `count` elements of `iov`,
 * an imported vector of `total` bytes, are one reply, gathered, as libfuse
 * writes a header and its body as two elements. The bytes taken, or
 * -EINVAL, -EFAULT, -ENOMEM or the reply's error, as write(2) gives them.
 */
int32_t fuse_device_writev(struct fd_entry *e, const struct kernel_iovec *iov, int count,
                           uint32_t total);

/**
 * readv(2) of the /dev/fuse descriptor `e`: one request, scattered across
 * the `count` elements of `iov`, of `total` bytes, in order, as Linux's
 * `fuse_dev_read` fills an iterator. The request's length or a negative
 * errno, as read(2) gives them. May sleep.
 */
int32_t fuse_device_readv(struct fd_entry *e, const struct kernel_iovec *iov, int count,
                          uint32_t total);

/**
 * splice(2) from the /dev/fuse descriptor `e` to the pipe of the write end
 * `out`, for at most `len` bytes: one whole request, as Linux's
 * `fuse_dev_splice_read` puts a request in a pipe, after the pipe's room is
 * waited for unless `nonblock`. A request larger than `len` ends as a read
 * too short for it does; one larger than the pipe's room ends with EIO, and
 * so does the splice. The request is in the pipe before it counts as
 * delivered, so a reply cannot overtake it, and the pipe holds a copy:
 * nothing in it refers to the request once the splice returns. The
 * request's length or a negative errno. May sleep.
 */
int32_t fuse_device_splice_read(struct fd_entry *e, struct fd_entry *out, uint32_t len,
                                int nonblock);

/**
 * splice(2) of `len` bytes from the pipe of the read end `in` to the
 * /dev/fuse descriptor `e`: one whole reply, which the pipe must hold
 * already, as Linux's `fuse_dev_splice_write` takes it without waiting.
 * The bytes are copied out of the pipe and taken from it whatever the
 * reply's answer. `len`, or -EINVAL for a length outside a message or a
 * pipe that holds fewer bytes, -ENOMEM, or the reply's error.
 */
int32_t fuse_device_splice_write(struct fd_entry *in, struct fd_entry *e, uint32_t len);

/**
 * The description mmap maps in place of the FUSE file `e` is open on: for a
 * file that passes through to a backing file, the open's own description of
 * that file when it may write, and otherwise the one the daemon registered it
 * by, as Linux's `fuse_passthrough_mmap` maps the backing file; NULL for any
 * other descriptor. The file holds the description while it is open.
 */
struct open_file *fuse_map_backing(const struct fd_entry *e);

/** For a passthrough file of FUSE, open as `*handle` on `*mnt`, put the mount
 * and the handle of its backing file there and return 1; 0 for any other file,
 * with both as they were. The caller holds the file open. */
int fuse_backing_behind(const struct vfs_mount **mnt, void **handle);

#endif /* _FUSE_DEVICE_H_ */
