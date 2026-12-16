/* Render a desktop into the exported planes of an encoder surface. */

#ifndef RDP_VA_EGL_H
#define RDP_VA_EGL_H

#include <va/va.h>

#include "capture.h"

struct rdp_egl;

/** Open a dedicated EGL context on the VA render node. */
struct rdp_egl *rdp_egl_open(const char *node);

/**
 * Render one or two NV12 views of src into VA surfaces of width by height.
 * Returns after the GPU completes the writes to the surfaces.
 */
int rdp_egl_convert(struct rdp_egl *egl, const struct rdp_frame *src, VADisplay display,
                    const VASurfaceID *dst, enum rdp_codec codec, unsigned width, unsigned height);

/** Read a tiled surface as packed RGBA, four bytes per pixel. */
int rdp_egl_read(struct rdp_egl *egl, const struct rdp_frame *src, uint8_t *pixels);

/** Free the EGL context and its resources. */
void rdp_egl_close(struct rdp_egl *egl);

#endif
