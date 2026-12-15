/* Encode desktop pictures as one H.264 stream, with one or two views per picture. */

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <linux/dma-buf.h>

#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/opt.h>

#include "convert.h"
#include "egl.h"
#include "encoder.h"
#include "vpp.h"

#define MAX_SIDE 8192

extern const struct rdp_encoder_ops rdp_encoder_va_prime;
extern const struct rdp_encoder_ops rdp_encoder_va_egl;
extern const struct rdp_encoder_ops rdp_encoder_va_upload;
extern const struct rdp_encoder_ops rdp_encoder_software;

enum path { SOFTWARE, UPLOAD, PRIME, EXPORT };

struct h264 {
    struct rdp_encoder base;
    struct rdp_encoder_config config;
    enum path path;
    unsigned width, height, views;
    int reset;
    int64_t pts;
    AVCodecContext *codec;
    AVBufferRef *device;
    AVBufferRef *surfaces;
    AVFrame *cpu[2];
    AVFrame *gpu[2];
    AVPacket *packet[2];
    VADisplay display;
    struct rdp_vpp vpp;
    struct rdp_egl *egl;
    uint8_t *readback;
    struct rdp_encode_time time;
};

/** Read the clock used by capture timestamps. */
static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + ts.tv_nsec;
}

/** Convert a libav error into an errno used by the capture interface. */
static int encode_error(int av)
{
    if (av == AVERROR(ENOMEM))
        return -ENOMEM;
    if (av == AVERROR(EINVAL))
        return -EINVAL;
    return -EIO;
}

/** Free the bitstreams, conversion state and codec. */
static void encoder_close(struct rdp_encoder *enc)
{
    struct h264 *h = (struct h264 *)enc;
    unsigned i;

    avcodec_free_context(&h->codec);
    for (i = 0; i < h->views; i++) {
        av_frame_free(&h->cpu[i]);
        av_frame_free(&h->gpu[i]);
        av_packet_free(&h->packet[i]);
    }
    if (h->path == PRIME && h->vpp.display)
        rdp_vpp_close(&h->vpp);
    rdp_egl_close(h->egl);
    free(h->readback);
    av_buffer_unref(&h->surfaces);
    av_buffer_unref(&h->device);
    free(h);
}

/** Read the render node shared by VA and EGL. */
static const char *render_node(void)
{
    const char *node = getenv("RDP_RENDER_NODE");

    return node && *node ? node : "/dev/dri/renderD128";
}

/** Open the render node and a pool of NV12 hardware frames. */
static int open_device(struct h264 *h)
{
    const char *node = render_node();
    AVHWFramesContext *frames;

    if (av_hwdevice_ctx_create(&h->device, AV_HWDEVICE_TYPE_VAAPI, node, NULL, 0) < 0)
        return -ENOTSUP;
    h->display = ((AVVAAPIDeviceContext *)((AVHWDeviceContext *)h->device->data)->hwctx)->display;
    h->surfaces = av_hwframe_ctx_alloc(h->device);
    if (!h->surfaces)
        return -ENOMEM;
    frames = (AVHWFramesContext *)h->surfaces->data;
    frames->format = AV_PIX_FMT_VAAPI;
    frames->sw_format = AV_PIX_FMT_NV12;
    frames->width = h->width;
    frames->height = h->height;
    if (av_hwframe_ctx_init(h->surfaces) < 0)
        return -ENOTSUP;
    if (h->path == PRIME)
        return rdp_vpp_open(&h->vpp, h->display, h->width, h->height);
    if (h->path == EXPORT && !(h->egl = rdp_egl_open(node)))
        return -ENOTSUP;
    return 0;
}

/** Configure the same non-reordering H.264 encoder for both views. */
static int open_codec(struct h264 *h)
{
    const struct rdp_encoder_config *c = &h->config;
    const AVCodec *codec = avcodec_find_encoder_by_name(h->path == SOFTWARE ? "libx264" : "h264_vaapi");
    AVCodecContext *ctx;
    unsigned rate = c->fps * h->views;
    int rc;

    if (!codec)
        return -ENOTSUP;
    ctx = avcodec_alloc_context3(codec);
    if (!ctx)
        return -ENOMEM;
    ctx->pix_fmt = h->path == SOFTWARE ? AV_PIX_FMT_NV12 : AV_PIX_FMT_VAAPI;
    ctx->width = h->width;
    ctx->height = h->height;
    ctx->time_base = (AVRational){1, rate};
    ctx->framerate = (AVRational){rate, 1};
    ctx->color_range = AVCOL_RANGE_MPEG;
    ctx->colorspace = AVCOL_SPC_BT709;
    ctx->color_primaries = AVCOL_PRI_BT709;
    ctx->color_trc = AVCOL_TRC_BT709;
    ctx->max_b_frames = 0;
    ctx->gop_size = INT_MAX;
    ctx->refs = 1;
    ctx->bit_rate = c->bitrate;
    ctx->thread_count = 1;
    if (c->bitrate) {
        ctx->rc_max_rate = c->bitrate;
        ctx->rc_buffer_size = c->bitrate / 2;
    }
    av_opt_set_int(ctx->priv_data, "forced-idr", 1, 0);
    if (h->path == SOFTWARE) {
        av_opt_set(ctx->priv_data, "preset", "ultrafast", 0);
        av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
        av_opt_set_int(ctx->priv_data, "sc_threshold", 0, 0);
        if (!c->bitrate)
            av_opt_set_int(ctx->priv_data, "qp", c->qp, 0);
    } else {
        ctx->hw_frames_ctx = av_buffer_ref(h->surfaces);
        if (!ctx->hw_frames_ctx) {
            avcodec_free_context(&ctx);
            return -ENOMEM;
        }
        av_opt_set_int(ctx->priv_data, "async_depth", 1, 0);
        av_opt_set(ctx->priv_data, "rc_mode", c->bitrate ? "CBR" : "CQP", 0);
        if (!c->bitrate)
            av_opt_set_int(ctx->priv_data, "qp", c->qp, 0);
    }
    rc = avcodec_open2(ctx, codec, NULL);
    if (rc < 0) {
        avcodec_free_context(&ctx);
        return rc == AVERROR(ENOMEM) ? -ENOMEM : -ENOTSUP;
    }
    avcodec_free_context(&h->codec);
    h->codec = ctx;
    h->pts = 0;
    h->reset = 0;
    return 0;
}

/** Allocate per-view buffers once. The encode path owns at most two inputs. */
static int make_views(struct h264 *h)
{
    unsigned i;

    for (i = 0; i < h->views; i++) {
        h->packet[i] = av_packet_alloc();
        if (!h->packet[i])
            return -ENOMEM;
        if (h->path == SOFTWARE || h->path == UPLOAD) {
            AVFrame *f = h->cpu[i] = av_frame_alloc();

            if (!f)
                return -ENOMEM;
            f->format = AV_PIX_FMT_NV12;
            f->width = h->width;
            f->height = h->height;
            if (av_frame_get_buffer(f, 32) < 0)
                return -ENOMEM;
        }
        if (h->path != SOFTWARE && !(h->gpu[i] = av_frame_alloc()))
            return -ENOMEM;
    }
    return 0;
}

/** Open one conversion path for the requested source and codec. */
static int encoder_open(enum path path, const struct rdp_encoder_ops *ops,
                        const struct rdp_encoder_config *c, struct rdp_encoder **out)
{
    struct h264 *h;
    int rc;

    if (!c || !out || !c->width || !c->height || !c->fps || c->fps > 240 ||
        c->width > MAX_SIDE || c->height > MAX_SIDE || c->qp > 51 || c->bitrate > INT_MAX ||
        (c->bitrate && c->bitrate < 1000))
        return -EINVAL;
    if ((c->format != RDP_FORMAT_XRGB8888 && c->format != RDP_FORMAT_XBGR8888 &&
         c->format != RDP_FORMAT_ARGB8888) ||
        (c->codec != RDP_CODEC_AVC420 && c->codec != RDP_CODEC_AVC444 && c->codec != RDP_CODEC_AVC444V2) ||
        (c->codec == RDP_CODEC_AVC420 && ((c->width | c->height) & 1)) ||
        (path == PRIME && (c->codec != RDP_CODEC_AVC420 || c->format != RDP_FORMAT_XRGB8888)) ||
        (c->kind != RDP_FRAME_MEMORY && c->kind != RDP_FRAME_DMABUF) ||
        ((path == PRIME || path == EXPORT) && c->kind != RDP_FRAME_DMABUF))
        return -ENOTSUP;
    h = calloc(1, sizeof(*h));
    if (!h)
        return -ENOMEM;
    h->base.ops = ops;
    h->path = path;
    h->config = *c;
    h->views = c->codec == RDP_CODEC_AVC420 ? 1 : 2;
    h->width = h->views == 1 ? c->width : (c->width + 15) & ~15u;
    h->height = h->views == 1 ? c->height : (c->height + 15) & ~15u;
    rc = path == SOFTWARE ? 0 : open_device(h);
    if (!rc)
        rc = open_codec(h);
    if (!rc)
        rc = make_views(h);
    if (rc) {
        encoder_close(&h->base);
        return rc;
    }
    *out = &h->base;
    return 0;
}

/** Open legacy DRM PRIME with VA video processing. */
static int prime_open(const struct rdp_encoder_config *config, struct rdp_encoder **out)
{
    return encoder_open(PRIME, &rdp_encoder_va_prime, config, out);
}

/** Open VA surfaces whose exported planes are written by EGL. */
static int export_open(const struct rdp_encoder_config *config, struct rdp_encoder **out)
{
    return encoder_open(EXPORT, &rdp_encoder_va_egl, config, out);
}

/** Open VA hardware encoding with a CPU conversion and NV12 upload. */
static int upload_open(const struct rdp_encoder_config *config, struct rdp_encoder **out)
{
    return encoder_open(UPLOAD, &rdp_encoder_va_upload, config, out);
}

/** Open x264 with a CPU conversion. */
static int software_open(const struct rdp_encoder_config *config, struct rdp_encoder **out)
{
    return encoder_open(SOFTWARE, &rdp_encoder_software, config, out);
}

/** Prepare one or two CPU pictures without a per-pixel allocation. */
static int convert_cpu(struct h264 *h, const struct rdp_frame *src)
{
    struct rdp_nv12 images[2];
    unsigned i;

    for (i = 0; i < h->views; i++) {
        AVFrame *f = h->cpu[i];
        int rc = av_frame_make_writable(f);

        if (rc < 0)
            return encode_error(rc);
        images[i] = (struct rdp_nv12){f->data[0], f->data[1], f->linesize[0], f->linesize[1]};
    }
    rdp_pack_nv12(src, h->config.codec, h->width, h->height, &images[0],
                  h->views == 2 ? &images[1] : NULL);
    return 0;
}

/** Finish a DMA-BUF CPU access begun with the matching sync. */
static int dmabuf_sync(int fd, uint64_t flags)
{
    struct dma_buf_sync sync = {.flags = flags};
    int rc;

    do {
        rc = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    } while (rc < 0 && errno == EINTR);
    return rc < 0 ? -errno : 0;
}

/** Map linear RGB during its synchronized CPU access, or read back tiled RGB. */
static int convert_dmabuf(struct h264 *h, const struct rdp_frame *src)
{
    struct rdp_frame mapped = *src;
    uint64_t length;
    void *base;
    int fd, rc, end;

    if (src->nplanes != 1 || src->plane[0].pitch < src->width * 4 || src->plane[0].fd < 0)
        return -ENOTSUP;
    if (src->modifier != RDP_MODIFIER_LINEAR) {
        size_t bytes = (size_t)src->width * 4 * src->height;

        if (!h->egl && !(h->egl = rdp_egl_open(render_node())))
            return -ENOTSUP;
        if (!h->readback && !(h->readback = malloc(bytes)))
            return -ENOMEM;
        rc = rdp_egl_read(h->egl, src, h->readback);
        if (rc)
            return rc;
        h->time.downloaded = bytes;
        mapped.data = h->readback;
        mapped.stride = src->width * 4;
        mapped.format = RDP_FORMAT_XBGR8888;
        return convert_cpu(h, &mapped);
    }
    fd = src->plane[0].fd;
    length = src->plane[0].offset + (uint64_t)src->plane[0].pitch * (src->height - 1) + src->width * 4;
    off_t bytes = lseek(fd, 0, SEEK_END);

    if (bytes < 0 || length > (uint64_t)bytes || length > SIZE_MAX)
        return -EINVAL;
    rc = dmabuf_sync(fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    if (rc)
        return rc;
    base = mmap(NULL, (size_t)length, PROT_READ, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        rc = -errno;
    } else {
        mapped.data = (const uint8_t *)base + src->plane[0].offset;
        mapped.stride = src->plane[0].pitch;
        rc = convert_cpu(h, &mapped);
        munmap(base, (size_t)length);
    }
    end = dmabuf_sync(fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    return rc ? rc : end;
}

/** Prepare input pictures and convert to NV12 along the selected path. */
static int convert(struct h264 *h, const struct rdp_frame *src)
{
    VASurfaceID surfaces[2];
    unsigned i;
    int rc;

    if (h->path == SOFTWARE || h->path == UPLOAD) {
        rc = src->kind == RDP_FRAME_MEMORY ? convert_cpu(h, src) : convert_dmabuf(h, src);
        if (rc || h->path == SOFTWARE)
            return rc;
    }
    for (i = 0; i < h->views; i++) {
        AVFrame *f = h->gpu[i];

        av_frame_unref(f);
        rc = av_hwframe_get_buffer(h->surfaces, f, 0);
        if (rc < 0)
            return encode_error(rc);
        surfaces[i] = (VASurfaceID)(uintptr_t)f->data[3];
        if (h->path == UPLOAD) {
            rc = av_hwframe_transfer_data(f, h->cpu[i], 0);
            if (rc < 0)
                return encode_error(rc);
            h->time.copied += (uint64_t)h->width * h->height * 3 / 2;
        }
    }
    if (h->path == PRIME)
        return rdp_vpp_convert(&h->vpp, src, surfaces[0]);
    if (h->path == EXPORT)
        return rdp_egl_convert(h->egl, src, h->display, surfaces, h->config.codec, h->width, h->height);
    return 0;
}

/** Wait for a producer fence, bounding how long a lost GPU can hold this frame. */
static int wait_fence(int fd)
{
    struct pollfd fence = {.fd = fd, .events = POLLIN};
    int rc;

    if (fd < 0)
        return 0;
    rc = poll(&fence, 1, 500);
    if (rc == 0)
        return -ETIMEDOUT;
    if (rc < 0)
        return -errno;
    return (fence.revents & (POLLERR | POLLHUP | POLLNVAL)) ? -EIO : 0;
}

/** Send a view and read exactly its Annex B picture. */
static int encode_view(struct h264 *h, unsigned i, int key)
{
    AVFrame *f = h->path == SOFTWARE ? h->cpu[i] : h->gpu[i];
    int rc;

    f->pts = h->pts++;
    f->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    f->color_range = AVCOL_RANGE_MPEG;
    f->colorspace = AVCOL_SPC_BT709;
    f->color_primaries = AVCOL_PRI_BT709;
    f->color_trc = AVCOL_TRC_BT709;
    rc = avcodec_send_frame(h->codec, f);
    if (rc >= 0)
        rc = avcodec_receive_packet(h->codec, h->packet[i]);
    if (rc < 0)
        return encode_error(rc);
    if (h->packet[i]->pts != f->pts || h->packet[i]->size <= 0 ||
        (key && !(h->packet[i]->flags & AV_PKT_FLAG_KEY)))
        return -EIO;
    return 0;
}

/** Check the shape, wait for completion, and encode each view in order. */
static int encoder_encode(struct rdp_encoder *enc, const struct rdp_frame *src, unsigned flags,
                          struct rdp_encoded *out)
{
    struct h264 *h = (struct h264 *)enc;
    const struct rdp_encoder_config *c = &h->config;
    unsigned i;
    int key, rc;

    memset(out, 0, sizeof(*out));
    h->time = (struct rdp_encode_time){0};
    if (src->width != c->width || src->height != c->height || src->format != c->format ||
        src->kind != c->kind || (src->kind == RDP_FRAME_MEMORY && (!src->data || src->stride < c->width * 4))) {
        rc = -EINVAL;
        goto fail;
    }
    for (i = 0; i < h->views; i++)
        av_packet_unref(h->packet[i]);
    if (h->reset && (rc = open_codec(h)) < 0)
        goto fail;
    key = h->pts == 0 || (flags & RDP_ENCODE_KEYFRAME);
    rc = wait_fence(src->fence_fd);
    if (rc < 0 || (rc = convert(h, src)) < 0)
        goto fail;
    h->time.converted_ns = now_ns();
    for (i = 0; i < h->views; i++) {
        rc = encode_view(h, i, i == 0 && key);
        if (rc < 0)
            goto fail;
    }
    h->time.encoded_ns = now_ns();
    out->keyframe = !!(h->packet[0]->flags & AV_PKT_FLAG_KEY);
    out->nstreams = h->views;
    for (i = 0; i < h->views; i++) {
        out->stream[i].data = h->packet[i]->data;
        out->stream[i].size = h->packet[i]->size;
    }
    return 0;

fail:
    h->reset = 1;
    return rc;
}

/** Reconfigure rate control, keeping the old encoder if opening fails. */
static int encoder_rate(struct rdp_encoder *enc, uint32_t bitrate, uint32_t fps)
{
    struct h264 *h = (struct h264 *)enc;
    struct rdp_encoder_config old = h->config;
    int rc;

    if (!fps || fps > 240 || bitrate > INT_MAX || (bitrate && bitrate < 1000))
        return -EINVAL;
    if (old.bitrate == bitrate && old.fps == fps)
        return 0;
    h->config.bitrate = bitrate;
    h->config.fps = fps;
    rc = open_codec(h);
    if (rc)
        h->config = old;
    return rc;
}

const struct rdp_encoder_ops rdp_encoder_va_egl = {
    .name = "vaapi-egl",
    .open = export_open,
    .encode = encoder_encode,
    .set_rate = encoder_rate,
    .close = encoder_close,
};

const struct rdp_encoder_ops rdp_encoder_va_prime = {
    .name = "vaapi-prime",
    .open = prime_open,
    .encode = encoder_encode,
    .set_rate = encoder_rate,
    .close = encoder_close,
};

const struct rdp_encoder_ops rdp_encoder_va_upload = {
    .name = "vaapi-upload",
    .open = upload_open,
    .encode = encoder_encode,
    .set_rate = encoder_rate,
    .close = encoder_close,
};

const struct rdp_encoder_ops rdp_encoder_software = {
    .name = "software",
    .open = software_open,
    .encode = encoder_encode,
    .set_rate = encoder_rate,
    .close = encoder_close,
};

/** Return the last frame's times for the capture and encoder measurement tool. */
int rdp_encode_time(const struct rdp_encoder *enc, struct rdp_encode_time *time)
{
    if (enc->ops != &rdp_encoder_va_egl && enc->ops != &rdp_encoder_va_prime &&
        enc->ops != &rdp_encoder_va_upload && enc->ops != &rdp_encoder_software)
        return -ENOTSUP;
    *time = ((const struct h264 *)enc)->time;
    return 0;
}
