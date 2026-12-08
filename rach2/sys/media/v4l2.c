/*
 * v4l2.c: the V4L2 core, the /dev/video nodes and their ioctls, as `v4l2.h`
 * describes them.
 *
 * A stub until the V4L2 core's task fills it in: it makes no device.
 */

#include "v4l2.h"

/** Make a video device; the stub makes none and returns NULL. */
struct v4l2_dev *v4l2_register(const struct v4l2_dev_ops *ops, void *priv, const char *name,
                               const char *bus_info, int parent)
{
    (void)ops;
    (void)priv;
    (void)name;
    (void)bus_info;
    (void)parent;
    return 0;
}

/** Take the oldest queued buffer; the stub has none and returns NULL. */
struct v4l2_kbuf *v4l2_buffer_next(struct v4l2_dev *dev)
{
    (void)dev;
    return 0;
}

/** Hand a filled buffer to the dequeue side; the stub does nothing. */
void v4l2_buffer_done(struct v4l2_dev *dev, struct v4l2_kbuf *kbuf, uint32_t bytesused,
                      uint32_t sequence, uint64_t timestamp_ns, int error)
{
    (void)dev;
    (void)kbuf;
    (void)bytesused;
    (void)sequence;
    (void)timestamp_ns;
    (void)error;
}

/** Mark the device gone; the stub does nothing. */
void v4l2_disconnect(struct v4l2_dev *dev)
{
    (void)dev;
}

/** Drop the driver's reference; the stub does nothing. */
void v4l2_put(struct v4l2_dev *dev)
{
    (void)dev;
}
