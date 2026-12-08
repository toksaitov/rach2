/*
 * uvc.h: the USB Video Class driver, which drives a UVC 1.0, 1.1 or 1.5
 * camera as a V4L2 capture device, and the class's numbers, from the USB
 * Device Class Definition for Video Devices.
 *
 * The driver is a USB class driver (`../usb/core.h`): it takes a function
 * of class 14, subclass 1, with its interface association, parses its
 * VideoControl and VideoStreaming descriptors, offers the uncompressed
 * (YUYV, NV12) and MJPEG formats with their frame sizes and intervals, runs
 * probe and commit, chooses the alternate setting with the least bandwidth
 * that carries the committed payload, and assembles frames from the payload
 * headers, isochronous or bulk. A frame with the error bit, or one that
 * overflows its buffer, is discarded and counted in the interface's sysfs
 * attribute `uvc_discarded`; the sequence advances at each frame boundary
 * the camera sends, so a discard shows as a gap. Its controls are
 * brightness, contrast, saturation, gain, white balance and exposure where
 * the camera has them. Its `gone` calls `v4l2_disconnect`, and its `detach`
 * frees the transfers and calls `v4l2_put`.
 */
#ifndef _MEDIA_UVC_H_
#define _MEDIA_UVC_H_

#include "../usb/core.h"

/* The driver, which `usb_class_drivers` names; its name is Linux's. */
extern const struct usb_class_driver uvc_class_driver;

/* The interface class and subclasses, and the association's subclass. */
#define UVC_CC_VIDEO                      0x0e
#define UVC_SC_VIDEOCONTROL               0x01
#define UVC_SC_VIDEOSTREAMING             0x02
#define UVC_SC_VIDEO_INTERFACE_COLLECTION 0x03

/* The class-specific descriptor types. */
#define UVC_CS_INTERFACE 0x24
#define UVC_CS_ENDPOINT  0x25

/* The VideoControl interface's descriptor subtypes. */
#define UVC_VC_HEADER          0x01
#define UVC_VC_INPUT_TERMINAL  0x02
#define UVC_VC_OUTPUT_TERMINAL 0x03
#define UVC_VC_SELECTOR_UNIT   0x04
#define UVC_VC_PROCESSING_UNIT 0x05
#define UVC_VC_EXTENSION_UNIT  0x06
#define UVC_VC_ENCODING_UNIT   0x07

/* The VideoStreaming interface's descriptor subtypes. */
#define UVC_VS_INPUT_HEADER        0x01
#define UVC_VS_STILL_IMAGE_FRAME   0x03
#define UVC_VS_FORMAT_UNCOMPRESSED 0x04
#define UVC_VS_FRAME_UNCOMPRESSED  0x05
#define UVC_VS_FORMAT_MJPEG        0x06
#define UVC_VS_FRAME_MJPEG         0x07
#define UVC_VS_COLORFORMAT         0x0d
#define UVC_VS_FORMAT_FRAME_BASED  0x10
#define UVC_VS_FRAME_FRAME_BASED   0x11

/* The terminal types a camera has. */
#define UVC_TT_STREAMING 0x0101
#define UVC_ITT_CAMERA   0x0201

/* The class-specific requests, in a setup packet's bRequest. */
#define UVC_SET_CUR  0x01
#define UVC_GET_CUR  0x81
#define UVC_GET_MIN  0x82
#define UVC_GET_MAX  0x83
#define UVC_GET_RES  0x84
#define UVC_GET_LEN  0x85
#define UVC_GET_INFO 0x86
#define UVC_GET_DEF  0x87

/* The VideoStreaming interface's controls. */
#define UVC_VS_PROBE_CONTROL  0x01
#define UVC_VS_COMMIT_CONTROL 0x02

/* The camera terminal's controls the driver maps, and the auto-exposure
 * modes, one bit each, of UVC_CT_AE_MODE_CONTROL. */
#define UVC_CT_AE_MODE_CONTROL                0x02
#define UVC_CT_AE_PRIORITY_CONTROL            0x03
#define UVC_CT_EXPOSURE_TIME_ABSOLUTE_CONTROL 0x04
#define UVC_AE_MODE_MANUAL                    0x01
#define UVC_AE_MODE_AUTO                      0x02
#define UVC_AE_MODE_SHUTTER_PRIORITY          0x04
#define UVC_AE_MODE_APERTURE_PRIORITY         0x08

/* The processing unit's controls the driver maps. */
#define UVC_PU_BACKLIGHT_COMPENSATION_CONTROL         0x01
#define UVC_PU_BRIGHTNESS_CONTROL                     0x02
#define UVC_PU_CONTRAST_CONTROL                       0x03
#define UVC_PU_GAIN_CONTROL                           0x04
#define UVC_PU_POWER_LINE_FREQUENCY_CONTROL           0x05
#define UVC_PU_HUE_CONTROL                            0x06
#define UVC_PU_SATURATION_CONTROL                     0x07
#define UVC_PU_SHARPNESS_CONTROL                      0x08
#define UVC_PU_GAMMA_CONTROL                          0x09
#define UVC_PU_WHITE_BALANCE_TEMPERATURE_CONTROL      0x0a
#define UVC_PU_WHITE_BALANCE_TEMPERATURE_AUTO_CONTROL 0x0b

/*
 * The probe and commit control, little-endian, by byte offset: 26 bytes
 * in UVC 1.0, 34 in 1.1 and 48 in 1.5, the version the VideoControl
 * header's bcdUVC gives.
 */
#define UVC_PROBE_SIZE_10           26
#define UVC_PROBE_SIZE_11           34
#define UVC_PROBE_SIZE_15           48
#define UVC_PROBE_HINT              0  /* 2 bytes: bmHint */
#define UVC_PROBE_FORMAT_INDEX      2  /* 1 byte */
#define UVC_PROBE_FRAME_INDEX       3  /* 1 byte */
#define UVC_PROBE_FRAME_INTERVAL    4  /* 4 bytes, in 100 ns */
#define UVC_PROBE_KEY_FRAME_RATE    8  /* 2 bytes */
#define UVC_PROBE_P_FRAME_RATE      10 /* 2 bytes */
#define UVC_PROBE_COMP_QUALITY      12 /* 2 bytes */
#define UVC_PROBE_COMP_WINDOW_SIZE  14 /* 2 bytes */
#define UVC_PROBE_DELAY             16 /* 2 bytes, in ms */
#define UVC_PROBE_MAX_FRAME_SIZE    18 /* 4 bytes: dwMaxVideoFrameSize */
#define UVC_PROBE_MAX_PAYLOAD       22 /* 4 bytes: dwMaxPayloadTransferSize */
#define UVC_PROBE_CLOCK_FREQUENCY   26 /* 4 bytes, 1.1 on */
#define UVC_PROBE_FRAMING_INFO      30 /* 1 byte, 1.1 on */
#define UVC_PROBE_PREFERRED_VERSION 31 /* 1 byte, 1.1 on */
#define UVC_PROBE_MIN_VERSION       32 /* 1 byte, 1.1 on */
#define UVC_PROBE_MAX_VERSION       33 /* 1 byte, 1.1 on */

/* The bits of a payload header's second byte, bmHeaderInfo. Its first
 * byte, bHeaderLength, counts itself. */
#define UVC_STREAM_FID 0x01 /* the frame identifier, which toggles at each frame */
#define UVC_STREAM_EOF 0x02 /* the payload ends a frame */
#define UVC_STREAM_PTS 0x04 /* a presentation time follows, 4 bytes */
#define UVC_STREAM_SCR 0x08 /* a source clock follows, 6 bytes */
#define UVC_STREAM_RES 0x10
#define UVC_STREAM_STI 0x20 /* a still image */
#define UVC_STREAM_ERR 0x40 /* the frame has an error */
#define UVC_STREAM_EOH 0x80 /* the header ends here */

/* The uncompressed formats' GUIDs, as their format descriptors carry
 * them: the fourcc, then the common tail. */
#define UVC_GUID_YUY2 \
    {'Y', 'U', 'Y', '2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
#define UVC_GUID_NV12 \
    {'N', 'V', '1', '2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}

#endif
