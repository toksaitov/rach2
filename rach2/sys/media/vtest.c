/*
 * vtest.c: the kernel's test video device, enabled by `rach2.vtest=1`, as
 * `v4l2.h` describes it: YUYV 640x480 at 30 frames a second from a kernel
 * thread, each frame carrying its sequence number in its first pixels, and
 * a file in /sys that unplugs it and plugs it in again.
 */

#include "v4l2.h"

#include "../arch/arch.h"
#include "../cmdline.h"
#include "../fs/synthfs.h"
#include "../fs/sysfs.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../proc/mutex.h"
#include "../proc/process.h"
#include "../proc/wait_queue.h"
#include "../rtc.h"
#include "../timer.h"

#define VTEST_WIDTH  640u
#define VTEST_HEIGHT 480u
#define VTEST_BPL    (VTEST_WIDTH * 2u)
#define VTEST_SIZE   (VTEST_BPL * VTEST_HEIGHT)
/* A frame every 1/30 s, in nanoseconds. */
#define VTEST_PERIOD 33333333
/* The pixels of the first row that carry the sequence, one bit each, the
 * lowest first: luma 235 for a 1 and 16 for a 0, chroma 128. */
#define VTEST_BITS   32u

/*
 * The one test device. `vt_lock` guards `dev`, `streaming`, `busy`,
 * `sequence`, `next_ns` and `gen`; the thread fills a buffer with `busy`
 * set, and `stream_off` and an unplug wait for it to clear, so that once
 * they return the thread holds no buffer. `vt_plug_lock` keeps two writes of
 * `connected` apart, which plug and unplug the device, and the start of the
 * thread, which the streams of two devices could ask for at once, one
 * unplugged and one plugged in after it.
 */
#ifdef RACH2_LOCKDEP
static struct mutex vt_plug_lock = {0, -1, 0, {0}, LOCKDEP_MAP_STATIC("vtest_plug_lock")};
#else
static struct mutex vt_plug_lock = {0, -1, 0, {0}};
#endif
static struct spinlock vt_lock = SPINLOCK_INIT_NAMED("vtest_lock");
static struct {
    struct v4l2_dev *dev;
    int streaming;
    int busy;
    uint32_t gen;      /* changes the thread must see: a start, a stop */
    uint32_t sequence; /* the next frame's, counted from `stream_on` */
    int64_t next_ns;   /* when the next frame is due, monotonic */
    int32_t brightness;
    wait_queue_t wq;
    struct process *thread;
    int dir; /* /sys/devices/platform/vtest.0 */
} vt;

/** Fill `p`, a frame of VTEST_SIZE bytes, for frame `seq`: a pattern that
 * moves by 4 pixels a frame, with the brightness added, and the sequence in
 * the first VTEST_BITS pixels. */
static void vtest_draw(uint8_t *p, uint32_t seq, int32_t brightness)
{
    uint32_t x, y, i;
    int32_t luma;
    uint8_t *row;

    for (y = 0; y < VTEST_HEIGHT; y++) {
        row = p + y * VTEST_BPL;
        for (x = 0; x < VTEST_WIDTH; x++) {
            luma = (int32_t)((x + y + 4u * seq) & 0xffu) + brightness - 128;
            row[2u * x] = (uint8_t)(luma < 16 ? 16 : luma > 235 ? 235 : luma);
            row[2u * x + 1u] = (uint8_t)(x & 1u ? 128u + (y & 0x3fu) : 128u + (x & 0x3fu));
        }
    }
    for (i = 0; i < VTEST_BITS; i++) {
        p[2u * i] = (uint8_t)((seq >> i) & 1u ? 235u : 16u);
        p[2u * i + 1u] = 128u;
    }
}

/* ------------------------------------------------------------------------
 * The driver's answers
 */

/** QUERYCAP: the driver's name and the node's capabilities. */
static int vt_querycap(void *priv, struct v4l2_capability *cap)
{
    (void)priv;
    k_strncpy((char *)cap->driver, "vtest", sizeof(cap->driver) - 1);
    cap->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING | V4L2_CAP_EXT_PIX_FORMAT;
    return 0;
}

/** ENUM_FMT: YUYV, the one format. */
static int vt_enum_fmt(void *priv, struct v4l2_fmtdesc *desc)
{
    (void)priv;
    if (desc->index != 0) {
        return -EINVAL;
    }
    desc->pixelformat = V4L2_PIX_FMT_YUYV;
    return 0;
}

/** The one format, whatever was asked. */
static int vt_try_fmt(void *priv, struct v4l2_pix_format *pix)
{
    (void)priv;
    k_memset(pix, 0, sizeof(*pix));
    pix->width = VTEST_WIDTH;
    pix->height = VTEST_HEIGHT;
    pix->pixelformat = V4L2_PIX_FMT_YUYV;
    pix->field = V4L2_FIELD_NONE;
    pix->bytesperline = VTEST_BPL;
    pix->sizeimage = VTEST_SIZE;
    pix->colorspace = V4L2_COLORSPACE_SRGB;
    return 0;
}

/** ENUM_FRAMESIZES: 640x480, the one size. */
static int vt_enum_framesizes(void *priv, struct v4l2_frmsizeenum *size)
{
    (void)priv;
    if (size->index != 0 || size->pixel_format != V4L2_PIX_FMT_YUYV) {
        return -EINVAL;
    }
    size->type = V4L2_FRMSIZE_TYPE_DISCRETE;
    size->u.discrete.width = VTEST_WIDTH;
    size->u.discrete.height = VTEST_HEIGHT;
    return 0;
}

/** ENUM_FRAMEINTERVALS: 1/30 s, the one interval. */
static int vt_enum_frameintervals(void *priv, struct v4l2_frmivalenum *ival)
{
    (void)priv;
    if (ival->index != 0 || ival->pixel_format != V4L2_PIX_FMT_YUYV || ival->width != VTEST_WIDTH ||
        ival->height != VTEST_HEIGHT) {
        return -EINVAL;
    }
    ival->type = V4L2_FRMIVAL_TYPE_DISCRETE;
    ival->u.discrete.numerator = 1;
    ival->u.discrete.denominator = 30;
    return 0;
}

/** The one rate, 30 frames a second, for G_PARM and S_PARM alike. */
static int vt_parm(void *priv, struct v4l2_streamparm *parm)
{
    (void)priv;
    k_memset(&parm->parm.capture, 0, sizeof(parm->parm.capture));
    parm->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
    parm->parm.capture.timeperframe.numerator = 1;
    parm->parm.capture.timeperframe.denominator = 30;
    return 0;
}

/** Brightness, 0 to 255, the device's one control. */
static int vt_queryctrl(void *priv, struct v4l2_queryctrl *ctrl)
{
    uint32_t id = ctrl->id;

    (void)priv;
    if (id & V4L2_CTRL_FLAG_NEXT_CTRL) {
        if ((id & ~V4L2_CTRL_FLAG_NEXT_CTRL) >= V4L2_CID_BRIGHTNESS) {
            return -EINVAL;
        }
    } else if (id != V4L2_CID_BRIGHTNESS) {
        return -EINVAL;
    }
    k_memset(ctrl, 0, sizeof(*ctrl));
    ctrl->id = V4L2_CID_BRIGHTNESS;
    ctrl->type = V4L2_CTRL_TYPE_INTEGER;
    k_strncpy((char *)ctrl->name, "Brightness", sizeof(ctrl->name) - 1);
    ctrl->minimum = 0;
    ctrl->maximum = 255;
    ctrl->step = 1;
    ctrl->default_value = 128;
    ctrl->flags = V4L2_CTRL_FLAG_SLIDER;
    return 0;
}

/** G_CTRL of the brightness. */
static int vt_g_ctrl(void *priv, struct v4l2_control *ctrl)
{
    (void)priv;
    if (ctrl->id != V4L2_CID_BRIGHTNESS) {
        return -EINVAL;
    }
    ctrl->value = vt.brightness;
    return 0;
}

/** S_CTRL of the brightness, which the core has fitted to its range. */
static int vt_s_ctrl(void *priv, struct v4l2_control *ctrl)
{
    (void)priv;
    if (ctrl->id != V4L2_CID_BRIGHTNESS) {
        return -EINVAL;
    }
    vt.brightness = ctrl->value;
    return 0;
}

/** Whether the thread has let go of its buffer. */
static int vt_idle(void *arg)
{
    uint32_t flags = spin_lock_irqsave(&vt_lock);
    int idle = !vt.busy;

    (void)arg;
    spin_unlock_irqrestore(&vt_lock, flags);
    return idle;
}

/** Stop the frames and wait until the thread holds no buffer. */
static void vt_stop(void)
{
    uint32_t flags = spin_lock_irqsave(&vt_lock);

    vt.streaming = 0;
    vt.gen++;
    spin_unlock_irqrestore(&vt_lock, flags);
    wq_wake_all(&vt.wq);
    (void)wq_wait_event_nointr(&vt.wq, vt_idle, NULL);
}

static void vtest_main(void);

/** Make the thread, once: whether it is there. */
static int vt_thread_made(void)
{
    int made;

    mutex_lock(&vt_plug_lock);
    if (!vt.thread) {
        vt.thread = kthread_create("kvtestd", vtest_main);
        if (!vt.thread) {
            klog(KLOG_ERR, "vtest", "kvtestd: refused: no record or stack for it");
        }
    }
    made = vt.thread != NULL;
    mutex_unlock(&vt_plug_lock);
    return made;
}

/** Start the frames from sequence 0, a period from now, with the thread
 * made at the first start. 0, or -ENOMEM when it could not be. */
static int vt_stream_on(void *priv)
{
    uint32_t flags;

    (void)priv;
    if (!vt_thread_made()) {
        return -ENOMEM;
    }
    flags = spin_lock_irqsave(&vt_lock);
    vt.sequence = 0;
    vt.next_ns = rtc_monotonic_ns() + VTEST_PERIOD;
    vt.streaming = 1;
    vt.gen++;
    spin_unlock_irqrestore(&vt_lock, flags);
    wq_wake_all(&vt.wq);
    return 0;
}

/** Stop the frames; the thread holds no buffer once this returns. */
static int vt_stream_off(void *priv)
{
    (void)priv;
    vt_stop();
    return 0;
}

static const struct v4l2_dev_ops vt_ops = {vt_querycap,
                                           vt_enum_fmt,
                                           vt_try_fmt,
                                           vt_try_fmt,
                                           vt_enum_framesizes,
                                           vt_enum_frameintervals,
                                           vt_parm,
                                           vt_parm,
                                           vt_queryctrl,
                                           vt_g_ctrl,
                                           vt_s_ctrl,
                                           vt_stream_on,
                                           vt_stream_off,
                                           NULL,
                                           NULL};

/* ------------------------------------------------------------------------
 * The thread
 */

/* What the thread waits for: the change count it last saw and the tick its
 * next frame is due at, 0 for none. */
struct vt_wait {
    uint32_t gen;
    uint64_t due;
};

/** Whether the thread has something to do: a start or a stop, or its frame
 * due. */
static int vt_ready(void *arg)
{
    const struct vt_wait *w = arg;
    uint32_t flags = spin_lock_irqsave(&vt_lock);
    int ready = vt.gen != w->gen;

    spin_unlock_irqrestore(&vt_lock, flags);
    return ready || (w->due && tick_count() >= w->due);
}

/** Produce the frame that is due, when one is: take a queued buffer, draw
 * it and hand it back, or drop the frame when none is queued; either way
 * the sequence advances. */
static void vt_frame(void)
{
    struct v4l2_kbuf *kb = NULL;
    struct v4l2_dev *dev;
    uint32_t seq, flags = spin_lock_irqsave(&vt_lock);
    int64_t now = rtc_monotonic_ns();

    if (!vt.streaming || !vt.dev || now < vt.next_ns) {
        spin_unlock_irqrestore(&vt_lock, flags);
        return;
    }
    dev = vt.dev;
    seq = vt.sequence++;
    vt.next_ns += VTEST_PERIOD;
    if (vt.next_ns <= now) {
        vt.next_ns = now + VTEST_PERIOD; /* late: no burst of frames */
    }
    kb = v4l2_buffer_next(dev);
    vt.busy = kb != NULL;
    spin_unlock_irqrestore(&vt_lock, flags);
    if (!kb) {
        return;
    }
    if (kb->capacity >= VTEST_SIZE) {
        vtest_draw(kb->data, seq, vt.brightness);
    }
    v4l2_buffer_done(dev, kb, kb->capacity >= VTEST_SIZE ? VTEST_SIZE : 0, seq,
                     (uint64_t)rtc_monotonic_ns(), kb->capacity < VTEST_SIZE);
    flags = spin_lock_irqsave(&vt_lock);
    vt.busy = 0;
    spin_unlock_irqrestore(&vt_lock, flags);
    wq_wake_all(&vt.wq);
}

/** kvtestd: a frame at each period while streaming, sleeping in an idle
 * wait for its tick, or for a start, between them. */
static void vtest_main(void)
{
    struct vt_wait w;
    uint32_t flags;
    int64_t ahead;

    arch_irq_enable();
    for (;;) {
        vt_frame();
        flags = spin_lock_irqsave(&vt_lock);
        w.gen = vt.gen;
        w.due = 0;
        if (vt.streaming) {
            ahead = vt.next_ns - rtc_monotonic_ns();
            w.due =
                tick_count() + (ahead > 0 ? tick_div64((uint64_t)ahead, TICK_NS, NULL) + 1u : 0u);
        }
        current_proc->wakeup_tick = w.due;
        spin_unlock_irqrestore(&vt_lock, flags);
        (void)wq_wait_event_idle(&vt.wq, vt_ready, &w);
        current_proc->wakeup_tick = 0;
    }
}

/* ------------------------------------------------------------------------
 * Plugging, and /sys/devices/platform/vtest.0
 */

/** The video node's sysfs parent, /sys/devices/platform/vtest.0, for
 * kvideod (`v4l2_register`); `key` is unused. */
static int vt_parent(int key)
{
    (void)key;
    return vt.dir;
}

/** Plug the device in: a new video device. 0, or -ENOMEM. Under
 * `vt_plug_lock`. */
static int vt_plug(void)
{
    struct v4l2_dev *dev;
    uint32_t flags;

    if (vt.dev) {
        return 0;
    }
    vt.brightness = 128;
    dev = v4l2_register(&vt_ops, NULL, "vtest", "platform:vtest", vt_parent, 0);
    if (!dev) {
        return -ENOMEM;
    }
    flags = spin_lock_irqsave(&vt_lock);
    vt.dev = dev;
    spin_unlock_irqrestore(&vt_lock, flags);
    return 0;
}

/** Unplug the device: gone for its open files, its frames stopped, and the
 * driver's reference dropped. Under `vt_plug_lock`. */
static void vt_unplug(void)
{
    struct v4l2_dev *dev = vt.dev;
    uint32_t flags;

    if (!dev) {
        return;
    }
    v4l2_disconnect(dev);
    vt_stop();
    flags = spin_lock_irqsave(&vt_lock);
    vt.dev = NULL;
    spin_unlock_irqrestore(&vt_lock, flags);
    v4l2_put(dev);
}

/** The platform device's `uevent`, and its `connected`, by `arg`: 1 while
 * plugged in, else 0. */
static int32_t vt_show(void *obj, int arg, char *buf, uint32_t cap)
{
    const char *text = arg ? (*(struct v4l2_dev *const volatile *)&vt.dev ? "1\n" : "0\n")
                           : "DRIVER=vtest\nMODALIAS=platform:vtest\n";
    uint32_t len = 0;

    (void)obj;
    for (; text[len]; len++) {
        if (len < cap) {
            buf[len] = text[len];
        }
    }
    return (int32_t)len;
}

/** A write of `connected`: 0 unplugs the device, 1 plugs it in again. */
static int32_t vt_store(void *obj, int arg, const char *buf, uint32_t len)
{
    int32_t rc = 0;

    (void)obj;
    (void)arg;
    if (len == 0 || (len > 1 && buf[1] != '\n') || (buf[0] != '0' && buf[0] != '1')) {
        return -EINVAL;
    }
    mutex_lock(&vt_plug_lock);
    if (buf[0] == '0') {
        vt_unplug();
    } else {
        rc = vt_plug();
    }
    mutex_unlock(&vt_plug_lock);
    return rc < 0 ? rc : (int32_t)len;
}

void vtest_init(void)
{
    static const struct sysfs_attr connected = {
        "connected", 0644u | SYSFS_SHOW_FREE | SYSFS_STORE_FREE, vt_show, vt_store};
    int h;

    if (!kcmdline_param_bool("rach2.vtest", 0)) {
        return;
    }
    wait_queue_init(&vt.wq);
    h = vt.dir = sysfs_add_dir(sysfs_anchor(SYSFS_PLATFORM, 0), "vtest.0");
    if (h > 0) {
        h = sysfs_add_uevent(vt.dir, vt_show, NULL, 0);
    }
    if (h > 0) {
        h = sysfs_add_link(vt.dir, "subsystem", sysfs_anchor(SYSFS_BUS_PLATFORM, 0));
    }
    if (h > 0) {
        h = sysfs_add_attr(vt.dir, &connected, NULL, 1);
    }
    if (h > 0) {
        (void)sysfs_add_link(sysfs_anchor(SYSFS_PLATFORM_LINKS, 0), "vtest.0", vt.dir);
        sysfs_uevent(vt.dir, "add", NULL);
    } else {
        klog(KLOG_WARN, "vtest", "sysfs: error %d", h);
        sysfs_remove(vt.dir);
        vt.dir = 0;
    }
    mutex_lock(&vt_plug_lock);
    h = vt_plug();
    mutex_unlock(&vt_plug_lock);
    if (h < 0) {
        klog(KLOG_WARN, "vtest", "refused: no memory");
        return;
    }
    klog(KLOG_INFO, "vtest", "registered: YUYV %ux%u at 30 fps", VTEST_WIDTH, VTEST_HEIGHT);
}
