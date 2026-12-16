/* Track changes and compare a captured desktop with its reference picture. */

#ifndef RDP_DAMAGE_H
#define RDP_DAMAGE_H

#include "capture.h"

struct rdp_damage {
    int full;
    int n;
    struct rdp_rect rect[RDP_CAPTURE_MAX_RECTS];
};

/** Add the part of a rectangle inside a picture. */
void rdp_damage_add(struct rdp_damage *d, struct rdp_rect r, uint32_t width, uint32_t height);

/** Include all changes in src, which refer to the same picture size. */
void rdp_damage_merge(struct rdp_damage *d, const struct rdp_damage *src);

/** Mark every pixel changed. */
void rdp_damage_full(struct rdp_damage *d);

/**
 * Compare the desktop with its previous picture in the same 32-bit format.
 * Ignore padding bytes and the fourth byte of each opaque RGB pixel.
 * Add each changed block to d, which may already hold reported damage.
 */
void rdp_damage_compare(struct rdp_damage *d, const struct rdp_frame *frame,
                        const uint8_t *reference, uint32_t stride);

/** Copy the damage to a frame of the same size. */
void rdp_damage_set_frame(const struct rdp_damage *d, struct rdp_frame *frame);

#endif
