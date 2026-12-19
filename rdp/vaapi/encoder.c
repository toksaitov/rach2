/* Encode desktop pictures as one H.264 stream, with one or two views per picture. */

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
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
#include <libavutil/intreadwrite.h>
#include <libavutil/opt.h>

#include "convert.h"
#include "egl.h"
#include "encoder.h"
#include "headers.h"
#include "qprate.h"
#include "vpp.h"

#define MAX_SIDE 8192
#define UPLOAD_SURFACES 8
/* libx264's cap on a refinement's rate factor: from coarse to finer by
 * REFINE_STEP a pass, down to REFINE_CAP. */
#define REFINE_START 51
#define REFINE_STEP  2
#define REFINE_CAP   (RDP_SHARP_QP + 6)

extern const struct rdp_encoder_ops rdp_encoder_va_prime;
extern const struct rdp_encoder_ops rdp_encoder_va_egl;
extern const struct rdp_encoder_ops rdp_encoder_va_upload;
extern const struct rdp_encoder_ops rdp_encoder_software;

enum path { SOFTWARE, UPLOAD, PRIME, EXPORT };

/** Damage still to copy into a reusable VA input surface. */
struct upload_surface {
    VASurfaceID id;
    struct rdp_damage pending;
};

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
    /* Each view's NV12 as last coded, its rows packed, on the paths whose
     * pictures pass through the CPU; NULL on the others, which code every
     * view of every frame. */
    uint8_t *last[2];
    int qp[2];      /* each view's quantizer when last coded, or -1 */
    int fine[2];    /* each view refined as far as it goes, as in sharp */
    /* The driver takes a quantizer for a region of each picture and the
     * picture is large enough, as takes_qp() says, so that a VA path at a
     * bit rate codes at constant quantizers it chooses itself,
     * a refinement at RDP_SHARP_QP, and keeps its stream through a change of
     * rate; without it the path codes at the constant bit rate it opened
     * with. */
    int roi;
    struct rdp_qprate rate;
    int held[2]; /* on the paths that choose: each view's coarsest quantizer at the client */
    int passes[2];  /* each view's refinements since it last changed */
    unsigned coded; /* the view coded last */
    uint64_t cpu_seq; /* sequence of the picture now in the CPU views */
    int cpu_borrowed; /* the last conversion was supplied by the session */
    struct rdp_damage cpu_damage; /* pixels updated in the CPU views */
    struct upload_surface upload[UPLOAD_SURFACES];
    unsigned uploads, next_upload;
    int no_direct_upload;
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
        free(h->last[i]);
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

/* The least picture, in pixels, that codes at its own quantizers: one
 * larger than 1920x1080. On the HD 4400, i965 takes half as long again to
 * code a picture at its own quantizers as at a constant bit rate, 24.5 ms
 * against 15.5 at 1496x846, and a scroll there lost a tenth of its frames to
 * it; at 2992x1692 the client's decoding sets the pace, and passes at a
 * constant bit rate took up to 1.7 s to make text sharp where passes at its
 * own quantizers took under 0.5 s. */
#define OWN_QP_AREA (1920u * 1080u + 1u)

/**
 * Whether to code a picture of `area` pixels at quantizers of our own: when
 * the driver takes a quantizer delta for a region of a picture in the
 * profile and entry point that FFmpeg's h264_vaapi opens, High and
 * EncSlice, and the picture is OWN_QP_AREA or larger. At a constant
 * quantizer FFmpeg then passes each picture's
 * AV_FRAME_DATA_REGIONS_OF_INTEREST to it. RDP_VAAPI_CBR, set and not empty,
 * keeps the constant bit rate at every size, and RDP_VAAPI_QP, set and not
 * empty, takes its own quantizers at every size.
 */
static int takes_qp(VADisplay display, uint64_t area)
{
    const char *cbr = getenv("RDP_VAAPI_CBR"), *own = getenv("RDP_VAAPI_QP");
    VAConfigAttrib attr = {.type = VAConfigAttribEncROI};
    VAConfigAttribValEncROI roi;

    if ((cbr && *cbr) || (area < OWN_QP_AREA && !(own && *own)) ||
        vaGetConfigAttributes(display, VAProfileH264High, VAEntrypointEncSlice, &attr, 1) !=
            VA_STATUS_SUCCESS ||
        attr.value == VA_ATTRIB_NOT_SUPPORTED)
        return 0;
    roi.value = attr.value;
    return roi.bits.num_roi_regions > 0;
}

/** Whether this encoder chooses each picture's quantizer for its bit rate. */
static int own_qp(const struct h264 *h)
{
    return h->roi && h->config.bitrate;
}

/** Open the render node and a pool of NV12 hardware frames. */
static int open_device(struct h264 *h)
{
    const char *node = render_node();
    AVHWFramesContext *frames;

    if (av_hwdevice_ctx_create(&h->device, AV_HWDEVICE_TYPE_VAAPI, node, NULL, 0) < 0)
        return -ENOTSUP;
    h->display = ((AVVAAPIDeviceContext *)((AVHWDeviceContext *)h->device->data)->hwctx)->display;
    h->roi = takes_qp(h->display, (uint64_t)h->config.width * h->config.height);
    h->base.rate_restarts = !h->roi;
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

/**
 * The size in bits of the rate control's buffer: half a second of the rate,
 * or for a refinement, which codes one view, a frame's share of it, which
 * caps the picture at that share.
 */
static int buffer_bits(const struct h264 *h, int refine)
{
    const struct rdp_encoder_config *c = &h->config;

    return refine ? (int)(c->bitrate / c->fps) : (int)(c->bitrate / 2);
}

/**
 * Configure the same non-reordering H.264 encoder for both views. At a bit
 * rate libx264 codes at a constant rate factor, that of sharp text, within
 * that rate; refinements need its cap on the rate factor, which only that
 * mode has. VA-API codes at a constant quantizer, RDP_SHARP_QP for every
 * slice, which each picture's region of interest moves to the one chosen,
 * or, where takes_qp() says not to, at a constant bit rate.
 */
static int open_codec(struct h264 *h)
{
    const struct rdp_encoder_config *c = &h->config;
    const AVCodec *codec = avcodec_find_encoder_by_name(h->path == SOFTWARE ? "libx264" : "h264_vaapi");
    AVCodecContext *ctx;
    unsigned rate = c->fps * h->views;
    int rc, own = own_qp(h), cbr = c->bitrate && !own;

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
    /* A view's picture may follow one of the other view's; the second
     * reference keeps its own last picture in reach. */
    ctx->refs = h->path == SOFTWARE ? (int)h->views : 1;
    ctx->bit_rate = h->path == SOFTWARE || own ? 0 : c->bitrate;
    ctx->thread_count = 1;
    if (c->bitrate && !own) {
        ctx->rc_max_rate = c->bitrate;
        ctx->rc_buffer_size = buffer_bits(h, 0);
        /* Finer than sharp text spends the rate on nothing one sees, and
         * keeps a refinement from ever coming out small. */
        ctx->qmin = RDP_SHARP_QP;
    }
    av_opt_set_int(ctx->priv_data, "forced-idr", 1, 0);
    if (h->path == SOFTWARE) {
        av_opt_set(ctx->priv_data, "preset", "ultrafast", 0);
        av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
        av_opt_set_int(ctx->priv_data, "sc_threshold", 0, 0);
        if (c->bitrate)
            av_opt_set_double(ctx->priv_data, "crf", RDP_SHARP_QP, 0);
        else
            av_opt_set_int(ctx->priv_data, "qp", c->qp, 0);
    } else {
        ctx->hw_frames_ctx = av_buffer_ref(h->surfaces);
        if (!ctx->hw_frames_ctx) {
            avcodec_free_context(&ctx);
            return -ENOMEM;
        }
        av_opt_set_int(ctx->priv_data, "async_depth", 1, 0);
        rc = av_opt_set(ctx->priv_data, "rc_mode", cbr ? "CBR" : "CQP", 0);
        /* Timing SEI adds HRD fields to the SPS when coding at CBR. */
        if (rc >= 0)
            rc = av_opt_set(ctx->priv_data, "sei", "-timing", 0);
        if (rc < 0) {
            avcodec_free_context(&ctx);
            return encode_error(rc);
        }
        if (!cbr)
            av_opt_set_int(ctx->priv_data, "qp", own ? RDP_SHARP_QP : c->qp, 0);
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
        h->qp[i] = -1;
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
            if (!(h->last[i] = malloc((size_t)h->width * h->height * 3 / 2)))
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
    rdp_qprate_init(&h->rate);
    h->views = c->codec == RDP_CODEC_AVC420 ? 1 : 2;
    h->width = (c->width + 15) & ~15u;
    h->height = (c->height + 15) & ~15u;
    /* AVC444v2's V half starts at half the width rounded up to 32. */
    if (c->codec == RDP_CODEC_AVC444V2)
        h->width = (c->width + 31) & ~31u;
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
    const struct rdp_nv12 *aux = h->views == 2 ? &images[1] : NULL;
    struct rdp_damage damage = {0};
    unsigned i;
    int borrowed = src->nv12 && h->path == UPLOAD && h->views == 1;

    if (!h->cpu_seq || src->seq != h->cpu_seq + 1 || h->pts == 0 || (!borrowed && h->cpu_borrowed))
        rdp_damage_full(&damage);
    else
        rdp_nv12_damage(&damage, src, h->width, h->height);
    for (i = 0; !borrowed && i < h->views; i++) {
        AVFrame *f = h->cpu[i];
        int rc = av_frame_make_writable(f);

        if (rc < 0)
            return encode_error(rc);
        images[i] = (struct rdp_nv12){f->data[0], f->data[1], f->linesize[0], f->linesize[1]};
    }
    if (borrowed) {
        h->time.converted = 0;
    } else if (damage.full) {
        rdp_pack_nv12(src, h->config.codec, h->width, h->height, &images[0], aux);
        h->time.converted = (uint64_t)h->width * h->height;
    } else {
        for (i = 0; i < (unsigned)damage.n; i++) {
            rdp_pack_nv12_rect(src, h->config.codec, h->width, &images[0], aux, &damage.rect[i]);
            h->time.converted += (uint64_t)damage.rect[i].w * damage.rect[i].h;
        }
    }
    for (i = 0; i < h->uploads; i++)
        rdp_damage_merge(&h->upload[i].pending, &damage);
    h->cpu_seq = src->seq;
    h->cpu_borrowed = borrowed;
    h->cpu_damage = damage;
    return 0;
}

/** Return the coarser of two quantizers, or -1 when either is unknown. */
static int coarser(int a, int b)
{
    return a < 0 || b < 0 ? -1 : a > b ? a : b;
}

/** Compare or save only the changed part of the single AVC420 view. */
static int view420_damage(const struct h264 *h, const AVFrame *f, int keep)
{
    const struct rdp_damage *d = &h->cpu_damage;
    unsigned i, plane;

    for (i = 0; i < (unsigned)d->n; i++) {
        const struct rdp_rect *r = &d->rect[i];

        for (plane = 0; plane < 2; plane++) {
            unsigned y = r->y >> plane, end = (r->y + r->h) >> plane;
            uint8_t *last = h->last[0] + (plane ? (size_t)h->width * h->height : 0);

            for (; y < end; y++) {
                const uint8_t *row = f->data[plane] + (size_t)y * f->linesize[plane] + r->x;
                uint8_t *saved = last + (size_t)y * h->width + r->x;

                if (keep)
                    memcpy(saved, row, r->w);
                else if (memcmp(saved, row, r->w) != 0)
                    return 0;
            }
        }
    }
    return 1;
}

/**
 * Compare view i's CPU picture with the one last coded for it, or copy it
 * there when `keep`. Returns 1 when the two are the same.
 */
static int view_rows(struct h264 *h, unsigned i, const AVFrame *f, int keep)
{
    uint8_t *last = h->last[i];
    unsigned y, rows = h->height * 3 / 2;

    if (h->views == 1 && !h->cpu_damage.full)
        return view420_damage(h, f, keep);
    for (y = 0; y < rows; y++, last += h->width) {
        const uint8_t *row = y < h->height ? f->data[0] + (size_t)y * f->linesize[0]
                                           : f->data[1] + (size_t)(y - h->height) * f->linesize[1];

        if (keep)
            memcpy(last, row, h->width);
        else if (memcmp(last, row, h->width) != 0)
            return 0;
    }
    return 1;
}

/**
 * Choose the one view to code when neither changed. A refinement takes the
 * luma view until it is fine and then the chroma view, each in a run of its
 * own, since a picture's first reference is the picture before it and only
 * that one can be skipped over cheaply; otherwise the view coded last costs
 * least to code again.
 */
static unsigned unchanged_view(const struct h264 *h, int refine)
{
    if (h->views == 1)
        return 0;
    if (refine && !h->fine[0])
        return 0;
    if (refine && !h->fine[1])
        return 1;
    return h->coded;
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

/** Account for the rectangle copied to both planes of a mapped VA surface. */
static void copy_nv12(struct h264 *h, AVFrame *dst, const AVFrame *src, const struct rdp_rect *r)
{
    unsigned plane;

    for (plane = 0; plane < 2; plane++) {
        unsigned y = r->y >> plane, end = (r->y + r->h) >> plane;

        for (; y < end; y++)
            memcpy(dst->data[plane] + (size_t)y * dst->linesize[plane] + r->x,
                   src->data[plane] + (size_t)y * src->linesize[plane] + r->x, r->w);
    }
    h->time.copied += (uint64_t)r->w * r->h * 3 / 2;
}

/**
 * Bring a recycled VA input surface up to date via a direct write mapping.
 * The frame pool only lends a surface once the codec has released it. New
 * surfaces and those that fell out of the table get a complete image.
 */
static int upload420(struct h264 *h, AVFrame *gpu, const AVFrame *cpu, VASurfaceID id)
{
    struct rdp_rect whole = {0, 0, h->width, h->height};
    struct rdp_damage *d;
    AVFrame *mapped;
    unsigned i;
    int rc;

    for (i = 0; i < h->uploads; i++)
        if (h->upload[i].id == id)
            break;
    if (i == h->uploads) {
        if (h->uploads < UPLOAD_SURFACES)
            h->uploads++;
        else {
            i = h->next_upload;
            h->next_upload = (i + 1) % UPLOAD_SURFACES;
        }
        h->upload[i].id = id;
        rdp_damage_full(&h->upload[i].pending);
    }
    d = &h->upload[i].pending;
    h->time.upload = 1;
    h->time.surface = id;
    if (!d->full && !d->n)
        return 0;
    mapped = av_frame_alloc();
    if (!mapped)
        return -ENOMEM;
    mapped->format = AV_PIX_FMT_NV12;
    rc = av_hwframe_map(mapped, gpu, AV_HWFRAME_MAP_WRITE | AV_HWFRAME_MAP_DIRECT);
    if (rc >= 0) {
        if (d->full)
            copy_nv12(h, mapped, cpu, &whole);
        else
            for (i = 0; i < (unsigned)d->n; i++)
                copy_nv12(h, mapped, cpu, &d->rect[i]);
        *d = (struct rdp_damage){0};
    }
    av_frame_free(&mapped);
    return rc < 0 ? encode_error(rc) : 0;
}

/** Prepare input pictures and convert to NV12 along the selected path. */
static int convert(struct h264 *h, const struct rdp_frame *src, const AVFrame *main)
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
            const AVFrame *cpu = i ? h->cpu[i] : main;

            if (h->views == 1 && !h->no_direct_upload) {
                rc = upload420(h, f, cpu, surfaces[i]);
                if (!rc)
                    continue;
                if (rc == -ENOMEM)
                    return rc;
                h->no_direct_upload = 1;
                h->uploads = 0;
            }
            rc = av_hwframe_transfer_data(f, cpu, 0);
            if (rc < 0)
                return encode_error(rc);
            h->time.copied += (uint64_t)h->width * h->height * 3 / 2;
            h->time.upload = 2;
            h->time.surface = surfaces[i];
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

/**
 * Have the whole of a VA picture coded at quantizer `qp`: a region of
 * interest over all of it moves each macroblock's quantizer from the slice's,
 * RDP_SHARP_QP, by `qp` less that, in FFmpeg's units of 1/51 for H.264.
 */
static int set_qp(const struct h264 *h, AVFrame *f, int qp)
{
    AVFrameSideData *sd =
        av_frame_new_side_data(f, AV_FRAME_DATA_REGIONS_OF_INTEREST, sizeof(AVRegionOfInterest));
    AVRegionOfInterest *roi;

    if (!sd)
        return -ENOMEM;
    roi = (AVRegionOfInterest *)sd->data;
    *roi = (AVRegionOfInterest){
        .self_size = sizeof(*roi),
        .bottom = (int)h->height,
        .right = (int)h->width,
        .qoffset = {qp - RDP_SHARP_QP, 51},
    };
    return 0;
}

/**
 * Send a view and read exactly its Annex B picture. Codes it at quantizer
 * `want`, or, when that is -1, as the rate control chooses. Sets *qp to the
 * picture's quantizer, or to -1 when the encoder does not report one.
 */
static int encode_view(struct h264 *h, unsigned i, int key, int want, int *qp)
{
    AVFrame *f = h->path == SOFTWARE ? h->cpu[i] : h->gpu[i];
    const uint8_t *stats;
    size_t size;
    int rc;

    av_frame_remove_side_data(f, AV_FRAME_DATA_REGIONS_OF_INTEREST);
    if (want >= 0 && (rc = set_qp(h, f, want)) < 0)
        return rc;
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
    if (f->pts == 0) {
        const char *error = rdp_h264_header_error(h->packet[i]->data, h->packet[i]->size);

        if (error) {
            fprintf(stderr, "rdp: %s: %s\n", h->base.ops->name, error);
            return -EPROTO;
        }
    }
    /* libx264 reports the average quantizer, in lambda's units. */
    stats = av_packet_get_side_data(h->packet[i], AV_PKT_DATA_QUALITY_STATS, &size);
    *qp = want >= 0 ? want
          : !stats || size < 4 ? -1
                               : (int)((AV_RL32(stats) + FF_QP2LAMBDA / 2) / FF_QP2LAMBDA);
    return 0;
}

/**
 * The pixels that a picture changes, for the quantizer that fits it: all of
 * them for an IDR or a frame of a new size, none for a refinement, and those
 * of the damage otherwise.
 */
static uint64_t change_area(const struct h264 *h, const struct rdp_frame *src, int key, int refine)
{
    uint64_t whole = (uint64_t)h->width * h->height, area = 0;
    int i;

    if (key || (src->flags & RDP_FRAME_FULL))
        return whole;
    if (refine)
        return 0;
    for (i = 0; i < src->ndamage; i++)
        area += (uint64_t)src->damage[i].w * src->damage[i].h;
    return area < whole ? area : whole;
}

/**
 * Choose the quantizer of each view to code, `want`, on a path that chooses
 * them: RDP_SHARP_QP for a refinement, which so brings the whole view there;
 * for an IDR the one that fits the rate; for a change no finer than the
 * coarsest the view holds at the client, so that the unchanged rest of it is
 * not coded again, finer, with the change. Returns the pixels chosen for.
 */
static uint64_t choose_qp(struct h264 *h, const struct rdp_frame *src, int key, unsigned code,
                          int refine, int want[2])
{
    uint64_t area = change_area(h, src, key, refine) * (code == 3 ? 2 : 1);
    int qp = refine ? RDP_SHARP_QP
                    : rdp_qprate_pick(&h->rate, h->config.bitrate, h->config.fps, area, key, now_ns());
    unsigned i;

    for (i = 0; i < h->views; i++)
        want[i] = !key && !refine && h->held[i] > qp ? h->held[i] : qp;
    return area;
}

/**
 * Check the shape, wait for completion, and encode in order each view that
 * changed, or one view when none did. Coding a view alone keeps it in a run
 * whose pictures refer to each other: AVC444's views alternating through one
 * stream would each refer to the other's picture, which shares nothing with
 * it, and come out coded mostly within themselves at every frame.
 */
static int encoder_encode(struct rdp_encoder *enc, const struct rdp_frame *src, unsigned flags,
                          struct rdp_encoded *out)
{
    struct h264 *h = (struct h264 *)enc;
    const struct rdp_encoder_config *c = &h->config;
    unsigned i, code = 0;
    int key, refine, rc, small = (int)rdp_small_bytes(c->bitrate, c->fps), own = own_qp(h);
    int want[2] = {-1, -1};
    uint64_t area = 0, bytes = 0;
    AVFrame borrowed = {0};
    const AVFrame *main = h->cpu[0];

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
    if (h->path == UPLOAD && h->views == 1 && src->nv12) {
        borrowed.format = AV_PIX_FMT_NV12;
        borrowed.width = h->width;
        borrowed.height = h->height;
        borrowed.linesize[0] = borrowed.linesize[1] = h->width;
        borrowed.data[0] = (uint8_t *)src->nv12;
        borrowed.data[1] = borrowed.data[0] + (size_t)h->width * h->height;
        main = &borrowed;
    }
    key = h->pts == 0 || (flags & RDP_ENCODE_KEYFRAME);
    rc = wait_fence(src->fence_fd);
    if (rc < 0 || (rc = convert(h, src, main)) < 0)
        goto fail;
    h->time.converted_ns = now_ns();
    for (i = 0; i < h->views; i++)
        if (key || !h->last[i] || !view_rows(h, i, i ? h->cpu[i] : main, 0))
            code |= 1u << i;
    /* Without the last pictures, the caller says what is unchanged. */
    refine = !key && (flags & RDP_ENCODE_REFINE) && (!code || !h->last[0]);
    if (!code)
        code = 1u << unchanged_view(h, refine);
    for (i = 0; i < h->views; i++)
        if ((code & (1u << i)) && h->last[i])
            view_rows(h, i, i ? h->cpu[i] : main, 1);
    if (enc->input_done)
        enc->input_done(enc->input_arg);
    if (own)
        area = choose_qp(h, src, key, code, refine, want);
    /* libx264 takes a new rate, buffer and cap with the next picture. It
     * counts pictures at the views' rate, so one view alone is given the
     * rate of both. Within a buffer of one picture it keeps the top rows of
     * a refinement coarse, since the rest of the picture looks costly from
     * there, and they would stay so; the cap comes down over the passes, so
     * that every row is coded finer in time. VA-API at a constant bit rate
     * keeps what it opened with, so that its refinement is the plain
     * picture again. */
    if (h->path == SOFTWARE && c->bitrate) {
        int cap = REFINE_START - REFINE_STEP * h->passes[code == 2];

        h->codec->rc_max_rate = (int64_t)c->bitrate * (code == 3 ? 1 : h->views);
        h->codec->rc_buffer_size = buffer_bits(h, refine);
        av_opt_set_double(h->codec->priv_data, "crf_max",
                          !refine ? 0 : cap > REFINE_CAP ? cap : REFINE_CAP, 0);
    }
    for (i = 0; i < h->views; i++) {
        if (!(code & (1u << i)))
            continue;
        rc = encode_view(h, i, i == 0 && key, want[i], &h->qp[i]);
        if (rc < 0)
            goto fail;
        bytes += (uint64_t)h->packet[i]->size;
        /* A view coded whole at one quantizer holds that one, and none
         * coarser. Elsewhere a refinement under rdp_small_bytes() found
         * little left to code; for the encoder that does not say the
         * quantizer, the size alone counts. */
        if (own) {
            h->held[i] = h->qp[i];
            h->fine[i] = h->held[i] <= RDP_SHARP_QP;
        } else if (refine) {
            h->fine[i] = h->qp[i] <= RDP_SHARP_QP && h->packet[i]->size < small;
        } else if (h->qp[i] > RDP_SHARP_QP || (h->qp[i] < 0 && h->packet[i]->size >= small)) {
            h->fine[i] = 0;
        }
        h->passes[i] = refine ? h->passes[i] + 1 : 0;
        h->coded = i;
        out->qp = coarser(out->qp, h->qp[i]);
        out->stream[out->nstreams].data = h->packet[i]->data;
        out->stream[out->nstreams++].size = h->packet[i]->size;
    }
    h->time.encoded_ns = now_ns();
    if (own)
        rdp_qprate_coded(&h->rate, c->bitrate, out->qp, area, bytes, key, h->time.encoded_ns);
    out->changed = (flags & RDP_ENCODE_REFINE) && !refine;
    out->keyframe = !!(h->packet[0]->flags & AV_PKT_FLAG_KEY);
    /* Bit 0 of code is the luma view and bit 1 the chroma view, as in LC. */
    out->lc = h->views == 1 || code == 3 ? 0 : (int)code;
    out->sharp = h->fine[0] && (h->views == 1 || h->fine[1]);
    return 0;

fail:
    h->reset = 1;
    h->cpu_seq = 0;
    return rc;
}

/**
 * Reconfigure rate control. libx264 takes a new bit rate within its stream,
 * from encode(), and a VA path that chooses its quantizers takes it from the
 * next picture; otherwise the encoder opens again, keeping the old one if
 * that fails.
 */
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
    if ((h->path == SOFTWARE || h->roi) && old.bitrate && bitrate && old.fps == fps && !h->reset)
        return 0;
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
