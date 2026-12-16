/* Pack opaque RGB desktop pixels into NV12 for the H.264 encoders. */

#ifndef RDP_CONVERT_H
#define RDP_CONVERT_H

#include "damage.h"

/** One writable NV12 image, whose Y and UV planes have separate strides. */
struct rdp_nv12 {
    uint8_t *y;
    uint8_t *uv;
    unsigned y_stride;
    unsigned uv_stride;
};

/** Expand visible damage to complete chroma samples and include edge padding. */
void rdp_nv12_damage(struct rdp_damage *damage, const struct rdp_frame *frame,
                     unsigned width, unsigned height);

/** Update the NV12 views within the even rectangle, including padded edges. */
void rdp_pack_nv12_rect(const struct rdp_frame *frame, enum rdp_codec codec, unsigned width,
                        const struct rdp_nv12 *main, const struct rdp_nv12 *aux,
                        const struct rdp_rect *rect);

/**
 * Convert RGB to limited-range BT.709. The output extends the right and
 * bottom edges to width and height. Both are even; for AVC444 both are
 * multiples of 16, and for AVC444v2 the width is a multiple of 32, as
 * capture.h says. aux is required for either AVC444 variant.
 */
void rdp_pack_nv12(const struct rdp_frame *frame, enum rdp_codec codec, unsigned width,
                   unsigned height, const struct rdp_nv12 *main, const struct rdp_nv12 *aux);

#endif
