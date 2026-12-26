/*
 * uvc_hosttest.c: the UVC driver, media/uvc.c, against a model of the USB
 * core, of the V4L2 core and of a camera.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/mutex_none.c tests/host/compat/spinlock_host.c
 *
 * `uvc.c` is included whole, so a row reaches the camera's record. A
 * function is built from a configuration descriptor as the core builds
 * one, each interface with every alternate setting and the descriptors
 * after it raw, in a copy of exactly the descriptor's length, so a read
 * past its end is a fault under AddressSanitizer. Two configurations are
 * recorded: the Lenovo EasyCamera's, UVC 1.00, from the lsusb -v of
 * dev-log/88-desktops/88-8.md, and the emulated camera's of
 * tests/fixtures/uvcredir/, UVC 1.10, in its isochronous and bulk forms.
 *
 * The core's model answers control requests from a table of the camera's
 * controls and its probe, keeps the transfers the driver submits in order
 * and retires them, as the controller does, at a change of setting. The
 * V4L2 model hands out buffers from a queue and records what comes back.
 * A stream is fed payloads packet by packet: frames of a counter's bytes,
 * with EOF or without, the error bit, short, empty and lost packets.
 *
 * Each row runs alone when its name is the argument, and all of them run
 * without one:
 *
 *   easycamera  the EasyCamera's formats, frames, intervals and controls,
 *               its 26-byte probe, and the setting chosen for its payloads
 *   uvcredir    the emulated camera's YUYV stream: a start the controller has
 *               no memory for, which is ENOMEM, probe and commit,
 *               setting 3, eight transfers, frames and sequence, the bad
 *               frame discarded and counted, stream off and on again
 *   errors      short, empty, lost and malformed packets, an overflow, a
 *               short uncompressed frame, no buffer queued, and a camera
 *               that sends no EOF
 *   bulk        the bulk camera: two transfers, payloads across them,
 *               and the stop by setting zero and CLEAR_FEATURE(HALT)
 *   controls    ranges, clamping and steps, a signed control, a menu, a
 *               read-only control and one whose GET_INFO fails
 *   unplug      the camera going while it streams and a control request
 *               waits, the record freed with the last reference
 *   malformed   every truncation of the descriptors, a zero length and
 *               a frame that claims more intervals than it has
 */

extern int printf(const char *fmt, ...);
extern void *malloc(unsigned long size);
extern void *calloc(unsigned long n, unsigned long size);
extern void free(void *p);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern int strcmp(const char *a, const char *b);

#include "../../rach2/sys/media/uvc.c"

extern long kheap_host_blocks;

static int fails;

#define CHECK(what, cond)                 \
    do {                                  \
        if (!(cond)) {                    \
            printf("  FAIL: %s\n", what); \
            fails++;                      \
        }                                 \
    } while (0)

/** Discard the message: no row reads the log. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
}

static int64_t clock_ns = 1000000000;

/** The monotonic clock, which a row moves. */
int64_t rtc_monotonic_ns(void)
{
    return clock_ns;
}

/** The one controller's place. */
int xhci_number(const struct xhci_ctrl *hc)
{
    (void)hc;
    return 0;
}

/** Every device is on root port 2 behind one hub's port 3. */
int usb_core_location(int index, struct usb_location *out)
{
    (void)index;
    k_memset(out, 0, sizeof(*out));
    out->root_port = 1;
    out->depth = 1;
    out->route = 3;
    return 0;
}

/* ---- the model camera's control requests ---- */

/* A control of the model: its unit and selector, its size, its answers. */
struct model_ctrl {
    int unit, selector, size;
    uint8_t info;
    int32_t min, max, res, def, cur;
    int fail; /* -errno for every request, 0 to answer */
};

#define MODEL_CTRLS 8
#define MODEL_LOG   64

static struct {
    struct model_ctrl ctrl[MODEL_CTRLS];
    int ctrls;
    uint8_t probe_set[48]; /* the last probe SET_CUR */
    uint8_t commit[48];    /* the last commit SET_CUR */
    int probe_len, commit_len;
    uint32_t answer_frame;   /* the probe's GET_CUR: dwMaxVideoFrameSize */
    uint32_t answer_payload; /* and dwMaxPayloadTransferSize */
    uint8_t answer_format;   /* a different format index, or 0 to agree */
    int probe_short;         /* GET_CUR answers this many bytes when set */
    uint8_t setup[MODEL_LOG][8];
    int requests;
    int alt[16]; /* each interface's setting */
    int alt_changes;
    int alt_rc;         /* what a change of setting returns */
    int unplug_in_wait; /* the next control request sees the camera go */
} cam_model;

static struct usb_function *the_function;

/** Give the model the `n` controls of `table`, each at its default. */
static void model_ctrls(const struct model_ctrl *table, int n)
{
    int i;

    for (i = 0; i < n && cam_model.ctrls < MODEL_CTRLS; i++) {
        struct model_ctrl *c = &cam_model.ctrl[cam_model.ctrls++];

        *c = table[i];
        c->cur = c->def;
    }
}

#define MODEL_CTRLS_OF(table) model_ctrls(table, (int)(sizeof(table) / sizeof(table[0])))

/** Store `v` in `size` bytes at `p`, little-endian. */
static void put_le(uint8_t *p, int size, int32_t v)
{
    int i;

    for (i = 0; i < size; i++) {
        p[i] = (uint8_t)((uint32_t)v >> (8 * i));
    }
}

static void unplug(void);

/* The holds of the function's record the driver has taken for its calls that
 * wait, and not given back. */
static int function_holds;

/** Hold the function's record: refused once the camera is unplugged. */
int usb_core_function_get(struct usb_function *function)
{
    CHECK("a hold names the function", function == the_function);
    if (function->gone) {
        return -ENODEV;
    }
    function_holds++;
    return 0;
}

/** Give a hold back. */
void usb_core_function_put(struct usb_function *function)
{
    (void)function;
    CHECK("a hold given back was taken", function_holds > 0);
    function_holds--;
}

/** The core's control request, answered by the model at once. */
int usb_core_control_wait(struct usb_function *function, const uint8_t *setup, uint8_t *buffer,
                          uint32_t length)
{
    int entity = setup[5], selector = setup[3], i;
    uint8_t request = setup[1];

    CHECK("a control request names the function", function == the_function);
    CHECK("and holds its record", function_holds > 0);
    if (cam_model.requests < MODEL_LOG) {
        k_memcpy(cam_model.setup[cam_model.requests], setup, 8);
    }
    cam_model.requests++;
    CHECK("its wLength is the length given", rd16(setup + 6) == length);
    if (cam_model.unplug_in_wait) {
        cam_model.unplug_in_wait = 0;
        unplug();
        return -ENODEV;
    }
    if (function->gone) {
        return -ENODEV;
    }
    if (setup[0] == 0x02 && request == 1) {
        return 0; /* CLEAR_FEATURE(ENDPOINT_HALT) */
    }
    if ((setup[0] & 0x7f) != 0x21) {
        return -EPIPE;
    }
    if (entity == 0) {
        if (selector == UVC_VS_PROBE_CONTROL && request == UVC_SET_CUR) {
            k_memcpy(cam_model.probe_set, buffer, length);
            cam_model.probe_len = (int)length;
            return (int)length;
        }
        if (selector == UVC_VS_PROBE_CONTROL && request == UVC_GET_CUR) {
            k_memcpy(buffer, cam_model.probe_set, length);
            if (cam_model.answer_format) {
                buffer[UVC_PROBE_FORMAT_INDEX] = cam_model.answer_format;
            }
            wr32(buffer + UVC_PROBE_MAX_FRAME_SIZE, cam_model.answer_frame);
            wr32(buffer + UVC_PROBE_MAX_PAYLOAD, cam_model.answer_payload);
            return cam_model.probe_short ? cam_model.probe_short : (int)length;
        }
        if (selector == UVC_VS_COMMIT_CONTROL && request == UVC_SET_CUR) {
            k_memcpy(cam_model.commit, buffer, length);
            cam_model.commit_len = (int)length;
            return (int)length;
        }
        return -EPIPE;
    }
    for (i = 0; i < cam_model.ctrls; i++) {
        struct model_ctrl *c = &cam_model.ctrl[i];

        if (c->unit != entity || c->selector != selector) {
            continue;
        }
        if (c->fail) {
            return c->fail;
        }
        switch (request) {
        case UVC_GET_INFO:
            buffer[0] = c->info;
            return 1;
        case UVC_GET_MIN:
            put_le(buffer, c->size, c->min);
            return c->size;
        case UVC_GET_MAX:
            put_le(buffer, c->size, c->max);
            return c->size;
        case UVC_GET_RES:
            put_le(buffer, c->size, c->res);
            return c->size;
        case UVC_GET_DEF:
            put_le(buffer, c->size, c->def);
            return c->size;
        case UVC_GET_CUR:
            put_le(buffer, c->size, c->cur);
            return c->size;
        case UVC_SET_CUR:
            c->cur = c->size == 2 && c->min < 0 ? (int16_t)rd16(buffer)
                     : c->size == 1             ? buffer[0]
                     : c->size == 2             ? (int32_t)rd16(buffer)
                                                : (int32_t)rd32(buffer);
            return c->size;
        default:
            return -EPIPE;
        }
    }
    return -EPIPE;
}

/* ---- the model core's transfers ---- */

#define MODEL_QUEUE 32

static struct {
    const struct usb_iso_transfer *iso[MODEL_QUEUE];
    const struct usb_transfer *bulk[MODEL_QUEUE];
    int endpoint[MODEL_QUEUE];
    int count;
    int submits;
    int refuse; /* what the next submissions fail with, 0 to take them */
} queue;

/** Queue `iso` or `bulk` on `endpoint`. */
static int model_queue(int endpoint, const struct usb_iso_transfer *iso,
                       const struct usb_transfer *bulk)
{
    if (queue.refuse) {
        return queue.refuse;
    }
    CHECK("no more transfers than the model holds", queue.count < MODEL_QUEUE);
    queue.iso[queue.count] = iso;
    queue.bulk[queue.count] = bulk;
    queue.endpoint[queue.count] = endpoint;
    queue.count++;
    queue.submits++;
    return 0;
}

int usb_core_submit(struct usb_function *function, int endpoint,
                    const struct usb_transfer *transfer)
{
    CHECK("a bulk transfer is the function's", function == the_function);
    return function->gone ? -ENODEV : model_queue(endpoint, 0, transfer);
}

int usb_core_iso_submit(struct usb_function *function, int endpoint,
                        const struct usb_iso_transfer *transfer)
{
    CHECK("an isochronous transfer is the function's", function == the_function);
    CHECK("of 1 to 32 packets", transfer->count >= 1 && transfer->count <= USB_ISO_MAX_PACKETS);
    return function->gone ? -ENODEV : model_queue(endpoint, transfer, 0);
}

/** Take the oldest queued transfer off the queue into `slot`. */
static void take_oldest(const struct usb_iso_transfer **iso, const struct usb_transfer **bulk,
                        int *endpoint)
{
    int i;

    *iso = queue.iso[0];
    *bulk = queue.bulk[0];
    *endpoint = queue.endpoint[0];
    for (i = 1; i < queue.count; i++) {
        queue.iso[i - 1] = queue.iso[i];
        queue.bulk[i - 1] = queue.bulk[i];
        queue.endpoint[i - 1] = queue.endpoint[i];
    }
    queue.count--;
}

/** Retire every queued transfer with `USB_XFER_FAILED`, as a stopped
 * endpoint's are reported. */
static void retire_all(void)
{
    while (queue.count > 0) {
        const struct usb_iso_transfer *iso;
        const struct usb_transfer *bulk;
        struct usb_completion done;
        int ep;

        take_oldest(&iso, &bulk, &ep);
        k_memset(&done, 0, sizeof(done));
        done.endpoint = ep;
        done.device = the_function->device;
        done.status = USB_XFER_FAILED;
        done.iso = iso;
        done.generation = iso ? iso->generation : bulk->generation;
        done.length = iso ? iso->length : bulk->length;
        done.residual = done.length;
        uvc_class_driver.completion(the_function, &done);
    }
}

int usb_core_set_interface_wait(struct usb_function *function, int interface, int alternate,
                                int *handles)
{
    int i, k;

    CHECK("a change of setting is the function's", function == the_function);
    CHECK("and holds its record", function_holds > 0);
    if (function->gone) {
        return -ENODEV;
    }
    retire_all();
    cam_model.alt_changes++;
    if (cam_model.alt_rc) {
        return cam_model.alt_rc;
    }
    for (i = 0; i < function->interfaces; i++) {
        struct usb_function_interface *ifc = &function->interface[i];

        if (ifc->number != interface) {
            continue;
        }
        for (k = 0; k < ifc->settings; k++) {
            if (ifc->setting[k].number == alternate) {
                int e;

                for (e = 0; e < ifc->setting[k].endpoints; e++) {
                    handles[e] = USB_ENDPOINT_HANDLE(ifc->setting[k].endpoint[e].number,
                                                     ifc->setting[k].endpoint[e].direction);
                }
                ifc->current = k;
                cam_model.alt[interface & 15] = alternate;
                return 0;
            }
        }
    }
    return -EINVAL;
}

/* ---- sysfs ---- */

static const struct sysfs_attr *attr_made;
static int attr_arg, attr_parent;

/** The one device there is, as `usb_sysfs_interface` is asked for it. */
uint32_t usb_core_generation(int index)
{
    (void)index;
    return 1;
}

int usb_sysfs_interface(int index, uint32_t generation, int ifnum)
{
    (void)index;
    (void)generation;
    return 100 + ifnum;
}

int sysfs_add_attr(int parent, const struct sysfs_attr *attr, void *obj, int arg)
{
    (void)obj;
    attr_made = attr;
    attr_arg = arg;
    attr_parent = parent;
    return 7;
}

/** The camera's `uvc_discarded`, as a number, or -1 for an error. */
static long discarded(void)
{
    char text[32];
    int32_t n;
    long v = 0;
    int i;

    if (!attr_made) {
        return -2;
    }
    n = attr_made->show(0, attr_arg, text, sizeof(text));
    if (n < 0) {
        return -1;
    }
    for (i = 0; i < n && text[i] >= '0' && text[i] <= '9'; i++) {
        v = v * 10 + (text[i] - '0');
    }
    return v;
}

/* ---- the model V4L2 core ---- */

#define MODEL_BUFFERS 8
#define MODEL_DONE    64

struct v4l2_dev {
    const struct v4l2_dev_ops *ops;
    void *priv;
    char name[32];
    char bus_info[32];
    int parent;
    int disconnected;
    int puts;
    int queue_errors;
    int refs; /* the driver's and any open file's */
};

static struct v4l2_dev video;
static struct v4l2_kbuf bufs[MODEL_BUFFERS];
static int queued[MODEL_BUFFERS], nqueued;
static struct {
    uint32_t index, bytesused, sequence;
    int error;
    uint32_t counter; /* the frame's first four bytes */
} done[MODEL_DONE];
static int ndone;
static int handed_while_gone;

struct v4l2_dev *v4l2_register(const struct v4l2_dev_ops *ops, void *priv, const char *name,
                               const char *bus_info, int (*parent)(int key), int key)
{
    k_memset(&video, 0, sizeof(video));
    video.ops = ops;
    video.priv = priv;
    video.refs = 1;
    k_memcpy(video.name, name, k_strlen(name) + 1);
    k_memcpy(video.bus_info, bus_info, k_strlen(bus_info) + 1);
    video.parent = parent ? parent(key) : 0;
    return &video;
}

struct v4l2_kbuf *v4l2_buffer_next(struct v4l2_dev *dev)
{
    int i, b;

    CHECK("buffers are taken from the camera's device", dev == &video);
    if (nqueued == 0 || video.disconnected) {
        return 0;
    }
    b = queued[0];
    for (i = 1; i < nqueued; i++) {
        queued[i - 1] = queued[i];
    }
    nqueued--;
    return &bufs[b];
}

void v4l2_buffer_done(struct v4l2_dev *dev, struct v4l2_kbuf *kbuf, uint32_t bytesused,
                      uint32_t sequence, uint64_t timestamp_ns, int error)
{
    (void)timestamp_ns;
    CHECK("buffers come back to the camera's device", dev == &video);
    handed_while_gone += video.disconnected;
    if (ndone < MODEL_DONE) {
        done[ndone].index = kbuf->index;
        done[ndone].bytesused = bytesused;
        done[ndone].sequence = sequence;
        done[ndone].error = error;
        done[ndone].counter = bytesused >= 4 ? rd32(kbuf->data) : 0xffffffffu;
    }
    ndone++;
}

void v4l2_disconnect(struct v4l2_dev *dev)
{
    CHECK("the camera's device is disconnected", dev == &video);
    video.disconnected++;
}

/** Record a queue error reported to the V4L2 core. */
void v4l2_queue_error(struct v4l2_dev *dev)
{
    CHECK("the live video queue is failed", dev == &video && !video.disconnected);
    video.queue_errors++;
}

void v4l2_put(struct v4l2_dev *dev)
{
    CHECK("the camera's device is put", dev == &video);
    video.puts++;
    if (--video.refs == 0 && video.ops->release) {
        video.ops->release(video.priv);
        video.priv = NULL;
    }
}

/** Queue every buffer, `capacity` bytes each. */
static void queue_buffers(int n, uint32_t capacity)
{
    int i;

    nqueued = 0;
    for (i = 0; i < n; i++) {
        free(bufs[i].data);
        bufs[i].index = (uint32_t)i;
        bufs[i].data = (uint8_t *)malloc(capacity);
        bufs[i].capacity = capacity;
        queued[nqueued++] = i;
    }
}

/** Queue buffer `index` again, as a reader's QBUF does. */
static void requeue(uint32_t index)
{
    queued[nqueued++] = (int)index;
}

/** Free the buffers' memory. */
static void free_buffers(void)
{
    int i;

    for (i = 0; i < MODEL_BUFFERS; i++) {
        free(bufs[i].data);
        bufs[i].data = 0;
    }
    nqueued = 0;
}

/* ---- the function, built from a configuration ---- */

static uint8_t *config_copy;

/**
 * Build the function of the interface association in `cfg`, `len` bytes,
 * as the core keeps it: every interface of the association, each with
 * every alternate setting and the descriptors after it to the next
 * interface or association, raw. A configuration with no association
 * gives one function of all its interfaces.
 */
static struct usb_function *build_function(const uint8_t *cfg, int len)
{
    struct usb_function *f = (struct usb_function *)calloc(1, sizeof(*f));
    const uint8_t *p, *end;
    struct usb_altsetting *s = 0;
    int i;

    config_copy = (uint8_t *)malloc((unsigned long)len);
    k_memcpy(config_copy, cfg, (size_t)len);
    end = config_copy + len;
    f->interface =
        (struct usb_function_interface *)calloc(8, sizeof(struct usb_function_interface));
    f->speed = USB_SPEED_HIGH;
    f->vendor = 0x0bda;
    f->product = 0x579a;
    f->device = 5;
    f->index = 2;
    f->config = 1;
    for (p = config_copy; end - p >= 2 && p[0] >= 2 && p[0] <= end - p; p += p[0]) {
        if (p[1] == 0x0b && p[0] >= 8) {
            f->class_code = p[4];
            f->subclass = p[5];
            f->protocol = p[6];
        } else if (p[1] == 4 && p[0] >= 9) {
            struct usb_function_interface *ifc = 0;

            for (i = 0; i < f->interfaces; i++) {
                if (f->interface[i].number == p[2]) {
                    ifc = &f->interface[i];
                }
            }
            if (!ifc) {
                ifc = &f->interface[f->interfaces++];
                ifc->number = p[2];
                ifc->setting = (struct usb_altsetting *)calloc(16, sizeof(struct usb_altsetting));
            }
            s = &ifc->setting[ifc->settings++];
            s->number = p[3];
            s->class_code = p[5];
            s->subclass = p[6];
            s->protocol = p[7];
            s->endpoint = (struct usb_endpoint *)calloc(4, sizeof(struct usb_endpoint));
            s->extra = p + p[0];
            s->extra_length = 0;
        } else if (s) {
            s->extra_length = (int)(p + p[0] - s->extra);
            if (p[1] == 5 && p[0] >= 7) {
                struct usb_endpoint *ep = &s->endpoint[s->endpoints++];
                uint32_t mps = rd16(p + 4);

                ep->number = p[2] & 15;
                ep->direction = (p[2] & 0x80) ? USB_DIR_IN : USB_DIR_OUT;
                ep->type = p[3] & 3;
                ep->max_packet = (int)(mps & 0x7ff);
                ep->interval = p[6];
                if (ep->type == USB_EP_ISOCHRONOUS || ep->type == USB_EP_INTERRUPT) {
                    ep->mult = (int)((mps >> 11) & 3);
                    ep->max_esit_payload = ep->max_packet * (ep->mult + 1);
                }
            }
        }
    }
    for (i = 0; i < f->interfaces; i++) {
        int k;

        for (k = 0; k < f->interface[i].settings; k++) {
            if (f->interface[i].setting[k].extra_length == 0) {
                f->interface[i].setting[k].extra = 0;
            }
        }
    }
    the_function = f;
    return f;
}

/** Free a function `build_function` made. */
static void free_function(struct usb_function *f)
{
    int i, k;

    for (i = 0; i < f->interfaces; i++) {
        for (k = 0; k < f->interface[i].settings; k++) {
            free(f->interface[i].setting[k].endpoint);
        }
        free(f->interface[i].setting);
    }
    free(f->interface);
    free(f);
    free(config_copy);
    config_copy = 0;
    the_function = 0;
}

/** Start a row: no camera, no requests, no buffers handed back. */
static void reset_models(void)
{
    k_memset(&cam_model, 0, sizeof(cam_model));
    k_memset(&queue, 0, sizeof(queue));
    ndone = 0;
    handed_while_gone = 0;
    attr_made = 0;
}

/** Build and attach a camera from `cfg`; its record, or NULL. */
static struct uvc_camera *plug(const uint8_t *cfg, int len)
{
    struct usb_function *f = build_function(cfg, len);

    if (!uvc_class_driver.match(f)) {
        return 0;
    }
    if (uvc_class_driver.attach(f) != 0) {
        return 0;
    }
    f->driver = &uvc_class_driver;
    return (struct uvc_camera *)f->priv;
}

/** The core's removal: gone, the transfers retired, detach. */
static void unplug(void)
{
    struct usb_function *f = the_function;

    f->gone = 1;
    uvc_class_driver.gone(f);
    retire_all();
    uvc_class_driver.detach(f);
}

/** Unplug and free the function at the end of a row. */
static void finish(void)
{
    struct usb_function *f = the_function;

    if (f && !f->gone) {
        unplug();
    }
    if (f) {
        free_function(f);
    }
    CHECK("every hold of the function's record is given back", function_holds == 0);
    free_buffers();
}

/* The Lenovo EasyCamera, 0bda:579a, UVC 1.00, as dev-log/88-desktops/88-8.md
 * records its lsusb -v: 971 bytes. */
static const uint8_t easycamera_config[971] = {
    0x09, 0x02, 0xcb, 0x03, 0x02, 0x01, 0x04, 0x80, 0xfa, 0x08, 0x0b, 0x00, 0x02, 0x0e, 0x03, 0x00,
    0x05, 0x09, 0x04, 0x00, 0x00, 0x01, 0x0e, 0x01, 0x00, 0x05, 0x0d, 0x24, 0x01, 0x00, 0x01, 0x4e,
    0x00, 0xc0, 0xe1, 0xe4, 0x00, 0x01, 0x01, 0x12, 0x24, 0x02, 0x01, 0x01, 0x02, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x04, 0x00, 0x00, 0x0b, 0x24, 0x05, 0x02, 0x01, 0x00, 0x00,
    0x02, 0x7f, 0x15, 0x00, 0x09, 0x24, 0x03, 0x03, 0x01, 0x01, 0x00, 0x04, 0x00, 0x1b, 0x24, 0x06,
    0x04, 0x8c, 0xa7, 0x29, 0x12, 0xb4, 0x47, 0x94, 0x40, 0xb0, 0xce, 0xdb, 0x07, 0x38, 0x6f, 0xb9,
    0x38, 0x03, 0x01, 0x02, 0x02, 0x01, 0x06, 0x00, 0x07, 0x05, 0x83, 0x03, 0x10, 0x00, 0x06, 0x05,
    0x25, 0x03, 0x10, 0x00, 0x09, 0x04, 0x01, 0x00, 0x00, 0x0e, 0x02, 0x00, 0x00, 0x10, 0x24, 0x01,
    0x03, 0xde, 0x02, 0x81, 0x00, 0x03, 0x02, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0b, 0x24, 0x06,
    0x01, 0x06, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x1e, 0x24, 0x07, 0x01, 0x00, 0x00, 0x05, 0xd0,
    0x02, 0x00, 0x00, 0x5e, 0x1a, 0x00, 0x00, 0x5e, 0x1a, 0x00, 0x20, 0x1c, 0x00, 0x15, 0x16, 0x05,
    0x00, 0x01, 0x15, 0x16, 0x05, 0x00, 0x1e, 0x24, 0x07, 0x02, 0x00, 0xa0, 0x00, 0x78, 0x00, 0x00,
    0xa0, 0x8c, 0x00, 0x00, 0xa0, 0x8c, 0x00, 0x00, 0x96, 0x00, 0x00, 0x15, 0x16, 0x05, 0x00, 0x01,
    0x15, 0x16, 0x05, 0x00, 0x1e, 0x24, 0x07, 0x03, 0x00, 0x40, 0x01, 0xf0, 0x00, 0x00, 0x80, 0x32,
    0x02, 0x00, 0x80, 0x32, 0x02, 0x00, 0x58, 0x02, 0x00, 0x15, 0x16, 0x05, 0x00, 0x01, 0x15, 0x16,
    0x05, 0x00, 0x1e, 0x24, 0x07, 0x04, 0x00, 0x80, 0x02, 0x68, 0x01, 0x00, 0x80, 0x97, 0x06, 0x00,
    0x80, 0x97, 0x06, 0x00, 0x08, 0x07, 0x00, 0x15, 0x16, 0x05, 0x00, 0x01, 0x15, 0x16, 0x05, 0x00,
    0x1e, 0x24, 0x07, 0x05, 0x00, 0x80, 0x02, 0xe0, 0x01, 0x00, 0x00, 0xca, 0x08, 0x00, 0x00, 0xca,
    0x08, 0x00, 0x60, 0x09, 0x00, 0x15, 0x16, 0x05, 0x00, 0x01, 0x15, 0x16, 0x05, 0x00, 0x1e, 0x24,
    0x07, 0x06, 0x00, 0x20, 0x03, 0x58, 0x02, 0x00, 0xa0, 0xbb, 0x0d, 0x00, 0xa0, 0xbb, 0x0d, 0x00,
    0xa6, 0x0e, 0x00, 0x15, 0x16, 0x05, 0x00, 0x01, 0x15, 0x16, 0x05, 0x00, 0x0a, 0x24, 0x03, 0x00,
    0x01, 0x80, 0x02, 0xe0, 0x01, 0x00, 0x06, 0x24, 0x0d, 0x01, 0x01, 0x04, 0x1b, 0x24, 0x04, 0x02,
    0x06, 0x59, 0x55, 0x59, 0x32, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b,
    0x71, 0x10, 0x01, 0x00, 0x00, 0x00, 0x00, 0x1e, 0x24, 0x05, 0x01, 0x00, 0x00, 0x05, 0xd0, 0x02,
    0x00, 0x00, 0x08, 0x07, 0x00, 0x00, 0x08, 0x07, 0x00, 0x20, 0x1c, 0x00, 0xd0, 0x12, 0x13, 0x00,
    0x01, 0xd0, 0x12, 0x13, 0x00, 0x22, 0x24, 0x05, 0x02, 0x00, 0xa0, 0x00, 0x78, 0x00, 0x00, 0x50,
    0x46, 0x00, 0x00, 0xa0, 0x8c, 0x00, 0x00, 0x96, 0x00, 0x00, 0x15, 0x16, 0x05, 0x00, 0x02, 0x15,
    0x16, 0x05, 0x00, 0x2a, 0x2c, 0x0a, 0x00, 0x22, 0x24, 0x05, 0x03, 0x00, 0x40, 0x01, 0xf0, 0x00,
    0x00, 0x40, 0x19, 0x01, 0x00, 0x80, 0x32, 0x02, 0x00, 0x58, 0x02, 0x00, 0x15, 0x16, 0x05, 0x00,
    0x02, 0x15, 0x16, 0x05, 0x00, 0x2a, 0x2c, 0x0a, 0x00, 0x22, 0x24, 0x05, 0x04, 0x00, 0x80, 0x02,
    0x68, 0x01, 0x00, 0xc0, 0x4b, 0x03, 0x00, 0x80, 0x97, 0x06, 0x00, 0x08, 0x07, 0x00, 0x15, 0x16,
    0x05, 0x00, 0x02, 0x15, 0x16, 0x05, 0x00, 0x2a, 0x2c, 0x0a, 0x00, 0x22, 0x24, 0x05, 0x05, 0x00,
    0x80, 0x02, 0xe0, 0x01, 0x00, 0x00, 0x65, 0x04, 0x00, 0x00, 0xca, 0x08, 0x00, 0x60, 0x09, 0x00,
    0x15, 0x16, 0x05, 0x00, 0x02, 0x15, 0x16, 0x05, 0x00, 0x2a, 0x2c, 0x0a, 0x00, 0x1e, 0x24, 0x05,
    0x06, 0x00, 0x20, 0x03, 0x58, 0x02, 0x00, 0xd0, 0xdd, 0x06, 0x00, 0xd0, 0xdd, 0x06, 0x00, 0xa6,
    0x0e, 0x00, 0x2a, 0x2c, 0x0a, 0x00, 0x01, 0x2a, 0x2c, 0x0a, 0x00, 0x0a, 0x24, 0x03, 0x00, 0x01,
    0x80, 0x02, 0xe0, 0x01, 0x00, 0x06, 0x24, 0x0d, 0x01, 0x01, 0x04, 0x38, 0x24, 0x0e, 0x03, 0x06,
    0x4d, 0x34, 0x32, 0x30, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71,
    0x32, 0x56, 0x55, 0x59, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71,
    0x33, 0x56, 0x55, 0x59, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71,
    0x00, 0x01, 0x00, 0x22, 0x24, 0x0f, 0x01, 0x00, 0x00, 0x05, 0xd0, 0x02, 0x00, 0x00, 0x65, 0x04,
    0x00, 0x00, 0xca, 0x08, 0x00, 0x20, 0x1c, 0x00, 0x40, 0x42, 0x0f, 0x00, 0x02, 0x40, 0x42, 0x0f,
    0x00, 0x80, 0x84, 0x1e, 0x00, 0x1e, 0x24, 0x0f, 0x02, 0x00, 0xa0, 0x00, 0x78, 0x00, 0x00, 0xa0,
    0x8c, 0x00, 0x00, 0xa0, 0x8c, 0x00, 0x00, 0x96, 0x00, 0x00, 0x15, 0x16, 0x05, 0x00, 0x01, 0x15,
    0x16, 0x05, 0x00, 0x1e, 0x24, 0x0f, 0x03, 0x00, 0x40, 0x01, 0xf0, 0x00, 0x00, 0x80, 0x32, 0x02,
    0x00, 0x80, 0x32, 0x02, 0x00, 0x58, 0x02, 0x00, 0x15, 0x16, 0x05, 0x00, 0x01, 0x15, 0x16, 0x05,
    0x00, 0x1e, 0x24, 0x0f, 0x04, 0x00, 0x80, 0x02, 0x68, 0x01, 0x00, 0x80, 0x97, 0x06, 0x00, 0x80,
    0x97, 0x06, 0x00, 0x08, 0x07, 0x00, 0x15, 0x16, 0x05, 0x00, 0x01, 0x15, 0x16, 0x05, 0x00, 0x1e,
    0x24, 0x0f, 0x05, 0x00, 0x80, 0x02, 0xe0, 0x01, 0x00, 0x00, 0xca, 0x08, 0x00, 0x00, 0xca, 0x08,
    0x00, 0x60, 0x09, 0x00, 0x15, 0x16, 0x05, 0x00, 0x01, 0x15, 0x16, 0x05, 0x00, 0x2e, 0x24, 0x0f,
    0x06, 0x00, 0x20, 0x03, 0x58, 0x02, 0x00, 0xf0, 0x49, 0x02, 0x00, 0xb0, 0x71, 0x0b, 0x00, 0xa6,
    0x0e, 0x00, 0x80, 0x1a, 0x06, 0x00, 0x05, 0x80, 0x1a, 0x06, 0x00, 0x20, 0xa1, 0x07, 0x00, 0x2a,
    0x2c, 0x0a, 0x00, 0x40, 0x42, 0x0f, 0x00, 0x80, 0x84, 0x1e, 0x00, 0x0a, 0x24, 0x03, 0x00, 0x01,
    0x80, 0x02, 0xe0, 0x01, 0x00, 0x06, 0x24, 0x0d, 0x01, 0x01, 0x04, 0x09, 0x04, 0x01, 0x01, 0x01,
    0x0e, 0x02, 0x00, 0x00, 0x07, 0x05, 0x81, 0x05, 0x80, 0x00, 0x01, 0x09, 0x04, 0x01, 0x02, 0x01,
    0x0e, 0x02, 0x00, 0x00, 0x07, 0x05, 0x81, 0x05, 0x00, 0x02, 0x01, 0x09, 0x04, 0x01, 0x03, 0x01,
    0x0e, 0x02, 0x00, 0x00, 0x07, 0x05, 0x81, 0x05, 0x00, 0x04, 0x01, 0x09, 0x04, 0x01, 0x04, 0x01,
    0x0e, 0x02, 0x00, 0x00, 0x07, 0x05, 0x81, 0x05, 0x00, 0x0b, 0x01, 0x09, 0x04, 0x01, 0x05, 0x01,
    0x0e, 0x02, 0x00, 0x00, 0x07, 0x05, 0x81, 0x05, 0x00, 0x0c, 0x01, 0x09, 0x04, 0x01, 0x06, 0x01,
    0x0e, 0x02, 0x00, 0x00, 0x07, 0x05, 0x81, 0x05, 0x80, 0x13, 0x01, 0x09, 0x04, 0x01, 0x07, 0x01,
    0x0e, 0x02, 0x00, 0x00, 0x07, 0x05, 0x81, 0x05, 0x00, 0x14, 0x01,
};

/* The emulated camera of tests/fixtures/uvcredir/, UVC 1.10, isochronous, as
 * uvcredir.py's config_descriptor(False) gives it. */
static const uint8_t uvcredir_iso_config[248] = {
    0x09, 0x02, 0xf8, 0x00, 0x02, 0x01, 0x00, 0x80, 0xfa, 0x08, 0x0b, 0x00, 0x02, 0x0e, 0x03, 0x00,
    0x00, 0x09, 0x04, 0x00, 0x00, 0x00, 0x0e, 0x01, 0x00, 0x00, 0x0d, 0x24, 0x01, 0x10, 0x01, 0x34,
    0x00, 0x00, 0x6c, 0xdc, 0x02, 0x01, 0x01, 0x12, 0x24, 0x02, 0x01, 0x01, 0x02, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x0c, 0x24, 0x05, 0x02, 0x01, 0x00, 0x00,
    0x02, 0x03, 0x00, 0x00, 0x00, 0x09, 0x24, 0x03, 0x03, 0x01, 0x01, 0x00, 0x02, 0x00, 0x09, 0x04,
    0x01, 0x00, 0x00, 0x0e, 0x02, 0x00, 0x00, 0x0f, 0x24, 0x01, 0x02, 0x71, 0x00, 0x81, 0x00, 0x03,
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x1b, 0x24, 0x04, 0x01, 0x01, 0x59, 0x55, 0x59, 0x32, 0x00,
    0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71, 0x10, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x1e, 0x24, 0x05, 0x01, 0x00, 0x80, 0x02, 0xe0, 0x01, 0x00, 0x00, 0xca, 0x08, 0x00, 0x00,
    0xca, 0x08, 0x00, 0x60, 0x09, 0x00, 0x15, 0x16, 0x05, 0x00, 0x01, 0x15, 0x16, 0x05, 0x00, 0x0b,
    0x24, 0x06, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x1e, 0x24, 0x07, 0x01, 0x00, 0x00,
    0x05, 0xd0, 0x02, 0x00, 0x00, 0x5e, 0x1a, 0x00, 0x00, 0x5e, 0x1a, 0x00, 0x20, 0x1c, 0x00, 0x15,
    0x16, 0x05, 0x00, 0x01, 0x15, 0x16, 0x05, 0x00, 0x09, 0x04, 0x01, 0x01, 0x01, 0x0e, 0x02, 0x00,
    0x00, 0x07, 0x05, 0x81, 0x05, 0x00, 0x04, 0x01, 0x09, 0x04, 0x01, 0x02, 0x01, 0x0e, 0x02, 0x00,
    0x00, 0x07, 0x05, 0x81, 0x05, 0x00, 0x0c, 0x01, 0x09, 0x04, 0x01, 0x03, 0x01, 0x0e, 0x02, 0x00,
    0x00, 0x07, 0x05, 0x81, 0x05, 0x00, 0x14, 0x01,
};

/* The same camera with -b: bulk, setting 0 alone. */
static const uint8_t uvcredir_bulk_config[207] = {
    0x09, 0x02, 0xcf, 0x00, 0x02, 0x01, 0x00, 0x80, 0xfa, 0x08, 0x0b, 0x00, 0x02, 0x0e, 0x03, 0x00,
    0x00, 0x09, 0x04, 0x00, 0x00, 0x00, 0x0e, 0x01, 0x00, 0x00, 0x0d, 0x24, 0x01, 0x10, 0x01, 0x34,
    0x00, 0x00, 0x6c, 0xdc, 0x02, 0x01, 0x01, 0x12, 0x24, 0x02, 0x01, 0x01, 0x02, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x0c, 0x24, 0x05, 0x02, 0x01, 0x00, 0x00,
    0x02, 0x03, 0x00, 0x00, 0x00, 0x09, 0x24, 0x03, 0x03, 0x01, 0x01, 0x00, 0x02, 0x00, 0x09, 0x04,
    0x01, 0x00, 0x01, 0x0e, 0x02, 0x00, 0x00, 0x0f, 0x24, 0x01, 0x02, 0x71, 0x00, 0x81, 0x00, 0x03,
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x1b, 0x24, 0x04, 0x01, 0x01, 0x59, 0x55, 0x59, 0x32, 0x00,
    0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71, 0x10, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x1e, 0x24, 0x05, 0x01, 0x00, 0x80, 0x02, 0xe0, 0x01, 0x00, 0x00, 0xca, 0x08, 0x00, 0x00,
    0xca, 0x08, 0x00, 0x60, 0x09, 0x00, 0x15, 0x16, 0x05, 0x00, 0x01, 0x15, 0x16, 0x05, 0x00, 0x0b,
    0x24, 0x06, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x1e, 0x24, 0x07, 0x01, 0x00, 0x00,
    0x05, 0xd0, 0x02, 0x00, 0x00, 0x5e, 0x1a, 0x00, 0x00, 0x5e, 0x1a, 0x00, 0x20, 0x1c, 0x00, 0x15,
    0x16, 0x05, 0x00, 0x01, 0x15, 0x16, 0x05, 0x00, 0x07, 0x05, 0x81, 0x02, 0x00, 0x02, 0x00,
};

/* ---- feeding a stream ---- */

static struct {
    const struct usb_iso_transfer *t; /* the transfer being filled */
    int ep;
    int next; /* its next packet */
} feed;

/** Complete the transfer being filled, whatever packets it has left
 * empty. */
static void feed_complete(void)
{
    struct usb_completion c;
    uint32_t moved = 0;
    int i;

    if (!feed.t) {
        return;
    }
    for (i = feed.next; i < feed.t->count; i++) {
        feed.t->packets[i].actual = 0;
        feed.t->packets[i].status = USB_XFER_OK;
    }
    for (i = 0; i < feed.t->count; i++) {
        moved += feed.t->packets[i].actual;
    }
    k_memset(&c, 0, sizeof(c));
    c.endpoint = feed.ep;
    c.status = USB_XFER_OK;
    c.iso = feed.t;
    c.generation = feed.t->generation;
    c.length = feed.t->length;
    c.residual = c.length - moved;
    feed.t = 0;
    uvc_class_driver.completion(the_function, &c);
}

/** Put one isochronous packet of `len` bytes at `data`, or lost when
 * `status` says so, into the next free packet of the oldest transfer. */
static void feed_packet(const uint8_t *data, uint32_t len, int status)
{
    struct usb_iso_packet *pk;

    if (!feed.t) {
        const struct usb_transfer *bulk;

        if (queue.count == 0) {
            CHECK("a transfer is queued to take the packet", 0);
            return;
        }
        take_oldest(&feed.t, &bulk, &feed.ep);
        feed.next = 0;
    }
    pk = &feed.t->packets[feed.next++];
    CHECK("a packet fits its place", len <= pk->length);
    if (status == USB_XFER_OK) {
        k_memcpy(feed.t->buffer + pk->offset, data, len);
    }
    pk->actual = status == USB_XFER_OK ? len : 0;
    pk->status = status;
    if (feed.next == feed.t->count) {
        feed_complete();
    }
}

#define FRAME_EOF  1 /* EOF on the last payload */
#define FRAME_ERR  2 /* the error bit on every payload */
#define FRAME_LOSE 4 /* the third packet is lost */
#define FRAME_HALF 8 /* every packet carries half what it could */

/**
 * Send a frame of `size` bytes, its first four the little-endian `counter`
 * and the rest the counter's low byte, as payloads of at most `psize`
 * bytes with FID `fid` and a two-byte header, then one header-only payload
 * as a camera sends between frames.
 */
static void feed_frame(uint32_t counter, uint32_t size, int fid, uint32_t psize, int flags)
{
    static uint8_t pkt[4096];
    uint32_t sent = 0, room = psize - 2;
    int n = 0;

    if (flags & FRAME_HALF) {
        room = room / 2;
    }
    while (sent < size) {
        uint32_t take = size - sent < room ? size - sent : room, i;

        pkt[0] = 2;
        pkt[1] = (uint8_t)(UVC_STREAM_EOH | (fid & 1));
        if (flags & FRAME_ERR) {
            pkt[1] |= UVC_STREAM_ERR;
        }
        if ((flags & FRAME_EOF) && sent + take == size) {
            pkt[1] |= UVC_STREAM_EOF;
        }
        for (i = 0; i < take; i++) {
            uint32_t at = sent + i;

            pkt[2 + i] = at < 4 ? (uint8_t)(counter >> (8 * at)) : (uint8_t)counter;
        }
        feed_packet(pkt, take + 2, (flags & FRAME_LOSE) && n == 2 ? USB_XFER_FAILED : USB_XFER_OK);
        sent += take;
        n++;
    }
    pkt[0] = 2;
    pkt[1] = (uint8_t)(UVC_STREAM_EOH | (fid & 1));
    feed_packet(pkt, 2, USB_XFER_OK);
}

/** Whether the frames handed back from `from` on have counters and
 * sequence numbers rising by one from `counter` and `sequence`, each of
 * `size` bytes. */
static int frames_in_order(int from, uint32_t counter, uint32_t sequence, uint32_t size)
{
    int i;

    for (i = from; i < ndone && i < MODEL_DONE; i++) {
        uint32_t k = (uint32_t)(i - from);

        if (done[i].error || done[i].bytesused != size || done[i].counter != counter + k ||
            done[i].sequence != sequence + k) {
            printf("  frame %d: counter %u sequence %u bytes %u error %d\n", i,
                   (unsigned)done[i].counter, (unsigned)done[i].sequence,
                   (unsigned)done[i].bytesused, done[i].error);
            return 0;
        }
    }
    return 1;
}

/* ---- calls through the V4L2 operations ---- */

/** VIDIOC_STREAMON through the camera's operations. */
static int stream_on(void)
{
    return video.ops->stream_on(video.priv);
}

/** VIDIOC_STREAMOFF through the camera's operations. */
static int stream_off(void)
{
    return video.ops->stream_off(video.priv);
}

/** VIDIOC_S_FMT of `fourcc` at `w` by `h`, the answer in `pix`. */
static int s_fmt(uint32_t fourcc, uint32_t w, uint32_t h, struct v4l2_pix_format *pix)
{
    k_memset(pix, 0, sizeof(*pix));
    pix->pixelformat = fourcc;
    pix->width = w;
    pix->height = h;
    return video.ops->s_fmt(video.priv, pix);
}

/** Return each buffer handed back to the queue. */
static void requeue_done(int from)
{
    int i;

    for (i = from; i < ndone && i < MODEL_DONE; i++) {
        requeue(done[i].index);
    }
}

/* ---- the rows ---- */

/** The EasyCamera's formats, in descriptor order, and its sysfs file. */
static void easycamera_formats(void)
{
    struct v4l2_fmtdesc fd;

    k_memset(&fd, 0, sizeof(fd));
    CHECK("format 0 is MJPEG, compressed", video.ops->enum_fmt(video.priv, &fd) == 0 &&
                                               fd.pixelformat == V4L2_PIX_FMT_MJPEG &&
                                               fd.flags == V4L2_FMT_FLAG_COMPRESSED);
    fd.index = 1;
    CHECK("format 1 is YUYV", video.ops->enum_fmt(video.priv, &fd) == 0 &&
                                  fd.pixelformat == V4L2_PIX_FMT_YUYV && fd.flags == 0);
    fd.index = 2;
    CHECK("and there is no format 2", video.ops->enum_fmt(video.priv, &fd) == -EINVAL);
    CHECK("the attribute is made at the first call", attr_made && attr_parent == 100);
    CHECK("and reads no discard", discarded() == 0);
}

/** The EasyCamera's frame sizes and intervals. */
static void easycamera_sizes(void)
{
    struct v4l2_frmsizeenum fs;
    struct v4l2_frmivalenum fi;
    int n;

    k_memset(&fs, 0, sizeof(fs));
    fs.pixel_format = V4L2_PIX_FMT_MJPEG;
    for (n = 0; video.ops->enum_framesizes(video.priv, &fs) == 0; n++) {
        fs.index++;
    }
    CHECK("MJPEG has six frame sizes", n == 6);
    fs.index = 0;
    CHECK("the first 1280x720, in descriptor order",
          video.ops->enum_framesizes(video.priv, &fs) == 0 && fs.u.discrete.width == 1280 &&
              fs.u.discrete.height == 720 && fs.type == V4L2_FRMSIZE_TYPE_DISCRETE);

    k_memset(&fi, 0, sizeof(fi));
    fi.pixel_format = V4L2_PIX_FMT_YUYV;
    fi.width = 1280;
    fi.height = 720;
    CHECK("YUYV 1280x720 runs at 1/8 s", video.ops->enum_frameintervals(video.priv, &fi) == 0 &&
                                             fi.u.discrete.numerator == 1 &&
                                             fi.u.discrete.denominator == 8);
    fi.width = 640;
    fi.height = 480;
    fi.index = 1;
    CHECK("YUYV 640x480's second interval is 1/15 s",
          video.ops->enum_frameintervals(video.priv, &fi) == 0 && fi.u.discrete.numerator == 1 &&
              fi.u.discrete.denominator == 15);
    fi.index = 2;
    CHECK("and it has no third", video.ops->enum_frameintervals(video.priv, &fi) == -EINVAL);
}

/** TRY_FMT, S_FMT and the frame interval on the EasyCamera. */
static void easycamera_modes(struct uvc_camera *cam)
{
    struct v4l2_pix_format pix;
    struct v4l2_streamparm parm;

    k_memset(&pix, 0, sizeof(pix));
    CHECK("a zeroed format tries as the default: MJPEG 1280x720",
          video.ops->try_fmt(video.priv, &pix) == 0 && pix.pixelformat == V4L2_PIX_FMT_MJPEG &&
              pix.width == 1280 && pix.height == 720 && pix.sizeimage == 1843200 &&
              pix.bytesperline == 0);
    pix.pixelformat = V4L2_PIX_FMT_YUYV;
    pix.width = 641;
    pix.height = 470;
    CHECK("641x470 YUYV tries as 640x480, 1280 bytes a line",
          video.ops->try_fmt(video.priv, &pix) == 0 && pix.width == 640 && pix.height == 480 &&
              pix.bytesperline == 1280 && pix.sizeimage == 614400);
    pix.pixelformat = V4L2_PIX_FMT_NV12;
    pix.width = 160;
    pix.height = 120;
    CHECK("a format the camera lacks tries as its first",
          video.ops->try_fmt(video.priv, &pix) == 0 && pix.pixelformat == V4L2_PIX_FMT_MJPEG &&
              pix.width == 160);

    CHECK("S_FMT takes YUYV 640x480", s_fmt(V4L2_PIX_FMT_YUYV, 640, 480, &pix) == 0);
    k_memset(&parm, 0, sizeof(parm));
    CHECK("at its default interval, 1/30 s",
          video.ops->g_parm(video.priv, &parm) == 0 &&
              parm.parm.capture.timeperframe.numerator == 1 &&
              parm.parm.capture.timeperframe.denominator == 30 &&
              parm.parm.capture.capability == V4L2_CAP_TIMEPERFRAME);
    parm.parm.capture.timeperframe.numerator = 1;
    parm.parm.capture.timeperframe.denominator = 12;
    CHECK("S_PARM of 1/12 s takes the nearest, 1/15 s",
          video.ops->s_parm(video.priv, &parm) == 0 &&
              parm.parm.capture.timeperframe.denominator == 15 && cam->cur_interval == 666666);
}

/** The EasyCamera's controls and QUERYCAP. */
static void easycamera_controls(void)
{
    struct v4l2_queryctrl q;
    struct v4l2_control c;
    struct v4l2_capability cap;
    uint32_t ids[16];
    int n;

    k_memset(&q, 0, sizeof(q));
    q.id = V4L2_CTRL_FLAG_NEXT_CTRL;
    for (n = 0; n < 16 && video.ops->queryctrl(video.priv, &q) == 0; n++) {
        ids[n] = q.id;
        q.id |= V4L2_CTRL_FLAG_NEXT_CTRL;
    }
    CHECK("six controls: the camera has no gain and of exposure only its priority", n == 6);
    CHECK("in the order of their ids",
          n == 6 && ids[0] == V4L2_CID_BRIGHTNESS && ids[1] == V4L2_CID_CONTRAST &&
              ids[2] == V4L2_CID_SATURATION && ids[3] == V4L2_CID_AUTO_WHITE_BALANCE &&
              ids[4] == V4L2_CID_WHITE_BALANCE_TEMPERATURE &&
              ids[5] == V4L2_CID_EXPOSURE_AUTO_PRIORITY);
    q.id = V4L2_CID_EXPOSURE_AUTO_PRIORITY;
    c.id = V4L2_CID_EXPOSURE_AUTO_PRIORITY;
    CHECK("Auto-Exposure Priority is a boolean read with neither range nor default",
          video.ops->queryctrl(video.priv, &q) == 0 && q.type == V4L2_CTRL_TYPE_BOOLEAN &&
              q.minimum == 0 && q.maximum == 1 && q.step == 1 && q.default_value == 0 &&
              video.ops->g_ctrl(video.priv, &c) == 0 && c.value == 1);
    c.value = 0;
    CHECK("and set to hold the frame rate",
          video.ops->s_ctrl(video.priv, &c) == 0 && cam_model.ctrl[5].cur == 0);
    q.id = V4L2_CID_WHITE_BALANCE_TEMPERATURE;
    CHECK("white balance's range is the camera's",
          video.ops->queryctrl(video.priv, &q) == 0 && q.minimum == 2800 && q.maximum == 6500 &&
              q.step == 10 && q.default_value == 4600 && q.flags == 0);
    q.id = V4L2_CID_GAIN;
    CHECK("gain is not there", video.ops->queryctrl(video.priv, &q) == -EINVAL);
    CHECK("QUERYCAP gives the driver and the capture caps",
          video.ops->querycap(video.priv, &cap) == 0 &&
              strcmp((const char *)cap.driver, "uvcvideo") == 0 &&
              (cap.device_caps & (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING)) ==
                  (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING));
}

/** The EasyCamera's default mode streamed: its 26-byte probe and the
 * setting chosen for each payload. */
static void easycamera_stream(struct uvc_camera *cam)
{
    struct v4l2_pix_format pix;

    /* The default mode, as Linux streams it: MJPEG 1280x720. */
    CHECK("S_FMT takes MJPEG 1280x720", s_fmt(V4L2_PIX_FMT_MJPEG, 1280, 720, &pix) == 0);
    cam_model.answer_frame = 0;
    cam_model.answer_payload = 0xffff0c00u;
    queue_buffers(4, 1843200);
    CHECK("the stream starts", stream_on() == 0);
    CHECK("its probe is UVC 1.0's 26 bytes, with format 1 frame 1 at 1/30 s",
          cam_model.probe_len == 26 && cam_model.probe_set[2] == 1 && cam_model.probe_set[3] == 1 &&
              rd32(cam_model.probe_set + 4) == 333333 && rd16(cam_model.probe_set) == 1);
    CHECK("and its commit 26 bytes", cam_model.commit_len == 26);
    CHECK("a payload with its high bits set is taken as 3072 bytes", cam->max_payload == 3072);
    CHECK("a frame size of zero is the frame's", cam->max_frame == 1843200);
    CHECK("setting 7 carries 3 x 1024", cam_model.alt[1] == 7);
    CHECK("eight transfers of 32 packets of 3072",
          queue.count == 8 && queue.iso[0]->count == 32 && queue.iso[0]->packets[1].offset == 3072);
    CHECK("the stream stops", stream_off() == 0 && cam_model.alt[1] == 0);

    cam_model.answer_payload = 2600;
    CHECK("the stream starts again", stream_on() == 0);
    CHECK("2600 bytes take setting 6, 3 x 896", cam_model.alt[1] == 6);
    CHECK("the stream stops", stream_off() == 0);
    cam_model.answer_payload = 4000;
    CHECK("4000 bytes are more than any setting carries", stream_on() == -EIO);
    CHECK("and nothing was queued", queue.count == 0 && cam_model.alt[1] == 0);
}

/** The EasyCamera: its formats, frames, intervals, controls and probe. */
static void row_easycamera(void)
{
    static const struct model_ctrl easy_ctrls[] = {
        {2, UVC_PU_BRIGHTNESS_CONTROL, 2, 3, -64, 64, 1, 0, 0, 0},
        {2, UVC_PU_CONTRAST_CONTROL, 2, 3, 0, 95, 1, 32, 0, 0},
        {2, UVC_PU_SATURATION_CONTROL, 2, 3, 0, 100, 1, 64, 0, 0},
        {2, UVC_PU_WHITE_BALANCE_TEMPERATURE_CONTROL, 2, 3, 2800, 6500, 10, 4600, 0, 0},
        {2, UVC_PU_WHITE_BALANCE_TEMPERATURE_AUTO_CONTROL, 1, 3, 0, 1, 1, 1, 0, 0},
        {1, UVC_CT_AE_PRIORITY_CONTROL, 1, 3, 0, 0, 0, 1, 1, 0}, /* a GET_DEF read would give 1 */
    };
    struct uvc_camera *cam;

    printf("easycamera\n");
    reset_models();
    MODEL_CTRLS_OF(easy_ctrls);
    cam = plug(easycamera_config, sizeof(easycamera_config));
    CHECK("the EasyCamera is taken", cam != 0);
    if (!cam) {
        finish();
        return;
    }
    CHECK("as UVC 1.00", cam->version == 0x0100);
    CHECK("its VideoControl interface 0 and VideoStreaming interface 1",
          cam->vc_interface == 0 && cam->vs_interface == 1);
    CHECK("streaming from endpoint 0x81, isochronous", cam->endpoint_addr == 0x81 && !cam->bulk);
    CHECK("named as Linux names a camera without its strings",
          strcmp(video.name, "UVC Camera (0bda:579a)") == 0);
    CHECK("with its bus path", strcmp(video.bus_info, "usb-1-2.3") == 0);
    CHECK("below its VideoControl interface", video.parent == 100);
    CHECK("two formats: the frame-based third is passed over", cam->formats == 2);
    easycamera_formats();
    easycamera_sizes();
    easycamera_modes(cam);
    easycamera_controls();
    easycamera_stream(cam);
    finish();
    CHECK("the device was put once", video.puts == 1 && video.disconnected == 1);
    CHECK("the discard count has gone with the camera", discarded() == -1);
}

/** Refuse a probe that changes the format before any commit or route change. */
static void check_probe_refusal(void)
{
    cam_model.answer_format = 2;
    CHECK("the camera's MJPEG reply to a YUYV probe fails before commit",
          stream_on() == -EIO && cam_model.commit_len == 0 && cam_model.alt_changes == 0);
    cam_model.answer_format = 0;
}

/** A stream whose transfers the controller takes none of is off again, on
 * setting 0 with no buffer handed back: ENOMEM when it had no memory for them,
 * so that STREAMON can run again, and EIO otherwise. */
static void check_submit_refusal(void)
{
    int from = ndone;

    queue.refuse = -ENOMEM;
    CHECK("a stream the controller has no memory for is ENOMEM", stream_on() == -ENOMEM);
    CHECK("off again, with its buffers still queued",
          cam_model.alt[1] == 0 && queue.count == 0 && ndone == from);
    queue.refuse = -EIO;
    CHECK("and one it takes nothing of is EIO", stream_on() == -EIO);
    CHECK("off again too", cam_model.alt[1] == 0 && queue.count == 0 && ndone == from);
    queue.refuse = 0;
    cam_model.alt_changes = 0;
}

/** The emulated camera's YUYV stream, the bad frame, and a restart. */
static void row_uvcredir(void)
{
    static const struct model_ctrl redir_ctrls[] = {
        {2, UVC_PU_BRIGHTNESS_CONTROL, 2, 3, -64, 64, 1, 0, 0, 0},
        {2, UVC_PU_CONTRAST_CONTROL, 2, 3, 0, 100, 1, 50, 0, 0},
    };
    struct uvc_camera *cam;
    struct v4l2_pix_format pix;
    int i, from;
    uint32_t counter = 100;

    printf("uvcredir\n");
    reset_models();
    MODEL_CTRLS_OF(redir_ctrls);
    cam = plug(uvcredir_iso_config, sizeof(uvcredir_iso_config));
    CHECK("the emulated camera is taken", cam != 0);
    if (!cam) {
        finish();
        return;
    }
    CHECK("as UVC 1.10", cam->version == 0x0110);
    CHECK("with YUYV first and MJPEG second", cam->formats == 2 &&
                                                  cam->format[0].fourcc == V4L2_PIX_FMT_YUYV &&
                                                  cam->format[1].fourcc == V4L2_PIX_FMT_MJPEG);
    CHECK("S_FMT takes YUYV 640x480", s_fmt(V4L2_PIX_FMT_YUYV, 640, 480, &pix) == 0);
    cam_model.answer_frame = 614400;
    cam_model.answer_payload = 3072;
    queue_buffers(4, 614400);
    check_probe_refusal();
    check_submit_refusal();
    CHECK("the stream starts", stream_on() == 0);
    CHECK("its probe is UVC 1.1's 34 bytes",
          cam_model.probe_len == 34 && cam_model.commit_len == 34);
    CHECK("the commit is the probe's answer",
          rd32(cam_model.commit + UVC_PROBE_MAX_PAYLOAD) == 3072 &&
              rd32(cam_model.commit + UVC_PROBE_MAX_FRAME_SIZE) == 614400);
    CHECK("setting 3 carries 3072", cam_model.alt[1] == 3 && cam_model.alt_changes == 1);
    CHECK("eight transfers are queued", queue.count == 8 && queue.submits == 8);
    CHECK("on the endpoint's handle", queue.endpoint[0] == USB_ENDPOINT_HANDLE(1, USB_DIR_IN));

    for (i = 0; i < 6; i++) {
        feed_frame(counter + (uint32_t)i, 614400, i & 1, 3072, FRAME_EOF);
        requeue_done(ndone - 1 < 0 ? 0 : ndone - 1);
    }
    feed_complete();
    CHECK("six frames came back", ndone == 6);
    CHECK("whole, in order, sequence 0 on", frames_in_order(0, counter, 0, 614400));
    CHECK("no frame was discarded", discarded() == 0);
    CHECK("the transfers are given back as they end", queue.count == 8);

    /* The bad frame: the error bit on every payload. */
    from = ndone;
    feed_frame(counter + 6, 614400, 0, 3072, FRAME_EOF | FRAME_ERR);
    feed_frame(counter + 7, 614400, 1, 3072, FRAME_EOF);
    feed_frame(counter + 8, 614400, 0, 3072, FRAME_EOF);
    feed_complete();
    CHECK("the bad frame is not handed back", ndone == from + 2);
    CHECK("the next has sequence 7: one gap", ndone == from + 2 && done[from].sequence == 7 &&
                                                  done[from].counter == counter + 7 &&
                                                  done[from + 1].sequence == 8);
    CHECK("and the discard is counted", discarded() == 1);

    /* Stream off and on again: setting 0, then setting 3. */
    CHECK("the stream stops", stream_off() == 0);
    CHECK("on setting 0, the transfers retired", cam_model.alt[1] == 0 && queue.count == 0);
    CHECK("the buffer being filled came back marked",
          ndone == from + 3 && done[from + 2].error == 1 && done[from + 2].bytesused == 0);
    CHECK("every transfer buffer is freed", cam->xfer[0].buffer == 0 && cam->xfer[7].buffer == 0);
    queue_buffers(4, 614400);
    from = ndone;
    CHECK("the stream starts again", stream_on() == 0 && cam_model.alt[1] == 3);
    feed_frame(500, 614400, 1, 3072, FRAME_EOF);
    feed_frame(501, 614400, 0, 3072, FRAME_EOF);
    feed_frame(502, 614400, 1, 3072, FRAME_EOF);
    feed_complete();
    CHECK("its sequence starts at 0 again",
          ndone == from + 3 && frames_in_order(from, 500, 0, 614400));
    CHECK("S_FMT while streaming is EBUSY", s_fmt(V4L2_PIX_FMT_MJPEG, 1280, 720, &pix) == -EBUSY);
    CHECK("and a second STREAMON too", stream_on() == -EBUSY);
    CHECK("the stream stops", stream_off() == 0);

    /* MJPEG takes setting 1, and frames of any size. */
    CHECK("S_FMT takes MJPEG", s_fmt(V4L2_PIX_FMT_MJPEG, 1280, 720, &pix) == 0);
    cam_model.answer_frame = 1843200;
    cam_model.answer_payload = 1024;
    queue_buffers(4, 1843200);
    from = ndone;
    CHECK("the MJPEG stream starts", stream_on() == 0 && cam_model.alt[1] == 1);
    feed_frame(7, 40000, 1, 1024, FRAME_EOF);
    feed_frame(8, 30001, 0, 1024, FRAME_EOF);
    feed_complete();
    CHECK("compressed frames keep their sizes",
          ndone == from + 2 && done[from].bytesused == 40000 && done[from + 1].bytesused == 30001 &&
              done[from + 1].counter == 8 && done[from + 1].sequence == 1);
    CHECK("the stream stops", stream_off() == 0);
    finish();
}

/** Report endpoint failures once per stream, and allow a restart after stop. */
static void check_stream_failures(void)
{
    queue.refuse = -EIO;
    feed_packet((const uint8_t *)"", 0, USB_XFER_OK);
    feed_complete();
    CHECK("a refused resubmission fails the queue", video.queue_errors == 1);
    CHECK("stream off retires the failed stream", stream_off() == 0 && queue.count == 0);
    queue.refuse = 0;
    CHECK("capture can start again", stream_on() == 0);
    retire_all();
    CHECK("a failed endpoint reports one queue error", video.queue_errors == 2);
    CHECK("the stream stops", stream_off() == 0 && cam_model.alt[1] == 0);
}

/** Short, empty, lost and malformed packets, overflows and no buffers. */
static void row_errors(void)
{
    struct uvc_camera *cam;
    struct v4l2_pix_format pix;
    uint8_t pkt[8];
    int from;
    uint32_t seq;

    printf("errors\n");
    reset_models();
    cam = plug(uvcredir_iso_config, sizeof(uvcredir_iso_config));
    CHECK("the emulated camera is taken", cam != 0);
    if (!cam) {
        finish();
        return;
    }
    (void)s_fmt(V4L2_PIX_FMT_YUYV, 640, 480, &pix);
    cam_model.answer_frame = 614400;
    cam_model.answer_payload = 3072;
    queue_buffers(4, 614400);
    CHECK("the stream starts", stream_on() == 0);

    /* Short packets carry a frame whole; empty and malformed ones nothing. */
    feed_frame(1, 614400, 1, 3072, FRAME_EOF | FRAME_HALF);
    feed_packet(pkt, 0, USB_XFER_OK);
    pkt[0] = 12; /* longer than the packet */
    pkt[1] = UVC_STREAM_EOH;
    feed_packet(pkt, 2, USB_XFER_OK);
    pkt[0] = 1; /* shorter than a header */
    feed_packet(pkt, 2, USB_XFER_OK);
    feed_frame(2, 614400, 0, 3072, FRAME_EOF);
    feed_complete();
    CHECK("short packets carry a frame, and empty and malformed ones nothing",
          ndone == 2 && frames_in_order(0, 1, 0, 614400));
    requeue_done(0);

    /* A lost packet discards its frame. */
    from = ndone;
    feed_frame(3, 614400, 1, 3072, FRAME_EOF | FRAME_LOSE);
    feed_frame(4, 614400, 0, 3072, FRAME_EOF);
    feed_complete();
    CHECK("a lost packet's frame is discarded, a gap left",
          ndone == from + 1 && done[from].counter == 4 && done[from].sequence == 3);
    CHECK("and counted", discarded() == 1);
    requeue_done(from);

    /* An uncompressed frame cut short. */
    from = ndone;
    feed_frame(5, 600000, 1, 3072, FRAME_EOF);
    feed_frame(6, 614400, 0, 3072, FRAME_EOF);
    feed_complete();
    CHECK("a short uncompressed frame is discarded",
          ndone == from + 1 && done[from].counter == 6 && done[from].sequence == 5);
    CHECK("and counted", discarded() == 2);
    requeue_done(from);

    /* No buffer queued: the one the driver holds takes the next frame, and
     * the frame after it is dropped, the sequence going on, nothing
     * counted. */
    from = ndone;
    nqueued = 0;
    feed_frame(7, 614400, 1, 3072, FRAME_EOF);
    feed_frame(8, 614400, 0, 3072, FRAME_EOF);
    feed_complete();
    CHECK("the buffer the driver held takes the next frame",
          ndone == from + 1 && done[from].counter == 7 && done[from].sequence == 6);
    requeue(done[from].index);
    feed_frame(9, 614400, 1, 3072, FRAME_EOF);
    feed_complete();
    CHECK("a frame with no buffer is dropped, the sequence going on",
          ndone == from + 2 && done[from + 1].counter == 9 && done[from + 1].sequence == 8);
    CHECK("and not counted as discards", discarded() == 2);
    CHECK("the stream stops", stream_off() == 0);

    /* An overflow of a compressed frame, and a camera with no EOF. */
    (void)s_fmt(V4L2_PIX_FMT_MJPEG, 1280, 720, &pix);
    cam_model.answer_frame = 1843200;
    cam_model.answer_payload = 1024;
    queue_buffers(4, 20000);
    from = ndone;
    CHECK("the MJPEG stream starts", stream_on() == 0);
    feed_frame(10, 30000, 1, 1024, FRAME_EOF);
    feed_frame(11, 10000, 0, 1024, FRAME_EOF);
    feed_complete();
    CHECK("a frame past its buffer is discarded",
          ndone == from + 1 && done[from].counter == 11 && done[from].sequence == 1);
    CHECK("and counted", discarded() == 3);
    requeue_done(from);
    from = ndone;
    seq = cam->sequence;
    feed_frame(12, 9000, 1, 1024, 0);
    feed_frame(13, 9001, 0, 1024, 0);
    feed_frame(14, 9002, 1, 1024, 0);
    feed_complete();
    CHECK("without EOF a frame ends at the FID's change, counted once",
          ndone == from + 2 && done[from].counter == 12 && done[from].bytesused == 9000 &&
              done[from].sequence == seq + 1 && done[from + 1].sequence == seq + 2 &&
              done[from + 1].bytesused == 9001);
    check_stream_failures();
    finish();
}

/** Hand the oldest bulk transfer `len` bytes of `data`, short when they
 * are fewer than it asked for. */
static void feed_bulk(const uint8_t *data, uint32_t len)
{
    const struct usb_iso_transfer *iso;
    const struct usb_transfer *bulk;
    struct usb_completion c;
    int ep;

    if (queue.count == 0) {
        CHECK("a bulk transfer is queued to take the data", 0);
        return;
    }
    take_oldest(&iso, &bulk, &ep);
    CHECK("the data fit the transfer", len <= bulk->length);
    k_memcpy(bulk->buffer, data, len);
    k_memset(&c, 0, sizeof(c));
    c.endpoint = ep;
    c.status = len < bulk->length ? USB_XFER_SHORT : USB_XFER_OK;
    c.generation = bulk->generation;
    c.length = bulk->length;
    c.residual = bulk->length - len;
    uvc_class_driver.completion(the_function, &c);
}

/**
 * The bulk camera. Its payloads are 32768 bytes, a header and data, and
 * its transfers 16384, so a payload spans two, and the frame's last
 * payload ends with a short transfer.
 */
static void row_bulk(void)
{
    static uint8_t payload[32768];
    struct uvc_camera *cam;
    struct v4l2_pix_format pix;
    uint32_t sent, off, take, total, i;
    int f, before, from;

    printf("bulk\n");
    reset_models();
    cam = plug(uvcredir_bulk_config, sizeof(uvcredir_bulk_config));
    CHECK("the bulk camera is taken", cam != 0 && cam->bulk);
    if (!cam) {
        finish();
        return;
    }
    (void)s_fmt(V4L2_PIX_FMT_YUYV, 640, 480, &pix);
    cam_model.answer_frame = 614400;
    cam_model.answer_payload = 32768;
    queue_buffers(4, 614400);
    CHECK("the stream starts", stream_on() == 0);
    CHECK("with no change of setting", cam_model.alt_changes == 0);
    CHECK("two transfers of 32 packets of 512 on the bulk endpoint",
          queue.count == 2 && queue.bulk[0] && queue.bulk[0]->length == 16384 &&
              queue.endpoint[0] == USB_ENDPOINT_HANDLE(1, USB_DIR_IN));
    for (f = 0; f < 3; f++) {
        for (sent = 0; sent < 614400; sent += take) {
            take = 614400 - sent < 32766 ? 614400 - sent : 32766;
            total = take + 2;
            payload[0] = 2;
            payload[1] = (uint8_t)(UVC_STREAM_EOH | (f & 1));
            if (sent + take == 614400) {
                payload[1] |= UVC_STREAM_EOF;
            }
            for (i = 0; i < take; i++) {
                payload[2 + i] = sent + i < 4 ? (uint8_t)((uint32_t)(40 + f) >> (8 * (sent + i)))
                                              : (uint8_t)(40 + f);
            }
            for (off = 0; off < total; off += 16384) {
                feed_bulk(payload + off, total - off < 16384 ? total - off : 16384);
            }
        }
        requeue_done(ndone - 1);
    }
    CHECK("three frames came back whole, in order",
          ndone == 3 && frames_in_order(0, 40, 0, 614400));
    CHECK("the two transfers are queued again", queue.count == 2);
    before = cam_model.requests;
    from = ndone;
    CHECK("the stream stops", stream_off() == 0);
    CHECK("by setting 0, which retires the transfers",
          cam_model.alt_changes == 1 && queue.count == 0);
    CHECK("then CLEAR_FEATURE(HALT) on endpoint 0x81",
          cam_model.requests == before + 1 && cam_model.setup[before][0] == 0x02 &&
              cam_model.setup[before][1] == 1 && cam_model.setup[before][4] == 0x81);
    CHECK("no frame was being filled", ndone == from);
    CHECK("the transfer buffers are freed", cam->xfer[0].buffer == 0 && cam->xfer[1].buffer == 0);
    finish();
}

/** The Auto Exposure menu, the exposure time, and NEXT_CTRL's walk. */
static void controls_menu(void)
{
    struct v4l2_queryctrl q;
    struct v4l2_control c;
    int n;

    k_memset(&q, 0, sizeof(q));
    q.id = V4L2_CID_EXPOSURE_AUTO;
    CHECK("Auto Exposure is a menu of manual and aperture priority, aperture by default",
          video.ops->queryctrl(video.priv, &q) == 0 && q.type == V4L2_CTRL_TYPE_MENU &&
              q.minimum == 1 && q.maximum == 3 && q.default_value == 3);
    CHECK("the menu excludes the unsupported index inside its range",
          video.ops->check_menu(video.priv, q.id, 1) == 0 &&
              video.ops->check_menu(video.priv, q.id, 2) == -EINVAL &&
              video.ops->check_menu(video.priv, q.id, 3) == 0);
    c.id = V4L2_CID_EXPOSURE_AUTO;
    c.value = 0;
    CHECK("auto, which the camera lacks, is EINVAL", video.ops->s_ctrl(video.priv, &c) == -EINVAL);
    c.value = 4;
    CHECK("an index past the menu is ERANGE", video.ops->s_ctrl(video.priv, &c) == -ERANGE);
    c.value = 1;
    CHECK("manual is sent as mode 1",
          video.ops->s_ctrl(video.priv, &c) == 0 && cam_model.ctrl[6].cur == UVC_AE_MODE_MANUAL);
    cam_model.ctrl[6].cur = UVC_AE_MODE_APERTURE_PRIORITY;
    CHECK("mode 8 reads as index 3", video.ops->g_ctrl(video.priv, &c) == 0 && c.value == 3);
    c.id = V4L2_CID_EXPOSURE_ABSOLUTE;
    c.value = 70000;
    CHECK("exposure is four bytes",
          video.ops->s_ctrl(video.priv, &c) == 0 && cam_model.ctrl[7].cur == 70000);
    q.id = V4L2_CTRL_FLAG_NEXT_CTRL;
    for (n = 0; n < 16 && video.ops->queryctrl(video.priv, &q) == 0; n++) {
        q.id |= V4L2_CTRL_FLAG_NEXT_CTRL;
    }
    CHECK("NEXT_CTRL walks the seven the camera answers for", n == 7);
}

/** Controls: ranges, clamps, a menu, read-only and broken ones. */
static void row_controls(void)
{
    static const struct model_ctrl full_ctrls[] = {
        {2, UVC_PU_BRIGHTNESS_CONTROL, 2, 3, -64, 64, 1, 0, 0, 0},
        {2, UVC_PU_CONTRAST_CONTROL, 2, 3, 0, 100, 5, 50, 0, 0},
        {2, UVC_PU_SATURATION_CONTROL, 2, 3, 0, 100, 1, 50, 0, 0},
        {2, UVC_PU_GAIN_CONTROL, 2, 1, 0, 255, 1, 16, 0, 0},
        {2, UVC_PU_WHITE_BALANCE_TEMPERATURE_CONTROL, 2, 3, 2800, 6500, 1, 4000, 0, 0},
        {2, UVC_PU_WHITE_BALANCE_TEMPERATURE_AUTO_CONTROL, 1, 3, 0, 1, 1, 1, 0, 0},
        {1, UVC_CT_AE_MODE_CONTROL, 1, 3, 0, 0, 0x09, 0x08, 0, 0},
        {1, UVC_CT_EXPOSURE_TIME_ABSOLUTE_CONTROL, 4, 3, 3, 100000, 1, 166, 0, 0},
    };
    static uint8_t cfg[sizeof(uvcredir_iso_config)];
    struct uvc_camera *cam;
    struct v4l2_queryctrl q;
    struct v4l2_control c;
    const uint8_t *p;

    printf("controls\n");
    reset_models();
    /* The emulated camera, with a camera terminal of AE mode and exposure,
     * and a processing unit that adds gain and white balance. */
    k_memcpy(cfg, uvcredir_iso_config, sizeof(cfg));
    for (p = cfg; p < cfg + sizeof(cfg) && p[0] >= 2; p += p[0]) {
        uint8_t *w = (uint8_t *)(uintptr_t)p;

        if (p[1] == UVC_CS_INTERFACE && p[2] == UVC_VC_INPUT_TERMINAL) {
            w[15] = 0x0a;
        }
        if (p[1] == UVC_CS_INTERFACE && p[2] == UVC_VC_PROCESSING_UNIT) {
            w[8] = 0x4b;
            w[9] = 0x12;
        }
    }
    MODEL_CTRLS_OF(full_ctrls);
    cam_model.ctrl[4].fail = -EPIPE;
    cam = plug(cfg, sizeof(cfg));
    CHECK("the camera is taken", cam != 0);
    if (!cam) {
        finish();
        return;
    }
    k_memset(&q, 0, sizeof(q));
    q.id = V4L2_CID_BRIGHTNESS;
    CHECK("brightness is signed, -64 to 64",
          video.ops->queryctrl(video.priv, &q) == 0 && q.minimum == -64 && q.maximum == 64 &&
              q.type == V4L2_CTRL_TYPE_INTEGER && strcmp((const char *)q.name, "Brightness") == 0);
    c.id = V4L2_CID_BRIGHTNESS;
    c.value = 100;
    CHECK("100 is set as 64",
          video.ops->s_ctrl(video.priv, &c) == 0 && c.value == 64 && cam_model.ctrl[0].cur == 64);
    c.value = -100;
    CHECK("-100 as -64, sent as two's complement",
          video.ops->s_ctrl(video.priv, &c) == 0 && c.value == -64 && cam_model.ctrl[0].cur == -64);
    c.value = 0;
    CHECK("and read back", video.ops->g_ctrl(video.priv, &c) == 0 && c.value == -64);
    c.id = V4L2_CID_CONTRAST;
    c.value = 52;
    CHECK("contrast, step 5: 52 is 50", video.ops->s_ctrl(video.priv, &c) == 0 && c.value == 50);
    c.value = 53;
    CHECK("and 53 is 55", video.ops->s_ctrl(video.priv, &c) == 0 && c.value == 55);
    c.value = 0x7fffffff;
    CHECK("and the largest int is 100", video.ops->s_ctrl(video.priv, &c) == 0 && c.value == 100);
    c.id = V4L2_CID_GAIN;
    c.value = 5;
    CHECK("gain takes no SET: EACCES", video.ops->s_ctrl(video.priv, &c) == -EACCES);
    q.id = V4L2_CID_GAIN;
    CHECK("and is read-only",
          video.ops->queryctrl(video.priv, &q) == 0 && (q.flags & V4L2_CTRL_FLAG_READ_ONLY) != 0);
    q.id = V4L2_CID_WHITE_BALANCE_TEMPERATURE;
    CHECK("a control whose GET_INFO fails is not there",
          video.ops->queryctrl(video.priv, &q) == -EINVAL);
    controls_menu();
    finish();
}

/** The camera goes while it streams and a request waits. */
static void row_unplug(void)
{
    static const struct model_ctrl unplug_ctrls[] = {
        {2, UVC_PU_BRIGHTNESS_CONTROL, 2, 3, -64, 64, 1, 0, 0, 0},
    };
    struct uvc_camera *cam;
    struct v4l2_pix_format pix;
    struct v4l2_control c;
    long blocks = kheap_host_blocks;

    printf("unplug\n");
    reset_models();
    MODEL_CTRLS_OF(unplug_ctrls);
    cam = plug(uvcredir_iso_config, sizeof(uvcredir_iso_config));
    CHECK("the camera is taken", cam != 0);
    if (!cam) {
        finish();
        return;
    }
    (void)s_fmt(V4L2_PIX_FMT_YUYV, 640, 480, &pix);
    cam_model.answer_frame = 614400;
    cam_model.answer_payload = 3072;
    queue_buffers(4, 614400);
    CHECK("the stream starts", stream_on() == 0);
    feed_frame(1, 614400, 1, 3072, FRAME_EOF);
    feed_packet((const uint8_t *)"\x02\x80"
                                 "abcd",
                6, USB_XFER_OK);
    feed_complete();
    CHECK("a frame came back and the next is being filled", ndone == 1 && cam->active);

    /* An open file keeps the video device while its control request waits. */
    video.refs++;
    c.id = V4L2_CID_BRIGHTNESS;
    c.value = 3;
    cam_model.unplug_in_wait = 1;
    CHECK("the waiting request ends with ENODEV", video.ops->s_ctrl(video.priv, &c) == -ENODEV);
    CHECK("the device was disconnected and put once", video.disconnected == 1 && video.puts == 1);
    CHECK("no buffer was handed back after the disconnect", handed_while_gone == 0);
    CHECK("the transfers were retired", queue.count == 0);
    CHECK("the function was let go", the_function->priv == 0);
    CHECK("the discard count reads ENODEV", discarded() == -1);
    CHECK("the camera record outlives USB detach", video.refs == 1 && video.priv == cam);
    v4l2_put(&video);
    CHECK("every block of the camera's is freed with the last reference",
          kheap_host_blocks == blocks);
    finish();

    /* The camera goes while no call is under way: the record goes at
     * detach. */
    reset_models();
    cam = plug(uvcredir_iso_config, sizeof(uvcredir_iso_config));
    CHECK("the camera is taken again", cam != 0);
    unplug();
    CHECK("and its record freed at detach", kheap_host_blocks == blocks);
    finish();
}

/** Every truncation of the descriptors, and malformed ones. */
static void row_malformed(void)
{
    static uint8_t cfg[sizeof(easycamera_config)];
    struct uvc_camera *cam;
    long blocks = kheap_host_blocks;
    int len, taken = 0;
    uint8_t *p;

    printf("malformed\n");
    for (len = 9; len <= (int)sizeof(easycamera_config); len++) {
        reset_models();
        cam = plug(easycamera_config, len);
        taken += cam != 0;
        finish();
    }
    CHECK("a cut configuration is refused until its formats are whole", taken > 0);
    CHECK("and nothing is left allocated", kheap_host_blocks == blocks);

    /* A zero length in the VideoStreaming descriptors ends the walk. */
    k_memcpy(cfg, easycamera_config, sizeof(cfg));
    for (p = cfg; p < cfg + sizeof(cfg) && p[0] >= 2; p += p[0]) {
        if (p[1] == UVC_CS_INTERFACE && p[2] == UVC_VS_FORMAT_MJPEG) {
            p[0] = 0;
            break;
        }
    }
    reset_models();
    cam = plug(cfg, sizeof(cfg));
    CHECK("a zero length leaves no format before it: refused", cam == 0);
    finish();

    /* A frame that claims ten intervals in a descriptor of 30 bytes. */
    k_memcpy(cfg, easycamera_config, sizeof(cfg));
    for (p = cfg; p < cfg + sizeof(cfg) && p[0] >= 2; p += p[0]) {
        if (p[1] == UVC_CS_INTERFACE && p[2] == UVC_VS_FRAME_MJPEG && p[3] == 1) {
            p[25] = 10;
            break;
        }
    }
    reset_models();
    cam = plug(cfg, sizeof(cfg));
    CHECK("a frame that claims more intervals than it has is passed over",
          cam != 0 && cam->format[0].frames == 5 && cam->format[0].frame[0].width == 160);
    finish();
    CHECK("and nothing is left allocated", kheap_host_blocks == blocks);

    /* A function with no VideoControl interface is not taken. */
    reset_models();
    {
        static const uint8_t hid[] = {9,    2,  34, 0, 1, 1,    0, 0x80, 50,   9, 4, 0,
                                      0,    1,  3,  1, 1, 0,    9, 0x21, 0x11, 1, 0, 1,
                                      0x22, 63, 0,  7, 5, 0x81, 3, 8,    0,    10};

        struct usb_function *f = build_function(hid, sizeof(hid));

        CHECK("a keyboard is not matched", !uvc_class_driver.match(f));
        free_function(f);
    }
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } rows[] = {{"easycamera", row_easycamera}, {"uvcredir", row_uvcredir},
                {"errors", row_errors},         {"bulk", row_bulk},
                {"controls", row_controls},     {"unplug", row_unplug},
                {"malformed", row_malformed}};
    int i, ran = 0;

    for (i = 0; i < (int)(sizeof(rows) / sizeof(rows[0])); i++) {
        if (argc < 2 || strcmp(argv[1], rows[i].name) == 0) {
            rows[i].run();
            ran++;
        }
    }
    if (ran == 0) {
        printf("uvc_hosttest: no row %s\n", argv[1]);
        return 2;
    }
    printf("uvc_hosttest: %s\n", fails ? "FAIL" : "ok");
    return fails ? 1 : 0;
}
