/* camfix.h: hold a UVC camera at one format and a constant frame rate for
 * the mouse-hub step's readers, on Rach2 and on Linux alike: MJPG 1280x720
 * at 30 frames a second, the exposure kept from lengthening the frame. */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>

/* V4L2's structures and calls as Linux's videodev2.h lays them out. */
struct fix_pix {
    uint32_t width, height, pixelformat, field, bytesperline, sizeimage, colorspace, priv, flags,
        ycbcr_enc, quantization, xfer_func;
};
struct fix_format {
    uint32_t type;
    union {
        struct fix_pix pix;
        uint8_t raw[200];
        void *align;
    } fmt;
};
struct fix_parm {
    uint32_t type;
    union {
        struct {
            uint32_t capability, capturemode, numerator, denominator, extendedmode, readbuffers,
                reserved[4];
        } capture;
        uint8_t raw[200];
    } parm;
};
struct fix_control {
    uint32_t id;
    int32_t value;
};
#define FIX_S_FMT                  _IOWR('V', 5, struct fix_format)
#define FIX_G_PARM                 _IOWR('V', 21, struct fix_parm)
#define FIX_S_PARM                 _IOWR('V', 22, struct fix_parm)
#define FIX_S_CTRL                 _IOWR('V', 28, struct fix_control)
#define FIX_CAPTURE                1u
#define FIX_FIELD_NONE             1u
#define FIX_MJPG                   0x47504a4du /* 'MJPG' */
#define FIX_EXPOSURE_AUTO          0x009a0901u
#define FIX_EXPOSURE_ABSOLUTE      0x009a0902u
#define FIX_EXPOSURE_AUTO_PRIORITY 0x009a0903u
#define FIX_EXPOSURE_MANUAL        1
#define FIX_EXPOSURE_100US         300 /* 30 ms, inside a frame of 33.3 ms */

/** Set control `id` of the camera on `fd` to `value`; 0 or -errno. */
static int fix_control(int fd, uint32_t id, int32_t value)
{
    struct fix_control c;

    c.id = id;
    c.value = value;
    return ioctl(fd, FIX_S_CTRL, &c) == 0 ? 0 : -errno;
}

/**
 * Ask the camera on `fd`, before it streams, for MJPG 1280x720 at 30 frames
 * a second, and stop its exposure from slowing the frames in a dark room:
 * Exposure, Dynamic Framerate off, or where the camera refuses that, a
 * manual exposure of 30 ms. A UVC camera with the first on lengthens its
 * frames as the light falls, which gave 16.5 frames a second instead of
 * 29.8 at one boot of the xHCI thread's step. Writes what the camera took
 * into `what`; returns 0 when it took the format and the rate, -1 when it
 * did not, and the stream then runs as the camera chose.
 */
static int camfix(int fd, char *what, size_t size)
{
    struct fix_format f;
    struct fix_parm p;
    const char *exposure = "exposure dynamic framerate off";
    int fmt_rc, parm_rc, rc;

    memset(&f, 0, sizeof(f));
    f.type = FIX_CAPTURE;
    f.fmt.pix.width = 1280;
    f.fmt.pix.height = 720;
    f.fmt.pix.pixelformat = FIX_MJPG;
    f.fmt.pix.field = FIX_FIELD_NONE;
    fmt_rc = ioctl(fd, FIX_S_FMT, &f) == 0 ? 0 : -errno;
    memset(&p, 0, sizeof(p));
    p.type = FIX_CAPTURE;
    p.parm.capture.numerator = 1;
    p.parm.capture.denominator = 30;
    parm_rc = ioctl(fd, FIX_S_PARM, &p) == 0 ? 0 : -errno;
    if (parm_rc == 0) {
        memset(&p, 0, sizeof(p));
        p.type = FIX_CAPTURE;
        parm_rc = ioctl(fd, FIX_G_PARM, &p) == 0 ? 0 : -errno;
    }
    rc = fix_control(fd, FIX_EXPOSURE_AUTO_PRIORITY, 0);
    if (rc != 0) {
        exposure = "exposure manual 30 ms";
        rc = fix_control(fd, FIX_EXPOSURE_AUTO, FIX_EXPOSURE_MANUAL);
        if (rc == 0) {
            rc = fix_control(fd, FIX_EXPOSURE_ABSOLUTE, FIX_EXPOSURE_100US);
        }
        if (rc != 0) {
            exposure = "exposure as the camera chose";
        }
    }
    snprintf(what, size, "format %.4s %ux%u (%d), interval %u/%u s (%d), %s (%d)",
             (const char *)&f.fmt.pix.pixelformat, f.fmt.pix.width, f.fmt.pix.height, fmt_rc,
             p.parm.capture.numerator, p.parm.capture.denominator, parm_rc, exposure, rc);
    return fmt_rc == 0 && parm_rc == 0 && f.fmt.pix.pixelformat == FIX_MJPG &&
                   f.fmt.pix.width == 1280 && f.fmt.pix.height == 720 &&
                   p.parm.capture.numerator * 30u == p.parm.capture.denominator
               ? 0
               : -1;
}
