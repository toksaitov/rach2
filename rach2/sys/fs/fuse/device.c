/* /dev/fuse passes complete requests and replies between kernel and daemon. */

#include "device.h"
#include "fusefs.h"

#include "../devfs.h"
#include "../file.h"
#include "../../ipc/pipe.h"
#include "../../lib/kerrno.h"
#include "../../mm/kheap.h"
#include "../../mm/usercopy.h"
#include "../../proc/process.h"
#include "../../proc/wait_queue.h"
#include "../krffs.h"
#include "../../syscall.h"
#include "../../syscall_internal.h"

#define POLLIN  0x001
#define POLLOUT 0x004
#define POLLERR 0x008

/* FUSE_DEV_IOC_CLONE, _IOR(229, 0, uint32_t): serve the connection of the
 * descriptor whose number the argument holds through this one too. */
#define FUSE_DEV_IOC_CLONE 0x8004e500u

/* FUSE_DEV_IOC_BACKING_OPEN, _IOW(229, 1, struct fuse_backing_map), and
 * FUSE_DEV_IOC_BACKING_CLOSE, _IOW(229, 2, uint32_t): register a backing
 * file for passthrough, and take one out (passthrough.c). */
#define FUSE_DEV_IOC_BACKING_OPEN  0x4010e501u
#define FUSE_DEV_IOC_BACKING_CLOSE 0x4004e502u

/* What one open file description of /dev/fuse serves: its own connection
 * from the open, or another description's after FUSE_DEV_IOC_CLONE. Its
 * duplicates and passed copies share the record, so a clone moves them
 * all. */
struct fuse_dev {
    struct fuse_conn *fc; /* one reference and one device count */
    /* After a clone, the connection of the open, ended and still referenced,
     * since a call or a poll of another thread may be at it; or NULL. */
    struct fuse_conn *before;
};

/** The connection the descriptor `e` of /dev/fuse serves. */
static struct fuse_conn *dev_conn(const fd_entry_t *e)
{
    const struct fuse_dev *d = e->priv;

    return *(struct fuse_conn *const volatile *)&d->fc;
}

/** A read may proceed when the transport has work or has shut down. */
static int device_readable(void *argument)
{
    return fuse_conn_readable(argument) != 0;
}

/** Take the next request of at most `room` bytes for `e`, sleeping for one
 * unless the description is nonblocking. Return its length with the
 * message and request in `*in` and `*r`, as `fuse_dequeue` gives them, and
 * their connection in `*fcp`, or a negative errno. A description that has
 * a request is past FUSE_DEV_IOC_CLONE, so its connection stays. */
static int device_take(fd_entry_t *e, uint32_t room, const struct fuse_in **in,
                       struct fuse_request **r, struct fuse_conn **fcp)
{
    int rc;

    for (;;) {
        *fcp = dev_conn(e);
        rc = fuse_dequeue(*fcp, room, in, r);
        if (rc != -EAGAIN || (e->ofd->status_flags & OFD_NONBLOCK)) {
            return rc;
        }
        rc = wq_wait_event_as(fuse_conn_queue(*fcp), device_readable, *fcp, "fuse_dev_do_read");
        if (rc) {
            return rc;
        }
    }
}

/** Read one whole request. The transport reference that `device_take`
 * returns spans the user copy, which can sleep while the original request
 * is interrupted or aborted. */
static int32_t device_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    const struct fuse_in *in;
    struct fuse_request *r;
    struct fuse_conn *fc;
    int rc = device_take(e, count, &in, &r, &fc);
    int error;

    if (rc < 0) {
        return rc;
    }
    error = copy_to_user(buf, in, (uint32_t)rc) ? -EFAULT : 0;
    fuse_delivered(fc, r, error);
    return error ? error : rc;
}

/** Hand a daemon's complete reply, copied into the kernel, to the
 * connection: the bytes taken or a negative errno. */
static int32_t device_reply(fd_entry_t *e, const struct fuse_out *out, uint32_t count)
{
    int rc = fuse_reply(dev_conn(e), out, out + 1, count - sizeof(*out));

    return rc ? rc : (int32_t)count;
}

/** Copy a daemon's complete reply before looking up its identity. A user
 * copy that sleeps keeps no pointer to an outstanding client request. */
static int32_t device_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct fuse_out *out;
    int32_t rc;

    if (count < sizeof(*out) || count > FUSE_MESSAGE_MAX) {
        return -EINVAL;
    }
    out = kmalloc(count);
    if (!out) {
        return -ENOMEM;
    }
    rc = copy_from_user(out, buf, count) ? -EFAULT : device_reply(e, out, count);
    kfree(out);
    return rc;
}

/** Report queued work, room for replies, or the end of the transport. */
static short device_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    struct fuse_conn *fc = dev_conn(e);
    int ready = fuse_conn_readable(fc);
    short mask;

    if (wq) {
        *wq = fuse_conn_queue(fc);
    }
    if (ready < 0) {
        return POLLERR;
    }
    mask = POLLOUT;
    if (ready > 0) {
        mask |= POLLIN;
    }
    return (short)(mask & events);
}

/** Give up the device count and reference of `fc`. The last device of a
 * connection ends it, as Linux's `fuse_dev_release` does. */
static void device_leave(struct fuse_conn *fc)
{
    if (fuse_conn_device_drop(fc) == 0) {
        fuse_conn_abort(fc);
    }
    fuse_conn_put(fc);
}

/** The last close of an open file description leaves its connection. */
static void device_close(fd_entry_t *e)
{
    struct fuse_dev *d = e->priv;

    device_leave(d->fc);
    if (d->before) {
        fuse_conn_put(d->before);
    }
    kfree(d);
}

/**
 * FUSE_DEV_IOC_CLONE: serve through `e` the connection of the descriptor
 * whose number the caller's word at `arg` holds, as libfuse's clone_fd
 * gives each worker thread a descriptor of its own. The source must be a
 * /dev/fuse descriptor whose connection a mount has started, and `e` one
 * that has served nothing yet, as on Linux. 0, -EFAULT, or -EINVAL. The
 * lock of the connection that `e` had decides between two clones at once.
 */
static int32_t device_clone(fd_entry_t *e, uintptr_t arg)
{
    struct fuse_dev *d = e->priv;
    struct fuse_conn *own = d->fc;
    fd_entry_t *src;
    uint32_t oldfd;
    int32_t rc = -EINVAL;

    if (get_user_u32(&oldfd, arg) != 0) {
        return -EFAULT;
    }
    src = oldfd <= 0x7fffffffu ? fd_get(current_proc->fds, (int)oldfd) : NULL;
    if (!src || !fuse_device_is(src) || fuse_conn_readable(dev_conn(src)) == -EPERM) {
        return -EINVAL;
    }
    fuse_conn_enter(own);
    if (fuse_conn_unused(own)) {
        fuse_conn_get(dev_conn(src));
        fuse_conn_device_add(dev_conn(src));
        d->before = own;
        d->fc = dev_conn(src);
        (void)fuse_conn_device_drop(own);
        fuse_conn_abort(own);
        rc = 0;
    }
    fuse_conn_leave(own);
    return rc;
}

/** FUSE_DEV_IOC_BACKING_OPEN and FUSE_DEV_IOC_BACKING_CLOSE: the backing
 * file's identity or 0, -EFAULT, or `fuse_backing_open`'s and
 * `fuse_backing_close`'s errors. */
static int32_t device_backing(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    struct fuse_backing_map map;
    uint32_t id;

    if (request == FUSE_DEV_IOC_BACKING_CLOSE) {
        if (get_user_u32(&id, arg) != 0) {
            return -EFAULT;
        }
        return fuse_backing_close(dev_conn(e), (int32_t)id);
    }
    if (copy_from_user(&map, (const void __user *)arg, sizeof(map)) != 0) {
        return -EFAULT;
    }
    return fuse_backing_open(dev_conn(e), &map);
}

/** The device's ioctls: FUSE_DEV_IOC_CLONE and the two of passthrough. */
static int32_t device_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    switch (request) {
    case FUSE_DEV_IOC_CLONE:
        return device_clone(e, arg);
    case FUSE_DEV_IOC_BACKING_OPEN:
    case FUSE_DEV_IOC_BACKING_CLOSE:
        return device_backing(e, request, arg);
    default:
        return -ENOTTY;
    }
}

/* The calls run under the connection's own lock, so that a daemon is served
 * beside any other program. */
static const struct file_ops device_ops = {device_read,  device_write, device_poll, device_ioctl,
                                           device_close, NULL,         NULL,        FILE_OPS_ASYNC};

/** Allocate a fresh connection for an open file description. */
static int32_t device_open(struct devfs_node *node, struct fd_entry *e, int flags)
{
    struct fuse_dev *d = kzalloc(sizeof(*d));

    (void)node;
    (void)flags;
    if (!d) {
        return -ENOMEM;
    }
    d->fc = fuse_conn_new(NULL, NULL);
    if (!d->fc) {
        kfree(d);
        return -ENOMEM;
    }
    fuse_conn_device_add(d->fc);
    e->priv = d;
    return 0;
}

int fuse_device_register(void)
{
    static struct devfs_node node = {"fuse", 10, 229, 0666, &device_ops, device_open, NULL, 0};

    return devfs_node_register(&node);
}

int fuse_device_is(const struct fd_entry *e)
{
    return e && e->ops == &device_ops;
}

int fuse_device_unmounted(const struct fd_entry *e)
{
    return fuse_device_is(e) && fuse_conn_readable(dev_conn(e)) == -EPERM;
}

struct fuse_conn *fuse_device_conn(int fd)
{
    return fuse_device_entry_conn(fd_get(current_proc->fds, fd));
}

/** The description's connection is read once, since a clone may give it
 * another meanwhile (`device_clone`); the one before stays until the close. */
struct fuse_conn *fuse_device_entry_conn(const struct fd_entry *e)
{
    struct fuse_conn *fc;

    if (!fuse_device_is(e) ||
        (e->flags & (FD_FLAG_READ | FD_FLAG_WRITE)) != (FD_FLAG_READ | FD_FLAG_WRITE)) {
        return NULL;
    }
    fc = dev_conn(e);
    fuse_conn_get(fc);
    return fc;
}

int32_t fuse_device_writev(struct fd_entry *e, const struct kernel_iovec *iov, int count,
                           uint32_t total)
{
    struct fuse_out *out;
    uint32_t at = 0;
    int32_t rc = 0;
    int i;

    if (total < sizeof(*out) || total > FUSE_MESSAGE_MAX) {
        return -EINVAL;
    }
    out = kmalloc(total);
    if (!out) {
        return -ENOMEM;
    }
    for (i = 0; i < count && rc == 0; i++) {
        if (iov[i].iov_len != 0 &&
            copy_from_user((char *)out + at, (const void __user *)iov[i].iov_base,
                           iov[i].iov_len) != 0) {
            rc = -EFAULT;
        }
        at += (uint32_t)iov[i].iov_len;
    }
    if (rc == 0) {
        rc = device_reply(e, out, total);
    }
    kfree(out);
    return rc;
}

int32_t fuse_device_readv(struct fd_entry *e, const struct kernel_iovec *iov, int count,
                          uint32_t total)
{
    const struct fuse_in *in;
    struct fuse_request *r;
    struct fuse_conn *fc;
    const char *from;
    uint32_t left;
    int rc = device_take(e, total, &in, &r, &fc);
    int error = 0;
    int i;

    if (rc < 0) {
        return rc;
    }
    from = (const char *)in;
    left = (uint32_t)rc;
    for (i = 0; i < count && left && !error; i++) {
        uint32_t n = iov[i].iov_len < left ? (uint32_t)iov[i].iov_len : left;

        if (n && copy_to_user((void __user *)iov[i].iov_base, from, n) != 0) {
            error = -EFAULT;
        }
        from += n;
        left -= n;
    }
    fuse_delivered(fc, r, error);
    return error ? error : rc;
}

int32_t fuse_device_splice_read(struct fd_entry *e, struct fd_entry *out, uint32_t len,
                                int nonblock)
{
    const struct fuse_in *in;
    struct fuse_request *r;
    struct fuse_conn *fc;
    struct pipe_hold hold;
    int32_t room = pipe_splice_hold(out, nonblock, 0, len, &hold), put;
    uint32_t most = len;
    int rc;

    if (room < 0) {
        return room;
    }
    if ((uint32_t)room < most) {
        most = (uint32_t)room;
    }
    rc = device_take(e, most, &in, &r, &fc);
    if (rc < 0) {
        pipe_splice_unhold(out, &hold);
        return rc == -EMSGSIZE && most < len ? -EIO : rc;
    }
    user_window_open((void *)(uintptr_t)in, (uint32_t)rc);
    put = pipe_splice_finish(out, (const char __force __user *)in, (uint32_t)rc, &hold);
    user_window_close();
    fuse_delivered(fc, r, put == rc ? 0 : put < 0 ? put : -EIO);
    return put == rc ? rc : put < 0 ? put : -EIO;
}

int32_t fuse_device_splice_write(struct fd_entry *in, struct fd_entry *e, uint32_t len)
{
    struct fuse_out *out;
    int32_t got, rc = -EINVAL;

    if (len < sizeof(*out) || len > FUSE_MESSAGE_MAX) {
        return -EINVAL;
    }
    out = kmalloc(len);
    if (!out) {
        return -ENOMEM;
    }
    got = pipe_splice_peek(in, (uint8_t *)out, len, 1);
    if (got > 0) {
        if ((uint32_t)got == len) {
            rc = device_reply(e, out, len);
        }
        pipe_splice_consume(in, (uint32_t)got == len ? len : 0);
    }
    kfree(out);
    return rc;
}
