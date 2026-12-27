/* FUSE operations provided to the file system and its control mount. */

#ifndef _FUSE_CONNECTION_H_
#define _FUSE_CONNECTION_H_

#include "protocol.h"

struct userns;
struct wait_queue;

/**
 * Take the connection's lock, and give one take of it back. It is one lock for
 * the queue of requests and for all that a file system keeps over the
 * connection: its nodes, names, attributes and the marks of its pages. Its
 * holder takes it again without a wait, and every call below but the reads of a
 * value INIT settled takes it itself. A thread that holds it may sleep for
 * memory, and never waits with it for the daemon, for a fault or for another
 * file system, so that a wait for it is short. It is taken after the VFS's
 * locks of a mount or a node, and before a spinlock.
 */
void fuse_conn_enter(struct fuse_conn *fc);
void fuse_conn_leave(struct fuse_conn *fc);

/** Take the lock without a wait, for reclaim: 1, or 0 when another thread
 * holds it. Must not sleep; the caller keeps the connection's record by a
 * reference or a read section of RCU. */
int fuse_conn_enter_now(struct fuse_conn *fc);

/**
 * Give back every take the calling thread has of the lock, and return their
 * count, 0 for a caller without it; `fuse_conn_resume` takes it as often
 * again. Around a copy to or from user memory, whose fault may need the
 * daemon, and around the work of another file system. What the lock covers
 * may have changed in between.
 */
int fuse_conn_pause(struct fuse_conn *fc);
void fuse_conn_resume(struct fuse_conn *fc, int depth);

/** The wire user namespace of fc, kept by the caller's connection reference. */
struct userns *fuse_conn_userns(const struct fuse_conn *fc);

/** The negotiated minor version and write size after fuse_conn_ready. */
uint32_t fuse_conn_minor(const struct fuse_conn *fc);
uint32_t fuse_conn_max_write(const struct fuse_conn *fc);

/** The most bytes one READ or WRITE moves, of the pages INIT settled. */
uint32_t fuse_conn_max_io(const struct fuse_conn *fc);

/** The readahead window INIT settled, in bytes, a whole number of pages. */
uint32_t fuse_conn_readahead(const struct fuse_conn *fc);

/** The INIT flags the daemon took of those offered: the first word, or
 * with `second` the second, flags2. 0 before INIT ends. */
uint32_t fuse_conn_flags(const struct fuse_conn *fc, int second);

/** The stacking depth a daemon that took FUSE_PASSTHROUGH gave at INIT,
 * from 1 to FUSE_STACK_MOST, as Linux sets its superblock's
 * `s_stack_depth`; 0 for a connection without passthrough, which INIT
 * leaves off for a depth out of range and beside FUSE_WRITEBACK_CACHE. */
uint32_t fuse_conn_stack_depth(const struct fuse_conn *fc);

/** Where the connection keeps its table of backing files for passthrough
 * (passthrough.c), NULL until the first is registered; its last put frees
 * the table (`fuse_backing_table_free`). Under the connection's lock. */
void **fuse_conn_backing(struct fuse_conn *fc);

/** Give back every backing file of the table `table`, NULL for none, as the
 * connection's last put does (passthrough.c). May sleep. */
void fuse_backing_table_free(void *table);

/**
 * What a mount does with a notification of kind `code`, whose record of
 * `len` bytes `body` holds, checked whole (`fuse_reply`): 0, or a negative
 * errno, which the daemon's write returns. Called under the connection's lock
 * from the daemon's write; it must not wait for the daemon.
 */
typedef int (*fuse_notify_fn)(void *argument, int code, const void *body, uint32_t len);

/** Give the connection the mount that acts on its notifications, or NULL
 * at the mount's end. */
void fuse_conn_set_notify(struct fuse_conn *fc, fuse_notify_fn fn, void *argument);

/** Count one more open description of /dev/fuse that serves `fc`. */
void fuse_conn_device_add(struct fuse_conn *fc);

/** Count one description fewer and return how many are left; the device
 * aborts the connection when none is. */
uint32_t fuse_conn_device_drop(struct fuse_conn *fc);

/** Whether `fc` is a fresh device's alone: not started, held by nothing but
 * the one description that opened it, which FUSE_DEV_IOC_CLONE may then
 * give another connection. */
int fuse_conn_unused(const struct fuse_conn *fc);

/** Wait for INIT, then return 0, -EINTR when SIGKILL ended the wait, or the
 * error of initialization. */
int fuse_conn_ready(struct fuse_conn *fc);

/* What ends a wait for room or for an answer before the answer comes; the
 * connection's end always does. A signal that kills by its default action
 * counts as SIGKILL. */
enum fuse_wait {
    /* SIGKILL alone; any other signal has the daemon sent an INTERRUPT, whose
     * answer may then be EINTR, as in Linux's `request_wait_answer`. In
     * `fuse_conn_wait`, which sends nothing, any signal. */
    FUSE_WAIT_SIGNAL,
    FUSE_WAIT_KILL, /* SIGKILL alone, and the daemon is told of no signal */
    /* Nothing, for the requests of a write-back, whose loss would lose what
     * a write has already returned for, as Linux's write-back waits. */
    FUSE_WAIT_WRITEBACK
};

/* The most bytes a request may carry, as its `data` or as its reply, and still
 * be sent with no heap at all, in the connection's spare: a page. */
#define FUSE_SPARE_DATA 4096u

/**
 * Wait on `wq` until `cond(argument)`, which reads the connection's state
 * without its lock, as `how` says, with the lock let go meanwhile
 * (`fuse_conn_pause`): 0, or -EINTR when a signal ended the wait. Another
 * thread may have changed the state by the time it returns 0, so a caller that
 * needs it as it was asks once more. `name` is the wait's for /proc/PID/wchan.
 */
int fuse_conn_wait(struct fuse_conn *fc, struct wait_queue *wq, int (*cond)(void *argument),
                   void *argument, enum fuse_wait how, const char *name);

/** A blank request with room for `len` bytes of input, for an `args->ahead` of
 * a later moment that may not want for memory, or NULL; and its end when it
 * was never sent, NULL among them. */
struct fuse_request *fuse_request_ahead(uint32_t len);
void fuse_request_drop(struct fuse_request *r);

struct fuse_args {
    const void *in;
    uint32_t len;
    const void *data;
    uint32_t data_len;
    /* When not NULL, puts the `data_len` bytes at `to` in place of a copy of
     * `data`, called once the request has its memory and is sure to be
     * queued. It must not sleep. */
    void (*fill)(void *argument, char *to);
    void *fill_argument;
    void *out;
    uint32_t min, max; /* success reply body size */
    int real;          /* carry the caller's real IDs, for access(2) */
    int out_user;      /* copy out in the client's address space */
    /* Take the connection's spare when the heap has no room for a request that
     * fits it (`FUSE_SPARE_DATA`), as a write-back's always does: the sender
     * then waits for whoever has the spare, and so for the daemon, and never
     * for memory, for which it might wait with a lock that reclaim needs. Not
     * while the sender has a request out that it has not finished, which may be
     * the spare's, nor with `out_user`, since the copy may fault with the spare
     * still held. */
    int spare;
    /* The request itself, had before (`fuse_request_ahead`) with room for
     * `len` and `data_len`, so that sending it asks for no memory; NULL for
     * one from the heap. For a request with no reply body, whose wait no signal
     * but SIGKILL ends. It is the connection's once it is queued; when the
     * sender returns an error it is still the caller's. */
    struct fuse_request *ahead;
    enum fuse_wait wait;
};

/** Send a request with up to two kernel buffers and wait for its reply.
 * The request holds no pointer to the input buffers while it waits. A
 * success is the number of bytes filled in out, between min and max. A
 * killed thread's request is -EINTR and not sent, but for a write-back's.
 * The lock is let go while it waits (`fuse_conn_wait`). */
int fuse_call(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args);

/**
 * The two halves of `fuse_call`, so that one caller has several requests
 * with the daemon at once, as Linux's readahead sends its READs: queue the
 * request, waiting for room as `fuse_call` does, and return 0 with it in
 * `*request`, or a negative errno; then `fuse_finish` waits for its reply,
 * copies it to `args->out`, gives the request up and returns what
 * `fuse_call` returns; for `args` NULL the reply is not wanted and is copied
 * nowhere. Each request submitted is finished, in any order.
 */
int fuse_submit(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args,
                struct fuse_request **request);
int fuse_finish(struct fuse_conn *fc, struct fuse_request *request, const struct fuse_args *args);

/** Send a request to which the daemon gives no reply, or return -errno. */
int fuse_send(struct fuse_conn *fc, uint32_t op, uint64_t node, const void *in, uint32_t len);

/**
 * Send a request whose reply nobody waits for, as Linux sends RELEASE in
 * the background (`fuse_file_put`): the daemon answers it as any other, and
 * its answer, or the connection's end, calls `done` with `argument`, when
 * `done` is not NULL, and frees it. Neither INIT nor room under the
 * connection's limit is waited for, since the caller may be the daemon
 * itself, dropping the last reference to a client's file, and a RELEASE or
 * RELEASEDIR is queued however many requests are. 0; or -ENOTCONN or the
 * connection's error before INIT's answer and after the end, or -ENOMEM
 * without `args->ahead`, with `done` not called.
 */
int fuse_send_background(struct fuse_conn *fc, uint32_t op, uint64_t node,
                         const struct fuse_args *args, void (*done)(void *argument),
                         void *argument);

/** The same with the two buffers of `args`, and with the identity `unique`
 * in place of the next one when it is not 0, as NOTIFY_REPLY bears the
 * identity of the RETRIEVE it answers. */
int fuse_send_as(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args,
                 uint64_t unique);

/* What one FORGET needs of memory, had before the daemon is asked for the entry
 * whose lookups it gives back, as Linux has it with the inode: from the heap,
 * and a node's (`fuse_node.forget`) until it is sent. */
struct fuse_forget {
    struct fuse_forget *next; /* the connection's list of those yet to be taken */
    uint64_t node, count;
    uint64_t unique; /* its turn among the requests, and its message's identity */
};

/** Give the daemon back `count` lookups of `node`, in a message with other
 * forgets from protocol 7.16 on, however many requests are queued. It asks for
 * no memory: `f` is the connection's from here, and is freed at once when the
 * connection has ended or `count` is 0. */
void fuse_forget(struct fuse_conn *fc, struct fuse_forget *f, uint64_t node, uint64_t count);

/** The count of requests the transport has yet to finish, forgets not among
 * them, as in Linux. */
uint32_t fuse_conn_waiting(const struct fuse_conn *fc);

/** Read or set the per-connection limit or congestion threshold. */
uint32_t fuse_conn_limit(const struct fuse_conn *fc, int threshold);
int fuse_conn_set_limit(struct fuse_conn *fc, int threshold, uint32_t value);

#endif /* _FUSE_CONNECTION_H_ */
