/*
 * virtiofs.h: a virtio file system device as the binding, the mount type and
 * the queues share it.
 */

#ifndef _VIRTIOFS_H_
#define _VIRTIOFS_H_

#include "../../lib/kint.h"
#include "../../lib/spinlock.h"
#include "../../proc/mutex.h"
#include "../../proc/wait_queue.h"

struct fuse_conn;
struct fuse_request;
struct virtio_dev;
struct virtqueue;
struct vfs_mount;
struct virtiofs_req;

/* The device's configuration (virtio 1.2, 5.11.4): the tag a mount names,
 * NUL-padded and not ended when it fills the field, then the request
 * queues. */
#define VIRTIOFS_TAG_MAX     36u
#define VIRTIOFS_CFG_TAG     0u
#define VIRTIOFS_CFG_QUEUES  36u
#define VIRTIOFS_MAX_QUEUES  4u   /* request queues taken of those offered */
#define VIRTIOFS_TABLE_LEN   256u /* descriptors of an indirect table, a page */
#define VIRTIOFS_TABLES      16u
#define VIRTIOFS_SPARE_PAGES 64u /* pages kept between requests */

struct virtiofs_queue {
    struct virtqueue *vq;
    /* A request the queue had no room for, sent before any other request
     * is taken from the connection; NULL for none. */
    struct virtiofs_req *held;
    int added; /* buffers added since the queue's last kick */
};

struct virtiofs {
    /* The list of the devices, and those who hold the record: the bound
     * device, its mount and the worker at its turn. These five are under the
     * list's lock. */
    struct virtiofs *next;
    int refs;
    int gone;     /* the transport has taken the device away */
    int mounting; /* a mount is bringing the connection up */
    struct vfs_mount *mnt;
    /* Over a bring-up and a teardown of the queues, and a change of `fc`, which
     * is set while the queues are up and cleared while they are down. */
    struct mutex mutex;
    struct fuse_conn *fc;   /* the mount's connection, the transport's reference */
    struct virtio_dev *dev; /* NULL once the device has gone */
    char tag[VIRTIOFS_TAG_MAX + 1];
    uint32_t nreq; /* request queues, 1 to VIRTIOFS_MAX_QUEUES */
    /* The high-priority queue, which carries FORGET and BATCH_FORGET, then
     * the request queues. */
    struct virtiofs_queue q[1 + VIRTIOFS_MAX_QUEUES];
    uint32_t turn;      /* the request queue the next request goes to */
    uint32_t max_pages; /* of one READ or WRITE, as the queues' chains allow */
    /* Requests the device has returned, for the worker, whether the device has
     * work, and whose the queues are, under `lock`, which the queues'
     * completions take. */
    struct virtiofs_req *done_first, **done_tail;
    int work;
    int up;       /* the queues are set up and the device is DRIVER_OK */
    int stopping; /* the queues are being torn down */
    int serving;  /* the worker is at its turn (`turn_begin`) */
    struct spinlock lock;
    /* What follows, and the queues' `held` and `added`, is the worker's at its
     * turn, and a teardown's once that has waited for the worker.
     * Every request of the device that holds pages. */
    struct virtiofs_req *all;
    /* Pages kept between requests, with the device's address of each. */
    void *spare[VIRTIOFS_SPARE_PAGES];
    uint64_t spare_addr[VIRTIOFS_SPARE_PAGES];
    uint32_t spares;
    /* Where a teardown waits for the worker to leave the device. */
    wait_queue_t idle;
    /* Counters: requests sent, replies passed on, requests failed here,
     * replies refused as malformed. */
    uint64_t sent, answered, failed, refused;
};

/** The device after `v` on the list, newest first, or the first for NULL, with
 * a hold taken on it and the caller's on `v` let go; NULL after the last. */
struct virtiofs *virtiofs_next(struct virtiofs *v);

/** Let go of a hold on `v`: the last takes the record off the list and frees
 * it. */
void virtiofs_put(struct virtiofs *v);

/** Set up the queues of `v`, whose configuration is read, and make the
 * device DRIVER_OK: 0, or a negative errno with the device reset. Under the
 * device's mutex. */
int virtiofs_up(struct virtiofs *v);

/**
 * Tear the queues of `v` down: wait for the worker to leave the device,
 * reset it so that it writes no buffer again, and free every request it
 * held, giving a request not yet sent back to the connection. Nothing is
 * done for a device that is not up. Under the device's mutex; may sleep.
 */
void virtiofs_down(struct virtiofs *v);

/** The connection's kick (transport.h): `argument` is the device. */
void virtiofs_kick(void *argument);

/** Start the worker that moves requests between the connections and the
 * queues, once: 0, or -ENOMEM. */
int virtiofs_worker_start(void);

#endif /* _VIRTIOFS_H_ */
