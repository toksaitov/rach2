/*
 * virtiofs.c: the virtio file system driver, which binds each device of its
 * type, and the file system type `virtiofs`, which mounts a device by its tag
 * over FUSE's protocol (component.h).
 */

#include "virtiofs.h"

#include "../../component.h"
#include "../fuse/protocol.h"
#include "../sysfs.h"
#include "../vfs.h"
#include "../../klog.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../proc/refusal.h"
#include "../../virtio/virtio.h"

static struct vfs_ops virtiofs_ops;

/* Every device, newest first, from its binding until nobody holds its record
 * (`virtiofs_put`), and its lock, over the fields the header names too. */
static struct virtiofs *devices;
static struct spinlock devices_lock = SPINLOCK_INIT_NAMED("virtiofs_devices");

/** Whether the strings `a` and `b` are the same. */
static int same_text(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** The device whose tag is `tag` and that has not gone, or NULL. Under the
 * list's lock. */
static struct virtiofs *by_tag(const char *tag)
{
    struct virtiofs *v;

    for (v = devices; v; v = v->next) {
        if (!v->gone && same_text(v->tag, tag)) {
            return v;
        }
    }
    return NULL;
}

/** Put `v`, which has its one hold, on the list: 0, or -EEXIST when another
 * device has its tag. */
static int device_add(struct virtiofs *v)
{
    uint32_t flags = spin_lock_irqsave(&devices_lock);
    int rc = by_tag(v->tag) ? -EEXIST : 0;

    if (rc == 0) {
        v->next = devices;
        devices = v;
    }
    spin_unlock_irqrestore(&devices_lock, flags);
    return rc;
}

/** Say that `v` has gone, so that no mount finds its tag. */
static void device_gone(struct virtiofs *v)
{
    uint32_t flags = spin_lock_irqsave(&devices_lock);

    v->gone = 1;
    spin_unlock_irqrestore(&devices_lock, flags);
}

struct virtiofs *virtiofs_next(struct virtiofs *v)
{
    struct virtiofs *next;
    uint32_t flags = spin_lock_irqsave(&devices_lock);

    next = v ? v->next : devices;
    if (next) {
        next->refs++;
    }
    spin_unlock_irqrestore(&devices_lock, flags);
    if (v) {
        virtiofs_put(v);
    }
    return next;
}

void virtiofs_put(struct virtiofs *v)
{
    struct virtiofs **link;
    uint32_t flags = spin_lock_irqsave(&devices_lock);
    int last = --v->refs == 0;

    for (link = &devices; last && *link; link = &(*link)->next) {
        if (*link == v) {
            *link = v->next;
            break;
        }
    }
    spin_unlock_irqrestore(&devices_lock, flags);
    if (last) {
        kfree(v);
    }
}

/** Begin a mount of the device whose tag is `tag`, NULL for none: the device
 * with a hold for the mount, or NULL with -EINVAL in `*rc` when none has it
 * and -EBUSY when the device is mounted already or about to be. */
static struct virtiofs *mount_begin(const char *tag, int *rc)
{
    struct virtiofs *v;
    uint32_t flags = spin_lock_irqsave(&devices_lock);

    v = tag ? by_tag(tag) : NULL;
    *rc = !v ? -EINVAL : v->mnt || v->mounting ? -EBUSY : 0;
    if (*rc == 0) {
        v->mounting = 1;
        v->refs++;
    }
    spin_unlock_irqrestore(&devices_lock, flags);
    return *rc == 0 ? v : NULL;
}

/** Give `v` the mount `mnt`, or NULL for one that failed or has ended, whose
 * hold on the device goes with it. */
static void mount_set(struct virtiofs *v, struct vfs_mount *mnt)
{
    uint32_t flags = spin_lock_irqsave(&devices_lock);

    v->mounting = 0;
    v->mnt = mnt;
    spin_unlock_irqrestore(&devices_lock, flags);
    if (!mnt) {
        virtiofs_put(v);
    }
}

/** The device that `mnt` mounts, which the mount holds. */
static struct virtiofs *by_mount(const struct vfs_mount *mnt)
{
    struct virtiofs *v;
    uint32_t flags = spin_lock_irqsave(&devices_lock);

    for (v = devices; v && v->mnt != mnt; v = v->next) {
    }
    spin_unlock_irqrestore(&devices_lock, flags);
    return v;
}

/** Bring the queues of `v` up if they are down and give it a connection for a
 * mount: 0, -EINVAL for a device that has gone since `mount_begin`, -ENOMEM, or
 * -EIO for queues that the device did not bring up. */
static int conn_begin(struct virtiofs *v)
{
    struct fuse_conn *fc;
    int rc = 0;

    mutex_lock(&v->mutex);
    if (v->gone) {
        rc = -EINVAL;
    } else if (!v->up && (rc = virtiofs_up(v)) != 0) {
        rc = rc == -ENOMEM ? -ENOMEM : -EIO;
    } else if ((fc = fuse_conn_new(virtiofs_kick, v)) == NULL) {
        rc = -ENOMEM;
    } else {
        fuse_conn_limit_pages(fc, v->max_pages);
        v->fc = fc;
    }
    mutex_unlock(&v->mutex);
    return rc;
}

/** Tear the queues of `v` down and let its connection, which has ended, go. */
static void conn_end(struct virtiofs *v)
{
    struct fuse_conn *fc;

    mutex_lock(&v->mutex);
    virtiofs_down(v);
    fc = v->fc;
    v->fc = NULL;
    mutex_unlock(&v->mutex);
    fuse_conn_put(fc);
}

/**
 * The transport has taken the device away (`removed` of virtio.h): end the
 * mount's connection, so that every waiting client returns, reset the device
 * and free what it held, and let it go. A mount stays, answering ENOTCONN,
 * until it is unmounted, whose hold is the record's last.
 */
static void virtiofs_removed(struct virtio_dev *d)
{
    struct virtiofs *v = d->priv;

    d->removed = NULL;
    device_gone(v);
    mutex_lock(&v->mutex);
    if (v->fc) {
        fuse_conn_abort(v->fc);
    }
    virtiofs_down(v);
    v->dev = NULL;
    mutex_unlock(&v->mutex);
    klog(KLOG_INFO, "virtiofs", "removed: %s: tag %s", d->name, v->tag);
    d->priv = NULL;
    virtio_driver_unbind(d);
    virtio_put(d);
    virtiofs_put(v);
}

/**
 * Bind the virtio file system device `d`, as Linux's virtio_fs_probe: read
 * its tag and its count of request queues, of which it takes up to
 * VIRTIOFS_MAX_QUEUES, and bring its queues up. A device without a tag,
 * without a request queue, without interrupts or whose tag another device
 * has is refused. Its memory is waited for as long as there is none. 0 or a
 * negative errno.
 */
static int32_t virtiofs_bind(struct virtio_dev *d)
{
    struct virtiofs *v;
    uint32_t queues = 0;
    int rc;

    rc = virtio_driver_bind(d, "virtiofs");
    if (rc != 0) {
        virtio_put(d);
        return rc;
    }
    v = sysfs_memory(sizeof(*v));
    if (!v) {
        virtio_driver_unbind(d);
        virtio_put(d);
        return -ENOMEM;
    }
    v->dev = d;
    v->refs = 1;
    mutex_init(&v->mutex, "virtiofs_device");
    spin_lock_init(&v->lock, "virtiofs");
    wait_queue_init_named(&v->idle, "virtiofs_idle");
    v->done_tail = &v->done_first;
    virtio_config_read(d, VIRTIOFS_CFG_TAG, v->tag, VIRTIOFS_TAG_MAX);
    virtio_config_read(d, VIRTIOFS_CFG_QUEUES, &queues, sizeof(queues));
    v->nreq = queues < VIRTIOFS_MAX_QUEUES ? queues : VIRTIOFS_MAX_QUEUES;
    do {
        rc = !v->tag[0] || !v->nreq ? -EINVAL : virtiofs_worker_start();
    } while (rc == -ENOMEM && refusal_wait_work(NULL));
    mutex_lock(&v->mutex);
    if (rc == 0) {
        rc = device_add(v);
    }
    if (rc == 0) {
        rc = virtiofs_up(v);
    }
    if (rc != 0) {
        device_gone(v);
    }
    mutex_unlock(&v->mutex);
    if (rc != 0) {
        klog(KLOG_WARN, "virtiofs", "refused: %s: tag \"%s\", %u request queue(s): error %d",
             d->name, v->tag, (unsigned)queues, rc);
        virtiofs_put(v);
        virtio_driver_unbind(d);
        virtio_put(d);
        return rc;
    }
    d->priv = v;
    d->removed = virtiofs_removed;
    virtio_driver_bound(d);
    klog(KLOG_INFO, "virtiofs", "bound: %s: tag %s, %u of %u request queue(s), %u pages a request",
         d->name, v->tag, (unsigned)v->nreq, (unsigned)queues, (unsigned)v->max_pages);
    return 0;
}

/**
 * Mount the device whose tag is the mount's source, as Linux's virtiofs
 * does: one mount at a time, which a bind mount shows elsewhere, over a
 * connection of its own that INIT has answered before the call returns.
 * The type takes no option. -EINVAL for an option or a tag no device has,
 * -EBUSY for a device already mounted, -EIO for one whose queues could not
 * be brought up again, or the connection's error. A device taken away once
 * INIT was answered leaves the mount, ended, as one taken away later does.
 */
static int virtiofs_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags,
                          const char *options)
{
    struct virtiofs *v;
    int rc;

    (void)dev;
    (void)flags;
    if (options && options[0]) {
        return -EINVAL;
    }
    v = mount_begin(mnt->source, &rc);
    if (v) {
        rc = conn_begin(v);
        if (rc != 0) {
            mount_set(v, NULL);
        }
    }
    if (rc == -EINVAL) {
        klog(KLOG_WARN, "virtiofs", "refused: no device has the tag \"%s\"",
             mnt->source ? mnt->source : "");
    }
    if (rc != 0) {
        return rc;
    }
    rc = fuse_mount_conn(mnt, v->fc);
    if (rc != 0) {
        conn_end(v);
    }
    mount_set(v, rc == 0 ? mnt : NULL);
    return rc;
}

/**
 * End a virtiofs mount: FUSE's unmount first, which sends DESTROY and ends
 * the connection, then the device's queues are reset, so that nothing the
 * old connection sent is written later, and brought up again at the next
 * mount. The hold that goes here is the last of a device that has gone.
 */
static void virtiofs_unmount(struct vfs_mount *mnt)
{
    struct virtiofs *v = by_mount(mnt);

    fuse_mount_ops()->unmount(mnt);
    conn_end(v);
    mount_set(v, NULL);
}

/** No option is taken, as fsconfig(2) asks of a type at once. */
static int virtiofs_option(const char *key, const char *value)
{
    (void)key;
    (void)value;
    return -EINVAL;
}

/* The marks are those of the type fuse (fuse/mount.c). */
static const struct vfs_type virtiofs_type = {
    "virtiofs", virtiofs_mount, &virtiofs_ops,   1, VFS_NAMES_ASKED, 0,
    0,          VFS_DIRECT_ANY, virtiofs_option, 1};

/** Register the file system type and the driver, and bind every device
 * virtio-pci found; after fuse_start, whose operations the type takes. */
void virtiofs_start(void)
{
    struct virtio_dev *d;
    int i;

    virtiofs_ops = *fuse_mount_ops();
    virtiofs_ops.unmount = virtiofs_unmount;
    if (vfs_register_type(&virtiofs_type) != 0) {
        klog(KLOG_ERR, "virtiofs", "refused: the file system type was not registered");
        return;
    }
    if (virtio_driver_register(VIRTIO_ID_FS, virtiofs_bind) != 0) {
        klog(KLOG_WARN, "virtiofs", "refused: the driver was not registered");
    }
    for (i = 0; virtio_pci_find(VIRTIO_ID_FS, i, &d) == 0; i++) {
        (void)virtiofs_bind(d);
    }
}
