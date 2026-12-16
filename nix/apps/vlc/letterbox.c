/* Display VLC pictures in a window-sized Wayland shared-memory buffer. */

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <vlc_common.h>
#include <vlc_fs.h>
#include <vlc_plugin.h>
#include <vlc_vout_display.h>
#include <wayland-client.h>

#include "registry.h"

struct frame {
    struct wl_buffer *buffer;
    uint8_t *pixels;
    unsigned width;
    unsigned height;
    bool busy; /* The compositor owns the pixels until wl_buffer.release. */
};

struct output {
    struct wl_event_queue *queue;
    struct wl_shm *shm;
    struct frame frames[2];
};

/** Release a buffer for use by the next picture. */
static void release_frame(void *data, struct wl_buffer *buffer)
{
    struct frame *frame = data;

    (void)buffer;
    frame->busy = false;
}

static const struct wl_buffer_listener frame_listener = { release_frame };

/** Drop the buffer and its local mapping, including on a disconnected display. */
static void free_frame(struct frame *frame)
{
    if (frame->buffer == NULL)
        return;
    wl_buffer_destroy(frame->buffer);
    munmap(frame->pixels, (size_t)frame->width * frame->height * 4);
    *frame = (struct frame){0};
}

/** Allocate storage for one display buffer, or reuse its matching mapping. */
static bool size_frame(struct frame *frame, struct wl_shm *shm,
                       unsigned width, unsigned height)
{
    if (width == 0 || height == 0 || width > INT32_MAX / 4 / height)
        return false;
    if (frame->buffer != NULL && frame->width == width && frame->height == height)
        return true;

    free_frame(frame);
    const size_t length = (size_t)width * height * 4;
    int fd = vlc_memfd();
    if (fd == -1)
        return false;
    void *pixels = MAP_FAILED;
    if (ftruncate(fd, length) == 0)
        pixels = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    struct wl_shm_pool *pool = pixels != MAP_FAILED ? wl_shm_create_pool(shm, fd, length) : NULL;
    vlc_close(fd);

    if (pool != NULL) {
        frame->buffer = wl_shm_pool_create_buffer(pool, 0, width, height,
                                                 width * 4, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
    }
    if (frame->buffer == NULL) {
        if (pixels != MAP_FAILED)
            munmap(pixels, length);
        return false;
    }

    frame->pixels = pixels;
    frame->width = width;
    frame->height = height;
    wl_buffer_add_listener(frame->buffer, &frame_listener, frame);
    return true;
}

/** Copy visible pixels at VLC's placement, clipping zoomed video at the window. */
static void draw_frame(struct frame *frame, const picture_t *pic,
                       const vout_display_place_t *place)
{
    const int64_t left = __MAX(0, place->x);
    const int64_t top = __MAX(0, place->y);
    const int64_t right = __MIN(frame->width, (int64_t)place->x + place->width);
    const int64_t bottom = __MIN(frame->height, (int64_t)place->y + place->height);
    const size_t stride = (size_t)frame->width * 4;

    if (right <= left || bottom <= top) {
        memset(frame->pixels, 0, stride * frame->height);
        return;
    }

    const size_t src_stride = pic->p[0].i_pitch;
    const uint8_t *src = pic->p[0].p_pixels
                         + (top - place->y + pic->format.i_y_offset) * src_stride
                         + (left - place->x + pic->format.i_x_offset) * 4;
    const size_t prefix = left * 4;
    const size_t picture = (right - left) * 4;
    const size_t suffix = stride - prefix - picture;
    uint8_t *row = frame->pixels + top * stride;

    memset(frame->pixels, 0, top * stride);
    for (int64_t y = top; y < bottom; ++y) {
        memset(row, 0, prefix);
        memcpy(row + prefix, src + (y - top) * src_stride, picture);
        memset(row + prefix + picture, 0, suffix);
        row += stride;
    }
    memset(row, 0, (frame->height - bottom) * stride);
}

/** Request a packed picture already scaled and rotated by VLC's converter. */
static int reset_pictures(vout_display_t *vd, video_format_t *fmt)
{
    video_format_TransformTo(fmt, ORIENT_NORMAL);
    fmt->i_chroma = VLC_CODEC_BGRX;
    fmt->i_width = fmt->i_visible_width = vd->place->width;
    fmt->i_height = fmt->i_visible_height = vd->place->height;
    fmt->i_x_offset = fmt->i_y_offset = 0;
    return VLC_SUCCESS;
}

/** Rebuild the picture converter when the fitted picture changes size. */
static int placement_changed(vout_display_t *vd, const vout_display_place_t *place)
{
    return place->width == vd->fmt->i_visible_width &&
           place->height == vd->fmt->i_visible_height ? VLC_SUCCESS : VLC_EGENERIC;
}

/** Paint the next picture when a buffer is available and commit it. */
static void display(vout_display_t *vd, picture_t *pic)
{
    struct output *out = vd->sys;
    const vlc_window_t *window = vd->cfg->window;

    for (size_t i = 0; i < ARRAY_SIZE(out->frames); ++i) {
        struct frame *frame = &out->frames[i];
        if (frame->busy)
            continue;
        if (!size_frame(frame, out->shm, vd->cfg->display.width, vd->cfg->display.height))
            break;
        draw_frame(frame, pic, vd->place);
        frame->busy = true;
        wl_surface_attach(window->handle.wl, frame->buffer, 0, 0);
        wl_surface_damage(window->handle.wl, 0, 0, INT32_MAX, INT32_MAX);
        wl_surface_commit(window->handle.wl);
        break;
    }
    wl_display_roundtrip_queue(window->display.wl, out->queue);
}

/** Unmap the video and destroy the output's buffers, leaving the window to VLC. */
static void close_output(vout_display_t *vd)
{
    struct output *out = vd->sys;
    const vlc_window_t *window = vd->cfg->window;

    wl_surface_attach(window->handle.wl, NULL, 0, 0);
    wl_surface_commit(window->handle.wl);
    for (size_t i = 0; i < ARRAY_SIZE(out->frames); ++i)
        free_frame(&out->frames[i]);
    wl_shm_destroy(out->shm);
    wl_display_flush(window->display.wl);
    wl_event_queue_destroy(out->queue);
    free(out);
}

static const struct vlc_display_operations operations = {
    .close = close_output,
    .display = display,
    .reset_pictures = reset_pictures,
    .video_place_changed = placement_changed,
};

/** Open a software video output on a Wayland window with shared memory. */
static int open_output(vout_display_t *vd, video_format_t *fmt, vlc_video_context *context)
{
    (void)context;
    const vlc_window_t *window = vd->cfg->window;
    if (window->type != VLC_WINDOW_TYPE_WAYLAND)
        return VLC_EGENERIC;

    struct output *out = calloc(1, sizeof(*out));
    if (out == NULL)
        return VLC_ENOMEM;
    out->queue = wl_display_create_queue(window->display.wl);
    if (out->queue != NULL) {
        struct vlc_wl_registry *registry = vlc_wl_registry_get(window->display.wl, out->queue);
        if (registry != NULL) {
            out->shm = vlc_wl_shm_get(registry);
            vlc_wl_registry_destroy(registry);
        }
    }
    if (out->shm == NULL) {
        if (out->queue != NULL)
            wl_event_queue_destroy(out->queue);
        free(out);
        return VLC_EGENERIC;
    }

    vd->sys = out;
    vd->ops = &operations;
    return reset_pictures(vd, fmt);
}

vlc_module_begin()
    set_shortname("Rach2 Wayland SHM")
    set_description("Wayland shared-memory video output with black borders")
    set_subcategory(SUBCAT_VIDEO_VOUT)
    set_callback_display(open_output, 0)
vlc_module_end()
