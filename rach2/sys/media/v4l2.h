/*
 * v4l2.h: the V4L2 core, which gives each video capture device its
 * /dev/video node, char major 81, and serves Linux's ioctls on it, and the
 * calls by which a driver, the UVC driver or the test device, feeds it.
 *
 * The core owns the files, the format and the buffer queue; a driver
 * answers the questions only it can (`struct v4l2_dev_ops`) and fills the
 * buffers the core hands it. The ioctls served are those `videodev2.h`
 * numbers, with `V4L2_MEMORY_MMAP`, `mmap`, `poll` and a nonblocking
 * `VIDIOC_DQBUF`; `VIDIOC_EXPBUF` exports a buffer through `../dmabuf/`.
 * The node's sysfs entry, in the `video4linux` class below the driver's
 * parent, has `name`, `index` and `dev`, and add and remove uevents with
 * `MAJOR`, `MINOR` and `DEVNAME`; the node is group `video`, mode 0660.
 */
#ifndef _MEDIA_V4L2_H_
#define _MEDIA_V4L2_H_

#include "../lib/kint.h"
#include "videodev2.h"

/* The video devices' char major, Linux's. */
#define V4L2_MAJOR 81

/* One video device, the core's record. */
struct v4l2_dev;

/*
 * A driver's answers. Each is called in process context, which may sleep,
 * with `priv` the pointer given to `v4l2_register`, one call at a time for
 * a device. A call racing `v4l2_disconnect` can still reach the driver,
 * which checks for removal. Each returns 0 or -errno,
 * which the ioctl returns; an enumeration past its last entry returns
 * -EINVAL.
 *
 * `querycap` fills `driver` and `device_caps`; the core fills `card` and
 * `bus_info` from the registration, `version` and `capabilities`.
 * `try_fmt` makes `pix` the nearest format the device takes, and `s_fmt`
 * does so and makes it the device's; the core answers `VIDIOC_G_FMT` with
 * the last format `s_fmt` set, and before any with what `try_fmt` makes of
 * a zeroed one at the first open. `queryctrl` with
 * `V4L2_CTRL_FLAG_NEXT_CTRL` in `id` answers for the next control after
 * it. `stream_on` starts the device filling buffers, after at least one is
 * queued; `stream_off` stops it, and once it returns the driver takes no
 * buffer (`v4l2_buffer_next`) until the next `stream_on`.
 * `check_menu`, when present, checks an index in the range `queryctrl`
 * returned and returns -EINVAL if the device does not offer it.
 * `release`, when present, frees `priv` after the last device reference
 * goes. It may run in the pump and must not sleep.
 */
struct v4l2_dev_ops {
    int (*querycap)(void *priv, struct v4l2_capability *cap);
    int (*enum_fmt)(void *priv, struct v4l2_fmtdesc *desc);
    int (*try_fmt)(void *priv, struct v4l2_pix_format *pix);
    int (*s_fmt)(void *priv, struct v4l2_pix_format *pix);
    int (*enum_framesizes)(void *priv, struct v4l2_frmsizeenum *size);
    int (*enum_frameintervals)(void *priv, struct v4l2_frmivalenum *interval);
    int (*g_parm)(void *priv, struct v4l2_streamparm *parm);
    int (*s_parm)(void *priv, struct v4l2_streamparm *parm);
    int (*queryctrl)(void *priv, struct v4l2_queryctrl *ctrl);
    int (*g_ctrl)(void *priv, struct v4l2_control *ctrl);
    int (*s_ctrl)(void *priv, struct v4l2_control *ctrl);
    int (*stream_on)(void *priv);
    int (*stream_off)(void *priv);
    int (*check_menu)(void *priv, uint32_t id, int32_t index);
    void (*release)(void *priv);
};

/**
 * Make a video device with the lowest free minor. kvideod, woken, then
 * makes its node in /dev and its sysfs entry below the directory
 * `parent(key)` returns (the USB interface's, or the platform's for the
 * test device), or below /sys/devices/virtual when `parent` is NULL or
 * returns 0 or less, and sends its add uevent. kvideod calls `parent`
 * under the big lock when it publishes the device, not at registration,
 * since a USB device present at boot is attached before kinputd has shown
 * it in /sys.
 *
 * `name` is the card's, as QUERYCAP and the `name` attribute give it, and
 * `bus_info` QUERYCAP's; both are copied. Does not sleep, so a driver may
 * call it from the pump. Returns the device with one reference, the
 * driver's, which `v4l2_put` drops; NULL when no minor or no memory was
 * free. On failure ownership of `priv` stays with the caller.
 */
struct v4l2_dev *v4l2_register(const struct v4l2_dev_ops *ops, void *priv, const char *name,
                               const char *bus_info, int (*parent)(int key), int key);

/** A buffer the driver fills: its index in the queue, its kernel address
 *  and its capacity in bytes. */
struct v4l2_kbuf {
    uint32_t index;
    uint8_t *data;
    uint32_t capacity;
};

/**
 * Take the oldest queued buffer to fill, or NULL when none is queued or the
 * device is not streaming. Callable from the pump with interrupts off.
 * The buffer is the driver's until `v4l2_buffer_done`; a driver with a
 * frame and no buffer drops the frame and still advances its sequence.
 */
struct v4l2_kbuf *v4l2_buffer_next(struct v4l2_dev *dev);

/**
 * Hand a filled buffer to the dequeue side: `bytesused` bytes of a frame
 * numbered `sequence`, taken at `timestamp_ns` of the monotonic clock, with
 * `V4L2_BUF_FLAG_ERROR` when `error` is not zero. Wakes the sleepers in
 * `VIDIOC_DQBUF` and `poll`. Callable from the pump with interrupts off.
 */
void v4l2_buffer_done(struct v4l2_dev *dev, struct v4l2_kbuf *kbuf, uint32_t bytesused,
                      uint32_t sequence, uint64_t timestamp_ns, int error);

/**
 * Mark a live stream failed and wake `VIDIOC_DQBUF` and `poll`. Queueing
 * and dequeueing fail with EIO until STREAMOFF. The driver remains
 * responsible for stopping the transfers and returning any buffer it
 * holds. Callable from the pump with interrupts off.
 */
void v4l2_queue_error(struct v4l2_dev *dev);

/**
 * The device has gone. Callable from the pump; never sleeps.
 *
 * The device is marked gone; its queued and filling buffers return with
 * `V4L2_BUF_FLAG_ERROR`; the sleepers in `VIDIOC_DQBUF` and `poll` wake;
 * every later call on a file still open on it fails with ENODEV; and
 * kvideod, woken, withdraws the node and its sysfs entry, with a remove
 * uevent, and then frees its minor. A driver call already under way can
 * finish with `priv` still valid. A buffer the driver took stays valid
 * until it is handed back or until the device's memory goes.
 */
void v4l2_disconnect(struct v4l2_dev *dev);

/**
 * Drop the driver's reference. The device's memory goes with the last
 * reference, held by the driver, the table or an open file. A buffer's
 * pages are counted by the queue, each mapping and each exported DMA-BUF.
 * They are freed at the last of them, so a mapping or a DMA-BUF
 * outlives the stream and the device. NULL is ignored.
 */
void v4l2_put(struct v4l2_dev *dev);

/**
 * Start kvideod, the worker that publishes and withdraws the video nodes in
 * /dev and /sys, after publishing those registered before it, once kernel
 * threads can run. Called once, as the first process starts.
 */
void v4l2_start(void);

struct process;

/**
 * Start a kernel thread named `name` at `entry`, which never returns, as a
 * video driver's own worker; it begins holding the big lock, as kernel
 * code does. The thread, or NULL, logged, when no record or stack could be
 * had. Process context.
 */
struct process *v4l2_kthread(const char *name, void (*entry)(void));

/**
 * The kernel's test device, `vtest`: on a boot with `rach2.vtest=1`, a
 * video device that produces YUYV 640x480 at 30 fps from a timer, each
 * frame carrying its sequence number in its first pixels. Called once at
 * boot; does nothing without the option.
 */
void vtest_init(void);

#endif
