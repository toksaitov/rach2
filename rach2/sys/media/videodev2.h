/*
 * videodev2.h: Linux's interface to its video capture devices, the numbers
 * and structures of the V4L2 ioctls that the V4L2 core (`v4l2.c`) serves, as
 * Linux 6.12's include/uapi/linux/videodev2.h gives them.
 */
#ifndef _MEDIA_VIDEODEV2_H_
#define _MEDIA_VIDEODEV2_H_

#include "../lib/kint.h"
#include "../lib/kuser.h"
#include "../drm/uapi.h"

/*
 * The names and layouts are Linux's. A structure is laid out by the
 * kernel's own ABI, so most have one layout on i686 and x86-64; those with a
 * pointer or a `long` (`v4l2_format`, `v4l2_buffer`, `v4l2_create_buffers`,
 * `v4l2_ext_controls`) and `v4l2_input`, whose 64-bit member makes its size
 * a multiple of 8 on x86-64, differ, and their ioctl numbers with them, as
 * they do on Linux. Linux's `unsigned long` is written `uintptr_t`, which
 * has its width on both ABIs. Two structures are packed, as Linux's are.
 *
 * Only the single-planar video capture type, the MMAP memory type and the
 * ioctls the core serves are here, with the constants their fields take;
 * the rest of Linux's header is left out.
 */

/* A pixel format's code, four characters, the first in the low byte. */
#define v4l2_fourcc(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

/* The formats the camera and the test device offer. */
#define V4L2_PIX_FMT_YUYV  v4l2_fourcc('Y', 'U', 'Y', 'V') /* 4:2:2, Y0 U Y1 V */
#define V4L2_PIX_FMT_NV12  v4l2_fourcc('N', 'V', '1', '2') /* 4:2:0, Y plane, then UV */
#define V4L2_PIX_FMT_MJPEG v4l2_fourcc('M', 'J', 'P', 'G') /* Motion-JPEG */

/* enum v4l2_buf_type: the one this kernel serves. */
#define V4L2_BUF_TYPE_VIDEO_CAPTURE 1

/* enum v4l2_memory. */
#define V4L2_MEMORY_MMAP    1
#define V4L2_MEMORY_USERPTR 2
#define V4L2_MEMORY_OVERLAY 3
#define V4L2_MEMORY_DMABUF  4

/* enum v4l2_field. */
#define V4L2_FIELD_ANY  0
#define V4L2_FIELD_NONE 1

/* enum v4l2_colorspace, enum v4l2_ycbcr_encoding, enum v4l2_quantization
 * and enum v4l2_xfer_func: the defaults and the two a camera reports. */
#define V4L2_COLORSPACE_DEFAULT      0
#define V4L2_COLORSPACE_REC709       3
#define V4L2_COLORSPACE_JPEG         7
#define V4L2_COLORSPACE_SRGB         8
#define V4L2_YCBCR_ENC_DEFAULT       0
#define V4L2_YCBCR_ENC_601           1
#define V4L2_QUANTIZATION_DEFAULT    0
#define V4L2_QUANTIZATION_FULL_RANGE 1
#define V4L2_QUANTIZATION_LIM_RANGE  2
#define V4L2_XFER_FUNC_DEFAULT       0
#define V4L2_XFER_FUNC_SRGB          2

/* enum v4l2_priority. */
#define V4L2_PRIORITY_UNSET       0
#define V4L2_PRIORITY_BACKGROUND  1
#define V4L2_PRIORITY_INTERACTIVE 2
#define V4L2_PRIORITY_RECORD      3
#define V4L2_PRIORITY_DEFAULT     V4L2_PRIORITY_INTERACTIVE

/** A fraction, a frame interval in seconds among others. */
struct v4l2_fract {
    uint32_t numerator;
    uint32_t denominator;
};

/* ------------------------------------------------------------------------
 * VIDIOC_QUERYCAP
 */

struct v4l2_capability {
    uint8_t driver[16];    /* the driver's name, as "uvcvideo" */
    uint8_t card[32];      /* the device's */
    uint8_t bus_info[32];  /* where it is, as "usb-0000:00:14.0-1" */
    uint32_t version;      /* the kernel's, KERNEL_VERSION's encoding */
    uint32_t capabilities; /* the device's and the other nodes' of its driver */
    uint32_t device_caps;  /* this node's */
    uint32_t reserved[3];
};

#define V4L2_CAP_VIDEO_CAPTURE  0x00000001u
#define V4L2_CAP_EXT_PIX_FORMAT 0x00200000u
#define V4L2_CAP_META_CAPTURE   0x00800000u
#define V4L2_CAP_READWRITE      0x01000000u
#define V4L2_CAP_STREAMING      0x04000000u
#define V4L2_CAP_IO_MC          0x20000000u
#define V4L2_CAP_DEVICE_CAPS    0x80000000u

/* ------------------------------------------------------------------------
 * Formats: VIDIOC_ENUM_FMT, G_FMT, S_FMT and TRY_FMT
 */

struct v4l2_pix_format {
    uint32_t width;
    uint32_t height;
    uint32_t pixelformat;  /* a `V4L2_PIX_FMT_` code */
    uint32_t field;        /* a `V4L2_FIELD_` value */
    uint32_t bytesperline; /* 0 for a compressed format */
    uint32_t sizeimage;    /* the most bytes a frame takes */
    uint32_t colorspace;
    uint32_t priv; /* V4L2_PIX_FMT_PRIV_MAGIC when the fields below are valid */
    uint32_t flags;
    uint32_t ycbcr_enc; /* a union with hsv_enc in Linux's */
    uint32_t quantization;
    uint32_t xfer_func;
};

#define V4L2_PIX_FMT_PRIV_MAGIC 0xfeedcafeu

/*
 * The union of Linux's v4l2_format holds a v4l2_window, which has pointers,
 * so the union is aligned to a pointer and starts at 8 on x86-64; `align`
 * stands for them.
 */
struct v4l2_format {
    uint32_t type; /* a `V4L2_BUF_TYPE_` value */
    union {
        struct v4l2_pix_format pix;
        uint8_t raw_data[200];
        void *align;
    } fmt;
};

struct v4l2_fmtdesc {
    uint32_t index; /* from zero */
    uint32_t type;
    uint32_t flags;
    uint8_t description[32];
    uint32_t pixelformat;
    uint32_t mbus_code;
    uint32_t reserved[3];
};

#define V4L2_FMT_FLAG_COMPRESSED 0x0001u

/* ------------------------------------------------------------------------
 * VIDIOC_ENUM_FRAMESIZES and ENUM_FRAMEINTERVALS
 */

#define V4L2_FRMSIZE_TYPE_DISCRETE   1
#define V4L2_FRMSIZE_TYPE_CONTINUOUS 2
#define V4L2_FRMSIZE_TYPE_STEPWISE   3

struct v4l2_frmsize_discrete {
    uint32_t width;
    uint32_t height;
};

struct v4l2_frmsize_stepwise {
    uint32_t min_width;
    uint32_t max_width;
    uint32_t step_width;
    uint32_t min_height;
    uint32_t max_height;
    uint32_t step_height;
};

struct v4l2_frmsizeenum {
    uint32_t index;
    uint32_t pixel_format;
    uint32_t type; /* a `V4L2_FRMSIZE_TYPE_` value */
    union {
        struct v4l2_frmsize_discrete discrete;
        struct v4l2_frmsize_stepwise stepwise;
    } u;
    uint32_t reserved[2];
};

#define V4L2_FRMIVAL_TYPE_DISCRETE   1
#define V4L2_FRMIVAL_TYPE_CONTINUOUS 2
#define V4L2_FRMIVAL_TYPE_STEPWISE   3

struct v4l2_frmival_stepwise {
    struct v4l2_fract min;
    struct v4l2_fract max;
    struct v4l2_fract step;
};

struct v4l2_frmivalenum {
    uint32_t index;
    uint32_t pixel_format;
    uint32_t width;
    uint32_t height;
    uint32_t type; /* a `V4L2_FRMIVAL_TYPE_` value */
    union {
        struct v4l2_fract discrete;
        struct v4l2_frmival_stepwise stepwise;
    } u;
    uint32_t reserved[2];
};

/* ------------------------------------------------------------------------
 * Stream parameters: VIDIOC_G_PARM and S_PARM
 */

struct v4l2_captureparm {
    uint32_t capability; /* `V4L2_CAP_TIMEPERFRAME` when the rate can be set */
    uint32_t capturemode;
    struct v4l2_fract timeperframe; /* the frame interval */
    uint32_t extendedmode;
    uint32_t readbuffers;
    uint32_t reserved[4];
};

#define V4L2_CAP_TIMEPERFRAME 0x1000u

struct v4l2_streamparm {
    uint32_t type;
    union {
        struct v4l2_captureparm capture;
        uint8_t raw_data[200];
    } parm;
};

/* ------------------------------------------------------------------------
 * Inputs: VIDIOC_ENUMINPUT, G_INPUT and S_INPUT
 */

#define V4L2_INPUT_TYPE_CAMERA 2

struct v4l2_input {
    uint32_t index;
    uint8_t name[32];
    uint32_t type; /* `V4L2_INPUT_TYPE_CAMERA` */
    uint32_t audioset;
    uint32_t tuner;
    uint64_t std;
    uint32_t status;
    uint32_t capabilities;
    uint32_t reserved[3];
};

/* ------------------------------------------------------------------------
 * Controls: VIDIOC_QUERYCTRL, QUERY_EXT_CTRL, QUERYMENU, G_CTRL, S_CTRL,
 * G_EXT_CTRLS, S_EXT_CTRLS and TRY_EXT_CTRLS
 */

#define V4L2_CTRL_CLASS_USER        0x00980000u
#define V4L2_CTRL_CLASS_CAMERA      0x009a0000u
#define V4L2_CTRL_ID_MASK           0x0fffffffu
#define V4L2_CTRL_ID2CLASS(id)      ((id) & 0x0fff0000u)
#define V4L2_CTRL_ID2WHICH(id)      ((id) & 0x0fff0000u)
#define V4L2_CTRL_WHICH_CUR_VAL     0u
#define V4L2_CTRL_WHICH_DEF_VAL     0x0f000000u
#define V4L2_CTRL_WHICH_REQUEST_VAL 0x0f010000u

/* The controls a camera has, of those UVC maps. */
#define V4L2_CID_BASE                      (V4L2_CTRL_CLASS_USER | 0x900u)
#define V4L2_CID_BRIGHTNESS                (V4L2_CID_BASE + 0)
#define V4L2_CID_CONTRAST                  (V4L2_CID_BASE + 1)
#define V4L2_CID_SATURATION                (V4L2_CID_BASE + 2)
#define V4L2_CID_HUE                       (V4L2_CID_BASE + 3)
#define V4L2_CID_AUTO_WHITE_BALANCE        (V4L2_CID_BASE + 12)
#define V4L2_CID_GAMMA                     (V4L2_CID_BASE + 16)
#define V4L2_CID_AUTOGAIN                  (V4L2_CID_BASE + 18)
#define V4L2_CID_GAIN                      (V4L2_CID_BASE + 19)
#define V4L2_CID_POWER_LINE_FREQUENCY      (V4L2_CID_BASE + 24)
#define V4L2_CID_WHITE_BALANCE_TEMPERATURE (V4L2_CID_BASE + 26)
#define V4L2_CID_SHARPNESS                 (V4L2_CID_BASE + 27)
#define V4L2_CID_BACKLIGHT_COMPENSATION    (V4L2_CID_BASE + 28)
#define V4L2_CID_CAMERA_CLASS_BASE         (V4L2_CTRL_CLASS_CAMERA | 0x900u)
#define V4L2_CID_EXPOSURE_AUTO             (V4L2_CID_CAMERA_CLASS_BASE + 1)
#define V4L2_CID_EXPOSURE_ABSOLUTE         (V4L2_CID_CAMERA_CLASS_BASE + 2)
#define V4L2_CID_EXPOSURE_AUTO_PRIORITY    (V4L2_CID_CAMERA_CLASS_BASE + 3)

/* The menus of V4L2_CID_EXPOSURE_AUTO and V4L2_CID_POWER_LINE_FREQUENCY. */
#define V4L2_EXPOSURE_AUTO                     0
#define V4L2_EXPOSURE_MANUAL                   1
#define V4L2_EXPOSURE_SHUTTER_PRIORITY         2
#define V4L2_EXPOSURE_APERTURE_PRIORITY        3
#define V4L2_CID_POWER_LINE_FREQUENCY_DISABLED 0
#define V4L2_CID_POWER_LINE_FREQUENCY_50HZ     1
#define V4L2_CID_POWER_LINE_FREQUENCY_60HZ     2
#define V4L2_CID_POWER_LINE_FREQUENCY_AUTO     3

/* enum v4l2_ctrl_type. */
#define V4L2_CTRL_TYPE_INTEGER      1
#define V4L2_CTRL_TYPE_BOOLEAN      2
#define V4L2_CTRL_TYPE_MENU         3
#define V4L2_CTRL_TYPE_BUTTON       4
#define V4L2_CTRL_TYPE_INTEGER64    5
#define V4L2_CTRL_TYPE_CTRL_CLASS   6
#define V4L2_CTRL_TYPE_STRING       7
#define V4L2_CTRL_TYPE_BITMASK      8
#define V4L2_CTRL_TYPE_INTEGER_MENU 9

#define V4L2_CTRL_FLAG_DISABLED      0x0001u
#define V4L2_CTRL_FLAG_GRABBED       0x0002u
#define V4L2_CTRL_FLAG_READ_ONLY     0x0004u
#define V4L2_CTRL_FLAG_UPDATE        0x0008u
#define V4L2_CTRL_FLAG_INACTIVE      0x0010u
#define V4L2_CTRL_FLAG_SLIDER        0x0020u
#define V4L2_CTRL_FLAG_WRITE_ONLY    0x0040u
#define V4L2_CTRL_FLAG_VOLATILE      0x0080u
#define V4L2_CTRL_FLAG_NEXT_CTRL     0x80000000u
#define V4L2_CTRL_FLAG_NEXT_COMPOUND 0x40000000u

struct v4l2_queryctrl {
    uint32_t id; /* with `V4L2_CTRL_FLAG_NEXT_CTRL`: the next control after it */
    uint32_t type;
    uint8_t name[32];
    int32_t minimum;
    int32_t maximum;
    int32_t step;
    int32_t default_value;
    uint32_t flags;
    uint32_t reserved[2];
};

struct v4l2_query_ext_ctrl {
    uint32_t id;
    uint32_t type;
    char name[32];
    int64_t minimum;
    int64_t maximum;
    uint64_t step;
    int64_t default_value;
    uint32_t flags;
    uint32_t elem_size;
    uint32_t elems;
    uint32_t nr_of_dims;
    uint32_t dims[4];
    uint32_t reserved[32];
};

/* Packed, as Linux's: its 64-bit member would otherwise pad it to 48 bytes
 * on x86-64. */
struct v4l2_querymenu {
    uint32_t id;
    uint32_t index;
    union {
        uint8_t name[32]; /* a menu's item */
        int64_t value;    /* an integer menu's */
    } u;
    uint32_t reserved;
} __attribute__((packed));

struct v4l2_control {
    uint32_t id;
    int32_t value;
};

/* Packed, as Linux's: 20 bytes on both ABIs. */
struct v4l2_ext_control {
    uint32_t id;
    uint32_t size; /* the payload's bytes, for a control that has one */
    uint32_t reserved2[1];
    union {
        int32_t value;
        int64_t value64;
        char __user *string;
        uint8_t __user *p_u8;
        uint16_t __user *p_u16;
        uint32_t __user *p_u32;
        void __user *ptr;
    } u;
} __attribute__((packed));

struct v4l2_ext_controls {
    uint32_t which; /* a `V4L2_CTRL_WHICH_` value, or a control class */
    uint32_t count;
    uint32_t error_idx;
    int32_t request_fd;
    uint32_t reserved[1];
    struct v4l2_ext_control __user *controls;
};

/* ------------------------------------------------------------------------
 * Buffers: VIDIOC_REQBUFS, CREATE_BUFS, QUERYBUF, QBUF, DQBUF and EXPBUF
 */

struct v4l2_requestbuffers {
    uint32_t count; /* asked for; set to what was given */
    uint32_t type;
    uint32_t memory;
    uint32_t capabilities; /* `V4L2_BUF_CAP_` bits, set by the call */
    uint8_t flags;
    uint8_t reserved[3];
};

#define V4L2_BUF_CAP_SUPPORTS_MMAP            0x00000001u
#define V4L2_BUF_CAP_SUPPORTS_USERPTR         0x00000002u
#define V4L2_BUF_CAP_SUPPORTS_DMABUF          0x00000004u
#define V4L2_BUF_CAP_SUPPORTS_REQUESTS        0x00000008u
#define V4L2_BUF_CAP_SUPPORTS_ORPHANED_BUFS   0x00000010u
#define V4L2_BUF_CAP_SUPPORTS_MAX_NUM_BUFFERS 0x00000080u

struct v4l2_create_buffers {
    uint32_t index; /* set to the first buffer's */
    uint32_t count;
    uint32_t memory;
    struct v4l2_format format;
    uint32_t capabilities;
    uint32_t flags;
    uint32_t max_num_buffers;
    uint32_t reserved[5];
};

struct v4l2_timecode {
    uint32_t type;
    uint32_t flags;
    uint8_t frames;
    uint8_t seconds;
    uint8_t minutes;
    uint8_t hours;
    uint8_t userbits[4];
};

/*
 * The timestamp as a program built with a 64-bit time_t lays it out, which
 * is every program on x86-64 and on i686 every program musl 1.2 builds:
 * Linux's __kernel_v4l2_timeval. On i686 its members are 4-aligned, so it
 * starts at 20 and the structure is 76 bytes; on x86-64 at 24, and 88.
 */
struct v4l2_timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

struct v4l2_plane;

struct v4l2_buffer {
    uint32_t index;
    uint32_t type;
    uint32_t bytesused;
    uint32_t flags; /* `V4L2_BUF_FLAG_` bits */
    uint32_t field;
    struct v4l2_timeval timestamp; /* CLOCK_MONOTONIC */
    struct v4l2_timecode timecode;
    uint32_t sequence; /* the frame's count since STREAMON, gaps for drops */
    uint32_t memory;
    union {
        uint32_t offset; /* MMAP: what mmap takes to map the buffer */
        uintptr_t userptr;
        struct v4l2_plane __user *planes;
        int32_t fd;
    } m;
    uint32_t length; /* the buffer's bytes */
    uint32_t reserved2;
    union {
        int32_t request_fd;
        uint32_t reserved;
    } r;
};

#if !defined(__x86_64__)
/*
 * The buffer as a program built with a 32-bit time_t lays it out, 68 bytes:
 * Linux's v4l2_buffer_time32, whose ioctls i686 serves beside the 64-bit
 * ones, as Linux does on a 32-bit kernel.
 */
struct v4l2_buffer_time32 {
    uint32_t index;
    uint32_t type;
    uint32_t bytesused;
    uint32_t flags;
    uint32_t field;
    int32_t tv_sec;
    int32_t tv_usec;
    struct v4l2_timecode timecode;
    uint32_t sequence;
    uint32_t memory;
    union {
        uint32_t offset;
        uintptr_t userptr;
        struct v4l2_plane __user *planes;
        int32_t fd;
    } m;
    uint32_t length;
    uint32_t reserved2;
    union {
        int32_t request_fd;
        uint32_t reserved;
    } r;
};
#endif

#define V4L2_BUF_FLAG_MAPPED              0x00000001u
#define V4L2_BUF_FLAG_QUEUED              0x00000002u
#define V4L2_BUF_FLAG_DONE                0x00000004u
#define V4L2_BUF_FLAG_KEYFRAME            0x00000008u
#define V4L2_BUF_FLAG_ERROR               0x00000040u
#define V4L2_BUF_FLAG_TIMESTAMP_MASK      0x0000e000u
#define V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC 0x00002000u
#define V4L2_BUF_FLAG_TSTAMP_SRC_MASK     0x00070000u
#define V4L2_BUF_FLAG_TSTAMP_SRC_EOF      0x00000000u
#define V4L2_BUF_FLAG_TSTAMP_SRC_SOE      0x00010000u
#define V4L2_BUF_FLAG_LAST                0x00100000u

struct v4l2_exportbuffer {
    uint32_t type;
    uint32_t index;
    uint32_t plane;
    uint32_t flags; /* O_CLOEXEC and the access mode, as open(2) takes them */
    int32_t fd;     /* set to the DMA-BUF's descriptor */
    uint32_t reserved[11];
};

/* ------------------------------------------------------------------------
 * The ioctl numbers
 */

#define VIDIOC_QUERYCAP            UAPI_IOR('V', 0, struct v4l2_capability)
#define VIDIOC_ENUM_FMT            UAPI_IOWR('V', 2, struct v4l2_fmtdesc)
#define VIDIOC_G_FMT               UAPI_IOWR('V', 4, struct v4l2_format)
#define VIDIOC_S_FMT               UAPI_IOWR('V', 5, struct v4l2_format)
#define VIDIOC_REQBUFS             UAPI_IOWR('V', 8, struct v4l2_requestbuffers)
#define VIDIOC_QUERYBUF            UAPI_IOWR('V', 9, struct v4l2_buffer)
#define VIDIOC_QBUF                UAPI_IOWR('V', 15, struct v4l2_buffer)
#define VIDIOC_EXPBUF              UAPI_IOWR('V', 16, struct v4l2_exportbuffer)
#define VIDIOC_DQBUF               UAPI_IOWR('V', 17, struct v4l2_buffer)
#define VIDIOC_STREAMON            UAPI_IOW('V', 18, int)
#define VIDIOC_STREAMOFF           UAPI_IOW('V', 19, int)
#define VIDIOC_G_PARM              UAPI_IOWR('V', 21, struct v4l2_streamparm)
#define VIDIOC_S_PARM              UAPI_IOWR('V', 22, struct v4l2_streamparm)
#define VIDIOC_ENUMINPUT           UAPI_IOWR('V', 26, struct v4l2_input)
#define VIDIOC_G_CTRL              UAPI_IOWR('V', 27, struct v4l2_control)
#define VIDIOC_S_CTRL              UAPI_IOWR('V', 28, struct v4l2_control)
#define VIDIOC_QUERYCTRL           UAPI_IOWR('V', 36, struct v4l2_queryctrl)
#define VIDIOC_QUERYMENU           UAPI_IOWR('V', 37, struct v4l2_querymenu)
#define VIDIOC_G_INPUT             UAPI_IOR('V', 38, int)
#define VIDIOC_S_INPUT             UAPI_IOWR('V', 39, int)
#define VIDIOC_TRY_FMT             UAPI_IOWR('V', 64, struct v4l2_format)
#define VIDIOC_G_PRIORITY          UAPI_IOR('V', 67, uint32_t)
#define VIDIOC_S_PRIORITY          UAPI_IOW('V', 68, uint32_t)
#define VIDIOC_G_EXT_CTRLS         UAPI_IOWR('V', 71, struct v4l2_ext_controls)
#define VIDIOC_S_EXT_CTRLS         UAPI_IOWR('V', 72, struct v4l2_ext_controls)
#define VIDIOC_TRY_EXT_CTRLS       UAPI_IOWR('V', 73, struct v4l2_ext_controls)
#define VIDIOC_ENUM_FRAMESIZES     UAPI_IOWR('V', 74, struct v4l2_frmsizeenum)
#define VIDIOC_ENUM_FRAMEINTERVALS UAPI_IOWR('V', 75, struct v4l2_frmivalenum)
#define VIDIOC_CREATE_BUFS         UAPI_IOWR('V', 92, struct v4l2_create_buffers)
#define VIDIOC_QUERY_EXT_CTRL      UAPI_IOWR('V', 103, struct v4l2_query_ext_ctrl)

#if !defined(__x86_64__)
#define VIDIOC_QUERYBUF_TIME32 UAPI_IOWR('V', 9, struct v4l2_buffer_time32)
#define VIDIOC_QBUF_TIME32     UAPI_IOWR('V', 15, struct v4l2_buffer_time32)
#define VIDIOC_DQBUF_TIME32    UAPI_IOWR('V', 17, struct v4l2_buffer_time32)
#endif

#endif
