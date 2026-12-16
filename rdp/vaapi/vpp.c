/* Import one XRGB8888 plane through legacy DRM PRIME and use VA video processing. */

#include <errno.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>

#include "vpp.h"

/** Open a context with no persistent source or destination surfaces. */
int rdp_vpp_open(struct rdp_vpp *v, VADisplay display, unsigned width, unsigned height)
{
    v->display = display;
    v->config = v->context = VA_INVALID_ID;
    if (vaCreateConfig(display, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &v->config) ||
        vaCreateContext(display, v->config, width, height, VA_PROGRESSIVE, NULL, 0, &v->context)) {
        rdp_vpp_close(v);
        return -ENOTSUP;
    }
    return 0;
}

/** Check the layout legacy PRIME and i965 can describe and import. */
static int import_rgb(VADisplay display, const struct rdp_frame *f, VASurfaceID *surface)
{
    VASurfaceAttribExternalBuffers ext = {0};
    VASurfaceAttrib attrs[3] = {0};
    uintptr_t fd;
    off_t length;

    if (f->nplanes != 1 || f->plane[0].fd < 0 || f->plane[0].pitch < f->width * 4 ||
        f->format != RDP_FORMAT_XRGB8888 ||
        (f->modifier != DRM_FORMAT_MOD_LINEAR && f->modifier != I915_FORMAT_MOD_Y_TILED))
        return -ENOTSUP;
    fd = (uintptr_t)f->plane[0].fd;
    length = lseek(f->plane[0].fd, 0, SEEK_END);
    if (length < 0 || (uint64_t)length > UINT32_MAX ||
        (uint64_t)f->plane[0].offset + (uint64_t)f->plane[0].pitch * f->height > (uint64_t)length)
        return -EINVAL;
    ext.pixel_format = VA_FOURCC_BGRX;
    ext.width = f->width;
    ext.height = f->height;
    ext.data_size = (uint32_t)length;
    ext.num_planes = 1;
    ext.pitches[0] = f->plane[0].pitch;
    ext.offsets[0] = f->plane[0].offset;
    ext.buffers = &fd;
    ext.num_buffers = 1;
    if (f->modifier == I915_FORMAT_MOD_Y_TILED)
        ext.flags = VA_SURFACE_EXTBUF_DESC_ENABLE_TILING;
    attrs[0].type = VASurfaceAttribMemoryType;
    attrs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[0].value.type = VAGenericValueTypeInteger;
    attrs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;
    attrs[1].type = VASurfaceAttribExternalBufferDescriptor;
    attrs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[1].value.type = VAGenericValueTypePointer;
    attrs[1].value.value.p = &ext;
    attrs[2].type = VASurfaceAttribPixelFormat;
    attrs[2].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[2].value.type = VAGenericValueTypeInteger;
    attrs[2].value.value.i = ext.pixel_format;
    return vaCreateSurfaces(display, VA_RT_FORMAT_RGB32, f->width, f->height, surface, 1, attrs, 3)
               ? -ENOTSUP
               : 0;
}

/** Submit the RGB to NV12 operation and drain it before returning the source. */
int rdp_vpp_convert(struct rdp_vpp *v, const struct rdp_frame *f, VASurfaceID dst)
{
    VARectangle rect = {0, 0, f->width, f->height};
    VAProcPipelineParameterBuffer params = {0};
    VASurfaceID src;
    VABufferID buf = VA_INVALID_ID;
    int rc;

    rc = import_rgb(v->display, f, &src);
    if (rc)
        return rc;
    params.surface = src;
    params.surface_region = &rect;
    params.output_region = &rect;
    params.output_color_standard = VAProcColorStandardBT709;
    params.surface_color_standard = VAProcColorStandardNone;
    params.output_background_color = 0xff000000;
    params.filter_flags = VA_FRAME_PICTURE;
    rc = -EIO;
    if (!vaCreateBuffer(v->display, v->context, VAProcPipelineParameterBufferType,
                        sizeof(params), 1, &params, &buf) &&
        !vaBeginPicture(v->display, v->context, dst)) {
        VAStatus render = vaRenderPicture(v->display, v->context, &buf, 1);
        VAStatus end = vaEndPicture(v->display, v->context);

        if (!render && !end && !vaSyncSurface(v->display, dst))
            rc = 0;
    }
    if (buf != VA_INVALID_ID)
        vaDestroyBuffer(v->display, buf);
    vaDestroySurfaces(v->display, &src, 1);
    return rc;
}

/** Close the processing context and its configuration. */
void rdp_vpp_close(struct rdp_vpp *v)
{
    if (v->context != VA_INVALID_ID)
        vaDestroyContext(v->display, v->context);
    if (v->config != VA_INVALID_ID)
        vaDestroyConfig(v->display, v->config);
    v->context = v->config = VA_INVALID_ID;
}
