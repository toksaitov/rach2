/*
 * virtiofs.c: the virtio file system driver, which binds each device of its
 * type, and the file system type `virtiofs`, which mounts a device by its tag
 * over FUSE's protocol (component.h).
 */

#include "virtiofs.h"

#include "../../component.h"
#include "../fuse/protocol.h"
#include "../vfs.h"
#include "../../klog.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../virtio/virtio.h"

static struct vfs_ops virtiofs_ops;

/** Whether the strings `a` and `b` are the same. */
static int same_text(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** The bound device whose tag is `tag`, or NULL. */
static struct virtiofs *by_tag(const char *tag)
{
    struct virtiofs *v;

    for (v = virtiofs_list; v; v = v->next) {
        if (!v->gone && same_text(v->tag, tag)) {
            return v;
        }
    }
    return NULL;
}

/** The device that `mnt` mounts, or NULL once the device has gone and the
 * mount's record with it. */
static struct virtiofs *by_mount(const struct vfs_mount *mnt)
{
    struct virtiofs *v;

    for (v = virtiofs_list; v && v->mnt != mnt; v = v->next) {
    }
    return v;
}

/** Take `v` off the list and free it: a device that has gone and that no
 * mount uses. */
static void forget_device(struct virtiofs *v)
{
    struct virtiofs **link;

    for (link = &virtiofs_list; *link; link = &(*link)->next) {
        if (*link == v) {
            *link = v->next;
            break;
        }
    }
    kfree(v);
}

/**
 * The transport has taken the device away (`removed` of virtio.h): end the
 * mount's connection, so that every waiting client returns, reset the device
 * and free what it held, and let it go. A mount stays, answering ENOTCONN,
 * until it is unmounted, which frees the record.
 */
static void virtiofs_removed(struct virtio_dev *d)
{
    struct virtiofs *v = d->priv;

    d->removed = NULL;
    v->gone = 1;
    if (v->fc) {
        fuse_conn_abort(v->fc);
    }
    virtiofs_down(v);
    klog(KLOG_INFO, "virtiofs", "removed: %s: tag %s", d->name, v->tag);
    d->priv = NULL;
    virtio_driver_unbind(d);
    virtio_put(d);
    v->dev = NULL;
    if (!v->mnt && !v->mounting) {
        forget_device(v);
    }
}

/**
 * Bind the virtio file system device `d`, as Linux's virtio_fs_probe: read
 * its tag and its count of request queues, of which it takes up to
 * VIRTIOFS_MAX_QUEUES, and bring its queues up. A device without a tag,
 * without a request queue, without interrupts or whose tag another device
 * has is refused. 0 or a negative errno.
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
    v = kzalloc(sizeof(*v));
    if (!v) {
        virtio_driver_unbind(d);
        virtio_put(d);
        return -ENOMEM;
    }
    v->dev = d;
    spin_lock_init(&v->lock, "virtiofs");
    wait_queue_init_named(&v->idle, "virtiofs_idle");
    v->done_tail = &v->done_first;
    virtio_config_read(d, VIRTIOFS_CFG_TAG, v->tag, VIRTIOFS_TAG_MAX);
    virtio_config_read(d, VIRTIOFS_CFG_QUEUES, &queues, sizeof(queues));
    v->nreq = queues < VIRTIOFS_MAX_QUEUES ? queues : VIRTIOFS_MAX_QUEUES;
    rc = !v->tag[0] || !v->nreq ? -EINVAL : by_tag(v->tag) ? -EEXIST : 0;
    if (rc == 0) {
        rc = virtiofs_worker_start();
    }
    if (rc == 0) {
        rc = virtiofs_up(v);
    }
    if (rc != 0) {
        klog(KLOG_WARN, "virtiofs", "refused: %s: tag \"%s\", %u request queue(s): error %d",
             d->name, v->tag, (unsigned)queues, rc);
        kfree(v);
        virtio_driver_unbind(d);
        virtio_put(d);
        return rc;
    }
    d->priv = v;
    d->removed = virtiofs_removed;
    v->next = virtiofs_list;
    virtiofs_list = v;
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
    struct fuse_conn *fc;
    int rc;

    (void)dev;
    (void)flags;
    if (options && options[0]) {
        return -EINVAL;
    }
    v = mnt->source ? by_tag(mnt->source) : NULL;
    if (!v) {
        klog(KLOG_WARN, "virtiofs", "refused: no device has the tag \"%s\"",
             mnt->source ? mnt->source : "");
        return -EINVAL;
    }
    if (v->mnt || v->mounting) {
        return -EBUSY;
    }
    if (!v->up && virtiofs_up(v) != 0) {
        return -EIO;
    }
    fc = fuse_conn_new(virtiofs_kick, v);
    if (!fc) {
        return -ENOMEM;
    }
    fuse_conn_limit_pages(fc, v->max_pages);
    v->fc = fc;
    v->mounting = 1;
    rc = fuse_mount_conn(mnt, fc);
    v->mounting = 0;
    if (rc != 0) {
        virtiofs_down(v);
        v->fc = NULL;
        fuse_conn_put(fc);
        if (v->gone) {
            forget_device(v);
        }
        return rc;
    }
    v->mnt = mnt;
    return 0;
}

/**
 * End a virtiofs mount: FUSE's unmount first, which sends DESTROY and ends
 * the connection, then the device's queues are reset, so that nothing the
 * old connection sent is written later, and brought up again at the next
 * mount. A device that has gone meanwhile is freed here.
 */
static void virtiofs_unmount(struct vfs_mount *mnt)
{
    struct virtiofs *v = by_mount(mnt);

    fuse_mount_ops()->unmount(mnt);
    if (!v) {
        return;
    }
    virtiofs_down(v);
    fuse_conn_put(v->fc);
    v->fc = NULL;
    v->mnt = NULL;
    if (v->gone) {
        forget_device(v);
    }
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
    "virtiofs", virtiofs_mount, &virtiofs_ops,   0, 1, VFS_NAMES_ASKED, 0, 1, 1,
    0,          VFS_DIRECT_ANY, virtiofs_option, 1, 1};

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
