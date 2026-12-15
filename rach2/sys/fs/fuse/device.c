/* /dev/fuse passes complete requests and replies between kernel and daemon. */

#include "device.h"
#include "connection.h"

#include "../devfs.h"
#include "../file.h"
#include "../../lib/kerrno.h"
#include "../../mm/kheap.h"
#include "../../mm/usercopy.h"
#include "../../proc/process.h"
#include "../../proc/wait_queue.h"

#define POLLIN  0x001
#define POLLOUT 0x004
#define POLLERR 0x008

/** A read may proceed when the transport has work or has shut down. */
static int device_readable(void *argument)
{
    return fuse_conn_readable(argument) != 0;
}

/** Read one whole request. Take a transport reference across the user copy,
 * which can sleep while the original request is interrupted or aborted. */
static int32_t device_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct fuse_conn *fc = e->priv;
    const struct fuse_in *in;
    struct fuse_request *r;
    int rc, error;

    for (;;) {
        rc = fuse_dequeue(fc, count, &in, &r);
        if (rc != -EAGAIN || (e->ofd->status_flags & OFD_NONBLOCK)) {
            break;
        }
        rc = wq_wait_event_as(fuse_conn_queue(fc), device_readable, fc, "fuse_dev_do_read");
        if (rc) {
            return rc;
        }
    }
    if (rc < 0) {
        return rc;
    }
    error = copy_to_user(buf, in, (uint32_t)rc) ? -EFAULT : 0;
    fuse_delivered(fc, r, error);
    return error ? error : rc;
}

/** Copy a daemon's complete reply before looking up its identity. A user
 * copy that sleeps keeps no pointer to an outstanding client request. */
static int32_t device_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct fuse_conn *fc = e->priv;
    struct fuse_out *out;
    int rc;

    if (count < sizeof(*out) || count > FUSE_MESSAGE_MAX) {
        return -EINVAL;
    }
    out = kmalloc(count);
    if (!out) {
        return -ENOMEM;
    }
    if (copy_from_user(out, buf, count)) {
        rc = -EFAULT;
    } else {
        rc = fuse_reply(fc, out, out + 1, count - sizeof(*out));
    }
    kfree(out);
    return rc ? rc : (int32_t)count;
}

/** Report queued work, room for replies, or the end of the transport. */
static short device_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    struct fuse_conn *fc = e->priv;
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

/** The last close of an open file description ends its FUSE connection. */
static void device_close(fd_entry_t *e)
{
    struct fuse_conn *fc = e->priv;

    fuse_conn_abort(fc);
    fuse_conn_put(fc);
}

static const struct file_ops device_ops = {device_read,  device_write, device_poll, NULL,
                                           device_close, NULL,         NULL,        0};

/** Allocate a fresh connection for an open file description. */
static int32_t device_open(struct devfs_node *node, struct fd_entry *e, int flags)
{
    (void)node;
    (void)flags;
    e->priv = fuse_conn_new(NULL, NULL);
    return e->priv ? 0 : -ENOMEM;
}

int fuse_device_register(void)
{
    static struct devfs_node node = {"fuse", 10, 229, 0666, &device_ops, device_open, NULL, 0};

    return devfs_node_register(&node);
}

struct fuse_conn *fuse_device_conn(int fd)
{
    fd_entry_t *e = fd_get(current_proc->fds, fd);

    if (!e || e->ops != &device_ops ||
        (e->flags & (FD_FLAG_READ | FD_FLAG_WRITE)) != (FD_FLAG_READ | FD_FLAG_WRITE)) {
        return NULL;
    }
    fuse_conn_get(e->priv);
    return e->priv;
}
