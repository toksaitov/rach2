/* FUSE ring queues and the io_uring command interface. */
#ifndef _FUSE_URING_H_
#define _FUSE_URING_H_

#include "../../lib/kint.h"
#include "../../proc/percpu.h"

struct fuse_conn;
struct fuse_in;
struct fuse_out;
struct fuse_uring_entry;
struct uring;
struct uring_sqe;

struct fuse_uring {
    struct fuse_uring_entry *queues[NR_CPUS];
    unsigned int registered; /* queues with registered entries */
};

/** Return the ring state held by the connection. The calls below that take a
 * connection run under the big lock and that connection's, but for
 * `fuse_uring_cmd`, whose caller holds the big lock alone. The last three,
 * which a ring or its worker calls without either, take the big lock when a
 * ring has an entry and the lock of each connection they find one of, and may
 * sleep. */
struct fuse_uring *fuse_conn_uring(struct fuse_conn *fc);

/** Report whether `fc` has negotiated the ring transport, or a negative
 * errno for incomplete negotiation, refusal or abort. */
int fuse_conn_uring_status(const struct fuse_conn *fc);

/** Return 0 for device delivery, or the CPU index plus one for the ring. */
unsigned int fuse_uring_route(struct fuse_conn *fc, const struct fuse_in *in, uint32_t first_arg,
                              uint32_t reply_size, uint32_t *op_size);

/** Deliver one queued request of `qid` if an entry is ready. */
void fuse_uring_dispatch(struct fuse_conn *fc, unsigned int qid);

/** Mark the oldest request of `qid` delivered and return its wire header
 * and the first argument's size. Use the header without sleeping. */
const struct fuse_in *fuse_conn_uring_take(struct fuse_conn *fc, unsigned int qid,
                                           uint32_t *op_size);

/** Return requests not yet delivered on `qid` to the device queue. */
void fuse_conn_uring_fallback(struct fuse_conn *fc, unsigned int qid);

/** Copy and finish a ring reply. `copy` fills the request's reply buffer
 * and must not sleep. A request already canceled by the client is ignored. */
void fuse_conn_uring_reply(struct fuse_conn *fc, uint64_t id, const struct fuse_out *out,
                           uint32_t size, void (*copy)(void *, void *, uint32_t), void *source);

/** Register or rearm an entry from the 80-byte device command, setting
 * `*queued` when it takes the CQ slot. The caller holds `fc` across sleeps, by
 * a reference and without its lock, since the command's buffers are read and
 * pinned here. */
int fuse_uring_cmd(struct fuse_conn *fc, struct uring *ring, const struct uring_sqe *sqe,
                   const void *command, int *queued);

/** End the ring commands of a connection that has aborted. */
void fuse_uring_abort(struct fuse_conn *fc);

/** Discard the entries of a ring whose last reference went. */
void fuse_uring_close(struct uring *ring);

/** Cancel an awaiting command by tag, or return -ENOENT. */
int fuse_uring_cancel(struct uring *ring, uint64_t tag);

/** Reap entries whose buffer mappings were withdrawn. */
void fuse_uring_reap(void);

#endif /* _FUSE_URING_H_ */
