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
 * the table (`fuse_backing_table_free`). Under the big lock. */
void **fuse_conn_backing(struct fuse_conn *fc);

/** Give back every backing file of the table `table`, NULL for none, as the
 * connection's last put does (passthrough.c). May sleep. */
void fuse_backing_table_free(void *table);

/**
 * What a mount does with a notification of kind `code`, whose record of
 * `len` bytes `body` holds, checked whole (`fuse_reply`): 0, or a negative
 * errno, which the daemon's write returns. Called under the big lock from
 * the daemon's write; it must not sleep.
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

/** Wait for INIT, then return 0, -EINTR, or the error of initialization. */
int fuse_conn_ready(struct fuse_conn *fc);

/* What ends a wait for room or for an answer before the answer comes; the
 * connection's end always does. */
enum fuse_wait {
    FUSE_WAIT_SIGNAL, /* a signal, which interrupts the request */
    FUSE_WAIT_KILL,   /* SIGKILL alone */
    /* Nothing, for the requests of a write-back, whose loss would lose what
     * a write has already returned for, as Linux's write-back waits. Such a
     * request also takes the connection's spare when the heap has no room
     * for one of its own (`FUSE_SPARE_DATA`). */
    FUSE_WAIT_WRITEBACK
};

/* The most bytes of `data` a write-back's request may carry and still be
 * sent with no heap at all: a page. */
#define FUSE_SPARE_DATA 4096u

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
    int out_user;      /* copy out in the client's address space */
    enum fuse_wait wait;
};

/** Send a request with up to two kernel buffers and wait for its reply.
 * The request holds no pointer to the input buffers while it waits. A
 * success is the number of bytes filled in out, between min and max. */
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
 * RELEASEDIR is queued however many requests are. 0; or -ENOTCONN
 * or the connection's error before INIT's answer and after the end, or
 * -ENOMEM, with `done` not called.
 */
int fuse_send_background(struct fuse_conn *fc, uint32_t op, uint64_t node,
                         const struct fuse_args *args, void (*done)(void *argument),
                         void *argument);

/** The same with the two buffers of `args`, and with the identity `unique`
 * in place of the next one when it is not 0, as NOTIFY_REPLY bears the
 * identity of the RETRIEVE it answers. */
int fuse_send_as(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args,
                 uint64_t unique);

/** Return a daemon's lookup holds, batching with queued forgets at 7.16,
 * however many requests are queued: 0, -ENOMEM, or the connection's error. */
int fuse_forget(struct fuse_conn *fc, uint64_t node, uint64_t count);

/** The count of requests the transport has yet to finish. */
uint32_t fuse_conn_waiting(const struct fuse_conn *fc);

/** Read or set the per-connection limit or congestion threshold. */
uint32_t fuse_conn_limit(const struct fuse_conn *fc, int threshold);
int fuse_conn_set_limit(struct fuse_conn *fc, int threshold, uint32_t value);

#endif /* _FUSE_CONNECTION_H_ */
