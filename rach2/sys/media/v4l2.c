/*
 * v4l2.c: the V4L2 core, the /dev/video nodes, their ioctls, the buffer
 * queue that the drivers fill, and kvideod, the worker that publishes the
 * nodes in /dev and /sys, as `v4l2.h` describes them.
 */

#include "v4l2.h"

#include "../arch/arch.h"
#include "../dmabuf/dmabuf.h"
#include "../fs/devfs.h"
#include "../fs/fd.h"
#include "../fs/file.h"
#include "../fs/sysfs.h"
#include "../fs/synthfs.h"
#include "../io/poll.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "../mm/pressure.h"
#include "../mm/usercopy.h"
#include "../mm/vm.h"
#include "../proc/mutex.h"
#include "../proc/process.h"
#include "../proc/refusal.h"
#include "../proc/sched.h"
#include "../proc/wait_queue.h"
#include "../syscall.h"
#include "../timer.h"

/*
 * Locking. One spinlock, `v4l2_lock`, taken with interrupts off, guards the
 * table of devices, each device's references, its `gone` mark, its stream
 * state, its buffers and their owner, and each buffer's pages' references,
 * since a driver takes and hands back buffers from the USB pump on any
 * processor. The ioctls, mmap, open and close of one device run one at a
 * time under its sleeping `lock`, Linux's `video_device.lock` and the
 * queue's in one, which is let go while VIDIOC_DQBUF sleeps; a driver's
 * operation is called with that lock held and the spinlock free. A poll and
 * a fault on a mapped buffer take no sleeping lock. kvideod alone publishes
 * and withdraws the nodes, and holds none of these locks meanwhile, since the
 * withdrawal waits for the opens and the reads of attributes under way.
 */

/* The most video devices at once, their minors 0 to 63, and the most
 * buffers of a queue, Linux's VIDEO_MAX_FRAME. */
#define V4L2_DEVICES_MAX 64
#define V4L2_BUFFERS_MAX 32
/* The most controls one VIDIOC_*_EXT_CTRLS names, Linux's
 * V4L2_CID_MAX_CTRLS. */
#define V4L2_CTRLS_MAX   1024

/* The version QUERYCAP gives, the kernel's (UTS_RELEASE) as Linux's
 * KERNEL_VERSION encodes it. */
#define V4L2_VERSION ((6u << 16) | (18u << 8))

/* open(2)'s flags that VIDIOC_EXPBUF takes. */
#define V4L2_O_ACCMODE 3u
#define V4L2_O_RDONLY  0u
#define V4L2_O_CLOEXEC 02000000u

#define V4L2_PAGE 4096u

/* A buffer's state: the program's, queued for the driver, being filled by
 * the driver, or filled and waiting for VIDIOC_DQBUF. */
#define VB_DEQUEUED 0
#define VB_QUEUED   1
#define VB_ACTIVE   2
#define VB_DONE     3

/*
 * A buffer's memory, counted by the queue while the buffer exists, by each
 * mapping, by each exported DMA-BUF and by the driver while it fills it; it
 * goes with the last of them, so a mapping or a DMA-BUF outlives the
 * stream, the queue and the device.
 */
struct v4l2_pages {
    uint32_t refs; /* under v4l2_lock */
    uint8_t *data; /* `count` pages from kalloc_pages */
    uint32_t count;
};

/* One buffer of a queue. `k`, first, is what the driver is given, so that
 * the driver's pointer leads back here. */
struct v4l2_vbuf {
    struct v4l2_kbuf k;
    struct v4l2_pages *pages; /* the queue's reference; NULL for no buffer */
    struct v4l2_pages *held;  /* the driver's reference while it fills, or NULL */
    uint32_t length;          /* bytes, as QUERYBUF's `length` */
    uint32_t offset;          /* what mmap takes, a multiple of a page */
    int state;                /* VB_* */
    uint32_t order;           /* when it was queued, or done, for the FIFOs */
    uint32_t bytesused;
    uint32_t sequence;
    int error;
    uint64_t timestamp_ns;
};

struct v4l2_file;

struct v4l2_dev {
    uint32_t refs; /* the driver's, the table's and each open file's */
    const struct v4l2_dev_ops *ops;
    void *priv;
    char name[32];
    char bus_info[32];
    int (*parent)(int key); /* finds the sysfs directory the node sits below */
    int parent_key;
    int minor;
    int gone;
    wait_queue_t wq; /* DQBUF's and poll's sleepers */
    struct mutex lock;

    /* kvideod's alone. `published` is 1 while the node is in /dev and
     * /sys, -1 when publishing failed, else 0. */
    int published;
    int dir, glue, glue_made, class_link, char_link;
    char path[160];
    char node_name[16];
    struct devfs_node node;

    /* Under `lock`. */
    struct v4l2_pix_format fmt;
    int fmt_valid;
    uint32_t prio_count[V4L2_PRIORITY_RECORD + 1];
    uint32_t next_offset;

    /* Written under both `lock` and v4l2_lock, so read under either. */
    struct v4l2_file *owner; /* the file whose buffers the queue has */
    uint32_t nbufs;

    /* Under v4l2_lock. `streaming` is STREAMON's; `started` that the
     * driver's `stream_on` has been called and takes buffers. */
    int streaming;
    int started;
    int queue_error; /* the driver reported a stream failure */
    uint32_t order;
    struct v4l2_vbuf bufs[V4L2_BUFFERS_MAX];
};

/* An open file of a device. */
struct v4l2_file {
    struct v4l2_dev *dev;
    uint32_t prio;
};

static struct spinlock v4l2_lock = SPINLOCK_INIT_NAMED("v4l2_lock");
static struct v4l2_dev *v4l2_table[V4L2_DEVICES_MAX];
/* Changes kvideod has to make, counted under v4l2_lock, and its queue. */
static uint32_t v4l2_changes;
static wait_queue_t v4l2_change_wq;
static process_t *v4l2_thread;

/** Copy the string `src`, or none when it is NULL, into `dst` of `cap`
 * bytes, padded and ended by NULs. */
static void copy_text(char *dst, const char *src, uint32_t cap)
{
    if (!src) {
        dst[0] = '\0';
        return;
    }
    k_strncpy(dst, src, cap - 1u);
    dst[cap - 1u] = '\0';
}

/* ------------------------------------------------------------------------
 * Pages and references
 */

/** Drop a reference to `p` with v4l2_lock held; the pages go with the
 * last. Never sleeps. */
static void pages_put_locked(struct v4l2_pages *p)
{
    if (p && --p->refs == 0) {
        kfree_pages(p->data, p->count);
        kfree(p);
    }
}

/** Drop a reference to `p`, taking v4l2_lock. */
static void pages_put(struct v4l2_pages *p)
{
    uint32_t flags = spin_lock_irqsave(&v4l2_lock);

    pages_put_locked(p);
    spin_unlock_irqrestore(&v4l2_lock, flags);
}

/** `bytes` of zeroed pages with one reference, or NULL. */
static struct v4l2_pages *pages_new(uint32_t bytes)
{
    struct v4l2_pages *p = kzalloc(sizeof(*p));

    if (!p) {
        return NULL;
    }
    p->count = (bytes + V4L2_PAGE - 1) / V4L2_PAGE;
    p->data = kalloc_pages(p->count, NULL);
    if (!p->data) {
        kfree(p);
        return NULL;
    }
    k_memset(p->data, 0, (size_t)p->count * V4L2_PAGE);
    p->refs = 1;
    return p;
}

/** Free `dev`, whose last reference has gone, with its buffers' pages. */
static void dev_free(struct v4l2_dev *dev)
{
    uint32_t i, flags = spin_lock_irqsave(&v4l2_lock);

    for (i = 0; i < V4L2_BUFFERS_MAX; i++) {
        pages_put_locked(dev->bufs[i].pages);
        pages_put_locked(dev->bufs[i].held);
        dev->bufs[i].pages = NULL;
        dev->bufs[i].held = NULL;
    }
    spin_unlock_irqrestore(&v4l2_lock, flags);
    if (dev->ops->release) {
        dev->ops->release(dev->priv);
    }
    kfree(dev);
}

void v4l2_put(struct v4l2_dev *dev)
{
    uint32_t flags;
    int last;

    if (!dev) {
        return;
    }
    flags = spin_lock_irqsave(&v4l2_lock);
    last = --dev->refs == 0;
    spin_unlock_irqrestore(&v4l2_lock, flags);
    if (last) {
        dev_free(dev);
    }
}

/** Whether `dev` has gone, read under v4l2_lock. */
static int dev_gone(struct v4l2_dev *dev)
{
    uint32_t flags = spin_lock_irqsave(&v4l2_lock);
    int gone = dev->gone;

    spin_unlock_irqrestore(&v4l2_lock, flags);
    return gone;
}

/** Note a change for kvideod and wake it. Any context. */
static void kick_worker(void)
{
    uint32_t flags = spin_lock_irqsave(&v4l2_lock);

    v4l2_changes++;
    spin_unlock_irqrestore(&v4l2_lock, flags);
    wq_wake_all(&v4l2_change_wq);
}

/* ------------------------------------------------------------------------
 * The driver's side
 */

struct v4l2_dev *v4l2_register(const struct v4l2_dev_ops *ops, void *priv, const char *name,
                               const char *bus_info, int (*parent)(int key), int key)
{
    struct v4l2_dev *dev;
    uint32_t i, flags;

    if (!ops) {
        return NULL;
    }
    dev = kzalloc(sizeof(*dev));
    if (!dev) {
        return NULL;
    }
    dev->refs = 2; /* the driver's and the table's */
    dev->ops = ops;
    dev->priv = priv;
    copy_text(dev->name, name, sizeof(dev->name));
    copy_text(dev->bus_info, bus_info, sizeof(dev->bus_info));
    dev->parent = parent;
    dev->parent_key = key;
    wait_queue_init(&dev->wq);
    mutex_init(&dev->lock, "v4l2_dev");
    for (i = 0; i < V4L2_BUFFERS_MAX; i++) {
        dev->bufs[i].k.index = i;
    }
    flags = spin_lock_irqsave(&v4l2_lock);
    for (i = 0; i < V4L2_DEVICES_MAX && v4l2_table[i]; i++) {
    }
    if (i == V4L2_DEVICES_MAX) {
        spin_unlock_irqrestore(&v4l2_lock, flags);
        kfree(dev);
        return NULL;
    }
    dev->minor = (int)i;
    v4l2_table[i] = dev;
    spin_unlock_irqrestore(&v4l2_lock, flags);
    kick_worker();
    return dev;
}

struct v4l2_kbuf *v4l2_buffer_next(struct v4l2_dev *dev)
{
    struct v4l2_vbuf *best = NULL, *vb;
    uint32_t i, flags;

    if (!dev) {
        return NULL;
    }
    flags = spin_lock_irqsave(&v4l2_lock);
    if (!dev->gone && dev->started && !dev->queue_error) {
        for (i = 0; i < dev->nbufs; i++) {
            vb = &dev->bufs[i];
            if (vb->state == VB_QUEUED && !vb->held &&
                (!best || (int32_t)(vb->order - best->order) < 0)) {
                best = vb;
            }
        }
    }
    if (best) {
        best->state = VB_ACTIVE;
        best->held = best->pages;
        best->pages->refs++;
        best->k.data = best->pages->data;
        best->k.capacity = best->length;
    }
    spin_unlock_irqrestore(&v4l2_lock, flags);
    return best ? &best->k : NULL;
}

void v4l2_buffer_done(struct v4l2_dev *dev, struct v4l2_kbuf *kbuf, uint32_t bytesused,
                      uint32_t sequence, uint64_t timestamp_ns, int error)
{
    struct v4l2_vbuf *vb = (struct v4l2_vbuf *)kbuf;
    struct v4l2_pages *held;
    uint32_t flags;
    int wake = 0;

    if (!dev || !kbuf || vb < &dev->bufs[0] || vb >= &dev->bufs[V4L2_BUFFERS_MAX]) {
        return;
    }
    flags = spin_lock_irqsave(&v4l2_lock);
    held = vb->held;
    vb->held = NULL;
    if (held && vb->state == VB_ACTIVE && held == vb->pages) {
        vb->state = VB_DONE;
        vb->bytesused = bytesused < vb->length ? bytesused : vb->length;
        vb->sequence = sequence;
        vb->timestamp_ns = timestamp_ns;
        vb->error = error != 0;
        vb->order = dev->order++;
        wake = 1;
    }
    pages_put_locked(held);
    spin_unlock_irqrestore(&v4l2_lock, flags);
    if (wake) {
        wq_wake(&dev->wq, WQ_DATA);
    }
}

void v4l2_queue_error(struct v4l2_dev *dev)
{
    uint32_t flags = spin_lock_irqsave(&v4l2_lock);

    dev->queue_error = 1;
    spin_unlock_irqrestore(&v4l2_lock, flags);
    wq_wake_all(&dev->wq);
}

void v4l2_disconnect(struct v4l2_dev *dev)
{
    uint32_t i, flags;

    if (!dev) {
        return;
    }
    flags = spin_lock_irqsave(&v4l2_lock);
    if (dev->gone) {
        spin_unlock_irqrestore(&v4l2_lock, flags);
        return;
    }
    dev->gone = 1;
    dev->started = 0;
    for (i = 0; i < dev->nbufs; i++) {
        if (dev->bufs[i].state == VB_QUEUED || dev->bufs[i].state == VB_ACTIVE) {
            dev->bufs[i].state = VB_DONE;
            dev->bufs[i].error = 1;
            dev->bufs[i].bytesused = 0;
            dev->bufs[i].order = dev->order++;
        }
    }
    spin_unlock_irqrestore(&v4l2_lock, flags);
    wq_wake_all(&dev->wq);
    kick_worker();
}

/* ------------------------------------------------------------------------
 * The queue
 */

/** Stop the stream of `dev` and give every buffer back to the program, as
 * STREAMOFF does: the driver's `stream_off` first, unless the device is
 * gone, then every buffer dequeued. Under the device's lock. */
static void queue_stop(struct v4l2_dev *dev)
{
    uint32_t i, flags = spin_lock_irqsave(&v4l2_lock);
    int was = dev->started && !dev->gone;

    dev->started = 0;
    spin_unlock_irqrestore(&v4l2_lock, flags);
    if (was && dev->ops->stream_off) {
        (void)dev->ops->stream_off(dev->priv);
    }
    flags = spin_lock_irqsave(&v4l2_lock);
    for (i = 0; i < dev->nbufs; i++) {
        dev->bufs[i].state = VB_DEQUEUED;
    }
    dev->streaming = 0;
    dev->queue_error = 0;
    spin_unlock_irqrestore(&v4l2_lock, flags);
    wq_wake_all(&dev->wq);
}

/** Free the buffers of `dev`'s queue, whose stream has stopped, which is
 * then nobody's; a mapping or an export keeps its pages. Under the device's
 * lock. */
static void queue_free(struct v4l2_dev *dev)
{
    uint32_t i, flags = spin_lock_irqsave(&v4l2_lock);

    for (i = 0; i < dev->nbufs; i++) {
        pages_put_locked(dev->bufs[i].pages);
        dev->bufs[i].pages = NULL;
        dev->bufs[i].state = VB_DEQUEUED;
    }
    dev->nbufs = 0;
    dev->next_offset = 0;
    dev->owner = NULL;
    spin_unlock_irqrestore(&v4l2_lock, flags);
}

/** Make `f` the owner of `dev`'s queue. Under the device's lock. */
static void queue_own(struct v4l2_dev *dev, struct v4l2_file *f)
{
    uint32_t flags = spin_lock_irqsave(&v4l2_lock);

    dev->owner = f;
    spin_unlock_irqrestore(&v4l2_lock, flags);
}

/** Call the driver's `stream_on` when the stream is on and has a buffer
 * queued but has not started, as vb2 starts a stream at its first queued
 * buffer. 0, or the driver's error, with the stream off again, the
 * buffers the driver took queued again, and DQBUF's and poll's sleepers
 * woken to see the stream off. For want of memory a QBUF, whose buffer is
 * `vb`, NULL for STREAMON, leaves the stream on and that buffer dequeued, as
 * vb2_core_qbuf does, so that it can run again (`v4l2_ioctl`). Under the
 * device's lock. */
static int32_t queue_start(struct v4l2_dev *dev, struct v4l2_vbuf *vb)
{
    uint32_t i, flags = spin_lock_irqsave(&v4l2_lock);
    int queued = 0, again;
    int32_t rc;

    for (i = 0; i < dev->nbufs; i++) {
        queued |= dev->bufs[i].state == VB_QUEUED;
    }
    if (!dev->streaming || dev->started || !queued || dev->gone) {
        spin_unlock_irqrestore(&v4l2_lock, flags);
        return 0;
    }
    dev->started = 1;
    spin_unlock_irqrestore(&v4l2_lock, flags);
    rc = dev->ops->stream_on ? dev->ops->stream_on(dev->priv) : 0;
    if (rc < 0) {
        again = vb && rc == -ENOMEM;
        flags = spin_lock_irqsave(&v4l2_lock);
        dev->started = 0;
        dev->streaming = again;
        for (i = 0; i < dev->nbufs; i++) {
            if (dev->bufs[i].state == VB_ACTIVE || dev->bufs[i].state == VB_DONE) {
                dev->bufs[i].state = VB_QUEUED;
            }
        }
        if (again) {
            vb->state = VB_DEQUEUED;
        }
        spin_unlock_irqrestore(&v4l2_lock, flags);
        if (!again) {
            wq_wake_all(&dev->wq);
        }
    }
    return rc;
}

/** Take the buffers past the first `nbufs` off `dev`'s queue, which a call
 * under way has added and no program has seen; the next is at `next_offset`.
 * Under the device's lock. */
static void queue_cut(struct v4l2_dev *dev, uint32_t nbufs, uint32_t next_offset)
{
    uint32_t flags = spin_lock_irqsave(&v4l2_lock);

    while (dev->nbufs > nbufs) {
        dev->nbufs--;
        pages_put_locked(dev->bufs[dev->nbufs].pages);
        dev->bufs[dev->nbufs].pages = NULL;
    }
    dev->next_offset = next_offset;
    spin_unlock_irqrestore(&v4l2_lock, flags);
}

/** Add up to `count` buffers of `bytes` each to `dev`'s queue: the number
 * added, or -ENOMEM with none. A refusal that reclaim may lift
 * (`call_refused`) leaves none either, so that the call can wait and run
 * again (`v4l2_ioctl`), unless `fewer`, with which the buffers there was
 * memory for stay, as Linux gives fewer once its allocator has reclaimed in
 * vain. Under the device's lock. */
static int32_t queue_add(struct v4l2_dev *dev, uint32_t count, uint32_t bytes, int fewer)
{
    struct v4l2_pages *p;
    struct v4l2_vbuf *vb;
    uint32_t added = 0, flags, had = dev->nbufs, offset = dev->next_offset;

    while (added < count && dev->nbufs < V4L2_BUFFERS_MAX) {
        p = pages_new(bytes);
        if (!p) {
            if (!fewer && current_proc->call_refused) {
                queue_cut(dev, had, offset);
                added = 0;
            }
            break;
        }
        flags = spin_lock_irqsave(&v4l2_lock);
        vb = &dev->bufs[dev->nbufs];
        vb->pages = p;
        vb->length = bytes;
        vb->offset = dev->next_offset;
        vb->state = VB_DEQUEUED;
        vb->bytesused = 0;
        vb->sequence = 0;
        vb->error = 0;
        vb->timestamp_ns = 0;
        vb->k.data = p->data;
        vb->k.capacity = bytes;
        dev->next_offset += p->count * V4L2_PAGE;
        dev->nbufs++;
        spin_unlock_irqrestore(&v4l2_lock, flags);
        added++;
    }
    return added ? (int32_t)added : -ENOMEM;
}

/** Describe buffer `vb` of `dev` in `b`, as QUERYBUF, QBUF and DQBUF
 * answer. Under v4l2_lock. */
static void buffer_fill(const struct v4l2_dev *dev, const struct v4l2_vbuf *vb,
                        struct v4l2_buffer *b)
{
    uint64_t ns;

    k_memset(b, 0, sizeof(*b));
    b->index = (uint32_t)(vb - dev->bufs);
    b->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b->bytesused = vb->bytesused;
    b->flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC | V4L2_BUF_FLAG_TSTAMP_SRC_EOF;
    if (vb->state == VB_QUEUED || vb->state == VB_ACTIVE) {
        b->flags |= V4L2_BUF_FLAG_QUEUED;
    } else if (vb->state == VB_DONE) {
        b->flags |= vb->error ? V4L2_BUF_FLAG_DONE | V4L2_BUF_FLAG_ERROR : V4L2_BUF_FLAG_DONE;
    }
    if (vb->pages && vb->pages->refs > (vb->held == vb->pages ? 2u : 1u)) {
        b->flags |= V4L2_BUF_FLAG_MAPPED;
    }
    b->field = V4L2_FIELD_NONE;
    b->timestamp.tv_sec = (int64_t)tick_div64(vb->timestamp_ns, 1000000000u, &ns);
    b->timestamp.tv_usec = (int64_t)((uint32_t)ns / 1000u);
    b->sequence = vb->sequence;
    b->memory = V4L2_MEMORY_MMAP;
    b->m.offset = vb->offset;
    b->length = vb->length;
}

/* ------------------------------------------------------------------------
 * Priorities, Linux's v4l2_prio_state
 */

/** The highest priority an open file of `dev` holds. */
static uint32_t prio_max(const struct v4l2_dev *dev)
{
    uint32_t p;

    for (p = V4L2_PRIORITY_RECORD; p > V4L2_PRIORITY_BACKGROUND; p--) {
        if (dev->prio_count[p]) {
            return p;
        }
    }
    return V4L2_PRIORITY_BACKGROUND;
}

/** 0 when `f` may change the device, -EBUSY when another file holds a
 * higher priority. */
static int32_t prio_check(const struct v4l2_file *f)
{
    return f->prio >= prio_max(f->dev) ? 0 : -EBUSY;
}

/** 0 when `f` may use the queue: it owns it, or nobody does. */
static int32_t owner_check(const struct v4l2_file *f)
{
    return f->dev->owner && f->dev->owner != f ? -EBUSY : 0;
}

/* ------------------------------------------------------------------------
 * The ioctls
 */

/** The description and flags ENUM_FMT gives a format the driver left
 * undescribed, as Linux's v4l_fill_fmtdesc. */
static void fmtdesc_fill(struct v4l2_fmtdesc *d)
{
    const char *text = NULL;

    if (d->pixelformat == V4L2_PIX_FMT_YUYV) {
        text = "YUYV 4:2:2";
    } else if (d->pixelformat == V4L2_PIX_FMT_NV12) {
        text = "Y/UV 4:2:0";
    } else if (d->pixelformat == V4L2_PIX_FMT_MJPEG) {
        text = "Motion-JPEG";
        d->flags |= V4L2_FMT_FLAG_COMPRESSED;
    }
    if (text && !d->description[0]) {
        copy_text((char *)d->description, text, sizeof(d->description));
    }
}

/** A format's ioctl: G_FMT, S_FMT or TRY_FMT on `fmt`. */
static int32_t do_fmt(struct v4l2_file *f, uint32_t request, struct v4l2_format *fmt)
{
    struct v4l2_dev *dev = f->dev;
    struct v4l2_pix_format pix;
    int32_t rc;

    if (fmt->type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        return -EINVAL;
    }
    if (request == VIDIOC_G_FMT) {
        if (!dev->fmt_valid) {
            return -EINVAL;
        }
        pix = dev->fmt;
    } else {
        pix = fmt->fmt.pix;
        if (request == VIDIOC_S_FMT) {
            if ((rc = prio_check(f)) < 0) {
                return rc;
            }
            if (dev->nbufs || dev->streaming) {
                return -EBUSY;
            }
            rc = dev->ops->s_fmt ? dev->ops->s_fmt(dev->priv, &pix) : -ENOTTY;
            if (rc == 0) {
                dev->fmt = pix;
                dev->fmt_valid = 1;
            }
        } else {
            rc = dev->ops->try_fmt ? dev->ops->try_fmt(dev->priv, &pix) : -ENOTTY;
        }
        if (rc < 0) {
            return rc;
        }
    }
    pix.priv = V4L2_PIX_FMT_PRIV_MAGIC;
    k_memset(&fmt->fmt, 0, sizeof(fmt->fmt));
    fmt->fmt.pix = pix;
    return 0;
}

/** VIDIOC_REQBUFS; `fewer` is `queue_add`'s. */
static int32_t do_reqbufs(struct v4l2_file *f, struct v4l2_requestbuffers *r, int fewer)
{
    struct v4l2_dev *dev = f->dev;
    uint32_t count;
    int32_t rc;

    r->capabilities = V4L2_BUF_CAP_SUPPORTS_MMAP | V4L2_BUF_CAP_SUPPORTS_ORPHANED_BUFS |
                      V4L2_BUF_CAP_SUPPORTS_MAX_NUM_BUFFERS;
    r->flags = 0;
    k_memset(r->reserved, 0, sizeof(r->reserved));
    if (r->type != V4L2_BUF_TYPE_VIDEO_CAPTURE || r->memory != V4L2_MEMORY_MMAP) {
        return -EINVAL;
    }
    if ((rc = prio_check(f)) < 0 || (rc = owner_check(f)) < 0) {
        return rc;
    }
    if (dev->streaming) {
        return -EBUSY;
    }
    queue_free(dev);
    if (r->count == 0) {
        return 0;
    }
    if (!dev->fmt_valid || dev->fmt.sizeimage == 0) {
        return -EINVAL;
    }
    count = r->count < V4L2_BUFFERS_MAX ? r->count : V4L2_BUFFERS_MAX;
    rc = queue_add(dev, count, dev->fmt.sizeimage, fewer);
    if (rc < 0) {
        return rc;
    }
    r->count = (uint32_t)rc;
    queue_own(dev, f);
    return 0;
}

/** VIDIOC_CREATE_BUFS; `fewer` is `queue_add`'s. */
static int32_t do_create_bufs(struct v4l2_file *f, struct v4l2_create_buffers *c, int fewer)
{
    struct v4l2_dev *dev = f->dev;
    uint32_t bytes;
    int32_t rc;

    c->capabilities = V4L2_BUF_CAP_SUPPORTS_MMAP | V4L2_BUF_CAP_SUPPORTS_ORPHANED_BUFS |
                      V4L2_BUF_CAP_SUPPORTS_MAX_NUM_BUFFERS;
    c->max_num_buffers = V4L2_BUFFERS_MAX;
    c->flags = 0;
    k_memset(c->reserved, 0, sizeof(c->reserved));
    if (c->memory != V4L2_MEMORY_MMAP || c->format.type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        return -EINVAL;
    }
    if ((rc = prio_check(f)) < 0 || (rc = owner_check(f)) < 0) {
        return rc;
    }
    c->index = dev->nbufs;
    if (c->count == 0) {
        return 0;
    }
    bytes = c->format.fmt.pix.sizeimage;
    if (!dev->fmt_valid || bytes == 0 || bytes < dev->fmt.sizeimage) {
        return -EINVAL;
    }
    if (dev->nbufs == V4L2_BUFFERS_MAX) {
        return -ENOBUFS;
    }
    rc = queue_add(dev, c->count, bytes, fewer);
    if (rc < 0) {
        return rc;
    }
    c->count = (uint32_t)rc;
    queue_own(dev, f);
    return 0;
}

/** Whether a DQBUF that sleeps on `arg`, a device, has something to
 * answer: a filled buffer, a stream failure, the stream off, or removal. */
static int dqbuf_ready(void *arg)
{
    struct v4l2_dev *dev = arg;
    uint32_t i, flags = spin_lock_irqsave(&v4l2_lock);
    int ready = dev->gone || !dev->streaming || dev->queue_error;

    for (i = 0; !ready && i < dev->nbufs; i++) {
        ready = dev->bufs[i].state == VB_DONE;
    }
    spin_unlock_irqrestore(&v4l2_lock, flags);
    return ready;
}

/** QUERYBUF, QBUF or DQBUF on `b`, in the layout of the caller's time_t.
 * DQBUF lets go of the device's lock while it sleeps. */
static int32_t do_buf(struct v4l2_file *f, uint32_t request, struct v4l2_buffer *b, int nonblock)
{
    struct v4l2_dev *dev = f->dev;
    struct v4l2_vbuf *vb, *best;
    uint32_t i, flags;
    int32_t rc;

    if (b->type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        return -EINVAL;
    }
    if (request == VIDIOC_QUERYBUF) {
        if (b->index >= dev->nbufs) {
            return -EINVAL;
        }
        flags = spin_lock_irqsave(&v4l2_lock);
        buffer_fill(dev, &dev->bufs[b->index], b);
        spin_unlock_irqrestore(&v4l2_lock, flags);
        return 0;
    }
    if ((rc = owner_check(f)) < 0) {
        return rc;
    }
    if (request == VIDIOC_QBUF) {
        if (b->memory != V4L2_MEMORY_MMAP || b->index >= dev->nbufs) {
            return -EINVAL;
        }
        flags = spin_lock_irqsave(&v4l2_lock);
        if (dev->queue_error) {
            spin_unlock_irqrestore(&v4l2_lock, flags);
            return -EIO;
        }
        vb = &dev->bufs[b->index];
        if (vb->state != VB_DEQUEUED || vb->held) {
            spin_unlock_irqrestore(&v4l2_lock, flags);
            return -EINVAL;
        }
        vb->state = VB_QUEUED;
        vb->error = 0;
        vb->bytesused = 0;
        vb->order = dev->order++;
        buffer_fill(dev, vb, b);
        spin_unlock_irqrestore(&v4l2_lock, flags);
        return queue_start(dev, vb);
    }
    if (b->memory != V4L2_MEMORY_MMAP) {
        return -EINVAL;
    }
    for (;;) {
        flags = spin_lock_irqsave(&v4l2_lock);
        if (dev->gone) {
            spin_unlock_irqrestore(&v4l2_lock, flags);
            return -ENODEV;
        }
        if (!dev->streaming) {
            spin_unlock_irqrestore(&v4l2_lock, flags);
            return -EINVAL;
        }
        if (dev->queue_error) {
            spin_unlock_irqrestore(&v4l2_lock, flags);
            return -EIO;
        }
        best = NULL;
        for (i = 0; i < dev->nbufs; i++) {
            vb = &dev->bufs[i];
            if (vb->state == VB_DONE && (!best || (int32_t)(vb->order - best->order) < 0)) {
                best = vb;
            }
        }
        if (best) {
            buffer_fill(dev, best, b); /* DONE, as vb2 fills before dequeuing */
            best->state = VB_DEQUEUED;
            spin_unlock_irqrestore(&v4l2_lock, flags);
            return 0;
        }
        spin_unlock_irqrestore(&v4l2_lock, flags);
        if (nonblock) {
            return -EAGAIN;
        }
        mutex_unlock(&dev->lock);
        rc = wq_wait_event_as(&dev->wq, dqbuf_ready, dev, "__vb2_wait_for_done_vb");
        mutex_lock(&dev->lock);
        if (rc < 0) {
            return -EINTR;
        }
        if ((rc = owner_check(f)) < 0) {
            return rc;
        }
    }
}

/** STREAMON or STREAMOFF of the buffer type at `type`. */
static int32_t do_stream(struct v4l2_file *f, uint32_t request, const int *type)
{
    struct v4l2_dev *dev = f->dev;
    uint32_t flags;
    int32_t rc;

    if (*type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        return -EINVAL;
    }
    if ((rc = prio_check(f)) < 0 || (rc = owner_check(f)) < 0) {
        return rc;
    }
    if (request == VIDIOC_STREAMOFF) {
        queue_stop(dev);
        return 0;
    }
    if (dev->nbufs == 0) {
        return -EINVAL;
    }
    flags = spin_lock_irqsave(&v4l2_lock);
    if (dev->streaming) {
        spin_unlock_irqrestore(&v4l2_lock, flags);
        return 0;
    }
    dev->streaming = 1;
    spin_unlock_irqrestore(&v4l2_lock, flags);
    return queue_start(dev, NULL);
}

/** Give a device importer page `pgoff` of an exported buffer, or 0. */
static uintptr_t export_page(struct dma_buf *buf, uint32_t pgoff)
{
    struct v4l2_pages *p = buf->priv;

    return pgoff < p->count ? paging_virt_to_phys((uintptr_t)p->data + pgoff * V4L2_PAGE) : 0;
}

/** Page `pgoff` of a mapped buffer, a mapping's or an export's mapping's,
 * whose `obj` is the pages or the DMA-BUF. */
static int pages_page(void *obj, uint32_t pgoff, uintptr_t *phys)
{
    struct v4l2_pages *p = obj;

    if (pgoff >= p->count) {
        return -1;
    }
    *phys = paging_virt_to_phys((uintptr_t)p->data + pgoff * V4L2_PAGE);
    return *phys ? 0 : -1;
}

/** Drop the reference a mapping of a buffer held. */
static void pages_map_put(void *obj)
{
    pages_put(obj);
}

static const struct vm_device_ops pages_vm_ops = {pages_page, pages_map_put, NULL, 1, NULL};

/** Page `pgoff` of an exported buffer mapped through its DMA-BUF. */
static int export_vm_page(void *obj, uint32_t pgoff, uintptr_t *phys)
{
    return pages_page(((struct dma_buf *)obj)->priv, pgoff, phys);
}

/** Drop the reference a mapping of a DMA-BUF held. */
static void export_vm_put(void *obj)
{
    dma_buf_put(obj);
}

static const struct vm_device_ops export_vm_ops = {export_vm_page, export_vm_put, NULL, 1, NULL};

/** Map an exported buffer through its DMA-BUF, holding the DMA-BUF. */
static int32_t export_mmap(struct dma_buf *buf, vma_t *vma)
{
    int rc;

    dma_buf_ref(buf);
    rc = vm_device_map(vma, &export_vm_ops, buf, 0);
    if (rc) {
        dma_buf_put(buf);
    }
    return rc;
}

/** Drop the export's reference to the pages at its last reference. */
static void export_release(struct dma_buf *buf)
{
    pages_put(buf->priv);
}

static const struct dma_buf_ops export_ops = {export_mmap, export_release, NULL, export_page};

/** VIDIOC_EXPBUF: a DMA-BUF of the buffer's pages, which hold them. */
static int32_t do_expbuf(struct v4l2_file *f, struct v4l2_exportbuffer *xb)
{
    struct v4l2_dev *dev = f->dev;
    struct v4l2_pages *p;
    struct dma_buf *buf;
    uint32_t flags;
    int32_t rc;

    if (xb->type != V4L2_BUF_TYPE_VIDEO_CAPTURE || xb->plane != 0 ||
        (xb->flags & ~(V4L2_O_CLOEXEC | V4L2_O_ACCMODE))) {
        return -EINVAL;
    }
    if ((rc = owner_check(f)) < 0) {
        return rc;
    }
    if (xb->index >= dev->nbufs) {
        return -EINVAL;
    }
    flags = spin_lock_irqsave(&v4l2_lock);
    p = dev->bufs[xb->index].pages;
    p->refs++;
    spin_unlock_irqrestore(&v4l2_lock, flags);
    buf = dma_buf_export((uint64_t)p->count * V4L2_PAGE, &export_ops, p, NULL);
    if (!buf) {
        pages_put(p);
        return -ENOMEM;
    }
    buf->read_only = (xb->flags & V4L2_O_ACCMODE) == V4L2_O_RDONLY;
    rc = dma_buf_fd(buf, xb->flags & V4L2_O_CLOEXEC);
    dma_buf_put(buf);
    if (rc < 0) {
        return rc;
    }
    xb->fd = rc;
    return 0;
}

/** The names of the standard menus' items, Linux's v4l2_ctrl_get_menu, for
 * QUERYMENU: NULL for a control without one or an item past its end. */
static const char *menu_item(uint32_t id, int32_t index)
{
    static const char *const exposure[] = {"Auto Mode", "Manual Mode", "Shutter Priority Mode",
                                           "Aperture Priority Mode"};
    static const char *const power_line[] = {"Disabled", "50 Hz", "60 Hz", "Auto"};

    if (index < 0 || index > 3) {
        return NULL;
    }
    if (id == V4L2_CID_EXPOSURE_AUTO) {
        return exposure[index];
    }
    if (id == V4L2_CID_POWER_LINE_FREQUENCY) {
        return power_line[index];
    }
    return NULL;
}

/** The control `id` as the driver describes it, into `q`: 0, or -EINVAL
 * for a control it does not have. */
static int32_t ctrl_query(struct v4l2_dev *dev, uint32_t id, struct v4l2_queryctrl *q)
{
    k_memset(q, 0, sizeof(*q));
    q->id = id;
    if (!dev->ops->queryctrl) {
        return -EINVAL;
    }
    return dev->ops->queryctrl(dev->priv, q);
}

/** Check that `index` is in `q`'s menu and that the device offers it. */
static int32_t ctrl_menu_check(struct v4l2_dev *dev, const struct v4l2_queryctrl *q, int64_t index)
{
    if (index < q->minimum || index > q->maximum) {
        return -EINVAL;
    }
    return dev->ops->check_menu ? dev->ops->check_menu(dev->priv, q->id, (int32_t)index) : 0;
}

/** Bring `*value` into the range and step of `q`, as Linux validates a new
 * value: an integer clamped and rounded to its step, a boolean made 0 or
 * 1, a menu's item checked. 0, or -EINVAL for a menu item past its range,
 * -EACCES for a control that cannot be written. */
static int32_t ctrl_fit(struct v4l2_dev *dev, const struct v4l2_queryctrl *q, int32_t *value)
{
    int64_t v = *value, step = q->step > 0 ? q->step : 1;

    if (q->flags & (V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_DISABLED)) {
        return -EACCES;
    }
    if (q->type == V4L2_CTRL_TYPE_BOOLEAN) {
        *value = v != 0;
        return 0;
    }
    if (q->type == V4L2_CTRL_TYPE_MENU || q->type == V4L2_CTRL_TYPE_INTEGER_MENU) {
        return ctrl_menu_check(dev, q, v);
    }
    if (q->type == V4L2_CTRL_TYPE_BUTTON) {
        *value = 0;
        return 0;
    }
    if (v < q->minimum) {
        v = q->minimum;
    }
    if (v > q->maximum) {
        v = q->maximum;
    }
    v = q->minimum +
        (int64_t)(tick_div64((uint64_t)(v - q->minimum + step / 2), (uint64_t)step, NULL) *
                  (uint64_t)step);
    if (v > q->maximum) {
        v -= step;
    }
    *value = (int32_t)v;
    return 0;
}

/** G_CTRL or S_CTRL on `c`. */
static int32_t do_ctrl(struct v4l2_file *f, uint32_t request, struct v4l2_control *c)
{
    struct v4l2_dev *dev = f->dev;
    struct v4l2_queryctrl q;
    int32_t rc;

    if ((rc = ctrl_query(dev, c->id, &q)) < 0) {
        return rc;
    }
    if (request == VIDIOC_G_CTRL) {
        if (q.flags & V4L2_CTRL_FLAG_WRITE_ONLY) {
            return -EACCES;
        }
        return dev->ops->g_ctrl ? dev->ops->g_ctrl(dev->priv, c) : -EINVAL;
    }
    if ((rc = prio_check(f)) < 0 || (rc = ctrl_fit(dev, &q, &c->value)) < 0) {
        return rc;
    }
    return dev->ops->s_ctrl ? dev->ops->s_ctrl(dev->priv, c) : -EACCES;
}

/** QUERY_EXT_CTRL on `x`, from the driver's QUERYCTRL. */
static int32_t do_query_ext(struct v4l2_dev *dev, struct v4l2_query_ext_ctrl *qx)
{
    struct v4l2_queryctrl q;
    uint32_t next = qx->id & (V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND);
    int32_t rc;

    if (next == V4L2_CTRL_FLAG_NEXT_COMPOUND) {
        return -EINVAL; /* no compound controls */
    }
    rc = ctrl_query(dev,
                    (qx->id & ~(V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND)) |
                        (next ? V4L2_CTRL_FLAG_NEXT_CTRL : 0),
                    &q);
    if (rc < 0) {
        return rc;
    }
    k_memset(qx, 0, sizeof(*qx));
    qx->id = q.id;
    qx->type = q.type;
    copy_text(qx->name, (const char *)q.name, sizeof(qx->name));
    qx->minimum = q.minimum;
    qx->maximum = q.maximum;
    qx->step = (uint64_t)(int64_t)q.step;
    qx->default_value = q.default_value;
    qx->flags = q.flags;
    qx->elem_size = 4;
    qx->elems = 1;
    return 0;
}

/** Check control `c` of an EXT_CTRLS call `request` for the values
 * `which` names: a G reads its value, or its default, into `c`, and an S or
 * a TRY fits its value to the control's range. 0, or -EINVAL for a control
 * the device lacks or of another class, -EACCES for one that cannot be read
 * or written that way, or the driver's error. */
static int32_t ext_check(struct v4l2_dev *dev, uint32_t request, uint32_t which,
                         struct v4l2_ext_control *c)
{
    struct v4l2_queryctrl q;
    struct v4l2_control one;
    int32_t rc = ctrl_query(dev, c->id, &q), v;

    if (rc < 0) {
        return rc;
    }
    if (which != V4L2_CTRL_WHICH_CUR_VAL && which != V4L2_CTRL_WHICH_DEF_VAL &&
        V4L2_CTRL_ID2WHICH(c->id) != which) {
        return -EINVAL;
    }
    if (request != VIDIOC_G_EXT_CTRLS) {
        v = c->u.value;
        rc = ctrl_fit(dev, &q, &v);
        c->u.value = v;
        return rc;
    }
    if (q.flags & V4L2_CTRL_FLAG_WRITE_ONLY) {
        return -EACCES;
    }
    if (which == V4L2_CTRL_WHICH_DEF_VAL) {
        c->u.value = q.default_value;
        return 0;
    }
    one.id = c->id;
    one.value = 0;
    rc = dev->ops->g_ctrl ? dev->ops->g_ctrl(dev->priv, &one) : -EINVAL;
    c->u.value = one.value;
    return rc;
}

/** G_EXT_CTRLS, S_EXT_CTRLS or TRY_EXT_CTRLS on `x`, each control read
 * from and written back to the caller's array. */
static int32_t do_ext_ctrls(struct v4l2_file *f, uint32_t request, struct v4l2_ext_controls *xc)
{
    struct v4l2_dev *dev = f->dev;
    struct v4l2_ext_control *c;
    struct v4l2_control one;
    uint32_t i, which = xc->which, bytes;
    int32_t rc = 0;

    if (which == V4L2_CTRL_WHICH_REQUEST_VAL ||
        (which == V4L2_CTRL_WHICH_DEF_VAL && request != VIDIOC_G_EXT_CTRLS)) {
        xc->error_idx = xc->count;
        return -EINVAL;
    }
    if (xc->count == 0) {
        return 0;
    }
    if (xc->count > V4L2_CTRLS_MAX) {
        xc->error_idx = xc->count;
        return -ENOMEM;
    }
    if (request == VIDIOC_S_EXT_CTRLS && (rc = prio_check(f)) < 0) {
        return rc;
    }
    bytes = xc->count * (uint32_t)sizeof(*c);
    c = kmalloc(bytes);
    if (!c) {
        return -ENOMEM;
    }
    if (copy_from_user(c, xc->controls, bytes)) {
        kfree(c);
        return -EFAULT;
    }
    /* Check every control first, so that a set changes none on an error. */
    for (i = 0; i < xc->count; i++) {
        if ((rc = ext_check(dev, request, which, &c[i])) < 0) {
            xc->error_idx = i;
            goto out;
        }
    }
    if (request == VIDIOC_S_EXT_CTRLS) {
        for (i = 0; i < xc->count; i++) {
            one.id = c[i].id;
            one.value = c[i].u.value;
            rc = dev->ops->s_ctrl ? dev->ops->s_ctrl(dev->priv, &one) : -EACCES;
            if (rc < 0) {
                xc->error_idx = i;
                goto out;
            }
            c[i].u.value = one.value;
        }
    }
    if (copy_to_user(xc->controls, c, bytes)) {
        rc = -EFAULT;
    }
out:
    kfree(c);
    return rc;
}

/** QUERYMENU on `m`: the item's name from the standard menus. */
static int32_t do_querymenu(struct v4l2_dev *dev, struct v4l2_querymenu *m)
{
    struct v4l2_queryctrl q;
    const char *name;
    int32_t rc = ctrl_query(dev, m->id, &q);

    if (rc < 0) {
        return rc;
    }
    if (q.type != V4L2_CTRL_TYPE_MENU || !(name = menu_item(m->id, (int32_t)m->index))) {
        return -EINVAL;
    }
    rc = ctrl_menu_check(dev, &q, m->index);
    if (rc < 0) {
        return rc;
    }
    k_memset(&m->u, 0, sizeof(m->u));
    copy_text((char *)m->u.name, name, sizeof(m->u.name));
    m->reserved = 0;
    return 0;
}

/** QUERYCAP into `cap`. */
static int32_t do_querycap(struct v4l2_dev *dev, struct v4l2_capability *cap)
{
    int32_t rc;

    k_memset(cap, 0, sizeof(*cap));
    rc = dev->ops->querycap ? dev->ops->querycap(dev->priv, cap) : 0;
    if (rc < 0) {
        return rc;
    }
    copy_text((char *)cap->card, dev->name, sizeof(cap->card));
    copy_text((char *)cap->bus_info, dev->bus_info, sizeof(cap->bus_info));
    if (!cap->device_caps) {
        cap->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING | V4L2_CAP_EXT_PIX_FORMAT;
    }
    cap->version = V4L2_VERSION;
    cap->capabilities = cap->device_caps | V4L2_CAP_DEVICE_CAPS;
    k_memset(cap->reserved, 0, sizeof(cap->reserved));
    return 0;
}

/** The buffer `t` of a program with a 32-bit time_t as the kernel's. */
static void buf_from32(const struct v4l2_buffer_time32 *t, struct v4l2_buffer *b)
{
    k_memset(b, 0, sizeof(*b));
    b->index = t->index;
    b->type = t->type;
    b->bytesused = t->bytesused;
    b->flags = t->flags;
    b->field = t->field;
    b->timestamp.tv_sec = t->tv_sec;
    b->timestamp.tv_usec = t->tv_usec;
    b->timecode = t->timecode;
    b->sequence = t->sequence;
    b->memory = t->memory;
    b->m.offset = t->m.offset;
    b->length = t->length;
}

/** The kernel's buffer `b` for a program with a 32-bit time_t. */
static void buf_to32(const struct v4l2_buffer *b, struct v4l2_buffer_time32 *t)
{
    k_memset(t, 0, sizeof(*t));
    t->index = b->index;
    t->type = b->type;
    t->bytesused = b->bytesused;
    t->flags = b->flags;
    t->field = b->field;
    t->tv_sec = (int32_t)b->timestamp.tv_sec;
    t->tv_usec = (int32_t)b->timestamp.tv_usec;
    t->timecode = b->timecode;
    t->sequence = b->sequence;
    t->memory = b->memory;
    t->m.offset = b->m.offset;
    t->length = b->length;
}

#if defined(__x86_64__)
/* i386 layouts that differ from the kernel's. The format union starts at
 * offset 4, the timestamp at 20, and pointers and longs take 4 bytes. */
struct v4l2_format32 {
    uint32_t type;
    union {
        struct v4l2_pix_format pix;
        uint8_t raw_data[200];
    } fmt;
};

struct v4l2_create_buffers32 {
    uint32_t index;
    uint32_t count;
    uint32_t memory;
    struct v4l2_format32 format;
    uint32_t capabilities;
    uint32_t flags;
    uint32_t max_num_buffers;
    uint32_t reserved[5];
};

struct v4l2_buffer32 {
    uint32_t index;
    uint32_t type;
    uint32_t bytesused;
    uint32_t flags;
    uint32_t field;
    struct v4l2_timeval timestamp;
    struct v4l2_timecode timecode;
    uint32_t sequence;
    uint32_t memory;
    uint32_t offset;
    uint32_t length;
    uint32_t reserved2;
    int32_t request_fd;
} __attribute__((packed));

struct v4l2_ext_controls32 {
    uint32_t which;
    uint32_t count;
    uint32_t error_idx;
    int32_t request_fd;
    uint32_t reserved[1];
    uint32_t controls;
};

#define V4L2_IOWR_SIZE(request, size) \
    UAPI_IOC(UAPI_IOC_READ | UAPI_IOC_WRITE, 'V', UAPI_IOC_NR(request), (size))
#define VIDIOC_ENUMINPUT32     V4L2_IOWR_SIZE(VIDIOC_ENUMINPUT, 76)
#define VIDIOC_G_FMT32         UAPI_IOWR('V', 4, struct v4l2_format32)
#define VIDIOC_S_FMT32         UAPI_IOWR('V', 5, struct v4l2_format32)
#define VIDIOC_TRY_FMT32       UAPI_IOWR('V', 64, struct v4l2_format32)
#define VIDIOC_CREATE_BUFS32   UAPI_IOWR('V', 92, struct v4l2_create_buffers32)
#define VIDIOC_QUERYBUF32      UAPI_IOWR('V', 9, struct v4l2_buffer32)
#define VIDIOC_QBUF32          UAPI_IOWR('V', 15, struct v4l2_buffer32)
#define VIDIOC_DQBUF32         UAPI_IOWR('V', 17, struct v4l2_buffer32)
#define VIDIOC_G_EXT_CTRLS32   UAPI_IOWR('V', 71, struct v4l2_ext_controls32)
#define VIDIOC_S_EXT_CTRLS32   UAPI_IOWR('V', 72, struct v4l2_ext_controls32)
#define VIDIOC_TRY_EXT_CTRLS32 UAPI_IOWR('V', 73, struct v4l2_ext_controls32)

/** Fill the i386 MMAP buffer `b32` from the native result `b`. */
static void buf_to_compat(const struct v4l2_buffer *b, struct v4l2_buffer32 *b32)
{
    k_memset(b32, 0, sizeof(*b32));
    b32->index = b->index;
    b32->type = b->type;
    b32->bytesused = b->bytesused;
    b32->flags = b->flags;
    b32->field = b->field;
    b32->timestamp = b->timestamp;
    b32->timecode = b->timecode;
    b32->sequence = b->sequence;
    b32->memory = b->memory;
    b32->offset = b->m.offset;
    b32->length = b->length;
}
#endif

/* The kernel's copy of an ioctl's argument. */
union v4l2_arg {
    struct v4l2_capability cap;
    struct v4l2_fmtdesc fmtdesc;
    struct v4l2_format fmt;
    struct v4l2_frmsizeenum size;
    struct v4l2_frmivalenum ival;
    struct v4l2_streamparm parm;
    struct v4l2_input input;
    struct v4l2_queryctrl qctrl;
    struct v4l2_query_ext_ctrl qext;
    struct v4l2_querymenu menu;
    struct v4l2_control ctrl;
    struct v4l2_ext_controls ext;
    struct v4l2_requestbuffers req;
    struct v4l2_create_buffers create;
    struct v4l2_buffer buf;
    struct v4l2_buffer_time32 time32;
#if defined(__x86_64__)
    struct v4l2_format32 format32;
    struct v4l2_create_buffers32 create32;
    struct v4l2_buffer32 buf32;
    struct v4l2_ext_controls32 ext32;
#endif
    struct v4l2_exportbuffer exp;
    int value;
    uint32_t prio;
};

/** The control ioctls of `dispatch`. */
static int32_t dispatch_ctrl(struct v4l2_file *f, uint32_t request, union v4l2_arg *a)
{
    struct v4l2_dev *dev = f->dev;

    switch (request) {
    case VIDIOC_QUERYCTRL: {
        uint32_t id = a->qctrl.id;

        if ((id & (V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND)) ==
            V4L2_CTRL_FLAG_NEXT_COMPOUND) {
            return -EINVAL;
        }
        if (id & V4L2_CTRL_FLAG_NEXT_COMPOUND) {
            id = (id & ~V4L2_CTRL_FLAG_NEXT_COMPOUND) | V4L2_CTRL_FLAG_NEXT_CTRL;
        }
        return ctrl_query(dev, id, &a->qctrl);
    }
    case VIDIOC_QUERY_EXT_CTRL:
        return do_query_ext(dev, &a->qext);
    case VIDIOC_QUERYMENU:
        return do_querymenu(dev, &a->menu);
    case VIDIOC_G_CTRL:
    case VIDIOC_S_CTRL:
        return do_ctrl(f, request, &a->ctrl);
    case VIDIOC_G_EXT_CTRLS:
    case VIDIOC_S_EXT_CTRLS:
    case VIDIOC_TRY_EXT_CTRLS:
        return do_ext_ctrls(f, request, &a->ext);
    default:
        return -ENOTTY;
    }
}

/** The buffer and stream ioctls of `dispatch`; `nonblock` is the file's
 * O_NONBLOCK, for DQBUF, and `fewer` is `queue_add`'s. */
static int32_t dispatch_queue(struct v4l2_file *f, uint32_t request, union v4l2_arg *a,
                              int nonblock, int fewer)
{
    switch (request) {
    case VIDIOC_REQBUFS:
        return do_reqbufs(f, &a->req, fewer);
    case VIDIOC_CREATE_BUFS:
        return do_create_bufs(f, &a->create, fewer);
    case VIDIOC_QUERYBUF:
    case VIDIOC_QBUF:
    case VIDIOC_DQBUF:
        return do_buf(f, request, &a->buf, nonblock);
    case VIDIOC_QUERYBUF_TIME32:
    case VIDIOC_QBUF_TIME32:
    case VIDIOC_DQBUF_TIME32: {
        struct v4l2_buffer b;
        int32_t rc;

        buf_from32(&a->time32, &b);
        rc = do_buf(f,
                    request == VIDIOC_QUERYBUF_TIME32 ? VIDIOC_QUERYBUF
                    : request == VIDIOC_QBUF_TIME32   ? VIDIOC_QBUF
                                                      : VIDIOC_DQBUF,
                    &b, nonblock);
        if (rc == 0) {
            buf_to32(&b, &a->time32);
        }
        return rc;
    }
    case VIDIOC_EXPBUF:
        return do_expbuf(f, &a->exp);
    case VIDIOC_STREAMON:
    case VIDIOC_STREAMOFF:
        return do_stream(f, request, &a->value);
    default:
        return -ENOTTY;
    }
}

/** Serve `request` on `f`'s device with the kernel's copy `a`, under the
 * device's lock, which DQBUF lets go of while it sleeps; `fewer` is
 * `queue_add`'s. */
static int32_t dispatch(struct v4l2_file *f, fd_entry_t *e, uint32_t request, union v4l2_arg *a,
                        int fewer)
{
    struct v4l2_dev *dev = f->dev;
    const struct v4l2_dev_ops *ops = dev->ops;
    int32_t rc;

    switch (request) {
    case VIDIOC_QUERYCAP:
        return do_querycap(dev, &a->cap);
    case VIDIOC_ENUM_FMT:
        if (a->fmtdesc.type != V4L2_BUF_TYPE_VIDEO_CAPTURE || !ops->enum_fmt) {
            return -EINVAL;
        }
        k_memset(a->fmtdesc.description, 0, sizeof(a->fmtdesc.description));
        a->fmtdesc.flags = 0;
        a->fmtdesc.mbus_code = 0;
        k_memset(a->fmtdesc.reserved, 0, sizeof(a->fmtdesc.reserved));
        rc = ops->enum_fmt(dev->priv, &a->fmtdesc);
        if (rc == 0) {
            fmtdesc_fill(&a->fmtdesc);
        }
        return rc;
    case VIDIOC_G_FMT:
    case VIDIOC_S_FMT:
    case VIDIOC_TRY_FMT:
        return do_fmt(f, request, &a->fmt);
    case VIDIOC_ENUM_FRAMESIZES:
        k_memset(&a->size.u, 0, sizeof(a->size.u) + sizeof(a->size.reserved));
        return ops->enum_framesizes ? ops->enum_framesizes(dev->priv, &a->size) : -EINVAL;
    case VIDIOC_ENUM_FRAMEINTERVALS:
        k_memset(&a->ival.u, 0, sizeof(a->ival.u) + sizeof(a->ival.reserved));
        return ops->enum_frameintervals ? ops->enum_frameintervals(dev->priv, &a->ival) : -EINVAL;
    case VIDIOC_G_PARM:
    case VIDIOC_S_PARM:
        if (a->parm.type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
            return -EINVAL;
        }
        if (request == VIDIOC_G_PARM) {
            k_memset(&a->parm.parm, 0, sizeof(a->parm.parm));
            return ops->g_parm ? ops->g_parm(dev->priv, &a->parm) : -ENOTTY;
        }
        if ((rc = prio_check(f)) < 0) {
            return rc;
        }
        a->parm.parm.capture.readbuffers = 0;
        return ops->s_parm ? ops->s_parm(dev->priv, &a->parm) : -ENOTTY;
    case VIDIOC_ENUMINPUT:
        if (a->input.index != 0) {
            return -EINVAL;
        }
        k_memset(&a->input, 0, sizeof(a->input));
        copy_text((char *)a->input.name, "Camera 1", sizeof(a->input.name));
        a->input.type = V4L2_INPUT_TYPE_CAMERA;
        return 0;
    case VIDIOC_G_INPUT:
        a->value = 0;
        return 0;
    case VIDIOC_S_INPUT:
        if ((rc = prio_check(f)) < 0) {
            return rc;
        }
        return a->value == 0 ? 0 : -EINVAL;
    case VIDIOC_QUERYCTRL:
    case VIDIOC_QUERY_EXT_CTRL:
    case VIDIOC_QUERYMENU:
    case VIDIOC_G_CTRL:
    case VIDIOC_S_CTRL:
    case VIDIOC_G_EXT_CTRLS:
    case VIDIOC_S_EXT_CTRLS:
    case VIDIOC_TRY_EXT_CTRLS:
        return dispatch_ctrl(f, request, a);
    case VIDIOC_REQBUFS:
    case VIDIOC_CREATE_BUFS:
    case VIDIOC_QUERYBUF:
    case VIDIOC_QBUF:
    case VIDIOC_DQBUF:
#if !defined(__x86_64__)
    case VIDIOC_QUERYBUF_TIME32:
    case VIDIOC_QBUF_TIME32:
    case VIDIOC_DQBUF_TIME32:
#endif
    case VIDIOC_EXPBUF:
    case VIDIOC_STREAMON:
    case VIDIOC_STREAMOFF:
        return dispatch_queue(f, request, a, (e->ofd->status_flags & OFD_NONBLOCK) != 0, fewer);
    case VIDIOC_G_PRIORITY:
        a->prio = prio_max(dev);
        return 0;
    case VIDIOC_S_PRIORITY:
        if (a->prio < V4L2_PRIORITY_BACKGROUND || a->prio > V4L2_PRIORITY_RECORD) {
            return -EINVAL;
        }
        if ((rc = prio_check(f)) < 0) {
            return rc;
        }
        dev->prio_count[f->prio]--;
        f->prio = a->prio;
        dev->prio_count[f->prio]++;
        return 0;
    default:
        return -ENOTTY;
    }
}

#if defined(__x86_64__)
/** Serve an i386 request under the device's lock. Translate the capture
 * arguments that differ and leave the reply in their i386 layout in `a`.
 * Extended controls set `copy_error` so that error_idx is returned on error.
 * `fewer` is `queue_add`'s. */
static int32_t dispatch_compat(struct v4l2_file *f, fd_entry_t *e, uint32_t request,
                               union v4l2_arg *a, int fewer, int *copy_error)
{
    uint32_t nr = UAPI_IOC_NR(request);
    int nonblock = (e->ofd->status_flags & OFD_NONBLOCK) != 0;
    int32_t rc;

    switch (request) {
    case VIDIOC_ENUMINPUT32:
        /* The members have the same offsets. Only the tail padding differs. */
        return dispatch(f, e, VIDIOC_ENUMINPUT, a, fewer);
    case VIDIOC_G_FMT32:
    case VIDIOC_S_FMT32:
    case VIDIOC_TRY_FMT32: {
        struct v4l2_format fmt;

        fmt.type = a->format32.type;
        fmt.fmt.pix = a->format32.fmt.pix;
        rc = do_fmt(f, UAPI_IOWR('V', nr, struct v4l2_format), &fmt);
        if (rc == 0) {
            k_memcpy(a->format32.fmt.raw_data, fmt.fmt.raw_data, sizeof(fmt.fmt.raw_data));
        }
        return rc;
    }
    case VIDIOC_CREATE_BUFS32: {
        struct v4l2_create_buffers c;

        c.count = a->create32.count;
        c.memory = a->create32.memory;
        c.format.type = a->create32.format.type;
        c.format.fmt.pix = a->create32.format.fmt.pix;
        rc = do_create_bufs(f, &c, fewer);
        if (rc == 0) {
            a->create32.index = c.index;
            a->create32.count = c.count;
            a->create32.capabilities = c.capabilities;
            a->create32.flags = c.flags;
            a->create32.max_num_buffers = c.max_num_buffers;
            k_memset(a->create32.reserved, 0, sizeof(a->create32.reserved));
        }
        return rc;
    }
    case VIDIOC_QUERYBUF32:
    case VIDIOC_QBUF32:
    case VIDIOC_DQBUF32: {
        struct v4l2_buffer b;

        b.index = a->buf32.index;
        b.type = a->buf32.type;
        b.memory = a->buf32.memory;
        rc = do_buf(f, UAPI_IOWR('V', nr, struct v4l2_buffer), &b, nonblock);
        if (rc == 0) {
            buf_to_compat(&b, &a->buf32);
        }
        return rc;
    }
    case VIDIOC_QUERYBUF_TIME32:
    case VIDIOC_QBUF_TIME32:
    case VIDIOC_DQBUF_TIME32:
        return dispatch_queue(f, request, a, nonblock, fewer);
    case VIDIOC_G_EXT_CTRLS32:
    case VIDIOC_S_EXT_CTRLS32:
    case VIDIOC_TRY_EXT_CTRLS32: {
        struct v4l2_ext_controls controls;

        controls.which = a->ext32.which;
        controls.count = a->ext32.count;
        controls.error_idx = a->ext32.error_idx;
        controls.controls = (struct v4l2_ext_control __user *)(uintptr_t)a->ext32.controls;
        rc = do_ext_ctrls(f, UAPI_IOWR('V', nr, struct v4l2_ext_controls), &controls);
        a->ext32.error_idx = controls.error_idx;
        *copy_error = 1;
        return rc;
    }
    default:
        return dispatch(f, e, request, a, fewer);
    }
}
#endif

/** One run of `v4l2_ioctl`: the argument copied in, served under the device's
 * lock, and copied out on success; `fewer` is `queue_add`'s. */
static int32_t ioctl_run(fd_entry_t *e, uint32_t request, uintptr_t arg, int fewer)
{
    struct v4l2_file *f = e->priv;
    union v4l2_arg a;
    uint32_t size = UAPI_IOC_SIZE(request), dir = UAPI_IOC_DIR(request);
    int copy_error = request == VIDIOC_G_EXT_CTRLS || request == VIDIOC_S_EXT_CTRLS ||
                     request == VIDIOC_TRY_EXT_CTRLS;
    int32_t rc;

    if (size > sizeof(a)) {
        return -ENOTTY;
    }
    if (dev_gone(f->dev)) {
        return -ENODEV;
    }
    k_memset(&a, 0, sizeof(a));
    if ((dir & UAPI_IOC_WRITE) && copy_from_user(&a, (const void __user *)arg, size)) {
        return -EFAULT;
    }
    if (mutex_lock_interruptible(&f->dev->lock) < 0) {
        return -EINTR;
    }
    if (dev_gone(f->dev)) {
        rc = -ENODEV;
#if defined(__x86_64__)
    } else if (in_compat_syscall()) {
        rc = dispatch_compat(f, e, request, &a, fewer, &copy_error);
#endif
    } else {
        rc = dispatch(f, e, request, &a, fewer);
    }
    mutex_unlock(&f->dev->lock);
    if (rc >= 0 && (dir & UAPI_IOC_READ) && copy_to_user((void __user *)arg, &a, size)) {
        return -EFAULT;
    }
    if (rc < 0 && copy_error) {
        /* error_idx goes back with the error, as Linux's always_copy. */
        (void)copy_to_user((void __user *)arg, &a, size);
    }
    return rc;
}

/**
 * The ioctls of a video node (`ioctl_run`). ENODEV once the device has gone.
 * One that finds no memory has undone what it did, waits for reclaim with no
 * lock held and runs again, as Linux's allocator reclaims before it fails, for
 * four seconds at most (`mem_ask_again`). It waits here and not where every
 * call does (`syscall_refused_again`), whose wait for a refusal at the reserve
 * has no end, since buffers for more memory than there is are refused at each
 * run: the last run takes the buffers there is room for.
 */
static int32_t v4l2_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    uint64_t since = 0;
    int32_t rc;

    if (!e->priv) {
        return -EBADF;
    }
    if (UAPI_IOC_TYPE(request) != 'V') {
        return -ENOTTY;
    }
    do {
        rc = ioctl_run(e, request, arg, 0);
        call_refused_forget();
        if (rc != -ENOMEM) {
            return rc;
        }
    } while (mem_ask_again(&since));
    rc = ioctl_run(e, request, arg, 1);
    call_refused_forget();
    return rc;
}

/** Map a buffer of the queue: the offset QUERYBUF gave, shared, at most
 * the buffer's pages. The mapping holds the pages. */
static int32_t v4l2_mmap(fd_entry_t *e, struct vma *vma)
{
    struct v4l2_file *f = e->priv;
    struct v4l2_dev *dev;
    struct v4l2_pages *p = NULL;
    uint32_t i, flags, at = 0, len;
    int32_t rc;

    if (!f) {
        return -EBADF;
    }
    dev = f->dev;
    if (vma->type != VM_SHARED) {
        return -EINVAL;
    }
    len = (uint32_t)(vma->end - vma->start);
    mutex_lock(&dev->lock);
    flags = spin_lock_irqsave(&v4l2_lock);
    if (dev->gone) {
        spin_unlock_irqrestore(&v4l2_lock, flags);
        mutex_unlock(&dev->lock);
        return -ENODEV;
    }
    for (i = 0; i < dev->nbufs; i++) {
        if ((uint64_t)dev->bufs[i].offset == (uint64_t)vma->pgoff * V4L2_PAGE) {
            p = dev->bufs[i].pages;
            at = vma->pgoff;
            break;
        }
    }
    if (p && len <= p->count * V4L2_PAGE) {
        p->refs++;
    } else {
        p = NULL;
    }
    spin_unlock_irqrestore(&v4l2_lock, flags);
    mutex_unlock(&dev->lock);
    if (!p) {
        return -EINVAL;
    }
    vma->pgoff -= at;
    rc = vm_device_map(vma, &pages_vm_ops, p, 0);
    if (rc) {
        vma->pgoff += at;
        pages_put(p);
    }
    return rc;
}

/** Poll a video node: readable when a filled buffer waits, an error when
 * the stream is off, the queue is another file's or empty, and an error
 * and a hangup once the device has gone. */
static short v4l2_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    struct v4l2_file *f = e->priv;
    struct v4l2_dev *dev;
    uint32_t i, flags;
    short res = 0;
    int pending = 0, done = 0;

    if (!f) {
        *wq = NULL;
        return POLLERR;
    }
    dev = f->dev;
    *wq = &dev->wq;
    flags = spin_lock_irqsave(&v4l2_lock);
    if (dev->gone) {
        res = POLLERR | POLLHUP | POLLPRI;
    } else if ((dev->owner && dev->owner != f) || !dev->streaming || dev->queue_error) {
        res = POLLERR;
    } else {
        for (i = 0; i < dev->nbufs; i++) {
            pending |= dev->bufs[i].state != VB_DEQUEUED;
            done |= dev->bufs[i].state == VB_DONE;
        }
        res = !pending ? POLLERR : done ? (short)(events & (POLLIN | POLLRDNORM)) : 0;
    }
    spin_unlock_irqrestore(&v4l2_lock, flags);
    return res;
}

/** The last close of an open file: its queue's stream stopped and its
 * buffers freed when it owns them, and its reference dropped. */
static void v4l2_close(fd_entry_t *e)
{
    struct v4l2_file *f = e->priv;
    struct v4l2_dev *dev;

    if (!f) {
        return;
    }
    dev = f->dev;
    mutex_lock(&dev->lock);
    if (dev->owner == f) {
        queue_stop(dev);
        queue_free(dev);
    }
    dev->prio_count[f->prio]--;
    mutex_unlock(&dev->lock);
    e->priv = NULL;
    kfree(f);
    v4l2_put(dev);
}

static const struct file_ops v4l2_fops = {NULL,       NULL,      v4l2_poll, v4l2_ioctl,
                                          v4l2_close, v4l2_mmap, NULL,      0};

/** Open a video node: a file with the device's reference and the default
 * priority; the device's format, at its first open, the driver's answer
 * to TRY_FMT of a zeroed one. ENODEV once the device has gone. kvideod's
 * withdrawal of the node waits for the call (`devfs_node_unregister`), so the
 * table's reference holds the device until the file has its own. */
static int32_t v4l2_open(struct devfs_node *node, struct fd_entry *e, int flags)
{
    struct v4l2_dev *dev = node->priv;
    struct v4l2_file *f;
    struct v4l2_pix_format pix;
    uint32_t irq;

    (void)flags;
    irq = spin_lock_irqsave(&v4l2_lock);
    if (dev->gone) {
        spin_unlock_irqrestore(&v4l2_lock, irq);
        return -ENODEV;
    }
    dev->refs++;
    spin_unlock_irqrestore(&v4l2_lock, irq);
    f = kzalloc(sizeof(*f));
    if (!f) {
        v4l2_put(dev);
        return -ENOMEM;
    }
    f->dev = dev;
    f->prio = V4L2_PRIORITY_DEFAULT;
    mutex_lock(&dev->lock);
    dev->prio_count[f->prio]++;
    if (!dev->fmt_valid && !dev_gone(dev) && dev->ops->try_fmt) {
        k_memset(&pix, 0, sizeof(pix));
        if (dev->ops->try_fmt(dev->priv, &pix) == 0) {
            pix.priv = V4L2_PIX_FMT_PRIV_MAGIC;
            dev->fmt = pix;
            dev->fmt_valid = 1;
        }
    }
    mutex_unlock(&dev->lock);
    e->priv = f;
    return 0;
}

/* ------------------------------------------------------------------------
 * /dev and /sys, kvideod's
 */

/** Append `s` to the text `buf` of `cap` bytes at `*len`, counting what
 * does not fit. */
static void text_add(char *buf, uint32_t cap, uint32_t *len, const char *s)
{
    for (; *s; s++, (*len)++) {
        if (*len < cap) {
            buf[*len] = *s;
        }
    }
}

/** Append the decimal `n`, as `text_add` does. */
static void text_num(char *buf, uint32_t cap, uint32_t *len, uint32_t n)
{
    char d[12];
    int i = 11;

    d[i] = '\0';
    do {
        d[--i] = (char)('0' + n % 10u);
        n /= 10u;
    } while (n);
    text_add(buf, cap, len, d + i);
}

/** The video node's attributes and its `uevent`, by `arg`: 0 `name`, 1
 * `index`, 2 `dev`, 3 the uevent's variables. */
static int32_t show_video(void *obj, int arg, char *buf, uint32_t cap)
{
    const struct v4l2_dev *dev = obj;
    uint32_t len = 0;

    if (arg == 0) {
        text_add(buf, cap, &len, dev->name);
        text_add(buf, cap, &len, "\n");
    } else if (arg == 1) {
        text_add(buf, cap, &len, "0\n");
    } else if (arg == 2) {
        text_num(buf, cap, &len, V4L2_MAJOR);
        text_add(buf, cap, &len, ":");
        text_num(buf, cap, &len, (uint32_t)dev->minor);
        text_add(buf, cap, &len, "\n");
    } else {
        text_add(buf, cap, &len, "MAJOR=");
        text_num(buf, cap, &len, V4L2_MAJOR);
        text_add(buf, cap, &len, "\nMINOR=");
        text_num(buf, cap, &len, (uint32_t)dev->minor);
        text_add(buf, cap, &len, "\nDEVNAME=");
        text_add(buf, cap, &len, dev->node_name);
        text_add(buf, cap, &len, "\n");
    }
    return (int32_t)len;
}

/** Send the uevent `action` of `dev` by the path and the variables kept in
 * it, whole even when the parent takes the directory away meanwhile. */
static void uevent_send(struct v4l2_dev *dev, const char *action)
{
    char vars[64];
    uint32_t len = (uint32_t)show_video(dev, 3, vars, sizeof(vars));

    (void)sysfs_uevent_path(dev->path, "video4linux", action, NULL, vars,
                            len < sizeof(vars) ? len : sizeof(vars));
}

/** Publish `dev`: /sys/class/video4linux/videoN below its parent, or below
 * /sys/devices/virtual/video4linux for none, with `name`, `index`, `dev`,
 * `uevent` and the `subsystem` and `device` links, its links in
 * /sys/class/video4linux and /sys/dev/char, its node in /dev, and its add
 * uevent. 0, or -errno with nothing left, -ENOENT when the parent goes
 * meanwhile. */
static int publish(struct v4l2_dev *dev)
{
    static const struct sysfs_attr attrs[] = {
        {"name", 0444u, show_video, NULL},
        {"index", 0444u, show_video, NULL},
        {"dev", 0444u, show_video, NULL},
    };
    char link[16];
    uint32_t len = 0, i;
    int cls, parent = dev->parent ? dev->parent(dev->parent_key) : 0, h;
    int kind = parent > 0 ? sysfs_node_kind(parent) : 0;

    text_add(dev->node_name, sizeof(dev->node_name), &len, "video");
    text_num(dev->node_name, sizeof(dev->node_name), &len, (uint32_t)dev->minor);
    dev->node_name[len < sizeof(dev->node_name) ? len : sizeof(dev->node_name) - 1] = '\0';
    cls = sysfs_dir_at(sysfs_anchor(SYSFS_CLASS, 0), "video4linux");
    if (cls < 0) {
        return cls;
    }
    if (kind != SYSFS_NODE_DIR && kind != SYSFS_NODE_ANCHOR) {
        parent = sysfs_dir_at(sysfs_anchor(SYSFS_DEVICES, 0), "virtual");
        if (parent < 0) {
            return parent;
        }
        kind = 0;
    }
    dev->glue_made = sysfs_node_child(parent, "video4linux", 11) <= 0;
    dev->glue = sysfs_dir_at(parent, "video4linux");
    if (dev->glue < 0) {
        return dev->glue;
    }
    h = dev->dir = sysfs_add_dir(dev->glue, dev->node_name);
    for (i = 0; h > 0 && i < sizeof(attrs) / sizeof(attrs[0]); i++) {
        h = sysfs_add_attr(dev->dir, &attrs[i], dev, (int)i);
    }
    if (h > 0) {
        h = sysfs_add_uevent(dev->dir, show_video, dev, 3);
    }
    if (h > 0) {
        h = sysfs_add_link(dev->dir, "subsystem", cls);
    }
    if (h > 0 && kind) {
        h = sysfs_add_link(dev->dir, "device", parent);
    }
    if (h > 0) {
        h = dev->class_link = sysfs_add_link(cls, dev->node_name, dev->dir);
    }
    if (h > 0) {
        len = 0;
        text_num(link, sizeof(link), &len, V4L2_MAJOR);
        text_add(link, sizeof(link), &len, ":");
        text_num(link, sizeof(link), &len, (uint32_t)dev->minor);
        link[len] = '\0';
        h = dev->char_link = sysfs_add_link(sysfs_anchor(SYSFS_DEV_CHAR, 0), link, dev->dir);
    }
    if (h > 0) {
        sysfs_node_path(dev->dir, dev->path, sizeof(dev->path));
        h = dev->path[4] ? h : -ENOENT; /* "/sys" alone for one that is gone */
    }
    if (h > 0) {
        dev->node.name = dev->node_name;
        dev->node.major = V4L2_MAJOR;
        dev->node.minor = (uint16_t)dev->minor;
        dev->node.mode = 0600u;
        dev->node.ops = &v4l2_fops;
        dev->node.open = v4l2_open;
        dev->node.priv = dev;
        dev->node.alias = 0;
        h = devfs_node_register(&dev->node);
        h = h < 0 ? h : 1;
    }
    if (h < 0) {
        sysfs_remove(dev->char_link);
        sysfs_remove(dev->class_link);
        sysfs_remove(dev->dir);
        if (dev->glue_made) {
            sysfs_remove(dev->glue);
        }
        return h;
    }
    uevent_send(dev, "add");
    return 0;
}

/** Withdraw what `publish` made, with the remove uevent, whether or not the
 * parent took the directory away first. */
static void unpublish(struct v4l2_dev *dev)
{
    devfs_node_unregister(&dev->node);
    uevent_send(dev, "remove");
    sysfs_remove(dev->char_link);
    sysfs_remove(dev->class_link);
    sysfs_remove(dev->dir);
    if (sysfs_node_kind(dev->glue) == SYSFS_NODE_DIR && sysfs_node_count(dev->glue) == 0) {
        sysfs_remove(dev->glue);
    }
}

/** Bring /dev and /sys into line with the devices: publish each new one,
 * withdraw each gone one, and drop the table's reference to it, which
 * frees its minor. */
static void v4l2_sync(void)
{
    struct v4l2_dev *dev;
    uint32_t i, flags;
    int gone, rc;

    for (i = 0; i < V4L2_DEVICES_MAX; i++) {
        flags = spin_lock_irqsave(&v4l2_lock);
        dev = v4l2_table[i];
        gone = dev ? dev->gone : 0;
        spin_unlock_irqrestore(&v4l2_lock, flags);
        if (!dev) {
            continue;
        }
        if (!gone && dev->published == 0) {
            rc = publish(dev);
            dev->published = rc < 0 ? -1 : 1;
            if (rc < 0) {
                klog(KLOG_WARN, "v4l2", "publish: video%d: error %d", (int)i, (int)rc);
            } else {
                klog(KLOG_INFO, "v4l2", "registered: video%d: %s", (int)i, dev->name);
            }
            gone = dev_gone(dev);
        }
        if (!gone) {
            continue;
        }
        if (dev->published == 1) {
            unpublish(dev);
            klog(KLOG_INFO, "v4l2", "removed: video%d", (int)i);
        }
        dev->published = 0;
        flags = spin_lock_irqsave(&v4l2_lock);
        v4l2_table[i] = NULL;
        spin_unlock_irqrestore(&v4l2_lock, flags);
        v4l2_put(dev);
    }
}

/** Read kvideod's count of changes. */
static uint32_t changes_now(void)
{
    uint32_t flags = spin_lock_irqsave(&v4l2_lock), n = v4l2_changes;

    spin_unlock_irqrestore(&v4l2_lock, flags);
    return n;
}

/** Whether the count of changes is no longer the one at `arg`. */
static int changed(void *arg)
{
    return changes_now() != *(const uint32_t *)arg;
}

/** kvideod: sync /dev and /sys with the devices, then sleep in an idle wait
 * until one comes or goes. The count is read before each sync, so a change
 * during one brings another. */
static void v4l2_main(void)
{
    uint32_t seen;

    arch_irq_enable();
    for (;;) {
        seen = changes_now();
        v4l2_sync();
        sched_service_point();
        (void)wq_wait_event_idle(&v4l2_change_wq, changed, &seen);
    }
}

void v4l2_start(void)
{
    if (v4l2_thread) {
        return;
    }
    v4l2_sync();
    v4l2_thread = kthread_create("kvideod", v4l2_main);
    if (!v4l2_thread) {
        klog(KLOG_ERR, "v4l2", "kvideod: refused: no record or stack for it");
    }
}
