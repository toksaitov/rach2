/*
 * virtiofs.h: a virtio file system device as the binding, the mount type and
 * the queues share it.
 */

#ifndef _VIRTIOFS_H_
#define _VIRTIOFS_H_

#include "../../lib/kint.h"
#include "../../lib/spinlock.h"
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
    struct virtiofs *next; /* virtiofs_list */
    struct virtio_dev *dev;
    char tag[VIRTIOFS_TAG_MAX + 1];
    uint32_t nreq; /* request queues, 1 to VIRTIOFS_MAX_QUEUES */
    /* The high-priority queue, which carries FORGET and BATCH_FORGET, then
     * the request queues. */
    struct virtiofs_queue q[1 + VIRTIOFS_MAX_QUEUES];
    uint32_t turn;      /* the request queue the next request goes to */
    uint32_t max_pages; /* of one READ or WRITE, as the queues' chains allow */
    int up;             /* the queues are set up and the device is DRIVER_OK */
    int gone;           /* the transport has taken the device away */
    int stopping;       /* the queues are being torn down */
    int serving;        /* the worker is in this device's service */
    int mounting;       /* a mount is bringing the connection up */
    struct vfs_mount *mnt;
    struct fuse_conn *fc; /* the mount's connection, the transport's reference */
    /* Every request of the device that holds pages, under the big lock. */
    struct virtiofs_req *all;
    /* Requests the device has returned, for the worker, and whether the
     * device has work, under `lock`, which the queues' completions take
     * without the big lock. */
    struct virtiofs_req *done_first, **done_tail;
    int work;
    struct spinlock lock;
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

/** Every bound device, newest first; under the big lock. */
extern struct virtiofs *virtiofs_list;

/** Set up the queues of `v`, whose configuration is read, and make the
 * device DRIVER_OK: 0, or a negative errno with the device reset. */
int virtiofs_up(struct virtiofs *v);

/**
 * Tear the queues of `v` down: wait for the worker to leave the device,
 * reset it so that it writes no buffer again, and free every request it
 * held, giving a request not yet sent back to the connection. Nothing is
 * done for a device that is not up. Under the big lock; may sleep.
 */
void virtiofs_down(struct virtiofs *v);

/** The connection's kick (transport.h): `argument` is the device. */
void virtiofs_kick(void *argument);

/** Start the worker that moves requests between the connections and the
 * queues, once: 0, or -ENOMEM. */
int virtiofs_worker_start(void);

#endif /* _VIRTIOFS_H_ */
