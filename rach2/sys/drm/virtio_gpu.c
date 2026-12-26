/*
 * virtio_gpu.c: the virtio GPU display and command transport, Linux 6.12's
 * virtio_gpu:
 * fenced commands on its control and cursor queues, 2D resources over
 * shmem buffer objects, a CRTC with a primary and a cursor plane and a
 * virtual connector for each scanout, modes from the device's EDID, display
 * changes as hotplug, and the render node with virgl contexts and buffers.
 */

#include "virtio_gpu.h"
#include "../dmabuf/dmabuf.h"
#ifdef RACH2_VGPU_PROFILE
#include "../fs/debugfs.h"
#include "../virtio/vgpushm.h"
#endif

#include "../arch/arch.h"
#include "../cmdline.h"
#include "../klog.h"
#include "../lib/kdef.h"
#include "../lib/kerrno.h"
#include "../lib/kirq.h"
#include "../lib/ksignal.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../mm/usercopy.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/tgroup.h"
#include "../rtc.h"
#include "../timer.h"
#include "../udelay.h"

/* Linux's bounds of a scanout's size, and the size it gives the first
 * scanout until the device answers (virtgpu_display.c). */
#define XRES_MIN 32
#define YRES_MIN 32
#define XRES_DEF 1024
#define YRES_DEF 768
#define XRES_MAX 8192
#define YRES_MAX 8192

/* How long an answer is waited for, Linux's five seconds for the displays
 * at probe, here for every command a caller waits on but MAP_BLOB, which
 * Linux waits on without a bound; the step between two
 * polls of a queue while a waiter sleeps; and the step of a waiter that
 * cannot sleep, before the scheduler runs. */
#define VGPU_WAIT_NS 5000000000ll
#define VGPU_NEVER   0x7fffffffffffffffll /* the deadline of a wait without one */
#define VGPU_POLL_NS 10000000ll
#define VGPU_SPIN_US 100u

/* The DMA pages the commands started and not yet freed may hold before a
 * sender that may sleep waits for answers (`vgpu_room`): twice the 128
 * entries of QEMU's control queue, so that the queue stays full while the
 * reaper frees what the device answered. Each command holds pages of the
 * DMA pool, which is HARD_MEMORY_LIMIT's 64 MiB, until it is freed; Linux's
 * sender sleeps while the queue has no room (virtio_gpu_queue_ctrl_sgs,
 * virtgpu_vq.c:338-355 in 6.12.115), which bounds its commands the same way. */
#define VGPU_HELD_MAX 256u

/* VIRTGPU_WAIT's bound, Linux's 15 seconds. */
#define VGPU_IOCTL_WAIT_NS 15000000000ll

/* The PCI class of a VGA controller, which virtio-vga has. */
#define PCI_CLASS_DISPLAY 0x03
#define PCI_SUBCLASS_VGA  0x00

#define VGPU_DEVICES 4

/* The devices bound, which the worker serves, from their registration to
 * the end of their unplug, under `vgpu_table_lock`, which is taken before a
 * device's lock. A device in the table has a reference left. */
static struct virtio_gpu_device *vgpu_devices[VGPU_DEVICES];
static struct spinlock vgpu_table_lock = SPINLOCK_INIT_NAMED("virtio_gpu_table");

/* The worker, which rereads the displays after a configuration interrupt
 * and sends the hotplug; made at the first open of a node, once init has
 * its pid. Every wait of the driver is on `vgpu_wake`. */
static process_t *vgpu_thread;
static wait_queue_t vgpu_wake;
static int vgpu_wake_ready;

/** The device of `dev`, in which it is embedded. */
#define to_vg(dev) \
    ((struct virtio_gpu_device *)(void *)((char *)(dev) - offsetof(struct virtio_gpu_device, drm)))

/** The output a CRTC, plane or connector belongs to. */
#define output_of(p, member) \
    ((struct virtio_gpu_output *)(void *)((char *)(p) - offsetof(struct virtio_gpu_output, member)))

static const struct drm_gem_object_funcs vgpu_obj_funcs;

/** The virtio-gpu object `obj` is, of shmem pages or of host memory alone,
 * or NULL for one of another kind, such as an import through the shmem
 * helper. */
struct virtio_gpu_object *vgpu_bo(struct drm_gem_object *obj)
{
    return obj && (obj->funcs == &vgpu_obj_funcs || obj->funcs == &vgpu_host_funcs)
               ? (struct virtio_gpu_object *)obj
               : NULL;
}

/** Return the driver record embedded around dev; dev belongs to this driver. */
struct virtio_gpu_device *vgpu_device(struct drm_device *dev)
{
    return to_vg(dev);
}

/* ------------------------------------------------------------------------
 * Uses of the device, and passes
 */

/** Wake every sleeper of the driver, the worker among them. Any context. */
static void wake_all(void)
{
    if (vgpu_wake_ready) {
        wq_wake_all(&vgpu_wake);
    }
}

int vgpu_enter(struct virtio_gpu_device *vg)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    int in = !vg->dead;

    vg->users += (uint32_t)in;
    spin_unlock_irqrestore(&vg->lock, flags);
    return in;
}

void vgpu_exit(struct virtio_gpu_device *vg)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    int last = --vg->users == 0 && vg->dead;

    spin_unlock_irqrestore(&vg->lock, flags);
    if (last) {
        wake_all();
    }
}

int vgpu_chain_fits(struct virtio_gpu_cmd *cmd)
{
    int fits;

    if (!vgpu_enter(cmd->vg)) {
        return -ENODEV;
    }
    fits = virtqueue_chain_fits(cmd->vq, cmd->segments, cmd->nout, cmd->nin);
    vgpu_exit(cmd->vg);
    return fits;
}

int32_t vgpu_queue_bounds(struct virtio_gpu_cmd *cmd, uint32_t *chain, uint32_t *bytes)
{
    if (!vgpu_enter(cmd->vg)) {
        return -ENODEV;
    }
    *chain = cmd->vq->max_chain;
    *bytes = cmd->vq->max_bytes;
    vgpu_exit(cmd->vg);
    return 0;
}

/** Begin the calling thread's pass of `kind` over `vg`'s work, in `pass`,
 * which stays on its stack until `pass_end`. */
static void pass_begin(struct virtio_gpu_device *vg, struct vgpu_pass *pass, int kind)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock);

    pass->who = current_proc;
    pass->kind = kind;
    pass->next = vg->passes;
    vg->passes = pass;
    spin_unlock_irqrestore(&vg->lock, flags);
}

/** End a pass, with `moved` when it gave memory back, and wake those who
 * sleep for that. The caller holds a reference on the device. */
static void pass_end(struct virtio_gpu_device *vg, struct vgpu_pass *pass, int moved)
{
    struct vgpu_pass **p;
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    int wake;

    for (p = &vg->passes; *p != pass; p = &(*p)->next) {
    }
    *p = pass->next;
    vg->moves += (uint32_t)(moved != 0);
    wake = vg->sleepers != 0;
    spin_unlock_irqrestore(&vg->lock, flags);
    if (wake) {
        wake_all();
    }
}

/** Whether a pass over `vg`'s work of one of `kinds` is under way in the
 * calling thread, or with `others` in another. */
static int pass_under_way(struct virtio_gpu_device *vg, int kinds, int others)
{
    const struct vgpu_pass *p;
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    int found = 0;

    for (p = vg->passes; p && !found; p = p->next) {
        found = (p->kind & kinds) && (p->who != current_proc) == (others != 0);
    }
    spin_unlock_irqrestore(&vg->lock, flags);
    return found;
}

/* ------------------------------------------------------------------------
 * Commands
 */

/**
 * A new command of `type` and `req_len` bytes for queue `vq`, zeroed, with
 * a fence, not yet started, on the control queue: NULL with no memory.
 * Process context.
 */
struct virtio_gpu_cmd *vgpu_cmd_new(struct virtio_gpu_device *vg, struct virtqueue *vq,
                                    uint32_t type, uint32_t req_len)
{
    struct virtio_gpu_cmd *cmd = (struct virtio_gpu_cmd *)kzalloc(sizeof(*cmd));
    uint32_t flags;

    if (!cmd) {
        return NULL;
    }
    cmd->page = (uint8_t *)virtio_dma_alloc(vg->vdev, PAGE_SIZE, &cmd->addr);
    if (vq == vg->ctrlq) {
        cmd->fence = (struct dma_fence *)kzalloc(sizeof(*cmd->fence));
    }
    if (!cmd->page || (vq == vg->ctrlq && !cmd->fence)) {
        if (cmd->page) {
            virtio_dma_free(vg->vdev, cmd->page, PAGE_SIZE);
        }
        kfree(cmd->fence);
        kfree(cmd);
        return NULL;
    }
    cmd->segments = cmd->sg;
    cmd->nin = 1;
    cmd->vg = vg;
#ifdef RACH2_VGPU_PROFILE
    cmd->tid = current_proc ? current_proc->pid : 0;
#endif
    cmd->vq = vq;
    ((struct virtio_gpu_ctrl_hdr *)(void *)cmd->page)->type = type;
    cmd->sg[0].addr = cmd->addr;
    cmd->sg[0].len = req_len;
    cmd->nout = 1;
    flags = spin_lock_irqsave(&vg->lock);
    cmd->live_next = vg->live;
    if (vg->live) {
        vg->live->live_prev = cmd;
    }
    vg->live = cmd;
    spin_unlock_irqrestore(&vg->lock, flags);
    return cmd;
}

/**
 * Take the fence off `cmd`, a control command not yet started, so that it
 * goes without VIRTIO_GPU_FLAG_FENCE, as Linux queues a command it gives no
 * fence. QEMU answers such a command as soon as it has run it, and a fenced
 * one only at its next poll of virgl's fences, on the guest's next notify
 * or its 10 ms timer. A device that answers a fenced command at once, as
 * QEMU and the test bed's backend answer RESOURCE_MAP_BLOB and any error,
 * signals with it every earlier fence of the device's timeline, the
 * renderer's work still in flight among them (`cmd_done`). A wait for the
 * command sleeps on the device's answers, so it must not come before the
 * device's probe has set them up (`cmd_sleep`).
 */
void vgpu_cmd_unfence(struct virtio_gpu_cmd *cmd)
{
    kfree(cmd->fence);
    cmd->fence = NULL;
}

/** Take `cmd` off the device's list of unsignalled fences, if it is on
 * it. Under the lock. */
static void fence_unlist(struct virtio_gpu_device *vg, struct virtio_gpu_cmd *cmd)
{
    if (!cmd->fence_listed) {
        return;
    }
    if (cmd->fence_prev) {
        cmd->fence_prev->fence_next = cmd->fence_next;
    } else {
        vg->fences = cmd->fence_next;
    }
    if (cmd->fence_next) {
        cmd->fence_next->fence_prev = cmd->fence_prev;
    } else {
        vg->fences_tail = cmd->fence_prev;
    }
    cmd->fence_next = cmd->fence_prev = NULL;
    cmd->fence_listed = 0;
}

/** Free `cmd`, its pages and its hold on its fence, counting the bytes its
 * transfers copied once the device has answered it OK. A fence never
 * started, which has no reference yet, is freed, and so are the device's
 * `emit_lock` and `join_lock` that a command never started holds, whose
 * parts the device drops at the next stream. What it held counts as given
 * back (`held`) once it is. Process context. */
void vgpu_cmd_free(struct virtio_gpu_cmd *cmd)
{
    struct virtio_gpu_device *vg = cmd->vg;
    uint32_t flags, i, held = cmd->held;
    uint64_t copied;

    flags = spin_lock_irqsave(&vg->lock);
    if (cmd->live_prev) {
        cmd->live_prev->live_next = cmd->live_next;
    } else {
        vg->live = cmd->live_next;
    }
    if (cmd->live_next) {
        cmd->live_next->live_prev = cmd->live_prev;
    }
    fence_unlist(vg, cmd);
    copied = cmd->done && cmd->resp_type >= VIRTIO_GPU_RESP_OK_NODATA &&
                     cmd->resp_type < VIRTIO_GPU_RESP_ERR_UNSPEC
                 ? cmd->copied
                 : 0;
    spin_unlock_irqrestore(&vg->lock, flags);
    if (copied) {
        vgpu_count_copied(copied);
    }
    if (cmd->emitting) {
        mutex_unlock(&vg->emit_lock);
    }
    if (cmd->joined) {
        mutex_unlock(&vg->join_lock);
    }
    for (i = 0; i < cmd->nextra; i++) {
        virtio_dma_free(vg->vdev, cmd->extra[i], PAGE_SIZE);
    }
    for (i = 0; i < cmd->npayload; i++) {
        if (cmd->payload[i].pages && cmd->payload[i].page) {
            virtio_dma_free(vg->vdev, cmd->payload[i].page, cmd->payload[i].pages * PAGE_SIZE);
        } else if (cmd->payload[i].pages) {
            virtio_dma_frames_free(vg->vdev, cmd->payload[i].addr, cmd->payload[i].pages);
        }
    }
    kfree(cmd->payload);
    if (cmd->segments != cmd->sg) {
        kfree(cmd->segments);
    }
    virtio_dma_free(vg->vdev, cmd->page, PAGE_SIZE);
    if (cmd->fence && cmd->prepared) {
        dma_fence_put(cmd->fence);
    } else {
        kfree(cmd->fence);
    }
    kfree(cmd);
    if (held) {
        flags = spin_lock_irqsave(&vg->lock);
        vg->held -= held;
        spin_unlock_irqrestore(&vg->lock, flags);
    }
}

/** The request of `cmd`, at the start of its page. */
#define cmd_req(cmd, type) ((type *)(void *)(cmd)->page)

#ifdef RACH2_VGPU_PROFILE
/* One row per command, followed by the total for queue notifications. */
static const uint32_t profile_types[VGPU_PROFILE_ROWS] = {
    0x0100, 0x0101, 0x0102, 0x0103, 0x0104, 0x0105, 0x0106,          0x0107, 0x0108, 0x0109,
    0x010a, 0x010b, 0x010c, 0x010d, 0x0200, 0x0201, 0x0202,          0x0203, 0x0204, 0x0205,
    0x0206, 0x0207, 0x0208, 0x0209, 0x0300, 0x0301, VGS_CMD_BACKING, 0};

/** Return a known command's row, or NULL. The caller holds vg->lock. */
static struct vgpu_profile_row *profile_row(struct virtio_gpu_device *vg, uint32_t type)
{
    unsigned i;

    for (i = 0; i < VGPU_PROFILE_ROWS - 1; i++) {
        if (profile_types[i] == type) {
            return &vg->profile[i];
        }
    }
    return NULL;
}

/** The current thread's id, 0 outside one. */
static uint32_t event_tid(void)
{
    return current_proc ? current_proc->pid : 0;
}

/** Record an event in `vg`'s ring, as `vgpu_profile_event` does, with
 * `end` the monotonic time it ended and `tid` the thread it belongs to,
 * which a command published from an interrupt's reap takes from the
 * command. The caller holds vg->lock. */
static void event_put(struct virtio_gpu_device *vg, uint32_t type, int64_t start, int64_t end,
                      uint32_t tid, uint32_t kib)
{
    struct vgpu_event *e;
    uint64_t us = end > start ? tick_div((uint64_t)(end - start), 1000u, NULL) : 0;

    if (!vg->events) {
        return;
    }
    e = &vg->events[(uint32_t)vg->events_total & (VGPU_EVENTS - 1)];
    e->ns = start;
    e->dur_us = us > 0xffffffffu ? 0xffffffffu : (uint32_t)us;
    e->type = type;
    e->tid = tid;
    e->kib = kib;
    vg->events_total++;
}

void vgpu_profile_event(struct virtio_gpu_device *vg, uint32_t type, int64_t start, uint32_t kib)
{
    int64_t end = rtc_monotonic_ns();
    uint32_t flags = spin_lock_irqsave(&vg->lock);

    event_put(vg, type, start, end, event_tid(), kib);
    spin_unlock_irqrestore(&vg->lock, flags);
}

/** Count an outgoing chain under vg->lock, and record a SET_SCANOUT in the
 * events. Count its answer at completion. */
static void profile_publish(struct virtio_gpu_cmd *cmd)
{
    uint32_t type = cmd_req(cmd, struct virtio_gpu_ctrl_hdr)->type;
    struct vgpu_profile_row *row = profile_row(cmd->vg, type);
    uint32_t i;

    if (row) {
        cmd->published_ns = rtc_monotonic_ns();
        if (type == VIRTIO_GPU_CMD_SET_SCANOUT) {
            event_put(cmd->vg, type, cmd->published_ns, cmd->published_ns, cmd->tid, 0);
        }
        row->sent++;
        row->fenced += cmd->fence != NULL;
        row->payload += cmd->payload_bytes;
        row->copy_ns += cmd->copy_ns;
        for (i = 0; i < cmd->nout; i++) {
            row->request += cmd->segments[i].len;
        }
    }
}

/** Count an answer and its time since publication under vg->lock. */
static void profile_answer(struct virtio_gpu_cmd *cmd, uint32_t len, int ok)
{
    struct vgpu_profile_row *row =
        profile_row(cmd->vg, cmd_req(cmd, struct virtio_gpu_ctrl_hdr)->type);

    if (row) {
        row->answered++;
        row->response += len;
        row->answer_ns += rtc_monotonic_ns() - cmd->published_ns;
        if (ok) {
            row->transfer += cmd->copied;
        }
    }
}

/** Write a number at fixed width, so updates leave the file size fixed. */
static char *profile_number(char *out, uint64_t n)
{
    unsigned i;
    uint32_t digit;

    for (i = 20; i != 0; i--) {
        n = tick_div(n, 10, &digit);
        out[i - 1] = n || digit || i == 20 ? (char)('0' + digit) : ' ';
    }
    out[20] = ' ';
    return out + 21;
}

/** Write fixed-size rows, each read under vg->lock. */
static int32_t profile_show(void *data, char *buf, uint32_t cap)
{
    static const char header[] = "type sent answered fenced request response transfer payload "
                                 "copy_ns answer_ns waits wait_ns\n";
    static const char notify[] = "notify count ns\n";
    static const char exec[] = "execbuffer count reap_ns room_ns context_ns alloc_ns copy_ns "
                               "buffers_ns dependencies_ns fences_ns send_ns\n";
    struct virtio_gpu_device *vg = data;
    uint32_t i, flags;
    char *p = buf;
    uint64_t notifies, notify_ns, execs, exec_ns[VGPU_EXEC_PARTS];
    const uint32_t size = sizeof(header) - 1 + (VGPU_PROFILE_ROWS - 1) * 12 * 21 + sizeof(notify) -
                          1 + 2 * 21 + sizeof(exec) - 1 + (1 + VGPU_EXEC_PARTS) * 21;

    if (cap < size) {
        return (int32_t)size;
    }
    k_memcpy(p, header, sizeof(header) - 1);
    p += sizeof(header) - 1;
    for (i = 0; i < VGPU_PROFILE_ROWS - 1; i++) {
        struct vgpu_profile_row row;

        flags = spin_lock_irqsave(&vg->lock);
        row = vg->profile[i];
        spin_unlock_irqrestore(&vg->lock, flags);
        p = profile_number(p, profile_types[i]);
        p = profile_number(p, row.sent);
        p = profile_number(p, row.answered);
        p = profile_number(p, row.fenced);
        p = profile_number(p, row.request);
        p = profile_number(p, row.response);
        p = profile_number(p, row.transfer);
        p = profile_number(p, row.payload);
        p = profile_number(p, row.copy_ns);
        p = profile_number(p, row.answer_ns);
        p = profile_number(p, row.waits);
        p = profile_number(p, row.wait_ns);
        p[-1] = '\n';
    }
    flags = spin_lock_irqsave(&vg->lock);
    notifies = vg->notifies;
    notify_ns = vg->notify_ns;
    spin_unlock_irqrestore(&vg->lock, flags);
    k_memcpy(p, notify, sizeof(notify) - 1);
    p += sizeof(notify) - 1;
    p = profile_number(p, notifies);
    p = profile_number(p, notify_ns);
    p[-1] = '\n';
    flags = spin_lock_irqsave(&vg->lock);
    execs = vg->execs;
    k_memcpy(exec_ns, vg->exec_ns, sizeof(exec_ns));
    spin_unlock_irqrestore(&vg->lock, flags);
    k_memcpy(p, exec, sizeof(exec) - 1);
    p += sizeof(exec) - 1;
    p = profile_number(p, execs);
    for (i = 0; i < VGPU_EXEC_PARTS; i++) {
        p = profile_number(p, exec_ns[i]);
    }
    p[-1] = '\n';
    return (int32_t)size;
}

void vgpu_profile_exec(struct virtio_gpu_device *vg, const int64_t *marks)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock), i;

    vg->execs++;
    for (i = 0; i < VGPU_EXEC_PARTS; i++) {
        vg->exec_ns[i] += marks[i + 1] > marks[i] ? (uint64_t)(marks[i + 1] - marks[i]) : 0;
    }
    spin_unlock_irqrestore(&vg->lock, flags);
}

static const struct debugfs_text_ops profile_ops = {profile_show, NULL};

/** Write `n` in decimal and then `end` at `p`, and return the characters
 * written: at most 21. */
static uint32_t event_number(char *p, uint64_t n, char end)
{
    char digits[20];
    uint32_t len = 0, i;
    uint32_t digit;

    do {
        n = tick_div(n, 10, &digit);
        digits[len++] = (char)('0' + digit);
    } while (n != 0);
    for (i = 0; i < len; i++) {
        p[i] = digits[len - 1 - i];
    }
    p[len] = end;
    return len + 1;
}

/** Put the `len` bytes at `text` at offset `*size` of the `cap` bytes at
 * `buf`, as far as they go, and add `len` to `*size`. */
static void event_text(char *buf, uint32_t cap, uint32_t *size, const char *text, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len && *size + i < cap; i++) {
        buf[*size + i] = text[i];
    }
    *size += len;
}

/** Copy the events `vg`'s ring holds into vg->events_copy, oldest to end
 * first, under vg->lock, and sort the copy by start, so that a wait, which
 * enters the ring when it ends, comes before the events that began after
 * it. Return how many it holds, with the count the ring no longer holds in
 * `*lost`. */
static uint32_t events_snapshot(struct virtio_gpu_device *vg, uint64_t *lost)
{
    struct vgpu_event *c = vg->events_copy, e;
    uint32_t flags, n, at, i, j;
    uint64_t total;

    flags = spin_lock_irqsave(&vg->lock);
    total = vg->events_total;
    n = total > VGPU_EVENTS ? VGPU_EVENTS : (uint32_t)total;
    at = (uint32_t)(total - n) & (VGPU_EVENTS - 1);
    k_memcpy(c, vg->events + at, (VGPU_EVENTS - at < n ? VGPU_EVENTS - at : n) * sizeof(*c));
    if (VGPU_EVENTS - at < n) {
        k_memcpy(c + (VGPU_EVENTS - at), vg->events, (n - (VGPU_EVENTS - at)) * sizeof(*c));
    }
    spin_unlock_irqrestore(&vg->lock, flags);
    *lost = total - n;
    for (i = 1; i < n; i++) {
        e = c[i];
        for (j = i; j > 0 && c[j - 1].ns > e.ns; j--) {
            c[j] = c[j - 1];
        }
        c[j] = e;
    }
    return n;
}

/** The text of `virtio_gpu_events`: a header, `lost` and the count of the
 * events the ring no longer holds, then one line for each it holds, in
 * order of their start, as far as it goes in the `cap` bytes at `buf`; the
 * whole text's length. The lines come from one copy of the ring, so that
 * the text and its length agree; `events_lock` keeps a second reader off
 * the copy. */
static int32_t events_show(void *data, char *buf, uint32_t cap)
{
    static const char header[] = "ns dur_us type tid kib\nlost ";
    struct virtio_gpu_device *vg = data;
    struct vgpu_event *e;
    uint64_t lost;
    uint32_t n, i, size = 0, len;
    char line[5 * 21];

    if (!vg->events_copy) {
        return -ENOMEM;
    }
    mutex_lock(&vg->events_lock);
    n = events_snapshot(vg, &lost);
    event_text(buf, cap, &size, header, sizeof(header) - 1);
    len = event_number(line, lost, '\n');
    event_text(buf, cap, &size, line, len);
    for (i = 0; i < n; i++) {
        e = &vg->events_copy[i];
        len = event_number(line, (uint64_t)e->ns, ' ');
        len += event_number(line + len, e->dur_us, ' ');
        len += event_number(line + len, e->type, ' ');
        len += event_number(line + len, e->tid, ' ');
        len += event_number(line + len, e->kib, '\n');
        event_text(buf, cap, &size, line, len);
    }
    mutex_unlock(&vg->events_lock);
    return (int32_t)size;
}

/** A write of anything clears the events. */
static int32_t events_store(void *data, const char __user *buf, uint32_t len)
{
    struct virtio_gpu_device *vg = data;
    uint32_t flags = spin_lock_irqsave(&vg->lock);

    (void)buf;
    vg->events_total = 0;
    spin_unlock_irqrestore(&vg->lock, flags);
    return (int32_t)len;
}

static const struct debugfs_text_ops events_ops = {events_show, events_store};

/** Publish the profiling files in the registered device's directory:
 * `virtio_gpu_profile`, and `virtio_gpu_events` with its ring. */
static void profile_register(struct virtio_gpu_device *vg)
{
    char path[64];

    if (vg->drm.debugfs) {
        drm_debugfs_path(&vg->drm, "virtio_gpu_profile", path, sizeof(path));
        if (debugfs_create_text(path, 0400, &profile_ops, vg) != 0) {
            klog(KLOG_WARN, "virtio_gpu", "could not register the profiling file");
        }
        vg->events = (struct vgpu_event *)kzalloc(VGPU_EVENTS * sizeof(struct vgpu_event));
        vg->events_copy = (struct vgpu_event *)kzalloc(VGPU_EVENTS * sizeof(struct vgpu_event));
        drm_debugfs_path(&vg->drm, "virtio_gpu_events", path, sizeof(path));
        if (!vg->events || !vg->events_copy ||
            debugfs_create_text(path, 0600, &events_ops, vg) != 0) {
            klog(KLOG_WARN, "virtio_gpu", "could not register the events file");
        }
    }
}

/** Charge a queue notification once the caller has retaken its locks. */
static void profile_notify(struct virtio_gpu_device *vg, int64_t start)
{
    uint64_t ns = rtc_monotonic_ns() - start;
    uint32_t flags = spin_lock_irqsave(&vg->lock);

    vg->notifies++;
    vg->notify_ns += ns;
    spin_unlock_irqrestore(&vg->lock, flags);
}
#endif

/** Put `cmd` on the done list for the reaper. Under the lock. */
static void done_add(struct virtio_gpu_device *vg, struct virtio_gpu_cmd *cmd)
{
    cmd->next = NULL;
    if (vg->done_list) {
        vg->done_tail->next = cmd;
    } else {
        vg->done_list = cmd;
    }
    vg->done_tail = cmd;
}

/**
 * Whether a reap leaves the device's answers on its done list: while a
 * descriptor of the debugfs file virtio_gpu_hold is open on a live device,
 * so that a test holds a submission's or a DETACH's references for as long
 * as it needs, whatever the host's speed. The fences still signal at the
 * answer; the completions, and the frees they lead to, wait for the last
 * close of the hold.
 */
static int vgpu_answers_held(const struct virtio_gpu_device *vg)
{
    return vg->answer_holds && !vg->dead;
}

/** Whether an answer waits to be reaped and a reap would take it. Under
 * the lock. */
static int answers_waiting(const struct virtio_gpu_device *vg)
{
    return vg->done_list && !vgpu_answers_held(vg);
}

/** Publish the commands held for queue `q` while it has room, in order,
 * each fenced one going on the list of fences its answer may signal, as
 * Linux's virtio_gpu_queue_ctrl_sgs emits a fence only once the queue has
 * room for its command (virtgpu_vq.c:338-355 in 6.12.115), so that the list
 * holds no more than the queue. Returns 1 when one went in, so that the
 * caller notifies the device once it has let go of the lock
 * (`vgpu_notify`), as Linux's virtqueue_kick_prepare; 0 otherwise. Under
 * the lock; a handler may call it. */
static int pending_push(struct virtio_gpu_device *vg, int q)
{
    struct virtqueue *vq = q == VIRTIO_GPU_QUEUE_CONTROL ? vg->ctrlq : vg->cursorq;
    struct virtio_gpu_cmd *cmd;
    int added = 0;

    while ((cmd = vg->pending[q]) != NULL) {
        if (virtqueue_add(vq, cmd->segments, cmd->nout, cmd->nin, cmd) != 0) {
            break;
        }
#ifdef RACH2_VGPU_PROFILE
        profile_publish(cmd);
#endif
        vg->pending[q] = cmd->next;
        cmd->next = NULL;
        if (cmd->fence) {
            cmd->fence_prev = vg->fences_tail;
            if (vg->fences_tail) {
                vg->fences_tail->fence_next = cmd;
            } else {
                vg->fences = cmd;
            }
            vg->fences_tail = cmd;
            cmd->fence_listed = 1;
        }
        added = 1;
    }
    if (!vg->pending[q]) {
        vg->pending_tail[q] = NULL;
    }
    return added;
}

/**
 * Notify the device of new commands on `vq`; nothing on a dead one. QEMU's
 * virtio-gpu takes its notifies without an ioeventfd, so the write stops
 * this processor in QEMU while QEMU, under its own global lock, runs the
 * commands queued, virgl's decoding and a flush's redraw of the display
 * among them: some 0.8 ms for a submission on the testing PC. So it is made
 * with no lock another processor may spin on, as Linux notifies outside
 * `ctrlq.qlock`. Any context.
 */
static void vgpu_notify(struct virtio_gpu_device *vg, struct virtqueue *vq)
{
#ifdef RACH2_VGPU_PROFILE
    int64_t start = rtc_monotonic_ns();
#endif

    if (!vgpu_enter(vg)) {
        return;
    }
    virtqueue_kick(vq);
#ifdef RACH2_VGPU_PROFILE
    profile_notify(vg, start);
#endif
    vgpu_exit(vg);
}

/**
 * Start `cmd`: number its fence, the next of the device's timeline, in the
 * order the commands reach the queue, and publish it, or hold it behind the
 * commands already held until answers make room. On a dead device it is
 * answered at once with no answer, its fence failing with -ENODEV, and
 * freed here when nobody waits for it, but for a quiet one, which the
 * sender's `vgpu_kick` frees. The command lets go of the device's
 * `emit_lock` once it has its place on the queue, and one whose stream went
 * in parts of the `join_lock` once it is behind them. An answer may free an
 * unwaited command from its publication on. Process context, may sleep.
 */
static void cmd_submit(struct virtio_gpu_cmd *cmd)
{
    struct virtio_gpu_device *vg = cmd->vg;
    struct virtqueue *vq = cmd->vq;
    int q = vq == vg->ctrlq ? VIRTIO_GPU_QUEUE_CONTROL : VIRTIO_GPU_QUEUE_CURSOR;
    uint32_t flags;
    int dead, big, kick = 0, quiet = cmd->quiet, joined = cmd->joined, waited = cmd->waited;
    int emitting;
    uint32_t held;

    if (!cmd->response_size) {
        cmd->segments[cmd->nout].addr = cmd->addr + VIRTIO_GPU_RESP_OFF;
        cmd->segments[cmd->nout].len = PAGE_SIZE - VIRTIO_GPU_RESP_OFF;
    }
    big = vgpu_chain_fits(cmd) == 0;
    if (big) {
        klog(KLOG_WARN, "virtio_gpu", "command 0x%x: refused: %u segments do not fit one chain",
             cmd_req(cmd, struct virtio_gpu_ctrl_hdr)->type, (unsigned)(cmd->nout + cmd->nin));
    }
    vgpu_cmd_prepare(cmd);
    emitting = cmd->emitting;
    flags = spin_lock_irqsave(&vg->lock);
    cmd->queued = 1;
    cmd->joined = 0;
    cmd->emitting = 0;
    cmd->held = 1u + cmd->nextra + cmd->npayload;
    vg->held += cmd->held;
    held = vg->held;
    vg->commands++;
    dead = vg->dead;
    if (dead || big) {
        if (cmd->fence) {
            dma_fence_set_error(cmd->fence, dead ? -ENODEV : -E2BIG);
            dma_fence_signal(cmd->fence);
        }
        if (!dead) {
            cmd->resp_type = VIRTIO_GPU_RESP_ERR_UNSPEC;
            vg->errors++;
        }
        cmd->done = 1;
        if (!cmd->waited) {
            done_add(vg, cmd);
        }
    } else {
        cmd->next = NULL;
        if (vg->pending_tail[q]) {
            vg->pending_tail[q]->next = cmd;
        } else {
            vg->pending[q] = cmd;
        }
        vg->pending_tail[q] = cmd;
        kick = pending_push(vg, q);
        /* A full queue may hold this command behind quiet ones already in,
         * which only its notify would carry; the device answers nothing
         * until it is notified, so none would make room. Linux notifies
         * before it waits for room (virtio_gpu_queue_ctrl_sgs,
         * virtgpu_vq.c:338-342 in 6.12.115). */
        if (quiet) {
            vg->unkicked[q] |= kick;
            kick = 0;
        } else if (kick || vg->unkicked[q]) {
            vg->unkicked[q] = 0;
            kick = 1;
        }
    }
    spin_unlock_irqrestore(&vg->lock, flags);
    vgpu_count_held(held);
    if (emitting) {
        mutex_unlock(&vg->emit_lock);
    }
    if (joined) {
        mutex_unlock(&vg->join_lock);
    }
    if (kick) {
        vgpu_notify(vg, vq);
    }
    if (dead && !waited && !quiet) {
        vgpu_reap(vg);
    } else if (big && !waited) {
        wake_all();
    }
}

/**
 * Put `bo` on the device's `refused` list for the worker when its deferred
 * backing ask has an answer, no take is under way, which would read the
 * answer itself, and it is not there already. Under the lock; returns
 * whether it was put there, after which the caller wakes the worker.
 */
static int back_list_locked(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo)
{
    struct virtio_gpu_cmd *ask = bo->back_ask;

    if (!ask || !ask->done || bo->back_taking || bo->refused_listed) {
        return 0;
    }
    bo->refused_listed = 1;
    bo->refused_next = vg->refused;
    vg->refused = bo;
    return 1;
}

/**
 * As back_list_locked, for an answer other than the page list alone, a
 * refusal among them. Under the lock.
 */
static int back_refused_locked(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo)
{
    struct virtio_gpu_cmd *ask = bo->back_ask;

    if (!ask || ask->resp_type == VIRTIO_GPU_RESP_OK_MAP_INFO) {
        return 0;
    }
    return back_list_locked(vg, bo);
}

/** Take `bo` off the device's `refused` list, if it is on it. Under the
 * lock. */
static void back_refused_unlist(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo)
{
    struct virtio_gpu_object **p;

    if (!bo->refused_listed) {
        return;
    }
    for (p = &vg->refused; *p && *p != bo; p = &(*p)->refused_next) {
    }
    if (*p) {
        *p = bo->refused_next;
    }
    bo->refused_next = NULL;
    bo->refused_listed = 0;
}

/**
 * A queue's `done`: the device answered `cmd` with `len` bytes. Under the
 * device's lock, which keeps the list of unsignalled fences, the fence
 * signals first, failing with -EIO on an error answer, and with it every
 * fence of its fence context on that list that it comes after by
 * dma_fence_is_later, the producer's 32-bit ordering, whose order the device
 * keeps, each taken off the list, as Linux's virtio_gpu_fence_event_process
 * does under its fence lock (virtgpu_fence.c:134-174), while the command is
 * still neither its waiter's to free nor on the done list; then it is
 * marked done, an object's deferred backing ask answered with other than
 * its page list goes to the worker (`back_refused_locked`), and the
 * commands held for the queue go in. The walk covers
 * the fences in flight alone: a walk of every command not yet freed, for
 * each answer, held a processor in this handler for more than 3 s under
 * four dEQP-VK processes on Venus. Handler context.
 */
static void cmd_done(struct virtqueue *vq, void *token, uint32_t len)
{
    struct virtio_gpu_cmd *cmd = (struct virtio_gpu_cmd *)token;
    struct virtio_gpu_device *vg = cmd->vg;
    const struct virtio_gpu_ctrl_hdr *resp =
        (const struct virtio_gpu_ctrl_hdr *)(void *)(cmd->response_size
                                                         ? cmd->payload[0].page
                                                         : cmd->page + VIRTIO_GPU_RESP_OFF);
    uint32_t type = len >= sizeof(*resp) ? resp->type : 0;
    int ok = type >= VIRTIO_GPU_RESP_OK_NODATA && type < VIRTIO_GPU_RESP_ERR_UNSPEC;
    uint32_t flags;
    struct virtio_gpu_cmd *prior, *after;
    int kick;
    int valid_fence =
        !cmd->fence || (len >= sizeof(*resp) && (resp->flags & VIRTIO_GPU_FLAG_FENCE) &&
                        resp->fence_id == cmd->fence->seqno);

    if (!valid_fence) {
        ok = 0;
        type = VIRTIO_GPU_RESP_ERR_UNSPEC;
    }
    cmd->response_len = len;
    flags = spin_lock_irqsave(&vg->lock);
#ifdef RACH2_VGPU_PROFILE
    profile_answer(cmd, len, ok);
#endif
    if (cmd->fence) {
        if (!ok) {
            dma_fence_set_error(cmd->fence, -EIO);
        }
        if (valid_fence) {
            for (prior = vg->fences; prior; prior = after) {
                after = prior->fence_next;
                if (dma_fence_is_later(cmd->fence, prior->fence)) {
                    dma_fence_signal(prior->fence);
                    fence_unlist(vg, prior);
                }
            }
        }
        fence_unlist(vg, cmd);
        dma_fence_signal(cmd->fence);
    }
    cmd->resp_type = type;
    cmd->done = 1;
    if (cmd->back_bo) {
        (void)back_refused_locked(vg, cmd->back_bo);
    }
    if (!ok) {
        vg->errors++;
    }
    if (!cmd->waited) {
        done_add(vg, cmd);
    }
    kick = pending_push(vg, vq == vg->ctrlq ? VIRTIO_GPU_QUEUE_CONTROL : VIRTIO_GPU_QUEUE_CURSOR);
    if (kick) {
        vg->unkicked[vq == vg->ctrlq ? VIRTIO_GPU_QUEUE_CONTROL : VIRTIO_GPU_QUEUE_CURSOR] = 0;
    }
    spin_unlock_irqrestore(&vg->lock, flags);
    if (kick) {
        vgpu_notify(vg, vq);
    }
    wake_all();
}

/** Notify the device of the commands queued on its control queue without a
 * notify, if any. Process context. */
static void kick_ctrl(struct virtio_gpu_device *vg)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    int kick = vg->unkicked[VIRTIO_GPU_QUEUE_CONTROL];

    vg->unkicked[VIRTIO_GPU_QUEUE_CONTROL] = 0;
    spin_unlock_irqrestore(&vg->lock, flags);
    if (kick) {
        vgpu_notify(vg, vg->ctrlq);
    }
}

/** Take the commands answered that nobody waits on, oldest first, unless a
 * test holds them. */
static struct virtio_gpu_cmd *done_take(struct virtio_gpu_device *vg)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    struct virtio_gpu_cmd *list = vgpu_answers_held(vg) ? NULL : vg->done_list;

    if (list) {
        vg->done_list = vg->done_tail = NULL;
    }
    spin_unlock_irqrestore(&vg->lock, flags);
    return list;
}

/**
 * Free every command answered that nobody waits on, after its `complete`,
 * logging an error answer, and notify the device once of what the
 * completions queued without a notify (`kick_ctrl`). Both queues are
 * reaped first, which answers the commands of a device without
 * interrupts; their answers stay on the done list while a test holds them
 * (`vgpu_answers_held`). On a dead device the commands that the completions
 * send are answered at once, and are freed too. Nothing in a thread that is
 * in a reap of the device already. Process context, may sleep.
 */
void vgpu_reap(struct virtio_gpu_device *vg)
{
    struct virtio_gpu_cmd *list, *cmd;
    struct vgpu_pass pass;
    int moved = 0;

    if (pass_under_way(vg, VGPU_PASS_REAP, 0)) {
        return;
    }
    drm_dev_get(&vg->drm);
    if (vgpu_enter(vg)) {
        (void)virtqueue_reap(vg->ctrlq);
        (void)virtqueue_reap(vg->cursorq);
        vgpu_exit(vg);
    }
    pass_begin(vg, &pass, VGPU_PASS_REAP);
    do {
        list = done_take(vg);
        while ((cmd = list) != NULL) {
            list = cmd->next;
            if (cmd->resp_type >= VIRTIO_GPU_RESP_ERR_UNSPEC) {
                klog(KLOG_WARN, "virtio_gpu", "command 0x%x: error 0x%x",
                     cmd_req(cmd, struct virtio_gpu_ctrl_hdr)->type, cmd->resp_type);
            }
            if (cmd->complete) {
                cmd->complete(cmd);
            }
            vgpu_cmd_free(cmd);
            moved = 1;
        }
    } while (vg->dead && vg->done_list);
    pass_end(vg, &pass, moved);
    kick_ctrl(vg);
    drm_dev_put(&vg->drm);
}

/**
 * Drop a reference that a command held on `obj` until the device answered
 * it, from the command's completion in a reap. The last reference is not
 * dropped there: the object goes on the device's list for the worker,
 * whose free may wait for room (`vgpu_room`), which a reap's may not, and
 * keeps the frees of a submission's buffers off the thread that reaped its
 * answer, as Linux's dequeue work hands them to its obj_free_work
 * (virtgpu_vq.c:211-228, virtgpu_gem.c:276-298 in 6.12.115). A device
 * that has died, whose unplug empties the list once, or one with no worker
 * yet, and an object of another driver free at once.
 */
void vgpu_obj_put_answered(struct drm_gem_object *obj)
{
    struct virtio_gpu_object *bo = vgpu_bo(obj);
    struct virtio_gpu_device *vg = bo ? to_vg(obj->dev) : NULL;
    uint32_t flags;
    int listed = 0;

    if (drm_gem_object_put_unless_last(obj)) {
        return;
    }
    if (bo && vgpu_thread && vgpu_wake_ready) {
        flags = spin_lock_irqsave(&vg->lock);
        listed = !vg->dead;
        if (listed) {
            bo->free_next = NULL;
            if (vg->frees) {
                vg->frees_tail->free_next = bo;
            } else {
                vg->frees = bo;
            }
            vg->frees_tail = bo;
        }
        spin_unlock_irqrestore(&vg->lock, flags);
    }
    if (listed) {
        wake_all();
    } else {
        drm_gem_object_put(obj);
    }
}

static int32_t room_wait(struct virtio_gpu_device *vg, uint32_t limit, int killable, int64_t until);

/**
 * Free each object on the device's list, oldest first, until it is empty;
 * objects that the frees' own waits hand on meanwhile are freed too. Each
 * free first waits for room (`room_wait`) here, where the pass may bound
 * it, so that the free's own wait (`vgpu_room`) finds room: the pass stops,
 * leaving the rest of the list to the worker, once `until` of
 * dma_fence_now's clock has passed or, with `killable`, at SIGKILL, with
 * the device still holding no room. The worker and a dying device pass
 * VGPU_NEVER, as a free with no bound would wait. The UNREFs go without a
 * notify, and one notify at the end (`vgpu_kick`), or one before any wait
 * on the device, sends them all. Process context, may sleep.
 */
void vgpu_frees_run(struct virtio_gpu_device *vg, int64_t until, int killable)
{
    struct virtio_gpu_object *bo;
    struct vgpu_pass pass;
    uint32_t flags;
    int moved = 0;

    drm_dev_get(&vg->drm);
    pass_begin(vg, &pass, VGPU_PASS_FREES);
    for (;;) {
        if (vg->frees && room_wait(vg, VGPU_HELD_MAX, killable, until) != 0) {
            break;
        }
        flags = spin_lock_irqsave(&vg->lock);
        bo = vg->frees;
        if (bo) {
            vg->frees = bo->free_next;
            if (!vg->frees) {
                vg->frees_tail = NULL;
            }
        }
        spin_unlock_irqrestore(&vg->lock, flags);
        if (!bo) {
            break;
        }
        drm_gem_object_put(&bo->shmem.base);
        moved = 1;
    }
    pass_end(vg, &pass, moved);
    vgpu_kick(vg);
    drm_dev_put(&vg->drm);
}

void vgpu_kick(struct virtio_gpu_device *vg)
{
    if (vg->dead) {
        vgpu_reap(vg);
    } else {
        kick_ctrl(vg);
    }
}

/** Whether the caller may sleep: a process runs it and the scheduler is
 * on. Before then, at boot, a waiter polls. */
static int can_sleep(void)
{
    return sched_is_enabled() && current_proc != NULL;
}

/** Whether `cmd` has been answered, read under the lock. */
static int cmd_is_done(struct virtio_gpu_cmd *cmd)
{
    uint32_t flags = spin_lock_irqsave(&cmd->vg->lock);
    int done = cmd->done;

    spin_unlock_irqrestore(&cmd->vg->lock, flags);
    return done;
}

/** The error an answer of `type` means: 0 for success, -ENOMEM for the
 * host's lack of memory, -ENODEV for none from a dead device, -EIO for any
 * other. */
static int32_t answer_error(uint32_t type)
{
    if (type >= VIRTIO_GPU_RESP_OK_NODATA && type < VIRTIO_GPU_RESP_ERR_UNSPEC) {
        return 0;
    }
    if (type == VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY) {
        return -ENOMEM;
    }
    return type ? -EIO : -ENODEV;
}

/** Whether SIGKILL is pending for the calling thread or its process, as
 * Linux's fatal_signal_pending: what ends a killable wait for the device. */
static int vgpu_killed(void)
{
    return current_proc != NULL &&
           ((current_proc->sig_pending | current_proc->tg->pending) & KSIG_BIT(SIGKILL)) != 0;
}

/* What a sleep of the driver's watches: its own condition, the deadline,
 * of dma_fence_now's clock, at which it ends regardless, and whether
 * SIGKILL ends it too. */
struct vgpu_sleep_wait {
    int (*cond)(void *arg);
    void *arg;
    int64_t until;
    int killable;
};

/** Whether a sleep's condition holds, its deadline has passed, or SIGKILL
 * ends a killable one; a wait's condition, which wq_wait needs true once
 * the deadline it armed is gone. */
static int vgpu_sleep_ready(void *arg)
{
    struct vgpu_sleep_wait *w = (struct vgpu_sleep_wait *)arg;

    return w->cond(w->arg) || dma_fence_now() >= w->until || (w->killable && vgpu_killed());
}

/** Count a sleeper of `vg` that comes, or with `by` -1 one that goes. */
static void sleepers_add(struct virtio_gpu_device *vg, int by)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock);

    vg->sleepers += (uint32_t)by;
    spin_unlock_irqrestore(&vg->lock, flags);
}

/**
 * Sleep on vgpu_wake until `cond(arg)` holds or `until` of dma_fence_now's
 * clock passes, with the process's timer armed for `until` and restored
 * after. Every answer of the device wakes vgpu_wake, and so does the end of
 * another thread's pass, which sees the sleeper counted. With `killable`,
 * the name of the wait for /proc/PID/wchan, SIGKILL ends the sleep as well,
 * as Linux's TASK_KILLABLE; without, NULL, no signal does. Process context,
 * with vgpu_wake set up. May sleep.
 */
static void vgpu_sleep(struct virtio_gpu_device *vg, int (*cond)(void *arg), void *arg,
                       int64_t until, const char *killable)
{
    struct vgpu_sleep_wait w;
    uint64_t saved, delta;
    int64_t left;

    sleepers_add(vg, 1);
    w.cond = cond;
    w.arg = arg;
    w.until = until;
    w.killable = killable != NULL;
    left = until - dma_fence_now();
    delta = tick_div64((uint64_t)(left > 0 ? left : 0) + TICK_NS - 1u, TICK_NS, NULL);
    saved = current_proc->wakeup_tick;
    current_proc->wakeup_tick = rtc_ticks_now() + delta + 1;
    if (killable) {
        (void)wq_wait_event_killable(&vgpu_wake, vgpu_sleep_ready, &w, killable);
    } else {
        (void)wq_wait_event_nointr(&vgpu_wake, vgpu_sleep_ready, &w);
    }
    current_proc->wakeup_tick = saved;
    sleepers_add(vg, -1);
}

/** Whether `arg`, a command, has its answer; a wait's condition. */
static int cmd_answered(void *arg)
{
    return cmd_is_done((struct virtio_gpu_cmd *)arg);
}

/**
 * Sleep until `cmd` is answered or `until` of dma_fence_now's clock, the
 * caller's next poll of the queue or its deadline. Every answer wakes
 * vgpu_wake, so the sleep does not rest on the command's fence, which the
 * answer to a later command may signal before this one's is reaped
 * (cmd_done); a wait on that fence would return at once and the waiter
 * would spin. So
 * a command without a fence may be waited for too, once vgpu_wake is set
 * up; before the device's probe has set it up, the fence's wait, never
 * killable. `killable` is as vgpu_sleep's. May sleep.
 */
static void cmd_sleep(struct virtio_gpu_cmd *cmd, int64_t until, const char *killable)
{
    if (!vgpu_wake_ready) {
        (void)dma_fence_wait_until(cmd->fence, 0, until);
        return;
    }
    vgpu_sleep(cmd->vg, cmd_answered, cmd, until, killable);
}

/* What a wait for the heap's pages watches: the device, and the count of
 * its objects freed (`moves`) when the wait began. */
struct unref_wait {
    struct virtio_gpu_device *vg;
    uint32_t seen;
};

/** The count of the objects freed and the DETACHes answered so far. */
static uint32_t moves_now(struct virtio_gpu_device *vg)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock), n = vg->moves;

    spin_unlock_irqrestore(&vg->lock, flags);
    return n;
}

/** Whether an object has been freed or a CTX_DETACH_RESOURCE answered, or
 * an answer waits to be reaped, since `arg`'s count was taken, or the
 * device has died. */
static int unref_moved(void *arg)
{
    struct unref_wait *w = (struct unref_wait *)arg;
    uint32_t flags = spin_lock_irqsave(&w->vg->lock);
    int moved = w->vg->dead || answers_waiting(w->vg) || w->vg->moves != w->seen;

    spin_unlock_irqrestore(&w->vg->lock, flags);
    return moved;
}

/**
 * Whether a sender may wait here for the device's answers: a process with
 * interrupts on, so that it holds no spinlock and is no handler, once the
 * worker's wait queue is set up, outside its own reap, whose frees the wait
 * would need to run, and on a device still alive.
 */
int vgpu_may_wait(struct virtio_gpu_device *vg)
{
    return can_sleep() && kirq_enabled() && vgpu_wake_ready && !vg->dead &&
           !pass_under_way(vg, VGPU_PASS_REAP, 0);
}

/**
 * Whether a sender that found the transport's memory full may wait for the
 * answers of UNREFs in flight, for those of CTX_DETACH_RESOURCEs, each of
 * which holds an object a close let go of until it is answered and the
 * object freed (`vgpu_obj_close`), or for another thread's pass, whose
 * frees have sent no UNREF yet. Asked before each wait, after each reap
 * too. None of those waits for the mode lock, which the caller may hold as
 * the console's buffers are made: a device found lost there is unplugged by
 * a work (`vgpu_lose`).
 */
static int unrefs_awaited(struct virtio_gpu_device *vg)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    int sent = vg->unrefs || vg->detaches;

    spin_unlock_irqrestore(&vg->lock, flags);
    return sent || pass_under_way(vg, VGPU_PASS_ANY, 1);
}

/* The device and the exclusive page limit of a wait for room. */
struct vgpu_room_wait {
    struct virtio_gpu_device *vg;
    uint32_t limit;
};

/** Whether there is room after counting the pages reserved by commits, of
 * which with `take` it reserves that many more. */
static int room_take(const struct vgpu_room_wait *w, uint32_t take)
{
    uint32_t flags = spin_lock_irqsave(&w->vg->lock);
    int room = w->vg->held + w->vg->commit_reserved < w->limit;

    if (room) {
        w->vg->commit_reserved += take;
    }
    spin_unlock_irqrestore(&w->vg->lock, flags);
    return room;
}

/** Whether there is room, an answer to reap, or the device has died. */
static int held_low(void *arg)
{
    const struct vgpu_room_wait *w = (const struct vgpu_room_wait *)arg;
    uint32_t flags = spin_lock_irqsave(&w->vg->lock);
    int low =
        w->vg->dead || answers_waiting(w->vg) || w->vg->held + w->vg->commit_reserved < w->limit;

    spin_unlock_irqrestore(&w->vg->lock, flags);
    return low;
}

/**
 * The commands a process sends faster than the device answers would each
 * hold their pages of the DMA pool on the list behind the full queue: a
 * program's exit frees every buffer it made, each with a DETACH and an
 * UNREF, and piglit's arb_internalformat_query2 makes thousands, which took
 * the whole pool and made the next allocation fail. So a sender that may
 * sleep reaps, and sleeps on the answers, while the held and reserved pages
 * reach `limit`, as Linux's sender sleeps for room in the queue. The sleep
 * polls the queues every 10 ms, for a device without interrupts, and ends
 * when the device dies or the sender may no longer wait (`vgpu_may_wait`),
 * with `killable` at SIGKILL, and once `until` of dma_fence_now's clock has
 * passed, since a device that has stopped answering would hold the sender
 * for ever. 0, -EINTR when SIGKILL ended it, or -ETIMEDOUT at `until`.
 */
static int32_t room_wait(struct virtio_gpu_device *vg, uint32_t limit, int killable, int64_t until)
{
    struct vgpu_room_wait w;
    int32_t rc = 0;
    int64_t now, wake;

    w.vg = vg;
    w.limit = limit;
    if (room_take(&w, 0) || !vgpu_may_wait(vg)) {
        return 0;
    }
    drm_dev_get(&vg->drm);
    for (;;) {
        vgpu_reap(vg);
        if (room_take(&w, 0) || !vgpu_may_wait(vg)) {
            break;
        }
        if (killable && vgpu_killed()) {
            rc = -EINTR;
            break;
        }
        now = dma_fence_now();
        if (now >= until) {
            rc = -ETIMEDOUT;
            break;
        }
        wake = until - now < VGPU_POLL_NS ? until : now + VGPU_POLL_NS;
        vgpu_kick(vg);
        vgpu_sleep(vg, held_low, &w, wake, killable ? "virtio_gpu_queue_ctrl_sgs" : NULL);
    }
    drm_dev_put(&vg->drm);
    return rc;
}

int32_t vgpu_room(struct virtio_gpu_device *vg, int killable)
{
    return room_wait(vg, VGPU_HELD_MAX, killable, VGPU_NEVER);
}

/* What a wait for a command's pages watches: the device, and the pages its
 * commands held when the wait began. */
struct held_wait {
    struct virtio_gpu_device *vg;
    uint32_t seen;
};

/** The DMA pages the started commands hold now. */
static uint32_t held_now(struct virtio_gpu_device *vg)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock), n = vg->held;

    spin_unlock_irqrestore(&vg->lock, flags);
    return n;
}

/** Whether the pages the commands hold have changed since `arg`'s count was
 * taken, an answer waits to be reaped, or the device has died. */
static int held_moved(void *arg)
{
    struct held_wait *w = (struct held_wait *)arg;
    uint32_t flags = spin_lock_irqsave(&w->vg->lock);
    int moved = w->vg->dead || answers_waiting(w->vg) || w->vg->held != w->seen;

    spin_unlock_irqrestore(&w->vg->lock, flags);
    return moved;
}

/** Whether some thread's pass over the worker's frees is under way. */
static int frees_under_way(struct virtio_gpu_device *vg)
{
    return pass_under_way(vg, VGPU_PASS_FREES, 0) || pass_under_way(vg, VGPU_PASS_FREES, 1);
}

/**
 * One turn of a sender's wait for a page of the DMA pool, which it found
 * empty: reap, and when no answer freed a page, sleep on the answers for
 * VGPU_POLL_NS and reap again. The pool is the transport's, which on a
 * shared region also holds every object's backing, so a program that frees
 * and makes buffers faster than the device answers finds it full of pages
 * whose commands, UNREFs among them, are not yet answered.
 *
 * @return 1 to wait again when the pool is still empty; 0 to give up then,
 *         when the caller may not sleep, no started command holds a page
 *         that an answer would free and no other thread's pass is about to
 *         give any back, the device has died, or `until` of dma_fence_now's
 *         clock has passed. The caller holds a reference on the device and
 *         asks the pool once more after either.
 */
static int vgpu_dma_wait(struct virtio_gpu_device *vg, int64_t until)
{
    struct held_wait w;

    if (dma_fence_now() >= until) {
        return 0;
    }
    if (vg->frees && !frees_under_way(vg) && vgpu_may_wait(vg)) {
        vgpu_frees_run(vg, until, 0);
        return !vg->dead;
    }
    w.vg = vg;
    w.seen = held_now(vg);
    if (!vgpu_may_wait(vg) || (w.seen == 0 && !pass_under_way(vg, VGPU_PASS_ANY, 1))) {
        return 0;
    }
    vgpu_reap(vg);
    if (!vg->dead && held_now(vg) == w.seen) {
        vgpu_kick(vg);
        vgpu_sleep(vg, held_moved, &w, dma_fence_now() + VGPU_POLL_NS, NULL);
        vgpu_reap(vg);
    }
    return !vg->dead;
}

/**
 * `bytes` of the DMA pool, as virtio_dma_alloc, for a sender that may sleep:
 * while the pool is empty it waits for the pages started commands hold
 * (`vgpu_dma_wait`), as Linux's sender sleeps where its __GFP_NOFAIL
 * allocation would. NULL when the wait gives up or VGPU_WAIT_NS pass.
 */
void *vgpu_dma_alloc_wait(struct virtio_gpu_device *vg, uint32_t bytes, uint64_t *addr)
{
    void *p = vg->dead ? NULL : virtio_dma_alloc(vg->vdev, bytes, addr);
    int64_t until = dma_fence_now() + VGPU_WAIT_NS;
    int more = 1;

    if (p || vg->dead) {
        return p;
    }
    drm_dev_get(&vg->drm);
    while (!p && more) {
        more = vgpu_dma_wait(vg, until);
        p = vg->dead ? NULL : virtio_dma_alloc(vg->vdev, bytes, addr);
    }
    drm_dev_put(&vg->drm);
    return p;
}

/**
 * `pages` frames of any memory, as virtio_dma_frames gives them, for a
 * sender that may sleep: while none is free it waits for the pages started
 * commands hold, as vgpu_dma_alloc_wait does. 0; -ENOMEM when the wait
 * gives up or VGPU_WAIT_NS pass; -ENODEV for a transport without them or
 * a device that died.
 */
int32_t vgpu_dma_frames_wait(struct virtio_gpu_device *vg, uint32_t pages, uint64_t *addr)
{
    int32_t rc = vg->dead ? -ENODEV : virtio_dma_frames(vg->vdev, pages, addr);
    int64_t until = dma_fence_now() + VGPU_WAIT_NS;
    int more = 1;

    if (rc != -ENOMEM) {
        return rc;
    }
    drm_dev_get(&vg->drm);
    while (rc == -ENOMEM && more) {
        more = vgpu_dma_wait(vg, until);
        rc = vg->dead ? -ENODEV : virtio_dma_frames(vg->vdev, pages, addr);
    }
    drm_dev_put(&vg->drm);
    return rc;
}

/**
 * A new command, as vgpu_cmd_new, for a sender that may sleep and must not
 * fail, as Linux allocates its commands with __GFP_NOFAIL: while the DMA
 * pool has no page it waits for the pages started commands hold
 * (`vgpu_dma_wait`) and asks again. NULL when the wait gives up or
 * VGPU_WAIT_NS pass. A commit's steps take commands made so before the swap
 * (`commit_cmd`).
 */
struct virtio_gpu_cmd *vgpu_cmd_new_wait(struct virtio_gpu_device *vg, struct virtqueue *vq,
                                         uint32_t type, uint32_t req_len)
{
    struct virtio_gpu_cmd *cmd = vgpu_cmd_new(vg, vq, type, req_len);
    int64_t until = dma_fence_now() + VGPU_WAIT_NS;
    int more = 1;

    if (cmd || vg->dead) {
        return cmd;
    }
    drm_dev_get(&vg->drm);
    while (!cmd && more) {
        more = vgpu_dma_wait(vg, until);
        cmd = vg->dead ? NULL : vgpu_cmd_new(vg, vq, type, req_len);
    }
    drm_dev_put(&vg->drm);
    return cmd;
}

/**
 * Give `bo` its pages from the transport (`virtio_backing_fill`), waiting
 * while the transport's memory is full but objects freed before hold some
 * of it until the device answers their UNREF, or objects closed before
 * until it answers their CTX_DETACH_RESOURCE and then their UNREF: the
 * shared region's heap is a few MiB, and a program that frees and makes
 * buffers faster than the device answers would find it full of pages
 * already let go, which an allocator waits for and does not refuse. The
 * wait wakes at each answer and polls the queues every 10 ms, for a device
 * without interrupts, and ends at SIGKILL, since a device that has stopped
 * answering would hold the caller for ever. 0; -ENOMEM once no UNREF or
 * DETACH is in flight or awaited, or the caller may not wait for one
 * (`unrefs_awaited`), and none has given anything back since the last try;
 * -EINTR at SIGKILL; or -ENODEV when the device has died, whose objects
 * take no more of the transport's pages. May sleep.
 */
static int32_t backing_fill(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo)
{
    struct unref_wait w;
    int32_t rc;

    w.vg = vg;
    for (;;) {
        w.seen = moves_now(vg);
        mutex_lock(&bo->pages_lock);
        rc = vg->dead ? -ENODEV
                      : virtio_backing_fill(vg->vdev, &bo->shmem.pages, bo->shmem.base.size);
        mutex_unlock(&bo->pages_lock);
        if (rc == 0 || rc == -ENODEV) {
            return rc;
        }
        if (vg->frees && !frees_under_way(vg) && vgpu_may_wait(vg)) {
            vgpu_frees_run(vg, VGPU_NEVER, 1);
            if (vgpu_killed()) {
                return -EINTR;
            }
            continue;
        }
        if (!unrefs_awaited(vg) || !can_sleep() || !vgpu_wake_ready) {
            if (moves_now(vg) != w.seen) {
                continue;
            }
            return -ENOMEM;
        }
        vgpu_reap(vg);
        if (vgpu_killed()) {
            return -EINTR;
        }
        if (moves_now(vg) == w.seen) {
            vgpu_kick(vg);
            vgpu_sleep(vg, unref_moved, &w, dma_fence_now() + VGPU_POLL_NS, "backing_fill");
            vgpu_reap(vg);
        }
    }
}

/**
 * Wait for the answer to `cmd`, started and marked waited, until it comes
 * or `deadline` of dma_fence_now's clock passes, as cmd_wait says: asleep
 * on the device's answers, polling the queue every 10 ms, or, before the
 * scheduler runs or before vgpu_wake is set up for a command without a
 * fence, spinning for five seconds. With VGPU_NEVER, SIGKILL ends the
 * wait too. 1 when SIGKILL ended it, else 0, the command answered or not.
 * May sleep.
 */
static int cmd_await(struct virtio_gpu_cmd *cmd, int64_t deadline)
{
    const char *killable = deadline == VGPU_NEVER ? "virtio_gpu_wait_answer" : NULL;
    int64_t next;
    uint32_t spins = 0;

    for (;;) {
        if (vgpu_enter(cmd->vg)) {
            (void)virtqueue_reap(cmd->vq);
            vgpu_exit(cmd->vg);
        }
        if (cmd_is_done(cmd)) {
            return 0;
        }
        if (can_sleep() && (cmd->fence || vgpu_wake_ready)) {
            if (dma_fence_now() >= deadline) {
                return 0;
            }
            if (killable && vgpu_killed()) {
                return 1;
            }
            next = dma_fence_now() + VGPU_POLL_NS;
            cmd_sleep(cmd, next < deadline ? next : deadline, killable);
        } else {
            if (spins++ >= (uint32_t)(VGPU_WAIT_NS / 1000 / VGPU_SPIN_US)) {
                return 0;
            }
            k_udelay(VGPU_SPIN_US);
        }
    }
}

/**
 * Wait for the answer to `cmd`, started for a waiter (`cmd_start`), copy
 * up to `out_len` bytes of the answer to `out` (NULL for none) and free it.
 * The wait sleeps until an answer comes (cmd_sleep), polling the queue
 * every 10 ms in case the device has no interrupt, or spins before the
 * scheduler runs. Returns the answer's error (`answer_error`), or
 * -ETIMEDOUT when none came by `deadline` of dma_fence_now's clock, or in
 * five seconds before the scheduler runs; the command is then left to the
 * reaper, for the answer that may yet come.
 * With VGPU_NEVER a sleeping wait ends with the answer, with the device's
 * death, which completes every command, or at SIGKILL, as Linux's waits
 * for the device's fences in an ioctl end at a signal, with -EINTR and the
 * command left to the reaper as on -ETIMEDOUT, or with `keep` still the
 * caller's to take again: a device that has stopped answering would
 * otherwise hold the caller in the state D for ever, which no signal ends.
 * A command without a fence is waited for as one with one, once vgpu_wake
 * is set up (`cmd_sleep`). A command with response pages stays with the
 * caller after completion. With `got`, an answer shorter than `out_len` is
 * copied as it is and its length put in `*got`; without, it is -EIO. The
 * profiling build records the wait in the events as the command's `event`
 * (`vgpu_cmd_event`), or as its type. May sleep.
 */
static int32_t cmd_take(struct virtio_gpu_cmd *cmd, void *out, uint32_t out_len, uint32_t *got,
                        int64_t deadline, int keep)
{
    struct virtio_gpu_device *vg = cmd->vg;
    uint32_t flags, type = cmd_req(cmd, struct virtio_gpu_ctrl_hdr)->type;
    int32_t rc;
    int killed;
#ifdef RACH2_VGPU_PROFILE
    struct vgpu_profile_row *row;
    int64_t start = rtc_monotonic_ns();
#endif

    killed = cmd_await(cmd, deadline);
    flags = spin_lock_irqsave(&vg->lock);
#ifdef RACH2_VGPU_PROFILE
    row = profile_row(vg, type);
    if (row) {
        int64_t end = rtc_monotonic_ns();

        row->waits++;
        row->wait_ns += end - start;
        event_put(
            vg, cmd->event ? cmd->event : type, start, end, event_tid(),
            type == VGS_CMD_BACKING
                ? (uint32_t)(((const struct vgs_backing
                                   *)(const void *)(cmd->page + sizeof(struct virtio_gpu_ctrl_hdr)))
                                 ->size >>
                             10)
                : 0);
    }
#endif
    if (!cmd->done) {
        if (!keep || !killed) {
            cmd->waited = 0;
        }
        spin_unlock_irqrestore(&vg->lock, flags);
        if (killed) {
            klog(KLOG_WARN, "virtio_gpu", "command 0x%x: no answer before SIGKILL", type);
            return -EINTR;
        }
        klog(KLOG_ERR, "virtio_gpu", "command 0x%x: no answer in 5 s", type);
        return -ETIMEDOUT;
    }
    spin_unlock_irqrestore(&vg->lock, flags);
    rc = answer_error(cmd->resp_type);
    if (rc != 0 && cmd->resp_type) {
        klog(KLOG_WARN, "virtio_gpu", "command 0x%x: error 0x%x", type, cmd->resp_type);
    }
    if (rc == 0 && out && got && out_len > cmd->response_len) {
        out_len = cmd->response_len;
    }
    if (rc == 0 && out && out_len > cmd->response_len) {
        rc = -EIO;
    }
    if (rc == 0 && out) {
        k_memcpy(out, cmd->page + VIRTIO_GPU_RESP_OFF, out_len);
    }
    if (got) {
        *got = rc == 0 && out ? out_len : 0;
    }
    if (!cmd->response_size) {
        vgpu_cmd_free(cmd);
    }
    return rc;
}

/** Start `cmd` for a waiter, who takes its answer and frees it
 * (`cmd_take`); the reaper leaves it alone. */
static void cmd_start(struct virtio_gpu_cmd *cmd)
{
    cmd->waited = 1;
    cmd_submit(cmd);
}

/** Start `cmd` and take its answer (`cmd_take`). May sleep. */
static int32_t cmd_wait(struct virtio_gpu_cmd *cmd, void *out, uint32_t out_len, uint32_t *got,
                        int64_t deadline)
{
    cmd_start(cmd);
    return cmd_take(cmd, out, out_len, got, deadline, 0);
}

int32_t vgpu_cmd_send_wait(struct virtio_gpu_cmd *cmd, void *out, uint32_t out_len)
{
    return cmd_wait(cmd, out, out_len, NULL, dma_fence_now() + VGPU_WAIT_NS);
}

int32_t vgpu_cmd_send_wait_map(struct virtio_gpu_cmd *cmd, void *out, uint32_t out_len,
                               uint32_t *got)
{
    return cmd_wait(cmd, out, out_len, got, VGPU_NEVER);
}

void vgpu_cmd_send_waited(struct virtio_gpu_cmd *cmd)
{
    cmd_start(cmd);
}

int32_t vgpu_cmd_take_map(struct virtio_gpu_cmd *cmd, void *out, uint32_t out_len, uint32_t *got)
{
    return cmd_take(cmd, out, out_len, got, VGPU_NEVER, 1);
}

void vgpu_cmd_event(struct virtio_gpu_cmd *cmd, uint32_t event)
{
#ifdef RACH2_VGPU_PROFILE
    cmd->event = event;
#else
    (void)cmd;
    (void)event;
#endif
}

void vgpu_cmd_give_up(struct virtio_gpu_cmd *cmd)
{
    struct virtio_gpu_device *vg = cmd->vg;
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    int done = cmd->done;

    if (!done) {
        cmd->waited = 0;
    }
    spin_unlock_irqrestore(&vg->lock, flags);
    if (done) {
        vgpu_cmd_free(cmd);
    }
}

/** Start `cmd` with nobody waiting; the reaper runs `complete`, if any, with
 * `arg` in the command, and frees it. */
void vgpu_cmd_send(struct virtio_gpu_cmd *cmd, void (*complete)(struct virtio_gpu_cmd *), void *arg)
{
    cmd->complete = complete;
    cmd->arg = arg;
    cmd_submit(cmd);
}

void vgpu_cmd_queue(struct virtio_gpu_cmd *cmd)
{
    cmd->quiet = 1;
    vgpu_cmd_send(cmd, NULL, NULL);
}

void vgpu_cmd_send_quiet(struct virtio_gpu_cmd *cmd, void (*complete)(struct virtio_gpu_cmd *),
                         void *arg)
{
    cmd->quiet = 1;
    vgpu_cmd_send(cmd, complete, arg);
}

/* ---- The commands ---- */

/** The device's rectangle of `w` by `h` pixels at `x`, `y`. */
static struct virtio_gpu_rect rect_of(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    struct virtio_gpu_rect r;

    r.x = x;
    r.y = y;
    r.width = w;
    r.height = h;
    return r;
}

/** The device's rectangle of the core's `d`, whose corners are ordered. */
static struct virtio_gpu_rect rect_of_drm(const struct drm_rect *d)
{
    return rect_of((uint32_t)d->x1, (uint32_t)d->y1, (uint32_t)(d->x2 - d->x1),
                   (uint32_t)(d->y2 - d->y1));
}

/** GET_DISPLAY_INFO: each scanout's rectangle and whether it is enabled,
 * into the outputs. 0, or the command's error. May sleep. */
static int32_t vgpu_get_display_info(struct virtio_gpu_device *vg)
{
    struct virtio_gpu_resp_display_info *resp;
    struct virtio_gpu_cmd *cmd;
    uint32_t i;
    int32_t rc;

    resp = (struct virtio_gpu_resp_display_info *)kmalloc(sizeof(*resp));
    cmd = resp ? vgpu_cmd_new(vg, vg->ctrlq, VIRTIO_GPU_CMD_GET_DISPLAY_INFO,
                              sizeof(struct virtio_gpu_ctrl_hdr))
               : NULL;
    if (!cmd) {
        kfree(resp);
        return -ENOMEM;
    }
    rc = vgpu_cmd_send_wait(cmd, resp, sizeof(*resp));
    if (rc == 0 && resp->hdr.type == VIRTIO_GPU_RESP_OK_DISPLAY_INFO) {
        mutex_lock(&vg->display_lock);
        for (i = 0; i < vg->num_scanouts; i++) {
            vg->outputs[i].info = resp->pmodes[i];
        }
        mutex_unlock(&vg->display_lock);
        for (i = 0; i < vg->num_scanouts; i++) {
            if (resp->pmodes[i].enabled) {
                klog(KLOG_INFO, "virtio_gpu", "display: scanout %u: %ux%u+%u+%u", i,
                     resp->pmodes[i].r.width, resp->pmodes[i].r.height, resp->pmodes[i].r.x,
                     resp->pmodes[i].r.y);
            } else {
                klog(KLOG_INFO, "virtio_gpu", "display: scanout %u: disabled", i);
            }
        }
    }
    kfree(resp);
    return rc;
}

/** GET_EDID of scanout `i` into its output, none when the device answers
 * with no EDID. 0, or the command's error. May sleep. */
static int32_t vgpu_get_edid(struct virtio_gpu_device *vg, uint32_t i)
{
    struct virtio_gpu_output *o = &vg->outputs[i];
    struct virtio_gpu_resp_edid *resp;
    struct virtio_gpu_cmd *cmd;
    int32_t rc;

    resp = (struct virtio_gpu_resp_edid *)kmalloc(sizeof(*resp));
    cmd = resp ? vgpu_cmd_new(vg, vg->ctrlq, VIRTIO_GPU_CMD_GET_EDID,
                              sizeof(struct virtio_gpu_cmd_get_edid))
               : NULL;
    if (!cmd) {
        kfree(resp);
        return -ENOMEM;
    }
    cmd_req(cmd, struct virtio_gpu_cmd_get_edid)->scanout = i;
    rc = vgpu_cmd_send_wait(cmd, resp, sizeof(*resp));
    mutex_lock(&vg->display_lock);
    o->edid_len = 0;
    if (rc == 0 && resp->hdr.type == VIRTIO_GPU_RESP_OK_EDID) {
        o->edid_len = resp->size <= sizeof(o->edid) ? resp->size : sizeof(o->edid);
        k_memcpy(o->edid, resp->edid, o->edid_len);
    }
    mutex_unlock(&vg->display_lock);
    kfree(resp);
    return rc;
}

/** Read every scanout's EDID, when the device gives them, and then the
 * displays, as Linux asks for them at probe and on a display change. Each
 * query may sleep, and a device found dead after one is asked nothing
 * more. The caller holds a reference on the device. */
static void vgpu_read_displays(struct virtio_gpu_device *vg)
{
    uint32_t i;

    if (!vg->num_scanouts) {
        return;
    }
    for (i = 0; vg->has_edid && i < vg->num_scanouts && !vg->dead; i++) {
        (void)vgpu_get_edid(vg, i);
    }
    if (!vg->dead) {
        (void)vgpu_get_display_info(vg);
    }
}

/**
 * A command of `type` and `req_len` bytes on queue `vq` for a step of the
 * commit `state`, not yet started: one of those `vgpu_commit_prepare` made,
 * with no fence on the cursor queue, as vgpu_cmd_new gives none there. NULL
 * only for the commit of a device that is unplugged, which prepares none, when
 * a new one finds no memory. Process context.
 */
static struct virtio_gpu_cmd *commit_cmd(struct drm_atomic_state *state, struct virtqueue *vq,
                                         uint32_t type, uint32_t req_len)
{
    struct virtio_gpu_device *vg = to_vg(state->dev);
    struct virtio_gpu_cmd *cmd = (struct virtio_gpu_cmd *)state->commit_cmds;

    if (!cmd) {
        return vgpu_cmd_new(vg, vq, type, req_len);
    }
    state->commit_cmds = cmd->next;
    cmd->next = NULL;
    cmd->vq = vq;
    cmd_req(cmd, struct virtio_gpu_ctrl_hdr)->type = type;
    cmd->sg[0].len = req_len;
    if (vq != vg->ctrlq) {
        vgpu_cmd_unfence(cmd);
    }
    return cmd;
}

/** SET_SCANOUT: scanout `scanout` shows rectangle `r` of resource `res`, or
 * nothing for 0. Unfenced and not waited for, as Linux's
 * virtio_gpu_cmd_set_scanout. Without `notify` it is queued for the notify
 * of the flush that follows it (vgpu_cmd_queue). A step of the commit
 * `state`: may sleep. */
static void vgpu_set_scanout(struct drm_atomic_state *state, uint32_t scanout, uint32_t res,
                             struct virtio_gpu_rect r, int notify)
{
    struct virtio_gpu_cmd *cmd =
        commit_cmd(state, to_vg(state->dev)->ctrlq, VIRTIO_GPU_CMD_SET_SCANOUT,
                   sizeof(struct virtio_gpu_set_scanout));
    struct virtio_gpu_set_scanout *req;

    if (!cmd) {
        klog(KLOG_WARN, "virtio_gpu", "scanout %u: no memory for SET_SCANOUT", scanout);
        return;
    }
    vgpu_cmd_unfence(cmd);
    req = cmd_req(cmd, struct virtio_gpu_set_scanout);
    req->scanout_id = scanout;
    req->resource_id = res;
    req->r = r;
    if (notify) {
        vgpu_cmd_send(cmd, NULL, NULL);
    } else {
        vgpu_cmd_queue(cmd);
    }
}

/**
 * SET_SCANOUT_BLOB, Linux's virtio_gpu_cmd_set_scanout_blob: scanout
 * `scanout` shows rectangle `r` of the blob `bo` read as the framebuffer
 * `fb`, XRGB8888 alone, which the device calls B8G8R8X8. Unfenced and not
 * waited for, as Linux's, and queued for the flush that follows it
 * (vgpu_cmd_queue). A step of the commit `state`: may sleep.
 */
static void vgpu_set_scanout_blob(struct drm_atomic_state *state, uint32_t scanout,
                                  struct virtio_gpu_object *bo, const struct drm_framebuffer *fb,
                                  struct virtio_gpu_rect r)
{
    struct virtio_gpu_cmd *cmd =
        commit_cmd(state, to_vg(state->dev)->ctrlq, VIRTIO_GPU_CMD_SET_SCANOUT_BLOB,
                   sizeof(struct virtio_gpu_set_scanout_blob));
    struct virtio_gpu_set_scanout_blob *req;
    int i;

    if (!cmd) {
        klog(KLOG_WARN, "virtio_gpu", "scanout %u: no memory for SET_SCANOUT_BLOB", scanout);
        return;
    }
    vgpu_cmd_unfence(cmd);
    req = cmd_req(cmd, struct virtio_gpu_set_scanout_blob);
    req->scanout_id = scanout;
    req->resource_id = bo->res_id;
    req->format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
    req->width = fb->width;
    req->height = fb->height;
    for (i = 0; i < 4; i++) {
        req->strides[i] = fb->pitches[i];
        req->offsets[i] = fb->offsets[i];
    }
    req->r = r;
    vgpu_cmd_queue(cmd);
}

/** Make `cmd`, new, a TRANSFER_TO_HOST_2D of rectangle `r` of resource `res`,
 * whose first pixel lies `offset` bytes into its backing. Returns `cmd`, not
 * yet started, and NULL for NULL, a command there was no memory for. */
static struct virtio_gpu_cmd *vgpu_transfer_fill(struct virtio_gpu_cmd *cmd, uint32_t res,
                                                 uint64_t offset, struct virtio_gpu_rect r)
{
    struct virtio_gpu_transfer_to_host_2d *req;

    if (cmd) {
        req = cmd_req(cmd, struct virtio_gpu_transfer_to_host_2d);
        req->resource_id = res;
        req->offset = offset;
        req->r = r;
        /* Every 2D format of virtio-gpu has 4 bytes a pixel. */
        cmd->copied = (uint64_t)r.width * r.height * 4u;
    }
    return cmd;
}

/** The TRANSFER_TO_HOST_2D of `vgpu_transfer_fill` for a step of the commit
 * `state` (`commit_cmd`). */
static struct virtio_gpu_cmd *commit_transfer(struct drm_atomic_state *state, uint32_t res,
                                              uint64_t offset, struct virtio_gpu_rect r)
{
    return vgpu_transfer_fill(commit_cmd(state, to_vg(state->dev)->ctrlq,
                                         VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D,
                                         sizeof(struct virtio_gpu_transfer_to_host_2d)),
                              res, offset, r);
}

/**
 * RESOURCE_FLUSH of rectangle `r` of resource `res` to the scanouts that
 * show it, unfenced and not waited for, as Linux's
 * virtio_gpu_resource_flush sends it for a framebuffer that is not a dumb
 * guest blob, which Rach2's dumb buffers never are. The device runs the
 * queue in order, so the flush shows what the commands before it drew; a
 * commit that waited for a fenced flush would hold back its event until
 * QEMU's next poll of virgl's fences (vgpu_cmd_unfence) on every frame.
 * Its notify carries the commands the plane update queued before it, and is
 * made even when the flush has no memory. A step of the commit `state`: may
 * sleep.
 */
static void vgpu_flush(struct drm_atomic_state *state, uint32_t res, struct virtio_gpu_rect r)
{
    struct virtio_gpu_device *vg = to_vg(state->dev);
    struct virtio_gpu_cmd *cmd = commit_cmd(state, vg->ctrlq, VIRTIO_GPU_CMD_RESOURCE_FLUSH,
                                            sizeof(struct virtio_gpu_resource_flush));
    struct virtio_gpu_resource_flush *req;

    if (!cmd) {
        klog(KLOG_WARN, "virtio_gpu", "resource %u: no memory for the flush", res);
        vgpu_kick(vg);
        return;
    }
    vgpu_cmd_unfence(cmd);
    req = cmd_req(cmd, struct virtio_gpu_resource_flush);
    req->resource_id = res;
    req->r = r;
    vgpu_cmd_send(cmd, NULL, NULL);
}

/** The memory entry slot `n` of a request of `req` bytes: after the
 * request in the command's page for the first ones, then in the extra
 * pages, the next of which is taken when `n` first reaches it. NULL with no
 * memory or past VIRTIO_GPU_CMD_EXTRA pages. */
static struct virtio_gpu_mem_entry *entry_slot(struct virtio_gpu_cmd *cmd, uint32_t req, uint32_t n)
{
    struct virtio_gpu_mem_entry *inl = (struct virtio_gpu_mem_entry *)(void *)(cmd->page + req);
    uint32_t k;

    if (n < VIRTIO_GPU_INLINE_ENTS(req)) {
        return &inl[n];
    }
    n -= VIRTIO_GPU_INLINE_ENTS(req);
    k = n / (uint32_t)VIRTIO_GPU_PAGE_ENTS;
    if (k >= VIRTIO_GPU_CMD_EXTRA) {
        return NULL;
    }
    if (k == cmd->nextra) {
        cmd->extra[k] = vgpu_dma_alloc_wait(cmd->vg, PAGE_SIZE, &cmd->extra_addr[k]);
        if (!cmd->extra[k]) {
            return NULL;
        }
        cmd->nextra++;
    }
    return (struct virtio_gpu_mem_entry *)cmd->extra[k] + n % (uint32_t)VIRTIO_GPU_PAGE_ENTS;
}

/**
 * Follow the request of `cmd`, ATTACH_BACKING or CREATE_BLOB, with the
 * memory entries of `bo`'s pages, each page given now, from the memory the
 * transport's device reaches where it has its own (`backing_fill`), runs of
 * pages adjacent in the device's addresses as one entry, and set its
 * segments; their count goes in *n. 0; -ENOMEM, -EINVAL for an imported
 * page the device cannot reach, -E2BIG for a chain of more segments than
 * the queue takes, -EINTR at SIGKILL while the pages were waited for, or
 * -ENODEV when the device died meanwhile. May sleep.
 */
int32_t vgpu_backing_entries(struct virtio_gpu_cmd *cmd, struct virtio_gpu_object *bo, uint32_t *n)
{
    struct virtio_gpu_mem_entry *e = NULL;
    uint32_t pages = (uint32_t)(bo->shmem.base.size >> PAGE_SHIFT), p, k, left;
    uint32_t req = cmd->sg[0].len, inl = VIRTIO_GPU_INLINE_ENTS(req);
    struct virtio_dev *vdev = cmd->vg->vdev;
    uintptr_t phys;
    uint64_t addr;
    int32_t rc;

    *n = 0;
    if (!bo->shmem.base.import && pages && !shmem_resident(&bo->shmem.pages, 0) &&
        (rc = backing_fill(cmd->vg, bo)) != 0) {
        return rc;
    }
    for (p = 0; p < pages; p++) {
        phys = drm_gem_shmem_page(&bo->shmem, p);
        if (!phys) {
            return -ENOMEM;
        }
        if (virtio_dma_addr(vdev, phys, &addr) != 0) {
            return cmd->vg->dead ? -ENODEV : -EINVAL;
        }
        if (e && e->addr + e->length == addr && e->length <= 0xFFFFFFFFu - PAGE_SIZE) {
            e->length += PAGE_SIZE;
            continue;
        }
        e = entry_slot(cmd, req, *n);
        if (!e) {
            return *n >= inl + VIRTIO_GPU_CMD_EXTRA * VIRTIO_GPU_PAGE_ENTS ? -E2BIG : -ENOMEM;
        }
        e->addr = addr;
        e->length = PAGE_SIZE;
        e->padding = 0;
        (*n)++;
    }
    if (cmd->vg->dead) {
        return -ENODEV;
    }
    k = *n < inl ? *n : inl;
    cmd->sg[0].len += k * (uint32_t)sizeof(struct virtio_gpu_mem_entry);
    left = *n - k;
    for (k = 0; k < cmd->nextra; k++) {
        uint32_t here = left < VIRTIO_GPU_PAGE_ENTS ? left : (uint32_t)VIRTIO_GPU_PAGE_ENTS;

        cmd->sg[1 + k].addr = cmd->extra_addr[k];
        cmd->sg[1 + k].len = here * (uint32_t)sizeof(struct virtio_gpu_mem_entry);
        left -= here;
    }
    cmd->nout = 1 + cmd->nextra;
    /* The answer's segment, as cmd_submit sets it, so that the chain is
     * judged whole, as cmd_submit judges it before it refuses one. */
    cmd->sg[cmd->nout].addr = cmd->addr + VIRTIO_GPU_RESP_OFF;
    cmd->sg[cmd->nout].len = PAGE_SIZE - VIRTIO_GPU_RESP_OFF;
    rc = vgpu_chain_fits(cmd);
    return rc < 0 ? rc : rc ? 0 : -E2BIG;
}

/**
 * An ATTACH_BACKING of `bo`'s pages to its resource `res`, not yet started
 * (`vgpu_backing_entries`). NULL with that function's error in *err.
 */
static struct virtio_gpu_cmd *vgpu_attach_cmd(struct virtio_gpu_device *vg,
                                              struct virtio_gpu_object *bo, uint32_t res,
                                              int32_t *err)
{
    struct virtio_gpu_cmd *cmd =
        vgpu_cmd_new_wait(vg, vg->ctrlq, VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING,
                          sizeof(struct virtio_gpu_resource_attach_backing));
    struct virtio_gpu_resource_attach_backing *req;
    uint32_t n;

    *err = -ENOMEM;
    if (!cmd) {
        return NULL;
    }
    *err = vgpu_backing_entries(cmd, bo, &n);
    if (*err != 0) {
        vgpu_cmd_free(cmd);
        return NULL;
    }
    req = cmd_req(cmd, struct virtio_gpu_resource_attach_backing);
    req->resource_id = res;
    req->nr_entries = n;
    return cmd;
}

/* ------------------------------------------------------------------------
 * Resource ids
 */

/** The lowest free resource id from 1, now taken, or 0 when all are. */
uint32_t vgpu_res_id_get(struct virtio_gpu_device *vg)
{
    uint32_t i, id = 0, flags = spin_lock_irqsave(&vg->lock);

    for (i = 0; i < VIRTIO_GPU_MAX_RESOURCES / 32 && !id; i++) {
        if (vg->res_ids[i] != 0xFFFFFFFFu) {
            uint32_t b = 0;

            while (vg->res_ids[i] & (1u << b)) {
                b++;
            }
            vg->res_ids[i] |= 1u << b;
            id = i * 32 + b + 1;
        }
    }
    spin_unlock_irqrestore(&vg->lock, flags);
    return id;
}

/** Give back resource id `id`. */
void vgpu_res_id_put(struct virtio_gpu_device *vg, uint32_t id)
{
    uint32_t flags;

    if (id >= 1 && id <= VIRTIO_GPU_MAX_RESOURCES) {
        flags = spin_lock_irqsave(&vg->lock);
        vg->res_ids[(id - 1) / 32] &= ~(1u << ((id - 1) % 32));
        spin_unlock_irqrestore(&vg->lock, flags);
    }
}

/* ------------------------------------------------------------------------
 * Buffer objects
 */

/** Whether `bo` has a deferred backing not yet taken (`back_ask`), whose
 * pages it has not got: a fault or an importer finds none, since the
 * mmap and the export take it first (`vgpu_backing_settle`). */
static int obj_unbacked(struct virtio_gpu_object *bo)
{
    struct virtio_gpu_device *vg = to_vg(bo->shmem.base.dev);
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    int pending = bo->back_ask != NULL;

    spin_unlock_irqrestore(&vg->lock, flags);
    return pending;
}

/** The error of `bo`'s deferred backing whose take failed (`back_err`),
 * which keeps it from use; 0 for any other object, its backing not yet
 * taken among them. Never sleeps, so that the display's checks may ask
 * under the mode lock. */
static int32_t obj_failed(struct virtio_gpu_object *bo)
{
    struct virtio_gpu_device *vg = to_vg(bo->shmem.base.dev);
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    int32_t err = bo->back_err;

    spin_unlock_irqrestore(&vg->lock, flags);
    return err;
}

/** The frame of page `pgoff` of `bo`, given on the first touch, under
 * `pages_lock`: 0 past its end, before a deferred backing is taken, or with
 * no memory. */
static uintptr_t obj_frame(struct virtio_gpu_object *bo, uint32_t pgoff)
{
    uintptr_t p;

    if (obj_unbacked(bo)) {
        return 0;
    }
    mutex_lock(&bo->pages_lock);
    p = drm_gem_shmem_page(&bo->shmem, pgoff);
    mutex_unlock(&bo->pages_lock);
    return p;
}

/** A mapping's page of an object: its frame, given on the first touch;
 * none past its end, or before a deferred backing is taken. An unplugged
 * device's objects keep their frames until each is freed, and a mapping
 * that the unplug revoked takes its page again here at the next touch, as
 * Linux's shmem helper serves a fault without asking for the device: a
 * program that drew through a GPU that was reset goes on, its ioctls
 * failing with ENODEV, where SIGBUS would end it. */
static int obj_vm_page(void *obj, uint32_t pgoff, uintptr_t *phys)
{
    uintptr_t p = obj_frame((struct virtio_gpu_object *)obj, pgoff);

    if (!p) {
        return -1;
    }
    *phys = p;
    return 0;
}

/** A mapping's release of its reference to the object. */
static void obj_vm_put(void *obj)
{
    drm_gem_object_put((struct drm_gem_object *)obj);
}

static const struct vm_device_ops vgpu_vm_ops = {obj_vm_page, obj_vm_put, NULL, 0,
                                                 drm_gem_object_spaces};

/** The `mmap` of an object: a device region over its frames, cached, as
 * Linux maps virtio-gpu's shmem objects, once a deferred backing is taken
 * (`vgpu_backing_settle`), which VIRTGPU_MAP has done before an mmap of
 * its offset; that take's error refuses the mapping. */
static int32_t obj_mmap(struct drm_gem_object *obj, vma_t *vma)
{
    int32_t rc =
        vgpu_backing_settle(to_vg(obj->dev), (struct virtio_gpu_object *)obj, VGPU_SETTLE_MAP);

    return rc ? rc : vm_device_map(vma, &vgpu_vm_ops, obj, 0u);
}

/** An object's frame for a PRIME importer, served after an unplug too, as
 * `obj_vm_page` serves the object's own mappings; none before a deferred
 * backing is taken, which the export does first (`obj_export`). */
static uintptr_t obj_page(struct drm_gem_object *obj, uint32_t pgoff)
{
    return obj_frame((struct virtio_gpu_object *)obj, pgoff);
}

/** The `export` of an object: take a deferred backing (`vgpu_backing_settle`)
 * before PRIME exports it, so that an importer reaches its final pages. */
static int32_t obj_export(struct drm_gem_object *obj)
{
    return vgpu_backing_settle(to_vg(obj->dev), (struct virtio_gpu_object *)obj,
                               VGPU_SETTLE_EXPORT);
}

/** Free an object's frames, after giving back to the transport what it
 * gave for them (`virtio_backing_release`); the object stays, with none. */
void vgpu_obj_pages_free(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo)
{
    if (!bo->shmem.base.import) {
        virtio_backing_release(vg->vdev, &bo->shmem.pages);
    }
    shmem_free(&bo->shmem.pages);
}

/** Whether nobody uses the queues of the dead device `arg`; a wait's
 * condition. */
static int device_unused(void *arg)
{
    struct virtio_gpu_device *vg = (struct virtio_gpu_device *)arg;
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    int unused = vg->users == 0;

    spin_unlock_irqrestore(&vg->lock, flags);
    return unused;
}

/** Whether the dead device `arg` has been stopped; a wait's condition. */
static int device_stopped(void *arg)
{
    struct virtio_gpu_device *vg = (struct virtio_gpu_device *)arg;
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    int stopped = vg->stopped;

    spin_unlock_irqrestore(&vg->lock, flags);
    return stopped;
}

/** Wait until `cond` holds of the dead device `vg`, whatever its state:
 * asleep, or spinning before the scheduler runs. */
static void dead_wait(struct virtio_gpu_device *vg, int (*cond)(void *arg))
{
    while (!cond(vg)) {
        if (can_sleep() && kirq_enabled() && vgpu_wake_ready) {
            (void)wq_wait_event_nointr(&vgpu_wake, cond, vg);
        } else {
            k_udelay(VGPU_SPIN_US);
        }
    }
}

/** Free an object's frames, its piece of host-visible memory, its resource
 * id and its record, and count it freed (`moves`). On a dead device that is
 * being stopped it first waits for the reset, before which the host may
 * still use the frames. May sleep. */
static void obj_release(struct virtio_gpu_object *bo)
{
    struct virtio_gpu_device *vg = to_vg(bo->shmem.base.dev);
    uint32_t flags;
    int wake;

    if (vg->dead) {
        dead_wait(vg, device_stopped);
    }
    vgpu_blob_release(vg, bo);
    vgpu_count_objects(-1);
    if (bo->res_id) {
        vgpu_res_id_put(vg, bo->res_id);
    }
    vgpu_obj_pages_free(vg, bo);
    kfree(bo);
    flags = spin_lock_irqsave(&vg->lock);
    vg->moves++;
    wake = vg->sleepers != 0;
    spin_unlock_irqrestore(&vg->lock, flags);
    if (wake) {
        wake_all();
    }
}

/**
 * The host has let go of an object's resource: free the object, and drop
 * the hold its UNREF kept on the device. An answer of an invalid resource id
 * says the host has no resource of that id, so it holds none of the
 * object's frames, as when its CREATE_BLOB failed after the host's render
 * server died; the object is freed and the device goes on, as Linux's
 * virtio_gpu_cmd_unref_cb frees it whatever the answer. Any other error may
 * leave the host holding the frames, so the device is lost (`vgpu_lose`),
 * which resets it and stops its DMA before they are freed. The count of
 * UNREFs in flight drops once the object's memory is free, so that a sender
 * that waits for it finds one of the two.
 */
static void unref_done(struct virtio_gpu_cmd *cmd)
{
    struct virtio_gpu_object *bo = (struct virtio_gpu_object *)cmd->arg;
    struct drm_device *dev = bo->shmem.base.dev;
    uint32_t flags;

    if (cmd->resp_type != VIRTIO_GPU_RESP_OK_NODATA &&
        cmd->resp_type != VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID && !cmd->vg->dead) {
        vgpu_lose(cmd->vg);
    }
    obj_release(bo);
    flags = spin_lock_irqsave(&cmd->vg->lock);
    cmd->vg->unrefs--;
    spin_unlock_irqrestore(&cmd->vg->lock, flags);
    drm_dev_put(dev);
}

/** Let go of `bo`'s deferred backing not yet taken, at its free, or on a
 * dead device, where every later take then fails with -ENODEV: the ask goes
 * to the reaper, and the UNREF that follows it on the queue has the device
 * let the backing go. A take under way, which only the latter may meet,
 * ends by itself with the dead device's error. Never sleeps. */
static void backing_forget(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo)
{
    struct virtio_gpu_cmd *ask;
    uint32_t flags = spin_lock_irqsave(&vg->lock);

    ask = bo->back_taking ? NULL : bo->back_ask;
    if (ask) {
        bo->back_ask = NULL;
        bo->back_err = -ENODEV;
        vg->back_held -= ask->held;
        ask->back_bo = NULL;
    }
    back_refused_unlist(vg, bo);
    spin_unlock_irqrestore(&vg->lock, flags);
    if (ask) {
        vgpu_cmd_give_up(ask);
    }
}

/** Queue the UNMAP_BLOB and the RESOURCE_UNREF of `bo`, which goes with its
 * answer (`unref_done`): 1, or 0 for a dead device, or one lost here for
 * want of memory, whose reset lets go of the backing. May sleep. */
static int unref_send(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo)
{
    struct virtio_gpu_cmd *cmd;
    uint32_t flags;

    if (vg->dead) {
        return 0;
    }
    cmd = vgpu_cmd_new_wait(vg, vg->ctrlq, VIRTIO_GPU_CMD_RESOURCE_UNREF,
                            sizeof(struct virtio_gpu_resource_unref));
    if (cmd && bo->host_visible && vgpu_blob_unmap(vg, bo) != 0) {
        vgpu_cmd_free(cmd);
        cmd = NULL;
    }
    if (!cmd) {
        if (!vg->dead) {
            klog(KLOG_WARN, "virtio_gpu", "resource %u: no memory for UNREF; reset", bo->res_id);
            vgpu_lose(vg);
        }
        return 0;
    }
    vgpu_cmd_unfence(cmd);
    cmd_req(cmd, struct virtio_gpu_resource_unref)->resource_id = bo->res_id;
    drm_dev_get(&vg->drm);
    flags = spin_lock_irqsave(&vg->lock);
    vg->unrefs++;
    spin_unlock_irqrestore(&vg->lock, flags);
    if (pass_under_way(vg, VGPU_PASS_REAP | VGPU_PASS_FREES, 0)) {
        vgpu_cmd_send_quiet(cmd, unref_done, bo);
    } else {
        vgpu_cmd_send(cmd, unref_done, bo);
    }
    return 1;
}

/**
 * The `free` of an object, after its last reference: UNMAP_BLOB for a blob
 * placed in host-visible memory, then RESOURCE_UNREF, which also detaches
 * the backing and the resource from every context, and the frames and the
 * piece freed once the host has answered, since until then it may use
 * them, as Linux's virtio_gpu_free_object and virtio_gpu_vram_free do;
 * frames that are the VM's own are let go before, since the VM keeps them.
 * The contexts' records of the resource are forgotten: each file's close
 * of its last handle has detached it (`vgpu_obj_close`). A caller that may
 * sleep first waits for room (`vgpu_room`), since an exit frees every
 * buffer of the program at once. A free under the mode lock goes straight
 * to the bounded allocation for the UNREF, so dropping a framebuffer
 * cannot hold that lock in the room wait. The worker's frees
 * (`vgpu_frees_run`) and the reaper's queue UNREFs and notify once at the
 * end, since QEMU stops the processor while it runs the queue for each
 * notify. The UNREF goes without a fence, as Linux's, so that QEMU answers
 * it as soon as it has run it (`vgpu_cmd_unfence`). If allocation fails,
 * the device is lost (`vgpu_lose`), which resets it before the object is
 * freed.
 */
void vgpu_obj_free(struct drm_gem_object *obj)
{
    struct virtio_gpu_object *bo = (struct virtio_gpu_object *)obj;
    struct virtio_gpu_device *vg = to_vg(obj->dev);
    struct vgpu_pass pass;

    pass_begin(vg, &pass, VGPU_PASS_FREE);
    if (!mutex_held(&vg->drm.mode_lock)) {
        (void)vgpu_room(vg, 0);
    }
    backing_forget(vg, bo);
    vgpu_resource_forget(vg, bo);
    /* The device's pages go before the UNMAP_BLOB or UNREF that lets it
     * unpin them, since the VM may give a page it unpinned to the next
     * backing or page list at once, and a frame this kernel still holds a
     * reference on is not the VM's alone (`paging_user_ram_frames`); no
     * mapping is left to take away, since each held a reference. */
    vgpu_blob_pages_drop(vg, bo, 0);
    if (bo->vm_pages) {
        vgpu_obj_pages_free(vg, bo);
    }
    if (!bo->res_id || !unref_send(vg, bo)) {
        obj_release(bo);
    }
    pass_end(vg, &pass, 0);
}

/**
 * Attach the object's resource to the 3D context of `file`, which has just
 * got a handle to it, as Linux's virtio_gpu_gem_object_open: so that a
 * buffer another file made, imported by PRIME or opened by name, is the
 * context's to use, as Venus asks when it imports memory. On a device
 * without CONTEXT_INIT it first makes the file's default context, as Linux
 * does, unless the caller holds the mode lock, as GETFB does, since the
 * context's lock is ordered before it (`vgpu_context_create`): the context
 * is then made, and the buffer attached, at its first use, which attaches
 * every buffer it names. A file without a context yet on a device with it,
 * or a device without virgl, attaches nothing. 0, or -ENOMEM.
 */
int32_t vgpu_obj_open(struct drm_gem_object *obj, struct drm_file *file)
{
    struct virtio_gpu_device *vg = to_vg(obj->dev);
    int32_t rc;

    if (!vg->has_virgl) {
        return 0;
    }
    rc = vg->has_context_init || mutex_held(&vg->drm.mode_lock) ? 0 : vgpu_context_ensure(vg, file);
    if (rc == -ENOMEM) {
        return rc;
    }
    rc = vgpu_context_attach(vg, file, vgpu_bo(obj));
    return rc == -ENOMEM ? rc : 0;
}

static const struct drm_gem_object_funcs vgpu_obj_funcs = {
    vgpu_obj_free, obj_mmap, NULL,          NULL,           obj_page,
    NULL,          NULL,     vgpu_obj_open, vgpu_obj_close, obj_export};

/**
 * Make `bo`, zeroed, an object of `vg` of `size` bytes, a whole number of
 * pages: of shmem pages, given as they are first asked for, or with `host`
 * of host memory alone, which has none. One reference, the caller's; no
 * resource id yet. The device's list has it last, since a walk of that may
 * meet it at once.
 */
void vgpu_obj_init(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo, uint64_t size,
                   int host)
{
    mutex_init(&bo->pages_lock, "virtio_gpu_pages");
    shmem_init(&bo->shmem.pages);
    if (!host) {
        bo->shmem.pages.size = size;
    }
    vgpu_count_objects(1);
    drm_gem_object_init(&vg->drm, &bo->shmem.base, size, host ? &vgpu_host_funcs : &vgpu_obj_funcs);
}

/**
 * The RESOURCE_CREATE of resource `id`, not yet started: 2D of `bo`'s
 * format and size, or with `r3d` the 3D resource it describes. NULL with
 * no memory. May sleep.
 */
static struct virtio_gpu_cmd *create_cmd(struct virtio_gpu_device *vg,
                                         const struct virtio_gpu_object *bo, uint32_t id,
                                         const struct drm_virtgpu_resource_create *r3d)
{
    struct virtio_gpu_resource_create_2d *req;
    struct virtio_gpu_resource_create_3d *r;
    struct virtio_gpu_cmd *create = vgpu_cmd_new_wait(
        vg, vg->ctrlq, r3d ? VIRTIO_GPU_CMD_RESOURCE_CREATE_3D : VIRTIO_GPU_CMD_RESOURCE_CREATE_2D,
        r3d ? sizeof(*r) : sizeof(*req));

    if (!create) {
        return NULL;
    }
    if (r3d) {
        r = cmd_req(create, struct virtio_gpu_resource_create_3d);
        r->resource_id = id;
        r->target = r3d->target;
        r->format = r3d->format;
        r->bind = r3d->bind;
        r->width = r3d->width;
        r->height = r3d->height;
        r->depth = r3d->depth;
        r->array_size = r3d->array_size;
        r->last_level = r3d->last_level;
        r->nr_samples = r3d->nr_samples;
        r->flags = r3d->flags;
    } else {
        req = cmd_req(create, struct virtio_gpu_resource_create_2d);
        req->resource_id = id;
        req->format = bo->format;
        req->width = bo->width;
        req->height = bo->height;
    }
    return create;
}

/**
 * Whether a new object may ask the device for a backing of its own pages:
 * the transport offers it and the caller may wait for the answer without a
 * bound. A caller that holds the mode lock, as the console's buffers are
 * made under it, takes the heap's pages instead, so that no display change
 * waits for the VM's memory.
 */
static int vm_backing(struct virtio_gpu_device *vg)
{
    return vg->vdev->backing && vgpu_may_wait(vg) && !mutex_held(&vg->drm.mode_lock);
}

/**
 * Queue `create`, the RESOURCE_CREATE of `bo`'s resource `id`, and back
 * the resource: with the device's own pages where the caller may have them
 * (`vm_backing`, `vgpu_backing_pages`), else, or when the device refuses
 * them, with an ATTACH_BACKING of the object's pages, queued without a
 * wait, its fence put in the object's reservation with `fenced`. With
 * `defer`, the ask for the device's pages is started and not waited for
 * (`vgpu_backing_ask`), as Linux's virtio_gpu_object_create queues its
 * create and attach and returns: the object takes the answer, or attaches
 * pages on a refusal, before the first access to its pages or command that
 * names it (`vgpu_backing_settle`), or the worker takes an answer other
 * than the page list that comes first (`vgpu_backing_refused_run`). The
 * asks deferred hold at most half of
 * VGPU_HELD_MAX DMA pages, which no reap frees, so that `vgpu_room` always
 * finds room: each reserves VGPU_ASK_HELD pages of that half under the
 * device's lock before it allocates any, which may sleep, and gives back
 * what its ask does not hold once it is made; when the half has no room,
 * the create waits for its answer. On an error
 * `create` is freed if it was not sent; once it was, `bo->res_id` is set,
 * so that the object's free sends its UNREF. 0, or the error. May sleep.
 */
static int32_t obj_back(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo, uint32_t id,
                        struct virtio_gpu_cmd *create, int fenced, int defer)
{
    struct virtio_gpu_cmd *attach = NULL, *ask = NULL;
    int32_t err = 0;
    uint32_t flags;
    int room = 0, refused = 0, dead;

    if (!vm_backing(vg)) {
        attach = vgpu_attach_cmd(vg, bo, id, &err);
        if (!attach) {
            vgpu_cmd_free(create);
            return err;
        }
    }
    /* The device runs a queue's commands in order: the backing follows the
     * create, and any command on the object follows both. With the device's
     * own pages the create goes without a fence, which nothing reads, so
     * that a device may run it and the ask after it ahead of the commands
     * queued before them and answer at once (`vgpu_cmd_unfence`). */
    if (!attach) {
        vgpu_cmd_unfence(create);
    }
    vgpu_cmd_send(create, NULL, NULL);
    bo->res_id = id;
    if (!attach && defer) {
        flags = spin_lock_irqsave(&vg->lock);
        room = vg->back_held + VGPU_ASK_HELD <= VGPU_HELD_MAX / 2;
        if (room) {
            vg->back_held += VGPU_ASK_HELD;
        }
        spin_unlock_irqrestore(&vg->lock, flags);
    }
    if (room) {
        err = vgpu_backing_ask(vg, bo, &ask);
        flags = spin_lock_irqsave(&vg->lock);
        vg->back_held -= VGPU_ASK_HELD;
        /* The unplug's walk takes the asks of a dead device's objects once. */
        dead = vg->dead;
        if (err == 0 && !dead) {
            vg->back_held += ask->held;
            bo->back_ask = ask;
            ask->back_bo = bo;
            refused = back_refused_locked(vg, bo);
        }
        spin_unlock_irqrestore(&vg->lock, flags);
        if (err == 0 && dead) {
            dead_wait(vg, device_stopped);
            vgpu_cmd_give_up(ask);
            err = -ENODEV;
        }
        if (refused) {
            wake_all();
        }
        return err;
    }
    if (!attach) {
        err = vgpu_backing_pages(vg, bo, NULL, 0);
        if (err != -EREMOTEIO) {
            return err;
        }
        attach = vgpu_attach_cmd(vg, bo, id, &err);
        if (!attach) {
            return err;
        }
    }
    if (fenced) {
        vgpu_cmd_prepare(attach);
        err = dma_resv_add_fence(bo->shmem.base.resv, attach->fence, 1);
    }
    vgpu_cmd_send(attach, NULL, NULL);
    return err;
}

/** Whether `arg`, an object, has no take of its deferred backing under way;
 * a wait's condition. */
static int back_untaken(void *arg)
{
    struct virtio_gpu_object *bo = (struct virtio_gpu_object *)arg;
    struct virtio_gpu_device *vg = to_vg(bo->shmem.base.dev);
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    int free = !bo->back_taking;

    spin_unlock_irqrestore(&vg->lock, flags);
    return free;
}

/*
 * The ask's answer may have come long since, and is then read without a
 * sleep. The take is marked under the device's lock, so that a second taker
 * waits for it. A refusal attaches the transport's pages with no fence in
 * the reservation: every command that names the resource is queued after
 * the attach, and the processor reaches pages the attach only names to the
 * device.
 */
int32_t vgpu_backing_settle(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo,
                            uint32_t site)
{
    struct virtio_gpu_cmd *ask, *attach;
    uint32_t flags, held;
    int32_t rc;
    int mine, dead;

    for (;;) {
        flags = spin_lock_irqsave(&vg->lock);
        ask = bo->back_ask;
        rc = bo->back_err;
        mine = ask && !bo->back_taking;
        if (mine) {
            bo->back_taking = 1;
        }
        spin_unlock_irqrestore(&vg->lock, flags);
        if (!ask || mine) {
            break;
        }
        if (vgpu_killed()) {
            return -EINTR;
        }
        vgpu_sleep(vg, back_untaken, bo, dma_fence_now() + VGPU_POLL_NS, "virtio_gpu_backing");
    }
    if (!ask) {
        return rc;
    }
    held = ask->held;
    rc = vgpu_backing_pages(vg, bo, &ask, VGPU_EVENT_SETTLE + site);
    if (rc == -EREMOTEIO) {
        attach = vgpu_attach_cmd(vg, bo, bo->res_id, &rc);
        if (attach) {
            vgpu_cmd_send(attach, NULL, NULL);
        }
    }
    flags = spin_lock_irqsave(&vg->lock);
    bo->back_ask = ask;
    if (!ask) {
        vg->back_held -= held;
        if (rc != 0) {
            bo->back_err = rc == -EINTR ? -EIO : rc;
        }
    }
    bo->back_taking = 0;
    dead = vg->dead;
    spin_unlock_irqrestore(&vg->lock, flags);
    wake_all();
    if (ask && dead) {
        /* The unplug's walk passed the object by while the take ran. */
        dead_wait(vg, device_stopped);
        backing_forget(vg, bo);
    }
    return rc;
}

int32_t vgpu_backing_settle_answered(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo,
                                     uint32_t site)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    struct virtio_gpu_cmd *ask = bo->back_ask;
    int ready = ask && ask->done && !bo->back_taking, listed = 0;
    int32_t rc = bo->back_err;

    /* A page list on the worker's list is one a submission left already. */
    if (ready && (ask->resp_type != VIRTIO_GPU_RESP_OK_MAP_INFO || bo->refused_listed ||
                  !vgpu_backing_whole(bo, ask))) {
        ready = 0;
        listed = back_list_locked(vg, bo);
    }
    spin_unlock_irqrestore(&vg->lock, flags);
    if (listed) {
        wake_all();
    }
    if (ready) {
        return vgpu_backing_settle(vg, bo, site);
    }
    return ask ? 0 : rc;
}

void vgpu_backing_refused_run(struct virtio_gpu_device *vg)
{
    struct virtio_gpu_object *bo;
    uint32_t flags;
    int held;

    for (;;) {
        flags = spin_lock_irqsave(&vg->lock);
        bo = vg->refused;
        held = 0;
        if (bo) {
            vg->refused = bo->refused_next;
            bo->refused_next = NULL;
            bo->refused_listed = 0;
            /* An object in its free has let its ask go (`backing_forget`). */
            held = drm_gem_object_get_unless_zero(&bo->shmem.base);
        }
        spin_unlock_irqrestore(&vg->lock, flags);
        if (!bo) {
            break;
        }
        if (held) {
            (void)vgpu_backing_settle(vg, bo, VGPU_SETTLE_WORKER);
            drm_gem_object_put(&bo->shmem.base);
        }
    }
}

/**
 * A new object of `size` bytes with a 2D resource of `format` and
 * `width` by `height` pixels over its pages, or with `virgl` the 3D
 * resource `params` describes. The RESOURCE_CREATE and the ATTACH_BACKING
 * of pages given now are queued without a wait, as Linux's
 * virtio_gpu_object_create; on a transport whose device backs resources
 * with its own pages the create is followed by the asks for them, and the
 * object's pages are the device's (`obj_back`): waited for, but for a 3D
 * resource of RESOURCE_CREATE, whose first ask is taken later
 * (`vgpu_backing_settle`). With
 * `fenced`, as RESOURCE_CREATE asks for 2D and 3D alike
 * (virtgpu_ioctl.c:172-175 and virtgpu_object.c:226-233 in Linux
 * 6.12.115), the attach's fence is put in the object's reservation, so
 * that a wait on the object waits for both, however slow the host; the
 * device's backing needs none, being answered before the call returns or
 * taken before any command that names the object is queued. A dumb
 * buffer's has none, as Linux's virtio_gpu_gem_create passes none
 * (virtgpu_gem.c:42), since a commit's implicit wait for it would rest on
 * a reap of the queue, which over the shared region the waiting thread may
 * be the one to do. An error answer to the create is logged, as Linux
 * does, and the object's UNREF undoes the id. One reference, the
 * caller's; NULL with *err -ENODEV for a dead device, -EINVAL for a size of
 * 0 or past the shmem helper's reach, -ENOSPC when every resource id is
 * taken, -ENOMEM, -E2BIG, -EINTR at SIGKILL during a wait, or the backing's
 * error. May sleep.
 */
struct virtio_gpu_object *vgpu_obj_create(struct virtio_gpu_device *vg, uint64_t size,
                                          const struct drm_virtgpu_resource_create *params,
                                          int virgl, int fenced, int32_t *err)
{
    struct virtio_gpu_cmd *create;
    struct virtio_gpu_object *bo;
    uint32_t id;

    if (vg->dead) {
        *err = -ENODEV;
        return NULL;
    }
    size = (size + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    if (size == 0 || size > SHMEM_MAX_SIZE) {
        *err = -EINVAL;
        return NULL;
    }
    bo = (struct virtio_gpu_object *)kzalloc(sizeof(*bo));
    if (!bo) {
        *err = -ENOMEM;
        return NULL;
    }
    vgpu_obj_init(vg, bo, size, 0);
    bo->format = params->format;
    bo->width = params->width;
    bo->height = params->height;
    id = vgpu_res_id_get(vg);
    if (!id) {
        *err = -ENOSPC;
        drm_gem_object_put(&bo->shmem.base);
        return NULL;
    }
    create = create_cmd(vg, bo, id, virgl ? params : NULL);
    *err = create ? obj_back(vg, bo, id, create, fenced, virgl && fenced) : -ENOMEM;
    if (*err != 0) {
        if (!bo->res_id) {
            vgpu_res_id_put(vg, id);
        }
        drm_gem_object_put(&bo->shmem.base);
        return NULL;
    }
    return bo;
}

/**
 * MODE_CREATE_DUMB, Linux's virtio_gpu_mode_dumb_create: a buffer of 32
 * bits a pixel, its pitch four bytes a pixel, with a host resource of
 * XRGB8888 (B8G8R8X8) of its size. EINVAL for another depth, or the
 * object's error. May sleep.
 */
static int32_t vgpu_dumb_create(struct drm_file *file, struct drm_device *dev,
                                struct drm_mode_create_dumb *args)
{
    struct virtio_gpu_object *bo;
    uint32_t pitch;
    struct drm_virtgpu_resource_create params;
    uint64_t size;
    int32_t rc;

    if (args->bpp != 32) {
        return -EINVAL;
    }
    pitch = args->width * 4;
    size = ((uint64_t)pitch * args->height + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    k_memset(&params, 0, sizeof(params));
    params.format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
    params.width = args->width;
    params.height = args->height;
    bo = vgpu_obj_create(to_vg(dev), size, &params, 0, 0, &rc);
    if (!bo) {
        return rc;
    }
    bo->dumb = 1;
    rc = drm_gem_handle_create(file, &bo->shmem.base, &args->handle);
    drm_gem_object_put(&bo->shmem.base);
    if (rc == 0) {
        args->pitch = pitch;
        args->size = size;
    }
    return rc;
}

/* ------------------------------------------------------------------------
 * Display: planes, CRTCs and connectors
 */

static const uint32_t primary_formats[] = {DRM_FORMAT_XRGB8888};
static const uint32_t cursor_formats[] = {DRM_FORMAT_ARGB8888};

/** The output of CRTC `crtc`, or NULL. */
static struct virtio_gpu_output *crtc_output(struct drm_crtc *crtc)
{
    return crtc ? output_of(crtc, crtc) : NULL;
}

/**
 * ADDFB and ADDFB2's check of a framebuffer: EINVAL for an object whose
 * deferred backing failed (`obj_failed`), whose resource the device may
 * hold without the pages the object reaches; any other object, its backing
 * not yet taken among them, may be shown, since the device answers its
 * create and ask before the SET_SCANOUT that names it. Takes no backing,
 * and so never waits.
 */
static int32_t vgpu_fb_create(struct drm_device *dev, struct drm_framebuffer *fb)
{
    struct virtio_gpu_object *bo = vgpu_bo(fb->obj[0]);

    (void)dev;
    return bo && obj_failed(bo) ? -EINVAL : 0;
}

/**
 * A plane's check, Linux's virtio_gpu_plane_atomic_check: a plane that
 * shows a framebuffer brings its CRTC into the commit and lies within it
 * unscaled, the primary plane covering it, the cursor anywhere. EINVAL for
 * a framebuffer whose object's deferred backing failed after it was made
 * (`obj_failed`).
 */
static int32_t vgpu_plane_check(struct drm_plane *plane, struct drm_atomic_state *state)
{
    struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
    struct drm_crtc_state *cs;
    struct virtio_gpu_object *bo;

    if (!ps->fb || !ps->crtc) {
        return 0;
    }
    bo = vgpu_bo(ps->fb->obj[0]);
    if (bo && obj_failed(bo)) {
        return -EINVAL;
    }
    cs = drm_atomic_get_crtc_state(state, ps->crtc);
    if (!cs) {
        return -ENOMEM;
    }
    return drm_atomic_helper_check_plane_state(ps, cs, DRM_PLANE_NO_SCALING, DRM_PLANE_NO_SCALING,
                                               plane->type == DRM_PLANE_TYPE_CURSOR, 1);
}

/** Whether two rectangles are the same. */
static int rect_equal(const struct drm_rect *a, const struct drm_rect *b)
{
    return a->x1 == b->x1 && a->y1 == b->y1 && a->x2 == b->x2 && a->y2 == b->y2;
}

/**
 * The part of a visible plane's framebuffer an update must copy and flush,
 * in whole pixels, Linux's drm_atomic_helper_damage_merged: the union of
 * the damage clips within the plane's source, or the whole source when the
 * framebuffer or the source changed or no clips came. 0, with nothing to
 * do, for a plane not shown or clips all outside the source.
 */
static int damage_merged(const struct drm_plane_state *old, const struct drm_plane_state *ps,
                         struct drm_rect *r)
{
    struct drm_rect src;
    const struct drm_mode_rect *clips;
    uint32_t n;

    if (!ps->fb || !ps->visible) {
        return 0;
    }
    src.x1 = ps->src.x1 >> 16;
    src.y1 = ps->src.y1 >> 16;
    src.x2 = (ps->src.x2 >> 16) + ((ps->src.x2 & 0xFFFF) != 0);
    src.y2 = (ps->src.y2 >> 16) + ((ps->src.y2 & 0xFFFF) != 0);
    if (old->fb != ps->fb || !rect_equal(&old->src, &ps->src) || !ps->fb_damage_clips) {
        *r = src;
        return 1;
    }
    r->x1 = r->y1 = 0x7FFFFFFF;
    r->x2 = r->y2 = 0;
    clips = (const struct drm_mode_rect *)ps->fb_damage_clips->data;
    for (n = ps->fb_damage_clips->length / sizeof(*clips); n > 0; n--, clips++) {
        int32_t x1 = clips->x1 > src.x1 ? clips->x1 : src.x1;
        int32_t y1 = clips->y1 > src.y1 ? clips->y1 : src.y1;
        int32_t x2 = clips->x2 < src.x2 ? clips->x2 : src.x2;
        int32_t y2 = clips->y2 < src.y2 ? clips->y2 : src.y2;

        if (x1 >= x2 || y1 >= y2) {
            continue;
        }
        r->x1 = x1 < r->x1 ? x1 : r->x1;
        r->y1 = y1 < r->y1 ? y1 : r->y1;
        r->x2 = x2 > r->x2 ? x2 : r->x2;
        r->y2 = y2 > r->y2 ? y2 : r->y2;
    }
    return r->x1 < r->x2 && r->y1 < r->y2;
}

/** Release the reserve after programming, when the queued commands count
 * their own pages, and free the commands no step took. The commit lock is
 * held. */
static void vgpu_commit_cleanup(struct drm_atomic_state *state)
{
    struct virtio_gpu_device *vg = to_vg(state->dev);
    struct virtio_gpu_cmd *cmd;
    uint32_t flags;

    while ((cmd = (struct virtio_gpu_cmd *)state->commit_cmds) != NULL) {
        state->commit_cmds = cmd->next;
        vgpu_cmd_free(cmd);
    }
    if (state->commit_pages) {
        flags = spin_lock_irqsave(&vg->lock);
        vg->commit_reserved -= state->commit_pages;
        spin_unlock_irqrestore(&vg->lock, flags);
        state->commit_pages = 0;
        wake_all();
    }
}

/** Make `count` commands for the steps of the commit `state`, which name their
 * types and queues as they take them (`commit_cmd`): 0, or -ENOMEM with those
 * made left to `vgpu_commit_cleanup`. */
static int32_t commit_cmds_make(struct drm_atomic_state *state, uint32_t count)
{
    struct virtio_gpu_device *vg = to_vg(state->dev);
    struct virtio_gpu_cmd *cmd;

    while (count-- > 0) {
        cmd = vgpu_cmd_new_wait(vg, vg->ctrlq, VIRTIO_GPU_CMD_RESOURCE_FLUSH,
                                sizeof(struct virtio_gpu_resource_flush));
        if (!cmd) {
            return vg->dead ? -ENODEV : -ENOMEM;
        }
        cmd->next = (struct virtio_gpu_cmd *)state->commit_cmds;
        state->commit_cmds = cmd;
    }
    return 0;
}

/** The commands the update of a plane from `old` to `ps` may send, of the
 * pages reserved for it: one to copy a dumb buffer to the host, but for a
 * cursor that shows the one it did, and then the cursor's own, or the primary
 * plane's SET_SCANOUT and flush. */
static uint32_t plane_cmds(const struct drm_plane_state *old, const struct drm_plane_state *ps)
{
    const struct virtio_gpu_object *bo = ps->fb ? vgpu_bo(ps->fb->obj[0]) : NULL;
    int cursor = ps->plane->type == DRM_PLANE_TYPE_CURSOR;

    return (bo && bo->dumb && (!cursor || ps->fb != old->fb) ? 1u : 0u) + (cursor ? 1u : 2u);
}

/**
 * Reserve one page for each possible display command before swapping the
 * state: up to three for a primary plane, two for a cursor and one for a
 * CRTC disable; and make the commands (`commit_cmds_make`), so that a commit
 * that finds no memory for them fails before the swap, and its call waits for
 * reclaim and commits again (`syscall_refused_again`), as Linux's allocator
 * waits for each, where a step without its command would leave the frame or
 * the cursor off the screen. The look for room and the reserve are one step
 * under the device's lock. As Linux waits for room in its queues, wait for
 * answers here, for up to VGPU_WAIT_NS or until SIGKILL. The commit can then
 * fail before its plane state or events are published. Unplug's shutdown needs
 * no reserve, since the device will reset and return the pages. Returns 0,
 * -EINTR, -ETIMEDOUT, -ENODEV, -ENOMEM or -EBUSY if the caller cannot wait.
 */
static int32_t vgpu_commit_prepare(struct drm_atomic_state *state)
{
    struct virtio_gpu_device *vg = to_vg(state->dev);
    struct vgpu_room_wait w;
    uint32_t pages = 0, cmds = 0;
    int64_t until = dma_fence_now() + VGPU_WAIT_NS;
    int32_t rc;
    int i;

    if (state->dev->unplugged) {
        return 0;
    }
    for (i = 0; i < DRM_MAX_PLANES; i++) {
        const struct drm_plane_state *ps = state->planes_new[i];

        if (ps && (ps->crtc || state->planes_old[i]->crtc)) {
            pages += ps->plane->type == DRM_PLANE_TYPE_CURSOR ? 2 : 3;
            cmds += plane_cmds(state->planes_old[i], ps);
        }
    }
    for (i = 0; i < DRM_MAX_CRTCS; i++) {
        const struct drm_crtc_state *cs = state->crtcs_new[i];

        if (cs && drm_atomic_crtc_needs_modeset(cs) && state->crtcs_old[i]->active) {
            pages++;
            cmds++;
        }
    }
    if (!pages) {
        return 0;
    }
    w.vg = vg;
    w.limit = VGPU_HELD_MAX - pages + 1;
    for (;;) {
        rc = room_wait(vg, w.limit, 1, until);
        if (rc != 0) {
            return rc;
        }
        if (vg->dead || state->dev->unplugged) {
            return -ENODEV;
        }
        if (room_take(&w, pages)) {
            break;
        }
        if (!vgpu_may_wait(vg)) {
            return vg->dead ? -ENODEV : -EBUSY;
        }
    }
    state->commit_pages = pages;
    rc = commit_cmds_make(state, cmds);
    if (rc != 0) {
        vgpu_commit_cleanup(state);
    }
    return rc;
}

/**
 * The primary plane's update, Linux's virtio_gpu_primary_plane_update: with
 * no framebuffer or the CRTC off, the scanout shows nothing; otherwise the
 * damaged rectangle of a dumb buffer goes to the host, the scanout is set
 * again, with SET_SCANOUT_BLOB for a blob, when the framebuffer, the source
 * or the mode changed, and the rectangle is flushed to the screen, unwaited
 * (vgpu_flush). A framebuffer whose object's deferred backing failed after the
 * check (`obj_failed`), while a nonblocking commit waited for its fences,
 * shows nothing too, and goes in no command. The commit reserved room for
 * these commands and made them in `vgpu_commit_prepare`. May sleep.
 */
static void primary_update(struct drm_plane *plane, struct drm_atomic_state *state)
{
    struct drm_plane_state *ps = plane->state;
    struct drm_plane_state *old = drm_atomic_get_old_plane_state(state, plane);
    struct virtio_gpu_output *o = crtc_output(ps->crtc ? ps->crtc : old->crtc);
    struct drm_crtc_state *cs;
    struct virtio_gpu_object *bo;
    struct virtio_gpu_cmd *cmd;
    struct drm_framebuffer *fb = ps->fb;
    struct drm_rect r;
    uint32_t res;

    if (!o) {
        return;
    }
    bo = fb ? vgpu_bo(fb->obj[0]) : NULL;
    if (!fb || !o->crtc.state->active || (bo && obj_failed(bo))) {
        vgpu_set_scanout(state, o->index, 0, rect_of(0, 0, ps->src_w >> 16, ps->src_h >> 16), 1);
        return;
    }
    if (!damage_merged(old, ps, &r)) {
        return;
    }
    res = bo ? bo->res_id : 0;
    if (bo && bo->dumb) {
        cmd = commit_transfer(state, res,
                              (uint64_t)r.x1 * fb->info->cpp[0] + (uint64_t)r.y1 * fb->pitches[0],
                              rect_of_drm(&r));
        if (cmd) {
            vgpu_cmd_queue(cmd);
        }
    }
    cs = drm_atomic_get_new_crtc_state(state, &o->crtc);
    if (fb != old->fb || ps->src_w != old->src_w || ps->src_h != old->src_h ||
        ps->src_x != old->src_x || ps->src_y != old->src_y ||
        (cs && drm_atomic_crtc_needs_modeset(cs))) {
        struct virtio_gpu_rect src =
            rect_of(ps->src_x >> 16, ps->src_y >> 16, ps->src_w >> 16, ps->src_h >> 16);

        if (bo && bo->blob_mem) {
            vgpu_set_scanout_blob(state, o->index, bo, fb, src);
        } else {
            vgpu_set_scanout(state, o->index, res, src, 0);
        }
    }
    vgpu_flush(state, res, rect_of_drm(&r));
}

/**
 * The cursor plane's update, Linux's virtio_gpu_cursor_plane_update: a new
 * framebuffer's pixels go to the host, waited for, and UPDATE_CURSOR names
 * its resource and hotspot; an unchanged one only moves, with MOVE_CURSOR.
 * Both go on the cursor queue. A framebuffer whose object's deferred
 * backing failed after the check (`obj_failed`) goes as none, with
 * UPDATE_CURSOR at each update, which hides the cursor. The commit
 * reserved room for these commands and made them in `vgpu_commit_prepare`.
 * May sleep.
 */
static void cursor_update(struct drm_plane *plane, struct drm_atomic_state *state)
{
    struct drm_plane_state *ps = plane->state;
    struct drm_plane_state *old = drm_atomic_get_old_plane_state(state, plane);
    struct virtio_gpu_output *o = crtc_output(ps->crtc ? ps->crtc : old->crtc);
    struct virtio_gpu_object *bo = ps->fb ? vgpu_bo(ps->fb->obj[0]) : NULL;
    struct virtio_gpu_update_cursor *req;
    struct virtio_gpu_cmd *cmd;
    int update;

    if (!o) {
        return;
    }
    update = ps->fb != old->fb;
    if (bo && obj_failed(bo)) {
        bo = NULL;
        update = 1;
    }
    if (bo && bo->dumb && update) {
        cmd = commit_transfer(state, bo->res_id, 0, rect_of(0, 0, ps->crtc_w, ps->crtc_h));
        if (cmd) {
            (void)vgpu_cmd_send_wait(cmd, NULL, 0);
        }
    }
    cmd = commit_cmd(state, o->vg->cursorq,
                     update ? VIRTIO_GPU_CMD_UPDATE_CURSOR : VIRTIO_GPU_CMD_MOVE_CURSOR,
                     sizeof(struct virtio_gpu_update_cursor));
    if (!cmd) {
        klog(KLOG_WARN, "virtio_gpu", "scanout %u: no memory for the cursor", o->index);
        return;
    }
    req = cmd_req(cmd, struct virtio_gpu_update_cursor);
    if (update) {
        req->resource_id = bo ? bo->res_id : 0;
        req->hot_x = bo ? (uint32_t)ps->hotspot_x : 0;
        req->hot_y = bo ? (uint32_t)ps->hotspot_y : 0;
    }
    req->pos.scanout_id = o->index;
    req->pos.x = (uint32_t)ps->crtc_x;
    req->pos.y = (uint32_t)ps->crtc_y;
    vgpu_cmd_send(cmd, NULL, NULL);
}

/** A CRTC turned off: its scanout shows nothing. */
static void crtc_disable(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
    struct virtio_gpu_output *o = crtc_output(crtc);

    vgpu_set_scanout(state, o->index, 0, rect_of(0, 0, 0, 0), 1);
}

static const struct drm_plane_funcs primary_funcs = {vgpu_plane_check, primary_update, NULL};
static const struct drm_plane_funcs cursor_funcs = {vgpu_plane_check, cursor_update, NULL};
static const struct drm_crtc_funcs crtc_funcs = {NULL, NULL, crtc_disable, NULL, NULL, NULL, NULL,
                                                 NULL, NULL, NULL,         NULL, NULL, NULL};

/** What the device last said of the scanout of `o`. */
static struct virtio_gpu_display_one output_info(struct virtio_gpu_output *o)
{
    struct virtio_gpu_display_one info;

    mutex_lock(&o->vg->display_lock);
    info = o->info;
    mutex_unlock(&o->vg->display_lock);
    return info;
}

/** A connector is connected while the device says its scanout is
 * enabled. */
static int conn_detect(struct drm_connector *connector, int force)
{
    struct virtio_gpu_display_one info = output_info(output_of(connector, connector));

    (void)force;
    return info.enabled ? DRM_CONNECTOR_CONNECTED : DRM_CONNECTOR_DISCONNECTED;
}

/** Give `connector` the EDID the device last gave for its scanout, and the
 * EDID's modes: their count, 0 without one or, with `nomem` set in the
 * connector, with no memory. The copy is made so that the core is not called
 * under `display_lock`. */
static int conn_edid_modes(struct drm_connector *connector)
{
    struct virtio_gpu_output *o = output_of(connector, connector);
    uint8_t *edid = (uint8_t *)kmalloc(sizeof(o->edid));
    uint32_t len = 0;
    int count;

    if (!edid) {
        connector->nomem = 1;
        return 0;
    }
    mutex_lock(&o->vg->display_lock);
    len = o->edid_len;
    k_memcpy(edid, o->edid, len);
    mutex_unlock(&o->vg->display_lock);
    count = drm_connector_update_edid(connector, len ? edid : NULL, len);
    kfree(edid);
    return count;
}

/**
 * A connector's modes, Linux's virtio_gpu_conn_get_modes: the EDID's; or,
 * without one, every DMT mode up to 8192x8192 with the CVT mode of the
 * scanout's size preferred, or 1024x768 preferred while the device gives
 * no size.
 */
static int conn_get_modes(struct drm_connector *connector)
{
    struct virtio_gpu_output *o = output_of(connector, connector);
    struct virtio_gpu_rect r = output_info(o).r;
    struct drm_display_mode *m;
    struct drm_mode_modeinfo cvt;
    int count;

    if (o->vg->has_edid) {
        count = conn_edid_modes(connector);
        if (count) {
            return count;
        }
    }
    count = drm_add_modes_noedid(connector, XRES_MAX, YRES_MAX);
    if (!r.width || !r.height) {
        for (m = connector->probed_modes; m; m = m->next) {
            if (m->info.hdisplay == XRES_DEF && m->info.vdisplay == YRES_DEF) {
                m->info.type |= DRM_MODE_TYPE_PREFERRED;
            }
        }
    } else if (drm_cvt_mode((int)r.width, (int)r.height, 60, 0, 0, 0, &cvt)) {
        cvt.type |= DRM_MODE_TYPE_PREFERRED;
        if (drm_mode_probed_add(connector, &cvt) == 0) {
            count++;
        }
    }
    return count;
}

/**
 * A mode's check, Linux's virtio_gpu_conn_mode_valid: any mode but a
 * preferred one, which must be 1024x768 or within 16 pixels below the
 * scanout's size in each direction.
 */
static int32_t conn_mode_valid(struct drm_connector *connector,
                               const struct drm_mode_modeinfo *mode)
{
    struct virtio_gpu_rect r = output_info(output_of(connector, connector)).r;
    int w = (int)r.width, h = (int)r.height;
    int hd = mode->hdisplay, vd = mode->vdisplay;

    if (!(mode->type & DRM_MODE_TYPE_PREFERRED)) {
        return 0;
    }
    if (hd == XRES_DEF && vd == YRES_DEF) {
        return 0;
    }
    if (hd <= w && hd >= w - 16 && vd <= h && vd >= h - 16) {
        return 0;
    }
    return -EINVAL;
}

static const struct drm_connector_funcs conn_funcs = {conn_detect, conn_get_modes, conn_mode_valid,
                                                      NULL};

/**
 * Make output `i`: its primary plane with damage clips, its cursor plane,
 * its CRTC, its virtual connector with the EDID property when the device
 * gives EDIDs, and its virtual encoder, in Linux's order, so that the
 * objects' IDs are Linux's. The first output is enabled at 1024x768 until
 * the device answers, as on Linux. 0 or the core's error.
 */
static int32_t output_init(struct virtio_gpu_device *vg, uint32_t i)
{
    struct virtio_gpu_output *o = &vg->outputs[i];
    struct drm_device *dev = &vg->drm;
    int32_t rc;

    o->vg = vg;
    o->index = i;
    if (i == 0) {
        o->info.enabled = 1;
        o->info.r.width = XRES_DEF;
        o->info.r.height = YRES_DEF;
    }
    rc = drm_universal_plane_init(dev, &o->primary, 1u << i, &primary_funcs, primary_formats, 1,
                                  NULL, DRM_PLANE_TYPE_PRIMARY);
    if (rc != 0) {
        return rc;
    }
    drm_plane_enable_fb_damage_clips(&o->primary);
    rc = drm_universal_plane_init(dev, &o->cursor, 1u << i, &cursor_funcs, cursor_formats, 1, NULL,
                                  DRM_PLANE_TYPE_CURSOR);
    if (rc == 0) {
        rc = drm_crtc_init_with_planes(dev, &o->crtc, &o->primary, &o->cursor, &crtc_funcs);
    }
    if (rc == 0) {
        rc = drm_connector_init(dev, &o->connector, &conn_funcs, DRM_MODE_CONNECTOR_VIRTUAL);
    }
    if (rc != 0) {
        return rc;
    }
    if (vg->has_edid) {
        drm_connector_attach_edid_property(&o->connector);
    }
    rc = drm_encoder_init(dev, &o->encoder, DRM_MODE_ENCODER_VIRTUAL);
    if (rc != 0) {
        return rc;
    }
    o->encoder.possible_crtcs = 1u << i;
    return drm_connector_attach_encoder(&o->connector, &o->encoder);
}

/**
 * Give the device its display, Linux's virtio_gpu_modeset_init: sizes from
 * 32x32 to 8192x8192, DIRTYFB as damage, no modifiers, framebuffers checked
 * by `vgpu_fb_create`, and an output for each scanout. 0 or the core's
 * error.
 */
static int32_t modeset_init(struct virtio_gpu_device *vg)
{
    struct drm_mode_config *mc = &vg->drm.mode_config;
    uint32_t i;
    int32_t rc;

    if (!vg->num_scanouts) {
        return 0;
    }
    mc->min_width = XRES_MIN;
    mc->min_height = YRES_MIN;
    mc->max_width = XRES_MAX;
    mc->max_height = YRES_MAX;
    mc->fb_dirty = 1;
    mc->fb_modifiers_not_supported = 1;
    mc->fb_create = vgpu_fb_create;
    mc->commit_prepare = vgpu_commit_prepare;
    mc->commit_cleanup = vgpu_commit_cleanup;
    rc = drm_mode_config_init(&vg->drm);
    for (i = 0; rc == 0 && i < vg->num_scanouts; i++) {
        rc = output_init(vg, i);
    }
    return rc;
}

/* ------------------------------------------------------------------------
 * Display changes and the worker
 */

/**
 * The configuration interrupt: the displays may have changed. The worker,
 * or the next open while there is none, rereads them. Handler context.
 */
static void vgpu_config_changed(struct virtio_dev *d)
{
    struct virtio_gpu_device *vg = (struct virtio_gpu_device *)d->priv;

    (void)arch_atomic_xchg(&vg->display_pending, 1u);
    wake_all();
}

/**
 * Linux's virtio_gpu_config_changed_work_func: on VIRTIO_GPU_EVENT_DISPLAY,
 * reread the EDIDs and the displays and tell user space with a hotplug
 * uevent, as Linux's display-info answer does on a device that is not
 * polled. The events read are cleared first, so that a change that comes
 * during the queries is an event of its own, which the next call serves;
 * Linux clears them last. May sleep; the caller holds a reference on the
 * device, and a device that a query's wait finds dead is not announced.
 */
static void vgpu_display_changed(struct virtio_gpu_device *vg)
{
    uint32_t events = 0, clear;

    if (!vgpu_enter(vg)) {
        return;
    }
    virtio_config_read(vg->vdev, VIRTIO_GPU_CONFIG_EVENTS_READ, &events, sizeof(events));
    clear = events & VIRTIO_GPU_EVENT_DISPLAY;
    virtio_config_write(vg->vdev, VIRTIO_GPU_CONFIG_EVENTS_CLEAR, &clear, sizeof(clear));
    vgpu_exit(vg);
    if (clear && vg->num_scanouts) {
        vgpu_read_displays(vg);
        if (!vg->dead) {
            drm_kms_hotplug_event(&vg->drm);
        }
    }
}

/** Whether some device, bound and alive, has something for the worker. */
static int worker_wanted(void *arg)
{
    struct virtio_gpu_device *vg;
    uint32_t flags = spin_lock_irqsave(&vgpu_table_lock);
    int i, wanted = 0;

    (void)arg;
    for (i = 0; i < VGPU_DEVICES && !wanted; i++) {
        vg = vgpu_devices[i];
        if (vg) {
            spin_lock(&vg->lock);
            wanted = vg->up && !vg->dead &&
                     (vg->display_pending || answers_waiting(vg) || vg->frees || vg->refused);
            spin_unlock(&vg->lock);
        }
    }
    spin_unlock_irqrestore(&vgpu_table_lock, flags);
    return wanted;
}

/** Device `i` of the table, with a reference for the caller, or NULL. */
static struct virtio_gpu_device *device_hold(int i)
{
    uint32_t flags = spin_lock_irqsave(&vgpu_table_lock);
    struct virtio_gpu_device *vg = vgpu_devices[i];

    if (vg) {
        drm_dev_get(&vg->drm);
    }
    spin_unlock_irqrestore(&vgpu_table_lock, flags);
    return vg;
}

#ifndef RACH2_HOSTTEST
/** The worker: serve each device's display change, then free what its queues
 * answered, take the deferred backings whose asks were answered with other than
 * a page list (`vgpu_backing_refused_run`), free the objects whose last
 * reference an answer let go of (`vgpu_frees_run`), and sleep in an idle wait
 * until the next change. It holds no lock from one step to the next. A
 * display query sleeps, and an unplug meanwhile may drop every other reference,
 * so the worker holds one on the device from its table to the pass's end, as
 * Linux's virtio_gpu_deinit flushes config_changed_work before the device goes
 * (drivers/gpu/drm/virtio/virtgpu_kms.c:283-290 in 6.12.115).
 */
static void vgpu_worker(void)
{
    struct virtio_gpu_device *vg;
    int i;

    arch_irq_enable();
    for (;;) {
        sched_service_point();
        (void)wq_wait_event_idle(&vgpu_wake, worker_wanted, NULL);
        for (i = 0; i < VGPU_DEVICES; i++) {
            vg = device_hold(i);
            if (!vg) {
                continue;
            }
            if (vg->up && !vg->dead) {
                if (arch_atomic_xchg(&vg->display_pending, 0u)) {
                    vgpu_display_changed(vg);
                }
                vgpu_reap(vg);
                vgpu_backing_refused_run(vg);
                vgpu_frees_run(vg, VGPU_NEVER, 0);
            }
            drm_dev_put(&vg->drm);
        }
    }
}

/** Make the worker, `virtio_gpu`, once. A failure is logged, and an open
 * then serves a pending display change itself. */
static void vgpu_worker_start(void)
{
    static volatile unsigned int claimed;
    process_t *p;

    if (vgpu_thread || arch_atomic_xchg(&claimed, 1u)) {
        return;
    }
    p = kthread_create("virtio_gpu", vgpu_worker);
    if (!p) {
        klog(KLOG_ERR, "virtio_gpu", "worker: refused: no record or stack for it");
        (void)arch_atomic_xchg(&claimed, 0u);
        return;
    }
    vgpu_thread = p;
    klog(KLOG_DEBUG, "virtio_gpu", "worker: pid %d", (int)p->pid);
}
#endif

/* ------------------------------------------------------------------------
 * The driver's ioctls
 */

/** MAP: the mmap offset of a handle's object, made the first time, once a
 * deferred backing is taken, since a program maps the offset next
 * (`vgpu_backing_settle`). ENOENT for no such handle, or that take's
 * error. */
static int32_t vgpu_map_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_virtgpu_map *args = (struct drm_virtgpu_map *)data;
    struct drm_gem_object *obj = drm_gem_object_lookup(file, args->handle);
    int32_t rc;

    if (!obj) {
        return -ENOENT;
    }
    rc = vgpu_bo(obj) ? vgpu_backing_settle(to_vg(dev), vgpu_bo(obj), VGPU_SETTLE_MAP) : 0;
    rc = rc ? rc : drm_gem_create_mmap_offset(obj);
    if (rc == 0) {
        args->offset = obj->mmap_offset;
    }
    drm_gem_object_put(obj);
    return rc;
}

/** GETPARAM: the int Linux answers for each parameter, written to the
 * user's pointer. EINVAL for an unknown one, EFAULT. */
static int32_t vgpu_getparam_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_virtgpu_getparam *args = (struct drm_virtgpu_getparam *)data;
    int32_t value;

    (void)file;
    switch (args->param) {
    case VIRTGPU_PARAM_CAPSET_QUERY_FIX:
        value = 1;
        break;
    case VIRTGPU_PARAM_3D_FEATURES:
        value = to_vg(dev)->has_virgl;
        break;
    case VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs:
        value = (int32_t)to_vg(dev)->capset_mask;
        break;
    case VIRTGPU_PARAM_RESOURCE_BLOB:
        value = to_vg(dev)->has_blob;
        break;
    case VIRTGPU_PARAM_HOST_VISIBLE:
        value = to_vg(dev)->has_host_visible;
        break;
    case VIRTGPU_PARAM_CROSS_DEVICE:
        value = to_vg(dev)->has_uuid;
        break;
    case VIRTGPU_PARAM_CONTEXT_INIT:
    case VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME:
        value = to_vg(dev)->has_context_init;
        break;
    default:
        return -EINVAL;
    }
    if (copy_to_user((void __user *)(uintptr_t)args->value, &value, sizeof(value)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/**
 * RESOURCE_CREATE without 3D, as Linux: a 2D resource of the given format
 * and size over a new object of `size` bytes, a page for 0, with its handle
 * and resource id. EINVAL for a depth, sample count, level count, array or
 * target (2, PIPE_TEXTURE_2D) a 2D resource cannot have, or the object's
 * error. May sleep.
 */
static int32_t vgpu_resource_create_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_virtgpu_resource_create *rc = (struct drm_virtgpu_resource_create *)data;
    struct virtio_gpu_object *bo;
    uint32_t handle = 0;
    int32_t err;

    if (!to_vg(dev)->has_virgl && (rc->depth > 1 || rc->nr_samples > 1 || rc->last_level > 1 ||
                                   rc->target != 2 || rc->array_size > 1)) {
        return -EINVAL;
    }
    err = vgpu_room(to_vg(dev), 1);
    if (err != 0) {
        return err;
    }
    if (to_vg(dev)->has_virgl) {
        err = vgpu_context_ensure(to_vg(dev), file);
        if (err != 0) {
            return err;
        }
    }
    bo = vgpu_obj_create(to_vg(dev), rc->size ? rc->size : PAGE_SIZE, rc, to_vg(dev)->has_virgl, 1,
                         &err);
    if (!bo) {
        return err;
    }
    err = to_vg(dev)->has_virgl ? vgpu_context_attach(to_vg(dev), file, bo) : 0;
    if (err == 0) {
        err = drm_gem_handle_create(file, &bo->shmem.base, &handle);
    }
    if (err == 0) {
        rc->res_handle = bo->res_id;
        rc->bo_handle = handle;
    }
    drm_gem_object_put(&bo->shmem.base);
    return err;
}

/** RESOURCE_INFO: a handle's object's size and resource id, and where a
 * blob's memory is as Linux says it: HOST3D for any with host memory,
 * GUEST for guest memory alone, 0 for no blob. ENOENT. */
static int32_t vgpu_resource_info_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_virtgpu_resource_info *ri = (struct drm_virtgpu_resource_info *)data;
    struct drm_gem_object *obj = drm_gem_object_lookup(file, ri->bo_handle);
    struct virtio_gpu_object *bo;

    (void)dev;
    if (!obj) {
        return -ENOENT;
    }
    bo = vgpu_bo(obj);
    ri->size = (uint32_t)obj->size;
    ri->res_handle = bo ? bo->res_id : 0;
    ri->blob_mem = !bo || !bo->blob_mem                     ? 0
                   : bo->blob_mem == VIRTGPU_BLOB_MEM_GUEST ? VIRTGPU_BLOB_MEM_GUEST
                                                            : VIRTGPU_BLOB_MEM_HOST3D;
    drm_gem_object_put(obj);
    return 0;
}

/** TRANSFER_FROM_HOST: ENOSYS without 3D, as Linux; 77-2 adds it. */
static int32_t vgpu_transfer_from_host_ioctl(struct drm_device *dev, void *data,
                                             struct drm_file *file)
{
    if (!to_vg(dev)->has_virgl) {
        return -ENOSYS;
    }
    return vgpu_transfer_3d_ioctl(dev, data, file, 1);
}

/**
 * TRANSFER_TO_HOST without 3D, as Linux: TRANSFER_TO_HOST_2D of the box's
 * rectangle of a handle's resource from `offset` in its backing, not waited
 * for; the command's fence joins the object's reads, which WAIT waits for.
 * ENOENT for no such handle, EINVAL for an object with no resource, ENOMEM.
 */
static int32_t vgpu_transfer_to_host_ioctl(struct drm_device *dev, void *data,
                                           struct drm_file *file)
{
    struct drm_virtgpu_3d_transfer *args = (struct drm_virtgpu_3d_transfer *)data;
    struct drm_gem_object *obj;
    struct virtio_gpu_object *bo;
    struct virtio_gpu_cmd *cmd;
    int32_t rc = 0;

    if (to_vg(dev)->has_virgl) {
        return vgpu_transfer_3d_ioctl(dev, data, file, 0);
    }
    rc = vgpu_room(to_vg(dev), 1);
    if (rc != 0) {
        return rc;
    }
    obj = drm_gem_object_lookup(file, args->bo_handle);
    if (!obj) {
        return -ENOENT;
    }
    bo = vgpu_bo(obj);
    if (!bo || !bo->res_id) {
        drm_gem_object_put(obj);
        return -EINVAL;
    }
    cmd = vgpu_transfer_fill(
        vgpu_cmd_new(to_vg(dev), to_vg(dev)->ctrlq, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D,
                     sizeof(struct virtio_gpu_transfer_to_host_2d)),
        bo->res_id, args->offset, rect_of(args->box.x, args->box.y, args->box.w, args->box.h));
    if (!cmd) {
        rc = -ENOMEM;
    } else {
        /* A reap may free the command and its fence once it is sent. */
        vgpu_cmd_prepare(cmd);
        rc = dma_resv_add_fence(obj->resv, cmd->fence, 0);
        vgpu_cmd_send(cmd, NULL, NULL);
    }
    drm_gem_object_put(obj);
    return rc;
}

static const struct drm_ioctl_desc vgpu_ioctls[DRM_VIRTIO_NUM_IOCTLS] = {
    {DRM_IOCTL_VIRTGPU_MAP, DRM_RENDER_ALLOW, vgpu_map_ioctl, "VIRTGPU_MAP"},
    {DRM_IOCTL_VIRTGPU_EXECBUFFER, DRM_RENDER_ALLOW, vgpu_execbuffer_ioctl, "VIRTGPU_EXECBUFFER"},
    {DRM_IOCTL_VIRTGPU_GETPARAM, DRM_RENDER_ALLOW, vgpu_getparam_ioctl, "VIRTGPU_GETPARAM"},
    {DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, DRM_RENDER_ALLOW, vgpu_resource_create_ioctl,
     "VIRTGPU_RESOURCE_CREATE"},
    {DRM_IOCTL_VIRTGPU_RESOURCE_INFO, DRM_RENDER_ALLOW, vgpu_resource_info_ioctl,
     "VIRTGPU_RESOURCE_INFO"},
    {DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, DRM_RENDER_ALLOW, vgpu_transfer_from_host_ioctl,
     "VIRTGPU_TRANSFER_FROM_HOST"},
    {DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, DRM_RENDER_ALLOW, vgpu_transfer_to_host_ioctl,
     "VIRTGPU_TRANSFER_TO_HOST"},
    {DRM_IOCTL_VIRTGPU_WAIT, DRM_RENDER_ALLOW, vgpu_wait_ioctl, "VIRTGPU_WAIT"},
    {DRM_IOCTL_VIRTGPU_GET_CAPS, DRM_RENDER_ALLOW, vgpu_get_caps_ioctl, "VIRTGPU_GET_CAPS"},
    {DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, DRM_RENDER_ALLOW, vgpu_blob_ioctl,
     "VIRTGPU_RESOURCE_CREATE_BLOB"},
    {DRM_IOCTL_VIRTGPU_CONTEXT_INIT, DRM_RENDER_ALLOW, vgpu_context_init_ioctl,
     "VIRTGPU_CONTEXT_INIT"}};

/* ------------------------------------------------------------------------
 * The device's life
 */

/**
 * The open of a node: the worker is made at the first, once init has its
 * pid, and a display change that came before it is served now, so that the
 * opener reads the displays as they are. May sleep.
 */
static int32_t vgpu_open(struct drm_device *dev, struct drm_file *file)
{
    struct virtio_gpu_device *vg = to_vg(dev);

    int32_t rc = vgpu_context_open(vg, file);

    if (rc != 0) {
        return rc;
    }
#ifndef RACH2_HOSTTEST
    vgpu_worker_start();
#endif
    if (!vg->dead && arch_atomic_xchg(&vg->display_pending, 0u)) {
        vgpu_display_changed(vg);
    }
    vgpu_reap(vg);
    return 0;
}

/** Take `vg` out of the table, after which its transport no longer tells it
 * of a loss, and wake a `vgpu_removed` that waits for that. */
static void devices_remove(struct virtio_gpu_device *vg)
{
    uint32_t flags = spin_lock_irqsave(&vgpu_table_lock);
    int i;

    for (i = 0; i < VGPU_DEVICES; i++) {
        if (vgpu_devices[i] == vg) {
            vgpu_devices[i] = NULL;
            vg->vdev->removed = NULL;
        }
    }
    spin_unlock_irqrestore(&vgpu_table_lock, flags);
    wake_all();
}

/** Whether the device `arg` has left the table; a wait's condition. */
static int device_left(void *arg)
{
    uint32_t flags = spin_lock_irqsave(&vgpu_table_lock);
    int i, left = 1;

    for (i = 0; i < VGPU_DEVICES; i++) {
        left = left && vgpu_devices[i] != (struct virtio_gpu_device *)arg;
    }
    spin_unlock_irqrestore(&vgpu_table_lock, flags);
    return left;
}

/** Answer every command of the reset device `vg` started and not yet
 * answered with none, its fence failing with -ENODEV, as the device-loss
 * rule asks: a waiter frees its own, and the next reap the others. The
 * device is `stopped` with that. */
static void commands_fail(struct virtio_gpu_device *vg)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    struct virtio_gpu_cmd *cmd;

    vg->pending[0] = vg->pending[1] = NULL;
    vg->pending_tail[0] = vg->pending_tail[1] = NULL;
    vg->unkicked[0] = vg->unkicked[1] = 0;
    while (vg->fences) {
        fence_unlist(vg, vg->fences);
    }
    for (cmd = vg->live; cmd; cmd = cmd->live_next) {
        if (!cmd->queued || cmd->done) {
            continue;
        }
        if (cmd->fence && !dma_fence_is_signaled(cmd->fence)) {
            dma_fence_set_error(cmd->fence, -ENODEV);
            dma_fence_signal(cmd->fence);
        }
        cmd->resp_type = 0;
        cmd->done = 1;
        if (!cmd->waited) {
            done_add(vg, cmd);
        }
    }
    vg->stopped = 1;
    spin_unlock_irqrestore(&vg->lock, flags);
}

/*
 * No use of the queues begins once `dead` is set under the lock, and those
 * under way end by themselves, since none sleeps (`vgpu_enter`), so the
 * queues are freed under nobody. The reset detaches every resource's backing
 * from the host; what the objects still hold goes with each object's last
 * reference, or in the unplug (`vgpu_strip`).
 */
void vgpu_stop(struct virtio_gpu_device *vg)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    int again = vg->dead;

    vg->dead = 1;
    spin_unlock_irqrestore(&vg->lock, flags);
    if (again) {
        dead_wait(vg, device_stopped);
        return;
    }
    wake_all();
    dead_wait(vg, device_unused);
    vg->vdev->config_changed = NULL;
    virtio_teardown(vg->vdev);
    commands_fail(vg);
    wake_all();
}

void vgpu_lost_unplug(struct virtio_gpu_device *vg)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    int up = vg->up;

    spin_unlock_irqrestore(&vg->lock, flags);
    if (up) {
        drm_dev_unplug(&vg->drm);
    }
}

/** The work of a device found lost: unplug it. */
static void lost_run(struct drm_work *work)
{
    vgpu_lost_unplug(
        (struct virtio_gpu_device *)(void *)((char *)work -
                                             offsetof(struct virtio_gpu_device, lost)));
}

void vgpu_lose(struct virtio_gpu_device *vg)
{
    vgpu_stop(vg);
    drm_dev_work_later(&vg->drm, &vg->lost);
}

/**
 * Take from `bo`, held, what a stopped device's transport gave it: the ask
 * of a deferred backing, the map of a page list, and the frames of the
 * transport's own heap. Its mappings lose those pages, and take new ones at
 * their next touch. An exported object keeps its frames, which an importer
 * may hold in its own translations, as i915 does in its GTT, until it is
 * freed, as Linux's page references keep them; an importer asks for the
 * first page only once the object says it is exported, so it finds the old
 * frames or the new ones. Frames of guest memory stay the object's, for the
 * mappings that still show them (`obj_vm_page`). May sleep.
 */
static void object_strip(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo)
{
    struct shmem old;
    int taken;

    backing_forget(vg, bo);
    vgpu_blob_pages_drop(vg, bo, 1);
    if (!vg->vdev->ops->backing_release || bo->shmem.base.import) {
        return;
    }
    k_memset(&old, 0, sizeof(old));
    shmem_init(&old);
    mutex_lock(&bo->pages_lock);
    taken = !bo->shmem.base.dma_buf;
    if (taken) {
        shmem_move(&old, &bo->shmem.pages);
    }
    mutex_unlock(&bo->pages_lock);
    if (taken) {
        drm_gem_object_zap(&bo->shmem.base);
        virtio_backing_release(vg->vdev, &old);
        shmem_free(&old);
    }
}

/**
 * Give back what the stopped device `vg` still holds: the commands and the
 * objects that waited for its answers, every attachment, and what its
 * transport gave each object left (`object_strip`). An object whose last
 * reference has gone, which the walk passes over, as Linux's
 * drm_gem_lru_scan does (drm_gem.c:1514-1520), is freed by the thread that
 * put it. Process context, may sleep.
 */
static void vgpu_strip(struct virtio_gpu_device *vg)
{
    struct drm_gem_object *obj;

    vgpu_reap(vg);
    vgpu_frees_run(vg, VGPU_NEVER, 0);
    vgpu_attachments_forget(vg);
    for (obj = drm_gem_object_next(&vg->drm, NULL); obj; obj = drm_gem_object_next(&vg->drm, obj)) {
        if (vgpu_bo(obj)) {
            object_strip(vg, vgpu_bo(obj));
        }
    }
}

/** The core's unplug, after the nodes have gone, Linux's virtio_gpu_remove:
 * the display is turned off, which lets go of the framebuffers it shows,
 * the device stopped (`vgpu_stop`) and stripped, and the virtio device shown
 * unbound, as Linux's device_release_driver ends. It leaves the driver's table
 * last, so that a transport whose device goes meanwhile waits for all of
 * this (`vgpu_removed`). The record stays until the last reference. */
static void vgpu_unplug(struct drm_device *dev)
{
    struct virtio_gpu_device *vg = to_vg(dev);

    vgpu_reset_remove(vg);
    (void)drm_atomic_helper_shutdown(dev);
    vgpu_stop(vg);
    vgpu_strip(vg);
    virtio_driver_unbind(vg->vdev);
    devices_remove(vg);
}

/** The core's release, after the last reference: free the display, the
 * outputs, the ids and the record. */
static void vgpu_release(struct drm_device *dev)
{
    struct virtio_gpu_device *vg = to_vg(dev);

    drm_mode_config_cleanup(dev);
    kfree(vg->outputs);
    kfree(vg->res_ids);
    kfree(vg->capsets);
    vgpu_caps_cache_free(vg);
#ifdef RACH2_VGPU_PROFILE
    kfree(vg->events);
    kfree(vg->events_copy);
#endif
    virtio_put(vg->vdev);
    kfree(vg);
}

/**
 * The transport's word that the device has gone for good, as when the VM
 * that serves a shared-memory transport dies: the device is stopped and
 * every pending fence fails (`vgpu_stop`), and then it is unplugged as a
 * reset through debugfs unplugs it, or by the end of its bind while that
 * runs. The fences fail first because a commit
 * waiting on one holds the commit lock, which the unplug and the display's
 * shutdown in `vgpu_unplug` take, and a device that has gone never answers:
 * the transport's thread would wait under that lock for ever, a client's
 * close for the lock, and the detach for the thread. It returns once the
 * unplug is done, whoever makes it, as the transport frees what it uses
 * after that. Process context.
 */
static void vgpu_removed(struct virtio_dev *vdev)
{
    struct virtio_gpu_device *vg = NULL;
    int i;

    for (i = 0; i < VGPU_DEVICES && !vg; i++) {
        vg = device_hold(i);
        if (vg && vg->vdev != vdev) {
            drm_dev_put(&vg->drm);
            vg = NULL;
        }
    }
    if (!vg) {
        return;
    }
    if (!vg->drm.unplugged) {
        klog(KLOG_WARN, "virtio_gpu", "%s: the device has gone", vdev->name);
    }
    vgpu_stop(vg);
    vgpu_lost_unplug(vg);
    dead_wait(vg, device_left);
    drm_dev_put(&vg->drm);
}

/* What the driver says of itself: Linux's virtio_gpu, with its dumb buffers,
 * its ioctls and the shmem helper's PRIME import. */
static const struct drm_driver vgpu_driver = {DRM_IDENT_VIRTIO_GPU,
                                              vgpu_open,
                                              vgpu_context_close,
                                              vgpu_dumb_create,
                                              NULL,
                                              vgpu_unplug,
                                              vgpu_ioctls,
                                              DRM_VIRTIO_NUM_IOCTLS,
                                              vgpu_release,
                                              NULL,
                                              NULL};

/** Remove the firmware's framebuffer from every memory BAR of a virtio-vga,
 * as Linux's virtio_gpu_pci_quirk does before the driver touches it. */
static void remove_firmware(const pci_device_t *pci)
{
    uint64_t base, size;
    int i;

    for (i = 0; i < 6; i++) {
        if (!pci_bar_is_memory(pci->bar[i])) {
            continue;
        }
        base = pci_bar_address64(pci, i);
        size = pci_bar_size64(pci, i);
        if (base && size) {
            (void)drm_aperture_remove_conflicting(base, size, "virtiodrmfb");
        }
        if (pci_bar_is_64bit(pci->bar[i])) {
            i++;
        }
    }
}

/** Add `vg` to the table, where its transport may tell it of a loss from
 * now on (`vgpu_removed`): 0, or -ENOSPC when it is full. */
static int32_t devices_add(struct virtio_gpu_device *vg)
{
    uint32_t flags = spin_lock_irqsave(&vgpu_table_lock);
    int32_t rc = -ENOSPC;
    int i;

    for (i = 0; i < VGPU_DEVICES && rc != 0; i++) {
        if (!vgpu_devices[i]) {
            vgpu_devices[i] = vg;
            vg->vdev->removed = vgpu_removed;
            rc = 0;
        }
    }
    spin_unlock_irqrestore(&vgpu_table_lock, flags);
    return rc;
}

/**
 * Initialize both queues and publish negotiated feature information; 0 or
 * -errno. On virtio-pci the control queue's indirect tables hold 1024
 * descriptors, QEMU's most in one chain (VIRTQUEUE_MAX_SIZE) and the
 * core's, 16 KiB each, so that a payload goes a page a descriptor up to
 * 1022 pages, as Linux's indirect table gives each page of a submission a
 * descriptor; the cursor queue's commands are two segments, and its tables
 * the core's default.
 */
static int32_t vgpu_queues_init(struct virtio_gpu_device *vg)
{
    int32_t rc;

    vg->has_virgl = virtio_has(vg->vdev, VIRTIO_GPU_F_VIRGL);
    vg->has_edid = virtio_has(vg->vdev, VIRTIO_GPU_F_EDID);
    vg->has_indirect = virtio_has(vg->vdev, VIRTIO_F_INDIRECT_DESC);
    vg->has_blob = virtio_has(vg->vdev, VIRTIO_GPU_F_RESOURCE_BLOB);
    vg->has_context_init = virtio_has(vg->vdev, VIRTIO_GPU_F_CONTEXT_INIT);
    vg->has_uuid = virtio_has(vg->vdev, VIRTIO_GPU_F_RESOURCE_UUID);
    vgpu_hostmem_init(vg);
    klog(KLOG_INFO, "virtio_gpu", "features: %cvirgl %cedid %cresource_blob %chost_visible",
         vg->has_virgl ? '+' : '-', vg->has_edid ? '+' : '-', vg->has_blob ? '+' : '-',
         vg->has_host_visible ? '+' : '-');
    klog(KLOG_INFO, "virtio_gpu", "features: %ccontext_init", vg->has_context_init ? '+' : '-');
    vg->vdev->priv = vg;
    vg->vdev->config_changed = vgpu_config_changed;
    rc = devices_add(vg);
    if (rc != 0) {
        return rc;
    }
    if (vg->pci) {
        vg->vdev->indirect_len = VIRTQ_INDIRECT_MAX;
    }
    rc = virtio_queue_setup(vg->vdev, VIRTIO_GPU_QUEUE_CONTROL, cmd_done, vg, &vg->ctrlq);
    vg->vdev->indirect_len = 0;
    if (rc == 0) {
        rc = virtio_queue_setup(vg->vdev, VIRTIO_GPU_QUEUE_CURSOR, cmd_done, vg, &vg->cursorq);
    }
    if (rc != 0) {
        return rc;
    }
    return 0;
}

/**
 * Read the scanouts and capability sets the configuration gives and make
 * the outputs; without a scanout, the device has no mode setting. 0, or
 * -ENOMEM.
 */
static int32_t vgpu_config_init(struct virtio_gpu_device *vg)
{
    uint32_t n = 0;

    virtio_config_read(vg->vdev, VIRTIO_GPU_CONFIG_NUM_SCANOUTS, &n, sizeof(n));
    vg->num_scanouts = n < VIRTIO_GPU_MAX_SCANOUTS ? n : VIRTIO_GPU_MAX_SCANOUTS;
    if (!vg->num_scanouts) {
        klog(KLOG_INFO, "virtio_gpu", "KMS disabled");
        vg->has_edid = 0;
        vg->drm.features &= ~(DRIVER_MODESET | DRIVER_ATOMIC);
    } else {
        klog(KLOG_INFO, "virtio_gpu", "number of scanouts: %u", n);
    }
    virtio_config_read(vg->vdev, VIRTIO_GPU_CONFIG_NUM_CAPSETS, &vg->num_capsets,
                       sizeof(vg->num_capsets));
    klog(KLOG_INFO, "virtio_gpu", "number of cap sets: %u", vg->num_capsets);
    if (vg->num_scanouts) {
        vg->outputs = (struct virtio_gpu_output *)kzalloc(vg->num_scanouts *
                                                          sizeof(struct virtio_gpu_output));
        if (!vg->outputs) {
            return -ENOMEM;
        }
    }
    return 0;
}

/**
 * Make the device's nodes and register it below its virtio device, which is
 * shown bound to virtio_gpu first, as Linux's driver core binds a device
 * before the driver's probe runs, and send its "bind" uevent. 0, or -errno
 * with the nodes removed and the binding taken away. Nothing unplugs the
 * device before this returns, neither a loss (`up`) nor a write of `reset`,
 * which is not made yet, so the binding is changed by one thread at a time.
 */
static int32_t vgpu_register(struct virtio_gpu_device *vg)
{
    int32_t rc = virtio_driver_bind(vg->vdev, "virtio_gpu");

    if (rc == 0) {
        vg->drm.pci = vg->pci;
        vg->drm.sysfs_parent = virtio_bus_dir(vg->vdev);
        rc = drm_dev_register(&vg->drm);
        if (rc == 0) {
            virtio_driver_bound(vg->vdev);
        } else {
            virtio_driver_unbind(vg->vdev);
        }
    }
    return rc;
}

/** End the bind of `vg`, registered: a loss may unplug it from now on, and
 * the worker serves it. 0, or -ENODEV for one lost meanwhile, unplugged
 * here. */
static int32_t vgpu_up(struct virtio_gpu_device *vg)
{
    uint32_t flags;
    int dead;

    /* A loss that comes once `up` is set may drop the bind's reference. */
    drm_dev_get(&vg->drm);
    flags = spin_lock_irqsave(&vg->lock);
    vg->up = 1;
    dead = vg->dead;
    spin_unlock_irqrestore(&vg->lock, flags);
    if (dead) {
        drm_dev_unplug(&vg->drm);
    } else {
        wake_all();
    }
    drm_dev_put(&vg->drm);
    return dead ? -ENODEV : 0;
}

/** Set up `vgpu_wake` at the first bind that comes this far. */
static void vgpu_wake_init(void)
{
    uint32_t flags = spin_lock_irqsave(&vgpu_table_lock);

    if (!vgpu_wake_ready) {
        wait_queue_init(&vgpu_wake);
        vgpu_wake_ready = 1;
    }
    spin_unlock_irqrestore(&vgpu_table_lock, flags);
}

/**
 * Whether the driver leaves `vdev` alone, as Linux's virtio_gpu_probe and
 * virtio_gpu_init refuse a device before they touch it: -EINVAL under the
 * `virtio_gpu.modeset` of virtio_gpu_bind, -ENODEV, with a record, for a
 * device on the legacy interface, which has no VIRTIO_F_VERSION_1; else 0.
 */
static int32_t vgpu_declines(const struct virtio_dev *vdev)
{
    int modeset = kcmdline_param_int("virtio_gpu.modeset", -1);

    if (modeset == 0 || (modeset == -1 && kcmdline_setup("nomodeset"))) {
        return -EINVAL;
    }
    if (vdev->legacy) {
        klog(KLOG_WARN, "virtio_gpu", "refused: %s: a legacy device, without VERSION_1",
             vdev->name);
        return -ENODEV;
    }
    return 0;
}

/**
 * Bind the virtio device `vdev`, Linux's virtio_gpu_probe and
 * virtio_gpu_init: the firmware's framebuffer removed under virtio-vga, the
 * features negotiated (EDID, virgl, resource UUIDs, blobs and context
 * initialization), the host-visible region found, both queues, the
 * display, DRIVER_OK, the EDIDs and the displays read, and the DRM device
 * registered below the virtio device, which is shown bound to virtio_gpu
 * first and sends its "bind" uevent once the device is up, as Linux's
 * driver core does around the probe. 0 or -errno, with the device reset
 * and the binding taken away. The driver calls
 * virtio_put once it is done with `vdev`: at once on an error, and at the
 * device's release otherwise.
 *
 * EINVAL when `virtio_gpu.modeset`, Linux's int module parameter of -1
 * (drivers/gpu/drm/virtio/virtgpu_drv.c, lines 45 to 48), is 0, or is -1
 * under `nomodeset`, as virtio_gpu_probe refuses the device (lines 74 to
 * 78), so that the firmware's framebuffer stays. ENODEV for a device on
 * the legacy interface, which has no VIRTIO_F_VERSION_1, as
 * virtio_gpu_init refuses one.
 */
int32_t virtio_gpu_bind(struct virtio_dev *vdev)
{
    struct virtio_gpu_device *vg;
    const pci_device_t *pci = virtio_pci_function(vdev);
    int32_t rc = vgpu_declines(vdev);

    if (rc != 0) {
        virtio_put(vdev);
        return rc;
    }
    vg = (struct virtio_gpu_device *)kzalloc(sizeof(*vg));
    if (!vg) {
        virtio_put(vdev);
        return -ENOMEM;
    }
    drm_dev_init(&vg->drm, &vgpu_driver);
    spin_lock_init(&vg->lock, "virtio_gpu");
    mutex_init(&vg->join_lock, "virtio_gpu_join");
    mutex_init(&vg->attach_lock, "virtio_gpu_attach");
    mutex_init(&vg->emit_lock, "virtio_gpu_emit");
    mutex_init(&vg->host_visible_lock, "virtio_gpu_host_visible");
    mutex_init(&vg->display_lock, "virtio_gpu_display");
#ifdef RACH2_VGPU_PROFILE
    mutex_init(&vg->events_lock, "virtio_gpu_events");
#endif
    vg->lost.fn = lost_run;
    vg->vdev = vdev;
    vg->pci = pci;
    vg->vga = pci && pci->class_code == PCI_CLASS_DISPLAY && pci->subclass == PCI_SUBCLASS_VGA;
    if (pci) {
        klog(KLOG_INFO, "virtio_gpu", "pci: %s detected at 0000:%02x:%02x.%d",
             vg->vga ? "virtio-vga" : "virtio-gpu-pci", pci->bus, pci->device, pci->function);
        if (vg->vga) {
            remove_firmware(pci);
        }
    }
    vg->res_ids = (uint32_t *)kzalloc(VIRTIO_GPU_MAX_RESOURCES / 8);
    if (!vg->res_ids) {
        kfree(vg);
        virtio_put(vdev);
        return -ENOMEM;
    }
    rc = virtio_init(vdev,
                     VIRTIO_BIT(VIRTIO_GPU_F_EDID) | VIRTIO_BIT(VIRTIO_GPU_F_VIRGL) |
                         VIRTIO_BIT(VIRTIO_GPU_F_RESOURCE_UUID) |
                         VIRTIO_BIT(VIRTIO_GPU_F_RESOURCE_BLOB) |
                         VIRTIO_BIT(VIRTIO_GPU_F_CONTEXT_INIT),
                     2);
    if (rc != 0) {
        kfree(vg->res_ids);
        kfree(vg);
        virtio_put(vdev);
        return rc;
    }
    rc = vgpu_queues_init(vg);
    if (rc != 0) {
        goto fail;
    }
    vg->fence_context = dma_fence_context_alloc(1);
    rc = vgpu_config_init(vg);
    if (rc != 0) {
        goto fail;
    }
    rc = modeset_init(vg);
    if (rc != 0) {
        goto fail;
    }
    rc = virtio_ready(vdev);
    if (rc != 0) {
        goto fail;
    }
    rc = vgpu_capsets_read(vg);
    if (rc != 0) {
        goto fail;
    }
    vgpu_read_displays(vg);
    vgpu_reap(vg);
    vgpu_wake_init();
    rc = vgpu_register(vg);
    if (rc != 0) {
        goto fail;
    }
#ifdef RACH2_VGPU_PROFILE
    profile_register(vg);
#endif
    rc = vgpu_reset_register(vg);
    if (rc != 0) {
        drm_dev_unplug(&vg->drm);
        return rc;
    }
    return vgpu_up(vg);
fail:
    vgpu_stop(vg);
    vgpu_strip(vg);
    devices_remove(vg);
    drm_dev_put(&vg->drm);
    return rc;
}

int32_t virtio_gpu_probe(void)
{
    struct virtio_dev *vdev;
    int nth, bound = 0;
    int32_t rc, last = -ENODEV;

    if (virtio_driver_register(VIRTIO_ID_GPU, virtio_gpu_bind) != 0) {
        klog(KLOG_WARN, "virtio_gpu", "not registered: a GPU bound later through /sys is left");
    }
    for (nth = 0; nth < VGPU_DEVICES; nth++) {
        rc = virtio_pci_find(VIRTIO_ID_GPU, nth, &vdev);
        if (rc == -ENODEV) {
            break;
        }
        if (rc == 0) {
            rc = virtio_gpu_bind(vdev);
        }
        if (rc == 0) {
            bound++;
        } else {
            klog(KLOG_WARN, "virtio_gpu", "refused: gpu %d: error %d", nth, (int)rc);
            last = rc;
        }
    }
    return bound ? bound : last;
}
