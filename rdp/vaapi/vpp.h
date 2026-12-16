/* Convert a legacy DRM PRIME RGB buffer into a VA-API NV12 surface. */

#ifndef RDP_VPP_H
#define RDP_VPP_H

#include <va/va.h>

#include "capture.h"

struct rdp_vpp {
    VADisplay display;
    VAConfigID config;
    VAContextID context;
};

/** Make a video processing context for surfaces of width by height. */
int rdp_vpp_open(struct rdp_vpp *vpp, VADisplay display, unsigned width, unsigned height);

/** Convert one completed XRGB8888 DMA-BUF into dst, holding the input until done. */
int rdp_vpp_convert(struct rdp_vpp *vpp, const struct rdp_frame *frame, VASurfaceID dst);

/** Free the video processing context. */
void rdp_vpp_close(struct rdp_vpp *vpp);

#endif
