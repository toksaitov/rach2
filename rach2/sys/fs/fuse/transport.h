/* Interface between the FUSE protocol and a transport such as /dev/fuse. */

#ifndef _FUSE_TRANSPORT_H_
#define _FUSE_TRANSPORT_H_

#include "../../lib/kint.h"

#define FUSE_MAJOR             7u
#define FUSE_MINOR             47u
#define FUSE_ROOT              1u
/* The most pages one READ or WRITE moves: Linux's default, and the most a
 * daemon that sets FUSE_MAX_PAGES may ask for, `fuse_max_pages_limit`. */
#define FUSE_DEFAULT_MAX_PAGES 32u
#define FUSE_MAX_MAX_PAGES     256u
#define FUSE_IO_MAX            (FUSE_MAX_MAX_PAGES * 4096u)
#define FUSE_MESSAGE_MAX       (FUSE_IO_MAX + 4096u)

struct fuse_conn;
struct fuse_request;
struct fuse_in;
struct wait_queue;
struct vfs_mount;
struct vfs_ops;

struct fuse_out {
    uint32_t len;
    int32_t error;
    uint64_t unique;
};

/** Allocate a connection and remember the caller's user and PID namespaces.
 * The optional transport kick runs under the connection's lock and may not
 * sleep. It tells the transport to look for queued work after this call
 * returns, and that the connection has ended, after an abort. The operations
 * below take the connection's lock themselves (`fuse_conn_enter`), so that a
 * transport calls them with no spinlock held. */
struct fuse_conn *fuse_conn_new(void (*kick)(void *), void *argument);

/** Keep the connection after the current holder lets it go. */
void fuse_conn_get(struct fuse_conn *fc);

/** Drop a connection reference. The last holder must abort before its put. */
void fuse_conn_put(struct fuse_conn *fc);

/** Start the asynchronous INIT exchange. A connection can be started once.
 * Return 0 if queued, or a negative errno: after -ENOMEM the connection is as
 * new, so that the mount can wait for reclaim and start it again. */
int fuse_conn_start(struct fuse_conn *fc);

/** End requests with ENOTCONN and wake blocked readers and clients. */
void fuse_conn_abort(struct fuse_conn *fc);

/** Return the read wait queue kept alive by the connection reference. */
struct wait_queue *fuse_conn_queue(struct fuse_conn *fc);

/** Report readable work with 1, an empty queue with 0, or a negative errno
 * when the connection has yet to start or has ended. Takes no lock, so that
 * a poll and a wait's condition may ask. */
int fuse_conn_readable(struct fuse_conn *fc);

/** Take the next request, returning its bytes in *message and the request
 * reference in *request, or return a negative errno. The message stays
 * valid until fuse_delivered, even if the request is canceled meanwhile.
 * With a short buffer, fail that request and return -EMSGSIZE. */
int fuse_dequeue(struct fuse_conn *fc, uint32_t room, const struct fuse_in **message,
                 struct fuse_request **request);

/** End the transport's hold on the dequeued message. Pass 0 on delivery
 * or a negative errno on failure. Call before passing a reply. */
void fuse_delivered(struct fuse_conn *fc, struct fuse_request *request, int error);

/** Accept a complete reply consisting of the header and len body bytes.
 * Return 0 or a negative errno for an unmatched or invalid reply. */
int fuse_reply(struct fuse_conn *fc, const struct fuse_out *out, const void *body, uint32_t len);

/** `fuse_reply` of a request's answer whose body lies in pieces, longer than
 * INIT's: `copy` puts its first `len` bytes from `source` at `to`, under the
 * connection's lock, so that the transport needs no memory to join them. */
int fuse_reply_parts(struct fuse_conn *fc, const struct fuse_out *out, uint32_t len,
                     void (*copy)(void *source, void *to, uint32_t len), void *source);

/** The most bytes a reply to the dequeued request `request` may hold, its
 * header included, for a transport that gives the daemon room for the
 * reply with the request, as virtio does. A request that takes no reply
 * has room for a header, which a daemon may still write. */
uint32_t fuse_reply_room(const struct fuse_request *request);

/** Bound the pages one READ or WRITE of `fc` carries to `pages`, at least 1,
 * before the connection starts, as Linux's virtiofs bounds its
 * `max_pages_limit` by the descriptors of its queue. */
void fuse_conn_limit_pages(struct fuse_conn *fc, uint32_t pages);

/**
 * Mount `mnt` over `fc`, a connection that a transport of the kernel made
 * for a daemon outside it, as Linux's virtiofs fills its superblock: owned
 * by root, open to every user, with `default_permissions`, SYNCFS for
 * sync(2) and DESTROY at the unmount. The connection starts here and the
 * call waits for INIT's answer. 0 with a reference of the mount's own taken;
 * or a negative errno, -EINTR for SIGKILL, with the connection aborted and
 * no reference taken. The transport's file system type has the operations
 * `fuse_mount_ops` gives, its unmount calling theirs first.
 */
int fuse_mount_conn(struct vfs_mount *mnt, struct fuse_conn *fc);

/** The operations of a FUSE mount, once fuse_start has run. */
const struct vfs_ops *fuse_mount_ops(void);

#endif /* _FUSE_TRANSPORT_H_ */
