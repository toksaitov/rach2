/*
 * uvc.c: the USB Video Class driver, as `uvc.h` describes it: a camera's
 * descriptors made into V4L2 formats, its stream into frames, and its
 * processing unit's and camera terminal's controls into V4L2 controls.
 *
 * The frame assembly follows Linux's drivers/media/usb/uvc/uvc_video.c of
 * 6.12, and the formats and controls its uvc_driver.c, uvc_v4l2.c and
 * uvc_ctrl.c, where this file says nothing else.
 */

#include "uvc.h"

#include "../fs/sysfs.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"
#include "../proc/mutex.h"
#include "../rtc.h"
#include "../usb/xhci.h"
#include "v4l2.h"

/* The cameras the driver holds at once, each with a slot for its count of
 * discarded frames, which the interface's `uvc_discarded` reads. */
#define UVC_SLOTS USB_MAX_DEVICES

/* The transfers a stream keeps in flight: Linux's uvcvideo keeps five
 * isochronous URBs; the controller takes eight, and a bulk endpoint two. */
#define UVC_ISO_TRANSFERS  USB_ISO_IN_FLIGHT
#define UVC_BULK_TRANSFERS 2

/* A transfer's generation: the stream's epoch above, the record's index in
 * the low bits. */
#define UVC_GEN_SHIFT 4
#define UVC_GEN_INDEX 0x0fu

/* The units whose controls the driver maps. */
#define UVC_UNIT_CAMERA     0
#define UVC_UNIT_PROCESSING 1

/* GET_INFO's bits: the control answers GET and takes SET. */
#define UVC_INFO_GET 0x01
#define UVC_INFO_SET 0x02

/* What `uvc_decode_start` returns for a payload the frame does not take. */
#define UVC_SKIP (-1)

/** A frame size of a format, as its frame descriptor gives it. */
struct uvc_frame {
    uint8_t index; /* bFrameIndex */
    uint16_t width, height;
    uint32_t max_size;         /* dwMaxVideoFrameBufferSize, bytes */
    uint32_t default_interval; /* in 100 ns, within the intervals */
    /* bFrameIntervalType: how many discrete intervals `interval` has, or 0
     * for a continuous range, whose minimum, maximum and step it has. */
    int intervals;
    uint32_t *interval; /* in 100 ns, none zero */
};

/** A format the driver offers, with its frame sizes. */
struct uvc_format {
    uint8_t index; /* bFormatIndex */
    uint32_t fourcc;
    int compressed;        /* MJPEG: no fixed frame size */
    int bpp;               /* bits per pixel of an uncompressed format */
    uint8_t default_frame; /* bDefaultFrameIndex */
    int frames;
    struct uvc_frame *frame;
};

/** How a V4L2 control is a UVC control: its unit, its selector, its bit in
 * the unit's bmControls, its size in bytes, how its value reads and whether
 * the camera answers its GET_MIN, GET_MAX, GET_RES and GET_DEF. */
struct uvc_mapping {
    uint32_t id;
    const char *name;
    uint32_t type; /* a `V4L2_CTRL_TYPE_` */
    uint8_t unit;  /* `UVC_UNIT_CAMERA` or `UVC_UNIT_PROCESSING` */
    uint8_t selector;
    uint8_t bit;
    uint8_t size;
    uint8_t is_signed;
    uint8_t ranges; /* 0: UVC makes only GET_CUR, GET_INFO and SET_CUR mandatory */
};

/* The controls, in the order of their ids, which is the order
 * `V4L2_CTRL_FLAG_NEXT_CTRL` walks; the names are Linux's. */
static const struct uvc_mapping uvc_mappings[] = {
    {V4L2_CID_BRIGHTNESS, "Brightness", V4L2_CTRL_TYPE_INTEGER, UVC_UNIT_PROCESSING,
     UVC_PU_BRIGHTNESS_CONTROL, 0, 2, 1, 1},
    {V4L2_CID_CONTRAST, "Contrast", V4L2_CTRL_TYPE_INTEGER, UVC_UNIT_PROCESSING,
     UVC_PU_CONTRAST_CONTROL, 1, 2, 0, 1},
    {V4L2_CID_SATURATION, "Saturation", V4L2_CTRL_TYPE_INTEGER, UVC_UNIT_PROCESSING,
     UVC_PU_SATURATION_CONTROL, 3, 2, 0, 1},
    {V4L2_CID_AUTO_WHITE_BALANCE, "White Balance, Automatic", V4L2_CTRL_TYPE_BOOLEAN,
     UVC_UNIT_PROCESSING, UVC_PU_WHITE_BALANCE_TEMPERATURE_AUTO_CONTROL, 12, 1, 0, 1},
    {V4L2_CID_GAIN, "Gain", V4L2_CTRL_TYPE_INTEGER, UVC_UNIT_PROCESSING, UVC_PU_GAIN_CONTROL, 9, 2,
     0, 1},
    {V4L2_CID_WHITE_BALANCE_TEMPERATURE, "White Balance Temperature", V4L2_CTRL_TYPE_INTEGER,
     UVC_UNIT_PROCESSING, UVC_PU_WHITE_BALANCE_TEMPERATURE_CONTROL, 6, 2, 0, 1},
    {V4L2_CID_EXPOSURE_AUTO, "Auto Exposure", V4L2_CTRL_TYPE_MENU, UVC_UNIT_CAMERA,
     UVC_CT_AE_MODE_CONTROL, 1, 1, 0, 1},
    {V4L2_CID_EXPOSURE_ABSOLUTE, "Exposure Time, Absolute", V4L2_CTRL_TYPE_INTEGER, UVC_UNIT_CAMERA,
     UVC_CT_EXPOSURE_TIME_ABSOLUTE_CONTROL, 3, 4, 0, 1},
    {V4L2_CID_EXPOSURE_AUTO_PRIORITY, "Exposure, Dynamic Framerate", V4L2_CTRL_TYPE_BOOLEAN,
     UVC_UNIT_CAMERA, UVC_CT_AE_PRIORITY_CONTROL, 2, 1, 0, 0},
};

#define UVC_CONTROLS ((int)(sizeof(uvc_mappings) / sizeof(uvc_mappings[0])))

/* Auto Exposure's menu, by V4L2 index, as the UVC mode bit of each. */
static const uint8_t uvc_ae_modes[4] = {UVC_AE_MODE_AUTO, UVC_AE_MODE_MANUAL,
                                        UVC_AE_MODE_SHUTTER_PRIORITY,
                                        UVC_AE_MODE_APERTURE_PRIORITY};

/** A control's ranges, read from the camera at its first use. */
struct uvc_control {
    int loaded;
    int broken; /* the camera did not answer for it: it is not offered */
    uint8_t info;
    int32_t min, max, res, def; /* Auto Exposure: `res` is the modes' mask */
};

/** One transfer record of a stream, isochronous or bulk. */
struct uvc_xfer {
    struct usb_iso_transfer iso;
    struct usb_iso_packet packet[USB_ISO_MAX_PACKETS];
    struct usb_transfer bulk;
    uint8_t *buffer; /* the transfer's data; NULL when none is held */
    uint32_t size;
    uint32_t generation;
    int busy; /* submitted and not yet reported */
};

/* A failed stream has stopped submitting but still needs STREAMOFF. */
#define UVC_STREAM_STOPPED 0
#define UVC_STREAM_RUNNING 1
#define UVC_STREAM_FAILED  2

/*
 * A camera. The USB thread's passes (`attach`, `completion`, `gone`, `detach`)
 * and the V4L2 calls in process context share it. `lock` keeps them apart: it
 * guards `function`, `video`, `gone`, the stream and the frame being
 * assembled. A pass holds it for each of the four, a V4L2 call for the short
 * pieces between its waits, never while it waits for the camera, so a pass
 * waits for no transfer. The order is the video device's lock, this one, then
 * the core's and V4L2's spinlocks. The rest is set at `attach` or is the V4L2
 * calls' alone, which the video device's lock makes one at a time. The video
 * device owns the camera record, and the function keeps its reference to the
 * video device until `detach`.
 */
struct uvc_camera {
    struct mutex lock;
    struct usb_function *function; /* NULL from `detach` on */
    struct v4l2_dev *video;
    int gone;
    int slot;              /* in `uvc_slots` */
    int attr;              /* the `uvc_discarded` file, 0 before it is made */
    uint16_t version;      /* bcdUVC */
    int vc_interface;      /* the VideoControl interface's bInterfaceNumber */
    int vs_index;          /* the VideoStreaming interface's place in the function */
    int vs_interface;      /* and its bInterfaceNumber */
    uint8_t endpoint_addr; /* the input header's bEndpointAddress */
    int bulk;              /* the stream is on a bulk endpoint of setting 0 */
    int unit_id[2];        /* by `UVC_UNIT_`: bTerminalID or bUnitID, 0 for none */
    uint32_t unit_bits[2]; /* their bmControls */
    int formats;
    struct uvc_format *format;
    struct uvc_frame *frames; /* every format's, one allocation */
    uint32_t *intervals;      /* every frame's, one allocation */
    struct uvc_control control[sizeof(uvc_mappings) / sizeof(uvc_mappings[0])];
    char name[32];
    char bus_info[32];

    /* The mode S_FMT and S_PARM chose, process context only. */
    const struct uvc_format *cur_format;
    const struct uvc_frame *cur_frame;
    uint32_t cur_interval;

    /* The stream, shared with the pump, under `lock`. */
    uint32_t epoch;       /* the streams started, for their transfers' generations */
    int streaming;        /* UVC_STREAM_STOPPED, RUNNING or FAILED */
    int endpoint;         /* its endpoint handle */
    int iso;              /* whether its records are isochronous */
    int transfers;        /* records in use: `UVC_ISO_TRANSFERS` or two */
    uint32_t max_frame;   /* the commit's dwMaxVideoFrameSize, after its fixup */
    uint32_t max_payload; /* its dwMaxPayloadTransferSize */
    int compressed;       /* the format streamed has no fixed frame size */
    struct uvc_xfer xfer[UVC_ISO_TRANSFERS];

    /* The frame being assembled, the pump's but at a stream's start and end,
     * under `lock`. */
    int last_fid;          /* the FID of the last payload, -1 at the start */
    uint32_t sequence;     /* the frame count, which every FID toggle advances */
    struct v4l2_kbuf *cur; /* the buffer being filled, or NULL */
    uint32_t used;         /* its bytes */
    int active;            /* the buffer has begun a frame */
    int error;             /* the frame is bad: it is discarded at its end */
    uint32_t cur_sequence; /* the frame's sequence */

    /* A bulk payload spans transfers: its header is at the start of the
     * first, and it ends with a short transfer or at `max_payload`. */
    int bulk_header;     /* the header's length; 0 before it is read */
    uint8_t bulk_info;   /* its bmHeaderInfo */
    int bulk_skip;       /* the payload is not taken */
    uint32_t bulk_bytes; /* the payload's bytes so far, header included */
};

/* The discard counts, by slot, with the slot's generation, so that the
 * `uvc_discarded` file of a camera that has gone reads ENODEV and no
 * other camera's count. Under `uvc_slots_lock`, the innermost lock here. */
static struct spinlock uvc_slots_lock = SPINLOCK_INIT_NAMED("uvc_slots_lock");
static struct {
    int used;
    uint32_t generation;
    uint32_t discarded;
} uvc_slots[UVC_SLOTS];

/** A little-endian 16-bit number at `p`. */
static uint32_t rd16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

/** A little-endian 32-bit number at `p`. */
static uint32_t rd32(const uint8_t *p)
{
    return rd16(p) | (rd16(p + 2) << 16);
}

/** Store `v` at `p`, little-endian, in 16 bits. */
static void wr16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/** Store `v` at `p`, little-endian, in 32 bits. */
static void wr32(uint8_t *p, uint32_t v)
{
    wr16(p, v);
    wr16(p + 2, v >> 16);
}

/** Append `s` to the string `out` of `size` bytes, as far as it fits. */
static void append(char *out, int size, const char *s)
{
    int n = (int)k_strlen(out);

    while (*s && n + 1 < size) {
        out[n++] = *s++;
    }
    out[n] = 0;
}

/** Append `v` in decimal to the string `out` of `size` bytes. */
static void append_dec(char *out, int size, uint32_t v)
{
    char digits[12];
    int i = (int)sizeof(digits) - 1;

    digits[i] = 0;
    do {
        digits[--i] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    append(out, size, digits + i);
}

/** Append `v` as four lowercase hex digits to the string `out`. */
static void append_hex4(char *out, int size, uint32_t v)
{
    static const char hex[] = "0123456789abcdef";
    char digits[5];
    int i;

    for (i = 0; i < 4; i++) {
        digits[i] = hex[(v >> (12 - 4 * i)) & 15];
    }
    digits[4] = 0;
    append(out, size, digits);
}

/* ---- descriptors ---- */

/** The setting of `ifc` currently in use, or setting zero. */
static const struct usb_altsetting *setting0(const struct usb_function_interface *ifc)
{
    return ifc->settings > 0 ? &ifc->setting[0] : 0;
}

/** Whether the function's interface `i` is a VideoControl (`sub` 1) or a
 * VideoStreaming (`sub` 2) interface. */
static int is_video(const struct usb_function *f, int i, int sub)
{
    const struct usb_altsetting *s = setting0(&f->interface[i]);

    return s && s->class_code == UVC_CC_VIDEO && s->subclass == sub;
}

/** The endpoint of setting `s` whose address is `addr`, or NULL. */
static const struct usb_endpoint *find_endpoint(const struct usb_altsetting *s, uint8_t addr,
                                                int *place)
{
    int i;

    for (i = 0; i < s->endpoints; i++) {
        const struct usb_endpoint *ep = &s->endpoint[i];
        int dir = (addr & 0x80) ? USB_DIR_IN : USB_DIR_OUT;

        if (ep->number == (addr & 0x0f) && ep->direction == dir) {
            if (place) {
                *place = i;
            }
            return ep;
        }
    }
    return 0;
}

/**
 * The bytes an endpoint moves in a service interval, as Linux's
 * uvc_endpoint_max_bpi: `max_esit_payload` where the core gave it, at
 * SuperSpeed the companion's wBytesPerInterval, and below it the packet
 * size times the transactions in a microframe.
 */
static uint32_t endpoint_bytes(const struct usb_endpoint *ep)
{
    uint32_t mp = (uint32_t)ep->max_packet & 0x7ffu;
    uint32_t mult = ep->mult ? (uint32_t)ep->mult : ((uint32_t)ep->max_packet >> 11) & 3u;

    if (ep->max_esit_payload > 0) {
        return (uint32_t)ep->max_esit_payload;
    }
    return mp * (mult + 1);
}

/** The pixel format of an uncompressed format's GUID, or 0 for one the
 * driver does not offer. */
static uint32_t guid_fourcc(const uint8_t *guid)
{
    static const uint8_t yuy2[16] = UVC_GUID_YUY2;
    static const uint8_t nv12[16] = UVC_GUID_NV12;
    int i, is_yuy2 = 1, is_nv12 = 1;

    for (i = 0; i < 16; i++) {
        is_yuy2 = is_yuy2 && guid[i] == yuy2[i];
        is_nv12 = is_nv12 && guid[i] == nv12[i];
    }
    return is_yuy2 ? V4L2_PIX_FMT_YUYV : is_nv12 ? V4L2_PIX_FMT_NV12 : 0;
}

/**
 * Read the VideoControl interface's class descriptors, `extra` of `length`
 * bytes: the header's bcdUVC, and the camera terminal and the processing
 * unit with their controls. Returns 0, or -ENODEV without a header.
 *
 * Each descriptor is walked by its own length, and the walk stops at one
 * shorter than two bytes or longer than what is left.
 */
static int parse_control(struct uvc_camera *cam, const uint8_t *extra, int length)
{
    const uint8_t *p, *end;
    int header = 0;

    if (!extra) {
        return -ENODEV;
    }
    p = extra;
    end = extra + length;
    while (end - p >= 2 && p[0] >= 2 && p[0] <= end - p) {
        int len = p[0], n, i;

        if (p[1] == UVC_CS_INTERFACE && len >= 3) {
            if (p[2] == UVC_VC_HEADER && len >= 12 && !header) {
                cam->version = (uint16_t)rd16(p + 3);
                header = 1;
            } else if (p[2] == UVC_VC_INPUT_TERMINAL && len >= 15 &&
                       rd16(p + 4) == UVC_ITT_CAMERA && !cam->unit_id[UVC_UNIT_CAMERA]) {
                n = p[14];
                cam->unit_id[UVC_UNIT_CAMERA] = p[3];
                for (i = 0; i < n && i < 4 && 15 + i < len; i++) {
                    cam->unit_bits[UVC_UNIT_CAMERA] |= (uint32_t)p[15 + i] << (8 * i);
                }
            } else if (p[2] == UVC_VC_PROCESSING_UNIT && len >= 8 &&
                       !cam->unit_id[UVC_UNIT_PROCESSING]) {
                n = p[7];
                cam->unit_id[UVC_UNIT_PROCESSING] = p[3];
                for (i = 0; i < n && i < 4 && 8 + i < len; i++) {
                    cam->unit_bits[UVC_UNIT_PROCESSING] |= (uint32_t)p[8 + i] << (8 * i);
                }
            }
        }
        p += len;
    }
    return header ? 0 : -ENODEV;
}

/* What a walk of a VideoStreaming interface's descriptors counts, or, when
 * the camera's tables are sized, fills. */
struct uvc_walk {
    int header;       /* the input header was seen */
    uint8_t endpoint; /* its bEndpointAddress */
    int formats, frames, intervals;
};

/**
 * Read the format descriptor `p` of `len` bytes into `fmt`: its index, and
 * the pixel format of an uncompressed format whose GUID the driver knows,
 * or of MJPEG. Returns whether the driver offers the format; a frame-based
 * one, or one too short, it does not.
 */
static int read_format(const uint8_t *p, int len, struct uvc_format *fmt)
{
    k_memset(fmt, 0, sizeof(*fmt));
    if (p[2] == UVC_VS_FORMAT_UNCOMPRESSED && len >= 27) {
        fmt->fourcc = guid_fourcc(p + 5);
        fmt->bpp = p[21];
        fmt->default_frame = p[22];
    } else if (p[2] == UVC_VS_FORMAT_MJPEG && len >= 11) {
        fmt->fourcc = V4L2_PIX_FMT_MJPEG;
        fmt->compressed = 1;
        fmt->default_frame = p[6];
    } else {
        return 0;
    }
    fmt->index = p[3];
    return fmt->fourcc != 0 && (fmt->compressed || fmt->bpp > 0);
}

/**
 * Read the frame descriptor `p` of format `fmt` into `fr`, its intervals
 * into `interval`, which has room for them. An interval of zero is taken
 * as one, and the default interval is kept within the frame's, as Linux
 * does; an uncompressed frame's size is its width times its height times
 * the format's bits per pixel, since cameras give a wrong
 * dwMaxVideoFrameBufferSize, as Linux's uvc_parse_format says.
 */
static void read_frame(const uint8_t *p, const struct uvc_format *fmt, struct uvc_frame *fr,
                       uint32_t *interval)
{
    int type = p[25], n = type ? type : 3, i;
    uint32_t lo, hi;

    fr->index = p[3];
    fr->width = (uint16_t)rd16(p + 5);
    fr->height = (uint16_t)rd16(p + 7);
    fr->max_size = rd32(p + 17);
    if (!fmt->compressed) {
        fr->max_size = (uint32_t)fmt->bpp * fr->width * fr->height / 8;
    }
    fr->intervals = type;
    fr->interval = interval;
    for (i = 0; i < n; i++) {
        uint32_t v = rd32(p + 26 + 4 * i);

        interval[i] = v ? v : 1;
    }
    lo = interval[0];
    hi = interval[type ? type - 1 : 1];
    fr->default_interval = rd32(p + 21);
    if (fr->default_interval > hi) {
        fr->default_interval = hi;
    }
    if (fr->default_interval < lo) {
        fr->default_interval = lo;
    }
}

/** The intervals a frame descriptor `p` of `len` bytes has, 3 for a
 * continuous range, or 0 when the descriptor is too short for them. */
static int frame_intervals(const uint8_t *p, int len)
{
    int n;

    if (len < 26) {
        return 0;
    }
    n = p[25] ? p[25] : 3;
    return len >= 26 + 4 * n ? n : 0;
}

/**
 * Walk the VideoStreaming class descriptors `extra`, `length` bytes, into
 * `w`, and, when `fill` is set, into the camera's tables, which a first
 * walk without it sized. A frame belongs to the format before it, and a
 * format takes its place at its first frame, so one with none is left out;
 * the frames of a format the driver does not offer are passed over.
 */
static void parse_streaming(struct uvc_camera *cam, const uint8_t *extra, int length,
                            struct uvc_walk *w, int fill)
{
    const uint8_t *p, *end;
    struct uvc_format pending, *fmt = 0;
    int taking = 0, placed = 0;

    k_memset(w, 0, sizeof(*w));
    k_memset(&pending, 0, sizeof(pending));
    if (!extra) {
        return;
    }
    p = extra;
    end = extra + length;
    while (end - p >= 2 && p[0] >= 2 && p[0] <= end - p) {
        int len = p[0], sub = len >= 3 && p[1] == UVC_CS_INTERFACE ? p[2] : -1, n;

        if (sub == UVC_VS_INPUT_HEADER && len >= 13 && !w->header) {
            w->header = 1;
            w->endpoint = p[6];
        } else if (sub == UVC_VS_FORMAT_UNCOMPRESSED || sub == UVC_VS_FORMAT_MJPEG ||
                   sub == UVC_VS_FORMAT_FRAME_BASED) {
            taking = read_format(p, len, &pending);
            placed = 0;
        } else if ((sub == UVC_VS_FRAME_UNCOMPRESSED || sub == UVC_VS_FRAME_MJPEG) && taking &&
                   (n = frame_intervals(p, len)) > 0) {
            if (!placed && fill) {
                fmt = &cam->format[w->formats];
                *fmt = pending;
                fmt->frame = &cam->frames[w->frames];
            }
            w->formats += !placed;
            placed = 1;
            if (fill) {
                read_frame(p, fmt, &cam->frames[w->frames], &cam->intervals[w->intervals]);
                fmt->frames++;
            }
            w->frames++;
            w->intervals += n;
        }
        p += len;
    }
}

/**
 * Read the function's descriptors into `cam`: the VideoControl interface,
 * and the first VideoStreaming interface with an input header and a format
 * the driver offers, whose endpoint is the bulk one of setting zero when
 * the interface has one setting, or else isochronous in a later one. Pump
 * context: allocates, never sleeps. Returns 0, -ENODEV for a function the
 * driver cannot stream from, or -ENOMEM.
 */
static int uvc_parse(struct uvc_camera *cam, const struct usb_function *f)
{
    int i, vc = -1;

    for (i = 0; i < f->interfaces && vc < 0; i++) {
        if (is_video(f, i, UVC_SC_VIDEOCONTROL)) {
            vc = i;
        }
    }
    if (vc < 0) {
        return -ENODEV;
    }
    cam->vc_interface = f->interface[vc].number;
    if (parse_control(cam, setting0(&f->interface[vc])->extra,
                      setting0(&f->interface[vc])->extra_length) != 0) {
        return -ENODEV;
    }
    for (i = 0; i < f->interfaces; i++) {
        const struct usb_function_interface *ifc = &f->interface[i];
        const struct usb_altsetting *s0 = setting0(ifc);
        struct uvc_walk w;
        int k, has_ep = 0;

        if (!is_video(f, i, UVC_SC_VIDEOSTREAMING)) {
            continue;
        }
        parse_streaming(cam, s0->extra, s0->extra_length, &w, 0);
        if (!w.header || w.formats == 0 || !(w.endpoint & 0x80)) {
            continue;
        }
        for (k = 0; k < ifc->settings; k++) {
            const struct usb_endpoint *ep = find_endpoint(&ifc->setting[k], w.endpoint, 0);
            int want = ifc->settings > 1 ? USB_EP_ISOCHRONOUS : USB_EP_BULK;

            has_ep = has_ep || (ep && ep->type == want);
        }
        if (!has_ep) {
            continue;
        }
        cam->format = (struct uvc_format *)kzalloc(sizeof(struct uvc_format) * (size_t)w.formats);
        cam->frames = (struct uvc_frame *)kzalloc(sizeof(struct uvc_frame) * (size_t)w.frames);
        cam->intervals = (uint32_t *)kzalloc(sizeof(uint32_t) * (size_t)w.intervals);
        if (!cam->format || !cam->frames || !cam->intervals) {
            return -ENOMEM;
        }
        parse_streaming(cam, s0->extra, s0->extra_length, &w, 1);
        cam->formats = w.formats;
        cam->vs_index = i;
        cam->vs_interface = ifc->number;
        cam->endpoint_addr = w.endpoint;
        cam->bulk = ifc->settings == 1;
        return 0;
    }
    return -ENODEV;
}

/** The frame of `fmt` whose bFrameIndex is `index`, or NULL. */
static const struct uvc_frame *frame_by_index(const struct uvc_format *fmt, int index)
{
    int i;

    for (i = 0; i < fmt->frames; i++) {
        if (fmt->frame[i].index == index) {
            return &fmt->frame[i];
        }
    }
    return 0;
}

/** The format the driver offers for `fourcc`, or NULL. */
static const struct uvc_format *format_by_fourcc(const struct uvc_camera *cam, uint32_t fourcc)
{
    int i;

    for (i = 0; i < cam->formats; i++) {
        if (cam->format[i].fourcc == fourcc) {
            return &cam->format[i];
        }
    }
    return 0;
}

/** A format's default frame: the one bDefaultFrameIndex names, or its
 * first. */
static const struct uvc_frame *default_frame(const struct uvc_format *fmt)
{
    const struct uvc_frame *fr = frame_by_index(fmt, fmt->default_frame);

    return fr ? fr : &fmt->frame[0];
}

/** Free the camera's record, on failed attach or final video release.
 * May run in the pump, with no transfer still in flight. */
static void uvc_free(void *priv)
{
    struct uvc_camera *cam = priv;

    kfree(cam->format);
    kfree(cam->frames);
    kfree(cam->intervals);
    kfree(cam);
}

/* ---- the discard count in sysfs ---- */

/** Take a free slot with a new generation and a count of 0: its index, or
 * -ENOSPC. */
static int slot_take(void)
{
    uint32_t flags = spin_lock_irqsave(&uvc_slots_lock);
    int slot;

    for (slot = 0; slot < UVC_SLOTS && uvc_slots[slot].used; slot++) {
    }
    if (slot < UVC_SLOTS) {
        uvc_slots[slot].used = 1;
        uvc_slots[slot].generation = (uvc_slots[slot].generation + 1) & 0x07ffffffu;
        uvc_slots[slot].discarded = 0;
    }
    spin_unlock_irqrestore(&uvc_slots_lock, flags);
    return slot < UVC_SLOTS ? slot : -ENOSPC;
}

/** Give back the slot `slot_take` returned. */
static void slot_give(int slot)
{
    uint32_t flags = spin_lock_irqsave(&uvc_slots_lock);

    uvc_slots[slot].used = 0;
    spin_unlock_irqrestore(&uvc_slots_lock, flags);
}

/** Count a frame the camera of slot `slot` has discarded. */
static void slot_discard(int slot)
{
    uint32_t flags = spin_lock_irqsave(&uvc_slots_lock);

    uvc_slots[slot].discarded++;
    spin_unlock_irqrestore(&uvc_slots_lock, flags);
}

/** The slot's generation and its index in one number, for the file's
 * `arg`. */
static int slot_key(int slot)
{
    uint32_t flags = spin_lock_irqsave(&uvc_slots_lock);
    uint32_t key = (uvc_slots[slot].generation << 4) | (uint32_t)slot;

    spin_unlock_irqrestore(&uvc_slots_lock, flags);
    return (int)key;
}

/** The `uvc_discarded` file: the frames the camera of slot and generation
 * `arg` has discarded, with the error bit or past their buffer, in
 * decimal; ENODEV once the camera has gone. */
static int32_t uvc_discarded_show(void *obj, int arg, char *buf, uint32_t cap)
{
    char text[16];
    int slot = arg & (UVC_SLOTS - 1);
    uint32_t gen = (uint32_t)arg >> 4, flags, count = 0;
    int live, n;

    (void)obj;
    flags = spin_lock_irqsave(&uvc_slots_lock);
    live = uvc_slots[slot].used && uvc_slots[slot].generation == gen;
    if (live) {
        count = uvc_slots[slot].discarded;
    }
    spin_unlock_irqrestore(&uvc_slots_lock, flags);
    if (!live) {
        return -ENODEV;
    }
    text[0] = 0;
    append_dec(text, sizeof(text), count);
    append(text, sizeof(text), "\n");
    n = (int)k_strlen(text);
    k_memcpy(buf, text, (uint32_t)n < cap ? (size_t)n : (size_t)cap);
    return n;
}

static const struct sysfs_attr uvc_discarded_attr = {"uvc_discarded", 0444u, uvc_discarded_show, 0};

/**
 * Add the VideoControl interface's `uvc_discarded` file, once, from process
 * context, since sysfs may sleep and a pass may not. The interface's directory
 * is the USB core's, and goes with the device, taking the file with it; the
 * file reads the camera's slot, not its record, so it is safe after the record
 * has gone. The device is looked for in /sys by its generation, read while the
 * camera is here, since its place in the USB core's table may be another's
 * right after. Tried at each call while /sys does not show the interface; of
 * two calls at once, one adds the file.
 */
static void uvc_publish(struct uvc_camera *cam)
{
    uint32_t generation;
    int dir, h, index;

    if (cam->attr > 0) {
        return;
    }
    mutex_lock(&cam->lock);
    index = cam->gone ? -1 : cam->function->index;
    generation = index < 0 ? 0 : usb_core_generation(index);
    mutex_unlock(&cam->lock);
    dir = usb_sysfs_interface(index, generation, cam->vc_interface);
    h = dir > 0 ? sysfs_add_attr(dir, &uvc_discarded_attr, 0, slot_key(cam->slot)) : 0;
    if (h > 0) {
        cam->attr = h;
    }
}

/* ---- calls into the camera, in process context ---- */

/**
 * Check for removal and publish the camera's sysfs file if needed.
 * The V4L2 device keeps the record alive. -ENODEV once it has gone.
 */
static int uvc_enter(struct uvc_camera *cam)
{
    int gone;

    mutex_lock(&cam->lock);
    gone = cam->gone;
    mutex_unlock(&cam->lock);
    if (gone) {
        return -ENODEV;
    }
    uvc_publish(cam);
    return 0;
}

/** The camera's function with a hold on it, for a call that waits, or NULL
 * once it has gone; `usb_core_function_put` gives the hold back. Process
 * context. */
static struct usb_function *function_get(struct uvc_camera *cam)
{
    struct usb_function *f;

    mutex_lock(&cam->lock);
    f = cam->gone ? 0 : cam->function;
    if (f && usb_core_function_get(f) != 0) {
        f = 0;
    }
    mutex_unlock(&cam->lock);
    return f;
}

/**
 * Send a class request and sleep until it ends: `request`, one of the
 * `UVC_` requests, to `selector` at `index`, the entity's ID in the high
 * byte (0 for the interface itself) and the interface's number in the low,
 * with `size` bytes of `data`. Returns the bytes moved, or -errno as
 * `usb_core_control_wait`, -ENODEV once the camera has gone.
 */
static int uvc_query(struct uvc_camera *cam, uint8_t request, int index, uint8_t selector,
                     uint8_t *data, uint16_t size)
{
    uint8_t setup[8];
    struct usb_function *f;
    int rc;

    setup[0] = (request & 0x80) ? 0xa1 : 0x21;
    setup[1] = request;
    setup[2] = 0;
    setup[3] = selector;
    wr16(setup + 4, (uint32_t)index);
    wr16(setup + 6, size);
    f = function_get(cam);
    if (!f) {
        return -ENODEV;
    }
    rc = usb_core_control_wait(f, setup, data, size);
    usb_core_function_put(f);
    return rc;
}

/** The stream's state, `UVC_STREAM_`. Process context. */
static int stream_state(struct uvc_camera *cam)
{
    int state;

    mutex_lock(&cam->lock);
    state = cam->streaming;
    mutex_unlock(&cam->lock);
    return state;
}

/** Put the streaming interface on its alternate setting `setting` and wait
 * for it, as `usb_core_set_interface_wait`, whose `handles` and result these
 * are; -ENODEV once the camera has gone. */
static int stream_setting(struct uvc_camera *cam, int setting, int *handles)
{
    struct usb_function *f = function_get(cam);
    int rc;

    if (!f) {
        return -ENODEV;
    }
    rc = usb_core_set_interface_wait(f, cam->vs_interface, setting, handles);
    usb_core_function_put(f);
    return rc;
}

/** The probe and commit control's size for the camera's UVC version. */
static uint16_t probe_size(const struct uvc_camera *cam)
{
    if (cam->version >= 0x0150) {
        return UVC_PROBE_SIZE_15;
    }
    return cam->version >= 0x0110 ? UVC_PROBE_SIZE_11 : UVC_PROBE_SIZE_10;
}

/**
 * Probe and commit the chosen mode: SET_CUR of the probe with the format,
 * the frame and the interval, bmHint holding the interval; GET_CUR of what
 * the camera makes of it; and SET_CUR of that as the commit. Reject a
 * different format or frame since V4L2 has already sized its buffers.
 * Sets `max_frame` and `max_payload` from the answer, with Linux's fixups:
 * an uncompressed format, or a camera that gives no frame size, takes the
 * frame's size, and an isochronous camera that sets the payload's high 16
 * bits has them cleared. No stream runs and none of its records is out, so
 * the pump reads neither. Returns 0 or -errno.
 */
static int uvc_commit(struct uvc_camera *cam)
{
    uint8_t probe[UVC_PROBE_SIZE_15];
    uint16_t size = probe_size(cam);
    uint32_t interval;
    int rc;

    k_memset(probe, 0, sizeof(probe));
    wr16(probe + UVC_PROBE_HINT, 1);
    probe[UVC_PROBE_FORMAT_INDEX] = cam->cur_format->index;
    probe[UVC_PROBE_FRAME_INDEX] = cam->cur_frame->index;
    wr32(probe + UVC_PROBE_FRAME_INTERVAL, cam->cur_interval);
    rc = uvc_query(cam, UVC_SET_CUR, cam->vs_interface, UVC_VS_PROBE_CONTROL, probe, size);
    if (rc < 0) {
        return rc;
    }
    rc = uvc_query(cam, UVC_GET_CUR, cam->vs_interface, UVC_VS_PROBE_CONTROL, probe, size);
    if (rc < 0) {
        return rc;
    }
    if (rc < UVC_PROBE_SIZE_10 || probe[UVC_PROBE_FORMAT_INDEX] != cam->cur_format->index ||
        probe[UVC_PROBE_FRAME_INDEX] != cam->cur_frame->index) {
        return -EIO;
    }
    cam->max_frame = rd32(probe + UVC_PROBE_MAX_FRAME_SIZE);
    cam->max_payload = rd32(probe + UVC_PROBE_MAX_PAYLOAD);
    if (!cam->cur_format->compressed || cam->max_frame == 0) {
        cam->max_frame = cam->cur_frame->max_size;
    }
    if (!cam->bulk && (cam->max_payload & 0xffff0000u) == 0xffff0000u) {
        cam->max_payload &= 0xffffu;
    }
    interval = rd32(probe + UVC_PROBE_FRAME_INTERVAL);
    rc = uvc_query(cam, UVC_SET_CUR, cam->vs_interface, UVC_VS_COMMIT_CONTROL, probe, size);
    if (rc >= 0 && interval) {
        cam->cur_interval = interval;
    }
    return rc < 0 ? rc : 0;
}

/* ---- the stream, in the pump, under the camera's lock ---- */

/**
 * End the frame in `cur`: hand it to V4L2, or, when it is bad, keep the
 * buffer for the next frame and count the discard. A frame is bad with the
 * error bit, a packet lost, an overflow of its buffer, or, in an
 * uncompressed format, any size but the committed one, as Linux's
 * uvc_video_validate_buffer judges.
 */
static void uvc_frame_end(struct uvc_camera *cam)
{
    if (!cam->compressed && cam->used != cam->max_frame) {
        cam->error = 1;
    }
    if (cam->error) {
        slot_discard(cam->slot);
        cam->used = 0;
        cam->active = 0;
        cam->error = 0;
        return;
    }
    v4l2_buffer_done(cam->video, cam->cur, cam->used, cam->cur_sequence,
                     (uint64_t)rtc_monotonic_ns(), 0);
    cam->cur = 0;
    cam->used = 0;
    cam->active = 0;
}

/** Take the next queued buffer as `cur` when there is none. */
static void uvc_take_buffer(struct uvc_camera *cam)
{
    if (!cam->cur) {
        cam->cur = v4l2_buffer_next(cam->video);
        cam->used = 0;
        cam->active = 0;
        cam->error = 0;
    }
}

/**
 * Read a payload's header, `data` of `len` bytes, as Linux's
 * uvc_video_decode_start: returns the header's length, after which the
 * payload's data go into the frame, or `UVC_SKIP` for a payload the frame
 * does not take.
 *
 * A change of FID ends the frame in `cur` and starts the next, which
 * advances `sequence` whether a buffer takes the frame or not, so a frame
 * dropped shows as a gap. Without a buffer the payload is dropped; a buffer
 * not yet in a frame waits for a change of FID, so that it starts with one.
 * Linux ends the old frame and advances the sequence in the other order,
 * and on a camera that sends no EOF counts the change twice and puts a new
 * frame's error bit on the old one; this ends the old frame first.
 */
static int uvc_decode_start(struct uvc_camera *cam, const uint8_t *data, uint32_t len)
{
    int fid;

    if (len < 2 || data[0] < 2 || data[0] > len) {
        return UVC_SKIP;
    }
    fid = data[1] & UVC_STREAM_FID;
    if (cam->cur && cam->active && fid != cam->last_fid) {
        if (cam->used != 0) {
            uvc_frame_end(cam);
        } else {
            /* a frame with no data: the buffer waits for this one */
            cam->active = 0;
        }
    }
    if (fid != cam->last_fid) {
        cam->sequence++;
    }
    uvc_take_buffer(cam);
    if (!cam->cur) {
        cam->last_fid = fid;
        return UVC_SKIP;
    }
    if (!cam->active) {
        if (fid == cam->last_fid) {
            return UVC_SKIP;
        }
        cam->active = 1;
        cam->cur_sequence = cam->sequence;
    }
    if (data[1] & UVC_STREAM_ERR) {
        cam->error = 1;
    }
    cam->last_fid = fid;
    return data[0];
}

/** Copy a payload's data into the frame; what passes the buffer's end is
 * lost, and the frame, marked bad, ends there. */
static void uvc_decode_data(struct uvc_camera *cam, const uint8_t *data, uint32_t len)
{
    uint32_t room, n;

    if (!cam->cur || !cam->active || len == 0) {
        return;
    }
    room = cam->cur->capacity - cam->used;
    n = len < room ? len : room;
    k_memcpy(cam->cur->data + cam->used, data, n);
    cam->used += n;
    if (len > room) {
        cam->error = 1;
        uvc_frame_end(cam);
    }
}

/** A payload whose header had `info` as bmHeaderInfo has ended: with EOF it
 * ends the frame. */
static void uvc_decode_end(struct uvc_camera *cam, uint8_t info)
{
    if (cam->cur && cam->active && (info & UVC_STREAM_EOF) && cam->used != 0) {
        uvc_frame_end(cam);
    }
}

/** A packet was lost: the frame it belonged to is bad, the one being
 * filled or, while the buffer waits for a frame, the next, as Linux marks
 * the queue's first buffer. */
static void uvc_packet_lost(struct uvc_camera *cam)
{
    uvc_take_buffer(cam);
    if (cam->cur) {
        cam->error = 1;
    }
}

/** Take one payload of an isochronous packet, `len` bytes at `data`. */
static void uvc_payload(struct uvc_camera *cam, const uint8_t *data, uint32_t len)
{
    int hl = uvc_decode_start(cam, data, len);

    if (hl == UVC_SKIP) {
        return;
    }
    uvc_decode_data(cam, data + hl, len - (uint32_t)hl);
    uvc_decode_end(cam, data[1]);
}

/** Take an isochronous transfer's packets, in order. */
static void uvc_decode_iso(struct uvc_camera *cam, const struct uvc_xfer *x)
{
    int i;

    for (i = 0; i < x->iso.count; i++) {
        const struct usb_iso_packet *pk = &x->packet[i];

        if (pk->status == USB_XFER_FAILED || pk->status == USB_XFER_STALLED) {
            uvc_packet_lost(cam);
            continue;
        }
        uvc_payload(cam, x->buffer + pk->offset, pk->actual);
    }
}

/**
 * Take `len` bytes of a bulk transfer that asked for `asked`, as Linux's
 * uvc_video_decode_bulk: the first transfer of a payload holds its header,
 * and a payload ends with a short transfer or at `max_payload` bytes.
 */
static void uvc_decode_bulk(struct uvc_camera *cam, const uint8_t *data, uint32_t len,
                            uint32_t asked)
{
    uint32_t total = len;

    if (len == 0 && cam->bulk_header == 0) {
        return;
    }
    if (cam->bulk_header == 0 && !cam->bulk_skip) {
        int hl = uvc_decode_start(cam, data, len);

        if (hl == UVC_SKIP) {
            cam->bulk_skip = 1;
        } else {
            cam->bulk_header = hl;
            cam->bulk_info = data[1];
            data += hl;
            len -= (uint32_t)hl;
        }
    }
    if (!cam->bulk_skip) {
        uvc_decode_data(cam, data, len);
    }
    cam->bulk_bytes += total;
    if (total < asked || cam->bulk_bytes >= cam->max_payload) {
        if (!cam->bulk_skip) {
            uvc_decode_end(cam, cam->bulk_info);
        }
        cam->bulk_header = 0;
        cam->bulk_skip = 0;
        cam->bulk_bytes = 0;
    }
}

/** Give record `x` to the controller again. Under the camera's lock. */
static int uvc_submit(struct uvc_camera *cam, struct uvc_xfer *x)
{
    int rc, i;

    if (cam->iso) {
        for (i = 0; i < x->iso.count; i++) {
            x->packet[i].actual = 0;
            x->packet[i].status = 0;
        }
        rc = usb_core_iso_submit(cam->function, cam->endpoint, &x->iso);
    } else {
        rc = usb_core_submit(cam->function, cam->endpoint, &x->bulk);
    }
    x->busy = rc == 0;
    return rc;
}

/* ---- the class driver ---- */

/** Whether the driver takes `function`: one with a VideoControl interface,
 * class 14 subclass 1, with its association's VideoStreaming interfaces. */
static int uvc_match(const struct usb_function *function)
{
    int i;

    for (i = 0; i < function->interfaces; i++) {
        if (is_video(function, i, UVC_SC_VIDEOCONTROL)) {
            return 1;
        }
    }
    return 0;
}

/** Write the bus_info of the function's device, "usb-B-P.P", its bus from
 * 1 and the ports from its root port down, each from 1. */
static void uvc_bus_info(struct uvc_camera *cam, const struct usb_function *f)
{
    struct usb_location loc;
    int t;

    cam->bus_info[0] = 0;
    append(cam->bus_info, sizeof(cam->bus_info), "usb-");
    append_dec(cam->bus_info, sizeof(cam->bus_info), (uint32_t)(xhci_number(f->hc) + 1));
    append(cam->bus_info, sizeof(cam->bus_info), "-");
    if (usb_core_location(f->index, &loc) != 0) {
        append_dec(cam->bus_info, sizeof(cam->bus_info), (uint32_t)f->device);
        return;
    }
    append_dec(cam->bus_info, sizeof(cam->bus_info), (uint32_t)(loc.root_port + 1));
    for (t = 0; t < loc.depth && t < USB_TREE_TIERS; t++) {
        append(cam->bus_info, sizeof(cam->bus_info), ".");
        append_dec(cam->bus_info, sizeof(cam->bus_info), (loc.route >> (4 * t)) & 15u);
    }
}

static const struct v4l2_dev_ops uvc_ops;

/**
 * The sysfs directory of the VideoControl interface `key` names, the
 * device's index shifted left by 8 and the interface's number, or 0 when
 * /sys does not show it. kvideod's (`v4l2_register`).
 */
static int uvc_parent(int key)
{
    int dir = usb_sysfs_interface(key >> 8, usb_core_generation(key >> 8), key & 0xff);

    return dir > 0 ? dir : 0;
}

/**
 * Take a camera: read its descriptors, choose its first format's default
 * frame and interval, give it a discard slot and register its video
 * device below the VideoControl interface. Pump context. Returns 0, or
 * -ENODEV for a function with no stream the driver offers, -ENOSPC with
 * every slot taken, or -ENOMEM.
 */
static int uvc_attach(struct usb_function *function)
{
    struct uvc_camera *cam = (struct uvc_camera *)kzalloc(sizeof(struct uvc_camera));
    struct v4l2_dev *video;
    int rc, slot;

    if (!cam) {
        return -ENOMEM;
    }
    mutex_init(&cam->lock, "uvc_camera");
    cam->function = function;
    cam->last_fid = -1;
    rc = uvc_parse(cam, function);
    if (rc != 0) {
        klog(KLOG_WARN, "uvc", "device %x:%x: refused: %s", (int)function->vendor,
             (int)function->product, rc == -ENOMEM ? "no memory" : "no stream it can take");
        uvc_free(cam);
        return rc;
    }
    slot = slot_take();
    if (slot < 0) {
        uvc_free(cam);
        return slot;
    }
    cam->slot = slot;
    cam->cur_format = &cam->format[0];
    cam->cur_frame = default_frame(cam->cur_format);
    cam->cur_interval = cam->cur_frame->default_interval;
    cam->name[0] = 0;
    append(cam->name, sizeof(cam->name), "UVC Camera (");
    append_hex4(cam->name, sizeof(cam->name), function->vendor);
    append(cam->name, sizeof(cam->name), ":");
    append_hex4(cam->name, sizeof(cam->name), function->product);
    append(cam->name, sizeof(cam->name), ")");
    uvc_bus_info(cam, function);
    /* A program may open the node before `video` is set, and waits here. */
    mutex_lock(&cam->lock);
    cam->video = v4l2_register(&uvc_ops, cam, cam->name, cam->bus_info, uvc_parent,
                               function->index << 8 | cam->vc_interface);
    video = cam->video;
    mutex_unlock(&cam->lock);
    if (!video) {
        klog(KLOG_WARN, "uvc", "device %x:%x: refused: no video device", (int)function->vendor,
             (int)function->product);
        slot_give(slot);
        uvc_free(cam);
        return -ENOMEM;
    }
    function->priv = cam;
    klog(KLOG_INFO, "uvc", "found UVC %x.%x device %s, %d formats, %s", (int)(cam->version >> 8),
         (int)(cam->version & 0xff), cam->name, cam->formats, cam->bulk ? "bulk" : "isochronous");
    return 0;
}

/**
 * A transfer ended. A record of the stream is taken, frame by frame, and
 * given back to the controller while the stream runs; once the stream has
 * stopped, a record that comes back gives up its buffer. An endpoint
 * failure or a refused submission ends capture and wakes the queue. A
 * completion on another endpoint, the core's control requests among them,
 * or of a record not in flight, is passed over. Under the camera's lock.
 */
static void record_ended(struct uvc_camera *cam, const struct usb_completion *done)
{
    struct uvc_xfer *x;
    uint32_t k;

    if (done->endpoint != cam->endpoint) {
        return;
    }
    k = done->generation & UVC_GEN_INDEX;
    if (k >= UVC_ISO_TRANSFERS) {
        return;
    }
    x = &cam->xfer[k];
    if (!x->busy || x->generation != done->generation) {
        return;
    }
    x->busy = 0;
    if (cam->streaming == UVC_STREAM_RUNNING) {
        if (done->status == USB_XFER_OK || done->status == USB_XFER_SHORT) {
            if (cam->iso) {
                uvc_decode_iso(cam, x);
            } else {
                uvc_decode_bulk(cam, x->buffer, done->length - done->residual, x->bulk.length);
            }
            if (uvc_submit(cam, x) == 0) {
                return;
            }
        }
        cam->streaming = UVC_STREAM_FAILED;
        v4l2_queue_error(cam->video);
    }
    kfree(x->buffer);
    x->buffer = 0;
}

/** The core's report of a transfer's end, for `record_ended`. */
static void uvc_completion(struct usb_function *function, const struct usb_completion *done)
{
    struct uvc_camera *cam = (struct uvc_camera *)function->priv;

    if (cam) {
        mutex_lock(&cam->lock);
        record_ended(cam, done);
        mutex_unlock(&cam->lock);
    }
}

/** The camera is going: no more transfers, and the video device is gone,
 * which returns its buffers and wakes its sleepers. */
static void uvc_gone(struct usb_function *function)
{
    struct uvc_camera *cam = (struct uvc_camera *)function->priv;

    if (!cam) {
        return;
    }
    mutex_lock(&cam->lock);
    cam->gone = 1;
    cam->streaming = UVC_STREAM_STOPPED;
    cam->cur = 0;
    v4l2_disconnect(cam->video);
    mutex_unlock(&cam->lock);
}

/** Free the retired transfers and drop the function's video reference.
 * The last `v4l2_put` frees the camera. Pump context. */
static void uvc_detach(struct usb_function *function)
{
    struct uvc_camera *cam = (struct uvc_camera *)function->priv;
    int i;

    if (!cam) {
        return;
    }
    function->priv = 0;
    mutex_lock(&cam->lock);
    for (i = 0; i < UVC_ISO_TRANSFERS; i++) {
        kfree(cam->xfer[i].buffer);
        cam->xfer[i].buffer = 0;
        cam->xfer[i].busy = 0;
    }
    cam->function = 0;
    mutex_unlock(&cam->lock);
    slot_give(cam->slot);
    v4l2_put(cam->video);
}

const struct usb_class_driver uvc_class_driver = {"uvcvideo",     uvc_match, uvc_attach,
                                                  uvc_completion, uvc_gone,  uvc_detach};

/* ---- V4L2: formats and rates ---- */

/**
 * Reduce `*num` / `*den` to a close fraction of small terms, as Linux's
 * uvc_simplify_fraction: the continued fraction up to `terms` terms, cut at
 * the first term of `threshold` or more.
 */
static void simplify_fraction(uint32_t *num, uint32_t *den, int terms, uint32_t threshold)
{
    uint32_t an[8], x = *num, y = *den, r;
    int n, i;

    if (terms > 8) {
        terms = 8;
    }
    for (n = 0; n < terms && y != 0; n++) {
        an[n] = x / y;
        if (an[n] >= threshold) {
            if (n < 2) {
                n++;
            }
            break;
        }
        r = x - an[n] * y;
        x = y;
        y = r;
    }
    x = 0;
    y = 1;
    for (i = n; i > 0; i--) {
        r = y;
        y = an[i - 1] * y + x;
        x = r;
    }
    *num = y;
    *den = x;
}

/** An interval in 100 ns as a fraction of seconds, simplified. */
static struct v4l2_fract interval_fract(uint32_t interval)
{
    struct v4l2_fract f;

    f.numerator = interval;
    f.denominator = 10000000;
    simplify_fraction(&f.numerator, &f.denominator, 8, 333);
    return f;
}

/** A fraction of seconds as an interval in 100 ns, saturated, as Linux's
 * uvc_fraction_to_interval. */
static uint32_t fract_interval(uint32_t num, uint32_t den)
{
    uint32_t mult = 10000000;

    if (den == 0 || num / den >= 0xffffffffu / 10000000u) {
        return 0xffffffffu;
    }
    while (num > 0xffffffffu / mult) {
        mult /= 2;
        den /= 2;
    }
    return den ? num * mult / den : 0;
}

/** The interval of `fr` nearest `interval`: the nearest discrete one, or
 * the range's, on its step. */
static uint32_t nearest_interval(const struct uvc_frame *fr, uint32_t interval)
{
    if (fr->intervals > 0) {
        uint32_t best = fr->interval[0], dbest = 0xffffffffu;
        int i;

        for (i = 0; i < fr->intervals; i++) {
            uint32_t v = fr->interval[i];
            uint32_t d = v > interval ? v - interval : interval - v;

            if (d < dbest) {
                dbest = d;
                best = v;
            }
        }
        return best;
    } else {
        uint32_t lo = fr->interval[0], hi = fr->interval[1], step = fr->interval[2];

        if (step == 0) {
            step = 1;
        }
        if (interval <= lo) {
            return lo;
        }
        interval = lo + (interval - lo) / step * step;
        return interval > hi ? hi : interval;
    }
}

/** Fill `pix` for frame `fr` of `fmt`, as Linux's uvc_v4l2_try_format
 * answers. */
static void fill_pix(const struct uvc_format *fmt, const struct uvc_frame *fr,
                     struct v4l2_pix_format *pix)
{
    pix->width = fr->width;
    pix->height = fr->height;
    pix->pixelformat = fmt->fourcc;
    pix->field = V4L2_FIELD_NONE;
    if (fmt->compressed) {
        pix->bytesperline = 0;
    } else if (fmt->fourcc == V4L2_PIX_FMT_NV12) {
        pix->bytesperline = fr->width;
    } else {
        pix->bytesperline = (uint32_t)fmt->bpp * fr->width / 8;
    }
    pix->sizeimage = fr->max_size;
    pix->colorspace = V4L2_COLORSPACE_SRGB;
    pix->priv = 0;
    pix->flags = 0;
    pix->ycbcr_enc = 0;
    pix->quantization = 0;
    pix->xfer_func = 0;
}

/**
 * Choose the format and frame nearest `pix`: its pixel format, or the
 * first format; the frame whose area differs least from the one asked for,
 * as Linux measures it, or, for a width and height both zero, the format's
 * default frame, so that the format V4L2 starts with is the camera's
 * default.
 */
static void choose(const struct uvc_camera *cam, const struct v4l2_pix_format *pix,
                   const struct uvc_format **out_fmt, const struct uvc_frame **out_fr)
{
    const struct uvc_format *fmt = format_by_fourcc(cam, pix->pixelformat);
    const struct uvc_frame *best;
    uint32_t rw = pix->width > 0xffffu ? 0xffffu : pix->width;
    uint32_t rh = pix->height > 0xffffu ? 0xffffu : pix->height;
    uint64_t dbest = ~(uint64_t)0;
    int i;

    if (!fmt) {
        fmt = &cam->format[0];
    }
    best = default_frame(fmt);
    if (rw != 0 || rh != 0) {
        for (i = 0; i < fmt->frames; i++) {
            const struct uvc_frame *fr = &fmt->frame[i];
            uint64_t w = fr->width, h = fr->height;
            uint64_t m = (uint64_t)(w < rw ? w : rw) * (h < rh ? h : rh);
            uint64_t d = w * h + (uint64_t)rw * rh - 2 * m;

            if (d < dbest) {
                dbest = d;
                best = fr;
            }
        }
    }
    *out_fmt = fmt;
    *out_fr = best;
}

/** VIDIOC_QUERYCAP's driver part. */
static int uvc_querycap(void *priv, struct v4l2_capability *cap)
{
    struct uvc_camera *cam = (struct uvc_camera *)priv;

    if (uvc_enter(cam)) {
        return -ENODEV;
    }
    k_memset(cap->driver, 0, sizeof(cap->driver));
    k_memcpy(cap->driver, "uvcvideo", 8);
    cap->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING | V4L2_CAP_EXT_PIX_FORMAT;
    return 0;
}

/** Linux's description of a pixel format. */
static const char *fourcc_description(uint32_t fourcc)
{
    if (fourcc == V4L2_PIX_FMT_YUYV) {
        return "YUYV 4:2:2";
    }
    return fourcc == V4L2_PIX_FMT_NV12 ? "Y/UV 4:2:0" : "Motion-JPEG";
}

/** VIDIOC_ENUM_FMT: the formats in descriptor order. */
static int uvc_enum_fmt(void *priv, struct v4l2_fmtdesc *desc)
{
    struct uvc_camera *cam = (struct uvc_camera *)priv;
    const struct uvc_format *fmt;
    int rc = 0;

    if (uvc_enter(cam)) {
        return -ENODEV;
    }
    if (desc->index >= (uint32_t)cam->formats) {
        rc = -EINVAL;
    } else {
        fmt = &cam->format[desc->index];
        desc->flags = fmt->compressed ? V4L2_FMT_FLAG_COMPRESSED : 0;
        desc->pixelformat = fmt->fourcc;
        k_memset(desc->description, 0, sizeof(desc->description));
        k_memcpy(desc->description, fourcc_description(fmt->fourcc),
                 k_strlen(fourcc_description(fmt->fourcc)));
    }
    return rc;
}

/** VIDIOC_TRY_FMT: the nearest format and frame the camera has. */
static int uvc_try_fmt(void *priv, struct v4l2_pix_format *pix)
{
    struct uvc_camera *cam = (struct uvc_camera *)priv;
    const struct uvc_format *fmt;
    const struct uvc_frame *fr;

    if (uvc_enter(cam)) {
        return -ENODEV;
    }
    choose(cam, pix, &fmt, &fr);
    fill_pix(fmt, fr, pix);
    return 0;
}

/** VIDIOC_S_FMT: as TRY_FMT, and the result becomes the camera's mode at
 * its frame's default interval, as Linux sets it; EBUSY while streaming. */
static int uvc_s_fmt(void *priv, struct v4l2_pix_format *pix)
{
    struct uvc_camera *cam = (struct uvc_camera *)priv;
    const struct uvc_format *fmt;
    const struct uvc_frame *fr;
    int rc = 0;

    if (uvc_enter(cam)) {
        return -ENODEV;
    }
    if (stream_state(cam) != UVC_STREAM_STOPPED) {
        rc = -EBUSY;
    } else {
        choose(cam, pix, &fmt, &fr);
        fill_pix(fmt, fr, pix);
        cam->cur_format = fmt;
        cam->cur_frame = fr;
        cam->cur_interval = fr->default_interval;
    }
    return rc;
}

/** VIDIOC_ENUM_FRAMESIZES: a format's frames, each discrete. */
static int uvc_enum_framesizes(void *priv, struct v4l2_frmsizeenum *size)
{
    struct uvc_camera *cam = (struct uvc_camera *)priv;
    const struct uvc_format *fmt;
    int rc = 0;

    if (uvc_enter(cam)) {
        return -ENODEV;
    }
    fmt = format_by_fourcc(cam, size->pixel_format);
    if (!fmt || size->index >= (uint32_t)fmt->frames) {
        rc = -EINVAL;
    } else {
        size->type = V4L2_FRMSIZE_TYPE_DISCRETE;
        size->u.discrete.width = fmt->frame[size->index].width;
        size->u.discrete.height = fmt->frame[size->index].height;
    }
    return rc;
}

/** VIDIOC_ENUM_FRAMEINTERVALS: a frame's discrete intervals, or its range
 * as one stepwise entry. */
static int uvc_enum_frameintervals(void *priv, struct v4l2_frmivalenum *ival)
{
    struct uvc_camera *cam = (struct uvc_camera *)priv;
    const struct uvc_format *fmt;
    const struct uvc_frame *fr = 0;
    int rc = 0, i;

    if (uvc_enter(cam)) {
        return -ENODEV;
    }
    fmt = format_by_fourcc(cam, ival->pixel_format);
    for (i = 0; fmt && i < fmt->frames && !fr; i++) {
        if (fmt->frame[i].width == ival->width && fmt->frame[i].height == ival->height) {
            fr = &fmt->frame[i];
        }
    }
    if (!fr) {
        rc = -EINVAL;
    } else if (fr->intervals > 0) {
        if (ival->index >= (uint32_t)fr->intervals) {
            rc = -EINVAL;
        } else {
            ival->type = V4L2_FRMIVAL_TYPE_DISCRETE;
            ival->u.discrete = interval_fract(fr->interval[ival->index]);
        }
    } else if (ival->index > 0) {
        rc = -EINVAL;
    } else {
        ival->type = V4L2_FRMIVAL_TYPE_STEPWISE;
        ival->u.stepwise.min = interval_fract(fr->interval[0]);
        ival->u.stepwise.max = interval_fract(fr->interval[1]);
        ival->u.stepwise.step = interval_fract(fr->interval[2]);
    }
    return rc;
}

/** VIDIOC_G_PARM: the frame interval of the camera's mode. */
static int uvc_g_parm(void *priv, struct v4l2_streamparm *parm)
{
    struct uvc_camera *cam = (struct uvc_camera *)priv;

    if (uvc_enter(cam)) {
        return -ENODEV;
    }
    k_memset(&parm->parm.capture, 0, sizeof(parm->parm.capture));
    parm->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
    parm->parm.capture.timeperframe = interval_fract(cam->cur_interval);
    return 0;
}

/** VIDIOC_S_PARM: the frame's interval nearest the one asked for, which
 * the next stream commits; EBUSY while streaming. */
static int uvc_s_parm(void *priv, struct v4l2_streamparm *parm)
{
    struct uvc_camera *cam = (struct uvc_camera *)priv;
    struct v4l2_fract tpf;
    int rc = 0;

    if (uvc_enter(cam)) {
        return -ENODEV;
    }
    if (stream_state(cam) != UVC_STREAM_STOPPED) {
        rc = -EBUSY;
    } else {
        tpf = parm->parm.capture.timeperframe;
        cam->cur_interval =
            nearest_interval(cam->cur_frame, fract_interval(tpf.numerator, tpf.denominator));
        k_memset(&parm->parm.capture, 0, sizeof(parm->parm.capture));
        parm->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
        parm->parm.capture.timeperframe = interval_fract(cam->cur_interval);
    }
    return rc;
}

/* ---- V4L2: the stream ---- */

/** Free the buffers of the records that are not in flight, and return how
 * many are; one in flight gives up its own when it comes back. Process
 * context. */
static int free_idle_buffers(struct uvc_camera *cam)
{
    int i, busy = 0;

    mutex_lock(&cam->lock);
    for (i = 0; i < UVC_ISO_TRANSFERS; i++) {
        if (cam->xfer[i].busy) {
            busy++;
        } else {
            kfree(cam->xfer[i].buffer);
            cam->xfer[i].buffer = 0;
        }
    }
    mutex_unlock(&cam->lock);
    return busy;
}

/* What the stream needs of the streaming interface, read in one piece. */
struct uvc_route {
    int setting;  /* bAlternateSetting to put the interface on, or -1 for none */
    int place;    /* the endpoint's place in that setting */
    int endpoint; /* the bulk endpoint's handle; the change of setting gives an isochronous one's */
    uint32_t psize;    /* bytes a packet, or a service interval */
    uint32_t npackets; /* packets a transfer */
};

/**
 * Choose how the committed mode streams, as Linux's
 * uvc_video_start_transfer and uvc_alloc_urb_buffers do. Isochronous: the
 * alternate setting with the fewest bytes a service interval that still
 * carry `max_payload` (a payload of zero takes the least), and as many
 * packets a transfer as a frame needs, up to 32. Bulk: the endpoint of
 * setting zero, and a payload's packets a transfer, up to 32. Returns 0,
 * -EIO when no setting is fast enough or the endpoint has no packet size,
 * or -ENODEV.
 */
static int choose_route(struct uvc_camera *cam, struct uvc_route *r)
{
    const struct usb_function_interface *ifc;
    uint32_t need = cam->max_payload ? cam->max_payload : 1, best = 0xffffffffu, bytes = 0;
    int i, rc = 0;

    r->setting = -1;
    r->place = 0;
    r->endpoint = 0;
    r->psize = 0;
    mutex_lock(&cam->lock);
    if (cam->gone) {
        rc = -ENODEV;
    } else if (cam->bulk) {
        const struct usb_endpoint *ep;

        ifc = &cam->function->interface[cam->vs_index];
        ep = find_endpoint(&ifc->setting[0], cam->endpoint_addr, 0);
        r->psize = ep ? (uint32_t)ep->max_packet & 0x7ffu : 0;
        r->endpoint = ep ? USB_ENDPOINT_HANDLE(ep->number, USB_DIR_IN) : 0;
        bytes = cam->max_payload;
    } else {
        ifc = &cam->function->interface[cam->vs_index];
        for (i = 0; i < ifc->settings; i++) {
            int place;
            const struct usb_endpoint *ep =
                find_endpoint(&ifc->setting[i], cam->endpoint_addr, &place);
            uint32_t n;

            if (!ep || ep->type != USB_EP_ISOCHRONOUS) {
                continue;
            }
            n = endpoint_bytes(ep);
            if (n >= need && n < best) {
                best = n;
                r->setting = ifc->setting[i].number;
                r->place = place;
                r->psize = n;
            }
        }
        bytes = cam->max_frame;
    }
    mutex_unlock(&cam->lock);
    if (rc == 0 && (r->psize == 0 || (!cam->bulk && r->setting < 0))) {
        rc = -EIO;
    }
    if (rc == 0) {
        r->npackets = bytes / r->psize + (bytes % r->psize != 0);
        if (r->npackets == 0) {
            r->npackets = 1;
        }
        if (r->npackets > USB_ISO_MAX_PACKETS) {
            r->npackets = USB_ISO_MAX_PACKETS;
        }
    }
    return rc;
}

/** Ready record `x` of a stream of `epoch` for its first submission:
 * `npackets` packets of `psize` bytes in its buffer, or one bulk transfer
 * of all of them. */
static void ready_record(struct uvc_xfer *x, int index, uint32_t epoch, uint32_t npackets,
                         uint32_t psize)
{
    uint32_t k;

    x->size = npackets * psize;
    x->generation = (epoch << UVC_GEN_SHIFT) | (uint32_t)index;
    x->iso.buffer = x->buffer;
    x->iso.length = x->size;
    x->iso.packets = x->packet;
    x->iso.count = (int)npackets;
    x->iso.generation = x->generation;
    x->iso.asap = 1;
    x->iso.frame = 0;
    for (k = 0; k < npackets; k++) {
        x->packet[k].offset = k * psize;
        x->packet[k].length = psize;
    }
    x->bulk.setup = 0;
    x->bulk.buffer = x->buffer;
    x->bulk.length = x->size;
    x->bulk.direction = USB_DIR_IN;
    x->bulk.generation = x->generation;
}

/** Start the frame assembly of a new stream: no FID seen, the sequence one
 * short of zero, no buffer. */
static void reset_assembly(struct uvc_camera *cam)
{
    cam->last_fid = -1;
    cam->sequence = 0xffffffffu;
    cam->cur = 0;
    cam->used = 0;
    cam->active = 0;
    cam->error = 0;
    cam->bulk_header = 0;
    cam->bulk_skip = 0;
    cam->bulk_bytes = 0;
}

/**
 * Install the stream's `n` records, with the buffers `buf`, which they
 * take, and give them to the controller, in one hold of the camera's lock,
 * once the camera is seen not to have gone, so that the first to end finds
 * the stream whole. Returns 0, -ENODEV, or, when the controller took none,
 * -ENOMEM for want of memory and -EIO otherwise.
 */
static int start_records(struct uvc_camera *cam, const struct uvc_route *r, uint8_t **buf, int n)
{
    int i, submitted = 0, rc = 0, nomem = 0;

    mutex_lock(&cam->lock);
    if (cam->gone) {
        mutex_unlock(&cam->lock);
        return -ENODEV;
    }
    cam->epoch++;
    reset_assembly(cam);
    cam->iso = !cam->bulk;
    cam->endpoint = r->endpoint;
    cam->transfers = n;
    cam->compressed = cam->cur_format->compressed;
    if (cam->max_payload == 0) {
        cam->max_payload = r->npackets * r->psize;
    }
    cam->streaming = UVC_STREAM_RUNNING;
    for (i = 0; i < n; i++) {
        cam->xfer[i].buffer = buf[i];
        buf[i] = 0;
        ready_record(&cam->xfer[i], i, cam->epoch, r->npackets, r->psize);
        rc = uvc_submit(cam, &cam->xfer[i]);
        submitted += rc == 0;
        nomem |= rc == -ENOMEM;
    }
    rc = 0;
    if (submitted == 0) {
        cam->streaming = UVC_STREAM_STOPPED;
        rc = nomem ? -ENOMEM : -EIO;
    }
    mutex_unlock(&cam->lock);
    return rc;
}

/**
 * VIDIOC_STREAMON: commit the mode, put the streaming interface on the
 * setting that carries it, and give the controller the stream's records:
 * eight isochronous ones, or two bulk ones. The records' buffers are taken
 * before the change of setting, and the records installed after the last
 * sleep (`start_records`). EBUSY while streaming, or while a record of the
 * last stream has not come back.
 */
static int uvc_stream_on(void *priv)
{
    struct uvc_camera *cam = (struct uvc_camera *)priv;
    uint8_t *buf[UVC_ISO_TRANSFERS];
    int handles[32];
    struct uvc_route r;
    int rc, n, i, changed = 0;

    k_memset(&r, 0, sizeof(r));
    if (uvc_enter(cam)) {
        return -ENODEV;
    }
    for (i = 0; i < UVC_ISO_TRANSFERS; i++) {
        buf[i] = 0;
    }
    rc = stream_state(cam) != UVC_STREAM_STOPPED || free_idle_buffers(cam) ? -EBUSY
                                                                           : uvc_commit(cam);
    if (rc == 0) {
        rc = choose_route(cam, &r);
    }
    n = cam->bulk ? UVC_BULK_TRANSFERS : UVC_ISO_TRANSFERS;
    for (i = 0; i < n && rc == 0; i++) {
        buf[i] = (uint8_t *)kmalloc(r.npackets * r.psize);
        rc = buf[i] ? 0 : -ENOMEM;
    }
    if (rc == 0 && !cam->bulk) {
        rc = stream_setting(cam, r.setting, handles);
        changed = rc == 0;
        if (changed) {
            r.endpoint = handles[r.place];
        }
    }
    if (rc == 0) {
        rc = start_records(cam, &r, buf, n);
    }
    for (i = 0; i < UVC_ISO_TRANSFERS; i++) {
        kfree(buf[i]);
    }
    if (rc != 0 && changed) {
        (void)stream_setting(cam, 0, handles);
    }
    if (rc != 0) {
        (void)free_idle_buffers(cam);
    }
    return rc;
}

/**
 * VIDIOC_STREAMOFF: stop taking frames, put the streaming interface back on
 * setting zero, which cancels the transfers in flight, and give back the
 * buffer being filled, marked as an error. A bulk camera has no other
 * setting: the change to setting zero is what cancels its transfers, and
 * CLEAR_FEATURE(ENDPOINT_HALT) on its endpoint then tells it to stop, as
 * Linux and Windows tell it. Returns 0, as Linux does whether or not the
 * camera answered.
 */
static int uvc_stream_off(void *priv)
{
    struct uvc_camera *cam = (struct uvc_camera *)priv;
    struct usb_function *f;
    int handles[32], was;

    if (uvc_enter(cam)) {
        return -ENODEV;
    }
    mutex_lock(&cam->lock);
    was = cam->streaming;
    cam->streaming = UVC_STREAM_STOPPED;
    mutex_unlock(&cam->lock);
    if (was) {
        (void)stream_setting(cam, 0, handles);
    }
    f = was && cam->bulk ? function_get(cam) : 0;
    if (f) {
        uint8_t setup[8];

        setup[0] = 0x02; /* to an endpoint */
        setup[1] = 1;    /* CLEAR_FEATURE */
        wr16(setup + 2, 0);
        wr16(setup + 4, cam->endpoint_addr);
        wr16(setup + 6, 0);
        (void)usb_core_control_wait(f, setup, 0, 0);
        usb_core_function_put(f);
    }
    mutex_lock(&cam->lock);
    if (cam->cur && !cam->gone) {
        v4l2_buffer_done(cam->video, cam->cur, 0, cam->cur_sequence, 0, 1);
    }
    cam->cur = 0;
    mutex_unlock(&cam->lock);
    (void)free_idle_buffers(cam);
    return 0;
}

/* ---- V4L2: controls ---- */

/** The control of `cam` at mapping `i`, if the camera has it: its unit
 * exists and has the control's bit. */
static int has_control(const struct uvc_camera *cam, int i)
{
    const struct uvc_mapping *m = &uvc_mappings[i];

    return cam->unit_id[m->unit] != 0 && ((cam->unit_bits[m->unit] >> m->bit) & 1u) != 0 &&
           !cam->control[i].broken;
}

/** A control's raw value, `m->size` bytes at `p`, as a number. */
static int32_t raw_value(const struct uvc_mapping *m, const uint8_t *p)
{
    if (m->size == 1) {
        return p[0];
    }
    if (m->size == 2) {
        return m->is_signed ? (int32_t)(int16_t)rd16(p) : (int32_t)rd16(p);
    }
    return (int32_t)rd32(p);
}

/** Send a request for the control of mapping `i`, `m->size` bytes. */
static int control_query(struct uvc_camera *cam, int i, uint8_t request, uint8_t *data)
{
    const struct uvc_mapping *m = &uvc_mappings[i];
    int rc = uvc_query(cam, request, (cam->unit_id[m->unit] << 8) | cam->vc_interface, m->selector,
                       data, request == UVC_GET_INFO ? 1 : m->size);

    if (rc >= 0 && rc < (request == UVC_GET_INFO ? 1 : m->size) && (request & 0x80)) {
        return -EIO;
    }
    return rc;
}

/**
 * Read the control of mapping `i`'s ranges from the camera, once: its
 * GET_INFO, and, when it answers GET and the mapping has ranges, its
 * minimum, maximum, resolution and default. A camera that answers none of
 * these for it has not the control, as Linux drops a control whose
 * GET_INFO fails. A control without ranges is a boolean whose default is
 * 0, as Linux reports Auto-Exposure Priority. Returns 0 or -errno.
 */
static int control_load(struct uvc_camera *cam, int i)
{
    const struct uvc_mapping *m = &uvc_mappings[i];
    struct uvc_control *c = &cam->control[i];
    static const uint8_t requests[4] = {UVC_GET_MIN, UVC_GET_MAX, UVC_GET_RES, UVC_GET_DEF};
    int32_t *out[4];
    uint8_t data[4];
    int rc, k;

    if (c->loaded) {
        return 0;
    }
    out[0] = &c->min;
    out[1] = &c->max;
    out[2] = &c->res;
    out[3] = &c->def;
    rc = control_query(cam, i, UVC_GET_INFO, data);
    if (rc >= 0) {
        c->info = data[0];
    }
    for (k = 0; k < 4 && rc >= 0 && m->ranges && (c->info & UVC_INFO_GET); k++) {
        k_memset(data, 0, sizeof(data));
        rc = control_query(cam, i, requests[k], data);
        if (rc >= 0) {
            *out[k] = raw_value(m, data);
        }
    }
    if (rc == -ENODEV) {
        return rc;
    }
    if (rc < 0) {
        c->broken = 1;
        return -EIO;
    }
    if (m->type == V4L2_CTRL_TYPE_BOOLEAN) {
        c->min = 0;
        c->max = 1;
        c->res = 1;
        c->def = c->def != 0;
    }
    if (m->type == V4L2_CTRL_TYPE_MENU && (c->res & 0x0f) == 0) {
        /* a camera with no mode in GET_RES: offer the default's alone */
        c->res = c->def;
    }
    if (c->res == 0) {
        c->res = 1;
    }
    c->loaded = 1;
    return 0;
}

/** Auto Exposure's V4L2 index of the UVC mode `mode`, or -1. */
static int ae_index(int32_t mode)
{
    int k;

    for (k = 0; k < 4; k++) {
        if (mode == uvc_ae_modes[k]) {
            return k;
        }
    }
    return -1;
}

/** The mapping of control `id`, or, with `V4L2_CTRL_FLAG_NEXT_CTRL`, the
 * first after it that the camera has; -1 when there is none. */
static int find_control(const struct uvc_camera *cam, uint32_t id)
{
    int i, next = (id & V4L2_CTRL_FLAG_NEXT_CTRL) != 0;

    id &= ~(V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND);
    for (i = 0; i < UVC_CONTROLS; i++) {
        if (!has_control(cam, i)) {
            continue;
        }
        if (next ? uvc_mappings[i].id > id : uvc_mappings[i].id == id) {
            return i;
        }
    }
    return -1;
}

/** VIDIOC_QUERYCTRL: a control's type, name, range and flags, read from
 * the camera at its first use. A control whose ranges cannot be read is
 * passed over by NEXT_CTRL. */
static int uvc_queryctrl(void *priv, struct v4l2_queryctrl *q)
{
    struct uvc_camera *cam = (struct uvc_camera *)priv;
    uint32_t id = q->id;
    int i, rc = -EINVAL;

    if (uvc_enter(cam)) {
        return -ENODEV;
    }
    for (;;) {
        i = find_control(cam, id);
        if (i < 0) {
            rc = -EINVAL;
            break;
        }
        rc = control_load(cam, i);
        if (rc == 0 || rc == -ENODEV || !(id & V4L2_CTRL_FLAG_NEXT_CTRL)) {
            break;
        }
        id = uvc_mappings[i].id | V4L2_CTRL_FLAG_NEXT_CTRL;
    }
    if (rc == -EIO) {
        rc = -EINVAL; /* the camera has not the control after all */
    }
    if (rc == 0) {
        const struct uvc_mapping *m = &uvc_mappings[i];
        const struct uvc_control *c = &cam->control[i];

        k_memset(q, 0, sizeof(*q));
        q->id = m->id;
        q->type = m->type;
        k_memcpy(q->name, m->name, k_strlen(m->name));
        q->minimum = c->min;
        q->maximum = c->max;
        q->step = c->res;
        q->default_value = c->def;
        if (m->type == V4L2_CTRL_TYPE_MENU) {
            int k, lo = -1, hi = -1;

            for (k = 0; k < 4; k++) {
                if (c->res & uvc_ae_modes[k]) {
                    lo = lo < 0 ? k : lo;
                    hi = k;
                }
            }
            q->minimum = lo < 0 ? 0 : lo;
            q->maximum = hi < 0 ? 0 : hi;
            q->step = 1;
            q->default_value = ae_index(c->def) < 0 ? q->minimum : ae_index(c->def);
        }
        if (!(c->info & UVC_INFO_GET)) {
            q->flags |= V4L2_CTRL_FLAG_WRITE_ONLY;
        }
        if (!(c->info & UVC_INFO_SET)) {
            q->flags |= V4L2_CTRL_FLAG_READ_ONLY;
        }
    }
    return rc;
}

/** Check an Auto Exposure menu index against the camera's cached GET_RES.
 * The core has already queried the control and checked its range. */
static int uvc_check_menu(void *priv, uint32_t id, int32_t index)
{
    struct uvc_camera *cam = priv;
    int i;

    if (uvc_enter(cam)) {
        return -ENODEV;
    }
    i = find_control(cam, id);
    if (i < 0 || id != V4L2_CID_EXPOSURE_AUTO || index < 0 || index >= 4) {
        return -EINVAL;
    }
    return (cam->control[i].res & uvc_ae_modes[index]) ? 0 : -EINVAL;
}

/** VIDIOC_G_CTRL: the control's current value, read from the camera. */
static int uvc_g_ctrl(void *priv, struct v4l2_control *ctrl)
{
    struct uvc_camera *cam = (struct uvc_camera *)priv;
    uint8_t data[4];
    int i, rc;

    if (uvc_enter(cam)) {
        return -ENODEV;
    }
    i = find_control(cam, ctrl->id & ~(V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND));
    rc = i < 0 ? -EINVAL : control_load(cam, i);
    if (rc == 0 && !(cam->control[i].info & UVC_INFO_GET)) {
        rc = -EACCES;
    }
    if (rc == 0) {
        k_memset(data, 0, sizeof(data));
        rc = control_query(cam, i, UVC_GET_CUR, data);
    }
    if (rc >= 0) {
        const struct uvc_mapping *m = &uvc_mappings[i];
        int32_t v = raw_value(m, data);

        if (m->type == V4L2_CTRL_TYPE_MENU) {
            v = ae_index(v) < 0 ? 0 : ae_index(v);
        } else if (m->type == V4L2_CTRL_TYPE_BOOLEAN) {
            v = v != 0;
        }
        ctrl->value = v;
        rc = 0;
    }
    return rc;
}

/**
 * VIDIOC_S_CTRL: set the control, its value first clamped to the range
 * and rounded to the step as Linux's uvc_ctrl_set does; the value set is
 * written back. A menu index outside the menu is ERANGE, and one of a mode
 * the camera lacks EINVAL; a control that takes no SET is EACCES.
 */
static int uvc_s_ctrl(void *priv, struct v4l2_control *ctrl)
{
    struct uvc_camera *cam = (struct uvc_camera *)priv;
    uint8_t data[4];
    int i, rc;

    if (uvc_enter(cam)) {
        return -ENODEV;
    }
    i = find_control(cam, ctrl->id & ~(V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND));
    rc = i < 0 ? -EINVAL : control_load(cam, i);
    if (rc == 0 && !(cam->control[i].info & UVC_INFO_SET)) {
        rc = -EACCES;
    }
    if (rc == 0) {
        const struct uvc_mapping *m = &uvc_mappings[i];
        const struct uvc_control *c = &cam->control[i];
        int32_t v = ctrl->value, raw;

        if (m->type == V4L2_CTRL_TYPE_MENU) {
            if (v < 0 || v > 3) {
                rc = -ERANGE;
            } else if (!(c->res & uvc_ae_modes[v])) {
                rc = -EINVAL;
            }
            raw = rc == 0 ? uvc_ae_modes[v] : 0;
        } else if (m->type == V4L2_CTRL_TYPE_BOOLEAN) {
            v = v != 0;
            raw = v;
        } else {
            uint32_t step = (uint32_t)c->res;

            if (v <= c->min) {
                v = c->min;
            } else {
                uint32_t off = (uint32_t)v - (uint32_t)c->min;

                off = (off + step / 2) / step * step;
                v = (int32_t)((uint32_t)c->min + off);
                if (v < c->min) {
                    v = c->max; /* the addition wrapped */
                }
            }
            if (v > c->max) {
                v = c->max;
            }
            raw = v;
        }
        if (rc == 0) {
            k_memset(data, 0, sizeof(data));
            data[0] = (uint8_t)raw;
            data[1] = (uint8_t)((uint32_t)raw >> 8);
            data[2] = (uint8_t)((uint32_t)raw >> 16);
            data[3] = (uint8_t)((uint32_t)raw >> 24);
            rc = control_query(cam, i, UVC_SET_CUR, data);
            if (rc >= 0) {
                ctrl->value = v;
                rc = 0;
            }
        }
    }
    return rc;
}

static const struct v4l2_dev_ops uvc_ops = {
    uvc_querycap,   uvc_enum_fmt,        uvc_try_fmt,
    uvc_s_fmt,      uvc_enum_framesizes, uvc_enum_frameintervals,
    uvc_g_parm,     uvc_s_parm,          uvc_queryctrl,
    uvc_g_ctrl,     uvc_s_ctrl,          uvc_stream_on,
    uvc_stream_off, uvc_check_menu,      uvc_free};
