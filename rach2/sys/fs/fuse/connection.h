/* FUSE operations provided to the file system and its control mount. */

#ifndef _FUSE_CONNECTION_H_
#define _FUSE_CONNECTION_H_

#include "protocol.h"

struct userns;

/** The wire user namespace of fc, kept by the caller's connection reference. */
struct userns *fuse_conn_userns(const struct fuse_conn *fc);

/** The negotiated minor version and write size after fuse_conn_ready. */
uint32_t fuse_conn_minor(const struct fuse_conn *fc);
uint32_t fuse_conn_max_write(const struct fuse_conn *fc);

/** Count one more open description of /dev/fuse that serves `fc`. */
void fuse_conn_device_add(struct fuse_conn *fc);

/** Count one description fewer and return how many are left; the device
 * aborts the connection when none is. */
uint32_t fuse_conn_device_drop(struct fuse_conn *fc);

/** Whether `fc` is a fresh device's alone: not started, held by nothing but
 * the one description that opened it, which FUSE_DEV_IOC_CLONE may then
 * give another connection. */
int fuse_conn_unused(const struct fuse_conn *fc);

/** Wait for INIT, then return 0, -EINTR, or the error of initialization. */
int fuse_conn_ready(struct fuse_conn *fc);

struct fuse_args {
    const void *in;
    uint32_t len;
    const void *data;
    uint32_t data_len;
    void *out;
    uint32_t min, max; /* success reply body size */
    int out_user;      /* copy out in the client's address space */
};

/** Send a request with up to two kernel buffers and wait for its reply.
 * The request holds no pointer to the input buffers while it waits. A
 * success is the number of bytes filled in out, between min and max. */
int fuse_call(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args);

/** Send a request to which the daemon gives no reply, or return -errno. */
int fuse_send(struct fuse_conn *fc, uint32_t op, uint64_t node, const void *in, uint32_t len);

/** Return a daemon's lookup holds, batching with queued forgets at 7.16. */
int fuse_forget(struct fuse_conn *fc, uint64_t node, uint64_t count);

/** The count of requests the transport has yet to finish. */
uint32_t fuse_conn_waiting(const struct fuse_conn *fc);

/** Read or set the per-connection limit or congestion threshold. */
uint32_t fuse_conn_limit(const struct fuse_conn *fc, int threshold);
int fuse_conn_set_limit(struct fuse_conn *fc, int threshold, uint32_t value);

#endif /* _FUSE_CONNECTION_H_ */
