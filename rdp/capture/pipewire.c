/* Capture a desktop from an authorized PipeWire video node. */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <linux/dma-buf.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <drm_fourcc.h>

#include "capture.h"
#include "damage.h"

#define CURSOR_SIDE 256u
#define MAX_SIDE    8192u

extern const struct rdp_capture_ops rdp_capture_pipewire;

struct pipewire_capture {
    struct rdp_capture base;
    struct pw_main_loop *main;
    struct pw_loop *loop;
    struct spa_source *wake;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_stream *stream;
    struct spa_hook core_hook;
    struct spa_hook stream_hook;
    struct spa_video_info_raw format;
    struct pw_buffer *latest;
    struct pw_buffer *lent;
    struct rdp_frame pending;
    struct rdp_damage damage;
    struct rdp_cursor cursor;
    uint32_t cursor_pixels[CURSOR_SIDE * CURSOR_SIDE];
    uint8_t *reference;
    size_t reference_size;
    uint32_t last_width, last_height, last_format;
    uint64_t serial;
    int have_cursor;
    int cursor_changed;
    int dmabuf;
    int failed;
    int requested;
    int busy;
    int ready;
    int fresh;
    int resize;
    int fence;
};

/** Read the local monotonic clock when the producer has no time stamp. */
static uint64_t monotonic_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + ts.tv_nsec;
}

/** Wake the poller without running any stream work in the event handler. */
static void on_wake(void *data, uint64_t count)
{
    (void)data;
    (void)count;
}

/** Keep the old cursor when the buffer carries no update. */
static void update_cursor(struct pipewire_capture *p, const struct spa_buffer *buf)
{
    const struct spa_meta *meta = spa_buffer_find_meta(buf, SPA_META_Cursor);
    const struct spa_meta_cursor *cur;
    struct rdp_cursor *c = &p->cursor;
    const struct spa_meta_bitmap *bitmap;
    const uint8_t *pixels;
    uint32_t x, y, w, h;
    int visible, red, green, blue, alpha;

    if (!meta || meta->size < sizeof(*cur))
        return;
    cur = meta->data;
    if (!spa_meta_cursor_is_valid(cur))
        return;
    visible = cur->position.x >= 0 && cur->position.y >= 0 &&
                  (uint32_t)cur->position.x < p->format.size.width &&
                  (uint32_t)cur->position.y < p->format.size.height;

    if (!p->have_cursor || c->visible != visible || c->x != cur->position.x ||
        c->y != cur->position.y)
        p->cursor_changed = 1;
    p->have_cursor = 1;
    c->visible = visible;
    c->x = cur->position.x;
    c->y = cur->position.y;
    if (!cur->bitmap_offset || cur->bitmap_offset % _Alignof(struct spa_meta_bitmap) ||
        cur->bitmap_offset < sizeof(*cur) || cur->bitmap_offset > meta->size - sizeof(*bitmap))
        return;
    bitmap = SPA_MEMBER(cur, cur->bitmap_offset, const struct spa_meta_bitmap);
    w = bitmap->size.width;
    h = bitmap->size.height;
    switch (bitmap->format) {
    case SPA_VIDEO_FORMAT_BGRA:
    case SPA_VIDEO_FORMAT_RGBA:
        red = bitmap->format == SPA_VIDEO_FORMAT_BGRA ? 2 : 0;
        green = 1;
        blue = 2 - red;
        alpha = 3;
        break;
    case SPA_VIDEO_FORMAT_ARGB:
    case SPA_VIDEO_FORMAT_ABGR:
        red = bitmap->format == SPA_VIDEO_FORMAT_ARGB ? 1 : 3;
        green = 2;
        blue = 4 - red;
        alpha = 0;
        break;
    default:
        return;
    }
    if (w == 0 || h == 0 || w > CURSOR_SIDE || h > CURSOR_SIDE ||
        bitmap->stride < (int32_t)(w * 4) || bitmap->offset < sizeof(*bitmap) ||
        (uint64_t)cur->bitmap_offset + bitmap->offset + (uint64_t)bitmap->stride * (h - 1) + w * 4 >
            meta->size)
        return;
    pixels = SPA_MEMBER(bitmap, bitmap->offset, const uint8_t);
    for (y = 0; y < h; y++) {
        const uint8_t *row = pixels + (size_t)y * bitmap->stride;

        for (x = 0; x < w; x++, row += 4) {
            p->cursor_pixels[y * w + x] =
                (uint32_t)row[alpha] << 24 | (uint32_t)row[red] << 16 |
                (uint32_t)row[green] << 8 | row[blue];
        }
    }
    c->argb = p->cursor_pixels;
    c->width = w;
    c->height = h;
    c->hot_x = (uint32_t)cur->hotspot.x < w ? (uint32_t)cur->hotspot.x : 0;
    c->hot_y = (uint32_t)cur->hotspot.y < h ? (uint32_t)cur->hotspot.y : 0;
    c->serial++;
    p->cursor_changed = 1;
}

/** Describe one complete RGB buffer, validating its layout before use. */
static int get_picture(const struct pipewire_capture *p, const struct spa_buffer *buf,
                       struct rdp_frame *f)
{
    const struct spa_meta_header *header;
    const struct spa_data *d;

    memset(f, 0, sizeof(*f));
    f->memfd = f->fence_fd = -1;
    f->width = p->format.size.width;
    f->height = p->format.size.height;
    f->format = p->format.format == SPA_VIDEO_FORMAT_BGRx ? RDP_FORMAT_XRGB8888 : RDP_FORMAT_XBGR8888;
    if (!f->width || !f->height || buf->n_datas != 1)
        return 0;
    header = spa_buffer_find_meta_data(buf, SPA_META_Header, sizeof(*header));
    if (header && (header->flags & (SPA_META_HEADER_FLAG_CORRUPTED | SPA_META_HEADER_FLAG_GAP)))
        return 0;
    f->time_ns = header && header->pts > 0 ? (uint64_t)header->pts : monotonic_ns();
    d = buf->datas;
    if (d->type == SPA_DATA_DmaBuf && p->dmabuf) {
        if (d->fd < 0 || d->fd > INT32_MAX || !d->chunk || !d->chunk->size ||
            d->chunk->stride <= 0 || (uint64_t)d->chunk->offset + d->mapoffset > UINT32_MAX ||
            (d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED))
            return 0;
        f->kind = RDP_FRAME_DMABUF;
        f->modifier = p->format.modifier;
        f->nplanes = 1;
        f->plane[0].fd = (int)d->fd;
        f->plane[0].offset = d->chunk->offset + d->mapoffset;
        f->plane[0].pitch = d->chunk->stride;
        return 1;
    }
    if (!d->data || !d->chunk ||
        (d->type != SPA_DATA_MemFd && d->type != SPA_DATA_MemPtr) ||
        d->chunk->stride < (int32_t)(f->width * 4) || d->chunk->offset > d->maxsize ||
        d->chunk->size > d->maxsize - d->chunk->offset ||
        (uint64_t)d->chunk->stride * (f->height - 1) + f->width * 4 > d->chunk->size ||
        (d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED))
        return 0;
    f->kind = RDP_FRAME_MEMORY;
    f->data = SPA_MEMBER(d->data, d->chunk->offset, const uint8_t);
    f->stride = d->chunk->stride;
    return 1;
}

/**
 * Retain the newest complete picture. PipeWire keeps the buffer unavailable
 * to its producer until it is queued again. Drain cursor-only buffers too.
 */
static void on_process(void *data)
{
    struct pipewire_capture *p = data;
    struct pw_buffer *b;

    while ((b = pw_stream_dequeue_buffer(p->stream))) {
        struct rdp_frame picture;

        update_cursor(p, b->buffer);
        if (get_picture(p, b->buffer, &picture)) {
            if (p->latest && p->latest != p->lent)
                pw_stream_queue_buffer(p->stream, p->latest);
            p->latest = b;
            p->pending = picture;
            p->fresh = 1;
        } else {
            pw_stream_queue_buffer(p->stream, b);
        }
    }
}

/** Forget a pending buffer invalidated by stream reconfiguration. */
static void on_remove_buffer(void *data, struct pw_buffer *buffer)
{
    struct pipewire_capture *p = data;

    if (p->latest == buffer) {
        p->latest = NULL;
        p->ready = 0;
    }
    if (p->lent == buffer)
        p->lent = NULL;
}

/** Request complete buffers and separate cursor metadata for the new format. */
static void on_format(void *data, uint32_t id, const struct spa_pod *param)
{
    struct pipewire_capture *p = data;
    uint8_t storage[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
    const struct spa_pod *params[3];
    int types;

    if (id != SPA_PARAM_Format)
        return;
    p->ready = 0;
    if (p->latest && p->latest != p->lent)
        pw_stream_queue_buffer(p->stream, p->latest);
    p->latest = NULL;
    memset(&p->format, 0, sizeof(p->format));
    if (!param)
        return;
    if (spa_format_video_raw_parse(param, &p->format) < 0 ||
        (p->format.format != SPA_VIDEO_FORMAT_BGRx && p->format.format != SPA_VIDEO_FORMAT_RGBx) ||
        p->format.size.width > MAX_SIDE || p->format.size.height > MAX_SIDE) {
        p->failed = EPROTO;
        return;
    }
    p->dmabuf = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_modifier) != NULL;
    types = p->dmabuf ? 1 << SPA_DATA_DmaBuf : (1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr);
    params[0] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
                                           SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(6, 2, 8),
                                           SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(types));
    params[1] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
                                           SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
                                           SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));
    params[2] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
                                           SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor),
                                           SPA_PARAM_META_size, SPA_POD_CHOICE_RANGE_Int(
                                               sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) +
                                                   64 * 64 * 4,
                                               sizeof(struct spa_meta_cursor),
                                               sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) +
                                                   CURSOR_SIDE * CURSOR_SIDE * 4));
    pw_stream_update_params(p->stream, params, 3);
}

/** Remember a disconnected or failed stream. */
static void on_state(void *data, enum pw_stream_state old, enum pw_stream_state state,
                     const char *error)
{
    struct pipewire_capture *p = data;

    (void)error;
    if (state == PW_STREAM_STATE_ERROR ||
        (state == PW_STREAM_STATE_UNCONNECTED && old != PW_STREAM_STATE_UNCONNECTED))
        p->failed = EPIPE;
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_state,
    .param_changed = on_format,
    .remove_buffer = on_remove_buffer,
    .process = on_process,
};

/** Remember fatal errors on the PipeWire connection. */
static void on_error(void *data, uint32_t id, int seq, int error, const char *message)
{
    struct pipewire_capture *p = data;

    (void)seq;
    (void)message;
    if (id == PW_ID_CORE && error < 0)
        p->failed = -error;
}

static const struct pw_core_events core_events = {
    PW_VERSION_CORE_EVENTS,
    .error = on_error,
};

/** Free the stream and its private loop, including a partially opened one. */
static void capture_close(struct rdp_capture *cap)
{
    struct pipewire_capture *p = (struct pipewire_capture *)cap;

    if (p->stream)
        pw_stream_destroy(p->stream);
    if (p->core)
        pw_core_disconnect(p->core);
    if (p->context)
        pw_context_destroy(p->context);
    if (p->main)
        pw_main_loop_destroy(p->main);
    if (p->fence >= 0)
        close(p->fence);
    free(p->reference);
    free(p);
}

/** Offer a raw RGB format in memory, or in a particular DMA-BUF layout. */
static struct spa_pod *offer(struct spa_pod_builder *b, uint32_t format, uint64_t modifier)
{
    struct spa_rectangle size = SPA_RECTANGLE(1366, 768);
    struct spa_rectangle min = SPA_RECTANGLE(1, 1);
    struct spa_rectangle max = SPA_RECTANGLE(MAX_SIDE, MAX_SIDE);
    struct spa_fraction def_rate = SPA_FRACTION(60, 1);
    struct spa_fraction min_rate = SPA_FRACTION(0, 1);
    struct spa_fraction max_rate = SPA_FRACTION(240, 1);
    struct spa_pod_frame obj;

    spa_pod_builder_push_object(b, &obj, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
                        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                        SPA_FORMAT_VIDEO_format, SPA_POD_Id(format), SPA_FORMAT_VIDEO_size,
                        SPA_POD_CHOICE_RANGE_Rectangle(&size, &min, &max),
                        SPA_FORMAT_VIDEO_framerate,
                        SPA_POD_CHOICE_RANGE_Fraction(&def_rate, &min_rate, &max_rate), 0);
    if (modifier != DRM_FORMAT_MOD_INVALID) {
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
        spa_pod_builder_long(b, (int64_t)modifier);
    }
    return spa_pod_builder_pop(b, &obj);
}

/** Read NODE[@FD][,linear|,y-tiled]. FD belongs to the caller. */
static int capture_open(const char *arg, struct rdp_capture **out)
{
    struct pipewire_capture *p;
    const struct spa_pod *params[4];
    uint8_t storage[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
    uint64_t modifier = DRM_FORMAT_MOD_INVALID;
    unsigned long node;
    long fd = -1;
    char *end;
    unsigned n = 0;
    int rc = -ENOMEM;

    if (!arg || *arg < '0' || *arg > '9')
        return -EINVAL;
    node = strtoul(arg, &end, 10);
    if (node >= PW_ID_ANY)
        return -EINVAL;
    if (*end == '@') {
        const char *start = end + 1;

        fd = strtol(start, &end, 10);
        if (end == start || fd < 0 || fd > INT32_MAX)
            return -EINVAL;
    }
    if (strcmp(end, ",linear") == 0)
        modifier = DRM_FORMAT_MOD_LINEAR;
    else if (strcmp(end, ",y-tiled") == 0)
        modifier = I915_FORMAT_MOD_Y_TILED;
    else if (*end)
        return -EINVAL;

    pw_init(NULL, NULL);
    p = calloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    p->base.ops = &rdp_capture_pipewire;
    p->fence = -1;
    p->main = pw_main_loop_new(NULL);
    if (!p->main)
        goto fail;
    p->loop = pw_main_loop_get_loop(p->main);
    p->wake = pw_loop_add_event(p->loop, on_wake, p);
    p->context = pw_context_new(p->loop, NULL, 0);
    if (!p->wake || !p->context)
        goto fail;
    if (fd >= 0) {
        int dupfd = fcntl((int)fd, F_DUPFD_CLOEXEC, 3);

        if (dupfd < 0) {
            rc = -errno;
            goto fail;
        }
        p->core = pw_context_connect_fd(p->context, dupfd, NULL, 0);
    } else {
        p->core = pw_context_connect(p->context, NULL, 0);
    }
    rc = -ECONNREFUSED;
    if (!p->core)
        goto fail;
    pw_core_add_listener(p->core, &p->core_hook, &core_events, p);
    p->stream = pw_stream_new(p->core, "rdp-desktop",
                              pw_properties_new(PW_KEY_MEDIA_TYPE, "Video",
                                                PW_KEY_MEDIA_CATEGORY, "Capture",
                                                PW_KEY_MEDIA_ROLE, "Screen", NULL));
    if (!p->stream)
        goto fail;
    pw_stream_add_listener(p->stream, &p->stream_hook, &stream_events, p);
    if (modifier != DRM_FORMAT_MOD_INVALID) {
        params[n++] = offer(&b, SPA_VIDEO_FORMAT_BGRx, modifier);
        params[n++] = offer(&b, SPA_VIDEO_FORMAT_RGBx, modifier);
    }
    params[n++] = offer(&b, SPA_VIDEO_FORMAT_BGRx, DRM_FORMAT_MOD_INVALID);
    params[n++] = offer(&b, SPA_VIDEO_FORMAT_RGBx, DRM_FORMAT_MOD_INVALID);
    rc = pw_stream_connect(p->stream, PW_DIRECTION_INPUT, (uint32_t)node,
                           PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, params, n);
    if (rc < 0)
        goto fail;
    *out = &p->base;
    return 0;

fail:
    capture_close(&p->base);
    return rc;
}

/** Return the poll descriptor of the private PipeWire loop. */
static int capture_fd(struct rdp_capture *cap)
{
    return pw_loop_get_fd(((struct pipewire_capture *)cap)->loop);
}

/** Run pending callbacks and prepare a changed picture on request. */
static int capture_dispatch(struct rdp_capture *cap)
{
    struct pipewire_capture *p = (struct pipewire_capture *)cap;
    struct rdp_frame *f = &p->pending;
    int rc, resized;

    /* Keep the stream buffers alive for the duration of a DMA-BUF loan. */
    if (p->lent)
        return 0;
    pw_loop_enter(p->loop);
    rc = pw_loop_iterate(p->loop, 0);
    pw_loop_leave(p->loop);
    if (rc < 0 && rc != -EINTR)
        return rc;
    if (p->failed)
        return -p->failed;
    p->ready = 0;
    if (p->requested && !p->busy && p->latest && (p->fresh || p->damage.full || p->damage.n)) {
        resized = p->last_width != f->width || p->last_height != f->height;
        if (resized || p->last_format != f->format || f->kind == RDP_FRAME_DMABUF || !p->reference)
            rdp_damage_full(&p->damage);
        else if (p->fresh)
            rdp_damage_compare(&p->damage, f, p->reference, f->width * 4);
        p->resize |= resized && p->serial != 0;
        p->ready = p->damage.full || p->damage.n;
        p->fresh = 0;
    }
    return (p->ready ? RDP_CAPTURE_FRAME : 0) | (p->cursor_changed ? RDP_CAPTURE_CURSOR : 0);
}

/** Record a request and wake dispatch even when the desktop is idle. */
static int capture_request(struct rdp_capture *cap, int full)
{
    struct pipewire_capture *p = (struct pipewire_capture *)cap;

    p->requested = 1;
    if (full || !p->serial)
        rdp_damage_full(&p->damage);
    return pw_loop_signal_event(p->loop, p->wake);
}

/** Export the producer's write fence when the DMA-BUF exporter supports it. */
static int export_fence(int fd)
{
    struct dma_buf_export_sync_file sync = {.flags = DMA_BUF_SYNC_READ, .fd = -1};

    if (ioctl(fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &sync) == 0)
        return sync.fd;
    return -1;
}

/** Lend a stable snapshot, or the DMA-BUF still held by the consumer. */
static int capture_acquire(struct rdp_capture *cap, struct rdp_frame *frame)
{
    struct pipewire_capture *p = (struct pipewire_capture *)cap;
    struct rdp_frame f = p->pending;
    uint32_t y;

    if (!p->ready || p->busy)
        return -EAGAIN;
    if (f.kind == RDP_FRAME_MEMORY) {
        size_t size = (size_t)f.width * 4 * f.height;

        if (size != p->reference_size) {
            uint8_t *pixels = realloc(p->reference, size);

            if (!pixels)
                return -ENOMEM;
            p->reference = pixels;
            p->reference_size = size;
        }
        for (y = 0; y < f.height; y++)
            memcpy(p->reference + (size_t)y * f.width * 4, f.data + (size_t)y * f.stride, f.width * 4);
        f.data = p->reference;
        f.stride = f.width * 4;
    } else {
        p->lent = p->latest;
        p->fence = export_fence(f.plane[0].fd);
        f.fence_fd = p->fence;
        free(p->reference);
        p->reference = NULL;
        p->reference_size = 0;
    }
    f.seq = ++p->serial;
    p->last_width = f.width;
    p->last_height = f.height;
    p->last_format = f.format;
    if (p->resize)
        f.flags |= RDP_FRAME_RESIZE;
    rdp_damage_set_frame(&p->damage, &f);
    memset(&p->damage, 0, sizeof(p->damage));
    p->resize = p->requested = p->ready = 0;
    p->busy = 1;
    *frame = f;
    return 0;
}

/** End the loan, carrying damage and resize over if the frame was unsent. */
static void capture_release(struct rdp_capture *cap, struct rdp_frame *frame, int sent)
{
    struct pipewire_capture *p = (struct pipewire_capture *)cap;
    int i;

    if (!p->busy)
        return;
    if (p->fence >= 0)
        close(p->fence);
    p->fence = -1;
    p->lent = NULL;
    p->busy = 0;
    if (!sent) {
        if (frame->flags & RDP_FRAME_FULL)
            rdp_damage_full(&p->damage);
        for (i = 0; i < frame->ndamage; i++)
            rdp_damage_add(&p->damage, frame->damage[i], frame->width, frame->height);
        p->resize |= (frame->flags & RDP_FRAME_RESIZE) != 0;
    }
    if (p->requested)
        pw_loop_signal_event(p->loop, p->wake);
}

/** Report the cursor state. The image stays owned by the capture source. */
static int capture_cursor(struct rdp_capture *cap, struct rdp_cursor *cursor)
{
    struct pipewire_capture *p = (struct pipewire_capture *)cap;

    if (!p->have_cursor)
        return -ENOENT;
    *cursor = p->cursor;
    p->cursor_changed = 0;
    return 0;
}

const struct rdp_capture_ops rdp_capture_pipewire = {
    .name = "pipewire",
    .open = capture_open,
    .get_fd = capture_fd,
    .dispatch = capture_dispatch,
    .request = capture_request,
    .acquire = capture_acquire,
    .release = capture_release,
    .cursor = capture_cursor,
    .close = capture_close,
};
